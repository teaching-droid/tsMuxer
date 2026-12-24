// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef ABSTRACT_DEMUXER_H_
#define ABSTRACT_DEMUXER_H_

#include <assert.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <types/types.h>

#include "avPacket.h"
#include "pictureHoles.h"
#include "vod_common.h"

class SubTrackFilter;

class MemoryBlock
{
   public:
    MemoryBlock(const MemoryBlock& other)
    {
        assert(other.m_size == 0);
        m_size = 0;
    }

    MemoryBlock() : m_size(0) {}
    void reserve(const unsigned num) { m_data.resize(num); }

    void resize(const unsigned num)
    {
        m_size = num;
        if (m_data.size() < m_size)
            m_data.resize(m_size);
    }

    void grow(const size_t num)
    {
        m_size += num;
        if (m_data.size() < m_size)
        {
            m_data.resize(smallerOf(m_size * 2, m_size + 1024LL * 1024));
        }
    }

    void append(const uint8_t* data, const size_t num)
    {
        if (num > 0)
        {
            grow(num);
            memcpy(&m_data[m_size - num], data, num);
        }
    }

    [[nodiscard]] size_t size() const { return m_size; }

    [[nodiscard]] uint8_t* data() { return m_data.empty() ? nullptr : m_data.data(); }

    [[nodiscard]] const uint8_t* data() const { return m_data.empty() ? nullptr : m_data.data(); }

    [[nodiscard]] bool isEmpty() const { return m_size == 0; }

    void clear() { m_size = 0; }

   private:
    std::vector<uint8_t> m_data;
    size_t m_size;
};

typedef MemoryBlock StreamData;
typedef std::map<int32_t, StreamData> DemuxedData;
typedef std::set<int32_t> PIDSet;
// typedef std::map<uint32_t, std::vector<uint8_t> > DemuxedData;

// Used to automatically switch to reading the next file while the current one ends.
// This class implements file-IO, which determines the name of the next file.
class FileNameIterator
{
   public:
    virtual std::string getNextName() = 0;
    // The bytes of the current file to read, when only a part of it is wanted (end -1: to the end of the file)
    virtual bool getByteRange(int64_t& first, int64_t& end) const { return false; }
    virtual ~FileNameIterator() = default;
};

struct TrackInfo
{
    int m_trackType;     // 0 - not speciffed. Autodetect is required
    std::string m_lang;  // tracl language code
    std::string m_langBCP47;
    // More the container said about the track, under the keys the muxers read: srcname, srcflags, srccolour,
    // srcdisplay. Filled for Matroska only.
    std::map<std::string, std::string>
        m_srcParams;  // the BCP 47 tag the container gave, empty when it gave none (Matroska only)
    int64_t m_delay;  // auto delay for audio
    // For stream type 0x06, which says nothing on its own: 0x59 is DVB bitmap subtitles and
    // 0x56 is EBU teletext. Zero when the container named neither.
    int m_dvbDescriptor;
    // Whether the container marked this track as its default one: -1 when it did not say, which is
    // every container that has no such flag. Only Matroska has one.
    int m_defaultFlag;
    // A transport stream track of stream type 0x06 whose descriptor names its sound: the stream type that names the
    // same codec, zero for none (PMTStreamInfo::m_soundDescriptor).
    int m_soundDescriptor = 0;
    // ISDB: the component tag and data_component_id of a stream type 0x06 track (PMTStreamInfo), -1 when absent
    int m_componentTag = -1;
    int m_dataComponentId = -1;
    // The container declares the track AV1: a transport stream by the registration descriptor "AV01", Matroska by
    // V_AV1, MP4 by an av01 sample entry. Its data may then begin inside an OBU (AV1StreamReader::setDeclaredAv1).
    bool m_av1Declared = false;
    // A track of a transport stream whose program map entry is stream type 0x06 with no descriptor at all: it may be
    // AV1 written without its "AV01" descriptor, and is taken as declared AV1 where the meta line names V_AV1 for it
    // (METADemuxer::containerDeclaresAv1)
    bool m_bareTrack = false;
    TrackInfo() : m_trackType(0), m_delay(0), m_dvbDescriptor(0), m_defaultFlag(-1) {}
    TrackInfo(const int trackType, const char* lang, const int64_t delay, const int dvbDescriptor = 0,
              const int defaultFlag = -1)
        : m_trackType(trackType),
          m_lang(lang),
          m_delay(delay),
          m_dvbDescriptor(dvbDescriptor),
          m_defaultFlag(defaultFlag)
    {
    }
};

class AbstractDemuxer
{
   public:
    typedef std::map<int, SubTrackFilter*> PIDFilters;

    AbstractDemuxer()
    {
        m_fileBlockSize = DEFAULT_FILE_BLOCK_SIZE;
        m_timeOffset = 0;
    }
    virtual ~AbstractDemuxer();
    virtual void openFile(const std::string& streamName) = 0;

    virtual void readClose() = 0;
    virtual int64_t getDemuxedSize() = 0;

    [[nodiscard]] virtual uint64_t getDuration() { return 0; }
    virtual void setTimeOffset(const int64_t offset) { m_timeOffset = offset; }
    virtual int simpleDemuxBlock(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize)
    {
        discardSize = 0;
        return 0;
    }
    virtual void terminate() {}
    [[nodiscard]] virtual int getLastReadRez() = 0;
    virtual void getTrackList(std::map<int32_t, TrackInfo>& trackList) {}
    virtual void setFileIterator(FileNameIterator*) {}

    [[nodiscard]] virtual uint32_t getFileBlockSize() { return m_fileBlockSize; }

    [[nodiscard]] virtual int64_t getTrackDelay(int32_t pid) { return 0; }
    // Where a stream starts on the timeline of a join of several files, in 90 kHz, for a stream that the first
    // file does not carry. Only the TS demuxer can tell; every other demuxer says 0.
    [[nodiscard]] virtual int64_t getTrackClipStart(int32_t pid) { return 0; }
    [[nodiscard]] virtual std::vector<AVChapter> getChapters() { return {}; }
    [[nodiscard]] virtual double getTrackFps(uint32_t trackId) { return 0.0; }
    // The lengths of the pictures of a video track as the source states them, for the check of whether its rate is
    // constant (MetaDemuxer): runs of steps, (count, length), each run list in the order of the pictures. frame: the
    // length of one picture at the rate getTrackFps gives; tolerance: what one step may be off by (the source's
    // tick); edgesFree: the first and the last picture of the track are not counted. grid: times of pictures
    // spread over the whole track, in ns, each of which must lie a whole number of frames from the first.
    struct TrackSteps
    {
        int64_t frame = 0;
        int64_t tolerance = 0;
        bool edgesFree = false;
        std::vector<std::vector<std::pair<int64_t, int64_t>>> parts;
        std::vector<int64_t> grid;
        bool tooLargeToCheck = false;  // false returned: no index found, and too large to read through
    };
    // false where the source gives no such lengths
    virtual bool getTrackSteps(uint32_t trackId, TrackSteps& steps) { return false; }
    // The rate fps= on the meta line gives a video track, which its reader times the pictures at (MatroskaDemuxer
    // takes it into the step of the source's picture times)
    virtual void setLineFps(uint32_t trackId, double fps) {}
    // The rate the times of a video track's packets give, for a stream that names no rate of its own: asked only then,
    // in place of the default of 25. A transport stream answers from its PES times; the other demuxers say 0.
    // fieldCoded: the stream may code its pictures as fields, whose times may be those of its fields. Then only a
    // rate that is sure to be one of frames is given.
    [[nodiscard]] virtual double getTrackPacketFps(uint32_t trackId, bool fieldCoded) { return 0.0; }
    // Whether the picture of a video track with this number (counted from 0, in the order of decoding) is the first
    // picture of a part cut from a clip of a playlist, after which the pictures before it are not there (TSDemuxer)
    [[nodiscard]] virtual bool isPartStartPicture(int32_t pid, int64_t picture) { return false; }

    /// Return a pointer to the track's codec-private (extradata) blob and its
    /// size.  The default implementation returns nullptr/0 for demuxers that do
    /// not expose this information.
    virtual const uint8_t* getTrackCodecPrivate(int32_t pid, int& size)
    {
        size = 0;
        return nullptr;
    }

    /// Fetch a file attached to the container by name.  Only containers that
    /// carry attachments implement this; the default is that there are none.
    virtual bool getAttachment(const std::string& name, std::vector<uint8_t>& out) { return false; }

    /// What a Matroska output can carry over from a Matroska source: its title, its attachments as whole
    /// AttachedFile elements, and its tags that are about the whole file, as whole Tag elements. Empty for every
    /// other container.
    [[nodiscard]] virtual std::string getTitle() { return {}; }
    [[nodiscard]] virtual std::vector<std::vector<uint8_t>> getPassThroughAttachments() { return {}; }
    // A Matroska source's Chapters element as it stands (its body) and its SegmentUID, PrevUUID and NextUUID (16
    // bytes each, empty where it has none), for --keep-editions.
    struct SourceEditions
    {
        std::vector<uint8_t> chapters;
        std::string segmentUid, prevUid, nextUid;
    };
    [[nodiscard]] virtual SourceEditions getSourceEditions() { return {}; }
    [[nodiscard]] virtual std::vector<std::vector<uint8_t>> getGlobalTags() { return {}; }
    // A Matroska source's tags about one track, by the source's TrackUID: the Targets' other children and the
    // SimpleTag elements, as they stand. The statistics tags are left out: they count the source's bytes and frames.
    struct SourceTrackTag
    {
        std::vector<uint8_t> targetsRest;
        std::vector<uint8_t> simpleTags;
    };
    [[nodiscard]] virtual std::map<uint64_t, std::vector<SourceTrackTag>> getTrackTags() { return {}; }
    // The bytes of each track as the container counts them, by TrackUID: empty where it does not, or where its
    // numbers do not agree with the file
    [[nodiscard]] virtual std::map<uint64_t, int64_t> getTrackBytes() { return {}; }
    // The TrackUID of a track, 0 when the container has none
    [[nodiscard]] virtual uint64_t getTrackUid(int pid) const { return 0; }
    // The number the container gives a track, where it is not the track's number here (the tkhd track_ID of an MP4,
    // whose tracks are numbered by their place); -1 otherwise
    [[nodiscard]] virtual int64_t getContainerTrackNumber(int pid) const { return -1; }
    // The place of a track among the tracks of the file that a reader such as ffmpeg makes streams of (Matroska:
    // video, audio, subtitles and metadata entries with a CodecID), from 0; -1 where it is not known or not one
    [[nodiscard]] virtual int getStreamPlace(int pid) const { return -1; }
    // Data a container stores beside the frames of a track (Matroska BlockAdditions, such as HDR10+ metadata): the
    // track's MaxBlockAdditionID and BlockAdditionMapping bodies, and the additions of the block at a time (the
    // internal clock, as the demuxer gave it), taken out once asked for. False where there are none.
    virtual bool getBlockAdditionInfo(int pid, uint64_t& maxId, std::vector<std::vector<uint8_t>>& mappings) const
    {
        return false;
    }
    virtual bool takeBlockAdditions(int pid, int64_t pts, std::vector<uint8_t>& out) { return false; }
    // Gaps in a track's times the demuxer has found, taken out once asked for: (where, how long), in ns on the clock
    // of the track's reader (AbstractStreamReader::addTimeGap)
    virtual std::vector<std::pair<int64_t, int64_t>> takeTimeGaps(int pid) { return {}; }
    // The same, placed by the data handed on for the track (AbstractStreamReader::addTimeJump)
    struct TimeJump
    {
        int64_t atByte;  // the first byte after the gap, in the data handed on for the track
        int64_t toNs;    // where the sound after it comes, on the clock of the track's reader
        int64_t atNs;    // the gap as (where, how long), for a reader that cannot place it by its data
        int64_t gapNs;
    };
    // gapNs of a TimeJump that is no gap but the time of a PES (TSDemuxer::noteSoundGap, SimplePacketizerReader::
    // applyPesMark). atNs & 3: PES_MARK_HOLE where the PES follows packets of the track missing by the continuity
    // counter, PES_MARK_NEW_CLOCK where the clock or the picture went on anew (only a measure); atNs & PES_MARK_VIDEO:
    // a PES of the picture came since the mark before (a loss of the sound moves the clock only once the picture has
    // gone on after it and the next PES of the sound confirms its time); atNs & PES_MARK_PICTURE_LOSS: packets of the
    // picture of the track's program went missing by its continuity counter since the mark before of this track, and
    // its reader can go on at its own time after such a loss: the sound may have lost whole PES at that place. On
    // every mark of a track with a picture: the picture's PID times PES_MARK_PICTURE_PID, and times
    // PES_MARK_PICTURE_COUNT the packets of the picture missing by its counter SO FAR (a total of the file, or of a
    // join, that only grows, as MPEGStreamReader::LOSS_MARK_LOST counts them): the losses of the picture a sign stands
    // for are those between the count at the mark before and the count at the sign. atNs & PES_MARK_CUT_COUNTED (a
    // later file of a join): the part of the frame that the end of the file before cut off was counted as sound of
    // that file (TSDemuxer::keepJoinSound), so the reader does not take that frame, filled up with the first bytes of
    // this file, for this file's first frame (SimplePacketizerReader::applyTimeJumps).
    static constexpr int64_t PES_MARK = -1;
    // ** A MARK OF SAMPLES MISSING. ** (gapNs) The samples of a PCM track do not go on at the byte of the mark: data of
    // the track is missing there, and its time is closed or given apart. No time goes with it: only a reader that
    // takes coded sound out of the samples (BurstUnpacker) uses it, so that no frame reaches across the hole.
    static constexpr int64_t HOLE_MARK = -2;
    static constexpr int64_t PES_MARK_HOLE = 1;
    static constexpr int64_t PES_MARK_NEW_CLOCK = 2;
    static constexpr int64_t PES_MARK_VIDEO = 4;
    static constexpr int64_t PES_MARK_CUT_COUNTED = 8;
    static constexpr int64_t PES_MARK_PICTURE_LOSS = 32;
    static constexpr int64_t PES_MARK_PICTURE_PID = 64;
    static constexpr int64_t PES_MARK_PICTURE_COUNT = INT64_C(1) << 19;
    virtual std::vector<TimeJump> takeTimeJumps(int pid) { return {}; }
    // How many bytes at the end of the data handed on for a track its PES marks may still come for, as those of a hole
    // in the source's picture times, which is found only some pictures after it (PictureHoles::firstOpen): the reader
    // is not given them before (ContainerToReaderWrapper::readBlock). 0 for none.
    [[nodiscard]] virtual int64_t heldTail(int pid) const { return 0; }
    // Whether a hole of that track's picture times waits for the sound around it to be read, which can be long
    [[nodiscard]] virtual bool holeWaits(int pid) const { return false; }
    // Where a core frame or a unit of a TrueHD track is that begins at a joint of a join or a playlist (TrueHdParts),
    // in ns on the clock of the track's reader. The core and the units have a clock of their own each.
    struct FramePlace
    {
        int64_t atByte = 0;  // where it begins, in the data handed on for the track
        int64_t toNs = 0;
        int64_t gapNs = 0;   // the gap in front of it
        int64_t waitNs = 0;  // the time in front of it for which the track has no data at all
        bool core = false;
        bool follows = false;  // it goes on from the one before: for a reader that left out some in front of it
    };
    virtual std::vector<FramePlace> takeFramePlaces(int pid) { return {}; }
    // The bytes of the track that are in no frame, and are not handed on, since asked last
    virtual int64_t takeDamagedBytes(int pid) { return 0; }
    // Whether TrueHD is placed so
    [[nodiscard]] virtual bool placesTrueHd() const { return false; }
    // The sound of the job goes to files of its own, which hold no gaps
    virtual void setRawSound() {}
    // The longest step from one picture to the next the output takes, in 90 kHz ticks: a longer hole in the times of
    // the pictures is closed, where no data is missing (MPEGStreamReader::keepHole)
    virtual void setLongestStep(int64_t ticks) {}
    // What the output keeps of a TrueHD track: its AC-3 core, its units
    virtual void setTrueHdKept(int pid, bool core, bool units) {}
    // The track of the picture the PES marks of the sound of pid are set against (PES_MARK_PICTURE_LOSS); -1 for none
    virtual int pictureTrackOf(int pid) { return -1; }
    // The time of the source the PES marks of the sound of pid are counted from, in 90 kHz ticks; -1 for none
    [[nodiscard]] virtual int64_t markOriginOf(int pid) const { return -1; }
    // Where each later file of a plain join begins in the data handed on for a track, in bytes, taken out once asked
    // for (AbstractStreamReader::addJoinStart)
    virtual std::vector<int64_t> takeJoinStarts(int pid) { return {}; }
    // The text subtitles of a track that the next one follows at once, without a gap: their start times, in ms as the
    // SRT text the demuxer hands on gives them, taken out once asked for (SRTStreamReader::addTouchingCue)
    virtual std::vector<int64_t> takeTouchingCues(int pid) { return {}; }
    // The text subtitles of a track whose next one starts after a gap: (its start, the next one's start), in ms as
    // the SRT text the demuxer hands on gives them, taken out once asked for (SRTStreamReader::addNextCueStart)
    virtual std::vector<std::pair<int64_t, int64_t>> takeNextCueStarts(int pid) { return {}; }
    // The time the demuxer has read the file up to, on the internal clock its packets carry; -1 where it cannot say
    [[nodiscard]] virtual int64_t getDemuxedTime() const { return -1; }
    // Keep them for this track from now on; only the tracks asked for are kept, so that nothing piles up for a
    // track nobody muxes
    virtual void keepBlockAdditions(int pid) {}

    // How often a pause was noted as closed (noteClosed), in every file: whether there is a new one
    [[nodiscard]] static uint32_t closedNoted() { return s_closedNoted; }

    // The times the source gives the pictures of a video track, kept for the check of the rate (scanChecks.h): in ns,
    // in the order of the file, with NEW_FILE between those of two files of a join; tick: how long one unit of them is,
    // in ns
    struct SourceTimes
    {
        static constexpr int64_t NEW_FILE = INT64_MIN;
        std::vector<int64_t> times;
        int64_t tick = 1;
        size_t file = 0;            // the file of the join the last one is from
        std::vector<size_t> files;  // the same of each file that has times, in their order
        bool said = false;          // that a pause was closed was told where no sound could tell of it
        // A pause of the picture that is closed because the sound pauses there too: how many times were noted of its
        // file and those before when it was found, where it begins and ends, and by how much the times after it step on
        struct Closed
        {
            size_t noted;
            int64_t from;
            int64_t to;
            int64_t length;
        };
        std::vector<Closed> closed;
        size_t fileBegin = 0;  // how many times were noted before the first one of that file
        // The times of the file that has a picture at from, of a recording split into files the one before where its
        // sound was waited for: the place of the first one and that after the last one. The last file where none has
        // it.
        [[nodiscard]] std::pair<size_t, size_t> partOf(const int64_t from) const
        {
            size_t begin = fileBegin;
            for (size_t end = times.size(); fileBegin > 0;)
            {
                for (size_t i = end; i > begin; --i)
                    if (std::llabs(times[i - 1] - from) <= ROUNDING)
                        return {begin, end};
                if (begin == 0)
                    break;
                end = begin - 1;
                begin = end;
                while (begin > 0 && times[begin - 1] != NEW_FILE) --begin;
            }
            return {fileBegin, times.size()};
        }
        static constexpr int64_t ROUNDING = 1000;  // of the ends of a pause, in ns
        // the times with those pauses taken out, as picture and sound are put out
        [[nodiscard]] std::vector<int64_t> withoutClosed() const
        {
            std::vector<int64_t> result = times;
            // for each file of a join, its pictures in the order they are shown in, and how much earlier each is shown
            // than the one before
            std::vector<std::pair<int64_t, size_t>> shown;
            std::vector<int64_t> earlier;
            for (size_t begin = 0, end = 0; !closed.empty() && begin <= times.size(); begin = end + 1)
            {
                const auto from = times.begin() + static_cast<std::ptrdiff_t>(begin);
                end = begin + static_cast<size_t>(std::find(from, times.end(), NEW_FILE) - from);
                shown.clear();
                for (const Closed& pause : closed)
                {
                    const size_t noted = (std::min)(pause.noted, times.size());
                    if (noted < begin || noted > end)
                        continue;
                    if (shown.empty())
                    {
                        for (size_t i = begin; i < end; ++i) shown.emplace_back(times[i], i);
                        std::sort(shown.begin(), shown.end());
                        earlier.assign(shown.size() + 1, 0);
                    }
                    const auto placeOf = [&shown](const int64_t time)
                    {
                        const auto place = std::lower_bound(shown.begin(), shown.end(), std::pair{time, size_t{0}});
                        return static_cast<size_t>(place - shown.begin());
                    };
                    const size_t after = placeOf(pause.to - ROUNDING);
                    earlier[after] += pause.length;
                    // the pictures shown between its ends are put out evenly
                    const size_t first = (std::min)(placeOf(pause.from + ROUNDING + 1), after);
                    const auto steps = static_cast<int64_t>(after - first) + 1;
                    const int64_t played = pause.to - pause.from - pause.length;
                    for (int64_t k = 1; k < steps; ++k)
                    {
                        const auto& [time, i] = shown[first + static_cast<size_t>(k - 1)];
                        result[i] += pause.from + played * k / steps - time;
                    }
                }
                int64_t moved = 0;
                for (size_t k = 0; k < shown.size(); ++k)
                {
                    moved += earlier[k];
                    result[shown[k].second] -= moved;
                }
            }
            return result;
        }
    };
    virtual void keepSourceTimes(const int pid) { m_sourceTimes[pid]; }
    // A step of the picture by length, asked of another file: from the picture at from to the one at to, in ns from the
    // first picture of the file of the join it lies in
    struct HoleAsked
    {
        int64_t from;
        int64_t to;
        int64_t length;
        size_t part = 0;          // which file of the join that is
        size_t parts = 1;         // of how many
        int64_t start = 0;        // where that file starts on the timeline of the join, in ns (INT64_MIN: not known)
        bool ownSound = false;    // sound of the picture's own file goes on at its own time after a silence there
        bool left = false;        // the rate spreads it whatever the answer is: nothing is said about it here
        int steps = 0;            // how often the clock of the picture's file went back before it (ClockSteps)
        bool besideLoss = false;  // pictures were lost there (SoundTimes::BesideLoss)
    };
    // Whether the sound of this file pauses there. A join of as many files is asked by the file, another one by the
    // time. taken: the tracks that are muxed; noMore: as SoundTimes::over
    [[nodiscard]] virtual SoundTimes::Answer soundAround(const HoleAsked& hole, const PIDSet& taken, bool noMore) const
    {
        return SoundTimes::Answer::None;
    }
    // How much later a sound track of this file begins than the times of soundAround, in ns (0: at them, or not known)
    [[nodiscard]] virtual int64_t soundLeadNs(const int pid) const { return 0; }
    // Whether the times of its sound are known (soundAround)
    [[nodiscard]] virtual bool tellsSound() const { return false; }
    // Told that such sound of another file is muxed beside the tracks taken of this one: whether getTrackFps may give
    // another rate now
    virtual bool soundElsewhereMuxed(const PIDSet& taken) { return false; }
    // The same of the other files of the job, asked where no sound of the picture's own file is muxed
    // (ContainerToReaderWrapper::soundElsewhere)
    typedef std::function<SoundTimes::Answer(const HoleAsked& hole)> OtherSound;
    void setOtherSound(OtherSound otherSound) { m_otherSound = std::move(otherSound); }
    // Told that the closing of its pauses was said already (SourceTimes::said)
    void closingSaid()
    {
        for (auto& [pid, source] : m_sourceTimes) source.said = true;
    }
    // the demuxer has said itself that the pictures of this track have different lengths
    [[nodiscard]] bool saidLengths(const int pid) const { return m_saidLengths.count(pid) != 0; }
    [[nodiscard]] const SourceTimes* getSourceTimes(const int pid) const
    {
        const auto kept = m_sourceTimes.find(pid);
        return kept != m_sourceTimes.end() ? &kept->second : nullptr;
    }

    [[nodiscard]] SubTrackFilter* getPidFilter(const int pid)
    {
        const PIDFilters::const_iterator itr = m_pidFilters.find(pid);
        return itr != m_pidFilters.end() ? itr->second : nullptr;
    }
    void setPidFilter(const int pid, SubTrackFilter* pidFilter) { m_pidFilters[pid] = pidFilter; }
    [[nodiscard]] virtual bool isPidFilterSupported() const { return false; }
    [[nodiscard]] virtual int64_t getFileDurationNano() const { return 0; }
    // Where the video starts and where it ends on the file's own clock, in nanoseconds, for a container that can say
    // without reading the whole file. A join puts the next file where the video ends, not where the file's Duration
    // ends (see METADemuxer::getChapters). False when the file has no video or the container cannot say.
    virtual bool getVideoSpanNano(int64_t& startNano, int64_t& endNano) { return false; }

   protected:
    void noteSourceTime(const int pid, const int64_t ns, const int64_t tick, const size_t file)
    {
        const auto kept = m_sourceTimes.find(pid);
        if (kept == m_sourceTimes.end())
            return;
        SourceTimes& source = kept->second;
        if (file != source.file && !source.times.empty())
        {
            source.times.push_back(SourceTimes::NEW_FILE);
            source.fileBegin = source.times.size();
        }
        if (source.files.empty() || file != source.file)
            source.files.push_back(file);
        source.file = file;
        source.tick = (std::max)(source.tick, tick);
        source.times.push_back(ns);
    }

    // A pause found again, alone or within a longer one, is kept once, as the longer one
    void noteClosed(const int pid, const int64_t from, const int64_t to, const int64_t length)
    {
        const auto kept = m_sourceTimes.find(pid);
        if (kept == m_sourceTimes.end())
            return;
        SourceTimes& source = kept->second;
        const auto [begin, end] = source.partOf(from);
        for (auto& known : source.closed)
            if (known.noted >= begin && known.noted <= end && known.from < to && from < known.to)
            {
                if (length > known.length)
                {
                    known = {end, from, to, length};
                    ++s_closedNoted;
                }
                return;
            }
        source.closed.push_back({end, from, to, length});
        ++s_closedNoted;
    }

    inline static std::atomic<uint32_t> s_closedNoted{0};
    OtherSound m_otherSound;
    std::map<int, SourceTimes> m_sourceTimes;  // of the tracks asked for
    std::set<int> m_saidLengths;               // saidLengths
    int64_t m_timeOffset;
    uint32_t m_fileBlockSize;
    // Maps PID -> SubTrackFilter. Currently supports one filter per PID; extending to
    // multiple filters per PID would be needed to handle more than one 3D subtitle track.
    PIDFilters m_pidFilters;
};

#endif
