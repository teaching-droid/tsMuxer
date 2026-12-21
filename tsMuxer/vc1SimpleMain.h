// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#ifndef VC1_SIMPLE_MAIN_H_
#define VC1_SIMPLE_MAIN_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// Gives the data without its emulation prevention bytes: each 0x03 that directly follows two zero bytes of the input
// is left out, wherever it stands, also as the last byte. All other bytes are kept, zero bytes at the end included.
[[nodiscard]] std::vector<uint8_t> vc1RemoveEmulationPrevention(std::span<const uint8_t> data);

// The fields of the simple and main profile sequence header, in the order in which they are stored.
enum class Vc1Field : uint8_t
{
    Profile,
    FrmrtqPostproc,
    BitrtqPostproc,
    LoopFilter,
    Reserved3,
    MultiRes,
    Reserved4,
    FastUvMc,
    ExtendedMv,
    DQuant,
    VsTransform,
    Reserved5,
    Overlap,
    SyncMarker,
    RangeRed,
    MaxBFrames,
    Quantizer,
    FInterpFlag,
    Reserved6,
    Count
};

struct Vc1SimpleMainHeader
{
    static constexpr uint8_t PROFILE_SIMPLE = 0;
    static constexpr uint8_t PROFILE_MAIN = 4;
    static constexpr uint8_t PROFILE_ADVANCED = 12;

    uint8_t profile = 0;         // 4 bits
    uint8_t frmrtqPostproc = 0;  // 3 bits
    uint8_t bitrtqPostproc = 0;  // 5 bits
    uint8_t loopFilter = 0;      // 1 bit
    uint8_t reserved3 = 0;       // 1 bit
    uint8_t multiRes = 0;        // 1 bit
    uint8_t reserved4 = 0;       // 1 bit
    uint8_t fastUvMc = 0;        // 1 bit
    uint8_t extendedMv = 0;      // 1 bit
    uint8_t dQuant = 0;          // 2 bits
    uint8_t vsTransform = 0;     // 1 bit
    uint8_t reserved5 = 0;       // 1 bit
    uint8_t overlap = 0;         // 1 bit
    uint8_t syncMarker = 0;      // 1 bit
    uint8_t rangeRed = 0;        // 1 bit
    uint8_t maxBFrames = 0;      // 3 bits
    uint8_t quantizer = 0;       // 2 bits
    uint8_t fInterpFlag = 0;     // 1 bit
    uint8_t reserved6 = 0;       // 1 bit
};

enum class Vc1HeaderStatus : uint8_t
{
    Ok,
    TooShort,         // fewer than the four bytes of the header
    AdvancedProfile,  // the bytes belong to an advanced profile stream, which has no such fields
    BrokenRule        // at least one field has a value it must not have
};

struct Vc1SimpleMainResult
{
    Vc1HeaderStatus status = Vc1HeaderStatus::TooShort;

    // Number of fields that were read. Too short data gives the fields that lie completely inside it. When the
    // profile is not simple or main, only the profile is read, because the meaning of the other bits is not known.
    // Fields that were not read are 0.
    uint8_t fieldsRead = 0;
    Vc1SimpleMainHeader header;

    // One bit per broken field, bit number = value of Vc1Field. They are also set for too short data.
    uint32_t brokenFields = 0;

    [[nodiscard]] constexpr bool isBroken(const Vc1Field field) const noexcept
    {
        return field < Vc1Field::Count && (brokenFields >> static_cast<unsigned>(field) & 1U) != 0;
    }

    // The broken field that is stored first, Vc1Field::Count when there is none.
    [[nodiscard]] Vc1Field firstBroken() const noexcept;
};

// Reads the four bytes of the header, highest bit of the first byte first. Bytes after them are ignored.
[[nodiscard]] Vc1SimpleMainResult vc1ReadSimpleMainHeader(std::span<const uint8_t> data) noexcept;

// Says in words which rule a broken field breaks.
[[nodiscard]] const char* vc1BrokenFieldText(Vc1Field field) noexcept;

// The largest number of B pictures in a row. The simple profile has no B pictures, so it gives 0 whatever the field
// says. No value for other profiles: their streams do not have this field.
[[nodiscard]] std::optional<uint8_t> vc1BFrameLimit(uint8_t profile, uint8_t maxBFrames) noexcept;

#endif  // VC1_SIMPLE_MAIN_H_
