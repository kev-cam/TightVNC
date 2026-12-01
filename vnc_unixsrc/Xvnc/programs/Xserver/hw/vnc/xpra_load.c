/*
 * xpra_load.c - loading the Xpra relay module: finding the file, checking
 * it, copying it where nothing can change it, and reading what dlopen would
 * load and run before dlopen is asked to; and for loading it again while
 * the server runs, SIGUSR2 read from a signalfd and where an image lies in
 * memory.  Part of the relay's core, which is linked into Xvnc (see
 * xpra_mod.h), at the level of the operating system only: what to do with
 * a failure, and the log, are xpra_core.c's.
 *
 * Compiled with no X header and none of the server's definitions, so that
 * _GNU_SOURCE, which memfd_create, dladdr, mkostemp and dl_iterate_phdr
 * need, never reaches the server's structures: the core and the relay must
 * see those through the same feature macros.
 *
 * Why a copy.  glibc's dlopen returns the object it has loaded already when
 * the path is the same, or the file's device and inode are, so a module
 * installed over the old one (or under a name used before) would never be
 * read.  Every image is loaded from a new inode, under a name never used
 * before while the old one is mapped: a memfd, sealed so that no process
 * can write into the code the server runs, dlopened as /proc/self/fd/N.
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

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <grp.h>
#include <signal.h>
#include <malloc.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <zlib.h>

#include "xpra_mod.h"
#include "xpra_load.h"

#if defined(PATH_MAX) && PATH_MAX > XL_PATH
#error "XL_PATH is shorter than PATH_MAX: realpath could write past it"
#endif

#ifndef MFD_EXEC
#define MFD_EXEC	0x0010U
#endif
#ifndef PT_GNU_PROPERTY
#define PT_GNU_PROPERTY	0x6474e553
#endif

#define XL_MIN_SIZE	4096UL
#define XL_MAX_SIZE	(64UL * 1024 * 1024)

static int xlFail(char *why, size_t n, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* a sentence in why; returns -1, for "return xlFail(...)" */
static int
xlFail(char *why, size_t n, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, n, fmt, ap);
    va_end(ap);
    return -1;
}

/* a group by name if it has one, else by number */
static void
xlGroupName(unsigned long gid, char *buf, size_t n)
{
    struct group *gr = getgrgid((gid_t)gid);

    if (gr && gr->gr_name)
	snprintf(buf, n, "%s", gr->gr_name);
    else
	snprintf(buf, n, "%lu", gid);
}

/* the ELF header at the start of fd, in this process's own class */
static int
xlElfHeader(int fd, ElfW(Ehdr) *eh)
{
    ssize_t got = pread(fd, eh, sizeof(*eh), 0);

    return got == (ssize_t)sizeof(*eh) &&
	memcmp(eh->e_ident, ELFMAG, SELFMAG) == 0;
}


/****************************************************************************/
/* the executable, and where the module is */

int
xlExeInfo(XlExe *e, char *why, size_t n)
{
    static const char deleted[] = " (deleted)";
    size_t k = sizeof(deleted) - 1;
    struct stat st;
    ElfW(Ehdr) eh;
    ssize_t len;
    int fd, ok;

    /* an install has unlinked it: the link then ends in " (deleted)" */
    len = readlink("/proc/self/exe", e->path, sizeof(e->path));
    if (len < 0)
	return xlFail(why, n, "/proc/self/exe: %s", strerror(errno));
    if ((size_t)len >= sizeof(e->path))
	return xlFail(why, n, "/proc/self/exe: the path is too long");
    e->path[len] = '\0';
    if ((size_t)len > k && strcmp(e->path + len - k, deleted) == 0)
	e->path[len - k] = '\0';
    if (stat("/proc/self/exe", &st) < 0)
	return xlFail(why, n, "/proc/self/exe: %s", strerror(errno));
    e->uid = (unsigned long)st.st_uid;
    e->gid = (unsigned long)st.st_gid;
    e->mode = (unsigned long)st.st_mode;
    fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
	return xlFail(why, n, "/proc/self/exe: %s", strerror(errno));
    ok = xlElfHeader(fd, &eh);
    close(fd);
    if (!ok)
	return xlFail(why, n, "/proc/self/exe is not an ELF file");
    e->elfClass = eh.e_ident[EI_CLASS];
    e->elfData = eh.e_ident[EI_DATA];
    e->machine = eh.e_machine;
    return 0;
}

int
xlResolve(const char *arg, const XlExe *e, char *path, size_t n,
	  char *why, size_t wn)
{
    char dir[XL_PATH], first[XL_PATH], second[XL_PATH];
    char *slash;
    struct stat st;

    if (arg) {
	/* as given; a relative path is taken from where the server starts */
	char cwd[XL_PATH];

	if (arg[0] == '/') {
	    if (strlen(arg) >= n)
		return xlFail(why, wn, "%s: the path is too long", arg);
	    strcpy(path, arg);
	    return 0;
	}
	if (!getcwd(cwd, sizeof(cwd)))
	    return xlFail(why, wn, "%s: the working directory: %s", arg,
			  strerror(errno));
	if ((size_t)snprintf(path, n, "%s/%s", cwd, arg) >= n)
	    return xlFail(why, wn, "%s: the path is too long", arg);
	return 0;
    }

    /* beside the executable: installed, then the build tree */
    strcpy(dir, e->path);
    slash = strrchr(dir, '/');
    if (!slash)
	return xlFail(why, wn, "the X server's path %s is not absolute", dir);
    *slash = '\0';
    if ((size_t)snprintf(first, sizeof(first), "%s/../lib/tightvnc/xpra-relay.so",
			 dir) >= sizeof(first) ||
	(size_t)snprintf(second, sizeof(second), "%s/hw/vnc/xpra-relay.so",
			 dir) >= sizeof(second))
	return xlFail(why, wn, "the X server's path %s is too long", e->path);
    if (stat(first, &st) == 0)
	slash = first;
    else if (stat(second, &st) == 0)
	slash = second;
    else
	return xlFail(why, wn, "neither %s nor %s exists", first, second);
    if (strlen(slash) >= n)
	return xlFail(why, wn, "%s: the path is too long", slash);
    strcpy(path, slash);
    return 0;
}


/****************************************************************************/
/* the checks on the file */

/* root, the server's user, or whoever owns the executable */
static int
xlOwnerOk(unsigned long uid, const XlExe *e)
{
    return uid == 0 || uid == (unsigned long)geteuid() || uid == e->uid;
}

/* writable by its group only where the executable is, with the same group */
static int
xlGroupOk(unsigned long mode, unsigned long gid, const XlExe *e)
{
    return !(mode & S_IWGRP) || ((e->mode & S_IWGRP) && gid == e->gid);
}

int
xlOpenChecked(const char *path, const XlExe *e, XlFile *f, char *why, size_t n)
{
    char dir[XL_PATH], group[64];
    const char *base, *real = f->real;
    struct stat st, fs, ds;
    ElfW(Ehdr) eh;
    char *slash;
    int dfd, fd;

    f->fd = -1;
    if (!realpath(path, f->real))
	return xlFail(why, n, "%s: %s", path, strerror(errno));
    strcpy(dir, f->real);
    slash = strrchr(dir, '/');
    if (!slash)
	return xlFail(why, n, "%s: %s", path, strerror(EINVAL));
    base = f->real + (slash - dir) + 1;
    if (slash == dir)
	dir[1] = '\0';
    else
	*slash = '\0';

    /*
     * The type is known before anything is opened: open() of a FIFO waits
     * for a writer (with the server waiting in it), and opening a device
     * may do something of its own.  Then the file opened must be the one
     * looked at, and O_NONBLOCK covers a FIFO put there in between.
     */
    dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
	return xlFail(why, n, "%s: %s", dir, strerror(errno));
    if (fstat(dfd, &ds) < 0) {
	xlFail(why, n, "%s: %s", dir, strerror(errno));
	goto refused;
    }
    if (fstatat(dfd, base, &st, AT_SYMLINK_NOFOLLOW) < 0) {
	xlFail(why, n, "%s: %s", real, strerror(errno));
	goto refused;
    }
    if (!S_ISREG(st.st_mode)) {
	xlFail(why, n, "%s is not a regular file", real);
	goto refused;
    }
    fd = openat(dfd, base, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
	xlFail(why, n, "%s: %s", real, strerror(errno));
	goto refused;
    }
    f->fd = fd;
    if (fstat(fd, &fs) < 0 || !S_ISREG(fs.st_mode) ||
	fs.st_dev != st.st_dev || fs.st_ino != st.st_ino) {
	xlFail(why, n, "%s changed while it was being checked", real);
	goto refused;
    }

    if ((unsigned long long)fs.st_size < XL_MIN_SIZE ||
	(unsigned long long)fs.st_size > XL_MAX_SIZE) {
	xlFail(why, n, "%s has %lld bytes (4 KiB to 64 MiB expected)", real,
	       (long long)fs.st_size);
	goto refused;
    }
    if (!xlOwnerOk((unsigned long)fs.st_uid, e)) {
	xlFail(why, n, "%s belongs to uid %lu (root, uid %lu or the server's "
	       "owner %lu expected)", real, (unsigned long)fs.st_uid,
	       (unsigned long)geteuid(), e->uid);
	goto refused;
    }
    if (fs.st_mode & S_IWOTH) {
	xlFail(why, n, "%s can be written by others", real);
	goto refused;
    }
    if (!xlGroupOk((unsigned long)fs.st_mode, (unsigned long)fs.st_gid, e)) {
	xlGroupName((unsigned long)fs.st_gid, group, sizeof(group));
	xlFail(why, n, "%s can be written by group %s, and the X server cannot",
	       real, group);
	goto refused;
    }

    /* the directory: sticky or not, no one else may write in it */
    if (!xlOwnerOk((unsigned long)ds.st_uid, e)) {
	xlFail(why, n, "the directory %s belongs to uid %lu (root, uid %lu or "
	       "the server's owner %lu expected)", dir, (unsigned long)ds.st_uid,
	       (unsigned long)geteuid(), e->uid);
	goto refused;
    }
    if (ds.st_mode & S_IWOTH) {
	xlFail(why, n, "the directory %s can be written by others", dir);
	goto refused;
    }
    if (!xlGroupOk((unsigned long)ds.st_mode, (unsigned long)ds.st_gid, e)) {
	xlGroupName((unsigned long)ds.st_gid, group, sizeof(group));
	xlFail(why, n, "the directory %s can be written by group %s, and the "
	       "X server cannot", dir, group);
	goto refused;
    }

    /* said here, before dlopen's terser message */
    if (!xlElfHeader(fd, &eh) || eh.e_ident[EI_CLASS] != e->elfClass ||
	eh.e_ident[EI_DATA] != e->elfData || eh.e_machine != e->machine ||
	eh.e_type != ET_DYN) {
	xlFail(why, n, "%s is not a shared object for this machine", real);
	goto refused;
    }

    close(dfd);
    f->dev = (unsigned long long)fs.st_dev;
    f->ino = (unsigned long long)fs.st_ino;
    f->size = (unsigned long)fs.st_size;
    return 0;

refused:
    if (f->fd >= 0)
	close(f->fd);
    f->fd = -1;
    close(dfd);
    return -1;
}


/****************************************************************************/
/* the copy */

/*
 * Where the fallback's file goes: $XDG_RUNTIME_DIR when it is a directory
 * of ours that no one else can enter, else $TMPDIR, else /tmp.
 */
static const char *
xlTempDir(void)
{
    const char *d = getenv("XDG_RUNTIME_DIR");
    struct stat st;

    if (d && d[0] == '/' && stat(d, &st) == 0 && S_ISDIR(st.st_mode) &&
	st.st_uid == geteuid() && (st.st_mode & 0777) == 0700)
	return d;
    d = getenv("TMPDIR");
    return d && d[0] ? d : "/tmp";
}

/* all of n bytes to fd */
static int
xlWriteAll(int fd, const unsigned char *p, size_t n)
{
    while (n > 0) {
	ssize_t w = write(fd, p, n);

	if (w < 0 && errno == EINTR)
	    continue;
	if (w <= 0)
	    return -1;
	p += w;
	n -= (size_t)w;
    }
    return 0;
}

/* n bytes of fd from offset at, or fewer at its end: how many, or -1 */
static ssize_t
xlReadAt(int fd, unsigned char *p, size_t n, unsigned long long at)
{
    size_t got = 0;

    while (got < n) {
	ssize_t r = pread(fd, p + got, n - got, (off_t)(at + got));

	if (r < 0 && errno == EINTR)
	    continue;
	if (r < 0)
	    return -1;
	if (r == 0)
	    break;
	got += (size_t)r;
    }
    return (ssize_t)got;
}

/*
 * The sealed copy (fd) read back and compared with the file, byte for
 * byte: 0 if the file is still the done bytes of CRC crc that were copied,
 * and the copy is those bytes; else -1 with why.  buf, of size bytes, is
 * used in two halves.
 */
static int
xlSameAsCopied(int fd, const XlFile *f, unsigned long long done, uLong crc,
	       unsigned char *buf, size_t size, char *why, size_t n)
{
    unsigned char *mine = buf, *file = buf + size / 2;
    unsigned long long at;
    uLong now = crc32(0L, Z_NULL, 0);
    struct stat cs, fs;
    int differ = 0;

    if (fstat(fd, &cs) < 0)
	return xlFail(why, n, "cannot read back the copy of %s: %s",
		      f->real, strerror(errno));
    if (fstat(f->fd, &fs) < 0)
	return xlFail(why, n, "%s: %s", f->real, strerror(errno));
    if ((unsigned long long)fs.st_size != done)
	goto changed;
    /* no more than the bytes copied: the copy could have been made larger */
    for (at = 0; at < done; at += size / 2) {
	size_t want = done - at < size / 2 ? (size_t)(done - at) : size / 2;
	ssize_t got = xlReadAt(fd, mine, want, at), had;

	if (got < 0)
	    return xlFail(why, n, "cannot read back the copy of %s: %s",
			  f->real, strerror(errno));
	had = xlReadAt(f->fd, file, want, at);
	if (had < 0)
	    return xlFail(why, n, "%s: %s", f->real, strerror(errno));
	if ((size_t)had != want)
	    goto changed;
	if ((size_t)got != want || memcmp(mine, file, want) != 0)
	    differ = 1;
	now = crc32(now, file, (uInt)want);
    }
    if (now != crc)
	goto changed;
    if (differ || (unsigned long long)cs.st_size != done)
	return xlFail(why, n, "the copy of %s changed before it was sealed",
		      f->real);
    return 0;

changed:
    return xlFail(why, n, "%s changed while it was being checked", f->real);
}

int
xlCopy(XlFile *f, unsigned long load, int noMemfd, XlCopy *c, char *why,
       size_t n)
{
    static unsigned char buf[65536];
    char name[64], tmpl[XL_PATH];
    unsigned long long done = 0;
    uLong crc = crc32(0L, Z_NULL, 0);
    int fd = -1, sealed = 0, keep;

    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->real = f->real;

    if (!noMemfd) {
	snprintf(name, sizeof(name), "xpra-relay-%lu", load);
	fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_EXEC);
	if (fd < 0 && errno == EINVAL)		/* before Linux 6.3 */
	    fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
	sealed = fd >= 0;
    }
    if (fd < 0) {
	/*
	 * No memfd (none in the kernel, or executing one is forbidden): a
	 * file never there before, unlinked at once, written and dlopened
	 * through its fd, so that no name is looked up again once it exists.
	 * It cannot be sealed; mode 0500 keeps others from opening it to
	 * write.
	 */
	const char *dir = xlTempDir();

	if ((size_t)snprintf(tmpl, sizeof(tmpl), "%s/xvnc-relay-%ld-%lu-XXXXXX",
			     dir, (long)getpid(), load) >= sizeof(tmpl)) {
	    xlFail(why, n, "cannot copy %s into %s: the path is too long",
		   f->real, dir);
	    goto failed;
	}
	fd = mkostemp(tmpl, O_CLOEXEC);
	if (fd < 0) {
	    xlFail(why, n, "cannot copy %s into %s: %s", f->real, dir,
		   strerror(errno));
	    goto failed;
	}
	unlink(tmpl);
	if (fchmod(fd, 0500) < 0) {
	    xlFail(why, n, "cannot copy %s: %s", f->real, strerror(errno));
	    goto failed;
	}
    }

    /* the bytes checked are the bytes copied: from the fd that was checked */
    for (;;) {
	ssize_t got = pread(f->fd, buf, sizeof(buf), (off_t)done);

	if (got < 0 && errno == EINTR)
	    continue;
	if (got < 0) {
	    xlFail(why, n, "%s: %s", f->real, strerror(errno));
	    goto failed;
	}
	if (got == 0)
	    break;
	if (xlWriteAll(fd, buf, (size_t)got) < 0) {
	    xlFail(why, n, "cannot copy %s: %s", f->real, strerror(errno));
	    goto failed;
	}
	crc = crc32(crc, buf, (uInt)got);
	done += (unsigned long long)got;
    }
    if (done != (unsigned long long)f->size) {
	xlFail(why, n, "%s changed while it was being checked", f->real);
	goto failed;
    }
    /* unsealed, other processes of this uid could write the code through /proc */
    if (sealed && fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK |
			F_SEAL_GROW | F_SEAL_WRITE) < 0) {
	xlFail(why, n, "cannot seal the copy of %s: %s", f->real,
	       strerror(errno));
	goto failed;
    }
    /*
     * ...which they could until now: opening /proc/PID/fd/N to write takes
     * no more than reading this process's state, and ptrace_scope does not
     * restrict that.  So the sealed copy is read back and compared with the
     * file byte for byte, not by its CRC, which whoever chooses the bytes
     * can keep.
     */
    if (sealed &&
	xlSameAsCopied(fd, f, done, crc, buf, sizeof(buf), why, n) < 0)
	goto failed;
    /* above the fds X clients need (MAXSOCKS); where it can go */
    keep = fcntl(fd, F_DUPFD_CLOEXEC, 256);
    if (keep >= 0) {
	close(fd);
	fd = keep;
    }

    close(f->fd);
    f->fd = -1;
    c->fd = fd;
    snprintf(c->name, sizeof(c->name), "/proc/self/fd/%d", fd);
    c->crc = (uint32_t)crc;
    c->size = (unsigned long)done;
    return 0;

failed:
    if (fd >= 0)
	close(fd);
    close(f->fd);
    f->fd = -1;
    return -1;
}


/****************************************************************************/
/*
 * What dlopen would run.  It maps the file's libraries (DT_NEEDED) and runs
 * their initialisers, then the file's own, before any check of the module
 * can run: an AddressSanitizer build's libasan, loaded into a server built
 * without it, ends the process from its initialiser.  So the copy's program
 * headers and dynamic section are read first: no interpreter, no library
 * this process has not loaded already, no filter entry (DT_AUXILIARY and
 * DT_FILTER name libraries that dlopen loads and initialises as well), no
 * flag that would keep the image from being unloaded.  Every offset, count
 * and size is checked against the file's size.  And what glibc reads at an
 * address of the mapped image is read here from the part of the file that
 * is mapped there: a file whose headers would show these checks other
 * bytes than glibc reads, or none, is refused.
 */

/*
 * Where in the file the n bytes (n > 0) at address a of the image are
 * mapped from: 0, with *off, if one PT_LOAD maps them all from the file;
 * -1 if none does (they lie outside the image, or in the zeroes that
 * follow a segment's bytes).
 */
static int
xlFileOffset(const ElfW(Phdr) *ph, size_t nph, unsigned long long a,
	     unsigned long long n, unsigned long long *off)
{
    size_t i;

    for (i = 0; i < nph; i++) {
	if (ph[i].p_type == PT_LOAD && a >= ph[i].p_vaddr &&
	    a - ph[i].p_vaddr < ph[i].p_filesz &&
	    n <= ph[i].p_filesz - (a - ph[i].p_vaddr)) {
	    *off = ph[i].p_offset + (a - ph[i].p_vaddr);
	    return 0;
	}
    }
    return -1;
}

/*
 * For dl_iterate_phdr: 1 if the object's file is called data, the last
 * part of its path (the executable's is empty here)
 */
static int
xlLoadedOne(struct dl_phdr_info *info, size_t size, void *data)
{
    const char *name = (const char *)data, *last;

    if (!info->dlpi_name || !info->dlpi_name[0])
	return 0;
    last = strrchr(info->dlpi_name, '/');
    return strcmp(last ? last + 1 : info->dlpi_name, name) == 0;
}

int
xlCheckDynamic(const XlCopy *c, char *why, size_t n)
{
    ElfW(Ehdr) eh;
    ElfW(Phdr) *ph = NULL;
    ElfW(Dyn) *dyn = NULL;
    const ElfW(Phdr) *pd = NULL, *prev = NULL;
    char *str = NULL;
    unsigned long long size = c->size, strtab = 0, strsz = 0, flags1 = 0;
    unsigned long long off, page;
    long pagesize = sysconf(_SC_PAGESIZE);
    size_t i, nph, ndyn;
    int ndynamic = 0, haveStrtab = 0, haveStrsz = 0, preinit = 0, filter = 0;
    int rc = -1;

    if (!xlElfHeader(c->fd, &eh) || eh.e_phentsize != sizeof(ElfW(Phdr)) ||
	eh.e_phnum == 0 || eh.e_phnum == PN_XNUM)
	goto malformed;
    nph = eh.e_phnum;
    if (eh.e_phoff > size || nph * sizeof(ElfW(Phdr)) > size - eh.e_phoff)
	goto malformed;
    ph = (ElfW(Phdr) *)malloc(nph * sizeof(ElfW(Phdr)));
    if (!ph) {
	xlFail(why, n, "out of memory");
	goto done;
    }
    if (pread(c->fd, ph, nph * sizeof(ElfW(Phdr)), (off_t)eh.e_phoff) !=
	(ssize_t)(nph * sizeof(ElfW(Phdr))))
	goto malformed;

    for (i = 0; i < nph; i++) {
	if (ph[i].p_type == PT_INTERP) {
	    xlFail(why, n, "%s is a program, not a shared object", c->real);
	    goto done;
	}
    }

    /*
     * The segments glibc maps.  Each one's bytes are in the file: a page
     * of the sealed copy that starts past its end raises SIGBUS when
     * touched, and glibc touches the last page of each segment, to clear
     * what follows its bytes.  They ascend, each in pages of its own: a
     * segment mapped later replaces the pages it shares with one before
     * it, and with them any bytes read here from that one.
     */
    page = pagesize > 0 ? (unsigned long long)pagesize : 4096;
    for (i = 0; i < nph; i++) {
	const ElfW(Phdr) *p = &ph[i];
	unsigned long long first = p->p_vaddr & ~(page - 1);

	if (p->p_type != PT_LOAD)
	    continue;
	if (p->p_filesz > p->p_memsz || p->p_offset > size ||
	    p->p_filesz > size - p->p_offset)
	    goto malformed;
	if (prev && (first < prev->p_vaddr ||
		     first - prev->p_vaddr < prev->p_memsz))
	    goto malformed;
	prev = p;
    }

    /*
     * The dynamic array, which glibc reads at its address: read here from
     * where that address is mapped from, which p_offset must agree with.
     */
    for (i = 0; i < nph; i++) {
	if (ph[i].p_type == PT_DYNAMIC) {
	    ndynamic++;
	    pd = &ph[i];
	}
    }
    if (ndynamic != 1 || pd->p_filesz < sizeof(ElfW(Dyn)) ||
	xlFileOffset(ph, nph, pd->p_vaddr, pd->p_filesz, &off) < 0 ||
	off != pd->p_offset)
	goto malformed;

    /*
     * What else glibc reads at an address while it loads the file: the
     * program header table, where PT_PHDR says it is mapped (which must be
     * the table at e_phoff), and on x86 the notes, for the code's
     * properties
     */
    for (i = 0; i < nph; i++) {
	if (ph[i].p_type == PT_PHDR &&
	    (xlFileOffset(ph, nph, ph[i].p_vaddr, nph * sizeof(ElfW(Phdr)),
			  &off) < 0 || off != eh.e_phoff))
	    goto malformed;
	if ((ph[i].p_type == PT_NOTE || ph[i].p_type == PT_GNU_PROPERTY) &&
	    ph[i].p_memsz > 0 &&
	    xlFileOffset(ph, nph, ph[i].p_vaddr, ph[i].p_memsz, &off) < 0)
	    goto malformed;
    }

    ndyn = pd->p_filesz / sizeof(ElfW(Dyn));
    dyn = (ElfW(Dyn) *)malloc(ndyn * sizeof(ElfW(Dyn)));
    if (!dyn) {
	xlFail(why, n, "out of memory");
	goto done;
    }
    if (pread(c->fd, dyn, ndyn * sizeof(ElfW(Dyn)), (off_t)pd->p_offset) !=
	(ssize_t)(ndyn * sizeof(ElfW(Dyn))))
	goto malformed;
    for (i = 0; i < ndyn && dyn[i].d_tag != DT_NULL; i++) {
	switch (dyn[i].d_tag) {
	case DT_STRTAB:
	    strtab = dyn[i].d_un.d_ptr;
	    haveStrtab = 1;
	    break;
	case DT_STRSZ:
	    strsz = dyn[i].d_un.d_val;
	    haveStrsz = 1;
	    break;
	case DT_FLAGS_1:
	    flags1 = dyn[i].d_un.d_val;
	    break;
	case DT_PREINIT_ARRAY:
	case DT_PREINIT_ARRAYSZ:
	    preinit = 1;
	    break;
	case DT_AUXILIARY:
	case DT_FILTER:
	    filter = 1;
	    break;
	}
    }
    if (i == ndyn || !haveStrtab || !haveStrsz || strsz == 0)
	goto malformed;
    ndyn = i;			/* the entries before DT_NULL */
    if (filter) {
	xlFail(why, n, "%s has filter entries a relay may not have (AUXILIARY "
	       "or FILTER)", c->real);
	goto done;
    }

    /* the string table, which glibc too reads at its address */
    if (xlFileOffset(ph, nph, strtab, strsz, &off) < 0)
	goto malformed;
    str = (char *)malloc((size_t)strsz);
    if (!str) {
	xlFail(why, n, "out of memory");
	goto done;
    }
    if (pread(c->fd, str, (size_t)strsz, (off_t)off) != (ssize_t)strsz)
	goto malformed;

    /*
     * Each library must be one this process has loaded already, found by
     * its name without a file being opened.  RTLD_NOLOAD never maps a
     * library that is not loaded, so nothing runs; but for a name that no
     * loaded object goes by, dlopen looks for the file (the name as a path
     * if it has a '/', else on the library path) and opens what it finds,
     * to compare its device and inode, and opening a FIFO waits for a
     * writer, with the server waiting in it.  So a name with a '/' is
     * refused, and dlopen is asked only for a name that is the last part
     * of a loaded object's path, which it then matches by name.
     */
    for (i = 0; i < ndyn; i++) {
	unsigned long long k;
	const char *lib;
	void *h;

	if (dyn[i].d_tag != DT_NEEDED)
	    continue;
	k = dyn[i].d_un.d_val;
	if (k >= strsz || !memchr(str + k, '\0', (size_t)(strsz - k)))
	    goto malformed;
	lib = str + k;
	if (strchr(lib, '/')) {
	    xlFail(why, n, "%s needs %s by path: a relay names its libraries "
		   "by soname", c->real, lib);
	    goto done;
	}
	h = dl_iterate_phdr(xlLoadedOne, (void *)lib) ?
	    dlopen(lib, RTLD_NOW | RTLD_NOLOAD) : NULL;
	if (!h) {
	    dlerror();
	    xlFail(why, n, "%s needs %s, which this X server does not use",
		   c->real, lib);
	    goto done;
	}
	dlclose(h);			/* RTLD_NOLOAD took a reference */
    }

    if ((flags1 & (DF_1_NODELETE | DF_1_INITFIRST)) || preinit) {
	xlFail(why, n, "%s has flags a relay may not have (NODELETE, INITFIRST "
	       "or PREINIT_ARRAY)", c->real);
	goto done;
    }
    rc = 0;
    goto done;

malformed:
    xlFail(why, n, "%s is not a well-formed shared object", c->real);
done:
    free(ph);
    free(dyn);
    free(str);
    return rc;
}


/****************************************************************************/
/* dlopen, and where an image is */

void *
xlDlopen(XlCopy *c, char *why, size_t n)
{
    const char *e;
    void *h;

    dlerror();
    /* every symbol now, and none shared with another image */
    h = dlopen(c->name, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
	e = dlerror();
	xlFail(why, n, "%s", e ? e : "dlopen failed");
    }
    return h;
}

const void *
xlImageBase(const void *entry, const char *name)
{
    Dl_info info;

    if (!entry || !dladdr(entry, &info) || !info.dli_fname ||
	strcmp(info.dli_fname, name) != 0)
	return NULL;
    return info.dli_fbase;
}

int
xlInImage(const void *base, const char *name, const void *p)
{
    Dl_info info;

    if (!p || !dladdr(p, &info) || !info.dli_fname)
	return 0;
    return info.dli_fbase == base && strcmp(info.dli_fname, name) == 0;
}

int
xlUnload(void *h, const char *name)
{
    void *again;

    dlclose(h);
    again = dlopen(name, RTLD_NOW | RTLD_NOLOAD);
    if (again) {
	dlclose(again);			/* RTLD_NOLOAD took a reference */
	return 0;
    }
    dlerror();
    return 1;
}

/* what xlImageRanges looks for, and what it finds */
typedef struct {
    const char *name;
    XlRange *r;
    int max, n;
    int found;
} XlRangeWalk;

static int
xlRangeOne(struct dl_phdr_info *info, size_t size, void *data)
{
    XlRangeWalk *w = (XlRangeWalk *)data;
    int i;

    if (!info->dlpi_name || strcmp(info->dlpi_name, w->name) != 0)
	return 0;
    w->found = 1;
    for (i = 0; i < info->dlpi_phnum && w->n < w->max; i++) {
	const ElfW(Phdr) *p = &info->dlpi_phdr[i];

	if (p->p_type != PT_LOAD || p->p_memsz == 0)
	    continue;
	w->r[w->n].start = (uintptr_t)(info->dlpi_addr + p->p_vaddr);
	w->r[w->n].end = w->r[w->n].start + (uintptr_t)p->p_memsz;
	w->n++;
    }
    return 1;				/* the one asked for: no more */
}

int
xlImageRanges(const char *name, XlRange *r, int max)
{
    XlRangeWalk w;

    w.name = name;
    w.r = r;
    w.max = max;
    w.n = 0;
    w.found = 0;
    dl_iterate_phdr(xlRangeOne, &w);
    return w.found ? w.n : -1;
}


/****************************************************************************/
/* the heap, for the tests (TIGHTVNC_TEST_XPRA_HEAP) */

long
xlHeapInUse(void)
{
#if defined(__GLIBC__) && \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    struct mallinfo2 mi = mallinfo2();

    /* in the arenas, and mapped on its own */
    return (long)(mi.uordblks + mi.hblkhd);
#else
    return -1;
#endif
}


/****************************************************************************/
/*
 * SIGUSR2.  Blocked, so that it interrupts no select: RFB's ReadExact and
 * WriteExact take an interrupted select for an error and drop the viewer.
 * Pending, it makes a signalfd readable, which wakes the main select; it
 * is not lost, and several coalesce.
 */

int
xlBlockUsr2(void (*backup)(int))
{
    struct sigaction sa;
    sigset_t set;

    /* SigCgt shows it handled, and it is caught should it ever be unblocked */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = backup;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR2, &sa, NULL) < 0)
	return -1;
    /*
     * Blocked for good.  The server starts no process today; one started
     * later inherits the mask, and must unblock SIGUSR2 itself.
     */
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    return sigprocmask(SIG_BLOCK, &set, NULL);
}

int
xlSignalFd(void)
{
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    return signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
}

int
xlDrainSignalFd(int fd)
{
    struct signalfd_siginfo si;
    int n = 0;

    for (;;) {
	ssize_t got = read(fd, &si, sizeof(si));

	if (got == (ssize_t)sizeof(si)) {
	    n++;
	    continue;
	}
	if (got < 0 && errno == EINTR)
	    continue;
	return n;			/* EAGAIN: no more */
    }
}
