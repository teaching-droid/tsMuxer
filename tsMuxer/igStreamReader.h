// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef IG_STREAM_READER_H_
#define IG_STREAM_READER_H_

#include <string>
#include <vector>

#include "abstractStreamReader.h"
#include "avCodecs.h"
#include "avPacket.h"

// Passes each record's segment on unchanged, one to a packet, with the record's two times.
class IGStreamReader final : public AbstractStreamReader
{
   public:
    // the times of a file, in the internal clock
    struct FileTimes
    {
        int64_t firstDecode = 0;  // of the first record, the smallest decoding time of the file
        int64_t lastPresent = 0;  // the largest presentation time of the file
    };

    IGStreamReader() = default;
    int readPacket(MediaPacket& avPacket) override;
    int flushPacket(MediaPacket& avPacket) override;
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;
    int64_t getProcessedSize() override { return m_processedSize; }
    const CodecInfo& getCodecInfo() override { return igsCodecInfo; }
    // --demux: the marker and the two times in front of each segment
    int writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                          PriorityDataInfo* priorityData) override;
    // the segments read
    [[nodiscard]] int64_t getDeliveredFrames() const override { return m_segments; }
    // the data begins with a valid record
    static CheckStreamRez checkStream(const uint8_t* buffer, int len);
    // Reads the file once from end to end and refuses one that is not made of whole, valid records
    static FileTimes checkFile(const std::string& fileName);
    void setFileTimes(const FileTimes& times) { m_fileTimes = times; }
    [[nodiscard]] const FileTimes& getFileTimes() const { return m_fileTimes; }

   private:
    void emptyPacket(MediaPacket& avPacket);
    int needMore();

    std::vector<uint8_t> m_tmpBuffer;
    int64_t m_processedSize = 0;
    int64_t m_segments = 0;
    int64_t m_pts = 0;
    int64_t m_dts = 0;
    bool m_timesGiven = false;  // of the record that comes next
    FileTimes m_fileTimes;
};

#endif  // IG_STREAM_READER_H_
