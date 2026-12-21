// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "matroskaDemuxer.h"
#include "tsDemuxer.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <set>
#include <sstream>
#include <system_error>
#include <tuple>
#include <type_traits>

#include <fs/directory.h>
#include <fs/nameAlias.h>
#include <fs/systemlog.h>
#include <types/types.h>

#include "abstractDemuxer.h"
#include "av1.h"
#include "avPacket.h"
#include "bufferedFileReader.h"
#include "diagnosticReport.h"
#include "hevc.h"
#include "ieeeFloat.h"
#include "metaDemuxer.h"
#include "mpegStreamReader.h"
#include "mpegVideo.h"
#include "nalUnits.h"
#include "opusStreamReader.h"
#include "subTrackFilter.h"
#include "vc1Parser.h"
#include "vodCoreException.h"
#include "vvc.h"

extern "C"
{
#include "zlib.h"
}

typedef uint64_t offset_t;

static constexpr int PKT_FLAG_KEY = 1;
static constexpr int AVERROR_INVALIDDATA = -1;

static constexpr int COMPRESSION_STRIP_HEADERS = 3;
static constexpr int COMPRESSION_ZLIB = 0;

#define AV_RL32(x) ((x)[3] << 24 | (x)[2] << 16 | (x)[1] << 8 | (x)[0])

#define MAX(a, b) ((a) > (b) ? (a) : (b))

// An element that cannot be inside a Cluster: a top level element of the Segment, or the start of the next file of a
// join. It ends the Cluster before it when that Cluster's size is unknown (RFC 8794, 6.2: a live writer leaves it so)
// or runs past where its data really ends.
static bool endsCluster(const uint32_t id)
{
    switch (id)
    {
    case kIdCluster:
    case kIdCues:
    case kIdTags:
    case kIdChapters:
    case kIdAttachments:
    case kIdSeekHead:
    case kIdInfo:
    case kIdTracks:
    case kIdSegment:
    case kIdEBML:
        return true;
    default:
        return false;
    }
}

static constexpr int MAX_TRACK_SIZE =
    (MAX(MAX(sizeof(MkvVideoTrack), sizeof(MkvAudioTrack)), sizeof(MkvSubtitleTrack)));

MatroskaDemuxer::MatroskaDemuxer(const BufferedReaderManager& readManager)
    : IOContextDemuxer(readManager), levels(), m_title(), created(0), fileDuration(0)
{
    m_lastHanded = nullptr;
    m_levelCount = 0;
    m_levelsUp = 0;
    m_peekedId = 0;
    done = false;
    m_streamCount = 0;
    m_segmentStart = 0;
    m_timestampScale = 0;
    m_firstTimecode.clear();
    m_cuesRead = false;
    m_tagsRead = false;
    attachments_parsed = false;
    m_attachments.clear();
    m_writingApp = nullptr;
    m_muxingApp = nullptr;
}

std::vector<int64_t> MatroskaDemuxer::takeJoinStarts(const int pid)
{
    const auto found = m_joinStartBytes.find(pid);
    if (found == m_joinStartBytes.end())
        return {};
    std::vector<int64_t> result;
    result.swap(found->second);
    return result;
}

// The bytes of the coded size of the one frame of an EBML-laced block, at data (after the count of frames): where a
// size can be read there and is exactly the bytes after it; 0 where the frame is the whole rest (see
// parseBlock).
int MatroskaDemuxer::oneFrameLaceSize(const uint8_t* data, const int size)
{
    uint64_t num = 0;
    const int n = readVarUint(data, size, &num);
    return n > 0 && num == static_cast<uint64_t>(size - n) ? n : 0;
}

// ** A CLUSTER WHOSE ID IS DAMAGED IS SAID TOO. ** An element of a kind the reader does not know beside the Clusters is
// stepped over, as skipElement does. Where its first child is a Cluster Timestamp, it is a Cluster whose own ID is
// damaged: its blocks were lost without a word, and the sound after them came early by them. It is said now, with the
// Cluster's time, as a damaged block is (noteSkip), and the sound after it goes on at its own time (noteSoundGap).
int MatroskaDemuxer::ebml_skip_top_unknown()
{
    uint32_t id;
    int64_t length;
    int res;
    if ((res = readElementId(&id, nullptr)) < 0 || (res = readElementSize(&length)) < 0)
        return res;
    // a CRC-32 of the Cluster comes first, if there is one
    uint8_t head[18];
    const unsigned want = length >= 3 ? static_cast<unsigned>((std::min)(length, int64_t{18})) : 0;
    const unsigned got = want > 0 ? readInto(head, want) : 0;
    const int at = got >= 6 && head[0] == kIdCRC32 && head[1] == 0x84 ? 6 : 0;
    uint64_t size = 0;
    const int n = got == want && static_cast<int>(got) > at + 1 && head[at] == kIdTimestamp
                      ? readVarUint(head + at + 1, static_cast<int>(got) - at - 1, &size)
                      : -1;
    if (n > 0 && size >= 1 && size <= 8 && at + 1 + n + static_cast<int>(size) <= static_cast<int>(got))
    {
        uint64_t ticks = 0;
        for (uint64_t i = 0; i < size; ++i) ticks = ticks << 8 | head[at + 1 + n + i];
        if (ticks <= static_cast<uint64_t>(INT64_MAX / 1000000000))
            noteSkip("a Cluster whose ID cannot be read", -1, static_cast<int64_t>(ticks), static_cast<int64_t>(ticks));
    }
    skipAhead(length - got);
    return 0;
}

// Skip the next element, one of a kind the reader does not know, as skipElement does, and read what its first bytes
// say where it is a block whose ID is damaged: the number of a track of the file and the block's time, in the file's
// ticks (trackNumber and ticks -1 where they name no track)
int MatroskaDemuxer::ebml_skip_unknown(int64_t& trackNumber, int64_t& ticks, const int64_t clusterTime)
{
    uint32_t id;
    int64_t length;
    int res;
    trackNumber = ticks = -1;
    if ((res = readElementId(&id, nullptr)) < 0 || (res = readElementSize(&length)) < 0)
        return res;
    uint8_t head[8];
    const unsigned want = length >= 4 ? static_cast<unsigned>((std::min)(length, int64_t{8})) : 0;
    const unsigned got = want > 0 ? readInto(head, want) : 0;
    uint64_t number = 0;
    const int n = got == want && want > 0 ? readVarUint(head, static_cast<int>(got), &number) : -1;
    if (n > 0 && n + 2 <= static_cast<int>(got) && trackIndexByNumber(static_cast<int64_t>(number)) >= 0)
    {
        trackNumber = static_cast<int64_t>(number);
        ticks = clusterTime + static_cast<int16_t>(AV_RB16(head + n));
    }
    skipAhead(length - got);
    return 0;
}

std::map<std::string, MatroskaDemuxer::CutOff>& MatroskaDemuxer::cutOffFiles()
{
    static std::map<std::string, CutOff> files;
    return files;
}

void MatroskaDemuxer::openFile(const std::string& streamName)
{
    readClose();
    if (!m_bufferedReader->openStream(m_readerID, streamName.c_str()))
        THROW(ERR_FILE_NOT_FOUND, "Can't open stream " << streamName)
    m_curPos = m_bufEnd = nullptr;
    m_processedBytes = 0;
    m_isEOF = false;

    m_levelCount = 0;
    m_levelsUp = 0;
    m_peekedId = 0;
    done = false;
    m_streamCount = 0;

    m_segmentStart = 0;
    m_timestampScale = 0;
    m_firstTimecode.clear();
    m_cuesRead = false;
    m_tagsRead = false;
    attachments_parsed = false;
    m_attachments.clear();
    m_sourceName = streamName;

    // a demuxer may open a file again (a join of one file with itself): what the file before named is freed
    delete[] m_writingApp;
    delete[] m_muxingApp;
    m_writingApp = nullptr;
    m_muxingApp = nullptr;
    num_tracks = 0;
    m_soundParts.clear();
    m_joinPart = 0;
    m_joinPartStartNs = 0;
    m_joinPartStartKnown = true;
    m_partFirstBlockNs = INT64_MIN;
    m_partFirstVideoNs = INT64_MIN;
    m_joinBaseNs = INT64_MIN;
    readHeader();
    // Separately, on its own handle, so nothing about the streaming read is disturbed.
    loadAttachments(streamName);
    loadChapters(streamName);
    loadTrackExtras(streamName);
    applyStartCodeRule();
}

// A file this muxer wrote records how its source framed its start codes, because Matroska stores
// these codecs length prefixed and holds none. Without that record every stream rebuilt from such a
// file comes out four byte, whatever the source did, and never matches it. Any other file carries no
// manifest, so nothing changes for it.
//
// This is the whole track, as it is read for an ordinary mux. The split path applies the same rule
// again on its own side, from the same line, so the two agree.
void MatroskaDemuxer::applyStartCodeRule()
{
    std::vector<uint8_t> manifestBytes;
    if (!getAttachment(MANIFEST_ATTACHMENT_NAME, manifestBytes))
        return;

    const std::string manifest(manifestBytes.begin(), manifestBytes.end());
    const std::string rule = dvManifestValue(manifest, "start-code");
    if (rule.empty())
        return;

    // Each video track's own rule when the file gives one per track, found by the track's TrackUID: a tool that
    // rewrites the file may number its tracks anew (when it reorders them or leaves one out), and a rule
    // found by number went to another track. A file from before, or one whose tracks were given new UIDs, has no line
    // for its tracks, and the line for the whole file goes to every track as it did (see
    // MatroskaMuxer::writeAttachments).
    const auto ownRule = [&](const Track* t)
    { return dvManifestValue(manifest, "start-code-track-uid-" + std::to_string(static_cast<uint64_t>(t->uid))); };
    bool perTrack = false;
    for (int i = 0; i < num_tracks && !perTrack; i++) perTrack = tracks[i] != nullptr && !ownRule(tracks[i]).empty();

    int applied = 0;
    for (int i = 0; i < num_tracks; i++)
    {
        if (tracks[i] != nullptr && tracks[i]->parsed_priv_data != nullptr)
        {
            const std::string own = perTrack ? ownRule(tracks[i]) : rule;
            if (own.empty())
                continue;
            tracks[i]->parsed_priv_data->setStartCodeRule(own);
            applied++;
        }
    }

    // Said once per file, not once per open. A file is opened and thrown away during track
    // detection before the mux opens it again, so the plain message appears twice for one input and
    // reads like something happening twice.
    // A quiet look at the file says nothing and does not use the once up.
    static std::set<std::string> reported;
    if (applied > 0 && !traceWarnings::quiet() && reported.insert(m_attachmentSource + "|" + rule).second)
        LTRACE(
            LT_INFO, 2,
            "This file records how its source framed the video (" << rule << "), so it is framed the same way again.");
}

void MatroskaDemuxer::setFileIterator(FileNameIterator* itr)
{
    IOContextDemuxer::setFileIterator(itr);  // the reader moves on to the next file through it
    const auto* join = dynamic_cast<const FileListIterator*>(itr);
    m_joinFiles = join != nullptr ? join->getFiles() : std::vector<std::string>();
    m_joinRanges = join != nullptr ? join->getRanges() : std::vector<JoinRange>();
    m_partVideoOn = m_partVideoDone = false;
    m_muxRead = true;
}

// A block of a play timeline's part is kept when it lies in the part's stretch. The video is cut in the order the
// blocks are stored, from the key frame the stretch starts at up to the key frame it ends at, so that no picture is
// kept without the pictures it is predicted from. The other tracks are cut at the same times.
bool MatroskaDemuxer::keepBlock(const MatroskaTrack* track, const int64_t ns, const bool keyFrame)
{
    if (m_joinPart >= m_joinRanges.size() || m_joinRanges[m_joinPart].startNs < 0)
        return true;
    const JoinRange& range = m_joinRanges[m_joinPart];
    if (ns == TIME_UNSET)
        return false;
    if (track->type == IOContextTrackType::VIDEO)
    {
        if (!m_partVideoOn && !m_partVideoDone && keyFrame && ns >= range.startNs)
            m_partVideoOn = true;
        if (m_partVideoOn && keyFrame && range.endNs != INT64_MAX && ns >= range.endNs)
        {
            m_partVideoOn = false;
            m_partVideoDone = true;
        }
        return m_partVideoOn;
    }
    return ns >= range.startNs && ns < range.endNs;
}

// The stream of a joined input, "a"+"b", has just reached the header of its next file, and the tracks were read
// again from it. openFile applies the record of the framing to the first file only, so every part after it lost
// that record and was framed four byte whatever its own record said. Each part's own record now applies, read from
// that part, and a part without one is framed as a file without one always was.
void MatroskaDemuxer::nextJoinPart()
{
    m_partVideoOn = m_partVideoDone = false;
    for (auto& [track, sound] : m_joinSound)
    {
        sound.started = sound.offered = sound.pause = false;
        sound.vorbisFilePrev = 0;
    }
    // each file of a plain join has its own clock: a pause of the sound is looked for in each on its own
    // (soundPause). The parts of an ordered edition are looked at as one: where the picture's time jumps from one
    // part to the next, that is a discontinuity (noteGapVideo), not a pause.
    if (m_joinFiles.size() > 1 && m_joinRanges.empty())
    {
        m_soundGap.clear();
        m_gapVideoPrev = INT64_MIN;
        // ** THE HOLES OF EACH FILE OF A PLAIN JOIN. ** The holes of the source's picture times were looked for in one
        // file only, and in a join of Matroska files every picture after a hole came early by it, to the end of the
        // join, with no line, where a join of transport streams kept them. They are looked for in each file, from its
        // start: the times of one file are not set against those of the one before.
        handOnHoles(true);
        sayLeftHoles(true);
        SoundPart& read = m_soundParts[m_joinPart];
        read.times = std::make_shared<const SoundTimes>(m_soundTimes);
        read.base[FILE_START] = partStartNs();
        read.start = partOnTimelineNs();
        m_soundTimes.reset();
        m_holes.reset();
        m_longHoles.reset();
        m_clockSteps = {};
        m_videoPtsWindow.clear();
    }
    if (m_joinPart == 0)
        m_joinBaseNs = m_partFirstVideoNs != INT64_MIN ? m_partFirstVideoNs : m_partFirstBlockNs;
    if (++m_joinPart >= m_joinFiles.size())
        return;
    m_partFirstBlockNs = INT64_MIN;
    m_partFirstVideoNs = INT64_MIN;
    m_lastBlockNs = INT64_MIN;
    // A plain join puts each file where the video of the one before ends (see METADemuxer::getChapters). The video
    // and the audio follow by counting their frames; the tracks whose times come from the container, the subtitles,
    // started again at the next file's own clock, so every subtitle of a second file came where the first one's
    // were. Their times move by the same amount as the file's chapters.
    if (m_joinRanges.empty())
    {
        const auto span = [this](const std::string& file, int64_t& start, int64_t& end)
        {
            MatroskaDemuxer part(m_readManager);
            part.openFile(file);
            if (!part.getVideoSpanNano(start, end))
            {
                start = 0;
                end = part.getFileDurationNano();
                m_joinShiftKnown = false;  // no picture to put the sound against
            }
        };
        int64_t prevStart = 0, prevEnd = 0, start = 0, end = 0;
        span(m_joinFiles[m_joinPart - 1], prevStart, prevEnd);
        span(m_joinFiles[m_joinPart], start, end);
        if (prevEnd > prevStart)
            m_joinPartStartNs += prevEnd - prevStart;
        else
            m_joinPartStartKnown = false;
        // Files without video, of subtitles only, beside a video joined from as many files: each starts where the
        // video file at its place does (setJoinStarts), not where the subtitles of the file before end
        if (m_joinPart < m_joinStartsNs.size() && !m_joinShiftKnown)
            m_joinShiftNs = m_joinStartsNs[m_joinPart];
        else if (prevEnd > 0)
            m_joinShiftNs += prevEnd - start;
        else
            m_joinShiftKnown = false;  // the sound of the parts follows on from frame to frame, as it always did
    }
    m_attachments.clear();
    loadAttachments(m_joinFiles[m_joinPart]);
    applyStartCodeRule();
}

bool MatroskaDemuxer::isJoinTimedCodec(const MatroskaTrack* track)
{
    if (track->codec_id == nullptr)
        return false;
    for (const char* prefix : {"A_AC3", "A_EAC3", "A_DTS", "A_TRUEHD", "A_MLP", "A_PCM/", "A_MPEG/L"})
        if (strncmp(track->codec_id, prefix, strlen(prefix)) == 0)
            return true;
    return false;
}

// AAC and Opus: frames of one length, the first block of a file timed before its start, the last one cut short
bool MatroskaDemuxer::isJoinDelayCodec(const MatroskaTrack* track)
{
    return track->codec_id != nullptr &&
           (strncmp(track->codec_id, "A_AAC", 5) == 0 || strcmp(track->codec_id, "A_OPUS") == 0);
}

// Vorbis and FLAC: frames whose length can differ from one to the next
bool MatroskaDemuxer::isJoinVarCodec(const MatroskaTrack* track)
{
    return track->codec_id != nullptr && (strcmp(track->codec_id, kCodecA_VORBIS) == 0 ||
                                          strcmp(track->codec_id, kCodecA_FLAC) == 0);
}

// The block size of a Vorbis packet of a joined track, by the setup header of the part being read (0: not known). The
// headers of a part that differ from those before start a new stream for the reader (VorbisStreamReader), which then
// counts the first packet on its own again.
int MatroskaDemuxer::joinVorbisBlock(const int track, const uint8_t* packet, const int size)
{
    const MatroskaTrack* t = tracks[track];
    if (t->codec_priv == nullptr || t->codec_priv_size <= 0 || t->encodingAlgo >= 0)
        return 0;
    auto& modes = m_joinVorbis[track];
    if (!modes || modes->getCodecPrivate().size() != static_cast<size_t>(t->codec_priv_size) ||
        memcmp(modes->getCodecPrivate().data(), t->codec_priv, t->codec_priv_size) != 0)
    {
        modes = std::make_unique<VorbisStreamReader>();
        if (!modes->setCodecPrivate(t->codec_priv, t->codec_priv_size))
            return 0;
        m_joinSound[track + 1].vorbisHandedPrev = 0;
    }
    return modes->sampleRate() > 0 ? modes->blockSizeOf(packet, size) : 0;
}

// The samples of a FLAC frame, from its header (RFC 9639, 9.1); 0 where the data does not begin with one that says it
int MatroskaDemuxer::flacFrameSamples(const uint8_t* p, const int size)
{
    if (size < 6 || p[0] != 0xFF || (p[1] & 0xFE) != 0xF8)
        return 0;
    const int code = p[2] >> 4;
    if (code == 1)
        return 192;
    if (code >= 2 && code <= 5)
        return 576 << (code - 2);
    if (code >= 8)
        return 256 << (code - 8);
    if (code != 6 && code != 7)
        return 0;
    // the frame or sample number, coded as UTF-8 is, then the block size less one in 8 or 16 bits
    int len = 1;
    if (p[4] & 0x80)
    {
        len = 0;
        for (int b = p[4]; b & 0x80; b <<= 1) ++len;
        if (len < 2 || len > 7)
            return 0;
    }
    const int pos = 4 + len;
    if (pos + (code == 7 ? 2 : 1) > size)
        return 0;
    return (code == 6 ? p[pos] : p[pos] << 8 | p[pos + 1]) + 1;
}

// The sample rate of a FLAC track, from the STREAMINFO of its CodecPrivate ("fLaC" and the metadata blocks); 0: none
int MatroskaDemuxer::flacSampleRate(const MatroskaTrack* track)
{
    const uint8_t* p = track->codec_priv;
    int size = track->codec_priv_size;
    if (p == nullptr)
        return 0;
    if (size >= 4 && memcmp(p, "fLaC", 4) == 0)
    {
        p += 4;
        size -= 4;
    }
    // the block header (type 0, STREAMINFO), then two block sizes and two frame sizes before the 20 bits of the rate
    if (size < 4 + 13 || (p[0] & 0x7F) != 0)
        return 0;
    return p[4 + 10] << 12 | p[4 + 11] << 4 | p[4 + 12] >> 4;
}

// Whether a frame of the sound of a plain join is kept: ns is where it comes on the timeline of the join, lengthNs how
// long it is (0: not known, the step from one frame to the next is taken).
//
// The audio readers count the frames they are given: the sound of a later part followed on from the end of the sound
// of the part before, not from where its own file starts it against its picture. A part whose sound starts later
// than its picture, or ends before it, put the sound of every part after it early. The sound of each later part now
// starts where its picture puts it, within half a frame (or a millisecond): where the sound before ends earlier, the
// track's times have a gap there (takeTimeGaps), and where it ends later, the frames of the part that it overlaps are
// left out, as a reader that counts frames cannot go back.
//
// AAC is compared by its frames, as the decoder plays them: each part begins with the encoder's start-up samples and
// ends with the padding of its last frame, and both are played at a joint. Compared by its sound, as Opus is, a part
// whose sound follows on kept every frame, and the sound of each later part came that much later against its picture,
// 32 ms more at every joint for AAC of 48 kHz.
//
// Opus begins each part with samples that are not sound (leadNs, of the part's first frame) and ends it with padding
// that only fills its last frame (padNs, the DiscardPadding of each frame). The start and end of the sound are
// compared, not of the frames, as its reader leaves the start-up samples out itself (readerTrims: it drops whole
// packets of them at each joint). Where a gap is put in, it takes them up.
//
// Vorbis and FLAC (variable), whose frames differ in length, followed on from frame to frame: the sound of a later
// file that starts half a second after its picture came half a second early. They are compared by their frames, each
// as long as its reader counts it (counted), and a frame is kept within half its own length.
bool MatroskaDemuxer::keepJoinSound(const int track, const int64_t ns, const int64_t lengthNs, const int64_t leadNs,
                                    const int64_t padNs, const bool readerTrims, const bool counted,
                                    const bool variable)
{
    JoinSound& sound = m_joinSound[track];
    if (sound.step <= 0 && lengthNs > 0)
        sound.step = lengthNs;
    const bool partStart = !sound.started;
    if (!sound.started)
    {
        // the start-up samples are in the first frame of the part only: a frame after it that is left out starts
        // the sound where it is
        const int64_t lead = sound.offered ? 0 : leadNs;
        sound.offered = true;
        if (m_joinPart > 0 && sound.end != -1 && sound.step > 0)
        {
            // half a frame, but at least a millisecond, the step of the times of most files; of frames that differ
            // in length (variable), half of this one
            const int64_t within = (std::max)((variable && lengthNs > 0 ? lengthNs : sound.step) / 2, int64_t{1000000});
            // where the sound before ends, without its padding and without what is not sound at the joints before
            const int64_t soundEnd = sound.end - sound.pad - sound.excess;
            if (ns + lead + within < soundEnd)
                return false;
            // within that the sound goes on where the sound before ends: the times of this part's sound are that
            // much off, which the next joint takes into account, so that it cannot add up over many parts
            const int64_t gap = ns + lead - soundEnd;
            sound.shift = sound.end - ns;
            sound.excess += sound.pad + (readerTrims ? leadNs : lead);
            if (gap > within)
            {
                // the frames of the part come after the gap, so that its sound starts with its picture: what is not
                // sound at the joint fills a part of the gap where the reader plays it, and stays where the reader
                // leaves it out itself (it gives back what it left out before, see OpusStreamReader::readPacket)
                const int64_t at = readerTrims ? ns + sound.pad + lead : (std::max)(ns, sound.end);
                sound.shift = at - ns;
                sound.excess = readerTrims ? sound.pad + lead : at - ns;
                if (readerTrims || at > sound.end)
                    m_timeGaps[track].emplace_back(sound.end - sound.origin, at - sound.end);
                LTRACE(LT_INFO, 2,
                       "The sound of track " << track << " in file " << m_joinPart + 1 << " of the join starts "
                                             << (gap + 500000) / 1000000 << " ms after the sound before it ends: it "
                                             << "starts after a gap, with its picture.");
            }
        }
        if (sound.origin == -1)
        {
            sound.origin = ns;
            sound.shift = 0;
        }
        sound.started = true;
        sound.prev = -1;
    }
    // ** AND A PAUSE INSIDE A PART OF THE JOIN GOES ON AT ITS OWN TIME TOO. ** As for the sound of one file
    // (noteSoundGap): where the sound of a part pauses for more than 10 seconds while its picture goes on (soundPause),
    // the track's times have a gap there. It was looked for in a file that is not joined only, so in a join the sound
    // after such a pause came straight after the sound before it, up to a minute early. The gap begins where the sound
    // handed on so far ends, as the reader counts it, and the frame after it comes at its place on the timeline.
    else if (sound.pause && sound.end != -1 && ns + sound.shift > sound.end)
    {
        const int64_t gap = ns + sound.shift - sound.end;
        m_timeGaps[track].emplace_back(sound.end - sound.origin, gap);
        LTRACE(LT_INFO, 2,
               "Track " << track << " in file " << m_joinPart + 1 << " of the join has no data from "
                        << floatToTime(static_cast<double>(sound.end - sound.origin) / 1e9) << " for "
                        << (gap + 500000) / 1000000
                        << " ms, while the picture goes on: its sound goes on after a gap, at its own time.");
        sound.end += gap;
    }
    sound.pause = false;
    if (sound.prev != -1 && ns > sound.prev && (sound.step <= 0 || ns - sound.prev < sound.step))
        sound.step = ns - sound.prev;
    if (sound.prev != -1 && ns > sound.prev)
        sound.lastStep = ns - sound.prev;
    sound.prev = ns;
    // Frames of one length (counted) follow on as the reader counts them: their block times are rounded to the
    // file's timestamp step, which over a few joints of short frames added up to more than half a frame. A frame of
    // unknown length whose frames differ in length (variable: Vorbis, FLAC) is taken to be as long as the one before
    // it, as the last packets of Vorbis are: the shortest step of a file with short blocks is an eighth of that.
    const int64_t unknownLen = variable && sound.lastStep > 0 ? sound.lastStep : sound.step;
    const int64_t end = counted && !partStart && lengthNs > 0
                            ? sound.end + lengthNs
                            : ns + sound.shift + (lengthNs > 0 ? lengthNs : unknownLen);
    if (end >= sound.end)
    {
        sound.end = end;
        sound.pad = padNs;
    }
    return true;
}

// ** A SOUND TRACK THAT STOPS FOR A WHILE GOES ON AT ITS OWN TIME. ** The audio readers count the frames they are
// given, so where a track of one file has no blocks for a while, as a commentary or a second language that drops out
// for a minute of a recording, its sound after that came straight after the sound before: a minute early against the
// picture, to its end. Where the next block comes more than GAP_MIN after the one before while the first video goes
// on without a jump of its own time, the track's times have a gap there (takeTimeGaps), as at a joint of a join.
// Shorter gaps are left as they were. As TSDemuxer::noteSoundGap.
//
// ** AND THE SOUND AFTER LOST BLOCKS GOES ON AT ITS OWN TIME. ** Where blocks of the file were lost to damage since the
// track's block before (noteSkip), the sound after them came straight after the sound before as well: 30 lost AC-3
// blocks, and the sound ran 960 ms ahead of its picture to the end. Each block holds the time it is played at, so
// where this block comes later than the end of the block before by more than half a frame and up to 10 s, the track's
// times have a gap there too, forward only. Not where the picture lost blocks at the same place, which its reader
// counts as well, so that the picture comes early by its loss: the sound stays with the picture then, as before.
//
// lenNs: the length of the block's frames (soundLenNs), 0 where not known; frameNs: of one frame; byData: the
// reader places the gap by the bytes of the block (Opus, Vorbis, FLAC, whose frames differ in length).
void MatroskaDemuxer::noteSoundGap(const int track, const int64_t ns, const int64_t lenNs, const int64_t frameNs,
                                   const bool byData)
{
    const SoundGap before = m_soundGap[track];
    int64_t gap = soundPause(track, ns, lenNs);
    const bool pause = gap > 0;
    if (!pause && before.origin != -1 && before.skips != m_skips && ns > before.prev)
    {
        // the end of the block before: its frames, else the longer of the shortest step and the step into it, so
        // that blocks of different lengths make no gap
        const int64_t end =
            before.prev + (before.prevLen > 0 ? before.prevLen : (std::max)(before.step, before.lastStep));
        const int64_t hole = ns - end;
        const int64_t frame = frameNs > 0 ? frameNs : before.step;
        const bool nearPicture = m_gapVideoTrack == -1 || std::llabs(ns - m_gapVideoPrev) < INT64_C(5000000000);
        // more than half a frame, and more than a step of the file's block times, by which the times are rounded
        if (end > before.prev && frame > 0 && hole > (std::max)(frame / 2, static_cast<int64_t>(m_timestampScale)) &&
            hole <= INT64_C(10000000000) && nearPicture && before.videoJumps == m_videoJumps)
        {
            // the picture went on through the hole: no lost block named the video track, and where a lost block
            // could be of any track, the first video has at least half the blocks since that the hole would hold
            const int64_t videoFrame =
                m_gapVideoTrack >= 0 ? static_cast<int64_t>(tracks[m_gapVideoTrack]->default_duration) : 0;
            const int64_t videoSince =
                before.videoAtSkip >= 0 ? static_cast<int64_t>(m_videoBlocks) - before.videoAtSkip : 0;
            const bool pictureOn = (m_videoSkips == before.videoSkips &&
                                    (m_unknownSkips == before.unknownSkips || m_gapVideoTrack == -1 ||
                                     (videoFrame > 0 && videoSince > 0 && videoSince * videoFrame * 2 >= hole))) ||
                                   (m_gapVideoTrack >= 0 && takesLossMarks(tracks[m_gapVideoTrack]) &&
                                    m_pidFilters.find(m_gapVideoTrack + 1) == m_pidFilters.end());
            if (pictureOn)
                gap = hole;
            else
            {
                std::ostringstream line;
                line << "Track " << track << " has lost blocks from "
                     << floatToTime(static_cast<double>(end - before.origin) / 1e9) << " for "
                     << (hole + 500000) / 1000000
                     << " ms, and the picture may have lost blocks there too: its sound stays with the picture.";
                sayOnce(line.str());
            }
        }
    }
    SoundGap& sound = m_soundGap[track];
    sound.skips = m_skips;
    sound.videoSkips = m_videoSkips;
    sound.unknownSkips = m_unknownSkips;
    sound.videoAtSkip = -1;
    if (gap <= 0)
        return;
    const int64_t end = ns - gap;
    const int64_t origin = sound.origin;
    if (byData)
        m_placedGaps[track].push_back(PlacedGap{m_queuedPackets, ns - origin, end - origin, gap});
    else
        m_timeGaps[track].emplace_back(end - origin, gap);
    if (pause)
        LTRACE(LT_INFO, 2,
               "Track " << track << " has no data from " << floatToTime(static_cast<double>(end - origin) / 1e9)
                        << " for " << (gap + 500000) / 1000000
                        << " ms, while the picture goes on: its sound goes on after a gap, at its own time.");
    else
    {
        std::ostringstream line;
        line << "Track " << track << " has lost blocks from " << floatToTime(static_cast<double>(end - origin) / 1e9)
             << " for " << (gap + 500000) / 1000000 << " ms: its sound goes on after a gap, at its own time.";
        sayOnce(line.str());
    }
}

// ** SAID ONCE. ** A job reads a file more than once: a line on blocks lost from a track came once for each reading.
// A quiet look at the file, which shows nothing, does not use the once up: the line was then left out of the job.
void MatroskaDemuxer::sayOnce(const std::string& line) const
{
    static std::set<std::string> said;
    if (!traceWarnings::quiet() && said.insert(m_sourceName + '|' + line).second)
        LTRACE(LT_INFO, 2, line);
}

// ** A PAUSE OF AAC, OPUS, VORBIS OR FLAC IN A PART OF AN ORDERED EDITION GOES ON AT ITS OWN TIME. ** In a file read
// as its ordered edition the sound of these codecs after a pause of more than 10 seconds came straight after the sound
// before it, a minute early to its end. Inside one part the file's own times hold: the gap is from the end of the
// block before to this block (soundPause), and it comes where the sound before it ends on the timeline of the
// edition, from the track's first frame on it. From one part to the next the edition goes on elsewhere in the file,
// and that is no pause. fileNs: the block's time in its file; outNs: on the timeline; byData as for noteSoundGap.
void MatroskaDemuxer::noteTimelinePause(const int track, const int64_t fileNs, const int64_t outNs, const int64_t lenNs,
                                        const bool byData)
{
    SoundGap& sound = m_soundGap[track];
    const bool samePart = sound.origin != -1 && sound.part == m_joinPart;
    const int64_t start = m_timelineSoundStart.emplace(track, outNs).first->second;
    const int64_t pause = soundPause(track, fileNs, lenNs);
    sound.part = m_joinPart;
    if (pause <= 0 || !samePart)
        return;
    const int64_t to = outNs - start;
    if (byData)
        m_placedGaps[track].push_back(PlacedGap{m_queuedPackets, to, to - pause, pause});
    else
        m_timeGaps[track].emplace_back(to - pause, pause);
    LTRACE(LT_INFO, 2,
           "Track " << track << " has no data from " << floatToTime(static_cast<double>(to - pause) / 1e9) << " for "
                    << (pause + 500000) / 1000000
                    << " ms, while the picture goes on: its sound goes on after a gap, at its own time.");
}

// ** DAMAGED BLOCKS ARE SAID. ** An element of a Cluster of a kind the reader does not know, as a block whose ID is
// damaged is one, is stepped over; so is a block of a track the file does not have, and a BlockGroup without its
// Block, and a block whose frame sizes do not fit it. What they held is lost, and it was said in a report file only:
// the mux ended as successful without a word.
// The first loss of a file is said now, with its time; the sound after a loss goes on at its own time
// (noteSoundGap). trackNumber: the track the lost bytes name, -1 where they name none; ticks: their time, in the file's
// ticks, -1 where not known (the time of the block before is said then).
void MatroskaDemuxer::noteSkip(const std::string& what, const int64_t trackNumber, const int64_t ticks,
                               const int64_t clusterTicks)
{
    for (auto& [pid, sound] : m_soundGap)
        if (sound.videoAtSkip < 0)
            sound.videoAtSkip = static_cast<int64_t>(m_videoBlocks);
    ++m_skips;
    const int track = trackNumber >= 0 ? trackIndexByNumber(trackNumber) : -1;
    if (track < 0)
        ++m_unknownSkips;
    else if (tracks[track]->type == IOContextTrackType::VIDEO)
        ++m_videoSkips;
    m_videoLossPending = m_videoLossPending || track < 0 || tracks[track]->type == IOContextTrackType::VIDEO;
    const int64_t ns = ticks >= 0                   ? ticks * static_cast<int64_t>(m_timestampScale)
                       : m_lastBlockNs != INT64_MIN ? m_lastBlockNs
                                                    : clusterTicks * static_cast<int64_t>(m_timestampScale);
    static std::set<std::string> warned;  // a job opens a file more than once
    const size_t part = m_joinPart + (m_nextPartHeader ? 1 : 0);
    const std::string& file = part < m_joinFiles.size() ? m_joinFiles[part] : m_sourceName;
    if (!traceWarnings::quiet() && warned.insert(file).second)
        LTRACE(LT_WARN, 2,
               "Warning: " << file << " has " << what << " at " << floatToTime(static_cast<double>(ns) / 1e9)
                           << ". It is left out, and so is any later one; where it is a damaged block, what it held is "
                              "missing.");
}

// Whether a frame can be one of a track whose frames are marked: a NAL unit of the size the block has (H.264, HEVC,
// VVC), the sync word of AC-3, E-AC-3, DTS, MPEG audio and FLAC. 1 or 0; -1 for a track of any other codec.
int MatroskaDemuxer::markedFrameFits(const MatroskaTrack* track, const uint8_t* data, const int size)
{
    if (track->codec_id == nullptr || track->encodingAlgo >= 0 || size <= 0)
        return -1;
    const auto is = [track](const char* prefix) { return strncmp(track->codec_id, prefix, strlen(prefix)) == 0; };
    const auto word = [data, size](const uint32_t sync)
    { return size >= 4 && (static_cast<uint32_t>(data[0]) << 24 | data[1] << 16 | data[2] << 8 | data[3]) == sync; };
    if (const auto* video = dynamic_cast<const ParsedH264TrackData*>(track->parsed_priv_data))
        return video->firstUnitFits(data, size) ? 1 : 0;
    if (is("A_AC3") || is("A_EAC3"))
        return size >= 2 && data[0] == 0x0B && data[1] == 0x77 ? 1 : 0;
    if (is("A_DTS"))  // core (16 bit and 14 bit, either byte order) or an extension substream
        return word(0x7FFE8001) || word(0xFE7F0180) || word(0x1FFFE800) || word(0xFF1F00E8) || word(0x64582025) ? 1 : 0;
    if (is("A_MPEG/L"))
        return size >= 2 && data[0] == 0xFF && (data[1] & 0xE0) == 0xE0 ? 1 : 0;
    if (strcmp(track->codec_id, kCodecA_FLAC) == 0)
        return size >= 2 && data[0] == 0xFF && (data[1] & 0xFE) == 0xF8 ? 1 : 0;
    return -1;
}

// ** A SOUND BLOCK THAT WAS LEFT OUT IS NOT SAID OF THE PICTURE. ** A block left out because it was not of the sound
// track its number named was taken as lost bytes of any track, and the picture was told so: where no key picture came
// within 10 s, "pictures were lost" was said though the block was of another sound track. Where no picture track of
// the file can hold the block (its NAL unit does not fit any of them), it is now taken as lost sound, of the track it
// named; each sound track finds its own hole by its block times. -1 (any track) where a picture can hold it, where a
// picture track's frames are not checked (another codec, or its own first block did not fit), or where the block was
// left out on a picture track.
int64_t MatroskaDemuxer::lostBlockTrack(const MatroskaTrack* named, const uint8_t* data, const int size) const
{
    if (named->type != IOContextTrackType::AUDIO)
        return -1;
    for (int i = 0; i < num_tracks; i++)
    {
        const MatroskaTrack* other = tracks[i];
        if (other == named || other->type != IOContextTrackType::VIDEO)
            continue;
        const auto checked = m_trackFits.find(other->num);
        if (markedFrameFits(other, data, size) != 0 || (checked != m_trackFits.end() && !checked->second))
            return -1;
    }
    return named->num;
}

// Whether the first frame of a block can be one of its track: a NAL unit of the size the block has for H.264, HEVC
// and VVC, the sync word of AC-3, E-AC-3, DTS, MPEG audio and FLAC, the frame of AAC, Opus, Vorbis and PCM as
// soundFrameFits tells it. Every other codec, and a track whose frames are compressed or have their first bytes
// stripped, is not checked. Nor is a track whose first block is not of its codec itself (a track with a wrong codec
// name, which the detection reads by its data): only a block that differs from the blocks of its track before it is
// taken for one of another track. For AAC, Opus and Vorbis the first blocks are read ahead where one of them does not
// fit, to tell the blocks of another track among them from a track of another kind (see below).
bool MatroskaDemuxer::blockFitsTrack(const MatroskaTrack* track, const uint8_t* data, const int size,
                                     const int64_t ticks, const bool secondFrame)
{
    if (track->codec_id == nullptr || track->encodingAlgo >= 0 || size <= 0)
        return true;
    bool fits = true;
    if (const int marked = markedFrameFits(track, data, size); marked >= 0)
        fits = marked > 0;
    else
    {
        // ** AND FOR AAC, OPUS, VORBIS AND PCM, AFTER A START THAT FITS. ** These have no sync word: a frame of
        // another kind fits their check now and then (soundFrameFits). So only a track whose first FITTING_START blocks
        // all fit is taken as one of its codec; a track of another kind under their name fits so long a run hardly
        // ever, and is not checked.
        TrackStart& start = trackStart(track);
        if (!secondFrame)
            start.blockPlace = -1;
        // ** AN AAC BLOCK THAT CANNOT BE A FRAME, IN A TRACK OF AAC FRAMES. ** Where the first blocks named an AAC
        // track were picture blocks, they came before the run, so the check was off for the track; each got an ADTS
        // header whose length could not tell its size, the frames after it were not found, and the whole track was left
        // out as one whose kind cannot be told. A block that no ADTS frame can hold, or that is larger than any frame
        // of its configuration (cannotBeFrame), now has the first blocks of the track read ahead (holdsAacFrames):
        // where they hold a run of AAC frames one frame time apart, such a block is left out wherever it is, and the
        // run goes on without it. A track that only has the name and holds other data is not touched.
        if (const auto* aac = dynamic_cast<const ParsedAACTrackData*>(track->parsed_priv_data);
            aac != nullptr && aac->cannotBeFrame(size))
        {
            if (start.aac < 0)
                start.aac = holdsAacFrames(track, start) ? 1 : 0;
            if (start.aac > 0)
            {
                start.blockPlace = NOT_COUNTED;
                return false;
            }
        }
        int& run = m_trackFitRun.emplace(track->num, 0).first->second;
        if (run < 0)
            return true;
        const int sound = soundFrameFits(track, data, size, ticks);
        if (sound < 0)
            return true;
        // ** THE BLOCKS BEFORE THE RUN. ** A block of another track among the first blocks of the track turned the
        // check off before the run, and went to its reader. At the first block before the run that does not fit, the
        // first blocks are read ahead (leadingBlocks): where the run of FITTING_START blocks that fit starts after at
        // most FITTING_START blocks and all the blocks read after it fit, those before it that do not fit are left out,
        // and the run is counted from there. A file whose blocks all fit is not read ahead. Not so for PCM: a PCM file
        // may cut and time its blocks in any way, so a block of it is never told to be another track's at the start.
        if (run < FITTING_START && pcmFrameBytes(track) == 0)
        {
            // a laced block takes one place, also where its second frame is asked for (the look ahead counts it so)
            if (secondFrame && start.blockPlace == NOT_COUNTED)
                return sound > 0;  // its first frame was left out as no frame, which the look ahead does not count
            const int place = secondFrame && start.blockPlace >= 0 ? start.blockPlace : start.read++;
            start.blockPlace = place;
            if (start.lead < 0 && sound == 0)
                start.lead = leadingBlocks(track, start);
            if (place < start.lead)
            {
                run = 0;
                return sound > 0;
            }
        }
        if (sound > 0)
        {
            run = (std::min)(run + 1, FITTING_START);
            return true;
        }
        if (run >= FITTING_START)
            return false;
        run = -1;
        return true;
    }
    const auto [first, added] = m_trackFits.emplace(track->num, fits);
    return fits || !first->second;
}

// ** VORBIS AND PCM. ** A Vorbis audio packet begins with the bit 0 and the number of one of the modes of its setup
// header; the blocks of a PCM track hold whole sample frames (the channels times the bytes of a sample), but for the
// last one. AAC and Opus: their track data (frameFits, packetFits). 1: the frame can be one of the track, 0: it
// cannot, -1: not checked. ticks: the block's time in the file, -1 where not known.
int MatroskaDemuxer::soundFrameFits(const MatroskaTrack* track, const uint8_t* data, const int size,
                                    const int64_t ticks)
{
    if (const auto* aac = dynamic_cast<const ParsedAACTrackData*>(track->parsed_priv_data))
        return aac->frameFits(data, size);
    if (const auto* opus = dynamic_cast<const ParsedOpusTrackData*>(track->parsed_priv_data))
        return opus->packetFits(data, size);
    if (track->type != IOContextTrackType::AUDIO)
        return -1;
    if (track->codec_id != nullptr && strcmp(track->codec_id, kCodecA_VORBIS) == 0)
    {
        const VorbisStreamReader* modes = vorbisModes(track);
        return modes ? (modes->blockSizeOf(data, size) > 0 ? 1 : 0) : -1;
    }
    const int frame = pcmFrameBytes(track);
    if (frame <= 0)
        return -1;
    if (size % frame == 0)
        return 1;
    // part of a frame: in the last block of a track whose source ends inside a frame, which the blocks ahead tell
    // (nextBlockAt); in a join and in a file read as its ordered edition they are not looked for
    const bool timeline = m_joinPart < m_joinRanges.size() && m_joinRanges[m_joinPart].startNs >= 0;
    if (ticks < 0 || timeline || m_joinFiles.size() > 1 || m_clusterPos < 0)
        return -1;
    return nextBlockAt(track->num, ticks) >= 0 ? 0 : 1;
}

// The bytes of a sample frame of a PCM track: the channels times the bytes of a sample (A_PCM/*), or the block align
// of a WAVEFORMATEX of integer or float PCM (A_MS/ACM); 0 for any other track.
int MatroskaDemuxer::pcmFrameBytes(const MatroskaTrack* track)
{
    if (track->type != IOContextTrackType::AUDIO || track->codec_id == nullptr)
        return 0;
    const auto* audio = static_cast<const MkvAudioTrack*>(track);
    int frame = 0;
    if (strncmp(track->codec_id, "A_PCM/", 6) == 0)
        frame = audio->channels * ((audio->bitdepth + 7) / 8);
    else if (strcmp(track->codec_id, kCodecA_MS_ACM) == 0 && track->codec_priv &&
             track->codec_priv_size >= 16)
    {
        // WAVEFORMATEX: the format tag of integer or float PCM, or of WAVEFORMATEXTENSIBLE with the SubFormat of one
        // of them, then its block align
        const uint8_t* priv = track->codec_priv;
        static constexpr uint8_t baseGuid[14] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80,
                                                 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        const int tag = priv[0] | priv[1] << 8;
        const int sub = track->codec_priv_size >= 40 && memcmp(priv + 26, baseGuid, sizeof(baseGuid)) == 0
                            ? priv[24] | priv[25] << 8
                            : 0;
        if (tag == 1 || tag == 3 || (tag == 0xFFFE && (sub == 1 || sub == 3)))
            frame = priv[12] | priv[13] << 8;
    }
    return frame;
}

// The length of the sound of a block of laces frames: the samples its frames say for Opus and FLAC, else laces x
// DefaultDuration; 0 where not known. data: its first frame, laceSize: the frames' sizes, size: the bytes they have.
int64_t MatroskaDemuxer::blockSoundNs(const MatroskaTrack* track, const uint8_t* data, const int* laceSize,
                                      const int laces, const int size)
{
    const bool opus = track->codec_id != nullptr && strcmp(track->codec_id, "A_OPUS") == 0;
    const int flacRate = track->codec_id != nullptr && strcmp(track->codec_id, kCodecA_FLAC) == 0
                             ? flacSampleRate(track)
                             : 0;
    if ((opus || flacRate > 0) && track->encodingAlgo < 0)
    {
        int64_t samples = 0;
        int left = size;
        for (int i = 0; i < laces && samples >= 0; i++)
        {
            const int frame = laceSize[i] > 0 && laceSize[i] <= left
                                  ? (opus ? OpusStreamReader::parseFrameSamples(data, laceSize[i])
                                          : flacFrameSamples(data, laceSize[i]))
                                  : 0;
            samples = frame > 0 ? samples + frame : -1;
            data += (std::max)(laceSize[i], 0);
            left -= (std::max)(laceSize[i], 0);
        }
        if (samples > 0)
            return samples * INT64_C(1000000000) / (opus ? 48000 : flacRate);
    }
    return track->default_duration > 0 ? laces * static_cast<int64_t>(track->default_duration) : 0;
}

// The reader of the modes of a Vorbis track's setup header, made at the first ask; null where the track has none it
// can read.
const VorbisStreamReader* MatroskaDemuxer::vorbisModes(const MatroskaTrack* track)
{
    auto [modes, added] = m_vorbisModes.emplace(track->num, nullptr);
    if (added && track->codec_priv && track->codec_priv_size > 0)
    {
        modes->second = std::make_unique<VorbisStreamReader>();
        if (!modes->second->setCodecPrivate(track->codec_priv, track->codec_priv_size))
            modes->second.reset();
    }
    return modes->second.get();
}

// The length of the samples of bytes of a PCM track: whole sample frames at its rate; 0 for any other track, and for
// one whose frames are compressed or stripped.
int64_t MatroskaDemuxer::pcmSoundNs(const MatroskaTrack* track, const int64_t bytes)
{
    const int frame = track->encodingAlgo < 0 ? pcmFrameBytes(track) : 0;
    const int64_t rate = frame > 0 ? static_cast<const MkvAudioTrack*>(track)->samplerate : 0;
    return rate > 0 && bytes > 0 ? bytes / frame * INT64_C(1000000000) / rate : 0;
}

// ** A BLOCK OF PCM OR VORBIS IS AS LONG AS ITS SAMPLES. ** Where blocks were lost, each sound track looks for a hole
// from the end of its block before (noteSoundGap), and a block that names no length (no DefaultDuration) was taken to
// end a step of the track's block times after it: where the blocks of a PCM track differ in size, or a Vorbis track
// changes between its short and long blocks, a step is not the length of the block, and a hole was found where nothing
// was lost, and the sound after it put later by it. A PCM block is now as long as its whole sample frames at its rate,
// a Vorbis packet as a quarter of the block before it and a quarter of its own (the modes of its setup header); a
// packet that is not audio gives no samples and leaves the block before as it was. Else as blockSoundNs. Once a
// block, in the order of the file.
int64_t MatroskaDemuxer::soundLenNs(const MatroskaTrack* track, const uint8_t* data, const int* laceSize,
                                    const int laces, const int size)
{
    if (track->type != IOContextTrackType::AUDIO || track->codec_id == nullptr)
        return 0;
    if (const int64_t pcmNs = pcmSoundNs(track, size); pcmNs > 0)
        return pcmNs;
    if (strcmp(track->codec_id, kCodecA_VORBIS) == 0 && track->encodingAlgo < 0)
    {
        const VorbisStreamReader* modes = vorbisModes(track);
        if (modes == nullptr || modes->sampleRate() <= 0)
            return 0;
        int& prev = m_vorbisPrevBlock[track->num];
        int64_t samples = 0;
        int left = size;
        for (int i = 0; i < laces && laceSize[i] >= 0 && laceSize[i] <= left; i++)
        {
            // a packet that is not audio has no samples, and the block before stays the one before, as its reader
            // counts them
            if (const int block = laceSize[i] > 0 ? modes->blockSizeOf(data, laceSize[i]) : 0; block > 0)
            {
                samples += (prev > 0 ? prev : block) / 4 + block / 4;
                prev = block;
            }
            data += laceSize[i];
            left -= laceSize[i];
        }
        return samples > 0 ? samples * INT64_C(1000000000) / modes->sampleRate() : 0;
    }
    return blockSoundNs(track, data, laceSize, laces, size);
}

// ** AND SO DOES THE PICTURE. ** A video reader counts its pictures: after picture blocks lost to damage, every picture
// came early by the pictures lost, to the end, and the sound with it. Each block holds its own time, as a PES of a
// transport stream does, and the reader is told it as there (MPEGStreamReader::addTimeJump): the time of the block
// before the loss and of the three before it, of the first block after it, and of each block up to 10 s on, in which
// the key picture that starts the next group comes. Only after a loss that can be of the picture (noteSkip). packet:
// the number of the packet delivered; pts: its time, in internal ticks.
void MatroskaDemuxer::markVideoBlock(const int pid, const VideoBlock& block)
{
    constexpr int64_t TEN_S = INT64_C(10000000000);
    const int64_t byte = m_handedBytes[pid];
    const auto mark = [&](const int64_t at, const int64_t time, const int64_t lead, const int64_t kind)
    { videoMark(pid, at, time, lead, kind); };
    // the marks of a hole for this block, found before it was delivered
    if (const auto hole = m_holeMarks.find(block.id); hole != m_holeMarks.end())
    {
        if (block.leadNs >= 0)
            mark(byte, block.ns, block.leadNs, hole->second);
        m_holeMarks.erase(hole);
    }
    if (block.leadNs >= 0)
    {
        m_holeHanded.emplace_back(block.id, HandedVideo{byte, block.ns, block.leadNs});
        while (m_holeHanded.size() > 64 &&
               (m_holesWaitingByte.empty() ||
                m_holeHanded.front().second.byte < m_holesWaitingByte.front() - HOLE_BACK_BYTES))
            m_holeHanded.pop_front();
    }
    if (block.afterLoss && block.leadNs >= 0 && !m_videoHanded.empty() &&
        std::llabs(m_videoHanded.back().ns - block.ns) <= TEN_S)
    {
        for (const HandedVideo& before : m_videoHanded)
            if (std::llabs(before.ns - block.ns) <= TEN_S)
                mark(before.byte, before.ns, before.leadNs, MPEGStreamReader::LOSS_MARK_BEFORE);
        mark(byte, block.ns, block.leadNs, MPEGStreamReader::LOSS_MARK_AFTER);
        m_videoFollowNs = block.ns + TEN_S;
    }
    else if (m_videoFollowNs != -1 && block.leadNs >= 0 && block.ns <= m_videoFollowNs &&
             block.ns > m_videoFollowNs - TEN_S - INT64_C(1000000000))
        mark(byte, block.ns, block.leadNs, MPEGStreamReader::LOSS_MARK_TIME);
    else
        m_videoFollowNs = -1;
    if (block.leadNs < 0)
        return;  // a block whose decoding time is not known yet measures nothing
    m_videoHanded.push_back(HandedVideo{byte, block.ns, block.leadNs});
    if (m_videoHanded.size() > 4)
        m_videoHanded.pop_front();
}

// A mark of the first video's block at byte at of its data, at ns, decoded leadNs before it
void MatroskaDemuxer::videoMark(const int pid, const int64_t at, const int64_t ns, const int64_t leadNs,
                                const int64_t kind)
{
    // the blocks of a Video for Windows track hold the decoding times of their pictures (MatroskaMuxer writes them so):
    // their times are the decoding times, with nothing to take off
    const char* codec =
        m_gapVideoTrack >= 0 && m_gapVideoTrack < num_tracks ? tracks[m_gapVideoTrack]->codec_id : nullptr;
    const int64_t decoding = codec != nullptr && strcmp(codec, kCodecV_MS_VFW_FOURCC) == 0
                                 ? MPEGStreamReader::LOSS_MARK_DECODE_TIME
                                 : 0;
    // the decoding time as the presentation time less it, in 90 kHz ticks, 0 to 10 s
    const int64_t ticks =
        decoding != 0 ? 0 : (std::min)((std::max)(leadNs * 9 / 100000, int64_t{0}), int64_t{10 * 90000});
    m_soundJumps[pid].push_back(TimeJump{at, ns, kind + decoding + ticks * MPEGStreamReader::LOSS_MARK_DTS, PES_MARK});
}

// The first video's block at ns, queued as the packet m_queuedPackets, for markVideoBlock. Its decoding time: the
// blocks of a track come in the order they are decoded, so the times at which they are decoded are their presentation
// times in rising order, as far back as pictures are shown after later ones: each block is decoded at the earliest of
// the times of the last blocks not taken yet (VIDEO_REORDER of them). The blocks before that many came measure nothing.
void MatroskaDemuxer::noteVideoBlock(const int64_t ns)
{
    m_videoPtsWindow.insert(ns);
    int64_t leadNs = -1;
    if (m_videoPtsWindow.size() > VIDEO_REORDER)
    {
        leadNs = ns - *m_videoPtsWindow.begin();
        m_videoPtsWindow.erase(m_videoPtsWindow.begin());
    }
    // ** A HOLE IN THE SOURCE'S PICTURE TIMES. ** Where a recorder left out pictures and no block is lost, the block
    // times step on by the pictures left out, and a reader that counts its pictures came early against the sound by
    // them, to the end. The blocks around such a hole are marked as around a loss, as a clean hole, and the reader goes
    // on at the block time from the first picture after it (MPEGStreamReader::keepHole), or, for an uneven stretch,
    // says how far it stands from it. A block delivered already takes its marks at the bytes it had; the others when
    // they are delivered. Not after a loss of a block, nor while its marks run (m_videoFollowNs).
    //
    // ** NOT WHERE THE RATE OF THE TRACK HOLDS THE HOLE. ** The reader times the pictures at the rate the track gives
    // (getTrackFps), and a writer may give as DefaultDuration the mean length of the pictures, the holes taken in: a
    // track of 25 fps with three pictures left out in 8 s gave 24.631 fps. Its holes are spread over the track by that
    // rate already, and a hole kept on top of it was counted twice: the picture came late by it, to the end, with a
    // line that said it was in step. Such a hole is left to the rate (PictureHoles::setRate), as at any rate other than
    // that of the block times: a DefaultDuration of a field on blocks that step by frames times them at twice their
    // speed, and a hole kept there was said to be in step with the sound where it was not. The rate is that of the
    // source's picture times as the reader takes them (readerRateNs), with fps= of the line or without.
    const uint64_t id = m_videoBlockIds++;
    noteClockStep(ns);
    m_holes.setTolerance(static_cast<int64_t>(m_timestampScale) + 25000);
    const bool gapTrack = m_gapVideoTrack >= 0 && m_gapVideoTrack < num_tracks;
    const int64_t timedNs = gapTrack ? readerRateNs(m_gapVideoTrack) : 0;
    m_holes.setRate(timedNs, gapTrack ? m_readerAltNs : 0);
    m_longHoles.setTolerance(static_cast<int64_t>(m_timestampScale) + 25000);
    m_longHoles.setRate(timedNs, gapTrack ? m_readerAltNs : 0);
    if (m_videoLossPending || m_videoFollowNs != -1)
    {
        m_holes.reset();
        m_longHoles.reset();
    }
    else
    {
        PictureHoles<HoleBlock>::Found found;
        if (m_holes.add(HoleBlock{ns, id, m_clockSteps.inFile}, found) && m_gapVideoTrack >= 0)
            do
            {
                m_holesWaiting.push_back(found);
                m_holesWaitingByte.push_back(m_handedBytes[m_gapVideoTrack + 1]);
                m_holesWaitingRead.push_back(m_processedBytes);
            } while (m_holes.more(found));  // the further clean holes of a stretch split
        if (m_longHoles.add(HoleBlock{ns, id, m_clockSteps.inFile}, found) && m_gapVideoTrack >= 0)
            do
                if ((found.clean || found.longerBy > found.step / 2) && found.to - found.from > INT64_C(2000000000))
                {
                    m_holesWaiting.push_back(found);
                    m_holesWaitingByte.push_back(m_handedBytes[m_gapVideoTrack + 1]);
                    m_holesWaitingRead.push_back(m_processedBytes);
                }
            while (m_longHoles.more(found));
    }
    handOnHoles(false);
    // ** A HOLE LEFT TO THE RATE IS SAID. ** (PictureHoles::leftToRate) Where the track is timed at a rate that is not
    // the step of its times, as a DefaultDuration of the mean length of its pictures or, without one, the rate of its
    // first pictures' times, a hole was left to that rate without a word, as tsMuxeR 4.0.0 left every hole, and two
    // holes close together got the warning of an uneven stretch with a length the rate had spread already, as any
    // other uneven stretch there did. Each such hole or stretch is said, at the time the file gives it, with the rate
    // the track is timed at (a stretch with no length), by the demuxer the mux reads only (m_muxRead): a look at the
    // file does not know fps= of the line, which may time the track at its own step. Not where the sound pauses too
    // and the pictures around the hole step at that rate: those after it are in step with the sound then
    // (sayLeftHoles).
    const auto nextLeft = [this](PictureHoles<HoleBlock>::Left& left)
    {
        if (m_holes.leftToRate(left))
            return true;
        while (m_longHoles.leftToRate(left))
            if (left.length > 0 && left.to - left.from > INT64_C(2000000000))
                return true;  // (the shorter ones are among those of m_holes)
        return false;
    };
    for (PictureHoles<HoleBlock>::Left left{}; nextLeft(left);)
    {
        const int64_t from = left.from;
        const int64_t to = left.to;
        const int64_t length = left.length;
        const int64_t rateNs = m_gapVideoTrack >= 0 && m_gapVideoTrack < num_tracks ? readerRateNs(m_gapVideoTrack) : 0;
        const size_t part = m_joinPart + (m_nextPartHeader ? 1 : 0);
        std::ostringstream line;
        line << "Warning: track " << m_gapVideoTrack + 1 << " of "
             << (part < m_joinFiles.size() ? m_joinFiles[part] : m_sourceName);
        if (length >= 0)
            line << ": the source's picture times have a hole of " << length / 1000000 << " ms before ";
        else
            line << ": the source's picture times do not step evenly before ";
        line << floatToTime(static_cast<double>(to) / 1e9, ',') << ". The track is timed at one rate, "
             << (rateNs > 0 ? 1e9 / static_cast<double>(rateNs) : 0.0) << " fps, and not at the step of its times: "
             << (length >= 0 ? "the hole is not kept, and the pictures around it stand off from their own times."
                             : "the pictures there stand off from their own times.");
        if (m_muxRead && !traceWarnings::quiet())
            m_leftWaiting.push_back({left, line.str(), m_processedBytes, m_clockSteps.inFile});
    }
    sayLeftHoles(false);
    m_videoBlocksQueued.push_back(VideoBlock{m_queuedPackets, ns, leadNs, m_videoLossPending, id});
    m_videoLossPending = false;
}

// The clock of the picture can go back within a file, as where two recordings were put together: which sound is still
// before that step (TSDemuxer::noteClockStep)
void MatroskaDemuxer::noteClockStep(const int64_t ns)
{
    const auto change = m_clockSteps.note(ns * 9 / 100000, m_joinPart);
    const auto all = [](int) { return true; };
    if (change == ClockSteps::Change::Back)
        m_soundTimes.stepBack(m_clockSteps.from * 100000 / 9, ns, m_clockSteps.inFile, all);
    else if (change == ClockSteps::Change::Undone)
        m_soundTimes.noStep(m_clockSteps.inFile, all);
}

int64_t MatroskaDemuxer::fileStartNs() const
{
    int64_t start = INT64_MAX;
    for (int i = 0; i < num_tracks; ++i)
        if (const auto first = m_firstTimecode.find(tracks[i]->num); first != m_firstTimecode.end())
        {
            if (tracks[i]->type == IOContextTrackType::VIDEO)
                return first->second * static_cast<int64_t>(m_timestampScale);
            start = (std::min)(start, first->second * static_cast<int64_t>(m_timestampScale));
        }
    return start == INT64_MAX ? 0 : start;
}

int64_t MatroskaDemuxer::partStartNs() const
{
    if (m_joinPart == 0)
        return fileStartNs();
    if (!m_joinRanges.empty())
        return INT64_MIN;
    return m_partFirstVideoNs != INT64_MIN ? m_partFirstVideoNs : m_partFirstBlockNs;
}

SoundTimes::Answer MatroskaDemuxer::soundAround(const HoleAsked& hole, const PIDSet& taken, const bool noMore) const
{
    size_t part = hole.part;
    int64_t from = hole.from;
    if (hole.parts != soundFiles())  // by the time on the timeline of the join
    {
        int64_t start = partOnTimelineNs();
        if (hole.start == INT64_MIN || start == INT64_MIN)
            return SoundTimes::Answer::None;
        part = m_joinPart;
        from += hole.start;
        for (auto before = m_soundParts.rbegin(); before != m_soundParts.rend() && from < start; ++before)
        {
            part = before->first;
            start = before->second.start;
        }
        from -= start;
    }
    const auto isTaken = [&](const int track) { return taken.count(track) != 0; };
    if (part < m_joinPart)
    {
        const auto read = m_soundParts.find(part);
        if (read == m_soundParts.end() || read->second.base.at(FILE_START) == INT64_MIN)
            return SoundTimes::Answer::None;
        from += read->second.base.at(FILE_START);
        return read->second.times->over(from, from + hole.to - hole.from, hole.length, isTaken, true, -1, hole.steps,
                                        true);
    }
    if (!m_joinRanges.empty() && (part != 0 || m_joinPart != 0))
        return SoundTimes::Answer::None;
    if (part > m_joinPart)
        return part < soundFiles() ? SoundTimes::Answer::Unknown : SoundTimes::Answer::None;
    for (int i = 0; i < num_tracks && !noMore; ++i)
        if (tracks[i]->type == IOContextTrackType::AUDIO && taken.count(i + 1) != 0 && !m_soundTimes.seen(i + 1))
            return SoundTimes::Answer::Unknown;
    const int64_t start = partStartNs();
    if (start == INT64_MIN)
        return noMore ? SoundTimes::Answer::None : SoundTimes::Answer::Unknown;
    from += start;
    const int64_t to = from + hole.to - hole.from;
    if (!noMore && !m_soundTimes.passed(to, isTaken, hole.steps))
        return SoundTimes::Answer::Unknown;
    return m_soundTimes.over(from, to, hole.length, isTaken, noMore, -1, hole.steps, true);
}

SoundTimes::Answer MatroskaDemuxer::soundAhead(const PictureHoles<HoleBlock>::Found& found)
{
    if (!m_secondLook || m_aheadLook || m_aheadFailed)
        return SoundTimes::Answer::Unknown;
    PIDSet sound;
    for (int i = 0; i < num_tracks; ++i)
        if (tracks[i]->type == IOContextTrackType::AUDIO && (m_takenPids.empty() || m_takenPids.count(i + 1) != 0))
            sound.insert(i + 1);
    if (sound.empty())
        return SoundTimes::Answer::Unknown;
    const std::string file = m_joinPart < m_joinFiles.size() ? m_joinFiles[m_joinPart] : m_sourceName;
    try
    {
        const traceWarnings::Mute mute;
#ifdef TSMUXER_TEST_HOOKS
        if (std::getenv("TSMUXER_TEST_AHEAD_FAIL") != nullptr)  // test builds only: the second look fails
            THROW(ERR_COMMON, "test: the second look fails")
#endif
        // a pipe or a device is read once, by the main reader: a second reader would take its bytes or wait for them
        if (TSDemuxer::isStreamFile(unquoteStr(file)))
            THROW(ERR_COMMON, "the source is read once")
        // a file opened by itself is read as it is stored, never as its ordered edition
        if (!m_ahead || m_aheadPart != m_joinPart)
        {
            m_ahead.reset();
            m_ahead = std::make_unique<MatroskaDemuxer>(m_readManager);
            m_ahead->m_aheadLook = true;
            m_ahead->openFile(file);
            m_aheadPart = m_joinPart;
            m_aheadEnded = false;
        }
        const SoundTimes& times = m_ahead->m_soundTimes;
        // it notes the steps back of the picture's clock as well (noteClockStep)
        const int steps = found.before.empty() ? 0 : found.before.back().steps;
        const auto past = [&](const int track)
        {
            const int64_t time = times.readTo(track);
            return time != INT64_MIN && time > found.to + INT64_C(1000000000) && !(steps > 0 && times.behind(track));
        };
        DemuxedData data;
        while (!m_aheadEnded &&
               (m_ahead->m_clockSteps.inFile < steps || !std::all_of(sound.begin(), sound.end(), past)))
        {
            int64_t discarded = 0;
            m_aheadEnded =
                m_ahead->simpleDemuxBlock(data, sound, discarded) == BufferedReader::DATA_EOF || m_ahead->m_demuxEnded;
            data.clear();
        }
        const auto taken = [&](const int track) { return sound.count(track) != 0; };
        if (m_aheadEnded)
            m_ahead->m_soundTimes.noMoreSteps(m_ahead->m_clockSteps.inFile, taken);
        const auto answer = times.over(found.from, found.to, found.longerBy, taken, true, -1, steps);
        return answer == SoundTimes::Answer::Unknown ? SoundTimes::Answer::None : answer;
    }
    catch (...)
    {
        m_ahead.reset();
        m_aheadFailed = true;
    }
    // the time of the gap, from the first picture, where it is known: in one file, or the first of a join
    std::string at;
    if (m_joinPart == 0 && found.from >= fileStartNs())
        at = " at " + floatToTime(static_cast<double>(found.from - fileStartNs()) / 1e9);
    LTRACE(LT_WARN, 2,
           "Warning: " << file
                       << ": the sound after a gap in the picture could not be checked, so picture and sound "
                          "may be out of step after the gap"
                       << at << ".");
    return SoundTimes::Answer::Unknown;
}

// What the sound does at a hole found when readAt bytes of the file were read. False: the hole waits, until the sound
// tracks that are muxed are read a second past it, or until the picture is SoundTimes::aheadBytes of the file on; then
// a second look reads on to its sound (soundAhead). ended: no more of the file comes, and nothing waits
bool MatroskaDemuxer::soundAtHole(const PictureHoles<HoleBlock>::Found& found, const int64_t readAt, const bool ended,
                                  SoundTimes::Answer& answer, const bool left, const int steps)
{
    const auto taken = [this](const int track) { return m_takenPids.empty() || m_takenPids.count(track) != 0; };
    if (ended)
        m_soundTimes.noMoreSteps(m_clockSteps.inFile, taken);
    bool toCome = false;
    for (int i = 0; i < num_tracks; ++i)
        toCome = toCome || (tracks[i]->type == IOContextTrackType::AUDIO && taken(i + 1) && !m_soundTimes.seen(i + 1));
    // ** A TRACK BEHIND IS NOT ENDED. ** Where the sound lies later in the file than the picture, the first block
    // of the sound read made a hole far after it look as if the sound had ended there, and it was told "no sound"
    // at once: the picture of a file with its sound last ran 4.4 s ahead of it. While more of the file comes, a
    // track read to more than 10 s before the hole is not known there (SoundTimes::EVERY_TRACK)
    answer = m_soundTimes.over(found.from, found.to, found.longerBy, taken, false, ended ? -1 : SoundTimes::EVERY_TRACK,
                               steps);
    const auto noneHere = [&answer]
    { return answer == SoundTimes::Answer::None || answer == SoundTimes::Answer::Silent; };
    const auto askOther = [&]
    {
        const int64_t start = partStartNs();
        if (!m_otherSound || start == INT64_MIN || !noneHere())
            return;
        const auto other = m_otherSound({found.from - start, found.to - start, found.longerBy, m_joinPart, soundFiles(),
                                         partOnTimelineNs(), answer == SoundTimes::Answer::Silent, left, steps});
        if (other != SoundTimes::Answer::None)
            answer = other;
    };
    if (!toCome)
        askOther();
    if (answer != SoundTimes::Answer::Unknown && !(noneHere() && toCome))
        return true;
    if (!ended && m_processedBytes - readAt <= SoundTimes::aheadBytes())
        return false;
    answer = m_soundTimes.over(found.from, found.to, found.longerBy, taken, true, -1, steps);
    if (!ended && (answer == SoundTimes::Answer::Unknown || noneHere()))
        if (const auto ahead = soundAhead(found);
            ahead != SoundTimes::Answer::Unknown &&
            (ahead != SoundTimes::Answer::None || answer != SoundTimes::Answer::Silent))
            answer = ahead;
    // where the file ends no sound comes after the hole
    if (answer == SoundTimes::Answer::Unknown)
        answer = SoundTimes::Answer::None;
    askOther();  // no sound of this file plays there: that of another file may
    return true;
}

// The warnings of the holes left to the rate (noteVideoBlock), each when its sound is known
void MatroskaDemuxer::sayLeftHoles(const bool ended)
{
    for (; !m_leftWaiting.empty(); m_leftWaiting.pop_front())
    {
        const LeftHole& hole = m_leftWaiting.front();
        if (hole.at.length > 0 && !hole.at.runsOff)
        {
            PictureHoles<HoleBlock>::Found found;
            found.from = hole.at.from;
            found.to = hole.at.to;
            found.longerBy = hole.at.length;
            auto answer = SoundTimes::Answer::None;
            if (!soundAtHole(found, hole.readAt, ended, answer, true, hole.steps))
                return;
            if (answer == SoundTimes::Answer::Paused)
            {
                noteClosed(m_gapVideoTrack + 1, found.from, found.to, hole.at.longerBy);
                continue;
            }
        }
        static std::set<std::string> said;  // a job reads a file more than once
        if (m_holesLeftSaid < 5 && said.insert(hole.line).second)
        {
            ++m_holesLeftSaid;
            LTRACE(LT_WARN, 2, hole.line);
        }
    }
}

// A hole waits here until its sound is known (soundAtHole)
void MatroskaDemuxer::handOnHoles(const bool ended)
{
    if (m_holesWaiting.empty())
        return;
    const int pid = m_gapVideoTrack + 1;
    for (; !m_holesWaiting.empty();
         m_holesWaiting.pop_front(), m_holesWaitingByte.pop_front(), m_holesWaitingRead.pop_front())
    {
        const PictureHoles<HoleBlock>::Found& found = m_holesWaiting.front();
        auto answer = SoundTimes::Answer::None;
        if ((found.clean || found.longerBy > found.step / 2) &&
            !soundAtHole(found, m_holesWaitingRead.front(), ended, answer, false,
                         found.before.empty() ? 0 : found.before.back().steps))
            return;
        if (answer == SoundTimes::Answer::Paused)
            noteClosed(pid, found.from, found.to, found.longerBy);
        if (answer == SoundTimes::Answer::Paused ||
            (found.to - found.from > INT64_C(2000000000) && (answer == SoundTimes::Answer::None || !found.clean)))
            continue;
        const int64_t kind = found.clean ? MPEGStreamReader::LOSS_MARK_CLEAN : MPEGStreamReader::LOSS_MARK_UNEVEN;
        const auto markOf = [&](const HoleBlock& hole, const int64_t of)
        {
            const auto handed = std::find_if(m_holeHanded.begin(), m_holeHanded.end(),
                                             [&](const auto& h) { return h.first == hole.id; });
            if (handed != m_holeHanded.end())
                videoMark(pid, handed->second.byte, handed->second.ns, handed->second.leadNs, of + kind);
            else if (m_holeHanded.empty() || hole.id > m_holeHanded.back().first)
                m_holeMarks[hole.id] = of + kind;
        };
        // (and the step of the times around it, for the reader to tell the rate they step at:
        // MPEGStreamReader::judgeMarkScale)
        if (found.step > 0)
            m_soundJumps[pid].push_back(TimeJump{0, found.step, MPEGStreamReader::LOSS_MARK_STEP, PES_MARK});
        for (const HoleBlock& before : found.before) markOf(before, MPEGStreamReader::LOSS_MARK_BEFORE);
        for (size_t i = 0; i < found.after.size(); ++i)
            markOf(found.after[i], i == 0 ? MPEGStreamReader::LOSS_MARK_AFTER : MPEGStreamReader::LOSS_MARK_TIME);
    }
}

// The video codecs whose reader takes the marks of markVideoBlock
// ** AND VVC, AV1 AND VC-1. ** Their readers counted their pictures, and after lost picture blocks every picture came
// early by them, to the end, the sound with it, while text subtitles kept their time. They take the marks now, as in a
// transport stream.
bool MatroskaDemuxer::takesLossMarks(const MatroskaTrack* track)
{
    return track->codec_id != nullptr &&
           (strcmp(track->codec_id, "V_MPEG4/ISO/AVC") == 0 || strcmp(track->codec_id, "V_MPEGH/ISO/HEVC") == 0 ||
            strcmp(track->codec_id, "V_MPEG2") == 0 || strcmp(track->codec_id, "V_MPEG1") == 0 ||
            strcmp(track->codec_id, kCodecV_MPEGI_ISO_VVC) == 0 ||
            strcmp(track->codec_id, kCodecV_AV1) == 0 ||
            strcmp(track->codec_id, kCodecV_MS_VFW_FOURCC) == 0 ||
            strcmp(track->codec_id, kCodecV_VC1) == 0);
}

// The first video's block at ns, for soundPause: a jump of the picture's own time, forwards or back, is a
// discontinuity, not a gap
void MatroskaDemuxer::noteGapVideo(const int track, const int64_t ns)
{
    m_gapVideoTrack = track;
    ++m_videoBlocks;
    if (m_gapVideoPrev != INT64_MIN &&
        (ns - m_gapVideoPrev > INT64_C(2000000000) || ns < m_gapVideoPrev - INT64_C(2000000000)))
        m_videoJumps++;
    m_gapVideoPrev = ns;
}

// The pause of the sound of a track that ends with its block at ns, on the clock of the file: 0 for none. A pause is
// longer than GAP_MIN, with the first video going on without a jump of its own time and near the time the sound comes
// back at. lenNs: the length of the block's frames (soundLenNs), 0 where not known.
//
// ** A PAUSE BEGINS WHERE THE BLOCK BEFORE IT ENDS. ** It began the shortest step of the track's blocks after the
// block before it, and a block may hold several frames: after a block of 8 AC-3 frames, where a block of one had come
// before, the gap began 7 frames early, and the sound after the pause came 224 ms late; the message named a start as
// much too early. Where the length of the block before is known (its frames by DefaultDuration, or the samples its
// frames hold, soundLenNs), the pause begins at its end; else, as before, a step after it.
int64_t MatroskaDemuxer::soundPause(const int track, const int64_t ns, const int64_t lenNs)
{
    constexpr int64_t GAP_MIN = INT64_C(10000000000);
    SoundGap& sound = m_soundGap[track];
    int64_t pause = 0;
    if (sound.origin == -1)
    {
        sound.origin = sound.prev = ns;
        sound.prevLen = lenNs;
        sound.videoJumps = m_videoJumps;
        return 0;
    }
    if (ns > sound.prev)
    {
        // and the sound comes back where the picture is: a jump of the sound's own times is not a gap
        if (sound.step > 0 && ns - sound.prev > GAP_MIN && m_gapVideoTrack != -1 && sound.videoJumps == m_videoJumps &&
            std::llabs(ns - m_gapVideoPrev) < INT64_C(5000000000))
            pause = (std::max)(ns - (sound.prev + (sound.prevLen > 0 ? sound.prevLen : sound.step)), int64_t{0});
        else if (sound.step <= 0 || ns - sound.prev < sound.step)
            sound.step = ns - sound.prev;
        sound.lastStep = pause > 0 ? 0 : ns - sound.prev;
        sound.prev = ns;
        sound.prevLen = lenNs;
    }
    sound.videoJumps = m_videoJumps;
    return pause;
}

std::vector<AbstractDemuxer::TimeJump> MatroskaDemuxer::takeTimeJumps(const int pid)
{
    const auto it = m_soundJumps.find(pid);
    if (it == m_soundJumps.end())
        return {};
    std::vector<TimeJump> jumps;
    jumps.swap(it->second);
    return jumps;
}

// The first video's data from the first block delivered that a hole can still mark (PictureHoles::firstOpen), held
// back from its reader until that is decided, as in a transport stream (TSDemuxer::heldTail)
int64_t MatroskaDemuxer::heldTail(const int pid) const
{
    if (m_gapVideoTrack < 0 || pid != m_gapVideoTrack + 1 || m_holeHanded.empty())
        return 0;
    uint64_t from = UINT64_MAX;
    for (const HoleBlock* open : {m_holes.firstOpen(), m_longHoles.firstOpen()})
        if (open != nullptr)
            from = (std::min)(from, open->id);
    for (const auto& found : m_holesWaiting)
        if (!found.after.empty())
            from = (std::min)(from, found.after.front().id);
    const auto handed = m_handedBytes.find(pid);
    if (from == UINT64_MAX || handed == m_handedBytes.end())
        return 0;
    for (const auto& [id, block] : m_holeHanded)
        if (id >= from)
            return (std::max)(handed->second - block.byte, int64_t{0});
    return 0;
}

std::vector<int64_t> MatroskaDemuxer::takeTouchingCues(const int pid)
{
    std::vector<int64_t> cues;
    if (const auto it = m_touchingCues.find(pid); it != m_touchingCues.end())
        cues.swap(it->second);
    return cues;
}

std::vector<std::pair<int64_t, int64_t>> MatroskaDemuxer::takeNextCueStarts(const int pid)
{
    std::vector<std::pair<int64_t, int64_t>> cues;
    if (const auto it = m_nextCueStarts.find(pid); it != m_nextCueStarts.end())
        cues.swap(it->second);
    return cues;
}

std::vector<std::pair<int64_t, int64_t>> MatroskaDemuxer::takeTimeGaps(const int pid)
{
    const auto it = m_timeGaps.find(pid);
    if (it == m_timeGaps.end())
        return {};
    std::vector<std::pair<int64_t, int64_t>> gaps;
    gaps.swap(it->second);
    return gaps;
}

// A track is a block of characters that a Track was never constructed in, so ~Track never runs
// and everything the type owns is left behind. The mp4 demuxer had the same shape and its half
// was fixed for 2.18.11; this one was not. Measured on one small Matroska file, the codec
// private data, the codec id and the parsed private data object all survived the demuxer.
//
// Calling ~Track() would be undefined here, because nothing was ever constructed in these
// bytes. So what the type owns is released by hand, in the same order the destructor would
// have used, and the vector is emptied by swapping a fresh one over it.
void MatroskaDemuxer::freeTrack(MatroskaTrack* track)
{
    if (track == nullptr)
        return;
    delete[] track->name;
    delete[] track->codec_id;
    delete[] track->codec_name;
    delete[] track->codec_priv;
    delete track->parsed_priv_data;
    std::vector<uint8_t>().swap(track->encodingAlgoPriv);
    delete[] reinterpret_cast<char*>(track);
}

void MatroskaDemuxer::readClose()
{
    delete[] m_writingApp;
    delete[] m_muxingApp;
    m_writingApp = nullptr;  // openFile frees them again
    m_muxingApp = nullptr;
    // The packet handed out last is freed at the next read; a reader that stops before it, as a probe does, left it
    if (m_lastHanded)
    {
        delete[] m_lastHanded->payload;
        delete m_lastHanded;
        m_lastHanded = nullptr;
    }
    while (!packets.empty())
    {
        const MediaPacket* pkt = packets.front();
        delete[] pkt->payload;
        delete pkt;
        packets.pop();
    }
    for (int i = 0; i < num_tracks; i++) freeTrack(tracks[i]);
}

// --------------------------- blocks, clusters, track entries and joins ---------------------------

// The DiscardPadding of the block group being read, for the last frame of its block; it does not go on to the next
// block
int64_t MatroskaDemuxer::takeBlockDiscard()
{
    const int64_t ns = m_blockDiscardNs;
    m_blockDiscardNs = 0;
    return ns;
}

void MatroskaDemuxer::noteUnreadTrackNumber(const int64_t clusterTicks)
{
    noteSkip("a block whose track number cannot be read", -1, -1, clusterTicks);
}

// A block of a track the file does not have, or one too short for its header, is said as a damaged block; a block
// without any frame (its header only) is left out without a word. size: the bytes after the track number.
void MatroskaDemuxer::noteStrayBlock(const int track, const int64_t trackNumber, const int size, const uint8_t* data,
                                     const int64_t clusterTicks)
{
    if (const bool stray = track < 0 || track >= num_tracks; stray || size < 3)
        noteSkip(stray ? "a block of track " + std::to_string(trackNumber) + ", which the file does not have,"
                       : std::string("a block too short for its header"),
                 stray ? -1 : trackNumber,
                 size >= 2 && clusterTicks != -1 ? clusterTicks + static_cast<int16_t>(AV_RB16(data)) : -1,
                 clusterTicks);
}

void MatroskaDemuxer::noteBadLaceSizes(const int track, const int16_t blockTime, const int64_t clusterTicks)
{
    noteSkip("a block whose frame sizes do not fit it", tracks[track]->num,
             clusterTicks != -1 ? clusterTicks + blockTime : -1, clusterTicks);
}

// A block whose first frame is not of its track's codec (blockFitsTrack), and of a laced block whose second frame is
// not either, is left out and said as a damaged block (noteSkip), with the track its bytes name; true when it is left
// out. data, laceSize, laces and size: the frames of the block after its lace header.
bool MatroskaDemuxer::blockOfOtherCodec(const int track, const uint8_t* data, const int* laceSize, const int laces,
                                        const int size, const int16_t blockTime, const int64_t clusterTicks)
{
    const int64_t blockTicks =
        clusterTicks != -1 && (blockTime >= 0 || clusterTicks >= -blockTime) ? clusterTicks + blockTime : -1;
    if (laces > 0 && !blockFitsTrack(tracks[track], data, (std::min)(laceSize[0], size), blockTicks) &&
        (laces == 1 || laceSize[0] < 0 || laceSize[0] >= size ||
         !blockFitsTrack(tracks[track], data + laceSize[0], (std::min)(laceSize[1], size - laceSize[0]), blockTicks,
                         true)))
    {
        noteSkip("a block of track " + std::to_string(tracks[track]->num) + " that is not of that track's codec",
                 lostBlockTrack(tracks[track], data, (std::min)(laceSize[0], size)), blockTicks, clusterTicks);
        return true;
    }
    return false;
}

// A block time in the file's ticks, times the track's TrackTimestampScale where it has one other than 1
int64_t MatroskaDemuxer::trackScaledTime(const MatroskaTrack* track, const int64_t timecode)
{
    if (timecode != TIME_UNSET && track->timestampScale > 0 && track->timestampScale != 1.0)
        return llround(static_cast<double>(timecode) * track->timestampScale);
    return timecode;
}

// What a play timeline, a plain join and the pauses and holes of one file do with a block at timecode (in the file's
// ticks, TIME_UNSET for none): the first times of the part, the gap and pause checks of the block, and what
// keepLace needs for each of its frames. data, laceSize, laces and size: the frames of the block.
MatroskaDemuxer::BlockTiming MatroskaDemuxer::planBlock(const int track, const int64_t timecode, const uint8_t* data,
                                                        const int* laceSize, const int laces, const int size,
                                                        const int64_t duration, const int isKeyframe,
                                                        const int64_t discardNs)
{
    // A play timeline keeps each part's stretch only (keepBlock), a laced block frame by frame: an audio block holds
    // several frames, and a part may end inside it. Each frame is at its own time, a DefaultDuration after the one
    // before. What is kept moves to where the part plays, which matters for the tracks whose times come from the
    // container, the subtitles.
    const bool timeline = m_joinPart < m_joinRanges.size() && m_joinRanges[m_joinPart].startNs >= 0;
    const int64_t blockNs = timecode == TIME_UNSET ? TIME_UNSET : timecode * static_cast<int64_t>(m_timestampScale);
    const bool isVideo = tracks[track]->type == IOContextTrackType::VIDEO;
    if (blockNs != TIME_UNSET && (m_partFirstBlockNs == INT64_MIN || blockNs < m_partFirstBlockNs))
        m_partFirstBlockNs = blockNs;
    if (blockNs != TIME_UNSET && isVideo && (m_partFirstVideoNs == INT64_MIN || blockNs < m_partFirstVideoNs))
        m_partFirstVideoNs = blockNs;
    const bool keepVideo = !timeline || !isVideo || keepBlock(tracks[track], blockNs, isKeyframe != 0);
    if (isVideo && keepVideo && blockNs != TIME_UNSET)
        noteSourceTime(track + 1, blockNs, static_cast<int64_t>(m_timestampScale), m_joinPart);
    const int64_t timelineShiftNs =
        timeline ? m_joinRanges[m_joinPart].offsetNs - m_joinRanges[m_joinPart].startNs : m_joinShiftNs;
    if (!timeline && timecode != TIME_UNSET && m_firstTimecode.find(tracks[track]->num) == m_firstTimecode.end())
        m_firstTimecode[tracks[track]->num] = timecode;
    // A plain join: each frame of the sound on the timeline of the join, to start the sound of each later part against
    // its own picture (keepJoinSound). The codecs whose blocks are timed as they sound, AAC and Opus, which have a
    // codec delay: their first block is timed before the start (CodecDelay), and their last one is cut short
    // (DiscardPadding), and Vorbis and FLAC, whose frames differ in length.
    const bool delayCodec = isJoinDelayCodec(tracks[track]);
    const bool varCodec = isJoinVarCodec(tracks[track]);
    const bool joinSound = !timeline && m_joinFiles.size() > 1 && m_joinShiftKnown && blockNs != TIME_UNSET &&
                           tracks[track]->type == IOContextTrackType::AUDIO &&
                           (isJoinTimedCodec(tracks[track]) || delayCodec || varCodec);
    // the length of the block for the pause and hole tests below, once a block (soundLenNs)
    const int64_t soundNs =
        tracks[track]->type == IOContextTrackType::AUDIO && (isJoinTimedCodec(tracks[track]) || delayCodec || varCodec)
            ? soundLenNs(tracks[track], data, laceSize, laces, size)
            : 0;
    if (blockNs != TIME_UNSET)
        m_lastBlockNs = blockNs;
    if (!timeline && blockNs != TIME_UNSET)
    {
        if (tracks[track]->type == IOContextTrackType::AUDIO)
        {
            // (after a loss the sound goes on at its own time but where the picture's jumped, noteSoundGap)
            const auto gap = m_soundGap.find(track + 1);
            const bool begins = !m_soundTimes.seen(track + 1);
            m_soundTimes.note(track + 1, blockNs, static_cast<int64_t>(m_skips), 0,
                              gap != m_soundGap.end() && gap->second.videoJumps != m_videoJumps);
            // (a track that begins after a step back of the picture's clock can still begin before its own)
            if (begins && m_clockSteps.inFile > 0)
                m_soundTimes.stepBack(m_clockSteps.from * 100000 / 9, m_clockSteps.last * 100000 / 9,
                                      m_clockSteps.inFile, [&](const int own) { return own == track + 1; });
            handOnHoles(false);
            sayLeftHoles(false);
        }
        if (isVideo && (m_gapVideoTrack == -1 || m_gapVideoTrack == track))
        {
            noteGapVideo(track, blockNs);
            // (in a plain join each file on its own clock: the holes are looked for anew in each, nextJoinPart)
            if ((m_joinFiles.size() <= 1 || m_joinRanges.empty()) && takesLossMarks(tracks[track]))
                noteVideoBlock(blockNs);
        }
        // A pause of the sound of one file (noteSoundGap), for AC-3, E-AC-3, DTS, TrueHD, PCM, MPEG audio, AAC, Opus,
        // Vorbis and FLAC. In one file Opus, Vorbis and FLAC, whose frames differ in length, have the gap where the
        // bytes of the block after the pause begin.
        else if (tracks[track]->type == IOContextTrackType::AUDIO &&
                 (isJoinTimedCodec(tracks[track]) || delayCodec || varCodec) && m_joinFiles.size() <= 1)
        {
            // A block of PCM that begins later than the samples in front of it end lies behind a hole. Its time is
            // closed or given as a gap; the byte where it begins is told as well (HOLE_MARK), so that coded sound
            // packed in the samples is not read across the hole.
            if (strncmp(tracks[track]->codec_id, "A_PCM/", 6) == 0)
                if (const SoundGap& before = m_soundGap[track + 1];
                    before.origin != -1 && before.prevLen > 0 && blockNs > before.prev &&
                    blockNs - (before.prev + before.prevLen) > INT64_C(1000000))
                    // (with the time of the block behind the hole: the end of a gap of the pause)
                    m_placedGaps[track + 1].push_back(
                        PlacedGap{m_queuedPackets, 0, blockNs - before.origin, HOLE_MARK});
            noteSoundGap(track + 1, blockNs, soundNs,
                         tracks[track]->default_duration > 0 ? static_cast<int64_t>(tracks[track]->default_duration)
                         : soundNs > 0                       ? soundNs / laces
                                                             : 0,
                         delayCodec ? strcmp(tracks[track]->codec_id, "A_OPUS") == 0 : varCodec);
        }
        // A pause inside a part of a join, on the part's own clock: put where the sound before it ends on the timeline
        // of the join (keepJoinSound)
        else if (tracks[track]->type == IOContextTrackType::AUDIO &&
                 (isJoinTimedCodec(tracks[track]) || delayCodec || varCodec))
        {
            if (const int64_t pause = soundPause(track + 1, blockNs, soundNs); pause > 0 && joinSound)
                m_joinSound[track + 1].pause = true;
            else if (pause > 0)
                THROW(ERR_SOURCE,
                      "Track " << track + 1 << " in file " << m_joinPart + 1 << " of the join has no data for "
                               << (pause + 500000) / 1000000
                               << " ms while the picture goes on, and where its sound after that comes cannot be "
                                  "told: a file of the join before it has no picture to put its sound against. "
                                  "Mux the files of the join one by one.")
        }
    }
    const int64_t laceLenNs = tracks[track]->default_duration > 0
                                  ? static_cast<int64_t>(tracks[track]->default_duration)
                              : duration != TIME_UNSET && duration > 0 && laces > 0 && (!delayCodec || laces > 1)
                                  ? duration * static_cast<int64_t>(m_timestampScale) / laces
                                  : 0;
    // A codec delay: the samples of a block begin CodecDelay before its time. The BlockDuration of the last block is
    // left aside, as it may or may not have the DiscardPadding taken off. AAC is placed by its frames, as the decoder
    // plays them, the encoder's start-up in the first and the padding in the last included; the first samples of Opus
    // are not sound (the pre-skip of its OpusHead), which its reader leaves out itself.
    int64_t leadNs = 0;
    const bool opus = delayCodec && strcmp(tracks[track]->codec_id, "A_OPUS") == 0;
    if (opus && tracks[track]->codec_priv_size >= 12 && tracks[track]->codec_priv)
        leadNs = (tracks[track]->codec_priv[10] | tracks[track]->codec_priv[11] << 8) * INT64_C(1000000000) / 48000;
    const int64_t joinNs = blockNs + m_joinShiftNs - (delayCodec || varCodec ? tracks[track]->codecDelayNs : 0);
    // Vorbis and FLAC: each frame as long as its reader counts it, a FLAC frame by its header, a Vorbis packet by the
    // modes of its setup header (else by the BlockDuration of its block and the DiscardPadding of the last one, or as
    // long as the packet before it); the frames of a laced block follow on by their lengths.
    const bool flac = varCodec && strcmp(tracks[track]->codec_id, kCodecA_FLAC) == 0;
    const int flacRate = flac && joinSound ? flacSampleRate(tracks[track]) : 0;

    BlockTiming bt;
    bt.timeline = timeline;
    bt.blockNs = blockNs;
    bt.isVideo = isVideo;
    bt.keepVideo = keepVideo;
    bt.timelineShiftNs = timelineShiftNs;
    bt.delayCodec = delayCodec;
    bt.varCodec = varCodec;
    bt.joinSound = joinSound;
    bt.soundNs = soundNs;
    bt.laceLenNs = laceLenNs;
    bt.leadNs = leadNs;
    bt.opus = opus;
    bt.joinNs = joinNs;
    bt.flac = flac;
    bt.flacRate = flacRate;
    bt.laceOffNs = 0;
    bt.discardNs = discardNs;
    return bt;
}

// Frame n of the laces of a block planned by planBlock, its laceSize bytes at data: false where a play timeline or a
// plain join leaves it out. timecode: the frame's time in the file's ticks (TIME_UNSET for none).
bool MatroskaDemuxer::keepLace(BlockTiming& bt, const int track, const int n, const int laces, const uint8_t* data,
                               const int laceSize, const int64_t timecode, const int64_t duration)
{
    const bool timeline = bt.timeline;
    const int64_t blockNs = bt.blockNs;
    const bool isVideo = bt.isVideo;
    const bool keepVideo = bt.keepVideo;
    const int64_t timelineShiftNs = bt.timelineShiftNs;
    const bool delayCodec = bt.delayCodec;
    const bool varCodec = bt.varCodec;
    const bool joinSound = bt.joinSound;
    const int64_t soundNs = bt.soundNs;
    const int64_t laceLenNs = bt.laceLenNs;
    const int64_t leadNs = bt.leadNs;
    const bool opus = bt.opus;
    const int64_t joinNs = bt.joinNs;
    const bool flac = bt.flac;
    const int flacRate = bt.flacRate;
    const int64_t discardNs = bt.discardNs;
    int64_t& laceOffNs = bt.laceOffNs;

    int64_t frameNs = joinNs + n * laceLenNs;
    int64_t frameLenNs = laceLenNs;
    bool exactLen = false;  // the frame's length as its reader counts it
    int vorbisBlock = 0;
    if (joinSound && varCodec)
    {
        frameNs = joinNs + laceOffNs;
        int64_t ownLenNs = 0;  // how long the frame is in its own file
        if (flac)
        {
            const int samples = flacRate > 0 && tracks[track]->encodingAlgo < 0 ? flacFrameSamples(data, laceSize) : 0;
            exactLen = samples > 0;
            if (exactLen)
                ownLenNs = frameLenNs = samples * INT64_C(1000000000) / flacRate;
        }
        else if ((vorbisBlock = joinVorbisBlock(track, data, laceSize)) > 0)
        {
            // A packet gives a quarter of the block before it and a quarter of its own. It is as long as the reader
            // counts it, on from the packet handed on before it (over a joint as well, where the files have the same
            // headers), and placed where it ends in its own file, so that the sound after it stays where its file has
            // it.
            JoinSound& sound = m_joinSound[track + 1];
            const int64_t rate = m_joinVorbis[track]->sampleRate();
            const int own = (sound.vorbisFilePrev ? sound.vorbisFilePrev : vorbisBlock) / 4 + vorbisBlock / 4;
            const int handed = (sound.vorbisHandedPrev ? sound.vorbisHandedPrev : vorbisBlock) / 4 + vorbisBlock / 4;
            sound.vorbisFilePrev = vorbisBlock;
            exactLen = true;
            ownLenNs = own * INT64_C(1000000000) / rate;
            frameLenNs = handed * INT64_C(1000000000) / rate;
            frameNs += ownLenNs - frameLenNs;
        }
        else
            frameLenNs = laces == 1 && duration != TIME_UNSET && duration > 0
                             ? duration * static_cast<int64_t>(m_timestampScale) + discardNs
                             : 0;
        laceOffNs += ownLenNs > 0 ? ownLenNs : frameLenNs > 0 ? frameLenNs : laceLenNs;
    }
    // A PCM block names no length: in a join it is as long as its samples (pcmSoundNs)
    else if (const int64_t pcmNs = joinSound ? pcmSoundNs(tracks[track], laceSize) : 0; pcmNs > 0)
        frameLenNs = pcmNs;
    if (timeline)
    {
        const int64_t laceNs = blockNs == TIME_UNSET
                                   ? TIME_UNSET
                                   : blockNs + n * static_cast<int64_t>(tracks[track]->default_duration);
        if (isVideo ? !keepVideo : !keepBlock(tracks[track], laceNs, false))
            return false;
        if (timecode != TIME_UNSET && m_firstTimecode.find(tracks[track]->num) == m_firstTimecode.end())
            m_firstTimecode[tracks[track]->num] = timecode;
        if (laceNs != TIME_UNSET && tracks[track]->type == IOContextTrackType::AUDIO &&
            (delayCodec || varCodec))  // the track's first frame on the timeline (noteTimelinePause)
            m_timelineSoundStart.emplace(track + 1, laceNs + timelineShiftNs);
        // A pause of more than 10 seconds in a file read as its ordered edition stops the job: the sound of its parts
        // follows on from the sound handed on before it, not from its own picture, so where the sound after the pause
        // comes cannot be told there.
        if (n == 0 && laceNs != TIME_UNSET && isVideo && (m_gapVideoTrack == -1 || m_gapVideoTrack == track))
            noteGapVideo(track, laceNs);
        else if (n == 0 && laceNs != TIME_UNSET && tracks[track]->type == IOContextTrackType::AUDIO &&
                 isJoinTimedCodec(tracks[track]))
        {
            if (const int64_t pause = soundPause(track + 1, laceNs, soundNs); pause > 0)
                THROW(ERR_SOURCE, "Track "
                                      << track + 1 << " has no data for " << (pause + 500000) / 1000000
                                      << " ms while the picture goes on, in a file read as its ordered edition, and "
                                         "where its sound after that comes cannot be told there: tsMuxeR puts such "
                                         "a pause at its own time in a file read as it is stored or in a join of "
                                         "files only. Mux the file to Matroska with --keep-editions, which reads it "
                                         "as it is stored and keeps its edition.")
        }
        else if (n == 0 && laceNs != TIME_UNSET && tracks[track]->type == IOContextTrackType::AUDIO &&
                 (delayCodec || varCodec))
            noteTimelinePause(track + 1, laceNs, laceNs + timelineShiftNs, soundNs,
                              delayCodec ? strcmp(tracks[track]->codec_id, "A_OPUS") == 0 : varCodec);
    }
    else if (joinSound &&
             !keepJoinSound(track + 1, frameNs, frameLenNs, leadNs, opus && n == laces - 1 ? discardNs : 0, opus,
                            (delayCodec && tracks[track]->default_duration > 0) || exactLen, varCodec))
        return false;
    if (vorbisBlock > 0)
        m_joinSound[track + 1].vorbisHandedPrev = vorbisBlock;
    return true;
}

// A time in the file's ticks (TimestampScale ns each) on the packets' clock, INTERNAL_PTS_FREQ
int64_t MatroskaDemuxer::toInternalTime(const int64_t t) const
{
    return t * static_cast<int64_t>(m_timestampScale) * (INTERNAL_PTS_FREQ / 1000000) / 1000;
}

// The time of a packet of a block at timecode (in the file's ticks), moved by shiftNs; TIME_UNSET stays as it is.
// The latest packet time is kept for getDemuxedTime.
int64_t MatroskaDemuxer::blockPacketPts(const int64_t timecode, const int64_t shiftNs)
{
    const int64_t pts = timecode == TIME_UNSET
                            ? TIME_UNSET
                            : toInternalTime(timecode) + shiftNs * (INTERNAL_PTS_FREQ / 1000000) / 1000;
    if (pts != TIME_UNSET)
        m_demuxedTime = (std::max)(m_demuxedTime, pts);
    return pts;
}

// The BlockDuration of a block on the packets' clock, in the track's TrackTimestampScale; TIME_UNSET stays as it is
int64_t MatroskaDemuxer::blockPacketDuration(const MatroskaTrack* track, const int64_t duration) const
{
    const double trackScale = track->timestampScale > 0 ? track->timestampScale : 1.0;
    return duration == TIME_UNSET
               ? TIME_UNSET
               : toInternalTime(trackScale == 1.0 ? duration : llround(static_cast<double>(duration) * trackScale));
}

// The bytes the writer stripped from the front of every frame (header stripping), offset of them, are put back in
// front of the frame of sliceSize bytes at curPtr, in a buffer of its own; curPtr and curSize then name that buffer.
// False (and said) where the frame does not fit the curSize bytes.
bool MatroskaDemuxer::prependStrippedBytes(const MatroskaTrack* track, const int offset, const int sliceSize,
                                           uint8_t*& curPtr, int& curSize)
{
    if (sliceSize < 0 || sliceSize > curSize)
    {
        LTRACE(LT_ERROR, 0, "invalid slice size");
        return false;
    }
    m_tmpBuffer.append(track->encodingAlgoPriv.data(), offset);
    m_tmpBuffer.append(curPtr, sliceSize);
    curPtr = m_tmpBuffer.data();
    curSize = static_cast<int>(m_tmpBuffer.size());
    return true;
}

// What the compressed blocks of one cluster grow by when unpacked is held to 4 x MAX_TMP_BUFFER_SIZE (1 GiB), what one
// element may hold (readBinaryElement); past it the frame just unpacked from packedSize bytes is left empty, as one that
// does not unpack, said once.
void MatroskaDemuxer::limitClusterUnpack(const int packedSize)
{
    m_clusterUnpacked += (std::max)(int64_t{0}, static_cast<int64_t>(m_tmpBuffer.size()) - packedSize);
    if (m_clusterUnpacked > 4 * MAX_TMP_BUFFER_SIZE)
    {
        if (!m_unpackSaid)
            LTRACE(LT_WARN, 2,
                   "Warning: the compressed blocks of a Matroska cluster at pos "
                       << m_clusterPos << " unpack to more than 1 GiB beyond their size; the blocks "
                       << "past that are left empty.");
        m_unpackSaid = true;
        m_tmpBuffer.clear();
    }
}

// Whether a frame of sliceSize bytes after offset bytes put in front fits the curSize bytes it is read from (said
// where not)
bool MatroskaDemuxer::sliceFits(const int curSize, const int sliceSize, const int offset)
{
    if (curSize < 0 || sliceSize + offset < 0 || curSize < sliceSize + offset)
    {
        LTRACE(LT_ERROR, 0, "invalid slice size");
        return false;
    }
    return true;
}

// For frame n of a block, as its packet at pts is made: the BlockAdditions of its group for a track whose additions are
// kept, by the packet time; and for a text subtitle, whether the next block of its track follows at once
// (SRTStreamReader::addTouchingCue) or when it starts (SRTStreamReader::addNextCueStart). The next block is looked for
// in the clusters ahead, in a file of its own (not a join, not a play timeline).
void MatroskaDemuxer::noteBlockSideData(const int track, const int n, const int laces, const int64_t pts,
                                        const int64_t timecode, const int64_t duration, const bool timeline)
{
    if (n == 0 && !m_pendingAdditions.empty() && m_keepAdditionPids.count(track + 1))
        m_blockAddLog[track + 1][pts] = m_pendingAdditions;
    if (laces == 1 && duration != TIME_UNSET && duration > 0 && timecode != TIME_UNSET &&
        pts != TIME_UNSET && !timeline && m_joinFiles.size() <= 1 && m_clusterPos >= 0 &&
        dynamic_cast<ParsedSRTTrackData*>(tracks[track]->parsed_priv_data))
    {
        const int64_t next = nextBlockAt(tracks[track]->num, timecode);
        const auto toMs = [](const int64_t internal)
        { return (internal * 1000 + INTERNAL_PTS_FREQ / 2) / INTERNAL_PTS_FREQ; };
        if (next == timecode + duration)
            m_touchingCues[track + 1].push_back(toMs(pts));
        else if (next > timecode + duration)
            m_nextCueStarts[track + 1].emplace_back(toMs(pts), toMs(toInternalTime(next)));
    }
}

// For frame n of a block, before its track's converter takes it: the BlockAdditions of its group with the first frame;
// the padding of its last frame with the packet of an Opus track (in a join the reader works the joints out from the
// padding of each file, known before the mux)
void MatroskaDemuxer::passBlockExtras(const int track, const int n, const int laces, const int64_t discardNs)
{
    if (n == 0 && !m_pendingAdditions.empty())
        tracks[track]->parsed_priv_data->setBlockAdditions(m_pendingAdditions.data(),
                                                           static_cast<int>(m_pendingAdditions.size()));
    if (n == laces - 1 && discardNs > 0 && m_joinFiles.size() <= 1)
        if (auto* opusData = dynamic_cast<ParsedOpusTrackData*>(tracks[track]->parsed_priv_data))
            opusData->setEndPadding(discardNs);
}

// The time of the next frame of a block, a BlockDuration later; without a duration (0 or TIME_UNSET) it has none
int64_t MatroskaDemuxer::nextFrameTime(int64_t timecode, const int64_t duration)
{
    if (timecode != TIME_UNSET)
        timecode = duration && duration != TIME_UNSET ? timecode + duration : TIME_UNSET;
    return timecode;
}

// The BlockAdditions of the BlockGroup being read (bodySize bytes at body, which this frees), kept for a track copied
// as it is; every other reader has no use for them and gets none
void MatroskaDemuxer::keepPendingAdditions(uint8_t* body, const int bodySize)
{
    if (body && bodySize > 0)
        m_pendingAdditions.assign(body, body + bodySize);
    delete[] body;
}

// What the first element of an unknown kind in a BlockGroup says, were it the Block (ebml_skip_unknown)
void MatroskaDemuxer::noteUnknownInGroup(const int64_t number, const int64_t ticks, int64_t& lostTrack,
                                         int64_t& lostTicks)
{
    if (lostTrack < 0)
    {
        lostTrack = number;
        lostTicks = ticks;
    }
}

void MatroskaDemuxer::noteGroupWithoutBlock(const int64_t lostTrack, const int64_t lostTicks,
                                            const int64_t clusterTicks)
{
    noteSkip("a BlockGroup without its Block", lostTrack, lostTicks, clusterTicks);
}

// A block that the end of the file cuts off, got bytes of it read at *binary (freed here): the stream ends with the
// frames before it, and the job then says that the rest is missing (main.cpp). The track and the time are those of the
// block's own header, where enough of it is there. Where the cut falls in the output is kept for --cut-end, which
// counts on the output's clock from its first picture: the time of the block is put on the clock of the part being
// read (a file's own times need not start at 0; a part of a join or of a play timeline is put at a place of its own).
// Returns the end of the data.
int MatroskaDemuxer::noteCutOffBlock(uint8_t** binary, const int got, const int64_t clusterTime)
{
    unsigned track = 0;
    double from = 0;
    int n = 1;
    while (n <= 8 && got > 0 && !((*binary)[0] & (0x80 >> (n - 1)))) ++n;
    if (got >= n + 2 && n <= 8)
    {
        uint64_t number = (*binary)[0] & ((0x80 >> (n - 1)) - 1);
        for (int k = 1; k < n; ++k) number = number << 8 | (*binary)[k];
        for (int i = 0; i < num_tracks; ++i)
            if (tracks[i]->num == number)
                track = static_cast<unsigned>(i + 1);
        const auto relative = static_cast<int16_t>(static_cast<uint16_t>((*binary)[n] << 8 | (*binary)[n + 1]));
        from = static_cast<double>(clusterTime + relative) * static_cast<double>(m_timestampScale) / 1e9;
    }
    delete[] *binary;
    *binary = nullptr;
    // the end of the data, as the reader of a single byte would have found it
    m_isEOF = true;
    m_lastReadRez = BufferedReader::DATA_EOF;
    if (m_aheadLook)  // the reader it looks ahead for comes here itself, and knows where the file lies in a join
        return -BufferedReader::DATA_EOF;
    const std::string& file = m_joinPart < m_joinFiles.size() ? m_joinFiles[m_joinPart] : m_sourceName;
    const auto ns = [](const double s) { return static_cast<int64_t>(llround(s * 1e9)); };
    const int64_t blockNs = ns(from);
    // the part's first picture, or its first block where it has no picture before the cut, or the cut itself
    const int64_t firstNs = m_partFirstVideoNs != INT64_MIN   ? m_partFirstVideoNs
                            : m_partFirstBlockNs != INT64_MIN ? m_partFirstBlockNs
                                                              : blockNs;
    auto& cut = cutOffFiles()[file];
    if (cut.track == 0 || from < cut.from)
    {
        cut.from = from;
        cut.track = track;
    }
    if (m_joinPart < m_joinRanges.size() && m_joinRanges[m_joinPart].startNs >= 0)  // a play timeline
        cut.joinAt.insert(
            static_cast<double>(blockNs + m_joinRanges[m_joinPart].offsetNs - m_joinRanges[m_joinPart].startNs) / 1e9);
    else if (m_joinFiles.size() > 1)
    {
        int64_t atNs = 0;
        if (m_joinPart == 0)
            atNs = blockNs - firstNs;
        else if (m_joinShiftKnown && m_joinBaseNs != INT64_MIN)  // put on the clock of the first part
            atNs = blockNs + m_joinShiftNs - m_joinBaseNs;
        else if (m_joinPart < m_joinStartsNs.size())  // subtitles beside a joined video: where its file starts
            atNs = m_joinStartsNs[m_joinPart] + blockNs - firstNs;
        else if (m_joinPartStartKnown)  // after the pictures of the parts before
            atNs = m_joinPartStartNs + blockNs - firstNs;
        else
            atNs = blockNs - firstNs;  // not known: as early as it can be
        cut.joinAt.insert(static_cast<double>((std::max)(atNs, int64_t{0})) / 1e9);
    }
    else
        cut.aloneAt.insert(static_cast<double>((std::max)(blockNs - firstNs, int64_t{0})) / 1e9);
    static std::set<std::string> warned;  // a job opens a file more than once
    if (!traceWarnings::quiet() && warned.insert(file).second)
        LTRACE(LT_WARN, 2,
               "Warning: " << file << " is cut off: a block of track " << track << " at " << doubleToStr(from, 3)
                           << " s runs past the end of the file. What the file holds is read; the rest is "
                              "missing.");
    return -BufferedReader::DATA_EOF;
}

// A Cluster with a size that runs past where the next Cluster or top level element begins. Said once per file: the
// file is opened for the track list and again for the mux. A quiet look at the file (the check of each file of a join)
// says nothing and does not use the once up.
void MatroskaDemuxer::noteClusterPastData()
{
    static std::set<std::string> reportedPast;
    const std::string& file = m_joinPart < m_joinFiles.size() ? m_joinFiles[m_joinPart] : m_sourceName;
    if (!traceWarnings::quiet() && reportedPast.insert(file).second)
        LTRACE(LT_WARN, 2,
               "Warning: a Cluster of " << file
                                        << " gives a size that runs past its data. It is read up to where "
                                           "the next element begins.");
}

void MatroskaDemuxer::noteUnknownInCluster(const int64_t number, const int64_t ticks, const int64_t clusterTicks)
{
    noteSkip("an element of an unknown kind", number, ticks, clusterTicks);
}

// At the end of the file: what the converters still hold, once; true when that queued a packet
bool MatroskaDemuxer::finishTracksOnce()
{
    if (m_tracksFinished)
        return false;
    m_tracksFinished = true;
    return queueFinalPackets();
}

// The header of the next file of a join begins: what the tracks of this one still hold comes first, and what the
// header holds is said of the next file (noteSkip)
void MatroskaDemuxer::beginNextJoinFile()
{
    queueFinalPackets();
    m_nextPartHeader = true;
}

// The header of the next file of a join has been read: its part begins (nextJoinPart), and in a plain join the packets
// queued so far mark where it starts
void MatroskaDemuxer::endNextJoinFile()
{
    m_nextPartHeader = false;
    nextJoinPart();
    if (m_joinRanges.empty() && m_joinPart < m_joinFiles.size())
        m_joinPacketMarks.push_back(m_queuedPackets);
    m_tracksFinished = false;
}

// What was found of the tracks of the file read before, as a header is read
void MatroskaDemuxer::clearTrackFacts()
{
    m_trackFits.clear();
    m_trackFitRun.clear();
    m_trackStart.clear();
    m_vorbisModes.clear();
    m_vorbisPrevBlock.clear();
}

// The data converter of a track, by its CodecID
void MatroskaDemuxer::makeTrackConverter(MatroskaTrack* track)
{
    if (!strcmp(track->codec_id, kCodecV_MPEG4_ISO_AVC) && (track->codec_priv != nullptr))
    {
        track->parsed_priv_data = new ParsedH264TrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecV_MPEGH_ISO_HEVC) && (track->codec_priv != nullptr))
    {
        track->parsed_priv_data = new ParsedH265TrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecV_MPEGI_ISO_VVC) && (track->codec_priv != nullptr))
    {
        track->parsed_priv_data = new ParsedH266TrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecV_AV1) && (track->codec_priv != nullptr))
    {
        track->parsed_priv_data = new ParsedAV1TrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecV_MS_VFW_FOURCC) && (track->codec_priv != nullptr))
    {
        track->parsed_priv_data = new ParsedVC1TrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecV_VC1) && (track->codec_priv != nullptr))
    {
        track->parsed_priv_data = new ParsedVC1TrackData(track->codec_priv, track->codec_priv_size, true);
    }
    else if (!strcmp(track->codec_id, kCodecA_AC3))
    {
        track->parsed_priv_data = new ParsedAC3TrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecA_AAC))
    {
        // the track's own fields, for a track without CodecPrivate; SamplingFrequency is the rate of the core
        const auto* audio = static_cast<const MkvAudioTrack*>(track);
        const bool isAudio = track->type == IOContextTrackType::AUDIO;
        const int rate = !isAudio                         ? 48000
                         : audio->internal_samplerate > 0 ? audio->internal_samplerate
                                                          : audio->samplerate;
        track->parsed_priv_data =
            new ParsedAACTrackData(track->codec_priv, track->codec_priv_size, rate, isAudio ? audio->channels : 2);
    }
    else if (!strcmp(track->codec_id, kCodecA_PCM_INT_BIG) ||
             !strcmp(track->codec_id, kCodecA_PCM_INT_LIT) ||
             !strcmp(track->codec_id, kCodecA_PCM_FLOAT_IEEE) ||
             !strcmp(track->codec_id, kCodecA_MS_ACM))
    {
        track->parsed_priv_data = new ParsedLPCMTrackData(track);
    }
    else if (!strcmp(track->codec_id, kCodecA_FLAC))
    {
        track->parsed_priv_data = new ParsedFLACTrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecA_OPUS))
    {
        track->parsed_priv_data = new ParsedOpusTrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecA_VORBIS))
    {
        track->parsed_priv_data = new ParsedMarkedTrackData("VORBISCP", track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecA_ALAC))
    {
        track->parsed_priv_data = new ParsedMarkedTrackData("ALACCPRV", track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecA_WAVPACK4) && track->type == IOContextTrackType::AUDIO)
    {
        // the 2 byte version, then what the frames do not all say: sample rate, channels, bits per sample
        const auto* audio = static_cast<const MkvAudioTrack*>(track);
        uint8_t priv[8] = {};
        if (track->codec_priv && track->codec_priv_size >= 2)
            memcpy(priv, track->codec_priv, 2);
        const auto rate = static_cast<uint32_t>(audio->samplerate);
        for (int b = 0; b < 4; ++b) priv[2 + b] = static_cast<uint8_t>(rate >> (8 * b));
        priv[6] = static_cast<uint8_t>(audio->channels);
        priv[7] = static_cast<uint8_t>(audio->bitdepth);
        track->parsed_priv_data = new ParsedMarkedTrackData("WVPKCPRV", priv, sizeof(priv));
    }
    else if (!strcmp(track->codec_id, kCodecV_VP8) || !strcmp(track->codec_id, kCodecV_VP9))
    {
        track->parsed_priv_data = new ParsedVpxTrackData();
    }
    else if (!strcmp(track->codec_id, kCodecS_TEXT_UTF8) || !strcmp(track->codec_id, kCodecS_TEXT_ASCII))
    {
        track->parsed_priv_data = new ParsedSRTTrackData(track->codec_priv, track->codec_priv_size);
    }
    else if (!strcmp(track->codec_id, kCodecS_TEXT_ASS) ||
             !strcmp(track->codec_id, kCodecS_TEXT_SSA))
    {
        track->parsed_priv_data =
            new ParsedSRTTrackData(track->codec_priv, track->codec_priv_size, ParsedSRTTrackData::Form::Ass);
    }
    else if (!strcmp(track->codec_id, kCodecS_TEXT_WEBVTT) || isWebmVttText(track->codec_id))
    {
        track->parsed_priv_data = new ParsedSRTTrackData(
            track->codec_priv, track->codec_priv_size,
            isWebmVttText(track->codec_id) ? ParsedSRTTrackData::Form::WebmVtt : ParsedSRTTrackData::Form::WebVtt);
    }
    else if (!strcmp(track->codec_id, kCodecS_HDMV_PGS))
    {
        track->parsed_priv_data = new ParsedPGTrackData();
    }
    else if (!strcmp(track->codec_id, kCodecS_VOBSUB) ||
             !strcmp(track->codec_id, kCodecS_DVBSUB))
    {
        // DVD and DVB subtitle pictures become PGS, timed to the frame rate of the file's first video track
        double videoFps = 0;
        for (int j = 0; j < num_tracks && videoFps == 0; j++)
            if (tracks[j]->type == IOContextTrackType::VIDEO && tracks[j]->default_duration > 0)
                videoFps = 1e9 / static_cast<double>(tracks[j]->default_duration);
        if (!strcmp(track->codec_id, kCodecS_VOBSUB))
            track->parsed_priv_data =
                new ParsedBitmapSubTrackData(new VobSubDecoder(track->codec_priv, track->codec_priv_size, videoFps));
        else
            track->parsed_priv_data =
                new ParsedBitmapSubTrackData(new DvbSubDecoder(track->codec_priv, track->codec_priv_size, videoFps));
    }
}

// After the converters of the tracks are made: the BlockAdditionMapping bodies and MaxBlockAdditionID by pid, the
// number getTrackList and the meta use (index + 1); a track to be copied stays copied in every later file of a join,
// whose header is read again, and so does a track drawn with libass
void MatroskaDemuxer::finishTrackSetup()
{
    m_addMappings.clear();
    for (int i = 0; i < num_tracks; i++)
        if (const auto it = m_addMappingsByTrack.find(tracks[i]); it != m_addMappingsByTrack.end())
            m_addMappings[i + 1] = it->second;
    m_addMappingsByTrack.clear();
    m_maxAddIds.clear();
    for (int i = 0; i < num_tracks; i++)
        if (const auto it = m_maxAddIdsByTrack.find(tracks[i]); it != m_maxAddIdsByTrack.end())
            m_maxAddIds[i + 1] = it->second;
    m_maxAddIdsByTrack.clear();
    applyTrackCopy();
    applyAssDrawing();
}

// A track's LanguageBCP47 (text, freed here); one too long for the track's field is left out, said once per file and
// tag (the file is opened for the track list and again for the mux)
void MatroskaDemuxer::takeLanguageBcp47(MatroskaTrack* track, char* text)
{
    const size_t len = strlen(text);
    static std::set<std::string> reportedTooLong;
    if (len > 0 && len < sizeof(track->languageBCP47))
        memcpy(track->languageBCP47, text, len + 1);
    else if (len > 0 && !traceWarnings::quiet() && reportedTooLong.insert(m_sourceName + '\n' + text).second)
        LTRACE(LT_WARN, 2, "Warning: a track's LanguageBCP47 of " << len << " characters is too long and is left out.");
    delete[] text;
}

// A BlockAdditionMapping of a track (bodySize bytes at body, which this frees), kept as it stands for a track copied as
// it is into a Matroska output
void MatroskaDemuxer::keepAdditionMapping(const MatroskaTrack* track, uint8_t* body, const int bodySize)
{
    if (body && bodySize > 0)
        m_addMappingsByTrack[track].emplace_back(body, body + bodySize);
    delete[] body;
}

// Where a track has LanguageBCP47, its Language is ignored: the three-letter code every output needs is taken from
// LanguageBCP47. Asked for the codes as the source has them (--lang-codes=source), a Language element that names the
// same language keeps its own spelling.
void MatroskaDemuxer::applyLanguageBcp47(MatroskaTrack* track)
{
    if (track->languageBCP47[0])
    {
        const std::string fromTag = iso639FromBcp47(track->languageBCP47);
        if (!fromTag.empty() && !(getLangCodeStyle() == LangCodeStyle::Source && track->hasLanguageElement &&
                                  toIso639_2T(track->language) == fromTag))
            memcpy(track->language, fromTag.c_str(), 4);
    }
}

// --------------------------- the EBML stream: IDs, sizes, levels, values ---------------------------

// An EBML variable-size number at data (size bytes): its width, or -1 when the bytes do not hold one (none there, a
// first byte 0, a width past the bytes). A number whose value bits are all set is given as UINT64_MAX.
int MatroskaDemuxer::readVarUint(const uint8_t* data, const int32_t size, uint64_t* num)
{
    if (size <= 0 || data[0] == 0)
        return -1;
    int width = 1;
    while (!(data[0] & (0x80 >> (width - 1)))) ++width;
    if (width > size)
        return -1;
    uint64_t value = data[0] & (0xFF >> width);
    bool allOnes = value == static_cast<uint64_t>(0xFF >> width);
    for (int i = 1; i < width; ++i)
    {
        value = value << 8 | data[i];
        allOnes = allOnes && data[i] == 0xFF;
    }
    *num = allOnes ? UINT64_MAX : value;
    return width;
}

// The next element ID, read and kept until readElementId takes it. From the innermost open master outward, each whose
// data ends at or before the end of the ID is closed, up to the first that does not; an unknown size counts
// as the value its bits make (m_levelsUp counts them). 1 at the end of the data, where every master is closed.
int MatroskaDemuxer::peekElementId(uint32_t* id)
{
    if (m_peekedId)
    {
        *id = static_cast<uint32_t>(m_peekedId);
        return 0;
    }
    int first = m_isEOF ? 0 : readByte();
    if (m_isEOF)
    {
        m_levelsUp = m_levelCount;
        m_levelCount = 0;
        return 1;
    }
    const int64_t at = m_processedBytes - 1;
    if (first == 0)
        THROW(ERR_MATROSKA_PARSE, "Matroska parse error: Invalid EBML number size 0 at pos " << at)
    int width = 1;
    while (!(first & (0x80 >> (width - 1)))) ++width;
    if (width > 4)
        THROW(ERR_MATROSKA_PARSE, "Matroska parse error: Invalid EBML number size " << first << " at pos " << at)
    auto value = static_cast<uint32_t>(first);
    for (int i = 1; i < width; ++i) value = value << 8 | static_cast<uint32_t>(readByte());
    const int64_t after = m_processedBytes;
    int keep = m_levelCount;
    while (keep > 0 && levels[keep - 1].start + levels[keep - 1].length <= after) --keep;
    m_levelsUp = m_levelCount - keep;
    m_levelCount = keep;
    m_peekedId = static_cast<int>(value);
    *id = value;
    return 0;
}

int MatroskaDemuxer::readElementId(uint32_t* id, int* levelUp)
{
    if (peekElementId(id))
        return AVERROR_INVALIDDATA;
    m_peekedId = 0;
    if (levelUp)
        *levelUp = m_levelsUp;
    return 0;
}

// The size of the element whose ID was taken; m_sizeUnknown when all its value bits are set (the value is then the
// count those bits make). At the end of the data the size is 0, and the element is not read: callers check m_isEOF.
int MatroskaDemuxer::readElementSize(int64_t* length)
{
    m_sizeCut = false;
    m_sizeUnknown = false;
    *length = 0;
    const int first = m_isEOF ? 0 : readByte();
    if (m_isEOF)
    {
        m_sizeCut = true;
        return 0;
    }
    if (first == 0)
        THROW(ERR_MATROSKA_PARSE, "Matroska parse error: Invalid EBML number size 0 at pos " << m_processedBytes - 1)
    int width = 1;
    while (!(first & (0x80 >> (width - 1)))) ++width;
    uint64_t value = static_cast<uint64_t>(first) & (0xFF >> width);
    bool allOnes = value == static_cast<uint64_t>(0xFF >> width);
    for (int i = 1; i < width; ++i)
    {
        const int b = readByte();
        value = value << 8 | static_cast<uint64_t>(b);
        allOnes = allOnes && b == 0xFF;
    }
    m_sizeUnknown = allOnes;
    *length = static_cast<int64_t>(value);
    return 0;
}

// Opens a master whose ID and size were just taken
void MatroskaDemuxer::enterLevel(const int64_t length)
{
    if (m_levelCount >= kMaxElementDepth)
        THROW(ERR_MATROSKA_PARSE, "File moves beyond max. allowed depth (" << kMaxElementDepth << ")")
    ElementLevel& level = levels[m_levelCount++];
    level.start = m_processedBytes;
    level.length = length;
    level.unknownSize = m_sizeUnknown;
}

bool MatroskaDemuxer::nextChild(const int level, uint32_t* id) { return !peekElementId(id) && m_levelCount >= level; }

void MatroskaDemuxer::skipElement()
{
    uint32_t id;
    int64_t length;
    readElementId(&id, nullptr);
    readElementSize(&length);
    skipAhead(static_cast<uint64_t>(length));
}

uint64_t MatroskaDemuxer::readUintValue(const int64_t length)
{
    if (length <= 0 || length > 8)
        THROW(ERR_MATROSKA_PARSE,
              "Invalid uint element size " << static_cast<uint64_t>(length) << " at position " << m_processedBytes)
    uint64_t value = 0;
    for (int64_t i = 0; i < length; ++i) value = value << 8 | static_cast<uint64_t>(readByte());
    return value;
}

int64_t MatroskaDemuxer::readSintValue(const int64_t length)
{
    if (length <= 0 || length > 8)
        THROW(ERR_MATROSKA_PARSE,
              "Invalid sint element size " << static_cast<uint64_t>(length) << " at position " << m_processedBytes)
    uint64_t value = 0;
    for (int64_t i = 0; i < length; ++i) value = value << 8 | static_cast<uint64_t>(readByte());
    if (length < 8 && (value >> (8 * length - 1)) & 1)
        value |= ~uint64_t{0} << (8 * length);
    return static_cast<int64_t>(value);
}

double MatroskaDemuxer::readFloatValue(const int64_t length)
{
    if (length == 4)
        return static_cast<double>(floatFromBits(readBE32()));
    if (length == 8)
        return doubleFromBits(static_cast<uint64_t>(readBE64()));
    THROW(ERR_MATROSKA_PARSE,
          "Invalid float element size " << static_cast<uint64_t>(length) << " at position " << m_processedBytes)
}

// A text element (new[], with a 0 after its bytes)
char* MatroskaDemuxer::readTextValue(const int64_t length)
{
    if (length > 16777216)
        THROW(ERR_MATROSKA_PARSE,
              "Matroska parse error: a text element of " << length << " bytes at pos " << m_processedBytes)
    auto text = std::make_unique<char[]>(static_cast<size_t>(length) + 1);
    if (readInto(reinterpret_cast<uint8_t*>(text.get()), static_cast<unsigned>(length)) < static_cast<unsigned>(length))
        THROW(ERR_MATROSKA_PARSE, "Read error at pos. " << m_processedBytes)
    text[static_cast<size_t>(length)] = 0;
    return text.release();
}

// A binary element read as a value (new[]; of 0 bytes as well)
uint8_t* MatroskaDemuxer::readBinaryValue(const int64_t length)
{
    if (length > 4 * MAX_TMP_BUFFER_SIZE)
        THROW(ERR_MATROSKA_PARSE,
              "Matroska parse error: an element of " << length << " bytes at pos " << m_processedBytes)
    auto body = std::make_unique<uint8_t[]>(static_cast<size_t>(length));
    if (readInto(body.get(), static_cast<unsigned>(length)) < static_cast<unsigned>(length))
        THROW(ERR_MATROSKA_PARSE, "Matroska parser: read error at pos " << m_processedBytes)
    return body.release();
}

// --------------------------- the header ---------------------------

// The EBML header: true when it was read whole and names a Matroska or WebM file
bool MatroskaDemuxer::readEbmlHeader()
{
    uint32_t id = 0;
    if (peekElementId(&id) || id != kIdEBML)
        THROW(ERR_MATROSKA_PARSE, "This is not an EBML file (id=" << id << "/" << kIdEBML)
    int64_t length;
    readElementId(&id, nullptr);
    readElementSize(&length);
    if (m_isEOF)
        return false;
    enterLevel(length);
    const int level = m_levelCount;
    std::string docType;
    bool hasDocType = false;
    uint64_t readVersion = 1;
    for (;;)
    {
        if (peekElementId(&id))
            return false;
        if (m_levelCount < level)
            break;
        if (id == kIdEBMLReadVersion || id == kIdEBMLMaxSizeLength || id == kIdEBMLMaxIDLength ||
            id == kIdDocTypeReadVersion)
        {
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                continue;
            const uint64_t value = readUintValue(length);
            if (id == kIdEBMLReadVersion && static_cast<int64_t>(value) > static_cast<int64_t>(kEbmlVersionMax))
                THROW(ERR_MATROSKA_PARSE, "EBML version " << value << " > 1 is not supported")
            if (id == kIdEBMLMaxSizeLength && static_cast<int64_t>(value) > 8)
                THROW(ERR_MATROSKA_PARSE, "Integers of size " << value << " (> 8) not supported")
            if (id == kIdEBMLMaxIDLength && static_cast<int64_t>(value) > 8)
                THROW(ERR_MATROSKA_PARSE, "IDs of size " << value << " (> 8) not supported")
            if (id == kIdDocTypeReadVersion)
                readVersion = value;
        }
        else if (id == kIdDocType)
        {
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                continue;
            const std::unique_ptr<char[]> text(readTextValue(length));
            docType = text.get();
            hasDocType = true;
        }
        else if (id == kIdEBMLVersion || id == kIdDocTypeVersion || id == kIdVoid || id == kIdCRC32)
            skipElement();
        else
        {
            skipElement();
            LTRACE(LT_INFO, 0, "Unknown data type " << id << " in EBML header");
        }
    }
    if (!hasDocType)
        THROW(ERR_MATROSKA_PARSE, "Wrong EBML doctype ('(none)' != 'matroska').")
    if (docType != "matroska" && docType != "webm")
        THROW(ERR_MATROSKA_PARSE, "Wrong EBML doctype ('" << docType << "' != 'matroska').")
    const auto version = static_cast<int32_t>(static_cast<uint32_t>(readVersion));
    if (version > 2)
        THROW(ERR_MATROSKA_PARSE, "Matroska demuxer version 2 too old for file version " << version)
    return true;
}

// The file's header, from the EBML header to the first Cluster; a Cluster there prepares the tracks for it
int MatroskaDemuxer::readHeader()
{
    clearTrackFacts();
    for (int i = 0; i < num_tracks; i++)
    {
        freeTrack(tracks[i]);
        tracks[i] = nullptr;
    }
    num_tracks = 0;
    m_rawTrackType.clear();
    m_maxAddIdsByTrack.clear();
    m_addMappingsByTrack.clear();
    m_streamCount = 0;
    if (!readEbmlHeader())
        return 0;

    uint32_t id;
    int64_t length;
    for (;;)
    {
        if (peekElementId(&id))
            return 0;
        if (id == kIdSegment)
            break;
        skipElement();
    }
    readElementId(&id, nullptr);
    readElementSize(&length);
    if (m_isEOF)
        return 0;
    enterLevel(length);
    const int segment = m_levelCount;
    m_segmentStart = static_cast<uint64_t>(m_processedBytes);
    m_timestampScale = 1000000;
    m_infoRead = false;
    for (;;)
    {
        if (peekElementId(&id))
            return 0;
        if (m_levelCount < segment)
        {
            if (id != kIdCluster)
                return 0;
            break;
        }
        if (id == kIdCluster)
            break;
        switch (id)
        {
        case kIdInfo:
        case kIdTracks:
        case kIdCues:
        case kIdTags:
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                break;
            enterLevel(length);
            if (id == kIdInfo)
            {
                readInfo();
                m_infoRead = true;
            }
            else if (id == kIdTracks)
                readTracks();
            else if (id == kIdCues)
            {
                readCues();
                m_cuesRead = true;
            }
            else
            {
                readTags();
                m_tagsRead = true;
            }
            break;
        case kIdChapters:
        case kIdAttachments:
        case kIdSeekHead:
        case kIdVoid:
        case kIdCRC32:
            skipElement();
            break;
        default:
            ebml_skip_top_unknown();
            LTRACE(LT_INFO, 0, "Unknown matroska file header ID " << id);
        }
    }
    prepareTracks();
    return 0;
}

// The header ends at the first Cluster: Info and Tracks after the clusters, then each track with a CodecID gets its
// stream and converter
void MatroskaDemuxer::prepareTracks()
{
    if (!m_infoRead)
        readAfterClusters(kIdInfo);
    if (num_tracks == 0)
        readAfterClusters(kIdTracks);
    for (int i = 0; i < num_tracks; i++)
        if (tracks[i]->codec_id)
        {
            tracks[i]->stream_index = m_streamCount++;
            makeTrackConverter(tracks[i]);
        }
    finishTrackSetup();
}

// The children of the Info element just opened
int MatroskaDemuxer::readInfo()
{
    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        if (id == kIdVoid || id == kIdCRC32)
        {
            skipElement();
            continue;
        }
        readElementId(&id, nullptr);
        readElementSize(&length);
        if (m_isEOF)
            continue;
        switch (id)
        {
        case kIdTimestampScale:
            m_timestampScale = readUintValue(length);
            break;
        case kIdDuration:
        {
            double ns = readFloatValue(length) * static_cast<double>(m_timestampScale);
            // Below 0 or not a number: none given. Nor where a subtitle without an end, a duration of 2^32-1 ms (as in
            // parseBlock), was counted in.
            if (!(ns > 0) || ns >= 4294967295e6)
                ns = 0;
            fileDuration =
                ns >= -9223372036854775808.0 && ns < 9223372036854775808.0 ? static_cast<int64_t>(ns) : INT64_MIN;
            break;
        }
        case kIdTitle:
        {
            const std::unique_ptr<char[]> text(readTextValue(length));
            m_title = text.get();
            if (!m_title.empty())
                diagReport::addName(m_title, "title");
            break;
        }
        case kIdMuxingApp:
            delete[] m_muxingApp;
            m_muxingApp = nullptr;
            m_muxingApp = readTextValue(length);
            break;
        case kIdWritingApp:
            delete[] m_writingApp;
            m_writingApp = nullptr;
            m_writingApp = readTextValue(length);
            break;
        case kIdDateUTC:
            created = static_cast<uint64_t>(readSintValue(length));
            break;
        default:
            skipAhead(static_cast<uint64_t>(length));
            LTRACE(LT_INFO, 0, "Unknown entry " << id << " in info header");
        }
    }
    return 0;
}

void MatroskaDemuxer::readCues()
{
    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        if (id == kIdCuePoint)
        {
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                continue;
            enterLevel(length);
            readCuePoint();
        }
        else if (id == kIdVoid || id == kIdCRC32)
            skipElement();
        else
        {
            skipElement();
            LTRACE(LT_INFO, 0, "Unknown entry " << id << " in cues header");
        }
    }
}

void MatroskaDemuxer::readCuePoint()
{
    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        if (id == kIdCueTime)
        {
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                continue;
            readUintValue(length);
        }
        else if (id == kIdCueTrackPositions)
        {
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                continue;
            enterLevel(length);
            readCuePositions();
        }
        else if (id == kIdVoid || id == kIdCRC32)
            skipElement();
        else
        {
            skipElement();
            LTRACE(LT_INFO, 0, "Unknown entry " << id << " in cuespoint index");
        }
    }
}

void MatroskaDemuxer::readCuePositions()
{
    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        if (id == kIdCueTrack || id == kIdCueClusterPosition)
        {
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                continue;
            readUintValue(length);
        }
        else if (id == kIdVoid || id == kIdCRC32)
            skipElement();
        else
        {
            skipElement();
            LTRACE(LT_INFO, 0, "Unknown entry " << id << " in CuesTrackPositions");
        }
    }
}

void MatroskaDemuxer::readTags()
{
    const int level = m_levelCount;
    uint32_t id;
    while (nextChild(level, &id))
    {
        skipElement();
        if (id != kIdVoid && id != kIdCRC32)
            LTRACE(LT_INFO, 0, "Unknown entry " << id << " in metadata header");
    }
}

// --------------------------- Tracks ---------------------------

// The children of the Tracks element just opened
int MatroskaDemuxer::readTracks()
{
    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        if (id == kIdTrackEntry)
        {
            if (num_tracks >= MAX_STREAMS)
                THROW(ERR_SOURCE, "Too many tracks. Max supported tracks count: " << MAX_STREAMS)
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                continue;
            enterLevel(length);
            readTrackEntry();
        }
        else if (id == kIdVoid || id == kIdCRC32)
            skipElement();
        else
        {
            skipElement();
            LTRACE(LT_INFO, 0, "Unknown entry " << id << " in track header");
        }
    }
    return 0;
}

// A TrackEntry just opened. The entry is listed (gets its place) at its first TrackType; one never listed is dropped.
void MatroskaDemuxer::readTrackEntry()
{
    // zeroed room for the largest track record; freeTrack gives it back
    auto* track = new (new char[MAX_TRACK_SIZE]()) MatroskaTrack();
    memcpy(track->language, "eng", 4);
    track->flags = kTrackFlagDefault;
    track->stream_index = -1;
    track->encodingAlgo = -1;
    bool listed = false;
    int place = -1;  // its place among the listed entries
    // an entry never listed is dropped, also where reading it stops with an error
    struct DropUnlisted
    {
        MatroskaDemuxer* demuxer;
        MatroskaTrack* track;
        const bool& listed;
        ~DropUnlisted()
        {
            if (listed)
                return;
            demuxer->m_maxAddIdsByTrack.erase(track);
            demuxer->m_addMappingsByTrack.erase(track);
            freeTrack(track);
        }
    } dropUnlisted{this, track, listed};
    const auto setFlag = [track](const int bit, const uint64_t value)
    { track->flags = value ? track->flags | bit : track->flags & ~bit; };

    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        readElementId(&id, nullptr);
        readElementSize(&length);
        if (m_isEOF)
            continue;
        switch (id)
        {
        case kIdTrackNumber:
            track->num = static_cast<int64_t>(readUintValue(length));
            break;
        case kIdTrackUID:
            track->uid = readUintValue(length);
            break;
        case kIdTrackType:
        {
            // the value as a 32-bit signed number; the last one read in a listed entry is its raw type
            const auto raw = static_cast<int32_t>(static_cast<uint32_t>(readUintValue(length)));
            if (place >= 0)
                m_rawTrackType[place] = raw;
            const MatroskaTrackType type = raw == 1      ? MatroskaTrackType::VIDEO
                                           : raw == 2    ? MatroskaTrackType::AUDIO
                                           : raw == 0x11 ? MatroskaTrackType::SUBTITLE
                                                         : MatroskaTrackType::UNDEFINED;
            if (track->type != MatroskaTrackType::UNDEFINED && type != track->type)
            {
                LTRACE(LT_INFO, 0, "More than one tracktype in an entry - skip");
                break;
            }
            if (type == MatroskaTrackType::UNDEFINED)
                LTRACE(LT_INFO, 0, "Unknown or unsupported track type " << raw);
            track->type = type;
            if (!listed)
            {
                place = num_tracks;
                m_rawTrackType[place] = raw;
                tracks[num_tracks++] = track;
                listed = true;
            }
            break;
        }
        case kIdVideo:
        case kIdAudio:
        {
            const bool video = id == kIdVideo;
            const MatroskaTrackType type = video ? MatroskaTrackType::VIDEO : MatroskaTrackType::AUDIO;
            if (track->type != MatroskaTrackType::UNDEFINED && track->type != type)
            {
                LTRACE(
                    LT_INFO, 0,
                    (video ? "video data in non-video track - ignoring" : "audio data in non-audio track - ignoring"));
                skipAhead(static_cast<uint64_t>(length));
                break;
            }
            track->type = type;
            enterLevel(length);
            if (video)
                readVideo(track);
            else
                readAudio(track);
            break;
        }
        case kIdCodecID:
            delete[] track->codec_id;
            track->codec_id = nullptr;
            track->codec_id = readTextValue(length);
            break;
        case kIdCodecPrivate:
            delete[] track->codec_priv;
            track->codec_priv = nullptr;
            track->codec_priv_size = 0;
            track->codec_priv = readBinaryValue(length);
            track->codec_priv_size = track->codec_priv ? static_cast<int>(length) : 0;
            break;
        case kIdCodecName:
            delete[] track->codec_name;
            track->codec_name = nullptr;
            track->codec_name = readTextValue(length);
            break;
        case kIdName:
            delete[] track->name;
            track->name = nullptr;
            track->name = readTextValue(length);
            if (track->name[0])
                diagReport::addName(track->name, "track name");
            break;
        case kIdLanguage:
        {
            const std::unique_ptr<char[]> text(readTextValue(length));
            if (strcspn(text.get(), "-") == 3)
            {
                memcpy(track->language, text.get(), 3);
                track->language[3] = 0;
                track->hasLanguageElement = true;
            }
            break;
        }
        case kIdLanguageBCP47:
            takeLanguageBcp47(track, readTextValue(length));
            break;
        case kIdFlagEnabled:
            setFlag(kTrackFlagEnabled, readUintValue(length));
            break;
        case kIdFlagDefault:
            setFlag(kTrackFlagDefault, readUintValue(length));
            break;
        case kIdFlagLacing:
            setFlag(kTrackFlagLacing, readUintValue(length));
            break;
        case kIdDefaultDuration:
            track->default_duration = readUintValue(length);
            break;
        case kIdTrackTimestampScale:
        {
            const double scale = readFloatValue(length);
            if (scale > 0 && std::isfinite(scale))
                track->timestampScale = scale;
            break;
        }
        case kIdCodecDelay:
            track->codecDelayNs = static_cast<int64_t>(readUintValue(length));
            break;
        case kIdContentEncodings:
            enterLevel(length);
            readContentEncodings(track);
            break;
        case kIdMaxBlockAdditionID:
            m_maxAddIdsByTrack[track] = readUintValue(length);
            break;
        case kIdBlockAdditionMapping:
            keepAdditionMapping(track, readBinaryValue(length), static_cast<int>(length));
            break;
        case kIdVoid:
        case kIdCRC32:
        case kIdCodecInfoURL:
        case kIdCodecDownloadURL:
        case kIdMinCache:
        case kIdMaxCache:
            skipAhead(static_cast<uint64_t>(length));
            break;
        default:
            skipAhead(static_cast<uint64_t>(length));
            LTRACE(LT_INFO, 0, "Unknown track header entry " << id << " - ignoring");
        }
    }
    applyLanguageBcp47(track);
}

void MatroskaDemuxer::readVideo(MatroskaTrack* track)
{
    auto* video = static_cast<MkvVideoTrack*>(track);
    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        readElementId(&id, nullptr);
        readElementSize(&length);
        if (m_isEOF)
            continue;
        switch (id)
        {
        case kIdPixelWidth:
            video->pixel_width = static_cast<int>(readUintValue(length));
            break;
        case kIdPixelHeight:
            video->pixel_height = static_cast<int>(readUintValue(length));
            break;
        case kIdDisplayWidth:
            video->display_width = static_cast<int>(readUintValue(length));
            break;
        case kIdDisplayHeight:
            video->display_height = static_cast<int>(readUintValue(length));
            break;
        case kIdFlagInterlaced:
            readUintValue(length);
            break;
        case kIdStereoMode:
        {
            const uint64_t mode = readUintValue(length);
            if (mode <= 3)
                video->eye_mode = static_cast<MkvEyeMode>(mode);
            else
                LTRACE(LT_INFO, 0, "Ignoring unknown eye mode " << mode);
            break;
        }
        case kIdAspectRatioType:
        {
            const uint64_t mode = readUintValue(length);
            if (mode <= 2)
                video->ar_mode = static_cast<MkvAspectRatioMode>(mode);
            else
                LTRACE(LT_INFO, 0, "Ignoring unknown aspect ratio " << mode);
            break;
        }
        case kIdUncompressedFourCC:
        {
            video->fourcc = static_cast<uint32_t>(readUintValue(length));
            break;
        }
        case kIdDefaultDuration:
            track->default_duration = readUintValue(length);
            break;
        case kIdFrameRate:
        {
            // the time of a frame, where no DefaultDuration gives it yet; 0 (none) where it does not fit 64 bits
            const double ns = 1e9 / readFloatValue(length);
            const uint64_t frameNs = ns >= 0 && ns < 18446744073709551616.0 ? static_cast<uint64_t>(ns) : 0;
            if (track->default_duration == 0)
                track->default_duration = frameNs;
            break;
        }
        case kIdVoid:
        case kIdCRC32:
            skipAhead(static_cast<uint64_t>(length));
            break;
        default:
            skipAhead(static_cast<uint64_t>(length));
            LTRACE(LT_INFO, 0, "Unknown video track header entry " << id << " - ignoring\n");
        }
    }
}

// A rate as the 32-bit signed number its track keeps, its sign left out; one too large for it (or infinite) is the
// lowest, not a number is 0
static int rateOf(const double value)
{
    const double hz = std::fabs(value);
    if (!(hz > 0))
        return 0;
    return hz < 2147483648.0 ? static_cast<int>(hz) : INT_MIN;
}

void MatroskaDemuxer::readAudio(MatroskaTrack* track)
{
    auto* audio = static_cast<MkvAudioTrack*>(track);
    audio->channels = 1;
    audio->samplerate = 8000;
    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        readElementId(&id, nullptr);
        readElementSize(&length);
        if (m_isEOF)
            continue;
        switch (id)
        {
        case kIdSamplingFrequency:
            audio->internal_samplerate = audio->samplerate = rateOf(readFloatValue(length));
            break;
        case kIdOutputSamplingFrequency:
            audio->samplerate = rateOf(readFloatValue(length));
            break;
        case kIdChannels:
            audio->channels = static_cast<uint16_t>(readUintValue(length));
            break;
        case kIdBitDepth:
            audio->bitdepth = static_cast<uint16_t>(readUintValue(length));
            break;
        case kIdVoid:
        case kIdCRC32:
            skipAhead(static_cast<uint64_t>(length));
            break;
        default:
            skipAhead(static_cast<uint64_t>(length));
            LTRACE(LT_INFO, 0, "Unknown audio track header entry " << id << " - ignoring\n");
        }
    }
}

// ContentEncodings just opened: the algorithm of the last ContentCompression and the last settings that have bytes
void MatroskaDemuxer::readContentEncodings(MatroskaTrack* track)
{
    const int encodings = m_levelCount;
    uint32_t id;
    int64_t length;
    while (nextChild(encodings, &id))
    {
        if (id != kIdContentEncoding)
        {
            skipElement();
            continue;
        }
        readElementId(&id, nullptr);
        readElementSize(&length);
        if (m_isEOF)
            continue;
        enterLevel(length);
        const int encoding = m_levelCount;
        while (nextChild(encoding, &id))
        {
            if (id != kIdContentCompression)
            {
                skipElement();
                continue;
            }
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                continue;
            enterLevel(length);
            track->encodingAlgo = COMPRESSION_ZLIB;
            const int compression = m_levelCount;
            while (nextChild(compression, &id))
            {
                readElementId(&id, nullptr);
                readElementSize(&length);
                if (m_isEOF)
                    continue;
                if (id == kIdContentCompAlgo)
                    track->encodingAlgo = static_cast<int32_t>(readUintValue(length));
                else if (id == kIdContentCompSettings)
                {
                    const std::unique_ptr<uint8_t[]> body(readBinaryValue(length));
                    if (body && length > 0)
                        track->encodingAlgoPriv.assign(body.get(), body.get() + length);
                }
                else
                    skipAhead(static_cast<uint64_t>(length));
            }
        }
    }
}

// --------------------------- Clusters and blocks ---------------------------

int MatroskaDemuxer::trackIndexByNumber(const int64_t num) const
{
    for (int i = 0; i < num_tracks; i++)
        if (tracks[i]->num == num)
            return i;
    return -1;
}

void MatroskaDemuxer::queuePacket(MediaPacket* pkt)
{
    packets.push(pkt);
    ++m_queuedPackets;
}

// One element at the top level, between the Clusters: a Cluster is read whole. 1 at the end of the data.
int MatroskaDemuxer::readTopLevel()
{
    uint32_t id;
    if (peekElementId(&id))
    {
        done = true;
        finishTracksOnce();
        return 1;
    }
    switch (id)
    {
    case kIdCluster:
    {
        m_clusterPos = m_processedBytes - 4;
        int64_t length;
        readElementId(&id, nullptr);
        readElementSize(&length);
        if (m_isEOF)
            break;
        enterLevel(length);
        readCluster();
        break;
    }
    case kIdEBML:
        // the next file of a join: every master of this one ends here
        m_levelCount = 0;
        beginNextJoinFile();
        readHeader();
        endNextJoinFile();
        break;
    case kIdSeekHead:
    case kIdInfo:
    case kIdTracks:
    case kIdCues:
    case kIdChapters:
    case kIdAttachments:
    case kIdTags:
    case kIdVoid:
    case kIdCRC32:
        skipElement();
        break;
    default:
        ebml_skip_top_unknown();
    }
    return 0;
}

// The children of the Cluster just opened
void MatroskaDemuxer::readCluster()
{
    const int level = m_levelCount;
    const bool knownSize = !levels[level - 1].unknownSize;
    int64_t clusterTime = 0;
    m_clusterUnpacked = 0;
    uint32_t id;
    int64_t length;
    while (nextChild(level, &id))
    {
        if (endsCluster(id))
        {
            m_levelCount = level - 1;
            if (knownSize)
                noteClusterPastData();
            return;
        }
        switch (id)
        {
        case kIdTimestamp:
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                break;
            clusterTime = static_cast<int64_t>(readUintValue(length));
            break;
        case kIdSimpleBlock:
        {
            int64_t pos;
            uint8_t* body;
            int bodySize;
            if (readBlockBody(pos, body, bodySize, clusterTime))
                parseBlock(body, bodySize, pos, clusterTime, TIME_UNSET, true, false);
            break;
        }
        case kIdBlockGroup:
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                break;
            enterLevel(length);
            readBlockGroup(clusterTime);
            break;
        case kIdPosition:
        case kIdPrevSize:
        case kIdSilentTracks:
        case kIdVoid:
        case kIdCRC32:
            skipElement();
            break;
        default:
        {
            LTRACE(LT_WARN, 0, "Unknown entry " << id << " in cluster data");
            int64_t number, ticks;
            ebml_skip_unknown(number, ticks, clusterTime);
            if (!m_sizeCut)
                noteUnknownInCluster(number, ticks, clusterTime);
        }
        }
    }
}

// The body of a SimpleBlock or Block whose ID is next (new[]); pos: where its size begins. False where the end of the
// data cuts it (the cut is noted, and the data ends).
bool MatroskaDemuxer::readBlockBody(int64_t& pos, uint8_t*& body, int& bodySize, const int64_t clusterTime)
{
    uint32_t id;
    int64_t length;
    readElementId(&id, nullptr);
    pos = m_processedBytes;
    readElementSize(&length);
    if (m_isEOF)
        return false;
    if (length > 4 * MAX_TMP_BUFFER_SIZE)
        THROW(ERR_MATROSKA_PARSE,
              "Matroska parse error: an element of " << length << " bytes at pos " << m_processedBytes)
    body = new uint8_t[static_cast<size_t>(length)];
    const unsigned got = m_isEOF ? 0 : readInto(body, static_cast<unsigned>(length));
    if (m_isEOF || got < static_cast<unsigned>(length))
    {
        noteCutOffBlock(&body, static_cast<int>(got), clusterTime);
        return false;
    }
    bodySize = static_cast<int>(length);
    return true;
}

// The children of the BlockGroup just opened; its Block is handled once the group is read
void MatroskaDemuxer::readBlockGroup(const int64_t clusterTime)
{
    struct AdditionsGone
    {
        std::vector<uint8_t>& additions;
        ~AdditionsGone() { additions.clear(); }
    } additionsGone{m_pendingAdditions};
    m_blockDiscardNs = 0;
    std::unique_ptr<uint8_t[]> block;
    int blockSize = 0;
    int64_t pos = 0;
    int64_t duration = TIME_UNSET;
    bool referenced = false;
    int64_t lostTrack = -1;
    int64_t lostTicks = -1;
    bool ended = false;
    const int level = m_levelCount;
    uint32_t id;
    int64_t length;
    for (;;)
    {
        if (peekElementId(&id))
            break;
        if (m_levelCount < level)
        {
            ended = true;
            break;
        }
        switch (id)
        {
        case kIdBlock:
        {
            block.reset();
            uint8_t* body = nullptr;
            if (readBlockBody(pos, body, blockSize, clusterTime))
                block.reset(body);
            break;
        }
        case kIdBlockDuration:
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                break;
            // (a writer gives a subtitle whose end it does not know 2^32 - 1: no duration)
            if (const uint64_t ticks = readUintValue(length); ticks != UINT32_MAX)
                duration = static_cast<int64_t>(ticks);
            break;
        case kIdDiscardPadding:
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                break;
            m_blockDiscardNs = readSintValue(length);
            break;
        case kIdReferenceBlock:
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                break;
            readSintValue(length);
            referenced = true;
            break;
        case kIdBlockAdditions:
            readElementId(&id, nullptr);
            readElementSize(&length);
            if (m_isEOF)
                break;
            keepPendingAdditions(readBinaryValue(length), static_cast<int>(length));
            break;
        case kIdVoid:
        case kIdCRC32:
            skipElement();
            break;
        default:
        {
            LTRACE(LT_INFO, 0, "Unknown entry " << id << " in blockgroup data");
            int64_t number, ticks;
            ebml_skip_unknown(number, ticks, clusterTime);
            if (!m_sizeCut)
                noteUnknownInGroup(number, ticks, lostTrack, lostTicks);
        }
        }
    }
    if (block)
        parseBlock(block.release(), blockSize, pos, clusterTime, duration, false, referenced);
    else if (ended)
        noteGroupWithoutBlock(lostTrack, lostTicks, clusterTime);
}

// A frame of a zlib-compressed track unpacked into m_tmpBuffer; left empty where it does not unpack whole, or grows
// past its size times the smallest power of 3 (at least 3) that reaches 10,000,000 bytes
bool MatroskaDemuxer::unpackFrame(const uint8_t* data, const int size)
{
    if (size <= 0)
        return false;
    int64_t limit = int64_t{size} * 3;
    while (limit < 10000000) limit *= 3;
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK)
        return false;
    std::vector<uint8_t> out;
    uint8_t chunk[65536];
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(size);
    int rez = Z_OK;
    while (rez == Z_OK)
    {
        zs.next_out = chunk;
        zs.avail_out = sizeof(chunk);
        rez = inflate(&zs, Z_NO_FLUSH);
        const size_t made = sizeof(chunk) - zs.avail_out;
        if (static_cast<int64_t>(out.size() + made) > limit)
        {
            rez = Z_DATA_ERROR;
            break;
        }
        out.insert(out.end(), chunk, chunk + made);
        if (rez == Z_OK && made == 0 && zs.avail_in == 0)
            break;
    }
    inflateEnd(&zs);
    if (rez != Z_STREAM_END)
        return false;
    m_tmpBuffer.append(out.data(), out.size());
    return true;
}

// A SimpleBlock or Block (body: new[], freed here): its header, its frames, and a packet for each frame kept
void MatroskaDemuxer::parseBlock(uint8_t* body, const int bodySize, const int64_t pos, const int64_t clusterTime,
                                 const int64_t duration, const bool simple, const bool referenced)
{
    const std::unique_ptr<uint8_t[]> owned(body);
    const int64_t discardNs = takeBlockDiscard();
    uint64_t number = 0;
    const int n = readVarUint(body, bodySize, &number);
    if (n < 0)
    {
        LTRACE(LT_ERROR, 0, "EBML block data error");
        noteUnreadTrackNumber(clusterTime);
        return;
    }
    const auto trackNumber = static_cast<int64_t>(number);
    const int track = trackIndexByNumber(trackNumber);
    const int rest = bodySize - n;
    if (track < 0 || rest <= 3)
    {
        LTRACE(LT_INFO, 0, "Invalid stream " << track << " or size " << rest);
        noteStrayBlock(track, trackNumber, rest, body + n, clusterTime);
        return;
    }
    MatroskaTrack* const t = tracks[track];
    if (t->codec_id == nullptr)
        return;
    const auto blockTime = static_cast<int16_t>(AV_RB16(body + n));
    const uint8_t flags = body[n + 2];
    const uint8_t* data = body + n + 3;
    int left = rest - 3;

    // the frames: their count and sizes
    int laceSize[256];
    int laces = 1;
    bool fits = true;
    const int lacing = (flags >> 1) & 3;
    if (lacing == 0)
        laceSize[0] = left;
    else if (left < 1)
        fits = false;
    else
    {
        laces = data[0] + 1;
        ++data;
        --left;
        if (laces == 1)
        {
            if (lacing == 3)
            {
                const int k = oneFrameLaceSize(data, left);
                data += k;
                left -= k;
            }
            laceSize[0] = left;
        }
        else if (lacing == 1)
        {
            int64_t total = 0;
            for (int i = 0; fits && i < laces - 1; ++i)
            {
                int64_t frame = 0;
                int b = 0xFF;
                while (fits && b == 0xFF)
                {
                    if (left <= 0)
                        fits = false;
                    else
                    {
                        b = *data++;
                        --left;
                        frame += b;
                    }
                }
                total += frame;
                if (total > left)
                    fits = false;
                laceSize[i] = static_cast<int>(frame);
            }
            if (fits)
                laceSize[laces - 1] = static_cast<int>(left - total);
        }
        else if (lacing == 2)
        {
            if (left < laces || left % laces != 0)
                fits = false;
            else
                for (int i = 0; i < laces; ++i) laceSize[i] = left / laces;
        }
        else
        {
            uint64_t value = 0;
            int w = readVarUint(data, left, &value);
            if (w < 0 || value == UINT64_MAX || value > static_cast<uint64_t>(left - w))
                fits = false;
            int64_t frame = 0;
            int64_t total = 0;
            if (fits)
            {
                data += w;
                left -= w;
                frame = total = static_cast<int64_t>(value);
                laceSize[0] = static_cast<int>(frame);
            }
            for (int i = 1; fits && i < laces - 1; ++i)
            {
                w = readVarUint(data, left, &value);
                if (w < 0 || value == UINT64_MAX)
                {
                    fits = false;
                    break;
                }
                data += w;
                left -= w;
                const int64_t delta = static_cast<int64_t>(value) - ((int64_t{1} << (7 * w - 1)) - 1);
                frame += delta;
                total += frame;
                if (delta > left || delta < -left || frame < 0 || total > left)
                    fits = false;
                else
                    laceSize[i] = static_cast<int>(frame);
            }
            if (fits && total > left)
                fits = false;
            if (fits)
                laceSize[laces - 1] = static_cast<int>(left - total);
        }
    }
    if (!fits)
    {
        LTRACE(LT_INFO, 0, "EBML block data error");
        noteBadLaceSizes(track, blockTime, clusterTime);
        return;
    }
    if (blockOfOtherCodec(track, data, laceSize, laces, left, blockTime, clusterTime))
        return;

    // the block's time in ticks: none without a Cluster time or where the sum is below 0
    int64_t timecode = TIME_UNSET;
    if (clusterTime != -1)
    {
        const auto sum = static_cast<int64_t>(static_cast<uint64_t>(clusterTime) + static_cast<uint64_t>(blockTime));
        if (sum >= 0)
            timecode = sum;
    }
    timecode = trackScaledTime(t, timecode);
    const int key = simple ? (flags & 0x80 ? 1 : 0) : (referenced ? 0 : 1);
    BlockTiming bt = planBlock(track, timecode, data, laceSize, laces, left, duration, key, discardNs);

    int offset = 0;
    for (int f = 0; f < laces; ++f)
    {
        const uint8_t* frame = data + offset;
        const int frameSize = laceSize[f];
        const int atHand = left - offset;
        offset += frameSize;
        if (!keepLace(bt, track, f, laces, frame, frameSize, timecode, duration))
            continue;
        auto pkt = std::make_unique<MediaPacket>();
        pkt->presentTime = blockPacketPts(timecode, bt.timelineShiftNs);
        pkt->decodeTime = 0;
        pkt->shownDuration = blockPacketDuration(t, duration);
        pkt->sourcePos = pos;
        pkt->trackNo = track + 1;

        m_tmpBuffer.clear();
        auto* cur = const_cast<uint8_t*>(frame);
        int curSize = atHand;
        int sliceSize = frameSize;
        int strip = 0;
        if (t->encodingAlgo == COMPRESSION_STRIP_HEADERS && !t->encodingAlgoPriv.empty())
        {
            strip = static_cast<int>(t->encodingAlgoPriv.size());
            if (!prependStrippedBytes(t, strip, sliceSize, cur, curSize))
                break;
        }
        else if (t->encodingAlgo == COMPRESSION_ZLIB)
        {
            unpackFrame(frame, frameSize);
            limitClusterUnpack(frameSize);
            if (!m_tmpBuffer.isEmpty())  // else an empty frame, at a place that can be read
                cur = m_tmpBuffer.data();
            curSize = sliceSize = static_cast<int>(m_tmpBuffer.size());
        }
        if (!sliceFits(curSize, sliceSize, strip))
            break;
        const int frameLen = sliceSize + strip;

        noteBlockSideData(track, f, laces, pkt->presentTime, timecode, duration, bt.timeline);
        if (t->parsed_priv_data)
        {
            passBlockExtras(track, f, laces, discardNs);
            t->parsed_priv_data->extractData(pkt.get(), cur, frameLen);
        }
        else if (frameLen > 0)
        {
            pkt->payload = new uint8_t[frameLen];
            memcpy(pkt->payload, cur, frameLen);
            pkt->payloadSize = frameLen;
        }
        pkt->packetFlags = f == 0 && key ? PKT_FLAG_KEY : 0;
        queuePacket(pkt.release());
        timecode = nextFrameTime(timecode, duration);
    }
}

// The next packet, in file order: a Cluster is read whole before its first packet is handed out. The packet handed
// out before is freed now.
int MatroskaDemuxer::readPacket(MediaPacket& packet)
{
    if (m_lastHanded)
    {
        delete[] m_lastHanded->payload;
        delete m_lastHanded;
        m_lastHanded = nullptr;
    }
    while (packets.empty())
    {
        if (done)
            return BufferedReader::DATA_EOF;
        readTopLevel();
    }
    m_lastHanded = packets.front();
    packets.pop();
    packet = *m_lastHanded;
    ++m_deliveredPackets;
    return 0;
}

// One more packet for each track whose converter still holds something at the end of its file: the end of the last
// DVD subtitle picture, which is held until the next picture says whether it comes first.
bool MatroskaDemuxer::queueFinalPackets()
{
    bool queued = false;
    for (int i = 0; i < num_tracks; i++)
    {
        if (tracks[i]->parsed_priv_data == nullptr || tracks[i]->stream_index < 0)
            continue;
        auto* pkt = new MediaPacket();
        pkt->payload = nullptr;
        pkt->payloadSize = 0;
        pkt->presentTime = TIME_UNSET;
        pkt->decodeTime = TIME_UNSET;
        pkt->shownDuration = TIME_UNSET;
        pkt->trackNo = i + 1;
        pkt->packetFlags = 0;
        if (tracks[i]->parsed_priv_data->finish(pkt) && pkt->payloadSize > 0)
        {
            queuePacket(pkt);
            queued = true;
        }
        else
        {
            delete[] pkt->payload;
            delete pkt;
        }
    }
    return queued;
}

bool MatroskaDemuxer::getCopySource(const int pid, CopySource& out) const
{
    if (pid < 1 || pid > num_tracks || tracks[pid - 1] == nullptr || tracks[pid - 1]->codec_id == nullptr)
        return false;
    const MatroskaTrack* track = tracks[pid - 1];
    out.codecId = track->codec_id;
    out.codecPrivate.clear();
    if (track->codec_priv && track->codec_priv_size > 0)
        out.codecPrivate.assign(track->codec_priv, track->codec_priv + track->codec_priv_size);
    out.addMappings.clear();
    if (const auto it = m_addMappings.find(pid); it != m_addMappings.end())
        out.addMappings = it->second;
    const auto maxIt = m_maxAddIds.find(pid);
    out.maxBlockAddId = maxIt != m_maxAddIds.end() ? maxIt->second : 0;
    return true;
}

bool MatroskaDemuxer::getBlockAdditionInfo(const int pid, uint64_t& maxId,
                                           std::vector<std::vector<uint8_t>>& mappings) const
{
    const auto maxIt = m_maxAddIds.find(pid);
    if (maxIt == m_maxAddIds.end() || maxIt->second == 0)
        return false;
    maxId = maxIt->second;
    const auto mapIt = m_addMappings.find(pid);
    mappings = mapIt != m_addMappings.end() ? mapIt->second : std::vector<std::vector<uint8_t>>();
    return true;
}

// The additions of the block nearest to pts, within 8 ms: the readers of a video track give its frames the times they
// work out themselves, a fraction of a millisecond from the container's, which are whole milliseconds. Those before
// it by more than 10 s were never asked for (a cut, a frame the reader left out) and go.
bool MatroskaDemuxer::takeBlockAdditions(const int pid, const int64_t pts, std::vector<uint8_t>& out)
{
    const auto logIt = m_blockAddLog.find(pid);
    if (logIt == m_blockAddLog.end() || logIt->second.empty())
        return false;
    auto& log = logIt->second;
    static constexpr int64_t TOLERANCE = INTERNAL_PTS_PER_MS * 8;
    auto best = log.end();
    for (auto it = log.lower_bound(pts - TOLERANCE); it != log.end() && it->first <= pts + TOLERANCE; ++it)
        if (best == log.end() || std::llabs(it->first - pts) < std::llabs(best->first - pts))
            best = it;
    bool found = false;
    if (best != log.end())
    {
        out = std::move(best->second);
        log.erase(best);
        found = true;
    }
    log.erase(log.begin(), log.lower_bound(pts - 10 * INTERNAL_PTS_FREQ));
    return found;
}

void MatroskaDemuxer::setTrackCopy(const int pid)
{
    m_copyPids.insert(pid);
    applyTrackCopy();
}

void MatroskaDemuxer::applyTrackCopy()
{
    for (const int pid : m_copyPids)
    {
        if (pid < 1 || pid > num_tracks || tracks[pid - 1] == nullptr)
            continue;
        MatroskaTrack* track = tracks[pid - 1];
        if (dynamic_cast<ParsedCopyTrackData*>(track->parsed_priv_data))
            continue;
        delete track->parsed_priv_data;
        track->parsed_priv_data = new ParsedCopyTrackData();
        // The header of the track (CodecPrivate: the styles of ASS and SSA, the palette of VobSub) is written once,
        // from the first file. A later file of a join with another header had its subtitles kept with the first
        // file's without a word: the Default style of the second file, red in its own file, became the first file's
        // white one.
        std::vector<uint8_t> priv;
        if (track->codec_priv && track->codec_priv_size > 0)
            priv.assign(track->codec_priv, track->codec_priv + track->codec_priv_size);
        if (const auto [first, isNew] = m_copyPrivates.try_emplace(pid, priv); !isNew && first->second != priv)
            LTRACE(LT_WARN, 2,
                   "Warning: track " << pid
                                     << ": a later file of the join has another header (CodecPrivate, which holds the "
                                        "styles of ASS and SSA and the palette of DVD subtitles) than the first file. "
                                        "Only the first file's is written, so the later file's subtitles may look "
                                        "otherwise.");
    }
}

void MatroskaDemuxer::setAssDrawing(const int pid, const ass_render::Drawing& drawing)
{
    m_assPids[pid] = drawing;
    applyAssDrawing();
}

void MatroskaDemuxer::applyAssDrawing()
{
    if (m_assPids.empty())
        return;
    std::vector<ass_render::Font> fonts;
    bool fontsRead = false;
    for (const auto& [pid, drawing] : m_assPids)
    {
        if (pid < 1 || pid > num_tracks || tracks[pid - 1] == nullptr)
            continue;
        MatroskaTrack* track = tracks[pid - 1];
        if (dynamic_cast<ParsedBitmapSubTrackData*>(track->parsed_priv_data))
            continue;
        // the fonts attached to the file, read once for all its ASS tracks
        if (!fontsRead)
        {
            fonts = ass_render::fontsFromAttachments(getPassThroughAttachments());
            fontsRead = true;
            // a fonts-dir that is not a folder adds no font, and the meta reader has warned about it already
            std::error_code ec;
            const bool fontsDirUsed =
                !drawing.fontsDir.empty() && std::filesystem::is_directory(filesystemName(drawing.fontsDir), ec);
            LTRACE(LT_INFO, 2,
                   "ASS subtitles are drawn with libass, with "
                       << fonts.size() << " font(s) attached to the file" << (fontsDirUsed ? ", the fonts in " : "")
                       << (fontsDirUsed ? drawing.fontsDir : "") << " and the system's fonts.");
        }
        delete track->parsed_priv_data;
        track->parsed_priv_data =
            new ParsedBitmapSubTrackData(new AssDecoder(track->codec_priv, track->codec_priv_size, drawing, fonts));
    }
}

// ─── attachments ─────────────────────────────────────────────────────────────
//
// Read on a file handle of their own, deliberately, and NOT through the demuxer's own reader.
//
// Attachments can sit either side of the clusters. This project's muxer writes them after, because
// their contents are not known until the mux has finished, so the streaming header parse below
// stops before ever reaching them. The obvious answer is to seek there and seek back, and that was
// tried: it disturbs the reader's position, its cached element id and its buffer, and the damage
// surfaces far away, deep inside the clusters, as a parse error. A second handle cannot do that to
// anything, and the cost is a handful of seeks over element headers.
namespace
{
struct EbmlScan
{
    File& f;
    int64_t pos = 0;
    bool sizeUnknown = false;  // the size of the last element read has all its value bits set (RFC 8794, 6.2)
    int64_t blockTrack = 0;    // the track of the block walkTrackBlocks gives to onBlock
    int64_t blockDataAt = 0;   // and where its data begins (its lace header, for a laced block), and where it ends
    int64_t blockEnd = 0;

    explicit EbmlScan(File& file) : f(file) {}

    bool byteAt(const int64_t at, uint8_t& out)
    {
        f.seek(at);
        return f.read(&out, 1) == 1;
    }

    // An element id keeps its marker bit; a size does not. Both are variable length, the length
    // given by the position of the top set bit of the first byte.
    bool readNumber(int64_t& value, const bool keepMarker, int& width)
    {
        uint8_t first;
        if (!byteAt(pos, first) || first == 0)
            return false;
        width = 1;
        uint8_t mask = 0x80;
        while (!(first & mask))
        {
            mask >>= 1;
            width++;
            if (width > 8)
                return false;
        }
        std::vector<uint8_t> raw(width);
        f.seek(pos);
        if (f.read(raw.data(), width) != width)
            return false;
        value = keepMarker ? raw[0] : (raw[0] & (mask - 1));
        for (int i = 1; i < width; ++i) value = (value << 8) | raw[i];
        pos += width;
        return true;
    }

    bool readElement(uint32_t& id, int64_t& size, int64_t& bodyPos)
    {
        int width = 0;
        int64_t rawId = 0;
        if (!readNumber(rawId, true, width))
            return false;
        id = static_cast<uint32_t>(rawId);
        if (!readNumber(size, false, width))
            return false;
        sizeUnknown = size == (static_cast<int64_t>(1) << (7 * width)) - 1;
        bodyPos = pos;
        return true;
    }

    // An unsigned integer element's body, big endian, at most eight bytes.
    bool readUInt(const int64_t at, const int64_t width, uint64_t& out)
    {
        uint8_t raw[8] = {0};
        if (width < 0 || width > 8)
            return false;
        f.seek(at);
        if (width > 0 && f.read(raw, static_cast<uint32_t>(width)) != static_cast<int>(width))
            return false;
        out = 0;
        for (int64_t i = 0; i < width; ++i) out = (out << 8) | raw[i];
        return true;
    }
};

// One AttachedFile: its name, and where its payload lives.
bool scanAttachedFile(EbmlScan& scan, const int64_t end, std::string& name, int64_t& dataPos, int64_t& dataSize)
{
    while (scan.pos < end)
    {
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        if (!scan.readElement(id, size, body))
            return false;
        if (id == kIdFileName)
        {
            // ** A FILE NAME IS READ ONLY UP TO 64 KB. ** The length of the name was taken as it stood, up to 2^56,
            // and as much memory was asked for before a byte was read; a length of 4 GiB was then cut to 0 for the
            // read, which so "succeeded" with 8 GiB in memory. A file system name has at most 255 characters (765
            // bytes of UTF-8), and a chapter name is read up to the same 64 KB (loadChapters): a longer one is a
            // damaged AttachedFile, read as one that the end of the file cuts off.
            if (size > 64 * 1024)
                return false;
            std::vector<char> text(static_cast<size_t>(size) + 1, 0);
            scan.f.seek(body);
            if (scan.f.read(text.data(), static_cast<uint32_t>(size)) != static_cast<int>(size))
                return false;
            name.assign(text.data(), static_cast<size_t>(size));
        }
        else if (id == kIdFileData)
        {
            dataPos = body;
            dataSize = size;
        }
        scan.pos = body + size;
    }
    return true;
}

// The same reading over bytes already in memory. The Cues are read this way, in one go: walked element by element on
// the file, the index of a long film costs tens of thousands of reads.
struct EbmlMem
{
    const uint8_t* p;
    const uint8_t* end;

    bool number(int64_t& value, const bool keepMarker)
    {
        if (p >= end || *p == 0)
            return false;
        int width = 1;
        uint8_t mask = 0x80;
        while (!(*p & mask))
        {
            mask >>= 1;
            width++;
        }
        if (end - p < width)
            return false;
        value = keepMarker ? *p : (*p & (mask - 1));
        for (int i = 1; i < width; ++i) value = (value << 8) | p[i];
        p += width;
        return true;
    }

    // One element whose body is all in memory. On success p stands at its body, and the caller steps over it.
    bool element(uint32_t& id, int64_t& size)
    {
        int64_t rawId = 0;
        if (!number(rawId, true) || !number(size, false) || size > end - p)
            return false;
        id = static_cast<uint32_t>(rawId);
        return true;
    }

    [[nodiscard]] uint64_t uintBody(const int64_t size) const
    {
        uint64_t value = 0;
        for (int64_t i = 0; i < size && i < 8; ++i) value = (value << 8) | p[i];
        return value;
    }
};

// Where one SeekHead says the Cues are, and a further SeekHead if it names one, as offsets from the start of the
// segment's data. What it does not name is left as it was.
void readSeekPositions(EbmlScan& scan, const int64_t body, const int64_t size, int64_t& cues, int64_t& nextSeekHead)
{
    scan.pos = body;
    while (scan.pos < body + size)
    {
        uint32_t id = 0;
        int64_t entrySize = 0, entry = 0;
        if (!scan.readElement(id, entrySize, entry))
            return;
        uint64_t seekId = 0, seekPos = 0;
        bool haveId = false, havePos = false;
        while (id == kIdSeek && scan.pos < entry + entrySize)
        {
            uint32_t fieldId = 0;
            int64_t fieldSize = 0, field = 0;
            if (!scan.readElement(fieldId, fieldSize, field))
                return;
            if (fieldId == kIdSeekID)
                haveId = scan.readUInt(field, fieldSize, seekId);
            else if (fieldId == kIdSeekPosition)
                havePos = scan.readUInt(field, fieldSize, seekPos);
            scan.pos = field + fieldSize;
        }
        if (haveId && havePos && seekId == kIdCues)
            cues = static_cast<int64_t>(seekPos);
        else if (haveId && havePos && seekId == kIdSeekHead)
            nextSeekHead = static_cast<int64_t>(seekPos);
        scan.pos = entry + entrySize;
    }
}

// The blocks of one track, from the cluster at `from` to the end of the segment or for at most `maxClusters`
// clusters, read through their headers alone: no picture is read. onBlock gets the timestamp and the BlockDuration in
// the file's own units (-1 where the block has none), whether it is a keyframe, and how many frames are laced into it,
// and returns false to stop. What is not a cluster is stepped over. The walk ends quietly where the file stops making
// sense. A cluster of unknown size, as a live writer leaves every one, ends where an element begins that cannot be in
// it; the walk stopped at the first one, and a track without DefaultDuration in such a file was taken to be 25 fps.
// An onBlock that takes two more arguments also gets where the block's frame starts in the file and how many bytes it
// has (-1 and 0 for a laced block, whose frames are not told apart here), to read the start of the frame itself; it
// reads on scan.f and leaves scan.pos alone, which the walk goes on from.
// With `place`, the walk notes where it stopped at a block onBlock returned false on, and a place noted before
// (place->child not -1) makes it go on from there, inside that cluster, with the clusters it had left. With track
// ANY_TRACK it gives the blocks of every track, each with its track in scan.blockTrack.
constexpr int64_t ANY_TRACK = -1;
template <typename OnBlock>
void walkTrackBlocks(EbmlScan& scan, const int64_t from, const int64_t segmentEnd, int maxClusters, const int64_t track,
                     OnBlock onBlock, MatroskaDemuxer::AheadWalk* place = nullptr)
{
    scan.pos = from;
    bool resume = place != nullptr && place->child >= 0;
    while (resume || scan.pos < segmentEnd)
    {
        uint32_t id = kIdCluster;
        int64_t size = 0, body = 0;
        bool openCluster = false;
        int64_t elementEnd = 0;
        uint64_t clusterTime = 0;
        if (resume)
        {
            scan.pos = place->child;
            openCluster = place->openCluster;
            elementEnd = place->clusterEnd;
            clusterTime = place->clusterTime;
            maxClusters = place->clustersLeft;
            resume = false;
        }
        else
        {
            if (!scan.readElement(id, size, body))
                return;
            openCluster = id == kIdCluster && scan.sizeUnknown;
            if ((!openCluster && size > segmentEnd - body) || (id == kIdCluster && maxClusters-- <= 0))
                return;
            elementEnd = openCluster ? segmentEnd : body + size;
        }
        // where a walk with `place` goes on: after the block it stopped at
        const auto stopHere = [&](const int64_t childEnd)
        {
            if (place == nullptr)
                return;
            place->child = childEnd;
            place->clusterEnd = elementEnd;
            place->clusterTime = clusterTime;
            place->openCluster = openCluster;
            place->clustersLeft = maxClusters;
        };
        while (id == kIdCluster && scan.pos < elementEnd)
        {
            const int64_t childAt = scan.pos;
            uint32_t child = 0;
            int64_t childSize = 0, childBody = 0;
            if (!scan.readElement(child, childSize, childBody))
                return;
            if (openCluster && endsCluster(child))
            {
                scan.pos = childAt;
                break;
            }
            if (childSize > elementEnd - childBody)
                return;
            const int64_t childEnd = childBody + childSize;
            int64_t blockAt = child == kIdSimpleBlock ? childBody : -1;
            int64_t blockEnd = childEnd;
            int64_t duration = -1;
            bool key = true;  // a BlockGroup without a ReferenceBlock is a keyframe
            if (child == kIdTimestamp && !scan.readUInt(childBody, childSize, clusterTime))
                return;
            while (child == kIdBlockGroup && scan.pos < childEnd)
            {
                uint32_t field = 0;
                int64_t fieldSize = 0, fieldBody = 0;
                uint64_t value = 0;
                if (!scan.readElement(field, fieldSize, fieldBody))
                    return;
                if (field == kIdBlock)
                {
                    blockAt = fieldBody;
                    blockEnd = fieldBody + fieldSize;
                }
                else if (field == kIdBlockDuration && scan.readUInt(fieldBody, fieldSize, value))
                    duration = value == UINT32_MAX ? duration : static_cast<int64_t>(value);
                else if (field == kIdReferenceBlock)
                    key = false;
                scan.pos = fieldBody + fieldSize;
            }
            if (blockAt >= 0)
            {
                // The block's own header: track number, timestamp against the cluster's, flags, lace count.
                int64_t blockTrack = 0;
                int width = 0;
                uint8_t head[4] = {0};
                scan.pos = blockAt;
                if (!scan.readNumber(blockTrack, false, width))
                    return;
                if (blockTrack == track || track == ANY_TRACK)
                {
                    scan.blockTrack = blockTrack;
                    scan.f.seek(scan.pos);
                    if (scan.f.read(head, 4) < 3)
                        return;
                    const auto relative = static_cast<int16_t>(head[0] << 8 | head[1]);
                    if (child == kIdSimpleBlock)
                        key = (head[2] & 0x80) != 0;
                    const bool laced = (head[2] & 0x06) != 0;
                    const int laces = laced ? head[3] + 1 : 1;
                    const int64_t blockTime = static_cast<int64_t>(clusterTime) + relative;
                    scan.blockDataAt = scan.pos + 3;
                    scan.blockEnd = blockEnd;
                    if constexpr (std::is_invocable_v<OnBlock, int64_t, int64_t, bool, int, int64_t, int64_t>)
                    {
                        // The frame follows the 2 byte timestamp and the flags, from where the walk stands.
                        const int64_t frameAt = laced ? -1 : scan.pos + 3;
                        if (!onBlock(blockTime, duration, key, laces, frameAt, laced ? 0 : blockEnd - frameAt))
                        {
                            stopHere(childEnd);
                            return;
                        }
                    }
                    else if (!onBlock(blockTime, duration, key, laces))
                    {
                        stopHere(childEnd);
                        return;
                    }
                }
            }
            scan.pos = childEnd;
        }
        if (!openCluster)
            scan.pos = elementEnd;
    }
}

// The first block of each of the tracks `wanted` from the cluster at `from` up to `end`, in one walk for all of them,
// which ends where each has one: what a walk for each track alone finds there.
std::map<int64_t, int64_t> firstBlocks(EbmlScan& scan, const int64_t from, const int64_t end,
                                       const std::set<int64_t>& wanted)
{
    std::map<int64_t, int64_t> out;
    walkTrackBlocks(scan, from, end, INT_MAX, ANY_TRACK,
                    [&](const int64_t t, int64_t, bool, int)
                    {
                        if (wanted.count(scan.blockTrack) > 0)
                            out.emplace(scan.blockTrack, t);
                        return out.size() < wanted.size();
                    });
    return out;
}
}  // namespace

// The time of the next block of a track after the time given, in the units of the block times, from the cluster being
// read and a few after it; -1 where none is found there
int64_t MatroskaDemuxer::nextBlockAt(const int64_t trackNumber, const int64_t after)
{
    static constexpr int AHEAD_CLUSTERS = 8;
    if (m_sourceName.empty())
        return -1;
    if (!m_aheadFile || m_aheadName != m_sourceName)
    {
        m_aheadFile = std::make_unique<File>();
        if (!m_aheadFile->open(m_sourceName.c_str(), File::ofRead))
        {
            m_aheadFile.reset();
            return -1;
        }
        m_aheadName = m_sourceName;
        int64_t size = 0;
        m_aheadFile->size(&size);
        m_aheadEnd = size;
        m_aheadWalks.clear();
    }
    // ** THE LOOK AHEAD GOES ON FROM WHERE IT STOPPED. ** Each cue walked the block headers from the start of its
    // cluster again, so the cues of one cluster cost the square of their number: 20,000 cues of 25 bytes each in one
    // cluster were 200 million block headers, read with a seek each. The next cue asks for the block after the one
    // found for it, at a later time, in the same clusters: the walk now goes on after that block (AheadWalk). The
    // blocks before it are all at or before the time asked for before, so they are none of the answer, and the answer
    // is the same block as a walk from the start of the cluster gives. Any other question walks from the start again.
    AheadWalk& walk = m_aheadWalks[trackNumber];
    const bool sameWalk = walk.cluster == m_clusterPos && after >= walk.after;
    if (sameWalk && (walk.next > after || walk.child < 0))
    {
        walk.after = after;
        return walk.next;  // the block found before is still the first after the time; or there is none
    }
    if (!sameWalk)
    {
        walk = AheadWalk();
        walk.cluster = m_clusterPos;
    }
    walk.after = after;
    EbmlScan scan(*m_aheadFile);
    int64_t next = -1;
    walkTrackBlocks(
        scan, m_clusterPos, m_aheadEnd, AHEAD_CLUSTERS, trackNumber,
        [&](const int64_t t, int64_t, bool, int)
        {
            if (t <= after)
                return true;
            next = t;
            return false;
        },
        &walk);
    if (next < 0)
        walk.child = -1;
    walk.next = next;
    return next;
}

MatroskaDemuxer::TrackStart& MatroskaDemuxer::trackStart(const MatroskaTrack* track)
{
    const auto found = m_trackStart.find(track->num);
    if (found != m_trackStart.end())
        return found->second;
    TrackStart& start = m_trackStart[track->num];
    start.at = m_clusterPos;
    return start;
}

// The file that holds a place in the bytes read, and the place in it: the files of a join follow each other in the
// bytes read, each from its start; one file may hold more than one Segment. False where the files cannot be read.
bool MatroskaDemuxer::fileAt(const int64_t at, std::string& file, int64_t& from)
{
    if (at < 0)
        return false;
    if (m_joinFiles.size() <= 1)
    {
        file = m_sourceName;
        from = at;
        return !file.empty();
    }
    if (m_joinFileSizes.empty())  // once: the join's files are read whole and in order
        for (const std::string& name : m_joinFiles)
        {
            File f;
            int64_t size = 0;
            m_joinFileSizes.push_back(f.open(name.c_str(), File::ofRead) && f.size(&size) ? size : -1);
        }
    int64_t start = 0;
    for (size_t i = 0; i < m_joinFiles.size() && m_joinFileSizes[i] >= 0; i++)
    {
        if (at < start + m_joinFileSizes[i])
        {
            file = m_joinFiles[i];
            from = at - start;
            return true;
        }
        start += m_joinFileSizes[i];
    }
    return false;
}

// The first blocks of an AAC, Opus or Vorbis track, read ahead from the cluster of its first block (walkTrackBlocks,
// at most AHEAD_CLUSTERS clusters and AHEAD_BYTES of frames), each by its first frame and its verdict (soundFrameFits):
// count blocks of an AAC track, of any other up to LEAD_BLOCKS verdicts, which is all the zone uses; empty where they
// cannot be read.
std::vector<MatroskaDemuxer::AheadBlock> MatroskaDemuxer::blocksAhead(const MatroskaTrack* track,
                                                                      const TrackStart& start, const size_t count)
{
    static constexpr int AHEAD_CLUSTERS = 64;
    static constexpr int64_t AHEAD_BYTES = 1 << 22;  // of frames read; far more than the frames of 48 sound blocks
    std::vector<AheadBlock> blocks;
    std::string name;
    int64_t from = 0;
    File file;
    int64_t fileSize = 0;
    if (!fileAt(start.at, name, from) || !file.open(name.c_str(), File::ofRead) || !file.size(&fileSize))
        return blocks;
    const auto* aac = dynamic_cast<const ParsedAACTrackData*>(track->parsed_priv_data);
    const bool vorbis = track->codec_id != nullptr && strcmp(track->codec_id, kCodecA_VORBIS) == 0;
    int64_t budget = AHEAD_BYTES;
    // an Opus packet holds at most 48 frames of 1275 bytes a stream, with their lengths; padding may make it longer:
    // such a block is taken as none of the track here, which at most keeps the zone from leaving out a block before it
    // (a block that does not fit after the run makes no zone)
    const auto* opus = dynamic_cast<const ParsedOpusTrackData*>(track->parsed_priv_data);
    const int64_t largestOpus = INT64_C(62000) * (track->codec_priv_size >= 21 && track->codec_priv[18] != 0
                                                      ? (std::max)(1, static_cast<int>(track->codec_priv[19]))
                                                      : 1);
    // the zone needs LEAD_BLOCKS verdicts; only an AAC track's evidence looks further
    const size_t wanted = aac != nullptr ? count : (std::min)(count, static_cast<size_t>(LEAD_BLOCKS));
    size_t counted = 0;
    std::vector<uint8_t> frame;
    bool readable = true;
    EbmlScan scan(file);
    walkTrackBlocks(scan, from, fileSize, AHEAD_CLUSTERS, track->num,
                    [&](const int64_t blockTime, int64_t, bool, const int laces, int64_t, int64_t)
                    {
                        // the first frame: after the lace header of a laced block
                        int64_t at = scan.blockDataAt;
                        int64_t bytes = scan.blockEnd - at;
                        uint8_t flags = 0;
                        file.seek(at - 1);
                        if (file.read(&flags, 1) != 1)
                        {
                            readable = false;
                            return false;
                        }
                        // laced, one frame: the frame after the count of frames, and in EBML lacing after a size
                        // that is exactly the bytes after it, as the reading takes it (oneFrameLaceSize)
                        if (laces == 1 && (flags & 0x06) != 0)
                        {
                            at++;
                            bytes--;
                            uint8_t head[8] = {0};
                            if ((flags & 0x06) == 0x06 && bytes > 0 && bytes <= INT_MAX)
                            {
                                file.seek(at);
                                const int got = file.read(head, static_cast<uint32_t>((std::min)(bytes, int64_t{8})));
                                // a size of n bytes is read from the n bytes it has; the rest of the frame is not
                                // needed for it. Of a block the file ends inside, the bytes it has, as the reading
                                // holds them.
                                uint64_t num = 0;
                                const int n = got > 0 ? readVarUint(head, got, &num) : -1;
                                const int64_t have = (std::min)(bytes, fileSize - at);
                                if (n > 0 && num == static_cast<uint64_t>(have - n))
                                {
                                    at += n;
                                    bytes -= n;
                                }
                            }
                        }
                        if (laces > 1)
                        {
                            uint8_t head[1 + 8 * 32] = {0};
                            file.seek(at - 1);
                            const int got = file.read(head, sizeof(head));
                            const int lacing = got > 0 ? (head[0] >> 1) & 3 : 0;
                            int pos = 2;  // after the flags and the count of frames
                            int64_t first = 0;
                            if (lacing == 1)  // Xiph: each size in bytes of 255 and a last one
                            {
                                for (int i = 0; i < laces - 1 && pos < got; i++)
                                {
                                    int64_t laceSize = 0;
                                    while (pos < got && head[pos] == 255) laceSize += head[pos++];
                                    if (pos < got)
                                        laceSize += head[pos++];
                                    if (i == 0)
                                        first = laceSize;
                                }
                            }
                            else if (lacing == 3)  // EBML: the first size, then the differences
                            {
                                for (int i = 0; i < laces - 1 && pos < got; i++)
                                {
                                    int width = 1;
                                    while (width <= 8 && !(head[pos] & (0x80 >> (width - 1)))) width++;
                                    if (width > 8 || pos + width > got)
                                    {
                                        pos = got;
                                        break;
                                    }
                                    int64_t value = head[pos] & (0xFF >> width);
                                    for (int k = 1; k < width; k++) value = value << 8 | head[pos + k];
                                    if (i == 0)
                                        first = value;
                                    pos += width;
                                }
                            }
                            else if (lacing == 2)  // fixed: the frames share the bytes evenly, else damaged
                                first = (scan.blockEnd - at - 1) % laces == 0 ? (scan.blockEnd - at - 1) / laces : 0;
                            if (got <= 0 || pos >= got || first <= 0)
                            {
                                readable = false;
                                return false;
                            }
                            at += pos - 1;
                            bytes = (std::min)(first, scan.blockEnd - at);
                        }
                        if (bytes <= 0)
                        {
                            readable = false;
                            return false;
                        }
                        AheadBlock block;
                        block.ticks = blockTime;
                        block.laces = laces;
                        // a Vorbis packet is told by its first byte
                        const int64_t need = vorbis ? 1 : bytes;
                        if (aac != nullptr && (bytes > INT_MAX || aac->cannotBeFrame(static_cast<int>(bytes))))
                        {
                            block.fit = aac->framesChecked() ? 0 : -1;  // as frameFits answers for any such size
                            block.oversized = true;
                        }
                        else if (opus != nullptr && bytes > largestOpus)
                            block.fit = 0;  // larger than any packet of the track: not read (the reading checks it)
                        else if (need > budget)
                        {
                            readable = false;
                            return false;
                        }
                        else
                        {
                            budget -= need;
                            frame.resize(static_cast<size_t>(need));
                            file.seek(at);
                            if (file.read(frame.data(), static_cast<uint32_t>(need)) != need)
                            {
                                readable = false;
                                return false;
                            }
                            block.fit = soundFrameFits(track, frame.data(), static_cast<int>(need), -1);
                        }
                        blocks.push_back(block);
                        if (block.fit >= 0)
                            counted++;
                        return blocks.size() < count && counted < wanted;
                    });
    if (!readable)
        blocks.clear();
    return blocks;
}

// How many of the first blocks of an AAC, Opus or Vorbis track come before the first run of FITTING_START blocks
// that fit, where that run starts after at most FITTING_START blocks and every one of the first LEAD_BLOCKS blocks
// after it fits: 0 where there is no such run, or where a block after it does not fit, or where the blocks cannot be
// read (blocksAhead). Blocks that are not checked are not counted, nor are the AAC blocks that blockFitsTrack leaves
// out before (blocks that cannot be frames, in a track of AAC frames), as when the blocks are read.
int MatroskaDemuxer::leadingBlocks(const MatroskaTrack* track, TrackStart& start)
{
    std::vector<int> fits;
    const auto blocks = blocksAhead(track, start, AAC_EVIDENCE_BLOCKS);
    const bool oversized = std::any_of(blocks.begin(), blocks.end(), [](const AheadBlock& b) { return b.oversized; });
    if (oversized && start.aac < 0)
        start.aac = holdsAacFrames(track, start) ? 1 : 0;
    for (const AheadBlock& block : blocks)
        if (block.fit >= 0 && !(block.oversized && start.aac > 0) && fits.size() < static_cast<size_t>(LEAD_BLOCKS))
            fits.push_back(block.fit);
    if (fits.size() < static_cast<size_t>(LEAD_BLOCKS))
        return 0;
    const auto fit = [](const int verdict) { return verdict == 1; };
    for (size_t k = 0; k <= static_cast<size_t>(FITTING_START); k++)
        if (std::all_of(fits.begin() + static_cast<std::ptrdiff_t>(k),
                        fits.begin() + static_cast<std::ptrdiff_t>(k + FITTING_START), fit))
            return std::all_of(fits.begin() + static_cast<std::ptrdiff_t>(k), fits.end(), fit) ? static_cast<int>(k)
                                                                                               : 0;
    return 0;
}

// Whether the first AAC_EVIDENCE_BLOCKS blocks of an AAC track hold a run of FITTING_START blocks whose first frames
// can be AAC (frameFits, or not checked), each the time of the frames of the one before after it, from the
// AudioSpecificConfig, and each one all their frames after the first: a track of AAC frames, among them blocks of
// another track. The blocks of another track between them are stepped over: a block that cannot be a frame (frameFits
// 0, cannotBeFrame), and one that does not come at that time. The blocks of a picture or of other sound under the name
// hardly ever follow each other by the time of an AAC frame.
bool MatroskaDemuxer::holdsAacFrames(const MatroskaTrack* track, const TrackStart& start)
{
    const auto* aac = dynamic_cast<const ParsedAACTrackData*>(track->parsed_priv_data);
    const double tickNs = static_cast<double>(m_timestampScale) * (track->timestampScale > 0 ? track->timestampScale : 1.0);
    if (aac == nullptr || aac->frameNs() <= 0 || tickNs <= 0)
        return false;
    // a writer that rounds the times to the millisecond (or to its own clock) puts a frame up to that far off
    const double slackNs = (std::max)(tickNs, 1e6);
    const auto frameNs = static_cast<double>(aac->frameNs());
    std::vector<AheadBlock> blocks = blocksAhead(track, start, AAC_EVIDENCE_BLOCKS);
    blocks.erase(
        std::remove_if(blocks.begin(), blocks.end(), [](const AheadBlock& b) { return b.oversized || b.fit == 0; }),
        blocks.end());
    const auto apart = [tickNs](const AheadBlock& from, const AheadBlock& to)
    { return (static_cast<double>(to.ticks) - static_cast<double>(from.ticks)) * tickNs; };
    for (size_t first = 0; first < blocks.size(); first++)
    {
        size_t last = first;
        int run = 1;
        double frames = blocks[first].laces;
        for (size_t i = first + 1; i < blocks.size() && run < FITTING_START; i++)
            if (std::abs(apart(blocks[last], blocks[i]) - blocks[last].laces * frameNs) <= slackNs &&
                std::abs(apart(blocks[first], blocks[i]) - frames * frameNs) <= 2 * slackNs)
            {
                frames += blocks[i].laces;
                last = i;
                run++;
            }
        if (run >= FITTING_START)
            return true;
    }
    return false;
}

// Find the attachments WITHOUT reading the media.
//
// This runs on every Matroska file that is opened, so what it costs is what every file costs
// before its track list appears. It used to walk the top level from front to back, stepping over
// each cluster by its declared size. That is correct, and on a long file it is thousands of seeks:
// a file of tens of gigabytes holds thousands of clusters, so tens of thousands of seeks and reads to answer a question
// the format already answers. On a local SSD that is under a second. On an external or network
// drive it is minutes, and it looks like the program has hung.
//
// The SeekHead at the front of the segment says where the top level elements are, and this muxer
// writes one deliberately so that what follows the clusters can be found (see writeFrontSeekHead).
// Most muxers write one too. So read the index and go straight there.
//
// If a SeekHead exists and does not mention attachments, the file has none: an index that lists
// Info, Tracks and Cues but no Attachments is not silent about them, it is saying there are none.
// Only a file with no SeekHead at all falls back to the old walk.
// Where a top-level element of the segment starts: in the head of the segment, before the first cluster, or where a
// SeekHead there says it is, following one SeekHead that points to another. False when the file does not say. RFC 9559
// (6.1) lets the Chapters, Tags and Tracks follow the clusters as long as a SeekHead before them says so; a chapter
// editor puts the Chapters there when the head has no room for them.
static bool findTopLevelElement(EbmlScan& scan, const int64_t fileSize, const uint32_t wanted, int64_t& bodyPos,
                                int64_t& size, int64_t* segmentDataOut = nullptr)
{
    const auto readUInt = [&](const int64_t at, const int64_t width, uint64_t& out) -> bool
    {
        if (width <= 0 || width > 8)
            return false;
        uint8_t buf[8] = {0};
        scan.f.seek(at);
        if (scan.f.read(buf, static_cast<uint32_t>(width)) != static_cast<int>(width))
            return false;
        out = 0;
        for (int i = 0; i < static_cast<int>(width); ++i) out = (out << 8) | buf[i];
        return true;
    };
    // The positions one SeekHead gives for the wanted element and for a further SeekHead, 0 where it names neither.
    const auto readSeekHead = [&](const int64_t body, const int64_t len, int64_t& wantedAt, int64_t& nextSeekHead)
    {
        const int64_t end = body + len;
        scan.pos = body;
        while (scan.pos < end)
        {
            uint32_t id = 0;
            int64_t sz = 0, b = 0;
            if (!scan.readElement(id, sz, b))
                break;
            if (id == kIdSeek)
            {
                uint64_t seekId = 0, seekPos = 0;
                bool haveId = false, havePos = false;
                scan.pos = b;
                while (scan.pos < b + sz)
                {
                    uint32_t eid = 0;
                    int64_t esz = 0, eb = 0;
                    if (!scan.readElement(eid, esz, eb))
                        break;
                    if (eid == kIdSeekID)
                        haveId = readUInt(eb, esz, seekId);
                    else if (eid == kIdSeekPosition)
                        havePos = readUInt(eb, esz, seekPos);
                    scan.pos = eb + esz;
                }
                if (haveId && havePos && seekId == wanted && wantedAt == 0)
                    wantedAt = static_cast<int64_t>(seekPos);
                else if (haveId && havePos && seekId == kIdSeekHead)
                    nextSeekHead = static_cast<int64_t>(seekPos);
            }
            scan.pos = b + sz;
        }
    };

    int64_t segmentData = -1;
    int64_t segmentEnd = fileSize;
    scan.pos = 0;
    while (scan.pos < fileSize)
    {
        uint32_t id = 0;
        int64_t len = 0, body = 0;
        if (!scan.readElement(id, len, body))
            return false;
        if (id == kIdSegment)
        {
            segmentData = body;
            segmentEnd = (len > 0 && body + len <= fileSize) ? body + len : fileSize;
            break;
        }
        scan.pos = body + len;
    }
    if (segmentData < 0)
        return false;
    if (segmentDataOut)
        *segmentDataOut = segmentData;

    int64_t wantedAt = 0;
    int64_t nextSeekHead = 0;
    scan.pos = segmentData;
    while (scan.pos < segmentEnd)
    {
        uint32_t id = 0;
        int64_t len = 0, body = 0;
        if (!scan.readElement(id, len, body) || id == kIdCluster)
            break;
        if (id == wanted)
        {
            bodyPos = body;
            size = len;
            return true;
        }
        if (id == kIdSeekHead)
        {
            const int64_t resume = body + len;
            readSeekHead(body, len, wantedAt, nextSeekHead);
            scan.pos = resume;
            continue;
        }
        scan.pos = body + len;
    }
    if (wantedAt == 0 && nextSeekHead > 0)
    {
        scan.pos = segmentData + nextSeekHead;
        uint32_t id = 0;
        int64_t len = 0, body = 0;
        if (scan.readElement(id, len, body) && id == kIdSeekHead)
        {
            int64_t ignored = 0;
            readSeekHead(body, len, wantedAt, ignored);
        }
    }
    if (wantedAt == 0)
        return false;
    scan.pos = segmentData + wantedAt;
    uint32_t id = 0;
    return scan.readElement(id, size, bodyPos) && id == wanted && bodyPos + size <= fileSize;
}

// Every top-level element of one ID in the segment, in file order, as the position and size of its body: each one in
// the head of the segment, before the first cluster, and each one a SeekHead there names, or, when they name none, the
// further SeekHead one of them points to (as findTopLevelElement). For the Tags, which RFC 9559 lets occur more than
// once (no maxOccurs, unlike Info, Tracks, Chapters, Cues and Attachments), before and after the clusters (6.8 lets
// them follow the Attachments): findTopLevelElement gives only the first. The file may be damaged, so an entry is
// taken only where an element of that ID starts and ends inside the file and does not overlap one already taken, each
// place once, and at most 64 of them.
static std::vector<std::pair<int64_t, int64_t>> findTopLevelElements(EbmlScan& scan, const int64_t fileSize,
                                                                     const uint32_t wanted)
{
    std::vector<std::pair<int64_t, int64_t>> out;
    int64_t segmentData = -1;
    int64_t segmentEnd = fileSize;
    scan.pos = 0;
    while (scan.pos < fileSize)
    {
        uint32_t id = 0;
        int64_t len = 0, body = 0;
        if (!scan.readElement(id, len, body))
            return out;
        if (id == kIdSegment)
        {
            segmentData = body;
            segmentEnd = (len > 0 && body + len <= fileSize) ? body + len : fileSize;
            break;
        }
        scan.pos = body + len;
    }
    if (segmentData < 0)
        return out;

    std::vector<int64_t> starts;  // where an element of the wanted ID may start, from the start of the file
    int64_t nextSeekHead = 0;
    // The places one SeekHead names for the wanted element, and a further SeekHead if it names one
    const auto readSeekHead = [&](const int64_t body, const int64_t len, int64_t& further)
    {
        scan.pos = body;
        while (scan.pos < body + len)
        {
            uint32_t id = 0;
            int64_t sz = 0, b = 0;
            if (!scan.readElement(id, sz, b))
                break;
            uint64_t seekId = 0, seekPos = 0;
            bool haveId = false, havePos = false;
            while (id == kIdSeek && scan.pos < b + sz)
            {
                uint32_t eid = 0;
                int64_t esz = 0, eb = 0;
                if (!scan.readElement(eid, esz, eb))
                    break;
                if (eid == kIdSeekID)
                    haveId = esz > 0 && scan.readUInt(eb, esz, seekId);
                else if (eid == kIdSeekPosition)
                    havePos = esz > 0 && scan.readUInt(eb, esz, seekPos);
                scan.pos = eb + esz;
            }
            if (haveId && havePos && seekPos > 0 && seekPos < static_cast<uint64_t>(segmentEnd - segmentData))
            {
                if (seekId == wanted)
                    starts.push_back(segmentData + static_cast<int64_t>(seekPos));
                else if (seekId == kIdSeekHead)
                    further = static_cast<int64_t>(seekPos);
            }
            scan.pos = b + sz;
        }
    };
    scan.pos = segmentData;
    while (scan.pos < segmentEnd)
    {
        const int64_t start = scan.pos;
        uint32_t id = 0;
        int64_t len = 0, body = 0;
        if (!scan.readElement(id, len, body) || id == kIdCluster)
            break;
        if (id == wanted)
            starts.push_back(start);
        else if (id == kIdSeekHead)
            readSeekHead(body, len, nextSeekHead);
        scan.pos = body + len;
    }
    if (starts.empty() && nextSeekHead > 0)
    {
        scan.pos = segmentData + nextSeekHead;
        uint32_t id = 0;
        int64_t len = 0, body = 0;
        int64_t ignored = 0;
        if (scan.readElement(id, len, body) && id == kIdSeekHead)
            readSeekHead(body, len, ignored);
    }

    std::sort(starts.begin(), starts.end());
    int64_t takenEnd = 0;
    for (const int64_t start : starts)
    {
        if (start < takenEnd || out.size() >= 64)
            continue;  // the same place again (in the head and in the SeekHead), or inside one already taken
        scan.pos = start;
        uint32_t id = 0;
        int64_t len = 0, body = 0;
        if (!scan.readElement(id, len, body) || id != wanted || len < 0 || body + len > fileSize)
            continue;
        out.emplace_back(body, len);
        takenEnd = body + len;
    }
    return out;
}

// RFC 9559 (6.1) lets the Tracks follow the clusters when a SeekHead before them says where they are, and a muxer
// writes them there when the codec data did not fit the room it kept for them in the head. The header was read
// up to the first cluster only, so such a file had no tracks at all: the listing showed none, and a mux of its track
// wrote an empty output and called it successful. The Tracks element is found through the SeekHead now and read from
// memory, as if the reader stood there, and the reader then goes on at the first cluster where it was.
// The same for the Info element, which a header editor moves behind the clusters when an edited title no longer fits:
// the file had no duration and no title, and its TimestampScale was taken as the default.
void MatroskaDemuxer::readAfterClusters(const uint32_t wanted)
{
    File f;
    if (!f.open(m_sourceName.c_str(), File::ofRead))
        return;
    const int64_t fileSize = f.size();
    EbmlScan scan(f);
    int64_t body = 0, size = 0;
    if (!findTopLevelElement(scan, fileSize, wanted, body, size) || size <= 0 || size > (16 << 20))
        return;
    std::vector<uint8_t> data(static_cast<size_t>(size));
    f.seek(body);
    if (f.read(data.data(), static_cast<uint32_t>(size)) != static_cast<int>(size))
        return;

    uint8_t* const savedCur = m_curPos;
    uint8_t* const savedEnd = m_bufEnd;
    const int64_t savedProcessed = m_processedBytes;
    const bool savedEof = m_isEOF;
    const int savedLevels = m_levelCount;
    const int savedLevelUp = m_levelsUp;
    const int savedPeek = m_peekedId;
    m_curPos = data.data();
    m_bufEnd = data.data() + size;
    m_processedBytes = body;  // file offsets, so the levels around it still hold
    m_memoryOnly = true;
    m_peekedId = 0;
    m_levelsUp = 0;
    if (m_levelCount < kMaxElementDepth)
    {
        ElementLevel* level = &levels[m_levelCount++];
        level->start = body;
        level->length = size;
        level->unknownSize = false;
        if (wanted == kIdInfo)
        {
            readInfo();
            m_infoRead = true;
        }
        else
            readTracks();
    }
    m_memoryOnly = false;
    m_curPos = savedCur;
    m_bufEnd = savedEnd;
    m_processedBytes = savedProcessed;
    m_isEOF = savedEof;
    m_levelCount = savedLevels;
    m_levelsUp = savedLevelUp;
    m_peekedId = savedPeek;
    // Said once per file (sayOnce): with a Matroska output the file is opened once for each track, and the line came
    // once for each.
    if (wanted == kIdInfo ? m_infoRead : num_tracks > 0)
        sayOnce(std::string("Matroska: the ") + (wanted == kIdInfo ? "segment information" : "track list") +
                " of " + m_sourceName + " follows the clusters, and is read there.");
}

// The chapters of a Matroska file, read wherever the Chapters element is. They used to be read only while the header
// was walked, which stops at the first cluster, so chapters after the clusters were lost. And of what was read:
//   - the FIRST edition was taken, where RFC 9559 (20.1.2) makes the first one marked EditionFlagDefault the one to use
//   - a hidden chapter was taken as a visible one (20.2.5: each chapter's own flag says, nested ones included)
//   - a nested chapter was dropped (20.2.3)
//   - of a chapter's names in several languages the LAST was kept. Now the first is the title, and all are kept
// --------------------------- the play timeline: ordered editions and linked segments ---------------------------
//
// An edition with EditionFlagOrdered set is a timeline of its own: its chapters are played one after the other, each
// from its ChapterTimeStart to its ChapterTimeEnd, and a chapter with a ChapterSegmentUUID takes that stretch from
// another segment, a file of its own in the same folder (RFC 9559, 17.2 and 20.1.3). A player plays the default
// edition that way. A Matroska input was read from start to end whatever its edition said, so a file whose ordered
// edition plays 0 to 2 s and 5 to 8 s came out ten seconds long, and the parts kept in other files were not there.
//
// The parts are read as a join of the files they come from, a file as often as the timeline uses it, and the
// demuxer keeps each part's stretch only (MatroskaDemuxer::keepBlock). A stretch cannot start or end anywhere: the
// video can only be cut before a key frame. Each end of a part is moved to the key frame of the file's first video
// track that is nearest to it, and every other track is cut at the same times, so the tracks stay together.
namespace
{
constexpr uint32_t kIdPrevUUID = 0x3CB923;
constexpr uint32_t kIdNextUUID = 0x3EB923;
constexpr uint16_t kIdChapterFlagEnabledLocal = 0x4598;
constexpr uint16_t kIdChapterSegmentUUID = 0x6E67;
constexpr uint16_t kIdChapterSegmentEditionUID = 0x6EBC;

struct SegmentFacts
{
    struct Atom
    {
        int64_t start = -1;
        int64_t end = -1;
        bool enabled = true;
        std::string segmentUuid;
        uint64_t segmentEdition = 0;
        std::string name;
    };
    struct Edition
    {
        uint64_t uid = 0;
        bool isDefault = false;
        bool ordered = false;
        std::vector<Atom> atoms;  // the top-level chapters, in their order
    };
    std::string uuid, prevUuid, nextUuid;  // 16 bytes each, empty where the file has none
    uint64_t timestampScale = 1000000;
    int64_t durationNs = -1;
    int64_t videoTrack = -1;
    int64_t segmentData = -1, segmentEnd = 0, firstCluster = -1;
    std::vector<Edition> editions;

    [[nodiscard]] const Edition* defaultEdition() const
    {
        for (const Edition& e : editions)
            if (e.isDefault)
                return &e;
        return editions.empty() ? nullptr : &editions.front();
    }
    [[nodiscard]] const Edition* edition(const uint64_t uid) const
    {
        for (const Edition& e : editions)
            if (e.uid == uid)
                return &e;
        return nullptr;
    }
};

// What the timeline needs of one file, read from its head without the media.
bool readSegmentFacts(const std::string& path, SegmentFacts& facts)
{
    File f;
    if (!f.open(path.c_str(), File::ofRead))
        return false;
    const int64_t fileSize = f.size();
    EbmlScan scan(f);
    const auto children = [&](const int64_t at, const int64_t len)
    {
        std::vector<std::tuple<uint32_t, int64_t, int64_t>> out;
        scan.pos = at;
        while (scan.pos < at + len)
        {
            uint32_t id = 0;
            int64_t size = 0, body = 0;
            if (!scan.readElement(id, size, body) || size > at + len - body)
                break;
            out.emplace_back(id, body, size);
            scan.pos = body + size;
        }
        return out;
    };
    // At most what a text element may hold (readTextElement): 1024 bytes cut the chapter name of an ordered edition or
    // a linked file, as the title was cut
    const auto bytes = [&](const int64_t at, const int64_t len)
    {
        std::string out(static_cast<size_t>((std::max)(int64_t{0}, (std::min)(len, int64_t{16} * 1024 * 1024))), '\0');
        scan.f.seek(at);
        if (!out.empty() && scan.f.read(out.data(), static_cast<uint32_t>(out.size())) != static_cast<int>(out.size()))
            out.clear();
        return out;
    };
    const auto uint = [&](const int64_t at, const int64_t len)
    {
        uint64_t v = 0;
        return scan.readUInt(at, len, v) ? v : 0;
    };

    int64_t body = 0, size = 0;
    if (findTopLevelElement(scan, fileSize, kIdInfo, body, size, &facts.segmentData))
        for (const auto& [id, b, len] : children(body, size))
        {
            if (id == kIdTimestampScale)
                facts.timestampScale = uint(b, len);
            else if (id == kIdDuration && (len == 4 || len == 8))
            {
                const std::string raw = bytes(b, len);
                if (raw.size() == static_cast<size_t>(len))
                {
                    uint64_t v = 0;
                    for (const char c : raw) v = v << 8 | static_cast<uint8_t>(c);
                    double d = 0;
                    if (len == 4)
                    {
                        const auto v32 = static_cast<uint32_t>(v);
                        float fl = 0;
                        memcpy(&fl, &v32, 4);
                        d = fl;
                    }
                    else
                        memcpy(&d, &v, 8);
                    facts.durationNs = static_cast<int64_t>(d * static_cast<double>(facts.timestampScale));
                }
            }
            else if (id == kIdSegmentUUID && len == 16)
                facts.uuid = bytes(b, len);
            else if (id == kIdPrevUUID && len == 16)
                facts.prevUuid = bytes(b, len);
            else if (id == kIdNextUUID && len == 16)
                facts.nextUuid = bytes(b, len);
        }
    if (facts.timestampScale == 0)
        facts.timestampScale = 1000000;
    if (findTopLevelElement(scan, fileSize, kIdTracks, body, size))
        for (const auto& [id, b, len] : children(body, size))
        {
            if (id != kIdTrackEntry || facts.videoTrack >= 0)
                continue;
            int64_t number = -1, type = 0;
            for (const auto& [tid, tb, tlen] : children(b, len))
            {
                if (tid == kIdTrackNumber)
                    number = static_cast<int64_t>(uint(tb, tlen));
                else if (tid == kIdTrackType)
                    type = static_cast<int64_t>(uint(tb, tlen));
            }
            if (type == 1)
                facts.videoTrack = number;
        }
    if (findTopLevelElement(scan, fileSize, kIdChapters, body, size))
        for (const auto& [id, b, len] : children(body, size))
        {
            if (id != kIdEditionEntry)
                continue;
            SegmentFacts::Edition edition;
            for (const auto& [eid, eb, elen] : children(b, len))
            {
                if (eid == kIdEditionUID)
                    edition.uid = uint(eb, elen);
                else if (eid == kIdEditionFlagDefault)
                    edition.isDefault = uint(eb, elen) != 0;
                else if (eid == kIdEditionFlagOrdered)
                    edition.ordered = uint(eb, elen) != 0;
                else if (eid == kIdChapterAtom)
                {
                    SegmentFacts::Atom atom;
                    for (const auto& [aid, ab, alen] : children(eb, elen))
                    {
                        if (aid == kIdChapterTimeStart)
                            atom.start = static_cast<int64_t>(uint(ab, alen));
                        else if (aid == kIdChapterTimeEnd)
                            atom.end = static_cast<int64_t>(uint(ab, alen));
                        else if (aid == kIdChapterFlagEnabledLocal)
                            atom.enabled = uint(ab, alen) != 0;
                        else if (aid == kIdChapterSegmentUUID && alen == 16)
                            atom.segmentUuid = bytes(ab, alen);
                        else if (aid == kIdChapterSegmentEditionUID)
                            atom.segmentEdition = uint(ab, alen);
                        else if (aid == kIdChapterDisplay && atom.name.empty())
                            for (const auto& [did, db, dlen] : children(ab, alen))
                                if (did == kIdChapString)
                                {
                                    atom.name = bytes(db, dlen);
                                    atom.name.resize(strlen(atom.name.c_str()));
                                }
                    }
                    edition.atoms.push_back(atom);
                }
            }
            facts.editions.push_back(edition);
        }

    // where the clusters begin, for the key frames
    facts.segmentData = -1;
    scan.pos = 0;
    while (scan.pos < fileSize)
    {
        uint32_t id = 0;
        int64_t len = 0, b = 0;
        if (!scan.readElement(id, len, b))
            break;
        if (id == kIdSegment)
        {
            facts.segmentData = b;
            facts.segmentEnd = (len > 0 && len <= fileSize - b) ? b + len : fileSize;
            break;
        }
        scan.pos = b + len;
    }
    if (facts.segmentData >= 0)
    {
        scan.pos = facts.segmentData;
        while (scan.pos < facts.segmentEnd)
        {
            const int64_t at = scan.pos;
            uint32_t id = 0;
            int64_t len = 0, b = 0;
            if (!scan.readElement(id, len, b))
                break;
            if (id == kIdCluster)
            {
                facts.firstCluster = at;
                break;
            }
            scan.pos = b + len;
        }
    }
    return true;
}

// The times of the key frames of a file's first video track, in nanoseconds, read from the block headers alone.
std::vector<int64_t> keyFrameTimesNs(const std::string& path, const SegmentFacts& facts)
{
    std::vector<int64_t> times;
    File f;
    if (facts.videoTrack < 0 || facts.firstCluster < 0 || !f.open(path.c_str(), File::ofRead))
        return times;
    EbmlScan scan(f);
    walkTrackBlocks(scan, facts.firstCluster, facts.segmentEnd, INT_MAX, facts.videoTrack,
                    [&](const int64_t time, int64_t, const bool key, int)
                    {
                        if (key)
                            times.push_back(time * static_cast<int64_t>(facts.timestampScale));
                        return true;
                    });
    std::sort(times.begin(), times.end());
    return times;
}

std::string hexUuid(const std::string& uuid)
{
    static const char* DIGITS = "0123456789abcdef";
    std::string out;
    for (const char c : uuid)
    {
        out += DIGITS[static_cast<uint8_t>(c) >> 4];
        out += DIGITS[static_cast<uint8_t>(c) & 0x0F];
    }
    return out;
}
}  // namespace

AbstractDemuxer::SourceEditions MatroskaDemuxer::getSourceEditions()
{
    SourceEditions out;
    SegmentFacts facts;
    if (readSegmentFacts(m_sourceName, facts))
    {
        out.segmentUid = facts.uuid;
        out.prevUid = facts.prevUuid;
        out.nextUid = facts.nextUuid;
    }
    File f;
    if (!f.open(m_sourceName.c_str(), File::ofRead))
        return out;
    const int64_t fileSize = f.size();
    EbmlScan scan(f);
    int64_t body = 0, size = 0;
    if (findTopLevelElement(scan, fileSize, kIdChapters, body, size) && size > 0 && size < (64 << 20))
    {
        out.chapters.resize(static_cast<size_t>(size));
        f.seek(body);
        if (f.read(out.chapters.data(), static_cast<uint32_t>(size)) != static_cast<int>(size))
            out.chapters.clear();
    }
    return out;
}

std::vector<MatroskaPlayPart> MatroskaDemuxer::playTimeline(const std::string& file, std::string& how)
{
    std::vector<MatroskaPlayPart> parts;
    SegmentFacts first;
    if (!readSegmentFacts(file, first))
        return parts;
    const SegmentFacts::Edition* edition = first.defaultEdition();
    const bool ordered = edition && edition->ordered && !edition->atoms.empty();
    // Hard linking (17.1): only from the first file of the chain, and an ordered edition takes precedence.
    const bool linked = !ordered && !first.nextUuid.empty() && first.prevUuid.empty();
    if (!ordered && !linked)
        return parts;

    // The other segments of the folder, by their SegmentUUID.
    std::map<std::string, std::string> byUuid;
    std::map<std::string, SegmentFacts> facts;
    facts[file] = first;
    std::string unread;  // why a file of the folder could not be read
    {
        std::string dir = extractFileDir(file);
        if (dir.empty())
            dir = ".";
        while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
        std::vector<std::string> names;
        for (const char* mask : {"*.mkv", "*.mka", "*.mks", "*.mk3d", "*.webm"}) findFiles(dir, mask, &names, true);
        failedReads::takeSkipped();  // (one of a look before this one says nothing of this folder)
        const readFiles::Pause others;
        for (const std::string& name : names)
        {
            SegmentFacts f;
            if (readSegmentFacts(name, f) && !f.uuid.empty())
            {
                byUuid.emplace(f.uuid, name);
                facts.emplace(name, f);
            }
        }
        if (!first.uuid.empty())
            byUuid[first.uuid] = file;
        unread = failedReads::takeSkipped();
    }
    // A segment that is not found may be the one whose file could not be read: the job then ends with that error
    const auto notFound = [&unread](const std::string& where)
    {
        if (unread.empty())
            return " that is not in " + where;
        failedReads::note(unread);
        return std::string(" that was not found, as a file of the folder could not be read");
    };

    std::ostringstream text;
    if (linked)
    {
        // The chain, by NextUUID, and where a file has none, by the file whose PrevUUID names it.
        std::set<std::string> seen;
        std::string current = file;
        while (!current.empty() && seen.insert(current).second)
        {
            parts.push_back({current, JoinRange()});
            const SegmentFacts& here = facts[current];
            std::string next;
            if (!here.nextUuid.empty())
            {
                const auto found = byUuid.find(here.nextUuid);
                if (found != byUuid.end())
                    next = found->second;
                else
                    LTRACE(LT_WARN, 2,
                           "Warning: " << current << " is linked to a next segment (" << hexUuid(here.nextUuid) << ")"
                                       << notFound("its folder") << ". The linked files are read up to it.");
            }
            else
                for (const auto& [name, f] : facts)
                    if (!here.uuid.empty() && f.prevUuid == here.uuid && name != current)
                        next = name;
            if (next.empty() && here.nextUuid.empty() && !unread.empty())
                LTRACE(LT_WARN, 2,
                       "Warning: a file of the folder could not be read ("
                           << unread << "). Where it follows " << current << ", it is missing from the linked files.");
            current = next;
        }
        if (parts.size() < 2)
            return {};
        text << "it is the first of " << parts.size() << " linked files, which are joined in their order";
        how = text.str();
        return parts;
    }

    // The ordered edition, a chapter from another segment as the chapter says, and a linked edition (17.2.2) as that
    // edition plays, one level deep.
    struct Wanted
    {
        std::string file;
        int64_t start, end;
        std::string name;
    };
    std::vector<Wanted> wanted;
    // ** AN ORDERED EDITION IS READ THROUGH AT MOST 4096 CHAPTERS. ** A chapter that plays an ordered edition of
    // another file is played as that edition, three levels deep, so two files whose chapters play each other's editions
    // gave the number of their chapters to the fourth power of parts: 100 chapters were 100 million. A film has a part
    // for each chapter, some tens; past 4096 chapters looked at, over all the editions it plays, the file is read as it
    // stands, as one without an ordered edition, and that is said.
    static constexpr size_t MAX_CHAPTERS = 4096;
    size_t looked = 0;
    bool tooMany = false;
    std::function<void(const std::string&, const SegmentFacts::Edition&, int)> expand =
        [&](const std::string& path, const SegmentFacts::Edition& ed, const int depth)
    {
        for (const SegmentFacts::Atom& atom : ed.atoms)
        {
            tooMany = tooMany || ++looked > MAX_CHAPTERS;
            if (tooMany)
                return;
            if (!atom.enabled)
                continue;
            std::string source = path;
            if (!atom.segmentUuid.empty() && atom.segmentUuid != facts[path].uuid)
            {
                const auto found = byUuid.find(atom.segmentUuid);
                if (found == byUuid.end())
                {
                    LTRACE(LT_WARN, 2,
                           "Warning: the chapter \"" << atom.name << "\" plays a segment (" << hexUuid(atom.segmentUuid)
                                                     << ")" << notFound("the folder of " + path)
                                                     << ", so it is left out.");
                    continue;
                }
                source = found->second;
                if (atom.segmentEdition != 0 && depth < 3)
                {
                    const SegmentFacts& linkedFacts = facts[source];
                    if (const SegmentFacts::Edition* linkedEdition = linkedFacts.edition(atom.segmentEdition))
                    {
                        if (linkedEdition->ordered)
                            expand(source, *linkedEdition, depth + 1);
                        else
                            wanted.push_back({source, 0, INT64_MAX, atom.name});
                        continue;
                    }
                }
            }
            if (atom.start < 0)
                continue;
            wanted.push_back({source, atom.start, atom.end > atom.start ? atom.end : INT64_MAX, atom.name});
        }
    };
    expand(file, *edition, 0);
    if (tooMany)
    {
        LTRACE(LT_WARN, 2,
               "Warning: the ordered edition of " << file << " plays more than " << MAX_CHAPTERS
                                                  << " chapters; the file is read as it stands, without its edition.");
        return {};
    }

    // Each end to the nearest key frame; the parts placed one after the other.
    std::map<std::string, std::vector<int64_t>> keys;
    const auto nearestKey = [&](const std::string& path, const int64_t t)
    {
        auto& times = keys[path];
        if (times.empty())
            times = keyFrameTimesNs(path, facts[path]);
        if (times.empty() || t == INT64_MAX)
            return t;
        const auto after = std::lower_bound(times.begin(), times.end(), t);
        if (after == times.begin())
            return *after;
        if (after == times.end())
        {
            // past the last key frame: the end of the file for an end, the last key frame for a start
            return t;
        }
        const int64_t before = *(after - 1);
        return t - before <= *after - t ? before : *after;
    };
    int64_t offset = 0;
    for (const Wanted& w : wanted)
    {
        const SegmentFacts& f = facts[w.file];
        int64_t start = nearestKey(w.file, w.start);
        int64_t end = nearestKey(w.file, w.end);
        if (f.durationNs > 0 && end >= f.durationNs)
            end = INT64_MAX;
        if (start == INT64_MAX || (end != INT64_MAX && end <= start))
            continue;
        const int64_t length = end != INT64_MAX ? end - start : (f.durationNs > start ? f.durationNs - start : 0);
        JoinRange range;
        range.startNs = start;
        range.endNs = end;
        range.offsetNs = offset;
        range.name = w.name;
        parts.push_back({w.file, range});
        offset += length;
    }
    if (parts.empty())
        return parts;
    std::set<std::string> files;
    for (const auto& p : parts) files.insert(p.file);
    text << "its default edition is ordered: " << parts.size() << (parts.size() == 1 ? " part" : " parts");
    if (files.size() > 1)
        text << " from " << files.size() << " files";
    text << ", " << floatToTime(static_cast<double>(offset) / 1e9) << " in all";
    how = text.str();
    return parts;
}

void MatroskaDemuxer::loadChapters(const std::string& fileName)
{
    File f;
    if (!f.open(fileName.c_str(), File::ofRead))
        return;
    const int64_t fileSize = f.size();
    EbmlScan scan(f);
    int64_t body = 0, size = 0;
    if (!findTopLevelElement(scan, fileSize, kIdChapters, body, size))
        return;

    const auto readUInt = [&](const int64_t at, const int64_t width) -> uint64_t
    {
        uint64_t out = 0;
        if (width <= 0 || width > 8)
            return 0;
        uint8_t buf[8] = {0};
        scan.f.seek(at);
        if (scan.f.read(buf, static_cast<uint32_t>(width)) != static_cast<int>(width))
            return 0;
        for (int i = 0; i < static_cast<int>(width); ++i) out = (out << 8) | buf[i];
        return out;
    };
    const auto readString = [&](const int64_t at, const int64_t width) -> std::string
    {
        if (width <= 0 || width > 64 * 1024)
            return {};
        std::vector<char> buf(static_cast<size_t>(width) + 1, 0);
        scan.f.seek(at);
        if (scan.f.read(buf.data(), static_cast<uint32_t>(width)) != static_cast<int>(width))
            return {};
        return std::string(buf.data());  // a string element may end in zero bytes
    };

    // The editions, and the one to use.
    int64_t chosenBody = -1, chosenSize = 0;
    int64_t firstBody = -1, firstSize = 0;
    scan.pos = body;
    while (scan.pos < body + size)
    {
        uint32_t id = 0;
        int64_t len = 0, b = 0;
        if (!scan.readElement(id, len, b))
            break;
        if (id == kIdEditionEntry)
        {
            if (firstBody < 0)
            {
                firstBody = b;
                firstSize = len;
            }
            bool isDefault = false;
            scan.pos = b;
            while (scan.pos < b + len)
            {
                uint32_t eid = 0;
                int64_t esz = 0, eb = 0;
                if (!scan.readElement(eid, esz, eb))
                    break;
                if (eid == kIdEditionFlagDefault)
                    isDefault = readUInt(eb, esz) != 0;
                scan.pos = eb + esz;
            }
            if (isDefault && chosenBody < 0)
            {
                chosenBody = b;
                chosenSize = len;
            }
        }
        scan.pos = b + len;
    }
    if (chosenBody < 0)
    {
        chosenBody = firstBody;
        chosenSize = firstSize;
    }
    if (chosenBody < 0)
        return;

    std::map<uint64_t, AVChapter> found;
    uint64_t noUid = 1ULL << 63;  // a key for a chapter without a ChapterUID, or with one already used
    // ** A NESTED CHAPTER LIES INSIDE THE ONE IT IS NESTED IN, AT MOST 64 LEVELS DEEP. ** A ChapterAtom in a
    // ChapterAtom was read with the size it states, and one level called the next: 25,000 levels of two bytes each
    // could run the stack out, and an atom whose size reached over the atoms after the one it is in read those again at
    // each level, twice as often for each level more. An atom is now read only as far as the one it is in reaches (the
    // rest of it is read at its own level, as before), and atoms nested deeper than 64 levels are left out, said once.
    // A chapter with sub-chapters is two or three levels.
    static constexpr int MAX_CHAPTER_DEPTH = 64;
    bool warnedDepth = false;
    // One ChapterAtom, and the ones nested in it.
    std::function<void(int64_t, int64_t, int)> readAtom =
        [&](const int64_t atomBody, const int64_t atomSize, const int depth)
    {
        if (depth > MAX_CHAPTER_DEPTH)
        {
            if (!warnedDepth)
                LTRACE(LT_WARN, 2,
                       "Warning: the chapters of " << fileName << " nest more than " << MAX_CHAPTER_DEPTH
                                                   << " levels deep; the deeper ones are left out.");
            warnedDepth = true;
            return;
        }
        uint64_t uid = 0;
        int64_t start = -1;
        int64_t end = -1;
        bool hidden = false;
        bool enabled = true;
        std::vector<AVChapter::Name> names;
        std::vector<std::pair<int64_t, int64_t>> nested;
        scan.pos = atomBody;
        while (scan.pos < atomBody + atomSize)
        {
            uint32_t id = 0;
            int64_t len = 0, b = 0;
            if (!scan.readElement(id, len, b))
                break;
            if (id == kIdChapterUID)
                uid = readUInt(b, len);
            else if (id == kIdChapterTimeStart)
                start = static_cast<int64_t>(readUInt(b, len));
            else if (id == kIdChapterTimeEnd)
                end = static_cast<int64_t>(readUInt(b, len));
            else if (id == kIdChapterFlagHidden)
                hidden = readUInt(b, len) != 0;
            else if (id == kIdChapterFlagEnabled)
                enabled = readUInt(b, len) != 0;
            else if (id == kIdChapterAtom)
                nested.emplace_back(b, (std::min)(len, atomBody + atomSize - b));
            else if (id == kIdChapterDisplay)
            {
                AVChapter::Name name;
                scan.pos = b;
                while (scan.pos < b + len)
                {
                    uint32_t did = 0;
                    int64_t dlen = 0, db = 0;
                    if (!scan.readElement(did, dlen, db))
                        break;
                    if (did == kIdChapString)
                    {
                        name.title = readString(db, dlen);
                        diagReport::addName(name.title, "chapter name");
                    }
                    else if (did == kIdChapLanguage && name.language.empty())
                        name.language = readString(db, dlen);  // the first of several: a title has one language
                    else if (did == kIdChapLanguageBCP47 && name.languageBCP47.empty())
                        name.languageBCP47 = readString(db, dlen);
                    scan.pos = db + dlen;
                }
                // As for a track, LanguageBCP47 rules where it is there (RFC 9559, 5.1.7.1.4.12).
                if (!name.languageBCP47.empty())
                    if (const std::string code = iso639FromBcp47(name.languageBCP47); !code.empty())
                        name.language = code;
                names.push_back(name);
            }
            scan.pos = b + len;
        }
        // A disabled chapter (ChapterFlagEnabled 0) is one a player skips, as it skips a
        // hidden one: it was taken as a chapter like any other, a mark on a disc and an enabled chapter in Matroska.
        if (start >= 0 && !hidden && enabled)
        {
            AVChapter chapter(start, names.empty() ? "" : names.front().title,
                              names.empty() ? "" : names.front().language);
            chapter.names = names;
            if (end > start)
                chapter.end = end;
            found[uid != 0 && found.find(uid) == found.end() ? uid : noUid++] = chapter;
        }
        for (const auto& [b, len] : nested) readAtom(b, len, depth + 1);
    };

    scan.pos = chosenBody;
    while (scan.pos < chosenBody + chosenSize)
    {
        uint32_t id = 0;
        int64_t len = 0, b = 0;
        if (!scan.readElement(id, len, b))
            break;
        if (id == kIdChapterAtom)
            readAtom(b, len, 1);
        scan.pos = b + len;
    }
    chapters = std::move(found);
}

// What a Matroska source says about a track beyond what the stream itself carries, for the outputs that can keep it:
// its flags, its colour description and mastering metadata, and the size to show it at. All of it was parsed and
// dropped, or not parsed, so a remux lost the forced flag of a subtitle, the HDR metadata that lives only in the
// container (common in files from other muxers), and a display aspect ratio given by the container. Read on a handle
// of its own, keyed by track number, as strings the muxers take or leave:
//   srcflags    forced=1,hearing=1,visual=1,descriptions=1,original=1,commentary=1,enabled=0 (the flags present,
//               with their value)
//   srccolour   m=,r=,t=,p=,cll=,fall= and rx= ry= gx= gy= bx= by= wx= wy= lmax= lmin= (the elements present)
//   srcdisplay  WIDTHxHEIGHT, when the file gives a display size: in pixels, or as a shape at the picture's height
// The first picture a VC-1 track in the Video for Windows mapping shows, as a time after its first block, in the file's
// units. Such a track holds its pictures in decode order and is timed as they are decoded: a B picture is shown at its
// own time, an I or P picture at the time of the next I or P picture, which a decoder waits for before it shows it. A
// file tsMuxeR writes has the I picture first and its sound with the picture shown first, a frame after that block, and
// the listing measured from the block: it gave the sound a delay of one frame, which the window wrote as timeshift=. 0
// for a track without B pictures, whose pictures are shown as they are decoded. False where the pictures are not read
// as VC-1 (a sequence header to read them with, rising times), and the track's start is then not known.
static bool vfwVc1FirstShown(EbmlScan& scan, const int64_t from, const int64_t segmentEnd, const MatroskaTrack* video,
                             int64_t& shown)
{
    static constexpr int PICTURES = 16;
    Vc1SequenceHeader sequence;
    uint8_t* priv = video->codec_priv;
    if (!priv || video->codec_priv_size < 8)
        return false;
    // The sequence header after the bitmap header, whose height and plane count can read as a start code too.
    uint8_t* privEnd = priv + video->codec_priv_size;
    uint8_t* seq = Vc1Unit::findNextStartCode(priv, privEnd);
    while (seq + 4 < privEnd && seq[3] != static_cast<uint8_t>(Vc1Code::SEQHDR))
        seq = Vc1Unit::findNextStartCode(seq + 3, privEnd);
    if (seq + 4 >= privEnd)
        return false;
    const uint8_t* seqEnd = Vc1Unit::findNextStartCode(seq + 4, privEnd);
    sequence.unescapeBuffer(seq + 4, seqEnd - seq - 4);
    if (sequence.readSequence() != 0 || sequence.profile != Vc1Profile::ADVANCED)
        return false;

    struct Picture
    {
        int64_t time;
        bool b;
    };
    std::vector<Picture> pictures;
    bool ok = true;
    walkTrackBlocks(scan, from, segmentEnd, 64, video->num,
                    [&](const int64_t t, int64_t, bool, const int laces)
                    {
                        // The block's data follows its 2 byte timestamp and its flags, from where the walk stands.
                        uint8_t data[256];
                        scan.f.seek(scan.pos + 3);
                        const int got = laces == 1 ? scan.f.read(data, sizeof(data)) : 0;
                        uint8_t* end = data + (std::max)(got, 0);
                        uint8_t* frame = data;
                        if (got >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 1)
                        {
                            frame = Vc1Unit::findNextStartCode(data, end);
                            while (frame + 4 < end && frame[3] != static_cast<uint8_t>(Vc1Code::FRAME))
                                frame = Vc1Unit::findNextStartCode(frame + 4, end);
                            frame += 4;
                        }
                        Vc1FrameHeader picture;
                        if (frame >= end || picture.readFrame(sequence, frame, end) != 0 ||
                            (!pictures.empty() && t < pictures.back().time))
                        {
                            ok = false;
                            return false;
                        }
                        pictures.push_back(
                            {t, picture.picType == Vc1PicType::B_TYPE || picture.picType == Vc1PicType::BI_TYPE});
                        return pictures.size() < PICTURES;
                    });
    if (!ok || pictures.empty())
        return false;
    int64_t first = INT64_MAX;
    for (size_t i = 0; i < pictures.size(); i++)
    {
        if (pictures[i].b)
            first = (std::min)(first, pictures[i].time);
        else
            for (size_t j = i + 1; j < pictures.size(); j++)
                if (!pictures[j].b)
                {
                    first = (std::min)(first, pictures[j].time);
                    break;
                }
    }
    const bool reorders = std::any_of(pictures.begin(), pictures.end(), [](const Picture& p) { return p.b; });
    shown = reorders && first != INT64_MAX ? first - pictures.front().time : 0;
    return true;
}

// Whether the frame of a block of an MPEG-1 or MPEG-2 track holds a sequence header (00 00 01 B3) in its first 64
// bytes, where a muxer writes it, ahead of the group and the picture that follow it. The reader of both decodes
// nothing before the first one, and its clock starts at the first picture after it. Not past the frame: the P picture
// of a still scene can be smaller than that, and the block after it can begin with the next group's sequence header.
static bool holdsMpegSequenceHeader(File& f, const int64_t frameAt, const int64_t frameSize)
{
    uint8_t data[64];
    if (frameAt < 0 || frameSize < 4)
        return false;
    f.seek(frameAt);
    const int got = f.read(data, static_cast<uint32_t>((std::min)(frameSize, static_cast<int64_t>(sizeof(data)))));
    for (int i = 0; i + 3 < got; i++)
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && data[i + 3] == 0xB3)
            return true;
    return false;
}

// How a block of a video track coded as fields is told to hold one field picture (holdsOneField): a writer that takes
// each field of such a stream for a frame of its own stores a block for each, and their times are those of the
// fields. MPEG-2: the picture coding extension of its picture says it is a field (picture_structure 1 or 2). H.264: its
// slices say so (field_pic_flag), which follows frame_num, whose length the SPS gives; a stream whose SPS says it has
// frames only (frame_mbs_only_flag) has no field pictures. Either way one picture in the block, not the two fields
// of a frame stored together, as most writers store them.
struct FieldCheck
{
    enum class Codec
    {
        NONE,
        MPEG2,
        H264
    } codec = Codec::NONE;
    int nalLength = 4;          // H.264: bytes of the length in front of each NAL unit (avcC)
    unsigned frameNumBits = 0;  // H.264: log2_max_frame_num
    bool colourPlane = false;   // H.264: separate_colour_plane_flag, which puts two more bits before frame_num
};

static FieldCheck fieldCheckOf(const MatroskaTrack* t)
{
    FieldCheck check;
    if (t->type != MatroskaTrackType::VIDEO || !t->codec_id)
        return check;
    if (!strcmp(t->codec_id, kCodecV_MPEG2))
    {
        check.codec = FieldCheck::Codec::MPEG2;
        // A progressive sequence (progressive_sequence in the sequence extension the CodecPrivate holds) has no
        // field pictures, and a DefaultDuration of half its frames is not that of a field (getTrackFps)
        const uint8_t* p = t->codec_priv;
        for (int i = 0; p && i + 5 < t->codec_priv_size; i++)
            if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && p[i + 3] == 0xB5 && p[i + 4] >> 4 == 1)
            {
                if (p[i + 5] >> 3 & 1)
                    check.codec = FieldCheck::Codec::NONE;
                break;
            }
        return check;
    }
    // avcC: version, profile, compatibility, level, 6 bits + the NAL length less 1, 3 bits + the number of SPS, then
    // the length of the first SPS and the SPS
    const uint8_t* avcc = t->codec_priv;
    if (strcmp(t->codec_id, kCodecV_MPEG4_ISO_AVC) != 0 || !avcc || t->codec_priv_size < 9 ||
        (avcc[5] & 0x1f) == 0)
        return check;
    const int spsSize = avcc[6] << 8 | avcc[7];
    if (spsSize < 4 || 8 + spsSize > t->codec_priv_size)
        return check;
    SPSUnit sps;
    sps.decodeBuffer(avcc + 8, avcc + 8 + spsSize);
    if (sps.deserialize() != 0 || sps.frame_mbs_only_flag)
        return check;
    check.codec = FieldCheck::Codec::H264;
    check.nalLength = (avcc[4] & 3) + 1;
    check.frameNumBits = sps.log2_max_frame_num;
    check.colourPlane = sps.separate_colour_plane_flag != 0;
    return check;
}

// The frame rate of the first MPEG-2 sequence header in data (frame_rate_code; 0: none), and whether a sequence
// extension in it does not say progressive_sequence
static double mpeg2RateIn(const uint8_t* p, const int size, bool& interlaced)
{
    double fps = 0.0;
    for (int i = 0; i + 7 < size; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && p[i + 3] == 0xB3)
        {
            const int index = p[i + 7] & 15;
            fps = index < static_cast<int>(sizeof(mpegFpsTable) / sizeof(mpegFpsTable[0])) ? mpegFpsTable[index] : 0.0;
            break;
        }
    for (int i = 0; i + 5 < size; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && p[i + 3] == 0xB5 && p[i + 4] >> 4 == 1)
        {
            interlaced = (p[i + 5] >> 3 & 1) == 0;
            break;
        }
    return fps;
}

// The units of one NAL unit type an hvcC holds (HEVCDecoderConfigurationRecord: 22 bytes of fields, the number of
// arrays, and each array: its type, the number of its units, and each unit after its length), in order
static std::vector<std::pair<const uint8_t*, int>> hvccUnitsOf(const uint8_t* p, const int size, const int type)
{
    std::vector<std::pair<const uint8_t*, int>> units;
    if (size < 23)
        return units;
    const uint8_t* at = p + 23;
    const uint8_t* end = p + size;
    for (int array = 0; array < p[22] && end - at >= 3; ++array)
    {
        const int arrayType = at[0] & 0x3f;
        int count = at[1] << 8 | at[2];
        at += 3;
        for (; count > 0 && end - at >= 2; --count)
        {
            const int length = at[0] << 8 | at[1];
            at += 2;
            if (length > end - at)
                return units;
            if (arrayType == type && length > 0)
                units.emplace_back(at, length);
            at += length;
        }
    }
    return units;
}

// The frame rate a VPS or SPS of HEVC or VVC gives (getFPS; 0: none, or it cannot be read)
template <typename Unit>
static double unitFpsOf(const uint8_t* unit, const int size)
{
    Unit u;
    u.decodeBuffer(unit, unit + size);
    return u.deserialize() == 0 ? u.getFPS() : 0.0;
}

// The rate the stream of a video track gives itself, as its CodecPrivate says it (0: none, or a codec not read here),
// and whether its reader takes it as interlaced for a rate of fields that a container gives (interlacedForRate):
// H.264, the timing of its SPS (fields coded, or pictures timed in fields); MPEG-2, the frame rate of its sequence
// header (a sequence extension that does not say progressive_sequence); HEVC and VVC, the timing of the VPS, else of
// the SPS, as their readers take it (HEVCStreamReader::getStreamFPS); AV1, the timing information of its sequence
// header; VC-1, its sequence header (interlace)
static double streamFpsOf(const MatroskaTrack* t, bool& interlaced)
{
    interlaced = false;
    const uint8_t* p = t->codec_priv;
    const int size = t->codec_priv_size;
    if (t->type != MatroskaTrackType::VIDEO || !t->codec_id || !p)
        return 0.0;
    if (!strcmp(t->codec_id, kCodecV_MPEG2))
        return mpeg2RateIn(p, size, interlaced);
    if (!strcmp(t->codec_id, kCodecV_MPEGH_ISO_HEVC))
    {
        for (const auto& [unit, length] : hvccUnitsOf(p, size, static_cast<int>(HevcUnit::NalType::VPS)))
            if (const double fps = unitFpsOf<HevcVpsUnit>(unit, length); fps > 0.0)
                return fps;
        const auto sps = hvccUnitsOf(p, size, static_cast<int>(HevcUnit::NalType::SPS));
        return sps.empty() ? 0.0 : unitFpsOf<HevcSpsUnit>(sps.front().first, sps.front().second);
    }
    if (!strcmp(t->codec_id, kCodecV_MPEGI_ISO_VVC))
    {
        uint8_t nalSize = 0;
        const auto units = vvc_extract_priv_data(p, size, &nalSize);
        const auto typeOf = [](const std::vector<uint8_t>& u) { return u.size() >= 2 ? (u[1] >> 3) & 0x1F : -1; };
        for (const auto& u : units)
            if (typeOf(u) == static_cast<int>(VvcUnit::NalType::VPS))
                if (const double fps = unitFpsOf<VvcVpsUnit>(u.data(), static_cast<int>(u.size())); fps > 0.0)
                    return fps;
        const auto sps = std::find_if(units.begin(), units.end(), [&](const std::vector<uint8_t>& u)
                                      { return typeOf(u) == static_cast<int>(VvcUnit::NalType::SPS); });
        return sps == units.end() ? 0.0 : unitFpsOf<VvcSpsUnit>(sps->data(), static_cast<int>(sps->size()));
    }
    if (!strcmp(t->codec_id, kCodecV_AV1))
    {
        // the configuration OBUs as the reader reads them (a start code before each), the sequence header's payload
        // without the zero bytes at its end, as AV1StreamReader takes it
        for (const auto& obu : av1_extract_priv_data(p, size))
        {
            Av1ObuHeader header;
            const uint8_t* at = obu.data() + 3;
            const uint8_t* end = obu.data() + obu.size();
            const int headerLen = obu.size() > 3 ? header.parse(at, end) : -1;
            if (headerLen < 0 || header.obu_type != Av1ObuType::SEQUENCE_HEADER)
                continue;
            int length = static_cast<int>(end - at) - headerLen;
            while (length > 0 && at[headerLen + length - 1] == 0) --length;
            Av1SequenceHeader sequence;
            return sequence.deserialize(at + headerLen, length) == 0 ? sequence.getFPS() : 0.0;
        }
        return 0.0;
    }
    const bool vfw = !strcmp(t->codec_id, kCodecV_MS_VFW_FOURCC);
    if (vfw || !strcmp(t->codec_id, kCodecV_VC1))
    {
        // the sequence header after the bitmap header (V_MS/VFW/FOURCC) or in the VC1DecSpecStruc (V_VC1), from its
        // start code to the next one
        for (int i = vfw ? 40 : 0; i + 4 <= size; ++i)
            if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && p[i + 3] == 0x0F)
            {
                int next = i + 4;
                while (next + 3 <= size && !(p[next] == 0 && p[next + 1] == 0 && p[next + 2] == 1)) ++next;
                std::vector<uint8_t> header(p + i + 4, p + (next + 3 <= size ? next : size));
                Vc1SequenceHeader sequence;
                sequence.unescapeBuffer(header.data(), static_cast<int64_t>(header.size()));
                if (sequence.readSequence() != 0)
                    return 0.0;
                interlaced = sequence.interlace;
                return sequence.getFPS();
            }
        return 0.0;
    }
    // avcC, as fieldCheckOf reads it
    if (strcmp(t->codec_id, kCodecV_MPEG4_ISO_AVC) != 0 || size < 9 || (p[5] & 0x1f) == 0)
        return 0.0;
    const int spsSize = p[6] << 8 | p[7];
    if (spsSize < 4 || 8 + spsSize > size)
        return 0.0;
    SPSUnit sps;
    sps.decodeBuffer(p + 8, p + 8 + spsSize);
    if (sps.deserialize() != 0)
        return 0.0;
    interlaced = !sps.frame_mbs_only_flag || sps.pic_struct_present_flag;
    return sps.getFPS();
}

// The first bits of an H.264 slice header, without its emulation prevention bytes: whether it begins a picture
// (first_mb_in_slice 0) and whether that picture is a field.
static bool h264SliceHeader(const FieldCheck& check, const uint8_t* nal, const uint8_t* end, bool& first, bool& field)
{
    uint8_t bits[32];
    const int got = NALUnit::decodeNAL(nal + 1, (std::min)(end, nal + 1 + 24), bits, sizeof(bits));
    if (got <= 0)
        return false;
    int pos = 0;
    const int total = got * 8;
    const auto bit = [&]
    {
        const int b = pos < total ? bits[pos / 8] >> (7 - pos % 8) & 1 : 0;
        pos++;
        return b;
    };
    const auto ue = [&]
    {
        int zeros = 0;
        while (pos < total && !bit()) zeros++;
        uint32_t v = 0;
        for (int i = 0; i < zeros && i < 31; i++) v = v << 1 | static_cast<uint32_t>(bit());
        return (1u << (std::min)(zeros, 31)) - 1 + v;
    };
    first = ue() == 0;
    ue();  // slice_type
    ue();  // pic_parameter_set_id
    pos += (check.colourPlane ? 2 : 0) + static_cast<int>(check.frameNumBits);
    field = bit() != 0;
    return pos <= total;
}

static bool holdsOneField(File& f, const FieldCheck& check, const int64_t frameAt, const int64_t frameSize)
{
    static constexpr int64_t MAX_FRAME = 16 * 1024 * 1024;
    if (check.codec == FieldCheck::Codec::NONE || frameAt < 0 || frameSize < 8 || frameSize > MAX_FRAME)
        return false;
    std::vector<uint8_t> data(static_cast<size_t>(frameSize));
    f.seek(frameAt);
    if (f.read(data.data(), static_cast<uint32_t>(frameSize)) != static_cast<int>(frameSize))
        return false;
    int pictures = 0;
    bool field = false;
    if (check.codec == FieldCheck::Codec::MPEG2)
    {
        int structure = 0;
        for (size_t i = 0; i + 6 < data.size(); i++)
        {
            if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1)
                continue;
            if (data[i + 3] == 0x00 && ++pictures > 1)
                return false;
            if (data[i + 3] == 0xB5 && pictures == 1 && structure == 0 && data[i + 4] >> 4 == 8)
                structure = data[i + 6] & 3;  // the picture coding extension
        }
        field = structure == 1 || structure == 2;
    }
    else
    {
        const uint8_t* end = data.data() + data.size();
        for (const uint8_t* p = data.data(); end - p > check.nalLength;)
        {
            uint32_t size = 0;
            for (int i = 0; i < check.nalLength; i++) size = size << 8 | p[i];
            p += check.nalLength;
            if (size == 0 || size > static_cast<uint32_t>(end - p))
                return false;
            const int type = p[0] & 0x1f;
            bool first = false, isField = false;
            if ((type == 1 || type == 5) && h264SliceHeader(check, p, p + size, first, isField) && first)
            {
                if (++pictures > 1)
                    return false;
                field = isField;
            }
            p += size;
        }
    }
    return pictures == 1 && field;
}

// Whether an MPEG-2 block holds a sequence extension that says progressive_sequence: such a stream has no fields
static bool mpeg2ProgressiveIn(File& f, const int64_t frameAt, const int64_t frameSize)
{
    if (frameAt < 0 || frameSize < 10)
        return false;
    std::vector<uint8_t> data(static_cast<size_t>((std::min)(frameSize, int64_t{65536})));
    f.seek(frameAt);
    if (f.read(data.data(), static_cast<uint32_t>(data.size())) != static_cast<int>(data.size()))
        return false;
    for (size_t i = 0; i + 5 < data.size(); i++)
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && data[i + 3] == 0xB5 && data[i + 4] >> 4 == 1)
            return (data[i + 5] >> 3 & 1) != 0;
    return false;
}

// How many clusters from the first one the start of each track is looked for in (loadTrackExtras).
static constexpr int START_CLUSTERS = 64;

// An MPEG-1 or MPEG-2 video track, whose start is that of mpegFirstShown
static bool mpegVideo(const MatroskaTrack* t)
{
    return t->type == MatroskaTrackType::VIDEO && t->codec_id &&
           (!strcmp(t->codec_id, kCodecV_MPEG2) || !strcmp(t->codec_id, kCodecV_MPEG1));
}

// The time of the picture an MPEG-1 or MPEG-2 track shows first: the earliest block from where its reader starts, up
// to the end of the group of pictures it starts in, at the keyframe after that group's keyframe. A group that is not
// closed stores its I picture before the B pictures shown ahead of it. A keyframe is a run of key blocks next to each
// other: an I picture coded as two I fields can be stored as a key block for each field, and a walk that ended at
// the second key block ended before those B pictures: in a 25 fps file with two of them, 80 ms after the first
// picture shown.
// Where the reader starts depends on what came before it. The reader of a file, or of the first file of a join,
// decodes nothing before the first sequence header, so with fromHeader the walk starts at the first block whose frame
// holds one, else at the first keyframe, else at the first block (loadTrackExtras gives the measured cases). In a
// join ("a.mkv"+"b.mkv") the reader goes on into the next file with the header of the file before it, and shows the
// blocks of that file from the first: the #47 test file cut so that it begins with a P picture at 1156 ms, then B at
// 1073 and 1123, then the I picture at 1289 with its sequence header, joined after a whole file, has all its 2856
// pictures in the mux, the first one shown at 1073 right after the last picture of the file before. Without
// fromHeader the walk so starts at the first block; measured from the header, the sound of that file in the join
// came 128 ms early, and 96 ms early for a file whose first picture shown is at 539 and whose header is at 655.
// The header is looked for in up to HEADER_BLOCKS blocks, reading 64 bytes of each: a stream that repeats it only
// every few hundred pictures, cut far before the next one, is decoded from that header on. From the header, or from
// the first block without fromHeader, the group is looked for in up to GROUP_BLOCKS blocks. Gives false where the walk
// finds no block of the track.
static bool mpegFirstShown(EbmlScan& scan, const int64_t firstCluster, const int64_t segmentEnd, const int maxClusters,
                           const int64_t track, const bool fromHeader, int64_t& earliest, bool* startsWithKey = nullptr)
{
    static constexpr size_t GROUP_BLOCKS = 64;
    static constexpr size_t HEADER_BLOCKS = 1024;
    struct Walked
    {
        int64_t time;
        bool key;
    };
    std::vector<Walked> walked;
    int64_t header = -1;    // the first block whose frame holds a sequence header
    int64_t firstKey = -1;  // the first key block
    // A keyframe after the block at `from`: a key block that does not follow another key block
    const auto keyframeAfter = [&](const size_t i, const size_t from)
    { return i > from && walked[i].key && !walked[i - 1].key; };
    walkTrackBlocks(
        scan, firstCluster, segmentEnd, maxClusters, track,
        [&](const int64_t time, int64_t, const bool key, int, const int64_t frameAt, const int64_t frameSize)
        {
            const auto at = static_cast<int64_t>(walked.size());
            if (fromHeader && header < 0 && holdsMpegSequenceHeader(scan.f, frameAt, frameSize))
                header = at;
            if (firstKey < 0 && key)
                firstKey = at;
            walked.push_back({time, key});
            const int64_t group = fromHeader ? header : firstKey;
            if (group >= 0 && keyframeAfter(walked.size() - 1, static_cast<size_t>(group)))
                return false;
            if (!fromHeader)
                return walked.size() < GROUP_BLOCKS;
            return walked.size() < (header >= 0 ? static_cast<size_t>(header) + GROUP_BLOCKS : HEADER_BLOCKS);
        });
    if (walked.empty())
        return false;
    if (startsWithKey)
        *startsWithKey = firstKey == 0;
    // where the pictures the reader shows begin, and the keyframe whose group they end with
    size_t from = 0, group = firstKey >= 0 ? static_cast<size_t>(firstKey) : 0;
    if (fromHeader)
        from = group = header >= 0 ? static_cast<size_t>(header) : group;
    earliest = walked[from].time;
    for (size_t i = from + 1; i < walked.size() && i < group + GROUP_BLOCKS && !keyframeAfter(i, group); i++)
        earliest = (std::min)(earliest, walked[i].time);
    return true;
}

void MatroskaDemuxer::loadTrackExtras(const std::string& fileName)
{
    m_trackExtras.clear();
    m_shownAfterFirstBlock.clear();
    File f;
    if (!f.open(fileName.c_str(), File::ofRead))
        return;
    const int64_t fileSize = f.size();
    EbmlScan scan(f);
    int64_t body = 0, size = 0;
    if (!findTopLevelElement(scan, fileSize, kIdTracks, body, size))
        return;

    const auto readUInt = [&](const int64_t at, const int64_t width) -> uint64_t
    {
        uint64_t out = 0;
        if (width <= 0 || width > 8)
            return 0;
        uint8_t buf[8] = {0};
        scan.f.seek(at);
        if (scan.f.read(buf, static_cast<uint32_t>(width)) != static_cast<int>(width))
            return 0;
        for (int i = 0; i < static_cast<int>(width); ++i) out = (out << 8) | buf[i];
        return out;
    };
    const auto readFloat = [&](const int64_t at, const int64_t width) -> double
    {
        uint8_t buf[8] = {0};
        if (width != 4 && width != 8)
            return 0;
        scan.f.seek(at);
        if (scan.f.read(buf, static_cast<uint32_t>(width)) != static_cast<int>(width))
            return 0;
        uint64_t bits = 0;
        for (int i = 0; i < static_cast<int>(width); ++i) bits = (bits << 8) | buf[i];
        if (width == 4)
        {
            const auto b32 = static_cast<uint32_t>(bits);
            float v;
            memcpy(&v, &b32, 4);
            return v;
        }
        double v;
        memcpy(&v, &bits, 8);
        return v;
    };
    const auto toText = [](const double v)
    {
        std::ostringstream s;
        s.precision(10);
        s << v;
        return s.str();
    };
    // The elements of one master, as (id, body, size).
    const auto elementsOf = [&](const int64_t at, const int64_t len)
    {
        std::vector<std::tuple<uint32_t, int64_t, int64_t>> out;
        scan.pos = at;
        while (scan.pos < at + len)
        {
            uint32_t id = 0;
            int64_t sz = 0, b = 0;
            if (!scan.readElement(id, sz, b) || b + sz > at + len)
                break;
            out.emplace_back(id, b, sz);
            scan.pos = b + sz;
        }
        return out;
    };

    // The DiscardPadding of each track's LAST block, in nanoseconds: the samples at the end of an Opus track that
    // are only there to fill its last frame (RFC 9559, 5.1.3.5.7). Taken from the clusters from the last cue point
    // on, so only the end of the file is read; a file without Cues from the clusters of its last 16 MB. A remux dropped
    // it, and the track played that much longer than its source, 13.5 ms for a usual encoder.
    std::map<int64_t, int64_t> endPadding;
    {
        int64_t cuesBody = 0, cuesSize = 0, segmentData = 0;
        int64_t lastCluster = -1;
        if (findTopLevelElement(scan, fileSize, kIdCues, cuesBody, cuesSize, &segmentData))
            for (const auto& [pid, pb, plen] : elementsOf(cuesBody, cuesSize))
                for (const auto& [tid, tb, tlen] : elementsOf(pb, plen))
                    if (tid == kIdCueTrackPositions)
                        for (const auto& [kid, kb, klen] : elementsOf(tb, tlen))
                            if (kid == kIdCueClusterPosition)
                                lastCluster = std::max(lastCluster, static_cast<int64_t>(readUInt(kb, klen)));
        // A file without Cues, as a file written live has: the first cluster of its last 16 MB, found by its id and the
        // timestamp that opens every cluster.
        int64_t walkFrom = lastCluster >= 0 ? segmentData + lastCluster : -1;
        if (walkFrom < 0 && fileSize > 64)
        {
            const int64_t tail = (std::max)(int64_t{0}, fileSize - (int64_t{16} << 20));
            std::vector<uint8_t> buf(static_cast<size_t>(fileSize - tail));
            scan.f.seek(tail);
            if (scan.f.read(buf.data(), static_cast<uint32_t>(buf.size())) == static_cast<int>(buf.size()))
                for (size_t i = 0; i + 12 < buf.size() && walkFrom < 0; ++i)
                {
                    if (buf[i] != 0x1F || buf[i + 1] != 0x43 || buf[i + 2] != 0xB6 || buf[i + 3] != 0x75)
                        continue;
                    uint32_t id = 0;
                    int64_t len = 0, b = 0;
                    scan.pos = tail + static_cast<int64_t>(i);
                    uint32_t first = 0;
                    int64_t firstLen = 0, firstBody = 0;
                    if (scan.readElement(id, len, b) && scan.readElement(first, firstLen, firstBody) &&
                        first == kIdTimestamp && firstLen > 0 && firstLen <= 8)
                        walkFrom = tail + static_cast<int64_t>(i);
                }
        }
        // Where a cluster ends. A cluster written live has no size: it ends where the next top-level element begins.
        const auto clusterEnd = [&](const int64_t body, const int64_t len)
        {
            if (body + len <= fileSize)
                return body + len;
            scan.pos = body;
            while (scan.pos < fileSize)
            {
                const int64_t at = scan.pos;
                uint32_t id = 0;
                int64_t sz = 0, b = 0;
                if (!scan.readElement(id, sz, b))
                    return at;
                if (id == kIdCluster || id == kIdCues || id == kIdTags ||
                    id == kIdChapters || id == kIdAttachments || id == kIdSeekHead ||
                    b + sz > fileSize)
                    return at;
                scan.pos = b + sz;
            }
            return fileSize;
        };
        if (walkFrom >= 0)
        {
            scan.pos = walkFrom;
            while (scan.pos < fileSize)
            {
                uint32_t id = 0;
                int64_t len = 0, b = 0;
                if (!scan.readElement(id, len, b))
                    break;
                if (id != kIdCluster && b + len > fileSize)
                    break;
                const int64_t next = id == kIdCluster ? clusterEnd(b, len) : b + len;
                if (id == kIdCluster)
                    for (const auto& [cid, cb, clen] : elementsOf(b, next - b))
                    {
                        if (cid != kIdSimpleBlock && cid != kIdBlockGroup)
                            continue;
                        int64_t blockAt = cb, padding = 0;
                        if (cid == kIdBlockGroup)
                            for (const auto& [gid, gb, glen] : elementsOf(cb, clen))
                            {
                                if (gid == kIdBlock)
                                    blockAt = gb;
                                else if (gid == kIdDiscardPadding && glen > 0 && glen <= 8)
                                {
                                    // a signed number: negative pads the start, which is not what this is about
                                    const uint64_t raw = readUInt(gb, glen);
                                    const bool negative = raw >> (glen * 8 - 1) & 1;
                                    padding = negative ? -1 : static_cast<int64_t>(raw);
                                }
                            }
                        scan.pos = blockAt;
                        int64_t trackNumber = 0;
                        int width = 0;
                        if (scan.readNumber(trackNumber, false, width))
                            endPadding[trackNumber] = padding;  // the last block of the track decides
                    }
                scan.pos = next;
            }
        }
    }

    for (const auto& [entryId, entryBody, entrySize] : elementsOf(body, size))
    {
        if (entryId != kIdTrackEntry)
            continue;
        int64_t number = -1;
        std::string flags;
        std::string colour;
        std::string display;
        std::string crop, fieldOrder, projection;
        bool rightEyeFirst = false;
        uint64_t stereoMode = 0;
        uint64_t alphaMode = 0;
        bool encrypted = false;
        for (const auto& [id, b, len] : elementsOf(entryBody, entrySize))
        {
            // ContentEncodings > ContentEncoding > ContentEncryption, or a ContentEncodingType of 1 (encryption)
            if (id == kIdContentEncodings)
                for (const auto& [eid, eb, elen] : elementsOf(b, len))
                    if (eid == kIdContentEncoding)
                        for (const auto& [cid, cb, clen] : elementsOf(eb, elen))
                            if (cid == 0x5035 || (cid == 0x5033 && readUInt(cb, clen) == 1))
                                encrypted = true;
            // FlagEnabled (0xB9) too: a track the source marks as not to be played came out as one to be played
            static const std::pair<uint32_t, const char*> FLAGS[] = {
                {0x55AA, "forced"},   {0x55AB, "hearing"},    {0x55AC, "visual"}, {0x55AD, "descriptions"},
                {0x55AE, "original"}, {0x55AF, "commentary"}, {0xB9, "enabled"}};
            if (id == kIdTrackNumber)
                number = static_cast<int64_t>(readUInt(b, len));
            for (const auto& [flagId, flagName] : FLAGS)
                if (id == flagId)
                    flags += std::string(flags.empty() ? "" : ",") + flagName + "=" + (readUInt(b, len) ? "1" : "0");
            if (id != kIdVideo)
                continue;
            uint64_t pixelWidth = 0, pixelHeight = 0, displayWidth = 0, displayHeight = 0, displayUnit = 0;
            uint64_t cropTop = 0, cropBottom = 0, cropLeft = 0, cropRight = 0;
            for (const auto& [vid, vb, vlen] : elementsOf(b, len))
            {
                // The crop, the field order and the projection (which holds the rotation), carried over to a
                // Matroska output; they were read past (RFC 9559, 5.1.4.1.28).
                if (vid == kIdPixelCropTop)
                    cropTop = readUInt(vb, vlen);
                else if (vid == kIdPixelCropBottom)
                    cropBottom = readUInt(vb, vlen);
                else if (vid == kIdPixelCropLeft)
                    cropLeft = readUInt(vb, vlen);
                else if (vid == kIdPixelCropRight)
                    cropRight = readUInt(vb, vlen);
                else if (vid == kIdFieldOrder)
                    fieldOrder = std::to_string(readUInt(vb, vlen));
                // A 3D track that says its base view is the right eye: a remux wrote it as left first, which swaps
                // the eyes, because only the old stereo element was read. Any other StereoMode (side by side, top and
                // bottom ...) describes the picture itself, and was dropped by a remux.
                else if (vid == kIdStereoMode)
                {
                    stereoMode = readUInt(vb, vlen);
                    rightEyeFirst = stereoMode == kStereoBothRightFirst;
                }
                // The alpha channel of a VP8 or VP9 track is kept in BlockAdditions, which a remux keeps; the
                // AlphaMode that says so was dropped, and a player showed the picture opaque.
                else if (vid == kIdAlphaMode)
                    alphaMode = readUInt(vb, vlen);
                else if (vid == kIdProjection && vlen > 0 && vlen <= 256)
                {
                    // the whole element body as it stands, as hex
                    std::vector<uint8_t> raw(static_cast<size_t>(vlen));
                    scan.f.seek(vb);
                    if (scan.f.read(raw.data(), static_cast<uint32_t>(vlen)) == static_cast<int>(vlen))
                    {
                        static const char* HEX = "0123456789abcdef";
                        for (const uint8_t c : raw)
                        {
                            projection += HEX[c >> 4];
                            projection += HEX[c & 15];
                        }
                    }
                }
                if (vid == kIdPixelWidth)
                    pixelWidth = readUInt(vb, vlen);
                else if (vid == kIdPixelHeight)
                    pixelHeight = readUInt(vb, vlen);
                else if (vid == kIdDisplayWidth)
                    displayWidth = readUInt(vb, vlen);
                else if (vid == kIdDisplayHeight)
                    displayHeight = readUInt(vb, vlen);
                else if (vid == kIdDisplayUnit)
                    displayUnit = readUInt(vb, vlen);
                else if (vid == kIdColour)
                {
                    static const std::pair<uint32_t, const char*> UINTS[] = {
                        {kIdMatrixCoefficients, "m"},       {kIdRange, "r"},
                        {kIdTransferCharacteristics, "t"}, {kIdPrimaries, "p"},
                        {kIdMaxCLL, "cll"},          {kIdMaxFALL, "fall"}};
                    static const std::pair<uint32_t, const char*> FLOATS[] = {
                        {kIdPrimaryRChromaticityX, "rx"},   {kIdPrimaryRChromaticityY, "ry"},
                        {kIdPrimaryGChromaticityX, "gx"},   {kIdPrimaryGChromaticityY, "gy"},
                        {kIdPrimaryBChromaticityX, "bx"},   {kIdPrimaryBChromaticityY, "by"},
                        {kIdWhitePointChromaticityX, "wx"}, {kIdWhitePointChromaticityY, "wy"},
                        {kIdLuminanceMax, "lmax"},          {kIdLuminanceMin, "lmin"}};
                    for (const auto& [cid, cb, clen] : elementsOf(vb, vlen))
                    {
                        for (const auto& [uid, key] : UINTS)
                            if (cid == uid)
                                colour += std::string(colour.empty() ? "" : ";") + key + "=" +
                                          std::to_string(readUInt(cb, clen));
                        if (cid != kIdMasteringMetadata)
                            continue;
                        for (const auto& [mid, mb, mlen] : elementsOf(cb, clen))
                            for (const auto& [fid, key] : FLOATS)
                                if (mid == fid)
                                    colour += std::string(colour.empty() ? "" : ";") + key + "=" +
                                              toText(readFloat(mb, mlen));
                    }
                }
            }
            // Also when it equals the picture's size. That is a file saying "square pixels" over a stream that says
            // otherwise, and in Matroska the file's display size is the one shown: it was left out, and the output
            // then showed the stream's shape, a 720x576 file made to be shown at 5:4 came out 16:9.
            //
            // One of the two alone stands with the other at its default, the picture's size less the crop (RFC 9559,
            // DisplayWidth and DisplayHeight, for DisplayUnit 0): DisplayWidth 720 alone over 720x576 says square
            // pixels, and was ignored, so the output showed the stream's shape.
            if (displayUnit == 0 && (displayWidth || displayHeight))
            {
                if (!displayWidth && pixelWidth > cropLeft + cropRight)
                    displayWidth = pixelWidth - cropLeft - cropRight;
                if (!displayHeight && pixelHeight > cropTop + cropBottom)
                    displayHeight = pixelHeight - cropTop - cropBottom;
                if (displayWidth && displayHeight)
                    display = std::to_string(displayWidth) + "x" + std::to_string(displayHeight);
            }
            // In centimetres, inches or as an aspect ratio (DisplayUnit 1, 2 and 3), the two numbers give the shape
            // only, and current muxers write the ratio. It was left out, so such a file's shape was lost the same
            // way. It goes on as the display size at the picture's height.
            else if (displayUnit >= 1 && displayUnit <= 3 && displayWidth && displayHeight && pixelHeight)
                display = std::to_string((pixelHeight * displayWidth + displayHeight / 2) / displayHeight) + "x" +
                          std::to_string(pixelHeight);
            if (cropTop || cropBottom || cropLeft || cropRight)
                crop = std::to_string(cropTop) + "," + std::to_string(cropBottom) + "," + std::to_string(cropLeft) +
                       "," + std::to_string(cropRight);
        }
        if (number < 0)
            continue;
        auto& extras = m_trackExtras[number];
        if (encrypted)
            extras["encrypted"] = "1";
        if (const auto pad = endPadding.find(number); pad != endPadding.end() && pad->second > 0)
            extras["srcendpadding"] = std::to_string(pad->second);
        if (!flags.empty())
            extras["srcflags"] = flags;
        if (!colour.empty())
            extras["srccolour"] = colour;
        if (!display.empty())
            extras["srcdisplay"] = display;
        if (!crop.empty())
            extras["srccrop"] = crop;
        if (!fieldOrder.empty())
            extras["srcfieldorder"] = fieldOrder;
        if (!projection.empty())
            extras["srcprojection"] = projection;
        if (rightEyeFirst)
            extras["srcrighteye"] = "1";
        if (stereoMode > 0 && stereoMode <= kStereoBothRightFirst)
            extras["srcstereomode"] = std::to_string(stereoMode);
        if (alphaMode > 0)
            extras["srcalphamode"] = std::to_string(alphaMode);
    }

    // Where each audio and video track starts against the first video track: the time of its first block less the
    // video's (srcstartdelay, in ns), as the listing gives it as Stream delay and the window writes it as timeshift=.
    // The readers time a track from its own first frame, so a meta that gave no timeshift= muxed every track from the
    // same moment: an AC-3 track whose first block is 512 ms after the first picture came 512 ms early.
    // METADemuxer::addStream applies it where the meta gives no timeshift=, as for an MP4 source. Not for a file that
    // plays a timeline of other files or of chapters, whose start is not that of its own blocks.
    // A track with no block in the first clusters, as a commentary that begins minutes into the film, is looked for on
    // through the clusters of the first LATE_BYTES of the file, as the listing reads a late track of a transport stream
    // (readLateTracks): it had no start, and was muxed from the start of the file, 5 minutes early for one that begins
    // at 300 s. Past that, as before.
    SegmentFacts facts;
    if (!readSegmentFacts(fileName, facts) || facts.firstCluster <= 0 || !facts.prevUuid.empty() ||
        !facts.nextUuid.empty() || (facts.defaultEdition() && facts.defaultEdition()->ordered))
        return;
    static constexpr int64_t LATE_BYTES = 1024LL * 1024 * 1024;
    // ** ONE WALK THROUGH THE LATE BYTES FOR ALL LATE TRACKS. ** Each track without a block in the first clusters
    // walked the block headers of up to LATE_BYTES on its own, so 255 tracks without a block walked the same GiB 255
    // times. The first late track now walks it once for every audio and video track (firstBlocks), up to where each has
    // a block, and every late track takes its first block from that walk: the same block its own walk found.
    std::set<int64_t> lateWanted;
    for (int i = 0; i < num_tracks; i++)
        if (tracks[i] && (tracks[i]->type == MatroskaTrackType::VIDEO || tracks[i]->type == MatroskaTrackType::AUDIO))
            lateWanted.insert(tracks[i]->num);
    std::map<int64_t, int64_t> lateFirst;
    bool lateWalked = false;
    const auto firstBlock = [&](const int64_t number, int64_t& time)
    {
        bool found = false;
        const auto onBlock = [&](const int64_t t, int64_t, bool, int)
        {
            time = t;
            found = true;
            return false;
        };
        walkTrackBlocks(scan, facts.firstCluster, facts.segmentEnd, START_CLUSTERS, number, onBlock);
        if (!found)
        {
            if (!lateWalked)
                lateFirst = firstBlocks(scan, facts.firstCluster,
                                        (std::min)(facts.segmentEnd, facts.firstCluster + LATE_BYTES), lateWanted);
            lateWalked = true;
            if (const auto it = lateFirst.find(number); it != lateFirst.end())
            {
                time = it->second;
                found = true;
            }
        }
        return found;
    };
    const MatroskaTrack* video = nullptr;
    for (int i = 0; i < num_tracks && !video; i++)
        if (tracks[i] && tracks[i]->type == MatroskaTrackType::VIDEO)
            video = tracks[i];
    // A Video for Windows track (V_MS/VFW/FOURCC) has no reordered frames in its mapping, and is often stamped with
    // decode times: its first block can be a frame before its first picture is shown, and VC-1 written so started
    // the sound a frame late. VC-1 is measured from the picture it shows first (vfwVc1FirstShown); the start of any
    // other such track is not known from its blocks, so its file is left as it was.
    const auto vfw = [](const MatroskaTrack* t)
    { return t->codec_id && !strcmp(t->codec_id, kCodecV_MS_VFW_FOURCC); };
    int64_t videoTime = 0;
    if (!video || !firstBlock(video->num, videoTime))
        return;
    if (vfw(video))
    {
        int64_t shown = 0;
        if (!vfwVc1FirstShown(scan, facts.firstCluster, facts.segmentEnd, video, shown))
            return;
        m_shownAfterFirstBlock[video->num] = shown;
        videoTime += shown;
    }
    // MPEG-1 and MPEG-2 video start at the earliest picture of their first group, up to the next keyframe, not at
    // their first block. A group that is not closed stores its I picture before the B pictures shown ahead of it, the
    // reader of both shows those first, and measured from the I picture the sound of such a file came early by those
    // pictures: 33 ms in a 29.97 film with soft pulldown (#47). Every such video track is measured so, the first as
    // the reference and any other against it. Not HEVC: a stream that begins with a random access picture is timed
    // from that picture (the TS rule). H.264 has its own measure below.
    // The first group is the one the reader starts at: that of the first block whose frame holds a sequence header,
    // as the reader decodes nothing before one. The walk began at the first block, and a file cut inside a group
    // begins with the rest of that group, which the reader does not decode: its B pictures were the earliest of the
    // walk, and the sound came late by them. In the #47 test file cut so that its first block is a P picture at 622 ms
    // with B pictures at 539 and 572 after it, before the next group's I picture at 655, the sound came 116.5 ms late;
    // cut where that group has B pictures at 1206 and 1239 ahead of its I picture, 133 ms late (2.20.0, which measured
    // from the first block, 33.5 and 50 ms). Where no frame in the walk holds a sequence header, the walk starts at the
    // first keyframe, and where there is none either, at the first block, as before.
    // A keyframe is a run of key blocks next to each other: an I picture coded as two I fields can be stored as a key
    // block for each field, and the walk ended at the second field, before the B pictures shown ahead of the first: in
    // a 25 fps file so stored, with two B pictures ahead of the I picture, the sound came 80 ms early.
    // The start is then before the first block or after it, and the listing takes it from m_shownAfterFirstBlock.
    // The sequence header is looked for in up to 1024 blocks (mpegFirstShown). In the first 64 only, a stream that
    // repeats it only every few hundred pictures, cut far before the next one, was measured from its first keyframe,
    // while the reader starts at that header: the #47 test file cut inside a group, with the headers of its first
    // groups taken out so that the first one left is in block 75 (4209 ms) or block 302 (13668 ms), was listed as
    // starting at 1206 ms, and its sound came 3003 and 12462 ms late.
    const auto firstShown = [&](const MatroskaTrack* t, const int64_t first)
    {
        int64_t earliest = first;
        if (mpegFirstShown(scan, facts.firstCluster, facts.segmentEnd, START_CLUSTERS, t->num, true, earliest) &&
            earliest != first)
            m_shownAfterFirstBlock[t->num] = earliest - first;
        return earliest;
    };
    // ** H.264 THAT BEGINS WITH A GROUP THAT IS NOT CLOSED. ** Such a stream stores its first I picture before the B
    // pictures shown ahead of it, as a recording cut from a broadcast does. Its reader shows those pictures first
    // (H264StreamReader::leadingPicturesOfFirst), as a transport stream's does, where the sound is measured from the
    // first of them. Here it was measured from the I picture, so the sound of such a Matroska file came early by
    // those pictures in every output: 80 ms for a 25 fps recording with two of them. Measured as for MPEG-2, from
    // the earliest picture of the first group, where the track begins with a keyframe; a track that begins inside a
    // group is left as it was.
    const auto h264FirstShown = [&](const MatroskaTrack* t, const int64_t first)
    {
        int64_t earliest = first;
        bool startsWithKey = false;
        if (mpegFirstShown(scan, facts.firstCluster, facts.segmentEnd, START_CLUSTERS, t->num, false, earliest,
                           &startsWithKey) &&
            startsWithKey && earliest < first)
        {
            m_shownAfterFirstBlock[t->num] = earliest - first;
            return earliest;
        }
        return first;
    };
    const auto h264Video = [](const MatroskaTrack* t) {
        return t->type == MatroskaTrackType::VIDEO && t->codec_id && !strcmp(t->codec_id, kCodecV_MPEG4_ISO_AVC);
    };
    if (mpegVideo(video))
        videoTime = firstShown(video, videoTime);
    else if (h264Video(video))
        videoTime = h264FirstShown(video, videoTime);
    for (int i = 0; i < num_tracks; i++)
    {
        int64_t time = 0;
        if (!tracks[i] || tracks[i] == video || vfw(tracks[i]) ||
            (tracks[i]->type != MatroskaTrackType::VIDEO && tracks[i]->type != MatroskaTrackType::AUDIO) ||
            !firstBlock(tracks[i]->num, time))
            continue;
        if (mpegVideo(tracks[i]))
            time = firstShown(tracks[i], time);
        else if (h264Video(tracks[i]))
            time = h264FirstShown(tracks[i], time);
        // measured, also where it is the video's: a demux then names the sound file with its delay of 0 (#259)
        if (tracks[i]->type == MatroskaTrackType::AUDIO)
            m_trackExtras[tracks[i]->num]["srcstartknown"] = "1";
        if (time != videoTime)
            m_trackExtras[tracks[i]->num]["srcstartdelay"] =
                std::to_string((time - videoTime) * static_cast<int64_t>(facts.timestampScale));
    }
}

// A file without video gives its tracks no start (srcstartdelay): there is no picture to put the sound against, and
// each track is muxed from its own first frame. An AC-3 track merged into a TrueHD track by merge-ac3-track still has
// its place against the TrueHD track, read here from the first blocks of the two, with the same limits as that start.
bool MatroskaDemuxer::trackStartAgainstNano(const int64_t track, const int64_t reference, int64_t& nano) const
{
    File f;
    if (m_sourceName.empty() || !f.open(m_sourceName.c_str(), File::ofRead))
        return false;
    EbmlScan scan(f);
    SegmentFacts facts;
    if (!readSegmentFacts(m_sourceName, facts) || facts.firstCluster <= 0 || !facts.prevUuid.empty() ||
        !facts.nextUuid.empty() || (facts.defaultEdition() && facts.defaultEdition()->ordered))
        return false;
    static constexpr int64_t LATE_BYTES = 1024LL * 1024 * 1024;
    const auto firstBlock = [&](const int64_t number, int64_t& time)
    {
        bool found = false;
        const auto onBlock = [&](const int64_t t, int64_t, bool, int)
        {
            time = t;
            found = true;
            return false;
        };
        walkTrackBlocks(scan, facts.firstCluster, facts.segmentEnd, START_CLUSTERS, number, onBlock);
        if (!found)
            walkTrackBlocks(scan, facts.firstCluster, (std::min)(facts.segmentEnd, facts.firstCluster + LATE_BYTES),
                            INT_MAX, number, onBlock);
        return found;
    };
    int64_t time = 0, referenceTime = 0;
    if (!firstBlock(track, time) || !firstBlock(reference, referenceTime))
        return false;
    nano = (time - referenceTime) * static_cast<int64_t>(facts.timestampScale);
    return true;
}

// The source's attachments, each a whole AttachedFile element as it stands in the file, for a Matroska output to
// carry: cover art, the fonts of styled subtitles and the like, which a remux used to drop. tsMuxeR's own Dolby Vision
// files are left out: a profile 8.1 output writes them again from the stream, and anything else has no use for them.
std::vector<std::vector<uint8_t>> MatroskaDemuxer::getPassThroughAttachments()
{
    std::vector<std::vector<uint8_t>> out;
    if (m_sourceName.empty())
        return out;
    File f;
    if (!f.open(m_sourceName.c_str(), File::ofRead))
        return out;
    const int64_t fileSize = f.size();
    EbmlScan scan(f);
    int64_t body = 0, size = 0;
    if (!findTopLevelElement(scan, fileSize, kIdAttachments, body, size))
        return out;
    scan.pos = body;
    while (scan.pos < body + size)
    {
        const int64_t start = scan.pos;
        uint32_t id = 0;
        int64_t len = 0, b = 0;
        if (!scan.readElement(id, len, b) || b + len > body + size)
            break;
        scan.pos = b + len;
        if (id != kIdAttachedFile)
            continue;
        std::string name;
        int64_t dataPos = 0, dataSize = 0;
        const int64_t resume = scan.pos;
        scan.pos = b;
        scanAttachedFile(scan, b + len, name, dataPos, dataSize);
        scan.pos = resume;
        if (name == MANIFEST_ATTACHMENT_NAME || name == "dv-original-rpu.bin" || name == "dv-original-rpu-pts.bin")
            continue;
        // ** AN ATTACHMENT IS COPIED ONLY FROM WHAT THE FILE HOLDS. ** An Attachments element found before the
        // clusters is not checked against the size of the file, so an AttachedFile could state a length up to 2^56,
        // and as much memory was filled before the read; above 4 GiB the read was cut to the low bits of the length
        // and "succeeded". One that reaches past the end of the file, or past what one read can return (2 GiB), is
        // now left out, as one that the end of the file cuts off.
        if (b + len > fileSize || b + len - start > INT_MAX)
            continue;
        std::vector<uint8_t> raw(static_cast<size_t>(b + len - start));
        f.seek(start);
        if (f.read(raw.data(), static_cast<uint32_t>(raw.size())) == static_cast<int>(raw.size()))
            out.push_back(std::move(raw));
        scan.pos = resume;
    }
    return out;
}

// The source's tags that are about the whole file (a Targets with no track, edition, chapter or attachment named):
// the title, the release date and the like, each a whole Tag element. A tag about a track is left behind, because the
// output's tracks have other UIDs, and statistics such as a track's bit rate would be wrong for the output anyway. Read
// from every Tags element, as getTrackTags.
std::vector<std::vector<uint8_t>> MatroskaDemuxer::getGlobalTags()
{
    std::vector<std::vector<uint8_t>> out;
    if (m_sourceName.empty())
        return out;
    File f;
    if (!f.open(m_sourceName.c_str(), File::ofRead))
        return out;
    const int64_t fileSize = f.size();
    EbmlScan scan(f);
    const auto tagsElements = findTopLevelElements(scan, fileSize, kIdTags);
    if (tagsElements.empty())
        return out;
    const auto nonZero = [&](const int64_t at, const int64_t width)
    {
        uint8_t buf[8] = {0};
        if (width <= 0 || width > 8)
            return false;
        f.seek(at);
        if (f.read(buf, static_cast<uint32_t>(width)) != static_cast<int>(width))
            return false;
        for (int i = 0; i < static_cast<int>(width); ++i)
            if (buf[i])
                return true;
        return false;
    };
    // the Tag elements of the Tags elements before this one (see getTrackTags)
    std::set<std::vector<uint8_t>, ByteVectorLess> earlier;
    for (const auto& [body, size] : tagsElements)
    {
        std::vector<std::vector<uint8_t>> here;
        scan.pos = body;
        while (scan.pos < body + size)
        {
            const int64_t start = scan.pos;
            uint32_t id = 0;
            int64_t len = 0, b = 0;
            if (!scan.readElement(id, len, b) || b + len > body + size)
                break;
            const int64_t resume = b + len;
            if (id == kIdTag)
            {
                bool aboutPart = false;
                scan.pos = b;
                while (scan.pos < b + len)
                {
                    uint32_t tid = 0;
                    int64_t tlen = 0, tb = 0;
                    if (!scan.readElement(tid, tlen, tb))
                        break;
                    if (tid == kIdTargets)
                    {
                        scan.pos = tb;
                        while (scan.pos < tb + tlen)
                        {
                            uint32_t uid = 0;
                            int64_t ulen = 0, ub = 0;
                            if (!scan.readElement(uid, ulen, ub))
                                break;
                            if ((uid == 0x63C5 || uid == 0x63C9 || uid == 0x63C4 || uid == 0x63C6) && nonZero(ub, ulen))
                                aboutPart = true;  // TagTrackUID, TagEditionUID, TagChapterUID, TagAttachmentUID
                            scan.pos = ub + ulen;
                        }
                    }
                    scan.pos = tb + tlen;
                }
                if (!aboutPart)
                {
                    std::vector<uint8_t> raw(static_cast<size_t>(resume - start));
                    f.seek(start);
                    if (f.read(raw.data(), static_cast<uint32_t>(raw.size())) == static_cast<int>(raw.size()) &&
                        earlier.find(raw) == earlier.end())
                    {
                        here.push_back(raw);
                        out.push_back(std::move(raw));
                    }
                }
            }
            scan.pos = resume;
        }
        earlier.insert(here.begin(), here.end());
    }
    return out;
}

// The tags about one track, read from every Tags element. Kept apart from getGlobalTags because a Matroska output gives
// its tracks new UIDs: the muxer writes each of these again with the UID of the track it now belongs to.
std::map<uint64_t, std::vector<AbstractDemuxer::SourceTrackTag>> MatroskaDemuxer::getTrackTags()
{
    return readTrackTags(nullptr);
}

// ** THE SIZE OF EACH TRACK, FROM THE STATISTICS TAGS. ** A writer may count the bytes of each track in a tag
// (NUMBER_OF_BYTES). With them the size of a mux is known before it is made, whatever tracks are left out. The tags
// are not kept up by every program that changes a file: one that cuts it or drops a track copies them as they were.
// So they are used only where every track has one and together they are between 80 and 100 per cent of the file,
// which a file whose tags are those of another file does not meet. A track stored compressed is counted by the bytes
// it unpacks to, which are those a mux carries: it may exceed what the file holds, so only the tracks stored as they
// are have to fit in the file.
std::map<uint64_t, int64_t> MatroskaDemuxer::getTrackBytes()
{
    std::map<uint64_t, int64_t> bytes;
    readTrackTags(&bytes);
    File f;
    int64_t fileSize = 0;
    if (bytes.empty() || !f.open(m_sourceName.c_str(), File::ofRead) || (fileSize = f.size()) <= 0)
        return {};
    int64_t sum = 0, stored = 0;
    for (int i = 0; i < num_tracks; i++)
    {
        const auto found = tracks[i] ? bytes.find(tracks[i]->uid) : bytes.end();
        // a count above 2^50 is no count of a file, and many of them would overflow the sum
        if (found == bytes.end() || found->second < 0 || found->second > (1LL << 50))
            return {};
        sum += found->second;
        if (tracks[i]->encodingAlgo < 0)
            stored += found->second;
    }
    if (stored > fileSize || sum < fileSize / 5 * 4)
        return {};
    return bytes;
}

std::map<uint64_t, std::vector<AbstractDemuxer::SourceTrackTag>> MatroskaDemuxer::readTrackTags(
    std::map<uint64_t, int64_t>* bytes)
{
    std::map<uint64_t, std::vector<SourceTrackTag>> out;
    if (m_sourceName.empty())
        return out;
    File f;
    if (!f.open(m_sourceName.c_str(), File::ofRead))
        return out;
    const int64_t fileSize = f.size();
    EbmlScan scan(f);
    const auto tagsElements = findTopLevelElements(scan, fileSize, kIdTags);
    std::vector<uint8_t> d;  // the body of one Tags element

    // One element at i: its id (marker kept), where its body starts and where it ends; false at the end or on damage
    const auto element = [&d](size_t& i, const size_t end, uint32_t& id, size_t& b, size_t& e)
    {
        const auto number = [&d, end](size_t& at, const bool keep, uint64_t& v)
        {
            if (at >= end || d[at] == 0)
                return false;
            int width = 1;
            uint8_t mask = 0x80;
            while (!(d[at] & mask))
            {
                mask >>= 1;
                ++width;
            }
            if (at + width > end)
                return false;
            v = keep ? d[at] : d[at] & (mask - 1);
            for (int k = 1; k < width; ++k) v = v << 8 | d[at + k];
            at += width;
            return true;
        };
        uint64_t idv = 0, len = 0;
        size_t at = i;
        if (!number(at, true, idv) || !number(at, false, len) || len > end - at)
            return false;
        id = static_cast<uint32_t>(idv);
        b = at;
        e = at + static_cast<size_t>(len);
        i = e;
        return true;
    };
    const auto uintOf = [&d](const size_t b, const size_t e)
    {
        uint64_t v = 0;
        for (size_t k = b; k < e && k < b + 8; ++k) v = v << 8 | d[k];
        return v;
    };

    // The Tag elements of every Tags element, in file order. A file can hold several Tags elements (RFC 9559 gives
    // them no maxOccurs; 6.8 has an editor write a new one at the end): only the first was read, and the output lost
    // the tags of the others. A writer may also store a Tags element twice for safety, as RFC 8794 (11.1.17) lets it
    // store an Identically Recurring Element such as the Tracks; Tags is not declared one, but a copy identical in
    // storage says nothing new, and the first instance is the one to use. So a Tag that an earlier Tags element holds
    // byte for byte is taken once (the tags of a track would be written twice otherwise). Within one Tags element
    // nothing is left out, as before. Section 23.2's rule that a new Tags element resets the ones before is for a live
    // stream's Tags between the clusters, which have no SeekHead entry and are not read here.
    std::set<std::vector<uint8_t>, ByteVectorLess> earlier;
    for (const auto& [body, size] : tagsElements)
    {
        if (size <= 0 || size > (64 << 20))
            continue;
        d.resize(static_cast<size_t>(size));
        f.seek(body);
        if (f.read(d.data(), static_cast<uint32_t>(d.size())) != static_cast<int>(d.size()))
            continue;
        std::vector<std::vector<uint8_t>> here;
        size_t i = 0;
        uint32_t id = 0;
        size_t b = 0, e = 0;
        for (size_t tagStart = 0; element(i, d.size(), id, b, e); tagStart = i)
        {
            if (id != kIdTag)
                continue;
            std::vector<uint8_t> raw(d.begin() + static_cast<std::ptrdiff_t>(tagStart),
                                     d.begin() + static_cast<std::ptrdiff_t>(e));
            if (earlier.find(raw) != earlier.end())
                continue;
            here.push_back(std::move(raw));
            std::vector<uint64_t> trackUids;
            bool aboutOther = false;
            SourceTrackTag tag;
            std::vector<std::pair<std::string, std::vector<uint8_t>>> simple;  // name, the whole element
            std::string statistics;
            int64_t numberOfBytes = -1;
            size_t j = b;
            uint32_t cid = 0;
            size_t cb = 0, ce = 0;
            while (element(j, e, cid, cb, ce))
            {
                if (cid == kIdTargets)
                {
                    size_t k = cb;
                    uint32_t tid = 0;
                    size_t tb = 0, te = 0;
                    size_t tstart = k;
                    while (element(k, ce, tid, tb, te))
                    {
                        const uint64_t value = uintOf(tb, te);
                        if (tid == kIdTagTrackUID)
                        {
                            if (value)
                                trackUids.push_back(value);
                        }
                        else
                        {
                            if ((tid == 0x63C9 || tid == 0x63C4 || tid == 0x63C6) && value)
                                aboutOther = true;  // TagEditionUID, TagChapterUID, TagAttachmentUID
                            tag.targetsRest.insert(tag.targetsRest.end(),
                                                   d.begin() + static_cast<std::ptrdiff_t>(tstart),
                                                   d.begin() + static_cast<std::ptrdiff_t>(te));
                        }
                        tstart = k;
                    }
                }
                else if (cid == kIdSimpleTag)
                {
                    std::string name, value;
                    size_t k = cb;
                    uint32_t sid = 0;
                    size_t sb = 0, se = 0;
                    while (element(k, ce, sid, sb, se))
                        if (sid == kIdTagName)
                            name.assign(d.begin() + static_cast<std::ptrdiff_t>(sb),
                                        d.begin() + static_cast<std::ptrdiff_t>(se));
                        else if (sid == kIdTagString)
                            value.assign(d.begin() + static_cast<std::ptrdiff_t>(sb),
                                         d.begin() + static_cast<std::ptrdiff_t>(se));
                    if (name == "_STATISTICS_TAGS")
                        statistics = " " + value + " ";
                    else if (name == "NUMBER_OF_BYTES" && !value.empty() && value.size() < 19 &&
                             value.find_first_not_of("0123456789") == std::string::npos)
                        numberOfBytes = strToInt64(value.c_str());
                }
            }
            if (trackUids.empty() || aboutOther)
                continue;
            if (bytes && numberOfBytes >= 0)
                for (const uint64_t uid : trackUids) (*bytes)[uid] = numberOfBytes;
            // The SimpleTags again, now that the list of statistics tags is known, each as it stands
            j = b;
            size_t start = j;
            while (element(j, e, cid, cb, ce))
            {
                if (cid == kIdSimpleTag)
                {
                    std::string name;
                    size_t k = cb;
                    uint32_t sid = 0;
                    size_t sb = 0, se = 0;
                    while (element(k, ce, sid, sb, se))
                        if (sid == kIdTagName)
                            name.assign(d.begin() + static_cast<std::ptrdiff_t>(sb),
                                        d.begin() + static_cast<std::ptrdiff_t>(se));
                    // Also the statistics a writer leaves without naming them in _STATISTICS_TAGS, as a DURATION some
                    // muxers write for each track: kept, it gave the source's length to a cut output.
                    const bool isStatistics =
                        name.rfind("_STATISTICS_", 0) == 0 ||
                        (!name.empty() && statistics.find(" " + name + " ") != std::string::npos) ||
                        name == "DURATION" || name == "BPS" || name == "NUMBER_OF_FRAMES" || name == "NUMBER_OF_BYTES";
                    if (!isStatistics)
                        tag.simpleTags.insert(tag.simpleTags.end(), d.begin() + static_cast<std::ptrdiff_t>(start),
                                              d.begin() + static_cast<std::ptrdiff_t>(ce));
                }
                start = j;
            }
            if (tag.simpleTags.empty())
                continue;
            for (const uint64_t uid : trackUids) out[uid].push_back(tag);
        }
        earlier.insert(here.begin(), here.end());
    }
    return out;
}

void MatroskaDemuxer::loadAttachments(const std::string& fileName)
{
    File f;
    if (!f.open(fileName.c_str(), File::ofRead))
        return;

    const int64_t fileSize = f.size();
    EbmlScan scan(f);

    // Every AttachedFile inside one Attachments element.
    auto readAttachments = [&](const int64_t body, const int64_t size)
    {
        const int64_t attEnd = body + size;
        scan.pos = body;
        while (scan.pos < attEnd)
        {
            uint32_t fileId = 0;
            int64_t fileSizeField = 0, fileBody = 0;
            if (!scan.readElement(fileId, fileSizeField, fileBody))
                break;
            if (fileId == kIdAttachedFile)
            {
                MatroskaAttachment att;
                const int64_t save = scan.pos;
                scan.pos = fileBody;
                if (scanAttachedFile(scan, fileBody + fileSizeField, att.name, att.dataPos, att.dataSize) &&
                    !att.name.empty() && att.dataSize > 0)
                    m_attachments.push_back(att);
                scan.pos = save;
            }
            scan.pos = fileBody + fileSizeField;
        }
    };

    // A fixed width big endian number out of an element's body.
    auto readUInt = [&](const int64_t at, const int64_t width, uint64_t& out) -> bool
    {
        if (width <= 0 || width > 8)
            return false;
        uint8_t buf[8] = {0};
        scan.f.seek(at);
        if (scan.f.read(buf, static_cast<uint32_t>(width)) != static_cast<int>(width))
            return false;
        out = 0;
        for (int i = 0; i < static_cast<int>(width); ++i) out = (out << 8) | buf[i];
        return true;
    };

    // Read one SeekHead. Returns where it says the attachments are, as an offset from the start of
    // the segment's data, or 0 if it does not name them. A writer may keep the front index small and
    // point at a fuller one elsewhere, so a SeekHead naming another SeekHead is reported separately.
    auto readSeekHead = [&](const int64_t body, const int64_t size, int64_t& nextSeekHead) -> int64_t
    {
        int64_t attAt = 0;
        nextSeekHead = 0;
        const int64_t end = body + size;
        scan.pos = body;
        while (scan.pos < end)
        {
            uint32_t id = 0;
            int64_t sz = 0, b = 0;
            if (!scan.readElement(id, sz, b))
                break;
            if (id == kIdSeek)
            {
                uint64_t seekId = 0, seekPos = 0;
                bool haveId = false, havePos = false;
                const int64_t entryEnd = b + sz;
                const int64_t resume = b + sz;
                scan.pos = b;
                while (scan.pos < entryEnd)
                {
                    uint32_t eid = 0;
                    int64_t esz = 0, eb = 0;
                    if (!scan.readElement(eid, esz, eb))
                        break;
                    // A SeekID carries the element id with its marker bit, which is how the
                    // kId constants are written, so the two compare directly.
                    if (eid == kIdSeekID)
                        haveId = readUInt(eb, esz, seekId);
                    else if (eid == kIdSeekPosition)
                        havePos = readUInt(eb, esz, seekPos);
                    scan.pos = eb + esz;
                }
                if (haveId && havePos)
                {
                    if (seekId == kIdAttachments)
                        attAt = static_cast<int64_t>(seekPos);
                    else if (seekId == kIdSeekHead)
                        nextSeekHead = static_cast<int64_t>(seekPos);
                }
                scan.pos = resume;
                continue;
            }
            scan.pos = b + sz;
        }
        return attAt;
    };

    // Where the segment's data begins. Every SeekPosition is measured from there.
    int64_t segmentData = -1;
    int64_t segmentEnd = fileSize;
    while (scan.pos < fileSize)
    {
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        if (!scan.readElement(id, size, body))
            break;
        if (id == kIdSegment)
        {
            segmentData = body;
            segmentEnd = (size > 0 && body + size <= fileSize) ? body + size : fileSize;
            break;
        }
        scan.pos = body + size;
    }

    bool sawSeekHead = false;
    int64_t attAt = 0;

    if (segmentData >= 0)
    {
        // Only the head of the segment, as far as the first cluster. Everything that says where
        // things are lives before the media, so this stops the moment the media starts.
        int64_t nextSeekHead = 0;
        scan.pos = segmentData;
        while (scan.pos < segmentEnd)
        {
            uint32_t id = 0;
            int64_t size = 0, body = 0;
            if (!scan.readElement(id, size, body))
                break;
            if (id == kIdCluster)
                break;
            if (id == kIdSeekHead)
            {
                sawSeekHead = true;
                int64_t nested = 0;
                const int64_t at = readSeekHead(body, size, nested);
                if (at > 0)
                    attAt = at;
                if (nested > 0)
                    nextSeekHead = nested;
            }
            else if (id == kIdAttachments)
            {
                // Written before the media, so it is already here.
                readAttachments(body, size);
                f.close();
                attachments_parsed = true;
                m_attachmentSource = fileName;
                return;
            }
            scan.pos = body + size;
        }

        // One level of "the index you want is over there".
        if (attAt == 0 && nextSeekHead > 0)
        {
            scan.pos = segmentData + nextSeekHead;
            uint32_t id = 0;
            int64_t size = 0, body = 0;
            if (scan.readElement(id, size, body) && id == kIdSeekHead)
            {
                int64_t ignored = 0;
                attAt = readSeekHead(body, size, ignored);
            }
        }
    }

    if (attAt > 0)
    {
        scan.pos = segmentData + attAt;
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        if (scan.readElement(id, size, body) && id == kIdAttachments)
            readAttachments(body, size);
    }
    else if (!sawSeekHead)
    {
        // No index at all. Nothing for it but the old walk, stepping over clusters by their
        // declared size. Rare, and the only case that still pays for it.
        int64_t segEnd = segmentEnd;
        bool inSegment = false;
        scan.pos = 0;
        while (scan.pos < fileSize)
        {
            uint32_t id = 0;
            int64_t size = 0, body = 0;
            if (!scan.readElement(id, size, body))
                break;

            if (id == kIdSegment)
            {
                inSegment = true;
                segEnd = (size > 0 && body + size <= fileSize) ? body + size : fileSize;
                scan.pos = body;
                continue;
            }

            if (id == kIdAttachments)
            {
                readAttachments(body, size);
                scan.pos = body + size;
                continue;
            }

            scan.pos = body + size;
            if (inSegment && scan.pos >= segEnd)
                break;
        }
    }

    f.close();
    attachments_parsed = true;
    m_attachmentSource = fileName;
}

// --------------------------- where the video starts and ends ---------------------------
//
// A join ("a.mkv"+"b.mkv") puts the next file where the VIDEO of the file before it ends. The video reader counts
// frames, so the next file's first picture follows the last picture of the one before, whatever else that file
// carries. Its Duration is where its longest track ends, and on a DVD rip that is often a subtitle: on one joined
// here, the second part's pictures sit 1.03 s before the place its Duration gives, measured frame by frame on the
// output. METADemuxer::getChapters places the chapters of each part from these two numbers, and the listing prints
// them for the window, which does the same.
//
// Neither needs the media read. The start is the earliest timestamp among the first group of pictures, which is not
// always the first block: an open group begins with an I-frame that is shown after the B-frames stored behind it.
// The end is the latest time a picture is still shown. The Cues say where the cluster of the last keyframe is, and
// only the clusters from there on are read, a few hundred KB on the files measured. A file without Cues gives false,
// and the callers keep to its Duration, as before.
//
// On a handle of its own, for the reason given for the attachments above.
bool MatroskaDemuxer::getVideoSpanNano(int64_t& startNano, int64_t& endNano)
{
    static constexpr int64_t MAX_CUES_SIZE = 64 * 1024 * 1024;
    static constexpr int FIRST_GROUP_BLOCKS = 64;
    // The first group is in the first cluster or two. The bound keeps a track that hardly ever has a picture from
    // making this walk the whole file.
    static constexpr int FIRST_GROUP_CLUSTERS = 16;

    const MatroskaTrack* video = nullptr;
    for (int i = 0; i < num_tracks && video == nullptr; i++)
        if (tracks[i]->type == MatroskaTrackType::VIDEO)
            video = tracks[i];
    File f;
    if (video == nullptr || m_sourceName.empty() || !f.open(m_sourceName.c_str(), File::ofRead))
        return false;
    const int64_t fileSize = f.size();
    const auto scale = static_cast<int64_t>(m_timestampScale > 0 ? m_timestampScale : 1000000);  // nanoseconds per unit
    EbmlScan scan(f);

    // The segment, and in its head where the Cues are and where the first cluster begins.
    int64_t segmentData = -1;
    int64_t segmentEnd = fileSize;
    while (segmentData < 0 && scan.pos < fileSize)
    {
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        if (!scan.readElement(id, size, body))
            return false;
        if (id == kIdSegment)
        {
            segmentData = body;
            segmentEnd = (size > 0 && size <= fileSize - body) ? body + size : fileSize;
        }
        scan.pos = body + size;
    }
    int64_t cues = -1, nextSeekHead = -1, firstCluster = -1;
    scan.pos = segmentData;
    while (segmentData >= 0 && scan.pos < segmentEnd)
    {
        const int64_t at = scan.pos;
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        if (!scan.readElement(id, size, body))
            break;
        if (id == kIdCluster)
        {
            firstCluster = at;
            break;
        }
        if (id == kIdCues)
            cues = at - segmentData;
        else if (id == kIdSeekHead)
            readSeekPositions(scan, body, size, cues, nextSeekHead);
        scan.pos = body + size;
    }
    if (cues < 0 && nextSeekHead > 0)  // one level of "the index you want is over there", as for the attachments
    {
        scan.pos = segmentData + nextSeekHead;
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        int64_t ignored = -1;
        if (scan.readElement(id, size, body) && id == kIdSeekHead)
            readSeekPositions(scan, body, size, cues, ignored);
    }
    if (firstCluster < 0 || cues < 0)
        return false;

    // The start: the earliest picture of the first group, up to the second keyframe. For MPEG-1 and MPEG-2 a keyframe
    // is a run of key blocks (mpegFirstShown): an I picture stored as two key blocks, one per field, ended the walk
    // at its second field, before the B pictures shown ahead of it. Such a file of 25 fps with two of them, joined
    // after the same file stored with a block per frame, was listed as starting 80 ms late, and in the join its sound
    // came 96 ms early against that of the control, the file joined after itself (-16 ms, from the sound frames at
    // the seam). The walk starts at the first block, not at the first sequence header
    // as for the start of the sound in a file of its own (loadTrackExtras): this start is that of a file joined after
    // another, whose reader goes on into it and shows its blocks from the first (mpegFirstShown).
    int64_t start = 0;
    int blocks = 0, keyframes = 0;
    if (mpegVideo(video))
    {
        int64_t time = 0;
        if (mpegFirstShown(scan, firstCluster, segmentEnd, FIRST_GROUP_CLUSTERS, video->num, false, time))
        {
            start = time * scale;
            blocks = 1;
        }
    }
    else
        walkTrackBlocks(scan, firstCluster, segmentEnd, FIRST_GROUP_CLUSTERS, video->num,
                        [&](const int64_t time, int64_t, const bool key, int)
                        {
                            if (key && ++keyframes == 2)
                                return false;
                            if (blocks == 0 || time * scale < start)
                                start = time * scale;
                            return ++blocks < FIRST_GROUP_BLOCKS;
                        });

    // The cluster of the last keyframe the Cues give for the video track.
    std::vector<uint8_t> index;
    {
        scan.pos = segmentData + cues;
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        if (blocks == 0 || !scan.readElement(id, size, body) || id != kIdCues || size <= 0 ||
            size > MAX_CUES_SIZE || size > segmentEnd - body)
            return false;
        index.resize(static_cast<size_t>(size));
        f.seek(body);
        if (f.read(index.data(), static_cast<uint32_t>(size)) != static_cast<int>(size))
            return false;
    }
    int64_t lastKeyCluster = -1;
    EbmlMem cuesBody{index.data(), index.data() + index.size()};
    uint32_t pointId = 0;
    int64_t pointSize = 0;
    while (cuesBody.element(pointId, pointSize))
    {
        EbmlMem point{cuesBody.p, cuesBody.p + pointSize};
        cuesBody.p += pointSize;
        uint32_t positionsId = 0;
        int64_t positionsSize = 0;
        while (pointId == kIdCuePoint && point.element(positionsId, positionsSize))
        {
            EbmlMem positions{point.p, point.p + positionsSize};
            point.p += positionsSize;
            int64_t track = -1, cluster = -1;
            uint32_t fieldId = 0;
            int64_t fieldSize = 0;
            while (positionsId == kIdCueTrackPositions && positions.element(fieldId, fieldSize))
            {
                if (fieldId == kIdCueTrack)
                    track = static_cast<int64_t>(positions.uintBody(fieldSize));
                else if (fieldId == kIdCueClusterPosition)
                    cluster = static_cast<int64_t>(positions.uintBody(fieldSize));
                positions.p += fieldSize;
            }
            if (track == video->num && cluster > lastKeyCluster)
                lastKeyCluster = cluster;
        }
    }
    if (lastKeyCluster < 0)
        return false;

    // The end: from that cluster on, the latest time a picture is still shown. A block without a BlockDuration lasts
    // the track's DefaultDuration; where there is neither, the shortest step between two pictures stands in.
    std::vector<std::pair<int64_t, int64_t>> pictures;  // timestamp and duration in nanoseconds, -1 when not known
    walkTrackBlocks(scan, segmentData + lastKeyCluster, segmentEnd, INT_MAX, video->num,
                    [&](const int64_t time, const int64_t duration, bool, const int laces)
                    {
                        int64_t lasts = -1;
                        if (duration >= 0)
                            lasts = duration * scale;
                        else if (video->default_duration > 0)
                            lasts = static_cast<int64_t>(video->default_duration) * laces;
                        pictures.emplace_back(time * scale, lasts);
                        return true;
                    });
    if (pictures.empty())
        return false;
    std::vector<int64_t> times;
    for (const auto& picture : pictures) times.push_back(picture.first);
    std::sort(times.begin(), times.end());
    int64_t step = 0;
    for (size_t i = 1; i < times.size(); ++i)
        if (times[i] > times[i - 1] && (step == 0 || times[i] - times[i - 1] < step))
            step = times[i] - times[i - 1];
    int64_t end = 0;
    for (const auto& [time, lasts] : pictures)
        if (time + (lasts >= 0 ? lasts : step) > end)
            end = time + (lasts >= 0 ? lasts : step);
    if (end <= start)
        return false;
    startNano = start > 0 ? start : 0;
    endNano = end;
    return true;
}

// ** FFMPEG IS GIVEN THE TRACK BY ITS PLACE AMONG THE STREAMS IT MAKES. ** ffmpeg gives the streams of a Matroska
// file no id, so a converted track (audioConvert) is named by its place; ffmpeg leaves out the entries of another type
// (complex, logo, buttons, control) and those without a CodecID, which tsMuxeR numbers: with such an entry before it,
// the track after it was taken.
int MatroskaDemuxer::getStreamPlace(const int pid) const
{
    const auto kept = [&](const int i)
    {
        const auto type = m_rawTrackType.find(i);
        const int64_t t = type == m_rawTrackType.end() ? 0 : type->second;
        if (!(t == 1 || t == 2 || t == 0x11 || t == 0x21) || !tracks[i] || !tracks[i]->codec_id)
            return false;
        // ffmpeg leaves out an entry whose CodecID does not fit its type: A_ for sound, V_ for video, S_ or D_
        // for subtitles and metadata (an empty CodecID fits none)
        const char letter = tracks[i]->codec_id[0];
        return t == 1 ? letter == 'V' : t == 2 ? letter == 'A' : letter == 'S' || letter == 'D';
    };
    if (pid < 1 || pid > num_tracks || !kept(pid - 1))
        return -1;
    int place = 0;
    for (int i = 0; i < pid - 1; ++i)
        if (kept(i))
            ++place;
    return place;
}

// ------------- need to be implemented --------------

int MatroskaDemuxer::simpleDemuxBlock(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize)
{
    for (int acceptedPID : acceptedPIDs) demuxedData[acceptedPID];
    if (m_takenPids != acceptedPIDs)
        m_takenPids = acceptedPIDs;

    MediaPacket packet;
    uint32_t demuxedSize = 0;
    int64_t reframed = 0;  // see SubTrackFilter::takeReframedBytes
    discardSize = 0;
    while (demuxedSize < m_fileBlockSize)
    {
        const int readRez = readPacket(packet);
        if (readRez == BufferedReader::DATA_EOF)
        {
            handOnHoles(true);
            sayLeftHoles(true);
            // what a filter still holds (the last pictures of a made Dolby Vision layer), once
            if (!m_demuxEnded)
                for (const auto& [filterPid, filter] : m_pidFilters)
                {
                    filter->flush(demuxedData, acceptedPIDs);
                    reframed += filter->takeReframedBytes();
                }
            m_demuxEnded = true;
            discardSize = m_processedBytes - m_lastProcessedBytes - demuxedSize + reframed;
            m_lastProcessedBytes = m_processedBytes;
            return readRez;
        }

        // the first packet of a later file of a plain join: that file begins here in the data of each track
        if (!m_joinPacketMarks.empty() && m_deliveredPackets - 1 >= m_joinPacketMarks.front())
        {
            m_joinPacketMarks.erase(m_joinPacketMarks.begin());
            for (const int pid : acceptedPIDs)
                if (m_pidFilters.find(pid) == m_pidFilters.end())
                    m_joinStartBytes[pid].push_back(m_handedBytes[pid]);
        }
        // the picture after lost blocks (noteSkip): the marks its reader goes on at its own time by
        if (!m_videoBlocksQueued.empty() && m_deliveredPackets - 1 >= m_videoBlocksQueued.front().packet)
        {
            const VideoBlock block = m_videoBlocksQueued.front();
            m_videoBlocksQueued.pop_front();
            if (block.packet == m_deliveredPackets - 1 && m_gapVideoTrack >= 0 &&
                packet.trackNo == m_gapVideoTrack + 1 &&
                acceptedPIDs.find(packet.trackNo) != acceptedPIDs.end() &&
                m_pidFilters.find(packet.trackNo) == m_pidFilters.end())
                markVideoBlock(packet.trackNo, block);
            // a block passed on without its marks takes none later
            m_holeMarks.erase(m_holeMarks.begin(), m_holeMarks.upper_bound(block.id));
        }
        // a gap the reader places by the data (noteSoundGap): the block after it begins here in the data of its track,
        // or, where the track's data is made anew on the way (a filter), at its time
        if (const auto placed = m_placedGaps.find(packet.trackNo); placed != m_placedGaps.end())
            while (!placed->second.empty() && m_deliveredPackets - 1 >= placed->second.front().packet)
            {
                const PlacedGap& gap = placed->second.front();
                if (m_pidFilters.find(packet.trackNo) != m_pidFilters.end())
                {
                    if (gap.gapNs != HOLE_MARK)  // a filter makes the data anew: no byte of the source to tell
                        m_timeGaps[packet.trackNo].emplace_back(gap.atNs, gap.gapNs);
                }
                else if (acceptedPIDs.find(packet.trackNo) != acceptedPIDs.end())
                    m_soundJumps[packet.trackNo].push_back(
                        TimeJump{m_handedBytes[packet.trackNo], gap.toNs, gap.atNs, gap.gapNs});
                placed->second.pop_front();
            }
        auto itr = m_pidFilters.find(packet.trackNo);
        if (itr != m_pidFilters.end())
        {
            // the sub tracks count what the filter hands them, so that a later file of a join begins at its byte
            std::vector<std::pair<int, size_t>> subSizes;
            for (const int pid : acceptedPIDs)
                if (SubTrackFilter::isSubTrack(pid) && (pid >> 16) == packet.trackNo)
                    subSizes.emplace_back(pid, demuxedData[pid].size());
            demuxedSize += itr->second->demuxPacket(demuxedData, acceptedPIDs, packet);
            reframed += itr->second->takeReframedBytes();
            for (const auto& [pid, size] : subSizes)
                m_handedBytes[pid] += static_cast<int64_t>(demuxedData[pid].size()) - static_cast<int64_t>(size);
        }
        else
        {
            if (acceptedPIDs.find(packet.trackNo) != acceptedPIDs.end())
            {
                MemoryBlock& vect = demuxedData[packet.trackNo];
                if (packet.payloadSize > 0)
                    vect.append(packet.payload, packet.payloadSize);
                if (packet.payloadSize > 0)
                    m_handedBytes[packet.trackNo] += packet.payloadSize;
                demuxedSize += packet.payloadSize;
            }
        }
    }
    discardSize = m_processedBytes - m_lastProcessedBytes - demuxedSize + reframed;
    m_lastProcessedBytes = m_processedBytes;
    return 0;
}

// Read one attached file's bytes now. The caller position is saved and restored, including the
// cached element id, because unlike the header parse this can be called at any point.
bool MatroskaDemuxer::getAttachment(const std::string& name, std::vector<uint8_t>& out)
{
    const MatroskaAttachment* found = nullptr;
    for (const auto& att : m_attachments)
        if (att.name == name)
            found = &att;
    if (found == nullptr || found->dataSize <= 0)
        return false;

    // Again on a handle of its own. The demuxer's reader is left exactly where it was.
    File f;
    if (!f.open(m_attachmentSource.c_str(), File::ofRead))
        return false;
    // ** THE DATA OF AN ATTACHMENT MUST BE IN THE FILE. ** The length of FileData was taken as it stood, up to 2^56,
    // and as much memory was filled before the read; a length of 4 GiB was cut to 0 for the read, so 4 GiB of zeros
    // were the attachment. A length that reaches past the end of the file, or past what one read can return (2 GiB),
    // is now an attachment that cannot be read, as one that the end of the file cuts off.
    if (found->dataPos < 0 || found->dataSize > f.size() - found->dataPos || found->dataSize > INT_MAX)
        return false;
    out.resize(static_cast<size_t>(found->dataSize));
    f.seek(found->dataPos);
    const bool ok = f.read(out.data(), static_cast<uint32_t>(found->dataSize)) == static_cast<int>(found->dataSize);
    f.close();
    if (!ok)
        out.clear();
    return ok;
}

void MatroskaDemuxer::getTrackList(std::map<int32_t, TrackInfo>& trackList)
{
    for (int i = 0; i < num_tracks; i++)
    {
        trackList[i + 1] = TrackInfo(getTrackType(tracks[i]), tracks[i]->language, 0, 0,
                                     (tracks[i]->flags & kTrackFlagDefault) ? 1 : 0);
        trackList[i + 1].m_langBCP47 = tracks[i]->languageBCP47;
        if (const auto extras = m_trackExtras.find(tracks[i]->num); extras != m_trackExtras.end())
            trackList[i + 1].m_srcParams = extras->second;
        if (tracks[i]->name && tracks[i]->name[0])
            trackList[i + 1].m_srcParams["srcname"] = tracks[i]->name;
        if (tracks[i]->codec_id && tracks[i]->codec_id[0])
            trackList[i + 1].m_srcParams["srccodecid"] = tracks[i]->codec_id;
        if (tracks[i]->codec_id && !strcmp(tracks[i]->codec_id, kCodecV_AV1))
            trackList[i + 1].m_av1Declared = true;
        // A VP9 track's CodecPrivate (profile, level, bit depth, chroma subsampling), which the stream says only in
        // part, for a Matroska output to keep (srcvpxprivate, in hex).
        if (tracks[i]->codec_id && !strcmp(tracks[i]->codec_id, kCodecV_VP9) && tracks[i]->codec_priv &&
            tracks[i]->codec_priv_size > 0)
        {
            static const char* HEX = "0123456789abcdef";
            std::string hex;
            for (int k = 0; k < tracks[i]->codec_priv_size; ++k)
            {
                hex += HEX[tracks[i]->codec_priv[k] >> 4];
                hex += HEX[tracks[i]->codec_priv[k] & 15];
            }
            trackList[i + 1].m_srcParams["srcvpxprivate"] = hex;
        }
        // HE-AAC that the CodecPrivate names (srcaacsbr), for a Matroska output to keep
        if (tracks[i]->codec_id && !strcmp(tracks[i]->codec_id, kCodecA_AAC))
            if (const std::string sbr = AACCodec::sbrParam(tracks[i]->codec_priv, tracks[i]->codec_priv_size);
                !sbr.empty())
                trackList[i + 1].m_srcParams["srcaacsbr"] = sbr;
        // and AAC that an ADTS header cannot describe is refused on a meta line (srcleftout), as it would be written
        // as another kind; the listing keeps it, so that it can be converted
        if (tracks[i]->codec_id && !strcmp(tracks[i]->codec_id, kCodecA_AAC))
            if (const std::string why = AACCodec::adtsProblem(tracks[i]->codec_priv, tracks[i]->codec_priv_size);
                !why.empty())
                trackList[i + 1].m_srcParams["srcleftout"] = why + AACCodec::ADTS_WAY_OUT;
        // The encoder's start-up samples at the start of an AAC track, which CodecDelay says a player drops: its first
        // block is timed that much before the sound it starts. They were muxed with the first picture, and the sound
        // came that much late against it, 21 ms for AAC of 48 kHz, in a transport stream and a Matroska output alike,
        // which carried no CodecDelay. As for the edit list of an MP4 source (srccodecdelay, in ns): the track's times
        // are moved back by it, and a Matroska output says it as CodecDelay again (METADemuxer::addStream).
        // The same for the other codecs, whose times are moved back as those from an MP4 with an edit list: an encoder
        // writes a CodecDelay for AC-3 and E-AC-3 (256 samples, 5 ms), MP2 (481), MP3 (1105, 23 ms), and a DTS-HD file
        // remuxed to Matroska keeps its encoder delay as one (21 ms). Not for Opus, whose reader leaves out the
        // pre-skip that its CodecDelay is, nor Vorbis.
        if (tracks[i]->type == IOContextTrackType::AUDIO && tracks[i]->codec_id && tracks[i]->codecDelayNs > 0 &&
            strcmp(tracks[i]->codec_id, "A_OPUS") != 0 && strcmp(tracks[i]->codec_id, "A_VORBIS") != 0)
            trackList[i + 1].m_srcParams["srccodecdelay"] = std::to_string(tracks[i]->codecDelayNs);
        // DVD or DVB subtitles in a file without video: the frame rate their display sets carry is a guess, which
        // fps= replaces rather than converts from.
        if (const auto* bitmapSub = dynamic_cast<ParsedBitmapSubTrackData*>(tracks[i]->parsed_priv_data);
            bitmapSub && bitmapSub->rateGuessed())
            trackList[i + 1].m_srcParams["srcpgsrate"] = "guessed";
    }
}

// The standard frame rates (MatroskaDemuxer::standardFps)
static constexpr double STANDARD_FPS[] = {
    12.5,           15000.0 / 1001, 15.0, 24000.0 / 1001, 24.0, 25.0,  30000.0 / 1001,  30.0,
    48000.0 / 1001, 48.0,           50.0, 60000.0 / 1001, 60.0, 100.0, 120000.0 / 1001, 120.0};

// Whether a rate is a standard one (MatroskaDemuxer::standardFps), not the mean of pictures of different lengths
static bool isStandardFps(const double fps)
{
    return std::any_of(std::begin(STANDARD_FPS), std::end(STANDARD_FPS),
                       [fps](const double standard) { return std::fabs(fps - standard) < standard * 0.0004; });
}

// The length of a picture at the rate the source's picture times of a video track step at, as its reader takes them, in
// ns (0: no rate given). Without fps= on the track's line: the rate getTrackFps gave the reader (that of the frames
// where DefaultDuration is that of a field), else the DefaultDuration as it stands, unless the reader keeps the
// stream's own rate in its place (MPEGStreamReader::updateFPS): where the container's rate is within a thousandth of
// it, twice it for a stream it takes as interlaced, or a rate the stream's header cannot say (MPEG-2). With fps=
// (setLineFps), which the reader times the pictures at, changing the speed where it is not the stream's own rate: the
// stream's own rate where it gives one, but the container's rate where it is a standard rate that the reader does not
// replace and not twice that one (a rate of fields): a speed change the file states. Taken as the DefaultDuration, a
// rate of fields that the reader of an interlaced stream replaced by its own rate of frames left out every hole of the
// source's picture times (PictureHoles::setRate), and so did a mean DefaultDuration that fps= replaced; taken as
// fps=, so did a change of speed.
// ** THE STREAM'S OWN RATE OF EVERY CODEC THAT KEEPS HOLES. ** The own rate was read for H.264 and MPEG-2 only, and
// from the CodecPrivate only. HEVC, VVC, AV1 or VC-1 with a mean DefaultDuration or none, and fps= that changed the
// speed, were given fps= here while their blocks stepped at the stream's own rate: every hole was closed without a
// line, 750 ms early at the end of 21 s. MPEG-2 without a sequence header in its CodecPrivate, and a DefaultDuration
// its header cannot say, was given the DefaultDuration while its reader kept the rate of the sequence header in its
// blocks: the same. The own rate is read for each of them now, and that of MPEG-2 from its first sequence header in the
// blocks where the CodecPrivate has none. Where none can be read, fps= says nothing of how the block times step:
// they are measured at their own step (0), unless fps= is the container's rate, as the reader takes it without fps=.
int64_t MatroskaDemuxer::readerRateNs(const int track)
{
    if (track == m_readerRateTrack)
        return m_readerRateNs;
    m_readerRateTrack = track;
    m_readerAltNs = 0;
    const auto trackId = static_cast<uint32_t>(track) + 1;
    const MatroskaTrack* t = tracks[track];
    double given = 0.0;  // the container's rate, as the reader takes it (correctFps)
    int64_t containerNs = 0;
    if (const auto fps = m_estimatedFps.find(trackId); fps != m_estimatedFps.end() && fps->second > 0)
    {
        containerNs = std::llround(1e9 / fps->second);
        given = correctFps(fps->second);
    }
    else if (t->default_duration > 0)
    {
        containerNs = static_cast<int64_t>(t->default_duration);
        given = correctFps(1e9 / static_cast<double>(t->default_duration));
    }
    bool interlaced = false;
    const bool mpeg2 = t->codec_id && !strcmp(t->codec_id, kCodecV_MPEG2);
    double streamFps = streamFpsOf(t, interlaced);
    if (streamFps == 0.0 && mpeg2)
        streamFps = mpeg2BlockFps(t, interlaced);  // (a CodecPrivate without a sequence header, or none)
    const double own = correctFps(streamFps);
    const bool hasOwn = own >= 0.1 && own <= 1000.0;  // (a rate no video has is set aside by the reader)
    const bool ownKept =
        hasOwn && given > 0.0 &&
        (std::fabs(given - own) <= own * 0.001 || (interlaced && std::fabs(given - 2 * own) <= 2 * own * 0.001) ||
         (mpeg2 && !std::any_of(std::begin(mpegFpsTable) + 1, std::end(mpegFpsTable),
                                [given](const double rate) { return std::abs(rate - given) < 3e-5; })));
    if (const auto line = m_lineFps.find(trackId); line != m_lineFps.end() && line->second > 0 && hasOwn)
    {
        const bool stated = given > 0.0 && isStandardFps(given) && !ownKept &&
                            std::fabs(given - 2 * own) > 2 * own * 0.001;  // (not a rate of fields)
        m_readerRateNs = stated ? containerNs : std::llround(1e9 / own);
        // (or fps=, where it names the true step of times whose header names another rate: the reader tells which)
        if (!stated)
            m_readerAltNs = std::llround(1e9 / line->second);
    }
    else if (line != m_lineFps.end() && line->second > 0)
        m_readerRateNs = given > 0.0 && std::fabs(given - line->second) <= line->second * 0.001 ? containerNs : 0;
    else
        m_readerRateNs = ownKept ? std::llround(1e9 / own) : containerNs;
    return m_readerRateNs;
}

double MatroskaDemuxer::getTrackFps(const uint32_t trackId)
{
    if (trackId == 0 || static_cast<int>(trackId) > num_tracks)
        return 0.0;
    const MatroskaTrack* track = tracks[trackId - 1];
    // ** A DEFAULTDURATION OF A FIELD. ** A writer that takes the fields of an interlaced stream for its frames gives
    // the duration of a field as DefaultDuration, 16.683 ms for 29.97 fps, whether it stores each field in a block of
    // its own (MPEG-2 field pictures, H.264 PAFF) or the two fields of a frame together. The rate was taken as it
    // stood, 59.94 for a stream of 29.97, and as a rate the container states on purpose it was followed: the video
    // played at twice its speed, its 45 frames in 0.72 s. The times of the blocks say what the pictures are: where
    // they step by a frame of twice the DefaultDuration (a block of one field stepping by half a frame), the rate is
    // that of the frames. Only for the codecs whose blocks can be read as fields (fieldCheckOf: MPEG-2, H.264 that is
    // not frames only); a stream that gives its own rate is also checked against it (MPEGStreamReader::updateFPS).
    if (track->default_duration > 0)
    {
        const double declared = 1000000000.0 / static_cast<double>(track->default_duration);
        if (fieldCheckOf(track).codec == FieldCheck::Codec::NONE || m_sourceName.empty())
            return declared;
        if (const auto known = m_estimatedFps.find(trackId); known != m_estimatedFps.end())
            return known->second;
        double fps = declared;
        bool fields = false;
        double spacingNs = 0.0;
        size_t count = 0;
        bool progressive = false;
        if (measureBlockTimes(track, fields, spacingNs, count, &progressive) && !progressive)
        {
            const double frameNs = spacingNs * (fields ? 2 : 1);
            const double twice = 2.0 * static_cast<double>(track->default_duration);
            if (std::fabs(frameNs - twice) < twice * 0.01)
            {
                fps = standardFps(declared / 2);
                LTRACE(LT_INFO, 2,
                       "Track " << trackId << " gives the duration of a field as its DefaultDuration ("
                                << static_cast<double>(track->default_duration) / 1e6 << " ms), and its blocks "
                                << (fields ? "hold a field each" : "hold frames") << ": taken as " << fps
                                << " fps, the rate of its frames. fps= on the track's line sets another.");
            }
        }
        m_estimatedFps[trackId] = fps;
        return fps;
    }

    // A video track without DefaultDuration, as many WebM files have: the frame rate was taken to be 25 and every
    // picture retimed to it. The mean spacing of its first pictures says it instead: their times sorted, since pictures
    // are stored in decoding order, and taken from first to last, so that times rounded to the millisecond cancel out.
    // A track whose rate varies gets its mean rate.
    if (track->type != MatroskaTrackType::VIDEO || m_sourceName.empty())
        return 0.0;
    if (const auto known = m_estimatedFps.find(trackId); known != m_estimatedFps.end())
        return known->second;
    double fps = 0.0;
    bool fields = false;
    double spacingNs = 0.0;
    size_t count = 0;
    if (measureBlockTimes(track, fields, spacingNs, count))
    {
        fps = standardFps(1e9 / spacingNs / (fields ? 2 : 1));
        LTRACE(LT_INFO, 2,
               "Track " << trackId << " gives no frame rate (DefaultDuration). Taken from the times of its first "
                        << count << (fields ? " fields, a block for each" : " pictures") << ": " << fps
                        << " fps. fps= on the track's line sets another.");
    }
    m_estimatedFps[trackId] = fps;
    return fps;
}

// The rate the times stand for: a standard one within 0.04 % (240 pictures rounded to the millisecond are out by
// about 0.013 % at most; 29.97 and 30 are 0.1 % apart).
double MatroskaDemuxer::standardFps(double fps)
{
    for (const double standard : STANDARD_FPS)
        if (std::fabs(fps - standard) < standard * 0.0004)
            fps = standard;
    return fps;
}

// The mean step of the times of the first blocks of a video track, in ns, how many distinct times it is taken from,
// and whether each of its first blocks holds one field picture with a time of its own (fields). progressive: an MPEG-2
// track whose first sequence extension in its blocks says progressive_sequence (a file without CodecPrivate)
bool MatroskaDemuxer::measureBlockTimes(const MatroskaTrack* track, bool& fields, double& spacingNs, size_t& count,
                                        bool* progressive)
{
    static constexpr size_t PICTURES = 240;
    fields = false;
    spacingNs = 0.0;
    count = 0;
    if (progressive)
        *progressive = false;
    SegmentFacts facts;
    File f;
    if (!readSegmentFacts(m_sourceName, facts) || facts.firstCluster <= 0 ||
        !f.open(m_sourceName.c_str(), File::ofRead))
        return false;
    EbmlScan scan(f);
    std::vector<int64_t> times;
    // MPEG-2 and H.264 coded as fields can be stored with a block for each field, whose times are then those of
    // the fields: the MPEG-2 test stream of 25 fps so stored, with no DefaultDuration, was taken to be of 50 fps
    // and muxed at twice its speed, its 38 frames in 0.74 s; H.264 of 29.97 with no timing in its SPS, so stored,
    // was taken to be of 59.438 fps, its 5.4 s in 2.8 s. The rate is halved where each of the first FIELD_BLOCKS
    // blocks holds one field picture (holdsOneField).
    static constexpr size_t FIELD_BLOCKS = 16;
    // A walk that stops before the track ends has the B pictures of its last pictures still to come, shown before
    // the I or P picture read last: the times after the earliest of the last REORDER_BLOCKS blocks read are left
    // out, as not all the pictures between them were read. With them, the mean spacing of the first 240 fields of
    // that H.264 stream was that of 59.438 fps, not 59.94.
    static constexpr size_t REORDER_BLOCKS = 32;
    const FieldCheck check = fieldCheckOf(track);
    size_t fieldBlocks = 0;
    walkTrackBlocks(
        scan, facts.firstCluster, facts.segmentEnd, 256, track->num,
        [&](const int64_t time, int64_t, bool, int, const int64_t frameAt, const int64_t frameSize)
        {
            if (check.codec != FieldCheck::Codec::NONE && times.size() < FIELD_BLOCKS && fieldBlocks == times.size() &&
                holdsOneField(scan.f, check, frameAt, frameSize))
                fieldBlocks++;
            if (progressive && !*progressive && times.size() < FIELD_BLOCKS && check.codec == FieldCheck::Codec::MPEG2)
                *progressive = mpeg2ProgressiveIn(scan.f, frameAt, frameSize);
            times.push_back(time);
            return times.size() < PICTURES;
        });
    fields = fieldBlocks >= 8 && fieldBlocks == (std::min)(times.size(), FIELD_BLOCKS);
    // Halved only where the field blocks carry times of their own. A writer may give both fields of a frame the
    // frame's time, and the distinct times are then those of the frames already: halved, a 29.97 H.264 stream so
    // stored (each field a block, the second on the first one's time) came out at 14.985 fps and played at half
    // speed, 11.0 s for 5.5 s. Its first 16 blocks hold 8 distinct times; fields with times of their own hold 16.
    if (fields)
    {
        std::vector<int64_t> first(times.begin(), times.begin() + static_cast<std::ptrdiff_t>(fieldBlocks));
        std::sort(first.begin(), first.end());
        const size_t distinct = static_cast<size_t>(std::unique(first.begin(), first.end()) - first.begin());
        fields = distinct * 4 > fieldBlocks * 3;
    }
    if (times.size() == PICTURES)
    {
        const int64_t complete = *std::min_element(times.end() - REORDER_BLOCKS, times.end());
        times.erase(std::remove_if(times.begin(), times.end(), [&](const int64_t t) { return t > complete; }),
                    times.end());
    }
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    if (times.size() < 8 || times.back() <= times.front())
        return false;
    spacingNs = static_cast<double>(times.back() - times.front()) * static_cast<double>(facts.timestampScale) /
                static_cast<double>(times.size() - 1);
    count = times.size();
    return true;
}

// Whether the elements from a position on are top-level elements of a segment, each of a known size and the last one
// ending where the segment does: at most MAX_ELEMENTS of them.
static bool topLevelUpTo(EbmlScan& scan, int64_t pos, const int64_t segmentEnd)
{
    static constexpr int MAX_ELEMENTS = 64;
    for (int i = 0; i < MAX_ELEMENTS && pos < segmentEnd; ++i)
    {
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        scan.pos = pos;
        if (!scan.readElement(id, size, body) || scan.sizeUnknown || size > segmentEnd - body)
            return false;
        if (id != kIdTags && id != kIdAttachments && id != kIdChapters && id != kIdSeekHead && id != kIdVoid &&
            id != kIdInfo && id != kIdTracks && id != kIdCluster && id != kIdCues)
            return false;
        pos = body + size;
    }
    return pos == segmentEnd;
}

// Whether another segment, or the EBML header of another file, is among the MAX_ELEMENTS elements from a position on.
static bool segmentFollows(EbmlScan& scan, int64_t pos, const int64_t fileSize)
{
    static constexpr int MAX_ELEMENTS = 64;
    for (int i = 0; i < MAX_ELEMENTS && pos < fileSize; ++i)
    {
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        scan.pos = pos;
        if (!scan.readElement(id, size, body))
            return false;
        if (id == kIdEBML || id == kIdSegment)
            return true;
        if (scan.sizeUnknown || size > fileSize - body)
            return false;
        pos = body + size;
    }
    return false;
}

// The cue points of one track in the body of a Cues element, in the order they stand there: the time, in ticks, and the
// position of the cluster, counted from the start of the segment's data. false where the body cannot be read.
static bool readCuePoints(const std::vector<uint8_t>& cues, const int64_t track,
                          std::vector<std::pair<uint64_t, uint64_t>>& points)
{
    points.clear();
    EbmlMem point{cues.data(), cues.data() + cues.size()};
    while (point.p < point.end)
    {
        uint32_t id = 0;
        int64_t size = 0;
        if (!point.element(id, size))
            return false;
        const uint8_t* next = point.p + size;
        if (id == kIdCuePoint)
        {
            EbmlMem field{point.p, next};
            uint64_t time = 0, cluster = 0;
            bool timed = false, ours = false;
            while (field.p < field.end)
            {
                uint32_t fid = 0;
                int64_t fsize = 0;
                if (!field.element(fid, fsize))
                    return false;
                if (fid == kIdCueTime)
                {
                    time = field.uintBody(fsize);
                    timed = true;
                }
                else if (fid == kIdCueTrackPositions)
                {
                    EbmlMem pos{field.p, field.p + fsize};
                    uint64_t at = 0;
                    bool named = false;
                    while (pos.p < pos.end)
                    {
                        uint32_t pid = 0;
                        int64_t psize = 0;
                        if (!pos.element(pid, psize))
                            return false;
                        if (pid == kIdCueTrack)
                            named = pos.uintBody(psize) == static_cast<uint64_t>(track);
                        else if (pid == kIdCueClusterPosition)
                            at = pos.uintBody(psize);
                        pos.p += psize;
                    }
                    if (named)
                    {
                        cluster = at;
                        ours = true;
                    }
                }
                field.p += fsize;
            }
            if (timed && ours)
                points.emplace_back(time, cluster);
        }
        point.p = next;
    }
    return true;
}

// Whether a Cluster stands at a position counted from the start of the segment's data.
static bool clusterAt(EbmlScan& scan, const SegmentFacts& facts, const uint64_t position)
{
    uint32_t id = 0;
    int64_t size = 0, body = 0;
    if (position >= static_cast<uint64_t>(facts.segmentEnd - facts.segmentData))
        return false;
    scan.pos = facts.segmentData + static_cast<int64_t>(position);
    return scan.readElement(id, size, body) && id == kIdCluster;
}

// The steps between the distinct times of the blocks of a video track with a DefaultDuration that getTrackFps takes as
// it stands, in ns: up to 96 blocks from the first cluster, and up to 32 from the first cluster after each of 11 more
// points spread over the segment. A part's times after the earliest of its last blocks (16 of 96, 8 of 32) are left
// out, as the pictures shown before them are not all read (measureBlockTimes). The grid: the times of the cue points
// of the track, the Cues read in one go (named by a SeekHead, or else searched for back from the end of the segment);
// in a file without them, whose clusters lie in no more than GRID_WALK_BYTES, the time of the first block of the track
// in every cluster, the clusters found one after the other by their sizes.
// false (no steps) where neither can be read, a cluster has no size, a time does not fit in ns, or another segment
// is found to follow.
bool MatroskaDemuxer::getTrackSteps(const uint32_t trackId, TrackSteps& steps)
{
    static constexpr int PARTS = 12;
    static constexpr size_t PICTURES = 96, PART_PICTURES = 32;
    static constexpr size_t REORDER_BLOCKS = 16, PART_REORDER_BLOCKS = 8;
    static constexpr int64_t SEARCH_BYTES = int64_t{8} << 20;
    static constexpr int64_t CHUNK_BYTES = int64_t{256} << 10;
    static constexpr int64_t CUES_BYTES = int64_t{64} << 20;
    static constexpr int64_t GRID_WALK_BYTES = int64_t{256} << 20;
    static constexpr int64_t TAIL_BYTES = int64_t{1} << 20;
    static constexpr int64_t BACK_SEARCH_BYTES = int64_t{16} << 20;
    if (trackId == 0 || static_cast<int>(trackId) > num_tracks || m_sourceName.empty())
        return false;
    const MatroskaTrack* track = tracks[trackId - 1];
    if (track->type != IOContextTrackType::VIDEO || track->default_duration == 0)
        return false;
    const auto duration = static_cast<int64_t>(track->default_duration);
    const double fps = getTrackFps(trackId);
    if (fps <= 0 || std::fabs(fps * static_cast<double>(duration) - 1e9) > 1e9 * 1e-6)
        return false;
    SegmentFacts facts;
    File f;
    if (!readSegmentFacts(m_sourceName, facts) || facts.firstCluster <= 0 || facts.segmentEnd <= facts.firstCluster ||
        !f.open(m_sourceName.c_str(), File::ofRead))
        return false;
    EbmlScan scan(f);
    const auto scale = static_cast<int64_t>(facts.timestampScale);
    std::vector<uint8_t> buf;
    for (int part = 0; part < PARTS; ++part)
    {
        int64_t from = facts.firstCluster;
        if (part > 0)
        {
            // the first cluster at or after the point: its id, followed by the timestamp that opens every cluster
            // (read a piece at a time, each overlapping the one before by the 12 bytes a match needs)
            const int64_t start = facts.firstCluster + (facts.segmentEnd - facts.firstCluster) / PARTS * part;
            const int64_t stop = (std::min)(start + SEARCH_BYTES, facts.segmentEnd);
            from = -1;
            for (int64_t point = start; point + 12 < stop && from < 0; point += CHUNK_BYTES - 12)
            {
                const int64_t len = (std::min)(CHUNK_BYTES, stop - point);
                buf.resize(static_cast<size_t>(len));
                scan.f.seek(point);
                if (scan.f.read(buf.data(), static_cast<uint32_t>(len)) != static_cast<int>(len))
                    break;
                for (size_t i = 0; i + 12 < buf.size() && from < 0; ++i)
                {
                    if (buf[i] != 0x1F || buf[i + 1] != 0x43 || buf[i + 2] != 0xB6 || buf[i + 3] != 0x75)
                        continue;
                    uint32_t id = 0, first = 0;
                    int64_t sz = 0, body = 0, firstLen = 0, firstBody = 0;
                    scan.pos = point + static_cast<int64_t>(i);
                    if (scan.readElement(id, sz, body) && scan.readElement(first, firstLen, firstBody) &&
                        first == kIdTimestamp && firstLen > 0 && firstLen <= 8)
                        from = point + static_cast<int64_t>(i);
                }
            }
            if (from < 0)
                continue;
        }
        const size_t pictures = part == 0 ? PICTURES : PART_PICTURES;
        const auto reorder = static_cast<std::ptrdiff_t>(part == 0 ? REORDER_BLOCKS : PART_REORDER_BLOCKS);
        std::vector<int64_t> times;
        walkTrackBlocks(scan, from, facts.segmentEnd, 64, track->num,
                        [&](const int64_t time, int64_t, bool, int, int64_t, int64_t)
                        {
                            times.push_back(time);
                            return times.size() < pictures;
                        });
        if (times.size() == pictures)
        {
            const int64_t complete = *std::min_element(times.end() - reorder, times.end());
            times.erase(std::remove_if(times.begin(), times.end(), [&](const int64_t t) { return t > complete; }),
                        times.end());
        }
        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end()), times.end());
        if (times.size() < 2)
            continue;
        std::vector<std::pair<int64_t, int64_t>> runs;
        for (size_t i = 1; i < times.size(); ++i)
        {
            const int64_t delta = times[i] - times[i - 1];
            if (delta > INT64_MAX / scale)
                return false;
            runs.emplace_back(1, delta * scale);
        }
        steps.parts.push_back(std::move(runs));
    }
    int64_t cuesBody = 0, cuesSize = 0;
    std::vector<std::pair<uint64_t, uint64_t>> points;
    const auto loadCues = [&](const int64_t body, const int64_t size)
    {
        std::vector<uint8_t> cues(static_cast<size_t>(size));
        scan.f.seek(body);
        return scan.f.read(cues.data(), static_cast<uint32_t>(size)) == static_cast<int>(size) &&
               readCuePoints(cues, track->num, points);
    };
    bool haveCues = findTopLevelElement(scan, f.size(), kIdCues, cuesBody, cuesSize);
    if (!haveCues)
    {
        // Cues no SeekHead names, after the clusters: searched for from the end of the segment back, over
        // BACK_SEARCH_BYTES and the elements after them. A match is taken where top-level elements follow it up to the
        // end of the segment, where a Cluster stands at the positions the first and the last cue point of the track
        // give, and where no Attachments, Cluster or other Segment found further back holds it.
        const int64_t floor = (std::max)(facts.firstCluster, facts.segmentEnd - BACK_SEARCH_BYTES - TAIL_BYTES);
        for (int64_t point = facts.segmentEnd; point > floor;)
        {
            const int64_t at = (std::max)(floor, point - CHUNK_BYTES);
            const int64_t len = (std::min)(point + 3, facts.segmentEnd) - at;
            buf.resize(static_cast<size_t>(len));
            scan.f.seek(at);
            if (scan.f.read(buf.data(), static_cast<uint32_t>(len)) != static_cast<int>(len))
                break;
            for (size_t i = buf.size() >= 4 ? buf.size() - 3 : 0; i-- > 0;)
            {
                const uint32_t match =
                    static_cast<uint32_t>(buf[i]) << 24 | buf[i + 1] << 16 | buf[i + 2] << 8 | buf[i + 3];
                if (haveCues ? match != kIdAttachments && match != kIdCluster && match != kIdSegment
                             : match != kIdCues)
                    continue;
                uint32_t id = 0;
                int64_t size = 0, body = 0;
                scan.pos = at + static_cast<int64_t>(i);
                if (!scan.readElement(id, size, body) || scan.sizeUnknown || size <= 0 ||
                    size > facts.segmentEnd - body || (haveCues && (cuesBody < body || cuesBody >= body + size)) ||
                    !topLevelUpTo(scan, body + size, facts.segmentEnd))
                    continue;
                if (!haveCues && (!loadCues(body, size) || points.empty() ||
                                  !clusterAt(scan, facts, points.front().second) ||
                                  !clusterAt(scan, facts, points.back().second)))
                    continue;
                haveCues = !haveCues;
                cuesBody = body;
                cuesSize = size;
            }
            point = at;
        }
    }
    points.clear();
    if (haveCues && cuesSize > 0 && cuesSize <= CUES_BYTES)
    {
        if (!loadCues(cuesBody, cuesSize))
            return false;
        for (const auto& [time, cluster] : points)
        {
            if (time > static_cast<uint64_t>(INT64_MAX / scale))
                return false;
            steps.grid.push_back(static_cast<int64_t>(time) * scale);
        }
        std::sort(steps.grid.begin(), steps.grid.end());
    }
    // The pictures of a further segment are read too, and their times are not among those taken here: no steps. Where
    // the segment goes up to the end of the file, it is looked for behind the Cues, or, with Cues before the clusters,
    // from the cluster of the last cue point on.
    int64_t behind = facts.segmentEnd;
    if (behind == f.size() && haveCues && cuesBody > facts.firstCluster)
        behind = cuesBody + cuesSize;
    else if (behind == f.size() && !points.empty() && clusterAt(scan, facts, points.back().second))
        behind = facts.segmentData + static_cast<int64_t>(points.back().second);
    if (segmentFollows(scan, behind, f.size()))
        return false;
    const bool fromCues = !steps.grid.empty();
    if (!fromCues && facts.segmentEnd - facts.firstCluster > GRID_WALK_BYTES)
    {
        steps.tooLargeToCheck = true;
        return false;
    }
    for (int64_t pos = facts.firstCluster; !fromCues && pos < facts.segmentEnd;)
    {
        uint32_t id = 0;
        int64_t size = 0, body = 0;
        scan.pos = pos;
        if (!scan.readElement(id, size, body))
            break;
        if (scan.sizeUnknown || size < 0 || body + size > facts.segmentEnd + 1 || body + size <= pos ||
            id == kIdEBML || id == kIdSegment)
            return false;
        if (id == kIdCluster)
        {
            int64_t first = -1;
            walkTrackBlocks(scan, pos, facts.segmentEnd, 1, track->num,
                            [&](const int64_t time, int64_t, bool, int, int64_t, int64_t)
                            {
                                first = time;
                                return false;
                            });
            if (first >= 0)
            {
                if (first > INT64_MAX / scale)
                    return false;
                steps.grid.push_back(first * scale);
            }
        }
        pos = body + size;
    }
    steps.frame = duration;
    steps.tolerance = scale;
    steps.edgesFree = false;
    return !steps.parts.empty();
}

double MatroskaDemuxer::mpeg2BlockFps(const MatroskaTrack* track, bool& interlaced)
{
    // The reader decodes nothing before the first sequence header: its rate is the one the reader takes. A block that
    // holds one begins with it, its extension after it and the quantiser matrices.
    static constexpr int64_t HEAD_BYTES = 4096;
    static constexpr size_t HEADER_BLOCKS = 1024;
    interlaced = false;
    SegmentFacts facts;
    File f;
    if (m_sourceName.empty() || !readSegmentFacts(m_sourceName, facts) || facts.firstCluster <= 0 ||
        !f.open(m_sourceName.c_str(), File::ofRead))
        return 0.0;
    EbmlScan scan(f);
    double fps = 0.0;
    size_t blocks = 0;
    walkTrackBlocks(
        scan, facts.firstCluster, facts.segmentEnd, START_CLUSTERS, track->num,
        [&](int64_t, int64_t, bool, int, const int64_t frameAt, const int64_t frameSize)
        {
            if (frameAt >= 0 && frameSize >= 12)
            {
                std::vector<uint8_t> data(static_cast<size_t>((std::min)(frameSize, HEAD_BYTES)));
                scan.f.seek(frameAt);
                if (scan.f.read(data.data(), static_cast<uint32_t>(data.size())) == static_cast<int>(data.size()))
                    fps = mpeg2RateIn(data.data(), static_cast<int>(data.size()), interlaced);
            }
            return fps == 0.0 && ++blocks < HEADER_BLOCKS;
        });
    if (fps == 0.0)
        interlaced = false;
    return fps;
}

const uint8_t* MatroskaDemuxer::getTrackCodecPrivate(const int32_t pid, int& size)
{
    // MKV track IDs are 1-based in our mapping
    if (pid <= 0 || pid > num_tracks)
    {
        size = 0;
        return nullptr;
    }
    const MatroskaTrack* track = tracks[pid - 1];
    size = track->codec_priv_size;
    return track->codec_priv;
}

int MatroskaDemuxer::getTrackType(const MatroskaTrack* track)
{
    if (track->codec_id == nullptr)
        return 0;

    if (!strcmp(track->codec_id, kCodecS_TEXT_UTF8) || !strcmp(track->codec_id, kCodecS_TEXT_ASCII) ||
        !strcmp(track->codec_id, kCodecS_TEXT_ASS) || !strcmp(track->codec_id, kCodecS_TEXT_SSA) ||
        !strcmp(track->codec_id, kCodecS_TEXT_WEBVTT) || isWebmVttText(track->codec_id))
        return TRACKTYPE_SRT;
    if (!strcmp(track->codec_id, kCodecA_PCM_INT_BIG))
        return TRACKTYPE_WAV;
    if (!strcmp(track->codec_id, kCodecA_PCM_INT_LIT) ||
        !strcmp(track->codec_id, kCodecA_PCM_FLOAT_IEEE))
        return TRACKTYPE_WAV;
    if (!strcmp(track->codec_id, kCodecA_MS_ACM))
        return TRACKTYPE_WAV;
    if (!strcmp(track->codec_id, kCodecS_HDMV_PGS) ||
        !strcmp(track->codec_id, kCodecS_VOBSUB) ||
        !strcmp(track->codec_id, kCodecS_DVBSUB))
        return TRACKTYPE_PGS;

    // The video codecs are named as well, so that detection asks that reader first: MPEG-2 video from a DVD was taken
    // for FLAC (#27). Detection still checks the data, so a wrong name changes nothing.
    if (!strcmp(track->codec_id, kCodecV_MPEG2))
        return static_cast<int>(StreamType::VIDEO_MPEG2);
    if (!strcmp(track->codec_id, kCodecV_MPEG4_ISO_AVC))
        return static_cast<int>(StreamType::VIDEO_H264);
    if (!strcmp(track->codec_id, kCodecV_MPEGH_ISO_HEVC))
        return static_cast<int>(StreamType::VIDEO_H265);
    if (!strcmp(track->codec_id, kCodecV_MPEGI_ISO_VVC))
        return static_cast<int>(StreamType::VIDEO_H266);
    if (!strcmp(track->codec_id, kCodecV_VP8))
        return TRACKTYPE_VP8;
    if (!strcmp(track->codec_id, kCodecV_VP9))
        return TRACKTYPE_VP9;
    if (!strcmp(track->codec_id, kCodecA_VORBIS))
        return TRACKTYPE_VORBIS;
    if (!strcmp(track->codec_id, kCodecA_ALAC))
        return TRACKTYPE_ALAC;
    if (!strcmp(track->codec_id, kCodecA_WAVPACK4))
        return TRACKTYPE_WAVPACK;

    return 0;
}

std::vector<AVChapter> MatroskaDemuxer::getChapters()
{
    std::vector<AVChapter> rez;
    rez.reserve(chapters.size());
    for (const auto& [index, avChapter] : chapters) rez.push_back(avChapter);
    std::sort(rez.begin(), rez.end());
    return rez;
}
