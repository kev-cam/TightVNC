SRCS = damageext.c
OBJS = $(SRCS:.c=.o)
INCS = -I. -I../miext/damage -I../xfixes -I../include -I../mi -I../render -I../../../exports/include/X11 -I../../../include/extensions -I../../../include/fonts -I../../../exports/include $(PIXMAN_CFLAGS)
DEFS +=

all: libdamageext.a

libdamageext.a: $(OBJS)
	$(RM) $@
	$(AR) cqs $@ $^

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(INCS) $(DEFS) -o $@ $<

clean:
	$(RM) $(OBJS) libdamageext.a

install:

.PHONY: all clean install
