// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef TRUEHD_PARTS_H_
#define TRUEHD_PARTS_H_

#include <cstdint>
#include <deque>
#include <functional>
#include <utility>
#include <vector>

#include "abstractDemuxer.h"
#include "mlpCodec.h"

// The TrueHD track of a transport stream in a join of files or in a playlist, with or without its AC-3 core.
//
// The core frames and the TrueHD units are two streams on one PID, 32 ms and less than 1 ms long each. At the start of
// a file, or of the part of it that is played, each of the two goes on where the times of the file put it against the
// picture:
// - A core frame starts within half a frame of its place, as any other sound does.
// - The units can be decoded from one with a major sync on only. They start with the first such unit of the file, and
//   the time in front of it is a gap. Where the units of the file before reach over it, the last of those are left
//   out: they are held back until the units of the next file have come.
// Core frames and units are handed on in the order of their times.
class TrueHdParts
{
   public:
    static constexpr int64_t NO_TIME = INT64_MIN;

    // How the sound of a file goes on in the output. Times in 90 kHz ticks from the start of the track.
    struct Start
    {
        bool placed = false;      // the times of the file say where its sound belongs; else it follows on
        bool runsOn = false;      // the file goes on where the one before ends, in the same stream
        int64_t from = NO_TIME;   // where the part that is played begins, if it is cut there
        int64_t until = NO_TIME;  // where it ends
        // the end is that of the times in the file, not of the places in the output
        bool endsByTimes = false;
    };

    // rawFile: the track is written to a file of its own, which holds no gaps
    TrueHdParts(const int pid, const bool rawFile) : m_pid(pid), m_rawFile(rawFile) {}

    // what the output keeps of the track, for the messages
    void setKept(const bool core, const bool units)
    {
        m_coreKept = core;
        m_unitsKept = units;
    }
    // number: of the file, from 1, for the messages
    void beginFile(const Start& start, int number);
    // A PES of the track begins. due: where its first frame or unit belongs, NO_TIME where the PES has no time.
    void beginPes(int64_t due);
    void add(const uint8_t* data, size_t size);
    // The track has no data for this many ticks, and goes on after them
    void pause(int64_t ticks);

    // Hands on what need not wait any longer; all: everything, at the end of the track. handed: the bytes of the track
    // handed on before.
    void handOn(bool all, int64_t handed, const std::function<void(const uint8_t*, size_t)>& out);
    [[nodiscard]] bool isEmpty() const { return m_core.waiting.empty() && m_units.waiting.empty() && m_bytes.empty(); }
    [[nodiscard]] int64_t heldBytes() const { return m_heldBytes; }
    // Data that is in no frame is not handed on: behind a frame of a false length the reader of the track lost the good
    // ones after it. The bytes of it since asked last.
    [[nodiscard]] int64_t takeDamagedBytes() { return std::exchange(m_damagedBytes, 0); }
    // Where the sound taken so far ends
    [[nodiscard]] int64_t endTicks() const;

    // Where the first core frames and units behind the joints are, for the reader of the track, and for a reader that
    // left out some, where those after them are
    [[nodiscard]] std::vector<AbstractDemuxer::FramePlace> takePlaces();

   private:
    // Times in ns from the start of the track
    struct Piece
    {
        std::vector<uint8_t> data;
        double at = 0.0;
        double length = 0.0;
        double gap = 0.0;     // the gap in front of it
        bool placed = false;  // the reader is told its place
    };
    struct Line
    {
        std::deque<Piece> waiting;
        double first = 0.0;    // where the first one is in the output
        double end = 0.0;      // where what was taken so far ends in the output
        double due = 0.0;      // where the next one belongs by the times of its file
        double pause = 0.0;    // to come in front of the next one
        bool any = false;      // one was taken
        bool started = false;  // one of the file being read was taken
        bool ended = false;    // the part being read is over
    };

    void parse(bool all);
    void settleStart(int64_t due);
    [[nodiscard]] int64_t sizeAt(size_t at, bool& core) const;
    [[nodiscard]] size_t frameAfter(size_t from, size_t end) const;
    [[nodiscard]] int chainFrom(size_t from) const;
    void takeFrame(bool core, const uint8_t* data, size_t size);
    bool startCore(double length, double& gap) const;
    bool startUnits(bool majorSync, double length, double& gap);
    bool cutUnitsBack(double to);
    double startCoreWithUnits(double at);
    void takeDamaged(size_t size);
    void sayGap(bool core, double gap) const;

    int m_pid;
    bool m_rawFile;
    bool m_coreKept = true;
    bool m_unitsKept = true;
    int m_file = 1;
    Start m_start;
    Line m_core;
    Line m_units;
    bool m_waitSync = false;  // the units up to the next major sync are left out

    std::vector<uint8_t> m_bytes;  // read, not parted into frames yet
    bool m_pesAhead = false;       // a PES begins in them, at m_pesAt
    size_t m_pesAt = 0;
    bool m_pesTimed = false;
    double m_pesDue = 0.0;
    bool m_fileBegins = false;  // no PES of the file came yet
    bool m_farOff = false;  // the first one of the file lies far off: the time of the next one tells whether it is so
    bool m_lost = false;    // no frame was found where one should begin
    TrueHdHeader m_header;  // the last major sync

    int64_t m_heldBytes = 0;
    int64_t m_damagedBytes = 0;
    double m_handedEnd = 0.0;  // where what was handed on ends
    std::vector<AbstractDemuxer::FramePlace> m_places;
};

#endif  // TRUEHD_PARTS_H_
