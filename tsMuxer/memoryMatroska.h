// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef MEMORY_MATROSKA_H_
#define MEMORY_MATROSKA_H_

#include <fs/file.h>
#include <fs/nameAlias.h>
#include <types/types.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

// The pieces of a Matroska file built in memory, for a source read as the Matroska file that holds it (assFile,
// oggFile): EBML (RFC 8794) and Matroska (RFC 9559). An element is its ID, its size as a variable length number, its
// body.
namespace memoryMatroska
{
inline void putId(std::vector<uint8_t>& out, const uint32_t id)
{
    for (int shift = id > 0xFFFFFF ? 24 : id > 0xFFFF ? 16 : id > 0xFF ? 8 : 0; shift >= 0; shift -= 8)
        out.push_back(static_cast<uint8_t>(id >> shift));
}

inline void putSize(std::vector<uint8_t>& out, const uint64_t size)
{
    // eight bytes: one size form for every element, the largest a file of 2^56 bytes needs
    out.push_back(0x01);
    for (int shift = 48; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(size >> shift));
}

inline void element(std::vector<uint8_t>& out, const uint32_t id, const std::vector<uint8_t>& body)
{
    putId(out, id);
    putSize(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
}

inline void uintElement(std::vector<uint8_t>& out, const uint32_t id, const uint64_t value)
{
    std::vector<uint8_t> body;
    int bytes = 1;
    while (bytes < 8 && (value >> (8 * bytes)) != 0) ++bytes;
    for (int i = bytes - 1; i >= 0; --i) body.push_back(static_cast<uint8_t>(value >> (8 * i)));
    element(out, id, body);
}

inline void intElement(std::vector<uint8_t>& out, const uint32_t id, const int64_t value)
{
    std::vector<uint8_t> body;
    for (int shift = 56; shift >= 0; shift -= 8) body.push_back(static_cast<uint8_t>(value >> shift));
    element(out, id, body);
}

inline void stringElement(std::vector<uint8_t>& out, const uint32_t id, const std::string& value)
{
    element(out, id, std::vector<uint8_t>(value.begin(), value.end()));
}

inline void floatElement(std::vector<uint8_t>& out, const uint32_t id, const double value)
{
    uint64_t bits;
    std::memcpy(&bits, &value, 8);
    std::vector<uint8_t> body;
    for (int shift = 56; shift >= 0; shift -= 8) body.push_back(static_cast<uint8_t>(bits >> shift));
    element(out, id, body);
}

// The EBML header of a Matroska file
inline void ebmlHeader(std::vector<uint8_t>& out)
{
    std::vector<uint8_t> ebml;
    uintElement(ebml, 0x4286, 1);
    uintElement(ebml, 0x42F7, 1);
    uintElement(ebml, 0x42F2, 4);
    uintElement(ebml, 0x42F3, 8);
    stringElement(ebml, 0x4282, "matroska");
    uintElement(ebml, 0x4287, 4);
    uintElement(ebml, 0x4285, 2);
    element(out, 0x1A45DFA3, ebml);
}

// A UTF-8 path for the file streams. On Windows a long one gets the \\?\ prefix (windowsPath), as every file tsMuxeR
// opens does.
inline std::filesystem::path sourcePath(const std::string& utf8)
{
#ifdef _WIN32
    const std::string p = windowsPath(utf8);
#else
    const std::string& p = utf8;
#endif
    return {std::u8string(p.begin(), p.end())};
}

// Appends the bytes of a source to data, to its end or to a read the system refuses, which is noted with the file and
// the byte (failedReads). cutShort: it ended before the end of the file. False when the file cannot be opened.
template <typename Data>
bool readSource(const std::string& name, Data& data, bool* cutShort = nullptr)
{
    if (std::error_code none; std::filesystem::is_directory(sourcePath(name), none))
        return false;
    File file;
    if (!file.open(name.c_str(), File::ofRead))
        return false;
    // (small ones: Windows refuses a block with a bad spot whole, and what lies before the spot is lost with it)
    constexpr uint32_t BLOCK = 4 * 1024;
    const int64_t size = file.size();
    size_t done = data.size();
    const size_t start = done;
    if (size > 0)
        data.reserve(start + static_cast<size_t>(size) + BLOCK);
    for (int got = 1; got > 0 && !file.readFailed(); done += static_cast<size_t>((std::max)(got, 0)))
    {
        data.resize(done + BLOCK);
        got = file.read(data.data() + done, BLOCK);
    }
    data.resize(done);
    if (cutShort != nullptr)
        *cutShort = file.readFailed() || static_cast<int64_t>(done - start) < size;
    if (static_cast<int64_t>(done - start) < size && !file.readFailed())
        failedReads::note(name + ": the system gave " + std::to_string(done - start) + " bytes of " +
                          std::to_string(size));
    return true;
}
}  // namespace memoryMatroska

#endif
