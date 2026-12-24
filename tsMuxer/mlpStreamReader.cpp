// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "mlpStreamReader.h"

#include <cmath>
#include <functional>

#include <fs/systemlog.h>

#include "ac3Codec.h"
#include "nalUnits.h"
#include "tsPacket.h"
#include "vodCoreException.h"
#include "vod_common.h"

void MLPStreamReader::fillDiscoveryData(StreamDiscoveryData& data)
{
    SimplePacketizerReader::fillDiscoveryData(data);  // sampleRate, channels
    data.bitrate = bitRate;
}

void MLPStreamReader::applyDiscoveryData(const StreamDiscoveryData& data)
{
    if (data.sampleRate > 0)
        sampleRate = data.sampleRate;
    if (data.channels > 0)
        channels = static_cast<uint8_t>(data.channels);
    if (data.bitrate > 0)
        bitRate = data.bitrate;
}

// ** THE TAGS THAT END THE TRACK ARE NOT TRUEHD. ** From a transport stream, an M2TS or a Matroska file the chain of
// tags behind the last access unit (ID3v1, APE) comes to the reader with the units, and a unit that the end of the
// data cuts off cannot be told from a whole one whose rest is tag bytes. A unit that reaches into a chain of tags at
// the end of the data given, or into one that begins in it and that the end of a read block cuts, waits for what comes
// next (decodeFrame), and where the data ends there, the chain is cut off the last block (cutEndTags): the track comes
// out as from the file of the codec alone, whose tags are cut off before it is read. Where there is no such chain,
// nothing waits: the units at the end of a block are sent at once (at the end of a file of a join, or in front of a
// pause of the track, the next block can come much later).
void MLPStreamReader::setBuffer(uint8_t* data, const uint32_t dataLen, const bool lastBlock)
{
    SimplePacketizerReader::setBuffer(data, dataLen, lastBlock);
    if (lastBlock)
        cutEndTags();
}

int MLPStreamReader::getHeaderLen() { return TRUEHD_SHORT_HEADER_SIZE; }

const std::string MLPStreamReader::getStreamInfo()
{
    std::ostringstream str;

    if (subType == TrueHdSubType::TrueHD)
        str << "TRUE-HD";
    else if (subType == TrueHdSubType::MLP)
        str << "MLP";
    else
        str << "UNKNOWN";

    if (substreamCount == 4)
        str << " + ATMOS";
    str << ". ";
    str << "Peak bitrate: " << bitRate / 1000 << "Kbps ";
    str << "Sample Rate: " << sampleRate / 1000 << "KHz ";
    str << "Channels: " << static_cast<int>(channels);
    return str.str();
}

// The size of the AC-3 or E-AC-3 frame whose header starts at buf (ATSC A/52, 5.4.1 and E.1.2), or 0 when none does
static int coreFrameSize(const uint8_t* buf)
{
    if (buf[0] != 0x0B || buf[1] != 0x77)
        return 0;
    const int bsid = buf[5] >> 3;
    if (bsid > 10 && bsid <= 16)
        return ((((buf[2] & 7) << 8) | buf[3]) + 1) * 2;  // E-AC-3: frmsiz, in 16-bit words less one
    if (bsid > 8)
        return 0;
    const int fscod = buf[4] >> 6;
    const int frmsizecod = buf[4] & 0x3F;
    if (fscod == 3 || frmsizecod > 37)
        return 0;
    static constexpr int KBPS[19] = {32,  40,  48,  56,  64,  80,  96,  112, 128, 160,
                                     192, 224, 256, 320, 384, 448, 512, 576, 640};
    const int kbps = KBPS[frmsizecod >> 1];
    if (fscod == 0)
        return kbps * 4;  // 48 kHz: 1536 samples
    if (fscod == 2)
        return kbps * 6;                               // 32 kHz
    return (kbps * 320 / 147 + (frmsizecod & 1)) * 2;  // 44.1 kHz, in 16-bit words, the odd codes one word longer
}

// The length of the AC-3 core frame or the access unit that begins at p, where its header is whole and good: a major
// sync, or the parity of a minor sync. 0 where none begins there (the walk over the units in beforeTagsGiven).
// -1 where the walk cannot tell a unit (TrueHdHeader::walkUnit).
int64_t MLPStreamReader::unitLength(const uint8_t* const p, const uint8_t* const end) const
{
    if (end - p < TRUEHD_FULL_HEADER_SIZE)
        return 0;
    const int core = coreFrameSize(p);
    if (core > 0)
        return core;
    return m_walkSync.walkUnit(p, end, substreamCount, true);
}

int MLPStreamReader::decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes)
{
    // Only a unit whole in front of a chain of tags at the end of the data given, or of one that the end of that data
    // cuts, is taken before the last block (see setBuffer); no more than a read block waits
    uint8_t* const tags = m_lastBlock || end - buff > DEFAULT_FILE_BLOCK_SIZE ? end : beforeTagsGiven(buff, end);
    if (tags < end)
    {
        const int rez = decodeUnit(buff, tags, skipBytes, skipBeforeBytes);
        if (rez > 0 && rez + skipBytes + skipBeforeBytes <= tags - buff)
            return rez;
        skipBytes = 0;
        skipBeforeBytes = 0;
        return NOT_ENOUGH_BUFFER;
    }
    return decodeUnit(buff, end, skipBytes, skipBeforeBytes);
}

int MLPStreamReader::decodeUnit(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes)
{
    skipBytes = 0;
    skipBeforeBytes = 0;
    // Below TRUEHD_FULL_HEADER_SIZE the codec cannot tell a broken access unit from one that is
    // merely cut off by the end of the read block, and answers false either way. Returning 0
    // here would make the caller resync to the next major sync and drop everything up to it,
    // so ask for more data instead and let the access unit be carried into the next block.
    if (end - buff < TRUEHD_FULL_HEADER_SIZE)
        return NOT_ENOUGH_BUFFER;
    // A Blu-ray TrueHD track carries an AC-3 core: an AC-3 frame before every few access units (#804). Read as plain
    // TrueHD (A_MLP), each core frame was taken for a broken access unit, the stream was searched for the next major
    // sync, and the access units on the way were lost: 84 % of a measured track, under "Mux successful". The core
    // frames are left out now, as drop-ac3-core leaves them out, and every access unit is kept. A frame counts as core
    // only when the stream goes on after it with an access unit or another core frame.
    int core = 0;
    for (int n; (n = coreFrameSize(buff + core)) > 0;)
    {
        core += n;
        if (end - (buff + core) < TRUEHD_FULL_HEADER_SIZE)
            return NOT_ENOUGH_BUFFER;
    }
    if (core > 0 && TrueHdHeader::checkUnit(buff + core, end))
    {
        if (!m_coreSaid)
            LTRACE(LT_INFO, 2,
                   getCodecInfo().displayName
                       << " stream (track " << m_streamIndex
                       << "): it holds an AC-3 core besides its TrueHD, as a Blu-ray TrueHD track does. A_MLP keeps "
                          "the TrueHD only, which is what drop-ac3-core gives on an A_AC3 line; A_AC3 keeps both.");
        m_coreSaid = true;
        skipBeforeBytes = core;
        return TrueHdHeader::unitLength(buff + core);
    }
    if (TrueHdHeader::checkUnit(buff, end))
        return TrueHdHeader::unitLength(buff);
    return 0;
}

int MLPStreamReader::getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors)
{
    // Ensure we have decoded at least one frame so codec parameters are valid
    uint8_t* frame = TrueHdHeader::findUnit(m_buffer, m_bufEnd);
    if (frame == nullptr)
        return 0;
    int skipBytes = 0;
    int skipBeforeBytes = 0;
    if (decodeFrame(frame, m_bufEnd, skipBytes, skipBeforeBytes) < 1)
        return 0;

    if (hdmvDescriptors)
    {
        // Blu-ray core specifications - HDMV TrueHD/MLP audio registration descriptor
        *dstBuff++ = static_cast<uint8_t>(TSDescriptorTag::REGISTRATION);  // descriptor tag
        *dstBuff++ = 8;                                                    // descriptor length
        *dstBuff++ = 'H';
        *dstBuff++ = 'D';
        *dstBuff++ = 'M';
        *dstBuff++ = 'V';
        *dstBuff++ = 0xff;                                             // stuffing_bits
        *dstBuff++ = static_cast<uint8_t>(StreamType::AUDIO_TRUE_HD);  // stream_coding_type
        const int audio_presentation_type = (channels > 2) ? 6 : (channels == 2) ? 3 : 1;
        // The codes of the clip information file: 48 kHz is 1, 96 kHz 4 and 192 kHz 5, and a rate a disc does not have,
        // such as 44.1 kHz, 0. Every rate but 96 and 192 kHz was declared 48 kHz here, so the two disagreed. TrueHD
        // given a 48 kHz AC-3 core with merge-ac3-file or merge-ac3-track is named by its core there (M2TSStreamInfo):
        // 14 at 96 kHz, 12 at 192 kHz, and 1 at any other rate. It said 4 or 5 here.
        const int sampling_frequency = getCoreFreq() == 48000 ? (sampleRate == 192000  ? 12
                                                                 : sampleRate == 96000 ? 14
                                                                                       : 1)
                                       : sampleRate == 192000 ? 5
                                       : sampleRate == 96000  ? 4
                                       : sampleRate == 48000  ? 1
                                                              : 0;
        *dstBuff++ = static_cast<uint8_t>(audio_presentation_type << 4 | sampling_frequency);
        *dstBuff++ = 0xff;  // stuffing_bits

        return 10;  // total descriptor length (2 header + 8 data)
    }

    // Non-HDMV: SMPTE-RA registered format identifier for MLP audio
    // https://smpte-ra.org/registered-mpeg-ts-ids
    *dstBuff++ = static_cast<uint8_t>(TSDescriptorTag::REGISTRATION);  // descriptor tag
    *dstBuff++ = 4;                                                    // descriptor length
    *dstBuff++ = 'm';
    *dstBuff++ = 'l';
    *dstBuff++ = 'p';
    *dstBuff++ = 'a';

    return 6;  // total descriptor length
}

// A TrueHD stream that does not begin with a major sync, as after a cut: its access units up to the first one cannot be
// decoded and are left out. The time of the stream was counted from the first access unit handed on, so all the audio
// after them moved forward by their length: 81 ms in a measured cut, 98 ms in a reported one (#600). Each access unit
// says its length, so the units before the major sync are counted here, from the start of the stream, and the time
// starts after them. Where they do not lead exactly to the major sync, nothing is counted, as before.
uint8_t* MLPStreamReader::findFrame(uint8_t* buff, uint8_t* end)
{
    uint8_t* frame = TrueHdHeader::findUnit(buff, end);
    if (m_started)
        return frame;
    if (frame == nullptr)
    {
        m_preSyncUnits = -1;  // the search goes on in the next block: the units there are not counted
        return frame;
    }
    if (m_preSyncUnits < 0)
        return frame;
    // A Blu-ray TrueHD track carries its AC-3 core frames between its access units. Read as an access unit, a core
    // frame's sync word gave a length that led anywhere but the major sync, nothing was counted, and the audio of such
    // a cut played early again: 50 ms in a measured one. Where an AC-3 sync word stands, both readings are tried, and
    // the one that leads exactly to the major sync is taken; a core frame is not counted as an access unit.
    const std::function<int(const uint8_t*, int)> walk = [&](const uint8_t* p, const int depth) -> int
    {
        int units = 0;
        while (p < frame && frame - p >= 4)
        {
            if (const int core = AC3Codec::frameSizeAt(p, frame); core > 0 && p + core <= frame && depth < 16)
            {
                const int rest = walk(p + core, depth + 1);
                if (rest >= 0)
                    return units + rest;
            }
            const int len = TrueHdHeader::unitLength(p);
            if (len < 4)
                return -1;
            p += len;
            ++units;
        }
        return p == frame ? units : -1;
    };
    // A major sync whose unit runs past the data read is searched for again from that unit on, when more is read: the
    // units in front of it were counted already, and the walk from it finds none
    const int units = walk(buff, 0);
    if (units != 0 || m_preSyncUnits <= 0)
        m_preSyncUnits = units;
    return frame;
}

// ** THE COUNT OF SAMPLES FOLLOWS THE RATE. ** The units are timed by a count of samples (m_totalTHDSamples), turned
// into time at the rate of the last major sync read (sampleRate). A later file of a join at another rate changed
// that rate, and the samples counted at the first rate were then read at the new one: a later file at 48 kHz behind
// 96 kHz came as late again as the file before it was long (three times as late behind 192 kHz), one at 96 kHz
// behind 48 kHz came early, over the sound before it. The count is turned to the new rate where it changes, so the
// time it stands for stays the same.
void MLPStreamReader::countAtRate()
{
    if (sampleRate <= 0)
        return;
    if (m_countRate > 0 && m_countRate != sampleRate)
        m_totalTHDSamples = llround(static_cast<double>(m_totalTHDSamples) * sampleRate / m_countRate);
    m_countRate = sampleRate;
}

// The unit read begins behind a joint: it comes where the demuxer placed it. Returns the samples left out in front of
// it. otherBytes: those counted as read that are not of the TrueHD track.
int64_t MLPStreamReader::placeUnit(const MediaPacket& avPacket, const int64_t otherBytes)
{
    const int64_t before = m_totalTHDSamples;
    const int64_t at = m_readBytes - otherBytes - (m_bufEnd - avPacket.payload);
    for (; !m_unitPlaces.empty() && at >= m_unitPlaces.front().atByte; m_unitPlaces.pop_front())
        if (sampleRate > 0)
            m_totalTHDSamples = llround(static_cast<double>(m_unitPlaces.front().toNs) * sampleRate / 1e9);
    return m_totalTHDSamples - before;
}

int MLPStreamReader::readPacket(MediaPacket& avPacket)
{
    while (true)
    {
        const int rez = SimplePacketizerReader::readPacket(avPacket);
        countAtRate();
        if (rez != 0)
            return rez;

        if (!m_started)
        {
            m_started = true;
            if (m_preSyncUnits > 0 && samplesPerUnit > 0)
            {
                m_totalTHDSamples = static_cast<int64_t>(m_preSyncUnits) * samplesPerUnit;
                if (sampleRate)
                    LTRACE(LT_INFO, 2,
                           getCodecInfo().displayName
                               << " stream (track " << m_streamIndex << "): it begins with " << m_preSyncUnits
                               << " access units before its first major sync, which cannot be decoded and are left "
                                  "out; the audio after them keeps its time ("
                               << m_totalTHDSamples * 1000 / sampleRate << " ms from the start of the track).");
            }
        }
        // A major sync that is no access unit is stepped over with a packet of no data, which is no unit to count
        if (avPacket.payloadSize == 0)
            return 0;
        // A gap the source asks for (addTimeGap) begins at the unit that comes at its time, within half a unit
        while (sampleRate && !m_thdGaps.empty() &&
               (static_cast<double>(m_totalTHDSamples) + samplesPerUnit / 2.0) * 1e9 / sampleRate >=
                   static_cast<double>(m_thdGaps.front().first))
        {
            m_totalTHDSamples += llround(static_cast<double>(m_thdGaps.front().second) * sampleRate / 1e9);
            m_thdGaps.erase(m_thdGaps.begin());
        }
        placeUnit(avPacket);
        // thg packet
        // sampleRate stays 0 until a major sync decodes; a stream that never produces one
        // must not divide by it.
        if (sampleRate)
            avPacket.decodeTime = avPacket.presentTime = samplesToInternal(m_totalTHDSamples, sampleRate);
        if (sampleRate && !m_firstUnitKnown)
        {
            m_firstUnitKnown = true;
            m_firstUnitNs = llround(static_cast<double>(m_totalTHDSamples) * 1e9 / sampleRate);
        }

        m_totalTHDSamples += samplesPerUnit;
        return 0;
    }
}

int MLPStreamReader::flushPacket(MediaPacket& avPacket)
{
    // Core frames with nothing after them at the end of the stream: decodeFrame asks for the access unit that would
    // follow, and what was held was written out as a last TrueHD unit. They are left out as the others are (a core
    // frame as the last unit was kept in the A_MLP output). So is a core frame the end of the source cut: it was
    // written out as a last TrueHD unit of a few hundred bytes that a decoder stops on. It is said, as a cut frame of
    // any other kind is.
    if (m_tmpBufferLen > 0)
    {
        int core = 0;
        int last = 0;  // where the last core frame begins
        for (int n; m_tmpBufferLen - core >= 6 && (n = coreFrameSize(m_tmpBuffer.data() + core)) > 0;)
        {
            last = core;
            core += n;
        }
        if (core > m_tmpBufferLen)
        {
            m_processedBytes += last;
            leaveOutCutFrame(m_tmpBufferLen - last);
            m_tmpBufferLen = 0;
        }
        else if (core == m_tmpBufferLen)
        {
            m_processedBytes += m_tmpBufferLen;
            m_tmpBufferLen = 0;
        }
    }
    const int rez = SimplePacketizerReader::flushPacket(avPacket);
    countAtRate();
    if (rez > 0)
    {
        if (!(avPacket.packetFlags & MediaPacket::PRIORITY_DATA) && sampleRate)
            avPacket.presentTime = avPacket.decodeTime =
                samplesToInternal(m_totalTHDSamples, sampleRate);  // replace time to a next HD packet
    }
    return rez;
}
