// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "ioContextDemuxer.h"

#include <types/types.h>
#include <cmath>

#include "abstractStreamReader.h"
#include "vodCoreException.h"

using namespace std;

namespace
{
// Fraction of a value whose exponent field is zero: the field is read as a leading 1 with the lowest exponent, which
// needs one bit more than the format holds, so the stored fraction is (leading 1 + fraction) / 2, rounded half to
// even. A carry out of the fraction lands in the exponent field, which gives the smallest normal number.
template <typename T>
T halveRoundEven(const T leadingOne, const T fraction)
{
    const T sum = leadingOne + fraction;
    T half = sum >> 1;
    if ((sum & 1) && (half & 1))
        ++half;
    return half;
}

// Asks the reader for its next block (waiting for it) and points the window at the block's data. Tells the reader the
// bytes are taken only when there are some and the result code is 0. Returns the number of bytes in the block.
uint32_t refillWindow(AbstractReader* reader, const int readerID, uint8_t*& windowStart, uint8_t*& windowEnd, int& rez)
{
    uint32_t readCnt = 0;
    rez = 0;
    uint8_t* block = reader->readBlock(readerID, readCnt, rez);
    if (readCnt > 0 && rez == 0)
        reader->notify(readerID, readCnt);
    if (block)
    {
        windowStart = block + TS_FRAME_SIZE;
        windowEnd = windowStart + readCnt;
    }
    else
    {
        windowStart = windowEnd = nullptr;
    }
    return readCnt;
}
}  // namespace

/////////////////////////////////////

// The sign is dropped, a NaN reads as 0, an infinity as +Inf, and an exponent field of zero as if the number had a
// leading 1 with the lowest exponent (so zero reads as 2^-1023).
double doubleFromBits(const uint64_t bits)
{
    constexpr uint64_t fractionMask = (1ULL << 52) - 1;
    constexpr uint64_t exponentMask = 0x7FFULL << 52;
    const uint64_t exponent = bits & exponentMask;
    const uint64_t fraction = bits & fractionMask;

    uint64_t out;
    if (exponent == exponentMask)
        out = fraction ? 0 : exponentMask;
    else if (exponent == 0)
        out = halveRoundEven<uint64_t>(1ULL << 52, fraction);
    else
        out = exponent | fraction;

    double result;
    memcpy(&result, &out, sizeof(result));
    return result;
}

// The same rules for a 32-bit float (zero reads as 2^-127).
float floatFromBits(const uint32_t bits)
{
    constexpr uint32_t fractionMask = (1U << 23) - 1;
    constexpr uint32_t exponentMask = 0xFFU << 23;
    const uint32_t exponent = bits & exponentMask;
    const uint32_t fraction = bits & fractionMask;

    uint32_t out;
    if (exponent == exponentMask)
        out = fraction ? 0 : exponentMask;
    else if (exponent == 0)
        out = halveRoundEven<uint32_t>(1U << 23, fraction);
    else
        out = exponent | fraction;

    float result;
    memcpy(&result, &out, sizeof(result));
    return result;
}

IOContextDemuxer::IOContextDemuxer(const BufferedReaderManager& readManager)
    : tracks(), m_readManager(readManager), m_lastReadRez(0)
{
    m_lastProcessedBytes = 0;
    m_bufferedReader = m_readManager.getReader("");
    m_readerID = m_bufferedReader->createReader(TS_FRAME_SIZE);
    m_curPos = m_bufEnd = nullptr;
    m_processedBytes = 0;
    m_isEOF = false;
    num_tracks = 0;
}

IOContextDemuxer::~IOContextDemuxer() { m_bufferedReader->deleteReader(m_readerID); }

int IOContextDemuxer::readByte()
{
    if (m_curPos < m_bufEnd)
    {
        ++m_processedBytes;
        return *m_curPos++;
    }
    if (m_memoryOnly)
    {
        m_isEOF = true;
        return 0;
    }
    if (refillWindow(m_bufferedReader, m_readerID, m_curPos, m_bufEnd, m_lastReadRez) == 0)
    {
        m_isEOF = true;
        return 0;
    }
    ++m_processedBytes;
    return *m_curPos++;
}

uint16_t IOContextDemuxer::readBE16()
{
    unsigned int value = static_cast<unsigned int>(readByte()) << 8;
    value |= static_cast<unsigned int>(readByte());
    return static_cast<uint16_t>(value);
}

int IOContextDemuxer::readBE24()
{
    int value = readByte() << 16;
    value |= readByte() << 8;
    value |= readByte();
    return value;
}

unsigned int IOContextDemuxer::readBE32()
{
    unsigned int value = 0;
    for (int i = 0; i < 4; ++i) value = (value << 8) | static_cast<unsigned int>(readByte());
    return value;
}

int64_t IOContextDemuxer::readBE64()
{
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value = (value << 8) | static_cast<uint64_t>(readByte());
    return static_cast<int64_t>(value);
}

bool IOContextDemuxer::seekTo(const int64_t offset)
{
    m_curPos = m_bufEnd = nullptr;
    m_isEOF = false;
    m_processedBytes = offset;
    return dynamic_cast<BufferedFileReader*>(m_bufferedReader)->gotoByte(m_readerID, offset);
}

unsigned IOContextDemuxer::readInto(uint8_t* dest, const unsigned size)
{
    unsigned done = 0;
    int rez = 0;
    while (done < size)
    {
        if (m_curPos < m_bufEnd)
        {
            const auto held = static_cast<uint64_t>(m_bufEnd - m_curPos);
            const unsigned part = held < size - done ? static_cast<unsigned>(held) : size - done;
            memcpy(dest + done, m_curPos, part);
            m_curPos += part;
            done += part;
        }
        else if (m_memoryOnly || refillWindow(m_bufferedReader, m_readerID, m_curPos, m_bufEnd, rez) == 0)
        {
            break;
        }
    }
    m_processedBytes += done;
    return done;
}

void IOContextDemuxer::skipAhead(const uint64_t size)
{
    uint64_t done = 0;
    int rez = 0;
    while (done < size)
    {
        if (m_curPos < m_bufEnd)
        {
            const auto held = static_cast<uint64_t>(m_bufEnd - m_curPos);
            const uint64_t part = held < size - done ? held : size - done;
            m_curPos += part;
            done += part;
        }
        else if (m_memoryOnly || refillWindow(m_bufferedReader, m_readerID, m_curPos, m_bufEnd, rez) == 0)
        {
            break;
        }
    }
    m_processedBytes += static_cast<int64_t>(done);
}

void IOContextDemuxer::setFileIterator(FileNameIterator* itr)
{
    const auto br = dynamic_cast<BufferedReader*>(m_bufferedReader);
    if (br)
        br->setFileIterator(itr, m_readerID);
    else if (itr != nullptr)
        THROW(ERR_SOURCE, "Can not set file iterator. Reader does not support bufferedReader interface.")
}

int64_t IOContextDemuxer::getDemuxedSize() { return 0; }

unsigned int IOContextDemuxer::readLE16()
{
    unsigned int value = static_cast<unsigned int>(readByte());
    value |= static_cast<unsigned int>(readByte()) << 8;
    return value;
}

unsigned int IOContextDemuxer::readLE32()
{
    unsigned int value = readLE16();
    value |= readLE16() << 16;
    return value;
}
