// PocketHarness - subprocess implementation.
#include "process.h"

#include <algorithm>
#include <chrono>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <deque>
#include <exception>
#include <mutex>
#include <thread>

namespace pocket {

namespace {
template <typename F> struct ScopeExit {
    F action;
    ~ScopeExit() noexcept { action(); }
};
// Process groups this session started that may still hold members (a tool's
// backgrounded server outlives its call). Lock-free slots: the fatal-signal
// path reads them.
//
// A slot is held for as long as its group is alive, so this bounds the number
// of *simultaneously live* groups, not the number of spawns — a long goal that
// leaves dev servers running across a whole session accumulates them. 1024
// slots is 4 KiB of static memory and far above any realistic count; a full
// table still degrades safely (the group is simply not tracked), it just stops
// being reaped on abnormal exit.
constexpr int kGroupSlots = 1024;
std::atomic<pid_t> g_groups[kGroupSlots];
// Leader start time (clock ticks since boot) captured when the group was
// registered, parallel to g_groups. A numeric pgid alone cannot say whether it
// still names OUR group: once every member exits the kernel may reuse the
// number for an unrelated same-user group. 0 = unknown.
std::atomic<uint64_t> g_groupStart[kGroupSlots];

bool groupAlive(pid_t pg) { return kill(-pg, 0) == 0 || errno != ESRCH; }

// A group is "ours" unless its leader process exists with a DIFFERENT start
// time than the one recorded at registration (the number was recycled). An
// absent leader (reaped while members remain) is the normal background-server
// case and stays ours. Async-signal-safe: raw syscalls and a stack buffer.
bool groupStillOurs(int slot, pid_t pg) {
    uint64_t was = g_groupStart[slot].load();
    if (was == 0) return true;
    uint64_t now = processStartTime(pg);
    return now == 0 || now == was;
}

void trackGroup(pid_t pg, uint64_t startTime) {
    // Claim a free slot with no syscalls first. Pruning costs one kill(2) per
    // occupied slot, and doing that on every spawn put ~512 syscalls between
    // each tool launch and its first poll. A few rotating slots are pruned
    // per spawn instead, so retired groups do not linger until the table fills.
    static std::atomic<unsigned> cursor{0};
    for (int i = 0; i < 8; ++i) {
        unsigned at = cursor.fetch_add(1) % kGroupSlots;
        pid_t old = g_groups[at].load();
        if (old > 0 && (!groupAlive(old) || !groupStillOurs((int)at, old))) {
            if (g_groups[at].compare_exchange_strong(old, 0)) g_groupStart[at] = 0;
        }
    }
    auto claim = [&] {
        for (int i = 0; i < kGroupSlots; ++i) {
            pid_t empty = 0;
            if (g_groups[i].compare_exchange_strong(empty, pg)) { g_groupStart[i] = startTime; return true; }
        }
        return false;
    };
    if (claim()) return;
    // Table full: reclaim slots whose group is gone (pgids get reused).
    for (int i = 0; i < kGroupSlots; ++i) {
        pid_t old = g_groups[i].load();
        if (old > 0 && (!groupAlive(old) || !groupStillOurs(i, old))) g_groups[i].compare_exchange_strong(old, 0);
    }
    claim();  // still full only with 256 genuinely live groups
}

void untrackGroup(pid_t pg) {
    for (int i = 0; i < kGroupSlots; ++i) {
        pid_t cur = pg;
        if (g_groups[i].compare_exchange_strong(cur, 0)) { g_groupStart[i] = 0; return; }
    }
}

bool anyGroupAlive() {
    for (int i = 0; i < kGroupSlots; ++i) {
        pid_t pg = g_groups[i].load();
        if (pg > 0 && groupAlive(pg) && groupStillOurs(i, pg)) return true;
    }
    return false;
}

std::string gib(int64_t bytes) {
    char b[32];
    snprintf(b, sizeof(b), "%.1f GiB", (double)bytes / (1LL << 30));
    return b;
}

// Below the reserve a command may still write this much before it is stopped,
// so short commands keep working on an already tight disk.
constexpr int64_t kLowDiskSlack = 256LL << 20;
// Watchdog: below the reserve, this much consumed within kTripWindowMs trips it.
constexpr int64_t kTripDrop = 1LL << 30;
constexpr int64_t kTripWindowMs = 30000;

std::atomic<unsigned> g_diskTrips{0};  // bumped each time the watchdog stops the session's groups
struct Watch {
    std::mutex m;
    std::vector<std::string> paths;
    uint64_t reserve = 0;
    bool started = false;
};
// Never destroyed: the watchdog thread is detached, so it can still be reading
// this while the process runs its static destructors.
Watch& g_watch = *new Watch;

void watchdogLoop() {
    std::vector<std::deque<std::pair<int64_t, int64_t>>> hist;  // per path: (ms, avail)
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        std::vector<std::string> paths;
        int64_t reserve;
        {
            std::lock_guard<std::mutex> lock(g_watch.m);
            paths = g_watch.paths;
            reserve = (int64_t)g_watch.reserve;
        }
        if (hist.size() != paths.size() || reserve <= 0 || !anyGroupAlive()) {
            hist.assign(paths.size(), {});
            continue;
        }
        int64_t now = nowMs();
        bool trip = false;
        for (size_t i = 0; i < paths.size(); ++i) {
            int64_t avail = diskAvail(paths[i]);
            if (avail < 0) continue;
            auto& h = hist[i];
            while (!h.empty() && now - h.front().first > kTripWindowMs) h.pop_front();
            h.emplace_back(now, avail);
            int64_t peak = 0;
            for (const auto& [t, a] : h) peak = std::max(peak, a);
            if (avail < reserve && peak - avail >= kTripDrop) trip = true;
        }
        if (trip) {
            g_diskTrips.fetch_add(1);
            killSessionProcesses(1000);
            hist.assign(paths.size(), {});
        }
    }
}
}  // namespace

uint64_t processStartTime(pid_t pid) {
    if (pid <= 0) return 0;
    char path[40] = "/proc/";
    size_t n = 6;
    char digits[12];
    int d = 0;
    for (long v = pid; v > 0 && d < 11; v /= 10) digits[d++] = (char)('0' + v % 10);
    while (d > 0) path[n++] = digits[--d];
    static const char tail[] = "/stat";
    for (size_t i = 0; i < sizeof(tail); ++i) path[n++] = tail[i];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[1024];
    ssize_t got = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (got <= 0) return 0;
    buf[got] = 0;
    // comm may hold spaces and parentheses: fields resume after the LAST ')'.
    char* p = nullptr;
    for (char* q = buf; *q; ++q) if (*q == ')') p = q;
    if (!p) return 0;
    ++p;
    // starttime is field 22; after the ')' field 3 (state) is the first token.
    for (int field = 3; field < 22; ++field) {
        while (*p == ' ') ++p;
        while (*p && *p != ' ') ++p;
    }
    while (*p == ' ') ++p;
    uint64_t v = 0;
    bool any = false;
    for (; *p >= '0' && *p <= '9'; ++p) { v = v * 10 + (uint64_t)(*p - '0'); any = true; }
    return any ? v : 0;
}

void processTestTrackGroup(pid_t pg, uint64_t startTime) { trackGroup(pg, startTime); }

int64_t diskAvail(const std::string& path) {
    struct statvfs sv{};
    if (path.empty() || statvfs(path.c_str(), &sv) != 0) return -1;
    return (int64_t)sv.f_bavail * (int64_t)sv.f_frsize;
}

void startDiskWatchdog(std::vector<std::string> paths, uint64_t reserveBytes) {
    std::lock_guard<std::mutex> lock(g_watch.m);
    g_watch.paths = std::move(paths);
    g_watch.reserve = reserveBytes;
    if (g_watch.started || reserveBytes == 0) return;
    g_watch.started = true;
    std::thread(watchdogLoop).detach();
}

void killSessionProcesses(long graceMs) {
    bool any = false;
    for (int i = 0; i < kGroupSlots; ++i) {
        pid_t pg = g_groups[i].load();
        if (pg <= 0) continue;
        // A recycled number belongs to someone else: forget it, never signal.
        if (!groupStillOurs(i, pg)) { g_groups[i].compare_exchange_strong(pg, 0); g_groupStart[i] = 0; continue; }
        if (kill(-pg, SIGTERM) == 0) { kill(-pg, SIGCONT); any = true; }
    }
    if (!any) return;
    for (long waited = 0; waited < graceMs; waited += 25) {
        bool alive = false;
        for (int i = 0; i < kGroupSlots; ++i) {
            pid_t pg = g_groups[i].load();
            if (pg > 0 && groupAlive(pg) && groupStillOurs(i, pg)) alive = true;
        }
        if (!alive) break;
        struct timespec ts{0, 25 * 1000 * 1000};
        nanosleep(&ts, nullptr);
    }
    for (int i = 0; i < kGroupSlots; ++i) {
        pid_t pg = g_groups[i].exchange(0);
        if (pg > 0 && groupStillOurs(i, pg)) kill(-pg, SIGKILL);
        g_groupStart[i] = 0;
    }
}

namespace {
std::atomic<ScratchDir*> g_scratch{nullptr};  // the innermost one

// System calls and a stack buffer only. False when something stayed.
bool removeAt(int parent, const char* name) {
    if (unlinkat(parent, name, 0) == 0) return true;
    const int dir = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return false;
    (void)!fchmod(dir, 0700);  // tools leave read-only folders, such as Go's module cache
    bool gone = false;
    for (bool progress = true; progress && !gone;) {
        progress = false;
        lseek(dir, 0, SEEK_SET);
        alignas(dirent64) char buf[2048];
        for (long n; (n = syscall(SYS_getdents64, dir, buf, sizeof buf)) > 0;)
            for (long at = 0; at < n;) {
                const auto* entry = reinterpret_cast<const dirent64*>(buf + at);
                at += entry->d_reclen;
                if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
                    progress |= removeAt(dir, entry->d_name);
            }
        gone = unlinkat(parent, name, AT_REMOVEDIR) == 0;
    }
    close(dir);
    return gone;
}
}  // namespace

ScratchDir::ScratchDir(const std::string& name) : outer(g_scratch) {
    const char* base = getenv("TMPDIR");
    std::string dir = std::string(base && *base ? base : "/tmp") + "/" + name + "-XXXXXX";
    if (mkdtemp(dir.data())) path = std::move(dir);
    g_scratch = this;
}

ScratchDir::~ScratchDir() {
    if (!path.empty()) removeAt(AT_FDCWD, path.c_str());
    g_scratch = outer;
}

void removeScratch() {
    for (const ScratchDir* s = g_scratch; s; s = s->outer)
        if (!s->path.empty()) removeAt(AT_FDCWD, s->path.c_str());
}

std::string whichExe(const std::string& name, const std::string& workdir,
                     const std::vector<std::string>& env) {
    if (name.find('/') != std::string::npos) return name;
    const char* path = env.empty() ? getenv("PATH") : nullptr;
    for (const auto& e : env)
        if (startsWith(e, "PATH=")) { path = e.c_str() + 5; break; }
    std::string dirs = path ? path : "/usr/bin:/bin";
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) return "";
    std::string base = workdir.empty() ? cwd : workdir;
    if (base[0] != '/') base = std::string(cwd) + "/" + base;
    size_t i = 0;
    while (i <= dirs.size()) {
        size_t j = dirs.find(':', i);
        if (j == std::string::npos) j = dirs.size();
        std::string dir = dirs.substr(i, j - i);
        if (dir.empty()) dir = ".";
        if (dir[0] != '/') dir = base + "/" + dir;
        std::string cand = dir + "/" + name;
        if (access(cand.c_str(), X_OK) == 0) return cand;
        i = j + 1;
    }
    return "";  // never fall back to an executable in an unsearched working directory
}

StdinFeed::StdinFeed() : event_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
StdinFeed::~StdinFeed() { if (event_ >= 0) ::close(event_); }
void StdinFeed::wake() {
    const uint64_t one = 1;
    if (event_ >= 0) (void)!write(event_, &one, sizeof one);
}
void StdinFeed::add(std::string_view data) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!closed_) data_.append(data);
    }
    wake();
}
void StdinFeed::close() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        closed_ = true;
    }
    wake();
}

SpawnResult spawn(const SpawnOpts& opts) {
    SpawnResult r;
    if (opts.cancel && opts.cancel->load()) { r.cancelled = true; return r; }
    // Prepare allocations before fork: the TUI may have other threads.
    std::vector<char*> argv, envp;
    for (const auto& a : opts.argv) argv.push_back(const_cast<char*>(a.c_str()));
    if (argv.empty()) argv.push_back(const_cast<char*>(opts.exe.c_str()));
    argv.push_back(nullptr);
    for (const auto& e : opts.env) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);
    std::string exe = whichExe(opts.exe, opts.workdir, opts.env);
    int pin[2] = {-1, -1}, pout[2] = {-1, -1}, perr[2] = {-1, -1};
    if (pipe2(pin, O_CLOEXEC) != 0 || pipe2(pout, O_CLOEXEC) != 0 || pipe2(perr, O_CLOEXEC) != 0) {
        for (int fd : {pin[0], pin[1], pout[0], pout[1], perr[0], perr[1]})
            if (fd >= 0) close(fd);
        r.error = "pipe failed";
        return r;
    }
    // Non-blocking parent ends.
    fcntl(pin[1], F_SETFL, O_NONBLOCK);
    fcntl(pout[0], F_SETFL, O_NONBLOCK);
    fcntl(perr[0], F_SETFL, O_NONBLOCK);

    // A child starts with our handlers. A cancellation that reached it before it
    // dropped them made it stop this session's processes in our name, so signals
    // wait until then.
    sigset_t all, mask;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &mask);
    pid_t spawningPid = getpid();
    pid_t pid = fork();
    if (pid != 0) pthread_sigmask(SIG_SETMASK, &mask, nullptr);
    if (pid < 0) {
        r.error = "fork failed";
        close(pin[0]);
        close(pin[1]);
        close(pout[0]);
        close(pout[1]);
        close(perr[0]);
        close(perr[1]);
        return r;
    }
    if (pid == 0) {
        // ---- child ----
        // A recursive harness must see termination before exec, too, even where
        // we block or ignore it. Other signals that we ignore stay ignored
        // (nohup). Parent death closes the fork/prctl race.
        struct sigaction action{}, ours{};
        action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        for (int sig : {SIGHUP, SIGQUIT, SIGTSTP, SIGWINCH})
            if (sigaction(sig, nullptr, &ours) == 0 && ours.sa_handler != SIG_IGN) sigaction(sig, &action, nullptr);
        for (int sig : {SIGTERM, SIGINT, SIGPIPE}) {
            sigaction(sig, &action, nullptr);
            sigdelset(&mask, sig);
        }
        sigprocmask(SIG_SETMASK, &mask, nullptr);
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || getppid() != spawningPid) _exit(125);
        dup2(pin[0], STDIN_FILENO);
        dup2(pout[1], STDOUT_FILENO);
        dup2(perr[1], STDERR_FILENO);
        close(pin[0]);
        close(pin[1]);
        close(pout[0]);
        close(pout[1]);
        close(perr[0]);
        close(perr[1]);
        if (!opts.workdir.empty()) {
            if (chdir(opts.workdir.c_str()) != 0) _exit(126);
        }
        // Start a process group so we can kill the whole tree on timeout.
        setpgid(0, 0);
        if (opts.childSetup) opts.childSetup();
        if (!opts.env.empty()) execve(exe.c_str(), argv.data(), envp.data());
        else execv(exe.c_str(), argv.data());
        _exit(127);
    }
    // ---- parent ----
    // Move the child into its own group NOW (the child does the same): without
    // this, kill(-pid) below could fire before the child's setpgid and hit
    // our own process group. Errors are harmless (child may have exited).
    setpgid(pid, pid);
    trackGroup(pid, processStartTime(pid));
    int exitFd = -1;
#ifdef SYS_pidfd_open
    exitFd = (int)syscall(SYS_pidfd_open, pid, 0);  // wake on exit without polling EOF pipes
#endif
    close(pin[0]);
    close(pout[1]);
    close(perr[1]);

    // A child may close stdin early. Block SIGPIPE in this thread only;
    // never change the TUI's or another subprocess's signal disposition.
    sigset_t pipeSet, oldMask, pending;
    sigemptyset(&pipeSet);
    sigaddset(&pipeSet, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipeSet, &oldMask);
    sigpending(&pending);

    std::string fed;  // taken from the feed, not yet written in full
    const std::string& input = opts.feed ? fed : opts.stdinData;
    size_t inOff = 0;
    size_t seen[2] = {0, 0};  // stdout/stderr bytes accepted so far
    bool inOpen = true, inLast = !opts.feed;  // inLast: end of input follows `input`
    int64_t start = nowMs();
    int64_t terminateAt = -1;
    bool killed = false;
    char buf[65536];
    int status = 0;
    bool reaped = false;
    int64_t reapedAt = -1;
    const int exceptions = std::uncaught_exceptions();
    ScopeExit cleanup{[&] {
        // UI/provider callbacks may throw. Never let unwinding leak pipes,
        // leave SIGPIPE blocked, or abandon an un-reaped writer. A normal
        // detached background group remains owned by the session as before.
        if (!reaped || std::uncaught_exceptions() > exceptions) {
            kill(-pid, SIGKILL);
            if (!reaped) {
                kill(pid, SIGKILL);
                pid_t waited;
                do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
            }
            untrackGroup(pid);
        }
        for (int fd : {pin[1], exitFd, pout[0], perr[0]}) if (fd >= 0) close(fd);
        if (!sigismember(&pending, SIGPIPE)) {
            struct timespec zero{};
            while (sigtimedwait(&pipeSet, nullptr, &zero) >= 0) {}
        }
        pthread_sigmask(SIG_SETMASK, &oldMask, nullptr);
    }};

    const int64_t diskStart = (opts.diskBudgetBytes || opts.diskReserveBytes) ? diskAvail(opts.diskGuardPath) : -1;
    int64_t nextDiskCheck = start;
    const unsigned tripsAtStart = g_diskTrips.load();

    auto elapsed = [&]() { return nowMs() - start; };
    auto terminate = [&] {
        if (terminateAt >= 0) return;
        terminateAt = nowMs();
        // Recursive Pocket handles TERM and cancels its separately grouped
        // tools, then writes final usage. KILL first would orphan those tools.
        kill(-pid, SIGTERM);
        if (!reaped) kill(pid, SIGTERM);
    };
    while (!reaped || pout[0] >= 0 || perr[0] >= 0 || (terminateAt >= 0 && !killed)) {
        if ((opts.timeoutMs > 0 && elapsed() >= opts.timeoutMs) ||
            (opts.cancel && opts.cancel->load())) {
            if (terminateAt < 0) {
                if (opts.timeoutMs > 0 && elapsed() >= opts.timeoutMs)
                    r.timedOut = true;
                else
                    r.cancelled = true;
                terminate();
            }
        }
        if (diskStart >= 0 && terminateAt < 0 && nowMs() >= nextDiskCheck) {
            nextDiskCheck = nowMs() + 250;
            int64_t avail = diskAvail(opts.diskGuardPath);
            int64_t used = avail >= 0 ? diskStart - avail : 0;
            if (opts.diskBudgetBytes && used > (int64_t)opts.diskBudgetBytes)
                r.diskGuard = "command consumed " + gib(used) + " of disk, over the " +
                              gib((int64_t)opts.diskBudgetBytes) + " per-command budget";
            else if (opts.diskReserveBytes && avail >= 0 && avail < (int64_t)opts.diskReserveBytes &&
                     used > kLowDiskSlack)
                r.diskGuard = "free disk fell to " + gib(avail) + ", below the " +
                              gib((int64_t)opts.diskReserveBytes) + " reserve, while the command kept writing";
            if (!r.diskGuard.empty()) terminate();
        }
        if (terminateAt >= 0 && !killed && nowMs() - terminateAt >= std::clamp(opts.terminateGraceMs, 0L, 5000L)) {
            killed = true;
            kill(-pid, SIGKILL);  // bounded grace, including a reaped leader's descendants
            if (!reaped) kill(pid, SIGKILL);
        }
        if (opts.feed && inOpen) {
            std::lock_guard<std::mutex> lock(opts.feed->mu_);
            if (inOff == fed.size()) { fed.clear(); inOff = 0; }
            fed += opts.feed->data_;
            opts.feed->data_.clear();
            inLast = opts.feed->closed_;
        }
        struct pollfd fds[5];
        fds[0].fd = pout[0];
        fds[0].events = POLLIN;
        fds[1].fd = perr[0];
        fds[1].events = POLLIN;
        fds[2].fd = inOpen && (inOff < input.size() || inLast) ? pin[1] : -1;
        fds[2].events = POLLOUT;
        fds[3].fd = reaped ? -1 : exitFd;
        fds[3].events = POLLIN;
        fds[4].fd = opts.feed ? opts.feed->event_ : -1;
        fds[4].events = POLLIN;
        // A fed child can live for hours. Its feed, its pipes and its exit all
        // wake this loop, so it need not poll 20 times a second for nothing.
        const bool quiet = opts.feed && fds[3].fd >= 0 && fds[4].fd >= 0 && terminateAt < 0 &&
                           opts.timeoutMs <= 0 && diskStart < 0;
        int pr = poll(fds, 5, quiet ? 5000 : 50);
        if (pr < 0) continue;  // revents is only defined once poll succeeds
        if (fds[4].revents & POLLIN) {
            uint64_t count;
            (void)!read(fds[4].fd, &count, sizeof count);
        }
        // stdin feed
        if (inOpen && (fds[2].revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (inOff < input.size()) {
                ssize_t n = write(pin[1], input.data() + inOff, input.size() - inOff);
                if (n > 0) {
                    inOff += (size_t)n;
                } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
                    inOpen = false;
                    close(pin[1]);
                    pin[1] = -1;
                }
            } else {
                inOpen = false;
                close(pin[1]);
                pin[1] = -1;
            }
        }
        auto drain = [&](int& fd, std::string& dst, bool isErr) {
            // Fairness: an endless stdout writer must not starve stderr,
            // timeout checks or cancellation.
            for (int reads = 0; fd >= 0 && reads < 4; ++reads) {
                ssize_t n = read(fd, buf, sizeof(buf));
                if (n > 0) {
                    size_t take = std::min((size_t)n, opts.outLimit - seen[isErr]);
                    seen[isErr] += take;
                    if (opts.onChunk && take) opts.onChunk(std::string_view(buf, take), isErr);
                    dst.append(buf, std::min(take, opts.keepLimit - std::min(opts.keepLimit, dst.size())));
                    if (take < (size_t)n) {
                        r.truncated = true;
                        if (opts.stopOnLimit) terminate();
                    }
                } else if (n == 0) {
                    close(fd); fd = -1;
                } else {
                    if (errno == EAGAIN || errno == EINTR) break;
                    close(fd); fd = -1;
                }
            }
        };
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) drain(pout[0], r.out, false);
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) drain(perr[0], r.err, true);
        if (opts.enough && *opts.enough && terminateAt < 0 && !reaped) {
            r.stopped = true;
            terminate();
        }
        if (!reaped) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                reaped = true;
                reapedAt = nowMs();
            } else if (w < 0 && errno != EINTR) {
                r.error = "waitpid failed";
                break;
            }
        }
        if (reaped && terminateAt >= 0) {
            if (killed) break;  // escaped descendants cannot hold pipes open forever
            if (pout[0] < 0 && perr[0] < 0 && kill(-pid, 0) != 0 && errno == ESRCH) break;
        }
        if (reaped && terminateAt < 0 && opts.lingerMs >= 0 && (pout[0] >= 0 || perr[0] >= 0) &&
            nowMs() - reapedAt >= opts.lingerMs) {
            r.detached = true;  // a backgrounded server must not pin the call until timeout
            break;
        }
    }
    // A group whose members all exited is done; one with a live background
    // member stays tracked so session exit can stop it.
    if (reaped && !groupAlive(pid)) untrackGroup(pid);
    if (r.diskGuard.empty() && g_diskTrips.load() != tripsAtStart)
        r.diskGuard = "the session disk watchdog stopped all tool processes: free disk below the reserve and falling";
    if (!reaped) return r;
    if (WIFEXITED(status)) {
        r.exitCode = WEXITSTATUS(status);
        r.ok = !r.timedOut && !r.cancelled && r.diskGuard.empty() && !(opts.stopOnLimit && r.truncated);
    } else if (WIFSIGNALED(status)) {
        r.termSig = WTERMSIG(status);
        r.ok = false;
        if (r.termSig == SIGKILL && (r.timedOut || r.cancelled)) {
            r.error = r.timedOut ? "timed out" : "cancelled";
        }
    }
    if (r.stopped) r.ok = !r.timedOut && !r.cancelled;
    if (r.exitCode == 127 && r.out.empty() && r.err.empty() && !r.timedOut && !r.cancelled) {
        r.error = "failed to execute: " + opts.exe;
        r.ok = false;
    }
    return r;
}

}  // namespace pocket
