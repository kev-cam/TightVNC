/*
 * depths.c: pixmaps of depth 8 and 32 (beside the screen's 24), drawn on
 * with the core protocol and read back, against the server in $DISPLAY.
 * One line a check; exit status 0 when all pass, 1 when one fails, 2 when
 * the server cannot be reached.
 *
 *   cc -o depths depths.c -lX11
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

static int failed, errors;

static void
check(int ok, const char *what, int depth)
{
    printf("%s  depth %d: %s\n", ok ? "PASS" : "FAIL", depth, what);
    if (!ok)
	failed = 1;
}

static int
on_error(Display *d, XErrorEvent *e)
{
    char text[128];

    XGetErrorText(d, e->error_code, text, sizeof text);
    printf("  (X error: %s, request %d)\n", text, e->request_code);
    errors++;
    return 0;
}

static unsigned long
px(XImage *im, int x, int y, unsigned long all)
{
    return XGetPixel(im, x, y) & all;
}

static void
one(Display *d, int depth)
{
    Window root = DefaultRootWindow(d);
    unsigned long all = depth == 32 ? 0xffffffffUL : (1UL << depth) - 1;
    unsigned long a = (depth == 32 ? 0x80402010UL : 0x5a5aUL) & all;
    unsigned long b = (depth == 32 ? 0xff00ff00UL : 0xc3c3UL) & all;
    unsigned long top = 1UL << (depth - 1);
    Pixmap p = XCreatePixmap(d, root, 64, 64, depth);
    GC gc = XCreateGC(d, p, 0, NULL);
    XImage *im, *src;
    int x, y, ok;

    XSetForeground(d, gc, a);
    XFillRectangle(d, p, gc, 0, 0, 64, 64);
    XSetForeground(d, gc, b);
    XFillRectangle(d, p, gc, 8, 8, 8, 8);
    XDrawLine(d, p, gc, 0, 40, 63, 40);
    im = XGetImage(d, p, 0, 0, 64, 64, AllPlanes, ZPixmap);
    check(im && px(im, 0, 0, all) == a && px(im, 10, 10, all) == b &&
	  px(im, 30, 40, all) == b && px(im, 30, 41, all) == a,
	  "filled, a rectangle and a line on it, read back", depth);
    if (im)
	XDestroyImage(im);

    /* an image of the client's put and got back */
    src = XCreateImage(d, NULL, depth, ZPixmap, 0, NULL, 13, 7, 32, 0);
    src->data = malloc(src->bytes_per_line * src->height);
    for (y = 0; y < 7; y++)
	for (x = 0; x < 13; x++)
	    XPutPixel(src, x, y, (unsigned long) (x * 17 + y * 31 + (depth == 32 ? 0x01020300UL * y : 0)) & all);
    XPutImage(d, p, gc, src, 0, 0, 20, 20, 13, 7);
    im = XGetImage(d, p, 20, 20, 13, 7, AllPlanes, ZPixmap);
    ok = im != NULL;
    for (y = 0; ok && y < 7; y++)
	for (x = 0; ok && x < 13; x++)
	    ok = px(im, x, y, all) == (XGetPixel(src, x, y) & all);
    check(ok, "an image put and got back the same", depth);
    if (im)
	XDestroyImage(im);

    /* copied within, and one plane of it to a bitmap */
    XCopyArea(d, p, p, gc, 20, 20, 13, 7, 40, 50);
    im = XGetImage(d, p, 40, 50, 13, 7, AllPlanes, ZPixmap);
    ok = im != NULL;
    for (y = 0; ok && y < 7; y++)
	for (x = 0; ok && x < 13; x++)
	    ok = px(im, x, y, all) == (XGetPixel(src, x, y) & all);
    check(ok, "copied within the pixmap", depth);
    if (im)
	XDestroyImage(im);
    {
	Pixmap bm = XCreatePixmap(d, root, 64, 64, 1);
	GC g1 = XCreateGC(d, bm, 0, NULL);

	XSetForeground(d, g1, 1);
	XSetBackground(d, g1, 0);
	XCopyPlane(d, p, bm, g1, 0, 0, 64, 64, 0, 0, top);
	im = XGetImage(d, bm, 0, 0, 64, 64, 1, ZPixmap);
	/* the top plane of a and b */
	check(im && XGetPixel(im, 10, 10) == ((b & (top)) != 0) &&
	      XGetPixel(im, 0, 0) == ((a & (top)) != 0),
	      "a plane copied to a bitmap", depth);
	if (im)
	    XDestroyImage(im);
	XFreeGC(d, g1);
	XFreePixmap(d, bm);
    }
    XDestroyImage(src);
    XFreeGC(d, gc);
    XFreePixmap(d, p);
    XSync(d, False);
    check(errors == 0, "no errors", depth);
}

int
main(void)
{
    Display *d = XOpenDisplay(NULL);
    int n, i, *depths, have8 = 0, have32 = 0, want, have = 0;
    static const int all[] = { 4, 8, 15, 16, 24, 32 };

    if (!d) {
	fprintf(stderr, "cannot open the display\n");
	return 2;
    }
    XSetErrorHandler(on_error);
    depths = XListDepths(d, DefaultScreen(d), &n);
    for (i = 0; i < n; i++) {
	have8 |= depths[i] == 8;
	have32 |= depths[i] == 32;
    }
    check(have8 && have32, "depths 8 and 32 are offered", 0);
    /* libXrender uses RENDER only when all these are */
    for (want = 0; want < 6; want++)
	for (i = 0; i < n; i++)
	    have += depths[i] == all[want];
    check(have == 6, "depths 4, 8, 15, 16, 24 and 32 are offered", 0);
    if (have8)
	one(d, 8);
    if (have32)
	one(d, 32);
    one(d, 16);
    one(d, 15);
    one(d, 4);
    XCloseDisplay(d);
    return failed;
}
