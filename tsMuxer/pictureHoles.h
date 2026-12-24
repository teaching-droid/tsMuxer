// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef PICTURE_HOLES_H_
#define PICTURE_HOLES_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <map>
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
        int64_t step = 0;      // the step of the times around it
        int64_t longerBy = 0;  // how much longer it is than its pictures at that step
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
    // warning of its demuxer: the times shown before and after it and how long it is (-1: such a stretch, whose length
    // the rate spreads; one at a time, in their order; false: none).
    struct Left
    {
        int64_t from;
        int64_t to;
        int64_t length;
        bool runsOff;      // the pictures around it are not timed at their step either
        int64_t longerBy;  // than the step of the times, exactly
    };
    bool leftToRate(Left& left)
    {
        if (m_left.empty())
            return false;
        left = m_left.front();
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
        const int64_t margin = static_cast<int64_t>(m_window) * m_step;
        for (const int64_t at : m_signs)
            if (at != INT64_MIN && at >= from - margin && at <= to + margin)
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
        // (one that more pictures read after it are shown before than the window holds has a damaged time, and the
        // reader went on there at that time)
        std::vector<bool> damaged(m_recent.size());
        size_t shownBefore = 0;
        for (size_t i = m_recent.size(); i-- > 0;)
        {
            damaged[i] = m_recent[i].pts > from && shownBefore > m_window;
            shownBefore += m_recent[i].pts <= from ? 1 : 0;
        }
        size_t first = m_recent.size();
        size_t start = m_recent.size();
        for (size_t i = 0; i < m_recent.size(); ++i)
        {
            if (start == m_recent.size() && m_recent[i].pts > from && !damaged[i])
                start = i;
            if (m_recent[i].pts >= to && !damaged[i])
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
        found.longerBy = to - from - (clean ? 1 : m_stretch) * m_step;
        found.before.clear();
        for (size_t i = beforeEnd; i > 0 && found.before.size() < 4; --i)
            if (m_recent[i - 1].pts >= limit.shownFrom && m_recent[i - 1].pts != limit.leftOut && !damaged[i - 1])
                found.before.insert(found.before.begin(), m_recent[i - 1]);
        if (found.before.empty())
            return false;
        // A B picture can be read after the first picture after a clean hole and still be shown before it. The reader
        // moves its clock at that first picture, and such a picture, counted from it, came a frame or more late, into
        // the hole: it is marked as one before the hole, and the reader takes the move off it again
        // (MPEGStreamReader::lossMove).
        if (clean)
            for (size_t i = first + 1; i < m_recent.size(); ++i)
                if (m_recent[i].pts <= from && m_recent[i].pts >= limit.shownFrom && m_recent[i].pts != limit.leftOut)
                    found.before.push_back(m_recent[i]);
        found.after.clear();
        for (size_t i = first; i < m_recent.size() && (m_recent[i].pts < limit.upTo || damaged[i]); ++i)
            if (m_recent[i].pts >= to && !damaged[i])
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
    std::deque<Left> m_left;  // the holes left to the rate and not told yet (leftToRate)
    static constexpr size_t LEFT = 64;
    void leaveToRate(const int64_t from, const int64_t to, const bool uneven = false)
    {
        const int64_t frames = (to - from + m_step / 2) / m_step;
        if (m_left.size() < LEFT)
            m_left.push_back({from, to, uneven ? -1 : (frames - 1) * m_step, runsOffRate(), to - from - m_step});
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

// How many times of a picture have to go on from each other for a step to count, and how many of a sound track, whose
// PES are shorter: a few damaged ones are none
constexpr int STEP_SURE = 3;
constexpr int SOUND_STEP_SURE = 8;

// ** THE CLOCK OF THE PICTURE GOES BACK WITHIN A FILE. ** As where two recordings were put together. The sound beside
// it goes back too, some data before or after it, and a pause after the step has to be looked for in the sound after
// its own. The times of a picture as they are read tell the step; the unit is that of the 90 kHz clock.
struct ClockSteps
{
    int64_t last = INT64_MIN;  // the last time that goes on from those before
    int64_t from = INT64_MIN;  // that before the last step back
    int count = 0;             // how often the clock went back, in this file and in those this one runs on from
    int inFile = 0;            // and in this file
    size_t file = 0;

    enum class Change
    {
        None,
        Back,
        Undone  // the times are on their way again: some were damaged, and it was no step
    };

    Change note(const int64_t time, const size_t inWhich)
    {
        if (file != inWhich)
            inFile = 0;
        file = inWhich;
        ++m_since;
        const int64_t off = last == INT64_MIN ? 0 : std::llabs(time - last);
        if (const int64_t apart = m_agree > 0 ? std::llabs(time - m_other) : INT64_MAX; apart <= SECOND && apart < off)
        {
            m_other = time;
            return ++m_agree < STEP_SURE ? Change::None : step(time);
        }
        m_agree = off <= SECOND ? 0 : 1;
        if (m_agree > 0)
            m_other = time;
        else
        {
            last = time;
            ++m_run;
        }
        return Change::None;
    }

   private:
    static constexpr int64_t SECOND = 90000;
    static constexpr int DAMAGED = 25 + STEP_SURE;  // so many pictures at most

    // the times go on from another one now
    Change step(const int64_t time)
    {
        const int64_t before = last;
        const bool sure = m_run >= STEP_SURE;  // (the first times of a file can be damaged too)
        const bool returns = m_since <= DAMAGED && time > m_leftAt && time < m_leftAt + 2 * SECOND;
        last = time;
        m_agree = 0;
        m_run = STEP_SURE;
        if (returns)
        {
            m_since = DAMAGED;
            if (!m_wentBack || inFile == 0)
                return Change::None;
            --count;
            --inFile;
            return Change::Undone;
        }
        if (!sure)
            return Change::None;
        m_leftAt = before;
        m_since = STEP_SURE;
        m_wentBack = time < before;
        if (!m_wentBack)
            return Change::None;
        from = before;
        ++count;
        ++inFile;
        return Change::Back;
    }

    int64_t m_other = INT64_MIN;  // the last of the times that go on elsewhere, and how many they are
    int m_agree = 0;
    int m_run = 0;                 // how many go on from each other
    int64_t m_leftAt = INT64_MIN;  // the time before the last step, back or on, and how many pictures ago that was
    int m_since = DAMAGED;
    bool m_wentBack = false;
};

// ** WHERE THE SOUND PAUSES WITH THE PICTURE, THE HOLE IS CLOSED. ** The reader of a sound track counts its frames, and
// a short pause of the sound is closed by it. Where a recording was paused, the times of the picture and of the sound
// step on alike: kept in the picture alone, the hole put every picture after it late against the sound. This holds the
// times of the sound tracks of a file and tells whether the sound ran on at a hole of the picture.
class SoundTimes
{
   public:
    enum class Answer
    {
        None,    // no sound plays there
        Silent,  // nor does one here, but a track goes on at its own time after a long silence
        RunsOn,  // a track runs on, or none plays there and one begins after the hole at its own time
        Paused,  // every track that plays there pauses by at least half of the hole, within a second of it
        Unknown  // the sound is not read that far yet
    };

    explicit SoundTimes(const int64_t second) : m_second(second) {}

    // Asked for a step of the picture beside lost pictures (LossPauses). lost: the last steps that packets are missing
    // in, in their order; own: that step, or one close to it that is asked for with it, is one of them; elsewhere: the
    // sound is that of another file, whose reader is not told how the loss ended
    struct LostStep
    {
        int64_t longerBy;  // than a picture
        int64_t from;      // as of the step asked for
        int64_t to;
        int64_t decoded;  // when the picture before it is decoded
        int64_t closed;   // how much of it is a pause that is closed (-1: not known yet)
        bool asked;       // it is the step asked for (the last one, where several are asked for together)
    };
    struct BesideLoss
    {
        std::vector<LostStep> lost;
        bool own = false;
        bool elsewhere = false;
    };
    static constexpr int64_t BESIDE = 8;  // the times of the picture are known to an eighth of a second there
    // The reader of the sound was told at this time that packets of the picture went missing: it can go on at the time
    // of the source there (SimplePacketizerReader::applyPesMark). decoded: when the last picture read by then is
    // decoded, or a little more where packets after that one are known to be missing: of a later loss it is not told;
    // since: the same when it was told before (INT64_MIN: never): the losses up to there it was told of then
    void pictureLost(const int track, const int64_t time, const int64_t since, const int64_t decoded)
    {
        std::vector<Told>& told = m_tracks[track].pictureLost;
        told.push_back({time, since, decoded});
        if (told.size() > TOLD_KEPT)
            told.erase(told.begin());
    }

    // Its reader was told of packets of the sound itself missing between its marks at these two times: it goes on at
    // the time of the source there, over all the steps between them, a pause of the picture as well
    void soundLost(const int track, const int64_t from, const int64_t to)
    {
        std::vector<std::pair<int64_t, int64_t>>& told = m_tracks[track].soundLost;
        told.emplace_back(from, to);
        if (told.size() > TOLD_KEPT)
            told.erase(told.begin());
    }

    void reset() { m_tracks.clear(); }

    // The next PES or block of a track; lost: the count of its packets lost so far. Its reader goes on at the time of
    // the source after a loss, so a step with one in it is no pause (but see lossKnown); closes: the reader does not go
    // on so after this loss, and closes the pause. before: how long the sound is that the data since the last call
    // holds (0: not known). A time that steps by more than a second counts once the next ones go on from it: where they
    // go on from the one before it, it was damaged, and was taken for a pause.
    void note(const int track, const int64_t time, const int64_t lost, const int64_t before = 0,
              const bool closes = false)
    {
        Track& sound = m_tracks[track];
        const bool afterLoss = lost != sound.lost && !closes;  // (sound.loss: before a time that was not kept)
        sound.lost = lost;
        sound.notedBefore = sound.noted;
        sound.noted = time;
        if (sound.times.empty())
        {
            sound.push({time, 0, sound.loss || afterLoss});
            sound.loss = false;
            return;
        }
        int64_t& holds = sound.doubt.empty() ? sound.times.back().holds : sound.doubt.back().holds;
        holds = before > 0 && holds >= 0 ? holds + before : -1;
        const int64_t last = sound.times.back().time;
        const int64_t off = std::llabs(time - soundEnd(sound.times.back()));
        const int64_t other = sound.doubt.empty() ? last : sound.doubt.back().time;
        const int64_t apart = sound.doubt.empty() ? off : std::llabs(time - soundEnd(sound.doubt.back()));
        const bool goesOn = off <= m_second && (sound.doubt.empty() || off <= apart);
        if (goesOn && !sound.paused(time, m_second))
        {
            sound.leaveOut();
            sound.loss = sound.loss || afterLoss;
            if (time <= last)
                return;
            sound.push({time, 0, sound.loss});
            sound.loss = false;
            return;
        }
        if (apart <= m_second && time <= other)
        {
            sound.loss = sound.loss || afterLoss;
            return;
        }
        if (goesOn)
            sound.settle(m_second);
        sound.doubt.push_back({time, 0, sound.loss || afterLoss});
        sound.loss = false;
        if (sound.agree(m_second) || sound.doubt.size() >= MOST_IN_DOUBT)
            sound.settle(m_second);
        // (the times of a track can lie more than a second apart; the last one stays in doubt)
        else if (apart > m_second && sound.doubt.size() > 1 && sound.doubt.front().time > last &&
                 std::is_sorted(sound.doubt.begin(), sound.doubt.end(),
                                [](const Time& a, const Time& b) { return a.time < b.time; }))
            sound.settle(m_second, true);
    }

    // Packets of a track were lost before the time last noted, and whether its reader goes on at the time of the source
    // is told later (lossKnown)
    void lossWaits(const int track, const int64_t time)
    {
        if (Track& sound = m_tracks[track]; sound.lossAt == INT64_MIN)
        {
            sound.lossAt = time;
            sound.lossFrom = sound.notedBefore;
        }
    }
    // It does, and all the steps since the loss are kept, or, with closes, it goes on from its count of the frames, and
    // they are pauses as any
    void lossKnown(const int track, const bool closes)
    {
        const auto found = m_tracks.find(track);
        if (found == m_tracks.end() || found->second.lossAt == INT64_MIN)
            return;
        Track& sound = found->second;
        if (closes)
        {
            for (Time& next : sound.doubt) next.afterLoss = next.afterLoss && next.time < sound.lossAt;
            sound.times.noLossFrom(sound.lossAt);
            sound.loss = false;
        }
        else
        {
            for (Time& next : sound.doubt) next.afterLoss = next.afterLoss || next.time >= sound.lossAt;
            sound.times.lossFrom(sound.lossAt);
        }
        sound.lossAt = INT64_MIN;
    }

    // The clock of the picture went back for the count-th time, from a time on, and is at another one now: the tracks
    // taken that stand nearer to the first one have not come to their own step yet
    template <typename Taken>
    void stepBack(const int64_t from, const int64_t now, const int count, const Taken& taken)
    {
        for (auto& [track, sound] : m_tracks)
            if (!sound.times.empty() && taken(track))
            {
                const int64_t at = sound.times.back().time;
                if (!sound.awaited.empty() || std::llabs(at - from) < std::llabs(at - now))
                    sound.awaited.push_back(from);
                sound.steps = count - static_cast<int>(sound.awaited.size());
            }
    }
    // There was no such step: the last one
    template <typename Taken>
    void noStep(const int count, const Taken& taken)
    {
        for (auto& [track, sound] : m_tracks)
            if (taken(track))
            {
                if (!sound.awaited.empty())
                    sound.awaited.pop_back();
                sound.steps = (std::min)(sound.steps, count);
            }
    }
    // No more of the file comes. A track that has not come to its own step runs on without one, or ended before it
    template <typename Taken>
    void noMoreSteps(const int count, const Taken& taken)
    {
        for (auto& [track, sound] : m_tracks)
            if (taken(track) && !sound.awaited.empty())
            {
                if (sound.times.back().time > sound.awaited.front() + m_second)
                    sound.steps = count;
                sound.awaited.clear();
            }
    }
    [[nodiscard]] bool behind(const int track) const
    {
        const auto sound = m_tracks.find(track);
        return sound != m_tracks.end() && !sound->second.awaited.empty();
    }

    // length: how much longer the step from the picture shown at from to the one at to is than the others; taken:
    // whether a track counts; noMore: no more is waited for, the tracks read past the hole tell alone;
    // reading: the track being read now, not ended even where it lies far before the hole (-1: not told); steps: how
    // often the clock of the picture went back before the hole, the sound is asked for after as many steps of its own;
    // elsewhere: that picture is one of another file, and nothing but its own times told the sound of the steps
    template <typename Taken>
    [[nodiscard]] Answer over(const int64_t from, const int64_t to, const int64_t length, const Taken& taken,
                              const bool noMore = false, const int reading = -1, const int steps = 0,
                              const bool elsewhere = false, const BesideLoss* loss = nullptr) const
    {
        bool paused = false;
        bool unknown = false;
        bool silent = false;
        bool begins = false;
        for (const auto& [track, read] : m_tracks)
        {
            if (read.times.empty() || !taken(track))
                continue;
            Track whole;
            if (noMore && !read.doubt.empty())
            {
                whole = read;
                whole.settle(m_second);
            }
            const Track& sound = noMore && !read.doubt.empty() ? whole : read;
            if (sound.steps < steps && (elsewhere ? !noMore : !sound.awaited.empty()))
            {
                unknown = true;
                continue;
            }
            if (sound.steps < steps)
                continue;  // it ended before the step, or its file knows none
            if (const Times* before = sound.earlierOver(from, to, steps); before != nullptr)
            {
                const Answer then = judge(*before, from, to, length, to, loss, sound, true);
                if (then == Answer::RunsOn)
                    return then;
                paused = paused || then == Answer::Paused;
                silent = silent || then == Answer::Silent;
                if (then != Answer::Unknown)
                    continue;
            }
            if (sound.times.back().time < from - 10 * m_second)
            {
                unknown = unknown || track == reading || reading == EVERY_TRACK;
                continue;
            }
            if (sound.times.front().time > from && !sound.restarted)
            {
                begins = true;
                continue;
            }
            // (once for a hole: each PES or block on the way would be a look at all the steps around it)
            if (!noMore && ((reading != -1 && sound.times.back().time < to + m_second) ||
                            (sound.lossAt != INT64_MIN && sound.lossAt <= to + m_second &&
                             sound.times.back().time < to + LOSS_TOLD * m_second) ||
                            (loss != nullptr && sound.lossAt != INT64_MIN && sound.lossFrom <= to + m_second &&
                             sound.times.back().time < sound.lossAt + LOSS_TOLD * m_second)))
            {
                unknown = true;
                continue;
            }
            const Answer then = judge(sound.times, from, to, length, to + m_second, loss, sound, noMore);
            if (then == Answer::RunsOn)
                return then;
            paused = paused || then == Answer::Paused;
            silent = silent || then == Answer::Silent;
            unknown = unknown || then == Answer::Unknown;
        }
        if (unknown && !(noMore && paused))
            return Answer::Unknown;
        return paused ? Answer::Paused : begins ? Answer::RunsOn : silent ? Answer::Silent : Answer::None;
    }

    // reading of over: every track, not one. A demuxer that does not know which track it reads, while more of the file
    // comes, takes a track read to more than 10 s before a hole as behind it, and not as ended (MatroskaDemuxer)
    static constexpr int EVERY_TRACK = -2;

    // How far the picture is read past a hole before a second look at the file reads on to its sound (64 MiB). A test
    // build may set it lower, so that small files reach the second look.
    // Beside lost pictures half as far: every loss waits so where the sound has ended, and a larger picture of the same
    // file held a quarter of the buffer before, at which the data of the smaller one goes out without waiting for its
    // marks (ContainerToReaderWrapper::readBlock).
    static int64_t aheadBytes(const bool besideLoss) { return besideLoss ? aheadBytes() / 2 : aheadBytes(); }
    static int64_t aheadBytes()
    {
#ifdef TSMUXER_TEST_HOOKS
        if (const char* bytes = std::getenv("TSMUXER_TEST_AHEAD_BYTES"); bytes != nullptr)
            return std::atoll(bytes);
#endif
        return int64_t{64} * 1024 * 1024;
    }

    [[nodiscard]] bool seen(const int track) const { return m_tracks.count(track) != 0; }

    // The time a track is read to (INT64_MIN: nothing of it yet)
    [[nodiscard]] int64_t readTo(const int track) const
    {
        const auto sound = m_tracks.find(track);
        return sound == m_tracks.end() || sound->second.times.empty() ? INT64_MIN : sound->second.times.back().time;
    }

    // A time on a clock that begins anew after a period: in the period the times of a track are in, where it lies among
    // them, else in the one nearest to them
    [[nodiscard]] int64_t inPeriod(const int track, const int64_t time, const int64_t period) const
    {
        const auto sound = m_tracks.find(track);
        if (sound == m_tracks.end() || sound->second.times.empty())
            return time;
        const int64_t low = sound->second.times.front().time;
        const int64_t high = sound->second.times.back().time;
        const int64_t after = low + ((time - low) % period + period) % period;  // the first such time from low on
        if (after <= high || (time > low - period / 2 && time < high + period / 2))
            return after <= high ? after : time;
        return after - high < low - (after - period) ? after : after - period;
    }

    // Whether a track was read past a time, after so many steps back of its clock
    template <typename Taken>
    [[nodiscard]] bool passed(const int64_t time, const Taken& taken, const int steps = 0) const
    {
        for (const auto& [track, sound] : m_tracks)
            if (!sound.times.empty() && taken(track) &&
                (((steps == 0 ? !sound.restarted : sound.steps == steps) && sound.times.back().time >= time) ||
                 (steps > 0 && sound.steps > steps) || sound.earlierOver(time, time, steps) != nullptr))
                return true;
        return false;
    }

   private:
    static constexpr int64_t NEAR_HOLE = 30;  // seconds
    static constexpr int64_t LOSS_TOLD = 3;   // seconds after a hole within which a loss beside it is waited for
    // a longer step is a silence that is kept, and the sound goes on at its own time after it (TSDemuxer::soundPause,
    // MatroskaDemuxer::soundPause)
    static constexpr int64_t KEPT_PAUSE = 10;  // seconds
    static constexpr size_t EARLIER = 8;
    static constexpr size_t TOLD_KEPT = 64;  // pictureLost
    struct Time
    {
        int64_t time;
        int64_t holds;  // how long the sound is that begins here and before the next time (0, -1: not known)
        bool afterLoss;
    };
    // Where the sound of a PES ends, as far as it is known
    static int64_t soundEnd(const Time& pes) { return pes.time + (std::max)(pes.holds, int64_t{0}); }
    static constexpr size_t MOST_IN_DOUBT = 64;
    // The times of a track, all of them: a file of its own can be read minutes ahead of the picture. Those that step on
    // evenly, holding as much sound, are one run: a film of TrueHD has a thousand a second.
    class Times
    {
       public:
        [[nodiscard]] bool empty() const { return m_empty; }
        [[nodiscard]] const Time& front() const { return m_first; }
        [[nodiscard]] const Time& back() const { return m_last; }
        [[nodiscard]] Time& back() { return m_last; }

        void clear()
        {
            m_runs.clear();
            m_empty = true;
        }

        void push_back(const Time& next)
        {
            if (m_empty)
                m_first = next;
            else
                store(m_last);
            m_last = next;
            m_empty = false;
        }

        // None of those from a time on comes after a loss
        void noLossFrom(const int64_t from)
        {
            if (m_empty)
                return;
            m_last.afterLoss = m_last.afterLoss && m_last.time < from;
            for (auto run = m_runs.rbegin(); run != m_runs.rend() && run->time >= from; ++run) run->afterLoss = false;
        }

        // All of those from a time on do
        void lossFrom(const int64_t from)
        {
            if (m_empty)
                return;
            std::vector<Time> later;
            while (!m_runs.empty())
            {
                Run& run = m_runs.back();
                const int64_t time = run.time + (run.count - 1) * run.step;
                if (time < from)
                    break;
                later.push_back({time, run.holds, true});
                if (--run.count == 0)
                    m_runs.pop_back();
            }
            for (auto next = later.rbegin(); next != later.rend(); ++next) store(*next);
            m_last.afterLoss = m_last.afterLoss || m_last.time >= from;
        }

        // Those from a time on up to three past another one; before: how many of them lie before that one
        [[nodiscard]] std::vector<Time> between(const int64_t from, const int64_t to, size_t& before) const
        {
            std::vector<Time> result;
            before = 0;
            const auto take = [&](const Time& next)
            {
                if (next.time < from)
                    return true;
                if (next.time < to)
                    ++before;
                result.push_back(next);
                return result.size() < before + 3;
            };
            auto run = std::upper_bound(m_runs.begin(), m_runs.end(), from,
                                        [](const int64_t time, const Run& r) { return time < r.time; });
            if (run != m_runs.begin())
                --run;
            for (; run != m_runs.end(); ++run)
            {
                const int64_t skipped =
                    run->step > 0 && run->time < from ? (std::min)((from - run->time) / run->step, run->count - 1) : 0;
                for (int64_t i = skipped; i < run->count; ++i)
                    if (!take({run->time + i * run->step, run->holds, i == 0 && run->afterLoss}))
                        return result;
            }
            if (!m_empty)
                take(m_last);
            return result;
        }

       private:
        struct Run
        {
            int64_t time;  // of the first one
            int64_t step;
            int64_t holds;
            int64_t count;
            bool afterLoss;  // the first one
        };

        void store(const Time& next)
        {
            if (!m_runs.empty())
                if (Run& run = m_runs.back(); !next.afterLoss && next.holds == run.holds)
                    if (const int64_t step = next.time - run.time - run.step * (run.count - 1);
                        run.count == 1 || step == run.step)
                    {
                        run.step = step;
                        ++run.count;
                        return;
                    }
            m_runs.push_back({next.time, 0, next.holds, 1, next.afterLoss});
        }

        std::vector<Run> m_runs;  // all but the last one, whose sound is still counted
        Time m_first{};
        Time m_last{};
        bool m_empty = true;
    };
    // Its reader was told of lost packets of the picture (pictureLost)
    struct Told
    {
        int64_t time;
        int64_t since;
        int64_t decoded;
        [[nodiscard]] bool of(const LostStep& step) const { return step.decoded >= since && step.decoded < decoded; }
    };
    struct Track
    {
        Times times;
        std::vector<Time> doubt;  // those after them that step by more than a second, not sure yet
        int count = 0;            // how many times it has, up to SOUND_STEP_SURE
        int64_t lost = 0;
        bool loss = false;                // packets were lost since the last one kept
        int64_t lossAt = INT64_MIN;       // the first time after a loss of which it is not known what the reader does
        int64_t lossFrom = INT64_MIN;     // the time before it
        int64_t noted = INT64_MIN;        // the last time given to note
        int64_t notedBefore = INT64_MIN;  // and the one before that
        bool restarted = false;           // the times began anew within the file
        int steps = 0;                    // how often its clock went back
        std::vector<Told> pictureLost;
        std::vector<std::pair<int64_t, int64_t>> soundLost;  // soundLost
        // the times from which on that of the picture went back and this one not yet (stepBack)
        std::vector<int64_t> awaited;
        struct Run
        {
            Times times;
            int steps;
        };
        std::vector<Run> earlier;  // those before, up to EARLIER runs

        void push(const Time& next)
        {
            times.push_back(next);
            count = (std::min)(count + 1, SOUND_STEP_SURE);
        }
        // So many times that go on from each other are right; fewer do where a PES holds much sound
        static bool sure(const size_t many, const int64_t length, const int64_t second)
        {
            return many >= SOUND_STEP_SURE || (many >= STEP_SURE && length >= second);
        }
        // Whether the last of those in doubt are so many
        [[nodiscard]] bool agree(const int64_t second) const
        {
            size_t first = doubt.size() - 1;
            while (first > 0 && std::llabs(doubt[first].time - soundEnd(doubt[first - 1])) <= second) --first;
            return sure(doubt.size() - first, doubt.back().time - doubt[first].time, second);
        }

        // The times in doubt are right, but for one or two alone that neither go on nor pause from those before them
        // or to those after them. lastWaits: one or two at the end stay in doubt
        void settle(const int64_t second, const bool lastWaits = false)
        {
            const auto pauses = [second](const int64_t a, const int64_t b)
            { return b > a && b <= a + NEAR_HOLE * second; };
            for (size_t i = 0, end = 0; i < doubt.size(); i = end)
            {
                for (end = i + 1;
                     end < doubt.size() && std::llabs(doubt[end].time - soundEnd(doubt[end - 1])) <= second;)
                    ++end;
                if (lastWaits && end == doubt.size() && end - i <= 2)
                {
                    doubt.erase(doubt.begin(), doubt.begin() + static_cast<std::ptrdiff_t>(i));
                    return;
                }
                const bool goesOn =
                    end < doubt.size() && std::llabs(doubt[end].time - soundEnd(times.back())) <= second;
                // (between two steps back that are awaited there can be as few)
                if (end - i > 2 || end == doubt.size() || awaited.size() > 1 ||
                    (!goesOn &&
                     (pauses(times.back().time, doubt[i].time) || pauses(doubt[end - 1].time, doubt[end].time))))
                    keep(i, end, second);
                else
                    leave(i, end);
            }
            doubt.clear();
        }
        void keep(const size_t first, const size_t end, const int64_t second)
        {
            for (size_t i = first; i < end; ++i)
            {
                Time next = doubt[i];
                next.afterLoss = next.afterLoss || loss;
                loss = false;
                const int64_t last = soundEnd(times.back());
                if (next.time < last - second || next.time > last + NEAR_HOLE * second)
                {
                    // (the first times of a file can be damaged too)
                    if (!awaited.empty() || !earlier.empty() || count >= STEP_SURE)
                    {
                        // (a hole before that step can still be waiting for its answer)
                        if (earlier.size() == EARLIER)
                            earlier.erase(earlier.begin());
                        earlier.push_back({std::move(times), steps});
                        restarted = true;
                        if (next.time < last)
                        {
                            ++steps;
                            if (!awaited.empty())
                                awaited.erase(awaited.begin());
                        }
                    }
                    times = Times();
                    count = 0;
                }
                push(next);
            }
        }

        // Whether the times in doubt are right, those of the sound after a pause or a step back, where one comes that
        // lies near those before them: so many that go on from each other are not damaged, nor are fewer while a step
        // back is awaited, or where their sound would not fit in before that time
        [[nodiscard]] bool paused(const int64_t time, const int64_t second) const
        {
            if (doubt.empty())
                return false;
            int64_t goesOnAt = soundEnd(times.back());
            for (const Time& next : doubt) goesOnAt = next.holds > 0 ? goesOnAt + next.holds : INT64_MIN / 2;
            const size_t many = doubt.size();
            if (awaited.empty() && time >= goesOnAt - second / 10 && many < SOUND_STEP_SURE / 2 &&
                !sure(many, doubt.back().time - doubt.front().time, second))
                return false;
            for (size_t i = 1; i < doubt.size(); ++i)
                if (std::llabs(doubt[i].time - soundEnd(doubt[i - 1])) > second)
                    return false;
            return true;
        }

        // The times in doubt were damaged
        void leaveOut()
        {
            leave(0, doubt.size());
            doubt.clear();
        }
        // Their sound is that of the last one before them
        void leave(const size_t first, const size_t end)
        {
            int64_t& holds = times.back().holds;
            for (size_t i = first; i < end; ++i)
            {
                holds = holds >= 0 && doubt[i].holds >= 0 ? holds + doubt[i].holds : -1;
                loss = loss || doubt[i].afterLoss;
            }
        }

        // the first of the earlier runs that reaches over a hole (nullptr: none), after so many steps back (0: any)
        [[nodiscard]] const Times* earlierOver(const int64_t from, const int64_t to, const int after) const
        {
            for (const Run& run : earlier)
                if ((after == 0 || run.steps == after) && run.times.front().time <= from && run.times.back().time >= to)
                    return &run.times;
            return nullptr;
        }
    };

    // Whether a run of times of a track pauses at a hole; readTo: how far it has to be read for the answer that it runs
    // on
    [[nodiscard]] Answer judge(const Times& sound, const int64_t from, const int64_t to, const int64_t length,
                               const int64_t readTo, const BesideLoss* loss, const Track& track,
                               const bool noMore) const
    {
        // the times up to NEAR_HOLE seconds before and after the hole, and a few more
        size_t high = 0;
        const std::vector<Time> times = sound.between(from - NEAR_HOLE * m_second, to + NEAR_HOLE * m_second, high);
        const int64_t usual = usualStep(times, high, from, to);
        const int64_t offSound = stepsOffSound(times, high, from, to);
        int64_t pause = 0;
        size_t begins = 0;  // the PES from which and to which the steps are added up
        size_t ends = 0;
        bool quiet = false;
        // (a silence around a step of the picture of more than 2 s is not kept but closed, as a shorter one is)
        const bool jump = to - from > 2 * m_second;
        const auto around = [&](const size_t i) { return times[i].time > from && times[i - 1].time < to; };
        const auto kept = [&](const size_t i)
        { return times[i].time - times[i - 1].time > KEPT_PAUSE * m_second && !(jump && around(i)); };
        for (size_t i = high; i-- > 1 && times[i].time > from;) quiet = quiet || (around(i) && kept(i));
        // Beside lost pictures only the silence whose middle lies at their step: a pause of the sound beside it, that
        // the picture ran on in or that another step holds, is none of it. (Where in a PES of several frames the
        // silence is is not known: it can lie before each of them, or after the last.) And where the reader of the
        // sound was told of a loss at a pause, or at the time after it, and the pause is about as long as what the
        // picture lost there, it goes on at the time of the source as the picture does; but not at a pause alone,
        // before the loss (the picture closes it then, and tells it to the reader of the sound). That can be another
        // loss than the one at this step: sound that lies earlier or later in the file than its picture stands
        // elsewhere when it is read. What is closed at that loss is not lost there.
        const auto beside = [&](const size_t i, const int64_t silent, const int64_t first, const int64_t last)
        {
            const int64_t half = (std::max)(silent, int64_t{0}) / 2;
            return times[i].time - half < first - m_second / BESIDE ||
                   times[i - 1].time + half > last + m_second / BESIDE;
        };
        const auto elsewhere = [&](const size_t i, const int64_t silent)
        { return loss != nullptr && beside(i, silent, from, to); };
        const auto silence = [&](const size_t i)
        {
            const int64_t step = times[i].time - times[i - 1].time;
            const int64_t holds = times[i - 1].holds;
            return offSound >= 0 && holds > 0 ? step - holds : (std::max)(step - usual, int64_t{0});
        };
        // (a pause that the sound's own loss lies close behind: its reader keeps both as one)
        const auto withLoss = [&](const size_t i)
        {
            return loss != nullptr &&
                   std::any_of(track.soundLost.begin(), track.soundLost.end(), [&](const auto& lost)
                               { return times[i - 1].time >= lost.first && times[i].time <= lost.second; });
        };
        // (how much of a loss is a pause, where that is not known yet: what the sound is silent there, once it is read
        // that far; of the loss that is asked for, but for the silence at i, which is looked at)
        bool unread = false;
        const auto lostIn = [&](const LostStep& step, const size_t at)
        {
            int64_t closed = step.closed;
            if (closed < 0)
            {
                unread = unread || sound.back().time < step.to + m_second / BESIDE;
                closed = 0;
                for (size_t i = 1; i < times.size(); ++i)
                    if (const int64_t silent = silence(i); silent > usual / 2 && !(step.asked && i == at) &&
                                                           !times[i].afterLoss && !withLoss(i) &&
                                                           !beside(i, silent, step.from, step.to))
                        closed += silent;
            }
            return (std::max)(step.longerBy - closed, int64_t{0});
        };
        const auto asLost = [&](const size_t i, const int64_t silent, const Told& told)
        {
            if (!loss->own && silent <= to - from + m_second / BESIDE)
                return false;
            if (silent <= m_second / 4)
                return true;  // (a loss can take no picture)
            for (size_t first = 0; loss->own && first < loss->lost.size(); ++first)
            {
                int64_t run = 0;
                for (size_t last = first; last < loss->lost.size() && told.of(loss->lost[last]); ++last)
                    if (run += lostIn(loss->lost[last], i); std::llabs(silent - run) <= m_second / 4)
                        return true;
            }
            return false;
        };
        const auto onTime = [&](const size_t i, const int64_t silent)
        {
            return loss != nullptr &&
                   std::any_of(track.pictureLost.begin(), track.pictureLost.end(),
                               [&](const Told& told)
                               {
                                   return told.time >= times[i].time &&
                                          told.time <= times[(std::min)(i + 1, times.size() - 1)].time &&
                                          (loss->elsewhere || asLost(i, silent, told));
                               });
        };
        for (size_t i = high; i-- > 1 && times[i].time > from - m_second;)
            if (times[i - 1].time < to + m_second && !times[i].afterLoss && !kept(i) && !withLoss(i))
            {
                const int64_t silent = silence(i);
                if (elsewhere(i, silent) || (silent > usual / 2 && onTime(i, silent)))
                    continue;
                pause += silent;
                begins = i - 1;
                ends = (std::max)(ends, i);
            }
        // (beside lost pictures the times after it can be those after a loss of the sound: only the silence itself)
        if (offSound >= 0 && ends > 0)
        {
            const int64_t late = lateness(times, 0, begins, begins + 2) - lateness(times, begins, ends, ends, to);
            pause += loss != nullptr ? (std::min)(late, int64_t{0}) : late;
        }
        pause -= (std::max)(offSound, int64_t{0});
        if (sound.front().time > from || usual <= 0)
            return Answer::Unknown;
        if (quiet)
            return Answer::Silent;
        if (unread && !noMore)
            return Answer::Unknown;
        if (pause * 2 >= length)
            return Answer::Paused;
        return sound.back().time >= readTo ? Answer::RunsOn : Answer::Unknown;
    }

    // The longest step of the first high times away from the hole, pauses left out (0: not known)
    [[nodiscard]] int64_t usualStep(const std::vector<Time>& times, const size_t high, const int64_t from,
                                    const int64_t to) const
    {
        std::vector<int64_t> steps;
        for (size_t i = 1; i < high; ++i)
            if (times[i].time <= from - m_second || times[i - 1].time >= to + m_second)
                steps.push_back(times[i].time - times[i - 1].time);
        if (steps.empty())
            for (size_t i = 1; i < high; ++i) steps.push_back(times[i].time - times[i - 1].time);
        if (steps.empty())
            return 0;
        const auto middle = steps.begin() + static_cast<std::ptrdiff_t>(steps.size() / 2);
        std::nth_element(steps.begin(), middle, steps.end());
        const int64_t median = *middle;
        int64_t usual = median;
        for (const int64_t step : steps)
            if (step <= 2 * median)
                usual = (std::max)(usual, step);
        return usual;
    }

    // Where it is known how much sound the PES of a track hold, a long step is a pause by what its sound does not fill:
    // they may hold as many frames as fit a size, and a short pause that comes again may be no longer than a usual
    // step. How far the steps are off the sound in them away from the hole, as the times of a recorder may be (three
    // times the middle one); -1: the sound is not known, or its count does not fit the times: neither the middle step
    // nor the mean one does. (A pause moves the mean; times that go back by more than a PES, of which the later ones
    // are kept, move the middle.)
    [[nodiscard]] int64_t stepsOffSound(const std::vector<Time>& times, const size_t high, const int64_t from,
                                        const int64_t to) const
    {
        int64_t all = 0;  // of the sound known, and in how many PES
        int64_t known = 0;
        int64_t allOff = 0;
        std::vector<int64_t> off;
        for (size_t i = 1; i < high; ++i)
        {
            const int64_t holds = times[i - 1].holds;
            if (holds <= 0)
                continue;
            all += holds;
            ++known;
            if (!times[i].afterLoss && (times[i].time <= from - m_second || times[i - 1].time >= to + m_second))
            {
                off.push_back(times[i].time - times[i - 1].time - holds);
                allOff += off.back();
            }
        }
        if (known == 0)
            return -1;
        if (off.empty())
            return 0;
        const auto middle = off.begin() + static_cast<std::ptrdiff_t>(off.size() / 2);
        std::nth_element(off.begin(), middle, off.end());
        const int64_t mean = allOff / static_cast<int64_t>(off.size());
        if (std::llabs(*middle) * 8 > all / known && std::llabs(mean) * 8 > all / known)
            return -1;
        for (int64_t& step : off) step = std::llabs(step);
        std::nth_element(off.begin(), middle, off.end());
        return *middle * 3;
    }

    // How much later the PES at stands than the sound in the PES around it puts it, against the middle one of up to
    // five: two before it and as many after it, up to last, or where last is at itself, four before it. None before
    // first, none that begins before the time notBefore, and none past a loss or a PES whose sound is not known.
    [[nodiscard]] static int64_t lateness(const std::vector<Time>& times, const size_t first, const size_t at,
                                          const size_t last, const int64_t notBefore = INT64_MIN)
    {
        std::array<int64_t, 5> late{};
        size_t count = 1;
        const auto step = [&](const size_t i) { return times[i].time - times[i - 1].time - times[i - 1].holds; };
        const auto told = [&](const size_t i) { return !times[i].afterLoss && times[i - 1].holds > 0; };
        int64_t apart = 0;
        for (size_t i = at; i > first && count < (last > at ? 3U : 5U) && told(i); --i)
        {
            if (times[i - 1].time < notBefore)
                break;
            apart += step(i);
            late[count++] = apart;
        }
        apart = 0;
        const size_t before = count - 1;
        for (size_t i = at + 1; i <= last && i <= at + before && i < times.size() && told(i); ++i)
        {
            apart -= step(i);
            late[count++] = apart;
        }
        if (count % 2 == 0)
            --count;
        const auto middle = late.begin() + static_cast<std::ptrdiff_t>(count / 2);
        std::nth_element(late.begin(), middle, late.begin() + static_cast<std::ptrdiff_t>(count));
        return *middle;
    }

    int64_t m_second;
    std::map<int, Track> m_tracks;
};

// ** PICTURES LOST BESIDE A PAUSE OF PICTURE AND SOUND. ** After a loss the picture goes on at its time of the source,
// from the next key picture (MPEGStreamReader::lossMove). Where the source pauses there too, or before that key
// picture, that time holds the pause, but the sound closes it: the picture came late by the pause, to the end. So each
// step of the picture's decoding times in a loss, among the last pictures before it and while its marks run on, that is
// longer than the others is asked of the sound: what the sound closes there is taken off the times of the marks from
// that picture on. The marks wait until the sound is read that far, and the picture's data with them (firstWaiting).
//
// ** A PICTURE CAN BE DECODED BEFORE THE PAUSE AND SHOWN AFTER IT. ** With pictures shown out of their order the
// decoding times step on at the pause only some pictures later than the first one shown after it. The time of showing
// of such a picture holds the pause, its decoding time does not: with only the pictures from that step on made less by
// the pause, one that a loss is measured at kept it, and the picture came late by the pause, to the end (H.264, HEVC
// and VVC with several B pictures in a row). Such a picture is shown longer after its decoding than those before it:
// its mark waits until the decoding times have come to where the step would be (early), and the pause is taken off its
// time of showing alone (closedShown).
//
// Picture: as of PictureHoles, with an int64_t byte, where it begins in the data of the track. Mark: what is handed to
// the reader, with a member picture.
template <typename Picture, typename Mark>
class LossPauses
{
   public:
    struct Step
    {
        Picture before;  // the pictures around it, in decoding order
        Picture after;
        int64_t from;  // when they are shown, but for the order of the pictures
        int64_t to;
        int64_t step;           // the usual one
        int64_t longerBy;       // than that
        bool lost;              // packets of the picture are missing in it
        int64_t number = 0;     // of the long steps: two can end at the same picture in decoding order
        bool newClock = false;  // within a second after a step of the clock
        int64_t count = 0;      // the pictures read by then
        int64_t decoded = 0;    // when the picture before it is
    };

    // second: in the unit of the times
    explicit LossPauses(const int64_t second) : m_second(second) {}

    // The next picture in decoding order; decoded: when it is decoded; timed: its times are right, and on the clock of
    // the one before; lost: packets are missing before it
    void add(const Picture& picture, const int64_t decoded, const bool timed, const bool lost)
    {
        if (!timed)
        {
            m_last = INT64_MIN;
            noMore();
            m_usualLeads.clear();
            return;
        }
        noteEarly(picture, decoded);
        if (m_lastTimed != INT64_MIN && (decoded < m_lastTimed - m_second || decoded > m_lastTimed + 10 * m_second))
            m_clockFrom = decoded;
        m_lastTimed = decoded;
        m_leads.push_back(picture.pts - decoded);
        if (m_leads.size() > KEPT)
            m_leads.pop_front();
        if (m_last != INT64_MIN && decoded > m_last)
        {
            const int64_t step = decoded - m_last;
            int64_t usual = 0;
            int64_t longest = 0;
            usualSteps(usual, longest);
            if (usual > 0 && step > longest + usual / 2)
            {
                const int64_t lead = (std::max)(*std::min_element(m_leads.begin(), m_leads.end()), int64_t{0});
                if (step <= 10 * m_second)
                    m_long.push_back(
                        Step{m_before, picture, m_last + lead, decoded + lead, usual, step - usual, lost, ++m_number,
                             m_clockFrom != INT64_MIN && m_last >= m_clockFrom && m_last < m_clockFrom + m_second,
                             m_count, m_last});
                if (m_long.size() > KEPT)
                    m_long.pop_front();
                if (++m_longInRow > 3)  // the pictures come at another rate
                    m_steps.clear();
            }
            else
            {
                m_longInRow = 0;
                m_steps.push_back(step);
                if (m_steps.size() > KEPT)
                    m_steps.pop_front();
            }
        }
        else if (m_last != INT64_MIN && m_last - decoded <= m_second)
            return;  // (times of showing alone, in decoding order: the latest one counts)
        m_last = decoded;
        m_before = picture;
    }

    // The next picture is one of another file: the steps not asked yet are none of its loss, and those asked lie close
    // to none of it, wherever its times begin. lastByte: where the last picture of this file begins
    void endFile(const int64_t lastByte)
    {
        m_fileEnds.push_back(lastByte);
        m_long.clear();
        m_asked.clear();
        noMore();
        m_usualLeads.clear();
        m_last = m_lastTimed = m_clockFrom = INT64_MIN;
    }

    // No picture comes that could tell more
    void noMore()
    {
        for (Early& early : m_early) early.passed = true;
        m_passedTo = m_number;
    }
    // A picture shown longer after its decoding than those before it: it can be shown after a pause it is decoded
    // before
    [[nodiscard]] bool early(const int64_t byte) const
    {
        const Early* early = earlyAt(byte);
        return early != nullptr && !early->passed;
    }

    // The marks of a loss go to the reader: the long steps since a picture are asked of the sound
    void ask(const int64_t sinceByte)
    {
        for (const Step& step : m_long)
            if (step.after.byte > sinceByte && step.number > m_askedTo)
            {
                // (before the mark of a picture decoded before it and shown after it, which waits for it)
                const auto place = std::find_if(
                    m_waiting.begin(), m_waiting.end(),
                    [&](const Waiting& next)
                    {
                        const Early* early = next.early && !next.asked ? earlyAt(next.mark.picture.byte) : nullptr;
                        return early != nullptr && inOneFile(early->byte, step.after.byte) &&
                               shownAfter(step.from, step.to, early->pts);
                    });
                m_waiting.insert(place, {step, Mark{}, true, false});
                m_askedTo = step.number;
            }
    }

    // A mark: true where it waits for the answers before it
    bool waits(const Mark& mark)
    {
        const bool early = this->early(mark.picture.byte);
        if (m_waiting.empty() && !early)
            return false;
        m_waiting.push_back({Step{}, mark, false, early});
        return true;
    }
    [[nodiscard]] bool waiting() const { return !m_waiting.empty(); }

    // Where the data begins that is held back until its marks are known (INT64_MAX: nowhere)
    [[nodiscard]] int64_t firstWaiting() const
    {
        // (they are asked in the order of their places, but for those a picture before them waits for)
        int64_t first = INT64_MAX;
        bool asked = false;
        for (const Waiting& next : m_waiting)
        {
            if (next.early && !next.asked)
                return (std::min)(first, next.mark.picture.byte);
            if (next.asked && !asked)
                first = next.step.after.byte;
            asked = asked || next.asked;
        }
        return first;
    }

    // A step right before the loss that packets are not missing in and that the sound keeps: the pictures are counted
    // on over it, and measured after it, the picture came early by it, to the end. So much is taken off the time of the
    // mark of a picture at a byte of the data, the marks in the order they go to the reader (before: it is one before a
    // loss), for the count to be measured as before that step. pts: closedBefore; since: the steps after this byte
    // count (-1: after the first of those marks). steps: those it is made of, each with the picture after it.
    struct Kept
    {
        int64_t byte;
        int64_t length;
    };
    [[nodiscard]] int64_t keptBefore(const int64_t byte, const bool before, std::vector<Kept>& steps,
                                     const int64_t pts = INT64_MAX, const int64_t since = -1)
    {
        if (!before)
        {
            if (m_firstBefore >= 0)
                m_afterLoss = byte;  // (the marks before a loss are followed by the one after it)
            m_firstBefore = -1;
            return 0;
        }
        if (m_firstBefore < 0)
            m_firstBefore = byte;
        int64_t length = 0;
        for (const auto& [number, kept] : m_kept)
            if (kept.byte > (since < 0 ? m_firstBefore : since) && kept.byte <= byte && !shownBefore(kept, byte, pts) &&
                // (after an earlier loss the picture went on at its time of the source, with the steps before that
                // loss)
                (kept.byte > m_afterLoss || byte < m_afterLoss))
            {
                length += kept.length;
                steps.push_back({kept.byte, kept.length});
            }
        return length;
    }

    // How much is closed before the picture at a byte of the data. pts: when it is shown, on the clock of the steps,
    // where the place of a step is that of the first picture shown after it: in decoding order, pictures shown before
    // the step can follow that one.
    [[nodiscard]] int64_t closedBefore(const int64_t byte, const int64_t pts = INT64_MAX) const
    {
        int64_t closed = 0;
        for (const Closed& pause : m_closed)
            if (pause.byte <= byte && !shownBefore(pause, byte, pts))
                closed += pause.length;
        return closed;
    }

    // How much is closed between the picture at a byte of the data and the time it is shown at. ofShowing: the steps
    // are those of the times of showing; else a picture shown no longer after its decoding than others is shown before
    // the pause, though a short pause can seem to end before that.
    [[nodiscard]] int64_t closedShown(const int64_t byte, const int64_t pts, const bool ofShowing = false) const
    {
        if (!ofShowing && earlyAt(byte) == nullptr)
            return 0;
        int64_t closed = 0;
        for (const Closed& pause : m_closed)
            if (pause.byte > byte && shownAfter(pause.from, pause.to, pts) && inOneFile(byte, pause.byte))
                closed += pause.length;
        return closed;
    }

    // How much is closed between when the picture at a byte of the data is decoded and when it is shown, both on the
    // clock of the steps, which are those of the times of showing
    [[nodiscard]] int64_t closedAhead(const int64_t byte, const int64_t decoded, const int64_t pts) const
    {
        int64_t closed = 0;
        for (const Closed& pause : m_closed)
            if (const int64_t middle = pause.from + (pause.to - pause.from) / 2;
                decoded < middle && pts >= middle &&
                inOneFile((std::min)(byte, pause.byte), (std::max)(byte, pause.byte)))
                closed += pause.length;
        return closed;
    }

    // A picture decoded before a pause that the sound keeps and shown after it, with pictures lost in it: how far its
    // time of showing lies off the count of the pictures is not known, so it measures nothing before the loss, or only
    // where no other picture does. (Both times on the clock of the steps, which are those of the times of showing.)
    [[nodiscard]] bool keptAhead(const int64_t byte, const int64_t decoded, const int64_t pts) const
    {
        return std::any_of(m_keptLost.begin(), m_keptLost.end(),
                           [&](const Closed& pause)
                           {
                               const int64_t middle = pause.from + (pause.to - pause.from) / 2;
                               return decoded < middle && pts >= middle &&
                                      inOneFile((std::min)(byte, pause.byte), (std::max)(byte, pause.byte));
                           });
    }

    // sound(step, length, lost, answer): what the sound does there (SoundTimes::over, BesideLoss), false where it is
    // not read that far;
    // closed(byte, from, to, length): so much of the step is closed, for the pictures from the one at byte on;
    // hand(mark): a mark that waited goes to the reader
    template <typename Sound, typename Close, typename Hand>
    void settle(const Sound& sound, const Close& closed, const Hand& hand)
    {
        while (!m_waiting.empty())
        {
            if (!m_waiting.front().asked)
            {
                const Mark mark = m_waiting.front().mark;
                if (m_waiting.front().early && !stepsPassed(mark.picture.byte))
                    return;
                m_waiting.pop_front();
                hand(mark);
                continue;
            }
            const Step step = m_waiting.front().step;
            // (half a second more of the picture, for a pause right behind the loss: leaveNext)
            const bool moreToCome =
                step.number > m_passedTo && m_last < step.to + m_second / 2 && m_count - step.count < 2 * REORDER;
            if (m_waiting.front().early && moreToCome)
                return;
            leaveOutAsked(step);
            // (the silence of two steps close to each other is that of both: asked for them together)
            constexpr int64_t NEAR = 2;
            const bool together = !m_asked.empty() && step.from >= m_asked.front().from &&
                                  step.from <= m_asked.back().to + NEAR * m_second / SoundTimes::BESIDE;
            Step whole = step;
            bool own = step.lost;
            int64_t before = 0;
            if (together)
            {
                whole.from = m_asked.front().from;
                for (const Closed& asked : m_asked)
                {
                    whole.longerBy += asked.longerBy;
                    own = own || asked.lost;
                    before += asked.length;
                }
            }
            SoundTimes::BesideLoss lost;
            lost.own = own;
            for (const Step& other : m_long)
                if (const auto known = m_closedOf.find(other.number); other.lost)
                    lost.lost.push_back({other.longerBy, other.from, other.to, other.decoded,
                                         known != m_closedOf.end() ? known->second : -1, other.number == step.number});
            int64_t length = 0;
            if (!soundCloses(whole, lost, sound, length))
                return;
            if (step.lost && length > before)
            {
                if (moreToCome)
                {
                    m_waiting.front().early = true;
                    return;
                }
                if (!leaveNext(step, whole, lost, sound, before, length))
                    return;
            }
            m_waiting.pop_front();
            // (more than this step has: the ones before it hold it, whose silence was not told apart from what is lost
            // beside them)
            int64_t rest = length - before - step.longerBy;
            if (together)
                for (auto asked = m_asked.rbegin(); asked != m_asked.rend() && rest > step.step / 2; ++asked)
                    if (const int64_t more = (std::min)(rest, asked->longerBy - asked->length); more > step.step / 2)
                    {
                        rest -= more;
                        asked->length += more;
                        if (const auto known = m_closedOf.find(asked->number); known != m_closedOf.end())
                            known->second += more;
                        if (const auto kept = m_kept.find(asked->number); kept != m_kept.end())
                            kept->second.length -= more;
                        m_closed.push_back(
                            {asked->byte, asked->from, asked->to, more, more, asked->lost, asked->number});
                        closed(firstShown(m_closed.back()), asked->from, asked->to, more);
                    }
            length = (std::min)(length - before, step.longerBy);
            if (length <= step.step / 2)
                length = 0;
            // (one with nothing missing in it is closed as a whole, as beside no loss: the silence is known to a PES or
            // block of the sound only)
            else if (!step.lost && length * 2 >= step.longerBy)
                length = step.longerBy;
            if (step.lost)
                m_closedOf[step.number] = length;
            if (m_closedOf.size() > KEPT)
                m_closedOf.erase(m_closedOf.begin());
            if (!together)
                m_asked.clear();
            m_asked.push_back({step.after.byte, step.from, step.to, length, step.longerBy, step.lost, step.number});
            // (not right after a step of the clock: a PES or two of the sound on that clock do not tell whether it
            // keeps the step or closes it with the clock's, and taken for kept the picture came late by it, to the end)
            if (!step.lost && !step.newClock && step.longerBy - length > step.step / 2)
            {
                m_kept[step.number] = m_asked.back();
                m_kept[step.number].length = step.longerBy - length;
                if (m_kept.size() > KEPT)
                    m_kept.erase(m_kept.begin());
            }
            if (step.lost && step.longerBy - length > m_second / SoundTimes::BESIDE)
            {
                m_keptLost.push_back(m_asked.back());
                if (m_keptLost.size() > KEPT)
                    m_keptLost.pop_front();
            }
            if (length == 0)
                continue;
            m_closed.push_back(m_asked.back());
            closed(firstShown(m_closed.back()), step.from, step.to, length);
        }
    }

   private:
    static constexpr size_t KEPT = 16;
    struct Waiting
    {
        Step step;
        Mark mark;
        bool asked;  // the step, not the mark
        bool early;  // the mark waits for the decoding times (stepsPassed); a step that the sound answered: for more
                     // of the picture
    };
    struct Closed
    {
        int64_t byte;
        int64_t from;
        int64_t to;
        int64_t length;
        int64_t longerBy;  // of the step
        bool lost;
        int64_t number;
    };

    // A picture shown longer after its decoding than those before it
    struct Early
    {
        int64_t byte;
        int64_t pts;
        int64_t due;    // decoding times up to here are before it
        int64_t count;  // the pictures read by then
        bool passed;    // no mark waits for it any more
    };
    void noteEarly(const Picture& picture, const int64_t decoded)
    {
        ++m_count;
        int64_t usual = 0;
        int64_t longest = 0;
        usualSteps(usual, longest);
        const int64_t lead = picture.pts - decoded;
        if (usual > 0 && m_usualLeads.size() > 3)
        {
            const int64_t most = *std::max_element(m_usualLeads.begin(), m_usualLeads.end());
            // (a stream that begins to order its pictures deeper goes on so: more than a few in a row are usual)
            if (lead > most + usual / 2 && lead <= most + 10 * m_second && ++m_earlyInRow <= REORDER)
            {
                m_early.push_back({picture.byte, picture.pts, picture.pts - most - usual / 2, m_count, false});
                if (m_early.size() > KEPT)
                    m_early.pop_front();
                return;
            }
        }
        m_earlyInRow = 0;
        m_usualLeads.push_back(lead);
        if (m_usualLeads.size() > KEPT)
            m_usualLeads.pop_front();
    }
    [[nodiscard]] const Early* earlyAt(const int64_t byte) const
    {
        for (const Early& early : m_early)
            if (early.byte == byte)
                return &early;
        return nullptr;
    }
    // The decoding times have come to where a step before the picture at byte is shown would be
    [[nodiscard]] bool stepsPassed(const int64_t byte) const
    {
        const Early* early = earlyAt(byte);
        return early == nullptr || early->passed || m_last >= early->due || m_count - early->count >= REORDER;
    }
    [[nodiscard]] bool shownAfter(const int64_t from, const int64_t to, const int64_t pts) const
    {
        return pts >= from + (to - from) / 2 && pts <= to + 2 * m_second;
    }
    // No other file begins between two pictures
    [[nodiscard]] bool inOneFile(const int64_t byte, const int64_t later) const
    {
        return std::none_of(m_fileEnds.begin(), m_fileEnds.end(),
                            [&](const int64_t end) { return byte <= end && later > end; });
    }
    // The first picture shown after a pause, in decoding order
    [[nodiscard]] int64_t firstShown(const Closed& pause) const
    {
        int64_t first = pause.byte;
        for (const Early& early : m_early)
            if (early.byte < first && shownAfter(pause.from, pause.to, early.pts))
                first = early.byte;
        return first;
    }

    // Pictures lost again and again, close to each other: the steps more than two seconds before this one are asked for
    // no longer, up to one whose sound holds nothing that was closed at those
    void leaveOutAsked(const Step& step)
    {
        constexpr size_t MOST = 64;
        size_t leave = m_asked.size() > MOST ? m_asked.size() - MOST : 0;
        int64_t closedTo = INT64_MIN;  // the end of the last one closed
        for (size_t i = 0; i + 1 < m_asked.size() && m_asked[i].to < step.from - 2 * m_second; ++i)
        {
            if (m_asked[i].length > 0)
                closedTo = m_asked[i].to;
            if (closedTo < m_asked[i + 1].from - m_second / SoundTimes::BESIDE)
                leave = (std::max)(leave, i + 1);
        }
        m_asked.erase(m_asked.begin(), m_asked.begin() + static_cast<std::ptrdiff_t>(leave));
    }

    // Whether the picture at a byte is shown before the step (up to a second before it: the clock can begin anew after
    // the step). A picture of a later file is not, wherever the clock of that file stands: set against the times of the
    // file before, a pause closed in one file of a join of Matroska files was taken off some marks of a loss in the
    // next file and not off others, and the picture there came late by the pause, to the end.
    [[nodiscard]] bool shownBefore(const Closed& step, const int64_t byte, const int64_t pts) const
    {
        if (std::any_of(m_fileEnds.begin(), m_fileEnds.end(),
                        [&](const int64_t end) { return step.byte <= end && byte > end; }))
            return false;
        return pts < step.from + (step.to - step.from) / 2 && pts >= step.from - m_second;
    }

    // The middle one of the last steps, and the longest one up to twice as long (pulldown, fields beside frames)
    void usualSteps(int64_t& usual, int64_t& longest) const
    {
        if (m_steps.size() < 3)
            return;
        std::vector<int64_t> steps(m_steps.begin(), m_steps.end());
        std::sort(steps.begin(), steps.end());
        usual = steps[steps.size() / 2];
        for (const int64_t step : steps)
            if (step <= 2 * usual)
                longest = step;
    }

    // ** A SHORT PAUSE RIGHT AFTER A LOSS IS NONE OF IT. ** Beside a loss the sound's silence is known to an eighth of
    // a second: a pause of up to a quarter that begins right after the picture the loss ends at was taken for one in
    // the loss, and the picture came early by the pictures lost, to the end, each time. Where the next step of the
    // pictures lies so close and nothing is lost in it, only what the sound closes at both together more than at that
    // one alone is closed in the loss. False: not all is read yet
    template <typename Sound>
    bool leaveNext(const Step& step, const Step& whole, const SoundTimes::BesideLoss& lost, const Sound& sound,
                   const int64_t before, int64_t& length) const
    {
        const auto next = std::find_if(m_long.begin(), m_long.end(),
                                       [&](const Step& other)
                                       {
                                           return other.number > step.number && !other.lost &&
                                                  other.from >= step.to - step.step &&
                                                  other.from <= step.to + m_second / SoundTimes::BESIDE;
                                       });
        if (next == m_long.end())
            return true;
        Step both = whole;
        both.to = next->to;
        both.longerBy += next->longerBy;
        int64_t all = 0;
        int64_t own = 0;
        if (!soundCloses(both, lost, sound, all) || !soundCloses(*next, {}, sound, own))
            return false;
        length = (std::min)(length, (std::max)(all - own, before));
        return true;
    }

    // How long the sound is silent there, which is asked for by lengths: it pauses where that is at least half of one
    template <typename Sound>
    bool soundCloses(const Step& step, const SoundTimes::BesideLoss& lost, const Sound& sound, int64_t& length) const
    {
        auto answer = SoundTimes::Answer::None;
        if (!sound(step, step.step, lost, answer))
            return false;
        if (answer != SoundTimes::Answer::Paused)
            return true;
        int64_t least = step.step / 2;
        int64_t most = step.longerBy + 1;
        while (most - least > m_second / 1000)
        {
            const int64_t middle = least + (most - least) / 2;
            if (sound(step, 2 * middle, lost, answer) && answer == SoundTimes::Answer::Paused)
                least = middle;
            else
                most = middle;
        }
        length = most > step.longerBy ? step.longerBy : least;
        return true;
    }

    int64_t m_second;
    int64_t m_last = INT64_MIN;       // the decoding time of the picture before
    int64_t m_clockFrom = INT64_MIN;  // that of the first one after the last step of the clock
    int64_t m_lastTimed = INT64_MIN;  // that of the last one with a right time
    Picture m_before{};
    std::deque<int64_t> m_leads;        // of the last pictures: when they are shown less when they are decoded
    static constexpr int REORDER = 16;  // pictures
    std::deque<int64_t> m_usualLeads;   // of those that are not early
    std::deque<Early> m_early;
    int m_earlyInRow = 0;
    int64_t m_count = 0;  // the pictures read
    std::deque<int64_t> m_steps;
    std::deque<Step> m_long;  // the last steps longer than those
    int m_longInRow = 0;
    int64_t m_number = 0;
    int64_t m_askedTo = 0;                  // the number of the last step asked
    int64_t m_passedTo = 0;                 // that of the last one no picture comes after that could tell more
    std::map<int64_t, int64_t> m_closedOf;  // by its number: how much of a step with pictures lost in it is closed
    std::map<int64_t, Closed> m_kept;       // keptBefore: by the number of the step
    std::deque<Closed> m_keptLost;          // the last steps with pictures lost in them that the sound keeps
    std::vector<int64_t> m_fileEnds;        // the last picture of each file before this one
    int64_t m_afterLoss = -1;               // the mark after the last loss
    int64_t m_firstBefore = -1;             // the first of the marks before the loss that is told now
    std::deque<Waiting> m_waiting;          // in the order they go to the reader
    std::vector<Closed> m_closed;
    std::vector<Closed> m_asked;  // the last steps asked, close to each other
};

// The sound of a file of a join that is read, kept for the holes of another file: that one may be read behind it
struct SoundPart
{
    std::shared_ptr<const SoundTimes> times;  // (none: the file after it runs on from it, and is being read)
    std::map<int, int64_t> base;              // by track: its first picture, or where it has none, its sound
    int64_t start = INT64_MIN;                // on the timeline of the join (INT64_MIN: not known)
};

#endif  // PICTURE_HOLES_H_
