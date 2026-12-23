/* zdwin - runs a CardputerZero app, made for the bare LCD, in an X window.
 *
 *   zdwin NAME KEYS COMMAND
 *
 * The app draws into a file and reads keys from a socket (see zdfb.c); this
 * shows the picture enlarged by a whole number and passes the window's keys on.
 * KEYS are Alt+letter shortcuts zerodesk must leave to the app.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include "vnkeys.h"
#include "vnmap.h"

#define W 320
#define H 170
#define MAXCL 16

static Display *dpy;
static Window win;
static int scr, ww, wh;
static uint16_t *fb, seen[W * H];
static int stride = W;
static char dir[80];
static int cl[MAXCL], ncl;
static uint8_t down[256];
static int alone;               /* a modifier went down and nothing was typed since */
static XImage *im;
static XShmSegmentInfo shm;
static pid_t child;

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void cleanup(void)
{
    char p[100];
    if (!*dir) return;
    snprintf(p, sizeof p, "%s/fb", dir); unlink(p);
    snprintf(p, sizeof p, "%s/kbd", dir); unlink(p);
    rmdir(dir);
}

static void send_keys(const int *codes, int n, int value)   /* value 2: press and release each */
{
    struct input_event ev[16];
    int k = 0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    memset(ev, 0, sizeof ev);
    for (int i = 0; i < n; i++) {
        ev[k].type = EV_KEY; ev[k].code = codes[i]; ev[k++].value = value != 0;
        if (value == 2) { ev[k].type = EV_KEY; ev[k].code = codes[i]; ev[k++].value = 0; }
    }
    ev[k++].type = EV_SYN;
    for (int i = 0; i < k; i++) { ev[i].input_event_sec = t.tv_sec; ev[i].input_event_usec = t.tv_nsec / 1000; }
    for (int i = ncl - 1; i >= 0; i--)
        if (send(cl[i], ev, k * sizeof ev[0], MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && errno != EAGAIN) {
            close(cl[i]);
            cl[i] = cl[--ncl];
        }
}

static void send_key(int code, int value) { send_keys(&code, 1, value); }

static int is_mod(int c)
{
    return c == KEY_LEFTSHIFT || c == KEY_RIGHTSHIFT || c == KEY_LEFTCTRL || c == KEY_RIGHTCTRL ||
           c == KEY_LEFTALT || c == KEY_RIGHTALT;
}

static void on_key(int xcode, int press)
{
    int code = xcode - 8;
    if (code <= 0 || code > 247) return;
    for (unsigned i = 0; i < sizeof vnmap / sizeof vnmap[0]; i++)
        if (vnmap[i][1] == xcode) {         /* a Vietnamese letter, sent the way vnimed does */
            int idx = vnk_index(vnmap[i][0]);
            int seq[3] = {VNK_MARK, vnk_digits[idx >> 5], vnk_digits[idx & 31]};
            if (press) { send_keys(seq, 3, 2); alone = 0; }
            return;
        }
    if (down[code] == press) return;        /* X autorepeat: the apps repeat by themselves */
    /* zerodesk already makes tapped modifiers stick; keep the app from doing it again */
    if (!press && is_mod(code) && alone) { send_key(KEY_UNKNOWN, 2); alone = 0; }
    if (press) alone = is_mod(code);
    down[code] = press;
    send_key(code, press);
}

static void release_all(void) { for (int i = 1; i < 248; i++) if (down[i]) on_key(i + 8, 0); }

static void resize(void)
{
    if (im) { XShmDetach(dpy, &shm); XSync(dpy, False); shmdt(shm.shmaddr); im->data = NULL; XDestroyImage(im); im = NULL; }
    int s = ww / W < wh / H ? ww / W : wh / H;
    if (s < 1) s = 1;
    im = XShmCreateImage(dpy, DefaultVisual(dpy, scr), DefaultDepth(dpy, scr), ZPixmap, NULL, &shm, W * s, H * s);
    if (!im) exit(1);
    shm.shmid = shmget(IPC_PRIVATE, (size_t)im->bytes_per_line * im->height, IPC_CREAT | 0600);
    shm.shmaddr = im->data = shmat(shm.shmid, NULL, 0);
    XShmAttach(dpy, &shm);
    XSync(dpy, False);
    shmctl(shm.shmid, IPC_RMID, NULL);
    XClearWindow(dpy, win);
}

static void draw(int y0, int y1)        /* rows of the LCD picture */
{
    int s = im->width / W, wide = im->bits_per_pixel == 32;
    for (int y = y0; y < y1; y++) {
        char *row = im->data + (size_t)y * s * im->bytes_per_line;
        for (int x = 0; x < W * s; x += s) {
            unsigned v = seen[y * W + x / s];
            if (wide) v = (v >> 11) << 19 | (v >> 5 & 63) << 10 | (v & 31) << 3;
            for (int i = 0; i < s; i++) if (wide) ((uint32_t *)row)[x + i] = v; else ((uint16_t *)row)[x + i] = v;
        }
        for (int i = 1; i < s; i++) memcpy(row + (size_t)i * im->bytes_per_line, row, im->bytes_per_line);
    }
    XShmPutImage(dpy, win, DefaultGC(dpy, scr), im, 0, y0 * s, (ww - W * s) / 2, (wh - H * s) / 2 + y0 * s,
                 W * s, (y1 - y0) * s, False);
    XSync(dpy, False);          /* the server is done with the segment after this */
}

static int look(void)           /* 1 when the app has drawn something new */
{
    int a = H, b = 0;
    for (int y = 0; y < H; y++)
        if (memcmp(seen + y * W, fb + y * stride, W * 2)) {
            memcpy(seen + y * W, fb + y * stride, W * 2);
            if (y < a) a = y;
            b = y + 1;
        }
    if (b) draw(a, b);
    return b != 0;
}

static void on_signal(int s) { if (s != SIGCHLD) { if (child > 0) kill(child, SIGTERM); cleanup(); _exit(0); } }

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: zdwin NAME KEYS COMMAND\n"); return 2; }
    const char *name = argv[1], *run = getenv("XDG_RUNTIME_DIR"), *lib = getenv("ZD_LIB");
    if (!(dpy = XOpenDisplay(NULL))) return 1;
    fcntl(ConnectionNumber(dpy), F_SETFD, FD_CLOEXEC);
    scr = DefaultScreen(dpy);
    snprintf(dir, sizeof dir, "%.50s/zdwin-%d", run ? run : "/tmp", (int)getpid());
    if (mkdir(dir, 0700) < 0) { perror(dir); *dir = 0; return 1; }
    atexit(cleanup);

    struct fb_fix_screeninfo fix;
    size_t len = W * H * 2;
    char p[100];
    int real = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (real >= 0 && ioctl(real, FBIOGET_FSCREENINFO, &fix) == 0) {
        stride = fix.line_length / 2;
        len = fix.smem_len > (size_t)fix.line_length * H ? fix.smem_len : (size_t)fix.line_length * H;
    }
    if (real >= 0) close(real);
    snprintf(p, sizeof p, "%s/fb", dir);
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0 || ftruncate(fd, len) < 0) { perror(p); return 1; }
    fb = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (fb == MAP_FAILED) return 1;

    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s/kbd", dir);
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 8) < 0) { perror(a.sun_path); return 1; }

    int s = DisplayWidth(dpy, scr) >= 1600 && DisplayHeight(dpy, scr) >= 900 ? 3 : 2;
    ww = W * s; wh = H * s;
    win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, ww, wh, 0, 0, 0);
    XSelectInput(dpy, win, KeyPressMask | KeyReleaseMask | StructureNotifyMask | ExposureMask | FocusChangeMask);
    XSizeHints h = {.flags = PMinSize, .min_width = W, .min_height = H};
    XSetWMNormalHints(dpy, win, &h);
    XWMHints wmh = {.flags = InputHint, .input = True};
    XSetWMHints(dpy, win, &wmh);
    XClassHint ch = {(char *)"zdwin", (char *)name};
    XSetClassHint(dpy, win, &ch);
    XStoreName(dpy, win, name);
    XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_NAME", False), XInternAtom(dpy, "UTF8_STRING", False), 8,
                    PropModeReplace, (const unsigned char *)name, strlen(name));
    /* a dot in front, so that the property exists even with no keys to claim */
    snprintf(p, sizeof p, ".%s", argv[2]);
    XChangeProperty(dpy, win, XInternAtom(dpy, "_ZERODESK_KEYS", False), XA_STRING, 8, PropModeReplace,
                    (unsigned char *)p, strlen(p));
    Atom del = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &del, 1);
    XkbSetDetectableAutoRepeat(dpy, True, NULL);

    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    child = fork();
    if (child == 0) {
        char cmd[600], so[200];
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        for (int i = 1; i < 32; i++) signal(i, SIG_DFL);
        snprintf(so, sizeof so, "%s/zdfb.so", lib ? lib : "/usr/lib/zerodesk");
        snprintf(cmd, sizeof cmd, "exec %s", argv[3]);
        setenv("ZDWIN_DIR", dir, 1);
        setenv("LD_PRELOAD", so, 1);
        /* what the launcher gives its apps */
        setenv("APPLAUNCH_LINUX_FBDEV_DEVICE", "/dev/fb_lcd", 1);
        setenv("LV_LINUX_FBDEV_DEVICE", "/dev/fb_lcd", 1);
        setenv("APPLAUNCH_LINUX_KEYBOARD_DEVICE", "/dev/input/by-path/platform-3f804000.i2c-event", 1);
        setenv("LV_LINUX_KEYBOARD_DEVICE", "/dev/input/by-path/platform-3f804000.i2c-event", 1);
        setenv("APPLAUNCH_LINUX_KEYBOARD_MAP", "/usr/share/keymaps/tca8418_keypad_m5stack_keymap.map", 1);
        if (chdir("/usr/share/APPLaunch") < 0) perror("chdir");
        execl("/bin/sh", "sh", "-c", cmd, NULL);
        _exit(127);
    }
    resize();
    XMapWindow(dpy, win);

    long start = now_ms(), busy = start, term = 0;
    for (;;) {
        int st;
        if (waitpid(child, &st, WNOHANG) == child) {
            if (!term && (!WIFEXITED(st) || WEXITSTATUS(st)) && now_ms() - start < 5000) {
                char note[120];         /* zerodesk shows it: the window goes away with us */
                int n = snprintf(note, sizeof note, "%s: stopped at once (%s %d)", name,
                                 WIFEXITED(st) ? "code" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
                XChangeProperty(dpy, RootWindow(dpy, scr), XInternAtom(dpy, "_ZERODESK_NOTE", False), XA_STRING, 8,
                                PropModeReplace, (unsigned char *)note, n);
            }
            XCloseDisplay(dpy);
            return 0;
        }
        long t = now_ms();
        if (term && t - term > 3000) { kill(child, SIGKILL); term = t; }
        while (XPending(dpy)) {
            XEvent e;
            XNextEvent(dpy, &e);
            switch (e.type) {
            case KeyPress: case KeyRelease: busy = t; on_key(e.xkey.keycode, e.type == KeyPress); break;
            case FocusOut: if (e.xfocus.mode == NotifyNormal || e.xfocus.mode == NotifyWhileGrabbed) release_all(); break;
            case ConfigureNotify:
                if (e.xconfigure.width != ww || e.xconfigure.height != wh) {
                    ww = e.xconfigure.width; wh = e.xconfigure.height;
                    resize();
                    draw(0, H);
                }
                break;
            case Expose: if (!e.xexpose.count) draw(0, H); break;
            case ClientMessage:
                if ((Atom)e.xclient.data.l[0] == del && !term) { term = t; kill(child, SIGTERM); }
                break;
            }
        }
        if (look()) busy = t;
        struct pollfd pf[2] = {{ConnectionNumber(dpy), POLLIN, 0}, {ls, POLLIN, 0}};
        XFlush(dpy);
        if (poll(pf, 2, t - busy < 2000 ? 33 : 100) > 0 && pf[1].revents & POLLIN) {
            int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (c >= 0 && ncl == MAXCL) { close(cl[0]); cl[0] = cl[--ncl]; }
            if (c >= 0) cl[ncl++] = c;
        }
    }
}
