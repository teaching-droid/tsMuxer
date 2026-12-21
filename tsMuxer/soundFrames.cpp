// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "soundFrames.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace
{
double ticksOf(const int samples, const int rate) { return samples * 90000.0 / rate; }

bool readAdts(const uint8_t* p, size_t& bytes, double& ticks)
{
    static constexpr int RATES[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                    22050, 16000, 12000, 11025, 8000,  7350};
    const int rate = p[2] >> 2 & 15;
    bytes = static_cast<size_t>((p[3] & 3) << 11 | p[4] << 3 | p[5] >> 5);
    if (p[0] != 0xff || (p[1] & 0xf6) != 0xf0 || rate >= static_cast<int>(std::size(RATES)) || bytes < 7)
        return false;
    ticks = ticksOf(1024 * ((p[6] & 3) + 1), RATES[rate]);
    return true;
}

bool readMpeg(const uint8_t* p, size_t& bytes, double& ticks)
{
    static constexpr int BITRATES[5][15] = {{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
                                            {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
                                            {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
                                            {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
                                            {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}};
    static constexpr int RATES[] = {44100, 48000, 32000};
    const int version = p[1] >> 3 & 3;  // 3: MPEG-1, 2: MPEG-2, 0: MPEG-2.5
    const int layer = 4 - (p[1] >> 1 & 3);
    const int bitrate = p[2] >> 4;
    const int rateIndex = p[2] >> 2 & 3;
    if (p[0] != 0xff || (p[1] & 0xe0) != 0xe0 || version == 1 || layer == 4 || bitrate == 0 || bitrate == 15 ||
        rateIndex == 3)
        return false;
    const int rate = RATES[rateIndex] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    const int bits = BITRATES[version == 3 ? layer - 1 : layer == 1 ? 3 : 4][bitrate] * 1000;
    const int padding = p[2] >> 1 & 1;
    const int samples = layer == 1 ? 384 : layer == 3 && version != 3 ? 576 : 1152;
    bytes = static_cast<size_t>(layer == 1 ? (12 * bits / rate + padding) * 4 : samples / 8 * bits / rate + padding);
    ticks = ticksOf(samples, rate);
    return true;
}

bool readAc3(const uint8_t* p, size_t& bytes, double& ticks)
{
    static constexpr int BITRATES[] = {32,  40,  48,  56,  64,  80,  96,  112, 128, 160,
                                       192, 224, 256, 320, 384, 448, 512, 576, 640};
    static constexpr int RATES[] = {48000, 44100, 32000};
    if (p[0] != 0x0b || p[1] != 0x77)
        return false;
    const int version = p[5] >> 3;
    const int rateCode = p[4] >> 6;
    if (version <= 10)
    {
        const int size = p[4] & 63;
        if (rateCode == 3 || size >= 2 * static_cast<int>(std::size(BITRATES)))
            return false;
        const int bitrate = BITRATES[size / 2];
        const int words = rateCode == 0 ? bitrate * 2 : rateCode == 2 ? bitrate * 3 : bitrate * 320 / 147 + (size & 1);
        bytes = static_cast<size_t>(words) * 2;
        ticks = ticksOf(1536, RATES[rateCode] >> (version > 8 ? version - 8 : 0));
        return true;
    }
    if (version > 16)
        return false;
    bytes = static_cast<size_t>((p[2] & 7) << 8 | p[3]) * 2 + 2;
    const int half = p[4] >> 4 & 3;
    if (bytes < 8 || (rateCode == 3 && half == 3))
        return false;
    static constexpr int BLOCKS[] = {1, 2, 3, 6};
    // a dependent substream, or one of another program, plays with the first
    const bool first = p[2] >> 6 != 1 && (p[2] >> 3 & 7) == 0;
    ticks = !first ? 0 : rateCode == 3 ? ticksOf(1536, RATES[half] / 2) : ticksOf(256 * BLOCKS[half], RATES[rateCode]);
    return true;
}

bool readDts(const uint8_t* p, size_t& bytes, double& ticks)
{
    const uint32_t sync = static_cast<uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3];
    if (sync == 0x7ffe8001)
    {
        static constexpr int RATES[] = {0,     8000, 16000, 32000, 0,     0,     11025, 22050,
                                        44100, 0,    0,     12000, 24000, 48000, 96000, 192000};
        const uint32_t bits = static_cast<uint32_t>(p[4]) << 24 | p[5] << 16 | p[6] << 8 | p[7];
        const int rate = RATES[p[8] >> 2 & 15];
        bytes = (bits >> 4 & 0x3fff) + 1;
        if (rate == 0 || bytes < 96)
            return false;
        ticks = ticksOf(static_cast<int>((bits >> 18 & 127) + 1) * 32, rate);
        return true;
    }
    if (sync != 0x64582025)
        return false;
    // an extension substream: the sizes of its header and of itself have 8 and 16 bits or 12 and 20
    uint64_t bits = 0;
    for (int i = 5; i < 10; ++i) bits = bits << 8 | p[i];
    const bool wide = (bits >> 37 & 1) != 0;
    bytes = static_cast<size_t>(wide ? bits >> 5 & 0xfffff : bits >> 13 & 0xffff) + 1;
    ticks = 0;
    return bytes >= 10;
}
}  // namespace

bool SoundFrames::read(const Codec codec, Frame& frame)
{
    const uint8_t* p = m_head.data();
    switch (codec)
    {
    case Codec::Adts:
        return readAdts(p, frame.bytes, frame.ticks);
    case Codec::Mpeg:
        return readMpeg(p, frame.bytes, frame.ticks);
    case Codec::Ac3:
        return readAc3(p, frame.bytes, frame.ticks);
    case Codec::Dts:
        return readDts(p, frame.bytes, frame.ticks);
    case Codec::TrueHd:
    {
        // an access unit has no sync word of its own: they are found by a major sync
        if (p[4] == 0xf8 && p[5] == 0x72 && p[6] == 0x6f && p[7] == 0xba)
            m_unitTicks = (p[8] & 0x80) != 0 ? ticksOf(40, 44100) : ticksOf(40, 48000);
        else if (m_searching || m_unitTicks <= 0)
            return false;
        // the AC-3 of a Blu-ray track lies between the access units: its PES have times of their own
        if (Frame core; readAc3(p, core.bytes, core.ticks))
        {
            m_off = true;
            return false;
        }
        frame.bytes = static_cast<size_t>((p[0] & 15) << 8 | p[1]) * 2;
        frame.ticks = m_unitTicks;
        return frame.bytes >= 4;
    }
    default:
        return false;
    }
}

void SoundFrames::take(const Codec codec, const uint8_t* data, size_t size)
{
    if (codec == Codec::Other || m_off)
        return;
    while (size > 0 || m_headSize == HEAD)
    {
        if (m_left > 0)
        {
            const size_t passed = (std::min)(m_left, size);
            m_left -= passed;
            data += passed;
            size -= passed;
            continue;
        }
        const size_t add = (std::min)(HEAD - m_headSize, size);
        std::copy_n(data, add, m_head.begin() + static_cast<std::ptrdiff_t>(m_headSize));
        m_headSize += add;
        data += add;
        size -= add;
        if (m_headSize < HEAD)
            return;
        Frame frame;
        size_t passed = 1;
        if (read(codec, frame))
        {
            m_searching = false;
            m_started = true;
            m_ticks += frame.ticks - m_ahead;
            if (frame.ticks > 0)
                m_last = frame.ticks;
            passed = (std::min)(frame.bytes, HEAD);
            m_left = frame.bytes - passed;
        }
        else if (m_off)
            return;
        else if (!m_searching || !m_started)
        {
            m_unknown = true;
            m_searching = true;
        }
        m_ahead = 0;
        std::copy(m_head.begin() + static_cast<std::ptrdiff_t>(passed), m_head.end(), m_head.begin());
        m_headSize -= passed;
    }
}

void SoundFrames::lose()
{
    m_headSize = 0;
    m_left = 0;
    m_ahead = 0;
    m_searching = true;
    m_started = false;
    m_unknown = true;
}

int64_t SoundFrames::found()
{
    m_unknown = false;
    return length();
}

int64_t SoundFrames::length()
{
    // the header of a frame that began in the last bytes is read with the data after them
    if (m_headSize > 0 && !m_searching && m_ahead == 0)
    {
        m_ahead = m_last;
        m_ticks += m_ahead;
    }
    const bool known = !m_unknown && !m_off && m_ticks > 0;
    const int64_t ticks = known ? std::llround(m_ticks) : 0;
    m_ticks = known ? m_ticks - static_cast<double>(ticks) : 0;
    m_unknown = false;
    return ticks;
}
