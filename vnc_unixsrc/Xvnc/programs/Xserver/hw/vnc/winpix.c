/*
 * winpix.c: the pixmap each window of TightVNC's Xvnc is drawn in, for
 * COMPOSITE.  A window is drawn on the screen (the framebuffer) unless the
 * Composite extension has given it a pixmap of its own (SetWindowPixmap);
 * its children are then drawn in that pixmap too.
 *
 * cfb finds where to draw a window through cfbGetWindowPixmap, which asks
 * vncWindowDrawPixmap here: for a window with a pixmap of its own that is
 * a view of the pixmap, a PixmapRec whose bits start where the screen's
 * (0,0) would be, so that cfb draws the window at its screen coordinates
 * still.  cfb only ever draws inside the window's clip, which is inside
 * the pixmap.  GetWindowPixmap gives the pixmap itself.
 */

/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 D. Kevin Cameron
 *
 * This is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your
 * option) any later version.  It is distributed WITHOUT ANY WARRANTY; see
 * the file LICENCE.TXT.
 */

#ifdef COMPOSITE

#include "scrnintstr.h"
#include "pixmapstr.h"
#include "windowstr.h"

typedef struct {
    PixmapRec	view;		/* the pixmap as cfb is to see it */
    PixmapPtr	pixmap;		/* the window's own */
} WinViewRec, *WinViewPtr;

extern int cfb32ScreenPrivateIndex;	/* cfb32's screen pixmap */

static int winViewIndex = -1;
static unsigned long winViewGeneration;
static DestroyWindowProcPtr winViewDestroyWindow;

#define ScreenPixmap(s)	((PixmapPtr) (s)->devPrivates[cfb32ScreenPrivateIndex].ptr)
#define WinView(w)	((WinViewPtr) (w)->devPrivates[winViewIndex].ptr)

/* the pixmap cfb draws a window in (cfb.h: cfbGetWindowPixmap) */
PixmapPtr
vncWindowDrawPixmap(WindowPtr pWin)
{
    WinViewPtr v = winViewIndex < 0 ? NULL : WinView(pWin);
    PixmapPtr p;

    if (!v)
	return ScreenPixmap(pWin->drawable.pScreen);
    /* where the pixmap is on the screen is changed as the window moves */
    p = v->pixmap;
    v->view.devKind = p->devKind;
    v->view.devPrivate.ptr = (pointer) ((char *) p->devPrivate.ptr -
					(long) p->screen_y * p->devKind -
					(long) p->screen_x *
					(p->drawable.bitsPerPixel >> 3));
    return &v->view;
}

static PixmapPtr
vncGetWindowPixmap(WindowPtr pWin)
{
    WinViewPtr v = WinView(pWin);

    return v ? v->pixmap : ScreenPixmap(pWin->drawable.pScreen);
}

static void
vncSetWindowPixmap(WindowPtr pWin, PixmapPtr pPixmap)
{
    WinViewPtr v = WinView(pWin);

    if (!pPixmap || pPixmap == ScreenPixmap(pWin->drawable.pScreen)) {
	if (v) {
	    xfree(v);
	    pWin->devPrivates[winViewIndex].ptr = NULL;
	}
	return;
    }
    if (!v) {
	v = (WinViewPtr) xalloc(sizeof(WinViewRec));
	if (!v)
	    return;		/* drawn on the screen still */
	pWin->devPrivates[winViewIndex].ptr = (pointer) v;
    }
    v->pixmap = pPixmap;
    v->view = *pPixmap;
    v->view.refcnt = 1;
    (void) vncWindowDrawPixmap(pWin);
}

static PixmapPtr
vncGetScreenPixmap(ScreenPtr pScreen)
{
    return ScreenPixmap(pScreen);
}

static Bool
vncWinPixDestroyWindow(WindowPtr pWin)
{
    ScreenPtr pScreen = pWin->drawable.pScreen;
    Bool ret;

    if (WinView(pWin)) {
	xfree(WinView(pWin));
	pWin->devPrivates[winViewIndex].ptr = NULL;
    }
    pScreen->DestroyWindow = winViewDestroyWindow;
    ret = (*pScreen->DestroyWindow)(pWin);
    winViewDestroyWindow = pScreen->DestroyWindow;
    pScreen->DestroyWindow = vncWinPixDestroyWindow;
    return ret;
}

/* after cfb32ScreenInit: only a 32-bit framebuffer has window pixmaps */
Bool
vncWindowPixmapsInit(ScreenPtr pScreen)
{
    if (winViewGeneration != serverGeneration) {
	winViewIndex = AllocateWindowPrivateIndex();
	if (winViewIndex < 0)
	    return FALSE;
	winViewGeneration = serverGeneration;
    }
    if (!AllocateWindowPrivate(pScreen, winViewIndex, 0))
	return FALSE;
    pScreen->GetWindowPixmap = vncGetWindowPixmap;
    pScreen->SetWindowPixmap = vncSetWindowPixmap;
    pScreen->GetScreenPixmap = vncGetScreenPixmap;
    winViewDestroyWindow = pScreen->DestroyWindow;
    pScreen->DestroyWindow = vncWinPixDestroyWindow;
    return TRUE;
}

#endif /* COMPOSITE */
