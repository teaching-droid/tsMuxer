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

#endif
