/* zdfb.so - preloaded into CardputerZero apps that zdwin runs in a window.
 *
 * Those apps draw on /dev/fb0 and read the built-in keyboard from /dev/input.
 * Here the framebuffer becomes a plain file and the keyboard a socket, both in
 * $ZDWIN_DIR. Questions about the devices still go to the real ones, so the app
 * sees the geometry and key tables it expects. Other input devices are hidden:
 * their keys already arrive through the window.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

enum { NONE, FB, KBD };
static unsigned char kind[1024];
static int real_fd[3] = {-1, -1, -1};

#define REAL(ret, name, ...) \
    static ret (*real)(__VA_ARGS__); \
    if (!real) real = (ret (*)(__VA_ARGS__))dlsym(RTLD_NEXT, name)

static int real_open(const char *p, int flags, mode_t mode)
{
    REAL(int, "open", const char *, int, ...);
    return real(p, flags, mode);
}

static int device(int k)
{
    if (real_fd[k] < 0 && k == FB) real_fd[k] = real_open("/dev/fb0", O_RDWR | O_CLOEXEC, 0);
    if (real_fd[k] < 0 && k == KBD)
        real_fd[k] = real_open("/dev/input/by-path/platform-3f804000.i2c-event", O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0);
    return real_fd[k];
}

/* -2: not ours */
static int open_fake(const char *path, int flags)
{
    struct stat st, kb;
    const char *dir;
    int fd;
    if (!path || strncmp(path, "/dev/", 5) || !(dir = getenv("ZDWIN_DIR"))) return -2;
    if (strncmp(path + 5, "fb", 2) && strncmp(path + 5, "input/", 6)) return -2;
    if (stat(path, &st) < 0 || !S_ISCHR(st.st_mode)) return -2;
    if (major(st.st_rdev) == 29) {
        char p[108];
        snprintf(p, sizeof p, "%s/fb", dir);
        fd = real_open(p, (flags & (O_ACCMODE | O_CLOEXEC)), 0);
        if (fd >= 0 && fd < (int)sizeof kind) kind[fd] = FB;
        return fd;
    }
    if (major(st.st_rdev) != 13) return -2;
    if (stat("/dev/input/by-path/platform-3f804000.i2c-event", &kb) < 0 || kb.st_rdev != st.st_rdev) {
        errno = ENOENT;
        return -1;
    }
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s/kbd", dir);
    fd = socket(AF_UNIX, SOCK_STREAM | (flags & O_CLOEXEC ? SOCK_CLOEXEC : 0), 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); errno = ENODEV; return -1; }
    if (flags & O_NONBLOCK) fcntl(fd, F_SETFL, O_NONBLOCK);
    if (fd < (int)sizeof kind) kind[fd] = KBD;
    return fd;
}

#define MODE() mode_t mode = 0; \
    if (flags & (O_CREAT | O_TMPFILE)) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }

int open(const char *path, int flags, ...)
{
    MODE()
    int fd = open_fake(path, flags);
    return fd != -2 ? fd : real_open(path, flags, mode);
}

int open64(const char *path, int flags, ...)
{
    MODE()
    int fd = open_fake(path, flags);
    return fd != -2 ? fd : real_open(path, flags, mode);
}

int openat(int at, const char *path, int flags, ...)
{
    MODE()
    REAL(int, "openat", int, const char *, int, ...);
    int fd = open_fake(path, flags);
    return fd != -2 ? fd : real(at, path, flags, mode);
}

int openat64(int at, const char *path, int flags, ...)
{
    MODE()
    REAL(int, "openat", int, const char *, int, ...);
    int fd = open_fake(path, flags);
    return fd != -2 ? fd : real(at, path, flags, mode);
}

int __open_2(const char *path, int flags) { return open(path, flags); }
int __open64_2(const char *path, int flags) { return open(path, flags); }

static int kind_of(int fd) { return fd >= 0 && fd < (int)sizeof kind ? kind[fd] : NONE; }

int close(int fd)
{
    REAL(int, "close", int);
    if (kind_of(fd)) kind[fd] = NONE;
    return real(fd);
}

int fstat(int fd, struct stat *st)
{
    REAL(int, "fstat", int, struct stat *);
    int k = kind_of(fd);
    return real(k && device(k) >= 0 ? device(k) : fd, st);
}

int ioctl(int fd, unsigned long req, ...)
{
    REAL(int, "ioctl", int, unsigned long, ...);
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    int k = kind_of(fd);
    req &= 0xffffffff;
    if (k == FB && (req >> 8 & 255) == 'F') {
        if (req == 0x4600 || req == 0x4602) return real(device(FB), req, arg);  /* geometry */
        if (req == 0x40044620) usleep(16000);       /* wait for vsync */
        return 0;
    }
    if (k == KBD && _IOC_TYPE(req) == 'E') {
        if (!(_IOC_DIR(req) & _IOC_READ)) return 0;     /* grab, clock ... */
        if (_IOC_NR(req) == _IOC_NR(EVIOCGKEY(0))) { memset(arg, 0, _IOC_SIZE(req)); return _IOC_SIZE(req); }
        return real(device(KBD), req, arg);
    }
    return real(fd, req, arg);
}
