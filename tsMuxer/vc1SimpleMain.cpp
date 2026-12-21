// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#include "vc1SimpleMain.h"

#include <array>
#include <bit>

namespace
{
constexpr size_t HEADER_BYTES = 4;

// Reads numbers of up to 8 bits, highest bit first, and never touches a byte outside the data.
class HeaderBits
{
   public:
    explicit HeaderBits(const std::span<const uint8_t> data) noexcept
        : m_data(data.first(data.size() < HEADER_BYTES ? data.size() : HEADER_BYTES))
    {
    }

    // Gives false and leaves the value alone when the data ends before the last of the bits.
    bool read(const unsigned count, uint8_t& value) noexcept
    {
        if (count > m_data.size() * 8 - m_pos)
            return false;
        unsigned bits = 0;
        for (unsigned i = 0; i < count; ++i, ++m_pos)
            bits = bits << 1 | (static_cast<unsigned>(m_data[m_pos / 8]) >> (7 - m_pos % 8) & 1U);
        value = static_cast<uint8_t>(bits);
        return true;
    }

   private:
    std::span<const uint8_t> m_data;
    size_t m_pos = 0;
};

struct FieldPlace
{
    uint8_t Vc1SimpleMainHeader::* member;
    unsigned bits;
};

// Same order as Vc1Field.
constexpr std::array<FieldPlace, static_cast<size_t>(Vc1Field::Count)> FIELDS{{
    {&Vc1SimpleMainHeader::profile, 4},        {&Vc1SimpleMainHeader::frmrtqPostproc, 3},
    {&Vc1SimpleMainHeader::bitrtqPostproc, 5}, {&Vc1SimpleMainHeader::loopFilter, 1},
    {&Vc1SimpleMainHeader::reserved3, 1},      {&Vc1SimpleMainHeader::multiRes, 1},
    {&Vc1SimpleMainHeader::reserved4, 1},      {&Vc1SimpleMainHeader::fastUvMc, 1},
    {&Vc1SimpleMainHeader::extendedMv, 1},     {&Vc1SimpleMainHeader::dQuant, 2},
    {&Vc1SimpleMainHeader::vsTransform, 1},    {&Vc1SimpleMainHeader::reserved5, 1},
    {&Vc1SimpleMainHeader::overlap, 1},        {&Vc1SimpleMainHeader::syncMarker, 1},
    {&Vc1SimpleMainHeader::rangeRed, 1},       {&Vc1SimpleMainHeader::maxBFrames, 3},
    {&Vc1SimpleMainHeader::quantizer, 2},      {&Vc1SimpleMainHeader::fInterpFlag, 1},
    {&Vc1SimpleMainHeader::reserved6, 1},
}};

// Looks only at the given field and at fields stored before it.
bool breaksRule(const Vc1Field field, const Vc1SimpleMainHeader& h) noexcept
{
    const bool simple = h.profile == Vc1SimpleMainHeader::PROFILE_SIMPLE;
    switch (field)
    {
    case Vc1Field::LoopFilter:
        return simple && h.loopFilter != 0;
    case Vc1Field::Reserved3:
        return h.reserved3 != 0;
    case Vc1Field::Reserved4:
        return h.reserved4 != 1;
    case Vc1Field::FastUvMc:
        return simple && h.fastUvMc != 1;
    case Vc1Field::ExtendedMv:
        return simple && h.extendedMv != 0;
    case Vc1Field::DQuant:
        return h.dQuant > 2 || (h.dQuant != 0 && (simple || h.multiRes != 0));
    case Vc1Field::Reserved5:
        return h.reserved5 != 0;
    case Vc1Field::SyncMarker:
        return simple && h.syncMarker != 0;
    case Vc1Field::RangeRed:
        return simple && h.rangeRed != 0;
    case Vc1Field::Reserved6:
        return h.reserved6 != 1;
    default:
        return false;
    }
}
}  // namespace

std::vector<uint8_t> vc1RemoveEmulationPrevention(const std::span<const uint8_t> data)
{
    std::vector<uint8_t> result;
    result.reserve(data.size());
    unsigned zeros = 0;  // zero bytes directly before the current one in the input, counted up to two
    for (const uint8_t value : data)
    {
        if (zeros == 2 && value == 3)
        {
            zeros = 0;
            continue;
        }
        result.push_back(value);
        if (value != 0)
            zeros = 0;
        else if (zeros < 2)
            ++zeros;
    }
    return result;
}

Vc1Field Vc1SimpleMainResult::firstBroken() const noexcept
{
    return brokenFields == 0 ? Vc1Field::Count : static_cast<Vc1Field>(std::countr_zero(brokenFields));
}

Vc1SimpleMainResult vc1ReadSimpleMainHeader(const std::span<const uint8_t> data) noexcept
{
    Vc1SimpleMainResult result;
    HeaderBits bits(data);

    for (size_t i = 0; i < FIELDS.size(); ++i)
    {
        if (!bits.read(FIELDS[i].bits, result.header.*FIELDS[i].member))
            break;
        ++result.fieldsRead;

        const auto field = static_cast<Vc1Field>(i);
        if (field != Vc1Field::Profile)
        {
            if (breaksRule(field, result.header))
                result.brokenFields |= 1U << i;
            continue;
        }

        const uint8_t profile = result.header.profile;
        if (profile != Vc1SimpleMainHeader::PROFILE_SIMPLE && profile != Vc1SimpleMainHeader::PROFILE_MAIN)
        {
            if (profile != Vc1SimpleMainHeader::PROFILE_ADVANCED)
                result.brokenFields = 1U << i;
            break;
        }
    }

    if (data.size() < HEADER_BYTES)
        result.status = Vc1HeaderStatus::TooShort;
    else if (result.header.profile == Vc1SimpleMainHeader::PROFILE_ADVANCED)
        result.status = Vc1HeaderStatus::AdvancedProfile;
    else
        result.status = result.brokenFields == 0 ? Vc1HeaderStatus::Ok : Vc1HeaderStatus::BrokenRule;
    return result;
}

const char* vc1BrokenFieldText(const Vc1Field field) noexcept
{
    switch (field)
    {
    case Vc1Field::Profile:
        return "The profile number is not a defined one";
    case Vc1Field::LoopFilter:
        return "The loop filter is switched on, which the simple profile does not allow";
    case Vc1Field::Reserved3:
        return "The reserved bit before the multi-resolution flag must be 0";
    case Vc1Field::Reserved4:
        return "The reserved bit after the multi-resolution flag must be 1";
    case Vc1Field::FastUvMc:
        return "Fast color motion compensation is switched off, which the simple profile does not allow";
    case Vc1Field::ExtendedMv:
        return "Extended motion vectors are switched on, which the simple profile does not allow";
    case Vc1Field::DQuant:
        return "The setting for changing the quantizer inside a picture has a value that is not allowed here";
    case Vc1Field::Reserved5:
        return "The reserved bit before the overlap flag must be 0";
    case Vc1Field::SyncMarker:
        return "Sync markers are switched on, which the simple profile does not allow";
    case Vc1Field::RangeRed:
        return "Range reduction is switched on, which the simple profile does not allow";
    case Vc1Field::Reserved6:
        return "The reserved last bit of the header must be 1";
    default:
        return "This field has no forbidden value";
    }
}

std::optional<uint8_t> vc1BFrameLimit(const uint8_t profile, const uint8_t maxBFrames) noexcept
{
    if (profile == Vc1SimpleMainHeader::PROFILE_SIMPLE)
        return uint8_t{0};
    if (profile == Vc1SimpleMainHeader::PROFILE_MAIN && maxBFrames <= 7)
        return maxBFrames;
    return std::nullopt;
}
