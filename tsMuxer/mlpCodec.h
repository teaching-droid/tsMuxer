// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MLP_CODEC_H_
#define MLP_CODEC_H_

#include <cstdint>

// Bytes needed to recognise the start of a unit that has a major sync.
static constexpr int TRUEHD_SHORT_HEADER_SIZE = 7;
// Bytes needed to check a unit.
static constexpr int TRUEHD_FULL_HEADER_SIZE = 21;

enum class TrueHdSubType
{
    Unknown,
    TrueHD,
    MLP
};

// Reads the header of TrueHD and MLP access units. The result fields keep their values from one unit to the next.
class TrueHdHeader
{
   public:
    TrueHdHeader() = default;

    // Finds the first unit with a major sync in [start, end). Gives nullptr when there is none.
    static uint8_t* findUnit(uint8_t* start, const uint8_t* end);

    // Length in bytes written in the first two bytes of a unit. Both bytes must be readable.
    static int unitLength(const uint8_t* unit);

    // Checks the unit at the given position. A major sync updates the result fields, and the fields read before a
    // fault was found stay updated when the result is false. A unit without a major sync changes no field.
    bool checkUnit(uint8_t* unit, uint8_t* end);

    // Checks the parity of the unit header and the substream directory. Uses only substreamCount and does not look
    // for a major sync.
    bool checkMinorSyncParity(const uint8_t* unit, uint8_t* end) const;

    // The length of the access unit at buffer (TRUEHD_FULL_HEADER_SIZE bytes of it held) as a walk over the units reads
    // it: this codec holds the last major sync the walk passed, known the substream count the reader holds (trusted:
    // that of the last major sync it decoded). 0 where no unit begins there, -1 where the walk cannot tell.
    int64_t walkUnit(const uint8_t* buffer, const uint8_t* end, uint8_t known, bool trusted);

    // The length of a unit at buffer (TRUEHD_FULL_HEADER_SIZE bytes of it held) where no major sync was read yet: one
    // whose minor sync fits a count of substreams and that a frame follows. 0 where none begins there, -1 where the
    // bytes end before the frame behind it.
    static int64_t unitBeforeSync(const uint8_t* buffer, const uint8_t* end);

    // Duration of one unit in INTERNAL_PTS_FREQ ticks, 0 while the sample rate is not known.
    [[nodiscard]] uint64_t unitDuration() const;

    uint8_t channels = 0;
    int samplesPerUnit = 0;
    int sampleRate = 0;
    int bitRate = 0;
    uint8_t substreamCount = 0;
    TrueHdSubType subType = TrueHdSubType::Unknown;

   private:
    static int sampleRateFromCode(int code);
};

#endif  // MLP_CODEC_H_
