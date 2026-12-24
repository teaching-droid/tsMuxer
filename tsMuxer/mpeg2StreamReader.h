// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MPEG2_STREAM_READER_H_
#define MPEG2_STREAM_READER_H_

#include <cmath>
#include <vector>

#include "avCodecs.h"
#include "mpegStreamReader.h"
#include "mpegVideo.h"

class MPEG2StreamReader final : public MPEGStreamReader
{
   public:
    MPEG2StreamReader() : m_sequence(0), m_frame(0)
    {
        m_isFirstFrame = true;
        spsFound = false;
        m_framesAtGop = 0;
        m_lastRef = -1;
        m_seqExtFound = false;
        m_streamMsgPrinted = false;
        m_lastIFrame = false;
        m_longCodesAllowed = false;
    }
    int getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) override;
    CheckStreamRez checkStream(uint8_t* buffer, int len);
    void applyDiscoveryData(const StreamDiscoveryData& data) override;

    [[nodiscard]] unsigned getStreamWidth() const override { return m_sequence.width; }
    [[nodiscard]] unsigned getStreamHeight() const override { return m_sequence.height; }
    [[nodiscard]] int getStreamHDR() const override { return 0; }
    bool getInterlaced() override { return !m_sequence.progressive_sequence; }
    // profile and level as the sequence extension codes them (Main 4; High 4, High 1440 6, Main 8); an escaped code
    // (the 4:2:2 and multiview profiles) is given as profile 0
    [[nodiscard]] VideoCoding getVideoCoding() const override
    {
        VideoCoding c;
        if (!m_seqExtFound)
            return c;
        c.profile = m_sequence.escapedProfile ? 0 : m_sequence.profile;
        c.level = m_sequence.level;
        c.bitDepth = 8;
        c.chroma = m_sequence.chroma_format;
        return c;
    }
    // updateFPS runs on the sequence header, before its sequence extension is read: what that extension says
    // (m_nextProgressive), looked at ahead of it; without one, as interlacedBy
    bool interlacedForRate(void* curNalUnit) override
    {
        return m_nextProgressive >= 0 ? m_nextProgressive == 0 : interlacedBy(curNalUnit);
    }
    // a sequence header says only the rates of frame_rate_code 1 to 8 (MpegSequenceInfo::setFrameRate)
    [[nodiscard]] bool carriesFps(const double fps) const override
    {
        for (uint8_t i = 1; i < 9; i++)
            if (std::abs(mpegFpsTable[i] - fps) < 3e-5)
                return true;
        return false;
    }

    // An MPEG-1 video stream has no sequence extension; every MPEG-2 stream has one right after its sequence header
    [[nodiscard]] bool isMpeg1() const { return spsFound && !m_seqExtFound; }

   protected:
    const CodecInfo& getCodecInfo() override { return mpeg2CodecInfo; }
    int intDecodeNAL(uint8_t* buff) override;
    bool unusableUnit(const uint8_t* unit, const uint8_t* end, int& maxLen) override;
    bool skipNal(uint8_t* nal) override;
    void updateStreamFps(void* nalUnit, uint8_t* buff, uint8_t* nextNal, int oldSpsLen) override;
    void updateStreamAR(void* nalUnit, uint8_t* buff, uint8_t* nextNal, int oldSpsLen) override;
    double getStreamFPS(void* curNalUnit) override { return m_sequence.getFrameRate(); }
    bool isIFrame() override { return m_lastIFrame; }
    int writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                          PriorityDataInfo* priorityData) override;
    void onSplitEvent() override { m_firstFileFrame = true; }

   public:
    void checkFileEnd(const std::string& fileName) override;
    int readPacket(MediaPacket& avPacket) override;
    int flushPacket(MediaPacket& avPacket) override;

   protected:
   private:
    bool m_streamMsgPrinted;
    int m_lastRef;
    int m_framesAtGop;
    int m_reportGroupHeader = 0;  // for the stream report: a group header since the last picture, 1 closed, 2 open
    bool m_isFirstFrame;
    bool spsFound;
    bool m_seqExtFound;
    int m_nextProgressive = -1;  // progressive_sequence of the extension after the header read last; -1: none
    bool m_noRateSaid = false;   // the warning about a sequence header without a frame rate was given
    bool m_lastIFrame;
    bool m_firstFieldPending = false;  // the last picture was the first of two fields
    int m_fieldStructure = 0;          // picture_structure of the last picture: which field, or a frame
    // The last sequence header with its sequence extensions, repeated at an I picture that has none (writeAdditionData)
    std::vector<uint8_t> m_seqHeaderCopy;
    bool m_matrixSinceSeqHeader = false;  // a quant matrix extension came after that sequence header
    bool m_firstFileFrame = false;        // a split part or a cut begins at the next I picture
    bool m_seqRepeatSaid = false;
    bool m_seqRepeatSkipSaid = false;
    // The last I or P picture: when it is shown, and for how long
    bool m_anchorFound = false;
    int64_t m_anchorPts = 0;
    int64_t m_anchorDuration = 0;
    // When the next B picture is shown
    int64_t m_nextShownPts = PTS_CONST_OFFSET;
    MpegSequenceInfo m_sequence;
    MpegGopInfo m_gop;
    MpegPictureInfo m_frame;
    int findFrameExt(uint8_t* buffer);
    [[nodiscard]] int64_t pictureDuration(bool repeatFirstField, bool topFieldFirst) const;
    int timeOfFollowingB(uint8_t* buff, int64_t& shownFor);
    int decodePicture(uint8_t* buff);
    int processExtStartCode(uint8_t* buff);
    int processSeqStartCode(uint8_t* buff);

    // Sequence end codes (readPacket)
    int m_lastUnitCode = -1;            // the code (after 00 00 01) of the last unit sent
    int m_endCodesInside = 0;           // end codes of the source with more of the stream after them
    bool m_joinHeader = false;          // a later file of a join begins with a sequence header, after no end code
    std::vector<uint8_t> m_partBefore;  // the last sequence header of the file before, as it went out
    bool m_heldFrame = false;           // m_held is sent next, after an end code written in front of it
    MediaPacket m_held;
    int64_t m_lastPts = 0;  // the times of the last packet with data sent
    int64_t m_lastDts = 0;
    [[nodiscard]] static bool sameSequence(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b);
};

#endif
