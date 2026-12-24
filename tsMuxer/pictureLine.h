// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef PICTURE_LINE_H_
#define PICTURE_LINE_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

// The decoding times of the pictures of a file as the output has them, in 90 kHz ticks.
//
// The video readers count the pictures they are given. A hole in the times stays, but where the clock goes on
// elsewhere, back, or further on than 10 s by the times shown, the next picture follows on from the last one. The times
// are put on one line that does the same. A single time that is damaged moves nothing: the time after it goes on from
// the one before it.
//
// A hole that stays on the line is closed all the same where the demuxer finds one the reader is not told of. That is
// found out later only, and kept beside the line (closeHole, keepHole).
class PictureLine
{
   public:
    // time: the decoding time of the next picture, shown: its time shown; hasDts: the picture has a decoding time of
    // its own; anew: the stream says that its clock goes on elsewhere; read: how much of the source was read. Returns
    // the time on the line.
    int64_t take(const int64_t time, const int64_t shown, const bool hasDts, const bool anew, const int64_t read)
    {
        if (m_parts.empty())
        {
            m_parts.push_back({time, time, 0, read});
            m_first = m_last = m_top = m_rawTop = m_decoded = time;
            m_hasDecoded = hasDts;
            m_shown = m_topShown = m_rawTopShown = shown;
            m_count = 1;
            return time;
        }
        ++m_count;
        m_lastDamaged = false;
        m_rawTop = (std::max)(m_rawTop, time);
        m_rawTopShown = (std::max)(m_rawTopShown, shown);
        const bool jumped = std::llabs(shown - m_shown) > MOST_HOLE;
        m_shown = shown;
        ++m_since;
        const int64_t shift = m_parts.back().shift;
        const int64_t on = time - shift - m_last;
        // (without decoding times the pictures step back by as many as they are reordered by, from the start on)
        static constexpr int64_t START = 16;
        if (!hasDts && on < 0 && m_count <= START)
            m_reordered = true;
        const bool decodes = hasDts || (m_count > START && !m_reordered);
        const int64_t back = decodes ? SECOND * 3 / 10 : SECOND;
        const bool stepsBack = decodes && m_hasDecoded && time - shift < m_decoded;
        const int64_t most = anew && m_step > 0 ? (std::min)(4 * m_step, SECOND) : SECOND;
        const bool goesOn = on >= -back && on <= most && !stepsBack;
        if (m_beforeKnown && !anew && (m_odd || !goesOn))
            if (const int64_t onBefore = time - m_before.shift - m_before.last;
                onBefore >= -back && onBefore <= SECOND &&
                std::llabs(onBefore - 2 * m_step) + m_step / 2 < std::llabs(on - m_step))
            {
                // the last one was damaged
                m_lastDamaged = m_anyDamaged = true;
                if (m_partAdded)
                    m_parts.pop_back();
                while (m_holes.size() > m_before.holes) m_holes.pop_back();
                m_last = m_before.last;
                m_top = m_before.top;
                m_topShown = m_before.topShown;
                m_decoded = m_before.decoded;
                m_since = m_before.since + 2;
                return goOn(time, onBefore, decodes);
            }
        if (goesOn)
            return goOn(time, on, decodes);
        const bool stays = !anew && !jumped && on > 0;
        keepBefore();
        m_odd = true;
        if (!stays)
        {
            const int64_t due = decodes && m_hasDecoded ? m_decoded + m_since * m_step : m_top + m_step;
            m_parts.push_back({time, time, time - due, read});
            m_partAdded = true;
        }
        else
            noteHole(time, on);
        return put(time, decodes);
    }

    // Whether the time taken last told that the one before it was damaged
    [[nodiscard]] bool lastDamaged() const { return m_lastDamaged; }
    // No more pictures come: a last one alone behind a step of more than a second follows on from the one before it, as
    // no hole is told by one time. Returns by how much its time on the line is less.
    int64_t finish()
    {
        if (!m_odd || m_partAdded || !m_beforeKnown || m_step <= 0)
            return 0;
        const int64_t due = m_before.top + m_step;
        const int64_t less = m_last - due;
        Part part = m_parts.back();
        part.first = part.last;
        part.shift += less;
        if (!m_holes.empty())
            m_holes.pop_back();
        m_parts.push_back(part);
        m_last = m_top = due;
        m_topShown = (std::max)(m_before.topShown, m_shown - part.shift);
        m_odd = false;
        return less;
    }

    // How far the last time is moved
    [[nodiscard]] int64_t shift() const { return m_parts.empty() ? 0 : m_parts.back().shift; }
    // The latest time
    [[nodiscard]] int64_t top() const { return m_top; }
    // The clock jumped, or a time was a damaged one
    [[nodiscard]] bool jumps() const { return m_parts.size() > 1 || m_anyDamaged || m_rawTop != m_top; }
    // How much longer the file looks by its times shown as they are read
    [[nodiscard]] int64_t closed() const { return m_rawTopShown - m_topShown; }
    [[nodiscard]] int64_t step() const { return m_step; }
    // The reader is told to go on at the time taken last, also behind a hole
    void keepLast()
    {
        if (!m_holes.empty() && m_holes.back().to == m_last + m_parts.back().shift)
            m_holes.back().closed = 0;
    }
    // The reader is told to go on at the time after the holes between these two times as read
    void keepHole(const int64_t from, const int64_t to)
    {
        for (Hole& hole : m_holes)
            if (hole.from < to && from < hole.to)
            {
                hole.closed = 0;
                hole.kept = true;
            }
    }
    // The hole between these two times as read is closed, by this length. Only one that is that long by itself:
    // pictures of different lengths, as fields and frames, make a stretch longer as well, and the reader counts them as
    // they are. clean: the times around it step evenly; else it is a hole of three pictures at least.
    void closeHole(const int64_t from, const int64_t to, const int64_t length, const bool clean)
    {
        Hole* longest = nullptr;
        for (Hole& hole : m_holes)
            if (hole.from < to && from < hole.to && !hole.kept && (longest == nullptr || hole.length > longest->length))
                longest = &hole;
        if (longest == nullptr || length <= 0)
            return;
        const int64_t more = longest->length - m_step;
        if (more >= length - m_step / 2 && (clean || 2 * more > 5 * m_step))
            longest->closed = (std::max)(longest->closed, (std::min)(length, more));
    }
    // Each hole is closed by what this tells of it instead. missing (from, to): how much
    template <typename Missing>
    void closeHolesBy(const Missing& missing)
    {
        for (Hole& hole : m_holes)
            hole.closed = (std::max)((std::min)(missing(hole.from, hole.to), hole.length - m_step), int64_t{0});
    }
    // How much of the holes is closed: of all, and of those before a time of another track (see place)
    [[nodiscard]] int64_t closedHoles() const
    {
        int64_t sum = 0;
        for (const Hole& hole : m_holes) sum += hole.closed;
        return sum;
    }
    template <typename Distance>
    [[nodiscard]] int64_t closedHoles(const int64_t time, const int64_t read, const Distance& distance) const
    {
        int64_t sum = 0;
        if (m_holes.empty())
            return sum;
        const size_t part = partOf(time, read, distance);
        for (const Hole& hole : m_holes)
            if (hole.part < part || (hole.part == part && distance(time, hole.from) > hole.length / 2))
                sum += hole.closed;
        return sum;
    }
    // The clock went on elsewhere right after the first picture: its time is a damaged one
    [[nodiscard]] bool firstDamaged() const { return m_parts.size() > 1 && m_parts[1].read == m_parts[0].read + 1; }
    // From the first picture to the end of the last one; -1: no picture
    [[nodiscard]] int64_t length() const
    {
        if (m_parts.empty())
            return -1;
        // (the step was not known yet where the second picture followed on from a damaged first one)
        return m_top - m_first + (firstDamaged() ? 2 : 1) * m_step;
    }

    // The time of another track of the file on the line. read: how much of the source was read when it came. distance
    // (a - b, across a wrap of the clock): of two times.
    template <typename Distance>
    [[nodiscard]] int64_t place(const int64_t time, const int64_t read, const Distance& distance) const
    {
        if (m_parts.size() < 2)
            return time;
        return time - m_parts[partOf(time, read, distance)].shift;
    }

   private:
    static constexpr int64_t SECOND = 90000;
    static constexpr int64_t MOST_HOLE = 10 * SECOND;

    // The pictures from one jump to the next, by their times as they are read
    struct Part
    {
        int64_t first;
        int64_t last;
        int64_t shift;
        int64_t read;  // where the first one was read
    };

    // A step longer than one picture, by the times as they are read
    struct Hole
    {
        int64_t from;
        int64_t to;
        int64_t length;
        size_t part;
        int64_t closed;
        bool kept = false;  // see keepHole
    };

    // Not in a stream without decoding times: those shown step by more than one picture without a hole.
    void noteHole(const int64_t time, const int64_t on)
    {
        static constexpr size_t MOST_HOLES = 4096;
        // (one nearly as long as the longest one looked for is not found, and the reader counts on over it)
        const bool closed = on > MOST_HOLE - SECOND && m_step > 0 && 2 * on > 7 * m_step;
        if (m_hasDecoded && m_holes.size() < MOST_HOLES)
            m_holes.push_back({time - on, time, on, m_parts.size() - 1, closed ? on - m_step : 0});
    }
    // The step of the pictures is the shortest one that at least every tenth has: a single time can lie a tick after
    // the one before it.
    void noteStep(const int64_t on)
    {
        static constexpr size_t MOST_STEPS = 64;
        ++m_stepped;
        const auto same = std::find_if(m_steps.begin(), m_steps.end(), [on](const auto& s) { return s.first == on; });
        if (same != m_steps.end())
            ++same->second;
        else if (m_steps.size() < MOST_STEPS)
            m_steps.emplace_back(on, 1);
        int64_t shortest = 0;
        for (const auto& [step, count] : m_steps)
            if (10 * count >= m_stepped && (shortest == 0 || step < shortest))
                shortest = step;
        if (shortest > 0)
            m_step = shortest;
    }
    int64_t goOn(const int64_t time, const int64_t on, const bool hasDts)
    {
        keepBefore();
        if (m_step > 0 && 2 * on > 3 * m_step)
            noteHole(time, on);
        if (on > 0)
            noteStep(on);
        return put(time, hasDts);
    }
    int64_t put(const int64_t time, const bool hasDts)
    {
        Part& part = m_parts.back();
        part.last = (std::max)(part.last, time);
        m_last = time - part.shift;
        m_top = (std::max)(m_top, m_last);
        m_topShown = (std::max)(m_topShown, m_shown - part.shift);
        if (hasDts)
        {
            m_decoded = m_last;
            m_hasDecoded = true;
            m_since = 0;
        }
        return m_last;
    }
    void keepBefore()
    {
        m_before = {m_last, m_top, m_parts.back().shift, m_decoded, m_since - 1, m_topShown, m_holes.size()};
        m_beforeKnown = true;
        m_partAdded = m_odd = false;
    }

    template <typename Distance>
    [[nodiscard]] static int64_t away(const Part& part, const int64_t time, const Distance& distance)
    {
        return (std::max)({distance(part.first, time), distance(time, part.last), int64_t{0}});
    }
    // The part being read then, or one beside it where the time is far from that part and nearer to the other: the
    // tracks do not lie side by side in a file, and one can be past a jump before the other
    template <typename Distance>
    [[nodiscard]] size_t partOf(const int64_t time, const int64_t read, const Distance& distance) const
    {
        size_t at = 0;
        while (at + 1 < m_parts.size() && m_parts[at + 1].read <= read) ++at;
        size_t best = at;
        int64_t least = away(m_parts[at], time, distance);
        if (least <= SECOND)
            return at;
        for (const size_t beside : {at + 1, at - 1})
            if (beside < m_parts.size())
                if (const int64_t d = away(m_parts[beside], time, distance); d < least)
                {
                    best = beside;
                    least = d;
                }
        return least > MOST_HOLE ? at : best;
    }

    std::vector<Part> m_parts;
    int64_t m_first = 0;
    int64_t m_last = 0;         // the last time on the line,
    int64_t m_top = 0;          // the latest one,
    int64_t m_rawTop = 0;       // and the latest one as read
    int64_t m_step = 0;         // the usual step (noteStep)
    int64_t m_shown = 0;        // the last time shown, as read,
    int64_t m_topShown = 0;     // the latest one on the line,
    int64_t m_rawTopShown = 0;  // and the latest one as read
    int64_t m_decoded = 0;      // the last time on the line that a picture gave as its decoding time,
    int64_t m_since = 0;        // and how many pictures came after it
    bool m_hasDecoded = false;
    int64_t m_count = 0;       // the pictures
    bool m_reordered = false;  // times without decoding times step back
    std::vector<Hole> m_holes;
    std::vector<std::pair<int64_t, int64_t>> m_steps;  // the steps read, how often each came,
    int64_t m_stepped = 0;                             // and how many there were
    // before the last time came
    struct Before
    {
        int64_t last;
        int64_t top;
        int64_t shift;
        int64_t decoded;
        int64_t since;
        int64_t topShown;
        size_t holes;
    };
    Before m_before{};
    bool m_beforeKnown = false;
    bool m_lastDamaged = false;
    bool m_anyDamaged = false;
    bool m_partAdded = false;  // the last time began a part,
    bool m_odd = false;        // or lay far off
};

#endif  // PICTURE_LINE_H_
