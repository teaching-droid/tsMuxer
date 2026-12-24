// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef AV_CODECS_H_
#define AV_CODECS_H_

#include <types/types.h>
#include <string>

static constexpr int CODEC_ID_NONE = 0;
static constexpr int CODEC_V_MPEG4_H264 = 1;
static constexpr int CODEC_A_AAC = 2;
static constexpr int CODEC_A_AC3 = 3;
static constexpr int CODEC_A_EAC3 = 4;
static constexpr int CODEC_A_DTS = 5;
static constexpr int CODEC_V_VC1 = 6;
static constexpr int CODEC_V_MPEG2 = 7;
static constexpr int CODEC_A_HDAC3 = 8;
static constexpr int CODEC_A_MPEG_AUDIO = 9;
static constexpr int CODEC_A_LPCM = 10;
static constexpr int CODEC_S_SUP = 11;
static constexpr int CODEC_S_PGS = 12;
static constexpr int CODEC_S_SRT = 13;
static constexpr int CODEC_V_MPEG4_H264_DEP = 14;
static constexpr int CODEC_V_MPEG4_H265 = 15;
static constexpr int CODEC_V_MPEG4_H266 = 16;
static constexpr int CODEC_A_MLP = 17;
static constexpr int CODEC_V_AV1 = 18;
static constexpr int CODEC_A_FLAC = 19;
static constexpr int CODEC_A_OPUS = 20;
static constexpr int CODEC_V_VP8 = 21;
static constexpr int CODEC_V_VP9 = 22;
static constexpr int CODEC_A_VORBIS = 23;
static constexpr int CODEC_A_ALAC = 24;
// A Matroska track copied block for block into a Matroska output, in its own form: ASS, SSA, WebVTT, VobSub and DVB
// subtitles, which tsMuxeR otherwise converts. Its CodecID is the source's (MatroskaCopyStreamReader).
static constexpr int CODEC_S_MKVCOPY = 25;
// MPEG-4 Part 2 and ProRes, copied picture for picture into a Matroska output (VideoCopyStreamReader)
static constexpr int CODEC_V_MPEG4_ASP = 26;
static constexpr int CODEC_V_PRORES = 27;
static constexpr int CODEC_A_WAVPACK = 28;
static constexpr int CODEC_S_IGS = 29;

struct CodecInfo
{
    CodecInfo() : codecID(0) {}
    CodecInfo(const int codecID, const std::string& displayName, const std::string& programName)
    {
        this->codecID = codecID;
        this->displayName = displayName;
        this->programName = programName;
    }
    int codecID;
    std::string displayName;
    std::string programName;
};

struct CheckStreamRez
{
    CheckStreamRez()
        : trackID(0),
          delay(0),
          containerStreamType(0),
          containerDvbDescriptor(0),
          multiSubStream(false),
          subTrack(0),
          isSecondary(false),
          unused(false)
    {
    }
    CodecInfo codecInfo;
    std::string streamDescr;
    // For a merged dual layer Dolby Vision track only: how the ENHANCEMENT layer describes itself.
    // The track is listed as two rows and the two layers are different pictures, so one string
    // cannot describe both. Empty for every other kind of track, and empty when the enhancement
    // layer's own parameter sets could not be read, which leaves the old behaviour in place.
    std::string elStreamDescr;
    // A single layer Dolby Vision track whose picture is HDR10 by itself (profile 8 with an HDR10 base, "8.1"): the
    // kind whose second layer can be made for a disc (dvLayerPicture.h)
    bool dvSingleLayerHdr10 = false;
    std::string lang;
    // The full language tag the container gives (BCP 47, such as fr-CA or zh-Hant), where it gives one: lang holds
    // only the three letters an output takes
    std::string langTag;
    // The bytes of the track in its file, where the container counts them (the statistics tags of a Matroska file);
    // -1 where it does not
    int64_t sizeBytes = -1;
    int32_t trackID;
    // The number the container itself gives the track (the tkhd track_ID of an MP4), where it differs from trackID
    // (the place of the track in the file); -1 where it does not give one
    int64_t containerNumber = -1;
    // The place of the track among the streams ffmpeg makes of the file (getStreamPlace); -1 where not known
    int streamPlace = -1;
    int64_t delay;  // auto delay for audio
    // stream_coding_type as declared by a TS/M2TS PMT, 0 for other containers. Kept so that a
    // track no reader accepts can still be named in diagnostics instead of just failing.
    int containerStreamType;
    // 0x59 DVB bitmap subtitles, 0x56 EBU teletext, 0 when the container named neither
    int containerDvbDescriptor;
    int containerComponentTag = -1;     // ISDB: stream_identifier component tag (PMTStreamInfo::m_componentTag)
    int containerDataComponentId = -1;  // ISDB: data_component_id (PMTStreamInfo::m_dataComponentId)
    // An interlaced H.264 stream whose pictures read are all coded frames (MBAFF), no fields: the time a container
    // gives each picture is that of a frame, as for a progressive stream
    bool framesOnly = false;
    // A track of a playlist: its number among the tracks of its kind (primary audio, subtitles, ...) in the order of
    // the playlist's stream table, the number a player gives it, and in the order of the clip (by PID); 0 otherwise
    int playlistPlace = 0;
    int clipPlace = 0;

    bool multiSubStream;
    // Which half of a combined track this entry is, as it appears in subTrack= on a meta line.
    // 0 means the entry is not a sub track.
    //
    // It has to be carried rather than derived. For a combined AVC and MVC track the two halves
    // have DIFFERENT codec ids, so the number could be worked out from the codec alone; a merged
    // dual layer Dolby Vision track is two HEVC entries with the SAME id, and the two conventions
    // run OPPOSITE ways round: MVC calls the dependent view 1, Dolby Vision calls the base layer
    // 1. Deriving it would silently swap the layers and author a disc with them reversed.
    int subTrack;
    bool isSecondary;
    bool unused;
    // H.264 with pulldown: the rate of its pictures shown once each, from the fields its pic_struct values show them
    // for (3:2 on 29.97 or 2:3 frame doubling and tripling on 59.94 both give 23.976). 0 when not known.
    double filmFps = 0.0;
    // A Matroska source's own track name and flags (srcname, srcflags), for the listing. Empty for other containers.
    std::string name;
    std::string flags;
    std::string codecId;  // a Matroska track's CodecID (srccodecid), for a track no reader accepts
    // What a track no reader accepts is, where its container says it (srcnotsupported): the subpictures of a DVD, the
    // JPEG pictures of an MP4 file. Such a track was listed "Can't detect stream type", as if it were damaged.
    std::string notSupported;
    // Why a track the listing names cannot be read on a meta line (srcleftout): AAC that an ADTS header cannot
    // describe. Empty for every other track. A source in place of the meta file leaves such a track out (main.cpp).
    std::string leftOut;
};

const static CodecInfo vvcCodecInfo(CODEC_V_MPEG4_H266, "VVC", "V_MPEGI/ISO/VVC");
const static CodecInfo hevcCodecInfo(CODEC_V_MPEG4_H265, "HEVC", "V_MPEGH/ISO/HEVC");
const static CodecInfo h264CodecInfo(CODEC_V_MPEG4_H264, "H.264", "V_MPEG4/ISO/AVC");
const static CodecInfo h264DepCodecInfo(CODEC_V_MPEG4_H264_DEP, "MVC",
                                        "V_MPEG4/ISO/MVC");  // H.264/MVC dependent stream
const static CodecInfo aacCodecInfo(CODEC_A_AAC, "AAC", "A_AAC");
const static CodecInfo mlpCodecInfo(CODEC_A_MLP, "TRUE-HD", "A_MLP");
const static CodecInfo dtsCodecInfo(CODEC_A_DTS, "DTS", "A_DTS");
const static CodecInfo dtshdCodecInfo(CODEC_A_DTS, "DTS-HD", "A_DTS");
const static CodecInfo ac3CodecInfo(CODEC_A_AC3, "AC3", "A_AC3");
const static CodecInfo eac3CodecInfo(CODEC_A_EAC3, "E-AC3 (DD+)", "A_AC3");
const static CodecInfo lpcmCodecInfo(CODEC_A_LPCM, "LPCM", "A_LPCM");
const static CodecInfo trueHDCodecInfo(CODEC_A_HDAC3, "TRUE-HD", "A_AC3");
const static CodecInfo vc1CodecInfo(CODEC_V_VC1, "VC-1", "V_MS/VFW/WVC1");
const static CodecInfo mpeg2CodecInfo(CODEC_V_MPEG2, "MPEG-2", "V_MPEG-2");
const static CodecInfo mpegAudioCodecInfo(CODEC_A_MPEG_AUDIO, "MPEG-Audio", "A_MP3");
const static CodecInfo dvbSubCodecInfo(CODEC_S_SUP, "SUP", "S_SUP");
const static CodecInfo pgsCodecInfo(CODEC_S_PGS, "PGS", "S_HDMV/PGS");
const static CodecInfo igsCodecInfo(CODEC_S_IGS, "IGS", "S_HDMV/IGS");
const static CodecInfo srtCodecInfo(CODEC_S_SRT, "SRT", "S_TEXT/UTF8");
const static CodecInfo aribCodecInfo(CODEC_S_MKVCOPY, "ARIB", "S_ARIBSUB");
const static CodecInfo av1CodecInfo(CODEC_V_AV1, "AV1", "V_AV1");
const static CodecInfo flacCodecInfo(CODEC_A_FLAC, "FLAC", "A_FLAC");
const static CodecInfo opusCodecInfo(CODEC_A_OPUS, "Opus", "A_OPUS");
const static CodecInfo vp8CodecInfo(CODEC_V_VP8, "VP8", "V_VP8");
const static CodecInfo vp9CodecInfo(CODEC_V_VP9, "VP9", "V_VP9");
const static CodecInfo vorbisCodecInfo(CODEC_A_VORBIS, "Vorbis", "A_VORBIS");
const static CodecInfo alacCodecInfo(CODEC_A_ALAC, "ALAC", "A_ALAC");
const static CodecInfo wavpackCodecInfo(CODEC_A_WAVPACK, "WavPack", "A_WAVPACK4");
const static CodecInfo mpeg4AspCodecInfo(CODEC_V_MPEG4_ASP, "MPEG-4 ASP", "V_MPEG4/ISO/ASP");
const static CodecInfo proresCodecInfo(CODEC_V_PRORES, "ProRes", "V_PRORES");

#endif
