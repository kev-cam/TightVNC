/* xkb-config.h: where TightVNC's Xvnc finds the XKB data and xkbcomp
 * (Debian's xkb-data and x11-xkb-utils), and puts the keymaps it compiles. */
#ifndef _XKB_CONFIG_H_
#define _XKB_CONFIG_H_
#define __XKBDEFRULES__ "evdev"
#define XKB_BASE_DIRECTORY "/usr/share/X11/xkb"
#define XKB_BIN_DIRECTORY "/usr/bin"
#define XKM_OUTPUT_DIR "/tmp/"
#endif
