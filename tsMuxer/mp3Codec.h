// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MP3_CODEC_H_
#define MP3_CODEC_H_

#include <cstdint>

// Reads the four-byte frame header of MPEG audio (Layer I, II and III; MPEG-1, MPEG-2 and MPEG-2.5).
class MpegAudioHeaderParser
{
   public:
    MpegAudioHeaderParser();

    // First position from start at which a frame header is found and confirmed, or nullptr.
    static uint8_t* locateFrame(uint8_t* start, const uint8_t* end);
    // Frame length in bytes given by the header at p, or 0 when the header gives none.
    static int lengthFromHeader(const uint8_t* p, const uint8_t* end);
    // Frame length in bytes of the header at frame, or 0; stores what the header tells in the fields below.
    int parseFrame(uint8_t* frame, const uint8_t* end);

   protected:
    int m_mpaBitRate;
    int m_mpaSampleRate;
    int m_mpaChannels;
    int8_t m_mpaLayer;
    int m_mpaFrameSamples;
};

#endif
