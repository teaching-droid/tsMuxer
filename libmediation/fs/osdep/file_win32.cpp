// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include <io.h>
#include <windows.h>

#include <winioctl.h>  // FSCTL_SET_SPARSE
#include <cstring>
#include <cwchar>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

#include "../directory.h"
#include "../discImage.h"
#include "../file.h"
#include "../nameAlias.h"

namespace
{
// a file's own numbers: the serial number of its volume, and the file's number on that volume (128 bits where the
// system gives them, else the 64 bits of the file index in the low part)
struct FileNumber
{
    uint64_t volume = 0;
    uint64_t high = 0;
    uint64_t low = 0;
    bool operator<(const FileNumber& o) const
    {
        return volume != o.volume ? volume < o.volume : high != o.high ? high < o.high : low < o.low;
    }
};

// the files this program opened for writing (writtenFiles in file.h): their numbers, and for each name they were
// opened by, the numbers of the files opened by it
struct WrittenFiles
{
    std::mutex lock;
    std::set<FileNumber> numbers;
    std::map<std::wstring, std::set<FileNumber>> names;
};

bool sameNumber(const FileNumber& a, const FileNumber& b)
{
    return a.volume == b.volume && a.high == b.high && a.low == b.low;
}

// The volume of a handle is a local disk: its final path is no network path, the drive of the volume is a fixed or
// removable one, and the volume is one the system's mount manager knows. A file system of a program (a drive of a
// cloud or remote mount) can give itself the name NTFS; it is a network drive or has no such volume.
bool onLocalDisk(const HANDLE h)
{
    wchar_t path[MAX_PATH * 4] = {};
    const DWORD len = GetFinalPathNameByHandleW(h, path, MAX_PATH * 4, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (len == 0 || len >= MAX_PATH * 4 || wcsncmp(path, L"\\\\?\\UNC\\", 8) == 0)
        return false;
    const wchar_t* plain = wcsncmp(path, L"\\\\?\\", 4) == 0 ? path + 4 : path;
    wchar_t root[MAX_PATH * 4] = {};
    if (!GetVolumePathNameW(plain, root, MAX_PATH * 4))
        return false;
    const UINT type = GetDriveTypeW(root);
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE)
        return false;
    wchar_t volume[64] = {};
    return GetVolumeNameForVolumeMountPointW(root, volume, 64) != 0;
}

// never destroyed: a file removed while the program ends (a temporary file of a static object) asks it too
WrittenFiles& written()
{
    static auto* files = new WrittenFiles;
    return *files;
}

// A local NTFS or ReFS volume keeps a file's number for the file's life (writtenFiles in file.h). A network share
// answers with the file system of the server, so a file on a share is asked for first.
bool numbersKept(const HANDLE h)
{
    FILE_REMOTE_PROTOCOL_INFO remote{};
    if (GetFileInformationByHandleEx(h, FileRemoteProtocolInfo, &remote, sizeof(remote)) || !onLocalDisk(h))
        return false;
    wchar_t system[MAX_PATH + 1] = {};
    if (!GetVolumeInformationByHandleW(h, nullptr, 0, nullptr, nullptr, nullptr, system, MAX_PATH + 1))
        return false;
    return wcscmp(system, L"NTFS") == 0 || wcscmp(system, L"ReFS") == 0;
}

// The 128-bit number where the system gives it (Windows 8 and later), else the 64-bit file index. A volume that gives
// its files no numbers answers 0, or all bits set, for each: no number then.
bool numberOf(const HANDLE h, FileNumber* number)
{
    if (!numbersKept(h))
        return false;
    constexpr uint64_t none = ~uint64_t{0};
    FILE_ID_INFO id{};
    if (GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof(id)))
    {
        uint64_t parts[2] = {};
        memcpy(parts, id.FileId.Identifier, sizeof(parts));
        if ((parts[0] == 0 && parts[1] == 0) || (parts[0] == none && parts[1] == none))
            return false;
        *number = {id.VolumeSerialNumber, parts[1], parts[0]};
        return true;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info))
        return false;
    const uint64_t index = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    if (index == 0 || index == none)
        return false;
    *number = {info.dwVolumeSerialNumber, 0, index};
    return true;
}

// The number of the file a name opens, asked without any right to read or write it: 1 asked, 0 the name opens nothing,
// -1 it cannot be asked (another error, or a volume that does not keep numbers). An NTFS file number holds the count
// of the uses of its record, so a number is practically not given again to a new file.
int numberOfWide(const wchar_t* name, FileNumber* number)
{
    const HANDLE h = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? 0 : -1;
    }
    const bool known = numberOf(h, number);
    CloseHandle(h);
    return known ? 1 : -1;
}

int numberOfName(const std::string& name, FileNumber* number)
{
    return numberOfWide(toWide(windowsPath(name)).data(), number);
}

std::wstring writtenKey(const char* name)
{
    const auto given = toWide(windowsPath(name));
    const DWORD len = GetFullPathNameW(given.data(), 0, nullptr, nullptr);
    if (len == 0)
        return given.data();
    std::wstring full(len, L'\0');
    const DWORD got = GetFullPathNameW(given.data(), len, full.data(), nullptr);
    if (got == 0 || got >= len)
        return given.data();
    full.resize(got);
    return full;
}

void noteWritten(const HANDLE h, const char* name, const unsigned int oflag)
{
    FileNumber number;
    if (h == INVALID_HANDLE_VALUE || !(oflag & File::ofWrite) || !numberOf(h, &number))
        return;
    WrittenFiles& files = written();
    const std::lock_guard<std::mutex> guard(files.lock);
    files.numbers.insert(number);
    files.names[writtenKey(name)].insert(number);
}
}  // namespace

int writtenFiles::madeHere(const std::string& name)
{
    FileNumber number;
    if (numberOfName(name, &number) != 1)
        return -1;
    WrittenFiles& files = written();
    const std::lock_guard<std::mutex> guard(files.lock);
    if (files.numbers.count(number))
        return 1;
    // another file only on the volume a file of this name was written on
    const auto opened = files.names.find(writtenKey(name.c_str()));
    if (opened == files.names.end())
        return -1;
    for (const FileNumber& n : opened->second)
        if (n.volume == number.volume)
            return 0;
    return -1;
}

void writtenFiles::removed(const std::string& name, const bool gone)
{
    WrittenFiles& files = written();
    const std::lock_guard<std::mutex> guard(files.lock);
    const auto opened = files.names.find(writtenKey(name.c_str()));
    if (opened == files.names.end())
        return;
    FileNumber now;
    const int there = gone ? 0 : numberOfName(name, &now);
    if (there < 0)
        return;  // the removal failed and the name cannot be asked: the file may still be there, nothing goes
    for (const FileNumber& n : opened->second)
    {
        if (there == 1 && sameNumber(n, now))
            continue;            // the removal failed: the file is still this program's
        bool elsewhere = false;  // the file is still there by another name it was written by (a link was removed)
        for (const auto& [other, numbers] : files.names)
            if (other != opened->first && numbers.count(n))
                if (FileNumber o; const int found = numberOfWide(other.c_str(), &o))
                    elsewhere = elsewhere || found < 0 || sameNumber(o, n);  // a name that cannot be asked keeps it
        if (!elsewhere)
            files.numbers.erase(n);
    }
}

// FormatMessage is FormatMessageW in this build, so the text came back in UTF-16 and was read as 8-bit
// characters: every message stopped after its first letter, and a write Windows refused said only "T".
// The text is asked for in UTF-16 on purpose now and turned into UTF-8, which is what tsMuxeR
// prints everywhere, and the error number goes with it. The buffer Windows allocates is given back.
std::string windowsErrorText(const DWORD dw)
{
    LPWSTR msgBuf = nullptr;
    const DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, dw,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<LPWSTR>(&msgBuf), 0, nullptr);
    std::string text;
    if (len > 0 && msgBuf)
    {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, msgBuf, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
        if (bytes > 0)
        {
            text.resize(bytes);
            WideCharToMultiByte(CP_UTF8, 0, msgBuf, static_cast<int>(len), text.data(), bytes, nullptr, nullptr);
        }
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    }
    if (msgBuf)
        LocalFree(msgBuf);
    if (text.empty())
        text = "Windows could not complete a file operation.";
    return text;
}

// ** A FILE THAT CANNOT BE OPENED IS NAMED. ** On an open the message was the system's text alone ("The system
// cannot find the file specified. (Windows error 2)"), without the file: a meta file or a folder that is not there
// was not named. The open gives the name, and the message begins as on Linux: "Error opening file <name>: ".
[[noreturn]] void throwFileError(const bool writing = false, const char* opening = nullptr)
{
    const DWORD dw = GetLastError();
    std::string text = windowsErrorText(dw);
    if (opening != nullptr)
        text = std::string("Error opening file ") + opening + ": " + text;
    if (writing)
        throw FileWriteError(text + " (Windows error " + std::to_string(dw) + ")");
    throw std::runtime_error(text + " (Windows error " + std::to_string(dw) + ")");
}

void makeWin32OpenFlags(const unsigned int oflag, DWORD* const dwDesiredAccess, DWORD* const dwCreationDisposition,
                        DWORD* const dwShareMode)
{
    *dwDesiredAccess = 0;
    *dwCreationDisposition = CREATE_ALWAYS;
    if (oflag & File::ofRead)
    {
        *dwDesiredAccess = GENERIC_READ & ~SYNCHRONIZE;
        *dwCreationDisposition = OPEN_EXISTING;
        *dwShareMode = FILE_SHARE_READ | FILE_SHARE_WRITE;
    }
    if (oflag & File::ofWrite)
    {
        *dwDesiredAccess |= GENERIC_WRITE & ~SYNCHRONIZE;
        *dwCreationDisposition = CREATE_ALWAYS;
        *dwShareMode = FILE_SHARE_READ;
    }
    if (oflag & File::ofAppend)
        *dwCreationDisposition = OPEN_ALWAYS;
    if (oflag & File::ofNoTruncate)
        *dwCreationDisposition = OPEN_ALWAYS;
    if (oflag & File::ofOpenExisting)
        *dwCreationDisposition = OPEN_EXISTING;
    if (oflag & File::ofCreateNew)
        *dwCreationDisposition = CREATE_NEW;
}

File::File() : AbstractOutputStream(), m_impl(INVALID_HANDLE_VALUE), m_pos(0) {}

File::File(const char* fName, const unsigned int oflag,
           unsigned int systemDependentFlags) /* throw ( std::runtime_error ) */
    : AbstractOutputStream(), m_impl(INVALID_HANDLE_VALUE), m_name(fName), m_pos(0)
{
    // a second name of a source opens the file itself (nameAlias.h)
    const std::string realName = nameAlias::resolve(fName);
    fName = realName.c_str();
    if (openDry(fName, oflag))
        return;
    if (discImage::isInside(fName))
    {
        if (!openInImage(fName, oflag))
            throw std::runtime_error(std::string("Can't open ") + fName + ": the disc image has no such file");
        return;
    }
    DWORD dwDesiredAccess = 0;
    DWORD dwCreationDisposition = CREATE_ALWAYS;
    DWORD dwShareMode = 0;
    makeWin32OpenFlags(oflag, &dwDesiredAccess, &dwCreationDisposition, &dwShareMode);
    if (!systemDependentFlags)
    {
        if (((oflag & ofRead) && !(oflag & ofWrite)) || (oflag & ofSequential))
            systemDependentFlags = FILE_FLAG_SEQUENTIAL_SCAN;
        else
            systemDependentFlags = FILE_FLAG_RANDOM_ACCESS;
    }
    m_impl = CreateFile(toWide(windowsPath(fName)).data(), dwDesiredAccess, dwShareMode, nullptr, dwCreationDisposition,
                        systemDependentFlags, nullptr);
    if (m_impl == INVALID_HANDLE_VALUE)
    {
        throwFileError(false, fName);
    }
    else
    {
        noteWritten(m_impl, fName, oflag);
        if (oflag & ofAppend)
        {
            long hiword = 0;
            const DWORD newPointerLow = SetFilePointer(m_impl, 0, &hiword, FILE_END);
            if (newPointerLow == INVALID_SET_FILE_POINTER && GetLastError() != NO_ERROR)
                throwFileError();
        }
    }
}

File::~File()
{
    // Use qualified call to bypass virtual dispatch, ensuring File::close()
    // is called even if a derived class overrides close().
    if (isOpen())
        File::close();
}

bool File::open(const char* fName, const unsigned int oflag, unsigned int systemDependentFlags)
{
    m_name = fName;
    m_pos = 0;
    m_noted = false;
    m_readFailed = false;
    if (m_view)
        closeInImage();
    closeDry();
    // a second name of a source opens the file itself (nameAlias.h)
    const std::string realName = nameAlias::resolve(fName);
    fName = realName.c_str();
    if (openDry(fName, oflag))
        return true;
    if (discImage::isInside(fName))
        return openInImage(fName, oflag);

    DWORD dwDesiredAccess = 0;
    DWORD dwCreationDisposition = CREATE_ALWAYS;
    DWORD dwShareMode = 0;
    makeWin32OpenFlags(oflag, &dwDesiredAccess, &dwCreationDisposition, &dwShareMode);
    if (!systemDependentFlags)
    {
        if (((oflag & ofRead) && !(oflag & ofWrite)) || (oflag & ofSequential))
            systemDependentFlags = FILE_FLAG_SEQUENTIAL_SCAN;
        else
            systemDependentFlags = FILE_FLAG_RANDOM_ACCESS;
    }

    // ** A FILE OPENED FOR READING MAKES NO FOLDER. ** The folders of a name were made for every open that was not
    // asked for an existing file only, so a source, a meta file or a job list that is not there left an empty folder
    // of its name behind, also on a listing or a report. The folders are made only for an open that may create the
    // file: an open of an existing file cannot succeed in a folder that is not there.
    if (dwCreationDisposition != OPEN_EXISTING)
        createDir(extractFileDir(fName), true);
    m_impl = CreateFile(toWide(windowsPath(fName)).data(), dwDesiredAccess, dwShareMode, nullptr, dwCreationDisposition,
                        systemDependentFlags, nullptr);
    if (m_impl == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    noteWritten(m_impl, fName, oflag);
    if (oflag & ofAppend)
    {
        long hiword = 0;
        const DWORD newPointerLow = SetFilePointer(m_impl, 0, &hiword, FILE_END);
        if (newPointerLow == INVALID_SET_FILE_POINTER && GetLastError() != NO_ERROR)
            throwFileError();
    }

    return true;
}

bool File::close()
{
    if (m_dry)
    {
        closeDry();
        return true;
    }
    if (m_view)
    {
        closeInImage();
        return true;
    }
    // sync();
    const BOOL res = CloseHandle(m_impl);
    m_impl = INVALID_HANDLE_VALUE;
    return res != 0;
}

int File::read(void* buffer, const uint32_t count) const
{
    if (!isOpen())
        return -1;
    if (m_dry)
        return readDry(buffer, count);
    if (!m_noted)
    {
        m_noted = true;
        readFiles::note(m_name);
    }
    if (m_view)
        return readInImage(buffer, count);

    DWORD bytesRead = 0;
    const BOOL res = ReadFile(m_impl, buffer, count, &bytesRead, nullptr);
    if (!res)
    {
        // the end of a pipe is told as an error
        if (const DWORD dw = GetLastError(); dw != ERROR_BROKEN_PIPE && dw != ERROR_HANDLE_EOF)
        {
            m_readFailed = true;
            failedReads::note(windowsErrorText(dw) + " (Windows error " + std::to_string(dw) + "; " + m_name +
                              ", at byte " + std::to_string(static_cast<uint64_t>(m_pos)) + ")");
        }
        return -1;
    }

    m_pos += bytesRead;

    return static_cast<int>(bytesRead);
}

int File::write(const void* buffer, const uint32_t count)
{
    if (m_dry)
        return writeDry(count);
    if (!isOpen() || m_view)
        return -1;

    DWORD bytesWritten = 0;
    const BOOL res = WriteFile(m_impl, buffer, count, &bytesWritten, nullptr);
    if (!res)
    {
        throwFileError(true);
    }
    if (!res)
        return -1;

    m_pos += bytesWritten;

    return static_cast<int>(bytesWritten);
}

void File::sync()
{
    if (!m_view && !m_dry)
        FlushFileBuffers(m_impl);
}

bool File::isOpen() const { return m_view || m_dry || m_impl != INVALID_HANDLE_VALUE; }

bool File::size(int64_t* const fileSize) const
{
    if (m_dry)
    {
        *fileSize = sizeDry();
        return true;
    }
    if (m_view)
    {
        *fileSize = sizeInImage();
        return true;
    }
    DWORD highDw;
    const DWORD lowDw = GetFileSize(m_impl, &highDw);
    if ((lowDw == INVALID_FILE_SIZE) && (GetLastError() != NO_ERROR))
        return false;
    *fileSize = highDw;
    *fileSize <<= 32;
    *fileSize |= lowDw;
    return true;
}

int64_t File::seek(const int64_t offset, const SeekMethod whence) const
{
    if (!isOpen())
        return -1;
    if (m_dry)
        return seekDry(offset, whence);
    if (m_view)
        return seekInImage(offset, whence);

    DWORD moveMethod = FILE_BEGIN;
    switch (whence)
    {
    case SeekMethod::smBegin:
        moveMethod = FILE_BEGIN;
        break;
    case SeekMethod::smCurrent:
        moveMethod = FILE_CURRENT;
        break;
    case SeekMethod::smEnd:
        moveMethod = FILE_END;
        break;
    }

    const LONG distanceToMoveLow = static_cast<LONG>(offset);
    LONG distanceToMoveHigh = static_cast<LONG>(offset >> 32);

    const DWORD newPointerLow = SetFilePointer(m_impl, distanceToMoveLow, &distanceToMoveHigh, moveMethod);
    if (newPointerLow == INVALID_SET_FILE_POINTER && GetLastError() != NO_ERROR)
        return -1;

    m_pos = static_cast<int64_t>(distanceToMoveHigh) << 32 | newPointerLow;

    return m_pos;
}

bool File::truncate(const uint64_t newFileSize) const
{
    if (m_dry)
        return truncateDry(newFileSize);
    if (m_view)
        return false;
    const LONG distanceToMoveLow = static_cast<LONG>(newFileSize);
    LONG distanceToMoveHigh = static_cast<LONG>(newFileSize >> 32);
    const DWORD newPointerLow = SetFilePointer(m_impl, distanceToMoveLow, &distanceToMoveHigh, FILE_BEGIN);
    const DWORD errCode = GetLastError();
    if (newPointerLow == INVALID_SET_FILE_POINTER && errCode != NO_ERROR)
        throwFileError();

    return SetEndOfFile(m_impl) > 0;
}

bool File::setSparse() const
{
    if (m_dry)
        return true;
    if (!isOpen() || m_view)
        return false;
    DWORD bytesReturned = 0;
    return DeviceIoControl(m_impl, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &bytesReturned, nullptr) != 0;
}

// The volume a folder really lies on, as \\?\Volume{...}\, asked of the folder itself. A junction or a symbolic link
// on the way, or a drive mounted in a folder, leads to another volume than the one the path names.
static bool realVolumeOfFolder(const wchar_t* folder, wchar_t* volume, const DWORD size)
{
    const HANDLE dir = CreateFileW(folder, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (dir == INVALID_HANDLE_VALUE)
        return false;
    const DWORD len = GetFinalPathNameByHandleW(dir, volume, size, VOLUME_NAME_GUID | FILE_NAME_NORMALIZED);
    CloseHandle(dir);
    if (len == 0 || len >= size || wcsncmp(volume, L"\\\\?\\Volume{", 11) != 0)
        return false;
    wchar_t* const end = wcschr(volume + 11, L'\\');  // the volume's root ends at the first separator after its name
    if (end == nullptr)
        return false;
    end[1] = L'\0';
    return true;
}

// The volume of a path and the size of that volume's sectors as the file system uses them: the logical size, 512 on
// most drives, 4,096 on a drive with native 4 KB sectors. The volume was found from the path as written, and for a
// drive letter made with subst that gave no sector size, so Windows refused the write. The folder that receives the
// file is asked first, and the path as written is the fallback when that fails.
uint32_t File::volumeSectorSize(const char* fName)
{
    const auto name = toWide(windowsPath(fName));
    wchar_t full[MAX_PATH * 4];
    wchar_t volume[MAX_PATH * 4];
    wchar_t* filePart = nullptr;
    const DWORD len = GetFullPathNameW(name.data(), MAX_PATH * 4, full, &filePart);
    if (len == 0 || len >= MAX_PATH * 4)
        return 0;
    bool found = false;
    if (filePart != nullptr && filePart > full)
    {
        const wchar_t keep = *filePart;
        *filePart = L'\0';  // the folder, with its trailing separator
        found = realVolumeOfFolder(full, volume, MAX_PATH * 4);
        *filePart = keep;
    }
    if (!found && !GetVolumePathNameW(full, volume, MAX_PATH * 4))
        return 0;
    DWORD sectorsPerCluster = 0, bytesPerSector = 0, freeClusters = 0, totalClusters = 0;
    if (!GetDiskFreeSpaceW(volume, &sectorsPerCluster, &bytesPerSector, &freeClusters, &totalClusters))
        return 0;
    return bytesPerSector;
}
