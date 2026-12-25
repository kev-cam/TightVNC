/*
 * dixcompat.h: the few interfaces of later X servers (xorg-server 1.4) that
 * the extensions ported from there (XFIXES, RENDER) use, on this server's
 * older dix.  Written for TightVNC's Xvnc; MIT/X11 licence like the code
 * it serves.
 */
#ifndef DIXCOMPAT_H
#define DIXCOMPAT_H

#include "misc.h"
#include "dix.h"
#include "resource.h"
#include "dixstruct.h"
#include "windowstr.h"
#include "gcstruct.h"

/* the bits a pixel of a pixmap depth takes (as cfb works it out) */
#ifndef BitsPerPixel
#include "servermd.h"
#define BitsPerPixel(d) (\
    PixmapWidthPaddingInfo[d].notPower2 ? \
    (PixmapWidthPaddingInfo[d].bytesPerPixel * 8) : \
    ((1 << PixmapWidthPaddingInfo[d].padBytesLog2) * 8 / \
    (PixmapWidthPaddingInfo[d].padRoundUp+1)))
#endif

/* symbol visibility markers: everything is visible in this server */
#ifndef _X_EXPORT
#define _X_EXPORT
#endif
#ifndef _X_HIDDEN
#define _X_HIDDEN
#endif
#ifndef _X_INLINE
#define _X_INLINE __inline__
#endif

#define DixUnknownAccess	SecurityUnknownAccess
#define DixReadAccess		SecurityReadAccess
#define DixWriteAccess		SecurityWriteAccess
#define DixDestroyAccess	SecurityDestroyAccess
#define DixCreateAccess		SecurityWriteAccess
#define DixAddAccess		SecurityWriteAccess
#define DixGetAttrAccess	SecurityReadAccess
#define DixSetAttrAccess	SecurityWriteAccess

#ifndef M_ANY
#define M_ANY		(-1)
#define M_WINDOW	(1 << DRAWABLE_WINDOW)
#define M_DRAWABLE	(M_WINDOW | (1 << DRAWABLE_PIXMAP))
#endif

static __inline__ int
dixLookupWindow(WindowPtr *pWin, XID id, ClientPtr client, Mask access)
{
    *pWin = (WindowPtr) SecurityLookupWindow(id, client, access);
    if (!*pWin) {
	client->errorValue = id;
	return BadWindow;
    }
    return Success;
}

static __inline__ int
dixLookupDrawable(DrawablePtr *pDraw, XID id, ClientPtr client,
		  Mask type, Mask access)
{
    DrawablePtr d;

    *pDraw = NULL;
    client->errorValue = id;
    if (id == INVALID)
	return BadDrawable;
    d = (DrawablePtr) SecurityLookupIDByClass(client, id, RC_DRAWABLE, access);
    if (!d)
	return (type == M_WINDOW) ? BadWindow : BadDrawable;
    /* (a type of 0 is any drawable, as M_ANY is) */
    if (type != M_ANY && type != 0 && !((1 << d->type) & type))
	return BadMatch;
    *pDraw = d;
    return Success;
}

static __inline__ int
dixLookupGC(GCPtr *pGC, XID id, ClientPtr client, Mask access)
{
    *pGC = (GCPtr) SecurityLookupIDByType(client, id, RT_GC, access);
    if (!*pGC) {
	client->errorValue = id;
	return BadGC;
    }
    return Success;
}

/* a region with nothing in it (later servers' REGION_NULL) */
#ifndef REGION_NULL
#define REGION_NULL(_pScreen, _pReg) REGION_INIT(_pScreen, _pReg, NullBox, 1)
#endif

#endif /* DIXCOMPAT_H */
