// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "mkvCopyStreamReader.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>

#include "fs/systemlog.h"
#include "matroskaParser.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace
{
uint64_t readBe(const uint8_t* p, const int bytes)
{
    uint64_t v = 0;
    for (int i = 0; i < bytes; ++i) v = v << 8 | p[i];
    return v;
}

// An EBML number: the length from the first byte; with the marker bit kept for an element ID, cleared for a size
bool readVint(const uint8_t*& p, const uint8_t* end, uint64_t& value, const bool keepMarker)
{
    if (p >= end || *p == 0)
        return false;
    int len = 1;
    while (!(*p & (0x80 >> (len - 1)))) ++len;
    if (end - p < len)
        return false;
    value = keepMarker ? *p : *p & (0xFF >> len);
    for (int i = 1; i < len; ++i) value = value << 8 | p[i];
    p += len;
    return true;
}

// The BlockAdditional of BlockAddID 1 (the ID an absent BlockAddID stands for) in a BlockAdditions body
std::string blockAdditional1(const uint8_t* p, const uint8_t* end)
{
    while (p < end)
    {
        uint64_t id = 0, size = 0;
        if (!readVint(p, end, id, true) || !readVint(p, end, size, false) || size > static_cast<uint64_t>(end - p))
            return {};
        const uint8_t* body = p;
        p += size;
        if (id != 0xA6)  // BlockMore
            continue;
        uint64_t addId = 1;
        std::string data;
        for (const uint8_t* q = body; q < body + size;)
        {
            uint64_t cid = 0, csize = 0;
            if (!readVint(q, body + size, cid, true) || !readVint(q, body + size, csize, false) ||
                csize > static_cast<uint64_t>(body + size - q))
                break;
            if (cid == 0xEE)  // BlockAddID
                addId = readBe(q, static_cast<int>((std::min)(csize, uint64_t{8})));
            else if (cid == 0xA5)  // BlockAdditional
                data.assign(reinterpret_cast<const char*>(q), static_cast<size_t>(csize));
            q += csize;
        }
        if (addId == 1)
            return data;
    }
    return {};
}

// h:mm:ss.cc (ASS and SSA) or hh:mm:ss.ttt (WebVTT), from a time in INTERNAL_PTS_FREQ units. The whole seconds and
// the rest are turned apart, so no time that fits in t overflows.
std::string clockText(int64_t t, const bool vtt)
{
    if (t < 0)
        t = 0;
    const int64_t unit = vtt ? 1000 : 100;
    const int64_t n =
        t / INTERNAL_PTS_FREQ * unit + (t % INTERNAL_PTS_FREQ * unit + INTERNAL_PTS_FREQ / 2) / INTERNAL_PTS_FREQ;
    const int64_t frac = n % unit, s = n / unit % 60, m = n / unit / 60 % 60, h = n / unit / 3600;
    std::ostringstream out;
    out << std::setfill('0');
    if (vtt)
        out << std::setw(2) << h;
    else
        out << h;
    out << ':' << std::setw(2) << m << ':' << std::setw(2) << s << '.' << std::setw(vtt ? 3 : 2) << frac;
    return out.str();
}

// The time in ms of the inside of a timestamp tag of a WebVTT cue ([h:]m:s.ttt, each number of 1 to 9 digits); false
// where it is not one, or later than LATEST_SUBTITLE_MS, the latest time the internal clock keeps a subtitle at: a tag
// with a later time is left as it is. A tag of four or more numbers is none: its first three were
// read as a time, which the cue never had (as for WebVTT from MP4, WvttCueMerger::relativeCueTimes).
bool cueTagMs(const std::string& inner, int64_t& ms)
{
    int64_t parts[3] = {0, 0, 0};
    int n = 0;
    const size_t dot = inner.rfind('.');
    if (inner.empty() || !isdigit(static_cast<unsigned char>(inner[0])) || dot == std::string::npos ||
        inner.size() - dot != 4 || inner.substr(dot + 1).find_first_not_of("0123456789") != std::string::npos)
        return false;
    const std::string hms = inner.substr(0, dot);
    if (std::count(hms.begin(), hms.end(), ':') > 2)
        return false;
    size_t pos = 0;
    while (pos <= hms.size() && n < 3)
    {
        const size_t colon = hms.find(':', pos);
        const std::string part = hms.substr(pos, colon == std::string::npos ? std::string::npos : colon - pos);
        if (part.empty() || part.size() > 9 || part.find_first_not_of("0123456789") != std::string::npos)
            return false;
        parts[n++] = std::stoll(part);
        if (colon == std::string::npos)
            break;
        pos = colon + 1;
    }
    if (n != 2 && n != 3)
        return false;
    const int64_t h = n == 3 ? parts[0] : 0, m = n == 3 ? parts[1] : parts[0], s = n == 3 ? parts[2] : parts[1];
    ms = ((h * 60 + m) * 60 + s) * 1000 + std::stoll(inner.substr(dot + 1));
    return ms <= LATEST_SUBTITLE_MS;
}

// Each timestamp tag inside a cue's text, as f gives it from its time in ms (taken out where f gives nothing); any
// other tag, and a time that cannot be read, as it is
template <typename F>
std::string mapCueTimes(const std::string& text, F f)
{
    std::string out;
    size_t i = 0;
    while (i < text.size())
    {
        const size_t lt = text.find('<', i);
        if (lt == std::string::npos)
            break;
        const size_t gt = text.find('>', lt);
        if (gt == std::string::npos)
            break;
        out.append(text, i, lt - i);
        int64_t ms = 0;
        if (cueTagMs(text.substr(lt + 1, gt - lt - 1), ms))
        {
            const std::string time = f(ms);
            if (!time.empty())  // an empty time takes the tag out
                out += '<' + time + '>';
        }
        else
            out.append(text, lt, gt - lt + 1);
        i = gt + 1;
    }
    out.append(text, (std::min)(i, text.size()), std::string::npos);
    return out;
}

// The timestamps inside a WebVTT cue (<00:00:01.500>), which Matroska keeps relative to the block, made absolute again
std::string absoluteCueTimes(const std::string& text, const int64_t start)
{
    return mapCueTimes(text,
                       [start](const int64_t ms) { return clockText(start + ms * (INTERNAL_PTS_FREQ / 1000), true); });
}

// The timestamps inside a cue, relative to its block, for the block starting laterMs later and lasting lengthMs. Only
// the ones after its start and before its end, each later than the one before, are kept, as WebVTT allows inside a
// cue; the others are taken out, their text kept.
std::string cutCueTimes(const std::string& text, const int64_t laterMs, const int64_t lengthMs)
{
    int64_t last = 0;
    return mapCueTimes(text,
                       [&last, laterMs, lengthMs](const int64_t ms)
                       {
                           const int64_t at = ms - laterMs;
                           if (at <= last || at >= lengthMs)
                               return std::string();
                           last = at;
                           return clockText(at * (INTERNAL_PTS_FREQ / 1000), true);
                       });
}
}  // namespace

// The header of the subtitle file: for WebVTT the CodecPrivate (WEBVTT where it has none) and a blank line; for ASS
// and SSA the CodecPrivate, with an [Events] section if it has none
std::string MatroskaCopyStreamReader::headerText() const
{
    const bool vtt = m_sourceCodecId == "S_TEXT/WEBVTT" || isWebmVttText(m_sourceCodecId);
    const bool ssa = m_sourceCodecId == "S_TEXT/SSA";
    std::string head(m_codecPrivate.begin(), m_codecPrivate.end());
    while (!head.empty() && head.back() == '\0') head.pop_back();
    const std::string nl = head.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    if (vtt)
    {
        while (!head.empty() && (head.back() == '\n' || head.back() == '\r' || head.back() == ' ')) head.pop_back();
        return (head.empty() ? std::string("WEBVTT") : head) + nl + nl;
    }
    std::string out = head;
    if (!out.empty() && out.back() != '\n')
        out += nl;
    if (out.find("[Events]") == std::string::npos)
        out += nl + "[Events]" + nl +
               (ssa ? "Format: Marked, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text"
                    : "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text") +
               nl;
    return out;
}

std::string MatroskaCopyStreamReader::sourceName() const
{
    return m_sourceName.empty() ? "track " + std::to_string(getStreamIndex()) : m_sourceName;
}

bool MatroskaCopyStreamReader::beforeFileCloseEvent(File& file)
{
    if (m_arrowCues > 1)
        LTRACE(LT_WARN, 2,
               "Warning: " << sourceName() << ": the identifiers of " << m_arrowCues
                           << " cues in all held \"-->\" and were left out of the .vtt file.");
    m_arrowCues = 0;
    // A WebVTT, ASS or SSA file without its header is no such file: a cut that left out every subtitle of the track
    // left it empty
    if (!m_textFile || m_headerWritten)
        return true;
    m_headerWritten = true;
    const std::string text = headerText();
    return file.write(text.data(), static_cast<uint32_t>(text.size())) == static_cast<int>(text.size());
}

// The text of the subtitle file for one block, its header in front of the first. ASS and SSA: the CodecPrivate (the
// [Script Info] and styles sections), an [Events] section if it has none, and a Dialogue line for each block, from
// the block's fields (ReadOrder, Layer, Style, Name, MarginL, MarginR, MarginV, Effect, Text) and times. WebVTT: the
// CodecPrivate (the file up to its first cue), and for each block its comments, its identifier, its times with its
// settings, and its text; S_TEXT/WEBVTT keeps the first three in BlockAdditional 1, a line each for the settings and
// the identifier, then the comments; WebM's D_WEBVTT/SUBTITLES has the identifier and the settings as the first two
// lines of the block. The lines come in the order of the blocks, which is the order of their start times.
std::string MatroskaCopyStreamReader::textFor(const int64_t pts, const int64_t duration, const uint8_t* add,
                                              const size_t addSize, const uint8_t* data, const size_t dataSize)
{
    const bool vtt = m_sourceCodecId == "S_TEXT/WEBVTT" || isWebmVttText(m_sourceCodecId);
    const bool ssa = m_sourceCodecId == "S_TEXT/SSA";
    std::string head(m_codecPrivate.begin(), m_codecPrivate.end());
    while (!head.empty() && head.back() == '\0') head.pop_back();
    const std::string nl = head.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    std::string out;
    if (!m_headerWritten)
    {
        m_headerWritten = true;
        out = headerText();
    }
    const int64_t end = pts + (duration > 0 ? duration : 0);
    std::string body(reinterpret_cast<const char*>(data), dataSize);
    if (vtt)
    {
        std::string settings, identifier, comments;
        if (isWebmVttText(m_sourceCodecId))
        {
            for (std::string* line : {&identifier, &settings})
            {
                const size_t lf = body.find('\n');
                *line = body.substr(0, lf);
                body = lf == std::string::npos ? std::string() : body.substr(lf + 1);
            }
        }
        else if (addSize > 0)
        {
            const std::string extra = blockAdditional1(add, add + addSize);
            const size_t a = extra.find('\n');
            settings = extra.substr(0, a);
            if (a != std::string::npos)
            {
                const size_t b = extra.find('\n', a + 1);
                identifier = extra.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
                if (b != std::string::npos)
                    comments = extra.substr(b + 1);
            }
        }
        for (std::string* s : {&settings, &identifier})
            while (!s->empty() && (s->back() == '\r' || s->back() == '\n')) s->pop_back();
        while (!comments.empty() && (comments.back() == '\r' || comments.back() == '\n')) comments.pop_back();
        while (!body.empty() && (body.back() == '\r' || body.back() == '\n')) body.pop_back();
        // WebVTT allows "-->" in no line of a cue or a comment but the line of the times: a line with it is read as
        // the times of a new cue. In the text and the comments it is written "--&gt;", which the text shows as "-->";
        // an identifier, which has no such form, is left out, with a warning.
        const auto safe = [](std::string& s)
        {
            for (size_t at = s.find("-->"); at != std::string::npos; at = s.find("-->", at + 6))
                s.replace(at, 3, "--&gt;");
        };
        safe(comments);
        safe(body);
        if (identifier.find("-->") != std::string::npos)
        {
            if (m_arrowCues++ == 0)
                LTRACE(
                    LT_WARN, 2,
                    "Warning: " << sourceName() << ": the identifier of the cue at " << clockText(pts, true)
                                << " in the .vtt file holds \"-->\", which WebVTT does not allow in an identifier. It "
                                   "is left out.");
            identifier.clear();
        }
        if (!comments.empty())
            out += comments + nl + nl;
        if (!identifier.empty())
            out += identifier + nl;
        out += clockText(pts, true) + " --> " + clockText(end, true) + (settings.empty() ? "" : " " + settings) + nl;
        out += absoluteCueTimes(body, pts) + nl + nl;
        return out;
    }
    // ReadOrder, Layer, then the fields a Dialogue line has after its times
    const size_t c1 = body.find(',');
    const size_t c2 = c1 == std::string::npos ? std::string::npos : body.find(',', c1 + 1);
    std::string layer = c1 == std::string::npos ? std::string() : body.substr(c1 + 1, c2 - c1 - 1);
    const std::string rest = c2 == std::string::npos ? body : body.substr(c2 + 1);
    if (ssa)
        layer = "Marked=0";
    else if (layer.empty())
        layer = "0";
    std::string text = rest;
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) text.pop_back();
    out += "Dialogue: " + layer + "," + clockText(pts, false) + "," + clockText(end, false) + "," + text + nl;
    return out;
}

MatroskaCopyStreamReader::MatroskaCopyStreamReader(const std::string& codecId, std::vector<uint8_t> codecPrivate,
                                                   std::vector<std::vector<uint8_t>> addMappings,
                                                   const uint64_t maxBlockAddId)
    : m_codecInfo(CODEC_S_MKVCOPY, "Matroska " + codecId, "S_MKVCOPY"),
      m_sourceCodecId(codecId),
      m_codecPrivate(std::move(codecPrivate)),
      m_addMappings(std::move(addMappings)),
      m_maxBlockAddId(maxBlockAddId)
{
}

void MatroskaCopyStreamReader::setBuffer(uint8_t* data, const uint32_t dataLen, bool /*lastBlock*/)
{
    // What is left of the last delivery first, then the new bytes, which start getTmpBufferSize() bytes into data
    if (m_inputPos > 0)
    {
        m_input.erase(m_input.begin(), m_input.begin() + static_cast<std::ptrdiff_t>(m_inputPos));
        m_inputPos = 0;
    }
    if (data && dataLen > 0)
        m_input.insert(m_input.end(), data + MAX_AV_PACKET_SIZE, data + MAX_AV_PACKET_SIZE + dataLen);
}

int MatroskaCopyStreamReader::readPacket(MediaPacket& avPacket)
{
    avPacket.producer = this;
    avPacket.codecNumber = CODEC_S_MKVCOPY;
    avPacket.trackNo = m_streamIndex;
    avPacket.payload = nullptr;
    avPacket.payloadSize = 0;
    avPacket.packetFlags = 0;
    avPacket.shownDuration = 0;

    static constexpr size_t HEAD = 4 + 8 + 8 + 1 + 4;
    const size_t left = m_input.size() - m_inputPos;
    if (left < HEAD)
        return NEED_MORE_DATA;
    const uint8_t* p = m_input.data() + m_inputPos;
    if (memcmp(p, "MKCP", 4) != 0)
        THROW(ERR_SOURCE,
              "A Matroska track copied as it is lost its framing at byte " << m_processedSize << " of its data.")
    const auto pts = static_cast<int64_t>(readBe(p + 4, 8));
    const auto duration = static_cast<int64_t>(readBe(p + 12, 8));
    const bool keyFrame = p[20] != 0;
    const auto addSize = static_cast<size_t>(readBe(p + 21, 4));
    if (left < HEAD + addSize + 4)
        return NEED_MORE_DATA;
    const auto dataSize = static_cast<size_t>(readBe(p + HEAD + addSize, 4));
    const size_t record = HEAD + addSize + 4 + dataSize;
    if (left < record)
        return NEED_MORE_DATA;

    if (m_endsAtCut)
    {
        m_lastPts = pts;
        m_lastAdditions.assign(p + HEAD, p + HEAD + addSize);
        m_lastData.assign(p + HEAD + addSize + 4, p + HEAD + addSize + 4 + dataSize);
    }
    if (m_vobSubFile)
        m_packet.assign(p + HEAD + addSize + 4, p + HEAD + addSize + 4 + dataSize);
    else if (m_textFile)
    {
        m_headerBeforeLast = m_headerWritten;
        const std::string text = textFor(pts, duration, p + HEAD, addSize, p + HEAD + addSize + 4, dataSize);
        m_packet.assign(text.begin(), text.end());
    }
    else
    {
        m_packet.resize(4 + addSize + dataSize);
        for (int i = 0; i < 4; ++i) m_packet[i] = static_cast<uint8_t>(addSize >> (8 * (3 - i)));
        if (addSize)
            memcpy(m_packet.data() + 4, p + HEAD, addSize);
        if (dataSize)
            memcpy(m_packet.data() + 4 + addSize, p + HEAD + addSize + 4, dataSize);
    }

    avPacket.presentTime = avPacket.decodeTime = pts;
    avPacket.shownDuration = duration > 0 ? duration : 0;
    avPacket.packetFlags = keyFrame ? MediaPacket::IS_IFRAME : 0;
    avPacket.payload = m_packet.data();
    avPacket.payloadSize = static_cast<int>(m_packet.size());
    m_inputPos += record;
    m_processedSize += static_cast<int64_t>(record);
    ++m_frames;
    return 0;
}

void MatroskaCopyStreamReader::frameLeftOut(const MediaPacket& avPacket)
{
    --m_frames;
    if (m_textFile && !m_headerBeforeLast && avPacket.payload == m_packet.data())
        m_headerWritten = false;
}

void MatroskaCopyStreamReader::reshapeLast(MediaPacket& avPacket, const int64_t pts, const int64_t duration)
{
    const int64_t later = pts - avPacket.presentTime;
    avPacket.presentTime = avPacket.decodeTime = pts;
    avPacket.shownDuration = duration;
    // only the packet last read: its record is the one kept
    if (!m_endsAtCut || avPacket.payload != m_packet.data())
        return;
    // The timestamps in its text: moved with its start, and kept only inside the cue. WebM's block starts with the
    // identifier and the settings, a line each, which are left as they are.
    std::string body(m_lastData.begin(), m_lastData.end());
    std::string lines;
    if (isWebmVttText(m_sourceCodecId))
    {
        const size_t first = body.find('\n');
        const size_t second = first == std::string::npos ? std::string::npos : body.find('\n', first + 1);
        const size_t textAt = second == std::string::npos ? body.size() : second + 1;
        lines = body.substr(0, textAt);
        body.erase(0, textAt);
    }
    const std::string moved =
        lines + cutCueTimes(body, later / (INTERNAL_PTS_FREQ / 1000), duration / (INTERNAL_PTS_FREQ / 1000));
    m_lastData.assign(moved.begin(), moved.end());
    m_lastPts += later;
    if (m_textFile)
    {
        m_headerWritten = m_headerBeforeLast;  // the header goes in front of the cue again if it went there before
        const size_t arrows = m_arrowCues;     // the cue was counted when it was read
        const std::string text = textFor(m_lastPts, duration, m_lastAdditions.data(), m_lastAdditions.size(),
                                         m_lastData.data(), m_lastData.size());
        m_arrowCues = arrows;
        m_packet.assign(text.begin(), text.end());
    }
    else
    {
        const size_t addSize = m_lastAdditions.size();
        m_packet.resize(4 + addSize + m_lastData.size());
        for (int i = 0; i < 4; ++i) m_packet[i] = static_cast<uint8_t>(addSize >> (8 * (3 - i)));
        std::copy(m_lastAdditions.begin(), m_lastAdditions.end(), m_packet.begin() + 4);
        std::copy(m_lastData.begin(), m_lastData.end(), m_packet.begin() + 4 + static_cast<std::ptrdiff_t>(addSize));
    }
    avPacket.payload = m_packet.data();
    avPacket.payloadSize = static_cast<int>(m_packet.size());
}

// A .sub file is a program stream: packs of 2048 bytes, a unit from the start of a pack on, in private stream 1 under
// sub-stream 0x20, the time on its first pack. What a pack has left over goes into a padding stream.
// The demux packs a unit when it writes it, not when it is read: the .idx file was gathered as the units were read, and
// after a --cut-end it held the units the cut leaves out, at places past the end of the .sub file. The time is the one
// written, with its timeshift and its cut.
int MatroskaCopyStreamReader::packVobSub(const int64_t packetPts, const uint8_t* data, const size_t size,
                                         const uint8_t** outData)
{
    constexpr size_t PACK = 2048;
    constexpr size_t PACK_HEADER = 14;
    const int64_t pts = (std::max)(int64_t{0}, packetPts);
    const int64_t ticks = pts / (INTERNAL_PTS_FREQ / 90000);
    const int64_t ms = (pts + INTERNAL_PTS_FREQ / 2000) / (INTERNAL_PTS_FREQ / 1000);
    char line[64];
    snprintf(line, sizeof line, "timestamp: %02d:%02d:%02d:%03d, filepos: %09llx\n", static_cast<int>(ms / 3600000),
             static_cast<int>(ms / 60000 % 60), static_cast<int>(ms / 1000 % 60), static_cast<int>(ms % 1000),
             static_cast<unsigned long long>(m_vobSubPos));
    m_vobSubTimes += line;

    m_vobSubPacks.clear();
    size_t done = 0;
    bool first = true;
    while (done < size || first)
    {
        const size_t at = m_vobSubPacks.size();
        m_vobSubPacks.resize(at + PACK, 0xFF);
        uint8_t* p = m_vobSubPacks.data() + at;
        // the system clock of the pack is the time of the unit
        const auto scr = static_cast<uint64_t>(ticks);
        p[0] = 0;
        p[1] = 0;
        p[2] = 1;
        p[3] = 0xBA;
        p[4] = static_cast<uint8_t>(0x44 | (scr >> 27 & 0x38) | (scr >> 28 & 0x03));
        p[5] = static_cast<uint8_t>(scr >> 20);
        p[6] = static_cast<uint8_t>((scr >> 12 & 0xF8) | 0x04 | (scr >> 13 & 0x03));
        p[7] = static_cast<uint8_t>(scr >> 5);
        p[8] = static_cast<uint8_t>((scr << 3 & 0xF8) | 0x04);
        p[9] = 0x01;
        p[10] = 0x01;
        p[11] = 0x89;
        p[12] = 0xC3;
        p[13] = 0xF8;
        uint8_t* pes = p + PACK_HEADER;
        const size_t timeBytes = first ? 5 : 0;
        // start code and length (6), flags and header length (3), the time, the sub-stream
        const size_t overhead = 6 + 3 + timeBytes + 1;
        const size_t room = PACK - PACK_HEADER - overhead;
        const size_t take = (std::min)(room, size - done);
        size_t pad = room - take;
        // too little for a padding stream: stuffing bytes in the header of the PES
        const size_t stuffing = pad < 6 ? pad : 0;
        pad -= stuffing;
        const size_t pesLength = 3 + timeBytes + stuffing + 1 + take;
        pes[0] = 0;
        pes[1] = 0;
        pes[2] = 1;
        pes[3] = 0xBD;
        pes[4] = static_cast<uint8_t>(pesLength >> 8);
        pes[5] = static_cast<uint8_t>(pesLength);
        pes[6] = 0x81;
        pes[7] = first ? 0x80 : 0;
        pes[8] = static_cast<uint8_t>(timeBytes + stuffing);
        uint8_t* q = pes + 9;
        if (first)
        {
            const auto t = static_cast<uint64_t>(ticks);
            q[0] = static_cast<uint8_t>(0x21 | (t >> 29 & 0x0E));
            q[1] = static_cast<uint8_t>(t >> 22);
            q[2] = static_cast<uint8_t>((t >> 14 & 0xFE) | 1);
            q[3] = static_cast<uint8_t>(t >> 7);
            q[4] = static_cast<uint8_t>((t << 1 & 0xFE) | 1);
            q += 5;
        }
        q += stuffing;  // 0xFF already
        *q++ = 0x20;
        if (take > 0)
            memcpy(q, data + done, take);
        q += take;
        if (pad > 0)
        {
            q[0] = 0;
            q[1] = 0;
            q[2] = 1;
            q[3] = 0xBE;
            q[4] = static_cast<uint8_t>((pad - 6) >> 8);
            q[5] = static_cast<uint8_t>(pad - 6);
        }
        done += take;
        first = false;
    }
    m_vobSubPos += static_cast<int64_t>(m_vobSubPacks.size());
    *outData = m_vobSubPacks.data();
    return static_cast<int>(m_vobSubPacks.size());
}

std::string MatroskaCopyStreamReader::vobSubIndex() const
{
    std::string rez = "# VobSub index file, v7 (do not modify this line!)\n";
    rez.append(reinterpret_cast<const char*>(m_codecPrivate.data()), m_codecPrivate.size());
    if (!rez.empty() && rez.back() != '\n')
        rez += '\n';
    return rez + "langidx: 0\n\nid: " + (m_vobSubLang.empty() ? "und" : m_vobSubLang) + ", index: 0\n" + m_vobSubTimes;
}

int MatroskaCopyStreamReader::flushPacket(MediaPacket& avPacket)
{
    const int rez = readPacket(avPacket);
    if (rez == NEED_MORE_DATA)
    {
        avPacket.payload = nullptr;
        avPacket.payloadSize = 0;
        return 0;
    }
    return rez;
}
