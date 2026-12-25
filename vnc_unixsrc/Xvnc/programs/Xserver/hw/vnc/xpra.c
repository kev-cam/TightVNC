/*
 * xpra.c - sharing this server's windows, one by one, with Xpra clients.
 *
 * A VNC viewer gets the whole desktop.  An Xpra client ("xpra attach")
 * gets every top level window as a window of its own, on the user's
 * desktop.  With -xpra this server speaks the Xpra protocol next to RFB,
 * from inside the X server: the windows are found by walking the window
 * tree, their contents come from the framebuffer through the hooks RFB
 * updates already use (draw.c), and input goes in the way RFB input does
 * (kbdptr.c).
 *
 * This server has no Composite extension: there is one framebuffer and a
 * window's pixels exist only where it is visible.  Only the visible part
 * of a window is sent; what another window covers is sent when the
 * application repaints it after being uncovered, which giving a window the
 * focus (or clicking in it) brings about by raising it.
 *
 * So that it does not come to that, when no window manager is running the
 * windows are kept apart: where a window is on this screen is of no
 * consequence to a client that places it on its own desktop, and a window
 * that would lie over another, or off the screen, is moved to a free part
 * of it (xpraPlace).  Give the server a screen large enough for the
 * windows side by side (-geometry).  Under a window manager the windows
 * are left where they are.
 *
 * A client can also ask for some of the applications only (an application
 * is an X client connection): it says "tightvnc.apps" in its hello, is
 * sent the list of the applications that have windows ("applications"),
 * and chooses ("select-applications").  The windows of the others are
 * followed but not sent.
 *
 * This is the relay module, xpra-relay.so, which the X server loads at
 * start-up, and loads again on SIGUSR2 to replace the one running
 * (xpra_core.c, xpra_load.c; the interface is xpra_mod.h).  What
 * must outlive it is the core's: the command line, the listening sockets,
 * the application table and its ids, the instance, the timer, the four
 * request handlers watched, and every fd the main select watches for it.
 * It reaches them through the services of xpra_mod.h, and never closes an
 * fd, makes a registration or keeps a pointer to itself in the server.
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
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

/*
 * The server headers this module reads come through xpra_abi.h, in this
 * file's order (scrnintstr.h ... selection.h, then resource.h): several
 * have no guard against being included twice (rfb.h, osdep.h, sprite.h).
 */
#include "xpra_abi.h"	/* the layout of the server's structures read here */
#include "xpra_mod.h"	/* the core and this module; not xpra.h, the core's */
#include "buildid.h"	/* XVNCRELEASE, XVNCBUILD: written by the Makefile */
#include "relaydigest.h"	/* XPRA_HEADER_DIGEST: written by the Makefile */
#include "xpra_wire.h"

#ifdef RENDER
/* render/animcur.c: when an animated pointer shows its next frame */
extern int AnimCurNextFrame(ScreenPtr pScreen);
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

extern WindowPtr *WindowTable;
extern char *desktopName;

/* the version of xpra whose protocol this is */
#define XPRA_VERSION		"6.5"

#define XPRA_MAX_FIRST_PACKET	(1024 * 1024)	  /* before the hello */
#define XPRA_MAX_PACKET		(32 * 1024 * 1024)
#define XPRA_READ_AT_ONCE	(4 * 1024 * 1024)
#define XPRA_BAND_BYTES		(1024 * 1024)	  /* pixels in one packet */
#define XPRA_DEFER_MS		20	/* from a change to sending it */
#define XPRA_IDLE_MS		250	/* looking for new titles and such */
#define XPRA_QUIET_MS		500	/* after the client resized a window */
#define XPRA_ACK_WAIT_MS	1000	/* then send without waiting for acks */
#define XPRA_MAX_UNACKED	3
#define XPRA_MAX_TEXT		512
#define XPRA_MIN_LZ4		256
#define XPRA_MAX_CURSOR		128	/* pixels a side */
#define XPRA_APPS_VERSION	1	/* of choosing applications: "tightvnc.apps" */
#define XPRA_FILES_VERSION	1	/* of lending files: "tightvnc.files" */
#define XPRA_MAX_APPS		512	/* in one list */
#define XPRA_MAX_CHOICES	1024	/* ids read from one select-applications */
#define XPRA_MAX_TYPES		16	/* window types listed for one application */

/* WM_STATE: what a window manager has done with a window */
#define XPRA_NORMAL_STATE	1
#define XPRA_ICONIC_STATE	3

typedef struct _XpraClient {
    struct _XpraClient *next;
    int sock;
    char name[64];
    XwBuf in;			/* received, not yet a whole packet */
    XwBuf out;			/* to be written, from outPos */
    size_t outPos;
    XwBuf chunk[XW_MAX_CHUNKS];	/* raw chunks for the packet to come */
    Bool haveChunk[XW_MAX_CHUNKS];
    int nChunks;
    Bool hello;			/* the hello has been exchanged */
    Bool ui;			/* shows the windows (not a query) */
    Bool closing;		/* close once the output is written */
    Bool dead;			/* to be freed by xpraReap */
    Bool lz4;
    Bool cursors;		/* wants the pointer's shape */
    unsigned long cursorHash;	/* of the shape it was last sent */
    unsigned long cursorSerial;
    unsigned long seq;		/* of the last draw packet */
    int unacked;		/* draw packets not acknowledged yet */
    CARD32 lastAck;
    Bool apps;			/* chooses the applications shown */
    Bool appsSent;		/* has been sent their list */
    unsigned long appsKey;	/* what that list said of who is listed, */
    unsigned long appsHash;	/* ...and of everything in it */
    CARD32 appsTime;		/* when it was sent */
    char label[200];		/* what it is, for information requests */
    Bool files;			/* takes files: "tightvnc.files" */
} XpraClient;

/*
 * Every window that could be shown has one of these, shown or not (an
 * application not chosen); only one that has been sent has a wid.
 */
typedef struct _XpraWin {
    struct _XpraWin *next;
    int wid;			/* what the client calls it, 0 if not sent */
    XID xid;			/* the application's window */
    int app;			/* the id of the application it was made for */
    Bool or;			/* override redirect: a menu, a tooltip */
    int x, y, w, h;		/* on the screen */
    Bool seen;			/* by the scan in progress */
    Bool sent;			/* the client has been told of it */
    Bool mapped;		/* the client is showing it */
    Bool refresh;		/* send all of it */
    int cx, cy;			/* where the client has it */
    Bool haveClientPos;		/* ...kept while it is away (xpraAway) */
    int cw, ch;			/* the size the client has it at */
    CARD32 quietUntil;		/* no size news to the client before this */
    unsigned long metaHash;
    int parentWid;		/* what a popup was placed against */
} XpraWin;

/*
 * An application is an X client connection, known by the client index:
 * the core fills in its XpraApp (xpra_mod.h) when the connection is set
 * up, and empties it when it closes.  A window whose connection was not
 * seen (a client whose resources were kept after it left) gets one when it
 * is first found, with nothing known of who made it.
 *
 * What the UI client made of it is this module's own, by client index:
 * kept for the application whose id it was set for, and reset when the
 * entry holds another (ids are never used twice in a process).
 */
typedef struct {
    int id;			/* the application these are for */
    Bool chosen;		/* by the UI client */
    Bool helper;		/* has a window transient for a chosen one's */
} XpraAppUi;

/* what a walk of the windows found out about one application */
typedef struct {
    int windows;		/* shown or not, override redirect ones aside */
    int hidden;			/* minimised, or on another workspace */
    WindowPtr pMain;		/* its main window, NULL if none */
    int mainRank;		/* how good a main window that is: lower is better */
    WindowPtr pClass;		/* its first window with a WM_CLASS */
    Atom types[XPRA_MAX_TYPES];
    int nTypes;
    Bool helper;
} XpraAppInfo;

/*
 * The core's table, from prepare: its services, the listening sockets, the
 * application table, the instance and start time, the backlog limit.
 */
static XpraCore *xpraCore = NULL;
static XpraImage xpraImage;		/* the file this image came from */
static unsigned long xpraModAbiPrint[XPRA_ABI_COUNT];	/* for the core's check */

static fd_set xpraFds;			/* the listeners and the clients */
static int xpraMaxFd = -1;

static XpraClient *xpraClients = NULL;
static XpraClient *xpraUI = NULL;
static XpraWin *xpraWins = NULL;
static int xpraNextWid = 1;
static int xpraFocusWid = 0;
static int xpraButtonMask = 0;

static XpraApp *xpraApps = NULL;	/* the core's, by client index */
static XpraAppUi xpraUi[MAXCLIENTS];	/* by client index */
static Bool xpraAllChosen = TRUE;	/* every application is shown */
static XpraAppInfo xpraInfo[MAXCLIENTS];	/* filled by xpraGather */
static unsigned long xpraAppsKey;	/* of what it found: who is listed, */
static unsigned long xpraAppsHash;	/* ...and everything the list says */

static RegionRec xpraDamage;		/* changed since the last flush */
static Bool xpraDamageValid = FALSE;
static Bool xpraTimerSet = FALSE;

/*
 * Set while packets are being handled or sent.  Handling one can come back
 * here: SetInputFocus, for one, calls UpdateCurrentTime, which calls
 * ProcessInputEvents, which calls xpraCheckFds - and a second reader of
 * the same socket would take the packets out from under the first.
 */
static Bool xpraBusy = FALSE;

static XwBuf xpraPkt;			/* the packet being built */
static XwBuf xpraPix;			/* its pixels */
static XwBuf xpraZ;			/* the same, compressed */
static XwBuf xpraPlain;			/* a received packet, decompressed */
static XwArena *xpraArena = NULL;

static Atom atomWM_STATE, atomWM_PROTOCOLS, atomWM_DELETE_WINDOW;
static Atom atomNET_WM_NAME, atomUTF8_STRING, atomNET_WM_WINDOW_TYPE;
static Atom atomNET_WM_PID, atomTYPE_NORMAL, atomTYPE_DIALOG, atomCOMPOUND_TEXT;

static void xpraSchedule(int ms);
static void xpraClipExpire(void);
static void xpraClipRelease(void);

/* the dix's table of selection owners (dix/dispatch.c) */
extern Selection *CurrentSelections;
extern int NumCurrentSelections;
static void xpraCloseClient(XpraClient *c, const char *why);
static void xpraDrop(XpraClient *c, const char *why);
static void xpraDetach(void);
static void xpraFilesCloseAll(void);
static Bool xpraFilesDispatch(XwValue *p);
static void xpraFilesFlush(void);


/****************************************************************************/
/* output */

static void
xpraWrite(XpraClient *c)
{
    while (!c->dead && c->outPos < c->out.len) {
	int n = send(c->sock, (char *)c->out.data + c->outPos,
		     c->out.len - c->outPos, MSG_NOSIGNAL);

	if (n > 0) {
	    c->outPos += (size_t)n;
	} else if (n < 0 && errno == EINTR) {
	    continue;
	} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
	    break;
	} else {
	    xpraCloseClient(c, n < 0 ? strerror(errno) : "cannot write");
	    return;
	}
    }
    if (c->outPos >= c->out.len) {
	c->out.len = 0;
	c->outPos = 0;
	if (c->closing)
	    xpraCloseClient(c, NULL);
    } else {
	if (c->outPos > 1024 * 1024) {
	    xwBufConsume(&c->out, c->outPos);
	    c->outPos = 0;
	}
	/* the socket is full: come back to it */
	xpraSchedule(XPRA_DEFER_MS);
    }
}

/* start a packet in xpraPkt */
static void
xpraBegin(const char *type)
{
    xwBufReset(&xpraPkt);
    xwListOpen(&xpraPkt);
    xwPutStr(&xpraPkt, type);
}

/*
 * Finish the packet in xpraPkt and queue it.  A client that cannot take
 * it is only dropped here: callers go on using the window records they
 * hold, so what the UI client had goes later (xpraDetach).
 */
static void
xpraSend(XpraClient *c)
{
    unsigned char header[XW_HEADER_SIZE];

    xwClose(&xpraPkt);
    if (c->dead || c->closing)
	return;
    if (xpraPkt.failed) {
	xpraDrop(c, "out of memory");
	return;
    }
    if (c->out.len - c->outPos + xpraPkt.len > xpraCore->maxBacklog) {
	xpraDrop(c, "the client does not read what it is sent");
	return;
    }
    xwPutHeader(header, XW_FLAG_RENCODEPLUS | XW_FLAG_FLUSH, 0, 0,
		(unsigned long)xpraPkt.len);
    xwBufAppend(&c->out, header, XW_HEADER_SIZE);
    xwBufAppend(&c->out, xpraPkt.data, xpraPkt.len);
    if (c->out.failed) {
	c->outPos = 0;
	xpraDrop(c, "out of memory");
    }
}

/* tell the client why, then close when that has been written */
static void
xpraDisconnect(XpraClient *c, const char *why)
{
    if (c->dead || c->closing)
	return;
    rfbLog("xpra: disconnecting %s: %s\n", c->name, why);
    xpraBegin("disconnect");
    xwPutStr(&xpraPkt, why);
    xpraSend(c);
    c->closing = TRUE;
    xpraWrite(c);
}


/****************************************************************************/
/* text */

static Bool
xpraValidUtf8(const unsigned char *s, size_t n)
{
    size_t i = 0;

    while (i < n) {
	unsigned char c = s[i];
	int k, j;
	unsigned char lo = 0x80, hi = 0xbf;

	if (c < 0x80) {
	    if (c == 0)
		return FALSE;
	    i++;
	    continue;
	}
	if (c >= 0xc2 && c <= 0xdf) {
	    k = 1;
	} else if (c >= 0xe0 && c <= 0xef) {
	    k = 2;
	    if (c == 0xe0)
		lo = 0xa0;		/* no overlong forms */
	    if (c == 0xed)
		hi = 0x9f;		/* no surrogates */
	} else if (c >= 0xf0 && c <= 0xf4) {
	    k = 3;
	    if (c == 0xf0)
		lo = 0x90;
	    if (c == 0xf4)
		hi = 0x8f;
	} else {
	    return FALSE;
	}
	if (n - i <= (size_t)k)
	    return FALSE;
	if (s[i + 1] < lo || s[i + 1] > hi)
	    return FALSE;
	for (j = 2; j <= k; j++) {
	    if ((s[i + j] & 0xc0) != 0x80)
		return FALSE;
	}
	i += (size_t)k + 1;
    }
    return TRUE;
}

/*
 * Where to cut text of len bytes to at most max: not inside a character
 * of UTF-8 (a character is four bytes at most, so text that is not UTF-8
 * loses three bytes more at worst).
 */
static size_t
xpraUtf8Cut(const unsigned char *s, size_t len, size_t max)
{
    int k;

    if (len <= max)
	return len;
    for (k = 0; k < 3 && max > 0 && (s[max] & 0xc0) == 0x80; k++)
	max--;
    return max;
}

/* the character at s, of valid UTF-8; its length in *len */
static unsigned long
xpraUtf8Char(const unsigned char *s, size_t *len)
{
    if (s[0] < 0x80) {
	*len = 1;
	return s[0];
    }
    if (s[0] < 0xe0) {
	*len = 2;
	return (unsigned long)(s[0] & 0x1f) << 6 | (s[1] & 0x3f);
    }
    if (s[0] < 0xf0) {
	*len = 3;
	return (unsigned long)(s[0] & 0x0f) << 12 |
	    (unsigned long)(s[1] & 0x3f) << 6 | (s[2] & 0x3f);
    }
    *len = 4;
    return (unsigned long)(s[0] & 0x07) << 18 |
	(unsigned long)(s[1] & 0x3f) << 12 |
	(unsigned long)(s[2] & 0x3f) << 6 | (s[3] & 0x3f);
}

/* how long a character of UTF-8 starting with this byte is, 0 if none does */
static size_t
xpraUtf8Len(unsigned char c)
{
    if (c < 0x80)
	return 1;
    if (c >= 0xc2 && c <= 0xdf)
	return 2;
    if (c >= 0xe0 && c <= 0xef)
	return 3;
    return c >= 0xf0 && c <= 0xf4 ? 4 : 0;
}

/*
 * A character as UTF-8 at out, a control character (C0, DEL, C1) as a
 * space: nobody wants those in a title.  Its length, at most four bytes.
 */
static size_t
xpraPutChar(unsigned char *out, unsigned long u)
{
    if (u < 0x20 || (u >= 0x7f && u < 0xa0))
	u = ' ';
    if (u < 0x80) {
	out[0] = (unsigned char)u;
	return 1;
    }
    if (u < 0x800) {
	out[0] = (unsigned char)(0xc0 | u >> 6);
	out[1] = (unsigned char)(0x80 | (u & 0x3f));
	return 2;
    }
    if (u < 0x10000) {
	out[0] = (unsigned char)(0xe0 | u >> 12);
	out[1] = (unsigned char)(0x80 | (u >> 6 & 0x3f));
	out[2] = (unsigned char)(0x80 | (u & 0x3f));
	return 3;
    }
    out[0] = (unsigned char)(0xf0 | u >> 18);
    out[1] = (unsigned char)(0x80 | (u >> 12 & 0x3f));
    out[2] = (unsigned char)(0x80 | (u >> 6 & 0x3f));
    out[3] = (unsigned char)(0x80 | (u & 0x3f));
    return 4;
}

/*
 * A string from a window property.  The client refuses a packet with a
 * string that is not UTF-8, so text that is not valid is taken to be
 * ISO 8859-1, which any bytes are.  Control characters become spaces.
 */

static void
xpraPutText(XwBuf *b, const unsigned char *s, size_t n)
{
    unsigned char tmp[2 * XPRA_MAX_TEXT];
    size_t i, k, len = 0;

    while (n > 0 && s[n - 1] == 0)
	n--;
    /* cut where a character ends, or long UTF-8 would not be valid */
    n = xpraUtf8Cut(s, n, XPRA_MAX_TEXT);
    if (xpraValidUtf8(s, n)) {
	/* no longer than it was: a control character is one byte or two */
	for (i = 0; i < n; i += k)
	    len += xpraPutChar(tmp + len, xpraUtf8Char(s + i, &k));
    } else {
	for (i = 0; i < n; i++)
	    len += xpraPutChar(tmp + len, s[i]);
    }
    xwPutStrN(b, (const char *)tmp, len);
}

/* what is in G0 (bytes 0x21-0x7e) or G1 (0xa0-0xff) of compound text */
#define XPRA_CT_ASCII		0
#define XPRA_CT_LATIN1		1	/* the right half of ISO 8859-1 */
#define XPRA_CT_CYRILLIC	2	/* the right half of ISO 8859-5 */
#define XPRA_CT_OTHER		3	/* another set: a byte a character */
#define XPRA_CT_WIDE		4	/* a set of 94 x 94: two bytes */

/* a character of the right half of ISO 8859-5 */
static unsigned long
xpraCyrillic(unsigned char c)
{
    switch (c) {
    case 0xa0:				/* no-break space */
    case 0xad:				/* soft hyphen */
	return c;
    case 0xf0:
	return 0x2116;			/* numero sign */
    case 0xfd:
	return 0xa7;			/* section sign */
    default:
	return c + 0x360UL;		/* the letters, from U+0401 */
    }
}

/*
 * COMPOUND_TEXT, which Xt and Motif programs put in WM_NAME for a title
 * that is not ISO 8859-1: ISO 2022, where escape sequences say which
 * character set the bytes that follow are in.  Read are ISO 8859-1 (the
 * set it starts with, so text with no escape sequence is ISO 8859-1),
 * ISO 8859-5, and segments of UTF-8 (ESC % G ... ESC % @, which Xlib uses
 * for what no set has); a character of any other set is a "?" (two bytes
 * of a set of 94 x 94, as the CJK ones are).  Control characters become
 * spaces.
 */
static void
xpraPutCompoundText(XwBuf *b, const unsigned char *s, size_t n)
{
    unsigned char out[2 * XPRA_MAX_TEXT + 4];
    size_t i = 0, len = 0, k;
    int g0 = XPRA_CT_ASCII, g1 = XPRA_CT_LATIN1, set;
    Bool utf8 = FALSE;

    while (n > 0 && s[n - 1] == 0)
	n--;
    if (n > XPRA_MAX_TEXT)
	n = XPRA_MAX_TEXT;
    while (i < n && len <= 2 * XPRA_MAX_TEXT - 4) {
	unsigned char c = s[i];
	unsigned long u = '?';

	if (c == 0x1b) {
	    /* ESC, intermediate bytes (0x20-0x2f), a final byte */
	    const unsigned char *mid = s + i + 1;
	    size_t m = 0;
	    unsigned char f;

	    while (i + 1 + m < n && mid[m] >= 0x20 && mid[m] <= 0x2f)
		m++;
	    if (i + 1 + m >= n)
		break;			/* cut short */
	    f = mid[m];
	    i += 2 + m;
	    if (m == 1 && mid[0] == '%') {
		if (f == 'G' || f == '@')
		    utf8 = f == 'G';
	    } else if (utf8) {
		/* nothing but ESC % @ ends a segment of UTF-8 */
	    } else if (m == 1 && mid[0] == '(') {
		g0 = f == 'B' ? XPRA_CT_ASCII : XPRA_CT_OTHER;
	    } else if (m == 1 && mid[0] == ')') {
		g1 = XPRA_CT_OTHER;
	    } else if (m == 1 && mid[0] == '-') {
		g1 = f == 'A' ? XPRA_CT_LATIN1 : f == 'L' ? XPRA_CT_CYRILLIC :
		    XPRA_CT_OTHER;
	    } else if (mid[0] == '$' && (m == 1 || (m == 2 && mid[1] == '('))) {
		g0 = XPRA_CT_WIDE;
	    } else if (m == 2 && mid[0] == '$' && mid[1] == ')') {
		g1 = XPRA_CT_WIDE;
	    } else if (m == 2 && mid[0] == '%' && mid[1] == '/') {
		/*
		 * A segment in an encoding of its own: two bytes of length,
		 * the encoding's name up to STX, the text.  A "?" for each
		 * character, when the final byte says how long they are.
		 */
		size_t end, width = 0;

		if (f >= '1' && f <= '4')
		    width = (size_t)(f - '0');
		if (i + 2 > n)
		    break;
		end = (size_t)(s[i] & 0x7f) << 7 | (s[i + 1] & 0x7f);
		i += 2;
		end = end < n - i ? i + end : n;
		while (i < end && s[i] != 0x02)
		    i++;
		k = i < end ? end - i - 1 : 0;
		k = width ? k / width : k > 0;
		while (k-- > 0 && len < 2 * XPRA_MAX_TEXT)
		    out[len++] = '?';
		i = end;
	    }
	    continue;
	}
	if (utf8) {
	    k = xpraUtf8Len(c);
	    if (k == 1)
		u = c;
	    else if (k && k <= n - i && xpraValidUtf8(s + i, k))
		u = xpraUtf8Char(s + i, &k);
	    else
		k = 1;			/* not UTF-8: a "?" */
	    i += k;
	} else if (c == 0x9b) {
	    /* CSI: which way the text goes, left out */
	    for (i++; i < n && s[i] >= 0x20 && s[i] <= 0x3f; i++)
		;
	    i++;
	    continue;
	} else if (c <= 0x20 || c == 0x7f || (c >= 0x80 && c < 0xa0)) {
	    u = c;			/* a space, or a control character */
	    i++;
	} else {
	    set = c < 0x80 ? g0 : g1;
	    i++;
	    if (set == XPRA_CT_ASCII || set == XPRA_CT_LATIN1)
		u = c;
	    else if (set == XPRA_CT_CYRILLIC)
		u = xpraCyrillic(c);
	    else if (set == XPRA_CT_WIDE && i < n &&
		     (s[i] & 0x80) == (c & 0x80) &&
		     (s[i] & 0x7f) > 0x20 && (s[i] & 0x7f) < 0x7f)
		i++;			/* the second byte of the character */
	}
	len += xpraPutChar(out + len, u);
    }
    xwPutStrN(b, (const char *)out, len);
}


/****************************************************************************/
/* windows */

static WindowPtr
xpraLookup(XID xid)
{
    return (WindowPtr)LookupIDByType(xid, RT_WINDOW);
}

static PropertyPtr
xpraProp(WindowPtr pWin, Atom name)
{
    PropertyPtr p;

    for (p = wUserProps(pWin); p; p = p->next) {
	if (p->propertyName == name)
	    return p;
    }
    return NULL;
}

/* the items of a property of 32 bit values */
static CARD32 *
xpraProp32(WindowPtr pWin, Atom name, long *count)
{
    PropertyPtr p = xpraProp(pWin, name);

    if (!p || p->format != 32 || p->size < 1 || !p->data) {
	*count = 0;
	return NULL;
    }
    *count = p->size;
    return (CARD32 *)p->data;
}

/* a window the client has been told of: one not sent has no wid for it */
static XpraWin *
xpraFindWin(int wid)
{
    XpraWin *win;

    if (wid <= 0)
	return NULL;
    for (win = xpraWins; win; win = win->next) {
	if (win->wid == wid && win->sent)
	    return win;
    }
    return NULL;
}

static XpraWin *
xpraFindXid(XID xid)
{
    XpraWin *win;

    for (win = xpraWins; win; win = win->next) {
	if (win->xid == xid)
	    return win;
    }
    return NULL;
}

/* the child of the root that holds a window */
static WindowPtr
xpraTopLevel(WindowPtr pWin)
{
    while (pWin->parent && pWin->parent->parent)
	pWin = pWin->parent;
    return pWin;
}

/*
 * A window manager puts an application's window inside a frame of its own
 * and marks the application's with WM_STATE; it is the application's
 * window that is shared, not the frame.
 */

static WindowPtr
xpraFindState(WindowPtr pWin, int depth)
{
    WindowPtr pChild, pFound;

    for (pChild = pWin->firstChild; pChild; pChild = pChild->nextSib) {
	if (!pChild->viewable)
	    continue;
	if (xpraProp(pChild, atomWM_STATE))
	    return pChild;
	if (depth > 0 && (pFound = xpraFindState(pChild, depth - 1)))
	    return pFound;
    }
    return NULL;
}

static WindowPtr
xpraAppWindow(WindowPtr pTop)
{
    WindowPtr pApp;

    if (pTop->overrideRedirect || xpraProp(pTop, atomWM_STATE))
	return pTop;
    pApp = xpraFindState(pTop, 3);
    return pApp ? pApp : pTop;
}

/* the same search as xpraFindState, viewable or not */
static WindowPtr
xpraFindStateAny(WindowPtr pWin, int depth)
{
    WindowPtr pChild, pFound;

    for (pChild = pWin->firstChild; pChild; pChild = pChild->nextSib) {
	if (xpraProp(pChild, atomWM_STATE))
	    return pChild;
	if (depth > 0 && (pFound = xpraFindStateAny(pChild, depth - 1)))
	    return pFound;
    }
    return NULL;
}

/* is a window manager running? */
static ClientPtr
xpraWMClient(void)
{
    WindowPtr pRoot = WindowTable[0];
    OtherClients *oc;

    for (oc = wOtherClients(pRoot); oc; oc = oc->next) {
	if (oc->mask & SubstructureRedirectMask)
	    return clients[CLIENT_ID(oc->resource)];
    }
    return NULL;
}

/*
 * The window shared for a top level, or NULL if there is none: viewable,
 * at least 2x2 (not the 1x1 windows toolkits keep for themselves) and not
 * wholly off the screen.  Under a window manager, an application's top
 * level (popups aside) is marked with WM_STATE, or has a window that is:
 * one that has neither is a frame the window manager has mapped before the
 * application's window in it, or a window of the window manager's own -
 * no application's.  Nothing is changed: information requests ask this
 * too.
 */
static WindowPtr
xpraShareable(WindowPtr pTop)
{
    WindowPtr pApp;
    int x, y, w, h;

    if (!pTop->viewable)
	return NULL;
    pApp = xpraAppWindow(pTop);
    if (pApp == pTop && !pTop->overrideRedirect &&
	!xpraProp(pTop, atomWM_STATE) && xpraWMClient())
	return NULL;
    x = pApp->drawable.x;
    y = pApp->drawable.y;
    w = pApp->drawable.width;
    h = pApp->drawable.height;
    if (w < 2 || h < 2 || x >= rfbScreen.width || y >= rfbScreen.height ||
	x + w <= 0 || y + h <= 0)
	return NULL;
    /* the server's own windows belong to no application */
    if (CLIENT_ID(pApp->drawable.id) == 0)
	return NULL;
    return pApp;
}

/*
 * A window of an application under a top level that is not viewable but
 * that the window manager has (WM_STATE Normal or Iconic): minimised, or
 * on another workspace.
 */
static WindowPtr
xpraHidden(WindowPtr pTop)
{
    WindowPtr pWin = xpraProp(pTop, atomWM_STATE) ? pTop :
	xpraFindStateAny(pTop, 3);
    CARD32 *v;
    long n;

    if (!pWin || pWin->viewable || CLIENT_ID(pWin->drawable.id) == 0)
	return NULL;
    v = xpraProp32(pWin, atomWM_STATE, &n);
    if (!v || (v[0] != XPRA_NORMAL_STATE && v[0] != XPRA_ICONIC_STATE))
	return NULL;
    return pWin;
}

static unsigned long
xpraHash(unsigned long h, const void *data, size_t n)
{
    const unsigned char *p = (const unsigned char *)data;

    while (n--)
	h = (h ^ *p++) * 16777619UL;
    return h;
}


/****************************************************************************/
/* applications */

/* the flags of application i: reset when the slot holds another id */
static XpraAppUi *
xpraUiOf(int i)
{
    if (xpraUi[i].id != xpraApps[i].id) {
	xpraUi[i].id = xpraApps[i].id;
	xpraUi[i].chosen = xpraUi[i].helper = FALSE;
    }
    return &xpraUi[i];
}

/* the application a window belongs to (its creator), NULL if not known */
static XpraApp *
xpraAppAt(WindowPtr pWin)
{
    int i = CLIENT_ID(pWin->drawable.id);

    if (i <= 0 || i >= MAXCLIENTS || !xpraApps[i].id)
	return NULL;
    return &xpraApps[i];
}

/*
 * The same, for a window about to be listed or shown: one whose connection
 * was not seen gets an application now, with nothing known of it.  The
 * server's own windows belong to none.
 */
static XpraApp *
xpraAppOf(WindowPtr pWin)
{
    int i = CLIENT_ID(pWin->drawable.id);
    XpraApp *app;

    if (i <= 0 || i >= MAXCLIENTS)
	return NULL;
    app = &xpraApps[i];
    if (!app->id) {
	memset(app, 0, sizeof(*app));
	app->id = xpraCore->newAppId();
	app->uid = -1;
    }
    return app;
}

/* are an application's windows sent to the UI client */
static Bool
xpraChosenApp(XpraApp *app)
{
    return xpraAllChosen || (app && (xpraUiOf(app - xpraApps)->chosen ||
				     xpraUiOf(app - xpraApps)->helper));
}

/*
 * Is the connection with this client index an application with windows
 * (listed), now: a scan marks one listed, but a window can be newer than
 * the last scan - mapped, and the selection taken, in one go.  It is
 * looked for here then, as xpraGather does.
 */
static Bool
xpraListedNow(int i)
{
    XpraApp *app;
    WindowPtr pTop, pWin;

    if (i <= 0 || i >= MAXCLIENTS || !xpraApps[i].id)
	return FALSE;
    app = &xpraApps[i];
    for (pTop = WindowTable[0]->firstChild; pTop && !app->listed;
	 pTop = pTop->nextSib) {
	if ((pWin = xpraShareable(pTop)) && CLIENT_ID(pWin->drawable.id) == i)
	    app->listed = TRUE;
	else if ((pWin = xpraHidden(pTop)) && CLIENT_ID(pWin->drawable.id) == i)
	    app->listed = TRUE;
    }
    return app->listed;
}

static void
xpraHostName(char *host, size_t size)
{
    host[0] = '\0';
    gethostname(host, size - 1);
    host[size - 1] = '\0';
}

/* does a window say it is from this machine (or say nothing) */
static Bool
xpraLocalMachine(WindowPtr pWin)
{
    PropertyPtr p = xpraProp(pWin, XA_WM_CLIENT_MACHINE);
    char host[256];
    size_t n;

    if (!p || p->format != 8 || !p->data || p->size <= 0)
	return TRUE;
    n = (size_t)p->size;
    while (n > 0 && ((char *)p->data)[n - 1] == '\0')
	n--;
    xpraHostName(host, sizeof(host));
    return (n == strlen(host) && strncasecmp((char *)p->data, host, n) == 0) ||
	(n == 9 && strncasecmp((char *)p->data, "localhost", 9) == 0);
}

/*
 * The process a window's application is: the one at the other end of its
 * connection, else (a TCP connection) the window's _NET_WM_PID if the
 * window is from this machine.  0 if not known.
 */
static int
xpraWindowPid(XpraApp *app, WindowPtr pWin)
{
    CARD32 *v;
    long n;

    if (app && app->pid > 0)
	return app->pid;
    if (!pWin)
	return 0;
    v = xpraProp32(pWin, atomNET_WM_PID, &n);
    if (v && v[0] > 0 && v[0] < 0x7fffffff && xpraLocalMachine(pWin))
	return (int)v[0];
    return 0;
}

/* a new UI client, or none: nothing is chosen (or everything is) */
static void
xpraChooseNone(Bool all)
{
    memset(xpraUi, 0, sizeof(xpraUi));
    xpraAllChosen = all;
}

/* changes when anything xpraPutMetadata reads does */
static unsigned long
xpraMetaHash(WindowPtr pApp)
{
    static Atom *const names[] = {
	&atomNET_WM_NAME, &atomNET_WM_WINDOW_TYPE, &atomNET_WM_PID
    };
    static const Atom fixed[] = {
	XA_WM_NAME, XA_WM_CLASS, XA_WM_NORMAL_HINTS, XA_WM_TRANSIENT_FOR,
	XA_WM_CLIENT_MACHINE
    };
#define N_FIXED (sizeof(fixed) / sizeof(fixed[0]))
    unsigned long h = 2166136261UL;
    PropertyPtr p;
    unsigned int i;
    XpraApp *app = xpraAppOf(pApp);
    int who[2];

    for (i = 0; i < sizeof(names) / sizeof(names[0]) + N_FIXED; i++) {
	Atom a = i < N_FIXED ? fixed[i] : *names[i - N_FIXED];

	p = xpraProp(pApp, a);
	if (p && p->data && p->size > 0 && p->size < 65536)
	    h = xpraHash(h, p->data, (size_t)p->size * (p->format / 8));
	h = xpraHash(h, &i, sizeof(i));
    }
    /* the metadata names the application, and its pid */
    who[0] = app ? app->id : 0;
    who[1] = app ? app->pid : 0;
    return xpraHash(h, who, sizeof(who));
}

/*
 * What a popup is placed against: the window it names, or the top-most
 * shared window it lies over, or the one with the focus.  Its own
 * application's windows come first: one it lies over, the one with the
 * focus, the top-most; only if it has none, any other's.
 */

static XpraWin *
xpraParentOf(XpraWin *win, WindowPtr pApp)
{
    XpraWin *other, *ownFocus = NULL, *ownTop = NULL;
    XpraWin *anyOver = NULL, *anyFocus = NULL;
    WindowPtr pOther, pSib;
    CARD32 *v;
    long n;

    v = xpraProp32(pApp, XA_WM_TRANSIENT_FOR, &n);
    if (v && (pOther = xpraLookup(v[0]))) {
	for (other = xpraWins; other; other = other->next) {
	    WindowPtr pShared = xpraLookup(other->xid);

	    if (other != win && other->sent && pShared &&
		(pShared == pOther || xpraTopLevel(pShared) == xpraTopLevel(pOther)))
		return other;
	}
    }
    if (!win->or)
	return NULL;

    /* from the top of the stack down: the first one under the popup */
    for (pSib = WindowTable[0]->firstChild; pSib; pSib = pSib->nextSib) {
	Bool over;

	if (!pSib->viewable)
	    continue;
	other = xpraFindXid(xpraAppWindow(pSib)->drawable.id);
	if (!other || other == win || !other->sent)
	    continue;
	over = win->x < other->x + other->w && win->x + win->w > other->x &&
	    win->y < other->y + other->h && win->y + win->h > other->y;
	if (other->app == win->app) {
	    if (over)
		return other;
	    if (!ownFocus && other->wid == xpraFocusWid)
		ownFocus = other;
	    if (!ownTop && !other->or)
		ownTop = other;
	} else {
	    if (over && !anyOver)
		anyOver = other;
	    if (!anyFocus && other->wid == xpraFocusWid)
		anyFocus = other;
	}
    }
    if (ownFocus)
	return ownFocus;
    if (ownTop)
	return ownTop;
    return anyOver ? anyOver : anyFocus;
}

/*
 * A window's title, "" if it has none: _NET_WM_NAME (UTF-8), else
 * WM_NAME, in the type it says - STRING (ISO 8859-1, if often UTF-8 in
 * fact) or COMPOUND_TEXT.
 */
static void
xpraPutTitle(XwBuf *b, WindowPtr pWin)
{
    PropertyPtr p = xpraProp(pWin, atomNET_WM_NAME);

    if (!p || p->format != 8)
	p = xpraProp(pWin, XA_WM_NAME);
    if (!p || p->format != 8 || !p->data || p->size <= 0)
	xwPutStr(b, "");
    else if (p->type == atomCOMPOUND_TEXT)
	xpraPutCompoundText(b, (unsigned char *)p->data, (size_t)p->size);
    else
	xpraPutText(b, (unsigned char *)p->data, (size_t)p->size);
}

/* WM_CLASS, if the window has one */
static PropertyPtr
xpraClassProp(WindowPtr pWin)
{
    PropertyPtr p = xpraProp(pWin, XA_WM_CLASS);

    return p && p->format == 8 && p->data && p->size > 1 ? p : NULL;
}

/* [instance, class] */
static void
xpraPutClass(XwBuf *b, PropertyPtr p)
{
    const unsigned char *s = (unsigned char *)p->data;
    size_t len = (size_t)p->size, first = 0;

    while (first < len && s[first])
	first++;
    xwListOpen(b);
    xpraPutText(b, s, first);
    if (first + 1 < len)
	xpraPutText(b, s + first + 1, len - first - 1);
    else
	xwPutStr(b, "");
    xwClose(b);
}

/* the machine a window's application runs on: this one if it does not say */
static void
xpraPutMachine(XwBuf *b, WindowPtr pWin)
{
    PropertyPtr p = pWin ? xpraProp(pWin, XA_WM_CLIENT_MACHINE) : NULL;
    char host[256];

    if (p && p->format == 8 && p->data && p->size > 0) {
	xpraPutText(b, (unsigned char *)p->data, (size_t)p->size);
    } else {
	xpraHostName(host, sizeof(host));
	xpraPutText(b, (unsigned char *)host, strlen(host));
    }
}

/*
 * A window's types from _NET_WM_WINDOW_TYPE, at most 8: when it gives
 * none, NORMAL, or DIALOG for a transient that is not a popup.
 */
static int
xpraWindowTypes(WindowPtr pWin, Bool or, Atom *types)
{
    CARD32 *v;
    long n, i;
    int k = 0;

    v = xpraProp32(pWin, atomNET_WM_WINDOW_TYPE, &n);
    for (i = 0; v && i < n && i < 8; i++) {
	char *name = NameForAtom(v[i]);

	if (name && strncmp(name, "_NET_WM_WINDOW_TYPE_", 20) == 0 && name[20])
	    types[k++] = v[i];
    }
    if (k == 0)
	types[k++] = xpraProp(pWin, XA_WM_TRANSIENT_FOR) && !or ?
	    atomTYPE_DIALOG : atomTYPE_NORMAL;
    return k;
}

/* the dictionary describing a window */
static void
xpraPutMetadata(XwBuf *b, XpraWin *win, WindowPtr pApp)
{
    PropertyPtr p;
    CARD32 *v;
    long n;
    XpraWin *parent;
    XpraApp *app = xpraAppOf(pApp);
    int maxw = rfbScreen.width, maxh = rfbScreen.height;
    Atom types[8];
    int i, nTypes, pid;

    xwDictOpen(b);
    xwKeyInt(b, "xid", (long long)win->xid);

    xwPutStr(b, "title");
    xpraPutTitle(b, pApp);

    if ((p = xpraClassProp(pApp))) {
	xwPutStr(b, "class-instance");
	xpraPutClass(b, p);
    }

    xwPutStr(b, "window-type");
    xwListOpen(b);
    nTypes = xpraWindowTypes(pApp, win->or, types);
    for (i = 0; i < nTypes; i++)
	xwPutStr(b, NameForAtom(types[i]) + 20);
    xwClose(b);

    if (win->or)
	xwKeyBool(b, "override-redirect", 1);
    else if (!win->sent && win->haveClientPos)
	/* back from away, to where the client had it (xpraClientPosition) */
	xwKeyBool(b, "set-initial-position", 1);

    /* who made it: its application, the process (what stock xpra means) */
    if (app)
	xwKeyInt(b, "tightvnc.app", app->id);
    pid = xpraWindowPid(app, pApp);
    if (pid > 0)
	xwKeyInt(b, "pid", pid);
    v = xpraProp32(pApp, atomNET_WM_PID, &n);
    if (v)
	xwKeyInt(b, "wm-pid", (long long)v[0]);

    /* the machine the application runs on: clients put it in the title */
    xwPutStr(b, "client-machine");
    xpraPutMachine(b, pApp);

    parent = xpraParentOf(win, pApp);
    win->parentWid = parent ? parent->wid : 0;
    if (parent) {
	xwKeyInt(b, "transient-for", parent->wid);
	if (win->or) {
	    /* where it is, measured from the window it belongs to */
	    xwKeyInt(b, "parent", parent->wid);
	    xwKeyPair(b, "relative-position", win->x - parent->x,
		      win->y - parent->y);
	}
    }

    /*
     * WM_NORMAL_HINTS: flags, four obsolete fields, minimum, maximum,
     * increment, two aspect ratios, base, gravity.  A window larger than
     * the screen could not be seen whole, so the screen is the most.
     */
    xwPutStr(b, "size-constraints");
    xwDictOpen(b);
    v = xpraProp32(pApp, XA_WM_NORMAL_HINTS, &n);
    if (v && n >= 15) {
	CARD32 flags = v[0];

	if ((flags & 16) && v[5] < 32768 && v[6] < 32768)
	    xwKeyPair(b, "minimum-size", v[5], v[6]);
	if ((flags & 32) && v[7] > 0 && v[8] > 0) {
	    if ((int)v[7] > 0 && (int)v[7] < maxw)
		maxw = (int)v[7];
	    if ((int)v[8] > 0 && (int)v[8] < maxh)
		maxh = (int)v[8];
	}
	if ((flags & 64) && v[9] > 0 && v[10] > 0 && v[9] < 32768 &&
	    v[10] < 32768)
	    xwKeyPair(b, "increment", v[9], v[10]);
	if ((flags & 256) && n >= 17 && v[15] < 32768 && v[16] < 32768)
	    xwKeyPair(b, "base-size", v[15], v[16]);
	if ((flags & 512) && n >= 18 && v[17] <= 10)
	    xwKeyInt(b, "gravity", v[17]);
    }
    xwKeyPair(b, "maximum-size", maxw, maxh);
    xwClose(b);

    xwClose(b);
}

/*
 * Where the client should put a window: where it is on the screen, or for
 * a popup, as far from the window it belongs to as on the screen.  A
 * window that comes back from away (xpraAway: another page or desk of the
 * window manager, minimised) goes where the client last had it: the client
 * is never told of a shown window's moves on the screen here, so where it
 * has one is the user's, as it would have stayed had it not gone away.
 */
static void
xpraClientPosition(XpraWin *win, int *px, int *py)
{
    XpraWin *parent = win->or ? xpraFindWin(win->parentWid) : NULL;

    *px = win->x;
    *py = win->y;
    if (!win->or && win->haveClientPos) {
	*px = win->cx;
	*py = win->cy;
    } else if (parent && parent->haveClientPos) {
	*px = parent->cx + (win->x - parent->x);
	*py = parent->cy + (win->y - parent->y);
    }
}

static void
xpraAnnounce(XpraClient *c, XpraWin *win, WindowPtr pApp)
{
    XwBuf meta;
    int x, y;

    /* the metadata first: it finds the window a popup belongs to */
    xwBufInit(&meta);
    xpraPutMetadata(&meta, win, pApp);
    xpraClientPosition(win, &x, &y);

    xpraBegin(win->or ? "new-override-redirect" : "new-window");
    xwPutInt(&xpraPkt, win->wid);
    xwPutInt(&xpraPkt, x);
    xwPutInt(&xpraPkt, y);
    xwPutInt(&xpraPkt, win->w);
    xwPutInt(&xpraPkt, win->h);
    xwBufAppend(&xpraPkt, meta.data, meta.len);
    if (meta.failed)
	xpraPkt.failed = 1;
    xwBufFree(&meta);
    xwDictOpen(&xpraPkt);		/* no client properties */
    xwClose(&xpraPkt);
    xpraSend(c);

    win->sent = TRUE;
    win->refresh = TRUE;
    win->cw = win->w;
    win->ch = win->h;
    win->metaHash = xpraMetaHash(pApp);
    if (win->or) {
	/* the client shows a popup at once, where it was told to */
	win->mapped = TRUE;
	win->cx = x;
	win->cy = y;
	win->haveClientPos = TRUE;
    }
}

static void
xpraForget(XpraWin *win)
{
    XpraWin **prev;

    if (win->sent && xpraUI) {
	xpraBegin("lost-window");
	xwPutInt(&xpraPkt, win->wid);
	xpraSend(xpraUI);
    }
    if (xpraFocusWid == win->wid)
	xpraFocusWid = 0;
    for (prev = &xpraWins; *prev; prev = &(*prev)->next) {
	if (*prev == win) {
	    *prev = win->next;
	    break;
	}
    }
    free(win);
}

static void
xpraForgetAll(void)
{
    while (xpraWins)
	xpraForget(xpraWins);
}

/*
 * A window sent whose application is no longer chosen: the client is told
 * it has gone, we keep following it.  If it is chosen again it comes with
 * a new wid.
 */
static void
xpraUnsend(XpraWin *win)
{
    if (xpraUI) {
	xpraBegin("lost-window");
	xwPutInt(&xpraPkt, win->wid);
	xpraSend(xpraUI);
    }
    if (xpraFocusWid == win->wid)
	xpraFocusWid = 0;
    win->wid = 0;
    win->sent = FALSE;
    win->mapped = FALSE;
    win->refresh = FALSE;
    win->haveClientPos = FALSE;
    win->cx = win->cy = win->cw = win->ch = 0;
    win->quietUntil = 0;
    win->metaHash = 0;
    win->parentWid = 0;
}

/*
 * A window sent that is no longer on the screen but still there: on
 * another page of the window manager (moved off the screen), on another
 * desk or minimised (unmapped).  The client is told it has gone, as for
 * xpraUnsend, but where the client had it is kept, for when it comes back
 * with a new wid (xpraClientPosition).  One that is not sent is left be.
 */
static void
xpraAway(XpraWin *win)
{
    Bool have = win->haveClientPos;
    int cx = win->cx, cy = win->cy;

    if (win->sent)
	xpraUnsend(win);
    win->haveClientPos = have;
    win->cx = cx;
    win->cy = cy;
}

/* the rectangle a top level window takes up, border included */
static void
xpraOuterBox(WindowPtr pTop, BoxPtr box)
{
    int bw = wBorderWidth(pTop);

    box->x1 = pTop->drawable.x - bw;
    box->y1 = pTop->drawable.y - bw;
    box->x2 = pTop->drawable.x + pTop->drawable.width + bw;
    box->y2 = pTop->drawable.y + pTop->drawable.height + bw;
}

/* does a window count for placement: mapped, not a popup, not pSelf */
static Bool
xpraPlaced(WindowPtr pTop, WindowPtr pSelf)
{
    return pTop != pSelf && pTop->viewable && !pTop->overrideRedirect &&
	pTop->drawable.width >= 2 && pTop->drawable.height >= 2;
}

/* is this part of the screen clear of the other windows? */
static Bool
xpraBoxFree(BoxPtr box, WindowPtr pSelf)
{
    WindowPtr pSib;
    BoxRec other;

    if (box->x1 < 0 || box->y1 < 0 || box->x2 > rfbScreen.width ||
	box->y2 > rfbScreen.height)
	return FALSE;
    for (pSib = WindowTable[0]->firstChild; pSib; pSib = pSib->nextSib) {
	if (!xpraPlaced(pSib, pSelf))
	    continue;
	xpraOuterBox(pSib, &other);
	if (box->x1 < other.x2 && box->x2 > other.x1 &&
	    box->y1 < other.y2 && box->y2 > other.y1)
	    return FALSE;
    }
    return TRUE;
}

#define XPRA_PLACE_GAP	4

/*
 * Without a window manager: move a window that lies over another, or
 * partly off the screen, to where it is clear.  The places tried are the
 * top left corner and beside and below each of the other windows; the one
 * nearest the top, then nearest the left, is taken.  If the window fits
 * nowhere it stays where it is.
 */

static void
xpraPlace(WindowPtr pTop)
{
    WindowPtr pSib;
    BoxRec box, other;
    int w, h, i, bestX = -1, bestY = -1;
    XID vlist[2];

    xpraOuterBox(pTop, &box);
    if (xpraBoxFree(&box, pTop))
	return;
    w = box.x2 - box.x1;
    h = box.y2 - box.y1;
    if (w > rfbScreen.width || h > rfbScreen.height)
	return;

    for (pSib = NULL;;) {
	int cand[4][2], n = 0;

	if (!pSib) {
	    cand[n][0] = 0;
	    cand[n++][1] = 0;
	} else if (xpraPlaced(pSib, pTop)) {
	    xpraOuterBox(pSib, &other);
	    cand[n][0] = other.x2 + XPRA_PLACE_GAP;
	    cand[n++][1] = other.y1;
	    cand[n][0] = other.x1;
	    cand[n++][1] = other.y2 + XPRA_PLACE_GAP;
	    cand[n][0] = other.x2 + XPRA_PLACE_GAP;
	    cand[n++][1] = 0;
	    cand[n][0] = 0;
	    cand[n++][1] = other.y2 + XPRA_PLACE_GAP;
	}
	for (i = 0; i < n; i++) {
	    int x = cand[i][0], y = cand[i][1];

	    if (bestX >= 0 && (y > bestY || (y == bestY && x >= bestX)))
		continue;
	    box.x1 = x;
	    box.y1 = y;
	    box.x2 = x + w;
	    box.y2 = y + h;
	    if (xpraBoxFree(&box, pTop)) {
		bestX = x;
		bestY = y;
	    }
	}
	pSib = pSib ? pSib->nextSib : WindowTable[0]->firstChild;
	if (!pSib)
	    break;
    }
    if (bestX < 0)
	return;
    vlist[0] = (XID)bestX;
    vlist[1] = (XID)bestY;
    ConfigureWindow(pTop, CWX | CWY, vlist, serverClient);
}

/****************************************************************************/
/* what the applications have */

/* a window's types, to the distinct ones of its application */
static void
xpraAddTypes(XpraAppInfo *in, WindowPtr pWin)
{
    Atom types[8];
    int n = xpraWindowTypes(pWin, FALSE, types), i, j;

    for (i = 0; i < n; i++) {
	for (j = 0; j < in->nTypes && in->types[j] != types[i]; j++)
	    ;
	if (j == in->nTypes && in->nTypes < XPRA_MAX_TYPES)
	    in->types[in->nTypes++] = types[i];
    }
}

/*
 * A window of an application: the main window is the first (by XID) of
 * the best rank there is - 0 one that could be shown, not a popup or
 * transient; 1 any that could be shown; 2 a hidden one.
 */
static void
xpraConsider(XpraAppInfo *in, WindowPtr pWin, int rank)
{
    if (!in->pMain || rank < in->mainRank ||
	(rank == in->mainRank && pWin->drawable.id < in->pMain->drawable.id)) {
	in->pMain = pWin;
	in->mainRank = rank;
    }
    if (xpraClassProp(pWin) &&
	(!in->pClass || pWin->drawable.id < in->pClass->drawable.id))
	in->pClass = pWin;
}

/*
 * Is a window transient for a window of an application chosen by the UI
 * client (or for the top level one is in): then its application helps
 * that one (a file chooser, a plug-in's dialog) and is shown with it.
 * Chosen directly: one helper does not bring in another.
 */
static Bool
xpraTransientForChosen(WindowPtr pWin)
{
    CARD32 *v;
    long n;
    WindowPtr pFor;
    XpraApp *app;

    v = xpraProp32(pWin, XA_WM_TRANSIENT_FOR, &n);
    if (!v || !(pFor = xpraLookup(v[0])) || !pFor->parent)
	return FALSE;
    if ((app = xpraAppAt(pFor)) && xpraUiOf(app - xpraApps)->chosen)
	return TRUE;
    app = xpraAppAt(xpraAppWindow(xpraTopLevel(pFor)));
    return app && xpraUiOf(app - xpraApps)->chosen;
}

/*
 * What the applications have: the windows that could be shown
 * (xpraShareable), the hidden ones (xpraHidden).  An application with
 * either is listed from then on, until its connection closes.  This fills
 * in xpraInfo, and the hashes of what a list of the applications would
 * say: xpraAppsKey changes when one comes or goes or what is chosen
 * changes, xpraAppsHash when anything in the list does.  It moves nothing
 * and makes no records: information requests walk this too.
 */
static void
xpraGather(void)
{
    WindowPtr pTop, pWin;
    XpraApp *app;
    XpraAppInfo *in;
    unsigned long shown = 0, hidden = 0, h;
    int i;

    memset(xpraInfo, 0, sizeof(xpraInfo));
    for (pTop = WindowTable[0]->firstChild; pTop; pTop = pTop->nextSib) {
	if ((pWin = xpraShareable(pTop)) && (app = xpraAppOf(pWin))) {
	    Bool or = pTop->overrideRedirect;
	    Bool transient = xpraProp(pWin, XA_WM_TRANSIENT_FOR) != NULL;
	    unsigned long item[5];

	    in = &xpraInfo[CLIENT_ID(pWin->drawable.id)];
	    app->listed = TRUE;
	    if (!or) {
		in->windows++;
		xpraAddTypes(in, pWin);
	    }
	    xpraConsider(in, pWin, !or && !transient ? 0 : 1);
	    if (!xpraAllChosen && !xpraUiOf(app - xpraApps)->chosen &&
		xpraTransientForChosen(pWin))
		in->helper = TRUE;
	    /* added up, so that the order of the windows does not count */
	    item[0] = pWin->drawable.id;
	    item[1] = (unsigned long)app->id;
	    item[2] = or;
	    item[3] = transient;
	    item[4] = xpraMetaHash(pWin);
	    shown += xpraHash(2166136261UL, item, sizeof(item));
	}
	if ((pWin = xpraHidden(pTop)) && (app = xpraAppOf(pWin))) {
	    unsigned long item[3];

	    in = &xpraInfo[CLIENT_ID(pWin->drawable.id)];
	    app->listed = TRUE;
	    in->hidden++;
	    xpraAddTypes(in, pWin);
	    xpraConsider(in, pWin, 2);
	    item[0] = pWin->drawable.id;
	    item[1] = (unsigned long)app->id;
	    item[2] = xpraMetaHash(pWin);
	    hidden += xpraHash(2166136261UL, item, sizeof(item));
	}
    }

    h = xpraHash(2166136261UL, &xpraAllChosen, sizeof(xpraAllChosen));
    for (i = 1; i < MAXCLIENTS; i++) {
	int item[3];

	app = &xpraApps[i];
	if (!app->id || !app->listed)
	    continue;
	item[0] = app->id;
	item[1] = xpraUiOf(i)->chosen;
	item[2] = xpraAllChosen || xpraUiOf(i)->chosen || xpraInfo[i].helper;
	h = xpraHash(h, item, sizeof(item));
    }
    xpraAppsKey = h;
    h = xpraHash(h, &shown, sizeof(shown));
    xpraAppsHash = xpraHash(h, &hidden, sizeof(hidden));
}

/* one application, as a dictionary: from what xpraGather found */
static void
xpraPutApp(XwBuf *b, int i, Bool info)
{
    XpraApp *app = &xpraApps[i];
    XpraAppInfo *in = &xpraInfo[i];
    Bool shown = xpraAllChosen || xpraUiOf(i)->chosen || in->helper;
    int k;

    xwDictOpen(b);
    xwKeyInt(b, "id", app->id);
    xwKeyInt(b, "pid", xpraWindowPid(app, in->pMain));
    xwPutStr(b, "command");
    xpraPutText(b, (unsigned char *)app->command, strlen(app->command));
    if (in->pClass) {
	xwPutStr(b, "class-instance");
	xpraPutClass(b, xpraClassProp(in->pClass));
    }
    xwPutStr(b, "title");
    if (in->pMain)
	xpraPutTitle(b, in->pMain);
    else
	xwPutStr(b, "");
    xwKeyInt(b, "windows", in->windows);
    xwKeyInt(b, "hidden", in->hidden);
    xwPutStr(b, "window-types");
    xwListOpen(b);
    for (k = 0; k < in->nTypes; k++)
	xwPutStr(b, NameForAtom(in->types[k]) + 20);
    xwClose(b);
    xwPutStr(b, "client-machine");
    xpraPutMachine(b, in->pMain);
    if (info) {
	/* the one asking chooses nothing; what the UI client is sent */
	xwKeyBool(b, "selected", 0);
	xwKeyBool(b, "relayed", xpraUI && !xpraUI->dead && !xpraUI->closing &&
		  shown);
    } else {
	xwKeyBool(b, "selected", shown);
    }
    xwClose(b);
}

/* the applications listed, as a list by id */
static void
xpraPutApps(XwBuf *b, Bool info)
{
    int order[MAXCLIENTS], n = 0, i, j;

    for (i = 1; i < MAXCLIENTS; i++) {
	if (!xpraApps[i].id || !xpraApps[i].listed)
	    continue;
	for (j = n; j > 0 && xpraApps[order[j - 1]].id > xpraApps[i].id; j--)
	    order[j] = order[j - 1];
	order[j] = i;
	n++;
    }
    xwListOpen(b);
    for (j = 0; j < n && j < XPRA_MAX_APPS; j++)
	xpraPutApp(b, order[j], info);
    xwClose(b);
}

/*
 * The list of applications to a UI client that chooses them: after its
 * startup-complete, then whenever it changes - at once when an
 * application comes or goes or what is chosen changes, for titles and
 * numbers of windows once in XPRA_IDLE_MS at most.  Never to a client
 * that is behind with its output: when it has caught up.  From what the
 * last xpraGather found.
 */
static void
xpraSendApps(XpraClient *c, Bool first)
{
    CARD32 now = GetTimeInMillis();

    if (!c->apps || c->dead || c->closing)
	return;
    if (!first) {
	if (!c->appsSent)
	    return;
	if (xpraAppsKey == c->appsKey && (xpraAppsHash == c->appsHash ||
					  (int)(now - c->appsTime) < XPRA_IDLE_MS))
	    return;
	if (c->out.len - c->outPos > XPRA_BAND_BYTES)
	    return;
    }
    xpraBegin("applications");
    xpraPutApps(&xpraPkt, FALSE);
    xpraSend(c);
    c->appsSent = TRUE;
    c->appsKey = xpraAppsKey;
    c->appsHash = xpraAppsHash;
    c->appsTime = now;
}

/*
 * Compare the top level windows with what the client has been told:
 * announce the new ones, take back the ones that have gone, report
 * changes of size, place and title.  Every window that could be shown has
 * a record; only those of the applications chosen are sent.
 */

static void
xpraScan(void)
{
    XpraClient *c = xpraUI;
    WindowPtr pTop, pApp;
    XpraWin *win, *next;
    CARD32 now = GetTimeInMillis();
    Bool bare = xpraWMClient() == NULL;
    int i;

    if (!c || c->dead)
	return;

    /*
     * A new window, or a new size: it may be in the way of another.  Chosen
     * or not: a window is placed once, not again at every scan.
     */
    for (pTop = WindowTable[0]->lastChild; bare && pTop; pTop = pTop->prevSib) {
	XpraApp *app;

	if (!xpraPlaced(pTop, NULL))
	    continue;
	pApp = xpraAppWindow(pTop);
	win = xpraFindXid(pApp->drawable.id);
	app = xpraAppAt(pApp);
	if (!win || !app || win->app != app->id ||
	    (int)pApp->drawable.width != win->w ||
	    (int)pApp->drawable.height != win->h)
	    xpraPlace(pTop);
    }

    /* who is listed, and who is a helper */
    xpraGather();
    for (i = 0; i < MAXCLIENTS; i++)
	xpraUiOf(i)->helper = xpraApps[i].id && xpraInfo[i].helper;

    for (win = xpraWins; win; win = win->next)
	win->seen = FALSE;

    /* from the bottom up, so that a popup comes after what it is over */
    for (pTop = WindowTable[0]->lastChild; pTop; pTop = pTop->prevSib) {
	XpraApp *app;
	int x, y, w, h;

	if (!(pApp = xpraShareable(pTop)) || !(app = xpraAppOf(pApp)))
	    continue;
	x = pApp->drawable.x;
	y = pApp->drawable.y;
	w = pApp->drawable.width;
	h = pApp->drawable.height;

	win = xpraFindXid(pApp->drawable.id);
	if (win && win->app != app->id) {
	    /* the XID again, from a later connection: another window */
	    xpraForget(win);
	    win = NULL;
	}
	if (!win) {
	    win = (XpraWin *)calloc(1, sizeof(XpraWin));
	    if (!win)
		continue;
	    win->xid = pApp->drawable.id;
	    win->app = app->id;
	    win->or = pTop->overrideRedirect;
	    win->x = x;
	    win->y = y;
	    win->w = w;
	    win->h = h;
	    win->next = xpraWins;
	    xpraWins = win;
	}
	win->seen = TRUE;

	if (!xpraChosenApp(app)) {
	    /* not to be shown: taken back if it was, followed all the same */
	    if (win->sent)
		xpraUnsend(win);
	    win->x = x;
	    win->y = y;
	    win->w = w;
	    win->h = h;
	    continue;
	}
	if (!win->sent) {
	    win->x = x;
	    win->y = y;
	    win->w = w;
	    win->h = h;
	    win->wid = xpraNextWid++;
	    xpraAnnounce(c, win, pApp);
	    continue;
	}

	if (w != win->w || h != win->h) {
	    win->w = w;
	    win->h = h;
	    win->refresh = TRUE;
	}
	if (win->or) {
	    if (x != win->x || y != win->y || w != win->cw || h != win->ch) {
		int cx, cy;

		win->x = x;
		win->y = y;
		xpraClientPosition(win, &cx, &cy);
		xpraBegin("window-move-resize");
		xwPutInt(&xpraPkt, win->wid);
		xwPutInt(&xpraPkt, cx);
		xwPutInt(&xpraPkt, cy);
		xwPutInt(&xpraPkt, w);
		xwPutInt(&xpraPkt, h);
		xpraSend(c);
		win->cx = cx;
		win->cy = cy;
		win->cw = w;
		win->ch = h;
	    }
	} else {
	    win->x = x;
	    win->y = y;
	    /*
	     * The client asked for one size and the application took
	     * another (or changed size by itself): once things have
	     * settled, the client is told.
	     */
	    if ((w != win->cw || h != win->ch) &&
		(int)(now - win->quietUntil) >= 0) {
		xpraBegin("window-resized");
		xwPutInt(&xpraPkt, win->wid);
		xwPutInt(&xpraPkt, w);
		xwPutInt(&xpraPkt, h);
		xpraSend(c);
		win->cw = w;
		win->ch = h;
	    }
	}

	if (xpraMetaHash(pApp) != win->metaHash) {
	    win->metaHash = xpraMetaHash(pApp);
	    xpraBegin("window-metadata");
	    xwPutInt(&xpraPkt, win->wid);
	    xpraPutMetadata(&xpraPkt, win, pApp);
	    xpraSend(c);
	}
    }

    for (win = xpraWins; win; win = next) {
	next = win->next;
	if (win->seen)
	    continue;
	/*
	 * Not on the screen.  A popup, or a window that is no more (or
	 * whose XID another application has now), is forgotten; one that
	 * is only away waits for its return.
	 */
	pApp = win->or ? NULL : xpraLookup(win->xid);
	if (pApp && xpraAppAt(pApp) && xpraAppAt(pApp)->id == win->app)
	    xpraAway(win);
	else
	    xpraForget(win);
    }

    xpraSendApps(c, FALSE);
}


/****************************************************************************/
/* pixels */

/* how the client is to read a row of the 32 bit framebuffer */
static const char *
xpraRgbFormat(void)
{
    if (rfbServerFormat.bitsPerPixel == 32 && rfbServerFormat.trueColour &&
	rfbServerFormat.redMax == 255 && rfbServerFormat.greenMax == 255 &&
	rfbServerFormat.blueMax == 255 && rfbServerFormat.greenShift == 8) {
	Bool blueLow = rfbServerFormat.blueShift == 0 &&
	    rfbServerFormat.redShift == 16;
	Bool redLow = rfbServerFormat.redShift == 0 &&
	    rfbServerFormat.blueShift == 16;

	/* shifts count from the low byte: which that is, memory decides */
	if (rfbServerFormat.bigEndian) {
	    if (blueLow)
		return "XRGB";
	    if (redLow)
		return "XBGR";
	} else {
	    if (blueLow)
		return "BGRX";
	    if (redLow)
		return "RGBX";
	}
    }
    return NULL;
}

/* any other depth: one pixel at a time to blue, green, red, unused */
static void
xpraConvertRow(const unsigned char *src, unsigned char *dst, int w)
{
    int bytes = rfbServerFormat.bitsPerPixel / 8;
    int i;

    for (i = 0; i < w; i++, src += bytes, dst += 4) {
	unsigned long p;
	unsigned int r, g, b;

	if (bytes == 1) {
	    p = src[0];
	} else if (bytes == 2) {
	    CARD16 v;

	    memcpy(&v, src, 2);
	    p = v;
	} else {
	    CARD32 v;

	    memcpy(&v, src, 4);
	    p = v;
	}
	if (rfbServerFormat.trueColour) {
	    r = (p >> rfbServerFormat.redShift) & rfbServerFormat.redMax;
	    g = (p >> rfbServerFormat.greenShift) & rfbServerFormat.greenMax;
	    b = (p >> rfbServerFormat.blueShift) & rfbServerFormat.blueMax;
	    r = rfbServerFormat.redMax ? r * 255 / rfbServerFormat.redMax : 0;
	    g = rfbServerFormat.greenMax ? g * 255 / rfbServerFormat.greenMax : 0;
	    b = rfbServerFormat.blueMax ? b * 255 / rfbServerFormat.blueMax : 0;
	} else if (rfbInstalledColormap &&
		   p < (unsigned long)rfbInstalledColormap->pVisual->ColormapEntries) {
	    EntryPtr e = &rfbInstalledColormap->red[p];

	    if (e->fShared) {
		r = e->co.shco.red->color >> 8;
		g = e->co.shco.green->color >> 8;
		b = e->co.shco.blue->color >> 8;
	    } else {
		r = e->co.local.red >> 8;
		g = e->co.local.green >> 8;
		b = e->co.local.blue >> 8;
	    }
	} else {
	    r = g = b = 0;
	}
	dst[0] = (unsigned char)b;
	dst[1] = (unsigned char)g;
	dst[2] = (unsigned char)r;
	dst[3] = 0;
    }
}

/* one rectangle of a window, given in screen coordinates */
static void
xpraSendBox(XpraClient *c, XpraWin *win, WindowPtr pWin, BoxPtr box)
{
    const char *format = xpraRgbFormat();
    int bpp = rfbServerFormat.bitsPerPixel / 8;
    int x1 = box->x1, y1 = box->y1, x2 = box->x2, y2 = box->y2;
    int w, bandH, y;

    if (x1 < 0)
	x1 = 0;
    if (y1 < 0)
	y1 = 0;
    if (x2 > rfbScreen.width)
	x2 = rfbScreen.width;
    if (y2 > rfbScreen.height)
	y2 = rfbScreen.height;
    w = x2 - x1;
    if (w <= 0 || y2 <= y1 || bpp < 1 || bpp > 4 || bpp == 3)
	return;
    bandH = XPRA_BAND_BYTES / (w * 4);
    if (bandH < 1)
	bandH = 1;

    for (y = y1; y < y2 && !c->dead && !c->closing; y += bandH) {
	int h = y2 - y < bandH ? y2 - y : bandH;
	size_t rowBytes = (size_t)w * 4, size = rowBytes * (size_t)h;
	const unsigned char *data;
	size_t len, zlen = 0;
	int row;

	xwBufReset(&xpraPix);
	if (!xwBufReserve(&xpraPix, size))
	    return;
	for (row = 0; row < h; row++) {
	    const unsigned char *src = (unsigned char *)rfbScreen.pfbMemory +
		(size_t)(y + row) * rfbScreen.paddedWidthInBytes +
		(size_t)x1 * bpp;

	    if (format)
		memcpy(xpraPix.data + row * rowBytes, src, rowBytes);
	    else
		xpraConvertRow(src, xpraPix.data + row * rowBytes, w);
	}
	data = xpraPix.data;
	len = size;
	if (c->lz4 && size >= XPRA_MIN_LZ4) {
	    xwBufReset(&xpraZ);
	    if (xwBufReserve(&xpraZ, xwLz4Bound(size)))
		zlen = xwLz4Compress(xpraPix.data, size, xpraZ.data, xpraZ.cap);
	    if (zlen > 0 && zlen < size) {
		data = xpraZ.data;
		len = zlen;
	    } else {
		zlen = 0;
	    }
	}

	xpraBegin("draw");
	xwPutInt(&xpraPkt, win->wid);
	xwPutInt(&xpraPkt, x1 - pWin->drawable.x);
	xwPutInt(&xpraPkt, y - pWin->drawable.y);
	xwPutInt(&xpraPkt, w);
	xwPutInt(&xpraPkt, h);
	xwPutStr(&xpraPkt, "rgb24");
	xwPutBytes(&xpraPkt, data, len);
	xwPutInt(&xpraPkt, (long long)++c->seq);
	xwPutInt(&xpraPkt, (long long)rowBytes);
	xwDictOpen(&xpraPkt);
	xwKeyStr(&xpraPkt, "rgb_format", format ? format : "BGRX");
	if (zlen)
	    xwKeyInt(&xpraPkt, "lz4", 1);
	xwClose(&xpraPkt);
	xpraSend(c);
	if (c->unacked++ == 0)
	    c->lastAck = GetTimeInMillis();
    }
}

/* send what has changed in the windows; TRUE if something is left to send */
static Bool
xpraFlush(void)
{
    XpraClient *c = xpraUI;
    ScreenPtr pScreen = screenInfo.screens[0];
    XpraWin *win;
    Bool pending = FALSE;

    if (!c || c->dead || c->closing || !xpraDamageValid)
	return FALSE;
    for (win = xpraWins; win && !pending; win = win->next)
	pending = win->refresh && win->sent && win->mapped;
    if (!pending && !REGION_NOTEMPTY(pScreen, &xpraDamage))
	return FALSE;

    /*
     * A client that is behind is not sent more: the changes add up here
     * and go out as one when it has caught up.
     */
    if (c->out.len - c->outPos > XPRA_BAND_BYTES)
	return TRUE;
    if (c->unacked > XPRA_MAX_UNACKED) {
	if ((int)(GetTimeInMillis() - c->lastAck) < XPRA_ACK_WAIT_MS)
	    return TRUE;
	c->unacked = 0;
    }

    /* the client draws the pointer itself: not in the pixels it gets */
    if (rfbScreen.cursorIsDrawn)
	rfbSpriteRemoveCursor(pScreen);

    for (win = xpraWins; win; win = win->next) {
	WindowPtr pWin = xpraLookup(win->xid);
	RegionRec visible, send;
	BoxPtr rects;
	int n, i;

	if (!pWin || !pWin->viewable || !win->sent || !win->mapped)
	    continue;
	REGION_INIT(pScreen, &visible, NullBox, 0);
	REGION_INIT(pScreen, &send, NullBox, 0);
	REGION_INTERSECT(pScreen, &visible, &pWin->borderClip, &pWin->winSize);
	if (win->refresh)
	    REGION_COPY(pScreen, &send, &visible);
	else
	    REGION_INTERSECT(pScreen, &send, &xpraDamage, &visible);
	win->refresh = FALSE;

	n = REGION_NUM_RECTS(&send);
	rects = REGION_RECTS(&send);
	if (n > 1) {
	    /* many small pieces cost more than the rectangle around them */
	    BoxRec ext = *REGION_EXTENTS(pScreen, &send);
	    long area = 0, extArea = (long)(ext.x2 - ext.x1) * (ext.y2 - ext.y1);

	    for (i = 0; i < n; i++)
		area += (long)(rects[i].x2 - rects[i].x1) *
		    (rects[i].y2 - rects[i].y1);
	    /* ...when all of it is this window's to show */
	    if ((n > 16 || area * 2 > extArea) &&
		RECT_IN_REGION(pScreen, &visible, &ext) == rgnIN) {
		xpraSendBox(c, win, pWin, &ext);
		n = 0;
	    }
	}
	for (i = 0; i < n; i++)
	    xpraSendBox(c, win, pWin, &rects[i]);
	REGION_UNINIT(pScreen, &visible);
	REGION_UNINIT(pScreen, &send);
	if (c->dead || c->closing)
	    break;
    }
    REGION_EMPTY(pScreen, &xpraDamage);
    if (!c->dead)
	xpraWrite(c);
    return FALSE;
}

/*
 * The pointer's shape, when it is not the one the client was sent last.
 * X cursors here are two bitmaps, the shape and a mask, and two colours:
 * sent as blue, green, red, alpha, opaque where the mask is set.  For the
 * root window's cursor (the X of an X server with nothing under the
 * pointer) the client is told to use its own.
 */

static void
xpraSendCursor(XpraClient *c)
{
    ScreenPtr pScreen = screenInfo.screens[0];
    CursorPtr pCursor = rfbSpriteGetCursorPtr(pScreen);
    CursorBitsPtr bits = pCursor ? pCursor->bits : NULL;
    unsigned long hash = 1;
    int w = 0, h = 0, rowBytes = 0, x, y, px, py;
    Bool lsb = screenInfo.bitmapBitOrder == LSBFirst;
    unsigned char *out;

    if (!c->cursors || c->dead || c->closing)
	return;
    if (pCursor == rootCursor || !bits || !bits->source || !bits->mask ||
	bits->width < 1 || bits->height < 1 ||
	bits->width > XPRA_MAX_CURSOR || bits->height > XPRA_MAX_CURSOR) {
	bits = NULL;
    } else {
	w = bits->width;
	h = bits->height;
	rowBytes = PixmapBytePad(w, 1);
	hash = xpraHash(2166136261UL, &bits->width, 4 * sizeof(bits->width));
	hash = xpraHash(hash, &pCursor->foreRed, 6 * sizeof(pCursor->foreRed));
	hash = xpraHash(hash, bits->source, (size_t)rowBytes * h);
	hash = xpraHash(hash, bits->mask, (size_t)rowBytes * h);
#ifdef ARGB_CURSOR
	if (bits->argb)
	    hash = xpraHash(hash, bits->argb, (size_t)w * h * 4);
#endif
	if (hash == 1)
	    hash = 2;
    }
    if (hash == c->cursorHash)
	return;
    c->cursorHash = hash;

    xpraBegin("cursor");
    if (!bits) {
	xwPutStr(&xpraPkt, "");
	xpraSend(c);
	return;
    }
    xwBufReset(&xpraPix);
    if (!xwBufReserve(&xpraPix, (size_t)w * h * 4))
	return;
    out = xpraPix.data;
    for (y = 0; y < h; y++) {
	for (x = 0; x < w; x++, out += 4) {
	    int byte = y * rowBytes + x / 8;
	    int bit = lsb ? 1 << (x & 7) : 0x80 >> (x & 7);

#ifdef ARGB_CURSOR
	    /* a full-colour cursor (RENDER): premultiplied, sent straight */
	    if (bits->argb) {
		CARD32 v = bits->argb[y * w + x];
		unsigned a = v >> 24, i;

		for (i = 0; i < 3; i++) {
		    unsigned c = (v >> (8 * i)) & 0xff;

		    c = a ? (c * 255 + a / 2) / a : 0;
		    out[i] = (unsigned char)(c > 255 ? 255 : c);
		}
		out[3] = (unsigned char)a;
		continue;
	    }
#endif
	    if (!(bits->mask[byte] & bit)) {
		out[0] = out[1] = out[2] = out[3] = 0;
	    } else if (bits->source[byte] & bit) {
		out[0] = (unsigned char)(pCursor->foreBlue >> 8);
		out[1] = (unsigned char)(pCursor->foreGreen >> 8);
		out[2] = (unsigned char)(pCursor->foreRed >> 8);
		out[3] = 255;
	    } else {
		out[0] = (unsigned char)(pCursor->backBlue >> 8);
		out[1] = (unsigned char)(pCursor->backGreen >> 8);
		out[2] = (unsigned char)(pCursor->backRed >> 8);
		out[3] = 255;
	    }
	}
    }
    rfbSpriteGetCursorPos(pScreen, &px, &py);
    xwPutStr(&xpraPkt, "raw");
    xwPutInt(&xpraPkt, px);
    xwPutInt(&xpraPkt, py);
    xwPutInt(&xpraPkt, w);
    xwPutInt(&xpraPkt, h);
    xwPutInt(&xpraPkt, bits->xhot < w ? bits->xhot : w - 1);
    xwPutInt(&xpraPkt, bits->yhot < h ? bits->yhot : h - 1);
    xwPutInt(&xpraPkt, (long long)++c->cursorSerial);
    xwPutBytes(&xpraPkt, xpraPix.data, (size_t)w * h * 4);
    xwPutStr(&xpraPkt, "");
    xpraSend(c);
}

/* the core's timer: returns when to come back, in ms (0: not) */
static uint32_t
xpraModTimer(uint32_t now)
{
    XpraClient *c;
    Bool more;

    xpraTimerSet = FALSE;
    if (xpraBusy) {
	/* not from inside the handling of a packet: very soon instead */
	xpraTimerSet = TRUE;
	return 1;
    }
    xpraBusy = TRUE;
    for (c = xpraClients; c; c = c->next) {
	if (!c->dead && c->outPos < c->out.len)
	    xpraWrite(c);
    }
    xpraScan();
    xpraClipExpire();
    xpraFilesFlush();
    if (xpraUI) {
	xpraSendCursor(xpraUI);
	if (!xpraUI->dead)
	    xpraWrite(xpraUI);
    }
    more = xpraFlush();
    /* a UI client dropped in there: nothing holds a window record now */
    xpraDetach();
    xpraBusy = FALSE;
    if (xpraTimerSet)			/* set again from in there */
	return 0;
    if (!xpraUI)
	return 0;
    xpraTimerSet = TRUE;
    {
	int ms = more ? XPRA_DEFER_MS : XPRA_IDLE_MS;
#ifdef RENDER
	/* an animated pointer: back just after its next frame is shown */
	int frame = AnimCurNextFrame(screenInfo.screens[0]);

	if (frame >= 0 && frame + 2 < ms)
	    ms = frame + 2;
#endif
	return ms;
    }
}

static void
xpraSchedule(int ms)
{
    if (xpraTimerSet && ms >= XPRA_IDLE_MS)
	return;
    /* a timer waiting out the idle period is brought forward */
    xpraCore->timerSet((uint32_t)ms);
    xpraTimerSet = TRUE;
}

/* a part of the screen is about to change (screen coordinates) */
static void
xpraModAddDamage(ScreenPtr pScreen, RegionPtr pRegion)
{
    static Bool soon = FALSE;

    if (!xpraUI || !xpraDamageValid)
	return;
    /* the pointer being drawn or removed is not a change to a window */
    if (rfbScreen.dontSendFramebufferUpdate)
	return;
    if (!REGION_NOTEMPTY(pScreen, &xpraDamage))
	soon = FALSE;
    REGION_UNION(pScreen, &xpraDamage, &xpraDamage, pRegion);
    if (!soon || !xpraTimerSet) {
	soon = TRUE;
	xpraSchedule(XPRA_DEFER_MS);
    }
}


/****************************************************************************/
/* what the client asks for */

/* a menu or the like: a popup of an application that is shown */
static Bool
xpraMenu(WindowPtr pTop)
{
    return pTop->overrideRedirect && xpraChosenApp(xpraAppAt(pTop));
}

static void
xpraRaise(WindowPtr pWin)
{
    WindowPtr pTop = xpraTopLevel(pWin), pSib;
    ClientPtr wm = xpraWMClient();
    XID vlist[1];

    /*
     * Leave it be if only menus and the like are above it.  A window of
     * an application not shown, popup or not, is no reason: it would be in
     * the way of what the client is shown.
     */
    for (pSib = pTop->prevSib; pSib; pSib = pSib->prevSib) {
	if (pSib->viewable && !xpraMenu(pSib))
	    break;
    }
    if (!pSib)
	return;
    vlist[0] = Above;
    /* as the window manager, or it would be asked instead */
    ConfigureWindow(pTop, CWStackMode, vlist, wm ? wm : serverClient);
}

static void
xpraResize(XpraWin *win, WindowPtr pWin, int w, int h)
{
    XID vlist[2];

    if (win->or)
	return;
    if (w < 1)
	w = 1;
    if (h < 1)
	h = 1;
    if (w > rfbScreen.width)
	w = rfbScreen.width;
    if (h > rfbScreen.height)
	h = rfbScreen.height;
    win->cw = w;
    win->ch = h;
    if (w == (int)pWin->drawable.width && h == (int)pWin->drawable.height)
	return;
    vlist[0] = (XID)w;
    vlist[1] = (XID)h;
    /* a window manager, if there is one, gets to carry this out */
    ConfigureWindow(pWin, CWWidth | CWHeight, vlist, serverClient);
    win->quietUntil = GetTimeInMillis() + XPRA_QUIET_MS;
    xpraSchedule(XPRA_DEFER_MS);
}

/* map-window and configure-window: wid, x, y, w, h, ... */
static void
xpraHandleGeometry(XwValue *p, Bool map)
{
    XpraWin *win = xpraFindWin((int)xwInt(xwItem(p, 1), 0));
    WindowPtr pWin;
    int w, h;

    if (!win || !(pWin = xpraLookup(win->xid)))
	return;
    /* configure-window: "skip geometry" is the ninth item */
    if (!map && xwBool(xwItem(p, 9), 0))
	return;
    win->cx = (int)xwInt(xwItem(p, 2), 0);
    win->cy = (int)xwInt(xwItem(p, 3), 0);
    win->haveClientPos = TRUE;
    w = (int)xwInt(xwItem(p, 4), win->w);
    h = (int)xwInt(xwItem(p, 5), win->h);
    if (map && !win->mapped) {
	win->mapped = TRUE;
	win->refresh = TRUE;
	xpraSchedule(XPRA_DEFER_MS);
    }
    xpraResize(win, pWin, w, h);
}

static void
xpraHandleClose(XwValue *p)
{
    XpraWin *win = xpraFindWin((int)xwInt(xwItem(p, 1), 0));
    WindowPtr pWin;
    ClientPtr owner;
    CARD32 *v;
    long n, i;

    if (!win || !(pWin = xpraLookup(win->xid)))
	return;
    owner = wClient(pWin);
    if (!owner || owner == serverClient || owner->clientGone)
	return;
    v = xpraProp32(pWin, atomWM_PROTOCOLS, &n);
    for (i = 0; v && i < n; i++) {
	if (v[i] == atomWM_DELETE_WINDOW) {
	    xEvent ev;

	    memset(&ev, 0, sizeof(ev));
	    ev.u.u.type = ClientMessage | 0x80;
	    ev.u.u.detail = 32;
	    ev.u.clientMessage.window = win->xid;
	    ev.u.clientMessage.u.l.type = atomWM_PROTOCOLS;
	    ev.u.clientMessage.u.l.longs0 = atomWM_DELETE_WINDOW;
	    ev.u.clientMessage.u.l.longs1 = currentTime.milliseconds;
	    /* no mask and no filter: to the owner, whatever it selected */
	    TryClientEvents(owner, &ev, 1, NoEventMask, NoEventMask, NullGrab);
	    return;
	}
    }
    /* it has no polite way: what a window manager does then */
    rfbLog("xpra: window %d cannot be asked to close, closing its client\n",
	   win->wid);
    CloseDownClient(owner);
}

/* give a window sent the keyboard: FALSE if it cannot have it */
static Bool
xpraGiveFocus(XpraWin *win)
{
    WindowPtr pWin;

    if (!win || win->or || !(pWin = xpraLookup(win->xid)) || !pWin->viewable)
	return FALSE;
    xpraFocusWid = win->wid;
    xpraRaise(pWin);
    SetInputFocus(serverClient, inputInfo.keyboard, win->xid,
		  RevertToPointerRoot, CurrentTime, FALSE);
    return TRUE;
}

static void
xpraHandleFocus(XwValue *p)
{
    int wid = (int)xwInt(xwItem(p, 1), 0);

    if (!xpraGiveFocus(xpraFindWin(wid)) && wid <= 0) {
	/* the user has gone elsewhere: no key stays down */
	xpraFocusWid = 0;
	KbdReleaseAllKeys();
    }
}

/* is the keyboard's focus in a window of an application that is shown */
static Bool
xpraFocusShown(void)
{
    WindowPtr pFocus = inputInfo.keyboard->focus ?
	inputInfo.keyboard->focus->win : NoneWin;

    if (pFocus == NoneWin || pFocus == PointerRootWin ||
	pFocus == FollowKeyboardWin || !pFocus->parent)
	return FALSE;
    return xpraChosenApp(xpraAppAt(xpraAppWindow(xpraTopLevel(pFocus))));
}

/*
 * The position is [x, y] on the client's screen and, from clients that
 * know where in the window it is, [x, y, in-window x, in-window y].
 * Clicks, unlike keys, go through while an application not shown holds
 * the pointer: a click outside it is what closes a menu nobody can see,
 * where dropping the press (and passing the release) would keep it open,
 * or choose one of its items.
 */

static void
xpraHandlePointer(XwValue *widv, XwValue *pos, int button, Bool pressed)
{
    XpraWin *win = xpraFindWin((int)xwInt(widv, 0));
    WindowPtr pWin;
    int x, y;

    if (!win || !(pWin = xpraLookup(win->xid)) || !pWin->viewable)
	return;
    if (!pos || pos->type != XW_LIST || pos->n < 2)
	return;
    if (pos->n >= 4) {
	x = pWin->drawable.x + (int)xwInt(xwItem(pos, 2), 0);
	y = pWin->drawable.y + (int)xwInt(xwItem(pos, 3), 0);
    } else {
	x = (int)xwInt(xwItem(pos, 0), 0);
	y = (int)xwInt(xwItem(pos, 1), 0);
	if (win->haveClientPos) {
	    x += pWin->drawable.x - win->cx;
	    y += pWin->drawable.y - win->cy;
	}
    }
    if (x < 0)
	x = 0;
    if (y < 0)
	y = 0;
    if (x >= rfbScreen.width)
	x = rfbScreen.width - 1;
    if (y >= rfbScreen.height)
	y = rfbScreen.height - 1;

    if (button >= 1 && button <= 5) {
	if (pressed) {
	    if (!win->or)
		xpraRaise(pWin);
	    xpraButtonMask |= 1 << (button - 1);
	} else {
	    xpraButtonMask &= ~(1 << (button - 1));
	}
    }
    PtrAddEvent(xpraButtonMask, x, y, NULL);
    /* it may be over something with another pointer shape now */
    xpraSchedule(XPRA_DEFER_MS);
}

/*
 * Does an application not shown hold the keyboard (a menu it has open, a
 * password prompt): then every key goes to it, wherever the focus is.
 */
static Bool
xpraKeyboardElsewhere(void)
{
    GrabPtr grab = inputInfo.keyboard ? inputInfo.keyboard->grab : NULL;
    int i;

    if (xpraAllChosen || !grab)
	return FALSE;
    i = CLIENT_ID(grab->resource);
    return xpraListedNow(i) && !xpraChosenApp(&xpraApps[i]);
}

/*
 * key-action: wid, key name, pressed, modifiers, keysym, text, keycode,
 * group.  Keys go where the X server's focus is.  When only some
 * applications are shown, another may have taken the focus (one just
 * started, under a window manager that gives it new windows): then the
 * window the key was typed in gets it back first.  A key pressed in no
 * window shown, or that would reach no window shown, or while an
 * application not shown holds the keyboard, is dropped; a key let go
 * always goes through, or it would stay down.
 */
static void
xpraHandleKey(XwValue *p)
{
    Bool pressed = xwBool(xwItem(p, 3), 0);
    long long keysym = xwInt(xwItem(p, 5), 0);

    if (keysym <= 0 || keysym > 0x1fffffff)
	return;
    if (!xpraAllChosen && pressed) {
	XpraWin *win = xpraFindWin((int)xwInt(xwItem(p, 1), 0));

	if (!win || xpraKeyboardElsewhere())
	    return;
	if (!xpraFocusShown()) {
	    /* a popup's keys: to the window it belongs to */
	    if (win->or)
		win = xpraFindWin(win->parentWid);
	    if (!xpraGiveFocus(win))
		return;
	}
    }
    KbdAddEvent(pressed, (KeySym)keysym, NULL);
}

/*
 * select-applications: what the UI client is to be shown, in place of
 * what it was - a list of application ids (integers from 1; the first
 * XPRA_MAX_CHOICES items are read, ids of applications not listed are
 * passed over), or "all": every application, those to come as well.
 * Anything else is not a choice, and changes nothing.  The windows
 * follow at the next scan, the new list with them.
 */
static void
xpraHandleSelect(XpraClient *c, XwValue *p)
{
    XwValue *what = xwItem(p, 1), *v;
    Bool want[MAXCLIENTS], all, changed;
    int i, n;

    if (!c->apps || !what)
	return;
    memset(want, 0, sizeof(want));
    if (what->type == XW_STR || what->type == XW_BYTES) {
	if (!xwIsStr(what, "all"))
	    return;
	all = TRUE;
    } else if (what->type == XW_LIST) {
	all = FALSE;
	for (v = what->first, n = 0; v && n < XPRA_MAX_CHOICES; v = v->next, n++) {
	    /* an integer: not a boolean, not a number with a fraction */
	    if (v->type != XW_INT || v->i < 1)
		continue;
	    for (i = 1; i < MAXCLIENTS; i++) {
		if (xpraApps[i].id && xpraApps[i].id == v->i &&
		    xpraApps[i].listed)
		    want[i] = TRUE;
	    }
	}
    } else {
	return;
    }

    changed = all != xpraAllChosen;
    for (i = 1; i < MAXCLIENTS; i++) {
	if (xpraUiOf(i)->chosen != want[i]) {
	    xpraUiOf(i)->chosen = want[i];
	    /* while everything is shown, who is chosen makes no difference */
	    if (!all)
		changed = TRUE;
	}
    }
    xpraAllChosen = all;
    if (changed)
	xpraSchedule(1);
}

/****************************************************************************/
/*
 * The clipboard: CLIPBOARD and PRIMARY, both ways, fetched when asked for.
 *
 * When an application here takes a selection, the client is sent a token
 * and takes the selection on its own display; when the client sends one,
 * we take it here.  Contents travel only when someone pastes: a request
 * from the client is passed to the owner here as a SelectionRequest; a
 * request from an application here for a selection the client owns is
 * passed to the client and answered when its reply comes.
 *
 * We are not an X client, so what an X client would do with a window of
 * its own is done by watching four requests on their way to the dix:
 * SetSelectionOwner (an application takes a selection), ConvertSelection
 * (one asks for a selection we hold), SendEvent (the owner tells our
 * window that the contents are there) and ChangeProperty (the next part
 * of a large transfer, INCR).  Our window is an unmapped InputOnly child
 * of the root, owned by serverClient; our selections are held with
 * client NullClient, so the dix sends nothing to anyone on our behalf.
 */

#define XPRA_CLIP_SELECTIONS	2
#define XPRA_CLIP_WAIT_MS	5000	/* for the other side's contents */
#define XPRA_CLIP_MAX		(16 * 1024 * 1024)
#define XPRA_CLIP_MAX_TARGETS	64
#define XPRA_CLIP_ATOM(name) MakeAtom((char *)(name), strlen(name), TRUE)

static const char *const xpraSelName[XPRA_CLIP_SELECTIONS] = {
    "CLIPBOARD", "PRIMARY"
};
static Atom xpraSelAtom[XPRA_CLIP_SELECTIONS];
static Bool xpraSelOurs[XPRA_CLIP_SELECTIONS];	/* held for the client */
static Bool xpraSelWanted[XPRA_CLIP_SELECTIONS];	/* the client syncs it */
/* the targets the client said it has, when it said */
static Atom xpraSelTargets[XPRA_CLIP_SELECTIONS][XPRA_CLIP_MAX_TARGETS];
static int xpraSelNTargets[XPRA_CLIP_SELECTIONS];

static Bool xpraClipOn = FALSE;		/* the UI client does clipboards */
/*
 * Our window's XID, 0 if there is none: the core keeps it across a reload,
 * and zeroes it at a server reset.  The window is looked up by it each
 * time (xpraSelWindow), never kept: a client may destroy it.
 */
#define xpraSelWinId (xpraCore->selWin)
static Atom atomTARGETS, atomTIMESTAMP, atomINCR, atomMULTIPLE, atomXPRA_SEL;
static Atom atomATOM_PAIR;

/* an application here waiting for the client's contents */
typedef struct _XpraClipWait {
    struct _XpraClipWait *next;
    long id;
    int sel;
    ClientPtr client;
    XID requestor;
    Atom property, target;
    CARD32 time;
    CARD32 deadline;
} XpraClipWait;

static XpraClipWait *xpraClipWaits = NULL;
static long xpraClipNextId = 1;

/* the client waiting for an application's contents: one at a time */
typedef struct _XpraClipFetch {
    struct _XpraClipFetch *next;
    long id;			/* the client's */
    int sel;
    Atom target;
    Bool started, incr;
    Atom type;			/* of the INCR parts */
    int format;
    CARD32 deadline;
    XwBuf data;
} XpraClipFetch;

static XpraClipFetch *xpraClipFetches = NULL;	/* the first is the active one */

static int
xpraSelIndex(Atom selection)
{
    int i;

    for (i = 0; i < XPRA_CLIP_SELECTIONS; i++) {
	if (selection == xpraSelAtom[i])
	    return i;
    }
    return -1;
}

static int
xpraSelByName(XwValue *v)
{
    int i;

    for (i = 0; i < XPRA_CLIP_SELECTIONS; i++) {
	if (xwIsStr(v, xpraSelName[i]))
	    return i;
    }
    return -1;
}

static Selection *
xpraSelEntry(Atom selection)
{
    int i;

    for (i = 0; i < NumCurrentSelections; i++) {
	if (CurrentSelections[i].selection == selection)
	    return &CurrentSelections[i];
    }
    return NULL;
}

/* our window, NULL if there is none (yet, or any longer) */
static WindowPtr
xpraSelWindow(void)
{
    return xpraSelWinId ? (WindowPtr)LookupIDByType(xpraSelWinId, RT_WINDOW) :
	NULL;
}

/* our window, made when first needed (and again after a server reset) */
static Bool
xpraClipWindow(void)
{
    XID id;
    int error = 0;
    WindowPtr pWin;

    if (xpraSelWindow())
	return TRUE;
    id = FakeClientID(0);
    pWin = CreateWindow(id, WindowTable[0], -10, -10, 1, 1, 0, InputOnly,
			0, NULL, 0, serverClient, CopyFromParent, &error);
    if (!pWin)
	return FALSE;
    if (!AddResource(id, RT_WINDOW, (pointer)pWin))
	return FALSE;
    xpraCore->selWin = id;
    return TRUE;
}

/*
 * Is this a client still connected: looked for among the clients before
 * anything of it is read, for it may have been freed.
 */
static Bool
xpraClientAlive(ClientPtr client)
{
    int i;

    if (!client)
	return FALSE;
    for (i = 1; i < currentMaxClients; i++) {
	if (clients[i] == client)
	    return !client->clientGone;
    }
    return FALSE;
}

static void
xpraClipSendNow(void)
{
    if (xpraUI && !xpraUI->dead)
	xpraWrite(xpraUI);
}

/* the selection notify an application waits for, with or without contents */
static void
xpraClipNotifyApp(ClientPtr client, XID requestor, int sel, Atom target,
		  Atom property, CARD32 time)
{
    xEvent ev;

    if (!xpraClientAlive(client))
	return;
    memset(&ev, 0, sizeof(ev));
    ev.u.u.type = SelectionNotify;
    ev.u.selectionNotify.time = time;
    ev.u.selectionNotify.requestor = requestor;
    ev.u.selectionNotify.selection = xpraSelAtom[sel];
    ev.u.selectionNotify.target = target;
    ev.u.selectionNotify.property = property;
    (void)TryClientEvents(client, &ev, 1, NoEventMask, NoEventMask, NullGrab);
}

/* give an application what it asked for; FALSE if it cannot be given */
static Bool
xpraClipGive(ClientPtr client, XID requestor, Atom property, Atom type,
	     int format, unsigned long n, pointer data)
{
    WindowPtr pWin;

    if (!xpraClientAlive(client))
	return FALSE;
    pWin = (WindowPtr)LookupIDByType(requestor, RT_WINDOW);
    if (!pWin)
	return FALSE;
    return ChangeWindowProperty(pWin, property, type, format, PropModeReplace,
				n, data, TRUE) == Success;
}

/* we hold the selection for the client: an application wants it */
static void
xpraClipAnswer(ClientPtr client, xConvertSelectionReq *req, int sel)
{
    Atom property = req->property != None ? req->property : req->target;
    Selection *entry = xpraSelEntry(req->selection);
    XpraClipWait *w;
    const char *name;

    if (req->target == atomTARGETS && xpraSelNTargets[sel] > 0) {
	CARD32 atoms[XPRA_CLIP_MAX_TARGETS + 2];
	int i, n = 0;

	atoms[n++] = atomTARGETS;
	atoms[n++] = atomTIMESTAMP;
	for (i = 0; i < xpraSelNTargets[sel]; i++) {
	    if (xpraSelTargets[sel][i] != atomTARGETS &&
		xpraSelTargets[sel][i] != atomTIMESTAMP)
		atoms[n++] = xpraSelTargets[sel][i];
	}
	if (!xpraClipGive(client, req->requestor, property, XA_ATOM, 32,
			  (unsigned long)n, (pointer)atoms))
	    property = None;
	xpraClipNotifyApp(client, req->requestor, sel, req->target, property,
			  req->time);
	return;
    }
    if (req->target == atomTIMESTAMP && entry) {
	CARD32 t = entry->lastTimeChanged.milliseconds;

	if (!xpraClipGive(client, req->requestor, property, XA_INTEGER, 32, 1,
			  (pointer)&t))
	    property = None;
	xpraClipNotifyApp(client, req->requestor, sel, req->target, property,
			  req->time);
	return;
    }
    name = NameForAtom(req->target);
    if (req->target == atomMULTIPLE || !name || !xpraUI || xpraUI->dead ||
	!xpraClipOn) {
	xpraClipNotifyApp(client, req->requestor, sel, req->target, None,
			  req->time);
	return;
    }

    w = (XpraClipWait *)calloc(1, sizeof(XpraClipWait));
    if (!w) {
	xpraClipNotifyApp(client, req->requestor, sel, req->target, None,
			  req->time);
	return;
    }
    w->id = xpraClipNextId++;
    w->sel = sel;
    w->client = client;
    w->requestor = req->requestor;
    w->property = property;
    w->target = req->target;
    w->time = req->time;
    w->deadline = GetTimeInMillis() + XPRA_CLIP_WAIT_MS;
    w->next = xpraClipWaits;
    xpraClipWaits = w;

    xpraBegin("clipboard-request");
    xwPutInt(&xpraPkt, w->id);
    xwPutStr(&xpraPkt, xpraSelName[sel]);
    xwPutStr(&xpraPkt, name);
    xpraSend(xpraUI);
    xpraClipSendNow();
    xpraSchedule(XPRA_IDLE_MS);		/* to see to the deadline */
}

static XpraClipWait *
xpraClipTakeWait(long id)
{
    XpraClipWait **prev, *w;

    for (prev = &xpraClipWaits; (w = *prev); prev = &w->next) {
	if (w->id == id) {
	    *prev = w->next;
	    return w;
	}
    }
    return NULL;
}

/* clipboard-contents: id, selection, type, format, encoding, data, truncated */
static void
xpraClipContents(XwValue *p)
{
    XpraClipWait *w = xpraClipTakeWait((long)xwInt(xwItem(p, 1), 0));
    char typeName[128], encoding[16];
    int format = (int)xwInt(xwItem(p, 4), 8);
    XwValue *data = xwItem(p, 6), *v;
    Atom type;
    Bool ok = FALSE;

    if (!w)
	return;				/* too late, or never asked */
    xwStr(xwItem(p, 3), typeName, sizeof(typeName));
    xwStr(xwItem(p, 5), encoding, sizeof(encoding));
    type = typeName[0] ? MakeAtom(typeName, strlen(typeName), TRUE) : None;

    if (type == None || !data) {
	/* nothing */
    } else if (strcmp(encoding, "bytes") == 0 && format == 8 &&
	       (data->type == XW_BYTES || data->type == XW_STR)) {
	ok = xpraClipGive(w->client, w->requestor, w->property, type, 8,
			  (unsigned long)data->n, (pointer)data->s);
    } else if ((strcmp(encoding, "atoms") == 0 ||
		strcmp(encoding, "integers") == 0) && data->type == XW_LIST &&
	       (format == 32 || format == 16 || format == 8) &&
	       data->n <= XPRA_CLIP_MAX / 4) {
	Bool atoms = encoding[0] == 'a';
	unsigned char *buf = (unsigned char *)malloc(data->n * 4 + 4);
	size_t n = 0;

	if (buf) {
	    if (atoms)
		format = 32;
	    for (v = data->first; v; v = v->next, n++) {
		unsigned long x;

		if (atoms) {
		    char name[256];

		    xwStr(v, name, sizeof(name));
		    x = name[0] ? MakeAtom(name, strlen(name), TRUE) : None;
		} else {
		    x = (unsigned long)xwInt(v, 0);
		}
		if (format == 32)
		    ((CARD32 *)buf)[n] = (CARD32)x;
		else if (format == 16)
		    ((CARD16 *)buf)[n] = (CARD16)x;
		else
		    buf[n] = (unsigned char)x;
	    }
	    ok = xpraClipGive(w->client, w->requestor, w->property,
			      atoms ? XA_ATOM : type, format, (unsigned long)n,
			      (pointer)buf);
	    /* the targets of a selection, kept for the next asker */
	    if (ok && atoms && w->target == atomTARGETS) {
		size_t i;

		xpraSelNTargets[w->sel] = 0;
		for (i = 0; i < n && i < XPRA_CLIP_MAX_TARGETS; i++)
		    xpraSelTargets[w->sel][xpraSelNTargets[w->sel]++] =
			((CARD32 *)buf)[i];
	    }
	    free(buf);
	}
    }
    xpraClipNotifyApp(w->client, w->requestor, w->sel, w->target,
		      ok ? w->property : None, w->time);
    free(w);
}

/*
 * May the client have what this connection holds of a selection - hear
 * that it took one, be given its contents when pasting: when its
 * application is shown, or it is not one with windows (xclip, a clipboard
 * manager; also a program that copies before it has a window, or that
 * never maps one, living in the system tray).  What an application the
 * client is not shown copies stays here.
 */
static Bool
xpraClipFrom(ClientPtr client)
{
    if (xpraAllChosen || !client || client->index <= 0 ||
	client->index >= MAXCLIENTS)
	return TRUE;
    return !xpraListedNow(client->index) ||
	xpraChosenApp(&xpraApps[client->index]);
}

/* an application here took a selection: the client takes it there */
static void
xpraClipToken(int sel)
{
    if (!xpraUI || !xpraClipOn || !xpraSelWanted[sel])
	return;
    xpraBegin("clipboard-token");
    xwPutStr(&xpraPkt, xpraSelName[sel]);
    xpraSend(xpraUI);
    xpraClipSendNow();
}

/* the client took a selection: we hold it here for it */
static void
xpraClipClaim(int sel, XwValue *targets)
{
    Selection *entry;
    XwValue *v;

    if (!xpraClipWindow())
	return;
    xpraSelNTargets[sel] = 0;
    if (targets && targets->type == XW_LIST) {
	for (v = targets->first; v && xpraSelNTargets[sel] < XPRA_CLIP_MAX_TARGETS;
	     v = v->next) {
	    char name[256];

	    xwStr(v, name, sizeof(name));
	    if (name[0])
		xpraSelTargets[sel][xpraSelNTargets[sel]++] =
		    MakeAtom(name, strlen(name), TRUE);
	}
    }
    UpdateCurrentTime();
    entry = xpraSelEntry(xpraSelAtom[sel]);
    if (!entry) {
	Selection *more = (Selection *)xrealloc(CurrentSelections,
	    (NumCurrentSelections + 1) * sizeof(Selection));

	if (!more)
	    return;
	CurrentSelections = more;
	entry = &CurrentSelections[NumCurrentSelections++];
	entry->selection = xpraSelAtom[sel];
    } else if (entry->client && entry->window != xpraSelWinId) {
	xEvent ev;

	/* what the dix tells the owner it replaces */
	memset(&ev, 0, sizeof(ev));
	ev.u.u.type = SelectionClear;
	ev.u.selectionClear.time = currentTime.milliseconds;
	ev.u.selectionClear.window = entry->window;
	ev.u.selectionClear.atom = entry->selection;
	(void)TryClientEvents(entry->client, &ev, 1, NoEventMask, NoEventMask,
			      NullGrab);
    }
    entry->lastTimeChanged = currentTime;
    entry->window = xpraSelWinId;
    entry->pWin = xpraSelWindow();
    entry->client = NullClient;
    xpraSelOurs[sel] = TRUE;
}

/* the client is gone: let go of what we held for it, answer who waits */
static void
xpraClipRelease(void)
{
    int i;

    for (i = 0; i < XPRA_CLIP_SELECTIONS; i++) {
	Selection *entry = xpraSelEntry(xpraSelAtom[i]);

	if (entry && xpraSelWinId && entry->window == xpraSelWinId) {
	    entry->window = None;
	    entry->pWin = NULL;
	    entry->client = NullClient;
	}
	xpraSelOurs[i] = FALSE;
	xpraSelNTargets[i] = 0;
    }
    while (xpraClipWaits) {
	XpraClipWait *w = xpraClipWaits;

	xpraClipWaits = w->next;
	xpraClipNotifyApp(w->client, w->requestor, w->sel, w->target, None,
			  w->time);
	free(w);
    }
    while (xpraClipFetches) {
	XpraClipFetch *f = xpraClipFetches;

	xpraClipFetches = f->next;
	xwBufFree(&f->data);
	free(f);
    }
    xpraClipOn = FALSE;
}

/* ---- the client asks for what an application here has ---- */

static void xpraClipStartFetch(void);

static void
xpraClipNone(long id, int sel)
{
    if (!xpraUI)
	return;
    xpraBegin("clipboard-contents-none");
    xwPutInt(&xpraPkt, id);
    xwPutStr(&xpraPkt, xpraSelName[sel]);
    xpraSend(xpraUI);
    xpraClipSendNow();
}

/* the active fetch is over: send what it got (or nothing), start the next */
static void
xpraClipFinish(Bool ok, Atom type, int format, const unsigned char *data,
	       unsigned long size)
{
    XpraClipFetch *f = xpraClipFetches;
    const char *typeName = type != None ? NameForAtom(type) : NULL;
    unsigned long n, i;
    WindowPtr pWin;

    if (!f)
	return;
    xpraClipFetches = f->next;

    if (!ok || !typeName || !xpraUI ||
	(format != 8 && format != 16 && format != 32)) {
	xpraClipNone(f->id, f->sel);
    } else {
	n = size;			/* in units of the format */
	xpraBegin("clipboard-contents");
	xwPutInt(&xpraPkt, f->id);
	xwPutStr(&xpraPkt, xpraSelName[f->sel]);
	xwPutStr(&xpraPkt, typeName);
	xwPutInt(&xpraPkt, format);
	if (format == 32 && (type == XA_ATOM || type == atomATOM_PAIR)) {
	    xwPutStr(&xpraPkt, "atoms");
	    xwListOpen(&xpraPkt);
	    for (i = 0; i < n; i++) {
		const char *name = NameForAtom(((const CARD32 *)data)[i]);

		xwPutStr(&xpraPkt, name ? name : "");
	    }
	    xwClose(&xpraPkt);
	} else if (format == 32 || format == 16) {
	    xwPutStr(&xpraPkt, "integers");
	    xwListOpen(&xpraPkt);
	    for (i = 0; i < n; i++)
		xwPutInt(&xpraPkt, format == 32 ? (long long)((const CARD32 *)data)[i]
			 : (long long)((const CARD16 *)data)[i]);
	    xwClose(&xpraPkt);
	} else {
	    xwPutStr(&xpraPkt, "bytes");
	    xwPutBytes(&xpraPkt, data, (size_t)n);
	}
	xwPutInt(&xpraPkt, 0);		/* nothing left out */
	xpraSend(xpraUI);
	xpraClipSendNow();
    }
    /* only now: the data may be the property's */
    if ((pWin = xpraSelWindow()))
	DeleteProperty(pWin, atomXPRA_SEL);
    xwBufFree(&f->data);
    free(f);
    xpraClipStartFetch();
}

/*
 * Ask the owner of the first fetch's selection to put it on our window.
 * Not an application the client is not shown: the client may hold the
 * selection from a token of an owner before, but what this one copied is
 * not for it.
 */
static void
xpraClipStartFetch(void)
{
    XpraClipFetch *f;
    Selection *entry;
    WindowPtr pWin;
    xEvent ev;

    while ((f = xpraClipFetches) && !f->started) {
	entry = xpraSelEntry(xpraSelAtom[f->sel]);
	if (!entry || entry->window == None || !entry->client ||
	    entry->window == xpraSelWinId || !xpraClipFrom(entry->client) ||
	    !xpraClipWindow()) {
	    xpraClipFinish(FALSE, None, 8, NULL, 0);
	    return;
	}
	f->started = TRUE;
	f->deadline = GetTimeInMillis() + XPRA_CLIP_WAIT_MS;
	if ((pWin = xpraSelWindow()))
	    DeleteProperty(pWin, atomXPRA_SEL);
	UpdateCurrentTime();
	memset(&ev, 0, sizeof(ev));
	ev.u.u.type = SelectionRequest;
	ev.u.selectionRequest.time = currentTime.milliseconds;
	ev.u.selectionRequest.owner = entry->window;
	ev.u.selectionRequest.requestor = xpraSelWinId;
	ev.u.selectionRequest.selection = xpraSelAtom[f->sel];
	ev.u.selectionRequest.target = f->target;
	ev.u.selectionRequest.property = atomXPRA_SEL;
	if (!TryClientEvents(entry->client, &ev, 1, NoEventMask, NoEventMask,
			     NullGrab)) {
	    xpraClipFinish(FALSE, None, 8, NULL, 0);
	    return;
	}
	xpraSchedule(XPRA_IDLE_MS);	/* to see to the deadline */
    }
}

/* clipboard-request: id, selection, target */
static void
xpraClipRequest(XwValue *p)
{
    long id = (long)xwInt(xwItem(p, 1), 0);
    int sel = xpraSelByName(xwItem(p, 2));
    char target[256];
    XpraClipFetch *f, **last;

    if (sel < 0)
	return;				/* no answer can name it */
    xwStr(xwItem(p, 3), target, sizeof(target));
    if (!target[0] || !xpraSelWanted[sel]) {
	xpraClipNone(id, sel);
	return;
    }
    f = (XpraClipFetch *)calloc(1, sizeof(XpraClipFetch));
    if (!f) {
	xpraClipNone(id, sel);
	return;
    }
    f->id = id;
    f->sel = sel;
    f->target = MakeAtom(target, strlen(target), TRUE);
    xwBufInit(&f->data);
    for (last = &xpraClipFetches; *last; last = &(*last)->next)
	;
    *last = f;
    xpraClipStartFetch();
}

/* the property the owner put on our window, or NULL */
static PropertyPtr
xpraClipProp(void)
{
    WindowPtr pWin = xpraSelWindow();
    PropertyPtr pProp;

    if (!pWin)
	return NULL;
    for (pProp = wUserProps(pWin); pProp; pProp = pProp->next) {
	if (pProp->propertyName == atomXPRA_SEL)
	    return pProp;
    }
    return NULL;
}

/* the owner says the contents are on our window (or that there are none) */
static void
xpraClipNotified(Atom selection, Atom target, Atom property)
{
    XpraClipFetch *f = xpraClipFetches;
    PropertyPtr pProp;
    WindowPtr pWin;

    if (!f || !f->started || f->incr || xpraSelAtom[f->sel] != selection)
	return;
    if (property == None || !(pProp = xpraClipProp())) {
	xpraClipFinish(FALSE, None, 8, NULL, 0);
	return;
    }
    if (pProp->type == atomINCR) {
	/* in parts: each one comes when we have taken the one before */
	f->incr = TRUE;
	f->deadline = GetTimeInMillis() + XPRA_CLIP_WAIT_MS;
	xwBufReset(&f->data);
	if ((pWin = xpraSelWindow()))
	    DeleteProperty(pWin, atomXPRA_SEL);
	return;
    }
    if ((unsigned long)pProp->size * (pProp->format / 8) > XPRA_CLIP_MAX) {
	xpraClipFinish(FALSE, None, 8, NULL, 0);
	return;
    }
    xpraClipFinish(TRUE, pProp->type, pProp->format,
		   (const unsigned char *)pProp->data, pProp->size);
}

/* a part of an INCR transfer has been put on our window */
static void
xpraClipIncrPart(void)
{
    XpraClipFetch *f = xpraClipFetches;
    PropertyPtr pProp = xpraClipProp();
    WindowPtr pWin;
    size_t bytes;

    if (!f || !f->incr || !pProp)
	return;
    bytes = (size_t)pProp->size * (pProp->format / 8);
    if (bytes == 0) {
	unsigned long units = f->format ? f->data.len / (f->format / 8) : 0;

	xpraClipFinish(f->format != 0, f->type, f->format ? f->format : 8,
		       f->data.data, units);
	return;
    }
    if (f->data.len + bytes > XPRA_CLIP_MAX ||
	(f->format && f->format != pProp->format)) {
	xpraClipFinish(FALSE, None, 8, NULL, 0);
	return;
    }
    f->type = pProp->type;
    f->format = pProp->format;
    xwBufAppend(&f->data, (const unsigned char *)pProp->data, bytes);
    f->deadline = GetTimeInMillis() + XPRA_CLIP_WAIT_MS;
    if ((pWin = xpraSelWindow()))
	DeleteProperty(pWin, atomXPRA_SEL);
}

/* from the timer: nobody waits for ever */
static void
xpraClipExpire(void)
{
    CARD32 now = GetTimeInMillis();
    XpraClipWait **prev = &xpraClipWaits, *w;

    while ((w = *prev)) {
	if ((INT32)(now - w->deadline) >= 0) {
	    *prev = w->next;
	    xpraClipNotifyApp(w->client, w->requestor, w->sel, w->target, None,
			      w->time);
	    free(w);
	} else {
	    prev = &w->next;
	}
    }
    if (xpraClipFetches && xpraClipFetches->started &&
	(INT32)(now - xpraClipFetches->deadline) >= 0)
	xpraClipFinish(FALSE, None, 8, NULL, 0);
}

/*
 * ---- the four requests ----
 * The core's trampolines bring them here (through xpraModRequest), with
 * the dix's own handlers in xpraCore->orig.
 */

static int
xpraSetSelectionOwner(ClientPtr client)
{
    REQUEST(xSetSelectionOwnerReq);
    int rc = (*xpraCore->orig[XPRA_REQ_SET_SELECTION_OWNER])(client);
    int sel;
    Selection *entry;

    if (rc != Success || client->req_len != sizeof(*stuff) >> 2)
	return rc;
    sel = xpraSelIndex(stuff->selection);
    if (sel < 0)
	return rc;
    entry = xpraSelEntry(stuff->selection);
    if (entry && entry->window == stuff->window && stuff->window != None &&
	stuff->window != xpraSelWinId) {
	xpraSelOurs[sel] = FALSE;
	xpraSelNTargets[sel] = 0;
	if (xpraClipFrom(client))
	    xpraClipToken(sel);
    }
    return rc;
}

static int
xpraConvertSelection(ClientPtr client)
{
    REQUEST(xConvertSelectionReq);
    Selection *entry;
    int sel;

    if (client->req_len != sizeof(*stuff) >> 2 || !xpraSelWinId)
	return (*xpraCore->orig[XPRA_REQ_CONVERT_SELECTION])(client);
    sel = xpraSelIndex(stuff->selection);
    entry = xpraSelEntry(stuff->selection);
    if (sel < 0 || !entry || entry->window != xpraSelWinId)
	return (*xpraCore->orig[XPRA_REQ_CONVERT_SELECTION])(client);
    if (!LookupWindow(stuff->requestor, client))
	return BadWindow;
    if (!ValidAtom(stuff->target) ||
	(stuff->property != None && !ValidAtom(stuff->property))) {
	client->errorValue = stuff->property;
	return BadAtom;
    }
    xpraClipAnswer(client, stuff, sel);
    return client->noClientException;
}

static int
xpraSendEvent(ClientPtr client)
{
    REQUEST(xSendEventReq);

    if (client->req_len == sizeof(*stuff) >> 2 && xpraSelWinId &&
	stuff->destination == xpraSelWinId) {
	/* for us, whom the dix cannot deliver to */
	if ((stuff->event.u.u.type & 0x7f) == SelectionNotify)
	    xpraClipNotified(stuff->event.u.selectionNotify.selection,
			     stuff->event.u.selectionNotify.target,
			     stuff->event.u.selectionNotify.property);
	return client->noClientException;
    }
    return (*xpraCore->orig[XPRA_REQ_SEND_EVENT])(client);
}

static int
xpraChangeProperty(ClientPtr client)
{
    REQUEST(xChangePropertyReq);
    XID window = 0;
    Atom property = None;
    int rc;

    if (client->req_len >= sizeof(*stuff) >> 2) {
	window = stuff->window;
	property = stuff->property;
    }
    rc = (*xpraCore->orig[XPRA_REQ_CHANGE_PROPERTY])(client);
    if (rc == Success && xpraSelWinId && window == xpraSelWinId &&
	property == atomXPRA_SEL)
	xpraClipIncrPart();
    return rc;
}

/*
 * The atoms, and nothing held or waited for: when the module is prepared,
 * and at a server reset.  The window is left alone: its XID is the core's,
 * which zeroes it at a reset (the window went with it).
 */
static void
xpraClipInit(void)
{
    int i;

    for (i = 0; i < XPRA_CLIP_SELECTIONS; i++) {
	xpraSelAtom[i] = XPRA_CLIP_ATOM(xpraSelName[i]);
	xpraSelOurs[i] = FALSE;
	xpraSelNTargets[i] = 0;
    }
    atomTARGETS = XPRA_CLIP_ATOM("TARGETS");
    atomTIMESTAMP = XPRA_CLIP_ATOM("TIMESTAMP");
    atomINCR = XPRA_CLIP_ATOM("INCR");
    atomMULTIPLE = XPRA_CLIP_ATOM("MULTIPLE");
    atomATOM_PAIR = XPRA_CLIP_ATOM("ATOM_PAIR");
    atomXPRA_SEL = XPRA_CLIP_ATOM("_XPRA_SELECTION");
    /* who waited went with the reset: nobody is left to answer */
    while (xpraClipWaits) {
	XpraClipWait *w = xpraClipWaits;

	xpraClipWaits = w->next;
	free(w);
    }
    while (xpraClipFetches) {
	XpraClipFetch *f = xpraClipFetches;

	xpraClipFetches = f->next;
	xwBufFree(&f->data);
	free(f);
    }
}

/* the UI client's hello: does it do clipboards, which ones */
static void
xpraClipHello(XwValue *caps)
{
    XwValue *v = xwGet(caps, "clipboard"), *sels;
    int i;

    xpraClipOn = v && ((v->type == XW_DICT && xwBool(xwGet(v, "enabled"), 1)) ||
		       (v->type != XW_DICT && xwBool(v, 0)));
    sels = v && v->type == XW_DICT ? xwGet(v, "selections") : NULL;
    for (i = 0; i < XPRA_CLIP_SELECTIONS; i++)
	xpraSelWanted[i] = xpraClipOn &&
	    (!sels || sels->type != XW_LIST || xwListHas(sels, xpraSelName[i]));
}

/* tokens for what applications here hold when the client arrives */
static void
xpraClipAttached(void)
{
    int i;

    for (i = 0; i < XPRA_CLIP_SELECTIONS; i++) {
	Selection *entry = xpraSelEntry(xpraSelAtom[i]);

	if (entry && entry->window != None && entry->client &&
	    entry->window != xpraSelWinId && xpraClipFrom(entry->client))
	    xpraClipToken(i);
    }
}

/* clipboard packets from the UI client; FALSE if it is not one */
static Bool
xpraClipDispatch(XwValue *p)
{
    XwValue *type = xwItem(p, 0);
    int sel, i;

    if (xwIsStr(type, "clipboard-token")) {
	sel = xpraSelByName(xwItem(p, 1));
	if (sel >= 0 && xpraClipOn && xpraSelWanted[sel]) {
	    /* claim, unless told not to (item 8 of a long token) */
	    XwValue *claim = xwItem(p, 8);

	    if (!claim || xwBool(claim, 1))
		xpraClipClaim(sel, xwItem(p, 2));
	}
    } else if (xwIsStr(type, "clipboard-request")) {
	xpraClipRequest(p);
    } else if (xwIsStr(type, "clipboard-contents")) {
	xpraClipContents(p);
    } else if (xwIsStr(type, "clipboard-contents-none")) {
	XpraClipWait *w = xpraClipTakeWait((long)xwInt(xwItem(p, 1), 0));

	if (w) {
	    xpraClipNotifyApp(w->client, w->requestor, w->sel, w->target, None,
			      w->time);
	    free(w);
	}
    } else if (xwIsStr(type, "clipboard-enable-selections")) {
	XwValue *sels = xwItem(p, 1);

	for (i = 0; i < XPRA_CLIP_SELECTIONS; i++)
	    xpraSelWanted[i] = xpraClipOn && xwListHas(sels, xpraSelName[i]);
    } else if (xwIsStr(type, "set-clipboard-enabled")) {
	xpraClipOn = xwBool(xwItem(p, 1), 0);
	for (i = 0; i < XPRA_CLIP_SELECTIONS; i++)
	    xpraSelWanted[i] = xpraClipOn;
    } else {
	return FALSE;
    }
    return TRUE;
}


/*
 * The hello.  To an information request that asks for them (it says
 * "tightvnc.apps"), the applications as well, and who is shown them: from
 * a walk of the windows that changes nothing for the client attached.
 */
static void
xpraSendHello(XpraClient *c, Bool listApps)
{
    char host[256], disp[32], server[160];
    time_t now = time(NULL);
    int maxw = rfbScreen.width > 8192 ? rfbScreen.width : 8192;
    int maxh = rfbScreen.height > 8192 ? rfbScreen.height : 8192;
    XwBuf *b = &xpraPkt;

    xpraHostName(host, sizeof(host));
    sprintf(disp, ":%.20s", display);
    /* the X server's own build, which -version says */
    snprintf(server, sizeof(server), "%s (build %s)", xpraCore->serverRelease,
	     xpraCore->serverBuild);

    xpraBegin("hello");
    xwDictOpen(b);
    xwKeyStr(b, "version", XPRA_VERSION);
    xwKeyStr(b, "tightvnc", server);
    /* applications can be chosen; the ids are this process's */
    xwKeyInt(b, "tightvnc.apps", XPRA_APPS_VERSION);
    /* files can be lent to it, if it says it takes them */
    xwKeyInt(b, "tightvnc.files", XPRA_FILES_VERSION);
    xwKeyStr(b, "tightvnc.instance", xpraCore->instance);
    /* this relay: its build, which load of it, the file it came from */
    xwKeyStr(b, "tightvnc.relay", XVNCRELEASE " (build " XVNCBUILD ")");
    xwKeyInt(b, "tightvnc.relay.load", (long long)xpraImage.load);
    xwKeyStr(b, "tightvnc.relay.file", xpraImage.fileId);
    if (listApps) {
	Bool attached = xpraUI && !xpraUI->dead && !xpraUI->closing;

	xpraGather();
	xwPutStr(b, "applications");
	xpraPutApps(b, TRUE);
	xwPutStr(b, "tightvnc.attached");
	if (attached)
	    xpraPutText(b, (unsigned char *)xpraUI->label, strlen(xpraUI->label));
	else
	    xwPutStr(b, "");
    }
    xwKeyBool(b, "rencodeplus", 1);
    xwKeyBool(b, "lz4", 1);
    xwKeyBool(b, "none", 1);
    xwPutStr(b, "encoders");
    xwListOpen(b);
    xwPutStr(b, "rencodeplus");
    xwClose(b);
    xwPutStr(b, "compressors");
    xwListOpen(b);
    xwPutStr(b, "lz4");
    xwPutStr(b, "none");
    xwClose(b);
    xwKeyStr(b, "server.mode", "seamless");
    xwKeyStr(b, "session-type", "seamless");
    xwKeyStr(b, "session_name", desktopName);
    xwKeyStr(b, "hostname", host);
    xwKeyStr(b, "display", disp);
    xwKeyInt(b, "start_time", (long long)xpraCore->startTime);
    xwKeyInt(b, "current_time", (long long)now);
    xwKeyInt(b, "elapsed_time", (long long)(now - xpraCore->startTime));
    xwKeyBool(b, "windows", 1);
    xwKeyBool(b, "keyboard", 1);
    xwKeyBool(b, "cursors", 1);
    xwKeyBool(b, "bell", 0);
    xwKeyBool(b, "pointer.relative", 1);
    xwKeyBool(b, "readonly", 0);
    xwKeyBool(b, "sharing", 0);
    xwKeyBool(b, "lock", 0);
    xwKeyBool(b, "client-shutdown", 0);
    /* the selections are synchronized both ways, fetched when pasted */
    xwPutStr(b, "clipboard");
    xwDictOpen(b);
    xwKeyBool(b, "enabled", 1);
    xwKeyBool(b, "notifications", 0);
    xwKeyStr(b, "direction", "both");
    xwPutStr(b, "selections");
    xwListOpen(b);
    xwPutStr(b, "CLIPBOARD");
    xwPutStr(b, "PRIMARY");
    xwClose(b);
    xwPutStr(b, "preferred-targets");
    xwListOpen(b);
    xwPutStr(b, "UTF8_STRING");
    xwPutStr(b, "TEXT");
    xwPutStr(b, "STRING");
    xwPutStr(b, "text/plain");
    xwClose(b);
    xwClose(b);
    xwKeyPair(b, "actual_desktop_size", rfbScreen.width, rfbScreen.height);
    xwKeyPair(b, "root_window_size", rfbScreen.width, rfbScreen.height);
    xwKeyPair(b, "desktop_size", rfbScreen.width, rfbScreen.height);
    /*
     * The windows live on the client's desktop, wherever it puts them: a
     * client told its screen is bigger than ours would scale them to fit.
     */
    xwKeyPair(b, "max_desktop_size", maxw, maxh);
    xwKeyStr(b, "encoding", "rgb");
    xwPutStr(b, "encodings");
    xwDictOpen(b);
    xwPutStr(b, "");
    xwListOpen(b);
    xwPutStr(b, "rgb");
    xwClose(b);
    xwPutStr(b, "core");
    xwListOpen(b);
    xwPutStr(b, "rgb24");
    xwPutStr(b, "rgb32");
    xwClose(b);
    xwClose(b);
    xwClose(b);
    xpraSend(c);
}

/* what a client says it is, for whoever asks who is attached */
static void
xpraLabel(XpraClient *c, XwValue *caps)
{
    char type[64], host[64];

    xwStr(xwGet(caps, "client_type"), type, sizeof(type));
    xwStr(xwGet(caps, "hostname"), host, sizeof(host));
    if (type[0] && host[0])
	snprintf(c->label, sizeof(c->label), "%s on %s (%s)", type, host, c->name);
    else if (type[0] || host[0])
	snprintf(c->label, sizeof(c->label), "%s (%s)", type[0] ? type : host,
		 c->name);
    else
	snprintf(c->label, sizeof(c->label), "%s", c->name);
}

static void
xpraHandleHello(XpraClient *c, XwValue *p)
{
    XwValue *caps = xwItem(p, 1), *v;
    char request[32];

    if (c->hello || !caps || caps->type != XW_DICT) {
	xpraDisconnect(c, "invalid hello");
	return;
    }
    c->hello = TRUE;
    v = xwGet(caps, "lz4");
    c->lz4 = xwListHas(xwGet(caps, "compressors"), "lz4") ||
	(v && (v->type == XW_DICT || xwBool(v, 0)));
    /* pointer shapes go as plain pixels: every client takes those */
    v = xwGet(xwGet(caps, "cursor"), "encodings");
    c->cursors = xwBool(xwGet(caps, "cursors"), 0) &&
	(!v || xwListHas(v, "raw"));
    if (!xwGet(caps, "rencodeplus") &&
	!xwListHas(xwGet(caps, "encoders"), "rencodeplus")) {
	xpraDisconnect(c, "this server speaks rencodeplus only");
	return;
    }
    /* it chooses the applications it is shown */
    c->apps = xwBool(xwGet(caps, "tightvnc.apps"), 0);
    /* it runs chanfs: programs here can lend it files */
    c->files = xwInt(xwGet(caps, "tightvnc.files"), 0) >= XPRA_FILES_VERSION;
    xpraLabel(c, caps);

    xwStr(xwGet(caps, "request"), request, sizeof(request));
    xpraSendHello(c, request[0] && c->apps);
    if (c->dead)
	return;
    if (request[0]) {
	/* "xpra info", "xpra id", ...: the hello is the answer */
	c->closing = TRUE;
	xpraWrite(c);
	return;
    }

    /* a UI client dropped since the last safe point goes first */
    xpraDetach();
    if (xpraUI && xpraUI != c) {
	xpraDisconnect(xpraUI, "a new client has connected");
	/* ...as does one that telling it why was too much for */
	xpraDetach();
	xpraClipRelease();
    }
    xpraForgetAll();
    xpraUI = c;
    c->ui = TRUE;
    /* what was chosen was the client before's: this one starts afresh */
    xpraChooseNone(!c->apps);
    xpraClipHello(caps);
    rfbLog("xpra: %s attached%s\n", c->name,
	   c->apps ? ", choosing the applications it is shown" : "");
    xpraScan();
    xpraBegin("startup-complete");
    xpraSend(c);
    xpraSendApps(c, TRUE);
    xpraClipAttached();
    xpraWrite(c);
    xpraSchedule(XPRA_DEFER_MS);
}

static void
xpraDispatch(XpraClient *c, XwValue *p)
{
    XwValue *type = xwItem(p, 0);

    if (xwIsStr(type, "hello")) {
	xpraHandleHello(c, p);
	return;
    }
    if (xwIsStr(type, "disconnect") || xwIsStr(type, "connection-lost")) {
	xpraCloseClient(c, "the client disconnected");
	return;
    }
    if (xwIsStr(type, "ping")) {
	xpraBegin("ping_echo");
	xwPutInt(&xpraPkt, xwInt(xwItem(p, 1), 0));
	xwPutInt(&xpraPkt, 0);
	xwPutInt(&xpraPkt, 0);
	xwPutInt(&xpraPkt, 0);
	xwPutInt(&xpraPkt, -1);
	xpraSend(c);
	if (!c->dead)
	    xpraWrite(c);
	return;
    }
    /* everything else is for the client showing the windows */
    if (!c->hello || c != xpraUI)
	return;

    if (xpraClipDispatch(p) || xpraFilesDispatch(p))
	return;
    if (xwIsStr(type, "damage-sequence")) {
	/* seq, wid, width, height, decode time, message */
	if (c->unacked > 0)
	    c->unacked--;
	c->lastAck = GetTimeInMillis();
	if (xwInt(xwItem(p, 5), 0) < 0) {
	    XpraWin *win = xpraFindWin((int)xwInt(xwItem(p, 2), 0));

	    /* it could not draw that: all of the window again */
	    if (win)
		win->refresh = TRUE;
	}
	xpraSchedule(1);
    } else if (xwIsStr(type, "pointer")) {
	/* device, sequence, wid, position, properties */
	xpraHandlePointer(xwItem(p, 3), xwItem(p, 4), 0, FALSE);
    } else if (xwIsStr(type, "pointer-button")) {
	/* device, sequence, wid, button, pressed, position, properties */
	xpraHandlePointer(xwItem(p, 3), xwItem(p, 6),
			  (int)xwInt(xwItem(p, 4), 0), xwBool(xwItem(p, 5), 0));
    } else if (xwIsStr(type, "pointer-position")) {
	/* wid, position, modifiers, buttons */
	xpraHandlePointer(xwItem(p, 1), xwItem(p, 2), 0, FALSE);
    } else if (xwIsStr(type, "button-action")) {
	/* wid, button, pressed, position, modifiers, buttons */
	xpraHandlePointer(xwItem(p, 1), xwItem(p, 4),
			  (int)xwInt(xwItem(p, 2), 0), xwBool(xwItem(p, 3), 0));
    } else if (xwIsStr(type, "key-action")) {
	xpraHandleKey(p);
    } else if (xwIsStr(type, "focus")) {
	xpraHandleFocus(p);
    } else if (xwIsStr(type, "map-window")) {
	xpraHandleGeometry(p, TRUE);
    } else if (xwIsStr(type, "configure-window")) {
	xpraHandleGeometry(p, FALSE);
    } else if (xwIsStr(type, "unmap-window")) {
	XpraWin *win = xpraFindWin((int)xwInt(xwItem(p, 1), 0));

	if (win && !win->or)
	    win->mapped = FALSE;
    } else if (xwIsStr(type, "close-window")) {
	xpraHandleClose(p);
    } else if (xwIsStr(type, "buffer-refresh")) {
	int wid = (int)xwInt(xwItem(p, 1), -1);
	XpraWin *win;

	for (win = xpraWins; win; win = win->next) {
	    if (win->sent && (wid <= 0 || win->wid == wid))
		win->refresh = TRUE;
	}
	xpraSchedule(XPRA_DEFER_MS);
    } else if (xwIsStr(type, "select-applications")) {
	xpraHandleSelect(c, p);
    }
    /* the rest (keymaps, clipboard, logging...) is not acted upon */
}


/****************************************************************************/
/* input from the sockets */

static void
xpraParse(XpraClient *c)
{
    size_t pos = 0;

    while (!c->dead && !c->closing && c->in.len - pos >= XW_HEADER_SIZE) {
	const unsigned char *p = c->in.data + pos;
	const unsigned char *data;
	size_t len;
	XwHeader h;
	XwValue *v;
	int i;

	if (xwParseHeader(p, &h) < 0) {
	    rfbLog("xpra: %s: not a packet header: %02x %02x %02x %02x %02x "
		   "%02x %02x %02x (at %lu of %lu)\n", c->name, p[0], p[1], p[2],
		   p[3], p[4], p[5], p[6], p[7], (unsigned long)pos,
		   (unsigned long)c->in.len);
	    xpraCloseClient(c, "not an xpra client");
	    return;
	}
	if (h.flags & XW_FLAG_CIPHER) {
	    xpraDisconnect(c, "encryption is not supported");
	    break;
	}
	if (h.size > (c->hello ? XPRA_MAX_PACKET : XPRA_MAX_FIRST_PACKET)) {
	    xpraDisconnect(c, "packet too large");
	    break;
	}
	if (c->in.len - pos - XW_HEADER_SIZE < h.size)
	    break;			/* not all here yet */
	data = p + XW_HEADER_SIZE;
	len = (size_t)h.size;
	pos += XW_HEADER_SIZE + len;

	if (h.level & XW_LEVEL_LZ4) {
	    long size = xwLz4Size(data, len);

	    xwBufReset(&xpraPlain);
	    if (size < 0 || size > XPRA_MAX_PACKET ||
		!xwBufReserve(&xpraPlain, (size_t)size + 1) ||
		xwLz4Decompress(data, len, xpraPlain.data, (size_t)size) != size) {
		xpraDisconnect(c, "invalid compressed packet");
		break;
	    }
	    data = xpraPlain.data;
	    len = (size_t)size;
	} else if (h.level != 0) {
	    xpraDisconnect(c, "compression not supported (lz4 is)");
	    break;
	}

	if (h.index > 0) {
	    /* a raw chunk: an item of the packet that follows */
	    if (c->haveChunk[h.index] || c->nChunks >= 4) {
		xpraDisconnect(c, "invalid raw packet");
		break;
	    }
	    xwBufReset(&c->chunk[h.index]);
	    xwBufAppend(&c->chunk[h.index], data, len);
	    if (c->chunk[h.index].failed) {
		xpraCloseClient(c, "out of memory");
		return;
	    }
	    c->haveChunk[h.index] = TRUE;
	    c->nChunks++;
	    continue;
	}

	if (!(h.flags & XW_FLAG_RENCODEPLUS)) {
	    xpraDisconnect(c, "this server speaks rencodeplus only");
	    break;
	}
	xwArenaReset(xpraArena);
	v = xwDecode(xpraArena, data, len);
	if (!v || v->type != XW_LIST || !v->first ||
	    (v->first->type != XW_STR && v->first->type != XW_BYTES)) {
	    xpraDisconnect(c, "invalid packet");
	    break;
	}
	for (i = 1; i < XW_MAX_CHUNKS; i++) {
	    if (c->haveChunk[i]) {
		XwValue *item = xwItem(v, i);

		if (item) {
		    item->type = XW_BYTES;
		    item->s = c->chunk[i].data;
		    item->n = c->chunk[i].len;
		    item->first = NULL;
		}
	    }
	}
	xpraDispatch(c, v);
	for (i = 1; i < XW_MAX_CHUNKS; i++) {
	    if (c->haveChunk[i]) {
		c->haveChunk[i] = FALSE;
		xwBufFree(&c->chunk[i]);
	    }
	}
	c->nChunks = 0;
    }
    if (!c->dead)
	xwBufConsume(&c->in, pos);
}

static void
xpraRead(XpraClient *c)
{
    size_t got = 0;

    while (!c->dead && got < XPRA_READ_AT_ONCE) {
	int n;

	if (!xwBufReserve(&c->in, 65536)) {
	    xpraCloseClient(c, "out of memory");
	    return;
	}
	n = recv(c->sock, (char *)c->in.data + c->in.len, 65536, 0);
	if (n > 0) {
	    c->in.len += (size_t)n;
	    got += (size_t)n;
	    if (n < 65536)
		break;
	} else if (n == 0) {
	    /* "xpra list" connects and leaves: not worth a line in the log */
	    xpraCloseClient(c, c->ui ? "connection closed" : NULL);
	    return;
	} else if (errno == EINTR) {
	    continue;
	} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
	    break;
	} else {
	    xpraCloseClient(c, strerror(errno));
	    return;
	}
    }
    if (c->closing) {
	/* nothing more is wanted from it */
	c->in.len = 0;
	return;
    }
    xpraParse(c);
}

static void
xpraNewClient(int listener, Bool tcp)
{
    XpraClient *c;
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);
    const int one = 1;
    int sock;

    sock = accept(listener, tcp ? (struct sockaddr *)&addr : NULL,
		  tcp ? &addrlen : NULL);
    if (sock < 0)
	return;
    /*
     * The core takes the fd first: it watches it from now on, or refuses
     * it (one at or above MAXSOCKS, which the main select never watches)
     * and has closed it.  Nothing is linked until nothing can fail.
     */
    if (xpraCore->addFd(sock) < 0)
	return;
    if (fcntl(sock, F_SETFL, O_NONBLOCK) < 0 ||
	!(c = (XpraClient *)calloc(1, sizeof(XpraClient)))) {
	xpraCore->closeFd(sock);
	return;
    }
    if (tcp) {
	setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (char *)&one, sizeof(one));
	sprintf(c->name, "%.40s:%d", inet_ntoa(addr.sin_addr),
		(int)ntohs(addr.sin_port));
    } else {
	sprintf(c->name, "local client %d", sock);
    }
    c->sock = sock;
    xwBufInit(&c->in);
    xwBufInit(&c->out);
    c->lastAck = GetTimeInMillis();
    c->next = xpraClients;
    xpraClients = c;
    FD_SET(sock, &xpraFds);
    if (sock > xpraMaxFd)
	xpraMaxFd = sock;
}

/*
 * Closed, and to be freed by xpraReap; why == NULL: closed by us, as
 * intended.  If it is the UI client, what it had stays until xpraDetach:
 * this is also called from inside xpraSend, whose callers go on using
 * their window records.
 */
static void
xpraDrop(XpraClient *c, const char *why)
{
    if (c->dead)
	return;
    c->dead = TRUE;
    if (why && (c->ui || !c->hello))
	rfbLog("xpra: %s: %s\n", c->name, why);
    FD_CLR(c->sock, &xpraFds);
    xpraCore->closeFd(c->sock);
    c->sock = -1;
}

/*
 * What the UI client had goes - its windows, its selections, what it
 * chose, the keys and buttons it held down - once xpraUI no longer points
 * at it.
 */
static void
xpraRelease(void)
{
    xpraClipRelease();
    xpraFilesCloseAll();
    xpraForgetAll();
    /* what it chose was its own */
    xpraChooseNone(TRUE);
    /* nothing it held down stays down */
    KbdReleaseAllKeys();
    if (xpraButtonMask) {
	int x, y;

	xpraButtonMask = 0;
	GetSpritePosition(&x, &y);
	PtrAddEvent(0, x, y, NULL);
    }
}

/*
 * The UI client has been dropped: what it had goes (xpraRelease).  Only
 * where nothing holds a window record: from xpraCloseClient, at the end of
 * the timer's round, before a new client takes over, and before xpraReap
 * frees the client (so xpraUI never points at one that was freed).
 */
static void
xpraDetach(void)
{
    XpraClient *c = xpraUI;

    if (!c || !c->dead)
	return;
    rfbLog("xpra: %s detached\n", c->name);
    xpraUI = NULL;
    xpraRelease();
}

/* why == NULL: closed by us, as intended */
static void
xpraCloseClient(XpraClient *c, const char *why)
{
    xpraDrop(c, why);
    xpraDetach();
}

static void
xpraReap(void)
{
    XpraClient **prev = &xpraClients, *c;
    int i;

    xpraDetach();
    while ((c = *prev)) {
	if (!c->dead) {
	    prev = &c->next;
	    continue;
	}
	*prev = c->next;
	xwBufFree(&c->in);
	xwBufFree(&c->out);
	for (i = 0; i < XW_MAX_CHUNKS; i++)
	    xwBufFree(&c->chunk[i]);
	free(c);
    }
}


/****************************************************************************/
/*
 * Files: a program in the session (xpra-player) lends the viewer a tree of
 * files - to play a video that is here with a player there - as a chanfs
 * provider (the libfuse fork's chanfs/ and include/chanfs_proto.h) whose
 * messages go through the Xpra connection to the chanfs the viewer runs.
 * Nothing is read here: no file is read in the X server, and the messages
 * pass as they are.
 *
 * The program connects to the relay's files socket - abstract, named in
 * the root window's _TIGHTVNC_FILES ("@NAME") - and sends one line,
 * "chanfs1 PATH\n" (PATH: what the viewer is to play, may be empty).  The
 * relay answers "ok N\n" (N: the channel) if the client attached takes
 * files ("tightvnc.files" in its hello), else "no WHY\n", and closes.
 * After "ok" bytes go both ways as they come:
 *   to the client    ["chanfs-open", N, PATH], ["chanfs", N, bytes],
 *                    ["chanfs-close", N] (the program has gone)
 *   from the client  ["chanfs", N, bytes], ["chanfs-close", N]
 * Only the server's own user may connect (SO_PEERCRED).  A channel is the
 * attached client's: it closes when that client goes, and at a reload.
 */

#define XPRA_FILES_LINE		4200	/* bytes of the first line, at most */
#define XPRA_FILES_CHUNK	(256 * 1024)	/* in one "chanfs" packet */
#define XPRA_FILES_MAX_OUT	(16 * 1024 * 1024)	/* unwritten to a program */

typedef struct _XpraChan {
    struct _XpraChan *next;
    int fd;
    int id;
    Bool open;				/* answered "ok" */
    Bool dead;				/* closed; freed by xpraFilesReap */
    XwBuf in;				/* the first line, until it is whole */
    XwBuf out;				/* to be written, from outPos */
    size_t outPos;
} XpraChan;

static int xpraFilesSock = -1;
static char xpraFilesName[64];		/* abstract: no NUL in front here */
static Bool xpraFilesShown;		/* in the root window's property */
static XpraChan *xpraChans = NULL;
static int xpraChanLast = 0;
static Atom atomTIGHTVNC_FILES;

static void
xpraFilesWatch(int fd)
{
    FD_SET(fd, &xpraFds);
    if (fd > xpraMaxFd)
	xpraMaxFd = fd;
}

/* the files socket: from attach; nothing fails the relay if it cannot be */
static void
xpraFilesListen(void)
{
    struct sockaddr_un addr;
    socklen_t len;
    size_t n;
    int fd;

    snprintf(xpraFilesName, sizeof(xpraFilesName), "tightvnc-files-%s",
	     xpraCore->instance);
    n = strlen(xpraFilesName);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path + 1, xpraFilesName, n);
    len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || xpraCore->addFd(fd) < 0) {
	rfbLog("xpra: no files socket: %s\n", fd < 0 ? strerror(errno) :
	       "too many open files");
	xpraFilesName[0] = '\0';
	return;
    }
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
	bind(fd, (struct sockaddr *)&addr, len) < 0 || listen(fd, 8) < 0) {
	rfbLog("xpra: no files socket: %s\n", strerror(errno));
	xpraCore->closeFd(fd);
	xpraFilesName[0] = '\0';
	return;
    }
    xpraFilesSock = fd;
    xpraFilesShown = FALSE;
    xpraFilesWatch(fd);
}

/* its name in the root window: once there is one, again after a reset */
static void
xpraFilesShow(void)
{
    char value[sizeof(xpraFilesName) + 1];

    if (xpraFilesShown || !xpraFilesName[0] || screenInfo.numScreens < 1 ||
	!WindowTable[0])
	return;
    sprintf(value, "@%s", xpraFilesName);
    if (ChangeWindowProperty(WindowTable[0], atomTIGHTVNC_FILES, XA_STRING, 8,
			     PropModeReplace, (unsigned long)strlen(value),
			     (pointer)value, TRUE) == Success)
	xpraFilesShown = TRUE;
}

static void
xpraChanClose(XpraChan *ch, Bool tell)
{
    if (ch->dead)
	return;
    if (tell && ch->open && xpraUI && !xpraUI->dead && !xpraUI->closing) {
	xpraBegin("chanfs-close");
	xwPutInt(&xpraPkt, ch->id);
	xpraSend(xpraUI);
    }
    ch->dead = TRUE;
    FD_CLR(ch->fd, &xpraFds);
    xpraCore->closeFd(ch->fd);
    ch->fd = -1;
}

static void
xpraFilesReap(void)
{
    XpraChan **prev = &xpraChans, *ch;

    while ((ch = *prev)) {
	if (!ch->dead) {
	    prev = &ch->next;
	    continue;
	}
	*prev = ch->next;
	xwBufFree(&ch->in);
	xwBufFree(&ch->out);
	free(ch);
    }
}

/* every channel: the client they were for has gone */
static void
xpraFilesCloseAll(void)
{
    XpraChan *ch;

    for (ch = xpraChans; ch; ch = ch->next)
	xpraChanClose(ch, FALSE);
    xpraFilesReap();
}

static void
xpraChanWrite(XpraChan *ch)
{
    while (!ch->dead && ch->outPos < ch->out.len) {
	ssize_t n = send(ch->fd, (char *)ch->out.data + ch->outPos,
			 ch->out.len - ch->outPos, MSG_NOSIGNAL);

	if (n > 0)
	    ch->outPos += (size_t)n;
	else if (n < 0 && errno == EINTR)
	    continue;
	else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
	    break;
	else {
	    xpraChanClose(ch, TRUE);
	    return;
	}
    }
    if (ch->outPos >= ch->out.len) {
	ch->out.len = 0;
	ch->outPos = 0;
    } else {
	if (ch->outPos > 1024 * 1024) {
	    xwBufConsume(&ch->out, ch->outPos);
	    ch->outPos = 0;
	}
	xpraSchedule(XPRA_DEFER_MS);
    }
}

static void
xpraChanQueue(XpraChan *ch, const void *p, size_t n)
{
    if (ch->dead)
	return;
    if (ch->out.len - ch->outPos + n > XPRA_FILES_MAX_OUT) {
	rfbLog("xpra: files channel %d: the program does not read\n", ch->id);
	xpraChanClose(ch, TRUE);
	return;
    }
    xwBufAppend(&ch->out, p, n);
    if (ch->out.failed) {
	xpraChanClose(ch, TRUE);
	return;
    }
    xpraChanWrite(ch);
}

static void
xpraFilesAccept(void)
{
    struct {				/* struct ucred, without _GNU_SOURCE */
	int pid;
	unsigned int uid, gid;
    } cred;
    socklen_t credLen = sizeof(cred);
    XpraChan *ch;
    int fd = accept(xpraFilesSock, NULL, NULL);

    if (fd < 0 || xpraCore->addFd(fd) < 0)
	return;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &credLen) < 0 ||
	credLen < sizeof(cred) || cred.uid != (unsigned int)getuid() ||
	fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
	!(ch = (XpraChan *)calloc(1, sizeof(XpraChan)))) {
	xpraCore->closeFd(fd);
	return;
    }
    ch->fd = fd;
    xwBufInit(&ch->in);
    xwBufInit(&ch->out);
    ch->next = xpraChans;
    xpraChans = ch;
    xpraFilesWatch(fd);
}

/* bytes from the program, after "ok": to the client as they are */
static void
xpraChanForward(XpraChan *ch, const unsigned char *p, size_t n)
{
    while (n > 0 && !ch->dead) {
	size_t k = n < XPRA_FILES_CHUNK ? n : XPRA_FILES_CHUNK;

	if (!xpraUI || xpraUI->dead || xpraUI->closing) {
	    xpraChanClose(ch, FALSE);
	    return;
	}
	xpraBegin("chanfs");
	xwPutInt(&xpraPkt, ch->id);
	xwPutBytes(&xpraPkt, p, k);
	xpraSend(xpraUI);
	p += k;
	n -= k;
    }
}

/* the first line, whole: ch->in has it, and perhaps what came after it */
static void
xpraChanFirstLine(XpraChan *ch, size_t lineLen)
{
    const char *line = (const char *)ch->in.data;
    const char *why = NULL;
    char reply[64];
    size_t pathLen;

    if (lineLen < 7 || strncmp(line, "chanfs1", 7) != 0 ||
	(lineLen > 7 && line[7] != ' '))
	why = "not a chanfs channel";
    else if (!xpraUI || xpraUI->dead || xpraUI->closing)
	why = "no Xpra client is attached";
    else if (!xpraUI->files)
	why = "the Xpra client attached does not take files";
    if (why) {
	snprintf(reply, sizeof(reply), "no %s\n", why);
	send(ch->fd, reply, strlen(reply), MSG_NOSIGNAL | MSG_DONTWAIT);
	xpraChanClose(ch, FALSE);
	return;
    }
    if (++xpraChanLast <= 0)
	xpraChanLast = 1;
    ch->id = xpraChanLast;
    ch->open = TRUE;
    pathLen = lineLen > 8 ? lineLen - 8 : 0;
    xpraBegin("chanfs-open");
    xwPutInt(&xpraPkt, ch->id);
    if (xpraValidUtf8((const unsigned char *)line + 8, pathLen))
	xwPutStrN(&xpraPkt, line + 8, pathLen);
    else
	xwPutBytes(&xpraPkt, line + 8, pathLen);
    xpraSend(xpraUI);
    rfbLog("xpra: files channel %d to %s\n", ch->id, xpraUI->name);
    snprintf(reply, sizeof(reply), "ok %d\n", ch->id);
    xpraChanQueue(ch, reply, strlen(reply));
    /* what came with the line is the program's first message */
    if (!ch->dead && ch->in.len > lineLen + 1)
	xpraChanForward(ch, ch->in.data + lineLen + 1, ch->in.len - lineLen - 1);
    xwBufFree(&ch->in);
}

static void
xpraChanRead(XpraChan *ch)
{
    static unsigned char buf[XPRA_FILES_CHUNK];
    size_t got = 0;

    while (!ch->dead && got < XPRA_READ_AT_ONCE) {
	ssize_t n;

	if (ch->open) {
	    n = recv(ch->fd, buf, sizeof(buf), 0);
	} else {
	    if (!xwBufReserve(&ch->in, XPRA_FILES_LINE)) {
		xpraChanClose(ch, FALSE);
		return;
	    }
	    n = recv(ch->fd, (char *)ch->in.data + ch->in.len,
		     XPRA_FILES_LINE - ch->in.len, 0);
	}
	if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN &&
		       errno != EWOULDBLOCK)) {
	    xpraChanClose(ch, TRUE);
	    return;
	}
	if (n < 0) {
	    if (errno == EINTR)
		continue;
	    return;
	}
	got += (size_t)n;
	if (ch->open) {
	    xpraChanForward(ch, buf, (size_t)n);
	} else {
	    unsigned char *nl;

	    ch->in.len += (size_t)n;
	    nl = memchr(ch->in.data, '\n', ch->in.len);
	    if (nl)
		xpraChanFirstLine(ch, (size_t)(nl - ch->in.data));
	    else if (ch->in.len >= XPRA_FILES_LINE)
		xpraChanClose(ch, FALSE);
	}
    }
    if (xpraUI && !xpraUI->dead)
	xpraWrite(xpraUI);
}

static XpraChan *
xpraFindChan(long long id)
{
    XpraChan *ch;

    for (ch = xpraChans; ch; ch = ch->next)
	if (!ch->dead && ch->open && ch->id == id)
	    return ch;
    return NULL;
}

/* a packet of the files' from the client attached? */
static Bool
xpraFilesDispatch(XwValue *p)
{
    XwValue *type = xwItem(p, 0);
    XpraChan *ch;

    if (xwIsStr(type, "chanfs")) {
	XwValue *v = xwItem(p, 2);

	ch = xpraFindChan(xwInt(xwItem(p, 1), 0));
	if (ch && v && (v->type == XW_BYTES || v->type == XW_STR))
	    xpraChanQueue(ch, v->s, v->n);
	return TRUE;
    }
    if (xwIsStr(type, "chanfs-close")) {
	ch = xpraFindChan(xwInt(xwItem(p, 1), 0));
	if (ch)
	    xpraChanClose(ch, FALSE);
	return TRUE;
    }
    return FALSE;
}

/* from the timer: what could not be written yet */
static void
xpraFilesFlush(void)
{
    XpraChan *ch;

    for (ch = xpraChans; ch; ch = ch->next)
	if (!ch->dead && ch->outPos < ch->out.len)
	    xpraChanWrite(ch);
}

/* from xpraModCheckFds, with the select's answer */
static void
xpraFilesCheck(fd_set *fds)
{
    XpraChan *ch;

    if (xpraFilesSock >= 0 && FD_ISSET(xpraFilesSock, fds))
	xpraFilesAccept();
    for (ch = xpraChans; ch; ch = ch->next)
	if (!ch->dead && ch->fd >= 0 && FD_ISSET(ch->fd, fds))
	    xpraChanRead(ch);
    xpraFilesReap();
}

/* at detach: the socket and its name go (the next image makes them again) */
static void
xpraFilesStop(void)
{
    xpraFilesCloseAll();
    if (xpraFilesSock >= 0) {
	FD_CLR(xpraFilesSock, &xpraFds);
	xpraCore->closeFd(xpraFilesSock);
	xpraFilesSock = -1;
    }
    if (xpraFilesShown && screenInfo.numScreens > 0 && WindowTable[0])
	DeleteProperty(WindowTable[0], atomTIGHTVNC_FILES);
    xpraFilesShown = FALSE;
    xpraFilesName[0] = '\0';
}


/* called (through the core) from ProcessInputEvents */
static void
xpraModCheckFds(void)
{
    XpraClient *c, *next;
    struct timeval tv;
    fd_set fds;
    int n;

    if (xpraMaxFd < 0 || xpraBusy)
	return;
    xpraFilesShow();
    memcpy((char *)&fds, (char *)&xpraFds, sizeof(fd_set));
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    n = select(xpraMaxFd + 1, &fds, NULL, NULL, &tv);
    if (n <= 0)
	return;
    xpraBusy = TRUE;
    if (xpraCore->unixListener >= 0 && FD_ISSET(xpraCore->unixListener, &fds))
	xpraNewClient(xpraCore->unixListener, FALSE);
    if (xpraCore->tcpListener >= 0 && FD_ISSET(xpraCore->tcpListener, &fds))
	xpraNewClient(xpraCore->tcpListener, TRUE);
    for (c = xpraClients; c; c = next) {
	next = c->next;
	if (!c->dead && c->sock >= 0 && FD_ISSET(c->sock, &fds))
	    xpraRead(c);
    }
    xpraFilesCheck(&fds);
    xpraReap();
    xpraBusy = FALSE;
}


/****************************************************************************/
/*
 * The module: what the core calls (xpra_mod.h).  It is prepared once
 * loaded, then attached; a server reset comes through generation, and the
 * screen through screenInit.  Detach is for an image that is to be
 * replaced; at exit the core calls nothing here.
 */

#define XPRA_ATOM(name) MakeAtom(name, strlen(name), TRUE)

/* the atoms of the windows' properties: MakeAtom gives the same by name */
static void
xpraAtoms(void)
{
    atomWM_STATE = XPRA_ATOM("WM_STATE");
    atomWM_PROTOCOLS = XPRA_ATOM("WM_PROTOCOLS");
    atomWM_DELETE_WINDOW = XPRA_ATOM("WM_DELETE_WINDOW");
    atomNET_WM_NAME = XPRA_ATOM("_NET_WM_NAME");
    atomUTF8_STRING = XPRA_ATOM("UTF8_STRING");
    atomNET_WM_WINDOW_TYPE = XPRA_ATOM("_NET_WM_WINDOW_TYPE");
    atomNET_WM_PID = XPRA_ATOM("_NET_WM_PID");
    atomTYPE_NORMAL = XPRA_ATOM("_NET_WM_WINDOW_TYPE_NORMAL");
    atomTYPE_DIALOG = XPRA_ATOM("_NET_WM_WINDOW_TYPE_DIALOG");
    atomCOMPOUND_TEXT = XPRA_ATOM("COMPOUND_TEXT");
    atomTIGHTVNC_FILES = XPRA_ATOM("_TIGHTVNC_FILES");
}

/*
 * Before anything else, and before the core changes anything: what this
 * image needs of its own.  Nothing outside it is made or changed - no fd,
 * no window, no timer, no client, no packet - so a failure here leaves
 * the server as it was.  Fails with why if the core's table is not the one
 * this module was built for.
 */
static int
xpraModPrepare(XpraCore *core, const XpraImage *image, char *why,
	       size_t whyLen)
{
    if (!core || core->magic != XPRA_CORE_MAGIC || core->abi != XPRA_MOD_ABI ||
	core->size != sizeof(XpraCore) || core->appSize != sizeof(XpraApp) ||
	core->connSize != sizeof(XpraConn) ||
	core->imageSize != sizeof(XpraImage) || core->nApps != MAXCLIENTS) {
	snprintf(why, whyLen, "the core's table does not match this relay");
	return -1;
    }
    xpraCore = core;
    xpraApps = core->apps;
    xpraImage = *image;
    xwBufInit(&xpraPkt);
    xwBufInit(&xpraPix);
    xwBufInit(&xpraZ);
    xwBufInit(&xpraPlain);
    xpraArena = xwArenaNew();
    if (!xpraArena) {
	snprintf(why, whyLen, "out of memory");
	return -1;
    }
    xpraAtoms();
    xpraClipInit();
    memset(xpraUi, 0, sizeof(xpraUi));
    return 0;
}

/*
 * The core hands this image the connections the image before it gave up,
 * or none (at start-up): the listening sockets are watched, connections
 * still before their hello go on here.  It may not fail: a connection it
 * has no memory for is closed, and the rest go on.
 */
static void
xpraModAttach(XpraHandover *h)
{
    WindowPtr pWin;
    int i;

    FD_ZERO(&xpraFds);
    xpraMaxFd = -1;
    if (xpraCore->unixListener >= 0) {
	FD_SET(xpraCore->unixListener, &xpraFds);
	if (xpraCore->unixListener > xpraMaxFd)
	    xpraMaxFd = xpraCore->unixListener;
    }
    if (xpraCore->tcpListener >= 0) {
	FD_SET(xpraCore->tcpListener, &xpraFds);
	if (xpraCore->tcpListener > xpraMaxFd)
	    xpraMaxFd = xpraCore->tcpListener;
    }

    for (i = 0; i < h->n; i++) {
	XpraConn *e = &h->conn[i];
	XpraClient *c;

	if (e->kind != XPRA_CONN_ADOPT)
	    continue;
	c = (XpraClient *)calloc(1, sizeof(XpraClient));
	if (!c) {
	    xpraCore->closeFd(e->fd);
	    free(e->in);
	    free(e->out);
	    rfbLog("xpra: %s: closed at the reload (out of memory)\n", e->name);
	    continue;
	}
	c->sock = e->fd;
	snprintf(c->name, sizeof(c->name), "%s", e->name);
	c->in.data = e->in;
	c->in.len = e->inLen;
	c->in.cap = e->inCap;
	c->in.failed = 0;
	c->out.data = e->out;
	c->out.len = e->outLen;
	c->out.cap = e->outCap;
	c->out.failed = 0;
	c->outPos = e->outPos;
	c->lastAck = GetTimeInMillis();
	c->next = xpraClients;
	xpraClients = c;
	FD_SET(c->sock, &xpraFds);
	if (c->sock > xpraMaxFd)
	    xpraMaxFd = c->sock;
	/*
	 * Before its hello, what it sent is less than a whole packet: the
	 * rest wakes the select when it comes.  What it was to be sent
	 * goes out from the timer.
	 */
	if (c->outPos < c->out.len)
	    xpraSchedule(XPRA_DEFER_MS);
    }

    /* at start-up the screen comes later: xpraModScreenInit */
    if (screenInfo.numScreens > 0) {
	REGION_INIT(screenInfo.screens[0], &xpraDamage, NullBox, 0);
	xpraDamageValid = TRUE;
    }

    /* the clipboard window of the image before, if it is still ours */
    if (xpraSelWinId) {
	pWin = (WindowPtr)LookupIDByType(xpraSelWinId, RT_WINDOW);
	if (!pWin || pWin->drawable.class != InputOnly ||
	    pWin->parent != WindowTable[0] || CLIENT_ID(xpraSelWinId) != 0)
	    xpraCore->selWin = 0;
    }

    xpraUI = NULL;
    xpraClipOn = FALSE;
    xpraAllChosen = TRUE;
    xpraFilesListen();
}

/*
 * This image is to be replaced: everything it has is let go of, and its
 * connections handed to the core, without a packet queued - the core
 * writes what was queued for each, tells the client attached why it goes
 * ("server upgrade"), and gives a connection still before its hello to the
 * next image.  Atoms, the clipboard window and the application table are
 * left: the server's and the core's.  It allocates nothing.
 */
static void
xpraModDetach(XpraHandover *h)
{
    XpraClient *c;

    xpraBusy = TRUE;
    /* a UI client dropped since the last round, as the timer would */
    xpraDetach();
    if (xpraUI) {
	/* the one attached: nothing more is queued for it */
	xpraUI = NULL;
	xpraRelease();
    } else {
	xpraClipRelease();
	xpraForgetAll();
    }

    for (c = xpraClients; c; c = c->next) {
	XpraConn *e;
	int kind;

	if (c->dead)
	    continue;
	if (c->out.failed) {
	    xpraDrop(c, NULL);
	    continue;
	}
	if (!c->hello && !c->closing) {
	    if (c->nChunks > 0) {
		/* no real client sends those before its hello */
		xpraDrop(c, NULL);
		rfbLog("xpra: %s: closed at the reload (raw chunks before its "
		       "hello)\n", c->name);
		continue;
	    }
	    kind = XPRA_CONN_ADOPT;
	} else if (c->closing) {
	    kind = XPRA_CONN_DRAIN;		/* told why already, or answered */
	} else {
	    kind = XPRA_CONN_UPGRADE;		/* the client attached */
	}
	if (h->n >= h->max) {
	    /* cannot be: every fd it has is below MAXSOCKS */
	    xpraDrop(c, NULL);
	    continue;
	}
	e = &h->conn[h->n++];
	memset(e, 0, sizeof(*e));
	e->fd = c->sock;
	e->kind = kind;
	snprintf(e->name, sizeof(e->name), "%s", c->name);
	e->out = c->out.data;
	e->outPos = c->outPos;
	e->outLen = c->out.len;
	e->outCap = c->out.cap;
	xwBufInit(&c->out);
	if (kind == XPRA_CONN_ADOPT) {
	    e->in = c->in.data;
	    e->inLen = c->in.len;
	    e->inCap = c->in.cap;
	    xwBufInit(&c->in);
	} else {
	    xwBufFree(&c->in);
	}
	/* freed by xpraReap with nothing closed: the fd is the core's now */
	c->sock = -1;
	c->dead = TRUE;
    }
    xpraReap();
    xpraFilesStop();

    xpraCore->timerCancel();
    xpraTimerSet = FALSE;
    if (xpraDamageValid) {
	REGION_UNINIT(screenInfo.screens[0], &xpraDamage);
	xpraDamageValid = FALSE;
    }
    xwBufFree(&xpraPkt);
    xwBufFree(&xpraPix);
    xwBufFree(&xpraZ);
    xwBufFree(&xpraPlain);
    xwArenaFree(xpraArena);
    xpraArena = NULL;
}

/*
 * A server reset: the windows are gone, so are the atoms and the timers,
 * and the screen's region is made again by xpraModScreenInit.  The Xpra
 * connections stay.
 */
static void
xpraModGeneration(void)
{
    xpraForgetAll();
    xpraBusy = FALSE;
    xpraTimerSet = FALSE;
    xpraButtonMask = 0;
    xpraFocusWid = 0;
    if (xpraDamageValid) {
	/* the macro uses no screen here: NEED_SCREEN_REGIONS is not set */
	REGION_UNINIT(NULL, &xpraDamage);
	xpraDamageValid = FALSE;
    }
    xpraAtoms();
    xpraClipInit();
    /* the root window is new: its name goes in again */
    xpraFilesShown = FALSE;
}

/* the screen exists, see rfbScreenInit */
static void
xpraModScreenInit(ScreenPtr pScreen)
{
    if (xpraDamageValid)
	REGION_UNINIT(pScreen, &xpraDamage);
    REGION_INIT(pScreen, &xpraDamage, NullBox, 0);
    xpraDamageValid = TRUE;
    if (xpraUI)
	xpraSchedule(XPRA_DEFER_MS);
}

/*
 * The four requests, from the core's trampolines.  The hook runs with
 * xpraBusy set, the dix's handler included: what it calls (UpdateCurrentTime
 * calls ProcessInputEvents) then handles no packet inside the request.
 */
static int
xpraModRequest(int (*hook)(ClientPtr), ClientPtr client)
{
    Bool busy = xpraBusy;
    int rc;

    xpraBusy = TRUE;
    rc = (*hook)(client);
    xpraBusy = busy;
    return rc;
}

static int
xpraModRequest0(ClientPtr client)
{
    return xpraModRequest(xpraSetSelectionOwner, client);
}

static int
xpraModRequest1(ClientPtr client)
{
    return xpraModRequest(xpraConvertSelection, client);
}

static int
xpraModRequest2(ClientPtr client)
{
    return xpraModRequest(xpraSendEvent, client);
}

static int
xpraModRequest3(ClientPtr client)
{
    return xpraModRequest(xpraChangeProperty, client);
}

/* what the core checks, then calls (xpra_mod.h) */
static const XpraModule xpraModule = {
    XPRA_MOD_MAGIC, XPRA_MOD_ABI, sizeof(XpraModule), sizeof(XpraCore),
    sizeof(XpraApp), sizeof(XpraConn), sizeof(XpraImage),
    XPRA_ABI_COUNT, xpraModAbiPrint, XPRA_HEADER_DIGEST,
    XVNCRELEASE, XVNCBUILD,
    xpraModPrepare, xpraModAttach, xpraModDetach, xpraModGeneration,
    xpraModScreenInit, xpraModCheckFds, xpraModAddDamage, xpraModTimer,
    { xpraModRequest0, xpraModRequest1, xpraModRequest2, xpraModRequest3 }
};

/*
 * The one name this module exports.  The layout table is computed here,
 * from the headers this module was built with: a module that took the
 * core's would defeat the core's check.
 */
__attribute__((visibility("default"))) const XpraModule *
xpraRelayEntry(void)
{
    static Bool filled = FALSE;

    if (!filled) {
	xpraAbiFill(xpraModAbiPrint);
	filled = TRUE;
    }
    return &xpraModule;
}
