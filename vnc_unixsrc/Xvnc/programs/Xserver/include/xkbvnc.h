/*
 * xkbvnc.h: what xorg-server 1.4.2's xkb/ wants of the server that this
 * one (XFree86 3.3) has under other names, or not at all.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 D. Kevin Cameron
 */
#ifndef XKBVNC_H
#define XKBVNC_H
#include <X11/Xfuncproto.h>

/* the log of the newer server: here, the server's error output */
#ifndef LogMessage
typedef enum {
    X_PROBED, X_CONFIG, X_DEFAULT, X_CMDLINE, X_NOTICE, X_ERROR, X_WARNING,
    X_INFO, X_NONE, X_NOT_IMPLEMENTED, X_UNKNOWN = -1
} MessageType;
#define LogMessage(type, ...) ErrorF(__VA_ARGS__)
#define LogMessageVerb(type, verb, ...) ErrorF(__VA_ARGS__)
#endif

/* the newer server's debugging output: none */
#define DebugF(...) ((void)0)

/* (xkb/xkbvnc.c) */
extern char *Xprintf(const char *format, ...);
extern char *xstrdup(const char *s);
#endif
