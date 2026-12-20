/*
 * mqtt_handle wrapper supervisor for wxbridge.
 *
 * Installed as /var/upgrade/mqtt_handle (replacing the direct ELF launch path),
 * runs /var/upgrade/mqtt_handle.bin only when /var/upgrade/wxbridge.enabled
 * exists (default OFF), and restarts it if it exits unexpectedly while enabled,
 * so manager does not treat a transient crash as a fatal launcher-module failure.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WXBRIDGE_FLAG "/var/upgrade/wxbridge.enabled"
#define APP_RUNNING_LIST_SIZE 0x1410

static uint64_t sup_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Keep manager's app_running_list watchdog alive for the mqtt_handle entry even when
 * the wxbridge child is disabled/restarting; manager reboots the device if this entry
 * expires. */
static void sup_feed_watchdog(void **shm_io, int *fd_io)
{
    if (*fd_io < 0) {
        *fd_io = shm_open("app_running_list", O_RDWR, 0);
        if (*fd_io >= 0) {
            void *m = mmap(NULL, APP_RUNNING_LIST_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, *fd_io, 0);
            if (m != MAP_FAILED) *shm_io = m;
            else { close(*fd_io); *fd_io = -1; }
        }
    }
    if (*shm_io == MAP_FAILED) return;
    unsigned char *data = (unsigned char *)*shm_io;
    unsigned char *found = NULL;
    int mypid = (int)getpid();
    for (int base = 0x28; base + 0x188 <= APP_RUNNING_LIST_SIZE; base += 0x188) {
        int pid = 0;
        memcpy(&pid, data + base, 4);
        if (pid == mypid) { found = data + base; break; }
    }
    if (!found) {
        for (int base = 0x28; base + 0x188 <= APP_RUNNING_LIST_SIZE; base += 0x188) {
            char name[33];
            memcpy(name, data + base + 4, 32);
            name[32] = '\0';
            if (strcmp(name, "mqtt_handle") == 0) { found = data + base; break; }
        }
    }
    if (found) {
        uint64_t expire = sup_now_ms() + 60000;
        memcpy(found + 0x70, &expire, 8);
        __sync_synchronize();
    }
}

static volatile sig_atomic_t g_stop = 0;
static pid_t g_child = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
    if (g_child > 0) kill(g_child, SIGTERM);
}

static void log_sup(const char *msg, int rc)
{
    FILE *f = fopen("/var/upgrade/wxbridge.log", "a");
    if (!f) return;
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] supervisor: %s (rc=%d)\n",
            tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
            tmv.tm_hour, tmv.tm_min, tmv.tm_sec, msg, rc);
    fclose(f);
}

static int wxbridge_enabled(void)
{
    return access(WXBRIDGE_FLAG, F_OK) == 0;
}

int main(int argc, char **argv)
{
    const char *bin = getenv("WXBRIDGE_BIN");
    if (!bin || !bin[0]) bin = "/var/upgrade/mqtt_handle.bin";
    int test_mode = (argc > 1 && argv[1][0] == '/');
    if (test_mode) bin = argv[1];

    prctl(PR_SET_NAME, test_mode ? "wxb_sup_test" : "mqtt_handle", 0, 0, 0);
    prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    log_sup(wxbridge_enabled() ? "wxbridge enabled at boot" : "wxbridge disabled (default)", 0);

    void *wd_shm = MAP_FAILED;
    int wd_fd = -1;
    uint64_t last_feed = 0;
    while (!g_stop) {
        uint64_t now = sup_now_ms();
        if (now - last_feed >= 2000) {
            last_feed = now;
            sup_feed_watchdog(&wd_shm, &wd_fd);
        }
        int en = wxbridge_enabled();

        if (!en && g_child > 0) {
            log_sup("wxbridge disabled, stopping child", 0);
            kill(g_child, SIGTERM);
        } else if (en && g_child == 0) {
            pid_t pid = fork();
            if (pid < 0) {
                sleep(1);
                continue;
            }
            if (pid == 0) {
                signal(SIGTERM, SIG_DFL);
                signal(SIGINT, SIG_DFL);
                char *args[] = { (char *)"mqtt_handle", NULL };
                execv(bin, args);
                _exit(127);
            }
            g_child = pid;
        }

        if (g_child > 0) {
            int st = 0;
            pid_t r = waitpid(g_child, &st, WNOHANG);
            if (r == g_child) {
                int rc = -1;
                if (WIFEXITED(st)) rc = WEXITSTATUS(st);
                else if (WIFSIGNALED(st)) rc = 128 + WTERMSIG(st);
                g_child = 0;
                if (en && !g_stop) {
                    log_sup("wxbridge exited, restarting", rc);
                    sleep(1);
                } else {
                    log_sup("wxbridge child stopped", rc);
                }
            }
        }
        usleep(500000);
    }

    if (g_child > 0) {
        kill(g_child, SIGTERM);
        waitpid(g_child, NULL, 0);
        g_child = 0;
    }
    if (wd_shm != MAP_FAILED) munmap(wd_shm, APP_RUNNING_LIST_SIZE);
    if (wd_fd >= 0) close(wd_fd);
    return 0;
}
