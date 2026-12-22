// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#ifndef MP4_BOX_EXTENT_H_
#define MP4_BOX_EXTENT_H_

#include <algorithm>
#include <cstdint>
#include <optional>

// Where a box of an MP4 or MOV file begins and ends. All positions count from the first byte of the data;
// an "end" is the position of the first byte that is no longer inside.
struct Mp4BoxExtent
{
    // false: there is no box here, and the walk of this level ends. All other members are 0 or false then.
    bool isBox = false;

    // First byte after the header, and the end of the box, cut to its parent and to the data.
    // Both are the same for a box that is only its header.
    uint64_t payload = 0;
    uint64_t end = 0;

    // true: the size the box gives itself runs past the end of the data. statedSize is that size, header included,
    // and missing says how many of those bytes the data does not hold. Both are 0 otherwise.
    bool pastData = false;
    uint64_t statedSize = 0;
    uint64_t missing = 0;
};

// Bytes of a box header with this 32-bit size field: 4 of size, 4 of type and, for a size field of 1, 8 of 64-bit size.
constexpr uint64_t mp4BoxHeaderSize(const uint32_t size32) noexcept { return size32 == 1 ? 16 : 8; }

// boxStart   first byte of the box
// size32     the 32-bit size field
// size64     the 64-bit size; looked at only if size32 is 1 and the whole header lies inside the parent and the data,
//            so a caller that can not read it may give any value
// parentEnd  end of the box around this one, nothing at top level
// dataEnd    end of the data
constexpr Mp4BoxExtent mp4BoxExtent(const uint64_t boxStart, const uint32_t size32, const uint64_t size64,
                                    const std::optional<uint64_t> parentEnd, const uint64_t dataEnd) noexcept
{
    // Every comparison below is between numbers of bytes counted from boxStart. Nothing is added to a position before
    // it is known to stay at or below levelEnd, so no sum can overflow.
    const uint64_t levelEnd = parentEnd ? (std::min)(*parentEnd, dataEnd) : dataEnd;
    const uint64_t headerSize = mp4BoxHeaderSize(size32);
    if (boxStart > levelEnd || levelEnd - boxStart < headerSize)
        return {};

    Mp4BoxExtent extent;
    extent.isBox = true;
    extent.payload = boxStart + headerSize;
    extent.end = levelEnd;

    // A size field of 0: the box takes all that is left of this level.
    if (size32 == 0)
        return extent;

    const uint64_t statedSize = size32 == 1 ? size64 : size32;
    if (statedSize < headerSize)
        return {};

    const uint64_t dataLeft = dataEnd - boxStart;
    if (statedSize > dataLeft)
    {
        extent.pastData = true;
        extent.statedSize = statedSize;
        extent.missing = statedSize - dataLeft;
    }
    if (statedSize < levelEnd - boxStart)
        extent.end = boxStart + statedSize;
    return extent;
}

#endif  // MP4_BOX_EXTENT_H_
