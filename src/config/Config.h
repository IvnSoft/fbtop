#pragma once
// Config layer: <dir>/fbtop.toml (global settings) + <dir>/widgets/*.toml
// (one file per widget instance: drop a file in and the widget exists, with
// no central list to edit). The shell persists layout edits back to
// the instance files.
#include <memory>
#include <string>
#include <vector>

#include "widgets/Widgets.h"

class Config {
public:
    explicit Config(std::string dir) : dir_(std::move(dir)) {}

    bool loadOrBootstrap();   // writes the defaults when fbtop.toml is absent
    [[nodiscard]] int cellPx() const { return cellPx_; }
    [[nodiscard]] const std::string& unlockUser() const { return unlockUser_; }
    [[nodiscard]] int relockSeconds() const { return relockSeconds_; }
    [[nodiscard]] const std::string& kbLayout() const { return kbLayout_; }
    [[nodiscard]] int cursorHideSeconds() const { return cursorHideSec_; }
    [[nodiscard]] int refreshMs() const { return refreshMs_; }
    [[nodiscard]] const std::string& watermark() const { return watermark_; }
    [[nodiscard]] const std::string& watermarkPos() const { return watermarkPos_; }
    [[nodiscard]] const std::string& displayMode() const { return displayMode_; }

    // Any *.toml in widgets/ at all. A cheap check main runs before taking the
    // console: with none, there is nothing to show.
    [[nodiscard]] bool hasWidgetFiles() const;
    std::vector<std::unique_ptr<Widget>> instantiate() const;
    bool saveWidget(const Widget& w) const;

private:
    bool writeWidgetFile(const std::string& path, const std::string& type,
                         GridRect g, int z, bool createOnly = false) const;
    std::string dir_;
    int cellPx_ = 64;
    std::string unlockUser_ = "auto";   // auto = $SUDO_USER if set, else root
    int relockSeconds_ = 120;
    std::string kbLayout_ = "us";
    int cursorHideSec_ = 8;             // hide the pointer after N idle s (0=never)
    int refreshMs_ = 1000;             // dashboard sample/redraw interval
    std::string watermark_;            // bottom-right label ("" = none)
    std::string watermarkPos_ = "bottom-right";  // top/bottom + left/right/center
    std::string displayMode_;          // [display].mode: "" = DRM preferred, else e.g. "1440x900"
    bool loaded_ = false;              // a load succeeded (later calls are reloads)
};
