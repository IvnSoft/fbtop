#pragma once
// Theme tokens: theming as data, kept in its own layer. Widgets
// and the shell take colors/sizes from here only, never literals. Loading
// themes from TOML replaces this default instance when config lands.
#include <cstdint>

struct Theme {
    uint32_t bg          = 0xFF10151B;
    uint32_t gridLine    = 0xFF1B222B;
    uint32_t panelBg     = 0xFF151C25;
    uint32_t panelBorder = 0xFF3A4A5C;
    uint32_t accent      = 0xFF4FC3F7;
    uint32_t good        = 0xFF66BB6A;
    uint32_t warn        = 0xFFFFB300;
    uint32_t danger      = 0xFFEF5350;
    uint32_t textPrimary = 0xFFE8EDF2;
    uint32_t textDim     = 0xFF7A8899;
    uint32_t sparkBg     = 0xFF0D1218;

    int labelPx = 15;   // widget titles, axis text
    int valuePx = 30;   // big current-value readouts
    int rowPx = 14;     // list rows (disks, processes, interfaces)

    float warnAt = 0.75f, dangerAt = 0.90f;
    [[nodiscard]] uint32_t levelColor(float v) const {
        return v >= dangerAt ? danger : v >= warnAt ? warn : good;
    }
};

inline constexpr Theme kDefaultTheme{};
