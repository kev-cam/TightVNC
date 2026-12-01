# see ../Makefile: the same flags when make is run in this directory
CFLAGS ?= -O2 -g -std=gnu90
SRCS = vncauth.c d3des.c
OBJS = $(SRCS:.c=.o)
INCS = -I. -I../include

all: libvncauth.a

libvncauth.a: $(OBJS)
	$(RM) $@
	$(AR) cqs $@ $^

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(INCS) -o $@ $<

clean:
	$(RM) $(OBJS) libvncauth.a

install:

.PHONY: all clean install
