# see ../Makefile: the same flags when make is run in this directory
CFLAGS ?= -O2 -g -std=gnu90
SRCS = vncconnect.c
OBJS = $(SRCS:.c=.o)
INCS =
LIBS = -lX11 -lXext

all: vncconnect

vncconnect: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

%.o: %.c
	$(CC) -c $(CPPFLAGS) $(CFLAGS) $(INCS) -o $@ $<

clean:
	$(RM) $(OBJS) vncconnect

install:

.PHONY: all clean install
