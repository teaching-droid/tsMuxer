// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef CLOSED_PAUSES_H_
#define CLOSED_PAUSES_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

// ** WHERE A TIME OF THE SOURCE IS IN THE OUTPUT. ** A pause that picture and sound share is left out, and what follows
// it comes earlier by as much: a chapter after it as well. Times in ns from the start of the source, its files one
// after the other, before any cut.
class ClosedPauses
{
   public:
    // to: where the picture goes on after the pause; length: how much earlier it is shown. In the order of the source.
    void add(const int64_t to, const int64_t length)
    {
        if (length > 0)
            m_pauses.push_back({to, length});
    }
    [[nodiscard]] bool empty() const { return m_pauses.empty(); }
    [[nodiscard]] bool operator==(const ClosedPauses& other) const { return m_pauses == other.m_pauses; }

    // A time inside a pause is where the picture goes on after it
    [[nodiscard]] int64_t placed(const int64_t time) const
    {
        int64_t closed = 0;
        for (const Pause& pause : m_pauses)
        {
            if (time < pause.to)
                return (std::min)(time, pause.to - pause.length) - closed;
            closed += pause.length;
        }
        return time - closed;
    }

    // ** A CHAPTER LESS THAN HALF A PICTURE FROM A PICTURE IS AT THAT PICTURE. ** The time of a picture in the output
    // is counted from picture to picture, that of a chapter from the times of the source without the pauses. Where
    // those are rounded, as the whole milliseconds of a Matroska file, the two are up to a millisecond further apart
    // with each pause, to either side. A split looks for the picture of a chapter within this many ns.
    [[nodiscard]] int64_t slack() const { return m_slack; }
    // The chapter playing where a cut starts is the last one at or before the cut, and with a closed pause also one
    // that is this near after it: until what time a chapter is the one playing. The nearest of several is taken, so
    // that the others keep a place of their own.
    [[nodiscard]] int64_t playingUntil(const int64_t cut, const std::vector<int64_t>& chapters) const
    {
        int64_t found = cut, nearest = m_pauses.empty() ? 0 : m_slack;
        for (const int64_t chapter : chapters)
            if (chapter > cut - nearest && chapter < cut + nearest)
            {
                nearest = chapter > cut ? chapter - cut : cut - chapter;
                found = (std::max)(cut, chapter);
            }
        return found;
    }
    void setPicture(const int64_t length)  // how long a picture is shown, in ns
    {
        m_slack = (std::clamp)(length * 9 / 20, MIN_SLACK, MAX_SLACK);
    }

   private:
    static constexpr int64_t MIN_SLACK = 1000000;
    static constexpr int64_t MAX_SLACK = 20000000;
    int64_t m_slack = MIN_SLACK;
    struct Pause
    {
        int64_t to;
        int64_t length;
        [[nodiscard]] bool operator==(const Pause& other) const { return to == other.to && length == other.length; }
    };
    std::vector<Pause> m_pauses;
};

// ** WHICH CHAPTER A SPLIT WAITS FOR WHEN A PAUSE MOVES THE LIST. ** The number of the first chapter that is still to
// come. places: the new list in its order, given: the time each has without the pauses, split: up to where the parts
// begun reach, passed: the last key picture. A chapter up to it is done with, but where the list before this one still
// waited for it (waiting, its time without the pauses, a millisecond at most beside that of the new list) or did not
// have it: a pause can be noted a few pictures late, and brings a chapter inside it to the picture that is through
// already. The next key picture begins its part.
inline size_t nextChapterToSplit(const std::vector<int64_t>& places, const std::vector<int64_t>& given,
                                 const int64_t split, const int64_t passed, const int64_t waiting, const int64_t clock)
{
    size_t next = 0;
    while (next < places.size() &&
           (places[next] <= split || (places[next] <= passed && given[next] < waiting - clock / 1000)))
        next++;
    return next;
}

// What nextChapterToSplit takes as waiting, of the list before: the time of its chapter `next`, or, where all are done
// with, a time after the last of them. A chapter this near the start of the output is the one playing there
// (ClosedPauses::playingUntil), and no list waited for it.
inline int64_t chapterWaitedFor(const std::vector<int64_t>& given, const size_t next, const int64_t clock)
{
    if (next < given.size())
        return given[next];
    return (std::max)(given.empty() ? 0 : given.back(), clock / 50) + clock / 500;
}

// The times of a list of chapters, in seconds, as a split at them needs them: in ticks of `clock` a second, in order,
// each place once, none at the start, where a part begins anyway
inline void takeSplitChapters(const std::vector<double>& chapters, const std::vector<double>& asGiven,
                              const int64_t clock, std::vector<int64_t>& places, std::vector<int64_t>& given)
{
    const auto ticks = [clock](const double seconds)
    { return static_cast<int64_t>(seconds * static_cast<double>(clock)); };
    std::vector<std::pair<int64_t, int64_t>> list;
    for (size_t i = 0; i < chapters.size(); ++i)
        if (chapters[i] > 0.0)
            list.emplace_back(ticks(chapters[i]), ticks(i < asGiven.size() ? asGiven[i] : chapters[i]));
    std::sort(list.begin(), list.end());
    places.clear();
    given.clear();
    for (const auto& [place, before] : list)
    {
        if (!places.empty() && places.back() == place)
            continue;
        places.push_back(place);
        given.push_back(before);
    }
}

#endif  // CLOSED_PAUSES_H_
