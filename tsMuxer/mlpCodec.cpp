// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "mlpCodec.h"

#include <cstddef>

#include "vod_common.h"

namespace
{
constexpr uint8_t TYPE_TRUEHD = 0xBA;
constexpr uint8_t TYPE_MLP = 0xBB;
constexpr unsigned SIGNATURE = 0xB752;
constexpr int MAX_CHANNELS_8CH = 8;
constexpr int MAX_CHANNELS_6CH = 6;
constexpr int MAX_SUBSTREAMS = 4;
constexpr int BITS_8CH_ASSIGNMENT = 13;
constexpr int BITS_6CH_ASSIGNMENT = 5;

// Number of channels that each assignment bit stands for, least significant bit first.
constexpr uint8_t ASSIGNMENT_WEIGHTS[BITS_8CH_ASSIGNMENT] = {2, 1, 1, 2, 2, 2, 2, 1, 1, 2, 2, 1, 1};

// Number of channels for each MLP arrangement code. Codes without an arrangement give 0.
constexpr uint8_t MLP_CHANNELS[32] = {1, 2, 3, 4, 3, 4, 5, 3, 4, 5, 4, 5, 6, 4, 5, 4,
                                      5, 6, 5, 5, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

// Number of bytes in [start, end). A null pointer or an end before the start counts as no data.
ptrdiff_t bytesLeft(const uint8_t* start, const uint8_t* end)
{
    if (start == nullptr || end == nullptr || end <= start)
        return 0;
    return end - start;
}

bool isMajorSync(const uint8_t* unit) { return unit[4] == 0xF8 && unit[5] == 0x72 && unit[6] == 0x6F; }

unsigned read16(const uint8_t* p) { return (static_cast<unsigned>(p[0]) << 8) | p[1]; }

uint32_t read32(const uint8_t* p) { return (static_cast<uint32_t>(read16(p)) << 16) | read16(p + 2); }

int countChannels(const unsigned assignment, const int bits)
{
    int count = 0;
    for (int i = 0; i < bits; ++i)
    {
        if ((assignment >> i) & 1)
            count += ASSIGNMENT_WEIGHTS[i];
    }
    return count;
}
}  // namespace

uint8_t* TrueHdHeader::findUnit(uint8_t* start, const uint8_t* end)
{
    for (ptrdiff_t left = bytesLeft(start, end); left >= TRUEHD_SHORT_HEADER_SIZE; --left, ++start)
    {
        if (isMajorSync(start))
            return start;
    }
    return nullptr;
}

int TrueHdHeader::unitLength(const uint8_t* unit) { return static_cast<int>(read16(unit) & 0x0FFF) * 2; }

int TrueHdHeader::sampleRateFromCode(const int code)
{
    switch (code)
    {
    case 0:
        return 48000;
    case 1:
        return 96000;
    case 2:
        return 192000;
    case 8:
        return 44100;
    case 9:
        return 88200;
    case 10:
        return 176400;
    default:
        return 0;
    }
}

bool TrueHdHeader::checkUnit(uint8_t* unit, uint8_t* end)
{
    if (bytesLeft(unit, end) < TRUEHD_FULL_HEADER_SIZE)
        return false;

    if (!isMajorSync(unit))
        return checkMinorSyncParity(unit, end);

    const uint8_t type = unit[7];
    if (type != TYPE_TRUEHD && type != TYPE_MLP)
        return false;

    const bool isTrueHd = type == TYPE_TRUEHD;
    subType = isTrueHd ? TrueHdSubType::TrueHD : TrueHdSubType::MLP;

    // TrueHD: rate code 4, multichannel type 2, unused 6, 6-channel assignment 5, unused 2, 8-channel assignment 13.
    // MLP: unused 8, rate code 4, unused 15, channel arrangement 5.
    const uint32_t format = read32(unit + 8);
    const int rateCode = static_cast<int>((format >> (isTrueHd ? 28 : 20)) & 0x0F);
    sampleRate = sampleRateFromCode(rateCode);
    if (sampleRate == 0)
        return false;

    if (isTrueHd)
    {
        if (((format >> 26) & 0x03) != 0)
            return false;

        const unsigned assignment6 = (format >> 15) & 0x1F;
        const unsigned assignment8 = format & 0x1FFF;
        const bool use8 = assignment8 != 0;
        const int count =
            use8 ? countChannels(assignment8, BITS_8CH_ASSIGNMENT) : countChannels(assignment6, BITS_6CH_ASSIGNMENT);
        channels = static_cast<uint8_t>(count);
        if (count > (use8 ? MAX_CHANNELS_8CH : MAX_CHANNELS_6CH))
            return false;
    }
    else
    {
        channels = MLP_CHANNELS[format & 0x1F];
    }

    samplesPerUnit = 40 << (rateCode & 0x07);

    if (read16(unit + 12) != SIGNATURE)
        return false;

    // The peak data rate is in 1/16 bit per sample. The product is kept to 32 bits and then taken as signed, so a
    // large peak value at a high sample rate wraps. The shift rounds down, also for a negative value.
    const uint32_t peakRate = read16(unit + 18) & 0x7FFF;
    const uint32_t scaledRate = peakRate * static_cast<uint32_t>(sampleRate) + 8;
    bitRate = static_cast<int32_t>(scaledRate) >> 4;

    substreamCount = static_cast<uint8_t>(unit[20] >> 4);
    return substreamCount <= MAX_SUBSTREAMS;
}

bool TrueHdHeader::checkMinorSyncParity(const uint8_t* unit, uint8_t* end) const
{
    if (substreamCount == 0)
        return false;

    const ptrdiff_t size = bytesLeft(unit, end);
    ptrdiff_t pos = 4;
    if (size < pos)
        return false;

    unsigned parity = read16(unit) ^ read16(unit + 2);
    for (int i = 0; i < substreamCount; ++i)
    {
        if (size - pos < 2)
            return false;
        // The top bit of a directory entry says that two more bytes follow.
        const bool isLongEntry = (unit[pos] & 0x80) != 0;
        parity ^= read16(unit + pos);
        pos += 2;

        if (isLongEntry)
        {
            if (size - pos < 2)
                return false;
            parity ^= read16(unit + pos);
            pos += 2;
        }
    }

    // Fold the two byte columns into one byte, then compare its two halves.
    parity ^= parity >> 8;
    return ((parity ^ (parity >> 4)) & 0x0F) == 0x0F;
}

// ** BEFORE THE FIRST MAJOR SYNC A UNIT IS NOT KNOWN BY ITS LENGTH ALONE. ** Almost any two bytes give a length: after
// lost data, or at a start inside a unit, chains of false units were taken, up to 15 s long, over the major syncs
// that came. A unit is one there whose minor sync fits a count of substreams (1 to 4) and that a frame follows: an
// AC-3 frame, a major sync, or a unit whose minor sync fits the same count.
int64_t TrueHdHeader::unitBeforeSync(const uint8_t* const buffer, const uint8_t* const end)
{
    const int len = unitLength(buffer);
    if (len < 8)
        return 0;
    const bool held = end - buffer >= len + TRUEHD_FULL_HEADER_SIZE;
    bool cut = false;  // a count fits, and the bytes end before the frame behind the unit
    for (uint8_t count = 1; count <= 4; ++count)
    {
        TrueHdHeader check;
        check.substreamCount = count;
        if (!check.checkMinorSyncParity(buffer, const_cast<uint8_t*>(end)))
            continue;
        if (!held)
        {
            cut = true;
            continue;
        }
        const uint8_t* const next = buffer + len;
        if ((next[0] == 0x0B && next[1] == 0x77) || (next[4] == 0xF8 && next[5] == 0x72 && next[6] == 0x6F) ||
            check.checkMinorSyncParity(next, const_cast<uint8_t*>(end)))
            return len;
    }
    return cut ? -1 : 0;
}

// ** A WALK OVER THE UNITS TAKES THE SUBSTREAMS FROM THE MAJOR SYNCS IT PASSES. ** The parity of a minor sync covers
// the header of each substream, so it holds only with the count of the major sync in front of it. The walk checks a
// minor sync with the count of the last major sync it passed, and before the first one with the count the reader
// holds. The reader of TrueHD with its AC-3 core holds the count of the first major sync of the job, which can be that
// of an earlier file of a join: such a count is not trusted, and where it does not fit, a count that fits the unit
// and the one behind it is taken instead. Where none fits, no unit begins there (0).
int64_t TrueHdHeader::walkUnit(const uint8_t* const buffer, const uint8_t* const end, const uint8_t known,
                               const bool trusted)
{
    const int len = unitLength(buffer);
    if (len < 8)
        return 0;
    if (buffer[4] == 0xF8 && buffer[5] == 0x72 && buffer[6] == 0x6F && (buffer[7] == 0xBA || buffer[7] == 0xBB))
    {
        TrueHdHeader sync;
        if (sync.checkUnit(const_cast<uint8_t*>(buffer), const_cast<uint8_t*>(end)))
            *this = sync;
        return len;
    }
    TrueHdHeader check;
    check.substreamCount = substreamCount != 0 ? substreamCount : known;
    if (check.substreamCount == 0)
        return -1;
    if (check.checkMinorSyncParity(buffer, const_cast<uint8_t*>(end)))
        return len;
    if (trusted)
        return 0;
    const uint8_t* const next = buffer + len;
    for (uint8_t count = 1; count <= 4; ++count)
    {
        check.substreamCount = count;
        if (count == substreamCount || count == known ||
            !check.checkMinorSyncParity(buffer, const_cast<uint8_t*>(end)) || end - next < TRUEHD_FULL_HEADER_SIZE)
            continue;
        if ((next[0] == 0x0B && next[1] == 0x77) || (next[4] == 0xF8 && next[5] == 0x72 && next[6] == 0x6F) ||
            check.checkMinorSyncParity(next, const_cast<uint8_t*>(end)))
        {
            substreamCount = count;
            return len;
        }
    }
    return 0;
}

uint64_t TrueHdHeader::unitDuration() const
{
    if (sampleRate <= 0)
        return 0;
    return static_cast<uint64_t>(INTERNAL_PTS_FREQ * samplesPerUnit / sampleRate);
}
