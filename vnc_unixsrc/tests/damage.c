/*
 * damage.c: the DAMAGE extension of the server in $DISPLAY.  One line a
 * check; exit status 0 when all pass, 1 when one fails, 2 when the server
 * cannot be reached or has no DAMAGE.
 *
 *   cc -o damage damage.c -lXdamage -lXfixes -lXrender -lX11
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 D. Kevin Cameron
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrender.h>

static Display *dpy;
static int failed, dmgEvent, dmgError;

static void
check(int ok, const char *what)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
	failed = 1;
}

static int
on_error(Display *d, XErrorEvent *e)
{
    char text[128];

    XGetErrorText(d, e->error_code, text, sizeof text);
    printf("  (X error: %s, request %d.%d)\n", text, e->request_code, e->minor_code);
    failed = 1;
    return 0;
}

static double
now(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

/*
 * The DamageNotify events of d in the next `wait` seconds (after a sync):
 * how many, and the bounding box of their areas.
 */
static int
collect(Damage d, double wait, XRectangle *box)
{
    double end = now() + wait;
    int n = 0, x1 = 1 << 30, y1 = 1 << 30, x2 = -(1 << 30), y2 = -(1 << 30);
    XEvent e;

    XSync(dpy, False);
    while (now() < end) {
	if (!XPending(dpy)) {
	    usleep(5000);
	    continue;
	}
	XNextEvent(dpy, &e);
	if (e.type == dmgEvent + XDamageNotify) {
	    XDamageNotifyEvent *de = (XDamageNotifyEvent *) &e;

	    if (de->damage != d)
		continue;
	    n++;
	    if (de->area.x < x1) x1 = de->area.x;
	    if (de->area.y < y1) y1 = de->area.y;
	    if (de->area.x + de->area.width > x2) x2 = de->area.x + de->area.width;
	    if (de->area.y + de->area.height > y2) y2 = de->area.y + de->area.height;
	}
    }
    if (box) {
	if (n) {
	    box->x = x1; box->y = y1; box->width = x2 - x1; box->height = y2 - y1;
	} else
	    memset(box, 0, sizeof *box);
    }
    return n;
}

static int
is_box(XRectangle *b, int x, int y, int w, int h)
{
    if (b->x == x && b->y == y && b->width == w && b->height == h)
	return 1;
    printf("  (damage %dx%d+%d+%d, not %dx%d+%d+%d)\n", b->width, b->height, b->x, b->y, w, h, x, y);
    return 0;
}

int
main(void)
{
    int major = 0, minor = 0, n;
    Window win;
    Pixmap pm;
    GC gc;
    Damage d, dp;
    XRectangle b;
    XEvent e;
    XSetWindowAttributes swa;

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
	fprintf(stderr, "cannot open the display\n");
	return 2;
    }
    XSetErrorHandler(on_error);
    if (!XDamageQueryExtension(dpy, &dmgEvent, &dmgError) || !XDamageQueryVersion(dpy, &major, &minor)) {
	printf("FAIL  the server has no DAMAGE\n");
	return 2;
    }
    check(major == 1 && minor >= 1, "DAMAGE version 1.1 or later");
    printf("  (version %d.%d)\n", major, minor);

    swa.background_pixel = WhitePixel(dpy, 0);
    swa.event_mask = ExposureMask;
    win = XCreateWindow(dpy, DefaultRootWindow(dpy), 40, 40, 200, 150, 0, CopyFromParent,
			InputOutput, CopyFromParent, CWBackPixel | CWEventMask, &swa);
    XMapWindow(dpy, win);
    do
	XNextEvent(dpy, &e);
    while (e.type != Expose);
    gc = XCreateGC(dpy, win, 0, NULL);
    XSetForeground(dpy, gc, BlackPixel(dpy, 0));

    /* raw rectangles: what is drawn, in the window's coordinates */
    d = XDamageCreate(dpy, win, XDamageReportRawRectangles);
    collect(d, 0.2, NULL);
    XFillRectangle(dpy, win, gc, 10, 20, 30, 40);
    n = collect(d, 0.5, &b);
    check(n >= 1 && is_box(&b, 10, 20, 30, 40), "a rectangle filled in a window is reported, where it is");

    XDrawLine(dpy, win, gc, 50, 60, 90, 60);
    n = collect(d, 0.5, &b);
    check(n >= 1 && b.x <= 50 && b.x + b.width >= 91 && b.y <= 60 && b.y + b.height >= 61 &&
	  b.width <= 45 && b.height <= 4, "a line is reported, and no more than its box");

    /* outside the window: nothing */
    XFillRectangle(dpy, win, gc, 300, 300, 10, 10);
    check(collect(d, 0.3, NULL) == 0, "drawing outside the window is not");

    /* clipped by the GC: only what is drawn */
    {
	XRectangle clip = { 100, 100, 5, 5 };

	XSetClipRectangles(dpy, gc, 0, 0, &clip, 1, Unsorted);
	XFillRectangle(dpy, win, gc, 90, 90, 40, 40);
	n = collect(d, 0.5, &b);
	check(n >= 1 && is_box(&b, 100, 100, 5, 5), "drawing through a GC's clip is reported as clipped");
	XSetClipMask(dpy, gc, None);
    }

    XCopyArea(dpy, win, win, gc, 0, 0, 20, 20, 150, 100);
    n = collect(d, 0.5, &b);
    check(n >= 1 && is_box(&b, 150, 100, 20, 20), "CopyArea into the window is reported");

    XClearArea(dpy, win, 5, 5, 10, 10, False);
    n = collect(d, 0.5, &b);
    check(n >= 1 && is_box(&b, 5, 5, 10, 10), "ClearArea (the background painted) is reported");

    /* RENDER's drawing */
    {
	int ev, er;

	if (XRenderQueryExtension(dpy, &ev, &er)) {
	    XRenderColor red = { 0xffff, 0, 0, 0xffff };
	    Picture p = XRenderCreatePicture(dpy, win, XRenderFindVisualFormat(dpy, DefaultVisual(dpy, 0)),
					     0, NULL);

	    XRenderFillRectangle(dpy, PictOpOver, p, &red, 120, 10, 25, 15);
	    n = collect(d, 0.5, &b);
	    check(n >= 1 && is_box(&b, 120, 10, 25, 15), "RENDER's drawing in the window is reported");
	    XRenderFreePicture(dpy, p);
	}
    }

    XDamageDestroy(dpy, d);

    /*
     * Subtract hands over the damage so far, and empties it (raw rectangles
     * keep none: this one is of delta rectangles, and starts with all of
     * the window, as a new one on a window does)
     */
    d = XDamageCreate(dpy, win, XDamageReportDeltaRectangles);
    {
	XserverRegion parts = XFixesCreateRegion(dpy, NULL, 0);
	XRectangle *r;
	int nr, i, x1 = 1000, y1 = 1000, x2 = -1, y2 = -1;

	collect(d, 0.2, NULL);
	XDamageSubtract(dpy, d, None, None);
	XFillRectangle(dpy, win, gc, 60, 70, 8, 9);
	collect(d, 0.3, NULL);
	XDamageSubtract(dpy, d, None, parts);
	r = XFixesFetchRegion(dpy, parts, &nr);
	for (i = 0; r && i < nr; i++) {
	    if (r[i].x < x1) x1 = r[i].x;
	    if (r[i].y < y1) y1 = r[i].y;
	    if (r[i].x + r[i].width > x2) x2 = r[i].x + r[i].width;
	    if (r[i].y + r[i].height > y2) y2 = r[i].y + r[i].height;
	}
	check(nr >= 1 && x1 == 60 && y1 == 70 && x2 == 68 && y2 == 79,
	      "Subtract gives the damage since the last one");
	if (r)
	    XFree(r);
	XDamageSubtract(dpy, d, None, parts);
	r = XFixesFetchRegion(dpy, parts, &nr);
	check(nr == 0, "and leaves none");
	if (r)
	    XFree(r);
	XFixesDestroyRegion(dpy, parts);
    }
    XDamageDestroy(dpy, d);

    /* NonEmpty on a pixmap: one event until it is emptied */
    pm = XCreatePixmap(dpy, win, 64, 64, DefaultDepth(dpy, 0));
    dp = XDamageCreate(dpy, pm, XDamageReportNonEmpty);
    collect(dp, 0.2, NULL);
    XFillRectangle(dpy, pm, gc, 1, 1, 5, 5);
    check(collect(dp, 0.4, NULL) == 1, "a pixmap drawn on: one event (NonEmpty)");
    XFillRectangle(dpy, pm, gc, 20, 20, 5, 5);
    check(collect(dp, 0.4, NULL) == 0, "drawn on again: none, it is not empty yet");
    XDamageSubtract(dpy, dp, None, None);
    XFillRectangle(dpy, pm, gc, 30, 30, 5, 5);
    check(collect(dp, 0.4, NULL) == 1, "emptied by Subtract, drawn on: an event again");
    XDamageDestroy(dpy, dp);
    XFreePixmap(dpy, pm);

    /* the window unmapped and mapped: its exposure is drawn, and reported */
    d = XDamageCreate(dpy, win, XDamageReportBoundingBox);
    collect(d, 0.2, &b);
    check(is_box(&b, 0, 0, 200, 150), "a new damage of a window starts with all of it");
    XDamageSubtract(dpy, d, None, None);
    XUnmapWindow(dpy, win);
    XMapWindow(dpy, win);
    n = collect(d, 0.5, &b);
    check(n >= 1 && is_box(&b, 0, 0, 200, 150), "the window mapped again (its background) is reported");
    XDamageDestroy(dpy, d);

    XCloseDisplay(dpy);
    return failed;
}
