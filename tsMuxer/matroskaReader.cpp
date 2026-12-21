// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

// The part of MatroskaDemuxer that reads the elements of the file: the header with its track list, and the Clusters,
// whose blocks become packets.
#include "matroskaDemuxer.h"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>
#include <limits>

#include <fs/systemlog.h>

#include "bufferedReader.h"
#include "diagnosticReport.h"
#include "ieeeFloat.h"
#include "vodCoreException.h"

extern "C"
{
#include "zlib.h"
}

namespace
{
constexpr int MAX_ID_BYTES = 4;
constexpr int MAX_SIZE_BYTES = 8;
constexpr int MAX_MASTER_DEPTH = 16;
constexpr int64_t MAX_TEXT_BYTES = 16 << 20;
constexpr int64_t MAX_BODY_BYTES = 1 << 30;

constexpr int EBML_VERSION_READ = 1;
constexpr int DOCUMENT_VERSION_READ = 2;
constexpr uint64_t DEFAULT_TIMESTAMP_SCALE = 1000000;

// ContentCompAlgo: how the frames of a track are stored
constexpr int FRAMES_AS_THEY_ARE = -1;
constexpr int FRAMES_ZLIB = 0;
constexpr int FRAMES_STRIPPED = 3;

constexpr unsigned PACKET_KEY_FLAG = 1;

// The flags byte of a block
constexpr int BLOCK_KEY_BIT = 0x80;
enum class Lacing
{
    None = 0,
    Xiph = 1,
    Fixed = 2,
    Ebml = 3
};

// What a number reads as whose value bits are all set: it names no track and no size
constexpr uint64_t NO_VALUE = UINT64_MAX;

// The bytes of a number by its first byte, 1 to 8; 9 for a zero byte, which begins none
int numberWidth(const uint8_t first) { return std::countl_zero(first) + 1; }

// The bits a number of this width has for its value
uint64_t valueMask(const int width) { return (uint64_t{1} << (7 * width)) - 1; }

// The part of a number's first byte that belongs to its value
uint64_t valueOfFirst(const int first, const int width) { return static_cast<uint64_t>(first & (0xFF >> width)); }

// A copy of a text as the track record holds it (freed with it)
char* heldText(const std::string& text)
{
    auto* copy = new char[text.size() + 1];
    memcpy(copy, text.c_str(), text.size() + 1);
    return copy;
}

// A real number cut to a whole one; one that does not fit becomes the lowest number of the type
template <typename Int>
Int cutToWhole(const double value)
{
    const double bound = std::ldexp(1.0, std::numeric_limits<Int>::digits);
    return value < bound && value >= -bound ? static_cast<Int>(value) : std::numeric_limits<Int>::min();
}

// The rate of a track: a sign says nothing, and what is no number is 0
int32_t rateOf(const double value)
{
    const double hz = std::fabs(value);
    return hz > 0 ? cutToWhole<int32_t>(hz) : 0;
}

// The time of a block in ticks, TIME_UNSET where it has none: a Cluster time of -1 is none, and no block is before 0
int64_t timeOfBlock(const int64_t clusterTicks, const int16_t relative)
{
    if (clusterTicks == -1 || clusterTicks < INT16_MIN || clusterTicks > INT64_MAX - INT16_MAX)
        return TIME_UNSET;
    const int64_t ticks = clusterTicks + relative;
    return ticks >= 0 ? ticks : TIME_UNSET;
}
}  // namespace

// The sizes of the frames of a block, from its lace header where it is laced. data and left, the bytes of the block
// from there on, are moved past that header. Every size is held against the bytes that are there.
class MatroskaDemuxer::FrameSizes
{
   public:
    FrameSizes(uint8_t*& data, int& left, std::vector<int>& sizes) : m_data(data), m_left(left), m_sizes(sizes) {}

    // False where the sizes do not fit the block
    bool read(const Lacing lacing)
    {
        m_sizes.clear();
        if (lacing == Lacing::None)
            return addLast();
        if (m_left < 1)
            return false;
        const int frames = *m_data + 1;
        take(1);
        if (frames == 1)
        {
            if (lacing == Lacing::Ebml)
                take(oneFrameLaceSize(m_data, m_left));
            return addLast();
        }
        if (lacing == Lacing::Fixed)
        {
            if (m_left < frames || m_left % frames != 0)
                return false;
            m_sizes.assign(frames, m_left / frames);
            return true;
        }
        return (lacing == Lacing::Xiph ? readXiph(frames - 1) : readEbml(frames - 1)) && addLast();
    }

   private:
    void take(const int bytes)
    {
        m_data += bytes;
        m_left -= bytes;
    }

    bool add(const int64_t size)
    {
        m_total += size;
        if (size < 0 || m_total > m_left)
            return false;
        m_sizes.push_back(static_cast<int>(size));
        return true;
    }

    // The last frame has no size of its own: it is what the others leave
    bool addLast() { return add(m_left - m_total); }

    // Each size is a sum of bytes, up to the first that is not 255
    bool readXiph(const int count)
    {
        for (int i = 0; i < count; ++i)
        {
            int64_t size = 0;
            bool more = true;
            while (more)
            {
                if (m_left < 1)
                    return false;
                size += *m_data;
                more = *m_data == 255;
                take(1);
            }
            if (!add(size))
                return false;
        }
        return true;
    }

    // The first size is a number, each further one the difference to the size before, its middle value standing for 0
    bool readEbml(const int count)
    {
        int64_t size = 0;
        for (int i = 0; i < count; ++i)
        {
            uint64_t value = 0;
            const int width = readVarUint(m_data, m_left, &value);
            if (width < 0 || value == NO_VALUE)
                return false;
            take(width);
            const int64_t step =
                static_cast<int64_t>(value) - (i == 0 ? 0 : static_cast<int64_t>(valueMask(width) / 2));
            if (step > m_left || step < -static_cast<int64_t>(m_left))
                return false;
            size += step;
            if (!add(size))
                return false;
        }
        return true;
    }

    uint8_t*& m_data;
    int& m_left;
    std::vector<int>& m_sizes;
    int64_t m_total = 0;
};

// --------------------------- numbers, elements and their values ---------------------------

// A number of variable width at data, size bytes of which are there: the bytes it takes, -1 where none can be read.
// One whose value bits are all set reads as NO_VALUE.
int MatroskaDemuxer::readVarUint(const uint8_t* data, const int32_t size, uint64_t* num)
{
    const int width = size > 0 ? numberWidth(data[0]) : 0;
    if (width < 1 || width > MAX_SIZE_BYTES || width > size)
        return -1;
    uint64_t value = valueOfFirst(data[0], width);
    for (int i = 1; i < width; ++i) value = value << 8 | data[i];
    *num = value == valueMask(width) ? NO_VALUE : value;
    return width;
}

// The next byte of the file, which is not taken; -1 at the end of the data
int MatroskaDemuxer::peekByte()
{
    if (m_isEOF)
        return -1;
    const int byte = readByte();
    if (m_isEOF)
        return -1;
    --m_curPos;
    --m_processedBytes;
    return byte;
}

// The width of the number that begins with the next byte, first, of at most `most` bytes
int MatroskaDemuxer::nextNumberWidth(const int first, const int most) const
{
    const int width = numberWidth(static_cast<uint8_t>(first));
    if (width > most)
        THROW(ERR_MATROSKA_PARSE, "Matroska: the number at " << m_processedBytes << " starts with byte " << first
                                                             << ", which gives it an invalid length")
    return width;
}

// The ID of the next element, width bytes. What the end of the data cuts off counts as 0.
MatroskaDemuxer::Element MatroskaDemuxer::takeId(const int width, const int depth)
{
    Element element;
    for (int i = 0; i < width; ++i) element.id = element.id << 8 | static_cast<uint32_t>(readByte());
    element.idEnd = m_processedBytes;
    element.depth = depth;
    return element;
}

// The next element of the file, whatever it lies in; false at the end of the data
bool MatroskaDemuxer::nextTopElement(Element& element)
{
    const int first = peekByte();
    if (first < 0)
        return false;
    element = takeId(nextNumberWidth(first, MAX_ID_BYTES), 1);
    return true;
}

// The size field of an element whose ID was read: it says where the data lies. False at the end of the data: such an
// element has no value, and the masters around it end there as well.
bool MatroskaDemuxer::takeExtent(Element& element)
{
    const int first = peekByte();
    if (first < 0)
        return false;
    const int width = nextNumberWidth(first, MAX_SIZE_BYTES);
    uint64_t value = valueOfFirst(readByte(), width);
    for (int i = 1; i < width; ++i) value = value << 8 | static_cast<uint64_t>(readByte());
    if (m_isEOF)  // within the size field
        return false;
    element.sizeNotGiven = value == valueMask(width);
    element.dataStart = m_processedBytes;
    element.dataSize = static_cast<int64_t>(value);
    return true;
}

MatroskaDemuxer::Children::Children(MatroskaDemuxer& reader, const Element& parent)
    : m_reader(reader), m_end(parent.dataStart + parent.dataSize), m_depth(parent.depth)
{
    if (m_depth > MAX_MASTER_DEPTH)
        THROW(ERR_MATROSKA_PARSE, "Matroska: elements nested more than " << MAX_MASTER_DEPTH << " deep")
}

// An element is a child as long as its ID ends before the parent does. Nothing is taken of one that is not: it is there
// for whoever reads the master around the parent.
MatroskaDemuxer::Children::Found MatroskaDemuxer::Children::next(Element& child)
{
    const int first = m_reader.peekByte();
    if (first < 0)
        return Found::EndOfData;
    const int width = m_reader.nextNumberWidth(first, MAX_ID_BYTES);
    if (m_reader.m_processedBytes + width >= m_end)
        return Found::None;
    child = m_reader.takeId(width, m_depth + 1);
    return Found::Child;
}

// Gives each child of a master to handle, which reads or skips it whole. Fillers and checksums are stepped over here.
// False where the data ended before the master did.
template <typename Handle>
bool MatroskaDemuxer::eachChild(const Element& parent, Handle&& handle)
{
    Children children(*this, parent);
    Element child;
    Children::Found found;
    while ((found = children.next(child)) == Children::Found::Child)
    {
        if (child.id == kIdVoid || child.id == kIdCRC32)
            skip(child);
        else
            handle(child);
    }
    return found == Children::Found::None;
}

bool MatroskaDemuxer::skip(Element& element)
{
    if (!takeExtent(element))
        return false;
    skipAhead(static_cast<uint64_t>(element.dataSize));
    return true;
}

// Skips an element nothing is read from, and notes it in the report; where: what it is a part of
void MatroskaDemuxer::skipUnused(Element& element, const char* where)
{
    if (skip(element))
        LTRACE(LT_INFO, 0, "Element " << element.id << " of " << where << " is not used");
}

// The bytes of a whole number, the highest first. What the end of the data cuts off counts as 0.
uint64_t MatroskaDemuxer::wholeNumber(const Element& element, const char* kind)
{
    if (element.dataSize < 1 || element.dataSize > 8)
        THROW(ERR_MATROSKA_PARSE, "Matroska: " << kind << " number of " << element.dataSize << " bytes at "
                                               << element.dataStart << "; 1 to 8 are allowed")
    uint64_t value = 0;
    for (int64_t i = 0; i < element.dataSize; ++i) value = value << 8 | static_cast<uint64_t>(readByte());
    return value;
}

std::optional<uint64_t> MatroskaDemuxer::takeUnsigned(Element& element)
{
    if (!takeExtent(element))
        return std::nullopt;
    return wholeNumber(element, "an unsigned");
}

std::optional<int64_t> MatroskaDemuxer::takeSigned(Element& element)
{
    if (!takeExtent(element))
        return std::nullopt;
    const uint64_t value = wholeNumber(element, "a signed");
    // the top bit of the first byte stands for all the bits above it as well
    const uint64_t sign = uint64_t{1} << (8 * element.dataSize - 1);
    return static_cast<int64_t>((value ^ sign) - sign);
}

std::optional<double> MatroskaDemuxer::takeFloat(Element& element)
{
    if (!takeExtent(element))
        return std::nullopt;
    if (element.dataSize == 4)
        return floatFromBits(readBE32());
    if (element.dataSize == 8)
        return doubleFromBits(static_cast<uint64_t>(readBE64()));
    THROW(ERR_MATROSKA_PARSE, "Matroska: a floating-point number of " << element.dataSize << " bytes at "
                                                                      << element.dataStart << "; 4 or 8 are allowed")
}

// A text up to its first zero byte
std::optional<std::string> MatroskaDemuxer::takeText(Element& element)
{
    if (!takeExtent(element))
        return std::nullopt;
    if (element.dataSize > MAX_TEXT_BYTES)
        THROW(ERR_MATROSKA_PARSE, "Matroska: the text at " << element.dataStart << " claims " << element.dataSize
                                                           << " bytes, which is too long")
    std::string text(static_cast<size_t>(element.dataSize), '\0');
    if (readInto(reinterpret_cast<uint8_t*>(text.data()), static_cast<unsigned>(text.size())) != text.size())
        THROW(ERR_MATROSKA_PARSE, "Matroska: the file ends inside a text, at " << m_processedBytes)
    if (const size_t end = text.find('\0'); end != std::string::npos)
        text.resize(end);
    return text;
}

// The data of an element as far as the file holds it. The memory grows with what is read, so that a damaged size asks
// for no more than the file can fill.
MatroskaDemuxer::Body MatroskaDemuxer::readBody(const Element& element)
{
    static constexpr int FIRST_PART = 64 << 20;
    if (element.dataSize > MAX_BODY_BYTES)
        THROW(ERR_MATROSKA_PARSE, "Matroska: the element at " << element.dataStart << " claims " << element.dataSize
                                                              << " bytes, which is too large")
    const int wanted = static_cast<int>(element.dataSize);
    int room = (std::min)(wanted, FIRST_PART);
    Body body;
    body.bytes.reset(new uint8_t[room]);
    for (;;)
    {
        body.size += static_cast<int>(readInto(body.bytes.get() + body.size, static_cast<unsigned>(room - body.size)));
        if (body.size < room || room == wanted)
            break;
        room = static_cast<int>((std::min)(int64_t{wanted}, int64_t{room} * 4));
        std::unique_ptr<uint8_t[]> larger(new uint8_t[room]);
        memcpy(larger.get(), body.bytes.get(), body.size);
        body.bytes = std::move(larger);
    }
    body.whole = body.size == wanted;
    return body;
}

std::optional<MatroskaDemuxer::Body> MatroskaDemuxer::takeBinary(Element& element)
{
    if (!takeExtent(element))
        return std::nullopt;
    Body body = readBody(element);
    if (!body.whole)
        THROW(ERR_MATROSKA_PARSE, "Matroska: the file ends inside the data of an element, at " << m_processedBytes)
    return body;
}

// --------------------------- the header of a file ---------------------------

// Reads a file up to its first Cluster; first: the element it begins with. At the Cluster the tracks are made ready for
// its blocks. Where the Segment ends before, they stay without converters, and the frames of a Cluster that is found
// later come as they are stored.
void MatroskaDemuxer::readHeader(Element first)
{
    clearTrackFacts();
    dropTracks();
    m_waitingTop.reset();

    if (first.id != kIdEBML)
        THROW(ERR_MATROSKA_PARSE,
              "This file does not begin as a Matroska file: its first ID is " << first.id << ", not " << kIdEBML)
    if (!takeExtent(first) || !readEbmlHeader(first))
        return;

    Element segment;
    while (nextTopElement(segment) && segment.id != kIdSegment) skip(segment);
    if (segment.id != kIdSegment || !takeExtent(segment))
        return;
    m_timestampScale = DEFAULT_TIMESTAMP_SCALE;
    m_infoRead = false;
    readSegmentHead(segment);

    if (!m_waitingTop || m_waitingTop->id != kIdCluster)
        return;
    if (!m_infoRead)
        readAfterClusters(kIdInfo);
    if (num_tracks == 0)
        readAfterClusters(kIdTracks);
    int streams = 0;
    for (int i = 0; i < num_tracks; ++i)
    {
        tracks[i]->stream_index = tracks[i]->codec_id != nullptr ? streams++ : -1;
        if (tracks[i]->stream_index < 0)
            continue;  // its blocks are dropped
        makeTrackConverter(tracks[i]);
    }
    finishTrackSetup();
}

// False where the data ends with the header: nothing of it is judged then
bool MatroskaDemuxer::readEbmlHeader(const Element& header)
{
    std::optional<std::string> documentType;
    int32_t documentVersion = 1;
    const bool ended =
        eachChild(header,
                  [&](Element& child)
                  {
                      // a limit above what can be read stops the file here; one of 2^63 and more counts as negative
                      const auto atMost = [&](const int most, const char* before, const char* after)
                      {
                          if (const auto value = takeUnsigned(child); value && static_cast<int64_t>(*value) > most)
                              THROW(ERR_MATROSKA_PARSE, "Matroska: the file " << before << *value << after << most)
                      };
                      switch (child.id)
                      {
                      case kIdEBMLReadVersion:
                          atMost(EBML_VERSION_READ, "needs an EBML reader of version ", "; the highest supported is ");
                          break;
                      case kIdEBMLMaxSizeLength:
                          atMost(MAX_SIZE_BYTES, "declares sizes of up to ", " bytes; the most supported is ");
                          break;
                      case kIdEBMLMaxIDLength:
                          atMost(8, "declares IDs of up to ", " bytes; the most supported is ");
                          break;
                      case kIdDocType:
                          if (auto text = takeText(child))
                              documentType = std::move(text);
                          break;
                      case kIdDocTypeReadVersion:
                          if (const auto value = takeUnsigned(child))
                              documentVersion = static_cast<int32_t>(*value);
                          break;
                      case kIdEBMLVersion:
                      case kIdDocTypeVersion:
                          skip(child);
                          break;
                      default:
                          skipUnused(child, "the EBML header");
                      }
                  });
    if (!ended)
        return false;
    if (!documentType)
        THROW(ERR_MATROSKA_PARSE, "Matroska: the file names no document type; \"matroska\" or \"webm\" is expected")
    if (*documentType != "matroska" && *documentType != "webm")
        THROW(ERR_MATROSKA_PARSE,
              "Matroska: the document type is \"" << *documentType << "\", not \"matroska\" or \"webm\"")
    if (documentVersion > DOCUMENT_VERSION_READ)
        THROW(ERR_MATROSKA_PARSE, "Matroska: the file needs a reader of version "
                                      << documentVersion << "; the highest supported is " << DOCUMENT_VERSION_READ)
    return true;
}

// The elements of the Segment before its first Cluster. m_waitingTop is then the element the packets are read from:
// that Cluster, or what follows a Segment that has none.
void MatroskaDemuxer::readSegmentHead(const Element& segment)
{
    Children children(*this, segment);
    Element child;
    Children::Found found;
    while ((found = children.next(child)) == Children::Found::Child)
    {
        switch (child.id)
        {
        case kIdCluster:
            m_waitingTop = child;
            return;
        case kIdInfo:
            if (takeExtent(child))
                readInfo(child);
            break;
        case kIdTracks:
            if (takeExtent(child))
                readTracks(child);
            break;
        case kIdCues:
            if (takeExtent(child))
                readCues(child);
            break;
        case kIdTags:
            if (takeExtent(child))
                eachChild(child, [this](Element& tag) { skipUnused(tag, "the tags"); });
            break;
        case kIdSeekHead:
        case kIdChapters:
        case kIdAttachments:
        case kIdVoid:
        case kIdCRC32:
            skip(child);
            break;
        default:
            if (skipUnknownTop(child))
                LTRACE(LT_INFO, 0, "Element " << child.id << " before the first Cluster is not used");
        }
    }
    if (found == Children::Found::None && nextTopElement(child))
        m_waitingTop = child;
}

void MatroskaDemuxer::readInfo(const Element& info)
{
    m_infoRead = true;
    eachChild(info,
              [this](Element& child)
              {
                  switch (child.id)
                  {
                  case kIdTimestampScale:
                      if (const auto scale = takeUnsigned(child))
                          m_timestampScale = *scale;
                      break;
                  case kIdDuration:
                      // in ticks of the scale read so far; below 0 or not a number: none given
                      if (const auto ticks = takeFloat(child))
                      {
                          const double ns = *ticks * static_cast<double>(m_timestampScale);
                          // (nor is it one where a subtitle without an end, 2^32-1 ms, was counted in)
                          fileDuration = ns > 0 && ns < 4294967295e6 ? cutToWhole<int64_t>(ns) : 0;
                      }
                      break;
                  case kIdTitle:
                      if (auto text = takeText(child))
                      {
                          m_title = std::move(*text);
                          diagReport::addName(m_title, "title");
                      }
                      break;
                  case kIdWritingApp:
                      if (auto text = takeText(child))
                          m_writingApp = std::move(*text);
                      break;
                  case kIdMuxingApp:
                      takeText(child);
                      break;
                  case kIdDateUTC:
                      takeSigned(child);
                      break;
                  default:
                      skipUnused(child, "the segment information");
                  }
              });
}

// The index, where it is before the Clusters. Nothing is looked up in it; a damaged number in it stops the file as
// anywhere else.
void MatroskaDemuxer::readCues(const Element& cues)
{
    const auto readPositions = [this](Element& child)
    {
        if (child.id == kIdCueTrack || child.id == kIdCueClusterPosition)
            takeUnsigned(child);
        else
            skipUnused(child, "a cue position");
    };
    const auto readPoint = [&](Element& child)
    {
        if (child.id == kIdCueTime)
            takeUnsigned(child);
        else if (child.id != kIdCueTrackPositions)
            skipUnused(child, "a cue point");
        else if (takeExtent(child))
            eachChild(child, readPositions);
    };
    eachChild(cues,
              [&](Element& child)
              {
                  if (child.id != kIdCuePoint)
                      skipUnused(child, "the cues");
                  else if (takeExtent(child))
                      eachChild(child, readPoint);
              });
}

// --------------------------- the track list ---------------------------

void MatroskaDemuxer::dropTracks()
{
    for (int i = 0; i < num_tracks; ++i) freeTrack(tracks[i]);
    num_tracks = 0;
    m_rawTrackType.clear();
    m_addMappingsByTrack.clear();
    m_maxAddIdsByTrack.clear();
}

void MatroskaDemuxer::readTracks(const Element& list)
{
    eachChild(list,
              [this](Element& child)
              {
                  if (child.id != kIdTrackEntry)
                  {
                      skipUnused(child, "the track list");
                      return;
                  }
                  if (num_tracks >= MAX_STREAMS)
                      THROW(ERR_SOURCE,
                            "The file has more than " << MAX_STREAMS << " tracks, the most that can be read")
                  if (takeExtent(child))
                      readTrackEntry(child);
              });
}

// One track. It is listed, and so has its number, once its TrackType is read; an entry without one is dropped.
void MatroskaDemuxer::readTrackEntry(const Element& entry)
{
    std::unique_ptr<MkvTrack, void (*)(MatroskaTrack*)> unlisted(new MkvTrack(), freeTrack);
    MkvTrack& track = *unlisted;
    track.encodingAlgo = FRAMES_AS_THEY_ARE;
    track.flags = kTrackFlagDefault;
    memcpy(track.language, "eng", 4);
    int place = -1;  // in the track list

    eachChild(entry,
              [&](Element& child)
              {
                  if (child.id != kIdTrackType)
                  {
                      readTrackField(track, child);
                      return;
                  }
                  const auto value = takeUnsigned(child);
                  if (!value)
                      return;
                  if (takeTrackType(track, static_cast<int32_t>(*value)) && place < 0)
                  {
                      place = num_tracks;
                      tracks[num_tracks++] = unlisted.release();
                  }
                  if (place >= 0)
                      m_rawTrackType[place] = static_cast<int64_t>(*value);
              });
    applyLanguageBcp47(&track);
    if (place < 0)
    {
        m_addMappingsByTrack.erase(&track);
        m_maxAddIdsByTrack.erase(&track);
    }
}

// Whether the entry can be of the kind a TrackType names: the kind it has first stays
bool MatroskaDemuxer::takeTrackType(MkvTrack& track, const int32_t value)
{
    if (track.type != MatroskaTrackType::UNDEFINED)
    {
        if (value == static_cast<int32_t>(track.type))
            return true;
        LTRACE(LT_INFO, 0, "A second, different track type in one track entry is ignored");
        return false;
    }
    for (const auto kind : {MatroskaTrackType::VIDEO, MatroskaTrackType::AUDIO, MatroskaTrackType::SUBTITLE})
        if (value == static_cast<int32_t>(kind))
            track.type = kind;
    if (track.type == MatroskaTrackType::UNDEFINED)
        LTRACE(LT_INFO, 0, "Track type " << static_cast<uint32_t>(value) << " is not video, sound or subtitles");
    return true;
}

void MatroskaDemuxer::readTrackField(MkvTrack& track, Element& child)
{
    // The Video or Audio element belongs to a track of its kind, and an entry of no kind yet becomes one by it
    const auto settingsFit = [&](const MatroskaTrackType kind, const char* what)
    {
        if (track.type == MatroskaTrackType::UNDEFINED)
            track.type = kind;
        if (track.type == kind)
            return takeExtent(child);
        LTRACE(LT_INFO, 0, "The " << what << " settings of a track of another kind are skipped");
        skip(child);
        return false;
    };
    switch (child.id)
    {
    case kIdTrackNumber:
        if (const auto value = takeUnsigned(child))
            track.num = static_cast<int64_t>(*value);
        break;
    case kIdTrackUID:
        if (const auto value = takeUnsigned(child))
            track.uid = *value;
        break;
    case kIdCodecID:
        if (const auto text = takeText(child))
        {
            char* id = heldText(*text);
            delete[] track.codec_id;
            track.codec_id = id;
        }
        break;
    case kIdCodecPrivate:
        if (auto body = takeBinary(child))
        {
            delete[] track.codec_priv;
            track.codec_priv = body->bytes.release();
            track.codec_priv_size = body->size;
        }
        break;
    case kIdName:
        if (const auto text = takeText(child))
        {
            char* name = heldText(*text);
            delete[] track.name;
            track.name = name;
            diagReport::addName(*text, "track name");
        }
        break;
    case kIdLanguage:
        if (const auto text = takeText(child))
            if (const std::string code = text->substr(0, text->find('-')); code.size() == 3)
            {
                memcpy(track.language, code.c_str(), 4);
                track.hasLanguageElement = true;
            }
        break;
    case kIdLanguageBCP47:
        if (const auto text = takeText(child))
            takeLanguageBcp47(&track, heldText(*text));
        break;
    case kIdFlagDefault:
        if (const auto value = takeUnsigned(child))
            track.flags = *value != 0 ? track.flags | kTrackFlagDefault : track.flags & ~kTrackFlagDefault;
        break;
    case kIdDefaultDuration:
        if (const auto value = takeUnsigned(child))
            track.default_duration = *value;
        break;
    case kIdCodecDelay:
        if (const auto value = takeUnsigned(child))
            track.codecDelayNs = static_cast<int64_t>(*value);
        break;
    case kIdTrackTimestampScale:
        // a scale of 0 is none
        if (const auto scale = takeFloat(child))
            track.timestampScale = *scale > 0 && std::isfinite(*scale) ? *scale : 0;
        break;
    case kIdMaxBlockAdditionID:
        if (const auto value = takeUnsigned(child))
            m_maxAddIdsByTrack[&track] = *value;
        break;
    case kIdBlockAdditionMapping:
        if (auto body = takeBinary(child))
            keepAdditionMapping(&track, body->bytes.release(), body->size);
        break;
    case kIdVideo:
        if (settingsFit(MatroskaTrackType::VIDEO, "video"))
            readVideoSettings(track, child);
        break;
    case kIdAudio:
        if (settingsFit(MatroskaTrackType::AUDIO, "sound"))
            readAudioSettings(track, child);
        break;
    case kIdContentEncodings:
        if (takeExtent(child))
            readEncodings(track, child);
        break;
    // Not used, but a damaged one stops the file as any other number or text does
    case kIdFlagEnabled:
    case kIdFlagLacing:
        takeUnsigned(child);
        break;
    case kIdCodecName:
        takeText(child);
        break;
    case kIdCodecInfoURL:
    case kIdCodecDownloadURL:
    case kIdMinCache:
    case kIdMaxCache:
        skip(child);
        break;
    default:
        skipUnused(child, "a track entry");
    }
}

// Of the Video element only the length of a frame is kept here (loadTrackExtras reads the picture's shape, its colours
// and the like)
void MatroskaDemuxer::readVideoSettings(MkvTrack& track, const Element& video)
{
    const auto readUpTo = [this](Element& child, const uint64_t most, const char* name)
    {
        if (const auto value = takeUnsigned(child); value && *value > most)
            LTRACE(LT_INFO, 0, name << " " << *value << " is not kept");
    };
    eachChild(video,
              [&](Element& child)
              {
                  switch (child.id)
                  {
                  case kIdDefaultDuration:
                      if (const auto value = takeUnsigned(child))
                          track.default_duration = *value;
                      break;
                  case kIdFrameRate:
                      // only where no length was given; a rate of nearly 0, or below it, gives none
                      if (const auto rate = takeFloat(child); rate && track.default_duration == 0)
                          if (const double frameNs = 1e9 / *rate; frameNs >= 0 && frameNs < std::ldexp(1.0, 64))
                              track.default_duration = static_cast<uint64_t>(frameNs);
                      break;
                  case kIdStereoMode:
                      readUpTo(child, kStereoTopBottomLeftFirst, "StereoMode");
                      break;
                  case kIdAspectRatioType:
                      readUpTo(child, 2, "AspectRatioType");
                      break;
                  case kIdFlagInterlaced:
                  case kIdPixelWidth:
                  case kIdPixelHeight:
                  case kIdDisplayWidth:
                  case kIdDisplayHeight:
                  case kIdUncompressedFourCC:
                      takeUnsigned(child);
                      break;
                  default:
                      skipUnused(child, "the video settings");
                  }
              });
}

void MatroskaDemuxer::readAudioSettings(MkvTrack& track, const Element& audio)
{
    track.channels = 1;
    track.outputRate = 8000;
    eachChild(audio,
              [&](Element& child)
              {
                  switch (child.id)
                  {
                  case kIdSamplingFrequency:
                      if (const auto rate = takeFloat(child))
                          track.coreRate = track.outputRate = rateOf(*rate);
                      break;
                  case kIdOutputSamplingFrequency:
                      if (const auto rate = takeFloat(child))
                          track.outputRate = rateOf(*rate);
                      break;
                  case kIdBitDepth:
                      if (const auto value = takeUnsigned(child))
                          track.bitsPerSample = static_cast<uint16_t>(*value);
                      break;
                  case kIdChannels:
                      if (const auto value = takeUnsigned(child))
                          track.channels = static_cast<uint16_t>(*value);
                      break;
                  default:
                      skipUnused(child, "the sound settings");
                  }
              });
}

// How the frames are stored: the last ContentCompression names the kind, the last settings that are not empty are the
// bytes that go in front of each frame. The order, the scope and the encryption are not looked at.
void MatroskaDemuxer::readEncodings(MkvTrack& track, const Element& encodings)
{
    const auto readCompression = [&](Element& child)
    {
        if (child.id == kIdContentCompAlgo)
        {
            if (const auto value = takeUnsigned(child))
                track.encodingAlgo = static_cast<int32_t>((std::min)(*value, uint64_t{INT32_MAX}));
        }
        else if (child.id == kIdContentCompSettings)
        {
            if (const auto body = takeBinary(child); body && body->size > 0)
                track.encodingAlgoPriv.assign(body->bytes.get(), body->bytes.get() + body->size);
        }
        else
            skip(child);
    };
    const auto readEncoding = [&](Element& child)
    {
        if (child.id != kIdContentCompression)
            skip(child);
        else if (takeExtent(child))
        {
            track.encodingAlgo = FRAMES_ZLIB;
            eachChild(child, readCompression);
        }
    };
    eachChild(encodings,
              [&](Element& child)
              {
                  if (child.id != kIdContentEncoding)
                      skip(child);
                  else if (takeExtent(child))
                      eachChild(child, readEncoding);
              });
}

// The place in the track list of the track a number names, the first one that has it; -1 for none
int MatroskaDemuxer::trackIndexByNumber(const int64_t num) const
{
    for (int i = 0; i < num_tracks && num >= 0; ++i)
        if (tracks[i]->num == num)
            return i;
    return -1;
}

// --------------------------- packets, Clusters and blocks ---------------------------

void MatroskaDemuxer::freePayload(MediaPacket& packet)
{
    delete[] packet.payload;
    packet.payload = nullptr;
    packet.payloadSize = 0;
}

// Takes a packet over, its bytes included
void MatroskaDemuxer::queuePacket(const MediaPacket& packet)
{
    m_outbox.push_back(packet);
    ++m_queuedPackets;
}

// Hands out the next packet, whose bytes stay until the next call. The file is read on as far as that takes. DATA_EOF
// once there is no packet left.
int MatroskaDemuxer::readPacket(MediaPacket& avPacket)
{
    freePayload(m_handed);
    while (m_outbox.empty())
    {
        if (m_allRead)
            return BufferedReader::DATA_EOF;
        readNextTop();
    }
    m_handed = m_outbox.front();
    m_outbox.pop_front();
    ++m_deliveredPackets;
    avPacket = m_handed;
    return 0;
}

// Reads one element that lies beside the Clusters, or one Cluster with all its blocks
void MatroskaDemuxer::readNextTop()
{
    Element top;
    if (m_waitingTop)
    {
        top = *m_waitingTop;
        m_waitingTop.reset();
    }
    else if (!nextTopElement(top))
    {
        m_allRead = true;
        finishTracksOnce();
        return;
    }
    switch (top.id)
    {
    case kIdCluster:
        m_clusterPos = top.idEnd - 4;
        if (takeExtent(top))
            readCluster(top);
        break;
    case kIdEBML:
        beginNextJoinFile();
        readHeader(top);
        endNextJoinFile();
        break;
    case kIdSeekHead:
    case kIdInfo:
    case kIdTracks:
    case kIdCues:
    case kIdChapters:
    case kIdAttachments:
    case kIdTags:
    case kIdVoid:
    case kIdCRC32:
        skip(top);
        break;
    default:
        skipUnknownTop(top);
    }
}

// The blocks of one Cluster. An element that cannot be in it ends it, and is the one read next (m_waitingTop).
void MatroskaDemuxer::readCluster(const Element& cluster)
{
    m_clusterUnpacked = 0;
    int64_t clusterTicks = 0;
    Children children(*this, cluster);
    Element child;
    while (children.next(child) == Children::Found::Child)
    {
        if (endsCluster(child.id))
        {
            if (!cluster.sizeNotGiven)
                noteClusterPastData();
            m_waitingTop = child;
            return;
        }
        switch (child.id)
        {
        case kIdTimestamp:
            if (const auto ticks = takeUnsigned(child))
                clusterTicks = static_cast<int64_t>(*ticks);
            break;
        case kIdSimpleBlock:
            if (const auto body = takeBlockBody(child, clusterTicks))
                readBlock(*body, child.idEnd, clusterTicks, nullptr);
            break;
        case kIdBlockGroup:
            if (takeExtent(child))
                readBlockGroup(child, clusterTicks);
            break;
        case kIdPosition:
        case kIdPrevSize:
        case kIdSilentTracks:
        case kIdVoid:
        case kIdCRC32:
            skip(child);
            break;
        default:
        {
            LTRACE(LT_WARN, 0, "Element " << child.id << " in a Cluster is of an unknown kind");
            int64_t number = -1, ticks = -1;
            if (skipUnknownChild(child, number, ticks, clusterTicks))
                noteUnknownInCluster(number, ticks, clusterTicks);
        }
        }
    }
}

// The whole data of a block; none where the file ends inside it, which is the end of the stream
std::optional<MatroskaDemuxer::Body> MatroskaDemuxer::takeBlockBody(Element& element, const int64_t clusterTicks)
{
    if (!takeExtent(element))
        return std::nullopt;
    Body body = readBody(element);
    if (body.whole)
        return body;
    uint8_t* bytes = body.bytes.release();
    noteCutOffBlock(&bytes, body.size, clusterTicks);
    return std::nullopt;
}

// A block with elements of its own around it, which are all read before the frames of the block are handled
void MatroskaDemuxer::readBlockGroup(const Element& group, const int64_t clusterTicks)
{
    // the additions are those of this group only, however its reading ends
    struct Emptied
    {
        std::vector<uint8_t>& bytes;
        ~Emptied() { bytes.clear(); }
    } const emptied{m_pendingAdditions};

    m_blockDiscardNs = 0;
    GroupFacts facts;
    std::optional<Body> block;
    int64_t blockPos = 0;
    int64_t lostTrack = -1, lostTicks = -1;
    const bool ended =
        eachChild(group,
                  [&](Element& child)
                  {
                      switch (child.id)
                      {
                      case kIdBlock:
                          block = takeBlockBody(child, clusterTicks);
                          blockPos = child.idEnd;
                          break;
                      case kIdBlockDuration:
                          // (a writer gives a subtitle whose end it does not know 2^32 - 1: no duration)
                          if (const auto ticks = takeUnsigned(child); ticks && *ticks != UINT32_MAX)
                              facts.duration = static_cast<int64_t>(*ticks);
                          break;
                      case kIdReferenceBlock:
                          if (takeSigned(child))
                              facts.hasReference = true;
                          break;
                      case kIdDiscardPadding:
                          if (const auto ns = takeSigned(child))
                              m_blockDiscardNs = *ns;
                          break;
                      case kIdBlockAdditions:
                          if (auto body = takeBinary(child))
                              keepPendingAdditions(body->bytes.release(), body->size);
                          break;
                      default:
                      {
                          LTRACE(LT_INFO, 0, "Element " << child.id << " in a BlockGroup is of an unknown kind");
                          int64_t number = -1, ticks = -1;
                          if (skipUnknownChild(child, number, ticks, clusterTicks))
                              noteUnknownInGroup(number, ticks, lostTrack, lostTicks);
                      }
                      }
                  });
    if (block)
        readBlock(*block, blockPos, clusterTicks, &facts);
    else if (ended)
        noteGroupWithoutBlock(lostTrack, lostTicks, clusterTicks);
}

// Makes the packets of one block, one for each of its frames. pos: where its size field is in the file; group: what the
// BlockGroup around it says, null for a SimpleBlock.
void MatroskaDemuxer::readBlock(const Body& block, const int64_t pos, const int64_t clusterTicks,
                                const GroupFacts* group)
{
    const int64_t discardNs = takeBlockDiscard();
    uint8_t* data = block.bytes.get();
    int left = block.size;

    uint64_t number = 0;
    const int numberBytes = readVarUint(data, left, &number);
    if (numberBytes < 0)
    {
        LTRACE(LT_ERROR, 0, "The track number of a block cannot be read");
        noteUnreadTrackNumber(clusterTicks);
        return;
    }
    data += numberBytes;
    left -= numberBytes;
    const int track = trackIndexByNumber(static_cast<int64_t>(number));
    static constexpr int HEAD_BYTES = 3;  // the time against that of the Cluster, and the flags
    if (track < 0 || left <= HEAD_BYTES)
    {
        LTRACE(LT_INFO, 0,
               "A block of track place " << track << ", " << left << " bytes after its number, is left out");
        noteStrayBlock(track, static_cast<int64_t>(number), left, data, clusterTicks);
        return;
    }
    const MatroskaTrack* record = tracks[track];
    if (record->stream_index < 0)
        return;
    const auto relative = static_cast<int16_t>(data[0] << 8 | data[1]);
    const int flags = data[2];
    data += HEAD_BYTES;
    left -= HEAD_BYTES;

    std::vector<int>& sizes = m_frameSizes;
    if (!FrameSizes(data, left, sizes).read(static_cast<Lacing>(flags >> 1 & 3)))
    {
        LTRACE(LT_INFO, 0, "The frame sizes of a block do not fit it");
        noteBadLaceSizes(track, relative, clusterTicks);
        return;
    }
    const int frames = static_cast<int>(sizes.size());
    if (blockOfOtherCodec(track, data, sizes.data(), frames, left, relative, clusterTicks))
        return;

    const bool isKey = group != nullptr ? !group->hasReference : (flags & BLOCK_KEY_BIT) != 0;
    const int64_t duration = group != nullptr ? group->duration : TIME_UNSET;
    const int64_t blockTicks = trackScaledTime(record, timeOfBlock(clusterTicks, relative));
    BlockTiming plan =
        planBlock(track, blockTicks, data, sizes.data(), frames, left, duration, isKey ? 1 : 0, discardNs);
    int64_t ticks = blockTicks;
    for (int n = 0; n < frames; data += sizes[n], left -= sizes[n], ++n)
    {
        if (!keepLace(plan, track, n, frames, data, sizes[n], ticks, duration))
            continue;
        struct OwnedPacket : MediaPacket
        {
            ~OwnedPacket() { freePayload(*this); }
        } packet;
        packet.presentTime = blockPacketPts(ticks, plan.timelineShiftNs);
        if (m_beginsPastClock && ticks > lastTimeCounted() && record->type == IOContextTrackType::SUBTITLE &&
            m_secondLook && m_takenPids.count(track + 1) != 0)
            THROW(ERR_SOURCE,
                  "The times of "
                      << m_sourceName
                      << " begin more than 18 years after 0, further than "
                         "tsMuxeR can count, so its subtitles cannot be kept in time. Leave them out, or write "
                         "the file with times that begin at 0 first.")
        packet.shownDuration = blockPacketDuration(record, duration);
        packet.sourcePos = pos;
        packet.trackNo = track + 1;
        packet.packetFlags = n == 0 && isKey ? PACKET_KEY_FLAG : 0;

        uint8_t* frame = data;
        int frameSize = sizes[n];
        if (!unpackFrame(record, frame, frameSize, left))
            return;
        noteBlockSideData(track, n, frames, packet.presentTime, ticks, duration, plan.timeline);
        if (record->parsed_priv_data != nullptr)
        {
            passBlockExtras(track, n, frames, discardNs);
            record->parsed_priv_data->extractData(&packet, frame, frameSize);
        }
        else if (frameSize > 0)
        {
            packet.payload = new uint8_t[frameSize];
            packet.payloadSize = frameSize;
            memcpy(packet.payload, frame, frameSize);
        }
        queuePacket(packet);
        packet.payload = nullptr;
        ticks = nextFrameTime(ticks, duration);
    }
}

// Turns a frame as the track stores it into the one its codec made: frame and size then name those bytes, in
// m_tmpBuffer where they are not the block's own. left: the bytes of the block from the frame on. False where the frame
// does not fit, which is said.
bool MatroskaDemuxer::unpackFrame(const MatroskaTrack* track, uint8_t*& frame, int& size, int left)
{
    m_tmpBuffer.clear();
    int stripped = 0;
    if (track->encodingAlgo == FRAMES_STRIPPED && !track->encodingAlgoPriv.empty())
    {
        stripped = static_cast<int>(track->encodingAlgoPriv.size());
        if (!prependStrippedBytes(track, stripped, size, frame, left))
            return false;
    }
    else if (track->encodingAlgo == FRAMES_ZLIB)
    {
        inflateFrame(frame, size);
        limitClusterUnpack(size);
        if (!m_tmpBuffer.isEmpty())  // else an empty frame, at a place that can be read
            frame = m_tmpBuffer.data();
        size = left = static_cast<int>(m_tmpBuffer.size());
    }
    if (!sliceFits(left, size, stripped))
        return false;
    size += stripped;
    return true;
}

// Unpacks a zlib stream into m_tmpBuffer. It stays empty where the stream cannot be unpacked whole, or is larger than a
// frame of its size may be: the packed size times 3, and times 3 again while that is below 10,000,000 bytes.
void MatroskaDemuxer::inflateFrame(const uint8_t* data, const int size)
{
    if (size <= 0)
        return;
    int64_t most = int64_t{size} * 3;
    while (most < 10000000) most *= 3;

    z_stream stream = {};
    if (inflateInit(&stream) != Z_OK)
        return;
    stream.next_in = const_cast<Bytef*>(data);
    stream.avail_in = static_cast<uInt>(size);
    int64_t room = (std::min)(most, int64_t{size} * 4 + 4096);
    int64_t unpacked = 0;
    int result = Z_OK;
    for (;;)
    {
        // one byte more than the limit shows a stream that goes past it
        m_tmpBuffer.resize(static_cast<unsigned>(room + 1));
        stream.next_out = m_tmpBuffer.data() + unpacked;
        stream.avail_out = static_cast<uInt>(room + 1 - unpacked);
        result = inflate(&stream, Z_NO_FLUSH);
        unpacked = room + 1 - static_cast<int64_t>(stream.avail_out);
        if (result != Z_OK || stream.avail_out > 0 || room == most)
            break;
        room = (std::min)(most, room * 4);
    }
    inflateEnd(&stream);
    if (result == Z_STREAM_END && unpacked <= most)
        m_tmpBuffer.resize(static_cast<unsigned>(unpacked));
    else
        m_tmpBuffer.clear();
}
