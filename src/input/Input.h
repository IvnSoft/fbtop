#pragma once
// libinput over udev (seat0) + libxkbcommon for keymap translation. Pointer
// motion, left-button transitions, and key events carrying both the raw
// evdev code (for layout-independent shortcuts) and the xkb keysym + UTF-8
// text (for the unlock password field).
#include <cstdint>
#include <string>
#include <vector>

struct libinput;
struct udev;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;

struct KeyEvent {
    uint32_t code = 0;      // evdev keycode
    uint32_t keysym = 0;    // xkb keysym (0 if xkb unavailable)
    char text[8] = {};      // UTF-8, empty for non-printing keys
    uint8_t mods = 0;       // bit0 shift, bit1 ctrl, bit2 alt, bit3 logo
    bool pressed = false;
};

struct InputFrame {
    double dx = 0, dy = 0;               // accumulated pointer motion
    std::vector<KeyEvent> keys;
    std::vector<bool> leftClicks;        // BTN_LEFT transitions, true = down
    int scroll = 0;                      // wheel detents, + up / - down
    bool anyPointer = false;

    // The keys' text is what the unlock password is typed with, so a frame
    // wipes it when it goes, rather than leave it in freed heap. Move-construct
    // only: a copy would be one more place to wipe, and an assignment would
    // free the old keys unwiped.
    InputFrame() = default;
    InputFrame(InputFrame&&) = default;
    InputFrame(const InputFrame&) = delete;
    InputFrame& operator=(const InputFrame&) = delete;
    InputFrame& operator=(InputFrame&&) = delete;
    ~InputFrame();
};

class Input {
public:
    ~Input();
    Input() = default;
    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;

    bool open(const std::string& layout = "us");
    [[nodiscard]] int fd() const;
    InputFrame drain();

private:
    libinput* li_ = nullptr;
    udev* udev_ = nullptr;
    xkb_context* xkb_ = nullptr;
    xkb_keymap* keymap_ = nullptr;
    xkb_state* state_ = nullptr;
    // High-resolution wheels report a notch as several v120 events (15 or 30
    // each); one detent is 120 units, carried across events and frames.
    double wheelV120_ = 0;
};
