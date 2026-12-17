// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef WVTT_COPY_H_
#define WVTT_COPY_H_

#include <cstdint>
#include <string>
#include <vector>

// WebVTT of an MP4 file (ISO/IEC 14496-30) as the records a copied Matroska text track is handed on in
// (MatroskaCopyStreamReader): one record a cue, with its cue settings, identifier and comments.
//
// The format splits a cue that overlaps another into samples that do not, each sample carrying the whole cue box
// again. A cue box that comes again, byte for byte, in the sample that starts where the cue ends is the same cue: its
// end moves on instead of a new cue starting. Every sample of the track is added, in the order the track is read,
// before any record is taken, so each cue is handed on with the sample it starts in, its end already known.
//
// The timestamps inside a cue's text (<00:00:01.500>) are on the track's media timeline; Matroska keeps them relative
// to the start of the block, so the time on that timeline where the block starts is taken off. In a track in
// fragments that timeline starts at the first tfdt: a timestamp written from 0 instead comes out earlier by that time,
// and is taken out where that puts it outside its cue (relativeCueTimes).
//
// Two cues that follow each other with the same box, byte for byte, are one cue to this reading: the format has no
// other mark of the same cue where the cue has no identifier.
//
// A comment (vtta) goes with the cue after it, in the order of the boxes: the first cue with text that starts after
// it (one that goes on from the sample before was written before it, and one with no text is left out). One after the
// last cue has no cue to go with, and Matroska no place for it, so it is not kept.
//
// A cue box (vttc) with bytes after its boxes that form no box keeps its cue where its text box (payl) is whole and so
// is any identifier or settings box (iden, sttg); the bytes are skipped, with a warning. Any other cue box whose boxes
// do not fill it, and one that does not fit in its sample, is broken and left out, with a warning, and so is a cue with
// no text (none, or timestamps alone).
//
// A byte that is not valid UTF-8 in the text, identifier, settings or comments of a cue is written as U+FFFD, with a
// warning, as the SRT reader writes it (Matroska text and WebVTT files are UTF-8).
//
// Each warning is given once for each file of a track, with a count of all such cues of the file when its last cue is
// handed on: a warning names the file and gives the time in it (as the file plays, after its edit list), and in a
// later file of a join also the time in the output.
class WvttCueMerger
{
   public:
    // webm: the WebM form (D_WEBVTT): the identifier and the settings as the first two lines of the block, without the
    // comments. Otherwise S_TEXT/WEBVTT: the settings, the identifier and the comments in BlockAdditional 1, a line
    // each for the first two. track: the track and its file, as the warnings name them. mediaMs: the time on the media
    // timeline that a startMs of 0 stands for (the first tfdt of a track in fragments).
    WvttCueMerger(bool webm, std::string track, int64_t mediaMs);

    // The most cues a track may hold: their text is held in memory
    static constexpr size_t maxCues = size_t{1} << 19;

    // The cues of a track counted as addSample merges them, sample by sample, without their text: a cue box (vttc)
    // that comes again, byte for byte, in the sample that starts where the last one ends is the cue going on
    class CueCount
    {
       public:
        // False, and nothing counted, where the cues of the samples so far and those that start in this one are more
        // than maxCues
        [[nodiscard]] bool add(const uint8_t* data, const uint8_t* end, int64_t startMs, int64_t endMs);

       private:
        size_t m_cues = 0;
        std::vector<size_t> m_last;  // a hash of each whole cue box of the last sample added, in order of the hashes
        int64_t m_lastEndMs = 0;
    };

    // The next sample of the track, number `sample` from 0, from its start to its end in ms on the track's timeline.
    // A comment (vtta) goes with the next cue with text that starts after it. False, and nothing added, where the cues
    // of the samples so far and those that start in this one are more than maxCues (CueCount).
    [[nodiscard]] bool addSample(const uint8_t* data, const uint8_t* end, uint64_t sample, int64_t startMs,
                                 int64_t endMs);
    // The cues still open end with the last sample added
    void closeAll();
    // Where the file lies in the output, for the times the warnings of addSample give: shiftMs as records takes it,
    // fromMs as Bounds::fromMs. Given before the first sample is added.
    void setPlace(int64_t shiftMs, int64_t fromMs);

    // Where the cues of the open file of a join lie in the output, in ms. One that ends at or before fromMs (where the
    // file starts) is left out, and one that runs over it starts there. One that starts at or after untilMs (where the
    // next file plays; -1 where none does) is left out with a warning, and one that runs over it ends there.
    // untilWhat: what ends there, as the warning says it ("the file's pictures end").
    struct Bounds
    {
        int64_t fromMs = 0;
        int64_t untilMs = -1;
        const char* untilWhat = "";
    };
    // The warning for a cue of track (its file named) left out as one that starts at or after bounds.untilMs: its
    // time in its file and in the output, at outMs in the output
    static std::string lateCueWarning(const std::string& track, int64_t outMs, const Bounds& bounds);

    // The broken boxes of a sample (data to end) of a track drawn as SRT, where a broken box is left out as addSample
    // leaves it out: each cue box (vttc) whose boxes do not fill it so that its cue cannot be told, and one box at the
    // end that does not fit in the sample (a cue box, an empty-cue box or a stub shorter than a box header)
    static size_t brokenBoxes(const uint8_t* data, const uint8_t* end);
    // The warning for the first sample of a file of a track with a broken box: its time in its file, and in the output
    // where fromMs (where the file starts in the output) is not 0, at outMs in the output; and the count of them
    static std::string brokenBoxWarning(const std::string& track, int64_t outMs, int64_t fromMs);
    static std::string brokenCountWarning(const std::string& track, size_t boxes);
    // Whether the warning (count false) or the count (true) of the broken boxes of track (its file named) at fromMs in
    // the output (where the file starts there) is to be told now: once for each track of each file of a join, as a job
    // reads a file more than once (a look at the start of each file for what its tracks hold, as pictures or SRT text,
    // then the job, which may keep the track as WebVTT); false while a file is only looked at quietly
    // (traceWarnings::silent)
    static bool firstBrokenTold(const std::string& track, int64_t fromMs, bool count);

    // The records of the cues not handed on yet that start in the samples before number `samples`, their times moved
    // by shiftMs (where the track starts in the output) and kept within bounds. `next` gets the place after them,
    // which handedOn takes once they are handed on. A cue left out is counted the first time it is met here.
    std::string records(uint64_t samples, int64_t shiftMs, size_t& next, const Bounds& bounds);
    // Once the last cue is handed on, the count of each kind of cue left out (or of cue box) that more than one had
    // is said
    void handedOn(size_t next);

    // A cue's text with its timestamps made relative to startMs. Only the timestamps after startMs and before endMs,
    // each later than the one before, are kept, as WebVTT allows inside a cue; the others are taken out and their
    // text kept. shown, when given, gets whether anything but timestamps (and line ends after them) is left.
    static std::string relativeCueTimes(const std::string& text, int64_t startMs, int64_t endMs, bool* shown = nullptr);

    // The WebVTT header of a track (its vttC box) made one that a reader takes as WebVTT and takes no cue from. Where
    // its first line (after a byte order mark) is not WEBVTT, alone or followed by a space or a tab, the line WEBVTT is
    // written before it. A line after the first with "-->" is read as the times of a cue, one the track does not have:
    // where it is the first or second line of a block, the block is left out, and in the first block that line and the
    // lines after it; as the third or a later line of a later block, it and the lines after it in the block. Returns
    // what was wrong, a warning's words each ("its WebVTT header ..."); none where the header is valid or empty (WebM
    // has none), and then it is not changed.
    static std::vector<std::string> validHeader(std::string& header);

   private:
    struct Cue
    {
        std::string identifier;
        std::string settings;
        std::string payload;
        std::string comments;
        int64_t startMs = 0;
        int64_t endMs = 0;
        uint64_t sample = 0;  // the sample it starts in
        bool shown = false;   // its text holds more than timestamps (relativeCueTimes)
        // the parts that held bytes that are not valid UTF-8, written as U+FFFD
        bool badText = false;
        bool badIdentifier = false;
        bool badSettings = false;
        bool badComments = false;
    };
    // count: the first time the cue is met (records runs over the same cues again when they are handed on)
    void writeRecord(const Cue& cue, int64_t shiftMs, const Bounds& bounds, bool count, std::string& out);
    // A time on the track's timeline (startMs of addSample) as the warnings give it: in the file as it plays, and in a
    // later file of a join also in the output
    static std::string when(int64_t trackMs, int64_t shiftMs, int64_t fromMs);

    bool m_webm;
    std::string m_track;
    int64_t m_mediaMs;
    std::vector<Cue> m_cues;               // in the order of their start times
    std::vector<size_t> m_open;            // the cues that run to the end of the last sample added, in that order
    std::vector<std::string> m_openBoxes;  // the whole cue box of each, to know it again in the next sample
    int64_t m_lastEndMs = 0;               // where the last sample added ends
    std::string m_comments;                // comments waiting for the next cue with text
    bool m_badComments = false;            // one of them held bytes that are not valid UTF-8
    int64_t m_shiftMs = 0;                 // setPlace
    int64_t m_fromMs = 0;
    CueCount m_count;   // the cues of the samples added, as the limit counts them
    size_t m_next = 0;  // the first cue not handed on yet
    size_t m_met = 0;   // the first cue records has not met yet
    bool m_countsSaid = false;
    // what was left out (or skipped), counted: each kind is warned of at its first
    size_t m_brokenBoxes = 0;   // cue boxes left out as broken
    size_t m_strayCues = 0;     // cues with bytes after the boxes in their cue box, which were skipped
    size_t m_arrowCues = 0;     // cues whose identifier was left out for its "-->"
    size_t m_textlessCues = 0;  // cues with no text
    size_t m_lengthlessCues = 0;
    size_t m_lateCues = 0;  // cues that start where the next file of a join plays, or later
    size_t m_pastClockCues = 0;
    size_t m_badUtf8Cues = 0;  // cues written with U+FFFD for bytes that are not valid UTF-8
};

#endif
