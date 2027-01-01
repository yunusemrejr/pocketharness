// PocketHarness - sandbox implementation, part 1: probing + contained files.
#include "sandbox.h"

#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <set>

#ifndef SYS_openat2
#define SYS_openat2 437
#endif
#ifdef __has_include
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#endif
#ifndef RESOLVE_NO_XDEV
#define RESOLVE_NO_XDEV 0x01
#endif
#ifndef RESOLVE_NO_MAGICLINKS
#define RESOLVE_NO_MAGICLINKS 0x02
#endif
#ifndef RESOLVE_NO_SYMLINKS
#define RESOLVE_NO_SYMLINKS 0x04
#endif
#ifndef RESOLVE_BENEATH
#define RESOLVE_BENEATH 0x08
#endif
#ifndef RESOLVE_IN_ROOT
#define RESOLVE_IN_ROOT 0x10
#endif
#ifndef RESOLVE_CACHED
#define RESOLVE_CACHED 0x20
#endif

#ifndef HAVE_OPEN_HOW
struct pocket_open_how {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
};
#define HAVE_OPEN_HOW 1
#endif

extern char** environ;

namespace pocket {

namespace {

// Direct openat2 syscall. Returns fd or -1 (ENOSYS when unsupported).
// Uses our own layout-identical struct to avoid header-version issues.
int openat2raw(int dirfd, const char* path, uint64_t oflags, mode_t mode, uint64_t resolve) {
#ifdef __linux__
    pocket_open_how h{(uint64_t)oflags, (uint64_t)mode, (uint64_t)resolve};
    return (int)syscall(SYS_openat2, dirfd, path, &h, sizeof(h), 0);
#else
    (void)dirfd;
    (void)path;
    (void)oflags;
    (void)mode;
    (void)resolve;
    errno = ENOSYS;
    return -1;
#endif
}

bool probeOpenat2() {
    int fd = openat2raw(AT_FDCWD, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0,
                        RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS);
    if (fd >= 0) {
        close(fd);
        return true;
    }
    return errno != ENOSYS;
}

// Fork-based probes must be async-safe in the child: only syscalls + _exit.
bool forkProbe(bool (*childFn)()) {
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        bool r = childFn();
        _exit(r ? 0 : 1);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace

// Forward decls from part 2 (same file, defined below).
bool probeLandlockChild();
bool probeSeccompChild();
bool probeUserNsChild();

const SandboxCaps& sandboxCaps() {
    static SandboxCaps caps;
    static bool done = false;
    if (done) return caps;
    done = true;
    caps.openat2 = probeOpenat2();
    caps.landlock = forkProbe(probeLandlockChild);
    caps.seccompNet = forkProbe(probeSeccompChild);
    caps.userNs = forkProbe(probeUserNsChild);
    return caps;
}

// ---------------------------------------------------------------------------
// Authority
// ---------------------------------------------------------------------------
namespace {

Result<std::string> canonicalDir(const std::string& p) {
    char buf[PATH_MAX];
    if (!realpath(p.c_str(), buf))
        return Result<std::string>::Err("cannot resolve path: " + p + " (" + strerror(errno) +
                                        ")");
    struct stat st;
    if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode))
        return Result<std::string>::Err("not a directory: " + p);
    return Result<std::string>::Ok(buf);
}

int openRootFd(const std::string& p) {
    return open(p.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
}

}  // namespace

Result<Authority> authorityInit(const std::string& workspace,
                                const std::vector<std::string>& allowRead,
                                const std::vector<std::string>& allowWrite, bool unsafe) {
    Authority a;
    a.unsafe = unsafe;
    auto ws = canonicalDir(workspace);
    if (!ws.ok) return Result<Authority>::Err(ws.error);
    a.workspace = ws.value;
    a.readRoots.push_back(a.workspace);
    a.writeRoots.push_back(a.workspace);
    for (const auto& p : allowRead) {
        auto c = canonicalDir(expandHome(p));
        if (!c.ok) return Result<Authority>::Err("--allow-read: " + c.error);
        if (std::find(a.readRoots.begin(), a.readRoots.end(), c.value) == a.readRoots.end())
            a.readRoots.push_back(c.value);
    }
    for (const auto& p : allowWrite) {
        auto c = canonicalDir(expandHome(p));
        if (!c.ok) return Result<Authority>::Err("--allow-write: " + c.error);
        if (std::find(a.writeRoots.begin(), a.writeRoots.end(), c.value) == a.writeRoots.end()) {
            a.writeRoots.push_back(c.value);
            if (std::find(a.readRoots.begin(), a.readRoots.end(), c.value) == a.readRoots.end())
                a.readRoots.push_back(c.value);
        }
    }
    // /tmp is world-readable scratch that model bash commands already reach
    // (Landlock grants it); letting `read` see it too keeps the tools
    // consistent instead of denying what bash just wrote. Best effort: a
    // missing /tmp never fails startup.
    if (auto c = canonicalDir("/tmp"); c.ok) {
        if (std::find(a.readRoots.begin(), a.readRoots.end(), c.value) == a.readRoots.end())
            a.readRoots.push_back(c.value);
    }
    // Narration engine and voices (kit say): data plus one vendor binary, read-only. Installing stays a
    // user action outside the sandbox, so a model can never plant something that later runs unconfined.
    if (auto c = canonicalDir(homeDir() + "/.local/share/pocketharness/voices"); c.ok) {
        if (std::find(a.readRoots.begin(), a.readRoots.end(), c.value) == a.readRoots.end())
            a.readRoots.push_back(c.value);
    }
    if (!unsafe) {
        for (const auto& r : a.readRoots) {
            int fd = openRootFd(r);
            if (fd < 0) {
                authorityClose(a);
                return Result<Authority>::Err("cannot open root fd for " + r);
            }
            a.readFds.push_back(fd);
        }
        for (const auto& r : a.writeRoots) {
            // Reuse the read fd when the root is shared.
            int fd = -1;
            for (size_t i = 0; i < a.readRoots.size(); ++i)
                if (a.readRoots[i] == r) {
                    fd = dup(a.readFds[i]);
                    break;
                }
            if (fd < 0) fd = openRootFd(r);
            if (fd < 0) {
                authorityClose(a);
                return Result<Authority>::Err("cannot open root fd for " + r);
            }
            a.writeFds.push_back(fd);
        }
    }
    return Result<Authority>::Ok(std::move(a));
}

void authorityClose(Authority& a) {
    for (int fd : a.readFds)
        if (fd >= 0) close(fd);
    for (int fd : a.writeFds)
        if (fd >= 0) close(fd);
    a.readFds.clear();
    a.writeFds.clear();
}

VoidResult authorityAddReadRoot(Authority& a, const std::string& path) {
    auto c = canonicalDir(expandHome(path));
    if (!c.ok) return VoidResult::Err(c.error);
    if (std::find(a.readRoots.begin(), a.readRoots.end(), c.value) != a.readRoots.end())
        return VoidResult::Ok();
    if (!a.unsafe) {
        int fd = openRootFd(c.value);
        if (fd < 0) return VoidResult::Err("cannot open root fd for " + c.value);
        a.readFds.push_back(fd);
    }
    a.readRoots.push_back(c.value);
    return VoidResult::Ok();
}

VoidResult authorityAddWriteRoot(Authority& a, const std::string& path) {
    auto c = canonicalDir(expandHome(path));
    if (!c.ok) return VoidResult::Err(c.error);
    if (std::find(a.writeRoots.begin(), a.writeRoots.end(), c.value) != a.writeRoots.end())
        return VoidResult::Ok();
    int fd = a.unsafe ? -1 : openRootFd(c.value);
    if (!a.unsafe && fd < 0) return VoidResult::Err("cannot open root fd for " + c.value);
    auto read = authorityAddReadRoot(a, c.value);
    if (!read.ok) { if (fd >= 0) close(fd); return read; }
    if (!a.unsafe) a.writeFds.push_back(fd);
    a.writeRoots.push_back(c.value);
    return VoidResult::Ok();
}

std::vector<std::string> discoverRuntimeRoots(const char* path, const std::string& home,
                                              const std::string& workspace) {
    std::vector<std::string> roots;
    auto owner = canonicalDir(home);
    if (!owner.ok) return roots;
    // {manager prefix under home, executable that proves a real runtime}
    static const std::pair<const char*, const char*> managers[] = {
        {"/.nvm/versions/node/", "node"}, {"/.volta/tools/image/node/", "node"},
        {"/.local/share/fnm/node-versions/", "node"}, {"/.local/share/mise/installs/node/", "node"},
        {"/.asdf/installs/nodejs/", "node"}, {"/.local/share/uv/python/", "python3"},
        {"/.pyenv/versions/", "python3"}, {"/.local/share/mise/installs/python/", "python3"},
        {"/.asdf/installs/python/", "python3"}};
    auto consider = [&](const std::string& binDir) {
        auto bin = canonicalDir(binDir);
        if (!bin.ok || !endsWith(bin.value, "/bin")) return;
        std::string root = bin.value.substr(0, bin.value.size() - 4);
        for (const auto& [manager, exe] : managers) {
            std::string prefix = owner.value + manager;
            if (!startsWith(root, prefix)) continue;
            std::string version = root.substr(prefix.size());
            if (std::string(manager).find("fnm") != std::string::npos) {
                if (!endsWith(version, "/installation")) continue;
                version.resize(version.size() - std::string("/installation").size());
            }
            if (version.empty() || version.find('/') != std::string::npos) continue;
            std::string file = bin.value + "/" + exe;
            if (access(file.c_str(), X_OK)) continue;
            if (std::find(roots.begin(), roots.end(), root) == roots.end()) roots.push_back(root);
            break;
        }
    };
    std::string paths = path ? path : "";
    std::replace(paths.begin(), paths.end(), ':', '\n');
    for (const auto& entry : splitLines(paths))
        if (!entry.empty() && entry[0] == '/') consider(entry);
    // A project venv links its interpreter into a manager tree (uv, pyenv);
    // without that tree `.venv/bin/python` fails with "Permission denied".
    for (const char* venv : {"/.venv/bin/python", "/venv/bin/python"}) {
        if (workspace.empty()) break;
        char real[PATH_MAX];
        if (!realpath((workspace + venv).c_str(), real)) continue;
        std::string target = real;
        consider(target.substr(0, target.rfind('/')));
    }
    return roots;
}

// ---------------------------------------------------------------------------
// Contained opens
// ---------------------------------------------------------------------------
namespace {

// Split an absolute path into components (no empties). ".." and "." are kept
// as components; the kernel enforces containment, so lexical games are moot.
std::vector<std::string> splitComps(const std::string& p) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < p.size()) {
        while (i < p.size() && p[i] == '/') ++i;
        size_t j = i;
        while (j < p.size() && p[j] != '/') ++j;
        if (j > i) out.push_back(p.substr(i, j - i));
        i = j;
    }
    return out;
}

// Open one component relative to dirfd.
// strictSymlinks=true refuses every symlink (writes); false allows symlinks
// that resolve inside the root (reads).
int openComp(int dirfd, const char* comp, int extraFlags, mode_t mode, bool isDir,
             bool strictSymlinks) {
    uint64_t resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS;
    if (strictSymlinks) resolve |= RESOLVE_NO_SYMLINKS;
    int flags = extraFlags | O_CLOEXEC | O_NOFOLLOW * (strictSymlinks ? 1 : 0);
    if (isDir) flags |= O_DIRECTORY;
    if (sandboxCaps().openat2) {
        int fd = openat2raw(dirfd, comp, (uint64_t)(unsigned)flags, mode, resolve);
        if (fd >= 0) return fd;
        if (errno == EXDEV || errno == ELOOP)
            errno = EACCES;  // normalize "escaped / symlink" to denial
        return -1;
    }
    // Fallback (ancient kernel): refuse all symlinks on every component.
    int fd = openat(dirfd, comp, flags | O_NOFOLLOW, mode);
    if (fd < 0 && (errno == ELOOP || errno == EXDEV)) errno = EACCES;
    return fd;
}

// Open the parent directory chain of relComps[0..n-2], creating dirs when
// createParents. Returns parent fd or -1.
int openParentChain(int rootfd, const std::vector<std::string>& comps, bool createParents,
                    bool strictSymlinks, std::string& err) {
    int cur = dup(rootfd);
    if (cur < 0) {
        err = "dup root: ";
        err += strerror(errno);
        return -1;
    }
    for (size_t i = 0; i + 1 < comps.size(); ++i) {
        const std::string& c = comps[i];
        if (c.empty() || c == "." || c == "..") {
            err = "invalid path component";
            close(cur);
            return -1;  // belt & suspenders; kernel would also confine
        }
        int nxt = openComp(cur, c.c_str(), O_RDONLY, 0, true, strictSymlinks);
        if (nxt < 0 && createParents && errno == ENOENT) {
            // mkdirat never follows a trailing symlink; reopen strictly.
            if (mkdirat(cur, c.c_str(), 0755) == 0) {
                nxt = openComp(cur, c.c_str(), O_RDONLY, 0, true, true);
            }
        }
        if (nxt < 0) {
            err = "cannot traverse '" + c + "': " + strerror(errno);
            close(cur);
            return -1;
        }
        close(cur);
        cur = nxt;
    }
    return cur;
}

struct Resolved {
    int rootIdx = -1;  // index into roots/fds
    std::vector<std::string> comps;
    bool absolute = false;
};

// Validate + relativize a model path against the given roots.
bool resolveModelPath(const std::vector<std::string>& roots, const std::string& raw,
                      Resolved& out, std::string& err, bool literal = false) {
    std::string p = literal ? raw : trim(raw);
    if (p.empty()) {
        err = "empty path";
        return false;
    }
    if (p.find('\0') != std::string::npos) {
        err = "NUL byte in path";
        return false;
    }
    if (!literal) p = expandHome(p);
    if (!p.empty() && p[0] == '/') {
        out.absolute = true;
        std::string rel;
        // selectRoot needs fds only for parity; pass dummy.
        std::vector<int> dummy;
        // Reimplement selection here to avoid coupling.
        size_t best = 0;
        int bestIdx = -1;
        for (size_t i = 0; i < roots.size(); ++i) {
            const std::string& r = roots[i];
            if (p == r) {
                bestIdx = (int)i;
                rel = ".";
                break;
            }
            if (p.size() > r.size() && startsWith(p, r) && p[r.size()] == '/') {
                if (r.size() > best) {
                    best = r.size();
                    bestIdx = (int)i;
                }
            }
        }
        (void)dummy;
        if (bestIdx < 0) {
            err = "path escapes allowed roots: " + p + (startsWith(p, "/tmp/") ?
                  " (use $TMPDIR/" + p.substr(5) + " for private scratch)" :
                  " (pocket --allow-read/--allow-write <root> permits more)");
            return false;
        }
        out.rootIdx = bestIdx;
        if (rel == ".") {
            out.comps = {"."};
        } else {
            out.comps = splitComps(p.substr(best + 1));
            if (out.comps.empty()) out.comps = {"."};
        }
        return true;
    }
    out.absolute = false;
    out.rootIdx = 0;  // relative paths anchor at the workspace (roots[0])
    out.comps = splitComps(p);
    if (out.comps.empty()) {
        err = "empty path";
        return false;
    }
    return true;
}

Result<std::string> readAllFd(int fd, size_t maxBytes) {
    std::string out;
    char buf[65536];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            return Result<std::string>::Err("file read failed");
        }
        if (n == 0) break;
        if (out.size() + (size_t)n > maxBytes) {
            return Result<std::string>::Err("file exceeds read limit; request a narrower range");
        }
        out.append(buf, (size_t)n);
    }
    return Result<std::string>::Ok(std::move(out));
}

}  // namespace

Result<int> boxOpenRead(const Authority& a, const std::string& path, bool noSymlinks) {
    if (a.unsafe) {
        std::string p = expandHome(path);
        if (p.empty() || p[0] != '/') p = a.workspace + "/" + p;
        int fd = open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        struct stat st{};
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) return Result<int>::Ok(fd);
        if (fd >= 0) close(fd);
        return Result<int>::Err("read: not a regular file");
    }
    Resolved rs;
    std::string err;
    if (!resolveModelPath(a.readRoots, path, rs, err, noSymlinks))
        return Result<int>::Err("read denied: " + err);
    int rootfd = a.readFds[(size_t)rs.rootIdx];
    int dirfd = openParentChain(rootfd, rs.comps, false, noSymlinks, err);
    if (dirfd < 0) return Result<int>::Err("read denied: " + err);
    const std::string& leaf = rs.comps.back();
    int fd;
    if (leaf == ".") {
        fd = dirfd;  // reading a directory itself: fail cleanly below
    } else {
        fd = openComp(dirfd, leaf.c_str(), O_RDONLY | O_NONBLOCK, 0, false, noSymlinks);
        if (fd < 0) {
            err = "cannot open '" + leaf + "': " + strerror(errno);
            close(dirfd);
            return Result<int>::Err("read denied: " + err);
        }
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (fd != dirfd) close(fd);
        close(dirfd);
        return Result<int>::Err("read denied: not a regular file: " + path);
    }
    if (fd != dirfd) close(dirfd);
    return Result<int>::Ok(fd);
}

Result<std::string> boxRead(const Authority& a, const std::string& path, size_t maxBytes, bool noSymlinks) {
    auto fd = boxOpenRead(a, path, noSymlinks);
    if (!fd.ok) return Result<std::string>::Err(fd.error);
    auto data = readAllFd(fd.value, maxBytes);
    close(fd.value);
    return data;
}

VoidResult boxWrite(const Authority& a, const std::string& path, const std::string& data,
                    mode_t mode, bool* changed) {
    if (changed) *changed = false;
    if (a.unsafe) {
        std::string p = expandHome(path);
        if (p.empty() || p[0] != '/') p = a.workspace + "/" + p;
        struct stat st{};
        if (stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode)) mode = st.st_mode & 0777;
        if (changed) {
            auto current = readFileBounded(p, data.size() + 1);
            if (current.ok && current.value == data) return VoidResult::Ok();
        }
        auto result = atomicWriteFile(p, data, mode);
        if (changed) *changed = result.ok;
        return result;
    }
    Resolved rs;
    std::string err;
    if (!resolveModelPath(a.writeRoots, path, rs, err))
        return VoidResult::Err("write denied: " + err);
    if (!path.empty() && path.back() == '/')
        return VoidResult::Err("write denied: not a file: " + path);
    const std::string& leaf = rs.comps.back();
    if (leaf == "." || leaf == ".." || leaf.empty())
        return VoidResult::Err("write denied: invalid name");
    int rootfd = a.writeFds[(size_t)rs.rootIdx];
    int dirfd = openParentChain(rootfd, rs.comps, true, true, err);
    if (dirfd < 0) return VoidResult::Err("write denied: " + err);
    // Refuse to replace a symlink, even though rename would stay contained:
    // silently swapping a link for a file hides what the model really did.
    struct stat leafSt;
    bool haveSt = fstatat(dirfd, leaf.c_str(), &leafSt, AT_SYMLINK_NOFOLLOW) == 0;
    if (haveSt && S_ISLNK(leafSt.st_mode)) {
        close(dirfd);
        return VoidResult::Err("write denied: '" + leaf + "' is a symlink");
    }
    // Preserve access permissions; never broaden a private file to 0644/0755.
    if (haveSt && S_ISREG(leafSt.st_mode)) mode = leafSt.st_mode & 0777;
    if (changed && haveSt && S_ISREG(leafSt.st_mode) && (uint64_t)leafSt.st_size == data.size()) {
        int currentFd = openComp(dirfd, leaf.c_str(), O_RDONLY | O_NONBLOCK, 0, false, true);
        if (currentFd >= 0) {
            auto current = readAllFd(currentFd, data.size() + 1);
            close(currentFd);
            if (current.ok && current.value == data) { close(dirfd); return VoidResult::Ok(); }
        }
    }
    // Tmp file + rename inside the same directory (atomic for readers).
    std::string tmp = ".pocket-tmp-" + randHex(4);
    int fd;
    if (sandboxCaps().openat2) {
        fd = openat2raw(dirfd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode,
                        RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS);
    } else {
        fd = openat(dirfd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                    mode);
    }
    if (fd < 0) {
        err = "cannot create temp file: " + std::string(strerror(errno));
        close(dirfd);
        return VoidResult::Err("write denied: " + err);
    }
    size_t off = 0;
    bool werr = false;
    while (off < data.size()) {
        ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            werr = true;
            break;
        }
        off += (size_t)n;
    }
    if (!werr && fsync(fd) != 0) werr = true;
    close(fd);
    if (werr) {
        unlinkat(dirfd, tmp.c_str(), 0);
        close(dirfd);
        return VoidResult::Err("write denied: I/O error");
    }
    // renameat over a symlink replaces the link itself, never the target.
    if (renameat(dirfd, tmp.c_str(), dirfd, leaf.c_str()) != 0) {
        err = "rename failed: " + std::string(strerror(errno));
        unlinkat(dirfd, tmp.c_str(), 0);
        close(dirfd);
        return VoidResult::Err("write denied: " + err);
    }
    fsync(dirfd);
    close(dirfd);
    if (changed) *changed = true;
    return VoidResult::Ok();
}

Result<bool> boxExists(const Authority& a, const std::string& path) {
    if (a.unsafe) {
        struct stat st;
        std::string p = expandHome(path);
        if (p.empty() || p[0] != '/') p = a.workspace + "/" + p;
        return Result<bool>::Ok(lstat(p.c_str(), &st) == 0);
    }
    Resolved rs;
    std::string err;
    if (!resolveModelPath(a.readRoots, path, rs, err))
        return Result<bool>::Ok(false);  // outside roots => "does not exist" for model
    int rootfd = a.readFds[(size_t)rs.rootIdx];
    int dirfd = openParentChain(rootfd, rs.comps, false, false, err);
    if (dirfd < 0) {
        // Parent missing vs denied: both read as non-existent to the model.
        return Result<bool>::Ok(false);
    }
    const std::string& leaf = rs.comps.back();
    struct stat st;
    bool exists;
    if (leaf == ".") {
        exists = fstat(dirfd, &st) == 0;
        close(dirfd);
    } else {
        exists = faccessat(dirfd, leaf.c_str(), F_OK, AT_SYMLINK_NOFOLLOW) == 0;
        close(dirfd);
    }
    return Result<bool>::Ok(exists);
}

VoidResult boxRemove(const Authority& a, const std::string& path) {
    if (a.unsafe) {
        std::string p = expandHome(path);
        if (p.empty() || p[0] != '/') p = a.workspace + "/" + p;
        return unlink(p.c_str()) == 0 ? VoidResult::Ok() : VoidResult::Err("cannot remove " + path);
    }
    Resolved rs;
    std::string err;
    if (!resolveModelPath(a.writeRoots, path, rs, err)) return VoidResult::Err("remove denied: " + err);
    const auto& leaf = rs.comps.back();
    if (leaf == "." || leaf == ".." || leaf.empty()) return VoidResult::Err("remove denied: invalid name");
    int fd = openParentChain(a.writeFds[(size_t)rs.rootIdx], rs.comps, false, true, err);
    if (fd < 0) return VoidResult::Err("remove denied: " + err);
    struct stat st{};
    bool ok = fstatat(fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) &&
              unlinkat(fd, leaf.c_str(), 0) == 0;
    close(fd);
    return ok ? VoidResult::Ok() : VoidResult::Err("remove denied: cannot remove regular file " + path);
}

// ---------------------------------------------------------------------------
// Part 2: Landlock + seccomp-net + child setup + env + guard
// ---------------------------------------------------------------------------
#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#define SYS_landlock_add_rule 445
#define SYS_landlock_restrict_self 446
#endif
#ifdef __has_include
#if __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#endif
#endif
// Fallback definitions when <linux/landlock.h> is absent or too old.
// Guarded on an ACCESS macro (always a #define in the UAPI header); the rule
// type enum and structs come from the same header version.
#ifndef LANDLOCK_ACCESS_FS_EXECUTE
enum { LANDLOCK_RULE_PATH_BENEATH = 1 };
struct landlock_ruleset_attr {
    uint64_t handled_access_fs;
    uint64_t handled_access_net;
};
struct landlock_path_beneath_attr {
    uint64_t allowed_access;
    int32_t parent_fd;
};
#define LANDLOCK_ACCESS_FS_EXECUTE (1ULL << 0)
#define LANDLOCK_ACCESS_FS_WRITE_FILE (1ULL << 1)
#define LANDLOCK_ACCESS_FS_READ_FILE (1ULL << 2)
#define LANDLOCK_ACCESS_FS_READ_DIR (1ULL << 3)
#define LANDLOCK_ACCESS_FS_REMOVE_DIR (1ULL << 4)
#define LANDLOCK_ACCESS_FS_REMOVE_FILE (1ULL << 5)
#define LANDLOCK_ACCESS_FS_MAKE_CHAR (1ULL << 6)
#define LANDLOCK_ACCESS_FS_MAKE_DIR (1ULL << 7)
#define LANDLOCK_ACCESS_FS_MAKE_REG (1ULL << 8)
#define LANDLOCK_ACCESS_FS_MAKE_SOCK (1ULL << 9)
#define LANDLOCK_ACCESS_FS_MAKE_FIFO (1ULL << 10)
#define LANDLOCK_ACCESS_FS_MAKE_BLOCK (1ULL << 11)
#define LANDLOCK_ACCESS_FS_MAKE_SYM (1ULL << 12)
#define LANDLOCK_ACCESS_FS_REFER (1ULL << 13)
#define LANDLOCK_ACCESS_FS_TRUNCATE (1ULL << 14)
#endif

namespace {

// All known fs rights (newer kernels define more bits; dropping the highest
// bit until create succeeds converges on any kernel version).
uint64_t allFsRights() {
    uint64_t m = LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE |
                 LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
                 LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
                 LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR |
                 LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
                 LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
                 LANDLOCK_ACCESS_FS_MAKE_SYM | LANDLOCK_ACCESS_FS_REFER |
                 LANDLOCK_ACCESS_FS_TRUNCATE;
#ifdef LANDLOCK_ACCESS_FS_IOCTL
    m |= (uint64_t)LANDLOCK_ACCESS_FS_IOCTL;
#endif
    return m;
}

int g_injectedLandlockErrno = 0;

int landlockCreate(uint64_t handled) {
    if (g_injectedLandlockErrno) { errno = g_injectedLandlockErrno; return -1; }
    struct landlock_ruleset_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.handled_access_fs = handled;
    return (int)syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0);
}

bool landlockAdd(int rsfd, int parentfd, uint64_t allowed) {
    struct landlock_path_beneath_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.allowed_access = allowed;
    attr.parent_fd = parentfd;
    return syscall(SYS_landlock_add_rule, rsfd, LANDLOCK_RULE_PATH_BENEATH, &attr, 0) == 0;
}

// Apply Landlock confinement. Returns 0 ok, 1 unsupported, -1 fatal.
int landlockConfine(const ChildSpec& spec, uint64_t* handledOut) {
    // Converge: clear the HIGHEST bit until the kernel accepts the set
    // (new rights are always added as higher bits, so this works on any ABI).
    uint64_t handled = allFsRights();
    int rsfd = -1;
    for (int i = 0; i < 64 && handled; ++i) {
        rsfd = landlockCreate(handled);
        if (rsfd >= 0) break;
        // Only recognized "feature absent" outcomes mean unsupported: no
        // syscall, disabled at boot, or filtered by a container seccomp
        // policy. Anything else (EMFILE, ENFILE, ENOMEM, ...) is a failure
        // on a machine that may well support Landlock: never run unconfined.
        if (errno == ENOSYS || errno == EOPNOTSUPP || errno == EPERM || errno == EACCES) return 1;
        if (errno != EINVAL) return -1;
        handled &= ~(1ULL << (63 - __builtin_clzll(handled)));
    }
    if (rsfd < 0) return 1;
    if (handledOut) *handledOut = handled;
    uint64_t ro = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
                  LANDLOCK_ACCESS_FS_EXECUTE;
    ro &= handled;
    uint64_t rw = handled;

    auto allowTree = [&](const char* path, uint64_t access, bool required) -> bool {
        int fd = open(path, O_PATH | O_CLOEXEC);
        if (fd < 0) return !required;
        bool ok = landlockAdd(rsfd, fd, access);
        if (!ok && errno == EINVAL) {
            // ponytail: Landlock rejects dir-only rights on non-dir nodes
            // (/dev/null etc.); retry with the file-only subset.
            uint64_t fileOnly = access & (LANDLOCK_ACCESS_FS_EXECUTE |
                                          LANDLOCK_ACCESS_FS_WRITE_FILE |
                                          LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_TRUNCATE
#ifdef LANDLOCK_ACCESS_FS_IOCTL
                                          | (uint64_t)LANDLOCK_ACCESS_FS_IOCTL
#endif
                                          );
            if (fileOnly) ok = landlockAdd(rsfd, fd, fileOnly);
        }
        close(fd);
        return ok || !required;
    };

    // Read-only system runtime.
    static const char* kRo[] = {"/usr", "/bin", "/sbin",  "/lib",  "/lib64", "/etc",
                                "/proc", "/sys", "/opt", "/snap", "/run",   nullptr};
    for (const char** p = kRo; *p; ++p) allowTree(*p, ro, false);
    // /dev: read-only, plus a few well-known writable nodes.
    allowTree("/dev", ro, false);
    static const char* kDevRw[] = {"/dev/null", "/dev/zero",  "/dev/full", "/dev/random",
                                   "/dev/urandom", "/dev/shm", "/dev/pts", nullptr};
    for (const char** p = kDevRw; *p; ++p) allowTree(*p, rw, false);
    // Writable: provider curl gets ONLY its staging dir (system RO, network
    // allowed); tool children get the workspace, session scratch, /tmp and
    // the authority roots. The real state dir is never granted: the child
    // works on a broker copy, never on live keys/state.
    if (spec.providerCurl) {
        if (spec.providerTmp.empty() || !allowTree(spec.providerTmp.c_str(), rw, true))
            return -1;
        for (const auto& path : spec.providerRead) allowTree(path.c_str(), ro & ~(uint64_t)LANDLOCK_ACCESS_FS_EXECUTE, false);
    } else {
        // Read-only profile: every tree the model can normally write is
        // granted read/execute only.
        const uint64_t work = spec.readOnly ? ro : rw;
        if (!allowTree(spec.workspace.c_str(), work, true)) return -1;
        if (!allowTree(spec.sessionTmp.c_str(), work, true)) return -1;
        allowTree("/tmp", work, false);
        if (spec.auth) {
            for (const auto& r : spec.auth->readRoots) allowTree(r.c_str(), ro, false);
            for (const auto& r : spec.auth->writeRoots) allowTree(r.c_str(), work, false);
        }
    }
    // /proc/self/fd etc. are under /proc (ro). Dynamic loader paths covered.
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
    if (syscall(SYS_landlock_restrict_self, rsfd, 0) != 0) return -1;
    close(rsfd);
    return 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// seccomp: refuse every socket() that is not local with ECONNREFUSED
// (unprivileged, needs only NO_NEW_PRIVS). Foreign-arch syscalls KILL the
// process: a 32-bit ABI must never slip past the filter unconfined.
// ---------------------------------------------------------------------------
#ifdef __has_include
#if __has_include(<linux/seccomp.h>)
#include <linux/seccomp.h>
#endif
#if __has_include(<linux/filter.h>)
#include <linux/filter.h>
#endif
#if __has_include(<linux/audit.h>)
#include <linux/audit.h>
#endif
#endif
#ifndef SECCOMP_MODE_FILTER
#define SECCOMP_MODE_FILTER 2
#endif
#ifndef SECCOMP_RET_ALLOW
#define SECCOMP_RET_ALLOW 0x7fff0000U
#define SECCOMP_RET_ERRNO 0x00050000U
#endif
#ifndef SECCOMP_RET_KILL_PROCESS
#ifdef SECCOMP_RET_KILL
#define SECCOMP_RET_KILL_PROCESS SECCOMP_RET_KILL
#else
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif
#endif
#ifndef AUDIT_ARCH_X86_64
#define AUDIT_ARCH_X86_64 0xC000003E
#endif
#ifndef AUDIT_ARCH_AARCH64
#define AUDIT_ARCH_AARCH64 0xC00000B7
#endif
#include <sys/socket.h>

namespace {

struct SeccompData {
    int nr;
    uint32_t arch;
    uint64_t ip;
    uint64_t args[6];
};

// Install a classic-BPF seccomp filter: 0 ok, 1 unsupported by this kernel, -1 failed.
int loadSeccomp(struct sock_filter* f, size_t n) {
    struct sock_fprog {
        uint16_t len;
        struct sock_filter* filter;
    } prog{(uint16_t)n, f};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        if (errno == EINVAL || errno == ENOSYS) return 1;
        return -1;
    }
    return 0;
}

// Only local sockets pass, so a family that reaches the network under another
// name (SMC, vsock, ...) needs no entry. Two ways around socket(2) are closed
// as well: the x32 ABI, which reports the x86-64 arch but numbers its calls
// from 0x40000000, and io_uring, which opens sockets without that system call
// (ENOSYS is what programs already fall back on).
int seccompDenyInet() {
#if defined(__x86_64__)
    const uint32_t kArch = AUDIT_ARCH_X86_64, kSocket = 41;
#elif defined(__aarch64__)
    const uint32_t kArch = AUDIT_ARCH_AARCH64, kSocket = 198;
#else
    return 1;  // unknown arch: report unsupported
#endif
    const uint32_t kIoUringSetup = 425;  // the same number everywhere
    enum { kDeny = 9, kAllow, kNoSys, kKill };  // where the verdicts sit below
    auto load = [](size_t field) { return sock_filter{BPF_LD | BPF_W | BPF_ABS, 0, 0, (uint32_t)field}; };
    auto jump = [](int at, uint16_t op, uint32_t k, int yes, int no) {
        return sock_filter{(uint16_t)(BPF_JMP | op | BPF_K), (uint8_t)(yes - at - 1), (uint8_t)(no - at - 1), k};
    };
    auto verdict = [](uint32_t k) { return sock_filter{BPF_RET | BPF_K, 0, 0, k}; };
    struct sock_filter f[] = {
        load(offsetof(SeccompData, arch)),
        jump(1, BPF_JEQ, kArch, 2, kKill),
        load(offsetof(SeccompData, nr)),
        jump(3, BPF_JGE, 0x40000000, kKill, 4),
        jump(4, BPF_JEQ, kIoUringSetup, kNoSys, 5),
        jump(5, BPF_JEQ, kSocket, 6, kAllow),
        load(offsetof(SeccompData, args)),  // address family, low 32 bits
        jump(7, BPF_JEQ, AF_UNIX, kAllow, 8),
        jump(8, BPF_JEQ, AF_NETLINK, kAllow, kDeny),
        verdict(SECCOMP_RET_ERRNO | ECONNREFUSED),
        verdict(SECCOMP_RET_ALLOW),
        verdict(SECCOMP_RET_ERRNO | ENOSYS),
        verdict(SECCOMP_RET_KILL_PROCESS),
    };
    return loadSeccomp(f, sizeof(f) / sizeof(f[0]));
}

// Trusted provider-curl profile: network is the point, so sockets stay
// allowed; only foreign-arch syscalls are killed (fail closed).
int providerSeccomp() {
#if defined(__x86_64__)
    const uint32_t kArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
    const uint32_t kArch = AUDIT_ARCH_AARCH64;
#else
    return 1;  // unknown arch: report unsupported
#endif
    struct sock_filter f[] = {
        {(uint16_t)(BPF_LD | BPF_W | BPF_ABS), 0, 0, (uint32_t)__builtin_offsetof(SeccompData, arch)},
        {(uint16_t)(BPF_JMP | BPF_JEQ | BPF_K), 0, 1, kArch},  // == native -> ALLOW
        {(uint16_t)(BPF_RET | BPF_K), 0, 0, (uint32_t)SECCOMP_RET_ALLOW},       // idx 2
        {(uint16_t)(BPF_RET | BPF_K), 0, 0, (uint32_t)SECCOMP_RET_KILL_PROCESS},  // idx 3
    };
    return loadSeccomp(f, sizeof(f) / sizeof(f[0]));
}

void childWarn(const char* msg) {
    const char* p = "pocket-sandbox: ";
    // Best-effort diagnostics in the child; failures are intentionally ignored.
    ssize_t nw = write(STDERR_FILENO, p, strlen(p));
    nw += write(STDERR_FILENO, msg, strlen(msg));
    nw += write(STDERR_FILENO, "\n", 1);
    (void)nw;
}

}  // namespace

// Capabilities exist only under --allow-root. A root tool process keeps those
// that working on other users' files takes: what Docker gives a container,
// without mknod. The others open doors around Landlock. CAP_PERFMON, for one,
// lets it read the environment of every other process, API keys included.
static bool dropCapabilities() {
    constexpr uint64_t keep = 1ull << CAP_CHOWN | 1ull << CAP_DAC_OVERRIDE | 1ull << CAP_FOWNER | 1ull << CAP_FSETID |
        1ull << CAP_KILL | 1ull << CAP_SETGID | 1ull << CAP_SETUID | 1ull << CAP_SETPCAP | 1ull << CAP_NET_BIND_SERVICE |
        1ull << CAP_NET_RAW | 1ull << CAP_SYS_CHROOT | 1ull << CAP_SETFCAP | 1ull << CAP_AUDIT_WRITE;
    __user_cap_header_struct self{_LINUX_CAPABILITY_VERSION_3, 0};
    __user_cap_data_struct caps[2]{};
    if (syscall(SYS_capget, &self, caps) != 0) return false;
    for (int i = 0; i < 2; ++i) {
        const uint32_t kept = (uint32_t)(keep >> (32 * i));
        caps[i].effective &= kept;
        caps[i].permitted &= kept;
        caps[i].inheritable &= kept;
    }
    return syscall(SYS_capset, &self, caps) == 0;  // NO_NEW_PRIVS keeps execve from restoring them
}

void childEnterSandbox(const ChildSpec& spec) {
    if (spec.unsafe) return;  // explicit escape hatch: no confinement
    if (spec.providerCurl) {
        // Trusted harness networking: NOT unconfined. Minimal profile: system
        // and certificates read-only, staging dir read-write, network allowed, foreign-arch
        // syscalls killed, tight rlimits. A compromised curl sees the key of
        // its own request, no other, and none of your files.
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
            childWarn("provider PR_SET_NO_NEW_PRIVS failed; refusing to run");
            _exit(127);
        }
        if (!dropCapabilities()) {
            childWarn("provider capability setup failed; refusing to run");
            _exit(127);
        }
        int ll = landlockConfine(spec, nullptr);
        if (ll < 0) {
            childWarn("provider Landlock setup failed; refusing to run");
            _exit(127);
        }
        if (ll > 0) childWarn("provider Landlock unavailable: no fs confinement");
        if (providerSeccomp() < 0) {
            childWarn("provider seccomp setup failed; refusing to run");
            _exit(127);
        }
        struct rlimit rlCpu{10, 10};  // curl has its own --max-time too
        setrlimit(RLIMIT_CPU, &rlCpu);
        struct rlimit rlAs{512u << 20, 512u << 20};
        setrlimit(RLIMIT_AS, &rlAs);
        return;
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        childWarn("PR_SET_NO_NEW_PRIVS failed; refusing to run");
        _exit(127);
    }
    if (!dropCapabilities()) {
        childWarn("capability setup failed; refusing to run");
        _exit(127);
    }
    int ll = landlockConfine(spec, nullptr);
    if (ll < 0) {
        childWarn("Landlock setup failed; refusing to run");
        _exit(127);
    }
    if (ll > 0 && spec.readOnly) {
        childWarn("Landlock unavailable: read-only evidence commands need kernel confinement; refusing to run");
        _exit(127);
    }
    if (ll > 0) childWarn("Landlock unavailable: filesystem running without kernel confinement");
    if (!spec.allowNet) {
        int sc = seccompDenyInet();
        if (sc < 0) {
            childWarn("seccomp setup failed; refusing to run");
            _exit(127);
        }
        if (sc > 0)
            childWarn("seccomp unavailable: model command runs WITHOUT network isolation");
    }
}

void sandboxTestInjectLandlockErrno(int err) { g_injectedLandlockErrno = err; }

std::string readOnlyChildPath(const std::string& path, const std::vector<std::string>& writableRoots) {
    std::string out;
    size_t pos = 0;
    while (pos <= path.size()) {
        size_t c = path.find(':', pos);
        std::string e = path.substr(pos, c == std::string::npos ? std::string::npos : c - pos);
        pos = c == std::string::npos ? path.size() + 1 : c + 1;
        if (e.empty() || e[0] != '/') continue;  // relative/empty entries mean the workspace
        auto real = canonicalDir(e);
        const std::string& at = real.ok ? real.value : e;
        bool writable = false;
        for (const auto& r : writableRoots)
            if (!r.empty() && (at == r || startsWith(at, r + "/") || e == r || startsWith(e, r + "/"))) writable = true;
        if (!writable) out += (out.empty() ? "" : ":") + e;
    }
    return out.empty() ? "/usr/local/bin:/usr/bin:/bin" : out;
}

// ---------------------------------------------------------------------------
// Probes (run in forked children via forkProbe)
// ---------------------------------------------------------------------------
bool probeLandlockChild() {
    ChildSpec spec;
    Authority empty;
    spec.auth = &empty;
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) return false;
    spec.workspace = cwd;
    char tmp[] = "/tmp/pocket-probe-XXXXXX";
    if (!mkdtemp(tmp)) return false;
    spec.sessionTmp = tmp;
    uint64_t handled = 0;
    int r = landlockConfine(spec, &handled);
    rmdir(tmp);
    return r == 0;
}

bool probeSeccompChild() {
    if (seccompDenyInet() != 0) return false;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        close(fd);
        return false;  // filter did not block: broken
    }
    if (errno != ECONNREFUSED) return false;
    int ufd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ufd < 0) return false;  // unix sockets must keep working
    close(ufd);
    return true;
}

bool probeUserNsChild() {
    // Informational only (documented; not part of the enforcement path).
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Environment sanitization: default-deny allowlist.
// ---------------------------------------------------------------------------
bool looksSecretEnv(const std::string& name) {
    std::string n = toLower(name);
    if (n.find("api_key") != std::string::npos) return true;
    if (endsWith(n, "_key") || endsWith(n, "key") || startsWith(n, "key_")) {
        // Narrow: only well-known credential holders, not every "*key".
        if (n.find("ssh") != std::string::npos || n.find("api") != std::string::npos ||
            n.find("secret") != std::string::npos || n.find("token") != std::string::npos)
            return true;
    }
    if (n.find("token") != std::string::npos) return true;
    if (n.find("secret") != std::string::npos) return true;
    if (n.find("password") != std::string::npos) return true;
    if (n.find("passwd") != std::string::npos) return true;
    if (startsWith(n, "aws_")) return true;
    if (startsWith(n, "ssh_")) return true;
    if (n == "github_token" || startsWith(n, "github_")) return true;
    if (n.find("credentials") != std::string::npos) return true;
    if (n.find("private_key") != std::string::npos) return true;
    if (n == "key_env" || endsWith(n, "_key_env")) return true;
    return false;
}

namespace {

bool validEnvName(const std::string& n) {
    if (n.empty() || !(n[0] == '_' || isalpha((unsigned char)n[0]))) return false;
    for (char c : n)
        if (!(c == '_' || isalnum((unsigned char)c))) return false;
    return true;
}

void copyIfSet(std::vector<std::string>& out, const char* name) {
    const char* v = getenv(name);
    if (v) {
        out.push_back(std::string(name) + "=" + v);
    }
}

}  // namespace

std::string filterChildPath(const char* path, const std::string& workspace,
                            const std::string& tmpdir, const Authority* auth) {
    const char* roots[] = {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/opt", "/snap", nullptr};
    auto under = [&](const std::string& e) {
        if (auth && auth->unsafe) return true;
        if (e == workspace || e == tmpdir) return true;
        if (startsWith(e, workspace + "/") || startsWith(e, tmpdir + "/")) return true;
        if (auth)
            for (const auto& root : auth->readRoots)
                if (e == root || startsWith(e, root + "/")) return true;
        for (const char** r = roots; *r; ++r) {
            if (e == *r || startsWith(e, std::string(*r) + "/")) return true;
        }
        return false;
    };
    std::string out;
    std::string rest = path ? path : "";
    while (true) {
        size_t c = rest.find(':');
        std::string e = rest.substr(0, c);
        while (e.size() > 1 && e.back() == '/') e.pop_back();
        if (e.empty()) e = workspace;  // empty entry = child cwd
        if (!e.empty() && e[0] == '/') {
            // Canonicalize existing entries before checking grants; a .. or
            // symlink must not make an unrelated home directory look allowed.
            auto real = canonicalDir(e);
            if (real.ok) e = real.value;
            if (under(e)) out += (out.empty() ? "" : ":") + e;
        }
        if (c == std::string::npos) break;
        rest = rest.substr(c + 1);
    }
    if (out.empty()) out = "/usr/local/bin:/usr/bin:/bin";
    return out;
}

std::vector<std::string> buildChildEnv(const std::vector<std::string>& exposeEnv,
                                       const std::string& workspace, const std::string& tmpdir,
                                       const std::string& home, const Authority* auth) {
    std::vector<std::string> env;
    // Fixed allowlist of ordinary tool variables.
    static const char* kKeep[] = {"PATH", "USER",       "LOGNAME", "LANG",     "LANGUAGE",
                                  "TERM", "COLORTERM",  "NO_COLOR", "TZ",      "EDITOR",
                                  "VISUAL", "PAGER",    "SHELL",   "TZDIR",    nullptr};
    for (const char** p = kKeep; *p; ++p) copyIfSet(env, *p);
    // Locale LC_* family.
    for (char** e = ::environ; e && *e; ++e) {
        std::string kv(*e);
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string name = kv.substr(0, eq);
        if (startsWith(name, "LC_")) env.push_back(kv);
    }
    // Explicit user-approved passthrough (user config only, never project).
    for (const auto& name : exposeEnv) {
        if (!validEnvName(name)) continue;
        const char* v = getenv(name.c_str());
        if (!v) continue;
        if (looksSecretEnv(name))
            fprintf(stderr, "pocket: exposing secret-looking variable %s (explicit user config)\n",
                    name.c_str());
        env.push_back(name + "=" + v);
    }
    // Harness-controlled values (override anything inherited).
    auto set = [&](const std::string& kv) {
        std::string name = kv.substr(0, kv.find('='));
        env.erase(std::remove_if(env.begin(), env.end(),
                                 [&](const std::string& e) {
                                     return e.size() > name.size() && e[name.size()] == '=' &&
                                            e.compare(0, name.size(), name) == 0;
                                 }),
                  env.end());
        env.push_back(kv);
    };
    set("PWD=" + workspace);
    set("TMPDIR=" + tmpdir);
    set("TMP=" + tmpdir);
    set("TEMP=" + tmpdir);
    set("HOME=" + home);
    set("SHELL=/bin/bash");
    // $TMPDIR/bin holds the session's staged copy of pocket (kit + recursion).
    set("PATH=" + tmpdir + "/bin:" + filterChildPath(getenv("PATH"), workspace, tmpdir, auth));
    // Marker only (lets scripts detect the harness). Everything else a
    // recursive pocket needs lives in $TMPDIR/pocket.parent, never here.
    set("POCKETHARNESS=1");
    // The real voices directory (HOME is remapped inside the sandbox); kit say reads it from here.
    if (auto c = canonicalDir(homeDir() + "/.local/share/pocketharness/voices"); c.ok) set("POCKET_VOICES=" + c.value);
    return env;
}

// ---------------------------------------------------------------------------
// Destructive-command guard
// ---------------------------------------------------------------------------
namespace {

bool hasWord(const std::string& cmd, const std::string& word) {
    for (size_t i = 0; i + word.size() <= cmd.size(); ++i) {
        if (cmd.compare(i, word.size(), word) != 0) continue;
        bool left = i == 0 || (!isalnum((unsigned char)cmd[i - 1]) && cmd[i - 1] != '_' &&
                               cmd[i - 1] != '-');
        size_t e = i + word.size();
        bool right = e >= cmd.size() || (!isalnum((unsigned char)cmd[e]) && cmd[e] != '_' &&
                                        cmd[e] != '-');
        if (left && right) return true;
    }
    return false;
}

bool hasFlag(const std::string& cmd, char shortFlag, const char* longFlag) {
    // crude: look for "-x" inside a dash-group, or the long flag word
    for (size_t i = 0; i + 1 < cmd.size(); ++i) {
        if (cmd[i] == '-' && cmd[i + 1] != '-' && cmd[i + 1] != ' ' && cmd[i + 1] != '\'') {
            for (size_t j = i + 1; j < cmd.size() && cmd[j] != ' ' && cmd[j] != '\'' &&
                                       cmd[j] != '"' && cmd[j] != ';' && cmd[j] != '&';
                 ++j) {
                if (cmd[j] == shortFlag) return true;
            }
        }
    }
    if (longFlag && hasWord(cmd, longFlag)) return true;
    return false;
}

bool mentionsRootish(const std::string& cmd) {
    static const char* kRoots[] = {"/",        "/*",      "~",      "~/",     "$HOME",
                                   "${HOME}",  "$HOME/",  "/home",  "/root",  "/etc",
                                   "/usr",     "/var",    "/boot",  "/proc",  "/sys",
                                   "/dev",     "/tmp",    "/opt",   nullptr};
    for (const char** p = kRoots; *p; ++p) {
        std::string w(*p);
        // token-ish match: surrounded by whitespace/quotes/separators
        for (size_t i = 0; i + w.size() <= cmd.size(); ++i) {
            if (cmd.compare(i, w.size(), w) != 0) continue;
            bool left = i == 0 || strchr(" \t\n'\";=|&()$`", cmd[i - 1]) != nullptr;
            size_t e = i + w.size();
            bool right = e >= cmd.size() || strchr(" \t\n'\";/|&()`", cmd[e]) != nullptr;
            if (left && right) return true;
        }
    }
    return false;
}

bool mentionsDot(const std::string& cmd) {
    for (size_t i = 0; i < cmd.size(); ++i) {
        bool dotStar = i + 1 < cmd.size() && cmd[i] == '.' && cmd[i + 1] == '*';
        bool dotOnly = cmd[i] == '.' &&
                       (i + 1 >= cmd.size() || strchr(" \t\n'\";/|&()", cmd[i + 1])) &&
                       (i == 0 || strchr(" \t\n'\";=|&(/", cmd[i - 1]));
        bool dotdot = i + 2 <= cmd.size() && cmd.compare(i, 2, "..") == 0;
        if (dotStar || dotOnly || dotdot) return true;
    }
    return false;
}

// Argument lists of each rm command in a shell line, split at command
// separators and with simple quotes removed. Leading wrappers (sudo, env,
// VAR=value, command, xargs...) are skipped. Crude by design: the kernel
// sandbox is the real boundary; this only catches obvious accidents.
std::vector<std::vector<std::string>> rmInvocations(const std::string& cmd) {
    std::vector<std::vector<std::string>> out;
    std::vector<std::string> words;
    std::string word;
    bool quoted = false;
    char quote = 0;
    auto endWord = [&] {
        if (!word.empty() || quoted) words.push_back(word);
        word.clear();
        quoted = false;
    };
    auto endSegment = [&] {
        endWord();
        size_t i = 0;
        static const char* kWrap[] = {"sudo", "env", "command", "exec", "nice", "nohup", "time", "xargs", "then",
                                      "do", "else", "!", nullptr};
        while (i < words.size()) {
            bool wrap = words[i].find('=') != std::string::npos && words[i][0] != '-';
            for (const char** p = kWrap; *p && !wrap; ++p) wrap = words[i] == *p;
            if (!wrap) break;
            ++i;
        }
        if (i < words.size()) {
            const std::string& w = words[i];
            size_t slash = w.rfind('/');
            std::string base = slash == std::string::npos ? w : w.substr(slash + 1);
            if (base == "rm" || base == "\\rm")
                out.emplace_back(words.begin() + (long)i + 1, words.end());
        }
        words.clear();
    };
    // Heredoc bodies are data (file contents written by cat/tee/...), not
    // commands, unless they feed a shell. Delimiters queue per line; the
    // bodies are skipped at the next newline.
    std::vector<std::pair<std::string, bool>> heredocs;  // delimiter, strip tabs
    auto feedsShell = [&] {
        for (const auto& w : words) {
            if (w.find('=') != std::string::npos && w[0] != '-') continue;
            size_t slash = w.rfind('/');
            std::string base = slash == std::string::npos ? w : w.substr(slash + 1);
            if (base == "sudo" || base == "env" || base == "exec" || base == "command" || base == "nohup") continue;
            static const char* kShells[] = {"bash", "sh", "zsh", "dash", "ksh", "ash", "fish", "busybox", "ssh",
                                            "su", "eval", "source", ".", "xargs", "parallel", nullptr};
            for (const char** p = kShells; *p; ++p)
                if (base == *p) return true;
            return false;
        }
        return false;
    };
    for (size_t i = 0; i < cmd.size(); ++i) {
        char ch = cmd[i];
        if (quote) {
            if (ch == quote) quote = 0; else word += ch;
            continue;
        }
        if (ch == '<' && cmd.compare(i, 2, "<<") == 0 && cmd.compare(i, 3, "<<<") != 0) {
            size_t j = i + 2;
            bool strip = j < cmd.size() && cmd[j] == '-';
            if (strip) ++j;
            while (j < cmd.size() && (cmd[j] == ' ' || cmd[j] == '\t')) ++j;
            std::string delim;
            while (j < cmd.size() && !strchr(" \t\n;&|<>()", cmd[j])) {
                if (cmd[j] != '\'' && cmd[j] != '"' && cmd[j] != '\\') delim += cmd[j];
                ++j;
            }
            size_t eol = cmd.find('\n', j);
            std::string rest = cmd.substr(j, eol == std::string::npos ? std::string::npos : eol - j);
            bool piped = false;  // cat <<EOF | bash: the body still runs
            for (const char* sh : {"bash", "sh", "zsh", "dash", "ksh", "eval", "xargs", "ssh"})
                piped = piped || (rest.find('|') != std::string::npos && hasWord(rest, sh));
            if (!delim.empty() && !piped && !feedsShell()) heredocs.emplace_back(delim, strip);
            endWord();
            i = j - 1;
            continue;
        }
        if (ch == '\n' && !heredocs.empty()) {
            endSegment();
            for (const auto& [delim, strip] : heredocs) {
                while (i < cmd.size()) {
                    size_t eol = cmd.find('\n', i + 1);
                    std::string line = cmd.substr(i + 1, eol == std::string::npos ? std::string::npos : eol - i - 1);
                    i = eol == std::string::npos ? cmd.size() : eol;
                    if (strip) line.erase(0, line.find_first_not_of('\t') == std::string::npos ? line.size() :
                                                line.find_first_not_of('\t'));
                    if (line == delim) break;
                }
            }
            heredocs.clear();
            continue;
        }
        if (ch == '\'' || ch == '"') { quote = ch; quoted = true; continue; }
        if (ch == ' ' || ch == '\t') { endWord(); continue; }
        if (ch == '$' && i + 1 < cmd.size() && cmd[i + 1] == '{') {  // ${VAR} is one word, not a group
            size_t close = cmd.find('}', i);
            if (close != std::string::npos) { word += cmd.substr(i, close - i + 1); i = close; continue; }
        }
        if (strchr(";&|\n(){}`", ch)) { endSegment(); continue; }
        word += ch;
    }
    endSegment();
    return out;
}

}  // namespace

GuardResult classifyCommand(const std::string& cmd, const std::string& workspace, bool allowNet) {
    GuardResult r;
    std::string c = trim(cmd);
    if (c.find('\0') != std::string::npos) {
        r.verdict = Verdict::Deny;
        r.reason = "NUL byte in command";
        return r;
    }
    if (c.empty()) {
        r.verdict = Verdict::Deny;
        r.reason = "empty command";
        return r;
    }
    // Network clients while tool networking is off: fail fast with guidance
    // (seccomp would block them anyway).
    if (!allowNet) {
        static const char* kNet[] = {"curl", "wget", "ssh",  "scp",  "sftp",  "rsync",
                                     "nc",   "ncat", "socat", "telnet", "ftp", nullptr};
        for (const char** p = kNet; *p; ++p) {
            if (hasWord(c, *p)) {
                r.verdict = Verdict::Deny;
                r.reason = std::string("tool networking is disabled; command uses '") + *p +
                           "'. It stays off for this whole session: do not retry network "
                           "commands, continue offline with skills/files instead.";
                return r;
            }
        }
        if (hasWord(c, "git") &&
            (hasWord(c, "clone") || hasWord(c, "push") || hasWord(c, "pull") ||
             hasWord(c, "fetch") || hasWord(c, "ls-remote"))) {
            r.verdict = Verdict::Deny;
            r.reason = "tool networking is disabled; git remote operation blocked. It stays "
                       "off for this whole session: do not retry, continue offline.";
            return r;
        }
    }
    // Fork bomb.
    if (c.find(":(){") != std::string::npos || c.find(": (){") != std::string::npos) {
        r.verdict = Verdict::Deny;
        r.reason = "fork-bomb pattern blocked";
        return r;
    }
    // Disk/format/partition tools.
    static const char* kDisk[] = {"mkfs", "mkfs.ext4", "mkfs.btrfs", "mkswap", "fdisk",
                                  "parted", "gdisk", "sgdisk", "blkdiscard", nullptr};
    for (const char** p = kDisk; *p; ++p)
        if (hasWord(c, *p)) {
            r.verdict = Verdict::Deny;
            r.reason = std::string("disk/partition tool blocked: ") + *p;
            return r;
        }
    if (hasWord(c, "dd") && (c.find("of=/dev") != std::string::npos)) {
        r.verdict = Verdict::Deny;
        r.reason = "raw disk write blocked (dd of=/dev...)";
        return r;
    }
    // Raw disk redirect: ">/dev/sdX" with or without spaces (>/dev/null stays OK).
    for (size_t i = 0; i < c.size(); ++i) {
        if (c[i] != '>') continue;
        size_t j = i + 1;
        while (j < c.size() && (c[j] == ' ' || c[j] == '\t')) ++j;
        std::string tail = c.substr(j, 12);
        if (startsWith(tail, "/dev/sd") || startsWith(tail, "/dev/hd") ||
            startsWith(tail, "/dev/nvme") || startsWith(tail, "/dev/vd") ||
            startsWith(tail, "/dev/mmcblk")) {
            r.verdict = Verdict::Deny;
            r.reason = "raw disk write blocked";
            return r;
        }
    }
    static const char* kPower[] = {"shutdown", "reboot", "halt", "poweroff", nullptr};
    for (const char** p = kPower; *p; ++p)
        if (hasWord(c, *p)) {
            r.verdict = Verdict::Deny;
            r.reason = std::string("power command blocked: ") + *p;
            return r;
        }
    // Broad recursive chmod/chown.
    if ((hasWord(c, "chmod") || hasWord(c, "chown")) && hasFlag(c, 'R', "--recursive") &&
        (mentionsRootish(c) || mentionsDot(c) || c.find(" -R /") != std::string::npos ||
         c.find(" -R ~") != std::string::npos || c.find(" -R .") != std::string::npos)) {
        r.verdict = Verdict::Ask;
        r.reason = "broad recursive chmod/chown needs approval";
        return r;
    }
    // rm -r[f]: the classic. Judged per rm invocation (its own flags and
    // targets), so paths and flags elsewhere in the line never leak in.
    // Variables assigned from mktemp (P=$(mktemp -d)) name fresh scratch.
    std::vector<std::string> tempVars;
    for (const char* pat : {"=$(mktemp", "=`mktemp"}) {
        for (size_t at = c.find(pat); at != std::string::npos; at = c.find(pat, at + 1)) {
            size_t b = at;
            while (b > 0 && (isalnum((unsigned char)c[b - 1]) || c[b - 1] == '_')) --b;
            if (b < at && !isdigit((unsigned char)c[b])) tempVars.push_back(c.substr(b, at - b));
        }
    }
    for (const auto& args : rmInvocations(c)) {
        bool recursive = false, force = false, options = true;
        std::vector<std::string> targets;
        for (const auto& a : args) {
            if (options && a == "--") { options = false; continue; }
            if (options && startsWith(a, "--")) {
                if (a == "--no-preserve-root") {
                    r.verdict = Verdict::Deny;
                    r.reason = "rm --no-preserve-root blocked";
                    return r;
                }
                recursive = recursive || a == "--recursive";
                force = force || a == "--force";
            } else if (options && a.size() > 1 && a[0] == '-') {
                recursive = recursive || a.find_first_of("rR") != std::string::npos;
                force = force || a.find('f') != std::string::npos;
            } else {
                targets.push_back(a);
            }
        }
        if (!recursive) continue;
        for (const auto& t : targets) {
            if (t.empty()) {
                r.verdict = Verdict::Deny;
                r.reason = "empty recursive rm target blocked";
                return r;
            }
            if (t == "/" || t == "/*") {
                r.verdict = Verdict::Deny;
                r.reason = "recursive rm of filesystem root blocked";
                return r;
            }
            // Session scratch is private and already confined by the sandbox.
            bool scratch = (startsWith(t, "$TMPDIR/") || startsWith(t, "${TMPDIR}/")) &&
                           t.find("..") == std::string::npos && t.size() > t.find('/') + 1;
            for (const auto& v : tempVars) {
                for (const std::string& ref : {"$" + v, "${" + v + "}"})
                    if (startsWith(t, ref) && (t.size() == ref.size() || t[ref.size()] == '/') &&
                        t.find("..") == std::string::npos)
                        scratch = true;
            }
            if (scratch) continue;
            std::string normalized = std::filesystem::path(t).lexically_normal().string();
            std::string root = std::filesystem::path(workspace).lexically_normal().string();
            if (t[0] == '/' && !workspace.empty() && !startsWith(normalized, root + "/") && normalized != root &&
                t.find_first_of("*?$`") == std::string::npos) {
                r.verdict = Verdict::Deny;
                r.reason = "recursive rm outside the workspace blocked: " + t;
                return r;
            }
            if (!root.empty() && t[0] == '/' && normalized == root) {
                r.verdict = Verdict::Ask;
                r.reason = "recursive rm of the workspace itself needs approval; remove a named build/scratch directory instead";
                return r;
            }
            if (t.find_first_of("$`") != std::string::npos) {
                r.verdict = Verdict::Ask;
                r.reason = "recursive rm with a computed target needs approval (use $TMPDIR/name for scratch)";
                return r;
            }
            if (mentionsDot(normalized) || mentionsRootish(normalized) || (force && t.find('*') != std::string::npos &&
                                                         (t == "*" || startsWith(t, "/")))) {
                r.verdict = Verdict::Ask;
                r.reason = force ? "broad 'rm -rf' needs approval" : "broad recursive rm needs approval";
                return r;
            }
        }
    }
    // git destructive ops.
    if (hasWord(c, "git") && hasWord(c, "push") &&
        (hasFlag(c, 'f', "--force") || hasWord(c, "--force-with-lease"))) {
        r.verdict = Verdict::Ask;
        r.reason = "git force-push rewrites shared history; needs approval";
        return r;
    }
    if (hasWord(c, "git") && hasWord(c, "reset") && hasWord(c, "--hard")) {
        r.verdict = Verdict::Ask;
        r.reason = "'git reset --hard' can destroy uncommitted work; needs approval";
        return r;
    }
    if (hasWord(c, "git") && hasWord(c, "clean") && hasFlag(c, 'f', "--force")) {
        r.verdict = Verdict::Ask;
        r.reason = "'git clean -f' deletes untracked files; needs approval";
        return r;
    }
    if (hasWord(c, "git") && hasWord(c, "branch") && hasFlag(c, 'D', "--delete")) {
        r.verdict = Verdict::Ask;
        r.reason = "'git branch -D' needs approval";
        return r;
    }
    return r;  // Allow
}

bool isReadOnlyBash(const std::string& cmd, std::string* why) {
    auto deny = [&](const std::string& reason) { if (why) *why = reason; return false; };
    std::string c = trim(cmd);
    if (c.empty()) return deny("empty command");
    if (c.find('\0') != std::string::npos) return deny("NUL byte in command");
    // One simple command: no lists, pipes, redirection, substitution,
    // grouping, or backgrounding. Pipes are excluded on purpose: `a | b`
    // would need both sides proven, and single commands cover the evidence
    // surface (ls/find/grep/git status/diff/log).
    if (c.find_first_of(";|&()<>\n$`") != std::string::npos)
        return deny("one simple command only: no pipes, redirection, lists, substitution, or backgrounding");
    // Quote-aware argv split. Bash still does the real parse, but quote
    // removal here only deletes quote characters, so an allowlisted word
    // cannot become another binary there (a mismatch fails lookup instead).
    std::vector<std::string> argv;
    std::string cur;
    char quote = 0;
    bool esc = false;
    for (char ch : c) {
        if (esc) { cur.push_back(ch); esc = false; continue; }
        if (ch == '\\') { esc = true; continue; }
        if (quote && ch == quote) { quote = 0; continue; }
        if (!quote && (ch == '\'' || ch == '"')) { quote = ch; continue; }
        if (!quote && (ch == ' ' || ch == '\t')) {
            if (!cur.empty()) { argv.push_back(cur); cur.clear(); }
            continue;
        }
        cur.push_back(ch);
    }
    if (esc || quote) return deny("unbalanced quote or trailing escape");
    if (!cur.empty()) argv.push_back(cur);
    if (argv.empty()) return deny("empty command");
    // Bare binary name only: no paths (PATH lookup is already filtered to
    // sandbox-safe roots) and no expansions that could swap argv[0]
    // (a `*` first word would execute whatever filename sorts first).
    const std::string& bin = argv[0];
    if (bin.find('/') != std::string::npos || bin.find_first_of("*?[{~") != std::string::npos)
        return deny("command must be a bare binary name (no paths or expansions)");
    static const std::set<std::string> kBins = {"basename", "cat",  "diff",   "dirname", "du",
                                                "fd",       "file", "find",   "git",     "grep",
                                                "head",     "ls",   "pwd",    "realpath", "rg",
                                                "stat",     "tail", "tree",   "wc"};
    if (!kBins.count(bin)) return deny("'" + bin + "' is not in the read-only command allowlist");
    auto hasArg = [&](const char* a) {
        return std::find(argv.begin() + 1, argv.end(), a) != argv.end();
    };
    if (bin == "find")
        for (const char* bad : {"-exec", "-execdir", "-ok", "-okdir", "-delete", "-fls", "-fprint", "-fprint0", "-fprintf"})
            if (hasArg(bad)) return deny("find '" + std::string(bad) + "' can execute or write; unavailable read-only");
    // Short/long option families with attached values (-xcat, --exec=cat,
    // -ofile) are matched by prefix, not only as separate words.
    if (bin == "fd")
        for (size_t k = 1; k < argv.size(); ++k) {
            const std::string& a = argv[k];
            bool shortRun = a.size() > 1 && a[0] == '-' && a[1] != '-' &&
                            a.find_first_of("xX") != std::string::npos;
            if (shortRun || startsWith(a, "--exec"))
                return deny("fd '" + a + "' executes commands; unavailable read-only");
        }
    if (bin == "tree")
        for (size_t k = 1; k < argv.size(); ++k) {
            const std::string& a = argv[k];
            bool shortRun = a.size() > 1 && a[0] == '-' && a[1] != '-' && a.find('o') != std::string::npos;
            if (shortRun || startsWith(a, "--output") || a == "--fromfile")
                return deny("tree '" + a + "' can write a file; unavailable read-only");
        }
    if (bin == "file")
        for (size_t k = 1; k < argv.size(); ++k)
            if (argv[k] == "--compile" || (argv[k].size() > 1 && argv[k][0] == '-' && argv[k][1] != '-' &&
                                            argv[k].find('C') != std::string::npos))
                return deny("file -C writes a compiled magic file; unavailable read-only");
    if (bin == "rg")
        for (size_t k = 1; k < argv.size(); ++k)
            if (argv[k] == "--pre" || argv[k] == "--pre-glob" || startsWith(argv[k], "--pre=") ||
                startsWith(argv[k], "--pre-glob="))
                return deny("rg '" + argv[k] + "' runs a preprocessor; unavailable read-only");
    if (bin == "git") {
        static const std::set<std::string> kGit = {"blame", "cat-file", "describe", "diff", "grep",
                                                   "log", "ls-files", "ls-tree", "rev-parse", "show", "status"};
        std::string sub;
        for (size_t k = 1; k < argv.size(); ++k) {
            if (argv[k] == "-c" || argv[k] == "--config-env" || startsWith(argv[k], "--config-env="))
                return deny("git -c/--config-env can inject executable config; unavailable read-only");
            if (argv[k] == "--output" || startsWith(argv[k], "--output=") || argv[k] == "-o")
                return deny("git --output writes files; unavailable read-only");
            if (argv[k] == "--ext-diff" || argv[k] == "--textconv" || argv[k] == "--open-files-in-pager" ||
                startsWith(argv[k], "--open-files-in-pager=") ||
                (sub == "grep" && startsWith(argv[k], "-O")))
                return deny("git '" + argv[k] + "' can run an external program; unavailable read-only");
            if (sub.empty() && !startsWith(argv[k], "-")) sub = argv[k];
        }
        if (sub.empty()) return deny("git needs an explicit read-only subcommand");
        if (!kGit.count(sub)) return deny("git '" + sub + "' is not provably read-only");
    }
    return true;
}

}  // namespace pocket
