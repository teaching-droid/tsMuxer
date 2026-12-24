// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MPEG_VIDEO_H_
#define MPEG_VIDEO_H_

#include <cstdint>
#include <string>

#include "avPacket.h"
#include "bitStream.h"
#include "startcode.h"
#include "vod_common.h"

// The byte that follows 00 00 01 for each kind of unit of an MPEG-1/2 video stream
static constexpr unsigned MPEG_SC_SEQ_END = 0xB7;
static constexpr unsigned MPEG_SC_SEQUENCE = 0xB3;
static constexpr unsigned MPEG_SC_GOP = 0xB8;
static constexpr unsigned MPEG_SC_PICTURE = 0x00;
static constexpr unsigned MPEG_SC_SLICE_MIN = 0x01;
static constexpr unsigned MPEG_SC_SLICE_MAX = 0xAF;
static constexpr unsigned MPEG_SC_EXTENSION = 0xB5;
static constexpr unsigned MPEG_SC_USER_DATA = 0xB2;

// The 4-bit id that opens an extension unit
static constexpr unsigned MPEG_EXT_SEQUENCE = 1;
static constexpr unsigned MPEG_EXT_DISPLAY = 2;
static constexpr unsigned MPEG_EXT_QUANT_MATRIX = 3;
static constexpr unsigned MPEG_EXT_PICTURE_CODING = 8;

// Frames per second by frame_rate_code; code 0 has no rate.
// The rate of code 1 is a double just below 24000/1001: the time of one picture, cut to whole ticks, is then the
// exact 220720500 ticks and not one less.
static constexpr double mpegFpsTable[9] = {0, 23.97602397602397, 24, 25, 30000.0 / 1001, 30, 50, 60000.0 / 1001, 60};

class MpegUnitHeader
{
   public:
    // Address of the first 00 of the next 00 00 01 in [begin, end), or end when there is none
    static uint8_t* nextStartCode(uint8_t* begin, uint8_t* end)
    {
        uint8_t* const marker = findStartCodeMarker(begin, end);
        return marker ? marker - 2 : end;
    }

   protected:
    // One byte past the last byte of which a bit was read, counted from the reader's start; one more when the read
    // bits end on a byte boundary
    static uint8_t* endOfRead(const BitStreamReader& reader)
    {
        return reader.getBuffer() + reader.getBitsCount() / 8 + 1;
    }
};

enum class CodingType : int
{
    Forbidden = 0,
    Intra = 1,
    Predicted = 2,
    Bidir = 3,
    DcOnly = 4
};

// Sequence header with its sequence extension and sequence display extension
class MpegSequenceInfo : public MpegUnitHeader
{
   public:
    explicit MpegSequenceInfo(int /*size*/) {}

    // data: the byte after B3; count: bytes up to the next start code. nullptr when the header is refused.
    uint8_t* parseSequence(uint8_t* data, int64_t count);
    // reader: placed after the 4-bit extension id
    uint8_t* parseSequenceExt(BitStreamReader& reader);
    uint8_t* parseDisplayExt(BitStreamReader& reader);

    std::string getStreamDescr(bool mpeg1 = false) const;
    double getFrameRate() const;
    void setFrameRate(uint8_t* buff, double fps);
    static void setAspectRatio(uint8_t* buff, VideoAspectRatio ar);

    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t aspectCode = 0;
    uint8_t fpsCode = 0;
    int8_t profile = -1;
    int8_t level = -1;
    bool escapedProfile = false;
    uint8_t progressive_sequence = 0;
    uint8_t chroma_format = 0;
    AVRational fpsExtension;
    // reported as 0 whatever the header carries
    int constrainedParams = 0;

   private:
    bool readMatrix(BitStreamReader& reader);
};

class MpegGopInfo : public MpegUnitHeader
{
   public:
    MpegGopInfo() = default;

    // data: the byte after B8; count: bytes up to the next start code
    uint8_t* parseGop(uint8_t* data, int64_t count);
};

class MpegPictureInfo : public MpegUnitHeader
{
   public:
    explicit MpegPictureInfo(int /*size*/) {}

    // data: the byte after the 00 code; count: bytes to the end of the buffer. nullptr when the picture is refused.
    uint8_t* parsePicture(uint8_t* data, int64_t count);
    // reader: placed after the 4-bit extension id
    uint8_t* parseCodingExt(BitStreamReader& reader);

    CodingType pictureType = CodingType::Forbidden;
    uint16_t tempRef = 0;
    uint8_t picture_structure = 0;
    uint8_t progressive_frame = 0;
    uint8_t top_field_first = 0;
    uint8_t repeat_first_field = 0;
    // bits taken from the caller's reader before top_field_first and before repeat_first_field
    int tffBitOffset = 0;
    int rffBitOffset = 0;
};

#endif
