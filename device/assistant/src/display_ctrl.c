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
#include <stdint.h>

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

#define WAKE_SAMPLE_STEP 64
#define WAKE_SIG_N ((FB_W * FB_H) / WAKE_SAMPLE_STEP)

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
static int fb_sample_page_map(const void *m, int page, uint16_t *sig, int *lum_out, int *nonblack_out)
{
    if (!m || page < 0 || page > 1) return -1;
    const uint16_t *pg = (const uint16_t *)((const uint8_t *)m + (size_t)page * FB_PAGE_BYTES);
    long lum = 0;
    int nonblack = 0;
    for (int i = 0; i < WAKE_SIG_N; i++) {
        uint16_t v = pg[i * WAKE_SAMPLE_STEP];
        if (sig) sig[i] = v;
        int l = (((v >> 11) & 31) * 255 / 31 + ((v >> 5) & 63) * 255 / 63 + (v & 31) * 255 / 31) / 3;
        lum += l;
        if (l > 6) nonblack++;
    }
    if (lum_out) *lum_out = (int)(lum / WAKE_SIG_N);
    if (nonblack_out) *nonblack_out = nonblack;
    return 0;
}

static int fb_capture_visible_sig(uint16_t *sig, int *lum_out)
{
    int fd = open(FB_DEV_PATH, O_RDONLY);
    if (fd < 0) return -1;
    void *m = mmap(NULL, (size_t)FB_PAGE_BYTES * 2, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;
    int page = fb_visible_page();
    if (page < 0) page = 0;
    int r = fb_sample_page_map(m, page, sig, lum_out, NULL);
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

static uint64_t wait_launcher_voice_frame(const uint16_t *ref, int have_ref)
{
    uint64_t start = now_ms();
    static uint16_t cur[WAKE_SIG_N];
    static uint16_t hid[WAKE_SIG_N];
    static uint16_t last_vis[WAKE_SIG_N];
    static uint16_t last_hid[WAKE_SIG_N];
    int vis_streak = 0, hid_streak = 0;
    int last_vis_diff = 0, last_vis_lum = 0, last_vis_nb = 0, last_vis_page = 0;
    int last_hid_diff = 0, last_hid_lum = 0, last_hid_nb = 0;
    int flipped = 0;
    int ready = 0;
    int fd = open(FB_DEV_PATH, O_RDONLY);
    void *m = MAP_FAILED;
    if (fd >= 0) {
        m = mmap(NULL, (size_t)FB_PAGE_BYTES * 2, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
    }
    uint64_t last_bl_ms = 0;
    while (now_ms() - start < 800) {
        if (!g_dc.wake_awake_path) {
            uint64_t now_bl = now_ms();
            if (now_bl - last_bl_ms >= 50) {
                last_bl_ms = now_bl;
                write_sysfs(BL_POWER, "1");
            }
        }   /* 保持黑屏，防止 launcher 自行开背光 */
        int page = fb_visible_page();
        if (page < 0) page = 0;
        int other = page ^ 1;
        int vlum = 0, vnb = 0, hlum = 0, hnb = 0;
        if (m != MAP_FAILED &&
            fb_sample_page_map(m, page, cur, &vlum, &vnb) == 0 &&
            fb_sample_page_map(m, other, hid, &hlum, &hnb) == 0) {
            int vdiff = have_ref ? sig_diff_count(cur, ref, 10) : WAKE_SIG_N;
            int hdiff = have_ref ? sig_diff_count(hid, ref, 10) : WAKE_SIG_N;
            int vchanged = (!have_ref) || (vdiff >= WAKE_SIG_N / 40);
            int hchanged = (!have_ref) || (hdiff >= WAKE_SIG_N / 40);
            /* 对话眼睛是暗底画面（实测平均亮度约 25~40，背景也 >6，不能再用
             * “非黑像素占比”判断，否则永远判失败导致每次唤醒白等 2.2 秒）。
             * 用平均亮度区间 + 相对唤醒前画面明显变化来识别：亮桌面/白闪被
             * 排除，纯黑过渡帧也被排除。 */
            int veye = (vlum >= 6 && vlum <= 140);
            int heye = (hlum >= 6 && hlum <= 140);
            int vgood = vchanged && veye;
            int hgood = hchanged && heye;
            (void)vnb; (void)hnb;
            last_vis_diff = vdiff; last_vis_lum = vlum; last_vis_nb = vnb; last_vis_page = page;
            last_hid_diff = hdiff; last_hid_lum = hlum; last_hid_nb = hnb;
            /* 眼睛是动画帧，相邻两帧本来就会变化；不再要求“两帧几乎相同”，
             * 只要求连续 2 次采样都是“相对唤醒前变化 + 暗色画面”，避免动画
             * 导致 streak 永远为 1、白等满超时。 */
            if (vgood) {
                vis_streak++;
                memcpy(last_vis, cur, sizeof(cur));
            } else {
                vis_streak = 0;
            }
            if (hgood && !vgood) {
                hid_streak++;
                memcpy(last_hid, hid, sizeof(hid));
            } else if (!hgood) {
                hid_streak = 0;
            }
            if (vis_streak >= 2) {
                voice_ui_mark_ready(page);
                ready = 1;
                break;
            }
            if (hid_streak >= 2) {
                /* 眼睛已画在后台缓冲页：标记就绪，不强行写 pan（由 launcher
                 * 自己完成双缓冲切换，避免和 launcher/xclock 抢 pan 造成闪烁） */
                voice_ui_mark_ready(other);
                ready = 1;
                break;
            }
        }
        usleep(10000);
    }
    if (!ready)
        voice_ui_mark_ready(-1);
    if (m != MAP_FAILED) munmap(m, (size_t)FB_PAGE_BYTES * 2);
    if (!g_dc.wake_awake_path)
        write_sysfs(BL_POWER, "1");
    uint64_t waited = now_ms() - start;
    PLOG_I("DISP",
           "wake frame wait: %llums have_ref=%d page=%d vis(diff=%d lum=%d nb=%d streak=%d) hid(diff=%d lum=%d nb=%d) flipped=%d",
           (unsigned long long)waited, have_ref, last_vis_page,
           last_vis_diff, last_vis_lum, last_vis_nb, vis_streak,
           last_hid_diff, last_hid_lum, last_hid_nb, flipped);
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
        /* 亮屏态可能停在 launcher 桌面/菜单/自定义 HOME/时钟，先通知 msg_server 退出再广播唤醒，
         * 同时也要等待对话眼睛画面出现后再进入语音回复，避免声音抢在眼睛动画前。 */
        PLOG_I("DISP", "语音唤醒等待画面 (%s): 亮屏态退出 launcher 桌面/屏保", why);
        wake_launcher_screensaver(0);
        sys_screensaver_exit();
        sys_screensaver_forbid(1);
        if (g_dc.wake_pending) return 1;
        if (g_dc.saved_brightness <= 0)
            g_dc.saved_brightness = read_brightness(360);
        int lum = 0;
        g_dc.wake_have_ref = (fb_capture_visible_sig(g_dc.wake_ref, &lum) == 0);
        unlink(VOICE_UI_READY_MARKER);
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
    g_dc.wake_have_ref = (fb_capture_visible_sig(g_dc.wake_ref, &lum) == 0);
    unlink(VOICE_UI_READY_MARKER);
    g_dc.wake_pending = 1;
    g_dc.wake_awake_path = 0;
    PLOG_I("DISP", "语音唤醒等待画面 (%s): 保持黑屏等待对话眼睛", why);
    return 1;
}

/* 语音唤醒阶段 2：广播 MSG_SAIR_AWAKE 后，等待对话眼睛画面稳定再点亮背光 */
void display_ctrl_wake_voice_finish(const char *reason)
{
    if (!g_dc.wake_pending) return;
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
    g_dc.wake_awake_path = 0;
    PLOG_I("DISP", "亮屏 (%s, brightness=%s, wait=%llums)",
           reason ? reason : "voice-wake", buf, (unsigned long long)waited);
}

void display_ctrl_wake_display(const char *reason)
{
    if (g_dc.wake_pending) {
        g_dc.last_activity_ms = now_ms();
        g_dc.manual_off = 0;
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
