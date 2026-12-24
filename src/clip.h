/* The clipboard shared by the zero* apps (clip.c, from zeroterm) and its link to X (clipx.c). */
#ifndef CLIP_H
#define CLIP_H
#include <X11/Xlib.h>

#define CLIP_MAX (256 * 1024)
#define CLIP_KEEP 30
const char *clipdir(void);
int clip_add(const char *data, int len);
char *clip_get(int id, int *len);
int clip_list(int *ids, int max);
int clip_del(int id);
int clip_use(int id);

int clipx_init(Display *d, Window w);   /* w answers for the clipboard; returns an fd to watch or -1 */
void clipx_changed(void);               /* that fd is readable */
int clipx_event(XEvent *e);             /* 1 when the event was about the clipboard */
#endif
