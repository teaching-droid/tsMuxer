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
        m_laterFiles.push_back(m_bytesGiven);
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
        // ** EACH LATER FILE OF A JOIN IS COUNTED ON ITS OWN. ** Data given at once can hold the starts of several
        // later files. Only the last one was kept, and a file between them went on with what the file before it left:
        // its loss, and the pictures before a hole of it, which were taken into the first hole of the next file and
        // closed it. Each start waits until the reader comes to it.
        m_laterFiles.push_back(m_joinStarts.front());
        if (m_lossJoinByte > m_lastPictureByte)
            m_lossJoinAhead.push_back(m_joinStarts.front());
        else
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
    if ((atNs & LOSS_MARK_CLOCK) == LOSS_MARK_CLOCK)
    {
        if (m_clockStarts.size() < 8192)
            m_clockStarts.push_back(atByte);
        return;
    }
    if ((atNs & LOSS_MARK_CLOSED) == LOSS_MARK_CLOSED)
    {
        // (its length at the speed of the output, as the sound compares it; its end at the time of the source)
        const int64_t end = atNs & ~LOSS_MARK_CLOSED;
        const double length = static_cast<double>(toNs) * INTERNAL_PTS_FREQ / 1e9 * m_markScale;
        m_closedPauses.push_back({atByte, {std::llround(length), end > 0 ? end : INT64_MIN}, INT64_MIN});
        return;
    }
    if ((atNs & LOSS_MARK_KEPT_STEP) == LOSS_MARK_KEPT_STEP)
    {
        const double length = static_cast<double>(toNs) * INTERNAL_PTS_FREQ / 1e9 * m_markScale;
        m_keptSteps.push_back({atByte, std::llround(length)});
        return;
    }
    if ((atNs & LOSS_MARK_STEP) != 0)
    {
        if (m_sourceStepNs == 0)
            m_sourceStepNs = toNs;
        judgeMarkScale();
        return;
    }
    if ((atNs & LOSS_MARK_JOINED) != 0)
    {
        if (m_joinLeads.size() < 8192)
            m_joinLeads.emplace_back(atByte, (atNs & ~LOSS_MARK_JOINED) / LOSS_MARK_DTS * (INTERNAL_PTS_FREQ / 90000));
        return;
    }
    const int64_t kindNs = atNs & ~(LOSS_MARK_CLEAN | LOSS_MARK_UNEVEN | LOSS_MARK_KEPT);
    if ((kindNs & 3) == 0)
        return;
    const auto pts = static_cast<int64_t>(static_cast<double>(toNs) * INTERNAL_PTS_FREQ / 1e9);
    LossMark mark{atByte,
                  pts,
                  kindNs & (LOSS_MARK_DTS - 1),
                  pts - kindNs % LOSS_MARK_LOST / LOSS_MARK_DTS * (INTERNAL_PTS_FREQ / 90000),
                  kindNs / LOSS_MARK_LOST,
                  (atNs & LOSS_MARK_CLEAN) != 0,
                  (atNs & LOSS_MARK_KEPT) != 0,
                  {}};
    mark.steps.swap(m_keptSteps);
    if (m_markScale != 1.0)
    {
        mark.pts = std::llround(static_cast<double>(mark.pts) * m_markScale);
        mark.dts = std::llround(static_cast<double>(mark.dts) * m_markScale);
    }
    if (mark.dts != mark.pts || (mark.kind & LOSS_MARK_DECODE_TIME) != 0)
        m_marksDecode = true;
    // in the order of the data: the marks of a hole come after those of the hole before, which can reach past its
    // first picture, and the picture took them only once those were taken, up to three pictures late
    std::vector<LossMark>& marks = (atNs & LOSS_MARK_UNEVEN) != 0 ? m_unevenMarks : m_lossMarks;
    marks.insert(std::upper_bound(marks.begin(), marks.end(), atByte,
                                  [](const int64_t at, const LossMark& m) { return at < m.atByte; }),
                 mark);
}

// (m_sourceStepNs) A step of a frame or a field at fps= and none at the stream's own rate: the times step at fps=
void MPEGStreamReader::judgeMarkScale()
{
    if (m_scaleJudged || m_speedChangedFrom == 0.0 || m_markScale == 1.0 || m_sourceStepNs <= 0 || m_fps <= 0.0)
        return;
    m_scaleJudged = true;
    const auto stepsAt = [&](const double fps)
    {
        const double frame = 1e9 / fps;
        return std::abs(static_cast<double>(m_sourceStepNs) - frame) * 100 <= frame ||
               std::abs(static_cast<double>(m_sourceStepNs) * 2 - frame) * 100 <= frame;
    };
    if (stepsAt(m_fps) && !stepsAt(m_speedChangedFrom))
    {
        scaleMarks(1.0 / m_markScale);
        m_markScale = 1.0;
    }
}

void MPEGStreamReader::scaleMarks(const double scale)
{
    for (std::vector<LossMark>* marks : {&m_lossMarks, &m_unevenMarks})
        for (LossMark& mark : *marks)
        {
            mark.pts = std::llround(static_cast<double>(mark.pts) * scale);
            mark.dts = std::llround(static_cast<double>(mark.dts) * scale);
            for (KeptStep& step : mark.steps) step.length = std::llround(static_cast<double>(step.length) * scale);
        }
    for (ClosedPause& pause : m_closedPauses)
        pause.at.length = std::llround(static_cast<double>(pause.at.length) * scale);
}

// ** A STEP THE SOUND KEEPS IS IN THE COUNT ONCE THE PICTURE WENT ON AFTER IT. ** The time of a mark before a loss is
// less by the steps right before it that the sound keeps (LOSS_MARK_KEPT), as the pictures are counted on over them.
// Where a step lies between an earlier loss and the picture the count went on at the time of the source from, that move
// held it, and the picture went on later by it a second time after the later loss, to the end. So much is taken less
// from the mark of a picture at atByte (all of it: the mark is one as any other).
int64_t MPEGStreamReader::keptInCount(const LossMark& mark, const int64_t atByte) const
{
    int64_t length = 0;
    if (m_lossTimedByte >= 0 && atByte >= m_lossTimedByte)
        for (const KeptStep& step : mark.steps)
            if (step.atByte <= m_lossTimedByte)
                length += step.length;
    return length;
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
    m_outcomeTimes = m_lossTimes;
    m_outcomeFromCount = m_lossFromCount;
    m_outcomeLostCount = m_lossLostCount;
    // (those right before the loss as well; one after the key picture of an earlier loss is none of this one)
    for (const ClosedPause& pause : m_closedPauses)
        if (pause.pts != INT64_MIN && pause.pts > m_lossAt - 3 * INTERNAL_PTS_FREQ)
            m_outcomeClosed.push_back(pause.at);
    m_closedPauses.erase(std::remove_if(m_closedPauses.begin(), m_closedPauses.end(),
                                        [](const ClosedPause& pause) { return pause.pts != INT64_MIN; }),
                         m_closedPauses.end());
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

bool MPEGStreamReader::lossBetween(const int64_t from, const int64_t to) const
{
    return std::any_of(
        m_lossMarks.begin(), m_lossMarks.end(), [=](const LossMark& mark)
        { return (mark.kind & 3) == LOSS_MARK_AFTER && !mark.clean && mark.atByte > from && mark.atByte <= to; });
}

int64_t MPEGStreamReader::shownStepsOverLoss(const int64_t atByte) const
{
    if (m_pcrIncPerFrame <= 0 || afterJoinStart(atByte))
        return 0;
    const LossMark* before = m_lossBeforeMark.atByte >= 0 ? &m_lossBeforeMark : nullptr;
    const LossMark* after = nullptr;
    for (const LossMark& mark : m_lossMarks)
    {
        if (mark.atByte > atByte)
            break;
        if (mark.clean)
            continue;
        if ((mark.kind & 3) == LOSS_MARK_BEFORE && mark.atByte <= m_lastPictureByte)
            before = &mark;
        else if ((mark.kind & 3) == LOSS_MARK_AFTER && mark.atByte > m_lastPictureByte)
            after = &mark;
    }
    if (before == nullptr || after == nullptr || ((before->kind | after->kind) & LOSS_MARK_UNTIMED) != 0)
        return 0;
    // (only where the picture read last is the one the PES before the loss gives its time to)
    if (std::count_if(std::begin(m_recentPictures), std::end(m_recentPictures),
                      [=](const PictureAt& picture) { return picture.byte >= before->atByte; }) != 1)
        return 0;
    const int64_t time = after->pts - before->pts;
    return time > 0 ? (time + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame : 0;
}

int64_t MPEGStreamReader::shownOverLoss(const int64_t earlier, const int64_t last, const int64_t atByte) const
{
    const LossMark* before = nullptr;
    const LossMark* after = nullptr;
    for (const LossMark& mark : m_lossMarks)
    {
        if (mark.clean || (mark.kind & LOSS_MARK_UNTIMED) != 0)
            continue;
        if ((mark.kind & 3) == LOSS_MARK_BEFORE && mark.atByte > (std::max)(earlier, m_lastPictureByte) &&
            mark.atByte <= last)
            before = &mark;
        else if ((mark.kind & 3) == LOSS_MARK_AFTER && mark.atByte > last && mark.atByte <= atByte)
            after = &mark;
    }
    return before != nullptr && after != nullptr ? after->pts - before->pts : INT64_MIN;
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
    // the start of the next later file of a join, once the reader is in the one before it
    while (m_lossJoinByte <= m_lastPictureByte && !m_lossJoinAhead.empty())
    {
        m_lossJoinByte = m_lossJoinAhead.front();
        m_lossJoinAhead.erase(m_lossJoinAhead.begin());
    }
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
        // (the start of the file the picture is in: a file without a picture of the track is passed over)
        while (!m_lossJoinAhead.empty() && m_lossJoinAhead.front() <= atByte)
        {
            m_lossJoinByte = m_lossJoinAhead.front();
            m_lossJoinAhead.erase(m_lossJoinAhead.begin());
        }
        if (m_afterLoss)
            endLoss(-1);  // the loss is not taken into the later file
        m_afterLoss = false;
        m_lossBeforeMark = LossMark{-1, 0, 0, 0, 0};  // nor a PES of it before a later loss
        m_baseCandidates.clear();
        m_baseDtsCandidates.clear();
        m_cleanShownAfter = INT64_MIN;
        while (!m_lossMarks.empty() && m_lossMarks.front().atByte < m_lossJoinByte)
            m_lossMarks.erase(m_lossMarks.begin());
        m_unevenCandidates.clear();
        m_unevenOpen = false;
        m_unevenAhead = m_unevenUnsaid = 0;
        while (!m_unevenMarks.empty() && m_unevenMarks.front().atByte < m_lossJoinByte)
            m_unevenMarks.erase(m_unevenMarks.begin());
        // (nor is a pause closed before it one of this file)
        m_closedPauses.erase(std::remove_if(m_closedPauses.begin(), m_closedPauses.end(),
                                            [this](const ClosedPause& pause) { return pause.atByte < m_lossJoinByte; }),
                             m_closedPauses.end());
    }
    // (a pause closed after an earlier loss had ended is taken up here at the next loss only: it was where its picture
    // was, not here, and one long before this loss is none of it)
    for (ClosedPause& pause : m_closedPauses)
        if (pause.pts == INT64_MIN && pause.atByte <= atByte)
        {
            const PictureAt* picture = pause.atByte > m_lastPictureByte ? nullptr : holePictureAt(pause.atByte);
            pause.pts = pause.atByte > m_lastPictureByte ? pts : picture != nullptr ? picture->pts : INT64_MIN / 2;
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
                m_lossTimes.clear();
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
            {
                const int64_t took =
                    (std::max)(mark.dts - m_lossBeforeMark.dts - pictures * m_pcrIncPerFrame, int64_t{0});
                m_lossLostTime += took;
                if (m_lossTimes.size() < LOSS_TIMES)
                    m_lossTimes.push_back(took);
            }
            else
            {
                m_lossLostTime = -1;
                m_lossTimes.clear();
            }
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
            if (const PictureAt* picture = holePictureAt(mark.atByte); picture != nullptr && !notBefore(mark))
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
                    // (one read between an earlier loss and the picture the count went on at the time of the source
                    // from still holds the count before that)
                    const int64_t inCount = keptInCount(mark, picture.byte);
                    if (reaches && picture.pts != INT64_MIN &&
                        (picture.byte < m_lossAtByte || picture.byte >= m_lossMovedByte) &&
                        (!mark.kept || inCount == keptOf(mark) || m_baseCandidates.empty()))
                    {
                        m_baseCandidates.push_back(mark.pts + inCount - picture.pts);
                        m_baseDtsCandidates.push_back(mark.dts + inCount - picture.dts);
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
            m_lossAtByte = mark.atByte;
            m_lossMovedByte = m_lossTimedByte = -1;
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

// ** A PICTURE OF A HOLE TAKEN UP ALREADY IS NO MEASURE OF THE NEXT ONE. ** A B picture read after the first picture
// after a clean hole but shown before the hole carries the mark of a picture before it, and the difference of its
// time of the source and the time it is shown at was taken among those of the pictures before the next hole or loss.
// Where the count does not run at the rate of the source's times there, or the hole was closed, it stood off from
// those of the pictures right before the next one: by about 100 ms at 60 pictures from the hole at 23.976 fps for a
// stream of 25, which put the next hole a frame short or left it out without a line. Such a mark measures nothing now.
// (Such a picture is read right after that one, and its mark is taken a few pictures later at most: a mark taken
// once that picture is no longer among the last ones read is of a later hole, as of a later part of a file whose times
// start again, two recordings put one after the other byte by byte, and every mark before that hole was left out:
// it was closed, the picture after it early by it, where the times stood near those of the hole before.)
bool MPEGStreamReader::notBefore(const LossMark& mark) const
{
    const PictureAt& oldest = m_recentPictures[m_recentNext];
    return mark.clean && (mark.kind & 3) == LOSS_MARK_BEFORE && m_cleanShownAfter != INT64_MIN &&
           mark.pts < m_cleanShownAfter && m_cleanShownAfter - mark.pts <= 10 * INTERNAL_PTS_FREQ &&
           (oldest.byte < 0 || oldest.byte <= m_cleanAfterByte);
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
// before, and a warning says how early the picture comes. Nor where fps= gives the rate of a stream that names none
// (holeRateUnknown): the hole is closed, and the warning gives no length. ahead: how far the count stands before the
// time of the source; measured: whether it could be told. Each line names the time in the output of the first picture
// shown after the hole: after a hole closed before, that is no longer the source's own (the line said one, the words
// another).
int64_t MPEGStreamReader::keepHole(const int64_t ahead, const bool measured, const int64_t pts, const int64_t shownFrom)
{
    const auto at = [&](const int64_t t)
    { return floatToTime(static_cast<double>(t + m_timeOffset - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ, ','); };
    if (holeRateUnknown())
    {
        if (m_holesSaid++ < 5)
            LTRACE(LT_WARN, 2,
                   "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                               << "): the source's picture times have a hole before " << at(pts - shownFrom)
                               << " of the output. The stream gives no frame rate of its own and is timed at the one "
                                  "fps= sets, so how long the hole lasts at that rate cannot be told: the hole is not "
                                  "kept, and the picture after it may come early against the sound by as much as the "
                                  "hole.");
        return 0;
    }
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
        // (info lines have their own cap, so they do not use up the warnings' cap)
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

int64_t MPEGStreamReader::holeMoveOf(const int64_t ahead) const
{
    if (holeRateUnknown() || m_pcrIncPerFrame <= 0 || ahead <= m_pcrIncPerFrame / 2 || ahead > 10 * INTERNAL_PTS_FREQ)
        return 0;
    const int64_t move = (ahead + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame * m_pcrIncPerFrame;
    return move + m_pcrIncPerFrame <= m_holeBound && keepsHoles() ? move : 0;
}

// ** AN ANCHOR PICTURE SHOWN AFTER A HOLE OF THE DECODING TIMES. ** (LOSS_MARK_DECODE_TIME) Where the marks give the
// decoding times of the source, a clean hole lies between two pictures read one after the other, and every picture
// read after it is decoded and shown that much later. In a stream with B pictures the k-th time shown is the decoding
// time of the k+1-th picture read (so the count gives them, VC1StreamReader::decodeFrame): a hole of the decoding times
// before the k+1-th picture read is one of the times shown before the k-th picture shown. That is the first picture
// read after the hole where it is a B picture read after an anchor picture (shown before the anchor), and the anchor
// read last before the hole where the first picture after it is the next anchor: the anchor is shown after the hole
// either way. Counted on, it came early by the hole, and so did the pictures read after it up to the one the clock
// moved at. The anchor is shown later by the move the first picture after the hole takes, measured as lossMove does
// (against the pictures before the hole, the anchor and those read after it up to that one), and the clock moves at
// that picture by as much. from: the first of the marks after the anchor at atByte; dts: its decoding time in the
// count; readAfter: the pictures read after it up to the next anchor, that one too. The move; 0 for none.
int64_t MPEGStreamReader::anchorHoleMove(const size_t from, const int64_t atByte, const int64_t dts,
                                         const std::vector<ReadAfter>& readAfter)
{
    if (m_afterLoss || m_decodingHoleAt >= 0 || readAfter.empty() || m_pcrIncPerFrame <= 0)
        return 0;
    std::vector<int64_t> candidates = m_baseDtsCandidates;
    size_t picture = 0;
    for (size_t i = from; i < m_lossMarks.size() && m_lossMarks[i].atByte <= readAfter.back().byte; ++i)
    {
        const LossMark& mark = m_lossMarks[i];
        if (!mark.clean || (mark.kind & LOSS_MARK_UNTIMED) != 0 || (mark.kind & LOSS_MARK_DECODE_TIME) == 0)
            return 0;
        while (readAfter[picture].byte < mark.atByte) ++picture;
        const int64_t counted = dts + readAfter[picture].dtsAfter;
        if ((mark.kind & 3) == LOSS_MARK_BEFORE)
            candidates.push_back(mark.dts - counted);
        if ((mark.kind & 3) != LOSS_MARK_AFTER)
            continue;
        // (not across the start of a later file of a join, where the loss state begins anew)
        const auto joinBetween = [&](const int64_t join) { return join > atByte && join <= mark.atByte; };
        if (candidates.empty() || joinBetween(m_lossJoinByte) ||
            std::any_of(m_lossJoinAhead.begin(), m_lossJoinAhead.end(), joinBetween))
            return 0;
        std::sort(candidates.begin(), candidates.end());
        const int64_t move = holeMoveOf(mark.dts - counted - candidates[candidates.size() / 2]);
        if (move > 0)
        {
            m_decodingHoleAt = mark.atByte;
            m_decodingHoleMove = move;
        }
        return move;
    }
    return 0;
}

// The pictures shown after a clean hole are marked from the first one read (LOSS_MARK_AFTER) on, and those read after
// it can be shown before it: how much earlier than the picture of the mark after the first one is shown. The line of
// keepHole named the time of that picture, up to the B pictures shown before it later than the end of the hole.
// A picture read after it can be marked as one before a clean hole: one shown before this hole (read after its first
// picture after it), or one shown after it but before the next hole. Where the demuxer keeps every mark, one PES holds
// the time mark of a hole before this one with the first, and the time mark of this hole with the second; where it
// keeps the later mark of a PES only, the second has lost its time mark. Such a picture counts only where the times
// step on from it to the first picture surely shown after this hole by about a frame each: the hole lies between the
// pictures shown before it and those shown after it.
int64_t MPEGStreamReader::holeShownFrom(const LossMark& after, int64_t* pictures) const
{
    int64_t first = after.pts;
    std::vector<int64_t> alsoBefore;  // the times of such pictures shown before the picture of the mark after
    std::vector<int64_t> shown;       // and of those surely shown after this hole
    const auto cleanBefore = [](const LossMark& mark) { return mark.clean && (mark.kind & 3) == LOSS_MARK_BEFORE; };
    const auto heldBefore = [&](const size_t i)
    {
        for (size_t j = i; j > 0 && m_lossMarks[j - 1].atByte == m_lossMarks[i].atByte; --j)
            if (cleanBefore(m_lossMarks[j - 1]))
                return true;
        for (size_t j = i + 1; j < m_lossMarks.size() && m_lossMarks[j].atByte == m_lossMarks[i].atByte; ++j)
            if (cleanBefore(m_lossMarks[j]))
                return true;
        return false;
    };
    // (the decoding time of the mark after, where its PES gives one: otherClock)
    int64_t decodedTo = after.dts != after.pts || (after.kind & LOSS_MARK_DECODE_TIME) != 0 ? after.dts : INT64_MIN;
    for (size_t i = static_cast<size_t>(&after - m_lossMarks.data()) + 1; i < m_lossMarks.size(); ++i)
    {
        const LossMark& mark = m_lossMarks[i];
        if (otherClock(after.atByte, mark, decodedTo))
            break;
        const bool inReach = mark.pts < after.pts && after.pts - mark.pts <= 10 * INTERNAL_PTS_FREQ;
        if (cleanBefore(mark))
        {
            if (inReach)
                alsoBefore.push_back(mark.pts);
            continue;
        }
        if (!mark.clean || (mark.kind & 3) != LOSS_MARK_TIME)
            break;  // the marks of another hole or a loss
        if (inReach && mark.pts < first && !heldBefore(i))
            first = mark.pts;
        if (pictures != nullptr && inReach && !heldBefore(i))
            shown.push_back(mark.pts);
    }
    // (a hole the reader keeps spans a frame and a half at least, two where each PES holds a frame)
    for (bool more = !alsoBefore.empty() && m_pcrIncPerFrame > 0; more;)
    {
        more = false;
        for (const int64_t pts : alsoBefore)
            if (pts < first && first - pts <= m_pcrIncPerFrame + m_pcrIncPerFrame / 4)
            {
                first = pts;
                more = true;
            }
    }
    if (pictures != nullptr)
    {
        // (each picture once: one PES can hold two marks of it)
        shown.insert(shown.end(), alsoBefore.begin(), alsoBefore.end());
        std::sort(shown.begin(), shown.end());
        shown.erase(std::unique(shown.begin(), shown.end()), shown.end());
        *pictures = std::count_if(shown.begin(), shown.end(),
                                  [&](const int64_t pts) { return pts >= first && pts < after.pts; });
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
            {
                const std::string before =
                    floatToTime(static_cast<double>(count + m_timeOffset - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ, ',');
                // (the times of the source against a count at a rate not known for them: no length, holeRateUnknown)
                if (holeRateUnknown())
                    LTRACE(LT_WARN, 2,
                           "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                                       << "): the source's picture times do not step evenly before " << before
                                       << ". Its pictures are timed at one rate, so the picture after that comes early "
                                          "or late against the sound; by how much cannot be told, as the stream gives "
                                          "no frame rate of its own and is timed at the one fps= sets.");
                else
                    LTRACE(LT_WARN, 2,
                           "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                                       << "): the source's picture times do not step evenly before " << before
                                       << ". Its pictures are timed at one rate, so the picture after that comes "
                                       << std::llabs(all) * 1000 / INTERNAL_PTS_FREQ << " ms "
                                       << (all > 0 ? "early" : "late") << " against the sound.");
            }
        }
        m_unevenCandidates.clear();
    }
    m_unevenMarks.erase(m_unevenMarks.begin(), m_unevenMarks.begin() + static_cast<std::ptrdiff_t>(taken));
}

int64_t MPEGStreamReader::lossMove(const int64_t atByte, const bool keyPicture, const int64_t pts, const int64_t dts,
                                   int64_t* dtsMove, const std::vector<ReadAfter>* readAfter, int64_t* shownMove)
{
    if (dtsMove != nullptr)
        *dtsMove = 0;
    if (shownMove != nullptr)
        *shownMove = 0;
    const LossMark* ofThis = nullptr;
    const LossMark* beforeOfThis = nullptr;
    size_t taken = 0;
    takeLossMarks(atByte, pts, ofThis, beforeOfThis, taken);
    const bool timed = ofThis != nullptr && (ofThis->kind & LOSS_MARK_UNTIMED) == 0;
    const bool bridged = m_lossBridged;
    m_lossBridged = false;
    int64_t move = 0;
    m_shownBack = 0;
    bool movedHere = false;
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
    // (the first picture after a clean hole of the decoding times that the anchor read before it was shown after:
    // anchorHoleMove)
    const bool anchorShownAfter = m_decodingHoleAt >= 0 && atByte >= m_decodingHoleAt;
    const bool takenUp = anchorShownAfter && byDecoding && m_lossClean;
    if (anchorShownAfter)
        m_decodingHoleAt = -1;
    // after a clean hole every picture is whole: the first one with a time goes on at it, where it is shown after
    // every picture read before it. That is the first picture after the hole, as its marks come before it is read
    // (AbstractDemuxer::heldTail); where they came later, a picture shown before one read before it, moved, was shown
    // after it, or at the same time: the next one that begins a run of pictures shown after all before.
    if (m_afterLoss && (keyPicture || (m_lossClean && timed && (pts > m_shownMax || takenUp))))
    {
        // the group begins anew here
        m_afterLoss = false;
        const bool clean = m_lossClean;
        m_lossClean = false;
        const int64_t ahead = !timed       ? 0
                              : takenUp    ? m_decodingHoleMove
                              : byDecoding ? ofThis->dts - dts - m_lossBaseDts
                                           : ofThis->pts - pts - m_lossBase;
        // (a hole of the decoding times: the anchor shown after it can be shown before the picture moved at)
        int64_t shownPictures = 0;
        const int64_t shownFrom = !clean || !timed ? 0
                                  : takenUp ? (std::max)(pts + m_decodingHoleMove - m_decodingHoleShown, int64_t{0})
                                            : holeShownFrom(*ofThis, &shownPictures);
        // (at a rate not known for the source's times, the pictures shown from there are counted at the output's)
        if (clean)
            move = keepHole(ahead, timed && m_lossBaseKnown, pts,
                            holeRateUnknown() ? shownPictures * m_pcrIncPerFrame : shownFrom);
        // (nor a loss where fps= gives the rate of a stream that names none, holeRateUnknown: the time lost was
        // measured in the source's time, which fps= makes last another length in the output, and the picture after it
        // went on that much off its own time with a line that said it was at it, 367 ms late after 51 pictures lost at
        // fps=29.97 of a 25 fps stream. It keeps its count, with the warning of a loss that cannot be measured.)
        else if (!timed || !m_lossBaseKnown || m_pcrIncPerFrame <= 0 || holeRateUnknown())
            unmoved();
        else
            endLoss(ahead <= 10 * INTERNAL_PTS_FREQ ? 1 : -1);
        m_holeReach = clean && move > 0 && !byDecoding ? HOLE_REACH : 0;
        m_cleanShownAfter = clean && timed && !byDecoding ? ofThis->pts - shownFrom : INT64_MIN;
        m_cleanAfterByte = timed ? ofThis->atByte : -1;
        movedHere = true;
        m_dtsHoldTo = -1;
        if (m_holeReach > 0)
        {
            m_holeOffset = ofThis->pts - (pts + move);
            m_holeMove = move;
            m_dtsHoldTo = lastShownBefore(taken, ofThis->pts - shownFrom, move);
        }
        if (!clean && m_lossOutcome == 1)
            m_lossTimedByte = atByte;
        if (!clean && m_lossOutcome == 1 && ahead > m_pcrIncPerFrame / 2)
        {
            move = (ahead + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame * m_pcrIncPerFrame;
            m_lossMoved += move;
            m_lossMovedByte = atByte;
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
        if (dtsMove != nullptr && timed && m_marksDecode && m_lossBaseKnown && m_pcrIncPerFrame > 0 &&
            dtsAhead > m_pcrIncPerFrame / 2 && dtsAhead <= 10 * INTERNAL_PTS_FREQ && (!clean || move > 0))
            *dtsMove = (dtsAhead + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame * m_pcrIncPerFrame;
        // ** THE MOVE CAN PUT THE DECODING TIME AHEAD. ** A key picture whose presentation time alone stood early, as
        // where a picture shown before it was lost as well, was moved with its decoding time: that came ahead of the
        // source's by the move, and every picture shown as soon as it is decoded came late by it, onto the time of
        // the next one. What it is ahead is taken back, no more than the move.
        else if (dtsMove != nullptr && timed && m_marksDecode && m_lossBaseKnown && m_pcrIncPerFrame > 0 && !clean &&
                 m_dtsTakenBack && move > 0 && -dtsAhead > m_pcrIncPerFrame / 2)
            *dtsMove = -(std::min)(move, (-dtsAhead + m_pcrIncPerFrame / 2) / m_pcrIncPerFrame * m_pcrIncPerFrame);
    }
    else if (m_afterLoss && dtsMove != nullptr && timed && !byDecoding && m_marksDecode && m_lossBaseKnown &&
             !m_lossDtsMoved && m_pcrIncPerFrame > 0)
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
    // (put at its own time by whole turns of the order count: the sound that waits for the end of this loss goes on
    // now. Told at the next key picture only, it came early by the loss up to there, or to the end.)
    if (bridged && m_afterLoss && timed && m_lossBaseKnown &&
        std::llabs(ofThis->pts - pts - m_lossBase) <= m_pcrIncPerFrame / 2)
        endLoss(1);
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
    // ** A B PICTURE SHOWN BEFORE A HOLE, READ AFTER THE PICTURE THE CLOCK MOVED AT. ** The clock moves at the first
    // picture after a clean hole, and every picture read after it is counted from there. A B picture read after it but
    // shown before the hole was so moved with it, by the length of the hole: it came that much late, into the hole.
    // Such a picture is marked as one before the hole (PictureHoles): where its time of the source, against that of
    // the picture moved at, says that it stands late by the move, it is shown that much earlier again, as long as it is
    // not shown before it is decoded. Its decoding time comes before the hole too, and so do those of the pictures read
    // before it from the picture moved at on: where the marks of the pictures read after the picture moved at hold such
    // a picture, the decoding times are given without the move from the picture moved at to the last one so marked, and
    // with it from the picture after that one.
    if (movedHere)
        m_dtsBack = m_dtsHoldTo >= 0 ? move : 0;
    else if (m_dtsBack > 0 && m_dtsHoldTo <= m_lastPictureByte)
        m_dtsBack = 0;  // the picture before was the last one marked
    // The decoding time the picture is given (pictureDts): one held back is given without the move. The marks of a
    // later hole or loss are measured against it too: measured with the move, those of the pictures held stood early by
    // the hole, and where they outnumbered the marks of the next hole, its decoding times were moved where the
    // source's have no gap, two pictures came out at one decoding time, and every picture came late from the next key
    // picture on.
    const int64_t dtsGiven = dtsMoved - m_dtsBack;
    if (m_holeReach > 0)
    {
        --m_holeReach;
        if (beforeOfThis != nullptr && beforeOfThis->clean && !m_afterLoss &&
            (beforeOfThis->kind & (LOSS_MARK_UNTIMED | LOSS_MARK_DECODE_TIME)) == 0 &&
            std::llabs(beforeOfThis->pts - (pts + move) - m_holeOffset + m_holeMove) <= m_pcrIncPerFrame / 2 &&
            pts + move - m_holeMove >= dtsGiven - m_pcrIncPerFrame * getFrameDepth())
            m_shownBack = m_holeMove;
    }
    const int64_t inCount = beforeOfThis != nullptr ? keptInCount(*beforeOfThis, atByte) : 0;
    if (beforeOfThis != nullptr && (beforeOfThis->kind & LOSS_MARK_UNTIMED) == 0 && !m_afterLoss &&
        !notBefore(*beforeOfThis) &&
        (!beforeOfThis->kept || inCount == keptOf(*beforeOfThis) || m_baseCandidates.empty()))
    {
        m_baseCandidates.push_back(beforeOfThis->pts + inCount - (pts + move - m_shownBack));
        m_baseDtsCandidates.push_back(beforeOfThis->dts + inCount - dtsGiven);
    }
    const int64_t shown =
        readAfter != nullptr && shownMove != nullptr ? anchorHoleMove(taken, atByte, dts + move, *readAfter) : 0;
    if (shownMove != nullptr)
        *shownMove = shown;
    if (shown > 0)
        m_decodingHoleShown = pts + move - m_shownBack + shown;
    if (!m_unevenMarks.empty() || m_unevenOpen)
        unevenMarks(atByte, pts + move - m_shownBack + shown);
    notePicture(atByte, pts + move - m_shownBack + shown, dtsGiven);
    m_lossMarks.erase(m_lossMarks.begin(), m_lossMarks.begin() + static_cast<std::ptrdiff_t>(taken));
    return move;
}

int MPEGStreamReader::flushPacket(MediaPacket& avPacket)
{
    m_eof = true;
    m_cachedMarker = nullptr;  // flush repoints m_curPos/m_bufEnd directly
    m_scanHighWater = nullptr;
    avPacket.producer = this;
    avPacket.shownDuration = 0;
    avPacket.payload = nullptr;
    avPacket.payloadSize = 0;
    avPacket.packetFlags = m_flags;
    avPacket.trackNo = m_streamIndex;
    avPacket.codecNumber = getCodecInfo().codecID;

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
            avPacket.payload = m_tmpBuffer;
            avPacket.payloadSize = static_cast<int>(m_tmpBufferLen);
        }
        // A last unit that is left out, as filler data, is read as one in the middle of the stream is (readPacket):
        // its bytes were not counted, and a stream that ends with filler data, as a constant rate one does, ended the
        // job with "The mux stopped before the source was finished"
        else if (decodeRez == UNIT_SKIPPED)
            m_processedBytes += m_tmpBufferLen;
    }

    avPacket.presentTime = shownPts() + m_timeOffset;
    avPacket.decodeTime = pictureDts();  // shift dts back

    string message = "Processed ";
    message += int32ToStr(m_totalFrameNum - m_framesLeftOut);
    message += " video frames";
    LTRACE(LT_DEBUG, 0, message);
    LTRACE(LT_INFO, 2, message);
    m_processedBytes += avPacket.payloadSize;
    if (StreamReport::wanted)
        m_report.bytes(avPacket.decodeTime, avPacket.payloadSize);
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

// ** NOT THE MARKS OF ANOTHER CLOCK. ** Those of a later file of a join, or of a later part of one file whose times
// start again (two recordings put one after the other byte by byte), are on a clock of their own, and none is of the
// hole before: in a join of Matroska files, read far ahead, a mark of a picture before the next file's hole stood 40 ms
// before the picture after this one by its own clock, was taken for a picture shown before it here, and the picture
// before the hole was moved onto the time of the next (two pictures at one time), with a line that named it; and the
// decoding times were held back a frame up to that hole (lastShownBefore). A walk over the marks after a hole's stops
// at the start of a later file (after byte from), where the demuxer says the clock goes on anew (LOSS_MARK_CLOCK:
// where no PES gives a decoding time, nothing else tells it), and where the decoding times of the marks, which rise in
// the order of the data, go back by more than two frames and a half. Only a PES that gives its decoding time sets how
// far they rose: one that gives none is taken as decoded at the time it is shown, and an anchor picture so given
// stands after the B pictures read after it by up to the hole and more (a source that leaves every decoding time
// out), and the walk stopped at the marks of its own hole: a picture was moved onto the time of the next, or the line
// named a picture later than the hole. decodedTo: the latest decoding time given in the walk so far.
bool MPEGStreamReader::otherClock(const int64_t from, const LossMark& mark, int64_t& decodedTo) const
{
    const auto between = [&](const int64_t join) { return join > from && join <= mark.atByte; };
    const int64_t frame = m_pcrIncPerFrame > 0 ? m_pcrIncPerFrame : INTERNAL_PTS_FREQ / 10;
    if (between(m_lossJoinByte) || std::any_of(m_lossJoinAhead.begin(), m_lossJoinAhead.end(), between) ||
        std::any_of(m_joinStarts.begin(), m_joinStarts.end(), between) ||
        std::any_of(m_clockStarts.begin(), m_clockStarts.end(), between) ||
        (decodedTo != INT64_MIN && mark.dts < decodedTo - frame * 5 / 2))
        return true;
    if (mark.dts != mark.pts || (mark.kind & LOSS_MARK_DECODE_TIME) != 0)
        decodedTo = (std::max)(decodedTo, mark.dts);
    return false;
}

int64_t MPEGStreamReader::lastShownBefore(const size_t from, const int64_t shownAfter, const int64_t move) const
{
    if (m_pcrIncPerFrame <= 0)
        return -1;
    const auto timedMark = [](const LossMark& mark)
    { return mark.clean && (mark.kind & (LOSS_MARK_UNTIMED | LOSS_MARK_DECODE_TIME)) == 0; };
    size_t end = from;
    int pictures = 0;
    int64_t decodedTo = INT64_MIN;
    const int64_t fromByte = from > 0 && from <= m_lossMarks.size() ? m_lossMarks[from - 1].atByte : -1;
    for (; end < m_lossMarks.size(); ++end)
    {
        const LossMark& mark = m_lossMarks[end];
        // the marks of one PES share its byte
        if ((end == from || mark.atByte != m_lossMarks[end - 1].atByte) && ++pictures > HOLE_REACH)
            break;
        if (otherClock(fromByte, mark, decodedTo))
            break;
        if (!mark.clean || (mark.kind & 3) == LOSS_MARK_AFTER)
            break;  // the marks of a loss or another hole
    }
    // the step of the source's times there: the least one between two of them (a field where each PES holds one)
    std::vector<int64_t> times;
    for (size_t i = from; i < end; ++i)
        if (timedMark(m_lossMarks[i]))
            times.push_back(m_lossMarks[i].pts);
    std::sort(times.begin(), times.end());
    int64_t step = m_pcrIncPerFrame;
    for (size_t i = 1; i < times.size(); ++i)
        if (times[i] > times[i - 1])
            step = (std::min)(step, times[i] - times[i - 1]);
    // the pictures shown before the hole, and the last time shown before it
    int64_t last = -1;
    int64_t shownBefore = INT64_MIN;
    for (size_t i = from; i < end; ++i)
    {
        const LossMark& mark = m_lossMarks[i];
        if ((mark.kind & 3) == LOSS_MARK_BEFORE && timedMark(mark) && shownAfter - mark.pts > step / 2)
        {
            last = mark.atByte;
            shownBefore = (std::max)(shownBefore, mark.pts);
        }
    }
    // Such a picture came late by the move only where the hole of the source is as long as the move: after a
    // stretch where the count stood off from the source, the move is longer or shorter, and the picture is not
    // taken back (lossMove), so no decoding time is held back for it either.
    if (last < 0 || std::llabs(shownAfter - shownBefore - step - move) > step / 2)
        return -1;
    return last;
}

int64_t MPEGStreamReader::pictureDts()
{
    const int64_t dts = m_curDts - m_dtsBack + m_timeOffset - m_pcrIncPerFrame * getFrameDepth();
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
    m_catchUpDts = (std::min)(next, shownPts() + m_timeOffset);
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
        m_catchUpDts = m_curDts - m_dtsBack + m_timeOffset - m_pcrIncPerFrame * depthBefore;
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

int MPEGStreamReader::readPacket(MediaPacket& avPacket)
{
    // LTRACE(LT_DEBUG, 0, "MPEGStreamReader::readPacket");
    avPacket.producer = this;
    avPacket.packetFlags = m_flags;
    avPacket.trackNo = m_streamIndex;
    avPacket.codecNumber = getCodecInfo().codecID;

    avPacket.shownDuration = 0;
    avPacket.payload = nullptr;
    avPacket.payloadSize = 0;
    avPacket.presentTime = shownPts() + m_timeOffset;
    avPacket.decodeTime = pictureDts();  // shift dts back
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

            avPacket.presentTime = shownPts() + m_timeOffset;
            avPacket.decodeTime = pictureDts();  // shift dts back to 1 frame;
            if (isIFrame())
                avPacket.packetFlags |= MediaPacket::IS_IFRAME;
            if (isPriorityData(&avPacket))
                avPacket.packetFlags |= MediaPacket::PRIORITY_DATA;
            if (m_spsPpsFound)
                avPacket.packetFlags |= MediaPacket::IS_SPS_PPS_IN_GOP;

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
    avPacket.payload = m_curPos;
    avPacket.payloadSize = bytesProcessed;
    avPacket.presentTime = shownPts() + m_timeOffset;
    avPacket.decodeTime = pictureDts();  // shift dts back
    if (isIFrame())
        avPacket.packetFlags |= MediaPacket::IS_IFRAME;
    if (isPriorityData(&avPacket))
        avPacket.packetFlags |= MediaPacket::PRIORITY_DATA;
    if (m_spsPpsFound)
        avPacket.packetFlags |= MediaPacket::IS_SPS_PPS_IN_GOP;

    m_curPos = nal;

    m_tmpBufferLen = 0;
    m_processedBytes += avPacket.payloadSize;
    if (StreamReport::wanted)
        m_report.bytes(avPacket.decodeTime, avPacket.payloadSize);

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

std::string MPEGStreamReader::missingSetsText(const char* codec,
                                              const std::initializer_list<std::pair<const char*, bool>> sets)
{
    std::vector<const char*> missing;
    for (const auto& [name, isMissing] : sets)
        if (isMissing)
            missing.push_back(name);
    std::string text = missing.empty() ? "No parameter sets that fit together were" : "No ";
    for (size_t i = 0; i < missing.size(); ++i)
        text += std::string(i == 0 ? "" : i + 1 == missing.size() ? " or " : ", ") + missing[i];
    if (!missing.empty())
        text += missing.size() == 1 ? " was" : " were";
    return text + " found in the " + codec +
           " stream. A stream carries its parameter sets before its first picture, and without them not one picture "
           "could be written. The file is damaged or was cut out of a stream without its parameter sets; take the "
           "stream again from its source.";
}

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
    // (where the rate comes from, for holeRateUnknown: a rate set before the stream was first read, not by the
    // container, is fps= of the line)
    if (!m_rateChecked)
    {
        m_rateChecked = true;
        m_rateFromLine = m_fps != 0.0 && !m_fpsFromContainer;
    }
    if (spsFps != 0.0)
        m_ownRateNamed = true;
    if (spsFps == 0.0 && m_fps == 0.0)
    {
        setFPS(fallbackFps(curNALUnit));
        // A demux writes no rate the stream does not have: only fps= of the line is written into it
        if (m_demuxMode)
        {
            LTRACE(LT_INFO, 2,
                   "This " << getCodecInfo().displayName
                           << " stream doesn't contain fps value, and fps= is not set. The demuxed stream has no frame "
                              "rate either; fps= on the track's line writes one into it.");
            m_isFirstFpsWarn = false;  // said once, not again at the next SPS
        }
        else if (m_packetFps > 0.0)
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
    else if (spsFps != 0.0 && m_fpsFromContainer && !carriesFps(m_fps))
    {
        // ** A RATE FROM THE CONTAINER THAT THE STREAM CANNOT SAY. ** An MPEG-2 sequence header says only the rates of
        // its frame_rate_code. A Matroska writer may give as DefaultDuration the mean length of the pictures, the holes
        // taken in: 24.9 fps for a stream of 25 with a picture left out. As a speed change stated on purpose it was
        // followed, and the mux stopped, as no sequence header can say that rate. The stream's own rate is kept.
        LTRACE(LT_INFO, 2,
               "The container gives " << m_fps << " fps for this " << getCodecInfo().displayName
                                      << " stream, a rate its header cannot say; its own rate, " << spsFps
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
        {
            m_speedChangedFrom = spsFps;
            // ** A HOLE OR A LOSS IS MEASURED AT THE CHANGED SPEED. ** The source's times step at the stream's own
            // rate, the count at fps=: set against the count, the span from the pictures before a hole or a loss to
            // the one after it stood off by as many pictures as it spans times the difference of the two steps, and
            // at 29.97 fps for a stream of 25 a hole of two frames was kept as one of four. The times of the source
            // are taken at the changed speed now (addTimeJump).
            m_markScale = spsFps / m_fps;
            scaleMarks(m_markScale);
            judgeMarkScale();
        }
        updateStreamFps(curNALUnit, buff, nextNal, oldSPSLen);
    }
    else if (spsFps == 0.0)
    {
        // ** fps= OF THE LINE IS WRITTEN INTO A STREAM THAT STATES NO RATE. ** Each of its parameter sets is given
        // the timing of that rate, so the stream itself says it, in a demux as in a mux. A demux of a progressive
        // stream writes the rate of the container too where the container states that every picture lasts the same
        // (rateIsConstant of METADemuxer). The rate of the fallback, a container rate that varies or cannot be told,
        // and a container rate in a mux or for an interlaced stream, are left out of the stream.
        const bool fromLine = m_rateFromLine && !m_fpsFromContainer;
        // (once written, the rate of the container is written into every parameter set after: the first one, read
        // again with that rate in it, is taken as the stream's own above)
        const bool fromContainer = m_demuxMode && (m_fpsFromContainer || m_containerRateWritten) && !fromLine &&
                                   !interlacedBy(curNALUnit) && containerRateConstant();
        const bool written = (fromLine || fromContainer) && addStreamFps(curNALUnit, buff, nextNal, oldSPSLen);
        if (written && fromContainer)
            m_containerRateWritten = true;
        if (m_isFirstFpsWarn && written)
        {
            if (m_demuxMode)
                LTRACE(LT_INFO, 2,
                       getCodecInfo().displayName << " stream doesn't contain fps field. " << m_fps << " fps"
                                                  << (fromLine ? "" : " of the container")
                                                  << " is written into the demuxed stream.");
            else
                LTRACE(LT_INFO, 2,
                       getCodecInfo().displayName << " stream doesn't contain fps field. Muxing fps=" << m_fps
                                                  << ", also written into the stream.");
            m_isFirstFpsWarn = false;
        }
        else if (m_isFirstFpsWarn)
        {
            // ** A DEMUXED STREAM GETS NO RATE. ** A demux writes the stream as it is, and the rate is in the times
            // of a mux only. The log of a demux said it was muxed at that rate.
            if (m_demuxMode)
                LTRACE(
                    LT_INFO, 2,
                    getCodecInfo().displayName
                        << " stream doesn't contain fps field. The demuxed stream has no frame rate either; " << m_fps
                        << " fps is not written into it."
                        << (StreamReport::wanted ? "" : " To see whether its pictures are evenly timed, run --scan."));
            else
                LTRACE(LT_INFO, 2,
                       getCodecInfo().displayName << " stream doesn't contain fps field. Muxing fps=" << m_fps);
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
    // (a rate from the container that the stream's header cannot say gives way to the stream's own, see updateFPS)
    if (m_fps != 0.0 && !(m_fpsFromContainer && streamFps > 0.0 && !carriesFps(m_fps)))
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
