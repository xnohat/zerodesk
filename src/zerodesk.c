/* zerodesk - small X11 window manager for the M5 CardputerZero.
 *
 * Handheld (320x170 LCD): one application at a time fills a virtual screen of
 * 640x340 or more, shown either shrunk to fit or 1:1 with the view following
 * the pointer. PC (external monitor connected): floating windows with title
 * bars and a taskbar. The layout switches when a monitor comes or goes.
 *
 * The LCD and the built-in keyboard belong to seats of their own on this
 * machine, so X only has the HDMI output. zerodesk copies the X screen to the
 * LCD framebuffer itself and passes keys on through XTest. That also lets
 * applications survive a monitor being plugged or unplugged.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xft/Xft.h>
#include <X11/Xlib.h>
#include <X11/Xproto.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/keysym.h>
#include "clip.h"
#include "vnime.h"
#include "vnkeys.h"
#include "vnmap.h"

#ifndef KEYMAP
#define KEYMAP "/usr/share/zerodesk/cardputer.xkb"
#endif
#define LCD_W 320
#define LCD_H 170
#define MAX_ZOOM 4.0
#define TITLE_H 26
#define EDGE 4
#define BAR_H 30
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define CLEAN(m) ((m) & (ShiftMask | ControlMask | Mod1Mask | Mod4Mask))

typedef struct Client Client;
struct Client {
    Window win, frame;
    int x, y, w, h;             /* frame position, client size: as shown */
    int fx, fy, fw, fh;         /* the same while floating */
    int minw, minh, maxw, maxh;
    int raw;                    /* an LCD app in a zdwin window */
    char keys[16];              /* the Alt+letters it wants for itself */
    int dialog, nodeco, max, full, hidden, unmaps, input, placed;
    Window parent;
    char title[160];
    Client *next;               /* most recently used first */
};

enum { WM_PROTOCOLS, WM_DELETE, WM_TAKE_FOCUS, WM_STATE, WM_CHANGE_STATE, MOTIF, UTF8,
       N_SUPPORTED, N_CHECK, N_NAME, N_ACTIVE, N_LIST, N_STATE, N_FULL, N_MAXH, N_MAXV,
       N_HIDDEN, N_TYPE, N_DIALOG, N_SPLASH, N_DOCK, N_DESKTOP, N_CLOSE, N_MOVERESIZE,
       N_EXTENTS, N_WORKAREA, ZD_KEYS, ZD_NOTE, NATOMS };
static const char *atom_names[NATOMS] = {
    "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_TAKE_FOCUS", "WM_STATE", "WM_CHANGE_STATE",
    "_MOTIF_WM_HINTS", "UTF8_STRING", "_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK",
    "_NET_WM_NAME", "_NET_ACTIVE_WINDOW", "_NET_CLIENT_LIST", "_NET_WM_STATE",
    "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT",
    "_NET_WM_STATE_HIDDEN", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_DIALOG",
    "_NET_WM_WINDOW_TYPE_SPLASH", "_NET_WM_WINDOW_TYPE_DOCK", "_NET_WM_WINDOW_TYPE_DESKTOP",
    "_NET_CLOSE_WINDOW", "_NET_WM_MOVERESIZE", "_NET_FRAME_EXTENTS", "_NET_WORKAREA",
    "_ZERODESK_KEYS", "_ZERODESK_NOTE" };
static Atom A[NATOMS];

static Display *dpy;
static int scr;
static Window root, check, menuw, barw, toastw, pillw;
static Client *clients;
static int sw, sh;              /* root size */
static int pc, zoomed = 1;      /* zoomed: whole virtual screen on the LCD */
static int vx, vy;              /* top left of the 1:1 view */
static int dirty = 1;           /* the LCD is out of date */
static int full_copy;           /* send every line to the LCD, changed or not */
static int rr_event, xi_opcode;
static volatile sig_atomic_t quit;
static const char *force_mode;

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static int on_error(Display *d, XErrorEvent *e)
{
    /* windows vanish between an event and our reply to it: not a fault */
    if (e->request_code == X_ChangeWindowAttributes && e->error_code == BadAccess &&
        e->resourceid == root) {
        fprintf(stderr, "zerodesk: another window manager is running\n");
        exit(1);
    }
    if (getenv("ZD_DEBUG"))
        fprintf(stderr, "zerodesk: X error %d request %d.%d\n", e->error_code, e->request_code, e->minor_code);
    return 0;
}

static void on_signal(int s) { quit = 1; }

static volatile sig_atomic_t resumed;
static void on_cont(int s) { resumed = 1; }

static void spawn(const char *cmd)
{
    if (fork() == 0) {
        signal(SIGCHLD, SIG_DFL);
        signal(SIGCONT, SIG_DFL);
        close(ConnectionNumber(dpy));
        execl("/bin/sh", "sh", "-c", cmd, NULL);
        _exit(127);
    }
}

/* ---------- drawing ---------- */

static struct { int px; XftFont *f; } fonts[4];

static XftFont *font(int px)
{
    static int turn;
    for (int i = 0; i < 4; i++) if (fonts[i].f && fonts[i].px == px) return fonts[i].f;
    int i = turn++ % 4;
    char name[64];
    snprintf(name, sizeof name, "DejaVu Sans:pixelsize=%d", px);
    if (fonts[i].f) XftFontClose(dpy, fonts[i].f);
    fonts[i].px = px;
    return fonts[i].f = XftFontOpenName(dpy, scr, name);
}

static unsigned long rgb(unsigned c)    /* TrueColor of any depth */
{
    Visual *v = DefaultVisual(dpy, scr);
    unsigned long out = 0, masks[3] = {v->red_mask, v->green_mask, v->blue_mask};
    for (int i = 0; i < 3; i++) {
        int sh = __builtin_ctzl(masks[i]), bits = __builtin_popcountl(masks[i]);
        unsigned long v8 = c >> (16 - 8 * i) & 255;
        out |= (bits >= 8 ? v8 << (bits - 8) : v8 >> (8 - bits)) << sh;
    }
    return out;
}

static void fill(Drawable d, unsigned c, int x, int y, int w, int h)
{
    GC gc = DefaultGC(dpy, scr);
    XSetForeground(dpy, gc, rgb(c));
    XFillRectangle(dpy, d, gc, x, y, w, h);
}

static int text_w(int px, const char *s)
{
    XGlyphInfo g;
    XftTextExtentsUtf8(dpy, font(px), (const FcChar8 *)s, strlen(s), &g);
    return g.xOff;
}

/* text in a box, centred vertically, cut at w */
static void text(Drawable d, unsigned c, int px, int x, int y, int w, int h, const char *s)
{
    XftFont *f = font(px);
    XftDraw *dr = XftDrawCreate(dpy, d, DefaultVisual(dpy, scr), DefaultColormap(dpy, scr));
    XRenderColor rc = {(c >> 16 & 255) * 257, (c >> 8 & 255) * 257, (c & 255) * 257, 0xffff};
    XftColor xc;
    XRectangle clip = {x, y, MAX(w, 1), h};
    if (!f || !dr) return;
    XftColorAllocValue(dpy, DefaultVisual(dpy, scr), DefaultColormap(dpy, scr), &rc, &xc);
    XftDrawSetClipRectangles(dr, 0, 0, &clip, 1);
    XftDrawStringUtf8(dr, &xc, f, x, y + (h + f->ascent - f->descent) / 2, (const FcChar8 *)s, strlen(s));
    XftDrawDestroy(dr);
}

/* The part of the root the user sees, and the size of a UI unit there. */
static void view(int *x, int *y, int *w, int *h, double *u)
{
    *x = *y = 0; *w = sw; *h = sh;
    *u = pc ? 1.4 : sw / (double)LCD_W;
    if (pc || zoomed) return;
    *x = vx; *y = vy; *w = LCD_W; *h = LCD_H; *u = 1;
}

static Window popup(long mask)
{
    XSetWindowAttributes a = {.override_redirect = True, .event_mask = mask, .background_pixel = rgb(0x16181d)};
    return XCreateWindow(dpy, root, 0, 0, 10, 10, 0, CopyFromParent, InputOutput, CopyFromParent,
                         CWOverrideRedirect | CWEventMask | CWBackPixel, &a);
}

static char toast_msg[160];
static long toast_until;

static void draw_note(Window w, const char *msg, unsigned bg, int bottom)
{
    int x, y, vw, vh; double u;
    view(&x, &y, &vw, &vh, &u);
    int px = 11 * u, h = 17 * u, tw = MIN(text_w(px, msg) + 12 * u, vw);
    XMoveResizeWindow(dpy, w, bottom ? x + vw - tw : x + (vw - tw) / 2,
                      bottom ? y + vh - h - (pc ? BAR_H : 0) : y, tw, h);
    XMapRaised(dpy, w);
    fill(w, bg, 0, 0, tw, h);
    text(w, 0xffffff, px, 6 * u, 0, tw - 6 * u, h, msg);
}

static void toast(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(toast_msg, sizeof toast_msg, fmt, ap);
    va_end(ap);
    toast_until = now_ms() + 2200;
    draw_note(toastw, toast_msg, 0x2458a6, 0);
}

/* ---------- window properties ---------- */

static unsigned long prop(Window w, Atom name, Atom type, long max, unsigned char **out)
{
    Atom t; int f; unsigned long n = 0, left;
    *out = NULL;
    if (XGetWindowProperty(dpy, w, name, 0, max, False, type, &t, &f, &n, &left, out) != Success) return 0;
    if (!n && *out) { XFree(*out); *out = NULL; }
    return n;
}

static int has_atom(Window w, Atom name, Atom want)
{
    Atom *v;
    int r = 0;
    unsigned long n = prop(w, name, XA_ATOM, 32, (unsigned char **)&v);
    for (unsigned long i = 0; i < n; i++) if (v[i] == want) r = 1;
    if (v) XFree(v);
    return r;
}

static void read_title(Client *c)
{
    unsigned char *s;
    if (prop(c->win, A[N_NAME], A[UTF8], 64, &s)) {
        snprintf(c->title, sizeof c->title, "%s", (char *)s);
        XFree(s);
        return;
    }
    char *n = NULL;
    snprintf(c->title, sizeof c->title, "%s", XFetchName(dpy, c->win, &n) && n ? n : "?");
    if (n) XFree(n);
}

static void read_hints(Client *c)
{
    XSizeHints h; long sup;
    c->minw = c->minh = 1;
    c->maxw = c->maxh = 1 << 15;
    if (XGetWMNormalHints(dpy, c->win, &h, &sup)) {
        if (h.flags & PMinSize) { c->minw = MAX(h.min_width, 1); c->minh = MAX(h.min_height, 1); }
        if (h.flags & PMaxSize && h.max_width > 0 && h.max_height > 0) { c->maxw = h.max_width; c->maxh = h.max_height; }
        c->placed = !!(h.flags & USPosition);
    }
    XWMHints *wh = XGetWMHints(dpy, c->win);
    c->input = !wh || !(wh->flags & InputHint) || wh->input;
    if (wh) XFree(wh);
    long *m;
    c->nodeco = prop(c->win, A[MOTIF], A[MOTIF], 5, (unsigned char **)&m) >= 3 && (m[0] & 2) && !m[2];
    if (m) XFree(m);
}

static void send_proto(Client *c, Atom p)
{
    XEvent e = {.xclient = {.type = ClientMessage, .window = c->win, .message_type = A[WM_PROTOCOLS], .format = 32}};
    e.xclient.data.l[0] = p;
    e.xclient.data.l[1] = CurrentTime;
    XSendEvent(dpy, c->win, False, NoEventMask, &e);
}

static int speaks(Client *c, Atom p)
{
    Atom *v; int n, r = 0;
    if (!XGetWMProtocols(dpy, c->win, &v, &n)) return 0;
    for (int i = 0; i < n; i++) if (v[i] == p) r = 1;
    XFree(v);
    return r;
}

static void guard_server(void)
{
    /* If we are killed outright, the applications would keep the X server alive.
     * A child outside our process group waits for our end of a pipe to close. */
    int p[2], pid = 0;
    char path[32], d[16];
    if (force_mode || pipe2(p, O_CLOEXEC)) return;
    snprintf(path, sizeof path, "/tmp/.X%d-lock", atoi(strrchr(DisplayString(dpy), ':') + 1));
    FILE *f = fopen(path, "r");
    if (!f || fscanf(f, "%d", &pid) != 1) pid = 0;
    if (f) fclose(f);
    if (pid <= 1 || fork()) { close(p[0]); return; }    /* p[1] stays open for life */
    setsid();
    signal(SIGTERM, SIG_IGN);
    close(p[1]);
    close(ConnectionNumber(dpy));
    if (read(p[0], d, 1) <= 0) kill(pid, SIGTERM);
    _exit(0);
}

static void close_client(Client *c)
{
    if (speaks(c, A[WM_DELETE])) send_proto(c, A[WM_DELETE]);
    else XKillClient(dpy, c->win);
}

static void put_state(Client *c)
{
    long st[2] = {c->hidden ? IconicState : NormalState, None};
    Atom a[4]; int n = 0;
    XChangeProperty(dpy, c->win, A[WM_STATE], A[WM_STATE], 32, PropModeReplace, (unsigned char *)st, 2);
    if (c->full) a[n++] = A[N_FULL];
    if (c->max || (!pc && !c->dialog)) { a[n++] = A[N_MAXH]; a[n++] = A[N_MAXV]; }
    if (c->hidden) a[n++] = A[N_HIDDEN];
    XChangeProperty(dpy, c->win, A[N_STATE], XA_ATOM, 32, PropModeReplace, (unsigned char *)a, n);
}

static void put_list(void)
{
    Window w[128]; int n = 0;
    for (Client *c = clients; c && n < 128; c = c->next) w[n++] = c->win;
    XChangeProperty(dpy, root, A[N_LIST], XA_WINDOW, 32, PropModeReplace, (unsigned char *)w, n);
}

static Client *find(Window w)
{
    for (Client *c = clients; c; c = c->next) if (c->win == w || c->frame == w) return c;
    return NULL;
}

static Client *top(void)
{
    for (Client *c = clients; c; c = c->next) if (!c->hidden) return c;
    return NULL;
}

/* ---------- layout ---------- */

static int title_h(Client *c) { return pc && !c->nodeco && !c->full ? TITLE_H : 0; }
static int edge(Client *c) { return pc && !c->nodeco && !c->full && !c->max ? EDGE : 0; }

static void draw_frame(Client *c)
{
    int th = title_h(c), e = edge(c), w = c->w + 2 * e;
    if (!th) return;
    int on = c == top();
    unsigned bg = on ? 0x2458a6 : 0x4a4f59;
    XSetWindowBackground(dpy, c->frame, rgb(bg));
    XClearWindow(dpy, c->frame);
    text(c->frame, 0xffffff, 13, e + 8, 0, w - 3 * TITLE_H - 16, th, c->title);
    text(c->frame, 0xffffff, 15, w - e - 3 * TITLE_H + 7, 0, TITLE_H, th, "\u2013");
    text(c->frame, 0xffffff, 13, w - e - 2 * TITLE_H + 6, 0, TITLE_H, th, "\u25a1");
    text(c->frame, 0xffffff, 15, w - e - TITLE_H + 6, 0, TITLE_H, th, "\u00d7");
}

static void apply(Client *c)
{
    int area_h = pc ? sh - BAR_H : sh;
    if (c->full || (!pc && !c->dialog)) { c->x = c->y = 0; c->w = sw; c->h = sh; }
    else if (!pc) {
        c->w = MIN(c->fw, sw); c->h = MIN(c->fh, sh);
        c->x = (sw - c->w) / 2; c->y = (sh - c->h) / 2;
    } else if (c->max) {
        c->x = c->y = 0; c->w = sw; c->h = area_h - title_h(c);
    } else {
        int e = edge(c), th = title_h(c);
        c->w = MIN(c->fw, sw - 2 * e); c->h = MIN(c->fh, area_h - th - e);
        c->x = MIN(MAX(c->fx, 60 - c->w), sw - 60);
        c->y = MIN(MAX(c->fy, 0), area_h - TITLE_H);
    }
    int e = edge(c), th = title_h(c);
    long ext[4] = {e, e, th, e};
    XMoveResizeWindow(dpy, c->frame, c->x, c->y, c->w + 2 * e, c->h + th + e);
    XMoveResizeWindow(dpy, c->win, e, th, c->w, c->h);
    XChangeProperty(dpy, c->win, A[N_EXTENTS], XA_CARDINAL, 32, PropModeReplace, (unsigned char *)ext, 4);
    XEvent ev = {.xconfigure = {.type = ConfigureNotify, .event = c->win, .window = c->win,
        .x = c->x + e, .y = c->y + th, .width = c->w, .height = c->h}};
    XSendEvent(dpy, c->win, False, StructureNotifyMask, &ev);
    draw_frame(c);
}

static void draw_bar(void);
static void open_menu(void);
static struct { Client *c; int resize, x, y, fx, fy, fw, fh; } drag;
static struct vnime ime;
static int ime_on;
static int menu_on;
static void close_menu(void);

static void restack(void)
{
    Window w[140]; int n = 0;
    w[n++] = toastw; w[n++] = pillw; w[n++] = menuw;
    Client *t = top();
    if (!t || !t->full) w[n++] = barw;
    for (Client *c = clients; c && n < 138; c = c->next) w[n++] = c->frame;
    if (t && t->full) w[n++] = barw;
    XRaiseWindow(dpy, w[0]);
    XRestackWindows(dpy, w, n);
}

static void grab_keys(void);

static void focus(Client *c)
{
    Client *old = top();
    if (c) {
        /* a dialog stays above the window it belongs to */
        Client **p = &clients;
        while (*p && *p != c) p = &(*p)->next;
        if (*p) *p = c->next;
        c->next = clients;
        clients = c;
        if (c->hidden) { c->hidden = 0; XMapWindow(dpy, c->win); XMapWindow(dpy, c->frame); put_state(c); }
        for (Client *d = clients->next; d; d = d->next)
            if (d->parent == c->win && d->dialog && !d->hidden) { focus(d); return; }
        if (c->input) XSetInputFocus(dpy, c->win, RevertToPointerRoot, CurrentTime);
        if (speaks(c, A[WM_TAKE_FOCUS])) send_proto(c, A[WM_TAKE_FOCUS]);
    } else XSetInputFocus(dpy, root, RevertToPointerRoot, CurrentTime);
    Window aw = c ? c->win : None;
    XChangeProperty(dpy, root, A[N_ACTIVE], XA_WINDOW, 32, PropModeReplace, (unsigned char *)&aw, 1);
    grab_keys();
    restack();
    if (old && old != c) draw_frame(old);
    if (c) draw_frame(c);
    draw_bar();
}

/* Size the X screen: the monitor's own mode, or a multiple of the LCD. */
static void set_outputs(int vw, int vh)
{
    XRRScreenResources *r = XRRGetScreenResources(dpy, root);
    RROutput ext = 0;
    RRMode mode = 0;
    RRCrtc crtc = 0;
    if (!r) return;
    for (int i = 0; i < r->noutput && !ext; i++) {
        XRROutputInfo *o = XRRGetOutputInfo(dpy, r, r->outputs[i]);
        if (!o) continue;
        if (o->connection == RR_Connected && o->nmode && o->ncrtc) {
            ext = r->outputs[i]; mode = o->modes[0]; crtc = o->crtc ? o->crtc : o->crtcs[0];
        }
        XRRFreeOutputInfo(o);
    }
    pc = force_mode ? !strcmp(force_mode, "pc") : ext != 0;
    if (pc) {
        for (int m = 0; m < r->nmode; m++)
            if (r->modes[m].id == mode) { vw = r->modes[m].width; vh = r->modes[m].height; }
    } else {
        double k = MIN(MAX(MAX(vw / (double)LCD_W, vh / (double)LCD_H), 2), MAX_ZOOM);
        vw = LCD_W * k + .5; vh = LCD_H * k + .5;
    }
    if (vw != DisplayWidth(dpy, scr) || vh != DisplayHeight(dpy, scr) || (sw && !pc) || !sw) {
        XGrabServer(dpy);
        for (int i = 0; i < r->ncrtc; i++)
            XRRSetCrtcConfig(dpy, r, r->crtcs[i], CurrentTime, 0, 0, None, RR_Rotate_0, NULL, 0);
        XRRSetScreenSize(dpy, root, vw, vh, vw * 254 / 960, vh * 254 / 960);
        if (pc && XRRSetCrtcConfig(dpy, r, crtc, CurrentTime, 0, 0, mode, RR_Rotate_0, &ext, 1) != RRSetConfigSuccess)
            fprintf(stderr, "zerodesk: output setup failed\n");
        XUngrabServer(dpy);
    }
    XRRFreeScreenResources(r);
    sw = vw; sh = vh;
    vx = MIN(vx, sw - LCD_W); vy = MIN(vy, sh - LCD_H);
    dirty = 1;
}

static void relayout(int force)
{
    static int in_w, in_h;
    int w = 640, h = 340, was = pc;
    /* on the LCD the virtual screen grows until every window fits */
    for (Client *c = clients; c; c = c->next) {
        if (c->hidden) continue;
        w = MAX(w, c->dialog ? c->fw : c->minw);
        h = MAX(h, c->dialog ? c->fh : c->minh);
    }
    if (force || (!pc && (w != in_w || h != in_h))) {
        in_w = w; in_h = h;
        set_outputs(w, h);
    }
    if (pc != was || force) {
        char res[64];
        int n = snprintf(res, sizeof res, "Xft.dpi:\t%d\nXcursor.size:\t%d\n", pc ? 96 : 120, pc ? 24 : 36);
        XChangeProperty(dpy, root, XA_RESOURCE_MANAGER, XA_STRING, 8, PropModeReplace, (unsigned char *)res, n);
    }
    long wa[4] = {0, 0, sw, pc ? sh - BAR_H : sh};
    XChangeProperty(dpy, root, A[N_WORKAREA], XA_CARDINAL, 32, PropModeReplace, (unsigned char *)wa, 4);
    for (Client *c = clients; c; c = c->next) { apply(c); put_state(c); }
    if (pc) { XMoveResizeWindow(dpy, barw, 0, sh - BAR_H, sw, BAR_H); XMapWindow(dpy, barw); }
    else XUnmapWindow(dpy, barw);
    if (menu_on) open_menu();
    draw_bar();
}

/* ---------- clients ---------- */

static void manage(Window w)
{
    XWindowAttributes a;
    static int step;
    if (find(w) || !XGetWindowAttributes(dpy, w, &a) || a.override_redirect) return;
    if (has_atom(w, A[N_TYPE], A[N_DOCK]) || has_atom(w, A[N_TYPE], A[N_DESKTOP])) {
        XMapWindow(dpy, w);
        if (has_atom(w, A[N_TYPE], A[N_DESKTOP])) XLowerWindow(dpy, w);
        return;
    }
    Client *c = calloc(1, sizeof *c);
    c->win = w;
    read_hints(c);
    read_title(c);
    unsigned char *keys;
    if (prop(w, A[ZD_KEYS], XA_STRING, 4, &keys)) {
        c->raw = 1;
        snprintf(c->keys, sizeof c->keys, "%s", (char *)keys);
        XFree(keys);
    }
    XGetTransientForHint(dpy, w, &c->parent);
    int fixed = c->minw == c->maxw && c->minh == c->maxh;
    c->dialog = c->parent || fixed || has_atom(w, A[N_TYPE], A[N_DIALOG]) || has_atom(w, A[N_TYPE], A[N_SPLASH]);
    if (has_atom(w, A[N_TYPE], A[N_SPLASH])) c->nodeco = 1;
    c->full = has_atom(w, A[N_STATE], A[N_FULL]);
    c->max = has_atom(w, A[N_STATE], A[N_MAXH]) && has_atom(w, A[N_STATE], A[N_MAXV]);
    c->fw = a.width; c->fh = a.height;
    if (c->placed) { c->fx = a.x; c->fy = a.y; }
    else if (c->dialog) { c->fx = (sw - a.width) / 2; c->fy = MAX((sh - a.height) / 3, 0); }
    else { c->fx = 40 + step * 30; c->fy = 30 + step * 30; step = (step + 1) % 6; }

    XSetWindowAttributes fa = {.override_redirect = True, .background_pixel = rgb(0x4a4f59),
        .event_mask = SubstructureRedirectMask | SubstructureNotifyMask | ButtonPressMask |
                      ButtonReleaseMask | ButtonMotionMask | ExposureMask};
    c->frame = XCreateWindow(dpy, root, 0, 0, 10, 10, 0, CopyFromParent, InputOutput, CopyFromParent,
                             CWOverrideRedirect | CWEventMask | CWBackPixel, &fa);
    XAddToSaveSet(dpy, w);
    XSelectInput(dpy, w, PropertyChangeMask);
    XSetWindowBorderWidth(dpy, w, 0);
    if (a.map_state != IsUnmapped) c->unmaps++;
    XReparentWindow(dpy, w, c->frame, 0, 0);
    XGrabButton(dpy, AnyButton, AnyModifier, w, False, ButtonPressMask, GrabModeSync, GrabModeAsync, None, None);
    c->next = clients;
    clients = c;
    relayout(0);
    XMapWindow(dpy, w);
    XMapWindow(dpy, c->frame);
    put_list();
    if (menu_on) close_menu();
    focus(c);
}

static void unmanage(Client *c, int gone)
{
    Client **p = &clients;
    while (*p && *p != c) p = &(*p)->next;
    if (*p) *p = c->next;
    if (!gone) {
        long st[2] = {WithdrawnState, None};
        XReparentWindow(dpy, c->win, root, c->x, c->y);
        XRemoveFromSaveSet(dpy, c->win);
        XChangeProperty(dpy, c->win, A[WM_STATE], A[WM_STATE], 32, PropModeReplace, (unsigned char *)st, 2);
    }
    XDestroyWindow(dpy, c->frame);
    if (drag.c == c) { drag.c = NULL; XUngrabPointer(dpy, CurrentTime); }
    free(c);
    put_list();
    relayout(0);
    focus(top());
    if (!clients && !pc) open_menu();
}

static void hide(Client *c)
{
    c->hidden = 1;
    c->unmaps++;
    XUnmapWindow(dpy, c->win);
    XUnmapWindow(dpy, c->frame);
    put_state(c);
    focus(top());
}

static void cycle(void)
{
    Client *last = clients;
    if (!last) { open_menu(); return; }
    while (last->next) last = last->next;
    focus(last);
    toast("%s", last->title);
}

/* ---------- applications menu ---------- */

struct app { char name[64], exec[256]; int term, lcd; };
static struct app *apps;
static int napps, sel, nhit, *hits, first, rows;
static char query[40];

/* key, what it does; a line without the second part is a heading */
static const char *help[][2] = {
    {"BẮT ĐẦU", NULL},
    {"Alt+A", "Mở danh sách app"},
    {"Gõ chữ", "Tìm app theo tên"},
    {"Fn+F / Fn+X", "Chọn lên / xuống"},
    {"Enter", "Mở app đang chọn"},
    {"Alt+E", "Thoát ZeroDesk (2 lần: ép thoát)"},
    {"Alt+Tab", "Về launcher, app tạm dừng"},
    {"Giữ ESC 3s", "Launcher tắt hẳn ZeroDesk"},
    {"Nhãn Cardputer", "App của launcher, chạy trong cửa sổ"},
    {"NFC, SubG, GPS", "Hiện thẳng lên màn nhỏ"},
    {"CỬA SỔ", NULL},
    {"Alt+J", "Sang cửa sổ kế tiếp"},
    {"Alt+W", "Đóng cửa sổ"},
    {"Alt+I / Alt+Y", "Như Alt+A / Alt+J, app nào cũng ăn"},
    {"", "Trong ZeroEditor dùng 2 phím này"},
    {"Alt+X", "Thu vừa màn / 1:1 rõ chữ"},
    {"", "Ở 1:1, hình chạy theo con trỏ"},
    {"Alt+R", "Vẽ lại màn hình khi bị lỗi"},
    {"CHUỘT", NULL},
    {"Alt+M", "Bật / tắt chế độ chuột"},
    {"Fn+F Z X C", "Lên, trái, xuống, phải"},
    {"", "Giữ lâu thì chạy nhanh dần"},
    {"Fn+Enter", "Click trái"},
    {"Giữ Fn+Enter", "Click phải"},
    {"Fn+L / Fn+M", "Cuộn lên / xuống"},
    {"Phím thường", "Vẫn gõ chữ như bình thường"},
    {"KÉO THẢ (đang bật chuột)", NULL},
    {"Fn+Space", "Cầm món dưới con trỏ"},
    {"Fn+F Z X C", "Đưa tới chỗ cần thả"},
    {"Fn+Space", "Bấm lần nữa để thả"},
    {"Esc", "Huỷ kéo"},
    {"GÕ CHỮ", NULL},
    {"Alt+Z", "Bật / tắt tiếng Việt"},
    {"Alt+K", "Đổi Telex / VNI"},
    {"Chạm Ctrl, Alt", "Giữ cho phím kế tiếp"},
    {"Chạm 2 lần", "Khoá, chạm lần nữa để mở"},
    {"Fn+F Z X C", "Mũi tên (khi tắt chuột)"},
    {"Fn+K / Fn+N", "Đầu dòng / cuối dòng"},
    {"Fn+L / Fn+M", "Trang trước / trang sau"},
    {"Fn+Backspace", "Xoá chữ phía sau"},
    {"Fn+1..0, O, P", "F1..F10, F11, F12"},
    {"CLIPBOARD", NULL},
    {"Copy, dán", "Dùng chung giữa app Linux và Cardputer"},
    {"Copy file", "Dán được sang máy RDP / VNC"},
    {"", "Trong ZeroRemote: Alt+C gửi, Alt+G nhận"},
    {"MÁY", NULL},
    {"Fn+A S D", "Tắt tiếng, giảm, tăng âm lượng"},
    {"Fn+U / Fn+I", "Giảm / tăng độ sáng"},
    {"Fn+J", "Chụp màn hình vào Pictures"},
    {"Fn+Q W E", "Phát nhạc, bài trước, bài sau"},
    {"BÀN PHÍM USB, BLUETOOTH", NULL},
    {"Win / Command", "Giữ thay cho phím Fn"},
    {"Win+F Z X C", "Như Fn+F Z X C"},
    {"Win+Enter", "Click trái, giữ là click phải"},
    {"Win+H", "Mở hướng dẫn này"},
    {"MÀN NGOÀI (HDMI)", NULL},
    {"Cắm vào", "Tự chuyển sang cửa sổ như PC"},
    {"Kéo tiêu đề", "Di chuyển cửa sổ"},
    {"Kéo cạnh, góc", "Đổi cỡ"},
    {"Bấm đúp tiêu đề", "Phóng to / thu lại"},
    {"Rút ra", "Về lại LCD, app vẫn mở"},
    {"Fn+H", "Mở lại hướng dẫn này"},
    {"", "App Cardputer: Fn+H là help của app"},
};
#define NHELP (int)(sizeof help / sizeof help[0])
static int help_on;

static int by_name(const void *a, const void *b)
{
    return strcasecmp(((const struct app *)a)->name, ((const struct app *)b)->name);
}

static void scan_dir(const char *dir, int lcd)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d) return;
    while ((e = readdir(d))) {
        char path[512], line[512], *dot = strrchr(e->d_name, '.');
        struct app a = {.lcd = lcd};
        int in = 0, skip = 0;
        if (!dot || strcmp(dot, ".desktop")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (*line == '[') { in = !strcmp(line, "[Desktop Entry]"); continue; }
            if (!in) continue;
            if (!strncmp(line, "Name=", 5)) snprintf(a.name, sizeof a.name, "%.63s", line + 5);
            else if (!strncmp(line, "Exec=", 5)) {
                char *o = a.exec;       /* drop the %f %U ... field codes */
                for (char *s = line + 5; *s && o < a.exec + sizeof a.exec - 1; s++) {
                    if (*s == '%' && s[1]) { if (*++s == '%') *o++ = '%'; }
                    else *o++ = *s;
                }
            } else if (!strcasecmp(line, "Terminal=true")) a.term = 1;
            else if (!strcasecmp(line, "NoDisplay=true") || !strcasecmp(line, "Hidden=true") ||
                     !strncmp(line, "OnlyShowIn=", 11)) skip = 1;
        }
        fclose(f);
        if (skip || !*a.name || !*a.exec || strstr(a.exec, "zerodesk-session")) continue;
        apps = realloc(apps, (napps + 1) * sizeof *apps);
        apps[napps++] = a;
    }
    closedir(d);
}

static void load_apps(void)
{
    char home[256];
    napps = 0;
    snprintf(home, sizeof home, "%s/.local/share/applications", getenv("HOME") ? getenv("HOME") : "");
    scan_dir(home, 0);
    scan_dir("/usr/local/share/applications", 0);
    scan_dir("/usr/share/applications", 0);
    scan_dir("/usr/share/APPLaunch/applications", 1);
    /* apps the launcher knows without a .desktop file */
    static const char *const extra[][2] = {{"App Store", "/usr/share/APPLaunch/bin/M5CardputerZero-AppStore"},
        {"Calculator", "/usr/share/APPLaunch/bin/M5CardputerZero-Calculator"}};
    for (int i = 0; i < 2; i++) {
        struct app a = {.lcd = 1};
        if (access(extra[i][1], X_OK)) continue;
        snprintf(a.name, sizeof a.name, "%s", extra[i][0]);
        snprintf(a.exec, sizeof a.exec, "%s", extra[i][1]);
        apps = realloc(apps, (napps + 1) * sizeof *apps);
        apps[napps++] = a;
    }
    qsort(apps, napps, sizeof *apps, by_name);
    /* the guide: an entry with no command, kept last here and listed first */
    apps = realloc(apps, (napps + 1) * sizeof *apps);
    apps[napps++] = (struct app){.name = "Help - Hướng dẫn sử dụng"};
    hits = realloc(hits, (napps + 1) * sizeof *hits);
}

static void filter(void)
{
    nhit = 0;
    if (!*query) hits[nhit++] = napps - 1;
    for (int i = 0; i < napps - !*query; i++) if (strcasestr(apps[i].name, query)) hits[nhit++] = i;
    sel = first = 0;
}

static void draw_menu(void)
{
    int x, y, vw, vh; double u;
    if (!menu_on) return;
    view(&x, &y, &vw, &vh, &u);
    int w = pc ? 420 : vw, h = pc ? MIN(480, sh - BAR_H) : vh;
    int rh = 17 * u, px = 11 * u, n = help_on ? NHELP : nhit;
    char head[96];
    rows = h / rh - 1;
    if (help_on) first = MIN(MAX(first, 0), MAX(NHELP - rows, 0));
    else if (sel < first) first = sel;
    else if (sel >= first + rows) first = sel - rows + 1;
    Pixmap p = XCreatePixmap(dpy, root, w, h, DefaultDepth(dpy, scr));
    fill(p, 0x16181d, 0, 0, w, h);
    fill(p, 0x2458a6, 0, 0, w, rh);
    if (help_on) snprintf(head, sizeof head, "Hướng dẫn   Fn+F/X cuộn, Esc đóng");
    else snprintf(head, sizeof head, *query ? "Apps: %s_" : "Apps  type to search, Fn+H help%s", query);
    text(p, 0xffffff, px, 6 * u, 0, w - 6 * u, rh, head);
    for (int i = 0; i < rows && first + i < n; i++) {
        int k = first + i;
        if (!help_on && k == sel) fill(p, 0x39424f, 0, (i + 1) * rh, w, rh);
        int y1 = (i + 1) * rh;
        if (!help_on) {
            text(p, 0xe8eaed, px, 6 * u, y1, w - 12 * u, rh, apps[hits[k]].name);
            if (apps[hits[k]].lcd) text(p, 0x7f9cc0, 9 * u, w - 58 * u, y1, 50 * u, rh, "Cardputer");
        }
        else if (!help[k][1]) {
            fill(p, 0x262c36, 0, y1, w, rh);
            text(p, 0xffb870, px, 6 * u, y1, w - 12 * u, rh, help[k][0]);
        } else {
            text(p, 0x8fc1ff, px, 6 * u, y1, 98 * u, rh, help[k][0]);
            text(p, 0xe8eaed, px, 106 * u, y1, w - 110 * u, rh, help[k][1]);
        }
    }
    if (n > rows)
        fill(p, 0x7a8494, w - 3 * u, rh + (h - rh) * first / n, 3 * u, MAX((h - rh) * rows / n, 4));
    XCopyArea(dpy, p, menuw, DefaultGC(dpy, scr), 0, 0, w, h, 0, 0);
    XFreePixmap(dpy, p);
}

static void open_menu(void)
{
    int x, y, w, h; double u;
    if (!menu_on) { load_apps(); *query = 0; filter(); }
    menu_on = 1;
    view(&x, &y, &w, &h, &u);
    if (pc) { h = MIN(480, sh - BAR_H); y = sh - BAR_H - h; w = 420; }
    XMoveResizeWindow(dpy, menuw, x, y, w, h);
    XMapRaised(dpy, menuw);
    if (XGrabKeyboard(dpy, menuw, True, GrabModeAsync, GrabModeAsync, CurrentTime) == AlreadyGrabbed) {
        close_menu();
        toast("Close the app's own menu first (Esc)");
        return;
    }
    draw_menu();
}

static void close_menu(void)
{
    menu_on = help_on = 0;
    XUngrabKeyboard(dpy, CurrentTime);
    XUnmapWindow(dpy, menuw);
}

static pid_t direct_pid;            /* app that draws on the LCD and reads the keyboard by itself */
static void release_all(void);

static void spawn_lcd(const char *name, const char *keys, const char *exec)
{
    char path[200];
    const char *lib = getenv("ZD_LIB");
    snprintf(path, sizeof path, "%s/zdwin", lib ? lib : "/usr/lib/zerodesk");
    if (fork()) return;
    signal(SIGCHLD, SIG_DFL);
    signal(SIGCONT, SIG_DFL);
    close(ConnectionNumber(dpy));
    execl(path, path, name, keys, exec, NULL);
    _exit(127);
}

/* The very first start opens on the guide. */
static int first_run(void)
{
    char path[300];
    const char *c = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (c && *c) snprintf(path, sizeof path, "%s/zerodesk-guide-seen", c);
    else snprintf(path, sizeof path, "%s/.config/zerodesk-guide-seen", h ? h : "");
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static void launch(void)
{
    char cmd[320];
    if (sel >= nhit) return;
    struct app *a = &apps[hits[sel]];
    if (!*a->exec) { help_on = 1; first = 0; draw_menu(); return; }
    snprintf(cmd, sizeof cmd, a->term ? "exec x-terminal-emulator -e %s" : "exec %s", a->exec);
    close_menu();
    if (a->lcd && strstr(a->exec, "sudo ")) {
        /* runs as root, where zdwin cannot reach: lend it the LCD and the keyboard */
        if (direct_pid) { toast("One such app at a time"); return; }
        toast(pc ? "%s is on the small screen" : "Opening %s...", a->name);
        XFlush(dpy);
        direct_pid = fork();
        if (direct_pid == 0) {
            signal(SIGCHLD, SIG_DFL);
            close(ConnectionNumber(dpy));
            if (chdir("/usr/share/APPLaunch") < 0) _exit(1);
            execl("/bin/sh", "sh", "-c", cmd, NULL);
            _exit(127);
        }
        release_all();
        return;
    }
    toast("Opening %s...", a->name);
    if (a->lcd) {
        /* zeroeditor uses nearly every Alt+letter that zerodesk does */
        spawn_lcd(a->name, strstr(a->exec, "zedit") ? "AEJMRWX" : "", a->exec);
        return;
    }
    spawn(cmd);
}

static void menu_key(XKeyEvent *e)
{
    char s[8] = "";
    KeySym k = NoSymbol;
    int n = XLookupString(e, s, sizeof s - 1, &k, NULL), len = strlen(query);
    int step = k == XK_Down || k == XK_Tab ? 1 : k == XK_Up || k == XK_ISO_Left_Tab ? -1 :
               k == XK_Next ? rows : k == XK_Prior ? -rows : 0;
    if (help_on) {
        if (k == XK_space) step = rows;
        if (k == XK_Home) first = 0;
        if (k == XK_End) first = NHELP;
        if (k == XK_Escape || k == XK_Return) { help_on = 0; first = 0; if (clients) { close_menu(); return; } }
        else first += step;
    } else if (k == XK_Escape) {
        if (clients || pc) { close_menu(); return; }
        *query = 0;
        filter();
    } else if (k == XK_Return) { launch(); return; }
    else if (step) { if (nhit) sel = abs(step) > 1 ? MIN(MAX(sel + step, 0), nhit - 1) : (sel + step + nhit) % nhit; }
    else if (k == XK_BackSpace) { if (len) query[len - 1] = 0; filter(); }
    else if (n == 1 && isprint((unsigned char)*s) && !(e->state & (ControlMask | Mod1Mask)) && len < (int)sizeof query - 1) {
        query[len] = *s; query[len + 1] = 0;
        filter();
    } else return;
    draw_menu();
}

static void menu_click(int y, int button)
{
    int a, b, c, d; double u;
    view(&a, &b, &c, &d, &u);
    int i = y / (int)(17 * u) - 1;
    if (button == 4 || button == 5) {
        int by = button == 4 ? -1 : 1;
        if (help_on) first += by; else sel = MAX(MIN(sel + by, nhit - 1), 0);
        draw_menu();
    } else if (!help_on && i >= 0 && first + i < nhit) { sel = first + i; launch(); }
}

/* ---------- taskbar (PC layout) ---------- */

static struct { int x, w; Window win; } tasks[32];
static int ntask;

static int cmp_win(const void *a, const void *b)
{
    Window x = (*(Client *const *)a)->win, y = (*(Client *const *)b)->win;
    return x < y ? -1 : x > y;
}

static void draw_bar(void)
{
    if (!pc) return;
    Client *v[32]; int n = 0;
    char clock[16];
    time_t t = time(NULL);
    for (Client *c = clients; c && n < 32; c = c->next) v[n++] = c;
    qsort(v, n, sizeof *v, cmp_win);        /* buttons keep their place */
    strftime(clock, sizeof clock, "%H:%M", localtime(&t));
    Pixmap p = XCreatePixmap(dpy, root, sw, BAR_H, DefaultDepth(dpy, scr));
    fill(p, 0x16181d, 0, 0, sw, BAR_H);
    fill(p, 0x2458a6, 0, 0, 64, BAR_H);
    text(p, 0xffffff, 14, 14, 0, 50, BAR_H, "Apps");
    int x = 70, w = n ? MIN(200, (sw - 70 - 100) / n) : 0;
    ntask = n;
    for (int i = 0; i < n; i++, x += w) {
        tasks[i].x = x; tasks[i].w = w; tasks[i].win = v[i]->win;
        fill(p, v[i] == top() ? 0x4a5566 : 0x262a32, x, 3, w - 4, BAR_H - 6);
        text(p, v[i]->hidden ? 0x9aa3b0 : 0xffffff, 13, x + 8, 0, w - 16, BAR_H, v[i]->title);
    }
    text(p, ime_on ? 0xffb870 : 0x9aa3b0, 14, sw - 92, 0, 36, BAR_H, !ime_on ? "EN" : ime.method == VN_VNI ? "VNI" : "VN");
    text(p, 0xffffff, 14, sw - 52, 0, 52, BAR_H, clock);
    XCopyArea(dpy, p, barw, DefaultGC(dpy, scr), 0, 0, sw, BAR_H, 0, 0);
    XFreePixmap(dpy, p);
}

static void bar_click(int x)
{
    if (x < 64) { if (menu_on) close_menu(); else open_menu(); return; }
    for (int i = 0; i < ntask; i++) {
        Client *c = find(tasks[i].win);
        if (!c || x < tasks[i].x || x >= tasks[i].x + tasks[i].w) continue;
        if (c == top()) hide(c); else focus(c);
        return;
    }
}

/* ---------- moving and resizing (PC layout) ---------- */


/* resize: bits 1 left, 2 right, 4 top, 8 bottom; 0 moves */
static void start_drag(Client *c, int resize, int x, int y, int grab)
{
    if (!pc || c->full) return;
    if (c->max) {
        if (resize) return;
        c->max = 0; c->fx = x - c->fw / 2; c->fy = 0;
        apply(c); put_state(c);
    }
    if (grab) {
        Window rr, cc; int a, b, d, e; unsigned m;
        if (XGrabPointer(dpy, root, False, ButtonReleaseMask | PointerMotionMask, GrabModeAsync, GrabModeAsync,
                         None, None, CurrentTime) != GrabSuccess) return;
        /* released before the grab: the release event will never come */
        XQueryPointer(dpy, root, &rr, &cc, &a, &b, &d, &e, &m);
        if (!(m & (Button1Mask | Button3Mask))) { XUngrabPointer(dpy, CurrentTime); return; }
    }
    drag.c = c; drag.resize = resize; drag.x = x; drag.y = y;
    drag.fx = c->x; drag.fy = c->y; drag.fw = c->w; drag.fh = c->h;
}

static void drag_to(int x, int y)
{
    Client *c = drag.c;
    int dx = x - drag.x, dy = y - drag.y, r = drag.resize;
    if (!r) { c->fx = drag.fx + dx; c->fy = drag.fy + dy; }
    else {
        int w = drag.fw + (r & 2 ? dx : r & 1 ? -dx : 0), h = drag.fh + (r & 8 ? dy : r & 4 ? -dy : 0);
        c->fw = MIN(MAX(w, MAX(c->minw, 80)), c->maxw);
        c->fh = MIN(MAX(h, MAX(c->minh, 40)), c->maxh);
        c->fx = r & 1 ? drag.fx + drag.fw - c->fw : drag.fx;
        c->fy = r & 4 ? drag.fy + drag.fh - c->fh : drag.fy;
    }
    apply(c);
}

static void toggle_max(Client *c)
{
    c->max = !c->max;
    apply(c);
    put_state(c);
}

static void frame_press(Client *c, XButtonEvent *e)
{
    static Time last;
    int fe = edge(c), w = c->w + 2 * fe, h = c->h + title_h(c) + fe;
    focus(c);
    if (e->button != 1 || !title_h(c)) return;
    if (e->y < title_h(c) && e->x >= w - fe - 3 * TITLE_H && e->x < w - fe && e->y >= fe) {
        int b = (w - fe - e->x - 1) / TITLE_H;
        if (b == 0) close_client(c);
        else if (b == 1) toggle_max(c);
        else hide(c);
        return;
    }
    int r = 0, k = 14;      /* corners are easier to hit than edges */
    if (fe && (e->x < fe || e->x >= w - fe || e->y < fe || e->y >= h - fe))
        r = (e->x < k ? 1 : e->x >= w - k ? 2 : 0) | (e->y < k ? 4 : e->y >= h - k ? 8 : 0);
    if (!r && e->time - last < 350) { last = 0; toggle_max(c); return; }
    last = e->time;
    start_drag(c, r, e->x_root, e->y_root, 0);
}

/* ---------- keyboard devices, mouse mode, Vietnamese text ---------- */

struct kbd { int fd, vn, ext; struct vnk_dec dec; };
#define MAXKBD 12
static struct kbd kbds[MAXKBD];
static int nkbd, ino = -1;
static int mouse_on;
static double mx, my;
static long move_since;
static const char *fake_events;     /* tests: input_event stream from a pipe instead of the keyboard */
static int fn_down;                 /* Fn held, latched or locked: the driver reports it as KEY_DVD */
static int go_x, go_y, wheel;       /* mouse mode: what the held keys ask for */
static long click_due, wheel_due, pill_until;
static int dragging;                /* left button held: 1 Space still down, 2 moved meanwhile, 3 carried */
static uint8_t down[256];           /* X keycodes we hold pressed */
static int sticky[3], tapped = -1;  /* shift, ctrl, alt: 0 off, 1 next key, 2 locked */
static long sticky_since;

/* Vietnamese typing on external keyboards. vnimed only has the built-in one, so
 * the same engine runs here; vnimed keeps the one on/off state for both. */
static uint8_t ext_out[256];        /* X keycode each external key was sent as */
static uint8_t ext_via[256];        /* what an external key pressed with Win became */
static int ext_fn;                  /* Win or Command held there, which stands in for Fn: 1 left, 2 right */

static void ime_state(int on, int method)
{
    ime_on = on;
    if (method) ime.method = method;
    vn_reset(&ime);
    draw_bar();
}

static void ime_load(void)
{
    char t[16] = "";
    FILE *f = fake_events ? NULL : fopen(VNK_STATE_FILE, "r");
    if (!ime.method) vn_init(&ime, VN_TELEX);
    if (!f) return;
    if (fgets(t, sizeof t, f)) ime_state(strncmp(t, "off", 3) != 0, !strncmp(t, "vni", 3) ? VN_VNI : !strncmp(t, "telex", 5) ? VN_TELEX : 0);
    fclose(f);
}

static void open_kbds(void)
{
    ime_load();
    if (fake_events) {
        const char *ext = getenv("ZD_EXT_EVENTS");
        if (nkbd) return;
        kbds[nkbd++] = (struct kbd){.fd = open(fake_events, O_RDWR | O_NONBLOCK | O_CLOEXEC), .vn = 1};
        if (ext) kbds[nkbd++] = (struct kbd){.fd = open(ext, O_RDWR | O_NONBLOCK | O_CLOEXEC), .ext = 1};
        return;
    }
    for (int i = 0; i < nkbd; i++) close(kbds[i].fd);
    nkbd = 0;
    for (int i = 0; i < 32 && nkbd < MAXKBD; i++) {
        char p[40], name[64] = "";
        uint8_t k[KEY_MAX / 8 + 1] = {0};
        snprintf(p, sizeof p, "/dev/input/event%d", i);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof k), k);
#define HAS(c) (k[(c) / 8] >> ((c) % 8) & 1)
        int ours = strstr(name, "tca8418") != NULL;
        /* the config makes X ignore exactly these: keyboards that are not a mouse as well */
        if (!ours && ((!HAS(KEY_Q) && !HAS(KEY_VOLUMEUP)) || HAS(BTN_LEFT))) { close(fd); continue; }
        kbds[nkbd++] = (struct kbd){.fd = fd, .vn = strstr(name, VNK_DEV_NAME) != NULL, .ext = !ours};
    }
}

static void click(int button, int press)
{
    XTestFakeButtonEvent(dpy, button, press, CurrentTime);
    XFlush(dpy);
}

static void key(int code, int press)
{
    if (code > 255 || down[code] == press) return;
    down[code] = press;
    XTestFakeKeyEvent(dpy, code, press, CurrentTime);
}

static void release_all(void)
{
    for (int i = 0; i < 256; i++) key(i, 0);
    memset(ext_out, 0, sizeof ext_out);
    memset(ext_via, 0, sizeof ext_via);
    memset(sticky, 0, sizeof sticky);
    tapped = -1;
    fn_down = ext_fn = go_x = go_y = wheel = 0;
    click_due = 0;
    if (dragging) { dragging = 0; click(1, 0); }
    XFlush(dpy);
}

static void pill(void)
{
    draw_note(pillw, dragging ? "DRAG  Fn+Space: drop" : pill_until ? "MOUSE Fn+FZXC, Fn+Enter click (hold: right)" : "MOUSE", 0xb3541e, 1);
}

static void mouse_set(int on)
{
    if (on && !mouse_on) {
        Window r, c; int rx, ry, wx, wy; unsigned m;
        XQueryPointer(dpy, root, &r, &c, &rx, &ry, &wx, &wy, &m);
        mx = rx; my = ry;
        pill_until = now_ms() + 4000;
    }
    if (!on && dragging) { dragging = 0; click(1, 0); }
    if (on != mouse_on) { go_x = go_y = wheel = 0; click_due = move_since = 0; }
    mouse_on = on;
    if (on) pill(); else XUnmapWindow(dpy, pillw);
}

static void drop(void)
{
    dragging = 0;
    click(1, 0);
    pill();
}

/* Mouse mode lives on the Fn layer only, so plain keys still type.
 * Returns 1 when the key was for the mouse. */
static int mouse_key(int code, int press)
{
    if (!mouse_on) return 0;
    switch (code) {
    case KEY_LEFT: go_x = press ? -1 : go_x < 0 ? 0 : go_x; return 1;
    case KEY_RIGHT: go_x = press ? 1 : go_x > 0 ? 0 : go_x; return 1;
    case KEY_UP: go_y = press ? -1 : go_y < 0 ? 0 : go_y; return 1;
    case KEY_DOWN: go_y = press ? 1 : go_y > 0 ? 0 : go_y; return 1;
    case KEY_PAGEUP: case KEY_PAGEDOWN:
        wheel = press ? (code == KEY_PAGEUP ? 4 : 5) : 0;
        wheel_due = 0;
        return 1;
    case KEY_ENTER:             /* short: left click, long: right click */
        if (press && (fn_down || ext_fn) && dragging) { drop(); return 1; }
        if (press && (fn_down || ext_fn)) { click_due = now_ms() + 450; return 1; }
        if (!press && click_due) { click_due = 0; click(1, 1); click(1, 0); return 1; }
        return 0;
    case KEY_SPACE:
        /* a tap picks up and the next one drops; held while moving, letting go drops */
        if (press && (fn_down || ext_fn)) {
            if (dragging) drop(); else { dragging = 1; click(1, 1); pill(); }
            return 1;
        }
        if (!press && dragging == 1) { dragging = 3; return 1; }
        if (!press && dragging == 2) { drop(); return 1; }
        return 0;
    case KEY_ESC:               /* the application cancels the drag, then the button goes up */
        if (!press || !dragging) return 0;
        key(KEY_ESC + 8, 1);
        key(KEY_ESC + 8, 0);
        drop();
        return 1;
    }
    return 0;
}

static void action(KeySym k);

/* Moves, scrolls and long clicks in mouse mode. Returns ms until the next step, -1 when idle. */
static int mouse_tick(void)
{
    static long last;
    long t = now_ms();
    if (!mouse_on) return -1;
    int wait = -1;
    if (pill_until) {
        if (t >= pill_until) { pill_until = 0; pill(); }
        else wait = pill_until - t;
    }
    if (click_due) {
        if (t >= click_due) { click_due = 0; click(3, 1); click(3, 0); }
        else wait = MIN((unsigned)wait, click_due - t);
    }
    if (wheel) {
        if (t >= wheel_due) { click(wheel, 1); click(wheel, 0); wheel_due = t + 90; }
        wait = 30;
    }
    if (!go_x && !go_y) { move_since = 0; return wait; }
    if (!move_since) { move_since = t; last = t - 12; }
    if (dragging == 1) dragging = 2;
    double u = pc ? 1.4 : zoomed ? sw / (double)LCD_W : 1;
    double speed = 40 + MIN(t - move_since, 900) * .28;       /* LCD pixels per second */
    double d = speed * u * MIN(t - last, 50) / 1000 * (pc ? 3 : 1);
    last = t;
    mx = MIN(MAX(mx + go_x * d, 0), sw - 1);
    my = MIN(MAX(my + go_y * d, 0), sh - 1);
    XTestFakeMotionEvent(dpy, scr, mx, my, CurrentTime);
    dirty = 1;
    XFlush(dpy);
    return 12;
}

static int caps_on(void)
{
    Window r, c; int a, b, d, e; unsigned m;
    XQueryPointer(dpy, root, &r, &c, &a, &b, &d, &e, &m);
    return !!(m & LockMask);
}

static const char row_q[] = "qwertyuiop", row_a[] = "asdfghjkl", row_z[] = "zxcvbnm";

static void type_char(unsigned cp)
{
    if (cp < 128) {             /* a letter or digit, whatever Shift is doing now */
        int up = isupper(cp) != 0, c = tolower(cp), code = 0;
        const char *q;
        if (!isalnum(cp)) return;
        if (isdigit(c)) code = c == '0' ? KEY_0 : KEY_1 + c - '1';
        else if ((q = strchr(row_q, c))) code = KEY_Q + (q - row_q);
        else if ((q = strchr(row_a, c))) code = KEY_A + (q - row_a);
        else if ((q = strchr(row_z, c))) code = KEY_Z + (q - row_z);
        int l = down[KEY_LEFTSHIFT + 8], r = down[KEY_RIGHTSHIFT + 8];
        int flip = (l || r) != (isdigit(c) ? 0 : up ^ caps_on());
        if (flip && (l || r)) { key(KEY_LEFTSHIFT + 8, 0); key(KEY_RIGHTSHIFT + 8, 0); }
        else if (flip) key(KEY_LEFTSHIFT + 8, 1);
        key(code + 8, 0);
        key(code + 8, 1);
        key(code + 8, 0);
        if (flip) { key(KEY_LEFTSHIFT + 8, l); key(KEY_RIGHTSHIFT + 8, r); }
        return;
    }
    for (unsigned i = 0; i < sizeof vnmap / sizeof vnmap[0]; i++)
        if (vnmap[i][0] == cp) { key(vnmap[i][1], 1); key(vnmap[i][1], 0); }
}

static void brightness(int dir)
{
    int max = 0, cur = 0;
    FILE *f = fopen("/sys/class/backlight/backlight/max_brightness", "r");
    if (f) { if (fscanf(f, "%d", &max) != 1) max = 0; fclose(f); }
    f = max > 0 ? fopen("/sys/class/backlight/backlight/brightness", "r") : NULL;
    if (!f) return;
    if (fscanf(f, "%d", &cur) != 1) cur = max;
    fclose(f);
    int pct = MIN(MAX((cur * 100 + max / 2) / max / 10 * 10 + dir * 10, 10), 100);
    if (!(f = fopen("/sys/class/backlight/backlight/brightness", "w"))) return;
    fprintf(f, "%d\n", max * pct / 100);
    fclose(f);
    toast("Brightness %d%%", pct);
}

/* dir 0 toggles mute. A sleeping sound card takes a second to report a new
 * level, so while keys keep coming the level is tracked here, not read back. */
static void volume(int dir)
{
    static int pct, muted;
    static long last;
    char sh[120], out[64] = "";
    double v = 0;
    if (!last || now_ms() - last > 5000) {
        FILE *f = popen("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", "r");
        if (!f) return;
        if (!fgets(out, sizeof out, f)) *out = 0;
        pclose(f);
        if (sscanf(out, "Volume: %lf", &v) != 1) { toast("No sound device"); return; }
        pct = v * 100 + .5;
        muted = strstr(out, "MUTED") != NULL;
    }
    if (dir) {
        pct = MIN(MAX((pct + 5) / 10 * 10 + dir * 10, 0), 100);
        muted = 0;
    } else muted = !muted;
    snprintf(sh, sizeof sh, "wpctl set-volume @DEFAULT_AUDIO_SINK@ %d%%; wpctl set-mute @DEFAULT_AUDIO_SINK@ %d", pct, muted);
    FILE *f = popen(sh, "r");       /* waits, so that quick presses stay in order */
    if (f) pclose(f);
    last = now_ms();
    if (muted) toast("Muted"); else toast("Volume %d%%", pct);
}

static void screenshot(void)
{
    char out[96] = "";
    FILE *f = popen("d=\"$HOME/Pictures\"; mkdir -p \"$d\"; n=zerodesk-$(date +%Y%m%d-%H%M%S).png; "
                    "scrot -p \"$d/$n\" && echo \"$n\"", "r");
    if (!f) return;
    if (!fgets(out, sizeof out, f)) *out = 0;
    pclose(f);
    out[strcspn(out, "\n")] = 0;
    toast(*out ? "Pictures/%s" : "Screenshot failed%s", out);
}

static int system_key(int code)
{
    switch (code) {
    case KEY_HELP: action(XK_g); return 1;
    case KEY_SYSRQ: screenshot(); return 1;
    case KEY_BRIGHTNESSUP: brightness(1); return 1;
    case KEY_BRIGHTNESSDOWN: brightness(-1); return 1;
    case KEY_VOLUMEUP: volume(1); return 1;
    case KEY_VOLUMEDOWN: volume(-1); return 1;
    case KEY_MUTE: volume(0); return 1;
    }
    return 0;
}

static int rep_key;             /* volume or brightness key held down */
static long rep_due;

static int alt_shortcut(int code)
{
    static const struct { int key; KeySym sym; } sc[] = {{KEY_A, XK_a}, {KEY_J, XK_j}, {KEY_W, XK_w},
        {KEY_X, XK_x}, {KEY_M, XK_m}, {KEY_G, XK_g}, {KEY_E, XK_e}, {KEY_R, XK_r}};
    Client *t = menu_on ? NULL : top();
    /* these two no app uses, so they work in every window */
    if (code == KEY_I) { action(XK_a); return 1; }
    if (code == KEY_Y) { action(XK_j); return 1; }
    for (unsigned i = 0; i < sizeof sc / sizeof sc[0]; i++)
        if (sc[i].key == code && !(t && strchr(t->keys, toupper(sc[i].sym)))) { action(sc[i].sym); return 1; }
    return 0;
}

/* One key event of the built-in keyboard, on its way to X. A modifier tapped
 * alone holds for the next key, tapped twice it locks. */
static void feed(int code, int press)
{
    static const int mods[3][2] = {{KEY_LEFTSHIFT, KEY_RIGHTSHIFT}, {KEY_LEFTCTRL, KEY_RIGHTCTRL}, {KEY_LEFTALT, KEY_RIGHTALT}};
    static const char *names[] = {"Shift", "Ctrl", "Alt"};
    int m = -1;
    if (code == KEY_DVD) { fn_down = press; return; }
    if (code == KEY_CD) return;             /* Sym; what it makes of a key comes on its own code */
    if (mouse_key(code, press)) { tapped = -1; return; }
    for (int i = 0; i < 3; i++) if (code == mods[i][0] || code == mods[i][1]) m = i;
    if (m >= 0) {
        if (press) { tapped = m; key(code + 8, 1); return; }
        if (tapped == m) {
            sticky[m] = (sticky[m] + 1) % 3;
            sticky_since = now_ms();
            if (sticky[m]) toast(sticky[m] == 1 ? "%s" : "%s lock", names[m]);
        }
        tapped = -1;
        if (!sticky[m]) { key(mods[m][0] + 8, 0); key(mods[m][1] + 8, 0); }
        return;
    }
    tapped = -1;
    /* the launcher owns Alt+Tab on this keyboard: it suspends us */
    if (code == KEY_TAB && press && (down[KEY_LEFTALT + 8] || down[KEY_RIGHTALT + 8])) return;
    /* handled here rather than by an X key grab, which an open application menu would block */
    if (press && (down[KEY_LEFTALT + 8] || down[KEY_RIGHTALT + 8]) && !down[KEY_LEFTCTRL + 8] && !down[KEY_LEFTSHIFT + 8])
        if (alt_shortcut(code)) return;
    key(code + 8, press);
    if (press) return;
    for (int i = 0; i < 3; i++)
        if (sticky[i] == 1) { sticky[i] = 0; key(mods[i][0] + 8, 0); key(mods[i][1] + 8, 0); }
}

static void ime_switch(int method)  /* 0: on/off, 1: Telex <-> VNI */
{
    int fd = fake_events ? -1 : open(VNK_CTL_FILE, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    int sent = fd >= 0 && write(fd, method ? "k" : "z", 1) == 1;
    if (fd >= 0) close(fd);
    if (sent) return;           /* vnimed announces the new state to us */
    if (method) ime_state(1, ime.method == VN_VNI ? VN_TELEX : VN_VNI);
    else ime_state(!ime_on, 0);
    toast(!ime_on ? "EN" : ime.method == VN_VNI ? "VN VNI" : "VN Telex");
}

/* The engine takes letters, VNI digits and Backspace; returns 1 when it typed the key itself. */
static int compose(int code, int shift)
{
    char out[4 * VN_MAX + 4];
    unsigned ch = 0;
    int bs;
    if (code >= KEY_Q && code <= KEY_P) ch = row_q[code - KEY_Q];
    else if (code >= KEY_A && code <= KEY_L) ch = row_a[code - KEY_A];
    else if (code >= KEY_Z && code <= KEY_M) ch = row_z[code - KEY_Z];
    else if (code >= KEY_1 && code <= KEY_0 && !shift) ch = "1234567890"[code - KEY_1];
    else if (code == KEY_BACKSPACE) ch = 127;
    if (!ch) { vn_reset(&ime); return 0; }
    if (isalpha(ch) && shift ^ caps_on()) ch = toupper(ch);
    if (!vn_key(&ime, ch, &bs, out, sizeof out)) return 0;
    if (!bs && out[0] == (char)ch && !out[1]) return 0;     /* the key itself */
    while (bs-- > 0) { key(KEY_BACKSPACE + 8, 0); key(KEY_BACKSPACE + 8, 1); key(KEY_BACKSPACE + 8, 0); }
    for (const unsigned char *p = (const unsigned char *)out; *p; ) {
        unsigned cp = *p;
        int n = cp >= 0xE0 ? 3 : cp >= 0xC0 ? 2 : 1;
        if (n > 1) cp &= 0x3F >> (n - 1);
        for (int i = 1; i < n && p[i]; i++) cp = cp << 6 | (p[i] & 0x3F);
        type_char(cp);
        p += n;
    }
    return 1;
}

/* The keymap is the built-in keyboard's, where every symbol has a code of its
 * own: a US key and its Shift state become that code. */
static int us_code(int code, int shift)
{
    static const uint8_t t[][3] = {
        {KEY_MINUS, 71, 70}, {KEY_EQUAL, 73, 72}, {KEY_LEFTBRACE, 74, 76}, {KEY_RIGHTBRACE, 75, 77},
        {KEY_SEMICOLON, 79, 80}, {KEY_APOSTROPHE, 81, 82}, {KEY_GRAVE, 69, 55}, {KEY_BACKSLASH, 86, 89},
        {KEY_102ND, 86, 89}, {KEY_COMMA, 90, 83}, {KEY_DOT, 91, 85}, {KEY_SLASH, 92, 93},
        {KEY_KPASTERISK, 52, 52}, {KEY_KPMINUS, 71, 71}, {KEY_KPPLUS, 72, 72}, {KEY_KPDOT, 91, 91},
        {KEY_KPSLASH, 92, 92}, {KEY_KPENTER, KEY_ENTER, KEY_ENTER}, {KEY_KP7, KEY_7, KEY_7}, {KEY_KP8, KEY_8, KEY_8},
        {KEY_KP9, KEY_9, KEY_9}, {KEY_KP4, KEY_4, KEY_4}, {KEY_KP5, KEY_5, KEY_5}, {KEY_KP6, KEY_6, KEY_6},
        {KEY_KP1, KEY_1, KEY_1}, {KEY_KP2, KEY_2, KEY_2}, {KEY_KP3, KEY_3, KEY_3}, {KEY_KP0, KEY_0, KEY_0} };
    static const uint8_t same[] = {KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_ENTER, KEY_LEFTCTRL, KEY_RIGHTCTRL,
        KEY_LEFTSHIFT, KEY_RIGHTSHIFT, KEY_LEFTALT, KEY_RIGHTALT, KEY_SPACE, KEY_CAPSLOCK, KEY_F11, KEY_F12,
        KEY_HOME, KEY_UP, KEY_PAGEUP, KEY_LEFT, KEY_RIGHT, KEY_END, KEY_DOWN, KEY_PAGEDOWN, KEY_INSERT, KEY_DELETE,
        KEY_HELP, KEY_NEXTSONG, KEY_PLAYPAUSE, KEY_PREVIOUSSONG};
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (t[i][0] == code) return t[i][1 + shift];
    if ((code >= KEY_1 && code <= KEY_0) || (code >= KEY_Q && code <= KEY_P) || (code >= KEY_A && code <= KEY_L) ||
        (code >= KEY_Z && code <= KEY_M) || (code >= KEY_F1 && code <= KEY_F10)) return code;
    for (unsigned i = 0; i < sizeof same; i++) if (same[i] == code) return code;
    return 0;                   /* anything else would come out as a Vietnamese letter */
}

/* The Fn layer of the built-in keyboard, as its device tree has it. */
static int fn_code(int code)
{
    static const uint8_t t[][2] = {
        {KEY_F, KEY_UP}, {KEY_Z, KEY_LEFT}, {KEY_X, KEY_DOWN}, {KEY_C, KEY_RIGHT}, {KEY_H, KEY_HELP}, {KEY_J, KEY_SYSRQ},
        {KEY_K, KEY_HOME}, {KEY_N, KEY_END}, {KEY_L, KEY_PAGEUP}, {KEY_M, KEY_PAGEDOWN}, {KEY_B, KEY_INSERT},
        {KEY_A, KEY_MUTE}, {KEY_S, KEY_VOLUMEDOWN}, {KEY_D, KEY_VOLUMEUP}, {KEY_U, KEY_BRIGHTNESSDOWN},
        {KEY_I, KEY_BRIGHTNESSUP}, {KEY_Q, KEY_PLAYPAUSE}, {KEY_W, KEY_PREVIOUSSONG}, {KEY_E, KEY_NEXTSONG},
        {KEY_O, KEY_F11}, {KEY_P, KEY_F12}, {KEY_BACKSPACE, KEY_DELETE} };
    if (code >= KEY_1 && code <= KEY_0) return KEY_F1 + code - KEY_1;
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (t[i][0] == code) return t[i][1];
    return code;
}

/* Win and Command act as Fn on external keyboards. Returns the code to go on with, 0 when used up. */
static int ext_layer(int code, int press)
{
    int via;
    if (code > 255) return 0;
    if (code == KEY_LEFTMETA || code == KEY_RIGHTMETA) {
        int bit = code == KEY_LEFTMETA ? 1 : 2;
        ext_fn = press ? ext_fn | bit : ext_fn & ~bit;
        return 0;
    }
    if (press) ext_via[code] = ext_fn ? fn_code(code) : 0;
    via = ext_via[code];
    if (!press) ext_via[code] = 0;      /* released as what it was pressed as, Win still down or not */
    /* arrows and Enter without Win stay ordinary keys in mouse mode; Esc cancels a drag */
    if ((via || code == KEY_ESC) && mouse_key(via ? via : code, press)) return 0;
    return via ? via : code;
}

/* One key event of a USB or Bluetooth keyboard: plain US, no sticky modifiers. */
static void feed_ext(int code, int press)
{
    if (code > 255) return;
    if (!press) {
        if (ext_out[code]) key(ext_out[code], 0);
        ext_out[code] = 0;
        return;
    }
    int shift = down[KEY_LEFTSHIFT + 8] || down[KEY_RIGHTSHIFT + 8];
    int ctrl = down[KEY_LEFTCTRL + 8] || down[KEY_RIGHTCTRL + 8];
    int alt = down[KEY_LEFTALT + 8] || down[KEY_RIGHTALT + 8];
    int mod = code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT || code == KEY_CAPSLOCK;
    int x = us_code(code, shift);
    if (alt && !ctrl && !shift) {
        if (code == KEY_Z || code == KEY_K) { ime_switch(code == KEY_K); return; }
        if (alt_shortcut(code)) return;
    }
    if (!x) return;
    if (!mod) {
        if (!ime_on || ctrl || alt) vn_reset(&ime);
        else if (compose(code, shift)) return;
    }
    if (down[x + 8]) key(x + 8, 0);     /* another key already types this symbol */
    ext_out[code] = x + 8;
    key(x + 8, 1);
}

static void read_kbd(struct kbd *k)
{
    struct input_event ev[32];
    ssize_t r;
    while ((r = read(k->fd, ev, sizeof ev)) > 0)
        for (unsigned i = 0; i < r / sizeof ev[0]; i++) {
            unsigned cp;
            if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) release_all();
            if (ev[i].type != EV_KEY || ev[i].value == 2) continue;
            if (k->ext && !(ev[i].code = ext_layer(ev[i].code, ev[i].value))) continue;
            if (direct_pid && (!k->ext || !pc)) continue;       /* an app has the LCD and the keys */
            Client *t = menu_on ? NULL : top();
            if (ev[i].value && !(ev[i].code == KEY_HELP && t && t->raw) && system_key(ev[i].code)) {
                int again = ev[i].code != KEY_MUTE && ev[i].code != KEY_HELP && ev[i].code != KEY_SYSRQ;
                rep_key = again ? ev[i].code : 0;
                rep_due = now_ms() + 450;
                continue;
            }
            if (!ev[i].value && ev[i].code == rep_key) { rep_key = 0; continue; }
            if (vnk_code(ev[i].code)) {
                int what = ev[i].value ? vnk_feed(&k->dec, ev[i].code, &cp) : 0;
                if (what == 1) type_char(cp);
                else if (what == 2) {
                    ime_state(cp != VNK_OFF, cp == VNK_VNI ? VN_VNI : cp == VNK_TELEX ? VN_TELEX : 0);
                    toast(cp == VNK_OFF ? "EN" : cp == VNK_TELEX ? "VN Telex" : "VN VNI");
                }
            } else if (k->ext) feed_ext(ev[i].code, ev[i].value);
            else feed(ev[i].code, ev[i].value);
        }
    XFlush(dpy);
    if (r < 0 && errno == ENODEV) { close(k->fd); *k = kbds[--nkbd]; release_all(); }
}

/* XTest gets the keymap of the built-in keyboard, with the Vietnamese letters;
 * USB and Bluetooth keyboards keep the server's. */
static void setup_xkb(void)
{
    int n;
    XIDeviceInfo *d = XIQueryDevice(dpy, XIAllDevices, &n);
    for (int i = 0; d && i < n; i++) {
        char cmd[256];
        if (d[i].use != XISlaveKeyboard || !strstr(d[i].name, "XTEST")) continue;
        snprintf(cmd, sizeof cmd, "xkbcomp -w0 -i %d %s %s", d[i].deviceid,
                 getenv("ZD_KEYMAP") ? getenv("ZD_KEYMAP") : KEYMAP, DisplayString(dpy));
        signal(SIGCHLD, SIG_DFL);
        if (system(cmd)) fprintf(stderr, "zerodesk: keymap failed: %s\n", cmd);
        signal(SIGCHLD, SIG_IGN);
    }
    if (d) XIFreeDeviceInfo(d);
}

/* ---------- LCD ---------- */

static uint16_t *fb;
static int fb_stride = LCD_W;       /* in pixels */
static XShmSegmentInfo shm;
static Damage damage;
static int damage_event, fixes_event;
static XFixesCursorImage *cursor;
static int lcd_blank;               /* wiped because the monitor is in use */

static void lcd_init(void)
{
    struct { const char *path; } try[] = {{getenv("ZD_FB")}, {"/dev/fb_lcd"}, {"/dev/fb0"}};
    int fd = -1, err;
    for (int i = 0; i < 3 && fd < 0; i++) if (try[i].path) fd = open(try[i].path, O_RDWR | O_CLOEXEC);
    if (force_mode && !getenv("ZD_FB")) { close(fd); return; }  /* tests stay off the LCD */
    if (fd < 0) return;
    fb = mmap(NULL, LCD_W * LCD_H * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (fb == MAP_FAILED) { fb = NULL; return; }
    shm.shmid = shmget(IPC_PRIVATE, (size_t)(LCD_W * MAX_ZOOM * LCD_H * MAX_ZOOM * 2), IPC_CREAT | 0600);
    shm.shmaddr = shmat(shm.shmid, NULL, 0);
    XShmAttach(dpy, &shm);
    XSync(dpy, False);
    shmctl(shm.shmid, IPC_RMID, NULL);
    if (!XDamageQueryExtension(dpy, &damage_event, &err) || !XFixesQueryExtension(dpy, &fixes_event, &err)) {
        fprintf(stderr, "zerodesk: the X server lacks Damage or XFixes\n");
        exit(1);
    }
    damage = XDamageCreate(dpy, root, XDamageReportNonEmpty);
    XFixesSelectCursorInput(dpy, root, XFixesDisplayCursorNotifyMask);
}

static void draw_cursor(uint16_t *px, int stride, int w, int h, int x, int y)
{
    if (!cursor && !(cursor = XFixesGetCursorImage(dpy))) return;
    for (int j = 0; j < cursor->height; j++)
        for (int i = 0; i < cursor->width; i++) {
            int X = x + i - cursor->xhot, Y = y + j - cursor->yhot;
            unsigned c = cursor->pixels[j * cursor->width + i], a = 255 - (c >> 24);
            if (X < 0 || Y < 0 || X >= w || Y >= h || a == 255) continue;
            uint16_t *d = &px[Y * stride + X];
            unsigned r = (c >> 16 & 255) + (*d >> 11) * 255 / 31 * a / 255;
            unsigned g = (c >> 8 & 255) + (*d >> 5 & 63) * 255 / 63 * a / 255;
            unsigned b = (c & 255) + (*d & 31) * 255 / 31 * a / 255;
            *d = MIN(r, 255) >> 3 << 11 | MIN(g, 255) >> 2 << 5 | MIN(b, 255) >> 3;
        }
}

/* Copy the X screen to the LCD if it changed. Returns ms until the next look, -1 when idle. */
static int lcd_tick(void)
{
    static long last;
    uint16_t line[LCD_W];
    long t = now_ms();
    if (!fb || !dirty) return -1;
    if (pc) {
        if (!lcd_blank) memset(fb, 0, LCD_W * LCD_H * 2);
        lcd_blank = 1;
        dirty = 0;
        return -1;
    }
    lcd_blank = 0;
    if (t - last < 33) return 33 - (t - last);
    Window rr, cc; int px, py, a, b; unsigned m;
    XDamageSubtract(dpy, damage, None, None);
    XQueryPointer(dpy, root, &rr, &cc, &px, &py, &a, &b, &m);
    if (!zoomed && !menu_on) {      /* keep the pointer in view */
        int ox = vx, oy = vy, k = 24;
        vx = MAX(MIN(MIN(vx, px - k), sw - LCD_W), 0); vx = MIN(MAX(vx, px + k - LCD_W), sw - LCD_W);
        vy = MAX(MIN(MIN(vy, py - k), sh - LCD_H), 0); vy = MIN(MAX(vy, py + k - LCD_H), sh - LCD_H);
        if ((vx != ox || vy != oy) && mouse_on) pill();
    }
    int x0 = zoomed ? 0 : vx, y0 = zoomed ? 0 : vy, w = zoomed ? sw : LCD_W, h = zoomed ? sh : LCD_H;
    XImage *im = XShmCreateImage(dpy, DefaultVisual(dpy, scr), DefaultDepth(dpy, scr), ZPixmap, shm.shmaddr, &shm, w, h);
    if (!im) return -1;
    dirty = 0;
    last = t;
    if (im->bits_per_pixel == 16 && XShmGetImage(dpy, root, im, x0, y0, AllPlanes)) {
        uint16_t *src = (uint16_t *)shm.shmaddr;
        int st = im->bytes_per_line / 2;
        draw_cursor(src, st, w, h, px - x0, py - y0);
        for (int y = 0; y < LCD_H; y++) {
            const uint16_t *out = src + y * st;
            if (zoomed) {           /* mean of four samples; exact at 2x */
                const uint16_t *r1 = src + (4 * y + 1) * h / (4 * LCD_H) * st, *r2 = src + (4 * y + 3) * h / (4 * LCD_H) * st;
                for (int x = 0; x < LCD_W; x++) {
                    int c1 = (4 * x + 1) * w / (4 * LCD_W), c2 = (4 * x + 3) * w / (4 * LCD_W);
#define SPREAD(p) (((p) | (uint32_t)(p) << 16) & 0x07e0f81f)
                    uint32_t v = (SPREAD(r1[c1]) + SPREAD(r1[c2]) + SPREAD(r2[c1]) + SPREAD(r2[c2])) >> 2 & 0x07e0f81f;
                    line[x] = v | v >> 16;
                }
                out = line;
            }
            /* untouched lines are not sent over SPI again */
            if (full_copy || memcmp(fb + y * fb_stride, out, LCD_W * 2)) memcpy(fb + y * fb_stride, out, LCD_W * 2);
        }
    }
    full_copy = 0;
    im->data = NULL;
    XDestroyImage(im);
    return -1;
}

/* ---------- shortcuts ---------- */

static const struct { KeySym sym; int code; } media[] = {
    {0x1008ff13, KEY_VOLUMEUP}, {0x1008ff11, KEY_VOLUMEDOWN}, {0x1008ff12, KEY_MUTE},
    {0x1008ff02, KEY_BRIGHTNESSUP}, {0x1008ff03, KEY_BRIGHTNESSDOWN} };

static const KeySym shortcuts[] = {XK_a, XK_Tab, XK_j, XK_w, XK_x, XK_m, XK_g, XK_e, XK_r, XK_F4};
static long leave_at;

static void grab_keys(void)
{
    static int before = -1;
    Client *t = top();
    int now = t && t->keys[0] && t->keys[1];
    if (now == before) return;
    before = now;
    static const unsigned extra[] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};
    XUngrabKey(dpy, AnyKey, AnyModifier, root);
    for (unsigned i = 0; i < sizeof shortcuts / sizeof shortcuts[0]; i++)
        for (int j = 0; j < 4 && !(now && shortcuts[i] < 128 && strchr(t->keys, toupper(shortcuts[i]))); j++)
            XGrabKey(dpy, XKeysymToKeycode(dpy, shortcuts[i]), Mod1Mask | extra[j], root, False,
                     GrabModeAsync, GrabModeAsync);
    for (int i = 0; i < 5; i++) {
        int kc = XKeysymToKeycode(dpy, media[i].sym);
        if (kc) XGrabKey(dpy, kc, AnyModifier, root, False, GrabModeAsync, GrabModeAsync);
    }
}

static void action(KeySym k)
{
    Client *c = top();
    switch (k) {
    case XK_a:
        if (menu_on && !help_on && (clients || pc)) close_menu();
        else { help_on = 0; first = 0; mouse_set(0); open_menu(); }
        break;
    case XK_g:
        if (help_on) { help_on = 0; if (clients || pc) close_menu(); else draw_menu(); }
        else { mouse_set(0); help_on = 1; first = 0; open_menu(); }
        break;
    case XK_Tab: case XK_j: if (menu_on) close_menu(); cycle(); break;
    case XK_w: case XK_F4: if (c && !menu_on) close_client(c); break;
    case XK_x:
        if (pc) break;
        zoomed = !zoomed;
        relayout(1);
        restack();
        toast(zoomed ? "Fit" : "1:1");
        if (mouse_on) pill();
        break;
    case XK_m: mouse_set(!mouse_on); break;
    case XK_r: {
        /* covering everything for a moment makes every window repaint */
        XSetWindowAttributes a = {.override_redirect = True};
        relayout(1);            /* looks for a monitor again as well */
        Window w = XCreateWindow(dpy, root, 0, 0, sw, sh, 0, CopyFromParent, InputOutput, CopyFromParent,
                                 CWOverrideRedirect, &a);
        XMapRaised(dpy, w);
        XSync(dpy, False);
        XDestroyWindow(dpy, w);
        restack();
        full_copy = dirty = 1;
        toast("Refreshed");
        if (mouse_on) pill();
        break;
    }
    case XK_e:
        if (!clients || (leave_at && now_ms() - leave_at < 8000)) { quit = 1; break; }
        /* ask every window first, so unsaved work gets its dialog */
        for (Client *d = clients; d; d = d->next) close_client(d);
        leave_at = now_ms();
        toast("Closing... Alt+E again: force exit");
        break;
    }
}

/* ---------- events ---------- */

static void client_message(XClientMessageEvent *e)
{
    Client *c = find(e->window);
    if (!c) return;
    if (e->message_type == A[N_ACTIVE]) focus(c);
    else if (e->message_type == A[N_CLOSE]) close_client(c);
    else if (e->message_type == A[WM_CHANGE_STATE] && e->data.l[0] == IconicState) { if (pc) hide(c); }
    else if (e->message_type == A[N_STATE]) {
        for (int i = 1; i <= 2; i++) {
            Atom a = e->data.l[i];
            int *f = a == A[N_FULL] ? &c->full : a == A[N_MAXH] ? &c->max : NULL;
            if (f) *f = e->data.l[0] == 2 ? !*f : (int)e->data.l[0];
        }
        apply(c); put_state(c); restack();
    } else if (e->message_type == A[N_MOVERESIZE]) {
        static const int dir[] = {5, 4, 6, 2, 10, 8, 9, 1, 0};
        if (e->data.l[2] >= 0 && e->data.l[2] <= 8) {
            XUngrabPointer(dpy, CurrentTime);
            start_drag(c, dir[e->data.l[2]], e->data.l[0], e->data.l[1], 1);
        }
    }
}

static void configure_request(XConfigureRequestEvent *e)
{
    Client *c = find(e->window);
    if (!c) {
        XWindowChanges wc = {e->x, e->y, e->width, e->height, e->border_width, e->above, e->detail};
        XConfigureWindow(dpy, e->window, e->value_mask, &wc);
        return;
    }
    if (e->value_mask & CWWidth) c->fw = e->width;
    if (e->value_mask & CWHeight) c->fh = e->height;
    if (e->value_mask & CWX) c->fx = e->x;
    if (e->value_mask & CWY) c->fy = e->y;
    if (c->dialog && !pc) relayout(0); else apply(c);
}

static void handle(XEvent *e)
{
    Client *c;
    if (e->type == rr_event + RRScreenChangeNotify || e->type == rr_event + RRNotify) {
        XRRUpdateConfiguration(e);
        static int had = -1;
        /* only a monitor coming or going matters, not our own changes */
        XRRScreenResources *r = XRRGetScreenResourcesCurrent(dpy, root);
        int n = 0;
        for (int i = 0; r && i < r->noutput; i++) {
            XRROutputInfo *o = XRRGetOutputInfo(dpy, r, r->outputs[i]);
            if (o) { if (o->connection == RR_Connected && o->nmode) n = o->modes[0]; XRRFreeOutputInfo(o); }
        }
        if (r) XRRFreeScreenResources(r);
        if (had < 0) had = n;
        if (n != had) {
            had = n;
            release_all();
            relayout(1);
            restack();
            if (!clients && !pc) open_menu();
            else if (menu_on && pc) close_menu();
            toast(pc ? "Monitor: windows" : "LCD: full screen");
        }
        return;
    }
    if (damage && e->type == damage_event + XDamageNotify) { dirty = 1; return; }
    if (damage && e->type == fixes_event + XFixesCursorNotify) {
        if (cursor) XFree(cursor);
        cursor = NULL;
        dirty = 1;
        return;
    }
    if (clipx_event(e)) return;
    switch (e->type) {
    case GenericEvent:
        if (e->xcookie.extension != xi_opcode) break;
        if (e->xcookie.evtype == XI_RawButtonPress) vn_reset(&ime);     /* the cursor may be elsewhere now */
        else dirty = 1;         /* a real mouse moved */
        break;
    case MapRequest:
        if ((c = find(e->xmaprequest.window))) focus(c); else manage(e->xmaprequest.window);
        break;
    case ConfigureRequest: configure_request(&e->xconfigurerequest); break;
    case UnmapNotify:
        c = find(e->xunmap.window);
        if (!c || c->win != e->xunmap.window || e->xunmap.event != c->frame) break;
        if (c->unmaps) c->unmaps--; else unmanage(c, 0);
        break;
    case DestroyNotify:
        if ((c = find(e->xdestroywindow.window)) && c->win == e->xdestroywindow.window) unmanage(c, 1);
        break;
    case PropertyNotify:
        if (e->xproperty.window == root && e->xproperty.atom == A[ZD_NOTE] && e->xproperty.state == PropertyNewValue) {
            unsigned char *n;
            if (prop(root, A[ZD_NOTE], XA_STRING, 32, &n)) { toast("%s", (char *)n); XFree(n); }
            break;
        }
        if (!(c = find(e->xproperty.window))) break;
        if (e->xproperty.atom == XA_WM_NAME || e->xproperty.atom == A[N_NAME]) { read_title(c); draw_frame(c); draw_bar(); }
        else if (e->xproperty.atom == XA_WM_NORMAL_HINTS || e->xproperty.atom == A[MOTIF]) {
            int deco = c->nodeco, mw = c->minw, mh = c->minh;
            read_hints(c);
            if (deco != c->nodeco || mw != c->minw || mh != c->minh) { relayout(0); }
        }
        break;
    case ClientMessage: client_message(&e->xclient); break;
    case Expose:
        if (e->xexpose.count) break;
        if (e->xexpose.window == menuw) draw_menu();
        else if (e->xexpose.window == barw) draw_bar();
        else if (e->xexpose.window == toastw && toast_until) draw_note(toastw, toast_msg, 0x2458a6, 0);
        else if (e->xexpose.window == pillw && mouse_on) pill();
        else if ((c = find(e->xexpose.window))) draw_frame(c);
        break;
    case ButtonPress:
        if (e->xbutton.window == menuw) { menu_click(e->xbutton.y, e->xbutton.button); break; }
        if (e->xbutton.window == barw) { bar_click(e->xbutton.x); break; }
        if (!(c = find(e->xbutton.window))) break;
        if (c->frame == e->xbutton.window) { frame_press(c, &e->xbutton); break; }
        if (menu_on) close_menu();
        if (c != top()) focus(c);
        if (pc && CLEAN(e->xbutton.state) == Mod1Mask && (e->xbutton.button == 1 || e->xbutton.button == 3)) {
            XAllowEvents(dpy, AsyncPointer, e->xbutton.time);
            start_drag(c, e->xbutton.button == 3 ? 10 : 0, e->xbutton.x_root, e->xbutton.y_root, 1);
        } else XAllowEvents(dpy, ReplayPointer, e->xbutton.time);
        break;
    case MotionNotify:
        while (XCheckTypedEvent(dpy, MotionNotify, e)) {}
        if (drag.c) drag_to(e->xmotion.x_root, e->xmotion.y_root);
        break;
    case ButtonRelease:
        if (drag.c) { drag.c = NULL; XUngrabPointer(dpy, CurrentTime); }
        break;
    case KeyPress: {
        KeySym k = XkbKeycodeToKeysym(dpy, e->xkey.keycode, 0, 0);
        int known = 0;
        for (unsigned i = 0; i < sizeof shortcuts / sizeof shortcuts[0]; i++) if (shortcuts[i] == k) known = 1;
        for (int i = 0; i < 5; i++) if (media[i].sym == k) { system_key(media[i].code); k = NoSymbol; }
        if (k == NoSymbol) break;
        if (known && CLEAN(e->xkey.state) == Mod1Mask) action(k);
        else if (menu_on) menu_key(&e->xkey);
        break;
    }
    case MappingNotify:
        XRefreshKeyboardMapping(&e->xmapping);
        break;
    }
}

int main(int argc, char **argv)
{
    XSetWindowAttributes wa;
    int err, major = 2, minor = 2, dummy;
    if (argc > 1) {
        puts("zerodesk " VERSION " - window manager for the CardputerZero. Start a session with zerodesk-session.");
        return strcmp(argv[1], "--version") != 0;
    }
    force_mode = getenv("ZD_MODE");
    if (!force_mode) prctl(PR_SET_PDEATHSIG, SIGTERM);
    fake_events = getenv("ZD_EVENTS");
    for (int i = 0; i < 100 && !(dpy = XOpenDisplay(NULL)); i++) usleep(150000);  /* X is still starting */
    if (!dpy) { fprintf(stderr, "zerodesk: no display\n"); return 1; }
    fcntl(ConnectionNumber(dpy), F_SETFD, FD_CLOEXEC);
    signal(SIGCHLD, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGCONT, on_cont);
    guard_server();
    scr = DefaultScreen(dpy);
    root = RootWindow(dpy, scr);
    XSetErrorHandler(on_error);
    XInternAtoms(dpy, (char **)atom_names, NATOMS, False, A);
    XSelectInput(dpy, root, SubstructureRedirectMask | SubstructureNotifyMask | PropertyChangeMask);
    XSync(dpy, False);
    if (!XRRQueryExtension(dpy, &rr_event, &err) || !XTestQueryExtension(dpy, &dummy, &dummy, &dummy, &dummy) ||
        !XQueryExtension(dpy, "XInputExtension", &xi_opcode, &dummy, &err) || XIQueryVersion(dpy, &major, &minor)) {
        fprintf(stderr, "zerodesk: the X server lacks RandR, XTest or XInput 2\n");
        return 1;
    }
    XRRSelectInput(dpy, root, RRScreenChangeNotifyMask | RROutputChangeNotifyMask);
    unsigned char bits[XIMaskLen(XI_LASTEVENT)] = {0};
    XIEventMask im = {XIAllMasterDevices, sizeof bits, bits};
    XISetMask(bits, XI_RawMotion);
    XISetMask(bits, XI_RawButtonPress);
    XISelectEvents(dpy, root, &im, 1);

    wa.cursor = XCreateFontCursor(dpy, XC_left_ptr);
    wa.background_pixel = rgb(0x20303f);
    XChangeWindowAttributes(dpy, root, CWCursor | CWBackPixel, &wa);
    XClearWindow(dpy, root);
    menuw = popup(ExposureMask | ButtonPressMask | KeyPressMask);
    barw = popup(ExposureMask | ButtonPressMask);
    toastw = popup(ExposureMask);
    pillw = popup(ExposureMask);
    check = popup(0);
    XChangeProperty(dpy, root, A[N_CHECK], XA_WINDOW, 32, PropModeReplace, (unsigned char *)&check, 1);
    XChangeProperty(dpy, check, A[N_CHECK], XA_WINDOW, 32, PropModeReplace, (unsigned char *)&check, 1);
    XChangeProperty(dpy, check, A[N_NAME], A[UTF8], 8, PropModeReplace, (unsigned char *)"zerodesk", 8);
    XChangeProperty(dpy, root, A[N_SUPPORTED], XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&A[N_SUPPORTED], ZD_KEYS - N_SUPPORTED);

    setup_xkb();
    open_kbds();
    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);      /* vnimed may restart */
    if (ino >= 0) inotify_add_watch(ino, "/dev/input", IN_CREATE | IN_ATTRIB);
    lcd_init();
    int clip_fd = clipx_init(dpy, check);
    grab_keys();
    relayout(1);
    Window r, p, *kids; unsigned nk;
    if (XQueryTree(dpy, root, &r, &p, &kids, &nk)) {
        for (unsigned i = 0; i < nk; i++) {
            XWindowAttributes a;
            if (XGetWindowAttributes(dpy, kids[i], &a) && a.map_state == IsViewable) manage(kids[i]);
        }
        if (kids) XFree(kids);
    }
    if (first_run()) { help_on = 1; open_menu(); }
    else if (!clients && !pc) open_menu();

    while (!quit) {
        while (XPending(dpy)) {
            XEvent e;
            XNextEvent(dpy, &e);
            handle(&e);
            if (quit) break;
        }
        if (quit) break;
        if (resumed) {          /* back from the launcher: old key events are not for us */
            struct input_event junk[32];
            resumed = 0;
            rep_key = 0;
            for (int i = 0; i < nkbd; i++) while (read(kbds[i].fd, junk, sizeof junk) > 0) {}
            release_all();
            ime_load();
            dirty = 1;
        }
        if (leave_at && !clients) break;
        if (leave_at && now_ms() - leave_at > 8000) leave_at = 0;
        int wait = mouse_tick();
        long t = now_ms();
        for (int i = 0; i < 3; i++) if (sticky[i] == 1 && t - sticky_since > 4000) { release_all(); break; }
        if (wait < 0 && (sticky[0] | sticky[1] | sticky[2])) wait = 1000;
        if (rep_key) {
            if (t >= rep_due) { system_key(rep_key); rep_due = now_ms() + 150; }
            if (wait < 0 || wait > 50) wait = 50;
        }
        if (direct_pid && kill(direct_pid, 0) < 0 && errno == ESRCH) {
            direct_pid = 0;
            release_all();
            full_copy = dirty = 1;
            lcd_blank = 0;
            if (!clients && !pc && !menu_on) open_menu();
        }
        if (direct_pid && (wait < 0 || wait > 300)) wait = 300;
        int lw = direct_pid ? -1 : lcd_tick();
        if (lw >= 0 && (wait < 0 || lw < wait)) wait = lw;
        if (toast_until && t >= toast_until) {
            toast_until = 0;
            if (!clients && !menu_on && !pc) toast("Waiting for the app...  Alt+A: apps");
            else XUnmapWindow(dpy, toastw);
        }
        if (toast_until && (wait < 0 || wait > toast_until - t)) wait = toast_until - t;
        if (wait < 0 && leave_at) wait = 500;
        if (pc) {
            static int minute = -1;
            time_t s = time(NULL);
            if (minute != s / 60 % 60) { minute = s / 60 % 60; draw_bar(); }
            if (wait < 0) wait = (60 - s % 60) * 1000;
        }
        XFlush(dpy);
        if (XPending(dpy)) continue;
        struct pollfd pf[MAXKBD + 3] = {{ConnectionNumber(dpy), POLLIN, 0}};
        for (int i = 0; i < nkbd; i++) pf[i + 1] = (struct pollfd){kbds[i].fd, POLLIN, 0};
        int n = nkbd;
        pf[n + 1] = (struct pollfd){ino, POLLIN, 0};
        pf[n + 2] = (struct pollfd){clip_fd, POLLIN, 0};
        if (poll(pf, n + 3, wait) <= 0) continue;
        if (pf[n + 2].revents & POLLIN) clipx_changed();
        for (int i = n - 1; i >= 0; i--) if (pf[i + 1].revents) read_kbd(&kbds[i]);
        if (pf[n + 1].revents & POLLIN) {
            char junk[1024];
            while (read(ino, junk, sizeof junk) > 0) {}
            open_kbds();
        }
    }
    for (int i = 0; i < nkbd; i++) close(kbds[i].fd);
    XCloseDisplay(dpy);
    return 0;
}
