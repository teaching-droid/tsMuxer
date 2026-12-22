// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "igStreamReader.h"

#include <algorithm>
#include <cstring>

#include <fs/systemlog.h>
#include "byteOrder.h"
#include "fs/file.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace
{
constexpr int RECORD_HEADER = 10;  // marker, two times
constexpr int SEGMENT_HEADER = 3;  // type, length

constexpr uint8_t COMPOSITION_SEGMENT = 0x18;
constexpr uint8_t END_SEGMENT = 0x80;
// The most bytes of a segment's data that fit in one PES packet: the packet holds 65535 bytes after its length field,
// 3 of them flags, 10 the two times (5 where they are equal and one is written) and 3 the segment's type and length.
constexpr int MAX_DATA_TWO_TIMES = 0xFFFF - 3 - 10 - SEGMENT_HEADER;
constexpr int MAX_DATA_ONE_TIME = 0xFFFF - 3 - 5 - SEGMENT_HEADER;

// the segment types accepted
bool igSegmentType(const uint8_t type)
{
    return type == 0x14 || type == 0x15 || type == COMPOSITION_SEGMENT || type == END_SEGMENT;
}

// a time of a record, in 90 kHz ticks
int64_t recordTicks(const uint8_t* pos) { return static_cast<int64_t>(loadBE16(pos)) << 16 | loadBE16(pos + 2); }

int64_t recordTime(const uint8_t* pos) { return ptsToInternalClock(recordTicks(pos)); }

// Reads up to size bytes; fewer only at the end of the file
int readUpTo(const File& file, const std::string& fileName, uint8_t* data, const int size)
{
    int got = 0;
    while (got < size)
    {
        const int len = file.read(data + got, static_cast<uint32_t>(size - got));
        if (len < 0)
            THROW(ERR_SOURCE, "Can't read " << fileName)
        if (len == 0)
            break;
        got += len;
    }
    return got;
}
}  // namespace

int IGStreamReader::needMore()
{
    m_tmpBufferLen = m_bufEnd - m_curPos;
    if (m_tmpBufferLen > 0)
        memmove(m_tmpBuffer.data(), m_curPos, static_cast<size_t>(m_tmpBufferLen));
    return NEED_MORE_DATA;
}

// An empty packet of this track, at the times of the record read last
void IGStreamReader::emptyPacket(MediaPacket& avPacket)
{
    avPacket.producer = this;
    avPacket.codecNumber = CODEC_S_IGS;
    avPacket.trackNo = m_streamIndex;
    avPacket.payload = nullptr;
    avPacket.payloadSize = 0;
    avPacket.packetFlags = 0;
    avPacket.shownDuration = 0;
    avPacket.presentTime = m_pts;
    avPacket.decodeTime = m_dts;
}

int IGStreamReader::flushPacket(MediaPacket& avPacket)
{
    emptyPacket(avPacket);
    return 0;
}

int IGStreamReader::readPacket(MediaPacket& avPacket)
{
    emptyPacket(avPacket);
    if (m_curPos == nullptr)
        return NEED_MORE_DATA;

    if (m_bufEnd - m_curPos < RECORD_HEADER + SEGMENT_HEADER)
        return needMore();
    if (m_curPos[0] != 'I' || m_curPos[1] != 'G' || !igSegmentType(m_curPos[RECORD_HEADER]))
        THROW(ERR_COMMON, "Stream " << m_streamName << ": record missing at byte " << m_processedSize)
    const int segmentLen = SEGMENT_HEADER + loadBE16(m_curPos + RECORD_HEADER + 1);
    if (m_bufEnd - m_curPos < RECORD_HEADER + segmentLen)
        return needMore();

    m_pts = recordTime(m_curPos + 2);
    m_dts = recordTime(m_curPos + 6);
    avPacket.presentTime = m_pts;
    avPacket.decodeTime = m_dts;
    // The times of a record are given first, in an empty packet. METADemuxer reads on the track whose last packet is
    // the earliest, so the segment is taken only when the other tracks have come up to its decoding time.
    m_timesGiven = !m_timesGiven;
    if (m_timesGiven)
        return 0;

    m_curPos += RECORD_HEADER;
    m_processedSize += RECORD_HEADER;
    ++m_segments;

    // A segment is passed on whole, as one packet: passed on in pieces, a packet of another track coming between
    // two pieces would cut it in two.
    avPacket.packetFlags |= MediaPacket::FORCE_NEW_FRAME;  // each segment has its own PES packet
    avPacket.payload = m_curPos;
    avPacket.payloadSize = segmentLen;
    m_curPos += segmentLen;
    m_processedSize += segmentLen;
    return 0;
}

void IGStreamReader::setBuffer(uint8_t* data, const uint32_t dataLen, bool lastBlock)
{
    if (m_tmpBufferLen + dataLen > static_cast<int64_t>(m_tmpBuffer.size()))
        m_tmpBuffer.resize(static_cast<size_t>(m_tmpBufferLen + dataLen));
    if (!m_tmpBuffer.empty() && dataLen > 0)
        memmove(m_tmpBuffer.data() + m_tmpBufferLen, data + MAX_AV_PACKET_SIZE, dataLen);
    m_tmpBufferLen += dataLen;
    m_curPos = m_buffer = m_tmpBuffer.empty() ? nullptr : m_tmpBuffer.data();
    m_bufEnd = m_buffer + m_tmpBufferLen;
    m_tmpBufferLen = 0;
}

int IGStreamReader::writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                                      PriorityDataInfo* priorityData)
{
    if (!m_demuxMode || (avPacket.packetFlags & MediaPacket::FORCE_NEW_FRAME) == 0)
        return 0;
    if (dstEnd - dstBuffer < RECORD_HEADER)
        THROW(ERR_INTERNAL_ERROR, "IG stream error: Not enough buffer for write headers")
    *dstBuffer++ = 'I';
    *dstBuffer++ = 'G';
    // the times the segment has in its source: a timeshift is written into the file name
    for (const int64_t time : {m_pts, m_dts})
    {
        const auto ticks = static_cast<uint32_t>(internalClockToPts(time));
        for (int shift = 24; shift >= 0; shift -= 8) *dstBuffer++ = static_cast<uint8_t>(ticks >> shift);
    }
    return RECORD_HEADER;
}

CheckStreamRez IGStreamReader::checkStream(const uint8_t* buffer, const int len)
{
    CheckStreamRez rez;
    if (buffer != nullptr && len >= RECORD_HEADER + SEGMENT_HEADER && buffer[0] == 'I' && buffer[1] == 'G' &&
        igSegmentType(buffer[RECORD_HEADER]) && recordTicks(buffer + 6) <= recordTicks(buffer + 2))
    {
        const int next = RECORD_HEADER + SEGMENT_HEADER + loadBE16(buffer + RECORD_HEADER + 1);
        if (len >= next + 2 && (buffer[next] != 'I' || buffer[next + 1] != 'G'))
            return rez;
        rez.codecInfo = igsCodecInfo;
        rez.streamDescr = "IGS";
    }
    return rez;
}

IGStreamReader::FileTimes IGStreamReader::checkFile(const std::string& fileName)
{
    File file;
    if (!file.open(fileName.c_str(), File::ofRead | File::ofOpenExisting))
        THROW(ERR_FILE_NOT_FOUND, "Can't open file " << fileName)

    FileTimes times;
    uint8_t head[RECORD_HEADER + SEGMENT_HEADER];
    std::vector<uint8_t> data(0xFFFF);
    int64_t at = 0;  // the byte the record begins at
    int64_t lastDts = 0;
    uint8_t firstType = 0;
    uint8_t type = 0;
    while (true)
    {
        const int got = readUpTo(file, fileName, head, sizeof(head));
        if (got == 0)
            break;
        if (memcmp(head, "IG", (std::min)(got, 2)) != 0)
            THROW(ERR_SOURCE, fileName << " is not an IG stream or is damaged: there is no IG record at byte " << at
                                       << ". Nothing was written.")
        if (got < static_cast<int>(sizeof(head)))
            THROW(ERR_SOURCE,
                  fileName << " is cut off: it ends inside the record at byte " << at << ". Nothing was written.")
        type = head[RECORD_HEADER];
        if (type == 0x16 || type == 0x17)
            THROW(ERR_SOURCE, fileName << " holds a PGS segment at byte " << at
                                       << ". PGS is read from a .sup file on an S_HDMV/PGS line. Nothing was written.")
        if (!igSegmentType(type))
            THROW(ERR_SOURCE, fileName << " holds a segment of the unknown type " << static_cast<int>(type)
                                       << " at byte " << at << ". Nothing was written.")
        const int64_t pts = recordTicks(head + 2);
        const int64_t dts = recordTicks(head + 6);
        if (dts > pts)
            THROW(ERR_SOURCE, fileName << ": the record at byte " << at
                                       << " has a decoding time after its presentation time (" << dts << ", " << pts
                                       << "). Nothing was written.")
        if (dts < lastDts)
            THROW(ERR_SOURCE, fileName << ": the decoding time of the record at byte " << at
                                       << " is before that of the record in front of it (" << dts << ", " << lastDts
                                       << "). Nothing was written.")
        const int size = loadBE16(head + RECORD_HEADER + 1);
        if (const int most = dts == pts ? MAX_DATA_ONE_TIME : MAX_DATA_TWO_TIMES; size > most)
            THROW(ERR_SOURCE, fileName << ": the segment at byte " << at << " is too long for one PES packet (" << size
                                       << " bytes, at most " << most << "). Nothing was written.")
        if (readUpTo(file, fileName, data.data(), size) < size)
            THROW(ERR_SOURCE,
                  fileName << " is cut off: it ends inside the record at byte " << at << ". Nothing was written.")
        if (at == 0)
        {
            firstType = type;
            times.firstDecode = ptsToInternalClock(dts);
        }
        times.lastPresent = (std::max)(times.lastPresent, ptsToInternalClock(pts));
        lastDts = dts;
        at += RECORD_HEADER + SEGMENT_HEADER + size;
    }
    if (at == 0)
        THROW(ERR_SOURCE, fileName << " is empty: it holds no IG record. Nothing was written.")
    if (firstType != COMPOSITION_SEGMENT)
        LTRACE(LT_WARN, 2, "Warning: " << fileName << " does not begin with a composition segment.");
    if (type != END_SEGMENT)
        LTRACE(LT_WARN, 2, "Warning: " << fileName << " does not end with an end segment.");
    return times;
}
