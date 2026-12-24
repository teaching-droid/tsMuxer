// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MLP_STREAM_READER_H_
#define MLP_STREAM_READER_H_

#include <deque>

#include "abstractDemuxer.h"
#include "avPacket.h"
#include "mlpCodec.h"
#include "simplePacketizerReader.h"

class MLPStreamReader : public SimplePacketizerReader, public TrueHdHeader
{
   public:
    MLPStreamReader() { m_totalTHDSamples = 0; }
    int getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) override;
    int getFreq() override { return sampleRate; }
    uint8_t getChannels() override { return channels; }
    void applyDiscoveryData(const StreamDiscoveryData& data) override;
    void fillDiscoveryData(StreamDiscoveryData& data) override;
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;

   protected:
    int getHeaderLen() override;
    int decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes) override;
    [[nodiscard]] int64_t unitLength(const uint8_t* p, const uint8_t* end) const override;
    void unitWalkStart() const override { m_walkSync = TrueHdHeader(); }
    uint8_t* findFrame(uint8_t* buff, uint8_t* end) override;
    double getFrameDuration() override { return static_cast<double>(TrueHdHeader::unitDuration()); }
    const CodecInfo& getCodecInfo() override { return mlpCodecInfo; }
    const std::string getStreamInfo() override;

    int readPacket(MediaPacket& avPacket) override;
    int flushPacket(MediaPacket& avPacket) override;
    void addTimeGap(int64_t atNs, int64_t gapNs) override { m_thdGaps.emplace_back(atNs, gapNs); }
    // The units left out before the first major sync, and a gap of a cut part
    [[nodiscard]] int64_t startGapNs() const override { return m_firstUnitNs; }
    void addTimeJump(int64_t, int64_t, const int64_t atNs, const int64_t gapNs) override
    {
        if (gapNs >= 0)  // a PES mark is no gap
            addTimeGap(atNs, gapNs);
    }

    void addFramePlace(const AbstractDemuxer::FramePlace& place) override
    {
        if (!place.core && !place.follows)
            m_unitPlaces.push_back(place);
    }

   protected:
    int64_t m_totalTHDSamples;
    std::deque<AbstractDemuxer::FramePlace> m_unitPlaces;
    int64_t placeUnit(const MediaPacket& avPacket, int64_t otherBytes = 0);
    int m_countRate = 0;  // the rate m_totalTHDSamples is counted at (countAtRate)
    void countAtRate();
    bool m_coreSaid = false;  // the AC-3 core left out was named once
    // The access units before the first major sync, which cannot be decoded and are left out, counted while no
    // access unit has been handed on yet; -1 when they could not be counted
    int m_preSyncUnits = 0;
    bool m_started = false;
    int64_t m_firstUnitNs = 0;  // the time of the first unit handed on
    bool m_firstUnitKnown = false;
    // The gaps of addTimeGap: the times of the units are counted in samples (m_totalTHDSamples), from the first
    // access unit of the track, not by the base class
    std::vector<std::pair<int64_t, int64_t>> m_thdGaps;

   private:
    int decodeUnit(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes);
    // The last major sync the walk over the units passed (unitLength)
    mutable TrueHdHeader m_walkSync;
};

#endif
