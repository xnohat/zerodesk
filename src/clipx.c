/* Links the X clipboard with the folder the zero* apps share, in both directions. Files copied
 * in a file manager arrive there as file:// lines, and such lines can be pasted in one. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xfixes.h>
#include "clip.h"

enum { CLIPBOARD, TARGETS, UTF8, PLAIN, PLAIN8, URIS, GNOME, INCR, HOLD, NAT };
static const char *const names[NAT] = { "CLIPBOARD", "TARGETS", "UTF8_STRING", "text/plain", "text/plain;charset=utf-8",
    "text/uri-list", "x-special/gnome-copied-files", "INCR", "_ZERODESK_CLIP" };
static Atom T[NAT];
static Display *dpy;
static Window win;
static int seen, ino = -1, fixes = -1;
static char *text;              /* what we offer to X */
static int len, files;

static int newest(void)
{
    int ids[CLIP_KEEP + 8];
    return clip_list(ids, CLIP_KEEP + 8) ? ids[0] : 0;
}

static int is_files(const char *s)      /* every line is a file:// address */
{
    if (!*s) return 0;
    while (*s) {
        if (strncmp(s, "file://", 7)) return 0;
        s += strcspn(s, "\n");
        if (*s) s++;
    }
    return 1;
}

static void offer(void)
{
    int n;
    char *d = clip_get(0, &n);
    if (!d || !n) { free(d); return; }
    free(text);
    text = d;
    len = n;
    files = is_files(text);
    XSetSelectionOwner(dpy, T[CLIPBOARD], win, CurrentTime);
}

int clipx_init(Display *d, Window w)
{
    int err;
    dpy = d;
    win = w;
    XInternAtoms(dpy, (char **)names, NAT, False, T);
    if (!XFixesQueryExtension(dpy, &fixes, &err)) return -1;
    XFixesSelectSelectionInput(dpy, win, T[CLIPBOARD], XFixesSetSelectionOwnerNotifyMask);
    seen = newest();
    if (XGetSelectionOwner(dpy, T[CLIPBOARD]) == None) offer();
    else XConvertSelection(dpy, T[CLIPBOARD], T[TARGETS], T[HOLD], win, CurrentTime);
    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ino >= 0) inotify_add_watch(ino, clipdir(), IN_MOVED_TO);
    return ino;
}

void clipx_changed(void)
{
    char junk[2048];
    while (read(ino, junk, sizeof junk) > 0) {}
    int id = newest();
    if (id > seen) { seen = id; offer(); }
}

static void put(XSelectionRequestEvent *r, Atom type, const char *s, int n)
{
    XChangeProperty(dpy, r->requestor, r->property, type, 8, PropModeReplace, (const unsigned char *)s, n);
}

static void answer(XSelectionRequestEvent *r)
{
    XEvent e = {0};
    if (r->property == None) r->property = r->target;
    e.xselection.type = SelectionNotify;
    e.xselection.requestor = r->requestor;
    e.xselection.selection = r->selection;
    e.xselection.target = r->target;
    e.xselection.time = r->time;
    e.xselection.property = r->property;
    if (r->target == T[TARGETS]) {
        Atom a[8];
        int n = 0;
        a[n++] = T[TARGETS];
        if (files) { a[n++] = T[GNOME]; a[n++] = T[URIS]; }
        a[n++] = T[UTF8]; a[n++] = T[PLAIN8]; a[n++] = T[PLAIN];
        XChangeProperty(dpy, r->requestor, r->property, XA_ATOM, 32, PropModeReplace, (unsigned char *)a, n);
    } else if (text && (r->target == T[UTF8] || r->target == T[PLAIN8] || r->target == T[PLAIN])) put(r, r->target, text, len);
    else if (text && files && r->target == T[GNOME]) {
        char *o = malloc(len + 6);
        if (o) { memcpy(o, "copy\n", 5); memcpy(o + 5, text, len); put(r, r->target, o, len + 5); free(o); }
    } else if (text && files && r->target == T[URIS]) {
        char *o = malloc((size_t)len * 2 + 3);
        int w = 0;
        for (int i = 0; o && i < len; i++) { if (text[i] == '\n') o[w++] = '\r'; o[w++] = text[i]; }
        if (o) { if (w && o[w - 1] != '\n') { o[w++] = '\r'; o[w++] = '\n'; } put(r, r->target, o, w); free(o); }
    } else e.xselection.property = None;
    XSendEvent(dpy, r->requestor, False, NoEventMask, &e);
}

static void take(XSelectionEvent *s)
{
    Atom type;
    int fmt;
    unsigned long n, more;
    unsigned char *d = NULL;
    if (s->property == None) return;
    if (XGetWindowProperty(dpy, win, s->property, 0, CLIP_MAX / 4 + 1, True, AnyPropertyType, &type, &fmt, &n, &more, &d) != Success || !d) return;
    if (s->target == T[TARGETS]) {
        Atom want = None;
        for (unsigned long i = 0; fmt == 32 && i < n; i++) {
            Atom a = ((Atom *)d)[i];
            if (a == T[URIS]) { want = a; break; }
            if (a == T[UTF8]) want = a;
        }
        if (want) XConvertSelection(dpy, T[CLIPBOARD], want, T[HOLD], win, s->time);
    } else if (type != T[INCR] && fmt == 8 && n && !more && n <= CLIP_MAX) {   /* larger texts stay in X */
        char *o = malloc(n + 1);
        int w = 0;
        if (o) {
            for (unsigned long i = 0; i < n; i++) if (d[i] != '\r' || i + 1 >= n || d[i + 1] != '\n') o[w++] = d[i];
            if (s->target == T[URIS]) while (w && (o[w - 1] == '\n' || !o[w - 1])) w--;
            if (w && clip_add(o, w) == 0) seen = newest();
            free(o);
        }
    }
    XFree(d);
}

int clipx_event(XEvent *e)
{
    if (fixes >= 0 && e->type == fixes + XFixesSelectionNotify) {
        XFixesSelectionNotifyEvent *f = (XFixesSelectionNotifyEvent *)e;
        if (f->owner != None && f->owner != win)
            XConvertSelection(dpy, T[CLIPBOARD], T[TARGETS], T[HOLD], win, f->selection_timestamp);
        return 1;
    }
    switch (e->type) {
    case SelectionRequest: if (e->xselectionrequest.owner == win) answer(&e->xselectionrequest); return 1;
    case SelectionNotify: if (e->xselection.requestor == win) take(&e->xselection); return 1;
    case SelectionClear: return 1;
    }
    return 0;
}
