// PocketHarness - JSON parser/serializer implementation.
#include "json.h"

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace pocket {
namespace json {

namespace {
const Value kNull;
}

bool Value::asBool(bool def) const {
    if (isBool()) return std::get<bool>(data);
    return def;
}

double Value::asNum(double def) const {
    if (const long* whole = std::get_if<long>(&data)) return (double)*whole;
    if (isNum()) return std::get<double>(data);
    return def;
}

long Value::asInt(long def) const {
    if (const long* whole = std::get_if<long>(&data)) return *whole;
    if (isNum()) {
        double n = std::get<double>(data);
        if (std::isfinite(n) && n >= (double)std::numeric_limits<long>::min() &&
            n < (double)std::numeric_limits<long>::max()) return (long)n;
    }
    return def;
}

const std::string& Value::asStr() const {
    static const std::string kEmpty;
    if (isStr()) return std::get<std::string>(data);
    return kEmpty;
}

const Array& Value::asArr() const {
    static const Array kEmpty;
    if (isArr()) return std::get<Array>(data);
    return kEmpty;
}

const Object& Value::asObj() const {
    static const Object kEmpty;
    if (isObj()) return std::get<Object>(data);
    return kEmpty;
}

Array& Value::asArr() { return std::get<Array>(data); }
Object& Value::asObj() { return std::get<Object>(data); }

const Value& Value::at(std::string_view key) const {
    if (!isObj()) return kNull;
    auto it = std::get<Object>(data).find(key);
    if (it == std::get<Object>(data).end()) return kNull;
    return it->second;
}

const Value& Value::at(size_t idx) const {
    if (!isArr()) return kNull;
    const Array& a = std::get<Array>(data);
    if (idx >= a.size()) return kNull;
    return a[idx];
}

bool Value::has(std::string_view key) const {
    if (!isObj()) return false;
    return std::get<Object>(data).find(key) != std::get<Object>(data).end();
}

size_t Value::size() const {
    if (isArr()) return std::get<Array>(data).size();
    if (isObj()) return std::get<Object>(data).size();
    if (isStr()) return std::get<std::string>(data).size();
    return 0;
}

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------
struct Parser {
    std::string_view s;
    size_t pos = 0;
    std::string error;
    int depth = 0;
    bool replaceSurrogates = false;  // parseWire: unpaired surrogate -> U+FFFD

    bool eof() const { return pos >= s.size(); }
    char peek() const { return eof() ? '\0' : s[pos]; }

    void skipWs() {
        while (!eof()) {
            char c = s[pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos;
            else break;
        }
    }

    bool expect(char c, const char* what) {
        if (peek() != c) {
            error = std::string("expected ") + what + " at offset " + std::to_string(pos);
            return false;
        }
        ++pos;
        return true;
    }

    bool consumeLit(const char* lit) {
        size_t i = 0;
        while (lit[i] && pos + i < s.size() && s[pos + i] == lit[i]) ++i;
        if (lit[i] != '\0') return false;
        pos += i;
        return true;
    }

    static void appendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out.push_back((char)cp);
        } else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }

    bool hex4(unsigned& cp) {
        if (pos + 4 > s.size()) {
            error = "bad \\u escape at offset " + std::to_string(pos);
            return false;
        }
        cp = 0;
        for (int k = 0; k < 4; ++k) {
            char h = s[pos++];
            cp <<= 4;
            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
            else {
                error = "bad \\u escape at offset " + std::to_string(pos);
                return false;
            }
        }
        return true;
    }

    // The four hex digits of an escape, plus the second half of a surrogate pair.
    bool unicodeEscape(std::string& out) {
        unsigned cp = 0;
        if (!hex4(cp)) return false;
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            size_t after = pos;
            unsigned lo = 0;
            if (pos + 2 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                pos += 2;
                if (!hex4(lo)) return false;
            }
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else {
                pos = after;  // whatever follows is decoded on its own
                if (!replaceSurrogates) {
                    error = "lone high surrogate at offset " + std::to_string(pos);
                    return false;
                }
                cp = 0xFFFD;
            }
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            if (!replaceSurrogates) {
                error = "lone low surrogate at offset " + std::to_string(pos);
                return false;
            }
            cp = 0xFFFD;
        }
        appendUtf8(out, cp);
        return true;
    }

    bool parseString(std::string& out) {
        if (!expect('"', "'\"'")) return false;
        out.clear();
        while (!eof()) {
            // Copy whole runs: file contents and base64 images dominate here.
            size_t run = pos;
            while (pos < s.size() && s[pos] != '"' && s[pos] != '\\' && (unsigned char)s[pos] >= 0x20) ++pos;
            out.append(s, run, pos - run);
            if (eof()) break;
            char c = s[pos++];
            if (c == '"') return true;
            if (c != '\\') {
                error = "unescaped control char at offset " + std::to_string(pos);
                return false;
            }
            if (eof()) break;
            char e = s[pos++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (!unicodeEscape(out)) return false;
                    break;
                default:
                    error = std::string("bad escape \\") + e + " at offset " + std::to_string(pos);
                    return false;
            }
        }
        error = "unterminated string";
        return false;
    }

    bool parseNumber(Value& out) {
        size_t start = pos;
        bool whole = true;
        if (peek() == '-') ++pos;
        if (peek() == '0') {
            ++pos;
        } else if (peek() >= '1' && peek() <= '9') {
            while (peek() >= '0' && peek() <= '9') ++pos;
        } else {
            error = "bad number at offset " + std::to_string(pos);
            return false;
        }
        if (peek() == '.') {
            whole = false;
            ++pos;
            if (!(peek() >= '0' && peek() <= '9')) {
                error = "bad number at offset " + std::to_string(pos);
                return false;
            }
            while (peek() >= '0' && peek() <= '9') ++pos;
        }
        if (peek() == 'e' || peek() == 'E') {
            whole = false;
            ++pos;
            if (peek() == '+' || peek() == '-') ++pos;
            if (!(peek() >= '0' && peek() <= '9')) {
                error = "bad number at offset " + std::to_string(pos);
                return false;
            }
            while (peek() >= '0' && peek() <= '9') ++pos;
        }
        if (long n = 0; whole && std::from_chars(s.data() + start, s.data() + pos, n).ec == std::errc()) {
            out = Value(n);
            return true;
        }
        const double d = strtod(std::string(s.substr(start, pos - start)).c_str(), nullptr);
        if (!std::isfinite(d)) {
            error = "bad number at offset " + std::to_string(start);
            return false;
        }
        out = Value(d);
        return true;
    }

    bool parseValue(Value& out) {
        if (++depth > 200) {
            error = "nesting too deep";
            return false;
        }
        skipWs();
        bool r = true;
        char c = peek();
        if (c == '{') {
            ++pos;
            Object o;
            skipWs();
            if (peek() == '}') {
                ++pos;
                out = Value(std::move(o));
            } else {
                for (;;) {
                    skipWs();
                    std::string key;
                    if (!parseString(key)) {
                        r = false;
                        break;
                    }
                    skipWs();
                    if (!expect(':', "':'")) {
                        r = false;
                        break;
                    }
                    Value v;
                    if (!parseValue(v)) {
                        r = false;
                        break;
                    }
                    o[std::move(key)] = std::move(v);
                    skipWs();
                    if (peek() == ',') {
                        ++pos;
                        continue;
                    }
                    if (!expect('}', "'}'")) {
                        r = false;
                        break;
                    }
                    break;
                }
                if (r) out = Value(std::move(o));
            }
        } else if (c == '[') {
            ++pos;
            Array a;
            skipWs();
            if (peek() == ']') {
                ++pos;
                out = Value(std::move(a));
            } else {
                for (;;) {
                    Value v;
                    if (!parseValue(v)) {
                        r = false;
                        break;
                    }
                    a.push_back(std::move(v));
                    skipWs();
                    if (peek() == ',') {
                        ++pos;
                        continue;
                    }
                    if (!expect(']', "']'")) {
                        r = false;
                        break;
                    }
                    break;
                }
                if (r) out = Value(std::move(a));
            }
        } else if (c == '"') {
            std::string str;
            r = parseString(str);
            if (r) out = Value(std::move(str));
        } else if (c == 't') {
            r = consumeLit("true");
            if (!r) error = "bad literal at offset " + std::to_string(pos);
            else out = Value(true);
        } else if (c == 'f') {
            r = consumeLit("false");
            if (!r) error = "bad literal at offset " + std::to_string(pos);
            else out = Value(false);
        } else if (c == 'n') {
            r = consumeLit("null");
            if (!r) error = "bad literal at offset " + std::to_string(pos);
            else out = Value(nullptr);
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            r = parseNumber(out);
        } else if (eof()) {
            error = "unexpected end of input";
            r = false;
        } else {
            error = std::string("unexpected char '") + c + "' at offset " +
                    std::to_string(pos);
            r = false;
        }
        --depth;
        return r;
    }
};

static Result<Value> parseWith(std::string_view text, bool replaceSurrogates) {
    Parser p;
    p.s = text;
    p.replaceSurrogates = replaceSurrogates;
    Value v;
    if (!p.parseValue(v)) return Result<Value>::Err(p.error);
    p.skipWs();
    if (!p.eof())
        return Result<Value>::Err("trailing characters at offset " + std::to_string(p.pos));
    return Result<Value>::Ok(std::move(v));
}

Result<Value> parse(std::string_view text) { return parseWith(text, false); }
Result<Value> parseWire(std::string_view text) {
    if (text.substr(0, 3) == "\xef\xbb\xbf") text.remove_prefix(3);  // a byte-order mark
    return parseWith(text, true);
}

void mergePatch(Value& target, const Value& patch) {
    if (!patch.isObj()) { target = patch; return; }
    if (!target.isObj()) target = Object{};
    for (const auto& [key, value] : patch.asObj()) {
        if (value.isNull()) target.asObj().erase(key);
        else mergePatch(target.asObj()[key], value);
    }
}

// ---------------------------------------------------------------------------
// Serializer
// ---------------------------------------------------------------------------
static size_t utf8ScalarBytes(std::string_view s, size_t pos) {
    unsigned char c = s[pos];
    size_t n = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 :
               c >= 0xf0 && c <= 0xf4 ? 4 : 0;
    if (!n || n > s.size() - pos) return 0;
    for (size_t j = 1; j < n; ++j)
        if (((unsigned char)s[pos + j] & 0xc0) != 0x80) return 0;
    unsigned char second = s[pos + 1];
    if ((c == 0xe0 && second < 0xa0) || (c == 0xed && second >= 0xa0) ||
        (c == 0xf0 && second < 0x90) || (c == 0xf4 && second >= 0x90)) return 0;
    return n;
}

std::string validUtf8(std::string_view s) {
    std::string out;
    size_t run = 0;
    for (size_t i = 0; i < s.size();) {
        if ((unsigned char)s[i] < 0x80) { ++i; continue; }
        if (size_t n = utf8ScalarBytes(s, i)) { i += n; continue; }
        out.append(s, run, i - run);
        out += "\xef\xbf\xbd";
        run = ++i;
    }
    return out.append(s, run);
}

void writeEscaped(std::string& out, std::string_view s) {
    out.push_back('"');
    size_t run = 0;  // start of the pending bytes that need no change
    auto flush = [&](size_t end) { out.append(s, run, end - run); };
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        if (c >= 0x20 && c < 0x80 && c != '"' && c != '\\') { ++i; continue; }
        if (c >= 0x80) {
            // Tool output and old session logs may contain arbitrary bytes.
            // Preserve valid UTF-8; replace each invalid byte, never guess a code page.
            if (size_t n = utf8ScalarBytes(s, i)) { i += n; continue; }
            flush(i);
            out += "\\ufffd";
        } else {
            flush(i);
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default: {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                }
            }
        }
        run = ++i;
    }
    flush(s.size());
    out.push_back('"');
}

void writeValue(std::string& out, const Value& v, int indent, int cur) {
    if (v.isNull()) {
        out += "null";
    } else if (v.isBool()) {
        out += std::get<bool>(v.data) ? "true" : "false";
    } else if (const long* whole = std::get_if<long>(&v.data)) {
        out += std::to_string(*whole);
    } else if (v.isNum()) {
        double d = std::get<double>(v.data);
        char buf[32];
        if (std::isfinite(d) && std::fabs(d) < 1e21 && d == std::floor(d)) {
            // No exponent: readers that want an integer refuse 1e+15.
            snprintf(buf, sizeof(buf), "%.0f", d == 0 ? 0.0 : d);
            out += buf;
        } else if (std::isfinite(d)) {
            for (int precision = 15; precision <= 17; ++precision) {  // shortest text that round-trips
                snprintf(buf, sizeof(buf), "%.*g", precision, d);
                if (strtod(buf, nullptr) == d) break;
            }
            out += buf;
        } else {
            out += "null";
        }
    } else if (v.isStr()) {
        writeEscaped(out, std::get<std::string>(v.data));
    } else if (v.isArr()) {
        const Array& a = std::get<Array>(v.data);
        out.push_back('[');
        for (size_t i = 0; i < a.size(); ++i) {
            if (i) out.push_back(',');
            if (indent >= 0) {
                out.push_back('\n');
                out.append((size_t)(cur + 1) * (size_t)indent, ' ');
            }
            writeValue(out, a[i], indent, cur + 1);
        }
        if (indent >= 0 && !a.empty()) {
            out.push_back('\n');
            out.append((size_t)cur * (size_t)indent, ' ');
        }
        out.push_back(']');
    } else {
        const Object& o = std::get<Object>(v.data);
        out.push_back('{');
        bool first = true;
        for (const auto& kv : o) {
            if (!first) out.push_back(',');
            first = false;
            if (indent >= 0) {
                out.push_back('\n');
                out.append((size_t)(cur + 1) * (size_t)indent, ' ');
            }
            writeEscaped(out, kv.first);
            out.push_back(':');
            if (indent >= 0) out.push_back(' ');
            writeValue(out, kv.second, indent, cur + 1);
        }
        if (indent >= 0 && !o.empty()) {
            out.push_back('\n');
            out.append((size_t)cur * (size_t)indent, ' ');
        }
        out.push_back('}');
    }
}

std::string stringify(const Value& v, bool pretty) {
    std::string out;
    writeValue(out, v, pretty ? 2 : -1, 0);
    return out;
}

}  // namespace json
}  // namespace pocket
