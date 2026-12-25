/*
 * composite.c: the Composite extension of the server in $DISPLAY.  One
 * line a check; exit status 0 when all pass, 1 when one fails, 2 when the
 * server cannot be reached or has no Composite.
 *
 * What is on the screen is read from the root window (GetImage).  With
 * --hold, a window of the ARGB visual is left up over a blue one once all
 * is checked: "shown X Y RRGGBB" lines say what the screen has where, then
 * "drawn"; the program waits for its input to end (the test then checks
 * the VNC viewer was sent that).
 *
 *   cc -o composite composite.c -lXcomposite -lXdamage -lXfixes -lXrender -lX11
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 D. Kevin Cameron
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xrender.h>

static Display *dpy;
static Window root;
static int failed;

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

/* a pixel of a drawable as 0xRRGGBB */
static unsigned long
pixel(Drawable d, int x, int y)
{
    XImage *im;
    unsigned long v;

    XSync(dpy, False);
    im = XGetImage(dpy, d, x, y, 1, 1, AllPlanes, ZPixmap);
    if (!im)
	return 0xdeadbeef;
    v = XGetPixel(im, 0, 0) & 0xffffff;
    XDestroyImage(im);
    return v;
}

/* a pixel of a drawable is want; if not, what it is is printed */
static int
pix_is(Drawable d, int x, int y, unsigned long want)
{
    unsigned long v = pixel(d, x, y);

    if (v == want)
	return 1;
    printf("  (at %d,%d: %06lx, not %06lx)\n", x, y, v, want);
    return 0;
}

static int
near(unsigned long a, unsigned long b, int tol)
{
    int i;

    for (i = 0; i < 24; i += 8) {
	int d = (int) ((a >> i) & 0xff) - (int) ((b >> i) & 0xff);

	if (d > tol || d < -tol)
	    return 0;
    }
    return 1;
}

/* the screen at (x, y) becomes want within a second (the server composites
   automatically redirected windows when it is next idle) */
static int
screen_is(int x, int y, unsigned long want, int tol)
{
    unsigned long v = 0;
    int i;

    for (i = 0; i < 50; i++) {
	v = pixel(root, x, y);
	if (near(v, want, tol))
	    return 1;
	usleep(20000);
    }
    printf("  (the screen at %d,%d is %06lx, not %06lx)\n", x, y, v, want);
    return 0;
}

static Window
window(Window parent, int x, int y, int w, int h, unsigned long bg)
{
    XSetWindowAttributes swa;
    Window win;
    XEvent e;

    swa.background_pixel = bg;
    swa.event_mask = ExposureMask;
    swa.override_redirect = True;
    win = XCreateWindow(dpy, parent, x, y, w, h, 0, CopyFromParent, InputOutput, CopyFromParent,
			CWBackPixel | CWEventMask | CWOverrideRedirect, &swa);
    XMapWindow(dpy, win);
    do
	XWindowEvent(dpy, win, ExposureMask, &e);
    while (e.type != Expose);
    return win;
}

static void
fill(Drawable d, unsigned long rgb, int x, int y, int w, int h)
{
    GC gc = XCreateGC(dpy, d, 0, NULL);

    XSetForeground(dpy, gc, rgb);
    XFillRectangle(dpy, d, gc, x, y, w, h);
    XFreeGC(dpy, gc);
    XSync(dpy, False);
}

int
main(int argc, char **argv)
{
    int hold = argc > 1 && !strcmp(argv[1], "--hold");
    int ev, er, major = 0, minor = 4;
    unsigned long rootbg;
    Window a, b, c;
    Pixmap pm;

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
	fprintf(stderr, "cannot open the display\n");
	return 2;
    }
    XSetErrorHandler(on_error);
    root = DefaultRootWindow(dpy);
    if (!XCompositeQueryExtension(dpy, &ev, &er) || !XCompositeQueryVersion(dpy, &major, &minor)) {
	printf("FAIL  the server has no Composite\n");
	return 2;
    }
    check(major == 0 && minor >= 3, "Composite version 0.3 or later");
    printf("  (version %d.%d)\n", major, minor);

    /* the root's background where the windows go, painted plain */
    {
	XSetWindowAttributes swa;

	swa.background_pixel = 0x404040;
	XChangeWindowAttributes(dpy, root, CWBackPixel, &swa);
	XClearArea(dpy, root, 0, 0, 700, 500, False);
	rootbg = pixel(root, 5, 5);
    }

    /* a window redirected by hand: off the screen, drawn in its pixmap */
    a = window(root, 50, 50, 120, 80, 0xffffff);
    fill(a, 0xff0000, 10, 10, 40, 30);
    check(screen_is(60, 60, 0xff0000, 0), "a window drawn on the screen (before it is redirected)");
    /* (it is unmapped and mapped again, without Map/UnmapNotify: exposed, so
       drawn again, as with later servers) */
    XSelectInput(dpy, a, ExposureMask | StructureNotifyMask);
    XCompositeRedirectWindow(dpy, a, CompositeRedirectManual);
    check(screen_is(60, 60, rootbg, 0), "redirected by hand, it is no longer on the screen");
    {
	XEvent e;
	int exposed = 0, unmapped = 0, i;

	XSync(dpy, False);
	for (i = 0; i < 30; i++) {
	    while (XCheckWindowEvent(dpy, a, ExposureMask | StructureNotifyMask, &e)) {
		exposed |= e.type == Expose;
		unmapped |= e.type == UnmapNotify;
	    }
	    usleep(10000);
	}
	check(exposed && !unmapped && pix_is(a, 20, 20, 0xffffff),
	      "it is exposed, its background in its pixmap, with no UnmapNotify");
    }
    fill(a, 0xff0000, 10, 10, 40, 30);
    fill(a, 0x00ff00, 60, 10, 30, 30);
    check(pix_is(a, 70, 20, 0x00ff00) & pix_is(a, 20, 20, 0xff0000),
	  "it is drawn in, and read back from, its own pixmap");
    check(screen_is(50 + 70, 50 + 20, rootbg, 0), "what it draws does not reach the screen");
    pm = XCompositeNameWindowPixmap(dpy, a);
    check(pix_is(pm, 70, 20, 0x00ff00) & pix_is(pm, 20, 20, 0xff0000) & pix_is(pm, 100, 70, 0xffffff),
	  "NameWindowPixmap gives its pixmap, with all it has drawn");
    /* RENDER on the redirected window: its pixmap's pixels where the window is */
    {
	XRenderPictFormat *fmt = XRenderFindVisualFormat(dpy, DefaultVisual(dpy, 0));
	Pixmap dst = XCreatePixmap(dpy, root, 120, 80, DefaultDepth(dpy, 0));
	Picture wp = XRenderCreatePicture(dpy, a, fmt, 0, NULL);
	Picture dp = XRenderCreatePicture(dpy, dst, fmt, 0, NULL);
	XRenderColor blue = { 0, 0, 0xffff, 0xffff };

	fill(dst, 0x000000, 0, 0, 120, 80);
	XRenderComposite(dpy, PictOpSrc, wp, None, dp, 0, 0, 0, 0, 0, 0, 120, 80);
	check(pix_is(dst, 70, 20, 0x00ff00) & pix_is(dst, 20, 20, 0xff0000) & pix_is(dst, 100, 70, 0xffffff),
	      "RENDER reads a redirected window from its pixmap");
	/* (a composite, not FillRectangle, which takes the core's way) */
	Picture solid = XRenderCreateSolidFill(dpy, &blue);

	XRenderComposite(dpy, PictOpSrc, solid, None, wp, 0, 0, 0, 0, 2, 2, 5, 5);
	XRenderComposite(dpy, PictOpOver, solid, None, wp, 0, 0, 0, 0, 110, 70, 10, 10);
	XRenderFreePicture(dpy, solid);
	XSync(dpy, False);
	check(pix_is(a, 4, 4, 0x0000ff) & pix_is(a, 115, 75, 0x0000ff) & pix_is(a, 9, 4, 0xffffff),
	      "RENDER draws in a redirected window's pixmap, where it is in the window");
	check(screen_is(50 + 4, 50 + 4, rootbg, 0), "and not on the screen");
	fill(a, 0xffffff, 0, 0, 10, 10);
	XRenderFreePicture(dpy, wp);
	XRenderFreePicture(dpy, dp);
	XFreePixmap(dpy, dst);
    }
    /* moved, it keeps what it has (the pixmap moves with it) */
    XMoveWindow(dpy, a, 80, 60);
    XSync(dpy, False);
    fill(a, 0x0000ff, 0, 0, 5, 5);
    check(pix_is(a, 2, 2, 0x0000ff) & pix_is(a, 70, 20, 0x00ff00), "moved, it is drawn in where it is now");
    XFreePixmap(dpy, pm);
    /* unredirected, it is on the screen again: exposed, so drawn again */
    {
	XEvent e;
	int exposed = 0, i;

	XCompositeUnredirectWindow(dpy, a, CompositeRedirectManual);
	XSync(dpy, False);
	for (i = 0; i < 50 && !exposed; i++) {
	    while (XCheckWindowEvent(dpy, a, ExposureMask, &e))
		exposed = 1;
	    usleep(10000);
	}
	check(exposed && screen_is(80 + 100, 60 + 70, 0xffffff, 0),
	      "unredirected, it is on the screen again (its background), and exposed");
	fill(a, 0x00ff00, 60, 10, 30, 30);
	check(screen_is(80 + 70, 60 + 20, 0x00ff00, 0), "and what it draws reaches the screen");
    }
    XDestroyWindow(dpy, a);

    /* automatic redirection: the server puts the windows on the screen */
    XCompositeRedirectSubwindows(dpy, root, CompositeRedirectAutomatic);
    b = window(root, 300, 50, 100, 100, 0x0000ff);
    c = window(b, 20, 20, 40, 40, 0xffff00);
    check(screen_is(310, 60, 0x0000ff, 0) && screen_is(330, 80, 0xffff00, 0),
	  "redirected automatically, a window and its child are on the screen");
    fill(c, 0xff00ff, 5, 5, 10, 10);
    check(screen_is(327, 77, 0xff00ff, 0), "and what they draw reaches it");
    XMoveWindow(dpy, b, 320, 70);
    check(screen_is(320 + 25, 70 + 25, 0xff00ff, 0) && screen_is(305, 55, rootbg, 0),
	  "a window moved is shown where it went, and the root where it was");
    /* unredirected, they are on the screen, exposed (what they drew is not kept) */
    XCompositeUnredirectSubwindows(dpy, root, CompositeRedirectAutomatic);
    check(screen_is(320 + 25, 70 + 25, 0xffff00, 0) && screen_is(320 + 5, 70 + 5, 0x0000ff, 0),
	  "unredirected, they are on the screen still");

    /* the overlay window: over all the others, for a compositing manager */
    {
	Window ov = XCompositeGetOverlayWindow(dpy, root);
	XWindowAttributes wa;

	check(ov && XGetWindowAttributes(dpy, ov, &wa) && wa.map_state == IsViewable &&
	      wa.width == DisplayWidth(dpy, 0) && wa.height == DisplayHeight(dpy, 0),
	      "GetOverlayWindow: a window over all the screen");
	fill(ov, 0x00ffff, 330, 80, 10, 10);
	check(screen_is(335, 85, 0x00ffff, 0), "what is drawn in it is on the screen, over the others");
	XCompositeReleaseOverlayWindow(dpy, root);
	check(screen_is(335, 85, 0x0000ff, 0), "released, the windows under it are shown again");
    }
    XDestroyWindow(dpy, b);

    /* a window of the ARGB visual, over another */
    {
	XVisualInfo vi;
	XSetWindowAttributes swa;
	Window under, argb;
	XEvent e;

	check(XMatchVisualInfo(dpy, 0, 32, TrueColor, &vi) &&
	      XRenderFindVisualFormat(dpy, vi.visual) &&
	      XRenderFindVisualFormat(dpy, vi.visual)->direct.alphaMask,
	      "a TrueColor visual of depth 32 with alpha");
	under = window(root, 450, 50, 160, 120, 0x0000ff);
	swa.colormap = XCreateColormap(dpy, root, vi.visual, AllocNone);
	swa.border_pixel = 0;
	swa.background_pixel = 0x80800000;	/* half-transparent red, premultiplied */
	swa.event_mask = ExposureMask;
	swa.override_redirect = True;
	argb = XCreateWindow(dpy, root, 470, 70, 100, 60, 0, 32, InputOutput, vi.visual,
			     CWColormap | CWBorderPixel | CWBackPixel | CWEventMask | CWOverrideRedirect, &swa);
	XMapWindow(dpy, argb);
	do
	    XWindowEvent(dpy, argb, ExposureMask, &e);
	while (e.type != Expose);
	/* without a compositing manager its pixels are put on the screen as they are */
	check(screen_is(480, 80, 0x800000, 2), "an ARGB window is put on the screen (no compositing manager)");
	fill(argb, 0xff00ff00, 50, 30, 20, 20);	/* opaque green */
	check(screen_is(525, 105, 0x00ff00, 0), "opaque in it, opaque on the screen");
	check(screen_is(460, 60, 0x0000ff, 0), "outside it, what is under it");
	if (hold) {
	    printf("shown 480 80 800000\nshown 525 105 00ff00\nshown 460 60 0000ff\ndrawn\n");
	    fflush(stdout);
	    while (getchar() != EOF)
		;
	}
	XDestroyWindow(dpy, argb);
	XDestroyWindow(dpy, under);
    }

    XCloseDisplay(dpy);
    return failed;
}
