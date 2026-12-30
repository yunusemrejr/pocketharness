// PocketHarness - subprocess primitives: fork/exec, capture, timeout, cancel.
// All subprocess construction is argv-based; no shell string concatenation.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "common.h"

namespace pocket {

struct SpawnOpts;
struct SpawnResult;
// Run a child synchronously. Never invokes a shell.
SpawnResult spawn(const SpawnOpts& opts);

// Input for a child that is talked to while it runs. spawn() writes what is
// added as the child reads it; every call here wakes it at once.
class StdinFeed {
public:
    StdinFeed();
    ~StdinFeed();
    StdinFeed(const StdinFeed&) = delete;
    StdinFeed& operator=(const StdinFeed&) = delete;
    void add(std::string_view data);
    void close();  // end of input; what was added before still arrives
    void wake();   // look at the cancel flag now
private:
    friend SpawnResult spawn(const SpawnOpts& opts);
    std::mutex mu_;
    std::string data_;
    bool closed_ = false;
    int event_ = -1;
};

struct SpawnOpts {
    std::string exe;                       // executable path (execvp lookup if no '/')
    std::vector<std::string> argv;          // argv[0..]; argv[0] usually = exe basename
    // Complete "K=V" environment. Empty = inherit the parent environment.
    std::vector<std::string> env;
    std::string workdir;                   // "" = inherit
    std::string stdinData;                 // fed to child stdin, then EOF
    StdinFeed* feed = nullptr;             // instead of stdinData: input that arrives over time
    long timeoutMs = 0;                    // 0 = no timeout
    size_t outLimit = 1 << 20;             // per-stream capture cap
    bool stopOnLimit = false;             // provider streams: reject oversized responses
    // Bytes of each stream kept in SpawnResult; onChunk still sees everything
    // up to outLimit. For streams that are consumed as they arrive.
    size_t keepLimit = SIZE_MAX;
    std::function<void()> childSetup;      // runs in child before exec (async-safe only)
    std::function<void(std::string_view, bool isErr)> onChunk;  // capped at outLimit per stream
    std::atomic<bool>* cancel = nullptr;   // set true to kill child
    const bool* enough = nullptr;          // onChunk sets it once the rest is not needed: stop, not a failure
    long terminateGraceMs = 750;           // TERM cleanup before KILL; bounded to 0..5000
    // After the leader exits, wait at most this long for inherited pipes to
    // close (background children keep them open). -1 = wait for EOF.
    long lingerMs = -1;
    // Disk guard: stop the tree when the command has consumed more than
    // diskBudgetBytes of free space on diskGuardPath's filesystem, or keeps
    // writing once free space is below diskReserveBytes. 0 = off.
    std::string diskGuardPath;
    uint64_t diskBudgetBytes = 0;
    uint64_t diskReserveBytes = 0;
};

struct SpawnResult {
    bool ok = false;        // process ran to completion (any exit code)
    int exitCode = -1;      // valid when ok && !timedOut && !cancelled && termSig==0
    int termSig = 0;        // killing signal, if any
    bool timedOut = false;
    bool cancelled = false;
    bool truncated = false;  // output hit outLimit
    bool stopped = false;    // `enough` was set; out holds what arrived before
    bool detached = false;   // leader exited; background children still held the pipes
    std::string out;
    std::string err;
    std::string error;  // spawn/wait failure description
    std::string diskGuard;  // non-empty: the disk guard stopped the command (why)
};

// Stop every process group this session spawned that is still alive (tool
// background servers included): TERM, up to graceMs, then KILL. Uses only
// async-signal-safe calls, so fatal-signal handlers may call it.
void killSessionProcesses(long graceMs = 1000);
// A private folder under $TMPDIR, deleted with everything in it when the object
// goes. Only the main thread makes them, so they go in reverse order.
struct ScratchDir {
    std::string path;  // "" = could not be created
    ScratchDir* const outer;
    explicit ScratchDir(const std::string& name);
    ~ScratchDir();
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
};
// Delete them all now, for fatal-signal handlers. Async-signal-safe.
void removeScratch();
// Session-wide backstop for background groups that outlive their tool call:
// while any tracked group lives, poll `paths` and stop every session group
// when free space is below reserveBytes and still falling fast. Idempotent;
// later calls replace the paths/reserve. reserveBytes 0 disables it.
void startDiskWatchdog(std::vector<std::string> paths, uint64_t reserveBytes);
// Start time (clock ticks since boot, /proc/PID/stat field 22) of a live
// process, or 0 when unavailable. Async-signal-safe. Tracked groups record
// their leader's start time so a recycled group number is never signalled.
uint64_t processStartTime(pid_t pid);
// Test seam: register a group with an explicit recorded start time.
void processTestTrackGroup(pid_t pg, uint64_t startTime);
// Free bytes available to unprivileged writers on path's filesystem, or -1.
int64_t diskAvail(const std::string& path);

// Resolve PATH in the child's environment and working directory, before fork.
std::string whichExe(const std::string& name, const std::string& workdir = "",
                     const std::vector<std::string>& env = {});

}  // namespace pocket
