// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "tsDemuxer.h"

#include "opusStreamReader.h"
#include "subTrackFilter.h"

#include "textstParser.h"

#include <fs/nameAlias.h>
#include <fs/systemlog.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include "abstractStreamReader.h"
#include "ac3Codec.h"
#include "bitmapSubtitles.h"
#include "bufferedFileReader.h"
#include "crc32.h"
#include "encryptedInput.h"
#include "hevc.h"
#include "matroskaParser.h"
#include "mpegStreamReader.h"
#include "mpegVideo.h"
#include "nalUnits.h"
#include "vc1Parser.h"
#include "vodCoreException.h"
#include "vod_common.h"

using namespace std;

namespace
{
// ** A FILE CUT AT ANY BYTE IS READ FROM ITS FIRST WHOLE PACKET. ** The next packet from cur on. Where cur is not the
// sync byte of a packet, as at the start of a file cut inside a packet or after a damaged part, the search went to the
// next 0x47 byte, and a 0x47 inside the payload in front of the first packet was taken for one: its header said a
// size no packet has, and the file could not even be listed. A 0x47 is now taken when the packet after it, step bytes
// on, begins with 0x47 too (or lies beyond the block). checkFirst asks the same of the first packet of a file, whose
// start may be any byte. A packet found where it was expected is taken as before.
uint8_t* findPacket(uint8_t* cur, const uint8_t* lastFrameAddr, const int step, const bool checkFirst)
{
    if (!checkFirst && cur <= lastFrameAddr && *cur == 0x47)
        return cur;
    for (; cur <= lastFrameAddr; ++cur)
        if (*cur == 0x47 && (cur + step > lastFrameAddr || cur[step] == 0x47))
            break;
    return cur;
}

// The streams of a PMT, for the report (--report)
std::string pmtText(const TS_program_map_section& pmt, const int pmtPid);

// A PMT is read again in every block of a file: the report gets it once for each file and each content
void tracePmt(const std::string& streamName, const TS_program_map_section& pmt, const int pmtPid)
{
    if (!diagReport::active || traceWarnings::muted > 0)
        return;
    static std::mutex lock;
    static std::set<std::string> said;
    const std::string line = "TS \"" + streamName + "\": " + pmtText(pmt, pmtPid);
    {
        const std::lock_guard<std::mutex> guard(lock);
        if (!said.insert(line).second)
            return;
    }
    LTRACE(LT_DEBUG, 0, line);
}

std::string pmtText(const TS_program_map_section& pmt, const int pmtPid)
{
    std::ostringstream s;
    s << "PMT on PID " << pmtPid << ", program " << pmt.program_number << ", PCR on PID " << pmt.pcr_pid << ":";
    for (const auto& [pid, info] : pmt.pidList)
    {
        s << " PID " << pid << " type 0x" << std::hex << static_cast<int>(info.m_streamType) << std::dec;
        if (info.m_lang[0] != 0)
            s << " " << std::string(info.m_lang, strnlen(info.m_lang, 3));
        if (info.isSecondary)
            s << " secondary";
    }
    return s.str();
}

// ** PROGRAMS THAT SHARE ONE PMT PID (#31 K56). ** A PAT may give the program maps of several programs one PID, told
// apart by their program number (ISO/IEC 13818-1, 2.4.4.8), and a capture of one program from a satellite or cable
// multiplex can keep the maps of all the others on it, or of programs its PAT no longer names at all. The first map
// that came on the PID was taken for the file: a program with no data in the file, or one the PAT does not name, and
// the video and sound of the recording could not be used, or the second program of the file was left out. On such a
// PID every map is read, a map counts only when the PAT names its program, and of several named programs those whose
// streams carry data in the file are kept. Where no map of the PID matches the PAT, the first map is taken, as before.
// A PID of one program whose maps match the PAT is read as it always was.

// The program map sections a packet of a shared PMT PID completes. A packet can end one section and begin several
// more (the pointer field says where the first new one begins), so each is cut out by its length. Each comes back
// behind a pointer field of 0, as the first section of a packet, which is how TS_program_map_section reads it.
struct SectionReader
{
    std::vector<uint8_t> pending;

    void add(const uint8_t* payload, const uint8_t* end, const bool unitStart,
             std::vector<std::vector<uint8_t>>& sections)
    {
        if (payload >= end)
            return;
        if (unitStart)
        {
            const int pointer = *payload++;
            if (pointer > end - payload)
            {
                pending.clear();
                return;
            }
            if (!pending.empty())
            {
                pending.insert(pending.end(), payload, payload + pointer);
                cut(sections);
            }
            pending.assign(payload + pointer, end);
        }
        else if (!pending.empty())
            pending.insert(pending.end(), payload, end);
        cut(sections);
        // a section is at most 1024 bytes: anything longer is damage
        if (pending.size() > 4096)
            pending.clear();
    }

   private:
    void cut(std::vector<std::vector<uint8_t>>& sections)
    {
        size_t pos = 0;
        while (pending.size() - pos >= 3 && pending[pos] != 0xFF)
        {
            const size_t len = 3 + ((pending[pos + 1] & 0x0F) << 8 | pending[pos + 2]);
            if (pending.size() - pos < len)
                break;
            std::vector<uint8_t> section(1, 0);
            section.insert(section.end(), pending.begin() + static_cast<std::ptrdiff_t>(pos),
                           pending.begin() + static_cast<std::ptrdiff_t>(pos + len));
            sections.push_back(std::move(section));
            pos += len;
        }
        if (pos < pending.size() && pending[pos] == 0xFF)
            pending.clear();  // stuffing to the end of the packet
        else
            pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(pos));
    }
};

// A whole program map section behind its pointer field, whose CRC is right
bool isProgramMap(const std::vector<uint8_t>& s)
{
    return s.size() >= 17 && s[0] == 0 && s[1] == 2 && (s[2] & 0x80) != 0 &&
           calculateCRC32(s.data() + 1, s.size() - 1) == 0;
}

// Whether the program map section of a buffer that begins with its pointer field (isFullBuff is true) has a right CRC
bool mapCrcGood(const uint8_t* buffer, const int len)
{
    const uint8_t* section = buffer + 1 + buffer[0];
    const uint8_t* end = buffer + len;
    if (end - section < 3)
        return false;
    const int sectionLength = (section[1] & 0x0f) << 8 | section[2];
    return end - section >= 3 + sectionLength && calculateCRC32(section, 3 + sectionLength) == 0;
}

// The program number of the program map section of a buffer that begins with its pointer field (isFullBuff is true);
// -1 where the section is too short to hold one. A damaged map of a few bytes passed the test of a full section, and
// its program number was read past the end of the buffer (found by fuzzing).
int programOfMap(const uint8_t* buffer, const size_t len)
{
    if (len < 1 || static_cast<size_t>(buffer[0]) + 1 + 5 > len)
        return -1;
    const uint8_t* section = buffer + 1 + buffer[0];
    return section[3] << 8 | section[4];
}
int programOfMap(const std::vector<uint8_t>& buffer) { return programOfMap(buffer.data(), buffer.size()); }

// The kind of the first picture of the start of a PES, as the video readers start the order of the pictures again at
// it after the pictures of a file before (JoinStart): an IDR picture (H.264 NAL unit type 5, held: the last picture
// before it is held to its decoding time; H.265 BLA and IDR, types 16 to 20), an I picture of another kind (an H.264
// slice of type I or SI; H.265 CRA and the reserved IRAP types 21 to 23), or another picture
enum JoinStart
{
    JOIN_ON,        // the next file goes on in the order of the pictures of the file before
    JOIN_INTRA,     // an I picture
    JOIN_IDR,       // an IDR or BLA picture (H.265)
    JOIN_IDR_HELD,  // an IDR picture, the last picture before it held (H.264)
    JOIN_KIND = 7,
    JOIN_FEW = 8,  // (a flag) the file holds fewer pictures than its first time shown is looked for in (fileVideoStart)
    // (a flag) the file holds fewer than 8 pictures
    JOIN_SHORT = 16,
    // (a flag) JOIN_ON, but the picture is no sign that the file goes on inside a group of pictures: an I picture of
    // MPEG-1, MPEG-2 or VC-1 or an IDR or CRA picture of VVC (their readers go on in the order), or a start that holds
    // no picture yet, only headers
    JOIN_NOT_INSIDE = 32,
};
// The start of a PES of MPEG-1 or MPEG-2, of VC-1, where an entry point tells it, or of VVC (startKind)
int otherStartKind(const std::vector<uint8_t>& start, const StreamType stream)
{
    const bool vc1 = stream == StreamType::VIDEO_VC1;
    for (size_t i = 0; i + 5 < start.size(); ++i)
    {
        if (start[i] != 0 || start[i + 1] != 0 || start[i + 2] != 1)
            continue;
        if (stream == StreamType::VIDEO_H266)
        {
            const int type = start[i + 4] >> 3;  // (NAL unit types up to 11 are slices, 7 to 9 of IDR and CRA)
            if (type < 12)
                return type >= 7 && type <= 9 ? JOIN_ON | JOIN_NOT_INSIDE : JOIN_ON;
            continue;
        }
        const int code = start[i + 3];
        if (vc1 && (code == 0x0e || code == 0x0f))
            return JOIN_ON | JOIN_NOT_INSIDE;
        if (vc1 ? code == 0x0d : code == 0)
            return !vc1 && (start[i + 5] >> 3 & 7) == 1 ? JOIN_ON | JOIN_NOT_INSIDE : JOIN_ON;
    }
    return JOIN_ON | JOIN_NOT_INSIDE;
}
// a video whose reader counts the pictures one after another (CountedVideo)
bool isCountedVideo(const StreamType type)
{
    return type == StreamType::VIDEO_MPEG1 || type == StreamType::VIDEO_MPEG2 || type == StreamType::VIDEO_VC1;
}
int startKind(const std::vector<uint8_t>& start, const bool h265)
{
    for (size_t i = 0; i + 4 < start.size(); ++i)
    {
        if (start[i] != 0 || start[i + 1] != 0 || start[i + 2] != 1)
            continue;
        const int type = h265 ? (start[i + 3] >> 1) & 0x3f : start[i + 3] & 0x1f;
        if (h265)
        {
            if (type >= 16 && type <= 20)
                return JOIN_IDR;
            if (type >= 21 && type <= 23)
                return JOIN_INTRA;
            if (type < 32)
                return JOIN_ON;  // a slice of a picture of another kind
            continue;
        }
        if (type == 5)
            return JOIN_IDR_HELD;
        if (type < 1 || type > 4)
            continue;
        // first_mb_in_slice and slice_type, two Exp-Golomb codes (no emulation prevention byte can come in the
        // first bytes of a slice header); -1: no code (more than 31 zero bits, a damaged slice header)
        size_t bit = (i + 4) * 8;
        const auto ue = [&start, &bit]() -> int64_t
        {
            int zeros = 0;
            while (bit < start.size() * 8 && !(start[bit / 8] >> (7 - bit % 8) & 1))
            {
                if (++zeros > 31)
                    return -1;
                ++bit;
            }
            ++bit;
            int64_t value = 0;
            for (int k = 0; k < zeros && bit < start.size() * 8; ++k, ++bit)
                value = value << 1 | (start[bit / 8] >> (7 - bit % 8) & 1);
            return (int64_t{1} << zeros) - 1 + value;
        };
        if (ue() < 0)
            return JOIN_ON;
        const int64_t sliceType = ue();
        return sliceType >= 0 && (sliceType % 5 == 2 || sliceType % 5 == 4) ? JOIN_INTRA : JOIN_ON;
    }
    return JOIN_ON | JOIN_NOT_INSIDE;
}
}  // namespace

bool isM2TSExt(const std::string& streamName)
{
    const string sName = strToLowerCase(unquoteStr(streamName));
    return strEndWith(sName, ".m2ts") || strEndWith(sName, ".mts") || strEndWith(sName, ".ssif");
}

TSDemuxer::TSDemuxer(const BufferedReaderManager& readManager, const char* streamName)
    : m_readManager(readManager),
      m_curPos(nullptr),
      m_pmtPid(0),
      m_codecReady(false),
      m_readCnt(0),
      m_dataProcessed(0),
      m_notificated(false),
      m_tmpBuffer{}
{
    memset(m_lastCounter, 0xFF, sizeof(m_lastCounter));
    m_firstPCRTime = -1;
    m_bufferedReader = m_readManager.getReader(streamName);
    m_readerID = m_bufferedReader->createReader(TS_FRAME_SIZE);
    if (m_bufferedReader == nullptr)
        THROW(ERR_SOURCE,
              "TS demuxer can't accept reader because this reader does not support BufferedReader interface")
    m_scale = 1;
    m_nptPos = 0;
    m_tmpBufferLen = 0;
    m_m2tsMode = false;
    m_lastReadRez = 0;
    m_m2tsHdrDiscarded = false;
    m_firstPTS = -1;
    m_lastPTS = -1;
    m_firstVideoPTS = -1;
    m_firstSeenVideoPTS = -1;
    m_firstVideoPtsOfProgram.clear();
    m_firstSeenVideoPtsOfProgram.clear();
    m_lastVideoPTS = -1;
    m_lastVideoDTS = -1;
    m_videoDtsGap = -1;
    m_videoDtsGapShown = false;
    m_videoStepOfJoin = false;
    m_videoShownStep = ShownStep();
    m_firstCall = true;
    m_prevFileLen = m_trueHdLen = m_trueHdLess = m_trueHdStep = 0;
    m_curFileNum = 0;
    m_soundParts.clear();
    m_soundFirst.clear();
    m_soundStart.clear();
    m_soundFrames.clear();
    m_lastPCRVal = -1;
    m_nonMVCVideoFound = false;
    m_firstDemuxCall = true;
    memset(m_acceptedPidCache, 0, sizeof(m_acceptedPidCache));
}

bool TSDemuxer::mvcContinueExpected() const { return !m_nonMVCVideoFound && strEndWith(m_streamNameLow, "ssif"); }

// The codec of a video PES of a file without a PAT, from the first start code of its data (getTrackList): what a
// broadcast PES begins with, an access unit delimiter, a parameter set or SEI of H.264 or HEVC, or the sequence,
// GOP or picture header of MPEG-2. Anything else is taken as MPEG-2 video: only the place a join gives the next file
// (endJoinFile) depends on that; the codec the listing shows is found by the readers all the same.
static StreamType pesVideoType(const std::vector<uint8_t>& data)
{
    size_t at = 0;
    if (data.size() >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1)
        at = 1;
    if (data.size() < at + 5 || data[at] != 0 || data[at + 1] != 0 || data[at + 2] != 1)
        return StreamType::VIDEO_MPEG2;
    const uint8_t c = data[at + 3];
    if (c == 0x09 || c == 0x06 || c == 0x27 || c == 0x47 || c == 0x67)
        return StreamType::VIDEO_H264;  // access unit delimiter, SEI, sequence parameter set
    if ((c == 0x46 || c == 0x40 || c == 0x42 || c == 0x4E) && data[at + 4] == 0x01)
        return StreamType::VIDEO_H265;  // access unit delimiter, VPS, SPS, prefix SEI, of layer 0 and temporal ID 0
    return StreamType::VIDEO_MPEG2;
}

void TSDemuxer::getTrackList(std::map<int32_t, TrackInfo>& trackList)
{
    // A program map section that spans packets is put together for each PMT PID on its own (readers, below). One buffer
    // served every PID, so where the maps of two PIDs each span packets and come interleaved, the packet of the other
    // PID was glued into the section: the map was lost, or read with streams that are not in it.
    // The first map with a wrong CRC of each PMT PID, taken only where no right one comes (see readPat), and the PMT
    // PIDs whose map was taken
    std::map<int, std::vector<uint8_t>> damagedMaps;
    std::set<int> mapTaken;
    uint32_t tmpBufferLen = 0;
    int64_t tailLeft = 0;  // bytes after the last packet of a block of 204-byte packets that lie in the next block
    uint32_t readedBytes;
    uint32_t totalReadedBytes = 0;
    m_lastReadRez = 0;
    bool firstPAT = true;
    bool unmarkedDamage = false;
    bool patSeen = false;    // a packet of PID 0 came (see missingProgramTable)
    bool anyPacket = false;  // a TS packet that can be read came
    m_missingTable = nullptr;
    std::map<int, int> nonProcPMTPid;

    bool m2tsHdrDiscarded = false;
    bool firstPacket = true;
    int lastReadRez = 0;
    uint8_t* curPos = nullptr;
    // For the whole scan: forgotten at each block, the map of a program that came in the block after the PAT was passed
    // over until a PAT stood before it in one block, and a part of a recording did not list that program at all
    TS_program_association_section pat;
    // The shared PMT PIDs (#31 K56): the first map of each program the PAT names, the first map of another program,
    // and the packets of each PID, to tell the programs that have data in the file
    struct SharedPid
    {
        std::map<int, std::vector<uint8_t>> ofProgram;
        std::vector<uint8_t> firstOther;
        bool taken = false;
    };
    std::map<int, SharedPid> sharedPids;
    std::map<int, SectionReader> readers;
    std::vector<int64_t> packetsOfPid(8192);
    std::map<int, int> pesStreamIds;                    // the stream ID of the first PES of each PID
    std::map<int, std::vector<uint8_t>> pesFirstBytes;  // the first bytes of the data of that PES
    const auto takeMap = [&](uint8_t* buffer, const int len, const int pid)
    {
        takeProgramMap(buffer, len, pid);
        for (const auto& [fst, snd] : m_pmt.pidList)
        {
            TrackInfo track(isDvbSubtitlePid(snd.m_pid)               ? TRACKTYPE_PGS
                            : isAribPid(snd.m_pid)                    ? TRACKTYPE_ARIB
                            : snd.m_streamType == StreamType::SUB_TGS ? TRACKTYPE_SRT
                                                                      : static_cast<int>(snd.m_streamType),
                            snd.m_lang, 0, snd.m_dvbDescriptor);
            if (snd.m_streamType == StreamType::PRIVATE_DATA)
            {
                track.m_soundDescriptor = snd.m_soundDescriptor;
                track.m_componentTag = snd.m_componentTag;
                track.m_dataComponentId = snd.m_dataComponentId;
                track.m_av1Declared = snd.m_av1Registration;
                track.m_bareTrack = snd.m_bare;
                // the padding at the end of an Opus track (opusEndTrimOfFile), in ns as a Matroska source gives it;
                // of a single file only: in a join the end is that of the last file
                if (snd.m_opusRegistration && m_joinFiles.size() <= 1)
                    if (const int trim = opusEndTrimOfFile(snd.m_pid); trim > 0)
                        track.m_srcParams["srcendpadding"] = std::to_string(trim * 1000000000LL / 48000);
                // What the PMT says is AC-4 is named by it, and left out: it is not guessed from
                // its bytes, where a chance match could list it as another codec
                if (snd.m_ac4Descriptor != 0 && snd.m_soundDescriptor == 0 && snd.m_dvbDescriptor == 0)
                {
                    std::ostringstream what;
                    what << "AC-4 audio (stream type 0x6, descriptor 0x" << std::hex << snd.m_ac4Descriptor << ")";
                    track.m_srcParams["srcnotsupported"] = what.str();
                    track.m_srcParams["srcleftout"] = "it holds AC-4 audio, which tsMuxeR does not mux";
                }
            }
            trackList.insert(std::make_pair(snd.m_pid, track));
        }
    };
    // Whether every PMT PID has given its map, now that pid has: the scan then ends, and the reader goes back to the
    // start of the file
    const auto allTaken = [&](const int pid)
    {
        nonProcPMTPid.erase(pid);
        if (!nonProcPMTPid.empty() || mvcContinueExpected())
            return false;
        auto br = dynamic_cast<BufferedFileReader*>(m_bufferedReader);
        if (br)
            br->incSeek(m_readerID, -static_cast<int64_t>(totalReadedBytes));
        else
            THROW(ERR_SOURCE, "Function TSDemuxer::getTrackList required bufferedReader!")
        return true;
    };
    while (totalReadedBytes < DETECT_STREAM_BUFFER_SIZE && lastReadRez != BufferedReader::DATA_EOF)
    {
        lastReadRez = 0;
        uint8_t* data = m_bufferedReader->readBlock(m_readerID, readedBytes, lastReadRez);
        totalReadedBytes += readedBytes;
        data += TS_FRAME_SIZE;
        const uint32_t tmpBufferLenBefore = tmpBufferLen;
        if (tmpBufferLen > 0)
        {
            memcpy(data - tmpBufferLen, m_tmpBuffer, tmpBufferLen);
            data -= tmpBufferLen;
            readedBytes += tmpBufferLen;
            tmpBufferLen = 0;
        }
        uint8_t* lastFrameAddr = data + readedBytes - TS_FRAME_SIZE;

        if (m_firstCall)
        {
            m_m2tsMode = checkForRealM2ts(data, lastFrameAddr, m_m2tsMode);
            m_firstCall = false;
        }

        // of a file of 204-byte packets: the bytes after the last packet of the block before that lie in this one
        curPos = data + (tmpBufferLenBefore == 0 ? tailLeft : 0);
        tailLeft = 0;
        for (; curPos <= lastFrameAddr; curPos += TS_FRAME_SIZE + m_tail)
        {
            if (!m2tsHdrDiscarded && m_m2tsMode)
                curPos += 4;
            curPos = findPacket(curPos, lastFrameAddr, m_m2tsMode ? 192 : TS_FRAME_SIZE + m_tail, firstPacket);
            if (curPos > lastFrameAddr)
            {
                m2tsHdrDiscarded = true;
                break;
            }
            m2tsHdrDiscarded = false;
            firstPacket = false;
            auto tsPacket = reinterpret_cast<TSPacket*>(curPos);
            int pid = tsPacket->getPID();

            // ** A DAMAGED PACKET IS PASSED OVER. ** Nothing in a packet of a recording with bad reception can be
            // trusted, its adaptation field neither, and a receiver does not mark every such packet
            // (transport_error_indicator, ISO/IEC 13818-1, 2.4.3.2). One of them stopped the listing of a whole
            // recording. The file is taken for something else only if the scan finds no track at all, below.
            if (TS_FRAME_SIZE < tsPacket->getHeaderSize())
            {
                if (!tsPacket->tei)
                    unmarkedDamage = true;
                continue;
            }
            anyPacket = true;
            if (pid == 0)
            {  // PAT
                patSeen = true;
                readPat(pat, curPos + tsPacket->getHeaderSize(), TS_FRAME_SIZE - tsPacket->getHeaderSize());
                if (firstPAT && !pat.pmtPids.empty())
                {
                    firstPAT = false;
                    nonProcPMTPid = pat.pmtPids;
                }
            }
            else if (pat.pmtPids.find(pid) != pat.pmtPids.end())
            {  // PMT
                const std::set<int>& named = pat.programsOfPid[pid];
                if (m_sharedPmtPids.count(pid) || named.size() > 1)
                {
                    m_sharedPmtPids.insert(pid);
                    std::vector<std::vector<uint8_t>> sections;
                    readers[pid].add(curPos + tsPacket->getHeaderSize(), curPos + TS_FRAME_SIZE, tsPacket->payloadStart,
                                     sections);
                    SharedPid& shared = sharedPids[pid];
                    for (std::vector<uint8_t>& section : sections)
                    {
                        if (shared.taken || !isProgramMap(section))
                            continue;
                        const int program = programOfMap(section);
                        if (!named.count(program))
                        {
                            if (shared.firstOther.empty())
                                shared.firstOther = std::move(section);
                        }
                        else if (named.size() == 1)
                        {
                            // the one program the PAT names on the PID: its map is the one, as soon as it comes
                            shared.taken = true;
                            takeMap(section.data(), static_cast<int>(section.size()), pid);
                            if (allTaken(pid))
                                return;
                        }
                        else
                            shared.ofProgram.try_emplace(program, std::move(section));
                    }
                    continue;
                }
                // ** THE SECTIONS OF A PMT PID ARE CUT WHERE THEY START. ** A cable recording sends another table on
                // the PMT PID beside the map (table 0xC0 of ATSC A/65 and SCTE, every few packets): the packets were
                // added to one buffer, which held the other table first and never became a map, so the map that came
                // after it was not read and the listing named no track. Each section now starts where the pointer
                // field of a packet says, and only a program map (table 0x02) is read; a section that would outgrow
                // 4096 bytes is damage and dropped (SectionReader).
                std::vector<std::vector<uint8_t>> sections;
                readers[pid].add(curPos + tsPacket->getHeaderSize(), curPos + TS_FRAME_SIZE, tsPacket->payloadStart,
                                 sections);
                for (std::vector<uint8_t>& pmtBuffer : sections)
                {
                    const int pmtBufferLen = static_cast<int>(pmtBuffer.size());
                    if (pmtBufferLen >= 2 && pmtBuffer[1] == 0x02 &&
                        TS_program_map_section::isFullBuff(pmtBuffer.data(), pmtBufferLen))
                    {
                        if (!mapCrcGood(pmtBuffer.data(), pmtBufferLen))
                        {
                            damagedMaps.try_emplace(pid, pmtBuffer);
                            pmtBuffer.clear();
                            continue;
                        }
                        m_goodPmtSeen = true;
                        // The map of a program the PAT does not name on this PID: the PID is read as a shared one
                        // from here on, and this map is taken only if none of the program the PAT names comes
                        if (!named.empty() && !named.count(programOfMap(pmtBuffer)))
                        {
                            m_sharedPmtPids.insert(pid);
                            sharedPids[pid].firstOther = pmtBuffer;
                            pmtBuffer.clear();
                            continue;
                        }
                        takeMap(pmtBuffer.data(), pmtBufferLen, pid);
                        mapTaken.insert(pid);
                        pmtBuffer.clear();
                        if (allTaken(pid))
                            return;
                    }
                }
            }
            else if (tsPacket->dataExists)
            {
                ++packetsOfPid[pid];
                // the stream ID of the first PES of each PID: where the file has no PAT, it says the tracks (below)
                const uint8_t* payload = curPos + tsPacket->getHeaderSize();
                if (tsPacket->payloadStart && pid != 0x1FFF && payload + 9 <= curPos + TS_FRAME_SIZE &&
                    payload[0] == 0 && payload[1] == 0 && payload[2] == 1 && pesStreamIds.count(pid) == 0)
                {
                    pesStreamIds.emplace(pid, payload[3]);
                    // and the first bytes of its data, past the PES header, which tell LATM and ARIB captions
                    const uint8_t* esData = payload + 9 + payload[8];
                    const uint8_t* packetEnd = curPos + TS_FRAME_SIZE;
                    if (esData < packetEnd)
                        pesFirstBytes[pid].assign(esData, (std::min)(esData + 8, packetEnd));
                }
            }
        }
        if (curPos < data + readedBytes)
        {
            // What is carried over is the part of a packet the block ended in, so it is shorter than a
            // packet. Anything longer would not fit in m_tmpBuffer, nor in the room reserved in front of
            // the next block.
            tmpBufferLen = static_cast<uint32_t>(data + readedBytes - curPos);
            if (tmpBufferLen > TS_FRAME_SIZE)
                THROW(ERR_SOURCE, "TS track scan: " << tmpBufferLen << " bytes left over at the end of a block")
            memmove(m_tmpBuffer, curPos, tmpBufferLen);
        }
        else if (m_tail)
            tailLeft = curPos - (data + readedBytes);
    }

    // A PMT PID that gave maps with a wrong CRC only: the first of them, as it was taken before
    for (auto& [pid, section] : damagedMaps)
        if (!mapTaken.count(pid) && !m_sharedPmtPids.count(pid))
            takeMap(section.data(), static_cast<int>(section.size()), pid);

    // The shared PMT PIDs whose map is not taken yet: of the programs the PAT names, those whose streams carry data,
    // or all of them where none does; where the PAT names none of the maps, the first map, as before
    for (auto& [pid, shared] : sharedPids)
    {
        if (shared.taken)
            continue;
        std::vector<std::vector<uint8_t>*> withData;
        for (auto& [program, section] : shared.ofProgram)
        {
            TS_program_map_section map;
            std::vector<uint8_t> copy = section;
            if (!map.deserialize(copy.data(), static_cast<int>(copy.size())))
                continue;
            if (std::any_of(map.pidList.begin(), map.pidList.end(), [&](const auto& stream)
                            { return stream.first >= 0 && stream.first < 8192 && packetsOfPid[stream.first] > 0; }))
                withData.push_back(&section);
        }
        if (withData.empty())
            for (auto& [program, section] : shared.ofProgram) withData.push_back(&section);
        for (std::vector<uint8_t>* section : withData) takeMap(section->data(), static_cast<int>(section->size()), pid);
        if (withData.empty() && !shared.firstOther.empty())
            takeMap(shared.firstOther.data(), static_cast<int>(shared.firstOther.size()), pid);
    }

    // ** A TS WITHOUT A PAT IS LISTED BY ITS PES HEADERS. ** A recording cut out of a stream, or one that kept only
    // some of its PIDs, can have no PAT: the tracks are named by it and its PMT, so such a file listed none, and a
    // track could be muxed only by naming its codec and its PID. Each PID whose packets begin PES is now a track, of
    // the kind its stream ID says (video, MPEG audio, private data), and the readers find its codec from its data, as
    // they do for a stream type a PMT leaves open. A PID of PSI sections or of PES that are no audio or video (padding,
    // private stream 2, ECM and EMM, DSM-CC) is left out.
    //
    // ** AND ITS PES ARE READ AS THOSE OF A MAPPED STREAM. ** The demux takes the PES header off the data only for a
    // stream the program map names (demuxPacket); of any other PID the readers were given the PES with its headers,
    // and found no codec in them, nor could a mux that named codec and PID read them: an AC-3 track came out with a
    // bad frame at each PES. Each such PID is entered in the program map of this demuxer, as a stream of its kind, so
    // its headers are taken off and its times read as those of any stream. A video PID is entered as the codec its
    // first PES begins with (pesVideoType), which makes it the video the other tracks are timed against, and reads it
    // as a PMT of that codec has it read (an H.264 recording up to its first parameter sets, skipsLeadingPes). A file
    // with a PAT never comes here.
    //
    // Two kinds are told by the first bytes of their data, as the demux must know them before any reader sees it: AAC
    // in LATM, which a DVB-T2 or ISDB-Tb channel sends under an MPEG audio stream ID, and which the demux turns into
    // ADTS for the AAC reader only where the stream is declared so (LatmToAdts); and the captions of ISDB, a PES of
    // private stream 1 whose data identifier 0x80 says synchronised PES (ARIB STD-B24, volume 3), which the demux
    // gathers by caption only where the stream is declared so (isAribPid). Superimposed text, sent as asynchronous PES
    // (0x81) without a time, is left to the readers, as it is with a PMT.
    if (trackList.empty() && !patSeen && anyPacket)
        for (const auto& [pid, id] : pesStreamIds)
        {
            const auto bytes = pesFirstBytes.find(pid);
            const auto startsWith = [&](const uint8_t b0, const uint8_t mask1, const uint8_t b1)
            {
                return bytes != pesFirstBytes.end() && bytes->second.size() >= 2 && bytes->second[0] == b0 &&
                       (bytes->second[1] & mask1) == b1;
            };
            int type = 0;  // left to the readers
            StreamType mapped = StreamType::PRIVATE_DATA;
            bool aribCaptions = false;
            if (id >= 0xC0 && id <= 0xDF && startsWith(0x56, 0xE0, 0xE0))
            {
                type = static_cast<int>(StreamType::AUDIO_AAC_RAW);  // the LATM sync word, 0x2B7 in 11 bits
                mapped = StreamType::AUDIO_AAC_RAW;
            }
            else if (id >= 0xC0 && id <= 0xDF)
            {
                type = static_cast<int>(StreamType::AUDIO_MPEG1);  // MPEG audio, or AAC, which that reader passes on
                mapped = StreamType::AUDIO_MPEG1;
            }
            else if (id == 0xBD && startsWith(0x80, 0xFF, 0xFF))
            {
                type = TRACKTYPE_ARIB;  // data identifier 0x80, private stream ID 0xFF
                aribCaptions = true;
            }
            else if (id == 0xBD)
                type = static_cast<int>(StreamType::PRIVATE_DATA);  // AC-3, DTS, subtitles
            else if (id >= 0xE0 && id <= 0xEF)
                mapped = pesVideoType(bytes != pesFirstBytes.end() ? bytes->second : std::vector<uint8_t>());
            else if (id != 0xFD)
                continue;
            TrackInfo track(type, "", 0);
            PMTStreamInfo stream(mapped, pid, nullptr, 0, nullptr, "", false);
            // sound: every stream of private stream 2's extension (0xFD: TrueHD, DTS-HD, the sound of a second track),
            // and a private stream 1 that is no caption, teletext (data identifier 0x10 to 0x1F, 0x99 to 0x9B), DVB
            // subtitle (20 00) or PGS segment (0x14 to 0x18, 0x80): AC-3, DTS of any form, LPCM with its header
            if (id == 0xFD)
                stream.m_pesSound = true;
            else if (id == 0xBD && !aribCaptions && bytes != pesFirstBytes.end() && !bytes->second.empty())
            {
                const uint8_t b0 = bytes->second[0];
                const bool teletext = (b0 >= 0x10 && b0 <= 0x1F) || (b0 >= 0x99 && b0 <= 0x9B);
                const bool dvbSubtitle = startsWith(0x20, 0xFF, 0x00);
                const bool pgs = b0 == 0x80 || (b0 >= 0x14 && b0 <= 0x18);
                stream.m_pesSound = !teletext && !dvbSubtitle && !pgs;
            }
            // ** A VIDEO PES THAT DOES NOT BEGIN WITH A START CODE NAMES NO CODEC. ** It was taken for MPEG-2 (as a cut
            // of one begins so), and AV1 in the low overhead format, as some muxers write it under stream ID 0xE0,
            // was then listed and read as MPEG-2. Such a track, and a private stream that is neither sound nor
            // captions, says nothing of its codec (m_bare): the listing asks the AV1 reader on its strict rule first
            // (TrackInfo::m_bareTrack), and every probe after it as before.
            const bool startCode = bytes != pesFirstBytes.end() && bytes->second.size() >= 3 && bytes->second[0] == 0 &&
                                   bytes->second[1] == 0 &&
                                   (bytes->second[2] == 1 ||
                                    (bytes->second.size() >= 4 && bytes->second[2] == 0 && bytes->second[3] == 1));
            if ((id >= 0xE0 && id <= 0xEF && !startCode) || (id == 0xBD && !aribCaptions && !stream.m_pesSound))
            {
                stream.m_bare = true;
                track.m_bareTrack = true;
            }
            if (aribCaptions)
            {
                // the data component of captions; the component tag that would tell the service is in the PMT only
                track.m_dataComponentId = stream.m_dataComponentId = 0x0008;
            }
            trackList.insert(std::make_pair(pid, track));
            m_pmt.pidList.try_emplace(pid, stream);
            m_tracksFromPes = true;
        }

    // No track because the tables that name the tracks are not there: no PAT, or a PAT whose maps never came. A map
    // that came and names no stream is no missing table.
    m_tableScanWhole = lastReadRez == BufferedReader::DATA_EOF;
    if (trackList.empty() && anyPacket)
        m_missingTable = !patSeen                                                        ? "PAT"
                         : mapTaken.empty() && damagedMaps.empty() && sharedPids.empty() ? "PMT"
                                                                                         : nullptr;
    if (unmarkedDamage && trackList.empty())
        THROW(ERR_SOURCE, "Invalid tsPacket->getHeaderSize")
    auto br = dynamic_cast<BufferedFileReader*>(m_bufferedReader);
    if (br)
        br->incSeek(m_readerID, -static_cast<int64_t>(totalReadedBytes));
    else
        THROW(ERR_SOURCE, "Function TSDemuxer::getTrackList required bufferedReader!")
}

// The sound of a file cut at any byte, or written by a muxer that does not start each PES with a frame, can begin
// inside a frame. Its first PES then begins with the rest of a frame, and the time in its header is that of the frame
// in progress, or of the frame that starts later in the PES: which of the two depends on the muxer that wrote it. The
// readers leave the rest of the frame out and gave that time to the first whole frame, which then came a frame early
// (about 11 ms for DTS). Such PES are left out at the start of the file, up to the first one that begins with a frame,
// whose time is that frame's: the first PES is never more than a few frames. Only for the kinds whose frames begin with
// a sync word; a stream none of whose first LEAD_PES_MAX PES begins with a frame is read from where it starts, as
// before. The ExSS sync word begins a frame of a stream without a core only, as DTS Express is: where there is a core,
// a PES that begins with the extension of a frame carries the end of a frame whose core was before it.
//
// ** A PES THAT BEGINS PICTURES IS NOT THE REST OF A SOUND FRAME. ** A track whose stream type declares sound but that
// holds video is still found as video, with a warning (METADemuxer::detectTrackReader). Its PES begin with pictures,
// never with a sound frame, so its first four PES were left out: the pictures that carry the parameter sets were lost,
// and H.264, HEVC, MPEG-2 and AV1 under the AC-3, DTS or AAC stream type were listed as "Can't detect stream type",
// where 2.20.0 found them. A PES that begins where a picture stream can be entered ends the search at once, and the
// track is read from there, as before. Only those units count, not any start code: the sound of a mid-frame PES can
// hold 00 00 01 by chance (a DTS frame of silence does), and leading pictures that cannot be decoded are no loss.
static bool beginsPictures(const uint8_t* p, const uint8_t* end)
{
    if (end - p >= 3 && p[0] == 0x12 && p[1] == 0x00 && p[2] == 0x0A)
        return true;  // AV1: a temporal delimiter, then a sequence header (OBU types 2 and 1, with their sizes)
    if (end - p >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1)
        ++p;
    if (end - p < 5 || p[0] != 0 || p[1] != 0 || p[2] != 1)
        return false;
    const uint8_t c = p[3];
    if (c == 0xB3 || c == 0xB8 || c == 0x0F)
        return true;  // MPEG-1/2 sequence header or GOP, VC-1 sequence header
    if ((c & 0x80) == 0 && ((c & 0x1F) == 9 || (c & 0x1F) == 7 || (c & 0x1F) == 5 || c == 0x06))
        return true;  // H.264 access unit delimiter, sequence parameter set, IDR slice, SEI
    // HEVC: a random access picture, VPS, SPS, access unit delimiter or prefix SEI, of layer 0
    const int hevcType = c >> 1 & 0x3F;
    return (c & 0x81) == 0 && p[4] >= 1 && p[4] <= 7 &&
           ((hevcType >= 16 && hevcType <= 21) || hevcType == 32 || hevcType == 33 || hevcType == 35 || hevcType == 39);
}

// Whether the start of a PES of H.264 holds a sequence parameter set (NAL unit type 7) before its first picture: 1 it
// does, 0 a picture (a slice, NAL unit types 1 to 5) comes first, -1 neither within the bytes. An SPS after a picture
// belongs to a later access unit of the PES, and the pictures before it cannot be decoded.
static int h264SpsFirst(const uint8_t* p, const uint8_t* end)
{
    for (; end - p >= 4; ++p)
        if (p[0] == 0 && p[1] == 0 && p[2] == 1 && (p[3] & 0x80) == 0)
        {
            const int type = p[3] & 0x1F;
            if (type == 7)
                return 1;
            if (type >= 1 && type <= 5)
                return 0;
        }
    return -1;
}

// The same for MPEG-2 or MPEG-1 video: a sequence header (start code 0xB3) before the first picture (0x00)
static int mpeg2SequenceFirst(const uint8_t* p, const uint8_t* end)
{
    for (; end - p >= 4; ++p)
        if (p[0] == 0 && p[1] == 0 && p[2] == 1)
        {
            if (p[3] == 0xB3)
                return 1;
            if (p[3] == 0x00)
                return 0;
        }
    return -1;
}

// The same for HEVC: a VPS or SPS (NAL unit types 32, 33) before the first picture (a slice, types 0 to 31); and for
// VVC, whose unit type is in the second byte of the header: a VPS or SPS (14, 15) before the first picture (0 to 11)
static int hevcSetsFirst(const uint8_t* p, const uint8_t* end, const bool vvc)
{
    for (; end - p >= 5; ++p)
        if (p[0] == 0 && p[1] == 0 && p[2] == 1 && (p[3] & 0x80) == 0)
        {
            const int type = vvc ? p[4] >> 3 : p[3] >> 1 & 0x3F;
            if (type == (vvc ? 14 : 32) || type == (vvc ? 15 : 33))
                return 1;
            if (type <= (vvc ? 11 : 31))
                return 0;
        }
    return -1;
}

// The same for AV1: a sequence header (OBU type 1) before the first frame (a frame, frame header or tile group, OBU
// types 6, 3 and 4). The PES of a transport stream begins with a temporal unit, in one of two forms: with start codes
// in front of its OBUs, as tsMuxeR writes it, or as a chain of OBUs that carry their sizes, the low overhead format, as
// other muxers write it under stream type 0x06 without a descriptor. A PES that begins as neither is not judged here:
// 1, so that the track is read whole, as before. lowOverhead: whether the second form is taken (a track without the
// "AV01" descriptor is taken in that form only, as data in start codes says nothing of AV1 there).
static int av1SequenceFirst(const uint8_t* p, const uint8_t* end, const bool startCodes, const bool lowOverhead)
{
    const auto judge = [](const uint8_t header)
    {
        if (header & 0x80)
            return 2;  // the forbidden bit: no OBU
        switch ((header >> 3) & 0x0F)
        {
        case 1:
            return 1;  // OBU_SEQUENCE_HEADER
        case 3:
        case 4:
        case 6:
            return 0;  // OBU_FRAME_HEADER, OBU_TILE_GROUP, OBU_FRAME
        case 2:
        case 5:
        case 15:
            return -1;  // OBU_TEMPORAL_DELIMITER, OBU_METADATA, OBU_PADDING: on to the next
        default:
            return 2;  // a type no temporal unit begins with
        }
    };
    const bool startCode =
        end - p >= 3 && p[0] == 0 && p[1] == 0 && (p[2] == 1 || (end - p >= 4 && p[2] == 0 && p[3] == 1));
    if (startCode)
    {
        if (!startCodes)
            return 1;
        for (; end - p >= 4; ++p)
            if (p[0] == 0 && p[1] == 0 && p[2] == 1)
            {
                const int r = judge(p[3]);
                if (r == 0 || r == 1)
                    return r;
            }
        return -1;
    }
    if (!lowOverhead)
        return 1;
    while (p < end)
    {
        const uint8_t header = *p;
        if ((header & 0x02) == 0)
            return 1;  // obu_has_size_field: the low overhead format has it on every OBU
        const int r = judge(header);
        if (r != -1)
            return r == 2 ? 1 : r;
        p += 1 + ((header >> 2) & 1);  // the header, and its extension
        uint64_t size = 0;
        int i = 0;
        for (; i < 8; ++i)
        {
            if (p + i >= end)
                return -1;
            size |= static_cast<uint64_t>(p[i] & 0x7F) << (7 * i);
            if ((p[i] & 0x80) == 0)
                break;
        }
        if (i == 8)
            return 1;  // a size of more than 8 bytes: no OBU
        p += i + 1;
        if (size > static_cast<uint64_t>(end - p))
            return -1;
        p += size;
    }
    return -1;
}

// Whether the data begins as AV1 in the low overhead format: OBUs with their sizes, each header valid and each size
// landing on the next, three in a row or two that end where the data ends (the start of a PES, one temporal unit); or
// a temporal delimiter or a sequence header followed by a valid header, whose OBU may run past the data looked at (a
// key frame larger than the start of its PES)
static bool lowOverheadStart(const uint8_t* p, const uint8_t* end)
{
    const bool opens = end - p >= 2 && ((p[0] == 0x12 && p[1] == 0x00) || p[0] == 0x0A);
    int obus = 0;
    while (p < end && obus < 3)
    {
        const uint8_t header = *p;
        const int type = (header >> 3) & 0x0F;
        if ((header & 0x80) || !(header & 0x02) || type == 0 || (type > 8 && type != 15))
            return false;
        p += 1 + ((header >> 2) & 1);
        uint64_t size = 0;
        int i = 0;
        for (; i < 8; ++i)
        {
            if (p + i >= end)
                return false;
            size |= static_cast<uint64_t>(p[i] & 0x7F) << (7 * i);
            if ((p[i] & 0x80) == 0)
                break;
        }
        if (i == 8)
            return false;
        p += i + 1;
        if (size > static_cast<uint64_t>(end - p))
            return opens && obus >= 1;
        p += size;
        ++obus;
    }
    return obus >= 3 || (obus >= 2 && p == end);
}

// av1: 2 a track with the "AV01" descriptor, 1 one without any descriptor (av1Lead). A file of PES alone has no stream
// types, and a video PES there that begins with no start code is a cut of MPEG-2 as well: it is read as AV1 only where
// it begins as a chain of OBUs, else as before (the hold of MPEG-2 ended at a PES without a sequence header, and the
// sound was late by the pictures before it again).
static int parameterSetsFirst(const StreamType type, const int av1, const uint8_t* p, const uint8_t* end)
{
    if (av1 == 2 || (av1 == 1 && (type == StreamType::PRIVATE_DATA || lowOverheadStart(p, end))))
        return av1SequenceFirst(p, end, av1 == 2, true);
    if (type == StreamType::VIDEO_H265 || type == StreamType::VIDEO_H266)
        return hevcSetsFirst(p, end, type == StreamType::VIDEO_H266);
    return type == StreamType::VIDEO_H264 ? h264SpsFirst(p, end) : mpeg2SequenceFirst(p, end);
}

// Whether the track is AV1 for skipsLeadingPes: 2 a track with the registration descriptor "AV01", 1 one of stream type
// 0x06 without any descriptor (which some muxers write AV1 as, in the low overhead format) whose PES carry a video
// stream ID, 0 neither. Such a track can be sound as well (the AC-3 of #48 is written so), with a private stream ID:
// its PES are not searched for a sequence header. A file of PES alone has no stream types: there a video PES whose data
// begins with no start code is bare as well (getTrackList), under the stream type of MPEG-2 video.
// Not in the clips of a playlist: no disc carries AV1, and the clips time it by the rules of a sound track
// (keptInPart).
int TSDemuxer::av1Lead(const int pid) const
{
    const auto info = m_pmt.pidList.find(pid);
    if (info == m_pmt.pidList.end() || !m_clipParts.empty())
        return 0;
    if (info->second.m_streamType == StreamType::PRIVATE_DATA && info->second.m_av1Registration)
        return 2;
    return info->second.m_bare && m_leadVideoId[pid] ? 1 : 0;
}

std::vector<uint8_t> TSDemuxer::pesStart(const uint8_t* pkt, const int pid, const uint8_t* payload, const size_t limit,
                                         bool* complete) const
{
    *complete = true;
    // a PES header longer than its packet (damaged) leaves nothing of the packet: an empty start
    const uint8_t* const packetEnd = pkt + TS_FRAME_SIZE;
    std::vector<uint8_t> out(payload < packetEnd ? payload : packetEnd, packetEnd);
    // only a packet of the block being read (not one held back and given back later)
    if (m_blockEnd == nullptr || pkt < m_blockStart || packetEnd > m_blockEnd)
        return out;
    const int step = m_m2tsMode ? 192 : TS_FRAME_SIZE + m_tail;
    const uint8_t* p = pkt + step;
    for (; p + TS_FRAME_SIZE <= m_blockEnd && out.size() < limit; p += step)
    {
        const auto ts = reinterpret_cast<const TSPacket*>(p);
        if (p[0] != 0x47 || ts->getPID() != pid)
            continue;
        const uint8_t* const data = p + ts->getHeaderSize();
        if (ts->payloadStart && ts->getHeaderSize() + 3 <= TS_FRAME_SIZE && data[0] == 0 && data[1] == 0 &&
            data[2] == 1)
            return out;  // the next PES: this one is whole
        if (!ts->dataExists || ts->getHeaderSize() >= TS_FRAME_SIZE)
            continue;
        out.insert(out.end(), p + ts->getHeaderSize(), p + TS_FRAME_SIZE);
    }
    // the block ended before the PES did (not the limit): what the rest holds is not known yet
    *complete = out.size() >= limit;
    return out;
}

// The payload of the PES held for the PID from byte `from` of its held packets (its first packet holds the PES header)
static std::vector<uint8_t> heldPes(const std::vector<uint8_t>& held, const size_t from, const int pid)
{
    std::vector<uint8_t> out;
    for (size_t i = from; i + TS_FRAME_SIZE <= held.size(); i += TS_FRAME_SIZE)
    {
        const uint8_t* p = held.data() + i;
        const auto ts = reinterpret_cast<const TSPacket*>(p);
        if (p[0] != 0x47 || ts->getPID() != pid || !ts->dataExists || ts->getHeaderSize() >= TS_FRAME_SIZE)
            continue;
        const uint8_t* payload = p + ts->getHeaderSize();
        // the next PES (a PES without a time held after it): this one is whole, as pesStart takes it
        if (i > from && ts->payloadStart && ts->getHeaderSize() + 3 <= TS_FRAME_SIZE && payload[0] == 0 &&
            payload[1] == 0 && payload[2] == 1)
            break;
        if (i == from && ts->payloadStart)
        {
            const auto pes = reinterpret_cast<const PESPacket*>(payload);
            if (TS_FRAME_SIZE - ts->getHeaderSize() < 9)
                continue;
            payload += pes->getHeaderLength();
        }
        if (payload < p + TS_FRAME_SIZE)
            out.insert(out.end(), payload, p + TS_FRAME_SIZE);
    }
    return out;
}

TSDemuxer::LeadPes TSDemuxer::skipsLeadingPes(const int pid, const StreamType type, const uint8_t* payload,
                                              const uint8_t* end, const uint8_t* pkt)
{
    // A recording of H.264 that begins before its first parameter sets: its pictures up to there cannot be decoded,
    // having no picture parameter set, and the reader passed them on with times of its own. Of coded fields these came
    // out of step with the PES times, which the delay of the sound is measured against (getTrackDelay): the sound of
    // a broadcast recording that began 27 fields before its first parameter sets came 80 ms late. They are left out,
    // from the first file of the source only: the next part of a split recording goes on with the parameter sets of
    // the part before, and its first pictures can be decoded. A stream whose parameter sets do not come within the
    // first LEAD_VIDEO_PES_MAX PES, or not before the first picture of a PES, is read whole, as before.
    // ** THE PARAMETER SETS ARE LOOKED FOR IN THE WHOLE START OF THE PES. ** Only its first packet was read: x264 puts
    // an SEI of its settings (about 700 bytes) in front of the first parameter sets, so they come in the PES's third
    // or fourth packet, the first group of pictures was taken for pictures without them and left out, and the film
    // began 2 s late, at its second group (also the sound that goes with it). The packets of the PES in the block
    // read are looked through, 16 KB at most, up to its first picture: parameter sets after a picture belong to a
    // later access unit of the PES, and the pictures before them cannot be decoded. A PES that goes on past the end
    // of the block, with no answer in its part in the block, is held and decided where the next PES begins, from its
    // packets held (resolveLeadPes).
    // ** AND SO DOES ONE OF AV1 (#57). ** A cut of AV1 begins with the temporal units left of a group of pictures,
    // which cannot be decoded without the sequence header and key frame before them. In the low overhead format,
    // without temporal delimiters, the reader could not even tell them apart before the first sequence header: they
    // went into one unit with the key frame, flagged as a key frame, and a decoder dropped that unit whole, so the cut
    // lost its first group of pictures (2 s), and a cut that held one key frame gave no picture at all, at exit 0. The
    // PES before the first one that opens with a sequence header are left out, and the video starts with it.
    // ** AND SO DOES ONE OF HEVC OR VVC. ** A cut of either begins with the pictures left of a group, before its first
    // parameter sets. They were muxed: those of HEVC joined into one PES ahead of the first key picture, whose decoding
    // time then went back before it, those of VVC each as a picture; the picture of one HEVC cut stood 0.38 s early
    // against its sound. The PES before the first one with a VPS or SPS before its first picture are left
    // out, as for H.264, and the video starts with it, in step with the sound. (The readers leave such pictures out
    // too, for a stream without PES, HEVCStreamReader::passPictureLeftOut.)
    const int av1 = av1Lead(pid);
    if ((type == StreamType::VIDEO_H264 || type == StreamType::VIDEO_MPEG2 || type == StreamType::VIDEO_MPEG1 ||
         type == StreamType::VIDEO_H265 || type == StreamType::VIDEO_H266 || av1 != 0) &&
        m_holdLeadVideo)
    {
        bool complete = true;
        const std::vector<uint8_t> start = pkt != nullptr ? pesStart(pkt, pid, payload, 16384, &complete)
                                                          : std::vector<uint8_t>(payload < end ? payload : end, end);
        const int first = parameterSetsFirst(type, av1, start.data(), start.data() + start.size());
        // a PES not decided (it runs past the block) is held also where it reaches the count: decided where the next
        // PES begins (resolveLeadPes), which gives the held ones back if it holds no parameter sets either
        if (first != 1 && (++m_leadPes[pid] <= LEAD_VIDEO_PES_MAX || (first == -1 && !complete)))
        {
            if (m_leadPes[pid] > LEAD_VIDEO_PES_MAX + 1)
                m_leadPes[pid] = LEAD_VIDEO_PES_MAX + 1;
            if (first == -1 && !complete)
            {
                m_leadUndecided[pid] = true;
                m_leadUndecidedAt[pid] = m_leadHeld[pid].size();  // where this PES's packets begin when held
            }
            return LeadPes::Hold;
        }
        m_leadPes[pid] = LEAD_PES_DONE;
        return first == 1 ? LeadPes::Keep : LeadPes::GiveBack;
    }
    // ** AND SO DOES ONE OF MPEG-2 THAT BEGINS INSIDE A GROUP OF PICTURES. ** A cut recording begins with the pictures
    // left of a group, which cannot be decoded without the sequence header and I picture before them. The reader leaves
    // out what comes before the first sequence header (MPEG2StreamReader::skipNal), but the video still started at the
    // time of the first PES, one of those left out: the first I picture was shown that much early, and the sound was
    // late by as much (0.36 s on a DVB recording that began 0.44 s before its first sequence header, in every output).
    // The PES before the first one with a sequence header are left out here as well, so the video starts with the
    // pictures the reader keeps; from the first file only, as for H.264 (above, with it).
    const auto at = [&](const std::initializer_list<uint8_t> bytes)
    {
        if (end - payload < static_cast<int64_t>(bytes.size()))
            return false;
        return std::equal(bytes.begin(), bytes.end(), payload);
    };
    bool known = true;
    bool frameStart = false;
    switch (type)
    {
    case StreamType::AUDIO_AC3:
    case StreamType::AUDIO_EAC3:
    case StreamType::AUDIO_EAC3_SECONDARY:
        frameStart = at({0x0B, 0x77});
        break;
    case StreamType::AUDIO_DTS:
    case StreamType::AUDIO_DTS_HD:
    case StreamType::AUDIO_DTS_HD_MA:
        frameStart = at({0x7F, 0xFE, 0x80, 0x01});
        break;
    case StreamType::AUDIO_DTS_HD_SECONDARY:
        frameStart = at({0x7F, 0xFE, 0x80, 0x01}) || at({0x64, 0x58, 0x20, 0x25});
        break;
    case StreamType::AUDIO_MPEG1:
    case StreamType::AUDIO_MPEG2:
        frameStart = end - payload >= 2 && payload[0] == 0xFF && (payload[1] & 0xE0) == 0xE0;
        break;
    case StreamType::AUDIO_AAC:
        frameStart = end - payload >= 2 && payload[0] == 0xFF && (payload[1] & 0xF0) == 0xF0;
        break;
    default:
        known = false;
    }
    if (beginsPictures(payload, end))
        known = false;
    // a PES whose payload does not reach into this packet is taken as it is
    if (known && !frameStart && end - payload >= 4 && ++m_leadPes[pid] <= LEAD_PES_MAX)
        return LeadPes::Hold;
    m_leadPes[pid] = LEAD_PES_DONE;
    // only a PES that begins with a frame drops the PES held before it; any other end of the search gives them back
    return frameStart ? LeadPes::Keep : LeadPes::GiveBack;
}

int64_t TSDemuxer::videoReference(const int32_t pid, const bool first) const
{
    const auto stream = m_pmt.pidList.find(pid);
    if (stream != m_pmt.pidList.end() && stream->second.m_programNumber >= 0)
    {
        const int program = stream->second.m_programNumber;
        const auto& times = first ? m_firstSeenVideoPtsOfProgram : m_firstVideoPtsOfProgram;
        if (const auto own = times.find(program); own != times.end())
            return own->second;
        // ** A PROGRAM WITHOUT VIDEO IS NOT MEASURED AGAINST THE VIDEO OF ANOTHER ONE. ** A multiplex holds programs
        // of sound alone beside its television programs (a radio service, a sound feed), each on a clock of its own.
        // Such a program has no picture, and its sound was measured against the first video of the file, that of
        // another program: a sound track was listed with a delay of eleven hours. Its tracks are
        // measured against the earliest of their own program, so they keep their places against each other. Only
        // where the file has video of another program: a file of sound alone is as before.
        const int64_t ofFile = first ? m_firstSeenVideoPTS : m_firstVideoPTS;
        const auto own = m_firstPtsTime.find(pid);
        bool programHasVideo = false;
        for (const auto& [otherPid, info] : m_pmt.pidList)
            programHasVideo |= info.m_programNumber == program && isVideoPID(info.m_streamType);
        // the same start as the sound of a file without video (fileStartReference): its sound tracks, a lone
        // leftover PES left aside
        if (ofFile != -1 && !programHasVideo && own != m_firstPtsTime.end())
            return fileStartReference(pid);
        // ** NOR A PROGRAM WHOSE VIDEO HAS NOT COME YET. ** In a multiplex whose programs run on clocks hours apart,
        // the video of a program can come later in the file than that of another one. Its sound was then measured
        // against the first video of the file, that of another program, and placed hours away from its picture. Its
        // start is not known until a picture of its own program is read.
        if (programHasVideo)
            return -1;
    }
    return first ? m_firstSeenVideoPTS : m_firstVideoPTS;
}

int64_t TSDemuxer::programVideoPesRead(const int32_t pid) const
{
    const auto stream = m_pmt.pidList.find(pid);
    if (stream == m_pmt.pidList.end() || stream->second.m_programNumber < 0)
        return m_videoPesRead;
    // a program the map gives no video (a radio service) is measured against its own sound, as the listing measures
    // it (videoReference), once the file's video is read
    bool programHasVideo = false;
    for (const auto& [otherPid, info] : m_pmt.pidList)
        programHasVideo |= info.m_programNumber == stream->second.m_programNumber && isVideoPID(info.m_streamType);
    if (!programHasVideo)
        return m_videoPesRead;
    int64_t read = 0;
    for (const auto& [videoPid, pes] : m_videoPesOfPid)
        if (const auto info = m_pmt.pidList.find(videoPid);
            info != m_pmt.pidList.end() && info->second.m_programNumber == stream->second.m_programNumber)
            read += pes;
    return read;
}

int TSDemuxer::programVideoPid(const int32_t pid) const
{
    const auto stream = m_pmt.pidList.find(pid);
    if (stream == m_pmt.pidList.end() || stream->second.m_programNumber < 0)
        return m_firstVideoPid;
    const auto first = m_pmt.pidList.find(m_firstVideoPid);
    if (first != m_pmt.pidList.end() && first->second.m_programNumber == stream->second.m_programNumber)
        return m_firstVideoPid;
    // the first one read of its program (pictureOf), not one that depends on it on a lower PID
    if (const auto own = m_programVideoPid.find(stream->second.m_programNumber); own != m_programVideoPid.end())
        return own->second;
    for (const auto& [videoPid, pes] : m_videoPesOfPid)
        if (const auto info = m_pmt.pidList.find(videoPid);
            pes > 0 && info != m_pmt.pidList.end() && info->second.m_programNumber == stream->second.m_programNumber)
            return videoPid;
    return -1;
}

int64_t TSDemuxer::startFix(const int32_t pid) const
{
    const auto opus = m_opusStart.find(pid);
    const auto first = m_firstPtsTime.find(pid);
    // only where the track starts at the PES the fix was reckoned from (a leftover PES before the start moves it)
    return opus != m_opusStart.end() && first != m_firstPtsTime.end() && first->second == opus->second.pts
               ? opus->second.fix
               : 0;
}

bool TSDemuxer::getTrackStart(const int32_t pid, const bool fromFirstPes, int64_t& ticks) const
{
    const auto first = m_firstPtsTime.find(pid);
    const int64_t reference = videoReference(pid, fromFirstPes);
    if (first == m_firstPtsTime.end() || reference == -1)
        return false;
    // A PTS has 33 bits and wraps after about 26.5 hours: a stream that starts just after the wrap and a video that
    // starts just before it are a moment apart, not a day
    static constexpr int64_t CLOCK_WRAP = 1LL << 33;
    ticks = (first->second + startFix(pid) - reference) % CLOCK_WRAP;
    if (ticks >= CLOCK_WRAP / 2)
        ticks -= CLOCK_WRAP;
    else if (ticks < -CLOCK_WRAP / 2)
        ticks += CLOCK_WRAP;
    return true;
}

// ** ONE START FOR A PROGRAM WITHOUT A VIDEO TYPE OF ITS OWN. ** The tracks of a program that has no stream of a video
// type (a file of sound alone, a radio service, AV1 under stream type 0x06) are placed against one time, the same for
// every track of the program:
// - the start of its AV1 picture where it has one ("AV01", or stream type 0x06 without a descriptor whose PES carry a
//   video stream ID), as a picture is the start of a program with video: the sound of an AV1 film keeps its delay;
// - else the earliest start of its sound tracks that has more than one PES: a lone leftover PES of another track, a
//   run of one, is no start, and a real track that stands alone is one (tracks at 0, 12 and 14 s keep their places);
// - a program whose tracks no rule takes for sound (stream type 0x06 without a descriptor): the earliest start of all
//   its tracks, as before.
// -1 where the track has no PES yet.
int64_t TSDemuxer::fileStartReference(const int32_t pid) const
{
    const auto own = m_firstPtsTime.find(pid);
    if (own == m_firstPtsTime.end())
        return -1;
    static constexpr int64_t CLOCK_WRAP = 1LL << 33;
    const auto stream = m_pmt.pidList.find(pid);
    const int program = stream != m_pmt.pidList.end() ? stream->second.m_programNumber : -1;
    const auto apart = [&](const int64_t a, const int64_t b)  // a - b across a wrap
    {
        int64_t d = (a - b) % CLOCK_WRAP;
        if (d >= CLOCK_WRAP / 2)
            d -= CLOCK_WRAP;
        else if (d < -CLOCK_WRAP / 2)
            d += CLOCK_WRAP;
        return d;
    };
    // the earliest start, against this track's, of the tracks of the program that pass the test; INT64_MAX: none
    const auto earliest = [&](const auto& test)
    {
        int64_t best = INT64_MAX;
        for (const auto& [otherPid, info] : m_pmt.pidList)
        {
            const auto other = m_firstPtsTime.find(otherPid);
            if (other == m_firstPtsTime.end() || (program >= 0 && info.m_programNumber != program) ||
                !test(otherPid, info))
                continue;
            best = (std::min)(best, apart(other->second, own->second));
        }
        return best;
    };
    int64_t chosen = earliest(
        [&](const int p, const PMTStreamInfo& info)
        {
            return info.m_streamType == StreamType::PRIVATE_DATA &&
                   (info.m_av1Registration || (info.m_bare && m_pesVideoId[p]));
        });
    if (chosen == INT64_MAX)
        chosen = earliest([&](const int p, const PMTStreamInfo& info)
                          { return isSoundTrack(info) && m_pesWithTime[p] >= 2; });
    if (chosen == INT64_MAX)
        chosen = earliest([&](const int, const PMTStreamInfo& info) { return isSoundTrack(info); });
    if (chosen == INT64_MAX)
        chosen = earliest([&](const int, const PMTStreamInfo&) { return true; });
    if (chosen == INT64_MAX)
        chosen = 0;
    return ((own->second + chosen) % CLOCK_WRAP + CLOCK_WRAP) % CLOCK_WRAP;
}

// sound as the runs of the first PES take it (a type of sound, or 0x06 with a descriptor of its codec), Opus, and a
// private stream of a file of PES alone whose first bytes are those of AC-3 or DTS (m_pesSound)
bool TSDemuxer::isSoundTrack(const PMTStreamInfo& info)
{
    return isAudioStreamType(info.m_streamType) || info.m_soundDescriptor != 0 || info.m_opusRegistration ||
           info.m_pesSound;
}

bool TSDemuxer::trackTimes(const int32_t pid, int64_t& first, int64_t& last) const
{
    const auto start = m_firstPtsTime.find(pid);
    const auto end = m_lastPesPts.find(pid);
    if (start == m_firstPtsTime.end() || end == m_lastPesPts.end())
        return false;
    static constexpr int64_t CLOCK_WRAP = 1LL << 33;
    first = ((start->second + startFix(pid)) % CLOCK_WRAP + CLOCK_WRAP) % CLOCK_WRAP;
    last = (end->second % CLOCK_WRAP + CLOCK_WRAP) % CLOCK_WRAP;
    return true;
}

bool TSDemuxer::getTrackStartInFile(const int32_t pid, int64_t& ticks, bool* farOff) const
{
    if (farOff)
        *farOff = false;
    const auto first = m_firstPtsTime.find(pid);
    const int64_t reference = fileStartReference(pid);
    if (first == m_firstPtsTime.end() || reference == -1)
        return false;
    static constexpr int64_t CLOCK_WRAP = 1LL << 33;
    ticks = (first->second + startFix(pid) - reference) % CLOCK_WRAP;
    if (ticks >= CLOCK_WRAP / 2)
        ticks -= CLOCK_WRAP;
    else if (ticks < -CLOCK_WRAP / 2)
        ticks += CLOCK_WRAP;
    // A start more than 10 s before that of its program is not taken: only a track left out of the program's start
    // lies there, a lone leftover PES. Nor is one an hour or more after it. Such a track stays at the start, in the
    // listing and the mux alike, and the mux says so. A track that starts some seconds after the others (a language
    // that comes in late) keeps its place.
    // ** AND THE TIME LEFT OUT AT THE START OF AN AV1 PICTURE. ** Where the program is timed against its AV1 picture,
    // the picture starts at its first sequence header (skipsLeadingPes, #57): the sound of a cut inside a long group of
    // pictures came ahead of it by more than 10 s, was taken for a leftover and put at the start of the picture, 10 s
    // out of step. The span of the PES left out is allowed for.
    int64_t leftOut = 0;
    const auto stream = m_pmt.pidList.find(pid);
    for (const auto& [otherPid, info] : m_pmt.pidList)
        if (const auto held = m_leadHeldFirstPts.find(otherPid); held != m_leadHeldFirstPts.end() &&
                                                                 stream != m_pmt.pidList.end() &&
                                                                 info.m_programNumber == stream->second.m_programNumber)
            if (const auto kept = m_firstPtsTime.find(otherPid); kept != m_firstPtsTime.end())
            {
                int64_t span = (kept->second - held->second) % CLOCK_WRAP;
                if (span < 0)
                    span += CLOCK_WRAP;
                if (span < CLOCK_WRAP / 2)
                    leftOut = (std::max)(leftOut, span);
            }
    if (ticks < -10 * 90000 - leftOut || ticks >= 3600LL * 90000)
    {
        if (farOff)
            *farOff = true;
        ticks = 0;
    }
    return true;
}

void TSDemuxer::completeProgramMap()
{
    if (m_curFileNum >= m_joinFiles.size())
        return;
    TSDemuxer probe(m_readManager, "");
    probe.m_holdLeadVideo = false;
    probe.openFile(m_joinFiles[m_curFileNum]);
    std::map<int32_t, TrackInfo> tracks;
    probe.getTrackList(tracks);
    for (const auto& [pid, info] : probe.m_pmt.pidList) m_pmt.pidList.try_emplace(pid, info);
}

void TSDemuxer::adoptPesTracks()
{
    TSDemuxer probe(m_readManager, "");
    probe.openFile(m_streamName);
    std::map<int32_t, TrackInfo> tracks;
    probe.getTrackList(tracks);
    if (!probe.m_tracksFromPes)
        return;
    for (const auto& [pid, info] : probe.m_pmt.pidList) m_pmt.pidList.try_emplace(pid, info);
    m_tracksFromPes = true;
}

bool TSDemuxer::isJoinOfFiles() const { return m_joinFiles.size() > 1 && m_mplsInfo.empty() && m_clipParts.empty(); }

// ** AN EMPTY FILE IN A JOIN WAS COUNTED AS A FILE READ. ** The reader steps over an empty file of a join and gives
// the next file with the same mark, so the demuxer, counting marks, took the empty file for the one being read: the
// warning of a cut file named the empty one, and the file after it was looked up in the empty one, so a recording
// split into files lost the clock of its subtitles at that joint. The file of a join read from index from on: the
// first one that is not empty, as the reader takes it; from itself where none follows.
// ** A PIPE IS NO EMPTY FILE, AND IS NOT READ AHEAD. ** A pipe or a device (a FIFO, /dev/stdin; on Windows a named
// pipe) has the size 0 by its status, to open it waits for a writer or takes a connection of a named pipe, and what is
// read from it is gone for the reader: a join that began with one was taken to begin with an empty file, or waited for
// ever at its first joint, and a named pipe as a later file of a join lost its data to a look at its size. Such a file
// of a join is read by the reader only: it is not opened to see whether it is empty, nor read ahead for the time of its
// first picture at the joint before it. On Windows by its name: a named pipe, \\host\pipe\name on any host (also as
// \\?\UNC\host\pipe\ or through \\?\GLOBALROOT\Device\NamedPipe\ or \Mup\), and a device of the device namespace with
// no path after it (\\.\COM1, \\.\PhysicalDrive0), whose reading can wait as well; a file under a device there (a drive
// \\.\D:\, a volume \\?\Volume{...}\ or \\?\HarddiskVolume3\, a shadow copy under GLOBALROOT) is a file. Elsewhere a
// FIFO, a socket and a character device; a block device, or anything else that is not a regular file, is not opened to
// see whether it is empty (notRegular), and is read ahead as a file. Rarer names of a pipe or a device on Windows (the
// NT names under ?? or DosDevices, a path through a Mup redirector, a device of GLOBALROOT with no path after it) are
// not told apart, and count as files.
#ifdef _WIN32
// of kernel32 (windows.h does not go with the headers of this file)
extern "C"
    __declspec(dllimport) unsigned long __stdcall GetFullPathNameW(const wchar_t*, unsigned long, wchar_t*, wchar_t**);
extern "C" __declspec(dllimport) unsigned long __stdcall QueryDosDeviceW(const wchar_t*, wchar_t*, unsigned long);
#endif

bool TSDemuxer::isStreamFile(const std::string& name, bool* const notRegular)
{
#ifdef _WIN32
    const auto slash = [](const std::string& s, const size_t i)
    { return i < s.size() && (s[i] == '\\' || s[i] == '/'); };
    const auto lower = [](std::string s)
    {
        for (char& c : s) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        for (char& c : s) c = c == '/' ? '\\' : c;
        return s;
    };
    // \\host\pipe\...
    const auto namedPipe = [&](const std::string& s)
    {
        if (!slash(s, 0) || !slash(s, 1))
            return false;
        const size_t host = s.find_first_of("\\/", 2);
        return host != std::string::npos && host > 2 && slash(s, host + 5) && lower(s.substr(host + 1, 4)) == "pipe";
    };
    bool stream = namedPipe(name);
    // ** A DOS DEVICE BY ITS NAME IS A DEVICE. ** CON or CONIN$ on a meta line read the console and waited for ever
    // (4.0.0 too). Which names are DOS devices is for the running Windows to say: Windows 11 opens D:\x\CON and
    // CON.ts as files, Windows 7 opens the console for both. It is asked for the full name, which it gives as \\.\CON
    // for a DOS device (CONIN$ and CONOUT$ not on Windows 7: see below); nothing is opened to ask. A name under a \\?\
    // or \\.\ head is taken as written, below.
    const auto dosDevice = [](const std::string& s)
    {
        const std::vector<wchar_t> wide = toWide(s);
        const unsigned long needed = GetFullPathNameW(wide.data(), 0, nullptr, nullptr);
        if (needed < 5)
            return false;
        std::vector<wchar_t> full(needed);
        const unsigned long len = GetFullPathNameW(wide.data(), needed, full.data(), nullptr);
        return len >= 4 && len < needed && full[0] == L'\\' && full[1] == L'\\' && full[2] == L'.' && full[3] == L'\\';
    };
    const bool deviceHead =
        name.size() >= 4 && slash(name, 0) && slash(name, 1) && (name[2] == '.' || name[2] == '?') && slash(name, 3);
    // CONIN$ and CONOUT$ as the whole name are the console on every Windows, though Windows 7 does not give them the
    // device form; with anything added (a dot, a colon, a folder) Windows 7 opens a file, and so they are not matched
    const std::string whole = lower(name);
    if (!stream && !deviceHead && (dosDevice(name) || whole == "conin$" || whole == "conout$"))
        stream = true;
    if (!stream && name.size() > 4 && slash(name, 0) && slash(name, 1) && (name[2] == '.' || name[2] == '?') &&
        slash(name, 3))
    {
        const std::string rest = lower(name.substr(4));
        static const std::string mup = "globalroot\\device\\mup\\";
        const size_t sep = rest.find('\\');
        if (rest.rfind("unc\\", 0) == 0)
            stream = namedPipe("\\\\" + name.substr(8));
        else if (rest.rfind(mup, 0) == 0)
            stream = namedPipe("\\\\" + name.substr(4 + mup.size()));
        else if (rest.rfind("globalroot\\", 0) == 0)
            stream = rest.rfind("globalroot\\device\\namedpipe\\", 0) == 0;
        else
        {
            // ** THE ROOT OF A DRIVE OR A VOLUME IN THE DEVICE SPACE IS NO DEVICE. ** \\.\R:\ or \\?\Volume{...}\ (a
            // Blu-ray folder at the root of a drive or of a volume) has no path after its device name, and was
            // refused as a pipe or a device. A drive (X:) and a volume (Volume{...}) are files, their roots too, and
            // the drive or volume itself (\\.\D:, read as a disc image) is not opened to see whether it is empty, as a
            // block device elsewhere (notRegular)
            const std::string head = rest.substr(0, sep);
            const bool drive = head.size() == 2 && head[0] >= 'a' && head[0] <= 'z' && head[1] == ':';
            const bool volume = head.size() > 8 && head.rfind("volume{", 0) == 0 && head.back() == '}';
            if (drive || volume)
            {
                if (notRegular)
                    *notRegular = sep == std::string::npos;
                return false;
            }
            // ** A DEVICE THAT IS NOT THERE IS NO DEVICE. ** \\.\Console or \\.\COM10\, with no such device, were
            // refused as a pipe or a device, where 4.0.0 said that it does not exist. The name is looked up in the
            // device space (nothing is opened), and one with nothing there is left to the open, which says so. A DOS
            // device (CON, CONIN$ ...) is a device as it stands.
            const bool dos = dosDevice(head);
            std::vector<wchar_t> target(32768);
            if (!dos && QueryDosDeviceW(toWide(name.substr(4, sep)).data(), target.data(), 32768) == 0)
            {
                if (notRegular)
                    *notRegular = false;
                return false;
            }
            // ** A ROOT THAT IS A FOLDER IS A FOLDER. ** The root of a volume by its device name (\\?\HarddiskVolume3\,
            // \\.\CdRom0\) was refused as a device, where 4.0.0 opened it as a folder. A root that the system reports
            // as a folder is one; a DOS device or a port (CON, NUL, COM1 ...) is not asked (to ask opens it). A drive
            // with no disc in it (not ready) is left to the open too, which says that it cannot be opened, as 4.0.0.
            if (sep != std::string::npos && sep + 1 == rest.size() && !dos && head.rfind("com", 0) != 0 &&
                head.rfind("lpt", 0) != 0)
            {
                std::error_code ec;
                if (std::filesystem::is_directory(std::filesystem::path(toWide(name).data()), ec) ||
                    (ec.category() == std::system_category() && ec.value() == 21))
                {
                    if (notRegular)
                        *notRegular = true;
                    return false;
                }
            }
            stream = sep == std::string::npos || sep + 1 == rest.size();  // a device with no path after it
        }
    }
    if (notRegular)
        *notRegular = stream;
    return stream;
#else
    struct stat status
    {
    };
    const bool found = stat(nameAlias::resolve(name).c_str(), &status) == 0;
    if (notRegular)
        *notRegular = found && !S_ISREG(status.st_mode);
    return found && (S_ISFIFO(status.st_mode) || S_ISSOCK(status.st_mode) || S_ISCHR(status.st_mode));
#endif
}

size_t TSDemuxer::nextJoinFile(const size_t from) const
{
    if (!isJoinOfFiles())
        return from;
    for (size_t i = from; i < m_joinFiles.size(); ++i)
    {
        if (!isEmptyJoinFile(unquoteStr(m_joinFiles[i])))
            return i;
    }
    return from;
}

bool TSDemuxer::isEmptyJoinFile(const std::string& name)
{
    // empty where it opens as the reader opens it and has no bytes: a file that cannot be opened ends the join in the
    // reader; a pipe or a device is read (isStreamFile)
    if (bool notRegular = false; isStreamFile(name, &notRegular) || notRegular)
        return false;
    File file;
    int64_t size = 0;
    return file.open(name.c_str(), File::ofRead) && file.size(&size) && size == 0;
}

int TSDemuxer::fieldOfPes(uint8_t* p, uint8_t* end, bool& intra, bool& pocType2)
{
    intra = false;
    pocType2 = false;
    // the NAL units of the start of the PES, up to its first slice: an SPS and a PPS are noted for it
    uint8_t* nal = NALUnit::findNextNAL(p, end);
    while (nal < end)
    {
        uint8_t* const next = NALUnit::findNALWithStartCode(nal, end, true);
        const int type = *nal & 0x1f;
        if (type == 7)
        {
            auto sps = std::make_shared<SPSUnit>();
            sps->decodeBuffer(nal, next);
            if (sps->deserialize() == 0)
                m_fieldSps[sps->seq_parameter_set_id] = sps;
        }
        else if (type == 8 || type == 1 || type == 5)
        {
            uint8_t rbsp[64]{};
            const int len = NALUnit::decodeNAL(nal + 1, (std::min)(next, nal + 48), rbsp, sizeof rbsp);
            if (len <= 0)
                return -1;
            if (type == 8)
            {
                try
                {
                    BitStreamReader reader{};
                    reader.setBuffer(rbsp, rbsp + len);
                    const unsigned ppsId = NALUnit::extractUEGolombCode(reader);
                    const unsigned spsId = NALUnit::extractUEGolombCode(reader);
                    if (ppsId < 256 && spsId < 32)
                        m_fieldPps[ppsId] = spsId;
                }
                catch (BitStreamException&)
                {
                }
            }
            else
            {
                SliceUnit::FieldHeader head;
                const auto spsOf = [this](const unsigned ppsId) -> const SPSUnit*
                {
                    const auto pps = m_fieldPps.find(ppsId);
                    if (pps == m_fieldPps.end())
                        return nullptr;
                    const auto sps = m_fieldSps.find(pps->second);
                    return sps == m_fieldSps.end() ? nullptr : sps->second.get();
                };
                if (!SliceUnit::readFieldHeader(rbsp, rbsp + len, spsOf, head))
                    return -1;
                if (const SPSUnit* sps = spsOf(head.ppsId); sps != nullptr)
                    pocType2 = sps->pic_order_cnt_type == 2;
                try
                {
                    BitStreamReader reader{};
                    reader.setBuffer(rbsp, rbsp + len);
                    NALUnit::extractUEGolombCode(reader);  // first_mb_in_slice
                    const unsigned sliceType = NALUnit::extractUEGolombCode(reader) % 5;
                    intra = sliceType == 2 || sliceType == 4;  // I or SI
                }
                catch (BitStreamException&)
                {
                }
                return head.field ? 1 + (head.bottom ? 1 : 0) : 0;
            }
        }
        nal = NALUnit::findNextNAL(next, end);
    }
    return -1;
}

int TSDemuxer::declaredReorder(uint8_t* p, uint8_t* end, const bool hevc, bool* framesOnly)
{
    uint8_t* nal = NALUnit::findNextNAL(p, end);
    while (nal < end)
    {
        uint8_t* const next = NALUnit::findNALWithStartCode(nal, end, true);
        if (!hevc && (*nal & 0x1f) == 7)
        {
            SPSUnit sps;
            sps.decodeBuffer(nal, next);
            if (sps.deserialize() == 0)
            {
                if (framesOnly != nullptr)
                    *framesOnly = sps.frame_mbs_only_flag != 0;
                return sps.num_reorder_frames;
            }
        }
        else if (hevc && ((*nal >> 1) & 0x3f) == 33)
        {
            HevcSpsUnit sps;
            sps.decodeBuffer(nal, next);
            if (sps.deserialize() == 0)
                return sps.max_num_reorder_pics;
        }
        nal = NALUnit::findNextNAL(next, end);
    }
    return -1;
}

void TSDemuxer::noteReorder(ShownStep& shown, const uint8_t* pkt, const int pid, const uint8_t* payload,
                            const StreamType type) const
{
    if (shown.count == 0)
        shown.hevc = type == StreamType::VIDEO_H265;
    if (shown.decodeTimes || shown.reorder != -1 || shown.count >= 64 ||
        (type != StreamType::VIDEO_H264 && type != StreamType::VIDEO_H265))
        return;
    bool complete = true;
    std::vector<uint8_t> start = pesStart(pkt, pid, payload, 16384, &complete);
    bool framesOnly = false;
    shown.reorder =
        declaredReorder(start.data(), start.data() + start.size(), type == StreamType::VIDEO_H265, &framesOnly);
    shown.avcFrames = type == StreamType::VIDEO_H264 && framesOnly;
}

// After a hit of a search, so many bytes are read one by one before the next search: where the byte looked for comes
// close together, a search for each costs more than reading on.
static constexpr ptrdiff_t READ_ON = 16;

// The last byte of the next start code (00 00 01) that ends at from or later, or end where there is none. The two bytes
// before from are in the data.
static const uint8_t* startCodeEnd(const uint8_t* from, const uint8_t* const end)
{
    while (from < end)
    {
        from = static_cast<const uint8_t*>(memchr(from, 1, static_cast<size_t>(end - from)));
        if (from == nullptr)
            return end;
        for (const uint8_t* const stop = end - from > READ_ON ? from + READ_ON : end; from < stop; ++from)
            if (*from == 1 && from[-1] == 0 && from[-2] == 0)
                return from;
    }
    return end;
}

// the four bytes before p, as the walks below keep them; all four have to be in the data
static uint32_t lastFour(const uint8_t* const p)
{
    return static_cast<uint32_t>(p[-4]) << 24 | static_cast<uint32_t>(p[-3]) << 16 | static_cast<uint32_t>(p[-2]) << 8 |
           p[-1];
}

void TSDemuxer::CountedVideo::beginPes(const StreamType videoType, PESPacket* pes)
{
    type = videoType;
    pesAt = bytesRead;
    ofPes = Picture();
    ofPes.timed = (pes->flagsLo & 0x80) == 0x80;
    ofPes.hasDts = (pes->flagsLo & 0xc0) == 0xc0;
    if (ofPes.timed)
        ofPes.shown = ofPes.decoded = pes->getPts();
    if (ofPes.hasDts)
        ofPes.decoded = pes->getDts();
}

void TSDemuxer::CountedVideo::read(const uint8_t* p, const uint8_t* const end)
{
    static constexpr size_t MOST_HEADER = 256;
    // Outside a header nothing is kept of the bytes up to the next start code, so they are passed over at once. The
    // first three bytes of a piece are read one by one: a start code can end in the data read before or in the first
    // two bytes, and the walk acts on the byte after it; and the search and lastFour read up to three bytes before p,
    // which have to lie in this piece.
    const uint8_t* const whole = end - p > 3 ? p + 3 : end;
    for (; p < end; ++p)
    {
        if (!inHeader && p >= whole)
        {
            const uint8_t* const one = startCodeEnd(p - 1, end);
            const uint8_t* const code = one < end ? one + 1 : end;
            if (code > p)
            {
                bytesRead += code - p;
                window = lastFour(code);
                p = code;
                if (p == end)
                    break;
            }
        }
        ++bytesRead;
        window = window << 8 | *p;
        if (inHeader)
            header.push_back(*p);
        if (window >> 8 == 1)
        {
            if (inHeader)
            {
                header.resize(header.size() - (std::min)(header.size(), size_t{4}));
                endHeader();
            }
            startHeader(*p);
        }
        else if (inHeader && header.size() >= MOST_HEADER)
            endHeader();
    }
}

// What the file ends in
void TSDemuxer::CountedVideo::endFile()
{
    if (inHeader)
        endHeader();
    if (open)
        note(current, true);
    open = false;
}

void TSDemuxer::CountedVideo::startHeader(const uint8_t code)
{
    const bool vc1 = type == StreamType::VIDEO_VC1;
    if (open && code != 0xb5)
    {
        open = false;
        note(current, true);
    }
    inHeader = vc1 ? code == 0x0d || code == 0x0f : code == 0 || code == 0xb3 || code == 0xb5;
    header.assign(1, code);
    if (code != (vc1 ? 0x0d : 0))
        return;
    current = Picture();
    if (bytesRead - 4 >= pesAt)
    {
        current = ofPes;
        ofPes = Picture();
    }
}

// the higher one of two times, -1 for none
int64_t TSDemuxer::ClockRun::higher(const int64_t a, const int64_t b)
{
    return a == -1 || (b != -1 && clockDelta(b, a) > 0) ? b : a;
}

void TSDemuxer::ClockRun::note(const int64_t time)
{
    if (last == -1)
    {
        last = time;
        return;
    }
    const int64_t fromLast = clockDelta(time, last);
    if (fromLast >= -BACK && fromLast <= AHEAD)
        count = (std::min)(count + 1, MOVED);
    else
    {
        const int64_t fromAway = awayCount > 0 ? std::abs(clockDelta(time, away)) : INT64_MAX;
        awayCount = fromAway < std::abs(fromLast) && fromAway < APART ? awayCount + 1 : 1;
        away = time;
        if (awayCount < MOVED)
            return;
        count = MOVED;
        if (fromLast < 0 && highest != -1)
        {
            before = higher(before, highest);
            highest = -1;
        }
    }
    awayCount = 0;
    last = time;
    if (count == MOVED)
        highest = higher(highest, last);
}

// Whether the clock went back, and did not come as far again as it was before that
bool TSDemuxer::ClockRun::wentBack() const
{
    const bool moved = awayCount > MOVED / 2;
    const int64_t most = moved ? higher(before, highest) : before;
    const int64_t now = moved ? away : highest;
    return most != -1 && now != -1 && clockDelta(now, most) < 0;
}

// A header of the video is read: of its sequence, or the type, field, temporal reference and duration of a picture
void TSDemuxer::CountedVideo::endHeader()
{
    inHeader = false;
    if (header.empty())
        return;
    const uint8_t code = header[0];
    if (type == StreamType::VIDEO_VC1)
    {
        if (code == 0x0f)
        {
            if (header.size() < 2 || header[1] >> 6 != static_cast<int>(Vc1Profile::ADVANCED))
                return;
            const auto sequence = std::make_shared<Vc1SequenceHeader>();
            sequence->unescapeBuffer(header.data() + 1, static_cast<int64_t>(header.size() - 1));
            if (sequence->readSequence() == 0)
            {
                sequenceVc1 = sequence;
                ownTime = sequence->getFPS() > 0.0 ? 90000.0 / sequence->getFPS() : 0.0;
            }
            return;
        }
        Vc1FrameHeader frame;
        const bool readable = sequenceVc1 != nullptr && header.size() > 1 &&
                              frame.readFrame(*sequenceVc1, header.data() + 1, header.data() + header.size()) == 0;
        if (readable)
        {
            current.isB = frame.picType == Vc1PicType::B_TYPE || frame.picType == Vc1PicType::BI_TYPE;
            if (!sequenceVc1->interlace || sequenceVc1->psf != 0)
                current.halves = 2 * (frame.rptfrm + 1);
            else if (frame.rff != 0)
                current.halves = 3;
        }
        note(current, readable);
        return;
    }
    if (code == 0xb3 && header.size() > 4)
    {
        const int rate = header[4] & 15;
        ownTime = rate >= 1 && rate <= 8 ? 90000.0 / mpegFpsTable[rate] : 0.0;
    }
    else if (code == 0xb5 && header.size() > 2 && header[1] >> 4 == 1)
        progressiveMpeg2 = (header[2] & 8) != 0;
    else if (code == 0xb5 && header.size() > 4 && header[1] >> 4 == 8 && open)
    {
        const int structure = header[3] & 3;
        current.field = structure == 1 || structure == 2 ? structure : 0;
        // (3:2: a field longer; in a progressive sequence the frame twice or three times)
        if ((header[4] & 2) != 0 && current.field == 0)
            current.halves = !progressiveMpeg2 ? 3 : (header[4] & 0x80) != 0 ? 6 : 4;
        open = false;
        note(current, true);
    }
    // (types 0 and 4 are no pictures to the reader)
    else if (code == 0 && header.size() > 2 && (header[2] >> 3 & 3) != 0)
    {
        current.ref = header[1] << 2 | header[2] >> 6;
        current.isB = (header[2] >> 3 & 7) == 3;
        open = true;
    }
}

void TSDemuxer::CountedVideo::note(Picture picture, const bool headerRead)
{
    if (picture.timed)
    {
        // (on one period of the clock)
        const int64_t pts = picture.shown;
        const int64_t lead = clockDelta(pts, picture.decoded);
        picture.shown = lastTimed.known ? lastTimed.shown + clockDelta(pts, lastTimed.shown) : pts;
        picture.decoded = picture.shown - lead;
    }
    if (!headerRead)
    {
        // (a B picture is shown before one read before it)
        if (!picture.timed)
            return;
        picture.isB = anchor.timed && picture.shown < anchor.shown;
    }
    picture.known = true;
    // (a time no picture can have, as a damaged one: before its own decoding, a B picture before that of the I or P
    // picture read before it)
    if (picture.timed && (picture.shown < picture.decoded ||
                          (picture.isB && anchor.timed && anchor.hasDts && picture.shown < anchor.decoded)))
        picture.timed = false;
    if (fieldOpen && picture.field != 0 && picture.field != last.field && picture.ref == last.ref)
    {
        fieldOpen = false;
        if (first.size() == 1)
            first[0].pair = true;
        return;
    }
    fieldOpen = picture.field != 0;
    last = picture;
    if (picture.timed)
        lastTimed = picture;
    if (first.size() < FIRST)
        first.push_back(picture);
    if (picture.isB)
    {
        anyB = true;
        if (picture.timed)
        {
            place = Place{picture, Picture(), anchorHalves, 0, 0};
            placeIsAnchor = false;
        }
        else
        {
            place.after += picture.halves;
            if (placeIsAnchor)
                place.ownB += picture.halves;
        }
        return;
    }
    // (the first I or P picture after B pictures the file begins with: those are its place. One without a decoding time
    // after one without a time: B pictures shown before it can be cut off, unless another one was read after it)
    if (picture.timed && (!place.picture.known || (anchor.known && (anchor.timed || picture.hasDts || !anyB))))
    {
        place = Place{picture, anchor, 2, 0, 0};
        placeIsAnchor = true;
        waiting = Picture();
    }
    else
    {
        if (waiting.known)
            place = Place{waiting, Picture(), 2, 0, 0};
        placeIsAnchor = false;
        place.after += picture.halves;
        waiting = picture.timed ? picture : Picture();
    }
    anchor = picture;
    anchorHalves = picture.halves;
}

// The time of a picture without 3:2 flags, by the sequence header; where it gives none, from the first pictures; the
// step where they do not give it either. In a file of a few pictures those between can be missing.
double TSDemuxer::CountedVideo::pictureTime(const int64_t step) const
{
    if (ownTime > 0.0)
        return ownTime;
    static constexpr int64_t LEAST = 1000;  // (60 pictures a second: 1501)
    static constexpr size_t FEW = 8;
    int64_t found = -1;
    if (std::all_of(first.begin(), first.end(), [](const Picture& p) { return p.timed; }))
    {
        std::vector<std::pair<int64_t, int>> times;
        times.reserve(first.size());
        for (const Picture& p : first) times.emplace_back(p.shown, p.halves);
        std::sort(times.begin(), times.end());
        for (size_t k = 1; k < times.size(); ++k)
            if (const int64_t d = (times[k].first - times[k - 1].first) * 2 / times[k - 1].second;
                d >= LEAST && (found < 0 || d < found))
                found = d;
    }
    else
    {
        // (from the first decoding time to the last one, by the pictures between)
        const Picture* from = nullptr;
        int64_t halves = 0;
        int64_t halvesTo = 0;
        int64_t span = 0;
        for (const Picture& p : first)
        {
            if (p.timed && (p.hasDts || p.isB))
            {
                if (from == nullptr)
                    from = &p;
                span = p.decoded - from->decoded;
                halvesTo = halves;
            }
            if (from != nullptr)
                halves += p.halves;
        }
        if (halvesTo > 0 && span * 2 / halvesTo >= LEAST)
            found = span * 2 / halvesTo;
    }
    return static_cast<double>(found < 0 || (first.size() < FEW && step >= LEAST && step < found) ? step : found);
}

// end: where the picture after those of the file is shown, on the clock of the file, by the count of the reader.
// held: how long its last I or P picture is shown, which B pictures at the start of the next file come before.
bool TSDemuxer::CountedVideo::endsAt(const int64_t step, int64_t& end, int64_t& held) const
{
    const double time = pictureTime(step);
    if (!place.picture.known || time <= 0.0)
        return false;
    const auto length = [time](const int halves) { return llround(time * halves / 2); };
    held = length(anchorHalves);
    const Picture& at = place.picture;
    if (at.isB)  // the last I or P picture comes after it, also where B pictures between them are cut off
    {
        end = at.shown + length(at.halves + place.held + place.after);
        return true;
    }
    // An I or P picture comes after the one before it, where the B pictures shown before it can be cut off. Not where
    // pictures were lost between the two, as its decoding time tells: that is when the one before is shown.
    int64_t start = INT64_MAX;
    if (const Picture& before = place.before; before.known)
    {
        // (or, for one shown longer than a picture, when all but the last picture of its time is over)
        const bool late = at.hasDts && (!before.timed ||
                                        at.decoded > before.shown + length(before.halves) - length(2) + length(1) / 2);
        if (late && (anyB || !before.timed))
            start = at.decoded + length(before.halves);
        else if (!late && before.timed)
            start = before.shown + length(before.halves);
    }
    // (by its own time: the B pictures straight after it are shown before it)
    end = start < at.shown ? start + length(at.halves + place.after)
                           : at.shown + length(at.halves + place.after - (start == INT64_MAX ? place.ownB : 0));
    return true;
}

// start: the time on the clock of the file that goes on where the file before ends
bool TSDemuxer::CountedVideo::beginsAt(const CountedVideo& fileBefore, const int64_t step, const int64_t held,
                                       int64_t& start) const
{
    const double time = pictureTime(step);
    const auto length = [time](const int halves) { return llround(time * halves / 2); };
    // (the second field of the last picture of the file before is none)
    size_t from = 0;
    if (first.size() > 1 && fileBefore.fieldOpen && first[0].field != 0 && first[0].field != fileBefore.last.field &&
        first[0].ref == fileBefore.last.ref && !first[0].pair)
        from = 1;
    // (a second field alone, its first field cut off, is counted as a whole picture: it begins half a one earlier)
    const bool alone =
        from == 0 && first.size() > 1 && first[0].field != 0 && !first[0].pair && first[1].field != first[0].field;
    const auto shownAt = [&](const size_t at) { return first[at].shown - (at == 0 && alone ? length(1) : 0); };
    // the first I or P picture with a time: it, or the B pictures shown before it, come after all pictures read before
    size_t k = from;
    int halves = 0;
    int lastHeld = 0;  // the last I or P picture read before: shown after the B pictures that follow it
    size_t firstB = first.size();
    int64_t beforeB = 0;
    for (; k < first.size() && (first[k].isB || !first[k].timed); ++k)
    {
        if (firstB == first.size() && first[k].timed)
        {
            firstB = k;
            beforeB = length(halves - lastHeld) - (lastHeld == 0 ? held : 0);
        }
        if (!first[k].isB)
            lastHeld = first[k].halves;
        halves += first[k].halves;
    }
    size_t b = k + 1;
    int behind = 0;
    for (; b < first.size() && first[b].isB && !(first[b].timed && first[b].shown < first[k].shown); ++b)
        behind += first[b].halves;
    // (a few pictures, whose end can cut off B pictures shown before that one: by a B picture with a time)
    if (firstB != first.size() && b >= first.size())
    {
        start = shownAt(firstB) - beforeB;
        return true;
    }
    if (k >= first.size())
        return false;
    // (or by its decoding time, which is when the I or P picture before it is shown)
    if (b >= first.size() && lastHeld != 0 && anyB && first[k].hasDts && first[k].decoded < first[k].shown)
    {
        start = first[k].decoded - length(halves - lastHeld);
        return true;
    }
    // (and so where its time shown lies far behind that, more than those of all others in the file do: it is damaged)
    if (first[k].hasDts && (b >= first.size() || !first[b].isB))
    {
        int64_t most = -1;
        for (size_t i = k + 1; i < first.size(); ++i)
            if (first[i].timed && first[i].hasDts && !first[i].isB)
                most = (std::max)(most, first[i].shown - first[i].decoded);
        if (most >= 0 && first[k].shown - first[k].decoded > most + length(2 * 4))
        {
            start = first[k].decoded + (most == 0 ? 0 : lastHeld != 0 ? length(lastHeld) : held) - length(halves);
            return true;
        }
    }
    start = (b < first.size() && first[b].isB ? first[b].shown : shownAt(k)) - length(behind + halves);
    return true;
}

// The decoding time of the first picture of a video stream of a file, from the PES headers; -1 where it is not found.
void TSDemuxer::ShownStep::noteTime(const int64_t pts, const int64_t dts, const bool hasDts, const int64_t lost)
{
    const bool lostHere = count > 0 && lost != packetsLost;
    lostSinceDts = lostSinceDts || lostHere;
    lostAmongShown = lostAmongShown || lostHere;
    packetsLost = lost;
    if (count == 0)
    {
        firstNoDts = !hasDts;
        firstOnlyDts = hasDts;
    }
    if (hasDts && firstNoDts && decodes.size() < DECODES)
        decodes.emplace_back(count, dts);
    ++count;
    if (hasDts && !firstNoDts)
    {
        if (firstDts == -1)
        {
            firstDts = dts;
            firstDtsAt = count - 1;
        }
        else if (dtsRise == -1 && dts > firstDts && count - 1 > firstDtsAt)
        {
            dtsRise = (dts - firstDts) / (count - 1 - firstDtsAt);
            if (lostSinceDts)
            {
                acrossTime = dts - firstDts;
                acrossSteps = count - 1 - firstDtsAt;
            }
        }
        else if (acrossTime > 0 && !lostSinceDts && dts > lastDts)
        {
            // (a shorter one that does not go into it is that of a stream whose times step unevenly: no picture was
            // lost, or it cannot be told)
            const int64_t rise = (std::max)((dts - lastDts) / (count - 1 - lastDtsAt), int64_t{1});
            const int64_t pictures = (acrossTime + rise / 2) / rise;
            if (const int64_t off = acrossTime - pictures * rise;
                pictures > acrossSteps && off <= rise / 8 && -off <= rise / 8)
            {
                dtsRise = rise;
                riseAnew = true;
            }
            acrossTime = 0;
        }
        lostSinceDts = false;
        lastDts = dts;
        lastDtsAt = count - 1;
    }
    if (firstOnlyDts && shownOfDecoded.size() < 64)
    {
        shownOfDecoded.push_back(shownOfDecoded.empty() ? pts : shownOfDecoded[0] + clockDelta(pts, shownOfDecoded[0]));
        decodedAfterLoss.push_back(lostAmongShown ? clockDelta(dts, firstDts) : -1);
    }
    // (one that carries a decoding time in its first PES only has them in its first picture only)
    decodeTimes = decodeTimes || (hasDts && count > 1);
    if (!decodeTimes)
    {
        if (tail.size() == TAIL)
            tail.erase(tail.begin());
        // (on one period of the clock, as the times below: the first PES can be read in the period before the rest)
        tail.push_back(tail.empty() ? pts : tail.back() + clockDelta(pts, tail.back()));
    }
    if (decodeTimes || times.size() >= 64)
        return;
    // ** ON ONE PERIOD OF THE CLOCK. ** Where the clock wraps among the first PES of a file, the first PES can be
    // read in the period before the others (fullPts takes its first time as it comes). The times are noted against
    // the first one, as the clock counts them.
    const int64_t shown = times.empty() ? pts : times[0] + clockDelta(pts, times[0]);
    for (const int64_t t : times)
    {
        const int64_t d = t > shown ? t - shown : shown - t;
        if (d > 0 && d < 2 * 90000 && (step <= 0 || d < step))
            step = d;
    }
    times.push_back(shown);
}

int64_t TSDemuxer::ShownStep::decodeStep() const
{
    int64_t least = 0;
    for (size_t i = 1; i < decodes.size(); ++i)
    {
        const int64_t span = decodes[i].first - decodes[i - 1].first;
        const int64_t d = decodes[i].second - decodes[i - 1].second;
        if (span > 0 && d > 0 && d < 2 * 90000 * span && (least <= 0 || d / span < least))
            least = d / span;
    }
    return least;
}

// the step as a fraction (ticks, steps): where the times step evenly but for their rounding to the clock (1501 and
// 1502 ticks at 59.94 pictures a second), the span of them over its steps; else the step found
std::pair<int64_t, int64_t> TSDemuxer::ShownStep::fineStep() const
{
    if (step <= 0 || times.size() < 2)
        return {step, 1};
    std::vector<int64_t> sorted = times;
    std::sort(sorted.begin(), sorted.end());
    // (from the lowest time on, as far as they run on without a gap: the last PES read can be shown after pictures
    // not read yet)
    size_t run = 1;
    while (run < sorted.size() && sorted[run] - sorted[run - 1] >= step && sorted[run] - sorted[run - 1] <= step + 1)
        ++run;
    if (run < 8)
        return {step, 1};
    return {sorted[run - 1] - sorted.front(), static_cast<int64_t>(run) - 1};
}

std::pair<int64_t, int64_t> TSDemuxer::ShownStep::fineDecodeStep() const
{
    const int64_t least = decodeStep();
    if (least <= 0 || decodes.size() < 2)
        return {least, 1};
    for (size_t i = 1; i < decodes.size(); ++i)
    {
        const int64_t span = decodes[i].first - decodes[i - 1].first;
        const int64_t d = decodes[i].second - decodes[i - 1].second;
        if (span <= 0 || d < least * span || d > (least + 1) * span)
            return {least, 1};
    }
    return {decodes.back().second - decodes.front().second, decodes.back().first - decodes.front().first};
}

int64_t TSDemuxer::ShownStep::stepsOf(const int64_t n, const std::pair<int64_t, int64_t>& fine)
{
    return (n * fine.first + fine.second / 2) / fine.second;
}

int64_t TSDemuxer::ShownStep::lastDecode() const
{
    if (decodeTimes || step <= 0 || tail.empty())
        return -1;
    // where the stream says how many pictures it reorders by, it is the time shown that many places before the last
    // one: where the steps differ, the least step after each time below put it up to a step early
    if (reorder > 0 && tail.size() > static_cast<size_t>(reorder))
    {
        std::vector<int64_t> sorted = tail;
        std::sort(sorted.begin(), sorted.end());
        return sorted[sorted.size() - 1 - static_cast<size_t>(reorder)];
    }
    const auto fine = fineStep();
    int64_t least = INT64_MAX;
    for (size_t k = 0; k < tail.size(); ++k)
        least = (std::min)(least, tail[tail.size() - 1 - k] + stepsOf(static_cast<int64_t>(k), fine));
    return least;
}

// a time on the 33 bit clock, 0 to the wrap
static int64_t clockTime(const int64_t t)
{
    static constexpr int64_t CLOCK_WRAP = 1LL << 33;
    return (t % CLOCK_WRAP + CLOCK_WRAP) % CLOCK_WRAP;
}

// ** ON THE CLOCK, AND NOT FROM TIMES NOT READ YET. ** The first decoding time of a file without them is its first time
// shown less its lead. The start is taken on the 33 bit clock, as the decoding time of the stream would carry it, also
// where that picture is shown before the lead (a file whose clock starts at 0, or wraps right at its start); below 0 is
// "not known". The times of the file are taken only where there are some: at its first PES there are none yet.
int64_t TSDemuxer::ShownStep::countedDecode() const
{
    if (decodeTimes || (countedFine.first <= 0 && (step <= 0 || times.empty())))
        return countedFields == 0 && countedStart >= 0 ? countedStart : -1;
    int64_t start = countedStart;
    if (start < 0)
    {
        if (firstOnlyDts)
            start = firstDtsAt == 0 ? clockTime(firstDts) : -1;
        else if (!times.empty())
            start = clockTime(times[0] - lead());
    }
    if (start < 0)
        return -1;
    const auto fine = countedFine.first > 0 ? countedFine : fineStep();
    // (a field the step the SPS gives, where the step of the PES is a whole number of them)
    if (countedSeenField && tickFits(countedTick, fine))
        return start + stepsOf(countedFields, countedTick) + countedShift;
    return start + stepsOf(fieldPes || countedFieldStep ? countedFields : countedFields / 2, fine) + countedShift;
}

void TSDemuxer::readFieldCount(FieldCount& count, const bool whole)
{
    const int type = count.head[0] & 0x1f;
    const int size = whole ? (std::max)(count.len - 3, 1) : count.len;
    if (type == 7)
    {
        auto sps = std::make_shared<SPSUnit>();
        sps->decodeBuffer(count.head, count.head + size);
        if (sps->deserialize() == 0)
            m_fieldSps[sps->seq_parameter_set_id] = sps;
        return;
    }
    uint8_t rbsp[64]{};
    const int len = NALUnit::decodeNAL(count.head + 1, count.head + (std::min)(size, 48), rbsp, sizeof rbsp);
    if (len <= 0)
        return;
    if (type == 8)
    {
        try
        {
            BitStreamReader reader{};
            reader.setBuffer(rbsp, rbsp + len);
            const unsigned ppsId = NALUnit::extractUEGolombCode(reader);
            const unsigned spsId = NALUnit::extractUEGolombCode(reader);
            if (ppsId < 256 && spsId < 32)
                m_fieldPps[ppsId] = spsId;
        }
        catch (BitStreamException&)
        {
        }
        return;
    }
    const auto spsOf = [this](const unsigned ppsId) -> const SPSUnit*
    {
        const auto pps = m_fieldPps.find(ppsId);
        if (pps == m_fieldPps.end())
            return nullptr;
        const auto sps = m_fieldSps.find(pps->second);
        return sps == m_fieldSps.end() ? nullptr : sps->second.get();
    };
    SliceUnit::FieldHeader head;
    const bool read = SliceUnit::readFieldHeader(rbsp, rbsp + len, spsOf, head);
    if (head.firstMb != 0 || head.plane != 0)
        return;
    if (read)
    {
        count.lastFields = head.field ? 1 : 2;
        if (head.field)
            ++count.fieldPictures;
        if (const SPSUnit* sps = spsOf(head.ppsId);
            sps != nullptr && sps->timing_info_present_flag && sps->num_units_in_tick > 0 && sps->time_scale > 0)
            count.tick = {90000LL * sps->num_units_in_tick, static_cast<int64_t>(sps->time_scale)};
        if (const SPSUnit* sps = spsOf(head.ppsId); sps != nullptr)
            count.reorder = sps->num_reorder_frames;
    }
    count.fields += count.lastFields;
}

void TSDemuxer::countFields(FieldCount& count, const uint8_t* p, const uint8_t* const end)
{
    // In the state Idle (after the head that is kept of a slice or a parameter set, and anywhere in a unit of another
    // kind) nothing is kept of the bytes up to the next start code, so they are passed over at once. The first three
    // bytes of a piece are read one by one, for the reasons given in CountedVideo::read.
    const uint8_t* const whole = end - p > 3 ? p + 3 : end;
    for (; p < end; ++p)
    {
        if (count.state == FieldCount::State::Idle && p >= whole)
        {
            const uint8_t* const one = startCodeEnd(p, end);
            if (one > p)
            {
                count.window = lastFour(one);
                p = one;
                if (p == end)
                    break;
            }
        }
        const uint8_t b = *p;
        if (count.state == FieldCount::State::Head)
        {
            count.head[count.len++] = b;
            const int type = count.head[0] & 0x1f;
            if (count.len == ((type == 1 || type == 2 || type == 5) ? 25 : static_cast<int>(sizeof count.head)))
            {
                readFieldCount(count, false);
                count.state = FieldCount::State::Idle;
            }
        }
        else if (count.state == FieldCount::State::Type)
        {
            const int type = b & 0x1f;
            count.head[0] = b;
            count.len = 1;
            count.state = type == 1 || type == 2 || type == 5 || type == 7 || type == 8 ? FieldCount::State::Head
                                                                                        : FieldCount::State::Idle;
        }
        count.window = count.window << 8 | b;
        if ((count.window & 0xffffff) == 1)
        {
            if (count.state == FieldCount::State::Head)
                readFieldCount(count, true);
            count.state = FieldCount::State::Type;
        }
    }
}

bool TSDemuxer::ShownStep::tickFits(const std::pair<int64_t, int64_t>& tick, const std::pair<int64_t, int64_t>& fine)
{
    if (tick.first <= 0 || fine.first <= 0)
        return false;
    const double k = static_cast<double>(fine.first) * static_cast<double>(tick.second) /
                     (static_cast<double>(fine.second) * static_cast<double>(tick.first));
    const double whole = std::round(k);
    return whole >= 1 && whole <= 4 && std::abs(k - whole) < 0.05;
}

int64_t TSDemuxer::ShownStep::fieldLead() const
{
    if (!fieldSeen || countedTick.first <= 0 || fieldTimes.size() < 8)
        return -1;
    // (as countedDecode: the tick of the SPS only where the step of the PES is a whole number of them)
    if (const auto fine = fineStep(); fine.first > 0 && !tickFits(countedTick, fine))
        return -1;
    int64_t most = 0;
    for (const auto& [pts, fields] : fieldTimes)
        most = (std::max)(most, stepsOf(fields - fieldTimes[0].second, countedTick) - (pts - fieldTimes[0].first));
    if (const int depth = reorder > 0 ? reorder : fieldReorder; depth > 0)
        most = (std::max)(most, stepsOf(2 * static_cast<int64_t>(depth), countedTick));
    return (std::min)(most, int64_t{10 * 90000});
}

int64_t TSDemuxer::ShownStep::extraLead() const
{
    if ((!hevc && !avcFrames) || !decodeTimes || !firstOnlyDts || reorder < 0 || dtsRise <= 0 ||
        shownOfDecoded.size() < 2)
        return 0;
    // in whole pictures: the lead of its decoding times, and the least one its times and its stream need
    // (on one period of the clock: a first picture shown at 0 has its decoding time below the wrap)
    const int64_t own = clockDelta(shownOfDecoded[0], firstDts);
    const int64_t pictures = (own + dtsRise / 2) / dtsRise;
    // ** NOT FROM FEWER PICTURES THAN THAT LEAD. ** A short file (2 PES of an HEVC stream cut at a CRA picture, its
    // other leading pictures in the next file) holds only some of the pictures shown before its first one, and gives
    // no least lead. The pictures within the lead of its first picture are seen first.
    if (static_cast<int64_t>(shownOfDecoded.size()) <= pictures)
        return 0;
    int64_t least = reorder;
    for (size_t n = 1; n < shownOfDecoded.size(); ++n)
    {
        const int64_t d = shownOfDecoded[n] - shownOfDecoded[0];
        const int64_t shownAt = d >= 0 ? (d + dtsRise / 2) / dtsRise : -((-d + dtsRise / 2) / dtsRise);
        // (H.264: times that do not step by whole pictures, as with pulldown, are taken as before)
        if (const int64_t off = d - shownAt * dtsRise; !hevc && (off > dtsRise / 8 || -off > dtsRise / 8))
            return 0;
        const int64_t place =
            decodedAfterLoss[n] >= 0 ? (decodedAfterLoss[n] + dtsRise / 2) / dtsRise : static_cast<int64_t>(n);
        least = (std::max)(least, place - shownAt);
    }
    if (pictures <= least || own <= 0)
        return 0;
    return (std::min)(own * (pictures - least) / pictures, int64_t{10 * 90000});
}

int64_t TSDemuxer::ShownStep::lead() const
{
    if (decodeTimes)
    {
        // the first PES carried none: its time against the first decoding time those after it put it at
        const int64_t d = decodeStep();
        if (!firstNoDts || d <= 0 || times.empty())
            return 0;
        const auto fine = fineDecodeStep();
        int64_t start = INT64_MAX;
        for (const auto& [n, dts] : decodes) start = (std::min)(start, dts - stepsOf(n, fine));
        return (std::min)((std::max)(times[0] - start, int64_t{0}), int64_t{10 * 90000});
    }
    if (step <= 0 || times.empty() || firstOnlyDts)
        return 0;
    const auto fine = fineStep();
    int64_t most = 0;
    for (size_t n = 1; n < times.size(); ++n)
        most = (std::max)(most, stepsOf(static_cast<int64_t>(n), fine) - (times[n] - times[0]));
    if (reorder > 0)
        most = (std::max)(most, stepsOf(reorder, fine));
    return (std::min)(most, int64_t{10 * 90000});
}

int64_t TSDemuxer::fileVideoStart(const std::string& fileName, const int videoPid, ShownStep* counted, int64_t* shown,
                                  const bool ofProgram, int* kind, std::map<int, int64_t>* firstTimes,
                                  CountedVideo* pictures, int64_t* extra) const
{
    static constexpr int64_t READ_LIMIT = 256LL * 1024 * 1024;
    TSDemuxer probe(m_readManager, "");
    // ** AS THE JOIN READS IT. ** The next file of a join is read on from the file before, its first pictures too
    // (skipsLeadingPes holds those of the first file only). The probe held them back as for a file of its own and gave
    // the first picture with parameter sets as the start: the next file was taken for one on another clock, and its
    // sound was placed against that later start, up to 0.8 s early at each joint of a split broadcast recording.
    probe.m_holdLeadVideo = false;
    // and from its first whole picture, as the join takes it (m_joinFieldFirst)
    probe.m_laterJoinProbe = true;
    probe.m_joinFieldFirst = m_joinFieldFirst;
    probe.m_joinOpenField = m_joinOpenField;
    probe.m_joinFieldRuleShared = m_joinFieldRuleShared;
    probe.m_fieldSps = m_fieldSps;
    probe.m_fieldPps = m_fieldPps;
    probe.openFile(fileName);
    std::map<int32_t, TrackInfo> tracks;
    probe.getTrackList(tracks);
    if (tracks.find(videoPid) == tracks.end() || probe.getFileBlockSize() == 0)
        return -1;
    DemuxedData demuxedData;
    const PIDSet none;
    int64_t discardedSize = 0;
    // (a video without decoding times is read on until its lead is known, ShownStep)
    probe.m_noteVideoOfPid = true;
    if (const auto here = m_joinVideoOfPid.find(videoPid); pictures != nullptr && here != m_joinVideoOfPid.end())
        probe.m_joinVideoOfPid[videoPid].pictures = here->second.pictures.nextFile();
    if (extra != nullptr)
        *extra = 0;
    const auto lead = [&probe, videoPid, extra]
    {
        const auto own = probe.m_joinVideoOfPid.find(videoPid);
        if (own == probe.m_joinVideoOfPid.end())
            return int64_t{0};
        const int64_t more = own->second.shown.extraLead();
        if (extra != nullptr)
            *extra = more;
        return own->second.shown.lead() - more;
    };
    const auto decided = [&probe, videoPid]
    {
        const auto own = probe.m_joinVideoOfPid.find(videoPid);
        return own == probe.m_joinVideoOfPid.end() || (own->second.shown.settled() && own->second.shown.extraKnown());
    };
    const auto take = [&probe, videoPid, counted]
    {
        const auto own = probe.m_joinVideoOfPid.find(videoPid);
        if (counted != nullptr && own != probe.m_joinVideoOfPid.end() && !own->second.shown.decodeTimes &&
            own->second.shown.step > 0 && !own->second.shown.times.empty())
        {
            // (from its first PES, as the lead is counted; of one whose first PES carries a DTS, that one)
            // (on the 33 bit clock: below 0 is "not known", countedDecode)
            if (!own->second.shown.firstOnlyDts)
                counted->countedStart = clockTime(own->second.shown.times[0] - own->second.shown.lead());
            if (const int64_t lead = own->second.shown.fieldLead(); lead >= 0 && !own->second.shown.firstOnlyDts)
                counted->countedStart = clockTime(own->second.shown.fieldTimes[0].first - lead);
            counted->countedFine = own->second.shown.fineStep();
            counted->countedFieldStep = own->second.shown.fieldPes;
        }
    };
    // its first time shown: read on until it is known as the join takes it (the lowest time of the first 32 PES of
    // the track, m_firstVideoPTS), the start found before being kept
    const auto firstShown = [&]
    {
        if (shown == nullptr)
            return;
        static constexpr int START_PICTURES = 32;  // as where m_firstVideoPTS is taken
        for (int64_t read = 0; read < READ_LIMIT; read += probe.getFileBlockSize())
        {
            const auto pes = probe.m_videoPesOfPid.find(videoPid);
            if (pes != probe.m_videoPesOfPid.end() && pes->second >= START_PICTURES)
                break;
            if (probe.simpleDemuxBlock(demuxedData, none, discardedSize) == BufferedReader::DATA_EOF)
                break;
        }
        *shown = probe.m_firstVideoPTS;
        if (firstTimes != nullptr)
            *firstTimes = probe.m_firstPtsTime;
        if (const auto stream = probe.m_pmt.pidList.find(videoPid);
            ofProgram && stream != probe.m_pmt.pidList.end() && stream->second.m_programNumber >= 0)
        {
            const auto own = probe.m_firstVideoPtsOfProgram.find(stream->second.m_programNumber);
            if (own != probe.m_firstVideoPtsOfProgram.end())
                *shown = own->second;
        }
    };
    if (shown != nullptr)
        *shown = -1;
    const auto takeIdr = [&probe, videoPid, kind]
    {
        if (kind != nullptr)
        {
            const auto first = probe.m_fileStartKind.find(videoPid);
            *kind = first != probe.m_fileStartKind.end() ? first->second : JOIN_ON;
        }
    };
    // (and whether its first time shown was looked for in fewer pictures than firstShown reads, JOIN_FEW)
    const auto takeFew = [&probe, videoPid, kind, shown, pictures]
    {
        static constexpr int START_PICTURES = 32;  // as firstShown
        const auto pes = probe.m_videoPesOfPid.find(videoPid);
        if (kind != nullptr && shown != nullptr && (pes == probe.m_videoPesOfPid.end() || pes->second < START_PICTURES))
            *kind |= JOIN_FEW;
        static constexpr int SHORT_PICTURES = 8;
        if (kind != nullptr && shown != nullptr && (pes == probe.m_videoPesOfPid.end() || pes->second < SHORT_PICTURES))
            *kind |= JOIN_SHORT;
        const auto own = probe.m_joinVideoOfPid.find(videoPid);
        if (pictures != nullptr && own != probe.m_joinVideoOfPid.end())
        {
            *pictures = own->second.pictures;
            pictures->endFile();
        }
    };
    for (int64_t read = 0; read < READ_LIMIT; read += probe.getFileBlockSize())
    {
        if (const auto first = probe.m_fileFirstDts.find(videoPid); first != probe.m_fileFirstDts.end() && decided())
        {
            take();
            takeIdr();
            // (on the 33 bit clock: -1 is "not found")
            const int64_t start = clockTime(first->second - lead());
            firstShown();
            takeFew();
            return start;
        }
        if (probe.simpleDemuxBlock(demuxedData, none, discardedSize) == BufferedReader::DATA_EOF)
            break;
    }
    take();
    takeIdr();
    const auto first = probe.m_fileFirstDts.find(videoPid);
    if (first == probe.m_fileFirstDts.end())
        return -1;
    const int64_t start = clockTime(first->second - lead());
    firstShown();
    takeFew();
    return start;
}

// How long the first video stream of a file lasts on the timeline of a join, as the join lays its files (endJoinFile),
// but for the places it corrects by the pictures at a joint: from its first decoding time to its last, and one step
// more; in ns, -1 where it is not found. The whole file is read.
int64_t TSDemuxer::fileVideoLengthNs(const BufferedReaderManager& readManager, const std::string& fileName,
                                     const bool firstFile, const int videoPid)
{
    TSDemuxer probe(readManager, "");
    probe.m_holdLeadVideo = firstFile;  // as the join reads the file (fileVideoStart)
    probe.m_noteVideoOfPid = videoPid >= 0;
    probe.openFile(fileName);
    std::map<int32_t, TrackInfo> tracks;
    probe.getTrackList(tracks);
    if (probe.getFileBlockSize() == 0)
        return -1;
    DemuxedData demuxedData;
    const PIDSet none;
    int64_t discardedSize = 0;
    // each block is read in turn, as fileVideoStart reads them, until the end of the file
    for (int64_t blocks = 0; blocks < INT64_C(1) << 40; ++blocks)
        if (probe.simpleDemuxBlock(demuxedData, none, discardedSize) == BufferedReader::DATA_EOF)
            break;
    // ** OF THE VIDEO OF THE JOB'S OWN PROGRAM. ** In a multiplex, the first video of the file can be of another
    // program, and the step after its first picture was taken between pictures of two programs, on clocks that can
    // be hours apart: the subtitle files joined beside such a join came at the wrong places. The job's video track
    // is measured where the file has video of more than one program.
    if (const auto own = probe.m_joinVideoOfPid.find(videoPid);
        videoPid >= 0 && probe.m_firstVideoPtsOfProgram.size() > 1 && own != probe.m_joinVideoOfPid.end() &&
        own->second.fileDts.first != -1 && own->second.shown.stepOr(own->second.step, own->second.stepShown) > 0)
        return (own->second.fileDts.second - own->second.fileDts.first +
                own->second.shown.stepOr(own->second.step, own->second.stepShown)) *
               100000 / 9;
    const int64_t gap = probe.m_videoShownStep.stepOr(probe.m_videoDtsGap, probe.m_videoDtsGapShown);
    if (probe.m_videoSpanDts.first == -1 || gap <= 0)
        return -1;
    const int64_t ticks = probe.m_videoSpanDts.second - probe.m_videoSpanDts.first + gap;
    return ticks * 100000 / 9;
}

int64_t TSDemuxer::fileFirstPictureLeadNs(const BufferedReaderManager& readManager, const std::string& fileName,
                                          const bool firstFile, const int videoPid)
{
    static constexpr int64_t READ_LIMIT = 64LL * 1024 * 1024;
    int64_t shown = -1;    // the first picture of the file read alone
    int64_t decoded = -1;  // the first decoding time of its video as the join reads it
    for (int alone = firstFile ? 1 : 0; alone < 2; ++alone)
    {
        TSDemuxer probe(readManager, "");
        probe.m_holdLeadVideo = alone == 1;
        probe.openFile(fileName);
        std::map<int32_t, TrackInfo> tracks;
        probe.getTrackList(tracks);
        if (probe.getFileBlockSize() == 0)
            return -1;
        DemuxedData demuxedData;
        const PIDSet none;
        int64_t discardedSize = 0;
        // ** UNTIL THE START OF ITS OWN VIDEO IS SETTLED. ** The start of the first video track of a multiplex that
        // settled was taken: the own program's first picture with its parameter sets had not come yet, and the lead
        // was taken against the picture of another program on another clock, hours, or before the pictures shown
        // ahead of the own first one had come, 80 ms. The video of the job is read until its own first 32 PES came
        // and none is held.
        const auto pidOf = [&] { return videoPid >= 0 ? videoPid : probe.m_firstVideoPid; };
        const auto ownSettled = [&]
        {
            const auto pes = probe.m_videoPesOfPid.find(pidOf());
            return pes != probe.m_videoPesOfPid.end() && pes->second >= 32 &&
                   probe.m_leadHeld.find(pidOf()) == probe.m_leadHeld.end();
        };
        for (int64_t read = 0; read < READ_LIMIT && !ownSettled(); read += probe.getFileBlockSize())
            if (probe.simpleDemuxBlock(demuxedData, none, discardedSize) == BufferedReader::DATA_EOF)
                break;
        const int pid = pidOf();
        // the decoding time as the join reads the file: a later file read on without holding, the first one as read
        // alone
        if (const auto first = probe.m_fileFirstDts.find(pid);
            (alone == 0 || firstFile) && first != probe.m_fileFirstDts.end())
            decoded = first->second;
        if (alone == 1)
        {
            shown = probe.m_firstVideoPTS;
            // the video of the job's own program, wherever the track has one; not found: none
            const auto stream = probe.m_pmt.pidList.find(pid);
            if (stream != probe.m_pmt.pidList.end() && stream->second.m_programNumber >= 0 &&
                !probe.m_firstVideoPtsOfProgram.empty())
            {
                const auto own = probe.m_firstVideoPtsOfProgram.find(stream->second.m_programNumber);
                shown = own != probe.m_firstVideoPtsOfProgram.end() ? own->second : -1;
            }
        }
    }
    if (shown == -1 || decoded == -1)
        return -1;
    const int64_t lead = clockDelta(shown, decoded);
    return lead >= -10 * 90000 && lead <= 10 * 90000 ? lead * 100000 / 9 : -1;
}

// The video a join of a multiplex is laid by: the first video track read of the program of the video muxed, else of
// the first track muxed of a program; -1 (the first video of the file) where the file has video of one program only.
int TSDemuxer::joinVideoPid() const
{
    if (m_firstVideoPtsOfProgram.size() < 2)
        return -1;
    int program = -1;
    for (const auto& [pid, info] : m_pmt.pidList)
        if (pid >= 0 && pid < 8192 && m_acceptedPidCache[pid] && info.m_programNumber >= 0 &&
            (program == -1 || isVideoPID(info.m_streamType)))
        {
            program = info.m_programNumber;
            if (isVideoPID(info.m_streamType))
                break;
        }
    if (program < 0 || m_firstVideoPtsOfProgram.find(program) == m_firstVideoPtsOfProgram.end())
        return -1;
    if (const auto first = m_pmt.pidList.find(m_firstVideoPid);
        first != m_pmt.pidList.end() && first->second.m_programNumber == program)
        return m_firstVideoPid;
    const auto own = m_programVideoPid.find(program);
    return own != m_programVideoPid.end() ? own->second : -1;
}

// ** A PICTURE THAT BEGINS IN A PACKET SPLIT BETWEEN TWO FILES. ** A recording split at any byte has the packet at the
// joint in two files, and it is read across the joint. A picture that begins in it was not counted at the end of the
// first file, nor seen where the next one is read ahead: that file was laid a picture early, and a sound frame was left
// out. Its pictures are counted with the first file. So are those of a packet of 192 bytes cut in or right behind the
// four bytes in front of it: the next file, read from its fifth byte on, does not show it. data: the rest of the first
// file (carried bytes) and the next one.
void TSDemuxer::countSplitPacket(uint8_t* data, const uint8_t* const end, const int64_t carried)
{
    m_countedAhead = nullptr;
    uint8_t* const pkt = data + (m_m2tsMode && !m_m2tsHdrDiscarded ? 4 : 0);
    if (carried <= 0 || end - pkt < TS_FRAME_SIZE)
        return;
    // (as the packet is looked for below)
    if (findPacket(pkt, end - TS_FRAME_SIZE, m_m2tsMode ? 192 : TS_FRAME_SIZE + m_tail, true) != pkt)
        return;
    const auto tsPacket = reinterpret_cast<TSPacket*>(pkt);
    const int pid = tsPacket->getPID();
    const auto video = m_joinVideoOfPid.find(pid);
    if (video == m_joinVideoOfPid.end() || !isCountedVideo(video->second.pictures.type) || !tsPacket->dataExists ||
        tsPacket->getHeaderSize() >= TS_FRAME_SIZE || m_lastCounter[pid] == tsPacket->counter)
        return;
    uint8_t* payload = pkt + tsPacket->getHeaderSize();
    const uint8_t* const packetEnd = pkt + TS_FRAME_SIZE;
    if (tsPacket->payloadStart)
    {
        if (packetEnd - payload < 19 || payload[0] != 0 || payload[1] != 0 || payload[2] != 1 || payload[3] == 0xBE)
            return;
        const auto pes = reinterpret_cast<PESPacket*>(payload);
        if (pes->getHeaderLength() > packetEnd - payload)
            return;
        video->second.pictures.beginPes(video->second.pictures.type, pes);
        payload += pes->getHeaderLength();
    }
    video->second.pictures.read(payload, packetEnd);
    m_countedAhead = pkt;
}

// A file of a join ends: where the last PES of the sound of each track handed on so far is on the timeline of the join,
// and for the first file where the track begins; and where the video of the next file begins.
//
// The video readers count the pictures they are given, in decode order, so the pictures of the next file follow on
// from the decoding times of this one: the timeline is laid by the decoding times of the video, from the first picture
// shown of the first file. Where the decoding times of the next file run on from those of this one, the two files are
// on one clock, as where a recording was split into files, also in the middle of a group of pictures, where pictures
// shown before the last ones of a file are decoded in the next file: the times of both are then taken as they are.
void TSDemuxer::endJoinFile()
{
    for (auto& [pid, video] : m_joinVideoOfPid)
    {
        if (const int64_t less = video.line.finish(); less > 0 && !video.lineTail.times.empty())
            video.lineTail.times.back() -= less;
        closeHolesBySound(pid, video.line);
    }
    for (auto& [pid, sound] : m_joinSound) sound.pauses.clear();
    if (m_joinVideoPid == -2)
    {
        m_joinVideoPid = joinVideoPid();  // decided by the first file, for the whole join
        m_joinLaidPid = m_joinVideoPid;
    }
    for (auto& [pid, video] : m_joinVideoOfPid) video.pictures.endFile();
    // laid by that video where the file has it, else by the first video of the file, as before
    const auto own = m_joinVideoOfPid.find(m_joinLaidPid);
    const bool byOwn = m_joinLaidPid >= 0 && own != m_joinVideoOfPid.end() && own->second.fileDts.first != -1;
    std::pair<int64_t, int64_t> fileDts = byOwn ? own->second.fileDts : m_joinFileDts;
    const int64_t lastRead = fileDts.second;
    // the step of the first file, as its own times give it, is the step of the join after each later file
    if (m_curFileNum == m_joinFirstFile)
    {
        if (const int64_t first = m_videoShownStep.stepOr(m_videoDtsGap, m_videoDtsGapShown); first > 0)
        {
            m_videoDtsGap = first;
            m_videoDtsGapShown = false;
            m_videoStepOfJoin = true;
        }
        for (auto& [pid, video] : m_joinVideoOfPid)
            if (const int64_t first = video.shown.stepOr(video.step, video.stepShown); first > 0)
            {
                video.step = first;
                video.stepShown = false;
                video.stepOfJoin = true;
            }
    }
    // of a video without decoding times, set back to them (ShownStep::lead); of one whose first PES carry none, its
    // first time (its last is a decoding time)
    const ShownStep& shown = byOwn ? own->second.shown : m_videoShownStep;
    // (a time on the period of the clock of another, within half the clock of it; -1 stays "not known")
    const auto onPeriod = [](const int64_t t, const int64_t near)
    { return t == -1 || near == -1 ? t : near + clockDelta(t, near); };
    const int64_t extra = fileDts.first != -1 ? shown.extraLead() : 0;
    if (extra > 0)
    {
        fileDts.first += extra;
        fileDts.second += extra;
    }
    // Whether the last decoding time taken from the times shown of the last PES cannot be used. They do not tell where
    // a file ends whose clock went back (clockWentBack), and one of them that lies further before the last one than
    // pictures are reordered, as a damaged time can, gives a last decoding time that is too early.
    const auto lastUnusable = [&](const int64_t last, const int64_t lead)
    {
        static constexpr int64_t REORDER = 16;
        const auto timed = m_joinVideoOfPid.find(byOwn ? own->first : m_firstVideoPid);
        if (timed == m_joinVideoOfPid.end())
            return false;
        const ClockRun& clock = timed->second.clock;
        return clock.wentBack() || (clock.awayCount == 0 && clock.last != -1 &&
                                    clockDelta(last, clock.last) < -lead - REORDER * shown.step);
    };
    if (const int64_t lead = shown.lead(); lead > 0 && fileDts.first != -1)
    {
        fileDts.first -= lead;
        if (!shown.decodeTimes)
        {
            const int64_t last = onPeriod(shown.lastDecode(), fileDts.second);
            fileDts.second =
                last != -1 && last <= fileDts.second && !lastUnusable(last, lead) ? last : fileDts.second - lead;
        }
    }
    else if (!shown.decodeTimes && shown.firstOnlyDts && fileDts.first != -1)
    {
        // its first time is a decoding time, its last a time shown
        // ** ON THE PERIOD OF ITS DECODING TIMES. ** Where the clock of such a file wraps at its first picture (a
        // file whose first picture is shown at 0, its first decoding time just below the wrap), the time of its
        // first PES is read in the period before the rest (fullPts). Its last decoding time, taken from the times
        // shown of its last PES, is taken on the period of its decoding times.
        const int64_t lead =
            shown.times.empty() ? 0 : (std::max)(clockDelta(shown.times[0], fileDts.first), int64_t{0});
        if (const int64_t last = onPeriod(shown.lastDecode(), fileDts.second); last != -1 && last <= fileDts.second)
            fileDts.second = lastUnusable(last, lead) ? fileDts.second - lead : last;
    }
    int64_t firstPicture = m_firstVideoPTS;
    // ** CLIPS OF SOUND ALONE. ** A clip of a playlist without a picture is laid by the times the playlist gives it.
    const auto clipTimes = [this](const size_t clip)
    { return clip < m_clipTimes.size() ? m_clipTimes[clip] : std::pair<int64_t, int64_t>{-1, -1}; };
    const std::pair<int64_t, int64_t> ownTimes = clipTimes(m_curFileNum);
    const bool soundAlone = firstPicture == -1 && fileDts.first == -1 && ownTimes.first != -1;
    if (soundAlone)
    {
        firstPicture = ownTimes.first;
        fileDts = {firstPicture, firstPicture + clockDelta(ownTimes.second, firstPicture)};
    }
    int ownProgram = -1;
    if (const auto stream = m_pmt.pidList.find(m_joinLaidPid); byOwn && stream != m_pmt.pidList.end())
        ownProgram = stream->second.m_programNumber;
    if (const auto first = m_firstVideoPtsOfProgram.find(ownProgram);
        ownProgram >= 0 && first != m_firstVideoPtsOfProgram.end())
        firstPicture = first->second;
    // the span of the file by that video (m_prevFileLen)
    m_joinOwnSpan = -1;
    if (const auto last = m_joinLastPtsOfProgram.find(ownProgram);
        ownProgram >= 0 && firstPicture != -1 && last != m_joinLastPtsOfProgram.end())
        m_joinOwnSpan = joinedFileSpan(last->second + (std::max)(own->second.joinStep(), int64_t{0}), firstPicture,
                                       m_joinClockBaseProgram < 0 || m_joinClockBaseProgram == ownProgram);
    const bool known = fileDts.first != -1 && (m_curFileNum > m_joinFirstFile || firstPicture != -1);
    if (known && m_curFileNum == m_joinFirstFile)
        m_joinBase = fileDts.first - firstPicture;
    const auto lined = m_joinVideoOfPid.find(byOwn ? own->first : m_firstVideoPid);
    if (known && m_joinBaseKnown)
        startTrueHdTracks(fileDts.first);
    // ** A FIRST FILE WITHOUT PICTURE OR SOUND DOES NOT LAY THE JOIN. ** Empty files at the start were stepped over,
    // and the first file with data laid the timeline of the join. A first file with data but with neither a picture
    // nor sound handed on (the subtitles of a recording alone) laid nothing, and the join lost its timeline there: a
    // track that begins in a later file was put at the start of that file and not at its own time, as the sound of a
    // recording whose next file has its picture but not yet its sound, 0.76 to 0.86 s late. The next file with data is
    // the first file of the join then (m_joinFirstFile), as an empty one is stepped over.
    bool soundHandedOn = false;
    for (const auto& [pid, sound] : m_joinSound) soundHandedOn = soundHandedOn || sound.lastPts != -1;
    m_joinFirstNext = m_curFileNum == m_joinFirstFile && m_firstVideoPTS == -1 && fileDts.first == -1 && !soundHandedOn;
    if (m_joinFirstNext)
        m_joinVideoPid = -2;  // decided by the next file
    for (auto& [pid, sound] : m_joinSound)
    {
        if (sound.lastPts != -1 && known && m_joinBaseKnown)
        {
            // ** ON THE PERIOD OF THE DECODING TIMES OF THE PICTURE. ** A file whose first picture is shown at 0
            // has its first decoding time below 0 (its lead before it) and its sound just below the wrap of the
            // clock. Its sound is taken on the period of its picture.
            const int64_t onTimeline = m_joinBase - fileDts.first;
            if (sound.origin == -1)
                sound.origin = onPeriod(sound.firstPts, fileDts.first) + onTimeline;
            sound.lastPes = onPeriod(sound.lastPts, fileDts.second) + onTimeline + sound.shift;
        }
        // A file without sound of the track (a pause that lasts the whole file) keeps where the sound before ended:
        // the sound of the next file starts after a gap, with its picture, and not where the sound before ends.
        else if (sound.lastPts != -1 || !known || !m_joinBaseKnown)
            sound.lastPes = -1;
        sound.shift = 0;
        sound.firstPts = sound.lastPts = sound.prevPts = -1;
        sound.onTimeline = INT64_MIN;
    }
    // each file has its own clock: a pause of the sound is looked for in each file on its own (soundPause), unless
    // its sound runs on from this one (soundGapRunsOn)
    m_soundGapBefore.clear();
    m_soundGapBefore.swap(m_soundGap);
    // and a loss of the picture (noteVideoLoss), unless the picture runs on into the next file (below)
    std::map<int, VideoLoss> videoLossBefore;
    videoLossBefore.swap(m_videoLoss);
    m_programPicture.clear();
    m_programVideoPid.clear();
    m_gapVideoPrev = m_gapVideoShown = -1;
    m_videoJumpOn = {-1, -1};
    memset(m_joinDrop, 0, sizeof(m_joinDrop));
    m_joinSkip.clear();
    m_joinSkipTime.clear();
    // the sound of the next file may come before its first picture in the file: that picture is looked up first
    m_joinVideoStart = -1;
    m_joinLaidPid = m_joinVideoPid;
    int64_t nextShown = -1;   // the first time shown of the next file, as its own endJoinFile takes it (firstPicture)
    int nextStart = JOIN_ON;  // the kind of the first picture of the next file (startKind)
    int64_t nextExtra = 0;    // its ShownStep::extraLead
    CountedVideo nextPictures;
    int64_t tailShift = INT64_MIN;  // from the clock of this file to that of the next one, as laid
    // the first time of each PID of the next file (fileVideoStart)
    std::map<int, int64_t> nextFirstTimes;
    const size_t nextFile = nextJoinFile(m_curFileNum + 1);
    if (known && m_joinBaseKnown && !m_joinSound.empty() && nextFile < m_joinFiles.size() &&
        !isStreamFile(unquoteStr(m_joinFiles[nextFile])))
    {
        const std::string next = unquoteStr(m_joinFiles[nextFile]);
        m_joinVideoStart =
            fileVideoStart(next, m_joinVideoPid >= 0 ? m_joinVideoPid : m_firstVideoPid, nullptr, &nextShown,
                           m_joinVideoPid >= 0, &nextStart, &nextFirstTimes, &nextPictures, &nextExtra);
        // a next file without that video track is laid by the first video of the file
        if (m_joinVideoStart == -1 && m_joinVideoPid >= 0 && m_joinVideoPid != m_firstVideoPid)
        {
            m_joinVideoStart = fileVideoStart(next, m_firstVideoPid, nullptr, &nextShown, false, &nextStart,
                                              &nextFirstTimes, &nextPictures, &nextExtra);
            m_joinLaidPid = -1;
        }
        if (m_joinVideoStart == -1)
            m_joinVideoStart = nextShown = clipTimes(nextFile).first;
    }
    const int64_t step = (std::max)(soundAlone          ? 0
                                    : byOwn             ? own->second.joinStep()
                                    : m_videoStepOfJoin ? m_videoDtsGap
                                                        : m_videoShownStep.stepOr(m_videoDtsGap, m_videoDtsGapShown),
                                    int64_t{0});
    // (across a wrap of the clock at the joint, as the later times are compared everywhere at a joint)
    const int64_t runOn = clockDelta(m_joinVideoStart, fileDts.second);
    // ** BY THE DECODING TIMES AS THEY ARE. ** Where a recording was split, the extra lead can be found in one of the
    // two files only (the first picture of the other one has less of a lead): moved by it, the times did not run
    // straight on. The times shown told that the joint was on one clock, but not where pictures were lost near the end
    // of this file: the sound of the next file was then laid late or early by the time lost.
    const auto straightOn = [&](const int64_t run, const int64_t more)
    {
        const int64_t asIs = run + extra - more;
        return (run > step / 2 && run < step + step / 2) ||
               (extra != more && asIs > step / 2 && asIs < step + step / 2);
    };
    // ** THE SOUND RUNS ON ACROSS THE JOINT. ** Where a recording was split into files, the first sound PES of the next
    // file comes straight after the last one of this file (a whole PES: the rest of one cut is at the start of the next
    // file). soundBase: the base that lays the next file so, whatever its decoding times are taken for; INT64_MIN
    // where no track gives it or the tracks disagree.
    static constexpr int64_t SOUND_SLACK = 90;  // 1 ms
    // ** NOT THE CLIPS OF A PLAYLIST. ** They are cut to the picture, and their sound runs over its end by up to a
    // frame: laid by it, each clip came up to an eighth of a picture late for its pictures, and that added up over the
    // joints.
    int64_t soundBase = INT64_MIN;
    int64_t soundStep = 0;  // the step of the sound, of the first track that has one
    for (const auto& [pid, sound] : m_joinSound)
        if (sound.step > 0)
        {
            soundStep = sound.step;
            break;
        }
    if (m_joinVideoStart != -1 && known && m_joinBaseKnown && !m_playlist)
    {
        bool agree = true;
        for (const auto& [pid, sound] : m_joinSound)
        {
            const auto first = nextFirstTimes.find(pid);
            if (sound.lastPes == -1 || sound.step <= 0 || first == nextFirstTimes.end())
                continue;
            const int64_t base = sound.lastPes + sound.step - clockDelta(first->second, m_joinVideoStart);
            if (soundBase == INT64_MIN)
                soundBase = base;
            else if (base - soundBase > SOUND_SLACK || soundBase - base > SOUND_SLACK)
                agree = false;
        }
        if (!agree)
            soundBase = INT64_MIN;
    }
    // (off by whole PES of sound: sound lost or late at the joint, which does not move the pictures)
    const auto wholeSoundPes = [soundStep](const int64_t d)
    {
        if (soundStep <= 0)
            return false;
        const int64_t rest = (d % soundStep + soundStep) % soundStep;
        return rest <= SOUND_SLACK || soundStep - rest <= SOUND_SLACK;
    };
    // (a base of one clock is not taken where the sound jumps from it by more than a quarter step, not by whole PES)
    const auto soundRefuses = [&](const int64_t oneClockBase)
    {
        if (soundBase == INT64_MIN || step <= 0)
            return false;
        const int64_t d = soundBase - oneClockBase;
        return (d > step / 4 || -d > step / 4) && !wholeSoundPes(d);
    };
    // ** MPEG-1, MPEG-2 AND VC-1 HAVE NO PLACES LEFT OUT. ** Their pictures at the joint take one place each, also
    // where this file ends inside a group of pictures. Laid at the place this file leaves out, the sound of the next
    // file came a picture early or late: it is laid where the count of the pictures goes on (CountedVideo), where that
    // video is muxed. The same goes for VVC where the next file begins with an IDR or CRA picture, but for a hole its
    // order count tells: there the leads of the two streams count.
    const int laidPid = byOwn ? own->first : m_firstVideoPid;
    const auto laid = m_pmt.pidList.find(laidPid);
    const StreamType laidType = laid != m_pmt.pidList.end() ? laid->second.m_streamType : StreamType::RESERVED;
    const bool countedVideo = isCountedVideo(laidType) && laidPid >= 0 && laidPid < 8192 && m_acceptedPidCache[laidPid];
    static constexpr int64_t MOST_LEAD = 10 * 90000;
    static constexpr int64_t MOST_BACK = 16;  // pictures: without decoding times the last one is of a later picture
    const auto laidVideo = m_joinVideoOfPid.find(laidPid);
    // ** A FILE WHOSE CLOCK WENT BACK FOR GOOD. ** Where a file is put together of several recordings, its last times
    // lie before its highest one, and tell nothing of where it ends: laid by them, the next file came earlier by all
    // that the clock went back, and its sound of that length was left out. Its span alone lays it.
    const bool clockWentBack = step > 0 && laidVideo != m_joinVideoOfPid.end() && laidVideo->second.clock.wentBack();
    int64_t countEnd = 0;    // where the count of the pictures of this file ends, on its clock
    int64_t countStart = 0;  // the time in the next file that goes on there, on its clock
    int64_t held = 0;
    bool countKnown = false;
    if (countedVideo && !clockWentBack && m_joinVideoStart != -1 && step > 0 && laidVideo != m_joinVideoOfPid.end() &&
        laidVideo->second.pictures.endsAt(step, countEnd, held) &&
        nextPictures.beginsAt(laidVideo->second.pictures, step, held, countStart))
    {
        // (against the last decoding time that goes on from those before it: the highest one can be damaged)
        const int64_t last = laidVideo->second.clock.end();
        const int64_t after = clockDelta(countEnd, last != -1 ? last : fileDts.second);
        countKnown = after > -MOST_BACK * step && after < MOST_LEAD &&
                     std::abs(clockDelta(countStart, m_joinVideoStart)) < MOST_LEAD;
    }
    // the next file begins later than where the count of this one ends: a picture is missing between them (asked where
    // a PES holds one picture: with several, one whose header is cut by the split is in neither count; and where the
    // PES carry decoding times: a damaged time shown is not told from a missing picture without them)
    const double picture = countKnown ? laidVideo->second.pictures.pictureTime(step) : 0.0;
    const bool countParts = countKnown && shown.decodeTimes && static_cast<double>(step) < 1.5 * picture &&
                            static_cast<double>(clockDelta(countStart, countEnd)) > 0.75 * picture;
    const bool counted = countKnown || (laidType == StreamType::VIDEO_H266 && (nextStart & JOIN_NOT_INSIDE) != 0);
    // What the lead of the decoding times of this file and that of the next one differ by, for a file of another lead
    // (below). tail, end and pictureStep: the last times shown of this file, its last decoding time and its step;
    // noHole: the places this file leaves out are not asked (a video whose pictures are counted)
    const auto leadChange = [&](const ShownTail* tail, const int64_t end, const int64_t pictureStep,
                                const bool noHole) -> int64_t
    {
        if (m_joinVideoStart != -1 && nextShown != -1 && firstPicture != -1)
        {
            int64_t leadHere = clockDelta(firstPicture, fileDts.first);
            bool atEnd = false;
            const int kind = nextStart & JOIN_KIND;
            int64_t latest = INT64_MIN;
            bool leftOut = true;  // places before the latest time shown of this file are left out (or not known)
            if (const int64_t hole =
                    noHole ? INT64_MIN
                           : shownHole(tail, end, static_cast<int>((std::min)(shown.count, int64_t{INT32_MAX})),
                                       shown.decodeTimes, pictureStep, kind != JOIN_ON ? &latest : nullptr,
                                       kind == JOIN_IDR_HELD);
                hole != INT64_MIN && (kind != JOIN_ON ? latest : hole - pictureStep) <= MOST_LEAD)
            {
                leadHere = kind != JOIN_ON ? latest : hole - pictureStep;
                atEnd = true;
                if (kind != JOIN_ON)
                    leftOut = hole - pictureStep < latest;
            }
            const int64_t leadNext = clockDelta(nextShown, m_joinVideoStart);
            // (a next file of a few pictures that begins with an I picture other than an IDR picture, where this
            // file leaves places out before its latest time shown or the next file holds fewer than 8 pictures: the
            // pictures shown before it, which its first time shown is taken from, can come in the file after it; it
            // goes on by its decoding times)
            const bool fewAtStart = kind == JOIN_INTRA && (nextStart & JOIN_FEW) != 0 &&
                                    (leftOut || (nextStart & JOIN_SHORT) != 0) &&
                                    nextJoinFile(nextFile + 1) < m_joinFiles.size();
            if (!fewAtStart && (atEnd || (leadHere >= 0 && leadHere <= MOST_LEAD)) && leadNext >= 0 &&
                leadNext <= MOST_LEAD)
                return leadHere - leadNext;
        }
        return 0;
    };
    const int64_t baseIn = m_joinBase;
    bool bySound = false;  // the joint is laid by the sound
    // the pictures refuse the base of the sound (onFreePlace)
    bool soundDenied = false;
    m_joinOneClock = false;
    if ((!known || !m_joinBaseKnown) && !m_joinFirstNext)  // (else laid by the next file, from its own start)
        m_joinBaseKnown = false;
    else if (m_joinVideoStart != -1 && step > 0 && straightOn(runOn, nextExtra) &&
             !soundRefuses(m_joinBase + runOn + fileDts.second - fileDts.first))
    {
        m_joinBase += runOn + fileDts.second - fileDts.first;  // one clock
        m_joinOneClock = true;
    }
    // ** AND SO DOES ONE WHOSE PICTURES ARE SHOWN ON FROM THIS ONE. ** Where a recording was split inside a group of
    // pictures, and its files carry no decoding times or carry them in some PES only, the decoding times of both were
    // taken from their times shown (ShownStep::lead): a later file that begins with B pictures has no lead before
    // them, but was set back by the lead of its stream, and the last time of a file whose first PES carries none
    // but a later one does was a time shown. The joint was not found to be on one clock, and the sound of the file
    // after that joint came 80 to 160 ms late against its picture. Where the first picture shown of the next file is
    // the first one this file leaves out, as the times shown of its last PES give it, the two are on one clock as
    // well: the next file goes on from the times of this one, whatever its decoding times are taken for. (Not where
    // the count of the pictures tells that one is missing: a P picture lost at the end of this file, whose B pictures
    // the next file begins with, leaves the times shown going on, but the pictures after them come one earlier.)
    else if (m_joinVideoStart != -1 && step > 0 && m_joinLaidPid == m_joinVideoPid && !clockWentBack && !countParts &&
             shownRunsOn(byOwn ? own->first : m_firstVideoPid, nextShown, step) &&
             !soundRefuses(m_joinBase + runOn + fileDts.second - fileDts.first))
    {
        m_joinBase += runOn + fileDts.second - fileDts.first;
        m_joinOneClock = true;
    }
    // ** AND SO DOES ONE THAT GOES ON WHERE THE COUNT OF THE PICTURES ENDS. ** Where the B pictures carry no decoding
    // time, the step taken from those times is two pictures or more, and a recording split into files was not found to
    // be on one clock: laid to a tick, a DTS-HD frame split between the files was left out as one too many.
    else if (countKnown && std::abs(clockDelta(countStart, countEnd)) <= SOUND_SLACK &&
             !soundRefuses(m_joinBase + runOn + fileDts.second - fileDts.first))
    {
        m_joinBase += runOn + fileDts.second - fileDts.first;
        m_joinOneClock = true;
    }
    else
    {
        const int64_t baseBefore = m_joinBase;
        m_joinBase += fileDts.second - fileDts.first + step;
        // ** A FILE OF ANOTHER DECODING LEAD IS LAID BY ITS FIRST PICTURE SHOWN. ** The video readers show the pictures
        // of the next file straight after those of this one, whatever the lead of the decoding times of each file
        // before its pictures. The join laid the next file from its first decoding time as if its lead were that of
        // this one: where a file of P pictures only (lead 0) and one of B pictures (lead 2 pictures) were joined, the
        // sound of the later one came 2 pictures off its picture, 80 ms late or early, and sound frames were lost at
        // the joint. The difference of the two leads is taken in; the same lead changes nothing.
        // ** AT THE END OF THIS FILE. ** The next file is shown from the first time this one leaves out: where a
        // recording was split inside a group of pictures, its pictures shown last are decoded in the next file,
        // and the lead of this file at its end is that of the next one at its start, not the lead at its own start.
        // The first time no picture of this file is shown at after its last decoding time, as the times shown of its
        // last PES give it (m_joinShownTail), less a step, is its lead at its end; where those times are
        // not on whole steps (pulldown, fields), its lead at its start.
        // ** AND WHERE THE NEXT FILE STARTS THE ORDER AGAIN, ONE STEP AFTER THE LATEST TIME SHOWN. ** A next file
        // that begins with an IDR picture or another I picture does not fill the places this one leaves out: the
        // readers start the order of its pictures again after the latest time shown of this file (H.264, after the
        // last picture is held to its decoding time before an IDR picture, but not onto a time given before it;
        // H.265 from IDR and BLA pictures, and from CRA pictures after a cut). Such a file is laid there.
        if (countKnown)
            m_joinBase += clockDelta(countEnd, fileDts.second) - step - clockDelta(countStart, m_joinVideoStart);
        else if (!clockWentBack)
        {
            const auto tail = m_joinShownTail.find(byOwn ? own->first : m_firstVideoPid);
            m_joinBase +=
                leadChange(tail != m_joinShownTail.end() ? &tail->second : nullptr, fileDts.second, step, counted);
        }
        // ** AND THE SOUND LAYS IT WHERE THE PICTURES AGREE. ** The rules above can lay a split recording a picture
        // or more off (an open group of pictures cut near its start, a short file, decoding times left out). The base
        // the sound gives is taken where it lies within 8 picture steps of the one above, is not off it by whole PES
        // of sound, and puts the first picture of the next file on the step of the pictures before it, at no time one
        // of them is shown at (as far as the times of the files laid so are known: m_joinTimeline). Where the pictures
        // refused the base of the sound at the joint before, and this file was not laid on a known place, the sound
        // has no say here. Nor does it for a video whose pictures are counted one after another (counted): there is no
        // other place its next picture can have, and sound that fits a later one by chance came up to two pictures
        // late.
        static constexpr int64_t SOUND_STEPS = 8;
        int64_t offStep = 0;  // how far the base of the sound puts that picture beside the step
        const auto onFreePlace = [&]
        {
            const auto tail = m_joinShownTail.find(byOwn ? own->first : m_firstVideoPid);
            if (nextShown == -1 || step <= 0 || fileDts.first == -1 || fileDts.second == -1 ||
                tail == m_joinShownTail.end() ||
                (m_joinTimelineTrusted ? tail->second.times.empty() : m_joinTimeline.empty()))
                return false;
            const int64_t at = soundBase + clockDelta(nextShown, m_joinVideoStart);
            std::vector<int64_t> times = m_joinTimeline;
            // (the sound of this file is where its pictures are, whether the place of both is known or not: a base
            // that puts the next file onto one of them comes from sound that ends short of the picture. Not those of
            // the files before it, which are kept as they were laid, nor those of a file without sound)
            const std::vector<int64_t>& kept = tail->second.times;
            const size_t before =
                shown.count < static_cast<int64_t>(kept.size()) ? kept.size() - static_cast<size_t>(shown.count) : 0;
            for (size_t i = 0; i < kept.size(); ++i)
            {
                const int64_t ownTime = baseIn - fileDts.first + fileDts.second + clockDelta(kept[i], fileDts.second);
                if (m_joinTimelineTrusted)
                    times.push_back(ownTime);
                else if (soundHandedOn && i >= before && ownTime - at < step / 2 && at - ownTime < step / 2)
                    return false;
            }
            for (const int64_t t : times)
                if (t - at < step / 2 && at - t < step / 2)
                    return false;
            const int64_t d = at - *std::max_element(times.begin(), times.end());
            const int64_t steps = d >= 0 ? (d + step / 2) / step : -((-d + step / 2) / step);
            offStep = d - steps * step;
            // (the step is in whole ticks of 90 kHz: counted from a place many pictures back it says no more than the
            // sound against the place after this file, which is laid by whole pictures as well)
            static constexpr int64_t NEAR_STEPS = 32;
            if (steps > NEAR_STEPS || -steps > NEAR_STEPS)
            {
                const int64_t off = soundBase - m_joinBase;
                offStep = off - (off >= 0 ? (off + step / 2) / step : -((-off + step / 2) / step)) * step;
            }
            // (not a picture or more after the place straight after the latest one, where the next file begins with an
            // I picture: the pictures are shown on without a hole there, and sound that runs over the end of its file
            // by that much is no sign of one. One that begins with another picture is the rest of a recording split
            // inside a group of pictures, whose pictures shown before it can come in the file after it)
            const bool intra = (nextStart & JOIN_KIND) != JOIN_ON || (nextStart & JOIN_NOT_INSIDE) != 0;
            if (intra && steps > 1 && soundBase - m_joinBase > step / 2)
                return false;
            return std::abs(offStep) <= step / 8;
        };
        // (nor where the clock of this file went back: the last time of its sound is of the part before that as well)
        if (soundBase != INT64_MIN && !counted && !clockWentBack)
        {
            const int64_t d = soundBase - m_joinBase;
            if (std::abs(d) <= SOUND_STEPS * step && !((d > SOUND_SLACK || d < -SOUND_SLACK) && wholeSoundPes(d)))
            {
                if (!onFreePlace())
                    soundDenied = true;
                else if (m_joinTimelineTrusted || !m_joinSoundDenied)
                {
                    // ** BY WHOLE PICTURES. ** The sound says which place of the pictures it is, and no more: the end
                    // of the sound of a file is known to a frame or to a packet. Taken as it stood, each file came some
                    // ms late for its pictures, 172 ms after 60 files with LPCM.
                    if (std::abs(d) > step / 8)
                        m_joinBase = soundBase - offStep;
                    bySound = true;
                }
            }
        }
        // (the times shown of this file on the clock of the next one, as laid: below)
        if (m_joinVideoStart != -1 && fileDts.first != -1)
            tailShift = m_joinBase - baseBefore - (m_joinVideoStart - fileDts.first);
    }
    // ** TRUEHD GOES WITH THE PICTURE AS THE OUTPUT HAS IT. ** Where the clock jumps inside a file, or one of its times
    // is a damaged one, the span of the file by its times is not that of its pictures, which follow on from each other.
    // TrueHD is laid by the times of the pictures on their line (PictureLine) then: the next file begins after its last
    // picture. Where none jumps it is laid as the join is.
    m_trueHdRunsOn = m_joinOneClock;
    if (known && m_joinBaseKnown && lined != m_joinVideoOfPid.end() && (lined->second.line.jumps() || m_trueHdStep > 0))
    {
        const PictureLine& line = lined->second.line;
        const int64_t less = lastRead - fileDts.second;  // (a time shown was taken for the last decoding time)
        const int64_t last = line.top() - (less <= 90000 ? less : (std::max)(shown.lead(), int64_t{0}));
        // (the second time of the first file was a damaged one: the step of the join is none)
        if (line.step() > 0 && (step <= 0 || step > 4 * line.step()))
            m_trueHdStep = line.step();
        const int64_t ownStep = m_trueHdStep > 0 ? m_trueHdStep : step;
        int64_t base = baseIn - m_trueHdLess + last - fileDts.first;
        const int64_t on = clockDelta(m_joinVideoStart, last + line.shift());
        m_trueHdRunsOn = m_joinVideoStart != -1 && on > ownStep / 2 && on < ownStep + ownStep / 2;
        base += m_trueHdRunsOn
                    ? on
                    : ownStep + leadChange(&lined->second.lineTail, last, ownStep, counted && lined->first == laidPid);
        m_trueHdLess = m_joinBase - base;
    }
    // ** THE SUBTITLES OF THE NEXT FILE ON THE CLOCK OF THIS ONE. ** Where a recording was split into files inside a
    // group of pictures, the next file begins with pictures shown before the last ones of this file. Its subtitles
    // were timed from its own lowest picture time, after this file's length up to its last picture: they came later
    // than their picture by the pictures between (80 or 120 ms), and a last one could fall past the end. Where the
    // decoding times of the next file run on from those of this one, its subtitles go on from this file's clock
    // (joinClockBaseFor), and so does a track that begins in the next file (m_clipStartOfPid).
    m_joinClockNext = -1;
    bool pictureRunsOn = m_joinOneClock;  // the picture of the next file runs on from this one
    if (known && m_joinBaseKnown && nextFile < m_joinFiles.size() && step > 0)
    {
        int64_t nextStart = m_joinVideoStart;
        int64_t nextMore = nextExtra;
        if (nextStart == -1 && m_joinSound.empty() && !isStreamFile(unquoteStr(m_joinFiles[nextFile])))
            nextStart = fileVideoStart(unquoteStr(m_joinFiles[nextFile]), byOwn ? own->first : m_firstVideoPid, nullptr,
                                       nullptr, false, nullptr, nullptr, nullptr, &nextMore);
        const int64_t run = clockDelta(nextStart, fileDts.second);
        int64_t last = m_lastVideoPTS;
        if (byOwn)
        {
            const auto ownLast = m_joinLastPtsOfProgram.find(ownProgram);
            last = ownLast != m_joinLastPtsOfProgram.end() ? ownLast->second : -1;
        }
        const bool runsOn =
            nextStart != -1 && (straightOn(run, nextMore) || (m_joinOneClock && nextStart == m_joinVideoStart));
        pictureRunsOn = pictureRunsOn || runsOn;
        if (runsOn && last != -1)
        {
            m_joinClockNext = last + step;  // the span of this file is counted to there (joinedFileSpan)
            m_joinClockProgram = byOwn ? ownProgram : -1;
        }
    }
    // ** THE GAP STATE OF THE SOUND GOES ON ONLY WHERE THE PICTURE DOES. ** (soundGapRunsOn) Where the next file
    // begins later than this one ends, as where data was lost at the split or a short piece was cut out, the join
    // lays the picture of the next file end to end with this one and closes the jump, and the sound with it: its
    // PES times, which jump on as well, are measured anew there, as at the start of any file. Carried on, the jump of
    // the sound's PES times was taken for its own step, and the sound of the next file stayed late by the jump.
    if (!pictureRunsOn)
    {
        m_soundGapBefore.clear();
        m_videoLoss.swap(videoLossBefore);
        for (const auto& [pid, video] : m_videoLoss) handOnHoles(pid, true);
        keepSoundPart();
        endSoundClock();
        m_videoLoss.clear();
    }
    // ** AND SO DOES A LOSS OF THE PICTURE. ** After a loss the picture goes on at its own time from its next key
    // picture (noteVideoLoss marks the PES after the loss for 10 s). Where that key picture lay in the next file of a
    // recording split into files, the marks ended at the joint: the picture stayed early by the loss to the end, while
    // its sound went on at its own time, a second late against it. Where the picture runs on from this file, the loss
    // goes on into the next one.
    else
    {
        m_videoLoss.swap(videoLossBefore);
        keepSoundPart();
    }
    // (and the holes the picture closed are not part of its time)
    if (lined != m_joinVideoOfPid.end())
        m_trueHdLess += lined->second.line.closedHoles();
    m_joinFileDts = {-1, -1};
    m_videoShownStep = ShownStep();  // learnt anew in each file
    for (auto& [pid, video] : m_joinVideoOfPid)
    {
        video.fileDts = {-1, -1};
        video.clock = ClockRun();
        video.shown = ShownStep();
        video.pictures = video.pictures.nextFile();
        video.line = PictureLine();
        video.lineTail = ShownTail();
    }
    m_joinLastPtsOfProgram.clear();
    // the times shown of this file on the timeline of the join, where its place there is known (onFreePlace)
    {
        const int pid = byOwn ? own->first : m_firstVideoPid;
        if (const auto tail = m_joinShownTail.find(pid);
            m_joinTimelineTrusted && fileDts.first != -1 && fileDts.second != -1 && tail != m_joinShownTail.end())
            for (const int64_t t : tail->second.times)
                m_joinTimeline.push_back(baseIn - fileDts.first + fileDts.second + clockDelta(t, fileDts.second));
        std::sort(m_joinTimeline.begin(), m_joinTimeline.end());
        m_joinTimeline.erase(std::unique(m_joinTimeline.begin(), m_joinTimeline.end()), m_joinTimeline.end());
        if (m_joinTimeline.size() > ShownTail::SIZE)
            m_joinTimeline.erase(m_joinTimeline.begin(), m_joinTimeline.end() - ShownTail::SIZE);
        m_joinTimelineTrusted = m_joinOneClock || bySound;
        m_joinSoundDenied = soundDenied;
    }
    // ** THE TIMES SHOWN GO ON ON THE CLOCK OF THE NEXT FILE. ** The next file is on a clock of its own. The times
    // shown of the last PES of this one are carried to that clock as the next file is laid: where that file is one of
    // one or two PES, its pictures fill places this one leaves out.
    if (!m_joinOneClock)
    {
        const int pid = byOwn ? own->first : m_firstVideoPid;
        auto tail = m_joinShownTail.find(pid);
        if (tailShift != INT64_MIN && tail != m_joinShownTail.end())
        {
            ShownTail carried = tail->second;
            for (int64_t& t : carried.times) t -= tailShift;
            m_joinShownTail.clear();
            m_joinShownTail[pid] = carried;
        }
        else
            m_joinShownTail.clear();  // the next file is on a clock of its own
    }
}

void TSDemuxer::noteShown(ShownTail& tail, const int64_t pts, const bool hasDts)
{
    if (tail.times.size() == ShownTail::SIZE)
    {
        tail.times.erase(tail.times.begin());
        tail.dropped = true;
    }
    tail.times.push_back(pts);
    tail.lastDts = hasDts;
}

// Whether the first picture shown of the next file (nextShown) is the first one the files read on one clock so far
// leave out, as the times shown of their last PES (m_joinShownTail) give it: the lowest time on the step of the
// pictures that none of them is shown at, above the lowest time a picture decoded before those PES may be shown at,
// or the step after the last one. Not where the times are not on whole steps (pulldown, mixed rates).
bool TSDemuxer::shownRunsOn(const int pid, const int64_t nextShown, const int64_t step) const
{
    const auto tail = m_joinShownTail.find(pid);
    if (nextShown == -1 || step <= 0 || tail == m_joinShownTail.end() || tail->second.times.size() < 2)
        return false;
    // (on the clock of the last time, across a wrap)
    const int64_t last = tail->second.times.back();
    std::vector<int64_t> times;
    times.reserve(tail->second.times.size());
    for (const int64_t t : tail->second.times) times.push_back(clockDelta(t, last));
    std::sort(times.begin(), times.end());
    for (size_t i = 1; i < times.size(); ++i)
    {
        const int64_t d = times[i] - times[i - 1];
        const int64_t steps = (d + step / 2) / step;
        if (d <= 0 || std::abs(d - steps * step) > step / 8)
            return false;
    }
    // a picture decoded before the tail is shown at most the depth a stream reorders by (16 pictures) and its lead
    // after the tail begins
    static constexpr int64_t BEFORE_TAIL = 32;  // pictures
    const int64_t low = times.front() + (tail->second.dropped ? BEFORE_TAIL * step : 0);
    int64_t expected = times.back() + step;
    for (size_t i = 1; i < times.size(); ++i)
        if (times[i - 1] >= low && times[i] - times[i - 1] > step + step / 2)
        {
            expected = times[i - 1] + step;
            break;
        }
    return std::abs(clockDelta(nextShown, last) - expected) < step / 2;
}

// The first time shown after the last decoding time of a file that none of its last PES is shown at, against its
// last decoding time as the join lays it (end): where the video readers show the first picture of the next file,
// where it goes on in the order of this one (latest: where given, the latest time shown, against end; held: the last
// PES is held to its decoding time, but not onto a time a PES before it is shown at or after, as before an H.264 IDR).
// INT64_MIN where the times are not on whole steps of the pictures. Where the last PES carries no decoding time, the
// last one is taken as the times shown give it at most (byDts: and as the decoding times read give it): each picture
// is decoded a step after the one before, and not after it is shown (of the last count PES, those of the file).
int64_t TSDemuxer::shownHole(const ShownTail* tail, const int64_t end, const int count, const bool byDts,
                             const int64_t step, int64_t* latest, const bool held) const
{
    if (end == -1 || step <= 0 || count <= 0 || tail == nullptr || tail->times.size() < 2)
        return INT64_MIN;
    // (on the clock of the end, across a wrap)
    const std::vector<int64_t>& read = tail->times;
    int64_t last = INT64_MAX;
    // (of a file of a few PES, the PES before it as well, as carried on from the file before: its own times bound
    // its last decoding time too loosely, a lead of the stream at most)
    static constexpr int FEW_PES = 8;
    for (size_t k = 0; k < read.size() && (count < FEW_PES || k < static_cast<size_t>(count)); ++k)
        last = (std::min)(last, clockDelta(read[read.size() - 1 - k], end) + static_cast<int64_t>(k) * step);
    if (byDts || tail->lastDts)
        last = tail->lastDts ? 0 : (std::min)(last, int64_t{0});
    std::vector<int64_t> times;
    times.reserve(read.size());
    for (const int64_t t : read) times.push_back(clockDelta(t, end));
    std::sort(times.begin(), times.end());
    std::vector<int64_t> steps;  // of each time from the lowest
    steps.reserve(times.size());
    for (size_t i = 0; i < times.size(); ++i)
    {
        const int64_t d = times[i] - times[0];
        const int64_t n = (d + step / 2) / step;
        if ((i > 0 && times[i] <= times[i - 1]) || std::abs(d - n * step) > step / 8)
            return INT64_MIN;
        steps.push_back(n);
    }
    // (only where the places the times leave out lie at their ends, as far as a stream reorders by: pictures that
    // leave out places among them, as of another rate of pictures, are not decoded a step after each other)
    static constexpr int64_t REORDER = 16;  // places
    for (size_t i = 1; i < steps.size(); ++i)
        if (steps[i] - steps[i - 1] > 1 && steps[i - 1] >= steps[0] + REORDER && steps[i] <= steps.back() - REORDER)
            return INT64_MIN;
    // (latest: the latest time shown, the last PES held where it is held, JoinStart)
    if (latest != nullptr)
    {
        int64_t before = INT64_MIN;  // the latest time shown of the PES before the last one
        for (size_t k = 0; k + 1 < read.size(); ++k) before = (std::max)(before, clockDelta(read[k], end));
        int64_t shownLast = clockDelta(read.back(), end);
        if (held && shownLast > last)
            shownLast = (std::max)(last, (std::min)(shownLast, before + step));
        *latest = (std::max)(before, shownLast);
    }
    // a picture decoded after the last one is shown a step after it at the earliest
    const int64_t above = last + step / 2 - times[0];
    int64_t n = above >= 0 ? (above + step - 1) / step : -(-above / step);
    size_t below = SIZE_MAX;  // the time shown on the place before it
    for (size_t i = 0; i < steps.size(); ++i)
        if (steps[i] == n)
        {
            below = i;
            ++n;
        }
        else if (steps[i] > n)
            break;
        else if (steps[i] == n - 1)
            below = i;
    // (a step after the time shown before it, as the times are rounded to the clock)
    return below != SIZE_MAX ? times[below] + step : times[0] + n * step;
}

// ** A FILE ON THE CLOCK OF THE ONE BEFORE IS COUNTED FROM THAT CLOCK. ** The length of each file of a join, which
// the subtitles of the files after it are placed by (m_prevFileLen), was counted from its own first picture to its
// end. A file of a recording split inside a group of pictures begins with pictures shown before the end of the
// file before, and its subtitles go on from the clock of that file (m_joinClockBase): its length counted those
// pictures once more, and the subtitles of a file after it that is not on that clock came late by them, 120 ms
// for each such joint before it. Such a file is counted from the clock it was given.
int64_t TSDemuxer::joinedFileSpan(const int64_t end, const int64_t firstPicture, const bool sameProgram) const
{
    // (the span in the file as it is, and the step to its own first picture from the clock it was given across a wrap)
    if (m_joinClockBase != -1 && sameProgram && isJoinOfFiles())
        return end - firstPicture + clockDelta(firstPicture, m_joinClockBase);
    return end - firstPicture;
}

// a - b on the 33 bit clock, across a wrap
int64_t TSDemuxer::clockDelta(const int64_t a, const int64_t b)
{
    static constexpr int64_t CLOCK_WRAP = 1LL << 33;
    int64_t d = (a - b) % CLOCK_WRAP;
    if (d >= CLOCK_WRAP / 2)
        d -= CLOCK_WRAP;
    else if (d < -CLOCK_WRAP / 2)
        d += CLOCK_WRAP;
    return d;
}

bool TSDemuxer::onJoinClock(const int pid, const int clockProgram) const
{
    const auto stream = m_pmt.pidList.find(pid);
    if (clockProgram >= 0)
        return stream != m_pmt.pidList.end() && stream->second.m_programNumber == clockProgram;
    const auto video = m_pmt.pidList.find(m_firstVideoPid);
    return stream == m_pmt.pidList.end() || video == m_pmt.pidList.end() || stream->second.m_programNumber < 0 ||
           video->second.m_programNumber < 0 || stream->second.m_programNumber == video->second.m_programNumber;
}

int64_t TSDemuxer::joinClockBaseFor(const int pid) const
{
    if (m_joinClockBase == -1 || !isSubtitlePid(pid))
        return -1;
    int64_t anchor = m_firstVideoPTS;  // the clock of this file, across a wrap
    if (!onJoinClock(pid, m_joinClockProgram))
        return -1;  // a subtitle of another program than the one the clock was taken from: its own
    if (m_joinClockProgram >= 0)
    {
        const auto own = m_firstVideoPtsOfProgram.find(m_joinClockProgram);
        anchor = own != m_firstVideoPtsOfProgram.end() ? own->second : -1;
    }
    return anchor == -1 ? m_joinClockBase : anchor + clockDelta(m_joinClockBase, anchor);
}

// The size of the MPEG audio frame of layer II or III that begins at p, where every frame of the stream has it (no
// padding bit set, a constant bit rate); 0 where none begins there
static int mpegAudioFrameSize(const uint8_t* p, const uint8_t* end)
{
    if (p == nullptr || end - p < 4 || p[0] != 0xFF || (p[1] & 0xE0) != 0xE0)
        return 0;
    const int version = (p[1] >> 3) & 3;  // 3: MPEG-1, 2: MPEG-2, 0: MPEG-2.5
    const int layer = (p[1] >> 1) & 3;    // 2: layer II, 1: layer III
    const int rateIndex = p[2] >> 4;
    const int sampleIndex = (p[2] >> 2) & 3;
    if (version == 1 || (layer != 1 && layer != 2) || rateIndex == 0 || rateIndex == 15 || sampleIndex == 3 ||
        (p[2] & 2) != 0)
        return 0;
    static constexpr int RATES1[2][15] = {{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
                                          {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384}};
    static constexpr int RATES2[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static constexpr int SAMPLES[3] = {44100, 48000, 32000};
    const int sampleRate = SAMPLES[sampleIndex] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    const int kbps = version == 3 ? RATES1[layer == 2 ? 1 : 0][rateIndex] : RATES2[rateIndex];
    // layer III of MPEG-2 and 2.5 has 576 samples a frame, the others 1152
    const int samples = layer == 1 && version != 3 ? 576 : 1152;
    return samples / 8 * kbps * 1000 / sampleRate;
}

static bool beginsDtsCore(const uint8_t* data, const uint8_t* end)
{
    return data != nullptr && end - data >= 4 && data[0] == 0x7F && data[1] == 0xFE && data[2] == 0x80 &&
           data[3] == 0x01;
}

// The size of the frame a sound PES begins with: AC-3, E-AC-3, MPEG audio of one size (mpegAudioFrameSize) and the core
// of DTS; 0 where it begins with none of them
static int soundFrameSize(const StreamType type, const uint8_t* data, const uint8_t* end)
{
    if (data == nullptr)
        return 0;
    switch (type)
    {
    case StreamType::AUDIO_AC3:
    case StreamType::AUDIO_EAC3:
    case StreamType::AUDIO_EAC3_SECONDARY:
    case StreamType::AUDIO_EAC3_ATSC:
        return AC3Codec::frameSizeAt(data, end);
    case StreamType::AUDIO_MPEG1:
    case StreamType::AUDIO_MPEG2:
        return mpegAudioFrameSize(data, end);
    case StreamType::AUDIO_DTS:
        return end - data >= 8 && beginsDtsCore(data, end) ? ((data[5] & 3) << 12 | data[6] << 4 | data[7] >> 4) + 1
                                                           : 0;
    default:
        return 0;
    }
}

// The length of the AC-3 or E-AC-3 frame the data begins with, in 90 kHz ticks; 0 where it does not or none is told. A
// PES of E-AC-3 can hold frames that add channels to the one before and have no length of their own: where the frames
// of its size do not make up the step, they are not counted (keepJoinSound).
static int64_t ac3FrameTicks(const uint8_t* data, const uint8_t* end)
{
    static constexpr int RATES[3] = {48000, 44100, 32000};
    static constexpr int BLOCKS[4] = {1, 2, 3, 6};
    if (data == nullptr || end - data < 6 || data[0] != 0x0B || data[1] != 0x77)
        return 0;
    const int rate = data[4] >> 6;
    const int bsid = data[5] >> 3;
    if (rate == 3 || (bsid > 8 && bsid <= 10))
        return 0;
    return INT64_C(256) * (bsid > 10 ? BLOCKS[data[4] >> 4 & 3] : 6) * 90000 / RATES[rate];
}

// The length of the whole AAC frames in ADTS at the start of data, in 90 kHz ticks, as an AAC reader counts them (1024
// samples a raw data block); 0 where the first one is cut short, -1 where the data does not begin with a whole header.
static int64_t adtsLength(const std::vector<uint8_t>& data)
{
    static constexpr int RATES[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                      22050, 16000, 12000, 11025, 8000,  7350};
    size_t at = 0;
    int rate = 0;
    int64_t samples = 0;
    while (at + 7 <= data.size() && data[at] == 0xFF && (data[at + 1] & 0xF6) == 0xF0)
    {
        const int rateIndex = (data[at + 2] >> 2) & 0x0F;
        const size_t length = static_cast<size_t>(data[at + 3] & 3) << 11 | static_cast<size_t>(data[at + 4]) << 3 |
                              static_cast<size_t>(data[at + 5]) >> 5;
        if (rateIndex > 12 || (rate != 0 && RATES[rateIndex] != rate) || length < 7 || at + length > data.size())
            break;
        rate = RATES[rateIndex];
        samples += INT64_C(1024) * ((data[at + 6] & 3) + 1);
        at += length;
    }
    if (rate != 0)
        return samples * 90000 / rate;
    return data.size() >= 7 && data[0] == 0xFF && (data[1] & 0xF6) == 0xF0 ? 0 : -1;
}

// ** THE REST OF A PES ONLY WHERE IT IS THE REST. ** A later file of a join that begins inside a PES of a sound track
// handed those bytes on as the rest of the PES the file before ends in, as the next file of a recording split by its
// recorder carries it. Where the files do not follow on, as where data was lost between them or a piece was cut out,
// they are the end of another PES, whose start and time are gone: with the frame cut at the end of the file before
// they made one frame of both, and their whole frames came before the first PES of the file, so its sound came late by
// them (64 ms on a broadcast recording with AAC in PES of up to 12 frames, joined across a cut). They are handed on
// only where they go on from that PES: it was read short of the length it declares, or declares none, and the
// continuity counter of the track follows on from the file before, or the next file goes on from the clock of this one
// (m_joinOneClock: a recorder that splits a recording may start the counter of each file anew). Else they are left out
// up to the first PES of the track in the file, as at the start of the first file (m_joinDrop). Of each packet with
// payload.
void TSDemuxer::checkPesRest(const int pid, const bool pesStart, const int counter)
{
    JoinSound& sound = m_joinSound[pid];
    // a PES start counts anew: what it declares is taken where its time is (keepJoinSound), none where it has none
    if (pesStart)
    {
        sound.pesWhole = sound.pesDeclared >= 0 && sound.pesRead >= sound.pesDeclared;
        sound.pesShort = sound.pesDeclared >= 0 && sound.pesRead < sound.pesDeclared;
        // the bytes the next file began with do not fill that PES to its length: they were the end of another one,
        // where the counter followed on by chance, and make no frame with those before them, unless the reader takes
        // any bytes for the rest of a frame (fillsUp)
        sound.otherBytes = 0;
        if (sound.ownBytes >= 0 && sound.pesDeclared >= 0 && sound.pesRead != sound.pesDeclared)
        {
            sound.pesWhole = false;
            sound.otherBytes = sound.pesBytes - sound.ownBytes;
            if (!sound.fillsUp)
                sound.pesBytes = sound.ownBytes;
        }
        sound.ownBytes = -1;
        sound.pesDeclared = -1;
        sound.pesRead = 0;
    }
    const auto file = static_cast<int64_t>(m_curFileNum);
    const bool rest = pesStart || sound.counterFile == file || sound.counterFile == -1 ||
                      ((sound.pesDeclared < 0 || sound.pesRead < sound.pesDeclared) &&
                       (m_joinOneClock || counter == ((sound.lastCounter + 1) & 15)));
    if (rest && !pesStart && sound.counterFile != file && sound.counterFile != -1 && !m_joinOneClock &&
        sound.ownBytes < 0)
        sound.ownBytes = sound.pesBytes;
    sound.counterFile = file;
    sound.lastCounter = counter;
    if (!rest)
        m_joinDrop[pid] = 1;  // to its next PES, which decides anew (keepJoinSound)
}

// Whether the PES begins with a frame that stands on its own: an AC-3 frame, a DTS core or, as each of its packets has
// a header, LPCM. Not one that belongs to the frame before it, as an extension of DTS-HD in a track with cores
// (dtsCore), a dependent E-AC-3 frame or a TrueHD unit.
static bool beginsOwnFrame(const StreamType type, const uint8_t* data, const uint8_t* end, const bool dtsCore)
{
    if (data == nullptr || end - data < 6)
        return false;
    if (type == StreamType::AUDIO_LPCM)
        return true;
    if (data[0] == 0x0B && data[1] == 0x77)
        return (data[5] >> 3) <= 10 || (data[2] >> 6) != 1;  // bsid above 10 is E-AC-3, whose strmtyp 1 is dependent
    if (!dtsCore && data[0] == 0x64 && data[1] == 0x58 && data[2] == 0x20 && data[3] == 0x25)
        return true;
    return beginsDtsCore(data, end);
}

// Whether a PES of the sound of a join of files is kept, decided where it starts.
//
// The audio readers count the frames they are given: the sound of a later file followed on from the end of the sound
// of the file before, not from where its own file starts it against its picture. A file whose sound starts later than
// its picture, or ends before it, put the sound of every file after it early. The sound of each later file now starts
// where its picture puts it, within half a frame (or half a PES of frames, or a millisecond): where the sound before
// ends earlier, the track's times have a gap there (takeTimeGaps), and where it ends later, the PES of the file that
// it overlaps are left out, as a reader that counts frames cannot go back. A file whose sound follows on from the
// sound before, as it does where a recording was split into files, is muxed as before.
bool TSDemuxer::keepJoinSound(const int pid, const StreamType type, const int64_t pts, const uint8_t* data,
                              const uint8_t* dataEnd, const int64_t pesPayload)
{
    soundGapRunsOn(pid, pts);
    JoinSound& sound = m_joinSound[pid];
    sound.dtsCore = sound.dtsCore || beginsDtsCore(data, dataEnd);
    m_joinSkip.erase(pid);
    m_joinSkipTime.erase(pid);
    // the PES as it is read, for the rest of it that the next file may carry (checkPesRest); a PES left out declares
    // nothing, and nothing of it is the rest of a PES handed on
    sound.pesDeclared = pesPayload;
    sound.pesRead = 0;
    // ** TRUEHD IS PLACED BY ITSELF. ** Its frames and units are taken one by one (TrueHdParts), and none of its PES is
    // left out here. What is noted of it below has its say in where the later files are laid (endJoinFile).
    const bool trueHd = type == StreamType::AUDIO_TRUE_HD;
    if (trueHd)
        placeTrueHdInJoin(pid, pts);
    if (sound.firstPts == -1)
    {
        if (m_curFileNum > m_joinFirstFile && sound.lastPes != -1 && m_joinVideoStart != -1 && m_joinBaseKnown)
        {
            // ** ACROSS A WRAP OF THE CLOCK AT THE JOINT. ** Where the clock of a recording wraps (every 26.5 hours)
            // between the first picture of the next file and its first sound, the two times were 2^33 ticks apart:
            // the sound was taken to start 26.5 hours after the sound before, a gap was put there, and its first
            // frame was written that far off. The start of the next file's video is taken in the period of the
            // clock its sound is in.
            const int64_t videoStart = pts - clockDelta(pts, m_joinVideoStart);
            int64_t due = pts - videoStart + m_joinBase;
            // A PES at the time of the last one of the file before carries the rest of the same frame (the
            // extension of a DTS-HD frame, the TrueHD unit after an AC-3 frame), as where a recording was split
            // into files: kept with it, and the time of the next one decides. Only where both files are on one
            // clock: files of their own clocks whose sound runs one frame past the picture, as a 60 s film with
            // 60.032 s of AC-3, have the first frame of the next file due where the last frame of the file before
            // starts. That frame was kept as the rest of the one before, and every frame after it with it: the
            // sound of each later file came a frame later than its picture, and over 8 files 224 ms.
            // Nor a whole frame of its own at the start of a clip of a playlist: both clips can hold the frame across
            // the joint, each with the same time.
            if (due == sound.lastPes && sound.pesBytes >= 0 && m_joinOneClock &&
                !(m_playlist && beginsOwnFrame(type, data, dataEnd, sound.dtsCore)))
                return true;
            // Where the sound before ends: the last PES of the file before may hold fewer frames than the others,
            // which for a sound of a constant bit rate its size tells, against the PES that gave the step. A PES
            // that a file split in the middle of a recording cut in two goes on at the start of this file, and that
            // part counts with it.
            if (sound.pesBytes >= 0)
            {
                int64_t lastLen = sound.sizedFrames && sound.stepBytes > 0
                                      ? sound.step * sound.pesBytes / sound.stepBytes
                                      : sound.step;
                // ** A FRAME CUT OFF AT THE END OF THE FILE IS NO SOUND. ** A file cut anywhere ends inside a frame,
                // which the reader leaves out, or makes one of with the start of the next file. Its part was counted
                // as sound: the sound of the next file came up to a frame early, and after a gap its first frame came
                // in front of the gap. Only the whole frames count, where the PES holds frames of one size.
                // Where the end of another PES follows it, the whole frames of that one are sound as well: behind the
                // cut frame the reader finds the next one.
                //
                // ** UNLESS ITS PART WAS COUNTED, WHICH THE READER IS TOLD. ** MPEG audio whose PES do not begin at a
                // frame, as some broadcast recordings carry it, has no frames here that can be told apart: the part of
                // the cut frame is counted as sound, as before. Its reader fills the cut frame up with the first bytes
                // of the next file, and would take it for that file's first frame, as it does where the frame is left
                // out here: the sound of the next file would come up to a frame early. So it is told with the marks of
                // that file (PES_MARK_CUT_COUNTED), and takes the frame the cut one ran into for a loss.
                int64_t most = sound.step;
                sound.cutCounted = sound.offFrame;
                if (const int64_t size = sound.frameBytes;
                    !sound.pesWhole && size > 0 && sound.stepBytes >= size && sound.stepBytes % size == 0 &&
                    (sound.frameTicks == 0 ||
                     std::abs(sound.step - sound.stepBytes / size * sound.frameTicks) < sound.frameTicks / 2) &&
                    (sound.otherBytes > 0 || sound.pesShort || sound.pesBytes % size != 0))
                {
                    const int64_t frames = sound.pesBytes / size + (sound.fillsUp ? 0 : sound.otherBytes / size);
                    lastLen = sound.step * frames / (sound.stepBytes / size);
                    if (sound.otherBytes > 0)
                        most = lastLen;
                    sound.cutCounted = false;
                }
                // (nor is a PES of which the file holds the header only)
                else if (sound.pesShort && sound.pesBytes == 0 && sound.otherBytes == 0)
                    lastLen = 0;
                sound.end = sound.lastPes + (std::min)(lastLen, most);
                // ** THE FRAMES OF THE LAST PES OF AAC, COUNTED. ** AAC in ADTS has no constant bit rate, and its end
                // was taken as the last PES plus the shortest step between two PES: 2 frames, where a broadcast
                // recording carries AAC in PES of 2 to 12 frames. Where the joint was a gap, the sound of the next
                // file came late by the frames of that PES past the second, 64 ms for a last PES of 5 frames. The
                // whole frames of the PES, as its reader gets them, now tell where the sound before ends. A PES cut off
                // inside its first frame, behind the header, has none.
                if (const int64_t adts = adtsLength(sound.adtsPes); adts > 0 || (adts == 0 && !sound.pesWhole))
                    sound.end = sound.lastPes + adts;
                // ** PES OF DIFFERENT LENGTHS. ** On one clock, where the sound of this file is due after the last PES
                // of the file before by no more than the longest PES of the sound, that PES holds the frames up to
                // here: the sound goes on, without a gap. The end was the last PES plus the SHORTEST step, and AAC of
                // a broadcast recording comes in PES of 2 to 10 frames: a last PES of 9 frames left a gap of 8, and
                // the sound of each later file of the join came 170 ms later than its picture.
                if (m_joinOneClock && due > sound.end && due - sound.lastPes <= sound.longestStep)
                    sound.end = due;
                sound.pesBytes = -1;  // counted; the PES left out of this file count as nothing
            }
            // half a frame, but at least a millisecond: the end of TrueHD, whose units of under a millisecond come
            // in PES of their own and with the AC-3 frames of its core, is not known closer than that
            int64_t within = (std::max)(sound.step / 2, int64_t{90});
            // ** A PES OF SEVERAL FRAMES IS CUT AT THE FRAME. ** A PES was kept or left out whole, so where it holds
            // several frames, as AC-3 in the transport streams of some tools does (three, 96 ms), the sound of a
            // later file was up to half a PES off its picture: 32 ms early or late at alternate joints. Where the PES
            // begins with an AC-3 or E-AC-3 frame and holds a whole number of frames of that size, its frames are
            // taken one by one: those the sound before overlaps by more than half a frame are left out at the start
            // of the PES (m_joinSkip), and the next frame is due within half a frame. So is a PES of MPEG audio frames
            // of one size (layer II or III without padding): MP2 of a broadcast recording comes in PES of 5 frames,
            // and its sound after a joint was up to 2 frames (48 ms) off its picture.
            const bool ac3 = type == StreamType::AUDIO_AC3 || type == StreamType::AUDIO_EAC3 ||
                             type == StreamType::AUDIO_EAC3_SECONDARY || type == StreamType::AUDIO_EAC3_ATSC;
            const bool mpegAudio = type == StreamType::AUDIO_MPEG1 || type == StreamType::AUDIO_MPEG2;
            const int frameBytes = data == nullptr ? 0
                                   : ac3           ? AC3Codec::frameSizeAt(data, dataEnd)
                                   : mpegAudio     ? mpegAudioFrameSize(data, dataEnd)
                                                   : 0;
            const int64_t frames =
                frameBytes > 0 && pesPayload > 0 && pesPayload % frameBytes == 0 ? pesPayload / frameBytes : 0;
            if (frames >= 2 && sound.step > 0 && sound.step % frames == 0)
            {
                const int64_t frameLen = sound.step / frames;
                within = (std::max)(frameLen / 2, int64_t{90});
                int64_t skip = 0;
                while (skip < frames && due + skip * frameLen + within < sound.end) ++skip;
                if (skip == frames)
                {
                    sound.pesDeclared = 0;
                    return false;
                }
                if (skip > 0)
                {
                    m_joinSkip[pid] = skip * frameBytes;
                    m_joinSkipTime[pid] = skip * frameLen;
                    due += skip * frameLen;
                }
            }
            if (due + within < sound.end)
            {
                if (trueHd)
                    return true;
                sound.pesDeclared = 0;
                return false;
            }
            // within that the sound goes on where the sound before ends: the times of this file's sound are that
            // much off, which the next joint takes into account, so that it cannot add up over many files
            const int64_t gap = due - sound.end;
            sound.shift = -gap;
            if (sound.step > 0 && gap > within)
            {
                sound.shift = 0;
                if (!trueHd)
                {
                    m_joinGaps[pid].emplace_back((sound.end - sound.origin) * 100000 / 9, gap * 100000 / 9);
                    LTRACE(LT_INFO, 2,
                           "The sound of track " << pid << " in file " << m_curFileNum + 1 << " of the join starts "
                                                 << (gap + 45) / 90 << " ms after the sound before it ends: it starts "
                                                 << "after a gap, with its picture.");
                }
            }
            sound.onTimeline = m_joinBase - videoStart + sound.shift;
        }
        sound.firstPts = pts;
    }
    // ** AND A PAUSE INSIDE A FILE OF THE JOIN GOES ON AT ITS OWN TIME TOO. ** As for the sound of one file
    // (noteSoundGap): where the sound of a file pauses for more than 10 seconds while its picture goes on, the track's
    // times have a gap there. It was looked for in the first file of one only, so in a join the sound after such a
    // pause came straight after the sound before it, up to a minute early. The pause is put where the sound before it
    // ends on the timeline of the join: the reader of the track counts from the first frame of the file that has its
    // first sound, and from the start of each later file, where the joint put it (onTimeline).
    int64_t end = 0;
    if (const int64_t pause = soundPause(pid, pts, end, trueHd); pause > 0)
    {
        if (sound.origin != -1 && sound.onTimeline == INT64_MIN)
            THROW(ERR_SOURCE, "Track " << pid << " in file " << m_curFileNum + 1 << " of the join has no data for "
                                       << (pause + 45) / 90
                                       << " ms while the picture goes on, and where its sound after that comes "
                                          "cannot be told: a file of the join before it has no picture to put its "
                                          "sound against. Mux the files of the join one by one.")
        int64_t at = sound.origin == -1 ? end - sound.firstPts : end + sound.onTimeline - sound.origin;
        if (trueHd)
        {
            TrueHdTrack& track = trueHdTrack(pid);
            at = track.clock == -1 ? onJoinLine(end, m_linePictures) - onJoinLine(sound.firstPts, track.firstRead)
                                   : clockDelta(onJoinLine(end, m_linePictures), track.clock) + track.offset;
            track.parts.pause(pause);
        }
        else
            m_joinGaps[pid].emplace_back(at * 100000 / 9, pause * 100000 / 9);
        LTRACE(LT_INFO, 2,
               "Track " << pid << " in file " << m_curFileNum + 1 << " of the join has no data from "
                        << floatToTime(static_cast<double>(at) / 90000.0) << " for " << (pause + 45) / 90
                        << " ms, while the picture goes on: its sound goes on after a gap, at its own time.");
    }
    // the PES of one time are one frame, as a DTS-HD frame and its extension
    if (pts != sound.prevPts)
    {
        sound.pauses.note(pts);
        if (sound.prevPts != -1 && pts > sound.prevPts && (sound.step <= 0 || pts - sound.prevPts < sound.step))
        {
            sound.step = pts - sound.prevPts;
            sound.stepBytes = sound.pesBytes;
        }
        if (sound.prevPts != -1 && pts > sound.prevPts && pts - sound.prevPts < 90000)
            sound.longestStep = (std::max)(sound.longestStep, pts - sound.prevPts);
        sound.pesBytes = 0;
        sound.frameBytes = soundFrameSize(type, data, dataEnd);
        sound.frameTicks = ac3FrameTicks(data, dataEnd);
        sound.offFrame = (type == StreamType::AUDIO_MPEG1 || type == StreamType::AUDIO_MPEG2) && data != nullptr &&
                         dataEnd - data >= 2 && (data[0] != 0xFF || (data[1] & 0xE0) != 0xE0);
        sound.adtsPes.clear();
    }
    sound.prevPts = pts;
    sound.sizedFrames = type == StreamType::AUDIO_AC3 || type == StreamType::AUDIO_DTS ||
                        type == StreamType::AUDIO_MPEG1 || type == StreamType::AUDIO_MPEG2 ||
                        type == StreamType::AUDIO_LPCM;
    sound.adts = type == StreamType::AUDIO_AAC;
    sound.fillsUp = sound.adts || type == StreamType::AUDIO_MPEG1 || type == StreamType::AUDIO_MPEG2;
    m_joinSoundPid[pid] = 1;
    if (sound.lastPts == -1 || pts > sound.lastPts)
        sound.lastPts = pts;
    return true;
}

TSDemuxer::TrueHdTrack& TSDemuxer::trueHdTrack(const int pid)
{
    const auto [track, isNew] = m_trueHd.try_emplace(pid, TrueHdTrack{TrueHdParts(pid, m_rawSound)});
    if (const auto kept = m_trueHdKept.find(pid); isNew && kept != m_trueHdKept.end())
        track->second.parts.setKept(kept->second.first, kept->second.second);
    return track->second;
}

// How often the clock of a video track went on elsewhere, as the stream says
int64_t TSDemuxer::clockStarts(const int pid) const
{
    const auto of = [this](const int p)
    {
        const auto d = m_discontinuityOfPid.find(p);
        return d != m_discontinuityOfPid.end() ? static_cast<int64_t>(d->second) : 0;
    };
    return of(pid) + (m_pmt.pcr_pid != pid ? of(m_pmt.pcr_pid) : 0);
}

int64_t TSDemuxer::takePicture(PictureLine& line, const int pid, const int64_t dts, const int64_t pts,
                               const bool hasDts)
{
    const int64_t starts = clockStarts(pid);
    const auto [seen, isNew] = m_clockStartsSeen.try_emplace(pid, starts);
    const bool anew = !isNew && seen->second != starts;
    seen->second = starts;
    const int64_t onLine = line.take(dts, pts, hasDts, anew, ++m_linePictures);
    // (the times of the pictures after a loss are told to the reader: noteVideoLoss)
    if (const auto loss = m_videoLoss.find(pid); loss != m_videoLoss.end() && loss->second.follow != -1)
        line.keepLast();
    return onLine;
}

PictureLine* TSDemuxer::lineOf(const int pid)
{
    if (!isJoinOfFiles())
        return pid == m_firstVideoPid ? &m_pictureLine : nullptr;
    const auto video = m_joinVideoOfPid.find(pid);
    return video != m_joinVideoOfPid.end() ? &video->second.line : nullptr;
}

void TSDemuxer::closeHole(const int pid, const int64_t from, const int64_t to, const int64_t length, const bool clean)
{
    if (PictureLine* const line = lineOf(pid); line != nullptr)
        line->closeHole(from, to, length, clean);
}

// The line of the video the file being read is laid by; nullptr: no picture of it yet
const PictureLine* TSDemuxer::joinLine() const
{
    auto video = m_joinVideoOfPid.find(m_joinLaidPid);
    if (m_joinLaidPid < 0 || video == m_joinVideoOfPid.end() || video->second.fileDts.first == -1)
        video = m_joinVideoOfPid.find(m_firstVideoPid);
    return video != m_joinVideoOfPid.end() ? &video->second.line : nullptr;
}

// A time of TrueHD in the file being read as the pictures beside it are on their line: where the clock jumps inside a
// file of a join, the pictures follow on from the last one before the jump.
int64_t TSDemuxer::onJoinLine(const int64_t pts, const int64_t read) const
{
    const PictureLine* const line = joinLine();
    return line != nullptr ? line->place(pts, read, clockDelta) : pts;
}

void TSDemuxer::SoundPauses::note(const int64_t pts)
{
    static constexpr size_t MOST = 4096;
    static constexpr int64_t LEAST = 4500;  // the steps of PES of a few frames each are not alike
    const int64_t on = pts - last;
    if (last != -1 && step > 0 && on > (std::max)(step + step / 2, LEAST) && list.size() < MOST)
        list.emplace_back(last, pts);
    if (last != -1 && on > 0 && (step <= 0 || on < step))
        step = on;
    last = pts;
}

void TSDemuxer::SoundPauses::clear()
{
    list.clear();
    last = -1;
}

int64_t TSDemuxer::SoundPauses::missingIn(const int64_t from, const int64_t to) const
{
    for (const auto& pause : list)
    {
        const int64_t start = (std::max)(clockDelta(pause.first, from), int64_t{0});
        const int64_t end = (std::min)(clockDelta(pause.second, from), clockDelta(to, from));
        if (2 * (end - start) >= clockDelta(to, from))
            return clockDelta(pause.second, pause.first) - step;
    }
    return 0;
}

// ** A PICTURE THAT IS NOT IN THE OUTPUT CLOSES NOTHING. ** Without it the other sounds follow on from each other over
// a hole in which they pause too. TrueHD goes on without a gap there where every sound of the file pauses, and by no
// more than what is missing of each of them.
void TSDemuxer::closeHolesBySound(const int pid, PictureLine& line) const
{
    if (pid >= 0 && pid < 8192 && m_acceptedPidCache[pid])
        return;
    line.closeHolesBy(
        [this](const int64_t from, const int64_t to)
        {
            int64_t least = INT64_MAX;
            const auto add = [&](const SoundPauses& pauses)
            {
                if (pauses.last != -1)
                    least = (std::min)(least, pauses.missingIn(from, to));
            };
            if (isJoinOfFiles())
                for (const auto& [soundPid, sound] : m_joinSound) add(sound.pauses);
            else
                for (const auto& [soundPid, track] : m_trueHd) add(track.pauses);
            return least == INT64_MAX ? 0 : least;
        });
}

// The file of a join that ends is known by its picture (fileFirst: its first decoding time): where the TrueHD tracks
// that begin in it start on the line of the pictures, by the time their reader starts at
void TSDemuxer::startTrueHdTracks(const int64_t fileFirst)
{
    const PictureLine* const line = joinLine();
    for (auto& [pid, track] : m_trueHd)
    {
        const auto sound = m_joinSound.find(pid);
        if (track.origin != TrueHdParts::NO_TIME || track.file != static_cast<int64_t>(m_curFileNum) ||
            sound == m_joinSound.end())
            continue;
        const auto start = m_firstPtsTime.find(pid);
        const int64_t first = start != m_firstPtsTime.end() ? start->second : sound->second.firstPts;
        track.origin = clockDelta(onJoinLine(first, track.firstRead), fileFirst) + m_joinBase - m_trueHdLess;
        if (line != nullptr)
            track.origin -= line->closedHoles(first, track.firstRead, clockDelta);
    }
}

// Where the picture the file being read begins with is from the start of the track. A damaged time makes the files
// before look longer by a period of the clock: it is taken in the period that is nearest to the end of the track.
void TSDemuxer::setOffset(TrueHdTrack& track, const int64_t offset)
{
    const int64_t gap = offset - track.parts.endTicks();
    track.offset = offset - (gap - clockDelta(gap, 0));
}

// The first time shown of the clip being read; -1: not known
int64_t TSDemuxer::firstPictureOfClip() const
{
    int64_t shown = -1;
    if (m_curFileNum < m_joinFiles.size() && m_firstVideoPid != -1)
        if (const std::string name = unquoteStr(m_joinFiles[m_curFileNum]); !isStreamFile(name))
            (void)fileVideoStart(name, m_firstVideoPid, nullptr, &shown);
    return shown == -1 && m_curFileNum < m_clipTimes.size() ? m_clipTimes[m_curFileNum].first : shown;
}

// A clip of a playlist that is cut ends: where a track that begins in it starts on the timeline, by its first picture
void TSDemuxer::endTrueHdClip()
{
    for (auto& [pid, track] : m_trueHd)
        if (track.begins)
        {
            int64_t picture = m_firstVideoPTS;
            if (picture == -1 && m_curFileNum < m_clipTimes.size())
                picture = m_clipTimes[m_curFileNum].first;
            const auto first = m_firstPtsTime.find(pid);
            track.start =
                m_trueHdLen + (picture != -1 && first != m_firstPtsTime.end() ? clockDelta(first->second, picture) : 0);
            track.begins = false;
        }
}

// How much later TrueHD goes on after the clip, whose length is this by the times of its first and last picture. That
// can be far off where one of the two is damaged or the clock jumps between them.
int64_t TSDemuxer::trueHdClipLength(const int64_t length) const
{
    const int64_t onLine = m_pictureLine.length();
    if (onLine == -1 || !m_pictureLine.jumps())
        return length;
    const int64_t less = length - m_pictureLine.closed();
    return std::abs(less - onLine) <= 90000 && !m_pictureLine.firstDamaged() ? less : onLine;
}

// A PES of a TrueHD track in a join of files: each later file goes on where the join lays its picture (endJoinFile)
void TSDemuxer::placeTrueHdInJoin(const int pid, const int64_t pts)
{
    TrueHdTrack& track = trueHdTrack(pid);
    if (track.file != static_cast<int64_t>(m_curFileNum))
    {
        track.file = m_curFileNum;
        track.clock = -1;
        track.firstRead = m_linePictures;
        TrueHdParts::Start start;
        start.runsOn = m_trueHdRunsOn;
        if (m_curFileNum > m_joinFirstFile && track.origin != TrueHdParts::NO_TIME && m_joinVideoStart != -1 &&
            m_joinBaseKnown)
        {
            start.placed = true;
            track.clock = m_joinVideoStart;
            setOffset(track, m_joinBase - m_trueHdLess - track.origin);
        }
        track.parts.beginFile(start, static_cast<int>(m_curFileNum) + 1);
    }
    track.parts.beginPes(track.clock == -1 ? TrueHdParts::NO_TIME : clockDelta(pts, track.clock) + track.offset);
}

// A PES of a TrueHD track in a playlist that is cut: false where it lies outside of the part
bool TSDemuxer::placeTrueHdInPart(const int pid, const ClipPart* part, const int64_t pts)
{
    TrueHdTrack& track = trueHdTrack(pid);
    track.pauses.note(pts);
    const bool begins = track.file != static_cast<int64_t>(m_curFileNum);
    if (part == nullptr)  // the clip is played whole, beside others that are cut
    {
        if (begins)
        {
            track.file = m_curFileNum;
            track.clock = track.start != TrueHdParts::NO_TIME ? firstPictureOfClip() : -1;
            track.begins = track.start == TrueHdParts::NO_TIME;
            TrueHdParts::Start start;
            start.placed = track.clock != -1;
            if (start.placed)
                setOffset(track, m_trueHdLen - track.start);
            track.parts.beginFile(start, static_cast<int>(m_curFileNum) + 1);
        }
        track.parts.beginPes(track.clock == -1 ? TrueHdParts::NO_TIME : clockDelta(pts, track.clock) + track.offset);
        return true;
    }
    // a PES can hold more than one unit, and in a raw file the units after the end make up for the gap at the start
    constexpr int64_t REACH = 90000 / 4;
    constexpr int64_t AHEAD = 10 * 90000;  // how far the sound of a clip can come before its picture
    if (clockDelta(pts, part->firstShown()) < (part->startCut ? -REACH : -AHEAD) ||
        (part->endPts >= 0 && clockDelta(pts, part->shownEnd) > REACH))
        return false;
    if (begins)
    {
        track.file = m_curFileNum;
        TrueHdParts::Start start;
        start.placed = part->startCut || track.start != TrueHdParts::NO_TIME;
        start.runsOn = part->continuesPrevious;
        track.clock = part->firstShown();
        if (track.start == TrueHdParts::NO_TIME)
            track.start = m_trueHdLen + (part->startCut ? 0 : clockDelta(pts, track.clock));
        setOffset(track, m_trueHdLen - track.start);
        if (part->startCut)
            start.from = track.offset;
        if (part->endPts >= 0)
            start.until = clockDelta(part->shownEnd, track.clock) + track.offset;
        start.endsByTimes = m_rawSound && part->continuedByNext;
        track.parts.beginFile(start, static_cast<int>(m_curFileNum) + 1);
    }
    track.parts.beginPes(clockDelta(pts, track.clock) + track.offset);
    return true;
}

// Returns the bytes handed on
int64_t TSDemuxer::handOnTrueHd(const int pid, TrueHdTrack& track, const bool all, MemoryBlock& out)
{
    int64_t& handed = m_handedBytes[pid];
    const int64_t before = handed;
    track.parts.handOn(all, before,
                       [&](const uint8_t* data, const size_t size)
                       {
                           out.append(data, size);
                           handed += static_cast<int64_t>(size);
                       });
    return handed - before;
}

int64_t TSDemuxer::takeDamagedBytes(const int pid)
{
    const auto track = m_trueHd.find(pid >= 0x10000 ? pid >> 16 : pid);
    return track == m_trueHd.end() ? 0 : track->second.parts.takeDamagedBytes();
}

std::vector<AbstractDemuxer::FramePlace> TSDemuxer::takeFramePlaces(const int pid)
{
    const auto track = m_trueHd.find(pid >= 0x10000 ? pid >> 16 : pid);
    return track == m_trueHd.end() ? std::vector<FramePlace>() : track->second.parts.takePlaces();
}

// ** A SOUND TRACK THAT STOPS FOR A WHILE GOES ON AT ITS OWN TIME. ** The audio readers count the frames they are
// given, so where a track of one file has no packets for a while, as a commentary or a second language that drops
// out for a minute of a recording, its sound after that came straight after the sound before: a minute early against
// the picture, to its end. Where the next PES comes more than GAP_MIN after the one before while the first video goes
// on without a jump of its own time and is near the time the sound comes back at, the track's times have a gap there
// (takeTimeGaps), as at a joint of a join. A jump of the picture's time too is a discontinuity of the clock, which is
// left as it was; a shorter pause, and data lost from a track, go by the PES marks below.
// ** THE SOUND OF A RECORDING SPLIT INTO FILES IS ONE SOUND. ** The pauses and the PES marks of the sound are looked
// for in each file of a join on its own, and the first mark of a later file measures the clock anew: where data of the
// track was lost shortly before or after the joint, the reader had not yet moved its clock on to the PES time after
// the loss, and the new measure took the sound as it stood then: the sound after the joint stayed early by that loss,
// 32 to 96 ms, where the same recording in one file has it at its own time. Where the first PES of the track in the
// next file comes no earlier than its last PES in the file before and within a second of it, the two files are on one
// clock: the sound goes on with the gap search and the marks of the file before, as in one file. The first PES of the
// track in a file decides; a file of its own clock is looked at on its own, as before.
void TSDemuxer::soundGapRunsOn(const int pid, const int64_t pts)
{
    const auto before = m_soundGapBefore.find(pid);
    if (before == m_soundGapBefore.end())
        return;
    if (const auto now = m_soundGap.find(pid); now == m_soundGap.end() || now->second.origin == -1)
        if (before->second.origin != -1 && pts >= before->second.prev && pts - before->second.prev <= 90000)
            m_soundGap[pid] = before->second;
    m_soundGapBefore.erase(before);
}

void TSDemuxer::noteSoundGap(const int pid, const int64_t pts, const bool cutPart, const StreamType type,
                             const bool pauses, const bool damagedPes)
{
    soundGapRunsOn(pid, pts);
    if (m_reframedPid[pid] || !countsFrames(type))
        m_soundTimes.lossKnown(pid, true);  // (takes no marks: its reader counts on after a loss)
    // ** AND SOUND AFTER LOST DATA GOES ON AT THE TIME OF ITS PES. ** Where packets of a track are lost, or its frames
    // are damaged so that the reader leaves them out, as on a damaged disc or in a recording with drop-outs, the
    // reader counted on from the frames it had, and all the sound after the loss came early by as much as was lost:
    // 1 s of a track's packets gone, and the sound ran 1 s ahead of its picture to the end. A gap of less than
    // GAP_MIN was left as it was. Each PES of a track whose frames the reader counts now hands on its time, placed by
    // the data as a pause is (a PES mark, SimplePacketizerReader::applyPesMark): the reader moves its clock on to it,
    // only forward, where it left bytes out since the last mark it took, or where the track's packets went missing by
    // the continuity counter (a hole). Elsewhere the reader only measures how its count stands to the PES times, so a
    // stream whose PES times wander against its frames is muxed as before. A mark is handed on only where its PES
    // time can be trusted: not from a packet marked as damaged (transport_error_indicator), and near the picture's
    // time, at about the distance from it the last mark had. Where the clock went on anew (a declared discontinuity,
    // a jump of the picture's time), or the picture lost packets too and its reader does not take up the loss itself
    // (one that counts its pictures, so after such a loss the picture comes early as the sound does), the reader only
    // measures anew, and the sound stays with the picture. H.264, HEVC, MPEG-2, VC-1 and VVC go on at their own time
    // after a loss of theirs (noteVideoLoss), and the sound with them at its own.
    // ** IN EVERY FILE OF A JOIN AND EVERY CLIP OF A PLAYLIST. ** The marks were taken in one file only, as for a
    // pause, and the sound after a loss in the second file of a join, a later clip of a playlist or a part it cuts
    // came early by the loss with no word. A mark is set against the PES times of its own file, so each file, clip
    // and part takes them on its own clock, taken anew at its first mark; a pause keeps its rule (soundPause).
    // pauses: whether a pause of more than GAP_MIN is a gap (the PMT names the codec); a track whose codec only a
    // descriptor names (a DVB recording) takes PES marks, and its pauses of more than GAP_MIN stay as they were.
    // ** AND AFTER WHOLE PES LOST WHERE THE PICTURE LOST PACKETS. ** Where every packet of a stretch of the file is
    // gone, a track can lose whole PES in a number of packets its continuity counter does not show: the sound after
    // it came early by it, while the picture goes on at its own time after its loss. A mark after packets of the
    // picture went missing by the picture's counter says so (PES_MARK_PICTURE_LOSS), and the reader goes on at the PES
    // time there, where it stands higher above the count than at the recent measures but the last, and once the
    // picture went on at its own time, by about as much (SimplePacketizerReader::applyPesMark). A pause of less than
    // GAP_MIN closes up, and so does such a loss where the picture lost nothing.
    SoundGap before = m_soundGap[pid];
    int64_t end = 0;
    int64_t pause = soundPause(pid, pts, end, type == StreamType::AUDIO_TRUE_HD);
    // ** AND FROM THE FIRST PES OF A FILE. ** The first PES of a track in one file took no mark, as its own clock only
    // began there (soundPause), and the reader measured first at the PES after it: a loss in or right after the first
    // PES was taken into that measure, and the sound came early by it to the end, where the same file in a join had
    // it at its own time. The first PES takes a mark too now.
    if (before.origin == -1)
        before = m_soundGap[pid];
    if (!pauses)
        pause = 0;
    if (pause <= 0)
    {
        SoundGap& now = m_soundGap[pid];
        // a time other than the last mark's (not after the PES before: a damaged time far ahead, which takes no
        // mark, would hold off every mark after it); more than 1 s before it is a clock that went back, measured anew,
        // and less is the time after a damaged one, which the reader compares with it
        if (!m_reframedPid[pid] && countsFrames(type) && before.origin != -1 && pts != now.markPts && !damagedPes &&
            nearPicture(pid, pts))
        {
            const bool wentBack = now.markPts != INT64_MIN && pts < now.markPts - 90000;
            const auto lostOf = [this](const int p)
            {
                const auto d = m_damage.find(p);
                return d != m_damage.end() ? d->second.lost : 0;
            };
            const auto discOf = [this](const int p)
            {
                const auto d = m_discontinuityOfPid.find(p);
                return d != m_discontinuityOfPid.end() ? d->second : 0;
            };
            // a loss of the track: packets missing by the continuity counter since the last mark (which does not see
            // 16 of them); bytes the reader left out, it counts itself. Of AAC in LATM the reader is given whole
            // frames: the bytes the converter let go or stepped over count as such a loss.
            const auto latm = m_latm.find(pid);
            const int64_t lostPackets = lostOf(pid) + (latm != m_latm.end() ? latm->second.droppedBytes() : 0);
            // the picture lost packets too, by the first video's continuity counter or a hole in its decoding times.
            // A video reader that counts its pictures, of a codec whose reader does not take up the loss itself
            // (noteVideoLoss), comes early after such a loss as the sound did: the sound stays with it, as before, and
            // the reader only measures anew. H.264, HEVC, MPEG-2, VC-1 and VVC go on at their own time after a loss
            // their counter shows, and so does the sound.
            const PictureRef picture = pictureOf(pid);
            const auto firstVideo = m_pmt.pidList.find(picture.pid);
            const bool videoOnTime = firstVideo != m_pmt.pidList.end() &&
                                     takesLossMarks(firstVideo->second.m_streamType) && !m_reframedPid[picture.pid];
            const int64_t videoLoss = picture.pid != -1 ? (videoOnTime ? 0 : lostOf(picture.pid)) + picture.holes : 0;
            const int videoJumps = picture.jumps;
            // a discontinuity of the clock the stream declares, on the track's own PID, the PCR PID of the program map
            // (of a multiplex, the last read: one of its programs) or the first video's, or a jump of the picture's
            // own time: the reader measures anew there and moves nothing
            int64_t disc = discOf(pid) + (m_pmt.pcr_pid != pid ? discOf(m_pmt.pcr_pid) : 0);
            if (picture.pid != -1 && picture.pid != pid && picture.pid != m_pmt.pcr_pid)
                disc += discOf(picture.pid);
            // the distance of the sound from the picture moved by more than 1 s since the last mark: the PES time is
            // not the time the sound goes on at (a damaged one), and no mark is handed on. Where it stays so for three
            // PES, the distance is a new one (an undeclared jump of the sound's own clock): the reader measures anew.
            // While the first video is inside a loss its reader takes up (its packets went missing since its last PES,
            // whose time is the latest the picture has), that time says nothing of where the picture goes on: the
            // distance is neither checked nor kept then.
            const int64_t fromPicture = picture.pid != -1 ? pts - picture.prev : 0;
            const auto pictureBefore = m_videoLoss.find(picture.pid);
            const bool pictureInLoss =
                videoOnTime && pictureBefore != m_videoLoss.end() && lostOf(picture.pid) > pictureBefore->second.lost;
            // ** AND WHERE THE PICTURE'S PACKETS COME BACK AFTER THE SOUND'S. ** Where every packet of a stretch was
            // lost and the sound's packets come back first, the sound's step after the loss stood against the old time
            // of the picture: a mark there took the step into its measure, and three more were a new distance, and the
            // sound stayed early by the loss while the picture went on at its own time. A PES whose sound stands more
            // than half a second further ahead of the picture than at the last mark takes no mark either now, and
            // counts for a new distance only where a PES of the picture came since the track's PES before.
            const bool pictureSincePes = picture.pid == -1 || m_videoPesRead != now.videoPesAtPes;
            now.videoPesAtPes = m_videoPesRead;
            const int64_t distanceMoved = now.markFromPicture != INT64_MIN ? fromPicture - now.markFromPicture : 0;
            if (!pictureInLoss && (std::llabs(distanceMoved) > 90000 || distanceMoved > 45000) &&
                (!pictureSincePes || ++now.farFromPicture < 3))
                return;
            const bool newDistance = !pictureInLoss && now.farFromPicture >= 3;
            if (!pictureInLoss)
            {
                now.farFromPicture = 0;
                now.markFromPicture = fromPicture;
            }
            // (the first mark of a later file of a join or clip of a playlist, or of a part a playlist cuts, measures
            // the clock of its own file anew: the sound of the one before ends where it ends)
            const bool fileStart = now.markPts == INT64_MIN && (m_curFileNum > 0 || cutPart);
            bool newClock = disc != now.markDisc || videoJumps != now.markVideoJumps ||
                            videoLoss != now.markVideoLoss || newDistance || wentBack || fileStart;
            const bool hole = lostPackets > now.markLost;
            // packets of the picture missing by its own counter since the last mark of this track, where its reader
            // goes on at its own time after the loss: the sound may have lost whole PES there in a number of packets
            // its counter does not show, and the reader looks at how the PES time stands (PES_MARK_PICTURE_LOSS)
            const int64_t pictureLost = videoOnTime ? lostOf(picture.pid) : 0;
            const bool pictureSign = pictureLost > now.markPictureLost && picture.pid == now.markPicturePid;
            // a PES of the picture since the last mark (any without a picture): a loss of the picture shows in its
            // next PES, so the sound does not move before one came
            const bool videoSeen = picture.pid == -1 || m_videoPesRead != now.markVideoPes;
            now.markVideoPes = m_videoPesRead;
            newClock = readerAfterLoss(pid, now, pts, picture.pid, newClock, hole, pictureSign, videoSeen);
            // the frames of a PES left out at a joint of a join (keepJoinSound): the first frame handed on, which the
            // mark is placed at, comes that much after the PES time
            const auto skipped = m_joinSkipTime.find(pid);
            const int64_t markPts = pts + (skipped != m_joinSkipTime.end() ? skipped->second : 0);
            // (on every mark, the picture's PID and its count of packets missing so far: with the sign, the losses of
            // the picture since the mark before are those between the count there and this one; clamped as the
            // picture's own marks clamp it, noteVideoLoss)
            const int64_t sign =
                (pictureSign ? PES_MARK_PICTURE_LOSS : 0) +
                (picture.pid > 0 ? picture.pid * PES_MARK_PICTURE_PID +
                                       (std::min)(pictureLost, (INT64_C(1) << 27) - 1) * PES_MARK_PICTURE_COUNT
                                 : 0);
            if (pictureSign)
            {
                const int64_t read =
                    pictureBefore != m_videoLoss.end() ? pictureBefore->second.last.dts + (pictureInLoss ? 1 : 0) : 0;
                if (!newClock)  // (else its reader measures anew, and closes the step)
                    m_soundTimes.pictureLost(pid, pts, now.markPictureRead, read);
                now.markPictureRead = read;
            }
            if (hole && !newClock && now.markPts != INT64_MIN && now.markPts < pts)
                m_soundTimes.soundLost(pid, now.markPts, pts);
            // (whether the part of the frame cut off at the end of the file before was counted as its sound,
            // keepJoinSound)
            const auto joined = m_joinSound.find(pid);
            const bool cutCounted = joined != m_joinSound.end() && joined->second.cutCounted;
            m_soundJumps[pid].push_back(TimeJump{m_handedBytes[pid], (markPts - before.origin) * 100000 / 9,
                                                 (newClock ? PES_MARK_NEW_CLOCK
                                                  : hole   ? PES_MARK_HOLE
                                                           : 0) |
                                                     (videoSeen ? PES_MARK_VIDEO : 0) |
                                                     (cutCounted ? PES_MARK_CUT_COUNTED : 0) | sign,
                                                 PES_MARK});
            now.markPts = pts;
            now.markLost = lostPackets;
            now.markDisc = disc;
            now.markVideoJumps = videoJumps;
            now.markVideoLoss = videoLoss;
            now.markPictureLost = pictureLost;
            now.markPicturePid = picture.pid;
        }
        return;
    }
    {
        // A join of files looks for it in each file (keepJoinSound). The sound of a later clip of a playlist, and of a
        // clip a playlist cuts, is not put against its picture: it follows on from the sound handed on before it, so
        // where the sound after the pause comes is not known. It came straight after the sound before the pause.
        if (m_curFileNum > 0 || cutPart)
            THROW(ERR_SOURCE, "Track " << pid << " has no data for " << (pause + 45) / 90 << " ms in clip "
                                       << m_curFileNum + 1
                                       << " of the playlist while the picture goes on, and where its sound after "
                                          "that comes cannot be told in a playlist that plays a part of a clip: "
                                          "tsMuxeR puts such a pause at its own time in one file or in a join of "
                                          "whole files only. Mux the playlist with --playlist-clips=whole, or its "
                                          "clips as a join of their files.")
        const int64_t origin = m_soundGap[pid].origin;
        // placed by the data where the bytes of the track are counted (applyTimeJumps): the PES after the pause
        // begins at the byte handed on next
        if (!m_reframedPid[pid])
            m_soundJumps[pid].push_back(TimeJump{m_handedBytes[pid], (pts - origin) * 100000 / 9,
                                                 (end - origin) * 100000 / 9, pause * 100000 / 9});
        else
            m_joinGaps[pid].emplace_back((end - origin) * 100000 / 9, pause * 100000 / 9);
        if (!m_quietPauses)
            LTRACE(LT_INFO, 2,
                   "Track " << pid << " has no data from " << floatToTime(static_cast<double>(end - origin) / 90000.0)
                            << " for " << (pause + 45) / 90
                            << " ms, while the picture goes on: its sound goes on after a gap, at its own time.");
    }
}

// A sound PES time a reader may go on at: within 5 s of the decoding time of the PES before of the video of its
// program (pictureOf), as a pause comes back (soundPause). Without video any time is; the sound of a program without
// video, beside one with, takes none.
// ** OF ANY PROGRAM OF A MULTIPLEX. ** Only the program of the file's first video was looked at: the sound of another
// program of a recording of several took no mark, and came early by what it lost while its picture now goes on at
// its own time.
bool TSDemuxer::nearPicture(const int pid, const int64_t pts) const
{
    if (m_firstVideoPid == -1)
        return true;
    const PictureRef picture = pictureOf(pid);
    return picture.pid != -1 && picture.prev != -1 && std::llabs(pts - picture.prev) < 5 * 90000;
}

TSDemuxer::PictureRef TSDemuxer::pictureOf(const int pid) const
{
    PictureRef ref;
    if (m_firstVideoPid == -1)
        return ref;
    const auto sound = m_pmt.pidList.find(pid);
    const auto video = m_pmt.pidList.find(m_firstVideoPid);
    if (sound == m_pmt.pidList.end() || video == m_pmt.pidList.end() ||
        sound->second.m_programNumber == video->second.m_programNumber)
    {
        ref.pid = m_firstVideoPid;
        ref.prev = m_gapVideoPrev;
        ref.holes = m_videoHoles - m_videoHolesCovered;
        ref.jumps = m_videoJumps - m_videoJumpsCovered;
        return ref;
    }
    const auto own = m_programVideoPid.find(sound->second.m_programNumber);
    if (own == m_programVideoPid.end())
        return ref;
    const auto clock = m_programPicture.find(own->second);
    if (clock == m_programPicture.end())
        return ref;
    ref.pid = own->second;
    ref.prev = clock->second.prev;
    ref.holes = clock->second.holes - clock->second.holesCovered;
    ref.jumps = clock->second.jumps - clock->second.jumpsCovered;
    return ref;
}

bool TSDemuxer::takesLossMarks(const StreamType type)
{
    return type == StreamType::VIDEO_H264 || type == StreamType::VIDEO_H265 || type == StreamType::VIDEO_MPEG2 ||
           type == StreamType::VIDEO_MPEG1 || type == StreamType::VIDEO_VC1 || type == StreamType::VIDEO_H266;
}

// ** TIMES IN WHOLE MILLISECONDS. ** A transport stream made from a file whose times are in milliseconds keeps their
// rounding: its pictures step by 33 and 34 ms, no two steps in a row were even within 2 ticks, and no hole was found in
// it. Where the times lie on whole milliseconds the steps may differ by one.
void TSDemuxer::VideoLoss::noteTime(const int64_t pts)
{
    static constexpr int64_t TICKS_PER_MS = 90;
    if (pts % TICKS_PER_MS == phase)
        onPhase = (std::min)(onPhase + 1, 16);
    else if ((onPhase -= 4) <= 0)
    {
        phase = pts % TICKS_PER_MS;
        onPhase = 1;
    }
    const int64_t tolerance = onPhase >= 8 ? TICKS_PER_MS + 2 : 2;
    holes.setTolerance(tolerance);
    longHoles.setTolerance(tolerance);
}

int TSDemuxer::programOf(const int pid) const
{
    const auto stream = m_pmt.pidList.find(pid);
    return stream != m_pmt.pidList.end() ? stream->second.m_programNumber : -1;
}

// The next time of a picture, for the steps of its clock, and which sound of its program is still before them
void TSDemuxer::noteClockStep(const int pid, const int64_t pts)
{
    ClockSteps& steps = m_videoLoss[pid].steps;
    const auto change = steps.note(pts, m_curFileNum);
    if (change == ClockSteps::Change::None)
        return;
    const auto ofProgram = [&, program = programOf(pid)](const int sound) { return programOf(sound) == program; };
    if (change == ClockSteps::Change::Back)
        m_soundTimes.stepBack(steps.from, pts, steps.count, ofProgram);
    else
        m_soundTimes.noStep(steps.count, ofProgram);
}

// ** THE PICTURE AFTER LOST DATA GOES ON AT ITS OWN TIME. ** (MPEGStreamReader::addTimeJump) Where packets of a video
// track went missing by its continuity counter since its PES before, the time of that PES and of this one are handed
// on to the reader, placed by the data as a pause of the sound is, and the time of each later PES up to 10 s on, which
// the key picture that starts the next group commences in. Not where the stream declares a discontinuity of its clock,
// nor where the two times lie more than 10 s apart: the clock went on anew there. A PES time from a packet marked as
// damaged (transport_error_indicator) is handed on as one not to be trusted.
bool TSDemuxer::noteVideoLoss(const int pid, const int64_t pts, const int64_t dts, const bool damagedPes)
{
    VideoLoss& video = m_videoLoss[pid];
    const auto damage = m_damage.find(pid);
    const int64_t lost = damage != m_damage.end() ? damage->second.lost : 0;
    const auto discOf = [this](const int p)
    {
        const auto d = m_discontinuityOfPid.find(p);
        return d != m_discontinuityOfPid.end() ? d->second : 0;
    };
    const int64_t disc = discOf(pid) + (m_pmt.pcr_pid != pid ? discOf(m_pmt.pcr_pid) : 0);
    const int64_t at = m_handedBytes[pid];
    const auto mark = [&](const PesAt& pes, const int64_t kind, const bool trusted, const int64_t count)
    { markPicture(pid, pes, kind, trusted, count); };
    noteClockStep(pid, pts);
    video.noteLongStep(dts);
    const PesAt now{at, pts, dts, m_sourceRead, m_curFileNum, video.steps.count, video.steps.inFile};
    // where the clock goes on anew (a discontinuity declared, or a jump of more than 10 s), the reader is told: the
    // marks after it are on a clock of their own, and where the PES give no decoding time nothing else tells it
    // (MPEGStreamReader::otherClock)
    if (video.last.byte >= 0 && (disc != video.disc || std::llabs(pts - video.last.pts) > 10 * 90000))
        m_soundJumps[pid].push_back(TimeJump{at, 0, MPEGStreamReader::LOSS_MARK_CLOCK, PES_MARK});
    bool marked = false;
    video.pauses.add(now, dts,
                     !damagedPes && (video.last.byte < 0 || (video.trusted && disc == video.disc &&
                                                             std::llabs(pts - video.last.pts) <= 10 * 90000)),
                     lost > video.lost);
    if (video.last.byte >= 0 && lost > video.lost && disc == video.disc &&
        std::llabs(pts - video.last.pts) <= 10 * 90000)
    {
        const PesAt* first = std::find_if(std::begin(video.earlier), std::end(video.earlier),
                                          [](const PesAt& pes) { return pes.byte >= 0; });
        video.pauses.ask(first != std::end(video.earlier) ? first->byte : video.last.byte);
        markStep(pid, video.holes.runStep());
        // the PES before the loss, and the three before it: the reader measures how it stands against each
        for (const PesAt& pes : video.earlier)
            if (pes.byte >= 0 && std::llabs(pes.pts - video.last.pts) <= 10 * 90000)
                mark(pes, MPEGStreamReader::LOSS_MARK_BEFORE, true, 0);
        mark(video.last, MPEGStreamReader::LOSS_MARK_BEFORE, video.trusted, video.lost);
        mark(now, MPEGStreamReader::LOSS_MARK_AFTER, !damagedPes, lost);
        video.follow = pts + 10 * 90000;
        marked = true;
    }
    else if (video.follow != -1 && disc == video.disc && pts <= video.follow && pts > video.follow - 11 * 90000)
    {
        video.pauses.ask(video.last.byte);
        mark(now, MPEGStreamReader::LOSS_MARK_TIME, !damagedPes, 0);
    }
    else
        video.follow = -1;
    // ** A HOLE IN THE SOURCE'S PICTURE TIMES. ** Where a recorder left out pictures and no packet is lost, the PES
    // times step on by the pictures left out, and a reader that counts its pictures came early against the sound by
    // them, to the end. The PES around such a hole are handed on as around a loss, marked as a clean hole, and the
    // reader goes on at the PES time from the first picture after it (MPEGStreamReader::keepHole), or, for an uneven
    // stretch, says how far it stands from it. Not where packets of the track were lost or a discontinuity is declared,
    // nor in a PES of a damaged packet, nor across a jump of the clock.
    video.noteTime(pts);
    if (lost != video.lost || disc != video.disc || marked || video.follow != -1 || damagedPes ||
        (video.last.byte >= 0 && std::llabs(pts - video.last.pts) > 10 * 90000))
    {
        video.holes.reset();
        video.longHoles.reset();
    }
    else
    {
        PictureHoles<PesAt>::Found found;
        if (video.holes.add(now, found))
            do video.waiting.push_back(found);
            while (video.holes.more(found));  // the further clean holes of a stretch split
        if (video.longHoles.add(now, found))
            do
                if ((found.clean || found.longerBy > found.step / 2) && found.to - found.from > 2 * 90000)
                    video.waiting.push_back(found);
            while (video.longHoles.more(found));
    }
    handOnHoles(pid, false,
                disc != video.disc || (video.last.byte >= 0 && std::llabs(pts - video.last.pts) > 10 * 90000));
    // (not one shown after a pause it is decoded before: its time of showing holds the pause, which its count does not)
    if (video.last.byte < 0 || !video.trusted || video.disc != disc || !video.pauses.early(video.last.byte))
    {
        video.earlier[0] = video.earlier[1];
        video.earlier[1] = video.earlier[2];
        video.earlier[2] = video.last.byte >= 0 && video.trusted && video.disc == disc ? video.last : PesAt{};
    }
    if (video.disc != disc)
        video.earlier[0] = video.earlier[1] = PesAt{};
    video.last = now;
    video.trusted = !damagedPes;
    video.lost = lost;
    video.disc = disc;
    return marked;
}

// the decoding time as the PES's presentation time less it, 0 to 10 s
// (and at the PES right before the loss and the one after it, which loss: the packets missing so far there, for
// the sound set against the picture, below 2^27: LOSS_MARK_JOINED, LOSS_MARK_UNEVEN and LOSS_MARK_CLEAN lie above)
void TSDemuxer::markPicture(const int pid, const PesAt& pes, const int64_t kind, const bool trusted,
                            const int64_t count)
{
    const PictureMark mark{pes, kind, trusted, count};
    if (!m_videoLoss[pid].pauses.waits(mark))
        handOnMark(pid, mark);
}

void TSDemuxer::handOnMark(const int pid, const PictureMark& mark)
{
    const PesAt& pes = mark.picture;
    auto& pauses = m_videoLoss[pid].pauses;
    std::vector<LossPauses<PesAt, PictureMark>::Kept> steps;
    const int64_t kept = pauses.keptBefore(pes.byte, mark.kind == MPEGStreamReader::LOSS_MARK_BEFORE, steps);
    for (const auto& step : steps)
        m_soundJumps[pid].push_back(
            TimeJump{step.byte, step.length * 100000 / 9, MPEGStreamReader::LOSS_MARK_KEPT_STEP, PES_MARK});
    // (a picture decoded before such a pause that the sound keeps and shown after it: by how much its time is ahead of
    // the count is not known, and it measures only where no other one does. After an earlier loss, only one or two
    // pictures before this one can measure, and the picture came early by the pause, to the end.)
    const bool ahead = mark.kind == MPEGStreamReader::LOSS_MARK_BEFORE && pauses.keptAhead(pes.byte, pes.dts, pes.pts);
    const int64_t closed = pauses.closedBefore(pes.byte) + kept;
    const int64_t shown = pes.pts - pauses.closedShown(pes.byte, pes.pts);
    const int64_t lead = (std::min)((std::max)(shown - pes.dts, int64_t{0}), int64_t{10 * 90000});
    m_soundJumps[pid].push_back(TimeJump{
        pes.byte, (shown - closed) * 100000 / 9,
        mark.kind + (mark.trusted ? 0 : MPEGStreamReader::LOSS_MARK_UNTIMED) +
            (kept != 0 || ahead ? MPEGStreamReader::LOSS_MARK_KEPT : 0) + lead * MPEGStreamReader::LOSS_MARK_DTS +
            (std::min)(mark.count, (INT64_C(1) << 27) - 1) * MPEGStreamReader::LOSS_MARK_LOST,
        PES_MARK});
}

// the step of the times around a hole or a loss, for the reader to tell the rate they step at
// (MPEGStreamReader::judgeMarkScale)
void TSDemuxer::markStep(const int pid, const int64_t step)
{
    if (step > 0)
        m_soundJumps[pid].push_back(
            TimeJump{m_handedBytes[pid], step * 100000 / 9, MPEGStreamReader::LOSS_MARK_STEP, PES_MARK});
}

// A hole waits here until the sound of its program is read a second past it, as the sound can lie later in the file
// than the picture: for 64 MiB of the file at most. Of the file, not of the picture: the data behind a hole is held
// back only until another track holds about as much, and a small picture beside a large one lost its hole.
void TSDemuxer::handOnHoles(const int pid, const bool ended, const bool anew)
{
    VideoLoss& video = m_videoLoss[pid];
    if (ended || anew)
        video.pauses.noMore();
    video.pauses.settle(
        [&](const auto& step, const int64_t length, const SoundTimes::BesideLoss& loss, SoundTimes::Answer& answer)
        {
            const PictureHoles<PesAt>::Found found{true,   step.from,     step.to,     step.step,
                                                   length, {step.before}, {step.after}};
            return soundAtHole(pid, found, ended, anew, answer, &loss);
        },
        [&](const int64_t byte, const int64_t from, const int64_t to, const int64_t length)
        {
            noteClosed(pid, from * 100000 / 9, to * 100000 / 9, length * 100000 / 9);
            closeHole(pid, from, to, length, true);
            m_soundJumps[pid].push_back(TimeJump{
                byte, length * 100000 / 9, MPEGStreamReader::LOSS_MARK_CLOSED + (std::max)(to, int64_t{0}), PES_MARK});
        },
        [&](const PictureMark& mark) { handOnMark(pid, mark); });
    for (; !video.waiting.empty(); video.waiting.pop_front())
    {
        const PictureHoles<PesAt>::Found& found = video.waiting.front();
        auto answer = SoundTimes::Answer::None;
        // (a pause is hardly ever a whole number of pictures: an uneven stretch can be one too)
        if ((found.clean || found.longerBy > found.step / 2) && !soundAtHole(pid, found, ended, anew, answer))
            return;
        // (its times are those shown: the pictures are decoded up to so much earlier)
        int64_t lead = 0;
        for (const auto* const pictures : {&found.before, &found.after})
            for (const PesAt& pes : *pictures) lead = (std::max)(lead, (std::min)(pes.pts - pes.dts, int64_t{90000}));
        const int64_t from = found.from - lead;
        if (answer == SoundTimes::Answer::Paused)
            noteClosed(pid, found.from * 100000 / 9, found.to * 100000 / 9, found.longerBy * 100000 / 9);
        if (answer == SoundTimes::Answer::Paused ||
            (found.to - found.from > 2 * 90000 && (answer == SoundTimes::Answer::None || !found.clean)))
        {
            // (the reader is told nothing of it, and counts its pictures on)
            closeHole(pid, from, found.to, found.longerBy, found.clean);
            continue;
        }
        // (as the reader of the picture does with it: MPEGStreamReader::keepHole)
        if (!found.clean || found.longerBy + found.step > m_longestStep)
            closeHole(pid, from, found.to, found.longerBy, found.clean);
        else if (PictureLine* const line = lineOf(pid); line != nullptr)
            line->keepHole(from, found.to);
        const int64_t kind = found.clean ? MPEGStreamReader::LOSS_MARK_CLEAN : MPEGStreamReader::LOSS_MARK_UNEVEN;
        markStep(pid, found.step);
        for (const PesAt& pes : found.before) markPicture(pid, pes, MPEGStreamReader::LOSS_MARK_BEFORE + kind, true, 0);
        for (size_t i = 0; i < found.after.size(); ++i)
            markPicture(pid, found.after[i],
                        (i == 0 ? MPEGStreamReader::LOSS_MARK_AFTER : MPEGStreamReader::LOSS_MARK_TIME) + kind, true,
                        0);
    }
}

bool TSDemuxer::soundAtHole(const int pid, const PictureHoles<PesAt>::Found& found, const bool ended, const bool anew,
                            SoundTimes::Answer& answer, const SoundTimes::BesideLoss* loss)
{
    const auto ofProgram = [&, program = programOf(pid)](const int sound) { return programOf(sound) == program; };
    if (ended)
        m_soundTimes.noMoreSteps(m_videoLoss[pid].steps.count, ofProgram);
    const bool toCome = std::any_of(m_pmt.pidList.begin(), m_pmt.pidList.end(),
                                    [&](const auto& stream)
                                    {
                                        return stream.first >= 0 && stream.first < 8192 &&
                                               m_acceptedPidCache[stream.first] && ofProgram(stream.first) &&
                                               isSoundTrack(stream.second) && !m_soundTimes.seen(stream.first);
                                    });
    const int steps = found.before.empty() ? 0 : found.before.back().steps;
    // while more of the file comes, a track read to more than 10 s before the hole is behind it, and not ended
    answer = m_soundTimes.over(found.from, found.to, found.longerBy, ofProgram, false,
                               ended ? -1 : SoundTimes::EVERY_TRACK, steps, false, loss);
    const auto noneHere = [&answer]
    { return answer == SoundTimes::Answer::None || answer == SoundTimes::Answer::Silent; };
    const auto askOther = [&]
    {
        if (!m_otherSound || !noneHere())
            return;
        // (of a recording split into files, a hole can wait until the next one is read)
        const size_t part = !found.before.empty()  ? found.before.back().file
                            : !found.after.empty() ? found.after.front().file
                                                   : m_curFileNum;
        int64_t base = -1;
        int64_t start = m_prevFileLen;
        if (part == m_curFileNum)
            base = soundBase(pid);
        else if (const auto file = m_soundParts.find(part); file != m_soundParts.end())
        {
            start = file->second.start;
            if (const auto own = file->second.base.find(pid); own != file->second.base.end())
                base = own->second;
        }
        if (base == -1)
            return;
        // How far into the file: the times can have gone on in another period of the clock than that of the first
        // one, where the file begins at the end of one or a time was damaged (fullPts)
        constexpr int64_t WRAP = int64_t{1} << 33;
        constexpr int64_t AHEAD = 60 * 90000;  // a picture before the one the file begins with
        const int64_t from = ((found.from - base + AHEAD) % WRAP + WRAP) % WRAP - AHEAD;
        const int64_t to = from + found.to - found.from;
        const auto other =
            m_otherSound({from * 100000 / 9, to * 100000 / 9, found.longerBy * 100000 / 9, part, soundFiles(),
                          start * 100000 / 9, answer == SoundTimes::Answer::Silent, false, steps, loss != nullptr});
        if (other != SoundTimes::Answer::None)
            answer = other;
    };
    if (!toCome)
        askOther();
    if (answer == SoundTimes::Answer::Unknown || (noneHere() && toCome))
    {
        if (!ended && !anew &&
            (found.after.empty() || m_sourceRead - found.after.front().read <= SoundTimes::aheadBytes(loss != nullptr)))
            return false;
        answer = m_soundTimes.over(found.from, found.to, found.longerBy, ofProgram, true, -1, steps, false, loss);
        if (!ended && (answer == SoundTimes::Answer::Unknown || noneHere()))
        {
            PIDSet sound;
            for (const auto& [track, info] : m_pmt.pidList)
                if (track >= 0 && track < 8192 && m_acceptedPidCache[track] && ofProgram(track) && isSoundTrack(info))
                    sound.insert(track);
            if (const auto ahead = soundAhead(pid, found, sound, loss);
                ahead != SoundTimes::Answer::Unknown &&
                (ahead != SoundTimes::Answer::None || answer != SoundTimes::Answer::Silent))
                answer = ahead;
        }
        // where the file ends no sound comes after the hole
        if (answer == SoundTimes::Answer::Unknown)
            answer = SoundTimes::Answer::None;
        askOther();  // no sound of this file plays there: that of another file may
    }
    return true;
}

// It reads muted (traceWarnings::Mute), on this thread, while this reader waits. Unknown: the look could not be made,
// and the caller goes on with the sound read so far; a failure is said once.
SoundTimes::Answer TSDemuxer::soundAhead(const int pid, const PictureHoles<PesAt>::Found& found, const PIDSet& sound,
                                         const SoundTimes::BesideLoss* loss)
{
    constexpr int64_t WRAP = int64_t{1} << 33;
    if (!m_secondLook || m_aheadLook || m_aheadFailed || sound.empty())
        return SoundTimes::Answer::Unknown;
    const std::string file = m_curFileNum < m_joinFiles.size() ? unquoteStr(m_joinFiles[m_curFileNum]) : m_streamName;
    try
    {
        const traceWarnings::Mute mute;
#ifdef TSMUXER_TEST_HOOKS
        if (std::getenv("TSMUXER_TEST_AHEAD_FAIL") != nullptr)  // test builds only: the second look fails
            THROW(ERR_COMMON, "test: the second look fails")
#endif
        // a pipe or a device is read once, by the main reader: a second reader would take its bytes or wait for them
        if (TSDemuxer::isStreamFile(file))
            THROW(ERR_COMMON, "the source is read once")
        if (!m_ahead || m_aheadFile != m_curFileNum)
        {
            m_ahead.reset();
            m_ahead = std::make_unique<TSDemuxer>(m_readManager, "");
            m_ahead->m_aheadLook = true;
            m_ahead->openFile(file);
            m_aheadFile = m_curFileNum;
            m_aheadEnded = false;
        }
        const SoundTimes& times = m_ahead->m_soundTimes;
        // it notes the steps back of the picture's clock as well (noteClockStep)
        const int steps = found.before.empty() ? 0 : found.before.back().stepsInFile;
        // both read the same clock, but each may count its periods from another one
        const auto shift = [&](const int64_t time) {
            return time == INT64_MIN ? 0
                                     : (time - found.from + (time > found.from ? WRAP / 2 : -WRAP / 2)) / WRAP * WRAP;
        };
        const auto past = [&](const int track)
        {
            const int64_t time = times.readTo(track);
            return time != INT64_MIN && time - shift(time) > found.to + 90000 && !(steps > 0 && times.behind(track));
        };
        DemuxedData data;
        while (!m_aheadEnded &&
               (m_ahead->m_videoLoss[pid].steps.inFile < steps || !std::all_of(sound.begin(), sound.end(), past)))
        {
            int64_t discarded = 0;
            m_aheadEnded = m_ahead->simpleDemuxBlock(data, sound, discarded) == BufferedReader::DATA_EOF;
            data.clear();
        }
        if (m_aheadEnded)
            m_ahead->m_soundTimes.noMoreSteps(m_ahead->m_videoLoss[pid].steps.count,
                                              [&](const int track) { return sound.count(track) != 0; });
        int64_t by = 0;
        for (const int track : sound)
            if (const int64_t time = times.readTo(track); time != INT64_MIN)
                by = shift(time);
        SoundTimes::BesideLoss shifted;  // (the steps on the clock of that reader)
        if (loss != nullptr)
            shifted = *loss;
        for (SoundTimes::LostStep& step : shifted.lost)
        {
            step.from += by;
            step.to += by;
            step.decoded += by;
        }
        const auto answer = times.over(
            found.from + by, found.to + by, found.longerBy, [&](const int track) { return sound.count(track) != 0; },
            true, -1, steps, false, loss != nullptr ? &shifted : nullptr);
        return answer == SoundTimes::Answer::Unknown ? SoundTimes::Answer::None : answer;
    }
    catch (...)
    {
        m_ahead.reset();
        m_aheadFailed = true;
    }
    // the time of the gap, from the first picture, where it is known: in one file, or the first of a join
    std::string at;
    if (m_curFileNum == 0 && m_firstVideoPTS != -1)
        at = " at " + floatToTime(static_cast<double>((found.from - m_firstVideoPTS) & (WRAP - 1)) / 90000.0);
    LTRACE(LT_WARN, 2,
           "Warning: " << file
                       << ": the sound after a gap in the picture could not be checked, so picture and sound "
                          "may be out of step after the gap"
                       << at << ".");
    return SoundTimes::Answer::Unknown;
}

// Where the times of the file being read begin for a track: at its first picture, or where it has none, at the sound
int64_t TSDemuxer::soundBase(const int pid) const
{
    if (const int64_t base = pictureBase(pid); base != -1)
        return base;
    const auto first = m_soundFirst.find(pid);
    return first != m_soundFirst.end() ? first->second : -1;
}

int64_t TSDemuxer::pictureBase(const int pid) const
{
    if (m_curFileNum <= m_joinFirstFile)
        return subtitleBase(pid);
    if (const auto stream = m_pmt.pidList.find(pid);
        stream != m_pmt.pidList.end() && m_firstVideoPtsOfProgram.size() > 1)
        if (const auto own = m_firstVideoPtsOfProgram.find(stream->second.m_programNumber);
            own != m_firstVideoPtsOfProgram.end())
            return own->second;
    return m_firstVideoPTS;
}

// A file of a join ends: where its times began, for the holes of another file that is read behind it
void TSDemuxer::keepSoundPart()
{
    SoundPart& part = m_soundParts[m_curFileNum];
    for (const auto& [pid, info] : m_pmt.pidList)
        if (const int64_t base = soundBase(pid); base != -1)
            part.base[pid] = base;
    part.start = m_prevFileLen;
    m_soundFirst.clear();
}

// And where the next one does not run on from it, their sound is all read
void TSDemuxer::endSoundClock()
{
    m_soundFrames.clear();
    const auto times = std::make_shared<const SoundTimes>(m_soundTimes);
    for (auto& [file, part] : m_soundParts)
        if (!part.times)
            part.times = times;
    m_soundTimes.reset();
}

int64_t TSDemuxer::soundLeadNs(const int pid) const
{
    const auto start = m_soundStart.find(pid);
    if (start == m_soundStart.end())
        return 0;
    int64_t base = -1;
    if (m_curFileNum <= m_joinFirstFile)
        base = soundBase(pid);
    else if (const auto part = m_soundParts.find(m_joinFirstFile); part != m_soundParts.end())
        if (const auto own = part->second.base.find(pid); own != part->second.base.end())
            base = own->second;
    return base == -1 ? 0 : clockDelta(start->second, base) * 100000 / 9;
}

SoundTimes::Answer TSDemuxer::soundAround(const HoleAsked& hole, const PIDSet& taken, const bool noMore) const
{
    if (m_pmt.pidList.empty())
        return SoundTimes::Answer::Unknown;
    const auto ticks = [](const int64_t ns) { return ns / 100000 * 9 + ns % 100000 * 9 / 100000; };
    size_t part = hole.part;
    int64_t from = ticks(hole.from);
    if (hole.parts != soundFiles())  // by the time on the timeline of the join
    {
        if (hole.start == INT64_MIN)
            return SoundTimes::Answer::None;
        part = m_curFileNum;
        int64_t start = m_prevFileLen;
        from += ticks(hole.start);
        for (auto before = m_soundParts.rbegin(); before != m_soundParts.rend() && from < start; ++before)
        {
            part = before->first;
            start = before->second.start;
        }
        from -= start;
    }
    if (part > m_curFileNum)
        return part < soundFiles() ? SoundTimes::Answer::Unknown : SoundTimes::Answer::None;
    const auto kept = m_soundParts.find(part);
    if (part < m_curFileNum && kept == m_soundParts.end())
        return SoundTimes::Answer::None;
    const bool ended = part < m_curFileNum && kept->second.times;
    const SoundTimes& times = ended ? *kept->second.times : m_soundTimes;
    int first = -1;
    for (const int pid : taken)
        if (const auto stream = m_pmt.pidList.find(pid); stream != m_pmt.pidList.end() && isSoundTrack(stream->second))
        {
            if (!times.seen(pid) && !noMore && !ended)
                return SoundTimes::Answer::Unknown;
            if (first == -1 && times.seen(pid))
                first = pid;
        }
    if (first == -1)
        return SoundTimes::Answer::None;
    int64_t base = -1;
    if (part == m_curFileNum)
        base = soundBase(first);
    else if (const auto own = kept->second.base.find(first); own != kept->second.base.end())
        base = own->second;
    if (base == -1)
        return SoundTimes::Answer::None;
    from = times.inPeriod(first, from + base, int64_t{1} << 33);
    const int64_t to = from + ticks(hole.to - hole.from);
    const auto isTaken = [&](const int pid) { return taken.count(pid) != 0; };
    if (!noMore && !ended && !times.passed(to, isTaken, hole.steps))
        return SoundTimes::Answer::Unknown;
    const SoundTimes::BesideLoss loss{{}, false, true};
    return times.over(from, to, ticks(hole.length), isTaken, noMore || ended, -1, hole.steps, true,
                      hole.besideLoss ? &loss : nullptr);
}

// What the reader does after a loss, by the marks it gets (SimplePacketizerReader::applyPesMark): it goes on at the
// time of the PES once two marks agree with the sound between them and the picture went on, where more than half a
// frame is missing, unless it measures anew before that. Its count and the one here can differ by the frame that was
// cut, so at a pause that comes while it is open what the reader does, or shortly after, it is told: it measures anew
// there, and closes the pause as any other. Not where more is missing already than the two can differ by (it waits to
// go on at its own time then), nor where the picture lost packets too, or is read past the place and ran on there: the
// sound lost more then, which its counter does not show (16 packets). True where this mark tells the reader to measure
// anew.
bool TSDemuxer::readerAfterLoss(const int pid, SoundGap& now, const int64_t pts, const int picture, const bool newClock,
                                const bool hole, const bool pictureLost, const bool videoSeen)
{
    static constexpr int MARKS = 4;
    static constexpr int64_t LEAST = 20 * 90;  // two frames of TrueHD or DTS are less than the times can wander
    CountedSound& sound = m_soundFrames[pid];
    const int64_t step = now.markPts != INT64_MIN ? pts - now.markPts : 0;
    const int64_t half = sound.frames.frame() / 2;
    const int64_t apart = (std::max)(2 * sound.frames.frame(), LEAST);
    // (the data after a loss can hold no frame to count from yet, or only some of its frames are found: a step tells of
    // a pause there only where the PES hold about the same length of sound, and it is longer than all of the last ones)
    const auto even =
        std::minmax_element(now.even.begin(), now.even.begin() + (std::min)(now.evenCount, now.even.size()));
    const bool regular = now.evenCount > 0 && *even.second - *even.first <= apart;
    const int64_t usual = regular ? *even.second : 0;
    const bool counted = sound.sinceMark > 0;
    const bool longer = regular && step > usual + apart;
    const bool known = step != 0 && (counted || longer);
    const int64_t missing = known ? step - (counted ? sound.sinceMark : usual) : 0;
    sound.sinceMark = 0;
    if (known && counted && !hole && std::llabs(missing) <= half)
        now.even[now.evenCount++ % now.even.size()] = step;
    if (hole)
        now.marksAfterLoss = MARKS;
    else if (now.marksAfterLoss > 0)
        --now.marksAfterLoss;
    const bool steps =
        !hole && !pictureLost && longer && missing > apart && !pictureRunsOn(picture, now.markPts, pts, missing);
    // Where nothing of the PES after a pause could be handed on (AAC in LATM), the marks of the PES after it stand at
    // the same place: the reader sees the last of them alone, with the pause and the loss in one step.
    const int64_t handed = m_handedBytes[pid];
    const bool atPause = now.pauseAt == handed;
    now.pauseAt = steps && !newClock ? handed : atPause ? now.pauseAt : -1;
    const bool pauses = (steps && (now.lossMarked ? now.missing <= apart : now.marksAfterLoss > 0)) || atPause;
    if (newClock || pauses)
    {
        if (hole || now.lossMarked)
            m_soundTimes.lossKnown(pid, true);
        now.lossMarked = false;
        return true;
    }
    if (!hole && !now.lossMarked)
        return false;
    if (!now.lossMarked)
        now.missing = 0;
    now.lossMarked = true;
    now.missing += missing;
    now.pictureSinceLoss = !hole && (now.pictureSinceLoss || videoSeen);
    const bool tooLong = now.missing > 10 * 90000;
    if (tooLong || (!hole && now.pictureSinceLoss && std::llabs(missing) <= half))
    {
        m_soundTimes.lossKnown(pid, tooLong || (known && now.missing <= half));
        now.lossMarked = false;
    }
    return false;
}

// Whether the picture is read past a step of the sound of a length, from a time to another, and made no step of about
// that length itself within a second of it. False where that is not known.
bool TSDemuxer::pictureRunsOn(const int pid, const int64_t from, const int64_t to, const int64_t length) const
{
    static constexpr int64_t SECOND = 90000;
    const auto found = m_videoLoss.find(pid);
    if (found == m_videoLoss.end() || found->second.top == INT64_MIN || found->second.top < to + SECOND * 3 / 10 ||
        found->second.top > to + 10 * SECOND)
        return false;
    const auto& steps = found->second.longSteps;
    return std::none_of(
        steps.begin(), steps.end(), [&](const auto& step)
        { return step.second > from - SECOND && step.first < to + SECOND && step.second - step.first > length / 2; });
}

void TSDemuxer::VideoLoss::noteLongStep(const int64_t dts)
{
    static constexpr int64_t SECOND = 90000;
    if (top == INT64_MIN || dts < top - SECOND || dts > top + 10 * SECOND)
    {
        longSteps.clear();
        top = dts;
        return;
    }
    if (dts <= top)
        return;
    if (const int64_t usual = holes.runStep(); dts - top > usual * 3 / 2)
        longSteps.emplace_back(top, dts);
    top = dts;
    while (!longSteps.empty() && longSteps.front().second < top - 10 * SECOND) longSteps.pop_front();
}

void TSDemuxer::noteSoundTime(const int pid, const int64_t pts)
{
    const auto damage = m_damage.find(pid);
    const int64_t lost = damage != m_damage.end() ? damage->second.lost : 0;
    CountedSound& sound = m_soundFrames[pid];
    const bool afterLoss = lost != sound.lost;
    const int64_t found = afterLoss ? sound.frames.found() : 0;
    if (afterLoss)
        sound.frames.lose();
    sound.lost = lost;
    const int64_t length = sound.frames.length();
    const int64_t holds = afterLoss ? found : length;
    sound.sinceMark = holds > 0 && sound.sinceMark >= 0 ? sound.sinceMark + holds : -1;
    const bool begins = !m_soundTimes.seen(pid);
    m_soundTimes.note(pid, pts, lost, holds);
    if (afterLoss)
        m_soundTimes.lossWaits(pid, pts);  // (noteSoundGap)
    // (a track that begins after a step back of the picture's clock can still begin before its own)
    if (begins)
        for (const auto& [videoPid, video] : m_videoLoss)
            if (video.steps.count > 0 && programOf(videoPid) == programOf(pid))
                m_soundTimes.stepBack(video.steps.from, video.steps.last, video.steps.count,
                                      [&](const int track) { return track == pid; });
    m_soundFirst.try_emplace(pid, pts);
    if (m_curFileNum <= m_joinFirstFile)
        m_soundStart.try_emplace(pid, pts);
    for (const auto& [videoPid, video] : m_videoLoss)
        if (!video.waiting.empty() || video.pauses.waiting())
            handOnHoles(videoPid, false);
}

// The data of a sound track as its reader gets it; whole: nothing was left out before it
void TSDemuxer::countSound(const int pid, const uint8_t* data, const size_t size, const bool whole)
{
    const auto counted = m_soundFrames.find(pid);
    if (counted == m_soundFrames.end())
        return;  // no sound, or no time of it yet
    CountedSound& sound = counted->second;
    if (!sound.known)
    {
        sound.known = true;
        if (const auto info = m_pmt.pidList.find(pid); info != m_pmt.pidList.end())
            switch (isAudioStreamType(info->second.m_streamType) || info->second.m_soundDescriptor == 0
                        ? info->second.m_streamType
                        : static_cast<StreamType>(info->second.m_soundDescriptor))
            {
            case StreamType::AUDIO_AAC:
            case StreamType::AUDIO_AAC_RAW:
                sound.codec = SoundFrames::Codec::Adts;
                break;
            case StreamType::AUDIO_MPEG1:
            case StreamType::AUDIO_MPEG2:
                sound.codec = SoundFrames::Codec::Mpeg;
                break;
            case StreamType::AUDIO_AC3:
            case StreamType::AUDIO_EAC3:
            case StreamType::AUDIO_EAC3_ATSC:
            case StreamType::AUDIO_EAC3_SECONDARY:
                sound.codec = SoundFrames::Codec::Ac3;
                break;
            case StreamType::AUDIO_DTS:
            case StreamType::AUDIO_DTS_HD:
            case StreamType::AUDIO_DTS_HD_MA:
            case StreamType::AUDIO_DTS_HD_SECONDARY:
                sound.codec = SoundFrames::Codec::Dts;
                break;
            case StreamType::AUDIO_TRUE_HD:
                sound.codec = SoundFrames::Codec::TrueHd;
                break;
            default:
                break;
            }
    }
    if (!whole)
        sound.frames.lose();
    sound.frames.take(sound.codec, data, size);
}

bool TSDemuxer::countsFrames(const StreamType type)
{
    switch (type)
    {
    case StreamType::AUDIO_AC3:
    case StreamType::AUDIO_EAC3:
    case StreamType::AUDIO_EAC3_ATSC:  // also the E-AC-3 descriptor of a DVB recording
    case StreamType::AUDIO_EAC3_SECONDARY:
    case StreamType::AUDIO_DTS:
    case StreamType::AUDIO_DTS_HD:
    case StreamType::AUDIO_DTS_HD_MA:
    case StreamType::AUDIO_DTS_HD_SECONDARY:
    case StreamType::AUDIO_MPEG1:
    case StreamType::AUDIO_MPEG2:
    case StreamType::AUDIO_AAC:
    case StreamType::AUDIO_AAC_RAW:  // AAC in LATM, handed on as ADTS
        return true;
    default:
        return false;
    }
}

// The pause of the sound of a track that ends with its PES at pts, on the clock of the file: 0 for none. end: where
// the sound before it ends. A pause is longer than GAP_MIN, with the first video going on without a jump of its own
// time and near the time the sound comes back at.
// ** WHERE SAMPLES OF LPCM ARE MISSING, THE BYTE IS TOLD. ** A PES of an LPCM track whose time is later than the
// samples of the PES before it end lies behind a hole: whole PES are missing, and the counter of the packets need not
// show it. Its time is closed as before; the byte where it begins is told (HOLE_MARK), so that coded sound packed in
// the samples is not read across the hole: the frame open there was filled with the samples behind it. Only 16-bit
// stereo, the form such sound has; payload: the PES's first bytes, its header of the samples' layout.
void TSDemuxer::noteLpcmHole(const int pid, const int64_t pts, const uint8_t* payload, const uint8_t* end)
{
    if (end - payload < 4)
        return;
    const int rate = payload[2] & 0x0F;  // 1, 4, 5: 48, 96, 192 kHz
    int64_t perSecond = 0;
    if ((payload[2] >> 4) == 3 && (payload[3] >> 6) == 1)
        perSecond = (rate == 1 ? 48000 : rate == 4 ? 96000 : rate == 5 ? 192000 : 0) * 4;
    LpcmPes& last = m_lpcmPes[pid];
    const int64_t handed = m_handedBytes[pid];
    if (last.pts >= 0 && perSecond > 0 && last.perSecond == perSecond && pts > last.pts && handed - last.handed > 4)
    {
        const int64_t samplesEnd = last.pts + (handed - last.handed - 4) * 90000 / perSecond;
        if (pts - samplesEnd > 90)  // more than 1 ms
            m_soundJumps[pid].push_back(TimeJump{handed, 0, 0, HOLE_MARK});
    }
    last = LpcmPes{pts, handed, perSecond};
}

int64_t TSDemuxer::soundPause(const int pid, const int64_t pts, int64_t& end, const bool trueHd)
{
    constexpr int64_t GAP_MIN = 10 * 90000;
    SoundGap& sound = m_soundGap[pid];
    int64_t pause = 0;
    if (sound.origin == -1)
    {
        sound.origin = sound.prev = pts;
        sound.videoJumps = m_videoJumps;
        return 0;
    }
    const int64_t before = sound.before != -1 ? sound.before : sound.prev;
    sound.before = pts;
    if (pts > sound.prev)
    {
        // and the sound comes back where the picture is: a jump of the sound's own times (a broken or rewritten
        // PES time, 6.6 hours in one test file) is not a gap
        if (sound.step > 0 && pts - sound.prev > GAP_MIN && m_firstVideoPid != -1 && sound.videoJumps == m_videoJumps &&
            std::llabs(pts - m_gapVideoPrev) < 5 * 90000)
        {
            end = sound.prev + sound.step;
            pause = pts - end;
            // ** OF TRUEHD, NOT WHAT THE PICTURE JUMPED ON BY. ** Where the clock of the file jumps on, the picture
            // goes on without a gap. A PES of the sound from before the jump can be read after the picture jumped: the
            // picture was at its new time already, and the sound had a gap as long as the jump in front of its next
            // PES.
            constexpr int64_t BESIDE = 5 * 90000;
            if (const auto& [from, to] = m_videoJumpOn;
                trueHd && to != -1 && std::llabs(from - before) < BESIDE && std::llabs(to - pts) < BESIDE)
                pause = (std::min)(pause, pts - before - sound.step) - (to - from);
            if (trueHd && pause <= GAP_MIN)
                pause = 0;
        }
        else if (sound.step <= 0 || pts - sound.prev < sound.step)
            sound.step = pts - sound.prev;
        sound.prev = pts;
    }
    sound.videoJumps = m_videoJumps;
    return pause;
}

std::vector<int64_t> TSDemuxer::takeJoinStarts(const int pid)
{
    const auto found = m_joinStartBytes.find(pid);
    if (found == m_joinStartBytes.end())
        return {};
    std::vector<int64_t> result;
    result.swap(found->second);
    return result;
}

std::vector<AbstractDemuxer::TimeJump> TSDemuxer::takeTimeJumps(const int pid)
{
    auto found = m_soundJumps.find(pid);
    if (found == m_soundJumps.end() || found->second.empty())
        return {};
    std::vector<TimeJump> result;
    result.swap(found->second);
    return result;
}

// ** THE MARKS OF A HOLE COME BEFORE ITS PICTURES DO. ** A hole in the source's picture times is settled some 16 PES
// after its first picture (PictureHoles). At a high rate the reader had read that picture with the block before, and
// up to 8 pictures after the hole kept the count, early against the sound by the whole hole, before the move came. The
// video's data from the first PES a hole can still mark is held back until it is decided.
int64_t TSDemuxer::heldTail(const int pid) const
{
    const auto video = m_videoLoss.find(pid);
    const auto handed = m_handedBytes.find(pid);
    if (video == m_videoLoss.end() || handed == m_handedBytes.end())
        return 0;
    int64_t from = handed->second;
    for (const PesAt* open : {video->second.holes.firstOpen(), video->second.longHoles.firstOpen()})
        if (open != nullptr && open->byte >= 0)
            from = (std::min)(from, open->byte);
    for (const auto& found : video->second.waiting)
        if (!found.after.empty())
            from = (std::min)(from, found.after.front().byte);
    from = (std::min)(from, video->second.pauses.firstWaiting());
    return handed->second - from;
}

bool TSDemuxer::holeWaits(const int pid) const
{
    const auto video = m_videoLoss.find(pid);
    return video != m_videoLoss.end() && (!video->second.waiting.empty() || video->second.pauses.waiting());
}

std::vector<std::pair<int64_t, int64_t>> TSDemuxer::takeTimeGaps(const int pid)
{
    // the core of a stream is a track of its own, on the same PID
    const auto gaps = m_joinGaps.find(pid >= 0x10000 ? pid >> 16 : pid);
    if (gaps == m_joinGaps.end())
        return {};
    size_t& taken = m_joinGapsTaken[pid];
    std::vector<std::pair<int64_t, int64_t>> result(gaps->second.begin() + static_cast<std::ptrdiff_t>(taken),
                                                    gaps->second.end());
    taken = gaps->second.size();
    return result;
}

bool TSDemuxer::hasVideoStream() const
{
    return std::any_of(m_pmt.pidList.begin(), m_pmt.pidList.end(),
                       [](const auto& stream) { return isVideoPID(stream.second.m_streamType); });
}

bool TSDemuxer::isVideoPID(const StreamType streamType)
{
    switch (streamType)
    {
    case StreamType::VIDEO_MPEG1:
    case StreamType::VIDEO_MPEG2:
    case StreamType::VIDEO_MPEG4:
    case StreamType::VIDEO_H264:
    case StreamType::VIDEO_MVC:
    case StreamType::VIDEO_VC1:
    case StreamType::VIDEO_H265:
    case StreamType::VIDEO_H266:
        return true;
    default:
        return false;
    }
}

// static uint64_t prevDts = 0;
// static int ggCnt = 0;

// A file of 192-byte packets under another name than .m2ts. Each grid is looked for from any of the first bytes, as a
// file cut at any byte starts inside a packet; it was looked for from the first byte only, and such a cut was read as
// 188-byte packets.
// ** ONE DAMAGED BYTE DOES NOT DECIDE THE PACKET LENGTH OF A FILE. ** A grid was taken only where the sync byte sat on
// it in every packet of the first block: one sync byte changed by bad reception, one byte lost, or a stretch of
// rubbish longer than a packet in front, and a file of 192 or 204-byte packets was read on the grid of 188, no
// picture and no sound of it. A name of .m2ts, .mts or .ssif was taken on
// trust: such a file of 188-byte packets with a damaged start was read on the grid of 192, and a join blamed the file
// for a track it has. Each grid now holds where the sync byte sits on it, from any byte, in at least half of the
// packets of the block (a damaged part loses only its own packets), and the name decides only where no grid holds.
// named192: the name is that of an M2TS file.
bool TSDemuxer::checkForRealM2ts(const uint8_t* buffer, const uint8_t* end, const bool named192) const
{
    // the share of the packets of the block on the best grid of the length, by the place of its sync byte
    auto gridFound = [buffer, end](const int step)
    {
        if (end - buffer < 2 * step)
            return false;
        std::vector<int64_t> hits(static_cast<size_t>(step));
        // after a sync byte the next bytes are read one by one (READ_ON): a block can be full of them
        for (const uint8_t* cur = buffer; cur < end;)
        {
            cur = static_cast<const uint8_t*>(memchr(cur, 0x47, static_cast<size_t>(end - cur)));
            if (cur == nullptr)
                break;
            for (const uint8_t* const stop = end - cur > READ_ON ? cur + READ_ON : end; cur < stop; ++cur)
                if (*cur == 0x47)
                    ++hits[static_cast<size_t>((cur - buffer) % step)];
        }
        const int64_t best = *std::max_element(hits.begin(), hits.end());
        return 2 * best >= (end - buffer) / step;
    };
    if (named192)
    {
        // an M2TS name holding packets of another length: read as what it holds
        if (gridFound(192))
            return true;
        if (gridFound(188))
            return false;
        if (gridFound(204))
        {
            m_tail = 16;
            return false;
        }
        return true;
    }
    // 188 bytes and 16 more: error correction, as a recording of a modulator's output has them, or the data of the
    // layers of an ISDB-T broadcast (a BTS recording). No packet of it was on the grid of 188, and it was refused with
    // "Invalid tsPacket->getHeaderSize", which said nothing of the reason.
    // ** PACKETS OF 204 BYTES ARE READ. ** Such a file was refused with the reason. The 16 bytes after each packet are
    // passed over (m_tail), as the 4 bytes before each packet of an M2TS file are, and the packets are read as any.
    if (gridFound(204) && !gridFound(188))
    {
        m_tail = 16;
        return false;
    }
    if (!gridFound(192) || gridFound(188))
        return false;
    // A job opens a file more than once (the listing, each track, the mux), and the warning came each time: four times
    // for a mux of one video and one audio track. It is given once for each file.
    static std::mutex lock;
    static std::set<std::string> warned;
    // a later file of a join is named, not the first one (each file has its own packet length)
    const std::string name =
        m_curFileNum > 0 && m_curFileNum < m_joinFiles.size() ? unquoteStr(m_joinFiles[m_curFileNum]) : m_streamName;
    {
        const std::lock_guard<std::mutex> guard(lock);
        if (traceWarnings::quiet() || !warned.insert(name).second)
            return true;
    }
    LTRACE(LT_WARN, 2, "Warning! The file " << name << " has a M2TS format.");
    return true;
}

// The PAT and PMT of one block. For the first clip the PMT becomes the list of streams, as it always has. For a
// later clip of a join, a stream it declares is added when this demuxer delivers it to a track and does not know it
// yet. A playlist whose first clip is a short logo without audio declares the film's audio only from the next clip
// on, and a stream missing from the list keeps its PES headers in the data: the audio reader took each of them
// for a broken frame. A later clip only ever adds: a PMT that does not parse adds nothing, so no mux that ran before
// can stop here.
void TSDemuxer::readProgramTables(uint8_t* data, const uint8_t* lastFrameAddr, const bool laterClip,
                                  const bool firstBlock)
{
    bool hdrDiscarded = m_m2tsHdrDiscarded;
    bool firstPacket = firstBlock;
    TS_program_association_section pat;
    // The maps of the shared PMT PIDs of the block (#31 K56), in the order they come: taken after the block is read
    std::vector<std::pair<int, std::vector<uint8_t>>> sharedMaps;
    std::map<int, SectionReader> readers;
    for (uint8_t* cur = data + m_tailLeft; cur <= lastFrameAddr; cur += TS_FRAME_SIZE + m_tail)
    {
        if (!hdrDiscarded && m_m2tsMode)
            cur += 4;
        cur = findPacket(cur, lastFrameAddr, m_m2tsMode ? 192 : TS_FRAME_SIZE + m_tail, firstPacket);
        if (cur > lastFrameAddr)
            break;
        hdrDiscarded = false;
        firstPacket = false;

        const auto tsPacket = reinterpret_cast<TSPacket*>(cur);
        const int pid = tsPacket->getPID();
        if (TS_FRAME_SIZE < tsPacket->getHeaderSize())
            continue;  // damaged (getTrackList)
        if (pid == 0)
        {  // PAT
            readPat(pat, cur + tsPacket->getHeaderSize(), TS_FRAME_SIZE - tsPacket->getHeaderSize());
        }
        else if (pat.pmtPids.find(pid) != pat.pmtPids.end())
        {  // PMT
            const std::set<int>& named = pat.programsOfPid[pid];
            if (!laterClip && (m_sharedPmtPids.count(pid) || named.size() > 1))
            {
                m_sharedPmtPids.insert(pid);
                std::vector<std::vector<uint8_t>> sections;
                readers[pid].add(cur + tsPacket->getHeaderSize(), cur + TS_FRAME_SIZE, tsPacket->payloadStart,
                                 sections);
                for (std::vector<uint8_t>& section : sections)
                    if (isProgramMap(section))
                        sharedMaps.emplace_back(pid, std::move(section));
                continue;
            }
            // Each section starts where the pointer field says, and only a program map is read, as in getTrackList: a
            // cable recording sends another table on the PMT PID, which held the buffer and kept the map out
            std::vector<std::vector<uint8_t>> sections;
            readers[pid].add(cur + tsPacket->getHeaderSize(), cur + TS_FRAME_SIZE, tsPacket->payloadStart, sections);
            for (std::vector<uint8_t>& pmtBuffer : sections)
            {
                const int pmtBufferLen = static_cast<int>(pmtBuffer.size());
                if (pmtBufferLen >= 2 && pmtBuffer[1] == 0x02 &&
                    TS_program_map_section::isFullBuff(pmtBuffer.data(), pmtBufferLen))
                {
                    // a map with a wrong CRC once a right one was read: left out, as in getTrackList
                    const bool crcGood = mapCrcGood(pmtBuffer.data(), pmtBufferLen);
                    if (!crcGood && m_goodPmtSeen)
                    {
                        pmtBuffer.clear();
                        continue;
                    }
                    m_goodPmtSeen = m_goodPmtSeen || crcGood;
                    const bool namedProgram = named.empty() || named.count(programOfMap(pmtBuffer));
                    if (!laterClip && !namedProgram)
                    {
                        // a map of a program the PAT does not name on this PID: read as a shared PID from here on
                        m_sharedPmtPids.insert(pid);
                        sharedMaps.emplace_back(pid, pmtBuffer);
                    }
                    else if (!laterClip)
                        takeProgramMap(pmtBuffer.data(), pmtBufferLen, pid);
                    else if (namedProgram || !m_sharedPmtPids.count(pid))
                    {
                        TS_program_map_section clipPmt;
                        if (clipPmt.deserialize(pmtBuffer.data(), pmtBufferLen))
                            for (const auto& [streamPid, info] : clipPmt.pidList)
                                if (streamPid >= 0 && streamPid < 8192 && m_acceptedPidCache[streamPid])
                                    m_pmt.pidList.emplace(streamPid, info);  // a known stream stays as it is
                    }
                    pmtBuffer.clear();
                }
            }
        }
    }
    if (!sharedMaps.empty())
        takeSharedMaps(sharedMaps, pat);
}

// ** A DAMAGED PAT OR PROGRAM MAP IS LEFT OUT. ** A recording with bad reception has PATs that are damaged, and each
// one replaced the programs and their PMT PIDs until the next good one came: the program map then came on a PID that
// was not looked at, the packets of a stream were taken for a map, or a program the PAT now named differently made its
// PMT PID one that programs share, which is read with the CRC checked. Once a PAT with a right CRC has been read, one
// whose CRC is wrong is left out and the map stays as it was. A damaged program map gave tracks that are not in the
// file, with languages of random letters: the listing waits for a map with a right CRC and takes a damaged one only
// where no right one comes, and a mux leaves out a damaged map once it has read a right one. A file whose PATs or maps
// all have a wrong CRC, as from a muxer that does not write it, is read as before.
void TSDemuxer::readPat(TS_program_association_section& pat, uint8_t* payload, const int len)
{
    pat.deserialize(payload, len, m_goodPatSeen);
    if (pat.crcGood)
        m_goodPatSeen = true;
}

void TSDemuxer::takeProgramMap(uint8_t* section, const int len, const int pid)
{
    m_pmt.deserialize(section, len);
    if (m_pmt.video_type != static_cast<int>(StreamType::VIDEO_MVC))
        m_nonMVCVideoFound = true;
    m_pmtVersionPid = pid;
    m_pmtVersion = -2;
    m_pmtVersionProgram = m_sharedPmtPids.count(pid) ? programOfMap(section, static_cast<size_t>(len)) : -1;
    tracePmt(m_streamName, m_pmt, pid);
}

// The maps of each shared PMT PID of the block, as getTrackList chooses them, with the tracks of the mux in place of
// the data of the file: of the programs the PAT names, those that hold a track of the mux, or all of them where none
// does; where the PAT names none of the maps, every map, as the block was read before
void TSDemuxer::takeSharedMaps(std::vector<std::pair<int, std::vector<uint8_t>>>& sections,
                               const TS_program_association_section& pat)
{
    std::map<int, std::set<int>> taken;  // PMT PID: the programs whose maps are taken
    for (const auto& [pid, section] : sections)
    {
        if (taken.count(pid))
            continue;
        std::set<int> named;
        if (const auto it = pat.programsOfPid.find(pid); it != pat.programsOfPid.end())
            named = it->second;
        std::set<int> found;
        std::set<int> withTrack;
        for (const auto& [otherPid, other] : sections)
        {
            if (otherPid != pid)
                continue;
            const int program = programOfMap(other);
            if (!named.count(program))
                continue;
            found.insert(program);
            TS_program_map_section map;
            std::vector<uint8_t> copy = other;
            if (map.deserialize(copy.data(), static_cast<int>(copy.size())) &&
                std::any_of(map.pidList.begin(), map.pidList.end(), [&](const auto& stream)
                            { return stream.first >= 0 && stream.first < 8192 && m_acceptedPidCache[stream.first]; }))
                withTrack.insert(program);
        }
        taken[pid] = withTrack.empty() || found.size() == 1 ? found : withTrack;
    }
    for (auto& [pid, section] : sections)
    {
        const std::set<int>& programs = taken[pid];
        if (programs.empty() || programs.count(programOfMap(section)))
            takeProgramMap(section.data(), static_cast<int>(section.size()), pid);
    }
}

// The full time of a PES time: of the three it can be round the 33 bit wrap, the one nearest the last full time.
// After the wrap the times went back to 0, so the subtitles after it were placed hours before the start and lost.
// ** EACH PROGRAM ON ITS OWN CLOCK. ** The programs of a multiplex can run on clocks hours apart. One offset served
// them all, and each PES of a program whose clock lies more than half the 33 bits behind the last time read was taken
// for one after a wrap: the offset grew by 26.5 hours many times in a recording of several programs, and the times of
// every track stepped by that much, back and forth. A sound track then had "no data for 95443718 ms" where it had no
// pause at all. Each program now has its own offset and last time.
int64_t TSDemuxer::fullPts(const int64_t raw, const int pid)
{
    constexpr int64_t WRAP = int64_t{1} << 33;
    const auto stream = m_pmt.pidList.find(pid);
    const int key = stream != m_pmt.pidList.end() ? stream->second.m_programNumber : -1;
    // a clock not read before starts as the one read last: the first PES of a PID that a later file of a join gives
    // to a program of another number, or that no map lists, is taken as before
    const auto [found, isNew] = m_clockWrap.try_emplace(key);
    if (isNew && m_lastClock != INT_MIN)
        found->second = m_clockWrap[m_lastClock];
    m_lastClock = key;
    ClockWrap& clock = found->second;
    int64_t full = raw + clock.offset;
    if (clock.last != -1)
    {
        if (full < clock.last - WRAP / 2)
        {
            clock.offset += WRAP;
            full += WRAP;
        }
        else if (full > clock.last + WRAP / 2 && full >= WRAP)
            full -= WRAP;  // a packet from before the wrap, after one from after it
    }
    clock.last = full;
    return full;
}

// A broadcast recording can change its program map, at a change of programme: new PIDs for the sound, a second
// sound or subtitles, or another codec on a PID. The tracks are those of the first map, and the new ones were left
// out without a word. Said once, with the tracks the new map adds or changes.
void TSDemuxer::checkPmtVersion(uint8_t* payload, const uint8_t* end)
{
    const uint8_t* section = payload + 1 + payload[0];
    if (section + 8 > end || section[0] != 2)
        return;
    // the map of another program on a PMT PID that several share (#31 K56) is not a change of this one
    if (m_pmtVersionProgram >= 0 && (section[3] << 8 | section[4]) != m_pmtVersionProgram)
        return;
    const int version = section[5] >> 1 & 0x1f;
    if (m_pmtVersion == -2)
        m_pmtVersion = version;
    if (version == m_pmtVersion || m_pmtChangeReported)
        return;
    m_pmtVersion = version;
    TS_program_map_section pmt;
    const int len = static_cast<int>(end - payload);
    if (!TS_program_map_section::isFullBuff(payload, len) || !pmt.deserialize(payload, len))
        return;
    std::string added;
    std::string changed;
    for (const auto& [streamPid, info] : pmt.pidList)
    {
        const auto known = m_pmt.pidList.find(streamPid);
        std::string& list = known == m_pmt.pidList.end() ? added : changed;
        if (known == m_pmt.pidList.end() || known->second.m_streamType != info.m_streamType)
            list += (list.empty() ? "" : ", ") + std::to_string(streamPid);
    }
    if (added.empty() && changed.empty())
        return;
    m_pmtChangeReported = true;
    // once per file: the file is read by more than one demuxer (the tracks are told before the mux)
    static std::set<std::string> reported;
    if (traceWarnings::quiet() || !reported.insert(m_streamNameLow).second)  // a quiet look uses it up not
        return;
    LTRACE(LT_WARN, 2,
           "Warning: the program map of the transport stream changes inside the file."
               << (added.empty() ? "" : " Tracks " + added + " are not in the first map and are left out.")
               << (changed.empty()
                       ? ""
                       : " Tracks " + changed + " change their kind of stream; they are read as the first map says."));
}

int TSDemuxer::simpleDemuxBlock(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize)
{
    if (m_firstDemuxCall)
    {
        // A PID has 13 bits. A track number above 8191 in the meta wrote past the table, into whatever followed it.
        for (const int acceptedPID : acceptedPIDs)
            if (acceptedPID >= 0 && acceptedPID < 8192)
                m_acceptedPidCache[acceptedPID] = 1;
        // a track with a filter is taken for its sub tracks, whose numbers are above those of a PID
        for (const auto& [filterPid, filter] : m_pidFilters)
            if (filterPid >= 0 && filterPid < 8192)
            {
                m_acceptedPidCache[filterPid] = 1;
                m_filterOfPid.resize(8192, nullptr);
                m_filterOfPid[filterPid] = filter;
            }
        m_firstDemuxCall = false;
        // The mux reads a file without listing it first: the tracks of a file without a PAT are found here as the
        // listing finds them (getTrackList), so a meta line that names one is read as the listing read it. Only where
        // tracks are taken and nothing has filled the map yet, and for a single file: a join or a playlist reads its
        // maps from each clip. A file with a PAT is read on as before.
        if (!acceptedPIDs.empty() && m_pmt.pidList.empty() && !m_tracksFromPes && m_joinFiles.size() <= 1 &&
            m_mplsInfo.empty() && m_clipParts.empty() && !m_streamName.empty())
            adoptPesTracks();
    }

    MemoryBlock* vect = nullptr;
    int lastPid = -1;

    for (int acceptedPID : acceptedPIDs) demuxedData[acceptedPID];
    m_acceptedPids = &acceptedPIDs;

    discardSize = 0;
    uint32_t readedBytes;
    int readRez = 0;
    bool isFirstBlock = false;
    uint8_t* data = m_bufferedReader->readBlock(m_readerID, readedBytes, readRez, &isFirstBlock);  // blocked read mode
    if (readRez == BufferedFileReader::DATA_NOT_READY)
    {
        m_lastReadRez = readRez;
        return BufferedFileReader::DATA_NOT_READY;
    }
    // ** THE END IS SAID WITH THE END ONLY. ** A read that handed on what the end of the file still held, or the rest
    // of a packet cut off at the end, said the end with it: a track whose read that was took itself for ended, and
    // what the end handed on after it was never read: the last DVB subtitle of a join or of a cut file, and the
    // clear that closes it, were missing. The end is said with the last read only (DATA_EOF). A read that brings no
    // bytes begins no file either: the end of a join whose last file is a single block was taken for the start of
    // another file.
    if (readedBytes == 0)
        isFirstBlock = false;
    // A join that begins with an empty file: its first file with data comes with the mark of a next file, and was
    // taken for the second file of the join, after a first one of no length: the join lost the clock of its files.
    if (isFirstBlock && m_curFileNum == 0 && m_joinFirstFile == 0 && nextJoinFile(0) > 0)
    {
        m_curFileNum = static_cast<uint32_t>(nextJoinFile(0));
        m_joinFirstFile = m_curFileNum;  // the first file of the join, for every test of it
        m_m2tsMode = isM2TSExt(m_joinFiles[m_curFileNum]);
        isFirstBlock = false;
    }
    if (readedBytes + m_tmpBufferLen == 0)
    {
        // A track of LEAD_PES_MAX or fewer PES in the whole file, none of which begins with a frame, was still held
        // back when the file ended, and was lost: the search for a PES that begins with a frame ends here, and they
        // are given back as at any other end of it (giveBackLeadPes).
        if (!m_leadHeld.empty())
        {
            const ClipPart* part = m_curFileNum < m_clipParts.size() && m_clipParts[m_curFileNum].isCut()
                                       ? &m_clipParts[m_curFileNum]
                                       : nullptr;
            std::vector<int> pids;
            for (const auto& [pid, held] : m_leadHeld) pids.push_back(pid);
            for (const int pid : pids)
            {
                if (m_leadUndecided[pid] && m_leadPes[pid] != LEAD_PES_DONE)
                    if (const auto info = m_pmt.pidList.find(pid); info != m_pmt.pidList.end())
                        resolveLeadPes(pid, info->second.m_streamType, demuxedData, discardSize, part, vect, lastPid);
                m_leadPes[pid] = LEAD_PES_DONE;
                m_leadDrop[pid] = false;
                giveBackLeadPes(pid, demuxedData, discardSize, part, vect, lastPid);
            }
            endSubtitleWait(demuxedData, discardSize, part, vect, lastPid);
            m_lastReadRez = 0;
            return 0;
        }
        if (!m_subWait.empty())
        {
            // the file ended while its subtitles waited for the start of its video: they go on
            const ClipPart* part = m_curFileNum < m_clipParts.size() && m_clipParts[m_curFileNum].isCut()
                                       ? &m_clipParts[m_curFileNum]
                                       : nullptr;
            endSubtitleWait(demuxedData, discardSize, part, vect, lastPid);
            m_lastReadRez = 0;
            return 0;
        }
        for (auto& [pid, sub] : m_arib)
            if (!sub.pes.empty())
            {
                finishAribPes(pid, sub, demuxedData, discardSize);
                m_lastReadRez = 0;
                return 0;
            }
        if (!m_textSt.empty())
        {
            bool handedOn = false;
            for (auto& [pid, sub] : m_textSt)
            {
                if (sub.pes.empty())
                    continue;
                finishTextStPes(pid, sub, demuxedData, discardSize);
                handedOn = true;
            }
            if (handedOn)
            {
                m_lastReadRez = 0;
                return 0;
            }
            // A subtitle that cannot be read is left out, and not without a word
            for (auto& [pid, sub] : m_textSt)
                if (sub.unread > 0 && m_acceptedPidCache[pid])
                {
                    LTRACE(LT_WARN, 2,
                           "Warning: " << sub.unread << " text subtitle(s) of track " << pid << " of " << m_streamName
                                       << " could not be read, and are left out.");
                    sub.unread = 0;
                }
        }
        if (!m_dvbSubtitles.empty() && !m_dvbSubtitlesFinished)
        {
            m_dvbSubtitlesFinished = true;
            for (auto& [pid, sub] : m_dvbSubtitles)
                if (m_acceptedPidCache[pid])
                    convertDvbSubtitlePes(pid, sub, demuxedData, true, discardSize);
            m_lastReadRez = 0;
            return 0;
        }
        for (auto& [pid, track] : m_trueHd)
            if (!track.parts.isEmpty())
            {
                discardSize -= handOnTrueHd(pid, track, true, demuxedData[pid]);
                m_lastReadRez = 0;
                return 0;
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
            if (!m_pidFilters.empty())
            {
                m_lastReadRez = 0;
                return 0;
            }
        }
        m_lastReadRez = readRez;
        for (const auto& [pid, video] : m_videoLoss) handOnHoles(pid, true);
        reportDamage();
        return BufferedReader::DATA_EOF;
    }
    if (readedBytes > 0)
        m_bufferedReader->notify(m_readerID, readedBytes);
    m_sourceRead += readedBytes;
    // the end is said by the read after this one (above)
    m_lastReadRez = readRez == BufferedReader::DATA_EOF ? 0 : readRez;
    data += TS_FRAME_SIZE;
    const int64_t carriedIn = m_tmpBufferLen;  // the rest of a packet of the block before, in front of this one
    if (m_tmpBufferLen > 0)
    {
        memcpy(data - m_tmpBufferLen, m_tmpBuffer, static_cast<size_t>(m_tmpBufferLen));
        data -= m_tmpBufferLen;
        readedBytes += static_cast<uint32_t>(m_tmpBufferLen);
        m_tmpBufferLen = 0;
    }

    int64_t handedOn = 0;  // bytes of subtitles written here (clearSubtitlesAtPartEnd), counted against the discarded
    if (isFirstBlock && !m_leadHeld.empty())
    {
        // ** WHAT A FILE HOLDS AT ITS START IS DECIDED WITH IT. ** The PES held at the start of a file
        // (skipsLeadingPes) went on into the next file of a join or a playlist, and the first PES there decided them:
        // kept, the held video of the file before was lost; given back, its packets were read on the clock and the part
        // of the next file. They are decided at the end of their own file, as at the end of the last one.
        const ClipPart* part = m_curFileNum < m_clipParts.size() && m_clipParts[m_curFileNum].isCut()
                                   ? &m_clipParts[m_curFileNum]
                                   : nullptr;
        MemoryBlock* heldVect = nullptr;
        int heldLastPid = -1;
        discardSize = 0;
        std::vector<int> pids;
        for (const auto& [pid, held] : m_leadHeld) pids.push_back(pid);
        for (const int pid : pids)
        {
            if (m_leadUndecided[pid] && m_leadPes[pid] != LEAD_PES_DONE)
                if (const auto info = m_pmt.pidList.find(pid); info != m_pmt.pidList.end())
                    resolveLeadPes(pid, info->second.m_streamType, demuxedData, discardSize, part, heldVect,
                                   heldLastPid);
            m_leadPes[pid] = LEAD_PES_DONE;
            m_leadDrop[pid] = false;
            giveBackLeadPes(pid, demuxedData, discardSize, part, heldVect, heldLastPid);
        }
        handedOn -= discardSize;  // what the give-back counted as discarded, carried into this call's count
        discardSize = 0;
    }
    if (isFirstBlock && !m_subWait.empty())
    {
        // the subtitles of the file before that waited for its video go on with that file, as its held PES do
        const ClipPart* part = m_curFileNum < m_clipParts.size() && m_clipParts[m_curFileNum].isCut()
                                   ? &m_clipParts[m_curFileNum]
                                   : nullptr;
        MemoryBlock* subVect = nullptr;
        int subLastPid = -1;
        discardSize = 0;
        endSubtitleWait(demuxedData, discardSize, part, subVect, subLastPid);
        handedOn -= discardSize;
        discardSize = 0;
    }
    if (isFirstBlock && isJoinOfFiles())
    {
        // ** THE LAST CAPTION OF A FILE IS TIMED WITH ITS FILE. ** An ARIB caption PES is finished where the next PES
        // of its track begins. The last one of a file of a join was finished in the next file, after the join had laid
        // that file (endJoinFile) and moved the clock of its subtitles: it was timed on the clock of the next file, and
        // where a piece was cut out between the two files it came that much early, 9 s on a recording joined across a
        // cut of 9 s, out of order before the captions around it. It is finished at the end of its own file now,
        // where it is whole: one that a recorder split cut goes on in the next file, as before.
        discardSize = 0;
        for (auto& [pid, sub] : m_arib)
            if (sub.pes.size() >= 6 && sub.pes.size() >= 6 + (static_cast<size_t>(sub.pes[4]) << 8 | sub.pes[5]))
                finishAribPes(pid, sub, demuxedData, discardSize);
        handedOn -= discardSize;
        discardSize = 0;
    }
    if (isFirstBlock)
    {
        m_subWaitOn = false;  // each file waits on its own video
        m_subWaitForAv1 = false;
        m_subWaitSoundPid = -1;
        m_subWaitDone = false;
        m_subWaitOwn = false;
        m_subWaitOwnDone = false;
        m_subWaitOwnPrograms.clear();
        m_subWaitPackets = 0;
    }
    if (isFirstBlock)
    {
        if (isJoinOfFiles())
        {
            countSplitPacket(data, data + readedBytes, carriedIn);
            endJoinFile();
            // the next file begins here in the data of each track handed on whole (not through a filter), after
            // what the file before held back (giveBackLeadPes). Not where it goes on from the clock of the file
            // before (m_joinOneClock): a recording split by size, inside a group of pictures, is one stream, and
            // its next file begins with pictures shown before the end of the file before; taken for a new start, the
            // pictures of an HEVC recording split so had holes and the sound ran 160 ms off at each joint.
            if (!m_joinOneClock)
                for (const auto& [pid, info] : m_pmt.pidList)
                    if (pid >= 0 && pid < 8192 && !m_reframedPid[pid])
                    {
                        const auto trueHd = m_trueHd.find(pid);
                        m_joinStartBytes[pid].push_back(
                            m_handedBytes[pid] + (trueHd != m_trueHd.end() ? trueHd->second.parts.heldBytes() : 0));
                    }
        }
        else
        {
            endTrueHdClip();
            m_pictureLine.finish();
            m_soundGap.clear();  // each clip of a playlist has its own clock (noteSoundGap, noteVideoLoss)
            for (const auto& [pid, video] : m_videoLoss) handOnHoles(pid, true);
            keepSoundPart();
            endSoundClock();
            m_videoLoss.clear();
            m_programPicture.clear();
            m_programVideoPid.clear();
            m_gapVideoPrev = m_gapVideoShown = -1;
            m_videoJumpOn = {-1, -1};
        }
        handedOn += clearSubtitlesAtPartEnd(demuxedData);
        const int64_t lenBefore = m_prevFileLen;
        if (m_curFileNum < m_mplsInfo.size())
            m_prevFileLen +=
                static_cast<int64_t>(m_mplsInfo[m_curFileNum].OUT_time - m_mplsInfo[m_curFileNum].IN_time) *
                2;  // in 90Khz clock
        else
        {
            // A part cut from a clip counts its pictures by the step of their decoding times: the first two of them
            // need not be one picture apart, where the pictures shown before its first key picture were left out
            const bool cutPart = m_curFileNum < m_clipParts.size() && m_clipParts[m_curFileNum].isCut();
            if (m_joinOwnSpan != -1 && isJoinOfFiles())  // a join of a multiplex (joinVideoPid)
                m_prevFileLen += m_joinOwnSpan;
            else if (m_firstVideoPTS != -1 && m_lastVideoPTS != -1)
                m_prevFileLen +=
                    joinedFileSpan(m_lastVideoPTS + (cutPart && m_partVideoStep > 0 ? m_partVideoStep : m_videoDtsGap),
                                   m_firstVideoPTS, m_joinClockBaseProgram < 0);
            else if (m_firstPTS == -1 && m_trueHdSpan.first != -1)  // TrueHD alone
                m_prevFileLen += clockDelta(m_trueHdSpan.second, m_trueHdSpan.first);
            else  // no video file
                m_prevFileLen += (m_lastPTS - m_firstPTS);
        }
        if (!isJoinOfFiles())
        {
            closeHolesBySound(m_firstVideoPid, m_pictureLine);
            for (auto& [pid, track] : m_trueHd) track.pauses.clear();
            m_trueHdLen += trueHdClipLength(m_prevFileLen - lenBefore) - m_pictureLine.closedHoles();
        }
        m_pictureLine = PictureLine();
        m_trueHdSpan = {-1, -1};
        m_firstPTS = -1;
        m_lastPTS = -1;
        m_clockWrap.clear();  // each file has its own clock
        m_lastClock = INT_MIN;
        m_firstVideoPTS = -1;
        m_firstSeenVideoPTS = -1;
        m_firstVideoPtsOfProgram.clear();
        m_firstSeenVideoPtsOfProgram.clear();
        m_videoFirstPtsOfPid.clear();
        m_videoPesOfPid.clear();
        m_lastVideoPTS = -1;
        m_curFileNum = static_cast<uint32_t>(nextJoinFile(m_curFileNum + 1));
        if (m_joinFirstNext)
            m_joinFirstFile = m_curFileNum;  // see endJoinFile
        m_joinFirstNext = false;
        m_joinClockBase = m_joinClockNext;  // see endJoinFile
        m_joinClockBaseProgram = m_joinClockProgram;
        m_joinClockNext = -1;
        startPart();
        m_fileFirstDts.clear();
        for (auto& [pid, damage] : m_damage) damage.lastCounter = -1;  // each file counts on its own
        // ** EACH FILE OF A JOIN HAS ITS OWN PACKET LENGTH. ** The length (188, 192 or 204 bytes) was taken from the
        // first file only, and a later file was read on its grid: a .m2ts joined after a .ts lost most of its
        // pictures and all its sound, the mux ended with "Mux successful complete", and a warning blamed the first
        // file. It is found again for each file, by its name and its first block, as for the first file.
        // A file of a recording split at any byte begins with the rest of the last packet of the file before, which
        // comes in front of its first block (carriedIn): that packet is read across the joint as before, and the
        // length is looked for after it.
        if (m_curFileNum < m_joinFiles.size())
        {
            m_m2tsMode = isM2TSExt(m_joinFiles[m_curFileNum]);
            m_tail = 0;
            m_tailLeft = 0;
            if (carriedIn == 0)
                m_m2tsHdrDiscarded = false;
            m_firstCall = true;
            m_gridSkip = carriedIn;
        }
    }

    discardSize = -handedOn;

    if (readedBytes < TS_FRAME_SIZE)
    {
        discardSize += readedBytes;
        if (readedBytes > 0 && m_endInsidePacket == 0)
        {
            m_endInsidePacket = static_cast<int>(readedBytes);
            m_endInsideFile = m_curFileNum;  // the file of a join that is cut
        }
        return 0;
    }

    const uint8_t* lastFrameAddr = data + readedBytes - TS_FRAME_SIZE;
    m_blockStart = data;  // pesStart looks into the packets after the one being read
    m_blockEnd = data + readedBytes;

    if (m_firstCall)
    {
        m_m2tsMode = checkForRealM2ts(data + (std::min)(m_gridSkip, static_cast<int64_t>(lastFrameAddr - data)),
                                      lastFrameAddr, m_m2tsMode);
        m_firstCall = false;
    }
    m_gridSkip = 0;

    if (m_pmt.pidList.empty() || mvcContinueExpected())
        readProgramTables(data, lastFrameAddr, false, isFirstBlock);
    else if (isFirstBlock)
        readProgramTables(data, lastFrameAddr, true, true);
    // the first file of a join starts without the mark of a next file
    if ((isFirstBlock || !m_programMapDone) && isJoinOfFiles())
    {
        completeProgramMap();
        m_programMapDone = true;
    }
    if (isFirstBlock && m_pmtVersion != -1)
        m_pmtVersion = -2;  // each clip of a playlist has a program map of its own

    // A block holds data of one file only
    const ClipPart* part =
        m_curFileNum < m_clipParts.size() && m_clipParts[m_curFileNum].isCut() ? &m_clipParts[m_curFileNum] : nullptr;

    bool firstPacket = isFirstBlock;
    // of a file of 204-byte packets: the bytes after the last packet of the block before, which lie in this one
    discardSize += m_tailLeft;
    m_curPos = data + m_tailLeft;
    m_tailLeft = 0;
    for (; m_curPos <= lastFrameAddr; m_curPos += TS_FRAME_SIZE + m_tail)
    {
        if (!m_m2tsHdrDiscarded && m_m2tsMode)
        {
            discardSize += 4;
            m_curPos += 4;
        }
        uint8_t* const found =
            findPacket(m_curPos, lastFrameAddr, m_m2tsMode ? 192 : TS_FRAME_SIZE + m_tail, firstPacket);
        discardSize += found - m_curPos;
        if (found > m_curPos && m_noPacketFile == SIZE_MAX)
            m_noPacketFile = m_curFileNum;
        m_noPacketBytes += found - m_curPos;
        m_curPos = found;
        if (m_curPos > lastFrameAddr)
        {
            m_m2tsHdrDiscarded = true;
            break;
        }
        m_m2tsHdrDiscarded = false;
        firstPacket = false;

        const auto tsPacket = reinterpret_cast<TSPacket*>(m_curPos);
        int pid = tsPacket->getPID();
        discardSize += TS_FRAME_SIZE + m_tail;

        // pcrFrames++;

        if (tsPacket->afExists)
        {
            if (tsPacket->adaptiveField.pcrExist)
            {
                // if (prevPCR == -1)
                //	prevPCR = tsPacket->adaptiveField.getPCR33();

                // prevPCR = tsPacket->adaptiveField.getPCR33();
                // LTRACE(LT_INFO, 2, "pcr: " << prevPCR - 55729419ll);
                // pcrFrames = 0;
            }
        }

        // The size of its adaptation field puts the payload past the end of the packet: a damaged packet (getTrackList)
        // has nothing to read
        if (TS_FRAME_SIZE < tsPacket->getHeaderSize())
            continue;
        uint8_t* frameData = m_curPos + tsPacket->getHeaderSize();
        // ** A PACKET SENT TWICE IS READ ONCE. ** A stream may send a packet again right after it, with the same
        // continuity counter and the same payload (ISO/IEC 13818-1, 2.4.3.3), which a decoder discards. Both were read:
        // the payload of the PES came twice, and an AC-3 track whose every 30th packet was sent twice was no longer
        // recognised at all.
        if (tsPacket->dataExists && frameData < m_curPos + TS_FRAME_SIZE)
        {
            uint64_t hash = 14695981039346656037ULL;
            for (const uint8_t* b = frameData; b < m_curPos + TS_FRAME_SIZE; ++b) hash = (hash ^ *b) * 1099511628211ULL;
            const bool duplicate = m_lastCounter[pid] == tsPacket->counter && m_lastPayloadHash[pid] == hash;
            m_lastCounter[pid] = static_cast<uint8_t>(tsPacket->counter);
            m_lastPayloadHash[pid] = hash;
            if (duplicate)
                continue;
        }
        if (pid == m_pmtVersionPid && tsPacket->payloadStart)
            checkPmtVersion(frameData, m_curPos + TS_FRAME_SIZE);
        // a discontinuity of the clock the stream declares (the PCR of a program, as a rule): the sound readers measure
        // their PES marks anew there (noteSoundGap)
        if (tsPacket->afExists && tsPacket->adaptiveField.length > 0 && tsPacket->adaptiveField.discontinuityIndicator)
            m_discontinuityOfPid[pid]++;
        if (m_reportDamage && m_acceptedPidCache[pid])
            noteDamage(tsPacket, pid);
        else if (m_acceptedPidCache[pid] && tsPacket->dataExists)
        {
            // A packet the receiver marks as damaged (transport_error_indicator) has header bits that cannot be
            // trusted, its scrambling bits among them: in a badly received recording they were counted as scrambled
            if (tsPacket->tei)
                ++m_listedDamaged[pid];
            else
            {
                auto& [packets, scrambled] = m_listedPackets[pid];  // see packetsRead
                ++packets;
                if (tsPacket->sc != 0)
                    ++scrambled;
            }
        }
        demuxPacket(m_curPos, pid, demuxedData, discardSize, part, vect, lastPid);
        m_countedAhead = nullptr;
    }
    if (m_curPos < data + readedBytes)
    {
        m_tmpBufferLen = data + readedBytes - m_curPos;
        memmove(m_tmpBuffer, m_curPos, static_cast<size_t>(m_tmpBufferLen));
    }
    else if (m_tail)
    {
        // the last packet ended the block, and some of the bytes after it come with the next one
        m_tailLeft = m_curPos - (data + readedBytes);
        discardSize -= m_tailLeft;
    }

    return 0;
}

bool TSDemuxer::isSubtitlePid(const int pid) const
{
    const auto info = m_pmt.pidList.find(pid);
    if (info == m_pmt.pidList.end())
        return false;
    return info->second.m_streamType == StreamType::SUB_PGS || info->second.m_streamType == StreamType::SUB_TGS ||
           isDvbSubtitlePid(pid) || isAribPid(pid);
}

// The start of the video of the file is known and settled: no PES held at the start, and enough of its PES read that
// a picture shown before the first one would have come (canStart: the lowest time is among the first 32)
bool TSDemuxer::videoStartSettled() const
{
    if (m_firstVideoPTS == -1)
        return false;
    // a video track no longer held, with 32 PES read: a further video track held at its start that sends nothing more
    // (another program, a picture-in-picture track) does not keep the subtitles waiting
    for (const auto& [pid, pes] : m_videoPesOfPid)
        if (pes >= 32 && m_leadHeld.find(pid) == m_leadHeld.end())
            return true;
    return false;
}

bool TSDemuxer::timedFromSound(const int pid) const
{
    if (m_curFileNum != m_joinFirstFile || m_firstVideoPTS != -1)
        return false;
    const auto stream = m_pmt.pidList.find(pid);
    const int program = stream != m_pmt.pidList.end() ? stream->second.m_programNumber : -1;
    bool sound = false;
    for (const auto& [otherPid, info] : m_pmt.pidList)
    {
        if (program >= 0 && info.m_programNumber != program)
            continue;
        if (isVideoPID(info.m_streamType))
            return false;
        sound |= isSoundTrack(info);
    }
    return sound;
}

bool TSDemuxer::soundStartSettled(const int pid) const
{
    const auto stream = m_pmt.pidList.find(pid);
    const int program = stream != m_pmt.pidList.end() ? stream->second.m_programNumber : -1;
    bool any = false;
    for (const auto& [otherPid, info] : m_pmt.pidList)
    {
        if ((program >= 0 && info.m_programNumber != program) || !isSoundTrack(info))
            continue;
        if (m_firstPtsTime.find(otherPid) == m_firstPtsTime.end())
            continue;  // not begun: a track that comes in late does not move the start of the program
        // the first PES of a track of a type of sound are taken in runs, up to 16 (m_ptsPesSeen -1: done); of any
        // other, the start needs two PES (fileStartReference)
        const bool inRuns = isAudioStreamType(info.m_streamType) || info.m_soundDescriptor != 0;
        const auto seen = m_ptsPesSeen.find(otherPid);
        if (inRuns ? seen == m_ptsPesSeen.end() || seen->second != -1 : m_pesWithTime[otherPid] < 2)
            return false;
        if (!trackStartSettled(otherPid))
            return false;
        any = true;
    }
    return any;
}

int64_t TSDemuxer::subtitleBase(const int pid) const
{
    if (const int64_t clock = joinClockBaseFor(pid); clock != -1)
        return clock;
    // ** A LATER FILE OF A JOIN WHERE ITS PICTURE IS LAID. ** The join lays the picture of a file that does not go on
    // from the clock of the file before end to end with it, by their decoding times (endJoinFile, m_joinBase). Its
    // subtitles were timed from its own first picture, put after the file before counted to its last picture: they
    // came later than their picture by the pictures shown after the last one decoded there, less the pictures shown
    // before its own first decoding time, 80 ms after a recording that lost data at the split, and the subtitles of
    // each file after it with them. They are timed as its picture is laid, from the first decoding time of the video
    // the join is laid by, where that is the video of their program.
    if (const int64_t laid = joinLaidFirstDts(pid); laid != -1)
        return laid - m_joinBase + m_prevFileLen;
    // ** THE SUBTITLES OF A PROGRAM FROM ITS OWN PICTURE. ** In a multiplex whose programs run on clocks hours apart,
    // the subtitles of a program were timed from the lowest picture time of the whole file, that of another program,
    // and came hours after the end of their film. Where the file has video of more than one program, the PES of a
    // program taken, its subtitles among them, are timed from the first picture of their own program once it is known.
    if (m_firstVideoPtsOfProgram.size() > 1)
        if (const auto stream = m_pmt.pidList.find(pid);
            stream != m_pmt.pidList.end() && stream->second.m_programNumber >= 0)
            if (const auto own = m_firstVideoPtsOfProgram.find(stream->second.m_programNumber);
                own != m_firstVideoPtsOfProgram.end())
                return own->second;
    if (m_firstVideoPTS != -1)
        return m_firstVideoPTS;
    const auto own = m_firstPtsTime.find(pid);
    if (own != m_firstPtsTime.end() && timedFromSound(pid))
    {
        const int64_t reference = fileStartReference(pid);
        if (reference != -1)
        {
            // fileStartReference is on the 33 bit clock; the times here go on across a wrap (fullPts)
            static constexpr int64_t CLOCK_WRAP = 1LL << 33;
            int64_t d = (reference - own->second) % CLOCK_WRAP;
            if (d >= CLOCK_WRAP / 2)
                d -= CLOCK_WRAP;
            else if (d < -CLOCK_WRAP / 2)
                d += CLOCK_WRAP;
            return own->second + d;
        }
    }
    return m_firstPTS;
}

int64_t TSDemuxer::joinLaidFirstDts(const int pid) const
{
    if (!isJoinOfFiles() || m_curFileNum <= m_joinFirstFile || !m_joinBaseKnown)
        return -1;
    if (m_joinLaidPid >= 0)
    {
        const auto laid = m_joinVideoOfPid.find(m_joinLaidPid);
        const auto video = m_pmt.pidList.find(m_joinLaidPid);
        const auto sub = m_pmt.pidList.find(pid);
        if (laid == m_joinVideoOfPid.end() || video == m_pmt.pidList.end() || sub == m_pmt.pidList.end() ||
            video->second.m_programNumber != sub->second.m_programNumber)
            return -1;
        return laid->second.fileDts.first;
    }
    // laid by the first video of the file: only where the file has video of one program
    return m_firstVideoPtsOfProgram.size() <= 1 ? m_joinFileDts.first : -1;
}

// The subtitle packets that waited for the start of the video (m_subWait), handed on in the order they came
void TSDemuxer::handOnWaitingSubtitles(DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part,
                                       MemoryBlock*& vect, int& lastPid)
{
    if (m_subWait.empty() || m_subHandingOn)
        return;
    std::vector<uint8_t> packets = std::move(m_subWait);
    m_subWait.clear();
    m_subHandingOn = true;
    struct Restore
    {
        bool& flag;
        ~Restore() { flag = false; }
    } const restore{m_subHandingOn};
    for (size_t i = 0; i + TS_FRAME_SIZE <= packets.size(); i += TS_FRAME_SIZE)
    {
        uint8_t* pkt = packets.data() + i;
        demuxOnePacket(pkt, reinterpret_cast<TSPacket*>(pkt)->getPID(), demuxedData, discardSize, part, vect, lastPid);
    }
}

// One TS packet of a PID; a subtitle packet waits while the video of the file is held at its start (m_subWaitOn)
void TSDemuxer::demuxPacket(uint8_t* pkt, const int pid, DemuxedData& demuxedData, int64_t& discardSize,
                            const ClipPart* part, MemoryBlock*& vect, int& lastPid)
{
    // a subtitle of a file without video, before the start of its program's sound is settled (subtitleBase)
    if (!m_subWaitOn && !m_subWaitDone && !m_noSubtitleWait && !m_subHandingOn && m_firstVideoPTS == -1 &&
        m_acceptedPidCache[pid] && isSubtitlePid(pid) && timedFromSound(pid) && !soundStartSettled(pid))
    {
        m_subWaitOn = true;
        m_subWaitSoundPid = pid;
    }
    // ** AND FOR THE START OF AN AV1 PICTURE (#57). ** A program timed against its AV1 picture (fileStartReference) has
    // its start only when the picture's first PES held at the start are decided (skipsLeadingPes): the subtitles read
    // before were timed from the sound, and then placed against the picture, late by the time of the PES left out, so
    // that a cue could be cleared after the next one came. They wait until every AV1 track is decided.
    if (!m_subWaitOn && !m_subWaitDone && !m_noSubtitleWait && !m_subHandingOn && m_firstVideoPTS == -1 &&
        m_acceptedPidCache[pid] && isSubtitlePid(pid) && av1StartPending())
    {
        m_subWaitOn = true;
        m_subWaitForAv1 = true;
    }
    // A sound track of fewer PES than its start is taken from (a lone leftover PES, a short Opus track) never
    // settles: the subtitles waited to the end of the file, and came behind every other packet of it. They wait the
    // packets of a few seconds of a usual broadcast at most.
    // (not while an AV1 picture is held at its start: that is bounded by the PES it may hold)
    // ** AND FOR THE FIRST PICTURE OF THEIR OWN PROGRAM. ** In a multiplex whose programs run on clocks hours apart,
    // the subtitles of a program are timed from the first picture of their own program (subtitleBase). A subtitle
    // that came before that picture, with the picture of another program read, was timed from that one: hours away,
    // and the subtitles after it with it. They wait for their own picture now (ownPictureAwaited), also after the wait
    // at the start of the file has ended.
    if (!m_subWaitOn && !m_subWaitOwnDone && !m_noSubtitleWait && !m_subHandingOn && m_acceptedPidCache[pid] &&
        isSubtitlePid(pid) && ownPictureAwaited())
    {
        m_subWaitOn = true;
        m_subWaitOwn = true;
    }
    // the programs whose subtitles wait for their own first picture, also in the wait at the start of the file
    if (m_subWaitOn && ownPictureAwaited())
        for (const int program : m_awaitedPrograms)
            if (m_firstVideoPtsOfProgram.find(program) == m_firstVideoPtsOfProgram.end())
                m_subWaitOwnPrograms.insert(program);
    if (m_subWaitOn && m_subWaitSoundPid != -1 && ++m_subWaitPackets > SUB_WAIT_SOUND_PACKETS && !av1StartPending())
        endSubtitleWait(demuxedData, discardSize, part, vect, lastPid);
    if (m_subWaitOn && !m_subHandingOn && m_acceptedPidCache[pid] && isSubtitlePid(pid))
    {
        if (m_subWait.size() < SUB_WAIT_MAX)
        {
            m_subWait.insert(m_subWait.end(), pkt, pkt + TS_FRAME_SIZE);
            return;
        }
        endSubtitleWait(demuxedData, discardSize, part, vect, lastPid);  // and they no longer wait in this file
    }
    demuxOnePacket(pkt, pid, demuxedData, discardSize, part, vect, lastPid);
    // the start of the video is settled: the subtitles that waited for it go on, once the PES held at the start of the
    // file are all given back and the pictures shown before the first one have come (their lowest time is the start)
    if (m_subWaitOn && !m_givingBack && !m_subHandingOn &&
        (m_subWaitOwn || videoStartSettled() || (m_subWaitSoundPid != -1 && soundStartSettled(m_subWaitSoundPid)) ||
         m_subWaitForAv1) &&
        !av1StartPending() && !ownPictureAwaited())
        endSubtitleWait(demuxedData, discardSize, part, vect, lastPid);
}

// A subtitle track taken is of a program that the map gives video, the file has the video of another program read,
// and the first picture of its own program has not come yet; or it has come for a program whose subtitles waited
// for it, and the start of its video is not settled yet (its first 32 PES, none held, as the start of a video track
// is taken). Each program on its own: the subtitles of several programs may be taken. Found again only where a
// video PES was read since (m_awaitedKey).
bool TSDemuxer::ownPictureAwaited() const
{
    if (m_firstVideoPTS == -1 || m_noSubtitleWait)
        return false;
    const auto key = std::make_tuple(m_videoPesRead, m_firstVideoPtsOfProgram.size(), m_subWaitOwnPrograms.size(),
                                     m_leadHeld.size());
    if (key == m_awaitedKey)
        return !m_awaitedPrograms.empty();
    m_awaitedKey = key;
    m_awaitedPrograms.clear();
    for (const auto& [pid, info] : m_pmt.pidList)
    {
        const int program = info.m_programNumber;
        if (pid < 0 || pid >= 8192 || !m_acceptedPidCache[pid] || !isSubtitlePid(pid) || program < 0 ||
            m_awaitedPrograms.count(program))
            continue;
        bool hasVideo = false;
        int64_t pes = 0;
        bool held = false;
        for (const auto& [videoPid, video] : m_pmt.pidList)
            if (video.m_programNumber == program && isVideoPID(video.m_streamType))
            {
                hasVideo = true;
                if (const auto count = m_videoPesOfPid.find(videoPid); count != m_videoPesOfPid.end())
                    pes += count->second;
                held |= m_leadHeld.find(videoPid) != m_leadHeld.end();
            }
        if (!hasVideo)
            continue;
        if (m_firstVideoPtsOfProgram.find(program) == m_firstVideoPtsOfProgram.end())
        {
            if (!m_firstVideoPtsOfProgram.empty())
                m_awaitedPrograms.insert(program);
        }
        else if (m_subWaitOwnPrograms.count(program) && (pes < 32 || held))
            m_awaitedPrograms.insert(program);
    }
    return !m_awaitedPrograms.empty();
}

bool TSDemuxer::waitedForOwnPicture(const int pid) const
{
    const auto stream = m_pmt.pidList.find(pid);
    return m_subHandingOn && stream != m_pmt.pidList.end() &&
           m_subWaitOwnPrograms.count(stream->second.m_programNumber) != 0;
}

// An AV1 track that is muxed is still held at its start (skipsLeadingPes): one with the "AV01" descriptor or of stream
// type 0x06 without any descriptor (which is not known as AV1 before its first PES) whose start is not decided yet
bool TSDemuxer::av1StartPending() const
{
    if (!m_holdLeadVideo || !m_clipParts.empty())
        return false;
    for (const auto& [pid, info] : m_pmt.pidList)
        if (info.m_streamType == StreamType::PRIVATE_DATA && (info.m_av1Registration || info.m_bare) && pid >= 0 &&
            pid < 8192 && m_acceptedPidCache[pid] && m_leadPes[pid] != LEAD_PES_DONE)
            return true;
    return false;
}

void TSDemuxer::endSubtitleWait(DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part,
                                MemoryBlock*& vect, int& lastPid)
{
    m_subWaitOn = false;
    m_subWaitForAv1 = false;
    m_subWaitSoundPid = -1;
    m_subWaitPackets = 0;
    m_subWaitDone = true;
    if (m_subWaitOwn)
        m_subWaitOwnDone = true;
    m_subWaitOwn = false;
    // the subtitles of a program whose first picture did not come while they waited are timed as before
    for (const int program : m_subWaitOwnPrograms)
        if (m_firstVideoPtsOfProgram.find(program) == m_firstVideoPtsOfProgram.end())
            m_ownPictureMissing.insert(program);
    handOnWaitingSubtitles(demuxedData, discardSize, part, vect, lastPid);
}

// One TS packet of a PID from its payload on: the PES header and its times, and the payload into demuxedData
void TSDemuxer::demuxOnePacket(uint8_t* pkt, const int pid, DemuxedData& demuxedData, int64_t& discardSize,
                               const ClipPart* part, MemoryBlock*& vect, int& lastPid)
{
    const auto tsPacket = reinterpret_cast<TSPacket*>(pkt);
    // ** A PACKET WITHOUT PAYLOAD IS NOT READ PAST ITS END. ** An adaptation field that fills the whole packet leaves
    // no payload, and the PES start was looked for in the bytes after the packet: those of the next packet in a block
    // read, and past the end of the memory where the packet was one held back and given back alone (a damaged
    // stream, found by fuzzing). Such a packet carries nothing; the start code is looked for only inside the packet.
    if (tsPacket->getHeaderSize() >= TS_FRAME_SIZE)
        return;
    // a DVB subtitle track: where its counter skips, bytes of the PES are missing (DvbSubtitlePes::losses); not where
    // the stream declares a discontinuity, nor at the first packet of a later file of a join. Here, in the order the
    // packets are read into the PES, also for those that waited for the start of the video (demuxPacket).
    if (tsPacket->dataExists && m_acceptedPidCache[pid] && isDvbSubtitlePid(pid))
    {
        DvbSubtitlePes& sub = m_dvbSubtitles[pid];
        if (sub.counterFile == static_cast<int64_t>(m_curFileNum) &&
            tsPacket->counter != ((sub.lastCounter + 1) & 15) &&
            !(tsPacket->afExists && tsPacket->adaptiveField.length > 0 &&
              tsPacket->adaptiveField.discontinuityIndicator))
            sub.lossPending = true;
        sub.counterFile = static_cast<int64_t>(m_curFileNum);
        sub.lastCounter = static_cast<int>(tsPacket->counter);
    }
    uint8_t* frameData = pkt + tsPacket->getHeaderSize();
    const bool pesStartCode = frameData + 4 <= pkt + TS_FRAME_SIZE && frameData[0] == 0 && frameData[1] == 0 &&
                              frameData[2] == 1 && tsPacket->payloadStart;
    // A padding PES has no header and holds nothing: its 0xFF bytes were read as the flags of a PES with both times
    if (pesStartCode && frameData[3] == 0xBE)
        return;
    // nor is a PES header read past it: its flags, its length and its times lie in the packet, or the packet is a
    // damaged one, and is left (a header that goes on into the next packet is no stream's)
    if (pesStartCode && (frameData + PESPacket::HEADER_SIZE > pkt + TS_FRAME_SIZE ||
                         frameData + PESPacket::HEADER_SIZE + frameData[8] > pkt + TS_FRAME_SIZE))
    {
        if (m_acceptedPidCache[pid] && isDvbSubtitlePid(pid))
            m_dvbSubtitles[pid].lossPending = true;  // what it carried is missing from the PES
        return;
    }
    if (isAribPid(pid))
    {
        if (!m_acceptedPidCache[pid])
            return;
        demuxedData[pid];  // a track without a caption so far is a track all the same
        AribPes& sub = m_arib[pid];
        if (pesStartCode)
        {
            finishAribPes(pid, sub, demuxedData, discardSize);
            auto* pes = reinterpret_cast<PESPacket*>(frameData);
            const bool whole = frameData + PESPacket::HEADER_SIZE + PESPacket::PTS_SIZE <= pkt + TS_FRAME_SIZE;
            sub.pts = whole && (pes->flagsLo & 0x80) == 0x80 ? fullPts(pes->getPts(), pid) : -1;
            sub.waited = waitedForOwnPicture(pid);
        }
        const int64_t payloadLen = TS_FRAME_SIZE - (frameData - pkt);
        if (payloadLen > 0 && (pesStartCode || !sub.pes.empty()))
            sub.pes.insert(sub.pes.end(), frameData, frameData + payloadLen);
        return;
    }
    if (isTextStPid(pid))
    {
        if (!m_acceptedPidCache[pid])
            return;
        TextStPes& sub = m_textSt[pid];
        if (pesStartCode)
            finishTextStPes(pid, sub, demuxedData, discardSize);
        const int64_t payloadLen = TS_FRAME_SIZE - (frameData - pkt);
        if (payloadLen > 0 && (pesStartCode || !sub.pes.empty()))
            sub.pes.insert(sub.pes.end(), frameData, frameData + payloadLen);
        return;
    }
    if (part != nullptr && !pesStartCode && !m_partKeep[pid])
        return;
    if (!pesStartCode && m_leadDrop[pid])
    {
        m_leadHeld[pid].insert(m_leadHeld[pid].end(), pkt, pkt + TS_FRAME_SIZE);
        return;
    }
    if (m_joinSoundPid[pid] && tsPacket->dataExists && isJoinOfFiles())
        checkPesRest(pid, pesStartCode, tsPacket->counter);
    if (!pesStartCode && m_joinDrop[pid])
        return;
    // ** A SOUND TRACK BEGINS WITH ITS FIRST PES. ** A file cut from a clip or a recording begins inside a PES, and the
    // rest of it was handed on in front of the first PES header. Its bytes have no time. The TrueHD readers count the
    // access units from the start of the track to the time of the first PES and could not (the TrueHD of such a cut
    // came 30 ms early); each PES of LPCM begins with its header of the samples' layout, and the reader of DTS Express
    // tells a stream without a core by the first bytes it is given (a cut of a disc clip listed both as "Can't detect
    // stream type"); the other sound readers took the whole frames of those bytes and timed them from the first PES:
    // the sound of a cut MPEG-2 recording whose first PES header came after two whole AC-3 frames was muxed two frames
    // (64 ms) late. Such bytes are left out for every sound track, as in a part of a playlist. In a join they are only
    // before the first PES of the track in the source: the next file of a recording split by its recorder goes on
    // with the rest of the PES the file before ended in, and the files of a join are read without opening the source
    // again, so the track's first PES is still known (m_clipStartOfPid).
    // Sound is told as the start of a file without video tells it (isSoundTrack): by its stream type, or as stream type
    // 0x06 by the descriptor that names it. The AC-3 and E-AC-3 of a DVB recording, carried so, and Opus kept the old
    // rule: a cut DVB recording whose first sound PES header came after two whole AC-3 frames was 64 ms late.
    if (!pesStartCode && m_clipStartOfPid.find(pid) == m_clipStartOfPid.end())
        if (const auto info = m_pmt.pidList.find(pid); info != m_pmt.pidList.end() && isSoundTrack(info->second))
            return;
    // ** AND SO DOES AN AV1 TRACK HELD AT ITS START (#57). ** The rest of a PES cut in the middle is part of a temporal
    // unit that cannot be decoded, which skipsLeadingPes leaves out with the PES after it. Handed on, it also told the
    // reader that the stream has no temporal delimiters, where it had frames ahead of the first one: a stream of
    // tsMuxeR, in start codes, was then cut into units by its frame headers, and a 00 00 01 inside a key frame ended
    // its unit, so the first picture of the cut could not be decoded. A track of stream type 0x06 without any
    // descriptor is not known as AV1 before its first PES (av1Lead), and its bytes have no time either: the reader of
    // the low overhead format read the whole OBUs among them, which came before the first PES and took its time, and
    // the key frame after them was shown that much late. Such a track, whatever it carries, leaves them out as well, as
    // a sound track does (above), and the AC-3 of #48, written so, is a sound track.
    if (!pesStartCode && m_clipStartOfPid.find(pid) == m_clipStartOfPid.end() && m_holdLeadVideo && m_clipParts.empty())
        if (const auto info = m_pmt.pidList.find(pid);
            info != m_pmt.pidList.end() && (av1Lead(pid) == 2 || info->second.m_bare))
            return;
    if (pesStartCode)
    {
        const auto pesPacket = reinterpret_cast<PESPacket*>(frameData);
        auto streamInfo = m_pmt.pidList.find(pid);
        // a video stream ID: a track without a descriptor is held as AV1 (av1Lead)
        if (const uint8_t streamId = reinterpret_cast<const uint8_t*>(pesPacket)[3];
            streamId >= 0xE0 && streamId <= 0xEF)
            m_leadVideoId[pid] = true;
        // a held video PES of a part was kept when it came (keptInPart, before it was held): given back, it is not
        // asked again, as the part may have ended while it was held, which dropped all of them; its picture is
        // counted again (the hold took it out of the count)
        const bool givenBackVideo =
            m_givingBack && streamInfo != m_pmt.pidList.end() && isVideoPID(streamInfo->second.m_streamType);
        const bool leadSound = part != nullptr && m_leadPes[pid] != LEAD_PES_DONE &&
                               streamInfo != m_pmt.pidList.end() && !isVideoPID(streamInfo->second.m_streamType) &&
                               (pesPacket->flagsLo & 0x80) == 0x80;
        if (leadSound && m_leadHeld.find(pid) == m_leadHeld.end())
            m_partCutBeforeHold[pid] = m_partCut[pid];  // before the PES that may be the first held
        if (part != nullptr && givenBackVideo)
        {
            if ((pesPacket->flagsLo & 0x80) == 0x80)
                m_keptPictures[pid]++;
        }
        else if (part != nullptr &&
                 !keptInPart(*part, pid,
                             streamInfo != m_pmt.pidList.end() ? streamInfo->second.m_streamType : StreamType::RESERVED,
                             pesPacket, TS_FRAME_SIZE - (frameData - pkt)))
            return;
        if (part == nullptr && !m_clipParts.empty() && m_acceptedPidCache[pid] && streamInfo != m_pmt.pidList.end() &&
            streamInfo->second.m_streamType == StreamType::AUDIO_TRUE_HD && (pesPacket->flagsLo & 0x80) == 0x80)
            placeTrueHdInPart(pid, nullptr, pesPacket->getPts());
        m_leadDrop[pid] = false;
        if (m_leadPes[pid] != LEAD_PES_DONE && m_leadUndecided[pid] && (pesPacket->flagsLo & 0x80) == 0x80 &&
            streamInfo != m_pmt.pidList.end())
            resolveLeadPes(pid, streamInfo->second.m_streamType, demuxedData, discardSize, part, vect, lastPid);
        if (m_leadPes[pid] != LEAD_PES_DONE && streamInfo != m_pmt.pidList.end())
        {
            if ((pesPacket->flagsLo & 0x80) == 0x80)
            {
                const LeadPes lead =
                    skipsLeadingPes(pid, streamInfo->second.m_streamType, frameData + pesPacket->getHeaderLength(),
                                    pkt + TS_FRAME_SIZE, pkt);
                if (lead == LeadPes::Hold)
                {
                    m_leadDrop[pid] = true;
                    // the time of the first PES held of an AV1 picture: the span left out (getTrackStartInFile)
                    if (av1Lead(pid) != 0 && (pesPacket->flagsLo & 0x80) == 0x80)
                        m_leadHeldFirstPts.try_emplace(pid, pesPacket->getPts());
                    if (part != nullptr && isVideoPID(streamInfo->second.m_streamType) && m_keptPictures[pid] > 0)
                        m_keptPictures[pid]--;
                    // a video held at the start of the file: its subtitles wait for its start (m_subWaitOn)
                    if (isVideoPID(streamInfo->second.m_streamType) && m_firstVideoPTS == -1 && !m_subWaitDone &&
                        !m_noSubtitleWait)
                        m_subWaitOn = true;
                }
                else if (lead == LeadPes::GiveBack)
                    giveBackLeadPes(pid, demuxedData, discardSize, part, vect, lastPid);
                else
                {
                    const bool leftOut = m_leadHeld.erase(pid) != 0;
                    if (leadSound && leftOut)
                        if (const auto before = m_partCutBeforeHold.find(pid); before != m_partCutBeforeHold.end())
                        {
                            const int64_t step = m_partCut[pid].step;               // learnt from the PES left out
                            const int64_t heldFirst = m_partCut[pid].firstKeptPts;  // the first PES left out
                            m_partCut[pid] = before->second;
                            m_partCut[pid].step = step;
                            if (!keptInPart(*part, pid, streamInfo->second.m_streamType, pesPacket,
                                            TS_FRAME_SIZE - (frameData - pkt)))
                                return;  // with the PES left out it falls before the part
                            // ** THE SOUND OF THE PART STARTS AT ITS OWN TIME. ** The first frame kept was put where
                            // the first PES left out would have been: the sound of the part came early by the PES
                            // left out (48 ms for two of MP2). A gap of their time comes before it now, as the sound
                            // of a whole file starts at its own time (tsTrackStart). Only the first part holds PES
                            // (skipsLeadingPes), and its sound starts with the part.
                            int64_t gap = (pesPacket->getPts() - heldFirst) % (1LL << 33);  // across a wrap
                            if (gap < 0)
                                gap += 1LL << 33;
                            if (m_curFileNum == 0 && part->startCut && heldFirst >= 0 && gap > 0 && gap < 90000)
                            {
                                m_joinGaps[pid].emplace_back(0, gap * 100000 / 9);
                                m_partCut[pid].outPos += gap;  // where the part's sound ends, for the next part
                                // and where its first frame is placed (keptInPart)
                                m_partCut[pid].placedOff += gap;
                                LTRACE(LT_INFO, 2,
                                       "The sound of track " << pid << " begins " << (gap + 45) / 90
                                                             << " ms into the part the playlist plays, after PES "
                                                                "that do not begin with a frame: it starts after "
                                                                "a gap, at its own time.");
                            }
                        }
                }
                if (lead != LeadPes::Hold)
                    m_partCutBeforeHold.erase(pid);
            }
            else  // a PES without a time among the held ones stays with them
                m_leadDrop[pid] = m_leadHeld.find(pid) != m_leadHeld.end();
            if (m_leadDrop[pid])
            {
                m_leadHeld[pid].insert(m_leadHeld[pid].end(), pkt, pkt + TS_FRAME_SIZE);
                return;
            }
        }
        // ** A TRACK THAT BEGINS IN A LATER FILE OF A SPLIT RECORDING, AT ITS OWN TIME. ** Such a track was put at the
        // start of the file it begins in. Its first PES can lie before the first picture of that file, as the sound of
        // a broadcast comes up to a second or two ahead of its pictures: a second language that begins in the third
        // file of a recording split in three came late by that much, 0.9 s. Where the file goes on from the clock of
        // the file before (endJoinFile), the track starts at its own time on that clock; the start of a file of a
        // clock of its own is as before. Only a track of the program whose video the clock was taken from: one of
        // another program, as a radio service of a multiplex, runs on a clock of its own, hours away, and keeps the
        // start of the file, as before; so does a track whose time lies more than an hour after that clock, or more
        // than 10 s before it.
        int64_t clipStart = m_prevFileLen;
        if (m_joinClockBase != -1 && (pesPacket->flagsLo & 0x80) == 0x80 && isJoinOfFiles() &&
            m_clipStartOfPid.find(pid) == m_clipStartOfPid.end() && onJoinClock(pid, m_joinClockBaseProgram))
        {
            const int64_t onClock = clockDelta(pesPacket->getPts(), m_joinClockBase);
            if (onClock >= -10 * 90000 && onClock <= 3600LL * 90000)
                clipStart = (std::max)(int64_t{0}, m_prevFileLen + onClock);
        }
        m_clipStartOfPid.try_emplace(pid, clipStart);

        // the pictures of a video that is counted at a joint (endJoinFile), also those without a time
        if (streamInfo != m_pmt.pidList.end() && isCountedVideo(streamInfo->second.m_streamType) &&
            pkt != m_countedAhead && (isJoinOfFiles() || m_noteVideoOfPid))
        {
            m_joinVideoOfPid[pid].pictures.beginPes(streamInfo->second.m_streamType, pesPacket);
        }

        if ((pesPacket->flagsLo & 0x80) == 0x80)
        {
            const int64_t curPts = fullPts(pesPacket->getPts(), pid);
            int64_t curDts = curPts;

            if ((pesPacket->flagsLo & 0xc0) == 0xc0)
                curDts = fullPts(pesPacket->getDts(), pid);

            if (m_acceptedPidCache[pid])
            {
                // (the first picture of a clock that begins at 0: its decoding time, and the times after it, are
                // counted a period of the clock apart from its own)
                const bool firstOfTrack = m_videoFirstPtsOfPid.find(pid) == m_videoFirstPtsOfPid.end();
                const int64_t shown = firstOfTrack ? curDts + clockDelta(curPts, curDts) : curPts;
                noteSourceTime(pid, shown * 100000 / 9, 100000 / 9, m_curFileNum);
            }

            // TrueHD is also read from before and after a part (placeTrueHdInPart), and does not make it longer. The
            // length of a part cut at its start is told by the other tracks, where there is one.
            bool ofPart = true;
            if (part != nullptr && streamInfo != m_pmt.pidList.end() &&
                streamInfo->second.m_streamType == StreamType::AUDIO_TRUE_HD)
            {
                const int64_t pts = pesPacket->getPts();
                ofPart = (!part->startCut || clockDelta(pts, part->firstShown()) >= 0) &&
                         (part->endPts < 0 || clockDelta(pts, part->shownEnd) < 0);
                if (ofPart && part->startCut)
                {
                    if (m_trueHdSpan.first == -1)
                        m_trueHdSpan.first = pts;
                    m_trueHdSpan.second = pts;
                    ofPart = false;
                }
            }
            if (ofPart && (m_lastPTS == -1 || curPts > m_lastPTS))
                m_lastPTS = curPts;

            if (ofPart && (m_firstPTS == -1 || curPts < m_firstPTS))
                m_firstPTS = curPts;

            if (streamInfo != m_pmt.pidList.end() && isVideoPID(streamInfo->second.m_streamType))
            {
                // ** A DAMAGED TIME IS NOT THE START. ** The video starts at its lowest PTS, as its pictures come in
                // decoding order, a fraction of a second apart. A PES header damaged by bad reception can carry any
                // time: one two hours below the rest made that the start, and the sound of the recording was placed
                // two hours after its picture, in the listing and in the mux (2.20.0 was not affected). A picture
                // shown before the first PES of its track comes a few frames before it and among its first PES: a
                // PTS more than 2 seconds below the first of its track, or after its first 32 PES, is no start now.
                // That holds for a stream whose times jump back as well, as a test stream played in a loop: its lowest
                // time, 11 seconds below the first and minutes into the file, was its start.
                static constexpr int64_t CLOCK_WRAP = 1LL << 33;
                static constexpr int START_PICTURES = 32;  // PES of a video track that may hold its lowest time
                const auto [anchor, firstOfPid] = m_videoFirstPtsOfPid.try_emplace(pid, curPts);
                const int pesOfPid = ++m_videoPesOfPid[pid];
                int64_t below = (anchor->second - curPts) % CLOCK_WRAP;
                if (below >= CLOCK_WRAP / 2)
                    below -= CLOCK_WRAP;
                else if (below < -CLOCK_WRAP / 2)
                    below += CLOCK_WRAP;
                const bool canStart = firstOfPid || (pesOfPid <= START_PICTURES && below <= 2 * 90000);
                // ** AND THE FIRST PICTURE OF THE FILE ACROSS A WRAP, TOO. ** Where the clock wraps among the first
                // PES of a file, as where its sound before the first picture lies just below the wrap, the PES times
                // after it run on in the next period of the clock (fullPts). Two times within 2 s of each other but a
                // period of the clock apart are compared as the clock counts them (as for a program, below); the time
                // kept is that of the PES, as read.
                if (m_firstVideoPTS == -1)
                    m_firstVideoPTS = curPts;
                else if (canStart)
                {
                    const int64_t ahead = clockDelta(m_firstVideoPTS, curPts);
                    const bool acrossWrap =
                        (curPts - m_firstVideoPTS >= CLOCK_WRAP / 2 || m_firstVideoPTS - curPts >= CLOCK_WRAP / 2) &&
                        ahead >= -2 * 90000 && ahead <= 2 * 90000;
                    if (acrossWrap ? ahead > 0 : curPts < m_firstVideoPTS)
                        m_firstVideoPTS = curPts;
                }
                if (const int program = streamInfo->second.m_programNumber; program >= 0)
                {
                    // ** EARLIER, ACROSS A WRAP OF THE CLOCK. ** The programs of a multiplex each have a clock of their
                    // own, and the PES of the others between two of this one can make the count of wraps differ from
                    // one PES of a track to the next: a B picture shown before the first I picture then looked a day
                    // later, the start stayed at the I picture, and the sound of such a program came early by the
                    // pictures between (83 ms in a feed of 8 programs). The start of a track is among its first PES
                    // (canStart), so the two times are compared as the clock counts them, across a wrap.
                    const auto [low, isNew] = m_firstVideoPtsOfProgram.try_emplace(program, curPts);
                    int64_t ahead = (low->second - curPts) % CLOCK_WRAP;
                    if (ahead >= CLOCK_WRAP / 2)
                        ahead -= CLOCK_WRAP;
                    else if (ahead < -CLOCK_WRAP / 2)
                        ahead += CLOCK_WRAP;
                    if (!isNew && canStart && ahead > 0)
                        low->second = curPts;
                    m_firstSeenVideoPtsOfProgram.try_emplace(program, curPts);
                }
                if (m_firstSeenVideoPTS == -1)
                    m_firstSeenVideoPTS = curPts;
                if (m_firstVideoPid == -1)
                    m_firstVideoPid = pid;
                m_videoPesRead++;
                // (a later file of a join that begins with a second field: its decoding times are taken from its
                // first whole picture on, see m_joinFieldFirst)
                bool loneSecondField = false;
                int pesField = -1;  // fieldOfPes of the PES
                // (of a later file whose PES carry no DTS from this one on, how the join reads the file: before the
                // PES is taken, see the PES marks below)
                if (isJoinOfFiles() && m_acceptedPidCache[pid] && !m_reframedPid[pid] &&
                    streamInfo->second.m_streamType == StreamType::VIDEO_H264 && (pesPacket->flagsLo & 0xc0) != 0xc0)
                {
                    ShownStep& counted = m_joinVideoOfPid[pid].shown;
                    if (!counted.decodeTimes && counted.countedStart == -2)
                    {
                        counted.countedStart = -1;
                        if (m_curFileNum > m_joinFirstFile && m_curFileNum < m_joinFiles.size() &&
                            !isStreamFile(unquoteStr(m_joinFiles[m_curFileNum])))
                            (void)fileVideoStart(unquoteStr(m_joinFiles[m_curFileNum]), pid, &counted);
                    }
                }
                if ((isJoinOfFiles() || m_laterJoinProbe) && pid == m_firstVideoPid &&
                    streamInfo->second.m_streamType == StreamType::VIDEO_H264)
                {
                    bool complete = true;
                    std::vector<uint8_t> start =
                        pesStart(pkt, pid, frameData + pesPacket->getHeaderLength(), 16384, &complete);
                    bool intra = false;
                    bool pocType2 = false;
                    const int field = fieldOfPes(start.data(), start.data() + start.size(), intra, pocType2);
                    pesField = field;
                    if (m_laterJoinProbe && (field == 1 || field == 2))
                        m_joinVideoOfPid[pid].shown.fieldPes = true;
                    if (m_laterJoinProbe && (pesPacket->flagsLo & 0xc0) != 0xc0)
                    {
                        ShownStep& shown = m_joinVideoOfPid[pid].shown;
                        const FieldCount& count = m_fieldCount[pid];
                        // (on one period of the clock, as the times of the PES, noteTime: the first PES can be read
                        // in the period before the rest)
                        if (shown.fieldTimes.size() < 64)
                            shown.fieldTimes.emplace_back(
                                shown.fieldTimes.empty()
                                    ? curPts
                                    : shown.fieldTimes[0].first + clockDelta(curPts, shown.fieldTimes[0].first),
                                count.fields);
                        shown.fieldSeen = count.fieldPictures > 0;
                        shown.countedTick = count.tick;
                        shown.fieldReorder = count.reorder;
                    }
                    // ** ONLY WHERE THE READER TAKES THE SAME FIRST FIELD. ** The reader takes the parity of the
                    // first field once, from the I pictures at the start of the stream, and not with picture order
                    // counts of type 2 (H264StreamReader::additionalStreamCheck). Where the stream could make the two
                    // rules part (an I picture coded as a frame, an I picture of two I fields, I fields of both
                    // parities, picture order counts of type 2), no field is passed over: the join lays the file from
                    // its first decoding time, as before.
                    if (field >= 0 && (pocType2 || (intra && field == 0) || (intra && m_joinOpenField) ||
                                       (intra && m_joinFieldFirst != -1 && field - 1 != m_joinFieldFirst)))
                        m_joinFieldRuleShared = false;
                    if (field > 0 && intra && !m_joinOpenField && m_joinFieldFirst == -1)
                        m_joinFieldFirst = field - 1;  // the first field of a frame, as its first I picture has it
                    const bool second = field > 0 && m_joinFieldFirst != -1 && field - 1 != m_joinFieldFirst;
                    const bool laterFile = m_laterJoinProbe || m_curFileNum > m_joinFirstFile;
                    loneSecondField = m_joinFieldRuleShared && second && !m_joinOpenField && laterFile &&
                                      m_fileFirstDts.find(pid) == m_fileFirstDts.end();
                    m_joinOpenField = field > 0 && !second;
                }
                // (of a later file of a join: the kind of its first picture, fileVideoStart)
                if (const StreamType type = streamInfo->second.m_streamType;
                    m_laterJoinProbe && !loneSecondField && m_fileFirstDts.find(pid) == m_fileFirstDts.end() &&
                    (type == StreamType::VIDEO_H264 || type == StreamType::VIDEO_H265 ||
                     type == StreamType::VIDEO_MPEG1 || type == StreamType::VIDEO_MPEG2 ||
                     type == StreamType::VIDEO_VC1 || type == StreamType::VIDEO_H266))
                {
                    bool complete = true;
                    const auto start = pesStart(pkt, pid, frameData + pesPacket->getHeaderLength(), 16384, &complete);
                    m_fileStartKind[pid] = type == StreamType::VIDEO_H264 || type == StreamType::VIDEO_H265
                                               ? startKind(start, type == StreamType::VIDEO_H265)
                                               : otherStartKind(start, type);
                }
                if (!loneSecondField)
                    m_fileFirstDts.try_emplace(pid, curDts);
                const int64_t holesBefore = m_videoHoles;
                const int jumpsBefore = m_videoJumps;
                const bool forward = m_gapVideoPrev == -1 || curDts > m_gapVideoPrev;
                if (pid == m_firstVideoPid)
                {
                    // a jump of the picture's own time, forwards or back, is a discontinuity, not a gap
                    if (m_gapVideoPrev != -1 &&
                        (curDts - m_gapVideoPrev > 2 * 90000 || curDts < m_gapVideoPrev - 2 * 90000))
                        m_videoJumps++;
                    // a hole in the picture's decoding times: a step of more than three and a half times the step
                    // before, up to the jump above, as where pictures were lost and the continuity counter, over 16
                    // packets or a multiple, cannot tell (noteSoundGap). Field and frame pictures, and a change
                    // between 50 and 25 pictures a second, step by 2 or 2.5 times.
                    else if (m_gapVideoPrev != -1 && curDts > m_gapVideoPrev && !m_videoTimesReordered)
                    {
                        const int64_t step = curDts - m_gapVideoPrev;
                        if (m_videoStep > 0 && 2 * step > 7 * m_videoStep)
                            m_videoHoles++;
                        m_videoStep = step;
                    }
                    // a video whose PES give only a presentation time and come in decoding order steps back and
                    // forth: its steps say nothing of a hole, and none is looked for in it
                    else if (m_gapVideoPrev != -1 && curDts < m_gapVideoPrev && (pesPacket->flagsLo & 0xc0) != 0xc0 &&
                             ++m_videoBackSteps >= 3)  // three: one damaged time steps back once
                        m_videoTimesReordered = true;

                    // (as noteVideoLoss tells it)
                    if (m_gapVideoShown != -1 && curPts - m_gapVideoShown > 10 * 90000 && forward)
                        m_videoJumpOn = {m_gapVideoPrev, curDts};
                    m_gapVideoShown = curPts;
                    m_gapVideoPrev = curDts;
                    if (m_videoSpanDts.first == -1)
                        m_videoSpanDts.first = curDts;
                    m_videoSpanDts.second = (std::max)(m_videoSpanDts.second, curDts);
                }
                // the first video of another program: its times, as above (pictureOf)
                PictureClock* other = nullptr;
                if (pid != m_firstVideoPid)
                {
                    const auto first = m_pmt.pidList.find(m_firstVideoPid);
                    const int program = streamInfo->second.m_programNumber;
                    if (first != m_pmt.pidList.end() && program != first->second.m_programNumber &&
                        m_programVideoPid.try_emplace(program, pid).first->second == pid)
                        other = &m_programPicture[pid];
                }
                const int64_t otherHoles = other != nullptr ? other->holes : 0;
                const int otherJumps = other != nullptr ? other->jumps : 0;
                const bool otherForward = other == nullptr || other->prev == -1 || curDts > other->prev;
                if (other != nullptr)
                {
                    PictureClock& c = *other;
                    if (c.prev != -1 && (curDts - c.prev > 2 * 90000 || curDts < c.prev - 2 * 90000))
                        c.jumps++;
                    else if (c.prev != -1 && curDts > c.prev && !c.reordered)
                    {
                        const int64_t step = curDts - c.prev;
                        if (c.step > 0 && 2 * step > 7 * c.step)
                            c.holes++;
                        c.step = step;
                    }
                    else if (c.prev != -1 && curDts < c.prev && (pesPacket->flagsLo & 0xc0) != 0xc0 &&
                             ++c.backSteps >= 3)
                        c.reordered = true;
                    c.prev = curDts;
                }
                // a hole in the video's times, or a jump forward, where its reader takes up the loss: the picture goes
                // on at its own time after it, and the sound need not stay with it (noteSoundGap)
                if (m_acceptedPidCache[pid] && !m_reframedPid[pid] && takesLossMarks(streamInfo->second.m_streamType) &&
                    noteVideoLoss(pid, curPts, curDts, tsPacket->tei))
                {
                    if (pid == m_firstVideoPid)
                    {
                        m_videoHolesCovered += m_videoHoles - holesBefore;
                        if (forward)
                            m_videoJumpsCovered += m_videoJumps - jumpsBefore;
                    }
                    else if (other != nullptr)
                    {
                        other->holesCovered += other->holes - otherHoles;
                        if (otherForward)
                            other->jumpsCovered += other->jumps - otherJumps;
                    }
                }
                // ** THE PICTURES OF A LATER FILE OF CODED FIELDS ARE SHOWN AS THEIR PES SAYS. ** (H264StreamReader)
                // Each PES of H.264 in a join of files: how long after its decoding it is shown, 0 to 10 s
                // ** AND WHERE THE FILE GIVES NO DECODING TIMES, AS ITS DECODING IS COUNTED. ** A PES without a DTS was
                // taken as shown at its decoding: in a file without DTS, the first field of each later file was shown
                // as soon after its decoding as the last field of the file before, and the pictures of the file came
                // 120 to 280 ms late against its sound. Its decoding time is that of the first PES of the file, as
                // the join lays the file (fileVideoStart, ShownStep::lead), plus a step for each field before it.
                if (isJoinOfFiles() && m_acceptedPidCache[pid] && !m_reframedPid[pid] &&
                    streamInfo->second.m_streamType == StreamType::VIDEO_H264 && (pesPacket->flagsLo & 0x80) == 0x80)
                {
                    int64_t decodedAt = curDts;
                    ShownStep& counted = m_joinVideoOfPid[pid].shown;
                    const FieldCount& fields = m_fieldCount[pid];
                    if (counted.countedBase == -1)
                    {
                        counted.countedBase = fields.fields;
                        counted.countedFieldBase = fields.fieldPictures;
                    }
                    counted.countedFields = fields.fields - counted.countedBase;
                    counted.countedSeenField = fields.fieldPictures > counted.countedFieldBase;
                    counted.countedTick = fields.tick;
                    if ((pesPacket->flagsLo & 0xc0) != 0xc0 && !counted.decodeTimes)
                        if (const int64_t at = counted.countedDecode(); at != -1)
                        {
                            decodedAt = at;
                            // (learnt after the first TIMES PES, which the lead is taken from)
                            static constexpr int TIMES = 64;      // PES
                            static constexpr int BLOCK = 32;      // PES
                            static constexpr int64_t NEAR = 900;  // ticks, less than a field
                            // (across a wrap: the times of the PES go on past it, fullPts, the count is on the
                            // clock of the file as read alone)
                            const int64_t shown = clockDelta(curPts, decodedAt);
                            if (counted.countedLearnt < 2 * TIMES)
                            {
                                if (counted.countedLearnt >= TIMES)
                                    counted.countedFloor = (std::min)(counted.countedFloor, shown);
                                // (a least lead below 0, or of more than twice the depth the stream reorders by, is a
                                // count from a start that does not go on with the rest, as a picture left of a cut
                                // before it, or a lead taken from PES of several fields: the pictures are shown as
                                // soon as their order lets them)
                                if (++counted.countedLearnt == 2 * TIMES)
                                {
                                    const auto fine =
                                        counted.countedFine.first > 0 ? counted.countedFine : counted.fineStep();
                                    const int64_t depth = ShownStep::stepsOf((std::max)(counted.reorder, 1) * 2, fine);
                                    if (fine.first > 0 &&
                                        (counted.countedFloor < 0 || counted.countedFloor > 2 * depth))
                                        counted.countedFloor = 0;
                                }
                            }
                            else if (shown < counted.countedFloor - NEAR || shown > counted.countedFloor + 90000)
                            {
                                counted.countedShift += shown - counted.countedFloor;
                                decodedAt = curPts - counted.countedFloor;
                                counted.countedBlockMin = INT64_MAX;
                                counted.countedBlock = 0;
                            }
                            else
                            {
                                counted.countedBlockMin = (std::min)(counted.countedBlockMin, shown);
                                if (++counted.countedBlock == BLOCK)
                                {
                                    if (counted.countedBlockMin > counted.countedFloor + NEAR)
                                        counted.countedShift += counted.countedBlockMin - counted.countedFloor;
                                    counted.countedBlockMin = INT64_MAX;
                                    counted.countedBlock = 0;
                                }
                            }
                        }
                    counted.fieldPes = counted.fieldPes || pesField == 1 || pesField == 2;
                    const int64_t lead =
                        (std::min)((std::max)(clockDelta(curPts, decodedAt), int64_t{0}), int64_t{10 * 90000});
                    m_soundJumps[pid].push_back(TimeJump{
                        m_handedBytes[pid], curPts * 100000 / 9,
                        MPEGStreamReader::LOSS_MARK_JOINED + lead * MPEGStreamReader::LOSS_MARK_DTS, PES_MARK});
                }
                // the times of the pictures of a clip or a file, as the output has them (PictureLine)
                if (!m_clipParts.empty() && pid == m_firstVideoPid)
                    takePicture(m_pictureLine, pid, curDts, curPts, (pesPacket->flagsLo & 0xc0) == 0xc0);
                if (isJoinOfFiles())
                {
                    JoinVideo& video = m_joinVideoOfPid[pid];
                    takePicture(video.line, pid, curDts, curPts, (pesPacket->flagsLo & 0xc0) == 0xc0);
                    if (video.line.lastDamaged() && !video.lineTail.times.empty())
                        video.lineTail.times.pop_back();
                    noteShown(video.lineTail, curPts - video.line.shift(), (pesPacket->flagsLo & 0xc0) == 0xc0);
                }
                if (pid == m_firstVideoPid && isJoinOfFiles())
                {
                    if (m_joinFileDts.first == -1 && !loneSecondField)
                        m_joinFileDts.first = curDts;
                    m_joinFileDts.second = (std::max)(m_joinFileDts.second, curDts);
                }
                const auto damageSoFar = m_damage.find(pid);
                const int64_t lostSoFar = damageSoFar != m_damage.end() ? damageSoFar->second.lost : 0;
                // and of each video track of a multiplex, on its own clock (joinVideoPid)
                if (isJoinOfFiles() || m_noteVideoOfPid)
                {
                    JoinVideo& own = m_joinVideoOfPid[pid];
                    if (own.fileDts.first == -1 && !loneSecondField)
                        own.fileDts.first = curDts;
                    own.fileDts.second = (std::max)(own.fileDts.second, curDts);
                    own.clock.note(curDts);
                    if (own.firstDts == -1)
                        own.firstDts = curDts;
                    if (own.step == -1 && curDts > own.firstDts)
                    {
                        own.step = curDts - own.firstDts;
                        own.stepShown = (pesPacket->flagsLo & 0xc0) != 0xc0;
                    }
                    noteReorder(own.shown, pkt, pid, frameData + pesPacket->getHeaderLength(),
                                streamInfo->second.m_streamType);
                    own.shown.noteTime(curPts, curDts, (pesPacket->flagsLo & 0xc0) == 0xc0, lostSoFar);
                    if (isJoinOfFiles() && (pesPacket->flagsLo & 0x80) == 0x80)
                        noteShown(m_joinShownTail[pid], curPts, (pesPacket->flagsLo & 0xc0) == 0xc0);
                    if (const int program = streamInfo->second.m_programNumber; program >= 0)
                        if (const auto [last, isNew] = m_joinLastPtsOfProgram.try_emplace(program, curPts);
                            !isNew && curPts > last->second)
                            last->second = curPts;
                }
                if (curPts > m_lastVideoPTS)
                    m_lastVideoPTS = curPts;
                if (m_lastVideoDTS == -1)
                    m_lastVideoDTS = curDts;
                if (m_videoDtsGap == -1 && curDts > m_lastVideoDTS)
                {
                    m_videoDtsGap = curDts - m_lastVideoDTS;
                    m_videoDtsGapShown = (pesPacket->flagsLo & 0xc0) != 0xc0;
                }
                noteReorder(m_videoShownStep, pkt, pid, frameData + pesPacket->getHeaderLength(),
                            streamInfo->second.m_streamType);
                m_videoShownStep.noteTime(curPts, curDts, (pesPacket->flagsLo & 0xc0) == 0xc0, lostSoFar);
                if (part != nullptr)
                {
                    if (m_partLastVideoDts != -1 && curDts > m_partLastVideoDts &&
                        (m_partVideoStep <= 0 || curDts - m_partLastVideoDts < m_partVideoStep))
                        m_partVideoStep = curDts - m_partLastVideoDts;
                    m_partLastVideoDts = curDts;
                }
            }
            // ** AND SO DOES AV1. ** An AV1 track (stream type 0x06 with the AV1 registration) is no video PID of the
            // program map, and after lost packets of it every frame came early by them, to the end: its reader takes
            // the same marks.
            else if (streamInfo != m_pmt.pidList.end() && streamInfo->second.m_streamType == StreamType::PRIVATE_DATA &&
                     streamInfo->second.m_av1Registration && m_acceptedPidCache[pid] && !m_reframedPid[pid])
                noteVideoLoss(pid, curPts, curDts, tsPacket->tei);
            // the second look at the file hands on its sound alone (soundAhead)
            if (m_aheadLook && streamInfo != m_pmt.pidList.end() &&
                (isVideoPID(streamInfo->second.m_streamType) || streamInfo->second.m_av1Registration))
                noteClockStep(pid, curPts);

            // the start of the sound of an Opus track, from its second PES (OpusStart)
            if (streamInfo != m_pmt.pidList.end() && streamInfo->second.m_streamType == StreamType::PRIVATE_DATA &&
                streamInfo->second.m_opusRegistration)
            {
                OpusStart& opus = m_opusStart[pid];
                if (opus.pes == 0)
                {
                    opus.pes = 1;
                    opus.pts = curPts;
                }
                else if (opus.pes == 1)
                {
                    opus.pes = 2;
                    // Only for a first PES that trims its start. A fix of more than the longest trim there can be
                    // (13 bits of samples) is no fix: the two PES are not one after the other.
                    static constexpr int64_t WRAP = 1LL << 33;
                    static constexpr int64_t LONGEST = 0x1FFFLL * 90000 / 48000;
                    int64_t fix = (curPts - opus.first.kept * 90000 / 48000 - opus.pts) % WRAP;
                    if (fix >= WRAP / 2)
                        fix -= WRAP;
                    else if (fix < -WRAP / 2)
                        fix += WRAP;
                    if (opus.first.startTrim > 0 && opus.first.kept > 0 && fix >= -LONGEST && fix <= LONGEST)
                        opus.fix = fix;
                    opus.first.pending.clear();
                    opus.first.pending.shrink_to_fit();
                }
            }
            // (fileStartReference) noted before the first time and its runs below, which are one if/else chain
            if (m_pesWithTime[pid] < 2)
                ++m_pesWithTime[pid];
            if (const uint8_t streamId = reinterpret_cast<const uint8_t*>(pesPacket)[3];
                streamId >= 0xE0 && streamId <= 0xEF)
                m_pesVideoId[pid] = true;
            else if (const uint8_t* data = frameData + pesPacket->getHeaderLength();
                     data + 4 <= pkt + TS_FRAME_SIZE && data[0] == 0 && data[1] == 0 && data[2] == 1 &&
                     (data[3] == 0x10 || data[3] == 0x12))
                m_pesVideoId[pid] = true;
            if (m_noteLastPts)
                m_lastPesPts[pid] = curPts;
            if (m_firstPtsTime.find(pid) == m_firstPtsTime.end())
                m_firstPtsTime[pid] = curPts;
            // ** A FIRST PES ON ANOTHER CLOCK IS NOT THE START. ** A recording can begin with a few PES left in the
            // receiver from before, on a time base hours away from the rest: the sound of such a recording was placed
            // 9.7 hours after its video, where the video reader had left its own leftover picture out, and a cut had
            // no sound. The leftover can be one PES of picture and three of sound.
            //
            // ** NOR IS A DAMAGED ONE. ** Bad reception can damage the time of any of the first PES, and the track
            // then started at a damaged time, hours from its picture.
            //
            // The first PES of a sound or video track are taken in runs: PES within 10 seconds of each other (on a 33
            // bit clock), as PES of sound and picture come a fraction of a second apart. A PES that comes back near an
            // earlier run belongs to it. The track starts at the first PES of the latest run of two or more: after a
            // leftover, at the run that follows it; a damaged PES is a run of one and is passed over. Where no run of
            // two is found, as a still picture can be sent more than 10 seconds apart, the track keeps its first time.
            // The runs are taken over the first 16 PES. Subtitles can be minutes apart and are left as they are.
            // Sound includes a track of stream type 0x06 whose descriptor names its codec, as the AC-3 and E-AC-3 of
            // a DVB broadcast are carried.
            else if (streamInfo != m_pmt.pidList.end() &&
                     (isAudioStreamType(streamInfo->second.m_streamType) || streamInfo->second.m_soundDescriptor != 0 ||
                      isVideoPID(streamInfo->second.m_streamType)) &&
                     m_ptsPesSeen[pid] >= 0)
            {
                static constexpr int START_PES_MAX = 15;  // PES after the first that are taken in runs
                const int seen = ++m_ptsPesSeen[pid];
                static constexpr int64_t CLOCK_WRAP = 1LL << 33;
                auto farApart = [](const int64_t a, const int64_t b)
                {
                    int64_t step = (a - b) % CLOCK_WRAP;
                    if (step >= CLOCK_WRAP / 2)
                        step -= CLOCK_WRAP;
                    else if (step < -CLOCK_WRAP / 2)
                        step += CLOCK_WRAP;
                    return step > 10 * 90000 || step < -10 * 90000;
                };
                // the track's start moves from one PES time to another, and the video's own references with it, where
                // the old time was the lowest or the first seen
                auto moveStart = [&](const int64_t from, const int64_t to)
                {
                    m_firstPtsTime[pid] = to;
                    if (!isVideoPID(streamInfo->second.m_streamType))
                        return;
                    m_videoFirstPtsOfPid[pid] = to;
                    if (m_firstVideoPTS == from)
                        m_firstVideoPTS = to;
                    if (m_firstSeenVideoPTS == from)
                        m_firstSeenVideoPTS = to;
                    if (const int program = streamInfo->second.m_programNumber; program >= 0)
                    {
                        if (auto low = m_firstVideoPtsOfProgram.find(program);
                            low != m_firstVideoPtsOfProgram.end() && low->second == from)
                            low->second = to;
                        if (auto first = m_firstSeenVideoPtsOfProgram.find(program);
                            first != m_firstSeenVideoPtsOfProgram.end() && first->second == from)
                            first->second = to;
                    }
                };
                std::vector<StartRun>& runs = m_startRuns[pid];
                if (runs.empty())
                    runs.push_back({m_firstPtsTime[pid], m_firstPtsTime[pid], m_firstPtsTime[pid], 1});
                const auto joined = std::find_if(runs.rbegin(), runs.rend(),
                                                 [&](const StartRun& run) { return !farApart(curPts, run.last); });
                if (joined != runs.rend())
                {
                    joined->last = curPts;
                    joined->low = (std::min)(joined->low, curPts);
                    ++joined->count;
                }
                else
                    runs.push_back({curPts, curPts, curPts, 1});
                const auto chosen =
                    std::find_if(runs.rbegin(), runs.rend(), [](const StartRun& run) { return run.count >= 2; });
                const StartRun& run = chosen != runs.rend() ? *chosen : runs.front();
                if (run.first != m_firstPtsTime[pid])
                {
                    moveStart(m_firstPtsTime[pid], run.first);
                    // a picture of the run shown before its first PES (decoding order) is its lowest time
                    if (isVideoPID(streamInfo->second.m_streamType))
                    {
                        if (run.low < m_firstVideoPTS)
                            m_firstVideoPTS = run.low;
                        if (const int program = streamInfo->second.m_programNumber; program >= 0)
                            if (auto low = m_firstVideoPtsOfProgram.find(program);
                                low != m_firstVideoPtsOfProgram.end() && run.low < low->second)
                                low->second = run.low;
                    }
                }
                if (seen >= START_PES_MAX)
                {
                    m_ptsPesSeen[pid] = -1;
                    runs.clear();
                }
            }
            if (m_reportDamage && m_acceptedPidCache[pid])
                m_damagePts[pid] = curPts;

            if (m_acceptedPidCache[pid] && streamInfo != m_pmt.pidList.end() &&
                (isAudioStreamType(streamInfo->second.m_streamType) || streamInfo->second.m_soundDescriptor != 0 ||
                 streamInfo->second.m_opusRegistration) &&
                !isDvbSubtitlePid(pid))
                noteSoundTime(pid, curPts);

            if (m_acceptedPidCache[pid] && streamInfo != m_pmt.pidList.end() &&
                isAudioStreamType(streamInfo->second.m_streamType) && isJoinOfFiles())
            {
                m_joinDrop[pid] =
                    !keepJoinSound(pid, streamInfo->second.m_streamType, curPts,
                                   frameData + pesPacket->getHeaderLength(), pkt + TS_FRAME_SIZE,
                                   (pesPacket->m_pesPacketLenHi << 8 | pesPacket->m_pesPacketLenLo) != 0
                                       ? (pesPacket->m_pesPacketLenHi << 8 | pesPacket->m_pesPacketLenLo) + 6 -
                                             pesPacket->getHeaderLength()
                                       : -1);
                // the PES it keeps take PES marks (its pauses are found by keepJoinSound)
                if (!m_joinDrop[pid])
                    noteSoundGap(pid, curPts, part != nullptr, streamInfo->second.m_streamType, false, tsPacket->tei);
            }
            else if (m_acceptedPidCache[pid] && streamInfo != m_pmt.pidList.end() &&
                     isAudioStreamType(streamInfo->second.m_streamType))
            {
                if (streamInfo->second.m_streamType == StreamType::AUDIO_LPCM && part == nullptr)
                    noteLpcmHole(pid, curPts, frameData + pesPacket->getHeaderLength(), pkt + TS_FRAME_SIZE);
                noteSoundGap(pid, curPts, part != nullptr, streamInfo->second.m_streamType, true, tsPacket->tei);
            }
            // sound whose codec only a descriptor names (private data with an AC-3, E-AC-3, DTS or AAC descriptor or
            // registration, as a DVB recording has it): PES marks too; its pauses of more than GAP_MIN stay as they
            // were. Not a subtitle PID, whatever descriptors it also carries.
            else if (m_acceptedPidCache[pid] && streamInfo != m_pmt.pidList.end() &&
                     streamInfo->second.m_soundDescriptor != 0 && !isDvbSubtitlePid(pid))
                noteSoundGap(pid, curPts, part != nullptr,
                             static_cast<StreamType>(streamInfo->second.m_soundDescriptor), false, tsPacket->tei);
        }
        if (m_joinDrop[pid])
            return;

        if (m_acceptedPidCache[pid] && isDvbSubtitlePid(pid))
        {
            DvbSubtitlePes& sub = m_dvbSubtitles[pid];
            // on the PGS timeline: from the first video picture, joined files one after another (subtitleBase)
            // 90 kHz ticks to internal ones: by the whole factor, as the product with INTERNAL_PTS_FREQ ran over 64
            // bits from about 5.4 hours on (a long recording, or a damaged one whose times wrap)
            const int64_t pts = (pesPacket->flagsLo & 0x80) == 0x80
                                    ? (fullPts(pesPacket->getPts(), pid) - subtitleBase(pid) + m_prevFileLen) *
                                          (INTERNAL_PTS_FREQ / 90000)
                                    : -1;
            // packets lost in front of this PES start are taken as lost at the end of the PES before
            if (sub.lossPending)
            {
                sub.losses.push_back(static_cast<int>(sub.pes.size()));
                sub.lossPending = false;
            }
            // a PES with the time of the one held belongs to its display set (convertDvbSubtitlePes)
            if (pts >= 0 && pts == sub.pts && !sub.pes.empty() && sub.samePts.size() < 16)
            {
                sub.samePts.push_back(std::move(sub.pes));
                sub.pes.clear();
                sub.samePtsLosses.push_back(std::move(sub.losses));
                sub.losses.clear();
            }
            else
            {
                convertDvbSubtitlePes(pid, sub, demuxedData, false, discardSize);
                sub.pts = pts;
                sub.waited = waitedForOwnPicture(pid);
            }
        }
        if (streamInfo != m_pmt.pidList.end() &&
            streamInfo->second.m_streamType != StreamType::SUB_PGS)  // demux PGS with PES headers
            frameData += pesPacket->getHeaderLength();
        // ** ONLY WHAT IS TAKEN, AND ONLY INSIDE THE PACKET. ** A PID of no known program came here as well, wanted or
        // not. Its times were written over the bytes after them: a PES header late in a packet wrote past the end of
        // the packet, over the sync byte of the next one, and that packet was lost, of whatever track it was.
        else if (m_acceptedPidCache[pid] &&
                 frameData + PESPacket::HEADER_SIZE +
                         ((pesPacket->flagsLo & 0xc0) == 0xc0 ? 2 : 1) * PESPacket::PTS_SIZE <=
                     pkt + TS_FRAME_SIZE)
        {
            // A part cut from a clip starts at its key picture, also for a subtitle read before that picture
            const int64_t ptsBase = part != nullptr && part->startCut ? part->firstShown() : subtitleBase(pid);
            // ** NOTHING OF A CUT PART IS DECODED BEFORE IT. ** A display set shown at or just after the first
            // picture of a part is kept whole (keptInPart); its segments after the composition have times before
            // the part. At the start of the output they were negative (and a decoding time put to 0 above its
            // own presentation time), and after a part that this one does not continue they went back behind the
            // display set that closes that part. They are moved to the start of the part.
            const int64_t partFloor =
                part != nullptr && part->startCut && !part->continuesPrevious ? m_prevFileLen : -1;
            if ((pesPacket->flagsLo & 0xc0) == 0xc0)
            {
                int64_t pts = fullPts(pesPacket->getPts(), pid) - ptsBase + m_prevFileLen;
                int64_t dts = fullPts(pesPacket->getDts(), pid) - ptsBase + m_prevFileLen;
                if (part != nullptr && dts < 0)
                    dts = 0;  // decoded before the cut, at the start of the output
                if (partFloor >= 0)
                {
                    pts = (std::max)(pts, partFloor);
                    dts = (std::max)(dts, partFloor);
                }
                pesPacket->setPtsAndDts(pts, dts);
            }
            else if ((pesPacket->flagsLo & 0x80) == 0x80)
            {
                int64_t pts = fullPts(pesPacket->getPts(), pid) - ptsBase + m_prevFileLen;
                if (partFloor >= 0)
                    pts = (std::max)(pts, partFloor);
                pesPacket->setPts(pts);
                // a PGS segment that waited for the picture of its program and lies before it (not counted: the
                // segments of one subtitle come in several PES)
                if (pts < 0 && streamInfo->second.m_streamType == StreamType::SUB_PGS && waitedForOwnPicture(pid))
                    m_pgsBeforeOwnPicture.insert(pid);
            }
        }
    }

    // the access units of the first PES of an Opus track, for the start of its sound (OpusStart)
    if (!m_opusStart.empty())
        if (const auto opus = m_opusStart.find(pid);
            opus != m_opusStart.end() && opus->second.pes == 1 && frameData < pkt + TS_FRAME_SIZE)
        {
            std::vector<uint8_t> unused;
            opusFromTs(opus->second.first, 2, frameData, static_cast<size_t>(pkt + TS_FRAME_SIZE - frameData), unused);
        }

    // the pictures of a video that is counted at a joint, also those in the rest of a PES cut at the start of the file
    if (frameData < pkt + TS_FRAME_SIZE && pkt != m_countedAhead && (isJoinOfFiles() || m_noteVideoOfPid))
        if (const auto video = m_joinVideoOfPid.find(pid);
            video != m_joinVideoOfPid.end() && isCountedVideo(video->second.pictures.type))
            video->second.pictures.read(frameData, pkt + TS_FRAME_SIZE);

    // (the join reading a later file ahead counts its fields as the join will, FieldCount)
    if (m_laterJoinProbe && frameData < pkt + TS_FRAME_SIZE)
        if (const auto count = m_fieldCount.find(pid); count != m_fieldCount.end())
            countFields(count->second, frameData, pkt + TS_FRAME_SIZE);
    // if (acceptedPIDs.find(pid) == acceptedPIDs.end())
    if (!m_acceptedPidCache[pid])
        return;

    const int64_t payloadLen = TS_FRAME_SIZE - (frameData - pkt);
    if (payloadLen > 0 && isDvbSubtitlePid(pid))
    {
        DvbSubtitlePes& sub = m_dvbSubtitles[pid];
        if (sub.lossPending)
        {
            sub.losses.push_back(static_cast<int>(sub.pes.size()));
            sub.lossPending = false;
        }
        sub.pes.insert(sub.pes.end(), frameData, frameData + payloadLen);
        return;
    }
    if (payloadLen > 0)
    {
        if (pid != lastPid)
        {
            vect = &demuxedData[pid];
            lastPid = pid;
        }
        if (!m_trueHd.empty())
            if (const auto trueHd = m_trueHd.find(pid); trueHd != m_trueHd.end())
            {
                trueHd->second.parts.add(frameData, static_cast<size_t>(payloadLen));
                countSound(pid, frameData, static_cast<size_t>(payloadLen), true);
                if (m_joinSoundPid[pid])
                    m_joinSound[pid].pesRead += payloadLen;
                discardSize -= handOnTrueHd(pid, trueHd->second, false, *vect);
                return;
            }
        // the frames of a PES left out at a joint of a join (keepJoinSound) are not handed on
        int64_t skip = 0;
        if (m_joinSoundPid[pid])
            if (const auto joint = m_joinSkip.find(pid); joint != m_joinSkip.end())
            {
                skip = (std::min)(joint->second, payloadLen);
                if ((joint->second -= skip) == 0)
                    m_joinSkip.erase(joint);
            }
        if (m_latmPid[pid] == 0)
        {
            const auto info = m_pmt.pidList.find(pid);
            m_latmPid[pid] =
                info != m_pmt.pidList.end() && info->second.m_streamType == StreamType::AUDIO_AAC_RAW ? 2 : 1;
            // 3: Opus, which is unpacked as well (opusFromTs)
            if (info != m_pmt.pidList.end() && info->second.m_streamType == StreamType::PRIVATE_DATA &&
                info->second.m_opusRegistration)
                m_latmPid[pid] = 3;
        }
        if (vect != nullptr && payloadLen > skip && m_latmPid[pid] == 3)
        {
            // Opus: the Opus reader is given a head and packets behind their lengths (opusFromTs)
            std::vector<uint8_t> packets;
            opusFromTs(m_opusFromTs[pid], m_pmt.pidList[pid].m_opusChannelConfig, frameData + skip,
                       static_cast<size_t>(payloadLen - skip), packets);
            if (!packets.empty())
            {
                vect->grow(packets.size());
                memcpy(vect->data() + vect->size() - packets.size(), packets.data(), packets.size());
                m_handedBytes[pid] += static_cast<int64_t>(packets.size());
            }
        }
        else if (vect != nullptr && payloadLen > skip && m_latmPid[pid] == 2)
        {
            // AAC in LATM: the AAC reader is given ADTS frames (latm.h). A PES after packets of the track went
            // missing, which begins with a frame, starts the frames anew (LatmToAdts::restart).
            LatmToAdts& latm = m_latm[pid];
            if (pesStartCode)
            {
                const auto damage = m_damage.find(pid);
                const int64_t lost = damage != m_damage.end() ? damage->second.lost : 0;
                int64_t& lostBefore = m_latmLostAt[pid];
                if (lost > lostBefore && payloadLen - skip >= 2 && frameData[skip] == 0x56 &&
                    (frameData[skip + 1] & 0xE0) == 0xE0)
                    latm.restart();
                lostBefore = lost;
            }
            std::vector<uint8_t> adts;
            latm.convert(frameData + skip, static_cast<size_t>(payloadLen - skip), adts);
            // the mark of this PES goes to the first frame that begins in it, after the one completed from the PES
            // before
            if (pesStartCode)
                if (const auto jumps = m_soundJumps.find(pid); jumps != m_soundJumps.end() && !jumps->second.empty() &&
                                                               jumps->second.back().atByte == m_handedBytes[pid])
                    jumps->second.back().atByte += static_cast<int64_t>(latm.carriedOut());
            if (!adts.empty())
            {
                vect->grow(adts.size());
                memcpy(vect->data() + vect->size() - adts.size(), adts.data(), adts.size());
                countSound(pid, adts.data(), adts.size(), true);
                m_handedBytes[pid] += static_cast<int64_t>(adts.size());
            }
            if (!latm.problem().empty() && m_latmProblemSaid.insert(pid).second)
                LTRACE(LT_WARN, 2,
                       "Warning: track " << pid << " of \"" << m_streamName << "\" is AAC in LATM, and "
                                         << latm.problem() << ". The track gives no sound.");
        }
        else if (payloadLen > skip && !m_filterOfPid.empty() && m_filterOfPid[pid] != nullptr &&
                 m_acceptedPids != nullptr)
        {
            m_reframedPid[pid] = true;  // its bytes are not counted (m_handedBytes): a pause is a gap, as before
            // a track with a filter: the filter hands on what it makes of the bytes, to the sub tracks. What it
            // handed on is what counts as read from the file; the rest it still holds or has left out.
            MediaPacket piece;
            piece.payload = frameData + skip;
            piece.payloadSize = static_cast<int32_t>(payloadLen - skip);
            piece.presentTime = piece.decodeTime = TIME_UNSET;
            SubTrackFilter* filter = m_filterOfPid[pid];
            const int counted = filter->demuxPacket(demuxedData, *m_acceptedPids, piece);
            discardSize -= counted - filter->takeReframedBytes();
            // the buffers of the sub tracks may have been made just now
            vect = nullptr;
            lastPid = -1;
            return;
        }
        else if (vect != nullptr && payloadLen > skip)
        {
            vect->grow(static_cast<size_t>(payloadLen - skip));
            uint8_t* dst = vect->data() + vect->size() - (payloadLen - skip);
            memcpy(dst, frameData + skip, static_cast<size_t>(payloadLen - skip));
            countSound(pid, frameData + skip, static_cast<size_t>(payloadLen - skip), skip == 0);
            m_handedBytes[pid] += payloadLen - skip;
            if (const auto count = m_fieldCount.find(pid); count != m_fieldCount.end())
                countFields(count->second, frameData + skip, frameData + payloadLen);
            if (m_joinSoundPid[pid])
                if (JoinSound& sound = m_joinSound[pid]; sound.adts && sound.adtsPes.size() < 65536)
                    sound.adtsPes.insert(sound.adtsPes.end(), frameData + skip, frameData + payloadLen);
        }
        if (m_joinSoundPid[pid])
        {
            m_joinSound[pid].pesBytes += payloadLen;
            m_joinSound[pid].pesRead += payloadLen;
        }
        discardSize -= payloadLen - skip;
        return;
    }
    discardSize -= payloadLen;
}

// The Opus access units of a PES payload, as an OpusHead (once) and each packet behind its length of 4 bytes, the form
// OpusStreamReader takes. An access unit: 11 bits 0x3FF, start_trim_flag, end_trim_flag, control_extension_flag, 2
// reserved bits; the size, as bytes of 255 and a last one below it; with the flags, 16 bits for each trim (13 of them
// the samples) and an extension of a length byte and its bytes; then the packet.
void TSDemuxer::opusFromTs(OpusFromTs& opus, const int channelConfig, const uint8_t* data, const size_t size,
                           std::vector<uint8_t>& out)
{
    opus.pending.insert(opus.pending.end(), data, data + size);
    const std::vector<uint8_t>& p = opus.pending;
    size_t at = 0;
    while (at + 3 <= p.size())
    {
        if (p[at] != 0x7F || (p[at + 1] & 0xE0) != 0xE0)
        {
            ++at;  // not the start of an access unit: looked for further on
            continue;
        }
        const bool startTrimFlag = p[at + 1] & 0x10, endTrimFlag = p[at + 1] & 0x08, extension = p[at + 1] & 0x04;
        size_t i = at + 2;
        size_t packet = 0;
        // bounded while it is read: a run of FF bytes without end kept every byte of the track waiting for its last
        while (i < p.size() && p[i] == 0xFF && packet <= 61440)
        {
            packet += 255;
            ++i;
        }
        if (packet > 61440)
        {
            ++at;  // no access unit: an Opus packet has 61440 bytes at most
            continue;
        }
        if (i >= p.size())
            break;
        packet += p[i++];
        int startTrim = 0;
        if (startTrimFlag)
        {
            if (i + 2 > p.size())
                break;
            startTrim = (p[i] & 0x1F) << 8 | p[i + 1];
            i += 2;
        }
        int endTrim = 0;
        if (endTrimFlag)
        {
            if (i + 2 > p.size())
                break;
            endTrim = (p[i] & 0x1F) << 8 | p[i + 1];
            i += 2;
        }
        if (extension)
        {
            if (i + 1 > p.size() || i + 1 + p[i] > p.size())
                break;
            i += 1 + p[i];
        }
        if (packet == 0 || packet > 61440)
        {
            ++at;  // no access unit after all
            continue;
        }
        if (i + packet > p.size())
            break;  // the rest of the packet comes with the next PES
        if (!opus.headWritten)
        {
            // The channels: 1 to 8 as the program map says them (above 2 in the order and the streams of the Vorbis
            // mapping, RFC 7845 5.1.1.2); without that, one or two by the first packet (the stereo bit of its TOC).
            static const uint8_t STREAMS[9] = {0, 1, 1, 2, 2, 3, 4, 4, 5};
            static const uint8_t COUPLED[9] = {0, 0, 1, 1, 2, 2, 2, 3, 3};
            static const uint8_t MAPPING[9][8] = {{0},
                                                  {0},
                                                  {0, 1},
                                                  {0, 2, 1},
                                                  {0, 1, 2, 3},
                                                  {0, 4, 1, 2, 3},
                                                  {0, 4, 1, 2, 3, 5},
                                                  {0, 4, 1, 2, 3, 5, 6},
                                                  {0, 6, 1, 2, 3, 4, 5, 7}};
            const int channels = channelConfig >= 1 && channelConfig <= 8 ? channelConfig : (p[i] & 0x04) ? 2 : 1;
            const uint8_t head[19] = {'O',
                                      'p',
                                      'u',
                                      's',
                                      'H',
                                      'e',
                                      'a',
                                      'd',
                                      1,
                                      static_cast<uint8_t>(channels),
                                      static_cast<uint8_t>(startTrim & 0xFF),
                                      static_cast<uint8_t>(startTrim >> 8),
                                      0x80,
                                      0xBB,
                                      0,
                                      0,  // 48000 Hz
                                      0,
                                      0,  // no gain
                                      static_cast<uint8_t>(channels > 2 ? 1 : 0)};
            out.insert(out.end(), head, head + 19);
            if (channels > 2)
            {
                out.push_back(STREAMS[channels]);
                out.push_back(COUPLED[channels]);
                out.insert(out.end(), MAPPING[channels], MAPPING[channels] + channels);
            }
            opus.headWritten = true;
        }
        opus.lastEndTrim = endTrim;
        opus.startTrim = (std::min)(opus.startTrim + startTrim, 1 << 30);
        opus.kept += (std::max)(
            0, OpusStreamReader::parseFrameSamples(p.data() + i, static_cast<int>(packet)) - startTrim - endTrim);
        // an access unit with an end trim says so with its packet (the top bit of the length, and the padding in
        // nanoseconds behind it): a track that ends before the last megabytes of its file had its padding played
        out.push_back(static_cast<uint8_t>((packet >> 24) | (endTrim > 0 ? 0x80 : 0)));
        out.push_back(static_cast<uint8_t>(packet >> 16));
        out.push_back(static_cast<uint8_t>(packet >> 8));
        out.push_back(static_cast<uint8_t>(packet));
        if (endTrim > 0)
        {
            const auto ns = static_cast<uint32_t>(endTrim * 1000000000LL / 48000);
            out.push_back(static_cast<uint8_t>(ns >> 24));
            out.push_back(static_cast<uint8_t>(ns >> 16));
            out.push_back(static_cast<uint8_t>(ns >> 8));
            out.push_back(static_cast<uint8_t>(ns));
        }
        out.insert(out.end(), p.begin() + static_cast<std::ptrdiff_t>(i),
                   p.begin() + static_cast<std::ptrdiff_t>(i + packet));
        at = i + packet;
    }
    opus.pending.erase(opus.pending.begin(), opus.pending.begin() + static_cast<std::ptrdiff_t>(at));
}

// ** THE PADDING AT THE END OF AN OPUS TRACK. ** The last packet of an Opus track is filled up with samples that are no
// sound, and the last access unit of a transport stream says how many to leave out (end_trim). That is known only at
// the end of the file, and an output wants it before the mux: a Matroska file writes it with the last block, a demux
// in its last page. So the end of the file is read once, when the tracks are listed: the last megabytes, the packets
// of the PID, its access units as the mux reads them (opusFromTs). Without it the padding was played, 13.5 ms of it
// for a usual encoder.
int TSDemuxer::opusEndTrimOfFile(const int pid) const
{
    File file;
    int64_t size = 0;
    if (m_streamName.empty() || !file.open(m_streamName.c_str(), File::ofRead) || !file.size(&size) || size < 188)
        return 0;
    static constexpr int64_t TAIL = 4 * 1024 * 1024;
    const int64_t from = (std::max<int64_t>)(0, size - TAIL);
    std::vector<uint8_t> tail(static_cast<size_t>(size - from));
    if (file.seek(from) == -1 ||
        file.read(tail.data(), static_cast<uint32_t>(tail.size())) != static_cast<int>(tail.size()))
        return 0;
    // the length of a packet and where one begins: a sync byte at that place and at the same place of the next four
    size_t first = 0, length = 0;
    for (const size_t candidate : {size_t{188}, size_t{192}, size_t{204}})
    {
        for (size_t at = 0; at < candidate && at + 4 * candidate < tail.size() && length == 0; ++at)
            if (tail[at] == 0x47 && tail[at + candidate] == 0x47 && tail[at + 2 * candidate] == 0x47 &&
                tail[at + 3 * candidate] == 0x47 && tail[at + 4 * candidate] == 0x47)
            {
                first = at;
                length = candidate;
            }
        if (length != 0)
            break;
    }
    if (length == 0)
        return 0;
    OpusFromTs opus;
    std::vector<uint8_t> packets;
    bool started = false;  // a PES of the PID has begun in the part read: what comes before it is the rest of one
    for (size_t at = first; at + 188 <= tail.size(); at += length)
    {
        const uint8_t* p = tail.data() + at;
        if (p[0] != 0x47 || ((p[1] & 0x1F) << 8 | p[2]) != pid || !(p[3] & 0x10))
            continue;
        size_t off = 4;
        if (p[3] & 0x20)
            off += 1 + p[4];
        if (off >= 188)
            continue;
        if (p[1] & 0x40)
        {
            // past the PES header
            if (off + 9 > 188 || p[off] != 0 || p[off + 1] != 0 || p[off + 2] != 1)
                continue;
            off += 9 + p[off + 8];
            started = true;
            if (off >= 188)
                continue;
        }
        if (started)
            opusFromTs(opus, 2, p + off, 188 - off, packets);
        packets.clear();
    }
    return opus.lastEndTrim;
}

// ** THE PES LEFT OUT AT THE START ARE GIVEN BACK WHERE NO FRAME FOLLOWS. ** skipsLeadingPes leaves out the first PES
// of a sound stream up to the first that begins with a frame. Where none of the first LEAD_PES_MAX does, the PES of
// the stream do not begin with frames at all, as many broadcast streams are written, and the stream is to be read
// from where it starts, as before. But the PES left out were dropped, so such a stream lost its first four PES: on a
// broadcast AC-3 stream of one frame in each PES, 128 ms of sound, and the stream started 128 ms later than 2.20.0
// started it. They are now held back, packet by packet, and read here as they would have been read, times and all,
// before the PES that ended the search. A PES that begins with a frame within the limit still drops them, which is
// the case skipsLeadingPes is for. (The sound of a file without video is timed against the earliest sound of its
// program, fileStartReference, which the order of the give-backs does not change.)
// A held PES of H.264, MPEG-2 or AV1 that went on past the end of its block (skipsLeadingPes), now whole in its held
// packets: where it holds the parameter sets before its first picture, the track starts with it, and the PES held
// before it are left out.
void TSDemuxer::resolveLeadPes(const int pid, const StreamType type, DemuxedData& demuxedData, int64_t& discardSize,
                               const ClipPart* part, MemoryBlock*& vect, int& lastPid)
{
    m_leadUndecided[pid] = false;
    const auto held = m_leadHeld.find(pid);
    if (held == m_leadHeld.end() || m_leadUndecidedAt[pid] >= held->second.size())
        return;
    const size_t from = m_leadUndecidedAt[pid];
    const std::vector<uint8_t> bytes = heldPes(held->second, from, pid);
    const size_t look = (std::min)(bytes.size(), size_t{16384});
    if (parameterSetsFirst(type, av1Lead(pid), bytes.data(), bytes.data() + look) != 1)
    {
        // the last PES the search looks at: no parameter sets within the limit, the stream is read whole, as where
        // that PES had not run past its block
        if (m_leadPes[pid] > LEAD_VIDEO_PES_MAX)
        {
            m_leadPes[pid] = LEAD_PES_DONE;
            giveBackLeadPes(pid, demuxedData, discardSize, part, vect, lastPid);
        }
        return;
    }
    held->second.erase(held->second.begin(), held->second.begin() + static_cast<std::ptrdiff_t>(from));
    m_leadPes[pid] = LEAD_PES_DONE;
    giveBackLeadPes(pid, demuxedData, discardSize, part, vect, lastPid);
}

void TSDemuxer::giveBackLeadPes(const int pid, DemuxedData& demuxedData, int64_t& discardSize, const ClipPart* part,
                                MemoryBlock*& vect, int& lastPid)
{
    const auto held = m_leadHeld.find(pid);
    if (held == m_leadHeld.end())
        return;
    std::vector<uint8_t> packets = std::move(held->second);
    m_leadHeld.erase(held);
    // the PES being read (a give-back from within demuxPacket) keeps its decision of the part, which the held PES
    // set again as they came back: its packets after the first, and the PES without a time after it, went by the
    // last held one
    // (restored also where a packet throws: a guard)
    struct Restore
    {
        TSDemuxer& d;
        const int pid;
        const uint8_t partKeep;
        const std::map<int, PartCut>::iterator cut;  // a map: it stays valid
        const bool cutKeep;
        const bool wasGivingBack;
        ~Restore()
        {
            d.m_givingBack = wasGivingBack;
            d.m_partKeep[pid] = partKeep;
            if (cut != d.m_partCut.end())
                cut->second.keep = cutKeep;
        }
        Restore(TSDemuxer& demuxer, const int p, const std::map<int, PartCut>::iterator c)
            : d(demuxer),
              pid(p),
              partKeep(demuxer.m_partKeep[p]),
              cut(c),
              cutKeep(c != demuxer.m_partCut.end() && c->second.keep),
              wasGivingBack(demuxer.m_givingBack)
        {
        }
        Restore(const Restore&) = delete;
        Restore& operator=(const Restore&) = delete;
    };
    const Restore restore(*this, pid, m_partCut.find(pid));
    m_givingBack = true;
    for (size_t i = 0; i + TS_FRAME_SIZE <= packets.size(); i += TS_FRAME_SIZE)
    {
        // a held video PES was kept by its part: so are its packets after the first
        if (part != nullptr)
            if (const auto info = m_pmt.pidList.find(pid);
                info != m_pmt.pidList.end() && isVideoPID(info->second.m_streamType))
                m_partKeep[pid] = 1;
        demuxPacket(packets.data() + i, pid, demuxedData, discardSize, part, vect, lastPid);
    }
}

// A clip file of a playlist begins: the state of the part before is cleared. The sound of a cut part carries where
// it ended in the output over to the next part, which starts its own sound where that leaves off.
void TSDemuxer::startPart()
{
    const bool prevCut =
        m_curFileNum > 0 && m_curFileNum - 1 < m_clipParts.size() && m_clipParts[m_curFileNum - 1].isCut();
    for (auto& [pid, cut] : m_partCut)
    {
        // a part that kept nothing of the sound passes on where the sound before it ended
        if (!prevCut)
            cut.outEnd = -1;
        else if (cut.keptAny && cut.outPos >= 0)
            cut.outEnd = cut.outPos + cut.step;
        cut.keep = cut.ended = cut.keptAny = false;
        cut.lastSeenPts = cut.firstKeptPts = cut.lastKeptPts = -1;
        cut.placedOff = 0;
        cut.pgsShowing = cut.pgsClearing = cut.pgsCleared = cut.pgsInSet = cut.pgsSetKept = cut.pgsClearingStart =
            false;
    }
    memset(m_partKeep, 0, sizeof(m_partKeep));
    m_partLastVideoDts = -1;
}

// Whether a PES of a clip of which only a part is muxed is kept, decided where it starts; the packets that carry the
// rest of it go with it. The part is read from a little before its first key picture to a little after its last one.
//
// Video is kept in the order of decoding from the key picture at or before the play item's IN time, where a player
// starts to decode, up to the key picture at or after its OUT time, which is left out: a stream that is not encoded
// again can only be cut where a group of pictures begins. The pictures shown before the first key picture are made
// from pictures before the cut and are left out too. The readers count the pictures they are given, so the parts
// follow one another without a gap.
//
// The sound is cut to the same times. Its readers count frames as well, so a part's sound starts where the sound of
// the part before ends in the output: the first frame kept is the one that belongs nearest to that point, at most
// half a frame away, and the sound cannot drift from the pictures over many parts. A part that ends at a key picture
// ends its sound there in the output, within half a frame.
//
// A display set of subtitles is kept whole, by the time of its composition, from the first key picture to the last
// one, at its times moved with the part. A subtitle still on the screen where the part ends is taken off there: the
// display set after the end that clears the screen is kept, moved to the end of the part.
bool TSDemuxer::keptInPart(const ClipPart& part, const int pid, const StreamType type, PESPacket* pes,
                           const int64_t payloadLen)
{
    PartCut& cut = m_partCut[pid];
    if ((pes->flagsLo & 0x80) == 0)  // no time: it goes with the PES before it
    {
        m_partKeep[pid] = cut.keep;
        return cut.keep;
    }
    const int64_t pts = pes->getPts();
    bool keep;
    if (isVideoPID(type))
    {
        // the last key picture itself is kept with the pictures shown before it that the play item shows (keepEndKey)
        if (part.endPts >= 0 && (part.keepEndKey ? pts > part.endPts : pts >= part.endPts))
            cut.ended = true;
        keep = !cut.ended && (!part.startCut || pts >= part.firstShown());
        if (keep)
        {
            // the first picture of every part after the first, by its number in the track, for the video reader; a
            // part that continues the one before goes on without a break
            if (!cut.keptAny && m_curFileNum > 0 && !part.continuesPrevious)
                m_partStartPictures[pid].insert(m_keptPictures[pid]);
            cut.keptAny = true;
            m_keptPictures[pid]++;
        }
    }
    else if (type == StreamType::SUB_PGS)
    {
        const uint8_t* segment = reinterpret_cast<const uint8_t*>(pes) + pes->getHeaderLength();
        const int64_t segmentLen = payloadLen - pes->getHeaderLength();
        const bool composition = segmentLen >= 14 && segment[0] == 0x16;  // presentation composition segment
        // ** A DISPLAY SET IS KEPT WHOLE, BY THE TIME OF ITS COMPOSITION. ** Each segment was kept by its own time.
        // The composition segment, which comes first, has the time the set is shown; the segments after it are
        // decoded before that. A set shown exactly where a part ends and the next one starts was torn in two: its
        // composition went to the next part, the rest stayed in the part before, and the composition was written
        // behind the rest of its set, so a decoder did not show that subtitle. A segment before the first
        // composition of the part is still kept by its own time.
        const bool inTime = (!part.startCut || pts >= part.firstShown()) && (part.endPts < 0 || pts < part.shownEnd);
        if (composition)
        {
            cut.pgsInSet = true;
            cut.pgsSetKept = inTime;
        }
        keep = cut.pgsInSet ? cut.pgsSetKept : inTime;
        // A composition after the one of the clearing set: that set lost its end segment, and is not shown. Every
        // set after it was kept and moved to the end of the part, a subtitle shown after the part among them. The
        // clearing ends there, and the screen is cleared at the end of the part (clearSubtitlesAtPartEnd). Also where
        // it comes right after the composition of the clearing set, at another time: a display set carried in one
        // PES, whose end segment does not begin a PES, or one that lost all its segments after the composition.
        if (composition && cut.pgsClearing && (!cut.pgsClearingStart || pts != cut.pgsClearingPts))
        {
            cut.pgsClearing = false;
            cut.pgsShowing = true;
        }
        cut.pgsClearingStart = false;
        if (!keep && part.endPts >= 0 && !part.continuedByNext && !cut.pgsCleared &&
            (cut.pgsClearing || (cut.pgsShowing && composition && pts >= part.shownEnd && segment[13] == 0)))
        {
            cut.pgsClearingStart = composition;
            if (composition)
                cut.pgsClearingPts = pts;
            keep = cut.pgsClearing = true;
            if (segmentLen >= 1 && segment[0] == 0x80)  // the end of the display set
            {
                cut.pgsClearing = false;
                cut.pgsCleared = true;
            }
            if ((pes->flagsLo & 0xc0) == 0xc0)
                pes->setPtsAndDts(part.shownEnd, part.shownEnd);
            else
                pes->setPts(part.shownEnd);
        }
        if (keep && composition)
        {
            cut.pgsShowing = segment[13] != 0;
            memcpy(cut.pgsVideo, segment + 3, sizeof(cut.pgsVideo));
        }
        // a window definition, kept for a display set written at the end of the part (clearSubtitlesAtPartEnd)
        if (keep && segmentLen >= 3 && segment[0] == 0x17 && 3 + (segment[1] << 8 | segment[2]) <= segmentLen)
            cut.pgsWindow.assign(segment, segment + 3 + (segment[1] << 8 | segment[2]));
        if (segmentLen >= 1 && segment[0] == 0x80)  // the end of the display set
            cut.pgsInSet = false;
    }
    else
    {
        // the core frames and the units of TrueHD are cut one by one
        if (type == StreamType::AUDIO_TRUE_HD)
        {
            cut.keep = m_acceptedPidCache[pid] && placeTrueHdInPart(pid, &part, pts);
            m_partKeep[pid] = cut.keep;
            return cut.keep;
        }
        if (cut.lastSeenPts >= 0 && pts > cut.lastSeenPts && (cut.step == 0 || pts - cut.lastSeenPts < cut.step))
            cut.step = pts - cut.lastSeenPts;
        cut.lastSeenPts = pts;
        const int64_t half = cut.step / 2;
        if (cut.keptAny)
            keep = pts >= cut.firstKeptPts;
        else if (part.startPts >= 0 && (part.startCut || cut.outEnd >= 0))
        {
            // where this frame belongs in the output, against where the sound before it ends
            const int64_t at = m_prevFileLen + pts - part.firstShown();
            keep = at >= (cut.outEnd >= 0 ? cut.outEnd : m_prevFileLen) - half;
            // the place a reader that counts frames gives it: sound (a track timed by its own PES is not moved)
            if (const auto info = m_pmt.pidList.find(pid);
                keep && info != m_pmt.pidList.end() && isSoundTrack(info->second))
                cut.placedOff = (cut.outEnd >= 0 ? cut.outEnd : m_prevFileLen) - at;
        }
        else
            keep = true;
        // ** THE SOUND OF A PART ENDS WHERE ITS PICTURES END IN THE OUTPUT. ** It ended where its frames end in the
        // clip, within half a frame. But its first frame is placed where the sound before it ends, up to half a
        // frame from where it belongs, and the frames after it follow: the end in the output was off by both,
        // and the next part, whose sound starts there, kept the error to its end: up to a frame against its
        // pictures.
        if (keep && part.endPts >= 0 && pts + cut.placedOff >= part.shownEnd - half)
            keep = false;
        if (keep)
        {
            if (!cut.keptAny)
            {
                cut.keptAny = true;
                cut.firstKeptPts = pts;
                cut.outPos = cut.outEnd >= 0 ? cut.outEnd : m_prevFileLen;
            }
            else
                cut.outPos += pts - cut.lastKeptPts;
            cut.lastKeptPts = pts;
        }
    }
    cut.keep = keep;
    m_partKeep[pid] = keep;
    return keep;
}

// A part that ends at a key picture while a subtitle is on the screen, and whose own display set that takes it off
// comes after the bytes read of the part, left the subtitle on into the next part, until a display set of that part
// replaced it. A display set that clears the screen is written at the end of the part, with the window of the
// subtitle, as the stream's own would be.
int64_t TSDemuxer::clearSubtitlesAtPartEnd(DemuxedData& demuxedData)
{
    int64_t written = 0;
    if (m_curFileNum >= m_clipParts.size())
        return written;
    const ClipPart& part = m_clipParts[m_curFileNum];
    if (part.startPts < 0 || part.endPts < 0 || part.continuedByNext)
        return written;
    const int64_t pts = part.shownEnd - (part.startCut ? part.firstShown() : m_firstVideoPTS) + m_prevFileLen;
    for (auto& [pid, cut] : m_partCut)
    {
        if (!cut.pgsShowing || cut.pgsCleared || cut.pgsWindow.empty() || pid < 0 || pid >= 8192 ||
            !m_acceptedPidCache[pid])
            continue;
        const auto composition = static_cast<uint16_t>((cut.pgsVideo[5] << 8 | cut.pgsVideo[6]) + 1);
        std::vector<std::vector<uint8_t>> segments;
        segments.push_back({0x16, 0, 11, cut.pgsVideo[0], cut.pgsVideo[1], cut.pgsVideo[2], cut.pgsVideo[3],
                            cut.pgsVideo[4], static_cast<uint8_t>(composition >> 8), static_cast<uint8_t>(composition),
                            0, 0, 0, 0});  // normal case, no object
        segments.push_back(cut.pgsWindow);
        segments.push_back({0x80, 0, 0});
        StreamData& out = demuxedData[pid];
        for (const auto& segment : segments)
        {
            constexpr int headerLen = PESPacket::HEADER_SIZE + 2 * PESPacket::PTS_SIZE;
            const auto len = static_cast<int>(headerLen + segment.size());
            out.grow(len);
            uint8_t* dst = out.data() + out.size() - len;
            auto* pes = reinterpret_cast<PESPacket*>(dst);
            pes->serialize(pts, pts, PES_PRIVATE_DATA1);
            pes->setPacketLength(len);
            memcpy(dst + headerLen, segment.data(), segment.size());
            written += len;
        }
        cut.pgsShowing = false;
        cut.pgsCleared = true;
    }
    return written;
}

// A copied Matroska block: "MKCP", time, duration (-1: none), a key point, no BlockAdditions, its size and its bytes
static void appendCopyRecord(std::vector<uint8_t>& out, const int64_t pts, const int64_t duration, const uint8_t* data,
                             const size_t size)
{
    const auto be = [&out](const uint64_t v, const int bytes)
    {
        for (int i = bytes - 1; i >= 0; --i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    };
    out.insert(out.end(), {'M', 'K', 'C', 'P'});
    be(static_cast<uint64_t>(pts), 8);
    be(static_cast<uint64_t>(duration), 8);
    out.push_back(1);
    be(0, 4);
    be(size, 4);
    out.insert(out.end(), data, data + size);
}

// Captions of ISDB (ARIB STD-B10, ABNT NBR 15603): the data_component_id says so. The superimposed text of tags 0x38 to
// 0x3F is sent without a time, and has nothing to be placed by.
bool TSDemuxer::isAribPid(const int pid) const
{
    const auto info = m_pmt.pidList.find(pid);
    if (info == m_pmt.pidList.end() || info->second.m_streamType != StreamType::PRIVATE_DATA)
        return false;
    const int id = info->second.m_dataComponentId;
    const int tag = info->second.m_componentTag;
    return (id == 0x0008 || id == 0x0012) && !(tag >= 0x38 && tag <= 0x3F);
}

void TSDemuxer::finishAribPes(const int pid, AribPes& sub, DemuxedData& demuxedData, int64_t& discardSize)
{
    const std::vector<uint8_t> pes = std::move(sub.pes);
    sub.pes.clear();
    if (pes.empty())
        return;
    discardSize += static_cast<int64_t>(pes.size());
    // start code and stream id, length, flags and the length of the header: private stream 1, with its time
    if (pes.size() < 9 || pes[3] != PES_PRIVATE_DATA1 || sub.pts < 0)
        return;
    const size_t start = 9 + static_cast<size_t>(pes[8]);
    const size_t end = (std::min)(6 + (static_cast<size_t>(pes[4]) << 8 | pes[5]), pes.size());
    // data_identifier 0x80 opens a caption
    if (start >= end || pes[start] != 0x80)
        return;
    int64_t reference = joinClockBaseFor(pid);  // a later file of a join on one clock
    // a later file of a join on a clock of its own: as its picture is laid (subtitleBase, joinLaidFirstDts). The
    // captions of such a file were timed from its own first picture, as the PGS and DVB subtitles were, 80 to 120 ms
    // later than their picture.
    if (reference == -1 && joinLaidFirstDts(pid) != -1)
        reference = subtitleBase(pid);
    if (reference == -1)
        reference = videoReference(pid, false);
    if (reference == -1)
        reference = subtitleBase(pid);
    const int64_t at = sub.pts - reference + m_prevFileLen;
    if (at < 0)
    {
        // one caption that waited for its picture: a caption statement, not the caption management sent between
        // (data group 0 of either group set)
        const size_t group = start + 3 + (start + 2 < end ? (pes[start + 2] & 0x0F) : 0);
        if (sub.waited && group < end && ((pes[group] >> 2) & 0x1F) != 0)
            ++m_beforeOwnPicture[pid];
        return;  // before the first picture of its program
    }
    std::vector<uint8_t> out;
    appendCopyRecord(out, at * (INTERNAL_PTS_FREQ / 90000), -1, pes.data() + start, end - start);
    StreamData& dst = demuxedData[pid];
    dst.grow(static_cast<int>(out.size()));
    memcpy(dst.data() + dst.size() - out.size(), out.data(), out.size());
    discardSize -= static_cast<int64_t>(out.size());
}

static_assert(TS_FRAME_SIZE == 188,
              "a TS packet is 188 bytes; an M2TS packet carries its 4 byte arrival stamp before them");

bool TSDemuxer::packetsRead(const int pid, int64_t& packets, int64_t& scrambled, int64_t& damaged) const
{
    const auto it = m_listedPackets.find(pid);
    packets = it == m_listedPackets.end() ? 0 : it->second.first;
    scrambled = it == m_listedPackets.end() ? 0 : it->second.second;
    const auto bad = m_listedDamaged.find(pid);
    damaged = bad == m_listedDamaged.end() ? 0 : bad->second;
    return packets > 0 || damaged > 0;
}

bool TSDemuxer::isTextStPid(const int pid) const
{
    const auto info = m_pmt.pidList.find(pid);
    return info != m_pmt.pidList.end() && info->second.m_streamType == StreamType::SUB_TGS;
}

std::vector<uint8_t> TSDemuxer::textStStyle(const int pid) const
{
    const auto sub = m_textSt.find(pid);
    return sub == m_textSt.end() ? std::vector<uint8_t>() : sub->second.style;
}

void TSDemuxer::finishTextStPes(const int pid, TextStPes& sub, DemuxedData& demuxedData, int64_t& discardSize)
{
    if (sub.pes.size() < 6)
    {
        sub.pes.clear();
        return;
    }
    // The bytes of the PES count as discarded, less what is handed on: the reader counts that, and the two add up
    discardSize += static_cast<int64_t>(sub.pes.size());
    const size_t length = static_cast<size_t>(sub.pes[4]) << 8 | sub.pes[5];
    const uint8_t* data = sub.pes.data() + 6;
    const size_t size = std::min(length, sub.pes.size() - 6);
    const uint8_t type = textst::segmentType(data, size);
    std::vector<uint8_t> out;
    if (type == textst::SEGMENT_STYLE)
    {
        if (sub.style.empty())
            sub.topStyles = textst::topRegionStyles(data, size);
        if (sub.style.empty())
            sub.style.assign(data, data + 3 + (static_cast<size_t>(data[1]) << 8 | data[2]));  // not the count after it
    }
    else
    {
        textst::Subtitle subtitle;
        const bool read = textst::parsePresentation(data, size, subtitle);
        if (!read)
            ++sub.unread;
        subtitle.start += sub.shift;
        subtitle.end += sub.shift;
        subtitle.start = std::max<int64_t>(subtitle.start, 0);
        // not read, or over before the output starts: nothing to hand on
        if (read && subtitle.end > 0 && m_rawTextSt.count(pid))
        {
            appendCopyRecord(out, subtitle.start * (INTERNAL_PTS_FREQ / 90000),
                             (subtitle.end - subtitle.start) * (INTERNAL_PTS_FREQ / 90000), data, size);
            ++sub.subtitles;
        }
        else if (read && subtitle.end > 0 && !subtitle.text.empty())
        {
            const std::string record =
                textst::srtRecord(subtitle, ++sub.subtitles, sub.topStyles.count(subtitle.regionStyle) != 0);
            out.assign(record.begin(), record.end());
        }
    }
    if (!out.empty())
    {
        StreamData& dst = demuxedData[pid];
        dst.grow(static_cast<int>(out.size()));
        memcpy(dst.data() + dst.size() - out.size(), out.data(), out.size());
        discardSize -= static_cast<int64_t>(out.size());
    }
    sub.pes.clear();
}

bool TSDemuxer::isDvbSubtitlePid(const int pid) const
{
    const auto info = m_pmt.pidList.find(pid);
    return info != m_pmt.pidList.end() && info->second.m_streamType == StreamType::PRIVATE_DATA &&
           info->second.m_dvbDescriptor == static_cast<int>(TSDescriptorTag::DVB_SUBTITLING);
}

void TSDemuxer::convertDvbSubtitlePes(const int pid, DvbSubtitlePes& sub, DemuxedData& demuxedData, const bool last,
                                      int64_t& discardSize)
{
    if (!sub.converter)
    {
        // The composition and ancillary page of the subtitling descriptor, as a Matroska track keeps them.
        uint8_t pages[4] = {0xFF, 0xFF, 0xFF, 0xFF};
        bool havePages = false;
        const auto info = m_pmt.pidList.find(pid);
        if (info != m_pmt.pidList.end())
            for (int i = 0; i + 2 <= info->second.m_esInfoLen;)
            {
                const uint8_t tag = info->second.m_esInfoData[i];
                const uint8_t len = info->second.m_esInfoData[i + 1];
                if (tag == static_cast<uint8_t>(TSDescriptorTag::DVB_SUBTITLING) && len >= 8 &&
                    i + 2 + 8 <= info->second.m_esInfoLen)
                {
                    memcpy(pages, info->second.m_esInfoData + i + 2 + 4, 4);
                    havePages = true;
                    break;
                }
                i += 2 + len;
            }
        sub.decoder = new DvbSubDecoder(havePages ? pages : nullptr, havePages ? 4 : 0, 0.0);
        sub.converter = std::make_shared<ParsedBitmapSubTrackData>(sub.decoder);
    }
    StreamData& out = demuxedData[pid];
    const auto append = [&out, &discardSize](const MediaPacket& pkt)
    {
        if (pkt.payloadSize <= 0 || !pkt.payload)
            return;
        discardSize -= pkt.payloadSize;
        out.grow(pkt.payloadSize);
        memcpy(out.data() + out.size() - pkt.payloadSize, pkt.payload, pkt.payloadSize);
    };
    // ** AN OBJECT THAT LOST PACKETS SHOWS THE LINES THAT CAME WHOLE. ** The decoder is told, for each display set,
    // where in its data packets went missing by the continuity counter, so that an object that lost data there shows
    // the lines of it that came whole (DvbSubDecoder::setLosses); a set without such a place is told so as well.
    const auto decode = [&](std::vector<uint8_t>& pes, std::vector<int> losses)
    {
        MediaPacket pkt;
        pkt.presentTime = sub.pts;
        pkt.shownDuration = TIME_UNSET;
        sub.decoder->setLosses(std::move(losses));
        sub.converter->extractData(&pkt, pes.data(), static_cast<int>(pes.size()));
        append(pkt);
        delete[] pkt.payload;
    };
    // ** A DISPLAY SET OVER SEVERAL PES IS ONE SET. ** All the segments of a display set come in one PES or in more
    // that have the same PTS. Each PES was decoded on its own: a set whose objects came in the PES after its page
    // composition lost its picture, and a clear page with the next page in a PES of their own at one time gave a
    // clear and a picture at one time, the picture decoded before the clear. The PES of one
    // time are now decoded together, as one set: the segments of each one after the other, between the data
    // identifier of the first and the end marker of the last. PES of one time that repeat each other byte for byte, as
    // many recordings send them, are decoded one by one, as before.
    // a set before the first picture of its program, which its subtitles waited for (ownPictureAwaited): one subtitle
    // where it shows an object, once for its time (a page that only clears shows none; a PES that repeats its time
    // is the same subtitle)
    const auto showsObject = [](const std::vector<uint8_t>& pes)
    {
        size_t at = pes.size() >= 2 && pes[0] == 0x20 && pes[1] == 0x00 ? 2 : 0;
        while (at + 6 <= pes.size() && pes[at] == 0x0F)
        {
            if (pes[at + 1] == 0x13)
                return true;
            at += 6 + (static_cast<size_t>(pes[at + 4]) << 8 | pes[at + 5]);
        }
        return false;
    };
    if (sub.waited && sub.pts < -1 && sub.pts != sub.leftOutPts &&
        (showsObject(sub.pes) || std::any_of(sub.samePts.begin(), sub.samePts.end(), showsObject)))
    {
        ++m_beforeOwnPicture[pid];
        sub.leftOutPts = sub.pts;
    }
    if (!sub.samePts.empty())
    {
        if (!sub.pes.empty())
        {
            sub.samePts.push_back(std::move(sub.pes));
            sub.samePtsLosses.push_back(std::move(sub.losses));
        }
        sub.pes.clear();
        const bool repeats = std::all_of(sub.samePts.begin(), sub.samePts.end(),
                                         [&](const std::vector<uint8_t>& pes) { return pes == sub.samePts.front(); });
        if (sub.pts >= 0 && repeats)
            for (size_t i = 0; i < sub.samePts.size(); ++i) decode(sub.samePts[i], sub.samePtsLosses[i]);
        else if (sub.pts >= 0)
        {
            // the segments of a PES: behind its data identifier and stream id, up to its end marker or damage
            const auto segments = [](const std::vector<uint8_t>& pes, const bool first, const bool lastPes)
            {
                size_t from = pes.size() >= 2 && pes[0] == 0x20 && pes[1] == 0x00 ? 2 : 0;
                size_t to = from;
                while (to + 6 <= pes.size() && pes[to] == 0x0F &&
                       to + 6 + (static_cast<size_t>(pes[to + 4]) << 8 | pes[to + 5]) <= pes.size())
                    to += 6 + (static_cast<size_t>(pes[to + 4]) << 8 | pes[to + 5]);
                if (first)
                    from = 0;
                if (lastPes)
                    to = pes.size();
                return std::make_pair(from, to);
            };
            std::vector<uint8_t> set;
            std::vector<int> losses;  // the places of each PES in the set
            for (size_t i = 0; i < sub.samePts.size(); ++i)
            {
                const auto [from, to] = segments(sub.samePts[i], i == 0, i + 1 == sub.samePts.size());
                const bool lastPes = i + 1 == sub.samePts.size();
                for (const int at : sub.samePtsLosses[i])
                    if (at >= static_cast<int>(from) &&
                        (at < static_cast<int>(to) || (lastPes && at == static_cast<int>(to))))
                        losses.push_back(static_cast<int>(set.size()) + at - static_cast<int>(from));
                set.insert(set.end(), sub.samePts[i].begin() + static_cast<std::ptrdiff_t>(from),
                           sub.samePts[i].begin() + static_cast<std::ptrdiff_t>(to));
            }
            decode(set, std::move(losses));
        }
        sub.samePts.clear();
        sub.samePtsLosses.clear();
    }
    else if (!sub.pes.empty() && sub.pts >= 0)
        decode(sub.pes, std::move(sub.losses));
    sub.pes.clear();
    sub.losses.clear();
    if (last)
    {
        MediaPacket pkt;
        if (sub.converter->finish(&pkt))
        {
            append(pkt);
            delete[] pkt.payload;
        }
    }
}

void TSDemuxer::openFile(const std::string& streamName)
{
    m_streamName = streamName;
    m_streamNameLow = strToLowerCase(unquoteStr(streamName));
    readClose();
    m_clockWrap.clear();
    m_lastClock = INT_MIN;
    m_lastPesPts.clear();
    m_dvbSubtitles.clear();
    m_dvbSubtitlesFinished = false;
    m_lastPesDts.clear();
    m_fullPtsTime.clear();
    m_fullDtsTime.clear();
    m_firstPtsTime.clear();
    memset(m_pesWithTime, 0, sizeof(m_pesWithTime));
    memset(m_pesVideoId, 0, sizeof(m_pesVideoId));
    m_ptsPesSeen.clear();
    m_startRuns.clear();
    m_videoFirstPtsOfPid.clear();
    m_videoPesOfPid.clear();
    memset(m_leadPes, 0, sizeof(m_leadPes));
    memset(m_leadDrop, 0, sizeof(m_leadDrop));
    memset(m_leadVideoId, 0, sizeof(m_leadVideoId));
    m_leadHeldFirstPts.clear();
    m_subWait.clear();
    m_subWaitOn = false;
    m_subWaitForAv1 = false;
    m_subWaitSoundPid = -1;
    m_subWaitDone = false;
    m_subWaitOwn = false;
    m_subWaitOwnDone = false;
    m_subWaitPackets = 0;
    m_partCutBeforeHold.clear();
    m_leadHeld.clear();
    memset(m_leadUndecided, 0, sizeof(m_leadUndecided));
    memset(m_lastCounter, 0xFF, sizeof(m_lastCounter));
    m_firstDtsTime.clear();
    m_clipStartOfPid.clear();
    m_firstPCRTime = -1;
    m_lastPCRVal = -1;

    m_m2tsMode = isM2TSExt(streamName);

    if (!m_bufferedReader->openStream(m_readerID, m_streamName.c_str()))
        THROW(ERR_FILE_NOT_FOUND, "Can't open stream " << m_streamName)
    if (m_m2tsMode)
        checkEncryptedInput(m_streamName, true);  // a .m2ts still encrypted (encryptedInput.h)

    m_pmtPid = -1;
    m_codecReady = false;
    m_readCnt = 0;
    m_dataProcessed = 0;
    m_notificated = false;
}

void TSDemuxer::readClose() {}

TSDemuxer::~TSDemuxer()
{
    try
    {
        reportDamage();  // a mux that ends before the end of the file, as with --cut-end
    }
    catch (...)
    {
    }
    m_bufferedReader->deleteReader(m_readerID);
}

void TSDemuxer::noteDamage(const TSPacket* tsPacket, const int pid)
{
    if (!tsPacket->dataExists)
        return;  // the counter goes on with a payload only
    PidDamage& damage = m_damage[pid];
    // the time of the last PES of the track, from its first one: where the damage begins. A subtitle track counts from
    // the first picture of the video, as its reader gives the times of its pictures: its own first PES may come
    // minutes into the film, and the two warnings of one lost packet gave two times.
    const auto at = [&]() -> int64_t
    {
        const auto last = m_damagePts.find(pid);
        if (last == m_damagePts.end())
            return -1;
        if (isSubtitlePid(pid))
            return (std::max)(int64_t{0}, last->second - subtitleBase(pid) + m_prevFileLen);  // as its reader times it
        const auto first = m_firstPtsTime.find(pid);
        return first != m_firstPtsTime.end() ? last->second - first->second : -1;
    };
    damage.packets++;
    // A packet the receiver marks as damaged (transport_error_indicator) has header bits that cannot be trusted, its
    // scrambling bits among them: a badly received recording got "marked scrambled" warnings for packets in the clear,
    // and an encrypted track with reception errors was only warned about, as not all its packets were scrambled
    if (tsPacket->tei)
        damage.damaged++;
    else if (tsPacket->sc != 0 && damage.scrambled++ == 0)
        damage.scrambledAt = at();
    // A discontinuity the stream declares (discontinuity_indicator) starts the count again
    const bool declared =
        tsPacket->afExists && tsPacket->adaptiveField.length > 0 && tsPacket->adaptiveField.discontinuityIndicator;
    // ** THE SAME COUNTER WITH ANOTHER PAYLOAD IS A LOSS. ** A packet sent twice comes right after itself, each byte
    // the same, and is passed over before this is called (simpleDemuxBlock). The same counter on a packet with another
    // payload was taken for such a copy, and no packet counted as missing: where 15 packets of a track, or 31 or any
    // 16 more, were lost, the counter comes back to the same value, and the sound after such a loss came early by it
    // with no word. The counter goes on only by one from packet to packet, so 15 (and a multiple of 16 more) are
    // missing there, or the copy is damaged.
    if (damage.lastCounter >= 0 && !declared)
    {
        const int lost = (static_cast<int>(tsPacket->counter) - damage.lastCounter - 1) & 15;
        if (lost > 0 && damage.lost == 0)
        {
            damage.lostAt = at();
            damage.lostFile = m_curFileNum;
        }
        damage.lost += lost;
    }
    damage.lastCounter = static_cast<int>(tsPacket->counter);
}

void TSDemuxer::reportDamage()
{
    if (!m_reportDamage || m_damageReported)
        return;
    m_damageReported = true;
    const auto where = [](const int64_t at)
    { return at < 0 ? std::string() : ", the first at " + floatToTime(static_cast<double>(at) / 90000.0, '.'); };
    // A rest of a packet at the start of a file cut at any byte is passed over without a word; more than two packets
    // of no packet at all are a damaged part, which a TS cut off or overwritten with zeros lost without a word
    // the file of a join the damage is in, not the first one (each file is read with its own packet length)
    const auto fileOf = [this](const size_t n)
    { return m_joinFiles.size() > 1 && n < m_joinFiles.size() ? unquoteStr(m_joinFiles[n]) : m_streamName; };
    // ** SUBTITLES BEFORE THE PICTURE OF THEIR PROGRAM ARE LEFT OUT WITH A WORD. ** Of a program whose first picture
    // comes after the picture of another program, the subtitles that lie before that first picture have no place on
    // its timeline.
    const auto programOf = [this](const int pid)
    {
        const auto stream = m_pmt.pidList.find(pid);
        return stream != m_pmt.pidList.end() ? stream->second.m_programNumber : -1;
    };
    for (const auto& [pid, count] : m_beforeOwnPicture)
        if (!m_ownPictureMissing.count(programOf(pid)))
            LTRACE(LT_WARN, 2,
                   "Warning: " << count << " subtitle(s) of track " << pid
                               << " come before the first picture of its program and are left out.");
    for (const int pid : m_pgsBeforeOwnPicture)
        if (!m_ownPictureMissing.count(programOf(pid)))
            LTRACE(LT_WARN, 2,
                   "Warning: subtitles of track "
                       << pid << " that come before the first picture of its program are left out.");
    for (const auto& [pid, info] : m_pmt.pidList)
        if (pid >= 0 && pid < 8192 && m_acceptedPidCache[pid] && isSubtitlePid(pid) &&
            m_ownPictureMissing.count(info.m_programNumber))
            LTRACE(LT_WARN, 2,
                   "Warning: the picture of the program of subtitle track "
                       << pid << " did not come; its subtitles are timed from the picture of another program.");
    if (m_noPacketBytes > 2 * 192)
        LTRACE(LT_WARN, 2,
               "Warning: " << m_noPacketBytes << " bytes of \"" << fileOf(m_noPacketFile)
                           << "\" are not TS packets and were passed over, as in a damaged part of the file or one "
                              "overwritten with zeros. What the tracks held there is lost, and the frames around it "
                              "may be damaged.");
    if (m_endInsidePacket > 0)
        LTRACE(LT_WARN, 2,
               "Warning: \"" << fileOf(m_endInsideFile) << "\" ends " << m_endInsidePacket
                             << " bytes into a TS packet: the file was cut off, so the last frames of its tracks may "
                                "be damaged.");
    for (const auto& [pid, damage] : m_damage)
    {
        LTRACE(LT_DEBUG, 0,
               "TS \"" << m_streamName << "\" PID " << pid << ": " << damage.packets << " packets, " << damage.lost
                       << " missing by the continuity counter" << where(damage.lostAt) << ", " << damage.scrambled
                       << " marked scrambled, " << damage.damaged << " marked damaged");
        // the packets the receiver delivered without errors: only their scrambling bits say anything
        const int64_t clean = damage.packets - damage.damaged;
        const std::string unless = damage.damaged > 0
                                       ? " (" + std::to_string(damage.damaged) +
                                             " more are marked damaged by the receiver and say nothing about it)"
                                       : std::string();
        if (damage.packets > 0 && clean == 0)
            LTRACE(LT_WARN, 2,
                   "Warning: all " << damage.packets << " packets of track " << pid << " of \"" << m_streamName
                                   << "\" are marked damaged by the receiver (transport_error_indicator), so whether "
                                      "the track is scrambled cannot be judged, and what it holds is damaged.");
        if (clean > 0 && damage.scrambled == clean)
            THROW(ERR_SOURCE, "Track " << pid << " of \"" << m_streamName << "\" is scrambled: all " << clean
                                       << " of its packets are marked so (transport_scrambling_control)" << unless
                                       << ", and what they hold cannot be read. A recording of an encrypted channel "
                                          "needs to be decrypted before muxing; or leave the track out.")
        if (damage.scrambled > 0)
            LTRACE(LT_WARN, 2,
                   "Warning: " << damage.scrambled << " of the " << clean << " packets of track " << pid << " of \""
                               << m_streamName << "\"" << " are marked scrambled (transport_scrambling_control)"
                               << where(damage.scrambledAt) << unless
                               << ". What they hold cannot be read, and the frames they belong to are damaged.");
        const auto info = m_pmt.pidList.find(pid);
        if (damage.lost > 0 && info != m_pmt.pidList.end() && isVideoPID(info->second.m_streamType))
            LTRACE(LT_WARN, 2,
                   "Warning: at least " << damage.lost << " packets of track " << pid << " of \""
                                        << fileOf(damage.lostFile) << "\" are missing: its continuity counter skips"
                                        << where(damage.lostAt) << ". The pictures they belong to are damaged.");
        // A subtitle track too: a lost packet that held a whole segment, as a composition of one packet, left its
        // picture out without a word (a segment that lost only some of its bytes is said by the PGS reader)
        else if (damage.lost > 0 && isSubtitlePid(pid))
            LTRACE(LT_WARN, 2,
                   "Warning: at least " << damage.lost << " packets of subtitle track " << pid << " of \""
                                        << fileOf(damage.lostFile) << "\" are missing: its continuity counter skips"
                                        << where(damage.lostAt)
                                        << ". The subtitles they belong to may be damaged or missing.");
        // ** AND A SOUND TRACK WHOSE TIME DOES NOT GO ON BY ITS PES. ** The sound of a codec whose reader times its
        // frames by counting (noteSoundGap) goes on at its own time after a loss, and says so. Any other sound, as
        // TrueHD, LPCM or Opus, or a track read through a filter, was left without a word: where whole frames of it
        // were lost, it comes early by them, to its end.
        else if (damage.lost > 0 && info != m_pmt.pidList.end() && isSoundTrack(info->second) &&
                 (m_reframedPid[pid] ||
                  !countsFrames(isAudioStreamType(info->second.m_streamType) || info->second.m_soundDescriptor == 0
                                    ? info->second.m_streamType
                                    : static_cast<StreamType>(info->second.m_soundDescriptor))))
            LTRACE(LT_WARN, 2,
                   "Warning: at least " << damage.lost << " packets of sound track " << pid << " of \""
                                        << fileOf(damage.lostFile) << "\" are missing: its continuity counter skips"
                                        << where(damage.lostAt)
                                        << ". The sound after them may come early by as much as was lost.");
    }
}

int64_t TSDemuxer::getDemuxedSize() { return m_dataProcessed; }

void TSDemuxer::setFileIterator(FileNameIterator* itr)
{
    // The files of a join or a playlist, for getTrackPacketFps: a first clip may be too short to give a rate
    if (const auto* list = dynamic_cast<const FileListIterator*>(itr))
    {
        m_joinFiles = list->getFiles();
        m_clipParts = list->getClipParts();
        m_playlist = list->isPlaylist();
        m_clipTimes = list->getClipTimes();
    }
    const auto br = dynamic_cast<BufferedFileReader*>(m_bufferedReader);
    if (br)
        br->setFileIterator(itr, m_readerID);
    else if (itr != nullptr)
        THROW(ERR_SOURCE, "Can not set file iterator. Reader does not support bufferedReader interface.")
}

// ** THE PACKETS OF A FILE ARE 188, 192 OR 204 BYTES. ** The length of the packets that begin at buf and where the sync
// byte sits in one: 192 is an M2TS packet, its sync byte after a 4-byte header; 204 has 16 bytes after each packet.
// Eight sync bytes in a row decide it, the preferred length tried first; 0 where none fits. The duration and the rate
// from the PES times stepped by 188 or 192 only, so a file of 204-byte packets, which the demuxer reads, had neither: a
// video that names no rate was muxed at 25 fps from it (#46).
// ** A FILE CUT AT ANY BYTE HAS A LENGTH AND A RATE. ** The sync byte was looked for at the start of a packet only (or
// 4 bytes in, for M2TS): a file that begins inside a packet, as the second part of a recording split by size does,
// had no duration and no rate from its PES times, and a video that names no rate was muxed at 25 fps from it. The
// grid is looked for from any of the first bytes, as the demuxer does (checkForRealM2ts), and syncAt is where its
// first sync byte lies; the grids of the file from its start are syncAt + n * the length.
static int tsPacketStride(const uint8_t* buf, const size_t len, const int preferred, size_t* syncAt)
{
    for (const int s : {preferred, 192, 188, 204})
    {
        const auto step = static_cast<size_t>(s);
        for (size_t first = 0; first < step && first + 8 * step <= len; ++first)
        {
            bool all = true;
            for (int k = 0; k < 8 && all; ++k) all = buf[first + k * step] == 0x47;
            if (all)
            {
                *syncAt = first;
                return s;
            }
        }
    }
    return 0;
}

// syncAt: where the first sync byte of the file lies, from its start (tsPacketStride)
int64_t getLastPCR(const File& file, const int bufferSize, const int frameSize, const int64_t fileSize,
                   const int pcrPid, const size_t syncAt)
{
    // The mux reads the end itself where it comes to it: here a refused read only leaves the length unknown
    const failedReads::Aside look;
    // pcr from end of file; read from a place a whole number of packets from the start, so the grid is the same
    const auto tmpBuffer = new uint8_t[bufferSize];
    file.seek(largerOf(fileSize - fileSize % frameSize - bufferSize, 0), File::SeekMethod::smBegin);
    const int len = file.read(tmpBuffer, bufferSize);
    if (len < 1)
    {
        delete[] tmpBuffer;
        return -2;  // read error
    }
    // the grid of the end itself where it has one: bytes lost on the way move it, and the end was read on the grid of
    // the start, so that such a file had no length
    size_t at = syncAt;
    size_t own = 0;
    if (tsPacketStride(tmpBuffer, static_cast<size_t>(len), frameSize, &own) == frameSize)
        at = own;
    uint8_t* curPtr = tmpBuffer;
    const uint8_t* bufferEnd = tmpBuffer + len;
    int64_t lastPcrVal = -1;
    // a packet whole in the buffer and with its sync byte: where the grid does not fit the file, as where no length
    // was found, the bytes read as a clock reference were none, and gave the file a wrong length
    for (; curPtr + at + TS_FRAME_SIZE <= bufferEnd; curPtr += frameSize)
    {
        const auto tsPacket = reinterpret_cast<TSPacket*>(curPtr + at);
        if (curPtr[at] != 0x47)
            continue;
        if (tsPacket->afExists && tsPacket->adaptiveField.length && tsPacket->adaptiveField.pcrExist &&
            (pcrPid < 0 || tsPacket->getPID() == pcrPid))
        {
            lastPcrVal = tsPacket->adaptiveField.getPCR33();
        }
    }
    delete[] tmpBuffer;
    return lastPcrVal;
}

int64_t getTSDuration(const char* fileName)
{
    try
    {
        int frameSize = 188;
        if (isM2TSExt(fileName))
            frameSize = 192;
        int64_t fileSize;
        File file(fileName, File::ofRead);
        if (!file.size(&fileSize))
            return -1;
        // the start: 4 MB, as a clock reference may come 0.1 s after another, and 256 KB of a UHD disc are 20 ms
        int bufferSize = 4 * 1024 * 1024;
        const auto tmpBuffer = new uint8_t[bufferSize];
        // pcr from start of file
        const int len = file.read(tmpBuffer, bufferSize);
        if (len < 1)
        {
            delete[] tmpBuffer;
            return 0;
        }
        // the packet length the file has, where it is not the one its name gives (tsPacketStride); where none is found,
        // as in a file of a few packets or with a damaged sync byte at its start, the one of its name, as before
        size_t syncAt = frameSize == 192 ? 4 : 0;
        if (const int found = tsPacketStride(tmpBuffer, static_cast<size_t>(len), frameSize, &syncAt); found != 0)
            frameSize = found;
        bufferSize -= bufferSize % frameSize;
        uint8_t* curPtr = tmpBuffer;
        const uint8_t* bufferEnd = tmpBuffer + (std::min)(len, bufferSize);
        int64_t firstPcrVal = 0;
        int pcrPid = -1;
        // a packet whole in the buffer and with its sync byte (getLastPCR)
        for (; curPtr + syncAt + TS_FRAME_SIZE <= bufferEnd; curPtr += frameSize)
        {
            const auto tsPacket = reinterpret_cast<TSPacket*>(curPtr + syncAt);
            if (curPtr[syncAt] != 0x47)
                continue;
            if (tsPacket->afExists && tsPacket->adaptiveField.length && tsPacket->adaptiveField.pcrExist)
            {
                firstPcrVal = tsPacket->adaptiveField.getPCR33();
                pcrPid = tsPacket->getPID();
                break;
            }
        }
        delete[] tmpBuffer;
        // no clock reference in the first 256 KB: the first value stayed 0, and the length of the file was the time
        // of its last reference, up to 26 hours. The file has no length to state.
        if (pcrPid < 0)
            return 0;

        int64_t lastPcrVal;
        bufferSize = 1024 * 256;
        bufferSize -= bufferSize % frameSize;
        do
        {
            lastPcrVal = getLastPCR(file, bufferSize, frameSize, fileSize, pcrPid, syncAt);
            bufferSize *= 4;
        } while (lastPcrVal == -1 && bufferSize <= 1024 * 1024);

        file.close();
        if (lastPcrVal < 0)
            return 0;
        // The first and last clock reference come from the SAME PID: a broadcast capture carries one
        // clock per programme, and subtracting one programme's clock from another's printed a
        // duration of minus twelve hours. And the 33 bit clock may wrap once inside a file.
        //
        // A clock that wraps goes from the top of its range to the bottom. One that only ends lower has jumped back, as
        // at the end of a capture, and that gave a length of more than 26 hours, which then refused the mux as past the
        // limit of the clock. The file then has no length to state.
        int64_t span = lastPcrVal - firstPcrVal;
        if (span < 0)
        {
            if (firstPcrVal < 1ll << 32 || lastPcrVal >= 1ll << 32)
                return 0;
            span += 1ll << 33;
        }
        return span;
    }
    catch (...)
    {
        return 0;
    }
}

int64_t TSDemuxer::getFileDurationNano() const { return getTSDuration(m_streamName.c_str()) * 1000000000ll / 90000ll; }

namespace
{
// Counts the pictures that begin in each PES of a video stream, from the NAL unit (or VC-1 start code) after each
// start code: the first slice of a picture, or a VVC picture header. A start code split between two TS packets is
// still found, as the bytes run on through one counter.
//
// ** H.264 CODED AS FIELDS (PAFF). ** Each field has a first slice of its own. A PES that carried a field pair counted
// two pictures and gave no rate, and a PES for each field gave the field rate, which the readers refuse for an
// interlaced stream: both were muxed at 25, and a 29.97 disc clip written without timing played 17 % slow (600 frames
// over 23.96 s, not 19.99 s). So for H.264 the head of each first slice is read, with the SPS and PPS met before it,
// and the slice is a frame, a first field, or the second field of a pair: of the other parity, directly after a field
// that has no pair yet, with its frame_num, and no IDR (the second field of an IDR picture is not one). A reference
// field and a non-reference field are paired as well. A second field is no new picture, and a PES whose first
// picture start is one gives no time, as its time is that of a field. A first slice that cannot be read so, as
// before the first SPS of a cut stream, gives its PES no time either: a wrong reading would give a field stream the
// field rate and play it twice as fast, so where nothing can be told nothing is said. The NAL units are gathered
// across the TS packets of their PES, so a parameter set or slice header split between packets is read whole.
class PictureStarts
{
   public:
    explicit PictureStarts(const StreamType type)
    {
        switch (type)
        {
        case StreamType::VIDEO_H264:
            m_need = 2;
            break;
        case StreamType::VIDEO_H265:
        case StreamType::VIDEO_H266:
            m_need = 3;
            break;
        case StreamType::VIDEO_VC1:
            m_need = 1;
            break;
        default:
            m_need = 0;  // not counted
        }
        m_type = type;
    }
    void newPes()
    {
        m_inPes = 0;
        m_first = Kind::NONE;
        m_unknown = false;
        m_last = 0xffffffff;
        m_have = -1;
    }
    // The PES ends: an H.264 NAL unit still being gathered was its last one
    void endPes()
    {
        if (m_type == StreamType::VIDEO_H264)
            endNal();
    }
    void feed(const uint8_t* p, const uint8_t* end)
    {
        if (m_need == 0)
            return;
        if (m_type == StreamType::VIDEO_H264)
        {
            feedH264(p, end);
            return;
        }
        for (; p < end; ++p)
        {
            if (m_have >= 0)
            {
                m_header[m_have++] = *p;
                if (m_have == m_need)
                {
                    m_have = -1;
                    if (isPictureStart())
                        ++m_inPes;
                }
            }
            m_last = m_last << 8 | *p;
            if ((m_last & 0xffffff) == 1)
                m_have = 0;
        }
    }
    // The pictures that begin in the PES; for H.264 the frames and first fields
    [[nodiscard]] int inPes() const { return m_inPes; }
    // Whether the time in the header of the PES is the time of a picture. A PES in which no picture starts keeps its
    // time, as before.
    [[nodiscard]] bool givesTime() const { return !m_unknown && m_first != Kind::SECOND_FIELD; }

   private:
    enum class Kind
    {
        NONE,
        FRAME,
        FIRST_FIELD,
        SECOND_FIELD
    };
    // What is gathered of an H.264 NAL unit: an SPS whole, of a PPS its two ids, of a slice its header as far as
    // bottom_field_flag (at most about 11 bytes, with room for emulation prevention bytes)
    static constexpr size_t SPS_BYTES = 4096;
    static constexpr size_t PPS_BYTES = 16;
    static constexpr size_t SLICE_BYTES = 48;
    static constexpr int NO_NAL = -1;
    static constexpr int NAL_HEADER_NEXT = -2;

    void feedH264(const uint8_t* p, const uint8_t* end)
    {
        for (; p < end; ++p)
        {
            m_last = m_last << 8 | *p;
            if ((m_last & 0xffffff) == 1)
            {
                // the zero bytes of the start code are not part of the NAL unit before it
                while (!m_nal.empty() && m_nal.back() == 0) m_nal.pop_back();
                endNal();
                m_nalType = NAL_HEADER_NEXT;
                continue;
            }
            if (m_nalType == NAL_HEADER_NEXT)
            {
                const int type = *p & 0x1f;
                m_nalBytes = type == 7 ? SPS_BYTES : type == 8 ? PPS_BYTES : type == 1 || type == 5 ? SLICE_BYTES : 0;
                m_nalType = m_nalBytes > 0 ? type : NO_NAL;
            }
            if (m_nalType >= 0)
            {
                m_nal.push_back(*p);
                if (m_nal.size() >= m_nalBytes)
                    endNal();  // all that is read of it is here
            }
        }
    }
    void endNal()
    {
        const int type = m_nalType;
        m_nalType = NO_NAL;
        if (type == 7)
            readSps();
        else if (type == 8)
            readPps();
        else if (type == 1 || type == 5)
            readSlice(type == 5);
        m_nal.clear();
    }
    void readSps()
    {
        auto sps = std::make_unique<SPSUnit>();
        sps->decodeBuffer(m_nal.data(), m_nal.data() + m_nal.size());
        if (sps->deserialize() != 0)
        {
            m_sps.clear();  // which one it was cannot be told: none is trusted until one is read again
            return;
        }
        const unsigned id = sps->seq_parameter_set_id;
        m_sps[id] = std::move(sps);
    }
    void readPps()
    {
        uint8_t rbsp[PPS_BYTES + 8]{};
        const int len = NALUnit::decodeNAL(m_nal.data() + 1, m_nal.data() + m_nal.size(), rbsp, sizeof rbsp);
        try
        {
            BitStreamReader reader{};
            reader.setBuffer(rbsp, rbsp + (std::max)(len, 0));
            const unsigned ppsId = NALUnit::extractUEGolombCode(reader);
            const unsigned spsId = NALUnit::extractUEGolombCode(reader);
            if (ppsId < 256 && spsId < 32)
            {
                m_pps[ppsId] = spsId;
                return;
            }
        }
        catch (BitStreamException&)
        {
        }
        m_pps.clear();  // as for an SPS that cannot be read
    }
    void readSlice(const bool idr)
    {
        uint8_t rbsp[SLICE_BYTES + 8]{};
        const int len = NALUnit::decodeNAL(m_nal.data() + 1, m_nal.data() + m_nal.size(), rbsp, sizeof rbsp);
        SliceUnit::FieldHeader head;
        const bool read = len > 0 && SliceUnit::readFieldHeader(
                                         rbsp, rbsp + len,
                                         [this](const unsigned ppsId) -> const SPSUnit*
                                         {
                                             const auto pps = m_pps.find(ppsId);
                                             if (pps == m_pps.end())
                                                 return nullptr;
                                             const auto sps = m_sps.find(pps->second);
                                             return sps == m_sps.end() ? nullptr : sps->second.get();
                                         },
                                         head);
        if (read && (head.firstMb != 0 || head.plane != 0))
            return;  // a further slice of its picture
        if (!read)
        {
            // a first slice, or one too short to tell, with no SPS or PPS for it yet, or damaged
            m_unknown = true;
            m_unpaired = false;
            return;
        }
        Kind kind;
        if (!head.field)
        {
            kind = Kind::FRAME;
            m_unpaired = false;
        }
        else if (m_unpaired && head.bottom != m_unpairedBottom && head.frameNum == m_unpairedFrameNum && !idr)
        {
            kind = Kind::SECOND_FIELD;
            m_unpaired = false;
        }
        else
        {
            kind = Kind::FIRST_FIELD;
            m_unpaired = true;
            m_unpairedBottom = head.bottom;
            m_unpairedFrameNum = head.frameNum;
        }
        if (kind != Kind::SECOND_FIELD)
            ++m_inPes;
        if (m_first == Kind::NONE)
            m_first = kind;
    }
    [[nodiscard]] bool isPictureStart() const
    {
        const uint8_t* h = m_header;
        switch (m_type)
        {
        case StreamType::VIDEO_H265:  // a slice of layer 0 with first_slice_segment_in_pic_flag
        {
            const int type = h[0] >> 1 & 0x3f;
            const int layer = (h[0] & 1) << 5 | h[1] >> 3;
            return type < 32 && layer == 0 && h[2] & 0x80;
        }
        case StreamType::VIDEO_H266:  // a picture header, or a slice of layer 0 that carries one
        {
            const int layer = h[0] & 0x3f;
            const int type = h[1] >> 3;
            return layer == 0 && (type == 19 || (type < 12 && h[2] & 0x80));
        }
        case StreamType::VIDEO_VC1:  // a frame start code
            return h[0] == 0x0d;
        default:
            return false;
        }
    }
    StreamType m_type;
    int m_need;
    int m_inPes = 0;
    uint32_t m_last = 0xffffffff;
    uint8_t m_header[3]{};
    int m_have = -1;  // -1: no start code just read
    // H.264
    Kind m_first = Kind::NONE;  // the first picture start of the PES
    bool m_unknown = false;     // a slice in the PES that may begin a picture and could not be read
    std::vector<uint8_t> m_nal;
    int m_nalType = NO_NAL;
    size_t m_nalBytes = 0;
    std::map<unsigned, std::unique_ptr<SPSUnit>> m_sps;
    std::map<unsigned, unsigned> m_pps;  // pic_parameter_set_id: seq_parameter_set_id
    bool m_unpaired = false;             // the last picture start was a field that has no pair yet
    bool m_unpairedBottom = false;
    unsigned m_unpairedFrameNum = 0;
};

// The times in the PES headers of one PID in one file, in file order, with what stops them giving the rate.
struct PesTimes
{
    std::vector<int64_t> times;
    int64_t bytes = 0;
    bool withoutTime = false;   // a PES start without a time
    bool manyPictures = false;  // a PES that carries more than one picture
    bool unreadable = false;    // not a transport stream
};

// pictures: the counter of the track, which goes on from one file of a join or a playlist to the next, as the stream
// does: a later file need not repeat the parameter sets, and its pictures are read with those met before.
PesTimes readPesTimes(const std::string& name, const uint32_t pid, PictureStarts& pictures, const size_t maxTimes,
                      const int64_t maxBytes)
{
    PesTimes r;
    File f;
    if (!f.open(name.c_str(), File::ofRead))
    {
        r.unreadable = true;
        return r;
    }
    static constexpr int CHUNK = 4 * 1024 * 1024;
    std::vector<uint8_t> buf(CHUNK + 2 * 192);
    bool inPes = false;
    int64_t pesTime = 0;  // the time in the header of the PES in progress
    int stride = 0;       // 188, 192 for an M2TS or 204: found from the first packets (tsPacketStride)
    size_t syncAt = 0;    // where the sync byte sits in a packet: 4 in an M2TS packet, else 0
    size_t have = 0;      // bytes in buf
    // The PES in progress when the window is full is counted too: its pictures so far are all it can hold. Its time is
    // taken when it ends, as only then is it known whether it is the time of a picture (see PictureStarts).
    const auto endPes = [&]
    {
        pictures.endPes();
        if (!inPes)
            return;
        inPes = false;
        if (pictures.inPes() > 1)
            r.manyPictures = true;
        else if (pictures.givesTime())
        {
            if (!r.times.empty() && pesTime < r.times.front() - (1ll << 32))
                pesTime += 1ll << 33;  // the 33-bit clock wrapped
            r.times.push_back(pesTime);
        }
    };
    while (r.times.size() < maxTimes && !r.withoutTime && !r.manyPictures && r.bytes < maxBytes)
    {
        const int len = f.read(buf.data() + have, CHUNK);
        if (len <= 0)
            break;
        r.bytes += len;
        have += len;
        size_t pos = 0;
        if (stride == 0)
        {
            stride = tsPacketStride(buf.data(), have, 192, &syncAt);
            if (stride == 0)
            {
                r.unreadable = true;
                return r;
            }
        }
        pos = syncAt;
        while (pos + stride <= have && r.times.size() < maxTimes && !r.manyPictures)
        {
            const uint8_t* pk = buf.data() + pos;
            if (pk[0] != 0x47)
            {
                // lost the packet rhythm: find the next sync byte that has another one a packet later
                size_t next = pos + 1;
                while (next + stride < have && !(buf[next] == 0x47 && buf[next + stride] == 0x47)) ++next;
                pos = next;
                continue;
            }
            pos += stride;
            const uint32_t packetPid = (pk[1] & 0x1f) << 8 | pk[2];
            const int afc = pk[3] >> 4 & 3;
            if (packetPid != pid || !(afc & 1))
                continue;
            const int off = afc & 2 ? 5 + pk[4] : 4;
            if (off >= 188)
                continue;
            if (!(pk[1] & 0x40))
            {
                if (inPes)
                    pictures.feed(pk + off, pk + 188);
                continue;
            }
            if (off + 14 > 188)
                continue;
            const uint8_t* pes = pk + off;
            if (pes[0] != 0 || pes[1] != 0 || pes[2] != 1)
                continue;
            endPes();
            if (r.manyPictures || r.times.size() >= maxTimes)
                break;
            if (!(pes[7] & 0x80))
            {
                r.withoutTime = true;
                break;
            }
            pesTime = static_cast<int64_t>(pes[9] & 0x0e) << 29 | static_cast<int64_t>(pes[10]) << 22 |
                      static_cast<int64_t>(pes[11] & 0xfe) << 14 | static_cast<int64_t>(pes[12]) << 7 | pes[13] >> 1;
            inPes = true;
            pictures.newPes();
            const int payload = off + 9 + pes[8];
            if (payload < 188)
                pictures.feed(pk + payload, pk + 188);
        }
        // The packet not yet complete goes to the front for the next read, from its sync byte, so that the next round
        // starts on it (syncAt 0 from then on). Kept with the bytes in front of its sync byte, as it was, the rest
        // grew by the place of the first sync byte, which for a file cut at any byte is up to a packet: more than the
        // room left in buf for 204-byte packets.
        const size_t keep = pos < have ? have - pos : 0;
        if (keep)
            memmove(buf.data(), buf.data() + pos, keep);
        have = keep;
        syncAt = 0;
    }
    if (!r.withoutTime)
        endPes();
    return r;
}
}  // namespace

// A video stream may name no frame rate of its own: HEVC, H.264 or VVC without timing information, AV1 without a timing
// info, which an encoder is free to leave out. In a transport stream the PES header of each picture still carries its
// time, so the rate is the spacing of those times. It was taken to be 25, and a 23.976 film played 4 % fast. The times
// of the track's first pictures are read on a handle of their own, sorted, since pictures come in decoding order, and
// the usual step between them gives the rate: a picture still to come leaves a hole in the order shown, and a jump
// inside a file is not a step. Each clip of a join or a playlist is sorted on its own, and a first clip with fewer
// pictures than the rate needs is followed by the next ones. Nothing is said, and the stream keeps the default, when a
// PES start in the window carries no time (H.222.0 asks for one only every 0.7 s), when a PES carries more than one
// picture, when the steps vary, or when the rate they give is no standard one: a stream without B pictures that put
// two pictures in each PES stepped two pictures at a time and was muxed at 11.988, at half its speed.
// A stream that may code fields gets a rate only from an H.264 track, whose field pairs are counted as one picture
// (PictureStarts); for every other codec the times of its PES may be those of fields, and it keeps the default.
double TSDemuxer::getTrackPacketFps(const uint32_t trackId, const bool fieldCoded)
{
    const auto info = m_pmt.pidList.find(static_cast<int>(trackId));
    const StreamType type = info != m_pmt.pidList.end() ? info->second.m_streamType : StreamType::RESERVED;
    if (fieldCoded && type != StreamType::VIDEO_H264)
        return 0.0;
    if (const auto known = m_packetFps.find(trackId); known != m_packetFps.end())
        return known->second;
    m_packetFps[trackId] = 0.0;
    if (trackId == 0 || trackId >= 0x1fff || m_streamName.empty())
        return 0.0;

    std::vector<std::string> files{unquoteStr(m_streamName)};
    if (!m_joinFiles.empty() && unquoteStr(m_joinFiles.front()) == files.front())
        for (size_t i = 1; i < m_joinFiles.size(); ++i) files.push_back(unquoteStr(m_joinFiles[i]));
    else
        for (const std::string& later : m_laterFiles) files.push_back(unquoteStr(later));

    static constexpr size_t PICTURES = 240;
    PictureStarts pictures(type);
    std::vector<int64_t> steps;
    size_t timed = 0;
    int64_t read = 0;
    for (const std::string& name : files)
    {
        if (timed >= PICTURES || read >= DETECT_STREAM_BUFFER_SIZE)
            break;
        PesTimes clip = readPesTimes(name, trackId, pictures, PICTURES - timed, DETECT_STREAM_BUFFER_SIZE - read);
        if (clip.unreadable && name == files.front())
            return 0.0;
        if (clip.withoutTime || clip.manyPictures)
            return 0.0;
        read += clip.bytes;
        timed += clip.times.size();
        std::vector<int64_t>& times = clip.times;
        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end()), times.end());
        for (size_t i = 1; i < times.size(); ++i) steps.push_back(times[i] - times[i - 1]);
    }
    if (steps.size() < 7)
        return 0.0;
    std::vector<int64_t> sorted = steps;
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
    const int64_t median = sorted[sorted.size() / 2];
    int64_t sum = 0;
    size_t count = 0;
    for (const int64_t step : steps)
        if (std::llabs(step - median) * 8 <= median)
        {
            sum += step;
            ++count;
        }
    if (median <= 0 || count * 4 < steps.size() * 3)
        return 0.0;  // the steps vary: no one rate
    const double fps = 90000.0 * static_cast<double>(count) / static_cast<double>(sum);
    for (const double standard : {12.5, 15000.0 / 1001, 15.0, 24000.0 / 1001, 24.0, 25.0, 30000.0 / 1001, 30.0,
                                  48000.0 / 1001, 48.0, 50.0, 60000.0 / 1001, 60.0, 100.0, 120000.0 / 1001, 120.0})
        if (std::fabs(fps - standard) < standard * 0.0004)
        {
            m_packetFps[trackId] = standard;
            return standard;
        }
    return 0.0;  // no standard rate: the steps are not those of single pictures
}
