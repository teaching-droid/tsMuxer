// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "dvbSubStreamReader.h"

int DVBSubStreamReader::getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) { return 0; }

// The answer is the place given itself. There is no frame to find at the end of the data (see frameChainBreak).
uint8_t* DVBSubStreamReader::findFrame(uint8_t* buff, uint8_t* end)
{
    if (buff == nullptr || buff >= end)
        return nullptr;
    return buff;
}

int DVBSubStreamReader::decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes)
{
    skipBytes = 0;
    skipBeforeBytes = 0;
    return 0;
}

double DVBSubStreamReader::getFrameDuration() { return 0.0; }

const std::string DVBSubStreamReader::getStreamInfo() { return "Subpicture"; }
