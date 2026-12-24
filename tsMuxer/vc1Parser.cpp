// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "vc1Parser.h"

#include <cmath>
#include <cstring>
#include <sstream>

#include <fs/systemlog.h>

#include "nalUnits.h"
#include "vc1SimpleMain.h"
#include "vodCoreException.h"
#include "vod_common.h"
// ----------------------------------------------------------------------

using namespace std;

namespace
{
// FRAMERATENR 1..7, in frames per thousand seconds.
constexpr int kRateNumerators[8] = {0, 24000, 25000, 30000, 50000, 60000, 48000, 72000};
// FRAMERATEDR 1..2.
constexpr int kRateDenominators[3] = {0, 1000, 1001};
// ASPECT_RATIO 1..13; 0, 14 and 15 are not looked up here.
constexpr int kAspectRatios[14][2] = {{0, 1},   {1, 1},   {12, 11}, {10, 11}, {16, 11}, {40, 33}, {24, 11},
                                      {20, 11}, {32, 11}, {80, 33}, {18, 11}, {15, 11}, {64, 33}, {160, 99}};

// Coded size from a 12 bit field.
uint16_t codedSize(const unsigned value) { return static_cast<uint16_t>((value + 1) * 2); }
}  // namespace

uint8_t* Vc1Unit::findNextStartCode(uint8_t* begin, uint8_t* end)
{
    if (begin >= end || end - begin < 3)
        return end;
    uint8_t* const marker = findStartCodeMarker(begin, end);
    return marker != nullptr ? marker - 2 : end;
}

int64_t Vc1Unit::unescapeBuffer(uint8_t* data, const int64_t count)
{
    delete[] m_nalBuffer;
    m_nalBuffer = nullptr;
    m_nalBufferLen = 0;
    if (count <= 0)
        return 0;
    const std::vector<uint8_t> plain = vc1RemoveEmulationPrevention({data, static_cast<size_t>(count)});
    m_nalBuffer = new uint8_t[plain.size()];
    memcpy(m_nalBuffer, plain.data(), plain.size());
    m_nalBufferLen = plain.size();
    return static_cast<int64_t>(m_nalBufferLen);
}

// ---------------------------- Vc1Unit ------------------------------------------

void Vc1Unit::updateBits(const int bitOffset, const int bitLen, const int value) const
{
    // Writes through a scratch buffer and copies back only the bytes the field covers, so that the whole words the bit
    // writer stores stay inside the held bytes.
    uint8_t* ptr = bitReader.getBuffer() + bitOffset / 8;
    const int byteOffset = bitOffset % 8;
    const int endBitsPostfix = 8 - ((bitOffset + bitLen) % 8);
    const int touched = (byteOffset + bitLen + 7) / 8;
    if (bitOffset < 0 || bitLen <= 0 || bitLen > 32 || ptr < m_nalBuffer ||
        ptr + touched > m_nalBuffer + m_nalBufferLen)
        return;
    uint8_t scratch[16]{};
    memcpy(scratch, ptr, touched);
    BitStreamWriter bitWriter{};
    bitWriter.setBuffer(scratch, scratch + sizeof(scratch));

    if (byteOffset > 0)
    {
        const int prefix = scratch[0] >> (8 - byteOffset);
        bitWriter.putBits(byteOffset, prefix);
    }
    bitWriter.putBits(bitLen, value);

    if (endBitsPostfix < 8)
    {
        const int postfix = scratch[touched - 1] & (1 << endBitsPostfix) - 1;
        bitWriter.putBits(endBitsPostfix, postfix);
    }
    bitWriter.flushBits();
    memcpy(ptr, scratch, touched);
}

// ---------------------------- Vc1SequenceHeader ------------------------------------------

string Vc1SequenceHeader::getStreamDescr() const
{
    std::ostringstream rez;
    rez << "Profile: ";
    switch (profile)
    {
    case Vc1Profile::SIMPLE:
        rez << "Simple";
        break;
    case Vc1Profile::MAIN:
        rez << "Main";
        break;
    case Vc1Profile::COMPLEX:
        rez << "Complex";
        break;
    case Vc1Profile::ADVANCED:
        // level printed as a number, not as a character.
        rez << "Advanced@" << static_cast<int>(level);
        break;
    }

    rez << " Resolution: " << codedWidth << ':' << codedHeight;
    rez << (interlace ? 'i' : 'p') << "  ";
    rez << "Frame rate: ";
    const double fps = getFPS();
    if (fps != 0.0)
        rez << fps;
    else
        rez << "not found";
    return rez.str();
}

double Vc1SequenceHeader::getFPS() const
{
    if (rateNum == 0 || rateDen == 0)
        return 0;
    const double fps = rateDen / static_cast<double>(rateNum);
    return fps;
}

void Vc1SequenceHeader::setFPS(const double value)
{
    if (rateBitPos > 0)
    {
        int nr;
        const int time_scale = lround(value) * 1000;
        const int num_units_in_tick = lround(time_scale / value);
        if ((time_scale == 24000 || time_scale == 25000 || time_scale == 30000 || time_scale == 50000 ||
             time_scale == 60000) &&
            (num_units_in_tick == 1000 || num_units_in_tick == 1001))
        {
            rateDen = time_scale;
            rateNum = num_units_in_tick;
        }
        else
            THROW(ERR_VC1_ERR_FPS, "Can't overwrite stream fps. Non standard fps values not supported for VC-1 streams")

        switch (time_scale)
        {
        case 24000:
            nr = 1;
            break;
        case 25000:
            nr = 2;
            break;
        case 30000:
            nr = 3;
            break;
        case 50000:
            nr = 4;
            break;
        case 60000:
            nr = 5;
            break;
        default:
            THROW(ERR_VC1_ERR_FPS, "Can't overwrite stream fps. Non standard fps values not supported for VC-1 streams")
        }
        const int dr = (num_units_in_tick == 1000) ? 1 : 2;

        updateBits(rateBitPos, 8, nr);
        updateBits(rateBitPos + 8, 4, dr);
    }
}

int Vc1SequenceHeader::readSequence()
{
    if (m_nalBufferLen == 0)
        return NOT_ENOUGH_BUFFER;
    try
    {
        bitReader.setBuffer(m_nalBuffer, m_nalBuffer + m_nalBufferLen);
        ruleBroken = false;
        profile = static_cast<Vc1Profile>(bitReader.getBits(2));
        if (profile == Vc1Profile::ADVANCED)
            readAdvanced();
        else if (profile == Vc1Profile::COMPLEX)
            return readComplex();
        else
            return readSimpleMain();
        return 0;
    }
    catch (BitStreamException&)
    {
        return NOT_ENOUGH_BUFFER;
    }
}

// A field that breaks a rule is said and the header taken all the same, as it is enough to name the stream. It can also
// be a damaged header of an advanced profile stream (ruleBroken).
int Vc1SequenceHeader::readSimpleMain()
{
    const Vc1SimpleMainResult read = vc1ReadSimpleMainHeader({m_nalBuffer, m_nalBufferLen});
    if (read.isBroken(Vc1Field::Profile))
    {
        LTRACE(LT_ERROR, 0,
               "VC-1 sequence header: " << vc1BrokenFieldText(Vc1Field::Profile) << " ("
                                        << static_cast<int>(read.header.profile) << ")");
        return NALUnit::UNSUPPORTED_PARAM;
    }
    for (auto i = static_cast<uint8_t>(Vc1Field::Profile); i < static_cast<uint8_t>(Vc1Field::Count); ++i)
        if (const auto field = static_cast<Vc1Field>(i); read.isBroken(field))
        {
            LTRACE(LT_WARN, 0, "VC-1 sequence header: " << vc1BrokenFieldText(field));
            ruleBroken = true;
        }
    if (read.status == Vc1HeaderStatus::TooShort)  // a broken field tells that more data does not make it whole
        return ruleBroken ? NALUnit::UNSUPPORTED_PARAM : NOT_ENOUGH_BUFFER;
    rangered = read.header.rangeRed;
    finterpflag = read.header.fInterpFlag;
    maxBFramesField = read.header.maxBFrames;
    maxBFrames = vc1BFrameLimit(read.header.profile, maxBFramesField).value_or(0);
    return 0;
}

// The complex profile is not in the standard. Its header is taken as that of the main profile with a profile code of 2
// bits and without the two motion vector flags.
int Vc1SequenceHeader::readComplex()
{
    LTRACE(LT_WARN, 0, "VC-1 sequence header: complex profile streams are handled only in part");
    bitReader.skipBits(9);  // frame rate and bit rate for post processing, loop filter
    if (bitReader.getBit())
    {
        LTRACE(LT_WARN, 0, "VC-1 sequence header: " << vc1BrokenFieldText(Vc1Field::Reserved3));
    }
    bitReader.skipBit();  // multi-resolution
    const bool longHeader = !bitReader.getBit();
    if (longHeader)
    {
        LTRACE(LT_WARN, 0, "VC-1 sequence header: " << vc1BrokenFieldText(Vc1Field::Reserved4));
    }
    bitReader.skipBits(3);  // quantizer change, transform size
    if (bitReader.getBit())
    {
        LTRACE(LT_ERROR, 0, "VC-1 sequence header: " << vc1BrokenFieldText(Vc1Field::Reserved5));
        return NALUnit::UNSUPPORTED_PARAM;
    }
    bitReader.skipBits(2);  // overlap, sync markers
    rangered = bitReader.getBit();
    maxBFrames = maxBFramesField = static_cast<uint8_t>(bitReader.getBits(3));
    bitReader.skipBits(2);  // quantizer
    finterpflag = bitReader.getBit();
    if (!bitReader.getBit())
    {
        LTRACE(LT_WARN, 0, "VC-1 sequence header: " << vc1BrokenFieldText(Vc1Field::Reserved6));
    }
    if (longHeader)
        bitReader.skipBits(16);
    return 0;
}

void Vc1SequenceHeader::readAdvanced()
{
    level = static_cast<uint8_t>(bitReader.getBits(3));
    if (level >= 5)
    {
        LTRACE(LT_WARN, 0, "VC-1 sequence header: LEVEL " << static_cast<int>(level) << " is a reserved value");
    }
    bitReader.skipBits(11);  // colour difference format, quantized rates, post processing flag
    codedWidth = codedSize(bitReader.getBits(12));
    codedHeight = codedSize(bitReader.getBits(12));
    pulldown = bitReader.getBit();
    interlace = bitReader.getBit();
    tfcntrflag = bitReader.getBit();
    finterpflag = bitReader.getBit();
    bitReader.skipBit();
    psf = bitReader.getBit();
    maxBFrames = 7;

    if (bitReader.getBit())  // display extension
    {
        bitReader.skipBits(14);  // display width
        bitReader.skipBits(14);  // display height
        if (bitReader.getBit())  // aspect ratio flag
        {
            const unsigned aspect = bitReader.getBits(4);
            if (aspect >= 1 && aspect <= 13)
                sampleAspect = AVRational(kAspectRatios[aspect][0], kAspectRatios[aspect][1]);
            else if (aspect == 15)
            {
                const int horiz = static_cast<int>(bitReader.getBits(8));
                const int vert = static_cast<int>(bitReader.getBits(8));
                sampleAspect = AVRational(horiz, vert);
            }
        }
        if (bitReader.getBit())  // frame rate flag
        {
            if (bitReader.getBit())  // explicit frame rate
            {
                rateDen = static_cast<int>(bitReader.getBits(16)) + 1;
                rateNum = 32;
            }
            else
            {
                rateBitPos = bitReader.getBitsCount();
                const unsigned nr = bitReader.getBits(8);
                const unsigned dr = bitReader.getBits(4);
                if (nr >= 1 && nr <= 7 && dr >= 1 && dr <= 2)
                {
                    rateDen = kRateNumerators[nr];
                    rateNum = kRateDenominators[dr];
                }
                else
                {
                    LTRACE(LT_WARN, 0, "VC-1 sequence header: the frame rate code is not valid");
                }
            }
        }
        if (bitReader.getBit())  // colour format flag
            bitReader.skipBits(24);
    }

    hrdParamFlag = bitReader.getBit();
    if (hrdParamFlag)
    {
        hrdBuckets = static_cast<int>(bitReader.getBits(5));
        bitReader.skipBits(8);  // rate and buffer size exponents
        for (int i = 0; i < hrdBuckets; ++i) bitReader.skipBits(32);
    }
}

int Vc1SequenceHeader::readEntryPoint()
{
    if (m_nalBufferLen == 0)
        return NOT_ENOUGH_BUFFER;
    try
    {
        bitReader.setBuffer(m_nalBuffer, m_nalBuffer + m_nalBufferLen);
        bitReader.skipBits(6);
        const bool extendedMv = bitReader.getBit();
        bitReader.skipBits(6);
        if (hrdParamFlag)
            for (int i = 0; i < hrdBuckets; ++i) bitReader.skipBits(8);
        if (bitReader.getBit())  // coded size flag
        {
            codedWidth = codedSize(bitReader.getBits(12));
            codedHeight = codedSize(bitReader.getBits(12));
        }
        if (extendedMv)
            bitReader.skipBit();
        if (bitReader.getBit())  // luma range mapping
            bitReader.skipBits(3);
        if (bitReader.getBit())  // chroma range mapping
            bitReader.skipBits(3);
        return 0;
    }
    catch (BitStreamException&)
    {
        return NOT_ENOUGH_BUFFER;
    }
}

// ---------------------------- Vc1FrameHeader ------------------------------------------

int Vc1FrameHeader::readFrame(const Vc1SequenceHeader& seq, uint8_t* begin, const uint8_t* end)
{
    if (begin >= end)
        return NOT_ENOUGH_BUFFER;
    try
    {
        bitReader.setBuffer(begin, end);
        if (seq.profile < Vc1Profile::ADVANCED)
            readSimpleMain(seq);
        else
            readAdvanced(seq);
        return 0;
    }
    catch (BitStreamException&)
    {
        return NOT_ENOUGH_BUFFER;
    }
}

void Vc1FrameHeader::readSimpleMain(const Vc1SequenceHeader& seq)
{
    if (seq.finterpflag)
        bitReader.skipBit();  // INTERPFRM
    bitReader.skipBits(2);    // FRMCNT
    if (seq.rangered)
        bitReader.skipBit();  // RANGEREDFRM
    if (bitReader.getBit())
        picType = Vc1PicType::P_TYPE;
    else if (seq.maxBFramesField == 0)
        picType = Vc1PicType::I_TYPE;
    else
        picType = bitReader.getBit() ? Vc1PicType::I_TYPE : Vc1PicType::B_TYPE;
}

void Vc1FrameHeader::readAdvanced(const Vc1SequenceHeader& seq)
{
    if (!seq.interlace)
        fcm = 0;
    else if (!bitReader.getBit())
        fcm = 0;
    else
        fcm = bitReader.getBit() ? 2 : 1;

    if (fcm == 2)
    {
        // Type of the first field.
        static constexpr Vc1PicType firstField[8] = {Vc1PicType::I_TYPE,  Vc1PicType::I_TYPE, Vc1PicType::P_TYPE,
                                                     Vc1PicType::P_TYPE,  Vc1PicType::B_TYPE, Vc1PicType::B_TYPE,
                                                     Vc1PicType::BI_TYPE, Vc1PicType::BI_TYPE};
        picType = firstField[bitReader.getBits(3)];
    }
    else
    {
        // Variable length code: 0 P, 10 B, 110 I, 1110 BI, 1111 skipped (taken as P).
        static constexpr Vc1PicType byOnes[5] = {Vc1PicType::P_TYPE, Vc1PicType::B_TYPE, Vc1PicType::I_TYPE,
                                                 Vc1PicType::BI_TYPE, Vc1PicType::P_TYPE};
        int ones = 0;
        while (ones < 4 && bitReader.getBit()) ++ones;
        picType = byOnes[ones];
    }

    if (seq.tfcntrflag)
        bitReader.skipBits(8);  // TFCNTR

    if (seq.pulldown)
    {
        pulldownBitPos = bitReader.getBitsCount();
        if (!seq.interlace || seq.psf)
            rptfrm = static_cast<uint8_t>(bitReader.getBits(2));
        else
        {
            tff = bitReader.getBit();
            rff = bitReader.getBit();
        }
    }
}
