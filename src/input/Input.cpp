#include "input/Input.h"

#include <fcntl.h>
#include <libinput.h>
#include <libudev.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-names.h>

#include <cerrno>
#include <cstring>

#include "util/Log.h"

namespace {

int openRestricted(const char* path, int flags, void*) {
    // O_CLOEXEC is mandatory here, not tidiness: libinput opens the raw evdev
    // devices read/write and does NOT set close-on-exec itself. Without this,
    // every /dev/input/event* fd leaks into exec-plugin and terminal children
    // across fork/exec, a plugin dropped to an unprivileged `user=` would still
    // inherit live read/write keyboard fds and could log the operator's unlock
    // password or inject input, defeating the whole point of the drop.
    const int fd = open(path, flags | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}
void closeRestricted(int fd, void*) { close(fd); }

const libinput_interface kInterface = {openRestricted, closeRestricted};

void wipeKeys(std::vector<KeyEvent>& v) {
    if (!v.empty()) explicit_bzero(v.data(), v.size() * sizeof(KeyEvent));
}

// push_back, but a growth wipes the old storage: the vector's own reallocation
// would free the earlier keys (password text included) without clearing them.
void pushKey(std::vector<KeyEvent>& v, const KeyEvent& ke) {
    if (v.size() == v.capacity()) {
        std::vector<KeyEvent> grown;
        grown.reserve(v.capacity() < 16 ? 16 : v.capacity() * 2);
        grown.assign(v.begin(), v.end());
        wipeKeys(v);
        v.swap(grown);
    }
    v.push_back(ke);
}

} // namespace

InputFrame::~InputFrame() { wipeKeys(keys); }

bool Input::open(const std::string& layout) {
    udev_ = udev_new();
    if (!udev_) {
        logf("input: udev_new failed");
        return false;
    }
    li_ = libinput_udev_create_context(&kInterface, nullptr, udev_);
    if (!li_) {
        logf("input: libinput context failed");
        return false;
    }
    if (libinput_udev_assign_seat(li_, "seat0") != 0) {
        logf("input: assign seat0 failed");
        return false;
    }

    // Keyboard layout for text translation (password field). Best-effort:
    // if xkb setup fails, shortcuts by evdev code still work, text does not.
    xkb_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (xkb_) {
        xkb_rule_names names{};
        names.layout = layout.c_str();
        keymap_ = xkb_keymap_new_from_names(xkb_, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (keymap_) state_ = xkb_state_new(keymap_);
    }
    if (state_) logf("input: xkb keymap '%s' ready", layout.c_str());
    else logf("input: xkb unavailable, text entry disabled");

    libinput_dispatch(li_);
    int devices = 0;
    while (libinput_event* ev = libinput_get_event(li_)) {
        if (libinput_event_get_type(ev) == LIBINPUT_EVENT_DEVICE_ADDED) {
            libinput_device* d = libinput_event_get_device(ev);
            logf("input: device %s (%s%s)", libinput_device_get_name(d),
                 libinput_device_has_capability(d, LIBINPUT_DEVICE_CAP_POINTER) ? "pointer " : "",
                 libinput_device_has_capability(d, LIBINPUT_DEVICE_CAP_KEYBOARD) ? "keyboard" : "");
            ++devices;
        }
        libinput_event_destroy(ev);
    }
    logf("input: seat0 ready, %d device(s)", devices);
    return true;
}

int Input::fd() const { return li_ ? libinput_get_fd(li_) : -1; }

InputFrame Input::drain() {
    InputFrame f;
    if (!li_) return f;
    libinput_dispatch(li_);
    while (libinput_event* ev = libinput_get_event(li_)) {
        switch (libinput_event_get_type(ev)) {
        case LIBINPUT_EVENT_POINTER_MOTION: {
            libinput_event_pointer* p = libinput_event_get_pointer_event(ev);
            f.dx += libinput_event_pointer_get_dx(p);
            f.dy += libinput_event_pointer_get_dy(p);
            f.anyPointer = true;
            break;
        }
        case LIBINPUT_EVENT_POINTER_BUTTON: {
            libinput_event_pointer* p = libinput_event_get_pointer_event(ev);
            if (libinput_event_pointer_get_button(p) == 0x110 /* BTN_LEFT */)
                f.leftClicks.push_back(libinput_event_pointer_get_button_state(p) ==
                                       LIBINPUT_BUTTON_STATE_PRESSED);
            break;
        }
        case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL: {
            libinput_event_pointer* p = libinput_event_get_pointer_event(ev);
            const double v = libinput_event_pointer_get_scroll_value_v120(
                p, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL);
            // Count whole detents (120 units each). Counting every event as
            // one made a hi-res wheel scroll several steps per notch.
            wheelV120_ += v;
            while (wheelV120_ >= 120) { f.scroll -= 1; wheelV120_ -= 120; }  // +down → -up
            while (wheelV120_ <= -120) { f.scroll += 1; wheelV120_ += 120; }
            break;
        }
        case LIBINPUT_EVENT_KEYBOARD_KEY: {
            libinput_event_keyboard* k = libinput_event_get_keyboard_event(ev);
            KeyEvent ke;
            ke.code = libinput_event_keyboard_get_key(k);
            ke.pressed = libinput_event_keyboard_get_key_state(k) ==
                         LIBINPUT_KEY_STATE_PRESSED;
            if (state_) {
                const xkb_keycode_t xkc = ke.code + 8;  // evdev → xkb offset
                if (ke.pressed) {
                    ke.keysym = xkb_state_key_get_one_sym(state_, xkc);
                    xkb_state_key_get_utf8(state_, xkc, ke.text, sizeof ke.text);
                }
                xkb_state_update_key(state_, xkc,
                                     ke.pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
                const auto on = [&](const char* n) {
                    return xkb_state_mod_name_is_active(state_, n,
                                                        XKB_STATE_MODS_EFFECTIVE) == 1;
                };
                ke.mods = (on(XKB_MOD_NAME_SHIFT) ? 1 : 0) |
                          (on(XKB_MOD_NAME_CTRL) ? 2 : 0) |
                          (on(XKB_MOD_NAME_ALT) ? 4 : 0) |
                          (on(XKB_MOD_NAME_LOGO) ? 8 : 0);
            }
            pushKey(f.keys, ke);
            explicit_bzero(&ke, sizeof ke);   // the stack copy, same reason
            break;
        }
        default:
            break;
        }
        libinput_event_destroy(ev);
    }
    return f;
}

Input::~Input() {
    if (state_) xkb_state_unref(state_);
    if (keymap_) xkb_keymap_unref(keymap_);
    if (xkb_) xkb_context_unref(xkb_);
    if (li_) libinput_unref(li_);
    if (udev_) udev_unref(udev_);
}
