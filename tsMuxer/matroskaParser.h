// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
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

typedef IOContextTrackType MatroskaTrackType;
typedef Track MatroskaTrack;

// Element IDs as stored, marker bits kept
constexpr uint32_t kIdEBML = 0x1A45DFA3;
constexpr uint32_t kIdEBMLVersion = 0x4286;
constexpr uint32_t kIdEBMLReadVersion = 0x42F7;
constexpr uint32_t kIdEBMLMaxIDLength = 0x42F2;
constexpr uint32_t kIdEBMLMaxSizeLength = 0x42F3;
constexpr uint32_t kIdDocType = 0x4282;
constexpr uint32_t kIdDocTypeVersion = 0x4287;
constexpr uint32_t kIdDocTypeReadVersion = 0x4285;
constexpr uint32_t kIdEditionEntry = 0x45B9;
constexpr uint32_t kIdChapterAtom = 0xB6;
constexpr uint32_t kIdChapterTimeStart = 0x91;
constexpr uint32_t kIdChapterTimeEnd = 0x92;
constexpr uint32_t kIdChapterDisplay = 0x80;
constexpr uint32_t kIdChapString = 0x85;
constexpr uint32_t kIdChapLanguage = 0x437C;
constexpr uint32_t kIdEditionUID = 0x45BC;
constexpr uint32_t kIdEditionFlagDefault = 0x45DB;
constexpr uint32_t kIdChapterUID = 0x73C4;
constexpr uint32_t kIdChapterFlagHidden = 0x98;
constexpr uint32_t kIdChapterFlagEnabled = 0x4598;
constexpr uint32_t kIdChapLanguageBCP47 = 0x437D;
constexpr uint32_t kIdEditionFlagOrdered = 0x45DD;
constexpr uint32_t kIdVoid = 0xEC;
constexpr uint32_t kIdCRC32 = 0xBF;
constexpr uint32_t kIdSegment = 0x18538067;
constexpr uint32_t kIdInfo = 0x1549A966;
constexpr uint32_t kIdTracks = 0x1654AE6B;
constexpr uint32_t kIdCues = 0x1C53BB6B;
constexpr uint32_t kIdTags = 0x1254C367;
constexpr uint32_t kIdSeekHead = 0x114D9B74;
constexpr uint32_t kIdCluster = 0x1F43B675;
constexpr uint32_t kIdChapters = 0x1043A770;
constexpr uint32_t kIdAttachments = 0x1941A469;
constexpr uint32_t kIdAttachedFile = 0x61A7;
constexpr uint32_t kIdFileDescription = 0x467E;
constexpr uint32_t kIdFileName = 0x466E;
constexpr uint32_t kIdFileMediaType = 0x4660;
constexpr uint32_t kIdFileData = 0x465C;
constexpr uint32_t kIdFileUID = 0x46AE;
constexpr uint32_t kIdTimestampScale = 0x2AD7B1;
constexpr uint32_t kIdDuration = 0x4489;
constexpr uint32_t kIdTitle = 0x7BA9;
constexpr uint32_t kIdWritingApp = 0x5741;
constexpr uint32_t kIdMuxingApp = 0x4D80;
constexpr uint32_t kIdSegmentUUID = 0x73A4;
constexpr uint32_t kIdTrackEntry = 0xAE;
constexpr uint32_t kIdTrackNumber = 0xD7;
constexpr uint32_t kIdTrackUID = 0x73C5;
constexpr uint32_t kIdTrackType = 0x83;
constexpr uint32_t kIdAudio = 0xE1;
constexpr uint32_t kIdVideo = 0xE0;
constexpr uint32_t kIdCodecID = 0x86;
constexpr uint32_t kIdCodecPrivate = 0x63A2;
constexpr uint32_t kIdSeekPreRoll = 0x56BB;
constexpr uint32_t kIdCodecDelay = 0x56AA;
constexpr uint32_t kIdName = 0x536E;
constexpr uint32_t kIdLanguage = 0x22B59C;
constexpr uint32_t kIdLanguageBCP47 = 0x22B59D;
constexpr uint32_t kIdFlagEnabled = 0xB9;
constexpr uint32_t kIdFlagDefault = 0x88;
constexpr uint32_t kIdFlagLacing = 0x9C;
constexpr uint32_t kIdDefaultDuration = 0x23E383;
constexpr uint32_t kIdContentEncodings = 0x6D80;
constexpr uint32_t kIdContentEncoding = 0x6240;
constexpr uint32_t kIdDisplayWidth = 0x54B0;
constexpr uint32_t kIdDisplayHeight = 0x54BA;
constexpr uint32_t kIdPixelWidth = 0xB0;
constexpr uint32_t kIdPixelHeight = 0xBA;
constexpr uint32_t kIdDisplayUnit = 0x54B2;
constexpr uint32_t kIdDiscardPadding = 0x75A2;
constexpr uint32_t kIdPixelCropBottom = 0x54AA;
constexpr uint32_t kIdPixelCropTop = 0x54BB;
constexpr uint32_t kIdPixelCropLeft = 0x54CC;
constexpr uint32_t kIdPixelCropRight = 0x54DD;
constexpr uint32_t kIdFieldOrder = 0x9D;
constexpr uint32_t kIdProjection = 0x7670;
constexpr uint32_t kIdFlagForced = 0x55AA;
constexpr uint32_t kIdFlagHearingImpaired = 0x55AB;
constexpr uint32_t kIdFlagVisualImpaired = 0x55AC;
constexpr uint32_t kIdFlagTextDescriptions = 0x55AD;
constexpr uint32_t kIdFlagOriginal = 0x55AE;
constexpr uint32_t kIdFlagCommentary = 0x55AF;
constexpr uint32_t kIdFlagInterlaced = 0x9A;
constexpr uint32_t kIdStereoMode = 0x53B8;
constexpr uint32_t kIdAlphaMode = 0x53C0;
constexpr uint32_t kIdMaxBlockAdditionID = 0x55EE;
constexpr uint32_t kIdBlockAdditionMapping = 0x41E4;
constexpr uint32_t kIdBlockAddIDType = 0x41E7;
constexpr uint32_t kIdBlockAddIDExtraData = 0x41ED;
constexpr uint32_t kIdBlockAdditions = 0x75A1;
constexpr uint32_t kIdColour = 0x55B0;
constexpr uint32_t kIdMatrixCoefficients = 0x55B1;
constexpr uint32_t kIdRange = 0x55B9;
constexpr uint32_t kIdTransferCharacteristics = 0x55BA;
constexpr uint32_t kIdPrimaries = 0x55BB;
constexpr uint32_t kIdMaxCLL = 0x55BC;
constexpr uint32_t kIdMaxFALL = 0x55BD;
constexpr uint32_t kIdMasteringMetadata = 0x55D0;
constexpr uint32_t kIdPrimaryRChromaticityX = 0x55D1;
constexpr uint32_t kIdPrimaryRChromaticityY = 0x55D2;
constexpr uint32_t kIdPrimaryGChromaticityX = 0x55D3;
constexpr uint32_t kIdPrimaryGChromaticityY = 0x55D4;
constexpr uint32_t kIdPrimaryBChromaticityX = 0x55D5;
constexpr uint32_t kIdPrimaryBChromaticityY = 0x55D6;
constexpr uint32_t kIdWhitePointChromaticityX = 0x55D7;
constexpr uint32_t kIdWhitePointChromaticityY = 0x55D8;
constexpr uint32_t kIdLuminanceMax = 0x55D9;
constexpr uint32_t kIdLuminanceMin = 0x55DA;
constexpr uint32_t kIdSamplingFrequency = 0xB5;
constexpr uint32_t kIdOutputSamplingFrequency = 0x78B5;
constexpr uint32_t kIdBitDepth = 0x6264;
constexpr uint32_t kIdChannels = 0x9F;
constexpr uint32_t kIdCuePoint = 0xBB;
constexpr uint32_t kIdCueTime = 0xB3;
constexpr uint32_t kIdCueTrackPositions = 0xB7;
constexpr uint32_t kIdCueTrack = 0xF7;
constexpr uint32_t kIdCueClusterPosition = 0xF1;
constexpr uint32_t kIdCueRelativePosition = 0xF0;
constexpr uint32_t kIdCueDuration = 0xB2;
constexpr uint32_t kIdTag = 0x7373;
constexpr uint32_t kIdTargets = 0x63C0;
constexpr uint32_t kIdTagTrackUID = 0x63C5;
constexpr uint32_t kIdSimpleTag = 0x67C8;
constexpr uint32_t kIdTagName = 0x45A3;
constexpr uint32_t kIdTagString = 0x4487;
constexpr uint32_t kIdTagLanguageBCP47 = 0x447B;
constexpr uint32_t kIdSeek = 0x4DBB;
constexpr uint32_t kIdSeekID = 0x53AB;
constexpr uint32_t kIdSeekPosition = 0x53AC;
constexpr uint32_t kIdTimestamp = 0xE7;
constexpr uint32_t kIdBlockGroup = 0xA0;
constexpr uint32_t kIdSimpleBlock = 0xA3;
constexpr uint32_t kIdBlock = 0xA1;
constexpr uint32_t kIdBlockDuration = 0x9B;
constexpr uint32_t kIdReferenceBlock = 0xFB;
constexpr uint32_t kIdDocTypeExtension = 0x4281;
constexpr uint32_t kIdPosition = 0xA7;
constexpr uint32_t kIdPrevSize = 0xAB;
constexpr uint32_t kIdSilentTracks = 0x5854;
constexpr uint32_t kIdUncompressedFourCC = 0x2EB524;
constexpr uint32_t kIdFrameRate = 0x2383E3;
constexpr uint32_t kIdAspectRatioType = 0x54B3;
constexpr uint32_t kIdCodecName = 0x258688;
constexpr uint32_t kIdCodecInfoURL = 0x3B4040;
constexpr uint32_t kIdCodecDownloadURL = 0x26B240;
constexpr uint32_t kIdMinCache = 0x6DE7;
constexpr uint32_t kIdMaxCache = 0x6DF8;
constexpr uint32_t kIdTrackTimestampScale = 0x23314F;
constexpr uint32_t kIdContentCompression = 0x5034;
constexpr uint32_t kIdContentCompAlgo = 0x4254;
constexpr uint32_t kIdContentCompSettings = 0x4255;
constexpr uint32_t kIdDateUTC = 0x4461;

constexpr auto kCodecV_MPEGH_ISO_HEVC = "V_MPEGH/ISO/HEVC";
constexpr auto kCodecV_MPEGI_ISO_VVC = "V_MPEGI/ISO/VVC";
constexpr auto kCodecV_MPEG4_ISO_AVC = "V_MPEG4/ISO/AVC";
constexpr auto kCodecV_MS_VFW_FOURCC = "V_MS/VFW/FOURCC";
constexpr auto kCodecV_VC1 = "V_VC1";
constexpr auto kCodecA_MS_ACM = "A_MS/ACM";
constexpr auto kCodecA_AC3 = "A_AC3";
constexpr auto kCodecS_TEXT_UTF8 = "S_TEXT/UTF8";
constexpr auto kCodecS_TEXT_ASCII = "S_TEXT/ASCII";
constexpr auto kCodecS_TEXT_ASS = "S_TEXT/ASS";
constexpr auto kCodecS_TEXT_SSA = "S_TEXT/SSA";
constexpr auto kCodecS_TEXT_WEBVTT = "S_TEXT/WEBVTT";
constexpr auto kCodecD_WEBVTT_SUBTITLES = "D_WEBVTT/SUBTITLES";
constexpr auto kCodecA_AAC = "A_AAC";
constexpr auto kCodecA_PCM_INT_BIG = "A_PCM/INT/BIG";
constexpr auto kCodecA_PCM_INT_LIT = "A_PCM/INT/LIT";
constexpr auto kCodecA_PCM_FLOAT_IEEE = "A_PCM/FLOAT/IEEE";
constexpr auto kCodecS_HDMV_PGS = "S_HDMV/PGS";
constexpr auto kCodecS_VOBSUB = "S_VOBSUB";
constexpr auto kCodecS_DVBSUB = "S_DVBSUB";
constexpr auto kCodecV_AV1 = "V_AV1";
constexpr auto kCodecV_VP8 = "V_VP8";
constexpr auto kCodecV_VP9 = "V_VP9";
constexpr auto kCodecA_VORBIS = "A_VORBIS";
constexpr auto kCodecA_ALAC = "A_ALAC";
constexpr auto kCodecA_WAVPACK4 = "A_WAVPACK4";
constexpr auto kCodecA_DTS = "A_DTS";
constexpr auto kCodecA_EAC3 = "A_EAC3";
constexpr auto kCodecA_TRUEHD = "A_TRUEHD";
constexpr auto kCodecA_MPEG_L3 = "A_MPEG/L3";
constexpr auto kCodecV_MPEG2 = "V_MPEG2";
constexpr auto kCodecV_MPEG1 = "V_MPEG1";
constexpr auto kCodecA_MLP = "A_MLP";
constexpr auto kCodecA_DTS_EXPRESS = "A_DTS/EXPRESS";
constexpr auto kCodecA_FLAC = "A_FLAC";
constexpr auto kCodecA_OPUS = "A_OPUS";
// WebM stores WebVTT as D_WEBVTT/ and its kind: SUBTITLES, CAPTIONS, DESCRIPTIONS or METADATA, all in the same form.
// Only SUBTITLES was recognised, so captions and descriptions were not read at all. METADATA is not text to be shown
// and is still not read.
inline bool isWebmVttText(const std::string& codecId)
{
    return codecId == "D_WEBVTT/SUBTITLES" || codecId == "D_WEBVTT/CAPTIONS" || codecId == "D_WEBVTT/DESCRIPTIONS";
}
// Deepest nesting of masters the reader accepts, and the highest EBMLReadVersion it reads
constexpr int kMaxElementDepth = 16;
constexpr uint64_t kEbmlVersionMax = 1;

// Bits of Track::flags
constexpr int kTrackFlagEnabled = 1;
constexpr int kTrackFlagDefault = 2;
constexpr int kTrackFlagLacing = 4;

// StereoMode values of a picture whose block holds both eyes
constexpr unsigned kStereoBothLeftFirst = 13;
constexpr unsigned kStereoBothRightFirst = 14;

// Video StereoMode 0 to 3
enum class MkvEyeMode
{
    MONO = 0,
    RIGHT = 1,
    LEFT = 2,
    BOTH = 3
};

// Video AspectRatioType
enum class MkvAspectRatioMode
{
    FREE = 0,
    KEEP = 1,
    FIXED = 2
};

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

typedef struct MkvVideoTrack : MatroskaTrack
{
    int pixel_width;
    int pixel_height;
    int display_width;
    int display_height;

    uint32_t fourcc;

    MkvAspectRatioMode ar_mode;
    MkvEyeMode eye_mode;

    //..
} MkvVideoTrack;

typedef struct MkvAudioTrack : MatroskaTrack
{
    uint16_t channels;
    uint16_t bitdepth;
    int internal_samplerate;
    int samplerate;
    int block_align;

    /* real audio header */
    int coded_framesize;
    int sub_packet_h;
    int frame_size;
    int sub_packet_size;
    int sub_packet_cnt;
    int pkt_cnt;
    uint8_t* buf;
    //..
} MkvAudioTrack;

typedef struct MkvSubtitleTrack : MatroskaTrack
{
    int ass;
    //..
} MkvSubtitleTrack;

#endif  // MATROSKA_PARSER_H
