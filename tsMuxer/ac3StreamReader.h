// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef AC3_STREAM_READER_H_
#define AC3_STREAM_READER_H_

#include <array>
#include <deque>
#include <vector>

#include "abstractDemuxer.h"
#include "ac3Codec.h"
#include "avPacket.h"
#include "burstUnpacker.h"
#include "simplePacketizerReader.h"

class AC3StreamReader final : public SimplePacketizerReader, public AC3Codec
{
   public:
    AC3StreamReader() : m_useNewStyleAudioPES(false)
    {
        m_downconvertToAC3 = m_true_hd_mode = false;
        m_state = AC3State::stateDecodeAC3;
        m_waitMoreData = false;

        m_totalTHDSamples = 0;
        m_nextAc3Time = 0;
        m_needTrueHDProbe = false;
        m_keepDamaged = true;  // AC3Codec::keepDamagedFrame
    }
    int getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) override;
    void setNewStyleAudioPES(const bool value) { m_useNewStyleAudioPES = value; }
    // The track goes to a transport stream that is neither a disc nor M2TS, where E-AC-3 has the ATSC stream type 0x87
    void setAtscEac3Type(const bool value) { m_atscEac3Type = value; }
    void setTestMode(const bool value) override { AC3Codec::setTestMode(value); }
    int getFreq() override { return m_sample_rate; }
    int getAltFreq() override
    {
        if (m_downconvertToAC3)
            return m_sample_rate;

        return mlp.subType == TrueHdSubType::Unknown ? m_sample_rate : mlp.sampleRate;
    }
    uint8_t getChannels() override { return m_channels; }
    void applyDiscoveryData(const StreamDiscoveryData& data) override;
    // The probe saw nothing of this track, as where the first clip of a playlist does not have it: whether it is TrueHD
    // with its AC-3 core is asked of the first data that comes.
    void lookForTrueHD();
    // What to say once it is known whether the track is TrueHD, where it is looked for (lookForTrueHD)
    void sayWhenKnown(const std::string& isTrueHD, const std::string& isNot);
    void fillDiscoveryData(StreamDiscoveryData& data) override;
    CheckStreamRez checkStream(uint8_t* buffer, int len, ContainerType containerType, int containerDataType,
                               int containerStreamIndex) override;
    bool isPriorityData(MediaPacket* packet) override;
    bool isIFrame(MediaPacket* packet) override { return isPriorityData(packet); }
    bool isSecondary() override;
    void addTimeGap(int64_t atNs, int64_t gapNs) override;
    void addFramePlace(const AbstractDemuxer::FramePlace& place) override;
    // TrueHD with its AC-3 core: where its first core frame and its first unit are
    [[nodiscard]] int64_t startGapNs() const override
    {
        return m_firstCoreNs >= 0 ? m_firstCoreNs : SimplePacketizerReader::startGapNs() + m_leadNs;
    }
    [[nodiscard]] int64_t losslessStartGapNs() const override
    {
        return m_firstUnitNs >= 0 ? m_firstUnitNs : startGapNs();
    }
    // TrueHD with its core times its units by samples (readPacketTHD): the gap, as before; AC-3 alone by its data.
    // Which it is, is known once the reader reads (probeTrueHD): decided there (takePendingJumps).
    void addTimeJump(const int64_t atByte, const int64_t toNs, const int64_t atNs, const int64_t gapNs) override
    {
        // the marks in a container's PCM that holds bursts are placed on the frames first (BurstUnpacker::holdJump)
        if (!m_packed.holdJump(BurstUnpacker::sourceOf(m_containerType), {atByte, toNs, atNs, gapNs}))
            m_pendingJumps.push_back({atByte, toNs, atNs, gapNs});
    }
    std::vector<std::array<int64_t, 4>> m_pendingJumps;
    void takePendingJumps()
    {
        for (const auto& j : m_pendingJumps)
            if (m_true_hd_mode && !m_downconvertToAC3)
            {
                if (j[3] >= 0)  // a PES mark is no gap: the units of TrueHD keep their own times
                    addTimeGap(j[2], j[3]);
            }
            else
                SimplePacketizerReader::addTimeJump(j[0], j[1], j[2], j[3]);
        m_pendingJumps.clear();
    }

    // AC-3 or E-AC-3 packed for a digital output, in a WAV or in the PCM of a container, is taken out of its bursts
    // (BurstUnpacker)
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;
    int64_t getProcessedSize() override;
    // the first blocks of the track are kept back until its form is told: it has no frame to show yet
    [[nodiscard]] bool awaitsForm() const { return m_packed.waits(); }
    // no frame of such sound reaches from one file of a join into the next
    void onJoinedFileStart() override
    {
        SimplePacketizerReader::onJoinedFileStart();
        m_packed.fileStarts();
    }
    void addJoinStart(const int64_t atByte) override
    {
        SimplePacketizerReader::addJoinStart(atByte);
        m_packed.joinStartsAt(BurstUnpacker::sourceOf(m_containerType), atByte);
    }

   private:
    BurstUnpacker m_packed{BurstUnpacker::Codec::ac3};
    int m_readDepth = 0;  // readPacket inside readPacket: the base reader reads on through it
    // the last block came, and its chain of tags is not cut off yet (readPacket)
    bool m_cutTagsPending = false;
    // The last major sync the walk over the units passed (unitLength)
    mutable TrueHdHeader m_walkSync;
    // Find the lossless substream on THIS reader. Only runs for a track the discovery phase already
    // identified as TrueHD, and only once.
    void probeTrueHD();
    bool decodeLeadingFrames(uint8_t* frame, uint8_t* end);
    bool goodFrameInside(uint8_t* frame, uint8_t* end);
    uint32_t wholePeriodRate(uint8_t* from, uint8_t* end);
    bool m_leadingCut = false;  // decodeLeadingFrames: the data ended inside a frame behind a decoded one
    // the probe's first bytes of the track (StreamDiscoveryData::ac3LeadBytes), until the reader starts reading
    std::vector<uint8_t> m_probeLead;
    void findTrueHDMajorSync();
    bool m_needTrueHDProbe;
    int64_t m_lookLeft = 0;                       // lookForTrueHD: the bytes still to be looked at
    std::pair<std::string, std::string> m_toSay;  // sayWhenKnown
    void sayKnown(bool isTrueHD);
    void lookInBlock();
    bool m_eac3NoCoreReported = false;
    bool m_atscEac3Type = false;  // see setAtscEac3Type
    // E-AC-3 without an AC-3 core: the timestamp of the last independent frame, which the
    // dependent frames after it belong to
    void stampDependentFrame(MediaPacket& avPacket);
    int64_t m_lastIndependentPts = -1;
    int64_t m_lastStampedPts = -1;   // the time of the frame stamped last
    unsigned m_dependentsSince = 0;  // the dependent substreams (one bit each) since the last independent frame
    int m_lastProgram = 0;           // the program (substream) of the last independent frame
    int m_highestProgram = 0;        // the highest program seen in the stream
    unsigned m_programsSince = 0;  // the further programs (one bit per substream) since the frame that began the period

   protected:
    int getHeaderLen() override { return AC3Codec::getHeaderLen(); }
    int decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes) override;
    [[nodiscard]] int64_t unitLength(const uint8_t* p, const uint8_t* end) const override;
    void unitWalkStart() const override { m_walkSync = TrueHdHeader(); }
    // A frame that failed its check sum and is kept (AC3Codec::keepDamagedFrame), at the place at in the data of the
    // track: a warning for the first, a line for each after it, as for a frame left out. A frame is decoded more than
    // once (at a sync and again to send it, and again after more data came), so it is counted by its place.
    void noteDamagedFrame(int64_t at);
    int64_t m_lastDamagedAt = -1;
    uint8_t* findFrame(uint8_t* buff, uint8_t* end) override;
    int wholeFrameSizeAt(const uint8_t* p, const uint8_t* end) override;
    [[nodiscard]] bool declaredByContainer() const override;
    void resetDecodeState() override;
    [[nodiscard]] bool frameProvesItself() const override { return true; }
    double getFrameDuration() override { return static_cast<double>(AC3Codec::getFrameDuration()); }
    const CodecInfo& getCodecInfo() override { return AC3Codec::getCodecInfo(); }
    const std::string getStreamInfo() override { return AC3Codec::getStreamInfo(); }
    std::string getStreamInfoAt(const uint8_t* frame, const uint8_t* end) override
    {
        return AC3Codec::describeAt(frame, end);
    }
    void writePESExtension(PESPacket* pesPacket, const MediaPacket& avPacket) override;

    int readPacket(MediaPacket& avPacket) override;
    int flushPacket(MediaPacket& avPacket) override;
    int readPacketTHD(MediaPacket& avPacket);

   private:
    bool m_useNewStyleAudioPES;

    int64_t m_totalTHDSamples;
    int64_t m_nextAc3Time;
    // The TrueHD access units in front of the first AC-3 core frame, which are left out, counted once from the start of
    // the track; -1 when they could not be counted
    int m_leadUnits = 0;
    int64_t m_leadNs = 0;        // the time of those units, where only the core is written (down-to-ac3)
    int64_t m_firstCoreNs = -1;  // the times of the first core frame and the first unit handed on (readPacketTHD)
    int64_t m_firstUnitNs = -1;
    bool m_leadCounted = false;
    bool m_leadApplied = false;
    void applyLeadUnits();
    // The gaps of addTimeGap for TrueHD with its AC-3 core (readPacketTHD): its core frames and its access units are
    // timed by clocks of their own (m_nextAc3Time, m_totalTHDSamples), not by the base class, and each takes each gap
    std::vector<std::pair<int64_t, int64_t>> m_coreGaps;
    std::vector<std::pair<int64_t, int64_t>> m_unitGaps;
    std::deque<AbstractDemuxer::FramePlace> m_corePlaces;  // addFramePlace
    std::deque<AbstractDemuxer::FramePlace> m_unitPlaces;
    bool m_coreLeftOut = false;  // core frames or units before the last place taken were not read
    bool m_unitsLeftOut = false;
    static int64_t takePlace(std::deque<AbstractDemuxer::FramePlace>& places, int64_t at, bool& leftOut,
                             int64_t laterThan);
};

#endif
