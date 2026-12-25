# RENDER is drawn by pixman: built in when pkg-config finds it
export PIXMAN_CFLAGS := $(shell pkg-config --cflags pixman-1 2>/dev/null)
PIXMAN_LIBS := $(shell pkg-config --libs pixman-1 2>/dev/null)
HAVE_PIXMAN := $(shell pkg-config --exists pixman-1 2>/dev/null && echo yes)
ifeq ($(HAVE_PIXMAN),yes)
DEFS += -DRENDER -DCOMPOSITE
RENDER_DIR = render composite
RENDER_LIB = composite/libcomposite.a render/librender.a $(PIXMAN_LIBS)
endif

DEFS += -DXFIXES -DDAMAGE -DXKB -DXKB_IN_SERVER -DXKB_DFLT_DISABLED=FALSE -DARGB_CURSOR  -DSHAPE  -DSTATIC_COLOR -DAVOID_GLYPHBLT -DPIXPRIV -DMITMISC -DXTEST -DXSYNC -DXCMISC -DMITSHM -DBIGREQS -DGLX_MODULE # -DGCCUSESGAS # <- Only required for assembler optimization which has been disabled in Makefile.cfb-common
LIBS = dix/libdix.a os/libos.a ../../lib/Xau/libXau.a ../../lib/Xdmcp/libXdmcp.a ../../lib/font/libfont.a  hw/vnc/libvnc.a ../../../libvncauth/libvncauth.a cfb/libcfb.a cfb16/libcfb.a cfb24/libcfb.a cfb32/libcfb.a mfb/libmfb.a dix/libxpstubs.a mi/libmi.a Xext/libext.a xfixes/libxfixes.a damageext/libdamageext.a miext/damage/libdamage.a xkb/libxkb.a $(RENDER_LIB)   -lm -lz -ljpeg
SUBDIRS = dix os mi Xext xfixes miext/damage damageext xkb $(RENDER_DIR)   mfb cfb cfb16 cfb24 cfb32 hw/vnc

all: Xvnc

# Exported, every name of the server is there for the Xpra relay that Xvnc
# loads (hw/vnc/xpra-relay.so), and relay.ldflags (a response file of
# --require-defined) pulls in each one it needs that nothing else does.
Xvnc: $(SUBDIRS)
	$(CC) $(LDFLAGS) -Wl,--export-dynamic @hw/vnc/relay.ldflags -o $@ -Wl,--start-group $(LIBS) -Wl,--end-group

cfb16 cfb24 cfb32: cfb

$(SUBDIRS):
	$(MAKE) -C $@ $(MAKECMDGOALS)

clean: $(SUBDIRS)
	$(RM) Xvnc

install:

.PHONY: all clean install $(SUBDIRS)
