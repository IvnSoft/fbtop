#pragma once
// Flat view over fbtop's config files, backed by vendored toml++ (v3.4.0,
// MIT). Full TOML 1.0 is accepted in the files;
// this interface exposes the flat [section]/key shape fbtop's schema uses.
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class TomlLite {
public:
    // Parse text already read (label names it in error messages). This is the
    // only entry point on purpose: Config reads files itself, through an fd it
    // has checked, so the bytes parsed are the bytes it vetted. A path-taking
    // helper here would follow symlinks and block on a FIFO.
    static std::optional<TomlLite> parse(std::string_view text,
                                         const std::string& label);

    [[nodiscard]] std::string getString(const std::string& section,
                                        const std::string& key,
                                        const std::string& def = {}) const;
    [[nodiscard]] long getInt(const std::string& section, const std::string& key,
                              long def = 0) const;
    // getInt clamped to [lo, hi] BEFORE narrowing to int. A bare
    // static_cast<int>(getInt(...)) wraps 4294967300 to 4, and an unbounded
    // value then overflows the arithmetic it feeds (signed overflow is UB).
    [[nodiscard]] int getIntIn(const std::string& section, const std::string& key,
                               long def, long lo, long hi) const;
    [[nodiscard]] double getDouble(const std::string& section,
                                   const std::string& key, double def = 0) const;
    // Array-of-strings (ints coerced to strings); empty if absent.
    [[nodiscard]] std::vector<std::string> getStringList(
        const std::string& section, const std::string& key) const;

    // Every value this view holds except the table named skip (or a top-level
    // key of that name), in a fixed order and length-prefixed so distinct
    // contents never serialize alike. Widgets read their settings only through
    // this view, so two files with the same canonical() configure a widget
    // identically, however their comments, whitespace, key order or quoting
    // differ.
    [[nodiscard]] std::string canonical(const std::string& skip) const;

private:
    // section "" = top level; values stored raw (quotes stripped).
    std::map<std::string, std::map<std::string, std::string>> kv_;
    std::map<std::string, std::map<std::string, std::vector<std::string>>> arrays_;
};
