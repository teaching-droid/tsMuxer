// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef BURST_UNPACKER_H_
#define BURST_UNPACKER_H_

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "abstractStreamReader.h"

struct MediaPacket;

// ** CODED SOUND PACKED FOR A DIGITAL OUTPUT IS TAKEN OUT OF THE SAMPLES THAT HOLD IT. ** AC-3, E-AC-3 or DTS made to
// be played over S/PDIF or HDMI comes in bursts in 16-bit stereo samples: four words in front of each frame, the frame
// in words of the same form, and zeros up to the next burst. A capture of such an output holds them as the samples of
// a WAV, as the PCM of a Matroska or MP4 file, or as the LPCM track of an M2TS, and read as samples they play as noise.
// Only AC-3 and E-AC-3 in a WAV were taken out; DTS in a WAV, and all three in the PCM of a container, were muxed as
// PCM. This tells such samples by their first bursts and takes the frames out, in the same way for the listing and for
// the AC-3 and the DTS reader of a mux.
//
// ** A FRAME COMES AT THE TIME OF THE SAMPLES ITS BURST BEGINS AT. ** The frames taken out of a WAV were timed by
// counting them, each a frame behind the one before. Samples that hold no burst (a pause, a passage of plain sound,
// sound packed in another form, a capture that begins or runs on outside the film) then counted for nothing: the
// sound behind them came early by their length. Each burst stands for a fixed run of samples (AC-3 1536 sample
// pairs, E-AC-3 6144, DTS 512, 1024 or 2048), so the samples read tell the time: a frame whose burst begins behind
// the end of the run before it comes that much later. While no frame comes the reader says how far its samples have
// got: a track of a container that stands still is read on alone, with the picture beside it kept in memory.
//
// ** THE FRAMES TELL HOW LONG A RUN OF SAMPLES IS. ** A burst stands for one frame, so the samples run at the rate its
// frame names (E-AC-3: at four times that rate), and the time of samples without bursts is taken from that. A field
// of the header of the file is not asked: it can be 0 or wrong, and the rate of the frames is the one their own
// times are counted by.
class BurstUnpacker
{
   public:
    // the frames looked for: AC-3 and E-AC-3, or DTS
    enum class Codec
    {
        ac3,
        dts
    };
    // What the listing adds to the line of such a track; a join and a conversion look for it there
    static constexpr const char* LISTED = "(packed for a digital output";
    static constexpr const char* LISTED_IN_PCM = "(packed for a digital output, in PCM)";
    static constexpr const char* LISTED_IN_WAV = "(packed for a digital output, in a WAV)";

    // ** AC-3 INSIDE A WAV. ** A WAVE file can hold AC-3 or E-AC-3 in place of samples, in two forms. With frames as
    // its data (format tag 0x2000, as an encoder or a capture card writes it) the frames are those of an .ac3 file,
    // and the file is listed and muxed as the AC-3 it holds. Packed for a digital output (bursts in 16-bit stereo
    // samples, as made to be played over S/PDIF or HDMI) it was listed as LPCM and muxed as such, which plays as
    // noise, and then refused with the reason. The frames are taken out of the bursts now (unpackBursts), in the
    // listing and by the reader of a mux (take), and the track is the AC-3 or E-AC-3 the file holds.
    enum class WavForm
    {
        none,
        frames,  // AC-3 frames as the data of the file
        bursts   // bursts in the samples
    };
    // `data` is set to where the data of the file begins. `more`, when given, is set where the bytes are the start
    // of a WAVE file and too few to tell: its data, or its first bursts, begin further on.
    static WavForm wavForm(const uint8_t* buf, int len, int& data, bool* more = nullptr, Codec codec = Codec::ac3);
    // Where the data of a WAVE file that begins at buf begin, -1 where they are not found in len bytes
    static int wavDataAt(const uint8_t* buf, int len);

    // a frame taken out: where its burst begins in the samples given, where the frame begins in the frames, the data
    // type of the burst, and the bytes counted as outside before it
    struct Frame
    {
        size_t at;
        size_t out;
        int kind;
        int64_t outside;
    };
    // a frame that was cut off and let go: where its burst begins, and the bytes of the frame that were there
    struct Cut
    {
        size_t at;
        size_t bytes;
    };
    struct Unpack
    {
        Codec codec = Codec::ac3;
        size_t limit = SIZE_MAX;  // the samples are looked at up to here
        bool closed = false;      // the samples end at the limit, as a file does where the next one of a join begins
        int64_t* outside = nullptr;
        std::vector<Frame>* frames = nullptr;
        const std::vector<size_t>* breaks = nullptr;  // places no burst reaches across, in rising order
        std::vector<Cut>* cuts = nullptr;
        // places in rising order, and for each the bytes counted as outside in front of it (set)
        const std::vector<size_t>* countAt = nullptr;
        std::vector<int64_t>* counted = nullptr;
        size_t used = 0;  // set: the samples taken, from the start
    };
    // The frames of the bursts in `in`, added to `out`; `how.used` says how far `in` was taken. What is not taken is
    // the start of a burst that goes on in the next block; with `last` all is taken, and a burst the samples end
    // inside gives the part of its frame that is there. `how.outside`, when given, is raised by the bytes that are
    // neither a burst nor the zeros between bursts. A frame is cut off where a break lies inside it, or where a burst
    // of this codec begins inside it: it is let go (`how.cuts`), and the look goes on there.
    static void unpack(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, bool last, Unpack& how);
    // The same for the listing: the frames added to `out`, what was taken removed from `in`
    static void unpackBursts(std::vector<uint8_t>& in, std::vector<uint8_t>& out, bool last, int64_t* outside = nullptr,
                             Codec codec = Codec::ac3);
    // the bytes of 16-bit stereo samples one burst of a data type stands for
    static int64_t periodBytes(Codec codec, int kind);
    // The same with the frame of the burst (`frame`: as it is handed on, `len` bytes of it). A DTS frame names its
    // samples itself, and where it does they count: they are what the reader's clock adds for the frame, and the
    // clock kept here has to go with that one. By the type alone, bursts typed for 512 samples that hold frames of
    // 1024 and lie that far apart would each get a move of the difference (the sound would run slow), and bursts
    // typed for more samples than their frames hold would leave the clock here ahead at every frame: the passage or
    // gap behind them would be taken off that.
    static int64_t periodBytes(Codec codec, int kind, const uint8_t* frame, size_t len);
    // The bytes of such samples in a second, as the frame of a burst names its sample rate (`frame`: the frame as it
    // is handed on, `len` bytes of it); 0 where it names none
    static int64_t rateOf(Codec codec, int kind, const uint8_t* frame, size_t len);

    // The LPCM track of an M2TS has a header of four bytes in front of the samples of each PES, and its samples high
    // byte first. The size of the samples behind such a header of 16-bit stereo sound; 0 for any other four bytes.
    static size_t lpcmPayloadAt(const uint8_t* p);
    // The start of such a track with bursts in its samples: three of its headers, each where the samples of the one
    // before end, in the first 16 KB of the track, and two bursts in its first 64 KB. 16 KB is the least a reader gets
    // of a track as its first block (MIN_READED_BLOCK of the container reader, which is held to it there), so the
    // listing, which sees more, and the reader tell the same.
    static constexpr int LPCM_FIRST = 16384;
    static constexpr int LPCM_LOOK = 65536;
    // `more`, when given, is set where every header so far is one of such a track and the bytes are too few to tell.
    static bool lpcmBurstsAt(const uint8_t* buf, int size, Codec codec = Codec::ac3, bool* more = nullptr);
    // the first block of such a track: three headers, each where the samples of the one before end
    static bool lpcmStartAt(const uint8_t* buf, size_t len);
    // Such a track in the form of the samples of a WAV: the headers left out, the two bytes of each sample swapped.
    // A header is taken where the next one follows its samples; bytes that are none (packets of the track are missing)
    // are passed over, and `outside`, when given, is raised by them. What stays in `in` is a PES that goes on in the
    // next block, or whose next header is not there yet; with `last` nothing stays. `starts`, when given, gets for
    // each PES where it begins in `in` and its samples in `out`. `breaks`, when given, gets the places in `out` where
    // bytes were passed over in front of a PES; `passed` keeps from one call to the next that some were.
    // `fileEnds`, when given: places in `in` where a later file of a join begins. The last PES of the file before is
    // taken without a header behind it: a file that begins inside a PES brings the rest of that PES first, which is
    // no header, and the last PES of the file before would be passed over with it.
    static void lpcmToWav(std::vector<uint8_t>& in, std::vector<uint8_t>& out, bool last,
                          std::vector<std::array<int64_t, 2>>* starts = nullptr, int64_t* outside = nullptr,
                          std::vector<size_t>* breaks = nullptr, bool* passed = nullptr,
                          const std::vector<size_t>* fileEnds = nullptr);

    // Where the data of a track comes from: a file of its own (a WAV); the PCM of a Matroska or MP4 file, handed on in
    // the form of a WAV; the LPCM track of a transport stream; or another container, never looked at for bursts
    enum class Source
    {
        file,
        wavTrack,
        lpcmTrack,
        other
    };
    static Source sourceOf(AbstractStreamReader::ContainerType type);

    // ** THE TRACK OF A MUX. ** Told from the start of the track: a WAV by its header and the first bursts behind it;
    // the PCM of a Matroska or MP4 file only where it begins with the WAV header those are handed on with (the frames
    // of a coded track never do); the track of a transport stream only where its first block begins with three
    // headers of 16-bit stereo LPCM, and within its first 64 KB. Until it is told the blocks are kept; a track without
    // bursts is then handed on as it came.
    explicit BurstUnpacker(const Codec codec) : m_codec(codec) {}
    enum class State
    {
        unknown,
        no,
        yes
    };
    [[nodiscard]] State state() const { return m_state; }
    // the first blocks of the track are kept, and more of it is needed to tell
    [[nodiscard]] bool waits() const { return m_state == State::unknown && !m_pending.empty(); }
    // what the reader hands on for a block
    enum class Hand
    {
        asGiven,  // the block as it came
        nothing,  // nothing yet: the block is kept until the start of the track tells
        kept,     // no bursts: the blocks kept, in out()
        frames    // the frames taken out of the bursts, in out()
    };
    // a block of the track, [data, data + dataLen) or none, in the order of the track
    Hand take(const uint8_t* data, uint32_t dataLen, bool lastBlock, Source source);
    // what to hand on for nothing, kept and frames, behind the room in front that the block of a reader has
    [[nodiscard]] std::vector<uint8_t>& out() { return m_out; }
    // The next block begins a later file of a join of files (AbstractStreamReader::onJoinedFileStart): no frame
    // reaches from the file before into it
    void fileStarts() { m_fileStarts = true; }
    // The same, placed by the data (AbstractStreamReader::addJoinStart): a later file of a join of transport streams
    // begins at byte atByte of the track. Its first file can end with a whole PES inside a frame, and the next can
    // begin anywhere in its samples: nothing in the data shows the joint then, and the open frame would be filled
    // with the first bytes of the next file. (The Matroska and MP4 files of a join each bring their header, found in
    // the samples.)
    // ** A JOINT INSIDE ONE RECORDING IS NO END. ** A recording split by size into files goes on in the next file
    // with its next byte, and a frame open at the joint is whole with it. Beside a picture the demuxer tells such a
    // pair and gives no joint; without a picture it cannot. So the frame open at a joint is let go only where it is
    // not completed by what follows: where the next burst begins one burst period behind the open one, the files are
    // one recording and the frame is kept.
    void joinStartsAt(Source source, int64_t atByte);
    // ** THE TIMES OF THE CONTAINER GO TO THE FRAMES. ** The marks of a container (AbstractStreamReader::addTimeJump:
    // the sound after a gap, the time of a PES) are at bytes of its samples, and the frames taken out are far fewer
    // bytes. A mark is kept here (false where the reader takes it as it is) and handed back by takeJumps at the frame
    // whose burst begins at its byte or next behind it. The moves this makes itself, for samples without bursts, are
    // handed back there too, each at its frame: the samples from a gap mark to that burst are such a move.
    bool holdJump(Source source, const std::array<int64_t, 4>& jump);
    std::vector<std::array<int64_t, 4>> takeJumps();
    // the bytes of the source read, and the bytes of frames handed on for them
    [[nodiscard]] int64_t sourceBytes() const { return m_srcIn; }
    [[nodiscard]] int64_t passedBytes() const { return m_passed; }
    // ** THE READER SAYS HOW FAR ITS SAMPLES HAVE GOT. ** After a read of the reader that stands at byte `at` of the
    // frames handed on. owedNs: the time its clock does not hold yet, for the time of a packet without data: the
    // samples without bursts whose frame is not read or has not come, and the gap marks by byte not read yet (the
    // gaps by time that lie in such samples are added in afterRead: a track that says no data for a time, then
    // samples without bursts, would say a time the gap short without them and be read on alone). takeMovedNs: the
    // moves its clock has made since asked last, for the mux, which lets the frame behind one wait for the other
    // streams; a passage of a second and more is said there (`seconds`: the time the reader stands at; `quiet`: not
    // said).
    [[nodiscard]] int64_t owedNs(int64_t at) const;
    int64_t takeMovedNs(int64_t at, double seconds, int track, bool quiet);
    // ** A GAP THE CONTAINER GIVES BY TIME IS PLACED BY THE SAMPLES. ** A container also gives gaps by the time of the
    // reader's clock (AbstractStreamReader::addTimeGap): a pause of a Matroska or MOV track, the joint of a join. A
    // reader takes such a gap at the frame whose time is within half a frame of it, which is right where a frame is
    // what the container times. In packed sound the gap begins where the samples end: anywhere behind the bytes of
    // the last burst, inside its period. Taken by half a frame, a gap that begins in the first half of that period
    // would come in front of the last frame before it, and one that lies in samples without bursts a frame late (the
    // clock passes those in one move, at the frame behind them). So the gaps of a packed track are kept here
    // (keepGaps, in front of each read; a gap at the start of the track stays with the reader) and taken in
    // afterRead, in front of the first frame of the first burst that lies behind them. A gap cannot lie inside the
    // bytes of a burst that is whole: it is in front of a burst where it begins before the middle of those bytes,
    // counted from the time of the samples the burst begins at. dueGapsNs: the sum of the gaps due at startNs, in ns,
    // each later one asked with the gaps before it added, and how many they are (`count`); takeDueGaps takes them
    // out of `gaps` as well.
    void keepGaps(std::vector<std::pair<int64_t, int64_t>>& gaps);
    static int64_t dueGapsNs(const std::vector<std::pair<int64_t, int64_t>>& gaps, double startNs,
                             size_t* count = nullptr);
    // the sum of the gaps a container has given by time that a reader has not taken yet
    static int64_t sumGaps(const std::vector<std::pair<int64_t, int64_t>>& gaps);
    // counts a reader's readPacket inside readPacket, also where it leaves by a throw
    struct Depth
    {
        explicit Depth(int& depth) : m_depth(depth) { ++m_depth; }
        ~Depth() { --m_depth; }
        Depth(const Depth&) = delete;
        Depth& operator=(const Depth&) = delete;
        int& m_depth;
    };
    static int64_t takeDueGaps(std::vector<std::pair<int64_t, int64_t>>& gaps, double startNs);
    // The clock of a reader that counts its frames: its time, the moves of it the mux is still to be told
    // (takeMarkGap), and how its time becomes that of a packet
    struct Clock
    {
        double& curPts;
        double& markGap;
        double stretch;
        int64_t offset;
    };
    // All of the above after a read of the reader (`rez`, `avPacket`), which stands at byte `at` of the frames handed
    // on: the mux is told the moves made, the gaps by time are taken in front of the frame they belong to, and a
    // packet without data gets the time the samples read stand for
    // ** WHAT MOVES THE CLOCK ON IS FIRST TAKEN OFF WHAT IT STANDS AHEAD BY. ** The reader counts a frame for each
    // burst, so behind a burst its clock stands at the end of that burst's period. Where the next burst begins in
    // front of that (samples of the period are not there: a hole of the container, the end of a file of a join), the
    // clock stands ahead of the samples by the difference (Handed::backNs), and it is not set back alone: the times
    // of two frames would overlap. But a gap the container gives by time is counted from where the samples end, and a
    // move from where they begin again: added whole to a clock that stands ahead, either would put the sound behind
    // it late by that much, up to one burst period. `gapsTakenNs`: the gaps at the start of the track the reader's
    // clock took in this read (sumGaps before it, less sumGaps behind it).
    // ** A BURST WHOSE FRAMES THE READER LEAVES OUT PUTS ITS CLOCK BEHIND. ** The clock kept here goes on by the
    // period of every burst handed on, the reader's only by the frames it hands on. A frame the reader could not read
    // and left out made the sound behind it come early by its period, and bursts whose frames the reader never hands
    // on (data that only looks like bursts) kept its time standing still while the samples went on, with every one
    // of them kept in memory to the end of the track. A burst the reader has passed without a frame now puts its
    // clock behind the samples by its period, less what the clock stood ahead by where it began; the clock is moved
    // on by that much at the next frame it hands on, and a packet without data says it.
    void afterRead(int rez, MediaPacket& avPacket, int64_t at, const Clock& clock, int track, bool quiet,
                   int64_t gapsTakenNs);
    // the bursts handed on whose first frame lies in [from, to) and which began in front of the end of the period
    // before them, of those afterRead has not passed: the frame's byte, and by how many ns (for a reader that keeps
    // its own clock, frame by frame)
    [[nodiscard]] std::vector<std::array<int64_t, 2>> backsIn(int64_t from, int64_t to) const;
    // The lines of a mux, after take: once that the frames are taken out of the samples; a frame that was cut off; at
    // the end of the track how many bytes were no burst and no filling, where they are more than a header and tags
    // are. `name`: the codec, as the reader's lines name it. `quiet`: not said.
    void say(const std::string& name, int track, Source source, bool lastBlock, bool quiet);

   private:
    Codec m_codec;
    State m_state = State::unknown;
    bool m_foundNow = false;
    // samples in the form of a WAV, not unpacked yet (until the track is told: the blocks kept, as they came)
    std::vector<uint8_t> m_pending;
    std::vector<uint8_t> m_out;
    int64_t m_srcIn = 0;     // the bytes of the source read so far
    int64_t m_passed = 0;    // the bytes of frames handed on for them
    int64_t m_outside = 0;   // the bytes that were no burst and no filling, left out
    int64_t m_rate = 0;      // the bytes of samples in a second, as the frames name it
    bool m_untimed = false;  // samples without bursts came before any frame named a rate
    bool m_untimedSaid = false;
    bool m_lpcm = false;                 // the samples come as the LPCM track of a transport stream
    std::vector<uint8_t> m_lpcmPending;  // that track, not turned into the form of a WAV yet
    bool m_lpcmPassed = false;           // bytes of it were passed over since the last PES taken
    // where m_pending begins: in the data handed to the reader (the marks of a container count the header of each
    // file), and in the samples alone
    int64_t m_handAt = 0;
    int64_t m_sampleAt = 0;
    // the marks kept: at bytes of the LPCM track, at bytes of the data handed on, at their place in the samples
    // (waiting for the frame they go to), and ready for the reader
    std::vector<std::array<int64_t, 4>> m_lpcmJumps;
    std::vector<std::array<int64_t, 4>> m_jumps;
    std::vector<std::array<int64_t, 4>> m_marks;
    std::vector<int64_t> m_markOutside;  // for each of m_marks: the bytes counted as outside in front of its place
    std::vector<std::array<int64_t, 4>> m_ready;
    // the gap marks handed to the reader, each with the frame it is at, until the reader has read that frame
    std::vector<std::array<int64_t, 2>> m_gapsHanded;
    int64_t m_marksReadNs = 0;  // those of them the reader has read since afterRead asked
    int64_t m_markReadAt = 0;   // the frame the last of them is at
    // what the reader's clock stands ahead of the samples by (below 0: behind them, by bursts passed without a frame)
    int64_t m_aheadNs = 0;
    int64_t m_forwardNs = 0;     // the gaps at the start its clock took since the last frame
    int64_t m_lastPeriodNs = 0;  // the period of the last frame handed on
    // the gaps the container gave by time that are not taken yet (keepGaps)
    std::vector<std::pair<int64_t, int64_t>> m_timeGaps;
    // ** A DTS FRAME THAT ENDS IN ZEROS IS SAID. ** DTS has no check sum. A burst cut short in the capture, as where
    // the source stops inside it, with silence behind it, is a frame of its length to the reader: its start sound,
    // the rest zeros. A whole DTS frame ends in zeros too: a few bytes as a rule, a good quarter of a frame of a low
    // bit rate at most. So a frame is named where zeros are half of it or more, and ZERO_END bytes at least; it is
    // kept in its place, as a damaged AC-3 frame is. A burst cut short in its second half is not told so.
    static constexpr int64_t ZERO_END = 64;
    int m_zeroEndsSaid = 0;
    // A burst handed on, until the reader has passed it (afterRead): where its first frame is in the frames handed
    // on, the bytes of its frames, how far it begins in front of the end of the period before it (in ns), the time
    // of its samples, the zero bytes a DTS frame of it ends in where they are said (else 0), and whether a frame of it
    // was handed on by the reader
    struct Handed
    {
        int64_t at;
        int64_t bytes;
        int64_t backNs;
        int64_t periodNs;
        int64_t zeros;
        bool frame;
    };
    std::vector<Handed> m_handed;
    std::vector<int64_t> m_lpcmJoins;  // the bytes of the LPCM track where later files of a join begin
    std::vector<int64_t> m_seams;      // the same as places in the samples, not looked at yet
    // whether the burst open at the start of m_pending, of which `open` bytes lie in front of a joint, goes on behind
    // it: 1 yes or nothing is open there, 0 no, -1 more samples are needed to tell
    [[nodiscard]] int goesOnBehind(size_t open, bool last) const;
    // ** NO FRAME REACHES FROM ONE FILE OF A JOIN INTO THE NEXT. ** A WAV file that ends inside a burst left that
    // burst open, and it was filled with the first bytes of the next file: one frame made of two, and the first frame
    // of the next file lost. The header of a later file is found in the samples (a WAV, or the PCM a Matroska or MP4
    // file hands on), is not read as samples, and no burst reaches across it.
    int m_file = 1;                // the file of the join the samples are of
    bool m_fileStarts = false;     // see fileStarts
    bool m_inHeader = false;       // m_pending begins with the header of a later file, whose data are not found yet
    size_t m_headerLooked = 0;     // m_pending holds no start of such a header before here
    std::vector<size_t> m_breaks;  // places in m_pending no burst reaches across
    // the clock: the samples the frames handed on and the moves made stand for, as a place in the samples
    int64_t m_clockAt = 0;
    int64_t m_movedBytes = 0;      // the samples moved over so far, for the time of the next move
    int64_t m_creditBytes = 0;     // samples read behind the clock for which no frame has come
    int64_t m_outsideAtFrame = 0;  // m_outside at the last frame
    struct Move
    {
        int64_t atByte;  // the frame it is at, in the frames handed on
        int64_t ns;
        int64_t bytes;  // the samples moved over, and those of them that were not zero
        int64_t other;
        int64_t gapsBehind;  // the gaps of the container between it and that frame, in ns (for where it is said)
        bool first;          // the samples in front of the first frame of the track
    };
    std::vector<Move> m_moves;  // the moves not taken by the reader yet
    // what is said: the frames cut off, and the passages
    struct CutSaid
    {
        int file;  // the file of a join that ends inside it, 0 where data are missing
        size_t bytes;
    };
    std::vector<CutSaid> m_cutsToSay;
    int m_cutsSaid = 0;
    int m_cutsMore = 0;
    int m_passagesSaid = 0;
    bool m_passagesMoreSaid = false;
    bool m_endSaid = false;
    bool m_frameHanded = false;  // a frame of the track was handed on
    void addMove(int64_t atByte, int64_t bytes, int64_t other);
    [[nodiscard]] int64_t frameRate(const std::vector<Frame>& frames, size_t i) const;
    [[nodiscard]] int64_t nsOf(int64_t bytes) const;
    void takeSamples(size_t end, bool closed, bool last);
    void sayPassage(int track, double from, const Move& move) const;
    // where byte `at` of the LPCM track lies in the data handed on (take)
    [[nodiscard]] int64_t placeOfLpcm(int64_t at, int64_t lpcmBase, const std::vector<std::array<int64_t, 2>>& pes,
                                      size_t before) const;
};

#endif
