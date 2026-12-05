#include "widgets/Widgets.h"

#include <dirent.h>
#include <fnmatch.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string_view>

#include "util/Log.h"
#include "util/Parse.h"   // parse::unescapeMount, parse::utf8 (unit-tested)

namespace {
// Seconds elapsed since the previous call that updated `last`; 0 on the first
// call (no baseline yet). Rate widgets divide by this instead of assuming a
// fixed 1 s refresh, so throughput/busy figures stay correct at any refresh_ms
// and are robust to scheduling jitter.
double secsSince(std::chrono::steady_clock::time_point& last) {
    const auto now = std::chrono::steady_clock::now();
    double s = 0.0;
    if (last.time_since_epoch().count() != 0)
        s = std::chrono::duration<double>(now - last).count();
    last = now;
    return s;
}

} // namespace

#ifdef FBTOP_HAVE_LIBTSM
#include "widgets/Terminal.h"
#endif

std::unique_ptr<Widget> makeWidget(std::string_view type) {
    if (type == "cpu") return std::make_unique<CpuWidget>();
    if (type == "mem") return std::make_unique<MemWidget>();
    if (type == "disks") return std::make_unique<DisksWidget>();
    if (type == "net") return std::make_unique<NetWidget>();
    if (type == "top") return std::make_unique<TopWidget>();
    if (type == "exec") return std::make_unique<ExecWidget>();
    if (type == "sensors") return std::make_unique<SensorsWidget>();
    if (type == "terminal") {
#ifdef FBTOP_HAVE_LIBTSM
        return std::make_unique<TerminalWidget>();
#else
        logf("config: 'terminal' widget needs libtsm (not built in), skipped");
        return nullptr;
#endif
    }
    return nullptr;
}

std::string humanBytes(double b) {
    char out[32];
    if (b >= 1024.0 * 1024 * 1024)
        std::snprintf(out, sizeof out, "%.1fG", b / (1024.0 * 1024 * 1024));
    else if (b >= 1024.0 * 1024)
        std::snprintf(out, sizeof out, "%.1fM", b / (1024.0 * 1024));
    else if (b >= 1024.0)
        std::snprintf(out, sizeof out, "%.0fK", b / 1024.0);
    else
        std::snprintf(out, sizeof out, "%.0fB", b);
    return out;
}

Rect listRowRect(const Theme& t, Rect box, int index) {
    const int rowH = t.rowPx + 10;
    return {box.x, box.y + t.labelPx + 16 + index * rowH, box.w, rowH};
}

void drawListPanel(DrawCtx ctx, Rect box, const std::string& title,
                   const std::vector<ListRow>& rows) {
    Canvas& c = ctx.canvas;
    const Theme& t = ctx.theme;
    c.fill(box, t.panelBg);
    c.frame(box, t.panelBorder);
    ctx.text.draw(c, box.x + 10, box.y + t.labelPx + 6, t.labelPx, t.textDim, title);

    const int charW = std::max(1, ctx.text.measure(t.rowPx, "M"));
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        const ListRow& row = rows[i];
        const Rect rr = listRowRect(t, box, i);
        const int y = rr.y;
        if (y + rr.h > box.y + box.h - 4) break;
        const int baseline = y + t.rowPx;
        const int rightW = ctx.text.measure(t.rowPx, row.right);
        // Left text gets ~45% of the width, truncated to whole characters.
        const int leftMaxPx = box.w * 45 / 100 - 14;
        std::string left = row.left;
        if (static_cast<long long>(parse::utf8Glyphs(left)) * charW > leftMaxPx)
            left.resize(parse::utf8Prefix(left, static_cast<std::size_t>(std::max(1, leftMaxPx / charW)),
                                   std::string::npos));
        ctx.text.draw(c, box.x + 10, baseline, t.rowPx, t.textPrimary, left);
        if (row.frac >= 0) {
            const int barX = box.x + box.w * 45 / 100;
            const int barW = box.w - (barX - box.x) - rightW - 24;
            if (barW > 12) {
                const float f = std::clamp(row.frac, 0.0f, 1.0f);
                c.fill({barX, y + 3, barW, t.rowPx}, t.sparkBg);
                c.fill({barX, y + 3, static_cast<int>(f * barW), t.rowPx},
                       t.levelColor(f));
            }
        }
        ctx.text.draw(c, box.x + box.w - rightW - 12, baseline, t.rowPx,
                      t.textDim, row.right);
    }
}

void drawPercentPanel(DrawCtx ctx, Rect box, const std::string& title,
                      const History& hist, const std::string& valueText,
                      bool blink, uint32_t barColorOverride) {
    Canvas& c = ctx.canvas;
    const Theme& t = ctx.theme;
    c.fill(box, t.panelBg);
    c.frame(box, t.panelBorder);

    const int headerH = t.labelPx + 14;
    ctx.text.draw(c, box.x + 10, box.y + t.labelPx + 6, t.labelPx, t.textDim, title);
    const float cur = hist.current();
    const int vw = ctx.text.measure(t.valuePx, valueText);
    ctx.text.draw(c, box.x + box.w - vw - 12, box.y + t.valuePx,
                  t.valuePx, t.textPrimary, valueText);
    c.fill({box.x + box.w - 16, box.y + 6, 8, 8}, blink ? t.accent : t.panelBg);

    const auto ordered = hist.ordered();
    c.sparkline({box.x + 8, box.y + headerH + t.valuePx - t.labelPx, box.w - 16,
                 box.h - headerH - t.valuePx + t.labelPx - 40},
                ordered, t.accent, t.sparkBg);

    const int barW = static_cast<int>(std::clamp(cur, 0.0f, 1.0f) * (box.w - 16));
    c.fill({box.x + 8, box.y + box.h - 32, box.w - 16, 24}, t.sparkBg);
    c.fill({box.x + 8, box.y + box.h - 32, barW, 24},
           barColorOverride ? barColorOverride : t.levelColor(cur));
}

void CpuWidget::tick() {
    FILE* f = std::fopen("/proc/stat", "re");
    if (!f) return;
    unsigned long long v[8] = {};
    const int n = std::fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                              &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    std::fclose(f);
    if (n < 8) return;
    unsigned long long total = 0;
    for (auto x : v) total += x;
    const unsigned long long idle = v[3] + v[4];
    // The kernel documents iowait as able to go backwards, so idle (idle +
    // iowait) can shrink between samples. An unsigned subtraction then wrapped
    // to ~1.8e19, the history got a huge negative value, and the bar width cast
    // was undefined behaviour (UBSan-confirmed). Skip
    // such a sample and re-baseline, as the net/disk/top samplers already do.
    const bool sane = total >= prevTotal_ && idle >= prevIdle_;
    const auto dTotal = total - prevTotal_;
    const auto dIdle = idle - prevIdle_;
    prevTotal_ = total;
    prevIdle_ = idle;
    if (sane && dTotal > 0 && dIdle <= dTotal)
        hist_.push(1.0f - static_cast<float>(dIdle) / static_cast<float>(dTotal));
    blink_ = !blink_;
}

void CpuWidget::draw(DrawCtx ctx, Rect px) const {
    char val[16];
    std::snprintf(val, sizeof val, "%3.0f%%", hist_.current() * 100.0f);
    drawPercentPanel(ctx, px, titleOr("CPU"), hist_, val, blink_);
}

void MemWidget::tick() {
    FILE* f = std::fopen("/proc/meminfo", "re");
    if (!f) return;
    unsigned long long totalKb = 0, availKb = 0;
    char line[128];
    while (std::fgets(line, sizeof line, f) && (!totalKb || !availKb)) {
        std::sscanf(line, "MemTotal: %llu kB", &totalKb);
        std::sscanf(line, "MemAvailable: %llu kB", &availKb);
    }
    std::fclose(f);
    if (!totalKb) return;
    totalGiB_ = totalKb / (1024.0 * 1024.0);
    usedGiB_ = (totalKb - availKb) / (1024.0 * 1024.0);
    hist_.push(1.0f - static_cast<float>(availKb) / static_cast<float>(totalKb));
    blink_ = !blink_;
}

void MemWidget::draw(DrawCtx ctx, Rect px) const {
    char val[48];
    std::snprintf(val, sizeof val, "%.1f/%.1fG", usedGiB_, totalGiB_);
    drawPercentPanel(ctx, px, titleOr("MEM"), hist_, val, blink_);
}

// ---------------------------------------------------------------- DisksWidget

namespace {

bool realFs(const std::string& fstype) {
    static const std::set<std::string> kReal = {"ext4", "ext3", "ext2", "xfs",
                                               "btrfs", "vfat", "exfat", "f2fs",
                                               "zfs"};
    return kReal.contains(fstype);
}

// Patterns are glob (fnmatch): a bare name is exact, "*" / "?" wildcard, so
// substring is "*foo*" and prefix "foo*".
bool matchAny(const std::string& name, const std::vector<std::string>& pats) {
    for (const std::string& p : pats)
        if (fnmatch(p.c_str(), name.c_str(), 0) == 0) return true;
    return false;
}

// name passes if it matches no hide pattern, and (include empty OR it matches
// an include pattern).
bool passes(const std::string& name, const std::vector<std::string>& include,
            const std::vector<std::string>& hide) {
    if (matchAny(name, hide)) return false;
    return include.empty() || matchAny(name, include);
}

} // namespace

void DisksWidget::configure(const TomlLite& t) {
    include_ = t.getStringList("disks", "mounts");
    hide_ = t.getStringList("disks", "hide");
}

void DisksWidget::tick() {
    mounts_.clear();
    std::set<std::string> seen;
    if (FILE* f = std::fopen("/proc/mounts", "re")) {
        char dev[256], mnt[256], fst[64];
        while (std::fscanf(f, "%255s %255s %63s %*[^\n]", dev, mnt, fst) == 3) {
            // Filter before de-duplicating: one device mounted twice (bind
            // mounts, btrfs subvolumes) used to be claimed by whichever mount
            // came first, even one the filter then rejected, so the wanted
            // mount never appeared.
            if (!realFs(fst)) continue;
            const std::string mp = parse::unescapeMount(mnt);
            // Likewise, a device counts as seen only once one of its mounts
            // could actually be measured, so a failing path does not hide a
            // later mount of the same device that works.
            if (!passes(mp, include_, hide_) || seen.contains(dev)) continue;
            struct statvfs sv{};
            if (statvfs(mp.c_str(), &sv) != 0 || sv.f_blocks == 0) continue;
            seen.insert(dev);
            Mount m;
            m.mnt = mp;
            // As df computes Use%: used / (used + available to users). The
            // blocks reserved for root count as neither, so an empty ext4
            // reads 0%, not the ~5% that 1 - bavail/blocks showed.
            const double usedBlk = static_cast<double>(sv.f_blocks - std::min(sv.f_bfree, sv.f_blocks));
            const double denom = usedBlk + static_cast<double>(sv.f_bavail);
            m.used = denom > 0 ? static_cast<float>(usedBlk / denom) : 0.0f;
            m.totGiB = static_cast<double>(sv.f_blocks) * sv.f_frsize /
                       (1024.0 * 1024 * 1024);
            mounts_.push_back(std::move(m));
        }
        std::fclose(f);
    }
    // Busiest whole-disk I/O over the last interval (diskstats io_ticks, ms),
    // as a fraction of the actual elapsed time.
    const double secs = secsSince(lastTick_);
    float maxBusy = 0;
    // Rebuilt every sample, so a device that is gone is forgotten instead of
    // kept for the life of the process.
    std::map<std::string, unsigned long long> ioTicks;
    if (FILE* f = std::fopen("/proc/diskstats", "re")) {
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            char name[64];
            unsigned long long fields[11] = {};
            if (std::sscanf(line, "%*d %*d %63s %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                            name, &fields[0], &fields[1], &fields[2], &fields[3],
                            &fields[4], &fields[5], &fields[6], &fields[7],
                            &fields[8], &fields[9]) < 11)
                continue;
            const std::string n = name;
            if (!parse::wholeDisk(n)) continue;
            const unsigned long long ticks = fields[9];  // io_ticks (ms)
            if (auto it = prevIoTicks_.find(n); it != prevIoTicks_.end() && secs > 0) {
                // Guard a backwards counter (device reset/recreated with the same
                // name) the same way NetWidget does, an unsigned wrap would pin
                // busy at 100% for a sample.
                const double dms = ticks >= it->second
                                       ? static_cast<double>(ticks - it->second)
                                       : 0.0;
                maxBusy = std::max(maxBusy, static_cast<float>(dms / 1000.0 / secs));
            }
            ioTicks[n] = ticks;
        }
        std::fclose(f);
    }
    prevIoTicks_ = std::move(ioTicks);
    ioBusy_ = std::clamp(maxBusy, 0.0f, 1.0f);
}

void DisksWidget::draw(DrawCtx ctx, Rect px) const {
    std::vector<ListRow> rows;
    for (const Mount& m : mounts_) {
        char right[48];
        std::snprintf(right, sizeof right, "%3.0f%% of %s", m.used * 100.0,
                      humanBytes(m.totGiB * 1024.0 * 1024 * 1024).c_str());
        rows.push_back({m.mnt, right, m.used});
    }
    char io[16];
    std::snprintf(io, sizeof io, "%3.0f%%", ioBusy_ * 100.0);
    rows.push_back({"[io activity]", io, ioBusy_});
    drawListPanel(ctx, px, titleOr("DISKS"), rows);
}

// ------------------------------------------------------------------ NetWidget

void NetWidget::configure(const TomlLite& t) {
    include_ = t.getStringList("net", "interfaces");
    hide_ = t.getStringList("net", "hide");
}

void NetWidget::tick() {
    rates_.clear();
    const double secs = secsSince(lastTick_);
    double rxTot = 0, txTot = 0;
    // Rebuilt every sample: on a container host short-lived veths used to
    // accumulate here forever, and a name that came back after a while was
    // compared with its stale counters, so the whole absence's traffic counted
    // as one sample's rate and set the graph scale for a minute.
    std::map<std::string, std::pair<unsigned long long, unsigned long long>> cur;
    if (FILE* f = std::fopen("/proc/net/dev", "re")) {
        char line[512];
        // Skip the two header lines; bail if the file is unexpectedly short.
        if (!std::fgets(line, sizeof line, f) || !std::fgets(line, sizeof line, f)) {
            std::fclose(f);
            return;
        }
        while (std::fgets(line, sizeof line, f)) {
            char name[64];
            unsigned long long rx = 0, tx = 0;
            if (std::sscanf(line, " %63[^:]: %llu %*u %*u %*u %*u %*u %*u %*u %llu",
                            name, &rx, &tx) != 3)
                continue;
            const std::string n = name;
            if (n == "lo") continue;
            const bool show = passes(n, include_, hide_);
            if (auto it = prev_.find(n); it != prev_.end() && secs > 0) {
                // rx/tx are unsigned: a counter that went BACKWARDS (iface
                // down/up, driver reset, netns move, stats clear) would wrap the
                // subtraction to ~2^64 and pin the auto-scale at an absurd rate.
                // Treat a backwards counter as no delta; prev_ re-baselines below.
                // Divide by real elapsed seconds so the rate is correct at any
                // refresh_ms.
                const double drx = rx >= it->second.first
                                       ? (rx - it->second.first) / secs
                                       : 0.0;
                const double dtx = tx >= it->second.second
                                       ? (tx - it->second.second) / secs
                                       : 0.0;
                if (show) {
                    if (drx > 0 || dtx > 0 || rx > 0) rates_.push_back({n, drx, dtx});
                    rxTot += drx;
                    txTot += dtx;
                }
            }
            cur[n] = {rx, tx};
        }
        std::fclose(f);
    }
    prev_ = std::move(cur);
    rxHist_.push(rxTot);
    txHist_.push(txTot);
}

void NetWidget::draw(DrawCtx ctx, Rect px) const {
    Canvas& c = ctx.canvas;
    const Theme& t = ctx.theme;
    c.fill(px, t.panelBg);
    c.frame(px, t.panelBorder);
    ctx.text.draw(c, px.x + 10, px.y + t.labelPx + 6, t.labelPx, t.textDim,
                  titleOr("NET"));

    // Two auto-scaled sparklines: rx (accent) over tx (good).
    const auto rx = rxHist_.ordered();
    const auto tx = txHist_.ordered();
    double maxRate = 1024.0;  // 1 KiB/s floor so idle links don't show noise
    for (double v : rx) maxRate = std::max(maxRate, v);
    for (double v : tx) maxRate = std::max(maxRate, v);
    std::array<float, 60> rxN{}, txN{};
    for (size_t i = 0; i < rx.size(); ++i) {
        rxN[i] = static_cast<float>(rx[i] / maxRate);
        txN[i] = static_cast<float>(tx[i] / maxRate);
    }
    const int sparkH = (px.h - t.labelPx - 20) * 2 / 5;
    const int sparkY = px.y + t.labelPx + 14;
    c.sparkline({px.x + 8, sparkY, px.w - 16, sparkH}, rxN, t.accent, t.sparkBg);
    c.sparkline({px.x + 8, sparkY + sparkH + 4, px.w - 16, sparkH}, txN, t.good,
                t.sparkBg);

    char scale[64];
    std::snprintf(scale, sizeof scale, "scale %s/s", humanBytes(maxRate).c_str());
    ctx.text.draw(c, px.x + 10, sparkY + 2 * sparkH + t.rowPx + 8, t.rowPx,
                  t.textDim, scale);
    int y = sparkY + 2 * sparkH + t.rowPx + 12;
    for (const IfRate& r : rates_) {
        if (y + t.rowPx + 6 > px.y + px.h - 4) break;
        char row[96];
        std::snprintf(row, sizeof row, "%-8s rx %8s/s tx %8s/s", r.name.c_str(),
                      humanBytes(r.rx).c_str(), humanBytes(r.tx).c_str());
        ctx.text.draw(c, px.x + 10, y + t.rowPx, t.rowPx, t.textPrimary, row);
        y += t.rowPx + 6;
    }
}

// ------------------------------------------------------------------ TopWidget

TopWidget::TopWidget() {
    nCpu_ = std::max(1L, sysconf(_SC_NPROCESSORS_ONLN));
    pageKiB_ = sysconf(_SC_PAGESIZE) / 1024;
}

void TopWidget::configure(const TomlLite& t) {
    hideKernel_ = t.getString("top", "hide_kernel", "true") != "false";
    only_ = t.getStringList("top", "only");   // track only these process names
    hide_ = t.getStringList("top", "hide");   // exclude these process names
}

void TopWidget::tick() {
    unsigned long long total = 0;
    if (FILE* f = std::fopen("/proc/stat", "re")) {
        unsigned long long v[8] = {};
        if (std::fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0],
                        &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8)
            for (auto x : v) total += x;
        std::fclose(f);
    }
    const unsigned long long dTotal = total - prevTotal_;
    prevTotal_ = total;

    std::vector<Proc> procs;
    std::map<int, std::pair<unsigned long long, unsigned long long>> jiffies;
    DIR* d = opendir("/proc");
    if (!d) return;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        const int pid = std::atoi(e->d_name);
        char path[64], buf[512];
        std::snprintf(path, sizeof path, "/proc/%d/stat", pid);
        FILE* f = std::fopen(path, "re");
        if (!f) continue;
        const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
        std::fclose(f);
        buf[n] = '\0';
        // comm is parenthesized and may contain anything: scan to the LAST ')'.
        const char* open = std::strchr(buf, '(');
        const char* close = std::strrchr(buf, ')');
        if (!open || !close || close < open) continue;
        Proc p;
        p.pid = pid;
        p.comm.assign(open + 1, close);
        p.startTime = parse::statStartTime(std::string_view(buf, n));
        // Fields after ')': state(3) flags=9 ... utime=14 stime=15 ... rss=24.
        unsigned long long ut = 0, st = 0, flags = 0;
        long long rssPages = 0;
        // Bound the walk to the buffer: if ')' were the very last byte read,
        // close + 2 would point past the NUL terminator.
        // comm is capped at 16 bytes so this is unreachable in practice, but the
        // guard makes the read provably in-bounds.
        const char* s = close + 2;
        const char* const bufEnd = buf + n;
        int field = 3;
        for (const char* tok = s; tok < bufEnd && *tok && field <= 24; ++field) {
            while (*tok == ' ') ++tok;
            if (field == 9) flags = std::strtoull(tok, nullptr, 10);
            else if (field == 14) ut = std::strtoull(tok, nullptr, 10);
            else if (field == 15) st = std::strtoull(tok, nullptr, 10);
            else if (field == 24) rssPages = std::strtoll(tok, nullptr, 10);
            while (*tok && *tok != ' ') ++tok;
        }
        // PF_KTHREAD (0x00200000) marks kernel threads ([kworker], etc.).
        if (hideKernel_ && (flags & 0x00200000ULL)) continue;
        if (!passes(p.comm, only_, hide_)) continue;   // by process name
        const unsigned long long j = ut + st;
        jiffies[pid] = {j, p.startTime};
        // Only attribute CPU against the SAME process's previous sample: pid
        // and start time together name one process, a pid alone does not once
        // it is reused. A reused pid used to be charged its jiffies minus the
        // old process's (or, when lower, an unsigned wrap). A new process
        // re-baselines; its cpu shows from the next sample.
        if (dTotal > 0)
            if (auto it = prevJiffies_.find(pid);
                it != prevJiffies_.end() && it->second.second == p.startTime &&
                j >= it->second.first)
                p.cpu = static_cast<float>(j - it->second.first) / dTotal * nCpu_ * 100.0f;
        p.rssMiB = static_cast<double>(rssPages) * pageKiB_ / 1024.0;
        procs.push_back(std::move(p));
    }
    closedir(d);
    prevJiffies_ = std::move(jiffies);

    std::sort(procs.begin(), procs.end(),
              [](const Proc& a, const Proc& b) { return a.cpu > b.cpu; });
    if (procs.size() > 16) procs.resize(16);
    top_ = std::move(procs);
}

void TopWidget::draw(DrawCtx ctx, Rect px) const {
    std::vector<ListRow> rows;
    for (const Proc& p : top_) {
        char left[64], right[48];
        std::snprintf(left, sizeof left, "%6d %s", p.pid, p.comm.c_str());
        std::snprintf(right, sizeof right, "%5.1f%% %6.0fM", p.cpu, p.rssMiB);
        rows.push_back({left, right, std::clamp(p.cpu / 100.0f, 0.0f, 1.0f)});
    }
    drawListPanel(ctx, px, titleOr("TOP PROCESSES"), rows);
}

// ----------------------------------------------------------------- ExecWidget

namespace {
// Render variants for exec widgets (render = digital|bar|vu|graph). graph is
// the sparkline panel (drawPercentPanel); these are the rest.
void drawDigital(DrawCtx ctx, Rect box, const std::string& title,
                 const std::string& value, uint32_t color) {
    Canvas& c = ctx.canvas;
    const Theme& t = ctx.theme;
    c.fill(box, t.panelBg);
    c.frame(box, t.panelBorder);
    ctx.text.draw(c, box.x + 10, box.y + t.labelPx + 6, t.labelPx, t.textDim, title);
    const int px = std::min(t.valuePx * 2, box.h / 2);
    const int vw = ctx.text.measure(px, value);
    ctx.text.draw(c, box.x + (box.w - vw) / 2, box.y + box.h / 2 + px / 3, px,
                  color ? color : t.textPrimary, value);
}

void drawBarOnly(DrawCtx ctx, Rect box, const std::string& title, float frac,
                 const std::string& value, uint32_t color) {
    Canvas& c = ctx.canvas;
    const Theme& t = ctx.theme;
    c.fill(box, t.panelBg);
    c.frame(box, t.panelBorder);
    ctx.text.draw(c, box.x + 10, box.y + t.labelPx + 6, t.labelPx, t.textDim, title);
    const int vw = ctx.text.measure(t.valuePx, value);
    ctx.text.draw(c, box.x + box.w - vw - 12, box.y + t.valuePx, t.valuePx,
                  t.textPrimary, value);
    const int bh = 28, by = box.y + box.h - bh - 12;
    c.fill({box.x + 10, by, box.w - 20, bh}, t.sparkBg);
    c.fill({box.x + 10, by, static_cast<int>(std::clamp(frac, 0.0f, 1.0f) * (box.w - 20)), bh},
           color ? color : t.levelColor(frac));
}

void drawVu(DrawCtx ctx, Rect box, const std::string& title, float frac,
            const std::string& value, uint32_t color) {
    Canvas& c = ctx.canvas;
    const Theme& t = ctx.theme;
    c.fill(box, t.panelBg);
    c.frame(box, t.panelBorder);
    ctx.text.draw(c, box.x + 10, box.y + t.labelPx + 6, t.labelPx, t.textDim, title);
    const int vw = ctx.text.measure(t.valuePx, value);
    ctx.text.draw(c, box.x + box.w - vw - 12, box.y + t.valuePx, t.valuePx,
                  t.textPrimary, value);
    // Segmented meter: lit segments up to frac, colored by their own level.
    const int segs = std::max(6, (box.w - 20) / 14);
    const int gap = 3;
    const int segW = (box.w - 20 - gap * (segs - 1)) / segs;
    const int sh = 30, sy = box.y + box.h - sh - 12;
    const int lit = static_cast<int>(std::clamp(frac, 0.0f, 1.0f) * segs + 0.5f);
    for (int i = 0; i < segs; ++i) {
        const int sx = box.x + 10 + i * (segW + gap);
        const float segFrac = static_cast<float>(i + 1) / segs;
        const uint32_t on = color ? color : t.levelColor(segFrac);
        c.fill({sx, sy, segW, sh}, i < lit ? on : t.sparkBg);
    }
}
} // namespace

void ExecWidget::configure(const TomlLite& t) {
    const std::string cmd = t.getString("exec", "cmd");
    // <= 0 means "use the default"; otherwise 100 ms to a day. Bounded before
    // the int conversion, so interval - 100 below cannot overflow.
    const long rawInterval = t.getInt("exec", "interval_ms", 2000);
    const int interval = rawInterval <= 0
                             ? 2000
                             : static_cast<int>(std::clamp(rawInterval, 100L, 86400000L));
    title_ = t.getString("exec", "title", "EXEC");
    unit_ = t.getString("exec", "unit", "");
    render_ = t.getString("exec", "render", "graph");
    max_ = t.getDouble("exec", "max", 0);
    if (!std::isfinite(max_)) max_ = 0;   // nan/inf max would poison the fraction
    // Optional per-widget privilege drop (default: run as the daemon).
    const std::string user = t.getString("exec", "user", "");
    if (cmd.empty()) {
        logf("exec: widget has no [exec].cmd, will render empty");
        return;
    }
    // Timeout defaults to just under the interval so a slow run can't pile up.
    // The title, not the command, identifies the widget in the journal.
    src_.start(cmd, interval, std::max(500, interval - 100), user,
               titleOr(title_.c_str()));   // the title shown on screen names it in logs
    staleAfter_ = std::chrono::milliseconds(std::max(10000LL, 3LL * interval));
    lastGood_ = std::chrono::steady_clock::now();   // grace for the first run
}

void ExecWidget::tick() {
    const ExecSource::Sample s = src_.latest();
    blink_ = !blink_;
    const auto now = std::chrono::steady_clock::now();
    if (!s.ok) {
        // A plugin that starts failing (timeout, crash, empty or unparsable
        // output) used to leave its last good value on screen forever: a
        // hung RAID check kept showing a green OK.
        // After a few intervals with no good sample, say so instead.
        stale_ = now - lastGood_ > staleAfter_;
        return;
    }
    lastGood_ = now;
    stale_ = false;
    lastValue_ = s.value;
    // One short line: a newline is not a line break on a panel (it drew as a
    // replacement glyph), and the drawing is clipped to the widget anyway. The
    // cut keeps whole UTF-8 sequences, and other control characters (a tab
    // from a JSON "\t") become spaces rather than a missing-glyph box.
    const std::string_view line = std::string_view(s.text).substr(0, s.text.find('\n'));
    lastText_.assign(line.substr(0, parse::utf8Prefix(line, std::string::npos, 256)));
    for (char& ch : lastText_)
        if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) ch = ' ';
    lastState_ = s.state;
    float frac;
    if (max_ > 0) frac = static_cast<float>(s.value / max_);
    else if (s.value > 1.0) frac = static_cast<float>(s.value / 100.0);  // assume %
    else frac = static_cast<float>(s.value);
    hist_.push(std::clamp(frac, 0.0f, 1.0f));
}

void ExecWidget::draw(DrawCtx ctx, Rect px) const {
    std::string vtext = lastText_;
    if (stale_) {
        const std::string tt = titleOr(title_.c_str());
        if (render_ == "digital") drawDigital(ctx, px, tt, "no data", ctx.theme.textDim);
        else drawBarOnly(ctx, px, tt, 0.0f, "no data", ctx.theme.textDim);
        return;
    }
    if (vtext.empty()) {
        char buf[48];
        std::snprintf(buf, sizeof buf, "%.2f%s", lastValue_, unit_.c_str());
        vtext = buf;
    }
    uint32_t barColor = 0;  // 0 = auto (level color)
    if (lastState_ == "good" || lastState_ == "ok") barColor = ctx.theme.good;
    else if (lastState_ == "warn" || lastState_ == "warning") barColor = ctx.theme.warn;
    else if (lastState_ == "danger" || lastState_ == "critical" ||
             lastState_ == "crit")
        barColor = ctx.theme.danger;

    const float frac = hist_.current();
    const std::string tt = titleOr(title_.c_str());
    if (render_ == "digital") drawDigital(ctx, px, tt, vtext, barColor);
    else if (render_ == "bar") drawBarOnly(ctx, px, tt, frac, vtext, barColor);
    else if (render_ == "vu" || render_ == "dial")
        drawVu(ctx, px, tt, frac, vtext, barColor);
    else drawPercentPanel(ctx, px, tt, hist_, vtext, blink_, barColor);
}

// -------------------------------------------------------------- SensorsWidget

void SensorsWidget::configure(const TomlLite& t) {
    title_ = t.getString("sensors", "title", "SENSORS");
    maxC_ = t.getDouble("sensors", "max_c", 100.0);
    if (!std::isfinite(maxC_) || maxC_ <= 0) maxC_ = 100.0;
    src_.setFilter(t.getStringList("sensors", "show"),
                   t.getStringList("sensors", "hide"));
    const long iv = t.getInt("sensors", "interval_ms", 3000);
    src_.start(iv <= 0 ? 3000 : static_cast<int>(std::clamp(iv, 100L, 86400000L)));
}

void SensorsWidget::tick() { cached_ = src_.latest(); }

void SensorsWidget::draw(DrawCtx ctx, Rect px) const {
    std::vector<ListRow> rows;
    for (const auto& r : cached_) {
        char right[24];
        std::snprintf(right, sizeof right, "%.0f°C", r.tempC);
        rows.push_back({r.label, right,
                        static_cast<float>(r.tempC / (maxC_ > 0 ? maxC_ : 100.0))});
    }
    drawListPanel(ctx, px, titleOr(title_.c_str()), rows);
}

std::optional<ProcTarget> TopWidget::hitAction(const Theme& t, Rect px, int x,
                                               int y) const {
    for (int i = 0; i < static_cast<int>(top_.size()); ++i) {
        const Rect rr = listRowRect(t, px, i);
        if (rr.y + rr.h > px.y + px.h - 4) break;
        if (x >= rr.x && x < rr.x + rr.w && y >= rr.y && y < rr.y + rr.h)
            return ProcTarget{top_[i].pid, top_[i].comm, top_[i].startTime};
    }
    return std::nullopt;
}
