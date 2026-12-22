// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MOV_DEMUXER_H_
#define MOV_DEMUXER_H_

#include <map>
#include <set>
#include <string>
#include <vector>

#include "bufferedReaderManager.h"
#include "ioContextDemuxer.h"
#include "pictureHoles.h"

class MovDemuxer final : public IOContextDemuxer
{
   public:
    MovDemuxer(const BufferedReaderManager& readManager);
    ~MovDemuxer() override { readClose(); }
    void openFile(const std::string& streamName) override;
    // The file open now (for a reader's messages)
    [[nodiscard]] const std::string& fileName() const { return m_fileName; }
    [[nodiscard]] int64_t fileSize() const { return m_fileSize; }
    // A file whose index lists data past its end, as a file that was cut off: each track that does, from when (s, in
    // the file's own time) it is missing, and where a join the mux read opened the file. Asked once the mux is over
    // (main.cpp), for the tracks the job muxes of it at the places it muxes them.
    struct CutOff
    {
        std::map<unsigned, double> tracks;  // track: from when it is missing, in the file's own time
        std::set<double> joinStarts;        // s, where a join opened the file: --cut-end counts from the join's start
        bool fragmented = false;            // a fragmented file: what follows the cut is missing for every track
    };
    static std::map<std::string, CutOff>& cutOffFiles();
    std::string getTitle() override;
    std::vector<AVChapter> getChapters() override;
    std::vector<std::vector<uint8_t>> getPassThroughAttachments() override;
    void readClose() override;
    int simpleDemuxBlock(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize) override;
    void getTrackList(std::map<int32_t, TrackInfo>& trackList) override;
    [[nodiscard]] int64_t getContainerTrackNumber(int pid) const override;
    int64_t getTrackDelay(const int32_t pid) override
    {
        // This track's start relative to the first video track's, in ms (rounded), as the TS and PS demuxers give it.
        // For a track with an edit list start (srccodecdelay), less what it skips and plus the pictures a cut file's
        // video keeps (srcvideolead): where its sound is put when no timeshift= is given (METADemuxer::addStream). It
        // was left out, so the listing gave a plain MP4's sound no delay, and a demux and a mux of the demuxed files
        // lost it, the priming of AAC (23 ms at 44.1 kHz) put the sound that much late. A fragmented file says the same
        // start in its tfdt, which was listed.
        int64_t ns = trackStartFromVideoNs(pid);
        if (const auto edit = m_codecDelayNs.find(pid); edit != m_codecDelayNs.end() && edit->second > 0)
            ns += (m_videoLeadNs > 0 ? m_videoLeadNs : 0) - edit->second;
        return (ns >= 0 ? ns + 500000 : ns - 500000) / 1000000;
    }
    double getTrackFps(uint32_t trackId) override;
    bool getTrackSteps(uint32_t trackId, TrackSteps& steps) override;
    static int readPacket(MediaPacket&) { return 0; }
    void setFileIterator(FileNameIterator* itr) override;
    [[nodiscard]] bool isPidFilterSupported() const override { return true; }
    [[nodiscard]] int64_t getFileDurationNano() const override;
    const uint8_t* getTrackCodecPrivate(int32_t pid, int& size) override;
    // where the cues of text track pid start against the first picture, in ns, as a sound track does (soundOffsetNs):
    // its start against the first video track, less what its edit list skips, plus the pictures before a cut
    [[nodiscard]] int64_t textStartNs(const int32_t pid) const { return soundOffsetNs(pid - 1); }
    // Where the open file of a join starts: the pictures of the files before it, as the video reader times them, or
    // their sound in files without video (the text reader moves its cues by it as well, so the text of a file stays
    // with its sound); in a join of text alone, where the file of a video join at its place starts (setJoinStarts)
    [[nodiscard]] int64_t joinStartNs() const
    {
        return static_cast<size_t>(m_joinPart) < m_joinStartsNs.size() ? m_joinStartsNs[m_joinPart] : m_partStartNs;
    }
    // Where each file of a join of text tracks alone starts, in ns: as the video files joined beside it
    // (METADemuxer::placeJoinedSubtitles)
    void setJoinStarts(std::vector<int64_t> ns) { m_joinStartsNs = std::move(ns); }
    // Where the file after the open one starts, in ns: where the pictures of the open file end, or its sound in a file
    // without video, or its text in a file of text alone, or in a join of text alone where the next video file starts
    // (setJoinStarts); -1 for the last file
    [[nodiscard]] int64_t nextJoinStartNs() const;
    // What ends the open file of a join where the next file starts (nextJoinStartNs): its pictures, those of the video
    // file at its place (setJoinStarts), its sound, or its text
    enum class JoinEnd
    {
        Pictures,
        PlacedPictures,
        Sound,
        Text
    };
    [[nodiscard]] JoinEnd nextJoinBy() const;
    // Whether the files of the join are placed as the video files joined beside them (setJoinStarts)
    [[nodiscard]] bool joinPlaced() const { return !m_joinStartsNs.empty(); }
    // Whether the open file has a sound track
    [[nodiscard]] bool hasSound() const;
    // How long the pictures of the open file last as the video reader times them, one usual picture length each; -1
    // for a file without video
    [[nodiscard]] int64_t videoLengthNs() const;
    // Whether track pid is WebVTT (wvtt), and then its WebVTT header, the file up to its first cue (the vttC box)
    bool wvttCopySource(int pid, std::vector<uint8_t>& header) const;
    // Why WebVTT track pid does not fit in memory in its own form (setWvttCopy): its samples come to more bytes, or
    // hold more cues, than that form keeps; empty where it fits. The track's samples are read to count its cues.
    std::string wvttCopyOverLimit(int pid);
    // The chunks of track trackIndex (from 0) as the demux reads them: where each starts in the file and the bytes
    // handed to the track's reader (up to the next chunk of any track or the end of its mdat, or where the samples of
    // the chunk end by its track's tables if that comes first, and no further than the file)
    [[nodiscard]] std::vector<std::pair<int64_t, int64_t>> chunkSpans(int trackIndex) const;
    // From now on, and in every later file of a join, hand the WebVTT track on as the records of a copied Matroska
    // text track, in WebM's form for webm
    void setWvttCopy(int pid, bool webm);

   private:
    // A box: its type (the four letters, the first in the lowest byte), where its payload starts and how long the
    // payload is (negative for the file itself: its boxes run to the end of the data)
    struct BoxHeader
    {
        uint32_t type = 0;
        int64_t start = 0;   // of its header
        int64_t offset = 0;  // of its contents
        int64_t size = 0;    // of its contents
        BoxHeader() = default;
        BoxHeader(const uint32_t boxType, const int64_t payloadAt, const int64_t payloadSize,
                  const int64_t headerSize = 8)
            : type(boxType), start(payloadAt - headerSize), offset(payloadAt), size(payloadSize)
        {
        }
    };

    // The defaults of a fragmented track (trex)
    struct TrackExtends
    {
        uint32_t trackId = 0;
        uint32_t descIndex = 0;
        uint32_t duration = 0;
        uint32_t size = 0;
        uint32_t flags = 0;
    };

    // The track fragment being read (tfhd) and the moof around it
    struct FragmentState
    {
        int track_id = 0;        // the track's place (1-based), 0 for none
        int64_t base = 0;        // where the data of its runs is counted from
        int64_t moofStart = 0;   // where the moof starts
        int64_t nextData = 0;    // where the data of the next run starts: after the last run read, or the moof
        uint32_t descIndex = 0;  // the sample description its samples use (1-based)
        uint32_t duration = 0;   // the default sample duration
        uint32_t size = 0;       // the default sample size
        uint32_t flags = 0;      // the default sample flags
        bool firstRun = false;   // no run read since the tfhd
    };

    int m_moovFound;    // a moov was read in the open file
    int m_itunesStyle;  // an ilst is being read: its items are iTunes style data boxes
    bool m_moofFound;
    int64_t m_mdat_pos;
    int64_t m_mdat_size;
    int64_t m_fileSize;
    int m_overreadWarnings = 0;  // boxes whose parser read past their end, warned once
    int m_pastEndWarnings = 0;   // boxes whose size reaches past the end of the file, warned once
    void warnUnreadBoxes(int64_t from) const;
    int m_joinPart = 0;  // which file of a join is open: 0 the first
    // where the open file of a join starts (joinStartNs)
    int64_t m_joinStartNs = 0;
    std::vector<int64_t> m_joinStartsNs;  // setJoinStarts
    // where the open file starts in a join for its cut-off (--cut-end): as m_joinStartNs, and by its sound where it
    // has no video
    int64_t m_partStartNs = 0;
    // An audio track of a join (dropJoinPriming): where its first frame plays against the join's first picture, the
    // frames handed on so far, and where the pictures of the parts so far end
    struct JoinAudio
    {
        int64_t firstOffsetNs = 0;
        int64_t frames = 0;
        int64_t videoEndNs = 0;
        int64_t timeScale = 0;
        int64_t frameLen = 0;
        int dropped = 0;    // frames left out at the start of the open part
        int64_t gapNs = 0;  // gaps put into the track's times so far (m_timeGaps)
        int64_t padNs = 0;  // Opus: the padding at the end of the part read last, after its edit
        // Opus: as its reader counts at each joint (OpusStreamReader::readPacket), the padding and pre-skip not yet
        // made up for by a packet left out, in samples, and the packets it left out since the last gap
        int64_t opusExcess = 0;
        int64_t opusLeftOutNs = 0;
    };
    std::map<int, std::vector<std::pair<int64_t, int64_t>>> m_timeGaps;  // by track, see takeTimeGaps
    std::map<int, JoinAudio> m_joinAudio;
    [[nodiscard]] int64_t soundOffsetNs(int index) const;
    [[nodiscard]] int64_t partVideoNs(int audioIndex) const;
    [[nodiscard]] int64_t partSoundNs() const;
    [[nodiscard]] int64_t partTextNs() const;
    void accountJoinPart();
    void dropJoinPriming();
    std::vector<std::pair<int64_t, int64_t>> takeTimeGaps(int pid) override;
    std::map<int, std::vector<int64_t>> m_touchingCues;                       // by track, see takeTouchingCues
    std::map<int, std::vector<std::pair<int64_t, int64_t>>> m_nextCueStarts;  // by track, see takeNextCueStarts

   public:
    void addTouchingCue(const int pid, const int64_t ms) { m_touchingCues[pid].push_back(ms); }
    std::vector<int64_t> takeTouchingCues(int pid) override;
    std::vector<TimeJump> takeTimeJumps(int pid) override;
    void addNextCueStart(const int pid, const int64_t ms, const int64_t nextMs)
    {
        m_nextCueStarts[pid].emplace_back(ms, nextMs);
    }
    std::vector<std::pair<int64_t, int64_t>> takeNextCueStarts(int pid) override;
    // Where the next file of a join plays, in ms, for the drawn text of track pid: no subtitle of a later file starts
    // before it (SRTStreamReader::addJoint); taken out once asked for
    void addJoint(const int pid, const int64_t ms) { m_joints[pid].push_back(ms); }
    std::vector<int64_t> takeJoints(int pid);

   private:
    std::map<int, std::vector<int64_t>> m_joints;  // by track, see takeJoints
    std::vector<std::pair<int64_t, int64_t>> topLevelMdats() const;
    std::map<int, bool> m_wvttCopy;                     // setWvttCopy's tracks, true for the WebM form
    std::map<int, std::vector<uint8_t>> m_wvttHeaders;  // the header of each, from the first file of a join
    std::set<int> m_wvttWebmHeaderWarned;               // the WebM form: a header left out was said
    void applyWvttCopy();
    uint32_t m_timescale;
    // Where each track starts on the movie's timeline, in ns: its leading empty edits, or without an edit list the
    // composition time of its first sample, a fragmented track's first tfdt, and a start offset written as a long
    // first sample (longFirstSamples). The listing gives it as the Stream delay against the first video track, and
    // the mux applies it where the meta gives no timeshift= (srcstartdelay).
    std::map<int32_t, int64_t> m_trackStartNs;
    [[nodiscard]] int64_t trackStartFromVideoNs(int32_t pid) const;
    void longFirstSamples();
    void pictureLengths();
    // the tracks (by index) with a hole of more than 2 s that the sound of another file may tell of: their lengths are
    // said once it has (askOtherSound)
    std::set<int> m_lengthsWait;
    // A hole in the times of a picture track, where no sample is lost (pictureHoles, holeRun): by track, the marks of
    // its samples (the kind, the time), and the samples whose lengths make a clean hole, with the length of the
    // pictures around it
    void pictureHoles();
    void findHoles(const PIDSet* taken);  // taken: the tracks that are muxed (nullptr: all)
    // Whether the sound runs on at a hole of the picture times, in ns from the start of the file
    struct Between;
    struct SoundPauses;
    [[nodiscard]] static SoundTimes::Answer soundOver(const std::vector<SoundPauses>& tracks, int64_t from, int64_t to,
                                                      int64_t length, const Between& between, const PIDSet* taken);
    [[nodiscard]] SoundTimes::Answer soundAround(const HoleAsked& hole, const PIDSet& taken,
                                                 bool noMore) const override;
    [[nodiscard]] bool tellsSound() const override { return !m_moofFound; }
    bool soundElsewhereMuxed(const PIDSet& taken) override;
    [[nodiscard]] int64_t firstPictureNs() const;
    [[nodiscard]] int64_t partStartNs() const;
    [[nodiscard]] size_t soundFiles() const;
    // A hole where no sound of this file plays waits for the mux to come to it: the sound of another file tells then
    // (askOtherSound)
    struct WaitingHole
    {
        int64_t from;  // the times of the pictures around it, from the first one shown, in ns
        int64_t to;
        int64_t firstNs;  // and where that one is on the clock of the track
        int64_t length;
        bool onlyOver;  // longer than 2 s: kept only where the sound runs on
        size_t first;   // the sample its marks begin at
        std::map<size_t, std::pair<int64_t, int64_t>> marks;
        std::map<size_t, int64_t> lengths;  // of one longer than 2 s: as m_holeSamples
    };
    std::map<int, std::deque<WaitingHole>> m_waitingHoles;
    void askOtherSound(int pid, size_t sample);
    void findSoundPauses(const PIDSet* taken);
    // The holes of the picture next to one: where the one before it ends and the one after it begins
    struct Between
    {
        int64_t from = INT64_MIN;
        int64_t to = INT64_MAX;
    };
    // The times of the samples of a sound track
    struct SoundPauses
    {
        struct Run
        {
            int64_t from;  // of the first of count samples in a row, in ns, and how long each of them is, in ticks
            int64_t length;
            int64_t count;
            int64_t number;  // of the first, in the track
        };
        struct Sample
        {
            int64_t number;
            int64_t time;
        };
        // The samples on one side of a hole, those with nearly one time as one: the first of each, and the last; all:
        // how many there are, as a long row is thinned out
        struct Side
        {
            std::vector<Sample> first;
            std::vector<Sample> last;
            int64_t all = 0;
        };
        // The line under the times of the earliest samples: a step for each sample, through one of them
        struct Line
        {
            double step;
            Sample through;
            [[nodiscard]] double at(const int64_t number) const
            {
                return static_cast<double>(through.time) + static_cast<double>(number - through.number) * step;
            }
        };
        // What the lines under a side tell: that of the first samples and that of the last ones, and how far off they
        // may be
        struct Told
        {
            Line first;
            Line last;
            double off;
        };
        [[nodiscard]] int64_t timeOf(const Run& run, int64_t k) const;
        [[nodiscard]] int64_t firstFrom(const Run& run, int64_t time) const;
        [[nodiscard]] Sample sampleFrom(int64_t time) const;
        struct Place
        {
            size_t run;
            int64_t k;
        };
        [[nodiscard]] Place placeOf(int64_t number) const;
        Sample groupAt(Place& place, int64_t usual) const;
        [[nodiscard]] Side side(int64_t from, int64_t to) const;
        static bool lineUnder(const Sample* first, const Sample* last, Line& line);
        [[nodiscard]] bool evenBy(Side& side, bool after, Told& told) const;
        [[nodiscard]] bool pausesBy(int64_t from, int64_t to, int64_t length, const Between& between) const;
        // How late the samples are against as many whole frames of the codec, from some place on (in ns)
        struct Level
        {
            int64_t time;
            double late;
        };
        void findLevels();
        [[nodiscard]] double lateOf(const Sample& sample) const
        {
            return static_cast<double>(sample.time) - static_cast<double>(sample.number) * frame;
        }
        [[nodiscard]] bool leastLate(int64_t from, int64_t to, double& late) const;
        [[nodiscard]] bool levelStays(int64_t from, int64_t to, double least) const;
        [[nodiscard]] SoundTimes::Answer at(int64_t from, int64_t to, int64_t length, const Between& between) const;
        double frame = 0;           // how long a frame of the codec is, in ns (0: not known)
        std::vector<Level> levels;  // the least late samples of each two seconds
        int track = 0;
        int64_t timeScale = 0;
        int64_t end = 0;
        int64_t tick = 0;  // of the track, in ns
        int64_t count = 0;
        std::vector<Run> runs;
    };
    // The holes of a picture track: when each begins and how much longer it is than its pictures, in ns
    struct HoleLengths
    {
        std::vector<std::pair<int64_t, int64_t>> holes;
        void limit(int64_t from, int64_t to, Between& between) const;
    };
    std::vector<HoleLengths> m_pictureHoles;
    std::vector<SoundPauses> m_soundPauses;
    int64_t m_pictureStartNs = 0;  // firstPictureNs
    // The files of a join read before this one: their sound, for the holes of another file that is read behind it
    struct SoundOfFile
    {
        std::vector<SoundPauses> sound;
        std::vector<HoleLengths> holes;
        int64_t pictureStart;
        int64_t start;  // on the timeline of the join
    };
    std::vector<SoundOfFile> m_soundParts;
    bool m_holeFound = false;       // one in the picture's times, kept or not (findHoles)
    bool m_soundElsewhere = false;  // soundElsewhereMuxed
    static double frameOf(const struct MovTrack* st, const std::vector<SoundPauses::Run>& runs, int64_t timeScale);
    void keepSourceTimes(int pid) override;
    void noteTableTimes(int pid);
    void holeRun(int trackIndex);
    std::map<int, std::map<size_t, std::pair<int64_t, int64_t>>> m_holeMarks;
    std::map<int, std::map<size_t, int64_t>> m_holeSamples;
    void aacWithoutConfig();
    // A fragment lost: each picture and sound track keeps its time after it (fragmentHoles, fragmentRun)
    void fragmentHoles();
    void fragmentRun(int trackIndex, size_t chunk);
    [[nodiscard]] bool keepsFragmentTimes(int index) const;
    static bool takesLossMarks(const struct MovTrack* st);
    std::map<int, int64_t> m_handedBytes;  // the bytes handed on for a track with a lost fragment or a hole so far
    std::map<int, size_t> m_runsHanded;    // its chunks handed on so far
    struct RunAt
    {
        int64_t followNs = -1;  // after a lost fragment: the times of the runs are handed on up to this one
    };
    std::map<int, RunAt> m_runBefore;
    std::map<int, std::vector<TimeJump>> m_lossJumps;  // by track, see takeTimeJumps
    std::map<int32_t, int64_t> m_emptyEditUnits;       // leading empty edits per track, in movie units (readElst)
    std::map<int32_t, int64_t> m_editMediaTime;        // where a track's first edit starts in its media (readElst)
    std::map<int32_t, int64_t> m_editDuration;         // how long that edit plays, in the movie's time scale
    std::map<int32_t, int64_t> m_codecDelayNs;         // an audio track's edit list start, as CodecDelay for Matroska
    int64_t m_videoLeadNs = 0;     // what the first video track's edit list skips beyond its first composition offset
    int32_t m_videoLeadTrack = 0;  // the track m_videoLeadNs is taken from (0: none)
    // A fragmented file: where each track's first fragment starts (tfdt) and the composition offset of its first
    // sample, in the track's own time scale, and the edit list start of a video track (fragmentStartDelays)
    std::map<int32_t, int64_t> m_firstTfdt;
    std::map<int32_t, int64_t> m_firstCompositionOffset;
    std::map<int32_t, int64_t> m_videoMediaTime;
    int64_t m_countOnlySamples = 0;  // the samples of the open file's runs without fields of their own (readTrun)
    int m_boxDepth = 0;              // how deep readChildBoxes is in the boxes
    // the edits that play something, per track: their duration in movie units and their start in media units
    std::map<int32_t, std::vector<std::pair<int64_t, int64_t>>> m_playedEdits;
    int readTfdt(BoxHeader atom);
    void fragmentStartDelays();
    // The steps at the end of each moov (endOfMoov runs them in order)
    void endOfMoov();
    void dropFarEdits();
    void applyLeadingDelays();
    void warnPlayedParts();
    void applyEditMediaTimes();
    void findVideoLead();
    void applyEditDurations();
    void startsWithoutEditList();
    // The end-of-file check of the samples of a fragment run
    [[nodiscard]] bool cutOffNotChecked() const;
    void runSampleCutOff(const struct MovTrack* sc, int64_t offset, unsigned sampleSize, bool& cutNoted);
    // List<chunk offset, chunk size>
    std::vector<std::pair<int64_t, int64_t>> m_mdat_data;
    // The size of the chunk of a fragmented file at offset (from the first mdat at mdatPos) whose successor is at next.
    [[nodiscard]] int fragmentChunkSize(int64_t mdatPos, int64_t offset, int64_t next, bool last) const;
    FragmentState fragment;
    int64_t nextDataPos;
    std::map<std::string, std::string> metaData;
    // Metadata a Matroska output can carry (getTitle, getChapters, getPassThroughAttachments, the track names)
    std::vector<AVChapter> m_chplChapters;    // Nero chapters (udta/chpl)
    std::vector<uint32_t> m_chapterTrackIds;  // tracks a tref 'chap' names: QuickTime chapter text, not media
    std::vector<uint8_t> m_cover;             // ilst covr: the picture
    uint32_t m_coverType = 0;                 // its data type: 13 JPEG, 14 PNG, 27 BMP
    bool m_inIlst = false;
    bool m_inTrak = false;  // a udta string inside a trak names that track, not the movie
    int readMeta(BoxHeader atom);
    int readIlst(BoxHeader atom);
    int readCovr(BoxHeader atom);
    int readChpl(BoxHeader atom);
    int readTrefChap(BoxHeader atom);
    int readColour(BoxHeader atom);  // colr, mdcv, clli, CoLL and pasp of a video sample entry
    std::vector<AVChapter> chapterTrackChapters() const;
    std::vector<TrackExtends> m_trackExtends;
    int64_t fileDuration;
    int m_isomBrand;
    std::vector<std::pair<int64_t, int64_t>> chunks;
    // The size of each chunk of `chunks` by its own track's tables (stsc and stsz), or -1 where they do not say.
    std::vector<int64_t> m_chunkBytes;
    size_t m_curChunk;
    MediaPacket m_deliveredPacket;
    std::vector<uint8_t> m_tmpChunkBuffer;
    bool m_firstDemux;
    bool m_filtersFlushed = false;  // the filters were told that the file has ended (SubTrackFilter::flush)
    bool m_readerUsed;
    FileNameIterator* m_fileIterator;
    std::string m_fileName;
    MemoryBlock m_filterBuffer;
    int64_t m_firstHeaderSize;
    // Where the box that ended the header walk ends, or 0 when the walk ended without one.
    int64_t m_headerWalkEnd = 0;

    void readHeaders();
    void buildIndex();
    void takeFreshReader();
    void seekOnFreshReader(int64_t pos);
    // The box walk
    bool m_walkStopped = false;  // the header walk has read what it needs
    int64_t m_boxLimit = 0;      // the end of the data the boxes are read from (the file, or an unpacked header)
    void skipBoxRest(int64_t end);
    void warnShortBox(const BoxHeader& box);
    void stepBackTo(const BoxHeader& box, int64_t end);
    [[nodiscard]] bool headerWalkDone(int64_t boxEnd) const;
    int readBox(const BoxHeader& box);
    [[nodiscard]] struct MovTrack* latestTrack() const;
    // The bytes of a box not read yet. A table of a damaged file names more entries than its box holds, up to 2^32,
    // which were asked for in memory or read one by one far past the box: no table is longer than its box.
    [[nodiscard]] int64_t atomLeft(const BoxHeader& atom) const { return atom.size - (m_processedBytes - atom.offset); }
    int readChildBoxes(BoxHeader atom);
    int readFtyp(const BoxHeader& box);
    int readMoov(const BoxHeader& box);
    int readMvhd(const BoxHeader& box);
    int readTrak(const BoxHeader& box);
    int readTkhd(const BoxHeader& box);
    int readMdhd(const BoxHeader& box);
    int readHdlr(const BoxHeader& box);
    int readStsd(const BoxHeader& box);
    int readSampleEntry(const BoxHeader& stsd, int64_t entryNumber);
    int readStts(const BoxHeader& box, bool composition);
    int readStss(const BoxHeader& box);
    int readStsz(const BoxHeader& box);
    int readStsc(const BoxHeader& box);
    int readChunkOffsets(const BoxHeader& box, bool wide);
    int readElst(const BoxHeader& box);
    int readEsds(const BoxHeader& box);
    int readWave(const BoxHeader& box);
    int readSrat(const BoxHeader& box);
    int readEnda(const BoxHeader& box);
    int appendCodecBox(const BoxHeader& box);
    int readUserText(const BoxHeader& box);
    int readTrkn(const BoxHeader& box);
    int readMdat(const BoxHeader& box);
    int readWide(const BoxHeader& box);
    int readMoof(const BoxHeader& box);
    int readTrex(const BoxHeader& box);
    int readTfhd(const BoxHeader& box);
    int readTrun(const BoxHeader& box);
    int readCmov(const BoxHeader& box);
    int replaceCodecPrivate(BoxHeader atom);
    int readVvcC(BoxHeader atom);
};

#endif
