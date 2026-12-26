/*
 * Lightweight replacement launcher for Zhiban 1X (GS705B).
 *
 * Runs as the manager-managed "launcher" app so the stock launcher never has
 * to be SIGSTOP/SIGCONT'ed. xclock draws the custom desktop/clock UI; on
 * demand this process loads the requested official app module (setting.so,
 * browser.so, wechat.so, ...) through applib_run_module() in the same clean
 * applib context as the stock launcher.
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/prctl.h>
#include <mqueue.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <ucontext.h>

#define CMD_FILE   "/tmp/xclock_launcher_cmd"
#define DONE_FILE  "/tmp/xclock_launcher_done"
#define READY_FILE "/tmp/xclock_launcher_ready"
#define ACTIVE_FILE "/tmp/xclock_launcher_active"
#define CAP_FILE   "/tmp/xclock_launcher_cap"
#define LOG_FILE   "/var/upgrade/launcher.log"

extern int applib_init(int argc, char **argv);
extern void applib_quit(void);
extern int is_applib_inited(void);
extern int get_msg(void *msg);
extern int dispatch_msg(void *msg);
extern int register_sys_dispatcher(void *callback);
extern int register_srv_dispatcher(void *callback);
extern int unregister_sys_dispatcher(void);
extern int unregister_srv_dispatcher(const char *name);
extern int applib_run_module(const char *name);
extern int malloc_trim(size_t pad);

static volatile sig_atomic_t g_wake_tick = 0;
static volatile sig_atomic_t *g_watcher_pause = NULL;

/* 原厂 launcher 导出的符号：libcommonui.so / 官方模块(setting.so 等)依赖 */
int check_lock_state(void)
{
    return access("/mnt/udisk/disable_device.log", R_OK | W_OK) == 0 ? 1 : 0;
}

static void on_wake_signal(int sig)
{
    (void)sig;
    g_wake_tick = 1;
}

static int sys_disp(void *msg)
{
    (void)msg;
    return 0;
}

static int srv_disp(void *req, int *resp)
{
    (void)req;
    if (resp) *resp = 0;
    return 0;
}

static void launcher_log(const char *fmt, ...)
{
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void on_fatal_signal(int sig, siginfo_t *si, void *uctx)
{
    ucontext_t *uc = (ucontext_t *)uctx;
    FILE *f = fopen(LOG_FILE, "a");
    if (f) {
        fprintf(f, "[launcher] FATAL sig=%d addr=%p pc=%08lx lr=%08lx sp=%08lx\n",
                sig, si ? si->si_addr : NULL,
                uc ? (unsigned long)uc->uc_mcontext.arm_pc : 0UL,
                uc ? (unsigned long)uc->uc_mcontext.arm_lr : 0UL,
                uc ? (unsigned long)uc->uc_mcontext.arm_sp : 0UL);
        fclose(f);
    }
    FILE *m = fopen("/proc/self/maps", "r");
    f = fopen(LOG_FILE, "a");
    if (m && f) {
        char line[256];
        while (fgets(line, sizeof(line), m)) fputs(line, f);
    }
    if (m) fclose(m);
    if (f) fclose(f);
    _exit(128 + sig);
}

static void write_marker(const char *path, int value)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%d\n", value);
    fclose(f);
}

static void write_text_marker(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(text ? text : "", f);
    fclose(f);
}

static void setup_applib(int argc, char **argv)
{
    int r = -999;
    if (!is_applib_inited())
        r = applib_init(argc, argv);
    launcher_log("[launcher] applib init r=%d inited=%d argc=%d argv0=%s", r, is_applib_inited(), argc, argv && argv[0] ? argv[0] : "(null)");
    register_sys_dispatcher(sys_disp);
    register_srv_dispatcher(srv_disp);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    {
        struct sigaction fa;
        memset(&fa, 0, sizeof(fa));
        fa.sa_sigaction = on_fatal_signal;
        sigemptyset(&fa.sa_mask);
        fa.sa_flags = SA_SIGINFO;
        sigaction(SIGSEGV, &fa, NULL);
        sigaction(SIGBUS, &fa, NULL);
        sigaction(SIGABRT, &fa, NULL);
    }
    setup_applib(argc, argv);
    void *shm = mmap(NULL, sizeof(sig_atomic_t), PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shm != MAP_FAILED) {
        g_watcher_pause = (volatile sig_atomic_t *)shm;
        *g_watcher_pause = 0;
    }
    unlink(ACTIVE_FILE);
    write_marker(CAP_FILE, getpid());
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_wake_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGUSR1, &sa, NULL);
    pid_t watcher = fork();
    if (watcher == 0) {
        prctl(PR_SET_NAME, "lw", 0, 0, 0);
        pid_t pp = getppid();
        mqd_t q = (mqd_t)-1;
        unsigned char dummy[0x450];
        memset(dummy, 0, sizeof(dummy));
        for (;;) {
            usleep(100000);
            if (g_watcher_pause && *g_watcher_pause) continue;
            if (q == (mqd_t)-1)
                q = mq_open("/launcher_mq", O_WRONLY | O_NONBLOCK);
            if (q != (mqd_t)-1)
                mq_send(q, (const char *)dummy, sizeof(dummy), 0);
            kill(pp, SIGUSR1);
        }
        _exit(0);
    }
    unlink(READY_FILE);
    write_marker(READY_FILE, getpid());
    launcher_log("[launcher] replacement launcher ready pid=%d", getpid());

    unsigned char msg[0x450];
    for (;;) {
        if (access(CMD_FILE, F_OK) == 0) {
            char app[96] = {0};
            FILE *f = fopen(CMD_FILE, "r");
            if (f) {
                if (fgets(app, sizeof(app), f)) {
                    size_t n = strlen(app);
                    while (n > 0 && (app[n - 1] == '\n' || app[n - 1] == '\r' || app[n - 1] == ' ' || app[n - 1] == '\t'))
                        app[--n] = '\0';
                }
                fclose(f);
            }
            unlink(CMD_FILE);
            if (app[0]) {
                launcher_log("[launcher] load module: %s", app);
                unlink(DONE_FILE);
                write_text_marker(ACTIVE_FILE, app);
                if (g_watcher_pause) *g_watcher_pause = 1;
                int r = applib_run_module(app);
                if (g_watcher_pause) *g_watcher_pause = 0;
                unlink(ACTIVE_FILE);
                malloc_trim(0);
                launcher_log("[launcher] module returned: %s ret=%d inited=%d", app, r, is_applib_inited());
                setup_applib(argc, argv);
                write_marker(DONE_FILE, r);
            }
        }
        memset(msg, 0, sizeof(msg));
        int n = get_msg(msg);
        if (n > 0)
            dispatch_msg(msg);
        else
            usleep(30000);
    }
    return 0;
}
