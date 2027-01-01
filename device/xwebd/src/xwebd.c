/**
 * xwebd.c - xwebd HTTP服务器主文件
 *
 * xwebd是一个轻量级嵌入式HTTP服务器，提供设备管理RESTful API，主要功能包括：
 * - 系统信息查询（CPU、内存、磁盘、电池、WiFi等）
 * - 音量/亮度/静音等硬件控制
 * - 文件管理（上传、下载、删除、批量删除、清理）
 * - 助手程序(sair)的部署、更新、卸载、状态查询、日志管理
 * - 系统电源控制（关机、重启）
 * - 服务状态查询（telnet、看门狗、自启动）
 * - 日志查看与配置管理
 *
 * 架构: 主进程(看门狗) -> 工作进程(HTTP服务器)，看门狗负责监控和自动重启工作进程
 * 注意: sair是Assistant(助手)的二进制文件名，受平台约束不可改名
 */
#include "xwebd_config.h"
#include "plugin_gateway.h"
#include "xwebd_web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <sched.h>
#include <time.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <poll.h>
#include <ctype.h>
#include <dirent.h>
#include <limits.h>

/* ===== 类型定义 ===== */

#define APPEND_PRINTF(buf, pos, size, ...) do { \
    if ((pos) < (size) - 1) { \
        (pos) += snprintf((buf) + (pos), (size) - (pos), __VA_ARGS__); \
        if ((pos) >= (size)) (pos) = (size) - 1; \
    } \
} while(0)

typedef int (*route_handler_t)(int, const char *, const char *);

typedef struct {
    const char *method;
    const char *path;
    route_handler_t handler;
} route_t;

#define BL_BRIGHTNESS_DEFVAL 200


/* ===== 全局变量 ===== */

#define TAG "XWD"

static volatile int g_running = 1;
static int g_server_fd = -1;
static int g_port = XWEBD_DEFAULT_PORT;
static int g_daemon = 0;

static int g_upload_max_mb = XWEBD_UPLOAD_MAX_MB_DEFAULT;
static int g_log_download = 1;
static volatile pid_t g_upload_pid = 0;

static int g_persist_usb_lun = -1;
static int g_persist_telnet = -1;
static int g_persist_led = -1;
static int g_persist_precache = 0;
static char g_persist_custom_ws_url[512] = "";
static char g_persist_github_proxy_mode[24] = "direct";
static char g_persist_github_proxy_custom[256] = "";
static void save_persist_conf(void);

static int g_plog_fd = -1;
static int g_plog_level = 2;
static pthread_mutex_t g_plog_mutex = PTHREAD_MUTEX_INITIALIZER;
static off_t g_plog_size = 0;
static char g_plog_path[256] = XWEBD_LOG_PATH;
static struct timespec g_plog_last_sync = {0, 0};

static int g_watchdog_crash_count = 0;
static time_t g_watchdog_crash_start = 0;

static int g_cached_cpu_usage = -1;
static long long g_cpu_prev_user = 0, g_cpu_prev_nice = 0, g_cpu_prev_sys = 0, g_cpu_prev_idle = 0;
static int g_cpu_first_read = 1;

static int g_led_pending_value = -1;
static time_t g_led_retry_time = 0;

/* ===== 日志系统 ===== */

#define XLOG_E(tag, fmt, ...) xlog_write(0, tag, fmt, ##__VA_ARGS__)
#define XLOG_W(tag, fmt, ...) xlog_write(1, tag, fmt, ##__VA_ARGS__)
#define XLOG_I(tag, fmt, ...) xlog_write(2, tag, fmt, ##__VA_ARGS__)
#define XLOG_D(tag, fmt, ...) xlog_write(3, tag, fmt, ##__VA_ARGS__)

static const char *level_names[] = {"E", "W", "I", "D"};

static void xlog_rotate(void) {
    if (g_plog_size < XWEBD_LOG_MAX_SIZE) return;
    close(g_plog_fd);
    g_plog_fd = -1;

    int src_fd = open(g_plog_path, O_RDONLY);
    if (src_fd < 0) {
        g_plog_fd = open(g_plog_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        g_plog_size = 0;
        return;
    }

    off_t file_size = lseek(src_fd, 0, SEEK_END);
    off_t keep_offset = 0;
    if (file_size > XWEBD_LOG_KEEP_SIZE) keep_offset = file_size - XWEBD_LOG_KEEP_SIZE;

    char *buf = malloc(XWEBD_LOG_KEEP_SIZE);
    if (!buf) {
        close(src_fd);
        g_plog_fd = open(g_plog_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        g_plog_size = 0;
        return;
    }

    lseek(src_fd, keep_offset, SEEK_SET);
    ssize_t total_read = 0;
    while (total_read < XWEBD_LOG_KEEP_SIZE) {
        ssize_t n = read(src_fd, buf + total_read, XWEBD_LOG_KEEP_SIZE - total_read);
        if (n <= 0) break;
        total_read += n;
    }
    close(src_fd);

    char *start = buf;
    if (total_read > 0 && keep_offset > 0) {
        char *nl = memchr(buf, '\n', total_read);
        if (nl) { start = nl + 1; total_read -= (start - buf); }
    }

    g_plog_fd = open(g_plog_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (g_plog_fd >= 0 && total_read > 0) {
        write(g_plog_fd, start, total_read);
        g_plog_size = total_read;
    } else {
        g_plog_size = 0;
    }
    free(buf);
}

static void xlog_init(const char *path) {
    pthread_mutex_lock(&g_plog_mutex);
    if (g_plog_fd >= 0) close(g_plog_fd);
    if (path) { strncpy(g_plog_path, path, sizeof(g_plog_path) - 1); g_plog_path[sizeof(g_plog_path) - 1] = '\0'; }
    g_plog_fd = open(g_plog_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (g_plog_fd >= 0) {
        struct stat st;
        if (fstat(g_plog_fd, &st) == 0) g_plog_size = st.st_size;
        else g_plog_size = 0;
    }
    pthread_mutex_unlock(&g_plog_mutex);
}

static void xlog_close(void) {
    pthread_mutex_lock(&g_plog_mutex);
    if (g_plog_fd >= 0) { fsync(g_plog_fd); close(g_plog_fd); g_plog_fd = -1; }
    pthread_mutex_unlock(&g_plog_mutex);
}

static void xlog_vwrite(int level, const char *tag, const char *fmt, va_list ap) {
    if (level > g_plog_level) return;
    if (g_plog_fd < 0) return;

    char buf[512];
    int len = 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm_buf;
    localtime_r(&ts.tv_sec, &tm_buf);

    len = snprintf(buf, sizeof(buf), "[%02d:%02d:%02d][%s][%s] ",
                   tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
                   (level >= 0 && level <= 3) ? level_names[level] : "?",
                   tag ? tag : "");

    if (len > 0 && (size_t)len < sizeof(buf)) {
        int remain = sizeof(buf) - len - 2;
        int fmt_len = vsnprintf(buf + len, remain, fmt, ap);
        if (fmt_len > 0) len += (fmt_len < remain) ? fmt_len : remain;
    }
    if (len > 0 && (size_t)len < sizeof(buf)) buf[len++] = '\n';

    pthread_mutex_lock(&g_plog_mutex);
    if (g_plog_fd >= 0) {
        xlog_rotate();
        int w = write(g_plog_fd, buf, len);
        if (w > 0) g_plog_size += w;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - g_plog_last_sync.tv_sec >= 1) {
            fdatasync(g_plog_fd);
            g_plog_last_sync = now;
        }
    }
    pthread_mutex_unlock(&g_plog_mutex);
}

int xlog_write(int level, const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    xlog_vwrite(level, tag, fmt, ap);
    va_end(ap);
    return 0;
}

/* ===== CPU增量采样(无需线程) ===== */

static void cpu_sample_update(void) {
    FILE *sf = fopen("/proc/stat", "r");
    if (!sf) return;
    long long user, nice, sys, idle;
    if (fscanf(sf, "cpu %lld %lld %lld %lld", &user, &nice, &sys, &idle) == 4) {
        if (g_cpu_first_read) {
            g_cpu_first_read = 0;
        } else {
            long long d_total = (user - g_cpu_prev_user) + (nice - g_cpu_prev_nice) + (sys - g_cpu_prev_sys) + (idle - g_cpu_prev_idle);
            long long d_idle = idle - g_cpu_prev_idle;
            if (d_total > 0)
                g_cached_cpu_usage = (int)(100 * (d_total - d_idle) / d_total);
        }
        g_cpu_prev_user = user; g_cpu_prev_nice = nice; g_cpu_prev_sys = sys; g_cpu_prev_idle = idle;
    }
    fclose(sf);
}

/* ===== 进程查找(替代popen pidof) ===== */

static pid_t find_pid_by_name_scan(const char *name) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_type != DT_DIR) continue;
        char *end;
        long pid = strtol(ent->d_name, &end, 10);
        if (*end != '\0' || pid <= 0) continue;
        char comm_path[64];
        snprintf(comm_path, sizeof(comm_path), "/proc/%ld/comm", pid);
        char comm[256];
        int fd = open(comm_path, O_RDONLY);
        if (fd < 0) continue;
        int n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n <= 0) continue;
        comm[n] = '\0';
        if (comm[n - 1] == '\n') comm[n - 1] = '\0';
        if (strcmp(comm, name) == 0) { closedir(d); return (pid_t)pid; }
    }
    closedir(d);
    return 0;
}

/* find_pid_by_name 2s TTL 缓存(2026-08-31 性能优化):
 * /api/system 被面板 5s 轮询, 每次双调用全扫 /proc(逐 pid open/read comm);
 * 2s 内进程增删对状态展示无感知差异。worker 单线程, 无需加锁。 */
#define PID_CACHE_TTL 2
static pid_t find_pid_by_name(const char *name) {
    static struct { char name[32]; pid_t pid; time_t ts; int used; } cache[8];
    time_t now = time(NULL);
    for (int i = 0; i < 8; i++) {
        if (cache[i].used && strcmp(cache[i].name, name) == 0 &&
            now - cache[i].ts < PID_CACHE_TTL)
            return cache[i].pid;
    }
    pid_t pid = find_pid_by_name_scan(name);
    int slot = 0;
    time_t oldest = now + PID_CACHE_TTL + 1;
    for (int i = 0; i < 8; i++) {
        if (!cache[i].used) { slot = i; break; }
        if (cache[i].ts < oldest) { oldest = cache[i].ts; slot = i; }
    }
    snprintf(cache[slot].name, sizeof(cache[slot].name), "%s", name);
    cache[slot].pid = pid;
    cache[slot].ts = now;
    cache[slot].used = 1;
    return pid;
}

static pid_t find_pid_by_cmdline(const char *substr) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_type != DT_DIR) continue;
        char *end;
        long pid = strtol(ent->d_name, &end, 10);
        if (*end != '\0' || pid <= 0) continue;
        char cmdline_path[64];
        snprintf(cmdline_path, sizeof(cmdline_path), "/proc/%ld/cmdline", pid);
        char cmdline[512];
        int fd = open(cmdline_path, O_RDONLY);
        if (fd < 0) continue;
        int n = read(fd, cmdline, sizeof(cmdline) - 1);
        close(fd);
        if (n <= 0) continue;
        cmdline[n] = '\0';
        for (int i = 0; i < n - 1; i++) { if (cmdline[i] == '\0') cmdline[i] = ' '; }
        if (strstr(cmdline, substr)) { closedir(d); return (pid_t)pid; }
    }
    closedir(d);
    return 0;
}

static int kill_pids_by_cmdline(const char *substr) {
    int total = 0;
    for (int attempt = 0; attempt < 8; attempt++) {
        pid_t p = find_pid_by_cmdline(substr);
        if (p <= 0 || p == getpid()) break;
        kill(p, SIGTERM);
        total++;
        usleep(80000);
    }
    return total;
}

/* ===== 呼吸灯控制 ===== */

static int send_led_cmd(int enable) {
    if (access("/tmp/service/mqtt_custom_server", F_OK) != 0) {
        XLOG_W(TAG, "呼吸灯控制: mqtt_custom_server socket不存在");
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        XLOG_W(TAG, "呼吸灯控制: 创建socket失败: %s", strerror(errno));
        return -1;
    }
    struct timeval tv = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    char my_path[128];
    snprintf(my_path, sizeof(my_path), "/tmp/service/xwebd_led_%d", getpid());
    unlink(my_path);
    strncpy(addr.sun_path, my_path, sizeof(addr.sun_path) - 1);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        XLOG_W(TAG, "呼吸灯控制: bind失败: %s", strerror(errno));
        close(fd);
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/tmp/service/mqtt_custom_server", sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        XLOG_W(TAG, "呼吸灯控制: connect失败: %s", strerror(errno));
        close(fd);
        unlink(my_path);
        return -1;
    }
    struct {
        int msg_type;
        int need_resp;
        int unknown;
        int data_size;
        int data;
    } msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_type = 0x2cec;
    msg.need_resp = 1;
    msg.unknown = 0;
    msg.data_size = 4;
    msg.data = enable;
    int ret = send(fd, &msg, sizeof(msg), 0);
    if (ret != sizeof(msg)) {
        XLOG_W(TAG, "呼吸灯控制: send失败: ret=%d expected=%d (%s)", ret, (int)sizeof(msg), strerror(errno));
        close(fd);
        unlink(my_path);
        return -1;
    }
    if (msg.need_resp) {
        char resp[256];
        int nr = recv(fd, resp, sizeof(resp), 0);
        if (nr <= 0) {
            XLOG_W(TAG, "呼吸灯控制: recv失败: %s", strerror(errno));
        } else {
            XLOG_I(TAG, "呼吸灯控制: 收到响应(%d字节)", nr);
        }
    }
    close(fd);
    unlink(my_path);
    XLOG_I(TAG, "呼吸灯控制: 已发送0x2cec消息 enable=%d -> mqtt_custom_server", enable);
    return 0;
}

/* ===== HTTP工具函数 ===== */

int send_response(int fd, int status, const char *content_type, const char *body, int body_len) {
    const char *status_text;
    switch (status) {
        case 200: status_text = "OK"; break;
        case 400: status_text = "Bad Request"; break;
        case 404: status_text = "Not Found"; break;
        case 503: status_text = "Service Unavailable"; break;
        case 500: status_text = "Internal Server Error"; break;
        default: status_text = "Unknown"; break;
    }
    char header[512];
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, PUT, DELETE, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Filename\r\n"
        "%s"
        "\r\n",
        status, status_text, content_type, body_len,
        status == 503 ? "Retry-After: 5\r\n" : "");
    if (send(fd, header, hlen, MSG_NOSIGNAL) < 0) return -1;
    if (body_len > 0 && body && send(fd, body, body_len, MSG_NOSIGNAL) < 0) return -1;
    return 0;
}

int send_json(int fd, int status, const char *json) {
    return send_response(fd, status, "application/json", json, strlen(json));
}

int send_error(int fd, int code, const char *message) {
    char buf[256];
    snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", message);
    return send_json(fd, code, buf);
}

static int parse_json_int(const char *json, const char *key, int *out) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = strstr(json, search);
    if (!p) return -1;
    p += strlen(search);
    while (*p && (*p == ' ' || *p == ':' || *p == '\t')) p++;
    *out = atoi(p);
    return 0;
}

static int parse_json_str(const char *json, const char *key, char *out, int out_size) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = strstr(json, search);
    if (!p) return -1;
    p += strlen(search);
    while (*p && (*p == ' ' || *p == ':' || *p == '\t')) p++;
    if (*p != '"') return -1;
    p++;
    int i = 0;
    while (*p && *p != '"' && i < out_size - 1) {
        if (*p == '\\' && *(p + 1)) { p++; out[i++] = *p++; }
        else out[i++] = *p++;
    }
    out[i] = '\0';
    return 0;
}

static int parse_json_bool(const char *json, const char *key) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = strstr(json, search);
    if (!p) return -1;
    p += strlen(search);
    while (*p && (*p == ' ' || *p == ':' || *p == '\t')) p++;
    if (strncmp(p, "true", 4) == 0) return 1;
    if (strncmp(p, "false", 5) == 0) return 0;
    return -1;
}

static int hex_to_int(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int url_decode(const char *src, char *dst, int dst_size) {
    int i = 0;
    while (*src && i < dst_size - 1) {
        if (*src == '%' && isxdigit((unsigned char)*(src + 1)) && isxdigit((unsigned char)*(src + 2))) {
            dst[i++] = (char)(hex_to_int(*(src + 1)) * 16 + hex_to_int(*(src + 2)));
            src += 3;
        } else if (*src == '+') {
            dst[i++] = ' ';
            src++;
        } else {
            dst[i++] = *src++;
        }
    }
    dst[i] = '\0';
    return i;
}

static int validate_path(const char *raw_path, char *resolved, size_t resolved_size) {
    char decoded[PATH_MAX];
    url_decode(raw_path, decoded, sizeof(decoded));

    if (strstr(decoded, "..")) return -1;

    char real_resolved[PATH_MAX];
    if (realpath(decoded, real_resolved) == NULL) {
        if (errno != ENOENT) return -1;
        strncpy(resolved, decoded, resolved_size - 1);
        resolved[resolved_size - 1] = '\0';
    } else {
        strncpy(resolved, real_resolved, resolved_size - 1);
        resolved[resolved_size - 1] = '\0';
    }

    if (strncmp(resolved, XWEBD_BASE_DIR, XWEBD_BASE_DIR_LEN) == 0) {
        char next_char = resolved[XWEBD_BASE_DIR_LEN];
        if (next_char != '/' && next_char != '\0') return -1;
        return 0;
    }
    if (strncmp(resolved, "/mnt/card", 9) == 0) {
        char next_char = resolved[9];
        if (next_char != '/' && next_char != '\0') return -1;
        return 0;
    }
    return -1;
}

static int read_file_string(const char *path, char *buf, int buf_size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = read(fd, buf, buf_size - 1);
    close(fd);
    if (n < 0) return -1;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) n--;
    buf[n] = '\0';
    return n;
}

static int read_proc_line(const char *path, char *buf, int size) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int ok = (fgets(buf, size, f) != NULL);
    fclose(f);
    if (ok) { char *nl = strchr(buf, '\n'); if (nl) *nl = '\0'; }
    return ok ? 0 : -1;
}

/* ===== 文件辅助 ===== */


/* ===== 诊断辅助 ===== */

static int json_escape(const char *src, char *dst, int dst_size) {
    int j = 0;
    for (int i = 0; src[i] && j < dst_size - 2; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 2 >= dst_size) break;
            dst[j++] = '\\'; dst[j++] = c;
        } else if (c == '\n') {
            if (j + 2 >= dst_size) break;
            dst[j++] = '\\'; dst[j++] = 'n';
        } else if (c == '\r') {
            if (j + 2 >= dst_size) break;
            dst[j++] = '\\'; dst[j++] = 'r';
        } else if (c == '\t') {
            if (j + 2 >= dst_size) break;
            dst[j++] = '\\'; dst[j++] = 't';
        } else if (c < 0x20) {
            if (j + 6 >= dst_size) break;
            j += snprintf(dst + j, dst_size - j, "\\u%04x", c);
        } else {
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
    return j;
}

static int diag_append(char *buf, int pos, int size, int first,
                       const char *name, int ok, const char *msg,
                       int *ok_count, int *fail_count) {
    if (pos >= size - 1) return pos;
    pos += snprintf(buf + pos, size - pos,
        "%s{\"name\":\"%s\",\"ok\":%s,\"message\":\"%s\"}",
        first ? "" : ",", name, ok ? "true" : "false", msg);
    if (pos >= size) pos = size - 1;
    if (ok) (*ok_count)++; else (*fail_count)++;
    return pos;
}

/* ===== API处理函数: 通用 ===== */

static int handle_get_ping(int fd, const char *body, const char *query) {
    return send_json(fd, 200, "{\"ok\":true}");
}

static int handle_get_network_test(int fd, const char *body, const char *query) {
    (void)body;
    char host[128] = "github.com";
    if (query) {
        const char *p = strstr(query, "host=");
        if (p) {
            p += 5;
            int i = 0;
            while (*p && *p != '&' && i < (int)sizeof(host) - 1) host[i++] = *p++;
            host[i] = '\0';
        }
    }
    int valid = host[0] != '\0' && strlen(host) < 100;
    for (const char *q = host; valid && *q; q++) {
        if (!(isalnum((unsigned char)*q) || *q == '.' || *q == '-')) valid = 0;
    }
    if (!valid) return send_error(fd, 400, "Invalid host");
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "ping -c 1 -W 3 %s 2>&1", host);
    int reachable = 0, ms = -1;
    FILE *fp = popen(cmd, "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            char *t = strstr(line, "time=");
            if (t) {
                t += 5;
                int v = 0, any = 0;
                while (*t >= '0' && *t <= '9') { v = v * 10 + (*t - '0'); any = 1; t++; }
                if (any) {
                    ms = v;
                    if (*t == '.' && *(t + 1) >= '5' && *(t + 1) <= '9') ms++;
                    reachable = 1;
                }
            } else if ((t = strstr(line, "time<")) != NULL) {
                t += 5;
                int v = 0, any = 0;
                while (*t >= '0' && *t <= '9') { v = v * 10 + (*t - '0'); any = 1; t++; }
                ms = any ? v : 1;
                if (ms > 0) reachable = 1;
            }
        }
        int rc = pclose(fp);
        if (rc == 0 && !reachable) { reachable = 1; ms = 0; }
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"host\":\"%s\",\"reachable\":%s,\"ms\":%d}",
             host, reachable ? "true" : "false", ms);
    return send_json(fd, 200, buf);
}

static int handle_get_version(int fd, const char *body, const char *query) {
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"version\":\"%s\"}", XWEBD_VERSION);
    return send_json(fd, 200, buf);
}

static int is_valid_elf_file(const char *path, long min_size) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < min_size) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char magic[4] = {0};
    ssize_t rn = read(fd, magic, sizeof(magic));
    close(fd);
    return (rn == (ssize_t)sizeof(magic) && magic[0] == 0x7f &&
            magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F');
}

static int files_identical(const char *a, const char *b) {
    struct stat sa, sb;
    if (stat(a, &sa) != 0 || stat(b, &sb) != 0) return 0;
    if (sa.st_size != sb.st_size) return 0;
    FILE *fa = fopen(a, "rb");
    FILE *fb = fopen(b, "rb");
    if (!fa || !fb) {
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        return 0;
    }
    unsigned char ba[2048], bb[2048];
    int same = 1;
    for (;;) {
        size_t na = fread(ba, 1, sizeof(ba), fa);
        size_t nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb || (na && memcmp(ba, bb, na) != 0)) { same = 0; break; }
        if (na < sizeof(ba)) {
            if (ferror(fa) || ferror(fb)) same = 0;
            break;
        }
    }
    fclose(fa);
    fclose(fb);
    return same;
}

static int read_meta_version(const char *path, char *out, int out_size) {
    char buf[4096];
    int n = read_file_string(path, buf, sizeof(buf));
    if (n <= 0) return -1;
    return parse_json_str(buf, "version", out, out_size);
}

static int handle_get_updates_local(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    char buf[XWEBD_RESP_BUF_SIZE];
    int pos = 0;

    char sair_ver[32] = "";
    read_file_string(XWEBD_BASE_DIR "/.xiaozhi_version", sair_ver, sizeof(sair_ver));
    int sair_installed = (access(XWEBD_SAIR_BIN, X_OK) == 0);
    char xclock_ver[64] = "";
    read_meta_version(XWEBD_BASE_DIR "/plugins/xclock.json", xclock_ver, sizeof(xclock_ver));
    int xclock_installed = (access(XWEBD_BASE_DIR "/clock/xclock", F_OK) == 0);

    APPEND_PRINTF(buf, pos, sizeof(buf),
        "{\"ok\":true,\"xwebd\":{\"version\":\"%s\"},"
        "\"sair\":{\"installed\":%s,\"version\":\"%s\"},"
        "\"xclock\":{\"installed\":%s,\"version\":\"%s\"},\"plugins\":[",
        XWEBD_VERSION, sair_installed ? "true" : "false", sair_ver,
        xclock_installed ? "true" : "false", xclock_ver);

    static const struct {
        const char *id;
        const char *check_path;
        const char *meta_path;
    } plist[] = {
        {"wakecfg",    XWEBD_BASE_DIR "/plugins/xwplug-wakecfg", XWEBD_BASE_DIR "/plugins/wakecfg.json"},
        {"eyes-karen", XWEBD_BASE_DIR "/eyes/karen/files.list", XWEBD_BASE_DIR "/plugins/eyes-karen.json"},
        {"eyes-oled",  XWEBD_BASE_DIR "/eyes/oled/files.list",  XWEBD_BASE_DIR "/plugins/eyes-oled.json"},
        {"battery",    XWEBD_BASE_DIR "/plugins/xwplug-battery", XWEBD_BASE_DIR "/plugins/battery.json"},
        {"lights",     XWEBD_BASE_DIR "/plugins/xwplug-lights",  XWEBD_BASE_DIR "/plugins/lights.json"},
        {"files",      XWEBD_BASE_DIR "/plugins/xwplug-files",   XWEBD_BASE_DIR "/plugins/files.json"},
        {"procs",      XWEBD_BASE_DIR "/plugins/xwplug-procs",   XWEBD_BASE_DIR "/plugins/procs.json"},
        {"radio",      XWEBD_BASE_DIR "/plugins/xwplug-radio",   XWEBD_BASE_DIR "/plugins/radio.json"},
    };
    for (int i = 0; i < (int)(sizeof(plist) / sizeof(plist[0])); i++) {
        int inst = (access(plist[i].check_path, F_OK) == 0);
        char ver[48] = "";
        if (inst) read_meta_version(plist[i].meta_path, ver, sizeof(ver));
        APPEND_PRINTF(buf, pos, sizeof(buf),
            "%s{\"id\":\"%s\",\"installed\":%s,\"version\":\"%s\"}",
            i ? "," : "", plist[i].id, inst ? "true" : "false", ver);
    }
    /* 动态扫描以后新增插件的元数据文件 plugins/<id>.json（排除 xclock 和已知核心插件） */
    {
        DIR *d = opendir(XWEBD_BASE_DIR "/plugins");
        if (d) {
            struct dirent *de;
            int extra = 0;
            while ((de = readdir(d)) != NULL && extra < 32) {
                const char *nm = de->d_name;
                size_t nl = strlen(nm);
                if (nl < 6 || strcmp(nm + nl - 5, ".json") != 0) continue;
                char id[48];
                size_t idl = nl - 5;
                if (idl >= sizeof(id)) continue;
                memcpy(id, nm, idl);
                id[idl] = '\0';
                if (strcmp(id, "xclock") == 0) continue;
                int known = 0;
                for (int i = 0; i < (int)(sizeof(plist) / sizeof(plist[0])); i++) {
                    if (strcmp(plist[i].id, id) == 0) { known = 1; break; }
                }
                if (known) continue;
                char path[PATH_MAX];
                snprintf(path, sizeof(path), XWEBD_BASE_DIR "/plugins/%s", nm);
                char meta[4096];
                if (read_file_string(path, meta, sizeof(meta)) <= 0) continue;
                char ver[48] = "", pname[48] = "";
                parse_json_str(meta, "version", ver, sizeof(ver));
                parse_json_str(meta, "plugin_name", pname, sizeof(pname));
                int inst = 0;
                if (strncmp(id, "eyes-", 5) == 0) {
                    char lp[PATH_MAX];
                    snprintf(lp, sizeof(lp), XWEBD_BASE_DIR "/eyes/%s/files.list", id + 5);
                    inst = (access(lp, F_OK) == 0);
                } else {
                    char bp[PATH_MAX];
                    snprintf(bp, sizeof(bp), XWEBD_BASE_DIR "/plugins/xwplug-%s", pname[0] ? pname : id);
                    inst = (access(bp, F_OK) == 0);
                }
                APPEND_PRINTF(buf, pos, sizeof(buf),
                    ",{\"id\":\"%s\",\"installed\":%s,\"version\":\"%s\"}",
                    id, inst ? "true" : "false", ver);
                extra++;
            }
            closedir(d);
        }
    }
    APPEND_PRINTF(buf, pos, sizeof(buf), "]}");
    return send_json(fd, 200, buf);
}

#define UPD_MAX_PLUGINS 64
typedef struct {
    char id[48];
    int val;
} upd_plugin_conf_t;

static int updates_conf_load(int *auto_all, upd_plugin_conf_t *plug, int max_plug) {
    *auto_all = 0;
    int count = 0;
    FILE *f = fopen(XWEBD_BASE_DIR "/updates.conf", "r");
    if (!f) return 0;
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        int v = (atoi(eq + 1) != 0) ? 1 : 0;
        if (strcmp(line, "auto_all") == 0) {
            *auto_all = v;
        } else if (line[0] && strlen(line) < sizeof(plug[0].id)) {
            int found = -1;
            for (int i = 0; i < count; i++) {
                if (strcmp(plug[i].id, line) == 0) { found = i; break; }
            }
            if (found < 0 && count < max_plug) {
                found = count++;
                memset(&plug[found], 0, sizeof(plug[found]));
                strncpy(plug[found].id, line, sizeof(plug[found].id) - 1);
            }
            if (found >= 0) plug[found].val = v;
        }
    }
    fclose(f);
    return count;
}

static int updates_conf_save(int auto_all, const upd_plugin_conf_t *plug, int count) {
    char tmp[] = XWEBD_BASE_DIR "/.updates.conf.tmp";
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "auto_all=%d\n", auto_all ? 1 : 0);
    for (int i = 0; i < count; i++)
        fprintf(f, "%s=%d\n", plug[i].id, plug[i].val ? 1 : 0);
    fclose(f);
    rename(tmp, XWEBD_BASE_DIR "/updates.conf");
    chmod(XWEBD_BASE_DIR "/updates.conf", 0644);
    return 0;
}

static void updates_conf_set(upd_plugin_conf_t *plug, int *count, int max_plug,
                             const char *id, int val) {
    if (!id || !id[0]) return;
    for (int i = 0; i < *count; i++) {
        if (strcmp(plug[i].id, id) == 0) { plug[i].val = val ? 1 : 0; return; }
    }
    if (*count < max_plug) {
        memset(&plug[*count], 0, sizeof(plug[*count]));
        strncpy(plug[*count].id, id, sizeof(plug[*count].id) - 1);
        plug[*count].val = val ? 1 : 0;
        (*count)++;
    }
}

static int is_safe_update_plugin_id(const char *s) {
    if (!s || !s[0]) return 0;
    for (const char *p = s; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == '.')) return 0;
    }
    return 1;
}

static int send_updates_config_json(int fd, int auto_all, const upd_plugin_conf_t *plug, int count) {
    char buf[4096];
    int pos = 0;
    APPEND_PRINTF(buf, pos, sizeof(buf), "{\"ok\":true,\"auto_all\":%s,\"plugins\":{",
                  auto_all ? "true" : "false");
    for (int i = 0; i < count; i++) {
        APPEND_PRINTF(buf, pos, sizeof(buf), "%s\"%s\":%s",
                      i ? "," : "", plug[i].id, plug[i].val ? "true" : "false");
    }
    APPEND_PRINTF(buf, pos, sizeof(buf), "}}");
    return send_json(fd, 200, buf);
}

static int handle_get_updates_config(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    int auto_all = 0;
    upd_plugin_conf_t plug[UPD_MAX_PLUGINS];
    int count = updates_conf_load(&auto_all, plug, UPD_MAX_PLUGINS);
    return send_updates_config_json(fd, auto_all, plug, count);
}

static int handle_put_updates_config(int fd, const char *body, const char *query) {
    (void)query;
    if (!body || !*body) return send_error(fd, 400, "Empty request body");
    int auto_all = 0;
    upd_plugin_conf_t plug[UPD_MAX_PLUGINS];
    int count = updates_conf_load(&auto_all, plug, UPD_MAX_PLUGINS);
    int b = parse_json_bool(body, "auto_all");
    if (b >= 0) auto_all = b;

    const char *p = body;
    while ((p = strstr(p, "\"plugin_")) != NULL) {
        p += 8;
        char id[48] = "";
        int n = 0;
        while (*p && *p != '"' && n < (int)sizeof(id) - 1) {
            if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == '.')) { n = 0; break; }
            id[n++] = *p++;
        }
        if (n > 0 && *p == '"') {
            id[n] = '\0';
            const char *q = p + 1;
            while (*q == ' ' || *q == ':' || *q == '\t') q++;
            int v = -1;
            if (strncmp(q, "true", 4) == 0) v = 1;
            else if (strncmp(q, "false", 5) == 0) v = 0;
            if (v >= 0 && is_safe_update_plugin_id(id))
                updates_conf_set(plug, &count, UPD_MAX_PLUGINS, id, v);
        }
        if (*p) p++;
    }
    if (updates_conf_save(auto_all, plug, count) != 0)
        return send_error(fd, 500, "save updates config failed");
    return send_updates_config_json(fd, auto_all, plug, count);
}

static int handle_get_assistant_live(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    static char asr[256] = "", tts[256] = "";
    static long cache_sz = -1;
    static time_t cache_mt = 0;
    struct stat st;
    if (stat(XWEBD_SAIR_LOG, &st) == 0) {
        if (st.st_size != cache_sz || st.st_mtime != cache_mt) {
            asr[0] = '\0'; tts[0] = '\0';
            FILE *f = fopen(XWEBD_SAIR_LOG, "r");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                long start = (sz > 16384) ? (sz - 16384) : 0;
                fseek(f, start, SEEK_SET);
                char line[1024];
                if (start > 0) { if (!fgets(line, sizeof(line), f)) { /* ignore partial line */ } }
                while (fgets(line, sizeof(line), f)) {
                    char *p = strstr(line, "STT ");
                    if (p) {
                        char *q = strstr(p, "text='");
                        if (q) {
                            q += 6;
                            char *e = strchr(q, '\'');
                            if (e) {
                                int n = (int)(e - q);
                                if (n > (int)sizeof(asr) - 1) n = (int)sizeof(asr) - 1;
                                memcpy(asr, q, n);
                                asr[n] = '\0';
                            }
                        }
                    }
                    p = strstr(line, "TTS sentence_start: text='");
                    if (p) {
                        char *q = p + (int)strlen("TTS sentence_start: text='");
                        char *e = strchr(q, '\'');
                        if (e) {
                            int n = (int)(e - q);
                            if (n > (int)sizeof(tts) - 1) n = (int)sizeof(tts) - 1;
                            memcpy(tts, q, n);
                            tts[n] = '\0';
                        }
                    }
                }
                fclose(f);
            }
            cache_sz = st.st_size;
            cache_mt = st.st_mtime;
        }
    } else if (cache_sz != -1) {
        asr[0] = '\0'; tts[0] = '\0';
        cache_sz = -1; cache_mt = 0;
    }
    char esc_asr[1024] = "", esc_tts[1024] = "";
    json_escape(asr, esc_asr, sizeof(esc_asr));
    json_escape(tts, esc_tts, sizeof(esc_tts));
    char buf[2400];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"asr\":\"%s\",\"tts\":\"%s\"}", esc_asr, esc_tts);
    return send_json(fd, 200, buf);
}

/* ===== 用户配置备份/恢复（仅白名单配置文件，不含激活码/密钥/自定义音频） ===== */
static const char *k_cfg_backup_files[] = {
    "alarm_items.txt", "xwplug_alarm.conf", "xwplug_lights.conf",
    "xwplug_eyes.conf", "xwplug_battery.conf", "xwplug_wakecfg.conf",
    "clock/xclock.conf", NULL
};

static int cfg_backup_allowed(const char *name)
{
    for (int i = 0; k_cfg_backup_files[i]; i++)
        if (strcmp(k_cfg_backup_files[i], name) == 0) return 1;
    return 0;
}

static void b64_encode(const unsigned char *src, int len, char *dst)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i = 0, o = 0;
    while (i < len) {
        int a = src[i++];
        int has_b = (i < len);
        int b = has_b ? src[i++] : 0;
        int has_c = (i < len);
        int c = has_c ? src[i++] : 0;
        dst[o++] = t[(a >> 2) & 63];
        dst[o++] = t[((a & 3) << 4) | ((b >> 4) & 15)];
        dst[o++] = has_b ? t[((b & 15) << 2) | ((c >> 6) & 3)] : '=';
        dst[o++] = has_c ? t[c & 63] : '=';
    }
    dst[o] = '\0';
}

static int handle_get_backup_config(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    size_t cap = 65536;
    unsigned char *bundle = (unsigned char *)malloc(cap);
    if (!bundle) return send_error(fd, 500, "out of memory");
    int len = 0;
    const char *magic = "XIAOZHI_BACKUP_V1\n";
    int mlen = (int)strlen(magic);
    memcpy(bundle + len, magic, (size_t)mlen); len += mlen;
    for (int i = 0; k_cfg_backup_files[i]; i++) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), XWEBD_BASE_DIR "/%s", k_cfg_backup_files[i]);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz < 0 || sz > 16384 || len + (int)sz + 128 > (int)cap) { fclose(f); continue; }
        char hdr[160];
        int hn = snprintf(hdr, sizeof(hdr), "@@FILE %s %ld\n", k_cfg_backup_files[i], sz);
        memcpy(bundle + len, hdr, (size_t)hn); len += hn;
        if (sz > 0) {
            size_t rn = fread(bundle + len, 1, (size_t)sz, f);
            len += (int)rn;
            if (rn != (size_t)sz) { /* 读取不完整则跳过该文件（已写入头部，简单截断回退） */
                len -= hn + (int)rn;
            }
        }
        fclose(f);
        bundle[len++] = '\n';
    }
    int blen = 4 * ((len + 2) / 3);
    char *b64 = (char *)malloc((size_t)blen + 1);
    char *out = (char *)malloc((size_t)blen + 512);
    if (!b64 || !out) { free(bundle); free(b64); free(out); return send_error(fd, 500, "out of memory"); }
    b64_encode(bundle, len, b64);
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    char fname[64];
    snprintf(fname, sizeof(fname), "xiaozhi_backup_%04d%02d%02d-%02d%02d%02d.bak",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    snprintf(out, (size_t)blen + 512, "{\"ok\":true,\"filename\":\"%s\",\"size\":%d,\"backup\":\"%s\"}",
             fname, len, b64);
    send_json(fd, 200, out);
    free(out); free(b64); free(bundle);
    return 0;
}

static int handle_post_restore_config(int fd, const char *body, const char *query) {
    (void)query;
    char name[64] = "";
    if (!body || parse_json_str(body, "name", name, sizeof(name)) != 0 ||
        strcmp(name, ".config_restore.tmp") != 0)
        return send_error(fd, 400, "invalid backup upload name");
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), XWEBD_BASE_DIR "/.config_restore.tmp");
    FILE *f = fopen(tmp, "rb");
    if (!f) return send_error(fd, 404, "backup upload not found");
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 65536) { fclose(f); unlink(tmp); return send_error(fd, 400, "backup size invalid"); }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); unlink(tmp); return send_error(fd, 500, "out of memory"); }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { free(buf); unlink(tmp); return send_error(fd, 400, "backup read failed"); }
    buf[got] = '\0';
    const char *magic = "XIAOZHI_BACKUP_V1\n";
    int mlen = (int)strlen(magic);
    const char *p = buf, *end = buf + got;
    if (got < (size_t)mlen || memcmp(p, magic, (size_t)mlen) != 0) {
        free(buf); unlink(tmp); return send_error(fd, 400, "backup format invalid");
    }
    p += mlen;
    int restored = 0, bad = 0;
    while (p < end) {
        if (*p == '\n' || *p == '\r') { p++; continue; }
        if (end - p < 8 || strncmp(p, "@@FILE ", 7) != 0) { bad = 1; break; }
        p += 7;
        const char *le = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (!le) { bad = 1; break; }
        char fname[80]; int flen = 0;
        const char *q = p;
        while (q < le && *q != ' ' && flen < (int)sizeof(fname) - 1) fname[flen++] = *q++;
        fname[flen] = '\0';
        if (q >= le || *q != ' ') { bad = 1; break; }
        long flen_val = strtol(q + 1, NULL, 10);
        p = le + 1;
        if (flen_val < 0 || flen_val > 16384 || end - p < flen_val) { bad = 1; break; }
        if (!cfg_backup_allowed(fname)) { bad = 1; break; }
        char dst[PATH_MAX], dtmp[PATH_MAX];
        snprintf(dst, sizeof(dst), XWEBD_BASE_DIR "/%s", fname);
        snprintf(dtmp, sizeof(dtmp), "%s.tmp", dst);
        FILE *o = fopen(dtmp, "wb");
        if (!o) { bad = 1; break; }
        size_t wn = (flen_val > 0) ? fwrite(p, 1, (size_t)flen_val, o) : 0;
        fclose(o);
        if (wn != (size_t)flen_val || rename(dtmp, dst) != 0) { unlink(dtmp); bad = 1; break; }
        restored++;
        p += flen_val;
        if (p < end && *p == '\n') p++;
    }
    free(buf);
    unlink(tmp);
    if (bad) {
        char msg[128];
        snprintf(msg, sizeof(msg), "{\"error\":\"backup format invalid near file %d\"}", restored);
        return send_json(fd, 400, msg);
    }
    if (restored == 0) return send_error(fd, 400, "no config found in backup");
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"restored\":%d}", restored);
    return send_json(fd, 200, resp);
}

static int handle_post_system_repair(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    const char *execs[] = {
        XWEBD_SAIR_BIN, XWEBD_BASE_DIR "/xwebd",
        XWEBD_BASE_DIR "/clock/xclock", XWEBD_BASE_DIR "/clock/xclock_supervisor.sh",
        XWEBD_BASE_DIR "/wakecfg", XWEBD_BASE_DIR "/eventlogd",
        XWEBD_BASE_DIR "/eventlogd_init.sh", XWEBD_BASE_DIR "/memwatch.sh",
        XWEBD_BASE_DIR "/boot_watchdog.sh", XWEBD_BASE_DIR "/watchdog_guard.sh",
        XWEBD_BASE_DIR "/menu_plugin_apply.sh", XWEBD_BASE_DIR "/dui_auth_patch.sh",
        XWEBD_TEST_SH, NULL
    };
    for (int i = 0; execs[i]; i++) {
        if (access(execs[i], F_OK) == 0) chmod(execs[i], 0755);
    }
    if (access(XWEBD_BASE_DIR "/wxbridge.enabled", F_OK) != 0) {
        int fd2 = open(XWEBD_BASE_DIR "/wxbridge.enabled", O_WRONLY | O_CREAT, 0644);
        if (fd2 >= 0) { ssize_t w = write(fd2, "1\n", 2); (void)w; close(fd2); }
    }
    /* copy saveprofile to /tmp */
    int in = open(XWEBD_BASE_DIR "/saveprofile.txt", O_RDONLY);
    if (in >= 0) {
        int out = open("/tmp/saveprofile.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out >= 0) {
            char cbuf[512];
            ssize_t n;
            while ((n = read(in, cbuf, sizeof(cbuf))) > 0) {
                ssize_t off = 0;
                while (off < n) { ssize_t w = write(out, cbuf + off, n - off); if (w <= 0) break; off += w; }
            }
            close(out);
        }
        close(in);
    }
    /* ensure test.sh has boot profile copy line */
    if (access(XWEBD_TEST_SH, F_OK) == 0) {
        FILE *tf = fopen(XWEBD_TEST_SH, "r");
        int has_line = 0;
        if (tf) {
            char l[512];
            while (fgets(l, sizeof(l), tf)) { if (strstr(l, "saveprofile.txt /tmp/saveprofile.txt")) { has_line = 1; break; } }
            fclose(tf);
        }
        if (!has_line) {
            FILE *af = fopen(XWEBD_TEST_SH, "a");
            if (af) {
                fputs("\n# DUI auth profile copy\n[ -f /var/upgrade/saveprofile.txt ] && cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt\n", af);
                fclose(af);
            }
        }
        chmod(XWEBD_TEST_SH, 0755);
    }
    if (access(XWEBD_BASE_DIR "/dui_auth_patch.sh", R_OK) == 0)
        system("sh /var/upgrade/dui_auth_patch.sh >/dev/null 2>&1");
    if (access(XWEBD_BASE_DIR "/saveprofile.txt", R_OK) == 0)
        system("cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt 2>/dev/null");
    return send_json(fd, 200, "{\"ok\":true,\"message\":\"系统修复完成：已检查授权文件、DUI 兼容补丁、启动项与运行权限\"}");
}

static int handle_get_config(int fd, const char *body, const char *query) {
    char esc_mode[64] = "";
    char esc_custom[512] = "";
    json_escape(g_persist_github_proxy_mode, esc_mode, sizeof(esc_mode));
    json_escape(g_persist_github_proxy_custom, esc_custom, sizeof(esc_custom));
    char buf[768];
    snprintf(buf, sizeof(buf),
             "{\"upload_max_mb\":%d,\"log_level\":\"%s\",\"log_download\":%d,"
             "\"github_proxy_mode\":\"%s\",\"github_proxy_custom\":\"%s\"}",
             g_upload_max_mb,
             g_plog_level == 3 ? "DEBUG" : g_plog_level == 2 ? "INFO" : g_plog_level == 1 ? "WARN" : "ERROR",
             g_log_download ? 1 : 0,
             esc_mode, esc_custom);
    return send_json(fd, 200, buf);
}

static int handle_put_config(int fd, const char *body, const char *query) {
    if (!body || !*body) return send_error(fd, 400, "Empty request body");

    int upload_mb = -1;
    int log_download = -1;
    char log_level[16] = {0};
    int has_changes = 0;

    if (parse_json_int(body, "upload_max_mb", &upload_mb) == 0) {
        if (upload_mb < 1 || upload_mb > 100) return send_error(fd, 400, "upload_max_mb must be 1-100");
        g_upload_max_mb = upload_mb;
        has_changes = 1;
    }
    if (parse_json_int(body, "log_download", &log_download) == 0) {
        if (log_download != 0 && log_download != 1) return send_error(fd, 400, "log_download must be 0 or 1");
        g_log_download = log_download;
        save_persist_conf();
        has_changes = 1;
    }
    if (parse_json_str(body, "log_level", log_level, sizeof(log_level)) == 0) {
        if (strcmp(log_level, "DEBUG") != 0 && strcmp(log_level, "INFO") != 0 &&
            strcmp(log_level, "WARN") != 0 && strcmp(log_level, "ERROR") != 0)
            return send_error(fd, 400, "Invalid log_level");
        if (strcmp(log_level, "DEBUG") == 0) g_plog_level = 3;
        else if (strcmp(log_level, "INFO") == 0) g_plog_level = 2;
        else if (strcmp(log_level, "WARN") == 0) g_plog_level = 1;
        else g_plog_level = 0;
        has_changes = 1;
    }

    {
        char proxy_mode[24] = {0};
        char proxy_custom[256] = {0};
        int has_mode = (parse_json_str(body, "github_proxy_mode", proxy_mode, sizeof(proxy_mode)) == 0);
        int has_custom = (parse_json_str(body, "github_proxy_custom", proxy_custom, sizeof(proxy_custom)) == 0);
        if (has_mode) {
            if (strcmp(proxy_mode, "direct") != 0 &&
                strcmp(proxy_mode, "ghproxy") != 0 &&
                strcmp(proxy_mode, "ghproxy_com") != 0 &&
                strcmp(proxy_mode, "ghfast") != 0 &&
                strcmp(proxy_mode, "custom") != 0)
                return send_error(fd, 400, "Invalid github_proxy_mode");
        }
        if (has_custom && proxy_custom[0]) {
            if (strncmp(proxy_custom, "http://", 7) != 0 && strncmp(proxy_custom, "https://", 8) != 0)
                return send_error(fd, 400, "github_proxy_custom must start with http:// or https://");
            for (const char *q = proxy_custom; *q; q++) {
                if (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
                    return send_error(fd, 400, "github_proxy_custom contains whitespace");
            }
        }
        if (has_mode) {
            strncpy(g_persist_github_proxy_mode, proxy_mode, sizeof(g_persist_github_proxy_mode) - 1);
            g_persist_github_proxy_mode[sizeof(g_persist_github_proxy_mode) - 1] = '\0';
            has_changes = 1;
        }
        if (has_custom) {
            strncpy(g_persist_github_proxy_custom, proxy_custom, sizeof(g_persist_github_proxy_custom) - 1);
            g_persist_github_proxy_custom[sizeof(g_persist_github_proxy_custom) - 1] = '\0';
            has_changes = 1;
        }
        if (has_mode || has_custom) save_persist_conf();
    }

    if (!has_changes) return send_error(fd, 400, "No valid config fields provided");
    return send_json(fd, 200, "{\"ok\":true}");
}

/* ===== API处理函数: 系统 ===== */

static int handle_get_system(int fd, const char *body, const char *query) {
    char buf[XWEBD_RESP_BUF_SIZE];
    int len = 0;

    char model[64] = "Unknown", kernel[64] = "Unknown", cpu[128] = "";
    long mem_total = 0, mem_free = 0, mem_cached = 0;
    double uptime = 0;
    int battery = -1;
    int wifi_connected = 0;
    char wifi_ip[64] = "";
    long disk_total = 0, disk_used = 0, disk_free = 0;
    int assistant_installed = 0, assistant_running = 0;
    char assistant_version[32] = "";
    int cpu_usage = -1;
    int key_backlight = -1;

    read_proc_line("/proc/device-tree/model", model, sizeof(model));
    read_proc_line("/proc/version", kernel, sizeof(kernel));

    {
        FILE *f = fopen("/proc/cpuinfo", "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "model name", 10) == 0 || strncmp(line, "Processor", 9) == 0) {
                    char *p = strchr(line, ':');
                    if (p) { p++; while (*p == ' ' || *p == '\t') p++; char *nl = strchr(p, '\n'); if (nl) *nl = '\0'; strncpy(cpu, p, sizeof(cpu) - 1); }
                    break;
                }
            }
            fclose(f);
        }
    }

    {
        FILE *f = fopen("/proc/meminfo", "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "MemTotal:", 9) == 0) mem_total = atol(line + 9);
                else if (strncmp(line, "MemFree:", 8) == 0) mem_free = atol(line + 8);
                else if (strncmp(line, "Cached:", 7) == 0) mem_cached = atol(line + 7);
            }
            fclose(f);
        }
    }

    {
        char buf2[64];
        if (read_file_string("/proc/uptime", buf2, sizeof(buf2)) > 0) {
            char *sp = strchr(buf2, ' ');
            if (sp) *sp = '\0';
            /* (2026-08-31 实测定论: 本机 uclibc atof/strtod 恒返 0——探针
             * atof("447.37")=0.000 而 printf 正常; 旧版 uptime_s 一直为 0 即此因。
             * 手动整数解析, 秒级精度足够) */
            sp = strchr(buf2, '.');
            if (sp) *sp = '\0';
            uptime = atoi(buf2);
        }
    }
    {
        /* 电池 sysfs 固定路径启动时探测一次(2026-08-31 性能优化):
         * 三个路径在本机都存在时短路 popen——popen=fork+exec busybox cat/head,
         * /api/system 被 5s 轮询, 每5秒 fork 一次是大开销 */
        static int s_batt_checked = 0;
        static const char *s_batt_path = NULL;
        static const char *batt_paths[] = {
            "/sys/class/power_supply/battery/capacity",
            "/sys/class/power_supply/bq27520/capacity",
            "/sys/class/power_supply/max170xx_battery/capacity"
        };
        if (!s_batt_checked) {
            s_batt_checked = 1;
            for (int i = 0; i < 3; i++)
                if (access(batt_paths[i], R_OK) == 0) { s_batt_path = batt_paths[i]; break; }
        }
        char buf2[16];
        int got = 0;
        if (s_batt_path) {
            got = read_file_string(s_batt_path, buf2, sizeof(buf2)) > 0;
        } else {
            got = 0;
        }
        if (got) {
            battery = atoi(buf2);
        } else if (!s_batt_path) {
            /* 固定路径全部缺失: 维持 popen 通配回退(行为不变) */
            FILE *pf = popen("cat /sys/class/power_supply/*/capacity 2>/dev/null | head -1", "r");
            if (pf) {
                if (fgets(buf2, sizeof(buf2), pf)) {
                    int val = atoi(buf2);
                    if (val > 0) battery = val;
                }
                pclose(pf);
            }
        }
    }

    {
        int sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock >= 0) {
            struct ifreq ifr;
            memset(&ifr, 0, sizeof(ifr));
            strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
            if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP) && (ifr.ifr_flags & IFF_RUNNING)) {
                wifi_connected = 1;
                if (ioctl(sock, SIOCGIFADDR, &ifr) == 0) {
                    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
                    strncpy(wifi_ip, inet_ntoa(sin->sin_addr), sizeof(wifi_ip) - 1);
                }
            }
            close(sock);
        }
        if (!wifi_connected) {
            /* popen 回退短路(2026-08-31): 启动时探测一次 ioctl 是否可用;
             * 可用而未连=wifi 真断了, popen 再跑结果一样(浪费 fork+exec) */
            static int s_ioctl_ok = -1;
            if (s_ioctl_ok < 0) {
                int probe = socket(AF_INET, SOCK_DGRAM, 0);
                struct ifreq ifr;
                memset(&ifr, 0, sizeof(ifr));
                strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
                s_ioctl_ok = (probe >= 0 && ioctl(probe, SIOCGIFFLAGS, &ifr) == 0) ? 1 : 0;
                if (probe >= 0) close(probe);
            }
            if (!s_ioctl_ok) {
            FILE *fp = popen("ifconfig wlan0 2>/dev/null | grep -qE 'inet addr:|inet [0-9]' && echo yes || echo no", "r");
            if (fp) {
                char tmp[8];
                if (fgets(tmp, sizeof(tmp), fp) && strncmp(tmp, "yes", 3) == 0) {
                    wifi_connected = 1;
                    if (!wifi_ip[0]) {
                        pclose(fp);
                        fp = popen("ifconfig wlan0 2>/dev/null | grep -oE 'inet addr:[0-9.]+|inet [0-9.]+' | grep -oE '[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+'", "r");
                        if (fp) {
                            if (fgets(wifi_ip, sizeof(wifi_ip), fp)) {
                                char *nl = strchr(wifi_ip, '\n');
                                if (nl) *nl = '\0';
                            }
                            pclose(fp);
                        }
                        fp = NULL;
                    }
                }
                if (fp) pclose(fp);
            }
            }
        }
    }

    {
        /* statvfs 5s 缓存: jffs2 上有额外开销, 5s 内磁盘变化对状态展示无感知差异 */
        static time_t s_sv_ts = 0;
        static long s_total = 0, s_free = 0;
        time_t now = time(NULL);
        if (s_sv_ts == 0 || now - s_sv_ts >= 5) {
            struct statvfs st;
            if (statvfs(XWEBD_BASE_DIR, &st) == 0) {
                s_total = (long)((long long)st.f_blocks * st.f_bsize / 1024);
                s_free = (long)((long long)st.f_bavail * st.f_bsize / 1024);
                s_sv_ts = now;
            }
        }
        disk_total = s_total;
        disk_free = s_free;
        disk_used = disk_total - disk_free;
    }

    if (access(XWEBD_SAIR_BIN, X_OK) == 0) {
        assistant_installed = 1;
        if (find_pid_by_name("sair_main") > 0 || find_pid_by_name("sair") > 0)
            assistant_running = 1;
    }

    cpu_sample_update();
    cpu_usage = g_cached_cpu_usage;

    {
        char bl_buf[8] = {0};
        if (read_file_string("/sys/class/input/input2/bl_onoff", bl_buf, sizeof(bl_buf)) > 0) {
            key_backlight = (bl_buf[0] == '1') ? 1 : 0;
        }
    }

    int temp_c = -1;
    char load_avg[64] = "";
    {
        const char *zones[] = {
            "/sys/class/thermal/thermal_zone0/temp",
            "/sys/class/thermal/thermal_zone1/temp",
            "/sys/devices/virtual/thermal/thermal_zone0/temp",
            NULL
        };
        for (int zi = 0; zones[zi]; zi++) {
            char tb[32] = "";
            if (read_file_string(zones[zi], tb, sizeof(tb)) > 0) {
                int raw = atoi(tb);
                if (raw > 200) raw = (raw + 500) / 1000;
                if (raw >= -20 && raw <= 150) { temp_c = raw; break; }
            }
        }
        FILE *lf = fopen("/proc/loadavg", "r");
        if (lf) {
            if (fgets(load_avg, sizeof(load_avg), lf)) {
                char *nl = strchr(load_avg, '\n');
                if (nl) *nl = '\0';
            }
            fclose(lf);
        }
    }

    char esc_model[128], esc_kernel[128], esc_cpu[256], esc_wifi_ip[64];
    char esc_load[96] = "";
    json_escape(model, esc_model, sizeof(esc_model));
    json_escape(kernel, esc_kernel, sizeof(esc_kernel));
    json_escape(cpu, esc_cpu, sizeof(esc_cpu));
    json_escape(wifi_ip, esc_wifi_ip, sizeof(esc_wifi_ip));
    json_escape(load_avg, esc_load, sizeof(esc_load));

    len = snprintf(buf, sizeof(buf),
        "{\"model\":\"%s\",\"kernel\":\"%s\",\"cpu\":\"%s\","
        "\"mem_total_kb\":%ld,\"mem_free_kb\":%ld,\"mem_cached_kb\":%ld,"
        "\"uptime_s\":%.0f,\"battery_cap\":%d,"
        "\"wifi_connected\":%s,\"wifi_ip\":\"%s\","
        "\"disk_total_kb\":%ld,\"disk_used_kb\":%ld,\"disk_free_kb\":%ld,"
        "\"assistant_installed\":%s,\"assistant_running\":%s,\"assistant_version\":\"%s\","
        "\"cpu_usage\":%d,\"temp_c\":%d,\"load_avg\":\"%s\",\"key_backlight\":%d}",
        esc_model, esc_kernel, esc_cpu,
        mem_total, mem_free, mem_cached,
        uptime, battery,
        wifi_connected ? "true" : "false", esc_wifi_ip,
        disk_total, disk_used, disk_free,
        assistant_installed ? "true" : "false", assistant_running ? "true" : "false", assistant_version,
        cpu_usage, temp_c, esc_load, key_backlight);

    return send_response(fd, 200, "application/json", buf, len);
}

/* /api/logs 响应缓存(2026-08-31 性能优化):
 * 面板SSE每5s拉一次全量日志, 空闲时日志无新增也要走 jffs2 尾部64KB读取
 * +解压+逐行JSON重建(单核A5上持续3-8%CPU, 设备空闲发烫主因之一)。
 * worker单线程, 以 (source,lines,level)+两日志文件 size/mtime 为键缓存
 * 响应体, 文件未变直接复用——空闲时成本降为两次 stat。 */
typedef struct {
    int valid;
    int source;
    int lines;
    char level;
    long sz[2];
    long mt[2];
    char *body;   /* malloc 的完整 JSON 体 */
} logs_cache_t;
static logs_cache_t s_logs_cache[2];

static int handle_get_logs(int fd, const char *body, const char *query) {
    int lines = 100;
    char level_filter = 0;
    int source = 0;

    if (query) {
        const char *p;
        p = strstr(query, "lines=");
        if (p) lines = atoi(p + 6);
        if (lines <= 0) lines = 100;
        if (lines > 500) lines = 500;
        p = strstr(query, "level=");
        if (p) level_filter = *(p + 6);
        p = strstr(query, "source=");
        if (p) source = atoi(p + 7);
    }

    const char *log_paths[] = {
        "/var/upgrade/xiaozhi.log",
        "/var/upgrade/xwebd.log"
    };
    const char *log_names[] = {"sair", "xwebd"};
    int log_count = (source >= 1 && source <= 2) ? 1 : 2;
    int start_idx = (source >= 1 && source <= 2) ? source - 1 : 0;

    /* 键比对: 两文件(本请求涉及部分)的 size/mtime 均未变即命中 */
    long key_sz[2] = {-1, -1}, key_mt[2] = {-1, -1};
    {
        struct stat st;
        for (int i = 0; i < log_count; i++) {
            int idx = start_idx + i;
            if (stat(log_paths[idx], &st) == 0) {
                key_sz[idx] = st.st_size;
                key_mt[idx] = st.st_mtime;
            }
        }
    }
    logs_cache_t *slot = &s_logs_cache[(source >= 1 && source <= 2) ? source - 1 : 0];
    if (slot->valid && slot->source == source && slot->lines == lines &&
        slot->level == level_filter &&
        slot->sz[0] == key_sz[0] && slot->mt[0] == key_mt[0] &&
        slot->sz[1] == key_sz[1] && slot->mt[1] == key_mt[1]) {
        return send_json(fd, 200, slot->body);
    }

    char *buf = malloc(XWEBD_RESP_BUF_SIZE * 4);
    if (!buf) return send_error(fd, 500, "Out of memory");
    int buf_pos = 0;
    int buf_size = XWEBD_RESP_BUF_SIZE * 4;
    APPEND_PRINTF(buf, buf_pos, buf_size, "{\"logs\":[");

    int total_lines = 0;
    int written = 0;

    for (int li = 0; li < log_count && total_lines < lines; li++) {
        int idx = start_idx + li;
        FILE *f = fopen(log_paths[idx], "r");
        if (!f) continue;

        fseek(f, 0, SEEK_END);
        long file_size = ftell(f);

        int want_lines = lines - total_lines;
        long read_start = 0;
        if (file_size > 65536) read_start = file_size - 65536;
        fseek(f, read_start, SEEK_SET);

        char line[512];
        char **ring = malloc(sizeof(char*) * want_lines);
        int *ring_level = malloc(sizeof(int) * want_lines);
        int ring_count = 0;
        if (!ring || !ring_level) {
            if (ring) free(ring);
            if (ring_level) free(ring_level);
            fclose(f);
            continue;
        }

        while (fgets(line, sizeof(line), f)) {
            int line_len = strlen(line);
            while (line_len > 0 && (line[line_len-1] == '\n' || line[line_len-1] == '\r'))
                line[--line_len] = '\0';

            char line_level = 0;
            char *lb = strchr(line, '[');
            if (lb) {
                char *rb = strchr(lb + 1, ']');
                if (rb && rb > lb + 1) {
                    char *lb2 = strchr(rb + 1, '[');
                    if (lb2) {
                        char *rb2 = strchr(lb2 + 1, ']');
                        if (rb2 && rb2 == lb2 + 2) line_level = *(lb2 + 1);
                    }
                }
            }

            if (level_filter) {
                char effective_level = line_level ? line_level : 'I';
                if (effective_level != level_filter) continue;
            }

            if (ring_count < want_lines) {
                ring[ring_count] = strdup(line);
                ring_level[ring_count] = line_level;
                ring_count++;
            } else {
                free(ring[0]);
                memmove(ring, ring + 1, sizeof(char*) * (want_lines - 1));
                memmove(ring_level, ring_level + 1, sizeof(int) * (want_lines - 1));
                ring[want_lines - 1] = strdup(line);
                ring_level[want_lines - 1] = line_level;
            }
        }
        fclose(f);

        for (int i = 0; i < ring_count && total_lines < lines; i++) {
            if (written > 0) APPEND_PRINTF(buf, buf_pos, buf_size, ",");
            const char *lvl = "INFO";
            switch (ring_level[i]) {
                case 'E': lvl = "ERROR"; break;
                case 'W': lvl = "WARN"; break;
                case 'I': lvl = "INFO"; break;
                case 'D': lvl = "DEBUG"; break;
            }
            char escaped[1024];
            int ep = 0;
            for (const char *s = ring[i]; *s && ep < (int)sizeof(escaped) - 2; s++) {
                if (*s == '"' || *s == '\\') escaped[ep++] = '\\';
                escaped[ep++] = *s;
            }
            escaped[ep] = '\0';
            APPEND_PRINTF(buf, buf_pos, buf_size,
                "{\"source\":\"%s\",\"level\":\"%s\",\"text\":\"%s\"}",
                log_names[idx], lvl, escaped);
            written++;
            total_lines++;
            free(ring[i]);
        }
        free(ring);
        free(ring_level);
    }

    APPEND_PRINTF(buf, buf_pos, buf_size, "],\"count\":%d}", total_lines);
    int ret = send_json(fd, 200, buf);

    /* 存入缓存槽(替换旧体) */
    if (slot->body) free(slot->body);
    slot->body = buf;
    slot->valid = 1;
    slot->source = source;
    slot->lines = lines;
    slot->level = level_filter;
    slot->sz[0] = key_sz[0]; slot->mt[0] = key_mt[0];
    slot->sz[1] = key_sz[1]; slot->mt[1] = key_mt[1];
    return ret;
}

static int handle_get_services(int fd, const char *body, const char *query) {
    int telnet_running = (find_pid_by_name("telnetd") > 0 || find_pid_by_cmdline("telnetd") > 0);
    int watchdog_exists = (access(XWEBD_WATCHDOG_SH, X_OK) == 0);
    int watchdog_running = (find_pid_by_name("boot_watchdog") > 0 || find_pid_by_cmdline("boot_watchdog.sh") > 0);
    int xwebd_autostart = 0;
    {
        char buf2[1024];
        int n = read_file_string(XWEBD_TEST_SH, buf2, sizeof(buf2));
        if (n > 0 && strstr(buf2, "xwebd")) xwebd_autostart = 1;
    }
    int sair_installed = (access(XWEBD_SAIR_BIN, X_OK) == 0);
    int sair_running = (find_pid_by_name("sair_main") > 0 || find_pid_by_name("sair") > 0);
    int xwebd_running = (find_pid_by_name("xwebd") > 0);
    int usb_lun_enabled = 0;
    int usb_lun_supported = (access("/sys/class/android_usb/android0/f_mass_storage/lun0/file", F_OK) == 0);
    {
        char lun_buf[256] = "";
        int lf = open("/sys/class/android_usb/android0/f_mass_storage/lun0/file", O_RDONLY);
        if (lf >= 0) {
            int nr = read(lf, lun_buf, sizeof(lun_buf) - 1);
            close(lf);
            if (nr > 0) {
                lun_buf[nr] = '\0';
                while (nr > 0 && (lun_buf[nr-1] == '\n' || lun_buf[nr-1] == '\r')) lun_buf[--nr] = '\0';
                usb_lun_enabled = (lun_buf[0] != '\0');
            }
        }
    }
    /* 灯控聚合插件(2026-08-31): led/key_backlight 状态插件在线时取插件(含其
     * 自有持久化), 离线回落内置读法; 屏幕背光状态不经此接口(panel 走 /api/backlight) */
    int led_enabled = (g_persist_led < 0) ? 1 : g_persist_led;
    int precache_enabled = g_persist_precache;
    int key_backlight_enabled = -1;
    {
        char pr[512];
        if (xwplug_is_online("lights") &&
            xwplug_request("lights", "GET", "state", NULL, 0, pr, sizeof(pr)) == 200) {
            const char *led_p = strstr(pr, "\"led\":");
            if (led_p) {
                const char *end = strchr(led_p, '}');
                if (end) {
                    if (strstr(led_p, "null") && strstr(led_p, "null") < end) led_enabled = 1;
                    else led_enabled = (strstr(led_p, "true") && strstr(led_p, "true") < end) ? 1 : 0;
                }
            }
            const char *kb_p = strstr(pr, "\"key_backlight\":");
            if (kb_p) {
                const char *end = strchr(kb_p, '}');
                if (end) {
                    if (strstr(kb_p, "null") && strstr(kb_p, "null") < end) key_backlight_enabled = -1;
                    else key_backlight_enabled = (strstr(kb_p, "true") && strstr(kb_p, "true") < end) ? 1 : 0;
                }
            }
        } else {
            char bl_buf[8] = {0};
            if (read_file_string("/sys/class/input/input2/bl_onoff", bl_buf, sizeof(bl_buf)) > 0) {
                key_backlight_enabled = (bl_buf[0] == '1') ? 1 : 0;
            }
        }
    }

    int mqtt_enabled = (access(XWEBD_BASE_DIR "/wxbridge.enabled", F_OK) == 0);
    int mqtt_running = (find_pid_by_name_scan("mqtt_handle.bin") > 0);

    char esc_ws_url[512] = "";
    json_escape(g_persist_custom_ws_url, esc_ws_url, sizeof(esc_ws_url));
    char esc_gh_mode[64] = "";
    char esc_gh_custom[512] = "";
    json_escape(g_persist_github_proxy_mode, esc_gh_mode, sizeof(esc_gh_mode));
    json_escape(g_persist_github_proxy_custom, esc_gh_custom, sizeof(esc_gh_custom));

    char buf[1536];
    int len = snprintf(buf, sizeof(buf),
        "{\"telnet\":{\"running\":%s},"
        "\"boot_watchdog\":{\"deployed\":%s,\"running\":%s},"
        "\"xwebd\":{\"running\":%s,\"autostart\":%s},"
        "\"sair\":{\"installed\":%s,\"running\":%s},"
        "\"usb_lun\":{\"enabled\":%s,\"supported\":%s},"
        "\"mqtt\":{\"enabled\":%s,\"running\":%s},"
        "\"led\":{\"enabled\":%s},"
        "\"audio_precache\":{\"enabled\":%s},"
        "\"custom_ws_url\":\"%s\","
        "\"github_proxy_mode\":\"%s\",\"github_proxy_custom\":\"%s\","
        "\"key_backlight\":{\"enabled\":%s}}",
        telnet_running ? "true" : "false",
        watchdog_exists ? "true" : "false", watchdog_running ? "true" : "false",
        xwebd_running ? "true" : "false", xwebd_autostart ? "true" : "false",
        sair_installed ? "true" : "false", sair_running ? "true" : "false",
        usb_lun_enabled ? "true" : "false",
        usb_lun_supported ? "true" : "false",
        mqtt_enabled ? "true" : "false",
        mqtt_running ? "true" : "false",
        led_enabled ? "true" : "false",
        precache_enabled ? "true" : "false",
        esc_ws_url,
        esc_gh_mode, esc_gh_custom,
        key_backlight_enabled == -1 ? "null" : (key_backlight_enabled ? "true" : "false"));
    return send_response(fd, 200, "application/json", buf, len);
}







static void save_persist_conf(void) {
    char buf[2048];
    int len = snprintf(buf, sizeof(buf),
                       "usb_lun=%d\ntelnet=%d\nled=%d\nprecache=%d\ncustom_ws_url=%s\n"
                       "github_proxy_mode=%s\ngithub_proxy_custom=%s\nlog_download=%d\n",
                       g_persist_usb_lun >= 0 ? g_persist_usb_lun : 0,
                       g_persist_telnet >= 0 ? g_persist_telnet : 1,
                       g_persist_led >= 0 ? g_persist_led : 1,
                       g_persist_precache,
                       g_persist_custom_ws_url,
                       g_persist_github_proxy_mode,
                       g_persist_github_proxy_custom,
                       g_log_download ? 1 : 0);
    char tmp_path[256];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", XWEBD_PERSIST_CONF);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        if (write(fd, buf, len) == len) {
            close(fd);
            if (rename(tmp_path, XWEBD_PERSIST_CONF) != 0) {
                XLOG_E(TAG, "重命名persist配置失败: %s", strerror(errno));
                unlink(tmp_path);
            } else {
                XLOG_I(TAG, "持久化配置已保存");
            }
        } else {
            close(fd);
            unlink(tmp_path);
            XLOG_E(TAG, "写入persist配置不完整");
        }
    }
}

static void load_persist_conf(void) {
    char buf[2048];
    int n = read_file_string(XWEBD_PERSIST_CONF, buf, sizeof(buf));
    if (n <= 0) return;
    char *p;
    p = strstr(buf, "usb_lun=");
    if (p) g_persist_usb_lun = atoi(p + 8);
    p = strstr(buf, "telnet=");
    if (p) g_persist_telnet = atoi(p + 7);
    p = strstr(buf, "led=");
    if (p) g_persist_led = atoi(p + 4);
    p = strstr(buf, "precache=");
    if (p) g_persist_precache = atoi(p + 9);
    /* transport_mode/bl_enable/bl_value 键已废弃(2026-08-30 移除MQTT路线 + 背光插件化),
     * 旧文件孤儿行忽略; 背光持久化由 xwplug-backlight 自有 conf 负责 */

    p = strstr(buf, "custom_ws_url=");
    if (p) {
        p += 14;
        int i = 0;
        while (*p && *p != '\n' && *p != '\r' && i < (int)sizeof(g_persist_custom_ws_url) - 1)
            g_persist_custom_ws_url[i++] = *p++;
        g_persist_custom_ws_url[i] = '\0';
    }
    p = strstr(buf, "github_proxy_mode=");
    if (p) {
        p += 18;
        int i = 0;
        while (*p && *p != '\n' && *p != '\r' && i < (int)sizeof(g_persist_github_proxy_mode) - 1)
            g_persist_github_proxy_mode[i++] = *p++;
        g_persist_github_proxy_mode[i] = '\0';
    }
    p = strstr(buf, "github_proxy_custom=");
    if (p) {
        p += 20;
        int i = 0;
        while (*p && *p != '\n' && *p != '\r' && i < (int)sizeof(g_persist_github_proxy_custom) - 1)
            g_persist_github_proxy_custom[i++] = *p++;
        g_persist_github_proxy_custom[i] = '\0';
    }
    p = strstr(buf, "log_download=");
    if (p) g_log_download = atoi(p + 13) ? 1 : 0;
}

static void apply_persist_conf(void) {
    if (g_persist_telnet >= 0) {
        if (!g_persist_telnet) {
            kill_pids_by_cmdline("telnetd");
            XLOG_I(TAG, "恢复Telnet: 关闭");
        } else if (find_pid_by_name("telnetd") <= 0 && find_pid_by_cmdline("telnetd") <= 0) {
            /* 持久开启态开机自启(原版仅 test.sh 拉起, test.sh 缺失时开机无 telnet) */
            system("/bin/busybox telnetd -p 23 -l /bin/sh </dev/null >/dev/null 2>&1 &");
            XLOG_I(TAG, "恢复Telnet: 开启(开机自启)");
        }
    }
    /* 灯控插件已装则呼吸灯恢复由插件自管(自有 conf + fork 重试), xwebd 跳过
     * 避免双写; 插件卸载后本逻辑自动接管(09 条件改写模式) */
    if (g_persist_led >= 0 && !xwplug_is_installed("lights")) {
        int retries = 3;
        while (retries > 0) {
            if (send_led_cmd(g_persist_led) == 0) break;
            retries--;
            if (retries > 0) {
                XLOG_I(TAG, "呼吸灯恢复: 等待mqtt_custom_server启动, 剩余重试%d次", retries);
                sleep(3);
            }
        }
        if (retries <= 0) {
            XLOG_W(TAG, "呼吸灯恢复: mqtt_custom_server未就绪, 将在主循环中延迟重试");
            g_led_pending_value = g_persist_led;
            g_led_retry_time = time(NULL) + 5;
        }
    }
}

static int send_sair_cmd(const char *cmd_json, int cmd_len);
static int signal_sair(const char *sig_name);

static int handle_post_service_toggle(int fd, const char *body, const char *query) {
    char service[32] = "";
    char action[16] = "";
    if (parse_json_str(body, "service", service, sizeof(service)) < 0)
        return send_error(fd, 400, "Missing 'service' field");
    if (parse_json_str(body, "action", action, sizeof(action)) < 0)
        return send_error(fd, 400, "Missing 'action' field");

    int enable = (strcmp(action, "enable") == 0);

    if (strcmp(service, "usb_lun") == 0) {
        const char *lun_path = "/sys/class/android_usb/android0/f_mass_storage/lun0/file";
        if (access(lun_path, F_OK) != 0)
            return send_error(fd, 400, "当前固件不支持 USB 存储卡切换");
        int lf = open(lun_path, O_WRONLY);
        if (lf < 0)
            return send_error(fd, 500, "无法写入 USB 存储卡控制节点");
        const char *val = enable ? "/dev/mmcblk0p1\n" : "\n";
        ssize_t wn = write(lf, val, strlen(val));
        close(lf);
        if (wn < 0)
            return send_error(fd, 500, "USB 存储卡切换失败");
        g_persist_usb_lun = enable;
        save_persist_conf();
        XLOG_I(TAG, "USB LUN: %s", enable ? "enabled" : "disabled");
    } else if (strcmp(service, "telnet") == 0) {
        if (enable) {
            if (find_pid_by_name("telnetd") <= 0 && find_pid_by_cmdline("telnetd") <= 0) {
                system("/bin/busybox telnetd -p 23 -l /bin/sh </dev/null >/dev/null 2>&1 &");
                usleep(120000);
            }
        } else {
            kill_pids_by_cmdline("telnetd");
        }
        g_persist_telnet = enable;
        save_persist_conf();
        XLOG_I(TAG, "Telnet: %s", enable ? "enabled" : "disabled");
    } else if (strcmp(service, "mqtt") == 0) {
        const char *flag = XWEBD_BASE_DIR "/wxbridge.enabled";
        if (enable) {
            int ff = open(flag, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (ff < 0) return send_error(fd, 500, "Cannot enable MQTT service");
            ssize_t wn = write(ff, "1\n", 2);
            (void)wn;
            close(ff);
            for (int i = 0; i < 20; i++) {
                if (find_pid_by_name_scan("mqtt_handle.bin") > 0) break;
                usleep(100000);
            }
            if (find_pid_by_name_scan("mqtt_handle.bin") <= 0 &&
                find_pid_by_name_scan("mqtt_handle") <= 0) {
                system("cd /var/upgrade && ./mqtt_handle </dev/null >/dev/null 2>&1 &");
                usleep(300000);
            }
            XLOG_I(TAG, "MQTT wxbridge: enabled");
        } else {
            unlink(flag);
            /* supervisor 发 SIGTERM，但 wxbridge 主线程可能在 get_msg 阻塞不退出，
             * 超时后由 xwebd 直接 SIGKILL 兜底，supervisor 随 waitpid 回收且不再拉起 */
            for (int i = 0; i < 20; i++) {
                pid_t mp = find_pid_by_name_scan("mqtt_handle.bin");
                if (mp <= 0) break;
                if (i >= 4) kill(mp, SIGTERM);
                if (i >= 10) kill(mp, SIGKILL);
                usleep(100000);
            }
            XLOG_I(TAG, "MQTT wxbridge: disabled");
        }
    } else if (strcmp(service, "autostart") == 0) {
        char buf[2048];
        int n = read_file_string(XWEBD_TEST_SH, buf, sizeof(buf));
        if (n <= 0)
            return send_error(fd, 500, "Cannot read test.sh");
        char *p = strstr(buf, "xwebd");
        if (enable && !p) {
            char *ins_point = strstr(buf, "# 开机频率检测");
            if (ins_point) {
                char new_buf[3072];
                int prefix_len = (int)(ins_point - buf);
                snprintf(new_buf, sizeof(new_buf), "%.*sif [ -x /var/upgrade/xwebd ]; then cd /var/upgrade && ./xwebd -d; fi\n\n%s", prefix_len, buf, ins_point);
                int wf = open(XWEBD_TEST_SH, O_WRONLY | O_TRUNC);
                if (wf >= 0) { write(wf, new_buf, strlen(new_buf)); close(wf); }
            }
        } else if (!enable && p) {
            char *line_start = p;
            while (line_start > buf && *(line_start - 1) != '\n') line_start--;
            char *line_end = strchr(p, '\n');
            if (!line_end) line_end = buf + n;
            else line_end++;
            char new_buf[2048];
            int prefix_len = (int)(line_start - buf);
            int suffix_len = (int)(buf + n - line_end);
            snprintf(new_buf, sizeof(new_buf), "%.*s%.*s", prefix_len, buf, suffix_len, line_end);
            int wf = open(XWEBD_TEST_SH, O_WRONLY | O_TRUNC);
            if (wf >= 0) { write(wf, new_buf, strlen(new_buf)); close(wf); }
        }
        XLOG_I(TAG, "Autostart: %s", enable ? "enabled" : "disabled");
    } else if (strcmp(service, "boot_watchdog") == 0) {
        if (enable) {
            system(XWEBD_WATCHDOG_SH " &");
        } else {
            system("killall boot_watchdog.sh 2>/dev/null");
        }
        XLOG_I(TAG, "Boot watchdog: %s", enable ? "enabled" : "disabled");
    } else if (strcmp(service, "led") == 0) {
        /* 灯控插件在线则代调(持久化由插件自管), 失败/离线回落内置 */
        if (xwplug_is_online("lights")) {
            char pb[32], pr[256];
            snprintf(pb, sizeof(pb), "{\"enable\":%d}", enable);
            if (xwplug_request("lights", "PUT", "led", pb, (int)strlen(pb), pr, sizeof(pr)) == 200)
                return send_json(fd, 200, "{\"ok\":true}");
            XLOG_W(TAG, "灯控插件呼吸灯调用失败, 回落内置");
        }
        if (send_led_cmd(enable) != 0) {
            XLOG_W(TAG, "呼吸灯: 发送控制消息失败");
        }
        g_persist_led = enable;
        g_led_pending_value = -1;
        save_persist_conf();
        XLOG_I(TAG, "呼吸灯: %s", enable ? "enabled" : "disabled");
    } else if (strcmp(service, "key_backlight") == 0) {
        if (xwplug_is_online("lights")) {
            char pb[32], pr[256];
            snprintf(pb, sizeof(pb), "{\"enable\":%d}", enable);
            if (xwplug_request("lights", "PUT", "key_backlight", pb, (int)strlen(pb), pr, sizeof(pr)) == 200)
                return send_json(fd, 200, "{\"ok\":true}");
            XLOG_W(TAG, "灯控插件按键背光调用失败, 回落内置");
        }
        int bl_fd = open("/sys/class/input/input2/bl_onoff", O_WRONLY);
        if (bl_fd >= 0) {
            write(bl_fd, enable ? "1" : "0", 1);
            close(bl_fd);
            XLOG_I(TAG, "按键背灯: %s", enable ? "enabled" : "disabled");
        } else {
            XLOG_W(TAG, "按键背灯: 打开sysfs失败");
            return send_error(fd, 500, "Cannot control key backlight");
        }
    } else if (strcmp(service, "audio_precache") == 0) {
        g_persist_precache = enable;
        save_persist_conf();
        XLOG_I(TAG, "音频预缓存: %s", enable ? "enabled" : "disabled");
    } else if (strcmp(service, "custom_ws_url") == 0) {
        char url[512] = {0};
        const char *url_key = strstr(body, "\"value\"");
        if (url_key) {
            url_key += 7;
            while (*url_key == ' ' || *url_key == ':' || *url_key == '\t') url_key++;
            if (*url_key == '"') {
                url_key++;
                int i = 0;
                while (*url_key && *url_key != '"' && i < (int)sizeof(url) - 1)
                    url[i++] = *url_key++;
                url[i] = '\0';
            }
        }
        strncpy(g_persist_custom_ws_url, url, sizeof(g_persist_custom_ws_url) - 1);
        save_persist_conf();
        XLOG_I(TAG, "自定义WS URL: %s", url);
        {
            char esc_url[1024] = "";
            if (url[0]) json_escape(url, esc_url, sizeof(esc_url));
            char cmd[1200];
            snprintf(cmd, sizeof(cmd), "{\"cmd\":\"set_config\",\"ws_url\":\"%s\"}", esc_url);
            send_sair_cmd(cmd, strlen(cmd));
            signal_sair("自定义WS URL变更");
        }
    } else {
        return send_error(fd, 400, "Unknown service");
    }

    return send_json(fd, 200, "{\"ok\":true}");
}

static int handle_get_diag(int fd, const char *body, const char *query) {
    char buf[2048];
    int pos = 0;
    int ok_count = 0, fail_count = 0;
    int first = 1;

    APPEND_PRINTF(buf, pos, (int)sizeof(buf), "{\"section\":\"xwebd\",\"items\":[");

    pos = diag_append(buf, pos, sizeof(buf), first,
        "/var/upgrade分区", access(XWEBD_BASE_DIR, W_OK) == 0,
        access(XWEBD_BASE_DIR, W_OK) == 0 ? "可读写" : "不可写",
        &ok_count, &fail_count);
    first = 0;

    {
        struct statvfs vfs;
        if (statvfs(XWEBD_BASE_DIR, &vfs) == 0) {
            long free_kb = (long)((long long)vfs.f_bavail * vfs.f_bsize / 1024);
            int ok = (free_kb >= 1024);
            char msg[64];
            if (ok) snprintf(msg, sizeof(msg), "%ldKB可用", free_kb);
            else snprintf(msg, sizeof(msg), "仅%ldKB可用", free_kb);
            pos = diag_append(buf, pos, sizeof(buf), first, "磁盘空间", ok, msg, &ok_count, &fail_count);
        } else {
            pos = diag_append(buf, pos, sizeof(buf), first, "磁盘空间", 0, "查询失败", &ok_count, &fail_count);
        }
    }

    {
        /* test.sh 存在且含 xwebd 拉起行(2026-09-01 卸载事故: 调试版 test.sh 只起
         * syslogd, 卸载助手后 manager 广播 TERM 杀掉 xwebd, 重启后无人拉起,
         * 设备失联只剩 USB。只查存在性查不出内容被覆盖的情况) */
        int sh_ok = 0;
        int sh_fd = open(XWEBD_TEST_SH, O_RDONLY);
        if (sh_fd >= 0)
        {
            /* 扫描完整 test.sh（不再只看前 512 字节：保留的旧脚本/注释较长时，
             * 标准启动行可能位于 512 字节之后，导致自检误报缺少 xwebd）。 */
            char chunk[512];
            char window[1024] = "";
            int wlen = 0;
            ssize_t n;
            while ((n = read(sh_fd, chunk, sizeof(chunk))) > 0)
            {
                if (wlen + (int)n > (int)sizeof(window) - 1)
                    wlen = 0;
                memcpy(window + wlen, chunk, (size_t)n);
                wlen += (int)n;
                window[wlen] = '\0';
                if (strstr(window, "xwebd") != NULL)
                {
                    sh_ok = 1;
                    break;
                }
                if (wlen > 8)
                {
                    memmove(window, window + wlen - 8, 8);
                    wlen = 8;
                    window[wlen] = '\0';
                }
            }
            close(sh_fd);
        }
        pos = diag_append(buf, pos, sizeof(buf), first,
            "test.sh自启动", sh_ok,
            sh_ok ? "开机自启配置正常" : "test.sh 缺少 xwebd 拉起行(可能被调试脚本覆盖), 建议重新部署内核",
            &ok_count, &fail_count);
    }

    {
        int wifi_ok = 0;
        int sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock >= 0) {
            struct ifreq ifr;
            memset(&ifr, 0, sizeof(ifr));
            strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
            if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP))
                wifi_ok = 1;
            close(sock);
        }
        if (!wifi_ok) {
            FILE *fp = popen("ifconfig wlan0 2>/dev/null | grep -qE 'inet addr:|inet [0-9]' && echo yes || echo no", "r");
            if (fp) {
                char tmp[8];
                if (fgets(tmp, sizeof(tmp), fp) && strncmp(tmp, "yes", 3) == 0)
                    wifi_ok = 1;
                pclose(fp);
            }
        }
        pos = diag_append(buf, pos, sizeof(buf), first,
            "WiFi网络", wifi_ok,
            wifi_ok ? "WiFi已连接" : "WiFi未连接",
            &ok_count, &fail_count);
    }

    {
        int launcher_running = (find_pid_by_name("launcher") > 0);
        pos = diag_append(buf, pos, sizeof(buf), first,
            "Launcher进程", launcher_running,
            launcher_running ? "Launcher运行中" : "Launcher未运行",
            &ok_count, &fail_count);
    }

    APPEND_PRINTF(buf, pos, (int)sizeof(buf),
        "],\"ok_count\":%d,\"fail_count\":%d,\"total\":%d,"
        "\"summary\":\"%d项正常, %d项异常\"}",
        ok_count, fail_count, ok_count + fail_count, ok_count, fail_count);

    return send_response(fd, 200, "application/json", buf, pos);
}

static int handle_get_assistant_env(int fd, const char *body, const char *query) {
    char buf[4096];
    int pos = 0;
    int ok_count = 0, fail_count = 0;
    int first = 1;
    char msg[128];

    APPEND_PRINTF(buf, pos, (int)sizeof(buf), "{\"section\":\"assistant_env\",\"items\":[");

    {
        int mgr_running = (find_pid_by_name("manager") > 0);
        pos = diag_append(buf, pos, sizeof(buf), first,
            "Manager进程", mgr_running,
            mgr_running ? "Manager运行中" : "Manager未运行",
            &ok_count, &fail_count);
    }
    first = 0;

    {
        int audio_running = (find_pid_by_name("audio_service") > 0);
        pos = diag_append(buf, pos, sizeof(buf), first,
            "audio_service进程", audio_running,
            audio_running ? "音频服务运行中" : "音频服务未运行",
            &ok_count, &fail_count);
    }

    pos = diag_append(buf, pos, sizeof(buf), first,
        "触摸屏设备", access("/dev/input/event2", R_OK) == 0,
        access("/dev/input/event2", R_OK) == 0 ? "/dev/input/event2可访问" : "/dev/input/event2不可访问",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "applib框架", access("/usr/lib/libapplib.so", R_OK) == 0,
        access("/usr/lib/libapplib.so", R_OK) == 0 ? "libapplib.so存在" : "libapplib.so不存在",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "ASR引擎库", access("/usr/lib/libsair_asr.so", R_OK) == 0,
        access("/usr/lib/libsair_asr.so", R_OK) == 0 ? "libsair_asr.so存在" : "libsair_asr.so不存在",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "音频服务库", access("/usr/lib/libaudio_service_api.so", R_OK) == 0,
        access("/usr/lib/libaudio_service_api.so", R_OK) == 0 ? "libaudio_service_api.so存在" : "libaudio_service_api.so不存在",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "音频录制库", access("/usr/lib/libaudio_recorder.so", R_OK) == 0,
        access("/usr/lib/libaudio_recorder.so", R_OK) == 0 ? "libaudio_recorder.so存在" : "libaudio_recorder.so不存在",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "DDS消息服务", access("/usr/lib/libdds.so", R_OK) == 0,
        access("/usr/lib/libdds.so", R_OK) == 0 ? "libdds.so存在" : "libdds.so不存在",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "配置管理库", access("/usr/lib/libapconfig.so", R_OK) == 0,
        access("/usr/lib/libapconfig.so", R_OK) == 0 ? "libapconfig.so存在" : "libapconfig.so不存在",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "配置分区库", access("/usr/lib/libconfigpart.so", R_OK) == 0,
        access("/usr/lib/libconfigpart.so", R_OK) == 0 ? "libconfigpart.so存在" : "libconfigpart.so不存在",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "WiFi客户端库", access("/usr/lib/libwifi_client.so", R_OK) == 0,
        access("/usr/lib/libwifi_client.so", R_OK) == 0 ? "libwifi_client.so存在" : "libwifi_client.so不存在",
        &ok_count, &fail_count);

    pos = diag_append(buf, pos, sizeof(buf), first,
        "Duilite语音引擎", access("/usr/lib/libduilite_fespl.so", R_OK) == 0,
        access("/usr/lib/libduilite_fespl.so", R_OK) == 0 ? "libduilite_fespl.so存在" : "libduilite_fespl.so不存在",
        &ok_count, &fail_count);

    {
        int alooper_ok = (access("/usr/lib/libalooper.so", R_OK) == 0);
        int stream_ok = (access("/usr/lib/libstream_source.so", R_OK) == 0);
        snprintf(msg, sizeof(msg), "%s%s%s",
                 !alooper_ok ? "libalooper.so缺失" : "",
                 (!alooper_ok && !stream_ok) ? ", " : "",
                 !stream_ok ? "libstream_source.so缺失" : "");
        pos = diag_append(buf, pos, sizeof(buf), first,
            "ASR依赖库", (alooper_ok && stream_ok),
            (alooper_ok && stream_ok) ? "ASR依赖库均存在" : msg,
            &ok_count, &fail_count);
    }

    {
        int tls_ok = (access("/usr/lib/libmbedtls.so", R_OK) == 0);
        int crypto_ok = (access("/usr/lib/libmbedcrypto.so", R_OK) == 0);
        pos = diag_append(buf, pos, sizeof(buf), first,
            "TLS/SSL库", (tls_ok && crypto_ok),
            (tls_ok && crypto_ok) ? "mbedtls库均存在" : "mbedtls库缺失",
            &ok_count, &fail_count);
    }

    {
        int wakeup_found = (access("/usr/local/resource/duilite/wakeup.bin", R_OK) == 0 ||
                           access("/var/upgrade/wakeup.bin", R_OK) == 0 ||
                           access("/var/upgrade/wakeup_resource", F_OK) == 0 ||
                           access("/usr/share/sair_asr/resource", F_OK) == 0);
        pos = diag_append(buf, pos, sizeof(buf), first,
            "唤醒词模型", wakeup_found,
            wakeup_found ? "唤醒词模型资源存在" : "唤醒词模型资源未找到",
            &ok_count, &fail_count);
    }

    {
        int wifi_ok = 0;
        int sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock >= 0) {
            struct ifreq ifr;
            memset(&ifr, 0, sizeof(ifr));
            strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
            if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP))
                wifi_ok = 1;
            close(sock);
        }
        if (!wifi_ok) {
            FILE *fp = popen("ifconfig wlan0 2>/dev/null | grep -qE 'inet addr:|inet [0-9]' && echo yes || echo no", "r");
            if (fp) {
                char tmp[8];
                if (fgets(tmp, sizeof(tmp), fp) && strncmp(tmp, "yes", 3) == 0)
                    wifi_ok = 1;
                pclose(fp);
            }
        }
        pos = diag_append(buf, pos, sizeof(buf), first,
            "WiFi联网", wifi_ok,
            wifi_ok ? "WiFi已连接" : "WiFi未连接",
            &ok_count, &fail_count);
    }

    APPEND_PRINTF(buf, pos, (int)sizeof(buf),
        "],\"ok_count\":%d,\"fail_count\":%d,\"total\":%d,"
        "\"summary\":\"%d项正常, %d项异常\"}",
        ok_count, fail_count, ok_count + fail_count, ok_count, fail_count);

    return send_response(fd, 200, "application/json", buf, pos);
}

static int send_sair_cmd(const char *cmd_json, int cmd_len);

static int handle_post_poweroff(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    send_json(fd, 200, "{\"ok\":true}");
    fsync(fd);
    usleep(150000);
    int lf = open("/tmp/xiaozhi_poweroff.lock", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lf >= 0) close(lf);
    /* 优先走 sair 原厂关机动画链；9 秒兜底直接断电（sair 异常时不至于关不了机） */
    const char *cmd = "{\"cmd\":\"poweroff\"}";
    int sair_running = (find_pid_by_name("sair_main") > 0 || find_pid_by_name("sair") > 0);
    if (sair_running && send_sair_cmd(cmd, (int)strlen(cmd)) == 0) {
        pid_t p = fork();
        if (p == 0) {
            sleep(9);
            sync();
            reboot(RB_POWER_OFF);
            _exit(0);
        }
        return 0;
    }
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}

static int handle_post_reboot(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    send_json(fd, 200, "{\"ok\":true}");
    fsync(fd);
    usleep(150000);
    sync();
    usleep(200000);
    reboot(RB_AUTOBOOT);
    return 0;
}

static int handle_post_restore_stock(int fd, const char *body, const char *query) {
    (void)query;
    if (!body || !strstr(body, "\"confirm\"") || !strstr(body, "restore"))
        return send_error(fd, 400, "confirm restore required");
    if (access(XWEBD_BASE_DIR "/restore_stock.sh", R_OK) != 0)
        return send_error(fd, 404, "restore_stock.sh not found");
    send_json(fd, 200, "{\"ok\":true,\"message\":\"已开始恢复原版系统，设备将在约 3 秒后重启\"}");
    fsync(fd);
    usleep(150000);
    pid_t p = fork();
    if (p == 0) {
        setsid();
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            dup2(nullfd, 0); dup2(nullfd, 1); dup2(nullfd, 2);
            if (nullfd > 2) close(nullfd);
        }
        execl("/bin/sh", "sh", "-c",
              "cp -f /var/upgrade/restore_stock.sh /tmp/rs.sh && exec sh /tmp/rs.sh",
              (char *)NULL);
        _exit(127);
    }
    return 0;
}

/* ===== API处理函数: 文件 ===== */


static int handle_download_file(int fd, const char *body, const char *query) {
    char path_val[PATH_MAX] = "";
    if (query) {
        char *p = strstr(query, "path=");
        if (p) {
            p += 5;
            char *end = strchr(p, '&');
            int plen = end ? (int)(end - p) : (int)strlen(p);
            if (plen >= PATH_MAX) plen = PATH_MAX - 1;
            memcpy(path_val, p, plen);
            path_val[plen] = '\0';
        }
    }

    char resolved[PATH_MAX];
    if (validate_path(path_val, resolved, sizeof(resolved)) != 0)
        return send_error(fd, 400, "Invalid or unsafe path");

    struct stat st;
    if (stat(resolved, &st) != 0 || S_ISDIR(st.st_mode))
        return send_error(fd, 404, "File not found");

    int file_fd = open(resolved, O_RDONLY);
    if (file_fd < 0) return send_error(fd, 500, "Cannot open file");

    const char *fname = strrchr(resolved, '/');
    fname = fname ? fname + 1 : resolved;

    char safe_name[256];
    int si = 0;
    for (const char *p = fname; *p && si < (int)sizeof(safe_name) - 1; p++) {
        if (*p != '\r' && *p != '\n' && *p != '"') safe_name[si++] = *p;
    }
    safe_name[si] = '\0';

    char header[512];
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: %ld\r\n"
        "Content-Disposition: attachment; filename=\"%s\"\r\n"
        "Connection: close\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "\r\n",
        (long)st.st_size, safe_name);
    send(fd, header, hlen, MSG_NOSIGNAL);

    char fbuf[XWEBD_FILE_BUF_SIZE];
    ssize_t total_sent = 0;
    while (total_sent < st.st_size) {
        ssize_t n = read(file_fd, fbuf, sizeof(fbuf));
        if (n <= 0) break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t sent = send(fd, fbuf + off, n - off, MSG_NOSIGNAL);
            if (sent <= 0) goto download_done;
            off += sent;
        }
        total_sent += n;
    }
download_done:
    close(file_fd);
    return 0;
}




/* ===== API处理函数: 助手 ===== */

static int handle_get_assistant_status(int fd, const char *body, const char *query) {
    int installed = (access(XWEBD_SAIR_BIN, X_OK) == 0);
    int running = 0;
    int pid = 0;
    int native_running = 0;
    int activated = 0;
    int backup_exists = (access(XWEBD_SAIR_BACKUP, F_OK) == 0);
    char version[32] = "";
    char state[32] = "";
    char activation_code[64] = "";
    char ws_url[512] = "";
    char ws_token[512] = "";
    char log_level[16] = "";

    {
        pid = find_pid_by_name("sair_main");
        if (pid <= 0) pid = find_pid_by_name("sair");
        if (pid > 0) {
            char exe_path[256] = "";
            char link_path[64];
            snprintf(link_path, sizeof(link_path), "/proc/%d/exe", pid);
            ssize_t elen = readlink(link_path, exe_path, sizeof(exe_path) - 1);
            if (elen > 0) exe_path[elen] = '\0';
            if (strstr(exe_path, XWEBD_SAIR_BIN)) {
                running = 1;
            } else if (strstr(exe_path, "/usr/bin/sair")) {
                native_running = 1;
            } else if (exe_path[0]) {
                running = installed;
            }
        }
    }

    if (running) {
        char sbuf[512] = "";
        int sfd = open("/tmp/sair_status.json", O_RDONLY);
        if (sfd >= 0) {
            int n = read(sfd, sbuf, sizeof(sbuf) - 1);
            close(sfd);
            if (n > 0) {
                sbuf[n] = '\0';
                parse_json_str(sbuf, "state", state, sizeof(state));
                parse_json_str(sbuf, "version", version, sizeof(version));
                parse_json_str(sbuf, "activation_code", activation_code, sizeof(activation_code));
                {
                    int act_val = parse_json_bool(sbuf, "activated");
                    activated = (act_val == 1) ? 1 : 0;
                }
            }
        }

        char cbuf[1024] = "";
        int cfd = open("/tmp/sair_config.json", O_RDONLY);
        if (cfd >= 0) {
            int n = read(cfd, cbuf, sizeof(cbuf) - 1);
            close(cfd);
            if (n > 0) {
                cbuf[n] = '\0';
                parse_json_str(cbuf, "ws_url", ws_url, sizeof(ws_url));
                parse_json_str(cbuf, "ws_token", ws_token, sizeof(ws_token));
                parse_json_str(cbuf, "log_level", log_level, sizeof(log_level));
            }
        }
    }

    char esc_state[64], esc_version[64], esc_activation[128], esc_ws_url[1024], esc_ws_token[1024], esc_log_level[32];
    json_escape(state, esc_state, sizeof(esc_state));
    json_escape(version, esc_version, sizeof(esc_version));
    json_escape(activation_code, esc_activation, sizeof(esc_activation));
    json_escape(ws_url, esc_ws_url, sizeof(esc_ws_url));
    json_escape(ws_token, esc_ws_token, sizeof(esc_ws_token));
    json_escape(log_level, esc_log_level, sizeof(esc_log_level));

    char buf[4096];
    snprintf(buf, sizeof(buf),
        "{\"installed\":%s,\"running\":%s,\"native_running\":%s,\"pid\":%d,\"native_backup_exists\":%s,\"state\":\"%s\",\"version\":\"%s\",\"activation_code\":\"%s\",\"activated\":%s,\"ws_url\":\"%s\",\"ws_token\":\"%s\",\"log_level\":\"%s\"}",
        installed ? "true" : "false", running ? "true" : "false", native_running ? "true" : "false", pid,
        backup_exists ? "true" : "false", esc_state, esc_version, esc_activation, activated ? "true" : "false", esc_ws_url, esc_ws_token, esc_log_level);
    return send_json(fd, 200, buf);
}

static int handle_get_assistant_logs(int fd, const char *body, const char *query) {
    int lines = 50;
    if (query) {
        char *p = strstr(query, "lines=");
        if (p) lines = atoi(p + 6);
        if (lines <= 0) lines = 50;
        if (lines > 500) lines = 500;
    }

    char buf[XWEBD_RESP_BUF_SIZE];
    int fd_log = open(XWEBD_SAIR_LOG, O_RDONLY);
    if (fd_log < 0) return send_json(fd, 200, "{\"logs\":\"\"}");

    off_t file_size = lseek(fd_log, 0, SEEK_END);
    int line_count = 0;
    off_t pos = file_size;
    char rbuf[1024];

    while (pos > 0 && line_count < lines) {
        int chunk = (pos < (off_t)sizeof(rbuf)) ? (int)pos : (int)sizeof(rbuf);
        pos -= chunk;
        lseek(fd_log, pos, SEEK_SET);
        ssize_t n = read(fd_log, rbuf, chunk);
        if (n <= 0) break;
        for (ssize_t i = n - 1; i >= 0; i--) {
            if (rbuf[i] == '\n') { line_count++; if (line_count >= lines) { pos += i + 1; break; } }
        }
    }
    if (pos < 0) pos = 0;
    lseek(fd_log, pos, SEEK_SET);

    int total = 0;
    while (total < (int)sizeof(buf) - 1) {
        ssize_t n = read(fd_log, buf + total, (int)sizeof(buf) - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    close(fd_log);
    buf[total] = '\0';

    char resp[XWEBD_RESP_BUF_SIZE + 64];
    int rlen = snprintf(resp, sizeof(resp), "{\"logs\":");
    resp[rlen++] = '"';
    for (int i = 0; i < total && rlen < (int)sizeof(resp) - 4; i++) {
        if (buf[i] == '"') { resp[rlen++] = '\\'; resp[rlen++] = '"'; }
        else if (buf[i] == '\n') { resp[rlen++] = '\\'; resp[rlen++] = 'n'; }
        else if (buf[i] == '\r') { }
        else if (buf[i] == '\\') { resp[rlen++] = '\\'; resp[rlen++] = '\\'; }
        else { resp[rlen++] = buf[i]; }
    }
    resp[rlen++] = '"';
    resp[rlen++] = '}';
    resp[rlen] = '\0';

    return send_response(fd, 200, "application/json", resp, rlen);
}

static int handle_post_assistant_upgrade(int fd, const char *body, const char *query);

static int handle_post_assistant_deploy(int fd, const char *body, const char *query) {
    if (access(XWEBD_BASE_DIR, W_OK) != 0) {
        mkdir(XWEBD_BASE_DIR, 0755);
        if (access(XWEBD_BASE_DIR, W_OK) != 0)
            return send_error(fd, 500, XWEBD_BASE_DIR " not writable");
    }
    char sair_new_path[PATH_MAX] = XWEBD_BASE_DIR "/sair_new";
    if (body && *body) {
        char path_val[PATH_MAX] = "";
        if (parse_json_str(body, "path", path_val, sizeof(path_val)) == 0 && path_val[0]) {
            char resolved[PATH_MAX];
            if (validate_path(path_val, resolved, sizeof(resolved)) != 0)
                return send_error(fd, 400, "Invalid path");
            strncpy(sair_new_path, resolved, sizeof(sair_new_path) - 1);
        }
    }

    if (access(sair_new_path, R_OK) != 0)
        return send_error(fd, 404, "sair_new not found, upload first");

    if (access(XWEBD_SAIR_BIN, X_OK) == 0) {
        if (rename(XWEBD_SAIR_BIN, XWEBD_SAIR_BACKUP) != 0)
            XLOG_W(TAG, "备份助手程序失败: %s", strerror(errno));
    }
    if (rename(sair_new_path, XWEBD_SAIR_BIN) != 0)
    {
        XLOG_E(TAG, "重命名sair_new失败, 尝试恢复备份");
        if (access(XWEBD_SAIR_BACKUP, R_OK) == 0)
            rename(XWEBD_SAIR_BACKUP, XWEBD_SAIR_BIN);
        return send_error(fd, 500, "Failed to rename sair_new to sair");
    }
    chmod(XWEBD_SAIR_BIN, 0755);

    XLOG_I(TAG, "助手部署: 文件已放置到 %s, PATH优先级使Manager自动启动自定义sair, 重启设备", XWEBD_SAIR_BIN);
    send_json(fd, 200, "{\"ok\":true,\"method\":\"deploy\"}");
    fsync(fd);
    usleep(100000);
    sync();
    reboot(RB_AUTOBOOT);
    return 0;
}

static int handle_post_assistant_update(int fd, const char *body, const char *query) {
    return handle_post_assistant_upgrade(fd, "{\"method\":\"cold\"}", query);
}

static int handle_post_assistant_uninstall(int fd, const char *body, const char *query) {
    int sair_running = (find_pid_by_name("sair_main") > 0 || find_pid_by_name("sair") > 0);

    int sair_exists = (access(XWEBD_SAIR_BIN, F_OK) == 0);
    if (!sair_running && !sair_exists)
        return send_json(fd, 200, "{\"ok\":true,\"message\":\"not_installed\"}");

    send_json(fd, 200, "{\"ok\":true}");

    if (sair_running) {
        XLOG_I(TAG, "助手卸载: 正在停止sair...");
        system("killall sair 2>/dev/null");
        usleep(300000);
        system("killall -9 sair 2>/dev/null");
        usleep(300000);
    }

    if (sair_exists) {
        if (unlink(XWEBD_SAIR_BIN) == 0)
            XLOG_I(TAG, "助手卸载: 已删除 %s", XWEBD_SAIR_BIN);
    }

    if (access(XWEBD_SAIR_BACKUP, F_OK) == 0) {
        unlink(XWEBD_SAIR_BACKUP);
        XLOG_I(TAG, "助手卸载: 已删除 %s", XWEBD_SAIR_BACKUP);
    }

    {
        const char *cache_files[] = {
            "/var/upgrade/.mcp_endpoint",
            "/var/upgrade/.ws_config",
            "/var/upgrade/.client_id",
            "/var/upgrade/.xiaozhi_sair",
            NULL
        };
        for (int i = 0; cache_files[i]; i++) {
            if (access(cache_files[i], F_OK) == 0) {
                unlink(cache_files[i]);
                XLOG_I(TAG, "助手卸载: 已删除 %s", cache_files[i]);
            }
        }
    }

    save_persist_conf();
    XLOG_I(TAG, "助手卸载: 持久化配置已重置");

    return 0;
}

static int handle_post_assistant_logs_clear(int fd, const char *body, const char *query) {
    if (access(XWEBD_SAIR_LOG, F_OK) != 0)
        return send_json(fd, 200, "{\"ok\":true,\"message\":\"log file not found\"}");
    if (truncate(XWEBD_SAIR_LOG, 0) == 0)
        return send_json(fd, 200, "{\"ok\":true}");
    return send_error(fd, 500, "Failed to clear log file");
}

static int handle_post_logs_clean(int fd, const char *body, const char *query) {
    int source = 0;
    if (query) {
        const char *p = strstr(query, "source=");
        if (p) source = atoi(p + 7);
    }

    const char *paths[] = {
        NULL,
        XWEBD_SAIR_LOG,
        XWEBD_LOG_PATH
    };
    const char *names[] = {"", "sair", "xwebd"};

    if (source < 1 || source > 2)
        return send_error(fd, 400, "Invalid source (1=sair, 2=xwebd)");

    if (truncate(paths[source], 0) == 0) {
        char buf[64];
        snprintf(buf, sizeof(buf), "{\"ok\":true,\"source\":\"%s\"}", names[source]);
        return send_json(fd, 200, buf);
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"source\":\"%s\",\"error\":\"truncate failed\"}", names[source]);
    return send_json(fd, 200, buf);
}

static int handle_post_assistant_upgrade(int fd, const char *body, const char *query) {
    if (access(XWEBD_SAIR_BIN, X_OK) != 0)
        return send_error(fd, 404, "sair not installed");

    char sair_new_path[PATH_MAX] = XWEBD_BASE_DIR "/sair_new";
    if (access(sair_new_path, R_OK) != 0)
        return send_error(fd, 404, "sair_new not found, upload first");
    if (!is_valid_elf_file(sair_new_path, 500000))
        return send_error(fd, 400, "sair_new invalid or too small");

    int want_hot = 1;
    {
        char method[16] = "";
        if (body && parse_json_str(body, "method", method, sizeof(method)) == 0 && strcmp(method, "cold") == 0)
            want_hot = 0;
    }

    int sair_custom = 0;
    pid_t sair_pid = find_pid_by_name("sair_main");
    if (sair_pid <= 0) sair_pid = find_pid_by_name("sair");
    int sair_running = (sair_pid > 0);

    if (sair_running) {
        char exe_path[256] = "";
        char link[64];
        snprintf(link, sizeof(link), "/proc/%d/exe", sair_pid);
        int n = readlink(link, exe_path, sizeof(exe_path) - 1);
        if (n > 0) exe_path[n] = '\0';
        sair_custom = (strstr(exe_path, XWEBD_SAIR_BIN) != NULL);
    }

    if (rename(XWEBD_SAIR_BIN, XWEBD_SAIR_BACKUP) != 0)
        XLOG_W(TAG, "备份助手程序失败: %s", strerror(errno));
    if (rename(sair_new_path, XWEBD_SAIR_BIN) != 0)
    {
        XLOG_E(TAG, "重命名sair_new失败, 尝试恢复备份");
        if (access(XWEBD_SAIR_BACKUP, R_OK) == 0)
            rename(XWEBD_SAIR_BACKUP, XWEBD_SAIR_BIN);
        return send_error(fd, 500, "重命名sair_new失败");
    }
    chmod(XWEBD_SAIR_BIN, 0755);

    if (want_hot && sair_running && sair_custom && sair_pid > 0) {
        {
            char killcmd[128];
            snprintf(killcmd, sizeof(killcmd),
                "for p in $(pidof sair); do [ \"$p\" != \"%d\" ] && kill -9 $p 2>/dev/null; done",
                sair_pid);
            system(killcmd);
        }
        send_sair_cmd("{\"cmd\":\"upgrade\"}", 18);
        XLOG_I(TAG, "助手热更新: 已替换二进制, 通过cmd.json+SIGUSR1通知pid %d", sair_pid);
        kill(sair_pid, SIGUSR1);
        return send_json(fd, 200, "{\"ok\":true,\"method\":\"hot_update\"}");
    }

    XLOG_I(TAG, "助手冷更新: 已替换二进制, 重启设备");
    sync();
    reboot(RB_AUTOBOOT);
    return send_json(fd, 200, "{\"ok\":true,\"method\":\"cold_update\"}");
}

static int send_sair_cmd(const char *cmd_json, int cmd_len) {
    char tmp_path[] = "/tmp/sair_cmd.json.tmp";
    int tfd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (tfd < 0) return -1;
    if (write(tfd, cmd_json, cmd_len) != cmd_len) { close(tfd); unlink(tmp_path); return -1; }
    close(tfd);
    if (rename(tmp_path, "/tmp/sair_cmd.json") != 0) { unlink(tmp_path); return -1; }
    return 0;
}

static int signal_sair(const char *sig_name) {
    pid_t sair_pid = find_pid_by_name("sair_main");
    if (sair_pid <= 0) sair_pid = find_pid_by_name("sair");
    if (sair_pid <= 0) return -2;
    kill(sair_pid, SIGUSR1);
    XLOG_I(TAG, "%s: SIGUSR1 -> pid %d", sig_name, sair_pid);
    return 0;
}

static void log_request_source(int fd, const char *action) {
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    char ip[64] = "unknown";
    if (getpeername(fd, (struct sockaddr *)&peer, &plen) == 0 && peer.sin_family == AF_INET) {
        const char *s = inet_ntoa(peer.sin_addr);
        if (s && s[0]) snprintf(ip, sizeof(ip), "%s", s);
    }
    XLOG_I(TAG, "%s 请求来源 IP: %s", action, ip);
}

static int handle_post_assistant_wakeup(int fd, const char *body, const char *query) {
    log_request_source(fd, "唤醒助手");
    char cmd[] = "{\"cmd\":\"wakeup\"}";
    if (send_sair_cmd(cmd, sizeof(cmd) - 1) != 0)
        return send_error(fd, 502, "Failed to write wakeup command");
    int r = signal_sair("唤醒助手");
    if (r == -2) return send_error(fd, 404, "sair not running");
    if (r != 0) return send_error(fd, 500, "Cannot signal sair");
    return send_json(fd, 200, "{\"ok\":true}");
}

static int handle_post_assistant_abort(int fd, const char *body, const char *query) {
    log_request_source(fd, "中止对话");
    char cmd[] = "{\"cmd\":\"abort\"}";
    if (send_sair_cmd(cmd, sizeof(cmd) - 1) != 0)
        return send_error(fd, 502, "Failed to write abort command");
    int r = signal_sair("中止对话");
    if (r == -2) return send_error(fd, 404, "sair not running");
    if (r != 0) return send_error(fd, 500, "Cannot signal sair");
    return send_json(fd, 200, "{\"ok\":true}");
}

static int handle_post_assistant_activate(int fd, const char *body, const char *query) {
    char cmd[] = "{\"cmd\":\"activate\"}";
    if (send_sair_cmd(cmd, sizeof(cmd) - 1) != 0)
        return send_error(fd, 502, "Failed to write activate command");
    int r = signal_sair("激活助手");
    if (r == -2) return send_error(fd, 404, "sair not running");
    if (r != 0) return send_error(fd, 500, "Cannot signal sair");
    return send_json(fd, 200, "{\"code\":0,\"msg\":\"ok\"}");
}


/* ===== 音乐播放模式 / TF 自定义文件夹（HA 控制台与设备 xclock 共用配置文件） ===== */
#define XWEBD_MUSIC_MODE_PATH   "/var/upgrade/clock/music_mode.conf"
#define XWEBD_MUSIC_FOLDER_PATH "/var/upgrade/clock/music_folder.conf"
#define XWEBD_MUSIC_CACHE_MODE_PATH "/var/upgrade/clock/music_cache_dir.conf"
#define XWEBD_MEDIA_PLAY_SLEEP_PATH "/var/upgrade/clock/media_play_sleep.conf"
#define XWEBD_MUSIC_CACHE_TF "/mnt/card/music_cache"
#define XWEBD_MUSIC_CACHE_INTERNAL "/var/upgrade/music_cache"

static int xwebd_read_text(const char *path, char *buf, int cap) {
    if (!buf || cap <= 0) return -1;
    buf[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = (int)read(fd, buf, (size_t)(cap - 1));
    close(fd);
    if (n < 0) n = 0;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = '\0';
    return n;
}

static int xwebd_write_text_atomic(const char *path, const char *text) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t len = text ? strlen(text) : 0;
    ssize_t w = len ? write(fd, text, len) : 0;
    close(fd);
    if (w != (ssize_t)len) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

static const char *xwebd_music_mode_canon(const char *s) {
    if (!s) return NULL;
    while (*s == ' ' || *s == '\t') s++;
    if (!strcmp(s, "order")) return "order";
    if (!strcmp(s, "random")) return "random";
    if (!strcmp(s, "repeat")) return "repeat";
    if (!strcmp(s, "one")) return "one";
    return NULL;
}

static const char *xwebd_music_mode_read(void) {
    char b[32];
    if (xwebd_read_text(XWEBD_MUSIC_MODE_PATH, b, sizeof(b)) <= 0) return "order";
    const char *m = xwebd_music_mode_canon(b);
    return m ? m : "order";
}

static const char *xwebd_music_cache_mode_canon(const char *s) {
    if (!s) return NULL;
    while (*s == ' ' || *s == '\t') s++;
    if (!strcmp(s, "auto")) return "auto";
    if (!strcmp(s, "tf")) return "tf";
    if (!strcmp(s, "internal")) return "internal";
    return NULL;
}

static const char *xwebd_music_cache_mode_read(void) {
    char b[32];
    if (xwebd_read_text(XWEBD_MUSIC_CACHE_MODE_PATH, b, sizeof(b)) <= 0) return "auto";
    const char *m = xwebd_music_cache_mode_canon(b);
    return m ? m : "auto";
}

static const char *xwebd_music_cache_resolve(const char *mode, int *tf_avail) {
    int tf_ok = (access("/mnt/card", R_OK | W_OK) == 0) ? 1 : 0;
    if (tf_avail) *tf_avail = tf_ok;
    if (mode && strcmp(mode, "internal") == 0) return XWEBD_MUSIC_CACHE_INTERNAL;
    return tf_ok ? XWEBD_MUSIC_CACHE_TF : XWEBD_MUSIC_CACHE_INTERNAL;
}

static int xwebd_trim_copy(const char *s, size_t len, char *out, int cap) {
    while (len > 0 && (*s == ' ' || *s == '\t')) { s++; len--; }
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r')) len--;
    if (len >= (size_t)cap) return -1;
    memcpy(out, s, len);
    out[len] = '\0';
    return (int)len;
}

static int xwebd_folder_line_valid(const char *p) {
    if (!p || p[0] != '/') return 0;
    if (strstr(p, "..")) return 0;
    size_t n = strlen(p);
    if (n >= 160) return 0;
    if (strncmp(p, "/mnt/", 5) == 0) return 1;
    if (strcmp(p, "/var/upgrade/music") == 0 || strncmp(p, "/var/upgrade/music/", 19) == 0) return 1;
    return 0;
}

static int xwebd_music_folder_normalize(const char *raw, char *out, int cap, char *err, int errsz) {
    if (err && errsz > 0) err[0] = '\0';
    if (!out || cap < 2) return -1;
    out[0] = '\0';
    int o = 0, count = 0;
    const char *p = raw ? raw : "";
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n' && *e != '\r' && *e != ';') e++;
        char line[200];
        int len = xwebd_trim_copy(p, (size_t)(e - p), line, sizeof(line));
        if (len < 0) {
            if (err) snprintf(err, (size_t)errsz, "文件夹路径过长");
            return -1;
        }
        if (len > 0) {
            size_t ll = strlen(line);
            while (ll > 1 && line[ll - 1] == '/') line[--ll] = '\0';
            if (!xwebd_folder_line_valid(line)) {
                if (err) snprintf(err, (size_t)errsz, "路径需以 /mnt/ 或 /var/upgrade/music 开头，且不能包含 ..");
                return -1;
            }
            if (count >= 8) {
                if (err) snprintf(err, (size_t)errsz, "最多设置 8 个文件夹");
                return -1;
            }
            if (o + (int)strlen(line) + (o > 0 ? 2 : 1) >= cap) {
                if (err) snprintf(err, (size_t)errsz, "路径总长度过长");
                return -1;
            }
            if (o > 0) out[o++] = '\n';
            memcpy(out + o, line, strlen(line));
            o += (int)strlen(line);
            out[o] = '\0';
            count++;
        }
        p = e;
        while (*p == '\n' || *p == '\r' || *p == ';') p++;
    }
    return 0;
}

static int xwebd_json_text_field(const char *json, const char *key, char *out, int cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return -1;
    p++;
    int o = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else if (e == 'u') {
                int cp = 0;
                for (int k = 0; k < 4 && *p; k++) {
                    char h = *p++;
                    int v = (h >= '0' && h <= '9') ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10 : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : 0;
                    cp = (cp << 4) | v;
                }
                if (cp >= 0x800) {
                    if (o + 3 < cap) {
                        out[o++] = (char)(0xE0 | (cp >> 12));
                        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    }
                } else if (cp >= 0x80) {
                    if (o + 2 < cap) {
                        out[o++] = (char)(0xC0 | (cp >> 6));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    }
                } else c = (char)cp;
                continue;
            } else c = (unsigned char)e;
        }
        if (o + 1 < cap) out[o++] = (char)c;
    }
    out[o] = '\0';
    return 0;
}

static int handle_get_media_tf_folder(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    char text[1400];
    if (xwebd_read_text(XWEBD_MUSIC_FOLDER_PATH, text, sizeof(text)) < 0) text[0] = '\0';
    char esc[2800];
    json_escape(text, esc, sizeof(esc));
    char out[3200];
    snprintf(out, sizeof(out), "{\"ok\":true,\"text\":\"%s\"}", esc);
    return send_json(fd, 200, out);
}

static int handle_post_media_tf_folder(int fd, const char *body, const char *query) {
    (void)query;
    if (!body || !*body) return send_error(fd, 400, "Empty request body");
    char raw[1400] = "";
    if (xwebd_json_text_field(body, "text", raw, sizeof(raw)) != 0)
        return send_error(fd, 400, "Missing text");
    char norm[1200], err[160];
    if (xwebd_music_folder_normalize(raw, norm, sizeof(norm), err, sizeof(err)) != 0)
        return send_error(fd, 400, err[0] ? err : "Invalid folder");
    int rc = 0;
    if (norm[0]) {
        char withnl[1204];
        snprintf(withnl, sizeof(withnl), "%s\n", norm);
        rc = xwebd_write_text_atomic(XWEBD_MUSIC_FOLDER_PATH, withnl);
    } else {
        unlink(XWEBD_MUSIC_FOLDER_PATH);
    }
    if (rc != 0) return send_error(fd, 500, "Failed to save folder");
    XLOG_I(TAG, "TF 音乐文件夹已更新 (%d 个)", norm[0] ? 1 : 0);
    char esc[2800];
    json_escape(norm, esc, sizeof(esc));
    char out[3200];
    snprintf(out, sizeof(out), "{\"ok\":true,\"text\":\"%s\"}", esc);
    return send_json(fd, 200, out);
}

/* ===== 媒体播放控制（HA 控制台设备播放器使用） ===== */
static int handle_get_media_play_sleep(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    char b[16] = "";
    int en = 0;
    if (xwebd_read_text(XWEBD_MEDIA_PLAY_SLEEP_PATH, b, sizeof(b)) > 0) en = atoi(b) ? 1 : 0;
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"enabled\":%d}", en);
    return send_json(fd, 200, out);
}

static int handle_post_media_play_sleep(int fd, const char *body, const char *query) {
    (void)query;
    if (!body || !*body) return send_error(fd, 400, "Empty request body");
    int val = -1;
    if (parse_json_int(body, "enabled", &val) != 0 || (val != 0 && val != 1))
        return send_error(fd, 400, "enabled must be 0 or 1");
    const char *txt = val ? "1\n" : "0\n";
    if (xwebd_write_text_atomic(XWEBD_MEDIA_PLAY_SLEEP_PATH, txt) != 0)
        return send_error(fd, 500, "Failed to save");
    XLOG_I(TAG, "播放时自动息屏: %d", val);
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"enabled\":%d}", val);
    return send_json(fd, 200, out);
}

static int handle_get_media_cache_dir(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    const char *mode = xwebd_music_cache_mode_read();
    int tf_ok = 0;
    const char *resolved = xwebd_music_cache_resolve(mode, &tf_ok);
    char out[320];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"mode\":\"%s\",\"resolved\":\"%s\",\"tf_available\":%d}",
             mode, resolved, tf_ok);
    return send_json(fd, 200, out);
}

static int handle_post_media_cache_dir(int fd, const char *body, const char *query) {
    (void)query;
    if (!body || !*body) return send_error(fd, 400, "Empty request body");
    char raw[32] = "";
    if (xwebd_json_text_field(body, "mode", raw, sizeof(raw)) != 0)
        return send_error(fd, 400, "Missing mode");
    const char *mode = xwebd_music_cache_mode_canon(raw);
    if (!mode) return send_error(fd, 400, "Invalid mode");
    char line[32];
    snprintf(line, sizeof(line), "%s\n", mode);
    if (xwebd_write_text_atomic(XWEBD_MUSIC_CACHE_MODE_PATH, line) != 0)
        return send_error(fd, 500, "Failed to save cache dir");
    int tf_ok = 0;
    const char *resolved = xwebd_music_cache_resolve(mode, &tf_ok);
    XLOG_I(TAG, "音乐缓存路径: %s (%s)", mode, resolved);
    char out[320];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"mode\":\"%s\",\"resolved\":\"%s\",\"tf_available\":%d}",
             mode, resolved, tf_ok);
    return send_json(fd, 200, out);
}

static int handle_get_media_status(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    char buf[1024];
    int n = 0;
    const char *mode = xwebd_music_mode_read();
    int h = open("/tmp/sair_media.json", O_RDONLY);
    if (h >= 0) {
        n = (int)read(h, buf, sizeof(buf) - 1);
        close(h);
    }
    if (n > 0) {
        buf[n] = '\0';
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = '\0';
        if (n > 2 && buf[0] == '{') {
            if (buf[n - 1] == '}') {
                char out[1280];
                int m = snprintf(out, sizeof(out), "%.*s,\"mode\":\"%s\"}", n - 1, buf, mode);
                if (m > 0 && m < (int)sizeof(out))
                    return send_response(fd, 200, "application/json", out, m);
            }
            return send_response(fd, 200, "application/json", buf, n);
        }
    }
    char idle[320];
    snprintf(idle, sizeof(idle),
             "{\"ok\":true,\"playing\":false,\"paused\":false,\"song\":false,\"title\":\"\",\"id\":\"\",\"pos\":0,\"duration\":0,\"ended\":false,\"mode\":\"%s\"}",
             mode);
    return send_response(fd, 200, "application/json", idle, (int)strlen(idle));
}

static int handle_post_media_command(int fd, const char *body, const char *query) {
    (void)query;
    if (!body || !*body) return send_error(fd, 400, "Empty request body");
    char cmd[32] = "";
    if (parse_json_str(body, "cmd", cmd, sizeof(cmd)) != 0 || !cmd[0])
        return send_error(fd, 400, "Missing cmd");
    if (strcmp(cmd, "media_mode") == 0) {
        char mode_in[24] = "";
        if (parse_json_str(body, "mode", mode_in, sizeof(mode_in)) != 0 || !mode_in[0])
            return send_error(fd, 400, "Missing mode");
        const char *canon = xwebd_music_mode_canon(mode_in);
        if (!canon) return send_error(fd, 400, "Invalid mode");
        char line[32];
        snprintf(line, sizeof(line), "%s\n", canon);
        if (xwebd_write_text_atomic(XWEBD_MUSIC_MODE_PATH, line) != 0)
            return send_error(fd, 500, "Failed to save mode");
        XLOG_I(TAG, "音乐播放模式: %s", canon);
        char out[64];
        snprintf(out, sizeof(out), "{\"ok\":true,\"mode\":\"%s\"}", canon);
        return send_json(fd, 200, out);
    }
    char cmd_json[1024];
    int len = -1;
    if (strcmp(cmd, "media_toggle") == 0 || strcmp(cmd, "media_stop") == 0) {
        len = snprintf(cmd_json, sizeof(cmd_json), "{\"cmd\":\"%s\"}", cmd);
    } else if (strcmp(cmd, "stop_media") == 0) {
        len = snprintf(cmd_json, sizeof(cmd_json), "{\"cmd\":\"stop_media\"}");
    } else if (strcmp(cmd, "media_seek") == 0) {
        int pos = -1;
        if (parse_json_int(body, "pos", &pos) != 0 || pos < 0) return send_error(fd, 400, "Missing pos");
        if (pos > 3600) pos = 3600;
        len = snprintf(cmd_json, sizeof(cmd_json), "{\"cmd\":\"media_seek\",\"pos\":%d}", pos);
    } else if (strcmp(cmd, "music_play") == 0) {
        char q[256] = "";
        if (parse_json_str(body, "query", q, sizeof(q)) != 0 || !q[0]) return send_error(fd, 400, "Missing query");
        char eq[512];
        int oi = 0;
        for (const unsigned char *p = (const unsigned char *)q; *p && oi < (int)sizeof(eq) - 4; p++) {
            if (*p == '"' || *p == '\\') { eq[oi++] = '\\'; eq[oi++] = (char)*p; }
            else if (*p >= 0x20) eq[oi++] = (char)*p;
        }
        eq[oi] = '\0';
        len = snprintf(cmd_json, sizeof(cmd_json), "{\"cmd\":\"music_play\",\"query\":\"%s\"}", eq);
    } else {
        return send_error(fd, 400, "Unknown media command");
    }
    if (len <= 0 || len >= (int)sizeof(cmd_json)) return send_error(fd, 400, "Command too large");
    pid_t sair_pid = find_pid_by_name("sair_main");
    if (sair_pid <= 0) sair_pid = find_pid_by_name("sair");
    if (sair_pid <= 0) return send_error(fd, 404, "sair not running");
    if (send_sair_cmd(cmd_json, len) != 0) return send_error(fd, 502, "Failed to write media command");
    kill(sair_pid, SIGUSR1);
    XLOG_I(TAG, "媒体命令: %s", cmd);
    return send_json(fd, 200, "{\"ok\":true}");
}

static int handle_get_assistant_config(int fd, const char *body, const char *query) {
    if (access(XWEBD_SAIR_BIN, F_OK) != 0)
        return send_json(fd, 200, "{\"ws_url\":\"\",\"ws_token\":\"\",\"log_level\":\"\",\"mcp_endpoint\":\"\",\"listening_mode\":\"\"}");

    /* sair_config.json 含 use_limit 全块(~700B)且随字段增加膨胀, 8192 防截断 */
    char buf[8192] = "";
    int cfd = open("/tmp/sair_config.json", O_RDONLY);
    if (cfd >= 0) {
        int n = read(cfd, buf, sizeof(buf) - 1);
        close(cfd);
        if (n > 0) {
            buf[n] = '\0';
            return send_json(fd, 200, buf);
        }
    }
    return send_json(fd, 200, "{\"ws_url\":\"\",\"ws_token\":\"\",\"log_level\":\"\",\"mcp_endpoint\":\"\",\"listening_mode\":\"\"}");
}

static int handle_put_assistant_config(int fd, const char *body, const char *query) {
    if (!body || !*body) return send_error(fd, 400, "Empty request body");

    int body_len = strlen(body);
    if (body_len < 2 || body[0] != '{' || body[body_len - 1] != '}')
        return send_error(fd, 400, "Invalid JSON body");

    char cmd_json[4096];
    int inner_len = body_len - 2;
    int cmd_len = snprintf(cmd_json, sizeof(cmd_json),
        "{\"cmd\":\"set_config\",%.*s}", inner_len, body + 1);
    if (cmd_len >= (int)sizeof(cmd_json))
        return send_error(fd, 400, "Config too large");

    {
        char ws_url[512] = {0};
        if (parse_json_str(body, "custom_ws_url", ws_url, sizeof(ws_url)) == 0) {
            strncpy(g_persist_custom_ws_url, ws_url, sizeof(g_persist_custom_ws_url) - 1);
            save_persist_conf();
            XLOG_I(TAG, "自定义WS URL(随助手配置): %s", ws_url);
        }
    }

    pid_t sair_pid = find_pid_by_name("sair_main");
    if (sair_pid <= 0) sair_pid = find_pid_by_name("sair");

    if (sair_pid <= 0) {
        XLOG_W(TAG, "配置变更: sair未运行，仅保存xwebd持久化配置");
        return send_error(fd, 404, "sair not running");
    }

    if (send_sair_cmd(cmd_json, cmd_len) != 0)
        return send_error(fd, 502, "Failed to write config command");

    kill(sair_pid, SIGUSR1);
    XLOG_I(TAG, "配置变更: SIGUSR1 -> pid %d", sair_pid);

    return send_json(fd, 200, "{\"ok\":true}");
}

static int handle_get_assistant_diag(int fd, const char *body, const char *query) {
    if (access(XWEBD_SAIR_BIN, F_OK) != 0)
        return send_json(fd, 200, "{\"ok_count\":0,\"fail_count\":1,\"total\":1,\"summary\":\"助手未安装\",\"items\":[{\"name\":\"助手状态\",\"ok\":false,\"message\":\"助手未安装\"}]}");

    pid_t sair_pid = find_pid_by_name("sair_main");
    if (sair_pid <= 0) sair_pid = find_pid_by_name("sair");
    if (sair_pid <= 0) return send_json(fd, 200, "{\"ok_count\":0,\"fail_count\":1,\"total\":1,\"summary\":\"助手未运行\",\"items\":[{\"name\":\"助手状态\",\"ok\":false,\"message\":\"助手未运行\"}]}");

    unlink("/tmp/sair_diag.json");

    int req_fd = open("/tmp/sair_diag_request", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (req_fd >= 0) close(req_fd);

    if (sair_pid > 0) kill(sair_pid, SIGUSR1);

    for (int retry = 0; retry < 10; retry++) {
        usleep(100000);
        int dfd = open("/tmp/sair_diag.json", O_RDONLY);
        if (dfd >= 0) {
            char buf[16384] = "";
            int n = read(dfd, buf, sizeof(buf) - 1);
            close(dfd);
            if (n > 0) {
                unlink("/tmp/sair_diag.json");
                buf[n] = '\0';
                return send_json(fd, 200, buf);
            }
        }
    }
    return send_json(fd, 200, "{\"ok_count\":0,\"fail_count\":1,\"total\":1,\"summary\":\"诊断信息不可用\",\"items\":[{\"name\":\"诊断\",\"ok\":false,\"message\":\"无法读取诊断信息\"}]}");
}

/* ===== 路由表 ===== */

static int handle_post_self_update(int fd, const char *body, const char *query) {
    if (access(XWEBD_BASE_DIR "/xwebd_new", F_OK) != 0)
        return send_error(fd, 404, "xwebd_new not found");
    if (!is_valid_elf_file(XWEBD_BASE_DIR "/xwebd_new", 100000))
        return send_error(fd, 400, "xwebd_new invalid or too small");

    char self_path[512] = {0};
    int n = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (n <= 0 || n >= (int)sizeof(self_path) - 1) return send_error(fd, 500, "Cannot determine self path");
    self_path[n] = '\0';

    char old_path[PATH_MAX];
    snprintf(old_path, sizeof(old_path), "%s_old", self_path);
    unlink(old_path);
    if (rename(self_path, old_path) != 0)
        return send_error(fd, 500, "Cannot rename current binary");
    if (rename(XWEBD_BASE_DIR "/xwebd_new", self_path) != 0) {
        if (rename(old_path, self_path) != 0)
            XLOG_E(TAG, "自更新回滚失败! 手动恢复: mv %s %s", old_path, self_path);
        return send_error(fd, 500, "Cannot rename new binary");
    }
    chmod(self_path, 0755);

    XLOG_I(TAG, "自更新冷更新: 二进制已替换, 重启设备");
    send_json(fd, 200, "{\"ok\":true,\"method\":\"cold_update\"}");
    fsync(fd);
    usleep(100000);
    sync();
    reboot(RB_AUTOBOOT);
    return 0;
}

static int handle_post_clock_update(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    const char *newp = XWEBD_BASE_DIR "/clock/xclock.new";
    const char *dst  = XWEBD_BASE_DIR "/clock/xclock";
    const char *bak  = XWEBD_BASE_DIR "/clock/xclock.bak";
    struct stat st;
    if (stat(newp, &st) != 0 || st.st_size < 200000)
        return send_error(fd, 404, "clock/xclock.new not found or invalid");
    int vfd = open(newp, O_RDONLY);
    unsigned char magic[4] = {0};
    if (vfd >= 0) {
        ssize_t rn = read(vfd, magic, sizeof(magic));
        close(vfd);
        if (rn != (ssize_t)sizeof(magic)) return send_error(fd, 400, "clock/xclock.new read failed");
    }
    if (magic[0] != 0x7f || magic[1] != 'E' || magic[2] != 'L' || magic[3] != 'F')
        return send_error(fd, 400, "clock/xclock.new is not an ELF binary");
    chmod(newp, 0755);
    unlink(bak);
    if (rename(dst, bak) != 0 && errno != ENOENT)
        return send_error(fd, 500, "backup old xclock failed");
    if (rename(newp, dst) != 0) {
        if (access(bak, F_OK) == 0) rename(bak, dst);
        return send_error(fd, 500, "replace xclock failed");
    }
    chmod(dst, 0755);
    const char *sup_new = XWEBD_BASE_DIR "/clock/xclock_supervisor.sh.new";
    const char *sup_dst = XWEBD_BASE_DIR "/clock/xclock_supervisor.sh";
    if (access(sup_new, F_OK) == 0) {
        chmod(sup_new, 0755);
        rename(sup_new, sup_dst);
    }
    /* 可选：随 xclock 更新一起下发 replacement launcher；内容相同不重复替换/不提示重启 */
    int launcher_updated = 0;
    const char *lnp  = XWEBD_BASE_DIR "/launcher.new";
    const char *ldst = XWEBD_BASE_DIR "/launcher";
    const char *lbak = XWEBD_BASE_DIR "/launcher.bak";
    if (access(lnp, F_OK) == 0) {
        if (!is_valid_elf_file(lnp, 4000)) {
            XLOG_W(TAG, "launcher.new 非法 ELF，已忽略");
            unlink(lnp);
        } else if (!launcher_updated && files_identical(lnp, ldst)) {
            unlink(lnp);
        } else {
            chmod(lnp, 0755);
            unlink(lbak);
            if (rename(ldst, lbak) != 0 && errno != ENOENT) {
                XLOG_E(TAG, "launcher 备份失败: %s", strerror(errno));
            } else if (rename(lnp, ldst) != 0) {
                if (access(lbak, F_OK) == 0) rename(lbak, ldst);
                XLOG_E(TAG, "launcher 替换失败: %s", strerror(errno));
            } else {
                chmod(ldst, 0755);
                launcher_updated = 1;
                XLOG_I(TAG, "launcher 已更新: 新版本将在下次重启后生效");
            }
        }
    }
    XLOG_I(TAG, "xclock 更新: 二进制已替换, 通知 xclock 重启%s", launcher_updated ? " (launcher 已更新, 需重启)" : "");
    system("kill -TERM $(pidof xclock) 2>/dev/null");
    if (launcher_updated)
        return send_json(fd, 200, "{\"ok\":true,\"method\":\"xclock_update\",\"launcher_updated\":true,\"reboot_required\":true}");
    return send_json(fd, 200, "{\"ok\":true,\"method\":\"xclock_update\"}");
}

static int handle_get_index(int fd, const char *body, const char *query) {
    (void)body; (void)query;
    return send_response(fd, 200, "text/html; charset=utf-8", XWEBD_INDEX_HTML, (int)(sizeof(XWEBD_INDEX_HTML) - 1));
}

static const route_t g_routes[] = {
    {"GET",    "/",                        handle_get_index},
    {"GET",    "/index.html",               handle_get_index},
    {"GET",    "/api/ping",                handle_get_ping},
    {"GET",    "/api/network/test",        handle_get_network_test},
    {"GET",    "/api/version",             handle_get_version},
    {"GET",    "/api/updates/local",       handle_get_updates_local},
    {"GET",    "/api/updates/config",      handle_get_updates_config},
    {"PUT",    "/api/updates/config",      handle_put_updates_config},
    {"GET",    "/api/assistant/live",      handle_get_assistant_live},
    {"POST",   "/api/system/repair",       handle_post_system_repair},
    {"POST",   "/api/system/restore_stock", handle_post_restore_stock},
    {"GET",    "/api/system/backup_config", handle_get_backup_config},
    {"POST",   "/api/system/restore_config", handle_post_restore_config},
    {"GET",    "/api/config",              handle_get_config},
    {"PUT",    "/api/config",              handle_put_config},
    {"GET",    "/api/system",              handle_get_system},
    {"GET",    "/api/logs",                handle_get_logs},
    {"POST",   "/api/logs/clean",          handle_post_logs_clean},
    {"POST",   "/api/poweroff",            handle_post_poweroff},
    {"POST",   "/api/reboot",              handle_post_reboot},
    {"GET",    "/api/files/download",       handle_download_file},
    {"GET",    "/api/services",             handle_get_services},
    {"POST",   "/api/services/toggle",      handle_post_service_toggle},
    {"GET",    "/api/diag",                 handle_get_diag},
    {"GET",    "/api/assistant/env",        handle_get_assistant_env},
    {"GET",    "/api/assistant/status",      handle_get_assistant_status},
    {"GET",    "/api/assistant/config",      handle_get_assistant_config},
    {"PUT",    "/api/assistant/config",      handle_put_assistant_config},
    {"GET",    "/api/assistant/diag",        handle_get_assistant_diag},
    {"GET",    "/api/assistant/logs",        handle_get_assistant_logs},
    {"POST",   "/api/assistant/deploy",      handle_post_assistant_deploy},
    {"POST",   "/api/assistant/update",      handle_post_assistant_update},
    {"POST",   "/api/assistant/upgrade",     handle_post_assistant_upgrade},
    {"POST",   "/api/assistant/wakeup",      handle_post_assistant_wakeup},
    {"POST",   "/api/assistant/abort",       handle_post_assistant_abort},
    {"POST",   "/api/assistant/activate",     handle_post_assistant_activate},
    {"GET",    "/api/media/status",           handle_get_media_status},
    {"POST",   "/api/media/command",          handle_post_media_command},
    {"GET",    "/api/media/tf_folder",        handle_get_media_tf_folder},
    {"POST",   "/api/media/tf_folder",        handle_post_media_tf_folder},
    {"GET",    "/api/media/cache_dir",        handle_get_media_cache_dir},
    {"POST",   "/api/media/cache_dir",        handle_post_media_cache_dir},
    {"GET",    "/api/media/play_sleep",       handle_get_media_play_sleep},
    {"POST",   "/api/media/play_sleep",       handle_post_media_play_sleep},
    {"POST",   "/api/assistant/uninstall",   handle_post_assistant_uninstall},
    {"POST",   "/api/assistant/logs/clear",  handle_post_assistant_logs_clear},
    {"POST",   "/api/self-update",           handle_post_self_update},
    {"POST",   "/api/clock/update",          handle_post_clock_update},
    /* 插件管理(B0 框架, 见 plugin_gateway.c) */
    {"GET",    "/api/plugins",              xwplug_handle_list},
    {"POST",   "/api/plugins/restart",      xwplug_handle_restart},
    {"POST",   "/api/plugins/remove",       xwplug_handle_remove},
    {"POST",   "/api/plugins/install",      xwplug_handle_install},
{"POST",   "/api/plugins/toggle",       xwplug_handle_toggle_disable},
    {NULL, NULL, NULL}
};

/* ===== 上传处理 ===== */

static void ensure_upload_dirs(const char *path)
{
    char buf[PATH_MAX];
    snprintf(buf, sizeof(buf), "%s", path);
    char *slash = strrchr(buf, '/');
    if (!slash || slash == buf) return;
    *slash = '\0';
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buf, 0755);
            *p = '/';
        }
    }
    mkdir(buf, 0755);
}

static void do_upload_child(int client_fd, const char *boundary, int content_length,
                           const char *body_read, int body_read_len) {
    xlog_close();

    char fbuf[XWEBD_FILE_BUF_SIZE];

    char tmp_path[PATH_MAX] = XWEBD_BASE_DIR "/.upload_XXXXXX";
    int tmp_fd = mkstemp(tmp_path);
    if (tmp_fd < 0) {
        send_error(client_fd, 500, "Cannot create temp file");
        _exit(1);
    }

    int boundary_len = strlen(boundary);
    char end_marker[140];
    int end_marker_len = snprintf(end_marker, sizeof(end_marker), "\r\n--%s--", boundary);
    (void)boundary_len;

    char filename[256] = "";
    int total_read = 0;
    int in_header = 1;
    int found_file = 0;
    int from_socket = 0;

    while (total_read < content_length) {
        int n;
        if (!from_socket && body_read_len > 0 && total_read < body_read_len) {
            int avail = body_read_len - total_read;
            int to_copy = avail < (int)sizeof(fbuf) ? avail : (int)sizeof(fbuf);
            memcpy(fbuf, body_read + total_read, to_copy);
            n = to_copy;
        } else {
            from_socket = 1;
            int to_read = sizeof(fbuf);
            if (content_length - total_read < to_read) to_read = content_length - total_read;
            n = recv(client_fd, fbuf, to_read, 0);
            if (n <= 0) break;
        }
        total_read += n;

        if (in_header) {
            char *hdr_end = strstr(fbuf, "\r\n\r\n");
            if (hdr_end) {
                char *fn_pos = strstr(fbuf, "filename=\"");
                if (fn_pos) {
                    fn_pos += 10;
                    char *fn_end = strchr(fn_pos, '"');
                    if (fn_end) {
                        int fn_len = (int)(fn_end - fn_pos);
                        if (fn_len >= (int)sizeof(filename)) fn_len = sizeof(filename) - 1;
                        memcpy(filename, fn_pos, fn_len);
                        filename[fn_len] = '\0';
                    }
                }
                in_header = 0;
                found_file = 1;
                int hdr_size = (int)(hdr_end - fbuf) + 4;
                int body_data = n - hdr_size;
                if (body_data > 0) {
                    ssize_t w = write(tmp_fd, fbuf + hdr_size, body_data);
                    if (w != body_data) { close(tmp_fd); remove(tmp_path); send_error(client_fd, 500, "Write failed"); _exit(1); }
                }
            }
        } else if (found_file) {
            ssize_t w = write(tmp_fd, fbuf, n);
            if (w != n) { close(tmp_fd); remove(tmp_path); send_error(client_fd, 500, "Write failed"); _exit(1); }
        }
    }

    if (found_file) {
        off_t file_size = lseek(tmp_fd, 0, SEEK_END);
        if (file_size > end_marker_len) {
            int search_len = end_marker_len + 4;
            if (search_len > (int)sizeof(fbuf)) search_len = (int)sizeof(fbuf);
            lseek(tmp_fd, file_size - search_len, SEEK_SET);
            int rn = read(tmp_fd, fbuf, search_len);
            char *ep = NULL;
            int i;
            for (i = 0; i <= rn - end_marker_len; i++) {
                if (memcmp(fbuf + i, end_marker, end_marker_len) == 0) {
                    ep = fbuf + i;
                    break;
                }
            }
            if (ep) {
                off_t cut_pos = file_size - search_len + (ep - fbuf);
                ftruncate(tmp_fd, cut_pos);
            }
        }
    }

    close(tmp_fd);

    if (!found_file || filename[0] == '\0') {
        remove(tmp_path);
        send_error(client_fd, 400, "No file found in upload");
        _exit(1);
    }

    char final_path[PATH_MAX];
    if (strncmp(filename, "mnt/card/", 9) == 0 || strncmp(filename, "/mnt/card/", 10) == 0)
        snprintf(final_path, sizeof(final_path), "%s%s", filename[0] == '/' ? "" : "/", filename);
    else
        snprintf(final_path, sizeof(final_path), "%s/%s", XWEBD_BASE_DIR, filename);

    char resolved[PATH_MAX];
    if (validate_path(final_path, resolved, sizeof(resolved)) != 0) {
        remove(tmp_path);
        send_error(client_fd, 400, "Invalid destination path");
        _exit(1);
    }
    ensure_upload_dirs(resolved);

    if (rename(tmp_path, resolved) != 0) {
        remove(tmp_path);
        send_error(client_fd, 500, "Failed to save file");
        _exit(1);
    }

    struct stat st;
    stat(resolved, &st);
    char resp[256];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"path\":\"%s\",\"size\":%ld}", resolved, (long)st.st_size);
    send_json(client_fd, 200, resp);
    _exit(0);
}

static void do_upload_raw_child(int client_fd, const char *filename, int content_length,
                                const char *body_read, int body_read_len) {
    xlog_close();

    int to_tf = (strncmp(filename, "mnt/card/", 9) == 0 || strncmp(filename, "/mnt/card/", 10) == 0);
    char tmp_path[PATH_MAX];
    if (to_tf) snprintf(tmp_path, sizeof(tmp_path), "/mnt/card/.upload_XXXXXX");
    else snprintf(tmp_path, sizeof(tmp_path), "%s/.upload_XXXXXX", XWEBD_BASE_DIR);
    int tmp_fd = mkstemp(tmp_path);
    if (tmp_fd < 0) {
        send_error(client_fd, 500, "Cannot create temp file");
        _exit(1);
    }

    char fbuf[XWEBD_FILE_BUF_SIZE];
    int total_read = 0;
    int from_socket = 0;

    while (total_read < content_length) {
        int n;
        if (!from_socket && body_read_len > 0 && total_read < body_read_len) {
            int avail = body_read_len - total_read;
            int to_copy = avail < (int)sizeof(fbuf) ? avail : (int)sizeof(fbuf);
            memcpy(fbuf, body_read + total_read, to_copy);
            n = to_copy;
        } else {
            from_socket = 1;
            int to_read = sizeof(fbuf);
            if (content_length - total_read < to_read) to_read = content_length - total_read;
            n = recv(client_fd, fbuf, to_read, 0);
            if (n <= 0) break;
        }
        if (n > 0) {
            ssize_t w = write(tmp_fd, fbuf, n);
            if (w != n) { close(tmp_fd); remove(tmp_path); send_error(client_fd, 500, "Write failed"); _exit(1); }
        }
        total_read += n;
    }

    close(tmp_fd);

    char final_path[PATH_MAX];
    if (to_tf)
        snprintf(final_path, sizeof(final_path), "%s%s", filename[0] == '/' ? "" : "/", filename);
    else
        snprintf(final_path, sizeof(final_path), "%s/%s", XWEBD_BASE_DIR, filename);

    char resolved[PATH_MAX];
    if (validate_path(final_path, resolved, sizeof(resolved)) != 0) {
        remove(tmp_path);
        send_error(client_fd, 400, "Invalid destination path");
        _exit(1);
    }
    ensure_upload_dirs(resolved);

    if (rename(tmp_path, resolved) != 0) {
        remove(tmp_path);
        send_error(client_fd, 500, "Failed to save file");
        _exit(1);
    }

    struct stat st;
    stat(resolved, &st);
    char resp[256];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"path\":\"%s\",\"size\":%ld}", resolved, (long)st.st_size);
    send_json(client_fd, 200, resp);
    _exit(0);
}

static int handle_upload_raw(int client_fd, const char *content_type, int content_length,
                              const char *body_read, int body_read_len, const char *req_buf) {
    if (content_length <= 0) return send_error(client_fd, 400, "Missing Content-Length");

    int max_bytes = g_upload_max_mb * 1024 * 1024;
    if (content_length > max_bytes) {
        char err[64];
        snprintf(err, sizeof(err), "File too large (max %dMB)", g_upload_max_mb);
        return send_error(client_fd, 400, err);
    }

    pid_t existing = g_upload_pid;
    if (existing > 0) {
        char check[64];
        snprintf(check, sizeof(check), "/proc/%d/comm", existing);
        if (access(check, F_OK) == 0) return send_error(client_fd, 503, "Upload in progress");
    }

    char filename[256] = "";
    char *xfn = strcasestr(req_buf, "X-Filename:");
    if (xfn) {
        xfn += 11;
        while (*xfn == ' ') xfn++;
        int i = 0;
        while (*xfn && *xfn != '\r' && *xfn != '\n' && i < (int)sizeof(filename) - 1)
            filename[i++] = *xfn++;
        filename[i] = '\0';
    }
    if (filename[0] == '\0') return send_error(client_fd, 400, "Missing X-Filename header");

    pid_t pid_file = open(XWEBD_UPLOAD_PID_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (pid_file >= 0) { char pbuf[16]; snprintf(pbuf, sizeof(pbuf), "%d", getpid()); write(pid_file, pbuf, strlen(pbuf)); close(pid_file); }

    pid_t pid = fork();
    if (pid < 0) return send_error(client_fd, 500, "Fork failed");

    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        for (int fd_i = 3; fd_i < 1024; fd_i++) {
            if (fd_i != client_fd) close(fd_i);
        }
        do_upload_raw_child(client_fd, filename, content_length, body_read, body_read_len);
    }

    g_upload_pid = pid;
    XLOG_I(TAG, "原始上传开始: pid=%d, filename=%s, content_length=%d", pid, filename, content_length);
    return 1;
}

static int handle_upload(int client_fd, const char *content_type, int content_length,
                        const char *body_read, int body_read_len) {
    if (content_length <= 0) return send_error(client_fd, 400, "Missing Content-Length");

    int max_bytes = g_upload_max_mb * 1024 * 1024;
    if (content_length > max_bytes) {
        char err[64];
        snprintf(err, sizeof(err), "File too large (max %dMB)", g_upload_max_mb);
        return send_error(client_fd, 400, err);
    }

    pid_t existing = g_upload_pid;
    if (existing > 0) {
        char check[64];
        snprintf(check, sizeof(check), "/proc/%d/comm", existing);
        if (access(check, F_OK) == 0) return send_error(client_fd, 503, "Upload in progress");
    }

    const char *boundary = NULL;
    if (content_type) {
        const char *b = strstr(content_type, "boundary=");
        if (b) { b += 9; boundary = b; }
    }
    if (!boundary) return send_error(client_fd, 400, "Missing boundary in Content-Type");

    char boundary_copy[128];
    strncpy(boundary_copy, boundary, sizeof(boundary_copy) - 1);
    boundary_copy[sizeof(boundary_copy) - 1] = '\0';
    char *semi = strchr(boundary_copy, ';');
    if (semi) *semi = '\0';

    pid_t pid_file = open(XWEBD_UPLOAD_PID_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (pid_file >= 0) { char pbuf[16]; snprintf(pbuf, sizeof(pbuf), "%d", getpid()); write(pid_file, pbuf, strlen(pbuf)); close(pid_file); }

    pid_t pid = fork();
    if (pid < 0) return send_error(client_fd, 500, "Fork failed");

    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        for (int fd_i = 3; fd_i < 1024; fd_i++) {
            if (fd_i != client_fd) close(fd_i);
        }
        do_upload_child(client_fd, boundary_copy, content_length, body_read, body_read_len);
    }

    g_upload_pid = pid;
    XLOG_I(TAG, "上传开始: pid=%d, content_length=%d", pid, content_length);
    return 1;
}

/* ===== HTTP请求处理 ===== */

static int handle_request(int client_fd) {
    char req_buf[XWEBD_REQ_BUF_SIZE];
    int total = 0;
    time_t start_time = time(NULL);

    while (total < XWEBD_REQ_BUF_SIZE - 1) {
        if (time(NULL) - start_time >= XWEBD_REQUEST_TIMEOUT) return -1;
        struct pollfd pfd = {client_fd, POLLIN, 0};
        int pret = poll(&pfd, 1, 1000);
        if (pret < 0) return -1;
        if (pret == 0) continue;
        int n = recv(client_fd, req_buf + total, XWEBD_REQ_BUF_SIZE - 1 - total, 0);
        if (n <= 0) return -1;
        total += n;
        req_buf[total] = '\0';
        if (strstr(req_buf, "\r\n\r\n")) break;
    }

    if (total == 0) return -1;

    char method[16] = {0};
    char path[512] = {0};
    sscanf(req_buf, "%15s %511s", method, path);

    char *query = strchr(path, '?');
    if (query) *query++ = '\0';

    char *body_start = strstr(req_buf, "\r\n\r\n");
    int header_len = 0;
    if (body_start) {
        header_len = (int)(body_start - req_buf) + 4;
        body_start += 4;
    }

    int content_length = 0;
    {
        char *cl = strcasestr(req_buf, "Content-Length:");
        if (cl) content_length = atoi(cl + 15);
    }

    int body_received = total - header_len;
    if (body_received < 0) body_received = 0;

    while (body_received < content_length && total < XWEBD_REQ_BUF_SIZE - 1) {
        if (time(NULL) - start_time >= XWEBD_REQUEST_TIMEOUT) return -1;
        struct pollfd pfd = {client_fd, POLLIN, 0};
        int pret = poll(&pfd, 1, 1000);
        if (pret < 0) return -1;
        if (pret == 0) continue;
        int n = recv(client_fd, req_buf + total, XWEBD_REQ_BUF_SIZE - 1 - total, 0);
        if (n <= 0) break;
        total += n;
        body_received += n;
    }
    req_buf[total] = '\0';

    const char *body = body_start;
    if (body_received <= 0 || content_length == 0) body = NULL;

    char content_type[256] = "";
    {
        char *ct = strcasestr(req_buf, "Content-Type:");
        if (ct) {
            ct += 13;
            while (*ct == ' ') ct++;
            int i = 0;
            while (*ct && *ct != '\r' && *ct != '\n' && i < (int)sizeof(content_type) - 1)
                content_type[i++] = *ct++;
            content_type[i] = '\0';
        }
    }

    XLOG_D(TAG, "%s %s", method, path);

    {
        pid_t wp;
        while ((wp = waitpid(-1, NULL, WNOHANG)) > 0) {
            if (wp == g_upload_pid) g_upload_pid = 0;
        }
    }

    /* 上传路由(特殊处理，需要额外参数) */
    if (strcmp(method, "POST") == 0) {
        if (strcmp(path, "/api/files/upload") == 0)
            return handle_upload(client_fd, content_type, content_length, body, body_received);
        if (strcmp(path, "/api/upload") == 0)
            return handle_upload_raw(client_fd, content_type, content_length, body, body_received, req_buf);
    }

    /* 功能插件化改写(纯粹化: 四功能全量交插件, 未装=404/离线=503 由网关回复;
     * download/upload 大文件流式走核心) */
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/files") == 0)
        return xwplug_forward(client_fd, "GET", "files/list", query, NULL, 0);
    if (strcmp(method, "DELETE") == 0 && strcmp(path, "/api/files") == 0)
        return xwplug_forward(client_fd, "GET", "files/delete", query, NULL, 0);
    if (strcmp(method, "DELETE") == 0 && strcmp(path, "/api/files/download") == 0)
        return xwplug_forward(client_fd, "GET", "files/delete", query, NULL, 0);
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/files/batch-delete") == 0)
        return xwplug_forward(client_fd, "POST", "files/batch-delete", query, body, body_received);
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/files/cleanup") == 0)
        return xwplug_forward(client_fd, "GET", "files/cleanup", query, NULL, 0);
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/processes") == 0)
        return xwplug_forward(client_fd, "GET", "procs/list", query, NULL, 0);
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/processes/control") == 0)
        return xwplug_forward(client_fd, "POST", "procs/control", query, body, body_received);
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/usb/mode") == 0)
        return xwplug_forward(client_fd, "GET", "usb/mode", query, NULL, 0);
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/usb/mode") == 0)
        return xwplug_forward(client_fd, "POST", "usb/mode", query, body, body_received);
    /* 灯控聚合插件(2026-08-31): 屏幕背光并入 xwplug-lights */
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/backlight") == 0)
        return xwplug_forward(client_fd, "GET", "lights/backlight", query, NULL, 0);
    if (strcmp(method, "PUT") == 0 && strcmp(path, "/api/backlight") == 0)
        return xwplug_forward(client_fd, "PUT", "lights/backlight", query, body, body_received);

    /* 路由表查找 */
    for (int i = 0; g_routes[i].handler; i++) {
        if (strcmp(method, g_routes[i].method) == 0 && strcmp(path, g_routes[i].path) == 0)
            return g_routes[i].handler(client_fd, body, query);
    }

    /* 插件转发: /api/plugin/<name>/<sub...> (精确路由优先, 故插件不会遮蔽内置端点) */
    if (strncmp(path, "/api/plugin/", 12) == 0)
        return xwplug_forward(client_fd, method, path + 12, query, body, body_received);

    /* CORS预检 */
    if (strcmp(method, "OPTIONS") == 0)
        return send_json(client_fd, 200, "{}");

    return send_error(client_fd, 404, "Not found");
}

/* ===== 工作进程与看门狗 ===== */

static void cleanup_startup_residuals(void) {
    if (access(XWEBD_TEST_SH_NEW, F_OK) == 0) {
        XLOG_I(TAG, "清理残留文件 %s", XWEBD_TEST_SH_NEW);
        unlink(XWEBD_TEST_SH_NEW);
    }
}

static void signal_handler(int sig) {
    if (sig == SIGTERM || sig == SIGINT) {
        XLOG_I(TAG, "收到信号 %d, 设置g_running=0", sig);
        g_running = 0;
    }
}

static void worker_loop(void) {
    g_running = 1;
    prctl(PR_SET_PDEATHSIG, SIGTERM);

    xlog_init(NULL);
    XLOG_I(TAG, "xwebd工作进程已启动 (v%s, 端口 %d)", XWEBD_VERSION, g_port);

    cpu_sample_update();
    cleanup_startup_residuals();
    load_persist_conf();
    apply_persist_conf();
    xwplug_init();

    g_server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_server_fd < 0) {
        XLOG_E(TAG, "创建服务器套接字失败: %s", strerror(errno));
        _exit(2);
    }

    int opt = 1;
    setsockopt(g_server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    /* 防止 system()/fork 拉起的子进程(如 telnetd)继承监听 socket 占住 8080:
     * 之前通过面板开启 Telnet 时, telnetd 继承了 xwebd 的监听 fd, xwebd
     * 重启后新进程因端口被 telnetd 占用而启动失败。 */
    fcntl(g_server_fd, F_SETFD, FD_CLOEXEC);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(g_port);

    if (bind(g_server_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        XLOG_E(TAG, "端口 %d 已被占用: %s", g_port, strerror(errno));
        if (!g_daemon) fprintf(stderr, "端口 %d 已被占用\n", g_port);
        close(g_server_fd);
        _exit(2);
    }

    if (listen(g_server_fd, 4) != 0) {
        XLOG_E(TAG, "监听失败: %s", strerror(errno));
        close(g_server_fd);
        _exit(2);
    }

    /* 非阻塞 accept：浏览器会并行建立多个预连接，若同步等待首个请求会阻塞 10s。
     * 下面用多客户端 poll 把已 accept 的连接挂起等待可读，只对已有数据的请求同步处理。 */
    {
        int fl = fcntl(g_server_fd, F_GETFL, 0);
        if (fl >= 0) fcntl(g_server_fd, F_SETFL, fl | O_NONBLOCK);
    }

    XLOG_I(TAG, "xwebd正在监听端口 %d", g_port);

#define XWEBD_MAX_PENDING_CLIENTS 16
    int pending_fds[XWEBD_MAX_PENDING_CLIENTS];
    time_t pending_since[XWEBD_MAX_PENDING_CLIENTS];
    int pending_n = 0;

    while (g_running) {
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        xwplug_tick();

        if (g_led_pending_value >= 0 && time(NULL) >= g_led_retry_time) {
            if (send_led_cmd(g_led_pending_value) == 0) {
                XLOG_I(TAG, "呼吸灯延迟恢复: 成功 enable=%d", g_led_pending_value);
                g_led_pending_value = -1;
            } else {
                g_led_retry_time = time(NULL) + 10;
            }
        }

        time_t now_t = time(NULL);
        /* 清理长时间未发送请求的预连接/空闲连接 */
        for (int i = 0; i < pending_n; ) {
            if (now_t - pending_since[i] >= 2) {
                close(pending_fds[i]);
                pending_fds[i] = pending_fds[pending_n - 1];
                pending_since[i] = pending_since[pending_n - 1];
                pending_n--;
            } else {
                i++;
            }
        }

        struct pollfd pfds[1 + XWEBD_MAX_PENDING_CLIENTS];
        int old_pending_n = pending_n;
        pfds[0].fd = g_server_fd; pfds[0].events = POLLIN; pfds[0].revents = 0;
        for (int i = 0; i < old_pending_n; i++) {
            pfds[i + 1].fd = pending_fds[i];
            pfds[i + 1].events = POLLIN;
            pfds[i + 1].revents = 0;
        }
        int pret = poll(pfds, (nfds_t)(1 + old_pending_n), 500);
        if (pret <= 0) continue;

        /* 1) 接收所有排队的新连接（非阻塞），只挂起等待首包，不在此阻塞 */
        if (pfds[0].revents & POLLIN) {
            for (;;) {
                struct sockaddr_in client_addr;
                socklen_t addr_len = sizeof(client_addr);
                int client_fd = accept(g_server_fd, (struct sockaddr *)&client_addr, &addr_len);
                if (client_fd < 0) break;
                fcntl(client_fd, F_SETFD, FD_CLOEXEC);

                struct timeval tv = {XWEBD_REQUEST_TIMEOUT, 0};
                setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

                if (pending_n < XWEBD_MAX_PENDING_CLIENTS) {
                    pending_fds[pending_n] = client_fd;
                    pending_since[pending_n] = time(NULL);
                    pending_n++;
                } else {
                    close(client_fd);
                }
            }
        }

        /* 2) 只处理本次 poll 时已经有数据的旧待处理连接；空闲预连接继续等待 */
        int ready_fds[XWEBD_MAX_PENDING_CLIENTS];
        int ready_n = 0;
        for (int i = 0; i < old_pending_n; i++) {
            short re = pfds[i + 1].revents;
            if (re & (POLLIN | POLLHUP | POLLERR)) {
                ready_fds[ready_n++] = pending_fds[i];
            }
        }
        for (int r = 0; r < ready_n; r++) {
            int cfd = ready_fds[r];
            /* 从 pending 列表移除该 fd */
            for (int i = 0; i < pending_n; i++) {
                if (pending_fds[i] == cfd) {
                    pending_fds[i] = pending_fds[pending_n - 1];
                    pending_since[i] = pending_since[pending_n - 1];
                    pending_n--;
                    break;
                }
            }
            int ret = handle_request(cfd);
            if (ret != 1) close(cfd);
        }
    }
#undef XWEBD_MAX_PENDING_CLIENTS

    if (g_upload_pid > 0) {
        XLOG_I(TAG, "等待上传子进程结束 (pid=%d)...", g_upload_pid);
        int waited = 0;
        while (waited < 5) {
            if (waitpid(g_upload_pid, NULL, WNOHANG) > 0) break;
            usleep(1000000);
            waited++;
        }
        if (waited >= 5) kill(g_upload_pid, SIGTERM);
    }

    close(g_server_fd);
    xwplug_shutdown();
    xlog_close();
    XLOG_I(TAG, "xwebd工作进程退出 (g_running=%d)", g_running);
}

static void print_usage(const char *prog) {
    fprintf(stderr, "用法: %s [-p 端口] [-d]\n", prog);
    fprintf(stderr, "  -p 端口   监听端口 (默认 %d)\n", XWEBD_DEFAULT_PORT);
    fprintf(stderr, "  -d        以守护进程模式运行\n");
}

int main(int argc, char *argv[]) {
    int is_worker = 0;
    int new_argc = 1;
    char *new_argv[argc + 1];
    new_argv[0] = argv[0];
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--worker") == 0) { is_worker = 1; continue; }
        new_argv[new_argc++] = argv[i];
    }
    new_argv[new_argc] = NULL;

    int opt;
    while ((opt = getopt(new_argc, new_argv, "p:d")) != -1) {
        switch (opt) {
            case 'p': g_port = atoi(optarg); break;
            case 'd': g_daemon = 1; break;
            default: print_usage(argv[0]); return 1;
        }
    }

    if (is_worker) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = signal_handler;
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
        signal(SIGPIPE, SIG_IGN);
        worker_loop();
        return 0;
    }

    if (g_daemon) {
        pid_t pid = fork();
        if (pid < 0) return 1;
        if (pid > 0) _exit(0);
        setsid();
        close(0); close(1); close(2);
        open("/dev/null", O_RDONLY);
        open("/dev/null", O_WRONLY);
        open("/dev/null", O_WRONLY);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    pid_t worker_pid = fork();
    if (worker_pid < 0) {
        XLOG_E(TAG, "fork失败: %s", strerror(errno));
        return 1;
    }

    if (worker_pid == 0) {
        worker_loop();
        _exit(0);
    }

    xlog_init(NULL);
    XLOG_I(TAG, "xwebd看门狗已启动, 工作进程pid=%d", worker_pid);

    time_t last_health_check = time(NULL);
    int health_fail_count = 0;
    int restart_delay = 2;

    while (1) {
        int status;

        pid_t ret = waitpid(worker_pid, &status, WNOHANG);
        if (ret < 0) {
            if (errno == EINTR) { sleep(1); continue; }
            break;
        }

        if (ret > 0) {
            if (WIFEXITED(status)) {
                int exit_code = WEXITSTATUS(status);
                if (exit_code == 0) {
                    XLOG_I(TAG, "工作进程正常退出, 看门狗退出");
                    break;
                } else if (exit_code == 2) {
                    XLOG_E(TAG, "工作进程遇到不可恢复错误退出 (代码 %d), 不再重启", exit_code);
                    break;
                } else {
                    XLOG_W(TAG, "工作进程崩溃 (代码 %d)", exit_code);
                }
            } else if (WIFSIGNALED(status)) {
                XLOG_W(TAG, "工作进程被信号 %d 终止", WTERMSIG(status));
            } else {
                break;
            }

            time_t now = time(NULL);
            if (g_watchdog_crash_start == 0 || now - g_watchdog_crash_start > XWEBD_WATCHDOG_CRASH_WINDOW) {
                g_watchdog_crash_count = 1;
                g_watchdog_crash_start = now;
            } else {
                g_watchdog_crash_count++;
            }

            if (g_watchdog_crash_count >= XWEBD_WATCHDOG_CRASH_LIMIT) {
                XLOG_E(TAG, "工作进程崩溃 %d 次(在 %d 秒内), 放弃重启",
                       g_watchdog_crash_count, XWEBD_WATCHDOG_CRASH_WINDOW);
                break;
            }

            XLOG_I(TAG, "%d秒后重启工作进程...", restart_delay);
            sleep(restart_delay);
            if (restart_delay < 30) restart_delay *= 2;
            if (restart_delay > 30) restart_delay = 30;

            worker_pid = fork();
            if (worker_pid < 0) {
                XLOG_E(TAG, "fork失败, 看门狗退出");
                break;
            }
            if (worker_pid == 0) {
                char self_path[512];
                int n = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
                if (n > 0) {
                    self_path[n] = '\0';
                    char *child_argv[] = {self_path, "--worker", NULL};
                    execvp(self_path, child_argv);
                }
                worker_loop();
                _exit(1);
            }
            XLOG_I(TAG, "工作进程已重启, 新pid=%d", worker_pid);
            last_health_check = time(NULL);
            health_fail_count = 0;
            restart_delay = 2;
            continue;
        }

        time_t now = time(NULL);
        if (now - last_health_check >= XWEBD_HEALTH_CHECK_INTERVAL) {
            last_health_check = now;

            int need_restart = 0;

            if (worker_pid > 0 && kill(worker_pid, 0) != 0) {
                health_fail_count++;
                XLOG_W(TAG, "健康检查: 工作进程不存在 (%d/%d)", health_fail_count, XWEBD_HEALTH_FAIL_LIMIT);
            } else if (worker_pid > 0) {
                int sock = socket(AF_INET, SOCK_STREAM, 0);
                if (sock >= 0) {
                    struct timeval tv = {5, 0};
                    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                    struct sockaddr_in addr;
                    memset(&addr, 0, sizeof(addr));
                    addr.sin_family = AF_INET;
                    addr.sin_port = htons(g_port);
                    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                        const char *req = "GET /api/ping HTTP/1.0\r\n\r\n";
                        send(sock, req, strlen(req), 0);
                        char rbuf[256];
                        int n = recv(sock, rbuf, sizeof(rbuf) - 1, 0);
                        close(sock);
                        if (n <= 0 || !memmem(rbuf, n, "200", 3)) {
                            health_fail_count++;
                            XLOG_W(TAG, "健康检查: HTTP ping失败 (%d/%d)", health_fail_count, XWEBD_HEALTH_FAIL_LIMIT);
                        } else {
                            health_fail_count = 0;
                        }
                    } else {
                        close(sock);
                        health_fail_count++;
                        XLOG_W(TAG, "健康检查: 连接失败 (%d/%d)", health_fail_count, XWEBD_HEALTH_FAIL_LIMIT);
                    }
                }
            }

            if (health_fail_count >= XWEBD_HEALTH_FAIL_LIMIT) {
                XLOG_E(TAG, "工作进程连续%d次健康检查失败, 强制重启", health_fail_count);
                need_restart = 1;
            }

            if (!need_restart && worker_pid > 0) {
                char stat_path[64];
                snprintf(stat_path, sizeof(stat_path), "/proc/%d/status", worker_pid);
                FILE *sf = fopen(stat_path, "r");
                if (sf) {
                    char line[256];
                    while (fgets(line, sizeof(line), sf)) {
                        if (strncmp(line, "VmRSS:", 6) == 0) {
                            long rss = atol(line + 6);
                            if (rss > XWEBD_MAX_RSS_KB) {
                                XLOG_E(TAG, "工作进程内存超限: %ldKB > %dKB, 强制重启", rss, XWEBD_MAX_RSS_KB);
                                need_restart = 1;
                            }
                            break;
                        }
                    }
                    fclose(sf);
                }
            }

            if (need_restart) {
                kill(worker_pid, SIGKILL);
                sleep(1);
                waitpid(worker_pid, &status, 0);
                XLOG_I(TAG, "工作进程已被强制终止, %d秒后重启...", restart_delay);
                sleep(restart_delay);
                if (restart_delay < 30) restart_delay *= 2;
                if (restart_delay > 30) restart_delay = 30;

                worker_pid = fork();
                if (worker_pid < 0) {
                    XLOG_E(TAG, "fork失败, 看门狗退出");
                    break;
                }
                if (worker_pid == 0) {
                    worker_loop();
                    _exit(0);
                }
                XLOG_I(TAG, "工作进程已重启, 新pid=%d", worker_pid);
                health_fail_count = 0;
            }
        }

        sleep(1);
    }

    xlog_close();
    return 0;
}
