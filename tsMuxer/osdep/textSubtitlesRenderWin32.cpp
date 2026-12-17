// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "textSubtitlesRenderWin32.h"

#include <gdiplus.h>
#include <algorithm>
#include <cmath>

#include <fs/systemlog.h>

#include "../vodCoreException.h"
#include "../vod_common.h"
#include "types/types.h"

using namespace std;
using namespace Gdiplus;

namespace text_subtitles
{
#ifndef OLD_WIN32_RENDERER
class GdiPlusPriv
{
   public:
    GdiPlusPriv() { GdiplusStartup(&m_gdiplusToken, &m_gdiplusStartupInput, nullptr); }

    ~GdiPlusPriv() { GdiplusShutdown(m_gdiplusToken); }

    GdiplusStartupInput m_gdiplusStartupInput;
    ULONG_PTR m_gdiplusToken;
};
#endif

TextSubtitlesRenderWin32::TextSubtitlesRenderWin32() : m_hbmp(nullptr)
{
    m_hfont = nullptr;
#ifndef OLD_WIN32_RENDERER
    m_gdiPriv = new GdiPlusPriv();
#endif

    m_pbmpInfo = nullptr;
    m_hdcScreen = CreateDC(TEXT("DISPLAY"), nullptr, nullptr, nullptr);
    m_dc = CreateCompatibleDC(m_hdcScreen);
}

TextSubtitlesRenderWin32::~TextSubtitlesRenderWin32()
{
    delete[] m_pbmpInfo;
    if (m_hbmp)
        DeleteObject(m_hbmp);
    DeleteDC(m_dc);
    DeleteDC(m_hdcScreen);

#ifndef OLD_WIN32_RENDERER
    delete m_gdiPriv;
#endif
}

void TextSubtitlesRenderWin32::setRenderSize(const int width, const int height)
{
    delete[] m_pbmpInfo;
    m_width = width;
    m_height = height;
    m_pbmpInfo = reinterpret_cast<BITMAPINFO*>(new uint8_t[sizeof(BITMAPINFOHEADER) + 256 * sizeof(RGBQUAD)]);
    m_pbmpInfo->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    m_pbmpInfo->bmiHeader.biWidth = m_width;
    m_pbmpInfo->bmiHeader.biHeight = -m_height;
    m_pbmpInfo->bmiHeader.biPlanes = 1;
    m_pbmpInfo->bmiHeader.biBitCount = 32;
    m_pbmpInfo->bmiHeader.biCompression = BI_RGB;
    m_pbmpInfo->bmiHeader.biClrUsed = 256 * 256 * 256;
    m_hbmp = CreateDIBSection(m_dc, m_pbmpInfo, DIB_RGB_COLORS, reinterpret_cast<void**>(&m_pData), nullptr, 0);
    if (m_hbmp == nullptr)
        THROW(ERR_SOURCE, "Can't initialize graphic subsystem for render text subtitles")
    SelectObject(m_dc, m_hbmp);
    SetBkColor(m_dc, RGB(0, 0, 0));
    SetBkMode(m_dc, TRANSPARENT);
}

void TextSubtitlesRenderWin32::setFont(const Font& font)
{
    m_font = font;
#ifdef OLD_WIN32_RENDERER
    if (m_hfont)
        ::DeleteObject(m_hfont);
    m_hfont = CreateFont(font.m_size,                                        // height of font
                         0,                                                  // average character width
                         0,                                                  // angle of escapement
                         0,                                                  // base-line orientation angle
                         (font.m_opts & Font::BOLD) ? FW_BOLD : FW_REGULAR,  // font weight
                         font.m_opts & Font::ITALIC,                         // italic attribute option
                         font.m_opts & Font::UNDERLINE,                      // underline attribute option
                         font.m_opts & Font::STRIKE_OUT,                     // strikeout attribute option
                         font.m_charset,                                     // character set identifier
                         OUT_DEFAULT_PRECIS,                                 // output precision
                         CLIP_DEFAULT_PRECIS,                                // clipping precision
                         ANTIALIASED_QUALITY,  // DEFAULT_QUALITY,          // output quality
                         DEFAULT_PITCH,        // pitch and family
                         font.m_name.c_str()   // typeface name
    );
    if (m_hfont == 0)
        THROW(ERR_SOURCE, "Can't create font " << font.m_name.c_str());
    ::SelectObject(m_dc, m_hfont);
    ::SetTextColor(m_dc, font.m_color);
#endif
}

#ifndef OLD_WIN32_RENDERER
// GDI+ draws nothing with a family it does not have. A track line without font-name=, or naming a font that is not
// installed, gave a subtitle track without pictures, a warning that the font size was too large and "Mux successful":
// the FontFamily of such a name fails, AddString adds no path, and GetEmHeight gives 0, which the line spacing is
// divided by. Such a name is drawn with the system's sans serif font instead, and a warning names it once.
const wchar_t* TextSubtitlesRenderWin32::family()
{
    auto it = m_families.find(m_font.m_name);
    if (it == m_families.end())
    {
        std::vector<wchar_t> name = toWide(m_font.m_name);
        if (const FontFamily wanted(name.data()); m_font.m_name.empty() || wanted.GetLastStatus() != Ok)
        {
            WCHAR fallback[LF_FACESIZE] = {};
            FontFamily::GenericSansSerif()->GetFamilyName(fallback);
            name.assign(fallback, fallback + wcslen(fallback) + 1);
            LTRACE(
                LT_WARN, 2,
                "Warning: " << (m_font.m_name.empty() ? std::string("no font is named for the subtitles (font-name=)")
                                                      : "the font \"" + m_font.m_name + "\" is not installed")
                            << ", and the subtitles are drawn with " << toUtf8(fallback) << ".");
        }
        it = m_families.emplace(m_font.m_name, std::move(name)).first;
    }
    return it->second.data();
}
#endif

#ifndef OLD_WIN32_RENDERER
// ** A LINE TOO LONG FOR GDI+ IS LAID OUT IN PIECES. ** GraphicsPath::AddString fails for a line of about 32767 letters
// or more (GenericError, at any size) and leaves the path empty: such a line was measured 0 wide, so it counted as
// fitting the picture, and nothing of it was drawn, so it was left out. It is laid out in pieces of 8192 letters now,
// each where the one before ends (by its advance, measured with a bar after it, as getTextAdvance measures), so it is
// measured and drawn as on Linux and macOS. A line that GDI+ lays out in one piece is laid out as before.
static Status addText(GraphicsPath& path, const std::vector<wchar_t>& wide, const FontFamily* family, const int style,
                      const float size, const Point& origin, const StringFormat* format)
{
    const int length = static_cast<int>(wide.size()) - 1;  // without the closing 0
    const Status whole = path.AddString(wide.data(), length, family, style, size, origin, format);
    constexpr int piece = 8192;
    if (whole == Ok || length <= piece)
        return whole;
    path.Reset();
    const auto rightEdge = [&](const wchar_t* text, const int n)
    {
        GraphicsPath one;
        RectF rect;
        if (one.AddString(text, n, family, style, size, PointF(0, 0), format) != Ok)
            return 0.0;
        one.GetBounds(&rect);
        return static_cast<double>(rect.X) + rect.Width;
    };
    const wchar_t bar = L'|';
    const double barEdge = rightEdge(&bar, 1);
    double x = origin.X;
    std::vector<wchar_t> withBar;
    for (int at = 0; at < length;)
    {
        int n = (std::min)(piece, length - at);
        if (at + n < length && IS_HIGH_SURROGATE(wide[at + n - 1]))
            --n;  // a letter written with two UTF-16 units stays whole
        const Status status = path.AddString(wide.data() + at, n, family, style, size,
                                             PointF(static_cast<REAL>(x), static_cast<REAL>(origin.Y)), format);
        if (status != Ok)
            return status;
        withBar.assign(wide.begin() + at, wide.begin() + at + n);
        withBar.push_back(bar);
        x += rightEdge(withBar.data(), n + 1) - barEdge;
        at += n;
    }
    return Ok;
}
#endif

// ** A WIDTH PAST WHAT AN INT HOLDS IS TOO WIDE. ** A crafted line (some 140,000 letters at a size of 16,384) is wider
// than 2^31 pixels; through the cast to an int it came out negative and counted as fitting. Such a width is kept at
// 2^24 pixels, wider than any picture and small enough for the sums of a line.
static int widthOf(const double width) { return width < (1 << 24) ? static_cast<int>(width) : 1 << 24; }

void TextSubtitlesRenderWin32::drawText(const std::string& text, RECT* rect)
{
#ifdef OLD_WIN32_RENDERER
    ::DrawText(m_dc, text.c_str(), text.length(), rect, DT_NOPREFIX);
#else
    Graphics graphics(m_dc);
    graphics.SetSmoothingMode(SmoothingModeHighQuality);
    graphics.SetInterpolationMode(InterpolationModeHighQualityBicubic);

    const FontFamily fontFamily(family());
    const StringFormat strformat;
    GraphicsPath path;

    const auto text_wide = toWide(text);
    addText(path, text_wide, &fontFamily, m_font.m_opts & 0xf, static_cast<float>(m_font.m_size),
            Point(rect->left, rect->top), &strformat);

    // GDI+ draws a pen of width 0 one pixel wide, so font-border=0 still gave the text a black hairline, and a
    // half-transparent colour laid over it came out more opaque than asked (alpha 181 for 0x80) at every edge.
    // Without a border the outline is left out, as on Linux and macOS.
    const uint8_t alpha = m_font.m_color >> 24;
    if (m_font.m_borderWidth > 0)
    {
        const uint8_t outColor = (alpha * 48 + 128) / 255;
        Pen pen(Color(outColor, 0, 0, 0), m_font.m_borderWidth * 2.0F);
        pen.SetLineJoin(LineJoinRound);
        graphics.DrawPath(&pen, &path);

        Pen penInner(Color(alpha, 0, 0, 0), m_font.m_borderWidth);
        penInner.SetLineJoin(LineJoinRound);
        graphics.DrawPath(&penInner, &path);
    }

    const SolidBrush brush(Color(m_font.m_color));
    graphics.FillPath(&brush, &path);
#endif
}

void TextSubtitlesRenderWin32::getTextSize(const std::string& text, SIZE* mSize)
{
#ifdef OLD_WIN32_RENDERER
    ::GetTextExtentPoint32(m_dc, text.c_str(), text.size(), mSize);
#else
    const int opts = m_font.m_opts & 0xf;
    const FontFamily fontFamily(family());
    const ::Font font(&fontFamily, static_cast<float>(m_font.m_size), opts, UnitPoint);

    const int lineSpacing = fontFamily.GetLineSpacing(FontStyleRegular);
    const int lineSpacingPixel =
        lround(font.GetSize() * static_cast<double>(lineSpacing) / fontFamily.GetEmHeight(opts));

    const StringFormat strformat;
    GraphicsPath path;
    const auto text_wide = toWide(text);
    addText(path, text_wide, &fontFamily, opts, static_cast<float>(m_font.m_size), Point(0, 0), &strformat);
    RectF rect;
    Pen pen(Color(0x30, 0, 0, 0), m_font.m_borderWidth * 2.0f);
    pen.SetLineJoin(LineJoinRound);
    path.GetBounds(&rect, nullptr, &pen);
    mSize->cx = widthOf(rect.Width);
    mSize->cy = lineSpacingPixel;
    // The width is that of the ink, and the ink starts at rect.X, right of the point the text is drawn from (about an
    // eighth of the font size: 11 pixels at font-size=65), so it ends that much further right than the width says.
    // The bounds with the pen reach a pixel or so past the ink: where that is past the picture's edge, the line is
    // drawn to see where its ink ends (textFits).
    m_inkOverhang =
        mSize->cx < (1 << 24) ? static_cast<int>(std::ceil(static_cast<double>(rect.X) + rect.Width)) - mSize->cx : 0;
#endif
}

// The size above is the ink of the outline, so a space at either end of a piece has no width in it: "and <b>bold</b>"
// was drawn "andbold", and a piece that starts with a space overlapped the one before. The advance is measured with a
// bar set after the text: the right edges of the two outlines differ by the text's advance, whatever the layout puts
// in front of the first character.
int TextSubtitlesRenderWin32::getTextAdvance(const std::string& text)
{
#ifdef OLD_WIN32_RENDERER
    return TextSubtitlesRender::getTextAdvance(text);
#else
    const int opts = m_font.m_opts & 0xf;
    const FontFamily fontFamily(family());
    const StringFormat strformat;
    const auto rightEdge = [&](const std::string& s)
    {
        GraphicsPath path;
        const auto wide = toWide(s);
        addText(path, wide, &fontFamily, opts, static_cast<float>(m_font.m_size), Point(0, 0), &strformat);
        RectF rect;
        path.GetBounds(&rect);
        return static_cast<double>(rect.X) + rect.Width;
    };
    // The bar alone, kept for the font's name, size and style (m_barEdges). A search for the size that fits tries new
    // sizes for each subtitle: the kept edges are let go now and then, so that they cannot grow without end.
    const auto key = std::make_tuple(m_font.m_name, m_font.m_size, opts);
    auto bar = m_barEdges.find(key);
    if (bar == m_barEdges.end())
    {
        if (m_barEdges.size() >= 256)
            m_barEdges.clear();
        bar = m_barEdges.emplace(key, rightEdge("|")).first;
    }
    const double advance = rightEdge(text + "|") - bar->second;
    return advance < (1 << 24) ? static_cast<int>(lround(advance)) : 1 << 24;
#endif
}

int TextSubtitlesRenderWin32::getLineSpacing()
{
#ifdef OLD_WIN32_RENDERER
    TEXTMETRIC tm;
    ::GetTextMetrics(m_dc, &tm);
    return tm.tmAscent;
#else
    const int opts = m_font.m_opts & 0xf;
    const FontFamily fontFamily(family());
    const ::Font font(&fontFamily, static_cast<float>(m_font.m_size), opts, UnitPoint);

    const int lineSpacing = fontFamily.GetLineSpacing(opts);
    const int lineSpacingPixel =
        lround(font.GetSize() * static_cast<double>(lineSpacing) / fontFamily.GetEmHeight(opts));
    return lineSpacingPixel;
#endif
}

int TextSubtitlesRenderWin32::getBaseline()
{
#ifdef OLD_WIN32_RENDERER
    TEXTMETRIC tm;
    ::GetTextMetrics(m_dc, &tm);
    return tm.tmAscent;
#else
    const int opts = m_font.m_opts & 0xf;
    const FontFamily fontFamily(family());
    const ::Font font(&fontFamily, static_cast<float>(m_font.m_size), opts, UnitPoint);

    const int descentOffset = fontFamily.GetCellDescent(opts);
    const int descentPixel = lround(font.GetSize() * static_cast<double>(descentOffset) / fontFamily.GetEmHeight(opts));
    return descentPixel;
#endif
}

void TextSubtitlesRenderWin32::flushRasterBuffer() { GdiFlush(); }

}  // namespace text_subtitles
