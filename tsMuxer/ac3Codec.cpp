// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "ac3Codec.h"

#include <fs/systemlog.h>

#include <algorithm>
#include <sstream>

#include "avCodecs.h"
#include "bitStream.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace
{
// Full-band channels by audio coding mode (1+1 counts two)
constexpr uint8_t kChannelsByMode[8] = {2, 1, 2, 3, 3, 4, 4, 5};

// Sample rate by sample rate code 0..2
constexpr int kSampleRates[3] = {48000, 44100, 32000};

// AC-3 nominal bit rate in kbit/s, by frame size code / 2
constexpr int kBitRatesKbps[19] = {32,  40,  48,  56,  64,  80,  96,  112, 128, 160,
                                   192, 224, 256, 320, 384, 448, 512, 576, 640};

// AC-3 frame length in 16-bit words, by frame size code and sample rate code (48, 44.1, 32 kHz)
constexpr int kFrameWords[38][3] = {
    {64, 69, 96},       {64, 70, 96},       {80, 87, 120},      {80, 88, 120},      {96, 104, 144},
    {96, 105, 144},     {112, 121, 168},    {112, 122, 168},    {128, 139, 192},    {128, 140, 192},
    {160, 174, 240},    {160, 175, 240},    {192, 208, 288},    {192, 209, 288},    {224, 243, 336},
    {224, 244, 336},    {256, 278, 384},    {256, 279, 384},    {320, 348, 480},    {320, 349, 480},
    {384, 417, 576},    {384, 418, 576},    {448, 487, 672},    {448, 488, 672},    {512, 557, 768},
    {512, 558, 768},    {640, 696, 960},    {640, 697, 960},    {768, 835, 1152},   {768, 836, 1152},
    {896, 975, 1344},   {896, 976, 1344},   {1024, 1114, 1536}, {1024, 1115, 1536}, {1152, 1253, 1728},
    {1152, 1254, 1728}, {1280, 1393, 1920}, {1280, 1394, 1920}};

// E-AC-3 audio blocks per frame, by number-of-blocks code
constexpr int kBlocksPerFrame[4] = {1, 2, 3, 6};

// Samples of an AC-3 frame: six blocks of 256
constexpr int AC3_FRAME_SAMPLES = 1536;

// Lookup table of the CRC-16 with the generator x^16 + x^15 + x^2 + 1, bits taken most significant first
struct CrcTable
{
    uint16_t value[256];
    constexpr CrcTable() : value()
    {
        for (int i = 0; i < 256; ++i)
        {
            unsigned crc = static_cast<unsigned>(i) << 8;
            for (int bit = 0; bit < 8; ++bit) crc = (crc & 0x8000) ? (crc << 1) ^ 0x8005 : crc << 1;
            value[i] = static_cast<uint16_t>(crc & 0xFFFF);
        }
    }
};
constexpr CrcTable kCrcTable;

bool hasAc3Sync(const uint8_t* p) { return p[0] == 0x0B && p[1] == 0x77; }

bool hasMajorSync(const uint8_t* p) { return p[0] == 0xF8 && p[1] == 0x72 && p[2] == 0x6F; }

// The E-AC-3 header fields that matter here, from the audio coding mode up to the additional information
struct Eac3Fields
{
    int acmod = 0;
    int lfeon = 0;
    int bsmod = 0;
    int dsurmod = 0;
    int objects = 0;  // object count of the extension marker, 0 when there is none
    bool mixInfo = false;
};

// Reads the fields with the reader placed on the audio coding mode. Throws BitStreamException where a field runs
// past the data. extChannels is set as soon as a channel map names channels beyond 5.1, so it stays set when a later
// field throws.
Eac3Fields readEac3Fields(BitStreamReader& reader, const int strmtyp, const int fscod, const int numblkscod,
                          bool& extChannels)
{
    Eac3Fields f;
    f.acmod = reader.getBits<int>(3);
    f.lfeon = reader.getBits<int>(1);
    reader.skipBits(5);  // bsid
    reader.skipBits(5);  // dialnorm
    if (reader.getBit())
        reader.skipBits(8);  // compr
    if (f.acmod == 0)
    {
        reader.skipBits(5);  // dialnorm2
        if (reader.getBit())
            reader.skipBits(8);  // compr2
    }
    if (strmtyp == 1 && reader.getBit())
    {
        const unsigned chanmap = reader.getBits(16);
        if (chanmap & 0x7FE0)
            extChannels = true;
    }
    if (reader.getBit())  // mixing metadata
    {
        if (f.acmod > 2)
            reader.skipBits(2);  // dmixmod
        if ((f.acmod & 1) && f.acmod > 2)
            reader.skipBits(6);  // ltrtcmixlev, lorocmixlev
        if (f.acmod & 4)
            reader.skipBits(6);  // ltrtsurmixlev, lorosurmixlev
        if (f.lfeon && reader.getBit())
            reader.skipBits(5);  // lfemixlevcod
        if (strmtyp == 0)
        {
            const bool pgmscle = reader.getBit();
            if (pgmscle)
                reader.skipBits(6);
            if (f.acmod == 0 && reader.getBit())
                reader.skipBits(6);  // pgmscl2
            const bool extpgmscle = reader.getBit();
            if (extpgmscle)
                reader.skipBits(6);
            const int mixdef = reader.getBits<int>(2);
            if (mixdef == 1)
                reader.skipBits(5);
            else if (mixdef == 2)
                reader.skipBits(12);
            else if (mixdef == 3)
            {
                const int fieldStart = reader.getBitsCount();
                const unsigned mixdeflen = reader.getBits(5);
                if (reader.getBit())  // mixdata2e
                {
                    reader.skipBits(5);          // premixcmpsel, drcsrc, premixcmpscl
                    for (int i = 0; i < 7; ++i)  // L, C, R, Ls, Rs, LFE and downmix scale factors
                        if (reader.getBit())
                            reader.skipBits(4);
                    if (reader.getBit())  // addche
                    {
                        for (int i = 0; i < 2; ++i)
                            if (reader.getBit())
                                reader.skipBits(4);
                    }
                }
                if (reader.getBit())  // mixdata3e
                {
                    reader.skipBits(5);  // spchdat
                    if (reader.getBit())
                    {
                        reader.skipBits(7);  // spchdat1, spchan1att
                        if (reader.getBit())
                            reader.skipBits(8);  // spchdat2, spchan2att
                    }
                }
                // The field is 8 x (mixdeflen + 2) bits from the first bit of mixdeflen, its parts included; where
                // the parts already run past that end, the walk goes on right after them
                const int fieldEnd = fieldStart + 8 * static_cast<int>(mixdeflen + 2);
                const int pos = reader.getBitsCount();
                if (pos < fieldEnd)
                    reader.skipBits(static_cast<unsigned>(fieldEnd - pos));
            }
            bool paninfoe = false;
            if (f.acmod < 2)
            {
                paninfoe = reader.getBit();
                if (paninfoe)
                    reader.skipBits(14);  // panmean, paninfo
                if (f.acmod == 0 && reader.getBit())
                    reader.skipBits(14);  // panmean2, paninfo2
            }
            if (reader.getBit())  // frame mixing configuration
            {
                if (numblkscod == 0)
                    reader.skipBits(5);
                else
                {
                    for (int blk = 0; blk < kBlocksPerFrame[numblkscod]; ++blk)
                        if (reader.getBit())
                            reader.skipBits(5);
                }
            }
            f.mixInfo = pgmscle || extpgmscle || mixdef > 0 || paninfoe;
        }
    }
    if (reader.getBit())  // informational metadata
    {
        f.bsmod = reader.getBits<int>(3);
        reader.skipBits(2);  // copyrightb, origbs
        if (f.acmod == 2)
        {
            f.dsurmod = reader.getBits<int>(2);
            reader.skipBits(2);  // dheadphonmod
        }
        if (f.acmod >= 6)
            reader.skipBits(2);  // dsurexmod
        if (reader.getBit())
            reader.skipBits(8);  // mixlevel, roomtyp, adconvtyp
        if (f.acmod == 0 && reader.getBit())
            reader.skipBits(8);  // mixlevel2, roomtyp2, adconvtyp2
        if (fscod < 3)
            reader.skipBits(1);  // sourcefscod
    }
    if (strmtyp == 0 && numblkscod != 3)
        reader.skipBits(1);  // convsync
    if (strmtyp == 2)
    {
        const bool blkid = numblkscod == 3 || reader.getBit();
        if (blkid)
            reader.skipBits(6);  // frmsizecod
    }
    if (reader.getBit())  // additional information
    {
        if (reader.getBits(6) == 1)  // two bytes
        {
            if (reader.getBits(8) == 0x01)
            {
                const unsigned count = reader.getBits(8);
                if (count >= 1 && count <= 16)
                    f.objects = static_cast<int>(count);
            }
        }
    }
    return f;
}
}  // namespace

// The frame at next, an E-AC-3 header behind an AC-3 frame, belongs to that frame as its core: a dependent frame
// (its extension) or an independent one of a further program, which plays beside it. An independent frame of the
// first program, and an AC-3 frame, begin a period of their own. A bsid above 16 is no E-AC-3 header but damaged
// bytes behind the frame: taken for its extension, the frame added no time, and the frame after the damage was stamped
// with its time.
static bool extendsCore(const uint8_t* next)
{
    const int bsid = next[5] >> 3;
    return bsid > 10 && bsid <= 16 && ((next[2] >> 6) == 1 || ((next[2] >> 3) & 7) != 0);
}

// ** DOWN-TO-AC3 MAKES AN AC-3 TRACK OF A TRUEHD ONE. ** With down-to-ac3 the reader still finds the lossless
// substream (m_true_hd_mode), as it must to step over its units, but what it hands on is the AC-3 core alone, so
// that is the codec the track holds. The TS and demux writers asked isTrueHD() && !getDownconvertToAC3() and were
// right; Matroska takes its CodecID from here, declared the core A_TRUEHD and, as an A_TRUEHD track sends its AC-3
// frames to a core track of their own and down-to-ac3 asks for none, wrote the track with no frame in it.
const CodecInfo& AC3Codec::getCodecInfo()
{
    if (m_true_hd_mode && !m_downconvertToAC3)
        return trueHDCodecInfo;
    if (isEAC3())
        return eac3CodecInfo;
    return ac3CodecInfo;
}

// True when the CRC-16 of the n bytes at p equals the big-endian 16-bit value in the two bytes behind them
bool AC3Codec::crcMatches(const uint8_t* p, const int n)
{
    unsigned crc = 0;
    for (int i = 0; i < n; ++i) crc = ((crc << 8) ^ kCrcTable.value[((crc >> 8) ^ p[i]) & 0xFF]) & 0xFFFF;
    return crc == (static_cast<unsigned>(p[n]) << 8 | p[n + 1]);
}

// Reads the header of the frame at frame, with the data held up to end, and sets the fields it gives
AC3Codec::HeaderCheck AC3Codec::readHeader(uint8_t* frame, const uint8_t* end)
{
    if (frame == nullptr || end - frame < 6)
        return HeaderCheck::needMore;
    if (!hasAc3Sync(frame))
        return HeaderCheck::notFrame;
    const int bsid = frame[5] >> 3;
    if (bsid > 16)
        return HeaderCheck::badId;
    m_bsid = static_cast<uint8_t>(bsid);

    if (bsid > 10)
    {
        // E-AC-3
        m_frame_size = (((frame[2] & 0x07) << 8 | frame[3]) + 1) * 2;
        if (m_frame_size < AC3_HEADER_LEN)
            return HeaderCheck::badSize;
        if (m_frame_size > end - frame)
            return HeaderCheck::needMore;
        if (!crcMatches(frame + 2, m_frame_size - 4))
            return HeaderCheck::badSum;
        const int strmtyp = frame[2] >> 6;
        m_strmtyp = static_cast<uint8_t>(strmtyp);
        if (strmtyp == 3)
            return HeaderCheck::notFrame;
        m_substreamid = (frame[2] >> 3) & 0x07;
        if (strmtyp == 0 && m_substreamid == 0)
            m_eac3FirstProgram = true;
        if (m_substreamid != 0 && strmtyp != 1 && m_eac3FirstProgram && !m_extraProgramReported && !m_testMode)
        {
            m_extraProgramReported = true;
            LTRACE(LT_WARN, 2,
                   "Warning: the E-AC-3 stream holds more than one program. Its times follow the first program; the "
                   "others are kept, and a player plays only the first.");
        }

        const int fscod = frame[4] >> 6;
        const int code2 = (frame[4] >> 4) & 0x03;
        int numblkscod;
        if (fscod == 3)
        {
            if (code2 == 3)
                return HeaderCheck::notFrame;
            m_sample_rate = kSampleRates[code2] / 2;
            numblkscod = 3;
        }
        else
        {
            m_sample_rate = kSampleRates[fscod];
            numblkscod = code2;
        }
        m_samples = kBlocksPerFrame[numblkscod] * 256;
        m_bit_rateExt = static_cast<uint32_t>(m_frame_size * m_sample_rate * 8 / m_samples);

        const bool firstProgram = strmtyp != 1 && m_substreamid == 0;
        if (firstProgram)
            startRatePeriod();
        m_periodRateSum += m_bit_rateExt;

        BitStreamReader reader;
        reader.setBuffer(frame, end);
        reader.skipBits(36);  // sync word, stream type, substream, size, rate codes
        const Eac3Fields f = readEac3Fields(reader, strmtyp, fscod, numblkscod, m_extChannelsExists);
        m_mixinfoexists = f.mixInfo;

        const int key = strmtyp * 8 + m_substreamid;
        if (countAtmosFrame(key))
        {
            if (m_atmosHits == 0)
            {
                if (f.objects > 0)
                {
                    m_jocSubstream = static_cast<uint8_t>(key);
                    m_jocObjects = static_cast<uint8_t>(f.objects);
                    m_atmosHits = 1;
                }
            }
            else if (key == m_jocSubstream)
            {
                if (f.objects != 0 && f.objects == m_jocObjects)
                    ++m_atmosHits;
                else
                {
                    m_jocObjects = static_cast<uint8_t>(f.objects);
                    m_atmosHits = f.objects > 0 ? 1 : 0;
                }
            }
            m_isAtmos = m_atmosHits >= ATMOS_MIN_HITS;
        }

        if (!m_layoutFromFrame && (firstProgram || !m_layoutStandIn))
        {
            m_acmod = static_cast<uint8_t>(f.acmod);
            m_lfeon = static_cast<uint8_t>(f.lfeon);
            m_bsmod = static_cast<uint8_t>(f.bsmod);
            m_fscod = static_cast<uint8_t>(fscod);
            m_dsurmod = static_cast<uint8_t>(f.dsurmod);
            m_channels = static_cast<uint8_t>(kChannelsByMode[f.acmod] + f.lfeon);
            m_layoutFromFrame = firstProgram;
            m_layoutStandIn = true;
        }
        return HeaderCheck::ok;
    }

    // AC-3
    const int fscod = frame[4] >> 6;
    m_fscod = static_cast<uint8_t>(fscod);
    if (fscod == 3)
        return HeaderCheck::badRate;
    const int frmsizecod = frame[4] & 0x3F;
    m_frmsizecod = frmsizecod;
    if (frmsizecod > 37)
        return HeaderCheck::badSize;
    m_frame_size = kFrameWords[frmsizecod][fscod] * 2;
    if (m_frame_size > end - frame)
        return HeaderCheck::needMore;
    if (!crcMatches(frame + 2, m_frame_size - 4))
        return HeaderCheck::badSum;

    m_bsidBase = static_cast<uint8_t>(bsid);
    m_strmtyp = 2;
    startRatePeriod();
    countAtmosFrame(ATMOS_AC3_KEY);
    m_samples = AC3_FRAME_SAMPLES;

    BitStreamReader reader;
    reader.setBuffer(frame + 5, end);
    reader.skipBits(5);  // bsid
    m_bsmod = reader.getBits<uint8_t>(3);
    m_acmod = reader.getBits<uint8_t>(3);
    if ((m_acmod & 1) && m_acmod != 1)
        reader.skipBits(2);  // cmixlev
    if (m_acmod & 4)
        reader.skipBits(2);  // surmixlev
    if (m_acmod == 2)
        m_dsurmod = reader.getBits<uint8_t>(2);
    m_lfeon = reader.getBits<uint8_t>(1);

    m_layoutFromFrame = true;
    m_channels = static_cast<uint8_t>(kChannelsByMode[m_acmod] + m_lfeon);

    const int shift = std::max(bsid, 8) - 8;
    m_halfratecod = static_cast<uint8_t>(shift);
    m_sample_rate = kSampleRates[fscod] >> shift;
    m_bit_rate = (kBitRatesKbps[frmsizecod >> 1] * 1000) >> shift;

    if (!m_testMode)
    {
        if (m_firstAc3Channels == 0)
        {
            m_firstAc3Channels = m_channels;
            m_firstAc3Rate = m_sample_rate;
        }
        else if ((m_channels != m_firstAc3Channels || m_sample_rate != m_firstAc3Rate) && !m_layoutChangeReported)
        {
            m_layoutChangeReported = true;
            LTRACE(LT_WARN, 2,
                   "Warning: the AC-3 stream changes from "
                       << static_cast<int>(m_firstAc3Channels) << " channels at " << m_firstAc3Rate << " Hz to "
                       << static_cast<int>(m_channels) << " channels at " << m_sample_rate
                       << " Hz. Every frame is kept; the description of the stream keeps the first layout.");
        }
    }
    return HeaderCheck::ok;
}

// returns frame length, or zero (error), or NOT_ENOUGH_BUFFER
int AC3Codec::frameSizeAt(const uint8_t* p, const uint8_t* end)
{
    if (end - p < 6 || p[0] != 0x0B || p[1] != 0x77)
        return 0;
    const int bsid = p[5] >> 3;
    if (bsid > 16)
        return 0;
    if (bsid > 10)  // E-AC-3: frmsiz, in 16 bit words less one
        return (((p[2] & 0x07) << 8 | p[3]) + 1) * 2;
    const int fscod = p[4] >> 6;
    const int frmsizecod = p[4] & 0x3f;
    if (fscod == 3 || frmsizecod > 37)
        return 0;
    return kFrameWords[frmsizecod][fscod] * 2;
}

int AC3Codec::decodeFrame(uint8_t* buf, uint8_t* end, int& skipBytes)
{
    try
    {
        int rez = 0;
        m_frameIsCore = false;
        m_frameDamaged = false;

        if (end - buf < 2)
            return NOT_ENOUGH_BUFFER;
        if (m_state != AC3State::stateDecodeAC3 && buf[0] == 0x0B && buf[1] == 0x77)
        {
            const HeaderCheck test = peekHeader(buf, end);
            if (test == HeaderCheck::needMore)
                return NOT_ENOUGH_BUFFER;
            if (test == HeaderCheck::ok)
                m_state = AC3State::stateDecodeAC3;
        }

        if (m_state == AC3State::stateDecodeAC3)
        {
            skipBytes = 0;
            const HeaderCheck err = readHeader(buf, end);

            if (err == HeaderCheck::needMore)
                return NOT_ENOUGH_BUFFER;

            if (err == HeaderCheck::badSum)
            {
                const int kept = keepDamagedFrame(buf, end);
                if (kept <= 0)
                    return kept;  // left out as before, or the next frame is not read yet
            }
            else if (err != HeaderCheck::ok)
                return 0;  // parse error
            else if (!m_testMode && m_goodHeaders.size() < MAX_GOOD_HEADERS)
            {
                const uint32_t key = headerKey(buf);
                if (std::find(m_goodHeaders.begin(), m_goodHeaders.end(), key) == m_goodHeaders.end())
                    m_goodHeaders.push_back(key);
            }

            m_frameDuration = (INTERNAL_PTS_FREQ * m_samples) / m_sample_rate;
            rez = m_frame_size;

            // In the Blu-ray DD+ arrangement every period is an AC-3 core frame followed by an
            // E-AC-3 frame, and the pair shares one timestamp. That was only known once the first
            // E-AC-3 frame had been read, so the first core frame took a whole frame's time for
            // itself and everything after it ran 32 ms late. Look at the frame behind it instead.
            if (m_bsid <= 10 && !m_bit_rateExt && end - buf >= m_frame_size + 6)
            {
                const uint8_t* next = buf + m_frame_size;
                m_nextFrameIsExt = next[0] == 0x0B && next[1] == 0x77 && extendsCore(next);
            }

            // ** AN AC-3 FRAME IS A CORE ONLY WHERE AN E-AC-3 FRAME OF ITS OWN FOLLOWS IT. ** Once an E-AC-3 frame was
            // read, every AC-3 frame was taken for the core of the next one and added no time: in a join of an E-AC-3
            // file and an AC-3 file, in that order, the times of the whole AC-3 part stood still and its sound was
            // muxed at the end of the first part. A core is followed by its extension or by a further program
            // (extendsCore); an AC-3 frame followed by an AC-3 frame or by an independent frame of the first program
            // keeps its time. The header behind it is waited for where the data read so far ends with the frame.
            // An AC-3 frame is the first program itself: the E-AC-3 frames of a further substream behind it keep the
            // time, as behind any core, also where an E-AC-3 stream in front of it in a join had a first program.
            if (m_bsid <= 10)
                m_eac3FirstProgram = false;
            m_noExtBehind = false;
            if (m_bsid <= 10 && m_bit_rateExt)
            {
                if (end - buf >= m_frame_size + 6)
                {
                    const uint8_t* next = buf + m_frame_size;
                    m_noExtBehind = next[0] == 0x0B && next[1] == 0x77 && !extendsCore(next);
                }
                else if (!getTestMode() && !m_dataEnds)
                    return NOT_ENOUGH_BUFFER;
            }
        }

        if (getTestMode() && !m_true_hd_mode)
        {
            uint8_t* trueHDData = buf + rez;
            if (end - trueHDData < 8)
                return NOT_ENOUGH_BUFFER;
            if (!hasAc3Sync(trueHDData) && hasMajorSync(trueHDData + 4))
            {
                if (end - trueHDData < 21)
                    return NOT_ENOUGH_BUFFER;
                m_true_hd_mode = mlp.decodeFrame(trueHDData, trueHDData + 21);
            }
            else if (rez > 0 && !hasAc3Sync(trueHDData))
                m_true_hd_mode = trueHDMajorSyncAhead(trueHDData, end);
        }

        if ((m_true_hd_mode))  // omit AC3+
        {
            uint8_t* trueHDData = buf + rez;
            if (end - trueHDData < 7)
                return NOT_ENOUGH_BUFFER;
            if (m_state == AC3State::stateDecodeAC3)
            {
                // check if it is a real HD frame

                if (trueHDData[0] != 0x0B || trueHDData[1] != 0x77 || !peekHeaderOk(trueHDData, end))
                {
                    m_waitMoreData = true;
                    m_state = AC3State::stateDecodeTrueHDFirst;
                }
                m_frameIsCore = true;
                return rez;
            }
            m_state = AC3State::stateDecodeTrueHD;
            int trueHDFrameLen = (trueHDData[0] & 0x0f) << 8;
            trueHDFrameLen += trueHDData[1];
            trueHDFrameLen *= 2;
            if (end - trueHDData < static_cast<int64_t>(trueHDFrameLen))
                return NOT_ENOUGH_BUFFER;
            if (!m_true_hd_mode)
            {
                m_true_hd_mode = mlp.decodeFrame(trueHDData, trueHDData + trueHDFrameLen);
            }
            uint8_t* nextFrame = trueHDData + trueHDFrameLen;

            // With down-to-ac3 the time of a period is added at its last TrueHD frame, the one a core frame follows,
            // so that is asked of the next header. A TrueHD frame that ends where the data read so far ends has no
            // header behind it yet, and taking that for "not the last" gave the period no time: the next core frame
            // got the time of the one before it, and every frame after it was 32 ms early. Where the data read ends
            // depends only on the read blocks, so it hit one source and not another. It waits for more data instead.
            if (m_downconvertToAC3 && !getTestMode() && end - nextFrame < 7)
                return NOT_ENOUGH_BUFFER;

            // A TrueHD frame that ends where the data read so far ends has nothing behind it yet: the two bytes of a
            // sync word were read beyond the data. Where the data ends inside the header behind it, the header is
            // tested once the rest of it is read.
            if (end - nextFrame >= 2 && nextFrame[0] == 0x0B && nextFrame[1] == 0x77)
            {
                const HeaderCheck next = peekHeader(nextFrame, end);
                if (next == HeaderCheck::needMore && !getTestMode() && !m_dataEnds)
                    return NOT_ENOUGH_BUFFER;
                if (next == HeaderCheck::ok)
                    m_waitMoreData = false;
            }

            // With down-to-ac3 a TrueHD frame is skipped: it gives no frame, only bytes to step over. The detection
            // takes a frame of no length for the end of a run of frames, so a raw file of TrueHD with its AC-3 core,
            // with down-to-ac3, was not recognised as TrueHD before the mux. Matroska, which has no other probe,
            // then read it as plain AC-3: every TrueHD frame was a bad frame, and the job was refused. In test mode
            // the frame is given as it is, as without down-to-ac3.
            if (m_downconvertToAC3 && !getTestMode())
            {
                skipBytes = trueHDFrameLen;
                return 0;
            }
            return trueHDFrameLen;
        }
        const int timecodeBlock = timecodeBlockAfter(buf + rez, end);
        if (timecodeBlock == NOT_ENOUGH_BUFFER)
            return NOT_ENOUGH_BUFFER;
        if (m_downconvertToAC3 && m_bsid > 10)
        {
            // Extracting the core means dropping the E-AC-3 frames and keeping the AC-3 ones
            // that are interleaved with them. A Dolby Digital Plus stream that has no AC-3 core
            // at all therefore loses EVERY frame and used to produce a 0 byte file while still
            // reporting success.
            // On the Blu-ray layout the core frame always precedes its extension, so reaching an
            // E-AC-3 frame with no core parsed yet means there is none. m_testMode excludes the
            // detection pass, which must stay non-fatal.
            if (m_bit_rate == 0 && !m_testMode)
                THROW(ERR_INVALID_CODEC_FORMAT,
                      "down-to-ac3: this Dolby Digital Plus track has no AC-3 core to extract, so there is "
                      "nothing to keep. Mux it without down-to-ac3 to pass the track through unchanged.")
            m_frameDamaged = false;           // a damaged E-AC-3 frame is stepped over as the others are, not kept
            skipBytes = rez + timecodeBlock;  // skip E-AC3 frame
            return 0;
        }
        skipBytes = timecodeBlock;
        return rez;
    }
    catch (BitStreamException&)
    {
        return NOT_ENOUGH_BUFFER;
    }
}

// ** TRUEHD IS FOUND BEHIND ANY AC-3 FRAME, NOT ONLY BEHIND THE FIRST. ** The check took a TrueHD track with its AC-3
// core (a disc's TrueHD) for TrueHD only when the unit right behind an AC-3 frame was a major sync, and that is so
// for the first frame of a track, as a track begins on a major sync, but seldom later: an AC-3 frame comes once in
// some forty units at 48 kHz, and a major sync is one unit in many. Every chain of frames found behind damage near
// the start (see SimplePacketizerReader::checkStream) began on a later frame, did not meet TrueHD, broke on the
// first unit behind its first frame, and the AC-3 reader turned the track down: the TrueHD track of a disc with
// its 3rd or 8th TS packet lost was listed as TrueHD without its core (A_MLP), which leaves the core out of the
// mux. Here the units behind the frame are walked by the length each gives, over the AC-3 frames between them, to
// the next major sync, which must decode. Lengths that do not chain, or data that ends first, are not TrueHD, as
// before. At most MAX_UNITS units are walked, so data that is not TrueHD costs little.
bool AC3Codec::trueHDMajorSyncAhead(const uint8_t* p, const uint8_t* end)
{
    static constexpr int MAX_UNITS = 512;
    for (int units = 0; units < MAX_UNITS && end - p >= 8; ++units)
    {
        if (hasAc3Sync(p))
        {
            const int frameLen = frameSizeAt(p, end);
            if (frameLen <= 0)
                return false;
            p += frameLen;
            continue;
        }
        const int unitLen = (((p[0] & 0x0f) << 8) | p[1]) * 2;
        if (unitLen < 8 || unitLen > end - p)
            return false;
        if (hasMajorSync(p + 4))
            return unitLen >= MLP_FULL_HEADER_LEN &&
                   mlp.decodeFrame(const_cast<uint8_t*>(p), const_cast<uint8_t*>(p) + unitLen);
        p += unitLen;
    }
    return false;
}

// ** A TIMECODE BLOCK BETWEEN THE FRAMES. **
// With their timecode option on, AC-3 encoders such as SurCode and the Dolby Media Encoder put 16 bytes in front of
// every AC-3 frame, or in front of each AC-3 core and the E-AC-3 frame that follows it: 01 10, the time stamp of the
// AC-3 standard's time stamp annex (hours, minutes, seconds and frames, the sample it refers to, a frame rate code),
// and two more bytes. The audio is the same as without them, but the frames were expected back to back, so such a
// file was not recognised at all. The block is left out: it is taken only where it is followed by the sync word of
// the next frame, so audio that merely happens to hold 01 10 there is read as before.
int AC3Codec::timecodeBlockAfter(const uint8_t* next, const uint8_t* end)
{
    static constexpr int BLOCK_SIZE = 16;
    if (end - next < 2 || next[0] != 0x01 || next[1] != 0x10)
        return 0;
    if (end - next < BLOCK_SIZE + 2)
        return NOT_ENOUGH_BUFFER;
    if (next[BLOCK_SIZE] != 0x0B || next[BLOCK_SIZE + 1] != 0x77)
        return 0;
    if (!m_timecodeBlockSaid && !m_testMode)
    {
        m_timecodeBlockSaid = true;
        LTRACE(LT_INFO, 2, "AC-3: a 16 byte timecode block in front of the frames is left out");
    }
    return BLOCK_SIZE;
}

// What a frame's header says it is, from the bytes that tell a frame of one stream from another: AC-3 by its rate and
// size code, bsid, bsmod and channel mode; E-AC-3 by its stream type, substream, size, rate, blocks, channel mode, LFE
// and bsid. The check sum covers these bytes too, so they can be the damaged ones: the key is no proof alone, and the
// next frame where the size says is the other half.
uint32_t AC3Codec::headerKey(const uint8_t* buf)
{
    // Every bit of the 29 of E-AC-3 is kept, beside the flag of the kind: a key that lost the top bit of byte 2 gave a
    // dependent frame (stream type 1) and one of the reserved type 3 the same key
    if ((buf[5] >> 3) > 10)
        return 0x80000000u | static_cast<uint32_t>(buf[2]) << 21 | static_cast<uint32_t>(buf[3]) << 13 |
               static_cast<uint32_t>(buf[4]) << 5 | static_cast<uint32_t>(buf[5] >> 3);
    return static_cast<uint32_t>(buf[4]) << 16 | static_cast<uint32_t>(buf[5]) << 8 | (buf[6] & 0xE0);
}

int AC3Codec::keepDamagedFrame(const uint8_t* buf, const uint8_t* end)
{
    if (!m_keepDamaged || m_testMode || m_true_hd_mode || (m_bsid > 10 && (buf[2] >> 6) == 3) ||
        std::find(m_goodHeaders.begin(), m_goodHeaders.end(), headerKey(buf)) == m_goodHeaders.end())
        return 0;
    const uint8_t* next = buf + m_frame_size;
    // a frame of a burst, all there, with nothing behind it yet (m_lengthGiven): kept, also as the last of the data
    const bool alone = m_lengthGiven && next <= end && end - next < 2;
    // At the end of the data no frame follows, and the last frame shifts nothing behind it: it is left out as before.
    // Waiting for more there would have the end of the stream send it as it is, unchecked and unsaid.
    if (end - next < 2 && !alone)
        return m_dataEnds ? 0 : NOT_ENOUGH_BUFFER;
    if (!alone && (next[0] != 0x0B || next[1] != 0x77))
    {
        if (next[0] != 0x01 || next[1] != 0x10)
            return 0;
        if (end - next < 18)
            return m_dataEnds ? 0 : NOT_ENOUGH_BUFFER;
        if (next[16] != 0x0B || next[17] != 0x77)
            return 0;
    }
    // What readHeader sets behind the check sum and the frame's timing asks for, from this frame's own header: the
    // frame read before it can be of another kind (the E-AC-3 frame in front of a core, the dependent frame in front
    // of an independent one, the last frame of another file of a join)
    if (m_bsid > 10)
    {
        m_strmtyp = buf[2] >> 6;
        m_substreamid = (buf[2] >> 3) & 7;
        const int fscod = buf[4] >> 6;
        const int numblkscod = fscod == 3 ? 3 : (buf[4] >> 4) & 3;
        if (fscod == 3 && ((buf[4] >> 4) & 3) == 3)
            return 0;
        m_sample_rate = fscod == 3 ? kSampleRates[(buf[4] >> 4) & 3] / 2 : kSampleRates[fscod];
        m_samples = kBlocksPerFrame[numblkscod] << 8;
        m_bit_rateExt = m_frame_size * m_sample_rate * 8 / m_samples;
        if (m_strmtyp != 1 && m_substreamid == 0)
            startRatePeriod();
        m_periodRateSum += m_bit_rateExt;
    }
    else
    {
        m_bsidBase = m_bsid;
        m_strmtyp = 2;
        startRatePeriod();
        m_samples = AC3_FRAME_SAMPLES;
        m_halfratecod = std::max<int>(m_bsid, 8) - 8;
        m_sample_rate = kSampleRates[m_fscod] >> m_halfratecod;
        m_bit_rate = (kBitRatesKbps[m_frmsizecod >> 1] * 1000) >> m_halfratecod;
    }
    m_frameDamaged = true;
    return m_frame_size;
}

// Looks at the first 7 bytes of the frame at frame, read only up to end, without the check sum; changes no field
AC3Codec::HeaderCheck AC3Codec::peekHeader(uint8_t* frame, uint8_t* end) const
{
    if (frame == nullptr || end - frame < AC3_HEADER_LEN)
        return HeaderCheck::needMore;
    if (!hasAc3Sync(frame))
        return HeaderCheck::notFrame;
    if ((frame[5] >> 3) > 10 || m_bsid > 10)
        return HeaderCheck::notFrame;
    if ((frame[4] >> 6) == 3)
        return HeaderCheck::badRate;
    if ((frame[4] & 0x3F) > 37)
        return HeaderCheck::badSize;
    return HeaderCheck::ok;
}

bool AC3Codec::peekHeaderOk(uint8_t* frame, uint8_t* end) const { return peekHeader(frame, end) == HeaderCheck::ok; }

uint64_t AC3Codec::getFrameDuration() const
{
    // EAC3 dependent frame : wait for next independent frame
    if (!m_bit_rate && m_strmtyp == 1)
        return 0;

    // A further independent program of E-AC-3 plays at the same time as the first: every one of its frames moved the
    // time on as well, and a stream of two programs lasted twice its length. Behind an AC-3 core the E-AC-3 frames
    // keep the time, whatever their substream.
    if (m_bsid > 10 && m_strmtyp != 1 && m_substreamid != 0 && m_eac3FirstProgram)
        return 0;

    // AC3 frame in AC3/EAC3 stream: wait for EAC3 frame
    if ((m_bit_rateExt || m_nextFrameIsExt) && m_bsid <= 10 && !m_noExtBehind)
        return 0;

    // Interleaved AC3/TrueHD: wait for end of True HD frame
    if (m_waitMoreData)
        return 0;

    // OK to increment PTS
    return m_frameDuration;
}

// A mux describes the stream at its first frame, when the codec has read that frame alone. For E-AC-3 7.1 without an
// AC-3 core, an independent frame and a dependent one in each period, the "Decoding" line gave the rate of the first,
// 640 kbps for a stream of 1664, where the listing gives the whole. The frames of the first period are in the data read
// already: their rates are read from their headers here, without the codec's state, and the line gives the same rate
// as the listing. Data that ends before the period does gives what it holds. A stream that begins with an AC-3 frame
// is described as before: 0 is returned for it.
// ** THE PERIOD BEGINS AT INDEPENDENT SUBSTREAM 0. ** A stream cut so that it starts with dependent frames, or with
// a frame of a further program, gave the rate of those frames up to the first frame of substream 0: 1024 kbps for a
// 7.1 stream of 1664 that starts on its dependent frame, 21504 for one that starts with 21 of them. The period read
// is the first one that begins at a frame of substream 0, as the listing reads it. Where no such frame comes before
// an AC-3 frame or the end of the data, the frames are read from the first as before.
uint32_t AC3Codec::periodRateAhead(const uint8_t* frame, const uint8_t* end)
{
    for (const uint8_t* p = frame; end - p >= 6 && p[0] == 0x0B && p[1] == 0x77;)
    {
        const int bsid = p[5] >> 3;
        if (bsid <= 10 || bsid > 16)
            break;
        if (p[2] >> 6 != 1 && (p[2] >> 3 & 7) == 0)
        {
            frame = p;
            break;
        }
        p += (((p[2] & 0x07) << 8 | p[3]) + 1) << 1;
    }
    uint32_t sum = 0;
    for (const uint8_t* p = frame; end - p >= 6 && p[0] == 0x0B && p[1] == 0x77;)
    {
        const int bsid = p[5] >> 3;
        int size;
        if (bsid > 10 && bsid <= 16)
        {
            const int strmtyp = p[2] >> 6;
            const int substreamid = p[2] >> 3 & 7;
            if (p != frame && strmtyp != 1 && substreamid == 0)
                break;  // the next period
            size = (((p[2] & 0x07) << 8 | p[3]) + 1) << 1;
            const int fscod = p[4] >> 6;
            const int code2 = p[4] >> 4 & 3;
            if (fscod == 3 && code2 == 3)
                break;
            const int rate = fscod == 3 ? kSampleRates[code2] / 2 : kSampleRates[fscod];
            const int samples = kBlocksPerFrame[fscod == 3 ? 3 : code2] << 8;
            sum += static_cast<uint32_t>(static_cast<int64_t>(size) * rate * 8 / samples);
        }
        else
            break;
        p += size;
    }
    return sum;
}

// ** ATMOS AS THE LISTING FINDS IT. ** The codec of a mux has decoded the first frames more than once by then (the
// descriptor, then the mux from the first frame), or only the first one (Matroska): what it says of JOC depends on the
// route, and a stream with the marker in its first two frames alone was "ATMOS (JOC)" on the "Decoding" line of a TS
// while the listing said E-AC-3. The frames ahead in the data read are probed here by atmosAhead, as the listing
// probes them. Data that holds fewer frames than the probe needs keeps what the codec has.
const std::string AC3Codec::describeAt(const uint8_t* frame, const uint8_t* end)
{
    m_periodRateGiven = periodRateAhead(frame, end);
    const bool isAtmos = m_isAtmos;
    const uint8_t jocObjects = m_jocObjects;
    if (!m_true_hd_mode)
        atmosAhead(frame, end);
    std::string info = getStreamInfo();
    m_periodRateGiven = 0;
    m_isAtmos = isAtmos;
    m_jocObjects = jocObjects;
    return info;
}

// The probe of the listing and of the "Decoding" line: each frame once and in order, from the first, by a codec of
// its own, so both say the same of the same data. It stops at the first frame that does not read. A frame that passes
// its check sum can still hold fields that run past the data read (a made or damaged one), and its bit reader then
// throws: that ends the probe with nothing found, and never the mux.
bool AC3Codec::atmosAhead(const uint8_t* frame, const uint8_t* end)
{
    if (frame == nullptr)
        return false;
    AC3Codec ahead;
    ahead.m_testMode = true;
    auto p = const_cast<uint8_t*>(frame);
    try
    {
        // A probe ends at the latest when each substream and the AC-3 frames have given ATMOS_PROBE_FRAMES - 1 frames
        constexpr int MAX_FRAMES = (ATMOS_AC3_KEY + 1) * (ATMOS_PROBE_FRAMES - 1) + 1;
        for (int n = 0;
             n < MAX_FRAMES && !ahead.m_atmosProbed && p < end && ahead.readHeader(p, end) == HeaderCheck::ok; ++n)
            p += ahead.m_frame_size;
    }
    catch (BitStreamException&)
    {
        return false;
    }
    if (!ahead.m_atmosProbed)
        return false;
    m_isAtmos = ahead.m_isAtmos;
    m_jocObjects = ahead.m_jocObjects;
    return true;
}

// ** THE PROBE ENDS AT A NUMBER OF FRAMES OF ONE SUBSTREAM, NOT OF ALL. ** It ended after ATMOS_PROBE_FRAMES frames of
// any kind, so a 7.1 stream of an independent frame and seven dependent ones in each period gave a dependent substream
// that carries the marker one frame in the probe, and two that agree were out of reach. The frames are counted by
// substream (AC-3 frames apart), and the probe ends when one of them has given ATMOS_PROBE_FRAMES: about that many
// periods, whatever the stream is made of. A stream of one substream is probed on the same frames as before.
bool AC3Codec::countAtmosFrame(const int key)
{
    if (m_atmosProbed || key < 0 || key > ATMOS_AC3_KEY)
        return false;
    if (++m_atmosFramesSeen[key] >= ATMOS_PROBE_FRAMES)
        m_atmosProbed = true;
    return true;
}

const std::string AC3Codec::getStreamInfo()
{
    std::ostringstream str;
    std::string hd_type;
    if (mlp.m_subType == MlpSubType::stTRUEHD)
        hd_type = "TRUE-HD";
    else
        hd_type = (mlp.m_subType == MlpSubType::stMLP) ? "MLP" : "UNKNOWN";

    if (m_true_hd_mode)
    {
        if (isEAC3())
            str << "E";
        str << "AC3 core + ";
        str << hd_type;
        if (mlp.m_substreams == 4)
            str << " + ATMOS";
        str << ". ";

        str << "Peak bitrate: " << mlp.m_bitrate / 1000 << "Kbps (core " << m_bit_rate / 1000 << "Kbps) ";
        str << "Sample Rate: " << mlp.m_samplerate / 1000 << "KHz ";
        if (m_sample_rate != mlp.m_samplerate)
            str << " (core " << m_sample_rate / 1000 << "Khz) ";
    }
    else
    {
        if (isEAC3())
            str << "EAC3 ";
        if (m_isAtmos)
        {
            // Name the carriage, and say how many objects. This is joint object coding, which is
            // how Atmos travels in E-AC-3 and is a different thing from the Atmos substream of a
            // TrueHD track, even though both used to print the same three words.
            str << "+ ATMOS (JOC";
            if (m_jocObjects > 0)
                str << ", " << static_cast<int>(m_jocObjects) << " objects";
            str << "), ";
        }

        const uint32_t eac3Rate = m_periodRateGiven ? m_periodRateGiven : m_periodRate ? m_periodRate : m_periodRateSum;
        str << "Bitrate: " << (m_bit_rate + eac3Rate) / 1000 << "Kbps ";
        if (m_bit_rateExt)
            str << "(core " << m_bit_rate / 1000 << "Kbps) ";
        str << "Sample Rate: " << m_sample_rate / 1000 << "KHz ";
    }

    str << "Channels: ";
    int channels = m_channels;
    if (m_extChannelsExists)
        channels += 2;
    if (mlp.m_channels)
        channels = mlp.m_channels;

    if (m_lfeon)
        str << channels - 1 << ".1";
    else
        str << channels;
    return str.str();
}

uint8_t* AC3Codec::findFrame(uint8_t* buffer, const uint8_t* end)
{
    if (buffer == nullptr)
        return nullptr;
    uint8_t* curBuf = buffer;
    while (curBuf < end - 1)
    {
        if (*curBuf == 0x0B && curBuf[1] == 0x77)
            return curBuf;
        curBuf++;
    }
    return nullptr;
}
