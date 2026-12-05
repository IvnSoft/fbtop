#!/bin/sh
# Build and install libtsm 4.6.0 to /usr/local.
#
# Why bundle it: Fedora ships libtsm 4.4.2, which has a heap-buffer-overflow in
# the resize/scrollback path (screen_erase_region writes past a scrollback line
# after the terminal grows), confirmed with ASan, fixed upstream in the
# 4.5.0/4.6.0 refactor. Rocky 9 has no libtsm package at all. fbtop's CMake
# prefers /usr/local's libtsm and rpaths to it, so this makes the terminal
# widget correct and self-contained on distros with an old or missing libtsm.
#
# Build deps by distro family (libtsm 4.6.0 needs meson >= 1.1):
#   Fedora/RHEL/Rocky:  meson ninja-build gcc libxkbcommon-devel git
#   Debian/Ubuntu:      meson ninja-build gcc libxkbcommon-dev git
#   Arch:               meson ninja gcc libxkbcommon git
# libtsm's own unit tests are not built (-Dtests=false), so its test library
# (check) is not needed; on Rocky that used to mean enabling CRB just for it.
# Rocky 9, Debian 12 and Ubuntu 22.04 ship an older meson: `pip install meson`
# (Debian 12 also has it in bookworm-backports).
#
# Run it as your normal user: it compiles unprivileged and uses sudo only for
# the install step (or run it as root, where no sudo is needed).
set -eu

VER="${LIBTSM_VERSION:-v4.6.0}"
# The commit v4.6.0 points at. A tag can be moved; a commit hash cannot, so the
# source that gets built (and installed as root) is exactly the one reviewed.
PIN="e1e4d296f0963d1641456f1f778f0ac090429a3e"

if [ "$(id -u)" -eq 0 ]; then SUDO=""; else SUDO="sudo"; fi

command -v git    >/dev/null || { echo "need git" >&2; exit 1; }
command -v meson  >/dev/null || { echo "need meson >= 1.1 (dnf/apt/pacman install meson, or pip install meson)" >&2; exit 1; }
# Resolve ninja to a full path now: the install step runs it under sudo, whose
# secure_path does not include a pip or venv bin directory.
NINJA="$(command -v ninja || command -v ninja-build || true)"
[ -n "$NINJA" ] || { echo "need ninja (Fedora/Debian: ninja-build; Arch: ninja; or pip install ninja)" >&2; exit 1; }

MV="$(meson --version)"
case "$MV" in
    0.*|1.0|1.0.*)
        echo "meson $MV is too old, libtsm 4.6.0 needs >= 1.1 (try: pip install meson)" >&2
        exit 1 ;;
esac

# A fresh private directory every run. A fixed path such as /tmp/libtsm-src
# could be created in advance by any local user, and whatever it held would
# then be built and installed with sudo.
if [ -n "${LIBTSM_SRC:-}" ]; then
    SRC="$LIBTSM_SRC"
    mkdir -p "$SRC"
else
    SRC="$(mktemp -d "${TMPDIR:-/tmp}/libtsm-build.XXXXXX")"
    trap 'rm -rf "$SRC"' EXIT INT TERM
fi

git clone -q --depth 1 --branch "$VER" https://github.com/kmscon/libtsm "$SRC/libtsm"
cd "$SRC/libtsm"
GOT="$(git rev-parse HEAD)"
if [ "$VER" = "v4.6.0" ] && [ "$GOT" != "$PIN" ]; then
    echo "refusing to build: $VER is $GOT upstream, expected $PIN" >&2
    exit 1
elif [ "$VER" != "v4.6.0" ]; then
    echo "note: building $VER ($GOT), which this script has no pinned hash for" >&2
fi

meson setup build-rel --prefix=/usr/local -Dbuildtype=release -Dtests=false
"$NINJA" -C build-rel
$SUDO "$NINJA" -C build-rel install
$SUDO ldconfig 2>/dev/null || true
$SUDO restorecon /usr/local/lib*/libtsm.so* 2>/dev/null || true  # SELinux (Fedora/RHEL); no-op elsewhere

echo "libtsm $VER installed to /usr/local, rebuild fbtop so it links against it."
