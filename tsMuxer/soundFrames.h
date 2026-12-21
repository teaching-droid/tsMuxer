// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef SOUND_FRAMES_H_
#define SOUND_FRAMES_H_

#include <array>
#include <cstddef>
#include <cstdint>

// ** HOW MUCH SOUND A PES HOLDS. ** A PES of a transport stream may hold as many frames as fit a size, so quiet sound
// steps further from PES to PES than loud sound does, without a pause. This counts how long the frames are that begin
// in the data of a track, by their headers alone: AAC in ADTS, MPEG audio, AC-3, E-AC-3, DTS with a core and TrueHD.
class SoundFrames
{
   public:
    enum class Codec
    {
        Other,  // not counted
        Adts,
        Mpeg,
        Ac3,  // and E-AC-3
        Dts,
        TrueHd
    };

    void take(Codec codec, const uint8_t* data, size_t size);
    // Data of the track is missing here: the frames are looked for anew, and what the PES holds is not known
    void lose();
    // How long the frames that began since the last call are, in 90 kHz ticks; 0 where that is not known
    int64_t length();
    // The same where data is missing in between, before lose: those of the frames that were found
    int64_t found();
    // The last frame that plays by itself (0: none yet)
    [[nodiscard]] int64_t frame() const { return static_cast<int64_t>(m_last); }

   private:
    // enough of a frame to tell its size and how long it plays
    static constexpr size_t HEAD = 12;
    struct Frame
    {
        size_t bytes = 0;
        double ticks = 0;  // 0: it plays with the frame before it
    };
    bool read(Codec codec, Frame& frame);

    std::array<uint8_t, HEAD> m_head{};
    size_t m_headSize = 0;
    size_t m_left = 0;        // of the frame being passed
    bool m_searching = true;  // for the start of a frame
    bool m_started = false;   // a frame was found
    bool m_unknown = false;   // since the last call
    bool m_off = false;       // data of two codecs in one track
    double m_ticks = 0;       // since the last call
    double m_last = 0;        // the last frame that plays by itself
    double m_ahead = 0;       // counted for a frame whose header was cut by the end of the PES
    double m_unitTicks = 0;   // TrueHD: an access unit
};

#endif  // SOUND_FRAMES_H_
