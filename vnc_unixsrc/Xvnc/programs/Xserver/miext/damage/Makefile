SRCS = damage.c
OBJS = $(SRCS:.c=.o)
INCS = -I.  -I../../include -I../../mi -I../../render -I../../../../exports/include/X11 -I../../../../include/extensions -I../../../../include/fonts -I../../../../exports/include $(PIXMAN_CFLAGS)
DEFS +=

all: libdamage.a

libdamage.a: $(OBJS)
	$(RM) $@
	$(AR) cqs $@ $^

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(INCS) $(DEFS) -o $@ $<

clean:
	$(RM) $(OBJS) libdamage.a

install:

.PHONY: all clean install
