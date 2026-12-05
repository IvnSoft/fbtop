// Unit tests for the pure parsing helpers in src/util/Parse.h. No test framework
// dependency (keeps the build portable), just asserts + a pass counter. Exits
// non-zero on the first failure so `ctest` / CI catches regressions.
//
// These cover the correctness/security fixes from the release-readiness review:
// validated UTF-8 decoding, /proc/mounts unescaping, and finite-only numeric
// parsing of exec-plugin output. Later additions: the [grid]
// rewriter (round-tripped through the real TOML parser), the placement-free
// settings view a reload compares, malformed TOML being refused rather than
// tripping the parser's internal checks, the [display].mode parser, and the
// /proc/<pid>/stat start-time reader, the exec plugin JSON reader, and the
// integer config accessors.
#include "config/Toml.h"
#include "util/Parse.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            ++g_fail;                                                          \
        }                                                                      \
    } while (0)

// Decode the first sequence of s; report codepoint and bytes consumed.
static std::uint32_t dec(std::string_view s, std::size_t& used) {
    std::uint32_t cp = 0;
    used = parse::utf8(s, 0, cp);
    return cp;
}

static void testUtf8() {
    std::size_t n = 0;
    // ASCII
    CHECK(dec("A", n) == 0x41 && n == 1);
    // 2-byte: U+00E9 é = 0xC3 0xA9
    CHECK(dec("\xC3\xA9", n) == 0xE9 && n == 2);
    // 3-byte: U+20AC € = 0xE2 0x82 0xAC
    CHECK(dec("\xE2\x82\xAC", n) == 0x20AC && n == 3);
    // 4-byte: U+1F600 😀 = 0xF0 0x9F 0x98 0x80
    CHECK(dec("\xF0\x9F\x98\x80", n) == 0x1F600 && n == 4);

    // Truncated 2-byte at end of string → replacement, consume 1 (resync).
    CHECK(dec("\xC3", n) == 0xFFFD && n == 1);
    // Bad continuation byte (not 10xxxxxx) → replacement, consume 1.
    CHECK(dec("\xC3\x28", n) == 0xFFFD && n == 1);
    // Overlong 2-byte encoding of '/' (0x2F) → rejected.
    CHECK(dec("\xC0\xAF", n) == 0xFFFD);
    // Overlong 3-byte NUL → rejected.
    CHECK(dec("\xE0\x80\x80", n) == 0xFFFD);
    // UTF-16 surrogate U+D800 encoded as 3 bytes → rejected.
    CHECK(dec("\xED\xA0\x80", n) == 0xFFFD);
    // Above U+10FFFF (0xF4 0x90 ...) → rejected.
    CHECK(dec("\xF4\x90\x80\x80", n) == 0xFFFD);
    // Lone continuation byte → replacement.
    CHECK(dec("\x80", n) == 0xFFFD && n == 1);

    // A full string mixing valid + invalid walks to the end without overrun.
    std::string_view mix = "a\xC3\xA9\xFF" "b";
    std::size_t i = 0, iters = 0;
    while (i < mix.size() && iters < 100) {
        std::uint32_t cp = 0;
        i += parse::utf8(mix, i, cp);
        ++iters;
    }
    CHECK(i == mix.size());
}

// Cuts land between UTF-8 sequences, never inside one, under both limits.
static void testUtf8Cut() {
    const std::string mix = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80z";  // a é € 😀 z: 1+2+3+4+1
    CHECK(parse::utf8Glyphs("") == 0);
    CHECK(parse::utf8Glyphs("abc") == 3);
    CHECK(parse::utf8Glyphs(mix) == 5);
    CHECK(parse::utf8Prefix(mix, 99, 99) == mix.size());
    CHECK(parse::utf8Prefix(mix, 2, 99) == 3);        // "aé"
    CHECK(parse::utf8Prefix(mix, 99, 2) == 1);        // é would straddle byte 2
    CHECK(parse::utf8Prefix(mix, 99, 5) == 3);        // € would straddle byte 5
    CHECK(parse::utf8Prefix(mix, 99, 9) == 6);        // 😀 would straddle byte 9
    CHECK(parse::utf8Prefix(mix, 99, 10) == 10);      // exactly through 😀
    CHECK(parse::utf8Prefix(mix, 0, 99) == 0);
    CHECK(parse::utf8Prefix("", 5, 5) == 0);
    // Malformed input counts one replacement per bad byte and still cuts safely.
    CHECK(parse::utf8Glyphs("\x80\x80") == 2);
    CHECK(parse::utf8Prefix("\xC3", 99, 99) == 1);
    CHECK(parse::utf8Glyphs("\xF0\x9F") == 2);
}

static void testUnescapeMount() {
    CHECK(parse::unescapeMount("/") == "/");
    CHECK(parse::unescapeMount("/srv/data") == "/srv/data");
    // \040 = space
    CHECK(parse::unescapeMount("/srv/My\\040Disk") == "/srv/My Disk");
    // \011 = tab, \012 = newline, \134 = backslash
    CHECK(parse::unescapeMount("a\\011b") == "a\tb");
    CHECK(parse::unescapeMount("a\\012b") == "a\nb");
    CHECK(parse::unescapeMount("a\\134b") == "a\\b");
    // A non-octal backslash sequence is left as-is.
    CHECK(parse::unescapeMount("a\\xyz") == "a\\xyz");
    // Trailing lone backslash doesn't over-read.
    CHECK(parse::unescapeMount("abc\\") == "abc\\");
}

static void testFiniteDouble() {
    double v = -1;
    CHECK(parse::finiteDouble("42", v) && v == 42.0);
    CHECK(parse::finiteDouble("3.5\n", v) && v == 3.5);
    CHECK(parse::finiteDouble("-2.5", v) && v == -2.5);
    // No numeric char consumed → false.
    CHECK(!parse::finiteDouble("abc", v));
    CHECK(!parse::finiteDouble("", v));
    // nan / inf must be rejected (they parse but aren't finite).
    CHECK(!parse::finiteDouble("nan", v));
    CHECK(!parse::finiteDouble("inf", v));
    CHECK(!parse::finiteDouble("-inf", v));
    CHECK(!parse::finiteDouble("1e400", v));   // overflows to inf
    // endOut receives strtod's end pointer.
    const char* s = "12x";
    const char* end = nullptr;
    CHECK(parse::finiteDouble(s, v, &end) && v == 12.0 && end == s + 2);
}

static const char* const kGrid = "x = 1\ny = 2\nw = 3\nh = 4\nz = 5\n";

// The view Config gives Shell::reload to decide whether a live terminal keeps
// its session; "" if the text does not parse (callers check that separately).
static std::string settingsOf(const std::string& text) {
    const auto t = TomlLite::parse(text, "settings");
    return t ? t->canonical("grid") : std::string();
}

// Both texts parse and configure a widget identically.
static bool sameSettings(const std::string& a, const std::string& b) {
    return TomlLite::parse(a, "a") && TomlLite::parse(b, "b") &&
           settingsOf(a) == settingsOf(b);
}

// Rewrite the placement of a widget file and check the result still parses and
// carries exactly the new placement, plus the widget's own setting; that a
// second save changes nothing; and that the save did not change the settings
// view, so a reload after it keeps a live terminal.
static bool roundTrip(const std::string& in, const std::string& key = "cmd") {
    const std::string out = parse::rewriteGrid(in, kGrid);
    const auto t = TomlLite::parse(out, "test");
    if (!t) {
        std::printf("--- rewritten text did not parse:\n%s---\n", out.c_str());
        return false;
    }
    if (parse::rewriteGrid(out, kGrid) != out) {
        std::printf("--- a second save changed:\n%s---\n", out.c_str());
        return false;
    }
    if (!sameSettings(in, out)) {
        std::printf("--- the save changed the settings view:\n%s---\n", out.c_str());
        return false;
    }
    return t->getInt("grid", "x", -1) == 1 && t->getInt("grid", "y", -1) == 2 &&
           t->getInt("grid", "w", -1) == 3 && t->getInt("grid", "h", -1) == 4 &&
           t->getInt("grid", "z", -1) == 5 && t->getString("exec", key) == "uptime";
}

static std::size_t count(std::string_view s, std::string_view what) {
    std::size_t n = 0;
    for (std::size_t p = s.find(what); p != std::string_view::npos; p = s.find(what, p + 1))
        ++n;
    return n;
}

static void testRewriteGrid() {
    const std::string body = "type = \"exec\"\n[exec]\ncmd = \"uptime\"\n";
    CHECK(roundTrip(body));                                         // no [grid] yet
    CHECK(roundTrip(body + "[grid]\nx = 0\ny = 0\nw = 6\nh = 4\n"));
    CHECK(roundTrip(body + "[grid]\nx\t= 0\ny=0\n  w   =   6\nh = 4 # tall\n"));
    CHECK(roundTrip(body + "[ grid ]   # placement\nx = 9\n"));
    CHECK(roundTrip(body + "[\"grid\"]\n\"x\" = 9\n"));
    CHECK(roundTrip("type = \"exec\"\ngrid = { x = 0, y = 0, w = 6, h = 4 }\n"
                    "[exec]\ncmd = \"uptime\"\n"));
    CHECK(roundTrip("type = \"exec\"\ngrid.x = 0\ngrid.w = 6\n[exec]\ncmd = \"uptime\"\n"));
    // [grid] in the middle: the section after it keeps its keys.
    CHECK(roundTrip("type = \"exec\"\n[grid]\nx = 0\n[exec]\ncmd = \"uptime\"\n"));
    // A key named x in another table is not a placement key.
    CHECK(parse::rewriteGrid("[exec]\nx = 7\n", "x = 1\n").find("x = 7") != std::string::npos);
    // Stripping is placement-independent: two placements, one settings view.
    CHECK(parse::rewriteGrid(body + "[grid]\nx = 0\n", "") ==
          parse::rewriteGrid(body + "[grid]\nx = 5\nw = 2\n", ""));
    CHECK(parse::rewriteGrid(body, "") != parse::rewriteGrid(
              "type = \"exec\"\n[exec]\ncmd = \"date\"\n", ""));
    // A heredoc inside a multi-line cmd that happens to contain "[grid]" and
    // "x = 7" is string content: it must survive a save untouched.
    const std::string here = "type = \"exec\"\n[grid]\nx = 0\n[exec]\ncmd = \"\"\"\n"
                             "cat <<EOF\n[grid]\nx = 7\nEOF\n\"\"\"\n";
    const std::string saved =
        parse::rewriteGrid(here, "x = 1\ny = 2\nw = 3\nh = 4\nz = 5\n");
    CHECK(saved.find("cat <<EOF\n[grid]\nx = 7\nEOF\n") != std::string::npos);
    const auto ht = TomlLite::parse(saved, "heredoc");
    CHECK(ht && ht->getInt("grid", "x", -1) == 1 &&
          ht->getString("exec", "cmd") == "cat <<EOF\n[grid]\nx = 7\nEOF\n");
    // The same for a literal ''' string, and quotes/# inside a basic string.
    CHECK(parse::rewriteGrid("a = '''\n[grid]\n'''\n", "x = 1\n").find("'''\n[grid]\n'''") !=
          std::string::npos);
    CHECK(parse::scanTomlLine("s = \"has \\\" and # and '''\" # \"\"\"",
                              parse::TomlStr::None) == parse::TomlStr::None);
    CHECK(parse::scanTomlLine("cmd = \"\"\"start", parse::TomlStr::None) ==
          parse::TomlStr::MultiBasic);

    // CRLF line ends, with and without a [grid] already there.
    CHECK(roundTrip("type = \"exec\"\r\n[exec]\r\ncmd = \"uptime\"\r\n"));
    CHECK(roundTrip("type = \"exec\"\r\n[exec]\r\ncmd = \"uptime\"\r\n"
                    "[grid]\r\nx = 0\r\ny = 0\r\n"));
    CHECK(count(parse::rewriteGrid("[grid]\r\nx = 0\r\n", kGrid), "[grid]") == 1);

    // A UTF-8 BOM in front of a [grid] header on the first line: the header is
    // still found and replaced, and the BOM is kept.
    const std::string bom = "\xEF\xBB\xBF";
    CHECK(roundTrip(bom + "[grid]\nx = 0\ny = 0\n[exec]\ncmd = \"uptime\"\n"));
    CHECK(roundTrip(bom + "[ grid ]\nx = 0\n[exec]\ncmd = \"uptime\"\n"));
    CHECK(roundTrip(bom + "type = \"exec\"\n[exec]\ncmd = \"uptime\"\n"));
    CHECK(parse::rewriteGrid(bom + "[grid]\nx = 0\n", kGrid).rfind(bom, 0) == 0);
    // ...and a header on line 1 ends the top level, so a dotted grid.x inside
    // that table belongs to it and is kept.
    CHECK(parse::rewriteGrid(bom + "[exec]\ngrid.x = 10\n", kGrid).find("grid.x = 10") !=
          std::string::npos);

    // A dropped placement key whose value is a multi-line string takes the
    // whole string with it: its later lines must not resurface as keys.
    const std::string mls = parse::rewriteGrid(
        "type = \"exec\"\ngrid = \"\"\"\ny = 9\n\"\"\"\n[exec]\ncmd = \"uptime\"\n", kGrid);
    CHECK(mls.find("y = 9") == std::string::npos);
    CHECK(roundTrip("type = \"exec\"\n[grid]\nx = '''\n0'''\n[exec]\ncmd = \"uptime\"\n"));

    // A second [grid] header (which TOML rejects) is dropped, not duplicated.
    const std::string twice = parse::rewriteGrid(
        "type = \"exec\"\n[grid]\nx = 0\n[exec]\ncmd = \"uptime\"\n[grid]\ny = 3\n", kGrid);
    CHECK(count(twice, "[grid]") == 1);
    CHECK(TomlLite::parse(twice, "twice") &&
          TomlLite::parse(twice, "twice")->getString("exec", "cmd") == "uptime");

    // A multi-line string closed with four or five quotes: the extra one or two
    // are content, and a later '#' starts a comment, so what follows on the
    // line (another """, say) does not reopen a string.
    CHECK(parse::scanTomlLine("echo \"x\"\"\"\" #\"\"\"x\"\"\"", parse::TomlStr::MultiBasic) ==
          parse::TomlStr::None);
    CHECK(parse::scanTomlLine("echo x\"\"\"\"\" # \"\"\"", parse::TomlStr::MultiBasic) ==
          parse::TomlStr::None);
    CHECK(parse::scanTomlLine("echo x'''' # '''", parse::TomlStr::MultiLiteral) ==
          parse::TomlStr::None);
    CHECK(parse::scanTomlLine("echo x''''' # '''", parse::TomlStr::MultiLiteral) ==
          parse::TomlStr::None);
    // The same through two saves and the real parser: one [grid], the string
    // intact, the new placement read back.
    const std::string quotes = "type = \"exec\"\n[exec]\ncmd = \"\"\"\n"
                               "echo \"x\"\"\"\" #\"\"\"x\"\"\"\n[grid]\nx = 0\n";
    const std::string q2 = parse::rewriteGrid(parse::rewriteGrid(quotes, kGrid), kGrid);
    CHECK(count(q2, "[grid]") == 1);
    const auto qt = TomlLite::parse(q2, "quotes");
    CHECK(qt && qt->getInt("grid", "x", -1) == 1 &&
          qt->getString("exec", "cmd") == "echo \"x\"");
}

static void testSettingsView() {
    // A hand-written terminal with no [grid]: dragging it once appends one,
    // which must not look like a settings change at the next reload.
    const std::string term = "type = \"terminal\"\n[terminal]\nshell = \"/bin/bash\"\n";
    CHECK(sameSettings(term, parse::rewriteGrid(term, kGrid)));
    CHECK(sameSettings(term, parse::rewriteGrid(parse::rewriteGrid(term, kGrid), kGrid)));
    // Inline and dotted spellings of the placement are placement too.
    CHECK(sameSettings(term, "type = \"terminal\"\ngrid = { x = 3, y = 1 }\n"
                             "[terminal]\nshell = \"/bin/bash\"\n"));
    CHECK(sameSettings(term, "type = \"terminal\"\ngrid.x = 3\n"
                             "[terminal]\nshell = \"/bin/bash\"\n"));
    CHECK(sameSettings(term + "[grid]\nx = 0\n", term + "[grid]\nx = 5\nw = 2\n"));
    CHECK(sameSettings(term, "grid = \"left\"\n" + term));   // a save replaces it too
    // Comments, blank lines, spacing, quoting style, key order and CRLF are
    // not settings.
    CHECK(sameSettings(term, "# my shell\n\ntype   =   \"terminal\"   # here\n\n"
                             "[terminal]\n  shell = '/bin/bash'\n\n\n"));
    CHECK(sameSettings("[terminal]\nshell = \"/bin/bash\"\nscrollback = 500\n",
                       "[terminal]\nscrollback = 500\nshell = \"/bin/bash\"\n"));
    CHECK(sameSettings(term, "type = \"terminal\"\r\n[terminal]\r\nshell = \"/bin/bash\"\r\n"));
    CHECK(sameSettings(term, "\xEF\xBB\xBF" + term));
    // Any real change is one: a value, a new key, the type, the title.
    CHECK(!sameSettings(term, "type = \"terminal\"\n[terminal]\nshell = \"/bin/zsh\"\n"));
    CHECK(!sameSettings(term, term + "command = \"htop\"\n"));
    CHECK(!sameSettings(term, "type = \"exec\"\n[terminal]\nshell = \"/bin/bash\"\n"));
    CHECK(!sameSettings(term, "title = \"root\"\n" + term));
    // The same key and value in another table is a different setting.
    CHECK(!sameSettings("[a]\nk = \"v\"\n", "[b]\nk = \"v\"\n"));
    // The serialization cannot be fooled by values that contain its separators.
    CHECK(!sameSettings("a = [\"x,y\"]\n", "a = [\"x\", \"y\"]\n"));
    CHECK(!sameSettings("a = \"x\"\n", "a = [\"x\"]\n"));
    CHECK(!sameSettings("[t]\na = \"1:b\"\n", "[t]\na = \"1\"\nb = \"\"\n"));
}

static void testMalformedToml() {
    // A trailing comma before '}' inside an array reaches a toml++ internal
    // check that used to abort a build without NDEBUG. It must be refused.
    CHECK(!TomlLite::parse("k = [1,}\n", "typo"));
    CHECK(!TomlLite::parse("hide = [\"tmpfs\",}\n", "typo"));
    CHECK(!TomlLite::parse("r = ['''a''',}\n", "typo"));
    CHECK(!TomlLite::parse("[grid]\nx = \n", "typo"));
    CHECK(TomlLite::parse("k = [1,]\n", "ok"));   // a plain trailing comma is legal
}

static void testDisplayMode() {
    int w = 0, h = 0;
    double hz = 0;
    CHECK(parse::displayMode("1440x900", w, h, hz) && w == 1440 && h == 900 && hz == 0);
    CHECK(parse::displayMode("1920x1080@59.94", w, h, hz) && w == 1920 && hz > 59.9 && hz < 60);
    CHECK(!parse::displayMode("", w, h, hz));
    CHECK(!parse::displayMode("1440", w, h, hz));
    CHECK(!parse::displayMode("1440x", w, h, hz));
    CHECK(!parse::displayMode("1440x900i", w, h, hz));
    CHECK(!parse::displayMode("1440x900@", w, h, hz));
    CHECK(!parse::displayMode("0x0", w, h, hz));
    // Each number is read to at most 6 digits, so it cannot overflow an int;
    // a seventh digit is then where the 'x' should be, and the mode is refused.
    CHECK(parse::displayMode("999999x999999", w, h, hz) && w == 999999 && h == 999999);
    CHECK(!parse::displayMode("9999999x1", w, h, hz));
    CHECK(!parse::displayMode("1x9999999", w, h, hz));
    CHECK(!parse::displayMode("99999999x1", w, h, hz));
}

static void testStatStartTime() {
    // Real shape: comm in parentheses, then fields 3.. ; starttime is field 22.
    const std::string base = " S 1 1 1 0 -1 4194560 100 0 0 0 5 6 0 0 20 0 1 0 ";
    CHECK(parse::statStartTime("123 (bash)" + base + "987654 1000 200\n") == 987654);
    // comm containing spaces and a ')' must not shift the fields.
    CHECK(parse::statStartTime("123 (a) b) c)" + base + "42 1 2\n") == 42);
    CHECK(parse::statStartTime("123 (bash) S 1 2\n") == 0);   // truncated
    CHECK(parse::statStartTime("garbage") == 0);
}

// The exec plugin JSON reader: top-level members only, full string decoding.
static std::string jstr(std::string_view j, std::string_view key) {
    parse::JsonField f;
    if (!parse::jsonTopField(j, key, f) || f.kind != parse::JsonField::String) return "<none>";
    return f.str;
}
static double jnum(std::string_view j, std::string_view key) {
    parse::JsonField f;
    if (!parse::jsonTopField(j, key, f) || f.kind != parse::JsonField::Number) return -12345;
    return f.num;
}

static void testExecJson() {
    CHECK(jnum(R"({"value": 42, "text": "ok", "state": "good"})", "value") == 42);
    CHECK(jstr(R"({"value": 42, "text": "ok", "state": "good"})", "state") == "good");
    // A key name inside a string value is not the member.
    CHECK(jnum(R"({"text":"value","state":"ok","value":7})", "value") == 7);
    CHECK(jstr(R"({"name":"text","value":3,"text":"real"})", "text") == "real");
    CHECK(jstr(R"({"label":"state","value":1,"state":"danger"})", "state") == "danger");
    // Nor is a member of a nested object or an array element.
    CHECK(jnum(R"({"meta":{"value":99},"value":5})", "value") == 5);
    CHECK(jnum(R"({"list":[{"value":1}],"value":2})", "value") == 2);
    CHECK(jnum(R"({"meta":{"value":99}})", "value") == -12345);
    // Escapes, including \u and surrogate pairs (Python's json.dumps default).
    CHECK(jstr(R"({"text":"23\u00b0C"})", "text") == "23\xc2\xb0" "C");
    CHECK(jstr(R"({"text":"caf\u00e9"})", "text") == "caf\xc3\xa9");
    CHECK(jstr(R"({"text":"\ud83d\ude00"})", "text") == "\xf0\x9f\x98\x80");
    CHECK(jstr(R"({"text":"a\"b\\c\/d\n"})", "text") == "a\"b\\c/d\n");
    CHECK(jstr(R"({"text":"\ud800x"})", "text") == "\xef\xbf\xbd" "x");   // lone surrogate
    // Malformed input: an unterminated string is not text; members before the
    // damage still count.
    CHECK(jstr(R"({"text":"abc)", "text") == "<none>");
    CHECK(jnum(R"({"value": 3, "text": "abc)", "value") == 3);
    CHECK(jstr(R"({"text":"\q"})", "text") == "<none>");
    // Types: a string is not a number, a number token must be whole.
    CHECK(jnum(R"({"value":"7"})", "value") == -12345);
    CHECK(jnum(R"({"value":7x})", "value") == -12345);
    CHECK(jnum(R"({"value":-1.5e2})", "value") == -150);
    CHECK(jnum(R"({"value":nan})", "value") == -12345);
    CHECK(jnum(R"(  {  "value" :  8  }  )", "value") == 8);
    CHECK(jnum("not json", "value") == -12345);
    // Mismatched brackets are a syntax error: later members are not reached.
    CHECK(jnum(R"({"meta":[},"value":7})", "value") == -12345);
    CHECK(jnum(R"({"meta":{"a":[1,2]},"value":7})", "value") == 7);
    // JSON number grammar, not strtod's.
    CHECK(jnum(R"({"value":+7})", "value") == -12345);
    CHECK(jnum(R"({"value":0x10})", "value") == -12345);
    CHECK(jnum(R"({"value":01})", "value") == -12345);
    CHECK(jnum(R"({"value":1.})", "value") == -12345);
    CHECK(jnum(R"({"value":0.5})", "value") == 0.5);
    CHECK(jnum(R"({"value":-0})", "value") == 0);
    CHECK(jnum("{}", "value") == -12345);
    CHECK(jnum("", "value") == -12345);
}

// Integer settings: floats with integral values are accepted, out-of-range
// values are clamped before narrowing, and doubles keep their precision.
static void testTomlInts() {
    auto t = TomlLite::parse(
        "[general]\nrefresh_ms = 2000.0\n[exec]\ninterval_ms = 5e3\nmax = 0.0000004\n"
        "half = 2.5\n[grid]\nw = 4294967300\nz = 9223372036854775807\nneg = -7\n",
        "test");
    CHECK(t.has_value());
    if (!t) return;
    CHECK(t->getInt("general", "refresh_ms", 1) == 2000);
    CHECK(t->getInt("exec", "interval_ms", 1) == 5000);
    CHECK(t->getDouble("exec", "max", 1) > 3.9e-7 && t->getDouble("exec", "max", 1) < 4.1e-7);
    CHECK(t->getInt("exec", "half", 11) == 11);              // not an integer
    CHECK(t->getIntIn("grid", "w", 6, 1, 10000) == 10000);   // not wrapped to 4
    CHECK(t->getIntIn("grid", "z", -1, -1, 1000000) == 1000000);
    CHECK(t->getIntIn("grid", "neg", 0, 0, 10) == 0);
    CHECK(t->getIntIn("grid", "missing", 6, 1, 10) == 6);
    // Trailing garbage is not a number, even when it starts like one.
    auto g = TomlLite::parse("[security]\nrelock_seconds = \"86400oops\"\n", "test");
    CHECK(g.has_value() && g->getInt("security", "relock_seconds", 120) == 120);
}

static void testWholeDisk() {
    for (const char* d : {"sda", "vdb", "xvda", "hdc", "nvme0n1", "mmcblk0", "md0",
                          "md127", "dm-3", "zram0"})
        CHECK(parse::wholeDisk(d));
    for (const char* p : {"sda1", "vdb2", "xvda1", "hdc3", "nvme0n1p1", "mmcblk0p2",
                          "md0p1", "loop0", "ram0", "sr0", ""})
        CHECK(!parse::wholeDisk(p));
}

int main() {
    testUtf8();
    testUtf8Cut();
    testUnescapeMount();
    testFiniteDouble();
    testRewriteGrid();
    testSettingsView();
    testMalformedToml();
    testDisplayMode();
    testStatStartTime();
    testExecJson();
    testTomlInts();
    testWholeDisk();
    if (g_fail == 0) {
        std::printf("ok: %d checks passed\n", g_checks);
        return 0;
    }
    std::printf("FAILED: %d/%d checks failed\n", g_fail, g_checks);
    return 1;
}
