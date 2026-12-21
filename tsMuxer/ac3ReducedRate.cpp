// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#include "ac3ReducedRate.h"

#include <array>

namespace
{
constexpr std::array<uint32_t, 3> SAMPLE_RATES{48000, 44100, 32000};

// Kilobits per second; two neighbouring frame size codes share one entry.
constexpr std::array<uint32_t, 19> BIT_RATES{32,  40,  48,  56,  64,  80,  96,  112, 128, 160,
                                             192, 224, 256, 320, 384, 448, 512, 576, 640};

constexpr unsigned LAST_FULL_RATE_BSID = 8;
constexpr unsigned LAST_AC3_BSID = 10;
}  // namespace

Ac3Rates ac3Rates(const unsigned fscod, const unsigned frmsizecod, const unsigned bsid) noexcept
{
    if (bsid > LAST_AC3_BSID)
        return {Ac3RateStatus::OtherSyntax, 0, 0};
    if (fscod >= SAMPLE_RATES.size())
        return {Ac3RateStatus::BadSampleRate, 0, 0};
    if (frmsizecod / 2 >= BIT_RATES.size())
        return {Ac3RateStatus::BadFrameSize, 0, 0};

    // Every step above the last full rate value halves both rates. All divisions here are exact.
    const unsigned halvings = bsid > LAST_FULL_RATE_BSID ? bsid - LAST_FULL_RATE_BSID : 0;
    return {Ac3RateStatus::Ok, SAMPLE_RATES[fscod] >> halvings, (BIT_RATES[frmsizecod / 2] * 1000) >> halvings};
}
