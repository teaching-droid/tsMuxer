// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "textSubtitlesRender.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

#include "utf8Converter.h"
#include "vod_common.h"

using namespace std;

namespace
{
// The colour names of CSS, which an HTML font tag in a subtitle uses. Five names were misspelt here (tea, cora,
// lightcora, seashel, mediumauqamarine) and three values were wrong (mediumpurple, olivedrab, palevioletred); the
// names CSS spells two ways are there both ways, and cyan, lightgray and rebeccapurple were missing.
const std::unordered_map<std::string, uint32_t> defaultPallette = {
    make_pair("black", 0x000000),
    make_pair("cyan", 0x00ffff),
    make_pair("lightgray", 0xd3d3d3),
    make_pair("grey", 0x808080),
    make_pair("darkgrey", 0xa9a9a9),
    make_pair("dimgrey", 0x696969),
    make_pair("slategrey", 0x708090),
    make_pair("lightslategrey", 0x778899),
    make_pair("darkslategrey", 0x2f4f4f),
    make_pair("rebeccapurple", 0x663399),
    make_pair("aqua", 0x00ffff),
    make_pair("red", 0xff0000),
    make_pair("green", 0x008000),
    make_pair("blue", 0x0000ff),
    make_pair("fuchsia", 0xff00ff),
    make_pair("gray", 0x808080),
    make_pair("lime", 0x00ff00),
    make_pair("maroon", 0x800000),
    make_pair("navy", 0x000080),
    make_pair("olive", 0x808000),
    make_pair("purple", 0x800080),
    make_pair("silver", 0xc0c0c0),
    make_pair("teal", 0x008080),
    make_pair("white", 0xffffff),
    make_pair("yellow", 0xffff00),
    make_pair("orange", 0xffa500),
    make_pair("violet", 0xEE82EE),

    make_pair("aliceblue", 0xf0f8ff),
    make_pair("antiquewhite", 0xfaebd7),
    make_pair("aquamarine", 0x7fffd4),
    make_pair("azure", 0xf0ffff),
    make_pair("beige", 0xf5f5dc),
    make_pair("bisque", 0xffe4c4),
    make_pair("blanchedalmond", 0xffebcd),
    make_pair("blueviolet", 0x8a2be2),
    make_pair("brown", 0xa52a2a),
    make_pair("burlywood", 0xdeb887),
    make_pair("cadetblue", 0x5f9ea0),
    make_pair("chartreuse", 0x7fff00),
    make_pair("chocolate", 0xd2691e),
    make_pair("coral", 0xff7f50),
    make_pair("cornflowerblue", 0x6495ed),
    make_pair("cornsilk", 0xfff8dc),
    make_pair("crimson", 0xdc143c),
    make_pair("darkblue", 0x00008b),
    make_pair("darkcyan", 0x008b8b),
    make_pair("darkgoldenrod", 0xb8860b),
    make_pair("darkgray", 0xa9a9a9),
    make_pair("darkgreen", 0x006400),
    make_pair("darkkhaki", 0xbdb76b),
    make_pair("darkmagenta", 0x8b008b),
    make_pair("darkolivegreen", 0x556b2f),
    make_pair("darkorange", 0xff8c00),
    make_pair("darkorchid", 0x9932cc),
    make_pair("darkred", 0x8b0000),
    make_pair("darksalmon", 0xe9967a),
    make_pair("darkseagreen", 0x8fbc8f),
    make_pair("darkslateblue", 0x483d8b),
    make_pair("darkslategray", 0x2f4f4f),
    make_pair("darkturquoise", 0x00ced1),
    make_pair("darkviolet", 0x9400d3),
    make_pair("deeppink", 0xff1493),
    make_pair("deepskyblue", 0x00bfff),
    make_pair("dimgray", 0x696969),
    make_pair("dodgerblue", 0x1e90ff),
    make_pair("firebrick", 0xb22222),
    make_pair("floralwhite", 0xfffaf0),
    make_pair("forestgreen", 0x228b22),
    make_pair("gainsboro", 0xdcdcdc),
    make_pair("ghostwhite", 0xf8f8ff),
    make_pair("gold", 0xffd700),
    make_pair("goldenrod", 0xdaa520),
    make_pair("greenyellow", 0xadff2f),
    make_pair("honeydew", 0xf0fff0),
    make_pair("hotpink", 0xff69b4),
    make_pair("indianred", 0xcd5c5c),
    make_pair("indigo", 0x4b0082),
    make_pair("ivory", 0xfffff0),
    make_pair("khaki", 0xf0e68c),
    make_pair("lavender", 0xe6e6fa),
    make_pair("lavenderblush", 0xfff0f5),
    make_pair("lawngreen", 0x7cfc00),
    make_pair("lemonchiffon", 0xfffacd),
    make_pair("lightblue", 0xadd8e6),
    make_pair("lightcoral", 0xf08080),
    make_pair("lightcyan", 0xe0ffff),
    make_pair("lightgoldenrodyellow", 0xfafad2),
    make_pair("lightgreen", 0x90ee90),
    make_pair("lightgrey", 0xd3d3d3),
    make_pair("lightpink", 0xffb6c1),
    make_pair("lightsalmon", 0xffa07a),
    make_pair("lightseagreen", 0x20b2aa),
    make_pair("lightskyblue", 0x87cefa),
    make_pair("lightslategray", 0x778899),
    make_pair("lightsteelblue", 0xb0c4de),
    make_pair("lightyellow", 0xffffe0),
    make_pair("limegreen", 0x32cd32),
    make_pair("linen", 0xfaf0e6),
    make_pair("magenta", 0xff00ff),
    make_pair("mediumaquamarine", 0x66cdaa),
    make_pair("mediumblue", 0x0000cd),
    make_pair("mediumorchid", 0xba55d3),
    make_pair("mediumpurple", 0x9370db),
    make_pair("mediumseagreen", 0x3cb371),
    make_pair("mediumslateblue", 0x7b68ee),
    make_pair("mediumspringgreen", 0x00fa9a),
    make_pair("mediumturquoise", 0x48d1cc),
    make_pair("mediumvioletred", 0xc71585),
    make_pair("midnightblue", 0x191970),
    make_pair("mintcream", 0xf5fffa),
    make_pair("mistyrose", 0xffe4e1),
    make_pair("moccasin", 0xffe4b5),
    make_pair("navajowhite", 0xffdead),
    make_pair("oldlace", 0xfdf5e6),
    make_pair("olivedrab", 0x6b8e23),
    make_pair("orangered", 0xff4500),
    make_pair("orchid", 0xda70d6),
    make_pair("palegoldenrod", 0xeee8aa),
    make_pair("palegreen", 0x98fb98),
    make_pair("paleturquoise", 0xafeeee),
    make_pair("palevioletred", 0xdb7093),
    make_pair("papayawhip", 0xffefd5),
    make_pair("peachpuff", 0xffdab9),
    make_pair("peru", 0xcd853f),
    make_pair("pink", 0xffc0cb),
    make_pair("plum", 0xdda0dd),
    make_pair("powderblue", 0xb0e0e6),
    make_pair("rosybrown", 0xbc8f8f),
    make_pair("royalblue", 0x4169e1),
    make_pair("saddlebrown", 0x8b4513),
    make_pair("salmon", 0xfa8072),
    make_pair("sandybrown", 0xf4a460),
    make_pair("seagreen", 0x2e8b57),
    make_pair("seashell", 0xfff5ee),
    make_pair("sienna", 0xa0522d),
    make_pair("skyblue", 0x87ceeb),
    make_pair("slateblue", 0x6a5acd),
    make_pair("slategray", 0x708090),
    make_pair("snow", 0xfffafa),
    make_pair("springgreen", 0x00ff7f),
    make_pair("steelblue", 0x4682b4),
    make_pair("tan", 0xd2b48c),
    make_pair("thistle", 0xd8bfd8),
    make_pair("tomato", 0xff6347),
    make_pair("turquoise", 0x40e0d0),
    make_pair("wheat", 0xf5deb3),
    make_pair("whitesmoke", 0xf5f5f5),
    make_pair("yellowgreen", 0x9acd32),
};

// Whether s is a number, in hexadecimal or decimal digits.
bool isNumber(const string& s, const bool hex)
{
    return !s.empty() && std::all_of(s.begin(), s.end(),
                                     [hex](const unsigned char c) { return hex ? isxdigit(c) != 0 : isdigit(c) != 0; });
}

size_t findUnquotedStr(const string& str, const string& substr)
{
    if (substr.empty())
        return string::npos;
    // A quote ends only at the same kind of quote that opened it: the apostrophe in face="Smith's Script" ended the
    // double quotes, so the rest of the tag counted as quoted and its color= was not found.
    char quote = 0;
    for (size_t i = 0; i < str.size(); i++)
    {
        if (quote)
        {
            if (str[i] == quote)
                quote = 0;
        }
        else if (str[i] == '\"' || str[i] == '\'')
            quote = str[i];
        else if (str[i] == substr[0])
        {
            bool found = true;
            for (size_t j = 1; j < substr.size(); j++)
            {
                if (i + j >= str.size() || str[i + j] != substr[j])
                {
                    found = false;
                    break;
                }
            }
            if (found)
                return i;
        }
    }
    return string::npos;
}

// An SRT file made from an ASS script can keep its override blocks, such as {\an8} for a subtitle at the top. They
// were drawn as text. A block is left out of the picture ({\an8} is honoured where the picture is placed, doConvert);
// the text kept in a Matroska output or a demux still has it, for a player that reads it.
string withoutOverrideBlocks(const string& line)
{
    string out;
    size_t pos = 0;
    for (size_t open; (open = line.find("{\\", pos)) != string::npos;)
    {
        const size_t close = line.find('}', open);
        if (close == string::npos)
            break;
        out.append(line, pos, open - pos);
        pos = close + 1;
    }
    return pos == 0 ? line : out.append(line, pos, string::npos);
}
}  // namespace

namespace text_subtitles
{
TextSubtitlesRender::TextSubtitlesRender() : m_width(0), m_height(0)
{
    m_pData = nullptr;
    m_borderWidth = 0;
}

TextSubtitlesRender::~TextSubtitlesRender() = default;

// The value after the '=' of a font attribute: up to the next space, or, in quotes of either kind, up to the closing
// quote, so face="Times New Roman" is a name of three words. With its quotes; unquoteArg takes them off.
string findFontArg(const string& text, const size_t pos)
{
    bool delFound = false;
    size_t firstPos = 0;
    for (size_t i = pos; i < text.size(); i++)
    {
        if (text[i] == '=')
            delFound = true;
        else if (delFound)
        {
            if (firstPos == 0 && (text[i] == '"' || text[i] == '\''))
            {
                const size_t close = text.find(text[i], i + 1);
                return close == string::npos ? text.substr(i) : text.substr(i, close - i + 1);
            }
            if (text[i] == ' ')
            {
                if (firstPos != 0)
                    return text.substr(firstPos, i - firstPos);
            }
            else if (firstPos == 0)
                firstPos = i;
        }
    }
    if (firstPos != 0)
        return text.substr(firstPos, text.size() - firstPos);
    return "";
}

// A value in double or single quotes, without them: color='red' was taken as the colour 'red', with its quotes, and
// left the colour as it was.
string unquoteArg(const string& value)
{
    if (value.size() >= 2 && (value[0] == '"' || value[0] == '\'') && value.back() == value[0])
        return value.substr(1, value.size() - 2);
    if (!value.empty() && (value[0] == '"' || value[0] == '\''))
        return value.substr(1);
    return value;
}

uint32_t rgbSwap(uint32_t color)
{
    const auto rgb = reinterpret_cast<uint8_t*>(&color);
    const uint8_t tmp = rgb[0];
    rgb[0] = rgb[2];
    rgb[2] = tmp;
    return color;
}

int TextSubtitlesRender::browserSizeToRealSize(const int bSize, double rSize)
{
    // Each step away from the default size is a factor of the square root of 2, so 64 steps are a factor of
    // 2^32: the font is then under one pixel or far larger than any frame, and further steps change nothing
    // that can be shown. A size near 2^31 used to run two billion steps for every piece of text, which took
    // minutes per subtitle on the way down.
    const int steps = std::clamp(bSize, DEFAULT_BROWSER_STYLE_FS - 64, DEFAULT_BROWSER_STYLE_FS + 64);
    if (steps > DEFAULT_BROWSER_STYLE_FS)
        for (int i = DEFAULT_BROWSER_STYLE_FS; i < steps; i++) rSize *= BROWSER_FONT_STYLE_INC_COEFF;
    else if (steps < DEFAULT_BROWSER_STYLE_FS)
        for (int i = steps; i < DEFAULT_BROWSER_STYLE_FS; i++) rSize /= BROWSER_FONT_STYLE_INC_COEFF;
    // A subtitle picture is at most 65,535 pixels on a side, so no larger font can be shown, and a value
    // beyond the int range has no defined conversion.
    return static_cast<int>(std::clamp(rSize, -65535.0, 65535.0));
}

vector<pair<Font, string>> TextSubtitlesRender::processTxtLine(const std::string& text, vector<Font>& fontStack) const
{
    const std::string line = withoutOverrideBlocks(text);
    if (fontStack.empty())
    {
        fontStack.push_back(m_font);
        fontStack[0].m_size = DEFAULT_BROWSER_STYLE_FS;
    }
    Font curFont = fontStack[fontStack.size() - 1];

    vector<pair<Font, string>> rez;
    size_t prevTextPos = 0;
    size_t bStartPos = 0;
    bool bStartFound = false;
    for (size_t i = 0; i < line.size(); i++)
    {
        if (line[i] == '<')
        {
            bStartPos = i;
            bStartFound = true;
        }
        else if (line[i] == '>' && bStartFound)
        {
            bool isTag = false;
            bool endTag = false;
            string tagStr = trimStr(line.substr(bStartPos + 1, i - bStartPos - 1));
            string ltagStr = tagStr;
            for (auto& j : ltagStr) j = static_cast<char>(towlower(j));
            if (ltagStr == "i" || ltagStr == "italic")
            {
                curFont.m_opts |= Font::ITALIC;
                isTag = true;
            }
            else if (ltagStr == "b" || ltagStr == "bold")
            {
                curFont.m_opts |= Font::BOLD;
                isTag = true;
            }
            else if (ltagStr == "u" || ltagStr == "underline")
            {
                curFont.m_opts |= Font::UNDERLINE;
                isTag = true;
            }
            else if (ltagStr == "f" || ltagStr == "force")
            {
                curFont.m_opts |= Font::FORCED;
                isTag = true;
            }
            else if (ltagStr == "strike")
            {
                curFont.m_opts |= Font::STRIKE_OUT;
                isTag = true;
            }
            else if ((ltagStr == "/i" || ltagStr == "/italic") || (ltagStr == "/b" || ltagStr == "/bold") ||
                     (ltagStr == "/u" || ltagStr == "/underline") || (ltagStr == "/f" || ltagStr == "/force") ||
                     ltagStr == "/strike" || strStartWith(ltagStr, "/font"))  // </FONT> as well
            {
                endTag = true;
            }
            else if (strStartWith(ltagStr, "font "))
            {
                size_t fontNamePos = findUnquotedStr(ltagStr, "name");  // ltagStr.find("name");
                if (fontNamePos == string::npos)
                    fontNamePos = findUnquotedStr(ltagStr, "face");
                if (fontNamePos != string::npos)
                    curFont.m_name = unquoteArg(findFontArg(tagStr, fontNamePos /*, lastIndexPos*/));

                size_t colorPos = findUnquotedStr(ltagStr, "color");
                if (colorPos != string::npos)
                {
                    // A name, #RRGGBB (or xRRGGBB, 0xRRGGBB), or a decimal number. The number was read only when the
                    // value was a known name, and then replaced the name's colour: color="red" drew black, and
                    // color="#806040", the form the help shows, was never read at all. A value that is none of these
                    // leaves the colour as it was.
                    auto arg = unquoteArg(findFontArg(ltagStr, colorPos));
                    // #RGB stands for #RRGGBB, as in HTML: #f00 was read as 0x000f00, a dark green.
                    if (arg.size() == 4 && arg[0] == '#' && isNumber(arg.substr(1), true))
                        arg = std::string("#") + arg[1] + arg[1] + arg[2] + arg[2] + arg[3] + arg[3];
                    const auto it = defaultPallette.find(arg);
                    if (it != std::end(defaultPallette))
                        curFont.m_color = it->second;
                    else if (!arg.empty() && (arg[0] == '#' || arg[0] == 'x') && isNumber(arg.substr(1), true))
                        curFont.m_color = strToInt32u(arg.substr(1).c_str(), 16);
                    else if (arg.size() > 2 && arg[0] == '0' && arg[1] == 'x' && isNumber(arg.substr(2), true))
                        curFont.m_color = strToInt32u(arg.substr(2).c_str(), 16);
                    else if (isNumber(arg, false))
                        curFont.m_color = strToInt32u(arg.c_str(), 10);
                    if ((curFont.m_color & 0xff000000u) == 0)
                        curFont.m_color |= 0xff000000u;
                }
                size_t fontSizePos = findUnquotedStr(ltagStr, "size");
                if (fontSizePos != string::npos)
                {
                    string arg = unquoteArg(findFontArg(tagStr, fontSizePos));
                    if (!arg.empty())
                    {
                        // In 64 bits and held to the int range: a relative size such as +2147483647
                        // overflowed the sum. The value is held first, so that even a 19-digit one
                        // cannot overflow the sum in 64 bits either.
                        const int64_t value =
                            std::clamp<int64_t>(std::strtoll(arg.c_str(), nullptr, 10), INT_MIN, INT_MAX);
                        const int64_t size = (arg[0] == '+' || arg[0] == '-') ? curFont.m_size + value : value;
                        curFont.m_size = static_cast<int>(std::clamp<int64_t>(size, INT_MIN, INT_MAX));
                    }
                }
                isTag = true;
            }
            if (isTag || endTag)
            {
                if (bStartPos > prevTextPos)
                {
                    string msg = line.substr(prevTextPos, bStartPos - prevTextPos);
                    rez.emplace_back(fontStack[fontStack.size() - 1], msg);
                }
                if (isTag)
                    fontStack.push_back(curFont);
                else if (fontStack.size() > 1)
                {
                    fontStack.resize(fontStack.size() - 1);
                    curFont = fontStack[fontStack.size() - 1];
                }
                prevTextPos = i + 1;
            }
            bStartFound = false;
        }
    }
    if (line.size() > static_cast<unsigned>(prevTextPos))
        rez.emplace_back(curFont, line.substr(prevTextPos, line.size() - prevTextPos));
    double rSize = m_initFont.m_size;
    for (auto& i : rez)
    {
        i.first.m_size = browserSizeToRealSize(i.first.m_size, rSize);
        if (m_fitScale != 1.0)
            i.first.m_size = largerOf(1, static_cast<int>(i.first.m_size * m_fitScale));
    }
    return rez;
}

int TextSubtitlesRender::getTextAdvance(const std::string& text)
{
    SIZE size;
    getTextSize(text, &size);
    return size.cx;
}

std::vector<int> TextSubtitlesRender::fittedSizes(const std::string& text)
{
    vector<Font> fontStack;
    const vector<string> lines = splitStr(text.c_str(), '\n');
    m_initFont = m_font;
    std::vector<int> sizes;
    for (auto& line : lines)
    {
        for (const auto& part : processTxtLine(line, fontStack)) sizes.push_back(part.first.m_size);
        sizes.push_back(0);  // the end of a line: two lines are not the same as one line with both pieces
    }
    return sizes;
}

// Where a line of lineWidth pixels starts in a picture of width pixels, left, centre or right (column 0, 1, 2): a
// twentieth of the width is kept free at the side the lines stand at.
static int64_t lineLeft(const int column, const int width, const int64_t lineWidth)
{
    const int sideMargin = width / 20;
    const int64_t room = (std::max)(int64_t{0}, width - lineWidth);
    return column == 0   ? (std::min)(int64_t{sideMargin}, room)
           : column == 2 ? (std::max)(int64_t{0}, room - sideMargin)
                         : (width - lineWidth) / 2;
}

void TextSubtitlesRender::measureLine(const std::string& line, std::vector<Font>& fontStack, TextLine& l)
{
    l.parts = processTxtLine(line, fontStack);
    for (size_t k = 0; k < l.parts.size(); ++k)
    {
        setFont(l.parts[k].first);
        SIZE mSize;
        getTextSize(l.parts[k].second, &mSize);
        l.inkRight.push_back(int64_t{mSize.cx} + m_inkOverhang);
        l.ySize = largerOf(l.ySize, mSize.cy);
        // A piece with another after it moves the next one on by its advance; the last piece counts by its size,
        // as a line of one piece always did, so that the line is still centred on what is drawn.
        l.xSize.push_back(k + 1 == l.parts.size() ? mSize.cx : getTextAdvance(l.parts[k].second));
        l.width += l.xSize.back();
    }
}

// The pieces of a line drawn from xOffs on; a piece whose ink cannot reach column from (inkRight), nor the line under
// or through it, which runs on to where the next piece starts, is left out.
void TextSubtitlesRender::drawLine(const TextLine& l, const int64_t xOffs, const int lineY, const int64_t from)
{
    int maxHeight = 0;
    int maxBaseLine = 0;
    for (const auto& part : l.parts)
    {
        setFont(part.first);
        maxHeight = largerOf(maxHeight, getLineSpacing());
        maxBaseLine = largerOf(maxBaseLine, getBaseline());
    }
    int64_t curX = 0;
    for (size_t j = 0; j < l.parts.size(); j++)
    {
        const int64_t next = curX + l.xSize[j] + xOffs;
        if (drawnAt(curX + xOffs) + l.inkRight[j] < from && drawnAt(next) < from && next < from)
        {
            curX += l.xSize[j];
            continue;
        }
        Font font(l.parts[j].first);
        setFont(font);
        // where a piece of the line starts is kept inside the range of an int
        const int left = static_cast<int>(std::clamp<int64_t>(curX + xOffs, INT_MIN, INT_MAX));
        RECT rect = {left, lineY + (maxHeight - getLineSpacing()) - (maxBaseLine - getBaseline()), m_width, m_height};
        m_nextOpts = j + 1 < l.parts.size() ? l.parts[j + 1].first.m_opts : 0;
        m_nextLeft = static_cast<int>(std::clamp<int64_t>(curX + l.xSize[j] + xOffs, INT_MIN, INT_MAX));
        drawText(l.parts[j].second, &rect);
        curX += l.xSize[j];
    }
}

// Where the ink of a line placed at left ends: the line is drawn into the picture, moved further left by a few
// hundred pixels, and its rightmost pixel read. Only ink in the picture's last columns, as many as the line is moved
// by, can end right of the picture once the line is back in its place: only they are cleared (before and after) and
// read, in the rows of the line (a line height above it and two below, and twice the border on either side), and
// only the pieces of the line that can reach them are drawn (with a few pixels to spare: a strike-out line drawn left
// of the picture's edge ends a little further right than its glyphs are moved). Where none of these pixels has ink,
// the ink ends inside the picture, and the end given is the picture's width; where the ink reaches the picture's
// last column, it ends at least that much right of it.
int64_t TextSubtitlesRender::drawnInkEnd(const TextLine& l, const int64_t left, const int lineY)
{
    const int look = (std::min)(256, m_width / 4) / 64 * 64;  // whole 64ths, which FreeType moves the ink by
    if (look <= 0)
        return int64_t{m_width} + 1;
    const int64_t moved = drawnAt(left) - drawnAt(left - look);
    double border = 0.0;
    for (const auto& part : l.parts) border = (std::max)(border, static_cast<double>(part.first.m_borderWidth));
    const int64_t pad =
        int64_t{l.ySize} + 16 + (border > 0.0 ? static_cast<int64_t>((std::min)(2.0 * border, 1e6)) + 1 : 0);
    const int top = static_cast<int>(std::clamp<int64_t>(lineY - pad, 0, m_height));
    const int bottom = static_cast<int>(std::clamp<int64_t>(lineY + 2 * int64_t{l.ySize} + pad, 0, m_height));
    const int from = static_cast<int>(std::clamp<int64_t>(m_width - moved, 0, m_width));
    auto* pixel = reinterpret_cast<uint32_t*>(m_pData);
    const auto clear = [&]
    {
        for (int y = top; y < bottom; ++y)
            memset(pixel + static_cast<size_t>(y) * m_width + from, 0, static_cast<size_t>(m_width - from) * 4);
    };
    clear();
    drawLine(l, left - look, lineY, from - look / 32);
    flushRasterBuffer();
    int last = from - 1;
    for (int y = top; y < bottom && last + 1 < m_width; ++y)
        for (int x = m_width - 1; x > last; --x)
            if (pixel[static_cast<size_t>(y) * m_width + x] != 0)
            {
                last = x;
                break;
            }
    clear();
    m_nextOpts = 0;
    if (last < from)
        return (std::min)(int64_t{m_width}, int64_t{from} + moved);
    return (last + 1 < m_width ? last + 1 : m_width) + moved;
}

// Where a line starts, left, centre or right (lineLeft), and where its ink then ends (*inkEnd). Where the measured
// widths say its ink could end right of the picture, the line is drawn to see where it ends.
// ** A LINE AT THE LEFT USES THE FREE TWENTIETH BEFORE IT IS DRAWN SMALLER. ** A line at the left ({\an1}, {\an4},
// {\an7}) about as wide as the picture starts where the room left of it ends, so its ink ended right of the picture
// and it was drawn smaller, where a line at the right of the same width was drawn whole. It is moved left as far as
// its ink reaches past the picture (not past the left edge). A line whose ink ends inside the picture stands where
// it always stood.
int64_t TextSubtitlesRender::placeLine(const int column, const TextLine& l, const int lineY, int64_t* inkEnd)
{
    int64_t left = lineLeft(column, m_width, l.width);
    int64_t end = INT64_MIN;
    int64_t at = left;
    for (size_t k = 0; k < l.parts.size(); ++k)
    {
        end = (std::max)(end, drawnAt(at) + l.inkRight[k]);
        at += l.xSize[k];
    }
    if (l.width <= m_width && end > m_width)
    {
        end = drawnInkEnd(l, left, lineY);
        for (int i = 0; i < 3 && column == 0 && end > m_width && left > 0; ++i)
        {
            left = (std::max)(int64_t{0}, left - (end - m_width));
            end = drawnInkEnd(l, left, lineY);
        }
    }
    *inkEnd = end;
    return left;
}

bool TextSubtitlesRender::textFits(const std::string& text)
{
    vector<Font> fontStack;
    const int column = (subtitleAlignment(text) - 1) % 3;
    const vector<string> lines = splitStr(text.c_str(), '\n');
    const Font saved = m_font;
    m_initFont = m_font;
    bool fits = true;
    // ** THE HEIGHTS OF THE LINES ARE ADDED IN 64 BITS. ** In an int (and through lround, a long of 32 bits on Windows)
    // a large line spacing made the sum pass the largest whole number and come out small, so a text far taller than
    // the picture counted as fitting at one size and not at the next: such subtitles were drawn at whatever size came
    // out of the wrap, without a word. Below that the sums are the same.
    int64_t curY = 0;
    int64_t bottom = 0;  // the lowest end of a line so far
    for (auto& line : lines)
    {
        TextLine l;  // its width in 64 bits too, as in rasterText
        measureLine(line, fontStack, l);
        // ** A TEXT WITH A LINE TOO WIDE IS NOT MEASURED TO ITS END. ** Every line was measured, also after one was
        // wider than the picture, although no line after it can make the text fit. The measuring ends at that line:
        // the same answer, from fewer measurements for a subtitle that has to be drawn smaller. The fonts of the lines
        // after it are set, and their text is measured, when the subtitle is measured at a size at which this line
        // fits, or when it is drawn.
        // ** A LINE FITS WHERE ITS INK ENDS INSIDE THE PICTURE. ** On Windows the ink of a line ends right of its width
        // (m_inkOverhang), so a line about as wide as the picture fitted and was drawn with its end cut off by the
        // picture's right edge ("gjy" at font-size=494 at 720x576: 49 of its 624 columns). The line counts where it is
        // drawn: where its ink ends inside the picture (placeLine), as before, nothing changes. The ink of every piece
        // counts, not only the last one's (a space after a closing tag draws nothing), and on Linux and macOS the
        // glyphs of a piece are drawn a 64th of its place further right, which the width did not count either.
        int64_t inkEnd = 0;
        if (l.width <= m_width)
            placeLine(column, l, static_cast<int>((std::min)(curY, int64_t{1} << 29)), &inkEnd);
        if (l.width > m_width || inkEnd > m_width)
        {
            fits = false;
            break;
        }
        bottom = (std::max)(bottom, curY + l.ySize);
        curY += llround(static_cast<float>(l.ySize) * m_font.m_lineSpacing);
    }
    m_font = saved;
    // ** THE LAST LINE IS AS TALL AS ITSELF. ** The spacing was added after the last line too, so a text fitted only
    // where the picture had room for one more spacing below it ("Hi" at line-spacing=2 drawn at 87 %; one line at
    // line-spacing=1000 fitting at no size) and, below a spacing of 1, its last line counted less tall than it is.
    // ** SO IS EVERY OTHER LINE. ** The lines are drawn so: each next line one spacing lower, each as tall as itself.
    // At a spacing of 1 or more the last line ends lowest, but below 1 an earlier line can end lower: one taller than
    // the last ("<font size="+6">Ig</font>" over "sm" at line-spacing=0.2), or any line above a last line that draws
    // nothing. Such a text counted as fitting by its last line and was drawn with the lower line cut off by the
    // picture. A text fits where the lowest end of its lines is inside the picture; at a spacing of 1 or more that is
    // the end of the last line, as before.
    return fits && bottom <= m_height;
}

// ** WHERE A SUBTITLE STANDS: {\an1} TO {\an9}. ** An SRT file made from an ASS script says with {\an<digit>} where
// a subtitle stands, as on the number pad of a keyboard: 1 to 3 at the bottom, 4 to 6 in the middle, 7 to 9 at the top,
// each from left to right. Only {\an8}, the top centre, was honoured; any other was drawn at the bottom centre, so a
// sign translated at the top left stood over the dialogue. The digit of the first such tag of a subtitle, 2 (the
// bottom centre) where it has none.
// The older form of the tag, {\a<n>} of SSA, which older tools write into SRT files ({\a6} for the top), was left out
// unread, and the subtitle stood at the bottom: 1 to 3 at the bottom, 5 to 7 at the top and 9 to 11 in the middle, each
// from left to right. It is read too, the first tag of either form deciding, as in an ASS script.
int subtitleAlignment(const std::string& text)
{
    static constexpr int LEGACY[12] = {0, 1, 2, 3, 0, 7, 8, 9, 0, 4, 5, 6};  // {\a<n>} -> the number pad
    for (size_t open = text.find("{\\"); open != std::string::npos; open = text.find("{\\", open + 1))
    {
        const size_t close = text.find('}', open);
        if (close == std::string::npos)
            break;
        for (size_t tag = text.find('\\', open); tag != std::string::npos && tag < close;
             tag = text.find('\\', tag + 1))
        {
            if (tag + 2 >= close || text[tag + 1] != 'a')
                continue;
            const size_t digits = tag + (text[tag + 2] == 'n' ? 3 : 2);
            size_t end = digits;
            while (end < close && text[end] >= '0' && text[end] <= '9') ++end;
            if (end == digits || end - digits > 2 || (end != close && text[end] != '\\'))
                continue;  // \alpha and the like, or no number
            const int n = std::stoi(text.substr(digits, end - digits));
            if (text[tag + 2] == 'n' && n >= 1 && n <= 9)
                return n;
            if (text[tag + 2] != 'n' && n >= 1 && n <= 11 && LEGACY[n] != 0)
                return LEGACY[n];
        }
    }
    return 2;
}

bool TextSubtitlesRender::rasterText(const std::string& text)
{
    // left, centre or right: a twentieth of the width is kept free at the side the lines stand at
    const int column = (subtitleAlignment(text) - 1) % 3;
    bool forced = false;
    vector<Font> fontStack;
    const vector<string> lines = splitStr(text.c_str(), '\n');
    int64_t curY = 0;  // in 64 bits, as in textFits
    m_initFont = m_font;
    // ** THE LINES ARE PLACED FIRST, THEN DRAWN. ** Where a line stands can depend on where its ink ends, which is
    // seen by drawing it (placeLine), so every line is placed before the picture is cleared and the lines are drawn.
    // ** THE WIDTH OF A LINE IS ADDED IN 64 BITS. ** A piece is measured at most 2^24 pixels wide, but a crafted
    // line of 128 such pieces (font tags) passed what an int holds: its width came out negative, so it counted as
    // fitting (textFits), and it was placed by that width. Below that the sums are the same; where a piece of such
    // a line starts is kept inside the range of an int.
    vector<TextLine> laid(lines.size());
    vector<int64_t> xOffs(lines.size());
    vector<int> lineY(lines.size());
    for (size_t i = 0; i < lines.size(); ++i)
    {
        measureLine(lines[i], fontStack, laid[i]);
        for (const auto& j : laid[i].parts)
        {
            if (j.first.m_opts & Font::FORCED)
                forced = true;
        }
        // a line that far down is below the picture: its place is kept inside the range of an int
        lineY[i] = static_cast<int>((std::min)(curY, int64_t{1} << 29));
        int64_t inkEnd = 0;
        xOffs[i] = placeLine(column, laid[i], lineY[i], &inkEnd);
        curY += llround(static_cast<float>(laid[i].ySize) * m_font.m_lineSpacing);
    }
    memset(m_pData, 0, static_cast<size_t>(m_width) * m_height * 4);
    for (size_t i = 0; i < lines.size(); ++i) drawLine(laid[i], xOffs[i], lineY[i], INT64_MIN);
    m_nextOpts = 0;
    flushRasterBuffer();
    m_font = m_initFont;

    return forced;
}

static constexpr uint32_t BORDER_COLOR = 0xff020202;
static constexpr uint32_t BORDER_COLOR_TMP = RGB(0x1, 0x1, 0x1);

inline void setBPoint(uint32_t* addr)
{
    if (*addr == 0)
        *addr = BORDER_COLOR_TMP;
}

void TextSubtitlesRender::addBorder(const int borderWidth, uint8_t* data, const int width, const int height)
{
    // add black border
    for (int i = 0; i < borderWidth; ++i)
    {
        auto dst = reinterpret_cast<uint32_t*>(data);
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                if (*dst != 0 && *dst != BORDER_COLOR_TMP)
                {
                    if (x > 0)
                    {
                        setBPoint(dst - 1);
                        if (y > 0)
                            setBPoint(dst - 1 - width);
                        if (y < height - 1)
                            setBPoint(dst - 1 + width);
                    }
                    if (y > 0)
                        setBPoint(dst - width);
                    if (y < height - 1)
                        setBPoint(dst + width);
                    if (x < width - 1)
                    {
                        setBPoint(dst + 1);
                        if (y > 0)
                            setBPoint(dst + 1 - width);
                        if (y < height - 1)
                            setBPoint(dst + 1 + width);
                    }
                }
                dst++;
            }
        }
        dst = reinterpret_cast<uint32_t*>(data);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
            {
                if (*dst == BORDER_COLOR_TMP)
                    *dst = BORDER_COLOR;
                dst++;
            }
    }
}

}  // namespace text_subtitles
