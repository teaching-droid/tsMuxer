// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef SRT_STREAM_READER_
#define SRT_STREAM_READER_

#include <deque>
#include <map>
#include <memory>
#include <queue>
#include <set>
#include <string>

#include "abstractStreamReader.h"
#include "avCodecs.h"
#include "avPacket.h"
#include "fs/file.h"
#include "pgsStreamReader.h"
#include "textSubtitles.h"
#include "utf8Converter.h"

class SRTStreamReader final : public AbstractStreamReader
{
   public:
    SRTStreamReader();
    ~SRTStreamReader() override;
    int readPacket(MediaPacket& avPacket) override;
    // ** THE PIECES OF A DRAWN SEGMENT STAY TOGETHER. ** The subtitles are drawn into PGS by the PGS reader held here,
    // whose packets readPacket hands out: a segment over 32 KB comes in pieces with the same times, and more of it
    // follows where that reader says so (a track taken between two pieces split the segment over two PES). Kept as
    // text, a subtitle is one packet.
    [[nodiscard]] bool morePiecesFollow() const override { return !m_keepText && m_dstSubCodec->morePiecesFollow(); }
    int flushPacket(MediaPacket& avPacket) override;
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;
    int64_t getProcessedSize() override { return m_processedSize; }
    // the subtitles read: 0 for an empty file or one that holds no subtitle at all
    [[nodiscard]] int64_t getDeliveredFrames() const override { return m_cuesRead; }
    // A join of subtitle files ("a.srt"+"b.srt"): where each file starts in the output, in ns, the first file at 0
    // (METADemuxer gives it from the video joined from as many files). Each file's cues are moved by it.
    void setJoinStarts(std::vector<int64_t> ns) { m_joinStartsNs = std::move(ns); }
    void onJoinedFileStart() override { m_joinPending = true; }
    // A subtitle from a container that the next one follows at once (its start, in ms as its SRT text gives it): it is
    // not cleared, as the next one takes its place at that moment (see AbstractDemuxer::takeTouchingCues)
    void addTouchingCue(const int64_t ms) { m_touchingCues.insert(ms); }
    // A subtitle from a container and the start of the next one of its track, where that comes later than its end (in
    // ms as its SRT text gives them; see AbstractDemuxer::takeNextCueStarts)
    void addNextCueStart(const int64_t ms, const int64_t nextMs) { m_nextCueStarts[ms] = nextMs; }
    // Where the next file of a join of containers plays (in ms as the SRT text gives it): no subtitle of that file
    // starts before it (see MovDemuxer::addJoint)
    void addJoint(const int64_t ms) { m_joints.insert(ms); }
    // A demux: the record readPacket gave last is left out (by a cut), and the next one takes its number, and the
    // byte order mark where it was the first
    void recordLeftOut(const MediaPacket& packet);
    CheckStreamRez checkStream(uint8_t* buffer, int len, ContainerType containerType, int containerDataType,
                               int containerStreamIndex);
    // Kept as text the track is SRT, in Matroska S_TEXT/UTF8; otherwise it is drawn into PGS
    const CodecInfo& getCodecInfo() override { return m_keepText ? srtCodecInfo : pgsCodecInfo; }
    // keep-text: hand the subtitles over as text, each with its start and duration, instead of drawing
    // them into pictures. Only a muxer that can carry text leaves it on; the others turn it off. In a
    // demux each subtitle is handed over as an SRT record, so the file written is an SRT file.
    // Kept as text, the subtitles are not drawn and need no font: the font is loaded only when they are drawn. Loaded
    // at once, a line with keep-text and without font-name= was refused on Linux and macOS ("No font is named"), and
    // one naming a font not installed there as well.
    void setKeepText(const bool value)
    {
        m_keepText = value;
        if (!value && m_fontSet)
            m_srtRender->m_textRender->setFont(m_font);
    }
    // save-srt: while the subtitles are drawn into pictures, each one is also written to an SRT file there (#643)
    void setSaveSrt(const std::string& fileName);
    // The timeshift of the track, by which its pictures are moved: the .srt is written at their times
    void setSaveSrtShiftMs(const int64_t ms) { m_saveSrtShiftMs = ms; }
    // 3d-plane: the offset sequence of the MVC video that places the drawn subtitles in depth on a 3D disc, 0xff for
    // none, as PGSStreamReader keeps it for a PGS track
    void setOffsetId(const uint8_t value) { m_offsetId = value; }
    [[nodiscard]] uint8_t getOffsetId() const { return m_offsetId; }
    [[nodiscard]] bool keepText() const { return m_keepText; }
    [[nodiscard]] bool hasVideoInfo() const { return m_hasVideoInfo; }
    void setStreamIndex(const int index) override
    {
        m_streamIndex = index;
        m_dstSubCodec->setStreamIndex(index);
    }
    void setDemuxMode(const bool value) override
    {
        m_demuxMode = value;
        const auto pgsReader = dynamic_cast<PGSStreamReader*>(m_dstSubCodec);
        if (pgsReader)
            pgsReader->setDemuxMode(value);
    }
    void setVideoInfo(const uint16_t width, const uint16_t height, const double fps) const
    {
        m_srtRender->setVideoInfo(width, height, fps);
        m_hasVideoInfo = width && height && fps > 0;
        const auto pgsReader = dynamic_cast<PGSStreamReader*>(m_dstSubCodec);
        if (pgsReader)
            pgsReader->setVideoInfo(0, 0, fps);
    }
    void setFont(const text_subtitles::Font& font)
    {
        m_font = font;
        m_fontSet = true;
        if (!m_keepText)
            m_srtRender->m_textRender->setFont(font);
    }
    void setAnimation(const text_subtitles::TextAnimation& animation);
    void setBottomOffset(const int offset) const { m_srtRender->setBottomOffset(offset); }

   protected:
    int writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                          PriorityDataInfo* priorityData) override
    {
        // The picture form needs a header in front of each set; text carries everything it needs
        if (m_keepText)
            return 0;
        return m_dstSubCodec->writeAdditionData(dstBuffer, dstEnd, avPacket, priorityData);
    }

   private:
    UtfConverter::SourceFormat m_srcFormat;
    // Judged UTF-8 only because the start of the file is plain ASCII, which every 8 bit code page shares with UTF-8.
    bool m_utf8Guessed = false;
    bool m_badUnitReported = false;  // a UTF-16 or UTF-32 code unit that is no character was said
    double m_inTime;
    double m_outTime;
    bool m_untilNext = false;  // the timing line has no end: shown until the next subtitle
    bool m_keepText = false;
    uint8_t m_offsetId = 0xff;
    text_subtitles::Font m_font;  // setFont's, loaded when the subtitles are drawn
    bool m_fontSet = false;
    // save-srt: the SRT file, the subtitle waiting for the next one when it has no end, and the count written
    std::unique_ptr<File> m_saveSrt;
    std::string m_saveSrtName;
    std::deque<std::pair<std::string, std::pair<int64_t, int64_t>>> m_saveSrtPending;
    int m_saveSrtCount = 0;
    int64_t m_saveSrtShiftMs = 0;
    void saveSrtCue(const std::string& text, double inTime, double outTime, bool untilNext);
    void saveSrtWrite(const std::string& text, int64_t inMs, int64_t outMs);
    mutable bool m_hasVideoInfo = false;
    struct TextCue
    {
        std::string text;
        double inTime;
        double outTime;
        bool untilNext;
    };
    std::deque<TextCue> m_textCues;
    std::vector<uint8_t> m_textPacket;
    int m_lengthlessCues = 0;   // kept as text: subtitles left out because they have no length
    int m_invalidUtf8Cues = 0;  // kept as text or drawn: subtitles whose bytes were not all valid UTF-8
    int m_unseenCues = 0;       // drawn: subtitles with text, none of which lands inside the picture
    int m_shrunkCues = 0;       // drawn: subtitles too large for the picture, drawn at the largest size that fits
    int m_unfitCues = 0;        // drawn: subtitles that fit the picture at no size, drawn at the smallest size
    bool m_unseenReported = false;
    // a subtitle that ends where or before it starts was said
    bool m_noLengthReported = false;
    bool m_pastClockReported = false;            // a subtitle past the internal clock is left out (addCue)
    int m_pastClockCues = 0;                     // kept as text or drawn: subtitles left out as past the internal clock
    std::set<int64_t> m_touchingCues;            // addTouchingCue
    std::map<int64_t, int64_t> m_nextCueStarts;  // addNextCueStart
    std::set<int64_t> m_joints;                  // addJoint
    int m_srtRecords = 0;                        // demux: SRT records written so far, which numbers the next
    int64_t m_cuesRead = 0;                      // subtitles read from the file
    int64_t m_skippedLines = 0;                  // lines of text that are not part of any subtitle, passed over
    bool m_webVtt = false;                       // a WebVTT file of its own, known by its first line (skipNonCueLine)
    int64_t m_firstSkippedLine = 0;
    std::string m_firstSkippedText;
    int64_t m_counterLine = 0;  // the line of the counter of the subtitle being read
    std::string m_counterText;
    int m_doubleCounters = 0;  // counters written twice, named in a warning
    void skipNonCueLine();
    void reportSkippedLines();
    bool m_openEndWarned = false;
    int readTextPacket(MediaPacket& avPacket);
    void startTextPacket(MediaPacket& avPacket);
    bool prepareTextCue(TextCue& cue, int64_t nextStartMs, int64_t& inMs, int64_t& outMs);
    void appendSrtRecord(const std::string& text, int64_t inMs, int64_t outMs);
    int m_processedSize;
    int32_t m_charSize;
    AbstractStreamReader* m_dstSubCodec;
    text_subtitles::TextToPGSConverter* m_srtRender;
    bool m_lastBlock;
    int parseText(uint8_t* dataStart, size_t len);
    std::vector<uint8_t> m_tmpBuffer;
    std::deque<std::string> m_sourceText;
    std::queue<int32_t> m_origSize;
    // Lines handed to the queue since the file was opened. The line at the front of the queue is
    // therefore m_linesRead - m_sourceText.size() + 1, which is what a parse error should name.
    int64_t m_linesRead;
    std::vector<int64_t> m_joinStartsNs;                 // setJoinStarts
    bool m_joinPending = false;                          // onJoinedFileStart: the next block begins a later file
    size_t m_joinFile = 0;                               // the file of the join being read
    std::deque<std::pair<int64_t, double>> m_joinLines;  // (first line of a later file, its start in s), to come
    double m_joinShift = 0.0;                            // the start of the file the cue being read comes from, in s
    void finishLastLine();
    std::string m_renderedText;
    long m_splitterOfs;
    uint16_t m_short_R;
    uint16_t m_short_N;
    uint32_t m_long_R;
    uint32_t m_long_N;
    text_subtitles::TextAnimation m_animation;

    // the scale the last subtitle too large for the picture was drawn at
    double m_lastFitScale = 0.0;

    enum class ParseState
    {
        PARSE_FIRST_LINE,
        PARSE_TIME,
        PARSE_TEXT
    };
    ParseState m_state;
    uint8_t* renderNextMessage(uint32_t& renderedLen);
    bool readNextCue();
    void addCue(const std::string& text, double inTime, double outTime);
    void flushCueGroup();
    uint8_t* drawNext(uint32_t& renderedLen);

    // Subtitles read from a file that overlap in time are drawn together. A cue waits here until
    // one starts at or after the end of all of them (cues are expected in start order), or the
    // file ends; the group is then cut at every start and end into pieces of screen time, each
    // drawn with every subtitle visible during it. Times are on the frame grid here, as drawn.
    struct Cue
    {
        std::string text;
        double inTime;  // as read, for a cue that is drawn on its own
        double outTime;
        double inFrame;  // on the frame grid
        double outFrame;
    };
    struct Piece
    {
        std::string text;
        double inTime;
        double outTime;
        bool hide;
        double nextIn = -1;  // where the next subtitle starts, after this one is cleared; -1 where not known
    };
    std::vector<Cue> m_cueGroup;
    double m_cueGroupEnd = 0;
    std::deque<Piece> m_toDraw;
    bool m_screenShown = false;  // a piece without its clear is on screen
    // The end of the last piece drawn, held until the next piece is drawn (see passOn), and the data handed on
    std::vector<uint8_t> m_heldTail;
    std::vector<uint8_t> m_handedOn;
    uint8_t* passOn(uint8_t* data, uint32_t& len, const Piece* piece);
    uint8_t* releaseHeldTail(uint32_t& len);
    bool parseTime(const std::string& text);
    static std::string detectUTF8Lang(uint8_t* buffer, int len);
    bool detectSrcFormat(const uint8_t* dataStart, size_t len, int& prefixLen);
    static bool strOnlySpace(const std::string& str);
    static bool hasVisibleText(const std::string& text);
    int blankLineEndsCue() const;
    int nextCueFollows() const;
    void checkUtf8Guess(const uint8_t* line, ptrdiff_t len);
};

#endif
