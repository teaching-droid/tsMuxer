// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef DVB_SUB_STREAM_READER_
#define DVB_SUB_STREAM_READER_

#include "simplePacketizerReader.h"

class DVBSubStreamReader final : public SimplePacketizerReader
{
   public:
    DVBSubStreamReader() = default;
    int getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) override;

   protected:
    int getHeaderLen() override { return 10; }
    uint8_t* findFrame(uint8_t* buff, uint8_t* end) override;
    int decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes) override;
    double getFrameDuration() override;
    const CodecInfo& getCodecInfo() override { return dvbSubCodecInfo; }
    const std::string getStreamInfo() override;
    static void setStreamType(int streamType) {}
    uint8_t getChannels() override { return 6; }  // fake. need refactor this class
    int getFreq() override { return 48000; }      // fake. need refactor this class
};

#endif
