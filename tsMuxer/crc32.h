// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef TSMUXER_SECTION_CRC_H
#define TSMUXER_SECTION_CRC_H

// Lookup table for the CRC-32 with generator 0x04C11DB7, bits taken most significant first.
// Entry i is the register value after shifting (i << 24) eight times through the generator, starting from 0.
struct SectionCrcTable
{
    uint32_t entry[256];

    constexpr SectionCrcTable() : entry()
    {
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t reg = i << 24;
            for (int bit = 0; bit < 8; ++bit)
            {
                reg = (reg & 0x80000000u) ? (reg << 1) ^ 0x04C11DB7u : (reg << 1);
            }
            entry[i] = reg;
        }
    }
};

static constexpr SectionCrcTable sectionCrcTable{};

static_assert(sectionCrcTable.entry[0] == 0x00000000u, "CRC table entry 0");
static_assert(sectionCrcTable.entry[1] == 0x04C11DB7u, "CRC table entry 1");
static_assert(sectionCrcTable.entry[128] == 0x690CE0EEu, "CRC table entry 128");
static_assert(sectionCrcTable.entry[255] == 0xB1F740B4u, "CRC table entry 255");

// Returns the CRC-32 of count bytes at data. The register starts at 0xFFFFFFFF, or at start when start is not 0.
// No bit reflection and no final XOR. Over a run followed by its own CRC (most significant byte first) the result is 0.
// With count 0 the data pointer is not read.
static uint32_t calculateCRC32(const uint8_t* data, uint64_t count, uint32_t start = 0)
{
    uint32_t reg = start != 0 ? start : 0xFFFFFFFFu;
    for (uint64_t i = 0; i < count; ++i)
    {
        reg = (reg << 8) ^ sectionCrcTable.entry[(reg >> 24) ^ data[i]];
    }
    return reg;
}
#endif
