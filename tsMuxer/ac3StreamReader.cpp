// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "ac3StreamReader.h"

#include <fs/systemlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <sstream>

#include "avCodecs.h"
#include "bitStream.h"
#include "vod_common.h"

void AC3StreamReader::fillDiscoveryData(StreamDiscoveryData& data)
{
    SimplePacketizerReader::fillDiscoveryData(data);  // sampleRate, channels
    data.bitrate = m_bit_rate;
    data.isTrueHD = m_true_hd_mode;
    data.ac3LeadBytes = m_probeLead;
}

// The probe keeps the bytes from the first sync word of what it read, for the reader that muxes (getTSDescriptor).
CheckStreamRez AC3StreamReader::checkStream(uint8_t* buffer, const int len, const ContainerType containerType,
                                            const int containerDataType, const int containerStreamIndex)
{
    CheckStreamRez rez =
        SimplePacketizerReader::checkStream(buffer, len, containerType, containerDataType, containerStreamIndex);
    m_probeLead.clear();
    if (rez.codecInfo.codecID && buffer != nullptr && len > 0)
    {
        constexpr int64_t LEAD_BYTES = 65536;
        const uint8_t* first = AC3Codec::findFrame(buffer, buffer + len);
        // ** FROM A FRAME A STREAM CAN START ON. ** Other data in front of the track can hold the sync word, and a
        // lead from the first one held none of the track's frames: the descriptor was built from a false header.
        // The first frame of the chain the probe accepted is not the answer either: behind a damaged frame that
        // chain begins at the next sync word, which can be the dependent E-AC-3 frame of a Dolby Digital Plus pair or
        // a sync word inside the lossless units of a TrueHD track, and a TrueHD track is found only from its start.
        // So the lead starts at the first whole frame of the data with a right CRC that is an AC-3 frame or an
        // E-AC-3 frame of substream 0 that is not a dependent one: the sync words of other data in front are
        // passed over, and the start of the stream is kept. Where there is no such frame, it starts at the first
        // frame of the accepted chain, or else at the first sync word.
        const uint8_t* leadFrom = nullptr;
        const uint8_t* const dataEnd = buffer + len;
        for (uint8_t* p = first != nullptr ? buffer + (first - buffer) : nullptr; p != nullptr && p < dataEnd;
             p = AC3Codec::findFrame(p + 1, dataEnd))
        {
            const int size = frameSizeAt(p, dataEnd);
            if (size < AC3_HEADER_LEN || size > dataEnd - p || !crcMatches(p + 2, size - 4))
                continue;
            if ((p[5] >> 3) <= 10 || ((p[2] >> 6) != 1 && ((p[2] >> 3) & 7) == 0))
            {
                leadFrom = p;
                break;
            }
        }
        if (leadFrom == nullptr)
            leadFrom = m_acceptedChainStart != nullptr ? m_acceptedChainStart : first;
        if (leadFrom != nullptr)
            m_probeLead.assign(leadFrom,
                               leadFrom + (std::min)(LEAD_BYTES, static_cast<int64_t>(buffer + len - leadFrom)));
        // ** THE LISTING PROBES ATMOS AS THE "DECODING" LINE DOES. ** The detection decodes the first frame twice, so
        // the frames it had looked at were not those the "Decoding" line of the mux looks at, and a stream whose
        // marker came and went near the start was named Atmos in one and E-AC-3 in the other. Both probe the frames
        // from the first one now (AC3Codec::atmosAhead). Data that holds fewer frames keeps what the detection found.
        if (first != nullptr && !m_true_hd_mode)
        {
            const bool isAtmos = m_isAtmos;
            const uint8_t jocObjects = m_jocObjects;
            if (atmosAhead(first, buffer + len))
                rez.streamDescr = getStreamInfo();
            m_isAtmos = isAtmos;
            m_jocObjects = jocObjects;
        }
    }
    return rez;
}

void AC3StreamReader::applyDiscoveryData(const StreamDiscoveryData& data)
{
    if (data.sampleRate > 0)
        m_sample_rate = data.sampleRate;
    if (data.channels > 0)
        m_channels = static_cast<uint8_t>(data.channels);
    if (data.bitrate > 0)
        m_bit_rate = data.bitrate;
    if (!data.ac3LeadBytes.empty())
        m_probeLead = data.ac3LeadBytes;
    // A TrueHD track is an AC-3 core with a lossless substream behind it, and the reader only ever
    // finds that out while PROBING, because the detection at ac3Codec.cpp is gated on test mode.
    // The instance that does the muxing is a different one, and it re-ran that probe only on the
    // Blu-ray path, inside getTSDescriptor. On every other output it stayed in plain AC-3 mode:
    // each lossless frame failed to parse, was reported as a bad frame and resynced past, so the
    // result was the 448 kbps core alone, labelled AC-3, with no warning and a successful mux.
    // Carrying the flag here is what the Dolby Vision flags already do for the same reason.
    //
    // What is carried is a REQUEST TO LOOK, not the answer. Setting m_true_hd_mode directly gives a
    // reader that believes it is TrueHD while its MLP sub-codec is still empty: the stream then
    // reports "AC3 core + UNKNOWN" at 0 KHz, and the frame timing divides by a sample rate of zero.
    // The flag only says the probe found a lossless substream, so this reader should go and find it
    // too. Only ever turned ON, so a reader that has already worked it out is left alone.
    if (data.isTrueHD && !m_true_hd_mode)
        m_needTrueHDProbe = true;
}

// Establish TrueHD mode on THIS reader, the same way the Blu-ray path does inside getTSDescriptor.
//
// TrueHD detection at ac3Codec.cpp is gated on test mode, which is only ever on while probing, so a
// reader that never probes stays in plain AC-3 mode forever. Deliberately kept to tracks the
// discovery phase already identified as TrueHD, so no plain AC-3 track on any path is touched.
void AC3StreamReader::probeTrueHD()
{
    if (m_true_hd_mode || m_buffer == nullptr || m_buffer >= m_bufEnd)
        return;

    AC3Codec::setTestMode(true);
    decodeLeadingFrames(findFrame(m_buffer, m_bufEnd), m_bufEnd);
    findTrueHDMajorSync();
    // ** THE LEAD AS WELL. ** Where the first data read holds no frame, as a TrueHD track behind 2 MB of zeros, TrueHD
    // was not found here: on an output that never asks for a descriptor (Matroska) every lossless unit was a bad frame
    // and the job failed. The first frames the probe read are decoded then, as getTSDescriptor does.
    if (!m_true_hd_mode && !m_probeLead.empty())
    {
        std::vector<uint8_t> lead = m_probeLead;
        uint8_t* const leadEnd = lead.data() + lead.size();
        AC3Codec::setTestMode(true);
        decodeLeadingFrames(AC3Codec::findFrame(lead.data(), leadEnd), leadEnd);
    }

    if (m_true_hd_mode && !m_downconvertToAC3)
        LTRACE(
            LT_INFO, 2,
            "TrueHD track (track " << m_streamIndex << "): the lossless substream is carried through to the output.");
}

// The first two frames of what has been read, up to end, are decoded in test mode, from frame on, for what the stream
// is. Test mode is on when this is called and off when it returns. True when a frame was decoded whole.
//
// ** A SYNC WORD THAT IS NOT A FRAME IS STEPPED OVER. ** A track that starts inside its stream, as a file cut from a
// clip, can open on the lossless units of a TrueHD track, and their bytes hold 0B 77 now and then. The search for the
// first frame landed on such a sync word, the frame did not decode and the loop gave up at once: no AC-3 frame was
// decoded at all, so the descriptor was built from the false header, as E-AC-3 with whatever "bsid" was there, and
// TrueHD was not found. Until a frame has decoded, the search goes on behind a sync word that does not decode, up to
// the end of what has been read. A frame that decodes but is stepped over (skipBytes, the E-AC-3 part with
// down-to-ac3) counts as decoded.
// ** A DAMAGED FRAME AMONG THE FIRST ONES IS STEPPED OVER. ** After a frame has decoded, a frame that did not ended the
// loop, so that the fields of a real frame were not overwritten by a false one. But the header of a frame is read
// before its check sum is looked at, so the failed frame had already put its kind (bsid), rate and size code in place
// of those of the frame before, and the frames behind it were not read: in a Dolby Digital Plus track, an AC-3 core
// with an E-AC-3 frame of two more channels beside it, a damaged core among the first frames gave the AC-3 stream type
// and descriptor in a TS, and a damaged E-AC-3 frame the descriptor of the core alone (5.1 for 7.1). The codec now gets
// back what it held before such a frame, and the search goes on to the next frame, as an undamaged copy of the track is
// read; the rate of the period the damaged frame was in is left out.
// ** THE RATE OF A WHOLE PERIOD, AND A FALSE SIZE AT THE END OF THE DATA. ** Where a period holds two E-AC-3 frames or
// more beside its core, the frames of the period behind a damaged one still made a sum of a part of it, and the
// "Decoding" line gave the core with one E-AC-3 frame where the undamaged track gave the core with both (1472 for
// 2496 kbps). Where a frame was stepped over, the rate is now that of the first whole period in the data behind the
// frames read (wholePeriodRate), and where there is none, that of the frames read behind the damaged one, as before.
// A damaged header that claims more than the data read holds, as a core whose bsid says E-AC-3, looked like a frame
// cut by the end of the data: the loop ended and the false fields of the header stayed. Such a frame is now cut only
// where no whole frame with a right CRC starts inside the span it claims (goodFrameInside); else it is damaged and
// stepped over as above. A frame cut by the end of the data still ends the loop (m_leadingCut).
bool AC3StreamReader::decodeLeadingFrames(uint8_t* frame, uint8_t* end)
{
    bool decoded = false;
    bool stepped = false;  // a damaged frame behind a decoded one was stepped over
    m_leadingCut = false;
    for (int i = 0; i < 2 && frame != nullptr && frame < end;)
    {
        int skipBytes = 0;
        int skipBeforeBytes = 0;
        std::optional<AC3Codec> before;  // what the codec held before the frame, behind a decoded one
        if (decoded)
            before.emplace(*this);
        const int len = decodeFrame(frame, end, skipBytes, skipBeforeBytes);
        if (len < 1)
        {
            m_leadingCut = decoded && len == NOT_ENOUGH_BUFFER && !goodFrameInside(frame, end);
            if (m_leadingCut || skipBytes > 0)
                break;
            if (decoded)
            {
                static_cast<AC3Codec&>(*this) = *before;
                m_periodRateSum = 0;  // the period of the damaged frame is not whole: not counted
                stepped = true;
            }
            frame = findFrame(frame + 1, end);
            continue;
        }
        decoded = true;
        frame += len + skipBytes;
        if (getFrameDuration() > 0)
            i++;
    }
    if (stepped && frame != nullptr)
    {
        const uint32_t rate = wholePeriodRate(frame, end);
        if (rate > 0)
            m_periodRate = m_periodRateSum = rate;
    }
    m_state = AC3State::stateDecodeAC3;
    AC3Codec::setTestMode(false);
    return decoded;
}

// A whole frame with a right CRC that starts inside the span the header at frame claims, which runs past the data:
// the header is false, as the frame is not cut by the end of the data but damaged.
bool AC3StreamReader::goodFrameInside(uint8_t* frame, uint8_t* end)
{
    const int claimed = frameSizeAt(frame, end);
    if (claimed < AC3_HEADER_LEN)
        return false;
    const uint8_t* const claimedEnd = frame + claimed;
    for (uint8_t* p = findFrame(frame + 1, end); p != nullptr && p < claimedEnd && p < end; p = findFrame(p + 1, end))
    {
        const int size = frameSizeAt(p, end);
        if (size >= AC3_HEADER_LEN && size <= end - p && crcMatches(p + 2, size - 4))
            return true;
    }
    return false;
}

// TrueHD with its AC-3 core: the length of the AC-3 frame or the TrueHD unit that begins at p, where its header is
// whole and good, as MLPStreamReader::unitLength reads it; 0 where none begins there, and for AC-3 alone; -1 where
// the walk cannot tell a unit (TrueHdHeader::walkUnit)
int64_t AC3StreamReader::unitLength(const uint8_t* const p, const uint8_t* const end) const
{
    if (!m_true_hd_mode || end - p < TRUEHD_FULL_HEADER_SIZE)
        return 0;
    if (p[0] == 0x0B && p[1] == 0x77)
        return frameSizeAt(p, end);
    return m_walkSync.walkUnit(p, end, mlp.substreamCount, false);
}

// ** A FALSE SIZE AT THE END OF THE TRACK. ** A header that claims more bytes than the data holds gives
// NOT_ENOUGH_BUFFER before its check sum is looked at. In the last block no more data comes, so the rest of the
// track from that header on was taken for a frame cut by the end of the data and left out, the whole frames behind
// the header too, and a short track was refused for holding too few frames. Where a whole frame with a right CRC
// starts inside the span such a header claims (goodFrameInside), the header is false and its frame damaged: 0 is
// given, so the reader steps over it as over any bad frame and reads on from the next frame. Where there is no such
// frame, the frame is still taken as cut by the end of the data. Not in test mode, and not for TrueHD. Only a claim
// that runs past the data counts: a frame the data holds whole that waits for the bytes behind it, as a damaged
// last frame does, goes to the end of the data as before, and no frame is looked for inside it.
int AC3StreamReader::decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes)
{
    skipBeforeBytes = 0;
    if (end == m_bufEnd)
    {
        uint8_t* const front = beforeEndTags(buff, end);
        if (front > buff)
            end = front;
        // ** TRUEHD WITH ITS AC-3 CORE WAITS AT A CHAIN OF TAGS AS TRUEHD ALONE DOES. ** A TrueHD unit says its length
        // in its first two bytes and nothing else is checked, so the bytes of a tag can pass for units. Before the
        // last block the data is read as ending where a chain of tags at its end begins, or one its end cuts
        // (beforeTagsGiven), so the bytes behind that place wait, as at the end of a read block, and the chain is cut
        // off the last block (readPacket). Not with down-to-ac3, which leaves the TrueHD out.
        if (m_true_hd_mode && !m_downconvertToAC3 && !m_lastBlock && end - buff <= DEFAULT_FILE_BLOCK_SIZE)
            end = beforeTagsGiven(buff, end);
    }
    int len = AC3Codec::decodeFrame(buff, end, skipBytes);
    if (len == NOT_ENOUGH_BUFFER && m_lastBlock && !getTestMode() && !m_true_hd_mode &&
        frameSizeAt(buff, end) > end - buff && goodFrameInside(buff, end))
        len = 0;
    if (m_frameDamaged)
        noteDamagedFrame(m_readBytes - (m_bufEnd - buff));
    return len;
}

// The E-AC-3 rate of the first whole period in the data from "from": the frames from a period start (an AC-3 frame
// or an independent E-AC-3 frame of substream 0) up to the next one, each whole with a right CRC. 0 where there is
// no such period, or no E-AC-3 frame in it.
uint32_t AC3StreamReader::wholePeriodRate(uint8_t* from, uint8_t* end)
{
    const auto good = [end](const uint8_t* p)
    {
        const int size = frameSizeAt(p, end);
        return size >= AC3_HEADER_LEN && size <= end - p && crcMatches(p + 2, size - 4) ? size : 0;
    };
    const auto startsPeriod = [](const uint8_t* p)
    { return (p[5] >> 3) <= 10 || ((p[2] >> 6) != 1 && ((p[2] >> 3) & 7) == 0); };
    uint8_t* start = findFrame(from, end);
    while (start != nullptr && !(good(start) && startsPeriod(start))) start = findFrame(start + 1, end);
    if (start == nullptr)
        return 0;
    uint32_t sum = (start[5] >> 3) > 10 ? periodRateAhead(start, start + good(start)) : 0;
    for (const uint8_t* p = start + good(start);;)
    {
        const int size = end - p >= 6 && p[0] == 0x0B && p[1] == 0x77 ? good(p) : 0;
        if (size == 0)
            return 0;  // the data ends, or a frame of the period is damaged
        if (startsPeriod(p))
            return sum;
        sum += periodRateAhead(p, p + size);
        p += size;
    }
}

// A track that does not begin where its stream begins, as a part cut from a clip of a playlist or a cut file, need not
// have the lossless frame that says what the stream is (the one with a major sync) right behind its first core frames:
// it comes once in 128 frames. It is looked for in what has been read.
void AC3StreamReader::findTrueHDMajorSync()
{
    for (uint8_t* p = m_buffer + 4; !m_true_hd_mode && p + 4 <= m_bufEnd; ++p)
        if (p[0] == 0xF8 && p[1] == 0x72 && p[2] == 0x6F && p[3] == 0xBA)
            m_true_hd_mode = mlp.checkUnit(p - 4, m_bufEnd);
}

void AC3StreamReader::noteDamagedFrame(const int64_t at)
{
    if (at <= m_lastDamagedAt)
        return;
    m_lastDamagedAt = at;
    m_damagedKept++;
    const std::string when =
        floatToTime(static_cast<double>(static_cast<int64_t>(m_curPts * m_stretch) + m_timeOffset - PTS_CONST_OFFSET) /
                        INTERNAL_PTS_FREQ,
                    ',');
    if (m_damagedKept == 1)
        LTRACE(LT_WARN, 2,
               "Warning: " << getCodecInfo().displayName << " stream (track " << m_streamIndex << "): the frame at "
                           << when
                           << " is damaged (its check sum is wrong). It is kept in its place, so the sound after it "
                              "stays in step with the picture; a player mutes or hides such a frame. Each further one "
                              "is noted in the log.");
    else
        LTRACE(LT_INFO, 2,
               getCodecInfo().displayName << " stream (track " << m_streamIndex << "): damaged frame kept at " << when
                                          << ".");
}

bool AC3StreamReader::isPriorityData(MediaPacket* packet)
{
    return (packet->payloadSize >= 2 && packet->payload[0] == 0x0B && packet->payload[1] == 0x77 && m_strmtyp != 1);
}

bool AC3StreamReader::isSecondary() { return m_secondary; };

void AC3StreamReader::writePESExtension(PESPacket* pesPacket, const MediaPacket& avPacket)
{
    if (m_useNewStyleAudioPES)
    {
        pesPacket->flagsLo |= 1;  // enable PES extension for AC3 stream
        uint8_t* data = reinterpret_cast<uint8_t*>(pesPacket) + pesPacket->getHeaderLength();
        *data++ = 0x01;
        *data++ = 0x81;
        if (!m_true_hd_mode || m_downconvertToAC3)
        {
            if (m_bsid > 10)
                *data = 0x72;  // E-AC3 subtype
            else
                *data = 0x71;  // AC3 subtype
        }
        else
        {
            if (avPacket.packetFlags & MediaPacket::IS_CORE_PACKET)
                *data = 0x76;  // AC3 at TRUE-HD
            else
                *data = 0x72;  // TRUE-HD data
        }
        pesPacket->m_pesHeaderLen += 3;
    }
}

int AC3StreamReader::getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors)
{
    AC3Codec::setTestMode(true);
    uint8_t* const dataEnd = beforeEndTags(m_buffer, m_bufEnd);
    uint8_t* frame = findFrame(m_buffer, dataEnd);
    // Test mode is left by decodeLeadingFrames only. Where the first data read holds no frame, as after a long run of
    // other bytes at the start of a file, it stayed on for the whole mux, and with it the probe's ways: the warning
    // that the layout or rate of the stream changes was not given, nor the others test mode keeps quiet.
    bool whole = frame != nullptr && decodeLeadingFrames(frame, dataEnd);
    // ** A FIRST BLOCK WITHOUT A WHOLE FRAME. ** The descriptor and the stream type are decided on the first block
    // read, before the mux reads on. Where that block holds no whole frame, as an AC-3 track behind 2 MB of zeros, they
    // were decided from a header cut by the end of the block, or from none: AC-3 got the E-AC-3 descriptor (1+1, bsid 0
    // or the bsid of the cut header) or no descriptor, and E-AC-3 the AC-3 stream type. They are now decided from the
    // first frames the probe read; the reader keeps them only until it starts reading.
    // A block that ends inside the frame behind the first one, as the E-AC-3 part of a Dolby Digital Plus pair, gave
    // the descriptor of the core alone (5.1 for 7.1, the core's rate on the mux line): the lead is decoded then too.
    if ((!whole || m_leadingCut) && !m_probeLead.empty())
    {
        std::vector<uint8_t> lead = m_probeLead;  // decoded in a copy, as the frames of the stream are not kept
        uint8_t* const leadEnd = lead.data() + lead.size();
        AC3Codec::setTestMode(true);
        whole = decodeLeadingFrames(AC3Codec::findFrame(lead.data(), leadEnd), leadEnd);
    }
    if (frame == nullptr && !whole)
    {
        AC3Codec::setTestMode(false);
        return 0;
    }
    // The stream type is chosen from isTrueHD() as soon as this returns, and the payload path finds TrueHD only later.
    // A TrueHD track that starts inside its stream need not have a major sync where the decoding above looks for one,
    // behind its first core frames, and it was declared AC-3 with the lossless units in it. The discovery phase has
    // seen TrueHD then, and the payload path's search is made here as well. Only for such a track, so no plain AC-3
    // track is touched.
    if (m_needTrueHDProbe)
        findTrueHDMajorSync();

    // A Blu-ray player has to decode AC-3 but not E-AC-3. That is why Dolby Digital Plus on a disc is
    // an AC-3 core with the E-AC-3 part beside it: a player without an E-AC-3 decoder plays the core.
    // A stream that is E-AC-3 from its first frame has no core to fall back on. Secondary audio is E-AC-3 without a
    // core by design, so it is left alone. Said once, because the descriptor is built more than once. A demux asks
    // for the disc form of the descriptor too, but makes no disc, so it is not said there.
    if (blurayMode && !m_demuxMode && !m_eac3NoCoreReported && !isTrueHD() && !isSecondary() && isEAC3() && !isAC3())
    {
        m_eac3NoCoreReported = true;
        LTRACE(LT_ERROR, 2,
               "Warning! The E-AC-3 track " << m_streamIndex
                                            << " has no AC-3 core. A Blu-ray player has to decode AC-3 but not "
                                               "E-AC-3, so a player without an E-AC-3 decoder plays no sound from "
                                               "this track.");
    }
    BitStreamWriter bitWriter{};

    // ** E-AC-3 WITH AN AC-3 CORE UNDER STREAM TYPE 0x87 IS DESCRIBED AS E-AC-3. ** Dolby Digital Plus as a disc
    // carries it, an AC-3 frame with the E-AC-3 part beside it, gets stream type 0x87 in a TS that is neither a disc
    // nor M2TS (TSMuxer::intAddStream), and ATSC A/52 Annex G 3.5 asks for the E-AC-3 audio descriptor with that stream
    // type. It was given the AC-3 descriptor of its core. Its independent substream 0 is the core, whose bsid the
    // descriptor carries. A disc and an M2TS, where the stream type is 0x84, keep the AC-3 descriptor.
    const bool eac3Type = m_atscEac3Type && isEAC3() && !isTrueHD() && !m_downconvertToAC3;
    if (isAC3() && !eac3Type)
    {
        // ATSC A/52 Annex A Table A3.1 AC-3 Registration Descriptor
        *dstBuff++ = static_cast<uint8_t>(TSDescriptorTag::REGISTRATION);  // descriptor tag
        *dstBuff++ = 4;                                                    // decriptor length
        *dstBuff++ = 'A';
        *dstBuff++ = 'C';
        *dstBuff++ = '-';
        *dstBuff++ = '3';

        // ATSC A/52 Annex A Table A4.1 AC-3 Audio Descriptor Syntax
        *dstBuff++ = static_cast<uint8_t>(TSDescriptorTag::AC3);  // AC-3_audio_stream_descriptor
        *dstBuff++ = 4;                                           // descriptor len

        bitWriter.setBuffer(dstBuff, dstBuff + 4);

        bitWriter.putBits(3, m_fscod);     // bitrate code
        bitWriter.putBits(5, m_bsidBase);  // 6 = AC3

        bitWriter.putBits(6, m_frmsizecod >> 1);  // MSB == 0. bit rate is exact
        bitWriter.putBits(2, m_dsurmod);

        bitWriter.putBits(3, m_bsmod);
        bitWriter.putBits(4, m_acmod);  // when MSB == 0 then high (4-th) bit always 0
        bitWriter.putBit(0);            // full_svc

        bitWriter.putBits(8, 0);  // langcod
        bitWriter.flushBits();

        return 12;
    }

    // Not AC3 => EAC3
    // ATSC A/52 Annex G 2.EAC3 Registration Descriptor
    *dstBuff++ = static_cast<int>(TSDescriptorTag::REGISTRATION);  // descriptor tag
    *dstBuff++ = 4;                                                // descriptor length
    *dstBuff++ = 'E';
    *dstBuff++ = 'A';
    *dstBuff++ = 'C';
    *dstBuff++ = '3';

    // ATSC A/52 Annex G Table G.1
    *dstBuff++ = static_cast<int>(TSDescriptorTag::EAC3);  // EAC3_audio_stream_descriptor
    *dstBuff++ = 4;                                        // descriptor len

    bitWriter.setBuffer(dstBuff, dstBuff + 4);

    bitWriter.putBits(4, 12);  // reserved = 1, bsid_flag = 1, mainid_flag = 0, asvc_flag = 0
    bitWriter.putBits(1, m_mixinfoexists);
    bitWriter.putBits(3, 0);  // independant substreams not supported

    bitWriter.putBits(5, 24);  // reserved = 1, full_service_flag = 1, audio_service_type = 0 (Complete Main)
    // ATSC A/52 Annex G Table G.3: acmod 0 is 1+1 (001), acmod 1 mono (000); 011 only for Dolby Surround encoded
    // stereo (dsurmod '10'), any other dsurmod 010.
    int number_of_channels = (m_acmod == 0 ? 1 : (m_acmod == 1 ? 0 : (m_acmod == 2 ? (m_dsurmod == 2 ? 3 : 2) : 4)));
    if (m_extChannelsExists)
        number_of_channels = 5;
    bitWriter.putBits(3, number_of_channels);

    bitWriter.putBits(3, 1);  // language_flag = 0, language_flag2 = 0, reserved = 1
    bitWriter.putBits(5, isAC3() ? m_bsidBase : m_bsid);

    bitWriter.putBits(8, 0x80);  // additional_info_byte
    bitWriter.flushBits();

    return 12;
}

int AC3StreamReader::readPacket(MediaPacket& avPacket)
{
    // once there is data to look at: the first blocks of a track can be kept back until its form is told (setBuffer)
    if (m_needTrueHDProbe && m_buffer != nullptr && m_buffer < m_bufEnd)
    {
        m_needTrueHDProbe = false;
        probeTrueHD();
    }
    // for the descriptor before the first frame (getTSDescriptor) and probeTrueHD only
    if (!m_probeLead.empty() && !m_needTrueHDProbe)
        std::vector<uint8_t>().swap(m_probeLead);
    if (!m_pendingJumps.empty())
        takePendingJumps();
    // The chain of tags that ends TrueHD with its AC-3 core is cut off the last block, as for TrueHD alone
    // (MLPStreamReader::setBuffer, decodeFrame): here, before the block is read, as TrueHD is known only once the
    // reader looked (probeTrueHD), and a short track comes in one block, the last.
    if (m_cutTagsPending)
    {
        m_cutTagsPending = false;
        if (m_true_hd_mode && !m_downconvertToAC3)
            cutEndTags();
    }
    if (m_true_hd_mode && !m_downconvertToAC3)
        return readPacketTHD(avPacket);
    // the gaps by time of a packed track are placed by its samples (BurstUnpacker::keepGaps)
    if (m_packed.state() == BurstUnpacker::State::yes)
        m_packed.keepGaps(m_timeGaps);
    const int64_t gapsBefore = BurstUnpacker::sumGaps(m_timeGaps);
    int rez;
    {
        const BurstUnpacker::Depth depth(m_readDepth);
        rez = SimplePacketizerReader::readPacket(avPacket);
    }
    if (rez == 0 && m_true_hd_mode && !m_leadApplied)
    {
        // down-to-ac3: the first core frame was timed at the start of the track, and the frames after it follow it
        const int64_t before = static_cast<int64_t>(m_curPts * m_stretch);
        applyLeadUnits();
        const int64_t moved = static_cast<int64_t>(m_curPts * m_stretch) - before;
        avPacket.presentTime += moved;
        avPacket.decodeTime += moved;
    }
    // ** THE READER SAYS HOW FAR ITS SAMPLES HAVE GOT. ** Frames taken out of bursts come at the time of the samples
    // their burst begins at (BurstUnpacker). The mux lets the frame behind a passage without bursts wait for the other
    // streams, and while no frame comes, the packet without data carries the time the samples read stand for, so that
    // the mux does not read on for this track alone. Once for a packet: where the base reader leaves a frame out, it
    // reads the next one through this function again. And in front of stampDependentFrame: a gap taken here is in
    // the time the frames of one access unit share.
    if (m_packed.state() == BurstUnpacker::State::yes && m_readDepth == 0)
        m_packed.afterRead(rez, avPacket, m_readBytes - (m_bufEnd - m_curPos),
                           {m_curPts, m_markGap, m_stretch, m_timeOffset}, m_streamIndex, m_testMode,
                           gapsBefore - BurstUnpacker::sumGaps(m_timeGaps));
    if (rez == 0)
        stampDependentFrame(avPacket);
    return rez;
}

// ** A TRUEHD TRACK THAT STARTS INSIDE ITS STREAM KEEPS ITS TIME. ** A file cut from a clip begins with the access
// units of the TrueHD in front of its first AC-3 core frame, and they are left out with the search for that frame: the
// TrueHD is read from a core frame on. The track was timed from its first PES, which is one of those units, so all of
// it, core and TrueHD, came the length of the units early: 21 to 33 ms in measured cuts. Each unit says its length, so
// the units in front of the first core frame are counted from the start of the track, and its time starts after them.
// Where they do not lead to a core frame, nothing is counted, as before. Counted once, on the first search outside test
// mode.
uint8_t* AC3StreamReader::findFrame(uint8_t* buff, uint8_t* end)
{
    uint8_t* frame = AC3Codec::findFrame(buff, end);
    if (m_leadCounted || getTestMode() || !m_true_hd_mode || frame == nullptr)
        return frame;
    // The units hold 0B 77 now and then, and the search can stop there first: such a sync word is stepped over by the
    // search that follows. The walk goes on to the first core frame that stands where a unit ends.
    m_leadCounted = true;
    m_leadUnits = -1;
    int units = 0;
    for (const uint8_t* p = buff; end - p >= 6; ++units)
    {
        if (frameSizeAt(p, end) > 0)
        {
            m_leadUnits = units;
            break;
        }
        const int len = TrueHdHeader::unitLength(p);
        if (len < 4)
            break;
        p += len;
    }
    return frame;
}

// The time of the units counted by findFrame is given to the core clock and to the TrueHD clock, before the first frame
// is stamped. The core frames and the access units then keep the distance they have in the source, as for a track read
// from the start of its stream.
void AC3StreamReader::applyLeadUnits()
{
    if (m_leadApplied)
        return;
    m_leadApplied = true;
    if (m_leadUnits <= 0 || mlp.samplesPerUnit <= 0 || mlp.sampleRate <= 0)
        return;
    const int64_t samples = static_cast<int64_t>(m_leadUnits) * mlp.samplesPerUnit;
    const int64_t lead = samplesToInternal(samples, mlp.sampleRate);
    if (m_downconvertToAC3)
    {
        m_curPts += static_cast<double>(lead);
        m_leadNs = llround(static_cast<double>(samples) * 1e9 / mlp.sampleRate);
    }
    else
    {
        m_totalTHDSamples += samples;
        m_nextAc3Time += lead;
    }
    LTRACE(LT_INFO, 2,
           getCodecInfo().displayName << " stream (track " << m_streamIndex << "): it begins with " << m_leadUnits
                                      << " TrueHD access units in front of its first AC-3 core frame, which are left "
                                         "out; the audio after them keeps its time ("
                                      << samples * 1000 / mlp.sampleRate << " ms from the start of the track).");
}

// A dependent E-AC-3 frame belongs to the independent frame before it: together they are one
// period, a 7.1 stream carrying channels 7 and 8 in the dependent substream. The frame was stamped
// with the time the reader had moved on to, which is the NEXT independent frame's, so in Matroska
// each dependent frame was glued to the following period and a lone dependent frame closed the
// track. Only E-AC-3 without an AC-3 core: in the Blu-ray arrangement the E-AC-3 frame is the one
// that carries the period's time, and that already works.
// ** THE FRAMES OF A FURTHER PROGRAM ARE TIMED WITH THEIR PERIOD TOO. ** An independent frame of a substream other than
// 0 plays beside the frame that began its period (the first program's, or an AC-3 core), and in a stream of two
// programs it was stamped one period late as well: each frame of the second program stood with the following period,
// and the stream ended 32 ms after its length. It takes the time of the frame that began its period now, and so does a
// dependent frame behind it (the standard numbers the dependent substreams of each program from 0).
// Where a frame was lost, the frames behind it are placed by what the stream holds:
// - a second independent frame of one program since the period began begins a period of its own and keeps its time;
// - a dependent frame behind the last program of the stream (the highest substream seen) whose number came already
//   since that program's frame belongs to the next period, whose first-program frame was lost: it keeps its time;
// - any other dependent frame behind a further program is taken for its own or for the next program's, whose
//   independent frame was lost, and keeps the period's time. Where the last program carries no dependent, the first
//   program's dependent behind a lost first-program frame cannot be told from one of the last program that way, and
//   stays with the period before; with three or more programs, a stream that has had more programs than it now holds
//   places such frames that way too.
// A further program's frame keeps its time behind a frame that moved the time on after the period began, as a
// dependent frame does behind an AC-3 core in a join with E-AC-3 (each takes a period's time there): no time may go
// back behind the one stamped last. Behind an AC-3 core the period's time is the frame's own already, as the core
// takes none. Only frames with a sync word come here: a TrueHD unit braided into the track neither begins nor ends a
// period.
void AC3StreamReader::stampDependentFrame(MediaPacket& avPacket)
{
    if (avPacket.payloadSize < 6 || avPacket.payload[0] != 0x0B || avPacket.payload[1] != 0x77)
        return;
    const int64_t before = m_lastStampedPts;
    m_lastStampedPts = avPacket.presentTime;
    const auto beginPeriod = [&](const int program)
    {
        m_lastIndependentPts = avPacket.presentTime;
        m_programsSince = 0;
        m_lastProgram = program;
    };
    if ((avPacket.payload[5] >> 3) <= 10)  // an AC-3 frame begins a period
    {
        beginPeriod(0);
        m_dependentsSince = 0;
        return;
    }
    const bool dependent = (avPacket.payload[2] >> 6) == 1;
    const int substream = (avPacket.payload[2] >> 3) & 7;
    if (dependent)
    {
        const unsigned number = 1u << substream;
        const bool again = (m_dependentsSince & number) != 0;
        m_dependentsSince |= number;
        if (m_bit_rate || m_lastIndependentPts < 0)
            return;
        if (again && m_lastProgram > 0 && m_lastProgram == m_highestProgram)
        {
            beginPeriod(0);
            m_dependentsSince = number;
            return;
        }
        avPacket.presentTime = avPacket.decodeTime = m_lastStampedPts = m_lastIndependentPts;
        return;
    }
    m_dependentsSince = 0;
    m_highestProgram = (std::max)(m_highestProgram, substream);
    if (substream == 0)
    {
        beginPeriod(0);
    }
    else
    {
        const unsigned program = 1u << substream;
        if (m_lastIndependentPts >= 0 && (m_programsSince & program) == 0 && before == m_lastIndependentPts)
        {
            avPacket.presentTime = avPacket.decodeTime = m_lastStampedPts = m_lastIndependentPts;
            m_lastProgram = substream;
        }
        else
            beginPeriod(substream);
        m_programsSince |= program;
    }
}

// The AC-3 and E-AC-3 header gives the frame's length (frmsizecod, or frmsiz for E-AC-3), and so does the first word of
// a TrueHD access unit braided into the track, as the 12 bit length in 16 bit words that decodeFrame reads. A tail
// shorter than the six bytes up to the bsid that begins with the sync word is a cut header.
int AC3StreamReader::wholeFrameSizeAt(const uint8_t* p, const uint8_t* end)
{
    const int64_t avail = end - p;
    if (avail <= 0)
        return 0;
    const bool sync = p[0] == 0x0B && (avail < 2 || p[1] == 0x77);
    if (!sync)
    {
        if (!m_true_hd_mode)
            return 0;
        if (avail < 2)
            return NOT_ENOUGH_BUFFER;
        const int unitLen = (((p[0] & 0x0f) << 8) | p[1]) * 2;
        return unitLen >= 4 ? unitLen : 0;
    }
    if (avail < 6)
        return NOT_ENOUGH_BUFFER;
    return frameSizeAt(p, end);
}

// AC-3 and E-AC-3 as the Blu-ray and the ATSC stream types name them, the secondary audio of a disc included, and
// the TrueHD of a disc, which carries its AC-3 core braided in: its AC-3 frames are checked on their CRC as any other.
// A TrueHD stream without a core has none, and goes on to the TrueHD reader as before.
bool AC3StreamReader::declaredByContainer() const
{
    if (m_containerType != ContainerType::ctTS && m_containerType != ContainerType::ctM2TS)
        return false;
    switch (static_cast<StreamType>(m_containerDataType))
    {
    case StreamType::AUDIO_AC3:
    case StreamType::AUDIO_EAC3:
    case StreamType::AUDIO_EAC3_ATSC:
    case StreamType::AUDIO_EAC3_SECONDARY:
    case StreamType::AUDIO_TRUE_HD:
        return true;
    default:
        return false;
    }
}

// The codec part as a new reader has it: TrueHD mode, the MLP state, the E-AC-3 programs, the Atmos counters and the
// layout. Only the settings stay. checkStream runs on a reader of its own, before any frame is read for the mux.
void AC3StreamReader::resetDecodeState()
{
    const bool downconvert = m_downconvertToAC3;
    const bool testMode = m_testMode;
    static_cast<AC3Codec&>(*this) = AC3Codec();
    m_downconvertToAC3 = downconvert;
    m_testMode = testMode;
    m_keepDamaged = true;  // a setting of this reader, as in the constructor
}

int AC3StreamReader::flushPacket(MediaPacket& avPacket)
{
    // With down-to-ac3 the last TrueHD frame of the track is held back here, because decodeFrame waits for the header
    // behind a TrueHD frame that ends where the data ends. The output has no TrueHD frames, so a whole one is counted
    // as read and left out, as readPacket leaves out the others. What is behind it, the start of a core frame the end
    // of the file cut, goes on below and is handled as before. A cut TrueHD frame goes on below as well.
    if (m_true_hd_mode && m_downconvertToAC3 && m_tmpBufferLen >= 2 &&
        !(m_tmpBuffer[0] == 0x0B && m_tmpBuffer[1] == 0x77))
    {
        const int unitLen = wholeFrameSizeAt(m_tmpBuffer.data(), m_tmpBuffer.data() + m_tmpBufferLen);
        if (unitLen > 0 && unitLen <= m_tmpBufferLen)
        {
            m_processedBytes += unitLen;
            m_tmpBufferLen -= unitLen;
            memmove(m_tmpBuffer.data(), m_tmpBuffer.data() + unitLen, static_cast<size_t>(m_tmpBufferLen));
        }
    }
    m_dataEnds = true;  // a damaged last frame is left out as before (AC3Codec::keepDamagedFrame)
    const int rez = SimplePacketizerReader::flushPacket(avPacket);
    if (rez > 0 && !m_true_hd_mode)
        stampDependentFrame(avPacket);
    if (rez > 0 && m_true_hd_mode && !m_downconvertToAC3)
    {
        // The last frame of a braided track arrives through here, and it can be a CORE frame.
        // Such a packet reaches this point still carrying the timestamp of an earlier one, and
        // it also carries PRIORITY_DATA, so the branch below left the stale value in place and
        // wrote it to the output. Measured on a disc that groups its core: the final frame came
        // out stamped two frames behind the previous core frame on a 7.6 minute cut, and twelve
        // frames behind over a whole feature. It is the only backward step in that output that
        // the interleave does not explain. A core frame belongs on the core clock, here as much
        // as anywhere else.
        if (rez >= 2 && avPacket.payload != nullptr && avPacket.payload[0] == 0x0B && avPacket.payload[1] == 0x77)
        {
            avPacket.presentTime = avPacket.decodeTime = m_nextAc3Time;
            avPacket.packetFlags |= MediaPacket::IS_CORE_PACKET;
            m_nextAc3Time += m_frameDuration;
        }
        else if (!(avPacket.packetFlags & MediaPacket::PRIORITY_DATA) && mlp.sampleRate)
            avPacket.presentTime = avPacket.decodeTime =
                samplesToInternal(m_totalTHDSamples, mlp.sampleRate);  // replace time to a next HD packet
    }
    return rez;
}

void AC3StreamReader::startCoreMpls()
{
    if (m_coreMplsStarted)
        return;
    m_coreMplsStarted = true;
    if (!m_mplsInfo.empty())
    {
        m_coreMplsIndex = 0;
        m_coreLastMplsTime = (m_mplsInfo[0].OUT_time - m_mplsInfo[0].IN_time) * (INTERNAL_PTS_FREQ / 45000.0);
    }
}

// Of a TrueHD track of which the AC-3 core alone is taken (down-to-ac3): the demuxer places the packets of such a track
// by its TrueHD units, whose clips end closer to the picture than the core's do. At each seamless join the core is set
// against the times of the playlist, with what the joins before left over; the frames that makes, more than half of
// one, are left out. Units come here as packets of no data; a core frame's time is added at the last unit behind it.
bool AC3StreamReader::overlapsJoin()
{
    if (!m_true_hd_mode || !m_downconvertToAC3)
        return false;
    const double added = getFrameDuration();
    if (m_coreTimeLeftOut && added > 0)
    {
        m_curPts -= added;
        m_coreTimeLeftOut = false;
        return false;
    }
    startCoreMpls();
    const auto frame = static_cast<double>(m_frameDuration);
    if (!m_frameIsCore || m_coreMplsIndex < 0 || frame <= 0)
        return false;
    const double begins = m_curPts - added;  // of this core frame
    static constexpr double eps = INTERNAL_PTS_FREQ / 45000.0 / 2.0;
    if (begins >= m_coreLastMplsTime - eps && m_coreMplsIndex < static_cast<int>(m_mplsInfo.size()) - 1)
    {
        m_coreMplsIndex++;
        // the sound of a clip cut to the part played is cut by the demuxer (TSDemuxer::keptInPart)
        if (m_mplsInfo[m_coreMplsIndex].connection_condition == 5 && !m_mplsInfo[m_coreMplsIndex].part.isCut() &&
            !m_mplsInfo[m_coreMplsIndex - 1].part.isCut())
            m_coreMplsOffset += begins - m_coreLastMplsTime;
        m_coreLastMplsTime += (m_mplsInfo[m_coreMplsIndex].OUT_time - m_mplsInfo[m_coreMplsIndex].IN_time) *
                              (INTERNAL_PTS_FREQ / 45000.0);
    }
    if (m_coreMplsOffset <= frame / 2.0)
        return false;
    m_coreMplsOffset -= frame;
    if (added <= 0)
    {
        m_coreTimeLeftOut = true;
        LTRACE(LT_INFO, 2,
               getCodecInfo().displayName
                   << " stream (track " << m_streamIndex << "): overlapped frame detected at position "
                   << floatToTime((begins - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ, ',') << ". Remove frame.");
    }
    return true;
}

// A gap a join puts in the times of the track (addTimeGap). TrueHD with its AC-3 core stamps its core frames and its
// access units from clocks of their own (readPacketTHD), which the gap of the base class did not reach: the join said
// that the sound of a later file starts after a gap, and its core and its TrueHD still followed on from the sound
// before. Each clock now takes each gap at the frame or the unit that comes at its time, within half of one, as the
// plain TrueHD reader does. Down-to-ac3 is timed by the base class, which takes it as before.
void AC3StreamReader::addTimeGap(const int64_t atNs, const int64_t gapNs)
{
    SimplePacketizerReader::addTimeGap(atNs, gapNs);
    m_coreGaps.emplace_back(atNs, gapNs);
    m_unitGaps.emplace_back(atNs, gapNs);
}

// Core frames are passed on in the order the source has them. A held-back core frame, released by a count of TrueHD
// samples, was never active: the count was back at 0 after every TrueHD unit and nothing was ever held, so that code
// is gone.
// ** THE CORE OF TRUEHD LEAVES OUT ITS OVERLAP AT A SEAMLESS JOIN, AS OTHER SOUND DOES. ** At a seamless join
// (connection_condition 5) of a playlist the sound of the clip before can run on past the end of its play item by up
// to one frame. The demuxer leaves out the frames past the end (TSDemuxer::keepJoinSound); of TrueHD with its AC-3 core
// it goes by the units, and its core frames were all kept and timed one after another, so
// the core moved later against the picture at each such join. The access units keep their own times, which follow
// the picture. At the first core frame after such a join the core clock is set against them: the core frames it is
// ahead by, more than half of one, are left out (the frame across the end of the clip before is kept).
bool AC3StreamReader::coreOverlapped()
{
    startCoreMpls();
    if (m_coreMplsIndex < 0 || m_frameDuration <= 0)
        return false;
    const double frame = static_cast<double>(m_frameDuration);
    if (m_coreJoinPending)
    {
        // the first core frame of the clip after a seamless join: how far the core is ahead of the access units
        m_coreJoinPending = false;
        if (mlp.sampleRate)
            m_coreMplsOffset = static_cast<double>(m_nextAc3Time) -
                               static_cast<double>(samplesToInternal(m_totalTHDSamples, mlp.sampleRate));
    }
    if (m_coreMplsOffset > frame / 2.0)
    {
        m_coreMplsOffset -= frame;
        LTRACE(LT_INFO, 2,
               getCodecInfo().displayName
                   << " stream (track " << m_streamIndex << "): overlapped AC-3 core frame detected at position "
                   << floatToTime(static_cast<double>(m_nextAc3Time - PTS_CONST_OFFSET) / INTERNAL_PTS_FREQ, ',')
                   << ". Remove frame.");
        return true;
    }
    const double end = static_cast<double>(m_nextAc3Time) + frame;
    static constexpr double eps = INTERNAL_PTS_FREQ / 45000.0 / 2.0;
    if (end >= m_coreLastMplsTime - eps && m_coreMplsIndex < static_cast<int>(m_mplsInfo.size()) - 1)
    {
        m_coreMplsIndex++;
        // as in overlapsJoin: the sound of a clip cut to the part played has no frame to remove at the join
        if (m_mplsInfo[m_coreMplsIndex].connection_condition == 5 && !m_mplsInfo[m_coreMplsIndex].part.isCut() &&
            !m_mplsInfo[m_coreMplsIndex - 1].part.isCut())
            m_coreJoinPending = true;
        m_coreLastMplsTime += (m_mplsInfo[m_coreMplsIndex].OUT_time - m_mplsInfo[m_coreMplsIndex].IN_time) *
                              (INTERNAL_PTS_FREQ / 45000.0);
    }
    return false;
}

int AC3StreamReader::readPacketTHD(MediaPacket& avPacket)
{
    while (true)
    {
        const int rez = SimplePacketizerReader::readPacket(avPacket);
        if (rez != 0)
            return rez;
        applyLeadUnits();
        // A sync word in the units in front of the first core frame that is no frame is stepped over with a packet of
        // no data. It is no access unit, and it advanced the TrueHD clock by one: the TrueHD of such a track came a
        // unit late against its core.
        if (avPacket.payloadSize == 0)
            return 0;

        // A core frame is recognised by WHAT IT IS, not by the state the decoder is left in after
        // sizing it. m_state only reaches stateDecodeTrueHDFirst when the NEXT frame is not another
        // core frame, so on a disc that delivers the core in groups every frame but the last of a
        // group was taken for TrueHD: it was stamped on the TrueHD clock and it advanced that clock
        // by an access unit it does not represent. Measured on such a disc, 8,476 of 14,207 core
        // frames were stamped from the wrong clock and the two clocks then walked apart, producing
        // 5,684 timestamps that went BACKWARDS, growing to about 280 seconds by the end.
        //
        // Every core frame is stamped on the core's own clock, which advances one frame duration per
        // frame whatever the grouping. A disc that delivers one core frame at a time is unaffected:
        // there, every core frame already satisfied the old test as well.
        const bool isAc3Packet = m_frameIsCore;

        if (isAc3Packet)
        {
            while (!m_coreGaps.empty() &&
                   (static_cast<double>(m_nextAc3Time) + m_frameDuration / 2.0) * 1e9 / INTERNAL_PTS_FREQ >=
                       static_cast<double>(m_coreGaps.front().first))
            {
                m_nextAc3Time += llround(static_cast<double>(m_coreGaps.front().second) * INTERNAL_PTS_FREQ / 1e9);
                m_coreGaps.erase(m_coreGaps.begin());
            }
            if (coreOverlapped())
                continue;  // a core frame of the clip before a seamless join that lies past its end: left out
            avPacket.decodeTime = avPacket.presentTime = m_nextAc3Time;
            if (m_firstCoreNs < 0)
                m_firstCoreNs = llround(static_cast<double>(m_nextAc3Time) * 1e9 / INTERNAL_PTS_FREQ);
            avPacket.packetFlags |= MediaPacket::IS_CORE_PACKET;
            m_nextAc3Time += m_frameDuration;
            return 0;
        }
        else
        {
            while (mlp.sampleRate && !m_unitGaps.empty() &&
                   (static_cast<double>(m_totalTHDSamples) + mlp.samplesPerUnit / 2.0) * 1e9 / mlp.sampleRate >=
                       static_cast<double>(m_unitGaps.front().first))
            {
                m_totalTHDSamples += llround(static_cast<double>(m_unitGaps.front().second) * mlp.sampleRate / 1e9);
                m_unitGaps.erase(m_unitGaps.begin());
            }
            // thg packet
            // The plain TrueHD reader and the merge reader had the same overflow after two and a half hours at
            // 192 kHz; the conversion is shared now. A rate of 0 means no major sync was decoded yet.
            if (mlp.sampleRate)
                avPacket.decodeTime = avPacket.presentTime = samplesToInternal(m_totalTHDSamples, mlp.sampleRate);
            if (mlp.sampleRate && m_firstUnitNs < 0)
                m_firstUnitNs = llround(static_cast<double>(m_totalTHDSamples) * 1e9 / mlp.sampleRate);

            // ** A LATER FILE OF ANOTHER RATE IS SAID. ** The header of the TrueHD (mlp) is read once, and its rate
            // stays the rate of the track: the Decoding line, the descriptor and the clip information give it, as
            // they give the first rate of any other sound. The units keep their times, as a unit at 48, 96 or 192 kHz
            // lasts 1/1200 s at each. But a later file of a join at another rate (48 kHz behind 96 or 192 kHz) went on
            // without the warning the other sounds give (SimplePacketizerReader::sayLaterFreq), as the rate of the
            // frames read is the rate of the AC-3 core. The rate of each major sync is read for it.
            TrueHdHeader unit;
            if (mlp.sampleRate > 0 && unit.checkUnit(avPacket.payload, avPacket.payload + avPacket.payloadSize) &&
                unit.sampleRate > 0)
                sayLaterFreq(mlp.sampleRate, unit.sampleRate, avPacket.presentTime);

            m_totalTHDSamples += mlp.samplesPerUnit;
            return 0;
        }
    }
}

// ** CODED SOUND IN THE PCM OF A CONTAINER IS MUXED AS WHAT IT IS. ** Bursts were taken out of a WAV, a file of its
// own, alone: in the PCM of a Matroska or MP4 file and in the LPCM track of an M2TS they were muxed as PCM, with a
// warning that it plays as noise. They are taken out of those too (BurstUnpacker). A container's frames, each with its
// own time, are passed on as they come.
void AC3StreamReader::setBuffer(uint8_t* data, const uint32_t dataLen, const bool lastBlock)
{
    const BurstUnpacker::Source source = BurstUnpacker::sourceOf(m_containerType);
    const BurstUnpacker::Hand hand =
        m_packed.take(data ? data + MAX_AV_PACKET_SIZE : nullptr, dataLen, lastBlock, source);
    // the marks of the container that are placed now, at the frames
    for (const auto& jump : m_packed.takeJumps()) m_pendingJumps.push_back(jump);
    if (hand == BurstUnpacker::Hand::asGiven)
    {
        SimplePacketizerReader::setBuffer(data, dataLen, lastBlock);
        m_cutTagsPending = lastBlock;  // readPacket
        return;
    }
    std::vector<uint8_t>& out = m_packed.out();
    if (hand == BurstUnpacker::Hand::nothing)
    {
        SimplePacketizerReader::setBuffer(out.data(), 0, false);  // more of the file first
        return;
    }
    m_lengthGiven = hand == BurstUnpacker::Hand::frames;  // AC3Codec::keepDamagedFrame
    if (hand == BurstUnpacker::Hand::frames)
        m_packed.say(getCodecInfo().displayName, m_streamIndex, source, lastBlock, m_testMode);
    SimplePacketizerReader::setBuffer(out.data(), static_cast<uint32_t>(out.size() - MAX_AV_PACKET_SIZE), lastBlock);
}

// The bytes of the file that the frames handed on so far stand for: the progress of a mux is counted against the file
int64_t AC3StreamReader::getProcessedSize()
{
    const int64_t processed = SimplePacketizerReader::getProcessedSize();
    if (m_packed.state() != BurstUnpacker::State::yes || m_packed.passedBytes() <= 0)
        return processed;
    return static_cast<int64_t>(static_cast<double>(processed) * static_cast<double>(m_packed.sourceBytes()) /
                                static_cast<double>(m_packed.passedBytes()));
}
