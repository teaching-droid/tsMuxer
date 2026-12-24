// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "trueHdParts.h"

#include <fs/systemlog.h>

#include <algorithm>
#include <cmath>
#include <iterator>

#include "ac3Codec.h"

namespace
{
constexpr double TICK = 1e9 / 90000.0;
// How long core frames and units are held back. The sound of a clip runs over the start of the next one by a core frame
// or two, and the core and the units of one time are read within less than this.
constexpr double HOLD = 250e6;
// A gap that is worth a message, and one that two times of the same unit do not make
constexpr double MILLISECOND = 1e6;
// The first time of a file that is further than this from the end of the sound before it can be a damaged one
constexpr double MOST_OFF = 1e9;
// The most bytes of one PES that are held to look for a frame in them
constexpr size_t MOST_HELD = 256 * 1024;
// Two times that differ by no more than what adding them up leaves
constexpr double SAME = 1e3;

double coreLength(const uint8_t* frame)
{
    static constexpr double RATES[4] = {48000.0, 44100.0, 32000.0, 48000.0};
    return 1536e9 / RATES[(frame[5] >> 3) > 10 ? 0 : frame[4] >> 6];
}

bool hasMajorSync(const uint8_t* unit)
{
    return unit[4] == 0xF8 && unit[5] == 0x72 && unit[6] == 0x6F && (unit[7] == 0xBA || unit[7] == 0xBB);
}
}  // namespace

void TrueHdParts::beginFile(const Start& start, const int number)
{
    settleStart(NO_TIME);
    m_start = start;
    m_file = number;
    m_core.started = m_core.ended = m_units.started = m_units.ended = false;
    m_waitSync = false;
    m_fileBegins = true;
    // a pause at the end of the file before is in the place of this one already
    if (start.placed)
        m_core.pause = m_units.pause = 0.0;
    // A unit cut by the end of the file before goes on in this file only where the two are one stream. Handed on with
    // the first bytes of another file, it made one damaged unit of both.
    if (!start.runsOn)
    {
        m_bytes.clear();
        m_pesAhead = m_lost = false;
    }
}

// The next PES of the file tells the place of a first one that lies far off
void TrueHdParts::settleStart(const int64_t due)
{
    if (!m_farOff)
        return;
    m_farOff = false;
    if (due != NO_TIME && std::abs(static_cast<double>(due) * TICK - m_pesDue) > MOST_OFF)
        m_pesDue = static_cast<double>(due) * TICK;
    parse(false);
}

void TrueHdParts::beginPes(const int64_t due)
{
    settleStart(due);
    m_pesAhead = true;
    m_pesAt = m_bytes.size();
    m_pesTimed = due != NO_TIME;
    m_pesDue = m_pesTimed ? static_cast<double>(due) * TICK : 0.0;
    m_farOff = m_fileBegins && m_start.placed && m_pesTimed &&
               std::abs(m_pesDue - (std::max)(m_core.end, m_units.end)) > MOST_OFF;
    m_fileBegins = false;
}

void TrueHdParts::add(const uint8_t* data, const size_t size)
{
    m_bytes.insert(m_bytes.end(), data, data + size);
    if (!m_farOff)
        parse(false);
}

void TrueHdParts::pause(const int64_t ticks)
{
    for (Line* line : {&m_core, &m_units})
        // (the first one of a placed file goes to its own place, which holds the pause)
        if (line->any && (line->started || !m_start.placed))
            line->pause += static_cast<double>(ticks) * TICK;
}

int64_t TrueHdParts::endTicks() const { return std::llround((std::max)(m_core.end, m_units.end) / TICK); }

// The size of the core frame or the unit that begins at this byte of those read: 0 where none does, -1 where they end
// before it can be told
int64_t TrueHdParts::sizeAt(const size_t at, bool& core) const
{
    core = false;
    if (m_bytes.size() < at + TRUEHD_FULL_HEADER_SIZE)
        return -1;
    const uint8_t* const data = m_bytes.data() + at;
    const uint8_t* const end = m_bytes.data() + m_bytes.size();
    if (const int frame = AC3Codec::frameSizeAt(data, end); frame > 0)
    {
        core = true;
        return frame;
    }
    TrueHdHeader header = m_header;
    const int64_t unit = header.walkUnit(data, end, m_header.substreamCount, false);
    // before the first major sync a unit is told by its minor sync and the frame behind it, not by its length alone
    return unit >= 0 ? unit : TrueHdHeader::unitBeforeSync(data, end);
}

// Behind lost data a PES can begin inside a frame. The first byte from this one on, before the end given, from which
// frame follows frame up to one that is known for sure: a unit with a major sync, or a core frame that another one
// follows. The end where there is none.
size_t TrueHdParts::frameAfter(const size_t from, const size_t end) const
{
    std::vector<bool> tried(m_bytes.size() - from);  // places that lead to none, so that each is looked at once
    for (size_t first = from; first < end; ++first)
        for (size_t at = first; at < m_bytes.size() && !tried[at - from];)
        {
            tried[at - from] = true;
            bool core = false;
            const int64_t size = sizeAt(at, core);
            if (size <= 0)
                break;
            const size_t next = at + static_cast<size_t>(size);
            bool nextCore = false;
            if (core ? next == m_bytes.size() || (next < m_bytes.size() && sizeAt(next, nextCore) != 0)
                     : hasMajorSync(m_bytes.data() + at))
                return first;
            at = next;
        }
    return end;
}

// Whether frame follows frame from this byte up to one that is known for sure (frameAfter): 1 where they do, 0 where
// they do not, -1 where the bytes end before it can be told
int TrueHdParts::chainFrom(const size_t from) const
{
    for (size_t at = from; at < m_bytes.size();)
    {
        bool core = false;
        const int64_t size = sizeAt(at, core);
        if (size <= 0)
            return size < 0 ? -1 : 0;
        if (!core && hasMajorSync(m_bytes.data() + at))
            return 1;
        const size_t next = at + static_cast<size_t>(size);
        if (core)
        {
            bool nextCore = false;
            const int64_t behind = next < m_bytes.size() ? sizeAt(next, nextCore) : -1;
            return behind > 0 ? 1 : static_cast<int>(behind);
        }
        at = next;
    }
    return -1;
}

// Parts the bytes read into core frames and units; all: no more bytes follow
void TrueHdParts::parse(const bool all)
{
    size_t at = 0;
    while (at < m_bytes.size())
    {
        if (m_pesAhead && m_pesAt <= at)
        {
            m_pesAhead = m_lost = false;
            if (m_pesTimed)
                m_core.due = m_units.due = m_pesDue;
        }
        if (m_lost)
        {
            // looked for once the whole PES is read
            if (!m_pesAhead && !all && m_bytes.size() - at < MOST_HELD)
                break;
            const size_t end = m_pesAhead ? m_pesAt : m_bytes.size();
            const size_t next = frameAfter(at, end);
            takeDamaged(next - at);
            at = next;
            m_lost = false;
            if (at == end)
                continue;
        }
        bool core = false;
        int64_t size = sizeAt(at, core);
        // ** BEFORE THE FIRST MAJOR SYNC A UNIT IS TOLD BY THE FRAMES BEHIND IT. ** Its minor sync and the one behind
        // it fit by chance in one place of some hundred. Such a unit, taken at a start inside a unit, ended inside
        // another one, and the reader of the track then walked false units for seconds.
        if (size > 0 && !core && m_header.substreamCount == 0 && !hasMajorSync(m_bytes.data() + at))
        {
            const int sure = chainFrom(at);
            if (sure < 0 && !all && m_bytes.size() - at < MOST_HELD)
                break;
            if (sure <= 0)
                size = 0;
        }
        size_t next = at + static_cast<size_t>((std::max)(size, int64_t{0}));
        // It runs into the next PES, as units do that are not packed one to a PES. One whose rest was lost does not:
        // no frame begins where it would end.
        if (size > 0 && m_pesAhead && next > m_pesAt)
        {
            bool nextCore;
            const int64_t behind = sizeAt(next, nextCore);
            if (behind < 0 && !all)
                break;
            if (behind == 0)
                size = 0;
        }
        if (size < 0 || next > m_bytes.size())
        {
            if (!all)
                break;
            // cut off by the end of the track: it would take the bytes of a core frame handed on after it
            if (!m_pesAhead)
            {
                at = m_bytes.size();
                break;
            }
            size = 0;
        }
        if (size > 0)
            takeFrame(core, m_bytes.data() + at, static_cast<size_t>(size));
        else
        {
            m_lost = true;
            takeDamaged(1);
            next = at + 1;
        }
        at = next;
    }
    m_bytes.erase(m_bytes.begin(), m_bytes.begin() + static_cast<std::ptrdiff_t>(at));
    m_pesAt -= (std::min)(m_pesAt, at);
}

void TrueHdParts::takeFrame(const bool core, const uint8_t* data, const size_t size)
{
    Line& line = core ? m_core : m_units;
    const bool majorSync = !core && hasMajorSync(data);
    if (majorSync)
    {
        TrueHdHeader header = m_header;
        if (header.checkUnit(const_cast<uint8_t*>(data), const_cast<uint8_t*>(data) + size))
            m_header = header;
    }
    const double length = core ? coreLength(data)
                          : m_header.sampleRate > 0 && m_header.samplesPerUnit > 0
                              ? m_header.samplesPerUnit * 1e9 / m_header.sampleRate
                              : 1e9 / 1200.0;
    const double due = line.due;
    line.due += length;
    const bool hasEnd = m_start.until != NO_TIME;
    const double last = static_cast<double>(m_start.until) * TICK - length / 2.0;
    if (hasEnd && due >= last && (!line.started || m_start.endsByTimes))
        line.ended = true;
    if (line.ended)
        return;

    double gap = 0.0;
    const bool starts = !line.started && m_start.placed;
    if (starts)
    {
        line.due = due;
        const bool kept = core ? startCore(length, gap) : startUnits(majorSync, length, gap);
        line.due = due + length;
        if (!kept)
            return;
        if (gap >= MILLISECOND && line.any)
            sayGap(core, gap);
    }
    // the reader of the track counts the units in front of the first core frame, for both
    else if (core && !line.any && !m_start.placed)
        line.end = m_units.end;
    gap += line.pause;
    line.pause = 0.0;
    if (m_rawFile && line.any)
        gap = 0.0;
    if (hasEnd && line.end + gap >= last)
    {
        line.ended = true;
        return;
    }
    if (!core && !line.any && m_rawFile && gap > 0.0)
        gap = startCoreWithUnits(line.end + gap) - line.end;

    Piece piece;
    piece.data.assign(data, data + size);
    piece.at = line.end + gap;
    piece.length = length;
    piece.gap = gap;
    piece.placed = gap > 0.0 || starts;
    if (!line.any && !starts && m_start.placed)  // the core frames in front of it were left out (startCoreWithUnits)
    {
        piece.gap = piece.at;
        piece.placed = true;
    }
    line.end = piece.at + length;
    if (!line.any)
        line.first = piece.at;
    line.any = line.started = true;
    m_heldBytes += static_cast<int64_t>(size);
    line.waiting.push_back(std::move(piece));
}

// The first core frame of a file: the one that belongs nearest to where the core ends so far. That can be a frame which
// begins up to its length before the part, as the core before ends up to half a frame early.
bool TrueHdParts::startCore(const double length, double& gap) const
{
    if (m_start.from != NO_TIME && m_core.due + length + SAME < static_cast<double>(m_start.from) * TICK)
        return false;
    const double off = m_core.due - m_core.end;
    if (off < -length / 2.0)
        return false;
    gap = off > length / 2.0 ? off : 0.0;
    return true;
}

// The first unit of a file
bool TrueHdParts::startUnits(const bool majorSync, const double length, double& gap)
{
    const double half = length / 2.0;
    const bool cut = m_start.from != NO_TIME;
    if (cut && m_units.due + half < static_cast<double>(m_start.from) * TICK)
        return false;
    double off = m_units.due - m_units.end;
    if (!majorSync)
    {
        // units of the same stream that both files hold
        if (m_start.runsOn && !m_waitSync && off < -half)
            return false;
        // it goes on from the unit before, as in a stream that was split between two units
        if ((cut && !m_start.runsOn) || std::abs(off) > half + MILLISECOND)
            m_waitSync = true;
        if (m_waitSync)
            return false;
    }
    else if (off < -half)
    {
        if (!cutUnitsBack(m_units.due + half))
        {
            m_waitSync = true;
            return false;
        }
        off = m_units.due - m_units.end;
    }
    // (two times of one stream give no gap where it goes on)
    gap = off > (m_start.runsOn ? half + MILLISECOND : half) ? off : 0.0;
    return true;
}

// Leaves out the last units that wait, so that the units end at this time at the latest; false where those that wait do
// not reach back to it
bool TrueHdParts::cutUnitsBack(const double to)
{
    double end = m_units.end;
    size_t count = 0;
    for (auto piece = m_units.waiting.rbegin(); end > to && piece != m_units.waiting.rend(); ++piece, ++count)
        end = piece->at - piece->gap;
    if (end > to)
        return false;
    for (; count > 0; --count)
    {
        m_heldBytes -= static_cast<int64_t>(m_units.waiting.back().data.size());
        m_units.waiting.pop_back();
    }
    m_units.end = end;
    return true;
}

// A raw file has one start for the core and the units: the core frames in front of the first unit are left out. Returns
// where the file starts.
double TrueHdParts::startCoreWithUnits(const double at)
{
    if (m_core.any && (m_core.waiting.empty() || m_core.waiting.front().at > m_core.first))  // it was handed on
        return m_core.first;
    while (!m_core.waiting.empty() && m_core.waiting.front().at + m_core.waiting.front().length / 2.0 < at)
    {
        m_heldBytes -= static_cast<int64_t>(m_core.waiting.front().data.size());
        m_core.waiting.pop_front();
        m_core.any = false;
    }
    if (!m_core.waiting.empty() && !m_core.any)
    {
        m_core.any = true;
        m_core.first = m_core.waiting.front().at;
        m_core.waiting.front().gap = m_core.first;
        m_core.waiting.front().placed = true;
    }
    return m_core.any ? m_core.first : at;
}

void TrueHdParts::takeDamaged(const size_t size)
{
    // not where nothing of the file is taken yet, or nothing more
    if ((!m_start.placed || m_core.started || m_units.started) && !m_units.ended)
        m_damagedBytes += static_cast<int64_t>(size);
}

void TrueHdParts::handOn(const bool all, const int64_t handed, const std::function<void(const uint8_t*, size_t)>& out)
{
    if (all)
    {
        settleStart(NO_TIME);
        parse(true);
    }
    int64_t byte = handed;
    const double newest = (std::max)(m_core.end, m_units.end);
    for (;;)
    {
        const bool core = !m_core.waiting.empty() &&
                          (m_units.waiting.empty() || m_core.waiting.front().at < m_units.waiting.front().at + SAME);
        Line& line = core ? m_core : m_units;
        if (line.waiting.empty() || (!all && line.waiting.front().at + HOLD > newest))
            return;
        const Piece& piece = line.waiting.front();
        if (piece.placed || !m_rawFile)
        {
            AbstractDemuxer::FramePlace place;
            place.follows = !piece.placed;
            place.atByte = byte;
            place.toNs = std::llround(piece.at);
            place.gapNs = std::llround(piece.gap);
            place.core = core;
            if (piece.placed && piece.at - m_handedEnd >= MILLISECOND)
                place.waitNs = std::llround(piece.at - m_handedEnd);
            m_places.push_back(place);
        }
        m_handedEnd = (std::max)(m_handedEnd, piece.at + piece.length);
        out(piece.data.data(), piece.data.size());
        byte += static_cast<int64_t>(piece.data.size());
        m_heldBytes -= static_cast<int64_t>(piece.data.size());
        line.waiting.pop_front();
    }
}

std::vector<AbstractDemuxer::FramePlace> TrueHdParts::takePlaces()
{
    std::vector<AbstractDemuxer::FramePlace> places;
    places.swap(m_places);
    return places;
}

void TrueHdParts::sayGap(const bool core, const double gap) const
{
    if (!(core ? m_coreKept : m_unitsKept))
        return;
    LTRACE(
        LT_INFO, 2,
        "The " << (core ? "AC-3 core" : "TrueHD") << " of track " << m_pid << " in file " << m_file
               << " of the join starts " << std::llround(gap / 1e6) << " ms after the sound before it ends"
               << (m_rawFile ? ". A demuxed file holds no gap: from there to the next joint it comes that much early."
                             : (core ? ": it starts after a gap, with its picture."
                                     : ": it starts after a gap, with the first unit that can be decoded.")));
}
