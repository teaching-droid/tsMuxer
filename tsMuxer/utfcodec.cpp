// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "utfcodec.h"

namespace utfcodec
{

EncodeResult encodeUtf8(const Utf32Unit** inPos, const Utf32Unit* inEnd, Utf8Unit** outPos, const Utf8Unit* outEnd)
{
    EncodeResult result = EncodeResult::ok;
    const Utf32Unit* in = *inPos;
    Utf8Unit* out = *outPos;
    while (in < inEnd)
    {
        Utf32Unit value = *in;
        if (value >= 0xD800 && value <= 0xDFFF)
        {
            result = EncodeResult::sourceIllegal;
            break;
        }
        const bool outOfRange = value > kMaxCodePoint;
        if (outOfRange)
            value = kReplacementChar;

        std::size_t count;
        if (value < 0x80)
            count = 1;
        else if (value < 0x800)
            count = 2;
        else if (value < 0x10000)
            count = 3;
        else
            count = 4;

        if (out >= outEnd || static_cast<std::size_t>(outEnd - out) < count)
        {
            result = EncodeResult::targetFull;
            break;
        }

        switch (count)
        {
        case 1:
            *out++ = static_cast<Utf8Unit>(value);
            break;
        case 2:
            *out++ = static_cast<Utf8Unit>(0xC0 | (value >> 6));
            *out++ = static_cast<Utf8Unit>(0x80 | (value & 0x3F));
            break;
        case 3:
            *out++ = static_cast<Utf8Unit>(0xE0 | (value >> 12));
            *out++ = static_cast<Utf8Unit>(0x80 | ((value >> 6) & 0x3F));
            *out++ = static_cast<Utf8Unit>(0x80 | (value & 0x3F));
            break;
        default:
            *out++ = static_cast<Utf8Unit>(0xF0 | (value >> 18));
            *out++ = static_cast<Utf8Unit>(0x80 | ((value >> 12) & 0x3F));
            *out++ = static_cast<Utf8Unit>(0x80 | ((value >> 6) & 0x3F));
            *out++ = static_cast<Utf8Unit>(0x80 | (value & 0x3F));
            break;
        }
        ++in;
        if (outOfRange)
            result = EncodeResult::sourceIllegal;
    }
    *inPos = in;
    *outPos = out;
    return result;
}

std::tuple<Utf16Unit, Utf16Unit> splitToUtf16(const Utf32Unit value)
{
    if (value <= 0xFFFF)
        return {static_cast<Utf16Unit>(value), Utf16Unit{0}};
    const Utf32Unit offset = value - 0x10000u;
    return {static_cast<Utf16Unit>(0xD800u + (offset >> 10)), static_cast<Utf16Unit>(0xDC00u + (offset & 0x3FFu))};
}

bool isUtf8(const Utf8Unit* bytes, const std::size_t length)
{
    std::size_t pos = 0;
    while (pos < length)
    {
        const Utf8Unit lead = bytes[pos];
        if (lead < 0x80)
        {
            ++pos;
            continue;
        }
        std::size_t len;
        Utf8Unit secondLow = 0x80;
        Utf8Unit secondHigh = 0xBF;
        if (lead >= 0xC2 && lead <= 0xDF)
            len = 2;
        else if (lead >= 0xE0 && lead <= 0xEF)
        {
            len = 3;
            if (lead == 0xE0)
                secondLow = 0xA0;
            else if (lead == 0xED)
                secondHigh = 0x9F;
        }
        else if (lead >= 0xF0 && lead <= 0xF4)
        {
            len = 4;
            if (lead == 0xF0)
                secondLow = 0x90;
            else if (lead == 0xF4)
                secondHigh = 0x8F;
        }
        else
            return false;

        if (len > length - pos)
            return false;
        if (bytes[pos + 1] < secondLow || bytes[pos + 1] > secondHigh)
            return false;
        for (std::size_t i = 2; i < len; ++i)
            if (bytes[pos + i] < 0x80 || bytes[pos + i] > 0xBF)
                return false;
        pos += len;
    }
    return true;
}

}  // namespace utfcodec
