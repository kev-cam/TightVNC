/*
 * xpra_mod.h - between the Xpra relay's core, which is linked into Xvnc
 * (xpra_core.c, xpra_load.c), and the relay module that Xvnc loads and can
 * replace while it runs (xpra-relay.so: xpra.c, xpra_wire.c).
 *
 * No X header is included: a test module builds with -I hw/vnc alone.
 * Any change to this file, or to what a call or a service means or
 * guarantees, is a change of XPRA_MOD_ABI.  (The header digest changes by
 * itself with this file, so a forgotten bump is refused all the same.)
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

#ifndef XPRA_MOD_H
#define XPRA_MOD_H

#include <stddef.h>
#include <stdint.h>

#define XPRA_MOD_MAGIC   0x58505231u    /* "XPR1": XpraModule.magic */
#define XPRA_CORE_MAGIC  0x58504331u    /* "XPC1": XpraCore.magic */
#define XPRA_MOD_ABI     1
#define XPRA_MOD_ENTRY   "xpraRelayEntry"
#define XPRA_MAX_COMMAND 512            /* bytes of a command line kept */
#define XPRA_CONN_NAME   64             /* bytes of a connection's name */

/* the requests the core's trampolines watch */
enum {
    XPRA_REQ_SET_SELECTION_OWNER,       /* X_SetSelectionOwner */
    XPRA_REQ_CONVERT_SELECTION,         /* X_ConvertSelection */
    XPRA_REQ_SEND_EVENT,                /* X_SendEvent */
    XPRA_REQ_CHANGE_PROPERTY,           /* X_ChangeProperty */
    XPRA_NREQ
};

struct _Client;                         /* ClientRec (dixstruct.h) */
struct _Screen;                         /* ScreenRec (scrnintstr.h) */
struct _Region;                         /* RegionRec (regionstr.h) */

/*
 * An application: an X client connection, by client index.  The core fills
 * an entry when the connection starts running and empties it when the
 * connection ends, and empties them all at a server reset.  The module may
 * fill an empty entry, with an id from newAppId, for a window whose
 * connection it did not see; it sets listed.  Nothing else.
 */
typedef struct {
    int id;                             /* 0: empty.  Never the same twice in a process */
    int pid;                            /* 0: not known */
    int uid;                            /* -1: not known */
    int listed;                         /* has had a window that could be shown */
    char command[XPRA_MAX_COMMAND + 1]; /* its command line, "" if not known */
} XpraApp;

/* what becomes of a connection the old module gives up (XpraConn.kind) */
enum {
    XPRA_CONN_UPGRADE = 1,              /* had its hello, not closing: the core writes
                                           out[outPos..outLen), then the disconnect
                                           packet, then closes */
    XPRA_CONN_DRAIN = 2,                /* closing already: the core writes
                                           out[outPos..outLen), then closes */
    XPRA_CONN_ADOPT = 3                 /* no hello yet: the new module goes on with it */
};

typedef struct {
    int fd;                             /* registered with the core (addFd) */
    int kind;                           /* XPRA_CONN_* */
    char name[XPRA_CONN_NAME];          /* as the log names it */
    unsigned char *in;                  /* received, not yet a whole packet */
    size_t inLen, inCap;
    unsigned char *out;                 /* to be written: out[outPos..outLen) */
    size_t outPos, outLen, outCap;
} XpraConn;                             /* in, out: from malloc, or NULL; whoever
                                           receives the entry frees them */

typedef struct {
    int n;                              /* entries in use */
    int max;                            /* entries there are (MAXSOCKS) */
    XpraConn *conn;                     /* the core's, static */
} XpraHandover;

/* the file a module image was copied from */
typedef struct {
    unsigned long load;                 /* 1 at start-up, one more for every copy made */
    const char *path;                   /* its real path; the core's, valid while
                                           this image is attached */
    char fileId[48];                    /* "st_dev:st_ino", in decimal */
    unsigned long size;                 /* bytes */
    uint32_t crc;                       /* CRC-32 of the bytes */
} XpraImage;

/* what the core gives the module: filled before prepare */
typedef struct XpraCore {
    uint32_t magic;                     /* XPRA_CORE_MAGIC */
    uint32_t abi;                       /* XPRA_MOD_ABI */
    uint32_t size;                      /* sizeof(XpraCore) */
    uint32_t appSize, connSize, imageSize;      /* sizeof each */
    /* for the life of the process */
    const char *serverRelease;          /* the core's XVNCRELEASE */
    const char *serverBuild;            /* the core's XVNCBUILD */
    char instance[17];                  /* 16 hex digits */
    int64_t startTime;                  /* time(NULL) at start-up */
    uint64_t maxBacklog;                /* unsent bytes before a client is dropped */
    int unixListener;                   /* -1: none.  The core's: a module never */
    int tcpListener;                    /*  closes or unregisters them */
    int maxSocks;                       /* MAXSOCKS: addFd refuses an fd at or above it */
    XpraApp *apps;                      /* nApps (MAXCLIENTS) entries, by client index */
    int nApps;
    uint32_t selWin;                    /* the clipboard window's XID, 0: none.  Written
                                           by the module; zeroed by the core at a reset */
    int (*orig[XPRA_NREQ])(struct _Client *client);     /* the dix's handlers */
    /* services (they never call the module back) */
    int (*newAppId)(void);              /* the next application id */
    void (*timerSet)(uint32_t ms);      /* call timer() in ms (>= 1) milliseconds */
    void (*timerCancel)(void);          /* do not call timer() */
    int (*addFd)(int fd);               /* the core takes fd: it watches it in the main
                                           select (0), or closes it (-1, logged) */
    void (*closeFd)(int fd);            /* stop watching an fd from addFd, and close it;
                                           a module never calls close() itself */
} XpraCore;

/* what the module gives the core: the answer of xpraRelayEntry */
typedef struct XpraModule {
    /* frozen for ever: any core reads these four before anything else */
    uint32_t magic;                     /* XPRA_MOD_MAGIC */
    uint32_t abi;                       /* XPRA_MOD_ABI */
    uint32_t size;                      /* sizeof(XpraModule) */
    uint32_t coreSize;                  /* sizeof(XpraCore) */
    /* compared with the core's own (xpra_abi.h, relaydigest.h) */
    uint32_t appSize, connSize, imageSize;
    uint32_t abiPrintLen;               /* XPRA_ABI_COUNT */
    const unsigned long *abiPrint;      /* xpraAbiFill's table */
    const char *headerDigest;           /* XPRA_HEADER_DIGEST */
    const char *release;                /* the module's XVNCRELEASE */
    const char *build;                  /* the module's XVNCBUILD */
    /* calls: made by the core only */
    int (*prepare)(XpraCore *core, const XpraImage *image, char *why, size_t whyLen);
    void (*attach)(XpraHandover *h);
    void (*detach)(XpraHandover *h);
    void (*generation)(void);
    void (*screenInit)(struct _Screen *pScreen);
    void (*checkFds)(void);
    void (*addDamage)(struct _Screen *pScreen, struct _Region *pRegion);
    uint32_t (*timer)(uint32_t now);    /* the next delay, 0: none */
    int (*request[XPRA_NREQ])(struct _Client *client);
} XpraModule;

/* the one symbol a module exports, named XPRA_MOD_ENTRY: it fills the
   module's layout table on its first call and returns its descriptor */
typedef const XpraModule *(*XpraModuleEntry)(void);

#endif /* XPRA_MOD_H */
