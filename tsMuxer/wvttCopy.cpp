// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "wvttCopy.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <functional>
#include <mutex>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "fs/systemlog.h"
#include "utf8Converter.h"
#include "vod_common.h"

namespace
{
uint32_t be32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 |
           p[3];
}

constexpr uint32_t BOX_VTTC = 0x76747463;  // 'vttc', a cue
constexpr uint32_t BOX_VTTA = 0x76747461;  // 'vtta', a comment
constexpr uint32_t BOX_PAYL = 0x7061796C;  // 'payl', the cue's text
constexpr uint32_t BOX_IDEN = 0x6964656E;  // 'iden', the cue's identifier
constexpr uint32_t BOX_STTG = 0x73747467;  // 'sttg', the cue's settings

// The boxes from p to end, as (type, body); a box shorter than its header or longer than what is left ends the list.
// Returns where the list ends: end where every box fits.
template <typename F>
const uint8_t* forEachBox(const uint8_t* p, const uint8_t* end, F f)
{
    while (end - p >= 8)
    {
        const uint32_t len = be32(p);
        if (len < 8 || len > static_cast<uint32_t>(end - p))
            break;
        f(be32(p + 4), p, p + 8, p + len);
        p += len;
    }
    return p;
}

enum class CueBox
{
    Whole,   // its boxes fill it
    Stray,   // bytes after its boxes form no box: they are skipped, the cue kept
    Broken,  // what it holds cannot be told: left out
};

// The boxes in a cue box (vttc), from its body to its end: f(type, body, end) for each box that fits. Bytes after them
// that form no box are skipped (Stray) where its text box (payl) is in it, whole, and they are not the start of a
// text, identifier or settings box (payl, iden, sttg) that runs past the end, which would be a box cut off; else the
// cue box is Broken. Reads only from body to end.
template <typename F>
CueBox walkCueBox(const uint8_t* body, const uint8_t* end, F f)
{
    bool text = false;
    const uint8_t* stop =
        forEachBox(body, end,
                   [&text, &f](const uint32_t type, const uint8_t*, const uint8_t* b, const uint8_t* e)
                   {
                       text = text || type == BOX_PAYL;
                       f(type, b, e);
                   });
    if (stop == end)
        return CueBox::Whole;
    if (!text)
        return CueBox::Broken;
    if (end - stop >= 8)
        if (const uint32_t type = be32(stop + 4); type == BOX_PAYL || type == BOX_IDEN || type == BOX_STTG)
            return CueBox::Broken;
    return CueBox::Stray;
}

void trimLineEnds(std::string& s)
{
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
}

// The text with its line ends as \n, and without blank lines: a blank line ends a cue or a comment in a WebVTT file,
// so one inside the text of a box would cut the cue in two there
std::string withoutBlankLines(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i)
    {
        char c = s[i];
        if (c == '\r')
        {
            if (i + 1 < s.size() && s[i + 1] == '\n')
                ++i;
            c = '\n';
        }
        if (c == '\n' && (out.empty() || out.back() == '\n'))
            continue;
        out += c;
    }
    return out;
}

// The text with each "-->" written "--&gt;": WebVTT allows "-->" in no line of a cue or a comment but the line of the
// cue's times, and a line with it is read as the times of a new cue. The text of a cue shows "--&gt;" as "-->".
std::string withoutArrows(std::string s)
{
    for (size_t at = s.find("-->"); at != std::string::npos; at = s.find("-->", at + 6)) s.replace(at, 3, "--&gt;");
    return s;
}

// The text on one line, each line end a space: the identifier and the settings of a cue are a line each in a WebVTT
// file and in the block that keeps them
std::string onOneLine(const std::string& s)
{
    std::string out = withoutBlankLines(s);
    trimLineEnds(out);
    for (char& c : out)
        if (c == '\n')
            c = ' ';
    return out;
}

void put(std::string& out, const uint64_t v, const int bytes)
{
    for (int i = bytes - 1; i >= 0; --i) out += static_cast<char>(v >> (8 * i) & 0xFF);
}

// An EBML element: its ID, its size in the fewest bytes that hold it, its body
void putElement(std::string& out, const uint32_t id, const std::string& body)
{
    for (int i = id > 0xFFFFFF ? 3 : id > 0xFFFF ? 2 : id > 0xFF ? 1 : 0; i >= 0; --i)
        out += static_cast<char>(id >> (8 * i) & 0xFF);
    const uint64_t size = body.size();
    int len = 1;
    while (len < 8 && size >= (uint64_t{1} << (7 * len)) - 1) ++len;
    put(out, size | uint64_t{1} << (7 * len), len);
    out += body;
}

std::string clock(const int64_t ms)
{
    char text[32];
    snprintf(text, sizeof text, "%02lld:%02lld:%02lld.%03lld", static_cast<long long>(ms / 3600000),
             static_cast<long long>(ms / 60000 % 60), static_cast<long long>(ms / 1000 % 60),
             static_cast<long long>(ms % 1000));
    return text;
}
}  // namespace

std::string WvttCueMerger::relativeCueTimes(const std::string& text, const int64_t startMs, const int64_t endMs,
                                            bool* shown)
{
    std::string out;
    std::string rest;            // the text but its timestamps
    int64_t lastKept = startMs;  // the time the next timestamp must be later than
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
        rest.append(text, i, lt - i);
        // [h:]m:s.ttt: two or three numbers of 1 to 9 digits each, split by colons, a point and three digits (the
        // minutes and seconds are not held to two digits or to below 60)
        const std::string inner = text.substr(lt + 1, gt - lt - 1);
        std::vector<int64_t> parts;
        bool ok = inner.size() > 4 && inner[inner.size() - 4] == '.';
        if (ok)
        {
            size_t pos = 0;
            const std::string hms = inner.substr(0, inner.size() - 4);
            while (ok && parts.size() < 3)
            {
                const size_t colon = hms.find(':', pos);
                const std::string part = hms.substr(pos, colon == std::string::npos ? std::string::npos : colon - pos);
                ok = !part.empty() && part.size() <= 9 && part.find_first_not_of("0123456789") == std::string::npos;
                if (ok)
                    parts.push_back(std::stoll(part));
                if (colon == std::string::npos)
                    break;
                pos = colon + 1;
                ok = ok && parts.size() < 3;
            }
            const std::string frac = inner.substr(inner.size() - 3);
            ok = ok && (parts.size() == 2 || parts.size() == 3) &&
                 frac.find_first_not_of("0123456789") == std::string::npos;
            if (ok)
            {
                const int64_t h = parts.size() == 3 ? parts[0] : 0;
                const int64_t m = parts[parts.size() - 2];
                const int64_t s = parts.back();
                const int64_t at = ((h * 60 + m) * 60 + s) * 1000 + std::stoll(frac);
                ok = at <= LATEST_SUBTITLE_MS;  // a later time is no time a cue can have
                if (ok && (at <= lastKept || at >= endMs))
                {
                    i = gt + 1;  // not inside the cue, or not after the one before: taken out
                    continue;
                }
                if (ok)
                {
                    lastKept = at;
                    out += '<' + clock(at - startMs) + '>';
                }
            }
        }
        if (!ok)
        {
            out.append(text, lt, gt - lt + 1);
            rest.append(text, lt, gt - lt + 1);
        }
        i = gt + 1;
    }
    if (i < text.size())
    {
        out.append(text, i, std::string::npos);
        rest.append(text, i, std::string::npos);
    }
    if (shown)
    {
        trimLineEnds(rest);
        *shown = !rest.empty();
    }
    return out;
}

std::vector<std::string> WvttCueMerger::validHeader(std::string& header)
{
    std::vector<std::string> faults;
    if (header.empty())
        return faults;
    // The first line, after a byte order mark: a header that does not start with WEBVTT is no WebVTT to a reader,
    // which then takes no cue from the file. The line is written before what the box holds, so nothing of it is lost:
    // its first line becomes a line of the header, which a reader passes over.
    const size_t bom = header.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    const size_t firstEnd = (std::min)(header.find_first_of("\r\n", bom), header.size());
    const std::string first = header.substr(bom, firstEnd - bom);
    if (first.compare(0, 6, "WEBVTT") != 0 || (first.size() > 6 && first[6] != ' ' && first[6] != '\t'))
    {
        header.insert(bom, "WEBVTT\n");
        faults.emplace_back(
            "its WebVTT header does not start with WEBVTT, which a reader needs to take it as WebVTT. The line WEBVTT "
            "is written before it.");
    }
    // The lines (a line end is CR, LF or CR LF), each as where it starts, where its text ends and where its line end
    // ends
    struct Line
    {
        size_t from;
        size_t to;
        size_t next;
    };
    std::vector<Line> lines;
    for (size_t at = 0; at < header.size();)
    {
        const size_t to = (std::min)(header.find_first_of("\r\n", at), header.size());
        size_t next = to;
        if (next < header.size())
            next += header.compare(next, 2, "\r\n") == 0 ? 2 : 1;
        lines.push_back({at, to, next});
        at = next;
    }
    const auto blank = [&lines](const size_t i) { return lines[i].from == lines[i].to; };
    // A line with "-->" after the first is the times of a cue to a reader. As the first or second line of a block
    // after the first, it makes a cue of the block (the line before it its identifier, the lines after it its text);
    // in the first block, a cue of that line and those after it. Such a cue is left out with the blank lines before
    // it. As the third or a later line of a block after the first (a STYLE, REGION or NOTE block), it ends the block
    // to a reader, and it and the lines after it form a cue: the lines before it are kept as the block, it and the
    // lines after it up to the next blank line are left out (the whole block was left out).
    std::vector<bool> drop(lines.size(), false);
    bool arrows = false;
    for (size_t i = 1, start = 0; i < lines.size(); ++i)
    {
        if (blank(i))
        {
            start = i + 1;  // the next block starts after it
            continue;
        }
        if (std::string_view(header).substr(lines[i].from, lines[i].to - lines[i].from).find("-->") ==
            std::string_view::npos)
            continue;
        arrows = true;
        if (start != 0 && i - start >= 2)
        {
            size_t to = i;
            while (to < lines.size() && !blank(to)) drop[to++] = true;
            i = to - 1;  // on at the blank line after the block
            continue;
        }
        size_t from = start == 0 ? i : start;
        while (from > 0 && blank(from - 1)) --from;
        size_t to = i;
        while (to < lines.size() && !blank(to)) ++to;
        for (size_t k = from; k < to; ++k) drop[k] = true;
        i = to - 1;  // on at the blank line after the block
    }
    if (arrows)
    {
        std::string kept;
        for (size_t i = 0; i < lines.size(); ++i)
            if (!drop[i])
                kept.append(header, lines[i].from, lines[i].next - lines[i].from);
        header.swap(kept);
        faults.emplace_back(
            "its WebVTT header holds \"-->\", which a reader takes for the times of a subtitle that the track does "
            "not have. Where it starts a cue (the first or second line of a block, or in the first block), the cue is "
            "left out (the block, or in the first block the lines from it on); elsewhere that line and the lines after "
            "it in its block.");
    }
    // without line ends at its end, as the header is taken from its box (MovDemuxer::wvttCopySource)
    if (!faults.empty())
        while (!header.empty() && (header.back() == '\n' || header.back() == '\r')) header.pop_back();
    return faults;
}

std::string WvttCueMerger::when(const int64_t trackMs, const int64_t shiftMs, const int64_t fromMs)
{
    const int64_t outMs = (std::max)(trackMs + shiftMs, fromMs);
    std::string s = floatToTime(static_cast<double>(outMs - fromMs) / 1000.0, ',') + " of the file";
    if (fromMs != 0)
        s += " (" + floatToTime(static_cast<double>(outMs) / 1000.0, ',') + " in the output)";
    return s;
}

void WvttCueMerger::setPlace(const int64_t shiftMs, const int64_t fromMs)
{
    m_shiftMs = shiftMs;
    m_fromMs = fromMs;
}

bool WvttCueMerger::firstBrokenTold(const std::string& track, const int64_t fromMs, const bool count)
{
    static std::mutex mutex;
    static std::set<std::tuple<std::string, int64_t, bool>> told;
    if (traceWarnings::silent)
        return false;
    const std::lock_guard lock(mutex);
    return told.emplace(track, fromMs, count).second;
}

size_t WvttCueMerger::brokenBoxes(const uint8_t* data, const uint8_t* end)
{
    size_t n = 0;
    const uint8_t* rest =
        forEachBox(data, end,
                   [&n](const uint32_t type, const uint8_t*, const uint8_t* body, const uint8_t* boxEnd)
                   {
                       if (type == BOX_VTTC &&
                           walkCueBox(body, boxEnd, [](uint32_t, const uint8_t*, const uint8_t*) {}) == CueBox::Broken)
                           ++n;
                   });
    return n + (rest != end ? 1 : 0);
}

std::string WvttCueMerger::brokenBoxWarning(const std::string& track, const int64_t outMs, const int64_t fromMs)
{
    return "Warning: " + track + ": the sample at " + when(outMs, 0, fromMs) +
           " holds a broken box (a cue box whose boxes do not fit in it, or a box cut off at the end of the sample). "
           "What cannot be read of it is left out; the whole boxes of the sample, and any subtitle in them, are kept.";
}

std::string WvttCueMerger::brokenCountWarning(const std::string& track, const size_t boxes)
{
    return "Warning: " + track + ": " + std::to_string(boxes) +
           " broken boxes in all; what cannot be read of them was left out.";
}

std::string WvttCueMerger::lateCueWarning(const std::string& track, const int64_t outMs, const Bounds& bounds)
{
    return "Warning: " + track + ": the subtitle at " +
           floatToTime(static_cast<double>(outMs - bounds.fromMs) / 1000.0, ',') + " of the file (" +
           floatToTime(static_cast<double>(outMs) / 1000.0, ',') +
           " in the output) starts at or after the point where " + bounds.untilWhat +
           ", which is where the next file of the join plays. It is left out, and so is any later one of the file.";
}

WvttCueMerger::WvttCueMerger(const bool webm, std::string track, const int64_t mediaMs)
    : m_webm(webm), m_track(std::move(track)), m_mediaMs(mediaMs)
{
}

bool WvttCueMerger::CueCount::add(const uint8_t* data, const uint8_t* end, const int64_t startMs, const int64_t endMs)
{
    // Each cue box that is not broken, as addSample takes them (walkCueBox: a broken one is no cue). A sample with more
    // of them than maxCues makes the cues more than that: each box of it is a cue, going on or starting.
    std::vector<size_t> boxes;
    forEachBox(data, end,
               [&boxes](const uint32_t type, const uint8_t* box, const uint8_t* body, const uint8_t* boxEnd)
               {
                   if (type != BOX_VTTC || boxes.size() > maxCues ||
                       walkCueBox(body, boxEnd, [](uint32_t, const uint8_t*, const uint8_t*) {}) == CueBox::Broken)
                       return;
                   boxes.push_back(std::hash<std::string_view>{}(
                       std::string_view(reinterpret_cast<const char*>(box), static_cast<size_t>(boxEnd - box))));
               });
    if (boxes.size() > maxCues)
        return false;
    std::sort(boxes.begin(), boxes.end());
    size_t goingOn = 0;  // the boxes that come again from the last sample, each taken once
    if (m_lastEndMs == startMs)
        for (size_t i = 0, j = 0; i < boxes.size() && j < m_last.size();)
        {
            if (boxes[i] < m_last[j])
                ++i;
            else if (m_last[j] < boxes[i])
                ++j;
            else
            {
                ++goingOn;
                ++i;
                ++j;
            }
        }
    const size_t starting = boxes.size() - goingOn;
    if (starting > maxCues - m_cues)
        return false;
    m_cues += starting;
    m_last.swap(boxes);
    m_lastEndMs = endMs;
    return true;
}

bool WvttCueMerger::addSample(const uint8_t* data, const uint8_t* end, const uint64_t sample, const int64_t startMs,
                              const int64_t endMs)
{
    if (!m_count.add(data, end, startMs, endMs))
        return false;
    const auto addComment = [](std::string& to, const std::string& comment)
    {
        if (!comment.empty())
            to += (to.empty() ? "" : "\n\n") + comment;
    };
    std::vector<Cue> found;          // each with the comments after the cue box before it (or the sample's start)
    std::vector<std::string> boxes;  // the whole box of each
    std::vector<size_t> stray;       // the bytes skipped at the end of each cue box (CueBox::Stray)
    std::string comments;            // the comments after the last cue box found
    bool badComments = false;        // one of them held bytes that are not valid UTF-8
    forEachBox(data, end,
               [&](const uint32_t type, const uint8_t* box, const uint8_t* body, const uint8_t* boxEnd)
               {
                   if (type == BOX_VTTA)
                   {
                       std::string comment(reinterpret_cast<const char*>(body), static_cast<size_t>(boxEnd - body));
                       comment = withoutArrows(withoutBlankLines(comment));
                       trimLineEnds(comment);
                       badComments = UtfConverter::makeValidUtf8(comment) || badComments;
                       addComment(comments, comment);
                   }
                   if (type != BOX_VTTC)
                       return;
                   Cue cue;
                   const uint8_t* last = body;  // where the last box in it that fits ends
                   const CueBox kind = walkCueBox(
                       body, boxEnd,
                       [&cue, &last](const uint32_t inner, const uint8_t* b, const uint8_t* e)
                       {
                           const std::string text(reinterpret_cast<const char*>(b), static_cast<size_t>(e - b));
                           if (inner == BOX_PAYL)
                               cue.payload = text;
                           else if (inner == BOX_IDEN)
                               cue.identifier = text;
                           else if (inner == BOX_STTG)
                               cue.settings = text;
                           last = e;
                       });
                   // A broken cue box: what it holds cannot be told, and an empty cue would be shown in its place.
                   // The comments before it wait for the next cue.
                   if (kind == CueBox::Broken)
                   {
                       if (m_brokenBoxes++ == 0 && firstBrokenTold(m_track, m_fromMs, false))
                           LTRACE(LT_WARN, 2, brokenBoxWarning(m_track, startMs + m_shiftMs, m_fromMs));
                       return;
                   }
                   cue.identifier = onOneLine(cue.identifier);
                   cue.settings = onOneLine(cue.settings);
                   cue.payload = withoutArrows(withoutBlankLines(cue.payload));
                   cue.comments.swap(comments);
                   cue.badComments = badComments;
                   badComments = false;
                   found.push_back(std::move(cue));
                   boxes.emplace_back(reinterpret_cast<const char*>(box), static_cast<size_t>(boxEnd - box));
                   stray.push_back(kind == CueBox::Stray ? static_cast<size_t>(boxEnd - last) : 0);
               });
    // A box that does not fit in what is left of its sample (a cue box, an empty-cue box or a stub shorter than a box
    // header) ends the boxes of the sample: what it holds cannot be told, so it is left out as a broken one is, with a
    // warning (it was left out without a word). The whole boxes before it are kept.
    if (forEachBox(data, end, [](uint32_t, const uint8_t*, const uint8_t*, const uint8_t*) {}) != end &&
        m_brokenBoxes++ == 0 && firstBrokenTold(m_track, m_fromMs, false))
        LTRACE(LT_WARN, 2, brokenBoxWarning(m_track, startMs + m_shiftMs, m_fromMs));
    // A cue open up to where this sample starts goes on if the sample has its box again, the first of the equal boxes
    // not yet taken by a cue that started before it; any other ends. The boxes are looked up by their bytes.
    std::vector<bool> taken(found.size(), false);
    std::vector<size_t> open;
    std::vector<std::string> openBoxes;
    if (!m_open.empty() && m_lastEndMs == startMs && !found.empty())
    {
        struct Equal
        {
            std::vector<size_t> at;  // the boxes with these bytes, in their order in the sample
            size_t used = 0;         // how many of them are taken
        };
        std::unordered_map<std::string_view, Equal> byBytes;
        for (size_t i = 0; i < boxes.size(); ++i) byBytes[boxes[i]].at.push_back(i);
        for (size_t k = 0; k < m_open.size(); ++k)
        {
            const auto it = byBytes.find(m_openBoxes[k]);
            if (it == byBytes.end() || it->second.used == it->second.at.size())
                continue;
            taken[it->second.at[it->second.used++]] = true;
            m_cues[m_open[k]].endMs = endMs;
            open.push_back(m_open[k]);
            openBoxes.push_back(std::move(m_openBoxes[k]));
        }
    }
    // The comments waiting go with the first cue with text that starts after them, in the order of the boxes; a cue
    // that goes on was written before them, and one with no text is left out (writeRecord)
    std::string waiting = std::move(m_comments);
    bool waitingBad = m_badComments;
    for (size_t i = 0; i < found.size(); ++i)
    {
        Cue& cue = found[i];
        addComment(waiting, cue.comments);
        waitingBad = waitingBad || cue.badComments;
        cue.comments.clear();
        cue.badComments = false;
        if (taken[i])
            continue;
        // Bytes that are not valid UTF-8 are written as U+FFFD (said when the cue is written, writeRecord), as the SRT
        // reader writes them: Matroska text tracks and WebVTT files are UTF-8
        cue.badText = UtfConverter::makeValidUtf8(cue.payload);
        cue.badIdentifier = UtfConverter::makeValidUtf8(cue.identifier);
        cue.badSettings = UtfConverter::makeValidUtf8(cue.settings);
        relativeCueTimes(cue.payload, 0, 0, &cue.shown);
        if (cue.shown)
        {
            cue.comments.swap(waiting);
            cue.badComments = waitingBad;
            waitingBad = false;
        }
        if (stray[i] > 0 && m_strayCues++ == 0)
            LTRACE(LT_WARN, 2,
                   "Warning: " << m_track << ": the cue box of the subtitle at " << when(startMs, m_shiftMs, m_fromMs)
                               << " has " << stray[i] << (stray[i] == 1 ? " byte" : " bytes")
                               << " after its boxes that form no box. They are skipped.");
        // an identifier has no other form for "-->" (withoutArrows): it is left out
        if (cue.identifier.find("-->") != std::string::npos)
        {
            if (m_arrowCues++ == 0)
                LTRACE(LT_WARN, 2,
                       "Warning: " << m_track << ": the identifier of the subtitle at "
                                   << when(startMs, m_shiftMs, m_fromMs)
                                   << " holds \"-->\", which WebVTT does not allow in an identifier. It is left "
                                      "out.");
            cue.identifier.clear();
            cue.badIdentifier = false;
        }
        cue.startMs = startMs;
        cue.endMs = endMs;
        cue.sample = sample;
        m_cues.push_back(std::move(cue));
        open.push_back(m_cues.size() - 1);
        openBoxes.push_back(std::move(boxes[i]));
    }
    addComment(waiting, comments);
    m_comments = std::move(waiting);
    m_badComments = waitingBad || badComments;
    m_open.swap(open);
    m_openBoxes.swap(openBoxes);
    m_lastEndMs = endMs;
    return true;
}

void WvttCueMerger::closeAll()
{
    m_open.clear();
    m_openBoxes.clear();
}

std::string WvttCueMerger::records(const uint64_t samples, const int64_t shiftMs, size_t& next, const Bounds& bounds)
{
    std::string out;
    next = m_next;
    for (; next < m_cues.size() && m_cues[next].sample < samples; ++next)
        writeRecord(m_cues[next], shiftMs, bounds, next >= m_met, out);
    m_met = (std::max)(m_met, next);
    return out;
}

void WvttCueMerger::handedOn(const size_t next)
{
    m_next = next;
    if (m_next < m_cues.size() || m_countsSaid)
        return;
    m_countsSaid = true;
    const auto say = [this](const size_t n, const char* before, const char* after)
    {
        if (n > 1)
            LTRACE(LT_WARN, 2, "Warning: " << m_track << ": " << before << n << after);
    };
    if (m_brokenBoxes > 1 && firstBrokenTold(m_track, m_fromMs, true))
        LTRACE(LT_WARN, 2, brokenCountWarning(m_track, m_brokenBoxes));
    say(m_strayCues, "", " subtitles in all had bytes in their cue box that form no box, which were skipped.");
    say(m_arrowCues, "the identifiers of ", " subtitles in all held \"-->\" and were left out.");
    say(m_textlessCues, "", " subtitles in all have no text and were left out.");
    say(m_pastClockCues, "", " subtitles in all end later than the internal clock goes and were left out.");
    say(m_lateCues, "",
        " subtitles in all start at or after the point where the next file of the join plays and were left out.");
    say(m_lengthlessCues, "", " subtitles in all have no length and were left out.");
    say(m_badUtf8Cues, "", " subtitles in all held bytes that are not valid UTF-8.");
}

// "MKCP", the time and the duration (8 bytes each, big endian, internal clock), a key point (1 byte), the
// BlockAdditions body (4 byte length, then the bytes), and the block (4 byte length, then the bytes)
void WvttCueMerger::writeRecord(const Cue& cue, const int64_t shiftMs, const Bounds& bounds, const bool count,
                                std::string& out)
{
    // A cue wholly before the start of its file (cut away by its edit list) is left out. One that starts where the file
    // starts is not: if it ends there too, it is one that ends when it starts, said as such below (as for a cue of SRT
    // text, renderChunk).
    if (cue.startMs + shiftMs < bounds.fromMs && cue.endMs + shiftMs <= bounds.fromMs)
        return;
    // A cue with no text, or timestamps alone, shows nothing: written, it would be an empty block, or a cue in a .vtt
    // file that shows nothing
    if (!cue.shown)
    {
        if (count && m_textlessCues++ == 0)
            LTRACE(LT_WARN, 2,
                   "Warning: " << m_track << ": the subtitle at " << when(cue.startMs, shiftMs, bounds.fromMs)
                               << " has no text. It is left out.");
        return;
    }
    // A time past LATEST_SUBTITLE_MS runs over the internal clock: written, it would come out as another time
    if (cue.endMs + shiftMs > LATEST_SUBTITLE_MS)
    {
        if (count && m_pastClockCues++ == 0)
            LTRACE(LT_WARN, 2,
                   "Warning: " << m_track << ": a subtitle ends more than " << LATEST_SUBTITLE_MS / 3600000
                               << " hours after the start, later than the internal clock goes. It is left out.");
        return;
    }
    // where the block starts and ends in the output: at the start of its file where the edit list cuts into the cue,
    // and where the next file of a join plays if the cue runs over it
    const int64_t start = (std::max)(cue.startMs + shiftMs, bounds.fromMs);
    // A file of a join whose pictures (or sound) end before its subtitles do: a subtitle that starts where the next
    // file plays would come after the first subtitles of that file, out of the order of their starts
    if (bounds.untilMs >= 0 && start >= bounds.untilMs)
    {
        if (count && m_lateCues++ == 0)
            LTRACE(LT_WARN, 2, lateCueWarning(m_track, start, bounds));
        return;
    }
    // A cue that ends when it starts is never on screen. Written without a duration it would mean the opposite, shown
    // until the next one, so it is left out.
    if (cue.endMs <= cue.startMs)
    {
        if (count && m_lengthlessCues++ == 0)
            LTRACE(LT_WARN, 2,
                   "Warning: " << m_track << ": the subtitle at " << when(cue.startMs, shiftMs, bounds.fromMs)
                               << " ends when it starts or earlier. It is never shown, so it is left out.");
        return;
    }
    const int64_t end = bounds.untilMs >= 0 ? (std::min)(cue.endMs + shiftMs, bounds.untilMs) : cue.endMs + shiftMs;
    // the timestamps in the text count from where the block starts; only those inside the part of the cue kept (all
    // of it where it is not cut at either end), each later than the one before, stay
    std::string text = relativeCueTimes(cue.payload, start - shiftMs + m_mediaMs, end - shiftMs + m_mediaMs);
    trimLineEnds(text);
    // the parts written with U+FFFD for bytes that are not valid UTF-8 (the comments are not written in WebM)
    std::vector<const char*> bad;
    if (cue.badText)
        bad.push_back("its text");
    if (cue.badIdentifier)
        bad.push_back("its identifier");
    if (cue.badSettings)
        bad.push_back("its settings");
    if (cue.badComments && !m_webm)
        bad.push_back("the comments before it");
    if (!bad.empty() && count && m_badUtf8Cues++ == 0)
    {
        std::string parts;
        for (size_t i = 0; i < bad.size(); ++i)
            parts += std::string(i == 0 ? "" : i + 1 == bad.size() ? " and " : ", ") + bad[i];
        LTRACE(LT_WARN, 2,
               "Warning: " << m_track << ": the subtitle at " << when(cue.startMs, shiftMs, bounds.fromMs)
                           << " holds bytes that are not valid UTF-8 in " << parts
                           << ", written as the replacement character U+FFFD. Save the file as UTF-8 to keep every "
                              "character.");
    }
    std::string additions;
    std::string block;
    if (m_webm)
        block = cue.identifier + "\n" + cue.settings + "\n" + text;
    else
    {
        block = text;
        if (!cue.settings.empty() || !cue.identifier.empty() || !cue.comments.empty())
        {
            std::string extra = cue.settings + "\n" + cue.identifier;
            if (!cue.comments.empty())
                extra += "\n" + cue.comments;
            std::string more;
            putElement(more, 0xEE, std::string(1, '\x01'));  // BlockAddID 1
            putElement(more, 0xA5, extra);                   // BlockAdditional
            putElement(additions, 0xA6, more);               // BlockMore
        }
    }
    out += "MKCP";
    put(out, static_cast<uint64_t>(start * (INTERNAL_PTS_FREQ / 1000)), 8);
    put(out, static_cast<uint64_t>((end - start) * (INTERNAL_PTS_FREQ / 1000)), 8);
    out += '\x01';
    put(out, additions.size(), 4);
    out += additions;
    put(out, block.size(), 4);
    out += block;
}
