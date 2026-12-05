#include "config/Toml.h"

#define TOML_EXCEPTIONS 0
// toml++ checks some of its internal invariants with assert() when NDEBUG is
// not set, and turns the same checks into compiler assumptions when it is.
// Malformed input can break one of them: "k = [1,}" reaches parse_value with
// '}' under the cursor. A build without a build type then aborted the root
// daemon on a config typo, and an optimised build told the compiler that
// cannot happen (undefined behaviour on newer compilers). The code after that
// check already rejects the input ("could not determine value type"), so both
// hooks are made no-ops here: every build takes that error path and the file
// is refused as malformed. They only ever cost or saved a few cycles.
#define TOML_ASSERT(expr) static_cast<void>(0)
#define TOML_ASSUME(expr) static_cast<void>(0)
#include "toml.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <string>

#include "util/Log.h"
#include "util/Parse.h"

std::optional<TomlLite> TomlLite::parse(std::string_view text, const std::string& path) {
    toml::parse_result res = toml::parse(text, std::string_view(path));
    if (!res) {
        const auto& err = res.error();
        std::string desc(err.description());
        logf("config: %s:%u: %s", path.c_str(),
             static_cast<unsigned>(err.source().begin.line), desc.c_str());
        return std::nullopt;
    }
    TomlLite t;
    const auto store = [&t](const std::string& section, const toml::table& tbl) {
        for (auto&& [k, v] : tbl) {
            const std::string key{k.str()};
            if (auto s = v.as_string()) t.kv_[section][key] = s->get();
            else if (auto i = v.as_integer()) t.kv_[section][key] = std::to_string(i->get());
            else if (auto b = v.as_boolean()) t.kv_[section][key] = b->get() ? "true" : "false";
            else if (auto d = v.as_floating_point()) {
                // %.17g round-trips every double. std::to_string keeps six
                // decimals, so 4e-7 became "0.000000", and 2000.0 became
                // "2000.000000", which getInt then refused, silently falling
                // back to the default.
                char num[40];
                std::snprintf(num, sizeof num, "%.17g", d->get());
                t.kv_[section][key] = num;
            }
            else if (auto arr = v.as_array()) {
                std::vector<std::string> vals;
                for (auto&& e : *arr) {
                    if (auto es = e.as_string()) vals.push_back(es->get());
                    else if (auto ei = e.as_integer()) vals.push_back(std::to_string(ei->get()));
                }
                t.arrays_[section][key] = std::move(vals);
            }
        }
    };
    const toml::table& root = res.table();
    store("", root);
    for (auto&& [k, v] : root)
        if (auto sub = v.as_table()) store(std::string{k.str()}, *sub);
    return t;
}

std::string TomlLite::getString(const std::string& section, const std::string& key,
                                const std::string& def) const {
    if (auto s = kv_.find(section); s != kv_.end())
        if (auto k = s->second.find(key); k != s->second.end()) return k->second;
    return def;
}

long TomlLite::getInt(const std::string& section, const std::string& key,
                      long def) const {
    const std::string v = getString(section, key);
    if (v.empty()) return def;
    char* end = nullptr;
    errno = 0;
    const long n = std::strtol(v.c_str(), &end, 10);
    if (end && *end == '\0' && errno == 0) return n;
    // A float with an integral value (refresh_ms = 2000.0, interval_ms = 5e3)
    // is what the operator meant; anything else is not an integer.
    // The whole value must be the number: "86400oops" is not 86400.
    double d = 0;
    const char* dend = nullptr;
    if (parse::finiteDouble(v.c_str(), d, &dend) && *dend == '\0' &&
        d == std::trunc(d) && std::fabs(d) < 9.0e18)
        return static_cast<long>(d);
    logf("config: [%s] %s = %s is not an integer, using %ld", section.c_str(),
         key.c_str(), v.c_str(), def);
    return def;
}

int TomlLite::getIntIn(const std::string& section, const std::string& key, long def,
                       long lo, long hi) const {
    return static_cast<int>(std::clamp(getInt(section, key, def), lo, hi));
}

std::vector<std::string> TomlLite::getStringList(const std::string& section,
                                                 const std::string& key) const {
    if (auto s = arrays_.find(section); s != arrays_.end())
        if (auto k = s->second.find(key); k != s->second.end()) return k->second;
    return {};
}

double TomlLite::getDouble(const std::string& section, const std::string& key,
                           double def) const {
    const std::string v = getString(section, key);
    if (v.empty()) return def;
    char* end = nullptr;
    const double n = std::strtod(v.c_str(), &end);
    return (end && *end == '\0') ? n : def;
}

std::string TomlLite::canonical(const std::string& skip) const {
    std::string out;
    const auto field = [&out](const std::string& s) {
        out += std::to_string(s.size());
        out += ':';
        out += s;
    };
    // The table, and a top-level key of that name whatever its type: a layout
    // save replaces either spelling with the table.
    const auto skipped = [&skip](const std::string& sec, const std::string& k) {
        return sec == skip || (sec.empty() && k == skip);
    };
    for (const auto& [sec, kv] : kv_) {
        for (const auto& [k, v] : kv) {
            if (skipped(sec, k)) continue;
            out += 'v';
            field(sec);
            field(k);
            field(v);
        }
    }
    for (const auto& [sec, arrs] : arrays_) {
        for (const auto& [k, vals] : arrs) {
            if (skipped(sec, k)) continue;
            out += 'a';
            field(sec);
            field(k);
            out += std::to_string(vals.size());
            out += ':';
            for (const auto& e : vals) field(e);
        }
    }
    return out;
}
