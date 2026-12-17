// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef PICTURE_HOLES_H_
#define PICTURE_HOLES_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <set>
#include <vector>

// ** A HOLE IN THE SOURCE'S OWN PICTURE TIMES. ** A video reader counts its pictures at one rate. Where a recorder
// left out pictures, as a camera that cannot keep up does, the times of the source step on by two or more frames once
// while no data is lost: counted on, every picture after it came early against the sound by what was left out, to
// the end. A container demuxer hands each picture's time to this in the order of decoding; it settles the times into
// the order of showing through a window, and finds where they step evenly, then once by a whole number of frames, then
// evenly again at the same step. Such a clean hole is handed back with the pictures around it, and the reader goes on
// at the time of the source from the first picture after it (MPEGStreamReader::addTimeJump, LOSS_MARK_CLEAN).
//
// A stretch whose times do not step evenly, between two even runs at the same step, where the times after it stand
// off by half a frame or more from where the count of its pictures puts them, is handed back as uneven: a hole too
// close to the start or to another one, a run of short pictures, or a longer hole of several steps. The reader only
// says how far it stands from the source after it (LOSS_MARK_UNEVEN). A time that is damaged once and comes back
// stands off by nothing, and is no hole; a change of the rate, a pulldown cadence or fields never step evenly at one
// step on both sides, and are none either.
//
// Picture: a type with an int64_t pts (the time, in any unit, the same for all), copied into the result; where the
// container gives them, also an int64_t dts (the time of decoding, in the same unit).
template <typename Picture>
class PictureHoles
{
   public:
    struct Found
    {
        bool clean = false;
        int64_t from = 0;  // the last time shown before it, and the first one after it
        int64_t to = 0;
        int64_t step = 0;             // the step of the times around it
        std::vector<Picture> before;  // up to four pictures before it, in decoding order
        std::vector<Picture> after;   // the first picture in decoding order shown after it, and those after it
    };

    // window: how many pictures a picture is shown before at most (the reorder depth the times are settled through);
    // tolerance: how far two steps may differ and still be even; longest: the longest stretch or hole looked at
    PictureHoles(const size_t window, const int64_t tolerance, const int64_t longest)
        : m_window(window), m_tolerance(tolerance), m_longest(longest)
    {
    }

    // where the times are rounded, as to the time scale of a Matroska file
    void setTolerance(const int64_t tolerance) { m_tolerance = tolerance; }

    // forget everything: data was lost, the clock went on anew, or another file begins
    void reset()
    {
        m_recent.clear();
        m_times.clear();
        m_last = INT64_MIN;
        m_newest = m_anchor = INT64_MIN;
        m_group = 0;
        m_groups.clear();
        m_newestLead = m_lastDts = m_jumpAnchor = INT64_MIN;
        m_delays[0] = m_delays[1] = INT64_MIN;
        m_leadTold = false;
        m_farAhead = false;
        m_run = 0;
        m_inStretch = false;
    }

    // The next picture in decoding order. True where a hole or an uneven stretch was settled: found says which.
    bool add(const Picture& picture, Found& found)
    {
        m_recent.push_back(picture);
        if (m_recent.size() > RECENT)
            m_recent.pop_front();
        m_times.insert(picture.pts);
        // a time further ahead than the longest hole, once: a time damaged once, not the newest anchor (the times
        // after it fell back under it, and no hole after it was found here until they passed it); twice: the clock
        // went on there
        const bool farAhead = m_newest != INT64_MIN && picture.pts - m_newest > m_longest;
        const bool lone = farAhead && !m_farAhead;
        m_farAhead = farAhead;
        if (picture.pts > m_newest && !lone)
        {
            if (m_newest != INT64_MIN)
                endGroup();
            m_anchor = m_newest;
            m_newest = picture.pts;
            m_group = 0;
            if constexpr (requires { picture.dts; })
                m_newestLead = picture.pts - picture.dts;
        }
        if (!lone)
            ++m_group;
        if constexpr (requires { picture.dts; })
        {
            // a step of the decoding times longer than the even run's by more than half a picture: pictures are
            // missing in the newest group (decoding times that stray by a tick or two are none)
            const int64_t decodeStep = picture.dts - m_lastDts;
            if (m_lastDts != INT64_MIN && m_leadTold && m_run > 0 && decodeStep > 0 && decodeStep <= m_longest &&
                2 * decodeStep * m_run > 3 * m_sum)
                m_jumpAnchor = m_anchor;
            m_lastDts = picture.dts;
        }
        if (m_times.size() <= m_window)
            return false;
        const int64_t settled = *m_times.begin();
        m_times.erase(m_times.begin());
        const int64_t before = m_last;
        m_last = settled;
        if (before == INT64_MIN)
            return false;
        return step(before, settled - before, found);
    }

    // The first picture in decoding order that a hole settled later can still mark as after it (or nullptr): in a
    // stretch, one shown at or after its end (or, before its end is known, one not settled yet); else one shown after
    // a step of the times not settled yet that is longer than the even run's, and that no picture still to come can
    // fill. A picture read after an anchor (the latest shown so far when read) is shown between it and the anchor
    // before, so a step that ends at or before that one is final; after it, the newest anchor and its pictures hold a
    // hole where they span more than they can fill (newestHole). A step the pictures still to come may fill, as the B
    // pictures of an anchor do, holds nothing: a file without a hole is read as before. The data from that picture on
    // is held back from the reader until it is decided (ContainerToReaderWrapper::readBlock), or the reader had read
    // past it before its marks came.
    [[nodiscard]] const Picture* firstOpen() const
    {
        int64_t from = m_last;
        if (m_inStretch)
            from = m_afterRun > 0 ? m_to : m_last;
        else if (m_run < BEFORE_RUN || m_last == INT64_MIN)
            return nullptr;  // no clean hole before an even run: nothing held at the start (the first pictures of every
                             // track are read as before, as the program map's values of the stream are taken from them)
        else
        {
            const int64_t step = m_sum / m_run;
            from = INT64_MAX;
            int64_t before = m_last;
            for (const int64_t time : m_times)
            {
                if (time > m_anchor)
                    break;
                if (time - before > step + m_tolerance)
                {
                    from = time;
                    break;
                }
                before = time;
            }
            if (from == INT64_MAX && m_anchor != INT64_MIN && newestHole())
                from = m_anchor + 1;
        }
        for (const Picture& picture : m_recent)
            if (picture.pts >= from)
                return &picture;
        return nullptr;
    }

   private:
    // Whether the newest anchor and the pictures read after it hold a hole, by what they span against the mean step
    // of the even run (not a step rounded down: at 23.976 frames a whole group spanned more than that, and every
    // group of a file without a hole held): more than the largest of the last groups no longer than the window (a
    // time far off once made one group of the whole stretch after it, and no later hole was found here); more than
    // its own group, where the decoding times tell how many pictures it has (an anchor is decoded as many pictures
    // before it is shown as its group has, less one, plus the delay of the stream; where the groups differ in size,
    // a hole in a smaller one is found as soon as its anchor is read); or a step of the decoding times in it that is
    // longer than the run's (a hole within the group). Nothing where it spans more than a hole looked at.
    [[nodiscard]] bool newestHole() const
    {
        const int64_t span = m_newest - m_anchor;
        const int64_t largest = m_groups.empty() ? 0 : *std::max_element(m_groups.begin(), m_groups.end());
        if (span > m_longest + largest * (m_sum / m_run))
            return false;
        const auto spansMore = [&](const int64_t pictures)
        { return pictures > 0 && span * m_run > pictures * m_sum + m_tolerance * m_run; };
        return spansMore(largest) || m_jumpAnchor == m_anchor || spansMore(toldGroup());
    }

    // The pictures of the newest anchor's group by its decoding times (0: not told): its decoding lead less the delay
    // of the stream, which the last two whole groups show alike. Only once a group of two or more pictures showed
    // that the decoding times tell the order at all (a stream whose PES carry only the time of showing does not).
    [[nodiscard]] int64_t toldGroup() const
    {
        if (!m_leadTold || m_newestLead == INT64_MIN || m_delays[0] == INT64_MIN || m_delays[1] == INT64_MIN)
            return 0;
        if ((std::max)(m_delays[0] - m_delays[1], m_delays[1] - m_delays[0]) * 4 * m_run > m_sum)
            return 0;  // the delay is not steady
        const int64_t twice = 2 * (m_newestLead - (std::min)(m_delays[0], m_delays[1])) * m_run + m_sum;
        if (twice < 0)
            return 0;
        const int64_t told = twice / (2 * m_sum) + 1;
        return told <= static_cast<int64_t>(m_window) ? told : 0;
    }

    // The group of the anchor before the newest has ended: its size, and the decoding delay it shows
    void endGroup()
    {
        if (m_group <= static_cast<int64_t>(m_window))
        {
            m_groups.push_back(m_group);
            if (m_groups.size() > GROUPS)
                m_groups.pop_front();
        }
        int64_t delay = INT64_MIN;
        if (m_newestLead != INT64_MIN && m_run > 0)
        {
            delay = m_newestLead - ((m_group - 1) * m_sum + m_run / 2) / m_run;
            if (m_group >= 2)
                m_leadTold = delay >= -m_tolerance;
        }
        m_delays[0] = m_delays[1];
        m_delays[1] = delay;
    }

    static constexpr size_t RECENT = 48;    // the pictures kept for the result, in decoding order
    static constexpr size_t GROUPS = 64;    // the groups the largest is taken from
    static constexpr int BEFORE_RUN = 4;    // even steps a clean hole needs before it
    static constexpr int AFTER_RUN = 8;     // and after it, at the same step: a time damaged once is no hole
    static constexpr int UNEVEN_RUN = 2;    // even steps an uneven stretch needs before it
    static constexpr int MAX_STRETCH = 40;  // pictures

    bool even(const int64_t s) const
    {
        const int64_t mean = m_sum / m_run;
        return s > 0 && s - mean <= m_tolerance && mean - s <= m_tolerance && s - m_min <= m_tolerance &&
               m_max - s <= m_tolerance;
    }

    void startRun(const int64_t s)
    {
        m_run = s > 0 ? 1 : 0;
        m_sum = m_min = m_max = s;
    }

    bool step(const int64_t from, const int64_t s, Found& found)
    {
        if (!m_inStretch)
        {
            if (m_run > 0 && even(s))
            {
                ++m_run;
                m_sum += s;
                m_min = (std::min)(m_min, s);
                m_max = (std::max)(m_max, s);
            }
            else if (m_run >= UNEVEN_RUN)
            {
                m_inStretch = true;
                m_from = from;
                m_step = m_sum / m_run;
                m_runBefore = m_run;
                m_stretch = 1;
                m_afterRun = 0;
            }
            else
                startRun(s);
            return false;
        }
        const bool atStep = s > 0 && s - m_step <= m_tolerance && m_step - s <= m_tolerance;
        if (atStep)
        {
            if (m_afterRun++ == 0)
                m_to = from;
            if (m_afterRun < AFTER_RUN)
                return false;
            m_inStretch = false;
            m_run = m_afterRun;
            m_sum = m_min = m_max = m_step;
            m_sum *= m_run;
            return settle(found);
        }
        m_stretch += m_afterRun + 1;
        m_afterRun = 0;
        if (from + s - m_from > m_longest || m_stretch > MAX_STRETCH)
        {
            m_inStretch = false;
            startRun(s);
        }
        return false;
    }

    // the stretch from m_from to m_to, of m_stretch steps, ended in an even run
    bool settle(Found& found)
    {
        const int64_t span = m_to - m_from;
        if (span <= 0 || span > m_longest)
            return false;
        const int64_t frames = (span + m_step / 2) / m_step;
        const bool clean = m_stretch == 1 && m_runBefore >= BEFORE_RUN && span >= 2 * m_step - m_tolerance &&
                           span - frames * m_step <= m_step / 4 && frames * m_step - span <= m_step / 4;
        // (a stretch half a frame off is handed back: the reader says it only where such stretches add up to more
        // than half a frame, MPEGStreamReader::unevenMarks)
        const int64_t off = span - static_cast<int64_t>(m_stretch) * m_step;
        if (!clean && off < m_step / 2 && -off < m_step / 2)
            return false;  // the times come back to the count: no picture is missing or added
        // the first picture in decoding order shown after the stretch, and those before the first shown in it
        size_t first = m_recent.size();
        size_t start = m_recent.size();
        for (size_t i = 0; i < m_recent.size(); ++i)
        {
            if (start == m_recent.size() && m_recent[i].pts > m_from)
                start = i;
            if (m_recent[i].pts >= m_to)
            {
                first = i;
                break;
            }
        }
        const size_t beforeEnd = clean ? first : start;
        if (first == m_recent.size() || beforeEnd == 0 || beforeEnd > first)
            return false;
        found.clean = clean;
        found.from = m_from;
        found.to = m_to;
        found.step = m_step;
        found.before.assign(m_recent.begin() + static_cast<std::ptrdiff_t>(beforeEnd >= 4 ? beforeEnd - 4 : 0),
                            m_recent.begin() + static_cast<std::ptrdiff_t>(beforeEnd));
        found.after.clear();
        for (size_t i = first; i < m_recent.size(); ++i)
            if (m_recent[i].pts >= m_to)
                found.after.push_back(m_recent[i]);
        return true;
    }

    size_t m_window;
    int64_t m_tolerance;
    int64_t m_longest;
    std::deque<Picture> m_recent;
    std::multiset<int64_t> m_times;  // the times not settled yet
    int64_t m_last = INT64_MIN;      // the last settled time
    int64_t m_newest = INT64_MIN;    // the latest time read so far
    int64_t m_anchor = INT64_MIN;    // the latest time before m_newest was read
    int64_t m_group = 0;             // the pictures read since m_newest, it included
    std::deque<int64_t> m_groups;    // the sizes of the last groups no longer than the window
    // decoding times: m_newest less its decoding time, the last decoding time, the anchor before the newest where
    // the decoding times stepped long last, the decoding delay of the last two groups, and whether they tell it
    int64_t m_newestLead = INT64_MIN;
    int64_t m_lastDts = INT64_MIN;
    int64_t m_jumpAnchor = INT64_MIN;
    int64_t m_delays[2] = {INT64_MIN, INT64_MIN};
    bool m_leadTold = false;
    bool m_farAhead = false;  // the picture before was further ahead than the longest hole
    // the even run: its steps, their sum, the shortest and the longest
    int m_run = 0;
    int64_t m_sum = 0;
    int64_t m_min = 0;
    int64_t m_max = 0;
    // the stretch after it: where it began, the step of the run before, how many even steps that had, the steps of the
    // stretch, the even steps after it and where they began
    bool m_inStretch = false;
    int64_t m_from = 0;
    int64_t m_step = 0;
    int m_runBefore = 0;
    int m_stretch = 0;
    int m_afterRun = 0;
    int64_t m_to = 0;
};

#endif  // PICTURE_HOLES_H_
