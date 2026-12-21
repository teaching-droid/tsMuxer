// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "programStreamDemuxer.h"

#include <algorithm>
#include <cstdio>

#include <fs/systemlog.h>

#include <numeric>
#include <set>
#include <sstream>

#include "bufferedFileReader.h"
#include "crc32.h"
#include "dvdTitles.h"
#include "encryptedInput.h"
#include "mpegVideo.h"
#include "pesPacket.h"
#include "tsDemuxer.h"
#include "tsPacket.h"
#include "wave.h"

using namespace std;

static constexpr int LPCM_FREQS[4] = {48000, 96000, 44100, 32000};

// #define min(a,b) a<=b?a:b

// A program stream decoder also reads ISO/IEC 11172-1 (MPEG-1) system streams (H.222.0, 2.8), whose packets have a
// header of their own: up to 16 stuffing bytes 0xFF, the STD buffer size ('01' and 14 bits), then a PTS ('0010'), a PTS
// and a DTS ('0011'), each coded as in a PES header, or the byte 0x0F when there is no time stamp. A PES header of
// H.222.0 starts with '10' instead. Every packet was read as a PES header, so the payload was taken from a place that
// is not where it starts, and a short packet at the end stopped the read with "Invalid copyLen".
// Returns the length of an MPEG-1 packet header, with its PTS (-1 without one); 0 when the packet has none, and -1 when
// the header goes on past end.
static int mpeg1PacketHeader(const uint8_t* buff, const uint8_t* end, int64_t& pts, int64_t* dts = nullptr)
{
    pts = -1;
    if (dts)
        *dts = -1;
    if (buff[3] == PES_PRIVATE_DATA2 || (buff[6] & 0xc0) == 0x80)
        return 0;
    const int64_t avail = end - buff;
    const int packetEnd = 6 + (buff[4] << 8 | buff[5]);
    int pos = 6;
    // A field of n bytes at pos: 1 when it is there, 0 when it would end past the packet, -1 past the data read so far
    const auto has = [&](const int n) { return pos + n > packetEnd ? 0 : pos + n > avail ? -1 : 1; };
    for (int stuffing = 0;; ++stuffing)
    {
        if (const int h = has(1); h < 1)
            return h;
        if (buff[pos] != 0xff)
            break;
        if (stuffing == 16)
            return 0;
        ++pos;
    }
    if ((buff[pos] & 0xc0) == 0x40)  // STD_buffer_scale and STD_buffer_size
    {
        pos += 2;
        if (const int h = has(1); h < 1)
            return h;
    }
    int fieldLen;
    if ((buff[pos] & 0xf0) == 0x20)
        fieldLen = 5;  // PTS
    else if ((buff[pos] & 0xf0) == 0x30)
        fieldLen = 10;  // PTS and DTS
    else if (buff[pos] == 0x0f)
        fieldLen = 1;
    else
        return 0;
    if (const int h = has(fieldLen); h < 1)
        return h;
    if (fieldLen > 1)
        pts = readTimeField(buff + pos);
    // the decoding time of a picture that is reordered: a B picture's PTS is lower than the one before it, which a
    // test of the decoding times took for a new part of the file at every group of pictures
    if (dts)
        *dts = fieldLen == 10 ? readTimeField(buff + pos + 5) : pts;
    return pos + fieldLen;
}

// The PTS of the packet at buff, for the duration: -1 when it has none, or its header is cut by end.
static int64_t packetPts(uint8_t* buff, const uint8_t* end)
{
    int64_t pts;
    const int mpeg1Len = mpeg1PacketHeader(buff, end, pts);
    if (mpeg1Len != 0)
        return pts;
    const auto pesPacket = reinterpret_cast<PESPacket*>(buff);
    if (end - buff < PESPacket::HEADER_SIZE + PESPacket::PTS_SIZE)
        return -1;
    return (pesPacket->flagsLo & 0x80) == 0x80 ? pesPacket->getPts() : -1;
}

ProgramStreamDemuxer::ProgramStreamDemuxer(const BufferedReaderManager& readManager)
    : m_tmpBuffer{}, m_readManager(readManager), m_dataProcessed(0)
{
    memset(m_streamTypes, 0, sizeof(m_streamTypes));
    memset(m_streamTypeSure, 0, sizeof(m_streamTypeSure));
    memset(m_lpcpHeaderAdded, 0, sizeof(m_lpcpHeaderAdded));
    m_bufferedReader = m_readManager.getReader(m_streamName.c_str());
    m_readerID = m_bufferedReader->createReader(MAX_PES_HEADER_SIZE);
    m_lastReadRez = 0;
    m_lastPesLen = 0;
    m_lastPID = 0;
    m_tmpBufferLen = 0;
    m_firstPTS = -1;
    m_firstVideoPTS = -1;
}

void ProgramStreamDemuxer::setFileIterator(FileNameIterator* itr)
{
    if (const auto* list = dynamic_cast<const FileListIterator*>(itr))
        m_joinFiles = list->getFiles();
    const auto br = dynamic_cast<BufferedReader*>(m_bufferedReader);
    if (br)
        br->setFileIterator(itr, m_readerID);
    else if (itr != nullptr)
        THROW(ERR_SOURCE, "Can not set file iterator. Reader does not support bufferedReader interface.")
}

ProgramStreamDemuxer::~ProgramStreamDemuxer() { m_bufferedReader->deleteReader(m_readerID); }

void ProgramStreamDemuxer::readClose() {}

int64_t ProgramStreamDemuxer::getDemuxedSize() { return m_dataProcessed; }

void ProgramStreamDemuxer::openFile(const std::string& streamName)
{
    m_streamName = streamName;
    m_joinFile = 0;
    m_vobSubPair = isVobSubPair(unquoteStr(streamName));
    readClose();
    // BufferedFileReader* fileReader = dynamic_cast <BufferedFileReader*> (m_bufferedReader);
    if (!m_bufferedReader->openStream(m_readerID, m_streamName.c_str()))
        THROW(ERR_FILE_NOT_FOUND, "Can't open stream " << m_streamName)
    checkEncryptedInput(m_streamName, false);  // a VOB still encrypted (encryptedInput.h)
    m_dataProcessed = 0;
    m_readOffset = 0;
    m_packAt = -1;
}

// A program stream map from its start code on. -1: not all of it, and one byte more, is in the buffer yet. Else the
// bytes the map takes; each entry of its elementary stream map sets the stream type of its stream id. Nothing at or
// past the end of the map is read, and a right CRC is no entry. A type from a map whose CRC is right and that is valid
// now is kept against one from any other map. A map that does not name a stream takes nothing from it: some name only a
// part of the streams.
int ProgramStreamDemuxer::readStreamMap(const uint8_t* map, const uint8_t* bufEnd)
{
    constexpr int maxMapLength = MAX_PES_HEADER_SIZE - 6;
    const ptrdiff_t have = bufEnd - map;
    if (have < 7)
        return -1;
    const int mapLength = map[4] << 8 | map[5];
    if (mapLength > maxMapLength)
        THROW(ERR_SOURCE, "Can't parse Program Stream Map. Too large size " << mapLength << ". Max allowed size "
                                                                            << maxMapLength << " bytes.")
    if (have < mapLength + 7)
        return -1;
    const int mapSize = 6 + mapLength;

    if (mapSize < 10)
        return mapSize;
    const int infoLength = map[8] << 8 | map[9];
    int pos = 10 + infoLength;  // the elementary stream map length
    if (pos + 2 > mapSize)
        return mapSize;
    int left = map[pos] << 8 | map[pos + 1];
    pos += 2;
    const bool whole = calculateCRC32(map, static_cast<uint64_t>(mapSize)) == 0;
    const bool sure = whole && (map[6] & 0x80) != 0;  // current_next_indicator
    const int entriesEnd = whole ? mapSize - 4 : mapSize;
    while (left >= 4 && pos + 4 <= entriesEnd)
    {
        const uint8_t streamType = map[pos];
        const uint8_t streamId = map[pos + 1];
        const int entrySize = 4 + (map[pos + 2] << 8 | map[pos + 3]);
        if (sure || !m_streamTypeSure[streamId])
        {
            m_streamTypes[streamId] = streamType;
            m_streamTypeSure[streamId] = sure;
        }
        left -= entrySize;
        pos += entrySize;
    }
    return mapSize;
}

// The samples of one group of DVD LPCM as a WAV holds them, little endian (s.out bytes from s.in). 16 bit: one sample,
// big endian. 20 and 24 bit: the samples of the group follow the channels across the sample frames; first the upper 16
// bits of each, big endian, then the rest of each, at 24 bit a byte, at 20 bit a nibble, the first of two in the high
// one. A group has 4 samples, a mono one 2: how a disc of 20 or 24 bit mono stores them is not known for certain.
static void dvdLpcmGroup(const int bits, const int samples, const uint8_t* in, uint8_t* out)
{
    if (bits != 20 && bits != 24)
    {
        out[0] = in[1];
        out[1] = in[0];
        return;
    }
    const uint8_t* low = in + 2 * samples;
    for (int i = 0; i < samples; ++i)
    {
        out[3 * i] = bits == 24 ? low[i] : static_cast<uint8_t>((i % 2 == 0 ? low[i / 2] >> 4 : low[i / 2]) << 4);
        out[3 * i + 1] = in[2 * i + 1];
        out[3 * i + 2] = in[2 * i];
    }
}

int ProgramStreamDemuxer::appendLpcm(const int idx, StreamData& out, const uint8_t* data, int len, const int frameAt)
{
    LpcmSubStream& s = m_lpcm[idx];
    // A frame begins with a group that begins a sample frame. A stream that does not begin so, as a part of a VOB cut
    // inside a frame, is taken from its first frame on: from inside a group every sample came out wrong.
    if (s.sync > 0 && !s.started && frameAt >= 0 && frameAt < len)
    {
        s.started = true;
        if ((s.taken + frameAt) % s.sync != 0)
        {
            LTRACE(LT_INFO, 2,
                   "The LPCM track 0x" << std::hex << 0xa0 + idx << std::dec << " of " << m_streamName
                                       << " does not begin with a whole frame; its first " << s.partLen + frameAt
                                       << " bytes are left out.");
            s.partLen = 0;
            s.taken = 0;
            data += frameAt;
            len -= frameAt;
        }
    }
    if (s.sync > 0)
        s.taken = (s.taken + len) % s.sync;
    m_lpcmOut.resize(static_cast<size_t>(s.partLen + len) / s.in * s.out + s.out);
    uint8_t* dst = m_lpcmOut.data();
    if (s.partLen > 0)
    {
        const int take = (std::min)(s.in - s.partLen, len);
        memcpy(s.part + s.partLen, data, take);
        s.partLen += take;
        data += take;
        len -= take;
        if (s.partLen < s.in)
            return 0;
        dvdLpcmGroup(s.bits, s.samples, s.part, dst);
        dst += s.out;
        s.partLen = 0;
    }
    for (; len >= s.in; data += s.in, len -= s.in, dst += s.out) dvdLpcmGroup(s.bits, s.samples, data, dst);
    s.partLen = len;
    memcpy(s.part, data, len);
    const int appended = static_cast<int>(dst - m_lpcmOut.data());
    out.append(m_lpcmOut.data(), appended);
    return appended;
}

// The track a PES packet's payload goes to, 0 for none; afterHeader gets the bytes after the header that are not
// payload. A stream id extension makes the track (stream id << 8) + the extension byte. Private stream 1 without a
// stream type from a map is split by its sub-stream byte, which is the track then. Nothing at or past bufEnd is read.
int ProgramStreamDemuxer::pesTrackId(uint8_t* pkt, uint8_t* bufEnd, const int hdrLength, const bool isMpeg1,
                                     int& afterHeader)
{
    afterHeader = 0;
    const int streamId = pkt[3];
    if (!(streamId >= 0xc0 && streamId <= 0xef) && streamId != PES_PRIVATE_DATA1 && streamId != PES_VC1_ID)
        return 0;

    if (!isMpeg1 && (pkt[7] & 0x01) != 0)
    {
        // to the header's own end; a VC-1 packet has no track without its extension, so there a header length that is
        // too short hides it not
        const ptrdiff_t have =
            streamId == PES_VC1_ID ? bufEnd - pkt : (std::min)(bufEnd - pkt, static_cast<ptrdiff_t>(9 + pkt[8]));
        const uint8_t flags = pkt[7];
        ptrdiff_t pos = 9;
        const int ptsDts = flags >> 6;
        if (ptsDts == 2)
            pos += 5;
        else if (ptsDts == 3)
            pos += 10;
        if (flags & 0x20)  // ESCR
            pos += 6;
        if (flags & 0x10)  // ES rate
            pos += 3;
        if (flags & 0x08)  // trick mode
            pos += 1;
        if (flags & 0x04)  // additional copy info
            pos += 1;
        if (flags & 0x02)  // previous PES CRC
            pos += 2;
        if (pos < have)
        {
            const uint8_t extFlags = pkt[pos++];
            if (extFlags & 0x80)  // private data
                pos += 16;
            bool fieldsHere = true;
            if (extFlags & 0x40)  // pack header field
            {
                if (pos < have)
                    pos += 1 + pkt[pos];
                else
                    fieldsHere = false;
            }
            if (extFlags & 0x20)  // packet sequence counter
                pos += 2;
            if (extFlags & 0x10)  // P-STD buffer
                pos += 2;
            if (fieldsHere && (extFlags & 0x01) != 0 && pos + 1 < have && (pkt[pos] & 0x7f) > 0)
                return streamId << 8 | pkt[pos + 1];
        }
    }

    if (streamId == PES_PRIVATE_DATA1 && m_streamTypes[PES_PRIVATE_DATA1] == 0)
    {
        if (bufEnd - pkt <= hdrLength)
            return 0;
        const int startcode = pkt[hdrLength];  // the sub-stream byte
        uint8_t* curBuf = pkt + hdrLength + 1;
        if (startcode >= 0xa0 && startcode <= 0xaf && bufEnd - curBuf < 6)  // the LPCM header is 6 bytes long
            return 0;
        afterHeader = 1;
        if (startcode >= 0xa0 && startcode <= 0xaf)
        {  // PCM

            MemoryBlock& waveHeader = m_lpcmWaveHeader[startcode - 0xa0];

            if (waveHeader.isEmpty())
            {
                const uint16_t bitdepth = 16 + (curBuf[4] >> 6 & 3) * 4;
                const int samplerate = LPCM_FREQS[curBuf[4] >> 4 & 3];
                const uint16_t channels = 1 + (curBuf[4] & 7);
                wave_format::buildWaveHeader(waveHeader, samplerate, channels, channels >= 6, bitdepth);
                LpcmSubStream& s = m_lpcm[startcode - 0xa0];
                s.bits = bitdepth;
                s.channels = channels;
                if (bitdepth == 20 || bitdepth == 24)
                {
                    s.samples = channels == 1 ? 2 : 4;
                    s.in = s.samples * bitdepth / 8;
                    s.out = s.samples * 3;
                    s.sync = std::lcm(s.samples, static_cast<int>(channels)) / s.samples * s.in;
                    static bool monoSaid = false;
                    if (channels == 1 && !monoSaid)
                        LTRACE(LT_WARN, 2,
                               "Warning: the LPCM track 0x"
                                   << std::hex << startcode << std::dec << " of " << m_streamName << " is mono at "
                                   << bitdepth
                                   << " bit. How a DVD stores such samples is not certain: listen to the result.");
                    monoSaid = channels == 1 || monoSaid;
                }
            }
            if (curBuf[0] > 0 && (curBuf[1] << 8 | curBuf[2]) >= 4)
                m_lpcmFrameAt = (curBuf[1] << 8 | curBuf[2]) - 4;
            else
                m_lpcmFrameAt = -1;

            afterHeader += 6;
        }
        else if ((startcode >= 0x80 && startcode <= 0x9f) || (startcode >= 0xc0 && startcode <= 0xcf))
            afterHeader += 3;  // frame count and first access unit pointer
        return startcode;
    }
    return streamId;
}

void ProgramStreamDemuxer::getTrackList(std::map<int32_t, TrackInfo>& trackList)
{
    // The height a VobSubDecoder takes from the pair's .idx (720x576 where it gives none), for the rate below
    bool ntscPair = false;
    if (m_vobSubPair)
    {
        int height = 576;
        std::istringstream lines(dvdSubtitleIdx(m_streamName));
        std::string line;
        while (std::getline(lines, line))
        {
            int w = 0, h = 0;
            if (line.rfind("size:", 0) == 0 && sscanf(line.c_str() + 5, " %dx%d", &w, &h) == 2 && w > 0 && h > 0 &&
                w <= 1920 && h <= 1080)
                height = h;
        }
        ntscPair = height != 576;
    }
    for (int i = 0x20; i < 0xff; i++)
    {
        if (i >= 0xa0 && i <= 0xaf)
            trackList[i] = TrackInfo(static_cast<int>(StreamType::AUDIO_LPCM), "", 0);  // set track hint
        else
            trackList[i] = TrackInfo(0, "", 0);  // autodetect
        // Sub-streams 0x20 to 0x3F of private stream 1 are DVD subpictures, read as PGS (addSubPicture)
        if (i >= 0x20 && i <= 0x3f)
        {
            trackList[i] = TrackInfo(static_cast<int>(StreamType::SUB_PGS), "", 0);
            // ** THE 29.97 OF AN NTSC VOBSUB PAIR IS NO RATE TO CONVERT FROM. ** A .sub file holds no video: its
            // display sets are given the rate of the television standard of its picture height, 25 for 576 lines
            // and 29.97 for the others. fps= on its line converted the times from it, which is right for 25: a PAL
            // release runs 4 % fast, and its subtitles beside the film at 23.976 are to be slowed with it. An NTSC DVD
            // is not sped up: its subtitle times are real times, those of the film at 23.976 too. Beside a video
            // of 23.976 fps, as the window writes it for a DVD's subtitles muxed with an encode of the film, every
            // subtitle came 25 % late (100 s at 125 s). For a pair of any height but 576, fps= now gives the rate of
            // the pictures and the times stay (srcpgsrate, PGSStreamReader), as for DVD subtitles of a Matroska file
            // without video.
            if (ntscPair)
                trackList[i].m_srcParams["srcpgsrate"] = "guessed";
        }
    }
}

// For trackStartTicks, from every PES with or without a PTS (also those not demuxed): the first PTS of each track,
// and of the first video stream the earliest picture from its first sequence header (MPEG-1/2 00 00 01 B3, VC-1
// 00 00 01 0F, an SPS of H.264, HEVC or VVC), found also where it is split between two PES or comes in a PES without a
// PTS (then the next picture with one is the base). HEVC is timed from that picture, the pictures shown before it are
// left out by the decoder (as tsTrackStart does). The first part of the file ends where the decoding time of that
// video steps back more than half a second or on more than two (the clock starts again); its 33-bit turn is no step.
void ProgramStreamDemuxer::noteStart(const int pid, const bool hasPts, const int64_t pts, const int64_t dts,
                                     const uint8_t* payload, const int len)
{
    if (m_startEnded)
        return;
    const bool video = isVideoPID(pid) || (pid > 0xff && isVideoPID(pid & 0xff));
    if (!video)
    {
        if (hasPts && m_startTrackPts.find(pid) == m_startTrackPts.end())
            m_startTrackPts.emplace(pid, pts);
        return;
    }
    if (m_startVideoPid < 0)
        m_startVideoPid = pid;
    if (pid != m_startVideoPid)
        return;
    if (hasPts)
    {
        if (m_startLastDts >= 0)
        {
            const int64_t step = wrapped(dts - m_startLastDts);
            // back more than a second (deeper than the reordering of B pictures timed by their PTS alone), or on
            // more than two
            if (step < -90000 || step > 180000)
            {
                m_startEnded = true;
                return;
            }
        }
        m_startLastDts = dts;
    }
    if (m_startVideoBase < 0)
    {
        scanStart(pid, payload, len);
        if (m_startSequenceSeen && hasPts)
        {
            m_startVideoBase = pts;
            m_startVideoMin = 0;
        }
        return;
    }
    const int type = m_streamTypes[pid & 0xff];
    if (hasPts && type != static_cast<int>(StreamType::VIDEO_H265) && !m_startHevc)
        m_startVideoMin = (std::min)(m_startVideoMin, wrapped(pts - m_startVideoBase));
}

// The bytes of the first video stream until its first sequence header, across PES (m_startScan holds the last bytes)
void ProgramStreamDemuxer::scanStart(const int pid, const uint8_t* data, const int len)
{
    if (m_startSequenceSeen || m_startVideoBase >= 0 || pid != m_startVideoPid)
        return;
    // a stream whose first sequence header never comes is not scanned on to its end (the reader of the mux does
    // this too): no start of it is known, as before
    m_startScanned += len;
    if (m_startScanned > 64LL * 1024 * 1024)
    {
        m_startEnded = true;
        return;
    }
    const int type = m_streamTypes[pid & 0xff];
    const bool vc1 = pid > 0xff || (pid >= 0x55 && pid <= 0x5f);
    for (int i = 0; i < len && !m_startSequenceSeen; ++i)
    {
        m_startScan = (m_startScan << 8 | data[i]) & 0xffffffffffULL;
        if (m_startH264Sps > 0)
        {
            // the three bytes after an SPS header byte: profile_idc, the constraint flags (their two reserved bits
            // 0) and level_idc. An MPEG-2 slice 0x27 (row 39 of a 720p or 1080 picture) has a profile-like byte
            // after it in a few percent of slices; with the two others, about one in a hundred thousand.
            static constexpr uint8_t PROFILES[] = {66, 77, 88,  100, 110, 122, 244, 44,
                                                   83, 86, 118, 128, 138, 139, 134, 135};
            static constexpr uint8_t LEVELS[] = {9,  10, 11, 12, 13, 20, 21, 22, 30, 31,
                                                 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
            const uint8_t b = data[i];
            bool fits = false;
            if (m_startH264Sps == 1)
                fits = std::find(std::begin(PROFILES), std::end(PROFILES), b) != std::end(PROFILES);
            else if (m_startH264Sps == 2)
                fits = (b & 0x03) == 0;
            else
                fits = std::find(std::begin(LEVELS), std::end(LEVELS), b) != std::end(LEVELS);
            m_startH264Sps = fits ? m_startH264Sps + 1 : 0;
            if (m_startH264Sps == 4)
            {
                m_startH264Sps = 0;
                m_startSequenceSeen = true;
                break;
            }
        }
        // HEVC without a stream map: a VPS or SPS header (40 01, 42 01); an MPEG-2 slice 0x40/0x42 has no 0x01
        // after it (quantiser 0 is not allowed), H.264 has no NAL type 0
        if (type == 0 && !m_startMpeg2Seen && ((m_startScan & 0xffffff0000ULL) == 0x0000010000ULL) &&
            (((m_startScan >> 8) & 0xff) == 0x40 || ((m_startScan >> 8) & 0xff) == 0x42) &&
            (m_startScan & 0xff) == 0x01)
        {
            m_startHevc = true;
            m_startSequenceSeen = true;
            break;
        }
        // the start code prefix 00 00 01, then one byte (or two, for VVC)
        const bool one = (m_startScan & 0xffffff00ULL) == 0x00000100ULL;
        const auto code = static_cast<uint8_t>(m_startScan & 0xff);
        if (type == static_cast<int>(StreamType::VIDEO_H266))
            m_startSequenceSeen = (m_startScan & 0xffffff0000ULL) == 0x0000010000ULL && ((code >> 3) & 0x1f) == 15;
        else if (!one)
            continue;
        else if (type == static_cast<int>(StreamType::VIDEO_H264) || type == static_cast<int>(StreamType::VIDEO_MVC))
            m_startSequenceSeen = (code & 0x1f) == 7;
        else if (type == static_cast<int>(StreamType::VIDEO_H265))
            m_startSequenceSeen = ((code >> 1) & 0x3f) == 33;
        else if (vc1)
            m_startSequenceSeen = code == 0x0f;
        else if (type == 0)
        {
            // No stream map names the codec: MPEG-1/2 (a picture start code 00 00 01 00, which H.264 has not) or
            // H.264 (an SPS, nal_ref_idc not 0, whose next byte is a profile H.264 has), told apart here
            if (code == 0x00)
                m_startMpeg2Seen = true;
            m_startSequenceSeen = code == 0xb3;
            if (!m_startMpeg2Seen && (code == 0x67 || code == 0x47 || code == 0x27))
                m_startH264Sps = 1;  // decided with the next three bytes
            continue;
        }
        else
            m_startSequenceSeen = code == 0xb3;
    }
}

bool ProgramStreamDemuxer::isVideoPID(const uint32_t pid) const
{
    return (pid >= 0x55 && pid <= 0x5f) ||  // vc1
           (pid >= 0xe0 && pid <= 0xef) ||  // mpeg video
           m_streamTypes[pid & 0xff] == static_cast<int>(StreamType::VIDEO_H264) ||
           m_streamTypes[pid & 0xff] == static_cast<int>(StreamType::VIDEO_MVC) ||
           m_streamTypes[pid & 0xff] == static_cast<int>(StreamType::VIDEO_H265) ||
           m_streamTypes[pid & 0xff] == static_cast<int>(StreamType::VIDEO_H266);
}

int ProgramStreamDemuxer::simpleDemuxBlock(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize)
{
    discardSize = m_subPictureSaved;
    m_subPictureSaved = 0;
    uint32_t readedBytes = 0;
    int readRez = 0;
    bool nextFile = false;
    uint8_t* data = m_bufferedReader->readBlock(m_readerID, readedBytes, readRez, &nextFile);  // blocked read mode
    if (readRez == BufferedFileReader::DATA_NOT_READY)
    {
        m_lastReadRez = readRez;
        return BufferedFileReader::DATA_NOT_READY;
    }
    if (readedBytes + m_tmpBufferLen == 0 || (readedBytes == 0 && m_lastReadRez == BufferedReader::DATA_EOF))
    {
        m_lastReadRez = readRez;
        flushSubPictures(demuxedData, acceptedPIDs, discardSize);  // the end of the file came with no data
        return BufferedReader::DATA_EOF;
    }
    if (readedBytes > 0)
        m_bufferedReader->notify(m_readerID, readedBytes);
    // the next file of a join begins; the reader steps over an empty one
    if (nextFile && readedBytes > 0)
        do ++m_joinFile;
        while (m_joinFile + 1 < m_joinFiles.size() && TSDemuxer::isEmptyJoinFile(unquoteStr(m_joinFiles[m_joinFile])));
    // where the data begins in the file, the bytes kept from the read before in front
    const int64_t dataAt = m_readOffset - m_tmpBufferLen;
    m_readOffset += readedBytes;

    m_lastReadRez = readRez;
    data += MAX_PES_HEADER_SIZE;
    const uint8_t* const dataRead = data;  // what lies before it was kept from the read before
    assert(m_tmpBufferLen <= MAX_PES_HEADER_SIZE);
    if (m_tmpBufferLen > 0)
    {
        memcpy(data - m_tmpBufferLen, m_tmpBuffer, m_tmpBufferLen);
        data -= m_tmpBufferLen;
        readedBytes += m_tmpBufferLen;
        m_tmpBufferLen = 0;
    }

    uint8_t* end = data + readedBytes;
    uint8_t* curBuf = data;

    if (m_lastPesLen > 0)
    {
        const int copyLen = smallerOf(readedBytes, m_lastPesLen);
        if (m_startCutPid >= 0)
        {
            scanStart(m_startCutPid, curBuf, copyLen);
            // the header was in the rest of a PES with a PTS: that is the base
            if (m_startSequenceSeen && m_startVideoBase < 0 && m_startCutPts >= 0)
            {
                m_startVideoBase = m_startCutPts;
                m_startVideoMin = 0;
            }
        }
        if (m_lastPID >= 0x20 && m_lastPID <= 0x3f)
        {
            addSubPicture(m_lastPID, curBuf, copyLen, -1, demuxedData[m_lastPID]);
            m_dataProcessed += copyLen;
        }
        else if (m_lastPID >= 0xa0 && m_lastPID <= 0xaf)
        {
            discardSize += copyLen - appendLpcm(m_lastPID - 0xa0, demuxedData[m_lastPID], curBuf, copyLen, -1);
            m_dataProcessed += copyLen;
        }
        else if (m_lastPID > 0)
        {
            StreamData& vect = demuxedData[m_lastPID];
            vect.append(curBuf, copyLen);
            m_dataProcessed += copyLen;
        }
        else
            discardSize += copyLen;
        if (m_lastPesVideo)
        {
            scanVideo(curBuf, copyLen);
            releaseSubPictures(demuxedData, false);
        }
        curBuf += copyLen;
        m_lastPesLen -= copyLen;
        if (m_lastPesLen > 0)
        {
            if (readedBytes > 0)
                return 0;
            return BufferedReader::DATA_EOF;
        }
    }

    const uint8_t* prevBuf = curBuf;
    curBuf = MpegUnitHeader::nextStartCode(curBuf, end);
    discardSize += curBuf - prevBuf;

    while (curBuf <= end - 9)
    {
        const uint8_t* const packetStart = curBuf;
        const auto pesPacket = reinterpret_cast<PESPacket*>(curBuf);
        int startcode = curBuf[3];
        if (startcode == 0xba)  // a pack header: the place an .idx file gives a unit by
            m_packAt = dataAt + (curBuf - data);
        if ((startcode >= 0xc0 && startcode <= 0xef) || startcode == PES_PRIVATE_DATA1 || startcode == PES_VC1_ID)
        {
            int64_t mpeg1Pts;
            int64_t mpeg1Dts;
            const int mpeg1HeaderLen = mpeg1PacketHeader(curBuf, end, mpeg1Pts, &mpeg1Dts);
            const int headerLen = mpeg1HeaderLen > 0 ? mpeg1HeaderLen : pesPacket->getHeaderLength();
            // The header of a sub-stream of private stream 1 is read with the PES header: 4 bytes of it at most, but 7
            // for LPCM. An LPCM header cut by the end of a read, in packs not of 2048 bytes, ended the job with
            // "Invalid copyLen". It waits for the rest, as a cut PES header does.
            const int subHeader = startcode == PES_PRIVATE_DATA1 && curBuf + headerLen < end &&
                                          curBuf[headerLen] >= 0xa0 && curBuf[headerLen] <= 0xaf
                                      ? 7
                                      : 4;
            if (mpeg1HeaderLen < 0 || curBuf + headerLen + subHeader > end)
                break;
            // ** A PACKET SHORTER THAN ITS OWN HEADER IS LEFT OUT. ** One such packet of a damaged file ended the whole
            // job with "Invalid copyLen", and the header of an LPCM track was read from the packet after it.
            const int packetLen = pesPacket->getPacketLength();
            const bool lpcm = subHeader == 7 && m_streamTypes[PES_PRIVATE_DATA1] == 0;
            const bool dvdSub = startcode == PES_PRIVATE_DATA1 && m_streamTypes[PES_PRIVATE_DATA1] == 0;
            const int sub = dvdSub ? curBuf[headerLen] : 0;
            const bool audioSub = (sub >= 0x80 && sub <= 0x9f) || (sub >= 0xc0 && sub <= 0xcf);
            if (packetLen > 0 && packetLen < headerLen + (lpcm ? 7 : audioSub ? 4 : dvdSub ? 1 : 0))
            {
                // (one that ends with its header holds nothing, and is whole)
                if (packetLen != headerLen)
                    noteShortPacket(curBuf < dataRead ? m_keptFile : m_joinFile);
                discardSize += (std::min)(static_cast<int64_t>(packetLen), static_cast<int64_t>(end - curBuf));
                curBuf += (std::min)(static_cast<ptrdiff_t>(packetLen), end - curBuf);
                prevBuf = curBuf;
                curBuf = MpegUnitHeader::nextStartCode(curBuf, end);
                discardSize += curBuf - prevBuf;
                continue;
            }
            int afterHeader = 0;
            startcode = pesTrackId(curBuf, end, headerLen, mpeg1HeaderLen > 0, afterHeader);
            const bool hasPts = mpeg1HeaderLen > 0 ? mpeg1Pts >= 0 : (pesPacket->flagsLo & 0x80) == 0x80;
            m_lastPesVideo = false;
            if (startcode == 0xe0)  // the video of a DVD: the time line of its subtitles
            {
                m_pesPts = -1;
                if (hasPts)
                {
                    const int64_t pts = mpeg1HeaderLen > 0 ? mpeg1Pts : pesPacket->getPts();
                    noteVideoTime(pts, mpeg1HeaderLen > 0                    ? mpeg1Dts
                                       : (pesPacket->flagsLo & 0xc0) == 0xc0 ? pesPacket->getDts()
                                                                             : pts);
                }
                const uint8_t* p = curBuf + headerLen + afterHeader;
                const int len = pesPacket->getPacketLength() - headerLen - afterHeader;
                const int have = static_cast<int>((std::min)(static_cast<int64_t>(len), static_cast<int64_t>(end - p)));
                if (have > 0)
                {
                    scanVideo(p, have);
                    releaseSubPictures(demuxedData, false);
                }
                m_lastPesVideo = have < len;
            }
            {
                const uint8_t* payloadStart = curBuf + headerLen + afterHeader;
                const int64_t length = pesPacket->getPacketLength() - headerLen - afterHeader;
                const int64_t ptsOf = !hasPts ? -1 : mpeg1HeaderLen > 0 ? mpeg1Pts : pesPacket->getPts();
                const int64_t dtsOf = !hasPts                               ? -1
                                      : mpeg1HeaderLen > 0                  ? mpeg1Dts
                                      : (pesPacket->flagsLo & 0xc0) == 0xc0 ? pesPacket->getDts()
                                                                            : ptsOf;
                noteStart(startcode, hasPts, ptsOf, dtsOf, payloadStart,
                          static_cast<int>(
                              (std::max)(int64_t{0}, (std::min)(length, static_cast<int64_t>(end - payloadStart)))));
                m_startCutPid = length > end - payloadStart ? startcode : -1;
                m_startCutPts = ptsOf;
            }
            const bool subPicture = startcode >= 0x20 && startcode <= 0x3f;
            if (subPicture && acceptedPIDs.find(startcode) != acceptedPIDs.end())
            {
                const uint8_t* payloadData = curBuf + headerLen + afterHeader;
                const int pesPayloadLen = pesPacket->getPacketLength() - headerLen - afterHeader;
                const int copyLen = smallerOf(pesPayloadLen, (int)(end - payloadData));
                if (copyLen < 0)
                    THROW(ERR_SOURCE, "Invalid copyLen")
                addSubPicture(startcode, payloadData, copyLen,
                              !hasPts              ? -1
                              : mpeg1HeaderLen > 0 ? mpeg1Pts
                                                   : pesPacket->getPts(),
                              demuxedData[startcode]);
                m_dataProcessed += copyLen;
                discardSize += payloadData - curBuf;
                if (copyLen < pesPayloadLen)
                {
                    m_lastPesLen = pesPayloadLen - copyLen;
                    m_lastPID = startcode;
                    return 0;
                }
                curBuf += pesPacket->getPacketLength();
            }
            else if (acceptedPIDs.find(startcode) != acceptedPIDs.end())
            {
                if (hasPts)
                {
                    const int64_t curPts = mpeg1HeaderLen > 0 ? mpeg1Pts : pesPacket->getPts();
                    if (isVideoPID(startcode))
                        noteSourceTime(startcode, curPts * 100000 / 9, 100000 / 9, static_cast<size_t>(m_parts));
                    if (m_firstPTS == -1 || curPts < m_firstPTS)
                        m_firstPTS = curPts;
                    if (isVideoPID(startcode) && (m_firstVideoPTS == -1 || curPts < m_firstVideoPTS))
                        m_firstVideoPTS = curPts;
                    if (m_firstPtsTime.find(startcode) == m_firstPtsTime.end() || curPts < m_firstPtsTime[startcode])
                        m_firstPtsTime[startcode] = curPts;
                }

                StreamData& vect = demuxedData[startcode];

                const int idx = startcode - 0xa0;
                if (idx >= 0 && idx <= 15 && !m_lpcpHeaderAdded[idx])
                {
                    vect.append(m_lpcmWaveHeader[idx].data(), m_lpcmWaveHeader[idx].size());
                    m_lpcpHeaderAdded[idx] = true;
                }

                const uint8_t* payloadData = curBuf + headerLen + afterHeader;
                const int pesPayloadLen = pesPacket->getPacketLength() - headerLen - afterHeader;
                const int copyLen = smallerOf(pesPayloadLen, (int)(end - payloadData));
                if (copyLen < 0)
                {
                    THROW(ERR_SOURCE, "Invalid copyLen")
                }
                if (idx >= 0 && idx <= 15)
                    discardSize += copyLen - appendLpcm(idx, vect, payloadData, copyLen, m_lpcmFrameAt);
                else
                    vect.append(payloadData, copyLen);
                m_dataProcessed += copyLen;
                discardSize += payloadData - curBuf;
                if (copyLen < pesPayloadLen)
                {
                    m_lastPesLen = pesPayloadLen - copyLen;
                    m_lastPID = startcode;
                    return 0;
                }
                curBuf += pesPacket->getPacketLength();
            }
            else
            {
                const int tmpLen = pesPacket->getPacketLength();
                if (tmpLen > end - curBuf)
                {
                    discardSize += end - curBuf;
                    m_lastPID = 0;
                    m_lastPesLen = tmpLen - static_cast<int>(end - curBuf);
                    return 0;
                }
                curBuf += tmpLen;
                discardSize += tmpLen;
            }
        }
        else if (startcode == PES_PROGRAM_STREAM_MAP || startcode == PES_PRIVATE_DATA2)
        {
            // ** PRIVATE STREAM 2 HAS NO PES HEADER. ** One of its bytes was taken for the length of one, and where
            // that reached past the end of the file, the packets after it were left out, with no message.
            m_startCutPid = -1;
            m_lastPesVideo = false;
            const int length =
                startcode == PES_PRIVATE_DATA2 ? pesPacket->getPacketLength() : readStreamMap(curBuf, end);
            if (length == -1)
                break;
            if (length > end - curBuf)
            {
                discardSize += end - curBuf;
                m_lastPID = 0;
                m_lastPesLen = length - static_cast<int>(end - curBuf);
                return 0;
            }
            discardSize += length;
            curBuf += length;
        }
        else
        {
            const int64_t rest = smallerOf(end - curBuf, 4);
            curBuf += rest;
            discardSize += rest;
        }
        // A packet of length 0, as in a damaged file, moved nothing on: the next marker was this one, for ever
        if (curBuf == packetStart)
        {
            curBuf += 4;
            discardSize += 4;
        }
        prevBuf = curBuf;
        curBuf = MpegUnitHeader::nextStartCode(curBuf, end);
        discardSize += curBuf - prevBuf;
    }
    // ** THE FIRST BYTES OF A START CODE ARE KEPT TOO. ** The search for the next start code takes one or two 0 at the
    // end of a read for no part of one: where a packet began on the last two bytes of a read, it was lost, with no
    // message.
    if (curBuf == end)
        for (int i = 0; i < 2 && curBuf > prevBuf && curBuf[-1] == 0; ++i)
        {
            --curBuf;
            --discardSize;
        }
    // What is left is a header cut by the end of the read; it is kept until the rest arrives. Nothing longer than the
    // room for it can be kept, and nothing that fits a program stream is.
    if (end - curBuf > MAX_PES_HEADER_SIZE)
        THROW(ERR_SOURCE, "Can't parse the program stream: a header cut by the end of a read is "
                              << end - curBuf << " bytes long, more than the " << MAX_PES_HEADER_SIZE
                              << " bytes kept for one.")
    if (curBuf >= dataRead)
        m_keptFile = m_joinFile;
    m_tmpBufferLen = static_cast<uint32_t>(end - curBuf);
    if (m_tmpBufferLen > 0)
        memmove(m_tmpBuffer, curBuf, end - curBuf);
    if (readRez == BufferedReader::DATA_EOF)
        flushSubPictures(demuxedData, acceptedPIDs, discardSize);
    return 0;
}

void ProgramStreamDemuxer::noteShortPacket(const size_t file) const
{
    static std::set<std::string> said;  // a job opens a file more than once
    const std::string name = file < m_joinFiles.size() ? unquoteStr(m_joinFiles[file]) : m_streamName;
    if (!traceWarnings::silent && said.insert(name).second)
        LTRACE(
            LT_WARN, 2,
            "Warning: " << name
                        << " has a packet that is shorter than its own header, so it is damaged there. The packet is "
                           "left out, and so is any later one that is shorter than its header.");
}

void ProgramStreamDemuxer::noteVideoTime(const int64_t pts, const int64_t dts)
{
    // The decoding time of a picture only goes forward within a part, its presentation time does not: a picture that
    // is decoded no later than the one before, or a second after it, begins a new part, the next file of a join or
    // the clock of the VOB starting again (a title of the disc parted at a break of its clock, dvdTitleSource). The
    // part before is as long as the fields its pictures show.
    if (m_lastDts >= 0 && (dts <= m_lastDts || dts > m_lastDts + 90000))
    {
        const double length = static_cast<double>(m_segFields) * m_frameTicks / 2;
        LTRACE(LT_DEBUG, 0,
               "VOB " << m_streamName << " (or a file joined to it): the clock starts again at decoding time " << dts
                      << " after " << m_lastDts << "; the part before began at " << m_segFirst << " and showed "
                      << m_segFields << " fields, the next one starts at " << llround(m_segBase + length)
                      << " on the time line (90 kHz)");
        m_segBase += length;
        m_segFirst = -1;
        m_segFields = 0;
        ++m_parts;
    }
    m_lastDts = dts;
    m_lastPts = pts;
    m_pesPts = pts;
}

// The start codes of the video (ISO/IEC 13818-2 6.2): the bytes after each are collected, across packets, for
// videoStartCode
void ProgramStreamDemuxer::scanVideo(const uint8_t* data, const int len)
{
    for (int i = 0; i < len; ++i)
    {
        const uint8_t b = data[i];
        if (m_scanWant > 0)
        {
            m_scanBytes[m_scanHave++] = b;
            if (m_scanHave == m_scanWant)
            {
                m_scanWant = 0;
                videoStartCode(m_scanCode, m_scanBytes);
            }
        }
        m_scanShift = m_scanShift << 8 | b;
        if ((m_scanShift & 0xffffff00) == 0x00000100)
        {
            m_scanCode = b;
            m_scanHave = 0;
            m_scanWant = b == 0x00 ? 2 : b == 0xb5 ? 4 : b == 0xb3 ? 4 : 0;
            if (b == 0x00)
                m_segFields += 2;  // a frame picture, or MPEG-1; corrected by its coding extension
        }
    }
}

void ProgramStreamDemuxer::videoStartCode(const uint8_t code, const uint8_t* b)
{
    if (code == 0xb3)
    {
        // sequence header: the picture height and the frame rate (Table 6-4)
        static constexpr double FRAME_TICKS[9] = {0, 3753.75, 3750, 3600, 3003, 3000, 1800, 1501.5, 1500};
        m_videoHeight = (b[1] & 0x0f) << 8 | b[2];
        if (const int rate = b[3] & 0x0f; rate >= 1 && rate <= 8)
            m_frameTicks = FRAME_TICKS[rate];
    }
    else if (code == 0xb5 && b[0] >> 4 == 1)
        m_progressiveSequence = (b[1] >> 3 & 1) != 0;  // sequence extension
    else if (code == 0xb5 && b[0] >> 4 == 8)
    {
        // picture coding extension: a field picture shows one field, a frame picture two and repeat_first_field one
        // more; in a progressive sequence repeat_first_field doubles or (with top_field_first) triples the frame
        const int structure = b[2] & 3;
        const bool repeat = (b[3] >> 1 & 1) != 0, topFirst = (b[3] >> 7 & 1) != 0;
        int fields = 2;
        if (structure != 3)
            fields = 1;
        else if (repeat)
            fields = m_progressiveSequence ? (topFirst ? 6 : 4) : 3;
        m_segFields += fields - 2;
    }
    else if (code == 0x00 && m_pesPts >= 0)
    {
        // the first picture that starts in a PES with a time: temporal_reference pictures are shown before it in its
        // group of pictures, so the part begins that much earlier
        const int temporalReference = b[0] << 2 | b[1] >> 6;
        const auto shown = static_cast<int64_t>(static_cast<double>(m_pesPts) - temporalReference * m_frameTicks);
        if (m_segFirst < 0 || shown < m_segFirst)
            m_segFirst = shown;
        m_pesPts = -1;
        ++m_pictures;
    }
}

void ProgramStreamDemuxer::addSubPicture(const int stream, const uint8_t* data, const int len, const int64_t pts,
                                         StreamData& out)
{
    SubPicture& sp = m_subPictures[stream];
    if (!sp.decoder)
    {
        // Without an IFO file (said where the track is muxed, METADemuxer) grey, at the size of the video
        std::string idx = dvdSubtitleIdx(m_streamName);
        if (idx.empty())
            idx = "size: 720x" + std::to_string(m_videoHeight > 0 ? m_videoHeight : 480) +
                  "\npalette: 000000, ffffff, 808080, 404040, 000000, ffffff, 808080, 404040, 000000, ffffff, "
                  "808080, 404040, 000000, ffffff, 808080, 404040\n";
        sp.decoder = std::make_unique<VobSubDecoder>(reinterpret_cast<const uint8_t*>(idx.data()),
                                                     static_cast<int>(idx.size()), 0.0);
    }
    // A packet with a time begins a unit; one without goes on with the unit begun. A unit not whole when the next
    // begins is damaged, and one whose start is lost is passed over.
    if (pts >= 0)
    {
        sp.unit.clear();
        sp.pts = pts;
        sp.unitAt = m_packAt;
    }
    else if (sp.unit.empty() && sp.pts < 0)
        return;
    sp.unit.insert(sp.unit.end(), data, data + len);
    if (sp.unit.size() < 2)
        return;
    const size_t size = static_cast<size_t>(sp.unit[0]) << 8 | sp.unit[1];
    if (sp.unit.size() < size)
        return;
    if (m_vobSubPair)
    {
        if (!sp.timesRead)
        {
            std::vector<int64_t> filepos;
            sp.times = vobSubTimes(unquoteStr(m_streamName), stream - 0x20, &filepos);
            for (size_t k = 0; k < filepos.size(); ++k)
                if (filepos[k] >= 0)
                    sp.timeAt.emplace(filepos[k], k);
            sp.timesRead = true;
        }
        // ** A UNIT TAKES THE TIME OF ITS OWN LINE OF THE .IDX FILE. ** The times were given to the units in their
        // order: where a unit of the .sub file was lost or damaged, every subtitle after it took the time of the one
        // before, without a word. Each line of the .idx file gives the place of its unit in the .sub file as well, and
        // a unit now takes the time of the line of its own place; the lines of units that are not there are passed
        // over, said once. Where the lines give no place, or not that of the unit, the order counts as before.
        if (const auto own = sp.timeAt.find(sp.unitAt); own != sp.timeAt.end() && own->second != sp.done)
        {
            if (!m_vobSubLostSaid && own->second > sp.done)
            {
                LTRACE(LT_WARN, 2,
                       "Warning: subtitles of track " << stream << " that the .idx file of " << m_streamName
                                                      << " lists are not in the .sub file; the ones after them keep "
                                                         "their own times.");
                m_vobSubLostSaid = true;
            }
            sp.done = own->second;
        }
        if (sp.done == sp.times.size() && !sp.timesRanOut)
        {
            sp.timesRanOut = true;
            LTRACE(LT_WARN, 2,
                   "Warning: the .idx file of " << m_streamName << " has fewer times than track " << stream
                                                << " has subtitles. The rest take the time in the .sub file.");
        }
        const int64_t at = sp.done < sp.times.size() ? sp.times[sp.done] * 90 : sp.pts;
        ++sp.done;
        placeSubPicture(stream, sp.unit.data(), size, at, out);
    }
    else
    {
        m_heldUnits.push_back(
            {stream, std::vector<uint8_t>(sp.unit.begin(), sp.unit.begin() + static_cast<std::ptrdiff_t>(size)), sp.pts,
             m_parts, m_segBase, m_segFirst, m_lastDts, m_lastPts});
        m_heldAt = m_pictures;
    }
    sp.unit.clear();
    sp.pts = -1;
}

// The units held (m_heldUnits) go on when a picture with a time has come after them, or at the end of the file. A unit
// that came before the start of a part is of the part before if its time is nearer to the last picture of that part
// than to the first of the new one: with a clock that starts again, nothing else tells the two apart.
void ProgramStreamDemuxer::releaseSubPictures(DemuxedData& demuxedData, const bool end)
{
    if (m_heldUnits.empty() || (!end && m_heldAt == m_pictures))
        return;
    // A file without a video gives its units their distance from the first of them
    if (m_segFirst < 0)
        m_segFirst = m_heldUnits.front().pts;
    for (const HeldUnit& unit : m_heldUnits)
    {
        // A still menu starts its clock again at every picture, at the same value: the unit is as near to the part it
        // came in as to the next one, and it belongs to the one it came in, shown with that picture
        const int64_t toPartBefore =
            (std::min)(std::llabs(unit.pts - unit.lastDts), std::llabs(unit.pts - unit.lastPts));
        const bool partBefore =
            unit.part != m_parts && unit.first >= 0 && toPartBefore <= std::llabs(unit.pts - m_segFirst);
        // on the time line of the video: where its part begins, and the time from the first picture of the part
        const int64_t at =
            llround(partBefore ? unit.base : m_segBase) + unit.pts - (partBefore ? unit.first : m_segFirst);
        placeSubPicture(unit.stream, unit.data.data(), unit.data.size(), (std::max)(int64_t{0}, at),
                        demuxedData[unit.stream]);
    }
    m_heldUnits.clear();
}

// A whole unit, with its place on the time line (at, 90 kHz)
void ProgramStreamDemuxer::placeSubPicture(const int stream, const uint8_t* data, const size_t size, const int64_t at,
                                           StreamData& out)
{
    SubPicture& sp = m_subPictures[stream];
    if (m_rawSubPictures.count(stream))
    {
        // the unit as it is, framed as a copied Matroska block: "MKCP", time, duration (-1: the unit says when it
        // ends), a key point, no BlockAdditions, its size and its bytes
        std::vector<uint8_t> rec;
        const auto be = [&rec](const uint64_t v, const int bytes)
        {
            for (int i = bytes - 1; i >= 0; --i) rec.push_back(static_cast<uint8_t>(v >> (8 * i)));
        };
        rec.insert(rec.end(), {'M', 'K', 'C', 'P'});
        be(static_cast<uint64_t>(at * (INTERNAL_PTS_FREQ / 90000)), 8);
        be(static_cast<uint64_t>(-1), 8);
        rec.push_back(1);
        be(0, 4);
        be(size, 4);
        rec.insert(rec.end(), data, data + size);
        out.append(rec.data(), static_cast<int>(rec.size()));
        return;
    }
    std::vector<uint8_t> pgs;
    if (size >= 4)
        sp.decoder->decode(data, static_cast<int>(size), at * (INTERNAL_PTS_FREQ / 90000), -1, pgs);
    out.append(pgs.data(), static_cast<int>(pgs.size()));
    // What the picture says in fewer bytes than the unit was read all the same, though no reader counts it: an .sub
    // with large units beside a short video ended with "The mux stopped before the source was finished" over a whole
    // output
    if (pgs.size() < size)
        m_subPictureSaved += static_cast<int64_t>(size - pgs.size());
}

// The end of the last picture of each track, held until the next (BitmapToPgs::finish)
void ProgramStreamDemuxer::flushSubPictures(DemuxedData& demuxedData, const PIDSet& acceptedPIDs, int64_t& discardSize)
{
    if (m_subFlushed)
        return;
    m_subFlushed = true;
    releaseSubPictures(demuxedData, true);
    for (auto& [stream, sp] : m_subPictures)
    {
        if (!sp.decoder || acceptedPIDs.find(stream) == acceptedPIDs.end() || m_rawSubPictures.count(stream))
            continue;
        std::vector<uint8_t> pgs;
        sp.decoder->finish(pgs);
        demuxedData[stream].append(pgs.data(), static_cast<int>(pgs.size()));
    }
    discardSize += m_subPictureSaved;
    m_subPictureSaved = 0;
}

// ** A TIME STAMP IS TAKEN ONLY FROM A PACKET THE STREAM LEADS TO. ** The length of a file is the span from its first
// time stamp to its last, and both were looked for behind every 00 00 01 of the bytes read. Sound or subtitle data
// that holds these bytes by chance was read as a packet with a time stamp, and a title of a few minutes was listed
// with a length of many hours. A packet counts now when the unit before it (a pack header, a system header or a
// packet, each with its length) ends where it starts; the first one, and the one after bytes that belong to no unit,
// counts when it ends at the start code of another unit or with the file.
namespace
{
// The start code of the unit after the one at cur, when the one at cur ends at it (zero bytes may lie between, two
// sectors of them at most); end when it ends with the file (fileEnd: end is where the file ends); nullptr when cur is
// no such unit.
uint8_t* nextUnit(uint8_t* cur, uint8_t* end, const bool fileEnd)
{
    constexpr int64_t MAX_ZEROS = 4096;
    const int64_t avail = end - cur;
    int64_t len;
    if (cur[3] == 0xb9)  // the end code of the stream
        len = 4;
    else if (cur[3] == 0xba)  // a pack header, of a program stream or of an MPEG-1 system stream
    {
        if (avail >= 14 && (cur[4] & 0xc0) == 0x40)
            len = 14 + (cur[13] & 7);
        else if (avail >= 5 && (cur[4] & 0xf0) == 0x20)
            len = 12;
        else
            return nullptr;
    }
    else if (cur[3] > 0xba && avail >= 6)  // a system header or a packet
        len = 6 + (cur[4] << 8 | cur[5]);
    else
        return nullptr;
    if (len > avail)
        return nullptr;
    uint8_t* next = cur + len;
    const uint8_t* const zerosEnd = end - next > MAX_ZEROS ? next + MAX_ZEROS : end;
    while (next < zerosEnd && *next == 0) ++next;
    if (next == end)
        return fileEnd ? end : nullptr;
    if (*next == 1 && next - (cur + len) >= 2 && end - next > 1 && next[1] >= 0xb9)
        return next - 2;
    return nullptr;
}

// The first and the last time stamp of the packets in [buf, end), -1 without one. A packet that starts in the last
// room bytes is not read. A packet of private stream 2 (the navigation data of a DVD) is not asked: it has no header
// with a time stamp, only data, and its data bytes at that place were read as one.
void packetTimes(uint8_t* buf, uint8_t* end, const bool fileEnd, const int room, int64_t& first, int64_t& last)
{
    first = last = -1;
    bool reached = false;  // the unit before ends at cur
    uint8_t* cur = MpegUnitHeader::nextStartCode(buf, end);
    while (end - cur >= room)
    {
        uint8_t* const next = nextUnit(cur, end, fileEnd);
        const uint8_t startcode = cur[3];
        if ((reached || next) &&
            ((startcode >= 0xc0 && startcode <= 0xef) || startcode == PES_PRIVATE_DATA1 || startcode == PES_VC1_ID))
        {
            if (const int64_t pts = packetPts(cur, end); pts >= 0)
            {
                if (first < 0)
                    first = pts;
                last = pts;
            }
        }
        reached = next != nullptr;
        cur = next ? next : MpegUnitHeader::nextStartCode(cur + 4, end);
    }
}
}  // namespace

int64_t getLastPCR(const File& file, const int bufferSize, const int64_t fileSize)
{
    // The mux reads the end itself where it comes to it: here a refused read only leaves the length unknown
    const failedReads::Aside look;
    const int64_t readAt = largerOf(0, fileSize - bufferSize);
    file.seek(readAt, File::SeekMethod::smBegin);
    const auto tmpBuffer = new uint8_t[bufferSize];
    const int len = file.read(tmpBuffer, bufferSize);
    if (len < 1)
    {
        delete[] tmpBuffer;  // it was left behind when nothing could be read
        return -2;
    }
    int64_t firstPcrVal;
    int64_t lastPcrVal;
    packetTimes(tmpBuffer, tmpBuffer + len, readAt + len == fileSize, 9 + 8, firstPcrVal, lastPcrVal);
    delete[] tmpBuffer;
    return lastPcrVal;
}

int64_t getPSDuration(const char* fileName)
{
    constexpr int BUF_SIZE = 1024 * 256;

    try
    {
        int64_t fileSize;
        File file(fileName, File::ofRead);
        if (!file.size(&fileSize))
            return 0;

        const auto tmpBuffer = new uint8_t[BUF_SIZE];

        // pcr from start of file
        const int len = file.read(tmpBuffer, BUF_SIZE);
        if (len < 1)
        {
            delete[] tmpBuffer;
            return 0;
        }
        int64_t firstPcrVal;
        int64_t lastOfStart;
        packetTimes(tmpBuffer, tmpBuffer + len, len == fileSize, 9, firstPcrVal, lastOfStart);
        if (firstPcrVal < 0)
            firstPcrVal = 0;
        delete[] tmpBuffer;

        // pcr from end of file

        int64_t lastPcrVal;
        int bufferSize = BUF_SIZE;
        do
        {
            lastPcrVal = getLastPCR(file, bufferSize, fileSize);
            bufferSize *= 4;
        } while (lastPcrVal == -1 && bufferSize <= 1024 * 1024);

        file.close();

        // ** A CLOCK THAT ENDS LOWER THAN IT BEGINS GIVES NO NEGATIVE LENGTH. ** Two recordings put one after the
        // other, the second with the lower times, gave "Duration: 00:-1:-36.-518" and a negative durationSeconds, and a
        // clock that wraps inside the file -26 hours. As in a transport stream (getTSDuration): a clock that wraps goes
        // from the top of its 33 bits to the bottom and has 2^33 added; one that only ends lower has jumped back, and
        // the file has no length to state.
        if (lastPcrVal < 0)
            return 0;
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

int64_t ProgramStreamDemuxer::getFileDurationNano() const
{
    return getPSDuration(m_streamName.c_str()) * 1000000000ll / 90000ll;
}
