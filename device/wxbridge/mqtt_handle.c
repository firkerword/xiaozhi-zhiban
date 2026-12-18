/*
 * mqtt_handle.c - local replacement for the vendor "mqtt_handle" app.
 *
 * Keeps the original /usr/lib/wechat.so UI untouched while replacing the dead
 * vendor MQTT/HTTP backend with a local LAN backend:
 *   - service commands from wechat.so's libmqtt_handle_api (0x283/0x284/0x285/0x295)
 *     record AMR into /mnt/udisk/wechat/original/voice and notify the original UI
 *     with the same 0x26C/0x26D/0x26E system messages the original app used.
 *   - a small HTTP server on :8095 serves a chat page and lets a phone/PC send
 *     text or AMR voice messages into /mnt/udisk/wechat/original/* and triggers
 *     the original media_navi_update() refresh message (0x154 path).
 *
 * Build: static? no - dynamic ARM uClibc, same approach as sair.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <pthread.h>
#include <dirent.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/* ---- platform API (resolved from device libs at runtime) ---- */
#define MSG_SIZE 0x450
#define APP_RUNNING_LIST_SIZE 0x1410

typedef struct {
    int cmd;
    int seq;
    int client_fd;
    int payload_size;
    char payload[0];
} srv_req_header_t;

extern int applib_init(int argc, char **argv);
extern int register_srv_dispatcher(void (*cb)(void *req, int *resp));
extern int register_sys_dispatcher(void (*cb)(void *msg));
extern int get_msg(void *msg);
extern void dispatch_msg(void *msg);
extern int broadcast_msg(void *msg);
extern int send_async_msg(const char *name, void *msg);
extern void exit_msg_loop(void);

extern void *audio_recorder_open(void *cfg);
extern int audio_recorder_close(void *h);
extern int audio_recorder_start(void *h);
extern int audio_recorder_stop(void *h);
extern int audio_recorder_set_file(void *h, const char *path);
extern int audio_recorder_set_maxduration(void *h, uint64_t ms);

extern int media_navi_update(const char *path, int a, int b);

#define WX_ROOT       "/mnt/udisk/wechat"
#define WX_TEXT_DIR   WX_ROOT "/original/text"
#define WX_VOICE_DIR  WX_ROOT "/original/voice"
#define WX_PHOTO_DIR  WX_ROOT "/original/photo"
#define WX_VIDEO_DIR  WX_ROOT "/original/video"
#define WX_ACCOUNT_DIR WX_ROOT "/account"
#define WX_TMP_AMR    WX_VOICE_DIR "/tmp.amr_tmp"
#define WX_INDEX_HTML "/var/upgrade/wxbridge/index.html"
#define WX_LOG_PATH   "/var/upgrade/wxbridge.log"
#define HTTP_PORT     8095

#define CMD_REC_START   0x283
#define CMD_REC_STOP    0x284
#define CMD_VOICE_RESEND 0x285
#define CMD_REC_CANCEL  0x295

#define MSG_MH_VOICE_SEND_OK     0x26C
#define MSG_MH_VOICE_SEND_FAILED 0x26D
#define MSG_MH_VOICE_TOO_SHORT   0x26E

static volatile int g_running = 1;
static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_wx_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_rec_handle = NULL;
static int g_recording = 0;
static uint64_t g_rec_start_ms = 0;

/* 多机微聊：消息版本号 + 长轮询通知 + 并发连接控制 */
static pthread_mutex_t g_msg_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_msg_cond = PTHREAD_COND_INITIALIZER;
static unsigned long g_msg_ver = 1;
static volatile int g_active_http = 0;
#define WX_MAX_HTTP_CONNS 6
#define WX_MAX_MSG_ITEMS 128
#define WX_MSG_OUT_BUF (192 * 1024)
#define WX_ADMIN_PASS_PATH "/var/upgrade/wxbridge/admin_pass"

static void lc_notify(void);

static void notify_messages_changed(void)
{
    pthread_mutex_lock(&g_msg_mutex);
    g_msg_ver++;
    pthread_cond_broadcast(&g_msg_cond);
    pthread_mutex_unlock(&g_msg_mutex);
    lc_notify();
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void wx_log(const char *fmt, ...)
{
    char line[512];
    int n = 0;
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    n += snprintf(line + n, sizeof(line) - n, "[%04d-%02d-%02d %02d:%02d:%02d] ",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    int len = (int)strlen(line);
    if (len > 0 && line[len - 1] != '\n' && len < (int)sizeof(line) - 1) {
        line[len++] = '\n';
        line[len] = '\0';
    }
    int fd = open(WX_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > 65536) {
            close(fd);
            fd = open(WX_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) {
                const char *m = "=== wxbridge log rotated ===\n";
                ssize_t w = write(fd, m, strlen(m));
                (void)w;
            }
        }
        if (fd >= 0) {
            ssize_t w = write(fd, line, len);
            (void)w;
            close(fd);
        }
    }
}

static int mkdir_p(const char *path)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
    return 0;
}

static void mk_ts_ms(char *out, size_t outsz)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tmv;
    localtime_r(&tv.tv_sec, &tmv);
    snprintf(out, outsz, "%04d%02d%02d%02d%02d%02d%03d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(tv.tv_usec / 1000));
}


/* ASCII-only replacements for ctype.h (device uClibc 0.9.33 lacks __ctype_b_loc) */
static int my_isdigit(int c) { return c >= '0' && c <= '9'; }
static int my_isxdigit(int c) { return my_isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int my_isalnum(int c) { return my_isdigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= 0x80); }
static int my_tolower(int c) { return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c; }

static void sanitize_account(const char *in, char *out, size_t outsz)
{
    if (!in || !in[0]) {
        snprintf(out, outsz, "family");
        return;
    }
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && n + 1 < outsz; p++) {
        unsigned char c = *p;
        if (my_isalnum(c) || c == '-' || c == '_' || c >= 0x80)
            out[n++] = (char)c;
        else
            out[n++] = '_';
    }
    out[n] = '\0';
    if (!n)
        snprintf(out, outsz, "family");
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); return -1; }
    char buf[4096];
    ssize_t n;
    int rc = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { rc = -1; break; }
            off += w;
        }
        if (rc) break;
    }
    if (n < 0) rc = -1;
    if (rc == 0) fsync(out);
    close(in);
    close(out);
    return rc;
}

static void notify_wechat_path(int msg_type, const char *path)
{
    char buf[MSG_SIZE];
    memset(buf, 0, sizeof(buf));
    *(int *)buf = msg_type;
    if (path)
        strncpy(buf + 4, path, sizeof(buf) - 6);
    broadcast_msg(buf);
}

/* ---------------- AMR recording (wechat.so -> service cmds) ---------------- */

static int rec_start_locked(const char *unused_path)
{
    (void)unused_path;
    if (g_recording && g_rec_handle) {
        /* close previous unfinished recording */
        audio_recorder_stop(g_rec_handle);
        audio_recorder_close(g_rec_handle);
        g_rec_handle = NULL;
        g_recording = 0;
    }
    mkdir_p(WX_VOICE_DIR);
    unlink(WX_TMP_AMR);

    /* Same config bytes used by the original vendor mqtt_handle:
     * {0x10000, 0, 1, 0, 0, 8000, 128000, 0, 0} */
    int32_t cfg[9];
    memset(cfg, 0, sizeof(cfg));
    cfg[0] = 0x10000;
    cfg[1] = 0;
    cfg[2] = 1;
    cfg[5] = 0x1f40;
    cfg[6] = 0x1f400;

    g_rec_handle = audio_recorder_open(cfg);
    if (!g_rec_handle) {
        wx_log("rec_start: audio_recorder_open failed errno=%d", errno);
        notify_wechat_path(MSG_MH_VOICE_SEND_FAILED, "");
        return -1;
    }
    if (audio_recorder_set_file(g_rec_handle, WX_TMP_AMR) != 0) {
        wx_log("rec_start: audio_recorder_set_file failed errno=%d", errno);
        audio_recorder_close(g_rec_handle);
        g_rec_handle = NULL;
        notify_wechat_path(MSG_MH_VOICE_SEND_FAILED, "");
        return -1;
    }
    audio_recorder_set_maxduration(g_rec_handle, 60000);
    int r = audio_recorder_start(g_rec_handle);
    if (r < 0) {
        wx_log("rec_start: audio_recorder_start failed r=%d errno=%d", r, errno);
        audio_recorder_close(g_rec_handle);
        g_rec_handle = NULL;
        notify_wechat_path(MSG_MH_VOICE_SEND_FAILED, "");
        return -1;
    }
    g_recording = 1;
    g_rec_start_ms = now_ms();
    wx_log("rec_start ok");
    return 0;
}

static void finish_recording_locked(int is_cancel)
{
    if (!g_rec_handle) {
        g_recording = 0;
        return;
    }
    if (g_recording) {
        audio_recorder_stop(g_rec_handle);
        g_recording = 0;
    }
    audio_recorder_close(g_rec_handle);
    g_rec_handle = NULL;

    if (is_cancel) {
        unlink(WX_TMP_AMR);
        wx_log("rec_cancel");
        return;
    }

    struct stat st;
    if (stat(WX_TMP_AMR, &st) != 0 || st.st_size < 200) {
        wx_log("rec_stop: too short or missing (size=%ld)", stat(WX_TMP_AMR, &st) == 0 ? (long)st.st_size : -1L);
        unlink(WX_TMP_AMR);
        notify_wechat_path(MSG_MH_VOICE_TOO_SHORT, "");
        return;
    }

    char ts[32], final_path[300];
    mk_ts_ms(ts, sizeof(ts));
    snprintf(final_path, sizeof(final_path), WX_VOICE_DIR "/%s.amr", ts);
    int tries = 0;
    while (file_exists(final_path) && tries++ < 20) {
        usleep(2000);
        mk_ts_ms(ts, sizeof(ts));
        snprintf(final_path, sizeof(final_path), WX_VOICE_DIR "/%s.amr", ts);
    }
    if (rename(WX_TMP_AMR, final_path) != 0) {
        wx_log("rec_stop: rename failed errno=%d", errno);
        unlink(WX_TMP_AMR);
        notify_wechat_path(MSG_MH_VOICE_SEND_FAILED, "");
        return;
    }
    int fd = open(final_path, O_RDONLY);
    if (fd >= 0) { fsync(fd); close(fd); }
    wx_log("rec_stop ok file=%s size=%ld", final_path, (long)st.st_size);
    notify_wechat_path(MSG_MH_VOICE_SEND_OK, final_path);
    notify_messages_changed();
}

static void rec_resend(const char *path)
{
    if (!path || !path[0]) return;
    if (!file_exists(path)) {
        notify_wechat_path(MSG_MH_VOICE_SEND_FAILED, path);
        return;
    }
    /* If path is an old .amr_failed, rename to new timestamp .amr and notify success. */
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char dest[300] = "";
    if (strstr(base, ".amr_failed") || !strstr(base, ".amr")) {
        char ts[32];
        mk_ts_ms(ts, sizeof(ts));
        snprintf(dest, sizeof(dest), WX_VOICE_DIR "/%s.amr", ts);
        if (rename(path, dest) != 0) {
            if (copy_file(path, dest) != 0) {
                notify_wechat_path(MSG_MH_VOICE_SEND_FAILED, path);
                return;
            }
            unlink(path);
        }
        notify_wechat_path(MSG_MH_VOICE_SEND_OK, dest);
        wx_log("rec_resend ok -> %s", dest);
        notify_messages_changed();
    } else {
        notify_wechat_path(MSG_MH_VOICE_SEND_OK, path);
    }
}

/* ---------------- local message creation + refresh ---------------- */

static int make_text_message(const char *account_in, const char *text, char *out_path, size_t outsz)
{
    if (!text) return -1;
    char account[48];
    sanitize_account(account_in, account, sizeof(account));
    char ts[32];
    mkdir_p(WX_TEXT_DIR);
    char path[320];
    int tries = 0;
    do {
        mk_ts_ms(ts, sizeof(ts));
        snprintf(path, sizeof(path), WX_TEXT_DIR "/%s_%s.txt_new", ts, account);
        if (!file_exists(path)) break;
        usleep(3000);
    } while (tries++ < 20);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    size_t len = strlen(text);
    ssize_t w = write(fd, text, len);
    fsync(fd);
    close(fd);
    if (w != (ssize_t)len) { unlink(path); return -1; }
    if (out_path) snprintf(out_path, outsz, "%s", path);
    wx_log("text msg -> %s (%u bytes)", path, (unsigned)len);
    pthread_mutex_lock(&g_wx_lock);
    media_navi_update(path, 1, 0);
    pthread_mutex_unlock(&g_wx_lock);
    notify_messages_changed();
    return 0;
}

static int make_voice_message(const char *account_in, const char *bytes, size_t len, char *out_path, size_t outsz)
{
    if (!bytes || len < 6 || len > 512 * 1024) return -1;
    char account[48];
    sanitize_account(account_in, account, sizeof(account));
    char ts[32];
    mkdir_p(WX_VOICE_DIR);
    char path[320];
    int tries = 0;
    do {
        mk_ts_ms(ts, sizeof(ts));
        snprintf(path, sizeof(path), WX_VOICE_DIR "/%s_%s.amr_new", ts, account);
        if (!file_exists(path)) break;
        usleep(3000);
    } while (tries++ < 20);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    ssize_t w = write(fd, bytes, len);
    fsync(fd);
    close(fd);
    if (w != (ssize_t)len) { unlink(path); return -1; }
    if (out_path) snprintf(out_path, outsz, "%s", path);
    wx_log("voice msg -> %s (%u bytes)", path, (unsigned)len);
    pthread_mutex_lock(&g_wx_lock);
    media_navi_update(path, 1, 0);
    pthread_mutex_unlock(&g_wx_lock);
    notify_messages_changed();
    return 0;
}

/* ---------------- service command callback ---------------- */

static void proc_srv_msg(void *req_ptr, int *resp_result)
{
    srv_req_header_t *hdr = (srv_req_header_t *)req_ptr;
    if (!hdr) return;
    if (resp_result) *resp_result = 1;
    char payload[4096];
    int plen = hdr->payload_size;
    if (plen < 0) plen = 0;
    if (plen > (int)sizeof(payload) - 1) plen = (int)sizeof(payload) - 1;
    if (plen > 0 && hdr->payload)
        memcpy(payload, hdr->payload, (size_t)plen);
    payload[plen] = '\0';

    switch (hdr->cmd) {
    case CMD_REC_START:
        pthread_mutex_lock(&g_rec_lock);
        rec_start_locked(payload);
        pthread_mutex_unlock(&g_rec_lock);
        break;
    case CMD_REC_STOP:
        pthread_mutex_lock(&g_rec_lock);
        finish_recording_locked(0);
        pthread_mutex_unlock(&g_rec_lock);
        break;
    case CMD_REC_CANCEL:
        pthread_mutex_lock(&g_rec_lock);
        finish_recording_locked(1);
        pthread_mutex_unlock(&g_rec_lock);
        break;
    case CMD_VOICE_RESEND:
        rec_resend(payload);
        break;
    case 0x7101: { /* custom: text send: account[32] + text[] */
        char account[32];
        char text[2048];
        if (plen >= 33) {
            memcpy(account, payload, 32);
            account[31] = '\0';
            int tlen = plen - 32;
            if (tlen > (int)sizeof(text) - 1) tlen = (int)sizeof(text) - 1;
            memcpy(text, payload + 32, (size_t)tlen);
            text[tlen] = '\0';
            make_text_message(account, text, NULL, 0);
        }
        break;
    }
    case 0x7102: { /* custom: notify a file already placed in wechat dirs */
        if (plen > 0) {
            pthread_mutex_lock(&g_wx_lock);
            media_navi_update(payload, 1, 0);
            pthread_mutex_unlock(&g_wx_lock);
            notify_messages_changed();
        }
        break;
    }
    default:
        /* respond success for other appliations' smqtt commands (music etc.) */
        break;
    }
}

static void proc_sys_msg(void *msg_ptr)
{
    int *msg = (int *)msg_ptr;
    if (!msg) return;
    if (msg[0] == 0x1) { /* MSG_APP_QUIT */
        g_running = 0;
    }
}

/* ---------------- watchdog feed ---------------- */

static void *watchdog_thread(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "wx_wd");
    void *shm = MAP_FAILED;
    int fd = -1;
    for (int tries = 0; tries < 60 && g_running; tries++) {
        if (fd < 0) {
            fd = shm_open("app_running_list", O_RDWR, 0);
            if (fd >= 0)
                shm = mmap(NULL, APP_RUNNING_LIST_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        }
        if (shm != MAP_FAILED) {
            int mypid = getpid();
            unsigned char *data = (unsigned char *)shm;
            unsigned char *found = NULL;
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
                uint64_t expire = now_ms() + 60000;
                memcpy(found + 0x70, &expire, 8);
                __sync_synchronize();
            }
        }
        sleep(10);
    }
    if (shm != MAP_FAILED) munmap(shm, APP_RUNNING_LIST_SIZE);
    if (fd >= 0) close(fd);
    return NULL;
}

/* ---------------- embedded HTTP server for phone/PC chat ---------------- */

static int ends_with(const char *s, const char *suf)
{
    size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && strcmp(s + ls - lf, suf) == 0;
}

static void json_escape_append(char *out, size_t outsz, size_t *pos, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (*pos + 8 >= outsz) break;
        if (c == '"' || c == '\\') { out[(*pos)++] = '\\'; out[(*pos)++] = (char)c; }
        else if (c == '\n') { out[(*pos)++] = '\\'; out[(*pos)++] = 'n'; }
        else if (c == '\r') { out[(*pos)++] = '\\'; out[(*pos)++] = 'r'; }
        else if (c == '\t') { out[(*pos)++] = '\\'; out[(*pos)++] = 't'; }
        else if (c < 0x20) { *pos += (size_t)snprintf(out + *pos, outsz - *pos, "\\u%04x", c); }
        else out[(*pos)++] = (char)c;
    }
}

typedef struct {
    char type[8];      /* text / voice */
    char dir[4];       /* in / out */
    char ext[16];
    char name[128];
    char ts[24];
    char account[48];
    int failed;
    long size;
} wx_item_t;

static int item_cmp(const void *a, const void *b)
{
    const wx_item_t *ia = (const wx_item_t *)a;
    const wx_item_t *ib = (const wx_item_t *)b;
    int c = strcmp(ia->ts, ib->ts);
    if (c) return c;
    return strcmp(ia->name, ib->name);
}

static int scan_dir_items(const char *dirpath, const char *type, wx_item_t *items, int max_items, int count)
{
    DIR *d = opendir(dirpath);
    if (!d) return count;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && count < max_items) {
        const char *n = de->d_name;
        if (n[0] == '.') continue;
        int ok = 0;
        const char *ext = "";
        if (strcmp(type, "text") == 0) {
            if (ends_with(n, ".txt_new")) { ok = 1; ext = ".txt_new"; }
            else if (ends_with(n, ".txt")) { ok = 1; ext = ".txt"; }
        } else if (strcmp(type, "voice") == 0) {
            if (ends_with(n, ".amr_new")) { ok = 1; ext = ".amr_new"; }
            else if (ends_with(n, ".amr_failed")) { ok = 1; ext = ".amr_failed"; }
            else if (ends_with(n, ".amr")) { ok = 1; ext = ".amr"; }
        } else if (strcmp(type, "photo") == 0) {
            if (ends_with(n, ".jpg_new") || ends_with(n, ".jpg")) { ok = 1; ext = ends_with(n, ".jpg_new") ? ".jpg_new" : ".jpg"; }
        } else if (strcmp(type, "video") == 0) {
            if (ends_with(n, ".mp4_new") || ends_with(n, ".mp4")) { ok = 1; ext = ends_with(n, ".mp4_new") ? ".mp4_new" : ".mp4"; }
        }
        if (!ok) continue;
        wx_item_t *it = &items[count];
        memset(it, 0, sizeof(*it));
        snprintf(it->type, sizeof(it->type), "%s", type);
        snprintf(it->ext, sizeof(it->ext), "%s", ext);
        snprintf(it->name, sizeof(it->name), "%s", n);
        char full[384];
        snprintf(full, sizeof(full), "%s/%s", dirpath, n);
        struct stat st;
        if (stat(full, &st) == 0) it->size = (long)st.st_size;
        it->failed = ends_with(n, ".amr_failed");
        /* timestamp = leading digits (up to 17) */
        int ti = 0;
        while (ti < 17 && my_isdigit((unsigned char)n[ti])) { it->ts[ti] = n[ti]; ti++; }
        it->ts[ti] = '\0';
        const char *dot0 = strchr(n, '.');
        const char *us = strchr(n, '_');
        if (us && (!dot0 || us < dot0)) {
            snprintf(it->dir, sizeof(it->dir), "in");
            snprintf(it->account, sizeof(it->account), "%.*s", (int)sizeof(it->account) - 1, us + 1);
            char *dot = strchr(it->account, '.');
            if (dot) *dot = '\0';
        } else {
            /* outgoing files have no sender: timestamp.amr / timestamp.amr_failed */
            snprintf(it->dir, sizeof(it->dir), "out");
            snprintf(it->account, sizeof(it->account), "me");
        }
        count++;
    }
    closedir(d);
    return count;
}

static int read_small_file(const char *path, char *buf, size_t bufsz)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, bufsz - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    return (int)n;
}

static void http_send(int fd, int code, const char *ctype, const char *body, size_t len)
{
    char hdr[512];
    const char *reason = "Error";
    if (code == 200) reason = "OK";
    else if (code == 400) reason = "Bad Request";
    else if (code == 403) reason = "Forbidden";
    else if (code == 404) reason = "Not Found";
    else if (code == 503) reason = "Service Unavailable";
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     code, reason, ctype, (unsigned)len);
    if (send(fd, hdr, (size_t)n, 0) < 0) return;
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, body + off, len - off, 0);
        if (w <= 0) break;
        off += (size_t)w;
    }
}

static void url_decode(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < outsz; p++) {
        if (*p == '%' && my_isxdigit((unsigned char)p[1]) && my_isxdigit((unsigned char)p[2])) {
            int hi = my_isdigit((unsigned char)p[1]) ? p[1] - '0' : (my_tolower((unsigned char)p[1]) - 'a' + 10);
            int lo = my_isdigit((unsigned char)p[2]) ? p[2] - '0' : (my_tolower((unsigned char)p[2]) - 'a' + 10);
            out[o++] = (char)((hi << 4) | lo);
            p += 2;
        } else if (*p == '+') {
            out[o++] = ' ';
        } else {
            out[o++] = *p;
        }
    }
    out[o] = '\0';
}

static int query_param(const char *query, const char *key, char *out, size_t outsz)
{
    out[0] = '\0';
    if (!query || !query[0]) return -1;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *amp = strchr(v, '&');
            size_t len = amp ? (size_t)(amp - v) : strlen(v);
            char tmp[256];
            if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
            memcpy(tmp, v, len);
            tmp[len] = '\0';
            url_decode(tmp, out, outsz);
            return 0;
        }
        p = strchr(p, '&');
        if (!p) break;
        p++;
    }
    return -1;
}

static void get_admin_pass(char *out, size_t outsz)
{
    out[0] = '\0';
    int fd = open(WX_ADMIN_PASS_PATH, O_RDONLY);
    if (fd >= 0) {
        char buf[128];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            buf[n] = '\0';
            char *s = buf;
            while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
            int len = (int)strlen(s);
            while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n'))
                s[--len] = '\0';
            if (len > 0) snprintf(out, outsz, "%s", s);
        }
    }
    if (!out[0]) snprintf(out, outsz, "1234");
}

/* ---------------- 多智伴同步（连接小智控制台局域网微聊中心） ---------------- */
#define WX_LC_CONF_PATH    "/var/upgrade/wxbridge/lanchat.conf"
#define WX_LC_STATE_PATH   "/var/upgrade/wxbridge/lanchat_state.conf"
#define WX_LC_DEVICE_PATH  "/var/upgrade/wxbridge/device_id"
#define WX_LC_KNOWN_MAX    256
#define WX_LC_KNOWN_LEN    192

static pthread_mutex_t g_lc_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_lc_cond = PTHREAD_COND_INITIALIZER;
static char g_lc_server[192] = "";
static char g_lc_name[64] = "";
static int g_lc_enabled = 0;
static char g_lc_device_id[80] = "";
static unsigned long g_lc_cursor = 0;
static int g_lc_baseline = 0;
static char g_lc_known[WX_LC_KNOWN_MAX][WX_LC_KNOWN_LEN];
static int g_lc_known_count = 0;
static int g_lc_connected = 0;
static char g_lc_last_error[128] = "";
static char g_lc_last_sync[32] = "";

static void lc_trim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    int n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

static void lc_notify(void)
{
    pthread_mutex_lock(&g_lc_mutex);
    pthread_cond_broadcast(&g_lc_cond);
    pthread_mutex_unlock(&g_lc_mutex);
}

static size_t lc_b64_enc(const unsigned char *in, size_t len, char *out, size_t outsz)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    if (!out || outsz < 4) return 0;
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        if (i + 1 < len) v |= (unsigned)in[i + 1] << 8;
        if (i + 2 < len) v |= (unsigned)in[i + 2];
        int n = (i + 2 < len) ? 4 : ((i + 1 < len) ? 3 : 2);
        if (o + 4 >= outsz) break;
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = (n >= 3) ? tab[(v >> 6) & 63] : '=';
        out[o++] = (n >= 4) ? tab[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}

static int lc_b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int lc_b64_dec(const char *in, size_t inlen, unsigned char *out, size_t outsz, size_t *outlen)
{
    size_t o = 0;
    unsigned buf = 0;
    int bits = 0;
    if (outlen) *outlen = 0;
    if (!in) return -1;
    for (size_t i = 0; i < inlen; i++) {
        int c = (unsigned char)in[i];
        if (c == '=') break;
        if (c == '\r' || c == '\n' || c == ' ') continue;
        int v = lc_b64_val(c);
        if (v < 0) continue;
        buf = (buf << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out && o < outsz) out[o++] = (unsigned char)((buf >> bits) & 0xff);
        }
    }
    if (outlen) *outlen = o;
    return 0;
}

static void lc_url_encode(const char *in, char *out, size_t outsz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    if (!out || outsz == 0) return;
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && o + 4 < outsz; p++) {
        unsigned char c = *p;
        int unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                         (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = '\0';
}

static int lc_known_find_locked(const char *rel)
{
    for (int i = 0; i < g_lc_known_count; i++) {
        if (strcmp(g_lc_known[i], rel) == 0) return 1;
    }
    return 0;
}

static void lc_known_add_locked(const char *rel)
{
    if (!rel || !rel[0]) return;
    if (lc_known_find_locked(rel)) return;
    if (g_lc_known_count >= WX_LC_KNOWN_MAX) {
        memmove(g_lc_known[0], g_lc_known[1], sizeof(g_lc_known[0]) * (WX_LC_KNOWN_MAX - 1));
        g_lc_known_count = WX_LC_KNOWN_MAX - 1;
    }
    snprintf(g_lc_known[g_lc_known_count], WX_LC_KNOWN_LEN, "%s", rel);
    g_lc_known_count++;
}

static void lc_save_state_locked(void)
{
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", WX_LC_STATE_PATH);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp, "cursor=%lu\nbaseline=%d\n", g_lc_cursor, g_lc_baseline);
    char b64[320];
    for (int i = 0; i < g_lc_known_count; i++) {
        lc_b64_enc((const unsigned char *)g_lc_known[i], strlen(g_lc_known[i]), b64, sizeof(b64));
        fprintf(fp, "known=%s\n", b64);
    }
    fclose(fp);
    rename(tmp, WX_LC_STATE_PATH);
}

static void lc_load_state_locked(void)
{
    g_lc_cursor = 0;
    g_lc_baseline = 0;
    g_lc_known_count = 0;
    FILE *fp = fopen(WX_LC_STATE_PATH, "r");
    if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        lc_trim(line);
        if (strncmp(line, "cursor=", 7) == 0) g_lc_cursor = strtoul(line + 7, NULL, 10);
        else if (strncmp(line, "baseline=", 9) == 0) g_lc_baseline = atoi(line + 9);
        else if (strncmp(line, "known=", 6) == 0 && g_lc_known_count < WX_LC_KNOWN_MAX) {
            unsigned char dec[WX_LC_KNOWN_LEN];
            size_t dl = 0;
            lc_b64_dec(line + 6, strlen(line + 6), dec, sizeof(dec) - 1, &dl);
            if (dl > 0) {
                dec[dl] = '\0';
                snprintf(g_lc_known[g_lc_known_count], WX_LC_KNOWN_LEN, "%s", (char *)dec);
                g_lc_known_count++;
            }
        }
    }
    fclose(fp);
}

static void lc_save_conf_locked(void)
{
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", WX_LC_CONF_PATH);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp, "server=%s\nname=%s\nenabled=%d\n", g_lc_server, g_lc_name, g_lc_enabled);
    fclose(fp);
    rename(tmp, WX_LC_CONF_PATH);
}

static void lc_ensure_device_id(void)
{
    FILE *fp = fopen(WX_LC_DEVICE_PATH, "r");
    if (fp) {
        if (fgets(g_lc_device_id, sizeof(g_lc_device_id), fp)) {
            lc_trim(g_lc_device_id);
        }
        fclose(fp);
    }
    int ok = g_lc_device_id[0] != '\0';
    for (int i = 0; ok && g_lc_device_id[i]; i++) {
        unsigned char c = (unsigned char)g_lc_device_id[i];
        if (!(my_isalnum(c) || c == '-' || c == '_')) ok = 0;
    }
    if (ok) return;
    char mac[64] = "";
    FILE *mf = fopen("/sys/class/net/wlan0/address", "r");
    if (mf) {
        if (fgets(mac, sizeof(mac), mf)) {
            lc_trim(mac);
            int o = 0;
            char clean[48];
            for (int i = 0; mac[i] && o < (int)sizeof(clean) - 1; i++) {
                if (mac[i] != ':') clean[o++] = my_tolower((unsigned char)mac[i]);
            }
            clean[o] = '\0';
            if (o >= 6) snprintf(g_lc_device_id, sizeof(g_lc_device_id), "sp-%s", clean);
        }
        fclose(mf);
    }
    if (!g_lc_device_id[0]) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        snprintf(g_lc_device_id, sizeof(g_lc_device_id), "sp-%08lx%04x",
                 (unsigned long)tv.tv_sec, (unsigned)(getpid() & 0xffff));
    }
    fp = fopen(WX_LC_DEVICE_PATH, "w");
    if (fp) {
        fprintf(fp, "%s\n", g_lc_device_id);
        fclose(fp);
    }
}

static void lc_load_conf_locked(void)
{
    g_lc_server[0] = '\0';
    g_lc_name[0] = '\0';
    g_lc_enabled = 0;
    FILE *fp = fopen(WX_LC_CONF_PATH, "r");
    if (fp) {
        char line[512];
        while (fgets(line, sizeof(line), fp)) {
            lc_trim(line);
            if (strncmp(line, "server=", 7) == 0) snprintf(g_lc_server, sizeof(g_lc_server), "%s", line + 7);
            else if (strncmp(line, "name=", 5) == 0) snprintf(g_lc_name, sizeof(g_lc_name), "%s", line + 5);
            else if (strncmp(line, "enabled=", 8) == 0) g_lc_enabled = atoi(line + 8) ? 1 : 0;
        }
        fclose(fp);
    }
    if (!g_lc_name[0]) {
        const char *tail = g_lc_device_id;
        size_t len = strlen(g_lc_device_id);
        if (len > 4) tail = g_lc_device_id + len - 4;
        snprintf(g_lc_name, sizeof(g_lc_name), "智伴-%s", tail);
    }
    if (!g_lc_server[0]) g_lc_enabled = 0;
}

static int lc_parse_server(const char *url, char *host, size_t hostsz, int *port)
{
    if (!url || strncmp(url, "http://", 7) != 0) return -1;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    size_t len = slash ? (size_t)(slash - p) : strlen(p);
    const char *colon = memchr(p, ':', len);
    *port = 80;
    size_t hlen = len;
    if (colon) {
        hlen = (size_t)(colon - p);
        *port = atoi(colon + 1);
        if (*port <= 0 || *port > 65535) *port = 80;
    }
    if (hlen == 0 || hlen >= hostsz) return -1;
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    return 0;
}

static int lc_connect_host(const char *host, int port)
{
    struct hostent *he = gethostbyname(host);
    if (!he || !he->h_addr_list || !he->h_addr_list[0]) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    memcpy(&addr.sin_addr, he->h_addr_list[0], sizeof(addr.sin_addr));
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc != 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {4, 0};
        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0) {
            close(fd);
            return -1;
        }
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) {
            close(fd);
            return -1;
        }
    }
    if (fl >= 0) fcntl(fd, F_SETFL, fl);
    struct timeval rtv = {4, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
    return fd;
}

static int lc_http_request(const char *server, const char *method, const char *path,
                           const char *ctype, const unsigned char *body, size_t blen,
                           unsigned char **out_body, size_t *out_len)
{
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;
    char host[128];
    int port = 80;
    if (lc_parse_server(server, host, sizeof(host), &port) != 0) return -1;
    int fd = lc_connect_host(host, port);
    if (fd < 0) return -1;
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
                        "Content-Type: %s\r\nContent-Length: %u\r\n\r\n",
                        method, path, host, ctype ? ctype : "application/octet-stream",
                        (unsigned)blen);
    if (hlen <= 0 || hlen >= (int)sizeof(hdr)) { close(fd); return -1; }
    size_t sent = 0;
    while (sent < (size_t)hlen) {
        ssize_t w = send(fd, hdr + sent, (size_t)hlen - sent, 0);
        if (w <= 0) { close(fd); return -1; }
        sent += (size_t)w;
    }
    sent = 0;
    while (body && sent < blen) {
        ssize_t w = send(fd, body + sent, blen - sent, 0);
        if (w <= 0) { close(fd); return -1; }
        sent += (size_t)w;
    }
    size_t cap = 8192, len = 0;
    unsigned char *buf = (unsigned char *)malloc(cap + 1);
    if (!buf) { close(fd); return -1; }
    for (;;) {
        if (len + 4096 + 1 > cap) {
            if (cap >= 2 * 1024 * 1024) break;
            size_t ncap = cap * 2;
            unsigned char *nb = (unsigned char *)realloc(buf, ncap + 1);
            if (!nb) break;
            buf = nb;
            cap = ncap;
        }
        ssize_t n = recv(fd, buf + len, 4096, 0);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(fd);
    buf[len] = '\0';
    unsigned char *hend = (unsigned char *)strstr((char *)buf, "\r\n\r\n");
    if (!hend) { free(buf); return -1; }
    int status = -1;
    if (strncmp((char *)buf, "HTTP/", 5) == 0) {
        char *sp = strchr((char *)buf, ' ');
        if (sp) status = atoi(sp + 1);
    }
    size_t hdrop = (size_t)(hend + 4 - buf);
    size_t blen_out = len > hdrop ? len - hdrop : 0;
    if (out_body) {
        unsigned char *b = (unsigned char *)malloc(blen_out + 1);
        if (!b) { free(buf); return -1; }
        if (blen_out) memcpy(b, buf + hdrop, blen_out);
        b[blen_out] = '\0';
        *out_body = b;
    }
    if (out_len) *out_len = blen_out;
    free(buf);
    return status;
}

static void lc_rel_for(const char *type, const char *name, char *rel, size_t relsz)
{
    snprintf(rel, relsz, "%s/%s", type, name);
}

static void lc_baseline_dir_locked(const char *dirpath, const char *type)
{
    DIR *d = opendir(dirpath);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *n = de->d_name;
        if (n[0] == '.') continue;
        char rel[WX_LC_KNOWN_LEN];
        lc_rel_for(type, n, rel, sizeof(rel));
        lc_known_add_locked(rel);
    }
    closedir(d);
}

static int lc_write_remote_file(const char *dir, const char *type, const char *sender,
                                const char *ext, const unsigned char *data, size_t len,
                                char *rel_out, size_t rel_sz)
{
    mkdir_p(dir);
    char acct[48];
    sanitize_account(sender, acct, sizeof(acct));
    char name[180] = "";
    for (int tries = 0; tries < 30; tries++) {
        char ts[32];
        mk_ts_ms(ts, sizeof(ts));
        snprintf(name, sizeof(name), "%s_%s.%s", ts, acct, ext);
        char full[384];
        snprintf(full, sizeof(full), "%s/%s", dir, name);
        int fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            size_t off = 0;
            int fail = 0;
            while (off < len) {
                ssize_t w = write(fd, data + off, len - off);
                if (w <= 0) { fail = 1; break; }
                off += (size_t)w;
            }
            fsync(fd);
            close(fd);
            if (fail) { unlink(full); return -1; }
            if (rel_out && rel_sz) lc_rel_for(type, name, rel_out, rel_sz);
            pthread_mutex_lock(&g_wx_lock);
            media_navi_update(full, 1, 0);
            pthread_mutex_unlock(&g_wx_lock);
            notify_messages_changed();
            wx_log("lanchat recv %s/%s (%u bytes)", type, name, (unsigned)len);
            return 0;
        }
        usleep(3000);
    }
    return -1;
}

static void lc_sender_from_local_file(const char *name, const char *default_name, char *out, size_t outsz)
{
    char base[200];
    snprintf(base, sizeof(base), "%s", name);
    char *dot = strrchr(base, '.');
    if (dot) *dot = '\0';
    char *us = strchr(base, '_');
    if (us && us[1] && strcmp(us + 1, "me") != 0 && strcmp(us + 1, "family") != 0) {
        snprintf(out, outsz, "%s", us + 1);
    } else {
        snprintf(out, outsz, "%s", default_name);
    }
}

static int lc_pull_once(const char *server, const char *dev_id)
{
    char path[512];
    pthread_mutex_lock(&g_lc_mutex);
    unsigned long cursor = g_lc_cursor;
    pthread_mutex_unlock(&g_lc_mutex);
    char enc_dev[160];
    lc_url_encode(dev_id, enc_dev, sizeof(enc_dev));
    snprintf(path, sizeof(path), "/api/lanchat/pull?since=%lu&device=%s", cursor, enc_dev);
    unsigned char *body = NULL;
    size_t blen = 0;
    int st = lc_http_request(server, "GET", path, NULL, NULL, 0, &body, &blen);
    if (st != 200 || !body) {
        if (body) free(body);
        return -1;
    }
    unsigned long server_next = cursor;
    char *p = (char *)body;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        if (*p) {
            if (strncmp(p, "NEXT ", 5) == 0) {
                server_next = strtoul(p + 5, NULL, 10);
            } else {
                char *fields[8];
                int nf = 0;
                char *q = p;
                while (nf < 8) {
                    fields[nf++] = q;
                    char *tab = strchr(q, '\t');
                    if (!tab) break;
                    *tab = '\0';
                    q = tab + 1;
                }
                if (nf >= 8) {
                    unsigned long mid = strtoul(fields[0], NULL, 10);
                    const char *mtype = fields[1];
                    const char *origin = fields[3];
                    if (mid > cursor && strcmp(origin, dev_id) != 0) {
                        unsigned char sender[160], local[256], text[4096];
                        size_t sl = 0, ll = 0, tl = 0;
                        lc_b64_dec(fields[4], strlen(fields[4]), sender, sizeof(sender) - 1, &sl);
                        sender[sl] = '\0';
                        lc_b64_dec(fields[5], strlen(fields[5]), local, sizeof(local) - 1, &ll);
                        local[ll] = '\0';
                        lc_b64_dec(fields[7], strlen(fields[7]), text, sizeof(text) - 1, &tl);
                        text[tl] = '\0';
                        int ok = 0;
                        if (strcmp(mtype, "text") == 0 && tl > 0) {
                            char rel[WX_LC_KNOWN_LEN];
                            if (lc_write_remote_file(WX_TEXT_DIR, "text", (char *)sender, "txt_new",
                                                     text, tl, rel, sizeof(rel)) == 0) {
                                pthread_mutex_lock(&g_lc_mutex);
                                lc_known_add_locked(rel);
                                pthread_mutex_unlock(&g_lc_mutex);
                                ok = 1;
                            }
                        } else if (strcmp(mtype, "voice") == 0) {
                            char fpath[64];
                            snprintf(fpath, sizeof(fpath), "/api/lanchat/file/%lu", mid);
                            unsigned char *vdata = NULL;
                            size_t vlen = 0;
                            int vst = lc_http_request(server, "GET", fpath, NULL, NULL, 0, &vdata, &vlen);
                            if (vst == 200 && vdata && vlen >= 6) {
                                char rel[WX_LC_KNOWN_LEN];
                                if (lc_write_remote_file(WX_VOICE_DIR, "voice", (char *)sender, "amr_new",
                                                         vdata, vlen, rel, sizeof(rel)) == 0) {
                                    pthread_mutex_lock(&g_lc_mutex);
                                    lc_known_add_locked(rel);
                                    pthread_mutex_unlock(&g_lc_mutex);
                                    ok = 1;
                                }
                            }
                            if (vdata) free(vdata);
                        } else {
                            ok = 1;
                        }
                        if (!ok) {
                            free(body);
                            return -1;
                        }
                    }
                    if (mid > cursor) {
                        cursor = mid;
                        pthread_mutex_lock(&g_lc_mutex);
                        if (cursor > g_lc_cursor) g_lc_cursor = cursor;
                        pthread_mutex_unlock(&g_lc_mutex);
                    }
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    pthread_mutex_lock(&g_lc_mutex);
    if (server_next > g_lc_cursor) g_lc_cursor = server_next;
    lc_save_state_locked();
    pthread_mutex_unlock(&g_lc_mutex);
    free(body);
    return 0;
}

static int lc_push_dir(const char *server, const char *dev_id, const char *default_name,
                       const char *dirpath, const char *type)
{
    DIR *d = opendir(dirpath);
    if (!d) return 0;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        const char *n = de->d_name;
        if (n[0] == '.') continue;
        if (strcmp(type, "text") == 0) {
            if (!ends_with(n, ".txt") && !ends_with(n, ".txt_new")) continue;
        } else {
            if (!ends_with(n, ".amr") && !ends_with(n, ".amr_new")) continue;
            if (ends_with(n, ".amr_failed")) continue;
        }
        char rel[WX_LC_KNOWN_LEN];
        lc_rel_for(type, n, rel, sizeof(rel));
        pthread_mutex_lock(&g_lc_mutex);
        int known = lc_known_find_locked(rel);
        pthread_mutex_unlock(&g_lc_mutex);
        if (known) continue;

        char full[384];
        snprintf(full, sizeof(full), "%s/%s", dirpath, n);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_size <= 0 || st.st_size > 512 * 1024) {
            pthread_mutex_lock(&g_lc_mutex);
            lc_known_add_locked(rel);
            pthread_mutex_unlock(&g_lc_mutex);
            continue;
        }
        size_t fsize = (size_t)st.st_size;
        if (strcmp(type, "text") == 0 && fsize > 4000) fsize = 4000;
        unsigned char *data = (unsigned char *)malloc(fsize + 1);
        if (!data) { rc = -1; break; }
        int fd = open(full, O_RDONLY);
        if (fd < 0) { free(data); continue; }
        ssize_t rn = read(fd, data, fsize);
        close(fd);
        if (rn <= 0) { free(data); continue; }
        fsize = (size_t)rn;
        data[fsize] = '\0';
        char sender[96];
        lc_sender_from_local_file(n, default_name, sender, sizeof(sender));
        char ts[32] = "";
        for (int i = 0; i < 17 && n[i]; i++) {
            if (!my_isdigit((unsigned char)n[i])) break;
            ts[i] = n[i];
            ts[i + 1] = '\0';
        }
        if (!ts[0]) mk_ts_ms(ts, sizeof(ts));
        char enc_dev[160], enc_name[256], enc_local[384], enc_ts[64];
        lc_url_encode(dev_id, enc_dev, sizeof(enc_dev));
        lc_url_encode(sender, enc_name, sizeof(enc_name));
        lc_url_encode(rel, enc_local, sizeof(enc_local));
        lc_url_encode(ts, enc_ts, sizeof(enc_ts));
        char path[1024];
        snprintf(path, sizeof(path),
                 "/api/lanchat/send?device=%s&name=%s&type=%s&local=%s&ts=%s",
                 enc_dev, enc_name, type, enc_local, enc_ts);
        unsigned char *rb = NULL;
        size_t rbl = 0;
        int status = lc_http_request(server, "POST", path,
                                     strcmp(type, "text") == 0 ? "text/plain; charset=utf-8" : "audio/amr",
                                     data, fsize, &rb, &rbl);
        free(data);
        if (rb) free(rb);
        if (status != 200) {
            wx_log("lanchat send failed status=%d file=%s", status, rel);
            rc = -1;
            break;
        }
        wx_log("lanchat sent %s (%u bytes)", rel, (unsigned)fsize);
        pthread_mutex_lock(&g_lc_mutex);
        lc_known_add_locked(rel);
        lc_save_state_locked();
        pthread_mutex_unlock(&g_lc_mutex);
    }
    closedir(d);
    return rc;
}

static int lc_sync_once(const char *server, const char *name, const char *dev_id)
{
    pthread_mutex_lock(&g_lc_mutex);
    int baseline = g_lc_baseline;
    if (!baseline) {
        lc_baseline_dir_locked(WX_TEXT_DIR, "text");
        lc_baseline_dir_locked(WX_VOICE_DIR, "voice");
        g_lc_baseline = 1;
        lc_save_state_locked();
    }
    pthread_mutex_unlock(&g_lc_mutex);

    if (lc_pull_once(server, dev_id) != 0) return -1;
    if (lc_push_dir(server, dev_id, name, WX_TEXT_DIR, "text") != 0) return -1;
    if (lc_push_dir(server, dev_id, name, WX_VOICE_DIR, "voice") != 0) return -1;
    return 0;
}

static void *lanchat_thread(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "wx_lanchat");
    for (;;) {
        if (!g_running) break;
        char server[192], name[64], dev_id[80];
        int enabled;
        pthread_mutex_lock(&g_lc_mutex);
        snprintf(server, sizeof(server), "%s", g_lc_server);
        snprintf(name, sizeof(name), "%s", g_lc_name);
        snprintf(dev_id, sizeof(dev_id), "%s", g_lc_device_id);
        enabled = g_lc_enabled;
        pthread_mutex_unlock(&g_lc_mutex);
        if (!enabled || !server[0] || !dev_id[0]) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            pthread_mutex_lock(&g_lc_mutex);
            if (!g_running) { pthread_mutex_unlock(&g_lc_mutex); break; }
            if (g_lc_connected) { g_lc_connected = 0; }
            pthread_cond_timedwait(&g_lc_cond, &g_lc_mutex, &ts);
            pthread_mutex_unlock(&g_lc_mutex);
            continue;
        }
        int rc = lc_sync_once(server, name, dev_id);
        pthread_mutex_lock(&g_lc_mutex);
        g_lc_connected = (rc == 0) ? 1 : 0;
        if (rc == 0) {
            g_lc_last_error[0] = '\0';
            time_t now = time(NULL);
            struct tm tmv;
            gmtime_r(&now, &tmv);
            snprintf(g_lc_last_sync, sizeof(g_lc_last_sync), "%04d-%02d-%02d %02d:%02d:%02d",
                     tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        } else {
            snprintf(g_lc_last_error, sizeof(g_lc_last_error), "sync failed");
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        if (rc == 0) ts.tv_sec += 2;
        else ts.tv_nsec += 1500000000L, ts.tv_sec += 1;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += ts.tv_nsec / 1000000000L; ts.tv_nsec %= 1000000000L; }
        pthread_cond_timedwait(&g_lc_cond, &g_lc_mutex, &ts);
        pthread_mutex_unlock(&g_lc_mutex);
    }
    return NULL;
}

static void lanchat_config_json(char *out, size_t outsz)
{
    size_t pos = 0;
    char esc_server[384] = "", esc_name[192] = "", esc_dev[192] = "", esc_err[320] = "", esc_sync[96] = "";
    pthread_mutex_lock(&g_lc_mutex);
    lc_trim(g_lc_server);
    lc_trim(g_lc_name);
    json_escape_append(esc_server, sizeof(esc_server), &pos, g_lc_server); esc_server[pos] = '\0'; pos = 0;
    json_escape_append(esc_name, sizeof(esc_name), &pos, g_lc_name); esc_name[pos] = '\0'; pos = 0;
    json_escape_append(esc_dev, sizeof(esc_dev), &pos, g_lc_device_id); esc_dev[pos] = '\0'; pos = 0;
    json_escape_append(esc_err, sizeof(esc_err), &pos, g_lc_last_error); esc_err[pos] = '\0'; pos = 0;
    json_escape_append(esc_sync, sizeof(esc_sync), &pos, g_lc_last_sync); esc_sync[pos] = '\0';
    size_t o = 0;
    snprintf(out + o, outsz - o,
             "{\"ok\":true,\"enabled\":%d,\"server\":\"%s\",\"name\":\"%s\","
             "\"device_id\":\"%s\",\"cursor\":%lu,\"connected\":%d,\"last_error\":\"%s\","
             "\"last_sync\":\"%s\",\"known\":%d}",
             g_lc_enabled, esc_server, esc_name, esc_dev, g_lc_cursor,
             g_lc_connected, esc_err, esc_sync, g_lc_known_count);
    pthread_mutex_unlock(&g_lc_mutex);
}

static void lanchat_config_save(const char *body, char *out, size_t outsz)
{
    char server[192] = "", name[64] = "", enabled_s[16] = "";
    query_param(body, "server", server, sizeof(server));
    query_param(body, "name", name, sizeof(name));
    query_param(body, "enabled", enabled_s, sizeof(enabled_s));
    lc_trim(server);
    lc_trim(name);
    for (int i = 0; server[i]; i++) {
        if (server[i] == '\r' || server[i] == '\n' || server[i] == ' ') {
            snprintf(out, outsz, "{\"ok\":false,\"error\":\"server URL contains invalid characters\"}");
            return;
        }
    }
    if (server[0] && strncmp(server, "http://", 7) != 0) {
        snprintf(out, outsz, "{\"ok\":false,\"error\":\"server must start with http:// (e.g. http://192.168.1.77:8095)\"}");
        return;
    }
    if (strlen(server) > 180) {
        snprintf(out, outsz, "{\"ok\":false,\"error\":\"server URL too long\"}");
        return;
    }
    if (name[0]) {
        int o = 0;
        for (int i = 0; name[i] && o < (int)sizeof(name) - 1; i++) {
            unsigned char c = (unsigned char)name[i];
            if (c == '\r' || c == '\n' || c == '\t') continue;
            name[o++] = (char)c;
        }
        name[o] = '\0';
    }
    int enabled = atoi(enabled_s) ? 1 : 0;
    if (!server[0]) enabled = 0;
    pthread_mutex_lock(&g_lc_mutex);
    int changed_server = (strcmp(server, g_lc_server) != 0);
    snprintf(g_lc_server, sizeof(g_lc_server), "%s", server);
    if (name[0]) snprintf(g_lc_name, sizeof(g_lc_name), "%s", name);
    g_lc_enabled = enabled;
    if (!g_lc_name[0]) snprintf(g_lc_name, sizeof(g_lc_name), "智伴");
    if (changed_server) {
        g_lc_cursor = 0;
        g_lc_baseline = 0;
        g_lc_known_count = 0;
        g_lc_connected = 0;
        g_lc_last_error[0] = '\0';
        g_lc_last_sync[0] = '\0';
        lc_save_state_locked();
    }
    lc_save_conf_locked();
    pthread_mutex_unlock(&g_lc_mutex);
    lc_notify();
    lanchat_config_json(out, outsz);
}

static void lanchat_start(void)
{
    mkdir_p("/var/upgrade/wxbridge");
    lc_ensure_device_id();
    pthread_mutex_lock(&g_lc_mutex);
    lc_load_conf_locked();
    lc_load_state_locked();
    pthread_mutex_unlock(&g_lc_mutex);
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 160 * 1024);
    int rc = pthread_create(&th, &attr, lanchat_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) wx_log("lanchat thread create failed: %d", rc);
}

static int resolve_msg_path(const char *dir, const char *name, char *path, size_t pathsz)
{
    if (!dir || !name || !name[0]) return -1;
    if (strcmp(dir, "text") != 0 && strcmp(dir, "voice") != 0 &&
        strcmp(dir, "photo") != 0 && strcmp(dir, "video") != 0)
        return -1;
    if (strchr(name, '/') || strstr(name, "..")) return -1;
    snprintf(path, pathsz, WX_ROOT "/original/%s/%s", dir, name);
    return 0;
}

static int clear_dir_msgs(const char *dirpath)
{
    DIR *d = opendir(dirpath);
    if (!d) return 0;
    int removed = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *n = de->d_name;
        if (n[0] == '.') continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dirpath, n);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            if (unlink(path) == 0) removed++;
        }
    }
    closedir(d);
    return removed;
}

static void handle_http_client(int cfd)
{
    struct timeval tv = { 4, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char req[4096];
    int total = 0;
    while (total < (int)sizeof(req) - 1) {
        ssize_t n = recv(cfd, req + total, sizeof(req) - 1 - total, 0);
        if (n <= 0) break;
        total += (int)n;
        req[total] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    if (total <= 0) return;
    char method[16] = "", target[512] = "";
    {
        /* manual parse: avoid __isoc99_sscanf which is missing in device uClibc 0.9.33 */
        char *p = req;
        while (*p == ' ' || *p == '\t') p++;
        int i = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && i < (int)sizeof(method) - 1)
            method[i++] = *p++;
        method[i] = '\0';
        while (*p == ' ' || *p == '\t') p++;
        i = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && i < (int)sizeof(target) - 1)
            target[i++] = *p++;
        target[i] = '\0';
    }
    char *query = strchr(target, '?');
    if (query) *query++ = '\0';

    int content_length = 0;
    char *cl = strcasestr(req, "Content-Length:");
    if (cl) content_length = atoi(cl + 15);
    if (content_length < 0) content_length = 0;
    if (content_length > 512 * 1024) {
        http_send(cfd, 400, "application/json", "{\"ok\":false,\"error\":\"too large\"}", 29);
        return;
    }
    char *body = strstr(req, "\r\n\r\n");
    body = body ? body + 4 : req + total;
    int body_have = total - (int)(body - req);
    if (body_have < 0) body_have = 0;

    char *full_body = NULL;
    if (content_length > 0) {
        full_body = (char *)malloc((size_t)content_length + 1);
        if (!full_body) return;
        int copy = body_have < content_length ? body_have : content_length;
        if (copy > 0) memcpy(full_body, body, (size_t)copy);
        int got = copy;
        while (got < content_length) {
            ssize_t n = recv(cfd, full_body + got, (size_t)(content_length - got), 0);
            if (n <= 0) break;
            got += (int)n;
        }
        full_body[got] = '\0';
        content_length = got;
    }

    if (strcmp(method, "GET") == 0 && (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0)) {
        char *html = (char *)malloc(32768);
        if (!html) {
            const char *fallback = "<html><body><h3>wxbridge</h3></body></html>";
            http_send(cfd, 200, "text/html; charset=utf-8", fallback, strlen(fallback));
        } else {
            int n = read_small_file(WX_INDEX_HTML, html, 32768);
            if (n < 0) {
                const char *fallback = "<html><body><h3>wxbridge</h3><p>index.html missing</p></body></html>";
                http_send(cfd, 200, "text/html; charset=utf-8", fallback, strlen(fallback));
            } else {
                http_send(cfd, 200, "text/html; charset=utf-8", html, (size_t)n);
            }
            free(html);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/messages") == 0) {
        unsigned long req_since = 0;
        int wait_flag = 0;
        if (query) {
            char qv[24];
            if (query_param(query, "wait", qv, sizeof(qv)) == 0) wait_flag = atoi(qv);
            if (query_param(query, "since", qv, sizeof(qv)) == 0) req_since = strtoul(qv, NULL, 10);
        }
        pthread_mutex_lock(&g_msg_mutex);
        if (wait_flag && req_since == g_msg_ver) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 20;
            while (g_running && req_since == g_msg_ver) {
                int wr = pthread_cond_timedwait(&g_msg_cond, &g_msg_mutex, &ts);
                if (wr != 0) break;
            }
        }
        unsigned long cur_ver = g_msg_ver;
        pthread_mutex_unlock(&g_msg_mutex);

        wx_item_t *items = (wx_item_t *)calloc(WX_MAX_MSG_ITEMS, sizeof(wx_item_t));
        char *out = (char *)malloc(WX_MSG_OUT_BUF);
        if (!items || !out) {
            if (items) free(items);
            if (out) free(out);
            const char *e = "{\"ok\":false,\"error\":\"out of memory\"}";
            http_send(cfd, 500, "application/json", e, strlen(e));
            if (full_body) free(full_body);
            return;
        }
        int cnt = 0;
        cnt = scan_dir_items(WX_TEXT_DIR, "text", items, WX_MAX_MSG_ITEMS, cnt);
        cnt = scan_dir_items(WX_VOICE_DIR, "voice", items, WX_MAX_MSG_ITEMS, cnt);
        cnt = scan_dir_items(WX_PHOTO_DIR, "photo", items, WX_MAX_MSG_ITEMS, cnt);
        cnt = scan_dir_items(WX_VIDEO_DIR, "video", items, WX_MAX_MSG_ITEMS, cnt);
        qsort(items, (size_t)cnt, sizeof(wx_item_t), item_cmp);
        size_t outsz = WX_MSG_OUT_BUF;
        size_t pos = 0;
        pos += (size_t)snprintf(out + pos, outsz - pos, "{\"ok\":true,\"version\":%lu,\"items\":[", cur_ver);
        int emitted = 0;
        for (int i = 0; i < cnt; i++) {
            wx_item_t *it = &items[i];
            if (pos >= outsz - 2048) break;
            if (strcmp(it->type, "text") == 0 && it->ext[0]) {
                char full[384], txt[1200];
                snprintf(full, sizeof(full), WX_TEXT_DIR "/%s", it->name);
                int tn = read_small_file(full, txt, sizeof(txt));
                if (tn < 0) txt[0] = '\0';
                if (emitted++) pos += (size_t)snprintf(out + pos, outsz - pos, ",");
                pos += (size_t)snprintf(out + pos, outsz - pos,
                    "{\"type\":\"text\",\"dir\":\"%s\",\"ts\":\"%s\",\"account\":\"%s\",\"name\":\"%s\",\"failed\":%d,\"text\":\"",
                    it->dir, it->ts, it->account, it->name, it->failed);
                json_escape_append(out, outsz, &pos, txt);
                pos += (size_t)snprintf(out + pos, outsz - pos, "\"}");
            } else {
                if (emitted++) pos += (size_t)snprintf(out + pos, outsz - pos, ",");
                pos += (size_t)snprintf(out + pos, outsz - pos,
                    "{\"type\":\"%s\",\"dir\":\"%s\",\"ts\":\"%s\",\"account\":\"%s\",\"name\":\"%s\",\"ext\":\"%s\",\"failed\":%d,\"size\":%ld}",
                    it->type, it->dir, it->ts, it->account, it->name, it->ext, it->failed, it->size);
            }
        }
        pos += (size_t)snprintf(out + pos, outsz - pos, "]}");
        http_send(cfd, 200, "application/json; charset=utf-8", out, pos);
        free(out);
        free(items);
    } else if (strcmp(method, "GET") == 0 && strncmp(target, "/files/", 7) == 0) {
        char rel[256];
        snprintf(rel, sizeof(rel), "%s", target + 7);
        char *slash = strchr(rel, '/');
        int okdir = 0;
        const char *full = NULL;
        char path[512];
        if (slash && strchr(slash + 1, '/') == NULL && strstr(rel, "..") == NULL) {
            *slash = '\0';
            const char *name = slash + 1;
            if (strcmp(rel, "text") == 0 || strcmp(rel, "voice") == 0 ||
                strcmp(rel, "photo") == 0 || strcmp(rel, "video") == 0) {
                okdir = 1;
                snprintf(path, sizeof(path), WX_ROOT "/original/%s/%s", rel, name);
                full = path;
            }
        }
        if (!okdir) {
            http_send(cfd, 400, "application/json", "{\"ok\":false}", 12);
        } else {
            int ffd = open(full, O_RDONLY);
            if (ffd < 0) {
                http_send(cfd, 404, "application/json", "{\"ok\":false}", 12);
            } else {
                struct stat st;
                fstat(ffd, &st);
                const char *ct = "application/octet-stream";
                if (strstr(full, ".txt")) ct = "text/plain; charset=utf-8";
                else if (strstr(full, ".jpg")) ct = "image/jpeg";
                else if (strstr(full, ".mp4")) ct = "video/mp4";
                else if (strstr(full, ".amr")) ct = "audio/amr";
                char hdr[300];
                int hn = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\nConnection: close\r\n\r\n",
                    ct, (long)st.st_size);
                send(cfd, hdr, (size_t)hn, 0);
                char fbuf[4096]; ssize_t n;
                while ((n = read(ffd, fbuf, sizeof(fbuf))) > 0) {
                    if (send(cfd, fbuf, (size_t)n, 0) <= 0) break;
                }
                close(ffd);
            }
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/send_text") == 0) {
        char account[48] = "family";
        if (query) {
            char qbuf[128];
            snprintf(qbuf, sizeof(qbuf), "%s", query);
            char *a = strstr(qbuf, "account=");
            if (a) {
                a += 8;
                char *amp = strchr(a, '&');
                if (amp) *amp = '\0';
                url_decode(a, account, sizeof(account));
            }
        }
        if (!full_body || content_length <= 0) {
            const char *e = "{\"ok\":false,\"error\":\"empty text\"}";
            http_send(cfd, 400, "application/json", e, strlen(e));
        } else {
            char *text = full_body;
            /* trim trailing CR/LF */
            while (content_length > 0 && (text[content_length - 1] == '\n' || text[content_length - 1] == '\r'))
                text[--content_length] = '\0';
            if (content_length <= 0 || content_length > 1000) {
                const char *e = "{\"ok\":false,\"error\":\"text length 1..1000 bytes\"}";
                http_send(cfd, 400, "application/json", e, strlen(e));
            } else {
                char outp[320];
                if (make_text_message(account, text, outp, sizeof(outp)) == 0) {
                    char resp[512];
                    int rn = snprintf(resp, sizeof(resp), "{\"ok\":true,\"path\":\"%s\"}", outp);
                    http_send(cfd, 200, "application/json; charset=utf-8", resp, (size_t)rn);
                } else {
                    const char *e = "{\"ok\":false,\"error\":\"write failed\"}";
                    http_send(cfd, 500, "application/json", e, strlen(e));
                }
            }
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/send_voice") == 0) {
        char account[48] = "family";
        if (query) {
            char qbuf[128];
            snprintf(qbuf, sizeof(qbuf), "%s", query);
            char *a = strstr(qbuf, "account=");
            if (a) {
                a += 8;
                char *amp = strchr(a, '&');
                if (amp) *amp = '\0';
                url_decode(a, account, sizeof(account));
            }
        }
        if (!full_body || content_length <= 0) {
            const char *e = "{\"ok\":false,\"error\":\"empty voice\"}";
            http_send(cfd, 400, "application/json", e, strlen(e));
        } else {
            char outp[320];
            if (make_voice_message(account, full_body, (size_t)content_length, outp, sizeof(outp)) == 0) {
                char resp[512];
                int rn = snprintf(resp, sizeof(resp), "{\"ok\":true,\"path\":\"%s\"}", outp);
                http_send(cfd, 200, "application/json; charset=utf-8", resp, (size_t)rn);
            } else {
                const char *e = "{\"ok\":false,\"error\":\"invalid voice (need AMR, 6B..512KB)\"}";
                http_send(cfd, 400, "application/json", e, strlen(e));
            }
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/delete") == 0) {
        char dir[16] = "", name[200] = "", account_q[64] = "";
        query_param(query, "dir", dir, sizeof(dir));
        query_param(query, "name", name, sizeof(name));
        query_param(query, "account", account_q, sizeof(account_q));
        char san_account[48];
        sanitize_account(account_q, san_account, sizeof(san_account));
        int allowed = 0;
        {
            const char *us = strchr(name, '_');
            const char *dot = strrchr(name, '.');
            if (us && dot && us < dot) {
                char file_account[48];
                int alen = (int)(dot - us - 1);
                if (alen >= (int)sizeof(file_account)) alen = (int)sizeof(file_account) - 1;
                memcpy(file_account, us + 1, (size_t)alen);
                file_account[alen] = '\0';
                if (alen > 0 && strcmp(file_account, san_account) == 0) allowed = 1;
            }
        }
        char path[512];
        if (resolve_msg_path(dir, name, path, sizeof(path)) != 0) {
            const char *e = "{\"ok\":false,\"error\":\"invalid dir/name\"}";
            http_send(cfd, 400, "application/json", e, strlen(e));
        } else if (!allowed) {
            const char *e = "{\"ok\":false,\"error\":\"permission denied: can only delete your own messages\"}";
            http_send(cfd, 403, "application/json", e, strlen(e));
        } else {
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
                const char *e = "{\"ok\":false,\"error\":\"not found\"}";
                http_send(cfd, 404, "application/json", e, strlen(e));
            } else if (unlink(path) != 0) {
                const char *e = "{\"ok\":false,\"error\":\"delete failed\"}";
                http_send(cfd, 500, "application/json", e, strlen(e));
            } else {
                wx_log("delete %s/%s", dir, name);
                pthread_mutex_lock(&g_wx_lock);
                media_navi_update(path, 1, 0);
                pthread_mutex_unlock(&g_wx_lock);
                notify_messages_changed();
                const char *e = "{\"ok\":true}";
                http_send(cfd, 200, "application/json", e, strlen(e));
            }
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/clear") == 0) {
        char dir[16] = "";
        char admin_q[128] = "", admin_pass[128] = "";
        query_param(query, "dir", dir, sizeof(dir));
        query_param(query, "admin", admin_q, sizeof(admin_q));
        get_admin_pass(admin_pass, sizeof(admin_pass));
        if (strcmp(admin_q, admin_pass) != 0) {
            const char *e = "{\"ok\":false,\"error\":\"admin password required (default 1234, change /var/upgrade/wxbridge/admin_pass)\"}";
            http_send(cfd, 403, "application/json", e, strlen(e));
            if (full_body) free(full_body);
            return;
        }
        int removed = 0;
        if (dir[0]) {
            char dirpath[256];
            if (strcmp(dir, "text") != 0 && strcmp(dir, "voice") != 0 &&
                strcmp(dir, "photo") != 0 && strcmp(dir, "video") != 0) {
                const char *e = "{\"ok\":false,\"error\":\"invalid dir\"}";
                http_send(cfd, 400, "application/json", e, strlen(e));
                free(full_body);
                return;
            }
            snprintf(dirpath, sizeof(dirpath), WX_ROOT "/original/%s", dir);
            removed += clear_dir_msgs(dirpath);
        } else {
            removed += clear_dir_msgs(WX_TEXT_DIR);
            removed += clear_dir_msgs(WX_VOICE_DIR);
            removed += clear_dir_msgs(WX_PHOTO_DIR);
            removed += clear_dir_msgs(WX_VIDEO_DIR);
            removed += clear_dir_msgs(WX_ROOT "/thumbnail");
        }
        wx_log("clear dir=%s removed=%d", dir[0] ? dir : "all", removed);
        pthread_mutex_lock(&g_wx_lock);
        media_navi_update(dir[0] && strcmp(dir, "text") == 0 ? WX_TEXT_DIR :
                          (dir[0] && strcmp(dir, "voice") == 0 ? WX_VOICE_DIR : WX_ROOT "/original"),
                          1, 0);
        pthread_mutex_unlock(&g_wx_lock);
        notify_messages_changed();
        char resp[128];
        int rn = snprintf(resp, sizeof(resp), "{\"ok\":true,\"removed\":%d}", removed);
        http_send(cfd, 200, "application/json", resp, (size_t)rn);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/lanchat/config") == 0) {
        char resp[1024];
        lanchat_config_json(resp, sizeof(resp));
        http_send(cfd, 200, "application/json; charset=utf-8", resp, strlen(resp));
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/lanchat/config") == 0) {
        char resp[1024];
        lanchat_config_save(full_body ? full_body : "", resp, sizeof(resp));
        int ok = strstr(resp, "\"ok\":true") != NULL;
        http_send(cfd, ok ? 200 : 400, "application/json; charset=utf-8", resp, strlen(resp));
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/status") == 0) {
        char resp[256];
        int rn = snprintf(resp, sizeof(resp), "{\"ok\":true,\"recording\":%d,\"port\":%d}", g_recording, HTTP_PORT);
        http_send(cfd, 200, "application/json", resp, (size_t)rn);
    } else {
        const char *e = "{\"ok\":false,\"error\":\"not found\"}";
        http_send(cfd, 404, "application/json", e, strlen(e));
    }
    if (full_body) free(full_body);
    (void)target;
}

static void *http_conn_thread(void *arg)
{
    int cfd = (int)(intptr_t)arg;
    prctl(PR_SET_NAME, "wx_conn");
    handle_http_client(cfd);
    close(cfd);
    __sync_sub_and_fetch(&g_active_http, 1);
    return NULL;
}

static void *http_thread(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "wx_http");
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) { wx_log("http socket failed: %d", errno); return NULL; }
    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(HTTP_PORT);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        wx_log("http bind :%d failed errno=%d", HTTP_PORT, errno);
        close(sfd);
        return NULL;
    }
    if (listen(sfd, 16) != 0) { close(sfd); return NULL; }
    wx_log("http listening on :%d", HTTP_PORT);
    while (g_running) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        if (__sync_add_and_fetch(&g_active_http, 1) > WX_MAX_HTTP_CONNS) {
            __sync_sub_and_fetch(&g_active_http, 1);
            const char *e = "{\"ok\":false,\"error\":\"too many connections\"}";
            http_send(cfd, 503, "application/json", e, strlen(e));
            close(cfd);
            continue;
        }
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 128 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, http_conn_thread, (void *)(intptr_t)cfd) != 0) {
            __sync_sub_and_fetch(&g_active_http, 1);
            close(cfd);
        }
        pthread_attr_destroy(&attr);
    }
    close(sfd);
    return NULL;
}

/* ---------------- main ---------------- */

static void on_term(int sig)
{
    (void)sig;
    g_running = 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    char *av0 = "mqtt_handle";
    if (argc > 0) argv[0] = av0;

    mkdir_p(WX_ROOT "/original");
    mkdir_p(WX_TEXT_DIR);
    mkdir_p(WX_VOICE_DIR);
    mkdir_p(WX_PHOTO_DIR);
    mkdir_p(WX_VIDEO_DIR);
    mkdir_p(WX_ACCOUNT_DIR);

    int ret = applib_init(argc, argv);
    wx_log("=== wxbridge start pid=%d applib_init=%d ===", (int)getpid(), ret);

    register_srv_dispatcher(proc_srv_msg);
    register_sys_dispatcher(proc_sys_msg);

    pthread_t wdt, htt;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    int pr1 = pthread_create(&wdt, &attr, watchdog_thread, NULL);
    pthread_attr_destroy(&attr);
    if (pr1 != 0) wx_log("watchdog thread create failed: %d", pr1);

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 128 * 1024);
    int pr2 = pthread_create(&htt, &attr, http_thread, NULL);
    pthread_attr_destroy(&attr);
    if (pr2 != 0) wx_log("http thread create failed: %d", pr2);

    lanchat_start();

    char buf[MSG_SIZE];
    while (g_running) {
        int n = get_msg(buf);
        if (n > 0) {
            dispatch_msg(buf);
        } else {
            usleep(20000);
        }
    }

    wx_log("=== wxbridge exit ===");
    exit_msg_loop();
    return 0;
}
