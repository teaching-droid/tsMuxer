// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#include "mpegStreamReader.h"

#include <fs/file.h>
#include <fs/systemlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <sstream>

#include "abstractDemuxer.h"
#include "nalUnits.h"
#include "pictureEnd.h"
#include "vodCoreException.h"
#include "vod_common.h"

static constexpr double EPSILON = 5e-5;
static constexpr int64_t MAX_PULLDOWN_ASYNC = 100000000ll;
static constexpr int UNIT_SKIPPED = 5;

using namespace std;

// The 01 byte of the start code a findNALWithStartCode result points at.
static uint8_t* markerFromResult(uint8_t* r) { return r[2] == 1 ? r + 2 : r + 3; }

void MPEGStreamReader::setBuffer(uint8_t* data, const uint32_t dataLen, const bool lastBlock)
{
    if (lastBlock)
        m_eof = true;
    const int64_t keptLen = m_tmpBufferLen;

    if (m_tmpBufferLen + dataLen > m_tmpBufferSize)
    {
        // What is kept and the new block do not fit: a bigger buffer, with room to spare for the next block and for
        // the few bytes the readers insert in place (a rewritten SPS or VPS, a repeated SEI)
        const int64_t need = m_tmpBufferLen + dataLen;
        if (need + 1024 * 1024 > MAX_TMP_BUFFER_SIZE)
            THROW(ERR_COMMON_SMALL_BUFFER,
                  "A picture of the video track, with the data that follows it, is larger than "
                      << MAX_TMP_BUFFER_SIZE / (1024 * 1024) << " MiB (picture " << m_totalFrameNum
                      << "). tsMuxeR cannot read pictures that large.")
        const int64_t newSize = (std::min)(MAX_TMP_BUFFER_SIZE, (std::max)(m_tmpBufferSize * 2, need + 1024 * 1024));
        auto* grown = new uint8_t[static_cast<size_t>(newSize)];
        if (m_tmpBufferLen > 0)
            memcpy(grown, m_tmpBuffer, static_cast<size_t>(m_tmpBufferLen));
        const std::ptrdiff_t delta = grown - m_tmpBuffer;
        onMoveBuffer(delta);
        if (m_lastDecodedPos)
            m_lastDecodedPos += delta;
        if (m_cachedMarker)
            m_cachedMarker += delta;
        if (m_scanHighWater)
            m_scanHighWater += delta;
        if (m_joinPos)
            m_joinPos += delta;
        delete[] m_retiredBuffer;
        m_retiredBuffer = m_tmpBuffer;
        m_tmpBuffer = grown;
        m_tmpBufferSize = newSize;
    }
    memcpy(m_tmpBuffer + m_tmpBufferLen, data + MAX_AV_PACKET_SIZE, dataLen);
    m_tmpBufferLen += dataLen;

    m_curPos = m_buffer = m_tmpBuffer;
    m_bufEnd = m_buffer + m_tmpBufferLen;
    if (m_joinPending)
    {
        m_joinPending = false;
        m_joinPos = m_tmpBuffer + keptLen;
    }
    // ** A JOIN READ AS ONE STREAM BEGINS ITS LATER FILES TOO. ** A demuxer that reads the files of a join as one
    // stream (transport streams, Matroska) says where each later file begins in the data (addJoinStart); the reader
    // was told nothing, so a later file that begins inside an open group went on with the count of the file before.
    const int64_t blockStart = m_bytesGiven;
    m_bytesGiven += dataLen;
    while (!m_joinStarts.empty() && m_joinStarts.front() < m_bytesGiven)
    {
        if (m_joinStarts.front() >= blockStart && !m_joinPos)
            m_joinPos = m_tmpBuffer + keptLen + (m_joinStarts.front() - blockStart);
        m_lossJoinByte = m_joinStarts.front();
        m_joinStarts.erase(m_joinStarts.begin());
    }
    m_tmpBufferLen = 0;
}

// ** THE PICTURE AFTER LOST DATA GOES ON AT THE TIME OF ITS PES. ** A video reader counts its pictures and takes only
// the first time from the source, so where packets of the track were lost in a transport stream, every picture after
// the loss came early by the pictures lost, to the end, less what the order count of H.264 or HEVC happened to bridge:
// nothing for MPEG-2, nothing where a key picture went with the loss, and a whole wrap of the count more where it wraps
// (twice the loss, with pictures shown before they were decoded). The demuxer hands on the PES time before the loss
// and those after it (TSDemuxer::noteVideoLoss). The reader notes how its presentation time stands from the PES time
// at the picture before the loss; at the first key picture after it, which begins its group anew, it measures how the
// two stand there, and its clock moves on by the difference, in whole frames, never back and by at most 10 s. The
// pictures between the loss and that key picture keep the times they are counted to. A track with no loss gets no
// such marks, and nothing changes for it.
void MPEGStreamReader::addTimeJump(const int64_t atByte, const int64_t toNs, const int64_t atNs, const int64_t gapNs)
{
    if (gapNs != AbstractDemuxer::PES_MARK)
    {
        AbstractStreamReader::addTimeJump(atByte, toNs, atNs, gapNs);
        return;
    }
    if ((atNs & LOSS_MARK_JOINED) != 0)
    {
        if (m_joinLeads.size() < 8192)
            m_joinLeads.emplace_back(atByte, (atNs & ~LOSS_MARK_JOINED) / LOSS_MARK_DTS * (INTERNAL_PTS_FREQ / 90000));
        return;
    }
    const int64_t kindNs = atNs & ~(LOSS_MARK_CLEAN | LOSS_MARK_UNEVEN);
    if ((kindNs & 3) == 0)
        return;
    const auto pts = static_cast<int64_t>(static_cast<double>(toNs) * INTERNAL_PTS_FREQ / 1e9);
    const LossMark mark{atByte,
                        pts,
                        kindNs & (LOSS_MARK_DTS - 1),
                        pts - kindNs % LOSS_MARK_LOST / LOSS_MARK_DTS * (INTERNAL_PTS_FREQ / 90000),
                        kindNs / LOSS_MARK_LOST,
                        (atNs & LOSS_MARK_CLEAN) != 0};
    // in the order of the data: the marks of a hole come after those of the hole before, which can reach past its
    // first picture, and the picture took them only once those were taken, up to three pictures late
    std::vector<LossMark>& marks = (atNs & LOSS_MARK_UNEVEN) != 0 ? m_unevenMarks : m_lossMarks;
    marks.insert(std::upper_bound(marks.begin(), marks.end(), atByte,
                                  [](const int64_t at, const LossMark& m) { return at < m.atByte; }),
                 mark);
}

int64_t MPEGStreamReader::joinLeadAt(const int64_t atByte)
{
    int64_t lead = -1;
    size_t taken = 0;
    for (const auto& [byte, value] : m_joinLeads)
    {
        if (byte > atByte)
            break;
        lead = value;
        ++taken;
    }
    m_joinLeads.erase(m_joinLeads.begin(), m_joinLeads.begin() + static_cast<std::ptrdiff_t>(taken));
    return lead;
}

// ** THE SOUND IS TOLD WHICH LOSS OF THE PICTURE ENDED, AND HOW MUCH OF THE PICTURE IT TOOK. ** The sound set against
// the picture (SimplePacketizerReader::notePictureLossEnd) took the outcome of an earlier loss for a later one, and
// compared its own step with the picture's move, which is short of what was lost where the order count bridged part
// of the loss.
void MPEGStreamReader::endLoss(const int outcome)
{
    m_lossOutcome = outcome;
    m_outcomeLostTime = m_lossLostTime;
    m_outcomeFromCount = m_lossFromCount;
    m_outcomeLostCount = m_lossLostCount;
}

// A clean hole of the source's picture times is no loss here (LOSS_MARK_CLEAN): no data is missing, the order count
// runs on through it, and the picture after it, an I picture of H.264 that is no IDR or a CRA picture of HEVC, does not
// start the count again as after a loss, nor is its depth left unlearned.
bool MPEGStreamReader::lossBefore(const int64_t atByte) const
{
    // a later file of a join is counted on its own: a loss of the file before is not taken into it
    if (m_afterLoss && !m_lossClean && !afterJoinStart(atByte))
        return true;
    for (const LossMark& mark : m_lossMarks)
    {
        if (mark.atByte > atByte)
            break;
        if ((mark.kind & 3) == LOSS_MARK_AFTER && !mark.clean &&
            (m_lossJoinByte <= m_lastPictureByte || mark.atByte >= m_lossJoinByte))
            return true;
    }
    return false;
}

void MPEGStreamReader::notePicture(const int64_t atByte, const int64_t pts, const int64_t dts)
{
    m_recentPictures[m_recentNext] = PictureAt{atByte, pts, dts};
    m_recentNext = (m_recentNext + 1) % RECENT_PICTURES;
    m_holePictures[m_holeNext] = PictureAt{atByte, pts, dts};
    m_holeNext = (m_holeNext + 1) % HOLE_PICTURES;
    // (a pass over the stream before the mux, as the HEVC reader makes into a transport stream, notes its pictures
    // at no byte: the latest time shown is that of the data read from here)
    if (atByte < m_lastPictureByte || atByte < 0)
        m_shownMax = INT64_MIN;
    m_lastPictureByte = atByte;
    if (pts != INT64_MIN)
    {
        m_lastPicturePts = pts;
        if (atByte >= 0)
            m_shownMax = (std::max)(m_shownMax, pts);
    }
}

void MPEGStreamReader::takeLossMarks(const int64_t atByte, const int64_t pts, const LossMark*& ofThis,
                                     const LossMark*& beforeOfThis, size_t& taken)
{
    if (afterJoinStart(atByte))
    {
        if (m_afterLoss)
            endLoss(-1);  // the loss is not taken into the later file
        m_afterLoss = false;
        m_lossBeforeMark = LossMark{-1, 0, 0, 0, 0};  // nor a PES of it before a later loss
        m_baseCandidates.clear();
        m_baseDtsCandidates.clear();
        while (!m_lossMarks.empty() && m_lossMarks.front().atByte < m_lossJoinByte)
            m_lossMarks.erase(m_lossMarks.begin());
        m_unevenCandidates.clear();
        m_unevenOpen = false;
        m_unevenAhead = m_unevenUnsaid = 0;
        while (!m_unevenMarks.empty() && m_unevenMarks.front().atByte < m_lossJoinByte)
            m_unevenMarks.erase(m_unevenMarks.begin());
    }
    ofThis = beforeOfThis = nullptr;
    int64_t ofThisAt = -1;
    int64_t beforeAt = -1;
    for (taken = 0; taken < m_lossMarks.size() && m_lossMarks[taken].atByte <= atByte; ++taken)
    {
        const LossMark& mark = m_lossMarks[taken];
        // the PES the picture commences in is the one that begins last: a mark of an earlier PES is none of it
        const bool before = (mark.kind & 3) == LOSS_MARK_BEFORE;
        if ((mark.kind & 3) == LOSS_MARK_AFTER && !mark.clean)
        {
            if (!m_afterLoss)
            {
                m_lossLostTime = 0;
                m_lossLostCount = 0;
                // the count at the PES right before it (where that PES is not known, the loss is this mark's last
                // packet only)
                m_lossFromCount = m_lossBeforeMark.atByte >= 0 && m_lossBeforeMark.atByte < mark.atByte
                                      ? (std::min)(m_lossBeforeMark.lost, mark.lost - 1)
                                      : mark.lost - 1;
            }
            // the decoding times across the loss less the pictures read between (the PES before it holds them)
            int64_t pictures = 0;
            for (const PictureAt& picture : m_recentPictures)
                if (picture.byte >= m_lossBeforeMark.atByte && picture.byte < mark.atByte && picture.pts != INT64_MIN)
                    ++pictures;
            if (m_lossLostTime >= 0 && m_lossBeforeMark.atByte >= 0 && m_lossBeforeMark.atByte < mark.atByte &&
                ((m_lossBeforeMark.kind | mark.kind) & LOSS_MARK_UNTIMED) == 0 && m_pcrIncPerFrame > 0)
                m_lossLostTime += (std::max)(mark.dts - m_lossBeforeMark.dts - pictures * m_pcrIncPerFrame, int64_t{0});
            else
                m_lossLostTime = -1;
            m_lossLostCount = (std::max)(m_lossLostCount, mark.lost);
        }
        else if (before && !mark.clean)
            m_lossBeforeMark = mark;
        if (mark.atByte > m_lastPictureByte && mark.atByte >= (before ? beforeAt : ofThisAt))
        {
            (before ? beforeOfThis : ofThis) = &mark;
            (before ? beforeAt : ofThisAt) = mark.atByte;
        }
        if ((mark.kind & 3) == LOSS_MARK_BEFORE && mark.atByte <= m_lastPictureByte && !m_afterLoss &&
            (mark.kind & LOSS_MARK_UNTIMED) == 0 && mark.clean)
        {
            // those of a clean hole come after the times after it settled: further back
            if (const PictureAt* picture = holePictureAt(mark.atByte); picture != nullptr)
            {
                m_baseCandidates.push_back(mark.pts - picture->pts);
                m_baseDtsCandidates.push_back(mark.dts - picture->dts);
            }
        }
        else if ((mark.kind & 3) == LOSS_MARK_BEFORE && mark.atByte <= m_lastPictureByte && !m_afterLoss &&
                 (mark.kind & LOSS_MARK_UNTIMED) == 0)
        {
            // a picture read before: the first at or after the mark, where what is kept of them reaches back before
            // it (a second field gives none)
            bool reaches = false;
            for (int i = 0; i < RECENT_PICTURES; ++i)
            {
                const PictureAt& picture = m_recentPictures[(m_recentNext + i) % RECENT_PICTURES];
                if (picture.byte < 0)
                    continue;
                if (picture.byte < mark.atByte)
                    reaches = true;
                else
                {
                    if (reaches && picture.pts != INT64_MIN)
                    {
                        m_baseCandidates.push_back(mark.pts - picture.pts);
                        m_baseDtsCandidates.push_back(mark.dts - picture.dts);
                    }
                    break;
                }
            }
        }
        if ((mark.kind & 3) == LOSS_MARK_AFTER && !m_afterLoss)
        {
            // how the count stood before the loss: as most of the pictures before it say (the last one before a key
            // picture can be held to its decoding time, see H264StreamReader)
            m_afterLoss = true;
            m_lossDtsMoved = false;
            m_lossAt = pts;
            m_lossClean = mark.clean;
            std::sort(m_baseCandidates.begin(), m_baseCandidates.end());
            std::sort(m_baseDtsCandidates.begin(), m_baseDtsCandidates.end());
            m_lossBaseKnown = !m_baseCandidates.empty();
            if (m_lossBaseKnown)
            {
                m_lossBase = m_baseCandidates[m_baseCandidates.size() / 2];
                m_lossBaseDts = m_baseDtsCandidates[m_baseDtsCandidates.size() / 2];
            }
            m_baseCandidates.clear();
            m_baseDtsCandidates.clear();
        }
    }
    const int64_t latest = (std::max)(ofThisAt, beforeAt);
    if (ofThis != nullptr && ofThisAt < latest)
        ofThis = nullptr;
    if (beforeOfThis != nullptr && beforeAt < latest)
        beforeOfThis = nullptr;
}

void MPEGStreamReader::lossField(const int64_t atByte)
{
    const LossMark* ofThis = nullptr;
    const LossMark* beforeOfThis = nullptr;
    size_t taken = 0;
    if (!m_lossMarks.empty() || m_afterLoss)
        takeLossMarks(atByte, m_lastPicturePts, ofThis, beforeOfThis, taken);
    m_lossMarks.erase(m_lossMarks.begin(), m_lossMarks.begin() + static_cast<std::ptrdiff_t>(taken));
    while (!m_unevenMarks.empty() && m_unevenMarks.front().atByte <= atByte) m_unevenMarks.erase(m_unevenMarks.begin());
    notePicture(atByte, INT64_MIN, 0);
}

// The first picture read at or after atByte, where what is kept of them reaches back before it (a second field: none)
const MPEGStreamReader::PictureAt* MPEGStreamReader::holePictureAt(const int64_t atByte) const
{
    bool reaches = false;
    for (int i = 0; i < HOLE_PICTURES; ++i)
    {
        const PictureAt& picture = m_holePictures[(m_holeNext + i) % HOLE_PICTURES];
        if (picture.byte < 0)
            continue;
        if (picture.byte < atByte)
            reaches = true;
        else
            return reaches && picture.pts != INT64_MIN ? &picture : nullptr;
    }
    return nullptr;
}

// ** A HOLE IN THE SOURCE'S PICTURE TIMES IS KEPT. ** (LOSS_MARK_CLEAN) Where a recorder left out pictures, the times
// of the source step on by the pictures left out while no data is lost, and the sound goes on at its own time: counted
// on, every picture after the hole came early against the sound by what was left out, to the end, without a word. The
// picture now goes on at the time of the source from the first picture after the hole, and says so. Not where the step
// from one picture to the next would be longer than the output allows (setHoleBound: a transport stream allows 0.7 s),
// nor where the reader writes a timing of its own at one rate into the stream (keepsHoles): there the hole is closed as
// before, and a warning says how early the picture comes. ahead: how far the count stands before the time of the
// source; measured: whether it could be told. Each line names the time in the output of the first picture shown after
// the hole: after a hole closed before, that is no longer the source's own (the line said one, the words another).
int64_t MPEGStreamReader::keepHole(const int64_t ahead, const bool measured, const int64_t pts, const int64_t shownFrom)
{
    const auto at = [&](const int64_t t)
    { return floatToTime(static_cast<double>(t + m_timeOffset - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ, ','); };
    if (!measured || m_pcrIncPerFrame <= 0)
    {
        if (m_holesSaid++ < 5)
            LTRACE(LT_WARN, 2,
                   "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                               << "): the source's picture times have a hole before " << at(pts - shownFrom)
                               << " of the output, and where the picture goes on after it cannot be told: it may "
                                  "come early against the sound by as much as the hole.");
        return 0;
    }
    if (ahead <= m_pcrIncPerFrame / 2 || ahead > 10 * INTERNAL_PTS_FREQ)
        return 0;  // the count stands at the time of the source already
    const int64_t move = (ahead + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame * m_pcrIncPerFrame;
    const bool fits = move + m_pcrIncPerFrame <= m_holeBound;
    if (fits && keepsHoles())
    {
        m_lossMoved += move;
        // (counted apart from the warnings: five holes kept said nothing more of an uneven stretch or a hole closed
        // later in the file)
        if (m_holesTold++ < 5)
            LTRACE(LT_INFO, 2,
                   getCodecInfo().displayName
                       << " stream (track " << m_streamIndex << "): the source's picture times have a hole of "
                       << move * 1000 / INTERNAL_PTS_FREQ << " ms before " << at(pts + move - shownFrom)
                       << " of the output, where no data is missing: the picture goes on at its own time there, "
                          "in step with the sound.");
        return move;
    }
    if (m_holesSaid++ < 5)
        LTRACE(LT_WARN, 2,
               "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                           << "): the source's picture times have a hole of " << move * 1000 / INTERNAL_PTS_FREQ
                           << " ms before " << at(pts - shownFrom) << " of the output, "
                           << (fits ? "and the stream is written with a timing of its own at one frame rate"
                                    : "longer than this output allows between two pictures")
                           << ": the hole is closed, and the picture after it comes " << move * 1000 / INTERNAL_PTS_FREQ
                           << " ms early against the sound.");
    return 0;
}

// The pictures shown after a clean hole are marked from the first one read (LOSS_MARK_AFTER) on, and those read after
// it can be shown before it: how much earlier than the picture of the mark after the first one is shown. The line of
// keepHole named the time of that picture, up to the B pictures shown before it later than the end of the hole.
int64_t MPEGStreamReader::holeShownFrom(const LossMark& after) const
{
    int64_t first = after.pts;
    bool from = false;
    for (const LossMark& mark : m_lossMarks)
    {
        if (&mark == &after)
            from = true;
        else if (!from)
            continue;
        else if (!mark.clean || (mark.kind & 3) != LOSS_MARK_TIME)
            break;  // the marks of another hole or a loss
        else if (mark.pts < first && after.pts - mark.pts <= 10 * INTERNAL_PTS_FREQ)
            first = mark.pts;
    }
    return after.pts - first;
}

// ** AND AN UNEVEN STRETCH IS SAID. ** (LOSS_MARK_UNEVEN) Where the source's picture times do not step evenly for a
// while and stand off from the count after it, as after a hole too close to the start or to another one, or a run of
// short pictures, the count is kept, and a warning says how early or late against the sound the picture comes after it.
// Nothing is said where the count stands at the time of the source after it. pts: the picture's presentation time.
//
// ** HALF A FRAME IS SAID ONCE IT ADDS UP. ** A single stretch half a frame off, as where the cadence of telecined
// pictures breaks (a step of a frame and a half: 1502 against 1501 ticks), is no fault worth a word. But such a step
// that comes again moves the picture against the sound each time: at a step of 20 ms every few pictures at 25 fps it
// stood 520 ms early at 12 s, and nothing was said. What the stretches not said move is added up, the steps in the
// other direction taken off, and said once it is more than half a frame and a little; the line says how far all the
// stretches so far moved the picture.
//
// ** EACH STRETCH IS MEASURED AT ITS OWN FIRST PICTURE AFTER IT. ** The marks come in the order of the data, and those
// of the pictures after a stretch reach past the next one: the measure began at the next stretch's marks before it and
// ended at a picture after the stretch before, and stood at 0. It ends at the stretch's own first picture after it now
// (LOSS_MARK_AFTER), read already or not, and the marks of the pictures after that are not looked at.
void MPEGStreamReader::unevenMarks(const int64_t atByte, const int64_t pts)
{
    size_t taken = 0;
    for (; taken < m_unevenMarks.size() && m_unevenMarks[taken].atByte <= atByte; ++taken)
    {
        const LossMark& mark = m_unevenMarks[taken];
        if ((mark.kind & 3) == LOSS_MARK_BEFORE)
        {
            m_unevenOpen = true;
            if (mark.atByte > m_lastPictureByte)
                m_unevenCandidates.push_back(mark.pts - pts);
            else if (const PictureAt* picture = holePictureAt(mark.atByte); picture != nullptr)
                m_unevenCandidates.push_back(mark.pts - picture->pts);
            continue;
        }
        if ((mark.kind & 3) != LOSS_MARK_AFTER || !m_unevenOpen)
            continue;
        m_unevenOpen = false;
        // the picture commences in the PES that begins last: this one, or one read already
        const PictureAt* read = mark.atByte > m_lastPictureByte ? nullptr : holePictureAt(mark.atByte);
        const int64_t count = mark.atByte > m_lastPictureByte ? pts : read != nullptr ? read->pts : INT64_MIN;
        std::sort(m_unevenCandidates.begin(), m_unevenCandidates.end());
        // only where the count followed the times before it: a count at another rate than the source's stands off
        // from them anyway
        if (count != INT64_MIN && !m_unevenCandidates.empty() && m_pcrIncPerFrame > 0 &&
            m_unevenCandidates.back() - m_unevenCandidates.front() <= m_pcrIncPerFrame / 2)
        {
            const int64_t ahead = mark.pts - count - m_unevenCandidates[m_unevenCandidates.size() / 2];
            if (std::llabs(ahead) <= 10 * INTERNAL_PTS_FREQ)
            {
                m_unevenUnsaid += ahead;
                m_unevenAhead += ahead;
            }
            const int64_t all = m_unevenAhead;
            const int64_t bound = m_pcrIncPerFrame / 2 + m_pcrIncPerFrame / 16;
            const bool say = m_unevenUnsaid > bound || -m_unevenUnsaid > bound;
            if (say)
                m_unevenUnsaid = 0;
            if (say && all != 0 && std::llabs(all) <= 10 * INTERNAL_PTS_FREQ && m_holesSaid++ < 5)
                LTRACE(LT_WARN, 2,
                       "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                                   << "): the source's picture times do not step evenly before "
                                   << floatToTime(static_cast<double>(count + m_timeOffset - PTS_CONST_OFFSET) /
                                                      INTERNAL_PTS_FREQ,
                                                  ',')
                                   << ". Its pictures are timed at one rate, so the picture after that comes "
                                   << std::llabs(all) * 1000 / INTERNAL_PTS_FREQ << " ms "
                                   << (all > 0 ? "early" : "late") << " against the sound.");
        }
        m_unevenCandidates.clear();
    }
    m_unevenMarks.erase(m_unevenMarks.begin(), m_unevenMarks.begin() + static_cast<std::ptrdiff_t>(taken));
}

int64_t MPEGStreamReader::lossMove(const int64_t atByte, const bool keyPicture, const int64_t pts, const int64_t dts,
                                   int64_t* dtsMove)
{
    if (dtsMove != nullptr)
        *dtsMove = 0;
    const LossMark* ofThis = nullptr;
    const LossMark* beforeOfThis = nullptr;
    size_t taken = 0;
    takeLossMarks(atByte, pts, ofThis, beforeOfThis, taken);
    const bool timed = ofThis != nullptr && (ofThis->kind & LOSS_MARK_UNTIMED) == 0;
    int64_t move = 0;
    const auto unmoved = [&]
    {
        endLoss(-1);
        if (m_lossSaid++ < 5)
            LTRACE(LT_WARN, 2,
                   "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                               << "): pictures were lost before "
                               << floatToTime(static_cast<double>(m_lossAt + m_timeOffset - PTS_CONST_OFFSET) /
                                                  INTERNAL_PTS_FREQ,
                                              ',')
                               << ", and the time the picture goes on at after them cannot be told: it may come "
                                  "early by as much as was lost.");
    };
    // ** A TIME OF DECODING IS MEASURED ON THE DECODING TIMES. ** A Video for Windows track in Matroska gives each
    // block its decoding time. Measured on the presentation times, the pictures before the loss stood a frame off by
    // turns where B pictures are shown before the pictures sent ahead of them, and the move came short by up to two
    // frames.
    const bool byDecoding = timed && (ofThis->kind & LOSS_MARK_DECODE_TIME) != 0;
    // after a clean hole every picture is whole: the first one with a time goes on at it, where it is shown after
    // every picture read before it. That is the first picture after the hole, as its marks come before it is read
    // (AbstractDemuxer::heldTail); where they came later, a picture shown before one read before it, moved, was shown
    // after it, or at the same time: the next one that begins a run of pictures shown after all before.
    if (m_afterLoss && (keyPicture || (m_lossClean && timed && pts > m_shownMax)))
    {
        // the group begins anew here
        m_afterLoss = false;
        const bool clean = m_lossClean;
        m_lossClean = false;
        const int64_t ahead = !timed       ? 0
                              : byDecoding ? ofThis->dts - dts - m_lossBaseDts
                                           : ofThis->pts - pts - m_lossBase;
        if (clean)
            move = keepHole(ahead, timed && m_lossBaseKnown, pts, timed ? holeShownFrom(*ofThis) : 0);
        else if (!timed || !m_lossBaseKnown || m_pcrIncPerFrame <= 0)
            unmoved();
        else
            endLoss(ahead <= 10 * INTERNAL_PTS_FREQ ? 1 : -1);
        if (!clean && m_lossOutcome == 1 && ahead > m_pcrIncPerFrame / 2)
        {
            move = (ahead + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame * m_pcrIncPerFrame;
            m_lossMoved += move;
            LTRACE(
                LT_INFO, 2,
                getCodecInfo().displayName
                    << " stream (track " << m_streamIndex << "): pictures were lost before "
                    << floatToTime(static_cast<double>(m_lossAt + m_timeOffset - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ,
                                   ',')
                    << "; from "
                    << floatToTime(
                           static_cast<double>(pts + move + m_timeOffset - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ, ',')
                    << " the picture goes on at its own time, " << move * 1000 / INTERNAL_PTS_FREQ << " ms later.");
        }
        // the decoding times: where the presentation time kept its place, they can stand early by the pictures
        // lost, the time a decoder holds each picture growing by as much (to the end where no IDR picture comes)
        const int64_t dtsAhead = timed ? ofThis->dts - (dts + move) - m_lossBaseDts : 0;
        // (after a clean hole only where the picture went on at its time: a hole closed or bridged stays as it was)
        if (dtsMove != nullptr && timed && m_lossBaseKnown && m_pcrIncPerFrame > 0 && dtsAhead > m_pcrIncPerFrame / 2 &&
            dtsAhead <= 10 * INTERNAL_PTS_FREQ && (!clean || move > 0))
            *dtsMove = (dtsAhead + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame * m_pcrIncPerFrame;
    }
    else if (m_afterLoss && dtsMove != nullptr && timed && !byDecoding && m_lossBaseKnown && !m_lossDtsMoved &&
             m_pcrIncPerFrame > 0)
    {
        // a picture after the loss shown at its own time already (the order count bridged it): the decoding times
        // go on at theirs from here, not only from the next key picture
        const int64_t ahead = ofThis->pts - pts - m_lossBase;
        const int64_t dtsAhead = ofThis->dts - dts - m_lossBaseDts;
        if (std::llabs(ahead) <= m_pcrIncPerFrame / 2 && dtsAhead > m_pcrIncPerFrame / 2 &&
            dtsAhead <= 10 * INTERNAL_PTS_FREQ)
        {
            *dtsMove = (dtsAhead + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame * m_pcrIncPerFrame;
            m_lossDtsMoved = true;
        }
    }
    if (m_afterLoss && pts - m_lossAt > 10 * INTERNAL_PTS_FREQ)
    {
        m_afterLoss = false;  // no key picture within 10 s: the marks have ended
        if (m_lossClean)
            keepHole(0, false, m_lossAt);
        else
            unmoved();
        m_lossClean = false;
    }
    // a move of the decoding times keeps them at or before the time the picture is shown
    if (dtsMove != nullptr && *dtsMove > 0 && dts + move + *dtsMove - m_pcrIncPerFrame * getFrameDepth() > pts + move)
    {
        *dtsMove = 0;
        m_lossDtsMoved = false;
    }
    // the cadence of pulldown marks is counted anew from a move (checkPulldownSync)
    if (move > 0 || (dtsMove != nullptr && *dtsMove > 0))
        m_testPulldownDts = 0;
    // the PES before a loss that this picture commences in
    const int64_t dtsMoved = dts + move + (dtsMove != nullptr ? *dtsMove : 0);
    if (beforeOfThis != nullptr && (beforeOfThis->kind & LOSS_MARK_UNTIMED) == 0 && !m_afterLoss)
    {
        m_baseCandidates.push_back(beforeOfThis->pts - (pts + move));
        m_baseDtsCandidates.push_back(beforeOfThis->dts - dtsMoved);
    }
    if (!m_unevenMarks.empty() || m_unevenOpen)
        unevenMarks(atByte, pts + move);
    notePicture(atByte, pts + move, dtsMoved);
    m_lossMarks.erase(m_lossMarks.begin(), m_lossMarks.begin() + static_cast<std::ptrdiff_t>(taken));
    return move;
}

int MPEGStreamReader::flushPacket(AVPacket& avPacket)
{
    m_eof = true;
    m_cachedMarker = nullptr;  // flush repoints m_curPos/m_bufEnd directly
    m_scanHighWater = nullptr;
    avPacket.codec = this;
    avPacket.duration = 0;
    avPacket.data = nullptr;
    avPacket.size = 0;
    avPacket.flags = m_flags;
    avPacket.stream_index = m_streamIndex;
    avPacket.codecID = getCodecInfo().codecID;

    if (m_tmpBufferLen > 0)
    {
        m_curPos = m_tmpBuffer;
        m_bufEnd = m_tmpBuffer + m_tmpBufferLen;
        countUnits(m_curPos, m_bufEnd);
        const int isNal = bufFromNAL();
        int decodeRez = 0;
        if (isNal)
        {
            m_shortStartCodes = isNal < 4;
            // decodeNal already refuses to decode anything at or before m_lastDecodedPos. The guard
            // that used to stand here duplicated that test with m_curPos as it was BEFORE
            // storeBufferRest moved the buffer tail to the front of m_tmpBuffer, compared against an
            // m_lastDecodedPos that HAD been rebased by the same move. Comparing the two therefore
            // always passed, and passing it cleared m_lastDecodedPos, which defeated the real guard
            // below as well. The result was that the last access unit of a stream was decoded a
            // second time: counted twice, and its timings advanced once too often, which split the
            // final access unit across two PES and left the track one frame too long.
            decodeRez = decodeNal(m_curPos + isNal);
        }
        if (decodeRez == 0)
        {
            avPacket.data = m_tmpBuffer;
            avPacket.size = static_cast<int>(m_tmpBufferLen);
        }
    }

    avPacket.pts = m_curPts + m_timeOffset;
    avPacket.dts = pictureDts();  // shift dts back

    string message = "Processed ";
    message += int32ToStr(m_totalFrameNum - m_framesLeftOut);
    message += " video frames";
    LTRACE(LT_DEBUG, 0, message);
    LTRACE(LT_INFO, 2, message);
    m_processedBytes += avPacket.size;
    if (StreamReport::wanted)
        m_report.bytes(avPacket.dts, avPacket.size);
    return static_cast<int>(m_tmpBufferLen);
}

void MPEGStreamReader::giveStreamReport()
{
    if (m_reportGiven || m_report.empty())
        return;
    m_reportGiven = true;
    std::ostringstream heading;
    heading << "Stream report, track " << m_streamIndex << " (" << getCodecInfo().displayName << ", "
            << getStreamWidth() << "x" << getStreamHeight();
    if (m_fps > 0)
        heading << ", " << doubleToStr(m_fps, 3) << " fps";
    heading << "):";
    StreamReport::give(heading.str(), m_report.lines(m_fps, getInterlaced()));
}

int64_t MPEGStreamReader::pictureDts()
{
    const int64_t dts = m_curDts + m_timeOffset - m_pcrIncPerFrame * getFrameDepth();
    if (m_catchUpStep == 0)
        return dts;
    if (m_curDts == m_catchUpCurDts)
        return m_catchUpDts;  // the same picture again: its packets share one time
    const int64_t next = m_catchUpDts + m_catchUpStep;
    if (dts >= next)
    {
        m_catchUpStep = 0;  // caught up
        return dts;
    }
    // Never after the time the picture is shown
    m_catchUpDts = (std::min)(next, m_curPts + m_timeOffset);
    m_catchUpCurDts = m_curDts;
    return m_catchUpDts;
}

// A deeper pyramid moves every decoding time from here on further back, behind the times the pictures before were
// already given: taken at once, the decoding time went back (by a frame for each level more), which a decoder cannot
// follow. The new period's pictures are shown no earlier than its first, and that is a frame or more after the last
// decoding time given, so the depth's growth of k frames fits there: the next k pictures take steps of 1/(k+1)
// frame, after which the times are those of the new depth.
void MPEGStreamReader::deepenAfterOutput(const int depthBefore)
{
    const int grown = getFrameDepth() - depthBefore;
    if (grown <= 0 || m_totalFrameNum == 0)
        return;  // nothing was given a time yet: the new depth holds from the first picture
    if (m_catchUpStep == 0)
    {
        m_catchUpDts = m_curDts + m_timeOffset - m_pcrIncPerFrame * depthBefore;
        m_catchUpCurDts = m_curDts;
    }
    m_catchUpStep = (std::max)(int64_t{1}, m_pcrIncPerFrame / (grown + 1));
}

void MPEGStreamReader::onShiftBuffer(int offset) {}

void MPEGStreamReader::storeBufferRest()
{
    onShiftBuffer(static_cast<int>(m_curPos - m_tmpBuffer));
    memmove(m_tmpBuffer, m_curPos, m_bufEnd - m_curPos);
    m_tmpBufferLen = static_cast<int>(m_bufEnd - m_curPos);
    if (m_lastDecodedPos > m_curPos)
        m_lastDecodedPos = m_tmpBuffer + (m_lastDecodedPos - m_curPos);
    else
        m_lastDecodedPos = nullptr;
    if (m_cachedMarker > m_curPos)
        m_cachedMarker = m_tmpBuffer + (m_cachedMarker - m_curPos);
    else
        m_cachedMarker = nullptr;
    if (m_scanHighWater > m_curPos)
        m_scanHighWater = m_tmpBuffer + (m_scanHighWater - m_curPos);
    else
        m_scanHighWater = nullptr;
    if (m_joinPos >= m_curPos)
        m_joinPos = m_tmpBuffer + (m_joinPos - m_curPos);
    else
        m_joinPos = nullptr;
    m_curPos = m_bufEnd;
}

int MPEGStreamReader::readPacket(AVPacket& avPacket)
{
    // LTRACE(LT_DEBUG, 0, "MPEGStreamReader::readPacket");
    avPacket.codec = this;
    avPacket.flags = m_flags;
    avPacket.stream_index = m_streamIndex;
    avPacket.codecID = getCodecInfo().codecID;

    avPacket.duration = 0;
    avPacket.data = nullptr;
    avPacket.size = 0;
    avPacket.pts = m_curPts + m_timeOffset;
    avPacket.dts = pictureDts();  // shift dts back
    const uint8_t* prevPos = m_curPos;
    if (!m_syncToStream)
    {
        uint8_t* nal = NALUnit::findNALWithStartCode(m_curPos, m_bufEnd, m_longCodesAllowed);
        if (nal != m_bufEnd)
        {
            m_syncToStream = true;
            m_curPos = nal;
        }
        else
            m_curPos = m_bufEnd;
        const int bytesProcessed = static_cast<int>(m_curPos - prevPos);
        m_processedBytes += bytesProcessed;
        prevPos = m_curPos;
        if (!m_syncToStream)
            return NEED_MORE_DATA;
    }

    // Existence check: is a complete unit buffered? The result position is not needed,
    // only whether one exists. Cached across calls so the chunked emission of a NAL larger
    // than MAX_AV_PACKET_SIZE does not re-walk its whole tail on every call (quadratic in
    // the NAL size), and a refill only rescans the new bytes.
    uint8_t* const scanStartA = (std::min)(m_curPos + 3, m_bufEnd);
    if (!(m_cachedMarker && m_cachedMarker >= scanStartA + 2 && m_cachedMarker < m_bufEnd))
    {
        uint8_t* from = scanStartA;
        if (!m_cachedMarker && m_scanHighWater && m_scanHighWater <= m_bufEnd && m_scanHighWater - 3 > from)
            from = m_scanHighWater - 3;  // nothing before the old buffer end: rescan only the tail
        uint8_t* nextNal = NALUnit::findNALWithStartCode(from, m_bufEnd, m_longCodesAllowed);
        if (nextNal == m_bufEnd)
        {
            m_cachedMarker = nullptr;
            m_scanHighWater = m_bufEnd;
            storeBufferRest();
            return NEED_MORE_DATA;
        }
        m_cachedMarker = markerFromResult(nextNal);
        m_scanHighWater = nullptr;
    }

    int isNal = bufFromNAL();
    if (isNal)
    {
        // decodeNal can rewrite the SPS/VPS in place and SHIFT the buffer tail
        // (updateStreamFps), which would leave the cached positions stale. Drop them;
        // the cache only needs to survive the mid-NAL chunk calls, which skip this block.
        m_cachedMarker = nullptr;
        m_scanHighWater = nullptr;

        const int64_t prevDts = m_curDts;
        m_shortStartCodes = isNal < 4;
        int rez;
        while (true)
        {
            rez = decodeNal(m_curPos + isNal);
            if (rez != UNIT_SKIPPED)
                break;
            uint8_t* nal = NALUnit::findNALWithStartCode(m_curPos + isNal, m_bufEnd, m_longCodesAllowed);
            // assert(nal < findEnd); // if unit is skipped, next unit MUST be in buffer

            countUnitBytes(m_curPos, nal - m_curPos, isNal);
            m_processedBytes += nal - m_curPos;
            prevPos = m_curPos = nal;
            if (nal == m_bufEnd)
            {
                rez = NOT_ENOUGH_BUFFER;
                m_syncToStream = false;
                break;
            }
            isNal = bufFromNAL();
        }

        if (rez == NOT_ENOUGH_BUFFER)
        {
            storeBufferRest();
            m_lastDecodedPos = nullptr;
            return NEED_MORE_DATA;
        }
        if (prevDts != m_curDts)
        {
            // stream interleaving is allowed during one stream packet

            avPacket.pts = m_curPts + m_timeOffset;
            avPacket.dts = pictureDts();  // shift dts back to 1 frame;
            if (isIFrame())
                avPacket.flags |= AVPacket::IS_IFRAME;
            if (isPriorityData(&avPacket))
                avPacket.flags |= AVPacket::PRIORITY_DATA;
            if (m_spsPpsFound)
                avPacket.flags |= AVPacket::IS_SPS_PPS_IN_GOP;

            return 0;  // return zero AV packet for new frame
        }
    }
    uint8_t* findEnd = (std::min)(m_bufEnd, m_curPos + MAX_AV_PACKET_SIZE);
    uint8_t* nal = NALUnit::findNALWithStartCode(m_curPos + isNal, findEnd, m_longCodesAllowed);

    if (nal == findEnd)
    {
        if (nal[0] == 1 && nal[-1] == 0 && nal[-2] == 0)
        {
            nal -= 2;
            if (nal[-1] == 0)
                nal--;
        }
        else if (nal[0] == 0 && nal[-1] == 0)
        {
            nal--;
            if (nal[-1] == 0)
                nal--;
        }
    }

    const int bytesProcessed = static_cast<int>(nal - prevPos);
    countUnitBytes(m_curPos, nal - m_curPos, isNal);
    avPacket.data = m_curPos;
    avPacket.size = bytesProcessed;
    avPacket.pts = m_curPts + m_timeOffset;
    avPacket.dts = pictureDts();  // shift dts back
    if (isIFrame())
        avPacket.flags |= AVPacket::IS_IFRAME;
    if (isPriorityData(&avPacket))
        avPacket.flags |= AVPacket::PRIORITY_DATA;
    if (m_spsPpsFound)
        avPacket.flags |= AVPacket::IS_SPS_PPS_IN_GOP;

    m_curPos = nal;

    m_tmpBufferLen = 0;
    m_processedBytes += avPacket.size;
    if (StreamReport::wanted)
        m_report.bytes(avPacket.dts, avPacket.size);

    return 0;
}

int MPEGStreamReader::bufFromNAL() const
{
    if (m_bufEnd - m_curPos < (3 + (m_longCodesAllowed ? 1 : 0)))
        return 0;
    if (m_curPos[0] == 0 && m_curPos[1] == 0)
    {
        if (m_longCodesAllowed && m_curPos[2] == 0 && m_curPos[3] == 1)
            return 4;
        if (m_curPos[2] == 1)
            return 3;
    }
    return 0;
}

/*
int MPEGStreamReader::bufFromNAL(const uint8_t* buff, const uint8_t* bufEnd, bool longCodesAllowed) {
        if (bufEnd - buff < 4)
                return false;
        if (buff[0] == 0 && buff[1] == 0) {
                if (longCodesAllowed && buff[2] == 0 && buff[3] == 1 )
                        return 4;
                else if (buff[2] == 1)
                        return 3;
                else
                        return 0;
        }
        else
                return 0;
}
*/

int64_t MPEGStreamReader::getProcessedSize() { return m_processedBytes; }

// ** WHAT A READER CANNOT USE IS COUNTED WHERE IT GOES THROUGH THE UNITS, NOT WHERE THE DATA ARRIVES. ** A track named
// as another codec than the file holds came out as "video" when one parameter set of the right type turned up by
// chance: DTS read as HEVC gave 2,633 "pictures" and "Mux successful". Every unit passes here once, in the packets
// readPacket sends (or skips) and in the rest flushPacket sends, from whatever source: a raw file, a transport stream,
// MP4 or Matroska. The bytes before the first start code are not in a unit and are not counted at all.
void MPEGStreamReader::countUnitBytes(const uint8_t* pos, const int64_t len, const int startCodeLen)
{
    if (startCodeLen > 0)
    {
        m_unusableBytes += overLongUnitBytes();
        int maxLen = 0;
        m_unitUnusable = len > startCodeLen && unusableUnit(pos + startCodeLen, pos + len, maxLen);
        m_unitMaxLen = maxLen;
        m_unitLen = -startCodeLen;
        m_unitStartCodeLen = startCodeLen;
        m_unitOpen = true;
    }
    if (!m_unitOpen)
        return;
    m_unitBytes += len;
    m_unitLen += len;
    if (m_unitUnusable)
        m_unusableBytes += len;
}

void MPEGStreamReader::countUnits(const uint8_t* from, const uint8_t* end)
{
    for (const uint8_t* p = from; p < end;)
    {
        int startCodeLen = 0;
        if (end - p >= 3 && p[0] == 0 && p[1] == 0)
        {
            if (p[2] == 1)
                startCodeLen = 3;
            else if (m_longCodesAllowed && end - p >= 4 && p[2] == 0 && p[3] == 1)
                startCodeLen = 4;
        }
        const uint8_t* next = NALUnit::findNALWithStartCode(const_cast<uint8_t*>(p + (startCodeLen ? startCodeLen : 1)),
                                                            const_cast<uint8_t*>(end), m_longCodesAllowed);
        countUnitBytes(p, next - p, startCodeLen);
        p = next;
    }
}

int64_t MPEGStreamReader::overLongUnitBytes() const
{
    return m_unitOpen && !m_unitUnusable && m_unitMaxLen > 0 && m_unitLen > m_unitMaxLen
               ? m_unitLen + m_unitStartCodeLen
               : 0;
}

int64_t MPEGStreamReader::getUnusableBytes() const { return m_unusableBytes + overLongUnitBytes(); }

MPEGStreamReader::UnitHead::UnitHead(const uint8_t* unit, const uint8_t* end, const int headerBytes)
{
    const uint8_t* const last = (std::min)(end, unit + sizeof(m_data));
    const int len = last > unit ? NALUnit::decodeNAL(unit, last, m_data, sizeof(m_data)) : 0;
    m_bits = len > 0 ? len * 8 : 0;
    m_pos = headerBytes * 8;
}

bool MPEGStreamReader::UnitHead::readBit(int& value)
{
    if (m_pos >= m_bits)
        return false;
    value = (m_data[m_pos / 8] >> (7 - m_pos % 8)) & 1;
    m_pos++;
    return true;
}

bool MPEGStreamReader::UnitHead::skipBits(const int n)
{
    m_pos += n;
    return m_pos <= m_bits;
}

bool MPEGStreamReader::UnitHead::readUe(uint32_t& value)
{
    int zeros = 0;
    int bit = 0;
    for (;;)
    {
        if (!readBit(bit))
            return false;
        if (bit)
            break;
        if (++zeros > 31)
            return false;
    }
    uint64_t v = 0;
    for (int i = 0; i < zeros; i++)
    {
        if (!readBit(bit))
            return false;
        v = (v << 1) | static_cast<uint64_t>(bit);
    }
    v += (uint64_t{1} << zeros) - 1;
    if (v > 0xFFFFFFFFull)
        return false;
    value = static_cast<uint32_t>(v);
    return true;
}

int MPEGStreamReader::decodeNal(uint8_t* buff)
{
    int rez = 0;
    if (buff > m_lastDecodedPos)
    {
        rez = intDecodeNAL(buff);
        if (rez != 0)
        {
            // m_skippedNal.clear();
            return rez;
        }
        if (m_lastDecodedPos < buff)
            m_lastDecodedPos = buff;
    }

    // if (!m_skippedNal.empty() && buff == m_skippedNal[0])
    if (skipNal(buff))
    {
        // m_skippedNal.erase(m_skippedNal.begin());
        return UNIT_SKIPPED;
    }
    return rez;
}

#define abs_(a, b) ((a) >= (b) ? (a) - (b) : (b) - (a))
void MPEGStreamReader::updateFPS(void* curNALUnit, uint8_t* buff, uint8_t* nextNal, const int oldSPSLen)
{
    double spsFps = getStreamFPS(curNALUnit);
    spsFps = correctFps(spsFps);
    // A rate no video has, as a damaged header gives (one picture in 30 years): taken as it stood, every picture
    // lasted that long, and a transport stream was filled with clock references without end, gigabytes a minute. It
    // is set aside as if the stream gave none.
    static constexpr double MIN_STREAM_FPS = 0.1;
    static constexpr double MAX_STREAM_FPS = 1000.0;
    if (spsFps != 0.0 && !(spsFps >= MIN_STREAM_FPS && spsFps <= MAX_STREAM_FPS))
    {
        if (!m_badFpsSaid)
            LTRACE(LT_WARN, 2,
                   "Warning: the " << getCodecInfo().displayName << " stream gives a frame rate of " << spsFps
                                   << ", which no video has. It is left aside, as if the stream gave none.");
        m_badFpsSaid = true;
        spsFps = 0.0;
    }
    if (spsFps == 0.0 && m_fps == 0.0)
    {
        setFPS(fallbackFps(curNALUnit));
        if (m_packetFps > 0.0)
            LTRACE(LT_INFO, 2,
                   "This " << getCodecInfo().displayName
                           << " stream doesn't contain fps value. Muxing fps is absent too. Set muxing FPS to " << m_fps
                           << ", the rate the times of its pictures in the container give. fps= on the "
                           << "track's line sets another.");
        else
            LTRACE(LT_INFO, 2,
                   "This " << getCodecInfo().displayName
                           << " stream doesn't contain fps value. Muxing fps is absent too. Set muxing FPS to default "
                              "25.0 value.");
    }
    else if (m_fps == 0.0)
    {
        setFPS(spsFps);
        LTRACE(LT_INFO, 2,
               getCodecInfo().displayName << " muxing fps is not set. Get fps from stream. Value: " << spsFps);
    }
    else if (spsFps != 0.0 && m_fpsFromContainer && abs_(m_fps, spsFps) <= spsFps * 0.001)
    {
        // The container's rate is the stream's own as nearly as its timestamps can say it: an MP4 time scale often
        // cannot express 29.97 or 23.976 exactly. It used to be taken as if fps= had asked for it, so the stream's
        // timing was rewritten to it and every picture retimed. The stream's own rate is kept; a real difference,
        // a speed change a container states on purpose, is still followed below.
        setFPS(spsFps);
        m_fpsFromContainer = false;
    }
    else if (spsFps != 0.0 && m_fpsFromContainer && abs_(m_fps, 2 * spsFps) <= 2 * spsFps * 0.001 &&
             interlacedForRate(curNALUnit))
    {
        // ** A RATE OF FIELDS FROM THE CONTAINER. ** A Matroska writer that takes the fields of an interlaced stream
        // for its frames gives the duration of a field as DefaultDuration: twice the stream's rate, 59.94 for 29.97.
        // As a speed change stated on purpose it was followed, and the video played at twice its speed. Of an
        // interlaced stream the stream's own rate is kept (MatroskaDemuxer::getTrackFps also reads the block times).
        LTRACE(LT_INFO, 2,
               "The container gives " << m_fps << " fps for this interlaced " << getCodecInfo().displayName
                                      << " stream, the rate of its fields; its own rate, " << spsFps
                                      << " fps, is kept. fps= on the track's line sets another.");
        setFPS(spsFps);
        m_fpsFromContainer = false;
    }
    else if (spsFps != 0.0 && abs_(m_fps, spsFps) > EPSILON)
    {
        if (m_isFirstFpsWarn)
        {
            LTRACE(LT_INFO, 2,
                   getCodecInfo().displayName << " manual defined fps doesn't equal to stream fps. Change "
                                              << getCodecInfo().displayName << " fps from " << spsFps << " to "
                                              << m_fps);
            m_isFirstFpsWarn = false;
        }
        // The speed of the video is changed here where fps= of the line asks for another rate than the stream has.
        // Not where the rate is that of the container, whose times the other tracks of the file are on already, and
        // not where pulldown is taken out, which leaves the video as long as it was.
        if (!m_fpsFromContainer && !m_removePulldown && m_speedChangedFrom == 0.0)
            m_speedChangedFrom = spsFps;
        updateStreamFps(curNALUnit, buff, nextNal, oldSPSLen);
    }
    else if (spsFps == 0.0)
    {
        if (m_isFirstFpsWarn)
        {
            LTRACE(LT_INFO, 2, getCodecInfo().displayName << " stream doesn't contain fps field. Muxing fps=" << m_fps);
            m_isFirstFpsWarn = false;
        }
    }
    updateStreamAR(curNALUnit, buff, nextNal, oldSPSLen);
}

double MPEGStreamReader::fallbackFps(void* curNalUnit)
{
    if (m_packetFps < 0.0)
    {
        m_packetFps = 0.0;
        // A field coded stream may carry a PES for each field, whose times give the field rate: it keeps the default,
        // unless the demuxer can tell the fields from the frames, as it can for H.264 (a field pair is one picture
        // there, see TSDemuxer::getTrackPacketFps). An interlaced stream coded as frames (MBAFF) has one time for each
        // frame, as a progressive one: it was given 25 all the same, and an interlaced 29.97 stream played 17 % slow.
        if (m_packetFpsSource)
            m_packetFps = correctFps(m_packetFpsSource(interlacedBy(curNalUnit) && !codesFramesOnly(curNalUnit)));
    }
    return m_packetFps > 0.0 ? m_packetFps : 25.0;
}

double MPEGStreamReader::headerFps(const double streamFps)
{
    if (m_fps != 0.0)
        return m_fps;
    return streamFps > 0.0 ? streamFps : fallbackFps();
}

void MPEGStreamReader::checkPulldownSync()
{
    // Film reaches 29.97 with fields repeated, five fields for four pictures (1.25), and 59.94 with frames repeated,
    // five frames for two pictures (2.5). Only the first was checked, so film at 59.94 gave a warning every few
    // seconds. The cadence is the one the two times are nearer to: above 1.875 it is the second.
    // Both times count from the first picture: the decoding time does not start at 0, and its start counted as a
    // mistiming of its own. They count again when the frame step changes, as it does when the film rate is found:
    // the times before were in steps of the other rate.
    if (m_pcrIncPerFrame != m_pulldownStep)
    {
        m_pulldownStep = m_pcrIncPerFrame;
        m_testPulldownDts = 0;
    }
    if (m_testPulldownDts == 0)
        m_pulldownDtsStart = m_curDts;
    const int64_t curDts = m_curDts - m_pulldownDtsStart;
    if (curDts < 2 * INTERNAL_PTS_FREQ)
        return;  // the cadence of the first pictures is not yet the stream's
    const bool repeatedFrames = m_testPulldownDts * 8 > curDts * 15;
    int64_t asyncValue = repeatedFrames ? curDts * 5 - m_testPulldownDts * 2 : curDts * 5 - m_testPulldownDts * 4;
    if (asyncValue < 0)
        asyncValue = -asyncValue;
    // a picture shown two or three times is half a picture away from the average of the two, either way
    if (repeatedFrames)
        asyncValue = (std::max)(int64_t{0}, asyncValue - 5 * 2 * m_pcrIncPerFrame);

    // A stream without one pulldown mark has nothing irregular to warn of: its pictures are shown for one frame each,
    // the times never part, and delPulldown leaves it as it is. Its times were compared with fps/1.25 all the same, and
    // a stream of plain 23.976 or 29.97 got up to 5 warnings of irregular pulldown marks.
    if (m_pulldownMarkSeen && m_testPulldownDts != 0 && asyncValue > 5 * MAX_PULLDOWN_ASYNC * m_pulldownWarnCnt)
    {
        LTRACE(LT_ERROR, 2,
               "Warning! Source stream contain irregular pulldown marks. Mistiming between original fps and "
               "fps/"
                   << (repeatedFrames ? "2.5" : "1.25") << " (without pulldown) exceeds " << (asyncValue / 5000000ll)
                   << "ms.");
        m_pulldownWarnCnt *= 2;
    }
}

void MPEGStreamReader::noteSampleAspectRatio(const double sar)
{
    if (!m_sampleARKnown)
    {
        m_sampleARKnown = true;
        m_sampleAR = sar;
    }
    else if (m_laterSampleAR < 0 && std::fabs(sar - m_sampleAR) > 1e-6)
        m_laterSampleAR = sar;
}

void MPEGStreamReader::fillAspectBySAR(const double sar)
{
    if (m_streamAR == VideoAspectRatio::AR_KEEP_DEFAULT)
    {
        const double ar = getStreamWidth() * sar / static_cast<double>(getStreamHeight());
        static constexpr double base_ar[] = {0.0, 1.0, 4.0 / 3.0, 16.0 / 9.0, 221.0 / 100.0};
        double minEps = INT_MAX;
        m_streamAR = VideoAspectRatio::AR_KEEP_DEFAULT;
        for (unsigned i = 0; i < std::size(base_ar); ++i)
        {
            if (fabs(ar - base_ar[i]) < minEps)
            {
                minEps = fabs(ar - base_ar[i]);
                m_streamAR = static_cast<VideoAspectRatio>(i);
            }
        }
    }
}

void MPEGStreamReader::fillVideoDiscoveryData(StreamDiscoveryData& data)
{
    data.width = static_cast<int>(getStreamWidth());
    data.height = static_cast<int>(getStreamHeight());
    data.fps = m_fps;
    data.interlaced = getInterlaced();
    data.hdrType = getStreamHDR();
}

std::vector<uint8_t> MPEGStreamReader::readFileTail(const std::string& fileName, const int64_t maxBytes)
{
    File file;
    if (!file.open(fileName.c_str(), File::ofRead))
        return {};
    const int64_t size = file.size();
    if (size <= 0)
        return {};
    const int64_t n = (std::min)(size, maxBytes);
    std::vector<uint8_t> data(static_cast<size_t>(n));
    if (file.seek(size - n) != size - n)
        return {};
    for (int64_t done = 0; done < n;)
    {
        const int got = file.read(data.data() + done, static_cast<uint32_t>((std::min<int64_t>)(n - done, 1 << 24)));
        if (got <= 0)
            return {};
        done += got;
    }
    return data;
}

// A raw file cut at a byte position ends inside a picture, and that part was muxed as the last picture without a word.
// It is said only when the slices of the picture show it for certain (pictureEnd.h).
void MPEGStreamReader::reportPictureEnd(const PictureEnd& end, const char* unit)
{
    if (end.state != PictureEnd::State::cut)
        return;
    std::ostringstream where;
    if (end.row > 0)
        where << "in row " << end.row << " of its " << end.rows << " rows of " << unit;
    else
        where << "before any of its picture data";
    LTRACE(LT_WARN, 2,
           "Warning: " << getCodecInfo().displayName << " track " << m_streamIndex
                       << ": the file ends inside its last picture, " << where.str()
                       << ", so it was most likely cut there. That picture is muxed as it is, and a player shows it "
                          "damaged or skips it.");
}
