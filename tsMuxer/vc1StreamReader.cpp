// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "vc1StreamReader.h"

#include <cstring>
#include <iostream>
#include <memory>

#include <fs/systemlog.h>

#include "avCodecs.h"
#include "nalUnits.h"
#include "pesPacket.h"
#include "tsPacket.h"
#include "vodCoreException.h"
#include "vod_common.h"

namespace
{
// Whether a sequence header, given from behind its start code, says the simple or the main profile. After a header of
// the advanced profile that is a damaged one, or another stream joined to it.
bool isSimpleOrMain(const uint8_t* header, const uint8_t* end) { return header < end && header[0] < 0x80; }
}  // namespace

void VC1StreamReader::writePESExtension(PESPacket* pesPacket, const MediaPacket& avPacket)
{
    // 01 81 55

    pesPacket->flagsLo |= 1;  // enable PES extension for VC-1 stream
    uint8_t* data = reinterpret_cast<uint8_t*>(pesPacket) + pesPacket->getHeaderLength();
    *data++ = 0x01;
    *data++ = 0x81;
    *data = 0x55;  // VC-1 sub type id 0x55-0x5f
    pesPacket->m_pesHeaderLen += 3;
}

int VC1StreamReader::writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                                       PriorityDataInfo* priorityData)
{
    // uint8_t* afterPesData = (uint8_t*)pesPacket + pesPacket->getHeaderLength();
    uint8_t* curPtr = dstBuffer;  // afterPesData;
    if ((m_totalFrameNum > 1 && m_spsFound < 2 && m_frame.picType == Vc1PicType::I_TYPE) ||
        (m_totalFrameNum > 1 && m_firstFileFrame && !m_decodedAfterSeq))
    {
        m_firstFileFrame = false;
        if (!m_seqBuffer.empty())
        {
            if (static_cast<size_t>(dstEnd - curPtr) < m_seqBuffer.size())
                THROW(ERR_SOURCE,
                      "Track "
                          << m_streamIndex << ": its VC-1 sequence header of " << m_seqBuffer.size()
                          << " bytes does not fit the room kept for it in front of a picture, "
                             "which no VC-1 stream needs. The usual reason is that the codec on the meta line is not "
                             "the codec the file holds. List the file on its own to see what tsMuxeR "
                             "makes of it.")
            memcpy(curPtr, m_seqBuffer.data(), m_seqBuffer.size());
            curPtr += m_seqBuffer.size();
        }
        if (!m_entryPointBuffer.empty())
        {
            if (static_cast<size_t>(dstEnd - curPtr) < m_entryPointBuffer.size())
                THROW(ERR_SOURCE,
                      "Track "
                          << m_streamIndex << ": its VC-1 entry point header of " << m_entryPointBuffer.size()
                          << " bytes does not fit the room kept for it in front of a picture, "
                             "which no VC-1 stream needs. The usual reason is that the codec on the meta line is not "
                             "the codec the file holds. List the file on its own to see what tsMuxeR "
                             "makes of it.")
            memcpy(curPtr, m_entryPointBuffer.data(), m_entryPointBuffer.size());
            curPtr += m_entryPointBuffer.size();
        }
    }
    return static_cast<int>(curPtr - dstBuffer);  // afterPesData;
}

int VC1StreamReader::getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors)
{
    for (uint8_t* nal = Vc1Unit::findNextStartCode(m_buffer, m_bufEnd); nal <= m_bufEnd - 32;
         nal = Vc1Unit::findNextStartCode(nal + 4, m_bufEnd))
    {
        const auto unitType = static_cast<Vc1Code>(nal[3]);

        if (unitType == Vc1Code::SEQHDR)
        {
            const uint8_t* nextNal = Vc1Unit::findNextStartCode(nal + 4, m_bufEnd);
            Vc1SequenceHeader sequence;
            sequence.unescapeBuffer(nal + 4, nextNal - nal - 4);
            if (sequence.readSequence() != 0 || sequence.ruleBroken)
                continue;  // a damaged one: that of the stream may follow

            dstBuff[0] = static_cast<int>(TSDescriptorTag::REGISTRATION);  // descriptor tag
            dstBuff[1] = 0x06;                                             // descriptor len
            dstBuff[2] = 0x56;                                             // "V"
            dstBuff[3] = 0x43;                                             // "C"
            dstBuff[4] = 0x2D;                                             // "-"
            dstBuff[5] = 0x31;                                             // "1"
            dstBuff[6] = 0x01;                                             // profile and level subdescriptor

            const uint8_t profile = static_cast<uint8_t>(sequence.profile) * 16;
            switch (sequence.profile)
            {
            case Vc1Profile::SIMPLE:
                dstBuff[7] = profile + 0x11 + (sequence.level >> 1);
                break;
            case Vc1Profile::MAIN:
                dstBuff[7] = profile + 0x41 + (sequence.level >> 1);
                break;
            case Vc1Profile::COMPLEX:
                dstBuff[1] = 0x04;  // remove profile and level descriptor
                return 6;           // total descriptor length
            case Vc1Profile::ADVANCED:
                dstBuff[7] = profile + 0x61 + sequence.level;
                break;
            }
            return 8;
        }
    }
    return 0;
}

bool VC1StreamReader::skipNal(uint8_t* nal) { return !m_eof && nal[0] == static_cast<uint8_t>(Vc1Code::ENDOFSEQ); }

CheckStreamRez VC1StreamReader::checkStream(uint8_t* buffer, const int len)
{
    CheckStreamRez rez;
    uint8_t* end = buffer + len;
    uint8_t* nextNal;
    bool spsFound = false;
    bool iFrameFound = false;
    bool pulldown = false;
    for (uint8_t* nal = Vc1Unit::findNextStartCode(buffer, end); nal <= end - 32;
         nal = Vc1Unit::findNextStartCode(nal + 4, end))
    {
        const auto unitType = static_cast<Vc1Code>(nal[3]);
        switch (unitType)
        {
        case Vc1Code::ENDOFSEQ:
        case Vc1Code::SLICE:
        case Vc1Code::USER_SLICE:
        case Vc1Code::FIELD:
        case Vc1Code::USER_FIELD:
            break;
        case Vc1Code::FRAME:
        case Vc1Code::USER_FRAME:
            nextNal = Vc1Unit::findNextStartCode(nal + 4, end);
            if (m_frame.readFrame(m_sequence, nal + 4, nextNal) != 0)
                break;
            if (m_sequence.pulldown)
            {
                if (!m_sequence.interlace || m_sequence.psf)
                {
                    pulldown |= m_frame.rptfrm > 0;
                }
                else
                {
                    pulldown |= (m_frame.rff > 0) && (m_frame.fcm != 2);
                }
            }
            if (m_frame.picType == Vc1PicType::I_TYPE)
                iFrameFound = true;
            break;
        case Vc1Code::ENTRYPOINT:
        case Vc1Code::USER_ENTRYPOINT:
            nextNal = Vc1Unit::findNextStartCode(nal + 4, end);
            m_sequence.unescapeBuffer(nal + 4, nextNal - nal - 4);
            if (m_sequence.readEntryPoint() != 0)
                break;
            break;
        case Vc1Code::SEQHDR:
        case Vc1Code::USER_SEQHDR:
            nextNal = Vc1Unit::findNextStartCode(nal + 4, end);
            if (spsFound && m_sequence.profile == Vc1Profile::ADVANCED && isSimpleOrMain(nal + 4, nextNal))
                break;
            m_sequence.unescapeBuffer(nal + 4, nextNal - nal - 4);
            if (m_sequence.readSequence() != 0)
                break;
            spsFound = true;
            break;
        default:
            return rez;
        }
    }
    if (spsFound && iFrameFound)
    {
        rez.codecInfo = vc1CodecInfo;
        rez.streamDescr = m_sequence.getStreamDescr();
        if (pulldown)
            rez.streamDescr += " (pulldown)";
    }
    return rez;
}

int VC1StreamReader::intDecodeNAL(uint8_t* buff)
{
    m_spsPpsFound = false;

    int rez;
    uint8_t* nextNal;
    switch (static_cast<Vc1Code>(*buff))
    {
    case Vc1Code::ENTRYPOINT:
        return decodeEntryPoint(buff);
    case Vc1Code::ENDOFSEQ:
        nextNal = Vc1Unit::findNextStartCode(buff, m_bufEnd) + 3;
        if (!m_eof && nextNal >= m_bufEnd)
            return NOT_ENOUGH_BUFFER;
        break;
    case Vc1Code::SEQHDR:
        m_spsPpsFound = true;
        rez = decodeSeqHeader(buff);
        if (rez != 0)
            return rez;
        nextNal = Vc1Unit::findNextStartCode(buff, m_bufEnd) + 3;
        while (true)
        {
            if (nextNal >= m_bufEnd)
                return NOT_ENOUGH_BUFFER;
            switch (static_cast<Vc1Code>(*nextNal))
            {
            case Vc1Code::ENTRYPOINT:
                rez = decodeEntryPoint(nextNal);
                if (rez != 0)
                    return rez;
                break;
            case Vc1Code::FRAME:
            case Vc1Code::USER_FRAME:
                rez = decodeFrame(nextNal);
                if (rez == 0)
                    m_lastDecodedPos = nextNal;
                m_decodedAfterSeq = true;
                return rez;
            default:
                break;
            }
            nextNal = Vc1Unit::findNextStartCode(nextNal, m_bufEnd) + 3;
        }
    case Vc1Code::FRAME:
    case Vc1Code::USER_FRAME:
        m_decodedAfterSeq = false;
        rez = decodeFrame(buff);
        return rez;
    default:
        break;
    }
    return 0;
}

int VC1StreamReader::decodeSeqHeader(uint8_t* buff)
{
    uint8_t* nextNal = Vc1Unit::findNextStartCode(buff, m_bufEnd);
    if (nextNal == m_bufEnd)
    {
        return NOT_ENOUGH_BUFFER;
    }
    const int64_t oldSpsLen = nextNal - buff - 1;
    if (m_spsFound > 0 && isSimpleOrMain(buff + 1, nextNal))
    {
        Vc1SequenceHeader other;
        other.unescapeBuffer(buff + 1, oldSpsLen);
        if (other.readSequence() == 0 && !other.ruleBroken)
            refuseProfile();  // a whole one: of a stream of that profile, as in a join
        sayOtherProfile();
        return NALUnit::UNSUPPORTED_PARAM;
    }
    m_sequence.unescapeBuffer(buff + 1, oldSpsLen);
    const int rez = m_sequence.readSequence();
    if (rez != 0)
        return rez;
    if (m_sequence.ruleBroken)
    {
        // a damaged header of an advanced profile stream, if one of that profile follows (flushPacket)
        m_brokenHeaderFirst = true;
        return NALUnit::UNSUPPORTED_PARAM;
    }

    fillAspectBySAR(m_sequence.sampleAspect.num / static_cast<double>(m_sequence.sampleAspect.den));

    updateFPS(nullptr, buff, nextNal, static_cast<int>(oldSpsLen));
    if (m_spsFound == 0)
    {
        LTRACE(LT_INFO, 2, "Decoding VC-1 stream (track " << m_streamIndex << "): " << m_sequence.getStreamDescr());
    }
    if (m_sequence.profile != Vc1Profile::ADVANCED)
        refuseProfile();
    if (m_brokenHeaderFirst)
        sayOtherProfile();

    m_spsFound++;
    nextNal = Vc1Unit::findNextStartCode(buff, m_bufEnd);
    m_seqBuffer.clear();
    m_seqBuffer.push_back(0);
    m_seqBuffer.push_back(0);
    m_seqBuffer.push_back(1);
    for (const uint8_t* cur = buff; cur < nextNal; cur++) m_seqBuffer.push_back(*cur);
    return 0;
}

void VC1StreamReader::sayOtherProfile()
{
    if (!m_otherProfileSaid)
        LTRACE(LT_WARN, 2,
               "Warning: track " << m_streamIndex
                                 << ": a sequence header of the VC-1 stream is damaged and gives another profile than "
                                    "Advanced. It is not used. If a file joined here is not VC-1 of the Advanced "
                                    "profile, its pictures cannot be played.");
    m_otherProfileSaid = true;
}

void VC1StreamReader::refuseProfile() const
{
    THROW(ERR_VC1_ERR_PROFILE, "Track " << m_streamIndex
                                        << ": only VC-1 of the Advanced profile is supported, and this stream "
                                           "gives another profile. If the file is not VC-1 at all, the codec on "
                                           "the meta line is not the codec the file holds. List the file on its "
                                           "own to see what tsMuxeR makes of it.")
}

int VC1StreamReader::flushPacket(MediaPacket& avPacket)
{
    if (m_brokenHeaderFirst && m_spsFound == 0)
        refuseProfile();
    return MPEGStreamReader::flushPacket(avPacket);
}

int VC1StreamReader::decodeFrame(uint8_t* buff)
{
    if (!m_spsFound)
        return NALUnit::SPS_OR_PPS_NOT_READY;
    const int rez = m_frame.readFrame(m_sequence, buff + 1, m_bufEnd);
    if (rez != 0)
        return rez;

    int nextBFrameCnt = 0;
    int64_t bTiming = 0;
    m_readAfter.clear();
    if (m_sequence.maxBFrames > 0 && (m_frame.picType == Vc1PicType::I_TYPE || m_frame.picType == Vc1PicType::P_TYPE))
    {
        nextBFrameCnt = getNextBFrames(buff, bTiming, &m_readAfter);
        if (nextBFrameCnt == -1)
            return NOT_ENOUGH_BUFFER;
    }

    m_lastIFrame = m_frame.picType == Vc1PicType::I_TYPE;
    m_totalFrameNum++;
    if (StreamReport::counts)
    {
        // A group begins at an I picture that follows an entry point: closed or open as the entry point says. A BI
        // picture is a B picture coded without reference, and counts as one. Nothing refers to a B picture.
        const bool intra = m_frame.picType == Vc1PicType::I_TYPE;
        const auto type = intra                                   ? StreamReport::Picture::I
                          : m_frame.picType == Vc1PicType::P_TYPE ? StreamReport::Picture::P
                                                                  : StreamReport::Picture::B;
        const auto group = !intra || m_reportEntry == 0 ? StreamReport::Group::None
                           : m_reportEntry == 1         ? StreamReport::Group::Closed
                                                        : StreamReport::Group::Open;
        m_report.picture(type, group, type != StreamReport::Picture::B);
        // fcm: 0 a progressive frame, 1 an interlaced frame, 2 two fields
        m_report.coded(m_frame.fcm == 2, m_frame.fcm == 1);
        if (m_sequence.pulldown)
            m_report.shownFor(!m_sequence.interlace || m_sequence.psf ? 2 * (m_frame.rptfrm + 1) : m_frame.rff ? 3 : 2);
    }
    m_reportEntry = 0;

    m_curDts += m_prevDtsInc;

    const int64_t pcrIncVal = m_pcrIncPerFrame;
    // if (m_frame.fcm == 2) // coded field
    //	pcrIncVal = m_pcrIncPerField;

    if (m_sequence.pulldown)
    {
        if (!m_sequence.interlace || m_sequence.psf)
        {
            m_prevDtsInc = pcrIncVal * (static_cast<int64_t>(m_frame.rptfrm) + 1);
        }
        else
        {
            m_prevDtsInc = pcrIncVal + (m_frame.rff ? m_pcrIncPerField : 0);
        }
    }
    else
        m_prevDtsInc = pcrIncVal;

    if (m_removePulldown)
    {
        checkPulldownSync();
        m_testPulldownDts += m_prevDtsInc;

        m_prevDtsInc = m_pcrIncPerFrame;
        if (m_sequence.pulldown)
        {
            if (!m_sequence.interlace || m_sequence.psf)
            {
                if (m_frame.rptfrm > 0)
                    updateBits(m_frame.getBitReader(), m_frame.pulldownBitPos, 2, 0);
                m_frame.rptfrm = 0;
            }
            else
            {
                if (m_frame.rff > 0)
                    updateBits(m_frame.getBitReader(), m_frame.pulldownBitPos + 1, 1, 0);
                m_frame.rff = 0;
            }
        }
        /*
        if (m_frame.fcm == 2) {
                m_frame.fcm = 1;
                buff[1] &= 0xbf; // 1011 1111 set fcm to 1
        }
        */
    }

    if (m_frame.picType == Vc1PicType::I_TYPE || m_frame.picType == Vc1PicType::P_TYPE)
    {
        if (m_removePulldown)
            m_curPts = m_curDts + (nextBFrameCnt)*m_pcrIncPerFrame;
        else
            m_curPts = m_curDts + bTiming;
    }
    else
        m_curPts = m_curDts - m_pcrIncPerFrame;  // pcrInc;
    // ** THE PICTURE AFTER LOST DATA GOES ON AT ITS OWN TIME. ** (MPEGStreamReader::lossMove) After lost packets of a
    // transport stream every picture came early by the pictures lost, to the end, and the sound with it. At the first
    // I picture after the loss the clock goes on at its PES time, and the pictures after it with it, the B pictures
    // shown before it too. In a stream with B pictures, an anchor picture read last before a clean hole of the decoding
    // times is shown after the hole, and so later by it (anchorHoleMove).
    m_bPictures = m_bPictures || nextBFrameCnt > 0;
    for (ReadAfter& picture : m_readAfter) picture.dtsAfter += m_prevDtsInc;
    int64_t shownMove = 0;
    if (const int64_t move = lossMove(byteOf(buff), m_frame.picType == Vc1PicType::I_TYPE, m_curPts, m_curDts, nullptr,
                                      m_bPictures ? &m_readAfter : nullptr, &shownMove);
        move > 0)
    {
        m_curPts += move;
        m_curDts += move;
    }
    m_curPts += shownMove;
    return 0;
}

int VC1StreamReader::decodeEntryPoint(uint8_t* buff)
{
    const uint8_t* nextNal = Vc1Unit::findNextStartCode(buff, m_bufEnd);
    if (nextNal == m_bufEnd)
        return NOT_ENOUGH_BUFFER;
    // its first two bits: broken link, closed entry
    if (nextNal - buff > 1)
        m_reportEntry = (buff[1] & 0x40) ? 1 : 2;
    m_entryPointBuffer.clear();
    m_entryPointBuffer.push_back(0);
    m_entryPointBuffer.push_back(0);
    m_entryPointBuffer.push_back(1);
    for (const uint8_t* cur = buff; cur < nextNal; cur++) m_entryPointBuffer.push_back(*cur);
    return 0;
}

int VC1StreamReader::getNextBFrames(uint8_t* buffer, int64_t& bTiming, std::vector<ReadAfter>* run) const
{
    int bFrameCnt = 0;
    bTiming = 0;
    for (uint8_t* nal = Vc1Unit::findNextStartCode(buffer, m_bufEnd); nal < m_bufEnd - 4;
         nal = Vc1Unit::findNextStartCode(nal + 4, m_bufEnd))
    {
        const auto vc1Code = static_cast<Vc1Code>(nal[3]);
        if (vc1Code == Vc1Code::FRAME || vc1Code == Vc1Code::USER_FRAME)
        {
            Vc1FrameHeader frame;
            if (frame.readFrame(m_sequence, nal + 4, m_bufEnd) != 0)
                break;
            if (run != nullptr)
                run->push_back(ReadAfter{byteOf(nal + 3), m_removePulldown ? bFrameCnt * m_pcrIncPerFrame : bTiming});
            if (frame.picType == Vc1PicType::I_TYPE || frame.picType == Vc1PicType::P_TYPE)
                return bFrameCnt;
            bFrameCnt++;

            int64_t pcrIncVal = m_pcrIncPerFrame;

            if (m_sequence.pulldown)
            {
                if (!m_sequence.interlace || m_sequence.psf)
                {
                    pcrIncVal = pcrIncVal * (static_cast<int64_t>(frame.rptfrm) + 1);
                }
                else
                {
                    pcrIncVal += (frame.rff ? m_pcrIncPerField : 0);
                }
            }
            bTiming += pcrIncVal;

            if (bFrameCnt == m_sequence.maxBFrames)
                return bFrameCnt;
        }
    }
    if (m_eof)
    {
        return bFrameCnt;
    }
    return -1;
}

uint8_t* VC1StreamReader::findNextFrame(uint8_t* buffer) const
{
    for (uint8_t* nal = Vc1Unit::findNextStartCode(buffer, m_bufEnd); nal < m_bufEnd - 4;
         nal = Vc1Unit::findNextStartCode(nal + 4, m_bufEnd))
    {
        const auto vc1Code = static_cast<Vc1Code>(nal[3]);
        if (vc1Code != Vc1Code::FIELD && vc1Code != Vc1Code::USER_FIELD)
            return nal;
    }
    if (m_eof)
        return m_bufEnd;
    return nullptr;
}

void VC1StreamReader::updateStreamFps(void* nalUnit, uint8_t* buff, uint8_t* nextNal, const int oldSpsLen)
{
    m_sequence.setFPS(m_fps);
    // One byte is put in for two bytes at the most
    auto tmpBuffer = std::make_unique<uint8_t[]>(oldSpsLen + oldSpsLen / 2 + 16);
    const int64_t newSpsLen = m_sequence.escapeBuffer(tmpBuffer.get());
    if (newSpsLen != oldSpsLen)
    {
        const int64_t sizeDiff = newSpsLen - oldSpsLen;
        if (sizeDiff > m_tmpBuffer + m_tmpBufferSize - m_bufEnd)
            return;  // no room for it behind what is read: the header stays as it is
        memmove(nextNal + sizeDiff, nextNal, m_bufEnd - nextNal);
        m_bufEnd += sizeDiff;
    }
    memcpy(buff + 1, tmpBuffer.get(), static_cast<size_t>(newSpsLen));
}

// ** THE UNITS THAT CANNOT BE VC-1 (see MPEGStreamReader::unusableUnit). ** SMPTE ST 421 Annex E (Table E.1): the BDU
// types other than 0A to 0F and the user data 1B to 1F are reserved or forbidden. The longest unit of a type is the
// size its syntax comes to, with room to spare: a sequence header with 31 leaky buckets is about 150 bytes.
bool VC1StreamReader::unusableUnit(const uint8_t* unit, const uint8_t* /*end*/, int& maxLen)
{
    maxLen = 0;
    const int type = unit[0];
    if (!((type >= 0x0A && type <= 0x0F) || (type >= 0x1B && type <= 0x1F)))
        return true;
    if (type == 0x0F)  // sequence header
        maxLen = 256;
    else if (type == 0x0E)  // entry point
        maxLen = 128;
    else if (type == 0x0A)  // end of sequence
        maxLen = 64;
    return false;
}
