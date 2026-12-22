// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#ifndef MP4_ESDS_H_
#define MP4_ESDS_H_

#include <cstddef>
#include <cstdint>

// What the elementary stream descriptor of an 'esds' box says about its stream.
struct Mp4Esds
{
    // A decoder configuration was found, with the object type it names.
    bool hasConfig = false;
    uint8_t objectType = 0;

    // Decoder specific information follows. specificLength is the length it gives itself, specificOffset the place of
    // its first byte counted from the start of the payload, specificHeld how many of its bytes the payload holds.
    // specificHeld is never larger than specificLength; it is smaller where the length runs past the payload.
    bool hasSpecificInfo = false;
    uint32_t specificLength = 0;
    size_t specificOffset = 0;
    size_t specificHeld = 0;

    // The payload ends inside the descriptors looked for: by their lengths more of them would follow.
    bool endsInside = false;
};

// payload is what follows the header of the 'esds' box, version and flags first. Only its length bytes are read.
Mp4Esds readMp4Esds(const uint8_t* payload, size_t length) noexcept;

#endif  // MP4_ESDS_H_
