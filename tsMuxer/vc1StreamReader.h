// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef VC1_STREAM_READER_H_
#define VC1_STREAM_READER_H_

#include "avCodecs.h"
#include "mpegStreamReader.h"
#include "vc1Parser.h"

class VC1StreamReader final : public MPEGStreamReader
{
   public:
    VC1StreamReader()
    {
        m_isFirstFrame = true;
        m_spsFound = 0;
        m_frame.picType = Vc1PicType::I_TYPE;
        m_lastIFrame = false;
        m_decodedAfterSeq = false;
        m_firstFileFrame = false;
        m_prevDtsInc = false;
        m_longCodesAllowed = false;
        m_nextFrameAddr = nullptr;
    }
    ~VC1StreamReader() override = default;
    int getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) override;
    CheckStreamRez checkStream(uint8_t* buffer, int len);
    bool skipNal(uint8_t* nal) override;
    int flushPacket(MediaPacket& avPacket) override;
    [[nodiscard]] bool needSPSForSplit() const override { return true; }
    // The last sequence header and entry point seen, each with its 00 00 01 start code
    [[nodiscard]] const std::vector<uint8_t>& getSequenceHeader() const { return m_seqBuffer; }
    [[nodiscard]] const std::vector<uint8_t>& getEntryPoint() const { return m_entryPointBuffer; }
    [[nodiscard]] unsigned getCodedWidth() const { return getStreamWidth(); }
    [[nodiscard]] unsigned getCodedHeight() const { return getStreamHeight(); }

   protected:
    const CodecInfo& getCodecInfo() override { return vc1CodecInfo; }
    int intDecodeNAL(uint8_t* buff) override;
    bool unusableUnit(const uint8_t* unit, const uint8_t* end, int& maxLen) override;
    void updateStreamFps(void* nalUnit, uint8_t* buff, uint8_t* nextNal, int oldSpsLen) override;
    void writePESExtension(PESPacket* pesPacket, const MediaPacket& avPacket) override;
    int writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                          PriorityDataInfo* priorityData) override;
    double getStreamFPS(void* curNalUnit) override { return m_sequence.getFPS(); }
    [[nodiscard]] unsigned getStreamWidth() const override { return m_sequence.codedWidth; }
    [[nodiscard]] unsigned getStreamHeight() const override { return m_sequence.codedHeight; }
    [[nodiscard]] int getStreamHDR() const override { return 0; }
    bool getInterlaced() override { return m_sequence.interlace; }
    [[nodiscard]] VideoCoding getVideoCoding() const override
    {
        VideoCoding c;
        if (m_sequence.codedWidth == 0)
            return c;
        c.profile = static_cast<int>(m_sequence.profile);
        c.level = m_sequence.level;
        c.bitDepth = 8;
        c.chroma = 1;
        return c;
    }
    bool isIFrame() override { return m_lastIFrame; }
    void onSplitEvent() override { m_firstFileFrame = true; }

   private:
    int decodeFrame(uint8_t* buff);
    int decodeEntryPoint(uint8_t* buff);
    int decodeSeqHeader(uint8_t* buff);
    [[noreturn]] void refuseProfile() const;
    void sayOtherProfile();  // once for each track

    int64_t m_prevDtsInc;
    bool m_lastIFrame;
    std::vector<uint8_t> m_entryPointBuffer;
    int m_reportEntry = 0;  // for the stream report: an entry point since the last picture, 1 closed, 2 open
    std::vector<uint8_t> m_seqBuffer;
    bool m_isFirstFrame;
    int m_spsFound;
    bool m_brokenHeaderFirst = false;  // a simple or main header that breaks a rule came before any other header
    bool m_otherProfileSaid = false;   // sayOtherProfile
    Vc1SequenceHeader m_sequence;
    Vc1FrameHeader m_frame;
    // run, where given: each B picture counted and the anchor picture after them, where it begins and how far its
    // decoding time stands after that of the first of them in the count
    int getNextBFrames(uint8_t* buffer, int64_t& bTiming, std::vector<ReadAfter>* run = nullptr) const;
    std::vector<ReadAfter> m_readAfter;  // those read after the anchor picture read last (lossMove)
    bool m_bPictures = false;            // a B picture was counted
    uint8_t* findNextFrame(uint8_t* buffer) const;
    bool m_firstFileFrame;
    bool m_decodedAfterSeq;
    uint8_t* m_nextFrameAddr;
};

#endif
