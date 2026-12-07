/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

// TEMPORARY - not for committing. Times the work of a video scan by kind, to see where it goes.
// A timer's time excludes that of the timers started inside it, so that on a thread the kinds add
// up to the time it spent in them.

#include "utils/MemUtils.h"
#include "utils/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>

#if defined(TARGET_POSIX)
#include <pthread.h>
#elif defined(TARGET_WINDOWS)
#include <windows.h>
#if defined(TARGET_WINDOWS_DESKTOP)
#include <psapi.h>
#endif
#endif

namespace SCAN_TIMERS
{
using Clock = std::chrono::steady_clock;

struct Total
{
  Clock::duration time{};
  size_t count{0};
};

inline std::mutex g_lock;
//! By whether it was on the scan thread, and by kind
inline std::map<std::pair<bool, std::string>, Total> g_totals;
inline std::thread::id g_scanThread;
inline std::atomic<bool> g_active{false};

struct Frame
{
  std::string kind;
  Clock::time_point start;
};
inline thread_local std::vector<Frame> t_stack;

//! Whether the scan thread is between two shows' episode runs: from the end of one show's episode
//! run to the start of the next. Written and read on the scan thread only.
inline bool g_betweenShows{false};
inline Clock::time_point g_betweenShowsSince;
//! The scan thread's time in the gap so far, by kind, filed when the gap ends
inline std::map<std::string, Total> g_gapPending;
//! The gaps that ended with another show's episode run
inline Total g_betweenShowsTotal;
inline constexpr const char* BETWEEN_SHOWS{" (between shows)"};

inline void Add(const std::string& kind, Clock::duration time, bool counted)
{
  std::unique_lock lock(g_lock);
  const bool onScanThread{std::this_thread::get_id() == g_scanThread};
  Total& total{onScanThread && g_betweenShows ? g_gapPending[kind]
                                              : g_totals[{onScanThread, kind}]};
  total.time += time;
  if (counted)
    ++total.count;
}

//! The time of the scan thread's running timer so far goes to the side of the gap it fell on
inline void FlushRunningTimer(Clock::time_point now)
{
  if (t_stack.empty())
    return;
  Add(t_stack.back().kind, now - t_stack.back().start, false);
  t_stack.back().start = now;
}

//! A show's episode run ended: the scan thread is between shows until the next one starts
inline void BeginBetweenShows()
{
  if (!g_active || std::this_thread::get_id() != g_scanThread || g_betweenShows)
    return;
  const Clock::time_point now{Clock::now()};
  FlushRunningTimer(now);
  g_betweenShowsSince = now;
  g_betweenShows = true;
}

/*!
 * \brief End a gap between shows. \p counted when another show's episode run starts, so that its
 * time is filed as between shows; otherwise (the source's shows are done) it is filed as usual.
 * \param show the show whose episode run starts, for the log
 */
inline void EndBetweenShows(bool counted, const std::string& show = {})
{
  if (!g_active || std::this_thread::get_id() != g_scanThread || !g_betweenShows)
    return;
  const Clock::time_point now{Clock::now()};
  FlushRunningTimer(now);
  g_betweenShows = false;
  Clock::duration waited{};
  {
    std::unique_lock lock(g_lock);
    for (const auto& [kind, pending] : g_gapPending)
    {
      Total& total{g_totals[{true, counted ? kind + BETWEEN_SHOWS : kind}]};
      total.time += pending.time;
      total.count += pending.count;
      if (kind == "wait for a look-up")
        waited = pending.time;
    }
    g_gapPending.clear();
    if (counted)
    {
      g_betweenShowsTotal.time += now - g_betweenShowsSince;
      ++g_betweenShowsTotal.count;
    }
  }
  if (counted)
    CLog::Log(LOGINFO,
              "Timers (temporary): {:.0f} ms between shows' episode runs before {}, {:.0f} ms of "
              "it waiting for a look-up",
              std::chrono::duration<double, std::milli>(now - g_betweenShowsSince).count(), show,
              std::chrono::duration<double, std::milli>(waited).count());
}

class CTimer
{
public:
  explicit CTimer(const char* kind)
  {
    if (g_active)
      Begin(kind);
  }
  ~CTimer()
  {
    if (!m_on)
      return;
    const Clock::time_point now{Clock::now()};
    Add(t_stack.back().kind, now - t_stack.back().start, true);
    t_stack.pop_back();
    if (!t_stack.empty())
      t_stack.back().start = now;
  }
  CTimer(const CTimer&) = delete;
  CTimer& operator=(const CTimer&) = delete;

protected:
  CTimer() = default;
  void Begin(std::string kind)
  {
    const Clock::time_point now{Clock::now()};
    if (!t_stack.empty())
      Add(t_stack.back().kind, now - t_stack.back().start, false);
    t_stack.push_back({std::move(kind), now});
    m_on = true;
  }

private:
  bool m_on{false};
};

//! Counts n of something as a kind of its own, with no time
inline void Count(const std::string& kind, size_t n)
{
  if (!g_active)
    return;
  std::unique_lock lock(g_lock);
  g_totals[{std::this_thread::get_id() == g_scanThread, kind}].count += n;
}

//! Counts n of something as "<the kind of the timer it runs inside> > <what>" (or "<what>" outside
//! any), with no time
inline void CountWithin(const char* what, size_t n)
{
  if (!g_active)
    return;
  Count(t_stack.empty() ? std::string{what} : t_stack.back().kind + " > " + what, n);
}

//! The calling thread's CPU time so far, in ms
inline double ThreadCpuMs()
{
#if defined(TARGET_POSIX)
  timespec ts{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
#elif defined(TARGET_WINDOWS_DESKTOP)
  FILETIME created;
  FILETIME exited;
  FILETIME kernel;
  FILETIME user;
  if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
    return 0;
  ULARGE_INTEGER k{};
  ULARGE_INTEGER u{};
  k.LowPart = kernel.dwLowDateTime;
  k.HighPart = kernel.dwHighDateTime;
  u.LowPart = user.dwLowDateTime;
  u.HighPart = user.dwHighDateTime;
  return static_cast<double>(k.QuadPart + u.QuadPart) / 10000.0;
#else
  return 0;
#endif
}

//! A probe's reads of the share (SMB), in one of its steps
struct ProbeIo
{
  size_t reads{0};
  size_t bytes{0};
  //! Reads past the first 16 MB of the file
  size_t farReads{0};
  size_t seeks{0};
  //! The reads' own time, and the thread's CPU time in them
  double readWallMs{0};
  double readCpuMs{0};
};

struct ProbeStep
{
  std::string name;
  double wallMs{0};
  double cpuMs{0};
  ProbeIo io;
};

//! The probe the calling thread makes, while a CProbeLog lives on it
struct ProbeRecord
{
  bool on{false};
  std::string container;
  int64_t size{-1};
  std::vector<ProbeStep> steps;
  int current{-1};
  ProbeIo outside;
};
inline thread_local ProbeRecord t_probe;

inline ProbeIo& ProbeIoNow()
{
  return t_probe.current >= 0 ? t_probe.steps[static_cast<size_t>(t_probe.current)].io
                              : t_probe.outside;
}

//! Times a step of the probe the thread makes, wall and CPU, and counts its reads
class CProbeStep
{
public:
  explicit CProbeStep(const char* name)
  {
    if (!g_active || !t_probe.on)
      return;
    m_on = true;
    m_previous = t_probe.current;
    auto it = std::ranges::find(t_probe.steps, std::string_view{name}, &ProbeStep::name);
    if (it == t_probe.steps.end())
    {
      ProbeStep step;
      step.name = name;
      t_probe.steps.push_back(std::move(step));
      it = t_probe.steps.end() - 1;
    }
    m_index = static_cast<int>(it - t_probe.steps.begin());
    t_probe.current = m_index;
    m_wall = Clock::now();
    m_cpu = ThreadCpuMs();
  }
  ~CProbeStep()
  {
    if (!m_on || !t_probe.on)
      return;
    ProbeStep& step{t_probe.steps[static_cast<size_t>(m_index)]};
    step.wallMs += std::chrono::duration<double, std::milli>(Clock::now() - m_wall).count();
    step.cpuMs += ThreadCpuMs() - m_cpu;
    t_probe.current = m_previous;
  }
  CProbeStep(const CProbeStep&) = delete;
  CProbeStep& operator=(const CProbeStep&) = delete;

private:
  bool m_on{false};
  int m_index{-1};
  int m_previous{-1};
  Clock::time_point m_wall;
  double m_cpu{0};
};

//! One read of the share in the probe the thread makes: its time, and what it read
class CProbeRead
{
public:
  CProbeRead() : m_on(t_probe.on)
  {
    if (!m_on)
      return;
    m_wall = Clock::now();
    m_cpu = ThreadCpuMs();
  }
  void Done(int64_t bytes, bool pastFirst16MB)
  {
    if (!m_on || !t_probe.on)
      return;
    ProbeIo& io{ProbeIoNow()};
    io.readWallMs += std::chrono::duration<double, std::milli>(Clock::now() - m_wall).count();
    io.readCpuMs += ThreadCpuMs() - m_cpu;
    if (bytes > 0)
    {
      ++io.reads;
      io.bytes += static_cast<size_t>(bytes);
      if (pastFirst16MB)
        ++io.farReads;
    }
  }

private:
  bool m_on;
  Clock::time_point m_wall;
  double m_cpu{0};
};

inline void ProbeSeek()
{
  if (t_probe.on)
    ++ProbeIoNow().seeks;
}

inline void ProbeContainer(const char* name)
{
  if (t_probe.on && name)
    t_probe.container = name;
}

/*!
 \brief A probe of a file on the calling thread, for as long as it lives: logs one line with its
 container, size, wall and CPU time, and each step's, with its reads of the share
 */
class CProbeLog
{
public:
  explicit CProbeLog(std::string redactedPath)
  {
    if (!g_active)
      return;
    m_on = true;
    t_probe = {};
    t_probe.on = true;
    m_path = std::move(redactedPath);
    m_wall = Clock::now();
    m_cpu = ThreadCpuMs();
  }
  void SetSize(int64_t size)
  {
    if (m_on)
      t_probe.size = size;
  }
  ~CProbeLog()
  {
    if (!m_on)
      return;
    const double wall{std::chrono::duration<double, std::milli>(Clock::now() - m_wall).count()};
    const double cpu{ThreadCpuMs() - m_cpu};
    const auto io{[](const ProbeIo& io)
                  {
                    return fmt::format("{} reads {:.0f} KB ({} far, {:.0f}/{:.0f} ms) {} seeks",
                                       io.reads, static_cast<double>(io.bytes) / 1024, io.farReads,
                                       io.readWallMs, io.readCpuMs, io.seeks);
                  }};
    std::string line{fmt::format("Probe (temporary): [{}] {:.1f} MB, {:.0f}/{:.0f} ms",
                                 t_probe.container.empty() ? "?" : t_probe.container,
                                 static_cast<double>(t_probe.size) / 1048576, wall, cpu)};
    for (const ProbeStep& step : t_probe.steps)
      line += fmt::format(" | {} {:.0f}/{:.0f} ms, {}", step.name, step.wallMs, step.cpuMs,
                          io(step.io));
    if (t_probe.outside.reads > 0 || t_probe.outside.seeks > 0)
      line += fmt::format(" | other {}", io(t_probe.outside));
    CLog::Log(LOGINFO, "{} | {}", line, m_path);
    t_probe = {};
  }
  CProbeLog(const CProbeLog&) = delete;
  CProbeLog& operator=(const CProbeLog&) = delete;

private:
  bool m_on{false};
  std::string m_path;
  Clock::time_point m_wall;
  double m_cpu{0};
};

//! Times work done for the timer it runs inside as "<that timer's kind> > <what>" (or "<what>"
//! outside any), so that the database's statements and commits are told apart by what made them
class CWithin : public CTimer
{
public:
  explicit CWithin(const char* what)
  {
    if (g_active)
      Begin(t_stack.empty() ? std::string{what} : t_stack.back().kind + " > " + what);
  }
};

//! Times a listing as "directory", but a plugin's (a python scraper's search or episode guide) as
//! "<the call's kind> > plugin", so that the scraper's time isn't counted as listing folders
class CListingTimer : public CTimer
{
public:
  explicit CListingTimer(bool plugin)
  {
    if (!g_active)
      return;
    if (!plugin)
      Begin("directory");
    else
      Begin(t_stack.empty() ? std::string{"plugin"} : t_stack.back().kind + " > plugin");
  }
};

//! Logs how long a step that runs outside a scan took
class CLoggedTimer
{
public:
  explicit CLoggedTimer(const char* what) : m_what(what) {}
  ~CLoggedTimer()
  {
    CLog::Log(LOGINFO, "Timer (temporary): {} took {:.1f} ms", m_what,
              std::chrono::duration<double, std::milli>(Clock::now() - m_start).count());
  }
  CLoggedTimer(const CLoggedTimer&) = delete;
  CLoggedTimer& operator=(const CLoggedTimer&) = delete;

private:
  const char* m_what;
  Clock::time_point m_start{Clock::now()};
};

//! The kind of thread a scanner thread is, for the lock timers
inline thread_local const char* t_kind{nullptr};

//! Names the calling thread's kind while it lives
class CThreadKind
{
public:
  explicit CThreadKind(const char* kind) { t_kind = kind; }
  ~CThreadKind() { t_kind = nullptr; }
  CThreadKind(const CThreadKind&) = delete;
  CThreadKind& operator=(const CThreadKind&) = delete;
};

//! The calling thread's name as the system has it (Kodi names its threads), read once. Held in
//! trivially destructible thread_locals, as global objects' destructors take timed locks.
inline std::string SystemThreadName()
{
  thread_local char name[64]{};
  thread_local bool read{false};
  if (!read)
  {
    read = true;
    // Android has it from API level 26
#if defined(TARGET_POSIX) && !(defined(TARGET_ANDROID) && __ANDROID_API__ < 26)
    pthread_getname_np(pthread_self(), name, sizeof(name));
#elif defined(TARGET_WINDOWS)
    PWSTR description{nullptr};
    if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &description)) && description)
    {
      size_t i{0};
      for (const wchar_t* c{description}; *c && i + 1 < sizeof(name); ++c)
        name[i++] = static_cast<char>(*c < 128 ? *c : '?');
      LocalFree(description);
    }
#endif
  }
  return name;
}

//! The calling thread's kind: the scanner's own, else the scan thread, else its system name
inline std::string ThreadKind()
{
  if (t_kind)
    return t_kind;
  if (std::this_thread::get_id() == g_scanThread)
    return "scan";
  const std::string name{SystemThreadName()};
  return name.empty() ? std::string{"other"} : name;
}

struct LockTotal
{
  size_t count{0};
  Clock::duration wait{};
  Clock::duration hold{};
  Clock::duration longestHold{};
};

inline std::mutex g_lockTotalsLock;
//! By the lock, the function taking it and the kind of thread
inline std::map<std::tuple<std::string, std::string, std::string>, LockTotal> g_lockTotals;

inline void AddLock(const char* lock,
                    const char* function,
                    Clock::duration wait,
                    Clock::duration hold)
{
  const std::string kind{ThreadKind()};
  std::unique_lock guard(g_lockTotalsLock);
  LockTotal& total{g_lockTotals[{lock, function, kind}]};
  ++total.count;
  total.wait += wait;
  total.hold += hold;
  total.longestHold = (std::max)(total.longestHold, hold);
}

/*!
 \brief Takes a lock as std::unique_lock does, and adds how long it was waited for and held to the
 totals while a scan is timed. Only the outermost hold of a recursive lock on a thread is counted.
 */
template<typename Mutex>
class CTimedLock
{
public:
  CTimedLock(Mutex& mutex, const char* lock, const char* function)
    : m_mutex(&mutex), m_lock(lock), m_function(function)
  {
    this->lock();
  }
  //! Takes the lock later, with lock(), as std::unique_lock does with std::defer_lock
  CTimedLock(Mutex& mutex, std::defer_lock_t, const char* lock, const char* function)
    : m_mutex(&mutex), m_lock(lock), m_function(function)
  {
  }
  //! Takes the lock only if it is free, as std::unique_lock does with std::try_to_lock
  CTimedLock(Mutex& mutex, std::try_to_lock_t, const char* lock, const char* function)
    : m_mutex(&mutex), m_lock(lock), m_function(function)
  {
    if (!m_mutex->try_lock())
      return;
    m_owns = true;
    m_outer = Depth()++ == 0;
    m_since = Clock::now();
    m_wait = {};
  }
  CTimedLock(CTimedLock&& other) noexcept { *this = std::move(other); }
  CTimedLock& operator=(CTimedLock&& other) noexcept
  {
    if (this != &other)
    {
      if (m_owns)
        unlock();
      m_mutex = other.m_mutex;
      m_lock = other.m_lock;
      m_function = other.m_function;
      m_owns = other.m_owns;
      m_outer = other.m_outer;
      m_since = other.m_since;
      m_wait = other.m_wait;
      m_asked = other.m_asked;
      other.m_owns = false;
    }
    return *this;
  }
  ~CTimedLock()
  {
    if (m_owns)
      unlock();
  }
  CTimedLock(const CTimedLock&) = delete;
  CTimedLock& operator=(const CTimedLock&) = delete;

  void lock()
  {
    const Clock::time_point asked{Clock::now()};
    m_mutex->lock();
    m_owns = true;
    m_outer = Depth()++ == 0;
    m_since = Clock::now();
    m_wait = m_since - asked;
  }
  void unlock()
  {
    const Clock::time_point now{Clock::now()};
    --Depth();
    if (m_outer && g_active)
      AddLock(m_lock, m_function, m_wait, now - m_since);
    m_owns = false;
    m_mutex->unlock();
  }
  //! Takes the lock only if it is free; the wait counted runs from the first try since it was let go
  bool try_lock()
  {
    const Clock::time_point now{Clock::now()};
    if (m_asked == Clock::time_point{})
      m_asked = now;
    if (!m_mutex->try_lock())
      return false;
    m_owns = true;
    m_outer = Depth()++ == 0;
    m_since = Clock::now();
    m_wait = m_since - m_asked;
    m_asked = {};
    return true;
  }
  bool owns_lock() const { return m_owns; }

private:
  //! Trivially destructible, as global objects' destructors take these locks after the thread's
  //! other thread_locals are gone
  int& Depth()
  {
    struct Entry
    {
      const void* mutex;
      int depth;
    };
    thread_local Entry entries[16]{};
    thread_local int overflow{0};
    for (Entry& entry : entries)
      if (entry.mutex == m_mutex)
        return entry.depth;
    for (Entry& entry : entries)
      if (entry.depth == 0)
      {
        entry.mutex = m_mutex;
        return entry.depth;
      }
    return overflow;
  }

  Mutex* m_mutex{nullptr};
  const char* m_lock{nullptr};
  const char* m_function{nullptr};
  bool m_owns{false};
  bool m_outer{false};
  Clock::time_point m_since;
  Clock::duration m_wait{};
  Clock::time_point m_asked{};
};

/*!
 \brief Takes a lock as std::unique_lock does, and adds how long it was waited for to the totals
 only where another thread held it, so that a lock taken very often costs no more than a try_lock.
 Its holds aren't timed. A wait is added once the lock is let go, so as not to hold it longer.
 */
template<typename Mutex>
class CContendedLock
{
public:
  CContendedLock(Mutex& mutex, const char* lock, const char* function)
    : m_mutex(mutex), m_lock(lock), m_function(function)
  {
    if (m_mutex.try_lock())
      return;
    const Clock::time_point asked{Clock::now()};
    m_mutex.lock();
    m_wait = Clock::now() - asked;
  }
  ~CContendedLock()
  {
    m_mutex.unlock();
    if (m_wait && g_active)
      AddLock(m_lock, m_function, *m_wait, Clock::duration{});
  }
  CContendedLock(const CContendedLock&) = delete;
  CContendedLock& operator=(const CContendedLock&) = delete;

private:
  Mutex& m_mutex;
  const char* m_lock;
  const char* m_function;
  std::optional<Clock::duration> m_wait;
};

//! The process's memory, in bytes: what it has in RAM, and what is its own (private bytes on
//! Windows, anonymous memory in RAM on Linux)
struct ProcessMemory
{
  uint64_t resident{0};
  uint64_t own{0};
};

inline std::optional<ProcessMemory> ReadProcessMemory()
{
#if defined(TARGET_WINDOWS_DESKTOP)
  PROCESS_MEMORY_COUNTERS_EX counters{};
  if (!GetProcessMemoryInfo(GetCurrentProcess(),
                            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                            sizeof(counters)))
    return std::nullopt;
  return ProcessMemory{counters.WorkingSetSize, counters.PrivateUsage};
#elif defined(TARGET_POSIX)
  std::ifstream status{"/proc/self/status"};
  if (!status)
    return std::nullopt;
  ProcessMemory memory;
  bool found{false};
  std::string line;
  while (std::getline(status, line))
  {
    unsigned long long kb{0};
    if (std::sscanf(line.c_str(), "VmRSS: %llu kB", &kb) == 1)
    {
      memory.resident = kb * 1024;
      found = true;
    }
    else if (std::sscanf(line.c_str(), "RssAnon: %llu kB", &kb) == 1)
      memory.own = kb * 1024;
  }
  return found ? std::optional<ProcessMemory>{memory} : std::nullopt;
#else
  return std::nullopt;
#endif
}

inline std::string FormatMemory(const std::optional<ProcessMemory>& memory)
{
  if (!memory)
    return "unknown";
  return fmt::format("resident {:.0f} MB, private {:.0f} MB",
                     static_cast<double>(memory->resident) / 1048576,
                     static_cast<double>(memory->own) / 1048576);
}

struct MemoryPeak
{
  uint64_t bytes{0};
  std::string when;
};
inline std::optional<ProcessMemory> g_memoryStart;
inline MemoryPeak g_peakResident;
inline MemoryPeak g_peakOwn;
//! The shows looked up ahead and not yet added, whose look-ups are held
inline std::atomic<int> g_showsHeld{0};

//! Note the process's memory now, at \p when, and log it too if \p log
inline void SampleMemory(const std::string& when, bool log)
{
  if (!g_active)
    return;
  CTimer scanTimer{"memory sample"};
  const std::optional<ProcessMemory> memory{ReadProcessMemory()};
  if (!memory)
    return;
  {
    std::unique_lock lock(g_lock);
    if (memory->resident > g_peakResident.bytes)
      g_peakResident = {memory->resident, when};
    if (memory->own > g_peakOwn.bytes)
      g_peakOwn = {memory->own, when};
  }
  if (log)
    CLog::Log(LOGINFO, "Memory (temporary): {}: {}; {} shows looked up ahead held", when,
              FormatMemory(memory), g_showsHeld.load());
}

//! Start timing a scan run on the calling thread
inline void Start()
{
  const std::optional<ProcessMemory> memory{ReadProcessMemory()};
  KODI::MEMORY::MemoryStatus system{};
  KODI::MEMORY::GetMemoryStatus(&system);
  {
    std::unique_lock lock(g_lock);
    g_totals.clear();
    {
      std::unique_lock guard(g_lockTotalsLock);
      g_lockTotals.clear();
    }
    g_memoryStart = memory;
    g_peakResident = {memory ? memory->resident : 0, "the start"};
    g_peakOwn = {memory ? memory->own : 0, "the start"};
    g_showsHeld = 0;
    g_betweenShows = false;
    g_gapPending.clear();
    g_betweenShowsTotal = {};
    g_scanThread = std::this_thread::get_id();
    g_active = true;
  }
  CLog::Log(LOGINFO,
            "Memory (temporary): at the start: {}; the system has {:.0f} MB, {:.0f} MB free",
            FormatMemory(memory), static_cast<double>(system.totalPhys) / 1048576,
            static_cast<double>(system.availPhys) / 1048576);
}

//! Stop timing, and say where the scan's time went
inline std::string Stop(Clock::duration scan)
{
  const std::optional<ProcessMemory> end{ReadProcessMemory()};
  // A gap after the last show's episodes isn't between shows
  EndBetweenShows(false);
  g_active = false;
  std::unique_lock lock(g_lock);
  const auto seconds{[](Clock::duration time)
                     { return std::chrono::duration<double>(time).count(); }};
  std::string scanThread;
  std::string workers;
  std::string betweenShows;
  Clock::duration timed{};
  Clock::duration timedBetweenShows{};
  const std::string suffix{BETWEEN_SHOWS};
  for (const auto& [key, total] : g_totals)
  {
    const auto& [onScanThread, kind] = key;
    std::string& line{onScanThread ? scanThread : workers};
    line += fmt::format(" | {} {:.1f} s ({})", kind, seconds(total.time), total.count);
    if (onScanThread)
      timed += total.time;
    if (onScanThread && kind.ends_with(suffix))
    {
      betweenShows +=
          fmt::format(" | {} {:.1f} s ({})", kind.substr(0, kind.size() - suffix.size()),
                      seconds(total.time), total.count);
      timedBetweenShows += total.time;
    }
  }
  std::string betweenShowsLine;
  if (g_betweenShowsTotal.count > 0)
    betweenShowsLine =
        fmt::format("\n  between shows' episode runs, on the scan thread: {} gaps, {:.1f} s{} | "
                    "untimed {:.1f} s",
                    g_betweenShowsTotal.count, seconds(g_betweenShowsTotal.time), betweenShows,
                    seconds(g_betweenShowsTotal.time - timedBetweenShows));
  std::string locks;
  {
    std::unique_lock guard(g_lockTotalsLock);
    std::vector<std::pair<std::tuple<std::string, std::string, std::string>, LockTotal>> sorted(
        g_lockTotals.begin(), g_lockTotals.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b)
                      { return a.second.wait + a.second.hold > b.second.wait + b.second.hold; });
    for (const auto& [key, total] : sorted)
    {
      const auto& [lock, function, kind] = key;
      locks += fmt::format("\n    {} {} [{}]: {} times, waited {:.1f} s, held {:.1f} s, longest {:.0f} ms",
                           lock, function, kind, total.count, seconds(total.wait),
                           seconds(total.hold), seconds(total.longestHold) * 1000);
    }
  }
  const std::string memory{fmt::format(
      "at the start {}; peak resident {:.0f} MB ({}), peak private {:.0f} MB ({}); at the end {}",
      FormatMemory(g_memoryStart), static_cast<double>(g_peakResident.bytes) / 1048576,
      g_peakResident.when, static_cast<double>(g_peakOwn.bytes) / 1048576, g_peakOwn.when,
      FormatMemory(end))};
  return fmt::format("scan {:.1f} s\n  scan thread:{} | other {:.1f} s\n  other threads, summed:{}"
                     "{}\n  memory: {}\n  locks:{}",
                     seconds(scan), scanThread, seconds(scan - timed), workers, betweenShowsLine,
                     memory, locks.empty() ? std::string{" none"} : locks);
}

//! Images queued to be cached in the background and not yet done, whoever queued them
inline std::atomic<int64_t> g_imagesQueued{0};
//! Whether memory is sampled as the images queued when a scan ended are cached
inline std::atomic<bool> g_drainSampling{false};
//! Images cached since the scan ended
inline std::atomic<int64_t> g_imagesCachedSinceScan{0};
//! How many images cached after a scan between memory samples
constexpr int64_t SAMPLE_EVERY_IMAGES{500};

//! An image queued to be cached in the background
inline void ImageQueued()
{
  ++g_imagesQueued;
}

/*!
 \brief Logs the process's memory and the images still to cache once a scan has queued its art,
 and has memory logged again as they are cached: every SAMPLE_EVERY_IMAGES of them, and once none
 is left
 */
inline void ScanArtQueued()
{
  g_imagesCachedSinceScan = 0;
  const int64_t queued{g_imagesQueued.load()};
  CLog::Log(LOGINFO, "Memory (temporary): the scan's art queued: {}; {} images to cache",
            FormatMemory(ReadProcessMemory()), queued);
  g_drainSampling = queued > 0;
}

//! An image cached in the background, or given up
inline void ImageCached()
{
  const int64_t queued{--g_imagesQueued};
  if (!g_drainSampling)
    return;
  const int64_t cached{++g_imagesCachedSinceScan};
  if (queued <= 0)
  {
    if (g_drainSampling.exchange(false))
      CLog::Log(LOGINFO,
                "Memory (temporary): after the scan, the image cache is done ({} images): {}",
                cached, FormatMemory(ReadProcessMemory()));
  }
  else if (cached % SAMPLE_EVERY_IMAGES == 0)
    CLog::Log(LOGINFO, "Memory (temporary): after the scan, {} images cached, {} to go: {}", cached,
              queued, FormatMemory(ReadProcessMemory()));
}
} // namespace SCAN_TIMERS
