/*
 * relay_stub.c - a stand-in for Xvnc's Xpra relay module, for the tests
 * (tests/run-tests): built with -I hw/vnc alone, as
 *
 *     cc -shared -fPIC -I hw/vnc -DMODE=N -o stub-N.so tests/relay_stub.c
 *
 * By default it gives a descriptor that passes every check of the core:
 * the core's own layout table and header digest, copied into the stub's
 * storage (they resolve against Xvnc's exports), release
 * "TightVNC-1.3.11", build "stub", every call set.  MODE spoils one thing
 * (1-14, 19), or makes a module that works but breaks one rule (15-18):
 *
 *   1  exports notTheEntry instead of xpraRelayEntry
 *   2  magic 0
 *   3  abi 999
 *   4  size + 8
 *   5  layout entry 7 + 1
 *   6  abiPrintLen - 1
 *   7  digest "0000"
 *   8  xpraRelayEntry returns NULL
 *   9  checkFds points at libc's abort
 *  10  prepare allocates 1 MB, frees it and fails with "stub: refused"
 *  11  references xpraNoSuchServerFunction, and calls it from xpraRelayEntry
 *  12  abiPrint points at the core's own xpraCoreAbiPrint
 *  13  headerDigest points at the core's own xpraCoreHeaderDigest
 *  14  release points at xpraCoreHeaderDigest (a string of the core's)
 *  15  works; attach makes a socketpair, gives one end to addFd and keeps
 *      the other; detach closes the other end (never registered) and hands
 *      nothing over: a registered fd leaked
 *  16  as 15, but detach also close()s the registered end itself
 *  17  works; attach stores the address of one of its functions in
 *      SwappedProcVector[255] (no request has that major opcode)
 *  18  works; detach runs abort()
 *  19  prepare stores the address of one of its functions in
 *      SwappedProcVector[254], then fails with "stub: refused"
 *
 * In modes 1-14 and 19 every call (prepare too, but in 10 and 19) runs
 * abort(): a core that wrongly accepted the stub dies, and the test fails.
 * In the others, prepare returns 0, request[i] calls the dix's handler and
 * every other call does nothing, unless the list says otherwise.
 *
 * Not built by hw/vnc/Makefile, so the relay's forbidden names do not
 * apply here.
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

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/socket.h>

#include "xpra_mod.h"

#ifndef MODE
#define MODE 0
#endif

#define STUB_EXPORT __attribute__((visibility("default")))

/* what the core exports, as Xvnc defines it */
extern const unsigned long xpraCoreAbiPrint[];
extern const uint32_t xpraCoreAbiPrintLen;
extern const char xpraCoreHeaderDigest[];
extern int (*SwappedProcVector[256])(void *);
#if MODE == 11
extern void xpraNoSuchServerFunction(void);
#endif

/* a working module in these modes; in the others, every call aborts */
#define STUB_WORKS (MODE == 0 || (MODE >= 15 && MODE <= 18))

static unsigned long stubPrint[4096];
static char stubDigest[64];
static XpraModule stubModule;
static int stubFilled;
#if STUB_WORKS
static XpraCore *stubCore;
#endif
#if MODE == 15 || MODE == 16
static int stubPair[2] = { -1, -1 };
#endif

#if STUB_WORKS
static int
stubPrepare(XpraCore *core, const XpraImage *image, char *why, size_t whyLen)
{
    stubCore = core;
    return 0;
}
#elif MODE == 10 || MODE == 19
static int
stubPrepare(XpraCore *core, const XpraImage *image, char *why, size_t whyLen)
{
#if MODE == 10
    /* memory used, and given back, by a prepare that then fails */
    char *p = (char *)malloc(1024 * 1024);

    if (p) {
	memset(p, 1, 1024 * 1024);
	free(p);
    }
#else
    /* a pointer into this image left behind by a prepare that fails */
    SwappedProcVector[254] = (int (*)(void *))stubPrepare;
#endif
    snprintf(why, whyLen, "stub: refused");
    return -1;
}
#else
static int
stubPrepare(XpraCore *core, const XpraImage *image, char *why, size_t whyLen)
{
    abort();
}
#endif

#if STUB_WORKS
static void
stubAttach(XpraHandover *h)
{
#if MODE == 15 || MODE == 16
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, stubPair) == 0)
	stubCore->addFd(stubPair[0]);
#elif MODE == 17
    SwappedProcVector[255] = (int (*)(void *))stubAttach;
#endif
}

static void
stubDetach(XpraHandover *h)
{
#if MODE == 15 || MODE == 16
    if (stubPair[1] >= 0)
	close(stubPair[1]);
#if MODE == 16
    if (stubPair[0] >= 0)
	close(stubPair[0]);		/* not through closeFd */
#endif
#elif MODE == 18
    abort();
#endif
}

static void
stubNothing(void)
{
}

static void
stubScreenInit(struct _Screen *pScreen)
{
}

static void
stubAddDamage(struct _Screen *pScreen, struct _Region *pRegion)
{
}

static uint32_t
stubTimer(uint32_t now)
{
    return 0;
}

static int
stubRequest0(struct _Client *client)
{
    return stubCore->orig[0](client);
}

static int
stubRequest1(struct _Client *client)
{
    return stubCore->orig[1](client);
}

static int
stubRequest2(struct _Client *client)
{
    return stubCore->orig[2](client);
}

static int
stubRequest3(struct _Client *client)
{
    return stubCore->orig[3](client);
}
#else
static void
stubAttach(XpraHandover *h)
{
    abort();
}

static void
stubDetach(XpraHandover *h)
{
    abort();
}

static void
stubNothing(void)
{
    abort();
}

static void
stubScreenInit(struct _Screen *pScreen)
{
    abort();
}

static void
stubAddDamage(struct _Screen *pScreen, struct _Region *pRegion)
{
    abort();
}

static uint32_t
stubTimer(uint32_t now)
{
    abort();
}

static int
stubRequest0(struct _Client *client)
{
    abort();
}

#define stubRequest1 stubRequest0
#define stubRequest2 stubRequest0
#define stubRequest3 stubRequest0
#endif

static void
stubFill(void)
{
    uint32_t i, n = xpraCoreAbiPrintLen;

    if (n > sizeof(stubPrint) / sizeof(stubPrint[0]))
	n = sizeof(stubPrint) / sizeof(stubPrint[0]);
    for (i = 0; i < n; i++)
	stubPrint[i] = xpraCoreAbiPrint[i];
    strncpy(stubDigest, xpraCoreHeaderDigest, sizeof(stubDigest) - 1);

    stubModule.magic = XPRA_MOD_MAGIC;
    stubModule.abi = XPRA_MOD_ABI;
    stubModule.size = sizeof(XpraModule);
    stubModule.coreSize = sizeof(XpraCore);
    stubModule.appSize = sizeof(XpraApp);
    stubModule.connSize = sizeof(XpraConn);
    stubModule.imageSize = sizeof(XpraImage);
    stubModule.abiPrintLen = n;
    stubModule.abiPrint = stubPrint;
    stubModule.headerDigest = stubDigest;
    stubModule.release = "TightVNC-1.3.11";
    stubModule.build = "stub";
    stubModule.prepare = stubPrepare;
    stubModule.attach = stubAttach;
    stubModule.detach = stubDetach;
    stubModule.generation = stubNothing;
    stubModule.screenInit = stubScreenInit;
    stubModule.checkFds = stubNothing;
    stubModule.addDamage = stubAddDamage;
    stubModule.timer = stubTimer;
    stubModule.request[0] = stubRequest0;
    stubModule.request[1] = stubRequest1;
    stubModule.request[2] = stubRequest2;
    stubModule.request[3] = stubRequest3;

#if MODE == 2
    stubModule.magic = 0;
#elif MODE == 3
    stubModule.abi = 999;
#elif MODE == 4
    stubModule.size += 8;
#elif MODE == 5
    stubPrint[7] += 1;
#elif MODE == 6
    stubModule.abiPrintLen -= 1;
#elif MODE == 7
    strcpy(stubDigest, "0000");
#elif MODE == 9
    stubModule.checkFds = (void (*)(void))abort;
#elif MODE == 12
    stubModule.abiPrint = xpraCoreAbiPrint;
#elif MODE == 13
    stubModule.headerDigest = xpraCoreHeaderDigest;
#elif MODE == 14
    stubModule.release = xpraCoreHeaderDigest;
#endif
}

#if MODE == 1
STUB_EXPORT const XpraModule *notTheEntry(void);
STUB_EXPORT const XpraModule *
notTheEntry(void)
#else
STUB_EXPORT const XpraModule *xpraRelayEntry(void);
STUB_EXPORT const XpraModule *
xpraRelayEntry(void)
#endif
{
#if MODE == 11
    xpraNoSuchServerFunction();
#endif
    if (!stubFilled) {
	stubFill();
	stubFilled = 1;
    }
#if MODE == 8
    return NULL;
#else
    return &stubModule;
#endif
}
