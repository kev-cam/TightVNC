/*
 * The keys VNC viewers and Xpra clients type, on a keyboard XKB describes.
 *
 * They send keysyms, not keycodes.  A keysym is pressed on a key of the
 * current keymap (whatever a client has made of it since: setxkbmap de,
 * say) that has it in the current group, at the level the modifiers held
 * give, or that a change of the held modifiers can give: Shift, AltGr
 * (level 3) and the like are pressed or let go around the key, and put back
 * as they were after it.  Locked modifiers (Caps Lock, Num Lock) are left
 * as they are.  A keysym no key has is put on a key that has nothing,
 * which then has it for the rest of the session (or until the keys run out
 * and the oldest is taken again).  The keysym let go is let go on the key
 * it was pressed on.
 *
 * (Included by kbdptr.c, under XKB.)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 D. Kevin Cameron
 */

#include "xkbsrv.h"

extern Bool noXkbExtension;

/* the keysyms down, and the keys they went down on */
#define VNC_XKB_DOWN 64
static struct { KeySym sym; KeyCode code; } vncXkbDown[VNC_XKB_DOWN];

/* the keys given keysyms no key had, oldest first */
#define VNC_XKB_ADDED 64
static KeyCode vncXkbAdded[VNC_XKB_ADDED];
static int vncXkbNAdded;
static unsigned long vncXkbGeneration;

static Bool
vncXkbActive()
{
    return !noXkbExtension && kbdDevice && kbdDevice->key && kbdDevice->key->xkbInfo;
}

/* one key event, delivered at once (so that the state the next decision
   is made in is the one this made) */
static void
vncXkbKey(int type, int code, unsigned long time)
{
    xEvent ev;

    ev.u.u.type = type;
    ev.u.u.detail = code;
    ev.u.keyButtonPointer.time = time;
    mieqEnqueue(&ev);
    mieqProcessInputEvents();
}

/* the group a key's symbols are looked up in, for the state's group; -1
   for a key with none */
static int
vncXkbKeyGroup(XkbDescPtr xkb, int k, int group)
{
    int n = XkbKeyNumGroups(xkb, k);
    unsigned info;

    if (n <= 0)
	return -1;
    if (group < n)
	return group;
    info = XkbKeyGroupInfo(xkb, k);
    switch (XkbOutOfRangeGroupAction(info)) {
    case XkbRedirectIntoRange:
	group = XkbOutOfRangeGroupNumber(info);
	return group < n ? group : 0;
    case XkbClampIntoRange:
	return n - 1;
    default:
	return group % n;
    }
}

/* the level a key type gives with these modifiers */
static int
vncXkbLevel(XkbKeyTypePtr type, unsigned mods)
{
    int i;

    mods &= type->mods.mask;
    for (i = 0; i < type->map_count; i++)
	if (type->map[i].active && type->map[i].mods.mask == mods)
	    return type->map[i].level;
    return 0;
}

/* the modifiers a key sets while it is held (SetMods), at its first level */
static unsigned
vncXkbHeldMods(XkbDescPtr xkb, int k, int group)
{
    int g = vncXkbKeyGroup(xkb, k, group);
    XkbAction *act;

    if (g < 0 || !XkbKeyHasActions(xkb, k))
	return 0;
    act = XkbKeyActionEntry(xkb, k, 0, g);
    if (!act || act->type != XkbSA_SetMods)
	return 0;
    if (act->mods.flags & XkbSA_UseModMapMods)
	return xkb->map->modmap[k];
    return act->mods.mask;
}

/* a key that sets the modifier while held, not down already; 0 if none */
static int
vncXkbModKey(XkbDescPtr xkb, int group, unsigned mod)
{
    int k, best = 0;

    for (k = xkb->min_key_code; k <= xkb->max_key_code; k++) {
	unsigned m = vncXkbHeldMods(xkb, k, group);

	if (!(m & mod) || KEY_IS_PRESSED(k))
	    continue;
	if (m == mod)
	    return k;
	if (!best)
	    best = k;
    }
    return best;
}

static int
vncXkbBits(unsigned m)
{
    int n = 0;

    for (; m; m &= m - 1)
	n++;
    return n;
}

/*
 * The key and the modifiers to type the keysym with: the key, and in *mods
 * the held modifiers of its type to have (others as they are).  The key
 * that needs the fewest changes of them wins.  0 if no key has it in reach.
 */
static int
vncXkbFind(XkbDescPtr xkb, XkbStatePtr st, KeySym sym, unsigned *mods)
{
    int k, best = 0, bestCost = 1 << 30;
    unsigned held = st->base_mods, locked = st->locked_mods | st->latched_mods;

    for (k = xkb->min_key_code; k <= xkb->max_key_code; k++) {
	int g = vncXkbKeyGroup(xkb, k, st->group), level, width;
	XkbKeyTypePtr type;

	if (g < 0)
	    continue;
	type = XkbKeyKeyType(xkb, k, g);
	width = XkbKeyGroupWidth(xkb, k, g);
	for (level = 0; level < width; level++) {
	    unsigned tmask = type->mods.mask, s;

	    if (XkbKeySymEntry(xkb, k, level, g) != sym)
		continue;
	    /* each set of the type's modifiers that gives the level, with the
	       locked ones as they are */
	    s = tmask;
	    for (;;) {
		if (vncXkbLevel(type, s) == level &&
		    (s & locked & tmask) == (locked & tmask)) {
		    unsigned cur = (held | locked) & tmask;
		    unsigned add = s & ~cur, drop = cur & ~s;
		    int cost = vncXkbBits(add) + vncXkbBits(drop), ok = 1;
		    unsigned m;

		    for (m = 1; m < 0x100 && ok; m <<= 1) {
			if ((add & m) && !vncXkbModKey(xkb, st->group, m))
			    ok = 0;
			if ((drop & m) && !(held & m))
			    ok = 0;
		    }
		    if (ok && cost < bestCost) {
			best = k;
			bestCost = cost;
			*mods = s;
		    }
		}
		if (!s)
		    break;
		s = (s - 1) & tmask;
	    }
	}
	if (best && bestCost == 0)
	    break;
    }
    return best;
}

/* MappingNotify for the clients that know nothing of XKB (those that do
   are sent XkbMapNotify) */
static void
vncXkbCoreMappingNotify(int first, int count)
{
    xEvent event;
    int i;

    event.u.u.type = MappingNotify;
    event.u.mappingNotify.request = MappingKeyboard;
    event.u.mappingNotify.firstKeyCode = first;
    event.u.mappingNotify.count = count;
    for (i = 1; i < currentMaxClients; i++) {
	if (!clients[i] || clients[i]->clientState != ClientStateRunning ||
	    (clients[i]->xkbClientFlags & _XkbClientInitialized))
	    continue;
	event.u.u.sequenceNumber = clients[i]->sequence;
	WriteEventsToClient(clients[i], 1, &event);
    }
}

/* the keysym on a key that has nothing (or, with none left, on the oldest
   key given one); the key, or 0 */
static int
vncXkbAdd(DeviceIntPtr dev, KeySym sym)
{
    XkbSrvInfoPtr xkbi = dev->key->xkbInfo;
    XkbDescPtr xkb = xkbi->desc;
    XkbChangesRec changes;
    XkbEventCauseRec cause;
    int types[XkbNumKbdGroups];
    KeySym lower, upper, *syms;
    int k, i;

    if (vncXkbGeneration != serverGeneration) {
	vncXkbNAdded = 0;
	vncXkbGeneration = serverGeneration;
    }
    for (k = xkb->max_key_code; k >= xkb->min_key_code; k--)
	if (XkbKeyNumGroups(xkb, k) == 0 && !xkb->map->modmap[k] && !KEY_IS_PRESSED(k))
	    break;
    if (k < xkb->min_key_code) {
	/* the oldest key given a keysym, not down */
	k = 0;
	for (i = 0; i < vncXkbNAdded; i++)
	    if (!KEY_IS_PRESSED(vncXkbAdded[i])) {
		k = vncXkbAdded[i];
		memmove(&vncXkbAdded[i], &vncXkbAdded[i + 1], (vncXkbNAdded - i - 1) * sizeof(KeyCode));
		vncXkbNAdded--;
		break;
	    }
	if (!k)
	    return 0;
    }

    bzero(&changes, sizeof changes);
    XConvertCase(sym, &lower, &upper);
    types[XkbGroup1Index] = lower != upper ? XkbAlphabeticIndex : XkbOneLevelIndex;
    if (XkbChangeTypesOfKey(xkb, k, 1, XkbGroup1Mask, types, &changes.map) != Success)
	return 0;
    syms = XkbKeySymsPtr(xkb, k);
    if (lower != upper) {
	syms[0] = lower;
	syms[1] = upper;
    } else
	syms[0] = sym;
    if (changes.map.changed & XkbKeySymsMask) {
	int first = changes.map.first_key_sym, last = first + changes.map.num_key_syms - 1;

	if (k < first)
	    first = k;
	if (k > last)
	    last = k;
	changes.map.first_key_sym = first;
	changes.map.num_key_syms = last - first + 1;
    } else {
	changes.map.first_key_sym = k;
	changes.map.num_key_syms = 1;
    }
    changes.map.changed |= XkbKeySymsMask;

    /* xkbcomp, and so setxkbmap -print and the like, want a key to have a
       name */
    if (xkb->names && xkb->names->keys && !xkb->names->keys[k].name[0]) {
	char name[8];

	sprintf(name, "I%03d", k);
	memcpy(xkb->names->keys[k].name, name, XkbKeyNameLength);
	changes.names.changed |= XkbKeyNamesMask;
	changes.names.first_key = k;
	changes.names.num_keys = 1;
    }

    if (vncXkbNAdded == VNC_XKB_ADDED) {
	memmove(&vncXkbAdded[0], &vncXkbAdded[1], (VNC_XKB_ADDED - 1) * sizeof(KeyCode));
	vncXkbNAdded--;
    }
    vncXkbAdded[vncXkbNAdded++] = k;

    XkbSetCauseUnknown(&cause);
    XkbUpdateCoreDescription(dev, FALSE);
    XkbSendNotification(dev, &changes, &cause);
    vncXkbCoreMappingNotify(k, 1);
    return k;
}

/* a key let go: on the key the keysym went down on */
static void
vncXkbRelease(KeySym sym, unsigned long time)
{
    int i;

    for (i = 0; i < VNC_XKB_DOWN; i++)
	if (vncXkbDown[i].sym == sym && vncXkbDown[i].code) {
	    int code = vncXkbDown[i].code;

	    vncXkbDown[i].sym = NoSymbol;
	    vncXkbDown[i].code = 0;
	    /* (not down: its press was dropped, or let go already - XKB
	       would make a press of it) */
	    if (KEY_IS_PRESSED(code))
		vncXkbKey(KeyRelease, code, time);
	    return;
	}
}

static void
vncXkbPress(KeySym sym, unsigned long time)
{
    XkbSrvInfoPtr xkbi = kbdDevice->key->xkbInfo;
    XkbDescPtr xkb = xkbi->desc;
    XkbStateRec st = xkbi->state;
    unsigned want = 0, have, m;
    int k, i, pressed[8], np = 0, released[16], nr = 0;

    k = vncXkbFind(xkb, &st, sym, &want);
    if (!k) {
	if (!vncXkbAdd(kbdDevice, sym)) {
	    rfbLog("KbdAddEvent: ignoring KeySym 0x%x - no key free for it\n", (int)sym);
	    return;
	}
	xkb = xkbi->desc;
	k = vncXkbFind(xkb, &st, sym, &want);
	if (!k)
	    return;
    }

    /* the held modifiers the key's type looks at, made what it needs */
    have = (st.base_mods | st.locked_mods | st.latched_mods) & XkbKeyKeyType(xkb, k, vncXkbKeyGroup(xkb, k, st.group))->mods.mask;
    for (m = 1; m < 0x100; m <<= 1) {
	if ((want & m) && !(have & m) && np < 8) {
	    int mk = vncXkbModKey(xkb, st.group, m);

	    if (mk) {
		vncXkbKey(KeyPress, mk, time);
		pressed[np++] = mk;
	    }
	}
	if (!(want & m) && (have & m)) {
	    int j;

	    for (j = xkb->min_key_code; j <= xkb->max_key_code && nr < 16; j++)
		if (KEY_IS_PRESSED(j) && j != k && (vncXkbHeldMods(xkb, j, st.group) & m)) {
		    vncXkbKey(KeyRelease, j, time);
		    released[nr++] = j;
		}
	}
    }

    if (KEY_IS_PRESSED(k))		/* (a press on a key down: let it go first) */
	vncXkbKey(KeyRelease, k, time);
    vncXkbKey(KeyPress, k, time);
    for (i = 0; i < VNC_XKB_DOWN; i++)
	if (vncXkbDown[i].sym == sym || !vncXkbDown[i].code) {
	    vncXkbDown[i].sym = sym;
	    vncXkbDown[i].code = k;
	    break;
	}

    /* the modifiers as they were */
    while (np)
	vncXkbKey(KeyRelease, pressed[--np], time);
    while (nr)
	vncXkbKey(KeyPress, released[--nr], time);
}

/* KbdAddEvent's XKB way; FALSE when there is no XKB */
static Bool
vncXkbKeyEvent(Bool down, KeySym sym)
{
    unsigned long time;

    if (!vncXkbActive())
	return FALSE;
    /* the events queued before, delivered: the state is theirs */
    mieqProcessInputEvents();
    time = GetTimeInMillis();
    if (down)
	vncXkbPress(sym, time);
    else
	vncXkbRelease(sym, time);
    return TRUE;
}

/* every key let go (KbdReleaseAllKeys): nothing is down any more */
static void
vncXkbForget()
{
    bzero(vncXkbDown, sizeof vncXkbDown);
}
