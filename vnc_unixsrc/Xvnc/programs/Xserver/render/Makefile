SRCS = render.c animcur.c picture.c glyph.c filter.c mipict.c mirect.c mitrap.c mitri.c miglyph.c miindex.c renderedge.c
OBJS = $(SRCS:.c=.o)
INCS = -I. -I../include -I../mi -I../../../exports/include/X11 -I../../../include/extensions -I../../../include/fonts -I../../../exports/include $(PIXMAN_CFLAGS)
DEFS +=

all: librender.a

librender.a: $(OBJS)
	$(RM) $@
	$(AR) cqs $@ $^

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(INCS) $(DEFS) -o $@ $<

clean:
	$(RM) $(OBJS) librender.a

install:

.PHONY: all clean install
