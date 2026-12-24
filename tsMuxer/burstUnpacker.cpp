// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "burstUnpacker.h"

#include <fs/systemlog.h>

#include <algorithm>
#include <cstring>

#include "abstractDemuxer.h"
#include "avPacket.h"
#include "vod_common.h"

namespace
{
// A move this makes itself has no time of its own to go to: the reader takes the gap alone
constexpr int64_t NO_TIME = INT64_MIN / 4;
// a passage of this length and more is said
constexpr int64_t SAID_NS = INT64_C(1000000000);
constexpr int PASSAGES_SAID = 10;
constexpr int CUTS_SAID = 3;

// The data type of a burst, and the first two bytes of its frame as the samples of a WAV store them, low byte first:
// AC-3 (1) and E-AC-3 (21) begin with the sync word 0B77, DTS of 512, 1024 or 2048 samples (11, 12, 13) with 7FFE
bool burstOf(const BurstUnpacker::Codec codec, const int kind, const uint8_t low, const uint8_t high)
{
    if (codec == BurstUnpacker::Codec::dts)
        return (kind == 11 || kind == 12 || kind == 13) && low == 0xFE && high == 0x7F;
    return (kind == 1 || kind == 21) && low == 0x77 && high == 0x0B;
}

// the first two words of a burst (F872, 4E1F), low byte first
constexpr uint8_t PREAMBLE[4] = {0x72, 0xF8, 0x1F, 0x4E};
bool preambleAt(const uint8_t* p) { return memcmp(p, PREAMBLE, 4) == 0; }

// ** A BURST THAT BEGINS INSIDE THE FRAME OF ANOTHER. ** A frame never holds the start of a burst of its own codec:
// where one begins inside it, the samples of the frame end there (a file of a join that stops inside a frame, packets
// of the track that are missing), and what follows is the next burst. A frame that takes its length out of that
// burst is one frame made of two, with the frame of the next burst lost, as a join of WAV files gave it whose
// earlier file stops inside a frame. Where such a burst begins in [from, to) of
// the samples, of which `size` bytes are there; SIZE_MAX where none does. `unsure` is set where the samples end
// before it can be told.
size_t burstInside(const std::vector<uint8_t>& in, const size_t from, const size_t to, const size_t size,
                   const BurstUnpacker::Codec codec, bool& unsure)
{
    for (size_t q = from; q < to; ++q)
    {
        const void* hit = memchr(in.data() + q, PREAMBLE[0], to - q);
        if (hit == nullptr)
            break;
        q = static_cast<size_t>(static_cast<const uint8_t*>(hit) - in.data());
        if (q + 4 > size)
        {
            unsure = memcmp(in.data() + q, PREAMBLE, size - q) == 0;
            break;
        }
        if (!preambleAt(in.data() + q))
            continue;
        if (q + 10 > size)
        {
            unsure = true;
            break;
        }
        if (burstOf(codec, in[q + 4] & 0x1F, in[q + 8], in[q + 9]))
            return q;
    }
    return SIZE_MAX;
}

uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }

// ** THE LENGTH A DTS FRAME NAMES ITSELF DECIDES. ** A burst gives the length of its frame in bits, and a writer that
// counts in whole words gives a frame of an odd number of bytes, as DTS at 1509.75 kbit/s has them (2013), one byte
// more. With that byte behind every frame the frames do not follow one another, and such sound is not told as DTS.
// The frame names its own length in its header (14 bits behind the 46th): where that is less than the burst gives,
// it is the length. `bytes`: what the burst gives; `more` is set where the header is not all there yet.
size_t dtsFrameBytes(const std::vector<uint8_t>& in, const size_t pos, const size_t size, const size_t bytes,
                     bool& more)
{
    if (bytes < 8)
        return bytes;
    if (pos + 16 > size)
    {
        more = true;
        return bytes;
    }
    // the words of the frame are stored low byte first: its bytes 5, 6 and 7
    const size_t own = ((in[pos + 12] & 0x03u) << 12 | in[pos + 15] << 4 | in[pos + 14] >> 4) + 1u;
    return own >= 96 && own < bytes ? own : bytes;
}
}  // namespace

int BurstUnpacker::wavDataAt(const uint8_t* buf, const int len)
{
    for (int at = 12; at + 8 <= len;)
    {
        const uint32_t size = le32(buf + at + 4);
        if (memcmp(buf + at, "data", 4) == 0)
            return at + 8;
        if (size > static_cast<uint32_t>(len))
            return -1;
        at += 8 + static_cast<int>(size) + static_cast<int>(size & 1);
    }
    return -1;
}

BurstUnpacker::WavForm BurstUnpacker::wavForm(const uint8_t* buf, const int len, int& data, bool* more,
                                              const Codec codec)
{
    if (more)
        *more = false;
    if (len < 64 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0)
        return WavForm::none;
    // a WAVE file: until its data is found and looked at, more of it may be needed to tell
    if (more)
        *more = true;
    data = wavDataAt(buf, len);
    if (data < 0 || data + 8 > len)
        return WavForm::none;
    const uint8_t* d = buf + data;
    const int left = len - data;
    // frames: a sync word at the start of the data, and again one frame on, and one more
    if (codec == Codec::ac3 && d[0] == 0x0B && d[1] == 0x77)
    {
        if (more)
            *more = false;
        for (int n = 64; n <= 3840 && 2 * n + 2 <= left; n += 2)
            if (d[n] == 0x0B && d[n + 1] == 0x77 && d[2 * n] == 0x0B && d[2 * n + 1] == 0x77)
                return WavForm::frames;
        return WavForm::none;
    }
    // all that is looked at for bursts is there: what is found is the answer
    if (more && left >= 256 * 1024 + 10)
        *more = false;
    // bursts: the preamble Pa Pb (F872 4E1F, low byte first), the data type of AC-3 (1) or E-AC-3 (21) in Pc, and the
    // sync word of the frame behind it, its bytes swapped as the words are; twice, as samples can hold these 8 bytes.
    // For DTS the data types of DTS and its sync word (burstOf).
    int seen = 0;
    for (int at = 0; at + 10 <= left && at < 256 * 1024; at += 2)
        if (preambleAt(d + at) && burstOf(codec, d[at + 4] & 0x1F, d[at + 8], d[at + 9]) && ++seen == 2)
            return WavForm::bursts;
    return WavForm::none;
}

// A burst is four words in front of its frame, each stored low byte first: Pa and Pb (F872, 4E1F), Pc with the kind of
// data in its low 5 bits (1 AC-3, 21 E-AC-3; 11, 12, 13 DTS), and Pd, the length of what follows, in bits for AC-3 and
// DTS and in bytes for E-AC-3. The frame follows in words of the same form, so its bytes are swapped in pairs, and
// zeros fill the samples up to the next burst. A burst of another kind (a pause) and samples that hold no burst are
// passed over.
void BurstUnpacker::unpack(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, const bool last, Unpack& how)
{
    static const std::vector<size_t> noBreaks;
    const std::vector<size_t>& breaks = how.breaks ? *how.breaks : noBreaks;
    const size_t size = (std::min)(in.size(), how.limit);
    size_t brk = 0;
    size_t pos = 0;
    // the count of outside bytes in front of the places asked for
    size_t note = 0;
    const size_t notes = how.countAt && how.counted ? how.countAt->size() : 0;
    const auto count = [&](const size_t upTo)
    {
        for (; note < notes && (*how.countAt)[note] <= upTo; ++note)
            how.counted->push_back(how.outside ? *how.outside : 0);
    };
    while (true)
    {
        while (pos + 10 <= size && !preambleAt(in.data() + pos))
        {
            if (note < notes)
                count(pos);
            if (how.outside && in[pos] != 0)
                ++*how.outside;
            ++pos;
        }
        count(pos);
        if (pos + 10 > size)
            break;
        const int kind = in[pos + 4] & 0x1F;
        const size_t length = in[pos + 6] | static_cast<size_t>(in[pos + 7]) << 8;
        size_t bytes = kind == 21 && how.codec == Codec::ac3 ? length : (length + 7) / 8;
        if (!burstOf(how.codec, kind, in[pos + 8], in[pos + 9]) || bytes < 2)
        {
            // A pause, and a burst without data (kinds 3 and 0), are the silence their source states: the header and
            // the few bytes such a burst holds are stepped over, and are no other sound in the samples. Of anything
            // else, as these four bytes in other data, only the four are stepped over.
            size_t own = 4;
            if (kind == 3 || kind == 0)
            {
                // its header, then the bytes of its own only as far as no burst begins in them: a writer can put
                // another number into the length than the bits that follow
                const size_t most = (std::min)(size - pos, 8 + (std::min)((length + 15) / 16 * 2, size_t{8}));
                own = (std::min)(size - pos, size_t{8});
                while (own < most && pos + own + 4 <= size && !preambleAt(in.data() + pos + own)) ++own;
            }
            pos += own;
            continue;
        }
        if (how.codec == Codec::dts)
        {
            bool more = false;
            bytes = dtsFrameBytes(in, pos, size, bytes, more);
            if (more && !last && !how.closed)
                break;  // the header of the frame goes on in the next block
        }
        size_t have = (bytes + 1) / 2 * 2;  // in whole words
        const size_t end = pos + 8 + have;
        // the frame is cut off where a break lies inside it, or where a burst of its codec begins inside it
        while (brk < breaks.size() && breaks[brk] <= pos) ++brk;
        bool unsure = false;
        size_t cut = burstInside(in, pos + 8, (std::min)(end, size), size, how.codec, unsure);
        if (brk < breaks.size() && breaks[brk] < cut)
            cut = breaks[brk];
        if (cut < end && cut <= size)
        {
            if (how.cuts)
                how.cuts->push_back({pos, cut > pos + 8 ? cut - pos - 8 : 0});
            pos = cut;
            continue;
        }
        if (unsure && !last && !how.closed)
            break;  // whether a burst begins inside it is told by the next block
        if (end > size)
        {
            if (how.closed)
            {
                if (how.cuts)
                    how.cuts->push_back({pos, size - pos - 8});
                break;
            }
            if (!last)
                break;  // the rest of it is in the next block
            have = (size - pos - 8) / 2 * 2;
        }
        const size_t before = out.size();
        if (how.frames)
            how.frames->push_back({pos, before, kind, how.outside ? *how.outside : 0});
        for (size_t i = 0; i < have; i += 2)
        {
            out.push_back(in[pos + 8 + i + 1]);
            out.push_back(in[pos + 8 + i]);
        }
        if (out.size() - before > bytes)
            out.resize(before + bytes);  // a frame of an odd number of bytes
        pos += 8 + have;
    }
    count(SIZE_MAX);
    how.used = last || how.closed ? size : pos;
}

void BurstUnpacker::unpackBursts(std::vector<uint8_t>& in, std::vector<uint8_t>& out, const bool last, int64_t* outside,
                                 const Codec codec)
{
    Unpack how;
    how.codec = codec;
    how.outside = outside;
    unpack(in, out, last, how);
    in.erase(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(how.used));
}

int64_t BurstUnpacker::periodBytes(const Codec codec, const int kind)
{
    // in sample pairs of four bytes
    if (codec == Codec::dts)
        return (kind == 11 ? 512 : kind == 12 ? 1024 : 2048) * 4;
    return (kind == 21 ? 6144 : 1536) * 4;
}

int64_t BurstUnpacker::periodBytes(const Codec codec, const int kind, const uint8_t* frame, const size_t len)
{
    // a DTS frame: seven bits behind the 39th are its blocks of 32 samples, less one (the reader takes no frame of
    // fewer than six blocks)
    if (codec == Codec::dts && len >= 6)
    {
        const int blocks = ((frame[4] & 1) << 6 | frame[5] >> 2) + 1;
        if (blocks >= 6)
            return static_cast<int64_t>(blocks) * 32 * 4;
    }
    return periodBytes(codec, kind);
}

// AC-3 and E-AC-3 name the rate in the two high bits of the fifth byte of a frame (48, 44.1, 32 kHz); the version of
// the stream, in the sixth, halves it once or twice, and E-AC-3 names the half rates by the two bits that follow.
// DTS names it in four bits of the ninth byte. The samples of an E-AC-3 burst run at four times the rate of its sound.
int64_t BurstUnpacker::rateOf(const Codec codec, const int kind, const uint8_t* frame, const size_t len)
{
    if (len < 10)
        return 0;
    if (codec == Codec::dts)
    {
        static constexpr int RATES[16] = {0,     8000, 16000, 32000, 0,     0,     11025, 22050,
                                          44100, 0,    0,     12000, 24000, 48000, 96000, 192000};
        return static_cast<int64_t>(RATES[(frame[8] >> 2) & 0x0F]) * 4;
    }
    static constexpr int RATES[3] = {48000, 44100, 32000};
    const int code = frame[4] >> 6;
    const int version = frame[5] >> 3;
    int rate = 0;
    if (version > 10)
    {
        const int half = (frame[4] >> 4) & 3;
        rate = code < 3 ? RATES[code] : half < 3 ? RATES[half] / 2 : 0;
    }
    else if (code < 3)
        rate = RATES[code] >> ((std::max)(version, 8) - 8);
    return static_cast<int64_t>(rate) * (kind == 21 ? 16 : 4);
}

// The header of a PES of Blu-ray LPCM: the size of its samples, then the channels (3: stereo), the sample rate (1, 4,
// 5: 48, 96, 192 kHz) and the bits of a sample (1: 16)
size_t BurstUnpacker::lpcmPayloadAt(const uint8_t* p)
{
    const size_t size = static_cast<size_t>(p[0]) << 8 | p[1];
    const int rate = p[2] & 0x0F;
    if ((p[2] >> 4) != 3 || (rate != 1 && rate != 4 && rate != 5) || (p[3] >> 6) != 1 || size == 0 || size % 4 != 0)
        return 0;
    return size;
}

bool BurstUnpacker::lpcmBurstsAt(const uint8_t* buf, const int size, const Codec codec, bool* more)
{
    if (more)
        *more = false;
    // the start of the track as its reader gets it in its first block: the listing sees the same bytes of it
    if (size < 0 || !lpcmStartAt(buf, static_cast<size_t>((std::min)(size, LPCM_FIRST))))
        return false;
    // the first 64 KB of the track tell, for the listing and for the reader of a mux alike (take)
    const int len = (std::min)(size, LPCM_LOOK);
    int headers = 0;
    int seen = 0;
    for (int at = 0; at + 4 <= len;)
    {
        const int samples = static_cast<int>(lpcmPayloadAt(buf + at));
        if (samples == 0)
            return false;
        ++headers;
        // the preamble and the sync word as in a WAV (wavForm), each word high byte first here
        const int end = (std::min)(len, at + 4 + samples);
        for (int q = at + 4; q + 10 <= end; q += 4)
            if (buf[q] == 0xF8 && buf[q + 1] == 0x72 && buf[q + 2] == 0x4E && buf[q + 3] == 0x1F &&
                burstOf(codec, buf[q + 5] & 0x1F, buf[q + 9], buf[q + 8]))
                ++seen;
        if (headers >= 3 && seen >= 2)
            return true;
        at += 4 + samples;
    }
    // every header so far is one of such a track, and there is less than is looked at: more of it may tell
    if (more)
        *more = size < LPCM_LOOK;
    return false;
}

bool BurstUnpacker::lpcmStartAt(const uint8_t* buf, const size_t len)
{
    size_t at = 0;
    for (int header = 0; header < 3; ++header)
    {
        if (at + 4 > len)
            return false;
        const size_t samples = lpcmPayloadAt(buf + at);
        if (samples == 0)
            return false;
        at += 4 + samples;
    }
    return true;
}

void BurstUnpacker::lpcmToWav(std::vector<uint8_t>& in, std::vector<uint8_t>& out, const bool last,
                              std::vector<std::array<int64_t, 2>>* starts, int64_t* outside,
                              std::vector<size_t>* breaks, bool* passed, const std::vector<size_t>* fileEnds)
{
    const size_t size = in.size();
    size_t pos = 0;
    bool over = passed != nullptr && *passed;
    while (pos + 4 <= size)
    {
        const size_t samples = lpcmPayloadAt(in.data() + pos);
        const size_t next = pos + 4 + samples;
        // the last PES of a file of a join: whole, and the next file begins behind it
        const bool ends = samples != 0 && next <= size && fileEnds &&
                          std::find(fileEnds->begin(), fileEnds->end(), next) != fileEnds->end();
        if (samples != 0 && next + 4 > size && !last && !ends)
            break;  // the rest of it, or the header behind it, is in the next block
        if (samples == 0 || (!ends && next + 4 <= size && lpcmPayloadAt(in.data() + next) == 0))
        {
            // no PES begins here, or bytes of this one are missing: passed over, up to a header that the next follows
            if (outside && in[pos] != 0)
                ++*outside;
            over = true;
            ++pos;
            continue;
        }
        const size_t have = (std::min)(samples, size - pos - 4) / 2 * 2;  // at the end of the track, what is there
        // the samples do not go on from the PES before: no burst reaches across here
        if (over && breaks)
            breaks->push_back(out.size());
        over = false;
        if (starts)
            starts->push_back({static_cast<int64_t>(pos), static_cast<int64_t>(out.size())});
        for (size_t i = 0; i < have; i += 2)
        {
            out.push_back(in[pos + 4 + i + 1]);
            out.push_back(in[pos + 4 + i]);
        }
        pos = next;
    }
    if (last || pos > size)
        pos = size;
    if (passed)
        *passed = over;
    in.erase(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(pos));
}

BurstUnpacker::Source BurstUnpacker::sourceOf(const AbstractStreamReader::ContainerType type)
{
    using Type = AbstractStreamReader::ContainerType;
    switch (type)
    {
    case Type::ctNone:
    case Type::ctLPCM:
        return Source::file;
    case Type::ctMKV:
    case Type::ctMOV:
        return Source::wavTrack;
    case Type::ctTS:
    case Type::ctM2TS:
        return Source::lpcmTrack;
    default:
        return Source::other;
    }
}

bool BurstUnpacker::holdJump(const Source source, const std::array<int64_t, 4>& jump)
{
    if (m_state == State::no || source == Source::file)
        return false;
    (m_lpcm ? m_lpcmJumps : m_jumps).push_back(jump);
    return true;
}

std::vector<std::array<int64_t, 4>> BurstUnpacker::takeJumps()
{
    std::vector<std::array<int64_t, 4>> ready;
    ready.swap(m_ready);
    return ready;
}

// the time of that many bytes of samples, to the nearest ns
int64_t BurstUnpacker::nsOf(const int64_t bytes) const
{
    return bytes / m_rate * INT64_C(1000000000) + (bytes % m_rate * INT64_C(1000000000) + m_rate / 2) / m_rate;
}

// The frame at byte atByte of the frames handed on comes later by that many bytes of samples (`other` of them were
// not zero). The time is taken from all the samples moved over so far, so that many small moves add up exactly.
void BurstUnpacker::addMove(const int64_t atByte, const int64_t bytes, const int64_t other)
{
    if (bytes <= 0)
        return;
    if (m_rate <= 0)
    {
        m_untimed = true;  // no frame has named a rate: said, see say
        return;
    }
    const int64_t ns = nsOf(m_movedBytes + bytes) - nsOf(m_movedBytes);
    m_movedBytes += bytes;
    m_ready.push_back({atByte, NO_TIME, 0, ns});
    m_moves.push_back({atByte, ns, bytes, other, 0, !m_frameHanded});
}

int64_t BurstUnpacker::frameRate(const std::vector<Frame>& frames, const size_t i) const
{
    const size_t end = i + 1 < frames.size() ? frames[i + 1].out : m_out.size();
    return rateOf(m_codec, frames[i].kind, m_out.data() + frames[i].out, end - frames[i].out);
}

int64_t BurstUnpacker::dueGapsNs(const std::vector<std::pair<int64_t, int64_t>>& gaps, const double startNs,
                                 size_t* count)
{
    int64_t ns = 0;
    size_t due = 0;
    for (; due < gaps.size(); ++due)
    {
        if (startNs + static_cast<double>(ns) < static_cast<double>(gaps[due].first))
            break;
        ns += gaps[due].second;
    }
    if (count)
        *count = due;
    return ns;
}

int64_t BurstUnpacker::sumGaps(const std::vector<std::pair<int64_t, int64_t>>& gaps)
{
    int64_t ns = 0;
    for (const auto& gap : gaps) ns += gap.second;
    return ns;
}

std::vector<std::array<int64_t, 2>> BurstUnpacker::backsIn(const int64_t from, const int64_t to) const
{
    std::vector<std::array<int64_t, 2>> backs;
    for (const Handed& burst : m_handed)
        if (burst.at >= from && burst.at < to && burst.backNs > 0)
            backs.push_back({burst.at, burst.backNs});
    return backs;
}

int64_t BurstUnpacker::takeDueGaps(std::vector<std::pair<int64_t, int64_t>>& gaps, const double startNs)
{
    size_t count = 0;
    const int64_t ns = dueGapsNs(gaps, startNs, &count);
    gaps.erase(gaps.begin(), gaps.begin() + static_cast<std::ptrdiff_t>(count));
    return ns;
}

int64_t BurstUnpacker::owedNs(const int64_t at) const
{
    int64_t ns = 0;
    if (m_rate > 0 && m_creditBytes > 0)
        ns += nsOf(m_movedBytes + m_creditBytes) - nsOf(m_movedBytes);
    // the gaps of the container: those at frames the reader has not read, and those whose frame has not come
    for (const auto& gap : m_gapsHanded)
        if (gap[0] >= at)
            ns += gap[1];
    for (const auto* marks : {&m_marks, &m_jumps, &m_lpcmJumps})
        for (const auto& mark : *marks)
            if (mark[3] >= 0)
                ns += mark[3];
    return ns;
}

int64_t BurstUnpacker::takeMovedNs(const int64_t at, const double seconds, const int track, const bool quiet)
{
    size_t taken = 0;
    int64_t ns = 0;
    while (taken < m_moves.size() && m_moves[taken].atByte < at) ns += m_moves[taken++].ns;
    // each passage began that long before the reader's time: its own length, those of the passages behind it, and
    // the gaps of the container between it and its frame
    int64_t behind = ns;
    for (size_t i = 0; i < taken; ++i)
    {
        const Move& move = m_moves[i];
        if (move.ns >= SAID_NS && !quiet)
        {
            const double from = seconds - static_cast<double>(behind + move.gapsBehind) / 1e9;
            if (m_passagesSaid < PASSAGES_SAID)
            {
                ++m_passagesSaid;
                sayPassage(track, from, move);
            }
            else if (!m_passagesMoreSaid)
            {
                m_passagesMoreSaid = true;
                LTRACE(LT_INFO, 2,
                       "The packed sound of track " << track << " stops again at " << floatToTime((std::max)(from, 0.0))
                                                    << " in the same way: its further stops are not listed.");
            }
        }
        behind -= move.ns;
    }
    m_moves.erase(m_moves.begin(), m_moves.begin() + static_cast<std::ptrdiff_t>(taken));
    size_t read = 0;
    for (; read < m_gapsHanded.size() && m_gapsHanded[read][0] < at; ++read)
    {
        m_marksReadNs += m_gapsHanded[read][1];
        m_markReadAt = m_gapsHanded[read][0];
    }
    m_gapsHanded.erase(m_gapsHanded.begin(), m_gapsHanded.begin() + static_cast<std::ptrdiff_t>(read));
    return ns;
}

void BurstUnpacker::keepGaps(std::vector<std::pair<int64_t, int64_t>>& gaps)
{
    size_t left = 0;
    for (const auto& gap : gaps)
    {
        if (gap.first > 0)
            m_timeGaps.push_back(gap);
        else
            gaps[left++] = gap;
    }
    gaps.resize(left);
}

void BurstUnpacker::afterRead(const int rez, MediaPacket& avPacket, const int64_t at, const Clock& clock,
                              const int track, const bool quiet, const int64_t gapsTakenNs)
{
    const double seconds = static_cast<double>(avPacket.presentTime - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ;
    const bool frame = rez == 0 && avPacket.payloadSize > 0;
    m_forwardNs += gapsTakenNs;
    const int64_t moved = takeMovedNs(at, seconds, track, quiet);
    // what moved the clock on at this read: the moves, and the gaps of the container, by byte and by time
    int64_t forward = moved + m_marksReadNs;
    const bool marked = m_marksReadNs > 0;
    m_marksReadNs = 0;
    // The bursts the reader has passed: those behind which the next one begins where the frame read begins, or
    // where the reader stands without one. A burst of which it handed on no frame puts its clock behind the samples
    // (see the head of this function in the header).
    const int64_t from = frame ? at - avPacket.payloadSize : at;
    size_t passed = 0;
    const auto pass = [&](const int64_t upTo)
    {
        for (; passed + 1 < m_handed.size() && m_handed[passed + 1].at <= upTo; ++passed)
            if (!m_handed[passed].frame)
                m_aheadNs += m_handed[passed].backNs - m_handed[passed].periodNs;
    };
    // a gap mark by byte sets the clock to the container's time for its sample: nothing in front of the frame it
    // is at stands ahead or behind then
    if (marked)
    {
        pass(m_markReadAt);
        m_aheadNs = 0;
    }
    pass(from);
    m_handed.erase(m_handed.begin(), m_handed.begin() + static_cast<std::ptrdiff_t>(passed));
    if (frame)
    {
        // The burst of this frame, where it is the first of it the reader hands on: its back, and the gaps by time
        // in front of it. A frame further in the burst, as a dependent E-AC-3 frame, has none in front of it.
        int64_t burstBytes = -1;
        int64_t zeros = 0;
        if (!m_handed.empty() && m_handed.front().at <= from && !m_handed.front().frame)
        {
            Handed& burst = m_handed.front();
            burst.frame = true;
            m_aheadNs += burst.backNs;
            burstBytes = burst.bytes;
            zeros = burst.zeros;
        }
        // The time of the samples the burst begins at is the clock's less what it stands ahead by, and a gap is in
        // front of the burst up to the middle of its bytes (its header of 8 bytes and its frames).
        int64_t gapNs = 0;
        if (burstBytes >= 0)
        {
            const double start = static_cast<double>(avPacket.presentTime - clock.offset) / clock.stretch;
            const double middle =
                m_rate > 0 ? (8.0 + static_cast<double>(burstBytes)) * 0.5e9 / static_cast<double>(m_rate) : 0.0;
            gapNs = takeDueGaps(m_timeGaps, (start - PTS_CONST_OFFSET) * 1e9 / INTERNAL_PTS_FREQ -
                                                static_cast<double>(m_aheadNs) + middle);
        }
        if (gapNs > 0)
        {
            const double gap = static_cast<double>(gapNs) * INTERNAL_PTS_FREQ / 1e9;
            clock.curPts += gap;
            avPacket.presentTime += static_cast<int64_t>(gap * clock.stretch);
            avPacket.decodeTime += static_cast<int64_t>(gap * clock.stretch);
            forward += gapNs;
        }
        const int64_t off = (std::min)(m_aheadNs, forward + m_forwardNs);
        forward += m_forwardNs;
        m_forwardNs = 0;
        if (off > 0)
        {
            const double back = static_cast<double>(off) * INTERNAL_PTS_FREQ / 1e9;
            clock.curPts -= back;
            avPacket.presentTime -= static_cast<int64_t>(back * clock.stretch);
            avPacket.decodeTime -= static_cast<int64_t>(back * clock.stretch);
            m_aheadNs -= off;
            forward -= off;
        }
        // the clock stands behind the samples, by bursts passed without a frame: it is moved on to them
        if (m_aheadNs < 0)
        {
            const double on = static_cast<double>(-m_aheadNs) * INTERNAL_PTS_FREQ / 1e9;
            clock.curPts += on;
            avPacket.presentTime += static_cast<int64_t>(on * clock.stretch);
            avPacket.decodeTime += static_cast<int64_t>(on * clock.stretch);
            forward -= m_aheadNs;
            m_aheadNs = 0;
        }
        if (zeros > 0 && !quiet && m_zeroEndsSaid <= CUTS_SAID)
        {
            const double frameSeconds =
                static_cast<double>(avPacket.presentTime - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ;
            if (++m_zeroEndsSaid > CUTS_SAID)
                LTRACE(LT_WARN, 2, "Warning: more DTS frames of track " << track << " end so: they are not listed.");
            else
                LTRACE(LT_WARN, 2,
                       "Warning: the DTS frame of track "
                           << track << " at " << floatToTime((std::max)(frameSeconds, 0.0)) << " ends in " << zeros
                           << " zero bytes: its burst may be cut short, as where the source stops inside it. It is "
                              "kept in its place.");
        }
    }
    // the mux lets the packet behind any of these wait for the other streams (takeMarkGap)
    clock.markGap += static_cast<double>(forward) * INTERNAL_PTS_FREQ / 1e9;
    if (rez == AbstractStreamReader::NEED_MORE_DATA)
    {
        // The samples read, and the gaps of the container in them: those held here, and those given by time that
        // begin in front of where the samples have got to; less what the clock stands ahead by. Of a gap by time one
        // burst period is kept back until the frame behind it tells how far the clock stands ahead there, so that
        // the time said here is not taken back where the gap's time is right: not by that frame, and not against the
        // time said before the gap.
        const double ahead = static_cast<double>(m_aheadNs) * INTERNAL_PTS_FREQ / 1e9;
        double owed = static_cast<double>(owedNs(at)) * INTERNAL_PTS_FREQ / 1e9;
        const int64_t gapNs =
            dueGapsNs(m_timeGaps, (clock.curPts + owed - ahead - PTS_CONST_OFFSET) * 1e9 / INTERNAL_PTS_FREQ);
        const double gap = static_cast<double>(gapNs - (std::min)(gapNs, m_lastPeriodNs)) * INTERNAL_PTS_FREQ / 1e9;
        owed = (std::max)((std::max)(0.0, owed - ahead), owed + gap - ahead);
        const auto add = static_cast<int64_t>(owed * clock.stretch);
        avPacket.decodeTime += add;
        avPacket.presentTime += add;
    }
}

// ** A PASSAGE WITHOUT PACKED SOUND IS SAID. ** As a pause of the sound of a container is: where the samples of a
// second and more hold no frame, the sound stops there and goes on behind them. Samples that are not silent there
// (plain sound, a menu, sound packed in another form) are not carried by the track: that is a warning. Samples in
// front of the first frame are no pause: the sound begins that much behind the start of the track.
void BurstUnpacker::sayPassage(const int track, const double from, const Move& move) const
{
    const int64_t ms = (move.ns + 500000) / 1000000;
    if (move.first && move.other * 100 >= move.bytes)
        LTRACE(LT_WARN, 2,
               "Warning: the packed sound of track "
                   << track << " begins " << ms
                   << " ms behind the start of its samples: they hold other sound before it, plain or packed in "
                      "another form, which is left out.");
    else if (move.first)
        LTRACE(LT_INFO, 2,
               "The packed sound of track " << track << " begins " << ms
                                            << " ms behind the start of its samples, which are silent before it.");
    else if (move.other * 100 >= move.bytes)
        LTRACE(LT_WARN, 2,
               "Warning: the packed sound of track "
                   << track << " stops at " << floatToTime((std::max)(from, 0.0)) << " for " << ms
                   << " ms: its samples hold other sound there, plain or packed in another form, which is left out. "
                      "It goes on after a gap, at its own time.");
    else
        LTRACE(LT_INFO, 2,
               "The packed sound of track " << track << " stops at " << floatToTime((std::max)(from, 0.0)) << " for "
                                            << ms
                                            << " ms, where its samples are silent, and goes on after a gap, at its "
                                               "own time.");
}

// The samples of m_pending up to `end` are looked at: their frames go to m_out, the marks of the container and the
// moves of the clock to the frames they belong to, and what was taken is removed. `closed`: a file of a join ends at
// `end`. `last`: the track ends there.
void BurstUnpacker::takeSamples(const size_t end, const bool closed, const bool last)
{
    // The marks of the container whose byte lies in these samples get their place in the samples: the bytes handed
    // on count the header of each file, the samples do not. (A mark inside a header is at the first sample behind it.)
    size_t placed = 0;
    for (; placed < m_jumps.size() && m_jumps[placed][0] < m_handAt + static_cast<int64_t>(end); ++placed)
    {
        std::array<int64_t, 4> mark = m_jumps[placed];
        mark[0] = m_sampleAt + (std::max)(int64_t{0}, mark[0] - m_handAt);
        m_marks.push_back(mark);
        m_markOutside.push_back(-1);
    }
    m_jumps.erase(m_jumps.begin(), m_jumps.begin() + static_cast<std::ptrdiff_t>(placed));
    // A gap mark of the container says that samples are missing in front of its byte: no burst reaches across it
    std::vector<size_t> breaks;
    for (const size_t place : m_breaks)
        if (place <= end)
            breaks.push_back(place);
    // (and a mark of samples missing, AbstractDemuxer::HOLE_MARK)
    for (const auto& mark : m_marks)
        if ((mark[3] >= 0 || mark[3] == AbstractDemuxer::HOLE_MARK) && mark[0] > m_sampleAt &&
            mark[0] - m_sampleAt < static_cast<int64_t>(end))
            breaks.push_back(static_cast<size_t>(mark[0] - m_sampleAt));
    std::sort(breaks.begin(), breaks.end());
    std::vector<Frame> frames;
    std::vector<Cut> cuts;
    Unpack how;
    how.codec = m_codec;
    how.limit = end;
    how.closed = closed;
    how.outside = &m_outside;
    how.frames = &frames;
    how.breaks = &breaks;
    how.cuts = &cuts;
    // the bytes that are no burst and no filling in front of each mark looked at for the first time: the samples in
    // front of a gap mark and those behind it are said each for what they hold
    std::vector<size_t> countAt, countFor;
    std::vector<int64_t> counted;
    for (size_t k = 0; k < m_marks.size(); ++k)
        if (m_markOutside[k] < 0)
        {
            const auto at = static_cast<size_t>((std::max)(int64_t{0}, m_marks[k][0] - m_sampleAt));
            countAt.push_back(countAt.empty() ? at : (std::max)(at, countAt.back()));
            countFor.push_back(k);
        }
    how.countAt = &countAt;
    how.counted = &counted;
    unpack(m_pending, m_out, last, how);
    for (size_t n = 0; n < countFor.size() && n < counted.size(); ++n) m_markOutside[countFor[n]] = counted[n];
    for (const Cut& cut : cuts)
        if (cut.bytes > 0)
            m_cutsToSay.push_back({closed && cut.at + 8 + cut.bytes == end ? m_file : 0, cut.bytes});

    size_t mark = 0;
    for (size_t i = 0; i < frames.size(); ++i)
    {
        const Frame& frame = frames[i];
        const int64_t at = m_passed + static_cast<int64_t>(frame.out) - MAX_AV_PACKET_SIZE;
        const int64_t place = m_sampleAt + static_cast<int64_t>(frame.at);
        const int64_t other = frame.outside - m_outsideAtFrame;
        m_outsideAtFrame = frame.outside;
        // the rate the samples run at: that of the first frame that names one, from that frame on
        const int64_t rate = frameRate(frames, i);
        if (m_rate == 0)
            m_rate = rate;
        const size_t firstMark = mark;
        bool timed = false;  // a mark with a time or a gap is among them (a mark of samples missing is a break only)
        for (; mark < m_marks.size() && m_marks[mark][0] <= place; ++mark)
            timed = timed || m_marks[mark][3] != AbstractDemuxer::HOLE_MARK;
        int64_t backNs = 0;
        if (!timed)
        {
            // samples without a burst lie in front of it: it comes that much later. Or it begins in front of the
            // end of the period before it: the reader's clock then stands ahead of the samples (afterRead)
            if (place > m_clockAt)
                addMove(at, place - m_clockAt, other);
            else if (place < m_clockAt && m_rate > 0)
                backNs = (m_clockAt - place) * INT64_C(1000000000) / m_rate;
            m_clockAt = place;
        }
        else
        {
            // The marks of the container go to this frame, the first whose burst begins at their byte or behind it.
            // A gap mark keeps the time the container gave it, which is that of the sample at its byte: the samples
            // without a burst in front of it are counted before it, those from it to the burst behind it, each as a
            // move of its own. (The time of a PES is moved on by the samples up to the burst, as it was.)
            int64_t from = m_clockAt;
            int64_t outsideSaid = frame.outside - other;  // the count at the frame before
            const size_t movesBefore = m_moves.size();
            for (size_t k = firstMark; k < mark; ++k)
            {
                std::array<int64_t, 4> jump = m_marks[k];
                if (jump[3] == AbstractDemuxer::HOLE_MARK)
                    continue;  // a break only: no time, nothing for the reader
                const int64_t markPlace = jump[0];
                jump[0] = at;
                if (jump[3] >= 0)
                {
                    const int64_t here = (std::max)(outsideSaid, (std::min)(frame.outside, m_markOutside[k]));
                    if (markPlace > from)
                        addMove(at, markPlace - from, here - outsideSaid);
                    outsideSaid = here;
                    from = markPlace;
                    for (size_t m = movesBefore; m < m_moves.size(); ++m) m_moves[m].gapsBehind += jump[3];
                    m_gapsHanded.push_back({at, jump[3]});
                }
                else if (m_rate > 0)
                {
                    // The time of a PES. No demuxer gives one for a PCM track today. Samples without bursts in front
                    // of a frame that has one are not made a move here, as the reader mostly only measures by such a
                    // time: where a demuxer comes to give them for PCM, those samples have to become a move as in
                    // front of a gap mark, or the frame comes early by them.
                    const int64_t bytes = place - markPlace;
                    jump[1] += bytes / m_rate * INT64_C(1000000000) + bytes % m_rate * INT64_C(1000000000) / m_rate;
                    from = place;
                }
                m_ready.push_back(jump);
            }
            if (place > from)
                addMove(at, place - from, frame.outside - outsideSaid);
            m_clockAt = place;
        }
        // Frames at another rate from here on, as a later file of a join can hold. The samples in front of the first
        // of them were timed at the rate before, as they were said while they were read.
        if (rate > 0 && rate != m_rate)
        {
            m_rate = rate;
            m_movedBytes = 0;
        }
        const size_t frameEnd = i + 1 < frames.size() ? frames[i + 1].out : m_out.size();
        const int64_t period = periodBytes(m_codec, frame.kind, m_out.data() + frame.out, frameEnd - frame.out);
        m_clockAt += period;
        const int64_t periodNs = m_rate > 0 ? period * INT64_C(1000000000) / m_rate : 0;
        if (m_rate > 0)
            m_lastPeriodNs = periodNs;
        int64_t zeroBytes = 0;
        if (m_codec == Codec::dts)
        {
            // the zero bytes the frame ends in (see ZERO_END)
            size_t zeros = 0;
            while (zeros < frameEnd - frame.out && m_out[frameEnd - 1 - zeros] == 0) ++zeros;
            if (static_cast<int64_t>(zeros) >= ZERO_END && zeros * 2 >= frameEnd - frame.out)
                zeroBytes = static_cast<int64_t>(zeros);
        }
        m_handed.push_back({at, static_cast<int64_t>(frameEnd - frame.out), backNs, periodNs, zeroBytes, false});
        m_frameHanded = true;
    }
    m_marks.erase(m_marks.begin(), m_marks.begin() + static_cast<std::ptrdiff_t>(mark));
    m_markOutside.erase(m_markOutside.begin(), m_markOutside.begin() + static_cast<std::ptrdiff_t>(mark));
    // marks behind the last burst of the track
    if (last)
    {
        m_marks.insert(m_marks.end(), m_jumps.begin(), m_jumps.end());
        m_jumps.clear();
        for (std::array<int64_t, 4> jump : m_marks)
        {
            if (jump[3] == AbstractDemuxer::HOLE_MARK)
                continue;
            jump[0] = m_passed + static_cast<int64_t>(m_out.size()) - MAX_AV_PACKET_SIZE;
            m_ready.push_back(jump);
            if (jump[3] >= 0)
                m_gapsHanded.push_back({jump[0], jump[3]});
        }
        m_marks.clear();
        m_markOutside.clear();
    }

    const size_t used = how.used;
    m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(used));
    m_handAt += static_cast<int64_t>(used);
    m_sampleAt += static_cast<int64_t>(used);
    size_t kept = 0;
    for (const size_t place : m_breaks)
        if (place > used)
            m_breaks[kept++] = place - used;
    m_breaks.resize(kept);
    m_headerLooked = m_headerLooked > used ? m_headerLooked - used : 0;
    // samples read behind the clock for which no frame has come: the reader says how far they have got
    m_creditBytes = (std::max)(int64_t{0}, m_sampleAt - m_clockAt);
}

BurstUnpacker::Hand BurstUnpacker::take(const uint8_t* data, const uint32_t dataLen, const bool lastBlock,
                                        const Source source)
{
    const bool lpcmTrack = source == Source::lpcmTrack;
    const bool has = data != nullptr && dataLen > 0;
    // a container's frames, each with its own time, are passed on as they come
    if (m_state == State::unknown && source == Source::other)
        m_state = State::no;
    // Of a transport stream, only a track whose first block begins with three headers of 16-bit stereo LPCM, each
    // where the samples of the one before end, is looked at: the frames of a coded track are not kept back.
    if (m_state == State::unknown && lpcmTrack && has && m_pending.empty() &&
        !lpcmStartAt(data, (std::min)(static_cast<size_t>(dataLen), static_cast<size_t>(LPCM_FIRST))))
        m_state = State::no;
    if (m_state == State::no)
    {
        m_ready.insert(m_ready.end(), m_jumps.begin(), m_jumps.end());
        m_jumps.clear();
        m_out = std::vector<uint8_t>();
        return Hand::asGiven;
    }
    if (m_state == State::unknown)
    {
        // Told from the start of the file or track: its header and the first bursts behind it. Where they do not lie
        // in the first block, as behind a large chunk of tags, the blocks are kept until they do, as far as the
        // listing looks: the listing named such a file as packed sound, and the mux read its samples as frames.
        const bool held = !m_pending.empty();
        if (!held && !has)
            return Hand::asGiven;
        if (held && has)
            m_pending.insert(m_pending.end(), data, data + dataLen);
        const uint8_t* start = held ? m_pending.data() : data;
        const size_t seen = held ? m_pending.size() : dataLen;
        const int len = static_cast<int>((std::min)(seen, static_cast<size_t>(1) << 30));
        int at = 0;
        bool more = false;
        WavForm form = WavForm::none;
        if (!lpcmTrack)
            form = wavForm(start, len, at, &more, m_codec);
        else if (lpcmBurstsAt(start, len, m_codec, &more))
            form = WavForm::bursts;
        m_srcIn += dataLen;
        if (form != WavForm::bursts && more && !lastBlock && seen < DETECT_STREAM_BUFFER_SIZE)
        {
            if (!held)
                m_pending.assign(data, data + dataLen);
            m_out.assign(MAX_AV_PACKET_SIZE, 0);
            return Hand::nothing;  // more of it first
        }
        if (form != WavForm::bursts)
        {
            m_state = State::no;
            m_ready.insert(m_ready.end(), m_jumps.begin(), m_jumps.end());
            m_jumps.clear();
            if (!held)
                return Hand::asGiven;
            // the blocks kept, as they are
            m_out.assign(MAX_AV_PACKET_SIZE, 0);
            m_out.insert(m_out.end(), m_pending.begin(), m_pending.end());
            m_pending = std::vector<uint8_t>();
            return Hand::kept;
        }
        m_state = State::yes;
        m_foundNow = true;
        if (!held)
            m_pending.assign(data, data + dataLen);
        if (lpcmTrack)
        {
            // what was kept is the LPCM track, and the marks kept are at its bytes
            m_lpcm = true;
            m_lpcmPending.swap(m_pending);
            m_lpcmJumps.swap(m_jumps);
        }
        else
        {
            // The header of the file is no samples: it is left out here, and its bytes count as outside the bursts,
            // as they did when they were looked through with the samples
            for (int i = 0; i < at; ++i)
                if (m_pending[static_cast<size_t>(i)] != 0)
                    ++m_outside;
            m_pending.erase(m_pending.begin(), m_pending.begin() + at);
            m_handAt = at;
        }
    }
    else
    {
        // a later file of a join of files begins with this block
        if (m_fileStarts && !m_lpcm && has)
            m_breaks.push_back(m_pending.size());
        std::vector<uint8_t>& pending = m_lpcm ? m_lpcmPending : m_pending;
        if (has)
            pending.insert(pending.end(), data, data + dataLen);
        m_srcIn += dataLen;
    }
    m_fileStarts = false;
    m_out.assign(MAX_AV_PACKET_SIZE, 0);
    if (m_lpcm)
    {
        // the LPCM track in the form of the samples of a WAV, and its marks at bytes of those samples
        const int64_t lpcmBase = m_srcIn - static_cast<int64_t>(m_lpcmPending.size());
        std::vector<std::array<int64_t, 2>> pes;
        const size_t before = m_pending.size();
        std::vector<size_t> fileEnds;
        for (const int64_t join : m_lpcmJoins)
            if (join > lpcmBase)
                fileEnds.push_back(static_cast<size_t>(join - lpcmBase));
        lpcmToWav(m_lpcmPending, m_pending, lastBlock, &pes, &m_outside, &m_breaks, &m_lpcmPassed, &fileEnds);
        const int64_t turned = m_srcIn - static_cast<int64_t>(m_lpcmPending.size());
        while (!m_lpcmJumps.empty() && (m_lpcmJumps.front()[0] < turned || lastBlock))
        {
            std::array<int64_t, 4> jump = m_lpcmJumps.front();
            jump[0] = placeOfLpcm(jump[0], lpcmBase, pes, before);
            m_jumps.push_back(jump);
            m_lpcmJumps.erase(m_lpcmJumps.begin());
        }
        // Where a later file of a join begins, the file before ends: no burst reaches across, and what is open
        // there is let go, unless the two files are one recording (goesOnBehind)
        while (!m_lpcmJoins.empty() && (m_lpcmJoins.front() < turned || lastBlock))
        {
            m_seams.push_back(m_sampleAt + placeOfLpcm(m_lpcmJoins.front(), lpcmBase, pes, before) - m_handAt);
            m_lpcmJoins.erase(m_lpcmJoins.begin());
        }
        while (!m_seams.empty())
        {
            const auto seam = static_cast<size_t>((std::max)(int64_t{0}, m_seams.front() - m_sampleAt));
            takeSamples((std::min)(seam, m_pending.size()), false, false);  // the frames whole in the file before
            const auto open =
                (std::min)(static_cast<size_t>((std::max)(int64_t{0}, m_seams.front() - m_sampleAt)), m_pending.size());
            const int goesOn = goesOnBehind(open, lastBlock);
            if (goesOn < 0)
                break;  // the samples behind the joint tell, with the next block
            if (goesOn == 0)
                takeSamples(open, true, false);
            ++m_file;
            m_seams.erase(m_seams.begin());
        }
        if (m_seams.empty())
            takeSamples(m_pending.size(), false, lastBlock);
    }
    else
        while (true)
        {
            if (m_inHeader)
            {
                // the header of a later file: left out as the first one is, once its data are found
                const int len = static_cast<int>((std::min)(m_pending.size(), static_cast<size_t>(1) << 30));
                const int at = wavDataAt(m_pending.data(), len);
                if (at < 0 && !lastBlock && m_pending.size() < DETECT_STREAM_BUFFER_SIZE)
                    break;  // more of the file first
                m_inHeader = false;
                if (at < 0)
                {
                    m_headerLooked = (std::min)(m_pending.size(), static_cast<size_t>(12));  // read on as samples
                    continue;
                }
                for (int i = 0; i < at; ++i)
                    if (m_pending[static_cast<size_t>(i)] != 0)
                        ++m_outside;
                m_pending.erase(m_pending.begin(), m_pending.begin() + at);
                m_handAt += at;
                for (size_t& place : m_breaks) place = place > static_cast<size_t>(at) ? place - at : 0;
                m_headerLooked = 0;
                continue;
            }
            // The header of a later file of a join in the samples: "RIFF", four bytes of a size, "WAVE". The last
            // bytes that may be its start wait for the next block.
            const size_t size = m_pending.size();
            size_t header = SIZE_MAX;
            size_t hold = size;
            for (size_t at = m_headerLooked; at < size; ++at)
            {
                const void* hit = memchr(m_pending.data() + at, 'R', size - at);
                if (hit == nullptr)
                    break;
                at = static_cast<size_t>(static_cast<const uint8_t*>(hit) - m_pending.data());
                const size_t have = size - at;
                if (memcmp(m_pending.data() + at, "RIFF", (std::min)(have, size_t{4})) != 0 ||
                    (have > 8 && memcmp(m_pending.data() + at + 8, "WAVE", (std::min)(have - 8, size_t{4})) != 0))
                    continue;
                if (have >= 12)
                    header = at;
                else
                    hold = at;
                break;
            }
            if (header == SIZE_MAX)
            {
                m_headerLooked = hold;
                takeSamples(lastBlock ? size : hold, false, lastBlock);
                break;
            }
            // the file before ends where the header begins: no burst reaches across, and what is open there is let go
            takeSamples(header, true, false);
            ++m_file;
            m_inHeader = true;
        }
    m_passed += static_cast<int64_t>(m_out.size() - MAX_AV_PACKET_SIZE);
    return Hand::frames;
}

void BurstUnpacker::joinStartsAt(const Source source, const int64_t atByte)
{
    if (source == Source::lpcmTrack && m_state != State::no)
        m_lpcmJoins.push_back(atByte);
}

int BurstUnpacker::goesOnBehind(const size_t open, const bool last) const
{
    const size_t size = m_pending.size();
    if (open < 10 || !preambleAt(m_pending.data()))
        return 1;  // no burst is open in front of the joint
    const int kind = m_pending[4] & 0x1F;
    const size_t length = m_pending[6] | static_cast<size_t>(m_pending[7]) << 8;
    size_t bytes = kind == 21 && m_codec == Codec::ac3 ? length : (length + 7) / 8;
    if (!burstOf(m_codec, kind, m_pending[8], m_pending[9]) || bytes < 2)
        return 1;
    if (m_codec == Codec::dts)
    {
        bool more = false;
        bytes = dtsFrameBytes(m_pending, 0, size, bytes, more);
    }
    if (8 + (bytes + 1) / 2 * 2 <= open)
        return 1;  // its frame is whole in front of the joint
    // one recording: the next burst begins one burst period behind this one (the words of the frame are stored low
    // byte first: its bytes 4 and 5 for the samples a DTS frame names)
    const uint8_t head[6] = {
        0, 0, 0, 0, size > 13 ? m_pending[13] : uint8_t{0}, size > 12 ? m_pending[12] : uint8_t{0}};
    const auto next = static_cast<size_t>(periodBytes(m_codec, kind, head, size > 13 ? 6 : 0));
    if (next + 10 > size)
        return last ? 0 : -1;
    return preambleAt(m_pending.data() + next) &&
                   burstOf(m_codec, m_pending[next + 4] & 0x1F, m_pending[next + 8], m_pending[next + 9])
               ? 1
               : 0;
}

int64_t BurstUnpacker::placeOfLpcm(const int64_t at, const int64_t lpcmBase,
                                   const std::vector<std::array<int64_t, 2>>& pes, const size_t before) const
{
    // the PES the byte lies in, or the last before it where it lies in bytes passed over
    size_t p = pes.size();
    while (p > 0 && lpcmBase + pes[p - 1][0] > at) --p;
    if (p == 0)
        return m_handAt + static_cast<int64_t>(before);
    const int64_t end = p < pes.size() ? pes[p][1] : static_cast<int64_t>(m_pending.size());
    const int64_t into = at - lpcmBase - pes[p - 1][0] - 4;
    return m_handAt + (std::min)(end, pes[p - 1][1] + (std::max)(int64_t{0}, into));
}

void BurstUnpacker::say(const std::string& name, const int track, const Source source, const bool lastBlock,
                        const bool quiet)
{
    const bool found = m_foundNow;
    m_foundNow = false;
    std::vector<CutSaid> cuts;
    cuts.swap(m_cutsToSay);
    if (quiet)
        return;
    if (found)
        LTRACE(LT_INFO, 2,
               "The " << (m_codec == Codec::dts ? "DTS" : "sound") << " of track " << track
                      << " is packed for a digital audio output (IEC 61937) in "
                      << (source == Source::file ? "the samples of a WAVE file." : "the PCM of the track.")
                      << " Its frames are taken out of it.");
    // ** A FRAME THAT IS CUT OFF IS LEFT OUT, AND SAID. ** As the frame the end of a file cuts off is: the first ones
    // each with a line, the rest counted.
    for (const CutSaid& cut : cuts)
    {
        if (m_cutsSaid >= CUTS_SAID)
        {
            ++m_cutsMore;
            continue;
        }
        ++m_cutsSaid;
        if (cut.file > 0)
            LTRACE(LT_WARN, 2,
                   name << " stream (track " << track << "): file " << cut.file << " of the join ends inside a frame, "
                        << cut.bytes << " bytes left out");
        else
            LTRACE(LT_WARN, 2,
                   name << " stream (track " << track << "): a frame is cut off after " << cut.bytes
                        << " bytes, where data of the track are missing or a joined file ends, and is left out");
    }
    if (!lastBlock)
        return;
    if (m_cutsMore > 0)
        LTRACE(LT_WARN, 2,
               name << " stream (track " << track << "): " << m_cutsMore
                    << " more frames were cut off in the same way and left out");
    m_cutsMore = 0;
    // ** WHAT CANNOT BE TIMED IS SAID. ** Samples without sound packed in them are timed at the rate the frames name;
    // where they came before any frame named one, they count for nothing, as they did before
    if (m_untimed && !m_untimedSaid)
    {
        m_untimedSaid = true;
        LTRACE(LT_WARN, 2,
               "Warning: the frames of the packed sound of track "
                   << track
                   << " name no sample rate where its samples hold no frame: those samples could not be timed, and "
                      "the sound behind them comes early by their length.");
    }
    // The samples of a container's track that go on behind its last frame: the sound ends there, the track does not.
    // (Of a file of its own the bytes behind the last frame are said below, as they were.)
    if (source != Source::file && !m_endSaid && m_rate > 0 && m_creditBytes >= m_rate)
    {
        m_endSaid = true;
        const int64_t ms = (nsOf(m_creditBytes) + 500000) / 1000000;
        if ((m_outside - m_outsideAtFrame) * 100 >= m_creditBytes)
            LTRACE(LT_WARN, 2,
                   "Warning: the packed sound of track "
                       << track << " ends " << ms
                       << " ms before its samples do: they hold other sound to the end, plain or packed in another "
                          "form, which is left out.");
        else
            LTRACE(LT_INFO, 2,
                   "The packed sound of track " << track << " ends " << ms
                                                << " ms before its samples do, which are silent to the end.");
    }
    // ** WHAT IS NOT PACKED SOUND IS SAID. ** Bytes that are no burst and no filling are passed over: the header of
    // the file, and tags. A file of plain frames joined behind such a WAV was passed over whole in the same way, and
    // the job ended as done with that file missing.
    if (m_outside > 65536)
    {
        if (source == Source::file)
            LTRACE(LT_WARN, 2,
                   "Warning: " << m_outside << " bytes of track " << track
                               << " are not sound packed for a digital audio output, and were left out. A file of "
                                  "another form joined to it, such as plain "
                               << (m_codec == Codec::dts ? "DTS" : "AC-3")
                               << " frames, is not read: join files of one form.");
        else
            LTRACE(LT_WARN, 2,
                   "Warning: " << m_outside << " bytes of the PCM of track " << track
                               << " are not sound packed for a digital audio output, and were left out.");
        m_outside = 0;
        m_outsideAtFrame = 0;
    }
}
