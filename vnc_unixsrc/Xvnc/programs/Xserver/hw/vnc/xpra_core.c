/*
 * xpra_core.c - the part of the Xpra relay that is linked into Xvnc: what
 * the relay module (xpra-relay.so, xpra.c) needs of the server, and what
 * must outlive it.  See xpra_mod.h.
 *
 * The core owns every registration with the rest of the server: the
 * command line, the listening sockets, the dix's ClientStateCallback and
 * the application table it fills, the timer, the four request handlers the
 * relay watches (trampolines, which call into the module), and every fd
 * the module asks the main select to watch.  The module only calls the
 * services of xpra_mod.h and server functions that keep no pointer into it.
 * Init.c and draw.c reach the module through the forwarders here (the
 * names of xpra.h).
 *
 * The module is loaded at start-up, from a private copy of its file
 * (xpra_load.c), and only after the checks of its descriptor: its interface
 * number, the sizes of the structures it shares with the core, the layout
 * of every server structure it reads (xpra_abi.h), computed by each side
 * from the headers it was built with, and the digest of those headers
 * (relaydigest.h).  A module that fails any of them is refused, and the
 * server does not start.
 *
 * SIGUSR2 (tightvncserver -reload) loads the file again and replaces the
 * module, without restarting the server.  The signal is blocked for good
 * and read from a signalfd, so it interrupts no select; the reload runs in
 * the core's block handler, between two rounds of the dispatcher, where
 * nothing of the module is on the stack.  Everything that can fail comes
 * first, with the module attached left alone: a refused file changes
 * nothing.  Then the commit, which cannot fail: the old module lets go of
 * everything and hands its connections over; the core writes out what was
 * queued for each, tells the client attached "server upgrade" (it
 * reconnects) and closes them; a connection still before its hello goes
 * on with the new module; and the old image is unloaded, unless a pointer
 * into it was left where the server would follow it.
 *
 * At exit the core never calls the module: it closes the fds it holds,
 * which the module registered, itself.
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <pwd.h>
#include <signal.h>
#include <dlfcn.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define XPRA_ABI_WANT_NAMES		/* the names, for the log */
#include "xpra_abi.h"			/* and the server headers */
#include "extnsionst.h"			/* EventSwapVector */
#include "opaque.h"			/* dispatchException */
#include "xpra_mod.h"
#include "xpra_load.h"
#include "xpra.h"
#include "buildid.h"	/* XVNCRELEASE, XVNCBUILD: written by the Makefile */
#include "relaydigest.h"	/* XPRA_HEADER_DIGEST: written by the Makefile */

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* set while a client has grabbed the server (os/connection.c) */
extern int GrabInProgress;

/* who is at the other end of a unix socket: struct ucred, by another name */
#if defined(__linux__) && defined(SO_PEERCRED)
typedef struct {
    pid_t pid;
    uid_t uid;
    gid_t gid;
} XpraPeerCred;
#endif

#define CORE_MAX_BACKLOG	(192 * 1024 * 1024)	/* unsent output */
#define CORE_REFUSED_MS		10000	/* between two lines of refusals */
#define CORE_DRAIN_MS		5000	/* then a connection let go of is closed */
#define CORE_DRAIN_WRITE	(4 * 1024 * 1024)	/* to one, in one pass */
#define CORE_DRAIN_READ		(256 * 1024)	/* from one, in one pass */
#define CORE_DRAIN_PASS_MS	20	/* between two passes */
#define CORE_DEFERRED_MS	100	/* between two looks at a reload put off */
#define CORE_MAX_RANGES		16	/* PT_LOAD ranges of an image looked at */

/* coreState */
#define CORE_NONE		0	/* no relay: before the first, or no -xpra */
#define CORE_ATTACHED		1
#define CORE_RELOADING		2	/* between the old relay and the new */


/****************************************************************************/
/* what the core keeps */

Bool xpraEnabled = FALSE;

static Bool xpraUnixWanted = FALSE;	/* -xpra or -xprasocket */
static char *xpraSocketArg = NULL;
static int xpraPort = 0;
static char *coreModuleArg = NULL;	/* -xpramodule */

static char coreSocketPath[sizeof(((struct sockaddr_un *)0)->sun_path)];
static int coreUnixSock = -1;
static int coreTcpSock = -1;

/* what the module is given: filled at start-up, before it is loaded */
static XpraCore core;
static XpraApp coreApps[MAXCLIENTS];	/* by client index */
static int coreNextAppId = 1;		/* for the life of the process */

/*
 * The layout of the server's structures and the digest of their headers,
 * as this server was built: what a module must match.  Not static, so that
 * the tests' stub module can copy them, or be refused for pointing at them;
 * the real relay may not use them (hw/vnc/Makefile).
 */
unsigned long xpraCoreAbiPrint[XPRA_ABI_COUNT];
uint32_t xpraCoreAbiPrintLen = XPRA_ABI_COUNT;
const char xpraCoreHeaderDigest[] = XPRA_HEADER_DIGEST;

/* the executable and the module's file: found once, at start-up */
static XlExe coreExe;
static char coreModulePath[XL_PATH];
static Bool coreNoMemfd = FALSE;	/* TIGHTVNC_TEST_XPRA_NO_MEMFD */

/* an image of the module, loaded from a copy of its file */
typedef struct _CoreImage {
    struct _CoreImage *next;		/* on the kept list */
    void *handle;			/* from dlopen; NULL: not loaded */
    const void *base;			/* where it is mapped */
    const XpraModule *mod;		/* its descriptor, once checked */
    unsigned long load;			/* 1 at start-up, one more for every copy */
    XlFile file;			/* real path, device, inode, size */
    XlCopy copy;			/* the copy's fd and name, the CRC */
    XpraImage img;			/* what prepare is told */
    char release[64], build[64];	/* the module's, copied */
} CoreImage;

static CoreImage *coreCur = NULL;	/* the image attached */
static const XpraModule *coreMod = NULL;	/* ...and its descriptor */
static CoreImage *coreKept = NULL;	/* images that could not be unloaded */
static unsigned long coreLoads = 0;
static int coreState = CORE_NONE;
static int coreDepth = 0;		/* calls into the module in progress */

/* the module's timer */
static OsTimerPtr coreTimer = NULL;
static Bool coreTimerArmed = FALSE;
static Bool coreTimerNoMemory = FALSE;	/* said once */

/* every fd the module has given the core, by number */
typedef struct {
    unsigned long owner;		/* the load number of the image; 0: none */
    dev_t dev;
    ino_t ino;
} CoreFd;

static CoreFd coreReg[MAXSOCKS];
static Bool coreRefusedSaid = FALSE;
static CARD32 coreRefusedAt;
static int coreRefusedSince = 0;

/* the connections a module hands over: static, so a reload allocates nothing */
static XpraConn coreConns[MAXSOCKS];
static XpraHandover coreHandover = { 0, MAXSOCKS, coreConns };

/* SIGUSR2: blocked for good, and read from a signalfd */
static volatile sig_atomic_t coreSigCaught = 0;	/* by the backup handler */
static int coreSigFd = -1;
static Bool coreReloadWanted = FALSE;
static Bool coreDeferLogged = FALSE;	/* "reload deferred", said once */
static Bool coreNeedHandlers = FALSE;	/* the block and wakeup handlers */

/*
 * A connection let go of at a reload: what was queued for it is written
 * out (then, for the client attached, the disconnect packet), its end is
 * shut down, and it is closed at the end of file from the client, or at
 * the deadline.  Static, as the handover is; the table outlives a reset.
 */
typedef struct {
    Bool used;
    int fd;
    char name[XPRA_CONN_NAME];
    unsigned char *buf;			/* from malloc: buf[pos..len) to be written */
    size_t pos, len;
    size_t fpos;			/* of coreUpgradeFrame; all of it: none */
    Bool shut;				/* everything written, our end shut down */
    CARD32 start, deadline;
} CoreDrain;

static CoreDrain coreDrain[MAXSOCKS];
static int coreDrainCount = 0;
static CARD32 coreDrainMs = CORE_DRAIN_MS;	/* TIGHTVNC_TEST_XPRA_DRAIN_MS */
static unsigned char coreJunk[65536];	/* what a drained client sends */

/*
 * ["disconnect", "server upgrade"], as xpraDisconnect sends it, and as a
 * stock server does for "xpra upgrade": a header ('P', rencodeplus and
 * flush, level 0, chunk 0, 27 bytes), then a list of two strings.  Stock
 * clients compare the reason exactly; with it they connect again.
 */
static const unsigned char coreUpgradeFrame[35] = {
    'P', 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1b,
    0xc2, 0x8a, 'd', 'i', 's', 'c', 'o', 'n', 'n', 'e', 'c', 't',
    0x8e, 's', 'e', 'r', 'v', 'e', 'r', ' ', 'u', 'p', 'g', 'r', 'a', 'd', 'e'
};

/* TIGHTVNC_TEST_XPRA_HEAP: the heap in use, said after each reload */
static Bool coreHeapKnob = FALSE;
static Bool coreHeapDue = FALSE;	/* once the drain is over */

static void coreUnload(CoreImage *im);


/****************************************************************************/
/* command line */

int
xpraProcessArgument(int argc, char *argv[], int i)
{
    if (strcmp(argv[i], "-xpra") == 0) {
	xpraUnixWanted = TRUE;
	xpraEnabled = TRUE;
	return 1;
    }
    if (strcmp(argv[i], "-xprasocket") == 0) {	/* -xprasocket path */
	if (i + 1 >= argc)
	    UseMsg();
	xpraSocketArg = argv[i + 1];
	xpraUnixWanted = TRUE;
	xpraEnabled = TRUE;
	return 2;
    }
    if (strcmp(argv[i], "-xpraport") == 0) {	/* -xpraport port */
	if (i + 1 >= argc)
	    UseMsg();
	xpraPort = atoi(argv[i + 1]);
	if (xpraPort < 1 || xpraPort > 65535)
	    UseMsg();
	xpraEnabled = TRUE;
	return 2;
    }
    if (strcmp(argv[i], "-xpramodule") == 0) {	/* -xpramodule path */
	if (i + 1 >= argc)
	    UseMsg();
	/* the relay to load: by itself it turns nothing on */
	coreModuleArg = argv[i + 1];
	return 2;
    }
    return 0;
}

void
xpraUseMsg(void)
{
    ErrorF("-xpra                  let Xpra clients show the desktop's windows as\n"
	   "                       well, each as a window of its own on their\n"
	   "                       screen, with the clipboard shared; VNC viewers\n"
	   "                       work as before.  One Xpra client at a time: a\n"
	   "                       new one takes over.  On the unix socket\n"
	   "                       ~/.xpra/host-display, where \"xpra attach\n"
	   "                       :display\" (and xpra-view) look.  A client\n"
	   "                       may choose the applications it is shown\n"
	   "                       (xpra-view --app, --choose)\n");
    ErrorF("-xprasocket path       the same, on this unix socket\n");
    ErrorF("-xpraport port         the same, on this TCP port of the "
	   "loopback\n"
	   "                       interface (no authentication: tunnel it;\n"
	   "                       any local user can connect)\n");
    ErrorF("-xpramodule path       the Xpra relay to load, and to load again on\n"
	   "                       SIGUSR2 (tightvncserver -reload); by default\n"
	   "                       ../lib/tightvnc/xpra-relay.so beside the\n"
	   "                       executable, or hw/vnc/xpra-relay.so in the tree\n");
}


/****************************************************************************/
/* the applications: X client connections, by client index */

static unsigned long
coreHash(unsigned long h, const void *data, size_t n)
{
    const unsigned char *p = (const unsigned char *)data;

    while (n--)
	h = (h ^ *p++) * 16777619UL;
    return h;
}

/*
 * Where to cut text of len bytes to at most max: not inside a character
 * of UTF-8 (a character is four bytes at most, so text that is not UTF-8
 * loses three bytes more at worst).
 */
static size_t
coreUtf8Cut(const unsigned char *s, size_t len, size_t max)
{
    int k;

    if (len <= max)
	return len;
    for (k = 0; k < 3 && max > 0 && (s[max] & 0xc0) == 0x80; k++)
	max--;
    return max;
}

/*
 * A process's command line: its arguments with a space between, at most
 * XPRA_MAX_COMMAND bytes, cut where a character ends; "" if it cannot be
 * read.
 */
static void
coreReadCommand(int pid, char *command)
{
    char path[64], buf[XPRA_MAX_COMMAND + 2];
    size_t got = 0, i;
    int fd;

    command[0] = '\0';
    sprintf(path, "/proc/%d/cmdline", pid);
    fd = open(path, O_RDONLY);
    if (fd < 0)
	return;
    /* a byte more than is kept: then it is known whether there is more */
    while (got < sizeof(buf) - 1) {
	ssize_t n = read(fd, buf + got, sizeof(buf) - 1 - got);

	if (n < 0 && errno == EINTR)
	    continue;
	if (n <= 0)
	    break;
	got += (size_t)n;
    }
    close(fd);
    while (got > 0 && buf[got - 1] == '\0')
	got--;
    got = coreUtf8Cut((unsigned char *)buf, got, XPRA_MAX_COMMAND);
    for (i = 0; i < got; i++) {
	if (buf[i] == '\0')
	    buf[i] = ' ';
    }
    memcpy(command, buf, got);
    command[got] = '\0';
}

/*
 * A connection has been set up: a new application.  Who it is, is asked
 * of the socket now (later the connection may have gone), the command
 * line read now (while the process is certainly there).  For a TCP
 * connection Linux gives no pid.
 */
static void
coreAppConnected(ClientPtr client)
{
    XpraApp *app = &coreApps[client->index];
    OsCommPtr oc = (OsCommPtr)client->osPrivate;

    memset(app, 0, sizeof(*app));
    app->id = coreNextAppId++;
    app->uid = -1;
#if defined(__linux__) && defined(SO_PEERCRED)
    if (oc && oc->fd >= 0) {
	XpraPeerCred cred;
	socklen_t len = sizeof(cred);

	if (getsockopt(oc->fd, SOL_SOCKET, SO_PEERCRED, (char *)&cred,
		       &len) == 0 && len >= sizeof(cred) && cred.pid > 0) {
	    app->pid = (int)cred.pid;
	    app->uid = (int)cred.uid;
	}
    }
#endif
    if (app->pid > 0)
	coreReadCommand(app->pid, app->command);
}

/*
 * The dix's ClientStateCallback.  Only when the connection is running is
 * its socket (osPrivate) there to be asked; otherwise the application is
 * only forgotten - nothing else, for this is also called from inside the
 * handling of an Xpra packet (close-window: CloseDownClient).
 */
static void
coreClientState(CallbackListPtr *list, pointer data, pointer arg)
{
    ClientPtr client = ((NewClientInfoRec *)arg)->client;

    if (!client || client->index <= 0 || client->index >= MAXCLIENTS)
	return;
    switch (client->clientState) {
    case ClientStateRunning:
	coreAppConnected(client);
	break;
    case ClientStateInitial:
    case ClientStateRetained:
    case ClientStateGone:
	memset(&coreApps[client->index], 0, sizeof(XpraApp));
	break;
    default:
	break;
    }
}

/*
 * Who this process is, for a client that comes back: application ids
 * mean the same only to the same process.  Random, made once.
 */
static void
coreMakeInstance(void)
{
    unsigned char r[8];
    int fd = open("/dev/urandom", O_RDONLY), i;
    ssize_t got = fd >= 0 ? read(fd, r, sizeof(r)) : -1;

    if (fd >= 0)
	close(fd);
    if (got != (ssize_t)sizeof(r)) {
	struct timeval tv;
	unsigned long h;

	gettimeofday(&tv, NULL);
	h = coreHash(2166136261UL, &tv, sizeof(tv));
	h = coreHash(h, &core.startTime, sizeof(core.startTime));
	for (i = 0; i < (int)sizeof(r); i++) {
	    h = coreHash(h, &i, sizeof(i)) ^ (unsigned long)getpid();
	    r[i] = (unsigned char)(h >> 13);
	}
    }
    for (i = 0; i < (int)sizeof(r); i++)
	sprintf(core.instance + 2 * i, "%02x", r[i]);
}


/****************************************************************************/
/* the services: what the module may ask of the core */

static int
coreNewAppId(void)
{
    return coreNextAppId++;
}

static CARD32
coreTimerCb(OsTimerPtr timer, CARD32 now, pointer arg)
{
    CARD32 next = 0;

    /* DoTimer has unlinked the timer */
    coreTimerArmed = FALSE;
    if (coreState == CORE_ATTACHED) {
	coreDepth++;
	next = (*coreMod->timer)((uint32_t)now);
	coreDepth--;
    }
    if (coreTimerArmed)			/* set again from in there */
	return 0;
    coreTimerArmed = next != 0;
    return next;
}

static void
coreTimerCancel(void)
{
    /* only unlinks it: the timer is kept, and used again */
    TimerCancel(coreTimer);
    coreTimerArmed = FALSE;
}

static void
coreTimerSet(uint32_t ms)
{
    OsTimerPtr t;

    if (ms == 0) {
	coreTimerCancel();
	return;
    }
    /*
     * Armed before TimerSet, which calls the callback itself for a time
     * already past (a clock that wraps): what the callback decides stands.
     */
    coreTimerArmed = TRUE;
    t = TimerSet(coreTimer, 0, (CARD32)ms, coreTimerCb, NULL);
    if (!t) {
	coreTimerArmed = FALSE;
	if (!coreTimerNoMemory)
	    rfbLog("xpra: no timer: out of memory\n");
	coreTimerNoMemory = TRUE;
	return;
    }
    coreTimer = t;
}

/* a refused connection: said at most once in CORE_REFUSED_MS, with a count */
static void
coreRefused(int fd)
{
    CARD32 now = GetTimeInMillis();

    if (coreRefusedSaid && (int)(now - coreRefusedAt) < CORE_REFUSED_MS) {
	coreRefusedSince++;
	return;
    }
    if (coreRefusedSince > 0)
	rfbLog("xpra: refused an Xpra connection: fd %d is not below MAXSOCKS "
	       "(%d); %d more since the last such line\n", fd, MAXSOCKS,
	       coreRefusedSince);
    else
	rfbLog("xpra: refused an Xpra connection: fd %d is not below MAXSOCKS "
	       "(%d)\n", fd, MAXSOCKS);
    coreRefusedSaid = TRUE;
    coreRefusedAt = now;
    coreRefusedSince = 0;
}

/*
 * The core takes the fd: the main select watches it, or (refused) it is
 * closed.  X clients may hold every fd below MAXSOCKS, and the main select
 * watches no other, so a connection can come with one it would never see.
 */
static int
coreAddFd(int fd)
{
    struct stat st;

    if (fd < 0 || fd >= MAXSOCKS) {
	if (fd >= 0)
	    close(fd);
	coreRefused(fd);
	return -1;
    }
    if (fstat(fd, &st) < 0) {
	rfbLog("xpra: refused an Xpra connection: fd %d: %s\n", fd,
	       strerror(errno));
	close(fd);
	return -1;
    }
    if (coreReg[fd].owner)
	rfbLog("xpra: fd %d registered twice\n", fd);
    coreReg[fd].owner = coreCur ? coreCur->load : 0;
    coreReg[fd].dev = st.st_dev;
    coreReg[fd].ino = st.st_ino;
    AddEnabledDevice(fd);
    return 0;
}

/* the only way a module closes an fd it gave the core */
static void
coreCloseFd(int fd)
{
    if (fd < 0 || fd >= MAXSOCKS || !coreCur || !coreReg[fd].owner ||
	coreReg[fd].owner != coreCur->load) {
	rfbLog("xpra: the relay asked to close fd %d, which is not its own\n",
	       fd);
	return;
    }
    RemoveEnabledDevice(fd);
    close(fd);
    memset(&coreReg[fd], 0, sizeof(coreReg[fd]));
}


/****************************************************************************/
/*
 * The four requests the relay watches: the dix's handlers are kept, and
 * ProcVector points at these, which call the module.  Installed once, and
 * never undone: ProcVector's entries are not reset at a server reset.
 */

static int
coreRequest(int req, ClientPtr client)
{
    int rc;

    if (coreState != CORE_ATTACHED)
	return (*core.orig[req])(client);
    coreDepth++;
    rc = (*coreMod->request[req])(client);
    coreDepth--;
    return rc;
}

static int
coreSetSelectionOwner(ClientPtr c)
{
    return coreRequest(XPRA_REQ_SET_SELECTION_OWNER, c);
}

static int
coreConvertSelection(ClientPtr c)
{
    return coreRequest(XPRA_REQ_CONVERT_SELECTION, c);
}

static int
coreSendEvent(ClientPtr c)
{
    return coreRequest(XPRA_REQ_SEND_EVENT, c);
}

static int
coreChangeProperty(ClientPtr c)
{
    return coreRequest(XPRA_REQ_CHANGE_PROPERTY, c);
}

static void
coreInstallTrampolines(void)
{
    core.orig[XPRA_REQ_SET_SELECTION_OWNER] = ProcVector[X_SetSelectionOwner];
    ProcVector[X_SetSelectionOwner] = coreSetSelectionOwner;
    core.orig[XPRA_REQ_CONVERT_SELECTION] = ProcVector[X_ConvertSelection];
    ProcVector[X_ConvertSelection] = coreConvertSelection;
    core.orig[XPRA_REQ_SEND_EVENT] = ProcVector[X_SendEvent];
    ProcVector[X_SendEvent] = coreSendEvent;
    core.orig[XPRA_REQ_CHANGE_PROPERTY] = ProcVector[X_ChangeProperty];
    ProcVector[X_ChangeProperty] = coreChangeProperty;
}


/****************************************************************************/
/* the forwarders: init.c and draw.c call these, and they the module */

/* called once the screen exists, see rfbScreenInit */
void
xpraScreenInit(ScreenPtr pScreen)
{
    if (coreState != CORE_ATTACHED)
	return;
    coreDepth++;
    (*coreMod->screenInit)(pScreen);
    coreDepth--;
}

static void coreBlock(pointer data, OSTimePtr pTimeout, pointer pReadmask);
static void coreWakeup(pointer data, int result, pointer pReadmask);

/* called from ProcessInputEvents */
void
xpraCheckFds(void)
{
    /* with or without -xpra: a SIGUSR2 is noticed through these */
    if (coreNeedHandlers &&
	RegisterBlockAndWakeupHandlers(coreBlock, coreWakeup, NULL))
	coreNeedHandlers = FALSE;
    if (coreState != CORE_ATTACHED)
	return;
    coreDepth++;
    (*coreMod->checkFds)();
    coreDepth--;
}

/* on every drawing operation: nothing else is done here */
void
xpraAddDamage(ScreenPtr pScreen, RegionPtr pRegion)
{
    if (coreState != CORE_ATTACHED)
	return;
    coreDepth++;
    (*coreMod->addDamage)(pScreen, pRegion);
    coreDepth--;
}


/****************************************************************************/
/* the listening sockets: the core's, for the life of the process */

static void
coreListen(int sock, const char *what)
{
    if (fcntl(sock, F_SETFL, O_NONBLOCK) < 0 || listen(sock, 8) < 0) {
	rfbLogPerror("xpra: listen");
	FatalError("Xvnc: cannot set up the Xpra socket\n");
    }
    AddEnabledDevice(sock);
    rfbLog("Listening for Xpra connections on %s\n", what);
}

/*
 * The socket "xpra attach :display" looks for: ~/.xpra/host-display.
 * When there cannot be one, the log says why.
 */
static Bool
coreDefaultSocketPath(char *path, size_t size)
{
    const char *home = getenv("HOME");
    char host[256], dir[512];
    struct passwd *pw;

    if (!home || !home[0]) {
	pw = getpwuid(getuid());
	home = pw ? pw->pw_dir : NULL;
    }
    host[0] = '\0';
    gethostname(host, sizeof(host) - 1);
    host[sizeof(host) - 1] = '\0';
    if (!home || !host[0]) {
	rfbLog("xpra: no %s to name a socket in ~/.xpra by\n",
	       home ? "host name" : "home directory");
	return FALSE;
    }
    /* a unix socket's path has to fit in sockaddr_un: 107 bytes on Linux */
    if (strlen(home) + strlen("/.xpra/") + strlen(host) + 1 +
	strlen(display) + 1 > size || strlen(home) + 8 > sizeof(dir)) {
	rfbLog("xpra: %s/.xpra/%s-%s is longer than a socket's path may be "
	       "(%d bytes)\n", home, host, display, (int)size - 1);
	return FALSE;
    }
    sprintf(dir, "%s/.xpra", home);
    if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
	rfbLog("xpra: cannot make %s: %s\n", dir, strerror(errno));
	return FALSE;
    }
    snprintf(path, size, "%s/%s-%s", dir, host, display);
    return TRUE;
}

static void
coreInitSockets(void)
{
    if (xpraUnixWanted) {
	struct sockaddr_un addr;
	mode_t mask;
	int probe;

	if (xpraSocketArg) {
	    if (strlen(xpraSocketArg) >= sizeof(coreSocketPath)) {
		rfbLog("xpra: socket path too long\n");
		FatalError("Xvnc: cannot set up the Xpra socket\n");
	    }
	    strcpy(coreSocketPath, xpraSocketArg);
	} else if (!coreDefaultSocketPath(coreSocketPath,
					  sizeof(coreSocketPath))) {
	    rfbLog("xpra: give the socket a place with -xprasocket\n");
	    FatalError("Xvnc: cannot set up the Xpra socket\n");
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strcpy(addr.sun_path, coreSocketPath);

	/* a socket nobody answers is left over from a dead server */
	probe = socket(AF_UNIX, SOCK_STREAM, 0);
	if (probe >= 0) {
	    if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
		rfbLog("xpra: %s is in use by another server\n",
		       coreSocketPath);
		FatalError("Xvnc: cannot set up the Xpra socket\n");
	    }
	    close(probe);
	}
	unlink(coreSocketPath);

	coreUnixSock = socket(AF_UNIX, SOCK_STREAM, 0);
	mask = umask(0077);		/* ours alone */
	if (coreUnixSock < 0 || coreUnixSock >= FD_SETSIZE ||
	    bind(coreUnixSock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
	    rfbLogPerror("xpra: unix socket");
	    coreSocketPath[0] = '\0';
	    FatalError("Xvnc: cannot set up the Xpra socket\n");
	}
	umask(mask);
	coreListen(coreUnixSock, coreSocketPath);
    }

    if (xpraPort) {
	struct sockaddr_in addr;
	const int one = 1;
	char what[64];

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((unsigned short)xpraPort);
	/* nobody is asked for a password: this machine only */
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	coreTcpSock = socket(AF_INET, SOCK_STREAM, 0);
	if (coreTcpSock >= 0)
	    setsockopt(coreTcpSock, SOL_SOCKET, SO_REUSEADDR, (char *)&one,
		       sizeof(one));
	if (coreTcpSock < 0 || coreTcpSock >= FD_SETSIZE ||
	    bind(coreTcpSock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
	    rfbLogPerror("xpra: TCP port");
	    FatalError("Xvnc: cannot set up the Xpra socket\n");
	}
	sprintf(what, "TCP port %d (loopback only)", xpraPort);
	coreListen(coreTcpSock, what);
    }
}


/****************************************************************************/
/* the module: loading it, and its checks */

/* the calls of a descriptor, in the order of xpra_mod.h, for check 10 */
static const char *const coreCallNames[] = {
    "prepare", "attach", "detach", "generation", "screenInit", "checkFds",
    "addDamage", "timer", "request[0]", "request[1]", "request[2]",
    "request[3]"
};
#define CORE_NCALLS	((int)(sizeof(coreCallNames) / sizeof(coreCallNames[0])))

/* the length of a string, if it ends within max bytes; else max */
static size_t
coreStrLen(const char *s, size_t max)
{
    size_t n = 0;

    while (n < max && s[n])
	n++;
    return n;
}

/*
 * The checks of a module's descriptor after the first two, in order: TRUE
 * if it may be prepared, else FALSE and why not.  "Inside the image" is
 * what keeps a module from presenting the core's own table, digest or
 * strings.
 */
static Bool
coreCheck(CoreImage *im, const XpraModule *m, char *why, size_t n)
{
    const char *name = im->copy.name;
    const void *calls[CORE_NCALLS];
    CoreImage *k;
    int i;

    /* 3, 4: what it is */
    if (m->magic != XPRA_MOD_MAGIC) {
	snprintf(why, n, "not an Xpra relay (magic 0x%08x)", (unsigned)m->magic);
	return FALSE;
    }
    if (m->abi != XPRA_MOD_ABI) {
	snprintf(why, n, "relay interface %u, this server has %u: restart the "
		 "server to use this relay", (unsigned)m->abi, XPRA_MOD_ABI);
	return FALSE;
    }
    /* 5: the structures shared with the core */
    if (m->size != sizeof(XpraModule) || m->coreSize != sizeof(XpraCore) ||
	m->appSize != sizeof(XpraApp) || m->connSize != sizeof(XpraConn) ||
	m->imageSize != sizeof(XpraImage)) {
	snprintf(why, n, "relay structure sizes differ (module %u/%u/%u/%u/%u, "
		 "server %u/%u/%u/%u/%u): restart the server",
		 (unsigned)m->size, (unsigned)m->coreSize, (unsigned)m->appSize,
		 (unsigned)m->connSize, (unsigned)m->imageSize,
		 (unsigned)sizeof(XpraModule), (unsigned)sizeof(XpraCore),
		 (unsigned)sizeof(XpraApp), (unsigned)sizeof(XpraConn),
		 (unsigned)sizeof(XpraImage));
	return FALSE;
    }
    /* 6, 7: the layout of the server's structures, as the module sees them */
    if (!xlInImage(im->base, name, m->abiPrint)) {
	snprintf(why, n, "the relay's layout table is not its own");
	return FALSE;
    }
    if (m->abiPrintLen != XPRA_ABI_COUNT) {
	snprintf(why, n, "layout table of %u entries, this server has %u: "
		 "restart the server", (unsigned)m->abiPrintLen,
		 (unsigned)XPRA_ABI_COUNT);
	return FALSE;
    }
    for (i = 0; i < XPRA_ABI_COUNT; i++) {
	if (m->abiPrint[i] != xpraCoreAbiPrint[i]) {
	    snprintf(why, n, "layout differs at %s: server %lu, relay %lu: "
		     "restart the server", xpraAbiNames[i], xpraCoreAbiPrint[i],
		     m->abiPrint[i]);
	    return FALSE;
	}
    }
    /* 8: the headers and definitions it was built with */
    if (!xlInImage(im->base, name, m->headerDigest)) {
	snprintf(why, n, "the relay's header digest is not its own");
	return FALSE;
    }
    if (coreStrLen(m->headerDigest, 64) >= 64 ||
	strcmp(m->headerDigest, XPRA_HEADER_DIGEST) != 0) {
	snprintf(why, n, "header digest %.63s, this server has %s: the relay "
		 "was built against other server headers or DEFS; restart the "
		 "server", m->headerDigest, XPRA_HEADER_DIGEST);
	return FALSE;
    }
    /* 9: its build, which the log and the hello give */
    if (!xlInImage(im->base, name, m->release) ||
	!xlInImage(im->base, name, m->build) ||
	coreStrLen(m->release, 64) < 1 || coreStrLen(m->release, 64) > 63 ||
	coreStrLen(m->build, 64) < 1 || coreStrLen(m->build, 64) > 63) {
	snprintf(why, n, "the relay does not say its build from its own memory");
	return FALSE;
    }
    /* 10: the calls */
    calls[0] = (const void *)m->prepare;
    calls[1] = (const void *)m->attach;
    calls[2] = (const void *)m->detach;
    calls[3] = (const void *)m->generation;
    calls[4] = (const void *)m->screenInit;
    calls[5] = (const void *)m->checkFds;
    calls[6] = (const void *)m->addDamage;
    calls[7] = (const void *)m->timer;
    for (i = 0; i < XPRA_NREQ; i++)
	calls[8 + i] = (const void *)m->request[i];
    for (i = 0; i < CORE_NCALLS; i++) {
	if (!calls[i] || !xlInImage(im->base, name, calls[i])) {
	    snprintf(why, n, "the relay's %s is missing or not its own",
		     coreCallNames[i]);
	    return FALSE;
	}
    }
    /* 11: a new image, not one loaded before under a name used again */
    if (coreCur && coreCur->handle == im->handle) {
	snprintf(why, n, "the loader returned a relay already loaded (load %lu)",
		 coreCur->load);
	return FALSE;
    }
    for (k = coreKept; k; k = k->next) {
	if (k->handle == im->handle) {
	    snprintf(why, n, "the loader returned a relay already loaded "
		     "(load %lu)", k->load);
	    return FALSE;
	}
    }
    return TRUE;
}

/*
 * A new image of the module, loaded, checked and prepared (steps A1-A5):
 * nothing the image runs before its checks but its initialisers, and
 * nothing outside it changed.  NULL, with why, if it cannot be.
 */
static CoreImage *
coreLoad(char *why, size_t n)
{
    XpraModuleEntry entry;
    const XpraModule *m;
    CoreImage *im;
    XlFile f;
    const char *real;

    /* A1: the file, checked */
    if (xlOpenChecked(coreModulePath, &coreExe, &f, why, n) < 0)
	return NULL;

    /* A2: a copy no one can change, under a name never used before */
    im = (CoreImage *)calloc(1, sizeof(CoreImage));
    if (!im) {
	close(f.fd);
	snprintf(why, n, "out of memory");
	return NULL;
    }
    im->file = f;
    im->load = ++coreLoads;
    if (xlCopy(&im->file, im->load, coreNoMemfd, &im->copy, why, n) < 0) {
	free(im);
	return NULL;
    }
    real = im->file.real;

    /* A3: what dlopen would run, then dlopen, every symbol resolved now */
    if (xlCheckDynamic(&im->copy, why, n) < 0 ||
	!(im->handle = xlDlopen(&im->copy, why, n))) {
	coreUnload(im);
	return NULL;
    }

    /*
     * A4: the entry is called only once it is known to be the image's own,
     * and what it returns is checked before anything of it is used.
     */
    entry = (XpraModuleEntry)dlsym(im->handle, XPRA_MOD_ENTRY);
    if (!entry) {
	snprintf(why, n, "%s has no %s: not an Xpra relay", real, XPRA_MOD_ENTRY);
	goto refused;
    }
    im->base = xlImageBase((const void *)entry, im->copy.name);
    if (!im->base) {
	snprintf(why, n, "%s's %s is not its own", real, XPRA_MOD_ENTRY);
	goto refused;
    }
    m = (*entry)();
    if (!m) {
	snprintf(why, n, "%s's %s returned nothing", real, XPRA_MOD_ENTRY);
	goto refused;
    }
    if (!xlInImage(im->base, im->copy.name, m)) {
	snprintf(why, n, "%s's %s is not its own", real, XPRA_MOD_ENTRY);
	goto refused;
    }
    if (!coreCheck(im, m, why, n))
	goto refused;
    im->mod = m;
    strcpy(im->release, m->release);
    strcpy(im->build, m->build);

    /* A5: the module makes what it needs, and nothing outside itself */
    im->img.load = im->load;
    im->img.path = im->file.real;
    snprintf(im->img.fileId, sizeof(im->img.fileId), "%llu:%llu",
	     im->file.dev, im->file.ino);
    im->img.size = im->file.size;
    im->img.crc = im->copy.crc;
    why[0] = '\0';
    if ((*m->prepare)(&core, &im->img, why, n) != 0) {
	why[n - 1] = '\0';
	if (!why[0])
	    snprintf(why, n, "the relay's prepare failed");
	coreUnload(im);
	return NULL;
    }
    return im;

refused:
    coreUnload(im);
    return NULL;
}

/* does a word of the n bytes at p lie in one of the ranges? */
static Bool
corePointsInto(const void *p, size_t n, const XlRange *r, int nr)
{
    const unsigned char *b = (const unsigned char *)p;
    uintptr_t w;
    size_t i;
    int k;

    for (i = 0; i + sizeof(w) <= n; i += sizeof(w)) {
	memcpy(&w, b + i, sizeof(w));
	for (k = 0; k < nr; k++) {
	    if (w >= r[k].start && w < r[k].end)
		return TRUE;
	}
    }
    return FALSE;
}

/*
 * Where a relay would wrap something of the server's: the dispatch tables,
 * the screens' procedures, those rfb saved, the two input devices.  A
 * word there that lies in the image (its data as well as its code) keeps
 * it mapped: what the core knows to point into a relay has been moved out
 * of it, and nm cannot see a pointer stored by assignment.  TRUE, with
 * where, if one is found; a false match costs only a mapping.
 */
static Bool
coreLeftPointer(CoreImage *im, char *where, size_t n)
{
    XlRange r[CORE_MAX_RANGES];
    int nr = xlImageRanges(im->copy.name, r, CORE_MAX_RANGES), i;

    if (nr <= 0)
	return FALSE;
#define CORE_SCAN(table) \
    if (corePointsInto(table, sizeof(table), r, nr)) { \
	snprintf(where, n, "%s", #table); \
	return TRUE; \
    }
    CORE_SCAN(InitialVector)
    CORE_SCAN(ProcVector)
    CORE_SCAN(SwappedProcVector)
    CORE_SCAN(EventSwapVector)
    CORE_SCAN(ReplySwapVector)
#undef CORE_SCAN
    for (i = 0; i < screenInfo.numScreens; i++) {
	if (screenInfo.screens[i] &&
	    corePointsInto(screenInfo.screens[i], sizeof(ScreenRec), r, nr)) {
	    snprintf(where, n, "screen %d", i);
	    return TRUE;
	}
    }
    if (corePointsInto(&rfbScreen, sizeof(rfbScreen), r, nr)) {
	snprintf(where, n, "rfbScreen");
	return TRUE;
    }
    if (inputInfo.keyboard &&
	corePointsInto(inputInfo.keyboard, sizeof(DeviceIntRec), r, nr)) {
	snprintf(where, n, "the keyboard device");
	return TRUE;
    }
    if (inputInfo.pointer &&
	corePointsInto(inputInfo.pointer, sizeof(DeviceIntRec), r, nr)) {
	snprintf(where, n, "the pointer device");
	return TRUE;
    }
    return FALSE;
}

/*
 * The one way an image record goes: the copy's fd is closed, and the
 * record freed, only once the image is known to be gone.  An image still
 * mapped keeps its fd for good: closed, its number would come back for the
 * next copy, and glibc would hand back this image under that name.
 */
static void
coreUnload(CoreImage *im)
{
    char where[64];

    if (im->handle) {
	if (coreLeftPointer(im, where, sizeof(where))) {
	    rfbLog("xpra: the relay of load %lu left a pointer in %s: it stays "
		   "mapped\n", im->load, where);
	    im->next = coreKept;
	    coreKept = im;
	    return;
	}
	if (!xlUnload(im->handle, im->copy.name)) {
	    rfbLog("xpra: the relay of load %lu could not be unloaded (it stays "
		   "mapped)\n", im->load);
	    im->next = coreKept;
	    coreKept = im;
	    return;
	}
    }
    if (im->copy.fd >= 0)
	close(im->copy.fd);
    free(im);
}

/* "PATH (RELEASE (build BUILD), abi N, SIZE bytes, crc C, load K)" and the note */
static void
coreDescribe(CoreImage *im, char *buf, size_t n, char *note, size_t nn)
{
    snprintf(buf, n, "%s (%s (build %s), abi %u, %lu bytes, crc %08x, load %lu)",
	     im->file.real, im->release, im->build, (unsigned)im->mod->abi,
	     im->file.size, (unsigned)im->copy.crc, im->load);
    note[0] = '\0';
    /*
     * A change outside the relay that touches no header passes every
     * check: this is then the only sign that it is not in effect.
     */
    if (strcmp(im->build, XVNCBUILD) != 0)
	snprintf(note, nn, "; the X server itself is build %s: changes outside "
		 "the relay need a restart", XVNCBUILD);
}


/****************************************************************************/
/*
 * The connections the old module lets go of at a reload: what was queued
 * for each is written out, then, for the client attached, the disconnect
 * packet; the core's end is shut down, and the connection closed at the
 * end of file from the client, or at the deadline.  Their fds are out of
 * the select's sets: the block handler's short timeout drives the passes.
 */

/* an entry of the handover, taken into the drain */
static void
coreDrainAdd(XpraConn *e, CARD32 now)
{
    CoreDrain *d = NULL;
    int i;

    for (i = 0; i < MAXSOCKS; i++) {
	if (!coreDrain[i].used) {
	    d = &coreDrain[i];
	    break;
	}
    }
    if (!d) {
	/* cannot be: each one holds an open fd below MAXSOCKS */
	close(e->fd);
	free(e->out);
	return;
    }
    d->used = TRUE;
    d->fd = e->fd;
    snprintf(d->name, sizeof(d->name), "%.*s", (int)sizeof(e->name) - 1,
	     e->name);
    d->buf = e->out;
    d->len = e->out ? e->outLen : 0;
    d->pos = e->outPos < d->len ? e->outPos : d->len;
    d->fpos = e->kind == XPRA_CONN_UPGRADE ? 0 : sizeof(coreUpgradeFrame);
    d->shut = FALSE;
    d->start = now;
    d->deadline = now + coreDrainMs;
    coreDrainCount++;
}

static void
coreDrainClose(CoreDrain *d, fd_set *rm)
{
    close(d->fd);
    FD_CLR(d->fd, rm);
    free(d->buf);
    memset(d, 0, sizeof(*d));
    coreDrainCount--;
}

/* a little of one drained connection written, then read: FALSE if closed */
static Bool
coreDrainOne(CoreDrain *d, CARD32 now, fd_set *rm)
{
    size_t sent = 0, got = 0;
    ssize_t n;

    /* first, before anything is written: a client that reads nothing is
       not waited for */
    if ((int)(now - d->deadline) >= 0) {
	if (!d->shut)
	    rfbLog("xpra: gave up writing to %s after %d ms\n", d->name,
		   (int)(now - d->start));
	coreDrainClose(d, rm);
	return FALSE;
    }
    while (!d->shut && sent < CORE_DRAIN_WRITE) {
	const unsigned char *p;
	size_t left;

	if (d->pos < d->len) {
	    p = d->buf + d->pos;
	    left = d->len - d->pos;
	} else if (d->fpos < sizeof(coreUpgradeFrame)) {
	    /* after what was queued, which ends where a packet does */
	    p = coreUpgradeFrame + d->fpos;
	    left = sizeof(coreUpgradeFrame) - d->fpos;
	} else {
	    break;
	}
	if (left > CORE_DRAIN_WRITE - sent)
	    left = CORE_DRAIN_WRITE - sent;
	n = send(d->fd, (const char *)p, left, MSG_NOSIGNAL | MSG_DONTWAIT);
	if (n > 0) {
	    if (d->pos < d->len)
		d->pos += (size_t)n;
	    else
		d->fpos += (size_t)n;
	    sent += (size_t)n;
	} else if (n < 0 && errno == EINTR) {
	    continue;
	} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
	    break;
	} else {
	    coreDrainClose(d, rm);
	    return FALSE;
	}
    }
    /* all of it written: the client reads up to our end of file, then closes */
    if (!d->shut && d->pos >= d->len && d->fpos >= sizeof(coreUpgradeFrame)) {
	shutdown(d->fd, SHUT_WR);
	d->shut = TRUE;
	free(d->buf);
	d->buf = NULL;
    }
    /*
     * What the client sends is read and thrown away: so that it does not
     * block on us, and so that the close sends no reset, which would throw
     * away what is still queued for it.  Only so much a pass: a client
     * that keeps writing would otherwise keep the server in here.
     */
    while (got < CORE_DRAIN_READ) {
	n = recv(d->fd, (char *)coreJunk, sizeof(coreJunk), MSG_DONTWAIT);
	if (n > 0) {
	    got += (size_t)n;
	} else if (n < 0 && errno == EINTR) {
	    continue;
	} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
	    break;
	} else {
	    coreDrainClose(d, rm);		/* its end of file, or an error */
	    return FALSE;
	}
    }
    return TRUE;
}

static void
coreDrainPass(fd_set *rm)
{
    CARD32 now = GetTimeInMillis();
    int i;

    for (i = 0; i < MAXSOCKS && coreDrainCount > 0; i++) {
	if (coreDrain[i].used)
	    coreDrainOne(&coreDrain[i], now, rm);
    }
}


/****************************************************************************/
/*
 * Reloading.  SIGUSR2 is noticed after a select (coreWakeup), and the
 * reload runs at the next safe point, the block handler (coreBlock):
 * called only from WaitForSomething, between two rounds of the dispatcher,
 * with no request, hook, timer, callback or packet on the stack.
 */

/* the backup handler: there only for SigCgt, and should SIGUSR2 be unblocked */
static void
coreSigBackup(int sig)
{
    coreSigCaught = 1;
}

/* *pTimeout made no longer than ms: never lengthened */
static void
coreShorten(OSTimePtr pTimeout, int ms)
{
    static struct timeval tv;
    struct timeval *t = *pTimeout;

    if (t && (t->tv_sec < ms / 1000 ||
	      (t->tv_sec == ms / 1000 && t->tv_usec <= (ms % 1000) * 1000)))
	return;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    *pTimeout = &tv;
}

/* why a reload must wait, or NULL if it may run now */
static const char *
coreDeferReason(void)
{
    /* cannot be in the block handler: a guard against a later caller */
    if (coreDepth != 0)
	return "the relay is in use";
    /* the commit takes fds out of the sets; the client asked for the server */
    if (GrabInProgress)
	return "a client has grabbed the server";
    /* the reload runs in the next generation, or never */
    if (dispatchException)
	return "a server reset or exit is pending";
    return NULL;
}

/*
 * Step B3: what the old relay handed over is the core's now; what it
 * registered and neither closed nor handed over is a leak, closed here
 * when it is still that socket.  The counts are by kind of entry.
 */
static void
coreTakeOver(unsigned long j, unsigned long k, fd_set *rm, int *counts)
{
    char seen[MAXSOCKS];
    CARD32 now = GetTimeInMillis();
    struct stat st;
    int i, fd;

    memset(seen, 0, sizeof(seen));
    for (i = 0; i <= XPRA_CONN_ADOPT; i++)
	counts[i] = 0;
    for (i = 0; i < coreHandover.n; i++) {
	XpraConn *e = &coreConns[i];

	fd = e->fd;
	if (fd < 0 || fd >= MAXSOCKS || coreReg[fd].owner != j || seen[fd]) {
	    /* it may be someone else's: left alone */
	    rfbLog("xpra: the relay of load %lu handed over fd %d, which it had "
		   "not registered: ignored\n", j, fd);
	    free(e->in);
	    free(e->out);
	    e->in = e->out = NULL;
	    e->kind = 0;			/* the new relay passes it by */
	    continue;
	}
	switch (e->kind) {
	case XPRA_CONN_UPGRADE:
	case XPRA_CONN_DRAIN:
	    seen[fd] = 1;
	    RemoveEnabledDevice(fd);
	    memset(&coreReg[fd], 0, sizeof(coreReg[fd]));
	    /* the select's set was copied before the block handler */
	    FD_CLR(fd, rm);
	    free(e->in);
	    coreDrainAdd(e, now);
	    e->in = e->out = NULL;		/* the drain's now */
	    if (e->kind == XPRA_CONN_UPGRADE)
		rfbLog("xpra: disconnecting %.*s: server upgrade\n",
		       (int)sizeof(e->name) - 1, e->name);
	    counts[e->kind]++;
	    break;
	case XPRA_CONN_ADOPT:
	    seen[fd] = 1;
	    coreReg[fd].owner = k;
	    counts[XPRA_CONN_ADOPT]++;
	    break;
	default:
	    /* no such kind: its fd is one of the leaks below */
	    free(e->in);
	    free(e->out);
	    e->in = e->out = NULL;
	    e->kind = 0;
	    break;
	}
    }

    for (fd = 0; fd < MAXSOCKS; fd++) {
	int rc, err;

	if (coreReg[fd].owner != j || seen[fd])
	    continue;
	rc = fstat(fd, &st);
	err = rc < 0 ? errno : 0;
	if (rc == 0 && st.st_dev == coreReg[fd].dev &&
	    st.st_ino == coreReg[fd].ino) {
	    RemoveEnabledDevice(fd);
	    close(fd);
	    FD_CLR(fd, rm);
	    rfbLog("xpra: the relay of load %lu left fd %d registered: closed\n",
		   j, fd);
	} else if (rc < 0 && err == EBADF) {
	    /*
	     * Closed behind the core's back.  The number is free, so the bits
	     * it left are nobody else's; left set, they would make every
	     * select fail, and the server spin.
	     */
	    RemoveEnabledDevice(fd);
	    FD_CLR(fd, rm);
	    rfbLog("xpra: the relay of load %lu left fd %d registered: it was "
		   "already closed\n", j, fd);
	} else {
	    /* an X client's, a viewer's, nobody's: the core cannot tell */
	    rfbLog("xpra: the relay of load %lu left fd %d registered: it now "
		   "names another file, left alone\n", j, fd);
	}
	memset(&coreReg[fd], 0, sizeof(coreReg[fd]));
    }
}

/*
 * A reload (steps A1-A5, then B1-B7).  Everything that can fail comes
 * first, in coreLoad, and leaves the relay attached as it was.  From B1 on
 * nothing can fail: the core's tables are static, detach frees and hands
 * over without allocating, and attach may not fail as a whole.
 */
static void
coreReload(fd_set *rm)
{
    CoreImage *old = coreCur, *im;
    CARD32 t0 = GetTimeInMillis();
    char why[XL_WHY], what[XL_PATH + 256], note[160], was[160];
    unsigned long j;
    int counts[XPRA_CONN_ADOPT + 1];

    if (!old)
	return;
    j = old->load;
    snprintf(was, sizeof(was), "%s (build %s)", old->release, old->build);

    /* A1-A5: the new image, checked and prepared; nothing else changed */
    im = coreLoad(why, sizeof(why));
    if (!im) {
	rfbLog("xpra: reload failed: %s; the relay of load %lu (%s) goes on\n",
	       why, j, was);
	coreHeapDue = coreHeapKnob;
	return;
    }

    /* B1: the forwarders and trampolines call nothing of a module now */
    coreState = CORE_RELOADING;
    /* B2: the old relay lets go of everything, and queues nothing */
    coreHandover.n = 0;
    coreDepth++;
    (*old->mod->detach)(&coreHandover);
    coreDepth--;
    coreTimerCancel();
    /* B3 */
    coreTakeOver(j, im->load, rm, counts);
    /* B4: the new image is current first, for addFd's and closeFd's checks */
    coreCur = im;
    coreDepth++;
    (*im->mod->attach)(&coreHandover);
    coreDepth--;
    coreHandover.n = 0;
    /* B5 */
    coreMod = im->mod;
    coreState = CORE_ATTACHED;
    /* B6: unmapped, unless something still points into it */
    coreUnload(old);
    /* B7 */
    coreDescribe(im, what, sizeof(what), note, sizeof(note));
    rfbLog("xpra: relay reloaded from %s in %lu ms, replacing load %lu (%s); "
	   "told \"server upgrade\": %d, carried over: %d, drained: %d%s\n",
	   what, (unsigned long)(GetTimeInMillis() - t0), j, was,
	   counts[XPRA_CONN_UPGRADE], counts[XPRA_CONN_ADOPT],
	   counts[XPRA_CONN_DRAIN], note);
    coreHeapDue = coreHeapKnob;
}

/*
 * After every main select.  The signalfd is not a device to wake the
 * dispatcher for: with its bit cleared, WaitForSomething goes back to the
 * block handler at once if nothing else is readable.
 */
static void
coreWakeup(pointer data, int result, pointer pReadmask)
{
    fd_set *rm = (fd_set *)pReadmask;
    Bool got = FALSE;

    if (coreSigFd >= 0 && result > 0 && FD_ISSET(coreSigFd, rm)) {
	if (xlDrainSignalFd(coreSigFd) > 0)
	    got = TRUE;
	FD_CLR(coreSigFd, rm);
    }
    if (coreSigCaught) {
	coreSigCaught = 0;
	got = TRUE;
    }
    if (!got)
	return;
    if (!xpraEnabled) {
	rfbLog("xpra: reload ignored: this server was started without -xpra\n");
	return;
    }
    rfbLog("xpra: reload requested (SIGUSR2)\n");
    coreReloadWanted = TRUE;
}

/*
 * Before every main select: the reload, when it is wanted and may run;
 * then a pass over the connections being drained.
 */
static void
coreBlock(pointer data, OSTimePtr pTimeout, pointer pReadmask)
{
    if (coreReloadWanted) {
	const char *why = coreDeferReason();

	if (why) {
	    if (!coreDeferLogged)
		rfbLog("xpra: reload deferred: %s\n", why);
	    coreDeferLogged = TRUE;
	    coreShorten(pTimeout, CORE_DEFERRED_MS);
	} else {
	    coreReloadWanted = FALSE;
	    coreDeferLogged = FALSE;
	    coreReload((fd_set *)pReadmask);
	    /* the releases detach queued go at once, and so does the drain */
	    coreShorten(pTimeout, 0);
	}
    }
    if (coreDrainCount > 0) {
	coreDrainPass((fd_set *)pReadmask);
	if (coreDrainCount > 0)
	    coreShorten(pTimeout, CORE_DRAIN_PASS_MS);
    }
    /* for the tests: with no client of the relay that went left */
    if (coreHeapDue && coreDrainCount == 0) {
	coreHeapDue = FALSE;
	rfbLog("xpra: heap in use %ld\n", xlHeapInUse());
    }
}


/****************************************************************************/
/* starting and stopping */

/* the parts of the module's table that are known before it is loaded */
static void
coreFill(void)
{
    core.magic = XPRA_CORE_MAGIC;
    core.abi = XPRA_MOD_ABI;
    core.size = sizeof(XpraCore);
    core.appSize = sizeof(XpraApp);
    core.connSize = sizeof(XpraConn);
    core.imageSize = sizeof(XpraImage);
    core.serverRelease = XVNCRELEASE;
    core.serverBuild = XVNCBUILD;
    core.unixListener = -1;		/* until the sockets are made */
    core.tcpListener = -1;
    core.maxSocks = MAXSOCKS;
    core.apps = coreApps;
    core.nApps = MAXCLIENTS;
    core.selWin = 0;
    core.newAppId = coreNewAppId;
    core.timerSet = coreTimerSet;
    core.timerCancel = coreTimerCancel;
    core.addFd = coreAddFd;
    core.closeFd = coreCloseFd;
}

/* the first generation, with -xpra: everything that is done once */
static void
coreStart(void)
{
    const char *test = getenv("TIGHTVNC_TEST_XPRA_BACKLOG");
    long limit = test ? atol(test) : 0;
    char why[XL_WHY], what[XL_PATH + 256], note[160];
    CoreImage *im;

    /*
     * For the test suite only (tests/run-tests, "backlog"): a lower limit
     * on a client's unsent output, so that a test can make one fall behind
     * without sending it 192 MB.  It can only be lowered.
     */
    core.maxBacklog = CORE_MAX_BACKLOG;
    if (limit > 0 && (unsigned long)limit < CORE_MAX_BACKLOG) {
	core.maxBacklog = (uint64_t)limit;
	rfbLog("xpra: TIGHTVNC_TEST_XPRA_BACKLOG: a client is dropped "
	       "beyond %ld bytes of unsent output\n", limit);
    }
    /* ...a shorter wait for a client let go of at a reload, reading nothing */
    test = getenv("TIGHTVNC_TEST_XPRA_DRAIN_MS");
    limit = test ? atol(test) : 0;
    if (limit > 0 && limit < CORE_DRAIN_MS) {
	coreDrainMs = (CARD32)limit;
	rfbLog("xpra: TIGHTVNC_TEST_XPRA_DRAIN_MS: closing drained connections "
	       "after %ld ms\n", limit);
    }
    /* ...the copy of the relay made in a file */
    test = getenv("TIGHTVNC_TEST_XPRA_NO_MEMFD");
    if (test && strcmp(test, "1") == 0) {
	coreNoMemfd = TRUE;
	rfbLog("xpra: TIGHTVNC_TEST_XPRA_NO_MEMFD: relays are copied to a "
	       "file\n");
    }
    /* ...and the heap in use, said after each reload */
    test = getenv("TIGHTVNC_TEST_XPRA_HEAP");
    if (test && strcmp(test, "1") == 0) {
	coreHeapKnob = TRUE;
	rfbLog("xpra: TIGHTVNC_TEST_XPRA_HEAP: the heap in use is logged after "
	       "each reload\n");
    }
    core.startTime = (int64_t)time(NULL);
    /* application ids are counted from here for the life of the process */
    coreMakeInstance();

    /*
     * The module, before the sockets: one that cannot be loaded leaves
     * nothing behind (the user asked for -xpra, and sees why at once).
     */
    if (xlExeInfo(&coreExe, why, sizeof(why)) < 0 ||
	xlResolve(coreModuleArg, &coreExe, coreModulePath,
		  sizeof(coreModulePath), why, sizeof(why)) < 0)
	FatalError("Xvnc: cannot load the Xpra relay: %s\n", why);
    coreFill();
    xpraAbiFill(xpraCoreAbiPrint);
    im = coreLoad(why, sizeof(why));
    if (!im)
	FatalError("Xvnc: cannot load the Xpra relay %s: %s\n", coreModulePath,
		   why);

    coreInitSockets();
    core.unixListener = coreUnixSock;
    core.tcpListener = coreTcpSock;
    coreInstallTrampolines();

    /* the image becomes current first: addFd and closeFd go by it */
    coreCur = im;
    coreMod = im->mod;
    coreState = CORE_ATTACHED;
    coreHandover.n = 0;
    coreDepth++;
    (*coreMod->attach)(&coreHandover);
    coreDepth--;

    coreDescribe(im, what, sizeof(what), note, sizeof(note));
    rfbLog("xpra: relay loaded from %s%s\n", what, note);
}

/*
 * Called from OsVendorInit, in every generation: acts once, with or
 * without -xpra.  From here on SIGUSR2 is blocked, and waits for the
 * signalfd xpraInit makes; it never kills the server.
 */
void
xpraEarlyInit(void)
{
    static Bool done = FALSE;

    if (done)
	return;
    done = TRUE;
    if (xlBlockUsr2(coreSigBackup) < 0)
	rfbLog("xpra: reloading the relay is not available: SIGUSR2: %s\n",
	       strerror(errno));
}

/*
 * The signalfd SIGUSR2 is read from, watched by the main select.  Made
 * here, not in OsVendorInit: CreateWellKnownSockets empties the select's
 * set after OsInit.  A signal that came before waits in it.
 */
static void
coreSignalFd(void)
{
    int fd = xlSignalFd();

    if (fd < 0) {
	rfbLog("xpra: reloading the relay is not available: signalfd: %s\n",
	       strerror(errno));
	return;
    }
    if (fd >= MAXSOCKS) {
	close(fd);
	rfbLog("xpra: reloading the relay is not available: signalfd: fd %d is "
	       "not below MAXSOCKS (%d)\n", fd, MAXSOCKS);
	return;
    }
    coreSigFd = fd;
    AddEnabledDevice(fd);
}

/* called from InitOutput, at start and again after every server reset */
void
xpraInit(void)
{
    static Bool started = FALSE;

    if (!started) {
	started = TRUE;
	coreSignalFd();
	if (coreModuleArg && !xpraEnabled)
	    rfbLog("xpra: -xpramodule is ignored: no -xpra, -xprasocket or "
		   "-xpraport\n");
	if (xpraEnabled)
	    coreStart();
    }
    /*
     * The dix frees them at every reset.  With or without -xpra: without,
     * a SIGUSR2 is said to be ignored.  Should there be no memory, the
     * forwarder from ProcessInputEvents tries again.
     */
    coreNeedHandlers = !RegisterBlockAndWakeupHandlers(coreBlock, coreWakeup,
						       NULL);
    if (!xpraEnabled)
	return;

    /*
     * Every connection is gone at a reset, and so are the dix's callbacks:
     * ours is added again each time (the application ids go on counting).
     */
    memset(coreApps, 0, sizeof(coreApps));
    if (!AddCallback(&ClientStateCallback, coreClientState, NULL))
	rfbLog("xpra: AddCallback failed: who runs an application is not "
	       "known\n");
    /* TimerInit freed an armed timer; one that was not armed is kept */
    if (coreTimerArmed) {
	coreTimer = NULL;
	coreTimerArmed = FALSE;
    }
    /* FreeAllResources freed the clipboard window */
    core.selWin = 0;
    if (coreState == CORE_ATTACHED) {
	coreDepth++;
	(*coreMod->generation)();
	coreDepth--;
    }
}

/*
 * Called when the server exits, after a FatalError as well.  The module is
 * not called (it may be the code that was running when FatalError came):
 * what it registered is closed here, and so are the connections being
 * drained; their clients see the end of file.
 */
void
xpraShutdown(void)
{
    int fd, i;

    if (!xpraEnabled)
	return;
    for (fd = 0; fd < MAXSOCKS; fd++) {
	if (coreReg[fd].owner)
	    close(fd);
    }
    for (i = 0; i < MAXSOCKS; i++) {
	if (coreDrain[i].used)
	    close(coreDrain[i].fd);
    }
    if (coreSocketPath[0] && coreUnixSock >= 0)
	unlink(coreSocketPath);
}
