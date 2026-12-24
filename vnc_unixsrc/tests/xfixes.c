/*
 * xfixes.c: what GTK and the like ask of XFIXES, against the server in
 * $DISPLAY.  Prints one line a check; exit status 0 when all pass, 1 when
 * one fails, 2 when the server cannot be reached or has no XFIXES.
 *
 *   cc -o xfixes xfixes.c -lXfixes -lX11
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/cursorfont.h>
#include <X11/extensions/Xfixes.h>

static int failed;

static void
check(int ok, const char *what)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
	failed = 1;
}

static int errors;
static int
on_error(Display *d, XErrorEvent *e)
{
    char text[128];

    XGetErrorText(d, e->error_code, text, sizeof text);
    printf("  (X error: %s, request %d.%d)\n", text, e->request_code, e->minor_code);
    errors++;
    return 0;
}

/* the next XFIXES event of the given kind, within about two seconds */
static int
next_event(Display *d, int type, XEvent *ev)
{
    int i;

    for (i = 0; i < 200; i++) {
	while (XPending(d)) {
	    XNextEvent(d, ev);
	    if (ev->type == type)
		return 1;
	}
	usleep(10000);
    }
    return 0;
}

int
main(void)
{
    Display *a, *b;
    int evbase, errbase, major = 0, minor = 0;
    Window wa, wb, root;
    Atom clip;
    XEvent ev;

    a = XOpenDisplay(NULL);
    b = XOpenDisplay(NULL);
    if (!a || !b) {
	fprintf(stderr, "cannot open the display\n");
	return 2;
    }
    XSetErrorHandler(on_error);
    if (!XFixesQueryExtension(a, &evbase, &errbase)) {
	printf("FAIL  the server has XFIXES\n");
	return 2;
    }
    XFixesQueryVersion(a, &major, &minor);
    check(major >= 4, "XFIXES version 4 or later");
    printf("  (version %d.%d)\n", major, minor);
    XFixesQueryVersion(b, &major, &minor);

    root = DefaultRootWindow(a);
    wa = XCreateSimpleWindow(a, root, 0, 0, 10, 10, 0, 0, 0);
    wb = XCreateSimpleWindow(b, DefaultRootWindow(b), 0, 0, 10, 10, 0, 0, 0);
    clip = XInternAtom(a, "CLIPBOARD", False);

    /* selections: the owner changing is told (GTK's paste menus hang on this) */
    XFixesSelectSelectionInput(a, wa, clip,
			       XFixesSetSelectionOwnerNotifyMask |
			       XFixesSelectionWindowDestroyNotifyMask |
			       XFixesSelectionClientCloseNotifyMask);
    XSync(a, False);
    XSetSelectionOwner(b, clip, wb, CurrentTime);
    XSync(b, False);
    if (next_event(a, evbase + XFixesSelectionNotify, &ev)) {
	XFixesSelectionNotifyEvent *se = (XFixesSelectionNotifyEvent *) &ev;
	check(se->subtype == XFixesSetSelectionOwnerNotify && se->owner == wb &&
	      se->selection == clip && se->window == wa,
	      "a new owner of CLIPBOARD is told");
    } else
	check(0, "a new owner of CLIPBOARD is told");
    XDestroyWindow(b, wb);
    XSync(b, False);
    if (next_event(a, evbase + XFixesSelectionNotify, &ev))
	check(((XFixesSelectionNotifyEvent *) &ev)->subtype == XFixesSelectionWindowDestroyNotify,
	      "the owner's window going is told");
    else
	check(0, "the owner's window going is told");
    wb = XCreateSimpleWindow(b, DefaultRootWindow(b), 0, 0, 10, 10, 0, 0, 0);
    XSetSelectionOwner(b, clip, wb, CurrentTime);
    XSync(b, False);
    next_event(a, evbase + XFixesSelectionNotify, &ev);
    XCloseDisplay(b);
    if (next_event(a, evbase + XFixesSelectionNotify, &ev))
	check(((XFixesSelectionNotifyEvent *) &ev)->subtype == XFixesSelectionClientCloseNotify,
	      "the owner leaving is told");
    else
	check(0, "the owner leaving is told");

    /* regions */
    {
	XRectangle r1 = { 0, 0, 10, 10 }, r2 = { 5, 5, 10, 10 }, ext, *rs;
	XserverRegion g1 = XFixesCreateRegion(a, &r1, 1);
	XserverRegion g2 = XFixesCreateRegion(a, &r2, 1);
	XserverRegion g3 = XFixesCreateRegion(a, NULL, 0);
	int n = 0;

	XFixesUnionRegion(a, g3, g1, g2);
	rs = XFixesFetchRegionAndBounds(a, g3, &n, &ext);
	check(rs && n == 3 && ext.x == 0 && ext.y == 0 && ext.width == 15 && ext.height == 15,
	      "region union: three bands, 15x15");
	if (rs)
	    XFree(rs);
	XFixesIntersectRegion(a, g3, g1, g2);
	rs = XFixesFetchRegionAndBounds(a, g3, &n, &ext);
	check(rs && n == 1 && ext.x == 5 && ext.width == 5, "region intersection");
	if (rs)
	    XFree(rs);
	XFixesTranslateRegion(a, g3, 10, 20);
	XFixesExpandRegion(a, g3, g3, 1, 1, 1, 1);
	rs = XFixesFetchRegionAndBounds(a, g3, &n, &ext);
	check(rs && ext.x == 14 && ext.y == 24 && ext.width == 7, "region moved and grown");
	if (rs)
	    XFree(rs);
	XFixesDestroyRegion(a, g1);
	XFixesDestroyRegion(a, g2);
	XFixesDestroyRegion(a, g3);
	XSync(a, False);
	check(errors == 0, "region requests without errors");
    }

    /* the pointer's shape, as screen sharing and the like ask for it */
    {
	Window big = XCreateSimpleWindow(a, root, 0, 0, 200, 200, 0, 0, 0);
	Cursor watch = XCreateFontCursor(a, XC_watch);
	XFixesCursorImage *img;

	XFixesSelectCursorInput(a, big, XFixesDisplayCursorNotifyMask);
	XDefineCursor(a, big, watch);
	XMapRaised(a, big);
	XSync(a, False);
	XWarpPointer(a, None, big, 0, 0, 0, 0, 100, 100);
	XSync(a, False);
	check(next_event(a, evbase + XFixesCursorNotify, &ev), "a new pointer shape is told");
	XFixesSetCursorName(a, watch, "watch");
	img = XFixesGetCursorImage(a);
	check(img && img->width > 4 && img->height > 4 && img->x == 100 && img->y == 100,
	      "the pointer's image and place");
	if (img) {
	    unsigned long i, opaque = 0;

	    for (i = 0; i < (unsigned long) img->width * img->height; i++)
		/* (Xlib widens each 32-bit pixel to a long, with its sign) */
		if (((img->pixels[i] & 0xffffffffUL) >> 24) == 0xff)
		    opaque++;
	    check(opaque > 0, "the image has the shape's pixels");
	    printf("  (%dx%d, hot spot %d,%d, %lu opaque, name '%s')\n", img->width, img->height,
		   img->xhot, img->yhot, opaque, img->name ? img->name : "");
	    XFree(img);
	}
	{
	    Atom atom = None;
	    const char *name = XFixesGetCursorName(a, watch, &atom);

	    check(name && strcmp(name, "watch") == 0 && atom != None,
		  "a cursor keeps the name it is given");
	}
	XFixesHideCursor(a, big);
	XFixesShowCursor(a, big);
	XSync(a, False);
	check(errors == 0, "hide and show the pointer without errors");
    }

    XCloseDisplay(a);
    return failed;
}
