/*
 * argb.c: a blue window, and over it a window of the ARGB visual, half
 * of it half-transparent red, half opaque green, for a compositing manager
 * to put together.  "drawn" is printed when they are up; each "yellow" it
 * reads fills part of the blue window yellow, then "drawn" again; it ends
 * with its input.
 *
 *   cc -o argb argb.c -lX11
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 D. Kevin Cameron
 */
#include <stdio.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

int
main(void)
{
    Display *dpy = XOpenDisplay(NULL);
    XSetWindowAttributes swa;
    XVisualInfo vi;
    Window root, under, argb;
    GC gc;
    XEvent e;
    char line[64];

    if (!dpy)
	return 2;
    root = DefaultRootWindow(dpy);
    if (!XMatchVisualInfo(dpy, 0, 32, TrueColor, &vi)) {
	printf("no ARGB visual\n");
	return 2;
    }
    swa.background_pixel = 0x0000ff;
    swa.override_redirect = True;
    swa.event_mask = ExposureMask;
    under = XCreateWindow(dpy, root, 450, 50, 160, 120, 0, CopyFromParent, InputOutput, CopyFromParent,
			  CWBackPixel | CWOverrideRedirect | CWEventMask, &swa);
    XMapWindow(dpy, under);
    swa.colormap = XCreateColormap(dpy, root, vi.visual, AllocNone);
    swa.border_pixel = 0;
    swa.background_pixel = 0x80800000;		/* half-transparent red, premultiplied */
    argb = XCreateWindow(dpy, root, 470, 70, 100, 60, 0, 32, InputOutput, vi.visual,
			 CWColormap | CWBorderPixel | CWBackPixel | CWEventMask | CWOverrideRedirect, &swa);
    XMapWindow(dpy, argb);
    do
	XWindowEvent(dpy, argb, ExposureMask, &e);
    while (e.type != Expose);
    gc = XCreateGC(dpy, argb, 0, NULL);
    XSetForeground(dpy, gc, 0xff00ff00);	/* opaque green */
    XFillRectangle(dpy, argb, gc, 50, 30, 50, 30);
    XFreeGC(dpy, gc);
    gc = XCreateGC(dpy, under, 0, NULL);
    XSetForeground(dpy, gc, 0xffff00);
    XSync(dpy, False);
    printf("drawn\n");
    fflush(stdout);
    while (fgets(line, sizeof line, stdin)) {
	if (strncmp(line, "yellow", 6))
	    continue;
	XFillRectangle(dpy, under, gc, 0, 100, 160, 20);
	XSync(dpy, False);
	printf("drawn\n");
	fflush(stdout);
    }
    XCloseDisplay(dpy);
    return 0;
}
