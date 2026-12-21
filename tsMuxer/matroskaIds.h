// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MATROSKA_IDS_H_
#define MATROSKA_IDS_H_

#include <cstdint>

// The IDs of the elements, by their names
constexpr uint32_t kIdCRC32 = 0xBF;
constexpr uint32_t kIdDocType = 0x4282;
constexpr uint32_t kIdDocTypeReadVersion = 0x4285;
constexpr uint32_t kIdDocTypeVersion = 0x4287;
constexpr uint32_t kIdEBML = 0x1A45DFA3;
constexpr uint32_t kIdEBMLMaxIDLength = 0x42F2;
constexpr uint32_t kIdEBMLMaxSizeLength = 0x42F3;
constexpr uint32_t kIdEBMLReadVersion = 0x42F7;
constexpr uint32_t kIdEBMLVersion = 0x4286;
constexpr uint32_t kIdVoid = 0xEC;
constexpr uint32_t kIdSegment = 0x18538067;
constexpr uint32_t kIdAttachments = 0x1941A469;
constexpr uint32_t kIdAttachedFile = 0x61A7;
constexpr uint32_t kIdFileData = 0x465C;
constexpr uint32_t kIdFileDescription = 0x467E;
constexpr uint32_t kIdFileMediaType = 0x4660;
constexpr uint32_t kIdFileName = 0x466E;
constexpr uint32_t kIdFileUID = 0x46AE;
constexpr uint32_t kIdChapters = 0x1043A770;
constexpr uint32_t kIdEditionEntry = 0x45B9;
constexpr uint32_t kIdChapterAtom = 0xB6;
constexpr uint32_t kIdChapterDisplay = 0x80;
constexpr uint32_t kIdChapLanguageBCP47 = 0x437D;
constexpr uint32_t kIdChapLanguage = 0x437C;
constexpr uint32_t kIdChapString = 0x85;
constexpr uint32_t kIdChapterFlagEnabled = 0x4598;
constexpr uint32_t kIdChapterFlagHidden = 0x98;
constexpr uint32_t kIdChapterTimeEnd = 0x92;
constexpr uint32_t kIdChapterTimeStart = 0x91;
constexpr uint32_t kIdChapterUID = 0x73C4;
constexpr uint32_t kIdEditionFlagDefault = 0x45DB;
constexpr uint32_t kIdEditionFlagOrdered = 0x45DD;
constexpr uint32_t kIdEditionUID = 0x45BC;
constexpr uint32_t kIdCluster = 0x1F43B675;
constexpr uint32_t kIdBlockGroup = 0xA0;
constexpr uint32_t kIdBlockAdditions = 0x75A1;
constexpr uint32_t kIdBlock = 0xA1;
constexpr uint32_t kIdBlockDuration = 0x9B;
constexpr uint32_t kIdDiscardPadding = 0x75A2;
constexpr uint32_t kIdReferenceBlock = 0xFB;
constexpr uint32_t kIdPosition = 0xA7;
constexpr uint32_t kIdPrevSize = 0xAB;
constexpr uint32_t kIdSilentTracks = 0x5854;
constexpr uint32_t kIdSimpleBlock = 0xA3;
constexpr uint32_t kIdTimestamp = 0xE7;
constexpr uint32_t kIdCues = 0x1C53BB6B;
constexpr uint32_t kIdCuePoint = 0xBB;
constexpr uint32_t kIdCueTime = 0xB3;
constexpr uint32_t kIdCueTrackPositions = 0xB7;
constexpr uint32_t kIdCueClusterPosition = 0xF1;
constexpr uint32_t kIdCueDuration = 0xB2;
constexpr uint32_t kIdCueRelativePosition = 0xF0;
constexpr uint32_t kIdCueTrack = 0xF7;
constexpr uint32_t kIdInfo = 0x1549A966;
constexpr uint32_t kIdDateUTC = 0x4461;
constexpr uint32_t kIdDuration = 0x4489;
constexpr uint32_t kIdMuxingApp = 0x4D80;
constexpr uint32_t kIdSegmentUUID = 0x73A4;
constexpr uint32_t kIdTimestampScale = 0x2AD7B1;
constexpr uint32_t kIdTitle = 0x7BA9;
constexpr uint32_t kIdWritingApp = 0x5741;
constexpr uint32_t kIdSeekHead = 0x114D9B74;
constexpr uint32_t kIdSeek = 0x4DBB;
constexpr uint32_t kIdSeekID = 0x53AB;
constexpr uint32_t kIdSeekPosition = 0x53AC;
constexpr uint32_t kIdTags = 0x1254C367;
constexpr uint32_t kIdTag = 0x7373;
constexpr uint32_t kIdSimpleTag = 0x67C8;
constexpr uint32_t kIdTagLanguageBCP47 = 0x447B;
constexpr uint32_t kIdTagName = 0x45A3;
constexpr uint32_t kIdTagString = 0x4487;
constexpr uint32_t kIdTargets = 0x63C0;
constexpr uint32_t kIdTagTrackUID = 0x63C5;
constexpr uint32_t kIdTracks = 0x1654AE6B;
constexpr uint32_t kIdTrackEntry = 0xAE;
constexpr uint32_t kIdAudio = 0xE1;
constexpr uint32_t kIdBitDepth = 0x6264;
constexpr uint32_t kIdChannels = 0x9F;
constexpr uint32_t kIdOutputSamplingFrequency = 0x78B5;
constexpr uint32_t kIdSamplingFrequency = 0xB5;
constexpr uint32_t kIdBlockAdditionMapping = 0x41E4;
constexpr uint32_t kIdBlockAddIDExtraData = 0x41ED;
constexpr uint32_t kIdBlockAddIDType = 0x41E7;
constexpr uint32_t kIdCodecDelay = 0x56AA;
constexpr uint32_t kIdCodecDownloadURL = 0x26B240;
constexpr uint32_t kIdCodecID = 0x86;
constexpr uint32_t kIdCodecInfoURL = 0x3B4040;
constexpr uint32_t kIdCodecName = 0x258688;
constexpr uint32_t kIdCodecPrivate = 0x63A2;
constexpr uint32_t kIdContentEncodings = 0x6D80;
constexpr uint32_t kIdContentEncoding = 0x6240;
constexpr uint32_t kIdContentCompression = 0x5034;
constexpr uint32_t kIdContentCompAlgo = 0x4254;
constexpr uint32_t kIdContentCompSettings = 0x4255;
constexpr uint32_t kIdDefaultDuration = 0x23E383;
constexpr uint32_t kIdFlagCommentary = 0x55AF;
constexpr uint32_t kIdFlagDefault = 0x88;
constexpr uint32_t kIdFlagEnabled = 0xB9;
constexpr uint32_t kIdFlagForced = 0x55AA;
constexpr uint32_t kIdFlagHearingImpaired = 0x55AB;
constexpr uint32_t kIdFlagLacing = 0x9C;
constexpr uint32_t kIdFlagOriginal = 0x55AE;
constexpr uint32_t kIdFlagTextDescriptions = 0x55AD;
constexpr uint32_t kIdFlagVisualImpaired = 0x55AC;
constexpr uint32_t kIdLanguageBCP47 = 0x22B59D;
constexpr uint32_t kIdLanguage = 0x22B59C;
constexpr uint32_t kIdMaxBlockAdditionID = 0x55EE;
constexpr uint32_t kIdMaxCache = 0x6DF8;
constexpr uint32_t kIdMinCache = 0x6DE7;
constexpr uint32_t kIdName = 0x536E;
constexpr uint32_t kIdSeekPreRoll = 0x56BB;
constexpr uint32_t kIdTrackNumber = 0xD7;
constexpr uint32_t kIdTrackTimestampScale = 0x23314F;
constexpr uint32_t kIdTrackType = 0x83;
constexpr uint32_t kIdTrackUID = 0x73C5;
constexpr uint32_t kIdVideo = 0xE0;
constexpr uint32_t kIdAlphaMode = 0x53C0;
constexpr uint32_t kIdAspectRatioType = 0x54B3;
constexpr uint32_t kIdColour = 0x55B0;
constexpr uint32_t kIdMasteringMetadata = 0x55D0;
constexpr uint32_t kIdLuminanceMax = 0x55D9;
constexpr uint32_t kIdLuminanceMin = 0x55DA;
constexpr uint32_t kIdPrimaryBChromaticityX = 0x55D5;
constexpr uint32_t kIdPrimaryBChromaticityY = 0x55D6;
constexpr uint32_t kIdPrimaryGChromaticityX = 0x55D3;
constexpr uint32_t kIdPrimaryGChromaticityY = 0x55D4;
constexpr uint32_t kIdPrimaryRChromaticityX = 0x55D1;
constexpr uint32_t kIdPrimaryRChromaticityY = 0x55D2;
constexpr uint32_t kIdWhitePointChromaticityX = 0x55D7;
constexpr uint32_t kIdWhitePointChromaticityY = 0x55D8;
constexpr uint32_t kIdMatrixCoefficients = 0x55B1;
constexpr uint32_t kIdMaxCLL = 0x55BC;
constexpr uint32_t kIdMaxFALL = 0x55BD;
constexpr uint32_t kIdPrimaries = 0x55BB;
constexpr uint32_t kIdRange = 0x55B9;
constexpr uint32_t kIdTransferCharacteristics = 0x55BA;
constexpr uint32_t kIdDisplayHeight = 0x54BA;
constexpr uint32_t kIdDisplayUnit = 0x54B2;
constexpr uint32_t kIdDisplayWidth = 0x54B0;
constexpr uint32_t kIdFieldOrder = 0x9D;
constexpr uint32_t kIdFlagInterlaced = 0x9A;
constexpr uint32_t kIdFrameRate = 0x2383E3;
constexpr uint32_t kIdPixelCropBottom = 0x54AA;
constexpr uint32_t kIdPixelCropLeft = 0x54CC;
constexpr uint32_t kIdPixelCropRight = 0x54DD;
constexpr uint32_t kIdPixelCropTop = 0x54BB;
constexpr uint32_t kIdPixelHeight = 0xBA;
constexpr uint32_t kIdPixelWidth = 0xB0;
constexpr uint32_t kIdProjection = 0x7670;
constexpr uint32_t kIdStereoMode = 0x53B8;
constexpr uint32_t kIdUncompressedFourCC = 0x2EB524;

// The CodecIDs
constexpr const char* kCodecV_AV1 = "V_AV1";
constexpr const char* kCodecV_MPEG1 = "V_MPEG1";
constexpr const char* kCodecV_MPEG2 = "V_MPEG2";
constexpr const char* kCodecV_MPEG4_ISO_AVC = "V_MPEG4/ISO/AVC";
constexpr const char* kCodecV_MPEGH_ISO_HEVC = "V_MPEGH/ISO/HEVC";
constexpr const char* kCodecV_MPEGI_ISO_VVC = "V_MPEGI/ISO/VVC";
constexpr const char* kCodecV_MS_VFW_FOURCC = "V_MS/VFW/FOURCC";
constexpr const char* kCodecV_VC1 = "V_VC1";
constexpr const char* kCodecV_VP8 = "V_VP8";
constexpr const char* kCodecV_VP9 = "V_VP9";
constexpr const char* kCodecA_AAC = "A_AAC";
constexpr const char* kCodecA_AC3 = "A_AC3";
constexpr const char* kCodecA_ALAC = "A_ALAC";
constexpr const char* kCodecA_DTS = "A_DTS";
constexpr const char* kCodecA_DTS_EXPRESS = "A_DTS/EXPRESS";
constexpr const char* kCodecA_EAC3 = "A_EAC3";
constexpr const char* kCodecA_FLAC = "A_FLAC";
constexpr const char* kCodecA_MLP = "A_MLP";
constexpr const char* kCodecA_MPEG_L3 = "A_MPEG/L3";
constexpr const char* kCodecA_MS_ACM = "A_MS/ACM";
constexpr const char* kCodecA_OPUS = "A_OPUS";
constexpr const char* kCodecA_PCM_FLOAT_IEEE = "A_PCM/FLOAT/IEEE";
constexpr const char* kCodecA_PCM_INT_BIG = "A_PCM/INT/BIG";
constexpr const char* kCodecA_PCM_INT_LIT = "A_PCM/INT/LIT";
constexpr const char* kCodecA_TRUEHD = "A_TRUEHD";
constexpr const char* kCodecA_VORBIS = "A_VORBIS";
constexpr const char* kCodecA_WAVPACK4 = "A_WAVPACK4";
constexpr const char* kCodecS_DVBSUB = "S_DVBSUB";
constexpr const char* kCodecS_HDMV_PGS = "S_HDMV/PGS";
constexpr const char* kCodecS_TEXT_ASCII = "S_TEXT/ASCII";
constexpr const char* kCodecS_TEXT_ASS = "S_TEXT/ASS";
constexpr const char* kCodecS_TEXT_SSA = "S_TEXT/SSA";
constexpr const char* kCodecS_TEXT_UTF8 = "S_TEXT/UTF8";
constexpr const char* kCodecS_TEXT_WEBVTT = "S_TEXT/WEBVTT";
constexpr const char* kCodecS_VOBSUB = "S_VOBSUB";
constexpr const char* kCodecD_WEBVTT_SUBTITLES = "D_WEBVTT/SUBTITLES";

// StereoMode: how the two views of a picture are stored
enum StereoMode : unsigned
{
    kStereoMono = 0,
    kStereoSideBySideLeftFirst = 1,
    kStereoTopBottomRightFirst = 2,
    kStereoTopBottomLeftFirst = 3,
    kStereoCheckerboardRightFirst = 4,
    kStereoCheckerboardLeftFirst = 5,
    kStereoRowsRightFirst = 6,
    kStereoRowsLeftFirst = 7,
    kStereoColumnsRightFirst = 8,
    kStereoColumnsLeftFirst = 9,
    kStereoAnaglyphCyanRed = 10,
    kStereoSideBySideRightFirst = 11,
    kStereoAnaglyphGreenMagenta = 12,
    kStereoBothLeftFirst = 13,  // both views in one block
    kStereoBothRightFirst = 14
};

// An element that cannot be inside a Cluster: a top level element of the Segment, or the start of the next file of a
// join. It ends the Cluster before it when that Cluster's size is unknown (a live writer leaves it so) or runs past
// where its data really ends.
inline bool endsCluster(const uint32_t id)
{
    switch (id)
    {
    case kIdCluster:
    case kIdCues:
    case kIdTags:
    case kIdChapters:
    case kIdAttachments:
    case kIdSeekHead:
    case kIdInfo:
    case kIdTracks:
    case kIdSegment:
    case kIdEBML:
        return true;
    default:
        return false;
    }
}

#endif
