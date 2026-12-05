# Installing and using fbtop

fbtop builds on the machine that runs it. A binary copied to another host needs a
matching glibc and matching shared-library versions, so build on the target host
when you can.

## Requirements

CMake 3.20 or newer and a C++20 compiler (GCC 11 or a recent Clang). That covers
Debian 12+, Rocky/RHEL 9, current Fedora, and Arch, and should also cover Ubuntu
22.04+. Debian 11 and Ubuntu 20.04 are too old. Clean builds have been checked on
Fedora, Rocky 9, and Debian.

## Dependencies

libdrm, libinput, libudev, libxkbcommon, freetype, PAM, libsystemd, and a
monospace font. The terminal widget also needs libtsm 4.6.0, built from source
(below).

Development packages by distribution:

| Component | Fedora / RHEL / Rocky | Debian / Ubuntu | Arch |
|-----------|-----------------------|-----------------|------|
| toolchain | `gcc-c++ cmake make` | `g++ cmake make` | `base-devel cmake` |
| pkg-config | `pkgconf-pkg-config` | `pkg-config` | `pkgconf` |
| libdrm | `libdrm-devel` | `libdrm-dev` | `libdrm` |
| libinput | `libinput-devel` | `libinput-dev` | `libinput` |
| libudev | `systemd-devel` | `libudev-dev` | `systemd-libs` |
| freetype | `freetype-devel` | `libfreetype-dev` | `freetype2` |
| xkbcommon | `libxkbcommon-devel` | `libxkbcommon-dev` | `libxkbcommon` |
| libsystemd | `systemd-devel` | `libsystemd-dev` | `systemd-libs` |
| PAM | `pam-devel` | `libpam0g-dev` | `pam` |
| mono font | `dejavu-sans-mono-fonts` | `fonts-dejavu-core` | `ttf-dejavu` |
| libtsm build | `meson ninja-build git` | `meson ninja-build git` | `meson ninja git` |

On Rocky and RHEL 9, `libinput-devel` and `ninja-build` come from the CRB
repository, which is off by default: add `--enablerepo=crb` to the `dnf install`,
or enable it once with `sudo dnf config-manager --set-enabled crb`.

## The terminal library (libtsm)

The terminal widget renders through libtsm. Fedora ships 4.4.2, which has a heap
overflow on resize, and some distributions ship none, so fbtop builds its own
4.6.0 into /usr/local. Run it once per machine:

```sh
packaging/build-libtsm.sh
```

libtsm 4.6.0 needs meson 1.1 or newer. Fedora, Arch, Debian 13 and Ubuntu 24.04
ship one. Older releases need a newer meson first:

- Debian 12: enable bookworm-backports, then `sudo apt install -t bookworm-backports meson`.
- Rocky 9, Ubuntu 22.04 and others: put meson and ninja in a venv, then put
  `~/meson/bin` on your PATH:

  ```sh
  python3 -m venv ~/meson && ~/meson/bin/pip install 'meson<1.12' ninja
  ```

  (On Debian and Ubuntu, `python3 -m venv` needs the `python3-venv` package.) The
  `<1.12` cap is for Rocky 9, whose Python is 3.9: meson 1.12 and later need 3.10.
  A plain `pip install meson` into the system Python is refused on Debian 12 and
  recent Ubuntu, which is why the venv.

Run the script as your normal user: it compiles without privileges and uses sudo
only to install.

If libtsm is missing when you configure fbtop, the build still succeeds and the
terminal widget is left out.

## Build and install

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo sh packaging/install.sh
sudo systemctl enable --now fbtop
```

By default `install.sh` copies the binary to /usr/local/bin (override with
`PREFIX`), writes the systemd unit, generates the PAM file for your distribution's
auth stack, and creates /etc/fbtop (override with `CONFIG_DIR`). The unit uses
tty8; `systemctl enable` is what makes it start on boot. To use another console,
change the number in all three places in /etc/systemd/system/fbtop.service
(`--vt` in ExecStart, `Conflicts=getty@tty8.service` and `TTYPath=/dev/tty8`), then
run `sudo systemctl daemon-reload`.

To try it without installing a service, run `sudo build/fbtop` from a text
console. Pass `--seconds N` to have it exit on its own after N seconds. Other
options: `--card /dev/dri/cardN` when the display is not on card0 (several GPUs,
or a BMC adapter next to a discrete card), `--font /path/to/mono.ttf` for another
monospace font, `--config DIR` and `--vt N`. Only one
fbtop can own a console: if the service is already running on tty8, a by-hand run
there refuses to start, so stop the service or pass `--vt 9`.

A plain `kill` (SIGTERM) from another console or ssh is a clean exit; so is
Ctrl+C on the console you started it from, once you switch back there with
Ctrl+Alt+Fn (on fbtop's own console the keyboard goes only to fbtop, and no key
quits it). A by-hand run that crashes or is killed
with SIGKILL (`kill -9`) cannot put its console back: tty8 stays in
graphics mode with the keyboard off, so Ctrl+Alt+Fn does nothing there. From an
ssh session, `sudo chvt 1` switches to another console (Alt+SysRq+R also gives the
keyboard back, if `kernel.sysrq` allows it), and the next fbtop run on that console
restores a working keyboard when it exits. The service does not have this problem,
because systemd resets the console whenever fbtop stops.

## How configuration works

Configuration lives in /etc/fbtop:

```
/etc/fbtop/
  fbtop.toml        global settings
  widgets/          one .toml file per widget
    cpu.toml
    mem.toml
    ...
```

When there is no fbtop.toml yet, fbtop writes a default one plus two starter
widgets (cpu and mem), so a fresh machine comes up with something on screen. The
starter widgets are only written if those files do not exist, so deleting
fbtop.toml to regenerate it never resets your layout. After
that, every .toml file in widgets/ is a widget: add a file and it shows up, delete
it and it's gone (changes apply on the next `systemctl reload fbtop`; see Running
as a service). There is no central list. You can run several widgets of the
same type, each in its own file with its own title, filters, and position. When
you move a widget with the mouse, fbtop writes the new position back into that
file's [grid] block and leaves the rest of the file alone.

## Global settings: fbtop.toml

```toml
[general]
refresh_ms = 1000            # sample and redraw interval; higher uses less CPU
watermark = ""               # corner label: "" for none, "hostname" for this host, or any text
watermark_pos = "bottom-right"   # {top,bottom}-{left,right,center}

[grid]
cell = 64                    # target grid-cell size in pixels (rounded to fill the screen)

[security]
user = "auto"               # account to authenticate as (see SECURITY.md)
relock_seconds = 120        # the unlock lasts this many seconds, then relocks

[input]
layout = "us"               # xkb keyboard layout
cursor_hide_seconds = 8     # hide the pointer after N idle seconds (0 = never)

[display]
mode = ""                   # "" uses the monitor's preferred resolution; set a
                            # specific one like "1440x900" (or "1440x900@60")
                            # to pin it
```

refresh_ms is the main CPU control. Raising it to 2000 or more lowers an already
small footprint.

Set `[display].mode` to pin a resolution when the console comes up at the wrong
one. Some server GPUs, and remote KVMs like iLO, advertise a lower fallback mode
if the display is not ready when fbtop starts; that shrinks the grid and squeezes
the layout. `mode = "1440x900"` forces that mode whenever the connector offers it,
and falls back to the preferred mode when it does not; in that case the log lists
the modes that were offered, and a restart once the display is ready picks the
pinned one.

## Widgets

Each widget file has a type, an optional title, and a [grid] block. Position is in
grid cells: x,y is the top-left cell and w,h the span.

```toml
type = "cpu"
title = "PROCESSOR"     # optional, overrides the default panel title

[grid]
x = 0
y = 0
w = 7
h = 4
# z = 2                 # stacking order for overlapping widgets
```

| Type | Shows |
|------|-------|
| `cpu` | CPU busy percentage and history |
| `mem` | Memory usage |
| `disks` | Per-filesystem usage and I/O activity |
| `net` | Per-interface throughput |
| `top` | Busiest processes, with signal buttons (gated) |
| `sensors` | Temperatures from /sys/class/hwmon |
| `exec` | Whatever a command prints (below) |
| `terminal` | An embedded shell (below) |

## Filters

top, disks, net, and sensors take include and exclude lists. Matching is glob
(fnmatch): a bare name is exact, `*` and `?` are wildcards, so `*worker*` matches
a substring and `python*` a prefix.

```toml
[top]
hide_kernel = true              # skip [kworker] and similar; on by default
only = ["nginx", "postgres*"]   # track only these
# hide = ["chronyd", "*worker*"]

[disks]
# mounts = ["/", "/var"]
# hide   = ["/boot/efi"]

[net]
# interfaces = ["eth0"]         # lo is always skipped
# hide       = ["docker0", "virbr0"]

[sensors]
max_c = 100                     # graph ceiling in Celsius
interval_ms = 3000
# show = ["Package id 0"]
# hide = ["tg3 #3"]
```

An allow-list (only, mounts, interfaces, show) restricts what is shown; omit it
for everything. A deny-list (hide) is applied on top. Together they let you make
dedicated widgets, such as a net widget for one interface or a top widget that
watches a single service.

## Exec plugins

The exec widget runs a shell command on a background thread and renders what it
prints. The command has a hard timeout and is killed as a process group, so it can
never stall the display. This is how you add data fbtop does not collect on its
own, in any language.

There are two output formats, detected automatically.

A number per line. The first line is the value; an optional second line is the
label.

```toml
type = "exec"
[exec]
cmd = "awk -v n=$(nproc) '{p=$1/n*100; printf \"%.0f\\n%.2f load (1m)\\n\", p, $1}' /proc/loadavg"
interval_ms = 2000
title = "LOAD"
render = "graph"        # graph, bar, vu, or digital
[grid]
x = 0
y = 9
w = 7
h = 4
```

A flat JSON object, `{value, text, state}`. value drives the bar and history, text
is the readout, and state (good, warn, or danger) sets the color directly.

```toml
type = "exec"
[exec]
cmd = "df --output=pcent / | awk 'NR==2{gsub(/%/,\"\",$1); s=($1>90?\"danger\":$1>75?\"warn\":\"good\"); printf \"{\\\"value\\\": %d, \\\"text\\\": \\\"%d%% /\\\", \\\"state\\\": \\\"%s\\\"}\", $1, $1, s}'"
interval_ms = 5000
title = "ROOT FS"
render = "bar"
```

Polling an HTTP endpoint needs nothing special: put curl (and jq for JSON APIs) in
the command. See packaging/examples/exec-http.toml. The render option chooses the
look: graph (sparkline), bar, vu (VU-meter), or digital (large number).

Exec plugins have security implications; see SECURITY.md.

## The terminal widget

A real shell on a PTY, drawn as a grid of cells. It needs libtsm at build time.

```toml
type = "terminal"
[terminal]
shell = "/bin/bash"
# command = "top -d 2"   # run a fixed command instead of the configured shell
font_px = 14
scrollback = 2000
# hint = false           # hide the "click to focus" label
[grid]
x = 0
y = 4
w = 15
h = 8
```

Watching the terminal is never gated; it is readable while locked. Only focusing
and typing require the same PAM unlock as the signal buttons. Set command to leave
something like top running with no authentication, since that is only viewing. F12
releases focus. Scrollback is Shift+PageUp and Shift+PageDown. The shell survives
relocks and respawns if it exits. When it exits, everything started from it ends
with it, background and nohup jobs included; run long jobs you want to keep from
systemd or tmux instead. If fbtop itself is killed with SIGKILL or crashes,
systemd stops everything left in the service, and only a job started with
systemd-run survives. In a run by hand there is no such cleanup: only the
kernel's hangup reaches the shell, and a nohup job survives it.

## Keys and mouse

- With the layout unlocked: drag a widget body to move it (it snaps to cells),
  drag its right or bottom edge to resize, or click a widget to raise it. Dragging
  while locked asks for the password first. Click any process row in the `top`
  widget to open its signal menu.
- F2 switches to tty2, where your system's login console runs if a getty is
  configured there; Ctrl+Alt+F8 returns to fbtop. Ctrl+Alt+F1 to F12 switch
  consoles as usual.
- F12 releases terminal focus.
- fbtop does not quit on a keystroke, because a service should not die on a stray
  Esc. Stop it with `systemctl stop fbtop`.

## Running as a service

install.sh installs fbtop.service, which owns tty8 (Conflicts=getty@tty8) and
restarts on failure (Restart=always). fbtop re-initializes the display and
repaints when it restarts, so it recovers on its own after a crash or a reboot.
Manage it with `systemctl status|restart|stop fbtop` and read its log with
`journalctl -u fbtop`.

If no display is connected, or widgets/ holds no .toml file, fbtop waits
without taking over the console and checks again every 10 seconds, so a server
that boots with its monitor unplugged is left alone until one is connected.
The journal says what it is waiting for.

After editing config or widget files, apply the changes with `systemctl reload
fbtop` (it sends SIGHUP). fbtop rereads the widget files and rebuilds the layout
in place. A running terminal keeps its session as long as only its placement,
comments or formatting changed; any change to its settings starts a new session
and ends the old one with its jobs. A few startup-only settings
still need a full `restart`: the screen resolution (`[display].mode`),
`refresh_ms`, the keyboard layout, `cursor_hide_seconds`, and the font. A reload
also relocks the gate. If fbtop.toml no longer parses, the reload is skipped and
fbtop keeps running on the last good config.
