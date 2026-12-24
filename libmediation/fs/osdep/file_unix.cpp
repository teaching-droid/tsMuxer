// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
/***********************************************************************
 *	File: file.cpp
 *	Author: Andrey Kolesnikov
 *	Date: 13 oct 2006
 ***********************************************************************/

#if !defined(_WIN32)

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#elif defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#endif

#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

#include "../directory.h"
#include "../discImage.h"
#include "../file.h"
#include "../nameAlias.h"

namespace
{
int to_fd(void* impl) { return static_cast<int>(reinterpret_cast<std::intptr_t>(impl)); }
void* from_fd(int fd) { return reinterpret_cast<void*>(static_cast<std::intptr_t>(fd)); }

// A file's own numbers: its device, its number on that device, and on Linux the time it was made where the system
// gives it. A number the file system gives again to a new file, after the file that had it was removed, comes with
// another time. APFS and HFS+ practically do not give a number again, and there another program can set a file's
// time of making.
struct FileNumber
{
    dev_t dev = 0;
    uint64_t ino = 0;
    int64_t bornSec = 0;
    int64_t bornNsec = 0;
    bool operator<(const FileNumber& o) const
    {
        if (dev != o.dev)
            return dev < o.dev;
        if (ino != o.ino)
            return ino < o.ino;
        return bornSec != o.bornSec ? bornSec < o.bornSec : bornNsec < o.bornNsec;
    }
    bool operator==(const FileNumber& o) const
    {
        return dev == o.dev && ino == o.ino && bornSec == o.bornSec && bornNsec == o.bornNsec;
    }
};

// the files this program opened for writing (writtenFiles in file.h): their numbers, and for each name they were
// opened by, the numbers of the files opened by it
struct WrittenFiles
{
    std::mutex lock;
    std::set<FileNumber> numbers;
    std::map<std::string, std::set<FileNumber>> names;
};

// never destroyed: a file removed while the program ends (a temporary file of a static object) asks it too
WrittenFiles& written()
{
    static auto* files = new WrittenFiles;
    return *files;
}

std::string writtenKey(const char* name)
{
    std::error_code ec;
    const std::filesystem::path full = std::filesystem::absolute(std::filesystem::path(name), ec);
    return (ec ? std::filesystem::path(name) : full).lexically_normal().string();
}

// A local file system that keeps a file's number for the file's life (writtenFiles in file.h)
#if defined(__linux__)
bool numbersKept(const struct statfs& fs)
{
    switch (static_cast<unsigned long>(fs.f_type))
    {
    case 0xEF53UL:      // ext2, ext3, ext4
    case 0x58465342UL:  // XFS
    case 0x9123683EUL:  // Btrfs
    case 0xF2F52010UL:  // F2FS
    case 0x2FC12FC1UL:  // ZFS
    case 0x01021994UL:  // tmpfs
        return true;
    default:
        return false;
    }
}
#elif defined(__APPLE__)
bool numbersKept(const struct statfs& fs)
{
    return strcmp(fs.f_fstypename, "apfs") == 0 || strcmp(fs.f_fstypename, "hfs") == 0;
}
#endif

bool numberKept(const int fd)
{
#if defined(__linux__) || defined(__APPLE__)
    struct statfs fs = {};
    return fstatfs(fd, &fs) == 0 && numbersKept(fs);
#else
    (void)fd;
    return false;
#endif
}

bool numberKept(const char* name)
{
#if defined(__linux__) || defined(__APPLE__)
    struct statfs fs = {};
    return statfs(name, &fs) == 0 && numbersKept(fs);
#else
    (void)name;
    return false;
#endif
}

#if defined(__linux__) && defined(STATX_BTIME)
// statx is used only where both of its forms answer for /, once at the first question; else stat, for the whole run
// (where statx is refused, as by a sandbox). So every record and every question of one run are of one kind.
bool statxWorks()
{
    static const bool works = []
    {
        struct statx sx = {};
        if (statx(AT_FDCWD, "/", 0, STATX_INO | STATX_BTIME, &sx) != 0)
            return false;
        // O_PATH needs no right to read /, which a sandbox may deny where it lets statx answer
        const int fd = ::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (fd == -1)
            return false;
        const bool both = statx(fd, "", AT_EMPTY_PATH, STATX_INO | STATX_BTIME, &sx) == 0;
        ::close(fd);
        return both;
    }();
    return works;
}
#endif

// The numbers of an open file (name null) or of the file a name opens: 1 asked, 0 the name opens nothing, -1 another
// error
int lookUp(const int fd, const char* name, FileNumber* number)
{
#if defined(__linux__) && defined(STATX_BTIME)
    struct statx sx = {};
    if (statxWorks())
    {
        const int done = name ? statx(AT_FDCWD, name, 0, STATX_INO | STATX_BTIME, &sx)
                              : statx(fd, "", AT_EMPTY_PATH, STATX_INO | STATX_BTIME, &sx);
        if (done != 0)
            return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
        number->dev = makedev(sx.stx_dev_major, sx.stx_dev_minor);
        number->ino = sx.stx_ino;
        if (sx.stx_mask & STATX_BTIME)
        {
            number->bornSec = sx.stx_btime.tv_sec;
            number->bornNsec = sx.stx_btime.tv_nsec;
        }
        return 1;
    }
#endif
    struct stat st = {};
    if ((name ? stat(name, &st) : fstat(fd, &st)) != 0)
        return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
    number->dev = st.st_dev;
    number->ino = static_cast<uint64_t>(st.st_ino);
    return 1;
}

void noteWritten(const int fd, const char* name, const unsigned int oflag)
{
    FileNumber number;
    if (fd == -1 || !(oflag & File::ofWrite) || lookUp(fd, nullptr, &number) != 1 || !numberKept(fd))
        return;
    WrittenFiles& files = written();
    const std::lock_guard<std::mutex> guard(files.lock);
    files.numbers.insert(number);
    files.names[writtenKey(name)].insert(number);
}

// the number of the file a name opens now: 1 asked, 0 the name opens nothing, -1 it cannot be asked (another error,
// or a file system that does not keep numbers)
int numberOfName(const std::string& name, FileNumber* number)
{
    const int found = lookUp(-1, name.c_str(), number);
    return found == 1 && !numberKept(name.c_str()) ? -1 : found;
}

int makeUnixOpenFlags(unsigned int oflag)
{
    int sysFlags = 0;
    if (oflag & File::ofRead)
        sysFlags = O_RDONLY;
    if (oflag & File::ofWrite)
    {
        if (oflag & File::ofRead)
            sysFlags = O_RDWR | O_TRUNC;
        else
            sysFlags = O_WRONLY | O_TRUNC;
        if (!(oflag & File::ofOpenExisting))
            sysFlags |= O_CREAT;
        if (oflag & File::ofNoTruncate)
        {
            sysFlags &= ~O_TRUNC;
        }
        // Not O_APPEND: that sends every write to the end of the file, whatever the position, and a WAV or W64
        // file gets its sizes written into its header at the start once its data is written. On Linux and macOS
        // that patch landed after the audio: the header kept its placeholder sizes and 8 bytes followed the
        // audio. The file is opened at its end instead (openAtEnd), as on Windows, and a seek then works.
        if (oflag & File::ofAppend)
            sysFlags &= ~O_TRUNC;
    }
    if (oflag & File::ofCreateNew)
        sysFlags |= O_CREAT | O_EXCL;
    return sysFlags;
}
}  // namespace

// An append opens at the end of the file; a seek can still move away from it.
static void openAtEnd(const int fd, const unsigned int oflag)
{
    if (fd != -1 && (oflag & File::ofAppend))
        lseek(fd, 0, SEEK_END);
}

File::File() : m_impl(from_fd(-1)), m_pos(0) {}

File::File(const char* fName, unsigned int oflag, unsigned int systemDependentFlags)
    : m_impl(from_fd(-1)), m_name(fName), m_pos(0)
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
    int sysFlags = makeUnixOpenFlags(oflag);
    auto fd = ::open(fName, sysFlags | systemDependentFlags, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
    openAtEnd(fd, oflag);
    if (fd == -1)
    {
        std::ostringstream ss;
        ss << "Error opening file " << fName << ": " << strerror(errno) << "(" << errno << ")";
        throw std::runtime_error(ss.str());
    }
    noteWritten(fd, fName, oflag);
    m_impl = from_fd(fd);
}

File::~File()
{
    // Use qualified call to bypass virtual dispatch, ensuring File::close()
    // is called even if a derived class overrides close().
    if (isOpen())
        File::close();
}

bool File::open(const char* fName, unsigned int oflag, unsigned int systemDependentFlags)
{
    m_name = fName;
    // The position counts from the start of THIS file, as on Windows. It ran on from the file opened before, so a split
    // Matroska output, which opens each part with the same File, wrote the sizes and the index of every part after the
    // first at the wrong places.
    m_pos = 0;
    m_noted = false;
    m_readFailed = false;

    if (isOpen())
        close();
    // a second name of a source opens the file itself (nameAlias.h)
    const std::string realName = nameAlias::resolve(fName);
    fName = realName.c_str();
    if (openDry(fName, oflag))
        return true;
    if (discImage::isInside(fName))
        return openInImage(fName, oflag);

    int sysFlags = makeUnixOpenFlags(oflag);
    // The folder is made only for a file the open may create, as on Windows: a source that does not exist got its
    // folders made, on a drive that is only read from as well.
    if (sysFlags & O_CREAT)
        createDir(extractFileDir(fName), true);
    auto fd = ::open(fName, sysFlags | systemDependentFlags, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
    openAtEnd(fd, oflag);
    noteWritten(fd, fName, oflag);
    m_impl = from_fd(fd);
    return fd != -1;
}

int writtenFiles::madeHere(const std::string& name)
{
    FileNumber number;
    if (numberOfName(name, &number) != 1)
        return -1;
    WrittenFiles& files = written();
    const std::lock_guard<std::mutex> guard(files.lock);
    if (files.numbers.count(number))
        return 1;
    // Another file only where the device is the one a file of this name was written on: a drive mounted again gets
    // another device number, and its files are not told there.
    const auto opened = files.names.find(writtenKey(name.c_str()));
    if (opened == files.names.end())
        return -1;
    for (const FileNumber& n : opened->second)
        if (n.dev == number.dev)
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
        if (there == 1 && n == now)
            continue;            // the removal failed: the file is still this program's
        bool elsewhere = false;  // the file is still there by another name it was written by (a link was removed)
        for (const auto& [other, numbers] : files.names)
            if (other != opened->first && numbers.count(n))
                if (FileNumber o; const int found = numberOfName(other, &o))
                    elsewhere = elsewhere || found < 0 || o == n;  // a name that cannot be asked keeps it
        if (!elsewhere)
            files.numbers.erase(n);
    }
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
    if (::close(to_fd(m_impl)) == 0)
    {
        m_impl = from_fd(-1);
        return true;
    }

    return false;
}

int File::read(void* buffer, uint32_t count) const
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
    // One ::read may return fewer bytes than asked though the file goes on (a network or FUSE mount, a signal), and
    // the readers take a short block for the end of the file: a join or playlist then went on to its next part from
    // the middle of this one. Read on until the count, the end of the file, or an error.
    auto* data = static_cast<char*>(buffer);
    uint32_t done = 0;
    while (done < count)
    {
        const ssize_t got = ::read(to_fd(m_impl), data + done, count - done);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
        {
            if (const int why = errno; why != EISDIR)  // a folder opened as a file is no failed read
            {
                m_readFailed = true;
                failedReads::note(std::generic_category().message(why) + " (" + m_name + ", at byte " +
                                  std::to_string(static_cast<uint64_t>(m_pos) + done) + ")");
            }
            if (done == 0)
                return -1;
            break;
        }
        if (got == 0)
            break;
        done += static_cast<uint32_t>(got);
    }
    m_pos += done;
    return static_cast<int>(done);
}

// A failed or short write was returned as it came, the position moved on regardless, and none of the writers
// looked. On a full drive a TS or Matroska output was cut short under "Mux successful", and an ISO never finished:
// its padding loop waited for a file that could not grow. As on Windows, a write now completes or throws, with the
// reason, and the job stops on it.
int File::write(const void* buffer, uint32_t count)
{
    if (m_dry)
        return writeDry(count);
    if (!isOpen() || m_view)
        return -1;
    const auto* data = static_cast<const char*>(buffer);
    uint32_t left = count;
    while (left > 0)
    {
        const ssize_t written = ::write(to_fd(m_impl), data, left);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
        {
            std::ostringstream ss;
            ss << "Error writing file " << m_name << ": "
               << (written < 0 ? strerror(errno) : "nothing could be written (is the drive full?)");
            if (written < 0)
                ss << " (" << errno << ")";
            throw FileWriteError(ss.str());
        }
        data += written;
        left -= static_cast<uint32_t>(written);
        m_pos += written;
    }
    return static_cast<int>(count);
}

bool File::isOpen() const { return m_view || m_dry || to_fd(m_impl) != -1; }

bool File::size(int64_t* const fileSize) const
{
    bool res = false;

    struct stat buf;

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
    if (isOpen() && (fstat(to_fd(m_impl), &buf) == 0))
    {
        *fileSize = buf.st_size;
        res = true;
    }

    return res;
}

int64_t File::seek(const int64_t offset, const SeekMethod whence) const
{
    if (!isOpen())
        return UINT64_C(-1);
    if (m_dry)
        return seekDry(offset, whence);
    if (m_view)
        return seekInImage(offset, whence);

    int sWhence = 0;
    switch (whence)
    {
    case SeekMethod::smBegin:
        sWhence = SEEK_SET;
        break;
    case SeekMethod::smCurrent:
        sWhence = SEEK_CUR;
        break;
    case SeekMethod::smEnd:
        sWhence = SEEK_END;
        break;
    }
    // the place the system names, as on Windows: an offset from the current place or the end is not the place itself
    const int64_t place = lseek(to_fd(m_impl), offset, sWhence);
    if (place >= 0)
        m_pos = place;
    return place;
}

bool File::truncate(const uint64_t newFileSize) const
{
    if (m_dry)
        return truncateDry(newFileSize);
    return !m_view && ftruncate(to_fd(m_impl), newFileSize) == 0;
}

// POSIX files are sparse by default: extending with ftruncate() leaves a hole, and writing past a gap
// keeps earlier gaps as holes. Nothing to enable, so just report that sparse behaviour is available.
bool File::setSparse() const { return m_dry || (isOpen() && !m_view); }

// Only Windows writes unbuffered (FILE_FLAG_NO_BUFFERING), so only there does the sector size matter.
uint32_t File::volumeSectorSize(const char*) { return 0; }

void File::sync()
{
    if (!m_view && !m_dry)
        ::sync();
}

#endif