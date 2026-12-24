// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef PGS_STREAM_READER_H_
#define PGS_STREAM_READER_H_

#include <deque>
#include <functional>
#include <vector>
#include "pgsForcedFilter.h"

#include "abstractStreamReader.h"
#include "avCodecs.h"
#include "avPacket.h"
#include "bitStream.h"
#include "textSubtitles.h"
#include "textSubtitlesRender.h"

class PGSStreamReader final : public AbstractStreamReader
{
   public:
    // Set by the SRT reader, which owns one of these to draw text into pictures. Without it the log
    // announces a text subtitle as "Decoding PGS stream", which is where it ends up but not what the
    // user handed over, and his report had three SRT tracks all described that way.
    void setRenderedFromText(const bool value) { m_renderedFromText = value; }
    // The frame rate the stream is marked with is a guess (DVD subtitles from a file without video): fps= replaces
    // it, where for any other PGS stream fps= converts the times from it.
    void setRateGuessed(const bool value) { m_rateGuessed = value; }
    // The track comes from the file of the video of the mux (see the note in readPacket): `rates` gives the frame
    // rate that video's stream has where fps= changes its speed, 0 where it does not, and the rate it is muxed at.
    void setVideoOfItsFile(std::function<void(double& stream, double& mux)> rates)
    {
        m_videoOfItsFile = std::move(rates);
    }
    struct BitmapInfo
    {
        int Width;
        int Height;
#ifdef _WIN32
        RGBQUAD* buffer;  // rgb triple buffer
#else
        text_subtitles::RGBQUAD* buffer;
#endif
    };

    PGSStreamReader();
    ~PGSStreamReader() override
    {
        delete[] m_imgBuffer;
        delete[] m_rgbBuffer;
        delete[] m_scaledRgbBuffer;
        delete[] m_renderedData;
        delete m_render;
    }
    int readPacket(MediaPacket& avPacket) override;
    // more of a segment handed out in pieces follows (see AbstractStreamReader)
    [[nodiscard]] bool morePiecesFollow() const override;
    int flushPacket(MediaPacket& avPacket) override;
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;
    // A join of .sup files: where each file starts in the output, in ns, the first file at 0 (see SRTStreamReader)
    void setJoinStarts(std::vector<int64_t> ns) { m_joinStartsNs = std::move(ns); }
    // and the decoding time of the first display set of each file, in 90 kHz as in the file; -1: none, or the file is
    // placed by its video only (its clearing set at the end of the file before is not moved)
    void setJoinFirstSets(std::vector<int64_t> pts) { m_joinFirstSets = std::move(pts); }
    void onJoinedFileStart() override { m_joinPending = true; }
    int64_t getProcessedSize() override;
    CheckStreamRez checkStream(uint8_t* buffer, int len, ContainerType containerType, int containerDataType,
                               int containerStreamIndex);
    const CodecInfo& getCodecInfo() override { return pgsCodecInfo; }
    // the display sets read (one Presentation Composition Segment each): 0 for a file that is no PGS at all
    [[nodiscard]] int64_t getDeliveredFrames() const override { return m_compositions; }
    // void setDemuxMode(bool value) {m_demuxMode = value;}
    static int calcFpsIndex(double fps);

    // void setVideoWidth(int value);
    // void setVideoHeight(int value);
    // void setFPS(double value);
    void setVideoInfo(uint16_t width, uint16_t height, double fps);
    void setFontBorder(const int value) { m_fontBorder = value; }
    // forced-pictures on the meta line: the track gives only its forced pictures
    void setForcedOnly(const bool on) { m_forcedOnly = on; }
    [[nodiscard]] bool forcedOnly() const { return m_forcedOnly; }
    [[nodiscard]] int64_t forcedPicturesWritten() const { return m_forcedFilter.forcedPictures(); }
    void setBottomOffset(const int value) const { m_render->setBottomOffset(value); }
    void setOffsetId(const uint8_t value) { m_offsetId = value; }
    [[nodiscard]] uint8_t getOffsetId() const { return m_offsetId; }

    // SS PG data
    bool isSSPG;
    int leftEyeSubStreamIdx;
    int rightEyeSubStreamIdx;
    int ssPGOffset;
    // The aligned subtitles of a 3D playlist's PG stream (top, bottom), muxed with it as the eyes of a stereo one are
    int alignedSubStreamIdx[2] = {-1, -1};
    uint8_t alignedOffset[2] = {0xff, 0xff};
    // A picture-in-picture subtitle of a playlist: a disc writes it in the picture-in-picture list, not as an
    // ordinary subtitle (MPLSParser::composeSTN_table)
    bool isPiP = false;

   protected:
    int writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                          PriorityDataInfo* priorityData) override;

   private:
    struct PGSRenderedBlock
    {
        PGSRenderedBlock(int64_t _pts, int64_t _dts, int _len, uint8_t* _data)
            : pts(_pts), dts(_dts), len(_len), data(_data)
        {
        }
        int64_t pts;
        int64_t dts;
        unsigned len;
        uint8_t* data;
    };

    enum class State
    {
        stParsePES,
        stParsePGS,
        stMediaPacketFragmented
    };
    enum class CompositionState
    {
        csNormalCase,
        csAcquisitionPoint,
        csEpochStart,
        csEpochContinue
    };
    State m_state;
    // JCDR : the three fields below overshadow the fileds in AbstractDemuxer
    // See whether they can be removed.
    // uint8_t* m_curPos;
    // uint8_t* m_buffer;
    // size_t m_tmpBufferLen;
    std::vector<uint8_t> m_tmpBuffer;
    int64_t m_lastPTS;
    std::vector<int64_t> m_joinStartsNs;  // setJoinStarts
    bool m_joinPending = false;           // onJoinedFileStart: the next block begins a later file
    size_t m_joinFile = 0;                // the file of the join whose segments are read
    int64_t m_joinShift = 0;              // its start, on the internal clock
    bool m_joinClearing = false;          // the display set being read only clears the screen (a join)

    std::vector<int64_t> m_joinFirstSets;  // setJoinFirstSets
    int64_t m_joinShownPts = INT64_MIN;    // the latest display set with objects of the file being read
    int64_t m_maxPTS;
    int64_t m_lastDTS;
    int64_t m_processedSize;
    uint8_t* m_avFragmentEnd;
    int m_afterPesByte;
    int m_fontBorder;

    uint16_t m_video_width;
    uint16_t m_video_height;
    double m_frame_rate;
    double m_newFps;
    double m_scale;
    bool m_needRescale;

    uint8_t* m_imgBuffer;
    uint8_t* m_rgbBuffer;
    uint8_t* m_scaledRgbBuffer;
    std::map<uint8_t, text_subtitles::YUVQuad> m_palette;
    uint16_t m_scaled_width;
    uint16_t m_scaled_height;
    uint16_t m_lineHeight = 0;  // video-height= as the line gives it
    bool m_firstRenderedPacket;
    bool m_renderedFromText;
    bool m_rateGuessed = false;
    bool m_replaceRate = false;
    std::function<void(double&, double&)> m_videoOfItsFile;
    bool m_scalePes = false;        // the PES times of a transport stream follow its own video's change of speed
    int m_firstRateIndex = -1;      // the frame rate code of the first PCS
    bool m_mixedRateSaid = false;   // the warning that the PCS give more than one rate, once
    int64_t m_compositions = 0;     // the PCS read (getDeliveredFrames)
    bool m_badDescriptor = false;   // the first PCS gives a size or a frame rate code no PGS stream has
    bool m_sizeChangeSaid = false;  // video_descriptor: another picture size than the first was said

    text_subtitles::TextToPGSConverter* m_render;
    uint8_t* m_renderedData;
    std::vector<PGSRenderedBlock> m_renderedBlocks;

    // A PGS stream drawn at another size: the objects of the epoch, kept until the next epoch starts, so that a display
    // set that shows them again without their data (a new palette, or the same picture) still has them
    struct PgsObject
    {
        uint16_t width = 0;
        uint16_t height = 0;
        std::vector<uint8_t> rle;
        bool open = false;  // its last segment is still to come
    };
    std::map<uint16_t, PgsObject> m_objects;
    // the objects the PCS of the display set shows: the object, its place and the part of it shown
    struct PgsPlacedObject
    {
        uint16_t id = 0;
        uint16_t x = 0;
        uint16_t y = 0;
        bool forced = false;
        bool cropped = false;
        uint16_t cropX = 0;
        uint16_t cropY = 0;
        uint16_t cropWidth = 0;
        uint16_t cropHeight = 0;
    };
    std::vector<PgsPlacedObject> m_dsObjects;
    std::vector<uint8_t> m_shownPicture;                        // the picture on the screen, as the source's colours
    std::map<uint8_t, text_subtitles::YUVQuad> m_shownPalette;  // and their palette

    int64_t m_lastSetPts = 0;     // the display set written last: its presentation time
    int64_t m_lastSetEndDts = 0;  // and the decoding time of its END
    bool m_setWritten = false;    // a display set was written
    void keepSetOrder(int64_t& pts, int64_t& dts, int64_t drawTime) const;
    int64_t gridTimeFrom(int64_t ticks) const;
    void renderTextShow(int64_t inTime);
    void renderTextHide(int64_t outTime);
    void renderDisplaySet();
    // A display set with a forced object and another, drawn as two objects (renderTwoObjects): the windows of the set
    // on the screen, for its clear; empty after a set of one object
    std::vector<text_subtitles::TextToPGSConverter::PlacedObject> m_twoWindows;
    bool renderTwoObjects(int64_t inTime);
    void scaleDrawn();
    int64_t gridTime(int64_t internalTime) const;
    // the object segments composed at data, one rendered block each (in a TS, each goes into a PES packet of its own)
    void addObjectBlocks(int64_t pts, int64_t dts, int len, uint8_t* data);

    // A PGS stream drawn at another size: the display set being read, from its PCS to its END
    bool m_dsOpen = false;           // a PCS was read, its display set is not drawn yet
    bool m_dsDrawn = false;          // an object of the set was drawn into the picture
    bool m_dsForced = false;         // an object of the set is forced
    bool m_dsClears = false;         // the set shows nothing (no object, or not an epoch start without an object)
    bool m_dsHasObjectData = false;  // an ODS was read in the set
    int64_t m_dsTime = 0;            // its presentation time, on the internal clock
    bool m_pictureShown = false;     // a drawn picture is on the screen
    int64_t m_demuxDtsShift = 0;     // --demux: how much later the display set being read is written

    void video_descriptor(BitStreamReader& bitReader);
    void composition_descriptor(BitStreamReader& bitReader);
    void composition_object(BitStreamReader& bitReader);
    static void pgs_window(BitStreamReader& bitReader);
    void readPalette(const uint8_t* pos, const uint8_t* end);
    void readObjectDef(const uint8_t* pos, const uint8_t* end);
    // An object read into runs, each one colour over columns of a line of the object; the runs of a line follow one
    // another from its first column on
    struct PgsRun
    {
        uint32_t x;
        uint16_t count;
        uint8_t colour;
    };
    struct PgsRuns
    {
        std::vector<PgsRun> runs;
        std::vector<uint32_t> lines;  // where the runs of each line begin, and after the last line where they end
    };
    // the runs of the first `lines` lines of an object's data that begin left of `columns`
    static void readRuns(const std::vector<uint8_t>& rle, int lines, int columns, PgsRuns& out);
    // which: 0 every object of the set, 1 the forced ones alone, 2 the others alone
    bool composeDisplaySet(int which = 0);
    void yuvToRgb(int minY) const;
    static void rescaleRGB(const BitmapInfo* bmpDest, const BitmapInfo* bmpRef);
    // The picture size and frame rate of the first composition in the data. In the PES of a transport stream
    // (pesFramed), where the segments from its first byte on do not lead to one, that of the first PES header followed
    // by a composition, and that PES header is returned; else nothing.
    uint8_t* intDecodeStream(uint8_t* buffer, size_t len, bool pesFramed);

    int m_palleteID;
    int m_paletteVersion;
    bool m_isNewFrame;
    uint16_t m_objectWindowHeight;
    uint16_t m_objectWindowTop;
    uint16_t m_objectWindowLeft = 0;
    uint16_t m_objectWindowWidth = 0;
    uint8_t m_offsetId;
    bool m_forced_on_flag;

    // forced-pictures: only the forced pictures of the track are handed on (pgsForcedFilter.h). The segments of the
    // source are gathered whole, given to the filter, and what it writes is handed out in packets.
    bool m_forcedOnly = false;
    PgsForcedFilter m_forcedFilter;
    std::vector<uint8_t> m_forcedIn;  // the segment of the source being gathered
    int64_t m_forcedInPts = 0;
    int64_t m_forcedInDts = 0;
    std::deque<PgsForcedFilter::Segment> m_forcedOut;  // the segments to hand out
    size_t m_forcedOutPos = 0;                         // how much of the first of them is handed out
    bool m_forcedPacket = false;                       // the packet handed out last is one of them
    int readSourcePacket(MediaPacket& avPacket);

    CompositionState composition_state;

    // .sup input: every segment there begins with the "PG" marker, and that marker is how the reader finds its
    // way back after a damaged segment.
    // A .sup begins with a marker as well: with one or two bytes in front of it, the first subtitle was lost.
    bool m_supExpectMarker = true;
    bool m_supStarted = false;  // the first segment of a .sup has been found
    int m_supDamagedSegments = 0;
    [[nodiscard]] uint8_t* findSupMarker(uint8_t* from) const;
    void warnSupDamage();

    // A transport stream: the segments come in PES, whose headers are in the data, and the next PES header is how the
    // reader finds its way back after a segment that lost bytes (skipLostSegment)
    bool m_pesFramed = false;  // a PES header of a transport stream has been read
    bool m_seekPes = false;    // after lost data: the next PES header is looked for before anything is read
    int m_pesDamagedSegments = 0;
    [[nodiscard]] bool plausibleAfterSegment(const uint8_t* p, int depth = 0) const;
    [[nodiscard]] uint8_t* findPesStart(uint8_t* from, const uint8_t* to) const;
    void warnPesDamage();
};

#endif
