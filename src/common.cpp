// PocketHarness - shared helpers implementation.
#include "common.h"

#include <cstring>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace pocket {

std::string trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r'))
        ++a;
    while (b > a &&
           (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r'))
        --b;
    return std::string(s.substr(a, b - a));
}

bool startsWith(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() &&
           s.substr(s.size() - suffix.size()) == suffix;
}

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i == s.size() || s[i] == '\n') {
            std::string line = s.substr(start, i - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            out.push_back(std::move(line));
            start = i + 1;
        }
    }
    return out;
}

std::string closestName(const std::vector<std::string>& known, const std::string& name) {
    std::string best;
    size_t limit = std::max<size_t>(2, name.size() / 3) + 1;
    for (const auto& k : known) {  // edit distance, one row at a time
        std::vector<size_t> row(k.size() + 1);
        for (size_t j = 0; j < row.size(); ++j) row[j] = j;
        for (size_t i = 0; i < name.size(); ++i) {
            size_t diagonal = row[0];
            row[0] = i + 1;
            for (size_t j = 0; j < k.size(); ++j) {
                size_t cost = std::min({row[j] + 1, row[j + 1] + 1, diagonal + (name[i] != k[j])});
                diagonal = row[j + 1];
                row[j + 1] = cost;
            }
        }
        if (row.back() < limit) limit = row.back(), best = k;
    }
    return best;
}

std::string join(const std::vector<std::string>& parts, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += sep;
        out += parts[i];
    }
    return out;
}

std::string toLower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = (char)tolower((unsigned char)c);
    return out;
}

std::string sanitizeTerminal(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        unsigned char c = (unsigned char)in[i];
        if (c == 0x1b) {
            // ECMA-48 final bytes include punctuation (e.g. CSI 2~).
            ++i;
            if (i < in.size() && in[i] == '[') {
                ++i;
                while (i < in.size() && !(in[i] >= 0x40 && in[i] <= 0x7e))
                    ++i;
                if (i < in.size()) ++i;
            } else if (i < in.size() && in[i] == ']') {
                ++i;
                while (i < in.size() && in[i] != '\x07') {
                    if (in[i] == 0x1b && i + 1 < in.size() && in[i + 1] == '\\') {
                        i += 2;
                        break;
                    }
                    ++i;
                }
                if (i < in.size() && in[i] == '\x07') ++i;
            } else if (i < in.size() && (in[i] == '(' || in[i] == ')' || in[i] == '#')) {
                i += 2;  // charset selection etc.
            } else if (i < in.size()) {
                ++i;
            }
            continue;
        }
        if (c < 0x20 && c != '\n' && c != '\t') {
            ++i;  // drop other C0 controls
            continue;
        }
        if (c == 0x7f) {
            ++i;  // drop DEL
            continue;
        }
        if (c == 0xc2 && i + 1 < in.size() && (unsigned char)in[i + 1] >= 0x80 && (unsigned char)in[i + 1] < 0xa0) {
            i += 2;  // C1 controls: U+009B is CSI, U+009D is OSC
            continue;
        }
        out.push_back(in[i]);
        ++i;
    }
    return out;
}

std::string expandHome(std::string_view path) {
    if (path == "~" || startsWith(path, "~/")) {
        std::string h = homeDir();
        if (path.size() == 1) return h;
        return h + std::string(path.substr(1));
    }
    return std::string(path);
}

Result<std::string> readFileBounded(const std::string& path, size_t maxBytes) {
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return Result<std::string>::Err("cannot open " + path);
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return Result<std::string>::Err("not a regular file: " + path);
    }
    std::string out;
    char buf[65536];
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return Result<std::string>::Err("cannot read " + path);
        }
        if (n == 0) break;
        total += (size_t)n;
        if (total > maxBytes) {
            close(fd);
            return Result<std::string>::Err("file too large: " + path);
        }
        out.append(buf, (size_t)n);
    }
    close(fd);
    return Result<std::string>::Ok(std::move(out));
}

namespace {
// Write everything to a file created here, or remove it again.
VoidResult createAndFill(const std::string& path, std::string_view data, mode_t mode, bool durable) {
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) return VoidResult::Err(std::string("cannot create file: ") + strerror(errno));
    const char* failed = nullptr;
    for (size_t off = 0; off < data.size() && !failed;) {
        ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) failed = "write failed";
        else off += (size_t)n;
    }
    if (!failed && durable && fsync(fd) != 0) failed = "fsync failed";
    close(fd);
    if (!failed) return VoidResult::Ok();
    unlink(path.c_str());
    return VoidResult::Err(failed);
}
}  // namespace

VoidResult writeNewFile(const std::string& path, std::string_view data, mode_t mode) {
    auto r = createAndFill(path, data, mode, false);
    return r.ok ? r : VoidResult::Err(r.error + " for " + path);
}

VoidResult atomicWriteFile(const std::string& path, const std::string& data, mode_t mode, bool durable) {
    struct stat old{};  // the rename would put a plain file in place of a pipe, a device or a link to one
    if (stat(path.c_str(), &old) == 0 && !S_ISREG(old.st_mode)) return VoidResult::Err("not a regular file: " + path);
    std::string tmp = path + ".tmp." + randHex(4);
    auto r = createAndFill(tmp, data, mode, durable);
    if (!r.ok) return VoidResult::Err(r.error + " for " + path);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return VoidResult::Err("rename failed for " + path);
    }
    return VoidResult::Ok();
}

VoidResult writeOutputFile(const std::string& path, const std::string& data) {
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        auto d = ensureDir(path.substr(0, slash));
        if (!d.ok) return d;
    }
    return atomicWriteFile(path, data);
}

VoidResult appendLine(const std::string& path, const std::string& line) {
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return VoidResult::Err("cannot open session file " + path);
    std::string rec = line + "\n";
    size_t off = 0;
    while (off < rec.size()) {
        ssize_t n = write(fd, rec.data() + off, rec.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(fd);
            return VoidResult::Err("session write failed");
        }
        off += (size_t)n;
    }
    int synced = fsync(fd);
    close(fd);
    if (synced != 0) return VoidResult::Err("session fsync failed");
    return VoidResult::Ok();
}

VoidResult ensureDir(const std::string& path, mode_t mode) {
    if (path.empty()) return VoidResult::Err("empty dir path");
    std::string cur;
    size_t i = 0;
    if (path[0] == '/') {
        cur = "/";
        i = 1;
    }
    while (i <= path.size()) {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        std::string part = path.substr(i, j - i);
        if (!part.empty() && part != ".") {
            // Separate from the previous component. A one-character prefix
            // ("a/b") is still a component, so the length test cannot gate this.
            if (!cur.empty() && cur.back() != '/') cur += "/";
            if (cur.empty()) cur = part;
            else cur += part;
            if (mkdir(cur.c_str(), mode) != 0 && errno != EEXIST)
                return VoidResult::Err("cannot create dir " + cur);
        }
        i = j + 1;
    }
    return VoidResult::Ok();
}

std::string homeDir() {
    if (const char* h = getenv("HOME")) {
        if (h[0] != '\0') return h;
    }
    struct passwd* pw = getpwuid(getuid());
    if (pw && pw->pw_dir) return pw->pw_dir;
    return "/tmp";
}

int64_t nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int64_t wallNowMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

std::string randHex(size_t bytes) {
    static const char* hexd = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    unsigned char buf[64];
    size_t got = 0;
    if (fd >= 0) {
        while (got < bytes) {
            ssize_t n = read(fd, buf, sizeof(buf) < bytes - got ? sizeof(buf) : bytes - got);
            if (n <= 0) break;
            for (ssize_t k = 0; k < n; ++k) {
                out.push_back(hexd[buf[k] >> 4]);
                out.push_back(hexd[buf[k] & 15]);
            }
            got += (size_t)n;
        }
        close(fd);
    }
    while (out.size() < bytes * 2) {
        unsigned v = (unsigned)rand();
        out.push_back(hexd[v & 15]);
        out.push_back(hexd[(v >> 4) & 15]);
    }
    return out;
}

std::string baseName(const std::string& path) {
    size_t i = path.find_last_of('/');
    if (i == std::string::npos) return path;
    return path.substr(i + 1);
}

std::string base64Encode(std::string_view in) {
    static const char* kTab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (size_t i = 0; i < in.size(); i += 3) {
        unsigned n = (unsigned char)in[i] << 16;
        size_t len = in.size() - i;
        if (len > 1) n |= (unsigned char)in[i + 1] << 8;
        if (len > 2) n |= (unsigned char)in[i + 2];
        out.push_back(kTab[(n >> 18) & 63]);
        out.push_back(kTab[(n >> 12) & 63]);
        out.push_back(len > 1 ? kTab[(n >> 6) & 63] : '=');
        out.push_back(len > 2 ? kTab[n & 63] : '=');
    }
    return out;
}

bool base64Decode(std::string_view in, std::string& out) {
    out.clear();
    out.reserve(in.size() / 4 * 3 + 3);
    unsigned bits = 0;
    int have = 0;
    bool padded = false;
    for (unsigned char c : in) {
        if (c == '\n' || c == '\r') continue;
        if (c == '=') { padded = true; continue; }
        const int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 :
                      c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : -1;
        if (v < 0 || padded) return false;
        bits = bits << 6 | (unsigned)v;
        if ((have += 6) < 8) continue;
        have -= 8;
        out.push_back((char)(bits >> have & 0xff));
    }
    return have < 6;  // one leftover character encodes nothing
}

}  // namespace pocket
