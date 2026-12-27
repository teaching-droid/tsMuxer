// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef TS_DEMUXER_H
#define TS_DEMUXER_H

#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "aac.h"
#include "abstractDemuxer.h"
#include "bufferedReader.h"
#include "bufferedReaderManager.h"
#include "ioContextDemuxer.h"
#include "latm.h"
#include "pesPacket.h"
#include "pictureHoles.h"
#include "pictureLine.h"
#include "soundFrames.h"
#include "trueHdParts.h"
#include "tsPacket.h"

// typedef StreamReaderMap std::map<int, AbstractStreamReader*>;
class DvbSubDecoder;

class SPSUnit;

class Vc1SequenceHeader;

class TSDemuxer final : public AbstractDemuxer
{
   public:
    TSDemuxer(const BufferedReaderManager& readManager, const char* streamName);
    ~TSDemuxer() override;
    void openFile(const std::string& streamName) override;
    void readClose() override;
    int64_t getDemuxedSize() override;
    int simpleDemuxBlock(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize) override;
    void getTrackList(std::map<int32_t, TrackInfo>& trackList) override;
    int getLastReadRez() override { return m_lastReadRez; }
    // The demuxer of a mux (not of a listing or a probe) says at the end of the file what of its tracks was damaged
    void setReportDamage() { m_reportDamage = true; }
    [[nodiscard]] bool isTextStPid(int pid) const;
    [[nodiscard]] bool isAribPid(int pid) const;
    void setRawTextSt(const int pid) { m_rawTextSt.insert(pid); }
    void setTextStShift(const int pid, const int64_t ticks) { m_textSt[pid].shift = ticks; }
    // The dialog style segment of a text subtitle track, as far as the file has been read; empty when there is none
    [[nodiscard]] std::vector<uint8_t> textStStyle(int pid) const;
    void setFileIterator(FileNameIterator* itr) override;
    [[nodiscard]] bool isPidFilterSupported() const override { return true; }
    int64_t getTrackDelay(const int32_t pid) override
    {
        // The delay of a stream is measured from the FIRST timestamp seen for it, not its smallest one. Of the sound
        // it is measured against the picture the video reader shows first, as the mux applies it (getTrackStart):
        // the readers of H.264, MPEG-2 and VC-1 show first the pictures that follow the first coded picture of an open
        // GOP at the start and are shown before it, so that is the smallest PTS of the video. Against the first coded
        // picture, as it was, the sound of such a cut came that much early, 40 ms for H.264 behind one B picture. A
        // video stream is measured against the first video PES, as before, so the video itself has no delay.
        const auto stream = m_pmt.pidList.find(pid);
        int64_t clockTicks = 0;
        if (m_firstVideoPTS != -1 && stream != m_pmt.pidList.end() && !isVideoPID(stream->second.m_streamType) &&
            getTrackStart(pid, m_videoTimedFromFirstPes.count(programVideoPid(pid)) != 0, clockTicks))
            return llround(static_cast<double>(clockTicks) / 90.0);  // convert to ms
        if (m_firstPtsTime.find(pid) != m_firstPtsTime.end())
        {
            const int64_t video = videoReference(pid, true);
            if (video == -1)
            {
                // no video read: against the earliest sound of the track's program, as the mux puts it
                // (getTrackStartInFile)
                if (!getTrackStartInFile(pid, clockTicks))
                    return 0;
                return llround(static_cast<double>(clockTicks) / 90.0);
            }
            clockTicks = m_firstPtsTime[pid] + startFix(pid) - video;
            return llround(static_cast<double>(clockTicks) / 90.0);  // convert to ms
        }

        return 0;
    }
    // The video is timed from its first PES (getTrackStart): an HEVC stream that begins with a random access picture,
    // whose leading pictures the reader times before it, as a decoder leaves them out; by video track, as each program
    // of a multiplex is timed from its own video
    void setVideoTimedFromFirstPes(const int videoPid) { m_videoTimedFromFirstPes.insert(videoPid); }
    // Where a stream starts against the video, in 90 kHz ticks, for the mux (METADemuxer::addStream): its first PTS
    // less the smallest PTS of the video read so far, or with fromFirstPes the PTS of the first video PES, across a
    // wrap of the 33 bit clock. False while no PES of the stream or of the video has been read.
    [[nodiscard]] bool getTrackStart(int32_t pid, bool fromFirstPes, int64_t& ticks) const;
    // Of a file without video read: where a stream starts against the earliest sound track of its program
    // (fileStartReference), in 90 kHz ticks across a wrap of the clock, as the listing gives it (getTrackDelay) and
    // the mux applies it (tsTrackStart). False while no PES of the stream has been read.
    // farOff: set where the start lies more than 10 s before that of its program, or an hour or more after it, and is
    // taken as 0
    [[nodiscard]] bool getTrackStartInFile(int32_t pid, int64_t& ticks, bool* farOff = nullptr) const;
    [[nodiscard]] static bool isSoundTrack(const PMTStreamInfo& info);
    // A probe that reads the first block of a subtitle track (keep-textst): its packets never wait for the video
    void setNoSubtitleWait() { m_noSubtitleWait = true; }
    // The look a mux job takes at a file before the mux (METADemuxer::DetectStreamReader): the pauses of its sound
    // are said by the mux, for the tracks it takes
    void setQuietPauses() { m_quietPauses = true; }
    // Only the reader the mux reads takes a second look at the sound after a gap in the picture (soundAhead); the
    // readers that list or probe a file before the mux take none, so a look that fails is said once, by the mux.
    void allowSecondLook() { m_secondLook = true; }
    // That reference: the earliest first PTS (run-corrected, m_firstPtsTime) of the sound tracks of the track's own
    // program, and of the track itself, across a wrap; the tracks of each program of a multiplex keep their own clock.
    // -1 where the track has no PES yet.
    [[nodiscard]] int64_t fileStartReference(int32_t pid) const;
    // The program map lists a video stream
    [[nodiscard]] bool hasVideoStream() const;
    // The video PES read, of all video streams and files, and the stream of the first one (-1: none yet)
    [[nodiscard]] int64_t videoPesRead() const { return m_videoPesRead; }
    // The time (90 kHz) the start of the track is measured against (getTrackStart): the first picture of its
    // program that the mux keeps; -1 where it is not known
    [[nodiscard]] int64_t trackReference(const int32_t pid, const bool fromFirstPes) const
    {
        return videoReference(pid, fromFirstPes);
    }
    // For a probe of a join whose first file has the sound but no picture (METADemuxer, tsSoundBeforePicture): the
    // first time of a track, as getTrackStart takes it, and the time of its last PES read, on the 33 bit clock; false
    // while no PES of the track has been read. The last time is noted only after setNoteLastPts.
    void setNoteLastPts() { m_noteLastPts = true; }
    [[nodiscard]] bool trackTimes(int32_t pid, int64_t& first, int64_t& last) const;
    // The span of the times of the PES read, from the lowest to the highest: what a join lays a file without video by
    // before its next file (m_prevFileLen)
    [[nodiscard]] int64_t pesSpan() const { return m_firstPTS == -1 || m_lastPTS == -1 ? 0 : m_lastPTS - m_firstPTS; }
    [[nodiscard]] int firstVideoPid() const { return m_firstVideoPid; }
    // The video PES read of the program of the track (of the file for a track of no program or of a program the map
    // gives no video), and the video track of that program: the first video of the file where it is of that program,
    // else the first one of its own read (-1: none yet)
    [[nodiscard]] int64_t programVideoPesRead(int32_t pid) const;
    [[nodiscard]] int programVideoPid(int32_t pid) const;
    // ** WHY A TRACK OR A FILE GIVES NOTHING TO READ. ** A listing said "Can't detect stream type" for a track whose
    // every packet is scrambled (the recording of an encrypted channel) and for a track the program map names but the
    // file does not carry, and said nothing at all for a TS without a PAT: the reader did not count what it saw.
    // The packets with payload of a track in the listing's read without the error indicator, how many of them are
    // marked scrambled, and how many more the receiver marks as damaged; false where no packet of the track was read
    [[nodiscard]] bool packetsRead(int pid, int64_t& packets, int64_t& scrambled, int64_t& damaged) const;
    // After getTrackList: the program table the scan found none of ("PAT", or "PMT" where a PAT names maps that never
    // came), or nullptr where the maps were found or the file held no TS packet at all; and whether the scan read the
    // whole file
    [[nodiscard]] const char* missingProgramTable() const { return m_missingTable; }
    [[nodiscard]] bool tableScanWholeFile() const { return m_tableScanWhole; }
    // Whether the file has no PAT and its tracks were found by the PES headers of their packets (getTrackList)
    [[nodiscard]] bool tracksFromPesHeaders() const { return m_tracksFromPes; }
    // Where a stream starts on the timeline of a join, in 90 kHz: the start of the clip in which its first PES was
    // seen, so 0 for every stream of the first clip. An audio or video reader counts its own time from its first
    // frame and needs this added; PGS times already carry it in their PES headers.
    // ** SO DO THE DVB SUBTITLES. ** They are made into PGS here, timed on the timeline of the join: a track whose
    // first PES lay in a later file was moved by the start of that file once more, and came late by it (a recording
    // split into files whose first file has no subtitle: by the length of that file).
    int64_t getTrackClipStart(const int32_t pid) override
    {
        const auto info = m_pmt.pidList.find(pid);
        const auto start = m_clipStartOfPid.find(pid);
        if (info == m_pmt.pidList.end() || info->second.m_streamType == StreamType::SUB_PGS || isDvbSubtitlePid(pid) ||
            start == m_clipStartOfPid.end())
            return 0;
        return start->second;
    }
    double getTrackPacketFps(uint32_t trackId, bool fieldCoded) override;
    bool isPartStartPicture(const int32_t pid, const int64_t picture) override
    {
        const auto starts = m_partStartPictures.find(pid);
        return starts != m_partStartPictures.end() && starts->second.count(picture) != 0;
    }
    // The clips that follow the one opened, when a playlist is listed: read by getTrackPacketFps when the first clip
    // holds too few pictures. A join or a playlist that is muxed gives them through setFileIterator.
    void setLaterFiles(const std::vector<std::string>& files) { m_laterFiles = files; }
    void setMPLSInfo(const std::vector<MPLSPlayItem>& mplsInfo) { m_mplsInfo = mplsInfo; }
    std::vector<std::pair<int64_t, int64_t>> takeTimeGaps(int pid) override;
    std::vector<FramePlace> takeFramePlaces(int pid) override;
    int64_t takeDamagedBytes(int pid) override;
    [[nodiscard]] bool placesTrueHd() const override { return isJoinOfFiles() || !m_clipParts.empty(); }
    void setRawSound() override { m_rawSound = true; }
    void setLongestStep(const int64_t ticks) override { m_longestStep = ticks; }
    void setTrueHdKept(const int pid, const bool core, const bool units) override { m_trueHdKept[pid] = {core, units}; }
    [[nodiscard]] int64_t getFileDurationNano() const override;
    // The latest PES time read, on the PGS timeline the PES headers are rewritten to (see AbstractDemuxer)
    // How long the first video stream of a file lasts on the timeline of a join, in ns; -1 where it is not found
    // firstFile: the first file of the join, whose pictures before its first parameter sets are left out
    // videoPid: the video track of the job; where the file has video of more than one program, that track is
    // measured, as the join lays such files (joinVideoPid)
    static int64_t fileVideoLengthNs(const BufferedReaderManager& readManager, const std::string& fileName,
                                     bool firstFile, int videoPid = -1);
    // How much later the first picture of the video of the job's program is, where the file is read alone (its
    // pictures before its first parameter sets left out), than the first decoding time of that video as a join reads
    // it; in ns, -1 where it is not found or is more than 10 s. firstFile: the first file of the join, whose pictures
    // before its first parameter sets are left out in the join too
    static int64_t fileFirstPictureLeadNs(const BufferedReaderManager& readManager, const std::string& fileName,
                                          bool firstFile, int videoPid = -1);
    [[nodiscard]] SoundTimes::Answer soundAround(const HoleAsked& hole, const PIDSet& taken,
                                                 bool noMore) const override;
    [[nodiscard]] int64_t soundLeadNs(int pid) const override;
    [[nodiscard]] bool tellsSound() const override { return true; }
    [[nodiscard]] int64_t getDemuxedTime() const override
    {
        if (m_lastPTS == -1)
            return -1;
        const int64_t ptsBase = m_firstVideoPTS != -1 ? m_firstVideoPTS : m_firstPTS;
        return (m_lastPTS - ptsBase + m_prevFileLen) * INT_FREQ_TO_TS_FREQ;
    }

   private:
    [[nodiscard]] bool mvcContinueExpected() const;

    // DVB subtitles (stream type 0x06 with a subtitling descriptor), which tsMuxeR writes as PGS: each PES is gathered,
    // and when the next one begins, its pictures are drawn as PGS display sets, handed on as the PID's data.
    struct DvbSubtitlePes
    {
        std::vector<uint8_t> pes;                   // the payload of the PES being gathered
        std::vector<std::vector<uint8_t>> samePts;  // the PES before it with its time: one display set with it
        int64_t pts = -1;                           // its time, internal clock, on the timeline the PGS of a TS is on
        std::shared_ptr<ParsedTrackPrivData> converter;
        DvbSubDecoder* decoder = nullptr;  // the converter's
        // where in pes, and in each of samePts, packets of the PID went missing by its continuity counter
        std::vector<int> losses;
        std::vector<std::vector<int>> samePtsLosses;
        bool lossPending = false;  // the counter skipped before the packet whose payload comes next
        int64_t counterFile = -1;  // the file of the join its counter was last seen in
        int lastCounter = -1;
        bool waited = false;      // the PES being gathered waited for the first picture of its program
        int64_t leftOutPts = -1;  // the time of the last set counted as left out before that picture
    };
    std::map<int, DvbSubtitlePes> m_dvbSubtitles;
    bool m_dvbSubtitlesFinished = false;
    [[nodiscard]] bool isDvbSubtitlePid(int pid) const;
    // A text subtitle track (textstParser.h): each PES holds one segment. They go on as SRT records for the SRT reader,
    // or as copied blocks for a Matroska output (setRawTextSt).
    struct TextStPes
    {
        std::vector<uint8_t> pes;  // the PES being gathered, its header included
        std::vector<uint8_t> style;
        std::set<int> topStyles;
        int64_t shift = 0;  // 90 kHz, added to every time
        int subtitles = 0;
        int unread = 0;
    };
    std::map<int, TextStPes> m_textSt;
    std::set<int> m_rawTextSt;
    void finishTextStPes(int pid, TextStPes& sub, DemuxedData& demuxedData, int64_t& discardSize);
    // ISDB captions: each PES goes on as a copied block for a Matroska output (S_ARIBSUB)
    struct AribPes
    {
        std::vector<uint8_t> pes;  // the PES being gathered, its header included
        int64_t pts = -1;          // its time, 90 kHz, unwrapped
        bool waited = false;       // it waited for the first picture of its program
    };
    std::map<int, AribPes> m_arib;
    void finishAribPes(int pid, AribPes& sub, DemuxedData& demuxedData, int64_t& discardSize);
    // The PGS handed on is read by the PGS reader and counted as read there; the DVB bytes it came from count as
    // discarded, less what was handed on, so that the two add up to the file.
    void convertDvbSubtitlePes(int pid, DvbSubtitlePes& sub, DemuxedData& demuxedData, bool last, int64_t& discardSize);
    void readProgramTables(uint8_t* data, const uint8_t* lastFrameAddr, bool laterClip, bool firstBlock);

    // A playlist of which only the part each play item plays is muxed: one ClipPart for each clip file, and what is
    // kept of each stream in the part being read (see keptInPart)
    struct PartCut
    {
        bool keep = false;         // the PES being read is kept, and the packets that carry the rest of it
        bool ended = false;        // video: the key picture the part ends at has been reached
        bool keptAny = false;      // something of the stream is kept in this part
        int64_t lastSeenPts = -1;  // sound: the time of the PES before, kept or not
        int64_t step = 0;          // sound: the time from one PES to the next
        int64_t firstKeptPts = -1;
        int64_t lastKeptPts = -1;
        int64_t outPos = -1;       // sound: where the last PES kept is in the output, on the timeline of the join
        int64_t outEnd = -1;       // sound: where the sound of the part before ends in the output; -1: not known
        int64_t placedOff = 0;     // sound: where its first PES kept is placed in the output, less where it belongs
        bool pgsShowing = false;   // a subtitle is on the screen
        bool pgsClearing = false;  // the display set that takes it off at the end of the part is being kept
        bool pgsCleared = false;
        bool pgsInSet = false;           // the segments after a composition, up to the end of its display set
        bool pgsSetKept = false;         // that display set is kept
        bool pgsClearingStart = false;   // the segment read was the composition of the clearing set
        int64_t pgsClearingPts = -1;     // the time of that composition, as it came
        uint8_t pgsVideo[7]{};           // size, rate and composition number of the last composition kept
        std::vector<uint8_t> pgsWindow;  // the last window definition segment kept
    };
    std::vector<ClipPart> m_clipParts;
    std::map<int, PartCut> m_partCut;
    // ** A SOUND PES LEFT OUT AT THE START IS NOT THE FIRST KEPT. ** The state of a sound PID's part from before its
    // first PES held back at the start (skipsLeadingPes): where those PES are left out, it is put back, and the PES
    // that begins with a frame is the first one kept. They counted as kept, and the end of the part's sound handed to
    // the next part came late by them, up to 4 PES.
    std::map<int, PartCut> m_partCutBeforeHold;
    uint8_t m_partKeep[8192]{};
    int64_t m_partVideoStep = -1;                          // the smallest step of the decoding times of the video kept
    int64_t m_partLastVideoDts = -1;                       // the decoding time of the last picture kept
    std::map<int, int64_t> m_keptPictures;                 // the pictures of each video track kept so far
    std::map<int, std::set<int64_t>> m_partStartPictures;  // their numbers where a part begins (isPartStartPicture)
    void startPart();
    // The long steps of the times of a sound track in the file being read
    struct SoundPauses
    {
        void note(int64_t pts);
        void clear();
        // How much of the sound is missing in a hole of the picture: 0 where it does not pause for at least half of it
        [[nodiscard]] int64_t missingIn(int64_t from, int64_t to) const;

        std::vector<std::pair<int64_t, int64_t>> list;  // from and to
        int64_t last = -1;                              // the time before; -1: none in the file
        int64_t step = 0;                               // the shortest
    };
    // The TrueHD tracks of a join or a playlist: their core frames and units are placed and handed on by TrueHdParts
    struct TrueHdTrack
    {
        TrueHdParts parts;
        int64_t file = -1;  // the file begun last
        // where the track starts on the timeline of a playlist that is cut (it can be any value)
        int64_t start = TrueHdParts::NO_TIME;
        int64_t clock = -1;                     // a time of the file being read,
        int64_t offset = -1;                    // and where it is from the start of the track
        bool begins = false;                    // it begins in the file being read, whose picture is not known yet
        int64_t origin = TrueHdParts::NO_TIME;  // where its reader starts on the line of the pictures of a join
        int64_t firstRead = 0;                  // how many pictures were taken before it began in the file being read
        SoundPauses pauses;
    };
    std::map<int, TrueHdTrack> m_trueHd;
    bool m_rawSound = false;
    std::map<int, std::pair<bool, bool>> m_trueHdKept;  // setTrueHdKept
    TrueHdTrack& trueHdTrack(int pid);
    void placeTrueHdInJoin(int pid, int64_t pts);
    bool placeTrueHdInPart(int pid, const ClipPart* part, int64_t pts);
    int64_t handOnTrueHd(int pid, TrueHdTrack& track, bool all, MemoryBlock& out);
    static void setOffset(TrueHdTrack& track, int64_t offset);
    [[nodiscard]] int64_t firstPictureOfClip() const;
    void endTrueHdClip();
    PictureLine m_pictureLine;  // of the clip of a playlist being read, where the playlist is cut
    // The next picture of a video track on such a line: its decoding time there
    int64_t takePicture(PictureLine& line, int pid, int64_t dts, int64_t pts, bool hasDts);
    [[nodiscard]] int64_t clockStarts(int pid) const;
    std::map<int, int64_t> m_clockStartsSeen;  // by PID: clockStarts at the picture before
    int64_t m_linePictures = 0;                // the pictures taken so far (takePicture): how much of a file was read
    int64_t m_longestStep = 90000 * 7 / 10;    // setLongestStep
    PictureLine* lineOf(int pid);
    // A hole the picture closes though its times keep it (handOnHoles): from, to and how much, by the PID of the video;
    // clean: the times around it step evenly
    void closeHole(int pid, int64_t from, int64_t to, int64_t length, bool clean);
    void closeHolesBySound(int pid, PictureLine& line) const;
    void startTrueHdTracks(int64_t fileFirst);
    [[nodiscard]] int64_t trueHdClipLength(int64_t length) const;
    int64_t m_trueHdLen = 0;  // where the file being read begins for TrueHD, as m_prevFileLen
    // the first and the last time of TrueHD in a part cut at its start
    std::pair<int64_t, int64_t> m_trueHdSpan{-1, -1};
    int64_t clearSubtitlesAtPartEnd(DemuxedData& demuxedData);
    bool keptInPart(const ClipPart& part, int pid, StreamType type, PESPacket* pes, int64_t payloadLen);

    // A join of whole files ("+"), not a playlist: the sound of each later file starts against its own first picture
    // (see keepJoinSound). Times in 90 kHz ticks, on the timeline of the join (see endJoinFile).
    struct JoinSound
    {
        int64_t origin = -1;    // where the first frame of the track is, the start of its reader's own clock
        int64_t lastPes = -1;   // where the last PES of the file before is; -1: not known
        int64_t end = -1;       // where the sound handed on so far ends
        int64_t shift = 0;      // how much later than its own times the sound of the file being read is muxed
        int64_t firstPts = -1;  // the first PES kept in the file being read, and the last one, on its own clock
        int64_t lastPts = -1;
        SoundPauses pauses;
        int64_t prevPts = -1;      // the PES before, for the step
        int64_t step = 0;          // the shortest time from one PES to the next: a frame, or a PES of frames
        int64_t longestStep = 0;   // the longest, of PES that follow on (under a second): the most a PES holds
        int64_t stepBytes = 0;     // the bytes of the sound of the PES (of one time) that gave the step
        int64_t pesBytes = 0;      // the bytes of the sound of the PES (of one time) being read
        bool sizedFrames = false;  // a constant bit rate: the size of a PES tells its length
        int frameBytes = 0;        // the size of the frame the PES being read begins with, where it can be told
        int64_t frameTicks = 0;    // and its length, for AC-3 and E-AC-3
        bool pesWhole = false;     // the PES before was read at the length it declares
        bool pesShort = false;     // it was read short of it
        bool offFrame = false;     // MPEG audio: the PES being read does not begin with a frame
        bool cutCounted = false;   // the part of the frame the end of the file before cut off was counted as its sound
        bool dtsCore = false;      // a PES began with a DTS core frame
        // where the sound of the file being read is on the timeline of the join, less its own times; INT64_MIN: not
        // known
        int64_t onTimeline = INT64_MIN;
        // the payload the PES being read declares (-1: none told) and how much of it was read, the continuity
        // counter of the last packet of the track and the file it was read in (checkPesRest)
        int64_t pesDeclared = -1;
        int64_t pesRead = 0;
        int lastCounter = -1;
        int64_t counterFile = -1;
        // what the last PES of the file before held of its own, where the next file goes on inside a PES (-1: not so)
        int64_t ownBytes = -1;
        int64_t otherBytes = 0;        // those the next file began with, where they are the end of another PES
        bool fillsUp = false;          // MPEG audio, AAC: the reader fills a cut frame up with the bytes after it
        bool adts = false;             // AAC in ADTS, whose PES are kept (adtsPes) to count their frames
        std::vector<uint8_t> adtsPes;  // the bytes of the sound of the PES (of one time) being read
    };
    std::map<int, JoinSound> m_joinSound;
    uint8_t m_joinSoundPid[8192]{};  // the PID has a JoinSound
    uint8_t m_joinDrop[8192]{};  // the PES being read of the PID is left out, and the packets that carry the rest of it
    // the time of the frames of sound left out at the start of the PES being read (m_joinSkip), in 90 kHz ticks: the
    // PES mark of that PES is the time of the first frame handed on (noteSoundGap)
    std::map<int, int64_t> m_joinSkipTime;
    std::map<int, int64_t> m_joinSkip;  // bytes of sound left out at the start of the PES being read (keepJoinSound)
    int64_t m_joinVideoStart = -1;      // the first decoding time of the video of the file being read (fileVideoStart)
    int64_t m_joinBase = 0;             // where the first decoding time of the video of the file being read is
    int64_t m_trueHdLess = 0;           // how much earlier the file being read is laid for TrueHD (endJoinFile),
    int64_t m_trueHdStep = 0;           // the step of the pictures taken for it (0: the one of the join),
    bool m_trueHdRunsOn = false;        // and whether it goes on from the clock of the file before
    [[nodiscard]] const PictureLine* joinLine() const;
    [[nodiscard]] int64_t onJoinLine(int64_t pts, int64_t read) const;
    bool m_joinBaseKnown = true;
    bool m_joinOneClock = false;  // the file being read goes on from the clock of the file before (endJoinFile)
    // the times shown of the last PES of each video track, of the files read on one clock so far (shownRunsOn);
    // dropped: older ones were let go
    struct ShownTail
    {
        std::vector<int64_t> times;
        bool dropped = false;
        bool lastDts = false;  // the last PES carried a decoding time (shownHole)
        static constexpr size_t SIZE = 64;
    };
    std::map<int, ShownTail> m_joinShownTail;
    static void noteShown(ShownTail& tail, int64_t pts, bool hasDts);
    // the times shown of the files whose place on the timeline of the join is known (laid by the sound, on one clock,
    // or the first file), on that timeline (endJoinFile); m_joinTimelineTrusted: the file being read is one of them
    std::vector<int64_t> m_joinTimeline;
    bool m_joinTimelineTrusted = true;
    bool m_playlist = false;  // the files are the clips of a playlist (keepJoinSound, endJoinFile)
    std::vector<std::pair<int64_t, int64_t>> m_clipTimes;  // where they begin and end (FileListIterator)
    bool m_joinSoundDenied = false;  // at the last joint, the pictures refused the base of the sound
    [[nodiscard]] bool shownRunsOn(int pid, int64_t nextShown, int64_t step) const;
    [[nodiscard]] int64_t shownHole(const ShownTail* tail, int64_t end, int count, bool byDts, int64_t step,
                                    int64_t* latest = nullptr, bool held = false) const;
    std::pair<int64_t, int64_t> m_joinFileDts{-1, -1};  // the first and the last decoding time of the video in the file
    // ** A JOIN OF A MULTIPLEX BY THE VIDEO OF ITS OWN PROGRAM. ** The files of a join were laid by the first video of
    // the file and by the span of the pictures of every program. In a multiplex whose programs run on clocks hours
    // apart, that span was hours long, and the step between two pictures could be taken between pictures of two
    // programs: the sound of the next file came hours after its picture, and its subtitles hours after the film.
    // Where the first file has video of more than one program, the files are laid by the video of the program of the
    // tracks muxed (joinVideoPid): the same times as above, of that video track. A file without that track is laid
    // by the first video of the file, as before.
    // ** THE STEP OF A VIDEO WHOSE PES CARRY NO DECODING TIME. ** A video track whose PES carry presentation times
    // only has them in decode order, out of order where pictures are reordered: the step after its first time was
    // taken from the first time after it that is later, up to 4 pictures on (160 ms of a 25 fps stream), and the next
    // file of a join was laid that much late, its sound with it, later with each file. Where no PES of the track in a
    // file carries a decoding time, the step of that file is the shortest one between the times of its first 64 PES
    // (noteTime), learnt anew in each file of a join. A track that carries a decoding time in the file keeps the step
    // taken as before (stepOr). Its times, taken for decoding times, stand later than those by how long its first
    // picture is decoded before it is shown: the next file of a join that carries decoding times was laid that much
    // early against it, and the sound of the file after a file without them late (113 ms). The times of such a file are
    // set back by that (lead): its first decoding time is the lowest of its times less its count of steps before it.
    // A file whose first PES carry no decoding time and later ones do stood as late by its first time: its first
    // decoding time is that of its first PES that carries one less the steps of the PES before it, and its step is
    // that of the decoding times (decodeStep). Set back where a file without decoding times came before it, it was
    // laid that much late against it, and its sound was cut by 5 frames at its end. The step of the track is taken
    // once, in its first file: where that file had no decoding times there, a later file that has them from its first
    // PES takes the step of its own decoding times (dtsRise), not the one of the times shown (100 ms late for HEVC).
    struct ShownStep
    {
        std::vector<int64_t> times;
        int64_t step = -1;
        bool decodeTimes = false;  // a PES of the track carries a decoding time: the step is taken as it was
        bool firstNoDts = false;   // the first PES of the file carries none
        // the first PES carries one and no later PES does: an encoder that marks its first picture only; its PES were
        // taken for ones with decoding times, the step after the first one ran to the next time shown (240 ms at 25
        // fps) and its last time was a time shown, and each later file of a join was laid that much late
        bool firstOnlyDts = false;
        int64_t count = 0;  // the PES of the file so far
        // of a file whose first PES carries a decoding time: it and its PES number, and the step after it (per PES: a
        // PES without a decoding time between, as a B picture whose decoding time is its own, counts as one)
        int64_t firstDts = -1;
        int64_t firstDtsAt = -1;
        int64_t dtsRise = -1;
        // ** NOT ACROSS A LOSS. ** Where packets of the track were lost between the first pictures of a file, the step
        // held the time of the pictures lost as well: the next file of a recording split there was not seen to go
        // straight on, its sound was laid late by them, and the time lost, not made up yet at the end of the file, was
        // not made up in the next one either. It is then taken from the next two PES with a decoding time that have no
        // loss between them, where the first one is a whole number of theirs, more than the PES it was taken over.
        int64_t packetsLost = 0;    // of the track, up to the PES before
        bool lostSinceDts = false;  // since the last PES with a decoding time,
        int64_t lastDts = -1;       // that time
        int64_t lastDtsAt = -1;     // and its PES number
        int64_t acrossTime = 0;     // the time dtsRise was taken over where that was across a loss,
        int64_t acrossSteps = 0;    // the PES it was taken over,
        bool riseAnew = false;      // and whether it was then taken anew
        // ** AND THE LAST DECODING TIME OF A FILE WITHOUT THEM. ** Its last time shown less the lead was taken for it:
        // a file cut before a key picture ends with B pictures shown before its last P picture, and its last decoding
        // time is that of the last B picture, two pictures later; the next file of the join was laid that much early,
        // and its sound lost up to 5 frames. It is the lowest of the times of the last PES plus the steps after each
        // (lastDecode).
        std::vector<int64_t> tail;  // the times of the last TAIL PES of a file without decoding times, in decode order
        static constexpr size_t TAIL = 16;
        [[nodiscard]] int64_t lastDecode() const;  // -1: not known
        // of such a file: the first PES that carry one (number, time)
        std::vector<std::pair<int64_t, int64_t>> decodes;
        // lost: the packets of the track lost so far
        void noteTime(int64_t pts, int64_t dts, bool hasDts, int64_t lost);
        [[nodiscard]] int64_t decodeStep() const;
        // the step as a fraction (ticks, steps) where the times step evenly but for their rounding to the clock: the
        // lead and the last decoding time were counted in whole ticks a step, up to 34 ticks off over 45 pictures
        [[nodiscard]] std::pair<int64_t, int64_t> fineStep() const;
        [[nodiscard]] std::pair<int64_t, int64_t> fineDecodeStep() const;
        static int64_t stepsOf(int64_t n, const std::pair<int64_t, int64_t>& fine);
        // taken: the step taken in the first file; takenShown: taken from a PES without a decoding time
        [[nodiscard]] int64_t stepOr(const int64_t taken, const bool takenShown) const
        {
            if (!decodeTimes)
                return step > 0 ? step : taken;
            const int64_t d = firstNoDts ? decodeStep() : takenShown || riseAnew ? dtsRise : 0;
            return d > 0 ? d : taken;
        }
        [[nodiscard]] int64_t lead() const;  // 0 where the first PES carries a decoding time or it is not known
        // ** AND AT LEAST THE PICTURES ITS STREAM SAYS IT REORDERS BY. ** (reorder, from its SPS; -1 not known) The
        // least lead its times allow is shorter where its first pictures do not use the whole depth: a file of a
        // few pictures was laid one picture early, and its sound lost a frame or was put a whole PES off its
        // pictures at the joint after it.
        int reorder = -1;
        // ** A DECODING LEAD OF MORE PICTURES THAN ITS STREAM REORDERS BY. ** (HEVC, of a file with decoding times)
        // The decoding times may run ahead of the pictures by more than the stream reorders by and its times need;
        // the output video keeps the depth its stream gives. Laid by its own decoding times, such a file put its sound
        // later than its picture by the pictures more, after a file of the least lead, and lost sound frames before
        // one. Its decoding times are taken that much later (extraLead), as for the file without them (lead).
        // ** AND OF H.264 CODED AS FRAMES. ** (avcFrames: its SPS has frame_mbs_only_flag) The same lead in an H.264
        // file was laid by its decoding times too: 3 sound frames lost, or the file 80 ms late. A stream that may code
        // fields (a PES then holds a field, the depth counts frames), one whose SPS does not give the depth, and one
        // whose times do not step by whole pictures (pulldown) are taken as before.
        bool hevc = false;
        bool avcFrames = false;
        std::vector<int64_t> shownOfDecoded;  // the times shown of its first PES, of a file with decoding times
        // ** AFTER A LOSS THEIR PLACE IS THAT OF THEIR DECODING TIME. ** Counted by their number, the pictures lost
        // among them were missing, the least lead came out too short, and the file was taken for one of a longer lead.
        std::vector<int64_t> decodedAfterLoss;  // of each: its decoding time after the first one's; -1 before a loss
        bool lostAmongShown = false;
        [[nodiscard]] int64_t extraLead() const;
        [[nodiscard]] bool extraKnown() const
        {
            return (!hevc && !avcFrames) || !firstOnlyDts || reorder < 0 || shownOfDecoded.size() >= 64;
        }
        // the decoding time of a PES of such a file, as its decoding is counted: from that of its first PES (where the
        // join read it ahead, countedStart; -2 not looked for, -1 not known), a step for each field before it
        // (countedFields: a PES of a frame counts two; the step is that of a field where a PES holds one, fieldPes);
        // -1 not known
        [[nodiscard]] int64_t countedDecode() const;
        static bool tickFits(const std::pair<int64_t, int64_t>& tick, const std::pair<int64_t, int64_t>& fine);
        int64_t countedStart = -2;
        int64_t countedFields = 0;
        bool fieldPes = false;
        // the step and fieldPes of the file as the join read it ahead (from countedStart on)
        std::pair<int64_t, int64_t> countedFine{-1, 1};
        bool countedFieldStep = false;
        // ** THE FIELDS OF EVERY PICTURE OF THE STREAM ARE COUNTED. ** (FieldCount) Only the first picture of a PES was
        // counted, and a PES without a time not at all: where a PES holds a field pair or more, the count fell behind
        // the times, up to 10 s at the next joint. The fields counted before the first PES of the file
        // (countedBase), and the field pictures (countedFieldBase); the step of a field the SPS gives ({ticks, per},
        // first -1 not given)
        int64_t countedBase = -1;
        int64_t countedFieldBase = -1;
        bool countedSeenField = false;
        std::pair<int64_t, int64_t> countedTick{-1, 1};
        // ** AND THE COUNT KEEPS TO THE TIMES. ** A jump of the times, or PES lost, put the count seconds off them.
        // The least time a PES is shown after its counted decoding is learnt from the first PES of the file
        // (countedFloor); a PES shown before that, or a second or more after it, sets the count to it, and so does
        // the least of each block of PES where all are shown later than it (countedShift).
        int64_t countedShift = 0;
        int64_t countedFloor = INT64_MAX;
        int countedLearnt = 0;
        int64_t countedBlockMin = INT64_MAX;
        int countedBlock = 0;
        // ** AND THE FIRST PES OF A LATER FILE IS LAID BY THE FIELDS BEFORE EACH PES. ** (fieldLead) Its lead was taken
        // from the steps between its PES as if each held one picture: where a PES holds several fields, the file came
        // up to 80 ms off its sound. The time and the fields before each of the first PES, as the join reads the file
        // ahead (fieldTimes), and whether they hold a field (fieldSeen)
        std::vector<std::pair<int64_t, int64_t>> fieldTimes;
        bool fieldSeen = false;
        int fieldReorder = -1;  // as the SPS of its pictures gives it, where its first PES has none
        // the lead of the first PES by them (at least the depth the stream reorders by, in fields); -1 not known
        [[nodiscard]] int64_t fieldLead() const;
        // whether the lead is known as far as it can be (fileVideoStart)
        [[nodiscard]] bool settled() const
        {
            return times.size() >= 64 || (decodeTimes && (!firstNoDts || decodes.size() >= DECODES));
        }
        static constexpr size_t DECODES = 8;
    };
    // ** THE PICTURES OF A VIDEO THAT ARE COUNTED ONE AFTER ANOTHER. ** The readers of MPEG-1, MPEG-2 and VC-1 leave no
    // place out at a joint: each picture is shown straight after the one before it, a B picture before the last I or P
    // picture. Where a file ends on that count, and where the next one goes on, is taken from the type of its pictures,
    // the times they are shown at and how long each is shown (3:2 flags), as their headers give them.
    struct CountedVideo
    {
        struct Picture
        {
            bool known = false;
            bool timed = false;  // its PES gives the time it is shown at
            bool hasDts = false;
            bool isB = false;
            bool pair = false;  // its second field was read
            int field = 0;      // 1, 2: a field, 0: a frame
            int ref = -1;       // the temporal reference
            int halves = 2;     // how long it is shown, in halves of a picture
            int64_t shown = 0;
            int64_t decoded = 0;
        };
        // the last picture whose place in the count is known by its time, and what was read after it
        struct Place
        {
            Picture picture;
            Picture before;  // of an I or P picture: the one before it
            int held = 2;    // of a B picture: how long the last I or P picture is shown, which comes after it
            int after = 0;   // how long the pictures read after it are shown
            int ownB = 0;    // of these, the B pictures straight after an I or P picture, shown before it
        };
        std::vector<Picture> first;  // the first pictures of the file (a time comes at least every 0.7 s)
        static constexpr size_t FIRST = 64;
        Picture last;          // the last picture read
        Picture lastTimed;     // the last one with a time
        Picture anchor;        // the last I or P picture
        int anchorHalves = 2;  // how long the last I or P picture is shown, also where it is in the file before
        Place place;
        bool placeIsAnchor = false;     // no I or P picture was read after that of place
        bool anyB = false;              // B pictures were read, in this file or one before
        bool fieldOpen = false;         // the last picture is the first of two fields
        bool progressiveMpeg2 = false;  // of the last sequence extension of MPEG-2
        // the last sequence header of VC-1
        std::shared_ptr<const Vc1SequenceHeader> sequenceVc1;
        double ownTime = 0.0;  // the time of a picture by the last sequence header, in 90 kHz ticks; 0: none given
        Picture waiting;       // an I or P picture whose place is known once the next one was read
        // for the next file: one that begins without a sequence header goes on with the last one read, as in the
        // readers
        [[nodiscard]] CountedVideo nextFile() const
        {
            CountedVideo next;
            next.sequenceVc1 = sequenceVc1;
            next.ownTime = ownTime;
            next.progressiveMpeg2 = progressiveMpeg2;
            next.anchorHalves = anchorHalves;
            next.anyB = anyB;
            next.type = type;
            return next;
        }
        // the data of the video is read as it comes: a PES can hold several pictures, or none
        StreamType type = StreamType::RESERVED;
        Picture ofPes;  // the times of the last PES, which are those of the first picture that begins in it
        int64_t pesAt = 0;
        int64_t bytesRead = 0;
        uint32_t window = 0xffffffff;
        bool inHeader = false;
        std::vector<uint8_t> header;  // the header being read, from its start code value on
        Picture current;              // the picture whose header is read
        bool open = false;            // MPEG: current waits for its picture coding extension
        void beginPes(StreamType videoType, PESPacket* pes);
        void read(const uint8_t* p, const uint8_t* end);
        void endFile();
        void startHeader(uint8_t code);
        void endHeader();
        void note(Picture picture, bool headerRead);
        [[nodiscard]] double pictureTime(int64_t step) const;
        [[nodiscard]] bool endsAt(int64_t step, int64_t& end, int64_t& held) const;
        [[nodiscard]] bool beginsAt(const CountedVideo& fileBefore, int64_t step, int64_t held, int64_t& start) const;
    };
    // The decoding times of a file as they go on one from the other. One that lies apart from those before it is
    // damaged where the next ones go on from before it, and the clock went on from there where they go on from it.
    struct ClockRun
    {
        int64_t last = -1;                       // the last one that goes on from those before it
        int64_t highest = -1;                    // the highest of those, once MOVED of them went on one from the other
        int64_t before = -1;                     // the highest one before the clock last went back; -1: it never did
        int64_t away = -1;                       // the last of those that lie apart
        int awayCount = 0;                       // how many of them go on one from the other
        int count = 1;                           // and of last and those before it, up to MOVED
        static constexpr int64_t AHEAD = 63000;  // a time comes at least every 0.7 s
        static constexpr int64_t BACK = 45000;   // where they are times shown, in the order of the data
        static constexpr int64_t APART = 10 * 90000;
        static constexpr int MOVED = 8;  // so many say that the clock went on from there
        static int64_t higher(int64_t a, int64_t b);
        void note(int64_t time);
        [[nodiscard]] int64_t end() const { return awayCount > MOVED / 2 ? away : last; }
        [[nodiscard]] bool wentBack() const;
    };
    struct JoinVideo
    {
        CountedVideo pictures;
        std::pair<int64_t, int64_t> fileDts{-1, -1};  // as m_joinFileDts
        ClockRun clock;                               // where the decoding times of the file go
        PictureLine line;                             // its times as the output has them,
        ShownTail lineTail;                           // and the last times shown on it (as m_joinShownTail)
        int64_t firstDts = -1;                        // its first decoding time, and the step after it (m_videoDtsGap)
        int64_t step = -1;
        bool stepShown = false;   // the step was taken from a PES without a decoding time
        bool stepOfJoin = false;  // step is the one of the first file of the join (endJoinFile)
        [[nodiscard]] int64_t joinStep() const { return stepOfJoin ? step : shown.stepOr(step, stepShown); }
        ShownStep shown;
    };
    std::map<int, JoinVideo> m_joinVideoOfPid;      // by PID, of each video track
    std::map<int, int64_t> m_joinLastPtsOfProgram;  // as m_lastVideoPTS, in the file, by program number
    int m_joinVideoPid = -2;        // the video the join is laid by; -1 the first video of the file; -2 not decided yet
    int m_joinLaidPid = -1;         // the one the file being read is laid by (-1: the first video of the file)
    bool m_noteVideoOfPid = false;  // m_joinVideoOfPid is noted outside a join too (fileVideoLengthNs)
    bool m_noteLastPts = false;     // m_lastPesPts is noted (trackTimes)
    int64_t m_joinOwnSpan = -1;     // the span of the file that ended, by that video (endJoinFile); -1: as before
    // ** A LATER FILE OF A JOIN THAT BEGINS WITH A SECOND FIELD. ** (fieldOfPes, endJoinFile) The H.264 reader steps
    // the time of the pictures at the first field of a frame only (H264StreamReader, m_fieldFirst): a file that begins
    // with the second field of a frame whose first field is not at the end of the file before (data lost at the split)
    // has its first picture one field after its first decoding time, and the join laid it from that time.
    // m_joinFieldFirst: bottom_field_flag of the first field of a frame, from the first I picture coded as fields
    // (the reader's own rule is narrower: m_joinFieldRuleShared says whether the two can part in the stream read so
    // far; where they can, nothing is passed over). m_joinOpenField: the last video PES read was such a first field,
    // whose second field comes next. m_laterJoinProbe: a probe of a later file of a join (fileVideoStart), told all
    // three by the join.
    int m_joinFieldFirst = -1;
    bool m_joinOpenField = false;
    bool m_joinFieldRuleShared = true;
    bool m_laterJoinProbe = false;
    std::map<unsigned, std::shared_ptr<SPSUnit>> m_fieldSps;  // the SPS of the video read, by id
    std::map<unsigned, unsigned> m_fieldPps;                  // the SPS id of each PPS id
    // the pictures of an H.264 track of a join, counted in fields (a frame two) from the bytes handed on
    struct FieldCount
    {
        enum class State
        {
            Idle,
            Type,
            Head
        };
        State state = State::Idle;
        uint32_t window = 0xffffffff;
        uint8_t head[256]{};  // the NAL unit from its header byte: of a slice its first bytes
        int len = 0;
        int64_t fields = 0;
        int64_t fieldPictures = 0;
        int lastFields = 2;
        std::pair<int64_t, int64_t> tick{-1, 1};
        int reorder = -1;  // num_reorder_frames of the SPS of the last picture; -1 not given
    };
    std::map<int, FieldCount> m_fieldCount;
    void countFields(FieldCount& count, const uint8_t* p, const uint8_t* end);
    void readFieldCount(FieldCount& count, bool whole);  // whole: ended by the next start code
    // the first picture of the PES of H.264: -1 not known, 0 a frame, 1 a top field, 2 a bottom field; intra: it is
    // of an I picture; pocType2: its SPS has picture order counts of type 2
    int fieldOfPes(uint8_t* p, uint8_t* end, bool& intra, bool& pocType2);
    // the pictures the SPS at the start of the PES says its stream reorders by (H.264 or HEVC); -1 not given;
    // framesOnly: of H.264, that SPS codes frames only (frame_mbs_only_flag)
    static int declaredReorder(uint8_t* p, uint8_t* end, bool hevc, bool* framesOnly = nullptr);
    // of a PES at the start of a file whose later PES carry no decoding time, as ShownStep::reorder
    void noteReorder(ShownStep& shown, const uint8_t* pkt, int pid, const uint8_t* payload, StreamType type) const;
    [[nodiscard]] int joinVideoPid() const;
    // the time the subtitles of the file being read are counted from where the join goes on from the clock of the
    // file before (endJoinFile), of the program m_joinClockProgram (-1: any); -1: from the file's own first picture
    int64_t m_joinClockBase = -1;
    int64_t m_joinClockNext = -1;  // the same for the next file
    int m_joinClockProgram = -1;
    int m_joinClockBaseProgram = -1;  // m_joinClockProgram of the clock m_joinClockBase was given by
    [[nodiscard]] int64_t joinClockBaseFor(int pid) const;
    // the first decoding time in the file being read of the video a later file of a join is laid by (m_joinBase),
    // where it is the video of the program of pid; -1 elsewhere
    [[nodiscard]] int64_t joinLaidFirstDts(int pid) const;
    // pid is of the program whose video the clock of the file before was taken from (clockProgram; -1: the program of
    // m_firstVideoPid, the first video of the first file of the join). A pid or a first video that the map does not
    // hold, or that has no program number, counts as of that program.
    [[nodiscard]] bool onJoinClock(int pid, int clockProgram) const;
    [[nodiscard]] static int64_t clockDelta(int64_t a, int64_t b);
    std::map<int, int64_t> m_fileFirstDts;               // the first decoding time of each video stream in the file
    std::map<int, int> m_fileStartKind;                  // of a later file of a join: the kind of its first picture
    std::pair<int64_t, int64_t> m_videoSpanDts{-1, -1};  // the first and the last decoding time of the first video
    std::map<int, std::vector<std::pair<int64_t, int64_t>>> m_joinGaps;  // by PID, see takeTimeGaps
    std::map<int, std::vector<TimeJump>> m_soundJumps;                   // by PID, see takeTimeJumps
    std::map<int, int64_t> m_handedBytes;  // the bytes handed on for each track so far (for m_soundJumps)
    int64_t m_sourceRead = 0;              // the bytes read of the source so far
    std::map<int, std::vector<int64_t>> m_joinStartBytes;  // by PID, see takeJoinStarts
    bool m_reframedPid[8192]{};  // tracks handed on through a filter, whose bytes are not counted
   public:
    std::vector<TimeJump> takeTimeJumps(int pid) override;
    [[nodiscard]] int64_t heldTail(int pid) const override;
    [[nodiscard]] bool holeWaits(int pid) const override;
    std::vector<int64_t> takeJoinStarts(int pid) override;
    int pictureTrackOf(int pid) override { return pictureOf(pid).pid; }
    [[nodiscard]] int64_t markOriginOf(const int pid) const override
    {
        const auto sound = m_soundGap.find(pid);
        return sound != m_soundGap.end() ? sound->second.origin : -1;
    }
    // A file of a join the reader steps over: a regular file with no bytes (see nextJoinFile)
    [[nodiscard]] static bool isEmptyJoinFile(const std::string& name);
    [[nodiscard]] static bool isStreamFile(const std::string& name, bool* notRegular = nullptr);  // a pipe or a device

   private:
    std::map<int, size_t> m_joinGapsTaken;  // by track asking, see takeTimeGaps
    [[nodiscard]] bool isJoinOfFiles() const;
    [[nodiscard]] size_t nextJoinFile(size_t from) const;
    // A join reads no program table ahead, and its first block may not hold the map of every program of a file
    void completeProgramMap();
    bool m_programMapDone = false;
    // A file read without its listing: the tracks found by their PES headers where it has no PAT, entered in the map
    // as getTrackList enters them
    void adoptPesTracks();
    // (counted: where given, takes the decoding time of the first PES of a file without DTS, its step and whether its
    // PES hold fields: ShownStep::countedStart, countedFine; shown: where given, takes its first time shown, as
    // endJoinFile takes it, of its program where ofProgram, -1 not known; kind: where given, the kind of its first
    // picture, JoinStart; firstTimes: where given with shown, the first PTS of each PID; extra: where given, how much
    // later than its first decoding time it begins by ShownStep::extraLead)
    [[nodiscard]] int64_t fileVideoStart(const std::string& fileName, int videoPid, ShownStep* counted = nullptr,
                                         int64_t* shown = nullptr, bool ofProgram = false, int* kind = nullptr,
                                         std::map<int, int64_t>* firstTimes = nullptr, CountedVideo* pictures = nullptr,
                                         int64_t* extra = nullptr) const;
    void endJoinFile();
    void countSplitPacket(uint8_t* data, const uint8_t* end, int64_t carried);
    [[nodiscard]] int64_t joinedFileSpan(int64_t end, int64_t firstPicture, bool sameProgram) const;
    bool keepJoinSound(int pid, StreamType type, int64_t pts, const uint8_t* data = nullptr,
                       const uint8_t* dataEnd = nullptr, int64_t pesPayload = -1);
    void checkPesRest(int pid, bool pesStart, int counter);
    // A sound track of one file that has no PES for a while, with the picture going on (see noteSoundGap). Times in
    // 90 kHz ticks.
    struct SoundGap
    {
        int64_t origin = -1;  // the first PES of the track, the start of its reader's own clock
        int64_t prev = -1;    // the latest PES time
        int64_t before = -1;  // that of the PES before
        int64_t step = 0;     // the shortest step from one PES to the next
        int videoJumps = 0;   // m_videoJumps at the PES before
        // at the last PES mark handed on (noteSoundGap): the track's packets missing by the continuity counter, the
        // discontinuities declared, the jumps and the losses of the picture, and the packets of the picture
        // missing by its own counter where its reader goes on at its own time
        int64_t markLost = 0;
        int64_t markDisc = 0;
        int markVideoJumps = 0;
        int64_t markVideoLoss = 0;
        int64_t markPictureLost = 0;
        int64_t markPictureRead = INT64_MIN;  // how far the picture was read at the last sign (SoundTimes::pictureLost)
        int markPicturePid = -1;              // the picture of the track there (pictureOf)
        int64_t markFromPicture = INT64_MIN;  // the sound's PES time less the picture's decoding time there
        int farFromPicture = 0;               // PES since then whose distance from the picture moved by > 1 s
        int64_t markPts = INT64_MIN;          // the PES time of that mark
        int64_t markVideoPes = 0;             // m_videoPesRead there
        // m_videoPesRead at the track's PES before that came this far (counted frames, not damaged, near the picture:
        // noteSoundGap), with a mark or not
        int64_t videoPesAtPes = 0;
        bool lossMarked = false;         // a mark told a loss, and the reader has not gone on after it yet
        bool pictureSinceLoss = false;   // a PES of the picture came between that mark and a later one
        int64_t missing = 0;             // how much sound is missing since the loss by the count of its frames
        int marksAfterLoss = 0;          // so many marks more a pause is told as a new clock (readerAfterLoss)
        std::array<int64_t, 16> even{};  // the last steps from mark to mark that the frames between them fill
        size_t evenCount = 0;
        int64_t pauseAt = -1;  // the last mark stood at a pause: how much of the track was handed on then
    };
    std::map<int, int64_t> m_discontinuityOfPid;  // packets with the discontinuity_indicator set, per PID
    int64_t m_videoStep = 0;                      // the step of the first video's decoding times before
    int64_t m_videoHoles = 0;                     // steps of it of more than 3.5 times the one before (noteSoundGap)
    int m_videoBackSteps = 0;                     // steps back of a video's PES that give a presentation time only
    bool m_videoTimesReordered = false;  // PES with a presentation time only, in decoding order: no holes looked for
    [[nodiscard]] bool nearPicture(int pid, int64_t pts) const;
    std::map<int, SoundGap> m_soundGap;
    // the last PES of a track of 16-bit stereo LPCM: its time, the bytes handed on before it, and the bytes of its
    // samples in a second (noteLpcmHole)
    struct LpcmPes
    {
        int64_t pts = -1;
        int64_t handed = 0;
        int64_t perSecond = 0;
    };
    std::map<int, LpcmPes> m_lpcmPes;
    void noteLpcmHole(int pid, int64_t pts, const uint8_t* payload, const uint8_t* end);
    std::map<int, SoundGap> m_soundGapBefore;  // of the file of a join before this one (soundGapRunsOn)
    void soundGapRunsOn(int pid, int64_t pts);
    int64_t m_gapVideoPrev = -1;  // the decoding time of the first video's PES before
    // the time shown of that PES, and the last jump on of its clock the picture closes (soundPause): the decoding times
    // before and after it
    int64_t m_gapVideoShown = -1;
    std::pair<int64_t, int64_t> m_videoJumpOn{-1, -1};
    int m_videoJumps = 0;  // how often the first video's time jumped (a discontinuity), see noteSoundGap
    void noteSoundGap(int pid, int64_t pts, bool cutPart, StreamType type, bool pauses, bool damagedPes);
    // The last PES with a time of a video track, for a loss after it (noteVideoLoss)
    struct PesAt
    {
        int64_t byte = -1;  // where it begins in the data handed on (-1: none)
        int64_t pts = 0;    // its times, 90 kHz
        int64_t dts = 0;
        int64_t read = 0;     // the bytes read of the source by then
        size_t file = 0;      // the file of a join it is in
        int steps = 0;        // how often the clock went back before it (ClockSteps)
        int stepsInFile = 0;  // and in its file
    };
    // A mark of markPicture
    struct PictureMark
    {
        PesAt picture;
        int64_t kind = 0;
        bool trusted = false;
        int64_t count = 0;
    };
    struct VideoLoss
    {
        PesAt last;
        bool trusted = false;  // not from a packet marked as damaged
        int64_t lost = 0;      // the packets of the track missing by the continuity counter there
        int64_t disc = 0;      // the discontinuities declared there
        int64_t follow = -1;   // after a loss: the PES times are handed on up to this time
        PesAt earlier[3];      // the three PES with a time before it, oldest first
        // a hole in the times of the source's pictures, where none of its data is lost (PictureHoles; 90 kHz: steps
        // within 2 ticks are even, up to the 2 s a jump of the clock begins at; settled through 8 PES)
        PictureHoles<PesAt> holes{8, 2, 2 * 90000};
        // Times that lie on whole milliseconds: their steps differ by one (33 and 34 ms at 30 fps). phase: where the
        // milliseconds lie on the 90 kHz clock; onPhase: how many times in a row lie there (up to 16, less 4 for one
        // that does not)
        int64_t phase = 0;
        int onPhase = 0;
        void noteTime(int64_t pts);
        ClockSteps steps;
        // the latest decoding time, and the steps longer than the others over the last 10 s (from, to): whether the
        // picture pauses with a sound that lost packets (pictureRunsOn)
        int64_t top = INT64_MIN;
        std::deque<std::pair<int64_t, int64_t>> longSteps;
        void noteLongStep(int64_t dts);
        // longer ones, up to 10 s, where the sound runs on
        PictureHoles<PesAt> longHoles{8, 2, 10 * 90000};
        std::deque<PictureHoles<PesAt>::Found> waiting;  // holes whose sound is not read yet (handOnHoles)
        LossPauses<PesAt, PictureMark> pauses{90000};
    };
    std::map<int, VideoLoss> m_videoLoss;
    void noteClockStep(int pid, int64_t pts);
    [[nodiscard]] bool pictureRunsOn(int pid, int64_t from, int64_t to, int64_t length) const;
    [[nodiscard]] int programOf(int pid) const;  // -1: not known
    // of m_videoHoles and m_videoJumps, those at a loss the first video's reader takes up itself (noteVideoLoss)
    int64_t m_videoHolesCovered = 0;
    int m_videoJumpsCovered = 0;
    // The video whose reader goes on at its PES time after a loss: H.264, HEVC, MPEG-2 and MPEG-1
    static bool takesLossMarks(StreamType type);
    // ** THE SOUND OF A PROGRAM IS SET AGAINST ITS OWN PICTURE. ** The first video of a program other than that of the
    // file's first video, with the steps of its decoding times as the first video's are kept (m_gapVideoPrev,
    // m_videoHoles, m_videoJumps), for the PES marks of that program's sound (noteSoundGap, pictureOf)
    struct PictureClock
    {
        int64_t prev = -1;
        int64_t step = 0;
        int64_t holes = 0;
        int jumps = 0;
        int backSteps = 0;
        bool reordered = false;
        int64_t holesCovered = 0;
        int jumpsCovered = 0;
    };
    std::map<int, PictureClock> m_programPicture;  // by video PID
    std::map<int, int> m_programVideoPid;          // by program number, for the programs of m_programPicture
    struct PictureRef
    {
        int pid = -1;
        int64_t prev = -1;  // the decoding time of its PES before
        int64_t holes = 0;  // the holes and jumps of its times its reader does not take up
        int jumps = 0;
    };
    // the picture the sound of pid is set against: the file's first video, or that of the sound's own program
    [[nodiscard]] PictureRef pictureOf(int pid) const;
    // Whether PES marks of the loss were handed on at this PES of a video track
    bool noteVideoLoss(int pid, int64_t pts, int64_t dts, bool damagedPes);
    void markPicture(int pid, const PesAt& pes, int64_t kind, bool trusted, int64_t count);
    void handOnMark(int pid, const PictureMark& mark);
    void markStep(int pid, int64_t step);
    // What the sound does at a hole or a loss: false where it is not read that far yet (handOnHoles)
    bool soundAtHole(int pid, const PictureHoles<PesAt>::Found& found, bool ended, bool anew,
                     SoundTimes::Answer& answer, const SoundTimes::BesideLoss* loss = nullptr);
    // The marks of the holes whose sound is known (SoundTimes). ended: no more of the file comes; anew: the clock goes
    // on anew
    void handOnHoles(int pid, bool ended, bool anew = false);
    void noteSoundTime(int pid, int64_t pts);
    bool readerAfterLoss(int pid, SoundGap& now, int64_t pts, int picture, bool newClock, bool hole, bool pictureLost,
                         bool videoSeen);
    struct CountedSound
    {
        SoundFrames frames;
        SoundFrames::Codec codec = SoundFrames::Codec::Other;
        int64_t lost = 0;       // the packets of the track missing at its last PES
        int64_t sinceMark = 0;  // how long the sound is since its last PES mark (-1: not known)
        bool known = false;
    };
    std::map<int, CountedSound> m_soundFrames;  // how much sound each PES holds (SoundTimes)
    void countSound(int pid, const uint8_t* data, size_t size, bool whole);
    SoundTimes m_soundTimes{90000};
    // The files of a join (or the clips of a playlist) read before this one
    std::map<size_t, SoundPart> m_soundParts;
    std::map<int, int64_t> m_soundFirst;             // the first time of each sound track of this file
    std::map<int, int64_t> m_soundStart;             // that of the first file of a join, which is kept
    [[nodiscard]] int64_t soundBase(int pid) const;  // -1: not known
    [[nodiscard]] int64_t pictureBase(int pid) const;
    [[nodiscard]] size_t soundFiles() const { return (std::max)(m_joinFiles.size(), size_t{1}); }
    void keepSoundPart();
    void endSoundClock();
    // The sound at a hole where it lies far later in the file than the picture: a second look at the file reads on
    // to it, the sound alone. sound: the tracks that are muxed
    SoundTimes::Answer soundAhead(int pid, const PictureHoles<PesAt>::Found& found, const PIDSet& sound,
                                  const SoundTimes::BesideLoss* loss);
    std::unique_ptr<TSDemuxer> m_ahead;
    uint32_t m_aheadFile = 0;  // the file of the join it reads
    bool m_aheadEnded = false;
    bool m_secondLook = false;   // the mux's own reader: it may take a second look (allowSecondLook)
    bool m_aheadLook = false;    // this demuxer is such a second look: it looks no further ahead itself
    bool m_aheadFailed = false;  // a second look failed: said once, not tried again
    // The sound whose reader times each frame by counting (SimplePacketizerReader): AC-3, E-AC-3, DTS and DTS-HD, MPEG
    // audio and AAC, in ADTS or LATM. TrueHD, LPCM and the reframed tracks keep their own timing.
    static bool countsFrames(StreamType type);
    int64_t soundPause(int pid, int64_t pts, int64_t& end, bool trueHd);
    // The sound of a file whose first PES does not begin with a frame (skipsLeadingPes)
    static constexpr uint8_t LEAD_PES_MAX = 4;
    // H.264 video held until the PES that brings its parameter sets: up to about five seconds of fields
    static constexpr uint8_t LEAD_VIDEO_PES_MAX = 250;
    // H.264, MPEG-2 and AV1 video is held so (skipsLeadingPes); off where a probe reads a later file of a join, as the
    // join reads it
    bool m_holdLeadVideo = true;
    static constexpr uint8_t LEAD_PES_DONE = 0xFF;
    uint8_t m_leadPes[8192]{};   // 0: not decided; 1 to LEAD_PES_MAX: PES left out so far; LEAD_PES_DONE: decided
    uint8_t m_leadDrop[8192]{};  // the PES being read of the PID is held back, and the packets carrying its rest
    // The packets of the PES held back, by PID, until the search ends (giveBackLeadPes)
    std::map<int, std::vector<uint8_t>> m_leadHeld;
    enum class LeadPes
    {
        Hold,     // left out for now: no frame begins it, and the search goes on
        Keep,     // it begins with a frame: read it, and drop the PES held before it
        GiveBack  // the search ended without a frame: read the PES held before it, then this one
    };
    LeadPes skipsLeadingPes(int pid, StreamType type, const uint8_t* payload, const uint8_t* end,
                            const uint8_t* pkt = nullptr);
    // Whether the track is AV1 as skipsLeadingPes holds it: 2 by its "AV01" descriptor, 1 as stream type 0x06 without
    // any descriptor whose PES carry a video stream ID, 0 not
    int av1Lead(int pid) const;
    bool m_leadVideoId[8192]{};                 // a PES of the PID with a video stream ID has come (av1Lead)
    std::map<int, int64_t> m_leadHeldFirstPts;  // the PTS of the first PES held at the start of an AV1 track
    // The payload of the PES that begins in the packet at pkt, its first packet's and those of the packets of the same
    // PID after it in the block being read, up to the next PES, at most `limit` bytes; complete: false where the
    // block ended first
    std::vector<uint8_t> pesStart(const uint8_t* pkt, int pid, const uint8_t* payload, size_t limit,
                                  bool* complete) const;
    // a held PES that went on past its block, decided where the next PES of its PID begins (resolveLeadPes)
    bool m_leadUndecided[8192]{};
    std::map<int, size_t> m_leadUndecidedAt;
    bool m_givingBack = false;  // giveBackLeadPes is handing held packets on again (demuxPacket)
    void resolveLeadPes(int pid, StreamType type, DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part,
                        MemoryBlock*& vect, int& lastPid);
    const uint8_t* m_blockStart = nullptr;  // the block being read (pesStart)
    const uint8_t* m_blockEnd = nullptr;
    void demuxPacket(uint8_t* pkt, int pid, DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part,
                     MemoryBlock*& vect, int& lastPid);
    void demuxOnePacket(uint8_t* pkt, int pid, DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part,
                        MemoryBlock*& vect, int& lastPid);
    // ** SUBTITLES WAIT FOR THE START OF THE VIDEO. ** The times of a subtitle are counted from the first picture of
    // the file. Where the video of the file had not started yet, as while its first PES are held back
    // (skipsLeadingPes), they were counted from the first time of any track, the sound's, and came early by the
    // sound's lead. Their packets wait here until the video has its start, or the file ends, in the order they came.
    // Only while the video of the file is held at its start (skipsLeadingPes) and until its start is settled: a file
    // whose video starts with its parameter sets, or whose subtitles come before its first video PES, is read as
    // before.
    std::vector<uint8_t> m_subWait;
    bool m_subWaitOn = false;      // the subtitles of this file wait
    bool m_subWaitDone = false;    // they waited, and wait no more in this file
    bool m_subWaitForAv1 = false;  // they wait for the start of an AV1 picture (av1StartPending)
    // they wait for the first picture of their own program (ownPictureAwaited), and waited so in this file; the
    // programs whose subtitles waited so, and by PID the subtitles of such a program that lie before that picture
    bool m_subWaitOwn = false;
    bool m_subWaitOwnDone = false;
    std::set<int> m_subWaitOwnPrograms;
    std::map<int, int> m_beforeOwnPicture;
    // the PGS tracks with such segments (not counted), and the programs whose first picture did not come while their
    // subtitles waited for it; the programs found waiting at the last check, and what it was found for
    std::set<int> m_pgsBeforeOwnPicture;
    std::set<int> m_ownPictureMissing;
    mutable std::set<int> m_awaitedPrograms;
    mutable std::tuple<int64_t, size_t, size_t, size_t> m_awaitedKey{-1, 0, 0, 0};
    [[nodiscard]] bool ownPictureAwaited() const;
    [[nodiscard]] bool waitedForOwnPicture(int pid) const;
    bool av1StartPending() const;
    bool m_subHandingOn = false;                     // handOnWaitingSubtitles is handing them on (demuxPacket)
    bool m_noSubtitleWait = false;                   // setNoSubtitleWait
    static constexpr size_t SUB_WAIT_MAX = 8 << 20;  // past that, they go on, counted as before
    [[nodiscard]] bool isSubtitlePid(int pid) const;
    [[nodiscard]] bool videoStartSettled() const;
    // ** AND THE SUBTITLES OF A FILE WITHOUT VIDEO WAIT FOR THE START OF ITS SOUND. ** Such a file is placed against
    // the start of its program's sound (fileStartReference), which the sound tracks keep (getTrackStartInFile). Its
    // subtitles were counted from the first time of any PES of the file (m_firstPTS): a teletext or data PES before
    // the first sound PES made them late by as much, and a subtitle PES before it made them early. They are counted
    // from that start now (subtitleBase), and wait until it is settled: every sound track of the program that has
    // begun has its first PES taken in runs (m_ptsPesSeen), or the file ends. Only the first file of a source, whose
    // starts are those its sound is placed by, and a program that lists sound and no video.
    int m_subWaitSoundPid = -1;    // the subtitle track whose program's sound start the subtitles wait for; -1: none
    int64_t m_subWaitPackets = 0;  // TS packets read while they wait for the sound
    static constexpr int64_t SUB_WAIT_SOUND_PACKETS = 64 * 1024;  // 12 MB: some seconds of a usual broadcast
    [[nodiscard]] bool timedFromSound(int pid) const;
    [[nodiscard]] bool soundStartSettled(int pid) const;
    // where the PGS timeline of a subtitle track begins, 90 kHz
    [[nodiscard]] int64_t subtitleBase(int pid) const;
    void handOnWaitingSubtitles(DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part,
                                MemoryBlock*& vect, int& lastPid);
    void endSubtitleWait(DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part, MemoryBlock*& vect,
                         int& lastPid);
    void giveBackLeadPes(int pid, DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part,
                         MemoryBlock*& vect, int& lastPid);
    // A packet sent twice (ISO/IEC 13818-1, 2.4.3.3): the continuity counter and a hash of the payload of the last
    // packet with payload of each PID, the counter 0xFF before the first
    uint8_t m_lastCounter[8192];
    uint64_t m_lastPayloadHash[8192]{};

    int64_t m_firstPCRTime;
    bool m_m2tsHdrDiscarded;
    int m_lastReadRez;
    bool m_m2tsMode;
    // A file of 204-byte packets: the 16 bytes after each packet of 188, which are passed over, and how many of
    // those after the last packet of a block lie at the start of the next one
    mutable int m_tail = 0;
    int64_t m_tailLeft = 0;
    int64_t m_gridSkip = 0;  // a later file of a join: the rest of the file before, in front of its first block
    const uint8_t* m_countedAhead = nullptr;  // a packet whose pictures are counted already (countSplitPacket)
    int m_scale;
    int m_nptPos;
    const BufferedReaderManager& m_readManager;
    std::string m_streamName;
    std::string m_streamNameLow;
    std::map<int, int64_t> m_lastPesPts;
    std::map<int, int64_t> m_lastPesDts;
    std::map<int, int64_t> m_firstPtsTime;  // first PTS per PID, in file order (never a minimum)
    // PES with a PTS of each PID, counted up to 2 (fileStartReference: a lone PES is no start), and whether its PES
    // carry pictures by their own sign: a video stream ID (0xE0 to 0xEF, as some muxers write AV1), or data that
    // begins with a start code and the temporal delimiter of AV1 (0x10, or 0x12 with its size), as tsMuxeR writes it
    // under private stream 1 (0xBD). Sound, teletext and subtitles begin with neither.
    uint8_t m_pesWithTime[8192]{};
    bool m_pesVideoId[8192]{};
    std::map<int, int> m_ptsPesSeen;  // PES with a PTS after the first, per PID, until the start is settled (-1)
                                      // (a first PES on another clock or damaged, see processTsPacket)
    // A run of the first PES of a track, within 10 seconds of each other: the first, the last and the lowest time
    struct StartRun
    {
        int64_t first;
        int64_t last;
        int64_t low;
        int count;
    };
    std::map<int, std::vector<StartRun>> m_startRuns;  // per PID, until the start is settled
    std::map<int, int64_t> m_firstDtsTime;
    std::map<int, int64_t> m_clipStartOfPid;  // see getTrackClipStart
    std::map<int, int64_t> m_fullPtsTime;
    std::map<int, int64_t> m_fullDtsTime;
    std::map<uint32_t, double> m_packetFps;  // getTrackPacketFps, once per track
    std::vector<std::string> m_joinFiles;    // the files of a join or a playlist, the first one included
    std::vector<std::string> m_laterFiles;   // see setLaterFiles
    AbstractReader* m_bufferedReader;
    int m_readerID;
    uint8_t* m_curPos;
    int m_pmtPid;
    bool m_codecReady;
    bool m_firstCall;
    int64_t m_readCnt;
    int64_t m_dataProcessed;
    bool m_notificated;
    TS_program_map_section m_pmt;
    uint8_t m_tmpBuffer[TS_FRAME_SIZE + 4];
    int64_t m_tmpBufferLen;
    // int64_t m_firstDTS;
    int64_t m_firstPTS;
    int64_t m_lastPTS;
    int64_t m_prevFileLen;
    uint32_t m_curFileNum;
    // the first file of a join that has data (after empty files), and a picture or sound (endJoinFile)
    uint32_t m_joinFirstFile = 0;
    bool m_joinFirstNext = false;  // the file that ends lays nothing: the next one is the first (endJoinFile)
    int64_t m_firstVideoPTS;
    int64_t m_firstSeenVideoPTS;  // first PTS seen on a video PID, in file order (never a minimum)
    // ** EACH PROGRAM ITS OWN CLOCK. ** The same two times for the video of each program of the file (by program
    // number): a stream is measured against the video of its own program (videoReference). A multiplex of several
    // services, as an ISDB-Tb one with its 1seg service, can hold programs whose clocks are hours apart.
    std::map<int, int64_t> m_firstVideoPtsOfProgram;
    std::map<int, int64_t> m_firstSeenVideoPtsOfProgram;
    // The first PTS of each video track of the file, by PID: a PTS far below it is damaged and is no start (see
    // processTsPacket)
    std::map<int, int64_t> m_videoFirstPtsOfPid;
    std::map<int, int> m_videoPesOfPid;  // PES with a PTS of each video track of the file, counted
    // The video time a stream is measured against: that of its own program where the program has video, else that
    // of the file (first: the first PES in file order, else the smallest PTS). A stream of a program that has no
    // video, in a file with video of another program, is measured against the earliest stream of its own program;
    // one of a program whose video is not read yet against nothing (-1).
    [[nodiscard]] int64_t videoReference(int32_t pid, bool first) const;

   public:
    // False while the start of a track cannot be told yet: an Opus track whose second PES has not been read
    // (OpusStart). getTrackStart answers before that with the time of the first PES.
    [[nodiscard]] bool trackStartSettled(const int32_t pid) const
    {
        const auto opus = m_opusStart.find(pid);
        return opus == m_opusStart.end() || opus->second.pes != 1;
    }

   private:
    int64_t m_videoPesRead = 0;  // see videoPesRead
    int m_firstVideoPid = -1;    // see firstVideoPid
    // see packetsRead and missingProgramTable: packets with payload and those marked scrambled, of each track read
    // while no mux reports damage (a listing)
    std::map<int, std::pair<int64_t, int64_t>> m_listedPackets;
    // packets of each track read that the receiver marks as damaged (transport_error_indicator): counted apart, as
    // their header bits, the scrambling bits among them, cannot be trusted
    std::map<int, int64_t> m_listedDamaged;
    const char* m_missingTable = nullptr;
    bool m_tableScanWhole = false;
    bool m_tracksFromPes = false;
    std::set<int> m_videoTimedFromFirstPes;
    bool m_quietPauses = false;  // see setQuietPauses
    int64_t m_lastVideoPTS;
    int64_t m_lastVideoDTS;
    int64_t m_videoDtsGap;
    ShownStep m_videoShownStep;       // of the first video, beside m_videoDtsGap
    bool m_videoDtsGapShown = false;  // m_videoDtsGap was taken from a PES without a decoding time
    bool m_videoStepOfJoin = false;   // m_videoDtsGap is the step of the first file of the join (endJoinFile)
    std::vector<MPLSPlayItem> m_mplsInfo;
    int64_t m_lastPCRVal;
    bool m_nonMVCVideoFound;

    // cache to improve speed
    uint8_t m_acceptedPidCache[8192];
    // ** A TRACK OF A TRANSPORT STREAM CAN HAVE A FILTER. ** The filter that makes the second layer of a single
    // layer Dolby Vision track (HevcDolbyVisionFilter) could be given to a Matroska or an MP4 reader only. The
    // payload of a track with a filter goes to the filter in place of the track's buffer, the track is taken though
    // only its sub tracks are asked for, and the filters are told when the file has ended.
    // By PID; empty while no track has a filter. Not an array in the object: a reader is also made on the stack,
    // one inside the call of another (the looks at a file before it is muxed), and with a table of 64 KB more in
    // each of them the stack of a Windows program (1 MB) ran out: the program ended without a word.
    std::vector<SubTrackFilter*> m_filterOfPid;
    bool m_filtersFlushed = false;
    const PIDSet* m_acceptedPids = nullptr;  // of the call of simpleDemuxBlock that is running
    // AAC in LATM (stream type 0x11), turned into ADTS for the AAC reader (latm.h): 0 not looked at yet, 1 not LATM,
    // 2 LATM; the converter of each such PID, and whether its problem has been said
    uint8_t m_latmPid[8192]{};
    // ** OPUS IN A TRANSPORT STREAM IS READ. ** tsMuxeR writes Opus into a transport stream (stream type
    // 0x06 with the registration "Opus", each packet behind a control header that gives its length and what to trim),
    // and could not read it back: the track was "Can't detect stream type". The access units are unpacked here into
    // the form the Opus reader takes from any container: an OpusHead, made from the channels the program map gives
    // and the trim at the start of the first access unit (its pre-skip), then each packet behind its length.
    struct OpusFromTs
    {
        std::vector<uint8_t> pending;  // the bytes of an access unit that is not complete yet
        bool headWritten = false;
        int lastEndTrim = 0;  // the end_trim of the access unit read last, in samples; 0 where it has none
        int64_t kept = 0;     // the samples of the access units read so far, less what they trim
        int startTrim = 0;    // the start_trim of the access units read so far, added up
    };
    std::map<int, OpusFromTs> m_opusFromTs;
    // ** WHERE THE SOUND OF AN OPUS TRACK STARTS. ** The first access unit trims the pre-skip, and writers differ in
    // the time they give it: the time of its first sample that is kept, or of its first sample (6.5 ms before, for a
    // usual encoder). From the second PES on they agree: its time is that of its sound. So the start is taken from
    // the second PES with a time: its time less the samples the first PES keeps. A track was placed by the time of its
    // first PES, and that of the other way of writing came out 6.5 ms early against its picture. The access units of
    // the first PES are read for it here, whether the track is taken or not (the listing reads PES headers only).
    struct OpusStart
    {
        int pes = 0;       // PES with a time seen: 0, 1, or 2 for more
        int64_t pts = -1;  // of the first
        OpusFromTs first;  // the access units of the first PES
        int64_t fix = 0;   // 90 kHz ticks to add to pts for the start of the sound
    };
    std::map<int, OpusStart> m_opusStart;
    // What is to be added to the first time of a track for the start of its sound (OpusStart); 0 for any other track
    [[nodiscard]] int64_t startFix(int32_t pid) const;
    static void opusFromTs(OpusFromTs& opus, int channelConfig, const uint8_t* data, size_t size,
                           std::vector<uint8_t>& out);
    // The samples the last access unit of an Opus track says to leave out at its end, read from the end of the
    // file; 0 where it says none or the end cannot be read
    [[nodiscard]] int opusEndTrimOfFile(int pid) const;
    std::map<int, LatmToAdts> m_latm;
    std::map<int, int64_t> m_latmLostAt;  // the packets of the track missing by the continuity counter at its last PES
    std::set<int> m_latmProblemSaid;
    bool m_firstDemuxCall;

    // The times of the file on one line: a PES time is 33 bits and goes round to 0 every 26.5 hours, as it can do in
    // the middle of a long recording. The offset added to the times since the wrap, and the last full time, of each
    // clock: the program whose map lists the PID (-1 for a PID no map lists).
    struct ClockWrap
    {
        int64_t offset = 0;
        int64_t last = -1;
    };
    std::map<int, ClockWrap> m_clockWrap;
    int m_lastClock = INT_MIN;  // the clock read last
    int64_t fullPts(int64_t raw, int pid);

    // The version of the program map the tracks were taken from (-1: none yet, -2: the next one seen, as at the start
    // of a clip), the PID it comes on, and whether a change was said.
    int m_pmtVersion = -1;
    int m_pmtVersionPid = -1;
    bool m_pmtChangeReported = false;
    void checkPmtVersion(uint8_t* payload, const uint8_t* end);

    // ** PROGRAMS THAT SHARE ONE PMT PID. ** The PMT PIDs that carry the maps of several programs, or of a program the
    // PAT does not name on them, and the program whose map is followed for a change of version on m_pmtVersionPid
    // (-1: any section of the PID, as on a PID of one program). See getTrackList.
    std::set<int> m_sharedPmtPids;
    // A PAT, a program map with a right CRC was read: from then on one whose CRC is wrong is left out (readPat)
    bool m_goodPatSeen = false;
    bool m_goodPmtSeen = false;
    void readPat(TS_program_association_section& pat, uint8_t* payload, int len);
    int m_pmtVersionProgram = -1;
    // The program map a stream list is made from: m_pmt takes it in, and the version of it is followed from here on
    void takeProgramMap(uint8_t* section, int len, int pid);
    // The maps of the shared PMT PIDs in the first block of a mux, chosen as the listing chooses them (pid, section)
    void takeSharedMaps(std::vector<std::pair<int, std::vector<uint8_t>>>& sections,
                        const TS_program_association_section& pat);

    // ** DAMAGE A DECODER SEES AND THE MUX DID NOT. ** Packets marked scrambled (transport_scrambling_control, the
    // recording of an encrypted channel without its key) and packets lost (the continuity counter skips) went into the
    // tracks without a word: the pictures were damaged at exit 0. Counted for each track muxed, and said once at the
    // end of the file (reportDamage); a track whose every packet is scrambled is refused. Lost packets of a sound track
    // are left to its reader, which says how many bytes it could not use.
    struct PidDamage
    {
        int64_t packets = 0;    // with payload
        int64_t scrambled = 0;  // of those without the error indicator, marked scrambled
        int64_t damaged = 0;    // of those, marked damaged by the receiver (transport_error_indicator)
        int64_t lost = 0;       // packets missing by the continuity counter (at least)
        int64_t scrambledAt = -1;
        int64_t lostAt = -1;
        size_t lostFile = 0;   // the file of a join the first loss is in
        int lastCounter = -1;  // -1 at the start of each file
    };
    bool m_reportDamage = false;
    bool m_damageReported = false;
    std::map<int, PidDamage> m_damage;
    std::map<int, int64_t> m_damagePts;  // the last PES time of each such track, for where the damage starts
    // Bytes that are no TS packet, passed over to find the next sync byte (a part of the file overwritten with zeros or
    // lost), and the bytes of a packet the file ends inside (a file cut off): said at the end with the other damage.
    int64_t m_noPacketBytes = 0;
    size_t m_noPacketFile = SIZE_MAX;  // the file of a join the first of them are in
    int m_endInsidePacket = 0;
    size_t m_endInsideFile = 0;  // the file of a join m_endInsidePacket is of
    void noteDamage(const TSPacket* tsPacket, int pid);
    void reportDamage();

    static bool isVideoPID(StreamType streamType);
    bool checkForRealM2ts(const uint8_t* buffer, const uint8_t* end, bool named192) const;
};

// The length of a TS or M2TS file in 90 kHz ticks, from the clock at its start and at its end
int64_t getTSDuration(const char* fileName);

#endif
