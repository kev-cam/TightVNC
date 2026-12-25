SRCS = xfixes.c select.c cursor.c region.c saveset.c
OBJS = $(SRCS:.c=.o)
INCS = -I. -I../include -I../mi -I../render -I../../../exports/include/X11 -I../../../include/extensions -I../../../include/fonts -I../../../exports/include $(PIXMAN_CFLAGS)
DEFS +=

all: libxfixes.a

libxfixes.a: $(OBJS)
	$(RM) $@
	$(AR) cqs $@ $^

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(INCS) $(DEFS) -o $@ $<

clean:
	$(RM) $(OBJS) libxfixes.a

install:

.PHONY: all clean install
