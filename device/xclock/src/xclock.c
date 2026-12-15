/*
 * xclock.c - 智伴 1S / GS705B 待机时钟守护进程
 *
 * 安全策略:
 *  - 只观察输入设备 / 连接状态, 仅写 /sys/class/backlight/owl_backlight 与 /dev/fb0
 *  - 显示时钟期间短暂 SIGSTOP launcher, 进入息屏前即 SIGCONT 恢复
 *  - 显示前保存当前可见帧缓冲, 退出/息屏时原样恢复
 *  - 时钟/息屏期间 EVIOCGRAB 独占触摸与电源键, 首次输入只用于退出, 不会误触底层界面
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <dirent.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <linux/input.h>

#include "assets.h"

/* ---------------- 常量 ---------------- */
#define CFG_PATH_DEFAULT   "/var/upgrade/clock/xclock.conf"
#define LOCK_PATH          "/tmp/xclock.lock"
#define SAIR_STATUS_PATH   "/tmp/sair_status.json"
#define FB_PATH            "/dev/fb0"
#define FB_PAN_PATH        "/sys/class/graphics/fb0/pan"
#define INPUT_DEVICES_PATH "/proc/bus/input/devices"

#define BL_BASE            "/sys/class/backlight/owl_backlight/"
#define BL_POWER           BL_BASE "bl_power"
#define BL_BRIGHTNESS      BL_BASE "brightness"
#define GOODIX_KEY_HOME    102

#define BATT_CAP_PATH      "/sys/class/power_supply/battery/capacity"
#define BATT_STATUS_PATH   "/sys/class/power_supply/battery/status"
#define USB_ONLINE_PATH    "/sys/class/power_supply/atc260x-usb/online"
#define WALL_ONLINE_PATH   "/sys/class/power_supply/atc260x-wall/online"
#define WLAN_CARRIER_PATH  "/sys/class/net/wlan0/carrier"
#define WLAN_STATE_PATH    "/sys/class/net/wlan0/operstate"

#define APPLIST_PATH       "/dev/shm/app_running_list"

#define LS_W 800
#define LS_H 480
#define FB_W 480
#define FB_H 800
#define FB_STRIDE 960
#define PAGE_BYTES (FB_W * FB_H * 2)          /* 768000 */
#define FB_MAP_BYTES (PAGE_BYTES * 2)         /* 1536000 */
#define PAGE_PIXELS (FB_W * FB_H)             /* 384000 */

/* 布局常量 (与 gen_assets.cs 预览保持一致) */
#define TIME_FONT 0
#define DATE_FONT 1
#define PCT_FONT 2
#define TIME_CX 352
#define TIME_CENTER_Y 230
#define TIME_DIGIT_GAP 10
#define TIME_COLON_GAP 26
#define DATE_CENTER_Y 356
#define DATE_GAP 1
#define STATUS_RX 710
#define WIFI_Y 130
#define BATT_Y 194
#define PCT_CENTER_Y 272

#define CLOCK_SEC_MAX 25          /* 保守上限: 避免 launcher 看门狗超时 */
#define WD_RESERVE_MS 12000       /* 进入前要求的安全余量 */
#define WD_EXIT_MS 8000           /* 显示中余量低于此值提前退出 */

/* RGB565 helpers */
#define RGB565(r,g,b) ((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))
#define COL_TEXT   RGB565(245,251,248)
#define COL_DATE   RGB565(222,238,232)
#define COL_ICON   RGB565(240,248,244)
#define COL_PCT    RGB565(235,246,240)
#define COL_FILL   RGB565(240,248,244)
#define COL_CHARGE RGB565(150,245,180)
#define COL_BOLT   RGB565(8,26,22)

/* ---------------- 状态 ---------------- */
typedef struct {
    int enabled;
    int idle_sec;
    int clock_sec;
    int utc_offset;
    int home_longpress_ms;
} clock_cfg_t;

typedef enum {
    ST_NORMAL = 0,
    ST_CLOCK,
    ST_SCREEN_OFF
} state_t;

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_sim_wake = 0;

static int g_in_fds[2] = { -1, -1 };
static int g_in_count = 0;
static int g_in_grabbed = 0;

static int g_fb_fd = -1;
static uint16_t *g_fb = NULL;
static uint16_t *g_page = NULL;
static uint8_t g_fb_backup[FB_MAP_BYTES];

static clock_cfg_t g_cfg;
static char g_cfg_path[256] = CFG_PATH_DEFAULT;

static state_t g_state = ST_NORMAL;
static uint64_t g_last_activity_ms = 0;
static uint64_t g_clock_start_ms = 0;
static uint64_t g_last_render_check_ms = 0;
static int g_launcher_pid = 0;
static int g_saved_brightness = 400;
static int g_render_pct = -1;
static int g_render_wifi = -1;
static int g_render_charging = -1;
static int g_render_minute = -1;
static int g_render_date = -1;

static uint64_t g_prev_sair_poll_ms = 0;
static int g_sair_idle = 0;

/* 长按 HOME 键唤出时钟: 按住达到阈值后, 在松开时触发,
 * 确保原厂 msg_server/launcher 能收到完整的按下+松开事件,
 * 避免因缺失 Key Up 被原厂当成一直按住而循环触发儿童锁提示音。 */
static int g_home_down = 0;
static uint64_t g_home_down_ms = 0;
static int g_home_long_release = 0;

/* ---------------- 小工具 ---------------- */
static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void msleep(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void log_msg(const char *fmt, ...)
{
    struct timespec ts;
    struct tm tmv;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tmv);
    printf("[%04d-%02d-%02d %02d:%02d:%02d] %s\n",
           tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
           tmv.tm_hour, tmv.tm_min, tmv.tm_sec, buf);
    fflush(stdout);
}

static int read_file_str(const char *path, char *buf, int size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = read(fd, buf, size - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = '\0';
    return n;
}

static int read_file_int(const char *path, int defval)
{
    char buf[64];
    if (read_file_str(path, buf, sizeof(buf)) <= 0) return defval;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf) return defval;
    return (int)v;
}

static int write_sysfs_int(const char *path, int val)
{
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%d", val);
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int n = write(fd, buf, len);
    close(fd);
    return (n == len) ? 0 : -1;
}

static void handle_signal(int sig)
{
    if (sig == SIGTERM || sig == SIGINT) g_stop = 1;
    else if (sig == SIGUSR1) g_sim_wake = 1;
}

/* ---------------- 配置 ---------------- */
static void trim(char *s)
{
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    int n = (int)strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
}

static void load_config(void)
{
    g_cfg.enabled = 1;
    g_cfg.idle_sec = 30;
    g_cfg.clock_sec = 20;
    g_cfg.utc_offset = 0; /* 设备系统时间本身是本地墙钟; 若系统时间为真 UTC 再配置偏移 */
    g_cfg.home_longpress_ms = 1500;
    FILE *fp = fopen(g_cfg_path, "r");
    if (!fp) {
        log_msg("config %s not found, using defaults (enabled=1 idle=30 clock=20 utc_offset=0 home_long=1500)", g_cfg_path);
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *p = strchr(line, '#');
        if (p) *p = '\0';
        p = strchr(line, '=');
        if (!p) continue;
        *p++ = '\0';
        char *k = line;
        trim(k);
        trim(p);
        if (!strcasecmp(k, "ENABLE")) g_cfg.enabled = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "IDLE_SEC")) g_cfg.idle_sec = atoi(p);
        else if (!strcasecmp(k, "CLOCK_SEC")) g_cfg.clock_sec = atoi(p);
        else if (!strcasecmp(k, "UTC_OFFSET")) g_cfg.utc_offset = atoi(p);
        else if (!strcasecmp(k, "HOME_LONGPRESS_MS")) g_cfg.home_longpress_ms = atoi(p);
    }
    fclose(fp);
    if (g_cfg.idle_sec < 3) g_cfg.idle_sec = 3;
    if (g_cfg.idle_sec > 7200) g_cfg.idle_sec = 7200;
    if (g_cfg.clock_sec < 2) g_cfg.clock_sec = 2;
    if (g_cfg.clock_sec > CLOCK_SEC_MAX) g_cfg.clock_sec = CLOCK_SEC_MAX;
    if (g_cfg.utc_offset < -12) g_cfg.utc_offset = -12;
    if (g_cfg.utc_offset > 14) g_cfg.utc_offset = 14;
    if (g_cfg.home_longpress_ms < 300) g_cfg.home_longpress_ms = 300;
    if (g_cfg.home_longpress_ms > 5000) g_cfg.home_longpress_ms = 5000;
    log_msg("config loaded: ENABLE=%d IDLE_SEC=%d CLOCK_SEC=%d UTC_OFFSET=%d HOME_LONGPRESS_MS=%d",
            g_cfg.enabled, g_cfg.idle_sec, g_cfg.clock_sec, g_cfg.utc_offset, g_cfg.home_longpress_ms);
}

/* ---------------- 系统状态读取 ---------------- */
static int read_battery_pct(int *charging)
{
    int pct = read_file_int(BATT_CAP_PATH, -1);
    int chg = 0;
    char st[32] = {0};
    if (read_file_str(BATT_STATUS_PATH, st, sizeof(st)) > 0) {
        if (strstr(st, "Charging")) chg = 1;
    }
    if (!chg) {
        if (read_file_int(USB_ONLINE_PATH, 0) > 0 || read_file_int(WALL_ONLINE_PATH, 0) > 0)
            chg = 1;
    }
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (charging) *charging = chg;
    return pct;
}

static int read_wifi_connected(void)
{
    char st[32] = {0};
    if (read_file_str(WLAN_STATE_PATH, st, sizeof(st)) <= 0) return 0;
    if (strncmp(st, "up", 2) != 0) return 0;
    int carrier = read_file_int(WLAN_CARRIER_PATH, 0);
    return carrier == 1;
}

/* 读取 sair 状态: 返回 1 表示解析成功; *idle 表示是否处于 Idle */
static int read_sair_state(int *idle)
{
    char buf[512];
    if (read_file_str(SAIR_STATUS_PATH, buf, sizeof(buf)) <= 0) return 0;
    char *p = strstr(buf, "\"state\":\"");
    if (!p) p = strstr(buf, "\"state\": \"");
    if (!p) return 0;
    p = strchr(p, ':');
    if (!p) return 0;
    p++;
    while (*p && (*p == ' ' || *p == '\t')) p++;
    if (*p != '"') return 0;
    p++;
    char *e = strchr(p, '"');
    if (!e) return 0;
    size_t len = (size_t)(e - p);
    if (len == 4 && strncasecmp(p, "Idle", 4) == 0) *idle = 1;
    else *idle = 0;
    return 1;
}

static int find_pid_by_comm(const char *comm)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *de;
    int pid = 0;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char path[64], buf[64];
        snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
        if (read_file_str(path, buf, sizeof(buf)) <= 0) continue;
        if (strcmp(buf, comm) == 0) {
            pid = atoi(de->d_name);
            break;
        }
    }
    closedir(d);
    return pid;
}

/* 读取 app_running_list 里 launcher 的软件看门狗剩余毫秒; -1=未知/跳过 */
static int64_t launcher_watchdog_remaining_ms(int pid, const char *name)
{
    int fd = open(APPLIST_PATH, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char buf[5136];
    int n = (int)read(fd, buf, sizeof(buf));
    close(fd);
    if (n < 0x28 + 0x188) return -1;
    for (int base = 0x28; base + 0x188 <= n; base += 0x188) {
        int epid;
        memcpy(&epid, buf + base, 4);
        char ename[33];
        memcpy(ename, buf + base + 4, 32);
        ename[32] = '\0';
        if (epid == 0 && ename[0] == '\0') continue;
        if (epid != pid && strcmp(ename, name) != 0) continue;
        uint64_t wd;
        memcpy(&wd, buf + base + 0x70, 8);
        if (wd == 0) return -1;
        uint64_t now = mono_ms();
        if (wd < 100000ull || wd > 4000000000ull) return -1;
        return (wd > now) ? (int64_t)(wd - now) : -(int64_t)(now - wd);
    }
    return -1;
}

/* ---------------- 输入设备 ---------------- */
static int probe_event_path(const char *devname, char *out, int outlen)
{
    FILE *fp = fopen(INPUT_DEVICES_PATH, "r");
    if (!fp) return -1;
    char line[512];
    int hit = 0;
    while (fgets(line, sizeof(line), fp)) {
        char *p = strstr(line, "N: Name=\"");
        if (p) {
            char *e = strchr(p + 10, '"');
            if (e) {
                int n = (int)(e - (p + 10));
                char name[160];
                if (n > (int)sizeof(name) - 1) n = (int)sizeof(name) - 1;
                memcpy(name, p + 10, n);
                name[n] = '\0';
                hit = (strcmp(name, devname) == 0);
            }
            continue;
        }
        if (hit) {
            p = strstr(line, "H: Handlers=");
            if (p) {
                char *save = NULL;
                for (char *tok = strtok_r(p + 12, " \t\r\n", &save); tok; tok = strtok_r(NULL, " \t\r\n", &save)) {
                    if (strncmp(tok, "event", 5) == 0) {
                        snprintf(out, outlen, "/dev/input/%s", tok);
                        fclose(fp);
                        return 0;
                    }
                }
            }
        }
        if (line[0] == '\n') hit = 0;
    }
    fclose(fp);
    return -1;
}

static void open_input_devices(void)
{
    char path[64];
    if (probe_event_path("goodix-ts", path, sizeof(path)) != 0)
        strcpy(path, "/dev/input/event2");
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) g_in_fds[g_in_count++] = fd;
    if (probe_event_path("atc260x_onoff", path, sizeof(path)) != 0)
        strcpy(path, "/dev/input/event0");
    fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd >= 0 && g_in_count < 2) g_in_fds[g_in_count++] = fd;
}

static void grab_inputs(int on)
{
    if (g_in_count <= 0) return;
    for (int i = 0; i < g_in_count; i++) {
        int r = ioctl(g_in_fds[i], EVIOCGRAB, on ? 1 : 0);
        if (on && r != 0) log_msg("EVIOCGRAB fd=%d failed: %s", g_in_fds[i], strerror(errno));
    }
    g_in_grabbed = on ? 1 : 0;
}

static int drain_inputs(int *wake)
{
    int got = 0;
    struct input_event ev;
    for (int i = 0; i < g_in_count; i++) {
        for (;;) {
            ssize_t n = read(g_in_fds[i], &ev, sizeof(ev));
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n != (ssize_t)sizeof(ev)) break;
            if (ev.type == EV_ABS) {
                got = 1;
            } else if (ev.type == EV_KEY) {
                if (ev.value == 1) {
                    got = 1;
                    if (ev.code == GOODIX_KEY_HOME) {
                        g_home_down = 1;
                        g_home_down_ms = mono_ms();
                        g_home_long_release = 0;
                    }
                } else if (ev.value == 0 && ev.code == GOODIX_KEY_HOME) {
                    if (g_home_down && g_cfg.enabled) {
                        uint64_t held = mono_ms() - g_home_down_ms;
                        if (held >= (uint64_t)g_cfg.home_longpress_ms)
                            g_home_long_release = 1;
                    }
                    g_home_down = 0;
                }
            }
        }
    }
    if (got && wake) *wake = 1;
    return got;
}

/* ---------------- 帧缓冲 & 绘制 ---------------- */
static int fb_open(void)
{
    if (g_fb_fd < 0) {
        g_fb_fd = open(FB_PATH, O_RDWR);
        if (g_fb_fd < 0) {
            log_msg("open %s failed: %s", FB_PATH, strerror(errno));
            return -1;
        }
    }
    if (!g_fb) {
        void *m = mmap(NULL, FB_MAP_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
        if (m == MAP_FAILED) {
            log_msg("mmap fb failed: %s", strerror(errno));
            g_fb = NULL;
            close(g_fb_fd); g_fb_fd = -1;
            return -1;
        }
        g_fb = (uint16_t *)m;
    }
    return 0;
}

static void fb_select_page(int idx)
{
    g_page = (uint16_t *)((uint8_t *)g_fb + (size_t)(idx & 1) * PAGE_BYTES);
}

/* 在 800x480 横屏坐标绘制 alpha 蒙版到可见页 (旋转 90° 原生布局) */
static inline void blend_mask(const uint8_t *mask, int aw, int ah,
                              int dx, int dy, uint16_t color, int scale)
{
    if (!g_page || !mask || aw <= 0 || ah <= 0) return;
    int cr = ((color >> 11) & 0x1F) * 255 / 31;
    int cg = ((color >> 5) & 0x3F) * 255 / 63;
    int cb = (color & 0x1F) * 255 / 31;
    for (int y = 0; y < ah; y++) {
        int py = dy + y;
        if (py < 0 || py >= LS_H) continue;
        const uint8_t *mrow = mask + (size_t)y * aw;
        int col = FB_W - 1 - py;
        for (int x = 0; x < aw; x++) {
            int px = dx + x;
            if (px < 0 || px >= LS_W) continue;
            int a = mrow[x];
            if (!a) continue;
            if (scale != 255) a = a * scale / 255;
            if (!a) continue;
            uint16_t *dst = &g_page[px * FB_W + col];
            uint16_t d = *dst;
            int dr = ((d >> 11) & 0x1F) * 255 / 31;
            int dg = ((d >> 5) & 0x3F) * 255 / 63;
            int db = (d & 0x1F) * 255 / 31;
            int ia = 255 - a;
            int r = (dr * ia + cr * a) / 255;
            int g = (dg * ia + cg * a) / 255;
            int b = (db * ia + cb * a) / 255;
            *dst = RGB565(r, g, b);
        }
    }
}

static const glyph_t *find_glyph(int font, int cp)
{
    for (int i = 0; i < G_GLYPH_COUNT; i++)
        if (g_glyphs[i].font == font && g_glyphs[i].cp == cp) return &g_glyphs[i];
    return NULL;
}

static void draw_glyph_char(const glyph_t *g, int x, int y, uint16_t color, int scale)
{
    if (!g || g->w <= 0 || g->h <= 0) return;
    const uint8_t *mask = g_assets + ASSET_GLYPH_OFF + g->off;
    blend_mask(mask, g->w, g->h, x, y, color, scale);
}

static int batt_fill_minx(void)
{
    static int cached = -999;
    if (cached != -999) return cached;
    const uint8_t *m = g_assets + ASSET_BATT_FILL_OFF;
    int fmin = BATT_W;
    for (int y = 0; y < BATT_H && fmin == BATT_W; y++)
        for (int x = 0; x < BATT_W; x++)
            if (m[y * BATT_W + x] > 0) { fmin = x; break; }
    cached = fmin;
    return cached;
}

static int batt_fill_maxx(void)
{
    static int cached = -999;
    if (cached != -999) return cached;
    const uint8_t *m = g_assets + ASSET_BATT_FILL_OFF;
    int fmax = -1;
    for (int y = 0; y < BATT_H; y++)
        for (int x = BATT_W - 1; x >= 0; x--)
            if (m[y * BATT_W + x] > 0) { if (x > fmax) fmax = x; break; }
    cached = fmax;
    return cached;
}

static void render_clock_page(void)
{
    if (!g_page) return;
    /* 背景: 预旋转为原生布局, 直接整页拷贝 */
    memcpy(g_page, g_assets + ASSET_BG_OFF, PAGE_BYTES);

    /* 当前时间 (按配置时区偏移换算) */
    time_t now = time(NULL);
    time_t local = (time_t)((long long)now + (long long)g_cfg.utc_offset * 3600);
    struct tm tmv;
    gmtime_r(&local, &tmv);
    int hour = tmv.tm_hour, minute = tmv.tm_min;
    int month = tmv.tm_mon + 1, mday = tmv.tm_mday, wday = tmv.tm_wday;
    static const char *wd_cn[] = { "日", "一", "二", "三", "四", "五", "六" };

    /* --- 时间 HH:MM --- */
    int digitW = 0;
    for (int c = '0'; c <= '9'; c++) {
        const glyph_t *g = find_glyph(TIME_FONT, c);
        if (g && g->w > digitW) digitW = g->w;
    }
    const glyph_t *colon = find_glyph(TIME_FONT, ':');
    int colonW = colon ? colon->w : 41;
    int cell = digitW + TIME_DIGIT_GAP;
    int colonCell = colonW + TIME_COLON_GAP * 2;
    int totalW = 4 * cell + colonCell - TIME_DIGIT_GAP;
    int xStart = TIME_CX - totalW / 2;

    int tyMin = 9999, tyMax = -9999;
    for (int c = '0'; c <= '9'; c++) {
        const glyph_t *g = find_glyph(TIME_FONT, c);
        if (g && g->h > 0) {
            if (g->yoff < tyMin) tyMin = g->yoff;
            if (g->yoff + g->h > tyMax) tyMax = g->yoff + g->h;
        }
    }
    int lineTop = TIME_CENTER_Y - (tyMin + tyMax) / 2;

    int penX = xStart;
    char hm[8];
    snprintf(hm, sizeof(hm), "%02d:%02d", hour, minute);
    for (int i = 0; hm[i]; i++) {
        const glyph_t *g = find_glyph(TIME_FONT, (unsigned char)hm[i]);
        if (!g) continue;
        if (hm[i] == ':') {
            draw_glyph_char(g, penX + (colonCell - g->w) / 2, lineTop + g->yoff, COL_TEXT, 255);
            penX += colonCell;
        } else {
            draw_glyph_char(g, penX + (cell - g->w) / 2, lineTop + g->yoff, COL_TEXT, 255);
            penX += cell;
        }
    }

    /* --- 日期/星期: M月D日 星期X --- */
    char dateStr[64];
    snprintf(dateStr, sizeof(dateStr), "%d月%d日 星期%s", month, mday, wd_cn[wday % 7]);
    int dateW = 0, count = 0;
    for (int i = 0; dateStr[i]; ) {
        int cp = (unsigned char)dateStr[i];
        int step = 1;
        if (cp >= 0x80) {
            /* UTF-8 3-byte for CJK */
            if ((unsigned char)dateStr[i] >= 0xE0 && (unsigned char)dateStr[i + 1]) {
                cp = ((unsigned char)dateStr[i] & 0x0F) << 12 |
                     ((unsigned char)dateStr[i + 1] & 0x3F) << 6 |
                     ((unsigned char)dateStr[i + 2] & 0x3F);
                step = 3;
            }
        }
        const glyph_t *g = find_glyph(DATE_FONT, cp);
        if (g) { dateW += g->adv + DATE_GAP; count++; }
        i += step;
    }
    if (count > 0) dateW -= DATE_GAP;
    int dx = TIME_CX - dateW / 2;
    int dyMin = 9999, dyMax = -9999;
    for (int i = 0; dateStr[i]; ) {
        int cp = (unsigned char)dateStr[i];
        int step = 1;
        if (cp >= 0x80) {
            if ((unsigned char)dateStr[i] >= 0xE0 && (unsigned char)dateStr[i + 1]) {
                cp = ((unsigned char)dateStr[i] & 0x0F) << 12 |
                     ((unsigned char)dateStr[i + 1] & 0x3F) << 6 |
                     ((unsigned char)dateStr[i + 2] & 0x3F);
                step = 3;
            }
        }
        const glyph_t *g = find_glyph(DATE_FONT, cp);
        if (g && g->h > 0) {
            if (g->yoff < dyMin) dyMin = g->yoff;
            if (g->yoff + g->h > dyMax) dyMax = g->yoff + g->h;
        }
        i += step;
    }
    int dateTop = DATE_CENTER_Y - (dyMin + dyMax) / 2;
    for (int i = 0; dateStr[i]; ) {
        int cp = (unsigned char)dateStr[i];
        int step = 1;
        if (cp >= 0x80) {
            if ((unsigned char)dateStr[i] >= 0xE0 && (unsigned char)dateStr[i + 1]) {
                cp = ((unsigned char)dateStr[i] & 0x0F) << 12 |
                     ((unsigned char)dateStr[i + 1] & 0x3F) << 6 |
                     ((unsigned char)dateStr[i + 2] & 0x3F);
                step = 3;
            }
        }
        const glyph_t *g = find_glyph(DATE_FONT, cp);
        if (g) {
            draw_glyph_char(g, dx + g->xoff, dateTop + g->yoff, COL_DATE, 242);
            dx += g->adv + DATE_GAP;
        }
        i += step;
    }

    /* --- 右侧状态: WiFi / 电池 / 百分比 --- */
    int charging = 0;
    int pct = read_battery_pct(&charging);
    int wifi = read_wifi_connected();

    if (wifi)
        blend_mask(g_assets + ASSET_WIFI_ON_OFF, WIFI_ON_W, WIFI_ON_H,
                   STATUS_RX - WIFI_ON_W / 2, WIFI_Y, COL_ICON, 242);
    else
        blend_mask(g_assets + ASSET_WIFI_OFF_OFF, WIFI_OFF_W, WIFI_OFF_H,
                   STATUS_RX - WIFI_OFF_W / 2, WIFI_Y, COL_ICON, 216);

    int battX = STATUS_RX - (BATT_W - 10) / 2;
    blend_mask(g_assets + ASSET_BATT_OUT_OFF, BATT_W, BATT_H, battX, BATT_Y, COL_ICON, 242);

    /* 电量填充: 仅绘制到百分比列 */
    int fminx = batt_fill_minx();
    int fmaxx = batt_fill_maxx();
    if (fmaxx >= fminx) {
        int fillW = fmaxx - fminx + 1;
        int clipW = (fillW * pct + 50) / 100;
        int maxCol = fminx + clipW;
        const uint8_t *fm = g_assets + ASSET_BATT_FILL_OFF;
        /* 逐列裁切蒙版到临时缓冲 (BATT_W*BATT_H 很小) */
        uint8_t clipped[BATT_W * BATT_H];
        memset(clipped, 0, sizeof(clipped));
        for (int y = 0; y < BATT_H; y++)
            for (int x = fminx; x < maxCol && x < BATT_W; x++)
                clipped[y * BATT_W + x] = fm[y * BATT_W + x];
        blend_mask(clipped, BATT_W, BATT_H, battX, BATT_Y,
                   charging ? COL_CHARGE : COL_FILL, 242);
    }
    if (charging) {
        int bx = battX + (BATT_W - 8 - BOLT_W) / 2;
        int by = BATT_Y + (BATT_H - BOLT_H) / 2;
        blend_mask(g_assets + ASSET_BOLT_OFF, BOLT_W, BOLT_H, bx, by, COL_BOLT, 230);
    }

    char pctStr[16];
    snprintf(pctStr, sizeof(pctStr), "%d%%", pct);
    int pw = 0, pcnt = 0;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(PCT_FONT, (unsigned char)pctStr[i]);
        if (g) { pw += g->adv + 1; pcnt++; }
    }
    if (pcnt > 0) pw -= 1;
    int pyMin = 9999, pyMax = -9999;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(PCT_FONT, (unsigned char)pctStr[i]);
        if (g && g->h > 0) {
            if (g->yoff < pyMin) pyMin = g->yoff;
            if (g->yoff + g->h > pyMax) pyMax = g->yoff + g->h;
        }
    }
    int pctTop = PCT_CENTER_Y - (pyMin + pyMax) / 2;
    int px = STATUS_RX - pw / 2;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(PCT_FONT, (unsigned char)pctStr[i]);
        if (g) {
            draw_glyph_char(g, px + g->xoff, pctTop + g->yoff, COL_PCT, 242);
            px += g->adv + 1;
        }
    }

    g_render_minute = hour * 60 + minute;
    g_render_date = (month * 100 + mday) * 10 + wday;
    g_render_pct = pct;
    g_render_wifi = wifi;
    g_render_charging = charging;
}

/* 双缓冲两页都画: 不依赖 fb pan/当前可见页判定, 退出时两页一起恢复 */
static void render_clock_into_fb(void)
{
    if (!g_fb) return;
    for (int i = 0; i < 2; i++) {
        fb_select_page(i);
        render_clock_page();
    }
}

/* ---------------- 状态切换 ---------------- */
static void set_backlight_on(void)
{
    write_sysfs_int(BL_POWER, 0);
    if (g_saved_brightness > 0)
        write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
}

static void set_backlight_off(void)
{
    write_sysfs_int(BL_POWER, 1);
}

static int wait_launcher_stopped(int pid, int timeout_ms)
{
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    for (int i = 0; i < timeout_ms / 10; i++) {
        if (read_file_str(path, buf, sizeof(buf)) > 0) {
            char *rp = strrchr(buf, ')');
            if (rp && rp[1] == ' ' && rp[2] == 'T') return 0;
        }
        msleep(10);
    }
    return -1;
}

static int enter_clock(const char *reason)
{
    if (fb_open() != 0) return -1;

    /* 保存两页帧缓冲, 退出/息屏时整体恢复 */
    memcpy(g_fb_backup, g_fb, FB_MAP_BYTES);

    int pid = find_pid_by_comm("launcher");
    if (pid <= 0) {
        log_msg("launcher process not found, cancel clock");
        return -1;
    }

    /* 暂停 launcher 前确认看门狗余量充足 */
    int64_t wd = launcher_watchdog_remaining_ms(pid, "launcher");
    int64_t need = (int64_t)(g_cfg.clock_sec + WD_RESERVE_MS / 1000) * 1000;
    if (wd >= 0 && wd < need) {
        log_msg("launcher watchdog margin low (%lld ms < %lld ms), wait", (long long)wd, (long long)need);
        return -2; /* 稍后重试, 不计活动 */
    }

    /* 独占输入, 防止唤醒触摸传到 launcher/sair */
    grab_inputs(1);
    int dummy = 0;
    drain_inputs(&dummy);
    if (dummy) {
        /* 抓取瞬间刚好有输入: 取消本次进入, 重新计时 */
        drain_inputs(&dummy);
        grab_inputs(0);
        return -1;
    }

    /* 暂停 launcher, 避免其定时刷新覆盖时钟 */
    if (kill(pid, SIGSTOP) != 0) {
        log_msg("SIGSTOP launcher(%d) failed: %s", pid, strerror(errno));
        grab_inputs(0);
        return -1;
    }
    if (wait_launcher_stopped(pid, 200) != 0) {
        log_msg("warning: launcher(%d) stop wait timeout", pid);
    }

    g_launcher_pid = pid;
    g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
    if (g_saved_brightness <= 0) g_saved_brightness = 400;

    /* 确保背光亮起（即使之前被其它进程关闭也接管点亮） */
    write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
    write_sysfs_int(BL_POWER, 0);

    render_clock_into_fb();
    g_state = ST_CLOCK;
    g_clock_start_ms = mono_ms();
    g_last_render_check_ms = g_clock_start_ms;
    log_msg("enter CLOCK (%s): launcher pid=%d wd_remain=%lldms bright=%d",
            reason ? reason : "?", pid, (long long)wd, g_saved_brightness);
    return 0;
}

/* 恢复帧缓冲并恢复 launcher; keep_backlight_off=1 用于进入息屏 */
static void leave_clock(int keep_grabbed, int keep_backlight_off, const char *reason)
{
    if (g_fb) {
        memcpy(g_fb, g_fb_backup, FB_MAP_BYTES);
    }
    g_home_down = 0;
    g_home_long_release = 0;
    if (g_launcher_pid > 0) {
        kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
    }
    if (keep_backlight_off) {
        set_backlight_off();
    } else {
        set_backlight_on();
    }
    if (!keep_grabbed) {
        grab_inputs(0);
        int dummy;
        drain_inputs(&dummy);
    }
    g_state = keep_backlight_off ? ST_SCREEN_OFF : ST_NORMAL;
    g_last_activity_ms = mono_ms();
    log_msg("leave CLOCK (%s) -> %s", reason, keep_backlight_off ? "SCREEN_OFF" : "NORMAL");
}

static void wake_from_screen_off(const char *reason)
{
    set_backlight_on();
    grab_inputs(0);
    int dummy;
    drain_inputs(&dummy);
    g_state = ST_NORMAL;
    g_last_activity_ms = mono_ms();
    log_msg("wake from SCREEN_OFF (%s) -> NORMAL", reason);
}

static void cleanup_on_exit(void)
{
    if (g_state == ST_CLOCK) {
        if (g_fb)
            memcpy(g_fb, g_fb_backup, FB_MAP_BYTES);
        if (g_launcher_pid > 0) kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
        set_backlight_on();
        grab_inputs(0);
    } else if (g_state == ST_SCREEN_OFF) {
        set_backlight_on();
        grab_inputs(0);
    }
    if (g_fb) { munmap(g_fb, FB_MAP_BYTES); g_fb = NULL; }
    if (g_fb_fd >= 0) { close(g_fb_fd); g_fb_fd = -1; }
}

/* ---------------- 主循环 ---------------- */
static int parse_args(int argc, char **argv, int *daemonize)
{
    *daemonize = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d")) *daemonize = 1;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) {
            strncpy(g_cfg_path, argv[++i], sizeof(g_cfg_path) - 1);
            g_cfg_path[sizeof(g_cfg_path) - 1] = '\0';
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("Usage: xclock [-d] [-c config_path]\n");
            return 1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    int daemonize = 0;
    int pr = parse_args(argc, argv, &daemonize);
    if (pr == 1) return 0;

    if (daemonize) {
        pid_t pid = fork();
        if (pid < 0) return 1;
        if (pid > 0) _exit(0);
        setsid();
    }

    /* 清理从启动环境继承的多余 fd (避免持有无关设备/共享描述符) */
    {
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 16 || maxfd > 4096) maxfd = 4096;
        for (int fd = 3; fd < (int)maxfd; fd++) close(fd);
    }

    int lockfd = open(LOCK_PATH, O_CREAT | O_RDWR, 0666);
    if (lockfd >= 0) {
        if (flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
            log_msg("another xclock instance is running, exit");
            return 0;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    setvbuf(stdout, NULL, _IOLBF, 0);
    log_msg("xclock starting (pid=%d)", (int)getpid());
    load_config();

    open_input_devices();
    if (g_in_count == 0) log_msg("warning: no input devices opened");

    g_last_activity_ms = mono_ms();
    g_state = ST_NORMAL;
    g_sair_idle = 0;

    /* 若启动时已有旧锁存(不应该), 做一次清理提示 */
    while (!g_stop) {
        uint64_t now = mono_ms();
        int input_event = 0;
        drain_inputs(&input_event);

        /* 每 200ms 读一次 sair 状态 */
        if (now - g_prev_sair_poll_ms >= 200) {
            g_prev_sair_poll_ms = now;
            int idle = 0;
            if (read_sair_state(&idle)) {
                g_sair_idle = idle;
            } else {
                g_sair_idle = 0; /* 状态未知时视为活跃, 不进入时钟 */
            }
        }
        int sair_active = !g_sair_idle;

        if (g_state == ST_NORMAL) {
            if (input_event || sair_active) g_last_activity_ms = now;
            if (g_sim_wake) g_sim_wake = 0;

            if (g_cfg.enabled && g_sair_idle && !sair_active) {
                /* 长按 HOME 达到阈值并在松手后唤出时钟（息屏状态按住松手同样有效） */
                if (g_home_long_release) {
                    g_home_long_release = 0;
                    int r = enter_clock("home-longpress");
                    if (r == 0) {
                        g_home_down = 0;
                        continue;
                    }
                    if (r == -2) {
                        log_msg("launcher watchdog margin low, home-longpress canceled");
                    } else {
                        log_msg("enter clock failed (%d), reset idle timer", r);
                    }
                    g_last_activity_ms = now;
                }
                /* 无操作达到 IDLE_SEC 自动进入; 背光即使被其它进程关闭也接管点亮 */
                if (now - g_last_activity_ms >= (uint64_t)g_cfg.idle_sec * 1000ull) {
                    int r = enter_clock("idle");
                    if (r == 0) {
                        continue;
                    }
                    if (r == -2) {
                        msleep(200);
                        continue;
                    }
                    log_msg("enter clock failed (%d), reset idle timer", r);
                    g_last_activity_ms = now;
                }
            } else {
                /* sair 活跃或时钟功能关闭时, 丢弃长按标记 */
                g_home_long_release = 0;
            }
            int timeout = 200;
            struct pollfd pfd[2];
            for (int i = 0; i < g_in_count; i++) {
                pfd[i].fd = g_in_fds[i];
                pfd[i].events = POLLIN;
                pfd[i].revents = 0;
            }
            poll(pfd, g_in_count, timeout);
        } else if (g_state == ST_CLOCK) {
            if (input_event || sair_active || g_sim_wake) {
                const char *why = input_event ? "input" : (sair_active ? "voice" : "signal");
                g_sim_wake = 0;
                leave_clock(0, 0, why);
                load_config();
                continue;
            }
            if (now - g_last_render_check_ms >= 500) {
                g_last_render_check_ms = now;
                time_t t = time(NULL);
                time_t local = (time_t)((long long)t + (long long)g_cfg.utc_offset * 3600);
                struct tm tmv;
                gmtime_r(&local, &tmv);
                int minute = tmv.tm_hour * 60 + tmv.tm_min;
                int dateKey = ((tmv.tm_mon + 1) * 100 + tmv.tm_mday) * 10 + tmv.tm_wday;
                int charging = 0;
                int pct = read_battery_pct(&charging);
                int wifi = read_wifi_connected();
                if (minute != g_render_minute || dateKey != g_render_date ||
                    pct != g_render_pct || wifi != g_render_wifi || charging != g_render_charging) {
                    render_clock_into_fb();
                }
                /* 看门狗兜底: 余量不足时提前进入息屏, 恢复 launcher */
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS) {
                    log_msg("launcher watchdog margin low (%lld ms), enter screen off early", (long long)wd);
                    leave_clock(1, 1, "watchdog-guard");
                    continue;
                }
            }
            if (now - g_clock_start_ms >= (uint64_t)g_cfg.clock_sec * 1000ull) {
                leave_clock(1, 1, "timeout");
                continue;
            }
            int timeout = 100;
            struct pollfd pfd[2];
            for (int i = 0; i < g_in_count; i++) {
                pfd[i].fd = g_in_fds[i];
                pfd[i].events = POLLIN;
                pfd[i].revents = 0;
            }
            poll(pfd, g_in_count, timeout);
        } else { /* ST_SCREEN_OFF */
            if (input_event || sair_active || g_sim_wake) {
                const char *why = input_event ? "input" : (sair_active ? "voice" : "signal");
                g_sim_wake = 0;
                wake_from_screen_off(why);
                load_config();
                continue;
            }
            int timeout = 200;
            struct pollfd pfd[2];
            for (int i = 0; i < g_in_count; i++) {
                pfd[i].fd = g_in_fds[i];
                pfd[i].events = POLLIN;
                pfd[i].revents = 0;
            }
            poll(pfd, g_in_count, timeout);
        }
    }

    log_msg("xclock stopping");
    cleanup_on_exit();
    if (lockfd >= 0) { flock(lockfd, LOCK_UN); close(lockfd); }
    return 0;
}
