// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef LIBMEDIATION_FILE_H
#define LIBMEDIATION_FILE_H

#include <atomic>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "../types/types.h"

// A run that writes nothing (file_dry.cpp): every file opened for writing only counts what is written to it
namespace dryRun
{
void enable();
bool enabled();
// the files "written", by name, each with its size
std::vector<std::pair<std::string, int64_t>> files();
bool has(const std::string& name);
// the size of a file "written", -1 for a name that was not
int64_t sizeOf(const std::string& name);
void forget(const std::string& name);
bool rename(const std::string& from, const std::string& to);
}  // namespace dryRun

// ** A FILE KNOWN TO BE ANOTHER ONE IS NOT TAKEN FOR THE JOB'S OWN. ** A job that failed removed its unfinished output
// by the name alone, so a file another program had put under that name while the job ran went in its place. The own
// numbers of each file this program opens for writing are recorded, asked of the open file, with the name it was
// opened by: the file's number, which a local file system keeps for the file's life, the device or volume it is on,
// and on Linux the time the file was made, where the file system gives it, so that a number given again to a new
// file, after another program removed the old one, tells another file (APFS, HFS+ and NTFS practically do not give a
// number again). They are recorded only on such a file system (on Linux ext2 to ext4, XFS, Btrfs, F2FS, ZFS and tmpfs;
// APFS and HFS+ on macOS; NTFS and ReFS on a local disk on Windows): on a network share, a FAT or exFAT drive, a FUSE
// mount or a drive of a program the number of one file can change, and nothing is told there. A device number is the
// drive's only while it is mounted: where a name now opens a file on another device or volume than the files written
// by it, nothing is told either. A file written through a symbolic link is recorded by the name of the link, so the
// name it leads to is not told.
namespace writtenFiles
{
// Of the file a name opens: 1 it is a file this program opened for writing; 0 it is another file, on the device or
// volume of a file this program did open by that name for writing; -1 it cannot be told (no such open, another
// device, or a file system that is not asked).
int madeHere(const std::string& name);
// This program has tried to remove the file of a name, and gone says whether the removal was done: the numbers of the
// files written by that name are let go of, since another file may get them next, but those another name written by
// still opens or cannot be asked, and where the removal failed, the one the name still opens (where the name cannot
// be asked then for another reason than "not there", none). It is said by deleteFile, by the clean-up of a failed job
// and by the check of a Matroska output's path. Nothing is let go by: folders removed whole (the temporary folder of a
// disc or demux job, the disc of --inner-only, the empty files of a cut-off disc), the temporary files of a finished
// job, a removal by a name the file was not written by (a part the job renamed, the file behind a link), and a removal
// by another program. A file given such a number later counts as this program's where no time of making is recorded,
// and goes as without this record.
void removed(const std::string& name, bool gone);
}  // namespace writtenFiles

class AbstractStream
{
   public:
    AbstractStream() = default;
    virtual ~AbstractStream() = default;

    static constexpr unsigned int ofRead = 1;
    static constexpr unsigned int ofWrite = 2;
    static constexpr unsigned int ofAppend = 4;        // file can be exist
    static constexpr unsigned int ofOpenExisting = 8;  // do not create file if absent
    static constexpr unsigned int ofCreateNew = 16;    // create new file. Return error If file exist
    static constexpr unsigned int ofNoTruncate = 32;   // keep file data while opening
    static constexpr unsigned int ofSequential = 64;   // hint: sequential access (win32: FILE_FLAG_SEQUENTIAL_SCAN)
    // written also in a run that writes nothing (dryRun): a temporary file the run reads again
    static constexpr unsigned int ofForReal = 128;
    // with ofRead, in a dry run: a file the run "wrote" is opened with its size, and reads as zeros. For a writer
    // that reads its own output back to move it, where the size after the move is what is asked.
    static constexpr unsigned int ofDryRead = 256;

    virtual bool open(const char* fName, unsigned int oflag, unsigned int systemDependentFlags = 0) = 0;
    virtual bool close() = 0;
    [[nodiscard]] virtual int64_t size() const = 0;
};

class AbstractOutputStream : public AbstractStream
{
   public:
    virtual int write(const void* buffer, uint32_t count) = 0;
    int write(const std::vector<std::uint8_t>& data) { return write(data.data(), static_cast<uint32_t>(data.size())); }
    virtual void sync() = 0;
};

// A write the system refused (a full drive, a lock, a lost drive): about the output, whatever writes. The TS writer
// thread turned it into an output error, a Matroska output and the others that write directly let it through as an
// error about the source, so a full drive ended with exit code 2, not 3 (#74). main counts it as an output error.
struct FileWriteError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

//! A class which represents an interface for working with files.
class File : public AbstractOutputStream
{
   public:
    enum class SeekMethod
    {
        smBegin,
        smCurrent,
        smEnd
    };

    File();
    //! Constructor
    /*!
            Creates the object and opens the file. If opening was unsuccessful, throws an exception.
            \param fName Name of the file.
            \param oflag A bitmask of the opened file's parameters.
            \param systemDependentFlags System-dependent flags for opening the file.
                    In the win32 implementation, this is the dwFlagsAndAttributes parameter to the CreateFile function,
                    In the unix implementation, this is the second parameter to the open function.
    */
    File(const char* fName, unsigned int oflag, unsigned int systemDependentFlags = 0);
    ~File() override;

    //! Open the file
    /*!
            If a file is already open, it will be closed.
    \param fName Name of the file to open.
    \param oflag A bitmask of the opened file's parameters.
    \param systemDependentFlags System-dependent flags for opening the file.
            In the win32 implementation, this is the dwFlagsAndAttributes parameter to the CreateFile function,
            In the unix implementation, this is the second parameter to the open function.
    \return true if the file was opened successfully, false otherwise
    */
    bool open(const char* fName, unsigned int oflag, unsigned int systemDependentFlags = 0) override;
    //! Close the file
    /*!
            \return true, if the file was closed, false in case of an error
    */
    bool close() override;

    //! Read the file
    /*!
            Reads at most count bytes from the file. Returns the number of bytes actually read.
            \return Number of bytes actually read, 0 if the end of the file was reached, -1 in case of an error.
    */
    int read(void* buffer, uint32_t count) const;
    // The system refused a read of this file since it was opened (failedReads): what it gave ends there, not the file
    bool readFailed() const { return m_readFailed; }
    //! Write to the file
    /*!
            \return The number of bytes written into the file. -1 in case of an error (for example, if the disk is
       full).
    */
    int write(const void* buffer, uint32_t count) override;
    //! Write changes into the disk.
    /*!
            Write changes into the disk
    */
    void sync() override;

    //! Check if the file is open.
    /*!
            \return true if the file is open, false otherwise.
    */
    bool isOpen() const;

    //! Get the size of the file
    /*!
            \return Current size of the file
    */
    bool size(int64_t* fileSize) const;

    int64_t size() const override
    {
        int64_t result;
        return size(&result) ? result : -1;
    }

    //! Relocate the file cursor
    /*!
            \param offset
            \param whence
            \return Location of the cursor after relocating it, or uint64_t(-1) in case of an error.
    */
    int64_t seek(int64_t offset, SeekMethod whence = SeekMethod::smBegin) const;

    //! Change the size of the file
    /*!
            The location of the file cursor after calling this function is undefined.
            \param newFileSize New size of the file. This function can both enlarge, as well as reduce the file size.
    */
    bool truncate(uint64_t newFileSize) const;

    //! Mark the file as sparse so that large all-zero regions cost no disk space and no write time.
    /*!
            On NTFS this issues FSCTL_SET_SPARSE; afterwards, a region skipped by extending the file with
            truncate()/seek() becomes a hole that reads back as zeros. On POSIX, sparse files are the
            default, so this is a no-op that reports success. Fails on filesystems without sparse support
            (FAT/exFAT, some network shares) - the caller should then fall back to writing real zeros.
            \return true if the file is (now) sparse-capable, false otherwise.
    */
    bool setSparse() const;

    //! The size of a sector of the volume a file is on, or would be created on.
    /*!
            A write with FILE_FLAG_NO_BUFFERING has to be a whole number of these. Asked of the volume, so the file
            need not exist yet.
            \return The size in bytes, or 0 when it cannot be told (and always 0 outside Windows).
    */
    static uint32_t volumeSectorSize(const char* fName);

    std::string getName() { return m_name; }

    uint64_t pos() const { return m_pos; }

   private:
    // A file inside a disc image (film.iso/BDMV/STREAM/00001.m2ts) is read through its places in the image file
    // (discImage.h); these do the reading for it on every system.
    struct ImageView;
    bool openInImage(const char* fName, unsigned int oflag);
    void closeInImage();
    int readInImage(void* buffer, uint32_t count) const;
    int64_t seekInImage(int64_t offset, SeekMethod whence) const;
    int64_t sizeInImage() const;

    // a file of a dry run (file_dry.cpp)
    struct DryView;
    bool openDry(const char* fName, unsigned int oflag);
    void closeDry();
    int writeDry(uint32_t count);
    int readDry(void* buffer, uint32_t count) const;
    int64_t seekDry(int64_t offset, SeekMethod whence) const;
    int64_t sizeDry() const;
    bool truncateDry(uint64_t newFileSize) const;

    void* m_impl;
    std::string m_name;
    mutable int64_t m_pos;
    mutable bool m_noted = false;                    // this file is noted as read (readFiles)
    mutable std::atomic<bool> m_readFailed = false;  // asked by another thread than the reading one
    ImageView* m_view = nullptr;
    DryView* m_dry = nullptr;
};

class FileFactory
{
   public:
    virtual ~FileFactory() = default;
    virtual AbstractOutputStream* createFile() = 0;
    [[nodiscard]] virtual bool isVirtualFS() const = 0;
};

#endif  // LIBMEDIATION_FILE_H
