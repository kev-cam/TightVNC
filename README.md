# TightVNC 1.3.11 for Unix, with Xpra window sharing

This is the last TightVNC release for Unix (1.3.10, March 2009) — the
`Xvnc` X server, `vncviewer`, `vncpasswd`, `vncconnect` and the `vncserver`
script — kept building on current systems, with one addition: the server
can share its windows one by one with [Xpra](https://xpra.org) clients,
next to showing the whole desktop to VNC viewers. The server, the
`vncserver` script and `vncviewer` call themselves 1.3.11; the server and
the script also say which commit they were built or installed from (see
[Which build is running](#which-build-is-running)).

Only `vnc_unixsrc` is built and tested here. `vnc_winsrc` and `vnc_javasrc`
are the 1.3.10 Windows and Java sources as released, untouched.

## What is in the history

1. The TightVNC releases up to 1.3.10, as kept by
   [TurboVNC/tightvnc](https://github.com/TurboVNC/tightvnc).
2. Debian's patches as of package `1:1.3.10-11`, one commit per patch with
   its author and description (`Debian-Patch:` in the message says which):
   a build system of plain Makefiles in place of imake, the fixes for nine
   CVEs, 64 bit and other architecture fixes, builds with current gcc.
3. Our work: Xpra window sharing in `Xvnc`, tests, fixes.

Other people's later work is brought in with
[diaspora](https://github.com/kev-cam/diaspora); `diaspora.conf` names the
peers and the tests an import has to pass.

## Building

The X server needs a C compiler, zlib and libjpeg, and for RENDER pixman:

```
sudo apt install libjpeg-dev zlib1g-dev libpixman-1-dev pkg-config
cd vnc_unixsrc
smak server            # or: make server
```

gives the X server, `Xvnc/programs/Xserver/Xvnc`, and `vncpasswd`: what a
machine that runs the server needs. Where `pkg-config` finds no pixman, the
server is built without RENDER, and runs as before.

`smak` with no target builds everything the machine has the headers for
and says what it left out: `vncviewer` wants the X toolkit and `vncconnect`
Xlib, which a machine that only runs the server may not have.

```
sudo apt install libx11-dev libxext-dev libxt-dev libxaw7-dev libxmu-dev
```

Without zlib's or libjpeg's headers the build stops at once and says so.

The compiler is told `-std=gnu90` unless `CFLAGS` is set: gcc 14 and later
take this code as nothing newer. Build from `vnc_unixsrc` or
`vnc_unixsrc/Xvnc`, not from a directory further down: the definitions the
whole server is compiled with are exported from there.

## Installing

```
sudo make install                 # into /usr/local
sudo make install PREFIX=/usr     # over a distribution's tightvncserver
make uninstall                    # with the same PREFIX: takes them away again
```

installs what has been built (it builds nothing itself) under the names
Debian uses, which are the names the `vncserver` script in this tree runs:

| built | installed as |
|---|---|
| `Xvnc/programs/Xserver/Xvnc` | `bin/Xtightvnc` |
| `vncserver` (a script) | `bin/tightvncserver` |
| `vncpasswd/vncpasswd` | `bin/tightvncpasswd` |
| `vncconnect/vncconnect` | `bin/tightvncconnect` |
| `vncviewer/vncviewer` | `bin/xtightvncviewer` |
| `Xvnc/programs/Xserver/hw/vnc/xpra-relay.so` | `lib/tightvnc/xpra-relay.so` (the one it replaces kept as `.prev`) |

and their manual pages in `share/man/man1`. After a `git pull`, run `make`
before `make install`: install stops if a source has changed since it was
compiled, or if the server's last build did not get as far as linking, so
that it cannot put in the programs from before the change. On a machine that has
Debian's `tightvncserver` package, the default `/usr/local` is enough to
switch over without touching the package: `/usr/local/bin` comes before
`/usr/bin` on the usual `PATH`, so `tightvncserver` and the `Xtightvnc` it
starts are then these. Check with `command -v Xtightvnc`; a service that
starts the server by its full path, or with a `PATH` of its own, has to be
pointed at the new one. `/etc/tightvncserver.conf` is read if it is there
and is not installed.

### Which build is running

```
$ tightvncserver -version
TightVNC Server version 1.3.11 (build 7a04f5d)
Xvnc version TightVNC-1.3.11 (build 7a04f5d)
```

The first line is the script, with the commit it was installed from; the
second is what `Xtightvnc -version` says, with the commit the server was
built from. After the commit, `-dirty` means files under `vnc_unixsrc`
had changes not committed, and `-unchecked` that git could not be asked
about changes, so the commit was read from `.git`: the checkout belongs to
another user than the one who built or installed (git then refuses to
look, unless root runs it through the owner's own `sudo`), or git is
missing. `unknown`: sources that are not a checkout, or a checkout whose
`.git` cannot be read without git (reftable refs). A
session's log (`~/.vnc/host:N.log`) starts with the server's line, and an
Xpra client's `xpra info` shows it as `tightvnc`. Debian's `Xtightvnc
-version` says `TightVNC-1.3.10`, with no build (and Debian's
`tightvncserver` has no `-version`).

## Running

`tightvncserver :1` as with any TightVNC; options the script does not know
go on to the X server, so

```
tightvncserver :1 -geometry 3200x2000 -xpra
```

is a desktop for VNC viewers whose windows Xpra clients can attach to as
well. Or the X server directly (`Xvnc` in the build tree, `Xtightvnc`
installed):

```
Xtightvnc :1 -geometry 3200x2000 -depth 24 -rfbauth ~/.vnc/passwd -xpra
```

## Sharing windows with Xpra

| option | |
|---|---|
| `-xpra` | listen on `~/.xpra/<host>-<display>`, where `xpra attach :N` and `xpra list` look |
| `-xprasocket path` | listen on this unix socket |
| `-xpraport port` | listen on this TCP port, loopback only (there is no authentication: tunnel it) |

```
xpra attach :1                           # same machine
xpra attach ssh://host/1                 # xpra installed on both ends
ssh -L 14501:localhost:14501 host        # -xpraport 14501: no xpra needed on host
xpra attach tcp://localhost:14501/
```

Every top level window of the VNC desktop becomes a window on the desktop
the client runs on, with its title, placed and resized by that desktop's
window manager; menus and other popups follow their window. Keys and
pointer go back to the window they were made in. A VNC viewer can be
connected at the same time. `xpra list`, `info`, `version` and `id` work;
`xpra stop` is refused. One client shows the windows at a time, and a new
one takes over, as with any Xpra server. Tested with the xpra 6.5.5 and 7.0 clients.

**What to know.** This X server is from before the Composite extension: it
keeps one picture of the screen, so a window's pixels exist only where the
window is visible, and only that part can be sent.

- With no window manager running, `Xvnc` keeps the windows apart: one that
  would cover another, or reach off the screen, is moved to a free part of
  the screen. Its place on the VNC screen means nothing to an Xpra client,
  but the screen must be big enough for the windows side by side, hence a
  generous `-geometry` (the framebuffer costs four bytes a pixel).
- Under a window manager the windows stay where they are. The one given
  the focus is raised, and what was covered arrives as it is repainted.
  One that goes to another page or desk of the window manager, or is
  minimised, comes back where the client last had it.
- A window cannot be made larger than the screen.

The pointer takes the shape the application gives it.

**Clipboard.** CLIPBOARD and PRIMARY are shared both ways with the Xpra
client (the stock one, or `xpra-view`): copy in either place, paste in the
other. Contents travel only when something is pasted, so copying costs
nothing; large ones (INCR) are fine, up to 16 MB. When the client leaves,
what it had copied is let go here at once, so nothing waits for it. This
is separate from TightVNC's own cut text for VNC viewers, which still goes
through `CUT_BUFFER0` as before: there, only programs that use the cut
buffer, such as xterm, exchange text with the viewer; GTK programs such as
mate-terminal do not.

The server has XFIXES (version 4): GTK applications hear that the
clipboard has changed, wherever the copy was made, so their Paste menus
and shortcuts follow it; screen sharing and the like can ask for the
pointer's image, and regions and cursor names are there too.

The server has RENDER (version 0.11), drawn by pixman: anti-aliased text
(Xft, so GTK, Qt and the like), compositing with alpha, gradients,
transforms, trapezoids and the PDF blend modes, and cursors of ARGB images.
What RENDER draws is sent to VNC viewers and Xpra clients like any other
drawing. Beside the 24-bit screen there are pixmaps of depths 4, 8, 15, 16
and 32, which RENDER's clients want (and, with Composite, windows of depth
32). Animated
cursors (a busy pointer, say) run their frames on the screen, and each
frame goes to VNC viewers and Xpra clients; Xpra clients get ARGB cursors
in full colour. RENDER's drawing is not kept in the backing store.

The server has DAMAGE (version 1.1) and, with RENDER, Composite (version
0.4) on a 32-bit screen (the default 24-bit depth is one). A compositing
manager (xcompmgr is tested) runs on it: windows are drawn in pixmaps
of their own, and what the manager puts together on the screen (windows of
the ARGB visual blended over what is under them, say) is sent to VNC
viewers and Xpra clients. Windows redirected automatically are put
on the screen by the server itself. Without pixman, or at depth 8 or 16,
there is no Composite.

The server has XKEYBOARD (XKB). The keymap is the one XKB's rules give
(evdev, pc105, us by default; `-xkblayout`, `-xkbvariant`, `-xkboptions`,
`-xkbmodel` and `-xkbrules` choose another), compiled by xkbcomp from the
XKB data (Debian's x11-xkb-utils and xkb-data); without them the server
falls back to its own keymap. Clients can change it (`setxkbmap de`).
VNC viewers and Xpra clients send keysyms: each is typed on the key of the
current keymap that has it, with Shift, AltGr and the like pressed or let
go around the key as its level needs, Caps Lock and Num Lock left as they
are; a keysym no key has is given a key that has nothing. `-kb` turns XKB
off. Compiled keymaps go in a directory of the server's own (mode 0700),
removed when it exits.

**Choosing applications.** A client can be shown some of the desktop's
applications instead of all of them, which is what `xpra-view --app` and
`--choose` do (`xpra attach` is shown everything, as before). An
application is an X client connection. The client is sent the list of the
applications that have windows, with each one's process id (asked of the
socket, so Xt programs have one too), command line, class, title and
number of windows, and chooses; `xpra-view --list` only asks for the list,
which disturbs nobody. Shown are the chosen applications' windows, their
dialogs and menus, and a helper's: another connection with a window
transient for one of theirs, such as a portal's file chooser. A prompt
that names no window (pinentry, polkit) has to be chosen itself. An
application stays listed and chosen while its connection lasts, also when
it has no window or only minimised ones. Keys typed in a chosen window
reach it even when a program not shown has taken the focus (they are
dropped while one not shown holds the keyboard: a menu or a password
prompt the client cannot see), and what a program not shown copies stays
in the desktop, for the client's pastes too. A program without windows
is not one of those: xclip, a clipboard manager (also with what it takes
over from a program not shown), a program that copies before it maps its
first window, or one that lives in the system tray. The TCP port answers
the list to any local user, as it lets any local user take the session
over.

**Lending files.** A program in the desktop can lend the Xpra client
files to read: xpra-tools' `xpra-player FILE` has a video played by the
player where the desktop is viewed, through `xpra-view` and a `chanfs`
there (the libfuse fork's), which mounts what is lent as ordinary files,
read as they are played. The relay listens on an abstract unix socket,
named in the root window's `_TIGHTVNC_FILES`, which only the server's own
user can connect to; a program sends one line (`chanfs1 PATH`), and if the
client attached said `tightvnc.files` in its hello, the relay answers
`ok N` and passes the bytes both ways in `chanfs` packets, reading
nothing of them (no file is read in the X server). Otherwise it answers
`no WHY`, and xpra-player plays the file in the desktop. A channel
closes when either end closes it, and with the client.

Not there yet: the bell, lossy encodings (windows are sent losslessly,
LZ4 compressed), authentication on the TCP port.

The code: `hw/vnc/xpra_wire.c` is the wire format (packets, rencodeplus,
LZ4) and nothing else; `hw/vnc/xpra.c` is the server side (the clipboard is its own section: as
the server is not an X client, it watches SetSelectionOwner,
ConvertSelection, SendEvent and ChangeProperty on their way to the dix;
who runs each application is asked of its socket, `SO_PEERCRED`, when the
dix's ClientStateCallback says the connection is set up).
Both under
`vnc_unixsrc/Xvnc/programs/Xserver`.

## Tests

```
cd vnc_unixsrc
smak check                                   # all of them
tests/run-tests --list
tests/run-tests typing popup                 # some
```

Each test starts an `Xvnc` on a display of its own, runs X programs on it
and drives it over both protocols: an Xpra client written for the purpose
keeps a picture of every window from what it is sent, an RFB client
fetches the framebuffer, and the two have to agree pixel for pixel. Also
tested: typing, clicking, menus, resizing, closing, a second client taking
over, the X server's reset, a VNC viewer across that reset, malformed
input, a window manager, a client that falls behind (the server is given
a lower limit for that, through `TIGHTVNC_TEST_XPRA_BACKLOG`, which is
for the tests only), titles in COMPOUND_TEXT, the real `xpra` client
under `Xvfb`, choosing
applications (with `tests/appwin.c`, built for the tests: a window, and a
dialog and a popup on a signal), and `make
install` followed by a session started with the installed
`tightvncserver` script. A test
whose programs are not installed (`xterm`, `xclock`, `xmessage`,
`xwininfo`, a window manager, `xpra`, `Xvfb`) is skipped.

`tests/wire_test.c` tests the wire format alone and is built with
`-fsanitize=address,undefined` where the compiler has it. To run
everything against a server built that way:

```
CFLAGS="-g -O1 -std=gnu90 -fsanitize=address" LDFLAGS=-fsanitize=address smak server
ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 tests/run-tests
```

## Licence

GNU General Public License, version 2 or later: `vnc_unixsrc/LICENCE.TXT`.
The X server parts carry the X Consortium's and XFree86's notices.
