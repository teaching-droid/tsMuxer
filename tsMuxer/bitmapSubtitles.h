// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef BITMAP_SUBTITLES_H_
#define BITMAP_SUBTITLES_H_

#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace text_subtitles
{
class TextToPGSConverter;
}

// The pictures of a bitmap subtitle format other than PGS, redrawn as PGS display sets in the form of a .sup file:
// every segment behind a "PG" header that carries its own times. The PGS reader takes them from there as it takes
// any PGS track, for a transport stream, a disc or a Matroska output alike.
class BitmapToPgs
{
   public:
    BitmapToPgs();
    ~BitmapToPgs();
    // The size of the pictures and the frame rate the display sets are timed to.
    void setCanvas(uint16_t width, uint16_t height, double fps);
    [[nodiscard]] uint16_t width() const { return m_width; }
    [[nodiscard]] uint16_t height() const { return m_height; }
    // The picture, a 32 bit BGRA value per pixel and 0 where it is transparent.
    uint32_t* pixels() { return m_canvas.data(); }
    void clearCanvas();
    // The display sets that show the picture from showTime on (internal clock). First the end of the picture before,
    // where it ends before this one starts; a picture that starts first replaces it. The end of this one, endTime,
    // is held until the next picture or finish(), and is -1 when it stays until the next. A picture with nothing
    // in it ends what is shown; with holdEmptyEnds, that end is held in the same way. False when nothing was written
    // because the picture waits (waitUntilShown).
    bool addPicture(int64_t showTime, int64_t endTime, bool forced, std::vector<uint8_t>& out);
    // The end that is still held, at the end of the track.
    void finish(std::vector<uint8_t>& out);
    // The end a picture with nothing in it makes is held until the next picture, so that its clear is decoded in time
    // for it (see addPicture). Only where finish() surely comes at the end of the track: libass drawing from Matroska.
    void holdEmptyEnds() { m_holdEmptyEnds = true; }
    // A picture is written only when a player can decode it after the display set before it is shown; otherwise
    // addPicture writes nothing and returns false, and a later picture is shown in its place. For pictures that come
    // frame by frame: libass drawing a fade, a move or karaoke.
    void waitUntilShown() { m_waitUntilShown = true; }

   private:
    std::unique_ptr<text_subtitles::TextToPGSConverter> m_pgs;
    std::vector<uint32_t> m_canvas;
    uint16_t m_width = 0;
    uint16_t m_height = 0;
    bool m_shown = false;    // a picture is on the screen
    int64_t m_heldEnd = -1;  // when it goes, internal clock; -1 when it stays until the next
    bool m_holdEmptyEnds = false;
    bool m_waitUntilShown = false;
    int64_t m_lastPts = -1;  // when the last display set written is shown, 90 kHz; -1 before the first
    bool m_warnedColours = false;
    void addClear(double atTimeSec, std::vector<uint8_t>& out, int64_t latestDts = INT64_MAX);
    // When the clear of an end, internal clock, is shown, in seconds: the frame of the end, or with waitUntilShown
    // the first frame after it that a player can decode the clear for after the display set before is shown.
    [[nodiscard]] double clearTime(int64_t end) const;
};

// The frame rate a PGS stream can be marked with that is nearest to fps, or 0 when none is near.
double nearestPgsFrameRate(double fps);

// A bitmap subtitle track of another format, its blocks decoded into pictures and handed on as PGS.
class BitmapSubDecoder
{
   public:
    virtual ~BitmapSubDecoder() = default;
    // One block, at pts (internal clock), that lasts duration, or -1 when it does not say.
    virtual void decode(const uint8_t* data, int size, int64_t pts, int64_t duration, std::vector<uint8_t>& out) = 0;
    virtual void finish(std::vector<uint8_t>& out) { m_pgs.finish(out); }
    // The frame rate was not known from a video track and was taken from the picture size.
    [[nodiscard]] bool rateGuessed() const { return m_rateGuessed; }

   protected:
    BitmapToPgs m_pgs;
    bool m_rateGuessed = false;
    // The canvas, marked with the video's frame rate (videoFps, 0 when the file has no video) or, without one, with
    // guessedFps, the rate the format's television standard has for the picture height.
    void setUp(int width, int height, double videoFps, double guessedFps);
};

// The subpictures of a DVD subtitle track, S_VOBSUB in Matroska: the CodecPrivate is the text of the .idx file, with
// the picture size and the 16 colours, and every block is one subpicture unit.
class VobSubDecoder final : public BitmapSubDecoder
{
   public:
    VobSubDecoder(const uint8_t* idx, int idxSize, double videoFps);
    void decode(const uint8_t* spu, int size, int64_t pts, int64_t duration, std::vector<uint8_t>& out) override;

   private:
    uint32_t m_palette[16]{};  // 0xRRGGBB
    bool m_warned = false;
};

// Whether a DVD subpicture unit is one a player shows also with subtitles off: one of its control sequences has the
// command "forced start of display" (0x00) where a unit of the other kind has "start of display" (0x01).
bool vobSubUnitForced(const uint8_t* spu, size_t size);

// ** THE FORCED PICTURES OF A DVD SUBTITLE TRACK, WRITTEN BESIDE IT. ** A DVD marks the pictures a player shows also
// with subtitles off, the translation of a sign or of a line in another language, unit by unit. In a Matroska file or
// a .sub file the whole track is shown or none of it, as with the forced pictures of a Blu-ray (pgsForcedFilter.h),
// and they are written the same way: a Matroska output and a demux write the forced units of a track kept as it is
// (S_VOBSUB) also as a track or a file pair of their own. A unit is complete on its own, so it is copied as it is.
// Only for a track that has both kinds: the forced units are held back until the track shows one that is not
// forced, and a track that never does gives none.
class VobSubForcedTrack
{
   public:
    struct Unit
    {
        int64_t pts = 0;  // as the muxer has it (internal clock)
        int64_t duration = 0;
        std::vector<uint8_t> data;
        std::vector<uint8_t> additions;  // of a Matroska block copied as it is
    };
    // A unit of the track. The forced units to write now are added to `out`.
    void push(Unit unit, std::vector<Unit>& out);

   private:
    // the units held are small (a few KB each); a track of forced pictures alone as long as this is given up
    static constexpr size_t MAX_HELD_BYTES = 64 * 1024 * 1024;
    bool m_otherSeen = false;
    bool m_givenUp = false;
    size_t m_heldBytes = 0;
    std::vector<Unit> m_held;
};

// The display sets of a DVB subtitle track (ETSI EN 300 743), S_DVBSUB in Matroska: the CodecPrivate holds the
// composition and ancillary page ids, and every block is one display set. Regions, colour tables and the page persist
// from one display set to the next, as the standard's page updates need.
class DvbSubDecoder final : public BitmapSubDecoder
{
   public:
    DvbSubDecoder(const uint8_t* priv, int privSize, double videoFps);
    void decode(const uint8_t* data, int size, int64_t pts, int64_t duration, std::vector<uint8_t>& out) override;
    // The places in the data of the next decode() where bytes were lost on the way, as the counter of the packets that
    // carried it shows them; an object that lost data there shows the lines of it that came whole
    void setLosses(std::vector<int> offsets) { m_losses = std::move(offsets); }

   private:
    struct Clut
    {
        uint32_t entries2[4];  // BGRA, 0 transparent
        uint32_t entries4[16];
        uint32_t entries8[256];
    };
    struct RegionObject
    {
        uint16_t id;
        int x, y;
    };
    struct Region
    {
        int width = 0, height = 0;
        int depth = 0;  // bits per pixel: 2, 4 or 8
        uint8_t clutId = 0;
        std::vector<uint8_t> pixels;  // CLUT entries
        std::vector<RegionObject> objects;
    };
    struct PageRegion
    {
        uint8_t id;
        int x, y;
    };
    // the pixels of all regions together: one region may have 4096x4096, and the display is at most 1920x1080; also
    // the drawing one display set may do (spend)
    static constexpr size_t MAX_REGION_PIXELS = 4096 * 4096;
    // the bitmap objects one region places: a region usually holds a line or two of text, an object each
    static constexpr size_t MAX_REGION_OBJECTS = 256;
    double m_videoFps;
    int m_compositionPage = -1;
    int m_ancillaryPage = -1;
    bool m_canvasSet = false;
    int m_displayWidth = 720, m_displayHeight = 576;
    int m_windowX = 0, m_windowY = 0;
    int m_pageTimeOut = 0;  // seconds
    std::vector<PageRegion> m_page;
    std::map<uint8_t, Region> m_regions;
    std::map<uint8_t, Clut> m_cluts;
    bool m_warnedDamage = false, m_warnedMethod = false, m_warnedSize = false;
    bool m_warnedRegions = false, m_warnedPlaced = false, m_warnedObjects = false;
    bool m_warnedLarge = false, m_warnedSegment = false, m_warnedWork = false, m_warnedLost = false;
    std::vector<int> m_losses;  // setLosses
    // the drawing of the display set being decoded: pixels allocated, filled, written and copied, and bits of object
    // data read, together at most MAX_REGION_PIXELS (spend)
    size_t m_work = 0;

    Clut& clut(uint8_t id);
    bool spend(size_t units);
    void displayDefinition(const uint8_t* seg, int len);
    void pageComposition(const uint8_t* seg, int len);
    void regionComposition(const uint8_t* seg, int len);
    void clutDefinition(const uint8_t* seg, int len);
    // cut: where in an object segment bytes were lost on the way, -1 where none; shift: how many, -1 where not known
    void objectData(const uint8_t* seg, int len, int cut = -1, int shift = -1);
    void lostObjectData(const uint8_t* seg, int len, int cut, int shift);
    bool drawField(Region* region, const uint8_t* data, int len, int x0, int y, bool nonModifying,
                   std::vector<std::pair<int, int>>* lines = nullptr);
    void render();
};

#endif
