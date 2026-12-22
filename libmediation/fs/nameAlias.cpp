// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "nameAlias.h"

#include <map>
#include <mutex>
#include <set>
#include <utility>

namespace
{
// The readers open their files on threads of their own, so the table is read under a lock
std::mutex& lock()
{
    static std::mutex m;
    return m;
}
std::map<std::string, std::string>& table()
{
    static std::map<std::string, std::string> t;
    return t;
}
std::map<std::string, std::string>& shownOnly()
{
    static std::map<std::string, std::string> t;
    return t;
}
}  // namespace

namespace nameAlias
{
void add(const std::string& alias, const std::string& real)
{
    std::lock_guard<std::mutex> guard(lock());
    table()[alias] = real;
}

void addShown(const std::string& made, const std::string& source)
{
    std::lock_guard<std::mutex> guard(lock());
    shownOnly()[made] = source;
}

std::string resolve(const std::string& name)
{
    std::lock_guard<std::mutex> guard(lock());
    const auto it = table().find(name);
    return it == table().end() ? name : it->second;
}

std::string shown(std::string text)
{
    std::lock_guard<std::mutex> guard(lock());
    for (const auto* names : {&shownOnly(), &table()})
        for (const auto& [alias, real] : *names)
            for (size_t pos = text.find(alias); pos != std::string::npos; pos = text.find(alias, pos + real.size()))
                text.replace(pos, alias.size(), real);
    return text;
}
}  // namespace nameAlias

namespace
{
struct ReadNames
{
    std::mutex lock;
    std::set<std::string> known;
    std::vector<std::string> names;
    bool stopped = false;
    bool failed = false;  // failedReads
    std::string failure;
    std::string skipped;  // failedReads::takeSkipped
};
// never destroyed: a static object may read a file while the program ends
ReadNames& readNames()
{
    static auto* names = new ReadNames;
    return *names;
}
thread_local int paused = 0;
thread_local int aside = 0;  // failedReads::Aside
thread_local int unkept = 0;
thread_local failedReads::Caught* caught = nullptr;
}  // namespace

namespace readFiles
{
void note(const std::string& name)
{
    if (paused > 0 || name.empty())
        return;
    const std::string real = nameAlias::resolve(name);
    ReadNames& read = readNames();
    const std::lock_guard<std::mutex> guard(read.lock);
    if (!read.stopped && read.known.insert(real).second)
        read.names.push_back(real);
}

void stop()
{
    ReadNames& read = readNames();
    const std::lock_guard<std::mutex> guard(read.lock);
    read.stopped = true;
}

std::vector<std::string> names()
{
    ReadNames& read = readNames();
    const std::lock_guard<std::mutex> guard(read.lock);
    return read.names;
}

Pause::Pause() { ++paused; }
Pause::~Pause() { --paused; }
}  // namespace readFiles

namespace failedReads
{
Aside::Aside(const bool keep) : m_keep(keep)
{
    ++aside;
    if (!m_keep)
        ++unkept;
}

Aside::~Aside()
{
    --aside;
    if (!m_keep)
        --unkept;
}

Caught::Caught() : m_before(std::exchange(caught, this)) {}
Caught::~Caught() { caught = m_before; }

void skip(const std::string& reason)
{
    const Aside look;
    if (!reason.empty())
        note(reason);
}

std::string takeSkipped()
{
    ReadNames& read = readNames();
    const std::lock_guard<std::mutex> guard(read.lock);
    return std::exchange(read.skipped, {});
}

void note(const std::string& reason)
{
    if (caught)
    {
        if (caught->m_reason.empty())
            caught->m_reason = reason;
        return;
    }
    ReadNames& read = readNames();
    const std::lock_guard<std::mutex> guard(read.lock);
    if (paused > 0 || aside > 0)
    {
        if (read.skipped.empty() && unkept == 0)
            read.skipped = reason;
        return;
    }
    if (!read.failed)
        read.failure = reason;
    read.failed = true;
}

bool any()
{
    ReadNames& read = readNames();
    const std::lock_guard<std::mutex> guard(read.lock);
    return read.failed;
}

std::string reason()
{
    ReadNames& read = readNames();
    const std::lock_guard<std::mutex> guard(read.lock);
    return read.failure;
}
}  // namespace failedReads
