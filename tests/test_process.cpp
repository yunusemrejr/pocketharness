// PocketHarness tests - process capture/timeout/cancel.
#include "mini.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <thread>

#include "../src/oversee.h"
#include "../src/process.h"

using namespace pocket;
using namespace pocket::test;

TEST(process_Capture_Exit_Status) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "echo out; echo err >&2; exit 7"};
    SpawnResult r = spawn(o);
    CHECK(r.ok && r.exitCode == 7);
    CHECK_EQ(r.out, std::string("out\n"));
    CHECK_EQ(r.err, std::string("err\n"));
    return "";
}

TEST(process_Stdin_And_Truncate) {
    SpawnOpts o;
    o.exe = "/bin/cat";
    o.argv = {"cat"};
    o.stdinData = "hello";
    o.outLimit = 3;
    SpawnResult r = spawn(o);
    CHECK(r.ok && r.truncated);
    CHECK_EQ(r.out, std::string("hel"));
    return "";
}

TEST(process_Timeout_Kills_Tree) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "sleep 30"};
    o.timeoutMs = 300;
    int64_t t0 = nowMs();
    SpawnResult r = spawn(o);
    CHECK(r.timedOut && !r.ok);
    CHECK(nowMs() - t0 < 10000);
    return "";
}

TEST(process_Cancel) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "sleep 30"};
    std::atomic<bool> cancel{false};
    o.cancel = &cancel;
    // Cancel from this thread after 200ms via... spawn blocks; use timeout-like
    // trick: set cancel before spawn returns? Instead just pre-cancel:
    cancel.store(true);
    SpawnResult r = spawn(o);
    CHECK(r.cancelled);
    return "";
}

TEST(process_Signal_Death) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "kill -TERM $$"};
    SpawnResult r = spawn(o);
    CHECK(!r.ok && r.termSig == SIGTERM);
    return "";
}

TEST(process_Streaming_Callback) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "echo one; echo two"};
    std::string got;
    o.onChunk = [&](std::string_view sv, bool isErr) {
        if (!isErr) got.append(sv.data(), sv.size());
    };
    SpawnResult r = spawn(o);
    CHECK(r.ok && got == r.out && got == "one\ntwo\n");
    return "";
}

TEST(process_Closed_Stdin_Does_Not_Kill_Parent) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "exec 0<&-; sleep 0.02; echo alive"};
    o.stdinData = std::string(2 << 20, 'x');
    o.timeoutMs = 2000;
    auto r = spawn(o);
    CHECK(r.ok && r.out == "alive\n");
    return "";
}

TEST(process_Flood_Timeout_And_Bounded_Callbacks) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "while :; do printf 'lots of output\\n'; done"};
    o.outLimit = 128;
    o.timeoutMs = 150;
    size_t seen = 0;
    o.onChunk = [&](std::string_view s, bool) { seen += s.size(); };
    auto start = nowMs();
    auto r = spawn(o);
    CHECK(r.timedOut && r.truncated && seen == 128 && nowMs() - start < 3000);
    o.stopOnLimit = true;
    o.timeoutMs = 3000;
    r = spawn(o);
    CHECK(r.truncated && !r.ok && !r.timedOut);
    return "";
}

TEST(process_Child_Exit_Still_Drains_Descendants) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "(sleep 0.03; echo late) & exit 0"};
    o.timeoutMs = 1000;
    auto r = spawn(o);
    CHECK(r.ok && r.out == "late\n");
    o.argv = {"sh", "-c", "exec 1>&- 2>&-; sleep 0.03"};
    r = spawn(o);
    CHECK(r.ok && r.out.empty());
    return "";
}

TEST(process_Path_Uses_Child_Environment_And_Workdir) {
    std::string dir = makeTempDir("pocket-exe");
    CHECK(atomicWriteFile(dir + "/local-program", "#!/bin/sh\nprintf right", 0755).ok);
    SpawnOpts o;
    o.exe = "local-program";
    o.env = {"PATH=."};
    o.workdir = dir;
    auto r = spawn(o);
    CHECK(r.ok && r.out == "right");
    o.env = {"PATH=/nonexistent"};
    CHECK(!spawn(o).ok);  // no fallback to the workspace when PATH has no match
    rmRf(dir);
    return "";
}

namespace {
std::atomic<bool> nestedCancel{false};
static_assert(std::atomic<bool>::is_always_lock_free);
void cancelNestedFixture(int) { nestedCancel.store(true); }
}

TEST(process_Cancel_Allows_Recursive_Group_Cleanup) {
    std::string dir = makeTempDir("pocket-nested-cancel");
    CHECK(!dir.empty());
    SpawnOpts inner;
    inner.exe = "/bin/sh";
    inner.argv = {"sh", "-c", "trap '' TERM; printf ready; sleep 5; printf changed > '" + dir + "/late'"};
    inner.timeoutMs = 7000;
    inner.cancel = &nestedCancel;
    inner.onChunk = [](std::string_view text, bool err) {
        (void)!write(err ? STDERR_FILENO : STDOUT_FILENO, text.data(), text.size());
    };
    SpawnOpts outer;
    outer.exe = "/bin/false";
    outer.timeoutMs = 4000;
    outer.terminateGraceMs = 1500;  // parent permits the nested 750 ms escalation and receipt
    std::atomic<bool> cancel{false};
    outer.cancel = &cancel;
    outer.onChunk = [&](std::string_view text, bool) {
        if (text.find("ready") != std::string_view::npos) cancel = true;
    };
    // Run a small recursive-harness fixture in the forked process. Its TERM
    // handler mirrors print mode, and its tool owns a separate process group.
    outer.childSetup = [&] {
        struct sigaction action{};
        action.sa_handler = cancelNestedFixture;
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, nullptr);
        auto result = spawn(inner);
        if (result.cancelled) (void)!write(STDOUT_FILENO, "cleaned up\n", 11);
        _exit(result.cancelled ? 0 : 1);
    };
    auto start = nowMs();
    auto result = spawn(outer);
    CHECK(result.cancelled && !result.ok && nowMs() - start < 3000);
    CHECK(result.out.find("cleaned up") != std::string::npos);
    CHECK(access((dir + "/late").c_str(), F_OK) != 0);
    rmRf(dir);
    return "";
}

TEST(process_Timeout_Escalates_After_Leader_Exits) {
    SpawnOpts opts;
    opts.exe = "/bin/sh";
    opts.argv = {"sh", "-c", "(trap '' TERM; sleep 30) & exit 0"};
    opts.timeoutMs = 100;
    auto start = nowMs();
    auto result = spawn(opts);
    CHECK(result.timedOut && !result.ok && nowMs() - start < 3000);
    return "";
}

TEST(process_Parent_Death_Terminates_Child) {
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t parent = fork();
    CHECK(parent >= 0);
    if (parent == 0) {
        close(ready[0]);
        SpawnOpts opts;
        opts.exe = "/bin/sleep";
        opts.argv = {"sleep", "30"};
        opts.childSetup = [&] {
            pid_t child = getpid();
            (void)!write(ready[1], &child, sizeof(child));
        };
        (void)spawn(opts);
        _exit(0);
    }
    close(ready[1]);
    pollfd pfd{ready[0], POLLIN, 0};
    pid_t child = -1;
    bool started = poll(&pfd, 1, 2000) > 0 && read(ready[0], &child, sizeof(child)) == sizeof(child);
    kill(parent, SIGKILL);
    int status;
    while (waitpid(parent, &status, 0) < 0 && errno == EINTR) {}
    pfd.revents = 0;
    bool closed = started && poll(&pfd, 1, 2000) > 0 && (pfd.revents & POLLHUP);
    if (!closed && child > 0) kill(child, SIGKILL);
    close(ready[0]);
    CHECK(started && closed);
    return "";
}

TEST(process_Linger_Detaches_Background_Holders) {
    SpawnOpts opts;
    opts.exe = "/bin/sh";
    opts.argv = {"sh", "-c", "echo up; sleep 30 & exit 3"};
    opts.timeoutMs = 20000;
    opts.lingerMs = 200;
    auto start = nowMs();
    auto result = spawn(opts);
    CHECK(result.detached && !result.timedOut && result.exitCode == 3 && result.out == "up\n");
    CHECK(nowMs() - start < 3000);
    return "";
}

TEST(process_Session_Exit_Stops_Background_Groups) {
    SpawnOpts opts;
    opts.exe = "/bin/sh";
    opts.argv = {"sh", "-c", "sleep 30 >/dev/null 2>&1 & echo $!"};
    opts.timeoutMs = 20000;
    auto result = spawn(opts);
    pid_t bg = (pid_t)std::atol(result.out.c_str());
    CHECK(result.ok && bg > 1 && kill(bg, 0) == 0);  // outlived its call
    killSessionProcesses(1000);
    bool gone = false;
    for (int i = 0; i < 80 && !gone; ++i) {
        gone = kill(bg, 0) != 0;
        if (!gone) usleep(25000);
    }
    CHECK(gone);
    return "";
}

// A retired owned group whose number was reused by an unrelated group must
// receive no signal at shutdown; a still-owned group is still stopped.
TEST(process_Shutdown_Never_Signals_A_Recycled_Group_Number) {
    pid_t other = fork();
    CHECK(other >= 0);
    if (other == 0) {
        setpgid(0, 0);
        execl("/bin/sleep", "sleep", "30", (char*)nullptr);
        _exit(127);
    }
    setpgid(other, other);
    uint64_t start = processStartTime(other);
    CHECK(start > 0);
    // Simulates our retired group N: recorded with a different leader start
    // time than the unrelated process that now owns number N.
    processTestTrackGroup(other, start - 1);
    killSessionProcesses(300);
    usleep(100000);
    CHECK(kill(other, 0) == 0);  // untouched, and still our child (not reaped)
    // The same group registered with its true identity IS stopped.
    processTestTrackGroup(other, start);
    killSessionProcesses(300);
    int status = 0;
    bool reaped = false;
    for (int i = 0; i < 80 && !reaped; ++i) {
        reaped = waitpid(other, &status, WNOHANG) == other;
        if (!reaped) usleep(25000);
    }
    CHECK(reaped && WIFSIGNALED(status));
    CHECK(processStartTime(-1) == 0 && processStartTime(0) == 0);
    return "";
}

// The user cancels in the instant a tool starts: the child must not act on our
// handler, which would stop this session's processes and delete its folder.
static std::atomic<int> g_newbornSignal{0};
static int g_handlerRan = -1;
TEST(process_Newborn_Child_Never_Runs_Our_Handlers) {
    pthread_atfork(nullptr, nullptr, [] { if (g_newbornSignal) raise(g_newbornSignal); });
    int note[2];
    CHECK(pipe2(note, O_CLOEXEC | O_NONBLOCK) == 0);
    g_handlerRan = note[1];
    SpawnOpts opts;
    opts.exe = "/bin/sleep";
    opts.argv = {"sleep", "5"};
    opts.timeoutMs = 10000;
    for (int sig : {SIGHUP, SIGTERM}) {
        struct sigaction ours{}, before{};
        ours.sa_handler = [](int) { (void)!write(g_handlerRan, "x", 1); };
        sigaction(sig, &ours, &before);
        g_newbornSignal = sig;
        const auto result = spawn(opts);
        g_newbornSignal = 0;
        raise(sig);  // still handled here
        sigaction(sig, &before, nullptr);
        CHECK_EQ(result.termSig, sig);
        char ran[8];
        CHECK_EQ(read(note[0], ran, sizeof ran), ssize_t(1));
    }
    close(note[0]);
    close(note[1]);
    return "";
}

TEST(process_Child_Can_Be_Terminated_Whatever_We_Block) {
    sigset_t blocked, before;
    sigemptyset(&blocked);
    for (int sig : {SIGTERM, SIGINT, SIGUSR1}) sigaddset(&blocked, sig);
    pthread_sigmask(SIG_BLOCK, &blocked, &before);
    SpawnOpts opts;
    opts.exe = "/bin/grep";
    opts.argv = {"grep", "SigBlk", "/proc/self/status"};
    const auto result = spawn(opts);
    sigset_t after;
    pthread_sigmask(SIG_SETMASK, &before, &after);
    CHECK(sigismember(&after, SIGTERM) && sigismember(&after, SIGUSR1) && !sigismember(&after, SIGHUP));
    CHECK_EQ(result.out, "SigBlk:\t0000000000000200\n");  // SIGUSR1 alone
    return "";
}

TEST(process_Scratch_Goes_With_Everything_In_It) {
    const std::string base = makeTempDir("pocket-scratch"), kept = base + "/kept";
    EnvGuard tmpdir("TMPDIR", base);
    CHECK(ensureDir(kept, 0700).ok && atomicWriteFile(kept + "/file", "x").ok);
    std::string path;
    {
        ScratchDir scratch("pocket-test");
        path = scratch.path;
        CHECK(startsWith(path, base + "/pocket-test-"));
        // A module cache as Go leaves it: nobody may write in its folders.
        const std::string modules = path + "/home/go/pkg/mod";
        CHECK(ensureDir(modules, 0700).ok);
        for (int i = 0; i < 300; ++i)
            CHECK(atomicWriteFile(modules + "/file-with-a-rather-long-name-" + std::to_string(i), "x", 0400).ok);
        CHECK(symlink(kept.c_str(), (modules + "/link").c_str()) == 0);
        CHECK(chmod(modules.c_str(), 0500) == 0 && chmod((path + "/home/go/pkg").c_str(), 0500) == 0);
    }
    CHECK(!std::filesystem::exists(path));
    CHECK(std::filesystem::exists(kept + "/file"));  // links are not followed
    EnvGuard nowhere("TMPDIR", base + "/missing");
    CHECK(ScratchDir("pocket-test").path.empty());
    rmRf(base);
    return "";
}

TEST(process_Fatal_Signal_Takes_Scratch_Along) {
    const std::string base = makeTempDir("pocket-fatal");
    EnvGuard tmpdir("TMPDIR", base);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        ScratchDir outer("pocket-outer"), inner("pocket-inner");
        if (!atomicWriteFile(outer.path + "/file", "x").ok || !atomicWriteFile(inner.path + "/file", "x").ok) _exit(1);
        signal(SIGTERM, exitOnSignal);
        raise(SIGTERM);
        _exit(2);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    CHECK(std::filesystem::is_empty(base));
    rmRf(base);
    return "";
}

TEST(process_Disk_Guard_Stops_Runaway_Writer) {
    std::string dir = makeTempDir("pocket-disk");
    CHECK(!dir.empty());
    SpawnOpts opts;
    opts.exe = "/bin/sh";
    // Throttled, endless writer: the shape of an unbounded ffmpeg apad.
    opts.argv = {"sh", "-c", "while :; do head -c 4194304 /dev/zero >> big; sleep 0.02; done"};
    opts.workdir = dir;
    opts.timeoutMs = 20000;
    opts.diskGuardPath = dir;
    opts.diskBudgetBytes = 16 << 20;
    auto start = nowMs();
    auto result = spawn(opts);
    CHECK(!result.ok && !result.timedOut);
    CHECK(result.diskGuard.find("per-command budget") != std::string::npos);
    CHECK(nowMs() - start < 5000);
    rmRf(dir);
    return "";
}

TEST(process_Disk_Guard_Allows_Small_Writes) {
    std::string dir = makeTempDir("pocket-disk-ok");
    CHECK(!dir.empty());
    SpawnOpts opts;
    opts.exe = "/bin/sh";
    opts.argv = {"sh", "-c", "head -c 1048576 /dev/zero > small; sleep 0.6; echo done"};
    opts.workdir = dir;
    opts.diskGuardPath = dir;
    opts.diskBudgetBytes = 64 << 20;
    auto result = spawn(opts);
    CHECK(result.ok && result.exitCode == 0 && result.diskGuard.empty() && result.out == "done\n");
    rmRf(dir);
    return "";
}

TEST(process_Keeps_Only_The_Start_Of_A_Long_Stream) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "head -c 300000 /dev/zero | tr '\\0' x; echo end"};
    o.keepLimit = 1000;
    o.outLimit = 1 << 20;
    size_t seen = 0;
    std::string tail;
    o.onChunk = [&](std::string_view chunk, bool) { seen += chunk.size(); tail = std::string(chunk.substr(chunk.size() > 4 ? chunk.size() - 4 : 0)); };
    SpawnResult r = spawn(o);
    CHECK(r.ok && r.exitCode == 0 && !r.truncated);
    CHECK_EQ(seen, (size_t)300004);   // the observer sees all of it
    CHECK_EQ(r.out.size(), (size_t)1000);
    CHECK_EQ(tail, std::string("end\n"));
    o.outLimit = 100000;              // the hard limit counts what arrived, not what was kept
    CHECK(spawn(o).truncated);
    return "";
}

TEST(process_Stops_Once_The_Observer_Has_Enough) {
    SpawnOpts o;
    o.exe = "/bin/sh";
    o.argv = {"sh", "-c", "echo answer; sleep 30; echo never"};
    bool enough = false;
    o.enough = &enough;
    o.onChunk = [&](std::string_view chunk, bool) { enough = chunk.find("answer") != std::string_view::npos; };
    int64_t t0 = nowMs();
    SpawnResult r = spawn(o);
    CHECK(r.stopped && !r.timedOut && !r.cancelled && nowMs() - t0 < 5000);
    CHECK_EQ(r.out, std::string("answer\n"));
    return "";
}

// Talks to a child while it runs, the way an MCP server is used.
namespace {
struct Dialogue {
    StdinFeed feed;
    std::atomic<bool> cancel{false};
    std::mutex mu;
    std::string heard;
    SpawnResult result;
    std::thread runner;
    Dialogue(const std::string& script, long timeoutMs = 10000) {
        SpawnOpts o;
        o.exe = "/bin/sh";
        o.argv = {"sh", "-c", script};
        o.timeoutMs = timeoutMs;
        o.outLimit = SIZE_MAX;
        o.keepLimit = 0;
        o.feed = &feed;
        o.cancel = &cancel;
        o.onChunk = [this](std::string_view chunk, bool) { std::lock_guard<std::mutex> lock(mu); heard += chunk; };
        runner = std::thread([this, o] { result = spawn(o); });
    }
    ~Dialogue() { if (runner.joinable()) { cancel = true; feed.wake(); runner.join(); } }
    std::string text() { std::lock_guard<std::mutex> lock(mu); return heard; }
    bool hears(const std::string& what, int ms = 3000) {
        for (int waited = 0; waited < ms; waited += 5) {
            if (text().find(what) != std::string::npos) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
};
}  // namespace

TEST(process_Feed_Carries_A_Conversation) {
    Dialogue d("while read -r line; do echo \"got $line\"; done; echo bye");
    d.feed.add("one\n");
    CHECK(d.hears("got one\n"));
    const auto start = std::chrono::steady_clock::now();
    std::string expected = "got one\n";
    for (int i = 0; i < 10; ++i) {
        const std::string n = std::to_string(i);
        d.feed.add(n + "\n");
        CHECK(d.hears("got " + n + "\n"));
        expected += "got " + n + "\n";
    }
    // Woken each time. Looking 20 times a second would take half a second.
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(300));
    d.feed.add("three\nfo");
    d.feed.add("ur\n");
    d.feed.close();
    d.feed.add("after the end\n");
    d.runner.join();
    CHECK(d.result.ok && d.result.exitCode == 0);
    CHECK_EQ(d.text(), expected + "got three\ngot four\nbye\n");
    return "";
}

TEST(process_Feed_Delivers_More_Than_A_Pipe_Holds) {
    Dialogue d("sleep 0.2; wc -c");
    const std::string block(700000, 'x');
    for (int i = 0; i < 5; ++i) d.feed.add(block);
    d.feed.close();
    d.runner.join();
    CHECK(d.result.exitCode == 0 && d.text().find("3500000") != std::string::npos);
    return "";
}

TEST(process_Feed_Survives_A_Child_That_Does_Not_Read) {
    Dialogue d("exec 0<&-; echo closed; sleep 0.3; exit 5");
    CHECK(d.hears("closed"));
    d.feed.add(std::string(200000, 'x'));
    d.runner.join();
    CHECK(d.result.ok && d.result.exitCode == 5);
    d.feed.add("too late");  // harmless after the child is gone
    d.feed.close();
    return "";
}

TEST(process_Feed_Wakes_Up_For_A_Cancellation) {
    Dialogue d("echo ready; exec cat");
    CHECK(d.hears("ready"));
    const auto start = std::chrono::steady_clock::now();
    d.cancel = true;
    d.feed.wake();
    d.runner.join();
    CHECK(d.result.cancelled);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
    return "";
}
