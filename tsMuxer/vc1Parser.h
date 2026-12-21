// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef VC1_PARSER_H
#define VC1_PARSER_H

#include <cstring>
#include <string>

#include <types/types.h>

#include "bitStream.h"
#include "startcode.h"
#include "vod_common.h"

// Start code suffix values (the byte after 00 00 01).
enum class Vc1Code : uint8_t
{
    ENDOFSEQ = 0x0A,
    SLICE = 0x0B,
    FIELD = 0x0C,
    FRAME = 0x0D,
    ENTRYPOINT = 0x0E,
    SEQHDR = 0x0F,
    USER_SLICE = 0x1B,
    USER_FIELD = 0x1C,
    USER_FRAME = 0x1D,
    USER_ENTRYPOINT = 0x1E,
    USER_SEQHDR = 0x1F,
    RESERVED = 0x20
};

enum class Vc1Profile : int
{
    SIMPLE = 0,
    MAIN = 1,
    COMPLEX = 2,
    ADVANCED = 3
};

enum class Vc1PicType : int
{
    I_TYPE = 0,
    P_TYPE = 1,
    B_TYPE = 2,
    BI_TYPE = 3
};

class Vc1Unit
{
   public:
    Vc1Unit() : m_nalBuffer(nullptr), m_nalBufferLen(0) {}
    ~Vc1Unit() { delete[] m_nalBuffer; }

    // Address of the first 00 of the next 00 00 01 in [begin, end), or end when there is none.
    static uint8_t* findNextStartCode(uint8_t* begin, uint8_t* end);

    // Replaces the held bytes by a copy of data with the emulation prevention bytes left out; gives their count.
    int64_t unescapeBuffer(uint8_t* data, int64_t count);

    int64_t escapeBuffer(uint8_t* dst) const
    {
        if (m_nalBufferLen == 0)
            return 0;
        const uint8_t* srcStart = m_nalBuffer;
        const uint8_t* initDstBuffer = dst;
        const uint8_t* srcBuffer = m_nalBuffer;
        const uint8_t* srcEnd = m_nalBuffer + m_nalBufferLen;
        for (srcBuffer += 2; srcBuffer < srcEnd;)
        {
            if (*srcBuffer > 3)
                srcBuffer += 3;
            else if (srcBuffer[-2] == 0 && srcBuffer[-1] == 0)
            {
                memcpy(dst, srcStart, srcBuffer - srcStart);
                dst += srcBuffer - srcStart;
                *dst++ = 3;
                *dst++ = *srcBuffer++;
                for (int k = 0; k < 1; k++)
                    if (srcBuffer < srcEnd)
                    {
                        *dst++ = *srcBuffer++;
                    }
                srcStart = srcBuffer;
            }
            else
                srcBuffer++;
        }
        memcpy(dst, srcStart, srcEnd - srcStart);
        dst += srcEnd - srcStart;
        return dst - initDstBuffer;
    }

    [[nodiscard]] const BitStreamReader& getBitReader() const { return bitReader; }

   protected:
    void updateBits(int bitOffset, int bitLen, int value) const;
    BitStreamReader bitReader;
    uint8_t* m_nalBuffer;
    size_t m_nalBufferLen;
};

class Vc1SequenceHeader : public Vc1Unit
{
   public:
    // Reads the held bytes as a sequence header: 0, NALUnit::UNSUPPORTED_PARAM or NOT_ENOUGH_BUFFER.
    int readSequence();
    // Reads the held bytes as an entry point header: 0 or NOT_ENOUGH_BUFFER.
    int readEntryPoint();

    [[nodiscard]] std::string getStreamDescr() const;
    [[nodiscard]] double getFPS() const;
    void setFPS(double value);

    Vc1Profile profile = Vc1Profile::SIMPLE;
    uint8_t level = 0;
    uint16_t codedWidth = 0;
    uint16_t codedHeight = 0;
    bool interlace = false;
    int psf = 0;
    int pulldown = 0;
    int tfcntrflag = 0;
    int rangered = 0;
    int finterpflag = 0;
    uint8_t maxBFrames = 0;  // the most B pictures in a row
    // Below the advanced profile: the field of the header, which decides how the picture type is coded. It can be set
    // in a simple profile header too, whose pictures are never B pictures.
    uint8_t maxBFramesField = 0;
    AVRational sampleAspect{1, 1};
    bool ruleBroken = false;  // a simple or main profile header with a field that breaks a rule

   private:
    int readSimpleMain();
    int readComplex();
    void readAdvanced();

    int rateNum = 0;  // frame rate as rateDen / rateNum; 0 when none was found
    int rateDen = 0;
    int rateBitPos = 0;  // bit place of FRAMERATENR in the held bytes; 0 when none
    int hrdParamFlag = 0;
    int hrdBuckets = 0;
};

class Vc1FrameHeader : public Vc1Unit
{
   public:
    // Reads a frame header from the bytes after the start code as they are (not unescaped): 0 or NOT_ENOUGH_BUFFER.
    int readFrame(const Vc1SequenceHeader& seq, uint8_t* begin, const uint8_t* end);

    Vc1PicType picType = Vc1PicType::I_TYPE;
    int fcm = 0;
    uint8_t rptfrm = 0;
    int tff = 0;
    int rff = 0;
    int pulldownBitPos = 0;  // bit place of RPTFRM or TFF, counted from begin

   private:
    void readSimpleMain(const Vc1SequenceHeader& seq);
    void readAdvanced(const Vc1SequenceHeader& seq);
};

#endif
