// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef META_DEMUXER_H_
#define META_DEMUXER_H_

#include <chrono>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "abstractDemuxer.h"
#include "abstractStreamReader.h"
#include "assRender.h"
#include "avPacket.h"
#include "bufferedReaderManager.h"
#include "streamDiscoveryData.h"
#include "vodCoreException.h"

// META file demuxer

class TrueHDAC3MergeReader;

struct StreamInfo
{
    AbstractReader* m_dataReader;
    AbstractStreamReader* m_streamReader;
    StreamInfo(AbstractReader* dataReader, AbstractStreamReader* streamReader, const std::string& streamName,
               const std::string& fullStreamName, int pid, bool isSubStream = false)
        : m_data(nullptr)
    {
        m_streamName = streamName;
        m_fullStreamName = fullStreamName;
        m_dataReader = dataReader;
        m_readerID = dataReader->createReader(streamReader->getTmpBufferSize());
        if (!dataReader->openStream(m_readerID, m_streamName.c_str(), pid, &streamReader->getCodecInfo()))
            THROW(ERR_CANT_OPEN_STREAM, "Can't open stream: " << m_streamName)
        m_streamReader = streamReader;
        m_pid = pid;
        m_readCnt = 0;
        m_lastAVRez = AbstractStreamReader::NEED_MORE_DATA;
        m_lastDTS = 0;
        lastReadRez = 0;
        m_flushed = false;
        m_timeShift = 0;
        m_isEOF = false;
        m_notificated = true;
        m_asyncMode = true;
        m_blockSize = 0;
        m_isSubStream = isSubStream;
        m_mergeAc3ReaderId = -1;
        m_mergeAc3DataReader = nullptr;
        m_clipStartTaken = false;
    }

    int read();
    void giveCoreGaps(TrueHDAC3MergeReader* mergeReader, AbstractReader* ac3Reader) const;

    int m_mergeAc3ReaderId;
    AbstractReader* m_mergeAc3DataReader;

    int m_lastAVRez;
    bool m_waited = false;  // the last read of the track answered DATA_DELAYED (StreamReader::afterWait)
    int64_t m_readCnt;
    bool m_notificated;
    int m_readerID;
    uint32_t m_blockSize;
    int64_t m_lastDTS;
    uint8_t* m_data;
    std::string m_streamName;
    std::string m_fullStreamName;
    std::vector<std::string>
        m_sourceFiles;  // every file read for this track: the clips of a playlist, each joined file
    int lastReadRez;
    int m_pid;
    bool m_flushed;
    int64_t m_timeShift;
    uint64_t m_srcTrackUid = 0;  // the source's TrackUID, for the tags about this track (getTrackTags)
    std::string m_lang;
    std::string m_langBCP47;      // the source container's BCP 47 tag, when it had one
    bool m_langFromName = false;  // m_lang was typed into the file name: it is written as typed (--lang-codes)
    std::string m_codec;
    std::map<std::string, std::string> m_addParams;
    bool m_isEOF;
    bool m_asyncMode;
    bool m_isSubStream;
    bool m_clipStartTaken;  // the start of the clip in which this stream begins has been added to m_timeShift
    // The gaps a join put in this stream's times (takeTimeGaps), in the internal clock, the packet after each not read
    // yet; and that packet, held back until the other streams have come up to its time (METADemuxer::readPacket)
    std::vector<int64_t> m_joinGaps;
    int64_t m_markGap = 0;   // a move of the clock by PES marks not yet given to a packet with data (readPacket)
    bool m_dataOut = false;  // a packet with data of the stream has been handed on (a gap at its start, readPacket)
    bool m_held = false;
    MediaPacket m_heldPacket;
};

enum class DemuxerReadPolicy
{
    drpReadSequence,
    drpFragmented
};

class METADemuxer;

class ContainerToReaderWrapper final : public AbstractReader
{
   public:
    struct DemuxerData
    {
        std::map<int32_t, DemuxerReadPolicy> m_pids;
        PIDSet m_pidSet;  // same as pids
        PIDSet m_sounds;  // the sound tracks of it that are muxed
        // By how much timeshift= moves a track off the place its file gives it, in ns; fromStart: off its own start,
        // which the demuxer knows (AbstractDemuxer::soundLeadNs)
        struct Moved
        {
            int64_t ns;
            bool fromStart;
        };
        std::map<int, Moved> m_moved;
        int64_t m_pictureMoved = 0;
        AbstractDemuxer* m_demuxer;
        std::string m_streamName;
        DemuxedData demuxedData;
        FileNameIterator* m_iterator;
        std::map<uint32_t, uint32_t> lastReadCnt;
        std::map<uint32_t, uint32_t> lastReadRez;
        DemuxerData()
        {
            m_demuxer = nullptr;
            m_firstRead = true;
            m_iterator = nullptr;
            m_allFragmented = true;
        }
        bool m_firstRead;
        bool m_allFragmented;  // // container reader does not contain any sequence track reader(s)
    };

    struct ReaderInfo
    {
        ReaderInfo(DemuxerData& demuxerData, const int pid) : m_demuxerData(demuxerData), m_pid(pid) {}

        DemuxerData& m_demuxerData;
        int m_pid;
        int64_t m_readAheadTo = INT64_MIN;  // setReadAhead
        bool m_gotData = false;             // a block of this track has been handed on (readBlock)
    };

    ContainerToReaderWrapper(const METADemuxer& owner, const BufferedReaderManager& readManager)
        : m_readBuffOffset(0), m_readManager(readManager), m_owner(owner)
    {
        const auto& brm = const_cast<BufferedReaderManager&>(readManager);

        m_blockSize = brm.getBlockSize();
        m_allocSize = brm.getAllocSize();
        m_prereadThreshold = brm.getPreReadThreshold();

        m_readerCnt = 0;
        m_discardedSize = 0;
        m_terminated = false;
    }
    uint8_t* readBlock(int readerID, uint32_t& readCnt, int& rez, bool* firstBlockVar = nullptr) override;
    bool seek(int readerID, int64_t offset) override { return false; }
    bool incSeek(int readerID, int64_t offset) override { return false; }
    void notify(int readerID, uint32_t dataReaded) override {}
    int createReader(int readBuffOffset = 0) override;
    // The filter of a track of a source read through a container, or nullptr when the track has none
    [[nodiscard]] SubTrackFilter* pidFilterOf(const std::string& streamName, int pid) const;
    void deleteReader(int readerID) override;
    bool openStream(int readerID, const char* streamName, int pid = 0, const CodecInfo* codecInfo = nullptr) override;
    void setFileIterator(const char* streamName, FileNameIterator* itr);
    void resetDelayedMark() const;
    [[nodiscard]] int64_t getDiscardedSize() const { return m_discardedSize; }

    bool gotoByte(int readerID, int64_t seekDist) override { return false; }
    void terminate();
    std::map<std::string, DemuxerData> m_demuxers;
    bool m_untimedSound = false;  // sound of a file of its own is muxed, which gives no times (an .ac3 file)
    // ASS and SSA tracks drawn with libass, by file and pid: handed to the Matroska reader when the track is opened
    std::map<std::pair<std::string, int>, ass_render::Drawing> m_assDrawing;
    // The timeshift of a TextST track, in 90 kHz ticks, applied where its times are read
    std::map<std::pair<std::string, int>, int64_t> m_textStShift;

    /// Retrieve the track's codec-private blob via the underlying demuxer.
    /// @param readerID  The reader ID used when the stream was registered.
    /// @param[out] size  Receives the codec-private size.
    /// @returns  Pointer to the blob, or nullptr if unavailable.
    const uint8_t* getTrackCodecPrivate(uint32_t readerID, int& size);
    // Where the stream begins on the timeline of a join, in 90 kHz (see AbstractDemuxer::getTrackClipStart).
    int64_t getTrackClipStart(uint32_t readerID);
    // The gaps the demuxer found in the stream's times (see AbstractDemuxer::takeTimeGaps).
    std::vector<std::pair<int64_t, int64_t>> takeTimeGaps(uint32_t readerID);
    std::vector<AbstractDemuxer::TimeJump> takeTimeJumps(uint32_t readerID);
    std::vector<AbstractDemuxer::FramePlace> takeFramePlaces(uint32_t readerID);
    int64_t takeDamagedBytes(uint32_t readerID);
    [[nodiscard]] bool placesTrueHd(uint32_t readerID) const;
    // The sound goes to files of its own (AbstractDemuxer::setRawSound), for the demuxers made from here on
    void setRawSound(const bool raw) { m_rawSound = raw; }
    bool m_rawSound = false;
    std::vector<int64_t> takeJoinStarts(uint32_t readerID);
    // The text subtitles the next one follows at once (see AbstractDemuxer::takeTouchingCues).
    std::vector<int64_t> takeTouchingCues(uint32_t readerID);
    // The text subtitles whose next one starts after a gap (see AbstractDemuxer::takeNextCueStarts).
    std::vector<std::pair<int64_t, int64_t>> takeNextCueStarts(uint32_t readerID);
    // Where the next file of a join of MP4 files plays, for drawn text (see MovDemuxer::addJoint).
    std::vector<int64_t> takeJoints(uint32_t readerID);
    // A track whose packets are sparse (subtitles) and due before the others of its file, by a negative timeshift:
    // while it has none, its file is read on up to this time (the internal clock of the demuxer's packets), so that
    // they are there when due.
    void setReadAhead(uint32_t readerID, int64_t until);
    // timeshift= of a track (DemuxerData::m_moved)
    void setMoved(uint32_t readerID, bool picture, int64_t ns, bool fromStart);

   private:
    int64_t m_discardedSize;

    int32_t m_readerCnt;
    size_t m_readBuffOffset;
    const BufferedReaderManager& m_readManager;
    std::map<uint32_t, ReaderInfo> m_readerInfo;
    void prepareBuffers(DemuxerData& demuxerData) const;
    // AbstractDemuxer::OtherSound of the demuxer asking: the other files are read on until their sound tells
    SoundTimes::Answer soundElsewhere(const AbstractDemuxer* asking, const AbstractDemuxer::HoleAsked& hole);
    static SoundTimes::Answer askSound(const DemuxerData& data, const AbstractDemuxer::HoleAsked& hole,
                                       int64_t pictureMoved, bool noMore);
    std::set<const AbstractDemuxer*> m_beingRead;  // the files that ask, or are read on for one that asks
    std::set<const AbstractDemuxer*> m_holeSaid;
    // The gaps of the picture closed beside sound without times: where each begins in the file asking, and its length
    std::map<const AbstractDemuxer*, std::map<int64_t, int64_t>> m_closedUntimed;
    const METADemuxer& m_owner;
    bool m_terminated;
};

typedef std::map<std::string, MPLSParser> MPLSCache;

struct DetectStreamRez
{
    DetectStreamRez() : fileDurationNano(0) {}

    AVChapters chapters;
    std::vector<CheckStreamRez> streams;
    int64_t fileDurationNano;
    // Where the video starts and ends on the file's own clock (AbstractDemuxer::getVideoSpanNano); the end is 0 when
    // the container could not say.
    int64_t videoStartNano = 0;
    int64_t videoEndNano = 0;
    // A Matroska file's WritingApp, empty for other files. The window takes it to tell a file tsMuxeR wrote.
    std::string writingApp;
    // Why a TS gave no track at all: it has no PAT, or no PMT of the programs its PAT names. Empty otherwise. Only the
    // listing says it (main.cpp): a mux whose meta line names the codec and the PID reads such a track without them,
    // and the probes of a mux take this result as well.
    std::string noTracksReason;
};

// ISO 639-2 gives twenty languages two codes, a bibliographic one and a terminological one,
// German being "ger" and "deu". eac3to reports the first, tsMuxeR has reported the second, and a
// disc may carry either. Which one is REPORTED is the user's to choose; what gets written is not
// affected, because a lang= in a meta file reaches the disc exactly as typed.
//
// The table in metaDemuxer.cpp holds twenty-four rows, not twenty. Four of them are deprecated and
// are accepted on the way IN only, so that an older disc still reads: jaw, mol, scc and scr. Those
// four must never be produced, which is why each row carries a flag saying whether it is current.
enum class LangCodeStyle
{
    Source,          // whatever the source says, converted neither way
    Terminological,  // ell, deu, nld. The default, and what tsMuxeR has always done
    Bibliographic    // gre, ger, dut. What eac3to shows
};

void setLangCodeStyle(LangCodeStyle style);
LangCodeStyle getLangCodeStyle();

std::string toIso639_2T(const std::string& lang);
std::string toIso639_2B(const std::string& lang);
std::string applyLangCodeStyle(const std::string& lang);
// Three letters, as a language code of a disc is: a playlist whose field holds spaces or other bytes names no language
bool isLanguageCode(const std::string& lang);
// The ISO 639-2 code (terminological form) of a BCP 47 language tag, from its primary subtag; empty when it has none.
std::string iso639FromBcp47(const std::string& tag);
// Why a file could not be opened, as far as it can be told, in brackets after a space: " (it does not exist)"
std::string openFailureReason(const std::string& fileName);
// What a disc image or a disc folder given as a source is, and what to give instead; empty for other names
std::string discSourceHint(const std::string& fileName);

// ** THE DEFAULT OF --playlist-clips, IN THIS ONE PLACE. ** true: a Blu-ray playlist that plays only a part of a clip
// gets only that part (--playlist-clips=played). false: every clip of a playlist is muxed whole, from its first picture
// to its last, whatever part of it the playlist plays (--playlist-clips=whole).
constexpr bool PLAYLIST_CLIPS_PLAYED_BY_DEFAULT = true;

// The kind of track a container declares: a transport stream by its stream type, a Matroska file by the first letter
// of the codec ID (A_ sound, V_ video). Detection asks the probes of that kind first (METADemuxer::detectTrackReader).
enum class DeclaredKind
{
    None,  // nothing declared, or a type that names no codec: every probe in the order they always ran
    Sound,
    Video
};

class METADemuxer final : public AbstractDemuxer
{
   public:
    METADemuxer(const BufferedReaderManager& readManager);
    ~METADemuxer() override;
    int readPacket(MediaPacket& avPacket);
    // A packet that readPacket gave and a cut leaves out: a record of an SRT demux gives its number back
    // (SRTStreamReader::recordLeftOut)
    static void packetLeftOut(const MediaPacket& packet);
    void readClose() override;

    // Chapters of the first source container that has any. DetectStreamRez::chapters holds the
    // same information but only on the listing path, so the mux path had no way to reach it.
    [[nodiscard]] std::vector<AVChapter> getChapters() override;
    [[nodiscard]] std::string getTitle() override;
    [[nodiscard]] std::vector<std::vector<uint8_t>> getPassThroughAttachments() override;
    // --keep-editions: a Matroska source is read as it is stored, not as its ordered edition plays it, and its
    // chapters and segment identity go to the output unchanged.
    void setKeepEditions(const bool value) { m_keepEditions = value; }
    // --playlist-clips: true when a clip of a playlist is cut to the part its play item plays (cutPlayItems)
    void setPlaylistClipsPlayed(const bool value) { m_playlistClipsPlayed = value; }
    // The output is Matroska (1) or WebM (2), known before the meta is read: a subtitle of a Matroska source is then
    // copied in its own form (MatroskaCopyStreamReader) instead of being converted.
    void setMatroskaOutput(const int kind) { m_matroskaOutput = kind; }
    [[nodiscard]] bool matroskaOutput() const { return m_matroskaOutput != 0; }
    // The output is a demux: ASS, SSA and WebVTT subtitles kept as text are written in their own form
    void setDemuxOutput(const bool demux)
    {
        m_demuxOutput = demux;
        m_containerReader.setRawSound(demux);
    }
    [[nodiscard]] bool demuxOutput() const { return m_demuxOutput; }
    // --cut-end, on the clock of the packets; 0: none
    void setCutEnd(const int64_t value) { m_cutEnd = value; }
    [[nodiscard]] int64_t cutEnd() const { return m_cutEnd; }
    // A Blu-ray disc is written: a single layer Dolby Vision track gets its second layer made (addDvLayers), with
    // the ffmpeg given for its picture, if one was
    void setDvLayerMaking(const bool on, const std::string& ffmpeg)
    {
        m_dvLayerMaking = on;
        m_dvLayerFfmpeg = ffmpeg;
    }
    // Sound a disc does not carry (audioConvert): the choice of the MUXOPT line (--convert-audio, --convert-stereo),
    // which counts for the tracks a disc does not carry when a disc is written; and the ffmpeg to ask (--ffmpeg). A
    // convert= or stereo= on a track's line counts for any output.
    void setAudioConversion(const std::string& defaultSpec, const std::string& stereoMode, const bool discOutput,
                            const std::string& ffmpeg, const bool avchd)
    {
        m_convertDefault = defaultSpec;
        m_convertStereo = stereoMode;
        m_convertDisc = discOutput;
        m_convertFfmpeg = ffmpeg;
        m_convertAvchd = avchd;
    }
    // Second layers are made in this job, and an HEVC track came in a way no layer is made for (a join, a playlist,
    // a file without a container), of which no line has said anything
    [[nodiscard]] bool dvLayerLeftUnsaid() const { return m_dvLayerMaking && m_dvLayerOtherWay && !m_dvLayerNoted; }
    // A second pass over the sources of a mux, before it (MuxerManager::findCutKeyPictures): read as the mux reads
    // them, with the other's settings, but its readers give no advice, open no file to write (save-srt) and print no
    // progress
    void setQuiet(const bool value) { m_quiet = value; }
    void takeSettingsOf(const METADemuxer& other)
    {
        m_keepEditions = other.m_keepEditions;
        m_playlistClipsPlayed = other.m_playlistClipsPlayed;
        m_matroskaOutput = other.m_matroskaOutput;
        setDemuxOutput(other.m_demuxOutput);
        m_cutEnd = other.m_cutEnd;
        // the same lines become the same streams: a made layer in the mux and none in a pass before it gave "the
        // meta file gave other tracks", and --cut-start lost the key picture before the cut
        m_dvLayerMaking = other.m_dvLayerMaking;
        m_dvLayerFfmpeg = other.m_dvLayerFfmpeg;
        m_convertDefault = other.m_convertDefault;
        m_convertStereo = other.m_convertStereo;
        m_convertDisc = other.m_convertDisc;
        m_convertFfmpeg = other.m_convertFfmpeg;
        m_convertAvchd = other.m_convertAvchd;
    }
    [[nodiscard]] SourceEditions getSourceEditions() override;
    // The Chapters element of the one Matroska file the output takes its chapters from, as it stands; empty when
    // they come from anything else: a playlist, a join, an ordered edition's timeline, another container.
    [[nodiscard]] std::vector<uint8_t> getPlainMatroskaChapters();
    [[nodiscard]] std::vector<std::vector<uint8_t>> getGlobalTags() override;
    // The tags each source had about one of its tracks, by the stream index of that track here
    [[nodiscard]] std::map<int, std::vector<SourceTrackTag>> getTrackTagsByStream();
    // The BlockAdditions of the source tracks that carry them, by stream index (see AbstractDemuxer)
    [[nodiscard]] std::map<int, std::pair<uint64_t, std::vector<std::vector<uint8_t>>>> getBlockAdditionInfoByStream();
    bool takeBlockAdditions(int streamIndex, int64_t pts, std::vector<uint8_t>& out) override;
    // How long the sources say they run, without reading them: a playlist by its play items, a container by the
    // length it states. An elementary stream states nothing, so this can be 0. Without sumJoins a join of files counts
    // its first file only and can fall short: so the parts of a --split-duration are reckoned, and the check of the
    // clock's range where nothing moves the times up. With sumJoins it counts as the sum of the lengths of its files,
    // each file opened again for it: for the sizes of a constant bitrate disc and of a cut, which may not fall short
    // for a join, for the chapter count, and for the checks of the clock's range where a negative timeshift raises the
    // start, or a timeshift or --start-time moves the times up.
    [[nodiscard]] int64_t statedDurationNano(bool sumJoins = false);
    int64_t getDemuxedSize() override;
    int addStream(const std::string& codec, const std::string& codecStreamName,
                  const std::map<std::string, std::string>& addParams);
    void openFile(const std::string& streamName) override;
    void settleRates();
    [[nodiscard]] const std::vector<StreamInfo>& getStreamInfo() const { return m_codecInfo; }
    // 3d-plane= of a subtitle line, checked (see the definition)
    static uint8_t parse3dPlane(const std::string& text);
    // A mux job is being made: the files looked at are looked at for it
    [[nodiscard]] static bool jobOpen();
    // laterFiles: the clips that follow fileName in a playlist, read for a frame rate when fileName is too short
    static DetectStreamRez DetectStreamReader(const BufferedReaderManager& readManager, const std::string& fileName,
                                              bool calcDuration, const std::vector<std::string>& laterFiles = {});
    std::vector<StreamInfo>& getCodecInfo() { return m_codecInfo; }
    // For the stream with that index, when it is a second layer that is made for a single layer Dolby Vision track
    // (a stream of key pictures, one for each picture of the track; SubTrackFilter::makesLayer): the stream index
    // of that track. -1 for any other stream.
    [[nodiscard]] int trackOfMadeLayer(int streamIndex) const;
    // The other way round: for the stream of a track, the stream index of the layer that is made for it, or -1
    [[nodiscard]] int madeLayerOfTrack(int streamIndex) const;

    /// Run a self-contained discovery pass: for every track in m_codecInfo,
    /// open a temporary demuxer, probe the first few frames, and return a
    /// vector of StreamDiscoveryData (indexed the same as m_codecInfo).
    /// All temporary I/O is closed before the function returns.
    std::vector<StreamDiscoveryData> discoverStreams() const;

    int getLastReadRez() override { return m_lastReadRez; }
    [[nodiscard]] int64_t totalSize() const { return m_totalSize; }
    // ** A FILE READ TWICE IS ONE FILE. ** A text track taken as text and drawn has its file read once more, under a
    // second name, and the size of the file was counted once for each: the room an output is given, and what a drive
    // was asked to have free, came out a whole file too large. totalSize is what is READ, which the progress and the
    // check that all was read are counted against; this is the size of the sources, each file once.
    [[nodiscard]] int64_t sourceSize() const { return m_totalSize - m_secondReadSize; }
    // The size of the sources the tracks taken are read from, less what the tracks left out take of a transport
    // stream file of its own (measured on a sample of the file): the size the image is estimated from
    [[nodiscard]] int64_t selectedSourceSize();
    // The STREAM folder of the disc a playlist belongs to, with a separator at its end; empty when there is none.
    static std::string playlistStreamDir(const std::string& mplsFileName);
    static std::string mplsTrackToFullName(const std::string& mplsFileName, const std::string& mplsNum);
    static std::string mplsTrackToSSIFName(const std::string& mplsFileName, const std::string& mplsNum);
    // stem + lowerExt, or stem + the extension in capitals when only that file exists (a camera card)
    static std::string clipNameAsOnDisc(const std::string& stem, const std::string& lowerExt);
    // --playlist-clips=played (played true): the play items of a playlist that plays only parts of its clips are cut
    // to those parts; the listing does it as the mux does by default, so that the lengths and marks it gives are the
    // ones of the output
    static void cutPlayItems(MPLSParser& mpls, const std::string& mplsFileName, bool played);
    bool m_HevcFound;
    bool m_MvcFound;  // a 3D (MVC) track is in the mux
    // The source of the first MVC track (see checkSubtitlePlanes)
    std::string m_mvcSource;
    void checkSubtitlePlanes() const;

   private:
    std::vector<FileListIterator*> m_iterators;
    int m_lastReadRez;
    ContainerToReaderWrapper m_containerReader;
    // Subtitle tracks with a negative timeshift, read by a demuxer of their own (see addStream)
    ContainerToReaderWrapper m_shiftedSubReader;
    int m_lastProgressY;
    std::chrono::steady_clock::time_point m_lastReportTime;
    std::set<std::string> m_timelinesReported;  // the Matroska files whose play timeline was said in the log
    bool m_keepEditions = false;                // --keep-editions (setKeepEditions)
    bool m_playlistClipsPlayed = PLAYLIST_CLIPS_PLAYED_BY_DEFAULT;  // --playlist-clips (setPlaylistClipsPlayed)
    int m_matroskaOutput = 0;                                       // setMatroskaOutput: 0 other, 1 Matroska, 2 WebM
    bool m_demuxOutput = false;                                     // setDemuxOutput
    int64_t m_cutEnd = 0;
    bool m_dvLayerNoted = false;                                    // addDvLayers said why it made no layer
    bool m_dvLayerOtherWay =
        false;                     // addDvLayers met an HEVC track of a join, a playlist or a file without a container
    bool m_dvLayerMaking = false;  // setDvLayerMaking
    // each file of a join probed once a job for the codec of its tracks (addStream), by file name
    std::map<std::string, DetectStreamRez> m_joinProbes;
    std::string m_dvLayerFfmpeg;
    bool addDvLayers(const std::string& codec, const std::string& lineStreamName,
                     const std::map<std::string, std::string>& addParams);
    std::string m_convertDefault;  // setAudioConversion
    std::string m_convertStereo;
    bool m_convertDisc = false;
    std::string m_convertFfmpeg;
    bool m_convertAvchd = false;
    // A sound track with convert= or stereo=, or one the MUXOPT line's choice converts: the converted file (and the
    // stereo one) is added in its place. False where the line is not converted and is added as it is.
    bool convertLine(const std::string& codec, const std::string& lineStreamName,
                     const std::map<std::string, std::string>& addParams);
    bool m_quiet = false;                        // setQuiet
    std::set<std::string> m_pipPlacingReported;  // the playlists whose own placing of a picture-in-picture was said
    double m_lastProgress = 0.0;                 // the last value printed
    int64_t m_totalSize;
    bool m_flushDataMode;
    int64_t m_muxPos = 0;  // the time of the packet given out last, for setReadAhead
    const BufferedReaderManager& m_readManager;
    std::string m_streamName;
    std::vector<StreamInfo> m_codecInfo;

    // MPLSPlayItemsMap m_mplsPlayItemsMap;
    // MPLSPlayItemsMap m_mplsStreamMap;
    MPLSCache m_mplsStreamMap;
    std::map<std::string, int> m_playlistAngle;  // the angle each playlist of m_mplsStreamMap is read in
    std::map<std::string, int> m_dvdTitleAngle;  // the angle each DVD title named on a line is read in
    std::vector<AVChapter> m_dvdChapters;        // the chapters of the DVD title a line names with title=
    std::set<std::string> m_processedTracks;
    std::set<std::string> m_processedLines;  // the files and track of every line read, to tell a repeated line
    // The text subtitle tracks muxed so far, by file and track: whether the line kept them as text (keep-text) or has
    // them drawn. A second line that asks for the other of the two reads the file a second time (addStream).
    std::map<std::string, bool> m_textTrackKept;
    // the second names such lines read their files under: the same files as another source of the mux, so they are
    // not asked where "the first source" gives something (the title, the chapters, the editions)
    std::set<std::string> m_secondReads;
    int64_t m_secondReadSize = 0;  // of m_totalSize, the bytes of the files read a second time

    friend class ContainerToReaderWrapper;

    void placeJoinedSubtitles();
    // How long an elementary video stream lasts as its reader times it, in ns; -1 where it cannot be read
    static int64_t esVideoLengthNs(const std::string& codec, const std::map<std::string, std::string>& addParams,
                                   const std::string& fileName);

    // quiet suppresses advice meant for the user. discoverStreams builds a reader purely to look
    // at a file and throws it away, so anything said there is said a second time by the real pass.
    static AbstractStreamReader* createCodec(const std::string& codecName,
                                             const std::map<std::string, std::string>& addParams,
                                             const std::string& codecStreamName, bool quiet = false);
    inline void updateReport(bool checkTime);
    void lineBack();
    // wholeTrack: the data is all the track holds (the probe read the file to its end)
    // Whether the container file declares its track pid as AV1 (TrackInfo::m_av1Declared)
    [[nodiscard]] bool containerDeclaresAv1(const std::string& fileName, int pid) const;
    static CheckStreamRez detectTrackReader(uint8_t* tmpBuffer, int len,
                                            AbstractStreamReader::ContainerType containerType, int containerDataType,
                                            int containerStreamIndex, DeclaredKind declared = DeclaredKind::None,
                                            bool wholeTrack = false);
    // angle: the angle= of the line (from 1); every line of a playlist takes it in one angle (m_playlistAngle)
    std::vector<MPLSParser> getMplsInfo(const std::string& mplsFileName, int angle = 1);

   public:
    static int textStClipShift(const std::string& clip);
    static std::string findBluRayFile(const std::string& streamDir, const std::string& requestDir,
                                      const std::string& requestFile);
    // A playlist read as a source says its 3D base view is the right eye, or a Matroska source's 3D track does
    // (StereoMode 14, srcrighteye)
    [[nodiscard]] bool mplsBaseViewRight() const
    {
        for (const auto& [name, parser] : m_mplsStreamMap)
            if (parser.mvc_base_view_r)
                return true;
        for (const auto& si : m_codecInfo)
            if (const auto it = si.m_addParams.find("srcrighteye"); it != si.m_addParams.end() && it->second == "1")
                return true;
        return false;
    }

   private:
    int addPGSubStream(const std::string& codec, const std::string& _codecStreamName,
                       const std::map<std::string, std::string>& addParams, const MPLSStreamInfo* subStream);
    static void addTrack(std::vector<CheckStreamRez>& rez, CheckStreamRez trackRez);
};

#endif
