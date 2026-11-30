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
 * The module is loaded once, at start-up, from a private copy of its file
 * (xpra_load.c), and only after the checks of its descriptor: its interface
 * number, the sizes of the structures it shares with the core, the layout
 * of every server structure it reads (xpra_abi.h), computed by each side
 * from the headers it was built with, and the digest of those headers
 * (relaydigest.h).  A module that fails any of them is refused and the
 * server does not start.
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
#include "xpra_mod.h"
#include "xpra_load.h"
#include "xpra.h"
#include "buildid.h"	/* XVNCRELEASE, XVNCBUILD: written by the Makefile */
#include "relaydigest.h"	/* XPRA_HEADER_DIGEST: written by the Makefile */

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
    ErrorF("-xpramodule path       the Xpra relay to load; by default\n"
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

/* called from ProcessInputEvents */
void
xpraCheckFds(void)
{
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

/*
 * The one way an image record goes: the copy's fd is closed, and the
 * record freed, only once the image is known to be gone.  An image still
 * mapped keeps its fd for good: closed, its number would come back for the
 * next copy, and glibc would hand back this image under that name.
 */
static void
coreUnload(CoreImage *im)
{
    if (im->handle && !xlUnload(im->handle, im->copy.name)) {
	rfbLog("xpra: the relay of load %lu could not be unloaded (it stays "
	       "mapped)\n", im->load);
	im->next = coreKept;
	coreKept = im;
	return;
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
    char why[256], what[XL_PATH + 256], note[160];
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
    /* ...and (tests/run-tests) the copy of the relay made in a file */
    test = getenv("TIGHTVNC_TEST_XPRA_NO_MEMFD");
    if (test && strcmp(test, "1") == 0) {
	coreNoMemfd = TRUE;
	rfbLog("xpra: TIGHTVNC_TEST_XPRA_NO_MEMFD: relays are copied to a "
	       "file\n");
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

/* called from InitOutput, at start and again after every server reset */
void
xpraInit(void)
{
    static Bool started = FALSE;

    if (!started) {
	started = TRUE;
	if (coreModuleArg && !xpraEnabled)
	    rfbLog("xpra: -xpramodule is ignored: no -xpra, -xprasocket or "
		   "-xpraport\n");
	if (xpraEnabled)
	    coreStart();
    }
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
 * what it registered is closed here, and its clients see the end of file.
 */
void
xpraShutdown(void)
{
    int fd;

    if (!xpraEnabled)
	return;
    for (fd = 0; fd < MAXSOCKS; fd++) {
	if (coreReg[fd].owner)
	    close(fd);
    }
    if (coreSocketPath[0] && coreUnixSock >= 0)
	unlink(coreSocketPath);
}
