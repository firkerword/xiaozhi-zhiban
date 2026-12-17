/*
 * eventlogd.c - persist critical kernel/platform log lines across reboot.
 *
 * manager (and other native apps) write watchdog/reboot diagnostics to
 * /dev/ttyprintk, which ends up in the kernel log. The kernel ring buffer is
 * cleared on reboot, so evidence of a soft-watchdog reboot was previously
 * lost. This daemon follows /dev/kmsg and appends only matching lines to
 * /var/upgrade/boot_events.log with a wall-clock timestamp.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <poll.h>
#include <sys/stat.h>

#define KMSG_PATH "/dev/kmsg"
#define OUT_PATH  "/var/upgrade/boot_events.log"
#define OUT_MAX   65536

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static const char *g_keys[] = {
    "software watchdog timeout",
    "not responsed",
    "reboot system",
    "exited abnormally",
    "power timeout",
    "BOOT_WATCHDOG",
    "LOWBAT",
    "lowbattery",
    "Out of memory",
    "Killed process",
    "segfault",
    "SIGSEGV",
    "soft lockup",
    "hung task",
    "watchdog",
    NULL
};

static int line_matches(const char *line)
{
    for (int i = 0; g_keys[i]; i++) {
        if (strstr(line, g_keys[i]))
            return 1;
    }
    return 0;
}

static void rotate_if_needed(void)
{
    struct stat st;
    if (stat(OUT_PATH, &st) == 0 && st.st_size > OUT_MAX) {
        rename(OUT_PATH, OUT_PATH ".old");
    }
}

static void append_line(int out_fd, const char *msg)
{
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    char buf[1200];
    int n = snprintf(buf, sizeof(buf), "[%04d-%02d-%02d %02d:%02d:%02d] %s\n",
                     tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec, msg);
    if (n <= 0)
        return;
    if (n > (int)sizeof(buf))
        n = (int)sizeof(buf);
    ssize_t w = write(out_fd, buf, (size_t)n);
    (void)w;
    fsync(out_fd); /* rare matched lines only; preserve before reboot/power loss */
}

int main(void)
{
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    int out_fd = open(OUT_PATH, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (out_fd < 0)
        return 1;
    rotate_if_needed();

    int kfd = open(KMSG_PATH, O_RDONLY | O_NONBLOCK);
    if (kfd < 0) {
        append_line(out_fd, "eventlogd: cannot open " KMSG_PATH);
        close(out_fd);
        return 1;
    }

    {
        char marker[128];
        snprintf(marker, sizeof(marker), "=== eventlogd started (pid=%d) ===", (int)getpid());
        append_line(out_fd, marker);
    }

    char line[1024];
    int line_len = 0;
    char rbuf[4096];

    while (!g_stop) {
        struct pollfd pfd;
        pfd.fd = kfd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 1000);
        if (pr <= 0)
            continue;
        for (;;) {
            ssize_t n = read(kfd, rbuf, sizeof(rbuf) - 1);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                if (errno == EINTR)
                    continue;
                break;
            }
            if (n == 0)
                break;
            for (ssize_t i = 0; i < n; i++) {
                char c = rbuf[i];
                if (c == '\n') {
                    line[line_len] = '\0';
                    /* kmsg record: "prio,seq,usec,flags;message" */
                    char *msg = strchr(line, ';');
                    msg = msg ? msg + 1 : line;
                    while (*msg == ' ' || *msg == '\t')
                        msg++;
                    if (msg[0] && line_matches(msg)) {
                        rotate_if_needed();
                        append_line(out_fd, msg);
                    }
                    line_len = 0;
                } else if (line_len < (int)sizeof(line) - 1) {
                    line[line_len++] = c;
                }
            }
        }
    }

    close(kfd);
    close(out_fd);
    return 0;
}
