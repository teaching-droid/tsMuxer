// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef PICTURE_HOLES_H_
#define PICTURE_HOLES_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <set>
#include <utility>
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
// close to the start, two holes with fewer even steps between them than a clean hole needs before it, a run of short
// pictures, or a longer hole of several steps. The reader only says how far it stands from the source after it
// (LOSS_MARK_UNEVEN). A time that is damaged once and comes back stands off by nothing, and is no hole; a change of the
// rate, a pulldown cadence or fields never step evenly at one step on both sides, and are none either. A stretch whose
// steps are all holes of whole frames, each after at least as many even steps as a clean hole needs before it, is
// handed back as those clean holes (two holes too close to each other for one to be settled alone). It is handed back
// whole, as uneven, where a sign of a damaged time lies near it (the slot a damaged time leaves can look like a hole of
// whole frames too), where the even run before it began at a stretch too long to be looked at (the holes of that one
// were not handed back, and the last holes alone would put the reader in step where it is not), where a hole of it
// has no picture left to be measured by, or where the first picture after its first hole is no longer known. A
// damaged time that leaves no sign can still be split this way.
//
// Where the pictures are timed at a rate the container gives (setRate) that is not that of the step of their times,
// no hole is handed back as clean: a single hole, and each hole of a stretch of holes of whole frames that would be
// split, is left to the rate and told (leftToRate), and so is any other stretch more than half a frame off, with no
// length. A rate
// that took the pictures left out into its mean, as a Matroska writer gives the mean length of the pictures of a track
// as its DefaultDuration, spreads each hole over the track already: kept, it was counted twice, and the picture came
// late by it. A rate of fields for pictures that step by frames times them at twice their speed, and a hole kept there
// was said to be in step with the sound where it was not.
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
        int64_t step = 0;  // the step of the times around it
        // up to four pictures before it, in decoding order; of a clean hole, then those read after its first picture
        // after it but shown before it
        std::vector<Picture> before;
        std::vector<Picture> after;  // the first picture in decoding order shown after it, and those after it
    };

    // window: how many pictures a picture is shown before at most (the reorder depth the times are settled through);
    // tolerance: how far two steps may differ and still be even; longest: the longest stretch or hole looked at
    PictureHoles(const size_t window, const int64_t tolerance, const int64_t longest)
        : m_window(window), m_tolerance(tolerance), m_longest(longest)
    {
    }

    // where the times are rounded, as to the time scale of a Matroska file
    void setTolerance(const int64_t tolerance) { m_tolerance = tolerance; }

    // where the pictures are timed at a rate the container gives: the length of a picture at it, in the unit of the
    // times (0: they are timed at the step of their times); alt: another such length the times may step at and be
    // timed right (0: none), as fps= of the line that names the true step of a stream whose header names another rate
    // (the reader tells which by the step of the times, MPEGStreamReader::judgeMarkScale)
    void setRate(const int64_t rate, const int64_t alt = 0)
    {
        m_rate = rate;
        m_altRate = alt;
    }

    // the step of the even run the times are in, or were in before the stretch they are in (0: none yet)
    [[nodiscard]] int64_t runStep() const
    {
        return m_inStretch ? m_step : m_run >= BEFORE_RUN && m_last != INT64_MIN ? m_sum / m_run : 0;
    }

    // forget everything: data was lost, the clock went on anew, or another file begins
    void reset()
    {
        m_recent.clear();
        m_poppedMax = INT64_MIN;
        m_times.clear();
        m_last = INT64_MIN;
        m_newest = m_anchor = INT64_MIN;
        m_group = 0;
        m_groups.clear();
        m_newestLead = m_lastDts = m_jumpAnchor = INT64_MIN;
        m_delays[0] = m_delays[1] = INT64_MIN;
        m_leadTold = false;
        m_farAhead = false;
        m_runFrom = INT64_MIN;
        m_run = 0;
        m_inStretch = false;
        m_holeSteps.clear();
        m_pending.clear();
        m_watch.clear();
        m_signs.clear();
        m_readBefore = INT64_MIN;
        m_dropped = false;
        m_cleanTo = m_cleanAfter = INT64_MIN;
        m_left.clear();
    }

    // The next of the clean holes a stretch was split into, after the one add handed back (false: none)
    bool more(Found& found)
    {
        if (m_pending.empty())
            return false;
        found = std::move(m_pending.front());
        m_pending.pop_front();
        return true;
    }

    // ** A HOLE LEFT TO THE RATE IS TOLD. ** A clean hole, or a stretch of holes of whole frames that would be split,
    // at a rate other than that of the step of their times (setRate) was left to the rate without a word, or the
    // stretch was handed back as uneven, whose warning set the count at that rate against the source's times and gave
    // a length the rate had spread already (153 ms early where the video was in step at the end), as was a stretch
    // more than half a frame off (80 ms early where the picture stood 33 ms off). Each such hole is told here, for the
    // warning of its demuxer: the first time shown after it and how long it is (-1: such a stretch, whose length the
    // rate spreads; one at a time, in their order; false: none).
    bool leftToRate(int64_t& to, int64_t& length)
    {
        if (m_left.empty())
            return false;
        to = m_left.front().first;
        length = m_left.front().second;
        m_left.pop_front();
        return true;
    }

    // The next picture in decoding order. True where a hole or an uneven stretch was settled: found says which.
    bool add(const Picture& picture, Found& found)
    {
        m_recent.push_back(picture);
        if (m_recent.size() > RECENT)
        {
            m_poppedMax = (std::max)(m_poppedMax, m_recent.front().pts);
            m_recent.pop_front();
        }
        // a damaged time can leave a sign a missing picture does not: it lands on a time read already or at or before
        // the last settled one, or more pictures read after it than the window holds are shown before it. Kept: where
        // it landed, and the time read before it (near where it was left out)
        const bool lands = m_times.count(picture.pts) > 0 || (m_last != INT64_MIN && picture.pts <= m_last);
        for (auto w = m_watch.begin(); w != m_watch.end();)
        {
            if (w->pts <= m_last)
                w = m_watch.erase(w);
            else if (picture.pts < w->pts && ++w->shownBefore > static_cast<int64_t>(m_window))
            {
                sign(w->pts, w->readBefore);
                w = m_watch.erase(w);
            }
            else
                ++w;
        }
        if (lands)
            sign(picture.pts, m_readBefore);
        else
            m_watch.push_back({picture.pts, m_readBefore, 0});
        m_times.insert(picture.pts);
        m_readBefore = picture.pts;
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
    // stretch, one shown at or after its end (or, before its end is known, one not settled yet; in a stretch that is
    // split into clean holes, one shown at or after the end of its first hole); else one shown after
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
            from = splits() ? m_holeSteps.front().second : m_afterRun > 0 ? m_to : m_last;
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

    void startRun(const int64_t from, const int64_t s)
    {
        m_runFrom = from;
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
                if (m_run >= AFTER_RUN)
                    m_dropped = false;
            }
            else if (m_run >= UNEVEN_RUN)
            {
                m_inStretch = true;
                m_from = from;
                m_step = m_sum / m_run;
                m_runBefore = m_run;
                m_stretch = 1;
                m_afterRun = 0;
                m_holeSteps.assign(1, {from, from + s});
                m_gaps.assign(1, m_run);
            }
            else
                startRun(from, s);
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
            const bool settled = settle(found);
            m_runFrom = m_to;
            m_dropped = false;
            return settled;
        }
        m_stretch += m_afterRun + 1;
        m_holeSteps.emplace_back(from, from + s);  // (no more than MAX_STRETCH + 1: a longer stretch ends below)
        m_gaps.push_back(m_afterRun);
        m_afterRun = 0;
        if (from + s - m_from > m_longest || m_stretch > MAX_STRETCH)
        {
            m_inStretch = false;
            m_dropped = true;
            startRun(from, s);
        }
        return false;
    }

    // Whether the stretch is split into clean holes: it is made of holes of whole frames only (holesOnly), and not at a
    // rate other than that of the step (offRate)
    [[nodiscard]] bool splits() const { return holesOnly() && !offRate(); }

    // Whether the stretch is made of holes of whole frames only, two or more, each after an even run of at least
    // BEFORE_RUN steps (the steps between them are even, at the step of the run before)
    [[nodiscard]] bool holesOnly() const
    {
        // not after a stretch too long to be looked at (m_dropped)
        if (m_holeSteps.size() < 2 || m_step <= 0 || m_dropped)
            return false;
        // not where a time was damaged: its slot left looks like a hole of whole frames as well
        if (signNear(m_holeSteps.front().first, m_holeSteps.back().second))
            return false;
        for (size_t i = 0; i < m_holeSteps.size(); ++i)
        {
            const int64_t s = m_holeSteps[i].second - m_holeSteps[i].first;
            const int64_t frames = (s + m_step / 2) / m_step;
            if (m_gaps[i] < BEFORE_RUN || frames < 2 || s < 2 * m_step - m_tolerance ||
                s - frames * m_step > m_step / 4 || frames * m_step - s > m_step / 4)
                return false;
        }
        return true;
    }

    // whether a sign of a damaged time lies within the window of pictures before from or after to
    [[nodiscard]] bool signNear(const int64_t from, const int64_t to) const
    {
        const int64_t near = static_cast<int64_t>(m_window) * m_step;
        for (const int64_t at : m_signs)
            if (at != INT64_MIN && at >= from - near && at <= to + near)
                return true;
        return false;
    }

    // the stretch from m_from to m_to, of m_stretch steps, ended in an even run
    bool settle(Found& found)
    {
        m_pending.clear();
        // The pictures before a hole are taken from those shown at or after the end of the clean hole before it (of
        // this stretch, or one handed back before), other than the first picture after that hole: that picture keeps
        // the one mark of its hole, and a picture read after it but shown before its hole is moved with it. Of the
        // four read last before a hole, some stood a frame off so, and the hole was moved a frame too far.
        const Limit last{m_cleanTo, m_cleanAfter};
        if (splits())
        {
            // each hole's pictures after it end where those of the next one begin (the times named for a hole after
            // the first were taken from the pictures after the hole before it), and the first picture after each one
            // must still be kept (where a hole has none of them, the stretch is handed back whole)
            std::deque<Found> holes(m_holeSteps.size());
            bool all = true;
            for (size_t i = 0; i < m_holeSteps.size() && all; ++i)
            {
                Limit limit = i > 0 ? Limit{m_holeSteps[i - 1].second, holes[i - 1].after.front().pts} : last;
                limit.upTo = i + 1 < m_holeSteps.size() ? m_holeSteps[i + 1].second : INT64_MAX;
                limit.firstKept = true;
                all = fill(holes[i], m_holeSteps[i].first, m_holeSteps[i].second, true, limit);
            }
            if (all)
            {
                m_cleanTo = holes.back().to;
                m_cleanAfter = holes.back().after.front().pts;
                found = std::move(holes.front());
                holes.pop_front();
                m_pending = std::move(holes);
                return true;
            }
        }
        else if (holesOnly() && offRate())
        {
            // the pictures are not timed at the step of their times: each hole is left to the rate, and told
            for (const auto& [from, to] : m_holeSteps) leaveToRate(from, to);
            return false;
        }
        const int64_t span = m_to - m_from;
        if (span <= 0 || span > m_longest)
            return false;
        const int64_t frames = (span + m_step / 2) / m_step;
        // ** A RUN OF DAMAGED TIMES IS NO CLEAN HOLE. ** Times damaged by a frame for longer than the even run after a
        // hole needs, then right again, look like a clean hole of one frame where they begin: the picture went on at
        // the damaged times, and where they came back it could not go back, and stood a frame late to the end while
        // its warning said it was in step. Where a sign of a damaged time lies near it (the right time after the run
        // lands on a damaged one read already), a single hole is handed back as uneven, as a stretch of holes is.
        const bool clean = m_stretch == 1 && m_runBefore >= BEFORE_RUN && span >= 2 * m_step - m_tolerance &&
                           span - frames * m_step <= m_step / 4 && frames * m_step - span <= m_step / 4 &&
                           !signNear(m_from, m_to);
        if (clean && offRate())
        {
            leaveToRate(m_from, m_to);
            return false;  // the pictures are not timed at the step of their times
        }
        // (a stretch half a frame off is handed back: the reader says it only where such stretches add up to more
        // than half a frame, MPEGStreamReader::unevenMarks)
        const int64_t off = span - static_cast<int64_t>(m_stretch) * m_step;
        if (!clean && off < m_step / 2 && -off < m_step / 2)
            return false;  // the times come back to the count: no picture is missing or added
        // (nor a stretch more than half a frame off, and the rounding of the times, where the pictures are not timed at
        // the step of the times around it: the reader measured it against a count at another rate, 80 ms early where
        // the picture stood 63 ms early)
        if (runsOffRate() && (off > m_step / 2 + m_tolerance || -off > m_step / 2 + m_tolerance))
        {
            leaveToRate(m_from, m_to, true);
            return false;
        }
        // (where none of those is left, the four read last before it)
        if (!fill(found, m_from, m_to, clean, last) && !fill(found, m_from, m_to, clean, Limit{}))
            return false;
        if (clean)
        {
            m_cleanTo = m_to;
            m_cleanAfter = found.after.front().pts;
        }
        return true;
    }

    // What a hole's pictures are taken from: those before it only from those shown at or after shownFrom, the picture
    // shown at leftOut left out (INT64_MIN: none); those after it only up to the first one shown at or after upTo; and
    // none where its first picture after it may have left the pictures kept (firstKept)
    struct Limit
    {
        int64_t shownFrom = INT64_MIN;
        int64_t leftOut = INT64_MIN;
        int64_t upTo = INT64_MAX;
        bool firstKept = false;
    };

    // the pictures of a hole or a stretch from the time from to the time to
    bool fill(Found& found, const int64_t from, const int64_t to, const bool clean, const Limit& limit) const
    {
        // the first picture in decoding order shown after the stretch, and those before the first shown in it
        size_t first = m_recent.size();
        size_t start = m_recent.size();
        for (size_t i = 0; i < m_recent.size(); ++i)
        {
            if (start == m_recent.size() && m_recent[i].pts > from)
                start = i;
            if (m_recent[i].pts >= to)
            {
                first = i;
                break;
            }
        }
        const size_t beforeEnd = clean ? first : start;
        if (first == m_recent.size() || beforeEnd == 0 || beforeEnd > first)
            return false;
        if (limit.firstKept && m_poppedMax >= to)
            return false;  // a picture no longer kept was shown after it: the first one after it may be among them
        found.clean = clean;
        found.from = from;
        found.to = to;
        found.step = m_step;
        if (limit.shownFrom == INT64_MIN)
            found.before.assign(m_recent.begin() + static_cast<std::ptrdiff_t>(beforeEnd >= 4 ? beforeEnd - 4 : 0),
                                m_recent.begin() + static_cast<std::ptrdiff_t>(beforeEnd));
        else
        {
            found.before.clear();
            for (size_t i = beforeEnd; i > 0 && found.before.size() < 4; --i)
                if (m_recent[i - 1].pts >= limit.shownFrom && m_recent[i - 1].pts != limit.leftOut)
                    found.before.insert(found.before.begin(), m_recent[i - 1]);
            if (found.before.empty())
                return false;
        }
        // A B picture can be read after the first picture after a clean hole and still be shown before it. The reader
        // moves its clock at that first picture, and such a picture, counted from it, came a frame or more late, into
        // the hole: it is marked as one before the hole, and the reader takes the move off it again
        // (MPEGStreamReader::lossMove).
        if (clean)
            for (size_t i = first + 1; i < m_recent.size(); ++i)
                if (m_recent[i].pts <= from && m_recent[i].pts >= limit.shownFrom && m_recent[i].pts != limit.leftOut)
                    found.before.push_back(m_recent[i]);
        found.after.clear();
        for (size_t i = first; i < m_recent.size() && m_recent[i].pts < limit.upTo; ++i)
            if (m_recent[i].pts >= to)
                found.after.push_back(m_recent[i]);
        return !found.after.empty();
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
    // the even run: where it began, its steps, their sum, the shortest and the longest
    int64_t m_runFrom = INT64_MIN;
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
    // the steps of the stretch that are not even (where each began and ended), the even steps before each, and the
    // clean holes a stretch was split into still to be handed back
    std::vector<std::pair<int64_t, int64_t>> m_holeSteps;
    std::vector<int> m_gaps;
    std::deque<Found> m_pending;
    // the holes left to the rate and not told yet (leftToRate): the first time shown after each and its length (-1:
    // an uneven stretch)
    std::deque<std::pair<int64_t, int64_t>> m_left;
    static constexpr size_t LEFT = 64;
    void leaveToRate(const int64_t from, const int64_t to, const bool uneven = false)
    {
        const int64_t frames = (to - from + m_step / 2) / m_step;
        if (m_left.size() < LEFT)
            m_left.emplace_back(to, uneven ? -1 : (frames - 1) * m_step);
    }
    // whether the even run began where a stretch longer than MAX_STRETCH or the longest hole was left (until it has
    // run AFTER_RUN steps); the end of the last clean hole handed back and the time of its first picture after it
    bool m_dropped = false;
    int64_t m_cleanTo = INT64_MIN;
    int64_t m_cleanAfter = INT64_MIN;
    int64_t m_poppedMax = INT64_MIN;  // the latest time of the pictures no longer kept in m_recent
    // the length of a picture at the rate the pictures are timed at (setRate), 0: the step of their times
    int64_t m_rate = 0;
    int64_t m_altRate = 0;  // (setRate)

    // Whether that rate is not that of the step of the times: it differs from it by more than a thousandth (the reader
    // keeps the stream's own rate where the container's is within one), and from twice it as well (a rate of frames for
    // the times of fields, which step by half a frame). Measured over all the steps from the start of the even run
    // before the stretch to the last time settled (a hole counts as many steps as the frames it spans), to the rounding
    // of the times as well (the tolerance): the times of a Matroska file are rounded to its time scale, a millisecond
    // mostly, and the mean of a few such steps stands off from the rate by more than a thousandth (16 and 17 ms for
    // 59.94 fps).
    [[nodiscard]] bool offRate() const
    {
        if (m_rate <= 0 || m_step <= 0 || m_runFrom == INT64_MIN || m_last <= m_runFrom)
            return false;
        int64_t steps = static_cast<int64_t>(m_runBefore) + m_stretch + m_afterRun;
        for (const auto& [from, to] : m_holeSteps) steps += (to - from + m_step / 2) / m_step - 1;
        const int64_t span = m_last - m_runFrom;
        return !sameRate(span, steps, m_tolerance) && !sameRate(2 * span, steps, 2 * m_tolerance) &&
               (m_altRate <= 0 || !sameRate(span, steps, m_tolerance, m_altRate));
    }
    // Whether the rate is not that of the step of the times of the even runs before and after the stretch alone, to
    // the rounding of the times at the ends of both. offRate counts the steps of the stretch as well, and a stretch
    // of short pictures, not of holes, puts that off the rate by itself: a burst of ten pictures at half the step of
    // a track at 25 fps was taken for a track timed at a rate other than its own.
    [[nodiscard]] bool runsOffRate() const
    {
        if (m_rate <= 0 || m_step <= 0 || m_runFrom == INT64_MIN || m_from <= m_runFrom || m_last <= m_to)
            return false;
        const int64_t steps = static_cast<int64_t>(m_runBefore) + m_afterRun;
        const int64_t span = m_from - m_runFrom + m_last - m_to;
        return !sameRate(span, steps, 2 * m_tolerance) && !sameRate(2 * span, steps, 4 * m_tolerance) &&
               (m_altRate <= 0 || !sameRate(span, steps, 2 * m_tolerance, m_altRate));
    }
    // whether so many pictures at the rate (rate; 0: m_rate) last as long as length, to a thousandth of the rate and
    // the rounding given
    [[nodiscard]] bool sameRate(const int64_t length, const int64_t steps, const int64_t rounding,
                                const int64_t rate = 0) const
    {
        const int64_t atRate = steps * (rate > 0 ? rate : m_rate);
        return steps > 0 && std::llabs(atRate - length) * 1000 <= atRate + rounding * 1000;
    }
    // the times read and not settled yet, with the time read before each and how many read after it are shown
    // before it; the places of the last signs of a damaged time
    struct Watch
    {
        int64_t pts;
        int64_t readBefore;
        int64_t shownBefore;
    };
    std::vector<Watch> m_watch;
    std::deque<int64_t> m_signs;
    int64_t m_readBefore = INT64_MIN;
    static constexpr size_t SIGNS = 16;
    void sign(const int64_t landed, const int64_t readBefore)
    {
        m_signs.push_back(landed);
        m_signs.push_back(readBefore);
        while (m_signs.size() > SIGNS) m_signs.pop_front();
    }
};

#endif  // PICTURE_HOLES_H_
