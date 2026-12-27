// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MPEG_STREAM_READER_H_
#define MPEG_STREAM_READER_H_

#include <algorithm>
#include <cstddef>
#include <functional>
#include <initializer_list>

#include "abstractStreamReader.h"
#include "limits.h"
#include "streamDiscoveryData.h"
#include "streamReport.h"
#include "vod_common.h"

// The buffer a video reader collects its input in starts at TMP_BUFFER_SIZE and grows, up to MAX_TMP_BUFFER_SIZE, when
// one picture with what comes after it does not fit (setBuffer). A fixed 8 MiB lost every picture larger than that: an
// 8K picture coded without loss is about 42 MiB. The limit is above an 8K 4:4:4 picture of 16 bits before coding.
static constexpr int TMP_BUFFER_SIZE = 1024 * 1024 * 8;
static constexpr int64_t MAX_TMP_BUFFER_SIZE = 256ll * 1024 * 1024;

class MPEGStreamReader : public AbstractStreamReader
{
   public:
    MPEGStreamReader()
    {
        m_tmpBufferLen = 0;
        setFPS(0);
        m_eof = false;
        m_lastDecodeOffset = LONG_MAX;
        m_tmpBuffer = new uint8_t[TMP_BUFFER_SIZE];
        m_tmpBufferSize = TMP_BUFFER_SIZE;
        m_lastDecodedPos = nullptr;
        m_cachedMarker = nullptr;
        m_scanHighWater = nullptr;
        m_curPts = m_curDts = PTS_CONST_OFFSET;
        m_processedBytes = 0;
        m_totalFrameNum = 0;
        m_syncToStream = false;
        m_isFirstFpsWarn = true;
        m_shortStartCodes = true;
        m_pcrIncPerFrame = m_pcrIncPerField = 0;
        m_longCodesAllowed = true;
        m_removePulldown = false;
        m_pulldownWarnCnt = 1;
        m_testPulldownDts = 0;
        m_streamAR = m_ar = VideoAspectRatio::AR_KEEP_DEFAULT;
        m_spsPpsFound = false;
    }
    ~MPEGStreamReader() override
    {
        delete[] m_tmpBuffer;
        delete[] m_retiredBuffer;
    }
    void setFPS(const double fps)
    {
        m_fps = fps;
        if (fps > 0)
            m_pcrIncPerFrame = static_cast<int64_t>(static_cast<double>(INTERNAL_PTS_FREQ) / fps);
        else
            m_pcrIncPerFrame = 0;
        m_pcrIncPerField = m_pcrIncPerFrame / 2;
    }

    // The rate the container gives for the track, used where the meta line gives no fps=. Unlike fps=, it gives way
    // to the stream's own rate where the two differ by no more than a container can be off by (see updateFPS).
    void setContainerFPS(const double fps)
    {
        setFPS(fps);
        m_fpsFromContainer = true;
    }
    [[nodiscard]] bool rateFromContainer() const { return m_fpsFromContainer; }
    // Whether the source states that the container's rate is constant (METADemuxer rateIsConstant): asked once, and
    // only where a demux would write that rate into a stream that states none
    [[nodiscard]] bool containerRateConstant()
    {
        if (m_containerRateConstant < 0)
            m_containerRateConstant = m_rateConstantSource && m_rateConstantSource() ? 1 : 0;
        return m_containerRateConstant == 1;
    }
    void setRateConstantSource(std::function<bool()> source) { m_rateConstantSource = std::move(source); }

    // Where the rate comes from for a stream that names none, when no fps= and no container rate is given either: the
    // times of its packets in a transport stream. Asked only then, since it reads the file; without it, 25. It is told
    // whether the stream may code fields (see AbstractDemuxer::getTrackPacketFps).
    void setPacketFpsSource(std::function<double(bool fieldCoded)> source) { m_packetFpsSource = std::move(source); }
    // Of a playlist whose clips are cut to the parts played: whether the picture with this number (counted from 0, in
    // the order of decoding) begins a part. Its order count does not follow on from the pictures before it, which the
    // cut left out, so the count starts again from it as from an IDR picture.
    void setPartStartSource(std::function<bool(int64_t)> source) { m_partStartSource = std::move(source); }

    [[nodiscard]] double getFPS() const { return m_fps; }
    // The frame rate of the stream where fps= on the line changes the speed of the video to getFPS(); 0 where the
    // speed is not changed (see updateFPS)
    [[nodiscard]] double speedChangedFrom() const { return m_speedChangedFrom; }
    // For a probe (checkStream) whose data is all the stream holds: its last unit is whole, not cut off
    void setProbeHoldsAll() { m_eof = true; }
    [[nodiscard]] VideoAspectRatio getStreamAR() const
    {
        return m_ar != VideoAspectRatio::AR_KEEP_DEFAULT ? m_ar : m_streamAR;
    }
    void setAspectRatio(const VideoAspectRatio ar) { m_ar = ar; }
    // The aspect ratio the meta line gave (ar=), which comes before what the stream says
    [[nodiscard]] bool aspectRatioForced() const { return m_ar != VideoAspectRatio::AR_KEEP_DEFAULT; }
    // The shape of a pixel as the stream gives it (width / height), 0 where it gives none. getStreamAR is the nearest
    // of the few a Blu-ray disc can say; a Matroska output can say this one.
    [[nodiscard]] virtual double getSampleAspectRatio() const { return m_sampleAR; }
    // A later parameter set gave another pixel shape than the first (laterSampleAspectRatio: the first other one)
    [[nodiscard]] bool sampleAspectRatioChanged() const { return m_laterSampleAR >= 0; }
    [[nodiscard]] double laterSampleAspectRatio() const { return m_laterSampleAR; }
    int64_t getProcessedSize() override;
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;
    void onJoinedFileStart() override { m_joinPending = true; }
    void addJoinStart(const int64_t atByte) override { m_joinStarts.push_back(atByte); }
    // The PES times around a loss of the track's data (a PES mark whose atNs is one of the kinds below, plus
    // LOSS_MARK_DTS times the PES's presentation time less its decoding time in 90 kHz ticks; toNs the PES time on any
    // clock of the source, the same for all): the PES before the loss, the first after it, and the later ones up to
    // 10 s on. At the first key picture after the loss the reader measures how far its count stands from
    // the PES time against how it stood before the loss, and goes on at the PES time (lossMove).
    void addTimeJump(int64_t atByte, int64_t toNs, int64_t atNs, int64_t gapNs) override;
    static constexpr int64_t LOSS_MARK_BEFORE = 1;
    static constexpr int64_t LOSS_MARK_AFTER = 2;
    static constexpr int64_t LOSS_MARK_TIME = 3;
    static constexpr int64_t LOSS_MARK_UNTIMED = 4;  // added to the kind: the PES time is not to be trusted
    // added to the kind: the time is the decoding time of the picture, as the blocks of a Video for Windows track in
    // Matroska give it, and not its presentation time: the move is measured on the decoding times
    static constexpr int64_t LOSS_MARK_DECODE_TIME = 8;
    static constexpr int64_t LOSS_MARK_DTS = 16;
    // added to the kind of a mark before a loss: a step of the source's times that the sound keeps lies between the
    // marks before it and this one, and its time is less by that step. The count of the pictures can hold the step
    // already (the order count of the stream goes on over lost pictures), so the marks before it are the measure where
    // there is one.
    static constexpr int64_t LOSS_MARK_KEPT = INT64_C(1) << 30;
    // added to the mark after a loss and to the mark of the PES right before it, times the packets of the track
    // missing by the continuity counter so far there (of a transport stream): which loss it was, for the sound set
    // against the picture (takeLossOutcome)
    static constexpr int64_t LOSS_MARK_LOST = INT64_C(1) << 32;
    // Added to atNs of the marks of a clean hole of the source's picture times (PictureHoles: pictures left out, no
    // data lost): the picture goes on at the time of the source from the first picture after it, not from the next key
    // picture, where the step it then makes is no longer than setHoleBound allows. Added to the marks of an uneven
    // stretch of them instead: the reader keeps its count there, and says how far it stands from the source after it.
    // Above any count of LOSS_MARK_LOST.
    static constexpr int64_t LOSS_MARK_CLEAN = INT64_C(1) << 61;
    static constexpr int64_t LOSS_MARK_UNEVEN = INT64_C(1) << 60;
    // Added to atNs of the mark of each PES of H.264 in a join of files (with LOSS_MARK_DTS times its presentation time
    // less its decoding time): the first field of a later file not on the clock of the one before is shown that much
    // later against the last picture of the file before than their PES say (joinLeadAt)
    static constexpr int64_t LOSS_MARK_JOINED = INT64_C(1) << 59;
    // atNs of a mark that gives the step of the source's picture times around a hole or a loss, as the demuxer
    // measured it (PictureHoles): toNs is its length in ns (judgeMarkScale)
    static constexpr int64_t LOSS_MARK_STEP = INT64_C(1) << 62;
    // atNs of a mark where the clock of the stream goes on anew within one file (a discontinuity declared, or a jump of
    // the times of more than 10 s, as of two recordings put one after the other byte by byte): the marks after it are
    // on a clock of their own (otherClock). Two of the kinds above at once, which no other mark carries.
    static constexpr int64_t LOSS_MARK_CLOCK = LOSS_MARK_STEP | LOSS_MARK_JOINED;
    // atNs of a mark that says a pause of picture and sound beside a loss was closed before the picture at its byte
    // (LossPauses): the times of the marks from there on are without it. toNs: how long it was, in ns. Added: the time
    // of the source it ended at, in 90 kHz ticks (0: not known).
    static constexpr int64_t LOSS_MARK_CLOSED = LOSS_MARK_STEP | LOSS_MARK_UNEVEN;
    // atNs of a mark that says which step the time of the next mark, one with LOSS_MARK_KEPT, is less by: the picture
    // after the step is at its byte, toNs is the step's length in ns. One for each such step.
    static constexpr int64_t LOSS_MARK_KEPT_STEP = LOSS_MARK_STEP | LOSS_MARK_CLEAN;
    // The longest step from one picture to the next a kept hole may make, in internal ticks: 0.7 s, as a transport
    // stream allows between two picture times; a Matroska output sets a longer one
    void setHoleBound(const int64_t ticks) { m_holeBound = ticks; }
    // How far the picture's clock was moved on so, since asked last (the packet after it waits for the other streams)
    int64_t takeMarkGap() override
    {
        const int64_t moved = m_lossMoved;
        m_lossMoved = 0;
        return moved;
    }
    // How the last loss of the picture ended, taken out once asked for (METADemuxer, for the sound set against the
    // picture): 1 the picture goes on at its own time after it (moved, takeMarkGap, or at its time already), -1 it
    // keeps its count (no key picture within reach, or in a later file of a join), 0 none since asked. lostTime: how
    // long the pictures lost there played (the decoding times across each loss less the pictures read between), in
    // internal ticks, -1 where that cannot be told; which losses: the LOSS_MARK_LOST count before the first of them
    // (fromCount) and the highest count of their marks after them (lostCount); closed: the pauses closed there
    // (LOSS_MARK_CLOSED); times: of lostTime, that of each loss (the first ones of many).
    int takeLossOutcome(int64_t& lostTime, int64_t& fromCount, int64_t& lostCount, std::vector<ClosedAt>& closed,
                        std::vector<int64_t>& times)
    {
        const int outcome = m_lossOutcome;
        m_lossOutcome = 0;
        lostTime = m_outcomeLostTime;
        fromCount = m_outcomeFromCount;
        lostCount = m_outcomeLostCount;
        closed.swap(m_outcomeClosed);
        m_outcomeClosed.clear();
        times.swap(m_outcomeTimes);
        m_outcomeTimes.clear();
        return outcome;
    }
    int readPacket(MediaPacket& avPacket) override;
    int flushPacket(MediaPacket& avPacket) override;
    /*
     * Colour description from the bitstream, as the coded values of ISO/IEC 23091-4. Returns
     * false when the stream does not signal one. Matroska output writes these into the Colour
     * element; the Blu-ray path does not need them because a disc carries HDR differently.
     */
    [[nodiscard]] virtual bool getColourDesc(uint8_t& primaries, uint8_t& transfer, uint8_t& matrix) const
    {
        return false;
    }

    [[nodiscard]] virtual unsigned getStreamWidth() const = 0;
    [[nodiscard]] virtual unsigned getStreamHeight() const = 0;
    virtual bool getInterlaced() = 0;
    // How the stream says its pictures are coded, for the check of a disc's video (TSMuxer::warnDiscVideo). A value
    // the reader does not know is 0. level is the level times ten for H.264 and HEVC (41, 51), the level code of the
    // sequence extension for MPEG-2 and the level number for VC-1.
    struct VideoCoding
    {
        int profile = 0;
        int level = 0;
        int bitDepth = 0;
        int chroma = 0;            // chroma_format_idc: 0 4:0:0, 1 4:2:0, 2 4:2:2, 3 4:4:4
        bool constrained = false;  // H.264 constraint_set1_flag: a Baseline stream that a Main decoder decodes
    };
    [[nodiscard]] virtual VideoCoding getVideoCoding() const { return {}; }
    void setRemovePulldown(const bool value) { m_removePulldown = value; }
    // The rate was chosen by delPulldown, which has said so: the line that reports fps= changing the stream's rate
    // would report it a second time, as if fps= had been given.
    void setFpsAnnounced() { m_isFirstFpsWarn = false; }
    virtual int getFrameDepth() { return 1; }
    // The decoding time of the picture read last: m_curDts moved back by the depth of the B pyramid, and while a
    // deeper pyramid is caught up (deepenAfterOutput), a step after the time given before.
    int64_t pictureDts();

    /// Probe a buffer of elementary stream data and populate a
    /// StreamDiscoveryData struct with video-specific properties.
    /// Subclasses must implement checkStream() with their own signature;
    /// this helper fills common video fields after a successful check.
    virtual void fillVideoDiscoveryData(StreamDiscoveryData& data);

    virtual void onShiftBuffer(int offset);
    // The buffer was moved to a bigger one (setBuffer): every pointer kept into it moves by delta
    virtual void onMoveBuffer(std::ptrdiff_t delta) {}
    // A raw file read to its end: a reader that can tell from the end of the file whether its last picture is whole
    // says so when it is not. Once, after the last packet of the file.
    virtual void checkFileEnd(const std::string& fileName) {}

   protected:
    // the last bytes of the file, up to maxBytes; empty when it cannot be read
    static std::vector<uint8_t> readFileTail(const std::string& fileName, int64_t maxBytes);
    // the warning for a last picture the end of the file cuts, in rows of the given unit
    void reportPictureEnd(const struct PictureEnd& end, const char* unit);
    VideoAspectRatio m_ar;
    VideoAspectRatio m_streamAR;
    double m_sampleAR = 0;
    // The pixel shape of a new parameter set (0 where it gives none). The first one is kept as the stream's: a
    // Matroska track has one display size, and it was the shape of the last parameter set read before the header was
    // written, so a stream that changes its shape after a second was shown in the later shape from its start.
    void noteSampleAspectRatio(double sar);
    bool m_sampleARKnown = false;
    double m_laterSampleAR = -1;
    bool m_shortStartCodes;
    int64_t m_curPts;
    int64_t m_curDts;
    int64_t m_processedBytes;
    bool m_eof;
    double m_fps;
    bool m_fpsFromContainer = false;
    std::function<bool()> m_rateConstantSource;
    bool m_containerRateWritten = false;  // the rate of the container was written into the stream (updateFPS)
    int m_containerRateConstant = -1;     // m_rateConstantSource asked: 1 constant, 0 not; -1 not asked yet
    double m_speedChangedFrom = 0;        // speedChangedFrom()
    int64_t m_pcrIncPerFrame;
    int64_t m_pcrIncPerField;
    // What a scan says of the stream (streamReport.h): a reader that knows its pictures gives them as they begin,
    // and the bytes are counted here.
    StreamReport m_report;
    bool m_reportGiven = false;

   public:
    // The block is handed over when the mux ends (METADemuxer::readClose): by the mux, so that a mux which stops
    // before the end of its sources (--cut-end) has its block, and a reader that only measures a file has none.
    void giveStreamReport();
    [[nodiscard]] const StreamReport& streamReport() const { return m_report; }

   protected:
    const uint8_t* m_lastDecodedPos;
    // start-code scan cache for readPacket: m_cachedMarker points at the 01 byte of the
    // next start code ahead of m_curPos (nullptr = unknown); m_scanHighWater is the old
    // m_bufEnd a scan already covered without finding one. Both rebased like
    // m_lastDecodedPos in storeBufferRest. Without this, every readPacket call re-walked
    // the remaining NAL tail (quadratic for NALs above MAX_AV_PACKET_SIZE).
    uint8_t* m_cachedMarker;
    uint8_t* m_scanHighWater;
    // Where a later file of a join begins in the buffer, until the reader has looked at its first picture; rebased
    // like m_cachedMarker
    uint8_t* m_joinPos = nullptr;
    // whether a later file of a join begins in the data given after byte from and not after byte to
    [[nodiscard]] bool laterFileBetween(const int64_t from, const int64_t to) const
    {
        return std::any_of(m_laterFiles.begin(), m_laterFiles.end(),
                           [=](const int64_t start) { return start > from && start <= to; });
    }
    void dropLaterFiles(const int64_t to)
    {
        m_laterFiles.erase(
            std::remove_if(m_laterFiles.begin(), m_laterFiles.end(), [=](const int64_t start) { return start <= to; }),
            m_laterFiles.end());
    }
    std::vector<int64_t> m_laterFiles;  // the bytes of the data given where later files of a join begin
    bool m_joinPending = false;         // onJoinedFileStart: the next setBuffer begins a later file
    std::vector<int64_t> m_joinStarts;  // addJoinStart: the bytes of the data given where later files begin, in order
    int64_t m_bytesGiven = 0;           // the bytes given by setBuffer so far
    int m_totalFrameNum;
    // After a loss (addTimeJump). lossBefore: whether a loss lies before the picture whose first slice (or picture
    // header) is at byte atByte of the data given, so that the picture is not counted on from the pictures before it
    // where it begins a group. lossMove: once the picture's times are set (pts its presentation time), the move of the
    // clock to make there, in whole frames, 0 for none; a key picture after a loss is one that begins a group (an IDR,
    // I or IRAP picture). Once for each picture, in their order. dts: its decoding time as the reader counts it (before
    // the depth); dtsMove, where given: a move of the decoding times alone, in whole frames, where the presentation
    // time is right and the decoding times stand early (the order count bridged the loss, the pictures lost were not
    // counted). readAfter, where given for an anchor picture of a stream with B pictures: the pictures read after it up
    // to the next anchor picture, that one too; shownMove: a move of its presentation time alone, where the first
    // picture after a clean hole of the decoding times is one of them, in whole frames (anchorHoleMove)
    struct ReadAfter
    {
        int64_t byte;      // of the data given, where the picture begins
        int64_t dtsAfter;  // how far its decoding time stands after this one's in the count
    };
    [[nodiscard]] bool lossBefore(int64_t atByte) const;
    // whether one of the losses still ahead lies between the pictures at these two bytes
    [[nodiscard]] bool lossBetween(int64_t from, int64_t to) const;
    // how many pictures after the one read last the picture at atByte is shown, those lost between them counted, by the
    // times of the PES around the loss; 0 where no loss lies between them or the times are not known
    [[nodiscard]] int64_t shownStepsOverLoss(int64_t atByte) const;
    // the time shown from the picture at last, the last one before a loss still ahead, to the one at atByte, the first
    // one after it, by the PES of the two; earlier: the picture before last. INT64_MIN: not known
    [[nodiscard]] int64_t shownOverLoss(int64_t earlier, int64_t last, int64_t atByte) const;
    bool m_dtsTakenBack = false;  // whether the next lossMove can give a dtsMove below 0 (set by the H.264 reader)
    bool m_lossBridged = false;   // whether its picture was put at its own time after a long loss (set by that reader)
    int64_t lossMove(int64_t atByte, bool keyPicture, int64_t pts, int64_t dts, int64_t* dtsMove = nullptr,
                     const std::vector<ReadAfter>* readAfter = nullptr, int64_t* shownMove = nullptr);
    // The second field of a frame begins at atByte: a PES time of it is no time of a frame (once, in their order)
    void lossField(int64_t atByte);
    // The presentation time the picture read last is shown at: m_curPts, less the move of a clean hole where the
    // picture was read after the clock moved there but is shown before the hole (lossMove)
    [[nodiscard]] int64_t shownPts() const { return m_curPts - m_shownBack; }
    // the byte of the data given that pos in the buffer holds
    [[nodiscard]] int64_t byteOf(const uint8_t* pos) const { return m_bytesGiven - (m_bufEnd - pos); }

   private:
    struct KeptStep  // LOSS_MARK_KEPT_STEP
    {
        int64_t atByte;
        int64_t length;  // in internal ticks
    };
    std::vector<KeptStep> m_keptSteps;  // of the next mark
    struct LossMark
    {
        int64_t atByte;
        int64_t pts;  // in internal ticks
        int64_t kind;
        int64_t dts;
        int64_t lost;        // LOSS_MARK_LOST
        bool clean = false;  // LOSS_MARK_CLEAN
        bool kept = false;   // LOSS_MARK_KEPT
        std::vector<KeptStep> steps = {};
    };
    [[nodiscard]] int64_t keptInCount(const LossMark& mark, int64_t atByte) const;
    // (-1: not told)
    static int64_t keptOf(const LossMark& mark)
    {
        int64_t length = mark.steps.empty() ? -1 : 0;
        for (const KeptStep& step : mark.steps) length += step.length;
        return length;
    }
    std::vector<LossMark> m_lossMarks;    // in the order of the data
    std::vector<LossMark> m_unevenMarks;  // LOSS_MARK_UNEVEN, in the order of the data
    // What a time of the source lasts in the output: where fps= changes the speed of the video, its pictures are
    // counted at that rate while the source's times step at the stream's own, so a span of them lasts speedChangedFrom
    // / getFPS times as long counted (the times of the marks are scaled by it); 1 elsewhere
    double m_markScale = 1.0;
    void scaleMarks(double scale);
    // ** fps= THAT NAMES THE STEP OF THE TIMES IS NO SPEED CHANGE FOR THEM. ** A stream whose header names another
    // rate than its times step at (25 fps in the header, the times at 24) is put right by fps= of that step: its times
    // last as long in the output as in the source, and a hole scaled by speedChangedFrom / getFPS was kept a picture
    // too long per 24 of it at 24 for 25 (541 ms for 500). The step of the times the demuxer gives (LOSS_MARK_STEP)
    // tells which: at fps= and not at the stream's own rate, the marks are not scaled; at any other, as before.
    int64_t m_sourceStepNs = 0;  // the first step given (0: none)
    bool m_scaleJudged = false;  // m_markScale was set against it
    void judgeMarkScale();
    // ** A PES THAT GIVES NO DECODING TIME MOVES NONE. ** A transport stream whose PES carry only the time each picture
    // is shown (as some muxers write them) gives the marks that time as the decoding time too, and an anchor picture
    // then stands after the B pictures read after it. The decoding times after a hole were moved by such marks, a B
    // picture read after the picture moved at was no longer shown back at its own time, and two pictures came out at
    // one time, with decoding times that did not rise (HEVC). The marks move the decoding times only once one of them
    // gave a decoding time of its own (before the time it is shown, or the decoding time of a Video for Windows track);
    // else the decoding times go on with the count, moved with the picture (lossMove).
    bool m_marksDecode = false;
    // ** NO HOLE IS KEPT WHERE fps= GIVES THE RATE OF A STREAM THAT NAMES NONE. ** (holeRateUnknown) A stream that
    // gives no frame rate of its own (HEVC without timing in its VPS and SPS, AV1 without timing info) is timed at the
    // rate fps= sets, and nothing says at which rate the source's times step: where fps= changes the speed, a time of
    // the source does not last as long in the output (m_markScale stays 1), and a hole was kept a picture or more too
    // long, the video late by it to the end. Such a hole is closed, as tsMuxeR 4.0.0 closed every hole, and a warning
    // says so with no length (keepHole); the warning of an uneven stretch gives no length either (unevenMarks), and the
    // picture after a loss is not moved to its own time either: it keeps its count, with the warning of a loss that
    // cannot be measured (lossMove).
    bool m_rateChecked = false;   // updateFPS ran
    bool m_rateFromLine = false;  // the rate was set before that and not by the container: fps= of the line
    bool m_ownRateNamed = false;  // the stream named a rate of its own
    [[nodiscard]] bool holeRateUnknown() const { return m_rateFromLine && !m_ownRateNamed; }
    // the presentation times of the last pictures, by the byte of the data given where each begins (a second field:
    // INT64_MIN)
    struct PictureAt
    {
        int64_t byte = -1;
        int64_t pts = 0;
        int64_t dts = 0;
    };
    void notePicture(int64_t atByte, int64_t pts, int64_t dts);
    // The marks up to the picture at atByte. Of those whose PES begins after the picture before (the PES the picture
    // commences in): ofThis the last one after a loss (after it, or a later one), beforeOfThis the last one before a
    // loss (one PES can be both, between two losses); nullptr where none
    void takeLossMarks(int64_t atByte, int64_t pts, const LossMark*& ofThis, const LossMark*& beforeOfThis,
                       size_t& taken);
    [[nodiscard]] bool afterJoinStart(int64_t atByte) const
    {
        return m_lossJoinByte > m_lastPictureByte && atByte >= m_lossJoinByte;
    }
    // where the later file of a join that the reader is in or comes to next begins in the data given, and where the
    // files after it begin (data given at once can hold the starts of several)
    int64_t m_lossJoinByte = -1;
    std::vector<int64_t> m_lossJoinAhead;
    // LOSS_MARK_JOINED: the byte of each such PES and its presentation time less its decoding time, internal ticks
    std::vector<std::pair<int64_t, int64_t>> m_joinLeads;

   protected:
    // the presentation time less the decoding time of the PES that the picture at atByte begins in, of a join of
    // files (LOSS_MARK_JOINED); -1: none
    int64_t joinLeadAt(int64_t atByte);
    int64_t m_joinLastLead = -1;  // of the last picture that had one (joinLeadAt), and how far its count showed it
    int m_joinLastDelay = 0;

   private:
    int64_t m_lastPicturePts = 0;  // the presentation time of the last picture (not a second field)
    int m_lossSaid = 0;            // the losses said that could not be taken up
    static constexpr int RECENT_PICTURES = 16;
    PictureAt m_recentPictures[RECENT_PICTURES];
    int m_recentNext = 0;
    int64_t m_lastPictureByte = -1;
    bool m_lossBaseKnown = false;
    int64_t m_lossBase = 0;                 // the PES time less the presentation time of the pictures before the loss
    std::vector<int64_t> m_baseCandidates;  // the same of each picture before the loss, until its first after
    // the PES time of the first picture shown after the last clean hole taken up: a picture marked as one before a
    // clean hole and shown before that time is one of that hole, read after its first picture after it, and gives the
    // next hole or loss no measure (notBefore)
    int64_t m_cleanShownAfter = INT64_MIN;
    int64_t m_cleanAfterByte = -1;  // and the byte its PES begins at
    [[nodiscard]] bool notBefore(const LossMark& mark) const;
    // whether a mark is on another clock than the hole whose marks a walk began after (byte from)
    [[nodiscard]] bool otherClock(int64_t from, const LossMark& mark, int64_t& decodedTo) const;
    std::vector<int64_t> m_clockStarts;  // LOSS_MARK_CLOCK: the bytes where the clock goes on anew, in order
    int64_t m_lossBaseDts = 0;           // and of the decoding times
    std::vector<int64_t> m_baseDtsCandidates;
    bool m_afterLoss = false;     // a loss lies behind, and no key picture came since
    bool m_lossDtsMoved = false;  // its decoding times were moved already (lossMove)
    int64_t m_lossAt = 0;         // the presentation time of the first picture after the loss
    int64_t m_lossMoved = 0;      // takeMarkGap
    // the byte of the first PES after the last loss, and of the picture the count went on at the time of the source
    // from
    // (-1: it did not)
    int64_t m_lossAtByte = -1;
    int64_t m_lossMovedByte = -1;
    int64_t m_lossTimedByte = -1;  // the same, or the one it was at that time already
    int m_lossOutcome = 0;         // takeLossOutcome
    // of the loss behind: the time of the pictures lost (-1: not to be told), the count before its first loss and
    // the highest count of its marks after it, and the last PES before a loss (its byte, decoding time, whether it is
    // timed, and the count there)
    int64_t m_lossLostTime = 0;
    int64_t m_lossFromCount = 0;
    int64_t m_lossLostCount = 0;
    LossMark m_lossBeforeMark{-1, 0, 0, 0, 0};
    int64_t m_outcomeLostTime = -1;  // of m_lossOutcome
    int64_t m_outcomeFromCount = 0;
    int64_t m_outcomeLostCount = 0;
    std::vector<ClosedAt> m_outcomeClosed;
    static constexpr size_t LOSS_TIMES = 16;
    std::vector<int64_t> m_lossTimes;  // of m_lossLostTime, that of each loss
    std::vector<int64_t> m_outcomeTimes;
    struct ClosedPause  // LOSS_MARK_CLOSED
    {
        int64_t atByte;
        ClosedAt at;
        int64_t pts;  // of the picture there (INT64_MIN: not read yet)
    };
    std::vector<ClosedPause> m_closedPauses;
    void endLoss(int outcome);
    // a clean hole of the source's picture times (LOSS_MARK_CLEAN): the loss behind is one, how often a warning of a
    // hole or an uneven stretch was said, how often a hole kept was told, the bound of setHoleBound
    bool m_lossClean = false;
    int m_holesSaid = 0;
    int m_holesTold = 0;
    int64_t m_holeBound = INTERNAL_PTS_FREQ * 7 / 10;
    // shownFrom: how much earlier than the picture moved at the first picture shown after the hole is shown
    int64_t keepHole(int64_t ahead, bool measured, int64_t pts, int64_t shownFrom = 0);
    // the move keepHole makes where the count stands before the time of the source by ahead, measured; 0 for none
    [[nodiscard]] int64_t holeMoveOf(int64_t ahead) const;
    // a clean hole of the decoding times whose first picture after it is read after an anchor picture shown after it
    // (anchorHoleMove): the byte of its mark after the hole, the move the anchor was shown later by, and the time it
    // was shown at; -1 for none
    int64_t m_decodingHoleAt = -1;
    int64_t m_decodingHoleMove = 0;
    int64_t m_decodingHoleShown = 0;
    [[nodiscard]] int64_t anchorHoleMove(size_t from, int64_t atByte, int64_t dts,
                                         const std::vector<ReadAfter>& readAfter);
    // of the last clean hole the clock moved at (keepHole): the time of the source less the presentation time there,
    // the move, and for how many pictures read after it one shown before the hole is looked for; the move taken off
    // the picture read last (shownPts), the move its decoding time is given without (pictureDts), and the byte of the
    // marks of the last picture that is given it so
    static constexpr int HOLE_REACH = 16;
    int64_t m_holeOffset = 0;
    int64_t m_holeMove = 0;
    int m_holeReach = 0;
    int64_t m_shownBack = 0;
    int64_t m_dtsBack = 0;
    int64_t m_dtsHoldTo = -1;
    // the byte of the marks of the last picture, of those whose marks begin at m_lossMarks[from] (as far as
    // HOLE_REACH pictures, up to the marks of a loss or another hole), marked as one shown before a clean hole after
    // which the source shows its first picture at shownAfter; -1 where none, or where the hole of the source is not
    // as long as the move (lossMove)
    [[nodiscard]] int64_t lastShownBefore(size_t from, int64_t shownAfter, int64_t move) const;
    // (pictures, where given: how many pictures are shown from there up to the picture of the mark after)
    [[nodiscard]] int64_t holeShownFrom(const LossMark& after, int64_t* pictures = nullptr) const;
    // the latest presentation time of the pictures read (not of a second field): a clean hole moves at a picture
    // shown after all of them, so that no picture after it is shown before one read before it (lossMove)
    int64_t m_shownMax = INT64_MIN;
    // the marks of an uneven stretch (LOSS_MARK_UNEVEN): how the count stood before it, and whether it was measured
    // after it
    std::vector<int64_t> m_unevenCandidates;
    bool m_unevenOpen = false;
    // how far the uneven stretches moved the picture against the sound, together, and those not said so far
    int64_t m_unevenAhead = 0;
    int64_t m_unevenUnsaid = 0;
    void unevenMarks(int64_t atByte, int64_t pts);
    // the presentation times of the last pictures for the marks of a hole, which come later than those of a loss
    static constexpr int HOLE_PICTURES = 64;
    PictureAt m_holePictures[HOLE_PICTURES];
    int m_holeNext = 0;
    [[nodiscard]] const PictureAt* holePictureAt(int64_t atByte) const;

   public:
    [[nodiscard]] int64_t getDeliveredFrames() const override { return m_totalFrameNum; }
    // the pictures written: those read less those left out (by a cut, or before the first parameter sets)
    [[nodiscard]] int64_t getWrittenFrames() const { return m_totalFrameNum - m_framesLeftOut; }
    // Why a stream gave no picture where its parameter sets are missing (emptyTrackReason): each kind of set, and
    // whether it is missing
    static std::string missingSetsText(const char* codec, std::initializer_list<std::pair<const char*, bool>> sets);
    // The bytes of the units the reader went through, from the first start code on, and how many of them are in
    // units the codec cannot have (unusableUnit). Video of another codec has start codes too, and some of what
    // follows them passes for a parameter set or a picture: a track mostly of such units is not this codec.
    [[nodiscard]] int64_t getUnitBytes() const { return m_unitBytes; }
    [[nodiscard]] int64_t getUnusableBytes() const;

    // A packet read and left out of the output by a cut: its picture is not counted in "Processed N video frames". A
    // picture comes in several packets, which the count of pictures read so far tells apart.
    void frameLeftOut()
    {
        if (m_totalFrameNum != m_lastFrameLeftOut)
            ++m_framesLeftOut;
        m_lastFrameLeftOut = m_totalFrameNum;
    }

   private:
    int m_framesLeftOut = 0;
    int m_lastFrameLeftOut = -1;

   protected:
    // Whether the unit whose header begins at unit, behind its start code, is one the codec cannot use: a header it
    // forbids or reserves, or a picture whose first fields are impossible. maxLen is set to the longest a unit of this
    // type can be (0: no limit); a longer one cannot be what its header says. end: the end of what is buffered of it.
    virtual bool unusableUnit(const uint8_t* unit, const uint8_t* end, int& maxLen)
    {
        maxLen = 0;
        return false;
    }
    // The first bytes of a unit without its emulation prevention bytes, to read the first fields of its header. The
    // reading begins behind the headerBytes of the unit header.
    class UnitHead
    {
       public:
        UnitHead(const uint8_t* unit, const uint8_t* end, int headerBytes);
        bool skipBits(int n);
        bool readUe(uint32_t& value);  // false: the code runs past what was read, or is longer than 32 bits
        bool readBit(int& value);

       private:
        uint8_t m_data[32];
        int m_bits = 0;
        int m_pos = 0;
    };

   protected:
    virtual double getStreamFPS(void* curNalUnit) = 0;
    void updateFPS(void* curNALUnit, uint8_t* buff, uint8_t* nextNal, int oldSPSLen);
    // The rate updateFPS takes when neither the stream nor anything else names one: the packet times, else 25. The
    // unit is the parameter set being read, for a reader that keeps it only after updateFPS.
    double fallbackFps(void* curNalUnit = nullptr);
    // Whether the stream is field coded, as the parameter set being read says (see fallbackFps)
    virtual bool interlacedBy(void* curNalUnit) { return getInterlaced(); }
    // Whether the stream is interlaced, for a rate of fields that a container gives (updateFPS)
    virtual bool interlacedForRate(void* curNalUnit) { return interlacedBy(curNalUnit); }
    // Whether an interlaced stream codes whole frames only, so that the time of each picture is that of a frame
    virtual bool codesFramesOnly(void* curNalUnit) { return false; }
    // Whether the stream's header can say a rate, as updateStreamFps writes it there
    [[nodiscard]] virtual bool carriesFps(double fps) const { return true; }
    // Whether the stream keeps a hole of the source's picture times (LOSS_MARK_CLEAN): not where the reader writes a
    // timing of its own at one rate into it
    [[nodiscard]] virtual bool keepsHoles() const { return true; }
    // The rate a descriptor written before updateFPS has run must carry: the one updateFPS will take
    double headerFps(double streamFps);
    std::function<double(bool fieldCoded)> m_packetFpsSource;
    std::function<bool(int64_t)> m_partStartSource;
    [[nodiscard]] bool isPartStart() const { return m_partStartSource && m_partStartSource(m_totalFrameNum); }
    double m_packetFps = -1.0;  // -1: not asked yet
    virtual void updateStreamFps(void* nalUnit, uint8_t* buff, uint8_t* nextNal, int oldSpsLen) = 0;
    // Writes the rate into a stream header that has none; false where the stream cannot carry it there
    virtual bool addStreamFps(void* nalUnit, uint8_t* buff, uint8_t* nextNal, int oldSpsLen) { return false; }
    virtual void updateStreamAR(void* nalUnit, uint8_t* buff, uint8_t* nextNal, int oldSpsLen) {}
    void fillAspectBySAR(double sar);
    virtual bool isIFrame() = 0;

    virtual bool skipNal(uint8_t* nal) { return false; }

    virtual int intDecodeNAL(uint8_t* buff) = 0;
    bool m_longCodesAllowed;
    bool m_removePulldown;
    int64_t m_testPulldownDts;
    int64_t m_pulldownDtsStart = 0;   // the decoding time of the first picture the pulldown check counts
    int64_t m_pulldownStep = 0;       // the frame step the pulldown check counts in
    bool m_pulldownMarkSeen = false;  // a picture shown longer than a frame: the stream has pulldown
    void checkPulldownSync();
    // The depth (getFrameDepth) grew from depthBefore before the picture being read, after pictures were given their
    // decoding times: the times of the next pictures catch up in steps shorter than a frame (pictureDts).
    void deepenAfterOutput(int depthBefore);
    uint8_t* m_tmpBuffer;
    int64_t m_tmpBufferSize;  // the size of m_tmpBuffer, TMP_BUFFER_SIZE until it grows
    // The buffer before the last growth, freed at the next: a packet handed out just before may still point into it
    uint8_t* m_retiredBuffer = nullptr;
    bool m_spsPpsFound;

   private:
    int64_t m_pulldownWarnCnt;
    int64_t m_catchUpStep = 0;    // 0: no catch-up running
    int64_t m_catchUpDts = 0;     // the decoding time given last while catching up
    int64_t m_catchUpCurDts = 0;  // m_curDts of the picture that got it
    long m_lastDecodeOffset;
    bool m_syncToStream;
    bool m_isFirstFpsWarn;
    bool m_badFpsSaid = false;  // the warning about a frame rate no video has was given (updateFPS)
    [[nodiscard]] int bufFromNAL() const;
    virtual int decodeNal(uint8_t* buff);
    void storeBufferRest();
    // getUnitBytes / getUnusableBytes. A unit goes out in one or more packets; the first begins with its start code
    // (startCodeLen > 0), the rest continue it.
    void countUnitBytes(const uint8_t* pos, int64_t len, int startCodeLen);
    void countUnits(const uint8_t* from, const uint8_t* end);  // the units of a block, as flushPacket sends it
    int64_t m_unitBytes = 0;
    int64_t m_unusableBytes = 0;  // of the units before the current one, and of the current one so far
    int64_t m_unitLen = 0;        // of the current unit, without its start code
    int m_unitStartCodeLen = 0;
    int m_unitMaxLen = 0;
    [[nodiscard]] int64_t overLongUnitBytes() const;  // the current unit, where it is longer than its type allows
    bool m_unitUnusable = false;
    bool m_unitOpen = false;
};

#endif
