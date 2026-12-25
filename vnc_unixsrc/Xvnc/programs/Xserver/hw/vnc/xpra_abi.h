/*
 * xpra_abi.h - the layout of every server structure the Xpra relay reads,
 * as the compiler sees it.  Included by xpra_core.c and by xpra.c, both
 * compiled with the server's DEFS and INCS, so that each side computes the
 * table from the headers it was built with (xpraAbiFill).  The core refuses
 * a relay whose table differs from its own.
 *
 * A server structure or field the relay starts to read goes into this
 * list; so does a constant whose value the relay depends on.  Bit-fields
 * cannot be offsetof'd: their position is probed.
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

#ifndef XPRA_ABI_H
#define XPRA_ABI_H

#include <stddef.h>
#include <string.h>

/* the server headers the relay reads, in xpra.c's order (xpra.c:62-76) */
#include "scrnintstr.h"
#include "windowstr.h"
#include "regionstr.h"
#include "propertyst.h"
#include "inputstr.h"
#include "dixstruct.h"
#include "colormapst.h"
#include "cursorstr.h"
#include "servermd.h"
#include "Xatom.h"
#include "rfb.h"                        /* and osdep.h */
#include "input.h"
#include "mipointer.h"
#include "sprite.h"
#include "selection.h"
#include "resource.h"

#ifdef _XSERVER64
#define XPRA_ABI_XSERVER64 1UL
#else
#define XPRA_ABI_XSERVER64 0UL
#endif
#ifdef NEED_SCREEN_REGIONS
#define XPRA_ABI_SCREEN_REGIONS 1UL
#else
#define XPRA_ABI_SCREEN_REGIONS 0UL
#endif

#ifdef ARGB_CURSOR
#define XPRA_ABI_ARGB(X) X("CursorBits.argb", XPRA_ABI_OFF(CursorBits, argb))
#else
#define XPRA_ABI_ARGB(X)
#endif

#define XPRA_ABI_SIZE(T)        ((unsigned long)sizeof(T))
#define XPRA_ABI_OFF(T, m)      ((unsigned long)offsetof(T, m))

/* where the first bit set lies: a bit-field set to 1 in a zeroed struct */
static unsigned long
xpraAbiFirstBit(const unsigned char *p, size_t n)
{
    size_t i;
    int b;

    for (i = 0; i < n; i++)
        for (b = 0; b < 8; b++)
            if (p[i] & (1u << b))
                return (unsigned long)(i * 8 + b);
    return ~0UL;
}

#define XPRA_ABI_BIT_PROBE(T, m) \
static unsigned long \
xpraAbiBit_##T##_##m(void) \
{ \
    T x; \
    memset(&x, 0, sizeof(x)); \
    x.m = 1; \
    return xpraAbiFirstBit((const unsigned char *)&x, sizeof(x)); \
}
XPRA_ABI_BIT_PROBE(WindowRec, overrideRedirect)
XPRA_ABI_BIT_PROBE(WindowRec, viewable)

/* tests/run-tests (relay_abi_real) builds a relay with one entry more */
#ifdef XPRA_ABI_TEST_SKEW
#define XPRA_ABI_SKEW(X) X("test skew", 1UL)
#else
#define XPRA_ABI_SKEW(X)
#endif

#define XPRA_ABI_LIST(X) \
    X("sizeof(void *)", XPRA_ABI_SIZE(void *)) \
    X("sizeof(int)", XPRA_ABI_SIZE(int)) \
    X("sizeof(long)", XPRA_ABI_SIZE(long)) \
    X("sizeof(pointer)", XPRA_ABI_SIZE(pointer)) \
    X("sizeof(Bool)", XPRA_ABI_SIZE(Bool)) \
    X("sizeof(XID)", XPRA_ABI_SIZE(XID)) \
    X("sizeof(Atom)", XPRA_ABI_SIZE(Atom)) \
    X("sizeof(Mask)", XPRA_ABI_SIZE(Mask)) \
    X("sizeof(CARD32)", XPRA_ABI_SIZE(CARD32)) \
    X("_XSERVER64", XPRA_ABI_XSERVER64) \
    X("NEED_SCREEN_REGIONS", XPRA_ABI_SCREEN_REGIONS) \
    X("MAXCLIENTS", (unsigned long)MAXCLIENTS) \
    X("MAXSCREENS", (unsigned long)MAXSCREENS) \
    X("MAXSOCKS", (unsigned long)MAXSOCKS) \
    X("CLIENTOFFSET", (unsigned long)CLIENTOFFSET) \
    X("CLIENT_BITS(~0)", (unsigned long)CLIENT_BITS(~(XID)0)) \
    X("RT_WINDOW", (unsigned long)RT_WINDOW) \
    X("sizeof(TimeStamp)", XPRA_ABI_SIZE(TimeStamp)) \
    X("TimeStamp.milliseconds", XPRA_ABI_OFF(TimeStamp, milliseconds)) \
    X("sizeof(ClientRec)", XPRA_ABI_SIZE(ClientRec)) \
    X("ClientRec.index", XPRA_ABI_OFF(ClientRec, index)) \
    X("ClientRec.requestBuffer", XPRA_ABI_OFF(ClientRec, requestBuffer)) \
    X("ClientRec.osPrivate", XPRA_ABI_OFF(ClientRec, osPrivate)) \
    X("ClientRec.errorValue", XPRA_ABI_OFF(ClientRec, errorValue)) \
    X("ClientRec.clientGone", XPRA_ABI_OFF(ClientRec, clientGone)) \
    X("ClientRec.noClientException", XPRA_ABI_OFF(ClientRec, noClientException)) \
    X("ClientRec.req_len", XPRA_ABI_OFF(ClientRec, req_len)) \
    X("ClientRec.clientState", XPRA_ABI_OFF(ClientRec, clientState)) \
    X("sizeof(DrawableRec)", XPRA_ABI_SIZE(DrawableRec)) \
    X("DrawableRec.class", XPRA_ABI_OFF(DrawableRec, class)) \
    X("DrawableRec.id", XPRA_ABI_OFF(DrawableRec, id)) \
    X("DrawableRec.x", XPRA_ABI_OFF(DrawableRec, x)) \
    X("DrawableRec.y", XPRA_ABI_OFF(DrawableRec, y)) \
    X("DrawableRec.width", XPRA_ABI_OFF(DrawableRec, width)) \
    X("DrawableRec.height", XPRA_ABI_OFF(DrawableRec, height)) \
    X("sizeof(WindowRec)", XPRA_ABI_SIZE(WindowRec)) \
    X("WindowRec.drawable", XPRA_ABI_OFF(WindowRec, drawable)) \
    X("WindowRec.parent", XPRA_ABI_OFF(WindowRec, parent)) \
    X("WindowRec.nextSib", XPRA_ABI_OFF(WindowRec, nextSib)) \
    X("WindowRec.prevSib", XPRA_ABI_OFF(WindowRec, prevSib)) \
    X("WindowRec.firstChild", XPRA_ABI_OFF(WindowRec, firstChild)) \
    X("WindowRec.lastChild", XPRA_ABI_OFF(WindowRec, lastChild)) \
    X("WindowRec.borderClip", XPRA_ABI_OFF(WindowRec, borderClip)) \
    X("WindowRec.winSize", XPRA_ABI_OFF(WindowRec, winSize)) \
    X("WindowRec.borderWidth", XPRA_ABI_OFF(WindowRec, borderWidth)) \
    X("WindowRec.optional", XPRA_ABI_OFF(WindowRec, optional)) \
    X("bit WindowRec.overrideRedirect", xpraAbiBit_WindowRec_overrideRedirect()) \
    X("bit WindowRec.viewable", xpraAbiBit_WindowRec_viewable()) \
    X("WindowOptRec.otherClients", XPRA_ABI_OFF(WindowOptRec, otherClients)) \
    X("WindowOptRec.userProps", XPRA_ABI_OFF(WindowOptRec, userProps)) \
    X("OtherClients.next", XPRA_ABI_OFF(OtherClients, next)) \
    X("OtherClients.resource", XPRA_ABI_OFF(OtherClients, resource)) \
    X("OtherClients.mask", XPRA_ABI_OFF(OtherClients, mask)) \
    X("PropertyRec.next", XPRA_ABI_OFF(PropertyRec, next)) \
    X("PropertyRec.propertyName", XPRA_ABI_OFF(PropertyRec, propertyName)) \
    X("PropertyRec.type", XPRA_ABI_OFF(PropertyRec, type)) \
    X("PropertyRec.format", XPRA_ABI_OFF(PropertyRec, format)) \
    X("PropertyRec.size", XPRA_ABI_OFF(PropertyRec, size)) \
    X("PropertyRec.data", XPRA_ABI_OFF(PropertyRec, data)) \
    X("sizeof(Selection)", XPRA_ABI_SIZE(Selection)) \
    X("Selection.selection", XPRA_ABI_OFF(Selection, selection)) \
    X("Selection.lastTimeChanged", XPRA_ABI_OFF(Selection, lastTimeChanged)) \
    X("Selection.window", XPRA_ABI_OFF(Selection, window)) \
    X("Selection.pWin", XPRA_ABI_OFF(Selection, pWin)) \
    X("Selection.client", XPRA_ABI_OFF(Selection, client)) \
    X("CursorRec.bits", XPRA_ABI_OFF(CursorRec, bits)) \
    X("CursorRec.foreRed", XPRA_ABI_OFF(CursorRec, foreRed)) \
    X("CursorRec.foreGreen", XPRA_ABI_OFF(CursorRec, foreGreen)) \
    X("CursorRec.foreBlue", XPRA_ABI_OFF(CursorRec, foreBlue)) \
    X("CursorRec.backRed", XPRA_ABI_OFF(CursorRec, backRed)) \
    X("CursorRec.backGreen", XPRA_ABI_OFF(CursorRec, backGreen)) \
    X("CursorRec.backBlue", XPRA_ABI_OFF(CursorRec, backBlue)) \
    X("CursorBits.source", XPRA_ABI_OFF(CursorBits, source)) \
    X("CursorBits.mask", XPRA_ABI_OFF(CursorBits, mask)) \
    X("CursorBits.width", XPRA_ABI_OFF(CursorBits, width)) \
    X("CursorBits.height", XPRA_ABI_OFF(CursorBits, height)) \
    X("CursorBits.xhot", XPRA_ABI_OFF(CursorBits, xhot)) \
    X("CursorBits.yhot", XPRA_ABI_OFF(CursorBits, yhot)) \
    XPRA_ABI_ARGB(X) \
    X("ColormapRec.pVisual", XPRA_ABI_OFF(ColormapRec, pVisual)) \
    X("ColormapRec.red", XPRA_ABI_OFF(ColormapRec, red)) \
    X("VisualRec.ColormapEntries", XPRA_ABI_OFF(VisualRec, ColormapEntries)) \
    X("sizeof(Entry)", XPRA_ABI_SIZE(Entry)) \
    X("Entry.co", XPRA_ABI_OFF(Entry, co)) \
    X("Entry.fShared", XPRA_ABI_OFF(Entry, fShared)) \
    X("LOCO.red", XPRA_ABI_OFF(LOCO, red)) \
    X("LOCO.green", XPRA_ABI_OFF(LOCO, green)) \
    X("LOCO.blue", XPRA_ABI_OFF(LOCO, blue)) \
    X("SHCO.red", XPRA_ABI_OFF(SHCO, red)) \
    X("SHCO.green", XPRA_ABI_OFF(SHCO, green)) \
    X("SHCO.blue", XPRA_ABI_OFF(SHCO, blue)) \
    X("SHAREDCOLOR.color", XPRA_ABI_OFF(SHAREDCOLOR, color)) \
    X("InputInfo.keyboard", XPRA_ABI_OFF(InputInfo, keyboard)) \
    X("DeviceIntRec.grab", XPRA_ABI_OFF(DeviceIntRec, grab)) \
    X("DeviceIntRec.focus", XPRA_ABI_OFF(DeviceIntRec, focus)) \
    X("FocusClassRec.win", XPRA_ABI_OFF(FocusClassRec, win)) \
    X("GrabRec.resource", XPRA_ABI_OFF(GrabRec, resource)) \
    X("sizeof(BoxRec)", XPRA_ABI_SIZE(BoxRec)) \
    X("sizeof(RegionRec)", XPRA_ABI_SIZE(RegionRec)) \
    X("RegionRec.extents", XPRA_ABI_OFF(RegionRec, extents)) \
    X("RegionRec.data", XPRA_ABI_OFF(RegionRec, data)) \
    X("sizeof(RegDataRec)", XPRA_ABI_SIZE(RegDataRec)) \
    X("RegDataRec.size", XPRA_ABI_OFF(RegDataRec, size)) \
    X("RegDataRec.numRects", XPRA_ABI_OFF(RegDataRec, numRects)) \
    X("ScreenInfo.bitmapBitOrder", XPRA_ABI_OFF(ScreenInfo, bitmapBitOrder)) \
    X("ScreenInfo.numScreens", XPRA_ABI_OFF(ScreenInfo, numScreens)) \
    X("ScreenInfo.screens", XPRA_ABI_OFF(ScreenInfo, screens)) \
    X("sizeof(PaddingInfo)", XPRA_ABI_SIZE(PaddingInfo)) \
    X("PaddingInfo.padRoundUp", XPRA_ABI_OFF(PaddingInfo, padRoundUp)) \
    X("PaddingInfo.padPixelsLog2", XPRA_ABI_OFF(PaddingInfo, padPixelsLog2)) \
    X("PaddingInfo.padBytesLog2", XPRA_ABI_OFF(PaddingInfo, padBytesLog2)) \
    X("PaddingInfo.notPower2", XPRA_ABI_OFF(PaddingInfo, notPower2)) \
    X("PaddingInfo.bytesPerPixel", XPRA_ABI_OFF(PaddingInfo, bytesPerPixel)) \
    X("sizeof(xEvent)", XPRA_ABI_SIZE(xEvent)) \
    X("xEvent.u.u.type", XPRA_ABI_OFF(xEvent, u.u.type)) \
    X("xEvent.u.u.detail", XPRA_ABI_OFF(xEvent, u.u.detail)) \
    X("xEvent.u.selectionNotify.time", XPRA_ABI_OFF(xEvent, u.selectionNotify.time)) \
    X("xEvent.u.selectionNotify.requestor", XPRA_ABI_OFF(xEvent, u.selectionNotify.requestor)) \
    X("xEvent.u.selectionNotify.selection", XPRA_ABI_OFF(xEvent, u.selectionNotify.selection)) \
    X("xEvent.u.selectionNotify.target", XPRA_ABI_OFF(xEvent, u.selectionNotify.target)) \
    X("xEvent.u.selectionNotify.property", XPRA_ABI_OFF(xEvent, u.selectionNotify.property)) \
    X("xEvent.u.selectionRequest.time", XPRA_ABI_OFF(xEvent, u.selectionRequest.time)) \
    X("xEvent.u.selectionRequest.owner", XPRA_ABI_OFF(xEvent, u.selectionRequest.owner)) \
    X("xEvent.u.selectionRequest.requestor", XPRA_ABI_OFF(xEvent, u.selectionRequest.requestor)) \
    X("xEvent.u.selectionRequest.selection", XPRA_ABI_OFF(xEvent, u.selectionRequest.selection)) \
    X("xEvent.u.selectionRequest.target", XPRA_ABI_OFF(xEvent, u.selectionRequest.target)) \
    X("xEvent.u.selectionRequest.property", XPRA_ABI_OFF(xEvent, u.selectionRequest.property)) \
    X("xEvent.u.selectionClear.time", XPRA_ABI_OFF(xEvent, u.selectionClear.time)) \
    X("xEvent.u.selectionClear.window", XPRA_ABI_OFF(xEvent, u.selectionClear.window)) \
    X("xEvent.u.selectionClear.atom", XPRA_ABI_OFF(xEvent, u.selectionClear.atom)) \
    X("xEvent.u.clientMessage.window", XPRA_ABI_OFF(xEvent, u.clientMessage.window)) \
    X("xEvent.u.clientMessage.u.l.type", XPRA_ABI_OFF(xEvent, u.clientMessage.u.l.type)) \
    X("xEvent.u.clientMessage.u.l.longs0", XPRA_ABI_OFF(xEvent, u.clientMessage.u.l.longs0)) \
    X("xEvent.u.clientMessage.u.l.longs1", XPRA_ABI_OFF(xEvent, u.clientMessage.u.l.longs1)) \
    X("sizeof(xSetSelectionOwnerReq)", XPRA_ABI_SIZE(xSetSelectionOwnerReq)) \
    X("xSetSelectionOwnerReq.window", XPRA_ABI_OFF(xSetSelectionOwnerReq, window)) \
    X("xSetSelectionOwnerReq.selection", XPRA_ABI_OFF(xSetSelectionOwnerReq, selection)) \
    X("sizeof(xConvertSelectionReq)", XPRA_ABI_SIZE(xConvertSelectionReq)) \
    X("xConvertSelectionReq.requestor", XPRA_ABI_OFF(xConvertSelectionReq, requestor)) \
    X("xConvertSelectionReq.selection", XPRA_ABI_OFF(xConvertSelectionReq, selection)) \
    X("xConvertSelectionReq.target", XPRA_ABI_OFF(xConvertSelectionReq, target)) \
    X("xConvertSelectionReq.property", XPRA_ABI_OFF(xConvertSelectionReq, property)) \
    X("xConvertSelectionReq.time", XPRA_ABI_OFF(xConvertSelectionReq, time)) \
    X("sizeof(xSendEventReq)", XPRA_ABI_SIZE(xSendEventReq)) \
    X("xSendEventReq.destination", XPRA_ABI_OFF(xSendEventReq, destination)) \
    X("xSendEventReq.event", XPRA_ABI_OFF(xSendEventReq, event)) \
    X("sizeof(xChangePropertyReq)", XPRA_ABI_SIZE(xChangePropertyReq)) \
    X("xChangePropertyReq.window", XPRA_ABI_OFF(xChangePropertyReq, window)) \
    X("xChangePropertyReq.property", XPRA_ABI_OFF(xChangePropertyReq, property)) \
    X("rfbScreenInfo.width", XPRA_ABI_OFF(rfbScreenInfo, width)) \
    X("rfbScreenInfo.height", XPRA_ABI_OFF(rfbScreenInfo, height)) \
    X("rfbScreenInfo.paddedWidthInBytes", XPRA_ABI_OFF(rfbScreenInfo, paddedWidthInBytes)) \
    X("rfbScreenInfo.pfbMemory", XPRA_ABI_OFF(rfbScreenInfo, pfbMemory)) \
    X("rfbScreenInfo.cursorIsDrawn", XPRA_ABI_OFF(rfbScreenInfo, cursorIsDrawn)) \
    X("rfbScreenInfo.dontSendFramebufferUpdate", XPRA_ABI_OFF(rfbScreenInfo, dontSendFramebufferUpdate)) \
    X("sizeof(rfbPixelFormat)", XPRA_ABI_SIZE(rfbPixelFormat)) \
    X("rfbPixelFormat.bitsPerPixel", XPRA_ABI_OFF(rfbPixelFormat, bitsPerPixel)) \
    X("rfbPixelFormat.bigEndian", XPRA_ABI_OFF(rfbPixelFormat, bigEndian)) \
    X("rfbPixelFormat.trueColour", XPRA_ABI_OFF(rfbPixelFormat, trueColour)) \
    X("rfbPixelFormat.redMax", XPRA_ABI_OFF(rfbPixelFormat, redMax)) \
    X("rfbPixelFormat.greenMax", XPRA_ABI_OFF(rfbPixelFormat, greenMax)) \
    X("rfbPixelFormat.blueMax", XPRA_ABI_OFF(rfbPixelFormat, blueMax)) \
    X("rfbPixelFormat.redShift", XPRA_ABI_OFF(rfbPixelFormat, redShift)) \
    X("rfbPixelFormat.greenShift", XPRA_ABI_OFF(rfbPixelFormat, greenShift)) \
    X("rfbPixelFormat.blueShift", XPRA_ABI_OFF(rfbPixelFormat, blueShift)) \
    XPRA_ABI_SKEW(X)

#define XPRA_ABI_ONE(name, value) + 1
enum { XPRA_ABI_COUNT = 0 XPRA_ABI_LIST(XPRA_ABI_ONE) };
#undef XPRA_ABI_ONE

#ifdef XPRA_ABI_WANT_NAMES              /* the core's, for the log */
#define XPRA_ABI_NAME(name, value) name,
static const char *const xpraAbiNames[XPRA_ABI_COUNT] = {
    XPRA_ABI_LIST(XPRA_ABI_NAME)
};
#undef XPRA_ABI_NAME
#endif

/* v: XPRA_ABI_COUNT entries */
static void
xpraAbiFill(unsigned long *v)
{
    int i = 0;

#define XPRA_ABI_SET(name, value) v[i++] = (value);
    XPRA_ABI_LIST(XPRA_ABI_SET)
#undef XPRA_ABI_SET
}

#endif /* XPRA_ABI_H */
