// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef TS_PACKET_H_
#define TS_PACKET_H_

#include <memory.h>
#include <types/types.h>

#include <map>
#include <set>

#include "avPacket.h"
#include "bitStream.h"
#include "vodCoreException.h"
#include "vod_common.h"

// H.222 Table 2-45 - Program and program element descriptor
enum class TSDescriptorTag
{
    // Bu-ray specifications
    HDMV = 0x05,          // HDMV registration descriptor
    COPY_CONTROL = 0x88,  // ATSC_CA_descriptor

    // IUT Rec. H.222
    VIDEO_STREAM = 0x02,  // video_stream_descriptor (MPEG-1 and MPEG-2 video)
    REGISTRATION = 0x05,  // registration_descriptor
    CAS = 0x09,           // CA_descriptor
    LANG = 0x0A,          // ISO_639_language_descriptor
    AAC4 = 0x1C,          // MPEG-4_AAC_audio_descriptor
    AVC = 0x28,           //
    AAC2 = 0x2B,          // MPEG-2_AAC_audio_descriptor
    HEVC = 0x38,
    VVC = 0x39,
    DVB_TELETEXT = 0x56,    // EBU teletext_descriptor, EN 300 468
    DVB_SUBTITLING = 0x59,  // subtitling_descriptor, the bitmap subtitles of EN 300 743
    DVB_AC3 = 0x6A,         // AC-3_descriptor, EN 300 468 annex D
    DVB_EAC3 = 0x7A,        // enhanced_AC-3_descriptor, EN 300 468 annex D
    DVB_DTS = 0x7B,         // DTS_descriptor, EN 300 468 annex G
    DVB_AAC = 0x7C,         // AAC_descriptor, EN 300 468 annex H
    DVB_EXTENSION = 0x7F,   // DVB extension_descriptor (used for opus_audio_descriptor)
    LPCM = 0x80,
    AC3 = 0x81,
    EAC3 = 0xCC
};

static constexpr int SYSTEM_START_CODE = 0xb9;

static constexpr int DEFAULT_PCR_PID = 4097;
static constexpr int DEFAULT_PMT_PID = 256;

// IUT Rec. H.222 Table 2-22 - Stream_id assignments
enum PesStreamId
{
    PES_INT_SUB_ID = 0x20,
    PES_INT_AC3_ID = 0x80,
    PES_INT_DTS_ID = 0x8a,
    PES_PROGRAM_STREAM_MAP = 0xbc,
    PES_PRIVATE_DATA1 = 0xbd,
    PADDING_STREAM = 0xbe,
    PES_PRIVATE_DATA2 = 0xbf,
    LPCM_ID = 0xa0,
    PES_AUDIO_ID = 0xc0,
    PES_VIDEO_ID = 0xe0,
    PES_HEVC_ID = 0xe1,
    PES_VVC_ID = 0xe1,
    PES_VC1_ID = 0xfd,
    PROGRAM_STREAM_DIRECTORY = 0xff
};

enum class StreamType
{
    // Blu-ray Disk Specifiction Table 5-22 - stream_coding_type
    VIDEO_MPEG2 = 0x02,             // MPEG-2 video stream for Primary / Secondary video
    VIDEO_H264 = 0x1b,              // MPEG-4 AVC video stream for Primary / Secondary video
    VIDEO_MVC = 0x20,               // forbidden (Used for ProgramInfo_SS() in 5.4.7.6)
    VIDEO_H265 = 0x24,              // MPEG-H HEVC video stream for Primary / Secondary video
    VIDEO_VC1 = 0xea,               // SMPTE VC-1 video stream for Primary / Secondary video
    AUDIO_LPCM = 0x80,              // HDMV LPCM audio stream for Primary audio
    AUDIO_AC3 = 0x81,               // Dolby Digital (AC-3) audio stream for Primary audio
    AUDIO_DTS = 0x82,               // DTS audio stream for Primary audio
    AUDIO_TRUE_HD = 0x83,           // Dolby Lossless audio stream for Primary audio
    AUDIO_EAC3 = 0x84,              // Dolby Digital Plus audio stream for Primary audio
    AUDIO_DTS_HD = 0x85,            // DTS-HD audio stream except XLL for Primary audio
    AUDIO_DTS_HD_MA = 0x86,         // DTS-HD audio stream XLL for Primary audio
    AUDIO_DRA = 0x87,               // DRA audio stream for Primary audio
    AUDIO_DRA_EXT = 0x88,           // DRA Extension audio stream for Primary audio
    AUDIO_EAC3_SECONDARY = 0xA1,    // Dolby Digital Plus audio stream for Secondary audio
    AUDIO_DTS_HD_SECONDARY = 0xA2,  // DTS-HD audio stream for Secondary audio stream
    SUB_PGS = 0x90,                 // Presentation Graphics stream
    SUB_IGS = 0x91,                 // Interactive Graphics stream
    SUB_TGS = 0x92,                 // Text subtitle stream

    // IUT-T REC. H.222 | ISO/IEC 13818-1 Table 2-34 - Stream type assignments
    RESERVED = 0x00,         // ITU-T | ISO/IEC Reserved
    VIDEO_MPEG1 = 0x01,      // ISO/IEC 11172-2 Video
    AUDIO_MPEG1 = 0x03,      // ISO/IEC 11172-3 Audio
    AUDIO_MPEG2 = 0x04,      // ISO/IEC 13818-3 Audio
    PRIVATE_SECTION = 0x05,  // private_sections
    PRIVATE_DATA = 0x06,     // PES packets containing private data
    AUDIO_AAC = 0x0f,        // ISO/IEC 13818-7 Audio with ADTS transport syntax
    VIDEO_MPEG4 = 0x10,      // ISO/IEC 14496-2 Visual
    AUDIO_AAC_RAW = 0x11,    // ISO/IEC 14496-3 Audio with the LATM transport syntax
    VIDEO_SUB_H265 = 0x25,   // HEVC temporal video subset, profile as per of H265 Annex A
    AUDIO_MHAS_MAIN = 0x2d,  // ISO/IEC 23008-3 Audio with MHAS transport syntax _ main stream
    AUDIO_MHAS_AUX = 0x2e,   // ISO/IEC 23008-3 Audio with MHAS transport syntax - auxiliary stream
    VIDEO_H266 = 0x33,       // VVC video stream, profile as per H266 Annex A

    // ATSC
    VIDEO_DCII_ATSC = 0x80,  // DigiCipher II video, identical to ITU-T Rec. H.262
    AUDIO_AC3_ATSC = 0x81,   // E-AC-3 A/52:2018
    SUB_SCTE27_ATSC = 0x82,  // SCTE-27 Subtitling
    DATA_ISOCH_ATSC = 0x83,  // SCTE-19 Isochronous data | Reserved
    AUDIO_EAC3_ATSC = 0x87,  // E-AC-3 A/52:2018
    AUDIO_DTS_ATSC = 0x88,   // E-AC-3 A / 107(ATSC 2.0)

    // DVB
    SUB_DVB = 0x06,  // DVB Subtitles
};

bool isAudioStreamType(StreamType stream_coding_type);
bool isVideoStreamType(StreamType stream_coding_type);

// A transport stream packet header and its adaptation field, laid over the bytes of a packet. A packet is found at any
// byte offset when a stream has lost its sync, so the two are packed: read at any address, with the same bit layout.
#pragma pack(push, 1)
struct AdaptiveField
{
    static constexpr unsigned ADAPTIVE_FIELD_LEN = 2;

    unsigned int length : 8;

    unsigned int afExtension : 1;  // Adaptation field extension flag
    unsigned int transportPrivateData : 1;
    unsigned int splicingPoint : 1;
    unsigned int opcrExist : 1;
    unsigned int pcrExist : 1;
    unsigned int priorityIndicator : 1;
    unsigned int randomAccessIndicator : 1;
    unsigned int discontinuityIndicator : 1;

    unsigned getPCR32()
    {
        const auto pcr = UnalignedPtr<uint32_t>(reinterpret_cast<uint8_t*>(this) + ADAPTIVE_FIELD_LEN);
        return my_ntohl(*pcr);
        // return my_ntohl(*pcr) * 0.95;
    }

    int64_t getPCR33()
    {
        const auto pcr = UnalignedPtr<uint32_t>(reinterpret_cast<uint8_t*>(this) + ADAPTIVE_FIELD_LEN);
        const auto pcrLo = reinterpret_cast<uint8_t*>(this) + ADAPTIVE_FIELD_LEN + sizeof(uint32_t);
        return (static_cast<int64_t>(my_ntohl(*pcr)) << 1) + (*pcrLo >> 7);
    }

    void setPCR33(const int64_t value)
    {
        const auto pcr = UnalignedPtr<uint32_t>(reinterpret_cast<uint8_t*>(this) + ADAPTIVE_FIELD_LEN);
        *pcr = my_htonl(static_cast<uint32_t>(value >> 1));
        const auto pcrLo = reinterpret_cast<uint8_t*>(this) + ADAPTIVE_FIELD_LEN + sizeof(uint32_t);
        pcrLo[0] = static_cast<uint8_t>((value & 1) << 7 | 0x7e);
        pcrLo[1] = 0;  // 41-42 bits of pcr
    }
};

struct TSPacket
{
    // static const unsigned TS_FRAME_SIZE = 188;
    static constexpr unsigned TS_FRAME_SYNC_BYTE = 0x47;
    static constexpr int TS_HEADER_SIZE = 4;

    static constexpr unsigned DATA_EXIST_BIT_VAL = 0x10000000;
    static constexpr unsigned PCR_BIT_VAL = 0x1000;

    unsigned int syncByte : 8;
    unsigned int PIDHi : 5;
    unsigned int priority : 1;
    unsigned int payloadStart : 1;
    unsigned int tei : 1;  // Transport Error Indicator
    unsigned int PIDLow : 8;

    /*
    unsigned int sc: 2;         // scrambling control
    unsigned int afExists: 1;   // adaptive field exist
    unsigned int dataExists: 1;
    unsigned int counter: 4;    //Continuity counter
    */

    unsigned int counter : 4;  // Continuity counter
    unsigned int dataExists : 1;
    unsigned int afExists : 1;  // adaptive field exist
    unsigned int sc : 2;        // scrambling control

    [[nodiscard]] int getPID() const { return PIDHi << 8 | PIDLow; }

    void setPID(const int pid)
    {
        PIDHi = static_cast<uint8_t>(pid >> 8);
        PIDLow = static_cast<uint8_t>(pid);
    }

    [[nodiscard]] int getHeaderSize() const { return TS_HEADER_SIZE + (afExists ? adaptiveField.length + 1 : 0); }

    static uint32_t getPCRDif32(const uint32_t nextPCR, const uint32_t curPCR)
    {
        if (nextPCR >= curPCR)
            return nextPCR - curPCR;
        return nextPCR + (UINT_MAX - curPCR);
    }

    static int64_t getPCRDif33(const int64_t nextPCR, const int64_t curPCR)
    {
        if (nextPCR >= curPCR)
            return nextPCR - curPCR;
        if (nextPCR < 0x40000000LL && curPCR > 0x1c0000000LL)
            return nextPCR + (0x1ffffffffLL - curPCR) + 1;

        return nextPCR - curPCR;
    }

    AdaptiveField adaptiveField;
};
#pragma pack(pop)
static_assert(offsetof(TSPacket, adaptiveField) == TSPacket::TS_HEADER_SIZE, "the adaptation field follows the header");

class AbstractStreamReader;
class MPEGStreamReader;
class SimplePacketizerReader;

struct BluRayCoarseInfo
{
    uint32_t m_coarsePts;
    uint32_t m_fineRefID;
    uint32_t m_pktCnt;
    BluRayCoarseInfo(const uint32_t coarsePts, const uint32_t fineRefID, const uint32_t pktCnt)
        : m_coarsePts(coarsePts), m_fineRefID(fineRefID), m_pktCnt(pktCnt)
    {
    }
};

struct PMTIndexData
{
    uint32_t m_pktCnt;
    uint32_t m_frameLen;
    PMTIndexData(const uint32_t pktCnt, const uint32_t frameLen) : m_pktCnt(pktCnt), m_frameLen(frameLen) {}
};

typedef std::map<uint64_t, PMTIndexData> PMTIndex;

// The room kept for the descriptors of one track in the program map. getTSDescriptor writes no more than this.
static constexpr int TS_ES_INFO_MAX = 128;

struct PMTStreamInfo final
{
    PMTStreamInfo()
        : m_streamType(),
          m_pid(0),
          m_esInfoLen(0),
          m_pmtPID(-1),
          m_esInfoData(),
          m_lang(),
          isSecondary(false),
          // Set where the PID is chosen, which is the only place that knows whether a base layer
          // came first. Everything that writes the disc asks this instead of asking whether Dolby
          // Vision is present, because the second question cannot tell a layer from a whole stream.
          isDvEnhancement(false),
          m_codecReader(),
          m_mpegReader(),
          m_audioReader(),
          m_dvbDescriptor(0),
          m_soundDescriptor(0)
    {
    }

    PMTStreamInfo(const StreamType streamType, const int pid, const uint8_t* esInfoData, const int esInfoLen,
                  AbstractStreamReader* codecReader, const std::string& lang, const bool secondary)
    {
        m_streamType = streamType;
        m_pid = pid;
        if (esInfoLen > TS_ES_INFO_MAX)
            THROW(ERR_SOURCE, "The descriptors of the track on PID " << pid << " take " << esInfoLen
                                                                     << " bytes, more than the " << TS_ES_INFO_MAX
                                                                     << " kept for them.")
        if (esInfoLen > 0)  // the callers pass no data at all when there is none
            memcpy(m_esInfoData, esInfoData, esInfoLen);
        m_esInfoLen = esInfoLen;
        m_codecReader = codecReader;
        memset(m_lang, 0, sizeof(m_lang));
        memcpy(m_lang, lang.c_str(), lang.size() < 3 ? lang.size() : 3);
        m_pmtPID = -1;
        isSecondary = secondary;
        isDvEnhancement = false;
        m_mpegReader = nullptr;
        m_audioReader = nullptr;
        m_dvbDescriptor = 0;
        m_soundDescriptor = 0;
    }

    StreamType m_streamType;
    int m_pid;
    int m_esInfoLen;
    int m_pmtPID;
    int m_programNumber = -1;  // the program whose map lists the stream, -1 when not read from a map
    uint8_t m_esInfoData[TS_ES_INFO_MAX];
    char m_lang[4];
    bool isSecondary;
    bool isDvEnhancement;
    // Stream type 0x06 is "private data" and says nothing on its own. What it really carries is
    // named by a descriptor: 0x59 is DVB bitmap subtitles, 0x56 is EBU teletext. Kept so a track
    // no reader accepts can still be named instead of reported as an unknown number.
    int m_dvbDescriptor;
    // ISDB (ARIB STD-B10, ABNT NBR 15603): the component tag of the stream_identifier_descriptor (0x52) and the
    // data_component_id of the data_component_descriptor (0xFD), -1 when absent. Captions are 0x0008, the captions of
    // the 1seg service 0x0012; the tag tells the service (0x30 to 0x37 captions, 0x38 to 0x3F superimposed text, 0x87
    // the 1seg service).
    int m_componentTag = -1;
    int m_dataComponentId = -1;
    // The descriptor that says the track is AC-4 audio, 0 when none does: the DVB AC-4_descriptor (extension 0x15 of
    // 0x7F, EN 300 468) or a registration descriptor "AC-4" (0x05). tsMuxeR does not mux AC-4, and only names it.
    int m_ac4Descriptor = 0;
    // A stream type 0x06 stream with the registration descriptor "AV01" (AOM, carriage of AV1 in MPEG-2 TS): AV1 video
    bool m_av1Registration = false;
    // A stream type 0x06 stream with the registration descriptor "Opus", and the channel_config_code of its
    // Opus audio descriptor (extension descriptor 0x80, TS 101 154), -1 without one
    bool m_opusRegistration = false;
    int m_opusChannelConfig = -1;
    // A private stream of a file of PES alone (no PAT) whose data begins with the sync word of AC-3 or DTS: sound, as
    // the start of a file without video counts it (TSDemuxer::isSoundTrack); its subtitles and teletext are not
    bool m_pesSound = false;
    // Stream type 0x06 with no descriptor at all (ES_info_length 0): the program map says nothing of its codec, as a
    // transport stream written by some muxers carries AV1 (TrackInfo::m_bareTrack)
    bool m_bare = false;
    // The sound a descriptor names, as the stream type that names the same codec (0x81 AC-3, 0x87 E-AC-3, 0x82 DTS,
    // 0x0F AAC), zero for none: the AC-3, enhanced AC-3, DTS or AAC descriptor of EN 300 468, which is how a DVB stream
    // declares these (TS 101 154: AC-3, E-AC-3 and DTS are carried as stream type 0x06 with the descriptor), or the
    // registration descriptor "AC-3" or "EAC3" of ATSC A/52 annexes A and G. Read for stream type 0x06 only.
    int m_soundDescriptor;
    // The layout of an audio stream when its PMT descriptor was made, from the first frames of its first file. The
    // clip information and the playlist describe the stream by these, as the PMT does: they read the reader at the end
    // of the mux, and a join of files with different layouts got the last file's layout there and the first file's in
    // the PMT. Zero when unknown; the reader is asked then.
    int m_firstChannels = 0;
    int m_firstFreq = 0;
    int m_firstCoreFreq = 0;
    int m_firstAltFreq = 0;

    // ---------------------
    std::vector<PMTIndex> m_index;  // blu-ray seek index. key=number of tsFrame. value=information about key frame
    AbstractStreamReader* m_codecReader;
    // downcasts of m_codecReader, cached at stream registration so writePESPacket does
    // not pay two dynamic_casts per PES frame; nullptr when the reader is another type
    MPEGStreamReader* m_mpegReader;
    SimplePacketizerReader* m_audioReader;
};

typedef std::map<int, PMTStreamInfo> PIDListMap;

struct TS_program_map_section
{
    int video_pid;
    int video_type;
    int audio_pid;
    int audio_type;
    int sub_pid;
    int pcr_pid;

    int casPID;
    int casID;

    uint16_t program_number;
    // std::vector<PMTStreamInfo> pidList;
    PIDListMap pidList;
    TS_program_map_section();
    bool deserialize(uint8_t* buffer, int buf_size);
    static bool isFullBuff(uint8_t* buffer, int buf_size);
    uint32_t serialize(uint8_t* buffer, int max_buf_size, bool blurayMode, bool hdmvDescriptors);

   private:
    /// Extract per-stream descriptors.  Returns the registration_descriptor
    /// format_identifier (4-byte big-endian tag) if present, otherwise 0.
    static uint32_t extractDescriptors(uint8_t* curPos, int es_info_len, PMTStreamInfo& pmtInfo);
    void extractPMTDescriptors(uint8_t* curPos, int es_info_len);
    // uint32_t tmpAvCrc[257];
};

struct TS_program_association_section
{
    uint16_t transport_stream_id;
    int m_nitPID;
    std::map<int, int> pmtPids;  // program pid, program number
    // The program numbers the PAT gives to each PMT PID. A PID can carry the maps of several programs, told apart by
    // their program number, and pmtPids keeps only the last of them.
    std::map<int, std::set<int>> programsOfPid;

    // Whether the CRC of the last section given to deserialize was right
    bool crcGood = false;

    TS_program_association_section();
    // With checkCrc, a section whose CRC is wrong is left out, and the map stays as it was
    bool deserialize(uint8_t* buffer, int buf_size, bool checkCrc = false);
    uint32_t serialize(uint8_t* buffer, int buf_size);
};

struct PS_stream_pack
{
    bool deserialize(uint8_t* buffer, int buf_size);
    int64_t m_pts;
    uint32_t m_pts_ext;
    uint32_t m_program_mux_rate;
    uint32_t m_pack_stuffing_length;
};

struct M2TSStreamInfo
{
    M2TSStreamInfo()
        : streamPID(0),
          stream_coding_type(),
          video_format(0),
          frame_rate_index(3),
          number_of_offset_sequences(0),
          width(0),
          height(0),
          HDR(0),
          // Copied from the PMT entry. HDR == 4 says only that Dolby Vision is present, which is just
          // as true of a single layer stream that has no enhancement layer at all.
          isDvEnhancement(false),
          aspect_ratio_index(0),
          audio_presentation_type(0),
          sampling_frequency_index(0),
          character_code(0),
          language_code(),
          isSecondary(false)
    {
    }

    M2TSStreamInfo(const PMTStreamInfo& pmtStreamInfo);
    M2TSStreamInfo(const M2TSStreamInfo& other);

    int streamPID;
    StreamType stream_coding_type;  // ts type
    uint8_t video_format;
    uint8_t frame_rate_index;
    int number_of_offset_sequences;
    unsigned width;
    unsigned height;
    int HDR;
    // The colour space of an HEVC video stream for its stream attributes: 1 where its colour primaries are BT.709, 2
    // where they are BT.2020 (see the M2TSStreamInfo constructor)
    uint8_t colour_space = 0;
    uint8_t aspect_ratio_index;
    uint8_t audio_presentation_type;
    uint8_t sampling_frequency_index;
    uint8_t character_code;
    char language_code[4];
    bool isSecondary;
    bool isDvEnhancement;
    std::vector<PMTIndex> m_index;

    static void blurayStreamParams(double fps, bool interlaced, unsigned width, unsigned height, VideoAspectRatio ar,
                                   uint8_t* video_format, uint8_t* frame_rate_index, uint8_t* aspect_ratio_index);
};

struct CLPIStreamInfo : M2TSStreamInfo
{
    CLPIStreamInfo(const PMTStreamInfo& pmtStreamInfo) : M2TSStreamInfo(pmtStreamInfo)
    {
        memset(country_code, 0, sizeof(country_code));
        memset(copyright_holder, 0, sizeof(copyright_holder));
        memset(recording_year, 0, sizeof(recording_year));
        memset(recording_number, 0, sizeof(recording_number));
    }
    // int stream_coding_type;
    // int video_format;
    // int frame_rate_index;
    // int aspect_ratio_index;
    // bool cc_flag;
    // int audio_presentation_type;
    // int sampling_frequency;

    // char language_code[4];
    char country_code[3];
    char copyright_holder[4];
    char recording_year[3];
    char recording_number[6];

    void ISRC(BitStreamReader& reader);
    void parseStreamCodingInfo(BitStreamReader& reader);
    static void readString(char* dest, BitStreamReader& reader, const int size)
    {
        for (int i = 0; i < size; i++) dest[i] = reader.getBits<char>(8);
        dest[size] = 0;
    }
    static void writeString(const char* dest, BitStreamWriter& writer, const int size)
    {
        for (int i = 0; i < size; i++) writer.putBits(8, dest[i]);
    }
    CLPIStreamInfo()
    {
        memset(language_code, 0, sizeof(language_code));
        memset(country_code, 0, sizeof(country_code));
        memset(copyright_holder, 0, sizeof(copyright_holder));
        memset(recording_year, 0, sizeof(recording_year));
        memset(recording_number, 0, sizeof(recording_number));
    }
    static void composeISRC(BitStreamWriter& writer);
    void composeStreamCodingInfo(BitStreamWriter& writer) const;
};

struct CLPIProgramInfo
{
    uint32_t SPN_program_sequence_start;
    uint16_t program_map_PID;
    uint8_t number_of_streams_in_ps;
};

class CLPIParser
{
   public:
    CLPIParser()
        : type_indicator(),
          version_number(),
          clip_stream_type(0),
          application_type(0),
          is_ATC_delta(false),
          TS_recording_rate(0),
          number_of_source_packets(0),
          format_identifier(),
          presentation_start_time(0),
          presentation_end_time(0),
          m_clpiNum(0),
          isDependStream(false)
    {
    }

    void parse(uint8_t* buffer, int64_t len);
    bool parse(const char* fileName);
    int compose(uint8_t* buffer, int bufferSize);

    std::vector<CLPIProgramInfo> m_programInfo;
    std::vector<CLPIProgramInfo> m_programInfoMVC;

    char type_indicator[5];
    char version_number[5];
    std::map<int, CLPIStreamInfo> m_streamInfo;
    std::map<int, CLPIStreamInfo> m_streamInfoMVC;

    uint8_t clip_stream_type;
    uint8_t application_type;
    bool is_ATC_delta;
    uint32_t TS_recording_rate;
    uint32_t number_of_source_packets;
    char format_identifier[5];
    uint32_t presentation_start_time;
    uint32_t presentation_end_time;
    uint16_t pcr_pid = DEFAULT_PCR_PID;  // the PID that carries the clock in the clip, written into SequenceInfo
    size_t m_clpiNum;
    std::vector<uint32_t> SPN_extent_start;
    std::vector<int32_t> interleaveInfo;
    bool isDependStream;

   private:
    static void HDMV_LPCM_down_mix_coefficient(uint8_t* buffer, unsigned dataLength);
    void Extent_Start_Point(uint8_t* buffer, unsigned dataLength);
    void ProgramInfo_SS(uint8_t* buffer, unsigned dataLength);
    static void CPI_SS(uint8_t* buffer, unsigned dataLength);

    static void parseProgramInfo(uint8_t* buffer, const uint8_t* end, std::vector<CLPIProgramInfo>& programInfoMap,
                                 std::map<int, CLPIStreamInfo>& streamInfoMap);
    void parseSequenceInfo(uint8_t* buffer, const uint8_t* end);
    static void parseCPI(uint8_t* buffer, const uint8_t* end);
    static void EP_map(BitStreamReader& reader);
    static void parseClipMark(uint8_t* buffer, const uint8_t* end);
    void parseClipInfo(BitStreamReader& reader);
    void parseExtensionData(uint8_t* buffer, const uint8_t* end);
    void TS_type_info_block(BitStreamReader& reader);
    void composeProgramInfo(BitStreamWriter& writer, bool isSsExt);
    static void composeTS_type_info_block(BitStreamWriter& writer);
    void composeClipInfo(BitStreamWriter& writer) const;
    void composeSequenceInfo(BitStreamWriter& writer) const;
    void composeCPI(BitStreamWriter& writer, bool isCPIExt);
    static void composeClipMark(BitStreamWriter& writer);
    void composeExtentInfo(BitStreamWriter& writer);
    void composeExtentStartPoint(BitStreamWriter& writer) const;
    void composeEP_map(BitStreamWriter& writer, bool isSSExt);
    std::vector<BluRayCoarseInfo> buildCoarseInfo(M2TSStreamInfo& streamInfo) const;
    void composeEP_map_for_one_stream_PID(BitStreamWriter& writer, M2TSStreamInfo& streamInfo) const;

    // where ExtensionData starts, in bits: its own blocks are aligned to 32 bits counted from there, since it can start
    // on any 16-bit boundary of the file
    unsigned m_extensionDataStart = 0;
};

struct MPLSStreamInfo : M2TSStreamInfo
{
    MPLSStreamInfo();
    MPLSStreamInfo(const PMTStreamInfo& pmtStreamInfo);
    MPLSStreamInfo(const MPLSStreamInfo& other);
    ~MPLSStreamInfo();

    void parseStreamAttributes(BitStreamReader& reader, int limit = -1);
    void parseStreamEntry(BitStreamReader& reader, int limit = -1);
    void composeStreamAttributes(BitStreamWriter& writer);
    void composeStreamEntry(BitStreamWriter& writer, size_t entryNum, int subPathID = 0) const;
    void composePGS_SS_StreamEntry(BitStreamWriter& writer, size_t entryNum) const;

    uint8_t type;
    uint8_t offsetId;
    bool isSSPG;
    int SS_PG_offset_sequence_id;
    MPLSStreamInfo* leftEye;  // used for stereo PG
    MPLSStreamInfo* rightEye;
    PIPParams pipParams;
    // The sub path a stream entry of type 2, 3 or 4 names (ref_to_SubPath_id), -1 for an entry of type 1
    int refSubPathId = -1;
    // The dynamic_range_type of a video entry (UHD playlists): 0 SDR, 1 HDR10, 2 Dolby Vision. Read for the title
    // listing only (discTitles.cpp); a playlist that is written takes its value from the stream, never from this.
    uint8_t dynamicRange = 0;
    // A PG or text subtitle entry of the picture-in-picture list of the STN table (the entries counted by
    // number_of_PiP_PG_textST_stream_entries_plus, after the ordinary ones): the subtitles of the secondary video
    bool isPiP = false;
    // A PG stream that is not an entry of the PG list itself but hangs off one in the 3D table: an eye of a
    // two-stream 3D subtitle, or an aligned subtitle. Set when a disc is written (BlurayHelper::createMPLSFile).
    bool hangsOffEntry = false;
    // The aligned subtitles of a PG entry in the 3D table (is_top_AS_PG_textST, is_bottom_AS_PG_textST): the stream
    // a player shows instead when the subtitles are moved into the black bar above or below a wide picture
    struct AlignedRef
    {
        int pid = 0;  // 0: none
        uint8_t type = 1;
        uint8_t offsetId = 0xff;
    };
    AlignedRef topAS;
    AlignedRef bottomAS;
};

// A sub path of a playlist: what kind it is (SubPath_type) and the clips its sub play items play
// A sub play item: where its clip plays against the play items of the playlist. Times at 45 kHz.
struct MPLSSubPlayItem
{
    uint32_t IN_time = 0;
    uint32_t OUT_time = 0;
    int syncPlayItem = 0;
    uint32_t syncStart = 0;
};

struct MPLSSubPath
{
    int type = 0;
    std::vector<std::string> clips;
    std::vector<MPLSSubPlayItem> items;  // one for each clip that has them whole
};

// One play item's STN table, kept per play item rather than only for the first. A playlist may
// join clips that do not all carry the same streams, and the one that describes the playlist is
// not necessarily the one that happens to be first. See MPLSParser::chooseRepresentativeStnTable.
struct MPLSStnTable
{
    std::vector<MPLSStreamInfo> streams;
    uint8_t counts[8]{};
};

// The part of a clip file that a play item plays, when only that part is muxed (METADemuxer::cutPlayItems): the key
// pictures of the main video it is cut at, on the clip's 90 kHz clock (-1: from the first picture, or to the last),
// where its pictures end as they are shown, and the bytes of the file that hold it (endByte -1: to the end of the
// file).
struct ClipPart
{
    int64_t startPts = -1;
    int64_t endPts = -1;
    // Where the pictures of the part end as they are shown. Before endPts when the pictures of an open GOP that are
    // shown before the last key picture are left out with it; after it when OUT_time falls among them, and they are
    // kept with the key picture they are made from (keepEndKey).
    int64_t shownEnd = -1;
    bool keepEndKey = false;
    // The part goes on in the same clip where the part before ends, at the same key picture: nothing is left out
    // between them, the pictures shown before that key picture included (startShown, the first of them)
    bool continuesPrevious = false;
    bool continuedByNext = false;
    int64_t startShown = -1;
    [[nodiscard]] int64_t firstShown() const { return continuesPrevious ? startShown : startPts; }
    int64_t firstByte = 0;
    int64_t endByte = -1;
    bool startCut = false;  // the part starts after the first key picture of the clip
    [[nodiscard]] bool isCut() const { return startPts >= 0 || endPts >= 0; }
};

struct MPLSPlayItem
{
    uint32_t IN_time = 0;
    uint32_t OUT_time = 0;
    std::string fileName;
    uint8_t connection_condition = 0;
    // When only the part played is muxed, IN_time and OUT_time are moved out to the key pictures of the part
    ClipPart part;
    // What the play item has that a mux leaves out (MPLSParser::reportLeftOut): its number of angles (only the first
    // is muxed) and its still mode (0 none, 1 held for still_time seconds, 2 held until the viewer goes on)
    int angles = 1;
    std::vector<std::string> angleFiles;  // the clips of the angles after the first, in their order (selectAngle)
    uint8_t still_mode = 0;
};

// A key picture of a clip's main video, as the entry point map of its clip information file lists it: a place where
// a player can start to decode. pts is on the 90 kHz clock without its 9 lowest bits, which the map does not keep;
// spn counts the 192 byte packets of the clip file.
struct ClipEntryPoint
{
    int64_t pts;
    uint32_t spn;
};
bool readClipEntryPoints(const std::string& clpiFileName, int& videoPid, std::vector<ClipEntryPoint>& points);

struct PlayListMark
{
    int m_playItemID;
    uint32_t m_markTime;
    PlayListMark(const int playItemID, const uint32_t markTime) : m_playItemID(playItemID), m_markTime(markTime) {}
};

struct ExtDataBlockInfo
{
    ExtDataBlockInfo(const uint8_t* a_data, const int a_dataLen, const int a_id1, const int a_id2)
        : id1(a_id1), id2(a_id2)
    {
        data.resize(a_dataLen);
        if (!data.empty())
            memcpy(data.data(), a_data, data.size());
    }
    std::vector<uint8_t> data;
    int id1;
    int id2;
};

struct MPLSParser
{
    MPLSParser();

    bool parse(const char* fileName);
    void parse(uint8_t* buffer, int len);
    int compose(uint8_t* buffer, int bufferSize, DiskType dt);

    [[nodiscard]] MPLSStreamInfo getStreamByPID(int pid) const;
    [[nodiscard]] std::vector<MPLSStreamInfo> getPgStreams() const;
    // The entries of the chosen STN table whose stream is not in the play item's own clip, but in a clip a sub path
    // plays (see isInMainClip)
    [[nodiscard]] std::vector<MPLSStreamInfo> getOutOfMuxStreams() const;
    // What to add to a time of the first clip of a sub path, in ms, for its place on the playlist's timeline, the
    // playlist's start being 0. False when the sub path does not say.
    [[nodiscard]] bool subPathShiftMs(int subPath, int& shiftMs) const;
    [[nodiscard]] bool isInMainClip(const MPLSStreamInfo& entry) const;
    // The PG entry whose 3D table names `pid` as an eye or an aligned subtitle, with what it is named as ("left eye",
    // "right eye", "top aligned", "bottom aligned"); streamPID 0 when none does
    [[nodiscard]] MPLSStreamInfo getStreamReferencing(int pid, std::string& role) const;
    // "Audio" or "Video" for an entry of getOutOfMuxStreams() of that kind, "Picture-in-picture video" for a secondary
    // video, empty for any other
    [[nodiscard]] static std::string outOfMuxTrackKind(const MPLSStreamInfo& entry);
    // Prints one warning for each thing of the playlist a mux leaves out without an error: the angles after the
    // first, the hold of still pictures and, in a mux (not in a listing), the audio and video of clips a sub path
    // plays (the listing names those under "Not supported:"). Once for a playlist: in the listing, and where a mux
    // reads the playlist.
    void reportLeftOut(const std::string& playlistName, bool listing) const;
    // angle= (from 1): each play item of several angles plays the clip of that angle. Refused, with the reason, where
    // no play item has that many angles.
    void selectAngle(int angle);
    int m_angle = 1;  // the angle selectAngle chose
    std::vector<MPLSSubPath> m_subPaths;
    // The playlist places a picture-in-picture video itself (ExtensionData 1/1: its position, size and moves), which
    // is not read: a mux places it by the pip options.
    bool hasPipMetadata = false;

    int PlayList_playback_type;
    int playback_count;
    int number_of_SubPaths;
    bool is_multi_angle;
    uint8_t ref_to_STC_id;
    bool PlayItem_random_access_flag;
    uint8_t number_of_angles;
    bool is_different_audios;
    bool is_seamless_angle_change;

    int m_chapterLen;

    uint32_t IN_time;
    uint32_t OUT_time;
    std::vector<MPLSPlayItem> m_playItems;

    std::vector<MPLSStreamInfo> m_streamInfo;
    std::vector<MPLSStreamInfo> m_streamInfoMVC;
    std::vector<PlayListMark> m_marks;
    int m_m2tsOffset;
    bool isDependStreamExist;
    bool mvc_base_view_r;
    std::vector<int> m_subPathTypes;  // the SubPath_type of each sub path, in the order they are written

    uint8_t number_of_primary_video_stream_entries;
    uint8_t number_of_primary_audio_stream_entries;
    uint8_t number_of_PG_textST_stream_entries;
    uint8_t number_of_IG_stream_entries;
    uint8_t number_of_secondary_audio_stream_entries;
    uint8_t number_of_secondary_video_stream_entries;
    uint8_t number_of_PiP_PG_textST_stream_entries_plus;
    uint8_t number_of_DolbyVision_video_stream_entries;

    std::vector<std::string> m_mvcFiles;

    // Clips left out because their streams contradict the rest of the playlist, so a caller can
    // say which ones and why. Empty for every playlist whose clips agree, which is nearly all.
    std::vector<std::string> m_skippedClips;
    // Leave the warnings about them out: the list of a disc's titles reads every playlist, and a warning belongs to the
    // playlist that is listed or muxed, not to each one the list looks at
    bool m_quietSkips = false;

    // The play item whose STN table describes the playlist, an index into m_playItems
    [[nodiscard]] size_t chosenStnItem() const { return m_chosenStnItem; }

   private:
    void composeSubPlayItem(BitStreamWriter& writer, size_t playItemNum, size_t subPathNum,
                            const std::vector<PMTIndex>& pmtIndexList) const;
    void composeSubPath(BitStreamWriter& writer, size_t subPathNum, const std::vector<PMTIndex>& pmtIndexList,
                        int type) const;
    int composePip_metadata(uint8_t* buffer, int bufferSize, const std::vector<PMTIndex>& pmtIndexList) const;
    static void composeExtensionData(BitStreamWriter& writer, const std::vector<ExtDataBlockInfo>& extDataBlockInfo);
    void parseExtensionData(uint8_t* data, const uint8_t* dataEnd);
    void SubPath_extension(BitStreamWriter& writer);
    void parseStnTableSS(uint8_t* data, unsigned dataLength);

    void AppInfoPlayList(BitStreamReader& reader);
    void composeAppInfoPlayList(BitStreamWriter& writer) const;
    static void UO_mask_table(BitStreamReader& reader);
    void parsePlayList(uint8_t* buffer, int len);
    void parsePlayItem(BitStreamReader& reader, int PlayItem_id);
    void parsePlayListMark(uint8_t* buffer, int len);
    void STN_table(BitStreamReader& reader, int PlayItem_id);

    void composePlayList(BitStreamWriter& writer);
    // void composePlayItem(BitStreamWriter& writer);
    void composePlayItem(BitStreamWriter& writer, size_t playItemNum, const std::vector<PMTIndex>& pmtIndexList);
    void composePlayListMark(BitStreamWriter& writer);
    void composeSTN_table(BitStreamWriter& writer, size_t PlayItem_id, bool isSSEx);
    int composeSTN_tableSS(uint8_t* buffer, int bufferSize);
    int composeSubPathEntryExtension(uint8_t* buffer, int bufferSize);
    static int composeUHD_metadata(uint8_t* buffer, int bufferSize, const MPLSStreamInfo& mainStream);
    MPLSStreamInfo& getMainStream();
    MPLSStreamInfo& getMVCDependStream();
    static int calcPlayItemID(const MPLSStreamInfo& streamInfo, uint32_t mark);
    [[nodiscard]] int pgTextIndexToFullIndex(int value) const;
    void parseSubPathEntryExtension(uint8_t* data, uint32_t dataLen);
    void chooseRepresentativeStnTable();
    void dropContradictingPlayItems();

    std::vector<MPLSStnTable> m_stnTables;
    std::vector<size_t> m_playItemsToSkip;
    // Why each of m_playItemsToSkip is left out, said in its warning; empty for a codec that differs
    std::vector<std::string> m_skipReasons;
    size_t m_chosenStnItem = 0;  // the play item whose STN table m_streamInfo is (chooseRepresentativeStnTable)
    void parseSubPaths(const uint8_t* data, int len, int count);
    void parseStnTableSSItem(BitStreamReader& reader);
};

#endif
