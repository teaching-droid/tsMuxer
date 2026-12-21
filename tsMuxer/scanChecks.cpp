// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "scanChecks.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <sstream>

#include "avCodecs.h"
#include "jsonListing.h"
#include "vod_common.h"

namespace
{
std::mutex g_lock;
std::vector<std::string> g_lines;

constexpr int64_t SECOND_NS = 1000000000;
constexpr int64_t TENTH = INTERNAL_PTS_FREQ / 10;
constexpr int64_t MILLISECOND = INTERNAL_PTS_FREQ / 1000;
// times that far apart, or from zero, are damage
constexpr int64_t LONGEST_FILE_NS = 7 * 24 * 3600 * SECOND_NS;
constexpr double PACKET_BITS = 188 * 8;
// a run of fewer pictures says nothing of a rate
constexpr size_t FEWEST_PICTURES = 12;
// no video has a higher rate: times that close together are damage
constexpr double MOST_FPS = 1000.0;
// the pictures at the end of a file before which others can be missing: those decoded last
constexpr size_t LAST_PICTURES = 4;

// 1234567 as 1,234,567
std::string grouped(const int64_t value)
{
    std::string digits = std::to_string(value);
    for (int at = static_cast<int>(digits.size()) - 3; at > (value < 0 ? 1 : 0); at -= 3)
        digits.insert(static_cast<size_t>(at), ",");
    return digits;
}

std::string fixed(const double value, const int decimals)
{
    std::ostringstream text;
    text.setf(std::ios::fixed);
    text.precision(decimals);
    text << value;
    return text.str();
}

double seconds(const int64_t internal)
{
    return static_cast<double>(internal) / static_cast<double>(INTERNAL_PTS_FREQ);
}

// 00:12:44.500
std::string clock(const double at)
{
    const int64_t ms = llround(std::fabs(at) * 1000);
    std::string text = at < 0 && ms > 0 ? "-" : "";
    const auto digits = [&text](const int64_t n, const size_t width)
    {
        const std::string s = std::to_string(n);
        text.append(s.size() < width ? width - s.size() : 0, '0');
        text += s;
    };
    digits(ms / 3600000, 2);
    text += ':';
    digits(ms / 60000 % 60, 2);
    text += ':';
    digits(ms / 1000 % 60, 2);
    text += '.';
    digits(ms % 1000, 3);
    return text;
}

std::string line(const std::string& label, const std::string& text)
{
    std::string out = "  " + label + ":";
    out.resize((std::max)(out.size() + 1, size_t{23}), ' ');
    return out + text;
}

std::string megabits(const double bitsPerSecond) { return fixed(bitsPerSecond / 1e6, 1) + " Mbit/s"; }

// The pictures of one stretch of times, numbered by their steps, and the line their times follow
struct Stretch
{
    double frame = 0.0;      // the length of one picture, in ns
    double error = 0.0;      // how far the times leave it open
    double deviation = 0.0;  // the most a time stands off the line
    size_t file = 0;
    size_t pictures = 0;
};

// times: rising; from and to (not included): the stretch; frame: about the length of a picture
Stretch fitStretch(const std::vector<int64_t>& times, const size_t from, const size_t to, const double frame,
                   const double tick)
{
    Stretch s;
    s.pictures = to - from;
    std::vector<double> number(s.pictures, 0.0);
    std::vector<double> time(s.pictures, 0.0);
    double meanN = 0, meanT = 0;
    for (size_t i = 0; i < s.pictures; ++i)
    {
        time[i] = static_cast<double>(times[from + i] - times[from]);
        if (i > 0)
            number[i] = number[i - 1] + (std::max)(1.0, std::round((time[i] - time[i - 1]) / frame));
        meanN += number[i] / static_cast<double>(s.pictures);
        meanT += time[i] / static_cast<double>(s.pictures);
    }
    double nn = 0, nt = 0;
    for (size_t i = 0; i < s.pictures; ++i)
    {
        nn += (number[i] - meanN) * (number[i] - meanN);
        nt += (number[i] - meanN) * (time[i] - meanT);
    }
    s.frame = nn > 0 ? nt / nn : frame;
    for (size_t i = 0; i < s.pictures; ++i)
        s.deviation = (std::max)(s.deviation, std::fabs(time[i] - meanT - s.frame * (number[i] - meanN)));
    s.error = number.back() > 0 ? 2 * (std::max)(s.deviation, tick) / number.back() : frame;
    return s;
}

// a step that is no single picture, in pictures
bool oddStep(const double step) { return step < 0.7 || step > 1.3; }

// The usual length of a picture: the mean of the steps about as long as the middle one. Steps that take turns, as 33
// and 50 ms for film shown with pulldown, give their mean, and the longer step of a picture left out does not count.
double usualStep(const std::vector<int64_t>& times)
{
    std::vector<int64_t> steps;
    for (size_t i = 1; i < times.size(); ++i) steps.push_back(times[i] - times[i - 1]);
    if (steps.empty())
        return 0.0;
    std::nth_element(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(steps.size() / 2), steps.end());
    const auto middle = static_cast<double>(steps[steps.size() / 2]);
    double sum = 0;
    int64_t count = 0;
    for (const int64_t step : steps)
        if (static_cast<double>(step) >= middle * 0.5 && static_cast<double>(step) <= middle * 1.75)
        {
            sum += static_cast<double>(step);
            ++count;
        }
    return count > 0 ? sum / static_cast<double>(count) : middle;
}

// The length of a field, where each picture has a time and some are held for a third field: half of a picture that is
// not held, 0 where the steps are no whole numbers of it
double fieldStep(const std::vector<int64_t>& times)
{
    std::vector<int64_t> steps;
    for (size_t i = 1; i < times.size(); ++i) steps.push_back(times[i] - times[i - 1]);
    if (steps.size() < FEWEST_PICTURES)
        return 0.0;
    std::nth_element(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(steps.size() / 4), steps.end());
    const auto low = static_cast<double>(steps[steps.size() / 4]);
    double sum = 0;
    int64_t count = 0;
    for (const int64_t step : steps)
        if (std::fabs(static_cast<double>(step) - low) <= low * 0.2)
        {
            sum += static_cast<double>(step);
            ++count;
        }
    const double field = sum / static_cast<double>(count) / 2;
    size_t whole = 0;
    for (const int64_t step : steps)
    {
        const double fields = static_cast<double>(step) / field;
        whole += std::fabs(fields - std::round(fields)) < 0.25 ? 1 : 0;
    }
    return whole * 10 >= steps.size() * 9 ? field : 0.0;
}

// Whether a picture whose time goes back is a B picture, shown before the few read ahead of it: after a new start of the
// times every picture before it would be later. times: those before it
bool readAhead(const std::vector<int64_t>& times, const int64_t time)
{
    static constexpr std::ptrdiff_t LAST = 16, MOST_AHEAD = 5;
    const auto last = times.end() - (std::min)(LAST, static_cast<std::ptrdiff_t>(times.size()));
    return std::count_if(last, times.end(), [time](const int64_t t) { return t > time; }) <= MOST_AHEAD;
}

// The most the output shows a picture earlier or later than the source, each file counted from its first picture.
// shown: rising, one time for each picture from `skip` pictures after the first on
int64_t mostApart(const std::vector<std::vector<int64_t>>& clocks, const std::vector<int64_t>& shown, const size_t skip)
{
    int64_t most = 0;
    size_t at = 0;
    for (const auto& times : clocks)
    {
        size_t first = times.size();
        for (size_t i = 0; i < times.size(); ++i, ++at)
        {
            if (at < skip || at - skip >= shown.size())
                continue;
            if (first == times.size())
                first = i;
            const int64_t out = shown[at - skip] - shown[at - skip - (i - first)];
            const int64_t apart = llround(seconds(out) * 1e9) - (times[i] - times[first]);
            most = (std::max)(most, static_cast<int64_t>(std::llabs(apart)));
        }
    }
    return most;
}

// The rate to name: that of the output or a standard one, where the times leave it open
double namedRate(const double fps, const double error, const double output)
{
    const double within = (std::max)(error, fps * 2e-5);
    if (output > 0 && std::fabs(output - fps) <= within)
        return output;
    static constexpr double STANDARD[] = {24000.0 / 1001, 24.0, 25.0,           30000.0 / 1001, 30.0,  48000.0 / 1001,
                                          48.0,           50.0, 60000.0 / 1001, 60.0,           100.0, 120000.0 / 1001,
                                          120.0};
    double nearest = STANDARD[0];
    for (const double rate : STANDARD)
        if (std::fabs(rate - fps) < std::fabs(nearest - fps))
            nearest = rate;
    return std::fabs(nearest - fps) <= within ? nearest : fps;
}

// By how many seconds the pictures of the source last longer than those of the output. Where pictures are missing
// before the last one of a constant track, the output can hold it at its time or close up.
double offOutput(const FrameTimes& times, const int64_t outputSpan)
{
    const double closed = static_cast<double>(times.span) / static_cast<double>(SECOND_NS) - seconds(outputSpan);
    const double open = closed + static_cast<double>(times.tail) / static_cast<double>(SECOND_NS);
    if (times.result == FrameTimes::Result::Variable)
        return open;
    return std::fabs(open) < std::fabs(closed) ? open : closed;
}

// How much shorter or longer the picture of the output is than that of the source, from a picture on: "its picture ends
// 0.729 s early". outputSpan: from the first picture of the output to its last.
std::string endText(const ScanChecks::Source& source, const FrameTimes& times, const int64_t outputSpan)
{
    // (not where only some pictures have a time: the end of the last one is not known)
    if (source.kept || source.cut || !times.gapsKnown || times.clocks != 1 || source.fps <= 0)
        return {};
    const double off = offOutput(times, outputSpan);
    if (std::fabs(off) <= 1.02 / source.fps)
        return {};
    return "its picture ends " + fixed(std::fabs(off), 3) + " s " + (off > 0 ? "early" : "late");
}

// "from 24.0 to 30.0 fps", of a variable rate
std::string rangeText(const FrameTimes& times)
{
    const std::string lowest = fixed(times.lowest, 1);
    const std::string highest = fixed(times.highest, 1);
    return (lowest == highest ? "about " : "from " + lowest + " to ") + highest + " fps";
}

// What the source says of the rate of its pictures
std::string frameRateText(const ScanChecks::Source& source, const FrameTimes& times, const int64_t outputSpan)
{
    const std::string output = source.fps > 0 ? fixed(source.fps, 3) + " fps" : std::string();
    const auto count = static_cast<int64_t>(source.times.size());
    if (!source.timed || count == 0 || times.result == FrameTimes::Result::Unknown)
    {
        std::string text = "not measured, ";
        if (!source.timed || count == 0)
            text += "as the file gives its pictures no times.";
        else if (times.damaged)
            text += "as the times of the pictures are damaged.";
        else if (count * 10 < source.pictures * 9)
            text += "as only " + grouped(count) + " of " + grouped(source.pictures) + " pictures have a time.";
        else
            text += "as the pictures are too few.";
        return output.empty() ? text : text + " The output has " + output + ".";
    }

    const std::string end = endText(source, times, outputSpan);
    if (times.result == FrameTimes::Result::EachFile)
        return "constant in each file, from " + fixed(times.lowest, 3) + " to " + fixed(times.highest, 3) + " fps." +
               (source.kept || output.empty() ? "" : " The output has one rate, " + output + ".");
    if (times.result == FrameTimes::Result::Variable)
    {
        std::string text = "not constant, " + rangeText(times) + ".";
        if (source.kept)
            text += " The output keeps the times of the source.";
        else if (!output.empty())
            text += " The output has one rate, " + output + (end.empty() ? "" : ", and " + end) + ".";
        return text + " A Blu-ray disc needs a constant rate.";
    }
    const double named = namedRate(times.fps, times.fpsError, source.fps);
    std::string text = "constant" + std::string(times.even ? "" : " on average") + ", " + fixed(named, 3) + " fps";
    if (!times.even)
        text += ", single pictures off by up to " + fixed(static_cast<double>(times.uneven) / 1e6, 0) + " ms";
    if (!source.kept && source.fps > 0 && named != source.fps)
        text += ". The output has " + output + (end.empty() ? "" : ", and " + end) + ".";
    else if (!end.empty())
        text += ". In the output " + end + ".";
    return text;
}
}  // namespace

// ** EVEN OR NOT. ** The times of each file are put in order, and its pictures numbered by their steps: the picture
// after one left out has the number after the next. The times of an even track then lie on a straight line, each off it
// by no more than the source rounds them, or by less than half a picture where the source times them unevenly (film
// shown with pulldown, the clock of a camera): then the rate is constant on average only. A track whose pictures last
// different lengths leaves the line. Where not every picture has a time of its own, or pictures are coded as fields or
// held for a third one, the times are set on the fields of the output's rate in place of their own step.
FrameTimes FrameTimes::judge(const ScanChecks::Source& source)
{
    FrameTimes r;
    std::vector<std::vector<int64_t>> clocks(1);
    int64_t latest = INT64_MIN;
    for (const int64_t t : source.times)
    {
        if (t != NEW_CLOCK && (t < -LONGEST_FILE_NS || t > 100 * LONGEST_FILE_NS))
        {
            r.damaged = true;
            return r;
        }
        // a new file, or times that go back further than pictures in decoding order do
        if (t == NEW_CLOCK || (latest != INT64_MIN && t < latest - 2 * SECOND_NS && !readAhead(clocks.back(), t)))
        {
            if (!clocks.back().empty())
                clocks.emplace_back();
            latest = INT64_MIN;
            if (t == NEW_CLOCK)
                continue;
        }
        clocks.back().push_back(t);
        latest = (std::max)(latest, t);
    }
    if (clocks.back().empty())
        clocks.pop_back();
    size_t timed = 0;
    for (auto& times : clocks)
    {
        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end()), times.end());
        timed += times.size();
        r.damaged |= times.back() - times.front() > LONGEST_FILE_NS;
    }

    const double share = source.pictures > 0 ? static_cast<double>(timed) / static_cast<double>(source.pictures) : 1.0;
    // Each picture of the source in the output, by its place in the order they are shown
    std::vector<int64_t> shown = source.shown;
    std::sort(shown.begin(), shown.end());
    shown.erase(std::unique(shown.begin(), shown.end()), shown.end());
    const size_t few = (std::max)(size_t{4}, timed / 50);
    r.followed = !shown.empty() && (shown.size() <= timed + few) && (source.cut || timed <= shown.size() + few);
    if (r.followed && source.cut)
    {
        // only the pictures that are muxed count
        const auto from = static_cast<size_t>(std::lower_bound(shown.begin(), shown.end(), source.from) - shown.begin());
        const auto to = static_cast<size_t>(std::upper_bound(shown.begin(), shown.end(), source.to) - shown.begin());
        shown = from < to ? std::vector<int64_t>(shown.begin() + static_cast<std::ptrdiff_t>(from),
                                                 shown.begin() + static_cast<std::ptrdiff_t>(to))
                          : std::vector<int64_t>();
        std::vector<std::vector<int64_t>> muxed;
        size_t at = 0;
        timed = 0;
        for (const auto& times : clocks)
        {
            std::vector<int64_t> part;
            for (const int64_t t : times)
                if (const size_t place = at++; place >= from && place < to)
                    part.push_back(t);
            timed += part.size();
            if (!part.empty())
                muxed.push_back(std::move(part));
        }
        clocks = std::move(muxed);
    }
    if (r.followed)
        r.apart = mostApart(clocks, shown, 0);
    if (r.followed && timed > shown.size())  // the first pictures can be those the output does not have
        r.apart = (std::min)(r.apart, mostApart(clocks, shown, timed - shown.size()));
    for (const auto& times : clocks) r.span += times.back() - times.front();
    r.clocks = static_cast<int>(clocks.size());
    // (a join of files that are each too short is no measure of a rate)
    const bool longEnough = std::any_of(clocks.begin(), clocks.end(),
                                        [](const auto& times) { return times.size() >= FEWEST_PICTURES; });
    if (!longEnough || r.damaged)
        return r;

    const auto tick = static_cast<double>((std::max)(source.tick, int64_t{1}));
    const bool eachField = source.fields && share >= 1.5 && source.fps <= 0;
    const bool someTimed = share < 0.9;
    const bool onFields = !eachField && (someTimed || source.fields);
    if (onFields && source.fps <= 0)
        return r;

    // in pictures, or in fields: further apart than this a picture is left out (a frame held for a third field is
    // three), and the times go on from a new start
    const double usualGap = !onFields ? 1.5 : share >= 1.5 ? 2.5 : 3.5;
    const double cutFrom = !onFields ? 2.5 : someTimed ? 4 * source.fps : 5.5;
    std::vector<Stretch> stretches;
    size_t inShort = 0;
    int64_t steps = 0, doubled = 0;
    bool halfRate = false;  // pictures in a row, each two pictures long
    int64_t before = 0;     // the span of the files before
    const std::vector<std::vector<int64_t>> whole = clocks;
    const auto noteGap = [&r, &before](const std::vector<int64_t>& times, const size_t i)
    {
        ++r.gaps;
        if (const int64_t length = times[i] - times[i - 1]; length > r.longestGap)
        {
            r.longestGap = length;
            r.longestGapAt = before + times[i - 1] - times.front();
        }
    };
    for (size_t file = 0; file < clocks.size(); ++file)
    {
        auto& times = clocks[file];
        double gapFrom = usualGap;
        double frame = onFields ? static_cast<double>(SECOND_NS) / (2 * source.fps) : usualStep(times);
        // the fields of the source can have another rate than those of the output
        if (onFields && !someTimed && share < 1.5)
            if (const double field = fieldStep(times); field > 0 && std::fabs(field / frame - 1) > 0.01)
            {
                frame = field;
                gapFrom = 4.5;  // pulldown in whole frames has steps of four fields
            }
        // A file that ends inside a group holds its last picture without those shown before it: no gap, the end
        for (size_t i = times.size() - (std::min)(times.size() - 1, LAST_PICTURES); i < times.size(); ++i)
            if (const auto step = static_cast<double>(times[i] - times[i - 1]);
                step > gapFrom * frame && step < SECOND_NS)
            {
                const auto over = static_cast<int64_t>(step - (onFields && share < 1.5 ? 2 : 1) * frame);
                for (size_t k = i; k < times.size(); ++k) times[k] -= over;
                r.span -= over;
                r.tail += over;
            }
        // A few steps of another length are places where two recordings meet, or where pictures are lost: the times go
        // on from a new start after each
        size_t odd = 0;
        for (size_t i = 1; i < times.size(); ++i) odd += oddStep(static_cast<double>(times[i] - times[i - 1]) / frame);
        const bool cutOdd = !onFields && odd <= (std::max)(size_t{2}, times.size() / 100);
        size_t from = 0;
        int inRow = 0;
        for (size_t i = 1; i <= times.size(); ++i)
        {
            if (i < times.size())
            {
                const double step = static_cast<double>(times[i] - times[i - 1]) / frame;
                if (step > gapFrom)
                    noteGap(times, i);
                if (!onFields)
                {
                    ++steps;
                    inRow = step > 1.5 && step <= 2.5 ? inRow + 1 : 0;
                    doubled += inRow > 0 ? 1 : 0;
                    halfRate |= inRow >= 6;
                }
                if (step <= cutFrom && !(cutOdd && oddStep(step)))
                    continue;
            }
            if (i - from >= FEWEST_PICTURES)
            {
                stretches.push_back(fitStretch(times, from, i, frame, tick));
                stretches.back().file = file;
            }
            else
                inShort += i - from;
            from = i;
        }
        before += times.back() - times.front();
    }
    r.gapsKnown = !someTimed;

    double least = 0, most = 1e18, sum = 0, weight = 0, error = 1e18;
    bool even = !stretches.empty() && !halfRate && doubled * 10 <= steps && inShort * 4 <= timed;
    for (const Stretch& s : stretches)
    {
        even &= s.deviation <= (std::max)(s.frame / 2, 1.01 * tick);
        least = (std::max)(least, s.frame - s.error);
        most = (std::min)(most, s.frame + s.error);
        sum += s.frame * static_cast<double>(s.pictures);
        weight += static_cast<double>(s.pictures);
        error = (std::min)(error, s.error);
        r.uneven = (std::max)(r.uneven, static_cast<int64_t>(s.deviation));
    }
    if (even && least <= most * (1 + 2e-5))
    {
        r.result = Result::Constant;
        r.even = r.uneven <= (std::max)(source.tick * 3 / 2, SECOND_NS / 1000);
        r.fps = static_cast<double>(SECOND_NS) * weight / sum / (onFields || eachField ? 2 : 1);
        r.fpsError = r.fps * error * weight / sum;
        return r;
    }
    const double perPicture = onFields || eachField ? 2 : 1;
    bool eachFile = even && clocks.size() > 1;
    for (size_t i = 0; eachFile && i < stretches.size(); ++i)
    {
        const Stretch& s = stretches[i];
        for (size_t k = i + 1; k < stretches.size() && stretches[k].file == s.file; ++k)
            eachFile &= std::fabs(stretches[k].frame - s.frame) <= stretches[k].error + s.error + s.frame * 2e-5;
        const double fps = static_cast<double>(SECOND_NS) / s.frame / perPicture;
        const double rate = namedRate(fps, fps * s.error / s.frame, source.fps);
        r.lowest = i == 0 ? rate : (std::min)(r.lowest, rate);
        r.highest = (std::max)(r.highest, rate);
    }
    if (eachFile)
    {
        r.result = Result::EachFile;
        return r;
    }
    r.lowest = r.highest = 0;
    if (someTimed)  // the pictures between two times are not known
        return r;

    r.result = Result::Variable;
    // pictures of different lengths are no gaps: only a second without one counts
    r.gaps = r.longestGap = r.longestGapAt = before = 0;
    for (const auto& times : whole)
    {
        const size_t run = (std::min)(FEWEST_PICTURES, times.size() - 1);
        size_t start = 0;  // the picture after the last second without one
        for (size_t i = 1; i < times.size(); ++i)
        {
            if (times[i] - times[i - 1] > SECOND_NS)
            {
                noteGap(times, i);
                start = i;
            }
            if (i < start + run)
                continue;
            const double rate = static_cast<double>(run) * static_cast<double>(SECOND_NS) /
                                static_cast<double>(times[i] - times[i - run]) / (eachField ? 2 : 1);
            r.lowest = r.lowest == 0 ? rate : (std::min)(r.lowest, rate);
            r.highest = (std::max)(r.highest, rate);
        }
        before += times.back() - times.front();
    }
    if (r.highest > MOST_FPS)
    {
        r = FrameTimes();
        r.damaged = true;
        return r;
    }
    if (r.highest == 0)  // a second or more between any pictures: a slide show
        r.lowest = r.highest = static_cast<double>(timed) * 1e9 / static_cast<double>((std::max)(r.span, int64_t{1}));
    return r;
}

void ScanChecks::addTrack(const int trackNo, const Kind kind) { m_tracks[trackNo].kind = kind; }

void ScanChecks::setSource(const int trackNo, Source source)
{
    Track& track = m_tracks[trackNo];
    track.source = std::move(source);
    track.sourceSet = true;
}

void ScanChecks::addLine(const int trackNo, const std::string& label, const std::string& text)
{
    m_tracks[trackNo].extra.emplace_back(label, text);
}

void ScanChecks::packet(const MediaPacket& packet)
{
    const auto found = m_tracks.find(packet.trackNo);
    if (packet.payloadSize <= 0 || found == m_tracks.end())
        return;
    Track& track = found->second;

    // the transport packets the data takes, 184 bytes of it in each
    const int64_t count = (static_cast<int64_t>(packet.payloadSize) + 183) / 184;
    if (m_firstDts == INT64_MIN)
        m_firstDts = m_lastDts = packet.decodeTime;
    if (track.kind != Kind::Subtitles)
        m_lastDts = (std::max)(m_lastDts, packet.decodeTime);
    m_packets += count;
    // a decoding time a week on is damage: it does not make the list that long
    static constexpr int64_t LONGEST = 7 * 24 * 36000;
    const int64_t tenth = packet.decodeTime <= m_firstDts ? 0 : (packet.decodeTime - m_firstDts) / TENTH;
    if (tenth < LONGEST)
    {
        if (static_cast<size_t>(tenth) >= m_packetsOfTenth.size())
            m_packetsOfTenth.resize(static_cast<size_t>(tenth) + 1, 0);
        m_packetsOfTenth[static_cast<size_t>(tenth)] += count;
    }

    if (track.kind == Kind::Subtitles)
    {
        subtitle(track, packet);
        return;
    }
    int64_t length = (std::max)(packet.shownDuration, int64_t{0});
    // sound without a length lasts as long as the step from the packet before it
    if (length == 0 && track.kind == Kind::Audio && track.last != INT64_MIN && packet.presentTime > track.last)
        length = packet.presentTime - track.last;
    track.first = (std::min)(track.first, packet.presentTime);
    track.last = (std::max)(track.last, packet.presentTime);
    track.end = (std::max)(track.end, packet.presentTime + length);
    if (track.kind == Kind::Video && (packet.packetFlags & MediaPacket::IS_IFRAME) != 0 &&
        (track.keys.empty() || track.keys.back() != packet.presentTime))
        track.keys.push_back(packet.presentTime);
}

// A subtitle of pictures is shown from a composition segment with objects to the next one that begins anew or has
// none; one of text gives its length.
void ScanChecks::subtitle(Track& track, const MediaPacket& packet)
{
    if (packet.payload == nullptr)
        return;
    const uint8_t* p = packet.payload;
    int64_t left = packet.payloadSize;
    const bool headed = left > 10 && p[0] == 'P' && p[1] == 'G';
    if (!headed && packet.codecNumber != CODEC_S_PGS)
    {
        track.shown.emplace_back(packet.presentTime,
                                 packet.shownDuration > 0 ? packet.presentTime + packet.shownDuration : -1);
        return;
    }
    if (headed)
    {
        p += 10;
        left -= 10;
    }
    if (left < 14 || p[0] != 0x16 || (packet.packetFlags & MediaPacket::FORCE_NEW_FRAME) == 0)
        return;
    const bool objects = p[13] > 0;
    const bool anew = (p[10] & 0xc0) == 0x80;
    if (track.open && (!objects || anew))
    {
        track.shown.back().second = packet.presentTime;
        track.open = false;
    }
    if (objects && !track.open)
    {
        track.shown.emplace_back(packet.presentTime, -1);
        track.open = true;
    }
}

const ScanChecks::Track* ScanChecks::mainVideo() const
{
    for (const auto& entry : m_tracks)
        if (entry.second.kind == Kind::Video && entry.second.first != INT64_MAX)
            return &entry.second;
    return nullptr;
}

// the length of a picture on the internal clock, 0 where it is not known
int64_t ScanChecks::pictureOf(const Track* video)
{
    return video != nullptr && video->source.fps > 0
               ? llround(static_cast<double>(INTERNAL_PTS_FREQ) / video->source.fps)
               : 0;
}

int64_t ScanChecks::endOf(const Track& track) { return (std::max)(track.end, track.last + pictureOf(&track)); }

std::pair<int64_t, int64_t> ScanChecks::longestKeyGap(const Track& track)
{
    std::vector<int64_t> keys = track.keys;
    std::sort(keys.begin(), keys.end());
    keys.push_back(endOf(track));
    size_t at = 0;
    for (size_t i = 0; i + 1 < keys.size(); ++i)
        if (keys[i + 1] - keys[i] > keys[at + 1] - keys[at])
            at = i;
    return {keys[at], keys[at + 1] - keys[at]};
}

namespace
{
// The rate as picture and sound are put out, without the pauses closed in both, and the gaps as the source has them
FrameTimes judgeTrack(const ScanChecks::Source& source)
{
    if (!source.timed)
        return {};
    if (source.playedTimes.empty() || source.playedTimes == source.times)
        return FrameTimes::judge(source);
    ScanChecks::Source other = source;
    other.kept = true;
    const FrameTimes gaps = FrameTimes::judge(other);
    other.kept = source.kept;
    other.times = std::move(other.playedTimes);
    FrameTimes times = FrameTimes::judge(other);
    if (times.gapsKnown && gaps.gapsKnown)
    {
        times.gaps = gaps.gaps;
        times.longestGap = gaps.longestGap;
        times.longestGapAt = gaps.longestGapAt;
    }
    return times;
}
}  // namespace

void ScanChecks::videoLines(std::vector<std::string>& out, const Track& track)
{
    if (track.sourceSet)
    {
        const FrameTimes times = judgeTrack(track.source);
        out.push_back(line("Frame rate", frameRateText(track.source, times, track.last - track.first)));
        if (times.gapsKnown)
            out.push_back(line("Gaps in the times", times.gaps == 0
                                                        ? std::string("none")
                                                        : grouped(times.gaps) + ", the longest " +
                                                              fixed(static_cast<double>(times.longestGap) / 1e9, 3) +
                                                              " s from one picture to the next, at " +
                                                              clock(static_cast<double>(times.longestGapAt) / 1e9)));
    }
    if (track.keys.empty())
        out.push_back(line("Key frames", "none"));
    else
    {
        const auto [at, gap] = longestKeyGap(track);
        out.push_back(line("Key frames", grouped(static_cast<int64_t>(track.keys.size())) + ", the longest gap " +
                                             fixed(seconds(gap), 3) + " s, at " + clock(seconds(at - track.first))));
    }
    for (const auto& [label, text] : track.extra) out.push_back(line(label, text));
}

void ScanChecks::lengthLine(std::vector<std::string>& out, const Track& track, const Track* video)
{
    std::string text = clock(seconds(endOf(track) - track.first));
    if (video != nullptr && video != &track)
    {
        const auto against = [](const int64_t off, const std::string& verb)
        {
            const std::string by = fixed(std::fabs(seconds(off)), 3);
            return by == "0.000" ? ", " + verb + " with the video"
                                 : ", " + verb + " " + by + " s " + (off > 0 ? "after" : "before") + " the video";
        };
        text += against(track.first - video->first, "starts") + against(endOf(track) - endOf(*video), "ends");
    }
    out.push_back(line("Length", text));
}

ScanChecks::Shown ScanChecks::sortOut(const Track& track, const Track* video)
{
    Shown found;
    const int64_t end = video != nullptr ? endOf(*video) : INT64_MAX;
    const int64_t picture = pictureOf(video);
    int64_t shownTo = INT64_MIN;
    for (const auto& [start, stop] : track.shown)
    {
        if (video != nullptr && start < video->first)
            found.early.push_back(start);
        if (start >= end)
            found.late.push_back(start);
        if (stop >= 0 && stop - start < picture - MILLISECOND)
            found.brief.push_back(start);
        if (shownTo != INT64_MIN && start < shownTo - MILLISECOND)
            found.overlap.push_back(start);
        shownTo = (std::max)(shownTo, stop);
    }
    return found;
}

void ScanChecks::subtitleLines(std::vector<std::string>& out, const Track& track, const Track* video)
{
    if (track.shown.empty())
        return;
    const int64_t from = video != nullptr ? video->first : 0;
    const auto at = [from](const int64_t time) { return clock(seconds(time - from)); };
    out.push_back(line("Subtitles", grouped(static_cast<int64_t>(track.shown.size())) + ", the first at " +
                                        at(track.shown.front().first) + ", the last at " +
                                        at(track.shown.back().first)));
    const auto say = [&](const std::vector<int64_t>& found, const char* label)
    {
        if (!found.empty())
            out.push_back(
                line(label, grouped(static_cast<int64_t>(found.size())) + ", the first at " + at(found.front())));
    };
    const Shown found = sortOut(track, video);
    say(found.early, "Before the video");
    say(found.late, "After the video");
    say(found.brief, "Under one picture");
    say(found.overlap, "Overlapping");
    if (track.open)
        out.push_back(line("Not cleared", "the last one, at " + at(track.shown.back().first)));
}

ScanChecks::Chapters ScanChecks::checkChapters(const Track& video) const
{
    Chapters found;
    std::vector<int64_t> keys = video.keys;
    std::sort(keys.begin(), keys.end());
    const int64_t near = (std::max)(pictureOf(&video) / 2, MILLISECOND);
    for (const double start : m_chapters)
    {
        const int64_t t = video.first + llround(start * static_cast<double>(INTERNAL_PTS_FREQ));
        const auto next = std::lower_bound(keys.begin(), keys.end(), t - near);
        if (t >= endOf(video))
            ++found.past;
        else if ((next == keys.end() || *next > t + near) && found.off++ == 0)
        {
            found.firstOff = start;
            found.behind = next == keys.begin() ? 0 : seconds(t - *(next - 1));
        }
    }
    return found;
}

void ScanChecks::chapterLines(std::vector<std::string>& out) const
{
    const Track* video = mainVideo();
    if (m_chapters.empty() || video == nullptr || video->keys.empty())
        return;
    const Chapters found = checkChapters(*video);
    std::string text = grouped(static_cast<int64_t>(m_chapters.size()));
    if (found.off > 0)
        text += ", " + grouped(found.off) + " not on a key frame, the first at " + clock(found.firstOff) +
                (found.behind > 0 ? " (" + fixed(found.behind, 3) + " s after one)" : std::string());
    else if (found.past == 0)
        text += ", each on a key frame";
    if (found.past > 0)
        text += ", " + grouped(found.past) + " after the end of the video";
    out.emplace_back("Checks, chapters:");
    out.push_back(line("Chapters", text));
}

// the packets of each ten tenths in a row
std::vector<int64_t> ScanChecks::packetsOfSecond() const
{
    if (m_packetsOfTenth.size() < 10 || m_lastDts <= m_firstDts)  // less than a second, or subtitles alone
        return {};
    std::vector<int64_t> second(m_packetsOfTenth.size() - 9, 0);
    int64_t sum = 0;
    for (size_t i = 0; i < m_packetsOfTenth.size(); ++i)
    {
        sum += m_packetsOfTenth[i];
        if (i >= 10)
            sum -= m_packetsOfTenth[i - 10];
        if (i >= 9)
            second[i - 9] = sum;
    }
    return second;
}

// the tenths of each second above the limit, once each
ScanChecks::Above ScanChecks::aboveLimit(const std::vector<int64_t>& second, const double limit)
{
    Above found;
    size_t counted = 0;
    for (size_t i = 0; i < second.size(); ++i)
        if (static_cast<double>(second[i]) * PACKET_BITS > limit)
        {
            if (found.tenths == 0)
                found.first = i;
            found.tenths += static_cast<int64_t>(i + 10 - (std::max)(counted, i));
            counted = i + 10;
        }
    return found;
}

void ScanChecks::rateLines(std::vector<std::string>& out) const
{
    const std::vector<int64_t> second = packetsOfSecond();
    if (second.empty())
        return;
    const double length = (std::max)(seconds(m_lastDts - m_firstDts), 1.0);
    const auto highest = std::max_element(second.begin(), second.end());
    out.emplace_back("Checks, bitrate of all tracks:");
    out.push_back(line("Average", megabits(static_cast<double>(m_packets) * PACKET_BITS / length)));
    out.push_back(line("Highest over 1 s", megabits(static_cast<double>(*highest) * PACKET_BITS) + ", at " +
                                               clock(static_cast<double>(highest - second.begin()) / 10)));
    for (const auto& [name, limit] : m_discRates)
    {
        const Above above = aboveLimit(second, limit);
        std::string text = "not exceeded";
        if (above.tenths == static_cast<int64_t>(m_packetsOfTenth.size()))
            text = "exceeded throughout";
        else if (above.tenths > 0)
            text = "exceeded for " + fixed(static_cast<double>(above.tenths) / 10, 1) + " s, first at " +
                   clock(static_cast<double>(above.first) / 10);
        out.push_back(line(name, megabits(limit) + " at most, " + text));
    }
}

std::vector<std::string> ScanChecks::lines() const
{
    std::vector<std::string> out;
    const Track* video = mainVideo();
    for (const auto& [no, track] : m_tracks)
    {
        std::vector<std::string> block;
        if (track.kind == Kind::Subtitles)
            subtitleLines(block, track, video);
        else if (track.first != INT64_MAX)
        {
            if (track.kind == Kind::Video)
                videoLines(block, track);
            lengthLine(block, track, video);
        }
        if (block.empty())
            continue;
        out.push_back("Checks, track " + std::to_string(no) +
                      (track.kind == Kind::Video   ? " (video):"
                       : track.kind == Kind::Audio ? " (audio):"
                                                   : " (subtitles):"));
        out.insert(out.end(), block.begin(), block.end());
    }
    chapterLines(out);
    rateLines(out);
    return out;
}

void ScanChecks::toJson(jsonListing::Value& to) const
{
    const Track* video = mainVideo();
    const int64_t from = video != nullptr ? video->first : 0;
    for (const auto& [no, track] : m_tracks)
    {
        if (track.kind == Kind::Subtitles ? track.shown.empty() : track.first == INT64_MAX)
            continue;
        jsonListing::Value& t = to.list("tracks").addObject();
        t.number("track", no);
        t.text("kind", track.kind == Kind::Video ? "video" : track.kind == Kind::Audio ? "audio" : "subtitles");
        if (track.kind == Kind::Subtitles)
        {
            t.number("count", static_cast<int64_t>(track.shown.size()));
            t.seconds("first", seconds(track.shown.front().first - from));
            t.seconds("last", seconds(track.shown.back().first - from));
            const Shown found = sortOut(track, video);
            t.number("beforeVideo", static_cast<int64_t>(found.early.size()));
            t.number("afterVideo", static_cast<int64_t>(found.late.size()));
            t.number("underOnePicture", static_cast<int64_t>(found.brief.size()));
            t.number("overlapping", static_cast<int64_t>(found.overlap.size()));
            t.flag("lastCleared", !track.open);
            continue;
        }
        t.seconds("start", seconds(track.first - from));
        t.seconds("length", seconds(endOf(track) - track.first));
        if (track.kind != Kind::Video)
            continue;
        if (track.sourceSet)
        {
            const FrameTimes times = judgeTrack(track.source);
            jsonListing::Value& rate = t.object("frameRate");
            rate.text("result", times.result == FrameTimes::Result::Constant
                                    ? times.even ? "constant" : "constant on average"
                                : times.result == FrameTimes::Result::EachFile ? "constant in each file"
                                : times.result == FrameTimes::Result::Variable ? "variable"
                                                                               : "not measured");
            if (times.result == FrameTimes::Result::Constant)
                rate.seconds("fps", namedRate(times.fps, times.fpsError, track.source.fps))
                    .seconds("mostOff", static_cast<double>(times.uneven) / 1e9);
            if (times.result == FrameTimes::Result::Variable || times.result == FrameTimes::Result::EachFile)
                rate.seconds("lowestFps", times.lowest).seconds("highestFps", times.highest);
            if (track.source.fps > 0)
                rate.seconds("outputFps", track.source.fps);
            if (times.gapsKnown)
            {
                jsonListing::Value& gaps = t.object("gaps");
                gaps.number("count", times.gaps);
                if (times.gaps > 0)
                    gaps.seconds("longest", static_cast<double>(times.longestGap) / 1e9)
                        .seconds("longestAt", static_cast<double>(times.longestGapAt) / 1e9);
            }
        }
        jsonListing::Value& keys = t.object("keyFrames");
        keys.number("count", static_cast<int64_t>(track.keys.size()));
        if (!track.keys.empty())
        {
            const auto [at, gap] = longestKeyGap(track);
            keys.seconds("longestGap", seconds(gap)).seconds("longestGapAt", seconds(at - track.first));
        }
        for (const auto& [label, text] : track.extra)
            if (label == DYNAMIC_RANGE)
                t.text("dynamicRange", text);
    }
    if (!m_chapters.empty() && video != nullptr && !video->keys.empty())
    {
        const Chapters found = checkChapters(*video);
        jsonListing::Value& chapters = to.object("chapters");
        chapters.number("count", static_cast<int64_t>(m_chapters.size()));
        chapters.number("offKeyFrame", found.off);
        if (found.off > 0)
            chapters.seconds("firstOffKeyFrame", found.firstOff);
        chapters.number("afterVideo", found.past);
    }
    const std::vector<int64_t> second = packetsOfSecond();
    if (second.empty())
        return;
    const auto highest = std::max_element(second.begin(), second.end());
    jsonListing::Value& bitrate = to.object("bitrate");
    bitrate.number("average", llround(static_cast<double>(m_packets) * PACKET_BITS /
                                      (std::max)(seconds(m_lastDts - m_firstDts), 1.0)));
    bitrate.number("highest", llround(static_cast<double>(*highest) * PACKET_BITS));
    bitrate.seconds("highestAt", static_cast<double>(highest - second.begin()) / 10);
    for (const auto& [name, limit] : m_discRates)
    {
        const Above above = aboveLimit(second, limit);
        jsonListing::Value& disc = bitrate.list("discs").addObject();
        disc.text("disc", name).number("limit", llround(limit));
        disc.seconds("exceededFor",
                     (std::min)(static_cast<double>(above.tenths) / 10, seconds(m_lastDts - m_firstDts)));
        if (above.tenths > 0)
            disc.seconds("firstExceeded", static_cast<double>(above.first) / 10);
    }
}

std::string ScanChecks::rateWarning(const int trackNo, const Source& source, const int64_t outputSpan,
                                    const bool speedGiven)
{
    // so many pictures of the output more or fewer are no other rate
    static constexpr double FEW_PICTURES = 4.5;
    static constexpr double VARIABLE_PICTURES = 4.0;
    if (!source.timed || source.kept || source.said || source.fps <= 0)
        return {};
    const FrameTimes times = FrameTimes::judge(source);
    const std::string end = endText(source, times, outputSpan);
    const std::string track = "Warning: the frame rate of track " + std::to_string(trackNo);
    const std::string output = ". The output has one rate, " + fixed(source.fps, 3) + " fps";
    if (times.result == FrameTimes::Result::Variable)
    {
        // Pictures left out, or a few places where two recordings meet, have the times of a variable rate too. What
        // counts is how far a picture of the output is off its time anywhere in the film, as one that ends right can
        // be off in the middle: more than some pictures, and more than a tenth of a second, which is heard.
        const double off = times.followed ? static_cast<double>(times.apart) / static_cast<double>(SECOND_NS)
                                          : std::fabs(offOutput(times, outputSpan));
        if ((times.followed || !end.empty()) && off <= (std::max)(VARIABLE_PICTURES / source.fps, 0.1))
            return {};
        return track + " is not constant in the source, " + rangeText(times) + output +
               (end.empty() ? "" : ", and " + end) + ", so picture and sound can run apart.";
    }
    if (times.result != FrameTimes::Result::Constant || speedGiven || end.empty())
        return {};
    const double named = namedRate(times.fps, times.fpsError, source.fps);
    const double apart = std::fabs(offOutput(times, outputSpan));
    if (named == source.fps || apart * source.fps < FEW_PICTURES)
        return {};
    return track + " is " + fixed(named, 3) + " fps in the source" + (times.even ? "" : " on average") + ", and " +
           fixed(source.fps, 3) + " fps in the output: " + end + ", so picture and sound run apart.";
}

void ScanChecks::give(const std::vector<std::string>& lines)
{
    const std::lock_guard<std::mutex> guard(g_lock);
    g_lines.insert(g_lines.end(), lines.begin(), lines.end());
}

std::vector<std::string> ScanChecks::all()
{
    const std::lock_guard<std::mutex> guard(g_lock);
    return g_lines;
}
