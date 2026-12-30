// PocketHarness - `pocket kit` native superpowers.
#include "kit.h"
#include "kit_audio.h"
#include "config.h"
#include "kit_lint.h"
#include "kit_media.h"
#include "kit_ops.h"
#include "kit_studio.h"
#include "kit_video.h"

#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cerrno>
#include <filesystem>
#include <map>
#include <set>

#include "brain.h"
#include "common.h"
#include "json.h"
#include "process.h"
#include "sandbox.h"
#include "wisdom.h"

namespace pocket {

namespace {

constexpr const char* kUA =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140 Safari/537.36";

int fail(const std::string& msg) {
    fprintf(stderr, "pocket kit: %s\n", msg.c_str());
    return 1;
}

SpawnResult run(std::vector<std::string> argv, long timeoutMs, size_t limit = 8 << 20) {
    SpawnOpts o;
    o.exe = argv[0];
    o.argv = std::move(argv);
    o.timeoutMs = timeoutMs;
    o.outLimit = limit;
    return spawn(o);
}

// An error page is still a page: `status` tells the caller which one it got.
Result<std::string> fetch(const std::string& url, long timeoutSec = 20, int* status = nullptr) {
    if (!startsWith(url, "http://") && !startsWith(url, "https://"))
        return Result<std::string>::Err("URL must be http(s)");
    SpawnResult r = run({"curl", "--disable", "-sSL", "--compressed", "-A", kUA, "--max-time",
                         std::to_string(timeoutSec), "--max-filesize", "8000000", "--proto",
                         "=http,https", "-w", "\n%{http_code}", url},
                        (timeoutSec + 2) * 1000);
    if (!r.ok || r.exitCode != 0)
        return Result<std::string>::Err("fetch failed: " + trim(r.err.substr(0, 300)));
    const size_t end = r.out.rfind('\n');
    if (!r.truncated && end != std::string::npos) {
        if (status) *status = atoi(r.out.c_str() + end + 1);
        r.out.resize(end);
    }
    return Result<std::string>::Ok(std::move(r.out));
}

std::string entity(std::string_view e) {
    static const std::map<std::string, std::string> named = {
        {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"}, {"nbsp", " "},
        {"mdash", "—"}, {"ndash", "–"}, {"hellip", "…"}, {"copy", "©"}, {"rsquo", "’"},
        {"lsquo", "‘"}, {"rdquo", "”"}, {"ldquo", "“"}, {"middot", "·"}, {"times", "×"}};
    if (!e.empty() && e[0] == '#') {
        long cp = e.size() > 1 && (e[1] == 'x' || e[1] == 'X') ? strtol(std::string(e.substr(2)).c_str(), nullptr, 16)
                                                                : atol(std::string(e.substr(1)).c_str());
        if (cp <= 0 || cp > 0x10FFFF) return "";
        std::string o;
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) o += (char)(0xC0 | cp >> 6), o += (char)(0x80 | (cp & 63));
        else if (cp < 0x10000)
            o += (char)(0xE0 | cp >> 12), o += (char)(0x80 | (cp >> 6 & 63)), o += (char)(0x80 | (cp & 63));
        else
            o += (char)(0xF0 | cp >> 18), o += (char)(0x80 | (cp >> 12 & 63)),
                o += (char)(0x80 | (cp >> 6 & 63)), o += (char)(0x80 | (cp & 63));
        return o;
    }
    auto it = named.find(std::string(e));
    return it == named.end() ? "" : it->second;
}

std::string decodeEntities(std::string_view s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        size_t semi = s[i] == '&' ? s.find(';', i) : std::string_view::npos;
        if (semi != std::string_view::npos && semi - i <= 10) {
            std::string d = entity(s.substr(i + 1, semi - i - 1));
            if (!d.empty()) { o += d; i = semi; continue; }
        }
        o += s[i];
    }
    return o;
}

std::map<std::string, std::string> attributes(std::string_view tag) {
    std::map<std::string, std::string> out;
    size_t p = 0;
    if (!tag.empty() && tag[0] == '<') {
        p = 1;
        if (p < tag.size() && tag[p] == '/') ++p;
        while (p < tag.size() && !isspace((unsigned char)tag[p]) && tag[p] != '>') ++p;
    }
    while (p < tag.size() && out.size() < 256) {
        while (p < tag.size() && isspace((unsigned char)tag[p])) ++p;
        if (p == tag.size() || tag[p] == '>') break;
        if (tag[p] == '/') { ++p; continue; }
        size_t begin = p;
        while (p < tag.size() && !isspace((unsigned char)tag[p]) && tag[p] != '=' && tag[p] != '>' && tag[p] != '/') ++p;
        if (begin == p) { ++p; continue; }
        std::string name = toLower(tag.substr(begin, p - begin));
        while (p < tag.size() && isspace((unsigned char)tag[p])) ++p;
        std::string value;
        if (p < tag.size() && tag[p] == '=') {
            ++p;
            while (p < tag.size() && isspace((unsigned char)tag[p])) ++p;
            char quote = p < tag.size() ? tag[p] : 0;
            if (quote == '\"' || quote == '\'') {
                begin = ++p;
                while (p < tag.size() && tag[p] != quote) ++p;
                value = std::string(tag.substr(begin, p - begin));
                if (p < tag.size()) ++p;
            } else {
                begin = p;
                while (p < tag.size() && !isspace((unsigned char)tag[p]) && tag[p] != '>') ++p;
                value = std::string(tag.substr(begin, p - begin));
            }
        }
        out.emplace(std::move(name), decodeEntities(value));
    }
    return out;
}

}  // namespace

std::map<std::string, std::string> htmlAttrs(std::string_view tag) { return attributes(tag); }
std::string htmlAttr(std::string_view tag, const std::string& name) {
    auto attrs = attributes(tag);
    auto it = attrs.find(toLower(name));
    return it == attrs.end() ? "" : it->second;
}

std::string urlDecode(std::string_view s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) &&
            isxdigit((unsigned char)s[i + 2])) {
            o += (char)strtol(std::string(s.substr(i + 1, 2)).c_str(), nullptr, 16);
            i += 2;
        } else o += s[i] == '+' ? ' ' : s[i];
    }
    return o;
}

std::string htmlToText(std::string_view html, std::vector<std::string>* links) {
    static const std::set<std::string> skip = {"script", "style", "noscript", "svg", "template", "iframe"};
    static const std::set<std::string> block = {"p", "div", "br", "tr", "section", "article", "header", "footer",
                                                "ul", "ol", "table", "blockquote", "pre", "main", "nav", "form",
                                                "hr", "dd", "dt", "figure", "figcaption", "aside"};
    std::string out, title;
    std::string skipping;  // tag whose content is dropped
    std::string href;
    bool inTitle = false, pre = false;
    size_t linkStart = 0;
    constexpr char kSpace = 1, kTab = 2;  // stand for blanks inside <pre>, which carry meaning
    auto opensTag = [&](size_t i) {
        const char c = i + 1 < html.size() ? html[i + 1] : 0;
        return html[i] == '<' && (isalpha((unsigned char)c) || c == '/' || c == '!' || c == '?');
    };
    for (size_t i = 0; i < html.size();) {
        if (!opensTag(i)) {
            size_t e = html.find('<', i + 1);
            std::string t = decodeEntities(html.substr(i, e == std::string_view::npos ? e : e - i));
            if (pre) std::replace(t.begin(), t.end(), ' ', kSpace), std::replace(t.begin(), t.end(), '\t', kTab);
            if (inTitle) title += t;
            else if (skipping.empty()) out += t;
            i = e == std::string_view::npos ? html.size() : e;
            continue;
        }
        if (html.compare(i, 4, "<!--") == 0) {
            size_t e = html.find("-->", i);
            i = e == std::string_view::npos ? html.size() : e + 3;
            continue;
        }
        size_t e = i + 1;  // a '>' inside a quoted attribute does not end the tag
        for (char quote = 0, last = 0; e < html.size() && (quote || html[e] != '>'); ++e) {
            const char c = html[e];
            if (quote) quote = c == quote ? 0 : quote;
            else if ((c == '"' || c == '\'') && last == '=') quote = c;
            if (!isspace((unsigned char)c)) last = c;
        }
        if (e == html.size()) e = html.find('>', i);  // the quote never closes
        if (e == std::string_view::npos) break;
        std::string_view tag = html.substr(i + 1, e - i - 1);
        i = e + 1;
        bool close = !tag.empty() && tag[0] == '/';
        std::string name;
        for (size_t k = close; k < tag.size() && (isalnum((unsigned char)tag[k])); ++k)
            name += (char)tolower((unsigned char)tag[k]);
        if (!skipping.empty()) {
            if (close && name == skipping) skipping.clear();
            continue;
        }
        if (name == "title") { inTitle = !close; continue; }
        if (!close && skip.count(name) && tag.back() != '/') {
            skipping = name;
            // Code is full of '<': nothing but its own end tag closes it.
            if (name == "script" || name == "style")
                while (i < html.size() && toLower(html.substr(i, name.size() + 2)) != "</" + name)
                    i = std::min(html.find('<', i + 1), html.size());
            continue;
        }
        if (name == "pre") pre = !close;
        if (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6')
            out += close ? "\n" : "\n\n" + std::string((size_t)(name[1] - '0'), '#') + " ";
        else if (name == "li") out += close ? "" : "\n- ";
        else if (name == "td" || name == "th") out += close ? "" : " | ";
        else if (block.count(name)) out += "\n";
        else if (name == "a" && links) {
            if (!close) { href = htmlAttr(tag, "href"); linkStart = out.size(); }
            else if (!href.empty() && !startsWith(href, "#") && !startsWith(href, "javascript:") &&
                     out.size() > linkStart) {
                links->push_back(decodeEntities(href));
                out += " [" + std::to_string(links->size()) + "]";
                href.clear();
            }
        }
    }
    // Collapse whitespace: single spaces within lines, at most one blank line.
    std::string clean;
    int blank = 0;
    for (std::string line : splitLines(out)) {
        std::string l;
        bool sp = false;
        for (size_t k = 0; k < line.size(); ++k) {
            const bool nbsp = line.compare(k, 2, "\xc2\xa0") == 0;  // the second byte alone is part of a letter
            if (nbsp || line[k] == ' ' || line[k] == '\t' || line[k] == '\r') { sp = !l.empty(); k += nbsp; continue; }
            if (sp) l += ' ';
            sp = false;
            l += line[k] == kSpace ? ' ' : line[k] == kTab ? '\t' : line[k];
        }
        if (l.empty()) { if (++blank == 1 && !clean.empty()) clean += "\n"; continue; }
        blank = 0;
        clean += l + "\n";
    }
    title = trim(title);
    if (title.empty() || startsWith(clean, "# " + title)) return clean;
    return "# " + title + "\n\n" + clean;
}

std::string springEasing(double k, double c, double m, double* durationMs) {
    if (durationMs) *durationMs = 0;
    if (!std::isfinite(k) || !std::isfinite(c) || !std::isfinite(m) || k <= 0 || c <= 0 || m <= 0) return "";
    const double omega = std::sqrt(k) / std::sqrt(m), alpha = (c / m) / 2;
    if (!std::isfinite(omega) || !std::isfinite(alpha) || omega <= 0 || alpha <= 0) return "";
    const double ratio = alpha / omega;
    const bool critical = std::fabs(ratio - 1) < 1e-8;
    const double beta = ratio < 1 && !critical ? omega * std::sqrt((1 - ratio) * (1 + ratio)) : 0;
    const double root = ratio > 1 && !critical ? std::sqrt((1 - 1 / ratio) * (1 + 1 / ratio)) : 0;
    const double slow = ratio > 1 ? -(omega / alpha) * omega / (1 + root) : 0;
    const double fast = ratio > 1 ? -alpha * (1 + root) : 0;
    if (!std::isfinite(beta) || !std::isfinite(fast) || (ratio > 1 && slow == 0)) return "";
    // Closed-form unit-step response, starting at rest. The Euler integrator
    // previously diverged for stiff springs and silently snapped unfinished ones.
    auto response = [&](double t, bool envelope) {
        double error, speed;
        if (critical) {
            const double wt = omega * t, decay = std::exp(-wt);
            error = (1 + wt) * decay;
            speed = omega * wt * decay;
        } else if (ratio < 1) {
            const double decay = std::exp(-alpha * t), q = alpha / beta;
            error = decay * (envelope ? std::hypot(1.0, q) : std::cos(beta * t) + q * std::sin(beta * t));
            speed = decay * (omega / beta) * omega;
        } else {
            const double a = -fast / (slow - fast), b = slow / (slow - fast);
            error = a * std::exp(slow * t) + b * std::exp(fast * t);
            speed = a * (-slow) * (std::exp(slow * t) - std::exp(fast * t));
        }
        return std::pair<double, double>{error, speed};
    };
    auto settled = [&](double t) {
        const auto [error, speed] = response(t, true);
        return std::isfinite(error) && std::isfinite(speed) && error <= 0.001 && speed <= 0.01;
    };
    // Bound both the settling horizon and the amount of generated CSS.
    double lo = 0, hi = 0.001;
    while (hi < 60 && !settled(hi)) hi = std::min(60.0, hi * 2);
    if (!settled(hi)) return "";
    for (int i = 0; i < 40; ++i) {
        double mid = (lo + hi) / 2;
        if (settled(mid)) hi = mid;
        else lo = mid;
    }
    const double intervals = std::max(40.0, std::ceil(beta * hi * 16 / M_PI));
    if (!std::isfinite(intervals) || intervals > 2048) return "";
    const int count = (int)intervals;
    std::string result = "linear(0";
    for (int i = 1; i < count; ++i) {
        const double value = 1 - response(hi * i / count, false).first;
        if (!std::isfinite(value)) return "";
        char text[32];
        snprintf(text, sizeof text, ", %.6g", value);
        result += text;
    }
    if (durationMs) *durationMs = hi * 1000;
    return result + ", 1)";
}

std::vector<std::string> slopScan(const std::string& path, const std::string& content) {
    std::vector<std::string> out;
    std::string lp = toLower(path);
    bool prose = endsWith(lp, ".md") || endsWith(lp, ".txt") || endsWith(lp, ".html") || endsWith(lp, ".rst");
    const std::string file = lp.substr(lp.rfind('/') + 1);
    const bool comments = startsWith(file, "tsconfig") || startsWith(file, "jsconfig") || file == "devcontainer.json" ||
                          ("/" + lp).find("/.vscode/") != std::string::npos;  // JSON in which comments are legal
    if (endsWith(lp, ".json") && !comments && !content.empty()) {
        auto v = json::parse(content);
        if (!v.ok) out.push_back("invalid JSON: " + v.error);
    }
    static const char* kCode[] = {"... existing code", "... rest of", "rest of the code", "rest of file",
                                  "remains unchanged", "remain unchanged", "same as before",
                                  "todo: implement", "not implemented", "implement this",
                                  "your code here", "placeholder implementation", "(omitted for brevity)",
                                  "omitted for brevity", "... (truncated)", "etc. etc."};
    static const char* kProse[] = {"as an ai", "i hope this helps", "delve", "tapestry", "testament to",
                                   "in today's fast-paced", "unlock the power", "elevate your",
                                   "seamlessly integrat", "game-changer", "cutting-edge solution"};
    int ln = 0;
    bool conflict = false;  // on its own, "=======" underlines a heading
    for (const std::string& raw : splitLines(content)) {
        ++ln;
        if (out.size() >= 20) break;
        const bool opens = startsWith(raw, "<<<<<<< "), closes = startsWith(raw, ">>>>>>> ");
        if (opens || closes || (conflict && raw == "======="))
            out.push_back("line " + std::to_string(ln) + ": merge conflict marker");
        conflict = opens || (conflict && !closes);
        std::string l = toLower(raw);
        for (const char* p : kCode)
            if (l.find(p) != std::string::npos) {
                out.push_back("line " + std::to_string(ln) + ": placeholder/stub \"" + p + "\"");
                break;
            }
        std::string t = trim(l);
        if (t == "// ..." || t == "# ..." || t == "/* ... */" || t == "..." || t == "<!-- ... -->")
            out.push_back("line " + std::to_string(ln) + ": elided code placeholder");
        if (prose)
            for (const char* p : kProse)
                if (l.find(p) != std::string::npos) {
                    out.push_back("line " + std::to_string(ln) + ": AI-tell phrasing \"" + p + "\"");
                    break;
                }
    }
    return out;
}

std::string hostProbe(const std::string& dir) {
    std::string s;
    struct utsname u{};
    if (uname(&u) == 0) s += std::string("os: ") + u.sysname + " " + u.release + " " + u.machine + "\n";
    if (auto t = readFileBounded("/etc/os-release", 8192); t.ok)
        for (const auto& l : splitLines(t.value))
            if (startsWith(l, "PRETTY_NAME=")) s += "distro: " + trim(l.substr(12)) + "\n";
    std::string cpu;
    if (auto t = readFileBounded("/proc/cpuinfo", 1 << 20); t.ok)
        for (const auto& l : splitLines(t.value))
            if (startsWith(l, "model name")) { cpu = trim(l.substr(l.find(':') + 1)); break; }
    s += "cpu: " + std::to_string(sysconf(_SC_NPROCESSORS_ONLN)) + " cores" + (cpu.empty() ? "" : " · " + cpu) + "\n";
    if (auto t = readFileBounded("/proc/meminfo", 65536); t.ok) {
        long total = 0, avail = 0;
        for (const auto& l : splitLines(t.value)) {
            if (startsWith(l, "MemTotal:")) total = atol(l.c_str() + 9);
            if (startsWith(l, "MemAvailable:")) avail = atol(l.c_str() + 13);
        }
        s += "memory: " + std::to_string(avail / 1048576) + " GiB free of " + std::to_string(total / 1048576) + " GiB\n";
    }
    if (auto t = readFileBounded("/proc/loadavg", 256); t.ok) s += "load: " + trim(t.value.substr(0, 14)) + "\n";
    struct statvfs fs{};
    if (statvfs(dir.c_str(), &fs) == 0)
        s += "disk: " + std::to_string((long)(fs.f_bavail * fs.f_frsize >> 30)) + " GiB free at " + dir + "\n";
    std::string gpu;
    if (access("/proc/driver/nvidia/version", R_OK) == 0) gpu = "nvidia";
    if (access("/dev/dri/renderD128", F_OK) == 0) gpu += gpu.empty() ? "dri" : "+dri";
    if (!gpu.empty()) s += "gpu: " + gpu + "\n";
    if (auto t = readFileBounded("/sys/class/power_supply/BAT0/capacity", 16); t.ok)
        s += "battery: " + trim(t.value) + "%\n";
    std::string have;
    for (const char* tool : {"git", "make", "cmake", "gcc", "g++", "clang", "python3", "node", "npm", "cargo",
                             "go", "java", "docker", "podman", "rg", "jq", "curl", "ffmpeg", "sox", "convert",
                             "google-chrome", "chromium", "sqlite3", "gdb", "valgrind", "strace"})
        if (!whichExe(tool).empty()) have += std::string(have.empty() ? "" : " ") + tool;
    s += "tools: " + have + "\n";
    bool chrome = false;
    for (const char* name : {"google-chrome", "chromium", "chromium-browser", "google-chrome-stable"})
        chrome = chrome || !whichExe(name).empty();
    s += "capabilities: native audio/SFX + analysis; frames " + std::string(chrome ? "available" : "need Chrome/Chromium") +
         "; video " + (chrome && !whichExe("ffmpeg").empty() ? "available (Chrome + FFmpeg)" : "needs Chrome/Chromium + FFmpeg") + "\n";
    {
        std::error_code ec;
        bool voice = false;
        if (std::filesystem::is_directory(voicesDir(), ec))
            for (auto& e : std::filesystem::directory_iterator(voicesDir(), ec)) voice = voice || e.path().extension() == ".onnx";
        s += std::string("narration: ") + (voice ? "neural voice installed (kit say)" : "run `pocket kit say --setup` once for a neural voice (Piper, ~90 MB)") + "\n";
    }
    s += "scene contract: local HTML with CSS/SVG animations or window.renderFrame(timeSeconds); use kit frame before kit video\n";
    return s;
}

namespace {

std::string chromeExe() {
    for (const char* c : {"google-chrome", "chromium", "chromium-browser", "google-chrome-stable"})
        if (!whichExe(c).empty()) return c;
    return "";
}

struct ChromeScratch {
    std::string path;
    ChromeScratch() {
        const char* td = getenv("TMPDIR");
        std::string pattern = std::string(td && *td ? td : "/tmp") + "/pocket-chrome-XXXXXX";
        std::vector<char> data(pattern.begin(), pattern.end());
        data.push_back('\0');
        if (mkdtemp(data.data())) path = data.data();
    }
    ~ChromeScratch() {
        std::error_code ec;
        if (!path.empty()) std::filesystem::remove_all(path, ec);
    }
};

std::vector<std::string> chromeArgs(const std::string& exe, const std::string& profile) {
    // Inside the harness Chrome inherits Landlock+seccomp confinement.
    return {exe, "--headless=new", "--disable-gpu", "--no-sandbox", "--hide-scrollbars",
            "--no-first-run", "--disable-dev-shm-usage", "--user-data-dir=" + profile, "--virtual-time-budget=4000"};
}

bool shotSize(const std::string& text, unsigned& width, unsigned& height) {
    size_t x = text.find('x');
    if (x == std::string::npos || x == 0 || x + 1 == text.size()) return false;
    auto dimension = [](std::string_view value, unsigned& out) {
        out = 0;
        for (char c : value) {
            if (c < '0' || c > '9') return false;
            out = out * 10 + (unsigned)(c - '0');
            if (out > 8192) return false;
        }
        return out > 0;
    };
    return dimension(std::string_view(text).substr(0, x), width) &&
           dimension(std::string_view(text).substr(x + 1), height) && (uint64_t)width * height <= 32000000;
}

bool pngSize(std::string_view data, unsigned& width, unsigned& height) {
    if (data.size() < 33 || data.substr(0, 8) != std::string_view("\x89PNG\r\n\x1a\n", 8) ||
        data.substr(8, 8) != std::string_view("\0\0\0\x0dIHDR", 8)) return false;
    auto be32 = [&](size_t i) {
        uint32_t n = 0;
        for (size_t j = i; j < i + 4; ++j) n = (n << 8) | (unsigned char)data[j];
        return n;
    };
    width = be32(16), height = be32(20);
    return width > 0 && height > 0;
}

int kitWeb(const std::vector<std::string>& a) {
    if (a.empty()) return fail("usage: kit web URL [--raw]");
    int status = 0;
    auto body = fetch(a[0], 20, &status);
    if (!body.ok) return fail(body.error);
    const bool refused = status >= 400;
    bool raw = a.size() > 1 && a[1] == "--raw";
    std::string head = toLower(body.value.substr(0, 2048));
    if (raw || (head.find("<html") == std::string::npos && head.find("<!doctype") == std::string::npos)) {
        fwrite(body.value.data(), 1, std::min<size_t>(body.value.size(), 200000), stdout);
        if (body.value.size() > 200000) fprintf(stderr, "\npocket kit: that was the first 200000 of %zu bytes\n", body.value.size());
    } else {
        std::vector<std::string> links;
        std::string text = htmlToText(body.value, &links);
        if (text.size() > 120000) text = text.substr(0, 120000) + "\n[...truncated]\n";
        printf("%s\nlinks:\n", text.c_str());
        for (size_t i = 0; i < links.size() && i < 80; ++i) printf("[%zu] %s\n", i + 1, links[i].c_str());
        if (links.size() > 80) printf("[... %zu more]\n", links.size() - 80);
    }
    return refused ? fail("HTTP " + std::to_string(status) + ": this is the server's error page, not the content asked for") : 0;
}

struct Hit {
    std::string title, url, snippet;
};

// Generic result scraper: anchors carrying `anchorMark`, the next
// `snippetMark` element before the following anchor is the snippet.
std::vector<Hit> scrape(const std::string& h, const std::string& anchorMark, const std::string& snippetMark,
                        const std::string& snippetEnd, const std::string& titleMark = "") {
    std::vector<Hit> out;
    for (size_t p = 0; (p = h.find(anchorMark, p)) != std::string::npos && out.size() < 10;) {
        size_t open = h.rfind("<a", p), tagEnd = h.find('>', p), close = h.find("</a>", tagEnd);
        if (open == std::string::npos || tagEnd == std::string::npos || close == std::string::npos) break;
        Hit hit;
        hit.url = decodeEntities(htmlAttr(std::string_view(h).substr(open, tagEnd - open), "href"));
        hit.title = trim(htmlToText(h.substr(tagEnd + 1, close - tagEnd - 1)));
        if (!titleMark.empty()) {  // engines whose link also wraps the site name and breadcrumb
            size_t t = h.find(titleMark, tagEnd);
            if (t != std::string::npos && t < close) {
                size_t ts = h.find('>', t), te = h.find("</div>", ts);
                if (ts != std::string::npos && te != std::string::npos) hit.title = trim(htmlToText(h.substr(ts + 1, te - ts - 1)));
            }
        }
        size_t next = h.find(anchorMark, close), sp = h.find(snippetMark, close);
        if (sp != std::string::npos && sp < next) {
            size_t se = h.find('>', sp), sc = h.find(snippetEnd, se);
            if (se != std::string::npos && sc != std::string::npos) hit.snippet = trim(htmlToText(h.substr(se + 1, sc - se - 1)));
        }
        if (size_t u = hit.url.find("uddg="); u != std::string::npos)
            hit.url = urlDecode(hit.url.substr(u + 5, hit.url.find('&', u) - u - 5));
        if (startsWith(hit.url, "http") && hit.url.find("duckduckgo.com/y.js") == std::string::npos)
            out.push_back(std::move(hit));
        p = close;
    }
    return out;
}

int kitSearch(const std::vector<std::string>& a) {
    std::string q = join(a, " ");
    if (trim(q).empty()) return fail("usage: kit search QUERY");
    std::string enc;
    for (unsigned char c : q) {
        char b[4];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') enc += (char)c;
        else if (c == ' ') enc += '+';
        else snprintf(b, sizeof b, "%%%02X", c), enc += b;
    }
    // Keyless endpoints in order (engines that serve decoys to scripts, like
    // Bing, are deliberately absent: no results beats wrong results).
    struct Engine {
        const char *url, *anchor, *snip, *snipEnd, *title;
    } engines[] = {
        {"https://html.duckduckgo.com/html/?q=", "class=\"result__a\"", "class=\"result__snippet\"", "</a>", ""},
        {"https://lite.duckduckgo.com/lite/?q=", "class='result-link'", "class='result-snippet'", "</td>", ""},
        // Third opinion when DuckDuckGo rate-limits: hashed class names change, so anchor on the stable ones.
        {"https://search.brave.com/search?q=", " l1\"><div class=\"site-name-wrapper", "class=\"content desktop-default-regular", "</div>", "search-snippet-title"},
    };
    for (const auto& e : engines) {
        auto body = fetch(e.url + enc, 12);
        if (!body.ok) continue;
        std::vector<Hit> hits = scrape(body.value, e.anchor, e.snip, e.snipEnd, e.title);
        if (hits.empty()) continue;
        for (size_t i = 0; i < hits.size(); ++i)
            printf("%zu. %s\n   %s\n   %s\n", i + 1, hits[i].title.c_str(), hits[i].url.c_str(), hits[i].snippet.c_str());
        return 0;
    }
    return fail("no results: every keyless engine refused (rate limit); retry later or kit web a known URL");
}

int kitShot(std::vector<std::string> a, bool dom) {
    // Models write `--size 1280x800` as often as the bare form: accept both.
    if (!dom && a.size() == 4 && a[2] == "--size") { a[2] = a[3]; a.pop_back(); }
    if (a.size() < (dom ? 1u : 2u) || a.size() > (dom ? 1u : 3u))
        return fail(dom ? "usage: kit dom URL" : "usage: kit shot URL OUT.png [WxH]");
    if (a[0].empty() || a[0][0] == '-' || a[0].find_first_of("\r\n") != std::string::npos)
        return fail("invalid browser URL");
    unsigned width = 1280, height = 800;
    if (!dom && a.size() == 3 && !shotSize(a[2], width, height))
        return fail("size must be WIDTHxHEIGHT, 1..8192 per dimension and at most 32 million pixels");
    std::string exe = chromeExe();
    if (exe.empty()) return fail("no Chrome/Chromium on PATH");
    ChromeScratch scratch;
    if (scratch.path.empty()) return fail("cannot create private Chrome directory");
    auto args = chromeArgs(exe, scratch.path + "/profile");
    const std::string output = scratch.path + "/frame.png";
    if (dom) args.push_back("--dump-dom");
    else {
        args.push_back("--window-size=" + std::to_string(width) + "," + std::to_string(height));
        args.push_back("--screenshot=" + output);
    }
    args.push_back(a[0]);
    SpawnResult r = run(args, 60000, 16 << 20);
    if (!r.ok || r.exitCode != 0 || r.truncated)
        return fail("chrome failed: " + (r.truncated ? std::string("output limit exceeded") : trim((r.err + r.error).substr(0, 400))));
    if (dom) {
        const std::string text = htmlToText(r.out);
        if (trim(text).empty()) return fail("the page has no text: it is blank, or nothing answered at that address");
        printf("%s", text.c_str());
    } else {
        auto png = readFileBounded(output, 128 << 20);
        unsigned actualWidth = 0, actualHeight = 0;
        if (!png.ok || !pngSize(png.value, actualWidth, actualHeight) || actualWidth != width || actualHeight != height)
            return fail("Chrome did not produce a valid screenshot at the requested size");
        auto saved = atomicWriteFile(a[1], png.value);
        if (!saved.ok) return fail(saved.error);
        printf("screenshot: %s\n", a[1].c_str());
    }
    return 0;
}

int kitImg(const std::vector<std::string>& a) {
    if (a.empty()) return fail("usage: kit img FILE...");
    bool failed = false;
    for (const auto& path : a) {
        auto t = readFileBounded(path, 64 << 20);
        if (!t.ok) { fprintf(stderr, "%s: %s\n", path.c_str(), t.error.c_str()); failed = true; continue; }
        const auto* b = (const unsigned char*)t.value.data();
        size_t n = t.value.size();
        unsigned w = 0, h = 0;
        std::string kind;
        auto be16 = [&](size_t i) { return (unsigned)(b[i] << 8 | b[i + 1]); };
        auto le32 = [&](size_t i) { return (uint32_t)b[i] | (uint32_t)b[i + 1] << 8 | (uint32_t)b[i + 2] << 16 | (uint32_t)b[i + 3] << 24; };
        if (pngSize(t.value, w, h)) kind = "png";
        else if (n >= 13 && (!memcmp(b, "GIF87a", 6) || !memcmp(b, "GIF89a", 6)))
            kind = "gif", w = b[6] | b[7] << 8, h = b[8] | b[9] << 8;
        else if (n >= 20 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4) &&
                 le32(4) >= 12 && le32(4) <= n - 8 && le32(16) <= le32(4) - 12) {
            kind = "webp";
            if (le32(16) >= 10 && n >= 30 && !memcmp(b + 12, "VP8X", 4))
                w = 1 + (b[24] | b[25] << 8 | b[26] << 16), h = 1 + (b[27] | b[28] << 8 | b[29] << 16);
            else if (le32(16) >= 10 && n >= 30 && !memcmp(b + 12, "VP8 ", 4) && !memcmp(b + 23, "\x9d\x01\x2a", 3))
                w = (b[26] | b[27] << 8) & 0x3fff, h = (b[28] | b[29] << 8) & 0x3fff;
            else if (le32(16) >= 5 && n >= 25 && !memcmp(b + 12, "VP8L", 4) && b[20] == 0x2f)
                w = 1 + ((b[21] | b[22] << 8) & 0x3fff), h = 1 + ((b[22] >> 6 | b[23] << 2 | b[24] << 10) & 0x3fff);
        } else if (n >= 4 && b[0] == 0xff && b[1] == 0xd8) {
            kind = "jpeg";
            for (size_t i = 2; i < n;) {
                if (b[i++] != 0xff) break;
                while (i < n && b[i] == 0xff) ++i;
                if (i == n) break;
                const unsigned marker = b[i++];
                if (marker == 0xd9 || marker == 0xda || marker == 0) break;
                if (marker == 1 || (marker >= 0xd0 && marker <= 0xd7)) continue;
                if (i + 2 > n) break;
                const size_t length = be16(i);
                if (length < 2 || length > n - i) break;
                if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
                    if (length >= 8 && b[i + 7] > 0 && length >= 8 + 3u * b[i + 7])
                        h = be16(i + 3), w = be16(i + 5);
                    break;
                }
                i += length;
            }
        } else {
            size_t p = t.value.find("<svg"), end = p == std::string::npos ? p : t.value.find('>', p);
            if (p != std::string::npos && end != std::string::npos && p + 4 < n &&
                (isspace(b[p + 4]) || b[p + 4] == '>' || b[p + 4] == '/')) {
                std::string tag = t.value.substr(p, end - p);
                printf("%s: svg viewBox=\"%s\" width=%s height=%s, %zu bytes\n", path.c_str(), htmlAttr(tag, "viewbox").c_str(),
                       htmlAttr(tag, "width").c_str(), htmlAttr(tag, "height").c_str(), n);
                continue;
            }
        }
        if (kind.empty() || !w || !h) {
            fprintf(stderr, "%s: unsupported or invalid image header\n", path.c_str());
            failed = true;
        } else printf("%s: %s %ux%u, %zu bytes\n", path.c_str(), kind.c_str(), w, h, n);
    }
    return failed ? 1 : 0;
}

int kitSvg(const std::vector<std::string>& a) {
    if (a.empty()) return fail("usage: kit svg FILE.svg");
    auto t = readFileBounded(a[0], 32 << 20);
    if (!t.ok) return fail(t.error);
    const std::string& s = t.value;
    std::vector<std::string> stack, problems;
    std::map<std::string, int> ids, counts;
    for (size_t i = 0; (i = s.find('<', i)) != std::string::npos;) {
        if (!s.compare(i, 4, "<!--")) { i = s.find("-->", i); if (i == std::string::npos) break; continue; }
        if (!s.compare(i, 9, "<![CDATA[")) { i = s.find("]]>", i); if (i == std::string::npos) break; continue; }
        size_t e = s.find('>', i);
        if (e == std::string::npos) { problems.push_back("unterminated tag"); break; }
        std::string tag = s.substr(i + 1, e - i - 1);
        i = e;
        if (tag.empty() || tag[0] == '?' || tag[0] == '!') continue;
        bool close = tag[0] == '/', self = tag.back() == '/';
        std::string name;
        for (size_t k = close; k < tag.size() && !isspace((unsigned char)tag[k]) && tag[k] != '/'; ++k) name += tag[k];
        if (close) {
            if (stack.empty() || stack.back() != name) problems.push_back("mismatched </" + name + ">");
            else stack.pop_back();
            continue;
        }
        ++counts[name];
        std::string id = htmlAttr(tag, "id");
        if (!id.empty() && ++ids[id] == 2) problems.push_back("duplicate id \"" + id + "\"");
        if (name == "svg" && stack.empty() && htmlAttr(tag, "viewbox").empty()) problems.push_back("root <svg> lacks viewBox (won't scale)");
        if (!self) stack.push_back(name);
    }
    for (const auto& n : stack) problems.push_back("unclosed <" + n + ">");
    long anim = counts["animate"] + counts["animateTransform"] + counts["animateMotion"] + counts["set"];
    size_t kf = 0;
    for (size_t p = 0; (p = s.find("@keyframes", p)) != std::string::npos; ++p) ++kf;
    printf("%s: %zu bytes, %ld elements, %ld SMIL animations, %zu CSS keyframes, %zu ids\n", a[0].c_str(),
           s.size(), [&] { long n = 0; for (auto& [k, v] : counts) n += v; return n; }(), anim, kf, ids.size());
    for (const auto& p : problems) printf("  problem: %s\n", p.c_str());
    return problems.empty() ? 0 : 1;
}

int kitSpring(const std::vector<std::string>& a) {
    double values[] = {170, 26, 1};
    if (a.size() > 3) return fail("usage: kit spring [stiffness=170] [damping=26] [mass=1]");
    for (size_t i = 0; i < a.size(); ++i) {
        char* end = nullptr;
        errno = 0;
        values[i] = strtod(a[i].c_str(), &end);
        if (end == a[i].c_str() || *end || errno == ERANGE || !std::isfinite(values[i]) || values[i] <= 0)
            return fail("spring parameters must be finite positive numbers; damping=0 never settles");
    }
    const double k = values[0], c = values[1], m = values[2];
    double ms = 0;
    std::string e = springEasing(k, c, m, &ms);
    if (e.empty()) return fail("spring cannot be represented by a settled easing within 60 seconds and 2048 samples");
    double zeta = (c / m) / 2 / (std::sqrt(k) / std::sqrt(m));
    printf("spring k=%g c=%g m=%g · damping ratio %.4g (%s) · settles in %.6g ms\n", k, c, m, zeta,
           std::fabs(zeta - 1) < 1e-8 ? "critical" : zeta < 1 ? "bouncy" : "overdamped", ms);
    printf("css: transition: transform %.6gms %s;\n", ms, e.c_str());
    printf("presets: gentle 120 14 · wobbly 180 12 · stiff 210 20 · slow 280 60 · snappy 400 30\n");
    return 0;
}

int kitSlop(const std::vector<std::string>& a) {
    int found = 0;
    bool failed = false;
    for (const auto& p : a) {
        auto t = readFileBounded(p, 16 << 20);
        if (!t.ok) { fprintf(stderr, "%s: %s\n", p.c_str(), t.error.c_str()); failed = true; continue; }
        for (const auto& f : slopScan(p, t.value)) printf("%s: %s\n", p.c_str(), f.c_str()), ++found;
    }
    if (a.empty()) return fail("usage: kit slop FILE...");
    if (!found && !failed) printf("clean: no placeholders, stubs, conflict markers or AI-tell phrasing\n");
    return found || failed ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Code index: BM25 over 40-line chunks + a symbol table from declaration
// patterns. Replaces vector DBs, embeddings and LSP servers for "where is X
// / what implements Y" with a few milliseconds of native scanning.
// ---------------------------------------------------------------------------
struct CodeFile {
    std::string path, text;
};

bool skipCodePath(const std::string& path) {
    for (const auto& component : std::filesystem::path(path)) {
        std::string name = toLower(component.string());
        if (name.empty() || name == ".." || name[0] == '.' || name == "node_modules" || name == "build" ||
            name == "dist" || name == "vendor" || name == "target" || name == "__pycache__" ||
            name == "credentials" || name == "id_rsa" || name == "id_ed25519") return true;
    }
    std::string ext = toLower(std::filesystem::path(path).extension().string());
    for (const char* skip : {".o", ".d", ".a", ".so", ".pyc", ".png", ".jpg", ".gif", ".webp", ".mp4", ".wav", ".pdf", ".zip", ".gz", ".gguf", ".pem", ".key", ".p12", ".pfx"})
        if (ext == skip) return true;
    return false;
}

std::string codePathLabel(const std::string& path) {
    for (unsigned char c : path) if (c < 32 || c == 127) return json::stringify(path);
    return path;
}

std::vector<CodeFile> codeFiles(const std::string& root) {
    std::vector<CodeFile> out;
    auto auth = authorityInit(root, {}, {}, false);
    if (!auth.ok) { fprintf(stderr, "code scan unavailable: %s\n", sanitizeTerminal(auth.error).c_str()); return out; }
    struct Close { Authority& auth; ~Close() { authorityClose(auth); } } close{auth.value};
    SpawnResult g = run({"git", "-C", auth.value.workspace, "ls-files", "-coz", "--exclude-standard", "--", "."}, 2000, 2 << 20);
    std::set<std::string> paths;
    size_t unsearched = 0;  // project files in folders that usually hold generated code
    bool partial = g.truncated;
    if (g.ok && g.exitCode == 0) {
        for (size_t p = 0; p < g.out.size();) {
            size_t end = g.out.find('\0', p);
            if (end == std::string::npos) { partial = true; break; }
            std::string path = g.out.substr(p, end - p);
            if (!path.empty() && !skipCodePath(path)) paths.insert(std::move(path));
            else
                for (const char* folder : {"/build/", "/dist/", "/vendor/", "/target/"})
                    if (("/" + path).find(folder) != std::string::npos) { ++unsearched; break; }
            p = end + 1;
            if (paths.size() >= 20000) { partial = true; break; }
        }
    } else {
        std::error_code error;
        std::filesystem::recursive_directory_iterator it(auth.value.workspace, error), end;
        size_t visited = 0;
        while (!error && it != end && visited++ < 20000) {
            std::string path = it->path().lexically_relative(auth.value.workspace).generic_string();
            auto status = it->symlink_status(error);
            if (error) break;
            if (skipCodePath(path) || std::filesystem::is_symlink(status)) it.disable_recursion_pending();
            else if (std::filesystem::is_regular_file(status)) paths.insert(std::move(path));
            it.increment(error);
        }
        partial = error || it != end;
    }
    size_t total = 0, attempted = 0, skipped = 0;
    for (const auto& p : paths) {
        if (attempted >= 4096 || total >= (32u << 20)) { partial = true; break; }
        ++attempted;
        struct stat status{};
        if (lstat((auth.value.workspace + "/" + p).c_str(), &status) != 0 || !S_ISREG(status.st_mode)) { ++skipped; continue; }
        size_t limit = std::min<size_t>(1u << 20, (32u << 20) - total);
        if (status.st_size < 0 || (uintmax_t)status.st_size > limit) { partial = true; ++skipped; continue; }
        auto t = boxRead(auth.value, p, limit, true);
        // An unsuccessful bounded read can still consume its whole allowance.
        total += t.ok ? t.value.size() : limit;
        if (!t.ok) { partial = true; ++skipped; continue; }
        if (t.value.find('\0') != std::string::npos || containsCredentials(t.value)) { ++skipped; continue; }
        out.push_back({p, std::move(t.value)});
    }
    if (partial || skipped)
        fprintf(stderr, "code coverage: %zu text files; %zu nonregular, unreadable, binary or credential files skipped%s\n",
                out.size(), skipped, partial ? "; scan incomplete (bounds or access)" : "");
    if (unsearched) fprintf(stderr, "not searched: %zu project files in build/, dist/, vendor/ or target/ folders\n", unsearched);
    return out;
}

// How the files of a language declare things. Text and data declare nothing.
struct Syntax {
    bool code = true;     // with keywords: "def f", "class C"
    bool braces = false;  // and in the C manner: "int f(int x) {"
    bool c = false, go = false;
};

Syntax syntaxOf(const CodeFile& f) {
    static const std::set<std::string> prose = {"", ".md", ".markdown", ".mdx", ".rst", ".txt", ".adoc", ".tex", ".org", ".json", ".jsonl", ".yaml", ".yml",
        ".toml", ".ini", ".cfg", ".conf", ".csv", ".tsv", ".lock", ".xml", ".svg", ".css", ".scss", ".less", ".log", ".patch", ".diff", ".po"};
    static const std::set<std::string> c = {".c", ".h", ".cc", ".cpp", ".cxx", ".hpp", ".hh", ".hxx", ".ipp", ".inl", ".ino", ".m", ".mm", ".cu"};
    static const std::set<std::string> braces = {".java", ".cs", ".js", ".jsx", ".mjs", ".cjs", ".ts", ".tsx", ".mts", ".cts", ".dart", ".groovy", ".glsl",
        ".sh", ".bash", ".zsh"};
    const std::string ext = toLower(std::filesystem::path(f.path).extension().string());
    const bool script = startsWith(f.text, "#!");
    return {script || !prose.count(ext), script || c.count(ext) || braces.count(ext), c.count(ext) > 0, ext == ".go"};
}

bool nameChar(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$'; }

std::string nameAt(std::string_view s, const char* also = "") {  // a single ':' ends it, "::" does not
    size_t n = 0;
    while (n < s.size() && (nameChar(s[n]) || strchr(also, s[n]) || s.compare(n, 2, "::") == 0)) n += s[n] == ':' ? 2 : 1;
    return std::string(s.substr(0, n));
}

std::string nameBefore(std::string_view s) {
    size_t n = s.size();
    while (n > 0 && (nameChar(s[n - 1]) || s[n - 1] == ':' || s[n - 1] == '~')) --n;
    return std::string(s.substr(n));
}

// Declared name on a line, or "" (functions, classes, types, consts...).
std::string declName(const std::string& line, const Syntax& syntax) {
    std::string t = trim(line);
    if (!syntax.code || t.empty() || startsWith(t, "//") || startsWith(t, "* ") || startsWith(t, "/*")) return "";
    const bool column0 = !isspace((unsigned char)line[0]);
    for (const char* note : {" // ", "} # "})
        if (size_t at = t.find(note); at != std::string::npos && std::count(t.begin(), t.begin() + (long)at, '"') % 2 == 0) t = trim(t.substr(0, at + 1));
    if (t[0] == '#') t = "#" + trim(t.substr(1));
    if (t[0] == '}')  // typedef struct { ... } Name;
        return syntax.c && column0 && t.back() == ';' && nameAt(trim(t.substr(1))) + ";" == trim(t.substr(1)) ? nameAt(trim(t.substr(1))) : "";
    auto drop = [&](const char* word) {
        if (!startsWith(t, word)) return false;
        t = trim(t.substr(strlen(word)));
        return true;
    };
    // A modifier proves that a declaration follows. After some of them it may
    // be a variable without any keyword: "static int hits = 0".
    bool modified = false, variable = false, type = false;
    for (bool more = true; more; modified |= more) {
        more = false;
        for (const char* word : {"export ", "declare ", "pub ", "public ", "private ", "protected ", "internal ", "async ", "default ", "abstract ", "inline ",
                                 "virtual ", "extern ", "readonly ", "partial ", "sealed ", "unsafe ", "override ", "data ", "open ", "suspend "})
            more |= drop(word);
        for (const char* word : {"static ", "final ", "constexpr ", "constinit "}) if (drop(word)) more = variable = true;
        if (drop("typedef ")) more = variable = type = true;
        if (modified && drop("new ")) more = true;  // C#: "public new int Size()"
        const char close = startsWith(t, "pub(") ? ')' : startsWith(t, "template") ? '>' : startsWith(t, "[[") ? ']' : 0;
        if (size_t end = close ? t.find(std::string(1, close) + " ") : std::string::npos; end != std::string::npos) t = trim(t.substr(end + 1)), more = true;
    }
    if (size_t pointer = t.find("(*"); type && pointer != std::string::npos) return nameAt(t.substr(pointer + 2));  // typedef void (*Callback)(int)
    if (startsWith(t, "impl<") && t.find("> ") != std::string::npos) t = "impl " + trim(t.substr(t.find("> ") + 1));
    for (const char* word : {"class ", "struct ", "enum ", "union ", "interface ", "trait ", "record ", "protocol ", "object "}) {
        if ((!strcmp(word, "object ") && syntax.braces) || !drop(word)) continue;
        if (!strcmp(word, "enum ")) drop("class ") || drop("struct ");
        static const std::set<std::string> clauses = {"", "final", "extends", "implements", "where", "with", "permits", "for", "sealed"};
        const std::string name = nameAt(t), after = trim(t.substr(name.size())), next = nameAt(after);
        if (after == ";" && syntax.braces && !type) return "";  // announced, not defined
        if (clauses.count(next) && !startsWith(after, "*") && !startsWith(after, "&")) return name;
        // "class EXPORTED Name {" defines Name; "struct stat st;" merely uses a type.
        if (after.find_first_of("=;(*&") == std::string::npos && after.back() == '{') return next;
        break;
    }
    for (const char* word : {"def ", "defp ", "defmodule ", "fn ", "func ", "fun ", "function ", "function* ", "sub ", "proc ", "type ", "typealias ", "impl ", "mod ",
                             "module ", "namespace ", "macro_rules! ", "#define ", "using "}) {
        if (!drop(word)) continue;
        if (startsWith(t, "(")) {  // Go method receiver: func (r *T) Name(
            size_t end = t.find(')');
            t = end == std::string::npos ? "" : trim(t.substr(end + 1));
        }
        const std::string kind = trim(word);
        if (size_t f = t.find(" for "); kind == "impl" && f != std::string::npos) t = trim(t.substr(f + 5));
        const std::string name = nameAt(t, kind == "namespace" || kind == "module" || kind == "defmodule" ? ".\\" : "");
        const std::string after = trim(t.substr(name.size()));
        if (kind == "using" && !startsWith(after, "=")) return "";
        if (kind == "type" && !syntax.go && !after.empty() && !strchr("=<:", after[0])) return "";
        if ((kind == "function" || kind == "namespace" || kind == "module" || kind == "fn") && nameAt(after) != "" && nameAt(after) != "where") return "";  // prose
        return kind == "function" && name == "use" ? "" : name;  // PHP: function ($x) use ($y) {
    }
    for (const char* word : {"const ", "let ", "var ", "val "})
        if (drop(word)) {
            if (drop("mut ") || drop("fn ") || drop("unsafe fn ") || syntax.go || strcmp(word, "const ")) return nameAt(t);
            variable = modified = true;
            break;
        }
    if (syntax.braces && !syntax.c && !variable) {
        // `app.use = function (fn) {`, `render: function () {`, `on.done = (e) => {`
        for (const char* sign : {" = function", " = async function", ": function", ": async function", " = (", " = async ("})
            if (size_t at = t.find(sign); at != std::string::npos && (sign[strlen(sign) - 1] != '(' || t.find("=>", at) != std::string::npos))
                return nameBefore(std::string_view(t).substr(0, at));
        for (const char* sign : {"(function ", " function "})  // route.all(function check (req) {
            if (size_t at = t.find(sign); at != std::string::npos)
                if (std::string name = nameAt(std::string_view(t).substr(at + 10)); !name.empty() && trim(t.substr(at + 10 + name.size()))[0] == '(') return name;
    }
    for (size_t at; (at = t.find("[]")) != std::string::npos;) t.erase(at, 2);  // int[] sizes, char* names[]
    const size_t open = t.find('('), value = t.find_first_of("=;{[");
    if (std::count(t.begin(), t.end(), ')') > std::count(t.begin(), t.end(), '(')) return "";  // the end of a parameter list
    if (variable && value < open) {  // "NAME", "NAME: TYPE" or "TYPE NAME"
        const std::string left = trim(t.substr(0, value));
        const size_t space = left.find_last_of(" *&"), colon = left.find(':');
        const bool nameFirst = space == std::string::npos || (colon != std::string::npos && left.compare(colon, 2, "::") != 0);
        const std::string name = nameAt(nameFirst ? left : left.substr(space + 1));
        return name == "struct" || name == "union" || name == "enum" || name == "class" ? "" : name;
    }
    if (!syntax.braces || open == std::string::npos || t.find('=') < open) return "";
    // `type name(args) {`, `Class::name(args)`, `name() {`: a body follows, or
    // there is a type in front, which no call has.
    size_t end = open;
    while (end > 0 && t[end - 1] == ' ') --end;
    if (end > 0 && t[end - 1] == '>')  // name<T>(
        for (int depth = 0; end > 0 && (depth += t[end - 1] == '>' ? 1 : t[end - 1] == '<' ? -1 : 0, --end, depth > 0);) {}
    const std::string name = nameBefore(std::string_view(t).substr(0, end)), before = trim(t.substr(0, end - name.size()));
    static const std::set<std::string> control = {"", "$", ":", "operator", "if", "for", "while", "switch", "catch", "return", "foreach", "synchronized", "using", "lock",
        "with", "when", "constexpr", "await", "function", "sizeof", "elseif", "do", "else", "fixed", "assert", "typeof", "in", "of", "new", "throw", "yield"};
    static const std::set<std::string> expression = {"return", "raise", "throw", "await", "yield", "assert", "new", "del", "delete", "else", "case", "and", "or",
        "not", "typeof", "in", "is", "goto", "echo", "print", "co_await", "co_return", "co_yield"};
    if (control.count(name) || isdigit((unsigned char)name[0])) return "";
    if (!before.empty() && (expression.count(nameAt(before)) || !(nameChar(before[0]) || strchr("<@", before[0])) || strchr(",:<.@", before.back()) ||
                            before.find_first_of("=|+!\"'(){};%/\\^-") != std::string::npos || before.find(" ?") != std::string::npos ||
                            before.find("&&") != std::string::npos || before.find("<<") != std::string::npos))
        return "";
    const bool macro = syntax.c && before.empty() && std::none_of(name.begin(), name.end(), [](char c) { return islower((unsigned char)c); });
    // At the margin of a C file the type may be on the line above.
    const bool typed = !before.empty() || modified, bare = column0 && !macro && (syntax.c || name.find("::") != std::string::npos);
    const char last = t.back();
    if (endsWith(t, ") (")) return name;                                                                        // shell: a subshell for a body
    if (last == ',' || last == '(') return bare || modified || (typed && (column0 || last == '(')) ? name : "";  // more parameters below
    const size_t body = t.find('{', open);
    size_t close = open;
    for (int depth = 0; close < t.size() && ((depth += t[close] == '(' ? 1 : t[close] == ')' ? -1 : 0) > 0); ++close) {}
    const std::string after = close < t.size() ? trim(t.substr(close + 1)) : ",";
    if (startsWith(after, "=>")) return typed ? name : "";  // C#, Dart: int Size() => count;
    if (t.find(';') < body || std::count(t.begin(), t.end(), '(') != std::count(t.begin(), t.end(), ')') || (!after.empty() && strchr(".,?=[+|<>~!", after[0]))) return "";
    if (body != std::string::npos) {
        if (macro) return nameBefore(trim(t.substr(open + 1, close - open - 1)));  // TEST(Suite, Name) {
        return last == '{' || last == '}' ? name : "";
    }
    return (typed || bare) && (last == ')' || endsWith(t, " const") || endsWith(t, " noexcept") || endsWith(t, " override")) ? name : "";
}

int kitFind(const std::vector<std::string>& a) {
    std::string query = join(a, " ");
    if (query.size() > 4000 || words(query).empty()) return fail("usage: kit find QUERY (1..4000 bytes of searchable terms)");
    auto files = codeFiles(".");
    std::vector<std::string> docs;
    std::vector<std::vector<std::string>> fileLines;
    std::vector<std::pair<size_t, int>> where;  // file index, first line
    for (size_t f = 0; f < files.size(); ++f) {
        if (docs.size() >= 40000) break;
        fileLines.push_back(splitLines(files[f].text));
        const auto& lines = fileLines.back();
        for (size_t i = 0; i < lines.size(); i += 30) {
            if (docs.size() >= 40000) { fprintf(stderr, "code search incomplete: 40000 chunk limit\n"); break; }
            std::string chunk = files[f].path + " " + files[f].path + "\n";
            for (size_t k = i; k < std::min(lines.size(), i + 40); ++k) chunk += lines[k] + "\n";
            docs.push_back(std::move(chunk));
            where.push_back({f, (int)i + 1});
        }
    }
    std::vector<double> sc = bm25(docs, query);
    std::vector<size_t> order;
    for (size_t i = 0; i < sc.size(); ++i)
        if (sc[i] > 0) order.push_back(i);
    std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) { return sc[x] > sc[y]; });
    std::set<std::string> shown;
    std::vector<std::string> q = words(query);
    for (size_t r = 0; r < order.size() && shown.size() < 12; ++r) {
        auto [f, line] = where[order[r]];
        const auto& lines = fileLines[f];
        // Show the best-matching line of the chunk as the preview.
        int best = line;
        size_t bestHits = 0;
        for (int k = line; k < line + 40 && k <= (int)lines.size(); ++k) {
            std::string l = toLower(lines[(size_t)k - 1]);
            size_t hits = 0;
            for (const auto& w : q) hits += l.find(w) != std::string::npos;
            if (hits > bestHits) bestHits = hits, best = k;
        }
        if (!shown.insert(files[f].path + ":" + std::to_string(best)).second) continue;
        printf("%s:%d  (%.1f)  %s\n", codePathLabel(files[f].path).c_str(), best, sc[order[r]],
               sanitizeTerminal(trim(lines[(size_t)best - 1]).substr(0, 140)).c_str());
    }
    if (order.empty()) printf("no matches in %zu files\n", files.size());
    return 0;
}

int kitSym(const std::vector<std::string>& a, bool refs) {
    if (a.size() > 1 || (refs && a.empty())) return fail(refs ? "usage: kit refs NAME" : "usage: kit sym [NAME]  (definitions; no NAME = outline)");
    std::string want = a.empty() ? "." : a[0];
    if (want.empty() || want.size() > 256) return fail("symbol must contain 1..256 bytes");
    auto files = codeFiles(".");
    int n = 0;
    for (const auto& f : files) {
        int ln = 0;
        const Syntax syntax = syntaxOf(f);
        bool group = false;  // inside Go's "const ( ... )": one name per line
        for (const auto& line : splitLines(f.text)) {
            ++ln;
            if (n >= 200) break;
            if (refs) {
                for (size_t p = 0; (p = line.find(want, p)) != std::string::npos; p += want.size()) {
                    bool l = p == 0 || !(isalnum((unsigned char)line[p - 1]) || line[p - 1] == '_');
                    size_t e = p + want.size();
                    bool r = e >= line.size() || !(isalnum((unsigned char)line[e]) || line[e] == '_');
                    if (l && r) {
                        printf("%s:%d: %s\n", codePathLabel(f.path).c_str(), ln, sanitizeTerminal(trim(line).substr(0, 160)).c_str()), ++n;
                        break;
                    }
                }
                continue;
            }
            if (syntax.go && line[0] != '\t') group = line == "const (" || line == "var (" || line == "type (";
            std::string d = group && line[0] == '\t' ? nameAt(std::string_view(line).substr(1)) : declName(line, syntax);
            if (d.empty()) continue;
            std::string base = d.substr(d.find_last_of(":.\\") + 1);
            if (want == "." || base == want || d == want || fuzzyScore(want, base) >= 0.95)
                printf("%s:%d: %s\n", codePathLabel(f.path).c_str(), ln, sanitizeTerminal(trim(line).substr(0, 160)).c_str()), ++n;
        }
        if (n >= 200) { printf("result limit: at most 200 matches shown\n"); break; }
    }
    if (!n) printf("no %s for %s in %zu files\n", refs ? "references" : "definitions", sanitizeTerminal(want).c_str(), files.size());
    return 0;
}

}  // namespace

int kitMain(int argc, char** argv) {
    std::string sub = argc > 1 ? argv[1] : "";
    std::vector<std::string> a(argv + std::min(argc, 2), argv + argc);
    static const char* kHelp =
        "pocket kit — native superpowers (run via bash)\n"
        "  web URL [--raw]        fetch a page as readable text + numbered links\n"
        "  search QUERY           web search (title, url, snippet)\n"
        "  dom URL                JS-rendered page text via headless Chrome\n"
        "  shot URL OUT.png [WxH] screenshot via headless Chrome (visual QA)\n"
        "  frame HTML OUT.png     deterministic scene frame (--time, --size; --times a,b,c = one contact sheet)\n"
        "  video HTML OUT.mp4     render a scene (--duration, --fps, --size, --audio, --start, --timeout)\n"
        "  vcheck FILE.mp4        finished-video QA: streams, duration, black/frozen/silent spans, clipping\n"
        "  vsheet FILE.mp4 OUT.png contact sheet of the whole video in one image (timestamped)\n"
        "  say OUT.wav \"text\"     neural narration (Piper) + timing json, srt, captions.html, cues.css; --setup once\n"
        "  asset search|get|font|inspect   open-licensed images/audio/3D/HDRI/fonts + three.js, with ATTRIBUTION.txt\n"
        "  theme \"topic\"          palette + font pair derived from the subject (avoids the default looks)\n"
        "  sfx OUT.wav PRESET     native click/chime/laser/whoosh/impact/tone/noise\n"
        "  music OUT.wav          generative stereo score: --style ambient/lofi/corporate/cinematic/tech/upbeat --duration --key --seed\n"
        "  mix OUT.wav            cue-sheet mixer: --voice --music (auto-ducked) --at SEC:FILE, loudness-normalised + limited\n"
        "  img FILE...            image type + dimensions (png/jpeg/gif/webp/svg)\n"
        "  svg FILE               SVG structure: viewBox, ids, animation count (kit lint covers the rest)\n"
        "  spring [k] [c] [m]     physical spring -> CSS linear() easing + duration\n"
        "  wav OUT \"C4:.25 R:.25\"  music to WAV: chords C4+E4, tracks a|b, drums K/S/H, saw> prefix\n"
        "  audio FILE.wav         loudness, peak, clipping, pitch, silence\n"
        "  lint [PATH...]         security, perf, DRY, backend/coding patterns, UI slop + a11y, SVG hygiene, stubs (runs automatically on every write)\n"
        "  quality FILE           native checks + targeted Jev review (--semantic, --intent TEXT); advisory findings\n"
        "  find QUERY             ranked code search (BM25 over chunks; no index to maintain)\n"
        "  sym [NAME|.]           definitions of NAME (no NAME = outline of declarations)\n"
        "  refs NAME              whole-word references to NAME\n"
        "  memory QUERY           relevant project notes from .pocket/memory.md and .pocket/notes/*.md\n"
        "  ports [PORT]           listening TCP sockets with owning pid + command\n"
        "  wait PORT|URL [SEC]    block until a server accepts (instead of sleep)\n"
        "  net URL                HTTP timing (dns/connect/tls/ttfb), redirects, headers\n"
        "  reach HOST:PORT [SEC]   bounded DNS/NSS and TCP reachability evidence; bracket IPv6\n"
        "  sys [PID]              Linux pressure, memory/disk or sanitized process diagnostics\n"
        "  seo FILE|URL           on-page SEO: title, meta, canonical, headings, alt, OG, JSON-LD\n"
        "  csv FILE               dataset profile: types, missing, stats, class balance\n"
        "  bench [-n N] 'CMD'      timing: min/median/p95 wall, CPU, peak RSS\n"
        "  probe [DIR]            host: OS, CPU, memory, disk, GPU, toolchain\n";
    // `kit SUB --help`, and a bare `kit SUB` whose first argument is required, are questions,
    // not failures: print that line, exit 0 (agents probe usage this way).
    for (const auto& line : splitLines(kHelp))
        if (startsWith(line, "  " + sub + " ")) {
            std::string rest = trim(line.substr(3 + sub.size()));
            if ((!a.empty() && (a[0] == "--help" || a[0] == "-h")) || (a.empty() && !rest.empty() && rest[0] != '[')) {
                printf("usage: pocket kit %s\n", trim(line).c_str());
                return 0;
            }
        }
    if (sub == "--help" || sub == "-h") sub = "help";
    if (sub == "web") return kitWeb(a);
    if (sub == "search") return kitSearch(a);
    if (sub == "shot") return kitShot(a, false);
    if (sub == "dom") return kitShot(a, true);
    if (sub == "probe") { printf("%s", hostProbe(a.empty() ? "." : a[0]).c_str()); return 0; }
    if (sub == "img") return kitImg(a);
    if (sub == "video") return kitVideo(a);
    if (sub == "frame") return kitFrame(a);
    if (sub == "vcheck") return kitVcheck(a);
    if (sub == "sfx") return kitSfx(a);
    if (sub == "music") return kitMusic(a);
    if (sub == "mix") return kitMix(a);
    if (sub == "say") return kitSay(a);
    if (sub == "asset") return kitAsset(a);
    if (sub == "theme") return kitTheme(a);
    if (sub == "vsheet") return kitVsheet(a);
    if (sub == "wav") return kitWav(a);
    if (sub == "audio") return kitAudio(a);
    if (sub == "svg") return kitSvg(a);
    if (sub == "spring") return kitSpring(a);
    if (sub == "slop") return kitSlop(a);
    if (sub == "lint") return kitLint(a);
    if (sub == "quality") return kitQuality(a);
    if (sub == "find") return kitFind(a);
    if (sub == "sym") return kitSym(a, false);
    if (sub == "refs") return kitSym(a, true);
    if (sub == "memory") {
        std::string query = join(a, " ");
        if (words(query).empty() || query.size() > 4000) return fail("usage: kit memory QUERY (at most 4000 bytes)");
        auto memory = projectMemory(".", query, 6000, 1);
        if (!memory.ok) return fail(memory.error);
        printf("%s", memory.value.empty() ? "no matching project notes\n" : sanitizeTerminal(memory.value).c_str());
        return 0;
    }
    if (sub == "ports") return kitPorts(a);
    if (sub == "wait") return kitWait(a);
    if (sub == "net") return kitNet(a);
    if (sub == "reach") return kitReach(a);
    if (sub == "sys") return kitSys(a);
    if (sub == "seo") return kitSeo(a);
    if (sub == "csv") return kitCsv(a);
    if (sub == "bench") return kitBench(a);
    printf("%s", kHelp);
    return sub.empty() || sub == "help" ? 0 : 2;
}

}  // namespace pocket
