// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#ifndef AC3_REDUCED_RATE_H_
#define AC3_REDUCED_RATE_H_

#include <cstdint>

// Sample rate and bit rate of an AC-3 frame, including the streams that run at half or quarter rate.

enum class Ac3RateStatus : uint8_t
{
    Ok,
    OtherSyntax,    // bsid above 10: the frame does not have the AC-3 header layout
    BadSampleRate,  // fscod is not one of the three defined codes
    BadFrameSize    // frmsizecod is above the last defined code
};

struct Ac3Rates
{
    Ac3RateStatus status = Ac3RateStatus::Ok;
    uint32_t sampleRate = 0;  // samples per second, 0 unless the status is Ok
    uint32_t bitRate = 0;     // bits per second, 0 unless the status is Ok
};

// bsid 0 to 8 gives the full rates, 9 the half and 10 the quarter of both rates.
// The length of a frame in bytes does not depend on bsid.
[[nodiscard]] Ac3Rates ac3Rates(unsigned fscod, unsigned frmsizecod, unsigned bsid) noexcept;

#endif  // AC3_REDUCED_RATE_H_
