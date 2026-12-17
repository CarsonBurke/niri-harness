# niri-harness

Script a native Linux GUI application by name, not by pixel.

`niri-harness` runs an application inside its own nested, headless
[niri](https://github.com/YaLTeR/niri) compositor, tells you what controls it
can see, lets you click and type against those controls by label, and reports
in plain text whether each action actually changed the screen. It was built
for coding agents that need to verify GUI changes without reading screenshots,
and it works just as well from a shell script or a test suite.

```console
$ niri-harness start ./target/debug/my-app
started my-app in /home/you/.cache/niri-harness/my-app
window dev.example.MyApp 'My App' 1600x1000

$ niri-harness observe
window dev.example.MyApp 'My App' 1600x1000
12 targets from the accessibility tree, then read from the screen:
  [a1]    39,    0   75x35  Open repository [push button]
  [a2]   822,   41  233x34  src/main.rs [page tab]
  [a5]  1438,  143   89x34  Build [push button] (disabled)
  ...

$ niri-harness click "Open repository"
click a1 push button 'Open repository' at 76,17: changed 100%

$ niri-harness stop
my-app stopped
```

## Why

Checking a GUI change on Wayland usually goes: take a screenshot, look at it,
guess a coordinate, click, take another screenshot, and hope. That is slow, the
evidence is weak, and it takes over your desktop while it runs.

niri-harness replaces that loop with:

- **Named targets.** Controls come from the application's accessibility tree,
  with OCR as the fallback, so you write `click Save`, not `click 812,44`.
- **Evidence you can check.** Every action reports how much of the frame
  changed. `no change` after a click that should have done something is a real
  finding, not a guess.
- **Full isolation.** By default, your windows, focus, pointer, clipboard and D-Bus session
  are never touched, so a run can go on while you keep working.

## Requirements

- Linux with [niri](https://github.com/YaLTeR/niri) installed. You do not need
  to be running niri as your desktop.
- The system Python 3.11+ at `/usr/bin/python3` with [Pillow](https://python-pillow.org/) and NumPy; the script runs that interpreter directly, so a project-local Python from mise or a virtualenv cannot replace it
- `tesseract`, `grim`, `Xvfb`, and `dbus-run-session` (from dbus)
- To build: `make`, `curl`, a C compiler, `pkg-config`, `wayland-scanner`, and the
  `wayland-client` and `xkbcommon` development headers
- Optional: `at-spi2-core` and PyGObject. With them, `observe` reads the
  application's own widget tree. Without them it uses OCR only.

`Xvfb` is only needed for the default headless backend, and
`dbus-run-session` is not needed with `--host-bus`.

## Install

```console
$ make                                 # build the input injectors, fetch the OCR model
$ make check                           # run the self-test
$ make PREFIX="$HOME/.local" install   # or leave PREFIX at /usr/local
$ make PREFIX="$HOME/.local" link      # or run from this checkout instead of a copy
$ niri-harness --help
```

`make install` puts `niri-harness` in `$PREFIX/bin` and its runtime files in
`$PREFIX/lib/niri-harness`. `DESTDIR` works for package staging. `make link`
instead links `$PREFIX/bin/niri-harness` to this checkout, so an edit here takes
effect at once. If you run
`bin/niri-harness` from a checkout, it calls `make` itself the first time it
needs a build artifact.

## Usage

### 1. Start a session

```console
$ niri-harness start [OPTIONS] PROGRAM [ARG...]
```

This starts a nested compositor, runs the program inside it from your current
directory, and waits for a window to appear. The program and its arguments are
passed as they are, without a shell; for shell syntax, start `sh -c '...'`.
Options for the harness go before the program, and everything from the program
on belongs to it.

If the program exits without mapping a window, `start` fails at once with its
exit status and the end of its output. If it keeps running but never maps one,
`start` fails after `--timeout`. A failed start is not left registered.

| Option | Effect |
| --- | --- |
| `--name NAME` | Session name. Defaults to the program's name, with `-2`, `-3`... added if that one is running. |
| `--root DIR` | Where logs and screenshots go. Defaults to `~/.cache/niri-harness/NAME`, cleared of old logs on each start. A root a running session is using is refused. |
| `--width PX` | Logical width the app lays out against (default 1600; 320 to 7680 headless). `host` accepts whatever size the backend gives. |
| `--backend window` | Draw into a visible window on your desktop instead of headless `Xvfb`, so you can watch. |
| `--host-bus` | Share your D-Bus session instead of getting a private one. This also turns off the accessibility tree, so the session uses OCR only. |
| `--portal {gtk,gnome,cosmic,kde}` | Make file-chooser portals open inside the session. Cannot be combined with `--host-bus`. |
| `--env K=V` | Set an environment variable for the application. Repeatable. |
| `--no-window-wait` | Return once the compositor is up, for commands that never open a window. |
| `--timeout SECONDS` | How long to wait for the window (default 40). |
| `--idle-timeout SECONDS` | Stop drawing a headless session after this long without a harness command (default 10, at least 1). `0` keeps it drawing. See [Idle sessions](#idle-sessions). |

`list` shows sessions, whether each is live, asleep or dead, and how much CPU
each is using right now. `stop [NAME]` tears one down. `env [NAME]` prints
`export` lines for the session's `WAYLAND_DISPLAY`, `NIRI_SOCKET`, private
`DBUS_SESSION_BUS_ADDRESS` and `XDG_RUNTIME_DIR`, so you can point your own tools at it:
`eval "$(niri-harness env)"`. Like every other command, these pick the only
running session when you do not name one. Everything you start from that shell
afterwards belongs to the session, and `stop` and `gc` end it along with the
session.

For scripts, prefer `niri-harness --session NAME exec -- COMMAND [ARG...]`. It
refuses to run anything unless that session is live, and it removes the
caller's own `WAYLAND_DISPLAY`, `NIRI_SOCKET`, `DISPLAY`, `XAUTHORITY` and bus
address instead of layering the session's on top. So a helper whose session
failed to start fails too, instead of acting on your desktop. It wakes the
session before the command starts, but does not keep it awake while the command
runs, so an application started this way still lets the session go to sleep.
Pass `exec --keep-awake` for a command that reads the screen itself and needs
current frames the whole time.

Everything started through `exec` or from a shell set up with `env` carries the
session's private runtime, and `stop` and `gc` end it with the session. That
includes daemons it leaves running, such as a build server or `tmux new -d`, even
if other work outside the session has come to rely on them. Start shared daemons
outside the session.

Each private bus gets its own runtime directory, with access restricted to your
user. Its document portal mounts live there, so stopping a nested session cannot
remove the host desktop's document mount and prevent Flatpak apps from launching.
`WAYLAND_DISPLAY` points to the nested compositor's socket by absolute path.
`stop` ends everything that carries the private runtime, including the bus
daemon and the services it activated (document portal, permission store,
gvfs), which outlive the session otherwise. It then unmounts their FUSE
filesystems, lazily if they are busy, and removes the directory. If a
filesystem still cannot be unmounted, it leaves the directory in place and
reports its path. A command that runs `stop` from inside the session, through
`exec`, is not ended along with it.

`gc` cleans up after sessions that are over: dead records, and private runtimes
no running session uses, with the processes and mounts still in them. Each
runtime holds a `.niri-harness-live` file that its session's compositor keeps
locked while it runs. A runtime counts as in use while that lock is held, or
while the compositor that made it is running, whichever state directory or pid
namespace that session was started in. `gc` only removes directories holding
that file, so another tool's `nh-*` directory is never touched. Runtimes
changed in the last minute are left alone as well; `--grace SECONDS` changes
that, down to 5 seconds. `gc --dry-run` counts what would go without touching
anything. It never touches the desktop's own runtime or the services in it.

`--env XDG_RUNTIME_DIR=...` is rejected for private sessions. `--host-bus` keeps
the desktop's runtime and the inherited bus. A harness command run inside a
session always works in the desktop's runtime, so it finds the same sessions as
one run outside.

### 2. Look

```console
$ niri-harness observe
```

This prints the window it is looking at, then every control or text run it can
find. Each one has a reference: `aN` for controls from the accessibility tree
and `tN` for text read off the screen. Anything unusual gets a line of its own:
a repair `heal` made, `painted=False` for a near-blank window (often a stuck
app, though a dark, empty terminal looks the same), or why the accessibility
tree was not used. `--no-text` skips OCR. The frame it looked at is saved as
`ROOT/shots/_observed.png`.

### 3. Act

| Command | What it does |
| --- | --- |
| `click TARGET` | Click. `--double`, `--button right\|middle`, `--stale-ok` to reuse the last `observe` instead of looking again. |
| `hover TARGET` | Move the pointer onto a target without clicking, for tooltips and hover states. `--stale-ok`. |
| `type TEXT` | Type literal text into the focused widget. Tab and a line ending (`\n`, `\r` or `\r\n`) press Tab and Enter; other control characters are refused. `--stdin` reads the text from stdin instead, and reports only its length, even in errors, for secrets. A trailing newline there presses Enter too, so use `printf %s "$secret"` rather than `echo` unless you want to submit. |
| `key CHORD...` | Press chords, e.g. `key ctrl+s`, `key ctrl+shift+w Escape`. |
| `scroll v\|h NOTCHES` | Scroll; `--at TARGET` moves the pointer there first. |
| `drag FROM TO` | Press at one target, move to another, release. `--steps`, `--button`. |
| `wait TEXT` | Block until text appears, or until it disappears with `--gone`. `--timeout`. |
| `shot NAME` | Save a screenshot. `--scale`, `--region LEFT,TOP,RIGHT,BOTTOM`. |
| `heal` | Close an open Overview, focus and maximise the window, and report what it repaired. Also runs before every action. |
| `logs` | Show the end of the application's output. `--lines`. |

`click`, `hover`, `type`, `key`, `scroll` and `drag` accept `--settle SECONDS` to wait
for the UI to settle and `--shot NAME` to keep the resulting frame. Each prints
one line: what it did and how much of the frame changed.

```text
click a1 push button 'Save' at 76,17: changed 4.2%
type 'hello': no change (0.03% differs, within noise)
key ctrl+s: no change
```

A handful of typed characters in a large window can fall under the noise
floor, which is why that case gets its own wording. `--json` gives the exact
`frame_changed_fraction` and `changed`.

Keys are pressed as on a physical US keyboard: each on its own key, with
modifiers pressed as keys, so an application that reads physical keys sees the
same thing as one that reads characters. A key in a chord is a keysym name
(`Escape`, `F5`, `Left`, `exclam`, `KP_1`, matched in any case), a single
character (`!`, `é`), or one of `ctrl`/`control`, `shift`, `alt`,
`super`/`logo`/`win`, `altgr`, `capslock`, `enter`, `esc`, `pageup`/`pgup`,
`pagedown`/`pgdn`, `del` and `ins`. A letter names its key, as shortcuts are
written, so `ctrl+S` is `ctrl+s`; add `shift` for a capital. A shifted symbol is
pressed with shift, so `key ctrl+exclam` and `key ctrl+shift+1` send the same
keys, and a keypad key that needs NumLock gets it. The plus key is `ctrl++` or
`ctrl+plus`. A lock such as Caps Lock lasts until the end of the `key` command
that set it. If any chord in a command is invalid, none of them is pressed. A
character the US layout lacks, in `type` or in a chord, is delivered on a key
the layout leaves empty or uses for a media key: it arrives as that character,
but on a key whose physical code is not a character's.

### Targets

A target can be:

- **A label**, such as `"Open repository"`. Matching ignores case, and an exact
  match beats a substring match. A substring that matches more than one thing
  is an error that lists the candidates. When a label appears more than once,
  the harness prefers an operable control over plain text, then an enabled
  control over a disabled one, then reading order. The output names the ones it
  skipped.
- **A reference** from the last `observe`, such as `a14` or `t3`.
- **Coordinates**: `640,480`, in the same framebuffer pixels that `observe`
  reports. In a headless session these equal logical pixels. Under
  `--backend window` the output may be scaled, and the harness converts for
  you.

The harness refuses to click a control the application reports as disabled.
Pass its coordinates if you want to click it anyway.

OCR sometimes glues an icon onto a label, so you might see `M © src/main.rs`.
Substring matching means `click src/main.rs` still works.

### Shared options

These go before the command, or after it when the command uses them:
`niri-harness observe --json` and `niri-harness --json observe` are the same.

| Option | Effect |
| --- | --- |
| `--session NAME` | Which session to use. Optional when only one is running. |
| `--window TEXT` | Act on the window whose app id or title contains `TEXT`. |
| `--json` | Print the same result as JSON. |
| `--no-heal` | Skip the focus and maximise step. Use this when a dialog is open. |
| `--observer auto\|a11y\|ocr` | Where labels come from (see below). |

## How it finds controls

With `--observer auto` (the default), the harness asks the application's
accessibility tree first. The tree gives names, roles and enabled state, and
reading it takes about a hundred milliseconds, against roughly a second for an
OCR pass. Each session has its own accessibility bus, so only its own windows
show up.

Trees are often incomplete. Terminals, games and canvases usually expose
nothing, and some toolkits leave items unnamed; GTK4 menu items are a common
case. So `auto` also reads the screen, merges the two sources, and drops OCR
readings that repeat a control the tree already described. Before reporting a
label as missing, it always checks the screen too.

- `--observer a11y` uses only the tree. It is the fastest option and the one to
  use in tight loops. It refuses `wait --gone` for a label it has never seen,
  because a label missing from the tree may still be on screen.
- `--observer ocr` uses only the screen.

Accessibility coordinates are relative to the window, and Wayland does not tell
a client where its window sits. The harness only trusts tree coordinates when
it can place the window: when the window fills the output, which `heal`
ensures, or when it is floating and niri reports its position. Otherwise it
falls back to OCR. When the tree was available but not used, `observe` says
why.

## Isolation

Each session gets:

- **Its own compositor.** By default niri draws into a private `Xvfb`, so no
  window appears on your desktop. This also keeps the app fast. A hidden host
  window stops being painted, so input stalls; measured here, a click took
  3.7 s with a host window and 64 ms headless.
- **Its own input devices.** Pointer and keyboard input go through virtual
  devices on the nested compositor only.
- **Its own D-Bus session.** Without one, single-instance apps such as
  `gnome-text-editor` would pass their work to the copy already running on your
  desktop and exit.
- **Its own accessibility bus**, when `at-spi2-core` is installed and
  `--host-bus` is not used.

Screenshots use the screencopy protocol rather than niri's screenshot
action, so they never touch your clipboard or send notifications.

For one output at the origin with `Normal` or `Flipped180` transform, the
`vcap` client retains the complete physical-mode SHM buffer. This avoids
grim's fractional-scale composite canvas, whose integer dimensions can omit
the last physical row. The client requires wl_output v4, wlr-screencopy v3,
little-endian XRGB8888, and a frame of at most 64 MiB. It refuses changed
output identity/mode, unsupported flags, invalid stride or incomplete data.
Buffer Y-inversion and output reflection are handled independently without
resizing pixels. A selected raw capture never falls back after failure.
Other transforms and multiple active outputs retain the existing grim path.

`vcap` uses the existing Wayland client build dependencies and the vendored
MIT wlr-screencopy protocol XML (wayland-protocols-wlr 0.3.12). Build it with
`make`; a missing binary produces an explicit error instead of a partial
frame. A full physical raster does not establish successful input delivery:
the caller must still verify current geometry, containment and the intended
target response.

`stop` kills the session's whole process group, including the
accessibility bus, which otherwise outlives the app. Before it signals the
group, it checks both the recorded pid and that process's start time, so a
stale record can never kill an unrelated process that has reused the pid. It
then ends every process started with the session's private runtime, which it
recognises by that directory in the process's environment.

The nested niri config (`share/nested.kdl`) turns off animations, hot corners,
gaps and key repeat. Screenshots then show settled frames, the pointer cannot
open the Overview by accident, and injected keystrokes are not read as held
keys.

## Idle sessions

Nothing paces a headless session. The nested compositor redraws as soon as
the application commits a frame, and the X server behind it has no refresh
to wait for. So an application that animates anything, such as a spinner,
keeps the compositor drawing whole frames in software as fast as it can. With
a GTK spinner at 1600x1000, that measured 5 to 11 CPUs for the compositor,
against 1% for the application, for as long as the session ran.

So a headless session that goes `--idle-timeout` seconds (default 10) without
a harness command goes to sleep. The harness powers off its output, as a
desktop does for a screen nobody is looking at. The compositor then stops
drawing and lets the application draw once a second, which costs close to
nothing. Every command that looks at or acts on a session wakes it first and
gives the application a moment to redraw, so `observe`, `shot`, `wait` and the
actions see what it would have shown had it stayed awake. Pointer and keyboard
input also wake it.

While it sleeps, a screenshot taken directly with `grim` still works, but it
can be up to a second behind the application. To drive the session with your
own tools, run them with `niri-harness exec --keep-awake`, which keeps it awake
until they exit, along with any background process that inherits their open
files. Plain `exec` only wakes it, which is right for starting the
application. `list` shows which sessions are asleep. Pass `--idle-timeout 0`
to keep a session drawing all the time, for example to record it.

While awake, a headless compositor draws in llvmpipe with two rasterizer
threads (`LP_NUM_THREADS=2`) instead of one per CPU, which measured about a
third less CPU on an animating client. Set `LP_NUM_THREADS` before `start` to
change it.

A headless session's compositor also runs under the process name `niri-nested`. Priority
daemons such as ananicy-cpp can raise the priority of any process named `niri`,
taking it for your desktop. Under its own name, a session keeps the priority
of whoever started it, and never runs ahead of that caller's own builds.

## Troubleshooting

- **A dialog keeps losing focus.** `heal` focuses the main window before every
  action. Pass `--no-heal` while you work with a modal dialog.
- **`click` says `no change`.** Either the click did nothing, which is worth
  investigating, or the UI needed longer. Retry with `--settle 2`.
- **`start` fails with "exited with status N without mapping a window".**
  Read the output it prints, or the whole of `ROOT/session.log`; the error
  names the file. If the app is single-instance, check that you did not pass
  `--host-bus`.
- **`stop` says "runtime retained at ...", or `$XDG_RUNTIME_DIR` fills up with
  `nh-*` directories.** Run `niri-harness gc`. It also cleans up after sessions
  that crashed or were never stopped.
- **A control is missing from `observe`.** It may be disabled, off screen, or
  unreadable to OCR at the current size. Try `--observer ocr`, or a larger
  `--width`.

## Self-test

```console
$ make check
```

`python3 -I -B tests/raw_capture.py` runs only the offline capture regressions.
It fakes the capture process/output IPC and never connects to a display.

Unit tests cover label matching, merging the tree with OCR, per-window
attribution, process-group cleanup, and OCR of both dark-on-light and
light-on-dark text. End-to-end tests start real nested sessions. They check
that a terminal's output can be read back, that a bad command fails fast, that
a session does not share your D-Bus session, that a headless session maps no
host window, that a GTK app can be driven through its tree without reading any
pixels, that `stop` leaves no processes or mounts behind even after the
compositor crashed, and that `gc` clears a crashed session while keeping a live
one.

Tests whose dependencies are missing are skipped, with a message. The
`--backend window` test also skips by default because it maps a window on your
desktop. Set `NIRI_HARNESS_TEST_HOST_WINDOW=1` to run it.

## Layout

```
bin/niri-harness      the CLI
share/a11y_probe.py   reads a session's accessibility tree (run as a subprocess)
share/nested.kdl      nested niri configuration
src/vptr.c            virtual pointer injector
src/vkbd.c            virtual keyboard injector for text and key chords
protocols/            Wayland protocol XML for the injectors
tests/                self-test
```

Session records live in `$XDG_RUNTIME_DIR/niri-harness`. Set
`NIRI_HARNESS_STATE` to use a different directory. A session's root holds
`session.log` (the application's output, which `logs` reads), `bus.log` (its
private D-Bus daemon and the services that daemon starts),
`compositor.log`, and `shots/`.
