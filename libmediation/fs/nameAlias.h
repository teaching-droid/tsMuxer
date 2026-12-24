// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef LIBMEDIATION_NAME_ALIAS_H
#define LIBMEDIATION_NAME_ALIAS_H

#include <string>
#include <vector>

// ** A FILE CAN BE OPENED UNDER A SECOND NAME. ** tsMuxeR chooses the reader of a source by the extension of its name,
// in many places. A source whose content is another container than its name says, as a transport stream that a
// recorder saved as .mpg, is given a second name with the right extension (metaDemuxer.cpp, readAsName), and every
// open, size and existence check of that name is done on the file itself.
namespace nameAlias
{
void add(const std::string& alias, const std::string& real);
// A temporary file and the source it was made from: only the text tsMuxeR prints names the source in its place
void addShown(const std::string& made, const std::string& source);
// The file an alias stands for, or the name itself when it is no alias
std::string resolve(const std::string& name);
// A text with each second name in it replaced by the name of its file, for what tsMuxeR prints: the second name is no
// file a user can find
std::string shown(std::string text);
}  // namespace nameAlias

// ** WHAT A JOB HAS READ IS KNOWN. ** An output is never written over a file the job reads, so each file is noted by
// its own name when it is first read: File does so itself, and what is read in another way (a file stream, another
// program) is noted where it is read. It is noted until stop(), before the first output is opened: later a job also
// reads what it wrote.
namespace readFiles
{
void note(const std::string& name);
void stop();
std::vector<std::string> names();

// While one is there, what this thread reads is not noted: a look into the other files of a folder, of which the job
// may take none
class Pause
{
   public:
    Pause();
    ~Pause();
    Pause(const Pause&) = delete;
    Pause& operator=(const Pause&) = delete;
};
}  // namespace readFiles

// ** A READ THE SYSTEM REFUSED IS KNOWN AT THE END OF THE JOB. ** A bad spot of a drive or a network share that is gone
// looked like the end of the file to whatever read it: a demux wrote tracks cut short and said that it was complete.
// File notes each failed read here, with the system's reason, and the job ends with an error (main.cpp). What a look
// into the other files of a folder meets (readFiles::Pause) is not noted, as the job may take none of them; nor what an
// Aside looks at. The first of them is kept for a caller that finds it needed the file.
namespace failedReads
{
class Aside
{
   public:
    explicit Aside(bool keep = true);  // keep: for takeSkipped
    ~Aside();
    Aside(const Aside&) = delete;
    Aside& operator=(const Aside&) = delete;

   private:
    const bool m_keep;
};
// While one is there, the reads of this thread that fail are told to it alone: for a part that can be left out by
// itself
class Caught
{
   public:
    Caught();
    ~Caught();
    Caught(const Caught&) = delete;
    Caught& operator=(const Caught&) = delete;
    [[nodiscard]] const std::string& reason() const { return m_reason; }  // of the first one; empty when none failed

   private:
    friend void note(const std::string& reason);
    mutable std::string m_reason;  // (note tells it to one that is const for its owner)
    Caught* const m_before;
};
std::string takeSkipped();             // the reason of the first one not noted, or nothing; it is forgotten
void skip(const std::string& reason);  // notes it as one that an Aside met; an empty one is none
void note(const std::string& reason);
bool any();
std::string reason();  // of the first one
}  // namespace failedReads

#endif
