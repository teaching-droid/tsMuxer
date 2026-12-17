// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "types.h"

#include <cstring>
#include <iomanip>
#include <ostream>
#include <regex>
#include <sstream>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>
#endif

#include <algorithm>
#include <random>

#include "fs/directory.h"

namespace
{
const std::regex& invalidChars()
{
    static const std::regex invalid(
#ifndef _WIN32
        // / and ASCII 0 to 31
        "[/\\x00-\\x1F]"
#else
        // <>:"/|?\*, ASCII 0 to 31 and all reserved names such as CON or LPT1
        // see here: https://docs.microsoft.com/en-us/windows/win32/fileio/naming-a-file#naming-conventions
        R"([:<>"/|?\*\x00-\x1F]|^CON$|^PRN$|^AUX$|^NUL$|^COM\d$|^LPT\d$)"
#endif
        ,
        std::regex_constants::ECMAScript | std::regex_constants::optimize);
    return invalid;
}
}  // namespace

using namespace std;

uint64_t my_ntohll(const uint64_t& original)
{
#ifdef SPARC_V9  // big endian
    return original;
#else  // little endian
    return (static_cast<uint64_t>(my_ntohl(static_cast<uint32_t>(original))) << 32) |
           static_cast<uint64_t>(my_ntohl(static_cast<uint32_t>(original >> 32)));
#endif
}

uint64_t my_htonll(const uint64_t& original)
{
#ifdef SPARC_V9  // big endian
    return original;
#else  // little endian
    return (static_cast<uint64_t>(my_ntohl(static_cast<uint32_t>(original))) << 32) |
           static_cast<uint64_t>(my_ntohl(static_cast<uint32_t>(original >> 32)));
#endif
}

// Simple types conversion
int64_t strToInt64(const char* const str)
{
#ifdef _WIN32
    return _atoi64(str);
#else
    return strtoll(str, 0, 10);
#endif
}

uint64_t strToInt64u(const char* const str)
{
#ifdef _WIN32
    return _atoi64(str);
#else
    return strtoull(str, 0, 10);
#endif
}

int32_t strToInt32(const char* const str) { return strtol(str, nullptr, 10); }

int32_t strToInt32(const std::string& str) { return strToInt32(str.c_str()); }

int32_t strToInt32(const char* const str, const int radix) { return strtol(str, nullptr, radix); }

uint32_t strToInt32u(const char* const str, const int radix)
{
    return static_cast<uint32_t>(strtoul(str, nullptr, radix));
}

int16_t strToInt16(const char* const str) { return static_cast<int16_t>(strtol(str, nullptr, 10)); }

uint16_t strToInt16u(const char* const str) { return static_cast<uint16_t>(strtol(str, nullptr, 10)); }

int8_t strToInt8(const char* const str) { return static_cast<int8_t>(strtol(str, nullptr, 10)); }

uint8_t strToInt8u(const char* const str) { return static_cast<uint8_t>(strtol(str, nullptr, 10)); }

double strToDouble(const char* const str) { return strtod(str, nullptr); }

float strToFloat(const char* const str) { return strtof(str, nullptr); }

bool strToBool(const char* const str)
{
    if (!strcmp(str, "true"))
        return true;

    return false;
}

string int64ToStr(const int64_t& x)
{
    std::ostringstream str;
    str << x;
    return str.str();
}

string int64uToStr(const uint64_t& x)
{
    std::ostringstream str;
    str << x;
    return str.str();
}

string int32ToStr(const int32_t& x)
{
    std::ostringstream str;
    str << x;
    return str.str();
}

string int32ToHex(const int32_t& x)
{
    std::ostringstream str;
    str << std::hex << x;
    return str.str();
}

string int32uToStr(const uint32_t& x)
{
    std::ostringstream str;
    str << x;
    return str.str();
}

string int32uToHex(const uint32_t& x)
{
    std::ostringstream str;
    str << std::hex << x;
    return str.str();
}

string doubleToStr(const double& x, const int precision)
{
    std::ostringstream str;
    if (precision > 0)
        str << fixed << std::setprecision(precision);
    str << x;
    return str.str();
}

string int16ToStr(const int16_t& x)
{
    std::ostringstream str;
    str << x;
    return str.str();
}

string int16uToStr(const uint16_t& x)
{
    std::ostringstream str;
    str << x;
    return str.str();
}

string int8ToStr(const int8_t& x)
{
    std::ostringstream str;
    str << x;
    return str.str();
}

string int8uToStr(const uint8_t& x)
{
    std::ostringstream str;
    str << x;
    return str.str();
}

string boolToStr(const bool& x) { return x ? "true" : "false"; }

uint32_t roundDown(const uint32_t& value, const uint32_t& roundVal)
{
    return roundVal ? (value / roundVal) * roundVal : 0;
}

uint32_t roundUp(const uint32_t& value, const uint32_t& roundVal)
{
    return roundVal ? ((value + roundVal - 1) / roundVal) * roundVal : 0;
}

int32_t roundUp(const int32_t& value, const int32_t& roundVal)
{
    return roundVal ? ((value + roundVal - 1) / roundVal) * roundVal : 0;
}

uint64_t roundDown64(const uint64_t& value, const uint64_t& roundVal)
{
    return roundVal ? (value / roundVal) * roundVal : 0;
}

uint64_t roundUp64(const uint64_t& value, const uint64_t& roundVal)
{
    return roundVal ? ((value + roundVal - 1) / roundVal) * roundVal : 0;
}

string strPadLeft(const string& str, const size_t newSize, const char filler)
{
    const int cnt = static_cast<int>(newSize - str.size());
    string prefix;
    for (int i = 0; i < cnt; i++) prefix += filler;
    return prefix + str;
}

string strPadRight(const string& str, const size_t newSize, const char filler)
{
    const int cnt = static_cast<int>(newSize - str.size());
    string postfix;
    for (int i = 0; i < cnt; i++) postfix += filler;
    return str + postfix;
}

bool strEndWith(const string& str, const string& substr)
{
    // A text shorter than the ending was read from before its start, as far as the ending is longer.
    if (str.empty() || str.size() < substr.size())
        return false;
    size_t idx = str.size();
    for (size_t i = substr.size(); i-- > 0;)
        if (substr[i] != str[--idx])
            return false;
    return true;
}

bool strStartWith(const string& str, const string& substr)
{
    if (str.size() < substr.size())
        return false;
    for (size_t i = 0; i < substr.size(); i++)
        if (substr[i] != str[i])
            return false;
    return true;
}

vector<string> splitStr(const char* str, const char splitter)
{
    vector<string> rez;
    const char* prevPos = str;
    const char* buf = str;
    for (; *buf; buf++)
    {
        if (*buf == splitter)
        {
            rez.emplace_back(prevPos, buf - prevPos);
            prevPos = buf + 1;
        }
    }
    if (buf > prevPos)
        rez.emplace_back(prevPos, buf - prevPos);
    return rez;
}

vector<string> splitStr(const string& str, const string& splitter)
{
    vector<string> res;

    const size_t splitterSize = splitter.size();
    size_t posBegin = 0;
    size_t posEnd;

    if (splitterSize > 0 && !str.empty())
    {
        while ((posEnd = str.find(splitter, posBegin)) != string::npos)
        {
            res.push_back(str.substr(posBegin, posEnd - posBegin));
            posBegin = posEnd + splitterSize;
        }

        // if ( res.size() == 0 )
        res.push_back(str.substr(posBegin, str.size()));
    }

    return res;
}

// A path or a disc label may hold '=': split at every '=', --label="Disc=1" was read as the label "Disc" and
// --chapters-file="D:/x=y/ch.txt" as the file D:/x. An empty value gives the name alone, as splitStr does.
vector<string> splitOption(const string& option)
{
    const size_t eq = option.find('=');
    if (eq == string::npos)
        return option.empty() ? vector<string>() : vector<string>{option};
    vector<string> rez{option.substr(0, eq)};
    if (eq + 1 < option.size())
        rez.push_back(option.substr(eq + 1));
    return rez;
}

void splitStr(vector<string>& rez, const char* str, const char splitter)
{
    rez.clear();
    const char* prevPos = str;
    const char* buf = str;
    for (; *buf; buf++)
    {
        if (*buf == splitter)
        {
            rez.emplace_back(prevPos, buf - prevPos);
            prevPos = buf + 1;
        }
    }
    if (buf > prevPos)
        rez.emplace_back(prevPos, buf - prevPos);
}

string extractFileExt(const string& src)
{
    // size_t is unsigned, so an empty string made the loop below start at SIZE_MAX and read far
    // past the end. That is how an empty output path became "Unknown exception" rather than a
    // message: nothing threw, the read was simply undefined.
    if (src.empty())
        return "";

    // The extension is in the name of the file only: a file without one, in a folder with a dot in its name
    // ("tests 3.1/rec"), was given the rest of the path as its extension (".1/rec")
    for (size_t i = src.size() - 1; i > 0 && src[i] != '/' && src[i] != '\\'; i--)
        if (src[i] == '.')
        {
            string rez = src.substr(i + 1);
            if (!rez.empty() && rez[rez.size() - 1] == '\"')
                return rez.substr(0, rez.size() - 1);
            return rez;
        }
    return "";
}

// The name of a file without its folder and its extension. A name with no folder in front of it gave an empty
// string, so a meta line naming "tone.wav" in the current folder demuxed to a file called ".wav" (#286). It is the
// name now; a path that ends in a separator still gives an empty string.
string extractFileName(const string& src)
{
    size_t endPos = src.size();
    size_t start = 0;
    for (size_t i = src.size(); i-- > 0;)
        if (src[i] == '.')
        {
            if (endPos == src.size())
                endPos = i;
        }
        else if (src[i] == '/' || src[i] == '\\')
        {
            start = i + 1;
            break;
        }
    string rez = src.substr(start, endPos - start);
    if (!rez.empty() && rez[rez.size() - 1] == '\"')
        return rez.substr(0, rez.size() - 1);
    return rez;
}

string extractFileName2(const string& src, const bool withExt)
{
    string fileName = src;

    const size_t extSep = fileName.find_last_of('.');
    size_t dirSep = fileName.find_last_of('/');

    if (dirSep == string::npos)
        dirSep = fileName.find_last_of('\\');

    if (extSep != string::npos && !withExt)
        fileName = fileName.substr(0, extSep);

    if (dirSep != string::npos)
        fileName = fileName.substr(dirSep + 1, fileName.size());

    return fileName;
}

string extractFilePath(const string& src)
{
    for (size_t i = src.size(); i-- > 0;)
        if (src[i] == '/' || src[i] == '\\')
        {
            string rez = src.substr(0, i);
            return rez;
        }
    return "";
}

string closeDirPath(const string& src, char delimiter)
{
    if (delimiter == ' ')
        delimiter = getDirSeparator();
    if (src.length() == 0)
        return src;
    if (src[src.length() - 1] == '/' || src[src.length() - 1] == '\\')
        return src;
    return src + delimiter;
}

// extract the filename from a path, check for invalid characters
bool isValidFileName(const string& src)
{
    // A name with nothing in it is not a valid name. This used to pass, because the test below
    // looks for characters that are not allowed and an empty string has none of them. The empty
    // path then travelled all the way to the muxer and came back as an unknown exception, and a
    // path of nothing but spaces was accepted outright.
    //
    // Only the whole path is tested here. extractFileName() below returns an empty string for a
    // path that ends in a separator, and that is not a fault: demux and Blu-ray output are both
    // given a folder. A bare name is an ordinary relative path and is checked as a name.
    if (trimStr(src).empty())
        return false;

    const string filename = extractFileName(src);

    // invalidChars() returns a different regex pattern for Windows or Unix
    const bool isvalid = !(std::regex_search(filename, invalidChars()));
    return isvalid;
}

string trimStr(const string& value)
{
    const char* bufStart = value.c_str();
    const char* bufEnd = bufStart + value.length() - 1;
    const char* chBeg = bufStart;
    const char* chEnd = bufEnd;
    for (; chBeg < bufEnd && (*chBeg == '\n' || *chBeg == '\r' || *chBeg == ' '); chBeg++);
    for (; chEnd >= chBeg && (*chEnd == '\n' || *chEnd == '\r' || *chEnd == ' '); chEnd--);
    return value.substr(chBeg - bufStart, chEnd - chBeg + 1);
}

vector<string> splitQuotedStr(const char* str, const char splitter)
{
    vector<string> rez;
    const char* prevPos = str;
    const char* buf = str;
    bool quoted = false;
    for (; *buf; buf++)
    {
        if (*buf == '"')
            quoted = !quoted;
        if (*buf == splitter && !quoted)
        {
            rez.emplace_back(prevPos, buf - prevPos);
            prevPos = buf + 1;
        }
    }
    if (buf > prevPos)
        rez.emplace_back(prevPos, buf - prevPos);
    return rez;
}

string strToUpperCase(const string& src)
{
    string res = src;

    transform(res.begin(), res.end(), res.begin(), CaseChanger<string>(CaseType::ctUpper));

    return res;
}

string strToLowerCase(const string& src)
{
    string res = src;

    transform(res.begin(), res.end(), res.begin(), CaseChanger<string>(CaseType::ctLower));

    return res;
}

uint32_t my_ntohl(uint32_t val)
{
    const auto* tmp = reinterpret_cast<uint8_t*>(&val);
    return tmp[3] + (tmp[2] << 8) + (tmp[1] << 16) + (tmp[0] << 24);
}

uint16_t my_ntohs(uint16_t val)
{
    const auto* tmp = reinterpret_cast<uint8_t*>(&val);
    return static_cast<uint16_t>(tmp[1] | tmp[0] << 8);
}

char* strnstr(char* s1, const char* s2, const size_t len)
{
    size_t l1 = len;
    const size_t l2 = strlen(s2);
    if (!l2)
        return s1;
    while (l1 >= l2)
    {
        l1--;
        if (!memcmp(s1, s2, l2))
            return s1;
        s1++;
    }
    return nullptr;
}

uint32_t random32()
{
    static std::random_device dev;
    static std::minstd_rand raand(dev());
    return raand();
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace
{
std::vector<wchar_t> mbtwc_wrapper(const int codePage, const char* inputStr, const int inputSize, const int outputSize)
{
    std::vector<wchar_t> multiByteBuf(static_cast<std::size_t>(outputSize));
    MultiByteToWideChar(codePage, 0, inputStr, inputSize, multiByteBuf.data(), outputSize);
    if (multiByteBuf.empty() || multiByteBuf.back() != 0)
    {
        multiByteBuf.push_back(0);
    }
    return multiByteBuf;
}
}  // namespace

std::vector<wchar_t> fromAcp(const char* acpStr, const int sz)
{
    const auto requiredSiz = MultiByteToWideChar(CP_ACP, 0, acpStr, sz, nullptr, 0);
    return mbtwc_wrapper(CP_ACP, acpStr, sz, requiredSiz);
}

// Windows takes a forward slash in a path as a separator, as it does a backslash, except in a path with the
// \\?\ prefix, which it passes on as it is: there a forward slash is part of a name. tsMuxeR joins the parts of the
// paths it makes with one (BDMV/index.bdmv), so a Blu-ray folder could not be written to a path with the prefix, which
// is what a path longer than 260 characters needs. In such a path they are turned into backslashes.
//
// A full path of 248 characters or more (a folder may have 247 without the prefix) is given it here: Windows takes such
// a path with the prefix on every version, Windows 7 too, and without it only on Windows 10 and later with long paths
// switched on; a long meta file, source or output stopped with "The system cannot find the path specified". A path
// with the prefix is used as it is, with no . or .. resolved and no current folder put in front of a relative one, so
// the full path is asked of Windows first; a network path becomes \\?\UNC\server\share\.... Shorter paths, and those
// of the \\.\ device space, are left as they were.
std::string windowsPath(const std::string& path)
{
    if (path.compare(0, 4, R"(\\?\)") == 0)
    {
        std::string p = path;
        std::replace(p.begin(), p.end(), '/', '\\');
        return p;
    }
    constexpr DWORD LONGEST_PLAIN = 247;
    // ** THE DEVICE PREFIX IN MIXED SLASHES IS THE DEVICE PREFIX TOO. ** A path of the device space was known by its
    // prefix written in one kind of slash only. Written with both kinds (\\./ or //.\), a path of 248 characters or
    // more was taken for a network path and given that prefix, and its file could not be opened, where the same path
    // in one kind of slash was opened. It is left as it is, as those are.
    const auto slash = [](const char c) { return c == '\\' || c == '/'; };
    if (path.empty() || (path.size() >= 4 && slash(path[0]) && slash(path[1]) && path[2] == '.' && slash(path[3])))
        return path;
    const std::vector<wchar_t> wide = toWide(path);
    const DWORD needed = GetFullPathNameW(wide.data(), 0, nullptr, nullptr);
    if (needed <= LONGEST_PLAIN + 1)  // the count includes the closing zero
        return path;
    std::vector<wchar_t> full(needed);
    const DWORD len = GetFullPathNameW(wide.data(), needed, full.data(), nullptr);
    if (len == 0 || len >= needed)
        return path;
    std::wstring prefixed;
    // ** A LONG PATH WRITTEN //?/C:/... HAS THE PREFIX ALREADY. ** Windows gives the full path of one back with the
    // prefix in backslashes, and it was taken for a network path and given \\?\UNC\ in front as well: the file "does
    // not exist". It is used as Windows gave it.
    if (len > 3 && full[0] == L'\\' && full[1] == L'\\' && full[2] == L'?' && full[3] == L'\\')
        prefixed.assign(full.data(), len);
    else if (len > 2 && full[0] == L'\\' && full[1] == L'\\')
        prefixed = L"\\\\?\\UNC\\" + std::wstring(full.data() + 2, len - 2);
    else
        prefixed = L"\\\\?\\" + std::wstring(full.data(), len);
    return toUtf8(prefixed.c_str());
}

std::vector<wchar_t> toWide(const std::string& utf8Str)
{
    return toWide(utf8Str.c_str(), static_cast<int>(utf8Str.size()));
}

std::vector<wchar_t> toWide(const char* utf8Str, const int sz)
{
    const auto requiredSiz = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8Str, sz, nullptr, 0);
    if (requiredSiz != 0)
    {
        return mbtwc_wrapper(CP_UTF8, utf8Str, sz, requiredSiz);
    }
    /* utf8Str is not a valid UTF-8 string. try converting it according to the currently active code page in order
     * to keep compatibility with meta files saved by older versions of the GUI which put the file name through
     * QString::toLocal8Bit, which uses the ACP on Windows. */
    return fromAcp(utf8Str, sz);
}

std::string toUtf8(const wchar_t* wideStr)
{
    auto needed = WideCharToMultiByte(CP_UTF8, 0, wideStr, -1, nullptr, 0, nullptr, nullptr);
    needed--;  // includes terminating null byte, needless when returning a std::string.
    std::string s(static_cast<std::size_t>(needed), 0);
    WideCharToMultiByte(CP_UTF8, 0, wideStr, -1, s.data(), needed, nullptr, nullptr);
    return s;
}

std::wstring wideName(const std::string& utf8) { return {toWide(utf8).data()}; }

bool sameFileName(const std::wstring& a, const std::wstring& b)
{
    // a letter and its capital are one UTF-16 unit each, so names of two lengths are two names
    if (a.size() != b.size())
        return false;
    return a.empty() || CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                             static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

std::string systemErrorText(const std::error_code& ec)
{
    if (ec.category() != std::system_category())
        return ec.message();
    // English first, as the library asks; else the system's language
    const DWORD languages[] = {MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT)};
    for (const DWORD language : languages)
    {
        wchar_t text[1024] = {};
        DWORD len = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                   static_cast<DWORD>(ec.value()), language, text, 1023, nullptr);
        while (len > 0 && (text[len - 1] == L'\n' || text[len - 1] == L'\r' || text[len - 1] == L' ')) text[--len] = 0;
        if (len > 0)
            return toUtf8(text);
    }
    return "Windows error " + std::to_string(ec.value());
}
#else
std::string systemErrorText(const std::error_code& ec) { return ec.message(); }
#endif

// ** A DISC FOLDER ON A LONG PATH IS A FOLDER. ** std::filesystem was asked about a folder by the path as it was
// written, and on Windows a long path without the prefix is not found that way: a Blu-ray or DVD folder on such a path
// was "Can't open file", though every file in it could be read. It is asked by the path the files are opened by
// (windowsPath); on other systems by the path as it is.
std::u8string filesystemName(const std::string& utf8Path)
{
#ifdef _WIN32
    const std::string p = windowsPath(utf8Path);
#else
    const std::string& p = utf8Path;
#endif
    return {p.begin(), p.end()};
}
