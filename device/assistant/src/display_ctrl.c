/**
 * @file display_ctrl.c
 * @brief 会话域背光/息屏管理器实现（见 display_ctrl.h）
 */
#include "display_ctrl.h"
#include "plog.h"

#include "applib_api.h"          /* get_config_int */

#include <sys/prctl.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <stdint.h>

/* xclock 在 CLOCK/HOME 等自定义界面会用 SIGSTOP 暂停 launcher；此时亮屏态唤醒
 * 不应再向 msg_server 发送 0x2c30/0x2c2e 屏保退出指令，否则 launcher 恢复后会
 * 先退出屏保画出原版桌面过渡帧，再处理 0x235 进入对话眼睛。 */
static int launcher_is_xclock_stopped(void)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)) != NULL && !found) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[96], comm[32] = {0}, statbuf[256] = {0};
        snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(comm, sizeof(comm), f)) { fclose(f); continue; }
        fclose(f);
        comm[strcspn(comm, "\r\n")] = '\0';
        if (strcmp(comm, "launcher") != 0) continue;
        snprintf(path, sizeof(path), "/proc/%s/stat", e->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        size_t n = fread(statbuf, 1, sizeof(statbuf) - 1, f);
        fclose(f);
        statbuf[n] = '\0';
        char *rp = strrchr(statbuf, ')');
        if (rp && rp[1] == ' ' && (rp[2] == 'T' || rp[2] == 't'))
            found = 1;
    }
    closedir(d);
    return found;
}

/* xclock 在语音唤醒缓存过渡期间会创建该标记并主动关闭面板，
 * 防止 launcher 恢复时翻出的原版桌面过渡帧被提前亮屏暴露。 */
#define XCLOCK_VOICE_HOLD_PATH "/tmp/xclock_voice_eye_hold"
static int xclock_voice_hold_active(void)
{
    struct stat st;
    if (stat(XCLOCK_VOICE_HOLD_PATH, &st) != 0)
        return 0;
    if (time(NULL) - st.st_mtime > 5) {
        unlink(XCLOCK_VOICE_HOLD_PATH);
        return 0;
    }
    return 1;
}

#define BL_BASE       "/sys/class/backlight/owl_backlight/"
#define BL_POWER      BL_BASE "bl_power"
#define BL_BRIGHTNESS BL_BASE "brightness"
#define KEY_BL_PATH   "/sys/class/input/input2/bl_onoff"
#define LIGHTS_CONF_PATH "/var/upgrade/xwplug_lights.conf"

#define POLL_INTERVAL_MS 500

#define FB_DEV_PATH   "/dev/fb0"
#define FB_PAN_PATH   "/sys/class/graphics/fb0/pan"
#define FB_W          480
#define FB_H          800
#define FB_PAGE_BYTES (FB_W * FB_H * 2)

/* 平台库：退出/重置/禁止原厂系统屏保（launcher 屏保态会停止刷新画面/字幕）
 * 不同批次原厂固件的 libsystime_api.so 可能缺少 systime_forbid_screensaver 等符号，
 * 这里改为运行时动态解析，缺失时直接跳过，避免整个 sair 因未解析符号崩溃。 */
#include <dlfcn.h>
typedef int (*systime_exit_fn_t)(void);
typedef int (*systime_forbid_fn_t)(int);
typedef int (*systime_reset_fn_t)(void);
static systime_exit_fn_t g_systime_exit_fn = NULL;
static systime_forbid_fn_t g_systime_forbid_fn = NULL;
static systime_reset_fn_t g_systime_reset_fn = NULL;
static int g_systime_resolve_done = 0;

/* 尽早以全局方式加载平台系统时间/屏保库：部分旧固件不会全局加载 libsystime_api.so，
 * 而 libsair_asr.so 等库在 asr_engine_init 阶段也会用到其中的符号。 */
__attribute__((constructor))
static void systime_preload(void)
{
    void *h = dlopen("libsystime_api.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) h = dlopen("/usr/lib/libsystime_api.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) h = dlopen("libsystime_api.so", RTLD_LAZY | RTLD_GLOBAL);
    if (!h) h = dlopen("/usr/lib/libsystime_api.so", RTLD_LAZY | RTLD_GLOBAL);
    (void)h;
}

static void systime_resolve(void)
{
    if (g_systime_resolve_done)
        return;
    g_systime_resolve_done = 1;
    g_systime_exit_fn = (systime_exit_fn_t)dlsym(RTLD_DEFAULT, "systime_exit_screensaver");
    g_systime_forbid_fn = (systime_forbid_fn_t)dlsym(RTLD_DEFAULT, "systime_forbid_screensaver");
    g_systime_reset_fn = (systime_reset_fn_t)dlsym(RTLD_DEFAULT, "systime_reset_screensaver_timer");
    if (!g_systime_exit_fn || !g_systime_forbid_fn || !g_systime_reset_fn) {
        void *h = dlopen("libsystime_api.so", RTLD_NOW | RTLD_GLOBAL);
        if (!h) h = dlopen("/usr/lib/libsystime_api.so", RTLD_NOW | RTLD_GLOBAL);
        if (!h) h = dlopen("libsystime.so", RTLD_NOW | RTLD_GLOBAL);
        if (h) {
            if (!g_systime_exit_fn) g_systime_exit_fn = (systime_exit_fn_t)dlsym(h, "systime_exit_screensaver");
            if (!g_systime_forbid_fn) g_systime_forbid_fn = (systime_forbid_fn_t)dlsym(h, "systime_forbid_screensaver");
            if (!g_systime_reset_fn) g_systime_reset_fn = (systime_reset_fn_t)dlsym(h, "systime_reset_screensaver_timer");
        }
    }
    if (!g_systime_forbid_fn) {
        PLOG_W("DISP", "系统库缺少 systime_forbid_screensaver，跳过屏保控制");
    }
}
static int sys_screensaver_exit(void)
{
    systime_resolve();
    return g_systime_exit_fn ? g_systime_exit_fn() : 0;
}
static int sys_screensaver_forbid(int forbid)
{
    systime_resolve();
    return g_systime_forbid_fn ? g_systime_forbid_fn(forbid) : 0;
}
static void sys_screensaver_reset(void)
{
    systime_resolve();
    if (g_systime_reset_fn)
        g_systime_reset_fn();
}

/* 512 ?????????????/?????? 3000+ ??????? Cortex-A5 ?
 * ?????? CPU??? launcher ??????? */
#define WAKE_SAMPLE_N 512
#define WAKE_SAMPLE_STEP ((FB_W * FB_H) / WAKE_SAMPLE_N)
#define WAKE_SIG_N WAKE_SAMPLE_N

typedef struct {
    pthread_t thread;
    volatile int running;
    volatile int session_active;
    volatile int screen_off;
    volatile int manual_off;    /* MCP 主动息屏: 会话结束不自动亮屏, 输入亮屏 */
    volatile uint64_t last_activity_ms;
    int interval_sec;            /* <=0 = 不息屏 */
    int saved_brightness;
    volatile int wake_pending;   /* 语音唤醒延迟亮屏: 保持黑屏等待 launcher 对话眼睛画面 */
    volatile int wake_awake_path; /* 1=亮屏态唤醒(不关面板), 0=黑屏态唤醒(等待期间保持面板关闭) */
    int wake_have_ref;
    uint16_t wake_ref[WAKE_SIG_N];
    uint16_t wake_last[WAKE_SIG_N];
    volatile int wake_wait_started;
    char wake_reason[32];
} dc_ctx_t;

static dc_ctx_t g_dc;


/* ---- 配置存取（真库仅导出 get/set/sync_config, C1 §5/dynsym 定论） ---- */
static int cfg_get_int(const char *key, int def)
{
    char b[32];
    if (get_config(key, b, sizeof(b)) > 0 && b[0])
        return atoi(b);
    return def;
}
static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + ts.tv_nsec / 1000000u;
}

static int write_sysfs(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0)
    {
        PLOG_W("DISP", "打开 %s 失败", path);
        return -1;
    }
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return n > 0 ? 0 : -1;
}

static int key_backlight_master_enabled(void)
{
    FILE *f = fopen(LIGHTS_CONF_PATH, "r");
    if (!f) return 1;
    char line[128];
    int val = 1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "key_enable=", 11) == 0) {
            val = atoi(line + 11) ? 1 : 0;
            break;
        }
    }
    fclose(f);
    return val;
}

static void key_bl_set(int on)
{
    /* bl_onoff 实际极性: 1=亮, 0=灭; 总开关关闭时禁止点亮 */
    if (on && !key_backlight_master_enabled()) on = 0;
    write_sysfs(KEY_BL_PATH, on ? "1" : "0");
}

static void wake_launcher_screensaver(int keep_panel_off)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, "/tmp/service/msg_server", sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return;
    }
    struct { int cmd, seq, client_fd, payload_size; } h = {0x2c30, 0, 0, 0};
    if (write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h)) {
        close(fd);
        if (keep_panel_off) {
            /* launcher may re-enable panel power while exiting its screensaver;
             * keep it dark until launcher finishes redrawing the idle frame */
            for (int i = 0; i < 10; i++) {
                write_sysfs(BL_POWER, "1");
                usleep(5000);
            }
        } else {
            /* 亮屏态唤醒尽快广播 0x235，不再固定等 100ms（避免唤醒拖慢） */
            usleep(20000);
        }
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            h.cmd = 0x2c2e;
            (void)write(fd, &h, sizeof(h));
        }
        if (keep_panel_off)
            write_sysfs(BL_POWER, "1");
    }
    if (fd >= 0) close(fd);
}


static int read_brightness(int defval)
{
    FILE *fp = fopen(BL_BRIGHTNESS, "r");
    if (!fp)
        return defval;
    int v = defval;
    if (fscanf(fp, "%d", &v) != 1)
        v = defval;
    fclose(fp);
    return v;
}

static int read_bl_power(void)
{
    int fd = open(BL_POWER, O_RDONLY);
    if (fd < 0)
        return -1;
    char c = '1';
    int n = read(fd, &c, 1);
    close(fd);
    if (n <= 0)
        return -1;
    return (c == '0') ? 0 : 1;
}

static int fb_visible_page(void)
{
    int fd = open(FB_PAN_PATH, O_RDONLY);
    if (fd < 0)
        return -1;
    char b[32] = {0};
    int n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    char *c = strchr(b, ',');
    if (!c)
        return -1;
    return atoi(c + 1) >= FB_H ? 1 : 0;
}

static int fb_visible_avg(int page, int avg[3])
{
    int fd = open(FB_DEV_PATH, O_RDONLY);
    if (fd < 0)
        return -1;
    size_t total = (size_t)FB_PAGE_BYTES * 2;
    void *m = mmap(NULL, total, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED)
        return -1;
    if (page < 0 || page > 1) {
        page = fb_visible_page();
        if (page < 0)
            page = 0;
    }
    const uint16_t *pg = (const uint16_t *)((const uint8_t *)m + (size_t)page * FB_PAGE_BYTES);
    long sr = 0, sg = 0, sb = 0, cnt = 0;
    for (int i = 0; i < FB_W * FB_H; i += 64) {
        uint16_t v = pg[i];
        sr += ((v >> 11) & 31) * 255 / 31;
        sg += ((v >> 5) & 63) * 255 / 63;
        sb += (v & 31) * 255 / 31;
        cnt++;
    }
    munmap(m, total);
    if (cnt == 0)
        return -1;
    avg[0] = (int)(sr / cnt);
    avg[1] = (int)(sg / cnt);
    avg[2] = (int)(sb / cnt);
    return 0;
}

static int fb_avg_close(const int a[3], const int b[3], int tol)
{
    return abs(a[0] - b[0]) <= tol && abs(a[1] - b[1]) <= tol && abs(a[2] - b[2]) <= tol;
}

/* 采样可见帧缓冲（约 6000 点），统计亮度/非黑点数，用于判断 launcher 是否已重绘对话眼睛画面 */
static int fb_sample_page_map(const void *m, int page, uint16_t *sig, int *lum_out, int *nonblack_out, int *cyan_out)
{
    if (!m || page < 0 || page > 1) return -1;
    const uint16_t *pg = (const uint16_t *)((const uint8_t *)m + (size_t)page * FB_PAGE_BYTES);
    long lum = 0;
    int nonblack = 0, cyan = 0;
    for (int i = 0; i < WAKE_SIG_N; i++) {
        uint16_t v = pg[i * WAKE_SAMPLE_STEP];
        if (sig) sig[i] = v;
        int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
        int l = ((r * 8 + g * 4 + b * 8) * 86) >> 8;
        lum += l;
        if (l > 6) nonblack++;
        if (l > 10 && g >= 32 && b >= 16 && r <= 18) cyan++;
    }
    if (lum_out) *lum_out = (int)(lum / WAKE_SIG_N);
    if (nonblack_out) *nonblack_out = nonblack;
    if (cyan_out) *cyan_out = cyan;
    return 0;
}

static int fb_capture_wake_ref(uint16_t ref[WAKE_SIG_N], int *lum_out)
{
    int fd = open(FB_DEV_PATH, O_RDONLY);
    if (fd < 0) return -1;
    void *m = mmap(NULL, (size_t)FB_PAGE_BYTES * 2, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;
    int page = fb_visible_page();
    if (page < 0) page = 0;
    int r = fb_sample_page_map(m, page, ref, lum_out, NULL, NULL);
    munmap(m, (size_t)FB_PAGE_BYTES * 2);
    return r;
}

static int sig_diff_count(const uint16_t *a, const uint16_t *b, int tol)
{
    int n = 0;
    for (int i = 0; i < WAKE_SIG_N; i++) {
        int ar = (a[i] >> 11) & 31, ag = (a[i] >> 5) & 63, ab = a[i] & 31;
        int br = (b[i] >> 11) & 31, bg = (b[i] >> 5) & 63, bb = b[i] & 31;
        if (abs(ar - br) + abs(ag - bg) + abs(ab - bb) > tol) n++;
    }
    return n;
}

/* 语音唤醒延迟亮屏：保持 bl_power=1 黑屏，直到 launcher 重绘的画面相对唤醒前
 * 快照发生明显变化并连续两帧稳定（对话眼睛出现），再点亮背光，避免闪旧桌面帧。 */
static void fb_set_pan_page(int idx)
{
    write_sysfs(FB_PAN_PATH, (idx & 1) ? "0,800" : "0,0");
}

struct wake_page_state {
    int diff;
    int lum;
    int nb;
    int streak;
    int page;
    int ready;
    uint16_t sig[WAKE_SIG_N];
};

#define VOICE_UI_READY_MARKER "/tmp/sair_voice_ui_ready"
/* ????????: ???????(0/1)?-1 ??????????????? */
static void voice_ui_mark_ready(int target_page)
{
    char body[24];
    char tmp[96];
    int n = snprintf(body, sizeof(body), "%d\n", target_page);
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", VOICE_UI_READY_MARKER, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        if (n > 0) {
            ssize_t wr = write(fd, body, (size_t)n);
            (void)wr;
        }
        close(fd);
        if (rename(tmp, VOICE_UI_READY_MARKER) == 0)
            return;
        unlink(tmp);
    }
    fd = open(VOICE_UI_READY_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        if (n > 0) {
            ssize_t wr = write(fd, body, (size_t)n);
            (void)wr;
        }
        close(fd);
    }
}

static int eye_frame_like(int lum, int nb, int cyan)
{
    /* 兼容原厂/凯伦（深色背景 nb>=60%）和 OLED（纯黑底高亮青色眼像素约 15%，
     * 像素时钟青像素 <1%）；原版桌面亮度约 126 被排除。 */
    return (lum >= 6 && lum <= 90 &&
            (nb >= (WAKE_SIG_N * 60) / 100 || cyan >= (WAKE_SIG_N * 4) / 100));
}

static int voice_ui_read_marker_page(void)
{
    int fd = open(VOICE_UI_READY_MARKER, O_RDONLY);
    if (fd < 0) return -1;
    char b[32] = {0};
    int n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    int p = -1;
    if (sscanf(b, "%d", &p) == 1 && (p == 0 || p == 1)) return p;
    return -1;
}

static uint64_t wait_launcher_voice_frame(uint16_t refs[WAKE_SIG_N], int have_ref)
{
    if (xclock_voice_hold_active()) return 0;
    uint64_t start = now_ms();
    static uint16_t cur[WAKE_SIG_N];
    int streak[2] = {0, 0};
    int last_diff[2] = {0, 0}, last_lum[2] = {0, 0}, last_nb[2] = {0, 0};
    int ready_page = -1;
    int fd = open(FB_DEV_PATH, O_RDONLY);
    void *m = MAP_FAILED;
    if (fd >= 0) {
        m = mmap(NULL, (size_t)FB_PAGE_BYTES * 2, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
    }
    uint64_t last_bl_ms = 0;
    while (now_ms() - start < 1600) {
        if (xclock_voice_hold_active()) {
            if (m != MAP_FAILED) munmap(m, (size_t)FB_PAGE_BYTES * 2);
            return now_ms() - start;
        }
        if (!g_dc.wake_awake_path) {
            uint64_t now_bl = now_ms();
            if (now_bl - last_bl_ms >= 25) {
                last_bl_ms = now_bl;
                write_sysfs(BL_POWER, "1");
            }
        }
        int mk = voice_ui_read_marker_page();
        if (mk >= 0) { ready_page = mk; break; }
        if (m != MAP_FAILED) {
            for (int p = 0; p < 2 && ready_page < 0; p++) {
                int lum = 0, nb = 0, cyan = 0;
                if (fb_sample_page_map(m, p, cur, &lum, &nb, &cyan) != 0) {
                    streak[p] = 0;
                    continue;
                }
                int diff = have_ref ? sig_diff_count(cur, refs, 10) : WAKE_SIG_N;
                int changed = (!have_ref) || (diff >= WAKE_SIG_N / 40);
                /* 息屏唤醒时面板关闭，画面可能早已是对话眼睛（SLEEP 恢复后 launcher 先重绘），
                 * 不再强制相对唤醒前快照变化；亮屏态唤醒仍需变化，避免把暗色时钟误判成眼睛。 */
                int good = (changed || !g_dc.wake_awake_path) && eye_frame_like(lum, nb, cyan);
                last_diff[p] = diff; last_lum[p] = lum; last_nb[p] = nb;
                if (good) {
                    streak[p]++;
                    if (streak[p] >= 2) { ready_page = p; break; }
                } else {
                    streak[p] = 0;
                }
            }
        }
        if (ready_page >= 0) break;
        usleep(8000);
    }
    if (m != MAP_FAILED) munmap(m, (size_t)FB_PAGE_BYTES * 2);
    if (ready_page >= 0) {
        fb_set_pan_page(ready_page);
        voice_ui_mark_ready(ready_page);
    } else {
        voice_ui_mark_ready(-1);
    }
    if (!g_dc.wake_awake_path) write_sysfs(BL_POWER, "1");
    uint64_t waited = now_ms() - start;
    PLOG_I("DISP",
           "wake frame wait: %llums page=%d streak=%d/%d p0(diff=%d lum=%d nb=%d) p1(diff=%d lum=%d nb=%d)",
           (unsigned long long)waited, ready_page, streak[0], streak[1],
           last_diff[0], last_lum[0], last_nb[0],
           last_diff[1], last_lum[1], last_nb[1]);
    return waited;
}
/* External screen-off (e.g. xclock clock timeout): on wake launcher first shows a stale
 * restored frame or black while redrawing, so keep panel power off and wait for the
 * visible page to become a stable non-black frame matching the pre-wake screen (eyes).
 * The framebuffer is mapped once to keep the polling loop fast (3-5ms). */
static void wait_launcher_frame_ready(const int ref[3], int have_ref)
{
    uint64_t start = now_ms();
    int last[3] = { 0, 0, 0 };
    int streak = 0;
    int fd = open(FB_DEV_PATH, O_RDONLY);
    size_t total = (size_t)FB_PAGE_BYTES * 2;
    void *m = MAP_FAILED;
    if (fd >= 0) {
        m = mmap(NULL, total, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
    }
    while (now_ms() - start < 650) {
        write_sysfs(BL_POWER, "1");
        int page = fb_visible_page();
        int avg[3] = { 0, 0, 0 };
        int good = 0;
        if (page >= 0 && m != MAP_FAILED) {
            const uint16_t *pg = (const uint16_t *)((const uint8_t *)m + (size_t)page * FB_PAGE_BYTES);
            long sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int i = 0; i < FB_W * FB_H; i += 64) {
                uint16_t v = pg[i];
                sr += ((v >> 11) & 31) * 255 / 31;
                sg += ((v >> 5) & 63) * 255 / 63;
                sb += (v & 31) * 255 / 31;
                cnt++;
            }
            if (cnt > 0) {
                avg[0] = (int)(sr / cnt);
                avg[1] = (int)(sg / cnt);
                avg[2] = (int)(sb / cnt);
                int lum = (avg[0] + avg[1] + avg[2]) / 3;
                if (have_ref && fb_avg_close(avg, ref, 18))
                    good = (lum > 8);
                else
                    good = (lum > 10 && lum < 60);
                if (good) {
                    if (streak > 0 && fb_avg_close(avg, last, 6))
                        streak++;
                    else
                        streak = 1;
                    last[0] = avg[0];
                    last[1] = avg[1];
                    last[2] = avg[2];
                } else {
                    streak = 0;
                }
                if (streak >= 3)
                    break;
            } else {
                streak = 0;
            }
        } else {
            streak = 0;
        }
        usleep(5000);
    }
    if (m != MAP_FAILED)
        munmap(m, total);
    write_sysfs(BL_POWER, "1");
    uint64_t waited = now_ms() - start;
    if (waited > 250)
        PLOG_I("DISP", "wake frame wait %llums (streak=%d)", (unsigned long long)waited, streak);
}

static void screen_off_apply(void)
{
    if (g_dc.screen_off)
        return;
    g_dc.saved_brightness = read_brightness(200);
    if (write_sysfs(BL_POWER, "1") == 0)
    {
        key_bl_set(0);
        g_dc.screen_off = 1;
        PLOG_I("DISP", "息屏 (saved brightness=%d)", g_dc.saved_brightness);
    }
}

static void screen_on_restore(const char *reason)
{
    if (!g_dc.screen_off)
        return;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", g_dc.saved_brightness > 0 ? g_dc.saved_brightness : 200);
    write_sysfs(BL_POWER, "0");
    write_sysfs(BL_BRIGHTNESS, buf);
    key_bl_set(1);
    g_dc.screen_off = 0;
    PLOG_I("DISP", "亮屏 (%s, brightness=%s)", reason, buf);
}

/* 外部进程(原厂屏保等)关了背光时，本模块状态仍为亮屏: 强制恢复 */
static void screen_force_on_external(const char *reason)
{
    if (read_bl_power() != 1)
        return;
    int br = g_dc.saved_brightness > 0 ? g_dc.saved_brightness : read_brightness(400);
    if (br <= 0) br = 400;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", br);
    write_sysfs(BL_POWER, "0");
    write_sysfs(BL_BRIGHTNESS, buf);
    key_bl_set(1);
    g_dc.saved_brightness = br;
    g_dc.screen_off = 0;
    PLOG_I("DISP", "亮屏 (%s, brightness=%s)", reason, buf);
}

static void *dc_thread_func(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "disp_ctrl", 0, 0, 0);

    while (g_dc.running)
    {
        /* 无事可做(未开限时限屏/无会话)时 5s 一轮(2026-08-31:
         * 原 500ms 常驻空转=每秒2次无谓唤醒, 7x24 打断深睡驻留) */
        int idle = (g_dc.interval_sec <= 0 || !g_dc.session_active || g_dc.screen_off);
        usleep((idle ? 5000 : POLL_INTERVAL_MS) * 1000);
        if (g_dc.interval_sec > 0 && g_dc.session_active && !g_dc.screen_off &&
            now_ms() - g_dc.last_activity_ms >= (uint64_t)g_dc.interval_sec * 1000u)
        {
            screen_off_apply();
        }
    }
    return NULL;
}

void display_ctrl_start(void)
{
    if (g_dc.running)
        return;
    memset((void *)&g_dc, 0, sizeof(g_dc));
    g_dc.interval_sec = cfg_get_int("SCREEN_OFF_IDLE_SEC", 0);
    g_dc.last_activity_ms = now_ms();

    /* 热更新(execvp)后内存清零但硬件背光保留上次状态: 启动时回读同步,
     * 避免"内存以为亮、硬件实际黑"导致后续唤醒不亮屏
     * (2026-10-13 采纳 onlytoy fork 同款修复) */
    if (read_bl_power() == 1)
    {
        key_bl_set(0);
        g_dc.screen_off = 1;
        g_dc.saved_brightness = read_brightness(200);
        PLOG_I("DISP", "启动同步: 硬件为息屏态(热更新残留), screen_off=1");
    }

    /* 清理热更新前可能残留的系统屏保禁止标志 */
    sys_screensaver_forbid(0);

    g_dc.running = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 24 * 1024);
    if (pthread_create(&g_dc.thread, &attr, dc_thread_func, NULL) != 0)
    {
        PLOG_E("DISP", "管理线程创建失败, 功能停用");
        g_dc.running = 0;
    }
    pthread_attr_destroy(&attr);
    PLOG_I("DISP", "start: SCREEN_OFF_IDLE_SEC=%d%s",
           g_dc.interval_sec, g_dc.interval_sec > 0 ? "" : " (不息屏)");
}

void display_ctrl_reload_config(void)
{
    g_dc.interval_sec = cfg_get_int("SCREEN_OFF_IDLE_SEC", 0);
}

void display_ctrl_note_activity(void)
{
    g_dc.last_activity_ms = now_ms();
}

/* 语音唤醒阶段 1：先退出 launcher 屏保/息屏状态但保持背光关闭，记录当前画面快照 */
int display_ctrl_wake_voice_begin(const char *reason)
{
    const char *why = reason ? reason : "voice-wake";
    if (xclock_voice_hold_active()) {
        g_dc.last_activity_ms = now_ms();
        g_dc.manual_off = 0;
        g_dc.wake_pending = 0;
        PLOG_I("DISP", "语音唤醒显示由 xclock 接管 (%s)", why);
        return 0;
    }
    int bl_off = (read_bl_power() == 1);
    int was_off = g_dc.screen_off || bl_off;
    g_dc.last_activity_ms = now_ms();
    g_dc.manual_off = 0;
    /* 说话中打断：屏幕本来就是对话眼睛，无需等待画面重绘 */
    if (!was_off && why && strstr(why, "interrupt")) {
        key_bl_set(1);
        sys_screensaver_exit();
        sys_screensaver_forbid(1);
        return 0;
    }
    if (!was_off) {
        key_bl_set(1);
        /* 亮屏态可能停在 launcher 桌面/菜单/自定义 HOME/时钟。
         * 若 launcher 正被 xclock SIGSTOP 接管（CLOCK/HOME 等），跳过屏保退出指令，
         * 避免恢复后先画出原版桌面过渡帧；由 xclock 的缓存眼睛过渡接管。
         * 否则仍先通知 msg_server 退出屏保再广播唤醒。 */
        int xclock_stopped = launcher_is_xclock_stopped();
        if (xclock_stopped) {
            PLOG_I("DISP", "语音唤醒等待画面 (%s): xclock接管中，跳过 launcher 屏保退出指令", why);
        } else {
            PLOG_I("DISP", "语音唤醒等待画面 (%s): 亮屏态退出 launcher 桌面/屏保", why);
            wake_launcher_screensaver(0);
        }
        sys_screensaver_exit();
        sys_screensaver_forbid(1);
        if (g_dc.wake_pending) return 1;
        if (g_dc.saved_brightness <= 0)
            g_dc.saved_brightness = read_brightness(360);
        int lum = 0;
        g_dc.wake_have_ref = (fb_capture_wake_ref(g_dc.wake_ref, &lum) == 0);
        unlink(VOICE_UI_READY_MARKER);
        snprintf(g_dc.wake_reason, sizeof(g_dc.wake_reason), "%s", why);
        g_dc.wake_wait_started = 0;
        g_dc.wake_pending = 1;
        g_dc.wake_awake_path = 1;
        return 1;
    }
    if (g_dc.wake_pending) return 1;
    if (g_dc.saved_brightness <= 0)
        g_dc.saved_brightness = read_brightness(360);
    wake_launcher_screensaver(1);   /* 保持面板关闭 */
    sys_screensaver_exit();
    sys_screensaver_forbid(1);
    int lum = 0;
    g_dc.wake_have_ref = (fb_capture_wake_ref(g_dc.wake_ref, &lum) == 0);
    unlink(VOICE_UI_READY_MARKER);
    snprintf(g_dc.wake_reason, sizeof(g_dc.wake_reason), "%s", why);
    g_dc.wake_wait_started = 0;
    g_dc.wake_pending = 1;
    g_dc.wake_awake_path = 0;
    PLOG_I("DISP", "语音唤醒等待画面 (%s): 保持黑屏等待对话眼睛", why);
    return 1;
}

/* 语音唤醒阶段 2：后台等待对话眼睛画面稳定后点亮背光（不阻塞主循环/语音起播） */
static void *voice_wake_wait_thread(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "disp_wake_wait", 0, 0, 0);
    const char *reason = g_dc.wake_reason[0] ? g_dc.wake_reason : "voice-wake";
    uint64_t waited = wait_launcher_voice_frame(g_dc.wake_ref, g_dc.wake_have_ref);
    int br = g_dc.saved_brightness > 0 ? g_dc.saved_brightness : read_brightness(360);
    if (br <= 0) br = 360;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", br);
    if (!g_dc.wake_awake_path)
        write_sysfs(BL_POWER, "0");
    write_sysfs(BL_BRIGHTNESS, buf);
    key_bl_set(1);
    g_dc.saved_brightness = br;
    g_dc.screen_off = 0;
    g_dc.manual_off = 0;
    g_dc.wake_pending = 0;
    g_dc.wake_wait_started = 0;
    g_dc.wake_awake_path = 0;
    PLOG_I("DISP", "亮屏 (%s, brightness=%s, wait=%llums)",
           reason, buf, (unsigned long long)waited);
    return NULL;
}

void display_ctrl_wake_voice_finish(const char *reason)
{
    if (!g_dc.wake_pending) return;
    if (g_dc.wake_wait_started) return;
    g_dc.wake_wait_started = 1;
    if (reason && reason[0])
        snprintf(g_dc.wake_reason, sizeof(g_dc.wake_reason), "%s", reason);
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 48 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, voice_wake_wait_thread, NULL) != 0)
    {
        pthread_attr_destroy(&attr);
        voice_wake_wait_thread(NULL);
        return;
    }
    pthread_attr_destroy(&attr);
}

void display_ctrl_wake_display(const char *reason)
{
    if (g_dc.wake_pending) {
        g_dc.last_activity_ms = now_ms();
        g_dc.manual_off = 0;
        return;
    }
    if (xclock_voice_hold_active()) {
        /* xclock 正在做缓存眼睛->实时眼睛过渡，面板由 xclock 控制，勿提前亮屏 */
        g_dc.last_activity_ms = now_ms();
        g_dc.manual_off = 0;
        sys_screensaver_forbid(1);
        return;
    }
    const char *why = reason ? reason : "voice";
    int bl_off = (read_bl_power() == 1);
    int was_off = g_dc.screen_off || bl_off;
    int extern_off = (!g_dc.screen_off && bl_off);
    int ref[3] = { 0, 0, 0 };
    int have_ref = 0;
    if (extern_off) {
        int page = fb_visible_page();
        if (page >= 0 && fb_visible_avg(page, ref) == 0)
            have_ref = 1;
    }
    g_dc.last_activity_ms = now_ms();
    g_dc.manual_off = 0;
    if (was_off)
        wake_launcher_screensaver(extern_off);
    if (g_dc.screen_off) {
        screen_on_restore(why);
    } else if (extern_off) {
        wait_launcher_frame_ready(have_ref ? ref : NULL, have_ref);
        write_sysfs(BL_POWER, "1");
        screen_force_on_external(why);
        if (read_bl_power() == 0)
            key_bl_set(1);
    } else if (read_bl_power() == 1) {
        screen_force_on_external(why);
        if (read_bl_power() == 0)
            key_bl_set(1);
    } else {
        key_bl_set(1);
    }
    int sr = sys_screensaver_exit();
    if (sr != 0)
        PLOG_D("DISP", "exit_screensaver(%s) ret=%d", why, sr);
    sys_screensaver_forbid(1);
}

void display_ctrl_keep_awake(void)
{
    if (g_dc.manual_off || g_dc.wake_pending)
        return;
    if (xclock_voice_hold_active())
        return;
    if (read_bl_power() == 1)
    {
        int sr = sys_screensaver_exit();
        PLOG_I("DISP", "会话中检测到外部息屏, 退出屏保 ret=%d", sr);
        screen_force_on_external("session-keep");
    }
    sys_screensaver_forbid(1);
    sys_screensaver_reset();
}

void display_ctrl_set_session(int active)
{
    g_dc.session_active = active;
    if (active)
    {
        g_dc.last_activity_ms = now_ms();
        sys_screensaver_forbid(1);
    }
    else
    {
        sys_screensaver_forbid(0);
        if (g_dc.screen_off && !g_dc.manual_off)
            screen_on_restore("session-end");
    }
}

int display_ctrl_manual_off(void)
{
    /* MCP 主动息屏: 立即灭屏但不影响交流(音频链路无关背光);
     * 会话结束不自动亮回(手动标志), 触摸输入经 display_ctrl_notify_input 亮屏 */
    if (!g_dc.screen_off)
    {
        screen_off_apply();
        if (g_dc.screen_off)
        {
            g_dc.manual_off = 1;
            PLOG_I("DISP", "手动息屏(MCP), 触摸可唤醒");
            return 0;
        }
        return -1;
    }
    /* 已是息屏(自动/手动)态: 升级为手动标志(会话结束不亮) */
    key_bl_set(0);
    g_dc.manual_off = 1;
    return 0;
}

int display_ctrl_is_off(void)
{
    return g_dc.screen_off;
}

int display_ctrl_manual_on(void)
{
    /* MCP 主动亮屏: 息屏态恢复亮度并清手动标志(会话结束亮屏逻辑回归) */
    if (g_dc.screen_off)
    {
        g_dc.manual_off = 0;
        screen_on_restore("mcp-screen-on");
        return 0;
    }
    return 1; /* 本来就亮着 */
}

int display_ctrl_notify_input(void)
{
    if (g_dc.screen_off)
    {
        g_dc.manual_off = 0;
        screen_on_restore("input");
        g_dc.last_activity_ms = now_ms();  /* 只点亮，计数重置，吞掉该次输入 */
        return 1;
    }
    if (g_dc.session_active)
        g_dc.last_activity_ms = now_ms();
    return 0;
}
