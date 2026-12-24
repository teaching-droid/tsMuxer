// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
// ReSharper disable CppPassValueParameterByConstReference

#include "movDemuxer.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>

#include <fs/systemlog.h>

#include "aac.h"
#include "abstractStreamReader.h"
#include "av1.h"
#include "avPacket.h"
#include "bitStream.h"
#include "diagnosticReport.h"
#include "hevc.h"
#include "ieeeFloat.h"
#include "macLanguage.h"
#include "matroskaParser.h"
#include "metaDemuxer.h"
#include "mp4BoxExtent.h"
#include "mp4Esds.h"
#include "mpegStreamReader.h"
#include "nalUnits.h"
#include "pictureHoles.h"
#include "subTrackFilter.h"
#include "utf8Converter.h"
#include "vodCoreException.h"
#include "vvc.h"
#include "wave.h"
#include "wvttCopy.h"
#include "zlib.h"

using namespace std;

// ticks * mul / div, rounded toward 0 as that expression is, without running over 64 bits on the way: a file made
// with a movie time scale that every track's scale divides (441 000 000 for tracks of 16 000, 48 000, 44 100 and
// 1 000 000) gives a movie duration of 26 460 000 000 for one minute, which times 10^9 is past 64 bits. A result past
// the 64-bit range is the largest one of its sign. mul and div are at most 2^32 - 1.
static int64_t scaleTicks(const int64_t ticks, const uint64_t mul, const uint64_t div)
{
    if (div == 0)
        return 0;
    const bool negative = ticks < 0;
    const uint64_t size = negative ? 0 - static_cast<uint64_t>(ticks) : static_cast<uint64_t>(ticks);
    const uint64_t limit = static_cast<uint64_t>(INT64_MAX) + (negative ? 1 : 0);
    const uint64_t whole = size / div;
    uint64_t result = limit;
    if (mul == 0 || whole <= limit / mul)
        result = (std::min)(whole * mul + size % div * mul / div, limit);
    return negative ? static_cast<int64_t>(0 - result) : static_cast<int64_t>(result);
}

// A count of a time scale in nanoseconds, without running over 64 bits for a fine scale or a late start
static int64_t ticksToNs(const int64_t ticks, const int64_t timeScale)
{
    if (timeScale <= 0)
        return 0;
    return scaleTicks(ticks, 1000000000, static_cast<uint64_t>(timeScale));
}

// A count of a time scale in ms, to the nearest. Past 10^15 ms (about 278 million hours) it is 10^15 ms: a subtitle
// that ends past LATEST_SUBTITLE_MS (about 483 000 hours) is later than the internal clock goes and is left out by
// the text readers all the same, and so the count cannot run over 64 bits, and floatToTime can still write the time.
static int64_t ticksToMs(const int64_t ticks, const int64_t timeScale)
{
    constexpr int64_t farMs = 1000000000000000LL;
    int64_t ms = farMs;
    if (ticks <= (INT64_MAX - timeScale / 2) / 1000)
        ms = (ticks * 1000 + timeScale / 2) / timeScale;
    else if (ticks / timeScale < farMs / 1000)
        ms = ticks / timeScale * 1000 + (ticks % timeScale * 1000 + timeScale / 2) / timeScale;
    return (std::min)(ms, farMs);
}

#define MKTAG(a, b, c, d) ((a) | (b) << 8 | (c) << 16 | (d) << 24)

// One run of a time table (stts, ctts): how many samples, and their duration or composition offset (the offset as its
// raw 32 bits)
struct TimeRun
{
    uint32_t count = 0;
    int64_t duration = 0;
};

// One entry of a sample-to-chunk table: the first chunk it applies to (1-based) and the samples of each such chunk
struct ChunkRun
{
    unsigned first = 0;
    unsigned count = 0;
};

struct MovTrack : Track
{
    MovTrack() = default;

    ~MovTrack() = default;

    std::vector<int64_t> chunkStarts;   // where each chunk starts in the file
    std::vector<uint32_t> sampleSizes;  // the size of each sample (when oneSampleSize is 0)
    size_t nextSample = 0;              // the next sample of sampleSizes a reader takes
    unsigned streamPlace = 0;           // the track's place among the tracks of the file (1-based)
    std::vector<ChunkRun> chunkRuns;
    double fps = 0.0;
    uint32_t oneSampleSize = 0;  // one size for every sample, 0 for a table of sizes
    unsigned oneSizeCount = 0;   // the samples of that one size
    unsigned unitsPerSecond = 0;
    int width = 0;
    int height = 0;
    unsigned bitsPerSample = 0;
    unsigned channels = 0;
    int samplesPerSecond = 0;
    std::vector<uint32_t> syncSamples;  // sync samples, 1-based
    std::vector<TimeRun> durationRuns;
    std::vector<TimeRun> offsetRuns;
    size_t nextOffset = 0;       // where the next composition offset of a fragment sample goes in offsetRuns
    int64_t lastEntryIndex = 0;  // the place (from 0) of the last sample description read

    int containerDataType = 0;  // TRACKTYPE_VP8 etc. for the codecs nothing in their data identifies (getTrackList)
    uint32_t trackId = 0;       // tkhd track_ID
    bool isMp4v = false;        // an mp4v sample entry, whose esds says what it holds
    int64_t editMediaTime = 0;  // where the first edit of the track's edit list starts in its media (readMoov)
    int64_t editDuration = 0;   // how long that edit plays, in the track's time scale (0: no edit list)
    // A fragmented file: the decode time and duration of each sample its runs (trun) give, after those of the moov,
    // and where the next one starts (tfdt, then the durations)
    std::vector<int64_t> fragDts, fragDur;
    int64_t fragNextDts = 0;
    // and the composition offset of each such sample, the first sample of each run, and where a fragment is missing:
    // the run after it (its place among the runs) and the decode time its tfdt is ahead of the samples before by
    std::vector<int64_t> fragCto;
    std::vector<size_t> fragRunFirst;
    std::vector<std::pair<size_t, int64_t>> fragHoles;
    std::string leftOut;          // why the track cannot be read, for a meta line that names it (getTrackList)
    std::string notMuxed;         // a kind of picture track no reader takes, named in the listing (srcnotsupported)
    bool hasEditList = false;     // an elst was read for the track
    bool isOpus = false;          // an Opus sample entry: its dOps (codecPrivate) gives the pre-skip
    std::vector<int> frameSizes;  // how many samples a frame of the sound codec may have (none: not known)
    std::map<std::string, std::string> colour;  // srccolour items (m, t, p, r, cll, fall, rx ... lmin) of the entry
    uint32_t paspH = 0, paspV = 0;              // pasp: the shape of a pixel
    bool pcmBigEndian = false;                  // an LPCM sample entry: the byte order of its samples
    bool pcmFloat = false;
    uint32_t lpcmFlags = 0;  // the format flags of a QuickTime 'lpcm' sample entry (version 2)
};

class MovParsedAudioTrackData final : public ParsedTrackPrivData
{
   public:
    MovParsedAudioTrackData(MovDemuxer* demuxer, MovTrack* sc) : m_buff(), m_size(0), m_demuxer(demuxer), m_sc(sc)
    {
        isAAC = false;
    }

    /// Initialise AAC codec defaults from the stsd audio fields so that
    /// a usable ADTS header can be built even when ESDS data is absent.
    void initAACDefaults()
    {
        m_aacRaw.m_id = 1;  // MPEG-2
        m_aacRaw.m_layer = 0;
        m_aacRaw.m_rdb = 0;
        // The profile of an ADTS header is the object type less 1. It was 0, AAC Main, so the AAC LC of an MP4 whose
        // esds has no AudioSpecificConfig was written as AAC Main in every output.
        m_aacRaw.m_profile = m_profileWithoutConfig;
        m_aacRaw.m_channels = static_cast<uint8_t>(m_sc->channels);
        m_aacRaw.m_sample_rate = m_sc->samplesPerSecond;
    }

    // The object type of the esds when there is no AudioSpecificConfig to say more: MPEG-2 AAC names its profile
    // there (0x66 Main, 0x67 LC, 0x68 SSR); MPEG-4 audio (0x40) is taken as AAC LC.
    void setObjectTypeIndication(const uint8_t objectType)
    {
        m_profileWithoutConfig = objectType >= 0x66 && objectType <= 0x68 ? static_cast<uint8_t>(objectType - 0x66) : 1;
        if (!m_hasConfig)
            m_aacRaw.m_profile = m_profileWithoutConfig;
    }

    // Without an AudioSpecificConfig the sample entry gives the rate the sound plays at. Frames of 2048 samples at
    // that rate are HE-AAC: an AAC LC core at half the rate with SBR, which an ADTS header describes by the core, as
    // the AudioSpecificConfig of such a file does. The header said the full rate, and a decoder failed on every frame.
    // False when the frames are neither 1024 nor 2048 samples long and the header may be wrong.
    bool setFrameSamplesWithoutConfig(const int64_t samples)
    {
        if (!isAAC || m_hasConfig)
            return true;
        // the rate of the sample entry as it is now: a srat box after it can give one above 65535 Hz
        m_aacRaw.m_sample_rate = m_sc->samplesPerSecond;
        if (samples == 2048 && m_aacRaw.m_profile == 1 && m_sc->samplesPerSecond % 2 == 0)
            m_aacRaw.m_sample_rate = m_sc->samplesPerSecond / 2;
        return samples == 1024 || samples == 2048;
    }

    [[nodiscard]] bool hasConfig() const { return m_hasConfig; }
    [[nodiscard]] int sampleRate() const { return m_aacRaw.m_sample_rate; }

    void setPrivData(uint8_t* buff, const int size) override
    {
        m_buff = buff;
        m_size = size;
        // Use readConfig to properly parse the AudioSpecificConfig, just like
        // the Matroska path does.  This correctly sets profile, sample rate,
        // channel count and channel index in one consistent step.
        if (size >= 2)
        {
            m_aacRaw.m_id = 1;  // MPEG-2
            m_aacRaw.m_layer = 0;
            m_aacRaw.m_rdb = 0;
            m_aacRaw.readConfig(buff, size);
            m_hasConfig = true;
        }
        else
        {
            // Fallback: use stsd fields when AudioSpecificConfig is too short
            initAACDefaults();
        }
    }

    // The first frames of the track are left out: the encoder's priming of a later file of a join
    void setDropFrames(const int frames) { m_dropLeft = frames; }

    void extractData(MediaPacket* pkt, uint8_t* buff, const int size) override
    {
        uint8_t* dst = pkt->payload;
        const uint8_t* srcEnd = buff + size;
        // Every whole frame of the chunk, however small: AAC encodes digital silence in 4 bytes a frame, and a loop
        // that stopped 4 bytes before the end left those frames out, the index lost its place and the mux stopped
        // with "Out of index". The index moves on only for a frame that is taken.
        while (buff < srcEnd)
        {
            unsigned frameSize = m_sc->oneSampleSize;
            if (frameSize == 0)
            {
                if (m_sc->nextSample >= m_sc->sampleSizes.size())
                    break;
                frameSize = m_sc->sampleSizes[m_sc->nextSample];
                // An empty sample in the table has nothing to carry: it is passed over, as 2.20.0 did. Stopping at it
                // left the rest of the chunk unread and the mux stopped with "Invalid AAC frame".
                if (frameSize == 0)
                {
                    ++m_sc->nextSample;
                    continue;
                }
            }
            if (buff + frameSize > srcEnd)
                break;
            if (m_sc->oneSampleSize == 0)
                ++m_sc->nextSample;
            if (m_dropLeft > 0)
            {
                --m_dropLeft;
                buff += frameSize;
                continue;
            }
            if (isAAC)
            {
                // A layout given by a program config element goes into every frame: an ADTS header cannot name it.
                const auto& pce = m_aacRaw.inBandPce();
                const unsigned headerLen = AAC_HEADER_LEN + static_cast<unsigned>(pce.size());
                m_aacRaw.buildADTSHeader(dst, frameSize + headerLen);
                if (!pce.empty())
                    memcpy(dst + AAC_HEADER_LEN, pce.data(), pce.size());
                memcpy(dst + headerLen, buff, frameSize);
                dst += frameSize + headerLen;
            }
            else
            {
                memcpy(dst, buff, frameSize);
                dst += frameSize;
            }
            buff += frameSize;
        }
    }

    unsigned newBufferSize(uint8_t* buff, const unsigned size) override
    {
        // without any size no frame can be told from the next: nothing of the track is read
        if (m_sc->oneSampleSize == 0 && m_sc->sampleSizes.empty() && size > 4)
        {
            if (!m_tailWarned)
                LTRACE(LT_WARN, 2,
                       "Warning: audio track #" << m_sc->streamPlace
                                                << " of the MP4 file gives no sizes of its samples; none of them "
                                                   "can be read.");
            m_tailWarned = true;
            return 0;
        }
        unsigned left = size;
        int i = 0;
        int empties = 0;  // empty samples among the i entries of the table: no frame, no header
        for (; left > 0; ++i)
        {
            // One size for every sample (AC-3, for instance): a chunk is read up to the next chunk, and bytes between
            // the two that are not a whole sample were taken off all the same. The unsigned count went round and the
            // loop never ended: the file could not even be listed. They are left out now, as extractData leaves them.
            if (m_sc->oneSampleSize != 0 && m_sc->oneSampleSize > left)
            {
                // (not where the end of the file cuts the chunk: the file is said to be cut off)
                if (!m_tailWarned && m_demuxer->getProcessedBytes() < m_demuxer->fileSize())
                    LTRACE(LT_WARN, 2,
                           "Warning: audio track #" << m_sc->streamPlace << " of the MP4 file has " << left
                                                    << " bytes after the samples of a chunk; they are left out.");
                m_tailWarned = true;
                break;
            }
            left -= m_sc->oneSampleSize;
            if (m_sc->oneSampleSize == 0)
            {
                if (m_sc->nextSample + i >= m_sc->sampleSizes.size() && left <= 4)
                    break;  // a few bytes after the last sample, left out as before
                if (m_sc->nextSample + i >= m_sc->sampleSizes.size())
                    THROW(ERR_MOV_PARSE, "Out of index for AAC track #" << m_sc->streamPlace << " at position "
                                                                        << m_demuxer->getProcessedBytes())
                // a frame that is not whole in the chunk is not taken (extractData stops at it too)
                const unsigned frameSize = m_sc->sampleSizes[m_sc->nextSample + i];
                if (frameSize == 0)
                {
                    ++empties;  // passed over, as extractData passes over it
                    continue;
                }
                if (frameSize > left)
                    break;
                left -= frameSize;
            }
        }
        // A chunk that the end of the file cuts off ends in the middle of a frame: what is whole is taken, and the job
        // ends saying the file is cut off (buildIndex). That stopped it with "Invalid AAC frame", also for AC-3 (#64).
        if (left > 4 && m_sc->oneSampleSize == 0 && m_demuxer->getProcessedBytes() < m_demuxer->fileSize())
            THROW(ERR_MOV_PARSE, "Invalid audio frame in track #" << m_sc->streamPlace << " at position "
                                                                  << m_demuxer->getProcessedBytes())
        // the frames extractData leaves out: neither their bytes nor their headers. Empty samples are no frames.
        unsigned dropped = 0;
        const int drop = (std::min)(m_dropLeft, i - empties);
        for (int k = 0, taken = 0; taken < drop && k < i; ++k)
        {
            const unsigned sz = m_sc->oneSampleSize ? m_sc->oneSampleSize : m_sc->sampleSizes[m_sc->nextSample + k];
            if (sz == 0)
                continue;
            dropped += sz;
            ++taken;
        }
        const int frames = i;
        i -= empties;
        if (!isAAC)
            i = 0;
        const unsigned headerLen = AAC_HEADER_LEN + static_cast<unsigned>(m_aacRaw.inBandPce().size());
        const unsigned out = (size - left) - dropped + (i - (isAAC ? drop : 0)) * headerLen;
        // A chunk of nothing but dropped frames gives nothing, and extractData is then not called for it: its frames
        // are consumed here. For a track of one sample size too: its count of frames still to drop stayed where it
        // was, and every chunk after it was dropped, to the end of the part.
        if (out == 0 && drop > 0)
        {
            if (m_sc->oneSampleSize == 0)
                m_sc->nextSample += frames;
            m_dropLeft -= drop;
        }
        return out;
    }

    bool isAAC;

   private:
    int m_dropLeft = 0;
    bool m_tailWarned = false;
    bool m_hasConfig = false;            // the esds gave an AudioSpecificConfig
    uint8_t m_profileWithoutConfig = 1;  // AAC LC
    uint8_t* m_buff;
    int m_size;
    MovDemuxer* m_demuxer;
    MovTrack* m_sc;
    AACCodec m_aacRaw;
};

class MovParsedH264TrackData : public ParsedTrackPrivData
{
   public:
    // The largest NAL this reader will believe. newBufferSize measures the buffer and extractData
    // fills it, so both have to stop at the same value or one writes more than the other reserved.
    // It was 10 MiB, which dropped every picture larger than that, as an 8K picture coded without loss (42 MiB) is.
    // It is now the limit of the video readers (MAX_TMP_BUFFER_SIZE); a NAL also has to fit in its chunk, which is
    // what keeps a damaged length from reading past the data.
    static constexpr uint32_t MAX_NAL_SIZE = 256 * 1024 * 1024;

    MovParsedH264TrackData(MovDemuxer* demuxer, MovTrack* sc) : m_sc(sc), m_demuxer(demuxer), nal_length_size(4) {}
    void setPrivData(uint8_t* buff, int size) override
    {
        spsPpsList.clear();
        if (size < 6)
            THROW(ERR_MOV_PARSE, "Invalid H.264/AVC extra data format")
        nal_length_size = (buff[4] & 0x03) + 1;
        // Until a picture parameter set is found, here or in the stream (walkSample)
        m_ppsMissing = true;
        int spsCnt = buff[5] & 0x1f;
        if (spsCnt == 0)
            return;
        uint8_t* src = buff + 6;
        uint8_t* end = buff + size;
        for (; spsCnt > 0; spsCnt--)
        {
            if (src + 2 > end)
                THROW(ERR_MOV_PARSE, "Invalid H.264/AVC extra data format")
            int nalSize = (src[0] << 8) + src[1];
            src += 2;
            if (src + nalSize > end)
                THROW(ERR_MOV_PARSE, "Invalid H.264/AVC extra data format")
            if (nalSize > 0)
            {
                spsPpsList.emplace_back();
                for (int i = 0; i < nalSize; ++i, ++src) spsPpsList.rbegin()->push_back(*src);
            }
        }
        // The count of picture parameter sets was read even where the configuration ended before it: the byte after
        // the buffer decided whether the file was read or refused. A configuration that ends there has none, and the
        // stream has to carry them.
        if (src >= end)
        {
            LTRACE(LT_WARN, 2,
                   "Warning: the H.264 configuration (avcC) of an MP4 track ends before its picture parameter sets; "
                   "the stream itself has to carry them.");
            return;
        }
        int ppsCnt = *src++;
        for (; ppsCnt > 0; ppsCnt--)
        {
            if (src + 2 > end)
                THROW(ERR_MOV_PARSE, "Invalid H.264/AVC extra data format")
            int nalSize = (src[0] << 8) + src[1];
            src += 2;
            if (src + nalSize > end)
                THROW(ERR_MOV_PARSE, "Invalid H.264/AVC extra data format")
            if (nalSize > 0)
            {
                spsPpsList.emplace_back();
                for (int i = 0; i < nalSize; ++i, ++src) spsPpsList.rbegin()->push_back(*src);
                m_ppsMissing = false;
            }
        }
    }

    int getNalSize(const uint8_t* buff) const
    {
        if (nal_length_size == 1)
            return buff[0];
        if (nal_length_size == 2)
            return (buff[0] << 8) + buff[1];
        if (nal_length_size == 3)
            return (buff[0] << 16) + (buff[1] << 8) + buff[2];
        if (nal_length_size == 4)
            return (buff[0] << 24) + (buff[1] << 16) + (buff[2] << 8) + buff[3];

        THROW(ERR_MOV_PARSE, "MP4/MOV error: Unsupported H.264/AVC frame length field value " << nal_length_size)
    }

    void extractData(MediaPacket* pkt, uint8_t* /*buff*/, const int /*size*/) override
    {
        if (!m_out.empty())
            memcpy(pkt->payload, m_out.data(), m_out.size());
        m_sc->nextSample = m_indexAfter;
        spsPpsList.clear();
    }

    // The chunk, sample by sample as the track's sample sizes give them, each NAL with a 4 byte start code in place of
    // its length field; extractData copies what this builds. The chunk was walked as one run of NALs, by a second
    // walk in extractData as well: where a length made no sense, both gave up on the rest of the chunk, so damage in
    // one picture, as zero bytes filled into a file that was cut off, took every picture after it in the chunk with
    // it, hundreds of kilobytes. Each sample is walked on its own now, and the next one starts afresh. A chunk whose
    // samples the tables do not give is walked as one, as before.
    unsigned newBufferSize(uint8_t* buff, const unsigned size) override
    {
        m_out.clear();
        m_sampleStarts.clear();
        if (!buff || size == 0)
            return 0;

        if (nal_length_size < 1 || nal_length_size > 4)
            LTRACE(LT_WARN, 2, "MP4/MOV: invalid nal_length_size " << static_cast<int>(nal_length_size));

        for (const auto& ps : spsPpsList)
        {
            startCode();
            m_out.insert(m_out.end(), ps.begin(), ps.end());
        }
        size_t indexCur = m_sc->nextSample;
        const uint8_t* p = buff;
        const uint8_t* chunkEnd = buff + size;
        while (p < chunkEnd)
        {
            auto sampleSize = static_cast<size_t>(chunkEnd - p);
            if (m_sc->oneSampleSize)
                sampleSize = m_sc->oneSampleSize;
            else if (indexCur < m_sc->sampleSizes.size())
                sampleSize = m_sc->sampleSizes[indexCur];
            if (sampleSize == 0 || sampleSize > static_cast<size_t>(chunkEnd - p))
                sampleSize = static_cast<size_t>(chunkEnd - p);
            m_sampleStarts.emplace_back(indexCur, m_out.size());
            ++indexCur;
            // A sample whose length fields fill it exactly is whole. In the first that does not, the NALs before the
            // fault are kept, as they were. While samples go on failing, as where the sizes of the tables do not
            // match the data, nothing of them is kept: a length that happens to fit there brings no picture.
            m_nals.clear();
            const SampleWalk walk = walkSample(p, p + sampleSize, !m_faulty);
            if (walk == SampleWalk::Whole || !m_faulty)
                m_out.insert(m_out.end(), m_nals.begin(), m_nals.end());
            m_faulty = walk != SampleWalk::Whole;
            p += sampleSize;
        }
        m_indexAfter = indexCur;
        // extractData is not called for a chunk that gives nothing, and the next chunk starts after its samples all
        // the same
        if (m_out.empty())
            m_sc->nextSample = m_indexAfter;
        if (m_out.size() > UINT_MAX)
            THROW(ERR_MOV_PARSE, "MP4/MOV: a chunk of video too large to be read (" << m_out.size() << " bytes)")
        return static_cast<unsigned>(m_out.size());
    }

    // the samples of the chunk newBufferSize built, by their place in the track and where each begins in what it built
    [[nodiscard]] const std::vector<std::pair<size_t, size_t>>& sampleStarts() const { return m_sampleStarts; }

   private:
    std::vector<std::pair<size_t, size_t>> m_sampleStarts;
    void startCode()
    {
        m_out.push_back(0);
        m_out.push_back(0);
        m_out.push_back(0);
        m_out.push_back(1);
    }

    enum class SampleWalk
    {
        Whole,  // the length fields fill the sample exactly
        Zeros,  // from a length of 0 on, nothing but zero bytes
        Broken  // a length that does not fit
    };

    // The NALs of one sample, from its length fields, into m_nals. tell: a fault is named (the first of a run).
    SampleWalk walkSample(const uint8_t* cur, const uint8_t* end, const bool tell)
    {
        const auto put = [this](const uint8_t* nal, const uint32_t n)
        {
            m_nals.push_back(0);
            m_nals.push_back(0);
            m_nals.push_back(0);
            m_nals.push_back(1);
            m_nals.insert(m_nals.end(), nal, nal + n);
        };
        while (cur < end)
        {
            if (static_cast<size_t>(end - cur) < nal_length_size)
            {
                if (tell)
                    LTRACE(LT_WARN, 2,
                           "MP4/MOV: truncated NAL length field at position " << m_demuxer->getProcessedBytes()
                                                                              << ", stopping parse");
                return SampleWalk::Broken;
            }
            const auto nalSize = static_cast<uint32_t>(getNalSize(cur));
            cur += nal_length_size;
            // A length field of 0 is an empty NAL, which holds nothing, and is stepped over.
            if (nalSize == 0)
            {
                // Zero bytes from here to the end of the sample are no empty NALs but the data of a file that was cut
                // off and filled up with zeros. Its pictures, which hold nothing, were left out with no word but a
                // line about a truncated length field at the end of the file (#715).
                const uint8_t* zeroStart = cur - nal_length_size;
                if (end - zeroStart >= 16 && std::all_of(zeroStart, end, [](const uint8_t b) { return b == 0; }))
                {
                    static std::set<std::pair<std::string, int>> told;  // the file is opened more than once in a job
                    if (!traceWarnings::silent && told.emplace(m_demuxer->fileName(), m_sc->streamPlace).second)
                        LTRACE(LT_WARN, 2,
                               "Warning: video track #"
                                   << m_sc->streamPlace << " of " << m_demuxer->fileName()
                                   << ": part of its data is nothing but zero bytes, as in a file that was cut off "
                                      "and filled up. Pictures made of zero bytes hold nothing and are left out.");
                    return SampleWalk::Zeros;
                }
                continue;
            }
            if (nalSize > MAX_NAL_SIZE)
            {
                if (tell)
                    LTRACE(LT_WARN, 2,
                           "MP4/MOV: suspicious NAL size " << nalSize << " at position "
                                                           << m_demuxer->getProcessedBytes());
                return SampleWalk::Broken;
            }
            if (nalSize > static_cast<size_t>(end - cur))
            {
                if (tell)
                    LTRACE(LT_WARN, 2,
                           "MP4/MOV: NAL size " << nalSize << " exceeds frame boundary at position "
                                                << m_demuxer->getProcessedBytes());
                return SampleWalk::Broken;
            }
            // A configuration without picture parameter sets leaves them to the stream. Where the stream has none
            // either, no picture can be decoded, and such a file was muxed into an output with no picture at all
            // that said "Mux successful". 2.20.0 refused the configuration itself.
            if (m_ppsMissing && nalSize > 0)
            {
                const int nalType = cur[0] & 0x1f;
                if (nalType == 8)
                    m_ppsMissing = false;
                else if (nalType == 5)
                    THROW(ERR_MOV_PARSE, "Track " << m_sc->streamPlace << " of " << m_demuxer->fileName()
                                                  << ": the H.264 configuration (avcC) holds no picture parameter "
                                                     "sets, and the stream has none before its first IDR picture "
                                                     "either. Its pictures cannot be decoded.")
            }
            put(cur, nalSize);
            cur += nalSize;
        }
        return SampleWalk::Whole;
    }

    std::vector<uint8_t> m_out;   // the chunk as extractData hands it on (newBufferSize)
    std::vector<uint8_t> m_nals;  // the NALs of one sample (walkSample)
    size_t m_indexAfter = 0;      // the sample after the chunk
    bool m_faulty = false;        // the last sample walked was not whole

   protected:
    MovTrack* m_sc;
    MovDemuxer* m_demuxer;

    vector<vector<uint8_t>> spsPpsList;
    uint8_t nal_length_size;
    bool m_ppsMissing = false;  // H.264: no picture parameter set yet, in the avcC or the stream
};

class MovParsedH265TrackData final : public MovParsedH264TrackData
{
   public:
    MovParsedH265TrackData(MovDemuxer* demuxer, MovTrack* sc) : MovParsedH264TrackData(demuxer, sc) {}

    void setPrivData(uint8_t* buff, const int size) override
    {
        spsPpsList = hevc_extract_priv_data(buff, size, &nal_length_size);
    }
};

class MovParsedH266TrackData final : public MovParsedH264TrackData
{
   public:
    MovParsedH266TrackData(MovDemuxer* demuxer, MovTrack* sc) : MovParsedH264TrackData(demuxer, sc) {}

    void setPrivData(uint8_t* buff, const int size) override
    {
        spsPpsList = vvc_extract_priv_data(buff, size, &nal_length_size);
    }
};

// MPEG-4 Part 2 and ProRes, copied picture for picture into a Matroska output (VideoCopyStreamReader). Each sample
// becomes a record with its display time (stts and ctts), its decode time and its key frame flag (stss), behind one
// record with the picture size and the configuration. A fragmented file is timed by its tfdt boxes and its runs.
class MovParsedVideoCopyData final : public ParsedTrackPrivData
{
   public:
    MovParsedVideoCopyData(MovTrack* sc, const uint32_t fourcc) : m_sc(sc), m_fourcc(fourcc) {}

    void setPrivData(uint8_t* buff, const int size) override
    {
        if (buff && size > 0)
            m_config.assign(buff, buff + size);
    }

    unsigned newBufferSize(uint8_t* buff, const unsigned size) override
    {
        times();
        m_out.clear();
        if (!m_configSent)
        {
            put("VCFG", 4);
            be(m_sc->width, 2);
            be(m_sc->height, 2);
            be(m_fourcc, 4);
            be(m_config.size(), 4);
            m_out.insert(m_out.end(), m_config.begin(), m_config.end());
        }
        size_t indexCur = m_sc->nextSample;
        uint32_t used = 0;
        while (used < size)
        {
            uint32_t sampleSize = size - used;
            if (m_sc->oneSampleSize)
                sampleSize = m_sc->oneSampleSize;
            else if (indexCur < m_sc->sampleSizes.size())
                sampleSize = m_sc->sampleSizes[indexCur];
            sampleSize = (std::min)(sampleSize, size - used);
            if (sampleSize == 0)
                break;
            const size_t n = indexCur;
            // The track starts where its edit list says: with pictures reordered, its first picture is shown after
            // its first decode time, and the edit list moves it back to the start
            const int64_t dts =
                (n < m_dts.size() ? m_dts[n] : (m_dts.empty() ? 0 : m_dts.back())) - m_sc->editMediaTime;
            const int64_t pts = dts + (n < m_ctts.size() ? m_ctts[n] : 0);
            const int64_t dur = n < m_dur.size() ? m_dur[n] : 0;
            const bool key =
                m_sc->syncSamples.empty() ||
                std::binary_search(m_sc->syncSamples.begin(), m_sc->syncSamples.end(), static_cast<uint32_t>(n + 1));
            put("VCPY", 4);
            be(static_cast<uint64_t>(internal(pts)), 8);
            be(static_cast<uint64_t>(internal(dts)), 8);
            be(static_cast<uint64_t>(internal(dur)), 8);
            m_out.push_back(key ? 1 : 0);
            be(sampleSize, 4);
            m_out.insert(m_out.end(), buff + used, buff + used + sampleSize);
            used += sampleSize;
            ++indexCur;
        }
        m_indexAfter = indexCur;
        return static_cast<unsigned>(m_out.size());
    }

    void extractData(MediaPacket* pkt, uint8_t* /*buff*/, const int /*size*/) override
    {
        if (!m_out.empty())
            memcpy(pkt->payload, m_out.data(), m_out.size());
        pkt->payloadSize = static_cast<int>(m_out.size());
        m_sc->nextSample = m_indexAfter;
        m_configSent = true;
    }

   private:
    void put(const char* s, const size_t n) { m_out.insert(m_out.end(), s, s + n); }
    void be(const uint64_t v, const int bytes)
    {
        for (int i = bytes - 1; i >= 0; --i) m_out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    // a count of the track's time scale in INTERNAL_PTS_FREQ units, without overflowing for a fine time scale
    [[nodiscard]] int64_t internal(const int64_t t) const
    {
        const int64_t ts = m_sc->unitsPerSecond ? m_sc->unitsPerSecond : 1;
        return t / ts * INTERNAL_PTS_FREQ + t % ts * INTERNAL_PTS_FREQ / ts;
    }
    // The decode time, duration and composition offset of every sample, from stts and ctts
    void times()
    {
        if (m_timesDone)
            return;
        m_timesDone = true;
        int64_t t = 0;
        // ** NO MORE TIMES THAN THE TRACK CAN HAVE SAMPLES. ** An stts entry of 8 bytes could give 2^26 samples, and
        // each was made a decode time and a duration: about 1 GB for a track of a few pictures. The times are now made
        // for no more samples than newBufferSize can come to: the sizes stsz and the runs list (or the samples of one
        // size the file can hold), and one for each chunk past them, as a chunk without a size is one sample; and
        // never more than 2^26 as before. A valid stts gives as many samples as stsz, so nothing changes for it.
        const size_t samples =
            (std::min)(size_t{1} << 26, (m_sc->oneSampleSize ? size_t{m_sc->oneSizeCount} : m_sc->sampleSizes.size()) +
                                            m_sc->chunkStarts.size());
        for (const auto& e : m_sc->durationRuns)
            for (uint32_t i = 0; i < e.count && m_dts.size() < samples; ++i)
            {
                m_dts.push_back(t);
                m_dur.push_back(e.duration);
                t += e.duration;
            }
        // the samples of the fragments, after those of the moov: their times from tfdt and the runs
        m_dts.insert(m_dts.end(), m_sc->fragDts.begin(), m_sc->fragDts.end());
        m_dur.insert(m_dur.end(), m_sc->fragDur.begin(), m_sc->fragDur.end());
        for (const auto& e : m_sc->offsetRuns)
            for (uint32_t i = 0; i < e.count && m_ctts.size() < m_dts.size(); ++i)
                m_ctts.push_back(static_cast<int32_t>(static_cast<uint32_t>(e.duration)));
    }

    MovTrack* m_sc;
    uint32_t m_fourcc;
    std::vector<uint8_t> m_config;
    std::vector<uint8_t> m_out;
    std::vector<int64_t> m_dts, m_dur, m_ctts;
    bool m_timesDone = false;
    bool m_configSent = false;
    size_t m_indexAfter = 0;
};

// AV1 in an MP4 file (AV1 Codec ISO Media File Format Binding, 2.4): each sample is one temporal unit, its OBUs in the
// low overhead form with their sizes, and the temporal delimiters left out. The track had no newBufferSize, so the
// MP4 reader took every chunk to give no data at all: the track was listed as "Can't detect stream type" and could not
// be muxed. Each sample is now turned into the start code form the AV1 reader takes, behind a temporal delimiter as a
// Matroska block is, the configuration OBUs of av1C in front of the first. The samples of a chunk are told apart by
// their sizes in stsz, as for audio; newBufferSize works out the bytes and extractData hands them over.
class MovParsedAV1TrackData final : public ParsedTrackPrivData
{
   public:
    MovParsedAV1TrackData(MovDemuxer* /*demuxer*/, MovTrack* sc) : m_sc(sc) {}

    void setPrivData(uint8_t* buff, const int size) override { m_configOBUs = av1_extract_priv_data(buff, size); }

    unsigned newBufferSize(uint8_t* buff, const unsigned size) override
    {
        m_out.clear();
        size_t indexCur = m_sc->nextSample;
        uint32_t used = 0;
        while (used < size)
        {
            uint32_t sampleSize = size - used;
            if (m_sc->oneSampleSize)
                sampleSize = m_sc->oneSampleSize;
            else if (indexCur < m_sc->sampleSizes.size())
                sampleSize = m_sc->sampleSizes[indexCur++];
            sampleSize = (std::min)(sampleSize, size - used);
            if (sampleSize == 0)
                break;
            // the config OBUs in front of the first sample (av1_config_obus_for)
            if (!m_configSent && used == 0)
            {
                const auto config = av1_config_obus_for(m_configOBUs, buff, buff + sampleSize);
                m_out.insert(m_out.end(), config.begin(), config.end());
            }
            static constexpr uint8_t TD_START[4] = {0x00, 0x00, 0x01, 0x10};
            m_out.insert(m_out.end(), TD_START, TD_START + 4);
            convertSample(buff + used, buff + used + sampleSize);
            used += sampleSize;
        }
        m_indexAfter = indexCur;
        return static_cast<unsigned>(m_out.size());
    }

    void extractData(MediaPacket* pkt, uint8_t* /*buff*/, const int /*size*/) override
    {
        if (!m_out.empty())
            memcpy(pkt->payload, m_out.data(), m_out.size());
        pkt->payloadSize = static_cast<int>(m_out.size());
        m_sc->nextSample = m_indexAfter;
        m_configSent = true;
    }

   private:
    // The OBUs of one sample: a start code, the header without its size field, the payload with emulation prevention.
    // A temporal delimiter the sample carries after all is left out, as one is put in front of every sample.
    void convertSample(const uint8_t* src, const uint8_t* end)
    {
        while (src < end)
        {
            Av1ObuHeader obuHdr;
            const int hdrLen = obuHdr.parse(src, end);
            if (hdrLen < 0)
                break;
            // The last OBU of a sample may leave out its size field and run to the end of the sample (AV1 in
            // ISOBMFF, 2.4); it was dropped, and with it the picture.
            int leb128Bytes = 0;
            const int64_t payloadSize =
                obuHdr.obu_has_size_field ? decodeLeb128(src + hdrLen, end, leb128Bytes) : end - (src + hdrLen);
            const uint8_t* payload = src + hdrLen + leb128Bytes;
            if (payloadSize < 0 || payload + payloadSize > end)
                break;
            if (obuHdr.obu_type != Av1ObuType::TEMPORAL_DELIMITER)
            {
                m_out.insert(m_out.end(), {0x00, 0x00, 0x01, static_cast<uint8_t>(src[0] & ~0x02)});
                if (obuHdr.obu_extension_flag)
                    m_out.push_back(src[1]);
                if (payloadSize > 0)
                {
                    const size_t at = m_out.size();
                    m_out.resize(at + static_cast<size_t>(payloadSize) * 2 + 16);
                    const int encoded = av1_add_emulation_prevention(payload, payload + payloadSize, m_out.data() + at,
                                                                     m_out.size() - at);
                    if (encoded > 0)
                        m_out.resize(at + encoded);
                    else
                    {
                        m_out.resize(at);
                        m_out.insert(m_out.end(), payload, payload + payloadSize);
                    }
                }
            }
            src = payload + payloadSize;
        }
    }

    MovTrack* m_sc;
    std::vector<std::vector<uint8_t>> m_configOBUs;
    std::vector<uint8_t> m_out;  // the start code form of the chunk newBufferSize was given
    size_t m_indexAfter = 0;
    bool m_configSent = false;
};

// One MP4 sample is one packet of these codecs, and each is handed on in the form their reader takes from Matroska
// (matroskaParser.cpp): Opus with its OpusHead in front of the first packet and a 4 byte length in front of each;
// Vorbis and ALAC with a mark and the CodecPrivate in front of the first and a 4 byte length in front of each; VP8
// and VP9 each frame behind a start code, escaped, with a stop byte. The samples of a chunk are told apart by their
// sizes in stsz. newBufferSize works out the bytes, extractData hands them over.
class MovParsedFramedTrackData final : public ParsedTrackPrivData
{
   public:
    enum class Form
    {
        Opus,
        Vorbis,
        Alac,
        Vpx
    };
    MovParsedFramedTrackData(MovTrack* sc, const Form form) : m_sc(sc), m_form(form) {}

    // The first packets of the track are left out: the sound of a later file of a join that the sound before it
    // already covers (MovDemuxer::dropJoinPriming)
    void setDropFrames(const int frames) { m_dropLeft = frames; }

    void setPrivData(uint8_t* buff, const int size) override
    {
        m_head.clear();
        if (!buff || size <= 0)
            return;
        if (m_form == Form::Opus)
        {
            // OpusSpecificBox (Encapsulation of Opus in ISO BMFF, 4.3.2): big endian, no magic. OpusHead (RFC 7845,
            // 5.1): the magic, version 1, little endian.
            if (size < 11)
                return;
            const auto le = [this](const uint32_t v, const int bytes)
            {
                for (int i = 0; i < bytes; ++i) m_head.push_back(static_cast<uint8_t>(v >> (8 * i)));
            };
            m_head.assign({'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, buff[1]});
            le(static_cast<uint32_t>(buff[2]) << 8 | buff[3], 2);  // pre-skip
            le(static_cast<uint32_t>(buff[4]) << 24 | static_cast<uint32_t>(buff[5]) << 16 |
                   static_cast<uint32_t>(buff[6]) << 8 | buff[7],
               4);                                                 // input sample rate
            le(static_cast<uint32_t>(buff[8]) << 8 | buff[9], 2);  // output gain
            m_head.insert(m_head.end(), buff + 10, buff + size);   // mapping family and table
        }
        else if (m_form == Form::Alac)
        {
            // The alac box inside the sample entry, header, version and flags included, then the 24 byte
            // ALACSpecificConfig, which is what Matroska stores as its CodecPrivate
            const uint8_t* cfg = buff;
            int n = size;
            if (n >= 12 && memcmp(buff + 4, "alac", 4) == 0)
            {
                cfg += 12;
                n -= 12;
            }
            m_head.assign(cfg, cfg + n);
        }
        else
            m_head.assign(buff, buff + size);
    }

    unsigned newBufferSize(uint8_t* buff, const unsigned size) override
    {
        m_out.clear();
        size_t indexCur = m_sc->nextSample;
        if (!m_headSent)
        {
            if (m_form == Form::Opus)
                m_out.insert(m_out.end(), m_head.begin(), m_head.end());
            else if (m_form == Form::Vorbis || m_form == Form::Alac)
            {
                const char* mark = m_form == Form::Vorbis ? "VORBISCP" : "ALACCPRV";
                m_out.insert(m_out.end(), mark, mark + 8);
                be32(static_cast<uint32_t>(m_head.size()));
                m_out.insert(m_out.end(), m_head.begin(), m_head.end());
            }
        }
        uint32_t used = 0;
        while (used < size)
        {
            uint32_t sampleSize = size - used;
            if (m_sc->oneSampleSize)
                sampleSize = m_sc->oneSampleSize;
            else if (indexCur < m_sc->sampleSizes.size())
                sampleSize = m_sc->sampleSizes[indexCur++];
            sampleSize = (std::min)(sampleSize, size - used);
            if (sampleSize == 0)
                break;
            const uint8_t* s = buff + used;
            if (m_dropLeft > 0)
            {
                --m_dropLeft;
                used += sampleSize;
                continue;
            }
            if (m_form == Form::Vpx)
            {
                m_out.insert(m_out.end(), {0x00, 0x00, 0x01});
                const size_t at = m_out.size();
                m_out.resize(at + sampleSize * 2 + 4);
                const int n = NALUnit::encodeNAL(s, s + sampleSize, m_out.data() + at, sampleSize * 2 + 4);
                m_out.resize(at + (n > 0 ? n : 0));
                m_out.push_back(0x80);
            }
            else
            {
                be32(sampleSize);
                m_out.insert(m_out.end(), s, s + sampleSize);
            }
            used += sampleSize;
        }
        m_indexAfter = indexCur;
        return static_cast<unsigned>(m_out.size());
    }

    void extractData(MediaPacket* pkt, uint8_t* /*buff*/, const int /*size*/) override
    {
        if (!m_out.empty())
            memcpy(pkt->payload, m_out.data(), m_out.size());
        pkt->payloadSize = static_cast<int>(m_out.size());
        m_sc->nextSample = m_indexAfter;
        m_headSent = true;
    }

   private:
    void be32(const uint32_t v)
    {
        for (int i = 3; i >= 0; --i) m_out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    MovTrack* m_sc;
    Form m_form;
    std::vector<uint8_t> m_head;  // OpusHead, or the CodecPrivate of Vorbis and ALAC
    std::vector<uint8_t> m_out;
    size_t m_indexAfter = 0;
    bool m_headSent = false;
    int m_dropLeft = 0;
};

// Linear PCM, as the LPCM reader takes it from Matroska: a WAVE header in front of the first chunk, then the samples
// little endian. Floating point samples are not read, as from Matroska.
class MovParsedPCMTrackData final : public ParsedTrackPrivData
{
   public:
    MovParsedPCMTrackData(MovTrack* sc, const uint32_t format) : m_sc(sc), m_format(format) {}

    void setPrivData(uint8_t* buff, const int size) override
    {
        // pcmC (ISO/IEC 23003-5, 5.2): version and flags, format_flags (bit 0: little endian), PCM_sample_size
        if ((m_format == MKTAG('i', 'p', 'c', 'm') || m_format == MKTAG('f', 'p', 'c', 'm')) && buff && size >= 6)
        {
            m_sc->pcmBigEndian = (buff[4] & 1) == 0;
            m_sc->bitsPerSample = buff[5];
        }
    }

    unsigned newBufferSize(uint8_t* /*buff*/, const unsigned size) override
    {
        prepare();
        return size + static_cast<unsigned>(m_wave.size());
    }

    // The bytes of one sample of every channel, as prepare takes the format
    [[nodiscard]] unsigned bytesPerFrame() const
    {
        unsigned bits = m_sc->bitsPerSample;
        if (m_format == MKTAG('i', 'n', '2', '4'))
            bits = 24;
        else if (m_format == MKTAG('i', 'n', '3', '2') || m_format == MKTAG('f', 'l', '3', '2'))
            bits = 32;
        else if (m_format == MKTAG('f', 'l', '6', '4'))
            bits = 64;
        return m_sc->channels * (bits / 8);
    }

    void extractData(MediaPacket* pkt, uint8_t* buff, const int size) override
    {
        prepare();
        uint8_t* dst = pkt->payload;
        if (!m_wave.isEmpty())
        {
            memcpy(dst, m_wave.data(), m_wave.size());
            dst += m_wave.size();
            m_wave.clear();
            m_waveSent = true;
        }
        if (m_sc->pcmBigEndian && m_bits > 8)
            wave_format::toLittleEndian(dst, buff, size, m_bits);
        else
            memcpy(dst, buff, size);
        // 8 bit samples are signed in sowt, twos and ipcm, and in lpcm where its flags say so
        // (kAudioFormatFlagIsSigned- Integer, 4), and unsigned in a WAV, the form they are handed on in
        if (m_bits == 8 && !m_sc->pcmFloat && (m_format != MKTAG('l', 'p', 'c', 'm') || (m_sc->lpcmFlags & 4)))
            for (int i = 0; i < size; ++i) dst[i] ^= 0x80;
        pkt->payloadSize = static_cast<int>(dst - pkt->payload) + size;
    }

   private:
    void prepare()
    {
        if (m_waveSent || !m_wave.isEmpty())
            return;
        m_bits = static_cast<uint16_t>(m_sc->bitsPerSample);
        if (m_format == MKTAG('i', 'n', '2', '4'))
            m_bits = 24;
        else if (m_format == MKTAG('i', 'n', '3', '2') || m_format == MKTAG('f', 'l', '3', '2'))
            m_bits = 32;
        else if (m_format == MKTAG('f', 'l', '6', '4'))
            m_bits = 64;
        if (m_format == MKTAG('l', 'p', 'c', 'm'))
        {
            m_sc->pcmFloat = m_sc->lpcmFlags & 1;
            m_sc->pcmBigEndian = (m_sc->lpcmFlags & 2) != 0;
        }
        if (m_sc->pcmFloat && m_bits != 32 && m_bits != 64)
            THROW(ERR_MOV_PARSE, "MP4/MOV: floating point PCM of " << m_bits << " bits; only 32 and 64 bit is read")
        const auto channels = static_cast<uint16_t>(m_sc->channels);
        wave_format::buildWaveHeader(m_wave, m_sc->samplesPerSecond, channels, channels >= 6, m_bits, m_sc->pcmFloat);
    }
    MovTrack* m_sc;
    uint32_t m_format;
    uint16_t m_bits = 16;
    MemoryBlock m_wave;
    bool m_waveSent = false;
};

class MovParsedSRTTrackData final : public ParsedTrackPrivData
{
   public:
    // wvtt: the samples are WebVTT in ISO BMFF (ISO/IEC 14496-30) instead of 3GPP timed text (tx3g)
    MovParsedSRTTrackData(MovDemuxer* demuxer, MovTrack* sc, const bool wvtt = false)
        : m_buff(), m_size(0), m_demuxer(demuxer), m_sc(sc), sttsCnt(0), m_wvtt(wvtt)
    {
        m_packetCnt = 0;
        sttsPos = 0;
        m_timeOffset = 0;
    }

    // The duration getSttsVal gives next, without taking it; -1 where none is left
    [[nodiscard]] int64_t peekSttsVal() const
    {
        if (sttsCnt > 0 && sttsPos >= 0)
            return m_sc->durationRuns[static_cast<size_t>(sttsPos)].duration;
        if (sttsPos + 1 >= static_cast<int64_t>(m_sc->durationRuns.size()))
            return fragPos < m_sc->fragDur.size() ? static_cast<int64_t>(m_sc->fragDur[fragPos]) : -1;
        return m_sc->durationRuns[static_cast<size_t>(sttsPos + 1)].duration;
    }

    int64_t getSttsVal()
    {
        if (sttsCnt == 0)
        {
            // A fragmented file gives the durations of its samples in its fragments, after those its moov has: the
            // table ran out, and such a file could not even be listed ("invalid stts index").
            if (sttsPos + 1 >= static_cast<int64_t>(m_sc->durationRuns.size()) && fragPos < m_sc->fragDur.size())
            {
                if (m_sc->unitsPerSecond == 0)
                    THROW(ERR_MOV_PARSE, "MP4/MOV error: text track #"
                                             << m_sc->streamPlace
                                             << " has a time scale of 0 in its media header (mdhd)")
                return m_sc->fragDur[fragPos++];
            }
            sttsPos++;
            if (sttsPos >= static_cast<unsigned>(m_sc->durationRuns.size()))
                THROW(ERR_MOV_PARSE, "MP4/MOV error: invalid stts index for SRT track #"
                                         << m_sc->streamPlace << " at position " << m_demuxer->getProcessedBytes())

            sttsCnt = m_sc->durationRuns[static_cast<size_t>(sttsPos)].count;
        }
        sttsCnt--;
        // The text track's own time scale, from its media header. Zero ended the program on the spot
        // (a hardware divide error), even when the file was only being listed.
        if (m_sc->unitsPerSecond == 0)
            THROW(ERR_MOV_PARSE, "MP4/MOV error: text track #" << m_sc->streamPlace
                                                               << " has a time scale of 0 in its media header (mdhd)")
        return m_sc->durationRuns[static_cast<size_t>(sttsPos)].duration;  // in the track's time scale
    }

    void setPrivData(uint8_t* buff, const int size) override
    {
        m_buff = buff;
        m_size = size;
        sttsCnt = 0;
        sttsPos = -1;
        fragPos = 0;
    }

    void extractData(MediaPacket* pkt, uint8_t* buff, const int size) override
    {
        const std::string cues = renderChunk(buff, static_cast<uint32_t>(size), true);
        memcpy(pkt->payload, cues.data(), cues.size());
    }

    unsigned newBufferSize(uint8_t* buff, const unsigned size) override
    {
        const std::string cues = renderChunk(buff, size, false);
        // A chunk of samples without text produces nothing, and then extractData is not called for
        // it: its samples are consumed here, or every later chunk is read with stale sizes and times
        if (cues.empty())
            renderChunk(buff, size, true);
        return static_cast<unsigned>(cues.size());
    }

    // WebVTT kept in its own form: each cue becomes a record of a copied Matroska text track (WvttCueMerger) instead
    // of an SRT cue; webm: in WebM's form; pid: the track's number in the file, for the warnings; the cues are read
    // from fileName (readCopyCues). The times inside the cue texts are on the media timeline, which for a track timed
    // by its fragments starts at the first tfdt.
    void setCopy(const bool webm, const int pid, const std::string& fileName)
    {
        const bool fragTimed = m_sc->durationRuns.empty() && !m_sc->fragDts.empty();
        m_copy.emplace(webm, "track " + std::to_string(pid) + " of " + fileName,
                       fragTimed ? unitsToMs(m_sc->fragDts.front()) : 0);
        m_copySamples = 0;
        m_copyFile = fileName;
        m_copyRead = false;
    }

    [[nodiscard]] bool isWvtt() const { return m_wvtt; }
    [[nodiscard]] bool isCopy() const { return m_copy.has_value(); }

    // Why the track does not fit in memory in its own form (MovDemuxer::wvttCopyOverLimit), in words; empty where it
    // fits. spans: its chunks as the demux reads them from fileName (MovDemuxer::chunkSpans).
    std::string copyOverLimit(const std::string& fileName, const std::vector<std::pair<int64_t, int64_t>>& spans)
    {
        if (m_sc->unitsPerSecond == 0)
            return {};  // the first chunk the demux reads stops the job, as for any text track
        WvttCueMerger::CueCount cues;
        bool fits = true;
        const auto count =
            [&cues, &fits](const uint8_t* data, const uint8_t* end, const int64_t startMs, const int64_t endMs)
        {
            fits = cues.add(data, end, startMs, endMs);
            return fits;
        };
        if (!walkSamples(fileName, spans, count))
            return "has more than " + std::to_string(maxCopyBytes >> 20) + " MB of samples";
        if (!fits)
            return "holds more than " + std::to_string(WvttCueMerger::maxCues) + " cues";
        return {};
    }

   private:
    // The most bytes of samples the demux hands on for a track kept in its own form: more are not held in memory
    static constexpr int64_t maxCopyBytes = int64_t{1} << 26;

    // Each sample of the track as the demux hands it on: the chunks as it reads them (spans), each walked as
    // renderChunk walks the bytes of a chunk, a sample as long as the tables give it and no longer than what is left
    // of its chunk. onSample(data, end, startMs, endMs) is given the bytes of the sample and its start and end in ms on
    // the track's timeline, and stops the walk where it gives false; so does a sample the track's times do not reach.
    // False, with nothing read, where the chunks hold more than maxCopyBytes.
    template <typename F>
    bool walkSamples(const std::string& fileName, const std::vector<std::pair<int64_t, int64_t>>& spans, F onSample)
    {
        // Chunks that lie close together, as in a file of text alone, are read together, up to this much at a time,
        // rather than with a read each
        static constexpr int64_t spanBytes = int64_t{1} << 20;
        static constexpr int64_t spanGap = int64_t{1} << 16;
        int64_t total = 0;
        for (const auto& s : spans) total += s.second;
        if (total > maxCopyBytes)
            return false;
        File file;
        if (!file.open(fileName.c_str(), File::ofRead))
            THROW(ERR_FILE_NOT_FOUND, "Can't open stream " << fileName)
        const int64_t savedSttsPos = sttsPos;
        const int64_t savedSttsCnt = sttsCnt;
        const size_t savedFragPos = fragPos;
        sttsPos = -1;  // as setPrivData leaves them for the first chunk
        sttsCnt = 0;
        fragPos = 0;
        const auto toMs = [this](const int64_t units) { return ticksToMs(units, m_sc->unitsPerSecond); };
        size_t indexCur = 0;     // the next entry of the table of sample sizes, as nextSample in renderChunk
        int64_t timeOffset = 0;  // in the track's time scale, as in renderChunk
        std::vector<uint8_t> span;
        int64_t spanAt = 0;  // where the bytes in span start in the file
        bool go = true;
        for (size_t k = 0; go && k < spans.size(); ++k)
        {
            const auto [at, bytes] = spans[k];
            if (at < spanAt || at + bytes > spanAt + static_cast<int64_t>(span.size()))
            {
                // a span from this chunk over those after it that follow it closely
                int64_t end = at + bytes;
                for (size_t n = k + 1; n < spans.size() && spans[n].first >= end && spans[n].first - end <= spanGap &&
                                       spans[n].first + spans[n].second - at <= spanBytes;
                     ++n)
                    end = spans[n].first + spans[n].second;
                span.resize(static_cast<size_t>(end - at));
                spanAt = at;
                if (file.seek(at, File::SeekMethod::smBegin) == -1 ||
                    file.read(span.data(), static_cast<uint32_t>(span.size())) != static_cast<int>(span.size()))
                    break;
            }
            const uint8_t* data = span.data() + (at - spanAt);
            const auto size = static_cast<uint32_t>(bytes);
            uint32_t used = 0;
            while (go && used < size)
            {
                uint32_t sampleSize = size - used;  // without a size table, what is left, as in renderChunk
                if (m_sc->oneSampleSize)
                    sampleSize = m_sc->oneSampleSize;
                else if (indexCur < m_sc->sampleSizes.size())
                    sampleSize = m_sc->sampleSizes[indexCur++];
                sampleSize = (std::min)(sampleSize, size - used);
                if (peekSttsVal() < 0)
                {
                    go = false;
                    break;
                }
                const bool fragTimed = m_sc->durationRuns.empty() && sttsCnt == 0;
                if (const int64_t first = fragStart(fragPos, fragTimed); first >= 0)
                    timeOffset = first;
                int64_t endUnits = timeOffset + getSttsVal();
                if (const int64_t next = fragStart(fragPos, fragTimed); next >= timeOffset && next < endUnits)
                    endUnits = next;
                go = onSample(data + used, data + used + sampleSize, toMs(timeOffset), toMs(endUnits));
                timeOffset = endUnits;
                used += sampleSize;
                if (sampleSize == 0 && m_sc->oneSampleSize == 0 && indexCur >= m_sc->sampleSizes.size())
                    break;  // a zero size with no table left cannot advance
            }
        }
        sttsPos = savedSttsPos;
        sttsCnt = savedSttsCnt;
        fragPos = savedFragPos;
        return true;
    }

    // Every cue of a track kept in its own form, read from the file and merged once, when the demux reads the track's
    // first chunk: renderChunk hands each cue on with the chunk that holds the sample it starts in, its end already
    // known from the samples after it. The samples are those the demux hands on (walkSamples); the cues still open at
    // the end end where the last sample read ends.
    void readCopyCues()
    {
        if (!m_copy || m_sc->unitsPerSecond == 0)
            return;  // without a time scale the first chunk the demux reads stops the job, as for any text track
        uint64_t sample = 0;  // the samples added
        bool fits = true;
        const auto add =
            [this, &sample, &fits](const uint8_t* data, const uint8_t* end, const int64_t startMs, const int64_t endMs)
        {
            fits = m_copy->addSample(data, end, sample++, startMs, endMs);
            return fits;
        };
        // where the file lies in the output, as renderChunk takes it, for the times the warnings give
        const auto nsToMs = [](const int64_t ns) { return (ns >= 0 ? ns + 500000 : ns - 500000) / 1000000; };
        const int64_t joinNs = m_demuxer->joinStartNs();
        m_copy->setPlace(nsToMs(m_demuxer->textStartNs(static_cast<int32_t>(m_sc->streamPlace)) + joinNs),
                         nsToMs(joinNs));
        // (a track over either limit is taken as SRT text before it gets here: wvttCopyOverLimit)
        if (!walkSamples(m_copyFile, m_demuxer->chunkSpans(static_cast<int>(m_sc->streamPlace) - 1), add))
            THROW(ERR_MOV_PARSE, "MP4/MOV: WebVTT track #" << m_sc->streamPlace << " has more than "
                                                           << (maxCopyBytes >> 20)
                                                           << " MB of samples, more than keep-text keeps in memory "
                                                              "as WebVTT.")
        if (!fits)
            THROW(ERR_MOV_PARSE, "MP4/MOV: WebVTT track #" << m_sc->streamPlace << " holds more than "
                                                           << WvttCueMerger::maxCues
                                                           << " cues, more than keep-text keeps in memory as WebVTT.")
        m_copy->closeAll();
    }

    // units of the track's time scale in ms, rounded; 0 for a time before 0, or one whose ms would not fit
    [[nodiscard]] int64_t unitsToMs(const int64_t units) const
    {
        const int64_t scale = m_sc->unitsPerSecond;
        if (units < 0 || scale == 0 || units / scale > INT64_MAX / 1000 - 1)
            return 0;
        return units / scale * 1000 + (units % scale * 1000 + scale / 2) / scale;
    }

    // Where sample i starts against the track's first sample, by the decode times of the fragments (renderChunk); -1
    // where the track is not timed by its fragments or the time is not taken
    [[nodiscard]] int64_t fragStart(const size_t i, const bool fragTimed) const
    {
        if (!fragTimed || i >= m_sc->fragDts.size() || i >= m_sc->fragDur.size())
            return -1;
        const uint64_t at = static_cast<uint64_t>(m_sc->fragDts[i]) - static_cast<uint64_t>(m_sc->fragDts.front());
        return at < (uint64_t{1} << 40) ? static_cast<int64_t>(at) : -1;
    }

    // The samples of one chunk, as SRT cues. A chunk can hold several samples, among them samples
    // without text that only mark time, and each sample has its own duration in stts. The whole
    // chunk used to be taken as ONE sample: the text of the first sample with text got the times of
    // the empty sample before it, the samples after it were lost, and their bytes were read as a
    // style box, whose length could send the reader backwards and loop for ever. The sample sizes
    // come from stsz, as for the audio above. With commit false nothing is consumed, so the size
    // pass and the copy pass see the same samples.
    std::string renderChunk(const uint8_t* buff, const uint32_t size, const bool commit)
    {
        if (m_copy && !m_copyRead)
        {
            m_copyRead = true;
            readCopyCues();
        }
        const int64_t savedSttsPos = sttsPos;
        const int64_t savedSttsCnt = sttsCnt;
        const size_t savedFragPos = fragPos;
        size_t indexCur = m_sc->nextSample;
        int64_t timeOffset = m_timeOffset;
        int counter = m_packetCnt;
        std::string out;
        uint32_t used = 0;
        // Where the track starts against the first video track: an empty edit in front of a text track delays every
        // cue (a cue due at 5 s after an empty edit of 5 s came at 0). A text track gets no Stream
        // delay in the listing, so nothing else moves it.
        // A later file of a join starts where the pictures of the files before it end: its cues came at their own
        // times, before that point, in the middle of the file before.
        // In a file cut without re-encoding the edit list of the text track skips the text
        // before the cut, and the video keeps the pictures from the key picture before it: the cues came as if the file
        // were not cut, seconds late (#63). The text track starts as the sound does (textStartNs): less what its edit
        // list skips, plus the pictures the video keeps. In a file that is not cut both are 0.
        const auto nsToMs = [](const int64_t ns) { return (ns >= 0 ? ns + 500000 : ns - 500000) / 1000000; };
        const int64_t joinNs = m_demuxer->joinStartNs();
        const int64_t startMs = nsToMs(m_demuxer->textStartNs(static_cast<int32_t>(m_sc->streamPlace)) + joinNs);
        // ** THE SUBTITLES OF A FILE OF A JOIN STAY WHERE THE FILE PLAYS. ** A cue that the file's own edit list cuts
        // away came back before the file, among the subtitles of the file before, where the file was not the first:
        // only a time before the start of the output was cut. One that ends where the file starts, or before, is cut
        // away, and one that runs over it starts there (bounds.fromMs).
        // A file of a join whose subtitles run on past its pictures (or the pictures of the video file at its place, in
        // a join of text alone), past its sound in a file without video, or past the edit of its text track in a file
        // of text alone that no video file places: one that starts where the next file plays
        // came after the first subtitles of that file, the times going back in the output (a Matroska track, a .vtt or
        // .srt file, the pictures drawn for a disc), and --cut-end lost the ones after it. It is left out, as is every
        // later one of the file, and one that runs over that point ends there, so that the pictures drawn for it are
        // cleared before the next file's first subtitle (bounds.untilMs). The times compared are those the subtitles
        // play at, after the edit list of the file's text track.
        const int64_t nextNs = m_demuxer->nextJoinStartNs();
        WvttCueMerger::Bounds bounds;
        bounds.fromMs = nsToMs(joinNs);
        bounds.untilMs = nextNs < 0 ? -1 : nsToMs(nextNs);
        switch (m_demuxer->nextJoinBy())
        {
        case MovDemuxer::JoinEnd::PlacedPictures:
            bounds.untilWhat = "the pictures of the video file at its place in the join end";
            break;
        case MovDemuxer::JoinEnd::Sound:
            bounds.untilWhat = "the file's sound ends";
            break;
        case MovDemuxer::JoinEnd::Text:
            bounds.untilWhat = "the file's text track ends";
            break;
        default:
            bounds.untilWhat = "the file's pictures end";
        }
        const auto late = [&bounds](const int64_t ms)
        { return bounds.untilMs >= 0 && (std::max)(bounds.fromMs, ms) >= bounds.untilMs; };
        // No subtitle of the next file starts before it plays: the pictures drawn for the last subtitles of this file
        // are decoded in time for the next file's first (SRTStreamReader::addJoint)
        if (commit && !m_copy && bounds.untilMs >= 0 && !m_jointTold)
        {
            m_demuxer->addJoint(static_cast<int>(m_sc->streamPlace), bounds.untilMs);
            m_jointTold = true;
        }
        uint64_t samples = m_copySamples;
        while (used < size)
        {
            // the bytes after the last sample of the fragments belong to no sample
            if (!m_sc->fragDur.empty() && m_sc->oneSampleSize == 0 && indexCur >= m_sc->sampleSizes.size() &&
                peekSttsVal() < 0)
                break;
            uint32_t sampleSize = size - used;  // without a size table, what is left, as before
            if (m_sc->oneSampleSize)
                sampleSize = m_sc->oneSampleSize;
            else if (indexCur < m_sc->sampleSizes.size())
                sampleSize = m_sc->sampleSizes[indexCur++];
            sampleSize = (std::min)(sampleSize, size - used);
            // A text track whose samples are all in fragments starts each sample at its decode time in its fragment
            // (its tfdt, ISO/IEC 14496-12, 8.8.12), from that of its first sample. The durations were added up instead,
            // so one that runs past the next fragment's tfdt moved every later cue: the subtitles of a DASH
            // file whose first empty sample lasts 6 s from 0.92 s came 0.92 s late.
            // A sample ends at its duration, or where the next sample starts if that is earlier, so that a cue never
            // runs into the next one; the time an empty sample hands on to the text after it is where that text
            // starts. A damaged tfdt can be any 64-bit value: a time before the first sample or beyond 2^40 units
            // (12 days at 1 MHz) is not taken (-1), and the durations go on as before.
            const bool fragTimed = m_sc->durationRuns.empty() && sttsCnt == 0;
            const auto fragAt = [this, fragTimed](const size_t i) { return fragStart(i, fragTimed); };
            if (const int64_t at = fragAt(fragPos); at >= 0)
                timeOffset = at;
            // The times are added up in the track's own time scale and only each cue's time is rounded to
            // milliseconds: every duration was cut to whole milliseconds and then added, so the cues came earlier
            // and earlier (480 ms by the 1200th subtitle at a time scale of 600).
            int64_t endUnits = timeOffset + getSttsVal();
            if (const int64_t next = fragAt(fragPos); next >= timeOffset && next < endUnits)
                endUnits = next;  // fragPos is the next sample now
            const auto toMs = [this](const int64_t units) { return ticksToMs(units, m_sc->unitsPerSecond); };
            const int64_t startTime = (std::max)(bounds.fromMs, toMs(timeOffset) + startMs);
            int64_t endTime = (std::max)(bounds.fromMs, toMs(endUnits) + startMs);
            if (bounds.untilMs >= 0 && startTime < bounds.untilMs)
                endTime = (std::min)(endTime, bounds.untilMs);
            if (m_copy)
            {
                ++samples;  // the cues were read when the track was opened (readCopyCues)
                timeOffset = endUnits;
                used += sampleSize;
                if (sampleSize == 0 && m_sc->oneSampleSize == 0 && indexCur >= m_sc->sampleSizes.size())
                    break;
                continue;
            }
            std::string cue = m_wvtt
                                  ? webVttCueFor(buff + used, buff + used + sampleSize, startTime, endTime, counter + 1)
                                  : cueFor(buff + used, buff + used + sampleSize, startTime, endTime, counter + 1);
            // A broken box of a WebVTT sample is left out here as where WebVTT is kept in its own form, and now with
            // the same warning and count, once for each track of a file (it was left out without a word)
            if (commit && m_wvtt)
                if (const size_t broken = WvttCueMerger::brokenBoxes(buff + used, buff + used + sampleSize); broken > 0)
                {
                    const std::string track =
                        "track " + std::to_string(m_sc->streamPlace) + " of " + m_demuxer->fileName();
                    if (m_brokenBoxes == 0 && WvttCueMerger::firstBrokenTold(track, bounds.fromMs, false))
                        LTRACE(LT_WARN, 2, WvttCueMerger::brokenBoxWarning(track, startTime, bounds.fromMs));
                    m_brokenBoxes += broken;
                }
            // a cue wholly before the start of its file, cut away by the edit list of its track, is left out as such:
            // it was taken for one that ends when it starts
            if (!cue.empty() && toMs(timeOffset) + startMs < bounds.fromMs && toMs(endUnits) + startMs <= bounds.fromMs)
                cue.clear();
            else if (!cue.empty() && late(startTime))
            {
                if (!m_lateWarned)
                    LTRACE(LT_WARN, 2,
                           WvttCueMerger::lateCueWarning(
                               "track " + std::to_string(m_sc->streamPlace) + " of " + m_demuxer->fileName(), startTime,
                               bounds));
                m_lateWarned = true;
                cue.clear();
            }
            if (!cue.empty())
            {
                if (counter == 0)
                    out += "\xEF\xBB\xBF";  // UTF-8 header
                out += cue;
                ++counter;
                // The samples of a text track follow one another without a gap, an empty one where nothing is shown.
                // A subtitle whose next sample holds text (more than the length of an empty tx3g sample, or than a
                // vtte box) is followed by it at once (SRTStreamReader::addTouchingCue).
                // One that an empty sample and then one with text follow is followed after that sample's duration
                // (SRTStreamReader::addNextCueStart).
                // Not by a subtitle left out as one that starts where the next file of a join plays: the one before
                // it then stayed on the screen up to the next file's first subtitle, or the end of the track.
                const uint32_t emptySize = m_wvtt ? 8u : 2u;
                if (commit && m_sc->oneSampleSize == 0 && indexCur < m_sc->sampleSizes.size())
                {
                    if (m_sc->sampleSizes[indexCur] > emptySize)
                    {
                        if (!late(toMs(endUnits) + startMs))
                            m_demuxer->addTouchingCue(static_cast<int>(m_sc->streamPlace), startTime);
                    }
                    else if (indexCur + 1 < m_sc->sampleSizes.size() && m_sc->sampleSizes[indexCur + 1] > emptySize)
                        if (const int64_t gap = peekSttsVal(); gap > 0)
                        {
                            const int64_t textAt = fragAt(fragPos + 1);
                            const int64_t nextAt =
                                (std::max)(bounds.fromMs, toMs(textAt >= endUnits ? textAt : endUnits + gap) + startMs);
                            if (!late(nextAt))
                                m_demuxer->addNextCueStart(static_cast<int>(m_sc->streamPlace), startTime, nextAt);
                        }
                }
            }
            timeOffset = endUnits;
            used += sampleSize;
            if (sampleSize == 0 && m_sc->oneSampleSize == 0 && indexCur >= m_sc->sampleSizes.size())
                break;  // a zero size with no table left cannot advance
        }
        // the count of the broken boxes of a drawn WebVTT track, when its last sample is read
        if (commit && m_brokenBoxes > 1 && !m_brokenCounted && m_sc->oneSampleSize == 0 &&
            indexCur >= m_sc->sampleSizes.size())
        {
            m_brokenCounted = true;
            const std::string track = "track " + std::to_string(m_sc->streamPlace) + " of " + m_demuxer->fileName();
            if (WvttCueMerger::firstBrokenTold(track, bounds.fromMs, true))
                LTRACE(LT_WARN, 2, WvttCueMerger::brokenCountWarning(track, m_brokenBoxes));
        }
        // the cues that start in the samples read up to the end of this chunk
        size_t nextCue = 0;
        if (m_copy)
            out = m_copy->records(samples, startMs, nextCue, bounds);
        if (commit)
        {
            m_sc->nextSample = indexCur;
            m_timeOffset = timeOffset;
            m_packetCnt = counter;
            if (m_copy)
            {
                m_copySamples = samples;
                m_copy->handedOn(nextCue);
            }
        }
        else
        {
            sttsPos = savedSttsPos;
            sttsCnt = savedSttsCnt;
            fragPos = savedFragPos;
        }
        return out;
    }

    // One WebVTT sample as an SRT cue: a sample is either a vtte box (no cue for that time) or one or more vttc boxes
    // that are shown together, each with its text in a payl box. Their texts become one cue, a line each; the cue
    // settings (sttg), identifiers (iden) and comments (vtta) have no place in SRT, and the times inside a cue are
    // dropped with the other tags SRT does not have. A cue that overlaps another is split by the format into samples
    // that do not, so it comes out as more than one cue with the same text.
    static std::string webVttCueFor(const uint8_t* buff, const uint8_t* end, const int64_t startTime,
                                    const int64_t endTime, const int counter)
    {
        const auto be32 = [](const uint8_t* p)
        { return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | p[2] << 8 | p[3]; };
        std::string text;
        for (const uint8_t* p = buff; end - p >= 8;)
        {
            const uint32_t len = be32(p);
            if (len < 8 || len > static_cast<uint32_t>(end - p))
                break;
            if (be32(p + 4) == 0x76747463)  // 'vttc'
                for (const uint8_t* q = p + 8; p + len - q >= 8;)
                {
                    const uint32_t clen = be32(q);
                    if (clen < 8 || clen > static_cast<uint32_t>(p + len - q))
                        break;
                    if (be32(q + 4) == 0x7061796C)  // 'payl'
                    {
                        std::string line = webVttToSrtText(std::string(reinterpret_cast<const char*>(q + 8), clen - 8));
                        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
                        if (!line.empty())
                            text += (text.empty() ? "" : "\n") + line;
                    }
                    q += clen;
                }
            p += len;
        }
        if (text.empty())
            return {};
        std::string cue = int32ToStr(counter);
        cue += "\n";
        cue += floatToTime(static_cast<double>(startTime) / 1000.0, ',');
        cue += " --> ";
        cue += floatToTime(static_cast<double>(endTime) / 1000.0, ',');
        cue += "\n";
        cue += text;
        cue += "\n\n";
        return cue;
    }

    // The text of a sample in UTF-8. A timed text sample may also be in UTF-16, and then it starts with a byte order
    // mark; it was copied as UTF-8, so every letter of it came out as a broken character. A pair that is not a
    // whole character becomes U+FFFD.
    static std::string sampleText(const uint8_t* buff, const size_t len)
    {
        const bool be = len >= 2 && buff[0] == 0xFE && buff[1] == 0xFF;
        const bool le = len >= 2 && buff[0] == 0xFF && buff[1] == 0xFE;
        if (!be && !le)
            return {reinterpret_cast<const char*>(buff), len};
        const auto unitAt = [&](const size_t i)
        { return static_cast<uint32_t>(be ? buff[i] << 8 | buff[i + 1] : buff[i + 1] << 8 | buff[i]); };
        std::string out;
        for (size_t i = 2; i + 1 < len; i += 2)
        {
            uint32_t c = unitAt(i);
            if (c >= 0xD800 && c <= 0xDBFF && i + 3 < len && unitAt(i + 2) >= 0xDC00 && unitAt(i + 2) <= 0xDFFF)
            {
                c = 0x10000 + ((c - 0xD800) << 10) + (unitAt(i + 2) - 0xDC00);
                i += 2;
            }
            else if (c >= 0xD800 && c <= 0xDFFF)
                c = 0xFFFD;
            if (c < 0x80)
                out += static_cast<char>(c);
            else if (c < 0x800)
            {
                out += static_cast<char>(0xC0 | c >> 6);
                out += static_cast<char>(0x80 | (c & 0x3F));
            }
            else if (c < 0x10000)
            {
                out += static_cast<char>(0xE0 | c >> 12);
                out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
                out += static_cast<char>(0x80 | (c & 0x3F));
            }
            else
            {
                out += static_cast<char>(0xF0 | c >> 18);
                out += static_cast<char>(0x80 | (c >> 12 & 0x3F));
                out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
                out += static_cast<char>(0x80 | (c & 0x3F));
            }
        }
        return out;
    }

    // One sample as an SRT cue with the styles it carries, or nothing for a sample without text
    static std::string cueFor(const uint8_t* buff, const uint8_t* end, const int64_t startTime, const int64_t endTime,
                              const int counter)
    {
        if (end - buff < 2)
            return {};
        const auto textLen = static_cast<size_t>(buff[0] << 8 | buff[1]);
        buff += 2;
        if (textLen == 0 || textLen > static_cast<size_t>(end - buff))
            return {};
        std::string text = sampleText(buff, textLen);
        buff += textLen;
        std::vector<pair<int, string>> tags;
        while (end - buff >= 8)
        {
            int64_t boxLen = static_cast<int64_t>(buff[0]) << 24 | buff[1] << 16 | buff[2] << 8 | buff[3];
            const uint32_t boxType = static_cast<uint32_t>(buff[4]) << 24 | buff[5] << 16 | buff[6] << 8 | buff[7];
            const uint8_t* body = buff + 8;
            if (boxLen == 1)  // 64-bit length
            {
                if (end - buff < 16)
                    break;
                boxLen = 0;
                for (int i = 0; i < 8; i++) boxLen = boxLen << 8 | buff[8 + i];
                body = buff + 16;
            }
            // A box shorter than its own header, or longer than what is left, ends the reading
            if (boxLen < body - buff || boxLen > end - buff)
                break;
            const uint8_t* boxEnd = buff + boxLen;
            if (boxType == 0x7374796C && boxEnd - body >= 2)  // 'styl' box
            {
                const auto entryCount = static_cast<uint16_t>(body[0] << 8 | body[1]);
                const uint8_t* rec = body + 2;
                // startChar, endChar, font-ID, face style flags, font-size, text-color-rgba[4]
                for (uint16_t i = 0; i < entryCount && boxEnd - rec >= 12; ++i, rec += 12)
                {
                    const auto startChar = static_cast<uint16_t>(rec[0] << 8 | rec[1]);
                    const auto endChar = static_cast<uint16_t>(rec[2] << 8 | rec[3]);
                    const uint8_t face = rec[6];
                    if (startChar >= endChar)
                        continue;
                    std::string open;
                    std::string close;
                    if (face & 1)
                    {
                        open += "<b>";
                        close.insert(0, "</b>");
                    }
                    if (face & 2)
                    {
                        open += "<i>";
                        close.insert(0, "</i>");
                    }
                    if (face & 4)
                    {
                        open += "<u>";
                        close.insert(0, "</u>");
                    }
                    tags.insert(tags.begin(), std::make_pair(startChar, open));
                    tags.emplace_back(endChar, close);
                }
            }
            buff = boxEnd;
        }
        if (!tags.empty())
        {
            // The styl positions count characters, not bytes: with any letter outside ASCII the tags were put inside
            // a character, which broke it, and onto the wrong letters. Each position becomes the byte where its
            // character begins in the UTF-8 text.
            std::vector<size_t> charStart;
            for (size_t i = 0; i < text.size(); ++i)
                if ((static_cast<uint8_t>(text[i]) & 0xC0) != 0x80)
                    charStart.push_back(i);
            charStart.push_back(text.size());
            for (auto& [pos, tag] : tags)
                pos = static_cast<int>((std::min)(static_cast<size_t>(pos), charStart.size() - 1));
            sort(tags.begin(), tags.end(), greater<>());
            for (const auto& [pos, tag] : tags) text.insert(charStart[pos], tag);
        }
        return int32ToStr(counter) + "\n" + floatToTime(static_cast<double>(startTime) / 1e3, ',') + " --> " +
               floatToTime(static_cast<double>(endTime) / 1e3, ',') + "\n" + text + "\n\n";
    }

   private:
    uint8_t* m_buff;
    int m_size;
    MovDemuxer* m_demuxer;
    MovTrack* m_sc;
    int m_packetCnt;
    int64_t sttsPos;
    int64_t sttsCnt;
    // the next sample duration of the fragments
    size_t fragPos = 0;
    int64_t m_timeOffset;  // in the track's time scale
    bool m_wvtt;
    std::optional<WvttCueMerger> m_copy;  // set when WebVTT is kept in its own form (setCopy)
    uint64_t m_copySamples = 0;           // the samples renderChunk has gone through in that form
    std::string m_copyFile;               // the file its cues are read from
    bool m_copyRead = false;              // readCopyCues has run
    bool m_lateWarned = false;  // a subtitle past the pictures of its file of a join is left out (renderChunk)
    bool m_jointTold = false;   // where the next file of a join plays was told (MovDemuxer::addJoint)
    size_t m_brokenBoxes = 0;   // the broken boxes of a drawn WebVTT track (renderChunk)
    bool m_brokenCounted = false;
};

MovDemuxer::MovDemuxer(const BufferedReaderManager& readManager)
    : IOContextDemuxer(readManager), m_mdat_size(0), m_fileSize(0), m_timescale(0), fragment()
{
    m_moovFound = 0;
    m_moofFound = false;
    m_mdat_pos = 0;
    m_itunesStyle = 0;
    nextDataPos = 0;
    fileDuration = 0;
    m_isomBrand = 0;
    m_curChunk = 0;
    m_firstDemux = true;
    m_readerUsed = false;
    m_fileIterator = nullptr;
    m_firstHeaderSize = 0;
}

// A reader with nothing in flight and no end of file behind it. Both calls take the reader lock,
// and deleteReader leaves a reader alone until its outstanding request has been served, so this is
// safe while the muxer is running. Reader ids are never reused.
void MovDemuxer::takeFreshReader()
{
    if (m_readerUsed)
    {
        m_bufferedReader->deleteReader(m_readerID);
        m_readerID = m_bufferedReader->createReader(TS_FRAME_SIZE);
    }
    m_readerUsed = true;
}

// A seek on the reader that has been reading the file races with the read it may still have in flight: gotoByte
// clears the end of file, the late read lands afterwards and sets it again (measured in openFile below). The header
// walk then stopped there with "moov atom not found" on a file whose moov follows a long mdat, in two or three runs of
// ten. The seek is made on a reader with nothing in flight.
void MovDemuxer::seekOnFreshReader(const int64_t pos)
{
    takeFreshReader();
    if (!m_bufferedReader->openStream(m_readerID, m_fileName.c_str()))
        THROW(ERR_FILE_NOT_FOUND, "Can't open stream " << m_fileName)
    seekTo(pos);
}

void MovDemuxer::readClose()
{
    // Nothing used to free these. Every mp4 opened leaked its track contexts and the vectors
    // inside them, which a sanitizer put at about 13 KB for a single file. On the probe path the
    // process exits immediately afterwards so it never showed, but it leaked during a real mux
    // too, and once per file in a join.
    //
    // Cast back to what was allocated rather than deleting through Track*. Track has no virtual
    // destructor, so deleting through the base would be undefined and would leave the vectors
    // inside MovTrack untouched. Only readTrak fills this array and it only ever
    // puts MovTrack in it.
    for (int i = 0; i < num_tracks; ++i)
    {
        delete static_cast<MovTrack*>(tracks[i]);
        tracks[i] = nullptr;
    }
    num_tracks = 0;
}

void MovDemuxer::openFile(const std::string& streamName)
{
    m_fileName = streamName;
    m_moovFound = 0;
    // Every file of a join has its own movie header, and its own edit lists to be timed with it.
    m_timescale = 0;
    m_emptyEditUnits.clear();
    // And its own fragment defaults and media boxes: those of the file before it stayed in the lists, so a later file
    // could take its fragment defaults, or the size of a chunk, from the file before.
    m_trackExtends.clear();
    m_mdat_data.clear();
    m_moofFound = false;
    m_mdat_pos = 0;
    m_itunesStyle = 0;
    nextDataPos = 0;
    fileDuration = 0;
    m_isomBrand = 0;
    m_curChunk = 0;
    m_firstDemux = true;

    m_curPos = m_bufEnd = nullptr;
    m_processedBytes = 0;
    m_isEOF = false;

    // Free what the last file left behind BEFORE the count is cleared. The other order meant
    // readClose saw no tracks and released nothing, so reopening leaked the lot.
    readClose();

    // Every file of a join is read by a reader of its own. Reopening the stream on the reader that
    // had just finished the file before left that file's end of file behind, and the new one then
    // read as though it were already finished: the mdat was skipped only part way and the moov
    // atom after it was never reached. Whether that happened depended on where the read ahead had
    // got to, so the same command worked on one file and failed on another of a different length.
    takeFreshReader();

    if (!m_bufferedReader->openStream(m_readerID, streamName.c_str()))
        THROW(ERR_FILE_NOT_FOUND, "Can't open stream " << streamName)

    File tmpFile;
    tmpFile.open(streamName.c_str(), File::ofRead);
    tmpFile.size(&m_fileSize);
    tmpFile.close();

    m_processedBytes = 0;
    m_isEOF = false;
    m_firstTfdt.clear();
    m_firstCompositionOffset.clear();
    m_videoMediaTime.clear();
    m_countOnlySamples = 0;
    m_trackStartNs.clear();  // each file of a join starts its tracks on its own
    readHeaders();
    if (m_moofFound)
        fragmentStartDelays();
    longFirstSamples();
    pictureHoles();
    pictureLengths();
    aacWithoutConfig();
    if (m_mdat_pos && m_processedBytes != m_mdat_pos)
    {
        // Reading the header walked to the end of the file, because a moov atom usually sits
        // there, so this reader has a read of its own still in flight and is about to be told the
        // file is finished. Seeking it back races with that: gotoByte clears the end of file, the
        // late read lands afterwards and sets it again, and the pass that follows then stops after
        // a single block. Measured on the same file, both ways round:
        //
        //   the read finished first   gotoByte saw atQueue=0 eof=1, cleared it, 1494 frames
        //   the read was still going  gotoByte saw atQueue=1 eof=0, cleared nothing, 1207 frames
        //
        // A reader that has not been asked for anything yet has nothing in flight to come back.
        seekOnFreshReader(m_mdat_pos);
    }
    buildIndex();
    m_firstHeaderSize = m_processedBytes;
    // A moov after the mdat was read by the walk above and then stepped back over, so the demux never reaches it.
    // Left out of the count, it made a complete mux read as stopped early once the moov was over 1 % of the file
    // (#39). Only what the walk read is counted: a file whose walk ended at its first mdat may hold more media after
    // it that is never read, and the count has to keep saying so.
    if (!m_moofFound && m_headerWalkEnd > m_mdat_pos + m_mdat_size)
        m_firstHeaderSize += m_headerWalkEnd - (m_mdat_pos + m_mdat_size);
    // What follows both the media and the last box the walk read is never read, and it holds no media of this file:
    // buildIndex refuses a chunk that lies outside the mdat boxes, and the media is read up to the end of the last
    // chunk. Only boxes such as free, skip or uuid were counted (#43). The unused rest of a second mdat, a box after
    // it, a box whose size runs past the end of the file, an mdat no chunk uses and a moof without an mvex in the moov
    // were not, and a complete mux of such a file said it stopped before the source was finished: 98.0 percent read
    // with 2 % of free bytes after a second mdat, 95.0 percent with an unused mdat of 5 % after the moov, the output
    // the same byte for byte as that of the file without them.
    if (!m_moofFound && m_headerWalkEnd > 0)
    {
        const int64_t readEnd = (std::max)(m_headerWalkEnd, m_mdat_pos + m_mdat_size);
        if (readEnd < m_fileSize)
        {
            m_firstHeaderSize += m_fileSize - readEnd;
            warnUnreadBoxes(readEnd);
        }
    }
    applyWvttCopy();
}

// What differs between two WebVTT headers (vttC), in words: "the first line differs", "the styles and the notes
// differ". The header is its first line (WEBVTT and what follows it), the lines after it up to the first blank line,
// and blocks after blank lines, each a style (STYLE), a region (REGION), a note (NOTE) or another block. Empty where
// the two differ only in a byte order mark, in their line ends or in blank lines.
static std::string wvttHeaderDifference(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    struct Parts
    {
        std::string first;
        std::string lines;
        std::vector<std::string> blocks[4];  // styles, regions, notes, others
    };
    const auto parts = [](const std::vector<uint8_t>& header)
    {
        std::string text(header.begin(), header.end());
        if (text.compare(0, 3, "\xEF\xBB\xBF") == 0)
            text.erase(0, 3);
        Parts p;
        std::string block;
        bool inHeader = true;  // still in the first block: the first line and the lines after it
        size_t lineNo = 0;
        const auto close = [&p, &block]
        {
            if (block.empty())
                return;
            const auto starts = [&block](const std::string& word)
            {
                const size_t n = word.size();
                return block.compare(0, n, word) == 0 &&
                       (block.size() == n || block[n] == ' ' || block[n] == '\t' || block[n] == '\n');
            };
            p.blocks[starts("STYLE") ? 0 : starts("REGION") ? 1 : starts("NOTE") ? 2 : 3].push_back(block);
            block.clear();
        };
        for (size_t at = 0; at <= text.size();)
        {
            size_t end = text.find('\n', at);
            if (end == std::string::npos)
                end = text.size();
            std::string line = text.substr(at, end - at);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            at = end + 1;
            if (lineNo++ == 0)
                p.first = line;
            else if (line.empty())
            {
                inHeader = false;
                close();
            }
            else if (inHeader)
                p.lines += line + "\n";
            else
                block += (block.empty() ? "" : "\n") + line;
        }
        close();
        return p;
    };
    const Parts x = parts(a);
    const Parts y = parts(b);
    std::vector<std::string> differ;
    if (x.first != y.first)
        differ.emplace_back("the first line");
    if (x.lines != y.lines)
        differ.emplace_back("the lines after the first");
    static const char* const kinds[] = {"the styles", "the regions", "the notes", "the other blocks"};
    for (int k = 0; k < 4; ++k)
        if (x.blocks[k] != y.blocks[k])
            differ.emplace_back(kinds[k]);
    std::string out;
    for (size_t i = 0; i < differ.size(); ++i)
        out += (i == 0 ? "" : i + 1 == differ.size() ? " and " : ", ") + differ[i];
    if (out.empty())
        return out;
    return out + (differ.size() == 1 && differ[0] == "the first line" ? " differs" : " differ");
}

// As the read loop of simpleDemuxBlock sizes a chunk, before the file's end cuts it short
std::vector<std::pair<int64_t, int64_t>> MovDemuxer::chunkSpans(const int trackIndex) const
{
    std::vector<std::pair<int64_t, int64_t>> spans;
    for (size_t k = 0; k < chunks.size(); ++k)
    {
        if (chunks[k].second != trackIndex)
            continue;
        const int64_t offset = chunks[k].first;
        const int64_t next = k + 1 < chunks.size() ? chunks[k + 1].first : m_mdat_size;
        int64_t size =
            m_moofFound ? fragmentChunkSize(m_mdat_pos, offset, next, k + 1 == chunks.size()) : next - offset;
        if (!m_moofFound && k < m_chunkBytes.size() && m_chunkBytes[k] >= 0 && m_chunkBytes[k] < size)
            size = m_chunkBytes[k];
        const int64_t at = m_mdat_pos + offset;
        if (m_fileSize > 0)
            size = (std::min)(size, m_fileSize - at);
        if (size > 0)
            spans.emplace_back(at, size);
    }
    return spans;
}

std::string MovDemuxer::wvttCopyOverLimit(const int pid)
{
    std::vector<uint8_t> header;
    if (!wvttCopySource(pid, header))
        return {};
    auto* data = dynamic_cast<MovParsedSRTTrackData*>(tracks[pid - 1]->converter.get());
    return data->copyOverLimit(m_fileName, chunkSpans(pid - 1));
}

bool MovDemuxer::wvttCopySource(const int pid, std::vector<uint8_t>& header) const
{
    if (pid < 1 || pid > num_tracks || tracks[pid - 1] == nullptr)
        return false;
    const Track* st = tracks[pid - 1];
    const auto* data = dynamic_cast<const MovParsedSRTTrackData*>(st->converter.get());
    if (data == nullptr || !data->isWvtt())
        return false;
    // The boxes after the sample entry's fields: the vttC box holds the header as text
    header.clear();
    const uint8_t* p = st->codecPrivate.data();
    const uint8_t* end = p + st->codecPrivate.size();
    while (end - p >= 8)
    {
        const uint32_t len = static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | p[2] << 8 | p[3];
        if (len < 8 || len > static_cast<uint32_t>(end - p))
            break;
        if (p[4] == 'v' && p[5] == 't' && p[6] == 't' && p[7] == 'C')
        {
            header.assign(p + 8, p + len);
            break;
        }
        p += len;
    }
    while (!header.empty() && (header.back() == '\0' || header.back() == '\n' || header.back() == '\r'))
        header.pop_back();
    if (header.empty())
    {
        static constexpr char plain[] = "WEBVTT";
        header.assign(plain, plain + sizeof plain - 1);
    }
    return true;
}

void MovDemuxer::setWvttCopy(const int pid, const bool webm)
{
    m_wvttCopy[pid] = webm;
    applyWvttCopy();
}

void MovDemuxer::applyWvttCopy()
{
    for (const auto& [pid, webm] : m_wvttCopy)
    {
        std::vector<uint8_t> header;
        if (!wvttCopySource(pid, header))
            continue;
        auto* data = dynamic_cast<MovParsedSRTTrackData*>(tracks[pid - 1]->converter.get());
        if (data->isCopy())
            continue;
        data->setCopy(webm, pid, m_fileName);
        // WebM has no place for the header (D_WEBVTT has no CodecPrivate): its blocks after the WEBVTT line, its
        // styles and regions, were left out without a word
        if (webm)
        {
            const auto lineEnd = std::find(header.begin(), header.end(), '\n');
            const bool blocks = std::any_of(
                lineEnd, header.end(), [](const uint8_t c) { return c != ' ' && c != '\t' && c != '\r' && c != '\n'; });
            if (blocks && m_wvttWebmHeaderWarned.insert(pid).second)
                LTRACE(LT_WARN, 2,
                       "Warning: track " << pid << " of " << m_fileName
                                         << " has a WebVTT header beyond its first line (styles, regions or notes). "
                                            "WebM has no place for a header, so it is left out.");
            continue;
        }
        // The header is written once, from the first file of a join, as for a copied Matroska track
        if (const auto [first, isNew] = m_wvttHeaders.try_emplace(pid, header); !isNew && first->second != header)
            if (const std::string what = wvttHeaderDifference(first->second, header); !what.empty())
                LTRACE(LT_WARN, 2,
                       "Warning: track " << pid << " of " << m_fileName
                                         << " has another WebVTT header than the same track of the first file of the "
                                            "join: "
                                         << what << ". The first file's header is kept for the whole track.");
    }
}

// Every mdat at the top level of the file, as the position and size of its contents, read by the box headers alone.
std::vector<std::pair<int64_t, int64_t>> MovDemuxer::topLevelMdats() const
{
    std::vector<std::pair<int64_t, int64_t>> out;
    File f;
    if (!f.open(m_fileName.c_str(), File::ofRead))
        return out;
    int64_t pos = 0;
    while (pos + 8 <= m_fileSize)
    {
        uint8_t h[16];
        if (f.seek(pos, File::SeekMethod::smBegin) == -1 || f.read(h, 8) != 8)
            break;
        uint64_t size = static_cast<uint64_t>(h[0]) << 24 | static_cast<uint64_t>(h[1]) << 16 |
                        static_cast<uint64_t>(h[2]) << 8 | h[3];
        int header = 8;
        if (size == 1)
        {
            if (f.read(h + 8, 8) != 8)
                break;
            size = 0;
            for (int i = 8; i < 16; ++i) size = size << 8 | h[i];
            header = 16;
        }
        else if (size == 0)
            size = static_cast<uint64_t>(m_fileSize - pos);
        if (size < static_cast<uint64_t>(header))
            break;
        size = (std::min)(size, static_cast<uint64_t>(m_fileSize - pos));  // a box past the end ends there (#42)
        if (MKTAG(h[4], h[5], h[6], h[7]) == MKTAG('m', 'd', 'a', 't'))
            out.emplace_back(pos + header, static_cast<int64_t>(size) - header);
        pos += static_cast<int64_t>(size);
    }
    return out;
}

// The boxes from `from` on are not read. An mdat or a moof there holds no chunk the moov lists, but its bytes may be
// media all the same (an index that lost tracks, fragments without the mvex that would describe them), and a box that
// says it is longer than the rest of the file is a sign of a file cut off: a warning says so, once a file.
void MovDemuxer::warnUnreadBoxes(const int64_t from) const
{
    static std::set<std::pair<std::string, int64_t>> warned;  // a job opens a file more than once
    File f;
    if (!f.open(m_fileName.c_str(), File::ofRead))
        return;
    int64_t pos = 0;
    while (pos + 8 <= m_fileSize)
    {
        uint8_t h[16];
        if (f.seek(pos, File::SeekMethod::smBegin) == -1 || f.read(h, 8) != 8)
            return;
        uint64_t size = static_cast<uint64_t>(h[0]) << 24 | static_cast<uint64_t>(h[1]) << 16 |
                        static_cast<uint64_t>(h[2]) << 8 | h[3];
        const uint32_t type = MKTAG(h[4], h[5], h[6], h[7]);
        int header = 8;
        if (size == 1)
        {
            if (f.read(h + 8, 8) != 8)
                return;
            size = 0;
            for (int i = 8; i < 16; ++i) size = size << 8 | h[i];
            header = 16;
        }
        else if (size == 0)
            size = static_cast<uint64_t>(m_fileSize - pos);
        if (size < static_cast<uint64_t>(header))
            return;
        if (pos >= from && (type == MKTAG('m', 'o', 'o', 'f') ||
                            (type == MKTAG('m', 'd', 'a', 't') && size > static_cast<uint64_t>(header))))
        {
            if (!traceWarnings::silent && warned.emplace(m_fileName, pos).second)
                LTRACE(LT_WARN, 2,
                       "Warning: the MP4 box '" << std::string(reinterpret_cast<const char*>(h + 4), 4) << "' at byte "
                                                << pos << " holds no sample the moov lists; it is not read.");
            return;
        }
        if (size > static_cast<uint64_t>(m_fileSize - pos))
        {
            if (pos >= from && !traceWarnings::silent && warned.emplace(m_fileName, pos).second)
                LTRACE(LT_WARN, 2,
                       "Warning: the MP4 box '" << std::string(reinterpret_cast<const char*>(h + 4), 4) << "' at byte "
                                                << pos << " says it is " << size << " bytes long, "
                                                << size - static_cast<uint64_t>(m_fileSize - pos)
                                                << " more than the file holds; it holds no media and is not read.");
            return;
        }
        pos += static_cast<int64_t>(size);
    }
}

// The byte size of each chunk of a track by its own tables: stsc gives the samples of each chunk, stsz the size of
// each sample. -1 where they do not say: a track with one size for every sample (raw audio counts its samples in
// units that are not bytes), or tables that run out.
static std::vector<int64_t> ownChunkBytes(const MovTrack* st)
{
    std::vector<int64_t> bytes(st->chunkStarts.size(), -1);
    // Linear PCM whose one sample size is the bytes of a sample of every channel counts its samples in bytes after
    // all. Read up to the next chunk, bytes between two chunks went out as sound: 3 bytes after one chunk of 16-bit
    // stereo shifted every later sample by a byte and a half, with no word.
    const auto pcm = dynamic_cast<const MovParsedPCMTrackData*>(st->converter.get());
    const bool pcmBytes = pcm && st->oneSampleSize != 0 && st->oneSampleSize == pcm->bytesPerFrame();
    if ((st->oneSampleSize != 0 && !pcmBytes) || st->chunkRuns.empty())
        return bytes;
    size_t sample = 0;
    for (size_t e = 0; e < st->chunkRuns.size(); ++e)
    {
        const size_t first = st->chunkRuns[e].first;  // 1-based
        const size_t last =
            e + 1 < st->chunkRuns.size() ? st->chunkRuns[e + 1].first : st->chunkStarts.size() + 1;  // exclusive
        if (first == 0 || last < first)
            return bytes;
        for (size_t c = first; c < last && c <= bytes.size(); ++c)
        {
            const size_t n = st->chunkRuns[e].count;
            if (pcmBytes)
            {
                bytes[c - 1] = static_cast<int64_t>(n) * st->oneSampleSize;
                continue;
            }
            if (sample + n > st->sampleSizes.size())
                return bytes;
            int64_t sum = 0;
            for (size_t s = sample; s < sample + n; ++s) sum += st->sampleSizes[s];
            bytes[c - 1] = sum;
            sample += n;
        }
    }
    return bytes;
}

std::map<std::string, MovDemuxer::CutOff>& MovDemuxer::cutOffFiles()
{
    static std::map<std::string, CutOff> files;
    return files;
}

// The samples of each chunk of a track, by stsc, in one pass (empty where the table is missing or broken)
static std::vector<uint32_t> chunkSampleCounts(const MovTrack* st)
{
    std::vector<uint32_t> n(st->chunkStarts.size(), 0);
    for (size_t e = 0; e < st->chunkRuns.size(); ++e)
    {
        const size_t first = st->chunkRuns[e].first;                                                   // 1-based
        const size_t last = e + 1 < st->chunkRuns.size() ? st->chunkRuns[e + 1].first : n.size() + 1;  // exclusive
        if (first == 0 || last < first)
            break;  // a broken entry: the counts of the entries before it are kept, as ownChunkBytes keeps its own
        for (size_t c = first; c < last && c <= n.size(); ++c) n[c - 1] = st->chunkRuns[e].count;
    }
    return n;
}

// The samples of a chunk that begins at `pos` with `count` samples, the first of them sample `first` of the track,
// that the file holds whole; the byte the first missing one begins at goes to `missingFrom` (-1 where all are whole).
// Without the sizes of its samples nothing is known: -1.
static int64_t wholeSamplesOfChunk(const MovTrack* st, const uint64_t first, const uint32_t count, int64_t pos,
                                   const int64_t fileSize, int64_t& missingFrom)
{
    missingFrom = -1;
    for (uint32_t s = 0; s < count; ++s)
    {
        const int64_t size = st->oneSampleSize != 0               ? st->oneSampleSize
                             : first + s < st->sampleSizes.size() ? st->sampleSizes[first + s]
                                                                  : -1;
        if (size < 0)
            return -1;
        if (pos + size > fileSize)
        {
            missingFrom = pos;
            return s;
        }
        pos += size;
    }
    return count;
}

static void recordCutOff(const std::string& fileName, int64_t fileSize, const MovTrack* st, double from,
                         int64_t missingFrom, double joinStart, bool inJoin);

// From sample `sample` (from 0) on, which begins at byte `missingFrom`, a track lists data past the end of the file:
// the time of that sample, by stts
static void noteCutOff(const std::string& fileName, const int64_t fileSize, const MovTrack* st, uint64_t sample,
                       const int64_t missingFrom, const double joinStart, const bool inJoin)
{
    uint64_t time = 0;
    for (const auto& e : st->durationRuns)
    {
        const uint64_t n = (std::min)(sample, static_cast<uint64_t>(e.count));
        time += n * e.duration;
        sample -= n;
    }
    recordCutOff(fileName, fileSize, st, st->unitsPerSecond > 0 ? static_cast<double>(time) / st->unitsPerSecond : 0,
                 missingFrom, joinStart, inJoin);
}

// A track lists data past the end of the file from `from` s on, from byte `missingFrom` on: the job ends saying so,
// where it muxes that track. joinStart: where the file starts in a join, as --cut-end counts; inJoin: the file is
// read as a part of a join, as the mux reads it.
// ** A CUT FILE IS JUDGED BY WHAT THE JOB MUXES OF IT, WHERE IT MUXES IT. ** One record a file kept the earliest
// missing time of any track and the latest join start. So a whole track of a cut file, muxed without the cut one, was
// refused (the pictures of a file whose sound is stored after them); a join whose --cut-end ends before it reaches
// the cut file was refused, as the read of its listing recorded it at the start of no join; and a cut file read
// alone on one line and in a join on another was measured from the later place, so its missing end at the earlier
// one was muxed as successful.
static void recordCutOff(const std::string& fileName, const int64_t fileSize, const MovTrack* st, const double from,
                         const int64_t missingFrom, const double joinStart, const bool inJoin)
{
    auto& cut = MovDemuxer::cutOffFiles()[fileName];
    if (auto [it, added] = cut.tracks.emplace(st->streamPlace, from); !added && from < it->second)
        it->second = from;
    if (inJoin)
        cut.joinStarts.insert(joinStart);
    static std::set<std::string> warned;  // a job opens a file more than once
    if (!traceWarnings::silent && warned.insert(fileName).second)
        LTRACE(LT_WARN, 2,
               "Warning: " << fileName << " is cut off: track " << st->streamPlace << " lists data from byte "
                           << missingFrom << " on, and the file ends at byte " << fileSize
                           << ". What the file holds is read; the rest is missing.");
}

void MovDemuxer::buildIndex()
{
    m_curChunk = 0;
    chunks.clear();
    m_chunkBytes.clear();

    if (num_tracks == 1 && reinterpret_cast<MovTrack*>(tracks[0])->chunkStarts.empty())
    {
        chunks.emplace_back(0, 0);
    }
    else
    {
        std::map<std::pair<int64_t, int64_t>, int64_t> ownBytes;
        // A file may keep its media in more than one mdat, one for each track for instance (#388). Only the first was
        // known: a chunk in any other stopped the file with "Invalid chunk offset", and the walk does not even reach a
        // second mdat that follows a moov at the start. Every mdat at the top level is known now, a chunk has to lie
        // in one of them, and the media is read from the first mdat to the end of the last chunk; what lies between
        // the chunks (the header of the next mdat) is stepped over as before.
        const std::vector<std::pair<int64_t, int64_t>> mdats =
            m_moofFound ? std::vector<std::pair<int64_t, int64_t>>() : topLevelMdats();
        int64_t mediaEnd = m_mdat_pos + m_mdat_size;
        for (int i = 0; i < num_tracks; ++i)
        {
            const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
            const std::vector<int64_t> bytes = m_moofFound ? std::vector<int64_t>() : ownChunkBytes(st);
            const std::vector<uint32_t> counts = m_moofFound ? std::vector<uint32_t>() : chunkSampleCounts(st);
            uint64_t firstSample = 0;  // of chunk k
            bool cutNoted = false;     // the first chunk past the end has the earliest sample; one note a track
            for (size_t k = 0; k < st->chunkStarts.size(); firstSample += k < counts.size() ? counts[k] : 0, ++k)
            {
                const int64_t j = st->chunkStarts[k];
                // ** A FILE CUT OFF INSIDE ITS MDAT. ** An mdat that runs past the end of the file is read up to the
                // end, so a chunk at or after the end, or one whose samples run past it, counted as inside it, and a
                // download cut off in the middle was muxed with half its pictures and "Mux successful complete"
                // (#64): all the samples of a short file can lie in one chunk. A chunk that begins at the end or
                // later holds nothing; a chunk whose samples run past the end is read as far as the file goes. Both
                // end the job saying the file is cut off, from the first sample that is missing.
                if (!m_moofFound && m_fileSize > 0 && j >= m_fileSize)
                {
                    if (!cutNoted)
                        noteCutOff(m_fileName, m_fileSize, st, firstSample, j, static_cast<double>(m_partStartNs) / 1e9,
                                   m_fileIterator != nullptr);
                    cutNoted = true;
                    continue;
                }
                if (!m_moofFound && m_fileSize > 0 && !cutNoted && k < counts.size())
                {
                    // the bytes of its samples: from the sample table (ownChunkBytes), or one size times their number
                    // where one sample is one frame of a codec read frame by frame (AC-3, E-AC-3, the mp4a sound,
                    // MovParsedAudioTrackData), as CBR AC-3 can be written. QuickTime sound descriptions count other
                    // units (IMA4, MP3 in a MOV: a size of 1, or the bytes of a packet of many samples), and a whole
                    // file of that kind was taken for one cut off.
                    const bool frames = dynamic_cast<const MovParsedAudioTrackData*>(st->converter.get()) != nullptr;
                    const int64_t own = k < bytes.size() && bytes[k] >= 0 ? bytes[k]
                                        : frames && st->oneSampleSize > 1
                                            ? static_cast<int64_t>(counts[k]) * st->oneSampleSize
                                            : -1;
                    int64_t missingFrom = -1;
                    if (own > 0 && j + own > m_fileSize)
                        if (const int64_t whole =
                                wholeSamplesOfChunk(st, firstSample, counts[k], j, m_fileSize, missingFrom);
                            whole >= 0 && missingFrom >= 0)
                        {
                            noteCutOff(m_fileName, m_fileSize, st, firstSample + static_cast<uint64_t>(whole),
                                       missingFrom, static_cast<double>(m_partStartNs) / 1e9,
                                       m_fileIterator != nullptr);
                            cutNoted = true;
                        }
                }
                if (!m_moofFound && (j < m_mdat_pos || j > m_mdat_pos + m_mdat_size))
                {
                    const auto in = std::find_if(mdats.begin(), mdats.end(), [j](const auto& m)
                                                 { return j >= m.first && j <= m.first + m.second; });
                    if (in == mdats.end())
                    {
                        // (A chunk past the end of the file was taken above: it was refused whole with "Invalid
                        // chunk offset", just after the warning that its mdat is read up to the end of the file.)
                        THROW(ERR_MOV_PARSE, "Invalid chunk offset " << j)
                    }
                    // where its own samples end, or its mdat where its tables do not say (-1: all samples one size)
                    const int64_t own = k < bytes.size() && bytes[k] >= 0 ? bytes[k] : in->second;
                    mediaEnd = (std::max)(mediaEnd, (std::min)(in->first + in->second, j + own));
                }
                chunks.emplace_back(j - m_mdat_pos, i);
                if (k < bytes.size())
                    ownBytes[chunks.back()] = bytes[k];
            }
        }
        if (!m_moofFound)
            m_mdat_size = mediaEnd - m_mdat_pos;
        sort(chunks.begin(), chunks.end());
        for (const auto& c : chunks)
        {
            const auto it = ownBytes.find(c);
            m_chunkBytes.push_back(it == ownBytes.end() ? -1 : it->second);
        }
    }
}

int MovDemuxer::simpleDemuxBlock(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize)
{
    for (int acceptedPID : acceptedPIDs) demuxedData[acceptedPID];
    discardSize = m_firstHeaderSize;
    m_firstHeaderSize = 0;
    if (m_firstDemux)
    {
        m_firstDemux = false;
        if (m_holeFound)
        {
            findHoles(&acceptedPIDs);  // the sound that is muxed is known now
            pictureLengths();          // a long hole may be closed without it
        }
        if (m_moofFound)
            fragmentHoles();
        const int64_t beforeHeadersPos = m_processedBytes;
        if (m_mdat_pos == 0)
        {
            readHeaders();
            if (m_lastReadRez == BufferedReader::DATA_EOF)
                return m_lastReadRez;
            buildIndex();
            if (m_mdat_pos && m_processedBytes != m_mdat_pos)
                seekOnFreshReader(m_mdat_pos);
        }
        discardSize += m_mdat_pos - beforeHeadersPos;
        if (!chunks.empty())
        {
            discardSize += chunks[m_curChunk].first;
            skipAhead(chunks[m_curChunk].first);
        }
    }
    const int64_t startPos = m_processedBytes;
    while (m_processedBytes - startPos < m_fileBlockSize && m_curChunk < chunks.size())
    {
        const int64_t offset = chunks[m_curChunk].first;
        // The last chunk ends the file, fragmented or not: openFile's walk has already read every moof of a fragmented
        // file. Going back into readHeaders after it, as was done for fragmented files, read the boxes after the last
        // mdat (an mfra) a second time, rebuilt the index and took the whole file off the count, and at the end of the
        // file it returned end of stream from above the code that asks the file list for the next name.
        const int64_t next = m_curChunk < chunks.size() - 1 ? chunks[m_curChunk + 1].first : m_mdat_size;
        auto chunkSize = static_cast<int>(
            m_moofFound ? fragmentChunkSize(m_mdat_pos, offset, next, m_curChunk + 1 == chunks.size()) : next - offset);
        // A chunk ends where its own samples end when its track's tables say so and that comes first. The distance to
        // the next chunk of any track alone took in the data of a track whose tables were lost (a damaged box before
        // them), and the AAC reader then stopped the job with "Out of index". The bytes up to the next chunk are
        // skipped below.
        const int trackId = static_cast<int>(chunks[m_curChunk].second);
        if (!m_moofFound && m_curChunk < m_chunkBytes.size() && m_chunkBytes[m_curChunk] >= 0 &&
            m_chunkBytes[m_curChunk] < chunkSize)
        {
            const auto sc = reinterpret_cast<MovTrack*>(tracks[trackId]);
            static std::set<std::pair<std::string, int>> told;  // the file is opened more than once in a job
            if (m_curChunk + 1 < chunks.size() && dynamic_cast<MovParsedPCMTrackData*>(sc->converter.get()) &&
                !traceWarnings::silent && told.emplace(m_fileName, trackId).second)
                LTRACE(LT_WARN, 2,
                       "Warning: audio track #" << sc->streamPlace << " of the MP4 file has "
                                                << chunkSize - m_chunkBytes[m_curChunk]
                                                << " bytes after the samples of a chunk; they are left out.");
            chunkSize = static_cast<int>(m_chunkBytes[m_curChunk]);
        }
        // the place of the chunk among those of its track, for a track with a lost fragment (fragmentRun)
        size_t chunkOfTrack = 0;
        if (m_moofFound && !reinterpret_cast<MovTrack*>(tracks[trackId])->fragHoles.empty())
            chunkOfTrack = m_runsHanded[trackId + 1]++;
        auto filterItr = m_pidFilters.find(trackId + 1);
        if (filterItr == m_pidFilters.end() && acceptedPIDs.find(trackId + 1) == acceptedPIDs.end())
        {
            discardSize += chunkSize;
            skipAhead(chunkSize);
        }
        else if (chunkSize)
        {
            MemoryBlock& vect = demuxedData[trackId + 1];
            const auto st = reinterpret_cast<MovTrack*>(tracks[trackId]);
            const size_t oldSize = vect.size();
            if (st->converter)
            {
                if (static_cast<size_t>(chunkSize) > m_tmpChunkBuffer.size())
                    m_tmpChunkBuffer.resize(chunkSize);
                const unsigned readed = readInto(m_tmpChunkBuffer.data(), chunkSize);
                if (readed == 0)
                    break;
                // Parse what arrived, not what was asked for. readInto fills what it can and
                // returns the count, and the branches below all check it. This one did not, so a
                // chunk that ran past the end of the data was parsed together with whatever the
                // shared buffer still held from the chunk before it, and those bytes were read as
                // NAL lengths.
                const auto usable = static_cast<int>(readed);
                m_deliveredPacket.payloadSize =
                    static_cast<int32_t>(st->converter->newBufferSize(m_tmpChunkBuffer.data(), usable));
                if (m_deliveredPacket.payloadSize)
                {
                    if (filterItr != m_pidFilters.end())
                    {
                        m_filterBuffer.resize(m_deliveredPacket.payloadSize);
                        m_deliveredPacket.payload = m_filterBuffer.data();
                        st->converter->extractData(&m_deliveredPacket, m_tmpChunkBuffer.data(), usable);
                        const int demuxed =
                            filterItr->second->demuxPacket(demuxedData, acceptedPIDs, m_deliveredPacket);
                        discardSize +=
                            static_cast<int64_t>(chunkSize) - demuxed + filterItr->second->takeReframedBytes();
                    }
                    else
                    {
                        if (!st->fragHoles.empty())
                            fragmentRun(trackId, chunkOfTrack);
                        const bool holes = m_holeMarks.find(trackId + 1) != m_holeMarks.end();
                        if (holes)
                            holeRun(trackId);
                        discardSize += static_cast<int64_t>(chunkSize) - m_deliveredPacket.payloadSize;
                        vect.grow(m_deliveredPacket.payloadSize);
                        m_deliveredPacket.payload = vect.data() + oldSize;
                        st->converter->extractData(&m_deliveredPacket, m_tmpChunkBuffer.data(), usable);
                        if (!st->fragHoles.empty() || holes)
                            m_handedBytes[trackId + 1] += m_deliveredPacket.payloadSize;
                    }
                }
                else
                {
                    discardSize += chunkSize;
                }
            }
            else
            {
                if (filterItr != m_pidFilters.end())
                {
                    m_filterBuffer.resize(chunkSize);
                    const int readed = static_cast<int>(readInto(m_filterBuffer.data(), chunkSize));
                    if (readed < chunkSize)
                        m_filterBuffer.grow(readed - chunkSize);
                    if (readed == 0)
                        break;
                    m_deliveredPacket.payload = m_filterBuffer.data();
                    m_deliveredPacket.payloadSize = static_cast<int>(m_filterBuffer.size());
                    const int demuxed = filterItr->second->demuxPacket(demuxedData, acceptedPIDs, m_deliveredPacket);
                    discardSize += static_cast<int64_t>(chunkSize) - demuxed + filterItr->second->takeReframedBytes();
                }
                else
                {
                    vect.grow(chunkSize);
                    const int readed = static_cast<int>(readInto(vect.data() + oldSize, chunkSize));
                    if (readed < chunkSize)
                    {
                        vect.grow(readed - chunkSize);
                    }
                    if (readed == 0)
                        break;
                }
            }
        }
        // In a fragmented file the bytes up to the next chunk are the moof and mdat headers of the next fragment. They
        // were stepped over without being counted, which is what kept a file of many small fragments below 99 % (#39).
        if (m_curChunk < chunks.size() - 1 && next - offset > chunkSize)
        {
            discardSize += next - offset - chunkSize;
            skipAhead(next - offset - chunkSize);
        }
        // After the last chunk the mdat may still hold bytes no sample uses, which a writer can leave there. They are
        // never read, and left out of the count they made a complete mux read as stopped early once they were over
        // 1 % of the file.
        else if (!m_moofFound && m_curChunk == chunks.size() - 1 && next - offset > chunkSize)
            discardSize += next - offset - chunkSize;
        m_curChunk++;
        // What follows the last chunk of a fragmented file (an mfra) holds no media when the walk read every box up to
        // the end of the file, so it counts as read. A walk that stopped short leaves it out.
        if (m_curChunk == chunks.size() && m_moofFound && m_headerWalkEnd >= m_fileSize &&
            m_processedBytes < m_fileSize)
            discardSize += m_fileSize - m_processedBytes;
    }

    if (m_processedBytes > startPos)
        return 0;
    // (not after a read the system refused: the job ends with an error, as in BufferedReader::thread_main)
    auto* reader = dynamic_cast<BufferedReader*>(m_bufferedReader);
    if (m_fileIterator && (reader == nullptr || !reader->readFailed(m_readerID)))
    {
        const std::string nextName = m_fileIterator->getNextName();
        if (!nextName.empty())
        {
            m_soundParts.push_back(
                {std::move(m_soundPauses), std::move(m_pictureHoles), m_pictureStartNs, partStartNs()});
            accountJoinPart();
            ++m_joinPart;
            openFile(nextName);
            dropJoinPriming();
            return 0;
        }
    }

    // what a filter still holds (the last pictures of a made Dolby Vision layer), once
    if (!m_filtersFlushed)
    {
        m_filtersFlushed = true;
        for (const auto& [filterPid, filter] : m_pidFilters)
        {
            filter->flush(demuxedData, acceptedPIDs);
            discardSize += filter->takeReframedBytes();
        }
    }
    m_lastReadRez = BufferedReader::DATA_EOF;
    return m_lastReadRez;
}

// The samples of a track. A track whose samples all have one size (AC-3, for instance) has no table of their sizes,
// and its samples are counted from its table of times.
static int64_t sampleCount(const MovTrack* st)
{
    if (!st->sampleSizes.empty())
        return static_cast<int64_t>(st->sampleSizes.size());
    int64_t n = 0;
    for (const auto& e : st->durationRuns) n += e.count;
    return n;
}

static int64_t usualDuration(const MovTrack* st);

// How long the samples of the time table (stts) last, in ticks; of a damaged table no more than a quarter of what 64
// bits hold, so that the callers may add to it
static int64_t lengthOfTable(const MovTrack* st)
{
    constexpr uint64_t most = INT64_MAX / 4;
    uint64_t ticks = 0;
    for (const auto& e : st->durationRuns)
    {
        const uint64_t duration = e.duration;
        if (duration > 0 && e.count > (most - ticks) / duration)
            return static_cast<int64_t>(most);
        ticks += e.count * duration;
    }
    return static_cast<int64_t>(ticks);
}

// Opus whose packets the framed reader hands on (Opus from MP4 has no reader of its own that counts frames)
static MovParsedFramedTrackData* joinOpus(const MovTrack* st)
{
    return st->isOpus ? dynamic_cast<MovParsedFramedTrackData*>(st->converter.get()) : nullptr;
}

// The samples after the end of a track's edit, which only fill its last frame (the padding of Opus and Vorbis)
static int64_t endPaddingTicks(const MovTrack* st)
{
    if (st->editDuration <= 0)
        return 0;
    int64_t media = 0;
    media += lengthOfTable(st);
    for (const int64_t d : st->fragDur) media += d;
    return (std::max)(media - st->editMediaTime - st->editDuration, int64_t{0});
}

// The pre-skip of an Opus track, the encoder's start-up samples, from its dOps (big endian, 48 kHz)
static int64_t opusPreSkip(const MovTrack* st)
{
    if (st->codecPrivate.size() < 4)
        return 0;
    const uint8_t* p = st->codecPrivate.data();
    return static_cast<int64_t>(p[2]) << 8 | p[3];
}

// Where a track of the open file starts against the first picture of its first video track, as the reader hands
// its samples on: its start on the file's timeline (m_trackStartNs), less what its edit list skips (the priming, and
// in a cut file the sound before the cut), plus the pictures before the cut that the video keeps (m_videoLeadNs).
// For the first file of a join this is what METADemuxer::addStream moves the track by.
int64_t MovDemuxer::soundOffsetNs(const int index) const
{
    const auto st = reinterpret_cast<const MovTrack*>(tracks[index]);
    return trackStartFromVideoNs(index + 1) - ticksToNs(st->editMediaTime, st->unitsPerSecond) + m_videoLeadNs;
}

bool MovDemuxer::hasSound() const
{
    for (int i = 0; i < num_tracks; ++i)
        if (tracks[i]->kind == IOContextTrackType::AUDIO)
            return true;
    return false;
}

int64_t MovDemuxer::videoLengthNs() const
{
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<const MovTrack*>(tracks[i]);
        if (st->kind != IOContextTrackType::VIDEO)
            continue;
        const int64_t usual = usualDuration(st);
        if (usual > 0 && st->unitsPerSecond > 0)
            return ticksToNs(sampleCount(st) * usual, st->unitsPerSecond);
        break;
    }
    return -1;
}

// How long the open file's pictures last as the video reader times them, one usual picture length each; for a file
// without video, how long the content of the audio track audioIndex lasts
int64_t MovDemuxer::partVideoNs(const int audioIndex) const
{
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<const MovTrack*>(tracks[i]);
        if (st->kind != IOContextTrackType::VIDEO)
            continue;
        const int64_t usual = usualDuration(st);
        if (usual > 0 && st->unitsPerSecond > 0)
            return ticksToNs(sampleCount(st) * usual, st->unitsPerSecond);
        break;
    }
    // (a pause in the times of its samples is no sound: its reader counts its frames, and the next file follows them)
    const auto st = reinterpret_cast<const MovTrack*>(tracks[audioIndex]);
    const int64_t frames = sampleCount(st) * usualDuration(st) - st->editMediaTime;
    return ticksToNs(st->editDuration > 0 ? (std::min)(st->editDuration, frames) : frames, st->unitsPerSecond);
}

// How long the open file lasts in a join of sound alone: the longest of its sound tracks
int64_t MovDemuxer::partSoundNs() const
{
    int64_t soundNs = 0;
    for (int i = 0; i < num_tracks; ++i)
        if (tracks[i]->kind == IOContextTrackType::AUDIO)
            soundNs = (std::max)(soundNs, partVideoNs(i));
    return soundNs;
}

// How long the open file lasts in a join of text alone: to where its longest text track ends on the file's timeline,
// its start (an empty edit, a first tfdt) and then what its edit plays, or its samples after what the edit skips; no
// later than LATEST_SUBTITLE_MS
int64_t MovDemuxer::partTextNs() const
{
    constexpr int64_t latestNs = LATEST_SUBTITLE_MS * 1000000;
    int64_t textNs = 0;
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<const MovTrack*>(tracks[i]);
        if (st->kind != IOContextTrackType::SUBTITLE || st->unitsPerSecond <= 0)
            continue;
        // the samples, in the track's time scale, no more than 2^62 units (a damaged table cannot run over 64 bits)
        static constexpr uint64_t far = uint64_t{1} << 62;
        uint64_t media = 0;
        const auto add = [&media](const int64_t count, const int64_t duration)
        {
            if (count > 0 && duration > 0)
                media += static_cast<uint64_t>(duration) > far / static_cast<uint64_t>(count)
                             ? far
                             : static_cast<uint64_t>(count) * static_cast<uint64_t>(duration);
            media = (std::min)(media, far);
        };
        if (st->durationRuns.empty() && !st->fragDts.empty() && st->fragDur.size() == st->fragDts.size())
        {
            // timed by the fragments: from the first decode time to the end of the last sample
            const uint64_t span =
                static_cast<uint64_t>(st->fragDts.back()) - static_cast<uint64_t>(st->fragDts.front());
            add(1, span < far ? static_cast<int64_t>(span) : 0);
            add(1, st->fragDur.back());
        }
        else
        {
            for (const auto& e : st->durationRuns) add(e.count, e.duration);
            for (const int64_t d : st->fragDur) add(1, d);
        }
        const int64_t played = st->editDuration > 0
                                   ? st->editDuration
                                   : static_cast<int64_t>(media) - (std::max)(st->editMediaTime, int64_t{0});
        if (played <= 0)
            continue;
        const auto start = m_trackStartNs.find(i + 1);
        const int64_t startNs = start != m_trackStartNs.end() ? (std::max)(start->second, int64_t{0}) : 0;
        const int64_t playedNs = (std::min)(ticksToMs(played, st->unitsPerSecond), LATEST_SUBTITLE_MS) * 1000000;
        textNs = (std::max)(textNs, (std::min)(startNs, latestNs) + playedNs);
    }
    return (std::min)(textNs, latestNs);
}

int64_t MovDemuxer::nextJoinStartNs() const
{
    const auto next = static_cast<size_t>(m_joinPart) + 1;
    if (!m_joinStartsNs.empty())
        return next < m_joinStartsNs.size() ? m_joinStartsNs[next] : -1;
    // the next file starts where the pictures of the open one end, where its sound ends in a file without video, or
    // where its text ends in a file of text alone (accountJoinPart)
    const auto* list = dynamic_cast<const FileListIterator*>(m_fileIterator);
    if (list == nullptr || next >= list->getFiles().size())
        return -1;
    if (const int64_t videoNs = videoLengthNs(); videoNs > 0)
        return m_partStartNs + videoNs;
    if (const int64_t soundNs = partSoundNs(); soundNs > 0)
        return m_partStartNs + soundNs;
    const int64_t textNs = partTextNs();
    return textNs > 0 ? m_partStartNs + textNs : -1;
}

MovDemuxer::JoinEnd MovDemuxer::nextJoinBy() const
{
    if (!m_joinStartsNs.empty())
        return JoinEnd::PlacedPictures;
    if (videoLengthNs() > 0)
        return JoinEnd::Pictures;
    return partSoundNs() > 0 ? JoinEnd::Sound : JoinEnd::Text;
}

// The audio tracks of the part of a join that has just been read: the frames handed on so far, and where the
// pictures of the parts so far end, on the clock of the join's first picture. Each sample of these tracks is one
// frame (AAC, AC-3, E-AC-3, MPEG audio, DTS, Opus).
void MovDemuxer::accountJoinPart()
{
    if (const int64_t videoNs = videoLengthNs(); videoNs > 0)
    {
        m_joinStartNs += videoNs;
        m_partStartNs += videoNs;
    }
    else if (const int64_t soundNs = partSoundNs(); soundNs > 0)
        m_partStartNs += soundNs;
    // ** A FILE OF TEXT ALONE THAT NO VIDEO FILE PLACES ** (no video in the job, or a video join of another number of
    // files: setJoinStarts) ends where its text does. Every later file started at 0 again, its subtitles among those
    // of the files before, the times going back in the output.
    else if (m_joinStartsNs.empty())
        m_partStartNs = (std::min)(m_partStartNs + partTextNs(), LATEST_SUBTITLE_MS * 1000000);
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        const auto* audio = dynamic_cast<MovParsedAudioTrackData*>(st->converter.get());
        const int64_t frameLen = audio || joinOpus(st) ? usualDuration(st) : 0;
        if (frameLen <= 0 || st->unitsPerSecond == 0)
            continue;
        JoinAudio& j = m_joinAudio[i + 1];
        j.padNs = joinOpus(st) ? ticksToNs(endPaddingTicks(st), st->unitsPerSecond) : 0;
        if (m_joinPart == 0)
        {
            j.timeScale = st->unitsPerSecond;
            j.frameLen = frameLen;
            j.firstOffsetNs = soundOffsetNs(i);
        }
        else if (j.timeScale != st->unitsPerSecond || j.frameLen != frameLen)
        {
            j.timeScale = 0;  // a part with another sample rate or frame length: not kept in step
            continue;
        }
        j.frames += sampleCount(st) - j.dropped;
        j.videoEndNs += partVideoNs(i);
    }
}

// ** A LATER FILE OF A JOIN. ** The sound of a join runs on from file to file, frame after frame, and the pictures
// of each file follow those of the file before. Each file's sound begins with the encoder's priming, which its edit
// list starts after, and ends with the rest of its last frame; a cut file's sound begins with the sound before the
// cut as well, and its video keeps the pictures before the cut. The frames of each later file were left out as far
// as its edit list starts, the pre-roll the video keeps with them, so the sound of each later part of a join of cut
// files came 496 ms earlier than the one before; a fragmented file, or one without edit lists, starts its
// tracks with a long first sample or with the first composition offset, which were not counted, and the sound fell
// 37 ms further behind at every joint. As many whole frames are left out at the start of each later file
// as bring its sound nearest to where the file plays it against its own first picture, placed where the pictures
// of the files before end. The sound then stays within half a frame of the picture however many files are joined;
// to the sample it cannot be without decoding the sound. A file whose sound ends before its picture leaves a gap
// that frames cannot fill. Its sound came early, and that of every file after it by as much more: the sound of the
// next file now starts where its picture puts it, after a gap in the track's times (takeTimeGaps), which a transport
// stream and a Matroska file carry as they are.
//
// Opus was left out of this: the sound of a later file followed on from the file before, and where it starts half a
// second after its picture it came half a second early. Its reader leaves the padding at the end of a file and the
// pre-skip of the next out itself, the last packet of the file before at a joint where they come to half a packet
// with what is left of them from the joints before (OpusStreamReader::readPacket). Where the next file's first packet
// plays is reckoned as the reader does it, and a gap, or packets left out at its start, put it where its picture is
// within half a packet, as for the other codecs. With a gap the reader gives back the packets it left out before.
void MovDemuxer::dropJoinPriming()
{
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        auto* audio = dynamic_cast<MovParsedAudioTrackData*>(st->converter.get());
        auto* opus = joinOpus(st);
        const int64_t frameLen = audio || opus ? usualDuration(st) : 0;
        if (frameLen <= 0 || st->unitsPerSecond == 0)
            continue;
        const auto j = m_joinAudio.find(i + 1);
        const int64_t frames = sampleCount(st);
        int64_t drop = opus ? 0 : st->editMediaTime / frameLen;  // the priming, whole frames
        if (j != m_joinAudio.end() && j->second.timeScale == st->unitsPerSecond && j->second.frameLen == frameLen)
        {
            // where the next frame of the join plays, and where this file's first frame should; readerNs is where it
            // comes on the clock of the track's reader, the frames handed on and the gaps put in so far
            const int64_t readerNs = ticksToNs(j->second.frames * frameLen, st->unitsPerSecond) + j->second.gapNs;
            const int64_t soundNs = j->second.firstOffsetNs + readerNs;
            const int64_t dueNs = j->second.videoEndNs + soundOffsetNs(i);
            const int64_t frameNs = ticksToNs(frameLen, st->unitsPerSecond);
            // Opus: what is not sound at the joint, the padding of the file before and the pre-skip of this one, in
            // samples as its reader counts them; whether the reader leaves the last packet of the file before out
            // for them, with what is left from the joints before (without a gap) or alone (with one)
            int64_t notSound = 0, leftOutNs = 0, gapLeftOutNs = 0;
            const int64_t packetSamples = frameLen * 48000 / st->unitsPerSecond;
            if (opus)
            {
                notSound = (j->second.padNs * 48000 + 500000000) / 1000000000 + opusPreSkip(st);
                const bool leftOut = (j->second.opusExcess + notSound) * 2 >= packetSamples;
                leftOutNs = j->second.opusLeftOutNs + (leftOut ? frameNs : 0);
                gapLeftOutNs = notSound * 2 >= packetSamples ? frameNs : 0;
            }
            const int64_t lateNs = soundNs - leftOutNs - dueNs;
            drop = lateNs >= 0 && frameNs > 0 ? (lateNs + frameNs / 2) / frameNs : 0;
            if (opus)
            {
                j->second.opusExcess += notSound;
                if (j->second.opusExcess * 2 >= packetSamples)
                    j->second.opusExcess -= packetSamples;
                j->second.opusLeftOutNs = leftOutNs;
            }
            if (lateNs < -frameNs / 2)
            {
                const int64_t gapNs = dueNs - soundNs + gapLeftOutNs;
                m_timeGaps[i + 1].emplace_back(readerNs, gapNs);
                j->second.gapNs += gapNs;
                if (opus)
                {
                    j->second.opusExcess = notSound - (gapLeftOutNs > 0 ? packetSamples : 0);
                    j->second.opusLeftOutNs = gapLeftOutNs;
                }
                LTRACE(LT_INFO, 2,
                       "Part " << m_joinPart << " of the join has less sound than picture on track " << i + 1
                               << ": the sound of part " << m_joinPart + 1 << " starts after a gap of "
                               << (-lateNs + 500000) / 1000000 << " ms, with its picture.");
            }
        }
        drop = (std::min)(drop, frames);
        if (j != m_joinAudio.end())
            j->second.dropped = static_cast<int>(drop);
        if (drop <= 0)
            continue;
        if (opus)
            opus->setDropFrames(static_cast<int>(drop));
        else
            audio->setDropFrames(static_cast<int>(drop));
        LTRACE(LT_INFO, 2,
               "Part " << m_joinPart + 1 << " of the join, track " << i + 1 << ": its first " << drop
                       << " audio frame(s) are left out at the joint, to keep the sound with the picture.");
    }
}

std::vector<int64_t> MovDemuxer::takeJoints(const int pid)
{
    std::vector<int64_t> joints;
    if (const auto it = m_joints.find(pid); it != m_joints.end())
        joints.swap(it->second);
    return joints;
}

std::vector<int64_t> MovDemuxer::takeTouchingCues(const int pid)
{
    std::vector<int64_t> cues;
    if (const auto it = m_touchingCues.find(pid); it != m_touchingCues.end())
        cues.swap(it->second);
    return cues;
}

std::vector<std::pair<int64_t, int64_t>> MovDemuxer::takeNextCueStarts(const int pid)
{
    std::vector<std::pair<int64_t, int64_t>> cues;
    if (const auto it = m_nextCueStarts.find(pid); it != m_nextCueStarts.end())
        cues.swap(it->second);
    return cues;
}

std::vector<AbstractDemuxer::TimeJump> MovDemuxer::takeTimeJumps(const int pid)
{
    const auto it = m_lossJumps.find(pid);
    if (it == m_lossJumps.end())
        return {};
    std::vector<TimeJump> jumps;
    jumps.swap(it->second);
    return jumps;
}

std::vector<std::pair<int64_t, int64_t>> MovDemuxer::takeTimeGaps(const int pid)
{
    const auto it = m_timeGaps.find(pid);
    if (it == m_timeGaps.end())
        return {};
    std::vector<std::pair<int64_t, int64_t>> gaps;
    gaps.swap(it->second);
    return gaps;
}

void MovDemuxer::getTrackList(std::map<int32_t, TrackInfo>& trackList)
{
    for (int i = 0; i < num_tracks; i++)
    {
        const auto mst = reinterpret_cast<MovTrack*>(tracks[i]);
        if (mst->trackId &&
            std::find(m_chapterTrackIds.begin(), m_chapterTrackIds.end(), mst->trackId) != m_chapterTrackIds.end())
            continue;  // chapter titles (tref chap), read as chapters
        if (tracks[i]->kind != IOContextTrackType::CONTROL)
        {
            trackList.insert(
                std::make_pair(i + 1, TrackInfo(tracks[i]->kind == IOContextTrackType::SUBTITLE
                                                    ? TRACKTYPE_SRT
                                                    : reinterpret_cast<MovTrack*>(tracks[i])->containerDataType,
                                                tracks[i]->language.c_str(), 0)));
            if (const auto delay = m_codecDelayNs.find(i + 1); delay != m_codecDelayNs.end() && delay->second > 0)
                trackList[i + 1].m_srcParams["srccodecdelay"] = std::to_string(delay->second);
            if (dynamic_cast<MovParsedAV1TrackData*>(mst->converter.get()))
                trackList[i + 1].m_av1Declared = true;
            if (tracks[i]->kind == IOContextTrackType::AUDIO && m_videoLeadNs > 0)
                trackList[i + 1].m_srcParams["srcvideolead"] = std::to_string(m_videoLeadNs);
            // Where the track starts against the first video track (the listing's Stream delay), for the mux
            // (METADemuxer::addStream). A text track's times are moved by its reader (MovParsedSRTTrackData).
            if (tracks[i]->kind == IOContextTrackType::AUDIO || tracks[i]->kind == IOContextTrackType::VIDEO)
                if (const int64_t start = trackStartFromVideoNs(i + 1); start != 0)
                    trackList[i + 1].m_srcParams["srcstartdelay"] = std::to_string(start);
            // The start of a sound track is measured where the file has video: a demux then names the sound file with
            // its delay, 0 as well (#259)
            // (a track without a start of its own in the file starts at 0: trackStartFromVideoNs)
            if (tracks[i]->kind == IOContextTrackType::AUDIO)
                for (int k = 0; k < num_tracks; k++)
                    if (tracks[k]->kind == IOContextTrackType::VIDEO)
                    {
                        trackList[i + 1].m_srcParams["srcstartknown"] = "1";
                        break;
                    }
            // The samples after the end of the edit list, which only fill the last frame of an Opus, Vorbis or AAC
            // track (srcendpadding, as a Matroska source's DiscardPadding gives them). They were not passed on, and a
            // Matroska output played them: 648 samples of Opus, 256 of Vorbis, 512 of AAC, and a join of Opus files
            // from MP4 played each file's. For AAC only where they lie within the last frame, as an edit list that
            // ends earlier cuts the file rather than its padding.
            const auto* aacTrack = dynamic_cast<MovParsedAudioTrackData*>(mst->converter.get());
            const bool aac = aacTrack && aacTrack->isAAC;
            if ((mst->isOpus || mst->containerDataType == TRACKTYPE_VORBIS || aac) && mst->editDuration > 0)
            {
                int64_t media = 0;
                media += lengthOfTable(mst);
                for (const int64_t d : mst->fragDur) media += d;
                if (const int64_t pad = media - mst->editMediaTime - mst->editDuration;
                    pad > 0 && (!aac || pad < usualDuration(mst)))
                    trackList[i + 1].m_srcParams["srcendpadding"] = std::to_string(ticksToNs(pad, mst->unitsPerSecond));
            }
            if (mst->isOpus && mst->codecPrivateSize() >= 4)
            {
                const uint8_t* p = mst->codecPrivate.data();
                const int64_t preSkip = static_cast<int64_t>(p[2]) << 8 | p[3];  // dOps: big endian, 48 kHz
                trackList[i + 1].m_srcParams["srcopusskip"] = std::to_string(preSkip * 1000000000LL / 48000);
            }
            if (!mst->title.empty())
                trackList[i + 1].m_srcParams["srcname"] = mst->title;
            // HE-AAC that the esds names (srcaacsbr), for a Matroska output to keep
            if (const auto* audio = dynamic_cast<MovParsedAudioTrackData*>(mst->converter.get()); audio && audio->isAAC)
                if (const std::string sbr = AACCodec::sbrParam(mst->codecPrivate.data(), mst->codecPrivateSize());
                    !sbr.empty())
                    trackList[i + 1].m_srcParams["srcaacsbr"] = sbr;
            // and AAC that an ADTS header cannot describe is refused on a meta line (srcleftout), as it would be
            // written as another kind; the listing keeps it, so that it can be converted
            if (const auto* audio = dynamic_cast<MovParsedAudioTrackData*>(mst->converter.get()); audio && audio->isAAC)
                if (const std::string why = AACCodec::adtsProblem(mst->codecPrivate.data(), mst->codecPrivateSize());
                    !why.empty())
                    trackList[i + 1].m_srcParams["srcleftout"] = why + AACCodec::ADTS_WAY_OUT;
            if (!mst->leftOut.empty())
                trackList[i + 1].m_srcParams["srcleftout"] = mst->leftOut;
            // and a meta line that names such a track is refused with what it is (srcleftout)
            if (!mst->notMuxed.empty())
            {
                trackList[i + 1].m_srcParams["srcnotsupported"] = mst->notMuxed;
                if (mst->leftOut.empty())
                    trackList[i + 1].m_srcParams["srcleftout"] =
                        "it holds " + mst->notMuxed + ", which tsMuxeR does not mux";
            }
            std::string colour;
            for (const auto& [key, value] : mst->colour) colour += (colour.empty() ? "" : ";") + key + "=" + value;
            if (!colour.empty())
                trackList[i + 1].m_srcParams["srccolour"] = colour;
            // A pixel that is not square: the size to show the picture at, as a Matroska source gives it
            if (mst->paspH && mst->paspV && mst->paspH != mst->paspV && mst->width > 0 && mst->height > 0)
                trackList[i + 1].m_srcParams["srcdisplay"] =
                    std::to_string((static_cast<uint64_t>(mst->width) * mst->paspH + mst->paspV / 2) / mst->paspV) +
                    "x" + std::to_string(mst->height);
        }
    }
}

int64_t MovDemuxer::getContainerTrackNumber(const int pid) const
{
    if (pid <= 0 || pid > num_tracks || !tracks[pid - 1])
        return -1;
    const uint32_t id = reinterpret_cast<const MovTrack*>(tracks[pid - 1])->trackId;
    return id != 0 ? static_cast<int64_t>(id) : -1;
}

const uint8_t* MovDemuxer::getTrackCodecPrivate(const int32_t pid, int& size)
{
    // MOV/MP4 track PIDs are 1-based (see getTrackList)
    if (pid <= 0 || pid > num_tracks)
    {
        size = 0;
        return nullptr;
    }
    const Track* track = tracks[pid - 1];
    size = track->codecPrivateSize();
    return track->codecPrivate.data();
}

// The length of the first n bytes of s without a UTF-8 character at their end that lacks its last bytes: a string cut
// to a count of bytes ends inside a character as often as not, and the half character went out as invalid UTF-8.
static size_t wholeUtf8(const char* s, const size_t n)
{
    size_t i = n;
    int follow = 0;  // continuation bytes at the end
    while (i > 0 && follow < 3 && (static_cast<uint8_t>(s[i - 1]) & 0xC0) == 0x80)
    {
        --i;
        ++follow;
    }
    if (i == 0)
        return n;
    const auto lead = static_cast<uint8_t>(s[i - 1]);
    const int need = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
    return lead >= 0xC0 && need > follow ? i - 1 : n;
}

// In a fragmented file every track run of every fragment is a chunk, and every mdat holds the runs of its fragment.
// The two lists used to be paired by position, chunk n with mdat n, which holds only while each fragment carries one
// run. With two tracks a fragment carries two runs and one mdat: the first track's chunk was given the whole mdat,
// the other track's samples included, the second was given the size of the next fragment's mdat, and near the end the
// list of mdats ran out before the chunks did and was read past its end. A chunk now belongs to the mdat that holds
// its first byte and ends where the next chunk begins or its mdat ends, whichever comes first. A file with one run per
// fragment gets exactly the sizes it got before. A chunk that no mdat holds is given nothing.
int MovDemuxer::fragmentChunkSize(const int64_t mdatPos, const int64_t offset, const int64_t next,
                                  const bool last) const
{
    const int64_t at = mdatPos + offset;
    // The mdats in file order: the last one that starts at or before the chunk.
    auto mdat = std::upper_bound(m_mdat_data.begin(), m_mdat_data.end(), at,
                                 [](const int64_t pos, const std::pair<int64_t, int64_t>& m) { return pos < m.first; });
    if (mdat == m_mdat_data.begin())
        return 0;
    --mdat;
    int64_t end = mdat->first + mdat->second;
    if (!last && mdatPos + next < end)
        end = mdatPos + next;
    if (end <= at || end - at > INT_MAX)
        return 0;
    return static_cast<int>(end - at);
}

// Whether the samples of a fragment run are not checked against the end of the file: its size is not known, or
// the boxes are read from an unpacked compressed header
bool MovDemuxer::cutOffNotChecked() const { return m_memoryOnly || m_fileSize <= 0; }

// A sample of a fragment run, from byte offset on, whose bytes run past the end of the file: the file is recorded
// as cut off from it on, once per run (cutNoted is set)
void MovDemuxer::runSampleCutOff(const MovTrack* sc, const int64_t offset, const unsigned sampleSize, bool& cutNoted)
{
    if (!cutNoted && offset + sampleSize > m_fileSize)
    {
        // from the track's first sample: the decode times of a fragment count from its tfdt, which may be hours
        recordCutOff(m_fileName, m_fileSize, sc,
                     sc->unitsPerSecond > 0
                         ? static_cast<double>(sc->fragDts.back() - sc->fragDts.front()) / sc->unitsPerSecond
                         : 0,
                     offset, static_cast<double>(m_partStartNs) / 1e9, m_fileIterator != nullptr);
        MovDemuxer::cutOffFiles()[m_fileName].fragmented = true;
        cutNoted = true;
    }
}

// tfdt: where the track fragment starts on its track's timeline, in the track's time scale. Only the first of each
// track is kept: it is where the track starts.
int MovDemuxer::readTfdt(BoxHeader atom)
{
    if (atom.size < 8)
        return 0;
    const int version = readByte();
    readBE24();  // flags
    if (version == 1 && atom.size < 12)
        return 0;
    const int64_t baseMediaDecodeTime =
        version == 1 ? static_cast<int64_t>(readBE64()) : static_cast<int64_t>(readBE32());
    // A decode time past 2^62 units or 2^62 ns (146 years), or more than 100 days from the end of the track's fragment
    // samples before it, belongs to no recording, and its times ran past 64 bits further on in the mux. It is not used:
    // the track goes on from the samples before it, from 0 in its first fragment.
    if (fragment.track_id > 0 && fragment.track_id <= num_tracks)
    {
        const auto sc = reinterpret_cast<MovTrack*>(tracks[fragment.track_id - 1]);
        static constexpr int64_t LIMIT = int64_t{1} << 62;
        bool far = baseMediaDecodeTime < 0 || baseMediaDecodeTime > LIMIT ||
                   ticksToNs(baseMediaDecodeTime, sc->unitsPerSecond) > LIMIT;
        if (!far && !sc->fragDur.empty() && sc->unitsPerSecond > 0)
        {
            const auto t = static_cast<uint64_t>(baseMediaDecodeTime);
            const auto next = static_cast<uint64_t>(sc->fragNextDts);
            const uint64_t gap = baseMediaDecodeTime >= sc->fragNextDts ? t - next : next - t;
            far = gap > uint64_t{100} * 86400 * sc->unitsPerSecond;
        }
        if (far)
        {
            static std::mutex farMtx;
            static std::set<std::string> farWarned;  // a job opens a file more than once
            const std::lock_guard<std::mutex> lock(farMtx);
            if (!traceWarnings::silent && farWarned.insert(m_fileName + "|" + std::to_string(fragment.track_id)).second)
                LTRACE(LT_WARN, 2,
                       "Warning: a fragment of track " << fragment.track_id << " of " << m_fileName
                                                       << " gives a start time far from the rest of the track. It "
                                                          "is ignored.");
            return 0;
        }
    }
    // A track whose samples begin in the moov (a file whose moov describes its first fragment) starts there, as an
    // ordinary file does; its first tfdt is that of its second fragment.
    if (fragment.track_id > 0 && fragment.track_id <= num_tracks &&
        m_firstTfdt.find(fragment.track_id) == m_firstTfdt.end() &&
        reinterpret_cast<MovTrack*>(tracks[fragment.track_id - 1])->chunkStarts.empty())
        m_firstTfdt[fragment.track_id] = baseMediaDecodeTime;
    if (fragment.track_id > 0 && fragment.track_id <= num_tracks)
    {
        const auto sc = reinterpret_cast<MovTrack*>(tracks[fragment.track_id - 1]);
        // a decode time ahead of the samples before it by more than a sample and a half: a fragment of the track is
        // missing (fragmentHoles); less is what a writer that guesses the length of a fragment's last sample leaves.
        // Text is left as it is: its writers let a sample run past the next tfdt.
        if ((sc->kind == IOContextTrackType::VIDEO || sc->kind == IOContextTrackType::AUDIO) && !sc->fragDur.empty() &&
            sc->fragDur.back() > 0 && 2 * (baseMediaDecodeTime - sc->fragNextDts) > 3 * sc->fragDur.back())
            sc->fragHoles.emplace_back(sc->fragRunFirst.size(), baseMediaDecodeTime - sc->fragNextDts);
        sc->fragNextDts = baseMediaDecodeTime;
    }
    return 0;
}

// The start of each track of a fragmented file, for the delays the listing gives (getTrackDelay). A fragmented file
// says where each track starts in its tfdt boxes rather than in an edit list. They were not read, so a track that
// starts later than the others (audio that begins half a second after the picture, as a recording cut from a live
// stream has it) was muxed as starting with them, and its sound was early by that much. A track starts where its
// first sample is shown: its first tfdt, plus the composition offset of that sample, less the start of a video edit
// list (an audio edit list start is the priming, which is taken off on its own).
void MovDemuxer::fragmentStartDelays()
{
    // That start already takes the whole video edit list start off a video track whose samples begin in fragments,
    // so the pre-roll of a cut file is counted there. The lead of readMoov counted it again: its moov holds no
    // samples, so the first composition offset was taken as 0 and the whole edit list start became the lead. The
    // sound of such a file (an MP4 written with an empty moov after its first fragment) came late by that much, 83 ms
    // for two B pictures, and a cut one by the pre-roll on top. Such a track has no lead.
    if (m_videoLeadTrack > 0 && m_firstTfdt.find(m_videoLeadTrack) != m_firstTfdt.end())
        m_videoLeadNs = 0;
    std::map<int32_t, int64_t> starts;
    for (const auto& [track, tfdt] : m_firstTfdt)
    {
        if (track <= 0 || track > num_tracks)
            continue;
        const auto st = reinterpret_cast<MovTrack*>(tracks[track - 1]);
        if (st->unitsPerSecond == 0)
            continue;
        int64_t start = tfdt;
        if (const auto ct = m_firstCompositionOffset.find(track); ct != m_firstCompositionOffset.end())
            start += ct->second;
        if (const auto mt = m_videoMediaTime.find(track); mt != m_videoMediaTime.end())
            start -= mt->second;
        starts[track] = ticksToNs(start, st->unitsPerSecond);
    }
    // A track that starts more than 100 days from the video (with no video, from the earliest track) belongs to no
    // recording, and the delay between them ran past 64 bits further on in the mux: it is taken to start with the
    // video. A recording timed by the clock has every track there.
    static constexpr int64_t FAR_NS = 100LL * 86400 * 1000000000;
    int64_t ref = INT64_MAX;
    for (int i = 0; i < num_tracks && ref == INT64_MAX; i++)
        if (const auto it = starts.find(i + 1); it != starts.end() && tracks[i]->kind == IOContextTrackType::VIDEO)
            ref = it->second;
    if (ref == INT64_MAX)
        for (const auto& entry : starts) ref = (std::min)(ref, entry.second);
    for (const auto& [track, ns] : starts)
    {
        const bool far = ns - ref > FAR_NS || ref - ns > FAR_NS;
        if (far)
        {
            static std::mutex farMtx;
            static std::set<std::string> farWarned;  // a job opens a file more than once
            const std::lock_guard<std::mutex> lock(farMtx);
            if (!traceWarnings::silent && farWarned.insert(m_fileName + "|" + std::to_string(track)).second)
                LTRACE(LT_WARN, 2,
                       "Warning: track " << track << " of " << m_fileName
                                         << " starts more than 100 days away from the other tracks. It is taken to "
                                            "start with them.");
        }
        m_trackStartNs[track] += far ? ref : ns;
    }
    m_firstTfdt.clear();
    m_firstCompositionOffset.clear();
}

// The durations of a track's first samples, at most n: those of its table of times, then those of its fragments
static std::vector<int64_t> firstDurations(const MovTrack* st, const size_t n)
{
    std::vector<int64_t> d;
    for (const auto& e : st->durationRuns)
        for (uint32_t i = 0; i < e.count && d.size() < n; ++i) d.push_back(e.duration);
    for (size_t i = 0; i < st->fragDur.size() && d.size() < n; ++i) d.push_back(st->fragDur[i]);
    return d;
}

// The length most of a track's samples have, from its first ones, the first and the last left out (the first may
// hold a start offset, the last is often only what was left); 0 when there are too few to tell
static int64_t usualDuration(const MovTrack* st)
{
    const std::vector<int64_t> d = firstDurations(st, 64);
    std::map<int64_t, int> counts;
    for (size_t i = 1; i + 1 < d.size(); ++i)
        if (d[i] > 0)
            ++counts[d[i]];
    if (counts.empty())
        return d.size() == 2 && d[1] > 0 ? d[1] : 0;
    return std::max_element(counts.begin(), counts.end(),
                            [](const auto& a, const auto& b) { return a.second < b.second; })
        ->first;
}

// ** A START OFFSET WRITTEN AS A LONG FIRST SAMPLE. ** Where a writer does not use an edit list (a fragmented file,
// or a muxer told to write none), it puts a track that starts later than the others at time 0 all the same, and
// makes its first sample longer by the difference: an AAC track whose sound starts 0.5 s after the picture has a
// first sample of 27840 at 48000 instead of 1024. The readers time a track by its usual sample length, so the start
// was lost: the sound came 500 ms early, the picture 520 ms early, and the priming of AAC that
// such a file writes the same way played in front of the picture (+21.4 ms). What the first sample lasts
// beyond the length of the second is where the rest of the track starts, and so where the track starts.
// The second sample, not the usual length: a track that starts at another rate (a video of 6 pictures a second for
// its first two seconds, then 24) has a first sample as long as the ones after it, and the usual length made that
// a start offset: the picture came 125 ms late against the sound. A writer lengthens only the first sample.
void MovDemuxer::longFirstSamples()
{
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        if (st->hasEditList || st->unitsPerSecond == 0 ||
            (st->kind != IOContextTrackType::AUDIO && st->kind != IOContextTrackType::VIDEO))
            continue;
        const std::vector<int64_t> d = firstDurations(st, 2);
        const int64_t usual = d.size() > 1 && d[1] > 0 ? d[1] : usualDuration(st);
        if (d.empty() || usual <= 0 || d[0] <= usual)
            continue;
        m_trackStartNs[i + 1] += ticksToNs(d[0] - usual, st->unitsPerSecond);
    }
}

// AAC whose esds has no AudioSpecificConfig: the length of its frames, which its sample times give, says whether it is
// AAC LC (1024 samples) or HE-AAC (2048) at the rate of its sample entry (MovParsedAudioTrackData).
void MovDemuxer::aacWithoutConfig()
{
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        auto* audio = dynamic_cast<MovParsedAudioTrackData*>(st->converter.get());
        if (!audio || !audio->isAAC || audio->hasConfig() || st->unitsPerSecond == 0 || st->samplesPerSecond <= 0)
            continue;
        const int64_t usual = usualDuration(st);
        if (usual <= 0)
            continue;
        const int64_t samples = usual * st->samplesPerSecond / st->unitsPerSecond;
        if (audio->setFrameSamplesWithoutConfig(samples))
            continue;
        static std::mutex warnMtx;
        static std::set<std::string> warned;  // a job opens a file more than once
        const std::lock_guard<std::mutex> lock(warnMtx);
        if (!traceWarnings::silent && warned.insert(m_fileName + "|" + std::to_string(i + 1)).second)
            LTRACE(LT_WARN, 2,
                   "Warning: the AAC of track " << i + 1 << " of " << m_fileName
                                                << " has no AudioSpecificConfig, and its frames last " << samples
                                                << " samples, not 1024 (AAC LC) or 2048 (HE-AAC). It is muxed as AAC "
                                                   "LC of "
                                                << audio->sampleRate() << " Hz, which may be wrong.");
    }
}

// A track's start against the first video track's (itself when there is none), in ns
int64_t MovDemuxer::trackStartFromVideoNs(const int32_t pid) const
{
    int64_t videoStart = 0;
    for (int i = 0; i < num_tracks; i++)
        if (tracks[i]->kind == IOContextTrackType::VIDEO)
        {
            if (const auto it = m_trackStartNs.find(i + 1); it != m_trackStartNs.end())
                videoStart = it->second;
            break;
        }
    const auto it = m_trackStartNs.find(pid);
    return (it != m_trackStartNs.end() ? it->second : 0) - videoStart;
}

// A track's frame rate from its whole table of sample durations: the average over every sample but the last, whose
// duration is often only what was left. A time scale that cannot express the rate makes the durations alternate, as
// 528 and 544 at 16000 for 29.97 or 3753 and 3754 at 90 kHz for 23.976, and only the average gives the rate. An
// average within 0.1 % of a standard rate is that rate: a few samples one tick off, as timestamps rounded to the time
// scale leave them, must not turn 59.94 into 59.9412, which a disc cannot carry. 0 when the table is empty.
// The NEAREST standard rate is taken. The first one within 0.1 % used to win, and 24 lies exactly 0.1 % above 23.976
// (30 above 29.97, and so on), so a true 24 fps track came out as 23.976 or 24 by the rounding of the average alone:
// 0.1 % slower, 3.6 s an hour behind the sound, at the usual time scales 12288 and 90000.
// pauseClosed: a pause of the picture and its sound is taken out of the times.
static double fpsFromStts(const std::vector<TimeRun>& stts, const int64_t timeScale, const bool pauseClosed = false)
{
    uint64_t total = 0;
    for (const TimeRun& e : stts) total += e.count;
    uint64_t samples = 0;
    double ticks = 0.0;
    for (size_t i = 0; i < stts.size(); ++i)
    {
        uint64_t count = stts[i].count;
        if (i + 1 == stts.size() && count > 0 && total > 2)
            count--;
        if (stts[i].duration <= 0 || count == 0)
            continue;
        samples += count;
        ticks += static_cast<double>(stts[i].duration) * static_cast<double>(count);
    }
    if (samples == 0 || ticks <= 0.0 || timeScale <= 0)
        return 0.0;
    const double average = static_cast<double>(timeScale) * static_cast<double>(samples) / ticks;
    static constexpr double standardRates[] = {
        24000.0 / 1001, 24.0, 25.0,  30000.0 / 1001,  30.0, 48000.0 / 1001, 48.0, 50.0,
        60000.0 / 1001, 60.0, 100.0, 120000.0 / 1001, 120.0};
    const auto snap = [&](const double rate)
    {
        double nearest = standardRates[0];
        for (const double r : standardRates)
            if (std::fabs(rate - r) < std::fabs(rate - nearest))
                nearest = r;
        return std::fabs(rate - nearest) <= nearest * 0.001 ? nearest : 0.0;
    };
    std::map<int64_t, uint64_t> byDuration;
    for (size_t i = 0; i < stts.size(); ++i)
        if (stts[i].duration > 0 && (i + 1 < stts.size() || stts[i].count > 1))  // the last picture alone left out
            byDuration[stts[i].duration] += stts[i].count;
    const auto mostCommon = std::max_element(byDuration.begin(), byDuration.end(),
                                             [](const auto& a, const auto& b) { return a.second < b.second; });
    if (const double standard = snap(average); standard > 0)
    {
        if (!pauseClosed)
            return standard;
        // A second pause that is not told leaves its length in the average, which can then be another standard rate: 25
        // fps with 2.5 s of it in a minute is 24 on average. Without the pictures held ten times as long as most and
        // longer, it is the rate of the others. Not where no pause is closed: long pictures beside sound that runs on
        // put the picture ahead of it by all their length then, and the average keeps the end in place.
        double steadyTicks = 0.0;
        uint64_t steadySamples = 0;
        for (const auto& [duration, count] : byDuration)
            if (duration < 10 * mostCommon->first)
            {
                steadySamples += count;
                steadyTicks += static_cast<double>(duration) * static_cast<double>(count);
            }
        const double steady =
            steadyTicks > 0.0 ? snap(static_cast<double>(timeScale) * static_cast<double>(steadySamples) / steadyTicks)
                              : 0.0;
        return steady > 0 && std::fabs(steady - standard) > standard * 0.01 ? steady : standard;
    }
    // Not one rate on average, as with one picture held for 2 s in a 25 fps file: the average, 20.83, retimed every
    // picture, and the pictures drifted from the sound by up to 1.9 s. The duration most pictures have gives the rate
    // when it is a standard one; the pictures of other lengths are warned about (MovDemuxer::pictureLengths). Only
    // when the others are LONGER (stills, pauses): with a burst of shorter pictures, 100 at 50 fps in a 25 fps file,
    // the common rate put every picture after the burst 2 s late, to the end of the file; the average, as
    // 2.20.0 took it, keeps the end in place.
    if (mostCommon != byDuration.end() && mostCommon->second * 2 > total && mostCommon == byDuration.begin())
        if (const double standard = snap(static_cast<double>(timeScale) / static_cast<double>(mostCommon->first));
            standard > 0)
            return standard;
    return average;
}

// The rate the track is muxed at when the meta line gives no fps=, from its time-to-sample runs and its time scale
// as known when they are read
static void setRateFromRuns(MovTrack* st) { st->fps = fpsFromStts(st->durationRuns, st->unitsPerSecond); }

// The runs of sample lengths with the samples of a hole (pictureHoles) at the length of the pictures around it
static std::vector<TimeRun> evenedRuns(const std::vector<TimeRun>& runs, const std::map<size_t, int64_t>& samples)
{
    std::vector<TimeRun> evened;
    const auto put = [&](const uint32_t count, const int64_t duration)
    {
        if (!evened.empty() && evened.back().duration == duration)
            evened.back().count += count;
        else
            evened.push_back({count, duration});
    };
    size_t sample = 0;
    for (const auto& e : runs)
    {
        const auto in = samples.lower_bound(sample);
        if (in == samples.end() || in->first >= sample + e.count)
            put(e.count, e.duration);
        else
            for (uint32_t k = 0; k < e.count; ++k)
            {
                const auto c = samples.find(sample + k);
                put(1, c != samples.end() ? c->second : e.duration);
            }
        sample += e.count;
    }
    return evened;
}

// ** VIDEO IS TIMED AT ONE RATE. ** A picture much longer than one frame time, a still or a pause, is shown for one
// frame time, and the pictures after it come early against the sound; pictures much shorter, a burst at a higher
// rate, make the pictures after them late. The warning was given for longer pictures only, not for a fragmented
// file (whose moov has no table of times, so its runs were not looked at), and once for each reading
// of the moov: twice for one file, five times for a join of two. A fragmented track now takes
// its rate from its runs as a plain one does from its table, and the warning comes once for each file and track.
// The first picture of a track without an edit list is left out: a long one is a start offset (longFirstSamples).
void MovDemuxer::pictureLengths()
{
    static std::mutex warnedMtx;
    static std::set<std::string> warned;
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        if (st->kind != IOContextTrackType::VIDEO || st->unitsPerSecond == 0 || m_lengthsWait.count(i) != 0)
            continue;
        std::vector<TimeRun> runs = st->durationRuns;
        if (runs.empty())
        {
            for (const int64_t d : st->fragDur)
                if (!runs.empty() && runs.back().duration == d)
                    ++runs.back().count;
                else
                    runs.push_back({1, d});
            if (st->fps == 0)
                st->fps = fpsFromStts(runs, st->unitsPerSecond);
        }
        if (st->fps <= 0)
            continue;
        // a hole the reader keeps, or says it cannot (pictureHoles), is not said here: its samples count at the length
        // of the pictures around it
        if (const auto hole = m_holeSamples.find(i); hole != m_holeSamples.end())
            runs = evenedRuns(runs, hole->second);
        uint64_t total = 0;
        for (const auto& e : runs) total += e.count;
        int64_t longest = 0, shortest = INT64_MAX;
        uint64_t first = 0;  // the place of the first picture of the run
        for (const auto& e : runs)
        {
            uint64_t from = first, to = first + e.count;  // the pictures of the run that count
            if (from == 0 && !st->hasEditList)
                from = 1;
            if (to == total)
                to = total - 1;
            if (to > from)
            {
                longest = (std::max)(longest, e.duration);
                shortest = (std::min)(shortest, e.duration);
            }
            first += e.count;
        }
        const double frameTicks = static_cast<double>(st->unitsPerSecond) / st->fps;
        if (shortest == INT64_MAX ||
            (static_cast<double>(longest) <= 1.25 * frameTicks && static_cast<double>(shortest) >= 0.8 * frameTicks))
            continue;
        m_saidLengths.insert(i + 1);
        {
            const std::lock_guard<std::mutex> lock(warnedMtx);
            if (traceWarnings::silent || !warned.insert(m_fileName + "|" + std::to_string(i + 1)).second)
                continue;
        }
        // How far the video ends from where the file's own times end, so the warning says how much is at stake: a
        // file of 60 fps that drops to 30 fps halfway came out 5 s short, with only "does not keep in step" said.
        double mediaTicks = 0;
        for (const auto& e : runs) mediaTicks += static_cast<double>(e.count) * static_cast<double>(e.duration);
        const double drift = (static_cast<double>(total) * frameTicks - mediaTicks) / st->unitsPerSecond;
        LTRACE(LT_WARN, 2,
               "Warning: video track " << i + 1 << " of " << m_fileName << " has pictures of different lengths, from "
                                       << shortest * 1000 / st->unitsPerSecond << " to "
                                       << longest * 1000 / st->unitsPerSecond << " ms. Its pictures are timed at "
                                       << doubleToStr(st->fps, 3)
                                       << " fps, so where their lengths differ from that, the video does not keep in "
                                          "step with the sound: by its end it is "
                                       << doubleToStr(std::fabs(drift), 1) << " s "
                                       << (drift < 0 ? "shorter" : "longer") << " than the file's times.");
    }
}

void MovDemuxer::keepSourceTimes(const int pid)
{
    if (m_sourceTimes.count(pid) != 0)
        return;
    AbstractDemuxer::keepSourceTimes(pid);
    noteTableTimes(pid);
}

// The times the tables of the open file give the pictures of a track, for a scan
void MovDemuxer::noteTableTimes(const int pid)
{
    if (pid < 1 || pid > num_tracks)
        return;
    const auto st = reinterpret_cast<MovTrack*>(tracks[pid - 1]);
    if (st->kind != IOContextTrackType::VIDEO || st->unitsPerSecond == 0)
        return;
    const auto timeScale = static_cast<int64_t>(st->unitsPerSecond);
    const int64_t tick = (std::max)(ticksToNs(1, timeScale), int64_t{1});
    const size_t total = st->sampleSizes.size();
    size_t run = 0;
    uint32_t inRun = 0;
    const auto offset = [&]() -> int64_t
    {
        while (run < st->offsetRuns.size() && inRun >= st->offsetRuns[run].count)
        {
            ++run;
            inRun = 0;
        }
        if (run >= st->offsetRuns.size())
            return 0;
        ++inRun;
        return static_cast<int32_t>(static_cast<uint32_t>(st->offsetRuns[run].duration));
    };
    int64_t time = 0;
    size_t given = 0;
    for (const auto& e : st->durationRuns)
        for (uint32_t k = 0; k < e.count && given < total; ++k, ++given)
        {
            noteSourceTime(pid, ticksToNs(time + offset(), timeScale), tick, m_joinPart);
            time += e.duration;
        }
    for (size_t k = 0; k < st->fragDts.size() && given < total; ++k, ++given)
        noteSourceTime(pid, ticksToNs(st->fragDts[k] + st->fragCto[k], timeScale), tick, m_joinPart);
}

// ** A HOLE IN THE SOURCE'S PICTURE TIMES. ** Where a recorder left out pictures, the times of an H.264, HEVC or VVC
// track step on by the pictures left out, and its reader, which counts its pictures, closed the hole: every picture
// after it came early against the sound by what was left out, to the end, with only the warning of pictures of
// different lengths. The samples around such a hole are marked for the reader as around a lost fragment, as a clean
// hole, and it goes on at the time of the track from the first picture after it (MPEGStreamReader::keepHole), or, for
// an uneven stretch, says how far it stands from it (PictureHoles). The rate of the track and the warning of pictures
// of different lengths leave the samples of a clean hole out. In one plain file, not a fragmented one or a join.
void MovDemuxer::pictureHoles()
{
    for (const auto& kept : m_sourceTimes) noteTableTimes(kept.first);
    findHoles(nullptr);
}

// ** HOW LONG A FRAME OF A SOUND TRACK'S CODEC IS **, in ns; 0 where that cannot be told. Its size may be one of a few
// (1024 or 2048 samples of AAC). By the mean of the whole track, short clips with pauses as long as they are looked
// like frames twice as long. So the samples are taken 32 in a row, and the size that the lengths of most of these rows
// give is taken, if a fifth of them do, else by rows of 128 and of 512. A row with a pause in it is too long, and where
// late sound is caught up rows are too short, but not most of them. A row ends where a group written with one time
// ends, and the shortest, of 8 samples or more, after a second: 32 frames of 8 kHz are 4 s, longer than many a clip.
double MovDemuxer::frameOf(const MovTrack* st, const std::vector<SoundPauses::Run>& runs, const int64_t timeScale)
{
    if (st->samplesPerSecond <= 0)
        return 0;
    const auto sizeOf = [st, timeScale](const double ticks, const double samples)
    {
        const double mean = ticks * 1e9 / static_cast<double>(timeScale) / samples;
        double best = 0;
        for (const int size : st->frameSizes)
            if (const double frame = size * 1e9 / st->samplesPerSecond; mean > frame * .9 && mean < frame * 1.25)
                best = frame;
        return best;
    };
    for (const int64_t row : {32, 128, 512})
    {
        std::map<double, int64_t> votes;
        int64_t rows = 0;
        int64_t taken = 0;
        double length = 0;
        for (const auto& run : runs)
        {
            const auto step = static_cast<double>(run.length);
            if (run.length <= 0)  // in a group: its last sample has the length of all of it
                taken += run.count;
            for (int64_t left = run.length > 0 ? run.count : 0; left > 0;)
            {
                int64_t part = (std::max)(row - taken, int64_t{1});
                if (row == 32 && length < static_cast<double>(timeScale))
                {
                    const double second = std::ceil((static_cast<double>(timeScale) - length) / step);
                    if (second < static_cast<double>(part))
                        part = (std::max)(static_cast<int64_t>(second), (std::min)(part, 8 - taken));
                }
                else if (row == 32)
                    part = (std::min)(part, (std::max)(8 - taken, int64_t{1}));
                // (the whole rows within a run at once)
                const int64_t times = taken == 0 && left >= part ? left / part : 1;
                const int64_t more = (std::min)(left, part);
                taken += more;
                left -= more * times;
                length += static_cast<double>(more) * step;
                if (more < part)
                    break;
                votes[sizeOf(length, static_cast<double>(taken))] += times;
                rows += times;
                taken = 0;
                length = 0;
            }
        }
        double found = 0;
        int64_t most = 0;
        for (const auto& [frame, count] : votes)  // (the shortest size first)
            if (frame > 0 && count > most)
            {
                found = frame;
                most = count;
            }
        if (most > 0 && most * 5 >= rows)
            return found;
    }
    double length = 0;
    double count = 0;
    for (const auto& run : runs)
    {
        length += static_cast<double>(run.length) * static_cast<double>(run.count);
        count += static_cast<double>(run.count);
    }
    return count > 0 ? sizeOf(length, count) : 0;
}

// The sound tracks that are muxed: where each ends, and its samples
void MovDemuxer::findSoundPauses(const PIDSet* taken)
{
    m_soundPauses.clear();
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        if (st->kind != IOContextTrackType::AUDIO || st->unitsPerSecond == 0 || st->durationRuns.empty() ||
            (taken != nullptr && taken->count(i + 1) == 0))
            continue;
        SoundPauses sound;
        sound.track = i + 1;
        sound.timeScale = static_cast<int64_t>(st->unitsPerSecond);
        const auto start = m_trackStartNs.find(i + 1);
        // (of a damaged table what is over some three years is left out)
        constexpr int64_t LONGEST = 100000000;
        const int64_t startNs =
            (std::max)((std::min)((start != m_trackStartNs.end() ? start->second : 0), LONGEST * 1000000000) -
                           ticksToNs(st->editMediaTime, sound.timeScale),
                       -LONGEST * 1000000000);
        sound.tick = ticksToNs(1, sound.timeScale) + 1;
        int64_t time = 0;
        for (const auto& e : st->durationRuns)
        {
            const auto length = static_cast<int64_t>(e.duration);
            if (length > 0 && e.count > (LONGEST * sound.timeScale - time) / length)
                break;
            if (e.count > 0)
            {
                // (a table may list each sample by itself)
                if (!sound.runs.empty() && sound.runs.back().length == length)
                    sound.runs.back().count += e.count;
                else
                    sound.runs.push_back({startNs + ticksToNs(time, sound.timeScale), length, e.count, sound.count});
                sound.count += e.count;
            }
            time += length * e.count;
        }
        sound.end = startNs + ticksToNs(time, sound.timeScale);
        sound.frame = frameOf(st, sound.runs, sound.timeScale);
        sound.findLevels();
        m_soundPauses.push_back(std::move(sound));
    }
}

int64_t MovDemuxer::SoundPauses::timeOf(const Run& run, const int64_t k) const
{
    return run.from + ticksToNs(k * run.length, timeScale);
}

// Which sample of the run is the first not before this time (its count: none of them is)
int64_t MovDemuxer::SoundPauses::firstFrom(const Run& run, const int64_t time) const
{
    if (run.from >= time)
        return 0;
    if (run.length <= 0)
        return run.count;
    const double guess =
        static_cast<double>(time - run.from) * static_cast<double>(timeScale) / 1e9 / static_cast<double>(run.length);
    auto k = guess < static_cast<double>(run.count) ? static_cast<int64_t>(guess) : run.count;
    while (k > 0 && timeOf(run, k - 1) >= time) --k;
    while (k < run.count && timeOf(run, k) < time) ++k;
    return k;
}

// The first sample of the track not before this time; after the last one, the end of the track
MovDemuxer::SoundPauses::Sample MovDemuxer::SoundPauses::sampleFrom(const int64_t time) const
{
    auto run =
        std::lower_bound(runs.begin(), runs.end(), time, [](const Run& r, const int64_t t) { return r.from < t; });
    if (run != runs.begin())
    {
        const Run& before = *(run - 1);
        if (const int64_t k = firstFrom(before, time); k < before.count)
            return {before.number + k, timeOf(before, k)};
    }
    return run != runs.end() ? Sample{run->number, run->from} : Sample{count, end};
}

// The sample with this number, which the track has
MovDemuxer::SoundPauses::Place MovDemuxer::SoundPauses::placeOf(const int64_t number) const
{
    const auto run =
        std::upper_bound(runs.begin(), runs.end(), number, [](const int64_t n, const Run& r) { return n < r.number; }) -
        1;
    return {static_cast<size_t>(run - runs.begin()), number - run->number};
}

// The last sample of the group that the one at this place begins: those after it that follow each other by less than
// a quarter of the usual step, up to half of it. The place is that of the first sample after it (end of the runs:
// none).
MovDemuxer::SoundPauses::Sample MovDemuxer::SoundPauses::groupAt(Place& place, const int64_t usual) const
{
    const Run* run = &runs[place.run];
    const Sample first{run->number + place.k, timeOf(*run, place.k)};
    Sample last = first;
    for (;;)
    {
        // (samples of one length are gone over together)
        const int64_t step = ticksToNs(run->length, timeScale);
        if (step < usual / 4)
        {
            int64_t more = run->count - 1 - place.k;
            if (step > 0)
                more = (std::min)(more, (std::max)((first.time + usual / 2 - last.time - 1) / step, int64_t{0}));
            place.k += more;
            last = {run->number + place.k, timeOf(*run, place.k)};
        }
        if (++place.k >= run->count)
        {
            place.k = 0;
            if (++place.run >= runs.size())
                return last;
            run = &runs[place.run];
        }
        const Sample next{run->number + place.k, timeOf(*run, place.k)};
        if (next.time - last.time >= usual / 4 || next.time - first.time >= usual / 2)
            return last;
        last = next;
    }
}

// The samples from one time up to another. Some thousands tell as much as all of them. A recorder may give the sound of
// one buffer one time, or nearly one: samples that follow each other by much less than the others do are one here.
MovDemuxer::SoundPauses::Side MovDemuxer::SoundPauses::side(const int64_t from, const int64_t to) const
{
    Side found;
    const Sample begin = sampleFrom(from);
    const Sample finish = sampleFrom(to);
    if (finish.number <= begin.number)
        return found;
    const int64_t apart = (std::max)((finish.number - begin.number) / 2000, int64_t{1});
    const int64_t usual = (finish.time - begin.time) / (finish.number - begin.number);
    int64_t number = begin.number;
    bool begins = false;  // a group begins with this number
    while (number < finish.number)
    {
        Place place = placeOf(number);
        if (!begins && number > 0)
        {
            // (the group that the one before it is in is left out)
            Place before = placeOf(number - 1);
            groupAt(before, usual);
            if (before.run >= runs.size())
                break;
            place = before;
        }
        const Run& run = runs[place.run];
        const Sample first{run.number + place.k, timeOf(run, place.k)};
        if (first.time >= to)
            break;
        const Sample last = groupAt(place, usual);
        found.first.push_back(first);
        found.last.push_back(last);
        const int64_t size = last.number - first.number + 1;
        begins = size >= apart;
        number = first.number + (std::max)(size, apart);
        found.all += (std::max)(apart / size, int64_t{1});
    }
    return found;
}

// The edge of the lower hull of the times over the numbers, at the middle of them
bool MovDemuxer::SoundPauses::lineUnder(const Sample* first, const Sample* last, Line& line)
{
    if (last - first < 2)
        return false;
    const auto rise = [](const Sample& a, const Sample& b)
    { return static_cast<double>(b.time - a.time) / static_cast<double>(b.number - a.number); };
    std::vector<Sample> hull;
    for (const Sample* next = first; next != last; ++next)
    {
        while (hull.size() > 1 && rise(hull[hull.size() - 2], hull.back()) >= rise(hull[hull.size() - 2], *next))
            hull.pop_back();
        hull.push_back(*next);
    }
    const int64_t middle = first->number + (last[-1].number - first->number) / 2;
    size_t k = 1;
    while (k + 1 < hull.size() && hull[k].number < middle) ++k;
    line = {rise(hull[k - 1], hull[k]), hull[k - 1]};
    return true;
}

// The part of a side next to the hole that has one step all along, and the lines under it; after: the side after the
// hole. Samples that are late, in places or all along, do not change the step of the earliest ones, but the fewer there
// are, the further off it may be.
bool MovDemuxer::SoundPauses::evenBy(Side& side, const bool after, Told& told) const
{
    std::vector<Sample>& all = side.first;
    const auto latest = [](const Sample* s, const Sample* end, const Line& line)
    {
        double late = 0;
        for (; s != end; ++s) late = (std::max)(late, static_cast<double>(s->time) - line.at(s->number));
        return late;
    };
    while (all.size() >= 16)
    {
        const size_t half = all.size() / 2;
        const Sample* middle = all.data() + half;
        Line a{};
        Line b{};
        if (!lineUnder(all.data(), middle, a) || !lineUnder(middle, all.data() + all.size(), b))
            return false;
        const auto steps = static_cast<double>(all.back().number - all.front().number);
        const double sixteenth = std::fabs(a.step) * steps / 32;
        if (std::fabs(a.step - b.step) * steps / 2 <=
            (std::max)(2 * static_cast<double>(tick), (std::min)(latest(all.data(), middle, a), sixteenth)))
            break;
        const size_t before = all.size();
        for (std::vector<Sample>* samples : {&side.first, &side.last})
            if (after)
                samples->resize(half);
            else
                samples->erase(samples->begin(), samples->begin() + static_cast<std::ptrdiff_t>(half));
        side.all = side.all * static_cast<int64_t>(all.size()) / static_cast<int64_t>(before);
    }
    if (all.size() < 8 || !lineUnder(all.data(), all.data() + all.size(), told.first) ||
        !lineUnder(side.last.data(), side.last.data() + side.last.size(), told.last))
        return false;
    told.off = latest(all.data(), all.data() + all.size(), told.first) * 3 / static_cast<double>(side.all);
    return true;
}

// ** A PAUSE IS A STEP BETWEEN TWO LINES. ** The sound is late from a hole of the picture on where it paused with it,
// and samples that come late for themselves, or are rounded, or are timed in groups, are none: the line under the
// earliest samples on each side of the hole tells the time there, and the pause is how far the two lines are apart at
// the hole. Sides of two seconds and of one, from .35 s off the hole, as the sound may pause beside it: the shorter
// pause counts, and that of the last samples of the groups where it is shorter, as either may have the time of all.
// Where the samples of the two sides are not of one length, a pause cannot be told.
bool MovDemuxer::SoundPauses::pausesBy(const int64_t from, const int64_t to, const int64_t length,
                                       const Between& between) const
{
    constexpr int64_t SECOND = 1000000000;
    constexpr int64_t BESIDE = SECOND * 35 / 100;
    // half of the hole; one of a step and a half of the track's times or less cannot be told
    const double least = static_cast<double>((std::max)(length, 3 * tick)) / 2;
    bool told = false;
    for (const int64_t wide : {2 * SECOND, SECOND})
    {
        // (up to the next hole of the picture, where the sound may have paused as well)
        Side sideA = side((std::max)(from - wide, between.from) - (between.from < from - wide ? BESIDE : -BESIDE),
                          from - BESIDE);
        Side sideB = side(to + BESIDE, (std::min)(to + wide, between.to) + (between.to > to + wide ? BESIDE : -BESIDE));
        Told a{};
        Told b{};
        if (!evenBy(sideA, false, a) || !evenBy(sideB, true, b))
            continue;
        const auto fewer = static_cast<double>((std::min)(sideA.all, sideB.all));
        if (std::fabs(a.first.step - b.first.step) * fewer >
            (std::max)(3 * static_cast<double>(tick), static_cast<double>(length) / 4))
            return false;
        const int64_t first = sideB.first.front().number;
        const int64_t last = sideB.last.front().number;
        // (and at the step of the side after it)
        const Line same{b.first.step, a.first.through};
        const double pause = (std::min)({b.first.at(first) - a.first.at(first), b.last.at(last) - a.last.at(last),
                                         b.first.at(first) - same.at(first)});
        // one much longer than the hole is none of it
        if (pause - a.off - b.off < least ||
            pause > static_cast<double>(length) * 1.5 + static_cast<double>(SECOND) / 10)
            return false;
        told = true;
    }
    return told && levelStays(from, to, least);
}

// The least late samples of each two seconds
void MovDemuxer::SoundPauses::findLevels()
{
    constexpr int64_t WIDE = 2000000000;
    if (runs.empty() || frame <= 0 || (end - runs.front().from) / WIDE > 1000000)
    {
        frame = 0;
        return;
    }
    for (const Run& run : runs)
        for (int64_t k = 0; k < run.count;)
        {
            const int64_t time = timeOf(run, k);
            if (levels.empty() || time >= levels.back().time + WIDE)
                levels.push_back({time, lateOf({run.number + k, time})});
            // (of samples of one length the first or the last is the least late)
            const int64_t next = (std::max)(firstFrom(run, levels.back().time + WIDE), k + 1);
            for (const int64_t one : {k, next - 1})
                levels.back().late = (std::min)(levels.back().late, lateOf({run.number + one, timeOf(run, one)}));
            k = next;
        }
}

bool MovDemuxer::SoundPauses::leastLate(const int64_t from, const int64_t to, double& late) const
{
    const Side samples = side(from, to);
    if (samples.first.empty())
        return false;
    late = lateOf(samples.first.front());
    for (const std::vector<Sample>* some : {&samples.first, &samples.last})
        for (const Sample& sample : *some) late = (std::min)(late, lateOf(sample));
    return true;
}

// ** A PAUSE PUTS THE SOUND LATE FOR GOOD. ** Counted in frames of its codec, sound that paused is later than it ever
// was before, and stays so. Sample lengths that are rounded, and set right by a jump now and then, are late up to the
// same level again and again, and a recorder that comes late at a hole and makes up for it is back at the old level.
// As far as five minutes on either side; a clock that is off by up to a tenth of a thousandth is let pass.
bool MovDemuxer::SoundPauses::levelStays(const int64_t from, const int64_t to, const double least) const
{
    constexpr int64_t SECOND = 1000000000;
    constexpr int64_t BESIDE = SECOND * 35 / 100;
    constexpr int64_t FAR_OFF = 300 * SECOND;
    constexpr double DRIFT = 1e-4;
    double before;
    double after;
    if (frame <= 0 || !leastLate(from - BESIDE - 2 * SECOND, from - BESIDE, before) ||
        !leastLate(to + BESIDE, to + BESIDE + 2 * SECOND, after))
        return false;
    const auto place = [this](const int64_t time)
    {
        return std::lower_bound(levels.begin(), levels.end(), time,
                                [](const Level& level, const int64_t t) { return level.time < t; });
    };
    for (auto level = place(to); level != levels.end() && level->time <= to + FAR_OFF; ++level)
        if (level->time >= to + BESIDE)
            after = (std::min)(after, level->late + static_cast<double>(level->time - to) * DRIFT);
    for (auto level = place(from - FAR_OFF); level != levels.end() && level->time < from; ++level)
        if (level->time + 2 * SECOND <= from - BESIDE)
            before = (std::max)(before, level->late - static_cast<double>(from - level->time) * DRIFT);
    return after - before >= least;
}

// Whether the sound paused at a hole of the picture or ran on; Silent: that cannot be told
SoundTimes::Answer MovDemuxer::SoundPauses::at(const int64_t from, const int64_t to, const int64_t length,
                                               const Between& between) const
{
    constexpr int64_t AROUND = 10000000000;
    if (pausesBy(from, to, length, between))
        return SoundTimes::Answer::Paused;
    double before;
    double after;
    if (frame > 0 && leastLate(from - AROUND, from, before) && leastLate(to, to + AROUND, after) &&
        after - before < static_cast<double>(length) / 4)
        return SoundTimes::Answer::RunsOn;
    return SoundTimes::Answer::Silent;
}

// The holes next to the one from one time to another. Asked for by the picture of another file that lies off this one,
// it is the hole here that shares an eighth of it or more, or else the next one of about its length within a second:
// taken for one beside it, it left no sound to compare.
void MovDemuxer::HoleLengths::limit(const int64_t from, const int64_t to, Between& between) const
{
    constexpr int64_t SECOND = 1000000000;
    const int64_t length = to - from;
    const auto shares = [&](const std::pair<int64_t, int64_t>& hole)
    {
        const int64_t common = (std::min)(to, hole.first + hole.second) - (std::max)(from, hole.first);
        return common > 0 && common >= (std::min)(length, hole.second) / 8;
    };
    auto first = std::lower_bound(holes.begin(), holes.end(), std::pair{from, int64_t{0}});
    auto last = first;
    while (first != holes.begin() && shares(*(first - 1))) --first;
    while (last != holes.end() && shares(*last)) ++last;
    if (first == last)
    {
        int64_t nearest = SECOND;
        for (auto hole = std::lower_bound(holes.begin(), holes.end(), std::pair{from - SECOND, int64_t{0}});
             hole != holes.end() && hole->first < from + SECOND; ++hole)
            if (std::abs(hole->second - length) <= length / 4 && std::abs(hole->first - from) < nearest)
            {
                nearest = std::abs(hole->first - from);
                first = hole;
                last = hole + 1;
            }
    }
    if (first != holes.begin())
        between.from = (std::max)(between.from, (std::min)((first - 1)->first + (first - 1)->second, from));
    if (last != holes.end())
        between.to = (std::min)(between.to, (std::max)(last->first, to));
}

// (Silent: of a track it cannot be told, and no other one runs on)
SoundTimes::Answer MovDemuxer::soundOver(const std::vector<SoundPauses>& tracks, const int64_t from, const int64_t to,
                                         const int64_t length, const Between& between, const PIDSet* taken)
{
    auto answer = SoundTimes::Answer::None;
    for (const SoundPauses& sound : tracks)
    {
        if (sound.end <= from || (taken != nullptr && taken->count(sound.track) == 0))
            continue;  // it ended before
        const auto one = sound.at(from, to, length, between);
        if (one == SoundTimes::Answer::RunsOn)
            return one;
        if (answer != SoundTimes::Answer::Silent)
            answer = one;
    }
    return answer;
}

SoundTimes::Answer MovDemuxer::soundAround(const HoleAsked& hole, const PIDSet& taken, const bool noMore) const
{
    const auto reading = static_cast<size_t>(m_joinPart);
    size_t part = hole.part;
    int64_t from = hole.from;
    if (hole.parts != soundFiles())  // by the time on the timeline of the join
    {
        if (hole.start == INT64_MIN)
            return SoundTimes::Answer::None;
        from += hole.start;
        int64_t start = partStartNs();
        int64_t end = 0;
        for (const SoundPauses& sound : m_soundPauses) end = (std::max)(end, sound.end);
        part = from < start + end ? reading : reading + 1;
        for (size_t before = reading; before-- > 0 && from < start;)
        {
            part = before;
            start = m_soundParts[before].start;
        }
        from -= start;
    }
    if (part > reading)
        return part < soundFiles() ? SoundTimes::Answer::Unknown : SoundTimes::Answer::None;
    const bool read = part < reading;
    from += read ? m_soundParts[part].pictureStart : m_pictureStartNs;
    const int64_t to = from + hole.to - hole.from;
    Between between;
    for (const HoleLengths& track : read ? m_soundParts[part].holes : m_pictureHoles) track.limit(from, to, between);
    const auto answer =
        soundOver(read ? m_soundParts[part].sound : m_soundPauses, from, to, hole.length, between, &taken);
    // (as beside a picture of this file: where its sound cannot tell, a hole of more than 2 s is closed)
    if (answer == SoundTimes::Answer::Silent)
        return hole.to - hole.from > INT64_C(2000000000) ? SoundTimes::Answer::None : SoundTimes::Answer::RunsOn;
    return answer;
}

size_t MovDemuxer::soundFiles() const
{
    const auto* list = dynamic_cast<const FileListIterator*>(m_fileIterator);
    return list != nullptr ? (std::max)(list->getFiles().size(), size_t{1}) : 1;
}

int64_t MovDemuxer::partStartNs() const
{
    const auto part = static_cast<size_t>(m_joinPart);
    return part < m_joinStartsNs.size() ? m_joinStartsNs[part] : m_partStartNs;
}

// The first time shown of the first picture track on the timeline of the file (0: it has none)
int64_t MovDemuxer::firstPictureNs() const
{
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<const MovTrack*>(tracks[i]);
        if (st->kind != IOContextTrackType::VIDEO || st->unitsPerSecond == 0 || st->durationRuns.empty())
            continue;
        constexpr size_t ENOUGH = 64;  // no picture is shown before one decoded so far before it
        std::vector<int64_t> times;
        int64_t time = 0;
        for (const auto& e : st->durationRuns)
            for (uint32_t k = 0; k < e.count && times.size() < ENOUGH; ++k)
            {
                times.push_back(time);
                time += e.duration;
            }
        if (times.empty())
            continue;
        size_t at = 0;
        for (const auto& e : st->offsetRuns)
            for (uint32_t k = 0; k < e.count && at < times.size(); ++k)
                times[at++] += static_cast<int32_t>(static_cast<uint32_t>(e.duration));
        const auto start = m_trackStartNs.find(i + 1);
        return (start != m_trackStartNs.end() ? start->second : 0) +
               ticksToNs(*std::min_element(times.begin(), times.end()) - st->editMediaTime, st->unitsPerSecond);
    }
    return 0;
}

// Sound of another file, with times, is muxed beside this one: the mean that gives the rate of a picture leaves a long
// hole out as well, which that sound tells about later on. The picture was timed too slow by it from the first picture
// on, and the hole kept on top. Told before anything is read for the mux. Whether a rate may be another one now.
bool MovDemuxer::soundElsewhereMuxed(const PIDSet& taken)
{
    if (!m_holeFound || m_soundElsewhere)
        return false;
    m_soundElsewhere = true;
    findHoles(&taken);
    return true;
}

void MovDemuxer::findHoles(const PIDSet* taken)
{
    findSoundPauses(taken);
    m_pictureStartNs = firstPictureNs();
    m_holeFound = false;
    m_pictureHoles.clear();
    m_waitingHoles.clear();
    m_lengthsWait.clear();
    m_holeMarks.clear();
    m_holeSamples.clear();
    if (m_fileIterator != nullptr || m_moofFound)
        return;
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        if (st->kind != IOContextTrackType::VIDEO || st->unitsPerSecond == 0 || st->durationRuns.empty() ||
            dynamic_cast<const MovParsedH264TrackData*>(st->converter.get()) == nullptr)
            continue;
        // the decoding and presentation times of each sample, in the order of decoding, for as many as the sizes give
        const size_t total = st->oneSampleSize != 0 ? st->oneSizeCount : st->sampleSizes.size();
        std::vector<int64_t> dts;
        std::vector<int64_t> pts;
        int64_t time = 0;
        for (const auto& e : st->durationRuns)
            for (uint32_t k = 0; k < e.count && dts.size() < total; ++k)
            {
                dts.push_back(time);
                time += e.duration;
            }
        pts = dts;
        size_t at = 0;
        for (const auto& e : st->offsetRuns)
            for (uint32_t k = 0; k < e.count && at < pts.size(); ++k)
                pts[at++] += static_cast<int32_t>(static_cast<uint32_t>(e.duration));
        struct Sample
        {
            int64_t pts;
            size_t index;
        };
        const auto timeScale = static_cast<int64_t>(st->unitsPerSecond);
        // two steps are even within 2 ticks and a thousandth of a second, but within a quarter of the step: at a
        // time scale of 25 that was two frames, and no hole was ever found
        std::vector<int64_t> lengths;
        for (size_t k = 0; k + 1 < dts.size(); ++k) lengths.push_back(dts[k + 1] - dts[k]);
        int64_t usual = 0;
        if (!lengths.empty())
        {
            std::nth_element(lengths.begin(), lengths.begin() + static_cast<std::ptrdiff_t>(lengths.size() / 2),
                             lengths.end());
            usual = lengths[lengths.size() / 2];
        }
        const int64_t within = (std::min)(2 + timeScale / 1000, (std::max)(usual / 4, int64_t{0}));
        PictureHoles<Sample> holes(8, within, 2 * timeScale);
        // longer ones, up to 10 s, where the sound runs on
        PictureHoles<Sample> longHoles(8, within, 10 * timeScale);
        const auto start = m_trackStartNs.find(i + 1);
        const int64_t startNs =
            (start != m_trackStartNs.end() ? start->second : 0) - ticksToNs(st->editMediaTime, timeScale);
        std::vector<int64_t> shown;  // in the order of showing
        std::map<size_t, std::pair<int64_t, int64_t>> marks;
        std::map<size_t, int64_t> samples;
        std::map<size_t, int64_t> notRated;  // those the rate leaves out
        bool pauseClosed = false;
        std::vector<PictureHoles<Sample>::Found> all;
        for (size_t k = 0; k < pts.size(); ++k)
        {
            PictureHoles<Sample>::Found next;
            if (holes.add(Sample{pts[k], k}, next))
                do all.push_back(next);
                while (holes.more(next));  // the further clean holes of a stretch split
            if (longHoles.add(Sample{pts[k], k}, next))
                do
                    if ((next.clean || next.longerBy > next.step / 2) && next.to - next.from > 2 * timeScale)
                        all.push_back(next);
                while (longHoles.more(next));
        }
        m_holeFound = m_holeFound || !all.empty();
        // whether the sound pauses at one is told with the others around it
        HoleLengths lengthsOfHoles;
        for (const PictureHoles<Sample>::Found& found : all)
            if (found.clean || found.longerBy > found.step / 2)
                lengthsOfHoles.holes.emplace_back(startNs + ticksToNs(found.from, timeScale),
                                                  ticksToNs(found.longerBy, timeScale));
        std::sort(lengthsOfHoles.holes.begin(), lengthsOfHoles.holes.end());
        // the samples whose lengths make a clean hole: those of another length than the step around it, from the time
        // shown before it to the one after it, and as many on either side as the times were settled through (the
        // decoding times step where the times shown do, up to that many pictures on)
        const auto holeLengths = [&](const PictureHoles<Sample>::Found& found, std::map<size_t, int64_t>& into)
        {
            if (shown.empty())
            {
                shown = pts;
                std::sort(shown.begin(), shown.end());
            }
            const auto from =
                static_cast<size_t>(std::lower_bound(shown.begin(), shown.end(), found.from) - shown.begin());
            const auto to = static_cast<size_t>(std::lower_bound(shown.begin(), shown.end(), found.to) - shown.begin());
            for (size_t s = from >= 8 ? from - 8 : 0; s < to + 8 && s + 1 < dts.size(); ++s)
                if (const int64_t length = dts[s + 1] - dts[s];
                    length - found.step > within || found.step - length > within)
                    into[s] = found.step;
        };
        for (const PictureHoles<Sample>::Found& found : all)
        {
            auto sound = SoundTimes::Answer::None;
            if (found.clean || found.longerBy > found.step / 2)
            {
                const int64_t holeFrom = startNs + ticksToNs(found.from, timeScale);
                const int64_t holeTo = startNs + ticksToNs(found.to, timeScale);
                Between between;
                lengthsOfHoles.limit(holeFrom, holeTo, between);
                sound =
                    soundOver(m_soundPauses, holeFrom, holeTo, ticksToNs(found.longerBy, timeScale), between, nullptr);
            }
            const bool isLong = found.to - found.from > 2 * timeScale;
            if (m_soundElsewhere && isLong && found.clean && sound == SoundTimes::Answer::None)
                holeLengths(found, notRated);
            // (a filter that splits the track into two hands no mark on, so no hole is kept: the lengths are said)
            if (getPidFilter(i + 1) != nullptr &&
                (isLong ? sound != SoundTimes::Answer::Paused : sound == SoundTimes::Answer::RunsOn))
                continue;
            const bool waits = sound == SoundTimes::Answer::None && taken != nullptr && m_otherSound &&
                               (found.clean || (!isLong && found.longerBy > found.step / 2));
            std::map<size_t, std::pair<int64_t, int64_t>> waiting;
            // (which sound is muxed, and from which files, is not known yet when the file is opened; the looks a mux
            // job takes at it before the mux, which are not told of the other files, do not say it either)
            if (isLong && found.clean && (waits || ((taken == nullptr || !m_otherSound) && METADemuxer::jobOpen())))
                m_lengthsWait.insert(i);
            if (sound == SoundTimes::Answer::Paused)
            {
                pauseClosed = true;
                noteClosed(i + 1, ticksToNs(found.from, timeScale), ticksToNs(found.to, timeScale),
                           ticksToNs(found.longerBy, timeScale));
            }
            else if (isLong && !waits && (sound != SoundTimes::Answer::RunsOn || !found.clean))
                continue;
            const int64_t kind = found.clean ? MPEGStreamReader::LOSS_MARK_CLEAN : MPEGStreamReader::LOSS_MARK_UNEVEN;
            const auto mark = [&](const Sample& sample, const int64_t of)
            {
                // the decoding time as the presentation time less it, in 90 kHz ticks, 0 to 10 s
                const int64_t cto =
                    (std::max)((std::min)(pts[sample.index] - dts[sample.index], 10 * timeScale), int64_t{0});
                const int64_t lead =
                    (std::min)((std::max)(ticksToNs(cto, timeScale) * 9 / 100000, int64_t{0}), int64_t{10 * 90000});
                if (const auto earlier = m_waitingHoles.find(i + 1); !waits && earlier != m_waitingHoles.end())
                    for (WaitingHole& hole : earlier->second) hole.marks.erase(sample.index);
                (waits ? waiting : marks)[sample.index] = {of + kind + lead * MPEGStreamReader::LOSS_MARK_DTS,
                                                           ticksToNs(sample.pts, timeScale)};
            };
            // (and the step of the times around the first, for the reader to tell the rate they step at:
            // MPEGStreamReader::judgeMarkScale; under a key no sample has, holeRun)
            if (sound != SoundTimes::Answer::Paused)
            {
                if (found.step > 0)
                    (waits ? waiting : marks)
                        .emplace(SIZE_MAX,
                                 std::pair{MPEGStreamReader::LOSS_MARK_STEP, ticksToNs(found.step, timeScale)});
                for (const Sample& before : found.before) mark(before, MPEGStreamReader::LOSS_MARK_BEFORE);
                for (size_t a = 0; a < found.after.size(); ++a)
                    mark(found.after[a], a == 0 ? MPEGStreamReader::LOSS_MARK_AFTER : MPEGStreamReader::LOSS_MARK_TIME);
            }
            if (waits)
            {
                const int64_t firstNs = ticksToNs(*std::min_element(pts.begin(), pts.end()), timeScale);
                m_waitingHoles[i + 1].push_back({ticksToNs(found.from, timeScale) - firstNs,
                                                 ticksToNs(found.to, timeScale) - firstNs,
                                                 firstNs,
                                                 ticksToNs(found.longerBy, timeScale),
                                                 isLong,
                                                 found.before.empty() ? 0 : waiting.begin()->first,
                                                 std::move(waiting),
                                                 {}});
            }
            // (those of a long one that waits count once its sound has told: closed without it, they are said)
            if (found.clean || sound == SoundTimes::Answer::Paused)
                holeLengths(found, waits && isLong ? m_waitingHoles[i + 1].back().lengths : samples);
        }
        m_pictureHoles.push_back(std::move(lengthsOfHoles));
        // the rate of the track, which took a hole kept into the mean of its lengths: its pictures were timed too slow
        // (23.6 fps for 23.976 with a hole of three pictures in 8 s)
        notRated.insert(samples.begin(), samples.end());
        if (!notRated.empty())
            st->fps = fpsFromStts(evenedRuns(st->durationRuns, notRated), st->unitsPerSecond, pauseClosed);
        if (!marks.empty() || m_waitingHoles.count(i + 1) != 0)
            m_holeMarks[i + 1] = std::move(marks);
        if (!samples.empty())
            m_holeSamples[i] = std::move(samples);
    }
}

// The holes whose marks begin up to this sample: kept, or closed where the sound of another file pauses with them
void MovDemuxer::askOtherSound(const int pid, const size_t sample)
{
    const auto holes = m_waitingHoles.find(pid);
    if (holes == m_waitingHoles.end())
        return;
    for (auto& waiting = holes->second; !waiting.empty(); waiting.pop_front())
    {
        WaitingHole& hole = waiting.front();
        if (hole.first > sample)
            return;
        const auto sound = m_otherSound({hole.from, hole.to, hole.length});
        if (!hole.lengths.empty() && (sound == SoundTimes::Answer::Paused || sound == SoundTimes::Answer::RunsOn))
            m_holeSamples[pid - 1].insert(hole.lengths.begin(), hole.lengths.end());
        if (sound == SoundTimes::Answer::Paused)
            noteClosed(pid, hole.firstNs + hole.from, hole.firstNs + hole.to, hole.length);
        else if (!hole.onlyOver || sound == SoundTimes::Answer::RunsOn)
            // (holes a few pictures apart share samples: the mark of the later hole stands, and the step of the first)
            for (const auto& [index, mark] : hole.marks)
            {
                if (index == SIZE_MAX)
                    m_holeMarks[pid].emplace(index, mark);
                else
                    m_holeMarks[pid][index] = mark;
            }
    }
    if (m_lengthsWait.erase(pid - 1) != 0)
        pictureLengths();
}

// The marks of the samples of the chunk of a picture track with a hole (pictureHoles), where each begins in its data
void MovDemuxer::holeRun(const int trackIndex)
{
    const auto st = reinterpret_cast<MovTrack*>(tracks[trackIndex]);
    const auto marks = m_holeMarks.find(trackIndex + 1);
    const auto* data = dynamic_cast<const MovParsedH264TrackData*>(st->converter.get());
    if (marks == m_holeMarks.end() || data == nullptr)
        return;
    if (!data->sampleStarts().empty())
        askOtherSound(trackIndex + 1, data->sampleStarts().back().first);
    const int64_t at = m_handedBytes[trackIndex + 1];
    if (const auto step = marks->second.find(SIZE_MAX); step != marks->second.end())
    {
        m_lossJumps[trackIndex + 1].push_back(TimeJump{at, step->second.second, step->second.first, PES_MARK});
        marks->second.erase(step);
    }
    for (const auto& [sample, offset] : data->sampleStarts())
        if (const auto mark = marks->second.find(sample); mark != marks->second.end())
        {
            m_lossJumps[trackIndex + 1].push_back(
                TimeJump{at + static_cast<int64_t>(offset), mark->second.second, mark->second.first, PES_MARK});
            marks->second.erase(mark);
        }
}

// ** A LOST FRAGMENT IS A HOLE IN EVERY TRACK IT HELD. ** Each track fragment gives the decode time of its first
// sample (tfdt), but only text was timed by it: every picture and sound track was timed by counting its samples, so
// where a fragment was lost, the picture or the sound closed the hole and came early by it to the end, while the text
// kept its time: subtitles a second late, or picture and sound a second apart, with no word. A tfdt ahead of the
// samples before it by more than a sample and a half says the samples between are missing (in a whole file the two
// agree to the tick, as the decode time is the sum of the durations before). The sound now goes on after a gap of that
// length, as at a joint of a join (takeTimeGaps), and the picture at its own time from the first key picture after the
// hole, as after a loss in a transport stream (fragmentRun, MPEGStreamReader::addTimeJump); it is said once for each
// track. A join of such files is muxed straight on as before, and said so.
void MovDemuxer::fragmentHoles()
{
    static std::mutex warnedMtx;
    static std::set<std::string> warned;
    m_handedBytes.clear();
    m_runsHanded.clear();
    m_runBefore.clear();
    m_lossJumps.clear();
    // Whether the picture keeps its time after a hole: H.264, HEVC, VVC and AV1 by their reader (not through a filter,
    // which is set after the file is opened: this is done where its data are first read), a copied picture track by
    // the times of its fragments. Any other picture closes the hole, and where one of them lost a fragment, the sound
    // of the file closes its holes too, as before, so that the two stay together.
    bool picturesKeep = true;
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        if (st->kind == IOContextTrackType::VIDEO && !st->fragHoles.empty() && !keepsFragmentTimes(i))
            picturesKeep = false;
    }
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        if (st->fragHoles.empty() || st->unitsPerSecond == 0)
            continue;
        const bool keeps =
            m_fileIterator == nullptr && (st->kind == IOContextTrackType::AUDIO ? picturesKeep : keepsFragmentTimes(i));
        if (m_fileIterator == nullptr)
            m_timeGaps.erase(i + 1);  // the file read again: its gaps are given once
        int64_t moovTicks = 0;        // the samples of the moov, before those of the fragments
        moovTicks += lengthOfTable(st);
        int64_t firstAtNs = 0;
        int64_t lostNs = 0;
        for (const auto& [run, step] : st->fragHoles)
        {
            const size_t sample = run < st->fragRunFirst.size() ? st->fragRunFirst[run] : st->fragDur.size();
            int64_t before = moovTicks;
            for (size_t k = 0; k < sample && k < st->fragDur.size(); ++k) before += st->fragDur[k];
            // on the reader's clock, which the gaps before it moved on
            const int64_t atNs = ticksToNs(before, st->unitsPerSecond) + lostNs;
            const int64_t gapNs = ticksToNs(step, st->unitsPerSecond);
            if (lostNs == 0)
                firstAtNs = atNs;
            if (keeps && st->kind == IOContextTrackType::AUDIO)
                m_timeGaps[i + 1].emplace_back(atNs, gapNs);
            lostNs += gapNs;
        }
        {
            const std::lock_guard<std::mutex> lock(warnedMtx);
            if (traceWarnings::silent || !warned.insert(m_fileName + "|" + std::to_string(i + 1)).second)
                continue;
        }
        LTRACE(LT_WARN, 2,
               "Warning: track " << i + 1 << " of " << m_fileName << " lacks " << st->fragHoles.size()
                                 << (st->fragHoles.size() == 1 ? " fragment" : " fragments") << ", the first before "
                                 << floatToTime(static_cast<double>(firstAtNs) / 1e9, ',') << ", " << lostNs / 1000000
                                 << " ms in all. "
                                 << (keeps ? "The track goes on at its own time after each."
                                           : "Its samples after each are muxed straight on, that much earlier than "
                                             "the file's times."));
    }
}

// A picture track that keeps its time after a lost fragment (fragmentHoles)
bool MovDemuxer::keepsFragmentTimes(const int index) const
{
    const auto st = reinterpret_cast<const MovTrack*>(tracks[index]);
    if (m_pidFilters.find(index + 1) != m_pidFilters.end())
        return false;
    if (dynamic_cast<const MovParsedVideoCopyData*>(st->converter.get()))
        return true;
    return takesLossMarks(st);
}

// ** AND SO DO VVC AND AV1. ** Their readers counted their pictures, and a picture track of either that lost a
// fragment closed the hole, with the sound, while the text kept its time: the text then stood late against both by what
// was lost. The H.264, HEVC, VVC and AV1 readers take the marks of fragmentRun: they go on at the time of the run
// after a hole.
bool MovDemuxer::takesLossMarks(const MovTrack* st)
{
    return st->converter != nullptr && (dynamic_cast<const MovParsedH264TrackData*>(st->converter.get()) != nullptr ||
                                        dynamic_cast<const MovParsedAV1TrackData*>(st->converter.get()) != nullptr);
}

// A run of a picture track with a lost fragment is handed on (chunk: its place among the chunks of the track): the
// time of the run before a hole, of the run after it and of the runs up to 10 s on are handed to the reader where each
// begins in its data, as the PES times of a transport stream are after a loss (TSDemuxer::noteVideoLoss)
void MovDemuxer::fragmentRun(const int trackIndex, const size_t chunk)
{
    const auto st = reinterpret_cast<MovTrack*>(tracks[trackIndex]);
    const int pid = trackIndex + 1;
    if (m_fileIterator != nullptr || st->kind != IOContextTrackType::VIDEO || st->unitsPerSecond == 0 ||
        !takesLossMarks(st))
        return;
    const size_t moovChunks = st->chunkStarts.size() - st->fragRunFirst.size();
    if (chunk < moovChunks || chunk - moovChunks >= st->fragRunFirst.size())
        return;
    const size_t run = chunk - moovChunks;
    const size_t sample = st->fragRunFirst[run];
    if (sample >= st->fragDts.size() || sample >= st->fragCto.size())
        return;
    const int64_t ptsNs = ticksToNs(st->fragDts[sample] + st->fragCto[sample], st->unitsPerSecond);
    // the decoding time as the presentation time less it, in 90 kHz ticks, 0 to 10 s
    const int64_t cto = (std::max)((std::min)(st->fragCto[sample], int64_t{10} * st->unitsPerSecond), int64_t{0});
    const int64_t lead =
        (std::min)((std::max)(ticksToNs(cto, st->unitsPerSecond) * 9 / 100000, int64_t{0}), int64_t{10 * 90000}) *
        MPEGStreamReader::LOSS_MARK_DTS;
    const int64_t at = m_handedBytes[pid];
    RunAt& follow = m_runBefore[pid];
    std::vector<TimeJump>& jumps = m_lossJumps[pid];
    const auto holeAt = [st](const size_t r)
    { return std::any_of(st->fragHoles.begin(), st->fragHoles.end(), [r](const auto& h) { return h.first == r; }); };
    if (holeAt(run + 1))
        jumps.push_back(TimeJump{at, ptsNs, MPEGStreamReader::LOSS_MARK_BEFORE + lead, PES_MARK});
    if (holeAt(run))
    {
        jumps.push_back(TimeJump{at, ptsNs, MPEGStreamReader::LOSS_MARK_AFTER + lead, PES_MARK});
        follow.followNs = ptsNs + 10000000000LL;
    }
    else if (follow.followNs >= 0 && ptsNs <= follow.followNs)
        jumps.push_back(TimeJump{at, ptsNs, MPEGStreamReader::LOSS_MARK_TIME + lead, PES_MARK});
    else
        follow.followNs = -1;
}

// The steps at the end of each moov, in this order: edit lists far from the start, leading delays, edit lists
// played in parts, first edit media times, the video lead, first edit durations, tracks without an edit list
void MovDemuxer::endOfMoov()
{
    dropFarEdits();
    applyLeadingDelays();
    warnPlayedParts();
    applyEditMediaTimes();
    findVideoLead();
    applyEditDurations();
    startsWithoutEditList();
}

void MovDemuxer::dropFarEdits()
{
    // An edit list that starts a track, or starts in its media, more than 100 days from the start belongs to no
    // recording, and its times ran past 64 bits on their way through the mux: such a track's edit list is ignored, none
    // of its times are used.
    static constexpr int64_t FAR_NS = 100LL * 86400 * 1000000000;
    const auto farIn = [this](const int32_t track, const int64_t mediaTime)
    {
        if (track <= 0 || track > num_tracks)
            return false;
        const int64_t ns = ticksToNs(mediaTime, reinterpret_cast<MovTrack*>(tracks[track - 1])->unitsPerSecond);
        return ns > FAR_NS || ns < -FAR_NS;
    };
    std::set<int32_t> far;
    for (const auto& [track, units] : m_emptyEditUnits)
        if (m_timescale != 0 && ticksToNs(units, m_timescale) > FAR_NS)
            far.insert(track);
    for (const auto& [track, mediaTime] : m_editMediaTime)
        if (farIn(track, mediaTime))
            far.insert(track);
    for (const auto& [track, edits] : m_playedEdits)
        for (const auto& edit : edits)
            if (farIn(track, edit.second))
                far.insert(track);
    static std::mutex farMtx;
    static std::set<std::string> farWarned;  // a job opens a file more than once
    for (const int32_t track : far)
    {
        m_emptyEditUnits.erase(track);
        m_editMediaTime.erase(track);
        m_editDuration.erase(track);
        m_playedEdits.erase(track);
        const std::lock_guard<std::mutex> lock(farMtx);
        if (!traceWarnings::silent && farWarned.insert(m_fileName + "|" + std::to_string(track)).second)
            LTRACE(LT_WARN, 2,
                   "Warning: the edit list of track " << track << " of " << m_fileName
                                                      << " gives a time more than 100 days from the start. It is "
                                                         "ignored.");
    }
}

void MovDemuxer::applyLeadingDelays()
{
    // The start delays of the edit lists, now that the movie header has been read wherever it stood (readElst).
    for (const auto& [track, units] : m_emptyEditUnits)
    {
        if (m_timescale == 0)
            THROW(ERR_MOV_PARSE, "MP4/MOV error: an edit list (elst) delays track #"
                                     << track << ", but the movie has no movie header (mvhd) to time it with")
        m_trackStartNs[track] = ticksToNs(units, m_timescale);
    }
    m_emptyEditUnits.clear();
}

void MovDemuxer::warnPlayedParts()
{
    // An edit list can play a track in parts: 0 to 5 s and then 10 to 15 s. Only where the first part starts is
    // used, so the output holds the track from there to its end, the parts left out as well, and nothing said so.
    // Parts that follow on from each other are one part.
    for (const auto& [track, edits] : m_playedEdits)
    {
        if (edits.size() < 2 || track <= 0 || track > num_tracks || m_timescale == 0)
            continue;
        const auto st = reinterpret_cast<MovTrack*>(tracks[track - 1]);
        if (st->unitsPerSecond == 0)
            continue;
        bool parts = false;
        for (size_t k = 1; k < edits.size(); ++k)
        {
            // (a part longer than 2^62 ticks is as long as one of 2^62 for this)
            const int64_t part = (std::max)(
                (std::min)(scaleTicks(edits[k - 1].first, st->unitsPerSecond, m_timescale), int64_t{1} << 62),
                -(int64_t{1} << 62));
            const int64_t end = edits[k - 1].second + part;
            if (std::llabs(edits[k].second - end) > st->unitsPerSecond / 100)
                parts = true;
        }
        static std::mutex partsMtx;
        static std::set<std::string> partsWarned;  // a job opens a file more than once
        const std::lock_guard<std::mutex> lock(partsMtx);
        if (parts && !traceWarnings::silent && partsWarned.insert(m_fileName + "|" + std::to_string(track)).second)
            LTRACE(LT_WARN, 2,
                   "Warning: the edit list of track " << track << " of " << m_fileName << " plays " << edits.size()
                                                      << " parts of it. tsMuxeR takes the track from where the first "
                                                         "part starts to its end, the parts left out as well.");
    }
    m_playedEdits.clear();
}

void MovDemuxer::applyEditMediaTimes()
{
    // An audio track's edit list start in its own time scale, in nanoseconds, for a Matroska output's CodecDelay. It
    // was not read, so the priming came out as sound at the start of the track.
    for (const auto& [track, mediaTime] : m_editMediaTime)
    {
        if (track > 0 && track <= num_tracks)
            reinterpret_cast<MovTrack*>(tracks[track - 1])->editMediaTime = mediaTime;
        if (track > 0 && track <= num_tracks && tracks[track - 1]->kind == IOContextTrackType::VIDEO)
            m_videoMediaTime[track] = mediaTime;
        if (track <= 0 || track > num_tracks || tracks[track - 1]->kind != IOContextTrackType::AUDIO)
            continue;
        const auto st = reinterpret_cast<MovTrack*>(tracks[track - 1]);
        if (st->unitsPerSecond > 0)
            m_codecDelayNs[track] = ticksToNs(mediaTime, st->unitsPerSecond);
    }
    m_editMediaTime.clear();
}

void MovDemuxer::findVideoLead()
{
    // ** THE PRE-ROLL OF A CUT FILE'S VIDEO. ** A file cut without re-encoding starts its video at the key frame before
    // the cut, and its edit lists start every track at the cut: the video's edit list skips the pictures before it, and
    // the sound's edit list skips the sound before it and the encoder's priming. The video reader times the pictures
    // from the first one in the file, so it keeps those pictures, and moving the sound back by its whole edit list
    // start put it that far early against them (500 ms for a cut 0.5 s after a key frame). What the video's edit list
    // skips beyond its own first composition offset (which the video reader's timing already accounts for) is that
    // pre-roll: the sound is moved back by its edit list start less the pre-roll.
    // A video track whose samples begin only in fragments has no composition offsets yet; fragmentStartDelays sets
    // the lead to 0 for it.
    m_videoLeadNs = 0;
    m_videoLeadTrack = 0;
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        if (st->kind != IOContextTrackType::VIDEO || st->editMediaTime <= 0 || st->unitsPerSecond <= 0)
            continue;
        m_videoLeadTrack = i + 1;
        // signed, as below: read unsigned, a first offset of -1024 (a cut file written with negative composition
        // offsets) left no pre-roll, and the sound came 500 ms early
        int64_t firstOffset =
            st->offsetRuns.empty()
                ? 0
                : static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(st->offsetRuns[0].duration)));
        // ** H.264 THAT BEGINS INSIDE AN OPEN GROUP. ** A cut whose first sample is an I picture with B pictures shown
        // before it (a recording cut from a broadcast) has an edit list that starts at the I picture. The H.264
        // reader shows those B pictures first, as it does in a transport stream (H264StreamReader::
        // leadingPicturesOfFirst), so the picture starts with the earliest of them: the sound, timed from the I
        // picture, came early by them (125 ms for three at 24 fps). Measured from the earliest picture of the first
        // group, as for a Matroska file. H.264 only: an HEVC MP4 cut so is in step as it is (measured); VVC was not.
        if (dynamic_cast<const MovParsedH264TrackData*>(st->converter.get()) &&
            !dynamic_cast<const MovParsedH265TrackData*>(st->converter.get()) &&
            !dynamic_cast<const MovParsedH266TrackData*>(st->converter.get()) && !st->offsetRuns.empty() &&
            !st->durationRuns.empty() && st->syncSamples.size() > 1 && st->syncSamples.front() == 1)
        {
            const uint32_t groupEnd = (std::min)(st->syncSamples[1] - 1, 600u);  // samples of the first group
            int64_t dts = 0, earliest = firstOffset;
            size_t sttsAt = 0, cttsAt = 0;
            uint32_t sttsLeft = st->durationRuns[0].count, cttsLeft = st->offsetRuns[0].count;
            for (uint32_t n = 0; n < groupEnd; ++n)
            {
                if (sttsLeft == 0 || cttsLeft == 0)
                    break;
                const int64_t cto =
                    static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(st->offsetRuns[cttsAt].duration)));
                earliest = (std::min)(earliest, dts + cto);
                dts += st->durationRuns[sttsAt].duration;
                if (--sttsLeft == 0 && ++sttsAt < st->durationRuns.size())
                    sttsLeft = st->durationRuns[sttsAt].count;
                if (--cttsLeft == 0 && ++cttsAt < st->offsetRuns.size())
                    cttsLeft = st->offsetRuns[cttsAt].count;
            }
            firstOffset = earliest;
        }
        const int64_t lead = st->editMediaTime - firstOffset;
        if (lead > 0)
            m_videoLeadNs = ticksToNs(lead, st->unitsPerSecond);
        break;  // the first video track times the file
    }
}

void MovDemuxer::applyEditDurations()
{
    for (const auto& [track, duration] : m_editDuration)
        if (track > 0 && track <= num_tracks && m_timescale > 0)
        {
            const auto st = reinterpret_cast<MovTrack*>(tracks[track - 1]);
            st->editDuration = scaleTicks(duration, st->unitsPerSecond, m_timescale);
        }
    m_editDuration.clear();
}

void MovDemuxer::startsWithoutEditList()
{
    // A track with no edit list is shown from the composition time of its first sample (ISO/IEC 14496-12, 8.6.6): a
    // video track whose pictures are reordered starts that much after a track that has no reordering. That was not
    // counted, so the sound of such a file, 80 to 120 ms in the files measured, came early. A track whose edit list
    // starts it is timed by that list, as before; a fragmented track's samples are timed in fragmentStartDelays.
    for (int i = 0; i < num_tracks; ++i)
    {
        const auto st = reinterpret_cast<MovTrack*>(tracks[i]);
        if (st->hasEditList || st->offsetRuns.empty() || st->unitsPerSecond == 0 || st->chunkStarts.empty())
            continue;
        const auto first =
            static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(st->offsetRuns[0].duration)));
        if (first != 0)
            m_trackStartNs[i + 1] = ticksToNs(first, st->unitsPerSecond);
    }
}

int64_t MovDemuxer::getFileDurationNano() const { return fileDuration; }

// A box or sample entry type as its four letters (MKTAG order: the first letter in the lowest byte)
static std::string fourccText(const uint32_t tag)
{
    std::string text;
    for (int i = 0; i < 4; ++i)
    {
        const auto c = static_cast<char>(tag >> (8 * i) & 0xFF);
        text += c >= 0x20 && c < 0x7F ? c : '?';
    }
    return text;
}

// An mp4a track: the AAC codec defaults are set from the fields of its sample entry, so that a usable ADTS header
// can be built even if no esds box is found; an esds box read after them refines them
static void seedAacDefaults(MovTrack* st)
{
    if (st->converter)
    {
        auto* audioData = dynamic_cast<MovParsedAudioTrackData*>(st->converter.get());
        if (audioData && audioData->isAAC)
            audioData->initAACDefaults();
    }
}

// The VVC configuration box is a full box: a version and flags come before the VvcDecoderConfigurationRecord (ISO/IEC
// 14496-15, 11.2.4.2), which an avcC or hvcC does not have
int MovDemuxer::readVvcC(BoxHeader atom)
{
    if (atom.size < 4)
        return -1;
    readBE32();  // version and flags
    atom.size -= 4;
    return replaceCodecPrivate(atom);
}

// An ISO meta box: a full box holding a handler and, for iTunes style metadata, an ilst. QuickTime's own meta box,
// with no version and flags, holds keys this reader does not use and is stepped over.
int MovDemuxer::readMeta(BoxHeader atom)
{
    if (atom.size < 4)
        return 0;
    if (readBE32() != 0)
    {
        skipAhead(atom.size - 4);
        return 0;
    }
    BoxHeader inner = atom;
    inner.offset += 4;
    inner.size -= 4;
    // Its handler (mdir) has a component type of 0, which readHdlr takes for an ISO file; a QuickTime file
    // holding an ISO meta box stays a QuickTime file
    const int wasIsom = m_isomBrand;
    const int rez = readChildBoxes(inner);
    m_isomBrand = wasIsom;
    return rez;
}

int MovDemuxer::readIlst(BoxHeader atom)
{
    m_inIlst = true;
    m_itunesStyle = 1;
    const int rez = readChildBoxes(atom);
    m_itunesStyle = 0;
    m_inIlst = false;
    return rez;
}

// ilst covr: a data box (size, 'data', type, locale) with the picture
int MovDemuxer::readCovr(BoxHeader atom)
{
    if (atom.size < 16 || atom.size > (64 << 20))
    {
        skipAhead(atom.size);
        return 0;
    }
    const uint32_t size = readBE32();
    const uint32_t tag = readLE32();
    if (tag != MKTAG('d', 'a', 't', 'a') || size < 16 || size > atom.size)
    {
        skipAhead(atom.size - 8);
        return 0;
    }
    m_coverType = readBE32();
    readBE32();  // locale
    m_cover.resize(size - 16);
    readInto(m_cover.data(), static_cast<int>(m_cover.size()));
    skipAhead(atom.size - size);
    return 0;
}

// Nero chapters (udta/chpl): version, flags, for version 1 four more bytes, a count, then for each chapter its start in
// units of 100 ns and its title, counted
int MovDemuxer::readChpl(BoxHeader atom)
{
    const int64_t end = m_processedBytes + atom.size;
    if (atom.size < 5)
    {
        skipAhead(atom.size);
        return 0;
    }
    const int version = readByte();
    readBE24();
    if (version == 1)
        readBE32();
    const int count = readByte();
    for (int i = 0; i < count && m_processedBytes + 9 <= end; ++i)
    {
        const int64_t start = static_cast<int64_t>(readBE64());
        const int len = readByte();
        if (m_processedBytes + len > end)
            break;
        std::string title(static_cast<size_t>(len), '\0');
        readInto(reinterpret_cast<uint8_t*>(title.data()), len);
        // A title holds at most 255 bytes, and a writer cuts a longer one there, inside a character or not
        title.resize(wholeUtf8(title.data(), title.size()));
        m_chplChapters.emplace_back(start * 100, title);
    }
    skipAhead(end - m_processedBytes);
    return 0;
}

// tref/chap: the tracks that hold this track's chapters as text samples. They are chapter titles, not a subtitle track.
int MovDemuxer::readTrefChap(BoxHeader atom)
{
    for (int64_t i = 0; i + 4 <= atom.size; i += 4) m_chapterTrackIds.push_back(readBE32());
    skipAhead(atom.size % 4);
    return 0;
}

// What a video sample entry says about its colours and its pixels, for a Matroska output: the muxer takes it where the
// stream itself says nothing (srccolour, srcdisplay, as from a Matroska source).
//   colr nclx (ISO/IEC 14496-12): primaries, transfer and matrix (16 bits each), then the full range flag
//   colr nclc (QuickTime): the same without the flag; an ICC profile (prof, rICC) is not read
//   mdcv: three display primaries (x, y in units of 0.00002), the white point, the most and the least luminance
//         (units of 0.0001 cd/m2), as in the mastering display SEI
//   clli, and QuickTime's CoLL with a version and flags first: the most and the average light level
//   pasp: the horizontal and vertical spacing of the pixels
//   vpcC (VP codec configuration, version 1): profile, level, bit depth, chroma subsampling and the full range flag,
//         then primaries, transfer and matrix (8 bits each); a VP9 stream itself carries no primaries or transfer
int MovDemuxer::readColour(BoxHeader atom)
{
    if (num_tracks < 1)
        return 0;
    const auto st = reinterpret_cast<MovTrack*>(tracks[num_tracks - 1]);
    if (st->kind != IOContextTrackType::VIDEO)
        return 0;
    auto& c = st->colour;
    const auto put = [&c](const char* key, const double value)
    {
        std::ostringstream text;  // six significant digits
        text << value;
        c[key] = text.str();
    };
    switch (atom.type)
    {
    case MKTAG('c', 'o', 'l', 'r'):
    {
        if (atom.size < 10)
            return 0;
        const uint32_t type = readLE32();
        if (type != MKTAG('n', 'c', 'l', 'x') && type != MKTAG('n', 'c', 'l', 'c'))
            return 0;
        const int primaries = readBE16();
        const int transfer = readBE16();
        const int matrix = readBE16();
        // 2 (unspecified) says nothing, and Matroska takes the same numbers (ISO/IEC 23091-2)
        if (primaries != 2)
            put("p", primaries);
        if (transfer != 2)
            put("t", transfer);
        if (matrix != 2)
            put("m", matrix);
        if (type == MKTAG('n', 'c', 'l', 'x') && atom.size >= 11)
            put("r", readByte() & 0x80 ? 2 : 1);  // Matroska: 1 limited (broadcast), 2 full
        return 0;
    }
    case MKTAG('m', 'd', 'c', 'v'):
    {
        if (atom.size < 24)
            return 0;
        std::pair<double, double> xy[3];
        for (auto& [x, y] : xy)
        {
            x = readBE16() / 50000.0;
            y = readBE16() / 50000.0;
        }
        const double wx = readBE16() / 50000.0;
        const double wy = readBE16() / 50000.0;
        const double lmax = readBE32() / 10000.0;
        const double lmin = readBE32() / 10000.0;
        if (lmax <= 0)
            return 0;
        // The order of the three primaries is the writer's (the SEI suggests green, blue, red); told apart by where
        // they lie: red has the largest x, green the largest y of the other two
        int r = 0;
        for (int i = 1; i < 3; ++i)
            if (xy[i].first > xy[r].first)
                r = i;
        int g = r == 0 ? 1 : 0;
        for (int i = 0; i < 3; ++i)
            if (i != r && xy[i].second > xy[g].second)
                g = i;
        const int b = 3 - r - g;
        put("rx", xy[r].first);
        put("ry", xy[r].second);
        put("gx", xy[g].first);
        put("gy", xy[g].second);
        put("bx", xy[b].first);
        put("by", xy[b].second);
        put("wx", wx);
        put("wy", wy);
        put("lmax", lmax);
        put("lmin", lmin);
        return 0;
    }
    case MKTAG('C', 'o', 'L', 'L'):
    case MKTAG('c', 'l', 'l', 'i'):
    {
        if (atom.type == MKTAG('C', 'o', 'L', 'L'))
        {
            if (atom.size < 8)
                return 0;
            readBE32();  // version, flags
        }
        else if (atom.size < 4)
            return 0;
        const int cll = readBE16();
        const int fall = readBE16();
        if (cll)
            put("cll", cll);
        if (fall)
            put("fall", fall);
        return 0;
    }
    case MKTAG('p', 'a', 's', 'p'):
        if (atom.size < 8)
            return 0;
        st->paspH = readBE32();
        st->paspV = readBE32();
        return 0;
    case MKTAG('v', 'p', 'c', 'C'):
    {
        if (atom.size < 10 || readByte() != 1)
            return 0;
        readBE24();  // flags
        readByte();  // profile
        readByte();  // level
        const int depthChromaRange = readByte();
        const int primaries = readByte();
        const int transfer = readByte();
        const int matrix = readByte();
        if (c.find("p") == c.end() && primaries != 2)  // a colr box says it too, and says more (the range)
            put("p", primaries);
        if (c.find("t") == c.end() && transfer != 2)
            put("t", transfer);
        if (c.find("m") == c.end() && matrix != 2)
            put("m", matrix);
        if (c.find("r") == c.end())
            put("r", depthChromaRange & 1 ? 2 : 1);
        return 0;
    }
    default:
        return 0;
    }
}

std::string MovDemuxer::getTitle()
{
    const auto it = metaData.find("nam");
    return it != metaData.end() ? it->second : std::string();
}

std::vector<AVChapter> MovDemuxer::getChapters()
{
    // Nero chapters count in one byte, so a writer that writes both lists cuts them at 255 and the chapter track holds
    // them all: of 300 chapters 255 were kept. The longer list is taken.
    //
    // At equal counts the Nero list was taken, also where its titles were cut at 255 bytes and the chapter track holds
    // them whole. The chapter track is taken now where it holds the same chapters: each Nero title is the start of the
    // chapter track's title at the same place. The times stay those of the Nero list for the chapters it holds: a
    // chapter track has no gap before its first sample, and a writer stretches that sample back to 0, so a first
    // chapter at 5 s came out at 0 once the chapter track was the longer list.
    std::vector<AVChapter> out = m_chplChapters;
    std::vector<AVChapter> track = chapterTrackChapters();
    const auto sameChapter = [](const AVChapter& nero, const AVChapter& t)
    { return t.cTitle.compare(0, nero.cTitle.size(), nero.cTitle) == 0; };
    if (!track.empty() &&
        (track.size() > out.size() ||
         (track.size() == out.size() && std::equal(out.begin(), out.end(), track.begin(), sameChapter))))
    {
        for (size_t i = 0; i < out.size(); ++i)
            if (sameChapter(out[i], track[i]))
                track[i].start = out[i].start;
        out = std::move(track);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The chapters of a QuickTime chapter track (tref chap), for a file without Nero chapters: each sample is one chapter,
// starting at the sample's time, its title a 16-bit length and the text (QuickTime text and 3GPP timed text alike).
// Read by the sample tables with a reader of its own, as the demux may be under way.
std::vector<AVChapter> MovDemuxer::chapterTrackChapters() const
{
    const MovTrack* sc = nullptr;
    for (int i = 0; i < num_tracks && !sc; ++i)
    {
        const auto st = reinterpret_cast<const MovTrack*>(tracks[i]);
        if (st->trackId &&
            std::find(m_chapterTrackIds.begin(), m_chapterTrackIds.end(), st->trackId) != m_chapterTrackIds.end())
            sc = st;
    }
    if (!sc || sc->unitsPerSecond == 0 || sc->chunkStarts.empty() || sc->chunkRuns.empty())
        return {};
    File f;
    if (!f.open(m_fileName.c_str(), File::ofRead))
        return {};
    std::vector<AVChapter> out;
    size_t sample = 0;
    size_t sttsIndex = 0;
    uint32_t sttsUsed = 0;
    int64_t time = 0;
    size_t samples = sc->sampleSizes.size();  // a size for every sample, or for all of them, and the count from stts
    if (sc->oneSampleSize)
    {
        samples = 0;
        for (const auto& e : sc->durationRuns) samples += e.count;
    }
    for (size_t chunk = 0; chunk < sc->chunkStarts.size() && sample < samples && out.size() < 10000; ++chunk)
    {
        size_t entry = 0;  // the stsc entry this chunk falls under (chunks count from 1)
        while (entry + 1 < sc->chunkRuns.size() && sc->chunkRuns[entry + 1].first <= chunk + 1) ++entry;
        int64_t pos = sc->chunkStarts[chunk];
        for (unsigned n = 0; n < sc->chunkRuns[entry].count && sample < samples; ++n, ++sample)
        {
            const uint32_t size = sc->oneSampleSize ? sc->oneSampleSize : sc->sampleSizes[sample];
            uint8_t buf[2 + 1024];
            const auto want = static_cast<int>((std::min)(size, static_cast<uint32_t>(sizeof(buf))));
            std::string title;
            if (size >= 2 && f.seek(pos, File::SeekMethod::smBegin) != -1 && f.read(buf, want) == want)
            {
                const int len = (std::min)(buf[0] << 8 | buf[1], want - 2);
                // a title over 1024 bytes is cut to a whole character
                const bool cut = (buf[0] << 8 | buf[1]) > len;
                if (len >= 2 && buf[2] == 0xFE && buf[3] == 0xFF)  // UTF-16, big endian by its byte order mark
                    title = UtfConverter::toUtf8(buf + 4, static_cast<size_t>(len - 2) & ~size_t{1},
                                                 UtfConverter::SourceFormat::sfUTF16be);
                else
                    title.assign(reinterpret_cast<const char*>(buf + 2),
                                 cut ? wholeUtf8(reinterpret_cast<const char*>(buf + 2), static_cast<size_t>(len))
                                     : static_cast<size_t>(len));
            }
            diagReport::addName(title, "chapter name");
            out.emplace_back(ticksToNs(time, sc->unitsPerSecond), title);
            pos += size;
            while (sttsIndex < sc->durationRuns.size() && sttsUsed >= sc->durationRuns[sttsIndex].count)
            {
                ++sttsIndex;
                sttsUsed = 0;
            }
            if (sttsIndex < sc->durationRuns.size())
            {
                time += sc->durationRuns[sttsIndex].duration;
                ++sttsUsed;
            }
        }
    }
    return out;
}

// The cover picture of an ilst, as a Matroska AttachedFile element (RFC 9559, 5.1.6), the form a Matroska output takes
// the attachments of its sources in
std::vector<std::vector<uint8_t>> MovDemuxer::getPassThroughAttachments()
{
    if (m_cover.empty())
        return {};
    // By the data type of the covr, or by the picture's own first bytes where the type says nothing
    const bool png = m_coverType == 14 || (m_cover.size() > 4 && memcmp(m_cover.data(), "\x89PNG", 4) == 0);
    const bool bmp = !png && (m_coverType == 27 || (m_cover.size() > 2 && memcmp(m_cover.data(), "BM", 2) == 0));
    const auto element = [](std::vector<uint8_t>& out, const uint32_t id, const uint8_t* data, const size_t size)
    {
        for (int i = id > 0xFFFFFF ? 3 : id > 0xFFFF ? 2 : id > 0xFF ? 1 : 0; i >= 0; --i)
            out.push_back(static_cast<uint8_t>(id >> (8 * i)));
        out.push_back(0x01);  // an eight byte size
        for (int i = 6; i >= 0; --i) out.push_back(static_cast<uint8_t>(static_cast<uint64_t>(size) >> (8 * i)));
        out.insert(out.end(), data, data + size);
    };
    std::vector<uint8_t> body;
    const std::string name = png ? "cover.png" : bmp ? "cover.bmp" : "cover.jpg";
    const std::string mime = png ? "image/png" : bmp ? "image/bmp" : "image/jpeg";
    element(body, 0x466E, reinterpret_cast<const uint8_t*>(name.data()), name.size());  // FileName
    element(body, 0x4660, reinterpret_cast<const uint8_t*>(mime.data()), mime.size());  // FileMediaType
    element(body, 0x465C, m_cover.data(), m_cover.size());                              // FileData
    uint64_t uid = 1469598103934665603ULL;  // FNV-1a of the picture: the same file gives the same UID
    for (const uint8_t c : m_cover) uid = (uid ^ c) * 1099511628211ULL;
    uint8_t uidBytes[8];
    for (int i = 0; i < 8; ++i) uidBytes[i] = static_cast<uint8_t>(uid >> (8 * (7 - i)));
    element(body, 0x46AE, uidBytes, 8);  // FileUID
    std::vector<uint8_t> attached;
    element(attached, 0x61A7, body.data(), body.size());  // AttachedFile
    return {attached};
}

double MovDemuxer::getTrackFps(const uint32_t trackId)
{
    // Bounds checked, as MatroskaDemuxer::getTrackFps is, and as getTrackCodecPrivate a few
    // hundred lines above already is. A subTrack stream is identified by a SUB-PID,
    // (pid << 16) + subTrack, so an unchecked tracks[trackId - 1] reads tens of thousands of
    // entries past the end and takes the process with it.
    //
    // That is reachable without any of this being unusual: an mp4 whose video track holds a
    // merged Dolby Vision picture, read back with subTrack= and no fps= on the line, crashed
    // 2.18.4 and 2.18.5 with an access violation.
    if (trackId == 0 || static_cast<int>(trackId) > num_tracks)
        return 0.0;
    const auto st = reinterpret_cast<MovTrack*>(tracks[trackId - 1]);
    return st->fps;
}

// The stts of the track as it stands, in its time scale; the frame is the length most of its samples have. A fragmented
// file (no stts) gives none.
bool MovDemuxer::getTrackSteps(const uint32_t trackId, TrackSteps& steps)
{
    if (trackId == 0 || static_cast<int>(trackId) > num_tracks)
        return false;
    const auto st = reinterpret_cast<MovTrack*>(tracks[trackId - 1]);
    if (st->durationRuns.empty() || st->unitsPerSecond == 0 || st->fps <= 0)
        return false;
    std::map<int64_t, uint64_t> samplesOf;
    std::vector<std::pair<int64_t, int64_t>> runs;
    for (const auto& e : st->durationRuns)
    {
        if (e.count == 0)
            continue;
        runs.emplace_back(e.count, e.duration);
        samplesOf[e.duration] += e.count;
    }
    if (runs.empty())
        return false;
    steps.frame = std::max_element(samplesOf.begin(), samplesOf.end(),
                                   [](const auto& a, const auto& b) { return a.second < b.second; })
                      ->first;
    if (steps.frame <= 0 ||
        std::fabs(st->fps * static_cast<double>(steps.frame) / static_cast<double>(st->unitsPerSecond) - 1.0) > 0.001)
        return false;
    steps.tolerance = 1;
    steps.edgesFree = true;
    steps.parts.push_back(std::move(runs));
    return true;
}

void MovDemuxer::setFileIterator(FileNameIterator* itr) { m_fileIterator = itr; }

// ** THE BOX LAYER. ** Box framing, the walk over the child boxes of a box, and the reader of each box type.

// The language of a media header into lang (three letters and a zero); false where it gives none
static bool mediaLanguage(const unsigned code, std::string& lang)
{
    char letters[3];
    if (code > 138)
    {
        for (int i = 0; i < 3; ++i)
        {
            const unsigned letter = ((code >> (10 - 5 * i)) & 0x1F) + 0x60;
            if (letter < 'a' || letter > 'z')
                return false;
            letters[i] = static_cast<char>(letter);
        }
    }
    else
    {
        const char* known = macLanguageLetters(code);
        if (known[0] == 0)
            return false;
        memcpy(letters, known, 3);
    }
    lang.assign(letters, 3);
    return true;
}

// The type of a box as its four bytes, as they are
static std::string boxTypeText(const uint32_t type)
{
    std::string text;
    for (int i = 0; i < 4; ++i) text += static_cast<char>(type >> (8 * i) & 0xFF);
    return text;
}

// a + b, at the 64-bit limits where it runs past them
static int64_t addSaturated(const int64_t a, const int64_t b)
{
    if (b > 0 && a > INT64_MAX - b)
        return INT64_MAX;
    if (b < 0 && a < INT64_MIN - b)
        return INT64_MIN;
    return a + b;
}

// The private bytes of a track become data; handed to its reader where told to
static void setCodecPrivate(MovTrack* st, const std::vector<uint8_t>& data, const bool hand)
{
    st->codecPrivate = data;
    st->codecPrivateGiven = true;
    if (hand && st->converter)
        st->converter->setPrivData(st->codecPrivate.data(), st->codecPrivateSize());
}

// The reader of a track's samples becomes reader, which the track then owns
static void setTrackReader(MovTrack* st, ParsedTrackPrivData* reader) { st->converter.reset(reader); }

// The count of a table: false where the box cannot hold that many entries of entrySize bytes (left: what the box has
// after the count, negative where the count itself was read past it; the division rounds toward 0)
static bool tableFits(const uint32_t count, const int64_t left, const int64_t entrySize)
{
    return static_cast<int64_t>(count) <= left / entrySize;
}

MovTrack* MovDemuxer::latestTrack() const
{
    return num_tracks > 0 ? reinterpret_cast<MovTrack*>(tracks[num_tracks - 1]) : nullptr;
}

void MovDemuxer::readHeaders()
{
    m_headerWalkEnd = 0;
    m_walkStopped = false;
    m_boxDepth = 0;
    m_inTrak = false;
    m_inIlst = false;
    m_itunesStyle = 0;
    m_boxLimit = m_fileSize;
    const int rez = readChildBoxes(BoxHeader(0, m_processedBytes, -1));
    m_boxDepth = 0;
    if (rez < 0)
        THROW(ERR_MOV_PARSE, "error reading header")
    if (!m_moovFound)
        THROW(ERR_MOV_PARSE, "moov atom not found")
}

// The rest of a box up to end, not read. A long one in the file is reached by a seek.
void MovDemuxer::skipBoxRest(const int64_t end)
{
    const int64_t rest = end - m_processedBytes;
    if (rest <= 0)
        return;
    if (!m_memoryOnly && rest > (4 << 20) && end < m_fileSize)
        seekOnFreshReader(end);
    else
        skipAhead(static_cast<uint64_t>(rest));
}

// Says once per file that a box ends inside its contents
void MovDemuxer::warnShortBox(const BoxHeader& box)
{
    if (m_overreadWarnings != 0)
        return;
    m_overreadWarnings = 1;
    LTRACE(LT_WARN, 2,
           "Warning: the MP4 box '" << boxTypeText(box.type) << "' at byte " << box.start
                                    << " holds less than its contents; reading goes on where the box says it "
                                       "ends.");
}

// A box whose reader took more than the box holds: reading goes back to where the box ends
void MovDemuxer::stepBackTo(const BoxHeader& box, const int64_t end)
{
    warnShortBox(box);
    if (m_memoryOnly)
    {
        m_curPos -= m_processedBytes - end;
        m_processedBytes = end;
    }
    else
        seekOnFreshReader(end);
}

// Whether the header walk has read what it needs, once a box that ends at boxEnd was read
bool MovDemuxer::headerWalkDone(const int64_t boxEnd) const
{
    if (m_moofFound)
        return boxEnd >= m_boxLimit;
    return !m_mdat_data.empty() && m_moovFound && m_trackExtends.empty();
}

// Whether a box says something by being there, also without contents
static bool countsWhenEmpty(const uint32_t type)
{
    return type == MKTAG('f', 't', 'y', 'p') || type == MKTAG('m', 'o', 'o', 'v') ||
           type == MKTAG('t', 'r', 'a', 'k') || type == MKTAG('m', 'o', 'o', 'f');
}

// Whether a box without contents lacks fields that every box of its type has
static bool needsContents(const uint32_t type)
{
    static constexpr uint32_t withFields[] = {
        MKTAG('m', 'v', 'h', 'd'), MKTAG('m', 'd', 'h', 'd'), MKTAG('h', 'd', 'l', 'r'), MKTAG('e', 'l', 's', 't'),
        MKTAG('e', 's', 'd', 's'), MKTAG('s', 't', 's', 'd'), MKTAG('s', 't', 't', 's'), MKTAG('c', 't', 't', 's'),
        MKTAG('s', 't', 's', 's'), MKTAG('s', 't', 's', 'z'), MKTAG('s', 't', 's', 'c'), MKTAG('s', 't', 'c', 'o'),
        MKTAG('c', 'o', '6', '4'), MKTAG('t', 'r', 'e', 'x'), MKTAG('t', 'f', 'h', 'd'), MKTAG('t', 'r', 'u', 'n'),
        MKTAG('t', 'r', 'k', 'n')};
    return (type & 0xFF) == 0xA9 ||
           std::find(std::begin(withFields), std::end(withFields), type) != std::end(withFields);
}

// The child boxes of a box; with a negative size, the boxes up to the end of the data
int MovDemuxer::readChildBoxes(BoxHeader atom)
{
    if (m_boxDepth >= 64)
        THROW(ERR_MOV_PARSE, "MP4/MOV error: the boxes of the file nest more than 64 deep")
    ++m_boxDepth;
    const bool topLevel = m_boxDepth == 1;
    const bool hasEnd = atom.size >= 0;
    const int64_t parentEnd = atom.offset + atom.size;
    const int64_t levelEnd = hasEnd ? (std::min)(parentEnd, m_boxLimit) : m_boxLimit;
    int rez = 0;
    while (!m_isEOF)
    {
        // The header is read only as far as it lies inside this level; one that does not is no box
        const int64_t boxStart = m_processedBytes;
        const int64_t left = levelEnd - boxStart;
        if (left < static_cast<int64_t>(mp4BoxHeaderSize(0)))
        {
            // at the end of the file: what is left of it counts as read, and the reader is told that nothing follows
            if (!hasEnd)
                readBE64();
            break;
        }
        const uint32_t size32 = readBE32();
        const uint32_t type = readLE32();
        const auto headerSize = static_cast<int64_t>(mp4BoxHeaderSize(size32));
        uint64_t size64 = size32 == 1 && left >= headerSize ? static_cast<uint64_t>(readBE64()) : 0;
        // a 64-bit size of 8 leaves out its own bytes and says nothing: the box takes what is left of this level
        if (size64 == 8)
            size64 = static_cast<uint64_t>(left);
        if (m_isEOF)
            break;
        const Mp4BoxExtent extent =
            mp4BoxExtent(static_cast<uint64_t>(boxStart), size32, size64,
                         hasEnd ? std::optional<uint64_t>(static_cast<uint64_t>(parentEnd)) : std::nullopt,
                         static_cast<uint64_t>(m_boxLimit));
        if (!extent.isBox)
            break;
        if (extent.pastData && m_pastEndWarnings == 0)
        {
            m_pastEndWarnings = 1;
            static std::mutex pastMtx;
            static std::set<std::string> pastWarned;  // a job opens a file more than once
            const std::lock_guard<std::mutex> lock(pastMtx);
            if (!traceWarnings::silent && pastWarned.insert(m_fileName + "|" + std::to_string(boxStart)).second)
                LTRACE(LT_WARN, 2,
                       "Warning: the MP4 box '" << boxTypeText(type) << "' at byte " << boxStart << " says it is "
                                                << extent.statedSize << " bytes long, " << extent.missing
                                                << " more than the file holds; it is read up to the end of the file.");
        }
        const auto payloadAt = static_cast<int64_t>(extent.payload);
        const auto end = static_cast<int64_t>(extent.end);
        const BoxHeader box(type, payloadAt, end - payloadAt, payloadAt - boxStart);
        // A box without contents has nothing for its reader. The few that count all the same do so only where more
        // follows in the box around them.
        const bool lastOfParent = hasEnd && end >= levelEnd;
        if (box.size == 0 && !lastOfParent && needsContents(type))
            warnShortBox(box);
        rez = box.size > 0 || (countsWhenEmpty(type) && !lastOfParent) ? readBox(box) : 0;
        // the end of the header walk comes first: a box after which the walk ends ends it whatever its reader said
        if (!m_walkStopped && headerWalkDone(end))
            m_walkStopped = true;
        if (m_walkStopped)
        {
            rez = 0;
            if (topLevel)
                m_headerWalkEnd = end;
            break;
        }
        if (rez < 0)
            break;
        if (m_processedBytes < end)
            skipBoxRest(end);
        else if (m_processedBytes > end)
            stepBackTo(box, end);
    }
    // a walk that ends before the end of a short box, not by an error or the end of the header walk, steps over the
    // rest of it
    if (rez >= 0 && !m_walkStopped && hasEnd && atom.size < 524287 && m_processedBytes < parentEnd)
        skipAhead(static_cast<uint64_t>(parentEnd - m_processedBytes));
    --m_boxDepth;
    return rez < 0 ? rez : 0;
}

int MovDemuxer::readBox(const BoxHeader& box)
{
    if ((box.type & 0xFF) == 0xA9)
        return readUserText(box);
    switch (box.type)
    {
    case MKTAG('f', 't', 'y', 'p'):
        return readFtyp(box);
    case MKTAG('m', 'o', 'o', 'v'):
        return readMoov(box);
    case MKTAG('m', 'v', 'h', 'd'):
        return readMvhd(box);
    case MKTAG('t', 'r', 'a', 'k'):
        return readTrak(box);
    case MKTAG('m', 'd', 'i', 'a'):
    case MKTAG('m', 'i', 'n', 'f'):
    case MKTAG('d', 'i', 'n', 'f'):
    case MKTAG('s', 't', 'b', 'l'):
    case MKTAG('e', 'd', 't', 's'):
    case MKTAG('u', 'd', 't', 'a'):
    case MKTAG('t', 'r', 'e', 'f'):
    case MKTAG('m', 'v', 'e', 'x'):
    case MKTAG('t', 'r', 'a', 'f'):
        return readChildBoxes(box);
    case MKTAG('h', 'd', 'l', 'r'):
        return readHdlr(box);
    case MKTAG('m', 'e', 't', 'a'):
        return readMeta(box);
    case MKTAG('i', 'l', 's', 't'):
        return readIlst(box);
    case MKTAG('c', 'o', 'v', 'r'):
        return m_inIlst ? readCovr(box) : 0;
    case MKTAG('c', 'h', 'p', 'l'):
        return readChpl(box);
    case MKTAG('c', 'h', 'a', 'p'):
        return readTrefChap(box);
    case MKTAG('t', 'r', 'k', 'n'):
        return readTrkn(box);
    case MKTAG('m', 'd', 'a', 't'):
        return readMdat(box);
    case MKTAG('w', 'i', 'd', 'e'):
        return readWide(box);
    case MKTAG('m', 'o', 'o', 'f'):
        return readMoof(box);
    case MKTAG('t', 'r', 'e', 'x'):
        return readTrex(box);
    case MKTAG('t', 'f', 'h', 'd'):
        return readTfhd(box);
    case MKTAG('t', 'f', 'd', 't'):
        return readTfdt(box);
    case MKTAG('t', 'r', 'u', 'n'):
        return readTrun(box);
    case MKTAG('c', 'm', 'o', 'v'):
        return readCmov(box);
    case MKTAG('w', 'a', 'v', 'e'):
        return readWave(box);
    default:
        break;
    }
    // the boxes of a track: nothing is read of them before the first trak
    if (num_tracks < 1)
        return 0;
    switch (box.type)
    {
    case MKTAG('t', 'k', 'h', 'd'):
        return readTkhd(box);
    case MKTAG('m', 'd', 'h', 'd'):
        return readMdhd(box);
    case MKTAG('s', 't', 's', 'd'):
        return readStsd(box);
    case MKTAG('s', 't', 't', 's'):
        return readStts(box, false);
    case MKTAG('c', 't', 't', 's'):
        return readStts(box, true);
    case MKTAG('s', 't', 's', 's'):
        return readStss(box);
    case MKTAG('s', 't', 's', 'z'):
        return readStsz(box);
    case MKTAG('s', 't', 's', 'c'):
        return readStsc(box);
    case MKTAG('s', 't', 'c', 'o'):
        return readChunkOffsets(box, false);
    case MKTAG('c', 'o', '6', '4'):
        return readChunkOffsets(box, true);
    case MKTAG('e', 'l', 's', 't'):
        return readElst(box);
    case MKTAG('e', 's', 'd', 's'):
        return readEsds(box);
    case MKTAG('s', 'r', 'a', 't'):
        return readSrat(box);
    case MKTAG('e', 'n', 'd', 'a'):
        return readEnda(box);
    case MKTAG('a', 'v', 'c', 'C'):
    case MKTAG('h', 'v', 'c', 'C'):
    case MKTAG('a', 'v', '1', 'C'):
    case MKTAG('m', 'v', 'c', 'C'):
    case MKTAG('g', 'l', 'b', 'l'):
    case MKTAG('d', 'O', 'p', 's'):
    case MKTAG('p', 'c', 'm', 'C'):
        return replaceCodecPrivate(box);
    case MKTAG('v', 'v', 'c', 'C'):
        return readVvcC(box);
    case MKTAG('a', 'v', 's', 's'):
    case MKTAG('a', 'l', 'a', 'c'):
    case MKTAG('f', 'i', 'e', 'l'):
    case MKTAG('j', 'p', '2', 'h'):
        return appendCodecBox(box);
    case MKTAG('c', 'o', 'l', 'r'):
    case MKTAG('m', 'd', 'c', 'v'):
    case MKTAG('c', 'l', 'l', 'i'):
    case MKTAG('C', 'o', 'L', 'L'):
    case MKTAG('p', 'a', 's', 'p'):
    case MKTAG('v', 'p', 'c', 'C'):
        return latestTrack()->kind == IOContextTrackType::VIDEO ? readColour(box) : 0;
    default:
        return 0;
    }
}

int MovDemuxer::readFtyp(const BoxHeader& /*box*/)
{
    const uint32_t brand = readLE32();
    readBE32();  // minor version
    if (brand != MKTAG('q', 't', ' ', ' '))
        m_isomBrand = 1;
    return 0;
}

int MovDemuxer::readMoov(const BoxHeader& box)
{
    const int rez = readChildBoxes(box);
    if (rez < 0)
        return rez;
    m_moovFound = 1;
    endOfMoov();
    return 0;
}

int MovDemuxer::readMvhd(const BoxHeader& /*box*/)
{
    const int version = readByte();
    readBE24();  // flags
    uint32_t timeScale;
    int64_t duration;
    if (version == 1)
    {
        skipAhead(16);  // creation and modification time
        timeScale = readBE32();
        duration = readBE64();
    }
    else
    {
        skipAhead(8);
        timeScale = readBE32();
        duration = readBE32();
    }
    skipAhead(80);  // rate, volume, matrix, and the times and the track ID after it
    if (timeScale == 0)
        THROW(ERR_MOV_PARSE, "MP4/MOV error: the movie header (mvhd) gives a time scale of 0")
    m_timescale = timeScale;
    if (const int64_t ns = ticksToNs(duration, timeScale); ns != INT64_MAX)
        fileDuration = (std::max)(fileDuration, ns);
    return 0;
}

int MovDemuxer::readTrak(const BoxHeader& box)
{
    if (num_tracks >= MAX_STREAMS)
        THROW(ERR_SOURCE, "Too many tracks. Max supported tracks count: " << MAX_STREAMS)
    auto* st = new MovTrack();
    st->kind = IOContextTrackType::DATA;
    tracks[num_tracks++] = st;
    st->streamPlace = static_cast<unsigned>(num_tracks);
    m_inTrak = true;
    const int rez = readChildBoxes(box);
    m_inTrak = false;
    if (st->kind == IOContextTrackType::SUBTITLE && st->converter && st->unitsPerSecond == 0)
    {
        LTRACE(LT_WARN, 2,
               "Warning: text track #" << st->streamPlace
                                       << " has no time scale in its media header (mdhd), so its subtitles cannot be "
                                          "timed. The track is left out.");
        st->kind = IOContextTrackType::DATA;
        setTrackReader(st, nullptr);
        st->leftOut = "it is a text track with no time scale in its media header, so its subtitles cannot be timed";
    }
    return rez;
}

int MovDemuxer::readTkhd(const BoxHeader& box)
{
    if (box.size < 24)
        return 0;
    const int version = readByte();
    readBE24();  // flags
    skipAhead(version == 1 ? 16 : 8);
    latestTrack()->trackId = readBE32();
    return 0;
}

int MovDemuxer::readMdhd(const BoxHeader& /*box*/)
{
    MovTrack* st = latestTrack();
    const int version = readByte();
    if (version > 1)
        return -1;
    readBE24();  // flags
    skipAhead(version == 1 ? 16 : 8);
    const uint32_t timeScale = readBE32();
    const int64_t duration = version == 1 ? readBE64() : static_cast<int64_t>(readBE32());
    const unsigned language = readBE16();
    readBE16();  // quality
    st->unitsPerSecond = timeScale;
    if (timeScale > 0)
    {
        const double ns = static_cast<double>(duration) / timeScale * 1e9;
        if (ns > 0 && ns < 9223372036854775808.0)
            fileDuration = (std::max)(fileDuration, static_cast<int64_t>(ns));
    }
    mediaLanguage(language, st->language);
    return 0;
}

// The name a track's handler gives it
int MovDemuxer::readHdlr(const BoxHeader& box)
{
    readBE32();  // version, flags
    const uint32_t componentType = readBE32();
    const uint32_t subtype = readLE32();
    skipAhead(12);  // manufacturer, flags, flags mask
    if (componentType == 0)
        m_isomBrand = 1;
    if (subtype != MKTAG('v', 'i', 'd', 'e') && subtype != MKTAG('s', 'o', 'u', 'n') &&
        subtype != MKTAG('s', 'u', 'b', 't') && subtype != MKTAG('t', 'e', 'x', 't') &&
        subtype != MKTAG('s', 'b', 't', 'l'))
        return 0;
    const int64_t rest = atomLeft(box);
    if (num_tracks < 1 || rest < 1 || rest >= 1024)
        return 0;
    std::string name(static_cast<size_t>(rest), '\0');
    readInto(reinterpret_cast<uint8_t*>(name.data()), static_cast<unsigned>(rest));
    if (static_cast<uint8_t>(name[0]) == rest - 1)
        name.erase(0, 1);  // a counted string
    if (const size_t zero = name.find('\0'); zero != std::string::npos)
        name.resize(zero);
    while (!name.empty() && static_cast<uint8_t>(name.back()) <= 0x20) name.pop_back();
    const bool generic = name.empty() || (name.size() >= 7 && name.compare(name.size() - 7, 7, "Handler") == 0) ||
                         name.rfind("Core Media", 0) == 0 || name.rfind("ISO Media", 0) == 0;
    if (generic)
        return 0;
    latestTrack()->title = name;
    diagReport::addName(name, "track name");
    return 0;
}

int MovDemuxer::readStsd(const BoxHeader& box)
{
    readBE32();  // version, flags
    const uint32_t entries = readBE32();
    if (!tableFits(entries, atomLeft(box), 16))
        return -1;
    for (uint32_t i = 0; i < entries; ++i)
        if (readSampleEntry(box, i) < 0)
            return -1;
    return 0;
}
// One sample entry of an stsd: its format decides the kind of the track and its reader
int MovDemuxer::readSampleEntry(const BoxHeader& stsd, const int64_t entryNumber)
{
    MovTrack* st = latestTrack();
    const int64_t entryStart = m_processedBytes;
    const int64_t entrySize = readBE32();
    const uint32_t format = readLE32();
    skipAhead(6);  // reserved
    readBE16();    // data reference index
    st->lastEntryIndex = entryNumber;
    // the four letters in file order, the first in the highest byte
    const uint32_t letters =
        (format & 0xFF) << 24 | (format >> 8 & 0xFF) << 16 | (format >> 16 & 0xFF) << 8 | format >> 24;

    IOContextTrackType kind = IOContextTrackType::DATA;
    switch (format)
    {
    case MKTAG('a', 'v', '0', '1'):
        kind = IOContextTrackType::VIDEO;
        setTrackReader(st, new MovParsedAV1TrackData(this, st));
        break;
    case MKTAG('a', 'v', 'c', '1'):
    case MKTAG('a', 'v', 'c', '3'):
    case MKTAG('d', 'v', 'a', '1'):
    case MKTAG('d', 'v', 'a', 'v'):
        kind = IOContextTrackType::VIDEO;
        setTrackReader(st, new MovParsedH264TrackData(this, st));
        break;
    case MKTAG('h', 'e', 'v', '1'):
    case MKTAG('h', 'v', 'c', '1'):
    case MKTAG('d', 'v', 'h', '1'):
    case MKTAG('d', 'v', 'h', 'e'):
        kind = IOContextTrackType::VIDEO;
        setTrackReader(st, new MovParsedH265TrackData(this, st));
        break;
    case MKTAG('v', 'v', 'c', '1'):
    case MKTAG('v', 'v', 'i', '1'):
        kind = IOContextTrackType::VIDEO;
        setTrackReader(st, new MovParsedH266TrackData(this, st));
        break;
    case MKTAG('v', 'p', '0', '8'):
    case MKTAG('v', 'p', '0', '9'):
        kind = IOContextTrackType::VIDEO;
        setTrackReader(st, new MovParsedFramedTrackData(st, MovParsedFramedTrackData::Form::Vpx));
        st->containerDataType = format == MKTAG('v', 'p', '0', '8') ? TRACKTYPE_VP8 : TRACKTYPE_VP9;
        break;
    case MKTAG('a', 'p', 'c', 'h'):
    case MKTAG('a', 'p', 'c', 'n'):
    case MKTAG('a', 'p', 'c', 'o'):
    case MKTAG('a', 'p', 'c', 's'):
    case MKTAG('a', 'p', '4', 'h'):
    case MKTAG('a', 'p', '4', 'x'):
        kind = IOContextTrackType::VIDEO;
        setTrackReader(st, new MovParsedVideoCopyData(st, letters));
        st->containerDataType = TRACKTYPE_PRORES;
        break;
    case MKTAG('m', 'p', '4', 'v'):
        kind = IOContextTrackType::VIDEO;
        st->isMp4v = true;
        break;
    case MKTAG('a', 'c', '-', '3'):
    case MKTAG('e', 'c', '-', '3'):
        kind = IOContextTrackType::AUDIO;
        setTrackReader(st, new MovParsedAudioTrackData(this, st));
        st->frameSizes = {1536};
        if (format == MKTAG('e', 'c', '-', '3'))
            st->frameSizes = {1536, 768, 512, 256};
        break;
    case MKTAG('m', 'p', '4', 'a'):
    {
        kind = IOContextTrackType::AUDIO;
        auto* audio = new MovParsedAudioTrackData(this, st);
        audio->isAAC = true;
        setTrackReader(st, audio);
        st->frameSizes = {1024, 2048};
        break;
    }
    case MKTAG('a', 'l', 'a', 'c'):
        kind = IOContextTrackType::AUDIO;
        setTrackReader(st, new MovParsedFramedTrackData(st, MovParsedFramedTrackData::Form::Alac));
        st->containerDataType = TRACKTYPE_ALAC;
        st->frameSizes = {4096};
        break;
    case MKTAG('O', 'p', 'u', 's'):
        kind = IOContextTrackType::AUDIO;
        setTrackReader(st, new MovParsedFramedTrackData(st, MovParsedFramedTrackData::Form::Opus));
        st->isOpus = true;
        st->frameSizes = {120, 240, 480, 960, 1920, 2880};
        break;
    case MKTAG('s', 'o', 'w', 't'):
        kind = IOContextTrackType::AUDIO;
        setTrackReader(st, new MovParsedPCMTrackData(st, format));
        st->pcmBigEndian = false;
        st->frameSizes = {1};
        break;
    case MKTAG('i', 'n', '2', '4'):
    case MKTAG('i', 'n', '3', '2'):
    case MKTAG('i', 'p', 'c', 'm'):
    case MKTAG('l', 'p', 'c', 'm'):
    case MKTAG('t', 'w', 'o', 's'):
        kind = IOContextTrackType::AUDIO;
        setTrackReader(st, new MovParsedPCMTrackData(st, format));
        st->frameSizes = {1};
        st->pcmBigEndian = true;
        break;
    case MKTAG('f', 'l', '3', '2'):
    case MKTAG('f', 'l', '6', '4'):
    case MKTAG('f', 'p', 'c', 'm'):
        kind = IOContextTrackType::AUDIO;
        setTrackReader(st, new MovParsedPCMTrackData(st, format));
        st->frameSizes = {1};
        st->pcmBigEndian = true;
        st->pcmFloat = true;
        break;
    case MKTAG('t', 'x', '3', 'g'):
        kind = IOContextTrackType::SUBTITLE;
        setTrackReader(st, new MovParsedSRTTrackData(this, st));
        break;
    case MKTAG('w', 'v', 't', 't'):
        kind = IOContextTrackType::SUBTITLE;
        setTrackReader(st, new MovParsedSRTTrackData(this, st, true));
        break;
    case MKTAG('t', 'm', 'c', 'd'):
        kind = IOContextTrackType::CONTROL;
        break;
    case MKTAG('j', 'p', 'e', 'g'):
    case MKTAG('m', 'j', 'p', 'a'):
    case MKTAG('m', 'j', 'p', 'b'):
        st->notMuxed = "JPEG pictures (Motion JPEG video track)";
        break;
    case MKTAG('e', 'n', 'c', 'v'):
    case MKTAG('d', 'r', 'm', 'i'):
        st->notMuxed = "unreadable video (sample entry " + fourccText(format) + ")";
        break;
    case MKTAG('e', 'n', 'c', 'a'):
    case MKTAG('d', 'r', 'm', 's'):
        st->notMuxed = "unreadable audio (sample entry " + fourccText(format) + ")";
        break;
    case MKTAG('e', 'n', 'c', 't'):
    case MKTAG('e', 'n', 'c', 's'):
        st->notMuxed = "an unreadable track (sample entry " + fourccText(format) + ")";
        break;
    default:
        break;
    }
    st->kind = kind;

    if (kind == IOContextTrackType::DATA || kind == IOContextTrackType::CONTROL)
    {
        // nothing more of the entry is read; a size below its first 16 bytes steps to the end of the data
        const int64_t rest = entrySize - 16;
        if (rest < 0)
            skipAhead(static_cast<uint64_t>(rest));
        else
            skipBoxRest(m_processedBytes + rest);
    }
    else if (kind == IOContextTrackType::SUBTITLE)
    {
        // the rest of the entry, its fields and boxes, is what the text reader is given (past the end of the file: 0)
        const int64_t rest = entrySize - 16;
        if (rest >= 0 && rest <= (int64_t{1} << 30))
        {
            std::vector<uint8_t> data(static_cast<size_t>(rest), 0);
            readInto(data.data(), static_cast<unsigned>(rest));
            setCodecPrivate(st, data, true);
        }
    }
    else if (kind == IOContextTrackType::VIDEO)
    {
        skipAhead(16);  // version, revision, vendor, temporal and spatial quality
        st->width = readBE16();
        st->height = readBE16();
        skipAhead(8 + 4 + 2 + 32);  // resolutions, data size, frame count, compressor name
        st->bitsPerSample = readBE16();
        readBE16();  // colour table ID
    }
    else
    {
        const unsigned version = readBE16();
        readBE16();  // revision
        readBE32();  // vendor
        st->channels = readBE16();
        st->bitsPerSample = readBE16();
        readBE16();  // compression ID
        readBE16();  // packet size
        st->samplesPerSecond = static_cast<int>(readBE32() >> 16);
        if (!m_isomBrand && version == 1)
            skipAhead(16);  // samples per packet, bytes per packet, bytes per frame, bytes per sample
        else if (!m_isomBrand && version == 2)
        {
            readBE32();                                                                        // size of the structure
            const double rate = std::fabs(doubleFromBits(static_cast<uint64_t>(readBE64())));  // its sign left out
            // a rate no int holds: the lowest int; not a number: 0
            st->samplesPerSecond = !(rate > 0) ? 0 : rate < 2147483648.0 ? static_cast<int>(rate) : INT_MIN;
            st->channels = readBE32();
            readBE32();  // always 0x7F000000
            st->bitsPerSample = readBE32();
            st->lpcmFlags = readBE32();
            readBE32();  // bytes per packet
            readBE32();  // frames per packet
        }
        // the format flags may be those of an earlier entry
        if (format == MKTAG('l', 'p', 'c', 'm') && (st->lpcmFlags & 1))
            st->pcmFloat = true;
    }
    seedAacDefaults(st);

    const int64_t rest = entrySize - (m_processedBytes - entryStart);
    if (rest > stsd.size)
        THROW(ERR_MOV_PARSE, "MP4/MOV error: invalid sample description size")
    if (rest > 8)
        return readChildBoxes(BoxHeader(format, m_processedBytes, rest));
    if (rest > 0)
        skipAhead(static_cast<uint64_t>(rest));
    return 0;
}

int MovDemuxer::readStts(const BoxHeader& box, const bool composition)
{
    MovTrack* st = latestTrack();
    readBE32();  // version, flags
    const uint32_t count = readBE32();
    if (!tableFits(count, atomLeft(box), 8))
        return -1;
    std::vector<TimeRun> runs(count);
    for (auto& run : runs)
    {
        run.count = readBE32();
        run.duration = readBE32();
    }
    if (composition)
    {
        st->offsetRuns = std::move(runs);
        st->nextOffset = 0;
    }
    else
    {
        st->durationRuns = std::move(runs);
        setRateFromRuns(st);
    }
    return 0;
}

int MovDemuxer::readStss(const BoxHeader& box)
{
    MovTrack* st = latestTrack();
    readBE32();  // version, flags
    const uint32_t count = readBE32();
    if (st->oneSampleSize != 0)
        return 0;
    if (!tableFits(count, atomLeft(box), 4))
        return -1;
    st->syncSamples.reserve(st->syncSamples.size() + count);
    for (uint32_t i = 0; i < count; ++i) st->syncSamples.push_back(readBE32());
    return 0;
}

int MovDemuxer::readStsz(const BoxHeader& box)
{
    MovTrack* st = latestTrack();
    readBE32();  // version, flags
    const uint32_t size = readBE32();
    const uint32_t count = readBE32();
    st->oneSampleSize = size;
    if (size != 0)
    {
        const uint64_t fit = static_cast<uint64_t>(m_boxLimit) / size + 1;
        st->oneSizeCount = static_cast<unsigned>((std::min)(static_cast<uint64_t>(count), fit));
        return 0;
    }
    if (!tableFits(count, atomLeft(box), 4))
        return -1;
    st->sampleSizes.reserve(st->sampleSizes.size() + count);
    for (uint32_t i = 0; i < count; ++i) st->sampleSizes.push_back(readBE32());
    return 0;
}

int MovDemuxer::readStsc(const BoxHeader& box)
{
    MovTrack* st = latestTrack();
    readBE32();  // version, flags
    const uint32_t count = readBE32();
    if (!tableFits(count, atomLeft(box), 12))
        return -1;
    std::vector<ChunkRun> runs(count);
    for (auto& run : runs)
    {
        run.first = readBE32();
        run.count = readBE32();
        readBE32();  // sample description ID
    }
    st->chunkRuns = std::move(runs);
    return 0;
}

int MovDemuxer::readChunkOffsets(const BoxHeader& box, const bool wide)
{
    MovTrack* st = latestTrack();
    readBE32();  // version, flags
    const uint32_t count = readBE32();
    if (!tableFits(count, atomLeft(box), wide ? 8 : 4))
        return -1;
    st->chunkStarts.reserve(st->chunkStarts.size() + count);
    for (uint32_t i = 0; i < count; ++i)
        st->chunkStarts.push_back(wide ? readBE64() : static_cast<int64_t>(readBE32()));
    return 0;
}
// An edit list: the leading empty edits, the first edit that plays and every part it plays
int MovDemuxer::readElst(const BoxHeader& box)
{
    MovTrack* st = latestTrack();
    const auto place = static_cast<int32_t>(num_tracks);
    const int version = readByte();
    readBE24();  // flags
    const uint32_t count = readBE32();
    const int64_t entrySize = version == 1 ? 20 : 12;
    const int64_t fits = box.size < 8 ? 0 : (box.size - 8) / entrySize;
    if (count > fits)
        LTRACE(LT_WARN, 2,
               "Warning: the edit list (elst) of track #" << place << " gives " << count
                                                          << " entries, but its box holds only " << fits
                                                          << ". Only those are read.");
    const int64_t n = (std::min)(static_cast<int64_t>(count), fits);
    st->hasEditList = true;
    int64_t empty = 0;
    bool played = false;
    for (int64_t i = 0; i < n; ++i)
    {
        int64_t duration;
        int64_t mediaTime;
        bool isEmpty;
        if (version == 1)
        {
            duration = readBE64();
            mediaTime = readBE64();
            isEmpty = mediaTime == -1;
        }
        else
        {
            duration = readBE32();
            const uint32_t time = readBE32();
            mediaTime = time;
            isEmpty = time == 0xFFFFFFFF;
        }
        readBE32();  // media rate
        if (isEmpty)
        {
            if (!played)
                empty = addSaturated(empty, duration);
            continue;
        }
        if (!played)
        {
            played = true;
            if (mediaTime > 0)
                m_editMediaTime[place] = mediaTime;
            m_editDuration[place] = duration;
        }
        m_playedEdits[place].emplace_back(duration, mediaTime);
    }
    if (empty > 0)
        m_emptyEditUnits[place] = empty;
    return 0;
}

// An AAC configuration that its box cuts off, in a form that can be read. One whose SBR fields are not all there
// becomes that of the AAC LC sound inside. Empty where the rate or the channels are not there.
static std::vector<uint8_t> cutAacConfig(std::vector<uint8_t> config)
{
    constexpr unsigned escapedType = 31;
    constexpr unsigned writtenRate = 15;
    unsigned type = 0;
    unsigned rateIndex = 0;
    unsigned rate = 0;
    unsigned channels = 0;
    const auto isSbr = [&type] { return type == 5 || type == 29; };
    try
    {
        BitStreamReader reader{};
        reader.setBuffer(config.data(), config.data() + config.size());
        const auto readType = [&reader]
        {
            const auto value = reader.getBits<unsigned>(5);
            return value == escapedType ? 32 + reader.getBits<unsigned>(6) : value;
        };
        type = readType();
        rateIndex = reader.getBits<unsigned>(4);
        if (rateIndex == writtenRate)
            rate = reader.getBits<unsigned>(24);
        channels = reader.getBits<unsigned>(4);
        unsigned core = type;
        if (isSbr())
        {
            if (reader.getBits<unsigned>(4) == writtenRate)
                reader.skipBits(24);
            core = readType();
        }
        if (core < 1 || core > 4)
            return config;
        reader.skipBit();  // frame length
        if (reader.getBit())
            reader.skipBits(14);  // delay of a core coder
        reader.skipBit();         // extension
        AacProgramConfig layout;
        if (channels == 0 && !readProgramConfig(reader, layout))
            return {};
        return config;
    }
    catch (BitStreamException&)
    {
    }
    if (type > 4 && !isSbr())
    {
        config.resize(config.size() + 8, 0);  // not a type that is muxed: enough for its number to be read
        return config;
    }
    if (channels == 0)
        return {};
    // type 2, the rate, the channels and three flags of 0
    uint64_t bits = uint64_t{2} << 4 | rateIndex;
    int count = 5 + 4 + 4 + 3;
    if (rateIndex == writtenRate)
    {
        bits = bits << 24 | rate;
        count += 24;
    }
    bits = bits << 7 | channels << 3;
    std::vector<uint8_t> plain;
    for (int shift = count - 8; shift >= 0; shift -= 8) plain.push_back(static_cast<uint8_t>(bits >> shift));
    return plain;
}

// The elementary stream descriptor of an mp4a or mp4v entry: its object type and its decoder specific info
int MovDemuxer::readEsds(const BoxHeader& box)
{
    MovTrack* st = latestTrack();
    constexpr int64_t mostBytes = int64_t{1} << 20;  // far more than any descriptor takes
    std::vector<uint8_t> payload(static_cast<size_t>((std::min)(box.size, mostBytes)));
    payload.resize(readInto(payload.data(), static_cast<unsigned>(payload.size())));
    const Mp4Esds esds = readMp4Esds(payload.data(), payload.size());
    if (esds.endsInside && box.size <= mostBytes)
        warnShortBox(box);
    if (!esds.hasConfig)
        return 0;
    const int objectType = esds.objectType;
    auto* frames = dynamic_cast<MovParsedAudioTrackData*>(st->converter.get());
    const bool aac = objectType == 0x40 || objectType == 0x66 || objectType == 0x67 || objectType == 0x68;
    if (st->isMp4v)
    {
        if (objectType == 0x6C)
            st->notMuxed = "JPEG pictures (video track)";
        else if (objectType == 0x6D)
            st->notMuxed = "PNG pictures (video track)";
        else if (objectType == 0x6E)
            st->notMuxed = "JPEG 2000 pictures (video track)";
    }
    if (frames)
    {
        frames->isAAC = aac;
        if (aac)
            frames->setObjectTypeIndication(esds.objectType);
        else if (objectType == 0x69 || objectType == 0x6B)  // MPEG-1 and MPEG-2 audio
            st->frameSizes = {1152, 576};
        else
            st->frameSizes.clear();
    }
    // no decoder specific information, or too little of it to say anything
    if (esds.specificHeld < 2)
        return 0;
    const auto specific = payload.begin() + static_cast<std::ptrdiff_t>(esds.specificOffset);
    std::vector<uint8_t> data(specific, specific + static_cast<std::ptrdiff_t>(esds.specificHeld));
    if (frames && aac && esds.specificHeld < esds.specificLength)
    {
        data = cutAacConfig(std::move(data));
        if (data.empty())
            return 0;
    }
    if (objectType == 0x20 && st->isMp4v && !st->converter)
    {
        st->containerDataType = TRACKTYPE_MP4V;
        setTrackReader(st, new MovParsedVideoCopyData(st, 0x6D703476));  // mp4v
        setCodecPrivate(st, data, true);
    }
    else if (objectType == 0xDD && frames)
    {
        setTrackReader(st, new MovParsedFramedTrackData(st, MovParsedFramedTrackData::Form::Vorbis));
        st->containerDataType = TRACKTYPE_VORBIS;
        setCodecPrivate(st, data, true);
    }
    else
        setCodecPrivate(st, data, frames != nullptr);
    return 0;
}

int MovDemuxer::readWave(const BoxHeader& box)
{
    if (box.size < 0 || box.size > (int64_t{1} << 30))
        return -1;
    if (box.size > 8)
        return readChildBoxes(box);
    return 0;
}

int MovDemuxer::readSrat(const BoxHeader& box)
{
    if (box.size < 8)
        return 0;
    readBE32();  // version, flags
    const uint32_t rate = readBE32();
    MovTrack* st = latestTrack();
    if (st->kind == IOContextTrackType::AUDIO && rate >= 1 && rate <= 0x7FFFFFFF)
        st->samplesPerSecond = static_cast<int>(rate);
    return 0;
}

int MovDemuxer::readEnda(const BoxHeader& box)
{
    if (box.size < 2)
        return 0;
    latestTrack()->pcmBigEndian = readBE16() == 0;
    return 0;
}

// The payload of a box becomes the private bytes of the latest track
int MovDemuxer::replaceCodecPrivate(BoxHeader atom)
{
    if (atom.size < 0 || atom.size > (int64_t{1} << 30))
        return -1;
    if (num_tracks < 1)
        return 0;
    std::vector<uint8_t> data(static_cast<size_t>(atom.size), 0);
    readInto(data.data(), static_cast<unsigned>(atom.size));
    setCodecPrivate(latestTrack(), data, true);
    return 0;
}

// The whole box, its header included, is put after the private bytes of the latest track
int MovDemuxer::appendCodecBox(const BoxHeader& box)
{
    MovTrack* st = latestTrack();
    if (box.size < 0)
        return -1;
    const bool longHeader = box.size + 8 > 0xFFFFFFFFLL;
    const int64_t header = longHeader ? 16 : 8;
    const int64_t total = st->codecPrivateSize() + header + box.size;
    if (total > INT_MAX)
        return -1;
    std::vector<uint8_t> data(static_cast<size_t>(total), 0);
    std::copy(st->codecPrivate.begin(), st->codecPrivate.end(), data.begin());
    uint8_t* h = data.data() + st->codecPrivate.size();
    const auto size = static_cast<uint64_t>(box.size + header);
    const uint32_t size32 = longHeader ? 1 : static_cast<uint32_t>(size);
    for (int i = 0; i < 4; ++i) h[i] = static_cast<uint8_t>(size32 >> (24 - 8 * i));
    for (int i = 0; i < 4; ++i) h[4 + i] = static_cast<uint8_t>(box.type >> (8 * i));
    if (longHeader)
        for (int i = 0; i < 8; ++i) h[8 + i] = static_cast<uint8_t>(size >> (56 - 8 * i));
    readInto(h + header, static_cast<unsigned>(box.size));
    setCodecPrivate(st, data, true);
    return 0;
}

// A user data text whose type starts with 0xA9: QuickTime's form (a counted text), or in an ilst an iTunes data box
int MovDemuxer::readUserText(const BoxHeader& box)
{
    std::string text;
    if (m_itunesStyle)
    {
        const uint32_t dataSize = readBE32();
        if (readLE32() != MKTAG('d', 'a', 't', 'a'))
            return 0;
        if (box.size < 16)
            return -1;
        readBE32();  // type indicator
        readBE32();  // locale
        uint32_t length = dataSize - 16;
        const bool cut = length > 65535;
        length = (std::min)(length, 65535u);
        length = static_cast<uint32_t>((std::min)(static_cast<int64_t>(length), box.size - 16));
        text.assign(length, '\0');
        readInto(reinterpret_cast<uint8_t*>(text.data()), length);
        if (cut)
            text.resize(wholeUtf8(text.data(), text.size()));
    }
    else
    {
        if (box.size < 4)
            return -1;
        const unsigned length = readBE16();
        readBE16();  // language
        const auto n = static_cast<uint32_t>((std::min)(static_cast<int64_t>(length), box.size - 4));
        text.assign(n, '\0');
        readInto(reinterpret_cast<uint8_t*>(text.data()), n);
    }
    if (const size_t zero = text.find('\0'); zero != std::string::npos)
        text.resize(zero);
    std::string key;
    for (int i = 1; i < 4; ++i) key += static_cast<char>(box.type >> (8 * i) & 0xFF);
    if (m_inTrak)
    {
        MovTrack* st = latestTrack();
        if (key == "nam" && !text.empty() && st && st->title.empty())
        {
            st->title = text;
            diagReport::addName(text, "track name");
        }
        return 0;
    }
    metaData[key] = text;
    diagReport::addName(text, key == "nam" ? "title" : "tag");
    return 0;
}

int MovDemuxer::readTrkn(const BoxHeader& /*box*/)
{
    readBE32();  // a data box's size
    readBE32();  // and type
    readBE32();  // its type indicator
    return 0;
}

int MovDemuxer::readMdat(const BoxHeader& box)
{
    if (box.size == 0)
        return 0;
    if (m_mdat_data.empty())
    {
        m_mdat_pos = box.offset;
        m_mdat_size = box.size;
    }
    m_mdat_data.emplace_back(box.offset, box.size);
    return 0;
}

int MovDemuxer::readWide(const BoxHeader& box)
{
    if (box.size < 8)
        return 0;
    if (readBE32() != 0)
        return 0;
    if (readLE32() != MKTAG('m', 'd', 'a', 't'))
        return 0;
    return readMdat(BoxHeader(MKTAG('m', 'd', 'a', 't'), m_processedBytes, box.size - 8));
}

int MovDemuxer::readMoof(const BoxHeader& box)
{
    m_moofFound = true;
    fragment.moofStart = box.start;
    fragment.nextData = fragment.moofStart;
    return readChildBoxes(box);
}

int MovDemuxer::readTrex(const BoxHeader& /*box*/)
{
    TrackExtends trex;
    readBE32();  // version, flags
    trex.trackId = readBE32();
    trex.descIndex = readBE32();
    trex.duration = readBE32();
    trex.size = readBE32();
    trex.flags = readBE32();
    m_trackExtends.push_back(trex);
    return 0;
}

// A track fragment header: the track of the runs after it, where their data is counted from and their defaults
int MovDemuxer::readTfhd(const BoxHeader& /*box*/)
{
    readByte();  // version
    const int flags = readBE24();
    const uint32_t id = readBE32();
    int place = 0;
    for (int i = 0; i < num_tracks && place == 0; ++i)
        if (reinterpret_cast<MovTrack*>(tracks[i])->trackId == id)
            place = i + 1;
    if (place == 0 && id >= 1 && id <= static_cast<uint32_t>(num_tracks) &&
        reinterpret_cast<MovTrack*>(tracks[id - 1])->trackId == 0)
        place = static_cast<int>(id);
    if (place == 0)
        return -1;
    const auto trex = std::find_if(m_trackExtends.begin(), m_trackExtends.end(),
                                   [id](const TrackExtends& t) { return t.trackId == id; });
    if (trex == m_trackExtends.end())
        THROW(ERR_SOURCE, "could not find corresponding trex")
    fragment.track_id = place;
    if (flags & 0x000001)
        fragment.base = readBE64();
    else if (flags & 0x020000)
        fragment.base = fragment.moofStart;
    else
        fragment.base = fragment.nextData;
    fragment.descIndex = flags & 0x000002 ? readBE32() : trex->descIndex;
    fragment.duration = flags & 0x000008 ? readBE32() : trex->duration;
    fragment.size = flags & 0x000010 ? readBE32() : trex->size;
    fragment.flags = flags & 0x000020 ? readBE32() : trex->flags;
    fragment.firstRun = true;
    return 0;
}

// A track run of a fragment: its samples follow those of the track
int MovDemuxer::readTrun(const BoxHeader& box)
{
    if (fragment.track_id <= 0 || fragment.track_id > num_tracks)
        return -1;
    const int32_t place = fragment.track_id;
    const auto st = reinterpret_cast<MovTrack*>(tracks[place - 1]);
    if (st->lastEntryIndex + 1 != static_cast<int64_t>(fragment.descIndex))
        return 0;
    const int version = readByte();
    const int flags = readBE24();
    const uint32_t count = readBE32();
    const uint32_t dataOffset = flags & 0x001 ? readBE32() : 0;
    if (flags & 0x004)
        readBE32();  // first sample flags
    int64_t perSample = 0;
    for (const int bit : {0x100, 0x200, 0x400, 0x800})
        if (flags & bit)
            perSample += 4;
    if (perSample > 0)
    {
        if (!tableFits(count, atomLeft(box), perSample))
            return -1;
    }
    else
    {
        if (count > (1u << 24))
            return -1;
        m_countOnlySamples += count;
        if (m_countOnlySamples > m_boxLimit + (int64_t{1} << 24))
            return -1;
    }
    const int64_t dataStart = (flags & 0x001) || fragment.firstRun ? fragment.base + dataOffset : fragment.nextData;
    fragment.firstRun = false;
    if (st->chunkStarts.empty() && m_firstTfdt.find(place) == m_firstTfdt.end())
        m_firstTfdt[place] = st->fragNextDts;
    st->chunkStarts.push_back(dataStart);
    st->fragRunFirst.push_back(st->fragDts.size());
    int64_t offset = dataStart;
    bool cutNoted = cutOffNotChecked();
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t duration = flags & 0x100 ? readBE32() : fragment.duration;
        st->fragDts.push_back(st->fragNextDts);
        st->fragDur.push_back(duration);
        st->fragNextDts += duration;
        const uint32_t size = flags & 0x200 ? readBE32() : fragment.size;
        if (flags & 0x400)
            readBE32();  // sample flags
        int64_t cto = 0;
        if (flags & 0x800)
        {
            const uint32_t raw = readBE32();
            cto = version == 0 ? static_cast<int64_t>(raw) : static_cast<int64_t>(static_cast<int32_t>(raw));
            if (i == 0 && m_firstTfdt.find(place) != m_firstTfdt.end() &&
                m_firstCompositionOffset.find(place) == m_firstCompositionOffset.end())
                m_firstCompositionOffset[place] = cto;
            // the runs grow by one, and the offset is written over them from the start
            st->offsetRuns.emplace_back();
            st->offsetRuns[st->nextOffset++] = TimeRun{1, raw};
        }
        st->fragCto.push_back(cto);
        st->sampleSizes.push_back(size);
        runSampleCutOff(st, offset, size, cutNoted);
        offset += size;
    }
    fragment.nextData = offset;
    return 0;
}

// A compressed movie header: its zlib data is unpacked, and the moov it holds is read from memory
int MovDemuxer::readCmov(const BoxHeader& box)
{
    if (m_memoryOnly)
        THROW(ERR_MOV_PARSE, "MP4/MOV error: the compressed movie header holds another compressed movie header")
    const int64_t end = box.offset + box.size;
    uint32_t method = 0;
    uint32_t unpackedSize = 0;
    std::vector<uint8_t> packed;
    while (end - m_processedBytes >= 8)
    {
        const int64_t childStart = m_processedBytes;
        const uint32_t size = readBE32();
        const uint32_t type = readLE32();
        if (size < 8 || childStart + size > end)
            break;
        if (type == MKTAG('d', 'c', 'o', 'm') && size >= 12)
            method = readLE32();
        else if (type == MKTAG('c', 'm', 'v', 'd') && size >= 12)
        {
            unpackedSize = readBE32();
            packed.assign(size - 12, 0);
            readInto(packed.data(), size - 12);
        }
        skipBoxRest(childStart + size);
    }
    skipBoxRest(end);
    if (method != MKTAG('z', 'l', 'i', 'b'))
        THROW(ERR_MOV_PARSE,
              "MP4/MOV error: the movie header is compressed with a method other than zlib, which tsMuxeR cannot "
              "unpack")
    if (unpackedSize < 8 || unpackedSize > (256u << 20))
        THROW(ERR_MOV_PARSE, "MP4/MOV error: the compressed movie header gives a size of " << unpackedSize)
    std::vector<uint8_t> moov(unpackedSize);
    uLongf moovSize = unpackedSize;
    if (uncompress(moov.data(), &moovSize, packed.data(), static_cast<uLong>(packed.size())) != Z_OK ||
        moovSize != unpackedSize)
        THROW(ERR_MOV_PARSE, "MP4/MOV error: the compressed movie header could not be unpacked")
    const uint32_t moovBox = static_cast<uint32_t>(moov[0]) << 24 | static_cast<uint32_t>(moov[1]) << 16 |
                             static_cast<uint32_t>(moov[2]) << 8 | moov[3];
    if (MKTAG(moov[4], moov[5], moov[6], moov[7]) != MKTAG('m', 'o', 'o', 'v') || moovBox < 8 || moovBox > unpackedSize)
        THROW(ERR_MOV_PARSE, "MP4/MOV error: the unpacked movie header is not a moov box")

    // Read from memory, positions counted from the start of the unpacked moov; the file is read on after it as
    // before, also when the reading of the moov ends with an error
    struct FileState
    {
        MovDemuxer* demuxer;
        uint8_t* curPos;
        uint8_t* bufEnd;
        int64_t processed;
        int64_t limit;
        bool eof;
        ~FileState()
        {
            demuxer->m_curPos = curPos;
            demuxer->m_bufEnd = bufEnd;
            demuxer->m_processedBytes = processed;
            demuxer->m_boxLimit = limit;
            demuxer->m_isEOF = eof;
            demuxer->m_memoryOnly = false;
        }
    } const fileState{this, m_curPos, m_bufEnd, m_processedBytes, m_boxLimit, m_isEOF};
    m_memoryOnly = true;
    m_curPos = moov.data() + 8;
    m_bufEnd = moov.data() + moovBox;
    m_processedBytes = 8;
    m_isEOF = false;
    m_boxLimit = (std::max)(m_fileSize, static_cast<int64_t>(moovBox));
    return readChildBoxes(BoxHeader(MKTAG('m', 'o', 'o', 'v'), 8, static_cast<int64_t>(moovBox) - 8));
}
