#pragma once
// Pure parsing/formatting helpers with no OS or library dependencies, factored
// out so they can be unit-tested in isolation (see tests/). Header-only inline.
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace parse {

// Decode one UTF-8 sequence at s[i]; returns bytes consumed and sets cp to the
// codepoint (U+FFFD on malformed input). Validates continuation bytes
// (10xxxxxx), and rejects overlong encodings, UTF-16 surrogates, and codepoints
// above U+10FFFF, so malformed input renders as replacement characters rather
// than a spoofed/unintended glyph.
inline std::size_t utf8(std::string_view s, std::size_t i, std::uint32_t& cp) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) { cp = b0; return 1; }
    // Fold k continuation bytes into acc; false if any is missing or not 10xxxxxx.
    const auto cont = [&](std::size_t k, std::uint32_t& acc) {
        for (std::size_t j = 1; j <= k; ++j) {
            if (i + j >= s.size()) return false;
            const auto b = static_cast<unsigned char>(s[i + j]);
            if ((b & 0xC0) != 0x80) return false;
            acc = (acc << 6) | (b & 0x3F);
        }
        return true;
    };
    if ((b0 >> 5) == 0x6) {                       // 2-byte
        std::uint32_t acc = b0 & 0x1F;
        if (!cont(1, acc)) { cp = 0xFFFD; return 1; }
        cp = acc < 0x80 ? 0xFFFD : acc;           // reject overlong
        return 2;
    }
    if ((b0 >> 4) == 0xE) {                        // 3-byte
        std::uint32_t acc = b0 & 0x0F;
        if (!cont(2, acc)) { cp = 0xFFFD; return 1; }
        cp = (acc < 0x800 || (acc >= 0xD800 && acc <= 0xDFFF)) ? 0xFFFD : acc;
        return 3;
    }
    if ((b0 >> 3) == 0x1E) {                       // 4-byte
        std::uint32_t acc = b0 & 0x07;
        if (!cont(3, acc)) { cp = 0xFFFD; return 1; }
        cp = (acc < 0x10000 || acc > 0x10FFFF) ? 0xFFFD : acc;
        return 4;
    }
    cp = 0xFFFD;
    return 1;
}

// Text cuts must land on a UTF-8 boundary: a byte cut through a multi-byte
// sequence leaves a lone lead byte that draws as a replacement glyph, and a
// byte count overstates the width of non-ASCII text.
inline std::size_t utf8Glyphs(std::string_view s) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < s.size(); ++n) {
        std::uint32_t cp = 0;
        i += parse::utf8(s, i, cp);
    }
    return n;
}

// Byte length of the longest prefix of s holding at most maxGlyphs codepoints
// and at most maxBytes bytes, ending between two sequences.
inline std::size_t utf8Prefix(std::string_view s, std::size_t maxGlyphs, std::size_t maxBytes) {
    std::size_t i = 0;
    for (std::size_t n = 0; i < s.size() && n < maxGlyphs; ++n) {
        std::uint32_t cp = 0;
        const std::size_t len = parse::utf8(s, i, cp);
        if (i + len > maxBytes) break;
        i += len;
    }
    return i;
}
// /proc/mounts encodes space/tab/newline/backslash in paths as octal \0oo.
// Decode them so statvfs sees the real path (else e.g. "/srv/My Disk" is dropped).
inline std::string unescapeMount(const char* s) {
    std::string out;
    for (const char* p = s; *p;) {
        if (p[0] == '\\' && p[1] >= '0' && p[1] <= '7' && p[2] >= '0' &&
            p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
            out += static_cast<char>((p[1] - '0') * 64 + (p[2] - '0') * 8 +
                                     (p[3] - '0'));
            p += 4;
        } else {
            out += *p++;
        }
    }
    return out;
}

// strtod that also requires at least one character consumed AND a finite result
// (rejects nan/inf, which strtod otherwise accepts and which would later become
// undefined when cast to int for geometry). endOut, if given, receives strtod's
// end pointer regardless of success.
inline bool finiteDouble(const char* p, double& out, const char** endOut = nullptr) {
    char* end = nullptr;
    const double v = std::strtod(p, &end);
    if (endOut) *endOut = end;
    if (end == p || !std::isfinite(v)) return false;
    out = v;
    return true;
}

// ---- widget-file [grid] rewriting (layout saves) -------------------------
//
// A layout save rewrites only the grid placement of a widget file and keeps
// every other line (type, title, [exec]/[terminal]/..., comments) as written.
// TOML allows the same table to be spelled several ways, and leaving one of
// them behind next to a freshly written [grid] makes a duplicate key or table,
// which the parser rejects: the widget then vanished at the next load.
// These recognise every spelling fbtop's own files or a hand
// edit plausibly use; Config re-parses the result before replacing the file.

inline std::string_view trimLeft(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    return s;
}

// A bare or quoted key at the start of t ("x", "\"x\"", "'x'"); returns the key
// and leaves t after it, or "" if t does not start with a key.
inline std::string_view leadingKey(std::string_view& t) {
    if (t.empty()) return {};
    if (t.front() == '"' || t.front() == '\'') {
        const char q = t.front();
        const std::size_t e = t.find(q, 1);
        if (e == std::string_view::npos) return {};
        const std::string_view k = t.substr(1, e - 1);
        t.remove_prefix(e + 1);
        return k;
    }
    std::size_t n = 0;
    while (n < t.size() && (std::isalnum(static_cast<unsigned char>(t[n])) ||
                            t[n] == '_' || t[n] == '-'))
        ++n;
    const std::string_view k = t.substr(0, n);
    t.remove_prefix(n);
    return k;
}

// t is a table header ("[...]" or "[[...]]"), already left-trimmed.
inline bool isTableHeader(std::string_view t) { return !t.empty() && t.front() == '['; }

// t is the header of the [grid] table: "[grid]", "[ grid ]", "[\"grid\"]",
// with an optional trailing comment. Array-of-tables "[[grid]]" is not.
inline bool isGridHeader(std::string_view t) {
    if (t.size() < 2 || t[0] != '[' || t[1] == '[') return false;
    t.remove_prefix(1);
    t = trimLeft(t);
    if (leadingKey(t) != "grid") return false;
    t = trimLeft(t);
    return !t.empty() && t.front() == ']';
}

// Inside [grid]: a line assigning x/y/w/h/z (any whitespace around '=').
inline bool isGridKeyLine(std::string_view t) {
    const std::string_view k = leadingKey(t);
    if (k != "x" && k != "y" && k != "w" && k != "h" && k != "z") return false;
    t = trimLeft(t);
    return !t.empty() && t.front() == '=';
}

// At top level: "grid = { ... }" or a dotted "grid.x = ...". Either defines the
// grid table, which a rewritten [grid] would then define a second time.
inline bool isTopLevelGridLine(std::string_view t) {
    if (leadingKey(t) != "grid") return false;
    t = trimLeft(t);
    return !t.empty() && (t.front() == '=' || t.front() == '.');
}

// Multi-line string state carried from one line of TOML to the next. A line
// that starts inside a """...""" or '''...''' string is string content (an exec
// heredoc, say), never a header or a key, however it looks.
enum class TomlStr { None, MultiBasic, MultiLiteral };

// Advance st over one line and return the state at its end. Single-line
// strings and comments are skipped so a quote or '#' inside them is ignored.
inline TomlStr scanTomlLine(std::string_view l, TomlStr st) {
    std::size_t i = 0;
    const auto at = [&](std::string_view q) { return l.substr(i, q.size()) == q; };
    // TOML lets one or two quotes sit just inside the closing delimiter, so a
    // run of four or five closes the string too: the extra quotes are content,
    // not the start of a new single-line string that would hide a later '#'.
    const auto close = [&](char q) {
        i += 3;
        for (int extra = 0; extra < 2 && i < l.size() && l[i] == q; ++extra) ++i;
        st = TomlStr::None;
    };
    while (i < l.size()) {
        if (st == TomlStr::MultiBasic) {
            if (l[i] == '\\') { i += 2; continue; }
            if (at("\"\"\"")) { close('"'); continue; }
            ++i;
            continue;
        }
        if (st == TomlStr::MultiLiteral) {
            if (at("'''")) { close('\''); continue; }
            ++i;
            continue;
        }
        const char c = l[i];
        if (c == '#') break;
        if (at("\"\"\"")) { st = TomlStr::MultiBasic; i += 3; continue; }
        if (at("'''")) { st = TomlStr::MultiLiteral; i += 3; continue; }
        if (c == '"') {
            for (++i; i < l.size() && l[i] != '"'; ++i)
                if (l[i] == '\\') ++i;
            ++i;
            continue;
        }
        if (c == '\'') {
            for (++i; i < l.size() && l[i] != '\''; ++i) {}
            ++i;
            continue;
        }
        ++i;
    }
    return st;
}

// Replace the grid placement in a widget file's text with gridBody (the
// "x = ..\n...z = ..\n" lines). An empty gridBody strips the placement only.
// CRLF line ends are kept as written: the '\r' rides along at the end of each
// line, past the point where any of the matchers above look.
inline std::string rewriteGrid(std::string_view text, std::string_view gridBody) {
    std::string out;
    bool inGrid = false, topLevel = true, sawGrid = false, dropStr = false;
    TomlStr str = TomlStr::None;
    // A UTF-8 byte order mark (some Windows editors write one) is legal TOML.
    // Left in front of the first line it would hide a [grid] header there, so
    // it is copied through and the lines are matched without it.
    if (constexpr std::string_view bom = "\xEF\xBB\xBF"; text.substr(0, 3) == bom) {
        out += bom;
        text.remove_prefix(3);
    }
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        const std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        const TomlStr startedIn = str;
        str = scanTomlLine(line, str);
        const std::string_view t = trimLeft(line);
        if (startedIn != TomlStr::None) {
            // Inside a multi-line string: content, kept byte for byte, unless
            // the string is the value of a placement key being dropped.
            if (dropStr) {
                dropStr = str != TomlStr::None;
                continue;
            }
        } else if (isTableHeader(t)) {
            topLevel = false;
            inGrid = isGridHeader(t);
            if (inGrid) {
                if (!sawGrid && !gridBody.empty()) {
                    out += "[grid]\n";
                    out += gridBody;
                }
                sawGrid = true;   // a second [grid] header is dropped as well
                continue;
            }
        } else if ((inGrid && isGridKeyLine(t)) ||
                   (topLevel && isTopLevelGridLine(t))) {
            dropStr = str != TomlStr::None;   // its value goes on to later lines
            continue;   // a stale placement key
        }
        out += line;
        out += '\n';
    }
    if (!sawGrid && !gridBody.empty()) {
        if (!out.empty() && out.back() != '\n') out += '\n';
        out += "\n[grid]\n";
        out += gridBody;
    }
    return out;
}

// ---- [display].mode ------------------------------------------------------

// Parse "WxH" or "WxH@R" (refresh in Hz, may be fractional). False on anything
// else, so a typo falls back to the preferred mode instead of a half match.
inline bool displayMode(std::string_view s, int& w, int& h, double& hz) {
    const auto num = [&](int& v) {
        std::size_t n = 0;
        v = 0;
        while (n < s.size() && n < 6 && s[n] >= '0' && s[n] <= '9')
            v = v * 10 + (s[n++] - '0');
        s.remove_prefix(n);
        return n > 0 && v > 0;
    };
    hz = 0;
    if (!num(w) || s.empty() || s.front() != 'x') return false;
    s.remove_prefix(1);
    if (!num(h)) return false;
    if (s.empty()) return true;
    if (s.front() != '@') return false;
    s.remove_prefix(1);
    const std::string r(s);
    const char* end = nullptr;
    return finiteDouble(r.c_str(), hz, &end) && *end == '\0' && hz > 0;
}

// ---- /proc/diskstats -------------------------------------------------------

// A whole disk, not a partition, so the I/O-busy figure is not counted twice:
// sdX, vdX, xvdX, hdX (partitions add digits), nvmeXnY and mmcblkN (partitions
// add pN), mdN (partitions add pN), dm-N, zramN. Loop and ram devices are not
// disks anyone watches.
inline bool wholeDisk(std::string_view n) {
    const auto starts = [&](std::string_view p) { return n.substr(0, p.size()) == p; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (n.empty()) return false;
    if (starts("dm-") || starts("zram")) return true;
    if (starts("sd") || starts("vd") || starts("xvd") || starts("hd"))
        return !digit(n.back());
    if (starts("nvme") || starts("mmcblk") || starts("md"))
        return n.find('p') == std::string_view::npos;
    return false;
}

// ---- exec plugin JSON ------------------------------------------------------
//
// The exec JSON protocol is one flat object, {value, text, state}. These read
// a member of the object's TOP level only: a key name that appears inside a
// string value ({"text":"value","value":7}) or inside a nested object
// ({"meta":{"value":99},"value":5}) is not that member. Strings are decoded,
// including \uXXXX escapes and surrogate pairs (Python's json.dumps escapes
// every non-ASCII character by default, so "23°C" arrives as "23\u00b0C").

struct JsonField {
    enum Kind { None, String, Number, Other } kind = None;
    std::string str;   // Kind::String: the decoded text
    double num = 0;    // Kind::Number
};

inline void appendUtf8(std::uint32_t cp, std::string& out) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

inline void jsonSkipWs(std::string_view j, std::size_t& i) {
    while (i < j.size() && (j[i] == ' ' || j[i] == '\t' || j[i] == '\n' || j[i] == '\r'))
        ++i;
}

inline bool jsonHex4(std::string_view j, std::size_t i, std::uint32_t& v) {
    if (i + 4 > j.size()) return false;
    v = 0;
    for (std::size_t k = i; k < i + 4; ++k) {
        const char c = j[k];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
        else return false;
    }
    return true;
}

// j[i] is the opening quote. On success i is just past the closing quote and,
// if out is given, it holds the decoded string. An unterminated string or a
// malformed escape is a failure. A lone surrogate decodes as U+FFFD.
inline bool jsonString(std::string_view j, std::size_t& i, std::string* out) {
    ++i;
    while (i < j.size()) {
        const char c = j[i];
        if (c == '"') { ++i; return true; }
        if (c != '\\') {
            if (out) *out += c;
            ++i;
            continue;
        }
        if (++i >= j.size()) return false;
        const char e = j[i++];
        char simple = 0;
        switch (e) {
        case '"': simple = '"'; break;
        case '\\': simple = '\\'; break;
        case '/': simple = '/'; break;
        case 'b': simple = '\b'; break;
        case 'f': simple = '\f'; break;
        case 'n': simple = '\n'; break;
        case 'r': simple = '\r'; break;
        case 't': simple = '\t'; break;
        case 'u': {
            std::uint32_t cp = 0;
            if (!jsonHex4(j, i, cp)) return false;
            i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF) {        // high surrogate
                std::uint32_t lo = 0;
                if (i + 1 < j.size() && j[i] == '\\' && j[i + 1] == 'u' &&
                    jsonHex4(j, i + 2, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                    i += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else {
                    cp = 0xFFFD;
                }
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) { // lone low surrogate
                cp = 0xFFFD;
            }
            if (out) appendUtf8(cp, *out);
            continue;
        }
        default: return false;
        }
        if (out) *out += simple;
    }
    return false;   // unterminated
}

// Skip one value of any kind starting at j[i] (after whitespace).
inline bool jsonSkipValue(std::string_view j, std::size_t& i) {
    if (i >= j.size()) return false;
    if (j[i] == '"') return jsonString(j, i, nullptr);
    if (j[i] == '{' || j[i] == '[') {
        // Each closer must match its opener: {"meta":[},"value":7} is broken,
        // and the members after it must not be reached.
        std::string open;
        while (i < j.size()) {
            const char c = j[i];
            if (c == '"') {
                if (!jsonString(j, i, nullptr)) return false;
                continue;
            }
            if (c == '{' || c == '[') {
                if (open.size() >= 64) return false;   // absurd nesting
                open += c;
            } else if (c == '}' || c == ']') {
                if (open.empty() || open.back() != (c == '}' ? '{' : '[')) return false;
                open.pop_back();
                if (open.empty()) { ++i; return true; }
            }
            ++i;
        }
        return false;
    }
    const std::size_t start = i;
    while (i < j.size() && j[i] != ',' && j[i] != '}' && j[i] != ']' && j[i] != ' ' &&
           j[i] != '\t' && j[i] != '\n' && j[i] != '\r')
        ++i;
    return i > start;
}

// A JSON number: -?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)? and nothing else.
// strtod alone also takes "+7", "0x10", "inf" and leading spaces.
inline bool jsonNumberToken(std::string_view t) {
    std::size_t i = 0;
    const auto digits = [&] {
        const std::size_t start = i;
        while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
        return i > start;
    };
    if (i < t.size() && t[i] == '-') ++i;
    if (i < t.size() && t[i] == '0') ++i;
    else if (!digits()) return false;
    if (i < t.size() && t[i] == '.') { ++i; if (!digits()) return false; }
    if (i < t.size() && (t[i] == 'e' || t[i] == 'E')) {
        ++i;
        if (i < t.size() && (t[i] == '+' || t[i] == '-')) ++i;
        if (!digits()) return false;
    }
    return i == t.size();
}

// Find key among the top-level members of the JSON object j. The first
// occurrence wins. Members after a syntax error are not reached, so a
// truncated object still yields the members that came before the damage.
inline bool jsonTopField(std::string_view j, std::string_view key, JsonField& out) {
    out = JsonField{};
    std::size_t i = 0;
    jsonSkipWs(j, i);
    if (i >= j.size() || j[i] != '{') return false;
    ++i;
    for (;;) {
        jsonSkipWs(j, i);
        if (i >= j.size() || j[i] != '"') return false;   // '}' or garbage: done
        std::string name;
        if (!jsonString(j, i, &name)) return false;
        jsonSkipWs(j, i);
        if (i >= j.size() || j[i] != ':') return false;
        ++i;
        jsonSkipWs(j, i);
        if (i >= j.size()) return false;
        if (name == key) {
            if (j[i] == '"') {
                std::string s;
                if (!jsonString(j, i, &s)) return false;
                out.kind = JsonField::String;
                out.str = std::move(s);
                return true;
            }
            const std::size_t start = i;
            if (!jsonSkipValue(j, i)) return false;
            const std::string tok(j.substr(start, i - start));
            const char* end = nullptr;
            double v = 0;
            if (jsonNumberToken(tok) && finiteDouble(tok.c_str(), v, &end) &&
                end == tok.c_str() + tok.size()) {
                out.kind = JsonField::Number;
                out.num = v;
            } else {
                out.kind = JsonField::Other;   // bool, null, object, array
            }
            return true;
        }
        if (!jsonSkipValue(j, i)) return false;
        jsonSkipWs(j, i);
        if (i < j.size() && j[i] == ',') { ++i; continue; }
        return false;   // '}' (end of object) or a syntax error
    }
}

// ---- /proc/<pid>/stat ----------------------------------------------------

// Field 22 (starttime, clock ticks since boot) of a /proc/<pid>/stat line, or
// 0 if it cannot be read. Together with the pid it names one process for the
// life of the system, which a pid alone does not once pids are reused. comm
// (field 2) may contain spaces and parentheses, so fields count from the LAST
// ')'.
inline unsigned long long statStartTime(std::string_view stat) {
    const std::size_t close = stat.rfind(')');
    if (close == std::string_view::npos) return 0;
    std::string_view s = stat.substr(close + 1);
    for (int field = 3; field <= 22; ++field) {
        s = trimLeft(s);
        std::size_t n = 0;
        while (n < s.size() && s[n] != ' ' && s[n] != '\n') ++n;
        if (n == 0) return 0;
        if (field == 22) {
            unsigned long long v = 0;
            for (std::size_t i = 0; i < n; ++i) {
                if (s[i] < '0' || s[i] > '9') return 0;
                v = v * 10 + static_cast<unsigned>(s[i] - '0');
            }
            return v;
        }
        s.remove_prefix(n);
    }
    return 0;
}

} // namespace parse
