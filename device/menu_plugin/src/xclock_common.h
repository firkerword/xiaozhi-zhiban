/* Shared helper for launcher menu plugins.
 * Uses libc symbols already loaded by launcher (no fork/exec/system call), and
 * creates confirmation markers only once to avoid flash writes on each click. */
#ifndef XCLOCK_PLUGIN_COMMON_H
#define XCLOCK_PLUGIN_COMMON_H

typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned char u8;

extern int socket(int domain, int type, int protocol);
extern int connect(int fd, const void *addr, int addrlen);
extern long write(int fd, const void *buf, unsigned long n);
extern long read(int fd, void *buf, unsigned long n);
extern int close(int fd);
extern int open(const char *path, int flags, int mode);

struct xc_sockaddr_in {
    u16 sin_family;
    u16 sin_port;
    u32 sin_addr;
    u8 zero[8];
};

static void xc_append(char **d, const char *s)
{
    while (*s) *(*d)++ = *s++;
}

static int xc_api_get(const char *path)
{
    struct xc_sockaddr_in a;
    int i;
    int fd;
    char req[160];
    char *p = req;
    char buf[64];
    long wr;

    a.sin_family = 2; /* AF_INET */
    a.sin_port = (u16)(((8090 & 255) << 8) | (8090 >> 8));
    a.sin_addr = 0x0100007fu; /* 127.0.0.1 in network byte order */
    for (i = 0; i < 8; i++) a.zero[i] = 0;

    fd = socket(2, 1, 0); /* AF_INET, SOCK_STREAM */
    if (fd < 0) return -1;
    if (connect(fd, &a, 16) != 0) {
        close(fd);
        return -1;
    }
    xc_append(&p, "GET ");
    xc_append(&p, path);
    xc_append(&p, " HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n");
    wr = write(fd, req, (unsigned long)(p - req));
    if (wr <= 0) {
        close(fd);
        return -1;
    }
    /* Wait for any response byte so xclock has handled the request before we
     * return to launcher. */
    if (read(fd, buf, sizeof(buf)) <= 0) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

/* O_WRONLY|O_CREAT|O_EXCL: create only if missing (no vfat mtime rewrite). */
static void xc_touch_once(const char *path)
{
    int fd = open(path, 193, 420);
    if (fd >= 0) close(fd);
}

#endif
