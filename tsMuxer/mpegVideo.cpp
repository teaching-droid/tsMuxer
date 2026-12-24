// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#include "mpegVideo.h"

#include <fs/systemlog.h>

#include <cmath>
#include <cstring>

#include "vodCoreException.h"
#include "vod_common.h"

static constexpr double FRAME_RATE_EPS = 3e-5;

// Name of the MPEG-2 level code; nullptr for a code that names no level
static const char* mpeg2LevelName(const int level)
{
    switch (level)
    {
    case 4:
        return "High";
    case 6:
        return "High 1440";
    case 8:
        return "Main";
    case 10:
        return "Low";
    default:
        return nullptr;
    }
}

// Name of the escape profile-and-level code, given by its low 4 bits; nullptr for a code that names none
static const char* mpeg2EscapeName(const int code)
{
    switch (code)
    {
    case 2:
        return "4:2:2@High";
    case 5:
        return "4:2:2@Main";
    case 10:
        return "Multi-view@High";
    case 11:
        return "Multi-view@High 1440";
    case 13:
        return "Multi-view@Main";
    case 14:
        return "Multi-view@Low";
    default:
        return nullptr;
    }
}

// An MPEG-1 stream has no sequence extension, so no profile and no interlaced coding: it was listed as "Profile:
// Unspecified. Resolution: 352:288i" (mpeg1 true: said as what it is, progressive)
std::string MpegSequenceInfo::getStreamDescr(const bool mpeg1) const
{
    std::ostringstream rez;
    if (mpeg1)
    {
        rez << "MPEG-1 video. Resolution: " << width << ':' << height << "p. Frame rate: ";
        const double fps = getFrameRate();
        if (fps > 0)
            rez << fps;
        else
            rez << "not found";
        return rez.str();
    }
    // A level or escape code that names nothing is listed by its number.
    rez << "Profile: ";
    const char* escapeName = escapedProfile && profile == 0 ? mpeg2EscapeName(level) : nullptr;
    if (escapeName)
        rez << escapeName << ". ";
    else
        switch (profile)
        {
        case 0:
            rez << "Reserved@";
            break;
        case 1:
            rez << "High@";
            break;
        case 2:
            rez << "Spatially Scalable@";
            break;
        case 3:
            rez << "SNR Scalable@";
            break;
        case 4:
            rez << "Main@";
            break;
        case 5:
            rez << "Simple@";
            break;
        case -1:
            rez << "Unspecified. ";
            break;
        default:
            rez << "Unknown@";
            break;
        }
    if (!escapeName && level >= 0)
    {
        const char* levelName = escapedProfile ? nullptr : mpeg2LevelName(level);
        rez << (levelName ? std::string(levelName) : std::to_string(level)) << ". ";
    }
    rez << "Resolution: " << width << ':' << height;
    rez << (progressive_sequence ? 'p' : 'i') << ". ";
    rez << "Frame rate: ";
    const double fps = getFrameRate();
    if (fps > 0)
        rez << fps;
    else
        rez << "not found";  // frame_rate_code 0
    return rez.str();
}

double MpegSequenceInfo::getFrameRate() const
{
    if (fpsCode > 0 && fpsCode < sizeof(mpegFpsTable) / sizeof(double))
        return mpegFpsTable[fpsCode];
    return 0;
}

void MpegSequenceInfo::setFrameRate(uint8_t* buff, const double fps)
{
    for (uint8_t i = 1; i < 9; i++)
        if (std::abs(mpegFpsTable[i] - fps) < FRAME_RATE_EPS)
        {
            fpsCode = i;
            buff[3] = (buff[3] & 0xf0) + i;
            return;
        }
    THROW(ERR_MPEG2_ERR_FPS,
          "Can't set fps to value " << fps << ". Only standard fps values allowed for mpeg2 streams.")
}

void MpegSequenceInfo::setAspectRatio(uint8_t* buff, VideoAspectRatio ar)
{
    buff[3] = static_cast<uint8_t>((buff[3] & 0x0f) | static_cast<int>(ar) << 4);
}

// Bits are taken into the members as they are read, so a header refused or cut short part way leaves the values read
// up to that point changed and the later ones as they were.

namespace
{
void requireBytes(const int64_t count)
{
    if (count <= 0)
        THROW_BITSTREAM_ERR;
}
}  // namespace

uint8_t* MpegSequenceInfo::parseSequence(uint8_t* data, const int64_t count)
{
    requireBytes(count);
    BitStreamReader reader{};
    reader.setBuffer(data, data + count);

    width = reader.getBits<uint16_t>(12);
    height = reader.getBits<uint16_t>(12);
    if (width == 0 || height == 0 || (width & 1) || (height & 1))
        return nullptr;

    aspectCode = reader.getBits<uint8_t>(4);
    if (aspectCode == 0)
        return nullptr;

    fpsCode = reader.getBits<uint8_t>(4);
    if (fpsCode >= 14)
        return nullptr;

    reader.skipBits(18);  // bit_rate_value
    if (!reader.getBit())
        return nullptr;

    reader.skipBits(10);  // vbv_buffer_size_value
    reader.skipBit();     // constrained_parameters_flag, not kept

    if (reader.getBit() && !readMatrix(reader))
    {
        LTRACE(LT_ERROR, 1, "mpeg sequence header: intra matrix damaged");
        return nullptr;
    }
    if (reader.getBit() && !readMatrix(reader))
    {
        LTRACE(LT_ERROR, 1, "mpeg sequence header: non-intra matrix damaged");
        return nullptr;
    }
    return endOfRead(reader);
}

// 64 bytes of a quantiser matrix; false at the first byte 0, the bytes after it not read
bool MpegSequenceInfo::readMatrix(BitStreamReader& reader)
{
    for (int i = 0; i < 64; ++i)
        if (reader.getBits(8) == 0)
            return false;
    return true;
}

uint8_t* MpegSequenceInfo::parseSequenceExt(BitStreamReader& reader)
{
    escapedProfile = reader.getBits(1) != 0;
    profile = static_cast<int8_t>(reader.getBits(3));
    level = static_cast<int8_t>(reader.getBits(4));

    progressive_sequence = reader.getBits<uint8_t>(1);
    chroma_format = reader.getBits<uint8_t>(2);
    width = static_cast<uint16_t>(width | reader.getBits(2) << 12);
    height = static_cast<uint16_t>(height | reader.getBits(2) << 12);

    reader.skipBits(12);  // bit_rate_extension
    reader.skipBit();     // marker, not checked
    reader.skipBits(8);   // vbv_buffer_size_extension
    reader.skipBit();     // low_delay

    const int rateN = static_cast<int>(reader.getBits(2));
    const int rateD = static_cast<int>(reader.getBits(5));
    fpsExtension = AVRational(rateN + 1, rateD + 1);
    return endOfRead(reader);
}

uint8_t* MpegSequenceInfo::parseDisplayExt(BitStreamReader& reader)
{
    reader.skipBits(3);  // video_format
    if (reader.getBit())
        reader.skipBits(24);  // colour_primaries, transfer_characteristics, matrix_coefficients
    reader.skipBits(14);      // display_horizontal_size
    reader.skipBit();         // marker, not checked
    reader.skipBits(14);      // display_vertical_size
    reader.skipBit();         // one bit more is taken, not checked
    return endOfRead(reader);
}

uint8_t* MpegGopInfo::parseGop(uint8_t* data, const int64_t count)
{
    requireBytes(count);
    BitStreamReader reader{};
    reader.setBuffer(data, data + count);
    // drop_frame_flag, time code hours, minutes, marker, seconds, pictures, closed_gop, broken_link: none checked
    reader.skipBits(27);
    return endOfRead(reader);
}

uint8_t* MpegPictureInfo::parsePicture(uint8_t* data, const int64_t count)
{
    requireBytes(count);
    BitStreamReader reader{};
    reader.setBuffer(data, data + count);

    tempRef = reader.getBits<uint16_t>(10);
    pictureType = static_cast<CodingType>(reader.getBits(3));
    if (pictureType == CodingType::Forbidden || pictureType == CodingType::DcOnly)
        return nullptr;

    reader.skipBits(16);  // vbv_delay
    if (pictureType == CodingType::Predicted || pictureType == CodingType::Bidir)
        reader.skipBits(4);  // full_pel_forward_vector, forward_f_code
    if (pictureType == CodingType::Bidir)
        reader.skipBits(4);  // full_pel_backward_vector, backward_f_code
    return endOfRead(reader);
}

uint8_t* MpegPictureInfo::parseCodingExt(BitStreamReader& reader)
{
    reader.skipBits(16);  // the four f_code values
    reader.skipBits(2);   // intra_dc_precision
    picture_structure = reader.getBits<uint8_t>(2);

    tffBitOffset = reader.getBitsCount();
    top_field_first = reader.getBits<uint8_t>(1);
    // frame_pred_frame_dct, concealment_motion_vectors, q_scale_type, intra_vlc_format, alternate_scan
    reader.skipBits(5);
    rffBitOffset = reader.getBitsCount();
    repeat_first_field = reader.getBits<uint8_t>(1);
    reader.skipBit();  // chroma_420_type
    progressive_frame = reader.getBits<uint8_t>(1);
    if (reader.getBit())
        reader.skipBits(20);  // v_axis, field_sequence, sub_carrier, burst_amplitude, sub_carrier_phase
    return endOfRead(reader);
}
