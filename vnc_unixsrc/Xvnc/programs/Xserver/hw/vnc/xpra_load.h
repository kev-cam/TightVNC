/*
 * xpra_load.h - loading the Xpra relay module, and loading it again on
 * SIGUSR2 (xpra_load.c): the part of the relay's core that deals with the
 * operating system only.  See xpra_mod.h for what the module is.
 *
 * Nothing here depends on the feature macros a file is compiled with:
 * xpra_load.c has _GNU_SOURCE, xpra_core.c the server's definitions, and
 * both must see these structures alike.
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

#ifndef XPRA_LOAD_H
#define XPRA_LOAD_H

#include <stddef.h>
#include <stdint.h>

#define XL_PATH		4096	/* bytes of a path (PATH_MAX on Linux) */
/* bytes of a reason (a why): it may name two files, and must come whole */
#define XL_WHY		(2 * XL_PATH + 256)

/* the running X server's executable: read once, at start-up */
typedef struct {
    char path[XL_PATH];		/* its real path, without " (deleted)" */
    unsigned long uid, gid;	/* of the file */
    unsigned long mode;
    int elfClass, elfData;	/* EI_CLASS, EI_DATA */
    int machine;		/* e_machine */
} XlExe;

/* a module file that passed the checks of xlOpenChecked */
typedef struct {
    int fd;			/* open for reading; xlCopy closes it */
    char real[XL_PATH];		/* its real path */
    unsigned long long dev, ino;
    unsigned long size;		/* bytes */
} XlFile;

/* the private copy of a module file that dlopen is given */
typedef struct {
    int fd;			/* kept open while the image is mapped */
    char name[32];		/* "/proc/self/fd/<fd>": the name dlopen gets */
    uint32_t crc;		/* CRC-32 of the bytes */
    unsigned long size;		/* bytes */
    const char *real;		/* the XlFile's real path, for the reasons
				   given: the XlFile outlives the copy */
} XlCopy;

/*
 * Each returns 0 (or what it says) on success, or -1 with a sentence in
 * why, which holds n bytes.
 */

/* the executable: its path, owner, mode and ELF identity */
extern int xlExeInfo(XlExe *e, char *why, size_t n);

/*
 * Where the module is: arg (-xpramodule) made absolute, or else the first
 * that exists of EXEDIR/../lib/tightvnc/xpra-relay.so (installed) and
 * EXEDIR/hw/vnc/xpra-relay.so (the build tree).  Into path, of n bytes.
 */
extern int xlResolve(const char *arg, const XlExe *e, char *path, size_t n,
		     char *why, size_t wn);

/*
 * The file at path, if it may be loaded: a regular file of 4 KiB to 64 MiB,
 * of the right owner, no more writable than the executable, in a directory
 * that meets the same two rules, a shared object for this machine.  Opened,
 * never by following a link or waiting on a FIFO.
 */
extern int xlOpenChecked(const char *path, const XlExe *e, XlFile *f,
			 char *why, size_t n);

/*
 * A copy of the file nothing can change: a sealed memfd named
 * xpra-relay-<load>, or (noMemfd, or no memfd to be had) an unlinked file
 * of mode 0500.  Closes f->fd, in every case.
 */
extern int xlCopy(XlFile *f, unsigned long load, int noMemfd, XlCopy *c,
		  char *why, size_t n);

/* what dlopen would load and run, looked at in the copy before dlopen */
extern int xlCheckDynamic(const XlCopy *c, char *why, size_t n);

/* dlopen of the copy, RTLD_NOW | RTLD_LOCAL; NULL, with dlerror's text */
extern void *xlDlopen(XlCopy *c, char *why, size_t n);

/*
 * The base address of the image dlopened as name, from the address of its
 * entry function; NULL if the function is not in that image (dlsym on a
 * handle searches the image's libraries too).
 */
extern const void *xlImageBase(const void *entry, const char *name);

/* 1 if p lies in the image dlopened as name, with that base address */
extern int xlInImage(const void *base, const char *name, const void *p);

/*
 * dlclose, then a look for the image under its name: 1 if it has gone,
 * 0 if it is still mapped.
 */
extern int xlUnload(void *h, const char *name);

/* a range of addresses an image is mapped at: [start, end) */
typedef struct {
    uintptr_t start, end;
} XlRange;

/*
 * The PT_LOAD ranges of the image dlopened as name, its data as well as
 * its code: how many (at most max), or -1 if no image of that name is
 * loaded.
 */
extern int xlImageRanges(const char *name, XlRange *r, int max);

/* the bytes malloc has handed out and not had back; -1 if it cannot say */
extern long xlHeapInUse(void);

/*
 * SIGUSR2, for good: caught by backup (if anything ever unblocked it),
 * then blocked, so that it interrupts nothing and waits for xlSignalFd.
 */
extern int xlBlockUsr2(void (*backup)(int));

/* a signalfd for SIGUSR2, non-blocking: the fd, or -1 (errno says why) */
extern int xlSignalFd(void);

/* the signals waiting in a signalfd, read: how many there were */
extern int xlDrainSignalFd(int fd);

#endif /* XPRA_LOAD_H */
