/* tests/bigimage.c, built by run-tests for test_big_images: a big image put
 * and got, as a browser or a mail program draws a large window.
 *   bigimage core|shm|shmget WIDTH HEIGHT
 * core: XPutImage onto a pixmap; shm: XShmPutImage; shmget: XShmGetImage of
 * a pixmap. An odd WIDTH makes a scanline padded to 32 bits (the protocol's)
 * differ from one padded to 64 (this server's, on 64-bit machines), so the
 * server copies the image before it draws it. Exit status 0 when the server
 * answered, 1 when the request failed, 2 when the connection was lost. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>

static int failed;

static int on_error(Display *d, XErrorEvent *e)
{
    char buf[200];
    XGetErrorText(d, e->error_code, buf, sizeof buf);
    fprintf(stderr, "bigimage: X error: %s (request %d.%d)\n", buf, e->request_code, e->minor_code);
    failed = 1;
    return 0;
}

static int on_io_error(Display *d)
{
    (void)d;
    fprintf(stderr, "bigimage: the connection to the server was lost\n");
    exit(2);
}

int main(int argc, char **argv)
{
    Display *d;
    Pixmap pm;
    GC gc;
    XImage *img;
    XShmSegmentInfo si;
    int w, h, scr, depth, shm;
    Visual *vis;

    if (argc != 4 || (w = atoi(argv[2])) <= 0 || (h = atoi(argv[3])) <= 0) {
        fprintf(stderr, "usage: bigimage core|shm|shmget WIDTH HEIGHT\n");
        return 1;
    }
    shm = strcmp(argv[1], "core") != 0;
    if (!(d = XOpenDisplay(NULL))) {
        fprintf(stderr, "bigimage: cannot open the display\n");
        return 2;
    }
    XSetErrorHandler(on_error);
    XSetIOErrorHandler(on_io_error);
    scr = DefaultScreen(d);
    depth = DefaultDepth(d, scr);
    vis = DefaultVisual(d, scr);
    pm = XCreatePixmap(d, RootWindow(d, scr), w, h, depth);
    gc = XCreateGC(d, pm, 0, NULL);
    if (shm) {
        if (!XShmQueryExtension(d)) {
            fprintf(stderr, "bigimage: no MIT-SHM\n");
            return 1;
        }
        img = XShmCreateImage(d, vis, depth, ZPixmap, NULL, &si, w, h);
        si.shmid = shmget(IPC_PRIVATE, (size_t)img->bytes_per_line * h, IPC_CREAT | 0600);
        if (si.shmid < 0) {
            perror("bigimage: shmget");
            return 1;
        }
        si.shmaddr = img->data = shmat(si.shmid, NULL, 0);
        si.readOnly = False;
        XShmAttach(d, &si);
        XSync(d, False);
        shmctl(si.shmid, IPC_RMID, NULL);       /* gone once both ends detach */
        memset(img->data, 0x5a, (size_t)img->bytes_per_line * h);
        if (strcmp(argv[1], "shmget") == 0) {
            XFillRectangle(d, pm, gc, 0, 0, w, h);
            XShmGetImage(d, pm, img, 0, 0, AllPlanes);
        } else {
            XShmPutImage(d, pm, gc, img, 0, 0, 0, 0, w, h, False);
        }
    } else {
        char *data = malloc((size_t)((w * 4 + 3) & ~3) * h);
        if (!data)
            return 1;
        memset(data, 0x5a, (size_t)((w * 4 + 3) & ~3) * h);
        img = XCreateImage(d, vis, depth, ZPixmap, 0, data, w, h, 32, 0);
        XPutImage(d, pm, gc, img, 0, 0, 0, 0, w, h);
    }
    XSync(d, False);
    printf("bigimage: %s %dx%d %s\n", argv[1], w, h, failed ? "failed" : "done");
    return failed;
}
