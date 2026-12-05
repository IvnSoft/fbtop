#include "config/Config.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

#include "config/Toml.h"
#include "util/Log.h"
#include "util/Parse.h"

namespace fs = std::filesystem;

namespace {
// A path is "unsafe" to trust for privileged decisions if it doesn't exist, is
// group/world-writable, or is owned by neither root nor the daemon itself.
// Used both for code-executing widgets and for the global config that names the
// unlock account.
bool statUnsafe(const struct stat& st, uid_t me) {
    return (st.st_mode & (S_IWGRP | S_IWOTH)) || (st.st_uid != 0 && st.st_uid != me);
}
bool pathUnsafe(const char* path, uid_t me) {
    struct stat st{};
    return ::stat(path, &st) != 0 || statUnsafe(st, me);
}

// Read a regular file once, and fstat the same fd, so the ownership checks and
// the parsed bytes are one file: no swap between the check and the read.
// The last path component is opened without following a symlink
// first; if it is one, it is followed and viaLink is set, so the caller can
// refuse to trust it for anything privileged (its target may sit in a
// directory someone else can write). Only regular files are read: O_NONBLOCK
// plus the S_ISREG check keep a planted FIFO or device from hanging the loop.
// errno is left set on failure.
bool readRegular(const std::string& path, std::string& text, struct stat& st,
                 bool& viaLink) {
    viaLink = false;
    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 && errno == ELOOP) {
        viaLink = true;
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    }
    if (fd < 0) return false;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        errno = EINVAL;
        return false;
    }
    text.clear();
    char buf[4096];
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof buf)) > 0) {
        text.append(buf, static_cast<size_t>(n));
        if (text.size() > (1u << 20)) {   // no config file is a megabyte
            ::close(fd);
            errno = EFBIG;
            return false;
        }
    }
    ::close(fd);
    return n == 0;
}
// fsync a directory so a create or rename in it survives a power loss.
// Best effort: a failure here is not worth refusing the save over.
void syncDir(const std::string& dir) {
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    ::fsync(fd);
    ::close(fd);
}

} // namespace

bool Config::loadOrBootstrap() {
    const Config d(dir_);   // the built-in defaults
    std::error_code ec;
    const fs::path widgetsDir = fs::path(dir_) / "widgets";
    fs::create_directories(widgetsDir, ec);
    if (ec) {
        logf("config: cannot create %s: %s", widgetsDir.c_str(), ec.message().c_str());
        return false;
    }
    const fs::path global = fs::path(dir_) / "fbtop.toml";
    // The starter widgets go in BEFORE fbtop.toml: fbtop.toml's presence is
    // what marks the bootstrap done, so an interrupted first run (power cut,
    // full disk) is simply redone at the next start. createOnly keeps any
    // widget file the operator already has.
    if (!fs::exists(global, ec) && !fs::is_symlink(global, ec)) {
        writeWidgetFile(widgetsDir / "cpu.toml", "cpu", {0, 0, 7, 4}, 0, true);
        writeWidgetFile(widgetsDir / "mem.toml", "mem", {8, 0, 7, 4}, 1, true);
    }
    // Create the default only if nothing (not even a dangling symlink) is
    // there. It is written to a fresh temp file (mkostemp: O_EXCL, so a planted
    // name cannot be written through), synced, and then link()ed into place.
    // link() never replaces an existing name and never follows a symlink at
    // the target, so fbtop.toml only ever appears complete: a crash or power
    // loss mid-write leaves no fbtop.toml, and the next start bootstraps again.
    // (Creating fbtop.toml itself and writing into it left a partial file that
    // marked the bootstrap done.)
    std::string gtmp = global.string() + ".XXXXXX";
    const bool needGlobal = !fs::exists(global, ec) && !fs::is_symlink(global, ec);
    if (const int gfd = needGlobal ? ::mkostemp(gtmp.data(), O_CLOEXEC) : -1; gfd >= 0) {
        ::fchmod(gfd, 0644);
        FILE* f = ::fdopen(gfd, "w");
        if (!f) {
            ::close(gfd);
            ::unlink(gtmp.c_str());
            logf("config: cannot write %s", global.c_str());
            return false;
        }
        const int wrote = std::fprintf(f,
                     "# fbtop global configuration\n"
                     "[general]\n"
                     "# dashboard sample/redraw interval in ms (higher = less CPU)\n"
                     "refresh_ms = %d\n"
                     "# corner label; \"hostname\" for this host, or any text\n"
                     "watermark = \"\"\n"
                     "# watermark position: {top,bottom}-{left,right,center}\n"
                     "watermark_pos = \"bottom-right\"\n\n"
                     "[grid]\ncell = %d\n\n"
                     "[security]\n"
                     "# who to authenticate as when unlocking privileged actions.\n"
                     "# \"auto\" uses $SUDO_USER when set, otherwise root (so under the\n"
                     "# service, root); or set a specific account name (e.g. \"root\").\n"
                     "user = \"%s\"\n"
                     "# the unlock lasts this many seconds, then relocks\n"
                     "relock_seconds = %d\n\n"
                     "[input]\nlayout = \"%s\"\n"
                     "# hide the mouse pointer after this many idle seconds (0 = never)\n"
                     "cursor_hide_seconds = %d\n\n"
                     "[display]\n"
                     "# console resolution: \"\" uses the monitor's preferred mode;\n"
                     "# set e.g. \"1440x900\" (or \"1440x900@60\") to pin one the\n"
                     "# monitor offers\n"
                     "mode = \"\"\n",
                     d.refreshMs_, d.cellPx_, d.unlockUser_.c_str(), d.relockSeconds_,
                     d.kbLayout_.c_str(), d.cursorHideSec_);
        // Catch a full/erroring filesystem now rather than ship a truncated
        // global config that a later run would parse as authoritative. The
        // partial file is ours (O_EXCL above), so remove it: left in place,
        // every later start skipped the bootstrap and trusted the fragment.
        const bool flushed = wrote >= 0 && std::fflush(f) == 0 && ::fsync(gfd) == 0;
        if (std::fclose(f) != 0 || !flushed) {
            logf("config: failed writing defaults to %s: %s", global.c_str(),
                 std::strerror(errno));
            ::unlink(gtmp.c_str());
            return false;
        }
        const bool linked = ::link(gtmp.c_str(), global.c_str()) == 0;
        const int linkErr = errno;
        ::unlink(gtmp.c_str());
        if (!linked && linkErr != EEXIST) {   // EEXIST: one appeared meanwhile, use it
            logf("config: cannot create %s: %s", global.c_str(), std::strerror(linkErr));
            return false;
        }
        syncDir(dir_);
        if (linked) logf("config: bootstrapped defaults in %s", dir_.c_str());
    } else if (needGlobal) {
        logf("config: cannot create a temp file in %s: %s", dir_.c_str(),
             std::strerror(errno));
        return false;
    }
    std::string gtext;
    struct stat gst{};
    bool gLink = false;
    std::optional<TomlLite> t;
    if (readRegular(global.string(), gtext, gst, gLink))
        t = TomlLite::parse(gtext, global.string());
    else
        logf("config: cannot read %s: %s", global.c_str(), std::strerror(errno));
    if (!t && loaded_) {
        // A reload must not swap a working config for the built-in defaults
        // because of a typo: keep running on the last good one, untouched.
        logf("config: %s unreadable or malformed, reload skipped", global.c_str());
        return false;
    }
    // Start every (re)load from the built-in defaults, and only now that the
    // new file has parsed. A reload used to parse with the current values as
    // the fallbacks, so deleting a key kept its old value, [security].user
    // included.
    cellPx_ = d.cellPx_;
    unlockUser_ = d.unlockUser_;
    relockSeconds_ = d.relockSeconds_;
    kbLayout_ = d.kbLayout_;
    cursorHideSec_ = d.cursorHideSec_;
    refreshMs_ = d.refreshMs_;
    watermark_ = d.watermark_;
    watermarkPos_ = d.watermarkPos_;
    displayMode_ = d.displayMode_;
    if (t) {
        cellPx_ = t->getIntIn("grid", "cell", cellPx_, 1, 4096);   // Shell clamps further
        // [security].user names the account PAM authenticates against to unlock
        // the root terminal and deliver signals; relock_seconds bounds that
        // window. Honour them ONLY if the global config and its directory are
        // root/daemon-owned and not writable by others, otherwise a user who
        // can edit fbtop.toml could set user="<their own account>" and unlock
        // with their own password. The widget guard already refuses
        // to trust a writable config dir; the file that picks the unlock identity
        // must not be trusted more loosely than the widgets it sits beside.
        const uid_t me = geteuid();
        if (!gLink && !statUnsafe(gst, me) && !pathUnsafe(dir_.c_str(), me)) {
            unlockUser_ = t->getString("security", "user", unlockUser_);
            relockSeconds_ = t->getIntIn("security", "relock_seconds", relockSeconds_,
                                         0, 86400);
        } else {
            logf("config: %s is a symlink, or it or %s is writable by a non-owner; "
                 "ignoring [security] and using built-in defaults (unlock user=%s) "
                 "so the unlock account cannot be hijacked",
                 global.c_str(), dir_.c_str(), unlockUser_.c_str());
        }
        kbLayout_ = t->getString("input", "layout", kbLayout_);
        // 0 = never hide. A day is the ceiling: main multiplies by 1000, and a
        // larger value overflowed int and hid the pointer after one tick.
        cursorHideSec_ = t->getIntIn("input", "cursor_hide_seconds", cursorHideSec_,
                                     0, 86400);
        refreshMs_ = t->getIntIn("general", "refresh_ms", refreshMs_, 100, 60000);
        watermark_ = t->getString("general", "watermark", "");
        if (watermark_ == "hostname" || watermark_ == "auto") {
            char host[256] = {};
            if (gethostname(host, sizeof host - 1) == 0) watermark_ = host;
        }
        watermarkPos_ = t->getString("general", "watermark_pos", watermarkPos_);
        displayMode_ = t->getString("display", "mode", "");
    }
    loaded_ = true;
    logf("config: %s loaded, cell=%dpx, unlock user=%s, relock=%ds, layout=%s",
         dir_.c_str(), cellPx_, unlockUser_.c_str(), relockSeconds_,
         kbLayout_.c_str());
    return true;
}

bool Config::hasWidgetFiles() const {
    std::error_code ec;
    for (fs::directory_iterator it(fs::path(dir_) / "widgets", ec), end; !ec && it != end;
         it.increment(ec))
        // What instantiate() would at least consider: a regular file, not a
        // symlink or a directory. (A file that then fails to parse still
        // passes; the start after that is paced by the exit delay.)
        if (it->path().extension() == ".toml" && it->symlink_status(ec).type() ==
                                                     fs::file_type::regular)
            return true;
    return false;
}

std::vector<std::unique_ptr<Widget>> Config::instantiate() const {
    std::vector<std::unique_ptr<Widget>> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fs::path(dir_) / "widgets", ec)) {
        if (e.path().extension() != ".toml") continue;
        // Read once and parse those bytes only: the type that decides whether
        // the file is trusted to run code is the type that gets instantiated.
        std::string text;
        struct stat fst{};
        bool viaLink = false;
        if (!readRegular(e.path().string(), text, fst, viaLink)) {
            logf("config: skipping %s: %s", e.path().c_str(),
                 errno == EINVAL ? "not a regular file" : std::strerror(errno));
            continue;
        }
        const auto t = TomlLite::parse(text, e.path().string());
        if (!t) {
            logf("config: skipping malformed %s", e.path().c_str());
            continue;
        }
        const std::string type = t->getString("", "type");
        if (viaLink && (type == "exec" || type == "terminal")) {
            logf("config: refusing %s, a widget that runs code must be a regular "
                 "file, not a symlink (its target may sit in a directory someone "
                 "else can write)", e.path().filename().c_str());
            continue;
        }
        // A widget that executes code (exec command, terminal shell/command)
        // must not be writable, nor plantable, by anyone but the daemon:
        // whoever can write (or create) the TOML gets code execution as the
        // (root) daemon. Both the file AND its directory must be safe, because a
        // writable directory lets an attacker drop a file they own (which is not
        // group/world-writable and so would pass a file-only check) or replace
        // the real one. "Safe" = owned by root or by the daemon itself, and not
        // group/world-writable.
        if (type == "exec" || type == "terminal") {
            const uid_t me = geteuid();
            if (statUnsafe(fst, me)) {   // the fd that was read, not a re-stat
                logf("config: refusing %s widget %s, file must be owned by root "
                     "or the daemon and not group/world-writable (it runs code as "
                     "the daemon)", type.c_str(), e.path().filename().c_str());
                continue;
            }
            const std::string parent = e.path().parent_path().string();
            if (pathUnsafe(parent.c_str(), me)) {
                logf("config: refusing %s widget %s, its directory %s is "
                     "group/world-writable or not owned by root/the daemon; "
                     "anyone who can write it gets code execution as the daemon",
                     type.c_str(), e.path().filename().c_str(), parent.c_str());
                continue;
            }
        }
        auto w = makeWidget(type);
        if (!w) {
            logf("config: %s: unknown widget type '%s', skipped",
                 e.path().c_str(), type.c_str());
            continue;
        }
        // Bounded before narrowing; Shell clamps the placement to the grid. z
        // is capped far below INT_MAX so the stacking counter (++maxZ_ on load
        // and on every raise) cannot overflow.
        constexpr long kCells = 10000, kMaxZ = 1000000;
        w->grid = {t->getIntIn("grid", "x", 0, 0, kCells),
                   t->getIntIn("grid", "y", 0, 0, kCells),
                   t->getIntIn("grid", "w", 6, 1, kCells),
                   t->getIntIn("grid", "h", 4, 1, kCells)};
        w->z = t->getIntIn("grid", "z", -1, -1, kMaxZ);  // -1 → assigned at load
        w->title = t->getString("", "title", "");   // optional top-level override
        w->configure(*t);
        w->file = e.path().string();
        // Everything but the placement: a reload keeps a live terminal only if
        // this is unchanged, so editing its command or shell takes effect. It
        // is built from the parsed values, not the text, so a layout save
        // (which may add a [grid] block) or an edited comment or blank line
        // does not count as a change.
        w->settings = t->canonical("grid");
        logf("config: widget %s at (%d,%d %dx%d) from %s", type.c_str(),
             w->grid.x, w->grid.y, w->grid.w, w->grid.h, e.path().filename().c_str());
        out.push_back(std::move(w));
    }
    return out;
}

bool Config::saveWidget(const Widget& w) const {
    return writeWidgetFile(w.file, w.type(), w.grid, w.z);
}

// Rewrites only the [grid] placement (x/y/w/h/z), preserving type and any
// widget-specific sections ([exec]/[terminal]/[sensors]/...). Creates a fresh
// file when none exists (bootstrap); with createOnly, a file that does exist
// (or anything else at that path) is left alone.
//
// The daemon is root, so this write is the dangerous part of a layout save.
// It refuses an untrusted directory outright, never follows a symlink (reading
// the old file or creating the temp file), keeps the old file's owner and
// mode, and checks that the new text parses back to the intended placement
// before it replaces anything.
bool Config::writeWidgetFile(const std::string& path, const std::string& type,
                             GridRect g, int z, bool createOnly) const {
    const std::string dir = fs::path(path).parent_path().string();
    if (pathUnsafe(dir.c_str(), geteuid())) {
        logf("config: not saving %s: %s is group/world-writable or not owned by "
             "root/the daemon, and a root write there could be redirected",
             path.c_str(), dir.c_str());
        return false;
    }
    char grid[160];
    std::snprintf(grid, sizeof grid, "x = %d\ny = %d\nw = %d\nh = %d\nz = %d\n",
                  g.x, g.y, g.w, g.h, z);

    std::string old;
    struct stat ost{};
    bool viaLink = false;
    const bool exists = readRegular(path, old, ost, viaLink);
    if (createOnly && (exists || viaLink || errno != ENOENT)) {
        logf("config: %s is already there, left as it is", path.c_str());
        return false;
    }
    if (!exists && errno != ENOENT) {
        logf("config: not saving %s: %s", path.c_str(),
             errno == EINVAL ? "not a regular file" : std::strerror(errno));
        return false;
    }
    // A layout save of a widget whose file was deleted since the last load
    // re-created it as a stub (type and [grid] only; an exec widget without
    // its cmd), while INSTALL.md says deleting the file removes the widget.
    // Only the bootstrap creates widget files.
    if (!exists && !viaLink && !createOnly) {
        logf("config: not saving %s: the file was removed; `systemctl reload fbtop` "
             "drops the widget", path.c_str());
        return false;
    }
    if (viaLink) {   // the rename would replace the link, not its target
        logf("config: not saving %s: it is a symlink; edit the placement in its "
             "target by hand", path.c_str());
        return false;
    }
    const std::string out =
        exists && !old.empty()
            ? parse::rewriteGrid(old, grid)
            : "# fbtop widget instance\ntype = \"" + type + "\"\n\n[grid]\n" + grid;

    // Never write a file the next load would reject or misread.
    const auto chk = TomlLite::parse(out, path + " (pending save)");
    if (!chk || chk->getInt("grid", "x", -1) != g.x || chk->getInt("grid", "y", -1) != g.y ||
        chk->getInt("grid", "w", -1) != g.w || chk->getInt("grid", "h", -1) != g.h ||
        chk->getInt("grid", "z", -1) != z) {
        logf("config: not saving %s: could not rewrite its [grid] safely, edit the "
             "placement by hand", path.c_str());
        return false;
    }

    // Write to a fresh sibling temp file and rename over the target: a
    // same-directory rename is atomic, so a reader sees only the old or the
    // complete new file. mkstemp creates it O_EXCL, so a name planted in
    // advance (a symlink to /etc/shadow, say) cannot be written through. Its
    // name does not end in .toml, so a crash never leaves a
    // half-written widget that loads.
    std::string tmp = path + ".XXXXXX";
    const int fd = ::mkostemp(tmp.data(), O_CLOEXEC);
    if (fd < 0) {
        logf("config: cannot create a temp file next to %s: %s", path.c_str(),
             std::strerror(errno));
        return false;
    }
    bool ok = ::fchmod(fd, exists ? (ost.st_mode & 07777) : 0644) == 0;
    if (ok && exists && (ost.st_uid != geteuid() || ost.st_gid != getegid()))
        ok = ::fchown(fd, ost.st_uid, ost.st_gid) == 0;
    for (size_t off = 0; ok && off < out.size();) {
        const ssize_t n = ::write(fd, out.data() + off, out.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = false;
        else off += static_cast<size_t>(n);
    }
    // The bootstrap fsyncs (it runs once, at startup). A layout save does not:
    // it runs on the event loop, and an fsync under write load (a backup, a
    // RAID resync) or on a hung disk would freeze input, repaint and VT
    // switching. The cost is that a power loss right after a save can, on
    // XFS, leave the widget file empty; the rename itself is still atomic
    // for readers.
    if (ok && createOnly && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        logf("config: failed writing %s: %s", tmp.c_str(), std::strerror(errno));
        ::unlink(tmp.c_str());
        return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        logf("config: cannot replace %s", path.c_str());
        ::unlink(tmp.c_str());
        return false;
    }
    if (createOnly) syncDir(dir);   // bootstrap only, see above
    return true;
}
