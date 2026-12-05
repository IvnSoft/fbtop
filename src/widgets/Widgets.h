#pragma once
// Builtin widgets. A widget is a config-declared instance: a type (which
// collector/renderer), a grid rectangle (cells, not pixels, the shell owns
// the cell size), and the config file it persists to.
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config/Toml.h"
#include "render/Canvas.h"
#include "render/Text.h"
#include "ui/Theme.h"
#include "widgets/ExecSource.h"
#include "widgets/SensorsSource.h"

struct KeyEvent;   // input/Input.h

struct DrawCtx {
    Canvas& canvas;
    Text& text;
    const Theme& theme;
};

// Transport-neutral mouse enums so the Shell can forward pointer events to a
// widget (the terminal) without depending on libtsm.
enum class MouseBtn { Left, Right, Middle };
enum class MouseEvt { Press, Release, Move };

struct GridRect {
    int x = 0, y = 0, w = 6, h = 4;
};

// A process a click landed on (only list-style widgets return one).
struct ProcTarget {
    int pid = 0;
    std::string comm;
    unsigned long long startTime = 0;   // /proc/<pid>/stat field 22: pid + this = one process
};

class Widget {
public:
    virtual ~Widget() = default;
    [[nodiscard]] virtual const char* type() const = 0;
    // Called once after construction with the instance's parsed config; a
    // widget reads its own [section] keys here. Builtins that need nothing
    // leave the default no-op.
    virtual void configure(const TomlLite&) {}
    virtual void tick() = 0;
    virtual void draw(DrawCtx ctx, Rect px) const = 0;

    // A plain click (not a drag) inside the widget; return a target if the
    // click means "act on this process". Default: widget has no click action.
    [[nodiscard]] virtual std::optional<ProcTarget> hitAction(
        const Theme&, Rect /*px*/, int /*x*/, int /*y*/) const {
        return std::nullopt;
    }

    // Called by the shell whenever the widget's pixel rect is known/changes
    // (load and after an edit); a widget that maps pixels to its own grid
    // (the terminal) reacts here.
    virtual void layout(Rect /*px*/, Text& /*text*/, const Theme& /*theme*/) {}

    // Interactive-widget hooks (only the terminal overrides these).
    [[nodiscard]] virtual int ptyFd() const { return -1; }
    [[nodiscard]] virtual bool wantsFocus() const { return false; }
    virtual void setFocused(bool) {}
    virtual bool feedKey(const KeyEvent&) { return false; }  // true if redraw needed
    virtual bool pump() { return false; }   // drain fd; true if screen changed
    // Mouse: wantsMouse() true when the guest app requested mouse tracking.
    // handleMouse/handleWheel take the widget's pixel box + theme so the widget
    // maps pixels to its own grid. handleWheel returns true if it needs a redraw
    // (scrollback moved); app-tracked wheel returns false (echo via pump).
    // Whether this widget has actions gated behind the unlock (kill buttons,
    // terminal typing), the shell marks these with a lock glyph when locked.
    [[nodiscard]] virtual bool gated() const { return false; }
    [[nodiscard]] virtual bool wantsMouse() const { return false; }
    virtual void handleMouse(Rect, const Theme&, int, int, MouseBtn, MouseEvt) {}
    virtual bool handleWheel(Rect, const Theme&, int, int, int /*dir*/) { return false; }
    // The shell calls this before a full-screen repaint (background cleared),
    // so widgets that draw incrementally (the terminal) know to redraw fully.
    virtual void invalidate() {}

    // The widget's displayed title: the config override if set, else its
    // type default.
    [[nodiscard]] std::string titleOr(const char* def) const {
        return title.empty() ? std::string(def) : title;
    }

    GridRect grid{};
    int z = 0;          // stacking order (higher = in front) for overlaps
    std::string title;  // optional top-level `title` override; else type default
    std::string file;   // config path this instance persists to
    std::string settings;   // parsed settings minus [grid] (TomlLite::canonical); reload compare

    // Ask any background worker to stop, without waiting. Teardown calls this
    // on every widget first and destroys them after, so slow workers wind down
    // in parallel instead of one join at a time on the render loop.
    virtual void requestStop() {}
};

// Row geometry shared by drawListPanel and list widgets' hit-testing.
Rect listRowRect(const Theme& t, Rect box, int index);

// Builtin type registry (the seed of module discovery; modules found by
// directory convention can extend it). Returns nullptr for unknown types.
std::unique_ptr<Widget> makeWidget(std::string_view type);

class History {
public:
    void push(float v) {
        data_[head_] = v;
        head_ = (head_ + 1) % data_.size();
    }
    [[nodiscard]] float current() const {
        return data_[(head_ + data_.size() - 1) % data_.size()];
    }
    [[nodiscard]] std::array<float, 60> ordered() const {
        std::array<float, 60> out{};
        for (size_t i = 0; i < data_.size(); ++i)
            out[i] = data_[(head_ + i) % data_.size()];
        return out;
    }

private:
    std::array<float, 60> data_{};
    size_t head_ = 0;
};

// barColorOverride: 0 = auto (level color from the current value); otherwise
// force the value-bar color (used by exec plugins that report a state).
void drawPercentPanel(DrawCtx ctx, Rect box, const std::string& title,
                      const History& hist, const std::string& valueText,
                      bool blink, uint32_t barColorOverride = 0);

// Raw-valued ring (rates etc.), normalized against its own max at draw.
class RateHistory {
public:
    void push(double v) {
        data_[head_] = v;
        head_ = (head_ + 1) % data_.size();
    }
    [[nodiscard]] std::array<double, 60> ordered() const {
        std::array<double, 60> out{};
        for (size_t i = 0; i < data_.size(); ++i)
            out[i] = data_[(head_ + i) % data_.size()];
        return out;
    }

private:
    std::array<double, 60> data_{};
    size_t head_ = 0;
};

struct ListRow {
    std::string left, right;
    float frac = -1;         // >= 0 draws a level bar between left and right
};
void drawListPanel(DrawCtx ctx, Rect box, const std::string& title,
                   const std::vector<ListRow>& rows);
std::string humanBytes(double bytes);   // "931G", "1.2M", "480K"

class CpuWidget final : public Widget {
public:
    [[nodiscard]] const char* type() const override { return "cpu"; }
    void tick() override;
    void draw(DrawCtx ctx, Rect px) const override;

private:
    unsigned long long prevTotal_ = 0, prevIdle_ = 0;
    History hist_;
    bool blink_ = false;
};

class MemWidget final : public Widget {
public:
    [[nodiscard]] const char* type() const override { return "mem"; }
    void tick() override;
    void draw(DrawCtx ctx, Rect px) const override;

private:
    History hist_;
    double totalGiB_ = 0, usedGiB_ = 0;
    bool blink_ = false;
};

class DisksWidget final : public Widget {
public:
    [[nodiscard]] const char* type() const override { return "disks"; }
    void tick() override;
    void draw(DrawCtx ctx, Rect px) const override;

private:
    struct Mount {
        std::string mnt;
        float used = 0;
        double totGiB = 0;
    };
    std::vector<Mount> mounts_;
    std::map<std::string, unsigned long long> prevIoTicks_;
    std::chrono::steady_clock::time_point lastTick_{};  // for elapsed-time rates
    float ioBusy_ = 0;
    std::vector<std::string> include_, hide_;   // mount-point filters

public:
    void configure(const TomlLite& t) override;
};

class NetWidget final : public Widget {
public:
    [[nodiscard]] const char* type() const override { return "net"; }
    void tick() override;
    void draw(DrawCtx ctx, Rect px) const override;

private:
    struct IfRate {
        std::string name;
        double rx = 0, tx = 0;
    };
    std::map<std::string, std::pair<unsigned long long, unsigned long long>> prev_;
    std::vector<IfRate> rates_;
    RateHistory rxHist_, txHist_;
    std::chrono::steady_clock::time_point lastTick_{};  // for elapsed-time rates
    std::vector<std::string> include_, hide_;   // interface filters

public:
    void configure(const TomlLite& t) override;
};

// Data from an external command (the plugin boundary): any language, any
// source, as long as it prints a number (and optionally a text line). This is
// what makes fbtop extensible without touching the core.
class ExecWidget final : public Widget {
public:
    [[nodiscard]] const char* type() const override { return "exec"; }
    void configure(const TomlLite& t) override;
    void tick() override;
    void draw(DrawCtx ctx, Rect px) const override;
    void requestStop() override { src_.requestStop(); }

private:
    ExecSource src_;
    std::string title_ = "EXEC", unit_, render_ = "graph";
    double max_ = 0;              // >0 → value/max; else auto (0..1 or 0..100)
    History hist_;
    double lastValue_ = 0;
    std::string lastText_;
    std::string lastState_;
    bool blink_ = false;
    bool stale_ = false;      // no good sample for staleAfter_: show "no data"
    std::chrono::steady_clock::time_point lastGood_{};
    std::chrono::milliseconds staleAfter_{10000};
};

// Temperatures from /sys/class/hwmon, sampled off the render thread.
class SensorsWidget final : public Widget {
public:
    [[nodiscard]] const char* type() const override { return "sensors"; }
    void configure(const TomlLite& t) override;
    void tick() override;
    void draw(DrawCtx ctx, Rect px) const override;
    void requestStop() override { src_.requestStop(); }

private:
    SensorsSource src_;
    std::string title_ = "SENSORS";
    double maxC_ = 100.0;
    std::vector<SensorsSource::Reading> cached_;
};

class TopWidget final : public Widget {
public:
    TopWidget();
    [[nodiscard]] const char* type() const override { return "top"; }
    [[nodiscard]] bool gated() const override { return true; }
    void configure(const TomlLite& t) override;
    void tick() override;
    void draw(DrawCtx ctx, Rect px) const override;
    [[nodiscard]] std::optional<ProcTarget> hitAction(const Theme& t, Rect px,
                                                      int x, int y) const override;

private:
    struct Proc {
        int pid = 0;
        unsigned long long startTime = 0;
        std::string comm;
        float cpu = 0;       // percent of one core
        double rssMiB = 0;
    };
    std::map<int, std::pair<unsigned long long, unsigned long long>> prevJiffies_;  // pid -> {jiffies, start time}
    unsigned long long prevTotal_ = 0;
    long nCpu_ = 1, pageKiB_ = 4;
    std::vector<Proc> top_;
    bool hideKernel_ = true;   // skip kernel threads ([kworker], etc.)
    std::vector<std::string> only_, hide_;   // process-name filters (comm)
};
