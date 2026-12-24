// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MATROSKA_PARSER_H
#define MATROSKA_PARSER_H

// #include "avcodecs.h"
#include <map>
#include <string>
#include <vector>

#include "aac.h"
#include "abstractStreamReader.h"
#include "avPacket.h"
#include "bitmapSubtitles.h"
#include "ioContextDemuxer.h"
#include "matroskaIds.h"

typedef IOContextTrackType MatroskaTrackType;
typedef Track MatroskaTrack;

// WebM stores WebVTT as D_WEBVTT/ and its kind: SUBTITLES, CAPTIONS, DESCRIPTIONS or METADATA, all in the same form.
// Only SUBTITLES was recognised, so captions and descriptions were not read at all. METADATA is not text to be shown
// and is still not read.
inline bool isWebmVttText(const std::string& codecId)
{
    return codecId == "D_WEBVTT/SUBTITLES" || codecId == "D_WEBVTT/CAPTIONS" || codecId == "D_WEBVTT/DESCRIPTIONS";
}

class ParsedH264TrackData : public ParsedTrackPrivData
{
   public:
    ParsedH264TrackData(uint8_t* buff, int size);
    ~ParsedH264TrackData() override = default;
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    void setStartCodeRule(const std::string& rule) override;
    // Whether the block's first NAL unit fits in it, as every block of the track has it (nextNal)
    [[nodiscard]] bool firstUnitFits(const uint8_t* buff, int size) const;

   protected:
    // For a codec whose private data has another form, which its own class reads
    ParsedH264TrackData() : m_nalSize(0), m_firstExtract(true) {}

    uint8_t m_nalSize;
    bool m_firstExtract;

    std::vector<std::vector<uint8_t>> m_spsPpsList;
    // NAL type to 3 or 4. Empty means four throughout, which is what this has always written.
    std::map<int, int> m_startCodeByType;

    void writeNalHeader(uint8_t*& dst, int nalType) const;
    // The NAL type sits in a different place in each codec, and it is what the rule is keyed on.
    [[nodiscard]] virtual int nalTypeOf(const uint8_t* nal, int size) const;
    [[nodiscard]] size_t getSPSPPSLen() const;
    int writeSPSPPS(uint8_t* dst) const;
    virtual bool spsppsExists(uint8_t* buff, int size);
    bool nextNal(const uint8_t* curPos, const uint8_t* end, uint32_t& elSize) const;
    // The units of the CodecPrivate a first block that carries its own parameter sets still needs (HEVC: its prefix
    // SEI, ParsedH265TrackData), and whether a unit type is a parameter set or a delimiter, which they come after
    [[nodiscard]] virtual std::vector<const std::vector<uint8_t>*> privUnitsMissingFrom(const uint8_t* buff,
                                                                                        int size) const
    {
        return {};
    }
    [[nodiscard]] virtual bool isSetOrDelimiter(int nalType) const { return false; }
};

class ParsedH265TrackData final : public ParsedH264TrackData
{
   public:
    ParsedH265TrackData(const uint8_t* buff, int size);
    ~ParsedH265TrackData() override = default;

    bool spsppsExists(uint8_t* buff, int size) override;

   protected:
    [[nodiscard]] int nalTypeOf(const uint8_t* nal, int size) const override;
    [[nodiscard]] std::vector<const std::vector<uint8_t>*> privUnitsMissingFrom(const uint8_t* buff,
                                                                                int size) const override;
    [[nodiscard]] bool isSetOrDelimiter(int nalType) const override;
};

class ParsedH266TrackData final : public ParsedH264TrackData
{
   public:
    ParsedH266TrackData(const uint8_t* buff, int size);
    ~ParsedH266TrackData() override = default;

    bool spsppsExists(uint8_t* buff, int size) override;

   protected:
    [[nodiscard]] int nalTypeOf(const uint8_t* nal, int size) const override;
};

class ParsedAV1TrackData final : public ParsedTrackPrivData
{
   public:
    ParsedAV1TrackData(const uint8_t* buff, int size);
    ~ParsedAV1TrackData() override = default;
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;

   private:
    std::vector<std::vector<uint8_t>> m_configOBUs;  // start-code-prefixed config OBUs
    bool m_firstExtract;
};

class ParsedAC3TrackData final : public ParsedTrackPrivData
{
   public:
    ParsedAC3TrackData(uint8_t* buff, int size);
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    ~ParsedAC3TrackData() override = default;

   private:
    bool m_firstPacket;
    bool m_shortHeaderMode;
};

class ParsedAACTrackData final : public ParsedTrackPrivData
{
   public:
    // sampleRate and channels: the track's own, for a track without CodecPrivate
    ParsedAACTrackData(uint8_t* buff, int size, int sampleRate, int channels);
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    ~ParsedAACTrackData() override = default;
    // Whether a block's frame can be one of the track: 1 or 0, -1 where the track's frames are not checked
    [[nodiscard]] int frameFits(const uint8_t* buff, int size) const;
    // Whether a block of this size goes into one ADTS frame with the header extractData puts in front of it
    [[nodiscard]] bool fitsAdtsFrame(int size) const;
    // The time of one frame of the track by its AudioSpecificConfig, in ns; 0 where not known
    [[nodiscard]] int64_t frameNs() const { return m_frameNs; }
    // Whether a block of this size cannot be a frame of the track: no ADTS frame can hold it, or (where frameFits
    // checks the frames) no frame of the configuration is so large
    [[nodiscard]] bool cannotBeFrame(const int size) const
    {
        return !fitsAdtsFrame(size) || (framesChecked() && size > 6144);
    }
    // Whether frameFits checks the frames of this track (else it answers -1)
    [[nodiscard]] bool framesChecked() const
    {
        return (m_frameObject == 1 || m_frameObject == 2 || m_frameObject == 4) && m_frameChannels >= 1 &&
               m_frameChannels <= 7;
    }

   private:
    AACCodec m_aacRaw;
    // of the AudioSpecificConfig, for frameFits: the object type of the frames (of the core, for HE-AAC) and the
    // channel configuration
    int m_frameObject = 0;
    int m_frameChannels = 0;
    int64_t m_frameNs = 0;
};

class ParsedLPCMTrackData final : public ParsedTrackPrivData
{
   public:
    ParsedLPCMTrackData(MatroskaTrack* track);
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    ~ParsedLPCMTrackData() override = default;

   private:
    bool m_convertBytes;
    uint16_t m_bitdepth;
    uint16_t m_channels;
    MemoryBlock m_waveBuffer;
};

// The text of a WebVTT cue as SRT text: <i>, <b> and <u> kept, the other tags dropped with their text kept, the
// character references turned into their characters (Matroska S_TEXT/WEBVTT, and WebVTT in an MP4 file)
std::string webVttToSrtText(const std::string& cue);
// The text of an ASS or SSA event block as SRT text, its styles and override codes but italic, bold and underline left
// out
std::string assToSrtText(const std::string& event);

class ParsedSRTTrackData final : public ParsedTrackPrivData
{
   public:
    // The text subtitle formats of Matroska, all handed on as SRT: S_TEXT/UTF8 as it is, and the others turned into
    // its text, which keeps italic, bold and underline and drops what SRT cannot carry.
    enum class Form
    {
        Srt,     // S_TEXT/UTF8, S_TEXT/ASCII
        Ass,     // S_TEXT/ASS, S_TEXT/SSA
        WebVtt,  // S_TEXT/WEBVTT: the cue text
        WebmVtt  // D_WEBVTT/SUBTITLES: the cue identifier and settings lines first
    };
    ParsedSRTTrackData(uint8_t* buff, int size, Form form = Form::Srt);
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    ~ParsedSRTTrackData() override = default;

   private:
    int m_packetCnt;
    Form m_form;
};

class ParsedVC1TrackData final : public ParsedTrackPrivData
{
   public:
    // decSpecStruc: the CodecPrivate is a VC1DecSpecStruc (V_VC1) rather than a bitmap header (V_MS/VFW/FOURCC).
    ParsedVC1TrackData(uint8_t* buff, int size, bool decSpecStruc = false);
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    ~ParsedVC1TrackData() override = default;

   private:
    std::vector<uint8_t> m_seqHeader;
    bool m_firstPacket;
};

class ParsedFLACTrackData final : public ParsedTrackPrivData
{
   public:
    ParsedFLACTrackData(uint8_t* buff, int size);
    ~ParsedFLACTrackData() override = default;
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;

   private:
    bool m_firstPacket;
    std::vector<uint8_t> m_codecPrivate;
};

// VP8 and VP9: each block is one frame and has no framing of its own. It is framed as VpxStreamReader reads it, a
// start code, the frame escaped as in H.264, and a stop byte 0x80.
class ParsedVpxTrackData final : public ParsedTrackPrivData
{
   public:
    ParsedVpxTrackData() = default;
    ~ParsedVpxTrackData() override = default;
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
};

// Vorbis and ALAC: each packet gets a 4 byte big endian length in front, and the first one the track's CodecPrivate in
// front of that, behind an 8 character mark ("VORBISCP", "ALACCPRV") and its length. Their readers read both.
class ParsedMarkedTrackData final : public ParsedTrackPrivData
{
   public:
    ParsedMarkedTrackData(const char* mark, const uint8_t* buff, int size);
    ~ParsedMarkedTrackData() override = default;
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;

   private:
    char m_mark[8];
    std::vector<uint8_t> m_codecPrivate;
    bool m_firstPacket = true;
};

// A track copied as it is into a Matroska output (MatroskaCopyStreamReader). Each block becomes a record that carries
// what the copy needs and the reader cannot find again: "MKCP", the time and the duration (8 bytes each, big endian,
// internal clock, the duration -1 when the block gives none), the keyframe flag (1 byte), the BlockAdditions body
// (4 byte length, then the bytes) and the block itself (4 byte length, then the bytes).
class ParsedCopyTrackData final : public ParsedTrackPrivData
{
   public:
    ParsedCopyTrackData() = default;
    ~ParsedCopyTrackData() override = default;
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    void setBlockAdditions(const uint8_t* body, const int size) override { m_additions.assign(body, body + size); }

   private:
    std::vector<uint8_t> m_additions;
};

class ParsedOpusTrackData final : public ParsedTrackPrivData
{
   public:
    ParsedOpusTrackData(uint8_t* buff, int size);
    ~ParsedOpusTrackData() override = default;
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    // The DiscardPadding of the block whose packet comes next, in nanoseconds: it goes with that packet (extractData)
    void setEndPadding(const int64_t nanoseconds) { m_endPaddingNs = nanoseconds; }
    // Whether a block can be a packet of the track: 1 or 0, -1 where its OpusHead cannot be read
    [[nodiscard]] int packetFits(const uint8_t* buff, int size) const;

   private:
    bool m_firstPacket;
    int64_t m_endPaddingNs = 0;
    std::vector<uint8_t> m_codecPrivate;
};

// A bitmap subtitle track of another format, DVD (S_VOBSUB) or DVB (S_DVBSUB), its pictures redrawn as PGS display
// sets with their "PG" headers, read on as a PGS track.
class ParsedBitmapSubTrackData final : public ParsedTrackPrivData
{
   public:
    explicit ParsedBitmapSubTrackData(BitmapSubDecoder* decoder) : m_decoder(decoder) {}
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;
    bool finish(MediaPacket* pkt) override;
    [[nodiscard]] bool rateGuessed() const { return m_decoder->rateGuessed(); }

   private:
    std::unique_ptr<BitmapSubDecoder> m_decoder;
};

class ParsedPGTrackData final : public ParsedTrackPrivData
{
   public:
    ParsedPGTrackData() = default;
    ~ParsedPGTrackData() override = default;
    void extractData(MediaPacket* pkt, uint8_t* buff, int size) override;

   private:
    int64_t m_lastEnd = 0;  // the last decoding time given, in 90 kHz: the next display set does not go before it
};

// A track of a Matroska file. The fields are those of the Audio element, 0 in a track that has none.
struct MkvTrack final : MatroskaTrack
{
    uint16_t channels = 0;
    uint16_t bitsPerSample = 0;
    int coreRate = 0;    // SamplingFrequency
    int outputRate = 0;  // OutputSamplingFrequency, or the SamplingFrequency where that comes last
};

#endif  // MATROSKA_PARSER_H
