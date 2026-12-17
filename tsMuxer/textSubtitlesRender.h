// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef TEXT_SUBTITLES_RENDER_
#define TEXT_SUBTITLES_RENDER_

#include <types/types.h>

#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#include "windows.h"
#endif

namespace text_subtitles
{
static constexpr int DEFAULT_BROWSER_STYLE_FS = 3;
static constexpr double BROWSER_FONT_STYLE_INC_COEFF =
    1.4142135623730950488016887242097;  // example: font 2 > font1 to 20%

#ifndef _WIN32
struct RGBQUAD
{
    uint8_t rgbBlue;
    uint8_t rgbGreen;
    uint8_t rgbRed;
    uint8_t rgbReserved;
};
typedef RGBQUAD* LPRGBQUAD;

struct RECT
{
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

struct SIZE
{
    int32_t cx;
    int32_t cy;
};

typedef uint32_t COLORREF;
#define RGB(r, g, b) ((COLORREF)(((uint8_t)(r) | ((uint16_t)((uint8_t)(g)) << 8)) | (((uint32_t)(uint8_t)(b)) << 16)))
#endif

struct YUVQuad
{
    uint8_t Y;
    uint8_t Cr;
    uint8_t Cb;
    uint8_t alpha;
    YUVQuad() : Y(0), Cr(0), Cb(0), alpha(0) {}
    bool operator==(const YUVQuad& second) const
    {
        return Y == second.Y && Cr == second.Cr && Cb == second.Cb && alpha == second.alpha;
    }
    bool operator<(const YUVQuad& second) const
    {
        if (Y != second.Y)
            return Y < second.Y;
        if (Cr != second.Cr)
            return Cr < second.Cr;
        if (Cb != second.Cb)
            return Cb < second.Cb;

        return alpha < second.alpha;
    }
};

struct Font
{
    static constexpr int BOLD = 1;
    static constexpr int ITALIC = 2;
    static constexpr int UNDERLINE = 4;
    static constexpr int STRIKE_OUT = 8;
    static constexpr int FORCED = 16;
    // The colour is ARGB and the alpha is NOT decoration: the Windows renderer fills the glyphs
    // with a brush built straight from it, so an alpha of zero draws nothing at all and a subtitle
    // track comes out with no pictures in it and nothing said. The default used to be 0x00ffffff,
    // white at alpha zero, which is why an SRT muxed from a hand written meta file produced an
    // empty subtitle stream on Windows while the same file rendered on Linux, where FreeType takes
    // the glyph's own coverage as the alpha instead. The window was never affected because it
    // always writes a font-color of its own.
    //
    // Two places already force the alpha opaque when a colour IS supplied without one,
    // metaDemuxer.cpp and textSubtitlesRender.cpp, so the intent was settled long ago; only the
    // default never passed through either of them.
    Font() : m_size(18), m_opts(0), m_borderWidth(0.0), m_charset(0), m_color(0xffffffff), m_lineSpacing(1.0) {}
    bool operator!=(const Font& other) const
    {
        return m_name != other.m_name || m_size != other.m_size || m_opts != other.m_opts ||
               m_borderWidth != other.m_borderWidth || m_charset != other.m_charset || m_color != other.m_color ||
               m_lineSpacing != other.m_lineSpacing;
    }

    std::string m_name;
    int m_size;
    int m_opts;
    float m_borderWidth;
    uint32_t m_charset;
    uint32_t m_color;
    float m_lineSpacing;
};

// Where a subtitle stands, from its first {\an<digit>} tag: 1 to 9 as on a number pad, 2 (the bottom centre) without
// one
int subtitleAlignment(const std::string& text);

class TextSubtitlesRender
{
   public:
    TextSubtitlesRender();
    virtual ~TextSubtitlesRender();
    bool rasterText(const std::string& text);  // return true if text was forced
    // Whether every line of the text, measured the way rasterText draws it, fits inside the picture.
    bool textFits(const std::string& text);
    // The font size of every piece of the text at the current m_fitScale, line by line. textFits depends on nothing
    // else, so two scales with the same sizes give the same answer.
    std::vector<int> fittedSizes(const std::string& text);
    // Every font size is multiplied by this before drawing; 1.0 leaves the subtitle as written. Used to draw a
    // subtitle that does not fit at the largest size that does.
    double m_fitScale = 1.0;

    virtual void setFont(const Font& font) = 0;
    virtual void setRenderSize(int width, int height) = 0;
    virtual void getTextSize(const std::string& text, SIZE* mSize) = 0;
    // How far the next piece of the line starts after this one, spaces included. By default the width above.
    virtual int getTextAdvance(const std::string& text);
    virtual int getLineSpacing() = 0;
    virtual int getBaseline() = 0;
    virtual void drawText(const std::string& text, RECT* rect) = 0;
    virtual void flushRasterBuffer() = 0;
    // Where the ink of a piece placed at x is drawn, as far as that depends on x: at x itself by default.
    virtual int64_t drawnAt(const int64_t x) const { return x; }
    // void rescaleRGB(BitmapInfo* bmpDest, BitmapInfo* bmpRef);
    static void addBorder(int borderWidth, uint8_t* data, int width, int height);

    int m_width;
    int m_height;
    uint8_t* m_pData;

   protected:
    Font m_font;
    // How far the ink of the text last measured by getTextSize can end to the right of its width, at most (Windows:
    // GDI+ lays the text out a little right of where it is drawn from; FreeType: the last glyph can reach past the
    // width). A line whose ink could end right of the picture by this is drawn to see where it ends (textFits).
    int m_inkOverhang = 0;
    // Where the next piece of the line being drawn starts, and its style (rasterText sets them for drawText; no style
    // after the last piece), so that a line under or through the text runs on into the next piece's.
    int m_nextLeft = 0;
    int m_nextOpts = 0;

    float m_borderWidth;
    std::vector<std::pair<Font, std::string>> processTxtLine(const std::string& line,
                                                             std::vector<Font>& fontStack) const;
    static int browserSizeToRealSize(int bSize, double rSize);

   private:
    Font m_initFont;
    // One line of a subtitle, measured as it is drawn
    struct TextLine
    {
        std::vector<std::pair<Font, std::string>> parts;
        std::vector<int> xSize;         // how far each piece moves the next one on; the last one, its width
        std::vector<int64_t> inkRight;  // how far right of its place the ink of each piece can end, at most
        int64_t width = 0;              // the sum of xSize
        int ySize = 0;
    };
    void measureLine(const std::string& line, std::vector<Font>& fontStack, TextLine& l);
    void drawLine(const TextLine& l, int64_t xOffs, int lineY, int64_t from);
    int64_t drawnInkEnd(const TextLine& l, int64_t left, int lineY);
    int64_t placeLine(int column, const TextLine& l, int lineY, int64_t* inkEnd);
};
}  // namespace text_subtitles
#endif
