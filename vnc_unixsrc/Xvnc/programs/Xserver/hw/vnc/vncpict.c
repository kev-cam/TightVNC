/*
 * vncpict.c: RENDER's drawing in TightVNC's Xvnc, done by pixman on the
 * framebuffer (windows) and on cfb's pixmaps, and reported to the VNC and
 * Xpra clients like the core drawing is.
 *
 * After fb/fbpict.c and fb/fbtrap.c of xorg-server 1.4.2:
 *
 * Copyright © 2000 SuSE, Inc.
 * Copyright © 2007 Red Hat, Inc.
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of SuSE not be used in advertising or
 * publicity pertaining to distribution of the software without specific,
 * written prior permission.  SuSE makes no representations about the
 * suitability of this software for any purpose.  It is provided "as is"
 * without express or implied warranty.
 *
 * SuSE DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE, INCLUDING ALL
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO EVENT SHALL SuSE
 * BE LIABLE FOR ANY SPECIAL, INDIRECT OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifdef RENDER

#include <string.h>
#include <stdlib.h>
#include "scrnintstr.h"
#include "pixmapstr.h"
#include "windowstr.h"
#include "regionstr.h"
#include "picturestr.h"
#include "mipict.h"
#include "rfb.h"

/* (hw/vnc) a part of the screen changes, outside the GC ops: told to the
   clients; and the software pointer taken off a part of the screen first */
extern void rfbDamageRegion(ScreenPtr pScreen, RegionPtr pRegion);
extern void rfbSpriteRemoveCursorBox(ScreenPtr pScreen, BoxPtr pBox);

/*
 * The pixmap a window is drawn in (COMPOSITE: the screen's, or one of its
 * own), and where that pixmap's (0,0) is on the screen; NULL when there is
 * only the framebuffer.
 */
static PixmapPtr
vncWindowPixmap(WindowPtr pWin, int *ox, int *oy)
{
    PixmapPtr p = NULL;

    *ox = *oy = 0;
#ifdef COMPOSITE
    if (pWin->drawable.pScreen->GetWindowPixmap) {
	p = (*pWin->drawable.pScreen->GetWindowPixmap)(pWin);
	*ox = p->screen_x;
	*oy = p->screen_y;
    }
#endif
    return p;
}

/* a window drawn on the screen itself: what it draws the viewers are sent */
static Bool
vncOnScreen(DrawablePtr pDraw)
{
#ifdef COMPOSITE
    ScreenPtr pScreen = pDraw->pScreen;

    if (pDraw->type == DRAWABLE_WINDOW && pScreen->GetWindowPixmap &&
	(*pScreen->GetWindowPixmap)((WindowPtr) pDraw) != (*pScreen->GetScreenPixmap)(pScreen))
	return FALSE;
#endif
    return pDraw->type == DRAWABLE_WINDOW;
}

/*
 * The drawable's pixels as an image, and where the image's (0,0) is in the
 * coordinates the requests' are turned into: a window's are screen
 * coordinates, its pixels the framebuffer's or (COMPOSITE) those of the
 * pixmap it is drawn in; a pixmap's are its own.
 */
static pixman_image_t *
vncBitsImage(PicturePtr pict, int *ox, int *oy)
{
    DrawablePtr pDraw = pict->pDrawable;
    PixmapPtr p;

    *ox = *oy = 0;
    if (pDraw->type == DRAWABLE_WINDOW) {
	p = vncWindowPixmap((WindowPtr) pDraw, ox, oy);
	if (!p)
	    return pixman_image_create_bits((pixman_format_code_t) pict->format,
					    rfbScreen.width, rfbScreen.height,
					    (uint32_t *) rfbScreen.pfbMemory,
					    rfbScreen.paddedWidthInBytes);
    } else
	p = (PixmapPtr) pDraw;
    return pixman_image_create_bits((pixman_format_code_t) pict->format,
				    p->drawable.width, p->drawable.height,
				    (uint32_t *) p->devPrivate.ptr, p->devKind);
}

/* an X region, less (ox, oy), as the image's clip */
static void
vncSetClip(pixman_image_t *image, RegionPtr pRegion, int ox, int oy)
{
    int n = REGION_NUM_RECTS(pRegion), i;
    BoxPtr pBox = REGION_RECTS(pRegion);
    pixman_box32_t one, *boxes = n > 1 ? malloc(n * sizeof(pixman_box32_t)) : &one;
    pixman_region32_t clip;

    if (!boxes)
	return;
    for (i = 0; i < n; i++) {
	boxes[i].x1 = pBox[i].x1 - ox;
	boxes[i].y1 = pBox[i].y1 - oy;
	boxes[i].x2 = pBox[i].x2 - ox;
	boxes[i].y2 = pBox[i].y2 - oy;
    }
    pixman_region32_init_rects(&clip, boxes, n);
    pixman_image_set_clip_region32(image, &clip);
    pixman_region32_fini(&clip);
    if (boxes != &one)
	free(boxes);
}

static pixman_image_t *vncImageFromPict(PicturePtr pict, Bool has_clip, int *ox, int *oy);

static pixman_image_t *
vncBitsPicture(PicturePtr pict, Bool has_clip, int *ox, int *oy)
{
    pixman_image_t *image = vncBitsImage(pict, ox, oy);

    if (!image)
	return NULL;
    /* pCompositeClip is undefined for source pictures, so only set the
       clip region for pictures with drawables */
    if (has_clip) {
	if (pict->clientClipType != CT_NONE)
	    pixman_image_set_has_client_clip(image, TRUE);
	vncSetClip(image, pict->pCompositeClip, *ox, *oy);
    }
    if (pict->pFormat->index.devPrivate)
	pixman_image_set_indexed(image, pict->pFormat->index.devPrivate);
    return image;
}

static pixman_image_t *
vncSolidFill(PicturePtr pict)
{
    CARD32 c = pict->pSourcePict->solidFill.color, a, r, g, b;
    pixman_color_t color;

    a = (c >> 24) & 0xff;
    r = (c >> 16) & 0xff;
    g = (c >> 8) & 0xff;
    b = c & 0xff;
    color.alpha = (a << 8) | a;
    color.red = (r << 8) | r;
    color.green = (g << 8) | g;
    color.blue = (b << 8) | b;
    return pixman_image_create_solid_fill(&color);
}

static pixman_image_t *
vncGradient(PicturePtr pict)
{
    SourcePictPtr sp = pict->pSourcePict;
    PictGradient *gradient = &sp->gradient;
    pixman_gradient_stop_t *stops = (pixman_gradient_stop_t *) gradient->stops;
    pixman_point_fixed_t p1, p2;

    switch (sp->type) {
    case SourcePictTypeLinear:
	p1.x = sp->linear.p1.x;
	p1.y = sp->linear.p1.y;
	p2.x = sp->linear.p2.x;
	p2.y = sp->linear.p2.y;
	return pixman_image_create_linear_gradient(&p1, &p2, stops, gradient->nstops);
    case SourcePictTypeRadial:
	p1.x = sp->radial.c1.x;
	p1.y = sp->radial.c1.y;
	p2.x = sp->radial.c2.x;
	p2.y = sp->radial.c2.y;
	return pixman_image_create_radial_gradient(&p1, &p2, sp->radial.c1.radius,
						   sp->radial.c2.radius, stops,
						   gradient->nstops);
    case SourcePictTypeConical:
	p1.x = sp->conical.center.x;
	p1.y = sp->conical.center.y;
	return pixman_image_create_conical_gradient(&p1, sp->conical.angle, stops,
						    gradient->nstops);
    }
    return NULL;
}

static void
vncSetProperties(pixman_image_t *image, PicturePtr pict)
{
    pixman_repeat_t repeat;
    pixman_filter_t filter;

    if (pict->transform)
	pixman_image_set_transform(image, (pixman_transform_t *) pict->transform);
    switch (pict->repeatType) {
    default:
    case RepeatNone:
	repeat = PIXMAN_REPEAT_NONE;
	break;
    case RepeatPad:
	repeat = PIXMAN_REPEAT_PAD;
	break;
    case RepeatNormal:
	repeat = PIXMAN_REPEAT_NORMAL;
	break;
    case RepeatReflect:
	repeat = PIXMAN_REPEAT_REFLECT;
	break;
    }
    pixman_image_set_repeat(image, repeat);
    if (pict->alphaMap) {
	int aox, aoy;
	pixman_image_t *alpha_map = vncImageFromPict(pict->alphaMap, TRUE, &aox, &aoy);

	/* (an alpha map of a window drawn in a pixmap of its own is taken to
	   be where the picture is) */
	pixman_image_set_alpha_map(image, alpha_map, pict->alphaOrigin.x,
				   pict->alphaOrigin.y);
	if (alpha_map)
	    pixman_image_unref(alpha_map);
    }
    pixman_image_set_component_alpha(image, pict->componentAlpha);
    switch (pict->filter) {
    default:
    case PictFilterNearest:
    case PictFilterFast:
	filter = PIXMAN_FILTER_NEAREST;
	break;
    case PictFilterBilinear:
    case PictFilterGood:
	filter = PIXMAN_FILTER_BILINEAR;
	break;
    case PictFilterConvolution:
	filter = PIXMAN_FILTER_CONVOLUTION;
	break;
    }
    pixman_image_set_filter(image, filter, (pixman_fixed_t *) pict->filter_params,
			    pict->filter_nparams);
    pixman_image_set_source_clipping(image, TRUE);
}

static pixman_image_t *
vncImageFromPict(PicturePtr pict, Bool has_clip, int *ox, int *oy)
{
    pixman_image_t *image = NULL;

    *ox = *oy = 0;
    if (!pict)
	return NULL;
    if (pict->pDrawable)
	image = vncBitsPicture(pict, has_clip, ox, oy);
    else if (pict->pSourcePict) {
	if (pict->pSourcePict->type == SourcePictTypeSolidFill)
	    image = vncSolidFill(pict);
	else
	    image = vncGradient(pict);
    }
    if (image)
	vncSetProperties(image, pict);
    return image;
}

/* a window's pixels about to change (screen coordinates): the pointer off
   them, and the clients told */
static void
vncDrawing(DrawablePtr pDraw, RegionPtr pRegion)
{
    if (!vncOnScreen(pDraw) || !REGION_NOTEMPTY(pDraw->pScreen, pRegion))
	return;
    rfbSpriteRemoveCursorBox(pDraw->pScreen, REGION_EXTENTS(pDraw->pScreen, pRegion));
    rfbDamageRegion(pDraw->pScreen, pRegion);
}

static void
vncComposite(CARD8 op, PicturePtr pSrc, PicturePtr pMask, PicturePtr pDst,
	     INT16 xSrc, INT16 ySrc, INT16 xMask, INT16 yMask,
	     INT16 xDst, INT16 yDst, CARD16 width, CARD16 height)
{
    pixman_image_t *src, *mask, *dest;
    int sox, soy, mox, moy, dox, doy;
    RegionRec region;

    xDst += pDst->pDrawable->x;
    yDst += pDst->pDrawable->y;
    if (pSrc->pDrawable) {
	xSrc += pSrc->pDrawable->x;
	ySrc += pSrc->pDrawable->y;
    }
    if (pMask && pMask->pDrawable) {
	xMask += pMask->pDrawable->x;
	yMask += pMask->pDrawable->y;
    }

    /* what is drawn, clipped by all of them; the sources are validated
       (the pointer taken off a window that is read) */
    if (!miComputeCompositeRegion(&region, pSrc, pMask, pDst, xSrc, ySrc,
				  xMask, yMask, xDst, yDst, width, height))
	return;
    vncDrawing(pDst->pDrawable, &region);

    src = vncImageFromPict(pSrc, TRUE, &sox, &soy);
    mask = vncImageFromPict(pMask, TRUE, &mox, &moy);
    dest = vncImageFromPict(pDst, FALSE, &dox, &doy);
    if (dest)
	vncSetClip(dest, &region, dox, doy);
    if (src && dest && !(pMask && !mask))
	pixman_image_composite(op, src, mask, dest, xSrc - sox, ySrc - soy,
			       xMask - mox, yMask - moy, xDst - dox, yDst - doy,
			       width, height);
    if (src)
	pixman_image_unref(src);
    if (mask)
	pixman_image_unref(mask);
    if (dest)
	pixman_image_unref(dest);
    REGION_UNINIT(pDst->pDrawable->pScreen, &region);
}

/* drawing straight into a picture (a mask, mostly): into a window only
   within its clip, which is told as changed */
static pixman_image_t *
vncDirectImage(PicturePtr pPicture, int *ox, int *oy)
{
    DrawablePtr pDraw = pPicture->pDrawable;
    pixman_image_t *image;

    *ox = *oy = 0;
    if (!pDraw)
	return NULL;
    image = vncImageFromPict(pPicture, pDraw->type == DRAWABLE_WINDOW, ox, oy);
    if (image && pDraw->type == DRAWABLE_WINDOW)
	vncDrawing(pDraw, pPicture->pCompositeClip);
    return image;
}

static void
vncAddTraps(PicturePtr pPicture, INT16 x_off, INT16 y_off, int ntrap, xTrap *traps)
{
    int ox, oy;
    pixman_image_t *image = vncDirectImage(pPicture, &ox, &oy);

    if (!image)
	return;
    pixman_add_traps(image, x_off + pPicture->pDrawable->x - ox,
		     y_off + pPicture->pDrawable->y - oy, ntrap, (pixman_trap_t *) traps);
    pixman_image_unref(image);
}

static void
vncRasterizeTrapezoid(PicturePtr pPicture, xTrapezoid *trap, int x_off, int y_off)
{
    int ox, oy;
    pixman_image_t *image = vncDirectImage(pPicture, &ox, &oy);

    if (!image)
	return;
    pixman_rasterize_trapezoid(image, (pixman_trapezoid_t *) trap,
			       x_off + pPicture->pDrawable->x - ox,
			       y_off + pPicture->pDrawable->y - oy);
    pixman_image_unref(image);
}

static int
vncGreaterY(xPointFixed *a, xPointFixed *b)
{
    if (a->y == b->y)
	return a->x > b->x;
    return a->y > b->y;
}

/* (y increases downwards) */
static int
vncClockwise(xPointFixed *ref, xPointFixed *a, xPointFixed *b)
{
    xPointFixed ad, bd;

    ad.x = a->x - ref->x;
    ad.y = a->y - ref->y;
    bd.x = b->x - ref->x;
    bd.y = b->y - ref->y;
    return ((xFixed_32_32) bd.y * ad.x - (xFixed_32_32) ad.y * bd.x) < 0;
}

/* a triangle is two trapezoids */
static void
vncAddTriangles(PicturePtr pPicture, INT16 x_off, INT16 y_off, int ntri, xTriangle *tris)
{
    xPointFixed *top, *left, *right, *tmp;
    xTrapezoid trap;

    for (; ntri; ntri--, tris++) {
	top = &tris->p1;
	left = &tris->p2;
	right = &tris->p3;
	if (vncGreaterY(top, left)) {
	    tmp = left; left = top; top = tmp;
	}
	if (vncGreaterY(top, right)) {
	    tmp = right; right = top; top = tmp;
	}
	if (vncClockwise(top, right, left)) {
	    tmp = right; right = left; left = tmp;
	}
	trap.top = top->y;
	trap.left.p1 = *top;
	trap.left.p2 = *left;
	trap.right.p1 = *top;
	trap.right.p2 = *right;
	trap.bottom = right->y < left->y ? right->y : left->y;
	vncRasterizeTrapezoid(pPicture, &trap, x_off, y_off);
	if (right->y < left->y) {
	    trap.top = right->y;
	    trap.bottom = left->y;
	    trap.right.p1 = *right;
	    trap.right.p2 = *left;
	} else {
	    trap.top = left->y;
	    trap.bottom = right->y;
	    trap.left.p1 = *left;
	    trap.left.p2 = *right;
	}
	vncRasterizeTrapezoid(pPicture, &trap, x_off, y_off);
    }
}

/* the screen's RENDER: the default picture formats of its depths */
Bool
vncPictureInit(ScreenPtr pScreen)
{
    PictureScreenPtr ps;

    if (!miPictureInit(pScreen, 0, 0))
	return FALSE;
    ps = GetPictureScreen(pScreen);
    ps->Composite = vncComposite;
    ps->Glyphs = miGlyphs;
    ps->CompositeRects = miCompositeRects;
    ps->RasterizeTrapezoid = vncRasterizeTrapezoid;
    ps->AddTraps = vncAddTraps;
    ps->AddTriangles = vncAddTriangles;
    return TRUE;
}

#endif /* RENDER */
