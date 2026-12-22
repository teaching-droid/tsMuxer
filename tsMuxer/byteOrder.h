// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#ifndef BYTE_ORDER_H_
#define BYTE_ORDER_H_

#include <cstdint>

// Numbers in a stream of bytes, at any address. BE: the highest byte comes first. LE: the lowest byte comes first.
// Each function reads or writes exactly as many bytes as its number of bits says.

constexpr uint16_t loadBE16(const uint8_t* in) noexcept
{
    return static_cast<uint16_t>((uint32_t{in[0]} << 8) | in[1]);
}

constexpr uint32_t loadBE24(const uint8_t* in) noexcept
{
    return (uint32_t{in[0]} << 16) | (uint32_t{in[1]} << 8) | in[2];
}

constexpr uint32_t loadBE32(const uint8_t* in) noexcept
{
    return (uint32_t{in[0]} << 24) | (uint32_t{in[1]} << 16) | (uint32_t{in[2]} << 8) | in[3];
}

constexpr uint64_t loadBE64(const uint8_t* in) noexcept { return (uint64_t{loadBE32(in)} << 32) | loadBE32(in + 4); }

constexpr uint16_t loadLE16(const uint8_t* in) noexcept
{
    return static_cast<uint16_t>((uint32_t{in[1]} << 8) | in[0]);
}

constexpr uint32_t loadLE32(const uint8_t* in) noexcept
{
    return (uint32_t{in[3]} << 24) | (uint32_t{in[2]} << 16) | (uint32_t{in[1]} << 8) | in[0];
}

constexpr void storeBE16(uint8_t* out, const uint16_t value) noexcept
{
    out[0] = static_cast<uint8_t>(value >> 8);
    out[1] = static_cast<uint8_t>(value);
}

// Writes the low 24 bits; the high 8 bits are left out.
constexpr void storeBE24(uint8_t* out, const uint32_t value) noexcept
{
    out[0] = static_cast<uint8_t>(value >> 16);
    out[1] = static_cast<uint8_t>(value >> 8);
    out[2] = static_cast<uint8_t>(value);
}

constexpr void storeBE32(uint8_t* out, const uint32_t value) noexcept
{
    out[0] = static_cast<uint8_t>(value >> 24);
    out[1] = static_cast<uint8_t>(value >> 16);
    out[2] = static_cast<uint8_t>(value >> 8);
    out[3] = static_cast<uint8_t>(value);
}

constexpr void storeBE64(uint8_t* out, const uint64_t value) noexcept
{
    storeBE32(out, static_cast<uint32_t>(value >> 32));
    storeBE32(out + 4, static_cast<uint32_t>(value));
}

constexpr void storeLE16(uint8_t* out, const uint16_t value) noexcept
{
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
}

constexpr void storeLE32(uint8_t* out, const uint32_t value) noexcept
{
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
    out[2] = static_cast<uint8_t>(value >> 16);
    out[3] = static_cast<uint8_t>(value >> 24);
}

#endif  // BYTE_ORDER_H_
