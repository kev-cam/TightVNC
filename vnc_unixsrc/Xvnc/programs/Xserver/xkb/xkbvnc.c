/*
 * xkbvnc.c: what xorg-server 1.4.2's xkb/ wants of the server that this
 * one (XFree86 3.3) does not have: the XInput extension's event codes,
 * which XKB compares events with (no event has them here, without
 * XInput), the newer os's Xprintf and xstrdup, and dix's FixKeyState.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 D. Kevin Cameron
 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "misc.h"
#include "os.h"
#include "inputstr.h"
#include "xkbsrv.h"

#ifndef XINPUT
int DeviceValuator = -1;
int DeviceKeyPress = -1, DeviceKeyRelease = -1, DeviceMotionNotify = -1;
int DeviceButtonPress = -1, DeviceButtonRelease = -1;
int DeviceEnterNotify = -1, DeviceLeaveNotify = -1;
#endif

/* a string formatted in memory of its own (xfree it); NULL without memory */
char *
Xprintf(const char *format, ...)
{
    va_list va;
    char *s;
    int n;

    va_start(va, format);
    n = vsnprintf(NULL, 0, format, va);
    va_end(va);
    if (n < 0 || !(s = (char *) xalloc(n + 1)))
	return NULL;
    va_start(va, format);
    vsnprintf(s, n + 1, format, va);
    va_end(va);
    return s;
}

/* a copy of a string in memory of its own (xfree it) */
char *
xstrdup(const char *s)
{
    char *d;

    if (!s || !(d = (char *) xalloc(strlen(s) + 1)))
	return NULL;
    return strcpy(d, s);
}

/* (xorg-server 1.4.2's dix/events.c, MIT/X11) a key's down bit, set or
   cleared when XKB keeps its event from the device's input procedure
   (mouse keys, say) */
void
FixKeyState(xEvent *xE, DeviceIntPtr keybd)
{
    int key, bit;
    BYTE *kptr;
    KeyClassPtr keyc = keybd->key;

    key = xE->u.u.detail;
    kptr = &keyc->down[key >> 3];
    bit = 1 << (key & 7);

    if (xE->u.u.type == KeyPress || xE->u.u.type == DeviceKeyPress)
	*kptr |= bit;
    else if (xE->u.u.type == KeyRelease || xE->u.u.type == DeviceKeyRelease)
	*kptr &= ~bit;
    else
	FatalError("Impossible keyboard event");
}
