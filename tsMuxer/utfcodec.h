// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef UTFCODEC_H_
#define UTFCODEC_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>

namespace utfcodec
{
using Utf8Unit = std::uint8_t;
using Utf16Unit = std::uint16_t;
using Utf32Unit = std::uint32_t;

constexpr Utf32Unit kReplacementChar = 0xFFFD;
constexpr Utf32Unit kMaxCodePoint = 0x10FFFF;

enum class EncodeResult
{
    ok,
    targetFull,
    sourceIllegal
};

// Writes the code points of [*inPos, inEnd) as UTF-8 bytes into [*outPos, outEnd). On return *inPos is just after
// the last code point handled and *outPos just after the last byte written.
// A surrogate ends the conversion: it is left unhandled and the result is sourceIllegal.
// A code point whose bytes do not fit is left unhandled and the result is targetFull.
// A value above kMaxCodePoint is written as kReplacementChar, the result becomes sourceIllegal and the conversion
// goes on.
EncodeResult encodeUtf8(const Utf32Unit** inPos, const Utf32Unit* inEnd, Utf8Unit** outPos, const Utf8Unit* outEnd);

// Splits one value into UTF-16 units. A value up to 0xFFFF gives (value, 0); a larger one gives a surrogate pair.
// No range check.
std::tuple<Utf16Unit, Utf16Unit> splitToUtf16(Utf32Unit value);

// True when the length bytes form a sequence of valid UTF-8 characters.
bool isUtf8(const Utf8Unit* bytes, std::size_t length);

// Calls f once per character of text with its code point. A byte where no complete valid UTF-8 character starts
// gives kReplacementChar, and decoding goes on from the next byte. Stops when f returns false.
template <typename F>
void forEachCodePoint(const std::string& text, F f)
{
    const auto* p = reinterpret_cast<const Utf8Unit*>(text.data());
    const std::size_t size = text.size();
    std::size_t pos = 0;
    while (pos < size)
    {
        const Utf8Unit lead = p[pos];
        std::size_t len = 0;
        Utf8Unit secondLow = 0x80;
        Utf8Unit secondHigh = 0xBF;
        Utf32Unit value = 0;
        if (lead < 0x80)
        {
            len = 1;
            value = lead;
        }
        else if (lead >= 0xC2 && lead <= 0xDF)
        {
            len = 2;
            value = lead & 0x1Fu;
        }
        else if (lead >= 0xE0 && lead <= 0xEF)
        {
            len = 3;
            value = lead & 0x0Fu;
            if (lead == 0xE0)
                secondLow = 0xA0;
            else if (lead == 0xED)
                secondHigh = 0x9F;
        }
        else if (lead >= 0xF0 && lead <= 0xF4)
        {
            len = 4;
            value = lead & 0x07u;
            if (lead == 0xF0)
                secondLow = 0x90;
            else if (lead == 0xF4)
                secondHigh = 0x8F;
        }

        bool valid = len != 0 && len <= size - pos;
        for (std::size_t i = 1; valid && i < len; ++i)
        {
            const Utf8Unit b = p[pos + i];
            const Utf8Unit low = i == 1 ? secondLow : Utf8Unit{0x80};
            const Utf8Unit high = i == 1 ? secondHigh : Utf8Unit{0xBF};
            if (b < low || b > high)
                valid = false;
            else
                value = (value << 6) | (b & 0x3Fu);
        }

        if (valid)
            pos += len;
        else
        {
            value = kReplacementChar;
            ++pos;
        }
        if (!f(value))
            return;
    }
}
}  // namespace utfcodec

#endif  // UTFCODEC_H_
