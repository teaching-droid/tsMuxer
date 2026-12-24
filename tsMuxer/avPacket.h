// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef AV_PACKET_H_
#define AV_PACKET_H_

#include <type_traits>

#include "vod_common.h"

static constexpr int MAX_AV_PACKET_SIZE = 32768 /*16 * 1024*/;

enum class VideoAspectRatio
{
    AR_KEEP_DEFAULT,
    AR_VGA,
    AR_3_4,
    AR_16_9,
    AR_221_100
};

struct AVChapter
{
    AVChapter() : start(0) {}
    AVChapter(const int64_t _start, std::string _cTitle) : start(_start), cTitle(std::move(_cTitle)) {}
    AVChapter(const int64_t _start, std::string _cTitle, std::string _language)
        : start(_start), cTitle(std::move(_cTitle)), language(std::move(_language))
    {
    }
    bool operator<(const AVChapter& other) const { return start < other.start; }
    int64_t start;
    // Where the chapter ends, in nanoseconds on the same clock as start; -1 where the source did not say (a Matroska
    // ChapterTimeEnd is optional). Whatever moves start moves this too.
    int64_t end = -1;
    // Its start before the closed pauses moved it (MuxerManager, placeInPauses), and before a cut
    int64_t given = 0;
    std::string cTitle;
    // The language the title is written in, as the source spelled it. Empty where the source did
    // not say, which Matroska allows: ChapterLanguage has a default rather than being required.
    std::string language;
    // Every name a Matroska chapter has, one per ChapterDisplay, in the order of the source: the title in each
    // language, its ISO 639-2 code and its BCP 47 tag where there was one. Empty for every other source.
    struct Name
    {
        std::string title;
        std::string language;
        std::string languageBCP47;
    };
    std::vector<Name> names;
};
typedef std::vector<AVChapter> AVChapters;

class BaseAbstractStreamReader;

// One unit of a stream as it passes from a demuxer through a stream reader to a muxer. Copied as a whole (also with
// memcpy), so it must stay trivially copyable; a copy shares the payload bytes.
struct MediaPacket
{
    // bits of packetFlags
    static constexpr unsigned PCR_STREAM = 1;          // the stream that carries the program clock
    static constexpr unsigned IS_COMPLETE_FRAME = 2;   // the payload is a whole frame
    static constexpr unsigned FORCE_NEW_FRAME = 4;     // the payload starts a new frame
    static constexpr unsigned IS_IFRAME = 8;           // the payload is (or starts) an I-frame
    static constexpr unsigned PRIORITY_DATA = 16;      // the payload is priority data
    static constexpr unsigned IS_SPS_PPS_IN_GOP = 32;  // SPS/PPS are repeated in the GOP
    static constexpr unsigned IS_CORE_PACKET = 64;     // TrueHD only: the payload is the core

    MediaPacket()
        : presentTime(0),
          decodeTime(0),
          payload(nullptr),
          payloadSize(0),
          trackNo(0),
          packetFlags(0),
          shownDuration(0),
          sourcePos(0),
          clockRef(0),
          producer(nullptr),
          codecNumber(0)
    {
    }

    int64_t presentTime;   // presentation time, in INTERNAL_PTS_FREQ units
    int64_t decodeTime;    // decoding time, in INTERNAL_PTS_FREQ units
    uint8_t* payload;      // the packet bytes; who owns them is up to the code that made the packet
    int32_t payloadSize;   // the number of bytes at payload
    int trackNo;           // the track the packet belongs to
    unsigned packetFlags;  // a set of the bits above
    // how long the packet is shown, in INTERNAL_PTS_FREQ units; 0 or TIME_UNSET where that is not known
    int64_t shownDuration;
    int64_t sourcePos;                   // set by the Matroska reader, read nowhere
    int64_t clockRef;                    // not used
    BaseAbstractStreamReader* producer;  // the stream reader that made the packet
    int codecNumber;                     // the codec of the packet, one of the CODEC_ numbers
    int addedBytes = 0;  // how many leading bytes of payload the stream reader added (not taken from the source)
};
static_assert(std::is_trivially_copyable_v<MediaPacket>);

class BaseAbstractStreamReader
{
   public:
    BaseAbstractStreamReader() = default;
    virtual ~BaseAbstractStreamReader() = default;

    virtual int writeAdditionData(uint8_t* dst, uint8_t* dstEnd, MediaPacket& avPacket, PriorityDataInfo* priorityData)
    {
        return 0;
    }

    /*
     * Hand the demux writer the form this codec has ON DISK. For every codec but one that is the
     * reader's internal framing unchanged, and this default hands the packet over untouched. AV1
     * is the exception: internally an OBU is framed with a start code, the way H.264 and HEVC frame
     * a NAL, and an .obu file on disk has no start codes anywhere.
     */
    virtual int prepareDemuxPacket(uint8_t* data, const int size, const uint8_t** outData)
    {
        *outData = data;
        return size;
    }
};

#endif
