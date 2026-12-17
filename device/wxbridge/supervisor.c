/*
 * mqtt_handle wrapper supervisor for wxbridge.
 *
 * Installed as /var/upgrade/mqtt_handle (replacing the direct ELF launch path),
 * runs /var/upgrade/mqtt_handle.bin only when /var/upgrade/wxbridge.enabled
 * exists (default OFF), and restarts it if it exits unexpectedly while enabled,
 * so manager does not treat a transient crash as a fatal launcher-module failure.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WXBRIDGE_FLAG "/var/upgrade/wxbridge.enabled"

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

    while (!g_stop) {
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
    return 0;
}
