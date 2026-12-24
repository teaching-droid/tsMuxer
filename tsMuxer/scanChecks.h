// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef SCAN_CHECKS_H_
#define SCAN_CHECKS_H_

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "avPacket.h"

namespace jsonListing
{
class Value;
}

// ** THE CHECKS OF --scan. ** What a scan says of the tracks of a job beside the make of its video streams
// (streamReport.h): whether the source times its pictures evenly, how far apart the key frames are, where each track
// starts and ends, which chapters are on no key frame, the bitrate of all tracks together. The mux loop gives each
// packet once; a mux that is no scan has no object of this class, and of the checks only the one of the frame rate
// (rateWarning). The lines are no warnings.
class ScanChecks
{
   public:
    enum class Kind
    {
        Video,
        Audio,
        Subtitles
    };

    // The times the source gives the pictures of a video track, and what the reader made of them
    struct Source
    {
        bool timed = false;          // the demuxer hands the times on
        bool kept = false;           // the track is copied with the times of the source
        bool cut = false;            // a part of the source is muxed
        bool said = false;           // the demuxer has warned of the lengths of the pictures itself
        std::vector<int64_t> shown;  // when the output shows each picture read, on the internal clock, also those a
                                     // cut leaves out
        int64_t from = INT64_MIN;    // the first and the last of them that is muxed
        int64_t to = INT64_MAX;
        std::vector<int64_t> times;        // in ns, in the order of the file; FrameTimes::NEW_CLOCK between two files
        std::vector<int64_t> playedTimes;  // the same without the pauses that are closed in picture and sound
        int64_t tick = 1;                  // what one time may be off by, in ns
        double fps = 0.0;                  // the rate of the output, 0 where it is not known
        int64_t pictures = 0;              // counted by the reader, 0 where it does not count
        bool fields = false;               // pictures coded as two fields, or held for a third one
    };

    void addTrack(int trackNo, Kind kind);
    void packet(const MediaPacket& packet);

    // The pictures of one video track as the output shows them, for Source
    struct Pictures
    {
        std::vector<int64_t> shown;
        int64_t from = INT64_MAX;
        int64_t to = INT64_MIN;
    };

    void setSource(int trackNo, Source source);
    static constexpr const char* DYNAMIC_RANGE = "Dynamic range";
    // a line of its own for a video track, as its dynamic range
    void addLine(int trackNo, const std::string& label, const std::string& text);
    // in seconds, from the start of the video
    void setChapters(const std::vector<double>& starts) { m_chapters = starts; }
    // The highest bitrate of the discs the output may go on: (name, bits per second)
    void setDiscRates(const std::vector<std::pair<std::string, double>>& rates) { m_discRates = rates; }

    // the blocks, each with its heading
    [[nodiscard]] std::vector<std::string> lines() const;
    // the same as members of a JSON document (jsonListing.h)
    void toJson(jsonListing::Value& to) const;

    // What a mux says of a video track whose source has a variable rate, or a constant one the output does not have,
    // where that makes the picture some pictures longer or shorter; empty for any other. outputSpan: from the first
    // picture of the output to its last, on the internal clock. speedGiven: the job asks for another rate itself.
    static std::string rateWarning(int trackNo, const Source& source, int64_t outputSpan, bool speedGiven);

    // the lines of the run, for the end of the scan
    static void give(const std::vector<std::string>& lines);
    [[nodiscard]] static std::vector<std::string> all();

   private:
    struct Track
    {
        Kind kind = Kind::Audio;
        int64_t first = INT64_MAX;  // on the internal clock
        int64_t last = INT64_MIN;   // the start of the last packet
        int64_t end = INT64_MIN;
        std::vector<int64_t> keys;                       // the times of the key pictures
        std::vector<std::pair<int64_t, int64_t>> shown;  // subtitles, from and to (-1: not given)
        bool open = false;                               // the last subtitle has no end yet
        bool sourceSet = false;
        Source source;
        std::vector<std::pair<std::string, std::string>> extra;
    };

    static void subtitle(Track& track, const MediaPacket& packet);
    [[nodiscard]] const Track* mainVideo() const;
    static int64_t pictureOf(const Track* video);
    static int64_t endOf(const Track& track);
    static void videoLines(std::vector<std::string>& out, const Track& track);
    static void subtitleLines(std::vector<std::string>& out, const Track& track, const Track* video);
    static void lengthLine(std::vector<std::string>& out, const Track& track, const Track* video);
    void chapterLines(std::vector<std::string>& out) const;
    void rateLines(std::vector<std::string>& out) const;

    // above a limit: for how long, and from where on, in tenths of a second
    struct Above
    {
        int64_t tenths = 0;
        size_t first = 0;
    };
    [[nodiscard]] std::vector<int64_t> packetsOfSecond() const;
    static Above aboveLimit(const std::vector<int64_t>& second, double limit);
    // the subtitles that stand out, by the time each begins at
    struct Shown
    {
        std::vector<int64_t> early, late, brief, overlap;
    };
    static Shown sortOut(const Track& track, const Track* video);
    struct Chapters
    {
        int64_t off = 0;      // on no key frame
        int64_t past = 0;     // after the end of the video
        double firstOff = 0;  // in seconds
        double behind = 0;    // from the key frame before it
    };
    [[nodiscard]] Chapters checkChapters(const Track& video) const;
    // where the longest gap between two key frames begins, and how long it is
    static std::pair<int64_t, int64_t> longestKeyGap(const Track& track);

    std::map<int, Track> m_tracks;
    std::vector<double> m_chapters;
    std::vector<std::pair<std::string, double>> m_discRates;
    int64_t m_firstDts = INT64_MIN;
    int64_t m_lastDts = INT64_MIN;
    int64_t m_packets = 0;                  // transport packets
    std::vector<int64_t> m_packetsOfTenth;  // by tenths of a second from the first decoding time
};

// Whether the times of a video track are those of pictures that follow each other evenly
struct FrameTimes
{
    static constexpr int64_t NEW_CLOCK = INT64_MIN;  // between the times of two files

    enum class Result
    {
        Unknown,
        Constant,
        EachFile,  // constant in each file of a join, at rates that differ
        Variable
    };
    Result result = Result::Unknown;
    bool even = false;      // a constant track, each picture in its place as nearly as the source can say it
    double fps = 0.0;       // the rate of a constant track
    double fpsError = 0.0;  // how far the times leave it open
    double lowest = 0.0;    // of a variable one, over some pictures in a row; of a join, of its files
    double highest = 0.0;
    int64_t uneven = 0;  // the most a picture of a constant track stands off its even place, in ns
    bool gapsKnown = false;
    int64_t gaps = 0;  // pictures further apart than one lasts
    int64_t longestGap = 0;
    int64_t longestGapAt = 0;  // from the first picture, in ns
    int64_t span = 0;          // from the first picture to the last
    int64_t tail = 0;          // taken off it: the time of pictures missing before the last one
    int clocks = 0;            // how often the times begin anew, the first included
    bool followed = false;     // each picture of the source is known in the output, and so is `apart`:
    int64_t apart = 0;         // the most the output shows one earlier or later than the source, counted from the
                               // first picture of its file, in ns
    bool damaged = false;      // times no file can have

    static FrameTimes judge(const ScanChecks::Source& source);
};

#endif  // SCAN_CHECKS_H_
