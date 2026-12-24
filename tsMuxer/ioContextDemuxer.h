// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef IO_CONTEXT_DEMUXER_H_
#define IO_CONTEXT_DEMUXER_H_

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "abstractDemuxer.h"
#include "bufferedReader.h"
#include "bufferedReaderManager.h"

static constexpr int TRACKTYPE_PCM = 0x080;
static constexpr int TRACKTYPE_PGS = 0x090;
static constexpr int TRACKTYPE_SRT = 0x190;
static constexpr int TRACKTYPE_ARIB = 0x191;  // ISDB captions of a transport stream
static constexpr int TRACKTYPE_WAV = 0x180;
// VP8 and VP9, which only a Matroska source names: their data has nothing another probe could recognise them by.
static constexpr int TRACKTYPE_VP8 = 0x1A8;
static constexpr int TRACKTYPE_VP9 = 0x1A9;
// Vorbis and ALAC, framed by length only (ParsedMarkedTrackData)
static constexpr int TRACKTYPE_VORBIS = 0x1AA;
static constexpr int TRACKTYPE_ALAC = 0x1AB;
// MPEG-4 Part 2 and ProRes from an MP4 file, copied into a Matroska output only (VideoCopyStreamReader)
static constexpr int TRACKTYPE_MP4V = 0x1AC;
static constexpr int TRACKTYPE_PRORES = 0x1AD;
static constexpr int TRACKTYPE_WAVPACK = 0x1AE;

class ParsedTrackPrivData
{
   public:
    ParsedTrackPrivData(uint8_t* buff, int size) {}
    ParsedTrackPrivData() = default;
    virtual ~ParsedTrackPrivData() = default;

    virtual void setPrivData(uint8_t* buff, int size) {}
    virtual void extractData(MediaPacket* pkt, uint8_t* buff, int size) = 0;
    // What the converter still holds when its track ends, as one more packet: true when it filled pkt.
    virtual bool finish(MediaPacket* pkt) { return false; }
    virtual unsigned newBufferSize(uint8_t* buff, unsigned size) { return 0; }
    // How the source framed its start codes, for the track types that rebuild Annex-B. Everything
    // else has no start codes to write and ignores it. See parseStartCodeRule in nalUnits.h.
    virtual void setStartCodeRule(const std::string& rule) {}
    // The BlockAdditions of the block extractData gets next (the body of the element, its BlockMore elements), for the
    // tracks that keep them. Called only for a block that has them.
    virtual void setBlockAdditions(const uint8_t* body, int size) {}
};

enum class IOContextTrackType
{
    UNDEFINED = 0x0,
    VIDEO = 0x1,
    AUDIO = 0x2,
    COMPLEX = 0x3,
    LOGO = 0x10,
    SUBTITLE = 0x11,
    CONTROL = 0x20,
    DATA = 0x40
};

// A track of a file as its reader keeps it, whatever the container. It owns what it holds.
struct Track
{
    // What it is
    IOContextTrackType kind = IOContextTrackType::UNDEFINED;
    int64_t number = 0;  // the number the blocks of the file name it by
    uint64_t uid = 0;
    bool isDefault = false;      // the file marks it as one to be played without being asked for
    bool blocksDropped = false;  // nothing of it is read: the file does not say what it holds

    // Its codec
    std::optional<std::string> codecId;              // as the file names it; an empty name is not the same as none
    std::vector<uint8_t> codecPrivate;               // the settings the file holds for the decoder
    bool codecPrivateGiven = false;                  // the file has an element for them, if only an empty one
    std::unique_ptr<ParsedTrackPrivData> converter;  // makes packets of its stored frames; none: they go as they are

    // Its texts
    std::string title;
    std::string language;        // three letters, empty where the file gives none
    std::string languageTag;     // the language as a tag (pt-BR, es-419, zh-Hant), empty where the file gives none
    bool languageGiven = false;  // the file names the language itself, rather than leaving it to the default

    // Its times
    uint64_t frameNs = 0;   // how long a frame lasts, 0 where the file does not say
    int64_t delayNs = 0;    // the samples of a block begin that much before its time
    double timeFactor = 0;  // the times of its blocks are to be multiplied by it, 0 for none

    // How its frames are packed: below 0 not at all, else the number of the method, and the bytes that belong to it
    int32_t packing = -1;
    std::vector<uint8_t> packingData;

    [[nodiscard]] int codecPrivateSize() const { return static_cast<int>(codecPrivate.size()); }
    [[nodiscard]] bool codecIdBegins(const std::string_view with) const
    {
        return codecId && codecId->starts_with(with);
    }
};

class IOContextDemuxer : public AbstractDemuxer
{
   public:
    IOContextDemuxer(const BufferedReaderManager& readManager);
    ~IOContextDemuxer() override;
    void setFileIterator(FileNameIterator* itr) override;
    int64_t getDemuxedSize() override;
    int getLastReadRez() override { return m_lastReadRez; }
    [[nodiscard]] int64_t getProcessedBytes() const { return m_processedBytes; }

   protected:
    // How many tracks a source may contain. Not a format limit: a Blu-ray allocates each kind of
    // stream from its own 32 wide block of PIDs, so no disc can carry this many whatever we do.
    // This is the ceiling on READING a source and on writing TS or Matroska, where there is no
    // such limit, and 64 was simply the size of the array below. A release carrying every language
    // runs past it: one report had 1 video, 22 audio and 47 subtitle tracks and could not be
    // opened at all. The array holds pointers, so the cost of raising it is eight bytes a slot.
    static constexpr int MAX_STREAMS = 256;
    Track* tracks[MAX_STREAMS];
    int num_tracks;

    const BufferedReaderManager& m_readManager;
    AbstractReader* m_bufferedReader;
    int m_readerID;
    int m_lastReadRez;
    uint8_t* m_curPos;
    uint8_t* m_bufEnd;
    // Reading from memory only (a compressed MOV header): at the end of m_curPos..m_bufEnd there is nothing more, and
    // the file is not read to fill it
    bool m_memoryOnly = false;
    bool m_isEOF;
    int64_t m_processedBytes;
    int64_t m_lastProcessedBytes;

    void skipAhead(uint64_t size);
    unsigned readInto(uint8_t* dest, unsigned size);
    bool seekTo(int64_t offset);
    int64_t readBE64();
    unsigned int readBE32();
    uint16_t readBE16();
    int readBE24();
    int readByte();

    unsigned int readLE16();
    unsigned int readLE32();
};

#endif
