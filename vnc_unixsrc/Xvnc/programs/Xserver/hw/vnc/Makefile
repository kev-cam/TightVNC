# The definitions every part of the server is compiled with (_XSERVER64 on
# a 64 bit machine, for one) are exported by Xvnc/Makefile.  Objects built
# without them lay out the server's structures differently, link all the
# same, and the server then crashes as it starts.
ifndef LN
$(error run make in vnc_unixsrc/Xvnc or above, not in this directory)
endif

# The X server's part of the Xpra relay (xpra_core.c, xpra_load.c) goes into
# libvnc.a.  The relay itself (xpra.c, xpra_wire.c) does not: it is
# xpra-relay.so, which Xvnc loads at start-up and loads again on SIGUSR2
# (tightvncserver -reload).  See xpra_mod.h.
SRCS = init.c sockets.c kbdptr.c cmap.c draw.c cutpaste.c dispcur.c sprite.c rfbserver.c translate.c httpd.c auth.c rre.c corre.c stats.c hextile.c zlib.c tight.c cursor.c xpra_core.c xpra_load.c vncpict.c winpix.c
OBJS = $(SRCS:.c=.o)
INCS = -I. -I../../../../exports/include/X11 -I../../../../include/fonts -I../../cfb -I../../mfb -I../../mi -I../../include -I../../os -I../../../../../include -I../../../../exports/include -I../../render $(PIXMAN_CFLAGS)
DEFS += -DDDXOSINIT -DSERVER_LOCK -DDDXOSFATALERROR -DDDXTIME -DPART_NET

RELAY = xpra-relay.so
RELAY_OBJS = xpra.pic.o xpra_wire.pic.o
RELAY_CC = $(CC) -c -fPIC -fvisibility=hidden $(CPPFLAGS) $(CFLAGS) $(DEFS) $(INCS)
# The libraries Xvnc links (Xserver/Makefile LIBS): a relay that calls one of
# their functions binds to it there, and so needs only libraries the server
# has loaded, which the core checks before dlopen (xlCheckDynamic).
RELAY_LIBS = -Wl,--as-needed -lm -lz -ljpeg
# What the relay must never use: each keeps a pointer into it in the server,
# makes a registration only it could undo, closes an fd behind the core's
# back, starts a process, or ends the server (xpra_mod.h).  Names as the
# relay imports them: glibc links atexit, at_quick_exit and pthread_atfork
# into the caller, which then imports __cxa_atexit, __cxa_at_quick_exit and
# __register_atfork.
RELAY_FORBIDDEN = AddCallback|DeleteCallback|DeleteCallbackList|CallCallbacks|RegisterBlockAndWakeupHandlers|RemoveBlockAndWakeupHandlers|TimerSet|TimerCancel|TimerFree|TimerForce|TimerCheck|AddEnabledDevice|RemoveEnabledDevice|QueueWorkProc|CreateNewResourceType|CreateNewResourceClass|Allocate[A-Za-z]*Private[A-Za-z]*|AddExtension|AddInputDevice|Register[A-Za-z]*Device|Init[A-Za-z]*DeviceStruct|RegisterFPEFunctions|OsSignal|signal|sigaction|sigprocmask|pthread_sigmask|bsd_signal|__sysv_signal|sigset|atexit|__cxa_atexit|on_exit|pthread_atfork|__register_atfork|pthread_create|fork|vfork|system|popen|execl|execle|execlp|execv|execve|execvp|execvpe|fexecve|posix_spawn|posix_spawnp|clone|dlopen|dlmopen|dlclose|exit|_exit|_Exit|quick_exit|at_quick_exit|__cxa_at_quick_exit|pthread_exit|abort|raise|kill|__assert_fail|FatalError|UseMsg|GiveUp|AbortServer|close|close_range|closefrom|dup2|dup3|ProcVector|SwappedProcVector|InitialVector|EventSwapVector|ReplySwapVector|k5_Vector|ClientStateCallback|xpra.*

# The release, and the commit the server is built from (vnc_unixsrc/build-id):
# -version, the log and the Xpra hello say both.  buildid.h is written
# again only when one of them changes, so that a build with nothing new
# compiles nothing.
RELEASE = TightVNC-1.3.11

all: libvnc.a $(RELAY) relay.ldflags relay-cc.txt

# xpra.o and xpra_wire.o are from before the relay was a module: left in an
# existing tree, install's check would find xpra.c newer than xpra.o for ever
libvnc.a: $(OBJS)
	$(RM) $@ xpra.o xpra_wire.o
	$(AR) cqs $@ $^

buildid.h: FORCE
	@id=`sh ../../../../../build-id 2>/dev/null`; [ -n "$$id" ] || id=unknown; \
	printf '#define XVNCRELEASE "%s"\n#define XVNCBUILD "%s"\n' '$(RELEASE)' "$$id" > buildid.h.new; \
	if cmp -s buildid.h.new buildid.h; then rm -f buildid.h.new; else mv -f buildid.h.new buildid.h; fi

# the digest of the server headers the relay is built against (xpra_abi.h)
relaydigest.h: FORCE
	@h=`$(CC) -MM -MG $(CPPFLAGS) $(DEFS) $(INCS) xpra.c | tr ' \134' '\n\n' | grep '\.h$$' | \
	    grep -v -x -e buildid.h -e relaydigest.h -e xpra_wire.h | LC_ALL=C sort -u`; \
	[ -n "$$h" ] || { echo "*** relaydigest.h: no headers listed"; exit 1; }; \
	d=`{ echo '$(DEFS)'; cat $$h; } | sha1sum | cut -c1-40`; \
	printf '#ifndef XPRA_HEADER_DIGEST\n#define XPRA_HEADER_DIGEST "%s"\n#endif\n' "$$d" > relaydigest.h.new; \
	if cmp -s relaydigest.h.new relaydigest.h; then rm -f relaydigest.h.new; else mv -f relaydigest.h.new relaydigest.h; fi

init.o: init.c buildid.h
	$(CC) -c $(CPPFLAGS) $(CFLAGS) -Wno-error=format-security $(DEFS) $(INCS) -o $@ $<

xpra_core.o: xpra_core.c xpra.h xpra_mod.h xpra_abi.h xpra_load.h buildid.h relaydigest.h
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(DEFS) $(INCS) -o $@ xpra_core.c

# no X header and no server DEFS: its _GNU_SOURCE must not reach them
xpra_load.o: xpra_load.c xpra_load.h xpra_mod.h
	$(CC) -c $(CPPFLAGS) $(CFLAGS) -o $@ xpra_load.c

xpra.pic.o: xpra.c xpra_mod.h xpra_abi.h xpra_wire.h buildid.h relaydigest.h
	$(RELAY_CC) -o $@ xpra.c

xpra_wire.pic.o: xpra_wire.c xpra_wire.h
	$(RELAY_CC) -o $@ xpra_wire.c

# Written as .new and renamed: a file a server has mapped is never changed.
# Each list nm makes of its names goes through grep, whose status is the
# answer: 0, a name found, refuses the relay; 1, none, lets it through; any
# other (a pattern grep cannot read) refuses it, as nm failing does: a check
# that could not be made has not passed.
$(RELAY): $(RELAY_OBJS) xpra-relay.map
	$(CC) -shared $(LDFLAGS) -Wl,--version-script=xpra-relay.map -o $@.new $(RELAY_OBJS) $(RELAY_LIBS)
	@refuse() { echo "*** $$*"; rm -f $@.new $@.nm; exit 1; }; \
	nm -D --undefined-only $@.new > $@.nm || refuse "nm failed on $@.new"; \
	bad=`awk '{ n = $$NF; sub(/@.*/, "", n); print n }' $@.nm | grep -E -x '$(RELAY_FORBIDDEN)'`; \
	case $$? in \
	0) refuse "the Xpra relay must not use:" $$bad "(see xpra_mod.h)";; \
	1) ;; \
	*) refuse "RELAY_FORBIDDEN is not a valid pattern";; \
	esac; \
	nm -D --defined-only $@.new > $@.nm || refuse "nm failed on $@.new"; \
	more=`awk '{ print $$NF }' $@.nm | grep -v -x xpraRelayEntry`; \
	case $$? in \
	0) refuse "the Xpra relay exports more than xpraRelayEntry:" $$more;; \
	1) ;; \
	*) refuse "grep failed on the names the Xpra relay exports";; \
	esac; \
	rm -f $@.nm
	mv -f $@.new $@

# what Xvnc must define for the relay: the symbols it leaves undefined that
# carry no version and that no library it needs defines (zlib's carry no
# version either); written only when it changes
relay.ldflags: $(RELAY)
	@files=; for l in `readelf -d $(RELAY) | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p'`; do \
	    f=`$(CC) -print-file-name=$$l`; [ -f "$$f" ] || { echo "*** relay.ldflags: cannot find $$l"; exit 1; }; \
	    files="$$files $$f"; done; \
	nm -D -A --defined-only $$files | awk '{ n = $$NF; sub(/@.*/, "", n); print n }' | LC_ALL=C sort -u > $@.libs; \
	nm -D --undefined-only $(RELAY) | awk '$$1 == "U" && $$2 !~ /@/ { print $$2 }' | LC_ALL=C sort -u | \
	    LC_ALL=C comm -23 - $@.libs | sed 's/^/-Wl,--require-defined=/' > $@.new; \
	rm -f $@.libs; \
	if cmp -s $@.new $@; then rm -f $@.new; else mv -f $@.new $@; fi

# the relay's compile line, for tests/run-tests (relay_abi_real), run in this directory
relay-cc.txt: FORCE
	@echo '$(RELAY_CC)' > $@.new; if cmp -s $@.new $@; then rm -f $@.new; else mv -f $@.new $@; fi

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(DEFS) $(INCS) -o $@ $<

clean:
	$(RM) $(OBJS) libvnc.a buildid.h buildid.h.new relaydigest.h relaydigest.h.new xpra.o xpra_wire.o \
	    $(RELAY_OBJS) $(RELAY) $(RELAY).new $(RELAY).nm relay.ldflags relay.ldflags.new relay.ldflags.libs \
	    relay-cc.txt relay-cc.txt.new

install:

# A command, not an empty rule: smak drops an empty rule's target as a
# prerequisite in a sub-make, and then never remakes buildid.h.  Phony, or
# "make -t" would make a file of that name, and buildid.h never again.
FORCE:
	@:

.PHONY: all clean install FORCE

# (kbdptr.c includes kbdxkb.c)
kbdptr.o: kbdxkb.c
