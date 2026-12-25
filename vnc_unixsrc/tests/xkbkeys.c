/*
 * xkbkeys.c: a window that has the keyboard focus, and prints the keysym
 * of each key pressed in it as an application sees it (Xlib's
 * XLookupString, which goes by XKB's map when the server has XKB): one
 * "key HEX" line a press.  "ready" once it has the focus.  It follows
 * changes of the keymap, and ends when its input does.
 *
 *   cc -o xkbkeys xkbkeys.c -lX11
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 D. Kevin Cameron
 */
#include <stdio.h>
#include <unistd.h>
#include <sys/select.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

int
main(void)
{
    Display *dpy = XOpenDisplay(NULL);
    XSetWindowAttributes swa;
    Window win;
    XEvent e;
    int fd;

    if (!dpy) {
	fprintf(stderr, "cannot open the display\n");
	return 2;
    }
    swa.background_pixel = WhitePixel(dpy, 0);
    swa.override_redirect = True;
    swa.event_mask = KeyPressMask | ExposureMask | FocusChangeMask;
    win = XCreateWindow(dpy, DefaultRootWindow(dpy), 10, 10, 300, 100, 0, CopyFromParent, InputOutput,
			CopyFromParent, CWBackPixel | CWOverrideRedirect | CWEventMask, &swa);
    XMapRaised(dpy, win);
    do
	XWindowEvent(dpy, win, ExposureMask, &e);
    while (e.type != Expose);
    XSetInputFocus(dpy, win, RevertToParent, CurrentTime);
    XSync(dpy, False);
    printf("ready\n");
    fflush(stdout);

    fd = ConnectionNumber(dpy);
    for (;;) {
	fd_set r;

	while (XPending(dpy)) {
	    XNextEvent(dpy, &e);
	    if (e.type == MappingNotify)
		XRefreshKeyboardMapping(&e.xmapping);
	    else if (e.type == KeyPress) {
		char buf[16];
		KeySym ks = NoSymbol;

		XLookupString(&e.xkey, buf, sizeof buf, &ks, NULL);
		printf("key %lx\n", (unsigned long) ks);
		fflush(stdout);
	    }
	}
	FD_ZERO(&r);
	FD_SET(fd, &r);
	FD_SET(0, &r);
	if (select(fd + 1, &r, NULL, NULL, NULL) < 0)
	    break;
	if (FD_ISSET(0, &r)) {
	    char c;

	    if (read(0, &c, 1) <= 0)
		break;
	}
    }
    XCloseDisplay(dpy);
    return 0;
}
