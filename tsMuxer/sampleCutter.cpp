// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "sampleCutter.h"
#include "vodCoreException.h"

#include <fs/discImage.h>
#include <fs/file.h>
#include <fs/nameAlias.h>
#include <types/types.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <stdexcept>
#include <system_error>

#include "encryptedInput.h"
#include "vod_common.h"
#include "zlib.h"

namespace sample
{
namespace
{
using Bytes = std::vector<uint8_t>;
constexpr int64_t NO_TIME = INT64_MIN;
constexpr int64_t MB = 1000000;

std::string lower(std::string s)
{
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string extensionOf(const std::string& name)
{
    const size_t slash = name.find_last_of("/\\");
    const size_t dot = name.rfind('.');
    return dot == std::string::npos || (slash != std::string::npos && dot < slash) ? std::string()
                                                                                   : lower(name.substr(dot));
}

std::string mb(const int64_t bytes)
{
    char s[32];
    std::snprintf(s, sizeof(s), "%.1f MB", static_cast<double>(bytes) / MB);
    return s;
}

std::string clock(const double seconds)
{
    const auto t = static_cast<int64_t>(seconds * 1000 + 0.5);
    char s[32];
    std::snprintf(s, sizeof(s), "%d:%02d:%02d.%03d", static_cast<int>(t / 3600000), static_cast<int>(t / 60000 % 60),
                  static_cast<int>(t / 1000 % 60), static_cast<int>(t % 1000));
    return s;
}

// A file on the drive, opened by the system: not through File, which reads a source tsMuxeR has turned into a Matroska
// file in memory (an Ogg file, a subtitle script) as that Matroska file once the source has been listed. Only a file
// inside a disc image, which the system cannot open, is read through File (class Source).
std::FILE* openFile(const std::string& name, const bool write)
{
#ifdef _WIN32
    return _wfopen(toWide(windowsPath(name)).data(), write ? L"wb" : L"rb");
#else
    return std::fopen(name.c_str(), write ? "wb" : "rb");
#endif
}

// the name for std::filesystem, as openFile opens it (a long path on Windows with its prefix)
std::filesystem::path fsName(const std::string& name)
{
#ifdef _WIN32
    return {toWide(windowsPath(name)).data()};
#else
    return {name};
#endif
}

bool seekFile(std::FILE* f, const int64_t pos, const int whence)
{
#ifdef _WIN32
    return _fseeki64(f, pos, whence) == 0;
#else
    return fseeko(f, static_cast<off_t>(pos), whence) == 0;
#endif
}

// The source, read at any place
class Source
{
   public:
    explicit Source(const std::string& name)
        : m_name(name), m_file(discImage::isInside(name) ? nullptr : openFile(name, false))
    {
        if (discImage::isInside(name))
        {
            if (!m_image.open(name.c_str(), File::ofRead))
                throw std::runtime_error("The file " + name + " cannot be opened.");
            m_size = m_image.size();
            return;
        }
        if (m_file == nullptr || !seekFile(m_file, 0, SEEK_END))
            throw std::runtime_error("The file " + name + " cannot be opened.");
#ifdef _WIN32
        m_size = _ftelli64(m_file);
#else
        m_size = ftello(m_file);
#endif
    }
    ~Source()
    {
        if (m_file)
            std::fclose(m_file);
    }
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;
    [[nodiscard]] int64_t size() const { return m_size; }
    // up to n bytes from pos: fewer at the end of the file
    Bytes read(const int64_t pos, const int64_t n) const
    {
        Bytes b;
        if (pos < 0 || pos >= m_size || n <= 0)
            return b;
        if (m_image.isOpen())
        {
            if (m_image.seek(pos) != pos)
                return b;
            b.resize(static_cast<size_t>(std::min(n, m_size - pos)));
            b.resize(static_cast<size_t>(std::max(m_image.read(b.data(), static_cast<uint32_t>(b.size())), 0)));
            return b;
        }
        if (!seekFile(m_file, pos, SEEK_SET))
            return b;
        b.resize(static_cast<size_t>(std::min(n, m_size - pos)));
        const size_t got = std::fread(b.data(), 1, b.size(), m_file);
        const int why = errno;
        b.resize(got);
        if (std::ferror(m_file) != 0)
        {
            failedReads::note(std::generic_category().message(why) + " (" + m_name + ", at byte " +
                              std::to_string(pos + static_cast<int64_t>(got)) + ")");
            std::clearerr(m_file);
        }
        return b;
    }
    // the first place at or after from where match(bytes, at) holds, searched up to limit bytes; -1 if none
    int64_t find(int64_t from, const int64_t limit, const size_t window,
                 const std::function<bool(const uint8_t*, size_t)>& match) const
    {
        constexpr int64_t CHUNK = 1 << 20;
        const int64_t end = std::min(m_size, from + limit);
        while (from < end)
        {
            const Bytes b = read(from, std::min(CHUNK, end - from) + static_cast<int64_t>(window));
            if (b.size() < window)
                return -1;
            const size_t stop = std::min(b.size() - window + 1, static_cast<size_t>(std::min(CHUNK, end - from)));
            for (size_t i = 0; i < stop; ++i)
                if (match(b.data() + i, b.size() - i))
                    return from + static_cast<int64_t>(i);
            from += static_cast<int64_t>(stop);
        }
        return -1;
    }

    // the last place before `before` (and at most limit bytes before it) where match holds; -1 if none
    int64_t findBack(const int64_t before, const int64_t limit, const size_t window,
                     const std::function<bool(const uint8_t*, size_t)>& match) const
    {
        constexpr int64_t CHUNK = 1 << 20;
        const int64_t floor = std::max<int64_t>(0, before - limit);
        for (int64_t to = before; to > floor;)
        {
            const int64_t from = std::max(floor, to - CHUNK);
            const Bytes b = read(from, to - from + static_cast<int64_t>(window));
            for (int64_t i =
                     std::min<int64_t>(to - from, static_cast<int64_t>(b.size()) - static_cast<int64_t>(window));
                 i-- > 0;)
                if (match(b.data() + i, b.size() - static_cast<size_t>(i)))
                    return from + i;
            to = from;
        }
        return -1;
    }

   private:
    std::string m_name;
    std::FILE* m_file;
    File m_image;
    int64_t m_size = 0;
};

class Target
{
   public:
    // shown: the name the error gives, when it is not name (the zip, written under a temporary name). The error has
    // the system's reason: a zip that could not be written was refused without one.
    explicit Target(const std::string& name, const std::string& shown = std::string()) : m_file(openFile(name, true))
    {
        if (const int error = errno; m_file == nullptr)
            throw OutputError("The file " + (shown.empty() ? name : shown) +
                              " cannot be written: " + std::strerror(error) + ".");
    }
    ~Target()
    {
        if (m_file)
            std::fclose(m_file);
    }
    Target(const Target&) = delete;
    Target& operator=(const Target&) = delete;
    void write(const uint8_t* data, const size_t n)
    {
        if (stopSignal() != 0)  // a stop request (main.cpp watches it in the sample mode): the zip is not finished
            throw OutputError("The sample was stopped before it was written.");
        if (n > 0 && std::fwrite(data, 1, n, m_file) != n)
            throw OutputError("The sample cannot be written: the disc may be full.");
        m_written += static_cast<int64_t>(n);
    }
    void write(const Bytes& b) { write(b.data(), b.size()); }
    void copy(const Source& src, int64_t from, const int64_t to)
    {
        while (from < to)
        {
            const Bytes b = src.read(from, std::min<int64_t>(to - from, 4 << 20));
            if (b.empty())
                break;
            write(b);
            from += static_cast<int64_t>(b.size());
        }
    }
    [[nodiscard]] int64_t written() const { return m_written; }
    void close()
    {
        std::FILE* const f = m_file;
        m_file = nullptr;
        if (f && std::fclose(f) != 0)
            throw OutputError("The sample cannot be written: the disc may be full.");
    }

   private:
    std::FILE* m_file;
    int64_t m_written = 0;
};

// ** A SOURCE WHOSE FORM IS NOT READ GIVES ITS START AS IT IS. ** A file whose structure could not be read as its kind
// (no index in an MP4 file, no page at the start of an Ogg file, a file of a kind not known) gave no sample at all, and
// the fault was in that structure. From its start, its first bytes are taken now as they are (byteCut), with a
// warning; a part from its end or around a time is refused as before, as no place a reader can begin at is known
// there. The refusal is the message, the warning says what the sample holds.
// names: of a Matroska file, whose title and names cannot be blanked in bytes taken as they are; its start is taken
// only with --report-keep-names.
struct StructureError : std::runtime_error
{
    StructureError(const std::string& refusal, std::string w, const bool n = false)
        : std::runtime_error(refusal), warning(std::move(w)), names(n)
    {
    }
    std::string warning;
    bool names;
};

// The first bytes of the source as they are, as many as the sample may hold, with a warning
void byteCut(const Request& r, const Source& src, Target& out, Result& res, const std::string& warning)
{
    const int64_t end = std::min(src.size(), r.maxBytes);
    out.copy(src, 0, end);
    if (res.kind.empty())
        res.kind = "a file of a kind not known";
    const std::string line = warning + " Its first " + mb(end) + " are taken as they are.";
    res.lines.push_back(line);
    res.warnings.push_back(line);
    res.lines.push_back("Bytes 0 to " + std::to_string(end - 1) + " of the source (" + mb(end) + "), as they are.");
}

// Where a part of maxBytes is taken for the request, before it is moved to a place a reader can begin at: from the
// start, from the end, or with the time's place in the middle
int64_t roughStart(const Request& r, const int64_t size, const int64_t atByte)
{
    if (r.take == Take::Start)
        return 0;
    if (r.take == Take::End)
        return std::max<int64_t>(0, size - r.maxBytes);
    return std::clamp<int64_t>(atByte - r.maxBytes / 2, 0, std::max<int64_t>(0, size - r.maxBytes));
}

// The place of a time in a file whose clock rises with its bytes: the last place whose clock is not after the time
int64_t bisect(const int64_t size, const int64_t target, const int64_t step,
               const std::function<int64_t(int64_t)>& clockAt)
{
    int64_t lo = 0;
    int64_t hi = size;
    while (hi - lo > step)
    {
        const int64_t mid = lo + (hi - lo) / 2;
        const int64_t t = clockAt(mid);
        if (t == NO_TIME || t > target)
            hi = mid;
        else
            lo = mid;
    }
    return lo;
}

// ---- MPEG-TS and M2TS (H.222.0 2.4.3) ----

struct TsLayout
{
    // 188, 192 with the 4 byte time code of a Blu-ray clip in front, or 204 with 16 bytes of error correction after it
    int packet = 0;
    int sync = 0;  // the place of 0x47 in a packet
    int64_t first = 0;
};

// ** A TRANSPORT STREAM OF 204-BYTE PACKETS IS CUT AS ANY. ** Such a file, which tsMuxeR reads since 4.0.0, was not
// known here: a sample of it was refused, as "tsMuxeR does not know where a reader can begin in a file of this kind".
// Its packets are looked for after those of 188 and 192 bytes, and the cut steps by its packet as for them.
bool tsLayout(const Source& src, TsLayout& ts)
{
    const Bytes b = src.read(0, 192 * 8);  // five packets of 204 from any byte of the first end before byte 1020
    for (const int packet : {188, 192, 204})
        for (int64_t first = 0; first < packet; ++first)
        {
            const int sync = packet == 192 ? 4 : 0;
            int hits = 0;
            for (int k = 0; k < 5; ++k)
            {
                const size_t p = static_cast<size_t>(first + sync + k * packet);
                hits += p < b.size() && b[p] == 0x47 ? 1 : 0;
            }
            if (hits == 5)
            {
                ts = {packet, sync, first};
                return true;
            }
        }
    return false;
}

// ** A TRANSPORT STREAM WITH A DAMAGED START IS FOUND FURTHER IN. ** Its packets were looked for in the first 1536
// bytes only: a file whose start was zeros, junk or a bad block was refused as a file of a kind not known. They are
// looked for up to 8 MB in, five sync bytes in a row at the step of a packet, each packet with a field of adaptation
// (adaptation_field_control) that is not the reserved value 0, for a file the other forms did not take.
bool tsLayoutFurther(const Source& src, TsLayout& ts)
{
    constexpr int64_t LIMIT = 8 << 20;
    const Bytes b = src.read(0, LIMIT + 204 * 5);
    const size_t stop = std::min(b.size(), static_cast<size_t>(LIMIT));
    for (size_t at = 0; at < stop; ++at)
    {
        if (b[at] != 0x47)
            continue;
        for (const int packet : {188, 192, 204})
        {
            const int sync = packet == 192 ? 4 : 0;
            if (at < static_cast<size_t>(sync))
                continue;
            int hits = 0;
            for (int k = 0; k < 5; ++k)
            {
                const size_t p = at + static_cast<size_t>(k * packet);
                hits += p + 3 < b.size() && b[p] == 0x47 && (b[p + 3] & 0x30) != 0 ? 1 : 0;
            }
            if (hits == 5)
            {
                ts = {packet, sync, static_cast<int64_t>(at) - sync};
                return true;
            }
        }
    }
    return false;
}

int64_t tsAlign(const TsLayout& ts, const int64_t pos)
{
    return pos <= ts.first ? ts.first : ts.first + (pos - ts.first) / ts.packet * ts.packet;
}

// The clock of the first packet at or after pos that gives one: its PCR, or when a stream has none the PTS of a PES
int64_t tsClock(const Source& src, const TsLayout& ts, const int64_t pos, const bool usePts)
{
    constexpr int64_t SCAN = 4 << 20;
    const int64_t from = tsAlign(ts, pos);
    const Bytes b = src.read(from, SCAN);
    for (size_t p = 0; p + static_cast<size_t>(ts.packet) <= b.size(); p += static_cast<size_t>(ts.packet))
    {
        const uint8_t* h = b.data() + p + ts.sync;
        if (h[0] != 0x47)
            return NO_TIME;
        const int afc = h[3] >> 4 & 3;
        if (!usePts)
        {
            if ((afc & 2) && h[4] >= 7 && (h[5] & 0x10))
                return static_cast<int64_t>(h[6]) << 25 | h[7] << 17 | h[8] << 9 | h[9] << 1 | h[10] >> 7;
            continue;
        }
        if (!(h[1] & 0x40))
            continue;
        const size_t start = 4 + ((afc & 2) ? 1 + h[4] : 0);
        if (start + 14 > 188 || !(afc & 1))
            continue;
        const uint8_t* e = h + start;
        if (e[0] == 0 && e[1] == 0 && e[2] == 1 && (e[7] & 0x80))
            return static_cast<int64_t>(e[9] >> 1 & 7) << 30 | e[10] << 22 | (e[11] >> 1) << 15 | e[12] << 7 |
                   e[13] >> 1;
    }
    return NO_TIME;
}

void cutTs(const Request& r, const Source& src, Target& out, Result& res, const TsLayout& ts)
{
    res.kind = ts.packet == 192   ? "M2TS (192 byte packets)"
               : ts.packet == 204 ? "MPEG-TS (204 byte packets)"
                                  : "MPEG-TS (188 byte packets)";
    int64_t atByte = 0;
    if (r.take == Take::At)
    {
        bool usePts = tsClock(src, ts, 0, false) == NO_TIME;
        const int64_t t0 = tsClock(src, ts, 0, usePts);
        if (t0 == NO_TIME)
            throw std::runtime_error(
                "The transport stream gives no clock (PCR) and no PTS near its start, so a time "
                "cannot be found in it. Take its start or its end instead.");
        constexpr int64_t WRAP = int64_t{1} << 33;
        const auto target = static_cast<int64_t>(r.atSeconds * 90000);
        atByte = bisect(src.size(), target, ts.packet * 256,
                        [&](const int64_t pos)
                        {
                            const int64_t t = tsClock(src, ts, pos, usePts);
                            return t == NO_TIME ? NO_TIME : (t - t0 + WRAP) % WRAP;
                        });
        res.lines.push_back(std::string("The time was found by the ") + (usePts ? "PTS" : "PCR") +
                            " of the packets: " + clock(r.atSeconds) + " is near byte " + std::to_string(atByte) + ".");
    }
    int64_t start = tsAlign(ts, roughStart(r, src.size(), atByte));
    bool keyFound = false;
    if (start > ts.first)
    {
        // the next key picture: a packet of video that begins a PES with the random access indicator set (H.222.0
        // 2.4.3.5), and the PAT before it, so that the PAT and PMT come first and the video begins where it can be
        // decoded
        const Bytes b = src.read(start, 32 << 20);
        int64_t key = -1;
        for (size_t p = 0; p + static_cast<size_t>(ts.packet) <= b.size() && key < 0;
             p += static_cast<size_t>(ts.packet))
        {
            const uint8_t* h = b.data() + p + ts.sync;
            if (h[0] != 0x47)
                break;
            const int afc = h[3] >> 4 & 3;
            const size_t at = (afc & 2) ? 5 + h[4] : 4;
            if (!(h[1] & 0x40) || !(afc & 1) || at + 9 > 188)
                continue;
            const uint8_t* e = h + at;
            if (e[0] != 0 || e[1] != 0 || e[2] != 1 || !((e[3] >= 0xE0 && e[3] <= 0xEF) || e[3] == 0xFD))
                continue;
            const bool flagged = (afc & 2) && h[4] > 0 && (h[5] & 0x40);
            // a clip of a Blu-ray disc does not set the flag (its EP map names the key pictures): the parameters of
            // the sequence at the start of the PES then mark one, an H.264 SPS, an HEVC VPS, an MPEG-2 or VC-1
            // sequence header
            bool sequence = false;
            for (size_t i = 9 + e[8]; !flagged && !sequence && at + i + 5 <= 188; ++i)
                if (e[i] == 0 && e[i + 1] == 0 && e[i + 2] == 1)
                {
                    const uint8_t t = e[i + 3];
                    sequence = (t & 0x9F) == 0x07 && (t & 0x60) != 0;  // H.264 SPS, nal_ref_idc not 0
                    sequence = sequence || (t == 0x40 && e[i + 4] == 0x01) || t == 0xB3 || t == 0x0F;
                }
            if (flagged || sequence)
                key = start + static_cast<int64_t>(p);
        }
        if (key >= 0)
        {
            const int64_t from = tsAlign(ts, std::max(ts.first, key - (2 << 20)));
            const Bytes before = src.read(from, key - from);
            int64_t pat = -1;
            for (size_t p = 0; p + static_cast<size_t>(ts.packet) <= before.size(); p += static_cast<size_t>(ts.packet))
            {
                const uint8_t* h = before.data() + p + ts.sync;
                if (h[0] == 0x47 && (h[1] & 0x40) && (h[1] & 0x1F) == 0 && h[2] == 0)
                    pat = from + static_cast<int64_t>(p);
            }
            start = pat >= 0 ? pat : key;
            keyFound = true;
        }
    }
    // else from a PAT on: the PAT and PMT, which come again every few tenths of a second, then come first
    if (start > ts.first && !keyFound)
    {
        int64_t pat = -1;
        const Bytes b = src.read(start, 8 << 20);
        for (size_t p = 0; p + static_cast<size_t>(ts.packet) <= b.size() && pat < 0;
             p += static_cast<size_t>(ts.packet))
        {
            const uint8_t* h = b.data() + p + ts.sync;
            if (h[0] == 0x47 && (h[1] & 0x40) && (h[1] & 0x1F) == 0 && h[2] == 0)
                pat = start + static_cast<int64_t>(p);
        }
        if (pat >= 0)
            start = pat;
        else
            res.lines.push_back("No PAT was found after the place, so the sample begins at a packet without one.");
    }
    const int64_t end = std::min(src.size(), start + (r.maxBytes / ts.packet) * ts.packet);
    out.copy(src, start, end);
    res.lines.push_back("Bytes " + std::to_string(start) + " to " + std::to_string(end - 1) + " of the source (" +
                        mb(end - start) + "), from " +
                        (start == ts.first ? std::string("its start")
                         : keyFound        ? std::string("the PAT before a key picture")
                                           : std::string("a packet with the PAT")) +
                        ".");
}

// ---- Matroska (RFC 9559) ----

struct Element
{
    uint32_t id = 0;
    int64_t pos = 0;    // of the ID
    int64_t data = 0;   // of the data
    int64_t size = -1;  // of the data; -1 unknown
    [[nodiscard]] int64_t end(const int64_t limit) const { return size < 0 ? limit : data + size; }
};

bool readElement(const Bytes& b, const size_t at, Element& e, const int64_t base)
{
    if (at >= b.size() || b[at] == 0)
        return false;
    int idLen = 1;
    while (idLen <= 4 && !(b[at] & (0x80 >> (idLen - 1)))) ++idLen;
    if (idLen > 4 || at + idLen >= b.size())
        return false;
    uint32_t id = 0;
    for (int i = 0; i < idLen; ++i) id = id << 8 | b[at + i];
    const size_t s = at + idLen;
    if (b[s] == 0)
        return false;
    int sizeLen = 1;
    while (sizeLen <= 8 && !(b[s] & (0x80 >> (sizeLen - 1)))) ++sizeLen;
    if (sizeLen > 8 || s + sizeLen > b.size())
        return false;
    uint64_t size = b[s] & (0xFF >> sizeLen);
    bool allOnes = size == (0xFFu >> sizeLen);
    for (int i = 1; i < sizeLen; ++i)
    {
        size = size << 8 | b[s + i];
        allOnes = allOnes && b[s + i] == 0xFF;
    }
    e.id = id;
    e.pos = base + static_cast<int64_t>(at);
    e.data = e.pos + idLen + sizeLen;
    e.size = allOnes ? -1 : static_cast<int64_t>(size);
    return true;
}

Element elementAt(const Source& src, const int64_t pos)
{
    Element e;
    if (!readElement(src.read(pos, 12), 0, e, pos))
        e.id = 0;
    return e;
}

constexpr uint32_t MKV_SEGMENT = 0x18538067;
constexpr uint32_t MKV_CLUSTER = 0x1F43B675;
constexpr uint32_t MKV_INFO = 0x1549A966;
constexpr uint32_t MKV_TRACKS = 0x1654AE6B;
constexpr uint32_t MKV_CHAPTERS = 0x1043A770;

// The title and the track, edition and chapter names in a copy of Info, Tracks or Chapters, each byte made an "x", so
// that every size stays as it was
void blankNames(Bytes& b, size_t from, const size_t to)
{
    // Info, Tracks, Chapters, TrackEntry, EditionEntry, ChapterAtom, ChapterDisplay, and the EditionDisplay of later
    // Matroska versions
    static const uint32_t masters[] = {MKV_INFO, MKV_TRACKS, MKV_CHAPTERS, 0xAE, 0x45B9, 0xB6, 0x80, 0x4520};
    // Title, SegmentFilename, PrevFilename, NextFilename (RFC 9559 5.1.2), Name (5.1.4.1.18), ChapString, EditionString
    static const uint32_t names[] = {0x7BA9, 0x7384, 0x3C83AB, 0x3E83BB, 0x536E, 0x85, 0x4521};
    while (from < to)
    {
        Element e;
        if (!readElement(b, from, e, 0) || e.size < 0 || e.data + e.size > static_cast<int64_t>(to))
            return;
        if (std::find(std::begin(masters), std::end(masters), e.id) != std::end(masters))
            blankNames(b, static_cast<size_t>(e.data), static_cast<size_t>(e.data + e.size));
        else if (e.id == 0xBF)  // CRC-32: it would not match the blanked bytes; a Void of the same size in its place
            b[static_cast<size_t>(e.pos)] = 0xEC;
        else if (std::find(std::begin(names), std::end(names), e.id) != std::end(names))
            std::fill(b.begin() + static_cast<std::ptrdiff_t>(e.data),
                      b.begin() + static_cast<std::ptrdiff_t>(e.data + e.size), static_cast<uint8_t>('x'));
        from = static_cast<size_t>(e.data + e.size);
    }
}

void cutMatroska(const Request& r, const Source& src, Target& out, Result& res)
{
    res.kind = "Matroska";
    const Element ebml = elementAt(src, 0);
    if (ebml.id != 0x1A45DFA3 || ebml.size < 0)
        throw StructureError("The Matroska file has no EBML header.", "The Matroska file has no EBML header.", true);
    const Element segment = elementAt(src, ebml.end(0));
    if (segment.id != MKV_SEGMENT)
        throw StructureError("The Matroska file has no Segment after its EBML header.",
                             "The Matroska file has no Segment after its EBML header.", true);
    const int64_t segmentEnd = std::min(src.size(), segment.end(src.size()));

    // the elements of the segment: the clusters with their times, and the headers a reader needs
    struct Cluster
    {
        int64_t pos;
        int64_t end;
        int64_t time;
    };
    std::vector<Cluster> clusters;
    std::vector<Element> kept;
    int64_t timestampScale = 1000000;
    for (int64_t pos = segment.data; pos < segmentEnd;)
    {
        Element e = elementAt(src, pos);
        if (e.id == 0)
        {
            // damaged, or a cluster of unknown size ended: the next cluster by its ID
            const int64_t next = src.find(pos + 1, 64 << 20, 4, [](const uint8_t* p, size_t)
                                          { return p[0] == 0x1F && p[1] == 0x43 && p[2] == 0xB6 && p[3] == 0x75; });
            if (next < 0)
                break;
            if (!clusters.empty() && clusters.back().end > next)
                clusters.back().end = next;
            pos = next;
            continue;
        }
        if (e.id == MKV_CLUSTER)
        {
            int64_t end = e.size < 0 ? -1 : std::min(segmentEnd, e.end(segmentEnd));
            if (end < 0)
            {
                // a cluster of unknown size ends where the next one begins, or the index, tags or attachments
                // after the last one (RFC 9559 6.3: an element of unknown size ends at an element that is not its
                // child)
                const int64_t next =
                    src.find(e.data, 256 << 20, 4,
                             [](const uint8_t* p, size_t)
                             {
                                 static const uint8_t ids[][4] = {{0x1F, 0x43, 0xB6, 0x75}, {0x1C, 0x53, 0xBB, 0x6B},
                                                                  {0x12, 0x54, 0xC3, 0x67}, {0x19, 0x41, 0xA4, 0x69},
                                                                  {0x11, 0x4D, 0x9B, 0x74}, {0x10, 0x43, 0xA7, 0x70}};
                                 for (const auto& id : ids)
                                     if (std::memcmp(p, id, 4) == 0)
                                         return true;
                                 return false;
                             });
                end = next < 0 ? segmentEnd : next;
            }
            int64_t time = clusters.empty() ? 0 : clusters.back().time;
            const Bytes head = src.read(e.data, 32);
            for (size_t at = 0; at < head.size();)
            {
                Element c;
                if (!readElement(head, at, c, e.data) || c.size < 0)
                    break;
                if (c.id == 0xE7)
                {
                    const Bytes v = src.read(c.data, c.size);
                    time = 0;
                    for (const uint8_t x : v) time = time << 8 | x;
                    break;
                }
                at = static_cast<size_t>(c.data + c.size - e.data);
            }
            clusters.push_back({e.pos, end, time});
            pos = end;
            continue;
        }
        if (e.size < 0)
            break;
        if (e.id == MKV_INFO || e.id == MKV_TRACKS || e.id == MKV_CHAPTERS)
            kept.push_back(e);
        if (e.id == MKV_INFO)
        {
            const Bytes info = src.read(e.data, std::min<int64_t>(e.size, 1 << 20));
            for (size_t at = 0; at < info.size();)
            {
                Element c;
                if (!readElement(info, at, c, e.data) || c.size < 0)
                    break;
                // TimestampScale: 1 to 8 bytes within Info; an empty one is the default (RFC 8794: an empty element
                // of an unsigned integer is its default), and so is a damaged one
                if (c.id == 0x2AD7B1 && c.size >= 1 && c.size <= 8 &&
                    c.data - e.data + c.size <= static_cast<int64_t>(info.size()))
                {
                    int64_t scale = 0;
                    for (int64_t i = 0; i < c.size; ++i)
                        scale = scale << 8 | info[static_cast<size_t>(c.data - e.data + i)];
                    if (scale > 0)
                        timestampScale = scale;
                }
                at = static_cast<size_t>(c.data + c.size - e.data);
            }
        }
        pos = e.end(segmentEnd);
    }
    if (clusters.empty())
        throw StructureError("The Matroska file has no cluster, so it holds no frames.",
                             "The Matroska file has no cluster.", true);
    // ** A SAMPLE WITHOUT A TRACK LIST SAYS SO. ** Damaged headers in front of the first cluster gave a sample without
    // its Tracks, which lists no track, and nothing said so.
    if (std::none_of(kept.begin(), kept.end(), [](const Element& e) { return e.id == MKV_TRACKS; }))
    {
        const std::string line = "No track list (Tracks) was found in front of the first cluster. The sample has none.";
        res.warnings.push_back(line);
        res.lines.push_back(line);
    }

    // the headers: EBML, the segment of unknown size (it ends with the file), Info, Tracks and Chapters
    Bytes head = src.read(0, ebml.end(0));
    for (const uint8_t b : {0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}) head.push_back(b);
    for (const Element& e : kept)
    {
        Bytes copy = src.read(e.pos, e.data + e.size - e.pos);
        if (!r.keepNames)
            blankNames(copy, 0, copy.size());
        head.insert(head.end(), copy.begin(), copy.end());
    }
    const int64_t budget = r.maxBytes - static_cast<int64_t>(head.size());
    if (budget <= 0)
        throw std::runtime_error("The headers of the Matroska file alone are larger than the sample may be.");

    size_t first = 0;
    if (r.take == Take::At)
    {
        const auto target = static_cast<int64_t>(r.atSeconds * 1e9 / static_cast<double>(timestampScale));
        size_t at = 0;
        while (at + 1 < clusters.size() && clusters[at + 1].time <= target + clusters.front().time) ++at;
        first = at;
        for (int64_t before = 0;
             first > 0 && before + (clusters[first - 1].end - clusters[first - 1].pos) <= budget / 2; --first)
            before += clusters[first - 1].end - clusters[first - 1].pos;
        res.lines.push_back("The time was found by the timestamps of the clusters: " + clock(r.atSeconds) +
                            " is in the cluster at byte " + std::to_string(clusters[at].pos) + ".");
    }
    else if (r.take == Take::End)
    {
        first = clusters.size();
        for (int64_t total = 0; first > 0 && total + (clusters[first - 1].end - clusters[first - 1].pos) <= budget;
             --first)
            total += clusters[first - 1].end - clusters[first - 1].pos;
        first = std::min(first, clusters.size() - 1);
    }
    out.write(head);
    size_t last = first;
    int64_t total = 0;
    for (; last < clusters.size() && total + (clusters[last].end - clusters[last].pos) <= budget; ++last)
        total += clusters[last].end - clusters[last].pos;
    if (last == first)
    {
        // one cluster longer than the sample: its start
        out.copy(src, clusters[first].pos, clusters[first].pos + budget);
        res.lines.push_back("The cluster at byte " + std::to_string(clusters[first].pos) +
                            " alone is longer than the sample; its first " + mb(budget) + " are taken.");
    }
    else
    {
        out.copy(src, clusters[first].pos, clusters[last - 1].end);
        res.lines.push_back("Clusters " + std::to_string(first + 1) + " to " + std::to_string(last) + " of " +
                            std::to_string(clusters.size()) + ", bytes " + std::to_string(clusters[first].pos) +
                            " to " + std::to_string(clusters[last - 1].end - 1) + " of the source (" + mb(total) +
                            "), after the headers (EBML, Segment of unknown size, Info, Tracks, Chapters; " +
                            std::to_string(head.size()) + " bytes).");
    }
    res.lines.push_back(r.keepNames ? "The title and the names of the tracks and chapters are kept."
                                    : "The title and the names of the tracks and chapters are blanked to x, each as "
                                      "long as it was. Tags, attachments, the index (Cues) and the SeekHead are left "
                                      "out.");
}

// ---- MP4 and QuickTime (ISO/IEC 14496-12): from the start only ----

uint64_t bigEndian(const uint8_t* p, const int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = v << 8 | p[i];
    return v;
}

void putBigEndian(uint8_t* p, const int n, const uint64_t v)
{
    for (int i = 0; i < n; ++i) p[n - 1 - i] = static_cast<uint8_t>(v >> (8 * i));
}

// The box of b at pos, within end: its header length and where it ends. False when it does not fit.
bool boxAt(const Bytes& b, const size_t pos, const size_t end, size_t& header, size_t& boxEnd)
{
    if (pos + 8 > end)
        return false;
    uint64_t size = bigEndian(&b[pos], 4);
    header = 8;
    if (size == 1)
    {
        if (pos + 16 > end)
            return false;
        size = bigEndian(&b[pos + 8], 8);
        header = 16;
    }
    else if (size == 0)
        size = end - pos;
    if (size < header || size > end - pos)
        return false;
    boxEnd = pos + static_cast<size_t>(size);
    return true;
}

// Whether the boxes of b from pos to end hold one of this type: 1 yes, 0 no, -1 when they do not fill it exactly
int holdsBox(const Bytes& b, size_t pos, const size_t end, const char* type)
{
    bool found = false;
    while (pos < end)
    {
        size_t header = 0;
        size_t boxEnd = 0;
        if (!boxAt(b, pos, end, header, boxEnd))
            return -1;
        found = found || std::memcmp(&b[pos + 4], type, 4) == 0;
        pos = boxEnd;
    }
    return found ? 1 : 0;
}

// Whether the meta box of b from pos to end holds the places of items (iloc): 1 yes, 0 no, -1 when it cannot be read.
// Its boxes follow a version and flags of 0, else the header itself, as the MP4 reader takes them.
int metaHoldsIloc(const Bytes& b, const size_t pos, const size_t end)
{
    size_t header = 0;
    size_t boxEnd = 0;
    if (!boxAt(b, pos, end, header, boxEnd))
        return -1;
    size_t first = pos + header;
    if (first + 4 <= boxEnd && bigEndian(&b[first], 4) == 0)
        first += 4;
    return holdsBox(b, first, boxEnd, "iloc");
}

// Why a sample is not made of a file whose meta box (where: in its index, or in front of its frames or index) holds
// the places of items (iloc) or cannot be read; empty when neither
std::string metaRefusal(const int iloc, const std::string& where)
{
    if (iloc == 0)
        return {};
    return "This MP4 file has a meta box " + where +
           (iloc > 0 ? " that gives places of items (iloc), which cannot be moved with the index."
                     : " that cannot be read, so it is not clear whether it gives places of items (iloc), which "
                       "could not be moved with the index.") +
           " Mux the file to MKV with tsMuxeR first and take the part from that.";
}

// Moves the chunk offsets (stco, co64) of every track of an index by delta: the boxes of b from pos to end, at the
// level depth (0 the index itself, then trak, mdia, minf and stbl, the only boxes gone into). An offset of 32 bits
// that would not fit any more is set to the largest one: it names frames past the end of the sample. Returns why the
// index cannot be moved so, or an empty text.
std::string shiftChunkOffsets(Bytes& b, size_t pos, const size_t end, const int64_t delta, const int depth)
{
    static const char* const path[] = {"trak", "mdia", "minf", "stbl"};
    const std::string unreadable = "The index (moov) of this MP4 file cannot be read.";
    while (pos + 8 <= end)
    {
        uint64_t size = bigEndian(&b[pos], 4);
        size_t header = 8;
        if (size == 1)
        {
            if (pos + 16 > end)
                return unreadable;
            size = bigEndian(&b[pos + 8], 8);
            header = 16;
        }
        else if (size == 0)
            size = end - pos;
        if (size < header || size > end - pos)
            return unreadable;
        const char* type = reinterpret_cast<const char*>(&b[pos + 4]);
        const size_t boxEnd = pos + static_cast<size_t>(size);
        if (depth == 0 && std::memcmp(type, "cmov", 4) == 0)
            return "The index (moov) of this MP4 file is compressed, and a sample is not made of such a file from "
                   "its start when the index comes after its frames. Mux the file to MKV with tsMuxeR first and take "
                   "the part from that.";
        if (depth == 4 && std::memcmp(type, "saio", 4) == 0)
            return "The index (moov) of this MP4 file gives places of further data (saio) that cannot be moved "
                   "with it. Mux the file to MKV with tsMuxeR first and take the part from that.";
        if (depth <= 1 && std::memcmp(type, "meta", 4) == 0)
        {
            if (std::string why = metaRefusal(metaHoldsIloc(b, pos, boxEnd), "in its index (moov)"); !why.empty())
                return why;
        }
        if (depth < 4 && std::memcmp(type, path[depth], 4) == 0)
        {
            if (std::string why = shiftChunkOffsets(b, pos + header, boxEnd, delta, depth + 1); !why.empty())
                return why;
        }
        else if (depth == 4 && (std::memcmp(type, "stco", 4) == 0 || std::memcmp(type, "co64", 4) == 0))
        {
            const int width = type[0] == 'c' ? 8 : 4;
            const size_t table = pos + header + 8;  // after the version, the flags and the number of entries
            if (table > boxEnd)
                return unreadable;
            const uint64_t entries = bigEndian(&b[table - 4], 4);
            if (entries > (boxEnd - table) / static_cast<size_t>(width))
                return unreadable;
            for (size_t i = 0; i < entries; ++i)
            {
                uint8_t* const at = &b[table + i * static_cast<size_t>(width)];
                uint64_t offset = bigEndian(at, width) + static_cast<uint64_t>(delta);
                if (width == 4 && offset > 0xFFFFFFFF)
                    offset = 0xFFFFFFFF;
                putBigEndian(at, width, offset);
            }
        }
        pos = boxEnd;
    }
    return {};
}

void cutMp4(const Request& r, const Source& src, Target& out, Result& res, const std::string& target)
{
    res.kind = "MP4 / QuickTime";
    if (r.take != Take::Start)
        throw std::runtime_error(
            "An MP4 or QuickTime file keeps the place of every frame in one index (moov), so a "
            "part from its middle or end cannot be read without making that index anew. Take its "
            "start, or mux the file to MKV with tsMuxeR first and take the part from that.");
    int64_t moovPos = -1;
    int moovCount = 0;
    int64_t moovEnd = -1;
    int64_t mdat = -1;
    int64_t mdatHeader = 0;
    int64_t mdatEnd = -1;
    int64_t firstMoof = -1;
    struct Box
    {
        int64_t pos, end;
        int header;
        bool mdat;
        bool moov;
    };
    std::vector<Box> boxes;  // the top-level boxes
    for (int64_t pos = 0; pos + 8 <= src.size();)
    {
        const Bytes h = src.read(pos, 16);
        int64_t size = static_cast<int64_t>(h[0]) << 24 | h[1] << 16 | h[2] << 8 | h[3];
        int header = 8;
        if (size == 1 && h.size() >= 16)
        {
            size = 0;
            for (int i = 8; i < 16; ++i) size = size << 8 | h[i];
            header = 16;
        }
        else if (size == 0)
            size = src.size() - pos;
        if (size < header)
            break;
        size = std::min<int64_t>(size, int64_t{1} << 62);  // a size past any file stays past its end, without overflow
        if (std::memcmp(h.data() + 4, "moov", 4) == 0)
        {
            moovPos = pos;
            ++moovCount;
            moovEnd = pos + size;
        }
        if (std::memcmp(h.data() + 4, "mdat", 4) == 0 && mdat < 0)
        {
            mdat = pos;
            mdatHeader = header;
            mdatEnd = pos + size;
        }
        if (std::memcmp(h.data() + 4, "moof", 4) == 0 && firstMoof < 0)
            firstMoof = pos;
        boxes.push_back({pos, std::min(pos + size, src.size()), header, std::memcmp(h.data() + 4, "mdat", 4) == 0,
                         std::memcmp(h.data() + 4, "moov", 4) == 0});
        pos += size;
    }
    if (moovEnd < 0)
        throw StructureError("The MP4 file has no index (moov).", "This MP4 file has no index (moov).");
    // ** AN INDEX THAT CANNOT BE MOVED IS TAKEN AS IT IS, BESIDE THE START. ** An index after the frames that cannot be
    // put in front of them (more than one, compressed, one that cannot be read, one with places that cannot be moved
    // with it, frames on both sides of it) gave no sample. The first bytes of the file as they are, and every index
    // box of the file as it is in a second file of the zip, are the sample now, with a warning. The refusal is given
    // when the index boxes alone fill the sample.
    const auto keepAsIs = [&](const std::string& refusal, const std::string& warning)
    {
        int64_t indexBytes = 0;
        for (const Box& x : boxes)
            if (x.moov)
                indexBytes += x.end - x.pos;
        if (indexBytes >= r.maxBytes)
            throw std::runtime_error(refusal);
        const int64_t end = std::min(src.size(), r.maxBytes - indexBytes);
        out.copy(src, 0, end);
        const std::string indexFile = target + ".moov";
        res.madeFiles.emplace_back(".moov", indexFile);
        Target index(indexFile);
        std::string places;
        for (const Box& x : boxes)
            if (x.moov)
            {
                index.copy(src, x.pos, x.end);
                places += (places.empty() ? "bytes " : ", bytes ") + std::to_string(x.pos) + " to " +
                          std::to_string(x.end - 1);
            }
        index.close();
        const std::string line =
            warning + " Its first " + mb(end) + " and its index are taken as they are, as two files.";
        res.warnings.push_back(line);
        res.lines.push_back(line);
        res.lines.push_back("Bytes 0 to " + std::to_string(end - 1) + " of the source (" + mb(end) +
                            ") as they are; the index (moov, " + places +
                            ") as it is, in the file with .moov added to the name of the sample.");
    };
    if (mdat >= 0 && mdat < moovEnd && firstMoof < 0 &&
        std::none_of(boxes.begin(), boxes.end(), [&](const Box& x) { return x.mdat && x.pos >= moovEnd; }))
    {
        // The index after the frames: it is put in front of them, its chunk offsets moved by its size, and the start
        // of the frames follows it. Everything else is copied byte for byte.
        if (moovEnd > src.size())
            throw StructureError(
                "The file ends inside its index (moov): it is cut off, and its frames cannot be read "
                "without the whole index.",
                "This MP4 file ends inside its index (moov).");
        if (moovCount > 1)
            return keepAsIs(
                "This MP4 file has more than one index (moov), so it is not clear which one "
                "names its frames. Mux the file to MKV with tsMuxeR first and take the part from "
                "that.",
                "This MP4 file has more than one index (moov).");
        const int64_t moovLen = moovEnd - moovPos;
        const int64_t room = r.maxBytes - mdat - moovLen;
        if (moovLen > r.maxBytes)
            throw std::runtime_error("The index (moov) of this MP4 file alone is larger than the sample may be.");
        // ** AN INDEX THAT FILLS THE SAMPLE GIVES A SAMPLE OF THE INDEX. ** No frames fit beside it, and no sample
        // was made. The boxes in front of the frames that fit beside it, then the index, its places of the frames
        // moved as if the frames followed it, are the sample now, with a warning.
        const bool indexOnly = room <= mdatHeader;
        int64_t keptFront = mdat;
        if (indexOnly)
        {
            keptFront = 0;
            for (const Box& x : boxes)
            {
                if (x.pos >= mdat || x.end + moovLen > r.maxBytes)
                    break;
                keptFront = x.end;
            }
        }
        Bytes moov = src.read(moovPos, moovEnd - moovPos);
        if (static_cast<int64_t>(moov.size()) != moovEnd - moovPos)
            return keepAsIs("The index (moov) of this MP4 file cannot be read.",
                            "The index (moov) of this MP4 file cannot be read.");
        if (bigEndian(moov.data(), 4) == 0)  // "to the end of the file", which it is no longer in the sample
            putBigEndian(moov.data(), 4, moov.size());
        const std::string moveRefused = "The index (moov) of this MP4 file cannot be moved in front of its frames.";
        const Bytes front = src.read(0, mdat);
        for (size_t pos = 0, header = 0, boxEnd = 0; boxAt(front, pos, front.size(), header, boxEnd); pos = boxEnd)
            if (std::memcmp(&front[pos + 4], "meta", 4) == 0)
            {
                if (const std::string why = metaRefusal(metaHoldsIloc(front, pos, boxEnd), "in front of its frames");
                    !why.empty())
                    return keepAsIs(why, moveRefused);
            }
        const int64_t limit = mdat + room;
        for (const Box& x : boxes)
        {
            if (x.pos < mdat || x.pos >= moovPos)
                continue;
            if (x.end > limit)
                break;
            if (x.mdat || std::memcmp(src.read(x.pos, 8).data() + 4, "meta", 4) != 0)
                continue;
            const Bytes meta = src.read(x.pos, x.end - x.pos);
            const int iloc =
                static_cast<int64_t>(meta.size()) != x.end - x.pos ? -1 : metaHoldsIloc(meta, 0, meta.size());
            if (const std::string why = metaRefusal(iloc, "in front of its index"); !why.empty())
                return keepAsIs(why, moveRefused);
        }
        if (const std::string why = shiftChunkOffsets(moov, bigEndian(moov.data(), 4) == 1 ? 16 : 8, moov.size(),
                                                      keptFront + moovLen - mdat, 0);
            !why.empty())
            return keepAsIs(why, moveRefused);
        out.copy(src, 0, keptFront);
        out.write(moov);
        if (indexOnly)
        {
            const std::string line = "The index (moov) of this MP4 file fills the sample. The sample holds no frames.";
            res.warnings.push_back(line);
            res.lines.push_back(line);
            res.lines.push_back(
                (keptFront > 0 ? "Bytes 0 to " + std::to_string(keptFront - 1) + " of the source, then its index"
                               : std::string("Its index")) +
                " (moov, bytes " + std::to_string(moovPos) + " to " + std::to_string(moovEnd - 1) +
                "), the places of the frames in it moved as if the frames followed it. A title or track names in "
                "the index are kept as they are.");
            return;
        }
        int64_t taken = mdat;
        bool cutBox = false;
        for (const Box& x : boxes)
        {
            if (x.pos < mdat || x.pos >= moovPos)
                continue;
            if (x.end <= limit)
            {
                out.copy(src, x.pos, x.end);
                taken = x.end;
                continue;
            }
            if (x.mdat && x.pos + x.header < limit)
            {
                Bytes h = src.read(x.pos, x.header);
                if (x.header == 16)
                    putBigEndian(h.data() + 8, 8, static_cast<uint64_t>(limit - x.pos));
                else
                    putBigEndian(h.data(), 4, static_cast<uint64_t>(limit - x.pos));
                out.write(h);
                out.copy(src, x.pos + x.header, limit);
                taken = limit;
                cutBox = true;
            }
            break;
        }
        res.lines.push_back("Bytes 0 to " + std::to_string(mdat - 1) + " of the source, then its index (moov, bytes " +
                            std::to_string(moovPos) + " to " + std::to_string(moovEnd - 1) +
                            "), put in front of the frames with the places of the frames in it moved to match, then "
                            "bytes " +
                            std::to_string(mdat) + " to " + std::to_string(taken - 1) + " (" + mb(taken - mdat) +
                            "): the start of the frames (mdat)" +
                            (cutBox ? std::string(", its size set to what the sample holds") : std::string()) +
                            ". The index is otherwise as it was: frames it names past the end are not in the sample. "
                            "A title or track names in the index are kept as they are.");
        return;
    }
    if (mdat >= 0 && mdat < moovEnd)
        return keepAsIs(
            "This MP4 file has frames both in front of its index (moov) and after it, or fragments in front of it, "
            "so the index cannot be put in front of the frames. Mux the file to MKV with tsMuxeR first and take the "
            "part from that.",
            "The index (moov) of this MP4 file cannot be moved in front of its frames.");
    if (moovEnd > r.maxBytes)
    {
        if (moovEnd - moovPos > r.maxBytes || moovEnd > src.size())
            throw std::runtime_error(moovEnd - moovPos > r.maxBytes
                                         ? "The index (moov) of this MP4 file alone is larger than the sample may be."
                                         : "The index (moov) of this MP4 file and the boxes in front of it are larger "
                                           "than the sample may be.");
        // the boxes in front of the index that fit beside it, then the index as it is
        int64_t kept = 0;
        for (const Box& x : boxes)
        {
            if (x.pos >= moovPos || x.end + (moovEnd - moovPos) > r.maxBytes)
                break;
            kept = x.end;
        }
        out.copy(src, 0, kept);
        out.copy(src, moovPos, moovEnd);
        const std::string line = "The index (moov) of this MP4 file fills the sample. The sample holds no frames.";
        res.warnings.push_back(line);
        res.lines.push_back(line);
        res.lines.push_back((kept > 0 ? "Bytes 0 to " + std::to_string(kept - 1) + " of the source, then its index"
                                      : std::string("Its index")) +
                            " (moov, bytes " + std::to_string(moovPos) + " to " + std::to_string(moovEnd - 1) +
                            ") as it is. A title or track names in the index are kept as they are.");
        return;
    }
    if (firstMoof >= 0)
    {
        // A fragmented file: each fragment (moof and its mdat) says where its frames are. The boxes are taken whole
        // while they fit; a fragment that does not fit is taken with the start of its frames (mdat), whose size is
        // set to what the sample holds, as it is the last box of the sample.
        int64_t end = 0;
        size_t cut = boxes.size();
        for (size_t i = 0; i < boxes.size(); ++i)
        {
            if (boxes[i].end <= r.maxBytes)
            {
                end = boxes[i].end;
                continue;
            }
            if (boxes[i].mdat && boxes[i].pos + boxes[i].header < r.maxBytes)
            {
                cut = i;
                end = r.maxBytes;
            }
            break;
        }
        if (end <= firstMoof)
            throw std::runtime_error("The first fragment of this MP4 file does not begin within the sample.");
        Bytes b = src.read(0, end);
        if (cut < boxes.size())
        {
            const Box& m = boxes[cut];
            const int64_t size = end - m.pos;
            if (m.header == 16)
                for (int i = 0; i < 8; ++i)
                    b[static_cast<size_t>(m.pos + 15 - i)] = static_cast<uint8_t>(size >> (8 * i));
            else
                for (int i = 0; i < 4; ++i)
                    b[static_cast<size_t>(m.pos + 3 - i)] = static_cast<uint8_t>(size >> (8 * i));
        }
        out.write(b);
        res.lines.push_back("Bytes 0 to " + std::to_string(end - 1) + " of the source (" + mb(end) +
                            "): a fragmented file, its index (moov) and its first fragments (moof and mdat)" +
                            (cut < boxes.size() ? std::string(", the last of them cut, its mdat size set to what the "
                                                              "sample holds")
                                                : std::string()) +
                            ". A title or track names in the index are kept as they are.");
        return;
    }
    const int64_t end = std::min(src.size(), r.maxBytes);
    Bytes b = src.read(0, end);
    if (mdat >= 0 && mdat + mdatHeader <= end && mdatEnd > end)
    {
        // the frames box ends with the sample, not past it
        const int64_t size = end - mdat;
        if (mdatHeader == 16)
            for (int i = 0; i < 8; ++i) b[static_cast<size_t>(mdat + 15 - i)] = static_cast<uint8_t>(size >> (8 * i));
        else
            for (int i = 0; i < 4; ++i) b[static_cast<size_t>(mdat + 3 - i)] = static_cast<uint8_t>(size >> (8 * i));
    }
    out.write(b);
    res.lines.push_back("Bytes 0 to " + std::to_string(end - 1) + " of the source (" + mb(end) +
                        "): the index (moov) and the start of the frames (mdat), its size set to what the sample "
                        "holds. Frames the index names past the end are not in the sample. A title or track names "
                        "in the index are kept as they are.");
}

// ---- MPEG program streams: VOB, MPG (H.222.0 2.5.3) ----

int64_t packClock(const uint8_t* p)
{
    if ((p[4] & 0xC0) == 0x40)  // MPEG-2
        return static_cast<int64_t>(p[4] >> 3 & 7) << 30 | static_cast<int64_t>(p[4] & 3) << 28 | p[5] << 20 |
               (p[6] >> 3) << 15 | (p[6] & 3) << 13 | p[7] << 5 | p[8] >> 3;
    if ((p[4] & 0xF0) == 0x20)  // MPEG-1
        return static_cast<int64_t>(p[4] >> 1 & 7) << 30 | p[5] << 22 | (p[6] >> 1) << 15 | p[7] << 7 | p[8] >> 1;
    return NO_TIME;
}

bool isPack(const uint8_t* p) { return p[0] == 0 && p[1] == 0 && p[2] == 1 && p[3] == 0xBA; }

// ** A PROGRAM STREAM WITH A DAMAGED START IS FOUND FURTHER IN. ** It was known only by a pack at its first byte. The
// first pack up to 8 MB in is looked for, for a file the other forms did not take: a pack header with the marker bits
// of MPEG-2 or MPEG-1, followed by a start code. -1 when there is none.
int64_t packFurther(const Source& src)
{
    return src.find(0, 8 << 20, 32,
                    [](const uint8_t* p, size_t)
                    {
                        if (!isPack(p))
                            return false;
                        size_t next = 0;
                        if ((p[4] & 0xC4) == 0x44 && (p[6] & 4) && (p[8] & 4) && (p[9] & 1) && (p[12] & 3) == 3)
                            next = 14 + (p[13] & 7);
                        else if ((p[4] & 0xF1) == 0x21 && (p[6] & 1) && (p[8] & 1) && (p[9] & 0x80) && (p[11] & 1))
                            next = 12;
                        return next > 0 && p[next] == 0 && p[next + 1] == 0 && p[next + 2] == 1;
                    });
}

// first: where its packs begin, 0 but in a file with a damaged start
void cutProgramStream(const Request& r, const Source& src, Target& out, Result& res, const std::string& name,
                      const int64_t first)
{
    res.kind = "MPEG program stream (VOB, MPG)";
    int64_t atByte = 0;
    if (r.take == Take::At)
    {
        const auto clockAt = [&](const int64_t pos) -> int64_t
        {
            const int64_t p = src.find(pos, 1 << 20, 10, [](const uint8_t* b, size_t) { return isPack(b); });
            return p < 0 ? NO_TIME : packClock(src.read(p, 10).data());
        };
        const int64_t t0 = clockAt(first);
        if (t0 == NO_TIME)
            throw std::runtime_error(
                "The program stream gives no clock (SCR) at its start, so a time cannot be found "
                "in it. Take its start or its end instead.");
        atByte = bisect(src.size(), t0 + static_cast<int64_t>(r.atSeconds * 90000), 64 << 10, clockAt);
        res.lines.push_back("The time was found by the clock (SCR) of the packs: " + clock(r.atSeconds) +
                            " is near byte " + std::to_string(atByte) + ".");
    }
    int64_t start = std::max(first, roughStart(r, src.size(), atByte));
    if (start > first)
    {
        // a pack whose video begins with a sequence header, where a decoder can start; else any pack
        constexpr int64_t SCAN = 16 << 20;
        int64_t found = -1;
        for (int64_t p = src.find(start, SCAN, 4, [](const uint8_t* b, size_t) { return isPack(b); });
             p >= 0 && p < start + SCAN && found < 0;)
        {
            const Bytes b = src.read(p, 4096);
            for (size_t i = 4; i + 4 <= b.size() && found < 0; ++i)
            {
                if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1 && b[i + 3] == 0xBA)
                    break;
                if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1 && b[i + 3] == 0xB3)
                    found = p;
            }
            p = src.find(p + 4, SCAN, 4, [](const uint8_t* x, size_t) { return isPack(x); });
        }
        if (found < 0)
        {
            found = src.find(start, SCAN, 4, [](const uint8_t* b, size_t) { return isPack(b); });
            res.lines.push_back(
                "No pack with a sequence header was found after the place; the sample begins at the "
                "next pack.");
        }
        if (found < 0)
            throw std::runtime_error("No pack of the program stream was found after the place.");
        start = found;
    }
    int64_t end = std::min(src.size(), start + r.maxBytes);
    if (end < src.size())
    {
        // ends before a pack, not inside one
        const Bytes tail = src.read(std::max(start, end - (64 << 10)), end - std::max(start, end - (64 << 10)));
        for (size_t i = tail.size() >= 4 ? tail.size() - 3 : 0; i-- > 4;)  // a pack code needs 4 bytes
            if (isPack(tail.data() + i))
            {
                end = std::max(start, end - (64 << 10)) + static_cast<int64_t>(i);
                break;
            }
    }
    out.copy(src, start, end);
    res.lines.push_back("Bytes " + std::to_string(start) + " to " + std::to_string(end - 1) + " of the source (" +
                        mb(end - start) + "), from a pack" +
                        (start == 0       ? std::string(" at its start")
                         : start == first ? std::string(" where its packs begin")
                                          : std::string(" with a sequence header")) +
                        ".");
    // the IFO file of its title set: the colours of the subtitles and the languages
    const size_t slash = name.find_last_of("/\\");
    const std::string folder = slash == std::string::npos ? std::string() : name.substr(0, slash + 1);
    const std::string file = slash == std::string::npos ? name : name.substr(slash + 1);
    std::string ifo;
    if (lower(file).compare(0, 4, "vts_") == 0 && file.size() >= 12)
        ifo = file.substr(0, 7) + "0.IFO";
    else if (lower(file) == "video_ts.vob")
        ifo = "VIDEO_TS.IFO";
    if (!ifo.empty())
    {
        std::FILE* const f = discImage::isInside(name) ? nullptr : openFile(folder + ifo, false);
        if (f)
            std::fclose(f);
        if (File inImage; f || (discImage::isInside(name) && inImage.open((folder + ifo).c_str(), File::ofRead)))
        {
            res.extraFiles.push_back(folder + ifo);
            res.lines.push_back(ifo + " of the title set is added: the colours of the subtitles and the languages.");
        }
    }
}

// ---- Ogg (RFC 3533) ----

bool isPage(const uint8_t* p) { return p[0] == 'O' && p[1] == 'g' && p[2] == 'g' && p[3] == 'S' && p[4] == 0; }

int64_t pageLength(const Source& src, const int64_t pos)
{
    const Bytes h = src.read(pos, 27 + 255);
    if (h.size() < 27 || !isPage(h.data()) || h.size() < static_cast<size_t>(27 + h[26]))
        return -1;
    int64_t body = 0;
    for (int i = 0; i < h[26]; ++i) body += h[static_cast<size_t>(27 + i)];
    return 27 + h[26] + body;
}

void cutOgg(const Request& r, const Source& src, Target& out, Result& res)
{
    res.kind = "Ogg";
    // The pages of the header packets, the codec's set-up, which every reader needs first: 2 of Opus (RFC 7845:
    // identification and comment header), 3 of Vorbis (identification, comment, setup). They are counted by the
    // packets that end on each page (a lacing value under 255), as a comment header with a picture spans pages that
    // end no packet, whose granule position is -1 (RFC 3533)
    int64_t headEnd = 0;
    int rate = 48000;
    int wanted = 0;  // header packets, known from the first
    int done = 0;
    while (headEnd < src.size() && (wanted == 0 || done < wanted))
    {
        const int64_t len = pageLength(src, headEnd);
        if (len < 0)
            break;
        const Bytes h = src.read(headEnd, 27 + 255 + 40);
        if (h.size() < 27 || h.size() < static_cast<size_t>(27 + h[26]))
            break;
        const size_t body = static_cast<size_t>(27 + h[26]);
        if (wanted == 0)
        {
            if (body + 8 <= h.size() && std::memcmp(h.data() + body, "OpusHead", 8) == 0)
                wanted = 2;
            else if (body + 16 <= h.size() && h[body] == 1 && std::memcmp(h.data() + body + 1, "vorbis", 6) == 0)
            {
                wanted = 3;
                rate = h[body + 12] | h[body + 13] << 8 | h[body + 14] << 16 | h[body + 15] << 24;
            }
            else
                wanted = 1;  // another codec: its first packet
        }
        for (int i = 0; i < h[26]; ++i) done += h[static_cast<size_t>(27 + i)] < 255 ? 1 : 0;
        headEnd += len;
    }
    if (headEnd == 0)
        throw StructureError("The Ogg file does not begin with a page.", "The Ogg file does not begin with a page.");
    int64_t atByte = 0;
    if (r.take == Take::At)
    {
        const auto clockAt = [&](const int64_t pos) -> int64_t
        {
            const int64_t p = src.find(pos, 1 << 20, 27, [](const uint8_t* b, size_t) { return isPage(b); });
            if (p < 0)
                return NO_TIME;
            const Bytes h = src.read(p, 14);
            int64_t granule = 0;
            for (int i = 13; i >= 6; --i) granule = granule << 8 | h[static_cast<size_t>(i)];
            return granule < 0 ? NO_TIME : granule;
        };
        atByte = bisect(src.size(), static_cast<int64_t>(r.atSeconds * rate), 16 << 10, clockAt);
        res.lines.push_back("The time was found by the granule positions of the pages: " + clock(r.atSeconds) +
                            " is near byte " + std::to_string(atByte) + ".");
    }
    int64_t start = std::max(headEnd, roughStart(r, src.size(), atByte) + headEnd);
    if (start > headEnd)
    {
        const int64_t page = src.find(start, 4 << 20, 27, [](const uint8_t* b, size_t) { return isPage(b); });
        start = page < 0 ? src.size() : page;
    }
    int64_t end = start;
    for (int64_t len;
         end < src.size() && (len = pageLength(src, end)) > 0 && end + len - start + headEnd <= r.maxBytes;)
        end += len;
    out.copy(src, 0, headEnd);
    out.copy(src, start, end);
    res.lines.push_back("The header pages (bytes 0 to " + std::to_string(headEnd - 1) + "), then the pages of bytes " +
                        std::to_string(start) + " to " + std::to_string(end - 1) + " of the source (" +
                        mb(end - start) + ")." +
                        (start > headEnd ? " The page numbers jump between the two, which a reader reports as pages "
                                           "missing."
                                         : ""));
}

// ---- WAV, RF64 and BW64 ----

uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }

void putLe32(uint8_t* p, const uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

void cutWav(const Request& r, const Source& src, Target& out, Result& res)
{
    const Bytes h = src.read(0, 1 << 16);
    const bool rf64 = std::memcmp(h.data(), "RF64", 4) == 0 || std::memcmp(h.data(), "BW64", 4) == 0;
    res.kind = rf64 ? "RF64 / BW64" : "WAV";
    size_t pos = 12;
    size_t dataAt = 0;
    size_t ds64 = 0;
    uint32_t byteRate = 0;
    uint32_t blockAlign = 1;
    while (pos + 8 <= h.size())
    {
        const uint32_t size = le32(h.data() + pos + 4);
        if (std::memcmp(h.data() + pos, "ds64", 4) == 0)
            ds64 = pos;
        if (std::memcmp(h.data() + pos, "fmt ", 4) == 0 && pos + 24 <= h.size())
        {
            byteRate = le32(h.data() + pos + 16);
            blockAlign = std::max<uint32_t>(1, h[pos + 20] | h[pos + 21] << 8);
        }
        if (std::memcmp(h.data() + pos, "data", 4) == 0)
        {
            dataAt = pos + 8;
            break;
        }
        pos += 8 + size + (size & 1);
    }
    if (dataAt == 0 || byteRate == 0)
        throw StructureError("The WAV file has no format chunk or no data chunk in its first 64 KB.",
                             "The WAV file has no format chunk or no data chunk in its first 64 KB.");
    // the data chunk as it gives its size, without what may follow it; RF64 gives it in ds64
    int64_t dataLen = src.size() - static_cast<int64_t>(dataAt);
    if (const uint32_t declared = le32(h.data() + dataAt - 4); !rf64 && declared != 0xFFFFFFFF)
        dataLen = std::min<int64_t>(dataLen, declared);
    if (rf64 && ds64 != 0 && ds64 + 24 <= h.size())  // ds64: riffSize, dataSize, sampleCount (64 bits each)
    {
        uint64_t declared = 0;
        for (int i = 7; i >= 0; --i) declared = declared << 8 | h[ds64 + 16 + i];
        if (declared > 0 && declared < static_cast<uint64_t>(dataLen))
            dataLen = static_cast<int64_t>(declared);
    }
    const int64_t budget = (r.maxBytes - static_cast<int64_t>(dataAt)) / blockAlign * blockAlign;
    int64_t from = 0;
    if (r.take == Take::End)
        from = std::max<int64_t>(0, dataLen - budget);
    else if (r.take == Take::At)
        from = std::clamp<int64_t>(static_cast<int64_t>(r.atSeconds * byteRate) - budget / 2, 0,
                                   std::max<int64_t>(0, dataLen - budget));
    from = from / blockAlign * blockAlign;
    const int64_t len = std::min(budget, dataLen - from) / blockAlign * blockAlign;
    Bytes head(h.begin(), h.begin() + static_cast<std::ptrdiff_t>(dataAt));
    if (rf64 && ds64 != 0)
    {
        // the 64 bit sizes of ds64: the RIFF, the data and the number of samples
        const uint64_t riff = dataAt - 8 + len;
        const uint64_t samples = static_cast<uint64_t>(len) / blockAlign;
        for (int i = 0; i < 8; ++i)
        {
            head[ds64 + 8 + i] = static_cast<uint8_t>(riff >> (8 * i));
            head[ds64 + 16 + i] = static_cast<uint8_t>(static_cast<uint64_t>(len) >> (8 * i));
            if (ds64 + 32 <= head.size())
                head[ds64 + 24 + i] = static_cast<uint8_t>(samples >> (8 * i));
        }
    }
    else
    {
        putLe32(head.data() + 4, static_cast<uint32_t>(dataAt - 8 + len));
        putLe32(head.data() + dataAt - 4, static_cast<uint32_t>(len));
    }
    out.write(head);
    out.copy(src, static_cast<int64_t>(dataAt) + from, static_cast<int64_t>(dataAt) + from + len);
    res.lines.push_back("The header (" + std::to_string(dataAt) + " bytes, its sizes set to the sample), then bytes " +
                        std::to_string(from) + " to " + std::to_string(from + len - 1) + " of the sound (" + mb(len) +
                        ", from " + clock(static_cast<double>(from) / byteRate) + ").");
}

// ---- WavPack (.wv): the block format of WavPack 4 and 5 ----

bool isWvBlock(const uint8_t* p) { return p[0] == 'w' && p[1] == 'v' && p[2] == 'p' && p[3] == 'k'; }

// The place of the first block at or after pos that begins a frame (its initial block), or -1
int64_t wvFrameAt(const Source& src, const int64_t pos)
{
    return src.find(pos, 16 << 20, 32,
                    [](const uint8_t* p, size_t)
                    {
                        const uint32_t size = le32(p + 4);
                        return isWvBlock(p) && size >= 24 && size < (1u << 24) && (le32(p + 24) & 0x800) != 0 &&
                               le32(p + 20) != 0;  // initial block of a frame with samples
                    });
}

void cutWavpack(const Request& r, const Source& src, Target& out, Result& res)
{
    res.kind = "WavPack";
    static const int RATES[] = {6000,  8000,  9600,  11025, 12000, 16000, 22050, 24000,
                                32000, 44100, 48000, 64000, 88200, 96000, 192000};
    int64_t atByte = 0;
    if (r.take == Take::At)
    {
        const int64_t first = wvFrameAt(src, 0);
        const Bytes h = first < 0 ? Bytes() : src.read(first, 32);
        const unsigned code = h.size() == 32 ? le32(h.data() + 24) >> 23 & 0xF : 15;
        if (code >= 15)
            throw std::runtime_error(
                "This WavPack file gives its sample rate only in its metadata, so a time cannot "
                "be found in it. Take its start or its end.");
        const int rate = RATES[code];
        const auto clockAt = [&](const int64_t pos) -> int64_t
        {
            const int64_t p = wvFrameAt(src, pos);
            if (p < 0)
                return NO_TIME;
            const Bytes b = src.read(p, 32);
            return static_cast<int64_t>(b[10]) << 32 | le32(b.data() + 16);
        };
        atByte = bisect(src.size(), static_cast<int64_t>(r.atSeconds * rate), 64 << 10, clockAt);
        res.lines.push_back("The time was found by the block_index of the frames: " + clock(r.atSeconds) +
                            " is near byte " + std::to_string(atByte) + ".");
    }
    int64_t start = roughStart(r, src.size(), atByte);
    if (start > 0)
    {
        start = wvFrameAt(src, start);
        if (start < 0)
            throw std::runtime_error("No WavPack frame was found after the place.");
    }
    // whole frames: blocks are taken while they fit, and the sample ends before a frame's initial block
    int64_t end = start;
    int64_t frameStart = start;
    for (int64_t pos = start; pos + 32 <= src.size();)
    {
        const Bytes h = src.read(pos, 32);
        if (!isWvBlock(h.data()))
            break;
        const int64_t size = static_cast<int64_t>(le32(h.data() + 4)) + 8;
        if (le32(h.data() + 24) & 0x800)
            frameStart = pos;
        if (pos + size - start > r.maxBytes)
        {
            end = frameStart;
            break;
        }
        pos += size;
        end = pos;
    }
    if (end <= start)
        throw StructureError("The first WavPack frame after the place is larger than the sample may be.",
                             "The first WavPack frame is larger than the sample may be.");
    out.copy(src, start, end);
    res.lines.push_back("Bytes " + std::to_string(start) + " to " + std::to_string(end - 1) + " of the source (" +
                        mb(end - start) + "), whole frames from an initial block on.");
    if (std::FILE* f = openFile(r.source + "c", false))  // the correction file of a hybrid file beside it
    {
        std::fclose(f);
        res.lines.push_back(
            "The correction file (.wvc) beside the source is not in the sample: the sample holds the "
            "lossy part of the hybrid file.");
    }
}

// ---- A stream on its own: video or sound without a container ----

enum class EsKind
{
    H264,
    Hevc,
    Vvc,
    Mpeg2,
    Vc1,
    Ac3,
    Dts,
    TrueHd,
    Aac,
    MpegAudio,
    Flac,
    Other
};

EsKind esKindOf(const std::string& ext)
{
    if (ext == ".264" || ext == ".h264" || ext == ".avc" || ext == ".jsv" || ext == ".mvc")
        return EsKind::H264;
    if (ext == ".265" || ext == ".h265" || ext == ".hevc" || ext == ".hvc")
        return EsKind::Hevc;
    if (ext == ".266" || ext == ".h266" || ext == ".vvc")
        return EsKind::Vvc;
    if (ext == ".m2v" || ext == ".mpv" || ext == ".m1v")
        return EsKind::Mpeg2;
    if (ext == ".vc1")
        return EsKind::Vc1;
    if (ext == ".ac3" || ext == ".eac3" || ext == ".ec3" || ext == ".dd+" || ext == ".ddp")
        return EsKind::Ac3;
    if (ext == ".dts" || ext == ".dtshd" || ext == ".dtsma")
        return EsKind::Dts;
    if (ext == ".thd" || ext == ".mlp" || ext == ".truehd")
        return EsKind::TrueHd;
    if (ext == ".aac" || ext == ".adts")
        return EsKind::Aac;
    if (ext == ".mp3" || ext == ".mp2" || ext == ".mpa")
        return EsKind::MpegAudio;
    if (ext == ".flac")
        return EsKind::Flac;
    return EsKind::Other;
}

// Where a reader of the stream can begin: the parameter sets of video, the frame sync of sound
bool esEntry(const EsKind kind, const uint8_t* p, const size_t n)
{
    if (n < 8)
        return false;
    const bool code = p[0] == 0 && p[1] == 0 && p[2] == 1;
    switch (kind)
    {
    case EsKind::H264:
        return code && (p[3] & 0x1F) == 7;
    case EsKind::Hevc:
        return code && (p[3] >> 1 & 0x3F) == 32;
    case EsKind::Vvc:  // a VPS, or the SPS of a stream without one (the type in the second byte, of layer 0)
        return code && (p[3] & 0x3F) == 0 && ((p[4] >> 3) == 14 || (p[4] >> 3) == 15);
    case EsKind::Mpeg2:
        return code && p[3] == 0xB3;
    case EsKind::Vc1:
        return code && p[3] == 0x0F;
    case EsKind::Ac3:
        return p[0] == 0x0B && p[1] == 0x77;
    case EsKind::Dts:
        return p[0] == 0x7F && p[1] == 0xFE && p[2] == 0x80 && p[3] == 0x01;
    case EsKind::TrueHd:
        return p[4] == 0xF8 && p[5] == 0x72 && p[6] == 0x6F && (p[7] == 0xBA || p[7] == 0xBB);
    case EsKind::Aac:
        return p[0] == 0xFF && (p[1] & 0xF6) == 0xF0;
    case EsKind::MpegAudio:
        return p[0] == 0xFF && (p[1] & 0xE0) == 0xE0 && (p[1] & 0x18) != 0x08 && (p[1] & 0x06) != 0 &&
               (p[2] & 0xF0) != 0xF0 && (p[2] & 0x0C) != 0x0C;
    case EsKind::Flac:
        return p[0] == 0xFF && (p[1] & 0xFE) == 0xF8;
    default:
        return false;
    }
}

// The bytes a second of a sound of constant rate takes, from its first frame; 0 when it has no constant rate
double constantByteRate(const EsKind kind, const Bytes& b)
{
    if (b.size() < 16)
        return 0;
    if (kind == EsKind::Ac3 && (b[5] >> 3) <= 8)  // AC-3, not E-AC-3: its frame size code gives the rate
    {
        static const int kbps[] = {32,  40,  48,  56,  64,  80,  96,  112, 128, 160,
                                   192, 224, 256, 320, 384, 448, 512, 576, 640};
        const int code = b[4] & 0x3F;
        return code / 2 < 19 ? kbps[code / 2] * 1000.0 / 8 : 0;
    }
    if (kind == EsKind::Dts)
    {
        // core frame: its size and its number of samples, at the rate of its sample frequency code
        const int samples = ((b[4] & 1) << 6 | b[5] >> 2) + 1;
        const int size = ((b[5] & 3) << 12 | b[6] << 4 | b[7] >> 4) + 1;
        static const int rates[] = {0, 8000, 16000, 32000, 0, 0, 11025, 22050, 44100, 0, 0, 12000, 24000, 48000, 0, 0};
        const int rate = rates[b[8] >> 2 & 0xF];
        return rate ? static_cast<double>(size) * rate / (samples * 32) : 0;
    }
    if (kind == EsKind::MpegAudio)
    {
        static const int l2[] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
        static const int l3[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
        static const int l3low[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
        const int layer = 4 - (b[1] >> 1 & 3);
        const bool mpeg1 = (b[1] & 0x08) != 0;
        const int index = b[2] >> 4;
        const int kbps = !mpeg1 ? l3low[index] : layer == 2 ? l2[index] : layer == 3 ? l3[index] : 0;
        return kbps * 1000.0 / 8;
    }
    return 0;
}

// ** VVC ON ITS OWN IS CUT AS HEVC IS. ** A .vvc or .266 file, which tsMuxeR reads, was refused as "a file of this
// kind" the cutter did not know. It begins at its VPS (or its SPS where it has no VPS), or at a key picture with the
// parameter sets of the start put in front, and ends before a picture (its delimiter, its picture header, or a slice
// that carries one), as an HEVC stream does.
void cutEs(const Request& r, const Source& src, Target& out, Result& res, const EsKind kind)
{
    const bool video = kind == EsKind::H264 || kind == EsKind::Hevc || kind == EsKind::Vvc || kind == EsKind::Mpeg2 ||
                       kind == EsKind::Vc1;
    res.kind = video ? "a video stream on its own" : "a sound stream on its own";
    if (kind == EsKind::Other)
        throw std::runtime_error(
            "tsMuxeR does not know where a reader can begin in a file of this kind, so it cannot "
            "take a part of it. Send its listing, or a sample of the file it came from.");
    if (kind == EsKind::Flac && r.take != Take::Start)
        throw std::runtime_error("A FLAC file keeps its format in its first bytes only; take its start.");
    int64_t atByte = 0;
    if (r.take == Take::At)
    {
        if (video)
            throw std::runtime_error(
                "A video stream on its own holds no times, so a time cannot be found in it. Take "
                "its start or its end, or a sample of the file it came from.");
        const int64_t first =
            src.find(0, 1 << 20, 16, [kind](const uint8_t* p, size_t n) { return esEntry(kind, p, n); });
        const double rate = first < 0 ? 0 : constantByteRate(kind, src.read(first, 16));
        if (rate <= 0)
            throw std::runtime_error(
                "This sound stream has no constant rate (or its first frame does not give it), so "
                "a time cannot be found in it without reading it all. Take its start or its end.");
        atByte = static_cast<int64_t>(r.atSeconds * rate);
        res.lines.push_back("The time was found by the constant rate of the stream, " +
                            std::to_string(static_cast<int64_t>(rate * 8 / 1000)) + " kbit/s: " + clock(r.atSeconds) +
                            " is near byte " + std::to_string(atByte) + ".");
    }
    int64_t start = roughStart(r, src.size(), atByte);
    Bytes params;  // the parameter sets of the start of the file, put in front of a key picture that has none
    if (start > 0)
    {
        // Where a reader can begin: a sequence's parameters (or a frame of sound) after the place. H.264, HEVC and VVC
        // that give their parameter sets at the start of the file only, as many encoders write them, begin at a key
        // picture after the place, with the parameter sets of the start put in front. Near the end of a file, where
        // neither comes after the place, the last one before it: parameters within a sample's length, else a key
        // picture.
        const auto isEntry = [kind](const uint8_t* p, size_t n) { return esEntry(kind, p, n); };
        const bool keyForm = kind == EsKind::H264 || kind == EsKind::Hevc || kind == EsKind::Vvc;
        const auto isKey = [kind](const uint8_t* p, size_t n)
        {
            if (n < 6 || p[0] != 0 || p[1] != 0 || p[2] != 1)
                return false;
            if (kind == EsKind::Vvc)  // an IDR or CRA picture (7 to 9) of layer 0
                return (p[3] & 0x3F) == 0 && (p[4] >> 3) >= 7 && (p[4] >> 3) <= 9;
            return kind == EsKind::H264 ? (p[3] & 0x1F) == 5 : ((p[3] >> 1 & 0x3F) >= 16 && (p[3] >> 1 & 0x3F) <= 21);
        };
        int64_t entry = src.find(start, 16 << 20, 16, isEntry);
        bool atKey = false;
        if (entry < 0 && keyForm && (entry = src.find(start, 16 << 20, 6, isKey)) >= 0)
            atKey = true;
        if (entry < 0)
            entry = src.findBack(start, r.maxBytes, 16, isEntry);
        if (entry < 0 && keyForm && (entry = src.findBack(start, 32 << 20, 6, isKey)) >= 0)
            atKey = true;
        if (entry < 0)
            throw std::runtime_error("No place a reader can begin at was found near the place.");
        if (atKey)
        {
            // the parameter sets: what comes before the first picture of the file
            const int64_t firstSlice =
                src.find(0, 4 << 20, 6,
                         [kind](const uint8_t* p, size_t n)
                         {
                             if (n < 6 || p[0] != 0 || p[1] != 0 || p[2] != 1)
                                 return false;
                             const int t = kind == EsKind::H264  ? (p[3] & 0x1F)
                                           : kind == EsKind::Vvc ? (p[4] >> 3)
                                                                 : (p[3] >> 1 & 0x3F);
                             return kind == EsKind::H264 ? (t >= 1 && t <= 5) : t <= (kind == EsKind::Vvc ? 11 : 21);
                         });
            if (firstSlice <= 0 || src.find(0, firstSlice, 16, isEntry) < 0)
                throw std::runtime_error(
                    "The stream gives no parameter sets before its first picture, so a part of "
                    "it cannot be read. Take its start.");
            params = src.read(0, firstSlice);
            res.lines.push_back("The parameter sets of the start of the file (bytes 0 to " +
                                std::to_string(firstSlice - 1) + ") are put in front of a key picture.");
        }
        start = entry;
    }
    int64_t end = std::min(src.size(), start + r.maxBytes - static_cast<int64_t>(params.size()));
    if (end < src.size())
    {
        // ends before a frame or a sequence, not inside one
        const int64_t back = std::max(start + 1, end - (8 << 20));
        const Bytes tail = src.read(back, end - back);
        for (size_t i = tail.size(); i-- > 0;)
            if (esEntry(kind, tail.data() + i, tail.size() - i) ||
                (video && i + 4 <= tail.size() && tail[i] == 0 && tail[i + 1] == 0 && tail[i + 2] == 1 &&
                 ((kind == EsKind::H264 &&
                   ((tail[i + 3] & 0x1F) == 9 || (((tail[i + 3] & 0x1F) == 1 || (tail[i + 3] & 0x1F) == 5) &&
                                                  i + 4 < tail.size() && (tail[i + 4] & 0x80)))) ||
                  (kind == EsKind::Hevc &&
                   ((tail[i + 3] >> 1 & 0x3F) == 35 ||
                    ((tail[i + 3] >> 1 & 0x3F) <= 21 && i + 5 < tail.size() && (tail[i + 5] & 0x80)))) ||
                  (kind == EsKind::Vvc && i + 5 < tail.size() && (tail[i + 3] & 0x3F) == 0 &&
                   ((tail[i + 4] >> 3) == 19 || (tail[i + 4] >> 3) == 20 ||
                    ((tail[i + 4] >> 3) <= 11 && (tail[i + 5] & 0x80)))) ||
                  (kind == EsKind::Mpeg2 && tail[i + 3] == 0x00))))
            {
                end = back + static_cast<int64_t>(i);
                break;
            }
    }
    if (kind == EsKind::Flac)
        start = 0;
    out.write(params);
    out.copy(src, start, end);
    res.lines.push_back(
        "Bytes " + std::to_string(start) + " to " + std::to_string(end - 1) + " of the source (" + mb(end - start) +
        ")" +
        (start > 0 ? std::string(!video           ? ", from a frame"
                                 : params.empty() ? ", from a sequence's parameters"
                                                  : ", from a key picture")
                   : "") +
        (end < src.size() ? std::string(video ? ", up to the start of a picture" : ", up to a frame") : "") + ".");
}

// ---- AV1 on its own (.obu) and IVF (AV1, VP8, VP9) ----

// leb128 at b[at]: the value, and in len its bytes; -1 where it does not end within 8 bytes or the data
int64_t leb128(const Bytes& b, const size_t at, size_t& len)
{
    uint64_t v = 0;
    for (size_t i = 0; i < 8 && at + i < b.size(); ++i)
    {
        v |= static_cast<uint64_t>(b[at + i] & 0x7F) << (7 * i);
        if (!(b[at + i] & 0x80))
        {
            len = i + 1;
            return v > (uint64_t{1} << 40) ? -1 : static_cast<int64_t>(v);
        }
    }
    return -1;
}

// One OBU of a temporal unit read in order, its header at b[at], its data at b[data]: 1 the unit begins a coded video
// sequence (a sequence header before the first frame header, and that frame a key frame of temporal layer 0, shown
// at once: show_existing_frame 0, frame_type KEY_FRAME, show_frame 1, the first bits of uncompressed_header; with a
// reduced still picture header every frame is one), 0 it does not, -1 the next OBU decides
int av1Opens(const Bytes& b, const size_t at, const size_t data, bool& sequence, bool& reduced)
{
    const int type = b[at] >> 3 & 0x0F;
    if (type == 1)
    {
        sequence = true;
        reduced = data < b.size() && (b[data] >> 3 & 1);  // seq_profile f(3), still_picture f(1), then this
        return -1;
    }
    if (type != 3 && type != 4 && type != 6)
        return -1;
    const bool layer0 = !(b[at] & 0x04) || (at + 1 < b.size() && (b[at + 1] >> 5) == 0);  // temporal_id
    return sequence && layer0 && (reduced || (data < b.size() && (b[data] & 0xF0) == 0x10)) ? 1 : 0;
}

// Whether the OBUs from b[at] on, in the low overhead form (each with its size), begin a coded video sequence
// (av1Opens): a temporal unit a reader can begin with
bool obusOpenSequence(const Bytes& b, size_t at)
{
    bool sequence = false;
    bool reduced = false;
    while (at + 2 <= b.size() && !(b[at] & 0x80) && (b[at] & 0x02))
    {
        const size_t field = at + 1 + (b[at] >> 2 & 1);
        size_t len = 0;
        const int64_t size = leb128(b, field, len);
        if (size < 0)
            return false;
        if (const int r = av1Opens(b, at, field + len, sequence, reduced); r >= 0)
            return r == 1;
        at = field + len + static_cast<size_t>(size);
    }
    return false;
}

// The same for a temporal unit of Annex B: its size, the size of its first frame unit, then each OBU behind
// its length; an OBU there may carry its own size field as well
bool annexBOpensSequence(const Bytes& b)
{
    size_t len = 0;
    if (leb128(b, 0, len) < 0)
        return false;
    size_t at = len;
    const int64_t frameUnit = leb128(b, at, len);
    if (frameUnit < 0)
        return false;
    at += len;
    bool sequence = false;
    bool reduced = false;
    for (const size_t end = at + static_cast<size_t>(frameUnit); at < end && at < b.size();)
    {
        const int64_t obu = leb128(b, at, len);
        if (obu <= 0 || at + len >= b.size())
            return false;
        at += len;
        size_t data = at + 1 + (b[at] >> 2 & 1);
        if (b[at] & 0x02)
        {
            size_t sizeLen = 0;
            if (leb128(b, data, sizeLen) < 0)
                return false;
            data += sizeLen;
        }
        if (const int r = av1Opens(b, at, data, sequence, reduced); r >= 0)
            return r == 1;
        at += static_cast<size_t>(obu);
    }
    return false;
}

// A key frame of VP8 or VP9, as VpxStreamReader::parseFrameHeader reads one: VP8 by the frame tag's
// lowest bit and the start code 9D 01 2A; VP9 by its uncompressed header (frame_marker, profile, show_existing_frame 0,
// frame_type 0, show_frame, error_resilient_mode, then the sync code 49 83 42)
bool vpxKey(const Bytes& b, const bool vp9)
{
    if (!vp9)
        return b.size() >= 10 && (b[0] & 1) == 0 && b[3] == 0x9D && b[4] == 0x01 && b[5] == 0x2A;
    const auto bit = [&b](const size_t i) { return i / 8 < b.size() && (b[i / 8] >> (7 - i % 8) & 1) != 0; };
    if (!bit(0) || bit(1))
        return false;
    size_t i = (bit(2) && bit(3)) ? 5 : 4;  // profile 3 has a reserved bit after the profile
    if (bit(i) || bit(i + 1))
        return false;
    i += 4;
    uint32_t sync = 0;
    for (size_t k = 0; k < 24; ++k) sync = sync << 1 | (bit(i + k) ? 1 : 0);
    return sync == 0x498342;
}

// ** AV1 AND IVF ARE CUT AT A KEY FRAME. ** An AV1 stream on its own (.obu) and an IVF file of AV1, VP8 or VP9, which
// tsMuxeR reads, were refused as "a file of this kind" the cutter did not know. Neither has start codes to look for:
// their units are found by their sizes from the first byte on, the temporal units of AV1 (from a temporal delimiter,
// or in Annex B by their own sizes) and the frames of IVF. The sample begins at a unit a reader can begin with, one
// that begins a coded video sequence (AV1: a sequence header and a key frame, av1Opens) or a key frame (VP8, VP9), and
// ends before a unit. An IVF sample keeps the file header in front, its frame count set to the frames of the sample;
// --at finds the time by the times of its frames.
void cutAv1(const Request& r, const Source& src, Target& out, Result& res, const bool ivf)
{
    struct Unit
    {
        int64_t pos;
        bool key;
        double seconds;  // an IVF frame's time
    };
    std::vector<Unit> units;
    int64_t pos = 0;
    Bytes header;
    if (ivf)
    {
        header = src.read(0, 32);
        // ** AN IVF FILE WITH A FOURCC IN LOWER CASE IS CUT TOO. ** "av01", "vp80" and "vp90" were refused as a codec
        // not known, while the readers take the fourcc whatever its case.
        // It is read in upper case.
        std::string fourcc = header.size() >= 32 ? std::string(header.begin() + 8, header.begin() + 12) : "";
        for (char& c : fourcc) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (fourcc != "AV01" && fourcc != "VP80" && fourcc != "VP90")
            throw StructureError("The IVF file holds " + (fourcc.empty() ? std::string("no header") : fourcc) +
                                     ", not AV1, VP8 or VP9, so no place a reader can begin at is known in it.",
                                 "The IVF file holds " + (fourcc.empty() ? std::string("no header") : fourcc) +
                                     ", not AV1, VP8 or VP9.");
        res.kind = "IVF (" + fourcc + ")";
        const auto headerLen = static_cast<int64_t>(header[6] | header[7] << 8);
        if (headerLen < 32 || headerLen > src.size())
            throw StructureError("The header of the IVF file gives a length of " + std::to_string(headerLen) +
                                     " bytes, which no IVF file has.",
                                 "The header of the IVF file gives a length of " + std::to_string(headerLen) +
                                     " bytes, which no IVF file has.");
        const uint32_t rate = le32(header.data() + 16);
        const uint32_t scale = le32(header.data() + 20);
        header = src.read(0, headerLen);
        for (pos = headerLen; pos + 12 <= src.size();)
        {
            const Bytes f = src.read(pos, 12 + 1024);  // the frame's first OBUs, metadata before the frame among them
            const int64_t size = le32(f.data());
            if (size <= 0 || pos + 12 + size > src.size())
                break;  // a frame cut off at the end: not taken
            const Bytes data(f.begin() + 12, f.end());
            uint64_t pts = 0;
            for (int i = 11; i >= 4; --i) pts = pts << 8 | f[static_cast<size_t>(i)];
            units.push_back({pos, fourcc == "AV01" ? obusOpenSequence(data, 0) : vpxKey(data, fourcc == "VP90"),
                             rate ? static_cast<double>(pts) * scale / rate : 0.0});
            pos += 12 + size;
        }
    }
    else
    {
        res.kind = "an AV1 stream on its own";
        const Bytes h = src.read(0, 64);
        const bool lowOverhead =
            !h.empty() && !(h[0] & 0x80) && (h[0] & 0x02) && ((h[0] >> 3 & 0x0F) == 2 || (h[0] >> 3 & 0x0F) == 1);
        bool anyDelimiter = false;
        std::vector<Unit> sequences;  // where a stream without temporal delimiters gives its sequence headers
        // what a unit is judged by: its first OBUs, metadata before the frame among them
        constexpr int64_t LOOK = 1024;
        while (pos < src.size())
        {
            const Bytes b = src.read(pos, lowOverhead ? 16 : LOOK);
            size_t len = 0;
            if (lowOverhead)
            {
                if (b.size() < 2 || (b[0] & 0x80) || !(b[0] & 0x02))
                    break;
                const int type = b[0] >> 3 & 0x0F;
                const size_t field = 1 + (b[0] >> 2 & 1);
                const int64_t size = leb128(b, field, len);
                if (size < 0 || pos + static_cast<int64_t>(field + len) + size > src.size())
                    break;
                if (type == 2)
                {
                    anyDelimiter = true;
                    units.push_back({pos, obusOpenSequence(src.read(pos, LOOK), 0), 0});
                }
                else if (type == 1)
                    sequences.push_back({pos, obusOpenSequence(src.read(pos, LOOK), 0), 0});
                pos += static_cast<int64_t>(field + len) + size;
            }
            else
            {
                const int64_t size = leb128(b, 0, len);
                if (size <= 0 || pos + static_cast<int64_t>(len) + size > src.size())
                    break;
                units.push_back({pos, annexBOpensSequence(b), 0});
                pos += static_cast<int64_t>(len) + size;
            }
        }
        if (lowOverhead && !anyDelimiter)
            units = sequences;
        if (units.empty())
            throw std::runtime_error(
                "The AV1 stream begins neither with OBUs that give their sizes nor with the temporal units of Annex B, "
                "so no place a reader can begin at is known in it.");
    }
    const int64_t first = units.empty() ? pos : units.front().pos;
    const int64_t room = r.maxBytes - static_cast<int64_t>(header.size());
    int64_t atByte = first;
    if (r.take == Take::At)
    {
        if (!ivf)
            throw std::runtime_error(
                "An AV1 stream on its own holds no times, so a time cannot be found in it. Take its start or its "
                "end, or a sample of the file it came from.");
        for (const Unit& u : units)
            if (u.seconds <= r.atSeconds)
                atByte = u.pos;
        res.lines.push_back("The time was found by the times of the frames: " + clock(r.atSeconds) + " is near byte " +
                            std::to_string(atByte) + ".");
    }
    // the first unit a reader can begin with at or after the place, else the last one before it
    const int64_t rough = r.take == Take::Start ? first : first + roughStart(r, src.size() - first, atByte - first);
    const Unit* from = nullptr;
    for (const Unit& u : units)
        if (u.key && (from == nullptr || from->pos < rough))
            from = &u;
    if (from == nullptr && ivf)
        throw StructureError("The IVF file holds no key frame.", "The IVF file holds no key frame.");
    if (from == nullptr)
        throw std::runtime_error("The AV1 stream holds no sequence header.");
    const int64_t start = from->pos;
    // up to the last unit that ends within the sample; a first unit larger than the sample is cut short
    int64_t end = start;
    int frames = 0;
    bool cutShort = false;
    for (auto u = units.begin() + (from - units.data()); u != units.end(); ++u)
    {
        const int64_t next = u + 1 != units.end() ? (u + 1)->pos : pos;
        if (next - start > room)
        {
            cutShort = frames == 0;
            if (cutShort)
            {
                end = start + room;
                frames = 1;
            }
            break;
        }
        end = next;
        ++frames;
    }
    if (ivf)
    {
        putLe32(header.data() + 24, static_cast<uint32_t>(frames));
        out.write(header);
    }
    out.copy(src, start, end);
    res.lines.push_back(
        (ivf ? "The file header (" + std::to_string(header.size()) + " bytes), its frame count set to the " +
                   std::to_string(frames) + " frames of the sample, then bytes "
             : std::string("Bytes ")) +
        std::to_string(start) + " to " + std::to_string(end - 1) + " of the source (" + mb(end - start) + ")" +
        (start > first ? std::string(ivf ? ", from a key frame" : ", from a temporal unit with a sequence header")
                       : "") +
        (cutShort    ? std::string(", the first unit cut short, as it is larger than the sample")
         : end < pos ? std::string(ivf ? ", up to the start of a frame" : ", up to the start of a temporal unit")
                     : "") +
        ".");
}

// ---- the zip ----

void put16(Bytes& b, const uint32_t v)
{
    b.push_back(static_cast<uint8_t>(v));
    b.push_back(static_cast<uint8_t>(v >> 8));
}

void put32(Bytes& b, const uint32_t v)
{
    put16(b, v & 0xFFFF);
    put16(b, v >> 16);
}

constexpr size_t M2TS_PACKET = 192;
constexpr size_t M2TS_UNIT = 6144;

// Whether an encrypted unit of a .m2ts (6144 bytes, 32 packets) begins at p, where the sync byte of a packet is: the
// copy permission bits of the packet are set, the next packet does not begin with its sync byte, the unit after it
// does or b ends first, no more than two of the other packets of the unit do, and no three packets in a row do at any
// other place in the unit, as the packets of a clear unit that lost bytes do.
bool encryptedUnit(const Bytes& b, const size_t p)
{
    const auto at = [&](const size_t q) { return q < b.size() && b[q] == 0x47; };
    if ((b[p] & 0xC0) == 0 || at(p + M2TS_PACKET + 4) || (p + M2TS_UNIT + 4 < b.size() && !at(p + M2TS_UNIT + 4)))
        return false;
    int inSync = 0;
    for (size_t k = 2; k < 32; ++k) inSync += at(p + k * M2TS_PACKET + 4) ? 1 : 0;
    if (inSync > 2)
        return false;
    for (size_t q = p + M2TS_PACKET + 5; q + 2 * M2TS_PACKET + 4 < std::min(b.size(), p + M2TS_UNIT); ++q)
        if (b[q] == 0x47 && b[q + M2TS_PACKET] == 0x47 && b[q + 2 * M2TS_PACKET] == 0x47)
            return false;
    return true;
}

// Whether at least half of the units of a .m2ts tested are encrypted (encryptedUnit). The units are those that
// isEncryptedInput tests: the first one and others spread evenly over the file.
bool mostUnitsEncrypted(const Source& src)
{
    const int64_t units = src.size() / static_cast<int64_t>(M2TS_UNIT);
    const int64_t most = src.size() < (int64_t{256} << 20) ? 4 : src.size() < (int64_t{4} << 30) ? 16 : 32;
    const int64_t places = std::min(units, most);
    int tested = 0;
    int encrypted = 0;
    for (int64_t i = 0; i < places; ++i)
    {
        const int64_t pos = i * units / places * static_cast<int64_t>(M2TS_UNIT);
        const Bytes b = src.read(pos, M2TS_UNIT + 8);
        if (b.size() < M2TS_UNIT || b[4] != 0x47)
            continue;
        ++tested;
        encrypted += encryptedUnit(b, 0) ? 1 : 0;
    }
    return encrypted > 0 && encrypted * 2 >= tested;
}

// Whether encrypted units (encryptedUnit) begin at p: three of them in at most eight units, the others clear (all of
// their packets in sync), each unit up to the third with its successor's arrival time more than 0 and at most 2.5 s
// after its own (not looked at for the last unit of b); or eight in a row with any arrival times, in which no sync
// byte is at a third or a half of a unit, as in records of 1024, 2048 or 3072 bytes
bool encryptedRun(const Bytes& b, const size_t p)
{
    const auto at = [&](const size_t q) { return q < b.size() && b[q] == 0x47; };
    const auto clearUnit = [&](const size_t q)
    {
        for (size_t s = q + 4; s < std::min(b.size(), q + M2TS_UNIT); s += M2TS_PACKET)
            if (b[s] != 0x47)
                return false;
        return true;
    };
    bool timed = true;
    bool records = false;
    int encrypted = 0;
    for (size_t n = 0; n < 8; ++n)
    {
        const size_t q = p + n * M2TS_UNIT;
        if (q + 2 * M2TS_PACKET > b.size() || !at(q + 4))
            return false;
        if (encryptedUnit(b, q))
            ++encrypted;
        else if (n == 0 || !clearUnit(q))
            return false;
        if (q + M2TS_UNIT + 4 < b.size())
        {
            const uint64_t later = (bigEndian(&b[q + M2TS_UNIT], 4) - bigEndian(&b[q], 4)) & 0x3FFFFFFF;
            timed = timed && later > 0 && later <= uint64_t{27000000} * 5 / 2;
        }
        if (timed && encrypted == 3)
            return true;
        records = records || at(q + M2TS_UNIT / 3 + 4) || at(q + M2TS_UNIT / 2 + 4);
    }
    return encrypted == 8 && !records;
}

// ** AN ENCRYPTED FILE GIVES NO SAMPLE. ** A sample was cut without a look at whether the source was encrypted: an
// encrypted clip was refused as a file of a kind not known, and a file that fits in the sample was taken whole. A
// .m2ts (by its name or its packets of 192 bytes) and a program stream (a pack at its start, or a name of one) are
// tested as the reader tests them (isEncryptedInput) before anything is cut, a file that fits in the sample too. A
// clear .m2ts that lost bytes is not refused: the units tested are looked at more closely (mostUnitsEncrypted).
void refuseEncrypted(const Source& src, const std::string& name, const std::string& ext)
{
    const Bytes head = src.read(0, 4);
    TsLayout ts;
    const bool m2ts = ext == ".m2ts" || ext == ".mts" || (tsLayout(src, ts) && ts.packet == 192);
    const bool ps = (head.size() == 4 && isPack(head.data())) || ext == ".vob" || ext == ".evo" || ext == ".mpg" ||
                    ext == ".mpeg" || ext == ".m2p" || ext == ".vro";
    if ((m2ts && isEncryptedInput(name, true) && mostUnitsEncrypted(src)) || (ps && isEncryptedInput(name, false)))
        throw std::runtime_error("The data of this file cannot be read. No sample is made of it.");
}

// Whether the source is of a form other than a transport stream: Matroska, MP4 or QuickTime, a program stream, Ogg,
// WAV, IVF, WavPack, or a stream on its own by its name
bool notTsForm(const Source& src, const std::string& ext)
{
    const Bytes h = src.read(0, 12);
    if (h.size() < 12)
        return esKindOf(ext) != EsKind::Other;
    const auto is = [&](const size_t at, const char* tag) { return std::memcmp(h.data() + at, tag, 4) == 0; };
    return is(0, "\x1A\x45\xDF\xA3") || is(4, "ftyp") || is(4, "moov") || is(4, "free") || is(4, "wide") ||
           is(4, "mdat") || isPack(h.data()) || is(0, "OggS") || is(0, "RIFF") || is(0, "RF64") || is(0, "BW64") ||
           is(0, "DKIF") || isWvBlock(h.data()) || ext == ".obu" || ext == ".av1" || ext == ".mkv" || ext == ".mka" ||
           ext == ".mks" || ext == ".mk3d" || ext == ".webm" || esKindOf(ext) != EsKind::Other;
}

// ** A SAMPLE WITH SCRAMBLED TRACKS IS NOT MADE. ** A transport stream whose packets are marked scrambled
// (transport_scrambling_control) was cut as any, and the sample could not be read either. The packets of the sample
// are counted per track, those marked damaged by the receiver (transport_error_indicator) left out, as the listing
// counts them: a track with more than half of its packets marked scrambled refuses the sample, as the listing calls
// such a track encrypted; fewer give a warning.
// units: whether the encrypted units of a .m2ts are looked for (not for a source of another form, notTsForm)
void checkScrambled(const std::string& sampleName, Result& res, const bool units)
{
    const Source s(sampleName);
    const Bytes b = s.read(0, s.size());
    // Encrypted units of a .m2ts (encryptedRun) refuse the sample. Their start is looked for byte by byte from
    // the start of the sample, packet by packet where the packets are in sync, whether a layout is found or not, unless
    // the sample is packets of 188 or 204 bytes.
    TsLayout ts;
    const bool layout = tsLayout(s, ts);
    if (units && (!layout || ts.packet == 192))
        for (size_t p = 0; p + 2 * M2TS_PACKET <= b.size();)
        {
            if (b[p + 4] == 0x47 && encryptedRun(b, p))
                throw std::runtime_error("The data of this file cannot be read. No sample is made of it.");
            p += b[p + 4] == 0x47 && b[p + M2TS_PACKET + 4] == 0x47 ? M2TS_PACKET : 1;
        }
    if (!layout)
        return;
    std::map<int, std::pair<int64_t, int64_t>> count;  // PID -> packets, scrambled
    const auto packet = static_cast<size_t>(ts.packet);
    // a packet is counted where it and the two after it (those in the sample) begin with their sync byte; past a
    // place where the sync is lost, the next such packet is looked for byte by byte
    const auto synced = [&](const size_t p)
    {
        for (size_t k = 0; k < 3; ++k)
            if (const size_t q = p + k * packet + static_cast<size_t>(ts.sync); q < b.size() && b[q] != 0x47)
                return false;
        return true;
    };
    for (size_t p = static_cast<size_t>(ts.first); p + packet <= b.size();)
    {
        if (!synced(p))
        {
            ++p;
            continue;
        }
        const uint8_t* h = b.data() + p + ts.sync;
        p += packet;
        if ((h[1] & 0x80) || !(h[3] & 0x10))
            continue;
        const int pid = (h[1] & 0x1F) << 8 | h[2];
        if (pid == 0x1FFF)
            continue;
        auto& [packets, scrambled] = count[pid];
        ++packets;
        if (h[3] >> 6)
            ++scrambled;
    }
    // a PID of fewer than 10 packets in the sample is not judged: a damaged header names one
    for (const auto& [pid, c] : count)
        if (c.first >= 10 && c.second * 2 > c.first)
            throw std::runtime_error("The data of some tracks of this file cannot be read. No sample is made of it.");
    for (const auto& [pid, c] : count)
        if (c.first >= 10 && c.second > 0)
        {
            const std::string line = std::to_string(c.second) + " of the " + std::to_string(c.first) +
                                     " packets of track " + std::to_string(pid) +
                                     " in the sample are marked scrambled (transport_scrambling_control).";
            res.lines.push_back(line);
            res.warnings.push_back(line);
        }
}
// The cut of the source as the form its first bytes, or else its name, show
void cutByForm(const Request& r, const Source& src, Target& out, Result& res, const Bytes& head, const std::string& ext,
               const std::string& target)
{
    TsLayout ts;
    if (std::memcmp(head.data(), "\x1A\x45\xDF\xA3", 4) == 0)
        cutMatroska(r, src, out, res);
    else if (tsLayout(src, ts))
        cutTs(r, src, out, res, ts);
    else if (isPack(head.data()))
        cutProgramStream(r, src, out, res, r.source, 0);
    else if (isPage(head.data()))
        cutOgg(r, src, out, res);
    else if (isWvBlock(head.data()))
        cutWavpack(r, src, out, res);
    else if ((std::memcmp(head.data(), "RIFF", 4) == 0 || std::memcmp(head.data(), "RF64", 4) == 0 ||
              std::memcmp(head.data(), "BW64", 4) == 0) &&
             std::memcmp(head.data() + 8, "WAVE", 4) == 0)
        cutWav(r, src, out, res);
    else if (std::memcmp(head.data() + 4, "ftyp", 4) == 0 || std::memcmp(head.data() + 4, "moov", 4) == 0 ||
             std::memcmp(head.data() + 4, "free", 4) == 0 || std::memcmp(head.data() + 4, "wide", 4) == 0 ||
             std::memcmp(head.data() + 4, "mdat", 4) == 0)
        cutMp4(r, src, out, res, target);
    else if (std::memcmp(head.data(), "DKIF", 4) == 0)
        cutAv1(r, src, out, res, true);
    else if (ext == ".obu" || ext == ".av1")
        cutAv1(r, src, out, res, false);
    else if (esKindOf(ext) != EsKind::Other)
        cutEs(r, src, out, res, esKindOf(ext));
    else if (ext == ".mkv" || ext == ".mka" || ext == ".mks" || ext == ".mk3d" || ext == ".webm")
    {
        res.kind = "Matroska";
        throw StructureError(
            "tsMuxeR does not know where a reader can begin in a file of this kind, so it cannot take a part of it. "
            "Send its listing, or a sample of the file it came from.",
            "The Matroska file has no EBML header.", true);
    }
    else if (tsLayoutFurther(src, ts))
    {
        const std::string line = "The first " + std::to_string(ts.first) +
                                 " bytes of this file are not packets of a transport stream. The sample is taken "
                                 "from what follows them.";
        res.lines.push_back(line);
        res.warnings.push_back(line);
        cutTs(r, src, out, res, ts);
    }
    else if (const int64_t pack = packFurther(src); pack > 0)
    {
        const std::string line = "The first " + std::to_string(pack) +
                                 " bytes of this file are not packs of a program stream. The sample is taken from "
                                 "what follows them.";
        res.lines.push_back(line);
        res.warnings.push_back(line);
        cutProgramStream(r, src, out, res, r.source, pack);
    }
    else
        throw StructureError(
            "tsMuxeR does not know where a reader can begin in a file of this kind, so it cannot take a part of it. "
            "Send its listing, or a sample of the file it came from.",
            "tsMuxeR does not know where a reader can begin in a file of this kind.");
}
}  // namespace

Result cut(const Request& r, const std::string& target)
{
    const Source src(r.source);
    Result res;
    // the files made beside the sample (madeFiles) are removed when no sample is made
    struct RemoveMade
    {
        const Result& res;
        bool armed = true;
        ~RemoveMade()
        {
            std::error_code ec;
            if (armed)
                for (const auto& made : res.madeFiles) std::filesystem::remove(fsName(made.second), ec);
        }
    } made{res};
    const std::string ext = extensionOf(r.source);
    res.extension = ext;
    // a Matroska file always through its own rule: its title and names are blanked unless kept
    const bool matroska = [&]
    {
        const Bytes h = src.read(0, 4);
        return h.size() == 4 && std::memcmp(h.data(), "\x1A\x45\xDF\xA3", 4) == 0;
    }();
    refuseEncrypted(src, r.source, ext);
    if (src.size() <= r.maxBytes && !(matroska && !r.keepNames))
    {
        Target out(target);
        out.copy(src, 0, src.size());
        out.close();
        checkScrambled(target, res, !notTsForm(src, ext));
        res.kind = "a file";
        res.lines.push_back("The whole source (" + mb(src.size()) + ") fits in the sample, so all of it is taken.");
        if (r.take != Take::Start)
            res.lines.push_back("Its start, end or time does not matter then.");
        return res;
    }
    const Bytes head = src.read(0, 1024);
    if (head.size() < 16)
        throw std::runtime_error("The source is too short to be read.");
    Target out(target);
    try
    {
        cutByForm(r, src, out, res, head, ext, target);
    }
    catch (const StructureError& e)
    {
        if (r.take != Take::Start || out.written() != 0)
            throw std::runtime_error(e.what());
        if (e.names && !r.keepNames)
            throw std::runtime_error(
                "The headers of this Matroska file cannot be read, and its title and names cannot be blanked. Give "
                "--report-keep-names to take its first " +
                mb(std::min(src.size(), r.maxBytes)) + " as they are.");
        byteCut(r, src, out, res, e.warning);
    }
    out.close();
    if (out.written() == 0)
        throw std::runtime_error("Nothing of the source was taken: the place is past its end.");
    checkScrambled(target, res, !notTsForm(src, ext));
    made.armed = false;
    return res;
}

void writeZip(const std::string& zipName, const std::vector<std::pair<std::string, std::string>>& entries)
{
    // ** THE ZIP TAKES ITS NAME WHEN IT IS COMPLETE. ** It was written under its own name from the first byte: a run
    // that was stopped or ended while writing it left a cut-off zip under that name, in the place of a zip that was
    // there before. It is written beside it, under the temporary name every unfinished output has, and put in its
    // place at the end; a zip that was there stays until then. An error names the zip, not the temporary name.
    // ** A ZIP NAMED BY A LINK IS WRITTEN WHERE THE LINK POINTS. ** Renamed into its place, a zip whose name was a
    // symbolic link replaced the link with a plain file, and the file the link pointed to kept the old zip; written
    // under its own name, it had gone through the link. It is written beside the file the link points to (there or
    // not) and takes its place; the link stays. The place is the one its lock lies beside (saveSrtWrittenName).
    const std::string place = saveSrtWrittenName(zipName);
    const std::string tmpName = saveSrtTempName(zipName);  // of the same place, with no second look at it
    const std::filesystem::path tmpPath = fsName(tmpName);
    // ** THE ZIP'S FOLDER IS MADE, AS A MUX MAKES ITS OUTPUT'S. ** A zip named in a folder that is not there was
    // refused after the whole cut, without a reason, where a mux into such a name makes the folder. The folders that
    // are not there are made, and those of them that are empty go again when the zip fails. Not those of a link's
    // file, which is not written through a folder that is not there.
    std::vector<std::filesystem::path> madeFolders;
    {
        std::error_code ec;
        for (std::filesystem::path dir = fsName(zipName).parent_path();
             !dir.empty() && !std::filesystem::exists(dir, ec) && !ec; dir = dir.parent_path())
        {
            madeFolders.push_back(dir);
            if (!dir.has_parent_path() || dir.parent_path() == dir)
                break;
        }
        if (!madeFolders.empty() && !std::filesystem::create_directories(madeFolders.front(), ec) && ec)
        {
            std::string why = ec.message();
            while (!why.empty() && (why.back() == '.' || why.back() == ' ')) why.pop_back();  // as some systems end it
            for (const auto& dir : madeFolders)  // those it made before it failed
                if (std::filesystem::is_directory(dir, ec) && std::filesystem::is_empty(dir, ec) && !ec)
                    std::filesystem::remove(dir, ec);
            throw OutputError("The file " + zipName + " cannot be written: " + why + ".");
        }
    }
    struct RemoveUnfinished
    {
        const std::filesystem::path& path;
        const std::vector<std::filesystem::path>& folders;
        bool armed = true;
        ~RemoveUnfinished()
        {
            std::error_code ec;
            if (!armed)
                return;
            std::filesystem::remove(path, ec);
            for (const auto& dir : folders)
                if (std::filesystem::is_directory(dir, ec) && std::filesystem::is_empty(dir, ec) && !ec)
                    std::filesystem::remove(dir, ec);
        }
    } unfinished{tmpPath, madeFolders};
    // PKWARE APPNOTE 6.3: a local header and the data of each file, then the central directory and its end
    Target zip(tmpName, zipName);
    Bytes central;
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    const auto dosTime = static_cast<uint32_t>(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
    const auto dosDate = static_cast<uint32_t>((std::max(tm.tm_year - 80, 0)) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
    for (const auto& [name, file] : entries)
    {
        const Source src(file);
        uLong crc = crc32(0L, Z_NULL, 0);
        for (int64_t pos = 0; pos < src.size();)
        {
            const Bytes b = src.read(pos, 4 << 20);
            if (b.empty())
                break;
            crc = crc32(crc, b.data(), static_cast<uInt>(b.size()));
            pos += static_cast<int64_t>(b.size());
        }
        const auto size = static_cast<uint32_t>(src.size());
        const auto offset = static_cast<uint32_t>(zip.written());
        Bytes local;
        put32(local, 0x04034B50);
        put16(local, 10);       // version needed: 1.0, stored
        put16(local, 1 << 11);  // the name is UTF-8
        put16(local, 0);        // stored
        put16(local, dosTime);
        put16(local, dosDate);
        put32(local, static_cast<uint32_t>(crc));
        put32(local, size);
        put32(local, size);
        put16(local, static_cast<uint32_t>(name.size()));
        put16(local, 0);
        local.insert(local.end(), name.begin(), name.end());
        zip.write(local);
        zip.copy(src, 0, src.size());

        put32(central, 0x02014B50);
        put16(central, 20);  // made by: 2.0
        put16(central, 10);
        put16(central, 1 << 11);
        put16(central, 0);
        put16(central, dosTime);
        put16(central, dosDate);
        put32(central, static_cast<uint32_t>(crc));
        put32(central, size);
        put32(central, size);
        put16(central, static_cast<uint32_t>(name.size()));
        put16(central, 0);  // extra
        put16(central, 0);  // comment
        put16(central, 0);  // disk
        put16(central, 0);  // internal attributes
        put32(central, 0);  // external attributes
        put32(central, offset);
        central.insert(central.end(), name.begin(), name.end());
    }
    const auto centralAt = static_cast<uint32_t>(zip.written());
    zip.write(central);
    Bytes end;
    put32(end, 0x06054B50);
    put16(end, 0);
    put16(end, 0);
    put16(end, static_cast<uint32_t>(entries.size()));
    put16(end, static_cast<uint32_t>(entries.size()));
    put32(end, static_cast<uint32_t>(central.size()));
    put32(end, centralAt);
    put16(end, 0);
    zip.write(end);
    zip.close();
    std::error_code ec;
    std::filesystem::rename(tmpPath, fsName(place), ec);
    if (ec)
        throw OutputError("The file " + zipName + " cannot be written: " + ec.message());
    unfinished.armed = false;
}
}  // namespace sample
