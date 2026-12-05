# fbtop

A console dashboard for Linux servers. It draws on the screen through DRM/KMS,
the same interface the kernel hands a display, so it needs no X server and no
Wayland. Plug a monitor into a headless box and you get graphs instead of a
login prompt.

![fbtop running on a server console](docs/screenshot.png)

Rack servers usually have a VGA port and a basic onboard GPU (Matrox G200 is
common) that nobody builds a desktop on. That leaves you with a text console, or
with installing a whole display stack you would rather keep off the machine.
fbtop is the middle option. It takes over one virtual terminal and shows a grid
of widgets: CPU, memory, disks, network, temperatures, the busiest processes,
custom metrics from your own scripts, and a real terminal you can type in. It is
one small binary and uses on the order of 15 MB of RAM in normal use, so it stays
out of the way of whatever the server is actually for. It has been running every
day since August 2026 on the servers in my own datacenter and homelab.

## Building

Build fbtop on the machine that will run it. A binary copied to another host needs
a matching glibc and matching shared-library versions, so building on the target
is the reliable path.

You need CMake 3.20 or newer and a C++20 compiler; GCC 11 is enough.

On Fedora, install the dependencies with:

```sh
sudo dnf install gcc-c++ cmake pkgconf-pkg-config libdrm-devel libinput-devel \
  systemd-devel freetype-devel libxkbcommon-devel pam-devel \
  dejavu-sans-mono-fonts meson ninja-build git
```

Package names for Debian, Ubuntu, Arch and Rocky/RHEL are in the
[install guide](INSTALL.md).

The embedded terminal needs libtsm 4.6.0. Fedora ships 4.4.2, which has a heap
overflow on resize, and some distributions ship no libtsm at all, so fbtop builds
a private copy under /usr/local. Run this once per machine:

```sh
packaging/build-libtsm.sh
```

Then build:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Install it as a systemd service:

```sh
sudo sh packaging/install.sh
sudo systemctl enable --now fbtop
```

The install guide covers choosing the console it runs on and running it by hand
for a quick look.

## Widgets and layout

Every panel on screen is a widget. Editing the layout is a change to the machine,
so it uses the same unlock as the other actions (see Security below). Dragging a
widget asks for the password; once unlocked, drag it to move it (it snaps to the
grid) or drag its right or bottom edge to resize, and the new layout is saved. You can run more than one of any widget type,
each with its own settings.

The built-in widgets are `cpu`, `mem`, `disks`, `net`, `top` (the process list,
with buttons to send signals), `sensors` (temperatures from hwmon), `exec` (runs
a command of yours), and `terminal` (an embedded shell).

## Configuration

Configuration lives in /etc/fbtop: one global file and one file per widget under
`widgets/`. To add a widget, drop a `.toml` file in that directory; to remove it,
delete the file. There is no central list to edit. Sample files for most widget
types, and three exec plugins, are in `packaging/examples/`; cpu and mem need
nothing beyond their placement.

The `exec` widget is how you add data fbtop does not collect on its own. Point it
at any command that prints a number or a small JSON object and it graphs the
output. The command can be written in any language. The examples directory has a
load-average reader, an HTTP check, and a JSON source to start from.

## Security

fbtop assumes anyone standing at the console may look but should not necessarily
be able to act. Reading the dashboard is unrestricted. Anything that changes the
machine stays locked until you authenticate with your own account password through
PAM. That covers sending a signal from the process list, typing into the terminal,
and rearranging the layout. The unlock lasts for a fixed time (`relock_seconds`)
and then closes on its own; it also closes when the console switches away. Every
unlock, every signal, and each use of an open unlock (focusing the terminal, a
layout save) is written to the systemd journal.

If that model does not fit yours, you can loosen or remove it. The gate can be
turned off, and the terminal widget can be left out of the configuration entirely.
[SECURITY.md](SECURITY.md) explains how, and what is and is not protected.

## Development

fbtop was developed together with Anthropic's Claude, which worked alongside me
on the code, the reviews and the documentation.

## License

Apache-2.0. See [LICENSE](LICENSE).
