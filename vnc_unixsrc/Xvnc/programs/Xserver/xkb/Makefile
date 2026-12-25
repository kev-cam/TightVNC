SRCS = xkbvnc.c ddxBeep.c ddxCtrls.c ddxFakeBtn.c ddxFakeMtn.c ddxInit.c ddxKeyClick.c ddxLEDs.c ddxLoad.c ddxList.c ddxDevBtn.c xkb.c xkbUtils.c xkbEvents.c xkbAccessX.c xkbSwap.c xkbLEDs.c xkbInit.c xkbActions.c xkbPrKeyEv.c maprules.c xkmread.c xkbtext.c xkbfmisc.c xkberrs.c xkbout.c XKBMisc.c XKBAlloc.c XKBGAlloc.c XKBMAlloc.c ddxVT.c ddxPrivate.c ddxKillSrv.c
OBJS = $(SRCS:.c=.o)
INCS = -I. -I../include -I../mi -I../../../exports/include/X11 -I../../../include/extensions -I../../../include/fonts -I../../../exports/include
DEFS +=

all: libxkb.a

libxkb.a: $(OBJS)
	$(RM) $@
	$(AR) cqs $@ $^

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(INCS) $(DEFS) -o $@ $<

clean:
	$(RM) $(OBJS) libxkb.a

install:

.PHONY: all clean install
