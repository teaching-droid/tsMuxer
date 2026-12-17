// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "lpcmStreamReader.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

#include <fs/systemlog.h>

#include "ioContextDemuxer.h"
#include "tsMuxer.h"  // V3_flags
#include "tsPacket.h"
#include "vodCoreException.h"
#include "vod_common.h"
#include "wave.h"

namespace
{
uint32_t FOUR_CC(const char a, const char b, const char c, const char d)
{
    return my_ntohl(static_cast<uint32_t>(a) << 24 | b << 16 | c << 8 | d);
}

// Sony Wave64. Every four character chunk id becomes a 16 byte GUID whose first four bytes are
// that same ASCII id, and every 32 bit size becomes 64 bit. Two details are easy to get wrong and
// are the whole reason a reader rejects a file: a chunk's size INCLUDES its own 24 byte header,
// and chunks are padded to an 8 byte boundary.
//
// With a WAVEFORMATPCMEX of 40 bytes the header comes to exactly 128 bytes and needs no padding:
//
//   0    riff GUID           16
//   16   size of the file     8   <- patched on close
//   24   wave GUID           16
//   40   fmt GUID            16
//   56   size of fmt chunk    8   = 16 + 8 + 40
//   64   WAVEFORMATPCMEX     40
//   104  data GUID           16
//   120  size of data chunk   8   <- patched on close
//   128  the audio
// Every chunk GUID begins with the four character id, and the remaining twelve bytes are NOT the
// same for all of them. The riff chunk has its own suffix; wave, fmt and data share a different
// one. Writing the riff suffix on all four produced a file that tsMuxeR itself read back happily,
// because its own detector compares only the first sixteen bytes, while readers that check the
// whole GUID refused it: "No 'data' chunk marker". The audio was never affected, only the
// thirty six bytes of those three GUIDs.
constexpr uint8_t W64_RIFF_SUFFIX[12] = {0x2E, 0x91, 0xCF, 0x11, 0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0x00, 0x00};
constexpr uint8_t W64_CHUNK_SUFFIX[12] = {0xF3, 0xAC, 0xD3, 0x11, 0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A};
constexpr int64_t W64_HEADER_SIZE = 128;
constexpr int64_t W64_RIFF_SIZE_OFFSET = 16;
constexpr int64_t W64_DATA_SIZE_OFFSET = 120;
constexpr int64_t W64_CHUNK_HEADER = 24;  // a 16 byte GUID and an 8 byte size

uint8_t* writeW64Guid(uint8_t* dst, const char* fourcc)
{
    // The suffix is chosen here rather than at the call sites so that a chunk added later cannot
    // quietly get the wrong one.
    const bool isRiff = memcmp(fourcc, "riff", 4) == 0;
    memcpy(dst, fourcc, 4);
    memcpy(dst + 4, isRiff ? W64_RIFF_SUFFIX : W64_CHUNK_SUFFIX, 12);
    return dst + 16;
}

uint8_t* writeLE64(uint8_t* dst, const uint64_t value)
{
    for (int i = 0; i < 8; ++i) dst[i] = static_cast<uint8_t>(value >> (i * 8));
    return dst + 8;
}
}  // namespace

static constexpr int m2tsFreqs[] = {0, 48000, 0, 0, 96000, 192000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static constexpr int MAX_HEADER_SIZE = 192;

// ** THE START BIT OF A HEADER IS NO DIFFERENCE BETWEEN TWO FRAMES. ** Bit 5 of the fourth byte of a header can be
// set on the first frame of a track and on no other. A frame is known as one by the header of the frame beside it,
// where frames are read (skipDamagedFrames) and where a track is known by its headers: two headers are the same
// where they differ in that bit only, so that such a first frame is a frame beside the second.
static bool sameHeader(const uint8_t* a, const uint8_t* b)
{
    return memcmp(a, b, 3) == 0 && ((a[3] ^ b[3]) & 0xdf) == 0;
}

// ** LPCM FRAMES THAT ARE NOT 5 MS LONG ARE KNOWN BY THEIR HEADERS. ** A track was taken for the LPCM of a transport
// stream only where every frame had one of the sizes a 5 ms frame of a disc has. A file can hold other frames, 360
// samples of 24 bit at every rate: its track was "Can't detect stream type", and a mux of it wrote nothing. Such a
// track is taken now where its headers say what it is: each has channels, a rate and a sample size the format has,
// a size that is a whole number of samples, and the channels, rate and sample size of the first one; each is the
// header of the frame before or after it, as the frames are read (skipDamagedFrames); and there are two of them, or
// one whose frame is whole, with fewer bytes than a header behind it.
// A header the format has: channels, a rate and a sample size it knows, a size that is a whole number of samples and
// no more than the frame that is read can hold (skipDamagedFrames).
static bool headerOfTheFormat(const uint8_t* p)
{
    static constexpr int CHANNELS[16] = {0, 1, 0, 2, 3, 3, 4, 4, 5, 6, 7, 8, 0, 0, 0, 0};
    const int size = AV_RB16(p);
    const int channels = CHANNELS[p[2] >> 4];
    const int sampleBytes = (p[3] >> 6) == 0 ? 0 : (p[3] >> 6) == 1 ? 2 : 3;
    // an odd number of channels is stored with one more
    const int block = ((channels + 1) & ~1) * sampleBytes;
    return block != 0 && m2tsFreqs[p[2] & 0x0f] != 0 && size != 0 && size % block == 0 &&
           size + 4 <= MAX_AV_PACKET_SIZE;
}

// A header where frames are read and where a track is checked for the listing (frameAt): a size that fits a frame,
// channels, a rate and a sample size
static bool plausibleHeader(const uint8_t* p)
{
    const int size = AV_RB16(p);
    return size > 0 && size + 4 <= MAX_AV_PACKET_SIZE && (p[2] >> 4) <= 11 && m2tsFreqs[p[2] & 0x0f] != 0 &&
           (p[3] >> 6) != 0;
}

// the header and the samples of the frame whose header is at p
static int64_t frameLength(const uint8_t* p) { return 4 + static_cast<int64_t>(AV_RB16(p)); }

// ** A RUN OF ONE VALUE IS NO FRAME. ** Samples of one value held for a while, as 01 40 01 40, look like a header
// whose frame is followed by the same header once more, again and again: behind damage they were taken for frames of
// another layout. Such bytes repeat 24 bytes on where the run has one value a channel, at 16 bit with up to six
// channels and at 24 bit with up to four, seven or eight; the header and the first samples of a frame of sound do
// not. A run of another period (16 bit with seven or eight channels, 24 bit with five or six, a tone) whose headers
// have another layout than the track is kept off where the next frame behind damage is looked for
// (frameBehindDamage) only where its frames do not reach as far as a frame of the track (runReaches): samples that
// repeat with the period of a frame of the track (an exact tone, one value a channel, a square wave) can reach so far,
// and such a run is taken there, as before. It is not kept off where the frame behind a frame is looked at (frameAt).
// A frame too short to hold the test is not tested.
static bool runOfOneValue(const uint8_t* p, const uint8_t* end)
{
    return end - p >= 36 && frameLength(p) >= 36 && memcmp(p, p + 24, 12) == 0;
}

// the same channels, rate and sample size; the start bit apart (sameHeader)
static bool sameLayout(const uint8_t* a, const uint8_t* b) { return a[2] == b[2] && ((a[3] ^ b[3]) & 0xdf) == 0; }

// The frames of the layout of the header at p, read by their sizes from p: 1 where they put a header of that layout
// span bytes or more on, or end exactly at the end of the data; 0 where they break before that, on four bytes that are
// no header of that layout; -1 where the data end first. A run in samples that do not repeat does not reach as far as
// a frame of the track (span), and a new layout does. Samples that repeat with the period of a frame of the track (an
// exact tone, one value a channel, a square wave) repeat its headers too, and a run in them can cross them and reach
// so far: such a run is taken, as every first two headers in a row were before. last, where given: the last header of
// the run.
static int runReaches(const uint8_t* p, const uint8_t* end, const int64_t span, const uint8_t** last = nullptr)
{
    const uint8_t* h = p;
    int reach = 1;
    for (;;)
    {
        const int64_t length = frameLength(h);
        if (end - h - length < 4)
        {
            reach = end - h == length ? 1 : -1;
            break;
        }
        if (!plausibleHeader(h + length) || !sameLayout(h + length, p))
        {
            reach = 0;
            break;
        }
        h += length;
        if (h - p >= span)
            break;
    }
    if (last != nullptr)
        *last = h;
    return reach;
}

// ** A LONE FRAME OF ANOTHER SIZE IS A FRAME. ** A header was taken where it was the header of the frame before, or
// where the header behind its frame was the same once more. A track whose frames all have one size but one, as the
// short last frame of a file of a join, lost that frame and the one in front of it, with two lines "data of the track
// is lost", although nothing was lost. A header is also taken now where the header behind its frame has the same
// channels, rate and sample size and is followed, behind its own frame, by the same header once more; or by one more
// frame of that layout and another size, followed by its same header (two such frames in a row, as where a file of a
// join ends on a short frame and the next begins with one). Such frames are also taken where they have the layout of
// the frame before and the frames behind them have another layout and reach as far as a frame of the track
// (runReaches): the next file of a join can have another layout, and the short frame in front of it was left out with
// the one before.
// before: the header of the frame before, or nullptr. A header is also taken where what would decide is not in the
// data yet; notYet, where given, is then set: the answer can change with more data (skipDamagedFrames). Where the data
// end exactly at the end of a frame it is not set: a track whose data stop there is taken as it is, and not held back
// until more of it comes, which can be the end of the whole input. A new layout behind lone frames is not taken before
// its frames are in the data: notYet is set, and the answer is no until then.
static bool headerConfirmed(const uint8_t* p, const uint8_t* before, const uint8_t* end, bool* notYet = nullptr)
{
    if (before != nullptr && sameHeader(p, before))
        return true;
    const int64_t rest = end - p;  // the bytes from p to the end of the data
    // what decides lies at "upTo" from p, and its header is not in the data: taken, and not yet decided
    const auto undecided = [&](const int64_t upTo)
    {
        if (notYet != nullptr && rest != upTo)
            *notYet = true;
        return true;
    };
    int64_t at = frameLength(p);
    if (rest - at < 4)
        return undecided(at);
    const uint8_t* const next = p + at;
    if (sameHeader(next, p))
        return true;
    // up to two frames of the same layout and other sizes, then the same header twice or a frame of another layout
    const uint8_t* q = p;
    for (int lone = 0; lone < 2; ++lone)
    {
        const uint8_t* const r = q + frameLength(q);
        if (!plausibleHeader(r))
            return false;
        if (!sameLayout(r, p))
        {
            const int reach = before != nullptr && sameLayout(p, before) ? runReaches(r, end, frameLength(before)) : 0;
            if (reach < 0 && notYet != nullptr)
                *notYet = true;
            return reach > 0;
        }
        at += frameLength(r);
        if (rest - at < 4)
            return undecided(at);
        if (sameHeader(p + at, r))
            return true;
        q = r;
    }
    return false;
}

// The header at p, or the header before it (or nullptr), once more among the samples of its frame, where the packets
// of a transport stream put it: a lost packet makes a frame shorter, and the header of the next frame then stands
// inside the length its own header gives. ** A HEADER IN THE SAMPLES IS NO LOSS WHERE NO LOST PACKET PUTS IT THERE. **
// Every copy was counted, and a whole frame whose samples held one by chance was left out at the end of the data, with
// a false "data of the track is lost". A frame comes in packets whose first one holds 170 bytes of it, every other
// one 184 and the last one the rest, with stuffing, and whole packets are lost: in front of such a header stand
// 170 + 184 j bytes of the frame (its last packet lost) or its length less 184 k. The 170 bytes are those behind the
// PES header of a disc and of tsMuxeR (14 bytes, a PTS only, no adaptation field); where the first packet has an
// adaptation field, a lost last packet is not seen this way (the frame is taken, as before). A lost packet inside the
// frame is seen whatever the first packet holds. Only these places are looked at.
static bool holdsHeader(const uint8_t* p, const uint8_t* before)
{
    const int64_t length = frameLength(p);
    const auto headerAt = [&](const int64_t at)
    { return sameHeader(p + at, p) || (before != nullptr && sameHeader(p + at, before)); };
    for (int64_t at = 170; at <= length - 4; at += 184)  // its last packet or packets lost
        if (headerAt(at))
            return true;
    for (int64_t at = length - 184; at >= 4; at -= 184)  // whole packets inside it lost
        if (headerAt(at))
            return true;
    return false;
}

// ** THE FRAME TO READ. ** One rule where frames are read (skipDamagedFrames) and where a track is checked for the
// listing: a header that can be one and is confirmed, and, where the header behind its frame is in the data, that one
// too. before: the header of the frame before, or nullptr. notYet: see headerConfirmed. ** A FRAME AT THE END OF THE
// DATA WAITS ONLY WHERE IT CAN BE DAMAGED. ** Where the data end at a frame or up to three bytes behind it, no header
// behind it confirms the frame: one that a lost packet had made shorter was handed on whole, with the start of the
// next frame in it, where its length ended exactly at the end of the data. notYet is set there now where the frame
// holds a header of the track among its samples where a lost packet puts it (holdsHeader), as such a frame does; a
// whole frame whose samples hold none there is taken at once.
static bool frameAt(const uint8_t* p, const uint8_t* before, const uint8_t* end, bool* notYet = nullptr)
{
    if (end - p < 4 || !plausibleHeader(p) || runOfOneValue(p, end) || !headerConfirmed(p, before, end, notYet))
        return false;
    if (end - p < frameLength(p) + 4)
    {
        if (notYet != nullptr && end - p >= frameLength(p) && holdsHeader(p, before))
            *notYet = true;
        return true;
    }
    const uint8_t* const next = p + frameLength(p);
    return plausibleHeader(next) && !runOfOneValue(next, end) && headerConfirmed(next, p, end, notYet);
}

// the first header from p on whose frame is followed by the same header once more
static uint8_t* twoHeadersInARow(uint8_t* p, const uint8_t* end)
{
    for (; end - p >= 4; ++p)
        if (plausibleHeader(p) && end - p >= frameLength(p) + 4 && sameHeader(p + frameLength(p), p) &&
            !runOfOneValue(p, end))
            return p;
    return nullptr;
}

// ** BEHIND DAMAGE THE NEXT FRAME HAS THE LAYOUT OF THE TRACK, OR BEGINS A NEW ONE. ** Samples that repeat, a tone or
// one value a channel, can hold "two headers in a row" of another layout, and they were handed on as frames; and where
// only the layout of the track was looked for, a track whose layout changed behind damage lost all of its new layout
// where the old one came back within the data at hand. The next frame is now the first two headers in a row
// (twoHeadersInARow) with the channels, rate and sample size of the track (layout: the header of the frame before, or
// nullptr where it is not known), or with another layout where their frames reach as far as a frame of the track
// (runReaches). Two headers of another layout that do not reach so far are passed over, with the run behind them.
// undecided, where given, is set where the data end before that is known; those two are taken then.
static uint8_t* frameBehindDamage(uint8_t* p, const uint8_t* end, const uint8_t* layout, bool* undecided = nullptr)
{
    while ((p = twoHeadersInARow(p, end)) != nullptr)
    {
        if (layout == nullptr || sameLayout(p, layout))
            return p;
        const uint8_t* last = p;
        const int reach = runReaches(p, end, frameLength(layout), &last);
        if (reach != 0)
        {
            if (reach < 0 && undecided != nullptr)
                *undecided = true;
            return p;
        }
        p += last - p + 1;  // on behind the last header of the run
    }
    return nullptr;
}

// firstCut: the data are one header of the format and a part of its frame, no more
static bool framesByTheirHeaders(const uint8_t* buffer, const uint8_t* end, bool& firstCut)
{
    firstCut = false;
    int headers = 0;
    const uint8_t* before = nullptr;  // the header of the frame before
    const uint8_t* p = buffer;
    while (end - p >= 4)
    {
        const int size = AV_RB16(p);
        if (!headerOfTheFormat(p))
            return false;
        if (headers > 0 && (p[2] != buffer[2] || (p[3] & 0xc0) != (buffer[3] & 0xc0)))
            return false;
        ++headers;
        if (end - p < 4 + size)
        {
            firstCut = headers == 1;
            return headers >= 2;  // the last frame is cut by the end of the data
        }
        const uint8_t* const next = p + 4 + size;
        if (!headerConfirmed(p, before, end))
            return false;  // a frame alone among frames of other sizes is not read
        before = p;
        p = next;
    }
    return headers >= 1;  // fewer bytes than a header are left: they are no frame (flushPacket)
}

// ** DAMAGE IN THE FIRST DATA OF A TRACK DOES NOT HIDE THE TRACK. ** A track is taken for LPCM where every frame of
// the data first read fits. One transport packet lost in those data makes a frame shorter, the next header is then
// looked for in samples, and the answer was "not LPCM" for the whole track: nothing of it was read. Such data are
// taken where they begin with a header of the format and hold, somewhere, four frames in a row with one header of
// that layout. The reading of frames leaves the damaged frame out and says so (skipDamagedFrames).
static bool framesBehindDamage(const uint8_t* buffer, const uint8_t* end)
{
    if (end - buffer < 4 || !headerOfTheFormat(buffer))
        return false;
    for (const uint8_t* q = buffer; end - q >= 4; ++q)
    {
        if (q[2] != buffer[2] || (q[3] & 0xc0) != (buffer[3] & 0xc0) || !headerOfTheFormat(q))
            continue;
        const uint8_t* p = q;
        int run = 1;
        for (; run < 4; ++run)
        {
            const uint8_t* const next = p + 4 + AV_RB16(p);
            if (end - next < 4 || !sameHeader(next, p))
                break;
            p = next;
        }
        if (run == 4)
            return true;
    }
    return false;
}

static const uint32_t RIFF_SMALL = FOUR_CC('r', 'i', 'f', 'f');
static const uint32_t RIFF_LARGE = FOUR_CC('R', 'I', 'F', 'F');
static const uint32_t RF64_ID = FOUR_CC('R', 'F', '6', '4');
static const uint32_t BW64_ID = FOUR_CC('B', 'W', '6', '4');
// the first four bytes of a WAV, Wave64, RF64 or BW64 file
static bool riffId(const uint32_t id) { return id == RIFF_SMALL || id == RIFF_LARGE || id == RF64_ID || id == BW64_ID; }

using namespace wave_format;

int LPCMStreamReader::getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors)
{
    if (m_headerType == LPCMHeaderType::htNone)
        if (!detectLPCMType(m_buffer, m_bufEnd - m_buffer))
            return 0;
    uint8_t* frame = findFrame(m_buffer, m_bufEnd);
    if (frame == nullptr)
        return 0;
    int skipBytes = 0;
    int skipBeforeBytes = 0;
    // the header only: the samples are turned into a WAV where the frame is read (readPacket)
    m_lookOnly = true;
    const int len = decodeFrame(frame, m_bufEnd, skipBytes, skipBeforeBytes);
    m_lookOnly = false;
    if (len < 1)
        return 0;

    // Blu-ray core specifications Table 9-11 - HDMV LPCM audio registration descriptor
    uint8_t* curPos = dstBuff;
    *curPos++ = static_cast<uint8_t>(TSDescriptorTag::REGISTRATION);  // descriptor tag
    *curPos++ = 8;                                                    // descriptor length
    *curPos++ = 'H';
    *curPos++ = 'D';
    *curPos++ = 'M';
    *curPos++ = 'V';
    *curPos++ = 0xff;  // stuffing_bits

    *curPos++ = static_cast<uint8_t>(TSDescriptorTag::LPCM);  // descriptor tag
    const int audio_presentation_type = (bdChannels() > 2) ? 6 : (bdChannels() == 2) ? 3 : 1;
    const int sampling_frequency = (m_freq == 192000) ? 5 : (m_freq == 96000) ? 4 : 1;
    *curPos++ = static_cast<uint8_t>(audio_presentation_type << 4 | sampling_frequency);
    *curPos++ = static_cast<uint8_t>((m_bitsPerSample - 12) << 4 | 0x3f);  // bits_per_sample (2 bits), stuffing_bits

    return static_cast<int>(curPos - dstBuff);
}

int LPCMStreamReader::decodeLPCMHeader(const uint8_t* buff)
{
    const int audio_data_payload_size = AV_RB16(buff);
    const int channelsIndex = buff[2] >> 4;
    m_lfeExists = false;
    m_backCentre = false;
    switch (channelsIndex)
    {
    case 0:
    case 1:
        m_channels = 1;
        break;
    case 2:
    case 3:
        m_channels = 2;
        break;
    case 4:
        m_channels = 3;
        break;
    // 2/1 and 3/1: left, right (and centre) and ONE surround, which is the back centre speaker; neither has an LFE.
    // They were read as 2.1 and 3.1, so a demux gave the surround as the LFE.
    case 5:
        m_channels = 3;
        m_backCentre = true;
        break;
    case 6:
        m_channels = 4;
        m_backCentre = true;
        break;
    case 7:
        m_channels = 4;
        break;
    case 8:
        m_channels = 5;
        break;
    case 9:
        m_channels = 6;
        m_lfeExists = true;
        break;
    case 10:
        m_channels = 7;
        break;
    case 11:
        m_channels = 8;
        m_lfeExists = true;
        break;
    default:;
    }
    const int sampling_index = buff[2] & 0x0f;
    m_freq = m2tsFreqs[sampling_index];
    const uint8_t bits_per_sample = buff[3] >> 6;
    if (bits_per_sample > 0)
        m_bitsPerSample = static_cast<uint16_t>(12 + 4 * bits_per_sample);
    return audio_data_payload_size;
}

void LPCMStreamReader::storeChannelData(const uint8_t* start, const uint8_t* end, const int chNum, uint8_t* tmpData,
                                        const int mch) const
{
    const int ch1SampleSize = (m_bitsPerSample == 20 ? 3 : m_bitsPerSample / 8);
    const int fullSampleSize = mch * ch1SampleSize;
    const int offset = ch1SampleSize * (chNum - 1);
    const uint8_t* curPos = start + offset;
    uint8_t* dst = tmpData;
    for (; curPos < end; curPos += fullSampleSize)
    {
        for (int j = 0; j < ch1SampleSize; j++) *dst++ = curPos[j];
    }
}

void LPCMStreamReader::restoreChannelData(uint8_t* start, const uint8_t* end, const int chNum, const uint8_t* tmpData,
                                          const int mch) const
{
    const int ch1SampleSize = (m_bitsPerSample == 20 ? 3 : m_bitsPerSample / 8);
    const int fullSampleSize = mch * ch1SampleSize;
    const int offset = ch1SampleSize * (chNum - 1);
    uint8_t* curPos = start + offset;
    const uint8_t* src = tmpData;
    for (; curPos < end; curPos += fullSampleSize)
    {
        for (int j = 0; j < ch1SampleSize; j++) curPos[j] = *src++;
    }
}

void LPCMStreamReader::copyChannelData(uint8_t* start, const uint8_t* end, const int chFrom, const int chTo,
                                       const int mch) const
{
    // int mch = m_channels + (m_channels%2==1 ? 1 : 0);
    const int ch1SampleSize = (m_bitsPerSample == 20 ? 3 : m_bitsPerSample / 8);
    const int fullSampleSize = mch * ch1SampleSize;
    int offset = ch1SampleSize * (chFrom - 1);
    const uint8_t* src = start + offset;
    offset = ch1SampleSize * (chTo - 1);
    uint8_t* dst = start + offset;
    for (; src < end; src += fullSampleSize)
    {
        for (int j = 0; j < ch1SampleSize; j++) dst[j] = src[j];
        dst += fullSampleSize;
    }
}

void LPCMStreamReader::removeChannel(uint8_t* start, const uint8_t* end, const int cnNum, const int mch) const
{
    // int mch = m_channels + (m_channels%2==1 ? 1 : 0);
    assert(mch == cnNum);
    const int ch1SampleSize = (m_bitsPerSample == 20 ? 3 : m_bitsPerSample / 8);
    const int fullSampleSize = mch * ch1SampleSize;
    uint8_t* dst = start;
    for (const uint8_t* curPos = start; curPos < end; curPos += fullSampleSize)
    {
        memmove(dst, curPos, fullSampleSize);
        dst += fullSampleSize - ch1SampleSize;
    }
}

// ** A WAV'S CHANNELS ON A DISC. ** A Blu-ray LPCM track has a fixed set of layouts: 1/0, 2/0, 3/0, 2/1, 3/1, 2/2, 3/2,
// 3/2+LFE, 3/4 and 3/4+LFE, the single surround of 2/1 and 3/1 being the back centre. The layout was chosen by the
// number of channels and the LFE bit alone, so a WAV whose speakers are not one of them went onto the disc in the wrong
// places: the LFE of 2.1 and 3.1 played as the surround, the centre of 4.0 as the left surround, the LFE of 4.1 as the
// centre, and the back centre of 6.0 as the LFE. The WAV's own speakers now choose the layout. A layout the disc has
// is written as it is; an LFE without a layout of its own (2.1, 3.1, 4.1) and side or back pairs without a centre get
// the next larger layout with silent channels, every channel at its own speaker; and speakers a disc has no place for
// (a back centre beside a pair, top speakers) are refused. A mask that does not name one speaker per channel says
// nothing, and the channels are taken as before.
void LPCMStreamReader::planBdLayout(const uint32_t mask)
{
    m_bdMap.clear();
    m_backCentre = false;
    m_bdRefusal.clear();
    std::vector<uint32_t> order;  // the speaker of each channel, in the order of the WAV
    for (uint32_t bit = 1; bit != 0; bit <<= 1)
        if (mask & bit)
            order.push_back(bit);
    if (static_cast<int>(order.size()) != m_channels || m_channels < 2)
        return;
    const uint32_t known = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                           SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT | SPEAKER_BACK_CENTER | SPEAKER_SIDE_LEFT |
                           SPEAKER_SIDE_RIGHT;
    // ** REFUSED FOR A DISC AND A TS ONLY. ** A layout a Blu-ray does not have was refused here, for every output and
    // for the listing, although a demux and a Matroska output keep the WAV's own channels. The reason is kept, and a
    // disc or a TS refuses the track with it (discLayoutRefusal).
    const auto refuse = [&](const char* why)
    {
        std::ostringstream text;
        text << "The WAV of track " << m_streamIndex << " has the speaker layout 0x" << std::hex << mask << std::dec
             << ", and " << why;
        m_bdRefusal = text.str();
        m_bdMap.clear();
        m_backCentre = false;
    };
    if (mask & ~known)
    {
        refuse("a Blu-ray LPCM track has no place for some of its speakers (such as top or front centre-side ones).");
        return;
    }
    const bool backPair = (mask & (SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT)) == (SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT);
    const bool sidePair = (mask & (SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT)) == (SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT);
    if (((mask & (SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT)) && !backPair) ||
        ((mask & (SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT)) && !sidePair) ||
        (mask & (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT)) != (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT))
    {
        refuse("one speaker of a left and right pair is missing, which no Blu-ray LPCM layout has.");
        return;
    }
    const bool lfe = mask & SPEAKER_LOW_FREQUENCY;
    const bool centre = mask & SPEAKER_FRONT_CENTER;
    if (mask & SPEAKER_BACK_CENTER)
    {
        if (backPair || sidePair || lfe)
        {
            refuse("its back centre comes with other surround speakers or an LFE, which no Blu-ray LPCM layout has.");
            return;
        }
        m_backCentre = true;  // 2/1 or 3/1, in the order of the WAV
        return;
    }
    // The layout on the disc, in the order of a WAV: what the code below and convertWavToPCM's remap expect
    std::vector<uint32_t> target;
    const uint32_t first = backPair ? SPEAKER_BACK_LEFT : SPEAKER_SIDE_LEFT;
    const uint32_t second = backPair ? SPEAKER_BACK_RIGHT : SPEAKER_SIDE_RIGHT;
    if (!backPair && !sidePair)
    {
        if (!lfe)
            return;  // 2/0 or 3/0
        target = {SPEAKER_FRONT_LEFT,    SPEAKER_FRONT_RIGHT, SPEAKER_FRONT_CENTER,
                  SPEAKER_LOW_FREQUENCY, SPEAKER_BACK_LEFT,   SPEAKER_BACK_RIGHT};
    }
    else if (backPair != sidePair)
    {
        if (centre || !lfe)
            return;  // 2/2, 3/2 or 3/2+LFE
        target = {SPEAKER_FRONT_LEFT, SPEAKER_FRONT_RIGHT, SPEAKER_FRONT_CENTER, SPEAKER_LOW_FREQUENCY, first, second};
    }
    else
    {
        if (centre)
            return;  // 3/4 or 3/4+LFE
        target = {SPEAKER_FRONT_LEFT, SPEAKER_FRONT_RIGHT, SPEAKER_FRONT_CENTER};
        if (lfe)
            target.push_back(SPEAKER_LOW_FREQUENCY);
        for (const uint32_t s : {SPEAKER_BACK_LEFT, SPEAKER_BACK_RIGHT, SPEAKER_SIDE_LEFT, SPEAKER_SIDE_RIGHT})
            target.push_back(s);
    }
    for (const uint32_t speaker : target)
    {
        const auto at = std::find(order.begin(), order.end(), speaker);
        m_bdMap.push_back(at == order.end() ? -1 : static_cast<int>(at - order.begin()));
    }
    if (bdChannels() > 6 && m_freq == 192000)
    {
        refuse(
            "with silent channels added for a disc layout it would have more than the 6 channels a disc carries at "
            "192 kHz.");
        return;
    }
    LTRACE(LT_INFO, 2,
           "The WAV of track " << m_streamIndex << " has " << static_cast<int>(m_channels)
                               << " channels in a layout a Blu-ray does not have; it is written with " << bdChannels()
                               << " channels, the missing ones silent, each channel at its own speaker.");
}

int LPCMStreamReader::convertWavToPCM(uint8_t* start, uint8_t* end)
{
    if (!m_rateRefusal.empty())
        THROW(ERR_USAGE, m_rateRefusal)
    if (!m_bdRefusal.empty())
        THROW(ERR_USAGE, m_bdRefusal << " Convert it to stereo, 5.1 or 7.1 before muxing it to " << m_bdOutput << ".")
    // int mch = m_channels; // + (m_channels%2==1 ? 1 : 0);
    const int ch1SampleSize = (m_bitsPerSample == 20 ? 3 : m_bitsPerSample / 8);
    const int fullSampleSize = m_channels * ch1SampleSize;
    const int sourceFullSize = m_channels * sourceSampleBytes();
    if (end - start < sourceFullSize)
        return 0;
    int64_t cLen = end - start;
    cLen -= cLen % sourceFullSize;
    end = start + cLen;
    // ** A BLU-RAY LPCM TRACK AT 192 KHZ HAS AT MOST 6 CHANNELS. ** Its rate is at most 27.648 Mbit/s, 6 channels of 24
    // bit at 192 kHz. A WAV of 7 or 8 channels at 192 kHz was written into the frame buffer of 17,284 bytes anyway,
    // 23,040 bytes for 24 bit 7.1: a crash. It is refused, as a WAV that needs silent channels to reach
    // such a layout already was.
    if (bdChannels() > 6 && m_freq == 192000)
        THROW(ERR_USAGE, "Track " << m_streamIndex << " has " << bdChannels()
                                  << " channels at 192 kHz. A Blu-ray LPCM track (and a TS) carries at most 6 channels "
                                     "at 192 kHz. Convert it to 96 kHz or to 6 channels, or mux it into a Matroska "
                                     "file.")
        {
            const int64_t frameSamples = (end - start) / sourceFullSize;
            if (frameSamples * ((bdChannels() + 1) & ~1) * ch1SampleSize + 4 >
                static_cast<int64_t>(sizeof(m_tmpFrameBuffer)))
                THROW(ERR_USAGE, "Track " << m_streamIndex << ": a frame of LPCM is larger than a disc carries.")
        }
    // 0. samples a disc does not take, as 16 or 24 bit ones
    if (m_srcBits)
    {
        convertSamples(start, end);
        start = m_convBuffer.data();
        end = start + m_convBuffer.size();
    }

    // 1. convert byte order to little endian
    if (m_bitsPerSample == 16)
    {
        for (auto curPos = UnalignedPtr<uint16_t>(start); curPos < UnalignedPtr<uint16_t>(end); ++curPos)
            *curPos = my_htons(*curPos);
    }
    else if (m_bitsPerSample > 16)
    {
        for (uint8_t* curPos = start; curPos < end - 2; curPos += 3)
        {
            const uint8_t tmp = curPos[0];
            curPos[0] = curPos[2];
            curPos[2] = tmp;
        }
    }
    // 1b. The disc layout: the WAV's channels in their places, silent channels where the layout has more (planBdLayout)
    int ch = m_channels;
    if (!m_bdMap.empty())
    {
        ch = bdChannels();
        const int64_t samples = (end - start) / fullSampleSize;
        m_bdBuffer.resize(static_cast<size_t>(samples * ch * ch1SampleSize));
        uint8_t* out = m_bdBuffer.data();
        for (const uint8_t* in = start; in < end; in += fullSampleSize)
            for (const int from : m_bdMap)
            {
                if (from >= 0)
                    memcpy(out, in + from * ch1SampleSize, ch1SampleSize);
                else
                    memset(out, 0, ch1SampleSize);
                out += ch1SampleSize;
            }
        start = m_bdBuffer.data();
        end = start + m_bdBuffer.size();
    }
    const int64_t chFullSize = (end - start) / ch;
    // 2. Remap channels to Blu-ray standard
    if (ch == 6)
    {
        const auto tmpData = new uint8_t[static_cast<size_t>(chFullSize)];
        storeChannelData(start, end, 4, tmpData, ch);    // copy channel 6(LFE) to tmpData
        copyChannelData(start, end, 5, 4, ch);           // Shift RS
        copyChannelData(start, end, 6, 5, ch);           // Shift LS
        restoreChannelData(start, end, 6, tmpData, ch);  // copy LFE to channel #4
        delete[] tmpData;
    }
    else if (ch == 7)
    {
        const auto tmpData = new uint8_t[static_cast<size_t>(chFullSize)];

        storeChannelData(start, end, 4, tmpData, ch);  // copy channel 8(LFE) to tmpData
        copyChannelData(start, end, 6, 4, ch);
        copyChannelData(start, end, 5, 6, ch);
        restoreChannelData(start, end, 5, tmpData, ch);

        delete[] tmpData;
    }
    else if (ch == 8)
    {
        const auto lfeData = new uint8_t[static_cast<size_t>(chFullSize)];

        storeChannelData(start, end, 4, lfeData, ch);  // copy channel 8(LFE) to tmpData
        copyChannelData(start, end, 7, 4, ch);
        copyChannelData(start, end, 8, 7, ch);
        restoreChannelData(start, end, 8, lfeData, ch);

        delete[] lfeData;
    }
    // 3. transfer to frame buffer and Add X channel (zero channel for padding if needed)
    uint8_t* dst = m_tmpFrameBuffer + (m_needPCMHdr ? 4 : 0);
    const uint8_t* src = start;
    const int outSampleSize = ch * ch1SampleSize;
    for (; src < end; src += outSampleSize)
    {
        memcpy(dst, src, outSampleSize);
        dst += outSampleSize;
        if (ch % 2 == 1)
        {
            memset(dst, 0, ch1SampleSize);
            dst += ch1SampleSize;
        }
    }
    assert(dst < m_tmpFrameBuffer + sizeof(m_tmpFrameBuffer));
    // 4. add LPCM frame header
    if (m_needPCMHdr)
    {
        const int audio_data_payload_size = (m_bitsPerSample == 20 ? 24 : m_bitsPerSample) * m_freq *
                                            ((ch + 1) & 0xfe) / 8 / 200;  // 5 ms frame len. 1000/5 = 200
        // int audio_data_payload_size = dst - (m_tmpFrameBuffer + 4);
        m_tmpFrameBuffer[0] = static_cast<uint8_t>(audio_data_payload_size >> 8);
        m_tmpFrameBuffer[1] = audio_data_payload_size & 0xff;
        int channelsIndex = 1;
        switch (ch)
        {
        case 2:
            channelsIndex = 3;
            break;
        // 3/0 or 2/1, 2/2 or 3/1: the single surround of 2/1 and 3/1 is the back centre (m_backCentre). A WAV with an
        // LFE and three or four channels has no layout of its own on a disc: planBdLayout gives it 3/2+LFE. It got the
        // 2/1 and 3/1 codes, so its LFE played as the surround.
        case 3:
            channelsIndex = m_backCentre ? 5 : 4;
            break;
        case 4:
            channelsIndex = m_backCentre ? 6 : 7;
            break;
        case 5:
            channelsIndex = 8;
            break;
        case 6:
            channelsIndex = 9;
            break;
        case 7:
            channelsIndex = 10;
            break;
        case 8:
            channelsIndex = 11;
            break;
        default:;
        }
        int sampling_index = 1;
        if (m_freq == 96000)
            sampling_index = 4;
        else if (m_freq == 192000)
            sampling_index = 5;
        m_tmpFrameBuffer[2] = (channelsIndex << 4 | sampling_index) & 0xff;
        const int bits_per_sample = (m_bitsPerSample - 12) / 4;
        // Bit 5 of this byte was set on the first frame of every output file (m_firstFrame is
        // re-armed by onSplitEvent). A disc leaves it clear on every frame, and setting it was
        // the single byte that stopped a remuxed LPCM track from being bit-identical to its
        // source. m_firstFrame is still needed in demux mode, where it triggers the WAV header,
        // so only this use is dropped.
        m_tmpFrameBuffer[3] = (bits_per_sample << 6) & 0xff;
    }
    return static_cast<int>(dst - m_tmpFrameBuffer);
}

int LPCMStreamReader::convertLPCMToWAV(uint8_t* start, uint8_t* end)
{
    const int mch = m_channels + (m_channels % 2 == 1 ? 1 : 0);
    // ** A HEADER WITH NO CHANNELS OR NO SAMPLE SIZE GIVES NO SOUND. ** A header can name a number of channels or a
    // sample size the format does not have. With no channels the length of a channel was divided by 0, and with no
    // sample size the channels were stepped through 0 bytes at a time, without end. Such a frame is no sound.
    if (mch == 0 || (m_bitsPerSample != 16 && m_bitsPerSample != 20 && m_bitsPerSample != 24))
        return 0;
    // ** ONLY WHOLE SAMPLE FRAMES ARE TURNED INTO A WAV. ** A frame whose size is no whole number of sample frames (a
    // size from a damaged header) was worked on up to its last byte: the part of a sample frame at its end was turned
    // round and moved channel by channel past that end, and one byte past the buffer one channel is held in
    // meanwhile. That part is no sound: it is left out.
    if (const int frameBytes = mch * (m_bitsPerSample == 16 ? 2 : 3); frameBytes > 0)
        end = start + (end - start) / frameBytes * frameBytes;
    const int64_t ch1FullSize = (end - start) / mch;

    if (m_lastChannelRemapPos != start)
    {
        m_lastChannelRemapPos = start;

        // 1. convert byte order to little endian
        if (m_bitsPerSample == 16)
        {
            for (auto curPos = UnalignedPtr<uint16_t>(start); curPos < UnalignedPtr<uint16_t>(end); ++curPos)
                *curPos = my_ntohs(*curPos);
        }
        else if (m_bitsPerSample > 16)
        {
            for (uint8_t* curPos = start; curPos < end; curPos += 3)
            {
                const uint8_t tmp = curPos[0];
                curPos[0] = curPos[2];
                curPos[2] = tmp;
            }
        }
        // 2. Remap channels to WAV standard
        if (m_channels == 1)
        {
            removeChannel(start, end, 2, mch);
        }
        else if (m_channels == 3)
        {
            removeChannel(start, end, 4, mch);
        }
        else if (m_channels == 5)
        {
            removeChannel(start, end, 6, mch);
        }
        else if (m_channels == 6)
        {
            const auto tmpData = new uint8_t[static_cast<size_t>(ch1FullSize)];
            storeChannelData(start, end, 6, tmpData, mch);    // copy channel 6(LFE) to tmpData
            copyChannelData(start, end, 5, 6, mch);           // Shift RS
            copyChannelData(start, end, 4, 5, mch);           // Shift LS
            restoreChannelData(start, end, 4, tmpData, mch);  // copy LFE to channel #4
            delete[] tmpData;
        }
        else if (m_channels == 7)
        {
            const auto tmpData = new uint8_t[static_cast<size_t>(ch1FullSize)];

            storeChannelData(start, end, 4, tmpData, mch);  // copy channel 8(LFE) to tmpData
            copyChannelData(start, end, 5, 4, mch);
            copyChannelData(start, end, 6, 5, mch);
            restoreChannelData(start, end, 6, tmpData, mch);

            delete[] tmpData;
        }
        else if (m_channels == 8)
        {
            const auto lfeData = new uint8_t[static_cast<size_t>(ch1FullSize)];

            storeChannelData(start, end, 8, lfeData, mch);
            copyChannelData(start, end, 7, 8, mch);
            copyChannelData(start, end, 4, 7, mch);
            restoreChannelData(start, end, 4, lfeData, mch);

            delete[] lfeData;
        }
        if (m_channels == 7)
            removeChannel(start, end, 8, mch);
    }

    return static_cast<int>(end - start - (m_channels % 2 == 1 ? ch1FullSize : 0));
}

uint8_t* LPCMStreamReader::findSubstr(const char* pattern, uint8_t* buff, const uint8_t* end)
{
    const size_t patternLen = strlen(pattern);
    for (uint8_t* curPos = buff; curPos < end - patternLen; curPos++)
    {
        for (size_t j = 0; j < patternLen; j++)
        {
            if (curPos[j] != static_cast<uint8_t>(pattern[j]))
                break;
            if (j == patternLen - 1)
                return curPos;
        }
    }
    return nullptr;
}

int LPCMStreamReader::decodeWaveHeader(uint8_t* buff, uint8_t* end)
{
    if (end - buff < 20)
        return NOT_ENOUGH_BUFFER;
    uint8_t* curPos = buff;
    // if (m_channels == 0)
    {
        // The format chunk can sit at any address, as in two WAV files joined: it is copied into an aligned struct
        // rather than read through a pointer cast to it, which reads misaligned fields (undefined behaviour).
        alignas(WAVEFORMATPCMEX) uint8_t fmtCopy[sizeof(WAVEFORMATPCMEX)] = {};
        const auto* waveFormatPCMEx = reinterpret_cast<const WAVEFORMATPCMEX*>(fmtCopy);
        const uint8_t* fmtPos;
        uint64_t fmtSize;
        // A WAV whose audio comes with no format chunk before it ended in a division by zero ("Floating point
        // exception"): the format of its samples, which the format chunk gives, was never known. The chunks are
        // walked by their sizes from the header on; one that runs past the data read stops the walk.
        if (m_headerType == LPCMHeaderType::htWAVE && end - buff >= 12)
            for (const uint8_t* c = buff + 12; end - c >= 8;)
            {
                if (memcmp(c, "fmt ", 4) == 0)
                    break;
                if (memcmp(c, "data", 4) == 0)
                    THROW(ERR_SOURCE,
                          "The WAVE file has no format chunk before its audio, so the format of its "
                          "samples is not known. The file is damaged or is no WAV file.")
                const uint32_t size = loadUnaligned<uint32_t>(c + 4);
                if (size > static_cast<uint32_t>(end - c - 8))
                    break;
                c += 8 + size + (size & 1);
            }
        if (m_headerType == LPCMHeaderType::htWAVE64)
        {
            curPos = findSubstr("fmt ", buff, end);
            if (curPos == nullptr || curPos + sizeof(GUID) + 8 >= end)
                return NOT_ENOUGH_BUFFER;
            uint8_t* tmpPos = curPos + sizeof(GUID);
            fmtSize = loadUnaligned<uint64_t>(tmpPos);
            if (curPos + fmtSize >= end)
                return NOT_ENOUGH_BUFFER;
            fmtPos = tmpPos + 8;
        }
        else
        {
            curPos = findSubstr("fmt ", buff, end);
            if (curPos == nullptr || curPos + 8 >= end)
                return NOT_ENOUGH_BUFFER;
            fmtSize = loadUnaligned<uint32_t>(curPos + 4);
            if (curPos + 8 + fmtSize >= end)
                return NOT_ENOUGH_BUFFER;
            curPos += 8;
            fmtPos = curPos;
        }
        memcpy(fmtCopy, fmtPos, std::min<size_t>(sizeof(fmtCopy), static_cast<size_t>(end - fmtPos)));

        m_channels = static_cast<uint8_t>(waveFormatPCMEx->nChannels);
        if (m_channels > 8)
            THROW(ERR_SOURCE,
                  "Too many channels: " << static_cast<int>(m_channels) << ". Maximum supported value is 8(7.1)")
        if (m_channels == 0)
            THROW(ERR_SOURCE, "Invalid channels count: 0. WAVE header is invalid.")
        m_freq = waveFormatPCMEx->nSamplesPerSec;
        // A rate a disc does not have is kept for a Matroska output and a demux (piecesPerSecond); a disc and a TS
        // refuse it (discRateRefusal).
        if (m_freq < 1000 || m_freq > 768000)
            THROW(ERR_SOURCE, (m_containerType == ContainerType::ctNone || m_containerType == ContainerType::ctLPCM
                                   ? "The WAVE file has a sample rate of "
                                   : "The PCM track has a sample rate of ")
                                  << m_freq << " Hz, which is no rate of sound tsMuxeR reads (1000 to 768000 Hz).")
        m_rateRefusal.clear();
        if (m_freq != 48000 && m_freq != 96000 && m_freq != 192000)
        {
            std::ostringstream text;
            text << "Track " << m_streamIndex << " is PCM at " << m_freq
                 << " Hz, and the LPCM of a Blu-ray disc and of a transport stream has the rates 48000, 96000 and "
                    "192000 Hz only. Convert it with convert=lpcm on its line (by your ffmpeg, see --ffmpeg), or "
                    "mux it into a Matroska file, which keeps its rate.";
            m_rateRefusal = text.str();
        }
        m_bitsPerSample = waveFormatPCMEx->wBitsPerSample;
        // 8 bit, 32 bit and floating point samples were refused ("Bit depth 32 is not supported for LPCM format"). A
        // demux and a Matroska output now keep them as they are, and a disc or a TS, whose LPCM is 16, 20 or 24 bit,
        // gets them converted (convertSamples): 8 bit to 16, 32 bit and floating point to 24.
        m_srcFloat = waveFormatPCMEx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                     (waveFormatPCMEx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                      waveFormatPCMEx->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        m_srcBits = 0;
        if (m_srcFloat)
        {
            if (m_bitsPerSample != 32 && m_bitsPerSample != 64)
                THROW(ERR_SOURCE, "The WAVE file holds floating point samples of " << m_bitsPerSample
                                                                                   << " bits; only 32 and 64 bit "
                                                                                      "floating point is read.")
            m_srcBits = m_bitsPerSample;
            m_bitsPerSample = 24;
        }
        else if (m_bitsPerSample == 8 || m_bitsPerSample == 32)
        {
            m_srcBits = m_bitsPerSample;
            m_bitsPerSample = m_srcBits == 8 ? 16 : 24;
        }
        else if (m_bitsPerSample != 16 && m_bitsPerSample != 20 && m_bitsPerSample != 24)
        {
            THROW(ERR_SOURCE, "Bit depth " << m_bitsPerSample
                                           << " is not supported for LPCM format. Allowed values: 8, 16, 20, 24 and "
                                              "32 bit, and 32 and 64 bit floating point.")
        }
        // ** THE FILES OF A JOIN IN ONE FORMAT, WHERE THE OUTPUT NEEDS IT. ** A Matroska output and a demux give the
        // format once, in the track's header: a later file of another sample size, rate or channel count was noise
        // there (a 24 bit WAV joined with a 16 bit one lost 64,000 samples). Such a join is refused for them. A disc
        // and a TS give the sample size in every frame, and a join of 16, 20 and 24 bit files plays there, as before;
        // one with samples that are converted (8 bit, 32 bit, floating point) is refused for every output, as their
        // frames are counted in the samples of the file.
        {
            const uint64_t format = static_cast<uint64_t>(m_freq) << 24 | static_cast<uint64_t>(m_channels) << 16 |
                                    static_cast<uint64_t>(m_srcBits ? m_srcBits : m_bitsPerSample) << 1 |
                                    (m_srcFloat ? 1 : 0);
            const bool converted = m_srcBits != 0;
            if (m_firstFormat != 0 && format != m_firstFormat && (m_demuxMode || converted || m_firstConverted))
                THROW(ERR_SOURCE, "The WAV files joined in track "
                                      << m_streamIndex << " differ in sample rate, channels or sample size, which "
                                      << (m_demuxMode ? "a Matroska output or a demux gives once for the whole track"
                                                      : "a track of 8 bit, 32 bit or floating point samples cannot")
                                      << ". Convert them to one format first.")
            if (m_firstFormat == 0)
                m_firstConverted = converted;
            m_firstFormat = format;
        }
        if (static_cast<int64_t>(sourceSampleBytes()) * m_channels * m_freq / piecesPerSecond() > MAX_AV_PACKET_SIZE)
            THROW(ERR_SOURCE, "The WAVE file has " << static_cast<int>(m_channels) << " channels of "
                                                   << (m_srcBits ? m_srcBits : m_bitsPerSample) << " bit at " << m_freq
                                                   << " Hz, more than tsMuxeR reads in one frame. Convert it to 32 bit "
                                                      "floating point or to 24 bit first.")
        m_lfeExists = false;
        if (waveFormatPCMEx->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        {
            // The samples fill the container size wBitsPerSample, the valid bits are only their top bits. A disc
            // knows 20 bit samples in a 24 bit container, so a valid size of up to 20 bits in 24 is written as 20
            // bit; any other valid size keeps the container size, which also sets the sample stride.
            const uint16_t validBits = waveFormatPCMEx->Samples.wValidBitsPerSample;
            if (m_bitsPerSample == 24 && !m_srcBits && validBits && validBits <= 20)
                m_bitsPerSample = 20;
            m_lfeExists = waveFormatPCMEx->dwChannelMask & SPEAKER_LOW_FREQUENCY;
            int speakers = 0;
            for (uint32_t m = waveFormatPCMEx->dwChannelMask; m; m &= m - 1) ++speakers;
            m_srcMask = speakers == m_channels ? static_cast<uint32_t>(waveFormatPCMEx->dwChannelMask) : 0;
            planBdLayout(waveFormatPCMEx->dwChannelMask);
            if (!(waveFormatPCMEx->SubFormat == KSDATAFORMAT_SUBTYPE_PCM) && !m_srcFloat)
                THROW(ERR_SOURCE, "Unsupported WAVE format. Only PCM audio is supported.")
        }
        else if (waveFormatPCMEx->wFormatTag == 0x01 || waveFormatPCMEx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
        {  // standard format
            m_srcMask = 0;
            // ** SAID ONCE. ** The header is read again after the first read (m_needSync) and for the stream's
            // descriptor, and each read printed this warning again; so did the reader that only looks at the file to
            // tell what it holds (stream 0), before the track's own.
            static const char* const defaultLayout[] = {
                "L R LFE", "L R BL BR", "L R C BL BR", "L R C LFE BL BR", "L R C BL BR SL SR", "L R C LFE BL BR SL SR"};
            if (m_channels > 2)
            {
                m_lfeExists = m_channels == 3 || m_channels == 6 || m_channels == 8;
                if (!m_noMaskSaid && m_streamIndex > 0)
                    LTRACE(LT_WARN, 2,
                           "Warning! Multi channels WAVE file for stream "
                               << m_streamIndex
                               << " do not contain channels configuration info. Applying default value: "
                               << defaultLayout[m_channels - 3]);
                m_noMaskSaid = true;
            }
        }
        else
            THROW(ERR_SOURCE, "Unsupported WAVE format. wFormatTag: " << waveFormatPCMEx->wFormatTag)
        if ((waveFormatPCMEx->wFormatTag == 0x01 || waveFormatPCMEx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) &&
            m_channels > 2)
            planBdLayout(getWaveChannelMask(m_channels, m_lfeExists));
        // A Wave64 chunk is padded to 8 bytes: an 18 byte format (42 with its header) has 6 pad bytes,
        // and the chunks after it were looked for from inside them.
        if (m_headerType == LPCMHeaderType::htWAVE64)
            fmtSize = (fmtSize + 7) & ~static_cast<uint64_t>(7);
        curPos += fmtSize;
    }

    // The chunks between the format and the audio are stepped over by their own sizes: a LIST
    // chunk of tags, a bext chunk, an iPhone FLLR filler or a JUNK pad. The audio used to be looked
    // for only in the first 192 bytes after the format, so behind a larger chunk the header itself
    // was taken for audio: a WAV with a 1 KB tag chunk began with 1,076 bytes of noise. A chunk is
    // only stepped over when its name is four printable characters; anything else is searched as
    // before.
    const bool wave64 = m_headerType == LPCMHeaderType::htWAVE64;
    const int chunkHeaderSize = wave64 ? static_cast<int>(sizeof(GUID)) + 8 : 8;
    bool walked = false;
    while (true)
    {
        if (end - curPos < chunkHeaderSize)
            return NOT_ENOUGH_BUFFER;
        if (memcmp(curPos, "data", 4) == 0)
        {
            walked = true;
            break;
        }
        bool printable = true;
        for (int i = 0; i < 4; ++i) printable = printable && curPos[i] >= 0x20 && curPos[i] < 0x7f;
        if (!printable)
            break;
        uint64_t chunkSize;  // the whole chunk, its header included
        if (wave64)
        {
            chunkSize = loadUnaligned<uint64_t>(curPos + sizeof(GUID));
            if (chunkSize < static_cast<uint64_t>(chunkHeaderSize))
                break;
            chunkSize = (chunkSize + 7) & ~static_cast<uint64_t>(7);
        }
        else
        {
            const uint32_t bodySize = loadUnaligned<uint32_t>(curPos + 4);
            chunkSize = 8 + static_cast<uint64_t>(bodySize) + (bodySize & 1);
            // A chunk of odd size is followed by a pad byte of 0, but some writers leave it out:
            // the next chunk's name then begins where the pad byte would be.
            if ((bodySize & 1) && chunkSize <= static_cast<uint64_t>(end - curPos) && curPos[chunkSize - 1] != 0)
                --chunkSize;
        }
        if (chunkSize > static_cast<uint64_t>(DEFAULT_FILE_BLOCK_SIZE))
            THROW(ERR_SOURCE, "WAVE header: the chunk '" << std::string(reinterpret_cast<char*>(curPos), 4)
                                                         << "' before the audio is " << chunkSize
                                                         << " bytes. A chunk of more than " << DEFAULT_FILE_BLOCK_SIZE
                                                         << " bytes before the audio is not supported.")
        if (chunkSize > static_cast<uint64_t>(end - curPos))
            return NOT_ENOUGH_BUFFER;
        curPos += chunkSize;
    }
    if (!walked)
    {
        const uint8_t* searchFrom = curPos;  // curPos is null when nothing is found
        curPos = findSubstr("data", curPos, smallerOf(curPos + MAX_HEADER_SIZE, end));
        if (curPos == nullptr)
        {
            return end < searchFrom + MAX_HEADER_SIZE ? NOT_ENOUGH_BUFFER : 0;
            // 'riff' header was wrong detected, it is just data
        }
    }

    if (m_headerType == LPCMHeaderType::htWAVE)
    {
        if (curPos + 8 >= end)
            return NOT_ENOUGH_BUFFER;
        curPos += 4;  // skip 'data' identifier
        const uint32_t dataSize = loadUnaligned<uint32_t>(curPos);
        if (dataSize == 0)
            m_openSizeWaveFormat = true;
        // RF64 and BW64: the data chunk says 0xFFFFFFFF, and the ds64 chunk, right after the header, gives the size
        // (riffSize, dataSize, sampleCount, each 64 bits). A BW64 file carries chunks after its audio (chna, axml),
        // which would be read as audio up to the end of the file.
        if (m_rf64 && dataSize == UINT32_MAX && end - buff >= 12 + 8 + 16 && memcmp(buff + 12, "ds64", 4) == 0)
        {
            const uint64_t ds64Data = loadUnaligned<uint64_t>(buff + 12 + 8 + 8);
            setDataChunkSize(static_cast<int64_t>(ds64Data), ds64Data != 0);
        }
        else
            // 0 and 0xFFFFFFFF are written when the size is not known yet, by a stream writer or for
            // a file past 4 GB: the audio then runs to the end of the file.
            setDataChunkSize(dataSize, dataSize != 0 && dataSize != UINT32_MAX);
        curPos += 4;
    }
    else
    {
        if (curPos + sizeof(GUID) + 8 >= end)
            return NOT_ENOUGH_BUFFER;
        curPos += sizeof(GUID);
        // For w64, data length includes data metadata (16 bytes) and size (8 bytes)
        const int64_t dataSize = loadUnaligned<int64_t>(curPos) - 24;
        setDataChunkSize(dataSize, dataSize > 0);
        curPos += 8;
    }
    // AC-3, DTS and other coded sound is carried over S/PDIF and HDMI as IEC 61937 bursts in 16 bit stereo PCM, and a
    // WAV can hold such a capture. It was muxed as 2.0 LPCM without a word, which a player plays as noise. A burst
    // begins with the preamble words Pa 0xF872 and Pb 0x4E1F (IEC 61937-1), stored little-endian in a WAV.
    // A container hands its PCM on as a WAV too (Matroska A_PCM, the PCM of an MP4 or MOV file).
    lookForBursts(curPos, end, false);
    return static_cast<int>(curPos - buff);
}

// The preamble of a burst in the samples, in the first 64 KB of them. In a Blu-ray LPCM track (htM2TS) the samples
// are stored high byte first, so the preamble is F8 72 4E 1F. That track was muxed as noise without a word, and a
// Matroska track was warned of as "the WAVE file". Said by the reader of the track only (its number is 1 or more),
// not again by the one that probes the file first; the listing of the track says it.
void LPCMStreamReader::lookForBursts(const uint8_t* p, const uint8_t* end, const bool bigEndian)
{
    if (m_burstsFound || m_burstScanLeft <= 0 || m_bitsPerSample != 16 || m_srcBits || m_channels != 2 || end - p < 4)
        return;
    static constexpr uint8_t LE[] = {0x72, 0xF8, 0x1F, 0x4E};
    static constexpr uint8_t BE[] = {0xF8, 0x72, 0x4E, 0x1F};
    const uint8_t* preamble = bigEndian ? BE : LE;
    const ptrdiff_t span = (std::min)(static_cast<ptrdiff_t>(m_burstScanLeft), end - p);
    m_burstScanLeft -= span;
    for (const uint8_t* q = p; q + 4 <= p + span; q += 4)
        if (memcmp(q, preamble, 4) == 0)
        {
            m_burstsFound = true;
            break;
        }
    if (!m_burstsFound || m_burstsSaid || m_streamIndex <= 0)
        return;
    m_burstsSaid = true;
    const bool file = m_containerType == ContainerType::ctNone || m_containerType == ContainerType::ctLPCM;
    LTRACE(LT_WARN, 2,
           "Warning: " << (file ? "the WAVE file of track " : "the PCM of track ") << m_streamIndex
                       << " holds coded sound, such as AC-3 or DTS, packed as IEC 61937 bursts for S/PDIF or "
                          "HDMI, not PCM. It is muxed as 2.0 LPCM, which a player plays as noise. Take the coded "
                          "sound out of the file first and mux that.");
}

void LPCMStreamReader::setDataChunkSize(const int64_t size, const bool known)
{
    m_curChunkLen = size > 0 ? size : 0;
    m_chunkSizeKnown = known && size > 0;
    m_afterData = false;
    if (m_headerType == LPCMHeaderType::htWAVE64)
        m_dataPad = static_cast<int>((8 - (m_curChunkLen + 24) % 8) % 8);
    else
        m_dataPad = static_cast<int>(m_curChunkLen & 1);
}

// The data chunk has ended. A WAV can go on with a chunk of tags (LIST, id3, bext, JUNK and more),
// with another data chunk, or with another whole file joined to it. Each of these used to be read
// as audio: the counter of the data chunk's bytes reaching 0 also meant "size unknown", so a 1 MB
// JUNK chunk after 10 s of audio became 5 s of noise. Returns the bytes to step over now (a pad
// byte or a chunk header), with a chunk's body left in m_skipRest; 0 when audio or a file header
// follows; NOT_ENOUGH_BUFFER when more bytes are needed to tell.
int LPCMStreamReader::stepAfterData(uint8_t* buff, uint8_t* end)
{
    const bool wave64 = m_headerType == LPCMHeaderType::htWAVE64;
    if (m_dataPad > 0)
    {
        // A writer may leave out the pad byte; it is stepped over only where it is 0, as written.
        if (end - buff < m_dataPad)
            return NOT_ENOUGH_BUFFER;
        int n = 0;
        while (n < m_dataPad && buff[n] == 0) ++n;
        m_dataPad = 0;
        return n;
    }
    if (end - buff < 4)
        return NOT_ENOUGH_BUFFER;
    const uint32_t id = loadUnaligned<uint32_t>(buff);
    if (riffId(id))
    {
        m_afterData = false;  // another file: its header is read as at the start
        return 0;
    }
    const int chunkHeaderSize = wave64 ? static_cast<int>(sizeof(GUID)) + 8 : 8;
    if (end - buff < chunkHeaderSize)
        return NOT_ENOUGH_BUFFER;
    if (memcmp(buff, "data", 4) == 0)
    {
        if (wave64)
        {
            const int64_t dataSize = loadUnaligned<int64_t>(buff + sizeof(GUID)) - 24;
            setDataChunkSize(dataSize, dataSize > 0);
        }
        else
        {
            const uint32_t dataSize = loadUnaligned<uint32_t>(buff + 4);
            setDataChunkSize(dataSize, dataSize != 0 && dataSize != UINT32_MAX);
        }
        return chunkHeaderSize;
    }
    // A chunk name is four letters, digits, spaces or underscores. Anything else, or a chunk
    // claiming more than 256 MB, is taken for audio as before: the data size may have been
    // written wrongly, and losing audio is worse than keeping a tag as sound.
    bool name = true;
    for (int i = 0; i < 4; ++i) name = name && (isalnum(buff[i]) || buff[i] == ' ' || buff[i] == '_');
    // The chunk's own size without its pad, which is stepped over like the data chunk's.
    const uint64_t chunkSize = wave64 ? loadUnaligned<uint64_t>(buff + sizeof(GUID))
                                      : 8 + static_cast<uint64_t>(loadUnaligned<uint32_t>(buff + 4));
    if (!name || chunkSize < static_cast<uint64_t>(chunkHeaderSize) || chunkSize > (256ull << 20))
    {
        m_afterData = false;
        m_chunkSizeKnown = false;
        return 0;
    }
    LTRACE(LT_INFO, 2,
           "WAVE: the chunk '" << std::string(reinterpret_cast<char*>(buff), 4) << "' after the audio (" << chunkSize
                               << " bytes) is not audio and is skipped.");
    m_skipRest = static_cast<int64_t>(chunkSize) - chunkHeaderSize;
    m_dataPad = static_cast<int>(wave64 ? (8 - chunkSize % 8) % 8 : chunkSize & 1);
    return chunkHeaderSize;
}

int LPCMStreamReader::decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes)
{
    skipBeforeBytes = skipBytes = 0;
    if (m_headerType == LPCMHeaderType::htM2TS)
    {
        // ** A HEADER IS READ ONLY WHERE ITS FOUR BYTES ARE THERE. ** One to three bytes at the end of the data were
        // read as a header with the bytes behind the data, and the rate, channels and sample size were taken from
        // them.
        if (end - buff < 4)
            return NOT_ENOUGH_BUFFER;
        // ** THE CHECK OF A TRACK FOR THE LISTING TAKES A FRAME BY THE RULE OF THE MUX. ** It took every 4 bytes where
        // a frame ended for a header. Behind a frame that a lost packet had made shorter, it read samples as headers,
        // and the listing gave a rate of 0 kHz and channels and a sample size from those samples, or "Can't detect
        // stream type", while the mux read the track. The check now takes a frame where the mux would (frameAt), and
        // behind damage it looks for the next frame by the search of the mux (findFrame); it still asks for as many
        // frames in a row there as for any other codec. Fewer bytes than a header behind the last frame are no frame
        // (flushPacket): they are stepped over.
        if (m_testMode && !frameAt(buff, m_testBeforeKnown ? m_testBefore : nullptr, end))
            return 0;
        const int audio_data_payload_size = decodeLPCMHeader(buff);
        if (end - buff < audio_data_payload_size + 4)
            return NOT_ENOUGH_BUFFER;
        if (m_testMode)
        {
            memcpy(m_testBefore, buff, 4);  // of a whole frame only
            m_testBeforeKnown = true;
        }
        const int64_t tail = end - (buff + 4 + audio_data_payload_size);
        const int strayBytes = m_testMode && tail < 4 ? static_cast<int>(tail) : 0;
        // ** THE LENGTH OF A FRAME COMES FROM ONE HEADER, TAKEN WHEN THE FRAME IS WHOLE. ** The size was kept from the
        // frame last found whole, the rate, channels and sample size from the header last looked at: where the bytes
        // behind a lost packet looked like a header at the end of the data, the time of the hole was worked out from
        // both, and the sound behind it came early. All four are kept together, from a whole frame only. The bytes of
        // a second: an odd number of channels is stored with one more, 20 and 24 bits in three bytes.
        const int sampleBytes = m_bitsPerSample < 16 ? 0 : m_bitsPerSample == 16 ? 2 : 3;
        m_m2tsPayload = audio_data_payload_size;
        m_m2tsPerSecond = static_cast<int64_t>(m_freq) * ((m_channels + 1) & ~1) * sampleBytes;
        lookForBursts(buff + 4, buff + 4 + audio_data_payload_size, true);
        if (m_demuxMode && !m_lookOnly && !m_testMode)
        {
            const int32_t newSize = convertLPCMToWAV(buff + 4, buff + 4 + audio_data_payload_size);
            skipBytes = audio_data_payload_size - newSize;
            skipBeforeBytes = 4;
            return newSize;
        }
        skipBytes = strayBytes;
        return 4 + audio_data_payload_size;  // 4 byte header + payload
    }
    if (m_headerType == LPCMHeaderType::htWAVE || m_headerType == LPCMHeaderType::htWAVE64)
    {
        int hdrSize = 0;
        if (end - buff < 4)
            return NOT_ENOUGH_BUFFER;

        const auto curPtr32 = UnalignedPtr<uint32_t>(buff);
        if (m_curChunkLen == 0 && riffId(*curPtr32))
        {
            if (end - buff < 8)
                return NOT_ENOUGH_BUFFER;
            if (!m_openSizeWaveFormat || curPtr32[1] == 0)
            {
                hdrSize = decodeWaveHeader(buff, end);
                if (hdrSize == NOT_ENOUGH_BUFFER)
                    return NOT_ENOUGH_BUFFER;
                skipBeforeBytes = hdrSize;
                if (m_needSync)
                {
                    // decode header again. A data size of 0 (open) sets the flag below on this first
                    // read, and the second read then took the header for audio.
                    m_curChunkLen = 0;
                    m_openSizeWaveFormat = false;
                }
            }
        }
        if (m_frameRest == 0)
        {
            if (m_bitsPerSample == 0)
                return 0;  // can't decode frame

            // 5 ms frames = 1 s / 200, at the rates of a disc (piecesPerSecond)
            const int reqFrameLen = sourceSampleBytes() * m_channels * (m_freq / piecesPerSecond());
            int frameLen = reqFrameLen;
            // a chunk can contain several frames, but a frame canot be bigger than a chunck
            if (m_curChunkLen)
                frameLen = static_cast<int>(smallerOf(reqFrameLen, m_curChunkLen));
            if (end - buff < frameLen + hdrSize)
                return NOT_ENOUGH_BUFFER;
            const int sampleSize = sourceSampleBytes() * m_channels;
            m_frameRest = reqFrameLen - (frameLen / sampleSize * sampleSize);
            if (m_frameRest == reqFrameLen)
                m_frameRest = 0;
            else
                m_needPCMHdr = true;
            return frameLen;
        }
        if (end - buff < m_frameRest + hdrSize)
            return NOT_ENOUGH_BUFFER;
        const int frameLen = m_frameRest;
        m_frameRest = 0;
        m_needPCMHdr = false;
        return frameLen;
    }
    return 0;
}

uint8_t* LPCMStreamReader::findFrame(uint8_t* buff, uint8_t* end)
{
    if (m_headerType == LPCMHeaderType::htNone)
    {
        if (!detectLPCMType(buff, end - buff))
            return nullptr;
        if (m_testMode && m_headerType == LPCMHeaderType::htM2TS)
        {
            memcpy(m_testFirst, buff, 4);  // detection takes the track by this header
            m_testFirstKnown = true;
        }
    }
    // ** THE CHECK OF A TRACK FINDS THE NEXT FRAME BEHIND DAMAGE WITH THE LAYOUT OF THE TRACK. ** It took the first two
    // headers in a row, and samples that repeat in a damaged frame gave a chain of frames of another layout: the
    // listing named that layout. The check of a track (decodeFrame) takes a frame where the data begin, else the next
    // frame as the mux finds it (frameBehindDamage), for the layout of the first header of the data.
    if (m_testMode && m_headerType == LPCMHeaderType::htM2TS && !frameAt(buff, nullptr, end))
        return frameBehindDamage(buff + 1, end, m_testFirstKnown ? m_testFirst : nullptr);
    return buff;
}

// ** A FRAME OF LPCM FROM A TRANSPORT STREAM LASTS AS LONG AS ITS SAMPLES. ** The frame of a disc's LPCM is 5 ms long,
// and every frame read from a transport stream was counted as 5 ms. Its header gives the size of its samples, and a
// file can hold frames of another length: 240 samples a frame at 96 or 192 kHz are 2.5 and 1.25 ms, and such a track
// was laid over twice and four times its length, without a word. A frame whose size is not that of 5 ms is now counted
// by the samples it holds; a frame of 5 ms as before.
double LPCMStreamReader::getFrameDuration()
{
    if (m_frameRest != 0)
        return 0;
    // of the frame last found whole (decodeFrame)
    if (m_headerType == LPCMHeaderType::htM2TS && m_m2tsPayload > 0 && m_m2tsPerSecond > 0 &&
        static_cast<int64_t>(m_m2tsPayload) * 200 != m_m2tsPerSecond)
        return static_cast<double>(INTERNAL_PTS_FREQ) * m_m2tsPayload / static_cast<double>(m_m2tsPerSecond);
    return static_cast<double>(INTERNAL_PTS_FREQ) / piecesPerSecond();  // 5 ms frames at the rates of a disc
}

void LPCMStreamReader::fillDiscoveryData(StreamDiscoveryData& data)
{
    SimplePacketizerReader::fillDiscoveryData(data);  // sampleRate, channels
    data.bitsPerSample = m_bitsPerSample;
}

void LPCMStreamReader::applyDiscoveryData(const StreamDiscoveryData& data)
{
    if (data.sampleRate > 0)
        m_freq = data.sampleRate;
    if (data.channels > 0)
        m_channels = static_cast<uint8_t>(data.channels);
    if (data.bitsPerSample > 0)
        m_bitsPerSample = static_cast<uint16_t>(data.bitsPerSample);
}

const std::string LPCMStreamReader::getStreamInfo()
{
    std::ostringstream str;
    const int mch = m_channels + (m_channels % 2 == 1 ? 1 : 0);
    const uint32_t bitrate = (m_bitsPerSample == 20 ? 24 : m_bitsPerSample) * m_freq * mch;
    str << "Bitrate: " << bitrate / 1000 << "Kbps  ";
    // 44.1KHz and 22.05KHz, not 44KHz and 22KHz
    str << "Sample Rate: " << m_freq / 1000;
    if (int rest = m_freq % 1000; rest > 0)
    {
        std::string digits = std::to_string(1000 + rest).substr(1);
        while (digits.back() == '0') digits.pop_back();
        str << "." << digits;
    }
    str << "KHz  ";
    str << "Channels: ";
    if (m_lfeExists)
        str << static_cast<int>(m_channels) - 1 << ".1";
    else
        str << static_cast<int>(m_channels);
    if (m_srcBits)
        str << "  Bits per sample: " << m_srcBits << "bit" << (m_srcFloat ? " float" : "") << ", " << m_bitsPerSample
            << " bit on a disc or a TS";
    else
        str << "  Bits per sample: " << m_bitsPerSample << "bit";
    if (m_burstsFound)
        str << "  (holds coded sound packed for S/PDIF or HDMI, IEC 61937: plays as noise)";
    return str.str();
}

// 8 bit samples, unsigned in a WAV, become 16 bit exactly. 32 bit integers become 24 bit, exactly where their lowest
// byte is 0 (24 bit sound in a 32 bit container), else rounded to the nearest. Floating point samples become 24 bit
// rounded to the nearest, those above full scale (beyond -1.0 to 1.0) clipped. Each loss is said once, with its time.
void LPCMStreamReader::convertSamples(const uint8_t* start, const uint8_t* end)
{
    const int inBytes = m_srcBits / 8;
    const int outBytes = m_bitsPerSample / 8;
    const auto count = static_cast<size_t>((end - start) / inBytes);
    m_convBuffer.resize(count * static_cast<size_t>(outBytes));
    uint8_t* out = m_convBuffer.data();
    bool lowBits = false;
    int64_t clipped = 0;
    constexpr int32_t MAX24 = 8388607;
    constexpr int32_t MIN24 = -8388608;
    for (const uint8_t* in = start; in + inBytes <= end; in += inBytes)
    {
        int32_t v;
        if (m_srcFloat)
        {
            double f;
            if (inBytes == 4)
            {
                const uint32_t bits = in[0] | in[1] << 8 | in[2] << 16 | static_cast<uint32_t>(in[3]) << 24;
                float x;
                memcpy(&x, &bits, 4);
                f = x;
            }
            else
            {
                uint64_t bits = 0;
                for (int i = 7; i >= 0; --i) bits = bits << 8 | in[i];
                memcpy(&f, &bits, 8);
            }
            double s = f * 8388608.0;
            if (s != s)  // not a number
                s = 0;
            if (f > 1.0 || f < -1.0)  // above full scale; 1.0 itself is full scale, one step above the largest 24 bit
                ++clipped;
            if (s > MAX24 || s < MIN24)
                s = s > 0 ? MAX24 : MIN24;
            v = static_cast<int32_t>(std::lrint(s));
        }
        else if (inBytes == 1)
            v = (in[0] - 128) * 256;
        else
        {
            const auto s = static_cast<int32_t>(in[0] | in[1] << 8 | in[2] << 16 | static_cast<uint32_t>(in[3]) << 24);
            if (in[0] == 0)
                v = s >> 8;
            else
            {
                lowBits = true;
                v = static_cast<int32_t>((static_cast<int64_t>(s) + 128) >> 8);
                if (v > MAX24)
                    v = MAX24;
            }
        }
        out[0] = static_cast<uint8_t>(v);
        out[1] = static_cast<uint8_t>(v >> 8);
        if (outBytes == 3)
            out[2] = static_cast<uint8_t>(v >> 16);
        out += outBytes;
    }
    const double at = m_freq ? static_cast<double>(m_convSamples) / m_freq : 0;
    m_convSamples += static_cast<int64_t>(count) / (m_channels ? m_channels : 1);
    if (!m_convertSaid)
    {
        m_convertSaid = true;
        LTRACE(LT_INFO, 2,
               "Track " << m_streamIndex << ": its " << m_srcBits << " bit" << (m_srcFloat ? " floating point" : "")
                        << " samples are written as " << m_bitsPerSample << " bit LPCM, the sizes a disc and a TS carry"
                        << (m_srcBits == 8 ? ", exactly." : "."));
    }
    if (lowBits && !m_lowBitsSaid)
    {
        m_lowBitsSaid = true;
        LTRACE(LT_WARN, 2,
               "Warning: track " << m_streamIndex << " holds 32 bit samples whose lowest 8 bits are not 0, from "
                                 << doubleToStr(at, 3)
                                 << " s on. They are rounded to the 24 bits a disc and a TS carry, which loses those "
                                    "bits. A Matroska output keeps all 32.");
    }
    m_clipped += clipped;
    if (clipped && !m_clipSaid)
    {
        m_clipSaid = true;
        LTRACE(LT_WARN, 2,
               "Warning: track " << m_streamIndex << " holds floating point samples above full scale, from "
                                 << doubleToStr(at, 3)
                                 << " s on. A disc and a TS carry integer samples, so they are clipped to full scale "
                                    "there. A Matroska output keeps them as they are.");
    }
}

void LPCMStreamReader::writePESExtension(PESPacket* pesPacket, const MediaPacket& avPacket) {}

int LPCMStreamReader::writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                                        PriorityDataInfo* priorityData)
{
    uint8_t* curPos = dstBuffer;
    if (m_demuxMode)
    {
        if (m_firstFrame)
        {
            // The RIFF header is 68 bytes and the Wave64 one is 128. The check here used to ask
            // for sizeof(WAVEFORMATPCMEX) + 8, which is 48, so it passed for a buffer that could
            // not hold what was about to be written into it.
            const int64_t headerSize = m_demuxToW64 ? W64_HEADER_SIZE : 68;
            if (dstEnd - dstBuffer < headerSize)
                THROW(ERR_INTERNAL_ERROR, "LPCM stream error: Not enough buffer for writing headers")
            if (m_demuxToW64)
            {
                curPos = writeW64Guid(curPos, "riff");
                curPos = writeLE64(curPos, 0);  // the file size, patched when the file closes
                curPos = writeW64Guid(curPos, "wave");
                curPos = writeW64Guid(curPos, "fmt ");
                curPos = writeLE64(curPos, W64_CHUNK_HEADER + sizeof(WAVEFORMATPCMEX));
            }
            else
            {
                // write wave header
                for (const char c : "RIFF\xff\xff\xff\xffWAVEfmt ") *curPos++ = c;
                curPos--;
                const auto fmtSize = UnalignedPtr<uint32_t>(curPos);
                *fmtSize = static_cast<uint32_t>(sizeof(WAVEFORMATPCMEX));
                curPos += 4;
            }
            const auto waveFormatPCMEx = reinterpret_cast<WAVEFORMATPCMEX*>(curPos);
            // A demux keeps 8 bit, 32 bit and floating point samples as they are, and says so
            const auto bitsPerSample = static_cast<uint16_t>(keptBits());
            waveFormatPCMEx->wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            waveFormatPCMEx->nChannels = m_channels;
            waveFormatPCMEx->nSamplesPerSec = m_freq;
            waveFormatPCMEx->nAvgBytesPerSec =
                m_channels * m_freq * (m_srcBits ? m_srcBits / 8 : (m_bitsPerSample + 4) >> 3);
            waveFormatPCMEx->nBlockAlign = m_channels * bitsPerSample / 8;
            waveFormatPCMEx->wBitsPerSample = bitsPerSample;
            waveFormatPCMEx->cbSize = 22;  // After this to GUID
            waveFormatPCMEx->Samples.wValidBitsPerSample = m_srcBits ? m_srcBits : m_bitsPerSample;
            waveFormatPCMEx->dwChannelMask =
                m_srcMask ? m_srcMask : getWaveChannelMask(m_channels, m_lfeExists, m_backCentre);
            waveFormatPCMEx->SubFormat = m_srcFloat ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
            curPos += sizeof(WAVEFORMATPCMEX);
            if (m_demuxToW64)
            {
                curPos = writeW64Guid(curPos, "data");
                curPos = writeLE64(curPos, 0);  // the data size, patched when the file closes
                assert(curPos - dstBuffer == W64_HEADER_SIZE);
            }
            else
            {
                for (const char c : "data\xff\xff\xff\xff") *curPos++ = c;
                curPos--;
            }
        }
    }
    /*
    if (m_headerType == htM2TS) {
            m_firstFrame = false;
            return curPos - dstBuffer; // frames already has right LPCM headers
    }
    */
    m_firstFrame = false;
    return static_cast<int>(curPos - dstBuffer);
}

void LPCMStreamReader::setHeadersType(const LPCMHeaderType value) { m_headerType = value; }

// ** A TRACK DECLARED AS LPCM IS LISTED ON A FEW WHOLE FRAMES BEHIND DAMAGE. ** The check of a track for the listing
// asked for ten frames in a row behind every break, and a track whose first frames lost a packet every few frames was
// "Can't detect stream type", while a typed line read it. A track its transport stream declares as LPCM (stream type
// 0x80) asks for as many as the other codecs so declared (see SimplePacketizerReader::checkStream); every one of them
// is a frame by the rule of the mux (frameAt).
bool LPCMStreamReader::declaredByContainer() const
{
    return (m_containerType == ContainerType::ctTS || m_containerType == ContainerType::ctM2TS) &&
           m_containerDataType == TRACKTYPE_PCM;
}

bool LPCMStreamReader::detectLPCMType(uint8_t* buffer, const int64_t len)
{
    if (len == 0)
        return false;

    if (m_containerDataType == TRACKTYPE_WAV)
    {
        m_headerType = LPCMHeaderType::htWAVE;
        return true;
    }

    // The tests below read up to the 16 bytes of a Wave64 identifier: of a shorter file they read past its end
    if (len < 16)
        return false;

    const uint8_t* end = buffer + len;
    // An RF64 or BW64 file (EBU Tech 3306, ITU-R BS.2088), the WAV of more than 4 GB, begins "RF64" or "BW64" in place
    // of "RIFF" and gives its sizes in a ds64 chunk. It was refused; it is read as a WAV now, the size of its audio
    // taken from the ds64 chunk (decodeWaveHeader).
    if (len >= 12 && (memcmp(buffer, "RF64", 4) == 0 || memcmp(buffer, "BW64", 4) == 0) &&
        memcmp(buffer + 8, "WAVE", 4) == 0)
    {
        m_headerType = LPCMHeaderType::htWAVE;
        m_rf64 = true;
        return true;
    }
    // 1. test for WAVEHeader
    uint8_t* curPos = buffer;
    if ((curPos[0] == 'R' && curPos[1] == 'I' && curPos[2] == 'F' && curPos[3] == 'F') ||
        (curPos[0] == 'r' && curPos[1] == 'i' && curPos[2] == 'f' && curPos[3] == 'f'))
    {
        m_headerType = LPCMHeaderType::htWAVE;
        const auto testWave64 = reinterpret_cast<GUID*>(curPos);
        if (*testWave64 == WAVE64GUID)
            m_headerType = LPCMHeaderType::htWAVE64;
        return true;
    }

    if (m_testMode && m_containerType != ContainerType::ctLPCM && m_containerDataType != TRACKTYPE_PCM)
        return false;  // LPCM definition has too few bytes. We can't detect LPCM without hints from source container

    // 2. test for M2TS LPCM headers
    curPos = buffer;
    bool discSizes = true;  // every frame has a size that a 5 ms frame of a disc has
    // ** THE SIZE OF A FRAME IS READ ONLY WHERE BOTH ITS BYTES ARE THERE. ** Where the data ended one byte into a
    // header, the size was read from that byte and the byte behind the data, and that byte decided whether the track
    // was LPCM: a file of whole frames and one byte more gave no sound at all. A header cut off by the end of the
    // data is now as a frame cut off by it: the frames in front of it decide.
    while (discSizes && end - curPos >= 2)
    {
        const uint16_t frameLen = AV_RB16(curPos);
        switch (frameLen)
        {
        case 960:
        case 1440:
        case 1920:
        case 2880:
        case 3840:
        case 4320:
        case 5760:
        case 7680:
        case 8640:
        case 11520:
        case 17280:
            curPos += frameLen + 4;
            break;
        default:
            discSizes = false;
        }
    }
    bool firstCut = false;
    if (!discSizes && !framesByTheirHeaders(buffer, end, firstCut) && !framesBehindDamage(buffer, end))
    {
        m_firstFrameCut = firstCut;
        return false;
    }
    m_headerType = LPCMHeaderType::htM2TS;
    return true;
}

bool LPCMStreamReader::beforeFileCloseEvent(File& file)
{
    file.sync();
    int64_t fileSize = 0;
    file.size(&fileSize);
    if (m_demuxToW64)
    {
        // No ceiling to guard against here, which is the whole point of writing this form: both
        // sizes are 64 bit. The data chunk's size includes its own 24 byte header, so it is the
        // audio plus 24, not the audio.
        uint8_t buf[8];
        if (file.seek(W64_RIFF_SIZE_OFFSET, File::SeekMethod::smBegin) == -1)
            return false;
        writeLE64(buf, static_cast<uint64_t>(fileSize));
        if (file.write(buf, 8) != 8)
            return false;
        if (file.seek(W64_DATA_SIZE_OFFSET, File::SeekMethod::smBegin) == -1)
            return false;
        writeLE64(buf, static_cast<uint64_t>(fileSize - W64_HEADER_SIZE + W64_CHUNK_HEADER));
        if (file.write(buf, 8) != 8)
            return false;
        return true;
    }
    if (fileSize <= UINT_MAX)
    {
        uint32_t dataSize = static_cast<uint32_t>(fileSize) - 8;
        if (file.seek(4, File::SeekMethod::smBegin) == -1)
            return false;
        if (file.write(&dataSize, 4) != 4)
            return false;
        if (file.seek(64, File::SeekMethod::smBegin) == -1)
            return false;
        dataSize = static_cast<uint32_t>(fileSize) - 68;
        if (file.write(&dataSize, 4) != 4)
            return false;
    }
    return true;
}

// ** A LOST PACKET LEAVES ITS FRAME OUT, NOT THE WHOLE JOB. ** The LPCM of a disc comes in frames of 5 ms, each a PES:
// a 4 byte header that gives the size of its samples, then the samples. One TS packet lost inside a PES made the frame
// that much shorter, the size read from its header took the start of the next frame with it, and the next "header"
// was read from samples: its size, up to 64 KB, ended the whole job with "AV frame too large" and removed the output,
// a mux or a demux alike. A header is now taken where it can be one (a size that fits a frame, channels, rate and bits
// a disc has) and, where it is not the header of the frame before, where the header after its frame is the same once
// more, or where it begins a lone frame of another size (frameAt). A frame whose next header is none, or the bytes up
// to the next two such headers in a row, are left out and said, and their time passes: a frame for each started frame
// of what was left out. A stream with no loss has its headers in place, and nothing changes for it.
int LPCMStreamReader::skipDamagedFrames()
{
    const uint8_t* const end = m_bufEnd;
    // ** THE HEADER BEFORE IS THAT OF A FRAME READ WHOLE. ** It was kept where a header was only looked at, also one
    // whose frame ran past the data at hand: with the next data that header was compared with itself, and samples
    // that looked like a header were handed on as a frame. It is kept now where a frame is handed on (readPacket).
    // ** A FRAME IS NOT TAKEN ON DATA THAT ARE NOT THERE YET. ** Where the header behind a frame was in the data and
    // the frame behind that header was not, or where fewer bytes than a header followed the frame, the frame was taken
    // as it was: a frame damaged by a lost packet, whose size ran into samples that looked like a header, was handed
    // on whole, with a part of the next frame in it and no word. More data is now waited for where the answer hangs on
    // what follows (frameAt); in the last data of the input there is nothing to wait for, and the frame is taken,
    // unless a header of the track stands among its samples where a lost packet puts it (holdsHeader): the frame that
    // a lost packet made shorter was handed on whole there, and what its length ran into, up to the end of the data.
    // Where the data end exactly at the end of a frame, or up to three bytes behind the frame to read, it is taken at
    // once unless a header of the track stands among its samples where a lost packet puts it (frameAt): the track's
    // data may stop there for long.
    bool notYet = false;
    const bool taken = frameAt(m_curPos, m_lastHeaderKnown ? m_lastHeader : nullptr, end, &notYet);
    if (notYet && !m_lastBlock)
        return NEED_MORE_DATA;
    const bool damaged = notYet && end - m_curPos >= frameLength(m_curPos) &&
                         holdsHeader(m_curPos, m_lastHeaderKnown ? m_lastHeader : nullptr);
    if (taken && !damaged)
        return 0;
    // the next frame (frameBehindDamage); where the data end before it is known whether a new layout begins, more data
    bool undecided = false;
    uint8_t* const found = frameBehindDamage(m_curPos + 1, end, m_lastHeaderKnown ? m_lastHeader : nullptr, &undecided);
    if (undecided && !m_lastBlock)
        return NEED_MORE_DATA;
    // not within what is buffered: more data is waited for, and of a long stretch all but its end is left out; at the
    // end of the stream all of it
    uint8_t* const to = found != nullptr                          ? found
                        : m_lastBlock                             ? m_bufEnd
                        : end - m_curPos > 3 * MAX_AV_PACKET_SIZE ? m_bufEnd - 2 * MAX_AV_PACKET_SIZE
                                                                  : nullptr;
    if (to == nullptr)
        return NEED_MORE_DATA;
    const int64_t bytes = to - m_curPos;
    // counted in frames of the size last read whole: the header last looked at may be none (decodeFrame)
    const int64_t frameBytes = m_m2tsPayload > 0 ? 4 + static_cast<int64_t>(m_m2tsPayload) : bytes;
    const int64_t frames = (bytes + frameBytes - 1) / frameBytes;
    const double leftOut = static_cast<double>(frames) * getFrameDuration();
    if (m_damagedSaid++ < 5)
        LTRACE(
            LT_WARN, 2,
            "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                        << "): data of the track is lost before "
                        << floatToTime((m_curPts * m_stretch + static_cast<double>(m_timeOffset - PTS_CONST_OFFSET)) /
                                           INTERNAL_PTS_FREQ,
                                       ',')
                        << ", so " << std::llround(leftOut * 1000.0 / INTERNAL_PTS_FREQ)
                        << " ms of its sound there are left out.");
    m_curPts += leftOut;
    m_lostBytes += bytes;
    m_processedBytes += bytes;
    m_curPos = to;
    return found == nullptr ? NEED_MORE_DATA : 0;
}

// The frame of the samples gathered, filled up with silence where `fill`, at their time; 0, or NEED_MORE_DATA where
// fewer than 5 ms are gathered and `fill` is not asked
int LPCMStreamReader::reframedPacket(MediaPacket& avPacket, const bool fill)
{
    const auto want = static_cast<size_t>(m_rfPerSecond / 200);
    if (want == 0 || m_rfSamples.empty() || (m_rfSamples.size() < want && !fill))
        return NEED_MORE_DATA;
    const size_t take = (std::min)(want, m_rfSamples.size());
    m_rfOut.assign(m_rfHeader, m_rfHeader + 4);
    m_rfOut[0] = static_cast<uint8_t>(want >> 8);
    m_rfOut[1] = static_cast<uint8_t>(want & 0xFF);
    m_rfOut.insert(m_rfOut.end(), m_rfSamples.begin(), m_rfSamples.begin() + static_cast<std::ptrdiff_t>(take));
    m_rfOut.resize(4 + want, 0);
    m_rfSamples.erase(m_rfSamples.begin(), m_rfSamples.begin() + static_cast<std::ptrdiff_t>(take));
    const double frameTicks = static_cast<double>(INTERNAL_PTS_FREQ) / 200.0 * m_stretch;
    avPacket.packetFlags = m_flags + MediaPacket::IS_COMPLETE_FRAME | MediaPacket::FORCE_NEW_FRAME;
    avPacket.trackNo = m_streamIndex;
    avPacket.codecNumber = getCodecInfo().codecID;
    avPacket.producer = this;
    avPacket.payload = m_rfOut.data();
    avPacket.payloadSize = static_cast<int>(m_rfOut.size());
    avPacket.decodeTime = avPacket.presentTime = llround(m_rfPts);
    avPacket.shownDuration = static_cast<int64_t>(frameTicks);
    m_rfPts += frameTicks;
    return 0;
}

// A frame of the source, behind the samples gathered: false where it does not go on from them (another time or
// another layout), and nothing is gathered then
bool LPCMStreamReader::gatherFrame(const MediaPacket& frame)
{
    const double per = static_cast<double>(m_rfPerSecond);
    if (!m_rfSamples.empty())
    {
        const double end = m_rfPts + static_cast<double>(m_rfSamples.size()) * INTERNAL_PTS_FREQ * m_stretch / per;
        if (memcmp(m_rfHeader + 2, frame.payload + 2, 2) != 0 ||
            std::abs(static_cast<double>(frame.presentTime) - end) > INTERNAL_PTS_FREQ / 400.0 * m_stretch)
            return false;
    }
    else
        m_rfPts = static_cast<double>(frame.presentTime);
    memcpy(m_rfHeader, frame.payload, 4);
    m_rfSamples.insert(m_rfSamples.end(), frame.payload + 4, frame.payload + frame.payloadSize);
    return true;
}

int LPCMStreamReader::readPacket(MediaPacket& avPacket)
{
    if (m_headerType != LPCMHeaderType::htM2TS || !(V3_flags & BLURAY_OUT) || m_demuxMode)
        return readSourcePacket(avPacket);
    while (true)
    {
        if (m_rfHeld)
        {
            // the frame that did not go on from the samples before it begins the next 5 ms frame
            MediaPacket held;
            held.payload = m_rfHeldData.data();
            held.payloadSize = static_cast<int>(m_rfHeldData.size());
            held.presentTime = held.decodeTime = m_rfHeldPts;
            if (m_rfSamples.empty())
            {
                m_rfHeld = false;
                m_rfPerSecond = m_m2tsPerSecond;
                gatherFrame(held);
            }
            else
                return reframedPacket(avPacket, true);
        }
        if (reframedPacket(avPacket, false) == 0)
            return 0;
        const int rez = readSourcePacket(avPacket);
        if (rez != 0 || avPacket.payloadSize <= 4 || avPacket.payload == nullptr)
        {
            // where samples are gathered, the time said is theirs
            if (rez == NEED_MORE_DATA && !m_rfSamples.empty())
                avPacket.decodeTime = avPacket.presentTime = llround(m_rfPts);
            return rez;
        }
        if (!m_reframe)
        {
            if (m_m2tsPayload <= 0 || static_cast<int64_t>(m_m2tsPayload) * 200 == m_m2tsPerSecond)
                return 0;  // a frame of 5 ms: as it is
            m_reframe = true;
            if (!m_testMode)
                LTRACE(LT_INFO, 2,
                       getCodecInfo().displayName << " stream (track " << m_streamIndex << "): frames of "
                                                  << m_m2tsPayload
                                                  << " bytes are laid into frames of 5 ms, as a disc holds LPCM.");
        }
        if (m_rfSamples.empty())
            m_rfPerSecond = m_m2tsPerSecond;
        if (!gatherFrame(avPacket))
        {
            m_rfHeldData.assign(avPacket.payload, avPacket.payload + avPacket.payloadSize);
            m_rfHeldPts = avPacket.presentTime;
            m_rfHeld = true;
        }
    }
}

int LPCMStreamReader::readSourcePacket(MediaPacket& avPacket)
{
    // the holes behind the place read are of no use any more
    if (m_curPos != nullptr)
        while (!m_holes.empty() && m_holes.front().first < m_readBytes - (m_bufEnd - m_curPos)) m_holes.pop_front();
    if (m_heldOverWait > 0)
    {
        const int held = m_heldOverWait;
        m_heldOverWait = 0;
        const int sampleSize = sourceSampleBytes() * m_channels;
        const double startNs = (m_curPts - PTS_CONST_OFFSET) * 1e9 / INTERNAL_PTS_FREQ;
        const double frameNs = getFrameDuration() * 1e9 / INTERNAL_PTS_FREQ;
        // the byte the held part ends at, and whether the samples of the gap are missing there: the block behind
        // the hole is the one behind the gap
        const int64_t heldEnd = m_readBytes - (m_bufEnd - m_curPos) + held;
        while (!m_holes.empty() && m_holes.front().first < heldEnd) m_holes.pop_front();
        const bool holeAtEnd = !m_holes.empty() && m_holes.front().first == heldEnd && !m_timeGaps.empty() &&
                               m_holes.front().second > 0 &&
                               m_holes.front().second == m_timeGaps.front().first + m_timeGaps.front().second;
        if (!m_needSync && m_frameRest == 0 && !m_skipRest && !m_afterData && m_headerType != LPCMHeaderType::htM2TS &&
            sampleSize > 0 && held % sampleSize == 0 && m_curPos != nullptr && m_bufEnd - m_curPos >= held &&
            !m_timeGaps.empty() && static_cast<double>(m_timeGaps.front().first) > startNs &&
            static_cast<double>(m_timeGaps.front().first) < startNs + (holeAtEnd ? 1.5 : 1.0) * frameNs)
        {
            m_curPos += held;
            m_processedBytes += held;
            m_curPts = PTS_CONST_OFFSET + static_cast<double>(m_timeGaps.front().first) * INTERNAL_PTS_FREQ / 1e9;
            if (!m_heldOverSaid)
            {
                m_heldOverSaid = true;
                LTRACE(LT_INFO, 2,
                       getCodecInfo().displayName
                           << " stream (track " << m_streamIndex << "): " << held / sampleSize
                           << " samples in front of the pause at "
                           << floatToTime(static_cast<double>(m_timeGaps.front().first) / 1e9, ',')
                           << " are left out: they make no whole frame, and the track waited for the other streams "
                              "over the pause.");
            }
        }
    }
    applyTimeGaps();           // as in the base class
    avPacket.packetFlags = m_flags;  // + MediaPacket::IS_COMPLETE_FRAME | MediaPacket::FORCE_NEW_FRAME;
    avPacket.trackNo = m_streamIndex;
    avPacket.codecNumber = getCodecInfo().codecID;
    avPacket.producer = this;
    avPacket.payload = nullptr;
    avPacket.payloadSize = 0;
    avPacket.shownDuration = 0;
    avPacket.decodeTime = avPacket.presentTime = static_cast<int64_t>(m_curPts * m_stretch) + m_timeOffset;
    assert(m_curPos <= m_bufEnd);
    if (m_curPos == m_bufEnd)
        return NEED_MORE_DATA;
    int skipBytes = 0;
    int skipBeforeBytes = 0;
    if (m_needSync)
    {
        m_firstFrameCut = false;
        uint8_t* frame = findFrame(m_curPos, m_bufEnd);
        // ** A FIRST BLOCK THAT ENDS INSIDE THE FIRST FRAME IS NO ANSWER YET. ** One header of the format and a part
        // of its frame say neither that the track is LPCM nor that it is not: the block is kept and looked at again
        // with the data that follow, where it was given up and every block after it began inside a frame.
        if (frame == nullptr && m_firstFrameCut && !m_lastBlock)
        {
            memmove(m_tmpBuffer.data(), m_curPos, m_bufEnd - m_curPos);
            m_tmpBufferLen = m_bufEnd - m_curPos;
            m_curPos = m_bufEnd;
            return NEED_MORE_DATA;
        }
        if (frame == nullptr)
        {
            m_processedBytes += m_bufEnd - m_curPos;
            // The same accounting as the base class. THIS FUNCTION IS A COPY OF IT, so anything added there has to be
            // added here too. findFrame answers nothing where the type of the track is not known yet and the data are
            // not LPCM; no frame has been read then, m_everSynced is not set, and nothing is counted. Bytes given up
            // after a frame was read are held as a loss until a frame is read again. The frames of LPCM from a
            // transport stream that data lost from the track has damaged are left out and counted elsewhere
            // (skipDamagedFrames).
            if (m_everSynced)
                m_pendingLost += m_bufEnd - m_curPos;
            return NEED_MORE_DATA;
        }
        // ** THE FIRST FRAME IS LOOKED AT, NOT TURNED INTO A WAV, BEFORE IT IS CHECKED. ** In a demux and a Matroska
        // output the samples of the first frame were turned into those of a WAV in place here and where the descriptor
        // of the track is made (getTSDescriptor), before the check for damage (skipDamagedFrames) had looked at it.
        // Where a lost packet had made that frame shorter, its size ran over the header of the second frame, which was
        // turned round with the samples: the second frame, which was whole, was left out with the damaged one. The
        // frame is now only looked at in both places, and turned into a WAV where it is read.
        m_lookOnly = true;
        const int decodeRez = decodeFrame(frame, m_bufEnd, skipBytes, skipBeforeBytes);
        m_lookOnly = false;
        if (decodeRez == NOT_ENOUGH_BUFFER)
        {
            memmove(m_tmpBuffer.data(), m_curPos, m_bufEnd - m_curPos);
            m_tmpBufferLen = m_bufEnd - m_curPos;
            m_curPos = m_bufEnd;
            return NEED_MORE_DATA;
        }
        if (decodeRez + skipBytes + skipBeforeBytes <= 0)
        {
            m_curPos++;
            m_processedBytes++;
            if (m_everSynced)
                m_lostBytes++;
            return 0;
        }
        m_processedBytes += frame - m_curPos;
        // Before the first frame these are the leading fragment of a stream that began mid frame,
        // which is not a loss. After it they are data being abandoned, except for any part of them
        // that is a recognised tag, which is skipped on purpose wherever it sits. A frame having
        // been found, anything held back earlier was a hole rather than the tail, so it is promoted.
        if (m_everSynced)
            m_lostBytes += frame - m_curPos;
        else
            m_everSynced = true;
        m_lostBytes += m_pendingLost;
        m_pendingLost = 0;
        LTRACE(LT_INFO, 2,
               "Decoding " << getCodecInfo().displayName << " stream (track " << m_streamIndex
                           << "): " << getStreamInfo());
        m_curPos = frame;
        m_needSync = false;
    }
    avPacket.decodeTime = avPacket.presentTime = llround(m_curPts * m_stretch) + m_timeOffset;
    findJoinedFileHeader();
    while (m_skipRest > 0 || m_afterData)
    {
        if (m_skipRest > 0)
        {
            const int64_t n = smallerOf(m_skipRest, m_bufEnd - m_curPos);
            m_curPos += n;
            m_processedBytes += n;
            m_skipRest -= n;
            if (m_curPos == m_bufEnd)
                return NEED_MORE_DATA;
            continue;
        }
        const int n = stepAfterData(m_curPos, m_bufEnd);
        if (n == NOT_ENOUGH_BUFFER)
        {
            memmove(m_tmpBuffer.data(), m_curPos, m_bufEnd - m_curPos);
            m_tmpBufferLen = m_bufEnd - m_curPos;
            m_curPos = m_bufEnd;
            return NEED_MORE_DATA;
        }
        m_curPos += n;
        m_processedBytes += n;
        if (n == 0 && m_skipRest == 0 && !m_afterData)
            break;
    }
    if (m_curPos == m_bufEnd)
        return NEED_MORE_DATA;
    if (m_bufEnd - m_curPos < getHeaderLen())
    {
        memmove(m_tmpBuffer.data(), m_curPos, m_bufEnd - m_curPos);
        m_tmpBufferLen = m_bufEnd - m_curPos;
        m_curPos = m_bufEnd;
        return NEED_MORE_DATA;
    }
    if (m_headerType == LPCMHeaderType::htM2TS &&
        (skipDamagedFrames() == NEED_MORE_DATA || m_bufEnd - m_curPos < getHeaderLen()))
    {
        memmove(m_tmpBuffer.data(), m_curPos, m_bufEnd - m_curPos);
        m_tmpBufferLen = m_bufEnd - m_curPos;
        m_curPos = m_bufEnd;
        return NEED_MORE_DATA;
    }
    skipBytes = 0;
    skipBeforeBytes = 0;
    const bool restOfFrame = m_frameRest > 0;
    const int frameLen = decodeFrame(m_curPos, m_bufEnd, skipBytes, skipBeforeBytes);
    if (frameLen == NOT_ENOUGH_BUFFER)
    {
        memmove(m_tmpBuffer.data(), m_curPos, m_bufEnd - m_curPos);
        m_tmpBufferLen = m_bufEnd - m_curPos;
        m_curPos = m_bufEnd;
        return NEED_MORE_DATA;
    }
    if (frameLen + skipBytes + skipBeforeBytes <= 0)
    {
        LTRACE(LT_INFO, 2, getCodecInfo().displayName << " bad frame detected. Resync stream.");
        m_needSync = true;
        return 0;
    }
    if (m_bufEnd - m_curPos < frameLen + skipBytes + skipBeforeBytes)
    {
        memmove(m_tmpBuffer.data(), m_curPos, m_bufEnd - m_curPos);
        m_tmpBufferLen = m_bufEnd - m_curPos;
        m_curPos = m_bufEnd;
        return NEED_MORE_DATA;
    }
    avPacket.payload = m_curPos;
    avPacket.payload += skipBeforeBytes;
    if (m_curChunkLen)
    {
        m_curChunkLen -= frameLen;
        if (m_curChunkLen == 0 && m_chunkSizeKnown)
        {
            m_afterData = true;
            m_skipRest = m_joinPartial;  // the part of a sample in front of the next file's header
            m_joinPartial = 0;
        }
    }
    if (frameLen > MAX_AV_PACKET_SIZE)
        THROW(ERR_AV_FRAME_TOO_LARGE, "AV frame too large (" << frameLen << " bytes). Increase AV buffer.")
    avPacket.payloadSize = frameLen;
    // by the whole length of the frame: an odd number of samples at 192 kHz is not a whole number of clock ticks
    const double frameDuration = getFrameDuration();
    avPacket.shownDuration = static_cast<int64_t>(frameDuration);  // m_ptsIncPerFrame;
    m_curPts += frameDuration;
    doMplsCorrection();
    if ((m_headerType == LPCMHeaderType::htWAVE || m_headerType == LPCMHeaderType::htWAVE64) && !m_demuxMode)
    {
        avPacket.payloadSize = convertWavToPCM(avPacket.payload, avPacket.payload + avPacket.payloadSize);
        avPacket.payload = m_tmpFrameBuffer;
    }

    m_frameNum++;
    if (m_frameNum % 1000 == 0)
        LTRACE(LT_DEBUG, 0, "Processed " << m_frameNum << " " << getCodecInfo().displayName << " frames");
    if (m_headerType == LPCMHeaderType::htM2TS)
    {
        memcpy(m_lastHeader, m_curPos, 4);  // the header before the next frame (skipDamagedFrames)
        m_lastHeaderKnown = true;
    }
    m_curPos += frameLen + skipBytes + skipBeforeBytes;
    m_processedBytes += frameLen + skipBytes + skipBeforeBytes;
    // ** THE REST OF A 5 MS FRAME GOES IN THE PES OF ITS FIRST PART. ** A file of a join that does not end on a whole
    // frame leaves a part of one, which the next file fills up; only the first part carries the LPCM header. The rest
    // was forced into a PES of its own, with no header, and a player took its first 4 bytes for one: the start of
    // the next file was lost at the joint, one sample frame of a 16 bit stereo track, all 144 of a 24 bit 7.1 one.
    // It is added to the PES of its first part, which has the same time, so a join gives 5 ms frames as one file.
    if (m_frameRest == 0)
        avPacket.packetFlags =
            m_flags + (restOfFrame && !m_demuxMode ? MediaPacket::IS_COMPLETE_FRAME
                                                   : MediaPacket::IS_COMPLETE_FRAME | MediaPacket::FORCE_NEW_FRAME);
    return 0;
}

// ** A FILE OF A JOIN THAT ENDS BEFORE ITS OWN HEADER SAYS. ** The data chunk of a WAV gives the length of its audio,
// and the reader takes that many bytes as audio. A WAV that holds less, a recording that stopped before its header was
// written again, made the reader take the header of the NEXT file of the join for audio as well, and every sample after
// it was read out of step: measured on a 24 bit stereo WAV 3 bytes short of its header, joined to a whole one, the
// header went into the sound as 102 bytes of noise and the whole second file was read 3 bytes off its samples, which is
// noise for its whole length, under "Demux complete" and without a word.
//
// So, while the data chunk still says there is audio to come, the bytes of the next frame are looked at for the start
// of another file: "RIFF" with "WAVE" 8 bytes on, or Wave64's "riff" with "wave" 24 bytes on, twelve or more bytes of
// structure that sound does not hold by chance. Where one is found the chunk ends there, in whole samples: the part of
// a sample in front of the header is left out and said, and the header is read as at the start of the stream.
void LPCMStreamReader::findJoinedFileHeader()
{
    if ((m_headerType != LPCMHeaderType::htWAVE && m_headerType != LPCMHeaderType::htWAVE64) || !m_chunkSizeKnown ||
        m_curChunkLen <= 0 || m_afterData || m_skipRest > 0 || m_joinPartial > 0 || m_curPos == nullptr)
        return;
    const int sampleSize = sourceSampleBytes() * m_channels;
    if (sampleSize <= 0)
        return;
    const int64_t frameLen = static_cast<int64_t>(sampleSize) * (m_freq / piecesPerSecond());
    const int64_t span = smallerOf(smallerOf(frameLen, m_curChunkLen), m_bufEnd - m_curPos);
    for (int64_t k = 0; k < span; ++k)
    {
        const uint8_t* p = m_curPos + k;
        const bool riff =
            p[0] == 'R' && m_bufEnd - p >= 12 && memcmp(p, "RIFF", 4) == 0 && memcmp(p + 8, "WAVE", 4) == 0;
        const bool w64 =
            p[0] == 'r' && m_bufEnd - p >= 28 && memcmp(p, "riff", 4) == 0 && memcmp(p + 24, "wave", 4) == 0;
        if (!riff && !w64)
            continue;
        const int partial = static_cast<int>(k % sampleSize);
        std::ostringstream said;
        said << getCodecInfo().displayName << " stream (track " << m_streamIndex << "): a file of the join ends "
             << m_curChunkLen - k << " bytes before the end of the audio its header gives";
        if (partial > 0)
            said << ", inside a sample, " << partial << " bytes left out";
        LTRACE(LT_WARN, 2, said.str());
        m_curChunkLen = k - partial;
        if (m_curChunkLen == 0)
        {
            m_afterData = true;
            m_skipRest = partial;
        }
        else
            m_joinPartial = partial;
        return;
    }
}

int LPCMStreamReader::flushPacket(MediaPacket& avPacket)
{
    if (!m_reframe)
        return flushSourcePacket(avPacket);
    // the samples gathered for a 5 ms frame, with what the source has left, filled up (readPacket)
    if (m_rfHeld && m_rfSamples.empty())
    {
        MediaPacket held;
        held.payload = m_rfHeldData.data();
        held.payloadSize = static_cast<int>(m_rfHeldData.size());
        held.presentTime = held.decodeTime = m_rfHeldPts;
        m_rfHeld = false;
        gatherFrame(held);
    }
    MediaPacket rest;
    if (flushSourcePacket(rest) > 4 && rest.payload != nullptr &&
        m_rfSamples.size() < static_cast<size_t>(m_rfPerSecond / 200))
        gatherFrame(rest);
    if (reframedPacket(avPacket, true) == 0)
        return avPacket.payloadSize;
    avPacket.payloadSize = 0;
    avPacket.payload = nullptr;
    return 0;
}

int LPCMStreamReader::flushSourcePacket(MediaPacket& avPacket)
{
    avPacket.shownDuration = 0;
    avPacket.payload = nullptr;
    avPacket.payloadSize = 0;
    avPacket.trackNo = m_streamIndex;
    avPacket.packetFlags = m_flags + MediaPacket::IS_COMPLETE_FRAME;
    avPacket.codecNumber = getCodecInfo().codecID;
    avPacket.producer = this;
    int skipBytes = 0;
    int skipBeforeBytes = 0;
    if (m_afterData || m_skipRest > 0)
    {
        // What is left after the end of the data chunk is a part of a chunk, not audio.
        m_processedBytes += m_tmpBufferLen;
        m_tmpBufferLen = 0;
    }
    // ** A WAV THAT ENDS INSIDE A SAMPLE ENDS WITH A PART OF A SAMPLE, AND THAT PART IS NOT SOUND. ** The last block of
    // a WAV cut 3 bytes into a 24 bit stereo sample was sent as 1,437 bytes, which is not a whole number of 6 byte
    // samples: a Matroska output and a demux carry the block as it is, and a player reports the track as damaged. A
    // transport stream did not show it only because the conversion to disc LPCM works in whole samples. The part is
    // left out, on every output, and said, as a frame cut off by the end of the file is.
    //
    // A WAV whose data chunk gives more audio than the file holds, a recording that stopped before its header was
    // written again, is said too: what the file holds is muxed, and the header's length cannot be.
    // a sample of the file, 8, 32 bit and floating point ones as they are in it
    const int sampleSize = sourceSampleBytes() * m_channels;
    if ((m_headerType == LPCMHeaderType::htWAVE || m_headerType == LPCMHeaderType::htWAVE64) && m_tmpBufferLen > 0 &&
        sampleSize > 0)
    {
        const auto first = UnalignedPtr<uint32_t>(m_tmpBuffer.data());
        const bool header = m_tmpBufferLen >= 4 && riffId(*first);
        // ** WHAT FOLLOWS THE AUDIO AT THE END OF THE FILE IS NOT AUDIO. ** The data chunk of 8 bit samples can be of
        // an odd size, and then a pad byte follows it: the last block of an 8 bit WAV of 48,001 samples ended with that
        // byte, a 49th sample at -32,768, a click. Of a data chunk whose size is given, no more than it holds is taken.
        if (!header && m_chunkSizeKnown && m_curChunkLen >= 0 && m_tmpBufferLen > m_curChunkLen)
        {
            m_processedBytes += m_tmpBufferLen - m_curChunkLen;
            m_tmpBufferLen = static_cast<int>(m_curChunkLen);
        }
        const int partial = header ? 0 : static_cast<int>(m_tmpBufferLen % sampleSize);
        const int64_t notThere = m_chunkSizeKnown && !header ? m_curChunkLen - m_tmpBufferLen : 0;
        if (notThere > 0)
        {
            std::ostringstream said;
            said << getCodecInfo().displayName << " stream (track " << m_streamIndex << "): the file ends " << notThere
                 << " bytes before the end of the audio its header gives";
            if (partial > 0)
                said << ", inside a sample, " << partial << " bytes left out";
            LTRACE(LT_WARN, 2, said.str());
            m_processedBytes += partial;
        }
        else if (partial > 0)
        {
            LTRACE(LT_WARN, 2,
                   getCodecInfo().displayName << " stream (track " << m_streamIndex
                                              << "): the file ends inside a sample, " << partial << " bytes left out");
            m_processedBytes += partial;
        }
        m_tmpBufferLen -= partial;
    }
    // ** FEWER BYTES THAN A HEADER AT THE END ARE NO FRAME. ** One to three bytes behind the last whole frame of LPCM
    // from a transport stream are no header and no samples. Handed on, a mux writes them as a frame without a header
    // and a demux as a part of a sample: they are left out.
    if (m_headerType == LPCMHeaderType::htM2TS && m_tmpBufferLen > 0 && m_tmpBufferLen < getHeaderLen())
    {
        m_processedBytes += m_tmpBufferLen;
        m_tmpBufferLen = 0;
        return 0;
    }
    // ** THE LAST 5 MS FRAME OF A DISC OR A TS IS FILLED UP. ** A WAV file gives the length of its audio, and its last
    // part of a frame was sent as a frame of its own and filled up with silence (m_frameRest). PCM of a VOB, a Matroska
    // or an MP4 file comes as a WAV of no stated length: its last part of a frame was written as it was, shorter than
    // its header said, and a reader of the disc or TS took it for damage: the demux gave its 4 header bytes as sound,
    // and its samples the wrong way round. It is filled up now as well.
    bool lastPart = false;
    if (m_tmpBufferLen >= getHeaderLen())
    {
        const int size =
            decodeFrame(m_tmpBuffer.data(), m_tmpBuffer.data() + m_tmpBufferLen, skipBytes, skipBeforeBytes);
        if (size + skipBytes + skipBeforeBytes <= 0 && size != NOT_ENOUGH_BUFFER)
            return 0;
        lastPart = size == NOT_ENOUGH_BUFFER && m_frameRest == 0 && !m_demuxMode &&
                   (m_headerType == LPCMHeaderType::htWAVE || m_headerType == LPCMHeaderType::htWAVE64);
    }
    avPacket.decodeTime = avPacket.presentTime = static_cast<int64_t>(m_curPts * m_stretch) + m_timeOffset;
    if (!m_tmpBuffer.empty())
        avPacket.payload = m_tmpBuffer.data();
    else
        avPacket.payload = nullptr;
    avPacket.payload += skipBeforeBytes;
    // What decodeFrame skipped, as a WAV header in a tail that begins with one, is not sound: the block was sent at the
    // whole length from behind it, and the read ran past the end of the buffer by as much
    if (m_tmpBufferLen > 0)
    {
        avPacket.payloadSize = (std::max)(0, static_cast<int>(m_tmpBufferLen) - skipBeforeBytes);
    }
    if ((m_headerType == LPCMHeaderType::htWAVE || m_headerType == LPCMHeaderType::htWAVE64) && !m_demuxMode)
    {
        if (m_frameRest > 0)
            m_needPCMHdr = false;
        if (lastPart)
            m_needPCMHdr = true;  // a frame of its own, with its header
        if (avPacket.payloadSize > 0)
            avPacket.payloadSize = convertWavToPCM(avPacket.payload, avPacket.payload + avPacket.payloadSize);
        avPacket.payload = m_tmpFrameBuffer;
        if (lastPart && avPacket.payloadSize > 4)
            m_frameRest =
                sourceSampleBytes() * m_channels * (m_freq / piecesPerSecond());  // the whole frame; filled up below
    }

    if (m_frameRest > 0 && !m_demuxMode)
    {
        int32_t samplesRest = m_frameRest / m_channels;
        if (m_srcBits)  // counted in the samples of the file, written in those of the disc
            samplesRest = samplesRest / sourceSampleBytes() * (m_bitsPerSample / 8);
        m_frameRest = samplesRest * ((bdChannels() + 1) & 0xfe);
        m_frameRest -= avPacket.payloadSize - (m_needPCMHdr ? 4 : 0);
        if (avPacket.payload != nullptr && m_frameRest > 0)
        {
            memset(avPacket.payload + avPacket.payloadSize, 0, m_frameRest);
            avPacket.payloadSize += m_frameRest;
            m_processedBytes -= m_frameRest;
        }
    }
    LTRACE(LT_DEBUG, 0, "Processed " << m_frameNum << " " << getCodecInfo().displayName << " frames");
    m_processedBytes += avPacket.payloadSize + skipBytes + skipBeforeBytes;
    return avPacket.payloadSize;
}

const CodecInfo& LPCMStreamReader::getCodecInfo() { return lpcmCodecInfo; }

void LPCMStreamReader::setBuffer(uint8_t* data, const uint32_t dataLen, const bool lastBlock)
{
    m_lastChannelRemapPos = nullptr;
    if (m_waitEnded)
    {
        m_waitEnded = false;
        m_heldOverWait = static_cast<int>(m_tmpBufferLen);
    }
    SimplePacketizerReader::setBuffer(data, dataLen, lastBlock);
}
