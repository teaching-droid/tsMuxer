// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#include "bufferedReader.h"

#include <fs/nameAlias.h>
#include <fs/systemlog.h>

#include "abstractReader.h"
#include "vod_common.h"

#ifndef NO_ERROR
#define NO_ERROR 0
#endif

using namespace std;

int BufferedReader::m_newReaderID = 0;
std::mutex BufferedReader::m_genReaderMtx;
static constexpr unsigned QUEUE_MAX_SIZE = 4096;

BufferedReader::BufferedReader(const uint32_t blockSize, const uint32_t allocSize, const uint32_t prereadThreshold)
    : m_started(false), m_terminated(false), m_readQueue(QUEUE_MAX_SIZE), m_id(0)
{
    // size of the blocks being read
    m_blockSize = blockSize;
    // size of the memory reserved per-block (can exceed the block size, in which case the rest of the memory can be
    // used by the user)
    m_allocSize = allocSize ? allocSize : blockSize;
    // data preread threshold
    m_prereadThreshold = prereadThreshold ? prereadThreshold : m_blockSize / 2;
}

ReaderData* BufferedReader::getReader(const int readerID)
{
    std::lock_guard lock(m_readersMtx);
    const auto itr = m_readers.find(readerID);
    return itr != m_readers.end() ? itr->second : nullptr;
}

bool BufferedReader::seek(const int readerID, const int64_t offset)
{
    const auto itr = m_readers.find(readerID);
    if (itr != m_readers.end())
    {
        ReaderData* data = itr->second;
        return data->incSeek(offset);
    }
    return false;
}

bool BufferedReader::incSeek(const int readerID, const int64_t offset)
{
    std::lock_guard lock(m_readersMtx);
    const auto itr = m_readers.find(readerID);
    if (itr != m_readers.end())
    {
        ReaderData* data = itr->second;
        const bool rez = data->incSeek(offset);
        if (rez)
        {
            data->m_eof = false;
            data->m_notified = false;
        }
        return rez;
    }
    return false;
}

// The thread ends before the destructors start: they change the table of virtual functions, which the thread reads when
// it starts, and only the end of the thread puts that read before them.
void BufferedReader::stop()
{
    if (!m_started)
        return;
    terminate();
    m_readQueue.push(0);
    join();
    // A reader used after this (the report of a job lists its sources once more) starts the thread again. The requests
    // the thread did not get to are taken back: a block a reader asked for is asked for again.
    while (!m_readQueue.empty()) m_readQueue.pop();
    std::lock_guard lock(m_readersMtx);
    for (auto itr = m_readers.begin(); itr != m_readers.end();)
    {
        ReaderData* data = itr->second;
        if (data->m_atQueue > 0)
        {
            data->m_atQueue = 0;
            data->m_notified = false;
        }
        if (data->m_deleted)
        {
            delete data;
            itr = m_readers.erase(itr);
        }
        else
            ++itr;
    }
    m_started = false;
    m_terminated = false;
}

// under m_readersMtx
void BufferedReader::start()
{
    if (m_started)
        return;
    run(this);
    m_started = true;
}

BufferedReader::~BufferedReader()
{
    stop();
    for (const auto& m_reader : m_readers)
    {
        const ReaderData* pData = m_reader.second;
        delete pData;
    }
}

int BufferedReader::createNewReaderID()
{
    m_genReaderMtx.lock();
    const int rez = ++m_newReaderID;
    m_genReaderMtx.unlock();
    return rez;
}

int BufferedReader::createReader(const int readBuffOffset)
{
    ReaderData* data = intCreateReader();

    data->m_blockSize = m_blockSize;
    data->m_allocSize = m_allocSize;

    data->m_readOffset = readBuffOffset;

    data->m_firstBlock = true;
    data->m_lastBlock = false;

    std::lock_guard lock(m_readersMtx);
    const int newReaderID = createNewReaderID();
    m_readers[newReaderID] = data;
    size_t rSize = m_readers.size();
    start();
    LTRACE(LT_INFO, 0, "Reader #" << m_id << ". Start new stream " << newReaderID << ". stream(s): " << rSize);

    return newReaderID;
}

void BufferedReader::deleteReader(const int readerID)
{
    // The reading thread may be inside this reader's block right now, using its file iterator, which the caller frees
    // once this returns: a refused join freed it while the next part was being opened. The block in hand ends first.
    std::lock_guard busy(m_processMtx);
    {
        std::lock_guard lock(m_readersMtx);
        const auto iterator = m_readers.find(readerID);
        if (iterator == m_readers.end())
            return;
        ReaderData* data = iterator->second;
        if (data->m_atQueue > 0)
            data->m_deleted = true;  // There are requests in the queue for reading into this structure.
        else
        {
            delete iterator->second;  // No outstanding requests for reading in the queue. Delete immediately.
            m_readers.erase(iterator);
        }
    }
}

uint8_t* BufferedReader::readBlock(const int readerID, uint32_t& readCnt, int& rez, bool* firstBlockVar)
{
    ReaderData* data;
    {
        std::lock_guard lock(m_readersMtx);
        const auto itr = m_readers.find(readerID);
        if (itr != m_readers.end())
        {
            data = itr->second;
            if (!data->m_nextBlockSize && !data->m_notified)
            {  // No fragments of this block found, and no requests for reading this block
                start();
                data->m_notified = true;
                data->m_atQueue++;
                m_readQueue.push(readerID);
            }
        }
        else
        {
            rez = UNKNOWN_READERID;
            readCnt = 0;
            return nullptr;
        }
    }

    // The block is taken under the lock the reading thread hands it over under, also when it is there already. Taken
    // without it when it was ready, nothing ordered the bytes of the block, its size and the end flag before they were
    // read here: a processor that reorders stores (ARM) can show the size before the bytes. The buffer index is changed
    // under it as well, as the reading thread reads it to know which buffer to fill.
    uint8_t prevIndex;
    {
        std::unique_lock lk(m_readMtx);
        m_readCond.wait(lk, [data] { return data->m_nextBlockSize != 0 || data->m_eof; });
        const int size = data->m_nextBlockSize;
        readCnt = size >= 0 ? size : 0;
        rez = data->m_eof ? DATA_EOF : NO_ERROR;
        prevIndex = data->m_bufferIndex;
        data->m_bufferIndex = 1 - data->m_bufferIndex;
        data->m_nextBlockSize = 0;
        if (firstBlockVar)
            *firstBlockVar = data->m_firstBlock;
    }
    data->m_notified = false;
    return data->m_nextBlock[prevIndex];
}

void BufferedReader::terminate()
{
    m_terminated = true;
    // join();
}

void BufferedReader::notify(const int readerID, const uint32_t dataReaded)
{
    ReaderData* data = getReader(readerID);
    if (data == nullptr)
        return;
    if (dataReaded >= m_prereadThreshold && !data->m_notified)
    {
        std::lock_guard lock(m_readersMtx);
        start();
        data->m_notified = true;
        data->m_atQueue++;
        m_readQueue.push(readerID);
    }
}

uint32_t BufferedReader::getReaderCount()
{
    std::lock_guard lock(m_readersMtx);
    return static_cast<uint32_t>(m_readers.size());
}

void BufferedReader::thread_main()
{
    try
    {
        while (!m_terminated)
        {
            const int readerID = m_readQueue.pop();
            if (m_terminated)
            {
                break;
            }
            ReaderData* data = getReader(readerID);
            if (data)
            {
                uint8_t* buffer;
                {
                    std::lock_guard lk(m_readMtx);  // the index is changed under it by readBlock
                    buffer = data->m_nextBlock[data->m_bufferIndex] + data->m_readOffset;
                }
                // Held while this reader's block is read, which may use its file iterator: deleteReader waits for it.
                std::unique_lock busy(m_processMtx);
                if (!data->m_deleted)
                {
                    // ** THE END IS TOLD WITH THE LAST BLOCK. ** It was set before the size of the last, short block of a
                    // join was: a readBlock that looked in between took the end with no data, and the block was lost.
                    bool atEnd = false;
                    int bytesReaded = data->readBlock(buffer, data->m_blockSize);
                    if (data->m_lastBlock)
                    {
                        data->m_lastBlock = false;
                        data->m_firstBlock = true;
                    }
                    else if (data->m_firstBlock)
                    {
                        data->m_firstBlock = false;
                    }

                    if (bytesReaded <= 0 || (bytesReaded < static_cast<int>(data->m_blockSize) && data->itr))
                    {
                        // A read the system refused ends the reading: the job ends with an error (failedReads), and
                        // the hours the next parts of a join take are not spent on it
                        if (data->itr && !data->readFailed())
                        {
                            std::string nextFileName = data->itr->getNextName();
                            // The next part may be the same file again ("a.mkv"+"a.mkv"): it is opened again
                            // and read from its start. A name equal to the current one used to be taken for no
                            // next part at all, and the second pass was never read.
                            {
                                data->closeStream();
                                data->m_streamName = nextFileName;
                                if (!data->m_streamName.empty() && data->openStream())
                                {
                                    LTRACE(LT_DEBUG, 0, "Join: the next file, " << nextFileName << ", is opened");
                                    if (bytesReaded == 0)
                                    {
                                        // data->m_nextFileInfo = NEXT_FILE_FIRST_BLOCK;
                                        data->m_firstBlock = true;
                                        bytesReaded = data->readBlock(buffer, m_blockSize);

                                        // ** ONE STEP WAS NOT ENOUGH, AND THE REST OF THE JOIN WAS
                                        // THROWN AWAY IN SILENCE. **
                                        //
                                        // This branch is reached only when the previous part ended
                                        // EXACTLY on a read block boundary, because that is what
                                        // makes the following read return nothing at all. It opened
                                        // the next part and then, if THAT part did not fill a block,
                                        // declared the whole list finished. A part shorter than one
                                        // block, or an empty one, therefore ended the join and every
                                        // part after it was never opened.
                                        //
                                        // Measured on three parts of one AC-3 stream cut on frame
                                        // boundaries, so the truth is arithmetic: 20,035,292 bytes
                                        // went in and 2,097,152 came out, at exit 0 with no warning.
                                        // Two parts were unaffected, which is why this survived.
                                        //
                                        // An empty part must be stepped over rather than believed,
                                        // and a short one only means the block could not be filled,
                                        // not that the list has ended.
                                        while (bytesReaded == 0 && data->itr)
                                        {
                                            const std::string moreName = data->itr->getNextName();
                                            if (moreName.empty())
                                                break;
                                            data->closeStream();
                                            data->m_streamName = moreName;
                                            if (!data->openStream())
                                            {
                                                failedReads::note(moreName + " cannot be opened");
                                                break;
                                            }
                                            bytesReaded = data->readBlock(buffer, m_blockSize);
                                        }

                                        if (bytesReaded == 0)
                                        {
                                            atEnd = true;
                                            data->m_lastBlock = true;
                                        }
                                        else if (bytesReaded < static_cast<int>(m_blockSize))
                                        {
                                            // More parts may follow. The next pass reads nothing
                                            // from this one and takes the branch above, which either
                                            // opens the part after it or ends the list properly.
                                            data->m_lastBlock = true;
                                        }
                                    }
                                    else
                                    {
                                        data->m_lastBlock = true;
                                    }
                                }
                                else
                                {
                                    // the parts were all there when the job began
                                    if (!data->m_streamName.empty())
                                        failedReads::note(data->m_streamName + " cannot be opened");
                                    atEnd = true;
                                }
                            }
                        }
                        else
                        {
                            atEnd = true;
                        }
                    }

                    data->m_blockSize = m_blockSize;
                    if (bytesReaded == 0)
                    {
                        atEnd = true;
                    }

                    {
                        std::lock_guard lk(m_readMtx);
                        if (atEnd)
                            data->m_eof = true;
                        data->m_nextBlockSize = bytesReaded;
                        m_readCond.notify_one();
                    }
                }
                busy.unlock();

                {
                    std::lock_guard lock(m_readersMtx);
                    data->m_atQueue--;
                    if (data->m_deleted && data->m_atQueue == 0)
                    {
                        delete data;
                        m_readers.erase(readerID);
                    }
                }
            }
        }
    }
    catch (std::exception& e)
    {
        LTRACE(LT_ERROR, 0, "BufferedReader::thread_main() throws exception: " << e.what());
    }
    catch (...)
    {
        LTRACE(LT_ERROR, 0, "BufferedReader::thread_main() throws unknown exception");
    }
}

void BufferedReader::setFileIterator(FileNameIterator* itr, const int readerID)
{
    assert(readerID != -1);
    std::lock_guard lock(m_readersMtx);
    const auto reader = m_readers.find(readerID);
    if (reader != m_readers.end())
        reader->second->itr = itr;
}

bool BufferedReader::readFailed(const int readerID)
{
    std::lock_guard lock(m_readersMtx);
    const auto reader = m_readers.find(readerID);
    return reader != m_readers.end() && reader->second->readFailed();
}
