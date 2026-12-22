// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "bitmapSubtitles.h"

#include <fs/systemlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>

#include "byteOrder.h"
#include "textSubtitles.h"
#include "vod_common.h"

using text_subtitles::CompositionMode;
using text_subtitles::TextToPGSConverter;
using text_subtitles::YUVQuad;
#ifndef _WIN32
using text_subtitles::RGBQUAD;  // windows.h has it on Windows
#endif

// ** THE NEAREST RATE, NOT THE FIRST NEAR ONE. ** 23.976 lies within 0.5 % of 24, 29.97 of 30 and 59.94 of 60, and the
// first rate of the list within 0.5 % was taken: text drawn at fps=24, 30 or 60 was timed at the 1001 rate and came
// early by 0.1 %, 2.7 s at 45 minutes, while its pictures said 24, 30 or 60 (since 3.0.0).
double nearestPgsFrameRate(const double fps)
{
    static constexpr double RATES[] = {24000.0 / 1001, 24, 25, 30000.0 / 1001, 30, 50, 60000.0 / 1001, 60};
    double best = 0;
    for (const double rate : RATES)
        if (fabs(fps - rate) < rate * 0.005 && (best == 0 || fabs(fps - rate) < fabs(fps - best)))
            best = rate;
    return best;
}

BitmapToPgs::BitmapToPgs() : m_pgs(std::make_unique<TextToPGSConverter>(false)) {}

BitmapToPgs::~BitmapToPgs() = default;

void BitmapToPgs::setCanvas(const uint16_t width, const uint16_t height, const double fps)
{
    m_width = width;
    m_height = height;
    m_canvas.assign(static_cast<size_t>(width) * height, 0);
    m_pgs->setCanvas(width, height, fps);
    m_pgs->setImageBuffer(reinterpret_cast<uint8_t*>(m_canvas.data()));
}

void BitmapToPgs::clearCanvas() { std::fill(m_canvas.begin(), m_canvas.end(), 0); }

void BitmapToPgs::addClear(const double atTimeSec, std::vector<uint8_t>& out, const int64_t latestDts)
{
    uint32_t len = 0;
    const uint8_t* data = m_pgs->doClear(atTimeSec, len, latestDts);
    out.insert(out.end(), data, data + len);
    m_shown = false;
    m_lastPts = llround(m_pgs->alignToGrid(atTimeSec) * 90000.0);
}

double BitmapToPgs::clearTime(const int64_t end) const
{
    double sec = m_pgs->alignToGrid(static_cast<double>(end) / INTERNAL_PTS_FREQ);
    // ** A CLEAR, TOO, IS DECODED AFTER THE DISPLAY SET BEFORE IT IS SHOWN. ** Its window is cleared for as long as it
    // takes to draw: a large one (two lines far apart) takes more than a frame. Where the picture before was shown
    // less than that before the end, the line stays until the first frame the clear can follow it.
    if (m_waitUntilShown && m_lastPts >= 0 && m_pgs->m_videoFps > 0)
        while (llround(sec * 90000.0) - m_pgs->m_lastWindowDrawTime - 1 <= m_lastPts)
            sec = m_pgs->alignToGrid(sec + 1.0 / m_pgs->m_videoFps);
    return sec;
}

bool BitmapToPgs::addPicture(const int64_t showTime, const int64_t endTime, const bool forced,
                             std::vector<uint8_t>& out)
{
    const double inSec = m_pgs->alignToGrid(static_cast<double>(showTime) / INTERNAL_PTS_FREQ);
    // The end of the picture before, when it comes before this one. When it does not, or when the two fall on the
    // same frame, the new picture replaces the old one on the screen, as a text subtitle does that follows the one
    // before without a gap.
    const auto endBefore = [&](const int64_t latestDts)
    {
        if (m_shown && m_heldEnd >= 0)
        {
            const double outSec = clearTime(m_heldEnd);
            if (outSec < inSec)
                addClear(outSec, out, latestDts);
        }
        m_heldEnd = -1;
    };

    // Fewer colours until the picture packs: the same steps as for a text subtitle.
    uint32_t mask = 0;
    int step = 0;
    while (!m_pgs->rlePack(mask))
    {
        if (++step > 32)
        {
            if (!m_warnedColours)
                LTRACE(LT_WARN, 2,
                       "Warning: a subtitle picture at " << floatToTime(inSec)
                                                         << " could not be packed as PGS and was left out.");
            m_warnedColours = true;
            endBefore(INT64_MAX);
            return true;
        }
        const auto tmp = reinterpret_cast<uint8_t*>(&mask);
        const int idx = (step - 1) % 4;
        tmp[idx] <<= 1;
        tmp[idx]++;
    }
    if (m_pgs->m_rleLen == 0)
    {
        // Nothing to show: the picture empties the screen. Where such ends are held, that end is held as the end of a
        // picture is, unless the picture ends earlier: the next picture says when the clear is decoded.
        if (m_shown && m_holdEmptyEnds && (m_heldEnd < 0 || m_heldEnd > showTime))
            m_heldEnd = showTime;
        else
        {
            endBefore(INT64_MAX);
            if (m_shown)
                addClear(inSec, out);
        }
        return true;
    }

    // As for a text subtitle (TextToPGSConverter::doConvert): the presentation, the window, the palette and the
    // object, each with the times a player needs to decode and draw it, then the end of the display set. The window
    // and the object are the box around what the picture draws, at the place it has in the picture (packDrawnBox);
    // they were as wide as the picture. Every picture starts an epoch, which only its clear continues, so the window
    // may change from one picture to the next: also on each frame of a fade, a move or karaoke that libass draws.
    const uint16_t top = m_pgs->padToLeastHeight(m_pgs->minLine());
    const auto lines = static_cast<uint16_t>(largerOf(8, m_pgs->renderedHeight()));
    const uint16_t left = m_pgs->m_objectLeft;
    const uint16_t width = m_pgs->m_objectWidth;
    const double objectPixels = static_cast<double>(lines) * width;
    const int64_t decodeTime = TextToPGSConverter::objectDecodeTime(objectPixels);
    const int64_t drawTime = TextToPGSConverter::windowDrawTime(objectPixels);
    const int64_t decodeDuration =
        largerOf(TextToPGSConverter::windowDrawTime(static_cast<double>(m_width) * m_height), decodeTime) + drawTime;
    const int64_t pts = llround(inSec * 90000.0);
    const int64_t dts = pts - decodeDuration;
    if (m_waitUntilShown)
    {
        // ** A DISPLAY SET IS DECODED AFTER THE ONE BEFORE IT IS SHOWN. ** Every picture starts an epoch, and a player
        // decodes it (clearing the whole screen first) only once the display set before is on the screen. A picture
        // that would have to be decoded earlier waits: a later frame of the fade or move takes its place.
        if (m_lastPts >= 0 && dts <= m_lastPts)
            return false;
        // The same for the clear of a picture that ended a few frames before this one: the clear is left out, and
        // this picture replaces the one before at its own time, which stays on the screen until then.
        if (m_shown && m_heldEnd >= 0 && dts <= llround(clearTime(m_heldEnd) * 90000.0))
            m_heldEnd = -1;
    }
    // ** THE CLEAR BEFORE A PICTURE IS DECODED NO LATER THAN THE PICTURE. ** A picture is decoded for as long as the
    // whole screen takes to clear, and more, before it is shown: where the one before ended less than that before
    // it, its clear was decoded after the new picture, and the decoding times of the stream went back. The clear is
    // then decoded with the picture, still shown at its own time.
    endBefore(dts);
    m_pgs->m_lastWindowLeft = left;
    m_pgs->m_lastWindowTop = top;
    m_pgs->m_lastWindowWidth = width;
    m_pgs->m_lastWindowHeight = lines;
    m_pgs->m_lastWindowDrawTime = drawTime;

    const int64_t odfPts = dts + decodeTime;
    m_pgs->palette_update_flag = false;
    m_pgs->m_paletteID = 0;
    m_pgs->m_paletteVersion = 0;

    // A display set needs at most its picture packed, which rlePack keeps within (width + 16) bytes a line, and the
    // headers of its segments.
    std::vector<uint8_t> buf(static_cast<size_t>(m_pgs->m_rleLen) + (m_pgs->m_rleLen / 65000 + 1) * 32 + 2048);
    uint8_t* cur = buf.data();
    cur += m_pgs->composePresentationSegment(cur, CompositionMode::Start, pts, dts, left, top, true, forced);
    cur += m_pgs->composeWindowDefinition(cur, pts - drawTime, dts, left, top, width, lines);
    cur += m_pgs->composePaletteDefinition(m_pgs->m_paletteByColor, cur, dts, dts);
    cur += m_pgs->composeObjectDefinition(cur, odfPts, dts, 0, lines - 1, true);
    cur += m_pgs->composeEnd(cur, odfPts, odfPts);
    out.insert(out.end(), buf.data(), cur);
    m_shown = true;
    m_heldEnd = endTime;
    m_lastPts = pts;
    return true;
}

void BitmapToPgs::finish(std::vector<uint8_t>& out)
{
    if (m_shown && m_heldEnd >= 0)
        addClear(clearTime(m_heldEnd), out);
    m_heldEnd = -1;
}

void BitmapSubDecoder::setUp(const int width, const int height, const double videoFps, const double guessedFps)
{
    double fps = nearestPgsFrameRate(videoFps);
    if (fps == 0)
    {
        fps = guessedFps;
        m_rateGuessed = true;
    }
    m_pgs.setCanvas(static_cast<uint16_t>(width), static_cast<uint16_t>(height), fps);
}

// ------------ DVD subpictures ---------------

VobSubDecoder::VobSubDecoder(const uint8_t* idx, const int idxSize, const double videoFps)
{
    // The .idx text: "size: 720x576" and "palette: rrggbb, rrggbb, ..." are the lines that matter here.
    int width = 720;
    int height = 576;
    bool haveSize = false;
    std::istringstream lines(std::string(reinterpret_cast<const char*>(idx), idx ? static_cast<size_t>(idxSize) : 0));
    std::string line;
    while (std::getline(lines, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("size:", 0) == 0)
        {
            int w = 0, h = 0;
            if (sscanf(line.c_str() + 5, " %dx%d", &w, &h) == 2 && w > 0 && h > 0 && w <= 1920 && h <= 1080)
            {
                width = w;
                height = h;
                haveSize = true;
            }
        }
        else if (line.rfind("palette:", 0) == 0)
        {
            std::istringstream colours(line.substr(8));
            std::string colour;
            for (int i = 0; i < 16 && std::getline(colours, colour, ','); ++i)
                m_palette[i] = static_cast<uint32_t>(strtoul(colour.c_str(), nullptr, 16)) & 0xFFFFFF;
        }
    }
    if (!haveSize)
        LTRACE(LT_WARN, 2, "Warning: the DVD subtitle track gives no picture size; 720x576 is used.");
    // Without a video track in the file, the rate of the DVD standard for the picture height: 25 for 576 lines, 29.97
    // for the others.
    setUp(width, height, videoFps, height == 576 ? 25.0 : 30000.0 / 1001);
}

namespace
{
// The pixels of one field of a subpicture: run lengths in 4 bit steps (DVD-Video, subpicture unit).
class NibbleReader
{
   public:
    NibbleReader(const uint8_t* data, const int start, const int end) : m_data(data), m_pos(start * 2), m_end(end * 2)
    {
    }
    [[nodiscard]] bool atEnd() const { return m_pos >= m_end; }
    int nibble()
    {
        if (m_pos >= m_end)
            return 0;
        const int v = m_pos & 1 ? m_data[m_pos / 2] & 0x0F : m_data[m_pos / 2] >> 4;
        ++m_pos;
        return v;
    }
    // 1 to 4 nibbles: the run length in the upper bits, the colour index in the lowest 2. A length of 0 runs to
    // the end of the line.
    int code()
    {
        int v = nibble();
        if (v < 0x4)
        {
            v = v << 4 | nibble();
            if (v < 0x10)
            {
                v = v << 4 | nibble();
                if (v < 0x40)
                    v = v << 4 | nibble();
            }
        }
        return v;
    }
    void alignToByte() { m_pos = (m_pos + 1) & ~1; }

   private:
    const uint8_t* m_data;
    int m_pos;  // in nibbles
    int m_end;
};
}  // namespace

bool vobSubUnitForced(const uint8_t* spu, const size_t size)
{
    if (spu == nullptr || size < 4)
        return false;
    const size_t unitSize = (std::min)(static_cast<size_t>(loadBE16(spu)), size);
    size_t pos = loadBE16(spu + 2);
    if (pos < 4)
        return false;
    // the control sequences, as VobSubDecoder::decode reads them: a date, the place of the next one, and commands
    // until 0xFF
    for (int sequences = 0; sequences < 64 && pos + 4 <= unitSize; ++sequences)
    {
        const size_t next = loadBE16(spu + pos + 2);
        size_t p = pos + 4;
        bool end = false;
        while (!end && p < unitSize)
        {
            switch (spu[p++])
            {
            case 0x00:  // forced start of display
                return true;
            case 0x01:  // start of display
            case 0x02:  // stop of display
                break;
            case 0x03:  // the palette entries
            case 0x04:  // the opacities
                p += 2;
                break;
            case 0x05:  // the area
                p += 6;
                break;
            case 0x06:  // where the lines of the two fields start
                p += 4;
                break;
            case 0x07:  // colour and contrast changes: its size word counts itself
                if (p + 2 > unitSize || loadBE16(spu + p) < 2)
                    return false;
                p += loadBE16(spu + p);
                break;
            default:  // 0xFF ends the sequence, and an unknown command cannot be stepped over
                end = true;
            }
        }
        if (next <= pos)
            break;  // the last sequence points at itself
        pos = next;
    }
    return false;
}

void VobSubForcedTrack::push(Unit unit, std::vector<Unit>& out)
{
    if (m_givenUp)
        return;
    if (!vobSubUnitForced(unit.data.data(), unit.data.size()))
    {
        if (!m_otherSeen)
        {
            m_otherSeen = true;
            for (Unit& held : m_held) out.push_back(std::move(held));
            m_held.clear();
            m_heldBytes = 0;
        }
        return;
    }
    if (m_otherSeen)
    {
        out.push_back(std::move(unit));
        return;
    }
    m_heldBytes += unit.data.size() + unit.additions.size();
    if (m_heldBytes > MAX_HELD_BYTES)
    {
        m_givenUp = true;
        m_held.clear();
        return;
    }
    m_held.push_back(std::move(unit));
}

void VobSubDecoder::decode(const uint8_t* spu, const int size, const int64_t pts, const int64_t duration,
                           std::vector<uint8_t>& out)
{
    const auto bad = [this]()
    {
        if (!m_warned)
            LTRACE(LT_WARN, 2, "Warning: a damaged DVD subtitle picture was left out.");
        m_warned = true;
    };
    if (size < 4)
        return bad();
    const int unitSize = (std::min)(static_cast<int>(loadBE16(spu)), size);
    const int firstSequence = loadBE16(spu + 2);
    if (firstSequence < 4 || firstSequence + 4 > unitSize)
        return bad();

    // The control sequences: each starts after a delay from the unit's time, in units of 1024 ticks of 90 kHz, and
    // holds commands until 0xFF.
    int startDate = -1, stopDate = -1;
    bool forced = false;
    int colour[4] = {0, 1, 2, 3};
    int alpha[4] = {0, 15, 15, 15};
    int x1 = 0, x2 = -1, y1 = 0, y2 = -1;
    int fieldStart[2] = {0, 0};
    // ** COLOURS CHANGED BY AREA (CHG_COLCON). ** A unit can set other colours and opacities for parts of its lines,
    // and change them from one control sequence to the next, as a fade in and out does: its own colours are then often
    // fully transparent, and such a picture was left out as empty without a word. It is drawn now in the colours of
    // the change that shows it most opaque, as it looks between its fade in and its fade out; PGS cannot fade it so.
    struct ColconPart
    {
        int column;  // from here to the next part, on the lines of its range
        int colour[4];
        int alpha[4];
    };
    struct ColconLines
    {
        int first, last;
        std::vector<ColconPart> parts;
    };
    std::vector<ColconLines> colcon;
    int colconOpacity = -1;  // of the change kept: the opacities of all its parts added up
    int pos = firstSequence;
    for (int sequences = 0; sequences < 64 && pos + 4 <= unitSize; ++sequences)
    {
        const int date = loadBE16(spu + pos);
        const int next = loadBE16(spu + pos + 2);
        int p = pos + 4;
        bool end = false;
        while (!end && p < unitSize)
        {
            switch (spu[p++])
            {
            case 0x00:  // forced start of display
                forced = true;
                [[fallthrough]];
            case 0x01:  // start of display
                if (startDate < 0)
                    startDate = date;
                break;
            case 0x02:  // stop of display
                if (stopDate < 0)
                    stopDate = date;
                break;
            case 0x03:  // the palette entry of each of the 4 pixel values, the last one first
                if (p + 2 > unitSize)
                    return bad();
                colour[3] = spu[p] >> 4;
                colour[2] = spu[p] & 0x0F;
                colour[1] = spu[p + 1] >> 4;
                colour[0] = spu[p + 1] & 0x0F;
                p += 2;
                break;
            case 0x04:  // the opacity of each, 0 to 15, in the same order
                if (p + 2 > unitSize)
                    return bad();
                alpha[3] = spu[p] >> 4;
                alpha[2] = spu[p] & 0x0F;
                alpha[1] = spu[p + 1] >> 4;
                alpha[0] = spu[p + 1] & 0x0F;
                p += 2;
                break;
            case 0x05:  // the area: first and last column, first and last line, 12 bits each
                if (p + 6 > unitSize)
                    return bad();
                x1 = spu[p] << 4 | spu[p + 1] >> 4;
                x2 = (spu[p + 1] & 0x0F) << 8 | spu[p + 2];
                y1 = spu[p + 3] << 4 | spu[p + 4] >> 4;
                y2 = (spu[p + 4] & 0x0F) << 8 | spu[p + 5];
                p += 6;
                break;
            case 0x06:  // where the lines of the top and of the bottom field start
                if (p + 4 > unitSize)
                    return bad();
                fieldStart[0] = loadBE16(spu + p);
                fieldStart[1] = loadBE16(spu + p + 2);
                p += 4;
                break;
            case 0x07:  // colour and contrast changes within the area: its size word counts itself
            {
                if (p + 2 > unitSize || loadBE16(spu + p) < 2)
                {
                    end = true;
                    break;
                }
                const int stop = (std::min)(p + loadBE16(spu + p), unitSize);
                // line ranges of 4 bytes (first line, number of parts, last line, 12 + 4 + 12 bits after 4 zero bits),
                // each followed by its parts of 6 bytes (column, the 4 colours, the 4 opacities); 0x0FFFFFFF ends them
                std::vector<ColconLines> changes;
                int q = p + 2;
                while (q + 4 <= stop && (static_cast<uint32_t>(spu[q]) << 24 | spu[q + 1] << 16 | spu[q + 2] << 8 |
                                         spu[q + 3]) != 0x0FFFFFFFu)
                {
                    ColconLines lines;
                    lines.first = (spu[q] & 0x0F) << 8 | spu[q + 1];
                    const int count = spu[q + 2] >> 4;
                    lines.last = (spu[q + 2] & 0x0F) << 8 | spu[q + 3];
                    q += 4;
                    for (int i = 0; i < count && q + 6 <= stop; ++i, q += 6)
                    {
                        ColconPart part{};
                        part.column = (spu[q] & 0x0F) << 8 | spu[q + 1];
                        part.colour[3] = spu[q + 2] >> 4;
                        part.colour[2] = spu[q + 2] & 0x0F;
                        part.colour[1] = spu[q + 3] >> 4;
                        part.colour[0] = spu[q + 3] & 0x0F;
                        part.alpha[3] = spu[q + 4] >> 4;
                        part.alpha[2] = spu[q + 4] & 0x0F;
                        part.alpha[1] = spu[q + 5] >> 4;
                        part.alpha[0] = spu[q + 5] & 0x0F;
                        lines.parts.push_back(part);
                    }
                    if (!lines.parts.empty())
                        changes.push_back(std::move(lines));
                }
                int opacity = 0;
                for (const ColconLines& lines : changes)
                    for (const ColconPart& part : lines.parts)
                        for (const int a : part.alpha) opacity += a;
                if (!changes.empty() && opacity > colconOpacity)
                {
                    colcon = std::move(changes);
                    colconOpacity = opacity;
                }
                p = stop;
                break;
            }
            default:  // 0xFF ends the sequence, and an unknown command cannot be stepped over
                end = true;
            }
        }
        if (next <= pos)
            break;  // the last sequence points to itself
        pos = next;
    }

    const auto toInternal = [](const int date)
    { return static_cast<int64_t>(date) * 1024 * INTERNAL_PTS_FREQ / 90000; };
    const int64_t showTime = pts + (startDate > 0 ? toInternal(startDate) : 0);
    int64_t endTime = -1;
    if (stopDate > (std::max)(startDate, 0))
        endTime = pts + toInternal(stopDate);
    else if (duration > 0)
        endTime = pts + duration;

    // A unit that only stops the display has nothing to draw, and its empty picture ends what is shown.
    m_pgs.clearCanvas();
    if (startDate >= 0 && x2 >= x1 && y2 >= y1 && fieldStart[0] >= 4 && fieldStart[1] >= 4)
    {
        const int w = x2 - x1 + 1;
        const int h = y2 - y1 + 1;
        uint32_t argb[4];
        for (int i = 0; i < 4; ++i)
            argb[i] = alpha[i] == 0 ? 0 : static_cast<uint32_t>(alpha[i] * 17) << 24 | m_palette[colour[i]];
        const auto toArgb = [this](const int c, const int a)
        { return a == 0 ? 0u : static_cast<uint32_t>(a * 17) << 24 | m_palette[c & 0x0F]; };
        // ** THE COLOUR CHANGES ARE LOOKED UP BY LINE AND COLUMN, NOT SEARCHED FOR EACH PIXEL. ** Each pixel went
        // through every line range of the change and every part of it: a change of 64 KB has some 10,000 parts, and a
        // picture of 720x576 cost 4 billion steps for one unit. The answer is the same as before: the first line range
        // on the pixel's line that has a part at or left of its column, and of that range the last part, in the order
        // given, at or left of it. Each range's parts are now sorted by column once, with the part each column takes;
        // each line lists its ranges, with the leftmost column of each and of those before it; and each pixel takes
        // two binary searches.
        struct Sweep
        {
            std::vector<int> columns;              // the parts' columns, sorted
            std::vector<const ColconPart*> taken;  // the part a pixel at or right of that column takes
        };
        std::vector<Sweep> sweeps(colcon.size());
        for (size_t r = 0; r < colcon.size(); ++r)
        {
            const std::vector<ColconPart>& parts = colcon[r].parts;
            std::vector<size_t> order(parts.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::stable_sort(order.begin(), order.end(),
                             [&](const size_t a, const size_t b) { return parts[a].column < parts[b].column; });
            size_t last = 0;  // the latest part given of those at or left of the column
            for (const size_t i : order)
            {
                last = (std::max)(last, i);
                sweeps[r].columns.push_back(parts[i].column);
                sweeps[r].taken.push_back(&parts[last]);
            }
        }
        std::vector<size_t> lineRanges;  // the ranges on the line being drawn, in order
        std::vector<int> leftmost;       // the leftmost first column of each and the ones before it
        const auto prepareLine = [&](const int canvasY)
        {
            lineRanges.clear();
            leftmost.clear();
            for (size_t r = 0; r < colcon.size(); ++r)
                if (canvasY >= colcon[r].first && canvasY <= colcon[r].last)
                {
                    lineRanges.push_back(r);
                    const int first = sweeps[r].columns.front();
                    leftmost.push_back(leftmost.empty() ? first : (std::min)(leftmost.back(), first));
                }
        };
        // the colours of a pixel at a column of the line prepared: those of the part of a change that covers it
        const auto pixelAt = [&](const int value, const int canvasX)
        {
            const auto range = std::partition_point(leftmost.begin(), leftmost.end(),
                                                    [&](const int column) { return column > canvasX; });
            if (range == leftmost.end())
                return argb[value];
            const Sweep& sweep = sweeps[lineRanges[static_cast<size_t>(range - leftmost.begin())]];
            const auto at = std::upper_bound(sweep.columns.begin(), sweep.columns.end(), canvasX);
            const ColconPart* hit = sweep.taken[static_cast<size_t>(at - sweep.columns.begin()) - 1];
            return toArgb(hit->colour[value], hit->alpha[value]);
        };
        // The pixel data ends where the control sequences begin.
        NibbleReader field[2] = {NibbleReader(spu, fieldStart[0], firstSequence),
                                 NibbleReader(spu, fieldStart[1], firstSequence)};
        uint32_t* canvas = m_pgs.pixels();
        for (int y = 0; y < h; ++y)
        {
            NibbleReader& reader = field[y & 1];
            const int canvasY = y1 + y;
            if (!colcon.empty() && canvasY < m_pgs.height())
                prepareLine(canvasY);
            for (int x = 0; x < w && !reader.atEnd();)
            {
                const int code = reader.code();
                int run = code >> 2;
                if (run == 0 || run > w - x)
                    run = w - x;
                if (colcon.empty())
                {
                    const uint32_t pixel = argb[code & 3];
                    if (pixel && canvasY < m_pgs.height())
                        for (int i = 0; i < run; ++i)
                            if (x1 + x + i < m_pgs.width())
                                canvas[static_cast<size_t>(canvasY) * m_pgs.width() + x1 + x + i] = pixel;
                }
                else if (canvasY < m_pgs.height())
                    for (int i = 0; i < run; ++i)
                        if (x1 + x + i < m_pgs.width())
                            if (const uint32_t pixel = pixelAt(code & 3, x1 + x + i))
                                canvas[static_cast<size_t>(canvasY) * m_pgs.width() + x1 + x + i] = pixel;
                x += run;
            }
            reader.alignToByte();
        }
    }
    m_pgs.addPicture(showTime, endTime, forced, out);
}

// ------------ DVB subtitles ---------------

namespace
{
// The bits of a pixel code string, first bit first, never past the end of its field.
class FieldBits
{
   public:
    FieldBits(const uint8_t* data, const int len, const int pos) : m_data(data), m_bitEnd(len * 8), m_bit(pos * 8) {}
    [[nodiscard]] bool atEnd() const { return m_bit >= m_bitEnd; }
    int bits(const int n)
    {
        int v = 0;
        for (int i = 0; i < n; ++i, ++m_bit)
            v = v << 1 | (m_bit < m_bitEnd ? m_data[m_bit >> 3] >> (7 - (m_bit & 7)) & 1 : 0);
        return v;
    }
    [[nodiscard]] int bytePos() const { return (m_bit + 7) >> 3; }

   private:
    const uint8_t* m_data;
    int m_bitEnd;
    int m_bit;
};

uint32_t bgraFromYCrCbT(const int y, const int cr, const int cb, const int t)
{
    // Y = 0 is full transparency, and T counts from opaque (0) towards fully transparent.
    if (y == 0 || t >= 255)
        return 0;
    YUVQuad yuv;
    yuv.Y = static_cast<uint8_t>(y);
    yuv.Cr = static_cast<uint8_t>(cr);
    yuv.Cb = static_cast<uint8_t>(cb);
    yuv.alpha = static_cast<uint8_t>(255 - t);
    const RGBQUAD rgb = TextToPGSConverter::YUVAToRGBA(yuv);
    return static_cast<uint32_t>(rgb.rgbReserved) << 24 | static_cast<uint32_t>(rgb.rgbRed) << 16 |
           static_cast<uint32_t>(rgb.rgbGreen) << 8 | rgb.rgbBlue;
}

uint32_t bgra(const double r, const double g, const double b, const double transparency)
{
    if (transparency >= 1.0)
        return 0;
    const auto c = [](const double v) { return static_cast<uint32_t>(lround(v * 255)); };
    return c(1.0 - transparency) << 24 | c(r) << 16 | c(g) << 8 | c(b);
}

// Whether DVB subtitle segments begin at p that fill their lengths and end where the next one or the end marker
// begins, or with the data: the first three of them, as many as there are. The bytes it looks at are added to work.
// Whether what a DVB subtitle segment holds fills its length: the lists of a page composition (2 bytes, then 6 for
// each region), a region composition (10, then 6 for each object, 8 for one of characters) and a colour table (2, then
// 4 for each entry, 6 for one in full range) end with it; an object of pixels has at most one byte of stuffing after
// its two fields; the end of a display set holds nothing; a display definition holds at least its fields, as a later
// form may add some. Other segments, and objects not of pixels (not drawn here), as they are.
bool lengthFits(const int type, const uint8_t* s, const int len)
{
    int pos = 0;
    switch (type)
    {
    case 0x10:
        return len >= 2 && (len - 2) % 6 == 0;
    case 0x11:
        for (pos = 10; pos < len && len - pos >= 6;) pos += s[pos + 2] >> 6 == 1 || s[pos + 2] >> 6 == 2 ? 8 : 6;
        return pos == len;
    case 0x12:
        for (pos = 2; pos < len && len - pos >= 2;) pos += s[pos + 1] & 1 ? 6 : 4;
        return pos == len;
    case 0x13:
        if (len < 3)
            return false;
        if ((s[2] >> 2 & 3) != 0)
            return true;
        return len >= 7 && static_cast<unsigned>(len - 7 - loadBE16(s + 3) - loadBE16(s + 5)) <= 1;
    case 0x14:
        return len >= (len >= 1 && s[0] & 0x08 ? 13 : 5);
    case 0x80:
        return len == 0;
    default:
        return true;
    }
}

bool segmentsFollow(const uint8_t* p, const uint8_t* end, size_t& work)
{
    for (int i = 0; i < 3; ++i)
    {
        if (end - p < 6 || p[0] != 0x0F)
            return false;
        const int len = loadBE16(p + 4);
        if (len > end - (p + 6))
            return false;
        work += 6 + static_cast<size_t>(len);  // what lengthFits may walk
        if (!lengthFits(p[1], p + 6, len))
            return false;
        p += 6 + len;
        if (p == end || *p == 0xFF)
            return true;
        if (*p != 0x0F)
            return false;
    }
    return true;
}
}  // namespace

DvbSubDecoder::DvbSubDecoder(const uint8_t* priv, const int privSize, const double videoFps) : m_videoFps(videoFps)
{
    // composition_page_id, ancillary_page_id, subtitling_type (Matroska codec mapping, S_DVBSUB)
    if (priv && privSize >= 4)
    {
        m_compositionPage = loadBE16(priv);
        m_ancillaryPage = loadBE16(priv + 2);
    }
}

// The colour table family, at its default contents (EN 300 743, clause 10) until a CLUT definition changes them.
DvbSubDecoder::Clut& DvbSubDecoder::clut(const uint8_t id)
{
    const auto found = m_cluts.find(id);
    if (found != m_cluts.end())
        return found->second;
    Clut& c = m_cluts[id];
    // 4 entries: transparent, white, black, grey
    c.entries2[0] = 0;
    c.entries2[1] = bgra(1, 1, 1, 0);
    c.entries2[2] = bgra(0, 0, 0, 0);
    c.entries2[3] = bgra(0.5, 0.5, 0.5, 0);
    // 16 entries, bits b1..b4 from the most significant
    for (int i = 0; i < 16; ++i)
    {
        const int b1 = i >> 3 & 1, b2 = i >> 2 & 1, b3 = i >> 1 & 1, b4 = i & 1;
        if (b1 == 0)
            c.entries4[i] = i == 0 ? 0 : bgra(b4, b3, b2, 0);
        else
            c.entries4[i] = bgra(0.5 * b4, 0.5 * b3, 0.5 * b2, 0);
    }
    // 256 entries, bits b1..b8 from the most significant
    for (int i = 0; i < 256; ++i)
    {
        const int b1 = i >> 7 & 1, b2 = i >> 6 & 1, b3 = i >> 5 & 1, b4 = i >> 4 & 1;
        const int b5 = i >> 3 & 1, b6 = i >> 2 & 1, b7 = i >> 1 & 1, b8 = i & 1;
        uint32_t v;
        if (b1 == 0 && b5 == 0)
        {
            if (b2 == 0 && b3 == 0 && b4 == 0)
                v = b6 == 0 && b7 == 0 && b8 == 0 ? 0 : bgra(b8, b7, b6, 0.75);
            else
                v = bgra(b8 / 3.0 + b4 * 2 / 3.0, b7 / 3.0 + b3 * 2 / 3.0, b6 / 3.0 + b2 * 2 / 3.0, 0);
        }
        else if (b1 == 0)
            v = bgra(b8 / 3.0 + b4 * 2 / 3.0, b7 / 3.0 + b3 * 2 / 3.0, b6 / 3.0 + b2 * 2 / 3.0, 0.5);
        else if (b5 == 0)
            v = bgra(b8 / 6.0 + b4 / 3.0 + 0.5, b7 / 6.0 + b3 / 3.0 + 0.5, b6 / 6.0 + b2 / 3.0 + 0.5, 0);
        else
            v = bgra(b8 / 6.0 + b4 / 3.0, b7 / 6.0 + b3 / 3.0, b6 / 6.0 + b2 / 3.0, 0);
        c.entries8[i] = v;
    }
    return c;
}

// ** A DISPLAY SET DRAWS NO MORE THAN ALL REGIONS MAY HOLD. ** The limits on the regions, their objects and the page
// bound each segment, but not a display set: one object segment of 64 KB read its whole data again at each of 65,536
// places in 256 small regions, minutes for one segment even where no pixel was written, a region composition of 16
// bytes filled its whole region again, and a transport stream puts no limit on the segments of one display set. The
// drawing of a display set, every pixel a region allocates or fills, every bit of object data read at a place, every
// pixel an object writes and every pixel copied onto the picture, is now held to 4096x4096 units together; the drawing
// past that is left out, said once. The display sets of subtitles need less than a tenth of that.
bool DvbSubDecoder::spend(const size_t units)
{
    if (units <= MAX_REGION_PIXELS - m_work)
    {
        m_work += units;
        return true;
    }
    m_work = MAX_REGION_PIXELS;
    if (!m_warnedWork)
        LTRACE(LT_WARN, 2,
               "Warning: a DVB subtitle display set needs more drawing than 4096x4096 pixels; the drawing past that "
               "is left out.");
    m_warnedWork = true;
    return false;
}

void DvbSubDecoder::displayDefinition(const uint8_t* seg, const int len)
{
    if (len < 5)
        return;
    const bool window = seg[0] >> 3 & 1;
    int width = loadBE16(seg + 1) + 1;
    int height = loadBE16(seg + 3) + 1;
    int windowX = 0, windowY = 0;
    if (window && len >= 13)
    {
        windowX = loadBE16(seg + 5);
        windowY = loadBE16(seg + 9);
        // ** A DISPLAY LARGER THAN 1920x1080 IS DRAWN IN ITS WINDOW. ** The display of a UHD service may be 3840x2160
        // with the subtitles in a window of at most 1920x1080, and its regions are placed in that window. Such a
        // display was left out, the subtitles were drawn at 720x576, where the regions near the foot of the window lay
        // outside the picture, and nothing was shown. The window is now the picture they are drawn in.
        const int windowWidth = loadBE16(seg + 7) - windowX + 1;
        const int windowHeight = loadBE16(seg + 11) - windowY + 1;
        if ((width > 1920 || height > 1080) && windowWidth > 0 && windowHeight > 0 && windowWidth <= 1920 &&
            windowHeight <= 1080)
        {
            width = windowWidth;
            height = windowHeight;
            windowX = windowY = 0;
        }
    }
    // A display larger than that without such a window was left out without a word, and the warning that the size
    // changes said later that "the first size" was kept, which was the 720x576 of a stream without a display
    // definition. Both now name the size the subtitles are drawn at.
    if (width > 1920 || height > 1080)
    {
        if (!m_warnedLarge)
            LTRACE(LT_WARN, 2,
                   "Warning: a DVB subtitle display of " << width << "x" << height
                                                         << " has no window of at most 1920x1080 to draw in; its "
                                                            "subtitles are drawn at "
                                                         << m_displayWidth << "x" << m_displayHeight << ".");
        m_warnedLarge = true;
        return;
    }
    if (m_canvasSet && (width != m_displayWidth || height != m_displayHeight))
    {
        if (!m_warnedSize)
            LTRACE(LT_WARN, 2,
                   "Warning: the DVB subtitle display size changes to "
                       << width << "x" << height << "; the size it began with, " << m_displayWidth << "x"
                       << m_displayHeight << ", is kept.");
        m_warnedSize = true;
        return;
    }
    m_displayWidth = width;
    m_displayHeight = height;
    m_windowX = windowX;
    m_windowY = windowY;
}

void DvbSubDecoder::pageComposition(const uint8_t* seg, const int len)
{
    if (len < 2)
        return;
    m_pageTimeOut = seg[0];
    // A mode change starts a new epoch: what the regions and colour tables held before goes.
    if ((seg[1] >> 2 & 3) == 2)
    {
        m_regions.clear();
        m_cluts.clear();
    }
    m_page.clear();
    // ** A REGION IS PLACED ON THE PAGE ONCE. ** A page names the regions it shows, each with its place, but a page
    // composition of 64 KB could name one region 10,900 times, and the region was drawn on the canvas as often for
    // every display set. A region named again on the same page is now left at its first place, said once.
    bool placed[256] = {};
    for (int p = 2; p + 6 <= len; p += 6)
    {
        if (placed[seg[p]])
        {
            if (!m_warnedPlaced)
                LTRACE(LT_WARN, 2,
                       "Warning: a DVB subtitle page places one region more than once; it is shown at its first "
                       "place only.");
            m_warnedPlaced = true;
            continue;
        }
        placed[seg[p]] = true;
        m_page.push_back({seg[p], loadBE16(seg + p + 2), loadBE16(seg + p + 4)});
    }
}

void DvbSubDecoder::regionComposition(const uint8_t* seg, const int len)
{
    if (len < 10)
        return;
    Region& region = m_regions[seg[0]];
    const bool fill = seg[1] >> 3 & 1;
    const int width = loadBE16(seg + 2);
    const int height = loadBE16(seg + 4);
    const int depthCode = seg[6] >> 2 & 7;
    const int depth = depthCode == 1 ? 2 : depthCode == 2 ? 4 : depthCode == 3 ? 8 : 0;
    region.clutId = seg[7];
    const uint8_t background = depth == 8 ? seg[8] : depth == 4 ? seg[9] >> 4 : seg[9] >> 2 & 3;
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096 || depth == 0)
    {
        region.width = region.height = 0;
        region.pixels = std::vector<uint8_t>();
        return;
    }
    if (width != region.width || height != region.height || depth != region.depth)
    {
        // ** THE REGIONS TOGETHER HOLD NO MORE PIXELS THAN ONE REGION MAY. ** One region is limited to 4096x4096,
        // but there are 256 region ids: 256 region compositions of 16 bytes each in one display set took 4.3 GB. All
        // regions of an epoch together are now held to 4096x4096 pixels, eight times the largest display (1920x1080);
        // a region past that is left out, said once. The memory a region gave up is given back, so that a region
        // made small again does not keep it.
        size_t others = 0;
        for (const auto& [id, r] : m_regions)
            if (&r != &region)
                others += r.pixels.capacity();
        if (others + static_cast<size_t>(width) * height > MAX_REGION_PIXELS)
        {
            if (!m_warnedRegions)
                LTRACE(LT_WARN, 2,
                       "Warning: the DVB subtitle regions together have more than 4096x4096 pixels; a region past "
                       "that is left out.");
            m_warnedRegions = true;
            region.width = region.height = 0;
            region.pixels = std::vector<uint8_t>();
            return;
        }
        if (!spend(static_cast<size_t>(width) * height))
        {
            region.width = region.height = 0;
            region.pixels = std::vector<uint8_t>();
            return;
        }
        region.width = width;
        region.height = height;
        region.depth = depth;
        region.pixels = std::vector<uint8_t>(static_cast<size_t>(width) * height, fill ? background : 0);
    }
    else if (fill && spend(region.pixels.size()))
        std::fill(region.pixels.begin(), region.pixels.end(), background);
    region.objects.clear();
    // ** A REGION PLACES AT MOST 256 OBJECTS. ** A region composition of 64 KB could place 10,900 objects, and an
    // object is drawn once for each place, in every region: one object filling a region of 4096x4096 was drawn 10,900
    // times, 180 billion pixels for 130 KB. A region usually holds a line or two of text, an object each; the places
    // after the 256th are now left out, said once.
    for (int p = 10; p + 6 <= len;)
    {
        const int type = seg[p + 2] >> 6;
        const int provider = seg[p + 2] >> 4 & 3;
        if (type == 0 && provider == 0 && region.objects.size() >= MAX_REGION_OBJECTS)
        {
            if (!m_warnedObjects)
                LTRACE(LT_WARN, 2,
                       "Warning: a DVB subtitle region places more than " << MAX_REGION_OBJECTS
                                                                          << " objects; the ones after are left out.");
            m_warnedObjects = true;
        }
        else if (type == 0 && provider == 0)  // a bitmap carried in the stream
            region.objects.push_back(
                {loadBE16(seg + p), (seg[p + 2] & 0x0F) << 8 | seg[p + 3], (seg[p + 4] & 0x0F) << 8 | seg[p + 5]});
        p += type == 1 || type == 2 ? 8 : 6;
    }
}

void DvbSubDecoder::clutDefinition(const uint8_t* seg, const int len)
{
    if (len < 2)
        return;
    Clut& c = clut(seg[0]);
    for (int p = 2; p + 4 <= len;)
    {
        const int entry = seg[p];
        const int flags = seg[p + 1];
        int y, cr, cb, t;
        if (flags & 1)  // full range
        {
            if (p + 6 > len)
                break;
            y = seg[p + 2];
            cr = seg[p + 3];
            cb = seg[p + 4];
            t = seg[p + 5];
            p += 6;
        }
        else  // the most significant bits only: 6 of Y, 4 of Cr and of Cb, 2 of T
        {
            y = seg[p + 2] >> 2 << 2;
            cr = ((seg[p + 2] & 3) << 2 | seg[p + 3] >> 6) << 4;
            cb = (seg[p + 3] >> 2 & 0x0F) << 4;
            t = (seg[p + 3] & 3) << 6;
            p += 4;
        }
        const uint32_t colour = bgraFromYCrCbT(y, cr, cb, t);
        if (flags & 0x80 && entry < 4)
            c.entries2[entry] = colour;
        if (flags & 0x40 && entry < 16)
            c.entries4[entry] = colour;
        if (flags & 0x20)
            c.entries8[entry] = colour;
    }
}

// One field of an object, its pixel code strings, into the region from line y on, every second line; with no region,
// only read. Each line ended is added to lines: where in the data it ends, and its width. True where the field reads
// whole: every code string ended by its end code and the data ended by the end of a line.
bool DvbSubDecoder::drawField(Region* region, const uint8_t* data, const int len, const int x0, int y,
                              const bool nonModifying, std::vector<std::pair<int, int>>* lines)
{
    uint8_t map2to4[4] = {0x0, 0x7, 0x8, 0xF};
    uint8_t map2to8[4] = {0x00, 0x77, 0x88, 0xFF};
    uint8_t map4to8[16];
    for (int i = 0; i < 16; ++i) map4to8[i] = static_cast<uint8_t>(i * 0x11);
    int x = x0;
    // A pixel code of codeBits bits as an entry of the region's table: the map tables to more bits, the reductions of
    // clause 9 to fewer.
    const auto put = [&](const int run, const int code, const int codeBits)
    {
        if (!region)
        {
            x += run;
            return;
        }
        int entry = code;
        if (region->depth == 2)
        {
            if (codeBits == 4)
                entry = (code >> 3) << 1 | ((code & 7) != 0);
            else if (codeBits == 8)
                entry = (code >> 7) << 1 | ((code & 0x70) != 0);
        }
        else if (region->depth == 4)
        {
            if (codeBits == 2)
                entry = map2to4[code];
            else if (codeBits == 8)
                entry = code >> 4;
        }
        else if (codeBits == 2)
            entry = map2to8[code];
        else if (codeBits == 4)
            entry = map4to8[code];
        if (!(nonModifying && entry == 1) && y >= 0 && y < region->height)
        {
            const int from = (std::max)(0, -x);
            const int to = (std::min)(run, region->width - x);
            if (from < to && spend(static_cast<size_t>(to - from)))
                for (int i = from; i < to; ++i)
                    region->pixels[static_cast<size_t>(y) * region->width + x + i] = static_cast<uint8_t>(entry);
        }
        x += run;
    };
    int pos = 0;
    bool whole = true;    // every code string so far ended by its end code
    bool atLine = false;  // the data read so far ends with the end of a line
    while (pos < len)
    {
        const int type = data[pos++];
        atLine = false;
        if (type == 0x10 || type == 0x11 || type == 0x12)
        {
            FieldBits b(data, len, pos);
            bool ended = false;
            if (type == 0x10)
            {
                while (!b.atEnd())
                {
                    if (const int c = b.bits(2))
                        put(1, c, 2);
                    else if (b.bits(1))
                    {
                        const int run = b.bits(3) + 3;
                        put(run, b.bits(2), 2);
                    }
                    else if (b.bits(1))
                        put(1, 0, 2);
                    else
                    {
                        const int s = b.bits(2);
                        if (s == 0)
                        {
                            ended = true;
                            break;
                        }
                        if (s == 1)
                            put(2, 0, 2);
                        else
                        {
                            const int run = s == 2 ? b.bits(4) + 12 : b.bits(8) + 29;
                            put(run, b.bits(2), 2);
                        }
                    }
                }
            }
            else if (type == 0x11)
            {
                while (!b.atEnd())
                {
                    if (const int c = b.bits(4))
                        put(1, c, 4);
                    else if (!b.bits(1))
                    {
                        const int n = b.bits(3);
                        if (n == 0)
                        {
                            ended = true;
                            break;
                        }
                        put(n + 2, 0, 4);
                    }
                    else if (!b.bits(1))
                    {
                        const int run = b.bits(2) + 4;
                        put(run, b.bits(4), 4);
                    }
                    else
                    {
                        const int s = b.bits(2);
                        if (s < 2)
                            put(s + 1, 0, 4);
                        else
                        {
                            const int run = s == 2 ? b.bits(4) + 9 : b.bits(8) + 25;
                            put(run, b.bits(4), 4);
                        }
                    }
                }
            }
            else
            {
                while (!b.atEnd())
                {
                    if (const int c = b.bits(8))
                        put(1, c, 8);
                    else if (!b.bits(1))
                    {
                        const int n = b.bits(7);
                        if (n == 0)
                        {
                            ended = true;
                            break;
                        }
                        put(n, 0, 8);
                    }
                    else
                    {
                        const int run = b.bits(7);
                        put(run, b.bits(8), 8);
                    }
                }
            }
            pos = b.bytePos();
            whole = whole && ended;
        }
        else if (type == 0x20 && pos + 2 <= len)
        {
            for (int i = 0; i < 4; ++i) map2to4[i] = static_cast<uint8_t>(data[pos + i / 2] >> (i % 2 ? 0 : 4) & 0x0F);
            pos += 2;
        }
        else if (type == 0x21 && pos + 4 <= len)
        {
            memcpy(map2to8, data + pos, 4);
            pos += 4;
        }
        else if (type == 0x22 && pos + 16 <= len)
        {
            memcpy(map4to8, data + pos, 16);
            pos += 16;
        }
        else if (type == 0xF0)  // the end of a line
        {
            if (lines)
                lines->emplace_back(pos, x - x0);
            atLine = true;
            x = x0;
            y += 2;
        }
        else
        {
            whole = false;
            break;  // unknown, or cut short
        }
    }
    return whole && atLine && pos == len;
}

void DvbSubDecoder::objectData(const uint8_t* seg, const int len, const int cut, const int shift)
{
    if (len < 3)
        return;
    const uint16_t id = loadBE16(seg);
    const int method = seg[2] >> 2 & 3;
    const bool nonModifying = seg[2] >> 1 & 1;
    if (method != 0)
    {
        // 1: characters from a table the standard does not define; 2: zlib compressed progressive pictures
        if (!m_warnedMethod)
            LTRACE(LT_WARN, 2,
                   "Warning: DVB subtitle objects coded " << (method == 1 ? "as characters" : "progressively")
                                                          << " cannot be read and were left out.");
        m_warnedMethod = true;
        return;
    }
    if (len < 7)
        return;
    if (cut >= 7)
    {
        lostObjectData(seg, len, cut, shift);
        return;
    }
    const int topLength = loadBE16(seg + 3);
    const int bottomLength = loadBE16(seg + 5);
    if (7 + topLength + bottomLength > len)
    {
        if (!m_warnedDamage)
            LTRACE(LT_WARN, 2, "Warning: a damaged DVB subtitle object was left out.");
        m_warnedDamage = true;
        return;
    }
    const uint8_t* top = seg + 7;
    // A bottom field without data of its own repeats the top field.
    const uint8_t* bottom = bottomLength ? top + topLength : top;
    const int bottomLen = bottomLength ? bottomLength : topLength;
    size_t places = 0;
    for (const auto& [regionId, region] : m_regions) places += region.objects.size();
    if (!spend(places))
        return;
    for (auto& [regionId, region] : m_regions)
        for (const RegionObject& object : region.objects)
            if (object.id == id && !region.pixels.empty())
            {
                // each place reads all of the object's data again, whether it writes a pixel or not
                if (!spend(8 * (static_cast<size_t>(topLength) + bottomLen)))
                    return;
                drawField(&region, top, topLength, object.x, object.y, nonModifying);
                drawField(&region, bottom, bottomLen, object.x, object.y + 1, nonModifying);
            }
}

// ** AN OBJECT THAT LOST DATA SHOWS THE LINES THAT CAME WHOLE. ** An object whose data lost bytes on the way was drawn
// as it came: after the loss the lines of the top field were read from the bytes that followed, text from further down
// or runs of colour, and the bottom field from a place shifted by what was lost, mostly wrong; the region kept it for
// the display sets after. With the place of the loss known, the object now keeps the lines of each field that came
// whole before it, the other field where it came whole (all of the top field for a loss in the bottom field; for a
// loss inside the top field, the bottom field at its place less the bytes lost, where it reads whole), and fills the
// lines still missing from the line next to each in the other field. cut: where in the segment the bytes are missing;
// shift: how many, where the next segment shows it, else -1.
void DvbSubDecoder::lostObjectData(const uint8_t* seg, const int len, const int cut, const int shift)
{
    const uint16_t id = loadBE16(seg);
    const bool nonModifying = seg[2] >> 1 & 1;
    const int topLength = loadBE16(seg + 3);
    const int bottomLength = loadBE16(seg + 5);
    const uint8_t* top = seg + 7;
    using Lines = std::vector<std::pair<int, int>>;  // where each whole line ends in its field, and its width
    Lines topLines, bottomLines;
    const uint8_t* bottom = nullptr;
    int topUse = 0, bottomUse = 0;
    bool fillTop = false;  // the top lines still missing come from the bottom field, else the other way round
    if (cut >= 7 + topLength && bottomLength)
    {
        // in the bottom field: all of the top field, and the bottom lines before the loss
        drawField(nullptr, top, topLength, 0, 0, nonModifying, &topLines);
        topUse = topLength;
        bottom = top + topLength;
        drawField(nullptr, bottom, (std::min)((std::min)(cut, len), 7 + topLength + bottomLength) - 7 - topLength, 0, 0,
                  nonModifying, &bottomLines);
        bottomUse = bottomLines.empty() ? 0 : bottomLines.back().first;
    }
    else
    {
        // in the top field: its lines before the loss, and the bottom field where it came whole after it
        drawField(nullptr, top, (std::min)((std::min)(cut, len), 7 + topLength) - 7, 0, 0, nonModifying, &topLines);
        topUse = topLines.empty() ? 0 : topLines.back().first;
        if (!bottomLength)
        {
            bottom = top;  // a bottom field without data of its own repeats the top field, as far as it came
            bottomUse = topUse;
            bottomLines = topLines;
        }
        else if (shift > 0 && cut + shift <= 7 + topLength && 7 + topLength - shift + bottomLength <= len &&
                 drawField(nullptr, top + topLength - shift, bottomLength, 0, 0, nonModifying, &bottomLines))
        {
            bottom = top + topLength - shift;
            bottomUse = bottomLength;
            fillTop = true;
        }
        else
            bottomLines.clear();
    }
    if (!m_warnedLost)
        LTRACE(LT_WARN, 2,
               "Warning: a DVB subtitle object lost data on the way; the lines of it that came whole are shown.");
    m_warnedLost = true;
    size_t places = 0;
    for (const auto& [regionId, region] : m_regions) places += region.objects.size();
    if (!spend(places))
        return;
    for (auto& [regionId, region] : m_regions)
        for (const RegionObject& object : region.objects)
            if (object.id == id && !region.pixels.empty())
            {
                if (!spend(8 * (static_cast<size_t>(topUse) + bottomUse)))
                    return;
                drawField(&region, top, topUse, object.x, object.y, nonModifying);
                if (bottom)
                    drawField(&region, bottom, bottomUse, object.x, object.y + 1, nonModifying);
                // a missing line of one field as the line next to it of the other
                const Lines& from = fillTop ? bottomLines : topLines;
                const size_t first = fillTop ? topLines.size() : bottomLines.size();
                for (size_t i = first; i < from.size(); ++i)
                {
                    const int src = object.y + 2 * static_cast<int>(i) + (fillTop ? 1 : 0);
                    const int dst = fillTop ? src - 1 : src + 1;
                    const int x0 = (std::max)(0, object.x);
                    const int x1 = (std::min)(region.width, object.x + from[i].second);
                    if (src < 0 || dst < 0 || src >= region.height || dst >= region.height || x0 >= x1 ||
                        !spend(static_cast<size_t>(x1 - x0)))
                        continue;
                    memcpy(region.pixels.data() + static_cast<size_t>(dst) * region.width + x0,
                           region.pixels.data() + static_cast<size_t>(src) * region.width + x0,
                           static_cast<size_t>(x1 - x0));
                }
            }
}

// The page as it stands: its regions, each in the colours of its table, on the canvas.
void DvbSubDecoder::render()
{
    m_pgs.clearCanvas();
    uint32_t* canvas = m_pgs.pixels();
    const int canvasWidth = m_pgs.width();
    const int canvasHeight = m_pgs.height();
    for (const PageRegion& placed : m_page)
    {
        const auto found = m_regions.find(placed.id);
        if (found == m_regions.end() || found->second.pixels.empty())
            continue;
        const Region& region = found->second;
        const int top = m_windowY + placed.y;
        const int rows = (std::min)(region.height, canvasHeight - top) - (std::max)(0, -top);
        if (rows > 0 && !spend(static_cast<size_t>(rows) * region.width))
            break;
        const Clut& c = clut(region.clutId);
        const uint32_t* table = region.depth == 2 ? c.entries2 : region.depth == 4 ? c.entries4 : c.entries8;
        for (int y = 0; y < region.height; ++y)
        {
            const int cy = m_windowY + placed.y + y;
            if (cy < 0 || cy >= canvasHeight)
                continue;
            for (int x = 0; x < region.width; ++x)
            {
                const int cx = m_windowX + placed.x + x;
                if (cx >= 0 && cx < canvasWidth)
                    canvas[static_cast<size_t>(cy) * canvasWidth + cx] =
                        table[region.pixels[static_cast<size_t>(y) * region.width + x]];
            }
        }
    }
}

void DvbSubDecoder::decode(const uint8_t* data, const int size, const int64_t pts, const int64_t duration,
                           std::vector<uint8_t>& out)
{
    const uint8_t* p = data;
    const uint8_t* end = data + size;
    // The PES framing, the data identifier and the stream id, where a writer left them in.
    if (size >= 2 && p[0] == 0x20 && p[1] == 0x00 && (size == 2 || p[2] == 0x0F || p[2] == 0xFF))
        p += 2;
    bool page = false;
    m_work = 0;
    size_t work = 0;  // what the segments looked at ahead and the searches for the next segment cost
    const size_t workBudget = 8 * static_cast<size_t>(size) + 65536;
    const uint8_t* noneFrom = end;  // a search for the next segment from here on finds none
    const auto cutShort = [this]
    {
        if (!m_warnedDamage)
            LTRACE(LT_WARN, 2, "Warning: a damaged DVB subtitle display set was cut short.");
        m_warnedDamage = true;
    };
    while (end - p >= 6 && p[0] == 0x0F)
    {
        const int type = p[1];
        const int pageId = loadBE16(p + 2);
        const int len = loadBE16(p + 4);
        const uint8_t* seg = p + 6;
        // ** A SEGMENT ENDS WHERE THE NEXT ONE BEGINS. ** The segments of a display set follow one another by their
        // lengths, each followed by the sync byte of the next or by the end marker of the data. After a segment that
        // lost bytes, or whose length was damaged, the reader stood in the middle of the next ones: the rest of the
        // display set was read as something else or left out without a word, and as the regions keep what is drawn
        // into them, more than a second of subtitles came out wrong. A segment is now taken as damaged where what it
        // holds does not fill its length, or where its length ends on a byte that begins no segment: a byte 0x0F of
        // the data there begins the next segment only with a known type and the page being read, or with segments
        // after it that end right, as a real segment keeps its type and page even where its own length is damaged.
        // Reading then goes on at the next segment that ends right, with the two after it, said once. The damaged
        // segment holds what lies up to there where that fills it; else it is taken as before where it lies in the
        // data and fills its own length, or where no next segment is found, and is left out otherwise.
        const auto ofThisPage = [&](const uint8_t* q)
        {
            if (end - q < 6 || q[0] != 0x0F || !((q[1] >= 0x10 && q[1] <= 0x16) || q[1] == 0x80))
                return false;
            const int at = loadBE16(q + 2);
            return m_compositionPage < 0 || at == m_compositionPage || at == m_ancillaryPage;
        };
        // ** THE LOOKING AHEAD IS HELD TO A FEW TIMES THE DATA. ** In data made of nothing but damaged lengths, the
        // search for the next segment went over the rest of the data again for each damaged segment, and each place
        // that looked like a segment had its whole list walked: one display set of 64 KB took over a minute. A search
        // that found nothing is not made again from a later byte, which would find nothing either, and the bytes
        // looked at ahead in one display set are held to eight times its data; past that, segments are read as before.
        const bool careful = work <= workBudget;
        const auto resume = [&]() -> const uint8_t*
        {
            const uint8_t* next = p + 1;
            if (next >= noneFrom)
                return nullptr;
            while (end - next >= 6 && work <= workBudget && !(ofThisPage(next) && segmentsFollow(next, end, work)))
                ++next;
            if (end - next < 6 || work > workBudget)
            {
                noneFrom = p + 1;
                return nullptr;
            }
            if (!m_warnedSegment)
                LTRACE(LT_WARN, 2,
                       "Warning: the length of a DVB subtitle segment is damaged; reading goes on at the next "
                       "segment.");
            m_warnedSegment = true;
            return next;
        };
        const bool inData = len <= end - seg;
        if (careful && inData)
            work += len;
        const bool fits = inData && (!careful || lengthFits(type, seg, len));
        const uint8_t* after = inData ? seg + len : end;
        const bool endsRight =
            inData && (after == end || *after == 0xFF ||
                       (*after == 0x0F && (!careful || ofThisPage(after) || segmentsFollow(after, end, work))));
        int taken = len;
        const uint8_t* next = nullptr;
        bool stop = false;
        if (!fits || !endsRight)
        {
            next = careful ? resume() : nullptr;
            if (next && next >= seg && lengthFits(type, seg, static_cast<int>(next - seg)))
                taken = static_cast<int>(next - seg);
            else if (!inData || (next && !fits))
                taken = -1;
            stop = !next && !inData;
        }
        // an object segment that lost bytes on the way (setLosses): the bytes of it that came, up to the next segment.
        // Not where its header lost bytes (it is taken as before); how many were lost only where they were lost at one
        // place of it.
        int cut = -1, shift = -1;
        if (type == 0x13 && !m_losses.empty())
        {
            const int at = static_cast<int>(seg - data);
            const int present = static_cast<int>((next ? next : inData ? seg + len : end) - data);
            std::vector<int> places;  // packets lost one after the other leave one place
            for (const int lost : m_losses)
                if (lost >= at - 6 && (lost < present || (lost == present && !next && present == size)))
                    places.push_back(lost);
            std::sort(places.begin(), places.end());
            places.erase(std::unique(places.begin(), places.end()), places.end());
            if (!places.empty() && places.front() >= at + 7)
            {
                cut = places.front() - at;
                taken = present - at;
                if (places.size() == 1 && next && next - data < at + len)
                    shift = at + len - static_cast<int>(next - data);
            }
        }
        if (taken >= 0 && (m_compositionPage < 0 || pageId == m_compositionPage || pageId == m_ancillaryPage))
        {
            switch (type)
            {
            case 0x14:
                displayDefinition(seg, taken);
                break;
            case 0x10:
                pageComposition(seg, taken);
                page = true;
                break;
            case 0x11:
                regionComposition(seg, taken);
                break;
            case 0x12:
                clutDefinition(seg, taken);
                break;
            case 0x13:
                objectData(seg, taken, cut, shift);
                break;
            default:  // the end of the display set, and what this reader does not use
                break;
            }
        }
        if (stop)
        {
            cutShort();
            break;
        }
        p = next ? next : seg + len;
    }
    m_losses.clear();
    // the segments end at the end marker or at the end of the data; bytes that are neither are what is left of a
    // damaged display set
    if (p < end && *p != 0xFF)
        cutShort();
    if (!m_canvasSet)
    {
        // Without a display definition, 720x576 (EN 300 743, 7.2.1). Without a video track in the file, 29.97 for
        // 480 lines and 25 for any other size.
        setUp(m_displayWidth, m_displayHeight, m_videoFps, m_displayHeight == 480 ? 30000.0 / 1001 : 25.0);
        m_canvasSet = true;
    }
    // A new page instance is shown when the display set has a page composition. It ends after the block's duration,
    // or, for a block without one, after the page's time-out.
    if (!page)
        return;
    render();
    int64_t endTime = -1;
    if (duration > 0)
        endTime = pts + duration;
    else if (m_pageTimeOut > 0)
        endTime = pts + m_pageTimeOut * INTERNAL_PTS_FREQ;
    m_pgs.addPicture(pts, endTime, false, out);
}
