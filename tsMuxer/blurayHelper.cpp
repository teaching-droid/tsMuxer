// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "blurayHelper.h"

#include <algorithm>
#include <memory>
#include <set>
#include <type_traits>

#include <fs/directory.h>
#include <fs/systemlog.h>
#include <array>

#include "discMeta.h"
#include "iso_writer.h"
#include "muxerManager.h"
#include "pgsStreamReader.h"
#include "srtStreamReader.h"
#include "tsMuxer.h"
#include "vodCoreException.h"

using namespace std;

// The indexes at 0x4E: First Play is movie object 2, Top Menu object 1 and title 1 object 0, all HDMV. The playback
// type of First Play (the top two bits at 0x56) is set in writeBluRayFiles.
uint8_t bdIndexData[] = {
    0x49, 0x4e, 0x44, 0x58, 0x30, 0x32, 0x30, 0x30, 0x00, 0x00, 0x00, 0x4e, 0x00, 0x00, 0x00, 0x00,  // 0x78,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x26, 0x40, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x02, 0x00, 0x00,
    0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,

    0x00, 0x00, 0x01, 0x92, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x01, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x18, 0x00, 0x00, 0x01, 0x7e, 0x49, 0x44, 0x45, 0x58, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x62, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x36, 0x10, 0x13, 0x00, 0x01, 0x54, 0x52, 0x20, 0x30,
    0x2e, 0x30, 0x2e, 0x31, 0x2e, 0x38, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0xff, 0xff, 0x42, 0x20, 0x07, 0x08, 0x08, 0x00,
    0x54, 0x53, 0x00, 0x90, 0x0a, 0x54, 0x52, 0x20, 0x30, 0x2e, 0x30, 0x2e, 0x31, 0x2e, 0x38, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x18, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01, 0x30, 0x30, 0x30,
    0x30, 0x30, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

namespace
{
template <typename Container>
void push_back_raw(std::vector<std::uint8_t>& byteVector, const Container& c, std::false_type)
{
    std::copy(std::begin(c), std::end(c), std::back_inserter(byteVector));
}
template <typename PODType>
void push_back_raw(std::vector<std::uint8_t>& byteVector, const PODType& value, std::true_type)
{
    const auto start = reinterpret_cast<const std::uint8_t*>(&value);
    const auto finish = start + sizeof(value);
    std::copy(start, finish, std::back_inserter(byteVector));
}
template <typename T>
void push_back_raw(std::vector<std::uint8_t>& byteVector, const T& value)
{
    // What std::is_pod said, which C++20 deprecates: trivial, and standard layout
    push_back_raw(byteVector, value, std::bool_constant < std::is_trivial_v<T> && std::is_standard_layout_v < T >> {});
}
using NavigationCommand = std::array<std::uint8_t, 12>;
struct MovieObject
{
    std::vector<NavigationCommand> navigationCommands;
    bool resumeIntentionFlag = true;
    bool menuCallMask = false;
    bool titleSearchMask = false;

    [[nodiscard]] std::vector<std::uint8_t> serialize() const
    {
        std::uint16_t flags = 0;
        flags |= (resumeIntentionFlag << 15);
        flags |= (menuCallMask << 14);
        flags |= (titleSearchMask << 13);

        const auto numOfNavCommands = static_cast<std::uint16_t>(navigationCommands.size());

        std::vector<std::uint8_t> rv;
        rv.reserve(serializedSize());

        push_back_raw(rv, my_htons(flags));
        push_back_raw(rv, my_htons(numOfNavCommands));
        for (auto&& navCmd : navigationCommands)
        {
            std::copy(std::begin(navCmd), std::end(navCmd), std::back_inserter(rv));
        }
        return rv;
    }

    [[nodiscard]] size_t serializedSize() const
    {
        const auto numOfNavCommands = static_cast<std::uint16_t>(navigationCommands.size());
        return (2 * sizeof(std::uint16_t)) /* flags + numOfNavCommands */
               + (numOfNavCommands * std::tuple_size_v<decltype(navigationCommands)::value_type>);
    }
};
enum class BDMV_VersionNumber
{
    Version1,
    Version2,
    Version3
};
std::array<std::uint8_t, 4> getBDMV_VersionNumber(const BDMV_VersionNumber version)
{
    std::array<std::uint8_t, 4> rv = {0x30, 0x31, 0x30, 0x30};  // "0100"
    switch (version)
    {
    case BDMV_VersionNumber::Version2:
        rv[1] = 0x32;
        return rv;
    case BDMV_VersionNumber::Version3:
        rv[1] = 0x33;
        return rv;
    default:
        return rv;
    }
}
std::vector<std::uint8_t> makeBdMovieObjectData(const BDMV_VersionNumber version,
                                                const std::vector<MovieObject>& movieObjects)
{
    constexpr std::array<std::uint8_t, 4> type_indicator = {0x4D, 0x4F, 0x42, 0x4A};  // "MOBJ"
    const auto version_number = getBDMV_VersionNumber(version);
    constexpr std::uint32_t extension_data_start_addr = 0;
    constexpr std::uint32_t reserved_after_length = 0;
    constexpr auto header_reserved_bytes = 28u;

    std::vector<std::uint8_t> rv;
    const auto num_movie_objects = static_cast<std::uint16_t>(movieObjects.size());
    auto payload_length = static_cast<std::uint32_t>(sizeof(reserved_after_length) + sizeof(num_movie_objects));
    constexpr auto header_size = type_indicator.size() + version_number.size() + sizeof(extension_data_start_addr) +
                                 header_reserved_bytes + sizeof(payload_length);

    for (auto&& movieObj : movieObjects)
    {
        payload_length += static_cast<uint32_t>(movieObj.serializedSize());
    }

    rv.reserve(header_size + payload_length);
    push_back_raw(rv, type_indicator);
    push_back_raw(rv, version_number);
    push_back_raw(rv, my_htonl(extension_data_start_addr));
    rv.resize(rv.size() + header_reserved_bytes, 0);
    push_back_raw(rv, my_htonl(payload_length));
    push_back_raw(rv, my_htonl(reserved_after_length));
    push_back_raw(rv, my_htons(num_movie_objects));
    for (auto&& movieObj : movieObjects)
    {
        push_back_raw(rv, movieObj.serialize());
    }

    return rv;
}

NavigationCommand makeBlankPLCommand(std::uint32_t blankPlNum)
{
    NavigationCommand cmd = {0x42, 0x82, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0a};
    blankPlNum = my_htonl(blankPlNum);
    memcpy(cmd.data() + 4, &blankPlNum, sizeof(blankPlNum));
    return cmd;
}

NavigationCommand makeMplsCommand(std::uint32_t mplsNum)
{
    NavigationCommand cmd = {0x42, 0x82, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A};
    mplsNum = my_htonl(mplsNum);
    memcpy(cmd.data() + 4, &mplsNum, sizeof(mplsNum));
    return cmd;
}

NavigationCommand makeNoBlankCommand()
{
    return {0x50, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
}

NavigationCommand makeDefaultTrackCommand(int audioTrackIdx, int subTrackIdx,
                                          const MuxerManager::SubTrackMode subTrackMode)
{
    NavigationCommand cmd = {0x51, 0xC0, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    if (audioTrackIdx >= 0)
    {
        ++audioTrackIdx;  // stream indices in this command are 1-based.
        audioTrackIdx = my_ntohs(static_cast<std::uint16_t>(audioTrackIdx));
        memcpy(cmd.data() + 4, &audioTrackIdx, sizeof(audioTrackIdx));
        cmd[4] &= 0x0f;
        cmd[4] |= 0x80;
    }
    if (subTrackIdx >= 0)
    {
        ++subTrackIdx;
        subTrackIdx = my_ntohs(static_cast<std::uint16_t>(subTrackIdx));
        memcpy(cmd.data() + 6, &subTrackIdx, sizeof(subTrackIdx));
        cmd[6] &= 0x0f;
        cmd[6] |= 0x80;
        // Shown from the start, rather than only its forced captions. Only with a subtitle track to show: without
        // one, this flag set on its own asked a player to switch subtitles on at the start of the disc.
        if (subTrackMode == MuxerManager::SubTrackMode::All)
            cmd[6] |= 0x40;
    }
    return cmd;
}

// The movie objects this program writes: the title's (0), the Top Menu's (1) and First Play's (2)
std::vector<MovieObject> ownMovieObjects(const bool usedBlankPL, const int mplsNum, const int blankNum)
{
    std::vector<MovieObject> movieObjects = {
        {{{0x50, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x00},
          {0x50, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
          usedBlankPL ? makeBlankPLCommand(blankNum) : makeNoBlankCommand(),
          makeMplsCommand(mplsNum),
          {0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}},
        {{{0x50, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x03},
          {0x50, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0xFF, 0xFF},
          {0x48, 0x40, 0x03, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0xFF, 0xFF},
          {0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x00},
          {0x50, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x04},
          {0x50, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00},
          {0x48, 0x40, 0x03, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x00},
          {0x21, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x00},
          {0x21, 0x81, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00}}},
        {{{0x50, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
          {0x50, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01},
          {0x50, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0xFF, 0xFF},
          {0x50, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00},
          {0x21, 0x81, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}}};
    return movieObjects;
}

// ** A TITLE ADDED TO A DISC FOLDER KEEPS THE TITLES THERE. ** A job with --mplsOffset or --m2tsOffset adds its title
// to a disc folder, and wrote index.bdmv and MovieObject.bdmv with that title alone: a disc built one title at a time
// had one title, the one of the last job, and a disc player could not start the titles of the jobs before. The titles
// and movie objects of the folder's index.bdmv and MovieObject.bdmv are now kept with their numbers, so that what
// starts them still finds them, and the job's title is added after them. Of the navigation this program writes, a title
// whose playlist is no longer in the folder is left out. Navigation that cannot be kept (BD-J, another kind of disc,
// files that do not hold together, a disc with the most titles it can have) is replaced, as before, and a warning says
// so.
using IndexEntry = std::array<std::uint8_t, 12>;
struct KeptNavigation
{
    IndexEntry firstPlay{};
    IndexEntry topMenu{};
    std::vector<IndexEntry> titles;
    std::vector<MovieObject> objects;
    bool ownForm = false;         // the navigation this program writes
    std::uint8_t outputMode = 0;  // the 3D flags of the AppInfo
    bool uhdKnown = false;        // a UHD extension as this program writes it: its disc type and dynamic ranges
    std::uint8_t uhdDiscType = 0;
    std::uint8_t uhdRanges = 0;
    std::vector<std::string> leftOut;  // the titles left out, for the message
};

// A title number is at most 999 on a disc; the object number 0xFFFF means none
constexpr size_t MAX_DISC_TITLES = 999;
constexpr size_t MAX_MOVIE_OBJECTS = 0xFFFF;
constexpr size_t MAX_NAVIGATION_FILE = 16 * 1024 * 1024;

// The UHD extension of index.bdmv, up to the disc type byte, as this program writes it
constexpr std::uint8_t UHD_EXTENSION_HEAD[28] = {0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00,
                                                 0x00, 0x01, 0x00, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00, 0x18,
                                                 0x00, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x08};

std::uint32_t readBe32(const std::vector<std::uint8_t>& b, const size_t at)
{
    return (static_cast<std::uint32_t>(b[at]) << 24) | (static_cast<std::uint32_t>(b[at + 1]) << 16) |
           (static_cast<std::uint32_t>(b[at + 2]) << 8) | b[at + 3];
}

std::uint16_t readBe16(const std::vector<std::uint8_t>& b, const size_t at)
{
    return static_cast<std::uint16_t>((b[at] << 8) | b[at + 1]);
}

// The movie object an HDMV entry of index.bdmv starts, or -1 for an entry of another kind (BD-J)
int entryObject(const IndexEntry& e) { return (e[0] >> 6) == 1 ? (e[6] << 8) | e[7] : -1; }

bool sameObject(const MovieObject& a, const MovieObject& b)
{
    return a.navigationCommands == b.navigationCommands && a.resumeIntentionFlag == b.resumeIntentionFlag &&
           a.menuCallMask == b.menuCallMask && a.titleSearchMask == b.titleSearchMask;
}

// The playlist a title object of this program plays (its last play command), or -1 for an object of another form
std::int64_t ownTitlePlaylist(const MovieObject& o)
{
    const auto own = ownMovieObjects(false, 0, 0)[0].navigationCommands;
    const auto& c = o.navigationCommands;
    const auto at = [](const NavigationCommand& p, const size_t i)
    {
        return (static_cast<std::uint32_t>(p[i]) << 24) | (static_cast<std::uint32_t>(p[i + 1]) << 16) |
               (static_cast<std::uint32_t>(p[i + 2]) << 8) | p[i + 3];
    };
    const auto isPlay = [&](const NavigationCommand& p)
    { return p[0] == 0x42 && p[1] == 0x82 && p[2] == 0 && p[3] == 0 && at(p, 8) == 0x0A; };
    if (c.size() < 5 || c.size() > 6 || c[0] != own[0] || c[1] != own[1] || c.back() != own[4])
        return -1;
    if (c.size() == 6 && (c[2][0] != 0x51 || c[2][1] != 0xC0))
        return -1;
    const auto& blank = c[c.size() - 3];
    const auto& play = c[c.size() - 2];
    if ((blank != own[2] && !isPlay(blank)) || !isPlay(play))
        return -1;
    return at(play, 4);
}

// Reads the navigation of index.bdmv (idx) and MovieObject.bdmv (mob) into nav. version is the digit of the version
// this job writes ('1' AVCHD, '2' Blu-ray, '3' UHD). Returns why it cannot be kept, or nothing when it can.
std::string readKeptNavigation(const std::vector<std::uint8_t>& idx, const std::vector<std::uint8_t>& mob,
                               const char version, KeptNavigation& nav)
{
    static const std::string broken = "they do not hold together";
    if (idx.size() < 0x2D || mob.size() < 0x32 || memcmp(idx.data(), "INDX", 4) != 0 ||
        memcmp(mob.data(), "MOBJ", 4) != 0)
        return broken;
    const char want[4] = {'0', version, '0', '0'};
    if (memcmp(idx.data() + 4, want, 4) != 0 || memcmp(mob.data() + 4, want, 4) != 0)
        return "they are made for another kind of disc";
    // index.bdmv: the AppInfo at 0x28, then the indexes
    const std::uint64_t start = readBe32(idx, 8);
    const std::uint64_t extension = readBe32(idx, 12);
    const std::uint64_t appInfo = readBe32(idx, 0x28);
    if (appInfo < 1 || 0x2C + appInfo > start || start + 30 > idx.size())
        return broken;
    const std::uint64_t length = readBe32(idx, start);
    const size_t titles = readBe16(idx, start + 28);
    if (length < 26 + 12 * static_cast<std::uint64_t>(titles) || start + 4 + length > idx.size())
        return broken;
    if (extension != 0 && (extension < start + 4 + length || extension > idx.size()))
        return broken;
    if (extension != 0 && version == '2')
        return "index.bdmv holds data this program does not keep";
    nav.outputMode = idx[0x2C] & 0x60;
    if (version == '3' && extension != 0 && extension + 36 <= idx.size() &&
        std::equal(std::begin(UHD_EXTENSION_HEAD), std::end(UHD_EXTENSION_HEAD), idx.begin() + extension))
    {
        nav.uhdKnown = true;
        nav.uhdDiscType = idx[extension + 28];
        nav.uhdRanges = idx[extension + 30];
    }
    // MovieObject.bdmv: the objects at 0x2C
    if (readBe32(mob, 8) != 0)
        return "MovieObject.bdmv holds data this program does not keep";
    const std::uint64_t mobLength = readBe32(mob, 0x28);
    if (mobLength < 6 || 0x2C + mobLength > mob.size())
        return broken;
    const size_t mobEnd = static_cast<size_t>(0x2C + mobLength);
    const size_t objects = readBe16(mob, 0x30);
    if (objects >= MAX_MOVIE_OBJECTS)
        return "MovieObject.bdmv has the most movie objects a disc can have";
    size_t at = 0x32;
    for (size_t i = 0; i < objects; ++i)
    {
        if (at + 4 > mobEnd)
            return broken;
        const std::uint16_t flags = readBe16(mob, at);
        const size_t commands = readBe16(mob, at + 2);
        if (at + 4 + 12 * commands > mobEnd)
            return broken;
        MovieObject o;
        o.resumeIntentionFlag = (flags >> 15) & 1;
        o.menuCallMask = (flags >> 14) & 1;
        o.titleSearchMask = (flags >> 13) & 1;
        o.navigationCommands.resize(commands);
        for (size_t k = 0; k < commands; ++k)
            std::copy_n(mob.begin() + static_cast<std::ptrdiff_t>(at + 4 + 12 * k), 12,
                        o.navigationCommands[k].begin());
        nav.objects.push_back(std::move(o));
        at += 4 + 12 * commands;
    }
    // The entries: First Play, Top Menu and the titles, each HDMV with an object of the file
    const auto entry = [&](const size_t from)
    {
        IndexEntry e;
        std::copy_n(idx.begin() + static_cast<std::ptrdiff_t>(from), 12, e.begin());
        return e;
    };
    nav.firstPlay = entry(start + 4);
    nav.topMenu = entry(start + 16);
    for (size_t i = 0; i < titles; ++i) nav.titles.push_back(entry(start + 30 + 12 * i));
    bool bdj = (nav.firstPlay[0] >> 6) == 2 || (nav.topMenu[0] >> 6) == 2;
    for (const auto& t : nav.titles) bdj = bdj || (t[0] >> 6) == 2;
    if (bdj)
        return "the disc has BD-J titles or menus";
    if (entryObject(nav.firstPlay) < 0 || entryObject(nav.firstPlay) >= static_cast<int>(objects) ||
        entryObject(nav.topMenu) < 0 || entryObject(nav.topMenu) >= static_cast<int>(objects))
        return broken;
    for (const auto& t : nav.titles)
        if (entryObject(t) < 0 || entryObject(t) >= static_cast<int>(objects))
            return broken;
    if (titles >= MAX_DISC_TITLES)
        return "the disc has the most titles it can have";
    // The navigation this program writes: its own First Play and Top Menu objects, and each title one of its titles
    const auto own = ownMovieObjects(false, 0, 0);
    nav.ownForm = sameObject(nav.objects[entryObject(nav.firstPlay)], own[2]) &&
                  sameObject(nav.objects[entryObject(nav.topMenu)], own[1]);
    for (const auto& t : nav.titles) nav.ownForm = nav.ownForm && ownTitlePlaylist(nav.objects[entryObject(t)]) >= 0;
    return {};
}

// Of the navigation this program writes, the titles whose playlist is no longer in the folder go, and with them the
// objects nothing starts; the objects left are numbered on in their order. Other navigation is kept as it is: its
// objects may start titles and objects by their numbers.
void leaveOutGoneTitles(KeptNavigation& nav, const std::set<std::int64_t>& playlists)
{
    if (!nav.ownForm)
        return;
    std::vector<IndexEntry> titles;
    for (size_t i = 0; i < nav.titles.size(); ++i)
    {
        const std::int64_t playlist = ownTitlePlaylist(nav.objects[entryObject(nav.titles[i])]);
        if (playlists.count(playlist))
            titles.push_back(nav.titles[i]);
        else
            nav.leftOut.push_back("title " + std::to_string(i + 1) + " (" +
                                  strPadLeft(int32ToStr(static_cast<int>(playlist)), 5, '0') + ".mpls)");
    }
    if (nav.leftOut.empty())
        return;
    std::vector<bool> started(nav.objects.size(), false);
    started[entryObject(nav.firstPlay)] = true;
    started[entryObject(nav.topMenu)] = true;
    for (const auto& t : titles) started[entryObject(t)] = true;
    std::vector<int> number(nav.objects.size(), -1);
    std::vector<MovieObject> objects;
    for (size_t i = 0; i < nav.objects.size(); ++i)
        if (started[i])
        {
            number[i] = static_cast<int>(objects.size());
            objects.push_back(nav.objects[i]);
        }
    const auto renumber = [&](IndexEntry& e)
    {
        const int n = number[entryObject(e)];
        e[6] = static_cast<std::uint8_t>(n >> 8);
        e[7] = static_cast<std::uint8_t>(n & 0xFF);
    };
    renumber(nav.firstPlay);
    renumber(nav.topMenu);
    for (auto& t : titles) renumber(t);
    nav.titles = std::move(titles);
    nav.objects = std::move(objects);
}

// The job's title object for navigation another program made: the same playlists and streams, without the registers
// this program's own menus use, which that navigation may use for something else
MovieObject plainTitleObject(const MovieObject& own)
{
    MovieObject o = own;
    o.navigationCommands.clear();
    for (const auto& c : own.navigationCommands)
        if (c[0] == 0x51)  // the default streams
            o.navigationCommands.push_back(c);
        else if (c[0] == 0x42 && c[1] == 0x82)  // a playlist, played from its start
            o.navigationCommands.push_back({0x22, 0x80, 0x00, 0x00, c[4], c[5], c[6], c[7], 0x00, 0x00, 0x00, 0x00});
    o.navigationCommands.push_back(own.navigationCommands.back());
    return o;
}

// index.bdmv with the kept entries and the job's title after them: the header and AppInfo of the job's own (base),
// the indexes, then the job's extension data, moved to their end. A 3D or UHD title of the kept ones stays marked.
std::vector<std::uint8_t> keptIndexData(const std::uint8_t* base, const int baseSize, const KeptNavigation& nav)
{
    std::vector<std::uint8_t> out(base, base + 0x4E);
    out[0x2C] |= nav.outputMode;
    std::vector<IndexEntry> titles = nav.titles;
    IndexEntry added;
    std::copy_n(base + 0x6C, 12, added.begin());
    added[6] = static_cast<std::uint8_t>(nav.objects.size() >> 8);
    added[7] = static_cast<std::uint8_t>(nav.objects.size() & 0xFF);
    titles.push_back(added);
    const auto put32 = [&](const std::uint32_t v)
    {
        for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(v >> s));
    };
    put32(static_cast<std::uint32_t>(26 + 12 * titles.size()));
    out.insert(out.end(), nav.firstPlay.begin(), nav.firstPlay.end());
    out.insert(out.end(), nav.topMenu.begin(), nav.topMenu.end());
    out.push_back(static_cast<std::uint8_t>(titles.size() >> 8));
    out.push_back(static_cast<std::uint8_t>(titles.size() & 0xFF));
    for (const auto& t : titles) out.insert(out.end(), t.begin(), t.end());
    if (base[12] || base[13] || base[14] || base[15])
    {
        const auto at = static_cast<std::uint32_t>(out.size());
        for (int i = 0; i < 4; ++i) out[12 + i] = static_cast<std::uint8_t>(at >> (24 - 8 * i));
        out.insert(out.end(), base + 0x78, base + baseSize);
        if (nav.uhdKnown && baseSize >= 0x78 + 36)
        {
            out[at + 28] = (std::max)(out[at + 28], nav.uhdDiscType);
            out[at + 30] |= nav.uhdRanges;
        }
    }
    return out;
}

// A navigation file of the disc folder, whole; nothing when it cannot be read or is too big for one
std::vector<std::uint8_t> readNavigationFile(const std::string& name)
{
    std::vector<std::uint8_t> data;
    File f;
    if (!f.open(name.c_str(), File::ofRead))
        return data;
    const int64_t size = f.size();
    if (size > 0 && size <= static_cast<int64_t>(MAX_NAVIGATION_FILE))
    {
        data.resize(static_cast<size_t>(size));
        if (f.read(data.data(), static_cast<uint32_t>(size)) != size)
            data.clear();
    }
    f.close();
    return data;
}

// The navigation of the disc folder the job adds its title to, read into nav. False when there is none to keep (the
// job's own is written then, as for a new disc): no index.bdmv, or one that cannot be kept, which a warning names.
bool keepNavigation(const std::string& folder, const char version, const int mplsNum, KeptNavigation& nav)
{
    const std::string bdmv = toNativeSeparators(folder + "/BDMV/");
    if (!fileExists(bdmv + "index.bdmv"))
        return false;
    std::string why;
    if (!fileExists(bdmv + "MovieObject.bdmv"))
        why = "MovieObject.bdmv is not there";
    else
    {
        const auto idx = readNavigationFile(bdmv + "index.bdmv");
        const auto mob = readNavigationFile(bdmv + "MovieObject.bdmv");
        why = idx.empty() || mob.empty() ? "they cannot be read" : readKeptNavigation(idx, mob, version, nav);
    }
    const std::string playlist = strPadLeft(int32ToStr(mplsNum), 5, '0') + ".mpls";
    if (!why.empty())
    {
        LTRACE(LT_WARN, 2,
               "Warning: the titles of index.bdmv and MovieObject.bdmv in "
                   << folder << " are not kept, as " << why << ": the disc has one title, which plays " << playlist
                   << ". The playlists there stay in the folder. With --no-navigation a job leaves index.bdmv and "
                      "MovieObject.bdmv as they are.");
        return false;
    }
    std::set<std::int64_t> playlists;
    std::vector<std::string> names;
    findFiles(toNativeSeparators(bdmv + "PLAYLIST/"), "*", &names, false);
    for (const auto& n : names)
    {
        const std::string stem = n.substr(0, n.find('.'));
        if (stem.size() == 5 &&
            std::all_of(stem.begin(), stem.end(), [](const char c) { return c >= '0' && c <= '9'; }))
            playlists.insert(strToInt32(stem.c_str()));
    }
    leaveOutGoneTitles(nav, playlists);
    if (!nav.leftOut.empty())
    {
        std::string list;
        for (const auto& t : nav.leftOut) list += (list.empty() ? "" : ", ") + t;
        LTRACE(LT_INFO, 2, "Left out of index.bdmv, as their playlists are no longer in the folder: " << list << ".");
    }
    const size_t n = nav.titles.size();
    LTRACE(LT_INFO, 2,
           "Title " << n + 1 << " of the disc plays " << playlist
                    << (n == 0   ? std::string(".")
                        : n == 1 ? std::string(", after the title already there.")
                                 : ", after the " + std::to_string(n) + " titles already there."));
    return true;
}

bool writeBdMovieObjectData(const MuxerManager& muxer, AbstractOutputStream* file, const std::string& prefix,
                            const DiskType diskType, const bool usedBlankPL, const int mplsNum, const int blankNum,
                            const KeptNavigation* kept)
{
    std::vector<MovieObject> movieObjects = ownMovieObjects(usedBlankPL, mplsNum, blankNum);

    BDMV_VersionNumber num = BDMV_VersionNumber::Version1;
    if (diskType == DiskType::BLURAY)
    {
        num = isV3() ? BDMV_VersionNumber::Version3 : BDMV_VersionNumber::Version2;
    }
    const auto defaultAudioIdx = muxer.getDefaultAudioTrackIdx();
    // Set only when a subtitle track is marked default. It used to be read uninitialised when none was, with only an
    // audio track marked: whatever the stack held decided whether the disc switched subtitles on at its start.
    MuxerManager::SubTrackMode mode = MuxerManager::SubTrackMode::Forced;
    const auto defaultSubIdx = muxer.getDefaultSubTrackIdx(mode);
    if (defaultAudioIdx != -1 || defaultSubIdx != -1)
    {
        auto&& navCmds = movieObjects[0].navigationCommands;
        movieObjects[0].navigationCommands.insert(std::begin(navCmds) + 2,
                                                  makeDefaultTrackCommand(defaultAudioIdx, defaultSubIdx, mode));
    }
    if (kept)
    {
        // the kept objects, and the job's title object after them (see keptIndexData)
        std::vector<MovieObject> objects = kept->objects;
        objects.push_back(kept->ownForm ? movieObjects[0] : plainTitleObject(movieObjects[0]));
        movieObjects = std::move(objects);
    }
    const auto objectData = makeBdMovieObjectData(num, movieObjects);
    if (!file->open((prefix + "BDMV/MovieObject.bdmv").c_str(), File::ofWrite))
    {
        delete file;
        THROW(ERR_CANT_CREATE_FILE, "Can't create file " << (prefix + "BDMV/MovieObject.bdmv"))
    }

    file->write(objectData);
    file->close();
    if (!file->open((prefix + "BDMV/BACKUP/MovieObject.bdmv").c_str(), File::ofWrite))
    {
        delete file;
        THROW(ERR_CANT_CREATE_FILE, "Can't create file " << (prefix + "BDMV/BACKUP/MovieObject.bdmv"))
    }
    file->write(objectData);
    file->close();
    delete file;
    return true;
}
}  // namespace

// ------------------------- BlurayHelper ---------------------------

BlurayHelper::BlurayHelper() : m_dt(), m_isoWriter(nullptr) {}

// The image is finished by close(), which the mux calls before it reports success. Here it is only a last resort,
// as when the mux fails part way: a refusal while finishing cannot leave a destructor, and it used to end the
// program on the spot without a word.
BlurayHelper::~BlurayHelper()
{
    try
    {
        close();
    }
    catch (const std::exception& e)
    {
        LTRACE(LT_ERROR, 2, e.what());
    }
    catch (const VodCoreException& e)
    {
        LTRACE(LT_ERROR, 2, e.m_errStr);
    }
}

void BlurayHelper::close()
{
    if (m_isoWriter)
    {
        LTRACE(LT_INFO, 2, "Finalize ISO disk");
        // Finalise through close() rather than leaving it to the destructor. Finalising can refuse,
        // and a refusal thrown out of a destructor cannot be reported: it either ends the process
        // where it stands, with nothing on stdout or stderr, or it is swallowed and the run says it
        // succeeded over an image no reader will open. Both were measured. The writer is handed to
        // a unique_ptr first, so it is destroyed either way.
        const std::unique_ptr<IsoWriter> writer(m_isoWriter);
        m_isoWriter = nullptr;
        writer->close();
    }
}

bool BlurayHelper::open(const string& dst, const DiskType dt, const int64_t diskSize, const int extraISOBlocks,
                        const bool useReproducibleIsoHeader, const int layerBreakGuardMB,
                        const std::vector<int>& layerBreakLbns, const int layerBreakGuardBeforeMB,
                        const int64_t discBytes, const bool defaultGuard)
{
    m_dstPath = toNativeSeparators(dst);

    m_dt = dt;
    string fileExt = extractFileExt(m_dstPath);
    fileExt = unquoteStr(strToUpperCase(fileExt));
    if (fileExt == "ISO")
    {
        m_isoWriter = new IsoWriter(useReproducibleIsoHeader ? IsoHeaderData::reproducible() : IsoHeaderData::normal());
        // --layer-break-guard-before on its own asks for a guard too: one that is only before the break. It was
        // ignored without a word, as only --layer-break-guard switched the guard on.
        const int afterMB = layerBreakGuardMB < 0 && layerBreakGuardBeforeMB >= 0 ? 0 : layerBreakGuardMB;
        // Layer break(s) in absolute image sectors: the ones given, or those of the disc --disc-size names (its
        // sectors split over its layers, as the window's disc table has them), or the break of a BD-R DL. With
        // --disc-size=bd100 and no breaks given the guard went at half a BD50, which is not a layer change on a
        // 100 GB disc.
        std::vector<int> breaks = layerBreakLbns;
        if (afterMB >= 0 && breaks.empty())
        {
            std::string warning, error;
            breaks = defaultLayerBreaks(discBytes, warning, error);
            // The guard given by default says nothing here: a disc of one layer, or one whose breaks are not known,
            // has no break for it, and an image that crosses one is told so when it is finished (IsoWriter::close).
            if (defaultGuard && !error.empty())
                breaks.clear();
            else if (!error.empty())
                THROW(ERR_USAGE, error)
            if (!warning.empty() && !defaultGuard)
                LTRACE(LT_WARN, 2, warning);
            std::string list;
            for (const int b : breaks) list += (list.empty() ? "" : ",") + std::to_string(b);
            // The option given is named: with --layer-break-guard-before alone, the warning of a single layer disc
            // named the other one.
            if (!defaultGuard && breaks.empty())
                LTRACE(LT_WARN, 2,
                       "Warning: a single layer disc has no layer break, so "
                           << (layerBreakGuardMB < 0 ? "--layer-break-guard-before" : "--layer-break-guard")
                           << " is not applied.");
            else if (!defaultGuard)
                LTRACE(LT_INFO, 2,
                       "Layer break guard at sector(s) " << list
                                                         << (discBytes > 0 ? ", the break(s) of the disc size"
                                                                           : ", the break of a BD-R DL (50 GB); "
                                                                             "give --disc-size or "
                                                                             "--layer-break-lbn for another "
                                                                             "disc")
                                                         << ".");
        }
        if (afterMB >= 0 && !breaks.empty())
        {
            m_isoWriter->setLayerBreakPoints(breaks);
            m_isoWriter->setDefaultGuard(defaultGuard);
            const int afterSectors = static_cast<int>(static_cast<int64_t>(afterMB) * 1024 * 1024 / SECTOR_SIZE);
            if (layerBreakGuardBeforeMB >= 0)
                m_isoWriter->setLayerBreakGuard(
                    static_cast<int>(static_cast<int64_t>(layerBreakGuardBeforeMB) * 1024 * 1024 / SECTOR_SIZE),
                    afterSectors);
            else
                m_isoWriter->setLayerBreakGuard(afterSectors);
        }
        // The metadata mirror goes at the end of layer 0 of an image that reaches it: the first break given, or the
        // first of the disc the size names, or that of a BD-R DL. A disc of one layer, or of a size whose breaks are
        // not known, keeps the mirror behind the data.
        std::vector<int> mirrorBreaks = layerBreakLbns;
        if (mirrorBreaks.empty())
        {
            std::string warning, error;
            mirrorBreaks = defaultLayerBreaks(discBytes, warning, error);
        }
        if (!mirrorBreaks.empty())
            m_isoWriter->setMetadataMirrorBreak(mirrorBreaks.front());
        return m_isoWriter->open(m_dstPath, diskSize, extraISOBlocks);
    }
    // A FOLDER destination. The guard works by writing zeros at particular sector positions and only
    // the ISO writer places sectors, so there is nothing here for it to act on. That is the shape of
    // the feature rather than a defect. The defect was staying silent about it: the option parses, the
    // mux succeeds, and the disc is burned without the guard the user asked for. The interface already
    // greys these out for folder output, so this catches a meta file or a command line.
    if (!defaultGuard && (layerBreakGuardMB >= 0 || layerBreakGuardBeforeMB >= 0))
        LTRACE(LT_WARN, 2,
               "Warning: --layer-break-guard applies to an .iso destination and is being ignored, because "
               "this mux writes a folder and only a disc image has sector positions to reserve. Author the "
               "folder as now, then run it through BDMV folder to ISO, where the guard is applied.");
    m_dstPath = closeDirPath(m_dstPath, getDirSeparator());
    return true;
}

void BlurayHelper::createBluRayDirs() const
{
    if (m_dt == DiskType::BLURAY)
    {
        if (m_isoWriter)
        {
            m_isoWriter->createDir("BDMV/META");
            m_isoWriter->createDir("BDMV/BDJO");
            m_isoWriter->createDir("BDMV/JAR");
            m_isoWriter->createDir("BDMV/BACKUP/BDJO");
            m_isoWriter->createDir("BDMV/BACKUP/JAR");
        }
        else
        {
            createDir(m_dstPath + toNativeSeparators("BDMV/META"), true);
            createDir(m_dstPath + toNativeSeparators("BDMV/BDJO"), true);
            createDir(m_dstPath + toNativeSeparators("BDMV/JAR"), true);
            createDir(m_dstPath + toNativeSeparators("BDMV/BACKUP/BDJO"), true);
            createDir(m_dstPath + toNativeSeparators("BDMV/BACKUP/JAR"), true);
        }
    }

    if (m_isoWriter)
    {
        m_isoWriter->createDir("CERTIFICATE/BACKUP");
        m_isoWriter->createDir("BDMV/AUXDATA");

        m_isoWriter->createDir("BDMV/CLIPINF");
        m_isoWriter->createDir("BDMV/PLAYLIST");
        m_isoWriter->createDir("BDMV/STREAM");
        m_isoWriter->createDir("BDMV/BACKUP/CLIPINF");
        m_isoWriter->createDir("BDMV/BACKUP/PLAYLIST");
    }
    else
    {
        createDir(m_dstPath + toNativeSeparators("CERTIFICATE/BACKUP"), true);
        createDir(m_dstPath + toNativeSeparators("BDMV/AUXDATA"), true);

        createDir(m_dstPath + toNativeSeparators("BDMV/CLIPINF"), true);
        createDir(m_dstPath + toNativeSeparators("BDMV/PLAYLIST"), true);
        createDir(m_dstPath + toNativeSeparators("BDMV/STREAM"), true);
        createDir(m_dstPath + toNativeSeparators("BDMV/BACKUP/CLIPINF"), true);
        createDir(m_dstPath + toNativeSeparators("BDMV/BACKUP/PLAYLIST"), true);
    }
}

bool BlurayHelper::writeBluRayFiles(const MuxerManager& muxer, const bool usedBlankPL, const int mplsNum,
                                    const int blankNum, const bool stereoMode, const std::string& addTo) const
{
    int fileSize = sizeof(bdIndexData);
    const string prefix = m_isoWriter ? "" : m_dstPath;
    AbstractOutputStream* file;
    if (m_isoWriter)
        file = m_isoWriter->createFile();
    else
        file = new File();

    if (m_dt == DiskType::BLURAY)
    {
        if (isV3())
        {
            bdIndexData[5] = '3';
            fileSize = 0x9C;         // add 36 bytes for UHD data extension
            bdIndexData[15] = 0x78;  // start address of UHD data extension

            // UHD data extension
            uint8_t* V3metaData = bdIndexData + 0x78;
            static constexpr char metaData[37] =
                "\x00\x00\x00\x20\x00\x00\x00\x18\x00\x00\x00\x01"
                "\x00\x03\x00\x01\x00\x00\x00\x18\x00\x00\x00\x0C"
                "\x00\x00\x00\x08\x20\x00\x00\x00\x00\x00\x00\x00";
            for (int i = 0; i < 36; i++) V3metaData[i] = metaData[i];

            // 4K => 66/100 GB Disk, 109 MB/s Recording_Rate
            if (is4K())
                bdIndexData[0x94] = 0x51;
            // include HDR flags
            bdIndexData[0x96] = (V3_flags & 0x1e);
            // no HDR10 detected => SDR flag, for SDR HEVC video. A disc without HEVC sets none, as its playlists
            // name no dynamic range (MPLSParser::composeUHD_metadata): H.264 on a UHD disc does not set it.
            if (bdIndexData[0x96] == 0 && muxer.getHevcFound())
                bdIndexData[0x96] = 1;
        }
        else  // V2 Blu-ray
        {
            bdIndexData[5] = '2';
            fileSize = 0x78;
        }
    }
    else
    {
        bdIndexData[5] = '1';
        bdIndexData[15] = 0x78;
    }
    bdIndexData[0x2c] = stereoMode ? 0x60 : 0;  // set initial_output_mode_preference and SS_content_exist_flag
    // First Play is a movie (playback type 0) on a Blu-ray, as discs mark it; it was interactive (1), the type of a
    // Top Menu. AVCHD keeps 1, which is what camcorder discs write.
    bdIndexData[0x56] = m_dt == DiskType::BLURAY ? 0x00 : 0x40;

    KeptNavigation kept;
    const bool keep = !addTo.empty() && keepNavigation(addTo, static_cast<char>(bdIndexData[5]), mplsNum, kept);
    const std::vector<std::uint8_t> indexData = keep ? keptIndexData(bdIndexData, fileSize, kept)
                                                     : std::vector<std::uint8_t>(bdIndexData, bdIndexData + fileSize);

    if (!file->open((prefix + "BDMV/index.bdmv").c_str(), AbstractOutputStream::ofWrite))
    {
        delete file;
        THROW(ERR_CANT_CREATE_FILE, "Can't create file " << (prefix + "BDMV/index.bdmv"))
    }
    file->write(indexData);
    file->close();

    if (!file->open((prefix + "BDMV/BACKUP/index.bdmv").c_str(), File::ofWrite))
    {
        delete file;
        THROW(ERR_CANT_CREATE_FILE, "Can't create file " << (prefix + "BDMV/BACKUP/index.bdmv"))
    }
    file->write(indexData);
    file->close();

    return writeBdMovieObjectData(muxer, file, prefix, m_dt, usedBlankPL, mplsNum, blankNum, keep ? &kept : nullptr);
}

bool BlurayHelper::createCLPIFile(TSMuxer* muxer, int clpiNum, bool doLog) const
{
    static constexpr int CLPI_BUFFER_SIZE = 1024 * 1024;
    auto clpiBuffer = new uint8_t[CLPI_BUFFER_SIZE];
    CLPIParser clpiParser;
    string version_number;
    clpiParser.version_number[0] = '0';
    clpiParser.version_number[1] = m_dt == DiskType::BLURAY ? (isV3() ? '3' : '2') : '1';
    clpiParser.version_number[2] = '0';
    clpiParser.version_number[3] = '0';
    clpiParser.version_number[4] = 0;

    clpiParser.clip_stream_type = 1;  // AV stream
    clpiParser.isDependStream = muxer->isSubStream();
    if (clpiParser.isDependStream)
        clpiParser.application_type = 8;  // Sub TS for a sub-path of MPEG-4 MVC Dependent view
    else
        clpiParser.application_type = 1;  // 1 - Main TS for a main-path of Movie
    clpiParser.is_ATC_delta = false;
    clpiParser.pcr_pid = static_cast<uint16_t>(muxer->getPcrPid());
    if (doLog)
    {
        if (m_dt == DiskType::BLURAY)
        {
            LTRACE(LT_INFO, 2, "Creating Blu-ray stream info and seek index");
        }
        else
        {
            LTRACE(LT_INFO, 2, "Creating AVCHD stream info and seek index");
        }
    }

    PIDListMap pidList = muxer->getPidList();
    for (const auto& [pid, si] : pidList)
    {
        CLPIStreamInfo streamInfo(si);
        clpiParser.m_streamInfo.insert(make_pair(streamInfo.streamPID, streamInfo));
    }
    vector<uint32_t> packetCount = muxer->getMuxedPacketCnt();
    vector<int64_t> firstPts = muxer->getFirstPts();
    vector<int64_t> lastPts = muxer->getLastPts();

    for (size_t i = 0; i < muxer->splitFileCnt(); i++)
    {
        if (muxer->isInterleaveMode())
            clpiParser.interleaveInfo = muxer->getInterleaveInfo(i);

        clpiParser.TS_recording_rate = muxer->discRecordingRate() / 8;

        clpiParser.number_of_source_packets = packetCount[i];
        clpiParser.presentation_start_time = static_cast<uint32_t>(firstPts[i] / 2);
        clpiParser.presentation_end_time = static_cast<uint32_t>(lastPts[i] / 2);
        clpiParser.m_clpiNum = i;

        int fileLen = clpiParser.compose(clpiBuffer, CLPI_BUFFER_SIZE);

        string prefix = m_isoWriter ? "" : m_dstPath;
        AbstractOutputStream* file;
        if (m_isoWriter)
            file = m_isoWriter->createFile();
        else
            file = new File();

        string dstDir = string("BDMV") + getDirSeparator() + string("CLIPINF") + getDirSeparator();
        string clipName = extractFileName(muxer->getFileNameByIdx(i));
        if (!file->open((prefix + dstDir + clipName + ".clpi").c_str(), File::ofWrite))
        {
            delete[] clpiBuffer;
            delete file;
            THROW(ERR_CANT_CREATE_FILE, "Can't create file " << (prefix + dstDir + clipName + ".clpi"))
        }
        if (file->write(clpiBuffer, fileLen) != fileLen)
        {
            file->close();
            delete[] clpiBuffer;
            delete file;
            THROW(ERR_CANT_CREATE_FILE, "Can't write file " << (prefix + dstDir + clipName + ".clpi"))
        }
        file->close();

        dstDir = string("BDMV") + getDirSeparator() + string("BACKUP") + getDirSeparator() + string("CLIPINF") +
                 getDirSeparator();
        if (!file->open((prefix + dstDir + clipName + ".clpi").c_str(), File::ofWrite))
        {
            delete[] clpiBuffer;
            delete file;
            THROW(ERR_CANT_CREATE_FILE, "Can't create file " << (prefix + dstDir + clipName + ".clpi"))
        }
        if (file->write(clpiBuffer, fileLen) != fileLen)
        {
            file->close();
            delete[] clpiBuffer;
            delete file;
            THROW(ERR_CANT_CREATE_FILE, "Can't write file " << (prefix + dstDir + clipName + ".clpi"))
        }
        file->close();
        delete file;
    }
    delete[] clpiBuffer;
    return true;
}

const PMTStreamInfo* streamByIndex(const int index, const PIDListMap& pidList)
{
    for (const auto& [pid, si] : pidList)
    {
        const PMTStreamInfo& stream = si;
        if (stream.m_codecReader->getStreamIndex() == index)
            return &stream;
    }
    return nullptr;
}

bool BlurayHelper::createMPLSFile(TSMuxer* mainMuxer, TSMuxer* subMuxer, int autoChapterLen,
                                  const vector<double>& customChapters, DiskType dt, int mplsOffset,
                                  bool isMvcBaseViewR) const
{
    int64_t firstPts = *(mainMuxer->getFirstPts().begin());
    int64_t lastPts = *(mainMuxer->getLastPts().rbegin());
    // --cut-pictures=cover: the clip of a cut begins at the key picture before --cut-start and ends with the pictures
    // decoded before --cut-end, and the playlist plays it from the first picture shown at or after the one to the first
    // shown at or after the other, as a Blu-ray playlist plays a part of a clip. The chapters of the cut are times from
    // --cut-start, which is after the start of the clip.
    if (mainMuxer->getCutPlayFromPts() > firstPts && mainMuxer->getCutPlayFromPts() < lastPts)
        firstPts = mainMuxer->getCutPlayFromPts();
    if (mainMuxer->getCutPlayToPts() > firstPts && mainMuxer->getCutPlayToPts() < lastPts)
        lastPts = mainMuxer->getCutPlayToPts();
    const int64_t chapterOrigin = mainMuxer->getChapterOriginPts() >= 0 ? mainMuxer->getChapterOriginPts() : firstPts;

    int bufSize = 1024 * 100;
    auto mplsBuffer = new uint8_t[bufSize];
    MPLSParser mplsParser;
    mplsParser.m_m2tsOffset = mainMuxer->getFirstFileNum();
    mplsParser.PlayList_playback_type = 1;
    mplsParser.ref_to_STC_id = 0;
    mplsParser.IN_time = static_cast<uint32_t>(firstPts / 2);
    mplsParser.OUT_time = static_cast<uint32_t>(lastPts / 2);
    mplsParser.mvc_base_view_r = isMvcBaseViewR;

    if (customChapters.empty())
    {
        mplsParser.m_chapterLen = autoChapterLen;
    }
    else
    {
        // ** A CHAPTER THAT GETS NO MARK OF ITS OWN IS NAMED. **
        // A chapter after the end of the title, and one on the same tick of the playlist's clock as the chapter before
        // it, got no mark of its own without a word. They still get none, and a warning says so.
        const double titleEnd = static_cast<double>(mplsParser.OUT_time - chapterOrigin / 2) / 45000.0;
        bool lastAtStart = true;
        for (auto& i : customChapters)
        {
            // Checked before it becomes a 32-bit count of 1/45,000 s. A time of 26.5 hours or more is past
            // the end of any playlist, and it used to wrap round to a mark near the start (26:30:48.718
            // became 0:05). A time before the start, or one that is not a number, gets no mark either.
            const double ticks = i * 45000.0;
            const bool pastEnd = ticks >= 4294967296.0;
            if (!(ticks >= 0.0 && ticks < 4294967296.0) && !pastEnd)
                continue;
            // On the clip's clock; one before the start of the playlist (the chapter playing at a --cut-start, when the
            // playlist starts after it) is at the start
            const int64_t given = pastEnd ? 0 : static_cast<int64_t>(ticks) + chapterOrigin / 2;
            const int64_t mark = (std::max)(given, static_cast<int64_t>(mplsParser.IN_time));
            if (pastEnd || mark > mplsParser.OUT_time)
            {
                LTRACE(LT_WARN, 2,
                       "Warning: the chapter at " << floatToTime(i) << " is after the end of the title ("
                                                  << floatToTime(titleEnd) << ") and is left out.");
                continue;
            }
            // The list is in time order with no time twice, but two times a few microseconds apart become one tick of
            // the playlist's clock: they gave two marks at one time, which a player shows as an empty chapter. Two
            // chapters before the start of the playlist are at its start, as said above, with no word.
            const bool atStart = given < static_cast<int64_t>(mplsParser.IN_time);
            if (mplsParser.m_marks.empty() || mplsParser.m_marks.back().m_markTime != mark)
                mplsParser.m_marks.emplace_back(-1, static_cast<uint32_t>(mark));
            else if (!atStart && !lastAtStart)
                LTRACE(LT_WARN, 2,
                       "Warning: the chapter at " << floatToTime(i)
                                                  << " falls on the same tick of the playlist's clock (1/45000 s) as "
                                                     "the one before it, and the two become one chapter mark.");
            lastAtStart = atStart;
        }
        // A title begins with a mark, as Blu-ray titles do: a list whose first time is after the start, such as
        // 5;10, left the part before it in no chapter. The times given are kept as they are.
        if (!mplsParser.m_marks.empty() && mplsParser.m_marks.front().m_markTime != mplsParser.IN_time)
            mplsParser.m_marks.emplace(mplsParser.m_marks.begin(), -1, mplsParser.IN_time);
    }
    // Counted before the mux from the length the sources state (refuseTooManyMarks in main); a length stated wrong
    // still stops here with the reason, not in the playlist's buffer with "Bitstream exception"
    if (mplsParser.m_marks.size() > 999)
    {
        delete[] mplsBuffer;
        THROW(ERR_USAGE, "A Blu-ray playlist holds at most 999 chapter marks, and the chapters within the title are "
                             << mplsParser.m_marks.size() << ". Give fewer chapters.")
    }
    mplsParser.PlayItem_random_access_flag = false;
    PIDListMap pidList = mainMuxer->getPidList();
    PIDListMap pidListMVC;
    if (subMuxer)
        pidListMVC = subMuxer->getPidList();

    // The eyes of a stereo subtitle and the aligned subtitles are muxed as streams of their own, and are named only by
    // the 3D table entry of the subtitle they belong to: they are no entries of the PG list
    std::set<int> hangingStreams;
    bool hasSecondaryVideo = false;
    for (auto& [index, si] : pidList)
    {
        if (const auto pg = dynamic_cast<PGSStreamReader*>(si.m_codecReader))
        {
            if (pg->isSSPG)
                hangingStreams.insert({pg->leftEyeSubStreamIdx, pg->rightEyeSubStreamIdx});
            hangingStreams.insert({pg->alignedSubStreamIdx[0], pg->alignedSubStreamIdx[1]});
        }
        if (si.isSecondary && si.m_codecReader && si.m_codecReader->getCodecInfo().programName[0] == 'V')
            hasSecondaryVideo = true;
    }
    // ** A UHD PLAYLIST CLOSES THE PICTURE-IN-PICTURE BUTTONS. **
    // The playlist of a UHD disc does not allow the user operations that switch the picture-in-picture video on or
    // change it, and no navigation command of the disc switches it on. A picture-in-picture video was still written
    // without a word. Now this is said once.
    if (hasSecondaryVideo && isV3())
        LTRACE(LT_WARN, 2,
               "Warning: on a UHD disc the viewer cannot switch on the picture-in-picture video: the playlist does "
               "not allow the picture-in-picture buttons.");
    hangingStreams.erase(-1);
    for (auto& [index, si] : pidList)
    {
        mplsParser.m_streamInfo.emplace_back(si);
        MPLSStreamInfo& info = *mplsParser.m_streamInfo.rbegin();
        auto pgStream = dynamic_cast<PGSStreamReader*>(si.m_codecReader);
        if (pgStream)
        {
            info.hangsOffEntry = hangingStreams.count(pgStream->getStreamIndex()) > 0;
            info.isPiP = pgStream->isPiP && !info.hangsOffEntry;
            if (info.isPiP && !hasSecondaryVideo)
                LTRACE(LT_WARN, 2,
                       "Warning: the picture-in-picture subtitle written with PID 0x"
                           << std::hex << si.m_pid << std::dec
                           << " is left out of the playlist. The picture-in-picture video it belongs to is not "
                              "muxed, so no player could show it.");
            for (int k = 0; k < 2; ++k)
            {
                bool isSecondary = false;
                const PMTStreamInfo* as = streamByIndex(pgStream->alignedSubStreamIdx[k], pidList);
                if (!as)
                {
                    as = streamByIndex(pgStream->alignedSubStreamIdx[k], pidListMVC);
                    isSecondary = as != nullptr;
                }
                if (as)
                {
                    MPLSStreamInfo::AlignedRef& ref = k == 0 ? info.topAS : info.bottomAS;
                    ref.pid = as->m_pid;
                    ref.type = isSecondary ? 2 : 1;
                    ref.offsetId = pgStream->alignedOffset[k];
                }
            }
            info.offsetId = pgStream->getOffsetId();
            info.SS_PG_offset_sequence_id = pgStream->ssPGOffset;
            info.isSSPG = pgStream->isSSPG;
            if (info.isSSPG)
            {
                bool isSecondary = false;
                const PMTStreamInfo* left = streamByIndex(pgStream->leftEyeSubStreamIdx, pidList);
                if (!left)
                {
                    left = streamByIndex(pgStream->leftEyeSubStreamIdx, pidListMVC);
                    isSecondary = true;
                }
                if (left)
                {
                    info.leftEye = new MPLSStreamInfo(*left);
                    if (isSecondary)
                        info.leftEye->type = 2;  // ref to subclip
                }

                isSecondary = false;
                const PMTStreamInfo* right = streamByIndex(pgStream->rightEyeSubStreamIdx, pidList);
                if (!right)
                {
                    right = streamByIndex(pgStream->rightEyeSubStreamIdx, pidListMVC);
                    isSecondary = true;
                }
                if (right)
                {
                    info.rightEye = new MPLSStreamInfo(*right);
                    if (isSecondary)
                        info.rightEye->type = 2;  // ref to subclip
                }
            }
        }
        // a text subtitle drawn into PGS: its 3d-plane= (SRTStreamReader::setOffsetId)
        else if (const auto srtStream = dynamic_cast<SRTStreamReader*>(si.m_codecReader))
            info.offsetId = srtStream->getOffsetId();
    }
    // A second video without "secondary" on its line is written as a second primary video, which a player does not
    // show over the first, while a picture-in-picture video of a disc playlist is listed as "Secondary: 1". That was
    // said nowhere. The first (PID 0x1011) is the main video; the PIDs of the others are named.
    {
        std::string extra;
        bool first = true;
        for (const auto& [index, si] : pidList)
        {
            if (!si.m_codecReader || si.m_codecReader->getCodecInfo().programName[0] != 'V' ||
                si.m_streamType == StreamType::VIDEO_MVC || si.isSecondary || si.isDvEnhancement)
                continue;
            if (!first)
            {
                std::ostringstream pid;
                pid << "0x" << std::hex << si.m_pid;
                extra += (extra.empty() ? "" : ", ") + pid.str();
            }
            first = false;
        }
        if (!extra.empty())
            LTRACE(LT_WARN, 2,
                   "Warning: the video with PID " << extra
                                                  << " is muxed as a second primary video, which a player does not "
                                                     "show as a picture-in-picture. Give \"secondary\" on its line "
                                                     "to mux it as a picture-in-picture video.");
    }
    if (subMuxer)
    {
        mplsParser.isDependStreamExist = true;
        for (const auto& [pid, si] : pidListMVC)
        {
            MPLSStreamInfo data(si);
            data.type = 2;  // Identify an elementary stream of the Clip used by a SubPath with SubPath_type set to
                            // 2,3,4,5,6,8 or 9
            mplsParser.m_streamInfoMVC.push_back(data);
        }
    }

    if (dt == DiskType::BLURAY)
    {
        LTRACE(LT_INFO, 2, "Creating Blu-ray playlist");
    }
    else
    {
        LTRACE(LT_INFO, 2, "Creating AVCHD playlist");
    }
    int fileLen = mplsParser.compose(mplsBuffer, bufSize, dt);

    string prefix = m_isoWriter ? "" : m_dstPath;
    AbstractOutputStream* file;
    if (m_isoWriter)
        file = m_isoWriter->createFile();
    else
        file = new File();

    string dstDir = string("BDMV") + getDirSeparator() + string("PLAYLIST") + getDirSeparator();
    if (!file->open((prefix + dstDir + strPadLeft(int32ToStr(mplsOffset), 5, '0') + string(".mpls")).c_str(),
                    File::ofWrite))
    {
        delete[] mplsBuffer;
        delete file;
        THROW(ERR_CANT_CREATE_FILE,
              "Can't create file " << (prefix + dstDir + strPadLeft(int32ToStr(mplsOffset), 5, '0') + string(".mpls")))
    }
    if (file->write(mplsBuffer, fileLen) != fileLen)
    {
        file->close();
        delete[] mplsBuffer;
        delete file;
        THROW(ERR_CANT_CREATE_FILE,
              "Can't write file " << (prefix + dstDir + strPadLeft(int32ToStr(mplsOffset), 5, '0') + string(".mpls")))
    }
    file->close();

    dstDir = string("BDMV") + getDirSeparator() + string("BACKUP") + getDirSeparator() + string("PLAYLIST") +
             getDirSeparator();
    if (!file->open((prefix + dstDir + strPadLeft(int32ToStr(mplsOffset), 5, '0') + string(".mpls")).c_str(),
                    File::ofWrite))
    {
        delete[] mplsBuffer;
        delete file;
        THROW(ERR_CANT_CREATE_FILE,
              "Can't create file " << (prefix + dstDir + strPadLeft(int32ToStr(mplsOffset), 5, '0') + string(".mpls")))
    }
    if (file->write(mplsBuffer, fileLen) != fileLen)
    {
        file->close();
        delete[] mplsBuffer;
        delete file;
        THROW(ERR_CANT_CREATE_FILE,
              "Can't write file " << (prefix + dstDir + strPadLeft(int32ToStr(mplsOffset), 5, '0') + string(".mpls")))
    }
    file->close();
    delete[] mplsBuffer;
    delete file;
    return true;
}

string BlurayHelper::m2tsFileName(const int num) const
{
    const string prefix = m_isoWriter ? "" : m_dstPath;
    const char separator = m_isoWriter ? '/' : getDirSeparator();
    return prefix + string("BDMV") + separator + string("STREAM") + separator + strPadLeft(int32ToStr(num), 5, '0') +
           string(".m2ts");
}

string BlurayHelper::ssifFileName(const int num) const
{
    const string prefix = m_isoWriter ? "" : m_dstPath;
    const char separator = m_isoWriter ? '/' : getDirSeparator();
    return prefix + string("BDMV") + separator + string("STREAM") + separator + string("SSIF") + separator +
           strPadLeft(int32ToStr(num), 5, '0') + string(".ssif");
}

IsoWriter* BlurayHelper::isoWriter() const { return m_isoWriter; }

void BlurayHelper::writeDiscMeta(const DiscMeta& meta) const
{
    if (meta.empty())
        return;
    // Not in BDMV/BACKUP: no disc has META there
    if (m_isoWriter)
        m_isoWriter->createDir("BDMV/META/DL");
    else
        createDir(m_dstPath + toNativeSeparators("BDMV/META/DL"), true);
    const string prefix = m_isoWriter ? "" : m_dstPath;
    for (const auto& name : meta.files)
    {
        const std::vector<uint8_t> data = readDiscMetaFile(meta, name);
        std::unique_ptr<AbstractOutputStream> file;
        if (m_isoWriter)
            file.reset(m_isoWriter->createFile());
        else
            file = std::make_unique<File>();
        const string dst = prefix + "BDMV/META/DL/" + name;
        if (!file->open(dst.c_str(), AbstractOutputStream::ofWrite))
            THROW(ERR_CANT_CREATE_FILE, "Can't create file " << dst)
        if (!data.empty() &&
            file->write(data.data(), static_cast<uint32_t>(data.size())) != static_cast<int>(data.size()))
            THROW(ERR_CANT_CREATE_FILE, "Can't write file " << dst)
        file->close();
    }
}

AbstractOutputStream* BlurayHelper::createFile()
{
    if (m_isoWriter)
        return m_isoWriter->createFile();
    return new File();
}

bool BlurayHelper::isVirtualFS() const { return m_isoWriter != nullptr; }

void BlurayHelper::setVolumeLabel(const std::string& label) const
{
    if (m_isoWriter)
        m_isoWriter->setVolumeLabel(unquoteStr(label));
}
