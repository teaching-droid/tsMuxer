// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef SIMPLE_PACKETIZER_READER_H_
#define SIMPLE_PACKETIZER_READER_H_

#include <algorithm>
#include <deque>

#include "abstractStreamReader.h"
#include "avCodecs.h"
#include "avPacket.h"
#include "tsPacket.h"

class SimplePacketizerReader : public AbstractStreamReader
{
   public:
    SimplePacketizerReader();
    ~SimplePacketizerReader() override = default;

    int readPacket(MediaPacket& avPacket) override;
    int flushPacket(MediaPacket& avPacket) override;
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;
    int64_t getProcessedSize() override;

    /// Bytes read for this track that could not be parsed as its codec and were thrown away,
    /// counted only AFTER the first frame was found. What is skipped BEFORE that first frame is
    /// deliberately not counted: a stream that begins part way through a frame legitimately loses
    /// the leading fragment, and every source that starts mid frame would otherwise be reported as
    /// lossy. Measured on 48 correct sources, all of which return 0 here, and on 32 streams cut at
    /// a random byte pair, which return 0 here and account for their whole skip before the sync.
    ///
    /// A JOIN SHARES ONE READER, so the exemption covers the first part only. A LATER part that
    /// begins part way through a frame IS counted, and that is deliberate: the fragment at the
    /// seam really is dropped, and parts that do not line up are worth saying so about. Measured
    /// at 16,494 bytes of 6,449,476 for a deliberately misaligned pair, and at zero for a joined
    /// pair taken off a disc, where every part starts on a frame.
    /// The bytes inside the chain of tags that ends the data (trailingTagBytes) are left out: see bytesInTrailingTags.
    [[nodiscard]] int64_t getLostSize() const;

    /// Bytes handed to this reader for this track, counted where they arrive rather than where
    /// they are consumed. This is the denominator the loss report needs: "of the N read". It is
    /// NOT getProcessedSize(), which counts what got through and therefore omits anything skipped
    /// on purpose, a trailing tag above all.
    [[nodiscard]] int64_t getReadSize() const { return m_readBytes; }
    virtual CheckStreamRez checkStream(uint8_t* buffer, int len, ContainerType containerType, int containerDataType,
                                       int containerStreamIndex);

    /// Detection with the details: runs checkStream(), then extracts codec-specific
    /// properties (channels, sample rate, resolution, etc.) into a
    /// StreamDiscoveryData struct.  Subclasses override fillDiscoveryData()
    /// to add codec-specific fields.
    StreamDiscoveryData probeStream(uint8_t* buffer, int len, ContainerType containerType, int containerDataType,
                                    int containerStreamIndex);

    void onJoinedFileStart() override { m_joinSeen = true; }
    // a later file of a join of transport streams or Matroska files begins at this byte of the data given
    void addJoinStart(const int64_t atByte) override { m_joinBytes.push_back(atByte); }
    virtual int getFreq() = 0;
    // The length of one frame in the internal clock, as far as the stream read so far tells: the step the frame
    // times go by. 0 where it is not known yet.
    double frameDurationInternal() { return getFrameDuration(); }
    virtual int getAltFreq() { return getFreq(); }
    // The sample rate of a core that the stream carries under a part at a higher rate, for the sample rate code of
    // the playlist and the clip information: a DTS core under DTS-HD, an AC-3 core merged under TrueHD. 0 when there
    // is none, or when getFreq() is already the core's rate. getFreq() stays the rate the frames are timed by.
    virtual int getCoreFreq() { return 0; }
    virtual uint8_t getChannels() = 0;
    void setStretch(const double value) { m_stretch = value; }
    void addTimeGap(int64_t atNs, int64_t gapNs) override;
    // A gap at the very start of the track (a cut part's sound that begins after PES left out,
    // TSDemuxer::demuxOnePacket), in ns, once applied: a demux writes it into the name of the file (SingleFileMuxer)
    [[nodiscard]] virtual int64_t startGapNs() const { return m_startGapNs; }
    // The same for the TrueHD alone of a track that carries an AC-3 core
    [[nodiscard]] virtual int64_t losslessStartGapNs() const { return startGapNs(); }
    void addTimeJump(int64_t atByte, int64_t toNs, int64_t atNs, int64_t gapNs) override;
    void setMPLSInfo(const std::vector<MPLSPlayItem>& mplsInfo) { m_mplsInfo = mplsInfo; }

    // split point can be on any frame
    virtual bool isIFrame(MediaPacket* packet) { return true; }

    /// Maximum frame size (bytes) that readPacket will accept.
    /// Override for codecs whose frames can exceed MAX_AV_PACKET_SIZE (e.g. FLAC).
    virtual int getMaxFrameSize() { return MAX_AV_PACKET_SIZE; }

   protected:
    virtual int getHeaderLen() = 0;  // return fixed frame header size at bytes
    virtual int decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes,
                            int& skipBeforeBytes) = 0;  // decode frame parameters. bitrate, channels for audio e.t.c
    virtual uint8_t* findFrame(uint8_t* buff, uint8_t* end) = 0;  // find forawrd nearest frame
    // ** THE LENGTH A FRAME HAS WHEN IT IS WHOLE, FROM ITS HEADER ALONE. ** decodeFrame cannot say whether the LAST
    // frame of a file is all there: most readers look a few bytes past a frame for the next one, and at the end of
    // the data there is none, so a whole last frame and one the end of the file cut off can both answer
    // NOT_ENOUGH_BUFFER. This reads only the header of the frame that begins at p, and nothing behind the frame:
    //   > 0                the length the header gives. More than end - p: the end of the file cut the frame off.
    //   NOT_ENOUGH_BUFFER  p holds the start of a header of this codec, and the header itself is cut off.
    //   0                  this reader cannot tell, or p holds no header of it. This is the default, and a reader
    //                      that gives 0 keeps the behaviour it had before the question was asked.
    // checkStream counts a whole last frame with it, and flushPacket leaves out a cut one.
    virtual int wholeFrameSizeAt(const uint8_t* p, const uint8_t* end) { return 0; }
    virtual double getFrameDuration() = 0;  // frame duration at nano seconds
    // A frame handed over may be changed here, after it is counted as read: data and size may point elsewhere until
    // the next packet is read (AACStreamReader puts its program config element in)
    virtual void adjustFrame(MediaPacket& avPacket) {}
    virtual const std::string getStreamInfo() = 0;
    // The description at the first frame of a mux, which is at frame with the read data behind it up to end. A reader
    // whose description needs more than that frame reads ahead in it; the others give getStreamInfo().
    virtual std::string getStreamInfoAt(const uint8_t* frame, const uint8_t* end) { return getStreamInfo(); }
    virtual void setTestMode(bool value) {}
    // Whether the frame just read lies past the end of its clip at a seamless join of a playlist and is left out. The
    // demuxer leaves out such frames (TSDemuxer::keepJoinSound), but where it cannot tell them apart: the AC-3 core
    // alone of a TrueHD track (AC3StreamReader).
    virtual bool overlapsJoin() { return false; }

    /// Called by probeStream() after a successful checkStream() to let each
    /// codec fill codec-specific fields in the discovery data.  Override in
    /// subclasses.  The base implementation fills sampleRate and channels.
    virtual void fillDiscoveryData(StreamDiscoveryData& data);

    virtual bool needSkipFrame(MediaPacket& packet) { return false; }

    // The end of the source cut the last frame off: its bytes are left out with a warning, and counted as read. named:
    // the stream is named as the last frame sent named it, where the cut frame was found by a search behind junk.
    void leaveOutCutFrame(int64_t bytes, bool named = false);
    // The frame held at the end of the data is one decodeFrame refuses: it is said (not again where the sync was lost
    // before it) and left out as a bad frame, its bytes counted as read, and as lost once a frame was found. behind:
    // the bytes of the data behind it, left out already; its lost run ends in front of them.
    void leaveOutBadLastFrame(int64_t behind);
    // The frame a search found in the data held at the end, after the sync was lost: where it is a whole frame
    // decodeFrame refuses, it is left out as leaveOutBadLastFrame leaves one out, and the bytes held in front of it
    // are billed as the search bills them in front of a frame. False, and nothing done, otherwise.
    bool leaveOutBadFrameFound(uint8_t* frame);
    // The same where that frame is cut off by the end of the data (for AAC and MPEG audio only with its header whole):
    // the bytes in front of it are billed so, and the frame is left out as a cut last frame. False, and nothing done,
    // otherwise, and for a frame that begins inside the chain of tags ending the data (both).
    bool leaveOutCutFrameFound(uint8_t* frame);
    // The bytes held in front of frame, billed as the search bills the bytes in front of a frame it finds
    void billHeldInFront(uint8_t* frame);
    // frame, in the data held at the end, begins inside the chain of tags that ends the data
    [[nodiscard]] bool inEndTags(const uint8_t* frame) const;
    // The bytes of the chain of tags ending the data that lie in the data held at the end
    [[nodiscard]] int64_t endTagBytes() const;
    // Where the data from..end ends in front of the chain of tags ending the source; end where it does not reach the
    // end of the source, or no such chain is held
    [[nodiscard]] uint8_t* beforeEndTags(uint8_t* from, uint8_t* end) const;
    // The same at the end of the data given so far, more to come or not, and before the last block also where the end
    // of that data cuts a chain of tags that begins in it; end where end is not where that data ends
    [[nodiscard]] uint8_t* beforeTagsGiven(uint8_t* from, uint8_t* end) const;
    // The chain of tags ending the source taken off the data of the last block, as a file source cuts it off
    void cutEndTags();
    // The length of the frame that begins at p, where its header is whole and good; 0 where none begins there, or
    // where the reader cannot tell; -1 where it cannot tell yet, and nothing is to wait. beforeTagsGiven walks the
    // frames by it and looks for a chain of tags behind them.
    [[nodiscard]] virtual int64_t unitLength(const uint8_t* p, const uint8_t* end) const;
    // A walk over the frames by unitLength begins (what the reader learnt on an earlier walk is let go)
    virtual void unitWalkStart() const {}
    // Where a chain of tags begins behind the frames from "from" on that end cuts, nullptr where none does
    [[nodiscard]] uint8_t* chainCutBehindUnits(uint8_t* from, uint8_t* end) const;

    // The transport stream that carries the track declares it as this reader's codec by its stream type, as checkStream
    // has it in m_containerType and m_containerDataType. checkStream then asks less of a chain behind damage. False,
    // the default, for any other source and any stream type that names no codec, as 0x06 private data.
    [[nodiscard]] virtual bool declaredByContainer() const { return false; }

    // ** THE STATE A CHAIN OF FRAMES LEAVES IN THE READER, CLEARED. ** checkStream decodes frames in test mode, and a
    // reader keeps what they say: TrueHD behind an AC-3 frame, a DTS-HD extension substream, the Atmos and DTS:X
    // counters, the rate and the channels. A chain that broke on damage must not hand that to the next one. This puts
    // the codec state back to what a new reader has, and keeps the settings (down-to-ac3, down-to-dts, test mode).
    // The default does nothing: a reader that keeps no such state needs nothing cleared.
    virtual void resetDecodeState() {}

    // What a good frame must keep from the one before it for goodFramesAnywhere to count it: by default its sample
    // rate and channels. DTS adds the length of its core frame and its samples a frame, as it has no CRC.
    virtual uint64_t frameLayoutKey() { return static_cast<uint64_t>(getFreq()) << 8 | getChannels(); }

    // Whether decodeFrame proves a frame good on its own, so that goodFramesAnywhere may count it where it stands:
    // AC-3 and E-AC-3 by the CRC over the whole frame, DTS by its 32 bit sync, a header it checks and a frame that
    // does not run into the next one. False, the default, for a codec whose frames prove nothing alone: an ADTS
    // header is 12 bits of sync and a length, and five of them in a row of one layout turned up in PCM in a track
    // declared as AAC, which was then listed as AAC, 96 kHz, 8 channels.
    [[nodiscard]] virtual bool frameProvesItself() const { return false; }

   private:
    uint8_t* frameChainBreak(uint8_t* from, uint8_t* end, int needFrames, bool firstChain, const uint8_t* lastStart);
    bool goodFramesAnywhere(uint8_t* buffer, uint8_t* end);

   protected:
    // uint8_t* m_tmpBuffer;
    double m_stretch;
    std::vector<uint8_t> m_tmpBuffer;
    int64_t m_processedBytes;
    int64_t m_lostBytes;
    int64_t m_readBytes;  // see getReadSize(), summed in setBuffer
    bool m_everSynced;    // a frame of this codec has been found at least once
    const CodecInfo* m_sentCodec = nullptr;  // getCodecInfo() as the last frame sent left it
    // Past the last byte of a metadata tag run that the recogniser WALKED AND VERIFIED at the
    // current search position, or the position itself when there is none. A frame search may
    // disbelieve a sync below this and nowhere else. See oneTagCeiling for why.
    const uint8_t* m_tagCeilingEnd;
    bool m_lastBlock = false;  // the block being read is the last of the stream
    // checkStream: the first frame of the chain of frames it accepted, inside the data it was given; null where it
    // accepted none (a track taken on good frames found anywhere). Valid only until checkStream returns.
    const uint8_t* m_acceptedChainStart = nullptr;
    // Bytes abandoned with no frame found, held back rather than counted as lost until a frame IS
    // found again. TRAILING DATA IS, BY DEFINITION, DATA AFTER WHICH NO FRAME EVER FOLLOWS, so a
    // gap that is never closed was the tail and a gap that is closed was a real hole. An
    // identifier tag at the end of an audio file is the ordinary case and must not be reported as
    // loss.
    //
    // This deliberately does NOT use the end of stream flag the demuxer passes to setBuffer. That
    // flag is set on the read AFTER the data runs out, so the tail has already been discarded by
    // the time it turns true, which was measured: gating on it changed nothing at all.
    int64_t m_pendingLost;

    // Bytes recognised as a metadata tag while m_curPos was still standing on them, waiting to
    // cancel the loss they will later be charged as. Never used to move the read position: the
    // frame search does all the stepping over, exactly as it did before any of this existed.
    int64_t m_tagCredit;
    const uint8_t* m_tagProbePos;  // so one chain is not credited twice while the position is held

   public:
    [[nodiscard]] int64_t getDeliveredFrames() const override { return static_cast<int64_t>(m_frameNum); }

   protected:
    uint64_t m_frameNum;
    int m_firstFreq = 0;  // the sample rate of the first frame, for the warning of a later one (readPacket)
    bool m_laterFreqSaid = false;
    bool m_joinSeen = false;  // onJoinedFileStart: a later file of a join has begun, whose rate may differ
    std::vector<int64_t> m_joinBytes;  // addJoinStart: where later files begin, not reached yet
    // The warning that a later file of a join has another sample rate than the first, once (readPacket, and
    // AC3StreamReader::readPacketTHD for the rate of its TrueHD)
    void sayLaterFreq(int firstFreq, int freq, int64_t pts);
    bool m_needSync;
    double m_curPts;
    std::vector<std::pair<int64_t, int64_t>> m_timeGaps;  // addTimeGap, in the order they come
    int64_t m_startGapNs = 0;                             // see startGapNs
    void applyTimeGaps();
    struct Jump
    {
        int64_t atByte;
        int64_t toNs;
        int64_t atNs;  // for a PES mark (gapNs AbstractDemuxer::PES_MARK): PES_MARK_HOLE or PES_MARK_NEW_CLOCK, and
                       // PES_MARK_VIDEO, PES_MARK_CUT_COUNTED, PES_MARK_PICTURE_LOSS (with the picture's PID and count)
        int64_t gapNs;
    };
    std::deque<Jump> m_timeJumps;  // addTimeJump, in the order they come
    void applyTimeJumps();
    // The PES marks (applyTimeJumps): how far the PES times stand from the counted times at the last measure (the PES
    // times need not count from the reader's first frame, and may wander against the frames), the lost bytes at the
    // last mark taken (padding not counted), and where the last frame handed on ends in the data given
    double m_markBase = 0.0;
    bool m_markBaseSet = false;
    int64_t m_lostAtMark = 0;
    int64_t m_lastFrameEnd = -1;
    bool m_rebasePending = false;  // a measure from scratch waits for the first frame of a PES
    bool m_holePending = false;    // so does a hole the demuxer saw (PES_MARK_HOLE)
    // packets of the picture went missing before a PES of the track (PES_MARK_PICTURE_LOSS): waits as a hole does,
    // with the picture's PID and the range of its count of packets missing the sign stands for (PES_MARK_PICTURE_PID,
    // PES_MARK_PICTURE_COUNT: from the count at the mark before, to the count at the sign), and the picture's PID and
    // count at the last mark; m_markBase of the last MARK_RECENT measures of the clock, the newest last, and the
    // highest of them (butLast: but the newest, where there are two or more: a step of the PES times can be at that
    // mark)
    bool m_pictureLossPending = false;
    int m_signPid = -1;
    int64_t m_signFrom = 0;
    int64_t m_signCount = 0;
    int m_markPicturePid = -1;
    int64_t m_markPictureCount = 0;
    static constexpr size_t MARK_RECENT = 32;
    std::deque<double> m_markRecent;
    void noteMeasure();
    [[nodiscard]] double markTop(bool butLast) const;
    // a loss waits for the next PES to confirm it (applyPesMark): the time of the PES after the loss and the count
    // there
    bool m_movePending = false;
    bool m_pendingMissing = false;
    // the loss is one of the picture's packets, not seen in the track itself; the count there; which losses of the
    // picture (its PID and the range of its count); whether the PES after the one the step is taken at agrees with
    // it; and how the recent losses of the picture ended (notePictureLossEnd), each at its own time or not, its move,
    // the time of the pictures lost, and which losses (the PID and the range of the count). Such a loss moves the
    // clock only where the picture goes on at its own time after the losses in its range, and only by about as much
    // as the picture lost there (PICTURE_MOVE_OFF)
    bool m_pendingPicture = false;
    double m_pendingLossCur = 0.0;
    int m_pendingPicturePid = -1;
    int64_t m_pendingPictureFrom = 0;
    int64_t m_pendingPictureCount = 0;
    bool m_pendingAgreed = false;
    double m_pendingAlt[2] = {0.0, 0.0};  // the two last measures there
    bool m_pictureFollowed = false;       // the job reads that picture (notePictureFollowed)
    struct PictureOutcome
    {
        bool onTime;
        double move;
        double lostTime;
        int pid;
        int64_t fromCount;  // the losses between these counts
        int64_t toCount;
        std::vector<ClosedAt> closed;  // the pauses closed there: a step of the sound as long is none it goes on after
        std::vector<int64_t> times;    // of lostTime, that of each loss, where they are told
        double at;                     // the time of the sound when it was told
    };
    // in the order told; at PICTURE_OUTCOMES the two newest are merged (notePictureLossEnd): none is dropped that a
    // range still open needs
    std::deque<PictureOutcome> m_pictureOutcomes;
    // the pauses of the outcomes no longer in that list which the PES times of this sound have not passed yet: the
    // sound can lie later in the file than the picture, behind the next loss of it
    struct ClosedEarlier
    {
        int pid;
        ClosedAt pause;
        double at;  // how far this sound was then
    };
    std::deque<ClosedEarlier> m_closedEarlier;
    void keepClosed(const PictureOutcome& outcome);
    [[nodiscard]] bool asLongAs(double step, int64_t pause) const;
    static constexpr size_t PICTURE_OUTCOMES = 16;
    static constexpr double PICTURE_MOVE_OFF = 0.25 * INTERNAL_PTS_FREQ;
    bool m_pendingVideo = false;  // a PES of the picture came since the loss
    double m_pendingTo = 0.0;
    double m_pendingCur = 0.0;
    // where the PES times stood before each later loss of the picture that raised the step while it waited
    struct Stand
    {
        double to;
        double cur;
    };
    static constexpr size_t STANDS = 16;
    std::vector<Stand> m_pendingStands;
    double m_measuredTo[2] = {0.0, 0.0};  // the PES times of the last measure of the clock and of the one before
    double m_pendingSince = 0.0;          // that of the one before the step
    void applyPesMark(double to, bool newClock, bool hole, bool video, bool pictureLoss, bool firstOfPes);
    [[nodiscard]] bool movableStep(double step) const;  // more than half a frame, up to 10 s
    // the outcomes of the losses of the picture the sound waits for are in; the step it moves by then (-1: none)
    [[nodiscard]] bool pictureOutcomeIn() const;
    // a step that waits for how a loss of the picture ended when the sound itself loses data after it (applyPesMark):
    // its values as those of the pending step above, and the measure before it
    struct WaitingStep
    {
        double to;
        double cur;
        double lossCur;
        double base;
        double alt[2];
        int pid;
        int64_t from;
        int64_t count;
        std::vector<Stand> stands;
        double since;
    };
    WaitingStep m_earlierStep = {};
    bool m_earlierWaits = false;
    void keepWaitingStep();
    void settleEarlierStep();
    double pictureStep();
    void moveClock(double ahead);  // the sound goes on at its own time, ahead later
    double m_markGap = 0.0;        // the moves of the clock not yet asked for (takeMarkGap)
    double m_lastMarkCur = 0.0;    // how far this sound was at the last PES mark
    double m_pesLen[2] = {0.0, 0.0};  // the sound counted between the last PES marks, the newest first

   public:
    // The job reads the picture this track's PES marks are set against (AbstractDemuxer::pictureTrackOf); a loss of
    // it ended: onTime, the picture goes on at its own time after it, moved by move (internal ticks; 0: it was at its
    // time already); lostTime, the time of the pictures lost there (internal ticks, -1: not known); which losses: the
    // picture's PID and its count of packets missing before them and after them (MPEGStreamReader::takeLossOutcome)
    void notePictureFollowed() { m_pictureFollowed = true; }
    // closed: the pauses the picture closed there with the sound (MPEGStreamReader::LOSS_MARK_CLOSED); times: the time
    // of the pictures lost at each of those losses
    void notePictureLossEnd(bool onTime, int64_t move, int64_t lostTime, int pid, int64_t fromCount, int64_t lostCount,
                            const std::vector<ClosedAt>& closed, const std::vector<int64_t>& times);
    int64_t takeMarkGap() override
    {
        const auto gap = static_cast<int64_t>(m_markGap * m_stretch);
        m_markGap = 0.0;
        return gap;
    }

   protected:
    double m_halfFrameLen;

    int m_containerDataType;
    int m_containerStreamIndex;
    std::vector<MPLSPlayItem> m_mplsInfo;

   public:
    // For the end of the job, beside getLostSize: what the frames found carry (with what a frame skips), what the tags
    // recognised hold, and how often the sample rate or the channels were others where the stream was found again.
    // The loss leaves out on purpose what comes before the first frame and after the last; other audio read as this
    // codec is mostly that, with a frame or two found by chance. Its frames, found one by one, each say another rate.
    // The frames found inside the chain of tags ending the data are left out: see bytesInTrailingTags
    [[nodiscard]] int64_t getFrameBytes() const;
    // With the tags at the very end of the data (trailingTagBytes), which no frame search ever stands on
    [[nodiscard]] int64_t getTagBytes() const;
    [[nodiscard]] int64_t getSyncChanges() const { return m_syncChanges; }
    // The padding the frame search stepped over, runs of zeros or 0xFF of PAD_RUN_MIN bytes or more (countPadding)
    [[nodiscard]] int64_t getPadBytes() const { return m_padBytes; }
    // The part of getLostSize that is such padding (m_lostPadBytes), at most all of it
    [[nodiscard]] int64_t getLostPadBytes() const { return (std::min)(m_lostPadBytes, getLostSize()); }
    // The part of getLostSize that is frames left out at the end (m_lostFrameBytes), at most all of it but the padding.
    // Their bytes inside the chain of tags ending the data are not in getLostSize, so they are not in it either.
    [[nodiscard]] int64_t getLostFrameBytes() const
    {
        const int64_t outside = m_lostFrameBytes - bytesInTrailingTags(m_lostFrameRuns);
        return (std::max)(int64_t{0}, (std::min)(outside, getLostSize() - getLostPadBytes()));
    }
    // Where the lost bytes lie in the data of the track, as byte ranges from and to: for the report (--report)
    [[nodiscard]] std::vector<std::pair<int64_t, int64_t>> getLostRanges() const
    {
        std::vector<std::pair<int64_t, int64_t>> ranges;
        for (const ByteRun& r : m_lostRuns) ranges.emplace_back(r.from, r.to);
        return ranges;
    }

    // ** THE TAGS AT THE END OF A FILE ARE CUT OFF BEFORE ANY READER SEES THEM. ** Counting the end chain from the
    // last bytes that arrived (trailingTagBytes) comes when the frames in front of it have gone out, and two codecs
    // are hurt by its bytes before that: the AAC frame search finds false ADTS frames in a cover picture of random
    // bytes, which went into the output at other sample rates (a demux of 38,852 bytes came out at 90,486), and a FLAC
    // frame ends where the next one begins, so any tag at the end went into the last frame. A raw file's size is
    // known, so its chain is read once when it is opened, from its last bytes (FileReaderData::openStream), and the
    // file is read up to where the chain begins, as the part of a clip a play item plays is read. Each file of a join
    // has its own. A track of a container is not cut: its packets end where the container says.
    enum class EndTagKind
    {
        id3v1,
        ape,
        lyrics3v2,
        lyrics3v1,
        id3v2
    };
    static int64_t oneTagBeforeEnd(const uint8_t* e, int64_t held, int64_t before, EndTagKind* kind = nullptr);
    // The bytes of the chain of tags at the end of an open file: the walk of the data's tail, with a check of where
    // each tag begins that the tail cannot make: an APE tag's items fill its size exactly and its header is there when
    // the footer says so, a Lyrics3 v2 tag begins with "LYRICSBEGIN", an ID3v2 tag with its header. A footer that
    // fails ends the chain there, and its bytes are read as before. Where the file is read next is not kept.
    static int64_t tagChainAtFileEnd(const File& file);
    // The codecs whose raw files are cut so: the audio of this reader that a file holds as frames one after another.
    // LPCM is not: a WAV file says itself where its sound ends.
    static bool cutsEndTags(int codecID);

   protected:
    int64_t m_frameBytes = 0;
    int64_t m_tagBytes = 0;
    // For a reader that drops bytes by a search of its own (the AC-3 half of a TrueHD track, TrueHDAC3MergeReader):
    // the runs of padding in [from, to), which it counts as lost, are counted as padding, and as lost padding
    void countLostPadding(const uint8_t* from, const uint8_t* to);

   private:
    int64_t m_syncChanges = 0;
    int m_syncFreq = 0;  // the rate and channels at the sync before
    int m_syncChannels = 0;
    // ** PADDING IS NOT ANOTHER CODEC. ** The frames-under-half rule counted every byte that was not a frame or a tag
    // as data of some other codec, and zeros are no codec: real AAC behind 2 MiB of zeros, or AC-3, MP3 and DTS
    // followed by zeros of twice their size, were muxed whole and then ended with that error. The same held for 0xFF,
    // the fill of erased flash memory, which the frame search steps over as it does zeros (the same output). Runs of
    // either that the search steps over are counted here and left aside as the tags are. A short run is not padding
    // but data (PCM a little above silence has a zero byte in every other place), and a file of nothing but padding
    // has no frames at all, which the rule for empty tracks refuses.
    static constexpr int64_t PAD_RUN_MIN = 64;
    int64_t m_padBytes = 0;
    // ** AND PADDING THAT WAS BILLED AS LOST IS NOT ANOTHER CODEC EITHER. ** The rule that more than half of the
    // data lost is another codec counted the same runs: an AC-3 file with 30 % of its 2048-byte sectors zeroed (as a
    // rescue copy fills sectors it cannot read) lost its zeros through the "bad frame ... Resync" path and was refused
    // as the wrong codec, where 2.20.0 muxed it with the loss warning. The part of the lost bytes that is such runs is
    // kept here, beside the loss, which still reports it; held runs are promoted with the held loss.
    int64_t m_lostPadBytes = 0;
    int64_t m_pendingPad = 0;
    // ** A DAMAGED LAST FRAME IS NOT ANOTHER CODEC EITHER. ** The bytes of the frames left out at the end of the data
    // (leaveOutBadLastFrame), their padding aside: each is whole by a header of this codec, so it speaks for the codec
    // and not against it. They are part of the loss, which still reports them.
    int64_t m_lostFrameBytes = 0;
    // Counts the runs in [from, to) into m_padBytes and returns how many bytes of them it counted
    int64_t countPadding(const uint8_t* from, const uint8_t* to);
    // ** A TAG AT THE END IS FOUND FROM THE END. ** An APE tag that has only a footer (APEv1 always, APEv2 as Monkey's
    // Audio writes it) begins with its items, so nothing marks its start for the forward reading: note 117 left it a
    // stated limit, the bytes are held and never counted as lost. The frames-under-half rule then counted them as audio
    // that is not frames, and an MP3 of 320 KB with a 1.5 MB cover in such a tag was refused, where 2.20.0 muxed it
    // whole. The last bytes that arrived are kept so the chain of tags ending the data (ID3v1, APE footer, Lyrics3) can
    // be read backwards from its footers, as their formats are meant to be read, for that rule alone. The chain of a
    // raw file is cut off before it arrives (tagChainAtFileEnd); what is left for this is data of no known size, such
    // as a pipe, and a tag whose start fails the checks there.
    [[nodiscard]] int64_t trailingTagBytes() const;
    static constexpr size_t TAIL_KEEP = 16384 + 256;  // Lyrics3 v1's search bound, and ID3v1 and the footers
    std::vector<uint8_t> m_tail;                      // the last bytes given to setBuffer, TAIL_KEEP up to twice that
    // What beforeTagsGiven read on the data given (m_buffer up to m_bufEnd, with m_readBytes read): the chain of tags
    // that ends it, and where the search for a chain that its end cuts began and what it found (nullptr: none)
    mutable const uint8_t* m_givenBuffer = nullptr;
    mutable const uint8_t* m_givenEnd = nullptr;
    mutable int64_t m_givenRead = -1;
    mutable int64_t m_givenChain = 0;
    mutable const uint8_t* m_cutFrom = nullptr;
    mutable uint8_t* m_cutAt = nullptr;
    // The stream offsets of the last tag chain credited going forward, so a tag credited there is not counted twice
    int64_t m_creditFrom = 0;
    int64_t m_creditTo = 0;
    // ** A TAG FOUND FROM THE END WAS STILL LOST DATA. ** The bytes the frame search steps over inside such a tag are
    // billed as lost when a false sync in them fails to decode, or when a false frame is found behind them, and a
    // picture of random bytes holds several: an AC-3 file of 97 KB with a 300 KB cover in an APE tag that has only a
    // footer was said to have lost 259,682 bytes, although its sound was byte for byte the one without the tag, and
    // the rule that more than half of a track lost is another codec (checkEmptyTracks) refused it. Where the bytes
    // billed lie in the stream is kept, so those inside the end chain are taken back out of the count at the end, as
    // the frames-under-half rule takes the chain out of what is not frames. Runs that join up are one entry.
    // The same holds for the false frames found in such a tag. The rule took the tag out of the bytes read but
    // counted its false frames as frames, so with the loss taken out, MP2 of 40 KB with that tag, named A_AAC,
    // passed on the tag's frames alone.
    struct ByteRun
    {
        int64_t from;
        int64_t to;
    };
    std::vector<ByteRun> m_lostRuns;     // billed to m_lostBytes
    std::vector<ByteRun> m_pendingRuns;  // held in m_pendingLost, moved to m_lostRuns when it is promoted
    std::vector<ByteRun> m_frameRuns;    // counted in m_frameBytes
    // The runs of m_lostFrameBytes (in m_lostRuns as well), so that its bytes inside the end chain are taken out once
    std::vector<ByteRun> m_lostFrameRuns;
    // At most this many runs are kept: the oldest are let go, as an end chain reaches back that far only on a
    // stream that is mostly damage, where the counts then stay as they were before
    static constexpr size_t MAX_BYTE_RUNS = 4096;
    // amount bytes, the last of the region that ends at regionEnd in the buffer, or at the stream offset end
    void noteRun(std::vector<ByteRun>& runs, const uint8_t* regionEnd, int64_t amount) const;
    static void addRun(std::vector<ByteRun>& runs, int64_t end, int64_t amount);
    [[nodiscard]] int64_t bytesInTrailingTags(const std::vector<ByteRun>& runs) const;
};

#endif
