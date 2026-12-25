SRCS = compalloc.c compext.c compinit.c compwindow.c
OBJS = $(SRCS:.c=.o)
INCS = -I. -I../include -I../mi -I../render -I../miext/damage -I../damageext -I../xfixes -I../../../exports/include/X11 -I../../../include/extensions -I../../../include/fonts -I../../../exports/include $(PIXMAN_CFLAGS)
DEFS +=

all: libcomposite.a

libcomposite.a: $(OBJS)
	$(RM) $@
	$(AR) cqs $@ $^

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(INCS) $(DEFS) -o $@ $<

clean:
	$(RM) $(OBJS) libcomposite.a

install:

.PHONY: all clean install
