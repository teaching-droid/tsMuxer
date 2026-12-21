// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#ifndef IEEE_FLOAT_H_
#define IEEE_FLOAT_H_

#include <bit>
#include <cstdint>
#include <limits>

// Turns the raw bits of an IEEE 754 number into the number. Every bit pattern has a result: both zeros keep their
// sign, and subnormals, infinities and NaN come out as such.

static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == sizeof(uint64_t));
static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == sizeof(uint32_t));

[[nodiscard]] constexpr double doubleFromBits(const uint64_t bits) noexcept { return std::bit_cast<double>(bits); }

[[nodiscard]] constexpr float floatFromBits(const uint32_t bits) noexcept { return std::bit_cast<float>(bits); }

#endif  // IEEE_FLOAT_H_
