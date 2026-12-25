/*
 * render.c: the RENDER extension of the server in $DISPLAY, drawn with and
 * read back.  One line a check; exit status 0 when all pass, 1 when one
 * fails, 2 when the server cannot be reached or has no RENDER.
 *
 * With --hold, the window is left up once all is drawn: "drawn" is printed,
 * and the program waits for its input to end (the test then checks that
 * what the VNC and Xpra clients were sent is what is on the screen).  Each
 * "again" it reads draws more; "anim" gives the window an animated pointer
 * of two frames, 60 ms each: 16x16 half-transparent red, 24x24 blue.
 *
 *   cc -o render render.c -lXrender -lXfixes -lX11
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/Xfixes.h>

#define W 300
#define H 200

static Display *dpy;
static Window win;
static Picture wpict;
static int failed, errors;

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
    errors++;
    return 0;
}

/* a window pixel as 0xRRGGBB */
static unsigned long
wpixel(int x, int y)
{
    XImage *im = XGetImage(dpy, win, x, y, 1, 1, AllPlanes, ZPixmap);
    unsigned long p;

    if (!im)
	return 0xdeadbeef;
    p = XGetPixel(im, 0, 0) & 0xffffff;
    XDestroyImage(im);
    return p;
}

/* each channel within tol of the other's */
static int
near(unsigned long a, unsigned long b, int tol)
{
    int s;

    for (s = 0; s < 32; s += 8) {
	int d = (int) ((a >> s) & 0xff) - (int) ((b >> s) & 0xff);

	if (d > tol || d < -tol)
	    return 0;
    }
    return 1;
}

static int
wnear(int x, int y, unsigned long want, int tol, const char *what)
{
    unsigned long got = wpixel(x, y);

    if (!near(got, want, tol)) {
	printf("  %s: (%d,%d) is %06lx, not %06lx\n", what, x, y, got, want);
	return 0;
    }
    return 1;
}

static XRenderColor
colour(unsigned short a, unsigned short r, unsigned short g, unsigned short b)
{
    XRenderColor c;

    c.alpha = a;
    c.red = r;
    c.green = g;
    c.blue = b;
    return c;
}

static Picture
solid(XRenderColor c)
{
    return XRenderCreateSolidFill(dpy, &c);
}

/* a picture of a new pixmap of the depth and format, filled with c */
static Picture
pixmap_picture(int w, int h, int depth, int std, XRenderColor c, Pixmap *pp)
{
    XRenderPictFormat *f = XRenderFindStandardFormat(dpy, std);
    Pixmap p = XCreatePixmap(dpy, win, w, h, depth);
    Picture pict = XRenderCreatePicture(dpy, p, f, 0, NULL);

    XRenderFillRectangle(dpy, PictOpSrc, pict, &c, 0, 0, w, h);
    if (pp)
	*pp = p;
    else
	XFreePixmap(dpy, p);
    return pict;
}

static unsigned long
pixmap_value(Pixmap p, int x, int y)
{
    XImage *im = XGetImage(dpy, p, x, y, 1, 1, AllPlanes, ZPixmap);
    unsigned long v;

    if (!im)
	return 0xdeadbeef;
    v = XGetPixel(im, 0, 0);
    XDestroyImage(im);
    return v;
}

#define WHITE 0xffffff
#define RED   0xff0000
#define BLACK 0x000000

static void
draw_and_check(void)
{
    XRenderColor white = colour(0xffff, 0xffff, 0xffff, 0xffff);
    XRenderColor red = colour(0xffff, 0xffff, 0, 0);
    XRenderColor black = colour(0xffff, 0, 0, 0);
    Picture sred = solid(red), sblack = solid(black), p;
    Pixmap pm;
    int ok;

    /* fills */
    XRenderFillRectangle(dpy, PictOpSrc, wpict, &white, 0, 0, W, H);
    XRenderColor halfblue = colour(0x8000, 0, 0, 0x8000);
    XRenderFillRectangle(dpy, PictOpOver, wpict, &halfblue, 10, 10, 50, 50);
    check(wnear(5, 5, WHITE, 0, "fill") && wnear(30, 30, 0x7f7fff, 2, "over"),
	  "FillRectangles: Src, and Over half-transparent blue");

    /* an ARGB pixmap, half transparent and half see-through green */
    {
	XRenderColor clear = colour(0, 0, 0, 0), halfgreen = colour(0x8000, 0, 0x8000, 0);

	p = pixmap_picture(32, 32, 32, PictStandardARGB32, clear, &pm);
	XRenderFillRectangle(dpy, PictOpSrc, p, &halfgreen, 16, 0, 16, 32);
	check(pixmap_value(pm, 20, 5) == 0x80008000UL && pixmap_value(pm, 2, 5) == 0,
	      "a picture of a depth-32 pixmap holds premultiplied ARGB");
	XRenderComposite(dpy, PictOpOver, p, None, wpict, 0, 0, 0, 0, 70, 10, 32, 32);
	check(wnear(72, 20, WHITE, 0, "clear half") && wnear(95, 20, 0x7fff7f, 2, "green half"),
	      "Composite Over from an ARGB pixmap");
	XRenderFreePicture(dpy, p);
	XFreePixmap(dpy, pm);
    }

    /* an A8 mask of a quarter */
    {
	XRenderColor quarter = colour(0x4000, 0, 0, 0);

	p = pixmap_picture(32, 32, 8, PictStandardA8, quarter, &pm);
	check(pixmap_value(pm, 3, 3) == 0x40, "a picture of a depth-8 pixmap holds A8");
	XRenderComposite(dpy, PictOpOver, sblack, p, wpict, 0, 0, 0, 0, 110, 10, 32, 32);
	check(wnear(120, 20, 0xbfbfbf, 2, "masked"), "Composite black through an A8 mask of 1/4");
	XRenderFreePicture(dpy, p);
	XFreePixmap(dpy, pm);
    }

    /* a trapezoid and a triangle */
    {
	XTrapezoid t;
	XTriangle tri;

	t.top = XDoubleToFixed(10);
	t.bottom = XDoubleToFixed(50);
	t.left.p1.x = XDoubleToFixed(150);
	t.left.p1.y = XDoubleToFixed(10);
	t.left.p2.x = XDoubleToFixed(150);
	t.left.p2.y = XDoubleToFixed(50);
	t.right.p1.x = XDoubleToFixed(170);
	t.right.p1.y = XDoubleToFixed(10);
	t.right.p2.x = XDoubleToFixed(190);
	t.right.p2.y = XDoubleToFixed(50);
	XRenderCompositeTrapezoids(dpy, PictOpOver, sred, wpict,
				   XRenderFindStandardFormat(dpy, PictStandardA8), 0, 0, &t, 1);
	check(wnear(160, 30, RED, 0, "inside") && wnear(186, 15, WHITE, 0, "outside") &&
	      wnear(185, 46, RED, 0, "inside the slope"), "Trapezoids");

	tri.p1.x = XDoubleToFixed(200);
	tri.p1.y = XDoubleToFixed(10);
	tri.p2.x = XDoubleToFixed(240);
	tri.p2.y = XDoubleToFixed(10);
	tri.p3.x = XDoubleToFixed(200);
	tri.p3.y = XDoubleToFixed(50);
	XRenderCompositeTriangles(dpy, PictOpOver, sred, wpict,
				  XRenderFindStandardFormat(dpy, PictStandardA8), 0, 0, &tri, 1);
	check(wnear(205, 15, RED, 0, "inside") && wnear(235, 45, WHITE, 0, "outside"), "Triangles");
    }

    /* glyphs: an 8x8 block, advancing 10 */
    {
	GlyphSet gs = XRenderCreateGlyphSet(dpy, XRenderFindStandardFormat(dpy, PictStandardA8));
	XGlyphInfo gi;
	Glyph id = 1;
	char img[8 * 8];

	memset(img, 0xff, sizeof img);
	gi.width = 8;
	gi.height = 8;
	gi.x = 0;
	gi.y = 8;
	gi.xOff = 10;
	gi.yOff = 0;
	XRenderAddGlyphs(dpy, gs, &id, &gi, 1, img, sizeof img);
	XRenderCompositeString8(dpy, PictOpOver, sblack, wpict, NULL, gs, 0, 0, 10, 80, "\1\1", 2);
	check(wnear(14, 76, BLACK, 0, "first") && wnear(24, 76, BLACK, 0, "second") &&
	      wnear(19, 76, WHITE, 0, "between") && wnear(14, 82, WHITE, 0, "below the base line"),
	      "Glyphs (CompositeGlyphs8)");
	XRenderFreeGlyphSet(dpy, gs);
    }

    /* a linear gradient, black to white over 100 */
    {
	XLinearGradient lg;
	XFixed stops[2] = { XDoubleToFixed(0), XDoubleToFixed(1) };
	XRenderColor cols[2];

	cols[0] = black;
	cols[1] = white;
	lg.p1.x = XDoubleToFixed(0);
	lg.p1.y = 0;
	lg.p2.x = XDoubleToFixed(100);
	lg.p2.y = 0;
	p = XRenderCreateLinearGradient(dpy, &lg, stops, cols, 2);
	XRenderComposite(dpy, PictOpSrc, p, None, wpict, 0, 0, 0, 0, 40, 100, 100, 20);
	check(wnear(40, 110, BLACK, 3, "start") && wnear(90, 110, 0x808080, 3, "middle") &&
	      wnear(139, 110, WHITE, 3, "end"), "a linear gradient");
	XRenderFreePicture(dpy, p);
    }

    /* a 2x2 pixmap (red green / blue white) scaled up ten times, and repeated */
    {
	XRenderColor green = colour(0xffff, 0, 0xffff, 0), blue = colour(0xffff, 0, 0, 0xffff);
	XTransform tr = {{{XDoubleToFixed(0.1), 0, 0}, {0, XDoubleToFixed(0.1), 0},
			  {0, 0, XDoubleToFixed(1)}}};
	XRenderPictureAttributes pa;

	p = pixmap_picture(2, 2, 24, PictStandardRGB24, white, &pm);
	XRenderFillRectangle(dpy, PictOpSrc, p, &red, 0, 0, 1, 1);
	XRenderFillRectangle(dpy, PictOpSrc, p, &green, 1, 0, 1, 1);
	XRenderFillRectangle(dpy, PictOpSrc, p, &blue, 0, 1, 1, 1);
	XRenderSetPictureTransform(dpy, p, &tr);
	XRenderSetPictureFilter(dpy, p, FilterNearest, NULL, 0);
	XRenderComposite(dpy, PictOpSrc, p, None, wpict, 0, 0, 0, 0, 160, 100, 20, 20);
	check(wnear(165, 105, RED, 0, "top left") && wnear(175, 105, 0x00ff00, 0, "top right") &&
	      wnear(165, 115, 0x0000ff, 0, "bottom left") && wnear(175, 115, WHITE, 0, "bottom right"),
	      "a transform (scaled ten times, nearest)");
	XRenderFreePicture(dpy, p);

	pa.repeat = RepeatNormal;
	p = XRenderCreatePicture(dpy, pm, XRenderFindStandardFormat(dpy, PictStandardRGB24),
				 CPRepeat, &pa);
	XRenderComposite(dpy, PictOpSrc, p, None, wpict, 0, 0, 0, 0, 200, 100, 8, 8);
	check(wnear(202, 100, RED, 0, "repeated") && wnear(207, 103, WHITE, 0, "repeated"),
	      "a repeating source");
	XRenderFreePicture(dpy, p);
	XFreePixmap(dpy, pm);
    }

    /* a clip */
    {
	XRectangle r = { 250, 100, 10, 10 };

	p = XRenderCreatePicture(dpy, win, XRenderFindVisualFormat(dpy, DefaultVisual(dpy, 0)), 0, NULL);
	XRenderSetPictureClipRectangles(dpy, p, 0, 0, &r, 1);
	XRenderFillRectangle(dpy, PictOpSrc, p, &red, 240, 90, 40, 40);
	check(wnear(255, 105, RED, 0, "inside") && wnear(245, 95, WHITE, 0, "outside"),
	      "a picture's clip rectangles");
	XRenderFreePicture(dpy, p);
    }

    /* a clip of an XFIXES region */
    {
	XRectangle r = { 270, 130, 8, 8 };
	XserverRegion reg = XFixesCreateRegion(dpy, &r, 1);

	p = XRenderCreatePicture(dpy, win, XRenderFindVisualFormat(dpy, DefaultVisual(dpy, 0)), 0, NULL);
	XFixesSetPictureClipRegion(dpy, p, 0, 0, reg);
	XRenderFillRectangle(dpy, PictOpSrc, p, &red, 260, 120, 30, 30);
	check(wnear(273, 133, RED, 0, "inside") && wnear(265, 125, WHITE, 0, "outside"),
	      "a picture clipped by an XFIXES region (SetPictureClipRegion)");
	XRenderFreePicture(dpy, p);
	XFixesDestroyRegion(dpy, reg);
    }

    /* the window as the source: the half-blue square copied */
    XRenderComposite(dpy, PictOpSrc, wpict, None, wpict, 20, 20, 0, 0, 10, 130, 20, 20);
    check(wnear(15, 135, 0x7f7fff, 2, "copied"), "Composite from the window to itself");

    /* a PDF blend mode (0.11): Multiply of red on the half-blue square */
    XRenderComposite(dpy, PictOpMultiply, sred, None, wpict, 0, 0, 0, 0, 40, 40, 10, 10);
    check(wnear(45, 45, 0x7f0000, 2, "multiplied"), "the Multiply operator");

    /* an ARGB cursor */
    {
	XRenderColor halfred = colour(0x8000, 0x8000, 0, 0);
	XFixesCursorImage *ci;
	Cursor c, frames[2], anim;
	XAnimCursor elts[2];

	p = pixmap_picture(16, 16, 32, PictStandardARGB32, halfred, &pm);
	c = XRenderCreateCursor(dpy, p, 1, 1);
	XDefineCursor(dpy, win, c);
	XWarpPointer(dpy, None, win, 0, 0, 0, 0, 150, 150);
	XSync(dpy, False);
	ci = XFixesGetCursorImage(dpy);
	ok = ci && ci->width == 16 && ci->height == 16 && ci->xhot == 1 && ci->yhot == 1 &&
	     near(ci->pixels[0] & 0xffffffffUL, 0x80800000UL, 1);
	if (ci && !ok)
	    printf("  the cursor is %dx%d at %d,%d, pixel %08lx\n", ci->width, ci->height,
		   ci->xhot, ci->yhot, ci->pixels[0] & 0xffffffffUL);
	check(ok, "a cursor of an ARGB picture, its image as XFIXES has it");
	if (ci)
	    XFree(ci);

	frames[0] = c;
	frames[1] = XCreateFontCursor(dpy, 68);
	elts[0].cursor = frames[0];
	elts[0].delay = 100;
	elts[1].cursor = frames[1];
	elts[1].delay = 100;
	anim = XRenderCreateAnimCursor(dpy, 2, elts);
	XDefineCursor(dpy, win, anim);
	XSync(dpy, False);
	/* each frame in turn, as XFIXES has the image of the pointer: over a second */
	{
	    int i, f, last = -1, seen[2] = { 0, 0 }, changes = 0;

	    for (i = 0; i < 50; i++) {
		ci = XFixesGetCursorImage(dpy);
		if (ci) {
		    f = !(ci->width == 16 && ci->height == 16 &&
			  near(ci->pixels[0] & 0xffffffffUL, 0x80800000UL, 1));
		    seen[f] = 1;
		    if (last >= 0 && f != last)
			changes++;
		    last = f;
		    XFree(ci);
		}
		usleep(20000);
	    }
	    if (!seen[0] || !seen[1] || changes < 4)
		printf("  frames seen %d %d, %d changes in a second\n", seen[0], seen[1], changes);
	    check(seen[0] && seen[1] && changes >= 4,
		  "an animated cursor: its frames in turn, every 100 ms");
	}
	XWarpPointer(dpy, None, DefaultRootWindow(dpy), 0, 0, 0, 0, 1300, 900);
	XRenderFreePicture(dpy, p);
	XFreePixmap(dpy, pm);
    }

    XRenderFreePicture(dpy, sred);
    XRenderFreePicture(dpy, sblack);
    XSync(dpy, False);
    check(errors == 0, "no X errors");
}

/*
 * Drawn after the clients have all the first: none of it by core drawing
 * (a Src fill of a solid is drawn with a GC, which tells the clients of it
 * already), so what the clients are sent of it they are sent by RENDER.
 */
static void
draw_again(void)
{
    XRenderColor halfred = colour(0x8000, 0x8000, 0, 0);
    Picture sblack = solid(colour(0xffff, 0, 0, 0));
    XTrapezoid t;
    GlyphSet gs = XRenderCreateGlyphSet(dpy, XRenderFindStandardFormat(dpy, PictStandardA8));
    XGlyphInfo gi;
    Glyph id = 1;
    char img[8 * 6];	/* (rows of A8 glyphs are padded to 4 bytes) */

    /* the pointer (drawn into the screen for a VNC viewer) where it is
       drawn under: taken off first, what it covers is what is drawn */
    XWarpPointer(dpy, None, win, 0, 0, 0, 0, 120, 158);
    XSync(dpy, False);
    usleep(300000);
    XRenderFillRectangle(dpy, PictOpOver, wpict, &halfred, 0, 150, W, 20);
    XSync(dpy, False);
    usleep(300000);
    XWarpPointer(dpy, None, DefaultRootWindow(dpy), 0, 0, 0, 0, 1300, 900);
    XSync(dpy, False);
    usleep(300000);
    check(wnear(125, 162, wpixel(105, 162), 0, "under the pointer") &&
	  wnear(105, 162, 0xff7f7f, 2, "the band"), "drawn under the pointer");
    t.top = XDoubleToFixed(172);
    t.bottom = XDoubleToFixed(195);
    t.left.p1.x = XDoubleToFixed(100);
    t.left.p1.y = XDoubleToFixed(172);
    t.left.p2.x = XDoubleToFixed(80);
    t.left.p2.y = XDoubleToFixed(195);
    t.right.p1.x = XDoubleToFixed(140);
    t.right.p1.y = XDoubleToFixed(172);
    t.right.p2.x = XDoubleToFixed(160);
    t.right.p2.y = XDoubleToFixed(195);
    XRenderCompositeTrapezoids(dpy, PictOpOver, sblack, wpict,
			       XRenderFindStandardFormat(dpy, PictStandardA8), 0, 0, &t, 1);
    memset(img, 0xc0, sizeof img);
    gi.width = 6;
    gi.height = 6;
    gi.x = 0;
    gi.y = 6;
    gi.xOff = 8;
    gi.yOff = 0;
    XRenderAddGlyphs(dpy, gs, &id, &gi, 1, img, sizeof img);
    XRenderCompositeString8(dpy, PictOpOver, sblack, wpict, NULL, gs, 0, 0, 200, 190, "\1\1\1\1", 4);
    XRenderFreeGlyphSet(dpy, gs);
    XRenderFreePicture(dpy, sblack);
}

int
main(int argc, char **argv)
{
    int hold = argc > 1 && !strcmp(argv[1], "--hold");
    int ev, er, major = 0, minor = 0;
    XSetWindowAttributes swa;
    XEvent e;

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
	fprintf(stderr, "cannot open the display\n");
	return 2;
    }
    XSetErrorHandler(on_error);
    if (!XRenderQueryExtension(dpy, &ev, &er) || !XRenderQueryVersion(dpy, &major, &minor)) {
	printf("FAIL  the server has no RENDER\n");
	return 2;
    }
    check(major == 0 && minor >= 10, "RENDER version 0.10 or later");
    printf("  (version %d.%d)\n", major, minor);
    check(XRenderFindStandardFormat(dpy, PictStandardARGB32) &&
	  XRenderFindStandardFormat(dpy, PictStandardRGB24) &&
	  XRenderFindStandardFormat(dpy, PictStandardA8) &&
	  XRenderFindStandardFormat(dpy, PictStandardA1) &&
	  XRenderFindVisualFormat(dpy, DefaultVisual(dpy, 0)),
	  "the formats: ARGB32, RGB24, A8, A1 and the screen visual's");

    swa.background_pixel = WhitePixel(dpy, 0);
    swa.event_mask = ExposureMask | StructureNotifyMask;
    win = XCreateWindow(dpy, DefaultRootWindow(dpy), 40, 40, W, H, 0, CopyFromParent,
			InputOutput, CopyFromParent, CWBackPixel | CWEventMask, &swa);
    XStoreName(dpy, win, "render test");
    XMapWindow(dpy, win);
    do
	XNextEvent(dpy, &e);
    while (e.type != Expose);
    wpict = XRenderCreatePicture(dpy, win, XRenderFindVisualFormat(dpy, DefaultVisual(dpy, 0)), 0, NULL);
    if (hold)
	sleep(1);	/* (the clients have the window as it was mapped first) */

    draw_and_check();

    if (hold) {
	char line[64];

	printf("drawn\n");
	fflush(stdout);
	/* each "again": more drawn, only by what RENDER composites itself */
	while (fgets(line, sizeof line, stdin)) {
	    if (!strncmp(line, "anim", 4)) {
		XRenderColor halfred = colour(0x8000, 0x8000, 0, 0);
		XRenderColor blue = colour(0xffff, 0, 0, 0xffff);
		XAnimCursor elts[2];
		Picture p0 = pixmap_picture(16, 16, 32, PictStandardARGB32, halfred, NULL);
		Picture p1 = pixmap_picture(24, 24, 32, PictStandardARGB32, blue, NULL);

		elts[0].cursor = XRenderCreateCursor(dpy, p0, 8, 8);
		elts[0].delay = 60;
		elts[1].cursor = XRenderCreateCursor(dpy, p1, 12, 12);
		elts[1].delay = 60;
		XDefineCursor(dpy, win, XRenderCreateAnimCursor(dpy, 2, elts));
		XFreeCursor(dpy, elts[0].cursor);
		XFreeCursor(dpy, elts[1].cursor);
		XRenderFreePicture(dpy, p0);
		XRenderFreePicture(dpy, p1);
		XSync(dpy, False);
		printf("anim\n");
		fflush(stdout);
		continue;
	    }
	    if (strncmp(line, "again", 5))
		continue;
	    draw_again();
	    XSync(dpy, False);
	    printf("drawn\n");
	    fflush(stdout);
	}
    }
    XCloseDisplay(dpy);
    return failed;
}
