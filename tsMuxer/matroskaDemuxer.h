// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MATROSKA_STREAM_READER_H_
#define MATROSKA_STREAM_READER_H_

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include "assRender.h"
#include "bufferedFileReader.h"
#include "ioContextDemuxer.h"
#include "matroskaParser.h"
#include "pictureHoles.h"
#include "vorbisStreamReader.h"

// One part of the timeline a Matroska file plays (MatroskaDemuxer::playTimeline).
struct MatroskaPlayPart
{
    std::string file;
    JoinRange range;
};

class MatroskaDemuxer final : public IOContextDemuxer
{
   public:
    MatroskaDemuxer(const BufferedReaderManager& readManager);
    ~MatroskaDemuxer() override { readClose(); }
    void openFile(const std::string& streamName) override;
    int readPacket(MediaPacket& avPacket);
    void readClose() override;
    static void freeTrack(MatroskaTrack* track);
    int simpleDemuxBlock(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize) override;
    void getTrackList(std::map<int32_t, TrackInfo>& trackList) override;
    std::vector<AVChapter> getChapters() override;
    // only the reader the mux reads takes a second look at the sound (see TSDemuxer::allowSecondLook)
    void allowSecondLook() { m_secondLook = true; }
    // The end of the data only once the stream has been demuxed to its end. The last block of a file comes with the
    // end flag, and this demuxer reads it byte by byte and may stop part way through it, its demux block full. The
    // flag was passed on as it stood, and the reader of the track took the data of that call for the last: the rest of
    // the block was never demuxed. A join of two Matroska files of 1.26 MB each lost 45 of its 254 pictures that way.
    // Once the demux has ended it is the end, also where the parser stopped before the end of the file, at data it
    // cannot read: the reader of the file had not reached its end, the track readers were told "not ready", and each
    // asked again for ever, the parser ending at once each time.
    int getLastReadRez() override
    {
        if (m_demuxEnded)
            return AbstractReader::DATA_EOF;
        return m_lastReadRez == AbstractReader::DATA_EOF && (m_curPos < m_bufEnd || !m_outbox.empty()) ? 0
                                                                                                       : m_lastReadRez;
    }
    // The parts a player plays for this file, in order: those of its default edition when that edition is ordered,
    // or the files of a hard-linked chain when this file is the first of it. Empty when the file plays as it is.
    // `how` says what was found, for the log.
    static std::vector<MatroskaPlayPart> playTimeline(const std::string& file, std::string& how);
    [[nodiscard]] SourceEditions getSourceEditions() override;

    [[nodiscard]] bool isPidFilterSupported() const override { return true; }
    // Whether the track of a pid of getTrackList is audio or video
    [[nodiscard]] bool isAudioOrVideo(const int32_t pid) const
    {
        return pid >= 1 && pid <= num_tracks && tracks[pid - 1] &&
               (tracks[pid - 1]->kind == MatroskaTrackType::VIDEO || tracks[pid - 1]->kind == MatroskaTrackType::AUDIO);
    }
    [[nodiscard]] SoundTimes::Answer soundAround(const HoleAsked& hole, const PIDSet& taken,
                                                 bool noMore) const override;
    // (a play timeline is told in its first part only)
    [[nodiscard]] bool tellsSound() const override { return m_joinRanges.empty() || m_joinPart == 0; }
    int64_t getTrackDelay(const int32_t pid) override
    {
        if (m_firstTimecode.find(pid) == m_firstTimecode.end())
            return 0;

        // Find the first video track's timecode as reference point,
        // matching how TS/PS demuxers compute delay relative to video
        for (int i = 0; i < num_tracks; i++)
        {
            if (tracks[i]->kind == IOContextTrackType::VIDEO)
            {
                // Measured from the picture the video shows first, which for VC-1 in the Video for Windows
                // mapping can come after its first block (vfwVc1FirstShown), and for MPEG-1 and MPEG-2 before
                // it, or after it in a file cut inside a group; a second MPEG video track from the picture it
                // shows first as well.
                const auto it = m_firstTimecode.find(tracks[i]->number);
                const auto shown = m_shownAfterFirstBlock.find(tracks[i]->number);
                const auto own = m_shownAfterFirstBlock.find(pid);
                if (it != m_firstTimecode.end() && tracks[i]->number != pid)
                    return m_firstTimecode[pid] + (own == m_shownAfterFirstBlock.end() ? 0 : own->second) - it->second -
                           (shown == m_shownAfterFirstBlock.end() ? 0 : shown->second);
                if (it != m_firstTimecode.end())
                    return 0;
            }
        }

        return 0;
    }
    double getTrackFps(uint32_t trackId) override;
    bool getTrackSteps(uint32_t trackId, TrackSteps& steps) override;
    // (the rate readerRateNs gave before is asked for anew)
    void setLineFps(const uint32_t trackId, const double fps) override
    {
        m_lineFps[trackId] = fps;
        m_readerRateTrack = -1;
    }
    const uint8_t* getTrackCodecPrivate(int32_t pid, int& size) override;

    [[nodiscard]] int64_t getFileDurationNano() const override { return fileDuration; }
    // The file's WritingApp (Info), empty when it has none
    [[nodiscard]] std::string writingApplication() const { return m_writingApp; }
    [[nodiscard]] int64_t getDemuxedTime() const override { return m_demuxedTime; }
    bool getVideoSpanNano(int64_t& startNano, int64_t& endNano) override;
    // The first block of one track against the first block of another, in ns, read as the start of a track is read
    // against the video (srcstartdelay); false where that start is not read or either track has no block
    bool trackStartAgainstNano(int64_t track, int64_t reference, int64_t& nano) const;

    // Fetch an attached file by name. The bytes are read from the file when asked for, not held
    // from the header parse: one of these attachments is the preserved Dolby Vision metadata of a
    // whole feature, tens of megabytes, and the file is opened and thrown away twice during track
    // detection before anything wants it.
    bool getAttachment(const std::string& name, std::vector<uint8_t>& out) override;
    std::string getTitle() override { return m_title; }
    std::vector<std::vector<uint8_t>> getPassThroughAttachments() override;
    std::vector<std::vector<uint8_t>> getGlobalTags() override;
    std::map<uint64_t, std::vector<SourceTrackTag>> getTrackTags() override;
    std::map<uint64_t, int64_t> getTrackBytes() override;

   private:
    // the tags about each track; with `bytes`, the NUMBER_OF_BYTES statistics tag of each track as well
    std::map<uint64_t, std::vector<SourceTrackTag>> readTrackTags(std::map<uint64_t, int64_t>* bytes);

   public:
    [[nodiscard]] uint64_t getTrackUid(int pid) const override
    {
        return pid >= 1 && pid <= num_tracks && tracks[pid - 1] ? tracks[pid - 1]->uid : 0;
    }
    [[nodiscard]] int getStreamPlace(int pid) const override;

   private:
    std::map<int, int64_t> m_rawTrackType;  // the TrackType of each entry as the file gives it, by its place

   public:
    // A joined input, "a"+"b": the files in the order they are read, so that each part is framed as its own record
    // says when the stream reaches it.
    void setFileIterator(FileNameIterator* itr) override;

    // What a track needs to be copied as it is into a Matroska output: the source's CodecID, CodecPrivate and
    // BlockAdditionMapping bodies, from the header alone, so asking reads nothing else of the file.
    struct CopySource
    {
        std::string codecId;
        std::vector<uint8_t> codecPrivate;
        std::vector<std::vector<uint8_t>> addMappings;
        uint64_t maxBlockAddId = 0;  // MaxBlockAdditionID, 0 when the track's blocks have no BlockAdditions
    };
    bool getCopySource(int pid, CopySource& out) const;
    // From now on, and in every later file of a join, hand the track on block for block (ParsedCopyTrackData).
    void setTrackCopy(int pid);
    // From now on, and in every later file of a join, draw the ASS or SSA track with libass into PGS (AssDecoder).
    void setAssDrawing(int pid, const ass_render::Drawing& drawing);
    bool getBlockAdditionInfo(int pid, uint64_t& maxId, std::vector<std::vector<uint8_t>>& mappings) const override;
    bool takeBlockAdditions(int pid, int64_t pts, std::vector<uint8_t>& out) override;
    void keepBlockAdditions(const int pid) override { m_keepAdditionPids.insert(pid); }
    // The BlockAdditions of a track that a later file of a join declares and the first does not, as if the first did
    void declareBlockAdditions(const int pid, const uint64_t maxId, const std::vector<std::vector<uint8_t>>& mappings)
    {
        m_maxAddIds[pid] = maxId;
        m_addMappings[pid] = mappings;
    }
    // A file cut off inside a block: from when (s, in the file's own time) and in which track (as track= counts) the
    // first of it is missing, and where a join the mux read put it. Asked once the mux is over (main.cpp), as
    // MovDemuxer::cutOffFiles: the file ends there, so every track of it the job muxes is judged.
    struct CutOff
    {
        double from = 0;
        unsigned track = 0;
        // Where the missing part begins in the output, s, as each read that met the cut puts it: a read of the file
        // alone (from its first picture, its own clock need not start at 0), and a read as a part of a join or a play
        // timeline (where the part is put). A line of the file alone is judged by the first, a join by the second.
        std::set<double> aloneAt;
        std::set<double> joinAt;
    };
    static std::map<std::string, CutOff>& cutOffFiles();

   private:
    typedef Track MatroskaTrack;
    // setTrackCopy's tracks, and every track's BlockAdditionMapping bodies, by the pid of getTrackList (index + 1).
    std::set<int> m_copyPids;
    std::map<int, std::vector<uint8_t>> m_copyPrivates;  // the CodecPrivate of each copied track in the first file
    std::map<int, ass_render::Drawing> m_assPids;        // setAssDrawing's tracks
    std::map<int, std::vector<std::vector<uint8_t>>> m_addMappings;
    std::map<const Track*, std::vector<std::vector<uint8_t>>> m_addMappingsByTrack;  // while the header is read
    std::map<int, uint64_t> m_maxAddIds;                                             // MaxBlockAdditionID by pid
    std::map<const Track*, uint64_t> m_maxAddIdsByTrack;                             // while the header is read
    std::vector<uint8_t> m_pendingAdditions;  // the BlockAdditions of the BlockGroup being read
    // The BlockAdditions of the blocks of every other track, by pid and time, until the muxer takes them
    std::map<int, std::map<int64_t, std::vector<uint8_t>>> m_blockAddLog;
    std::set<int> m_keepAdditionPids;  // keepBlockAdditions
    void applyTrackCopy();
    void applyAssDrawing();
    typedef IOContextTrackType MatroskaTrackType;

    // An element of the file. Its ID is read first; its size field, which says where its data lies, once it is known
    // what is done with it (takeExtent).
    struct Element
    {
        uint32_t id = 0;
        int64_t idEnd = 0;      // where the size field begins, in the bytes read since the file was opened
        int64_t dataStart = 0;  // and the data
        int64_t dataSize = 0;
        bool sizeNotGiven = false;  // every value bit of the size field is set
        int depth = 0;              // how many masters are open in it, itself included
    };

    // The children of one master element, one after the other, up to the end of its data
    class Children
    {
       public:
        enum class Found
        {
            Child,
            None,      // the master has ended
            EndOfData  // the file has
        };
        Children(MatroskaDemuxer& reader, const Element& parent);
        Found next(Element& child);

       private:
        MatroskaDemuxer& m_reader;
        int64_t m_end;
        int m_depth;
    };

    // The data of a binary element, as much of it as the file holds
    struct Body
    {
        std::unique_ptr<uint8_t[]> bytes;
        int size = 0;
        bool whole = false;
    };

    // What a BlockGroup says of its block
    struct GroupFacts
    {
        int64_t duration = TIME_UNSET;  // in ticks
        bool hasReference = false;
    };

    class FrameSizes;

    std::optional<Element> m_waitingTop;  // an element beside the Clusters, or a Cluster, whose ID was met: read next
    std::deque<MediaPacket> m_outbox;     // the packets not handed out yet, each with its bytes
    MediaPacket m_handed;                 // the one handed out last, whose bytes go at the next read
    bool m_allRead = false;               // the end of the data was met
    std::vector<int> m_frameSizes;        // of the block being read
    bool m_demuxEnded = false;            // simpleDemuxBlock has met the end of the stream
    int64_t m_joinShiftNs = 0;            // a plain join: where the part being read is put, against its own clock
    bool m_tracksFinished = false;        // the converters were asked for what they still held
    bool queueFinalPackets();
    // The segment title, whole: a char[1024] cut a longer one at 1023 bytes, inside a letter outside ASCII if one was
    // there, and a Matroska output carried the cut title
    std::string m_title;

    int64_t fileDuration = 0;
    bool m_infoRead = false;  // the Info element was read in the header
    std::string m_writingApp;
    uint64_t m_timestampScale = 0;
    std::map<int64_t, int64_t> m_firstTimecode;
    // For a video track whose first picture is shown after its first block, how long after, in the file's units; less
    // than 0 where it is shown before it (the B pictures of an MPEG-1 or MPEG-2 group that is not closed). Either way
    // for MPEG-1 and MPEG-2 whose first blocks come before the first sequence header, which are not decoded.
    std::map<int64_t, int64_t> m_shownAfterFirstBlock;
    bool attachments_parsed = false;

    // Where each attached file's payload lives, rather than the payload itself.
    struct MatroskaAttachment
    {
        std::string name;
        int64_t dataPos = 0;
        int64_t dataSize = 0;
    };
    std::vector<MatroskaAttachment> m_attachments;
    std::string m_attachmentSource;  // the file the payloads are read back from
    std::string m_sourceName;        // the file openFile opened: getVideoSpanNano reads it on a handle of its own
    void loadAttachments(const std::string& fileName);
    void loadChapters(const std::string& fileName);
    void loadTrackExtras(const std::string& fileName);
    // Per track number, what loadTrackExtras found, under the keys the muxers read (srcflags, srccolour, ...).
    std::map<int64_t, std::map<std::string, std::string>> m_trackExtras;
    std::map<uint32_t, double> m_estimatedFps;  // getTrackFps for a video track without DefaultDuration, or of fields
    std::map<uint32_t, double> m_lineFps;       // setLineFps
    bool measureBlockTimes(const MatroskaTrack* track, bool& fields, double& spacingNs, size_t& count,
                           bool* progressive = nullptr);
    // The frame rate of the first sequence header in the blocks of an MPEG-2 track (0: none found), and whether its
    // sequence extension does not say progressive_sequence
    double mpeg2BlockFps(const MatroskaTrack* track, bool& interlaced);
    static double standardFps(double fps);
    void applyStartCodeRule();
    std::vector<std::string> m_joinFiles;  // the files of a joined input, in order; empty for a single file
    size_t m_joinPart = 0;                 // the part being read: one more for each header met inside the stream
    std::vector<JoinRange> m_joinRanges;   // a play timeline: the stretch of each part; empty for a plain join
    bool m_partVideoOn = false;            // the part's video has reached its first key frame
    bool m_partVideoDone = false;          // and its last
    bool keepBlock(const MatroskaTrack* track, int64_t ns, bool keyFrame);
    void nextJoinPart();
    // A plain join: the packets queued so far when each later file began (m_queuedPackets), and the bytes handed on
    // for each track when its first packet came out (takeJoinStarts)
    size_t m_queuedPackets = 0;
    size_t m_deliveredPackets = 0;
    std::vector<size_t> m_joinPacketMarks;
    std::map<int, int64_t> m_handedBytes;
    std::map<int, std::vector<int64_t>> m_joinStartBytes;
    // A plain join: the sound of each later part starts against its own picture (see keepJoinSound). Times in ns, on
    // the timeline of the join (m_joinShiftNs).
    struct JoinSound
    {
        int64_t origin = -1;       // where the first frame of the track is, the start of its reader's own clock
        int64_t end = -1;          // where the sound handed on so far ends; -1: not known
        int64_t prev = -1;         // the frame before in the part, for the step
        int64_t step = 0;          // the shortest time from one frame to the next
        int64_t lastStep = 0;      // the time from the frame before to the last one
        int vorbisFilePrev = 0;    // Vorbis: the block size of the packet before in the part being read, 0 at its start
        int vorbisHandedPrev = 0;  // and of the packet handed on before, which the reader counts on from
        int64_t shift = 0;         // how much later than its own times the sound of the part being read is muxed
        int64_t pad = 0;           // the padding at the end of the sound handed on so far (DiscardPadding)
        int64_t excess = 0;        // what is not sound at the joints so far and is still played (a codec delay)
        bool offered = false;      // a frame of the track has come in the part
        bool started = false;      // a frame of the track has been kept in the part
        bool pause = false;        // the sound of the part pauses before the frame that comes next (soundPause)
    };
    std::map<int, JoinSound> m_joinSound;    // by track (stream index)
    int64_t m_joinPartStartNs = 0;           // a plain join: the video length of the parts before the one being read
    bool m_joinPartStartKnown = true;        // each part before had a video span (or a duration)
    int64_t m_partFirstBlockNs = INT64_MIN;  // the earliest block time of the part being read, on its own clock
    int64_t m_partFirstVideoNs = INT64_MIN;  // the same of its video blocks
    int64_t m_joinBaseNs = INT64_MIN;        // a plain join: the first video time of its first part, its clock's 0
    bool m_joinShiftKnown = true;  // where each part is put is known (m_joinShiftNs): a part of unknown length is not
    std::map<int, std::vector<std::pair<int64_t, int64_t>>> m_timeGaps;  // by track, see takeTimeGaps
    // A sound track of one file that has no block for a while, with the picture going on (see noteSoundGap), in ns
    struct SoundGap
    {
        int64_t origin = -1;             // the first block of the track, the start of its reader's own clock
        int64_t prev = -1;               // the latest block time
        int64_t prevLen = 0;             // the length of its frames (soundLenNs); 0: not known
        int64_t step = 0;                // the shortest step from one block to the next
        int64_t lastStep = 0;            // the step from the block before it to it; 0: not known
        std::array<int64_t, 8> steps{};  // the last ones
        size_t stepCount = 0;
        // the longest of them that another one is as long as
        [[nodiscard]] int64_t longStep() const
        {
            auto sorted = steps;
            std::sort(sorted.begin(), sorted.end());
            return sorted[sorted.size() - 2];
        }
        int videoJumps = 0;         // m_videoJumps at the block before
        uint64_t skips = 0;         // m_skips at the latest block (see noteSkip)
        uint64_t videoSkips = 0;    // m_videoSkips at it
        uint64_t unknownSkips = 0;  // m_unknownSkips at it
        int64_t videoAtSkip = -1;   // m_videoBlocks at the first skip after it; -1: none since
        size_t part = 0;            // m_joinPart at the latest block (a part of an ordered edition)
    };
    std::map<int, SoundGap> m_soundGap;  // by track (stream index)
    int64_t m_gapVideoPrev = INT64_MIN;  // the time of the first video track's block before
    int m_gapVideoTrack = -1;
    int m_videoJumps = 0;  // how often the first video's time jumped, see noteSoundGap
    bool noteSoundGap(int track, int64_t ns, int64_t lenNs, int64_t frameNs, bool byData);
    int64_t soundPause(int track, int64_t ns, int64_t lenNs = 0);
    void noteTimelinePause(int track, int64_t fileNs, int64_t outNs, int64_t lenNs, bool byData);
    std::map<int, int64_t> m_timelineSoundStart;  // by track: its first frame on the timeline of an ordered edition
    void noteGapVideo(int track, int64_t ns);
    // Blocks of the file being read that are lost to damage (noteSkip): an element of a Cluster of an unknown kind, a
    // block of a track the file does not have, a BlockGroup without its Block. Of them, the ones whose bytes name a
    // video track, and the ones whose track cannot be told; and the blocks of the first video read, in which a loss of
    // the picture shows.
    uint64_t m_skips = 0;
    uint64_t m_videoSkips = 0;
    uint64_t m_unknownSkips = 0;
    uint64_t m_videoBlocks = 0;
    int64_t m_lastBlockNs = INT64_MIN;  // the latest block time read, on the clock of the file
    void noteSkip(const std::string& what, int64_t trackNumber, int64_t ticks, int64_t clusterTicks);
    void sayOnce(const std::string& line) const;
    bool skipUnknownChild(Element& element, int64_t& trackNumber, int64_t& ticks, int64_t clusterTime);
    bool skipUnknownTop(Element& element);
    // secondFrame: the call for the second frame of a laced block whose first frame was refused; it takes the place
    // of the first frame's call
    bool blockFitsTrack(const MatroskaTrack* track, const uint8_t* data, int size, int64_t ticks,
                        bool secondFrame = false);
    std::map<int64_t, bool> m_trackFits;  // by track number: whether the first block checked was of its codec
    // AAC, Opus, Vorbis and PCM (blockFitsTrack): whether a frame can be one of the track, -1 where it is not checked
    int soundFrameFits(const MatroskaTrack* track, const uint8_t* data, int size, int64_t ticks);
    static int pcmFrameBytes(const MatroskaTrack* track);  // the bytes of a sample frame of a PCM track, 0 if not PCM
    static int markedFrameFits(const MatroskaTrack* track, const uint8_t* data, int size);
    int64_t lostBlockTrack(const MatroskaTrack* named, const uint8_t* data, int size) const;
    // by track number: the blocks of the track that fitted from its first one on, -1 once one did not before
    // FITTING_START had (soundFrameFits)
    std::map<int64_t, int> m_trackFitRun;
    static constexpr int FITTING_START = 8;
    // The first blocks of an AAC, Opus or Vorbis track, by track number: where they are, to be read ahead only
    // where one of them does not fit (blockFitsTrack)
    struct TrackStart
    {
        int64_t at = -1;      // the cluster of the track's first block, in the bytes read (fileAt)
        int read = 0;         // the blocks of the track checked before its run of FITTING_START was complete
        int blockPlace = -1;  // the place the block being checked took among them (its second frame takes it too)
        int lead = -1;        // leadingBlocks, once asked; -1 not yet
        int aac = -1;         // holdsAacFrames, once asked: 1 or 0; -1 not yet
    };
    // TrackStart::blockPlace of a block whose first frame was left out as no frame (not counted, as in the look ahead)
    static constexpr int NOT_COUNTED = -2;
    std::map<int64_t, TrackStart> m_trackStart;
    TrackStart& trackStart(const MatroskaTrack* track);
    bool fileAt(int64_t at, std::string& file, int64_t& from);
    std::vector<int64_t> m_joinFileSizes;  // of the join's files, by fileAt; -1 where not readable
    // a block of the first blocks of a track, read ahead: its time in the file, its frames, and whether its first frame
    // can be one of the track (soundFrameFits; -1 not checked); oversized: an AAC block that cannot be a frame
    struct AheadBlock
    {
        int64_t ticks = 0;
        int laces = 1;
        int fit = -1;
        bool oversized = false;
    };
    std::vector<AheadBlock> blocksAhead(const MatroskaTrack* track, const TrackStart& start, size_t count);
    int leadingBlocks(const MatroskaTrack* track, TrackStart& start);
    bool holdsAacFrames(const MatroskaTrack* track, const TrackStart& start);
    static constexpr int LEAD_BLOCKS = 2 * FITTING_START;  // the first blocks the zone before the run is told from
    // the first blocks a run of AAC frames is looked for in (holdsAacFrames)
    static constexpr int AAC_EVIDENCE_BLOCKS = 6 * FITTING_START;
    std::map<int64_t, std::unique_ptr<VorbisStreamReader>> m_vorbisModes;  // by track number, null: not readable
    const VorbisStreamReader* vorbisModes(const MatroskaTrack* track);
    static int64_t blockSoundNs(const MatroskaTrack* track, const uint8_t* data, const int* laceSize, int laces,
                                int size);
    static int64_t pcmSoundNs(const MatroskaTrack* track, int64_t bytes);
    int64_t soundLenNs(const MatroskaTrack* track, const uint8_t* data, const int* laceSize, int laces, int size);
    // by track number: the block size of the Vorbis packet before, for its length (soundLenNs); 0 not known
    std::map<int64_t, int> m_vorbisPrevBlock;
    // A gap in the times of a sound track whose reader places it by the data (Opus, Vorbis, FLAC; see noteSoundGap):
    // it comes before the first packet of the track queued as number packet or after it (m_queuedPackets), where the
    // bytes handed on for the track at that packet say (simpleDemuxBlock, takeTimeJumps)
    struct PlacedGap
    {
        size_t packet;
        int64_t toNs;
        int64_t atNs;
        int64_t gapNs;
    };
    std::map<int, std::deque<PlacedGap>> m_placedGaps;  // by track (stream index)
    std::map<int, std::vector<TimeJump>> m_soundJumps;  // by track, see takeTimeJumps (the picture's marks too)
    // The picture after lost blocks (markVideoBlock): a loss that can be of the picture was seen since the first
    // video's block before; the first video blocks queued, not delivered yet; the bytes handed on, the times and the
    // decoding leads of the last four delivered; the time up to which each block's time is handed on, -1 for none
    bool m_videoLossPending = false;
    bool m_nextPartHeader = false;  // the header of the next file of a join is being read
    struct VideoBlock
    {
        size_t packet;    // its first packet (m_queuedPackets)
        int64_t ns;       // its time in the file
        int64_t leadNs;   // its time less the time it is decoded at; -1: not known
        bool afterLoss;   // the first after a loss
        uint64_t id = 0;  // its place among the first video's blocks (PictureHoles)
    };
    std::deque<VideoBlock> m_videoBlocksQueued;
    struct HandedVideo
    {
        int64_t byte;
        int64_t ns;
        int64_t leadNs;
        uint64_t id = 0;
    };
    std::deque<HandedVideo> m_videoHanded;
    std::deque<std::pair<int64_t, int64_t>> m_videoBytes;  // the number of each of the last blocks, and its byte
    int64_t m_lossSince = -1;                              // where the steps asked at the last loss begin
    std::deque<HandedVideo> m_videoEarlier;                // the ones before those
    std::multiset<int64_t> m_videoPtsWindow;  // the times of the last blocks not decoded yet (noteVideoBlock)
    static constexpr size_t VIDEO_REORDER = 4;
    int64_t m_videoFollowNs = -1;
    void noteVideoBlock(int64_t ns);
    void markVideoBlock(int pid, const VideoBlock& block);
    void videoMark(int pid, int64_t at, int64_t ns, int64_t leadNs, int64_t kind);
    // A hole in the times of the first video's blocks, where none is lost (PictureHoles, settled as the decoding times
    // are, up to the 2 s a jump of the clock begins at): the last blocks delivered, by their place, and the marks for
    // those not delivered yet
    struct HoleBlock
    {
        int64_t pts;
        uint64_t id;
        int steps = 0;  // how often the clock of the file went back before it (ClockSteps)
    };
    ClockSteps m_clockSteps;  // of the first video, on the 90 kHz clock
    void noteClockStep(int64_t ns);
    // Blocks of the picture lost beside a pause of picture and sound (LossPauses): the marks of a loss wait until the
    // times up to their block are settled (its place, as the byte of a step), then for what the sound does at the long
    // steps before it; the data from the first block after the loss on waits with them (heldTail)
    struct LossBlock
    {
        int64_t pts;
        int64_t byte;
        int64_t readAt;  // m_processedBytes when it was read
        int steps;
        bool afterLoss;  // blocks are missing before it
    };
    struct LossMark
    {
        HandedVideo picture;
        int64_t kind;
        int64_t since;  // the steps after this block are asked
    };
    LossPauses<LossBlock, LossMark> m_lossPauses{INT64_C(1000000000)};
    std::deque<LossMark> m_lossMarks;
    std::deque<int64_t> m_lossHeld;  // where the blocks of those marks begin, those before a loss left out
    std::multiset<int64_t> m_lossTimes;
    std::deque<LossBlock> m_lossRecent;
    int64_t m_lossSettled = 0;  // the block of the last time settled
    void noteLossTime(int64_t ns, uint64_t id);
    void settleLossTime();
    void lossMark(const HandedVideo& picture, int64_t kind, int64_t since);
    void handLossMark(const LossMark& mark);
    void settleLossMarks(bool ended);
    PictureHoles<HoleBlock> m_holes{VIDEO_REORDER, 0, INT64_C(2000000000)};
    // longer ones, up to 10 s, where the sound runs on
    PictureHoles<HoleBlock> m_longHoles{VIDEO_REORDER, 0, INT64_C(10000000000)};
    std::deque<PictureHoles<HoleBlock>::Found> m_holesWaiting;  // holes whose sound is not read yet (handOnHoles)
    SoundTimes m_soundTimes{INT64_C(1000000000)};
    PIDSet m_takenPids;  // of the latest simpleDemuxBlock
    // The marks of the holes whose sound is known (SoundTimes). ended: no more of the file comes
    void handOnHoles(bool ended);
    // The files of a join read before this one, and where the times of this one begin (INT64_MIN: not known)
    std::map<size_t, SoundPart> m_soundParts;
    static constexpr int FILE_START = 0;  // the key of SoundPart::base: one start for all tracks
    [[nodiscard]] int64_t partStartNs() const;
    [[nodiscard]] int64_t partOnTimelineNs() const { return m_joinPartStartKnown ? m_joinPartStartNs : INT64_MIN; }
    [[nodiscard]] size_t soundFiles() const { return (std::max)(m_joinFiles.size(), size_t{1}); }
    // The sound at a hole where it lies far later in the file than the picture: a second look at the file reads on to
    // it, the sound alone, muted, on this thread. Unknown: it could not be made
    SoundTimes::Answer soundAhead(const PictureHoles<HoleBlock>::Found& found, const SoundTimes::BesideLoss* loss);
    std::unique_ptr<MatroskaDemuxer> m_ahead;
    size_t m_aheadPart = 0;  // the file of the join it reads
    bool m_aheadEnded = false;
    bool m_secondLook = false;   // the mux's own reader: it may take a second look (allowSecondLook)
    bool m_aheadLook = false;    // this demuxer is such a second look: it looks no further ahead itself
    bool m_aheadFailed = false;  // a second look failed: said once, not tried again
    // The picture bytes handed on when each waiting hole was found. A hole waits for its sound up to
    // SoundTimes::aheadBytes on; the blocks handed from HOLE_BACK_BYTES before the first waiting hole on are kept for
    // its marks
    std::deque<int64_t> m_holesWaitingRead;  // m_processedBytes when each was found
    std::deque<int64_t> m_holesWaitingByte;
    static constexpr int64_t HOLE_BACK_BYTES = INT64_C(16) * 1024 * 1024;
    // the time the sound of another file is measured from: that of the first block of the video, else of a track (0)
    [[nodiscard]] int64_t fileStartNs() const;
    bool soundAtHole(const PictureHoles<HoleBlock>::Found& found, int64_t readAt, bool ended,
                     SoundTimes::Answer& answer, bool left, int steps, const SoundTimes::BesideLoss* loss = nullptr);
    // a hole left to the rate, its warning, and m_processedBytes when it was found
    struct LeftHole
    {
        PictureHoles<HoleBlock>::Left at;
        std::string line;
        int64_t readAt;
        int steps;
    };
    std::deque<LeftHole> m_leftWaiting;
    void sayLeftHoles(bool ended);
    int m_holesLeftSaid = 0;  // the warnings of holes left to the rate said (sayLeftHoles)
    // given the files to read (setFileIterator): the demuxer the mux reads, and not a look at the file, which does not
    // know fps= of the line and so not the rate the reader times the pictures at
    bool m_muxRead = false;
    int64_t readerRateNs(int track);
    int m_readerRateTrack = -1;  // the track readerRateNs was last asked for, and its answer
    int64_t m_readerRateNs = 0;
    int64_t m_readerAltNs = 0;  // and the other rate the times may step at (PictureHoles::setRate)
    uint64_t m_videoBlockIds = 0;
    std::deque<std::pair<uint64_t, HandedVideo>> m_holeHanded;
    std::map<uint64_t, int64_t> m_holeMarks;
    static bool takesLossMarks(const MatroskaTrack* track);
    std::vector<TimeJump> takeTimeJumps(int pid) override;
    [[nodiscard]] int64_t heldTail(int pid) const override;
    [[nodiscard]] bool holeWaits(int pid) const override
    {
        return pid == m_gapVideoTrack + 1 && (!m_holesWaiting.empty() || !m_lossHeld.empty());
    }
    bool keepJoinSound(int track, int64_t ns, int64_t lengthNs, int64_t leadNs = 0, int64_t padNs = 0,
                       bool readerTrims = false, bool counted = false, bool variable = false);
    static bool isJoinTimedCodec(const MatroskaTrack* track);
    static bool isJoinDelayCodec(const MatroskaTrack* track);
    static bool isJoinVarCodec(const MatroskaTrack* track);
    std::map<int, std::unique_ptr<VorbisStreamReader>> m_joinVorbis;  // by track: the modes of its setup header
    int joinVorbisBlock(int track, const uint8_t* packet, int size);
    static int flacFrameSamples(const uint8_t* p, int size);
    static int flacSampleRate(const MatroskaTrack* track);
    int64_t m_blockDiscardNs = 0;  // the DiscardPadding of the block group being read
    std::vector<std::pair<int64_t, int64_t>> takeTimeGaps(int pid) override;
    std::vector<int64_t> takeJoinStarts(int pid) override;
    std::vector<int64_t> takeTouchingCues(int pid) override;
    std::vector<std::pair<int64_t, int64_t>> takeNextCueStarts(int pid) override;

   public:
    // A join of Matroska files without video, beside a video joined from as many files: where each file starts, in
    // ns, the first at 0 (METADemuxer::placeJoinedSubtitles)
    void setJoinStarts(std::vector<int64_t> ns) { m_joinStartsNs = std::move(ns); }

   private:
    std::vector<int64_t> m_joinStartsNs;
    std::map<int, std::vector<int64_t>> m_touchingCues;                       // by track, see takeTouchingCues
    std::map<int, std::vector<std::pair<int64_t, int64_t>>> m_nextCueStarts;  // by track, see takeNextCueStarts
    int64_t m_clusterPos = -1;          // where the cluster being read begins in the file
    std::unique_ptr<File> m_aheadFile;  // the file again, for nextBlockAt
    std::string m_aheadName;
    int64_t m_aheadEnd = 0;
    int64_t nextBlockAt(int64_t trackNumber, int64_t after);

   public:
    // Where the last look ahead of a track (nextBlockAt) stopped: the walk goes on from there for the next block of the
    // same track in the same clusters
    struct AheadWalk
    {
        int64_t cluster = -1;    // the cluster the walk began at (m_clusterPos)
        int64_t after = 0;       // the time it was asked for
        int64_t next = -1;       // the time it found, -1 for none in its clusters
        int64_t child = -1;      // the element after the block found, inside its cluster; -1 for none
        int64_t clusterEnd = 0;  // and that cluster's end, its time, whether its size is unknown
        uint64_t clusterTime = 0;
        bool openCluster = false;
        int clustersLeft = 0;  // the clusters the walk may still enter
    };

   private:
    std::map<int64_t, AheadWalk> m_aheadWalks;  // by track number

    // The elements of the file and their values (matroskaReader.cpp). A value is none where the data ends before the
    // size field of its element.
    static int readVarUint(const uint8_t* data, int32_t size, uint64_t* num);
    static int oneFrameLaceSize(const uint8_t* data, int size);
    int peekByte();
    [[nodiscard]] int nextNumberWidth(int first, int most) const;
    Element takeId(int width, int depth);
    bool nextTopElement(Element& element);
    bool takeExtent(Element& element);
    template <typename Handle>
    bool eachChild(const Element& parent, Handle&& handle);
    bool skip(Element& element);
    void skipUnused(Element& element, const char* where);
    uint64_t wholeNumber(const Element& element, const char* kind);
    std::optional<uint64_t> takeUnsigned(Element& element);
    std::optional<int64_t> takeSigned(Element& element);
    std::optional<double> takeFloat(Element& element);
    std::optional<std::string> takeText(Element& element);
    Body readBody(const Element& element);
    std::optional<Body> takeBinary(Element& element);

    // The header of a file, up to its first Cluster
    void readHeader(Element first);
    bool readEbmlHeader(const Element& header);
    void readSegmentHead(const Element& segment);
    void readInfo(const Element& info);
    void readCues(const Element& cues);
    void dropTracks();
    void readTracks(const Element& list);
    void readTrackEntry(const Element& entry);
    static bool takeTrackType(MkvTrack& track, int32_t value);
    void readTrackField(MkvTrack& track, Element& child);
    void readVideoSettings(MkvTrack& track, const Element& video);
    void readAudioSettings(MkvTrack& track, const Element& audio);
    void readEncodings(MkvTrack& track, const Element& encodings);
    [[nodiscard]] int trackIndexByNumber(int64_t num) const;
    // Tracks or Info, read where the SeekHead says when they follow the clusters
    void readAfterClusters(uint32_t wanted);

    // The Clusters and their blocks
    static void freePayload(MediaPacket& packet);
    void queuePacket(const MediaPacket& packet);
    void readNextTop();
    void readCluster(const Element& cluster);
    std::optional<Body> takeBlockBody(Element& element, int64_t clusterTicks);
    void readBlockGroup(const Element& group, int64_t clusterTicks);
    void readBlock(const Body& block, int64_t pos, int64_t clusterTicks, const GroupFacts* group);
    bool unpackFrame(const MatroskaTrack* track, uint8_t*& frame, int& size, int left);
    void inflateFrame(const uint8_t* data, int size);
    static int getTrackType(const MatroskaTrack* track);

    // What planBlock decides for one block before its frames are handed on, and where its next frame begins
    // (keepLace). Times in ns.
    struct BlockTiming
    {
        bool timeline = false;        // the file is read as a play timeline
        int64_t blockNs = 0;          // the block's time on the clock of its file; TIME_UNSET: none
        bool isVideo = false;         // a block of a video track
        bool keepVideo = true;        // a video block inside the stretch of its part (keepBlock)
        int64_t timelineShiftNs = 0;  // what moves the block's packets to where they play
        bool delayCodec = false;      // isJoinDelayCodec
        bool varCodec = false;        // isJoinVarCodec
        bool joinSound = false;       // a sound block placed on the timeline of a plain join (keepJoinSound)
        int64_t soundNs = 0;          // the length of the block (soundLenNs); 0 where not asked
        int64_t laceLenNs = 0;        // the length of one frame; 0: not known
        int64_t leadNs = 0;           // the pre-skip of an Opus track
        bool opus = false;            // an Opus track
        int64_t joinNs = 0;           // the block's time on the timeline of the join
        bool flac = false;            // a FLAC track
        int flacRate = 0;             // its sample rate in a plain join; 0: not asked
        int64_t laceOffNs = 0;        // where the next frame begins after the block's first, in a plain join
        int64_t discardNs = 0;        // the DiscardPadding of the block's group
    };
    int64_t takeBlockDiscard();
    void noteUnreadTrackNumber(int64_t clusterTicks);
    void noteStrayBlock(int track, int64_t trackNumber, int size, const uint8_t* data, int64_t clusterTicks);
    void noteBadLaceSizes(int track, int16_t blockTime, int64_t clusterTicks);
    bool blockOfOtherCodec(int track, const uint8_t* data, const int* laceSize, int laces, int size, int16_t blockTime,
                           int64_t clusterTicks);
    static int64_t trackScaledTime(const MatroskaTrack* track, int64_t timecode);
    BlockTiming planBlock(int track, int64_t timecode, const uint8_t* data, const int* laceSize, int laces, int size,
                          int64_t duration, int isKeyframe, int64_t discardNs);
    bool keepLace(BlockTiming& bt, int track, int n, int laces, const uint8_t* data, int laceSize, int64_t timecode,
                  int64_t duration);
    [[nodiscard]] int64_t toInternalTime(int64_t t) const;
    [[nodiscard]] int64_t lastTimeCounted() const;
    int64_t blockPacketPts(int64_t timecode, int64_t shiftNs);
    [[nodiscard]] int64_t blockPacketDuration(const MatroskaTrack* track, int64_t duration) const;
    bool prependStrippedBytes(const MatroskaTrack* track, int offset, int sliceSize, uint8_t*& curPtr, int& curSize);
    void limitClusterUnpack(int packedSize);
    static bool sliceFits(int curSize, int sliceSize, int offset);
    void noteBlockSideData(int track, int n, int laces, int64_t pts, int64_t timecode, int64_t duration, bool timeline);
    void passBlockExtras(int track, int n, int laces, int64_t discardNs);
    static int64_t nextFrameTime(int64_t timecode, int64_t duration);
    void keepPendingAdditions(uint8_t* body, int bodySize);
    static void noteUnknownInGroup(int64_t number, int64_t ticks, int64_t& lostTrack, int64_t& lostTicks);
    void noteGroupWithoutBlock(int64_t lostTrack, int64_t lostTicks, int64_t clusterTicks);
    int noteCutOffBlock(uint8_t** binary, int got, int64_t clusterTime);
    void noteClusterPastData();
    void noteUnknownInCluster(int64_t number, int64_t ticks, int64_t clusterTicks);
    bool finishTracksOnce();
    void beginNextJoinFile();
    void endNextJoinFile();
    void clearTrackFacts();
    void makeTrackConverter(MatroskaTrack* track);
    void finishTrackSetup();
    void takeLanguageBcp47(MatroskaTrack* track, const std::string& text);
    void keepAdditionMapping(const MatroskaTrack* track, uint8_t* body, int bodySize);
    static void applyLanguageBcp47(MatroskaTrack* track);

    std::map<uint64_t, AVChapter> chapters;
    MemoryBlock m_tmpBuffer;
    int64_t m_clusterUnpacked = 0;   // what the compressed blocks of the cluster being read grew by when unpacked
    bool m_unpackSaid = false;       // a cluster that unpacked to more than that was said
    int64_t m_demuxedTime = -1;      // the latest block time read, as the packets carry it (getDemuxedTime)
    bool m_beginsPastClock = false;  // the first block lies past the last time the packets' clock is used for
};

#endif
