// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#include "mp3Codec.h"

namespace
{
constexpr int HEADER_BYTES = 4;
constexpr uint32_t SYNC_MASK = 0xFFE00000;
// Sync, version, layer code and sample-rate index: the fields two neighbouring frame headers must share.
constexpr uint32_t SAME_STREAM_MASK = 0xFFFE0C00;
constexpr int BITRATE_FREE = 0;
constexpr int BITRATE_BAD = 15;
constexpr int RATE_BAD = 3;

// kbit/s by bit-rate index 0..14; [0] MPEG-1, [1] MPEG-2 and MPEG-2.5; then Layer I, II, III.
constexpr int KBIT_RATES[2][3][15] = {
    {
        {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
        {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
    },
    {
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
    },
};

// MPEG-1 sample rates in Hz by sample-rate index 0..2.
constexpr int BASE_RATES[3] = {44100, 48000, 32000};

struct HeaderFields
{
    uint32_t word;
    int layer;      // 1..3, or 4 for the reserved layer code
    int rateShift;  // 0 MPEG-1, 1 MPEG-2, 2 MPEG-2.5 and the reserved version
    int bitRateIndex;
    int rateIndex;
    int padding;
    int channels;
};

bool haveHeaderBytes(const uint8_t* p, const uint8_t* end)
{
    return p != nullptr && end != nullptr && end - p >= HEADER_BYTES;
}

uint32_t readWord(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 |
           static_cast<uint32_t>(p[3]);
}

HeaderFields splitHeader(const uint8_t* p)
{
    HeaderFields f{};
    f.word = readWord(p);
    const uint32_t version = f.word >> 19 & 3;
    f.rateShift = version == 3 ? 0 : (version == 2 ? 1 : 2);
    f.layer = 4 - static_cast<int>(f.word >> 17 & 3);
    f.bitRateIndex = static_cast<int>(f.word >> 12 & 15);
    f.rateIndex = static_cast<int>(f.word >> 10 & 3);
    f.padding = static_cast<int>(f.word >> 9 & 1);
    f.channels = (f.word >> 6 & 3) == 3 ? 1 : 2;
    return f;
}

bool hasSync(const HeaderFields& f) { return (f.word & SYNC_MASK) == SYNC_MASK; }

int sampleRateOf(const HeaderFields& f) { return BASE_RATES[f.rateIndex] >> f.rateShift; }

int kbitRateOf(const HeaderFields& f) { return KBIT_RATES[f.rateShift == 0 ? 0 : 1][f.layer - 1][f.bitRateIndex]; }

int samplesOf(const HeaderFields& f)
{
    if (f.layer == 1)
        return 384;
    if (f.layer == 3 && f.rateShift != 0)
        return 576;
    return 1152;
}

// Needs a header with sync, a used layer code, bit-rate index 1..14 and sample-rate index 0..2.
int lengthOf(const HeaderFields& f)
{
    const int kbit = kbitRateOf(f);
    const int rate = sampleRateOf(f);
    if (f.layer == 1)
        return (kbit * 12000 / rate + f.padding) * 4;
    if (f.layer == 3 && f.rateShift != 0)
        return kbit * 144000 / (2 * rate) + f.padding;
    return kbit * 144000 / rate + f.padding;
}

int lengthIfValid(const HeaderFields& f)
{
    if (!hasSync(f) || f.layer == 4 || f.rateIndex == RATE_BAD || f.bitRateIndex == BITRATE_FREE ||
        f.bitRateIndex == BITRATE_BAD)
        return 0;
    return lengthOf(f);
}
}  // namespace

MpegAudioHeaderParser::MpegAudioHeaderParser()
    : m_mpaBitRate(0), m_mpaSampleRate(0), m_mpaChannels(0), m_mpaLayer(0), m_mpaFrameSamples(0)
{
}

int MpegAudioHeaderParser::lengthFromHeader(const uint8_t* p, const uint8_t* end)
{
    if (!haveHeaderBytes(p, end))
        return 0;
    return lengthIfValid(splitHeader(p));
}

uint8_t* MpegAudioHeaderParser::locateFrame(uint8_t* start, const uint8_t* end)
{
    if (!haveHeaderBytes(start, end))
        return nullptr;
    for (uint8_t* p = start; end - p >= HEADER_BYTES; ++p)
    {
        if (p[0] != 0xFF)
            continue;
        const HeaderFields f = splitHeader(p);
        if (!hasSync(f) || f.layer == 4 || f.bitRateIndex == BITRATE_BAD || f.rateIndex == RATE_BAD)
            continue;
        const int len = f.bitRateIndex == BITRATE_FREE ? 0 : lengthOf(f);
        if (len <= HEADER_BYTES)
            continue;
        if (end - p < static_cast<int64_t>(len) + HEADER_BYTES)
            return p;  // too near the end for a second header: one header is enough
        if ((readWord(p + len) & SAME_STREAM_MASK) == (f.word & SAME_STREAM_MASK))
            return p;
    }
    return nullptr;
}

int MpegAudioHeaderParser::parseFrame(uint8_t* frame, const uint8_t* end)
{
    if (!haveHeaderBytes(frame, end))
        return 0;
    const HeaderFields f = splitHeader(frame);
    if (!hasSync(f))
        return 0;
    m_mpaLayer = static_cast<int8_t>(f.layer);
    if (f.layer == 4 || f.rateIndex == RATE_BAD)
        return 0;
    m_mpaSampleRate = sampleRateOf(f);
    if (f.bitRateIndex == BITRATE_BAD)
        return 0;
    m_mpaChannels = f.channels;
    if (f.bitRateIndex == BITRATE_FREE)
        return 0;
    m_mpaBitRate = kbitRateOf(f) * 1000;
    m_mpaFrameSamples = samplesOf(f);
    return lengthOf(f);
}
