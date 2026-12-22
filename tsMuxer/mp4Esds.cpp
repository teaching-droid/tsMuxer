// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#include "mp4Esds.h"

namespace
{
constexpr uint8_t TAG_STREAM = 3;
constexpr uint8_t TAG_DECODER_CONFIG = 4;
constexpr uint8_t TAG_SPECIFIC_INFO = 5;

constexpr size_t VERSION_AND_FLAGS_SIZE = 4;
constexpr size_t STREAM_ID_SIZE = 2;

// Object type (1), stream type and flags (1), buffer size (3), highest bit rate (4), mean bit rate (4)
constexpr size_t CONFIG_FIELDS_SIZE = 13;

struct Descriptor
{
    uint8_t tag = 0;
    uint32_t length = 0;
    size_t content = 0;  // offset of the first byte after the length
};

class EsdsReader
{
   public:
    EsdsReader(const uint8_t* data, const size_t size) noexcept : m_data(data), m_size(size) {}

    Mp4Esds read() noexcept
    {
        readOuterLevel();
        return m_result;
    }

   private:
    // Reads tag and length at pos. False if they do not lie before end as a whole.
    bool readHeader(size_t pos, const size_t end, Descriptor& descriptor) const noexcept
    {
        if (pos >= end)
            return false;
        descriptor.tag = m_data[pos++];
        descriptor.length = 0;
        for (int i = 0; i < 4; ++i)
        {
            if (pos >= end)
                return false;
            const uint8_t value = m_data[pos++];
            descriptor.length = (descriptor.length << 7) | (value & 0x7FU);
            if ((value & 0x80) == 0)
                break;
        }
        descriptor.content = pos;
        return true;
    }

    // How many bytes of the descriptor the payload holds.
    size_t held(const Descriptor& descriptor) const noexcept
    {
        const size_t left = m_size - descriptor.content;
        return descriptor.length < left ? descriptor.length : left;
    }

    bool runsPastPayload(const Descriptor& descriptor) const noexcept
    {
        return descriptor.length > m_size - descriptor.content;
    }

    // Where the descriptors inside this one end, its own fields ending at fieldsEnd. A length that is too short for
    // those fields or runs past the payload says nothing, so the payload's end is taken.
    size_t innerEnd(const Descriptor& descriptor, const size_t fieldsEnd) const noexcept
    {
        if (runsPastPayload(descriptor) || descriptor.content + descriptor.length < fieldsEnd)
            return m_size;
        return descriptor.content + descriptor.length;
    }

    // Looks for a descriptor with this tag from pos on and steps over the others by their lengths.
    // The one at pos itself is found also where end says that nothing is left.
    bool find(const uint8_t tag, size_t pos, const size_t end, Descriptor& descriptor) const noexcept
    {
        if (readHeader(pos, m_size, descriptor) && descriptor.tag == tag)
            return true;
        while (readHeader(pos, end, descriptor))
        {
            if (descriptor.tag == tag)
                return true;
            if (runsPastPayload(descriptor))
                return false;
            pos = descriptor.content + descriptor.length;
        }
        return false;
    }

    void readOuterLevel() noexcept
    {
        size_t pos = VERSION_AND_FLAGS_SIZE;
        if (m_size <= pos)
        {
            m_result.endsInside = true;
            return;
        }

        // No descriptor has tag 0, so a 0 here is the upper half of an ID that stands without its descriptor.
        const size_t afterId = pos + STREAM_ID_SIZE;
        Descriptor descriptor;
        if (m_data[pos] == 0 && find(TAG_DECODER_CONFIG, afterId, m_size, descriptor))
        {
            readConfig(descriptor);
            return;
        }

        while (readHeader(pos, m_size, descriptor))
        {
            if (descriptor.tag == TAG_DECODER_CONFIG)
                readConfig(descriptor);
            else if (descriptor.tag == TAG_STREAM)
                readStream(descriptor);
            if (descriptor.tag == TAG_DECODER_CONFIG || descriptor.tag == TAG_STREAM || runsPastPayload(descriptor))
                break;
            pos = descriptor.content + descriptor.length;
        }
        if (m_result.hasConfig)
            return;
        if (pos < m_size && (m_data[pos] == TAG_STREAM || m_data[pos] == TAG_DECODER_CONFIG) &&
            (!readHeader(pos, m_size, descriptor) || runsPastPayload(descriptor)))
            m_result.endsInside = true;

        // An ID may also begin with another value. It is taken for one only if a whole configuration follows it.
        if (readHeader(afterId, m_size, descriptor) && descriptor.tag == TAG_DECODER_CONFIG &&
            descriptor.length >= CONFIG_FIELDS_SIZE && !runsPastPayload(descriptor))
            readConfig(descriptor);
    }

    void readStream(const Descriptor& stream) noexcept
    {
        size_t pos = stream.content + STREAM_ID_SIZE;
        if (pos >= m_size)
            return;
        const uint8_t flags = m_data[pos++];
        if (flags & 0x80)  // ID of another stream
            pos += 2;
        if (flags & 0x40)  // a name with its length before it
        {
            if (pos >= m_size)
                return;
            const size_t nameLength = m_data[pos++];
            pos += nameLength;
        }
        if (flags & 0x20)  // ID of a third stream
            pos += 2;

        Descriptor config;
        if (find(TAG_DECODER_CONFIG, pos, innerEnd(stream, pos), config))
            readConfig(config);
    }

    void readConfig(const Descriptor& config) noexcept
    {
        if (config.content >= m_size)
            return;
        m_result.hasConfig = true;
        m_result.objectType = m_data[config.content];

        const size_t pos = config.content + CONFIG_FIELDS_SIZE;
        Descriptor specific;
        if (!find(TAG_SPECIFIC_INFO, pos, innerEnd(config, pos), specific))
        {
            m_result.endsInside = pos > m_size || runsPastPayload(config);
            return;
        }
        m_result.hasSpecificInfo = true;
        m_result.specificLength = specific.length;
        m_result.specificOffset = specific.content;
        m_result.specificHeld = held(specific);
        m_result.endsInside = runsPastPayload(specific);
    }

    const uint8_t* m_data;
    size_t m_size;
    Mp4Esds m_result;
};
}  // namespace

Mp4Esds readMp4Esds(const uint8_t* payload, const size_t length) noexcept
{
    return EsdsReader(payload, payload ? length : 0).read();
}
