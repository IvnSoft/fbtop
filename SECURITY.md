# Security

fbtop is meant to sit on a screen that people can see but should not necessarily
control. This page explains how the gate works and how to change it, plus what to
know before you add an exec plugin.

## The gate: look versus act

Reading the dashboard is never restricted. Anything that changes the machine is
held behind a single lock:

- sending a signal from the `top` widget (for example, killing a process),
- focusing and typing in the `terminal` widget,
- moving, resizing, or raising a widget, since the layout is saved to root-owned
  files.

While locked, these are visible but inert. To act, you unlock by entering the
password of a real account, checked through PAM. The unlock lasts for a fixed time
and then closes on its own; sending a signal or focusing the terminal restarts that
timer, but typing does not. It also closes when the console switches away from
fbtop. Each unlock, each signal, each focus of the terminal, each restart of the
timer, and each layout save is written to the systemd journal with the account
that unlocked, so `journalctl -u fbtop` shows when the gate was opened and what
was done with it. What is typed into the terminal is not logged.

Two settings in fbtop.toml control the gate:

```toml
[security]
user = "auto"          # "auto" accepts the password of $SUDO_USER or of root when
                       # $SUDO_USER is set (for example when you run fbtop by hand
                       # under sudo), otherwise root's; under the systemd service
                       # there is no $SUDO_USER, so it authenticates as root. Or
                       # name a fixed account such as "root".
relock_seconds = 120   # the unlock lasts this many seconds
```

On Ubuntu, and on Debian when root was given no password at install, root's
account is locked, so the default cannot unlock anything under the service. Set
`user` to an account that has a password (one that exists only to unlock fbtop is
best, for the reason below), or give root a password. fbtop never submits an empty
password, so an account without one cannot open the gate either.

Authentication goes through /etc/pam.d/fbtop, which install.sh generates for your
distribution: it includes system-auth on Fedora, RHEL, Rocky, and Arch, or
common-auth and common-account on Debian and Ubuntu. Because it reuses the system
auth stack, it inherits whatever that stack already enforces. Check what that is
before relying on it: pam_faillock, where it is enabled, locks an account after
repeated failures (by its defaults, three within 15 minutes lock it for 10
minutes), but by default it does not lock root, which is the account the service
unlocks as.

That protection works the other way for an account that is not root. A failed
unlock counts as a failure for every account fbtop tried, so if you run fbtop by
hand under sudo (it then tries $SUDO_USER too) or set `user` to a named account,
anyone at the screen can lock that account out of ssh and sudo with a few wrong
passwords, and keep it locked by trying again. fbtop adds no limit of its own on
top of PAM's. On a screen other people can reach, run it as the service with
`user = "auto"` (it then tries root only), or name an account that exists only to
unlock fbtop.

fbtop honors the `[security]` settings only when both fbtop.toml and /etc/fbtop are
owned by root (or the service account) and are not writable by others. If either is
writable by someone else, fbtop ignores the whole `[security]` section and uses its
built-in defaults, so nobody can point the unlock at an account they control by
editing the config.

## Making it read-only

To put fbtop on a wall display where nobody should be able to act, make the unlock
impossible. Replace /etc/pam.d/fbtop with a stack that always denies:

```
auth     required  pam_deny.so
account  required  pam_deny.so
```

Now no password can open the gate. The process list and any terminal widget stay
visible but can never be used to change anything. Leave the terminal widget out as
well (next section) if you don't want a shell on screen at all.

If instead you want the unlock to always succeed (the prompt still appears, but PAM
accepts whatever you type, which only makes sense on a machine that is already
physically trusted), use pam_permit:

```
auth     required  pam_permit.so
account  required  pam_permit.so
```

install.sh regenerates this file, so re-apply your change after reinstalling, or
keep your own copy.

## Removing terminal access

The terminal widget is optional in two ways:

- Leave it out of the configuration. If no widget file has `type = "terminal"`,
  there is no shell on screen. This is the simple, per-machine choice.
- Build without libtsm. If libtsm is absent when you configure the build, fbtop
  compiles without terminal support at all, and the widget cannot be added even by
  editing config. Use this when you want the capability gone from the binary.

Either way, the process list's signal buttons remain (behind the gate) unless you
also make the gate deny, as above.

Jobs started in the dashboard terminal do not outlive it. When the shell exits,
the service stops, or a reload rebuilds the terminal because its settings changed,
fbtop hangs up every process in the shell's session and then kills whatever is
left, so a root job cannot keep running unnoticed. A process that started its
own session (with setsid, for example) escapes that sweep. Under the service it
does not escape systemd, though: when fbtop stops, crashes or is killed with
SIGKILL, systemd ends every process left in the service, and only a job started
with systemd-run, which systemd runs as a unit of its own, keeps running. A run
by hand has no such cleanup: if it crashes or is killed with SIGKILL, only the
kernel's hangup reaches the shell and a nohup job survives, so check `ps`
afterwards.

## Exec plugins run commands

An exec widget runs a shell command, so treat its config like code.

- Commands run as root by default (the account the service runs as), which is why
  plugins like `smartctl` work. The environment is stripped to a minimal PATH; the
  daemon's own environment is not passed through.
- Drop privilege per widget with `user`:

  ```toml
  [exec]
  cmd  = "..."
  user = "nobody"
  ```

  An unknown user fails closed and the plugin does not start.
- A widget whose file could be written by an unprivileged user would be root code
  execution. To prevent that, fbtop refuses to load an exec or terminal widget
  unless both the .toml file and the directory holding it are owned by root (or the
  service account) and are not group- or world-writable. A writable directory alone
  is enough to plant a widget, which is why the directory is checked too. A skipped
  widget is noted in the journal. Keep /etc/fbtop and its widgets directory
  root-owned at mode 755, and the files at mode 644.
- A plugin cannot outlive its timeout, even by closing stdout and staying alive:
  its whole process group is killed at the deadline, and a run killed that way
  shows no value. When a plugin finishes normally, anything it left running in
  its process group (a job sent to the background with `&`) is killed too. A
  part of a plugin that deliberately starts its own session or group (setsid, or
  a tool that daemonizes itself) keeps running until the service stops, so keep
  plugin commands simple.
- A plugin's stdin and stderr are /dev/null and it has no controlling terminal,
  so it does not inherit the console fbtop was started from. A plugin running as
  root can still open any console by path, which is one more reason to set
  `user`.
- The journal names a plugin that had to be killed by its widget title, never by
  its command. Still keep secrets out of `cmd`: while it runs, its command line
  is visible to every local user through `ps`.

## What is logged

Every unlock attempt and its result, and every signal sent, go to the journal
through sd_journal_send. So does each use of an open unlock: focusing the
terminal, an action that restarts the unlock timer, and each layout save, every
record naming the account that unlocked. They share one MESSAGE_ID and are told
apart by FBTOP_ACTION (`terminal-focus`, `lease-refresh`, `layout-save`). Reading
the dashboard is not logged, because it changes nothing, and neither is what is
typed into the terminal.

## What fbtop does not protect

fbtop guards its own surface, not the machine. Someone with physical access can
press F2 to switch to tty2; if your system runs a getty there, as most do, that is
a normal login prompt, protected by the system's own login rather than by fbtop.
fbtop turns the kernel's keyboard handling off on its own console, so
Ctrl+Alt+Del at a locked fbtop screen does not reboot the machine, and the console
underneath never sees what is typed there. That covers fbtop's console only: F2 or
Ctrl+Alt+F1 to F12 lead to an ordinary console, where Ctrl+Alt+Del reboots as
usual. To turn it off for the whole machine, run
`systemctl mask ctrl-alt-del.target`, and also set `CtrlAltDelBurstAction=none`
under `[Manager]` in a file in /etc/systemd/system.conf.d/, because pressing it
more than seven times within two seconds forces a reboot even with the target masked. While
you are switched away to another console, fbtop ignores the keyboard and mouse
entirely.

Some keys never reach a console at all. The power, sleep, and suspend keys are
read by systemd-logind straight from the keyboard, whichever console is in front,
and by default the power key shuts the machine down. On a screen other people can
reach, put `HandlePowerKey=ignore`, `HandleSuspendKey=ignore`, and
`HandleHibernateKey=ignore` (see logind.conf(5) for the rest of the `Handle*Key`
settings) in a file under /etc/systemd/logind.conf.d/; it applies once logind
restarts, at the latest on the next boot. The Magic SysRq key is separate too: the
kernel handles it below any console, so whether it works at the keyboard is up to
the `kernel.sysrq` setting (0 turns it off).

Disk encryption, BIOS or firmware passwords, and physical security are separate
concerns. The gate exists so a passer-by cannot kill a process or type a command on
a dashboard you left on a screen, not as a substitute for controlling who can reach
the hardware.
