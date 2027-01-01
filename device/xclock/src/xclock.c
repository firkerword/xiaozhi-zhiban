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
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <dirent.h>
#include "xclock_gbk.h"
#include <ctype.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <mqueue.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <linux/input.h>
#include <pthread.h>
#include <sys/wait.h>
#include <sys/reboot.h>

#include "assets.h"

/* 机器端设置界面中文字体渲染 */
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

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
#define GOODIX_KEY_BACK    30
#define GOODIX_KEY_WAKE    167  /* ?????(KEY_RECORD) */
#define KEY_BL_PATH        "/sys/class/input/input2/bl_onoff"
#define LIGHTS_CONF_PATH   "/var/upgrade/xwplug_lights.conf"

#define CPUFREQ_MAX_PATH   "/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq"
#define SLEEP_CPU_MAX      240000
#define POWER_CRITICAL_PCT 10
#define POWER_CRITICAL_BRIGHT 80
#define POWER_CRITICAL_CLOCK_SEC 5
#define POWER_CRITICAL_SLEEP_SEC 10
#define SLEEP_MARKER       "/tmp/xclock_sleep"
#define LEGACY_LOW_POWER_MARKER "/tmp/xclock_lowpower"

#define BATT_CAP_PATH      "/sys/class/power_supply/battery/capacity"
#define BATT_STATUS_PATH   "/sys/class/power_supply/battery/status"
#define USB_ONLINE_PATH    "/sys/class/power_supply/atc260x-usb/online"
#define WALL_ONLINE_PATH   "/sys/class/power_supply/atc260x-wall/online"
#define WLAN_CARRIER_PATH  "/sys/class/net/wlan0/carrier"
#define WLAN_STATE_PATH    "/sys/class/net/wlan0/operstate"

#define APPLIST_PATH       "/dev/shm/app_running_list"

#define WEB_PORT           8090
#define WEB_ROOT_DIR       "/var/upgrade/clock/web"
#define WEB_INDEX_PATH     WEB_ROOT_DIR "/index.html"
#define PREVIEW_ROOT_DIR   "/var/upgrade/clock/previews"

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
#define TIME_FONT_THIN 3
#define DATE_FONT_THIN 4
#define PCT_FONT_THIN 5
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

#define CLOCK_SEC_MAX 45          /* 上限: 进入前会校验 launcher 看门狗余量, 不足自动等待 */
#define WD_RESERVE_MS 5000        /* ??????????(???????45s) */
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

/* ---------------- 主题 ---------------- */
typedef enum {
    STYLE_FOREST = 0,
    STYLE_AURORA,
    STYLE_GRADIENT,
    STYLE_NEON,
    STYLE_PIXEL,
    STYLE_EINK,
    STYLE_FLIP,
    STYLE_SMART,
    STYLE_LED,
    STYLE_AQUARIUM,
    STYLE_CUSTOM,
    STYLE_COUNT
} style_id_t;

typedef struct {
    const char *id;
    const char *name;
    const char *desc;
    int time_font, date_font, pct_font;
    uint16_t col_time, col_accent, col_date, col_icon, col_pct, col_fill, col_charge, col_bolt;
    uint16_t glow1_col, glow2_col;   /* 0 = 无该层光晕 */
    int glow1_scale, glow2_scale;    /* 0-255 */
    int glow1_r, glow2_r;            /* 偏移半径 px */
} clock_theme_t;

static const clock_theme_t g_themes[STYLE_COUNT] = {
    [STYLE_FOREST] = {
        "forest", "森系绿植", "深色绿植背景 · 柔和白字",
        0, 1, 2,
        COL_TEXT, COL_TEXT, COL_DATE, COL_ICON, COL_PCT, COL_FILL, COL_CHARGE, COL_BOLT,
        0, 0, 0, 0, 0, 0
    },
    [STYLE_AURORA] = {
        "aurora", "极光幻境", "极光飘带 · 星空柔光",
        0, 1, 2,
        RGB565(242, 255, 251), RGB565(150, 255, 220), RGB565(201, 243, 232),
        RGB565(233, 255, 249), RGB565(213, 247, 238), RGB565(111, 232, 191),
        RGB565(182, 255, 218), RGB565(6, 22, 18),
        RGB565(56, 216, 192), RGB565(122, 108, 255), 70, 48, 6, 3
    },
    [STYLE_GRADIENT] = {
        "gradient", "渐变圆体", "蓝紫光晕 · 绿青渐变数字",
        0, 1, 2,
        RGB565(90, 255, 165), RGB565(90, 255, 190), RGB565(232, 242, 255),
        RGB565(240, 247, 255), RGB565(235, 245, 255), RGB565(124, 255, 203),
        RGB565(156, 255, 216), RGB565(6, 20, 22),
        RGB565(90, 255, 165), RGB565(60, 220, 255), 82, 58, 6, 3
    },
    [STYLE_NEON] = {
        "neon", "霓虹渐变", "渐变圆体 · 偏白淡彩渐变数字",
        0, 1, 2,
        RGB565(255, 232, 250), RGB565(208, 246, 255), RGB565(250, 240, 252),
        RGB565(240, 240, 255), RGB565(245, 242, 255), RGB565(255, 190, 232),
        RGB565(170, 255, 230), RGB565(12, 4, 26),
        RGB565(255, 120, 215), RGB565(90, 220, 255), 42, 30, 5, 3
    },
    [STYLE_PIXEL] = {
        "pixel", "像素点阵", "纯黑底 · 白色 6×10 方块点阵 HH:MM:SS",
        4, 1, 2,
        RGB565(248, 250, 255), RGB565(200, 212, 228), RGB565(126, 140, 160),
        RGB565(225, 232, 245), RGB565(225, 232, 245), RGB565(235, 242, 252),
        RGB565(150, 220, 180), RGB565(4, 10, 12),
        0, 0, 0, 0, 0, 0
    },
    [STYLE_EINK] = {
        "eink", "墨水屏", "纸感黑白 · 电子墨水数字表盘",
        0, 1, 2,
        RGB565(22, 24, 22), RGB565(70, 74, 68), RGB565(42, 46, 42),
        RGB565(32, 36, 32), RGB565(32, 36, 32), RGB565(36, 40, 36),
        RGB565(24, 116, 68), RGB565(232, 230, 221),
        0, 0, 0, 0, 0, 0
    },
    [STYLE_FLIP] = {
        "flip", "翻页时钟", "翻页数字卡片 · 彩色日期胶囊",
        0, 1, 2,
        RGB565(16, 28, 48), RGB565(150, 225, 250), RGB565(244, 250, 255),
        RGB565(240, 248, 255), RGB565(240, 248, 255), RGB565(240, 248, 255),
        RGB565(110, 232, 150), RGB565(10, 18, 32),
        0, 0, 0, 0, 0, 0
    },
    [STYLE_SMART] = {
        "smart", "渐变手表", "青蓝紫渐变数字 · 顶部胶囊栏",
        0, 1, 2,
        RGB565(70, 228, 255), RGB565(170, 128, 255), RGB565(230, 244, 255),
        RGB565(240, 248, 255), RGB565(240, 248, 255), RGB565(240, 248, 255),
        RGB565(150, 255, 220), RGB565(8, 14, 30),
        RGB565(0, 205, 255), RGB565(180, 80, 255), 74, 58, 6, 4
    },
    [STYLE_LED] = {
        "led", "LED 表盘", "双排 LED 点阵时间 · 底部胶囊栏",
        0, 1, 2,
        RGB565(230, 245, 255), RGB565(150, 225, 255), RGB565(205, 225, 240),
        RGB565(235, 245, 255), RGB565(235, 245, 255), RGB565(235, 245, 255),
        RGB565(150, 225, 255), RGB565(4, 10, 12),
        0, 0, 0, 0, 0, 0
    },
    [STYLE_AQUARIUM] = {
        "aquarium", "电子鱼缸", "纯观赏深海造景 · 鱼群水母 · 海带水草 · 柔光海扇 · 无时间图标",
        0, 1, 2,
        RGB565(214, 248, 255), RGB565(100, 222, 255), RGB565(170, 226, 244),
        RGB565(230, 248, 255), RGB565(222, 244, 255), RGB565(222, 244, 255),
        RGB565(150, 250, 220), RGB565(4, 16, 24),
        0, 0, 0, 0, 0, 0
    },
    [STYLE_CUSTOM] = {
        "custom", "自定义时钟", "独立自定义：拟物状态栏 · 天气居中 · 农历与闹钟两行底部栏 · 时间字体颜色大小",
        0, 1, 2,
        RGB565(245, 251, 255), RGB565(120, 225, 255), RGB565(218, 238, 255),
        RGB565(235, 248, 255), RGB565(235, 245, 255), RGB565(170, 245, 220),
        RGB565(160, 255, 220), RGB565(6, 20, 22),
        0, 0, 0, 0, 0, 0
    },
};

typedef struct {
    int valid;
    char w_icon[16];
    char w_cond[40];
    char w_temp[24];
    char w_hum[16];
    char label[4][24];
    char value[4][32];
} dash_data_t;
static dash_data_t g_dash;

/* ---------------- 状态 ---------------- */
typedef struct {
    int enabled;
    int idle_sec;
    int clock_sec;
    int clock_always;            /* 1=时钟永久显示(不自动超时息屏) */
    int utc_offset;
    int voice_end_sec;
    style_id_t style;
    int power_save;
    int power_save_pct;
    int power_save_bright;
    int power_save_clock_sec;
    int low_power_sec;
    int sleep_mode;
    /* 以下显示增强配置仅 STYLE_CUSTOM（自定义时钟）使用，不影响其它风格 */
    int top_bar;
    int show_weather;
    int show_city;
    int show_date;
    int show_weekday;
    int show_battery;
    int show_wifi;
    int bottom_bar;
    int show_lunar;
    int show_solar_term;
    int show_festival;
    int show_festival_countdown;
    int show_next_alarm;
    int time_font;
    int time_color;
    int time_size;
    int show_seconds;
    int bottom_font_size;
    int custom_bg;
    int box_color;
    int box_alpha;
    int schedule_enabled;
    char schedule_items[192];
    char chat_url[192];          /* 小智控制台地址，如 http://192.168.1.10:8095 */
} clock_cfg_t;

typedef enum {
    ST_NORMAL = 0,
    ST_CLOCK,
    ST_SETTINGS,
    ST_MESSAGE,
    ST_CHAT,
    ST_SCREEN_OFF,
    ST_ALARM,
    ST_RADIO,
    ST_MUSIC,
    ST_CALC,
    ST_HOME
} state_t;

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_sim_wake = 0;

static int g_in_fds[2] = { -1, -1 };
static int g_in_count = 0;
static int g_in_grabbed = 0;
static int g_in_have_touch = 0;
static int g_in_have_power = 0;
static uint64_t g_in_retry_ms = 0;
static int g_in_last_logged = -1;

static int g_fb_fd = -1;
static uint16_t *g_fb = NULL;
static uint16_t *g_page = NULL;
static uint8_t *g_fb_backup = NULL;   /* 仅进入时钟/消息等界面时按需 mmap，退出后释放 */

static clock_cfg_t g_cfg;
static char g_cfg_path[256] = CFG_PATH_DEFAULT;

static state_t g_state = ST_NORMAL;
static uint64_t g_last_activity_ms = 0;
static uint64_t g_clock_start_ms = 0;
static uint64_t g_last_render_check_ms = 0;
static int g_clock_effective_sec = 30;
static int g_launcher_pid = 0;
static int g_saved_brightness = 400;
static int g_render_pct = -1;
static int g_render_wifi = -1;
static int g_render_charging = -1;
static int g_render_minute = -1;
static int g_render_second = -1;
static int g_render_date = -1;
static int g_render_style = -1;
static int g_clock_front = -1; /* 时钟双缓冲当前可见页(0/1), -1=未使用翻页 */
static int g_launcher_fb_page = 0;
static uint64_t g_cat_phase_ms = 0;   /* 像素点阵底部小猫动画相位 0..9999ms */
static uint64_t g_cat_last_ms = 0;
static uint64_t g_aq_last_ms = 0;     /* 电子鱼缸动画帧计时 */
static uint64_t g_neon_last_ms = 0;    /* 霓虹极光动态背景帧计时 */

static uint64_t g_prev_sair_poll_ms = 0;
static uint64_t g_last_off_bl_check_ms = 0;
static int g_sair_idle = 0;
static int g_prev_sair_active = 0;
static uint64_t g_voice_end_ms = 0;
static uint64_t g_sair_active_since_ms = 0;
static int g_sleep_active = 0;
static uint64_t g_sleep_wd_refresh_ms = 0;
static uint64_t g_all_wd_refresh_ms = 0;
static int g_pwr_charging = 0;
static int g_pwr_pct = 0;
static int g_pwr_low = 0;
static int g_pwr_critical = 0;
static uint64_t g_pwr_poll_ms = 0;
static uint64_t g_screen_off_since_ms = 0;
static uint64_t g_manual_dismiss_ms = 0;
static int g_alarm_from_screen_off = 0;
static int g_alarm_from_home = 0;
static int g_alarm_from_clock = 0;
static int g_settings_from_home = 0;
static uint64_t g_startup_ms = 0;
static uint64_t g_boot_quiet_until_ms = 0; /* 开机阶段过滤原厂 sair 瞬态触发 */
static int g_boot_active = 0;
static uint64_t g_boot_start_ms = 0;
static uint64_t g_boot_done_ms = 0;
static uint64_t g_boot_last_frame_ms = 0;
static int g_boot_front = -1;
static int g_net_prompt_done = 0;
static uint64_t g_net_prompt_check_ms = 0;
static int g_net_prompt_tries = 0;
static uint64_t g_home_last_activity_ms = 0;
static uint64_t g_home_guard_ms = 0;
static uint64_t g_home_msg_until_ms = 0;
static uint64_t g_home_fail_log_ms = 0;
static uint64_t g_home_last_tick_ms = 0;
static char g_home_msg[96] = "";
#define LAUNCHER_ALT_READY "/tmp/xclock_launcher_ready"
#define LAUNCHER_ALT_CMD   "/tmp/xclock_launcher_cmd"
#define LAUNCHER_ACTIVE_FILE "/tmp/xclock_launcher_active"
#define LAUNCHER_CAP_FILE    "/tmp/xclock_launcher_cap"
#define BOOT_ANIM_MARKER   "/tmp/xclock_boot_anim_done"
#define NET_PROMPT_MP3     "/var/upgrade/net_connected.mp3"
#define BOOT_ANIM_MIN_MS   3200ull
#define BOOT_ANIM_MAX_MS   6500ull
#define BOOT_ANIM_HARD_MS  10000ull
#define PROMPT_HELPER_PATH "/var/upgrade/batt_prompt"
static int launcher_alt_mode(void) { return access(LAUNCHER_ALT_READY, F_OK) == 0; }
static void launcher_alt_launch(const char *app)
{
    if (!launcher_alt_mode() || !app || !app[0]) return;
    FILE *f = fopen(LAUNCHER_ALT_CMD, "w");
    if (f) {
        fprintf(f, "%s\n", app);
        fclose(f);
    }
}
static int g_home_volume_cache = -1;
static int g_home_render_min = -1;
static int g_home_render_date = -1;
static int g_home_render_pct = -1;
static int g_home_render_wifi = -1;
static int g_home_render_sec = -1;
static int g_home_render_charging = -1;
static uint64_t g_home_charge_anim_ms = 0;
static uint64_t g_clock_charge_anim_ms = 0;
static int g_home_page = 0;
static int g_home_swipe_dir = 0;
static int g_home_swipe_vert = 0;
/* 桌面图标自定义顺序 + 长按拖动排序（立即持久化，无需重启 xclock） */
#define HOME_ORDER_PATH "/var/upgrade/clock/home_order.conf"
static int g_home_order[2][16];
static int g_home_order_n[2] = { 0, 0 };
static int g_home_order_loaded = 0;
static int g_home_press_pending = 0;
static int g_home_press_slot = -1;
static uint64_t g_home_press_ms = 0;
static int g_home_press_x = 0, g_home_press_y = 0;
static int g_home_drag_active = 0;
static int g_home_drag_src_page = -1;
static int g_home_drag_src_slot = -1;
static int g_home_drag_src_icon = -1;
static int g_home_drag_dst = -1;
static int g_home_drag_edge_dir = 0;
static uint64_t g_home_drag_edge_ms = 0;
static uint64_t g_home_drag_edge_cooldown_ms = 0;
static uint64_t g_home_drag_last_render_ms = 0;
static int g_clock_swipe_dir = 0;
static int g_calc_swipe_back = 0;
static int g_alarm_swipe_dir = 0;
static int g_radio_swipe_dir = 0;
static int g_music_swipe_back = 0;
static int g_radio_swipe_from_list = 0;
static int g_radio_swipe_vert = 0;
static int g_radio_scroll_px = 0;
static int g_radio_drag_init = 0;
static int g_radio_drag_candidate = 0;
static int g_radio_drag_active = 0;
static int g_radio_drag_start_x = 0;
static int g_radio_drag_start_y = 0;
static int g_radio_drag_start_scroll = 0;
static int g_radio_drag_last_y = 0;
static uint64_t g_radio_drag_last_ms = 0;
static int g_radio_velocity = 0;
static int g_radio_inertia_active = 0;
static uint64_t g_radio_inertia_last_ms = 0;
static uint64_t g_home_hold_until_ms = 0;
static int g_home_fast_return = 0;
static int g_home_official_seen = 0;
static uint64_t g_home_bg_refresh_ms = 0;
static pthread_mutex_t g_weather_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_weather_city[48] = "";
static char g_weather_cond[32] = "";
static char g_weather_temp[24] = "";
static char g_weather_temp_range[24] = "";
static char g_weather_hum[16] = "";
static int g_weather_code = -1;
static int g_weather_valid = 0;
static volatile int g_weather_update_pending = 0;
static volatile int g_weather_failed = 0;
static volatile int g_weather_started = 0;
#define WEATHER_CACHE_PATH "/var/upgrade/clock/weather_cache.txt"
static volatile int g_weather_wake = 0;
static double g_weather_override_lat = 0.0;
static double g_weather_override_lon = 0.0;
static char g_weather_override_city[48] = "";

static void render_home_ui(void);
static void set_key_backlight(int on);
static void set_top_led(int on);
static int lights_led_master_enabled(void);
static int enter_home(const char *reason);
static int enter_alarm(void);
static int enter_radio(void);
static void leave_radio_screen(const char *reason);
static void radio_stop_if_active(const char *reason);
static int enter_music(void);
static void music_shadow_release(void);
static void leave_music_screen(const char *reason);
static void music_stop_playback(const char *reason);
static void enter_settings(void);
static int enter_calculator(void);
static void calc_leave(const char *reason);
static int home_volume_read(void);
static int home_volume_write(int vol);
static int home_adjust_volume(int dir, int *out_vol);

/* 配置热重载 */
static time_t g_cfg_mtime = 0;
static off_t g_cfg_size = 0;
static uint64_t g_cfg_check_ms = 0;

/* 内置 Web 风格中心 */
static int g_web_fd = -1;
static int g_web_show_request = 0;
static int g_sleep_request = 0;

/* 长按 HOME 键唤出时钟: 按住达到阈值后, 在松开时触发,
 * 确保原厂 msg_server/launcher 能收到完整的按下+松开事件,
 * 避免因缺失 Key Up 被原厂当成一直按住而循环触发儿童锁提示音。 */

/* 触摸输入 (goodix-ts ABS_MT_POSITION_X/Y + BTN_TOUCH) */
static int g_touch_down = 0;
static int g_touch_x = 0;
static int g_touch_y = 0;
static uint64_t g_touch_down_ms = 0;
static int g_tap_pending = 0;
static int g_tap_x = 0;
static int g_tap_y = 0;
static int g_key_input = 0;
static int g_last_key_code = 0;
static int g_power_key_down = 0;
static int g_power_key_long_fired = 0;
static uint64_t g_power_key_down_ms = 0;
static int g_power_menu_active = 0;
static int g_power_was_dark = 0;
static uint64_t g_power_menu_open_ms = 0;
static int g_swipe_clock_ready = 0;
static int g_touch_start_x = -1;
static int g_touch_start_y = -1;
static int g_touch_moved = 0;
static uint64_t g_touch_start_ms = 0;
static uint64_t g_touch_abs_ms = 0;
static int g_settings_sel = 0;
static int g_abs_tap_armed = 0;
static int g_wake_to_clock = 0;
static int g_wake_to_clock_retry = 0;
static uint64_t g_last_settings_tap_ms = 0;
static char g_touch_path[64] = {0};
static uint64_t g_last_wd_refresh_ms = 0;
static uint64_t g_last_screen_timer_reset_ms = 0;
static uint64_t g_clock_input_guard_ms = 0;
static int g_abs_active = 0;
static int g_abs_fired = 0;
static int g_abs_have_xy = 0;
static int g_abs_have_x = 0;
static int g_abs_have_y = 0;
static int g_abs_tap_ready = 0;
static int g_abs_tap_x = 0;
static int g_abs_tap_y = 0;

/* 机器端设置界面编辑态 */
static clock_cfg_t g_set_cfg;
static uint64_t g_settings_last_touch_ms = 0;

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

/* 播放时自动息屏开关：/var/upgrade/clock/media_play_sleep.conf 为 1 时，
 * 音乐/收音机正在播放且 30 秒无操作自动息屏但继续后台播放，触摸亮屏回到原界面。 */
static int media_play_sleep_enabled(void)
{
    static uint64_t last_ms = 0;
    static int val = 0;
    uint64_t now = mono_ms();
    if (last_ms == 0 || now - last_ms >= 2000) {
        last_ms = now;
        val = 0;
        FILE *f = fopen("/var/upgrade/clock/media_play_sleep.conf", "r");
        if (f) {
            char b[16] = "";
            if (fgets(b, sizeof(b), f)) val = atoi(b) ? 1 : 0;
            fclose(f);
        }
    }
    return val;
}

static void log_reopen_if_rotated(void)
{
    static unsigned int chk_cnt = 0;
    if ((chk_cnt++ & 15u) != 0) return;
    struct stat sf, sp;
    if (fstat(STDOUT_FILENO, &sf) != 0 || !S_ISREG(sf.st_mode)) return;
    if (stat("/var/upgrade/clock/clock.log", &sp) == 0 &&
        sf.st_dev == sp.st_dev && sf.st_ino == sp.st_ino)
        return;
    /* 日志被自动清理重命名/删除后，旧 fd 会继续写已删除 inode 占满不可见空间 */
    int fd = open("/var/upgrade/clock/clock.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > STDERR_FILENO) close(fd);
    }
}

static void log_msg(const char *fmt, ...)
{
    log_reopen_if_rotated();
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

/* 2026-12-17: 致命信号记录. 仅使用 async-signal-safe 的 write/raise/_exit,
 * 避免崩溃时 printf 锁死; 退出码由 supervisor 记录, 这里额外留下信号与故障地址. */
static void handle_fatal_signal(int sig, siginfo_t *si, void *ctx)
{
    (void)ctx;
    char buf[160];
    int n = 0;
    const char *p = "\n[xclock] FATAL signal=";
    while (*p) buf[n++] = *p++;
    int v = sig;
    char tmp[12];
    int k = 0;
    if (v == 0) tmp[k++] = '0';
    while (v > 0) { tmp[k++] = (char)('0' + (v % 10)); v /= 10; }
    while (k > 0) buf[n++] = tmp[--k];
    p = " addr=0x";
    while (*p) buf[n++] = *p++;
    unsigned long a = (unsigned long)(si ? si->si_addr : (void *)0);
    char hex[16];
    int h = 0;
    if (a == 0) hex[h++] = '0';
    while (a > 0) { hex[h++] = "0123456789abcdef"[a & 15UL]; a >>= 4; }
    while (h > 0) buf[n++] = hex[--h];
    buf[n++] = '\n';
    (void)!write(1, buf, (size_t)n);
    signal(sig, SIG_DFL);
    raise(sig);
    _exit(128 + sig);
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

static int parse_style_name(const char *s)
{
    if (!s) return STYLE_FOREST;
    for (int i = 0; i < STYLE_COUNT; i++) {
        if (!strcasecmp(s, g_themes[i].id)) return i;
    }
    return STYLE_FOREST;
}

static void normalize_chat_url(const char *src, char *dst, size_t cap)
{
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '"' || *src == '\'') src++;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", src);
    size_t n = strlen(tmp);
    while (n > 0 && (tmp[n - 1] == ' ' || tmp[n - 1] == '\t' || tmp[n - 1] == '\r' ||
                     tmp[n - 1] == '\n' || tmp[n - 1] == '"' || tmp[n - 1] == '\'')) {
        tmp[--n] = '\0';
    }
    while (n > 0 && tmp[n - 1] == '/') tmp[--n] = '\0';
    if (!tmp[0]) return;
    if (!strstr(tmp, "://")) {
        snprintf(dst, cap, "http://%s", tmp);
    } else {
        snprintf(dst, cap, "%s", tmp);
    }
}

static int chat_url_ok(const char *url)
{
    if (!url) return 0;
    size_t n = strlen(url);
    if (n >= 180) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c <= 0x20 || c == '"' || c == '\\' || c == '<' || c == '>' || c >= 0x7F)
            return 0;
    }
    return 1;
}

static void load_config(void)
{
    g_cfg.enabled = 1;
    g_cfg.idle_sec = 30;
    g_cfg.clock_sec = 30;
    g_cfg.clock_always = 0;
    g_cfg.utc_offset = 0; /* 设备系统时间本身是本地墙钟; 若系统时间为真 UTC 再配置偏移 */
    g_cfg.voice_end_sec = 10;
    g_cfg.style = STYLE_FOREST;
    g_cfg.power_save = 1;
    g_cfg.power_save_pct = 20;
    g_cfg.power_save_bright = 200;
    g_cfg.power_save_clock_sec = 10;
    g_cfg.low_power_sec = 60;
    g_cfg.sleep_mode = 0;
    g_cfg.top_bar = 1;
    g_cfg.show_weather = 1;
    g_cfg.show_city = 1;
    g_cfg.show_date = 1;
    g_cfg.show_weekday = 1;
    g_cfg.show_battery = 1;
    g_cfg.show_wifi = 1;
    g_cfg.bottom_bar = 1;
    g_cfg.show_lunar = 1;
    g_cfg.show_solar_term = 1;
    g_cfg.show_festival = 1;
    g_cfg.show_festival_countdown = 1;
    g_cfg.show_next_alarm = 1;
    g_cfg.time_font = 0;
    g_cfg.time_color = 0;
    g_cfg.time_size = 0;
    g_cfg.show_seconds = 0;
    g_cfg.bottom_font_size = 0;
    g_cfg.custom_bg = 0;
    g_cfg.box_color = RGB565(15, 27, 58);
    g_cfg.box_alpha = 60;
    g_cfg.schedule_enabled = 0;
    g_cfg.schedule_items[0] = '\0';
    g_cfg.chat_url[0] = '\0';
    FILE *fp = fopen(g_cfg_path, "r");
    if (!fp) {
        g_cfg_mtime = 0;
        g_cfg_size = 0;
        log_msg("config %s not found, using defaults (enabled=1 idle=30 clock=30 utc_offset=0 voice_end=10 style=forest)", g_cfg_path);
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
        else if (!strcasecmp(k, "CLOCK_ALWAYS")) g_cfg.clock_always = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "UTC_OFFSET")) g_cfg.utc_offset = atoi(p);
        else if (!strcasecmp(k, "VOICE_END_SEC")) g_cfg.voice_end_sec = atoi(p);
        else if (!strcasecmp(k, "STYLE")) g_cfg.style = (style_id_t)parse_style_name(p);
        else if (!strcasecmp(k, "POWER_SAVE")) g_cfg.power_save = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "POWER_SAVE_PCT")) g_cfg.power_save_pct = atoi(p);
        else if (!strcasecmp(k, "POWER_SAVE_BRIGHT")) g_cfg.power_save_bright = atoi(p);
        else if (!strcasecmp(k, "POWER_SAVE_CLOCK_SEC")) g_cfg.power_save_clock_sec = atoi(p);
        else if (!strcasecmp(k, "LOW_POWER_SEC")) g_cfg.low_power_sec = atoi(p);
        else if (!strcasecmp(k, "SLEEP_MODE")) g_cfg.sleep_mode = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "TOP_BAR")) g_cfg.top_bar = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_WEATHER")) g_cfg.show_weather = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_CITY")) g_cfg.show_city = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_DATE")) g_cfg.show_date = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_WEEKDAY")) g_cfg.show_weekday = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_BATTERY")) g_cfg.show_battery = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_WIFI")) g_cfg.show_wifi = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "BOTTOM_BAR")) g_cfg.bottom_bar = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_LUNAR")) g_cfg.show_lunar = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_SOLAR_TERM")) g_cfg.show_solar_term = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_FESTIVAL")) g_cfg.show_festival = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_FESTIVAL_COUNTDOWN")) g_cfg.show_festival_countdown = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SHOW_NEXT_ALARM")) g_cfg.show_next_alarm = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "TIME_FONT")) g_cfg.time_font = atoi(p);
        else if (!strcasecmp(k, "TIME_COLOR")) g_cfg.time_color = atoi(p);
        else if (!strcasecmp(k, "TIME_SIZE")) g_cfg.time_size = atoi(p);
        else if (!strcasecmp(k, "SHOW_SECONDS")) g_cfg.show_seconds = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "BOTTOM_FONT_SIZE")) g_cfg.bottom_font_size = atoi(p);
        else if (!strcasecmp(k, "CUSTOM_BG")) g_cfg.custom_bg = atoi(p);
        else if (!strcasecmp(k, "BOX_COLOR")) g_cfg.box_color = atoi(p);
        else if (!strcasecmp(k, "BOX_ALPHA")) g_cfg.box_alpha = atoi(p);
        else if (!strcasecmp(k, "SCHED_ENABLE")) g_cfg.schedule_enabled = atoi(p) ? 1 : 0;
        else if (!strcasecmp(k, "SCHED_ITEMS")) { snprintf(g_cfg.schedule_items, sizeof(g_cfg.schedule_items), "%s", p); }
        else if (!strcasecmp(k, "CHAT_URL")) normalize_chat_url(p, g_cfg.chat_url, sizeof(g_cfg.chat_url));
    }
    fclose(fp);
    if (g_cfg.idle_sec < 3) g_cfg.idle_sec = 3;
    if (g_cfg.idle_sec > 7200) g_cfg.idle_sec = 7200;
    if (g_cfg.clock_sec < 2) g_cfg.clock_sec = 2;
    if (g_cfg.clock_sec > CLOCK_SEC_MAX) g_cfg.clock_sec = CLOCK_SEC_MAX;
    if (g_cfg.utc_offset < -12) g_cfg.utc_offset = -12;
    if (g_cfg.utc_offset > 14) g_cfg.utc_offset = 14;
    if (g_cfg.voice_end_sec < 0) g_cfg.voice_end_sec = 0;
    if (g_cfg.voice_end_sec > 120) g_cfg.voice_end_sec = 120;
    if (g_cfg.power_save_pct < 5) g_cfg.power_save_pct = 5;
    if (g_cfg.power_save_pct > 50) g_cfg.power_save_pct = 50;
    if (g_cfg.power_save_bright < 10) g_cfg.power_save_bright = 10;
    if (g_cfg.power_save_bright > 900) g_cfg.power_save_bright = 900;
    if (g_cfg.power_save_clock_sec < 2) g_cfg.power_save_clock_sec = 2;
    if (g_cfg.power_save_clock_sec > CLOCK_SEC_MAX) g_cfg.power_save_clock_sec = CLOCK_SEC_MAX;
    if (g_cfg.low_power_sec > 0 && g_cfg.low_power_sec < 5) g_cfg.low_power_sec = 5;
    if (g_cfg.low_power_sec > 3600) g_cfg.low_power_sec = 3600;
    if (g_cfg.time_font < 0 || g_cfg.time_font > 2) g_cfg.time_font = 0;
    if (g_cfg.time_color < 0 || g_cfg.time_color > 65535) g_cfg.time_color = 0;
    if (g_cfg.time_size < 0 || g_cfg.time_size > 4) g_cfg.time_size = 0;
    if (g_cfg.bottom_font_size < 0 || g_cfg.bottom_font_size > 4) g_cfg.bottom_font_size = 0;
    if (g_cfg.custom_bg < 0 || g_cfg.custom_bg > 4) g_cfg.custom_bg = 0;
    if (g_cfg.box_color < 0 || g_cfg.box_color > 65535) g_cfg.box_color = RGB565(15, 27, 58);
    if (g_cfg.box_alpha < 0 || g_cfg.box_alpha > 100) g_cfg.box_alpha = 60;
    struct stat st;
    if (stat(g_cfg_path, &st) == 0) {
        g_cfg_mtime = st.st_mtime;
        g_cfg_size = st.st_size;
    }
    log_msg("config loaded: ENABLE=%d IDLE_SEC=%d CLOCK_SEC=%d UTC_OFFSET=%d VOICE_END_SEC=%d STYLE=%s POWER_SAVE=%d/%d%%/%d/%ds CHAT_URL=%s",
            g_cfg.enabled, g_cfg.idle_sec, g_cfg.clock_sec, g_cfg.utc_offset, 
            g_cfg.voice_end_sec, g_themes[g_cfg.style].id,
            g_cfg.power_save, g_cfg.power_save_pct, g_cfg.power_save_bright, g_cfg.power_save_clock_sec,
            g_cfg.chat_url[0] ? "configured" : "empty");
    log_msg("config loaded: LOW_POWER_SEC=%d SLEEP_MODE=%d CLOCK_ALWAYS=%d", g_cfg.low_power_sec, g_cfg.sleep_mode, g_cfg.clock_always);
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

static void power_state_update(void)
{
    int charging = 0;
    int pct = read_battery_pct(&charging);
    g_pwr_charging = charging;
    g_pwr_pct = pct;
    int ps = g_cfg.power_save && !charging && pct > 0;
    g_pwr_low = (ps && pct <= g_cfg.power_save_pct) ? 1 : 0;
    g_pwr_critical = (ps && pct <= POWER_CRITICAL_PCT) ? 1 : 0;
}

static void power_poll_tick(uint64_t now)
{
    if (now - g_pwr_poll_ms < 5000) return;
    g_pwr_poll_ms = now;
    power_state_update();
}

static int power_effective_bright(int base)
{
    int b = base > 0 ? base : 400;
    if (g_pwr_critical && b > POWER_CRITICAL_BRIGHT) b = POWER_CRITICAL_BRIGHT;
    else if (g_pwr_low && b > g_cfg.power_save_bright) b = g_cfg.power_save_bright;
    return b;
}

static int power_effective_clock_sec(int base)
{
    int sec = base;
    if (g_pwr_low && g_cfg.power_save_clock_sec > 0 && g_cfg.power_save_clock_sec < sec)
        sec = g_cfg.power_save_clock_sec;
    if (g_pwr_critical && POWER_CRITICAL_CLOCK_SEC < sec)
        sec = POWER_CRITICAL_CLOCK_SEC;
    return sec;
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
    if ((len == 4 && strncasecmp(p, "Idle", 4) == 0) ||
        (len == 8 && strncasecmp(p, "Starting", 8) == 0) ||
        (len == 10 && strncasecmp(p, "Activating", 10) == 0))
        *idle = 1;   /* 初始化/激活阶段不算语音会话, 避免热更新时误唤醒亮屏 */
    else
        *idle = 0;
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

/* Extend launcher/sair watchdog deadline */
static int launcher_watchdog_extend(int pid, const char *name, uint64_t extend_ms)
{
    int fd = open(APPLIST_PATH, O_RDWR);
    if (fd < 0) return -1;
    unsigned char buf[5136];
    int n = (int)read(fd, buf, sizeof(buf));
    if (n < 0x28 + 0x188) { close(fd); return -1; }
    int rc = -1;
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
        uint64_t target = mono_ms() + extend_ms;
        if (wd == 0 || target > wd) {
            if (pwrite(fd, &target, 8, base + 0x70) == 8) rc = 0;
        } else {
            rc = 0;
        }
        break;
    }
    close(fd);
    return rc;
}

/* While xclock pauses launcher (or sair in SLEEP), the paused processes can no
 * longer refresh the app_running_list watchdog entries they normally keep alive
 * (e.g. smart_player / mqtt_handle / music_player), and manager reboots when any
 * entry expires. Extend every active entry's deadline while we hold them paused;
 * resumed processes then take over again with a full 60s margin. */
static int applist_watchdog_extend_all(uint64_t extend_ms)
{
    int fd = open(APPLIST_PATH, O_RDWR);
    if (fd < 0) return -1;
    unsigned char buf[5136];
    int n = (int)read(fd, buf, sizeof(buf));
    if (n < 0x28 + 0x188) { close(fd); return -1; }
    uint64_t target = mono_ms() + extend_ms;
    int count = 0;
    for (int base = 0x28; base + 0x188 <= n; base += 0x188) {
        int epid;
        memcpy(&epid, buf + base, 4);
        char ename[33];
        memcpy(ename, buf + base + 4, 32);
        ename[32] = '\0';
        if (epid == 0 && ename[0] == '\0') continue;
        uint64_t wd;
        memcpy(&wd, buf + base + 0x70, 8);
        if (wd == 0) continue;
        if (target > wd) {
            if (pwrite(fd, &target, 8, base + 0x70) == 8) count++;
        }
    }
    close(fd);
    return count;
}

/* ---------------- 输入设备 ---------------- */
static int find_sair_pid(void)
{
    int pid = find_pid_by_comm("sair_main");
    if (pid <= 0)
        pid = find_pid_by_comm("sair");
    return pid;
}

static int pid_is_state_stopped(pid_t pid, const char *name)
{
    if (pid <= 0) return 0;
    char path[64], buf[160];
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    if (read_file_str(path, buf, sizeof(buf)) <= 0) return 0;
    if (name) {
        int ok = (strcmp(buf, name) == 0);
        if (!ok && strcmp(name, "sair_main") == 0 && strcmp(buf, "sair") == 0)
            ok = 1;
        if (!ok) return 0;
    }
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    if (read_file_str(path, buf, sizeof(buf)) <= 0) return 0;
    char *rp = strrchr(buf, ')');
    return (rp && rp[1] == ' ' && rp[2] == 'T') ? 1 : 0;
}

static void sleep_mode_recover(void)
{
    FILE *lf = fopen(LEGACY_LOW_POWER_MARKER, "r");
    if (lf) {
        int saved = 0;
        if (fscanf(lf, "%d", &saved) == 1 && saved > 0)
            write_sysfs_int(CPUFREQ_MAX_PATH, saved);
        fclose(lf);
        unlink(LEGACY_LOW_POWER_MARKER);
    }
    FILE *fp = fopen(SLEEP_MARKER, "r");
    if (!fp) return;
    int saved = 0, spid = 0, lpid = 0;
    int n = fscanf(fp, "%d %d %d", &saved, &spid, &lpid);
    fclose(fp);
    if (n >= 1 && saved > 0) {
        if (write_sysfs_int(CPUFREQ_MAX_PATH, saved) == 0)
            log_msg("recover: sleep mode restore cpu max_freq=%d", saved);
    }
    if (n >= 2 && spid > 0 && pid_is_state_stopped(spid, "sair_main")) {
        kill(spid, SIGCONT);
        log_msg("recover: resumed sair pid=%d", spid);
    }
    if (n >= 3 && lpid > 0 && pid_is_state_stopped(lpid, "launcher")) {
        kill(lpid, SIGCONT);
        log_msg("recover: resumed launcher pid=%d", lpid);
    }
    unlink(SLEEP_MARKER);
}

/* 2026-12-28: non-freezing SLEEP: keep sair/launcher/audio_service running,
 * do not change CPU max_freq; only screen/key LED off to avoid long-SLEEP
 * audio loopback/kernel memory leak and unstable resume. */
static int sleep_mode_enter(int force)
{
    if (g_sleep_active) return 0;
    if (!g_cfg.sleep_mode && !force) return -1;
    set_key_backlight(0);
    if (lights_led_master_enabled()) set_top_led(0);
    g_sleep_active = 1;
    g_sleep_wd_refresh_ms = mono_ms();
    g_all_wd_refresh_ms = g_sleep_wd_refresh_ms;
    log_msg("enter SLEEP (screen off idle, non-freezing, pct=%d critical=%d)",
            g_pwr_pct, g_pwr_critical);
    return 0;
}

static void sleep_mode_leave(const char *reason)
{
    if (!g_sleep_active) return;
    if (lights_led_master_enabled()) set_top_led(1);
    log_msg("leave SLEEP (%s, non-freezing)", reason ? reason : "wake");
    g_sleep_active = 0;
    unlink(SLEEP_MARKER);
}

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
    if (!g_in_have_touch && g_in_count < 2) {
        if (probe_event_path("goodix-ts", path, sizeof(path)) != 0)
            strcpy(path, "/dev/input/event2");
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            if (g_in_grabbed) ioctl(fd, EVIOCGRAB, 1);
            g_in_fds[g_in_count++] = fd;
            g_in_have_touch = 1;
            snprintf(g_touch_path, sizeof(g_touch_path), "%s", path);
        }
    }
    if (!g_in_have_power && g_in_count < 2) {
        if (probe_event_path("atc260x_onoff", path, sizeof(path)) != 0)
            strcpy(path, "/dev/input/event0");
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            if (g_in_grabbed) ioctl(fd, EVIOCGRAB, 1);
            g_in_fds[g_in_count++] = fd;
            g_in_have_power = 1;
        }
    }
}

static void grab_inputs(int on)
{
    if (g_in_count <= 0) return;
    /* 2026-12-17: 同一 fd 重复 EVIOCGRAB 会返回 EBUSY(自身已抓取), 幂等跳过避免日志噪声 */
    if (on && g_in_grabbed) return;
    if (!on && !g_in_grabbed) return;
    for (int i = 0; i < g_in_count; i++) {
        int r = ioctl(g_in_fds[i], EVIOCGRAB, on ? 1 : 0);
        if (on && r != 0) log_msg("EVIOCGRAB fd=%d failed: %s", g_in_fds[i], strerror(errno));
    }
    g_in_grabbed = on ? 1 : 0;
}

/* Synthesize HOME key via goodix evdev: after leaving clock, first HOME exits system
 * screensaver, second HOME exits launcher idle eyes animation back to desktop menu. */
static void inject_goodix_key(int code, int hold_ms)
{
    char path[64];
    if (g_touch_path[0]) snprintf(path, sizeof(path), "%s", g_touch_path);
    else if (probe_event_path("goodix-ts", path, sizeof(path)) != 0) strcpy(path, "/dev/input/event2");
    int fd = open(path, O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        log_msg("inject key %d open %s failed: %s", code, path, strerror(errno));
        return;
    }
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_KEY; ev.code = code; ev.value = 1;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_SYN; ev.code = SYN_REPORT; ev.value = 0;
    write(fd, &ev, sizeof(ev));
    msleep(hold_ms);
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_KEY; ev.code = code; ev.value = 0;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_SYN; ev.code = SYN_REPORT; ev.value = 0;
    write(fd, &ev, sizeof(ev));
    close(fd);
}

static void inject_home_key(int hold_ms)
{
    inject_goodix_key(GOODIX_KEY_HOME, hold_ms);
}

/* Send HOME directly to launcher's /gui_key_fifo mqueue instead of evdev, so
 * msg_server does not play an extra key tone or route the key through sair. */
static int inject_home_key_quiet(int hold_ms)
{
    mqd_t q = mq_open("/gui_key_fifo", O_WRONLY | O_NONBLOCK);
    if (q == (mqd_t)-1) return -1;
    struct { int r0; int code; unsigned int flags; int r3; } m;
    memset(&m, 0, sizeof(m));
    m.code = GOODIX_KEY_HOME;
    m.flags = 0x20000000u; /* key down */
    if (mq_send(q, (const char *)&m, 16, 0) != 0) {
        mq_close(q);
        return -1;
    }
    msleep(hold_ms);
    memset(&m, 0, sizeof(m));
    m.code = GOODIX_KEY_HOME;
    m.flags = 0x4000000u; /* short key up */
    if (mq_send(q, (const char *)&m, 16, 0) != 0) {
        mq_close(q);
        return -1;
    }
    mq_close(q);
    return 0;
}

static int msg_server_send_cmd(int cmd)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, "/tmp/service/msg_server", sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    struct { int cmd; int seq; int client_fd; int payload_size; } h;
    h.cmd = cmd; h.seq = 0; h.client_fd = 0; h.payload_size = 0;
    ssize_t n = write(fd, &h, sizeof(h));
    close(fd);
    return n == (ssize_t)sizeof(h) ? 0 : -1;
}



static void touch_check_left_swipe(uint64_t now_ms)
{
    if (g_touch_start_x >= 0 && g_touch_start_y >= 0) {
        int dx = g_touch_x - g_touch_start_x;
        int dy = g_touch_y - g_touch_start_y;
        int adx = abs(dx), ady = abs(dy);
        uint64_t dur = now_ms - g_touch_start_ms;
        /* 滑动判定：位移足够且方向明确，避免斜向/短距离误触发；慢速拖动不算滑动 */
        int fast_enough = (dur <= 900);
        int horiz = fast_enough && adx >= 110 && ady <= 65 && adx >= ady * 2;
        int vert = fast_enough && ady >= 110 && adx <= 65 && ady >= adx * 2;
        if (g_touch_start_x <= 48 && dx >= 130 && ady <= 65 &&
            dur <= 900 && g_abs_fired) {
            g_swipe_clock_ready = 1;
            log_msg("left swipe detected: start=(%d,%d) end=(%d,%d) dx=%d dy=%d dur=%llums",
                    g_touch_start_x, g_touch_start_y, g_touch_x, g_touch_y, dx, dy,
                    (unsigned long long)dur);
        }
        if (g_state == ST_HOME && horiz && !g_home_drag_active) {
            g_home_swipe_dir = (dx < 0) ? 1 : -1;
            g_home_swipe_vert = 0;
            log_msg("home swipe dx=%d dy=%d dur=%llums -> dir=%d",
                    dx, dy, (unsigned long long)dur, g_home_swipe_dir);
        }
        if (g_state == ST_CLOCK && horiz) {
            g_clock_swipe_dir = (dx < 0) ? 1 : -1;
            log_msg("clock swipe dx=%d dy=%d dur=%llums -> dir=%d",
                    dx, dy, (unsigned long long)dur, g_clock_swipe_dir);
        }
        if (g_state == ST_ALARM && horiz) {
            g_alarm_swipe_dir = (dx < 0) ? 1 : -1;
            log_msg("alarm swipe dx=%d dy=%d dur=%llums -> dir=%d",
                    dx, dy, (unsigned long long)dur, g_alarm_swipe_dir);
        }
        if (g_state == ST_CALC && horiz && dx > 0) {
            g_calc_swipe_back = 1;
            log_msg("calc swipe back dx=%d dy=%d dur=%llums", dx, dy, (unsigned long long)dur);
        }
        if (g_state == ST_RADIO && g_radio_drag_active) {
            /* 右侧列表拖拽滚动已由主循环逐帧处理，不再触发翻页/返回手势 */
        } else if (g_state == ST_RADIO) {
            int in_list = (g_touch_start_x >= 404 && g_touch_start_y >= 90);
            if (in_list && horiz) {
                /* 右侧列表左右滑动：切换分类 */
                g_radio_swipe_dir = (dx < 0) ? 1 : -1;
                g_radio_swipe_from_list = 1;
                g_radio_swipe_vert = 0;
                log_msg("radio swipe horiz dx=%d dy=%d dur=%llums -> page %s",
                        dx, dy, (unsigned long long)dur, g_radio_swipe_dir > 0 ? "next" : "prev");
            } else if (in_list && vert) {
                /* 右侧列表上下滑动：滚动电台列表（不是翻页） */
                g_radio_swipe_dir = (dy < 0) ? 1 : -1; /* 上滑向下滚，下滑向上滚 */
                g_radio_swipe_from_list = 1;
                g_radio_swipe_vert = 1;
                log_msg("radio swipe vert dx=%d dy=%d dur=%llums -> scroll %s",
                        dx, dy, (unsigned long long)dur, g_radio_swipe_dir > 0 ? "down" : "up");
            } else if (horiz && dx > 0) {
                /* 左侧区域右滑保留为返回桌面；左滑不再误翻页 */
                g_radio_swipe_dir = -1;
                g_radio_swipe_from_list = 0;
                g_radio_swipe_vert = 0;
                log_msg("radio swipe right dx=%d dy=%d dur=%llums -> back",
                        dx, dy, (unsigned long long)dur);
            }
        }
        if (g_state == ST_MUSIC && horiz && dx > 0) {
            g_music_swipe_back = 1;
            log_msg("music swipe right dx=%d dy=%d dur=%llums -> back",
                    dx, dy, (unsigned long long)dur);
        }
    }
    g_touch_start_x = -1;
    g_touch_start_y = -1;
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
                if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_MT_POSITION_Y ||
                    ev.code == ABS_MT_TRACKING_ID || ev.code == ABS_MT_TOUCH_MAJOR) {
                    got = 1;
                }
                if (ev.code == ABS_MT_TRACKING_ID) {
                    if (ev.value >= 0) {
                        g_abs_active = 1;
                        g_abs_fired = 0;
                        g_abs_have_xy = 0;
                        g_abs_have_x = 0;
                        g_abs_have_y = 0;
                        g_touch_moved = 0;
                        g_abs_tap_ready = 0;
                        g_tap_pending = 0;
                        g_touch_start_x = -1;
                        g_touch_start_y = -1;
                        g_touch_start_ms = mono_ms();
                    } else {
                        touch_check_left_swipe(mono_ms());
                        if (g_touch_down && !g_abs_fired) {
                            uint64_t dur = mono_ms() - g_touch_down_ms;
                            if (dur < 2500) {
                                g_tap_pending = 1;
                                g_tap_x = g_touch_x;
                                g_tap_y = g_touch_y;
                            }
                        }
                        g_touch_down = 0;
                        g_abs_active = 0;
                        g_abs_fired = 0;
                        g_abs_have_xy = 0;
        g_abs_have_x = 0;
        g_abs_have_y = 0;
                    }
                } else if (ev.code == ABS_MT_POSITION_X) {
                    g_touch_abs_ms = mono_ms();
                    g_abs_tap_armed = 1;
                    if (!g_abs_active) { g_abs_active = 1; g_abs_fired = 0; g_abs_have_x = 0; g_abs_have_y = 0; g_touch_start_x = -1; g_touch_start_y = -1; g_touch_start_ms = mono_ms(); }
                    int first_x = !g_abs_have_x;
                    g_abs_have_x = 1;
                    g_abs_have_xy = (g_abs_have_x && g_abs_have_y);
                    g_touch_x = ev.value;
                    if (g_touch_x < 0) g_touch_x = 0;
                    if (g_touch_x > LS_W - 1) g_touch_x = LS_W - 1;
                    if (first_x && g_touch_start_x < 0) { g_touch_start_x = g_touch_x; g_touch_start_ms = mono_ms(); }
                    if (!g_touch_moved && g_touch_start_x >= 0 && g_touch_start_y >= 0 &&
                        (abs(g_touch_x - g_touch_start_x) > 24 || abs(g_touch_y - g_touch_start_y) > 24)) {
                        g_touch_moved = 1;
                        g_abs_tap_ready = 0;
                        g_tap_pending = 0;
                        g_abs_fired = 1;
                    }
                } else if (ev.code == ABS_MT_POSITION_Y) {
                    g_touch_abs_ms = mono_ms();
                    g_abs_tap_armed = 1;
                    if (!g_abs_active) { g_abs_active = 1; g_abs_fired = 0; g_abs_have_x = 0; g_abs_have_y = 0; g_touch_start_x = -1; g_touch_start_y = -1; g_touch_start_ms = mono_ms(); }
                    int first_y = !g_abs_have_y;
                    g_abs_have_y = 1;
                    g_abs_have_xy = (g_abs_have_x && g_abs_have_y);
                    g_touch_y = ev.value;
                    if (g_touch_y < 0) g_touch_y = 0;
                    if (g_touch_y > LS_H - 1) g_touch_y = LS_H - 1;
                    if (first_y && g_touch_start_y < 0) g_touch_start_y = g_touch_y;
                    if (!g_touch_moved && g_touch_start_x >= 0 && g_touch_start_y >= 0 &&
                        (abs(g_touch_x - g_touch_start_x) > 24 || abs(g_touch_y - g_touch_start_y) > 24)) {
                        g_touch_moved = 1;
                        g_abs_tap_ready = 0;
                        g_tap_pending = 0;
                        g_abs_fired = 1;
                    }
                } else if (ev.code == ABS_MT_TOUCH_MAJOR && ev.value == 0 && g_abs_active) {
                    touch_check_left_swipe(mono_ms());
                    if (g_touch_down && !g_abs_fired) {
                        uint64_t dur = mono_ms() - g_touch_down_ms;
                        if (dur < 2500) {
                            g_tap_pending = 1;
                            g_tap_x = g_touch_x;
                            g_tap_y = g_touch_y;
                        }
                    }
                    g_touch_down = 0;
                    g_abs_active = 0;
                    g_abs_fired = 0;
                    g_abs_have_xy = 0;
        g_abs_have_x = 0;
        g_abs_have_y = 0;
                    got = 1;
                }
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                if (g_abs_active && g_abs_have_xy && !g_abs_fired) {
                    g_abs_fired = 1;
                    g_abs_tap_ready = 1;
                    g_abs_tap_x = g_touch_x;
                    g_abs_tap_y = g_touch_y;
                    g_abs_have_xy = 0;
        g_abs_have_x = 0;
        g_abs_have_y = 0;
                }
            } else if (ev.type == EV_KEY) {
                if (ev.code == BTN_TOUCH) {
                    if (ev.value == 1) {
                        g_touch_down = 1;
                        g_touch_down_ms = mono_ms();
                        if (!g_abs_active) { g_abs_active = 1; g_abs_fired = 0; g_abs_have_xy = 0; g_touch_moved = 0; g_abs_tap_ready = 0; g_tap_pending = 0;
        g_abs_have_x = 0;
        g_abs_have_y = 0; }
                        got = 1;
                    } else if (ev.value == 0) {
                        touch_check_left_swipe(mono_ms());
                        if (g_touch_down && !g_abs_fired) {
                            uint64_t dur = mono_ms() - g_touch_down_ms;
                            if (dur < 2500) {
                                g_tap_pending = 1;
                                g_tap_x = g_touch_x;
                                g_tap_y = g_touch_y;
                            }
                        }
                        g_touch_down = 0;
                        g_abs_active = 0;
                        g_abs_fired = 0;
                        g_abs_have_xy = 0;
        g_abs_have_x = 0;
        g_abs_have_y = 0;
                        got = 1;
                    }
                } else if (ev.code == 116) {
                    /* KEY_POWER 开关键：按下只计时，短按在抬起时按原逻辑触发，长按呼出电源菜单 */
                    got = 1;
                    if (ev.value == 1) {
                        g_power_key_down = 1;
                        g_power_key_down_ms = mono_ms();
                        g_power_key_long_fired = 0;
                    } else if (ev.value == 0) {
                        if (g_power_key_down) {
                            uint64_t held = mono_ms() - g_power_key_down_ms;
                            g_power_key_down = 0;
                            if (!g_power_key_long_fired && held < 900) {
                                g_key_input = 1;
                                g_last_key_code = ev.code;
                            }
                            g_power_key_long_fired = 0;
                        }
                    }
                } else if (ev.value == 1) {
                    got = 1;
                    g_key_input = 1;
                    g_last_key_code = ev.code;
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

/* 显式把可见页切回 page0：原厂 launcher 会在空闲/休眠时把 pan 切到黑页(page1)，
 * 只恢复帧缓冲或只开背光仍会看到黑屏。 */
static void fb_write_pan_page(int idx)
{
    const char *val = (idx & 1) ? "0,800" : "0,0";
    int fd = open(FB_PAN_PATH, O_WRONLY);
    if (fd < 0) {
        log_msg("open %s failed: %s", FB_PAN_PATH, strerror(errno));
        return;
    }
    if (write(fd, val, strlen(val)) != (ssize_t)strlen(val))
        log_msg("write %s failed: %s", FB_PAN_PATH, strerror(errno));
    close(fd);
}

static void fb_show_page0(void)
{
    fb_write_pan_page(0);
}

/* 读取当前 fb pan 指向的可见页 (0 或 1)，失败返回 -1 */
static int fb_read_pan_page(void)
{
    int fd = open(FB_PAN_PATH, O_RDONLY);
    if (fd < 0) return -1;
    char buf[64] = {0};
    int n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    char *comma = strchr(buf, ',');
    if (!comma) return -1;
    int y = atoi(comma + 1);
    return (y >= FB_H) ? 1 : 0;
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

static inline void blend_mask_scaled(const uint8_t *mask, int aw, int ah,
                                     int dx, int dy, int dw, int dh,
                                     uint16_t color, int scale)
{
    if (!g_page || !mask || aw <= 0 || ah <= 0 || dw <= 0 || dh <= 0) return;
    int cr = ((color >> 11) & 0x1F) * 255 / 31;
    int cg = ((color >> 5) & 0x3F) * 255 / 63;
    int cb = (color & 0x1F) * 255 / 31;
    for (int y = 0; y < dh; y++) {
        int py = dy + y;
        if (py < 0 || py >= LS_H) continue;
        int sy = y * ah / dh;
        const uint8_t *mrow = mask + (size_t)sy * aw;
        int col = FB_W - 1 - py;
        for (int x = 0; x < dw; x++) {
            int px = dx + x;
            if (px < 0 || px >= LS_W) continue;
            int a = mrow[x * aw / dw];
            if (!a) continue;
            if (scale != 255) a = a * scale / 255;
            if (!a) continue;
            uint16_t *dst = &g_page[px * FB_W + col];
            uint16_t d = *dst;
            int dr = ((d >> 11) & 0x1F) * 255 / 31;
            int dg = ((d >> 5) & 0x3F) * 255 / 63;
            int db = (d & 0x1F) * 255 / 31;
            int ia = 255 - a;
            *dst = RGB565((dr * ia + cr * a) / 255,
                          (dg * ia + cg * a) / 255,
                          (db * ia + cb * a) / 255);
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

/* ---------------- 多主题图形辅助 ---------------- */
static const int16_t g_sin_tab[65] = {
    0, 98, 195, 290, 383, 471, 556, 634, 707, 773, 831, 882, 924, 957, 981, 995,
    1000, 995, 981, 957, 924, 882, 831, 773, 707, 634, 556, 471, 383, 290, 195, 98,
    0, -98, -195, -290, -383, -471, -556, -634, -707, -773, -831, -882, -924, -957, -981, -995,
    -1000, -995, -981, -957, -924, -882, -831, -773, -707, -634, -556, -471, -383, -290, -195, -98, 0
};

static inline int isin_turn(int phase)
{
    phase &= 63;
    return g_sin_tab[phase];
}

static inline uint16_t rgb_mix565(uint16_t a, uint16_t b, int t)
{
    if (t <= 0) return a;
    if (t >= 255) return b;
    int ar = ((a >> 11) & 31) * 255 / 31, ag = ((a >> 5) & 63) * 255 / 63, ab = (a & 31) * 255 / 31;
    int br = ((b >> 11) & 31) * 255 / 31, bg = ((b >> 5) & 63) * 255 / 63, bb = (b & 31) * 255 / 31;
    int ia = 255 - t;
    return RGB565((ar * ia + br * t) / 255, (ag * ia + bg * t) / 255, (ab * ia + bb * t) / 255);
}

static int g_ls_clip_on = 0;
static int g_ls_clip_x0 = 0, g_ls_clip_y0 = 0, g_ls_clip_x1 = 0, g_ls_clip_y1 = 0;

static inline int ls_px_clipped(int x, int y)
{
    return g_ls_clip_on && (x < g_ls_clip_x0 || x >= g_ls_clip_x1 || y < g_ls_clip_y0 || y >= g_ls_clip_y1);
}

static inline void put_ls_px(int x, int y, uint16_t c)
{
    if (ls_px_clipped(x, y)) return;
    if ((unsigned)x < (unsigned)LS_W && (unsigned)y < (unsigned)LS_H)
        g_page[x * FB_W + (FB_W - 1 - y)] = c;
}

static inline void blend_ls_px(int x, int y, uint16_t c, int alpha)
{
    if (ls_px_clipped(x, y)) return;
    if ((unsigned)x >= (unsigned)LS_W || (unsigned)y >= (unsigned)LS_H || alpha <= 0) return;
    if (alpha > 255) alpha = 255;
    uint16_t *d = &g_page[x * FB_W + (FB_W - 1 - y)];
    if (alpha == 255) { *d = c; return; }
    int dr = ((*d >> 11) & 31) * 255 / 31, dg = ((*d >> 5) & 63) * 255 / 63, db = (*d & 31) * 255 / 31;
    int cr = ((c >> 11) & 31) * 255 / 31, cg = ((c >> 5) & 63) * 255 / 63, cb = (c & 31) * 255 / 31;
    int ia = 255 - alpha;
    *d = RGB565((dr * ia + cr * alpha) / 255, (dg * ia + cg * alpha) / 255, (db * ia + cb * alpha) / 255);
}

static void fill_vertical(uint16_t top, uint16_t bottom)
{
    uint16_t rows[LS_H];
    for (int y = 0; y < LS_H; y++)
        rows[y] = rgb_mix565(top, bottom, y * 255 / (LS_H - 1));
    for (int x = 0; x < LS_W; x++) {
        uint16_t *p = &g_page[x * FB_W + (FB_W - 1)];
        for (int y = 0; y < LS_H; y++)
            p[-y] = rows[y];
    }
}

static int in_round_rect(int px, int py, int x, int y, int w, int h, int r)
{
    if (px < x || py < y || px >= x + w || py >= y + h) return 0;
    if (r <= 0) return 1;
    int qx = 0, qy = 0;
    if (px < x + r) qx = x + r - 1 - px;
    else if (px >= x + w - r) qx = px - (x + w - r);
    if (py < y + r) qy = y + r - 1 - py;
    else if (py >= y + h - r) qy = py - (y + h - r);
    return qx * qx + qy * qy <= r * r;
}

static void fill_round_rect(int x, int y, int w, int h, int r, uint16_t col)
{
    for (int py = y; py < y + h; py++)
        for (int px = x; px < x + w; px++)
            if (in_round_rect(px, py, x, y, w, h, r))
                put_ls_px(px, py, col);
}

static void fill_circle(int cx, int cy, int r, uint16_t col)
{
    for (int py = cy - r; py <= cy + r; py++)
        for (int px = cx - r; px <= cx + r; px++) {
            int dx = px - cx, dy = py - cy;
            if (dx * dx + dy * dy <= r * r) put_ls_px(px, py, col);
        }
}

static void draw_line_px(int x0, int y0, int x1, int y1, int thick, uint16_t col)
{
    int dx = x1 - x0, dy = y1 - y0;
    int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    int err = (dx > dy ? dx : -dy) / 2;
    int half = thick / 2;
    while (1) {
        for (int oy = -half; oy <= half; oy++)
            for (int ox = -half; ox <= half; ox++)
                put_ls_px(x0 + ox, y0 + oy, col);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err;
        if (e2 > -dx) { err -= dy; x0 += sx; }
        if (e2 < dy) { err += dx; y0 += sy; }
    }
}

static void fill_ellipse(int cx, int cy, int rx, int ry, uint16_t col)
{
    if (rx <= 0 || ry <= 0) return;
    long rx2 = (long)rx * rx, ry2 = (long)ry * ry;
    for (int dy = -ry; dy <= ry; dy++) {
        for (int dx = -rx; dx <= rx; dx++) {
            if ((long)dx * dx * ry2 + (long)dy * dy * rx2 <= rx2 * ry2)
                put_ls_px(cx + dx, cy + dy, col);
        }
    }
}

static long tri_edge(int ax, int ay, int bx, int by, int px, int py)
{
    return (long)(bx - ax) * (py - ay) - (long)(by - ay) * (px - ax);
}

static void fill_triangle(int x0, int y0, int x1, int y1, int x2, int y2, uint16_t col)
{
    int minx = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
    int maxx = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
    int miny = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
    int maxy = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);
    long area = tri_edge(x0, y0, x1, y1, x2, y2);
    if (area == 0) return;
    for (int py = miny; py <= maxy; py++) {
        for (int px = minx; px <= maxx; px++) {
            long s1 = tri_edge(x0, y0, x1, y1, px, py);
            long s2 = tri_edge(x1, y1, x2, y2, px, py);
            long s3 = tri_edge(x2, y2, x0, y0, px, py);
            if (area > 0 ? (s1 >= 0 && s2 >= 0 && s3 >= 0)
                         : (s1 <= 0 && s2 <= 0 && s3 <= 0))
                put_ls_px(px, py, col);
        }
    }
}

static void draw_circle_ring(int cx, int cy, int r, uint16_t col, int alpha)
{
    if (r <= 0) { blend_ls_px(cx, cy, col, alpha); return; }
    int inner = (r - 1) * (r - 1);
    int outer = r * r;
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 >= inner && d2 <= outer) blend_ls_px(cx + dx, cy + dy, col, alpha);
        }
    }
}

static void draw_dash_cloud(int cx, int cy, int r, uint16_t col)
{
    fill_circle(cx - r * 45 / 100, cy - r * 20 / 100, r * 40 / 100, col);
    fill_circle(cx + r * 12 / 100, cy - r * 42 / 100, r * 48 / 100, col);
    fill_circle(cx + r * 55 / 100, cy - r * 8 / 100, r * 36 / 100, col);
    fill_round_rect(cx - r * 82 / 100, cy - r * 18 / 100, r * 148 / 100, r * 56 / 100, r * 28 / 100, col);
}

static void draw_dash_sun(int cx, int cy, int r, uint16_t col)
{
    fill_circle(cx, cy, r * 46 / 100, col);
    static const int dx[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
    static const int dy[8] = { -1, -1, 0, 1, 1, 1, 0, -1 };
    for (int i = 0; i < 8; i++) {
        int x0 = cx + dx[i] * r * 68 / 100, y0 = cy + dy[i] * r * 68 / 100;
        int x1 = cx + dx[i] * r * 95 / 100, y1 = cy + dy[i] * r * 95 / 100;
        draw_line_px(x0, y0, x1, y1, 3, col);
    }
}

static void draw_weather_icon(int cx, int cy, int r, const char *icon)
{
    uint16_t amber = RGB565(255, 198, 72);
    uint16_t cloud = RGB565(224, 238, 252);
    uint16_t cardbg = RGB565(11, 24, 44);
    uint16_t rain = RGB565(96, 190, 255);
    uint16_t bolt = RGB565(255, 225, 90);
    if (!icon) icon = "cloud";
    if (!strcmp(icon, "sun")) {
        draw_dash_sun(cx, cy, r, amber);
    } else if (!strcmp(icon, "moon")) {
        fill_circle(cx, cy, r * 55 / 100, amber);
        fill_circle(cx + r * 24 / 100, cy - r * 14 / 100, r * 45 / 100, cardbg);
    } else if (!strcmp(icon, "partly")) {
        draw_dash_sun(cx + r * 25 / 100, cy - r * 25 / 100, r * 62 / 100, amber);
        draw_dash_cloud(cx - r * 10 / 100, cy + r * 12 / 100, r * 78 / 100, cloud);
    } else if (!strcmp(icon, "rain")) {
        draw_dash_cloud(cx, cy - r * 10 / 100, r * 82 / 100, cloud);
        for (int i = -1; i <= 1; i++)
            draw_line_px(cx + i * r * 34 / 100, cy + r * 42 / 100,
                         cx + i * r * 34 / 100 - r * 12 / 100, cy + r * 78 / 100, 3, rain);
    } else if (!strcmp(icon, "storm")) {
        draw_dash_cloud(cx, cy - r * 10 / 100, r * 82 / 100, cloud);
        draw_line_px(cx + r * 8 / 100, cy + r * 30 / 100, cx - r * 10 / 100, cy + r * 56 / 100, 3, bolt);
        draw_line_px(cx - r * 10 / 100, cy + r * 56 / 100, cx + r * 10 / 100, cy + r * 56 / 100, 3, bolt);
        draw_line_px(cx + r * 10 / 100, cy + r * 56 / 100, cx - r * 2 / 100, cy + r * 84 / 100, 3, bolt);
    } else if (!strcmp(icon, "snow")) {
        draw_dash_cloud(cx, cy - r * 10 / 100, r * 82 / 100, cloud);
        fill_circle(cx - r * 30 / 100, cy + r * 56 / 100, 3, cloud);
        fill_circle(cx + r * 4 / 100, cy + r * 72 / 100, 3, cloud);
        fill_circle(cx + r * 34 / 100, cy + r * 50 / 100, 3, cloud);
    } else if (!strcmp(icon, "fog")) {
        draw_dash_cloud(cx, cy - r * 18 / 100, r * 78 / 100, cloud);
        draw_line_px(cx - r * 72 / 100, cy + r * 48 / 100, cx + r * 64 / 100, cy + r * 48 / 100, 3, cloud);
        draw_line_px(cx - r * 52 / 100, cy + r * 70 / 100, cx + r * 76 / 100, cy + r * 70 / 100, 3, cloud);
    } else if (!strcmp(icon, "wind")) {
        draw_line_px(cx - r * 75 / 100, cy - r * 12 / 100, cx + r * 48 / 100, cy - r * 12 / 100, 3, cloud);
        draw_line_px(cx - r * 55 / 100, cy + r * 18 / 100, cx + r * 72 / 100, cy + r * 18 / 100, 3, cloud);
        draw_line_px(cx - r * 70 / 100, cy + r * 48 / 100, cx + r * 32 / 100, cy + r * 48 / 100, 3, cloud);
    } else {
        draw_dash_cloud(cx, cy, r * 82 / 100, cloud);
    }
}

static void draw_stars(uint32_t seed, int count, uint16_t col)
{
    for (int i = 0; i < count; i++) {
        seed = seed * 1664525u + 1013904223u;
        int x = (int)((seed >> 16) % LS_W);
        seed = seed * 1664525u + 1013904223u;
        int y = (int)((seed >> 16) % (LS_H - 40));
        int b = 70 + (int)((seed >> 8) % 170);
        blend_ls_px(x, y, col, b);
        if (b > 205) {
            blend_ls_px(x + 1, y, col, b / 3);
            blend_ls_px(x - 1, y, col, b / 3);
            blend_ls_px(x, y + 1, col, b / 3);
            blend_ls_px(x, y - 1, col, b / 3);
        }
    }
}

static void draw_bg_forest(void)
{
    /* 背景以 1/2 分辨率内嵌（240x400 RGB565，节省 576KB 空间），显示时 2x 放大回 480x800 页 */
    const uint16_t *src = (const uint16_t *)(g_assets + ASSET_BG_OFF);
    uint16_t *dst = (uint16_t *)g_page;
    for (int y = 0; y < FB_H; y++) {
        const uint16_t *srow = src + (y >> 1) * ASSET_BG_W;
        uint16_t *drow = dst + y * FB_W;
        for (int x = 0; x < ASSET_BG_W; x++) {
            uint16_t c = srow[x];
            drow[x * 2] = c;
            drow[x * 2 + 1] = c;
        }
    }
}

static void draw_ribbon(int baseY, int amp, int cycles, int phase0, int thick,
                        uint16_t col, int maxA, int amp2, int cycles2)
{
    for (int x = 0; x < LS_W; x++) {
        int p1 = phase0 + (x * cycles * 64) / LS_W;
        int p2 = phase0 * 2 + (x * cycles2 * 64) / LS_W + 17;
        int yc = baseY + (isin_turn(p1) * amp + isin_turn(p2) * amp2) / 1000;
        int fade = 255;
        if (x < 90) fade = x * 255 / 90;
        else if (x > LS_W - 90) fade = (LS_W - x) * 255 / 90;
        if (fade < 0) fade = 0;
        for (int dy = -thick; dy <= thick; dy++) {
            int y = yc + dy;
            if ((unsigned)y >= (unsigned)LS_H) continue;
            int d = dy < 0 ? -dy : dy;
            int t = thick - d;
            int inten = t * t * maxA / (thick * thick);
            blend_ls_px(x, y, col, inten * fade / 255);
        }
    }
}

static void draw_bg_aurora(void)
{
    fill_vertical(RGB565(2, 6, 20), RGB565(3, 24, 28));
    draw_stars(0x0a0b0c0du, 120, RGB565(200, 230, 255));
    draw_ribbon(138, 48, 1, 0, 96, RGB565(40, 230, 150), 98, 18, 2);
    draw_ribbon(178, 38, 1, 22, 82, RGB565(40, 190, 255), 72, 14, 2);
    draw_ribbon(112, 28, 1, 45, 70, RGB565(145, 90, 255), 56, 12, 3);

    /* 底部远山剪影 */
    for (int x = 0; x < LS_W; x++) {
        int hy = 440 + (isin_turn((x * 48) / LS_W) * 16 + isin_turn((x * 104) / LS_W + 13) * 8) / 1000;
        for (int y = hy; y < LS_H; y++) put_ls_px(x, y, RGB565(2, 14, 14));
    }
}

static void draw_bg_gradient(void)
{
    fill_vertical(RGB565(8, 9, 34), RGB565(5, 5, 16));
    /* 蓝紫中心柔光 */
    for (int y = 0; y < LS_H; y++) {
        int dy = (y - 240) * 3;
        int ady = dy < 0 ? -dy : dy;
        for (int x = 0; x < LS_W; x++) {
            int dx = (x - 400) * 2;
            int adx = dx < 0 ? -dx : dx;
            int d = adx + ady;
            if (d < 520) {
                int a = (520 - d) * 105 / 520;
                blend_ls_px(x, y, RGB565(30, 28, 108), a);
            }
        }
    }
}

static void draw_bg_neon(void)
{
    /* 霓虹夜色：深紫黑底 + 洋红/青蓝双色霓虹光晕 */
    fill_vertical(RGB565(15, 5, 34), RGB565(4, 2, 12));
    for (int y = 0; y < LS_H; y++) {
        int dy = (y - 238) * 3;
        int ady = dy < 0 ? -dy : dy;
        for (int x = 0; x < LS_W; x++) {
            int dx = (x - 400) * 2;
            int adx = dx < 0 ? -dx : dx;
            int d = adx + ady;
            if (d < 540) {
                int a = (540 - d) * 118 / 540;
                blend_ls_px(x, y, RGB565(128, 20, 156), a);
            }
            int d2 = adx / 2 + (y - 470 < 0 ? 470 - y : y - 470) * 3;
            if (d2 < 380) {
                int a = (380 - d2) * 62 / 380;
                blend_ls_px(x, y, RGB565(18, 120, 180), a);
            }
        }
    }
}

static void draw_bg_smart(void)
{
    /* 智能手表渐变表盘：深蓝黑科技底板 + 细网格 + 中央蓝紫柔光 */
    fill_vertical(RGB565(5, 10, 24), RGB565(2, 4, 12));
    for (int y = 20; y < LS_H; y += 40)
        for (int x = 0; x < LS_W; x++)
            blend_ls_px(x, y, RGB565(42, 92, 152), 24);
    for (int x = 20; x < LS_W; x += 40)
        for (int y = 0; y < LS_H; y++)
            blend_ls_px(x, y, RGB565(42, 92, 152), 20);
    for (int y = 90; y < 400; y++) {
        int dy = (y - 258) * 2;
        int ady = dy < 0 ? -dy : dy;
        for (int x = 40; x < 760; x++) {
            int dx = x - 400;
            int adx = dx < 0 ? -dx : dx;
            int d = adx + ady;
            if (d < 360) {
                int a = (360 - d) * 86 / 360;
                blend_ls_px(x, y, RGB565(36, 52, 150), a);
            }
        }
    }
}

static void draw_bg_dash(void)
{
    fill_vertical(RGB565(8, 14, 34), RGB565(3, 6, 16));
    for (int y = 20; y < LS_H; y += 40)
        for (int x = 0; x < LS_W; x++)
            blend_ls_px(x, y, RGB565(36, 76, 130), 16);
    for (int x = 20; x < LS_W; x += 40)
        for (int y = 0; y < LS_H; y++)
            blend_ls_px(x, y, RGB565(36, 76, 130), 14);
    for (int y = 0; y < 270; y++) {
        int dy = (y - 130) * 3;
        int ady = dy < 0 ? -dy : dy;
        for (int x = 0; x < LS_W; x++) {
            int dx = (x - 400) * 2;
            int adx = dx < 0 ? -dx : dx;
            int d = adx + ady;
            if (d < 420) {
                int a = (420 - d) * 58 / 420;
                blend_ls_px(x, y, RGB565(30, 86, 160), a);
            }
        }
    }
}

static void draw_bg_pixel(void)
{
    memset(g_page, 0, PAGE_BYTES);
}

static void draw_bg_eink(void)
{
    /* 电子墨水纸面：暖灰白底 + 细微纸纹颗粒 */
    fill_vertical(RGB565(238, 236, 228), RGB565(223, 221, 212));
    uint32_t seed = 0x51a7c3d1u;
    for (int i = 0; i < 5200; i++) {
        seed = seed * 1664525u + 1013904223u;
        int x = (int)((seed >> 16) % LS_W);
        seed = seed * 1664525u + 1013904223u;
        int y = (int)((seed >> 16) % LS_H);
        seed = seed * 1664525u + 1013904223u;
        int b = 18 + (int)((seed >> 8) % 34);
        blend_ls_px(x, y, RGB565(96, 94, 84), b);
    }
}

static void draw_bg_flip(void)
{
    /* 翻页钟深色底板：深蓝黑渐变 + 卡片后方柔光 */
    fill_vertical(RGB565(14, 20, 38), RGB565(4, 6, 14));
    for (int y = 60; y < 360; y++) {
        int dy = (y - 208) * 3;
        int ady = dy < 0 ? -dy : dy;
        for (int x = 100; x < 700; x++) {
            int dx = (x - 400);
            int adx = dx < 0 ? -dx : dx;
            int d = adx + ady;
            if (d < 360) {
                int a = (360 - d) * 46 / 360;
                blend_ls_px(x, y, RGB565(58, 138, 196), a);
            }
        }
    }
}

/* ---------------- 电子鱼缸待机时钟（像素风深海造景，无 HUD） ---------------- */
#define AQ_PI 3.14159265358979323846

static uint64_t aq_phase_ms(void)
{
    uint64_t t = mono_ms();
    return (t >= g_clock_start_ms) ? (t - g_clock_start_ms) : 0;
}

static int iround(double v)
{
    return (int)(v >= 0 ? v + 0.5 : v - 0.5);
}

static uint16_t g_aq_bg_rows[240];
static uint16_t g_aq_sand_pal[64];
static int g_aq_tables_ready = 0;
static double g_aq_fish_prof[10][10];
static int g_aq_fish_prof_ready = 0;

static void aq_init_tables(void)
{
    if (!g_aq_tables_ready) {
        for (int ly = 0; ly < 240; ly++) {
            double t = (double)ly / 239.0;
            if (t < 0.45) g_aq_bg_rows[ly] = rgb_mix565(RGB565(10, 42, 66), RGB565(5, 24, 44), (int)(t / 0.45 * 255));
            else g_aq_bg_rows[ly] = rgb_mix565(RGB565(5, 24, 44), RGB565(1, 6, 16), (int)((t - 0.45) / 0.55 * 255));
        }
        for (int i = 0; i < 64; i++)
            g_aq_sand_pal[i] = rgb_mix565(RGB565(64, 58, 48), RGB565(24, 22, 22), (int)((double)i / 63.0 * 255));
        g_aq_tables_ready = 1;
    }
    if (!g_aq_fish_prof_ready) {
        for (int r = 1; r <= 9; r++)
            for (int j = 0; j < r; j++)
                g_aq_fish_prof[r][j] = pow(sin(AQ_PI * (j + 0.5) / r), 0.72);
        g_aq_fish_prof_ready = 1;
    }
}

/* 逻辑像素坐标 400x240，放大 2 倍落到 800x480 屏幕 */
/* Pixel-art offscreen buffer: logical 400x240 scene rendered at 200x120,
 * then upscaled as 4x4 screen pixels (stronger pixel look, 1/4 pixel work). */
#define AQ_W 400
#define AQ_H 240
static uint16_t g_aq_buf[AQ_W * AQ_H];

static int aq_box(int x, int y, int w, int h, int *ox0, int *oy0, int *ox1, int *oy1)
{
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > AQ_W) x1 = AQ_W;
    if (y1 > AQ_H) y1 = AQ_H;
    if (x0 >= x1 || y0 >= y1) return 0;
    *ox0 = x0; *oy0 = y0; *ox1 = x1; *oy1 = y1;
    return 1;
}

static void aq_rect(int x, int y, int w, int h, uint16_t c)
{
    int x0, y0, x1, y1;
    if (!aq_box(x, y, w, h, &x0, &y0, &x1, &y1)) return;
    for (int oy = y0; oy < y1; oy++) {
        uint16_t *row = g_aq_buf + oy * AQ_W;
        for (int ox = x0; ox < x1; ox++) row[ox] = c;
    }
}

static void aq_rect_a(int x, int y, int w, int h, uint16_t c, int alpha)
{
    if (alpha <= 0) return;
    if (alpha >= 255) { aq_rect(x, y, w, h, c); return; }
    int x0, y0, x1, y1;
    if (!aq_box(x, y, w, h, &x0, &y0, &x1, &y1)) return;
    int cr = ((c >> 11) & 31) * 255 / 31;
    int cg = ((c >> 5) & 63) * 255 / 63;
    int cb = (c & 31) * 255 / 31;
    int ia = 255 - alpha;
    for (int oy = y0; oy < y1; oy++) {
        uint16_t *row = g_aq_buf + oy * AQ_W;
        for (int ox = x0; ox < x1; ox++) {
            uint16_t d = row[ox];
            int dr = ((d >> 11) & 31) * 255 / 31;
            int dg = ((d >> 5) & 63) * 255 / 63;
            int db = (d & 31) * 255 / 31;
            row[ox] = RGB565((dr * ia + cr * alpha) / 255,
                             (dg * ia + cg * alpha) / 255,
                             (db * ia + cb * alpha) / 255);
        }
    }
}

static void aq_present(void)
{
    for (int oy = 0; oy < AQ_H; oy++) {
        int py0 = oy * 2;
        int ybase = FB_W - 1 - py0;
        const uint16_t *src = g_aq_buf + oy * AQ_W;
        for (int ox = 0; ox < AQ_W; ox++) {
            uint16_t c = src[ox];
            int px0 = ox * 2;
            uint16_t *p = g_page + px0 * FB_W + ybase;
            p[0] = c; p[-1] = c;
            p[FB_W] = c; p[FB_W - 1] = c;
        }
    }
}

/* 霓虹渐变动态背景：极光式流动光带 + 垂帘 + 微闪星光，先画到 400x240 缓冲再放大，省 CPU */
static void draw_bg_neon_anim(void)
{
    uint16_t *buf = g_aq_buf;
    double tsec = (double)mono_ms() * 0.001;
    /* 深紫黑渐变底色 */
    for (int y = 0; y < AQ_H; y++) {
        double t = (double)y / (double)(AQ_H - 1);
        uint16_t c;
        if (t < 0.55) c = rgb_mix565(RGB565(15, 5, 34), RGB565(22, 7, 46), (int)(t / 0.55 * 255));
        else c = rgb_mix565(RGB565(22, 7, 46), RGB565(4, 2, 12), (int)((t - 0.55) / 0.45 * 255));
        uint16_t *row = buf + y * AQ_W;
        for (int x = 0; x < AQ_W; x++) row[x] = c;
    }
    /* 极光垂帘：顶部弧线向下散开的柔和光柱 */
    for (int x = 0; x < AQ_W; x++) {
        double arc = 32.0 + 22.0 * sin(x * 0.018 + tsec * 0.25)
                   + 10.0 * sin(x * 0.042 - tsec * 0.38 + 1.4);
        double len = 62.0 + 26.0 * sin(x * 0.030 + tsec * 0.31 + 0.8);
        double shimmer = 0.55 + 0.45 * sin(x * 0.11 + tsec * 0.7);
        double fade_x = 1.0;
        if (x < 45) fade_x = x / 45.0;
        else if (x > 355) fade_x = (AQ_W - x) / 45.0;
        uint16_t c1 = rgb_mix565(RGB565(60, 200, 255), RGB565(180, 70, 255),
                                 (int)((sin(x * 0.014 + tsec * 0.22) + 1.0) * 0.5 * 255));
        int top = iround(arc);
        int ll = iround(len);
        for (int dy = 0; dy < ll; dy++) {
            int y = top + dy;
            if (y < 0 || y >= AQ_H) continue;
            double ft = 1.0 - (double)dy / (double)ll;
            int a = (int)(40.0 * ft * ft * shimmer * fade_x);
            if (a <= 1) continue;
            int d = buf[y * AQ_W + x];
            int dr = ((d >> 11) & 31) * 255 / 31, dg = ((d >> 5) & 63) * 255 / 63, db = (d & 31) * 255 / 31;
            int cr = ((c1 >> 11) & 31) * 255 / 31, cg = ((c1 >> 5) & 63) * 255 / 63, cb = (c1 & 31) * 255 / 31;
            int ia = 255 - a;
            buf[y * AQ_W + x] = RGB565((dr * ia + cr * a) / 255,
                                       (dg * ia + cg * a) / 255,
                                       (db * ia + cb * a) / 255);
        }
    }
    /* 三条流动极光带：洋红 / 青蓝 / 粉紫 */
    struct { double base, amp, freq, phase, thick, speed; uint16_t col; int maxA; } ribs[3] = {
        { 112.0, 28.0, 0.017, 0.4, 38.0, 0.40, RGB565(190, 60, 255), 68 },
        { 146.0, 24.0, 0.014, 2.1, 34.0, 0.33, RGB565(40, 190, 255), 56 },
        { 84.0, 18.0, 0.022, 4.0, 26.0, 0.47, RGB565(255, 86, 212), 44 },
    };
    for (int ri = 0; ri < 3; ri++) {
        double base = ribs[ri].base, amp = ribs[ri].amp, freq = ribs[ri].freq;
        double phase = ribs[ri].phase, speed = ribs[ri].speed;
        int th = iround(ribs[ri].thick);
        uint16_t col = ribs[ri].col;
        int maxA = ribs[ri].maxA;
        int cr = ((col >> 11) & 31) * 255 / 31, cg = ((col >> 5) & 63) * 255 / 63, cb = (col & 31) * 255 / 31;
        for (int x = 0; x < AQ_W; x++) {
            double w1 = sin(x * freq + tsec * speed + phase);
            double w2 = sin(x * freq * 2.3 - tsec * speed * 0.72 + phase * 1.7);
            int yc = iround(base + w1 * amp + w2 * amp * 0.42);
            int fade = 255;
            if (x < 55) fade = x * 255 / 55;
            else if (x > AQ_W - 55) fade = (AQ_W - x) * 255 / 55;
            if (fade < 0) fade = 0;
            for (int dy = -th; dy <= th; dy++) {
                int y = yc + dy;
                if (y < 0 || y >= AQ_H) continue;
                int d = dy < 0 ? -dy : dy;
                int tt = th - d;
                int inten = tt * tt * maxA / (th * th);
                inten = inten * fade / 255;
                if (inten <= 1) continue;
                int pix = buf[y * AQ_W + x];
                int dr = ((pix >> 11) & 31) * 255 / 31, dg = ((pix >> 5) & 63) * 255 / 63, db = (pix & 31) * 255 / 31;
                int ia = 255 - inten;
                buf[y * AQ_W + x] = RGB565((dr * ia + cr * inten) / 255,
                                           (dg * ia + cg * inten) / 255,
                                           (db * ia + cb * inten) / 255);
            }
        }
    }
    /* 底部青紫柔光 */
    for (int y = 185; y < AQ_H; y++) {
        int t = (y - 185) * 255 / (AQ_H - 1 - 185);
        int a = t * 34 / 255;
        uint16_t *row = buf + y * AQ_W;
        for (int x = 0; x < AQ_W; x++) {
            int edge = abs(x - 200);
            int aa = a * (200 - edge) / 200;
            if (aa <= 0) continue;
            int d = row[x];
            int dr = ((d >> 11) & 31) * 255 / 31, dg = ((d >> 5) & 63) * 255 / 63, db = (d & 31) * 255 / 31;
            int cr = 44, cg = 140, cb = 210;
            int ia = 255 - aa;
            row[x] = RGB565((dr * ia + cr * aa) / 255, (dg * ia + cg * aa) / 255, (db * ia + cb * aa) / 255);
        }
    }
    /* 微闪星光 */
    uint32_t seed = 0x9e3779b9u;
    for (int i = 0; i < 64; i++) {
        seed = seed * 1664525u + 1013904223u;
        int x = (int)((seed >> 16) % AQ_W);
        seed = seed * 1664525u + 1013904223u;
        int y = (int)((seed >> 16) % 150);
        int base_b = 50 + (int)((seed >> 8) % 90);
        int tw = (int)(80.0 * (0.5 + 0.5 * sin(tsec * 1.8 + i * 1.7)));
        int a = base_b + tw;
        if (a > 210) a = 210;
        int d = buf[y * AQ_W + x];
        int dr = ((d >> 11) & 31) * 255 / 31, dg = ((d >> 5) & 63) * 255 / 63, db = (d & 31) * 255 / 31;
        int ia = 255 - a;
        buf[y * AQ_W + x] = RGB565((dr * ia + 235 * a) / 255, (dg * ia + 242 * a) / 255, (db * ia + 255 * a) / 255);
    }
    aq_present();
}


static void aq_ellipse(int x, int y, int w, int h, uint16_t col, int alpha)
{
    if (w <= 0 || h <= 0) return;
    double cx = x + w / 2.0, cy = y + h / 2.0, rx = w / 2.0, ry = h / 2.0;
    for (int py = y; py < y + h; py++) {
        double dy = (py + 0.5 - cy) / ry;
        if (dy <= -1.0 || dy >= 1.0) continue;
        double half = rx * sqrt(1.0 - dy * dy);
        int x0 = iround(cx - half), x1 = iround(cx + half);
        if (x1 <= x0) continue;
        if (alpha >= 255) aq_rect(x0, py, x1 - x0, 1, col);
        else aq_rect_a(x0, py, x1 - x0, 1, col, alpha);
    }
}

static void aq_pix_line(int x0, int y0, int x1, int y1, int thick, uint16_t col);

static void aq_poly(const int *pts, int n, uint16_t col, int alpha)
{
    int miny = 9999, maxy = -9999;
    for (int i = 0; i < n; i++) {
        int y = pts[i * 2 + 1];
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
    }
    for (int y = miny; y < maxy; y++) {
        int xs[32], xn = 0;
        for (int i = 0; i < n; i++) {
            int j = (i + 1) % n;
            int x1 = pts[i * 2], y1 = pts[i * 2 + 1];
            int x2 = pts[j * 2], y2 = pts[j * 2 + 1];
            if ((y1 <= y && y < y2) || (y2 <= y && y < y1)) {
                int x = x1 + (int)((long long)(y - y1) * (x2 - x1) / (y2 - y1));
                if (xn < 32) xs[xn++] = x;
            }
        }
        for (int a = 1; a < xn; a++) {
            int v = xs[a], b = a - 1;
            while (b >= 0 && xs[b] > v) { xs[b + 1] = xs[b]; b--; }
            xs[b + 1] = v;
        }
        for (int k = 0; k + 1 < xn; k += 2) {
            int x0 = xs[k], x1 = xs[k + 1];
            if (x1 <= x0) continue;
            if (alpha >= 255) aq_rect(x0, y, x1 - x0, 1, col);
            else aq_rect_a(x0, y, x1 - x0, 1, col, alpha);
        }
    }
}

static void aq_poly_d(const double *p, int n, uint16_t col, int alpha)
{
    int ip[16];
    if (n > 8) n = 8;
    for (int i = 0; i < n; i++) {
        ip[i * 2] = iround(p[i * 2]);
        ip[i * 2 + 1] = iround(p[i * 2 + 1]);
    }
    aq_poly(ip, n, col, alpha);
}

static void aq_pix_line(int x0, int y0, int x1, int y1, int thick, uint16_t col)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    int ox = thick / 2;
    for (;;) {
        aq_rect(x0 - ox, y0 - ox, thick, thick, col);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void aq_polyline(const int *pts, int n, int thick, uint16_t col)
{
    for (int i = 0; i + 1 < n; i++)
        aq_pix_line(pts[i * 2], pts[i * 2 + 1], pts[i * 2 + 2], pts[i * 2 + 3], thick, col);
}

static void aq_ribbon(int base_x, int base_y, int height, int sway_amp, int width,
                      uint16_t col, uint16_t hi, uint16_t dark, double phase)
{
    for (int i = 0; i <= height; i += 2) {
        double t = (double)i / height;
        double cx = base_x + sin(phase + t * 3.0) * sway_amp * t;
        double taper = sin(AQ_PI * fmin(1.0, t * 1.05 + 0.08));
        int w = iround(width * (0.45 + 0.55 * taper));
        if (w < 2) w = 2;
        int x0 = iround(cx - w / 2.0);
        int y = base_y - i;
        uint16_t base_c = rgb_mix565(col, hi, (int)((0.25 + 0.30 * t) * 255));
        aq_rect(x0, y, w, 2, base_c);
        if (w >= 2) {
            if (i % 4 == 0) aq_rect(x0, y, 1, 2, rgb_mix565(hi, RGB565(200, 240, 200), 64));
            else aq_rect(x0 + w - 1, y, 1, 2, dark);
        }
    }
}

static void aq_kelp_s(int base_x, int base_y, int height, int width, double po,
                      uint16_t c_dark, uint16_t c_mid, uint16_t c_hi, double amp, double phase)
{
    for (int i = 0; i <= height; i += 2) {
        double tt = (double)i / height;
        double ph = phase + po + tt * 4.8;
        double wave = sin(ph) + 0.24 * sin(ph * 2.1 + 0.7);
        double tpow = tt * (1.0 + 0.18 * (1.0 - tt));
        double cx = base_x + wave * amp * tpow;
        double wd = width * (0.5 + 0.5 * sin(AQ_PI * fmin(1.0, tt * 1.08 + 0.05)));
        wd *= 0.88 + 0.12 * sin(ph * 2.0 + 1.0);
        int w = iround(wd);
        if (w < 2) w = 2;
        int y = base_y - i;
        uint16_t col = (tt < 0.45) ? rgb_mix565(c_dark, c_mid, (int)(tt / 0.45 * 255))
                                   : rgb_mix565(c_mid, c_hi, (int)((tt - 0.45) / 0.55 * 255));
        int x0 = iround(cx - w / 2.0);
        aq_rect(x0, y, w, 2, col);
        if (w >= 2) {
            if (i % 6 == 0) aq_rect(x0, y, 1, 2, rgb_mix565(c_hi, RGB565(190, 230, 190), 56));
            else if (i % 6 == 3) aq_rect(x0 + w - 1, y, 1, 2, c_dark);
        }
        if (i > 16 && i % 26 < 2) {
            int side = ((i / 26) % 2 == 0) ? 1 : -1;
            aq_rect_a(x0 + (side > 0 ? w : -2), y, 2, 1, side > 0 ? c_hi : c_dark, 220);
        }
    }
}

static void aq_stem_plant(int bx, int by, int h, int lean, uint16_t col, uint16_t hi,
                          uint16_t dark, uint16_t leaf_col, double ph)
{
    for (int i = 0; i < h; i += 2) {
        double t = (double)i / h;
        double cx = bx + lean * t + sin(ph + t * 2.2) * 2.0 * t;
        int y = by - i;
        aq_rect(iround(cx), y, 1, 2, i < h * 0.3 ? dark : col);
        if (i > 5 && i % 5 == 0) {
            int side = ((i / 5) % 2 == 0) ? 1 : -1;
            int cxi = iround(cx);
            int lx = cxi + (side < 0 ? -4 : 1);
            aq_ellipse(lx, y - 1, 4, 2, side > 0 ? leaf_col : dark, 255);
            aq_rect(lx + (side < 0 ? 0 : 1), y, 1, 1, hi);
            int ox = cxi + (side < 0 ? 1 : -3);
            aq_ellipse(ox, y - 2, 3, 2, side > 0 ? dark : leaf_col, 255);
        }
    }
    aq_rect(iround(bx + lean), by - h, 1, 2, hi);
}

static void aq_anubias(int cx, int cy, double scale)
{
    static const int leaves[5][4] = {
        { -6, -4, 8, 4 }, { 1, -6, 9, 4 }, { -2, -1, 10, 4 },
        { 0, 2, 8, 3 }, { -7, 1, 7, 3 }
    };
    for (int i = 0; i < 5; i++) {
        int lw = iround(leaves[i][2] * scale);
        int lh = iround(leaves[i][3] * scale);
        int lx = iround(cx + leaves[i][0] * scale);
        int ly = iround(cy + leaves[i][1] * scale);
        aq_ellipse(lx - lw / 2, ly - lh / 2, lw, lh, RGB565(18, 82, 56), 255);
        aq_ellipse(lx - lw / 2 + 1, ly - lh / 2, lw > 2 ? lw - 2 : 2, lh > 1 ? lh - 1 : 2, RGB565(34, 122, 82), 255);
        aq_rect_a(iround(lx - lw * 0.25), ly, lw * 3 / 5, 1, RGB565(82, 168, 112), 200);
    }
}

static void aq_hairgrass(int cx, int cy, int n, double phase)
{
    for (int i = 0; i < n; i++) {
        double ox = (i - n / 2.0) * 1.6;
        int h = 6 + (i * 7 + 3) % 7;
        for (int j = 0; j < h; j++) {
            double t = (double)j / h;
            double x = cx + ox + sin(t * 2.6 + phase + i * 0.7) * 1.6 * t;
            uint16_t col = (j < h * 0.55) ? RGB565(18, 86, 58) : RGB565(54, 148, 96);
            aq_rect_a(iround(x), cy - j, 1, 1, col, 225);
        }
        if ((i & 1) == 0) aq_rect_a(iround(cx + ox), cy - h + 1, 1, 1, RGB565(96, 190, 124), 200);
    }
}

static void aq_moss(int cx, int cy, int rw, int rh)
{
    for (int i = 0; i < 34; i++) {
        double a = i * 2.399;
        double rr = sqrt((double)i / 34.0);
        int px = iround(cx + cos(a) * rw * rr);
        int py = iround(cy + sin(a) * rh * rr);
        aq_rect_a(px, py, 2, 1, (i % 3) ? RGB565(20, 82, 54) : RGB565(42, 124, 76), 220);
        if (i % 5 == 0) aq_rect_a(px, py, 1, 1, RGB565(96, 182, 114), 230);
    }
}

static void aq_wood_curve(double x0, double y0, double x1, double y1, double cx, double cy, int thick)
{
    uint16_t wd = RGB565(32, 22, 18), wm = RGB565(62, 42, 30), wh = RGB565(102, 74, 50);
    for (int k = 0; k <= 90; k++) {
        double t = (double)k / 90.0;
        double x = (1 - t) * (1 - t) * x0 + 2 * (1 - t) * t * cx + t * t * x1;
        double y = (1 - t) * (1 - t) * y0 + 2 * (1 - t) * t * cy + t * t * y1;
        int th = iround(thick * (1.0 - 0.55 * t));
        if (th < 1) th = 1;
        aq_rect(iround(x), iround(y), th, th, wd);
        if (th > 1) aq_rect(iround(x), iround(y), th - 1, th - 1, wm);
        if (k % 5 == 0) aq_rect(iround(x), iround(y), 1, 1, wh);
    }
}

static void aq_sea_fan(int bx, int by, int h, int spread, const uint16_t *cols, uint16_t hi, double ph)
{
    aq_ellipse(bx - 3, by - 2, 6, 3, RGB565(34, 28, 38), 255);
    for (int k = -4; k <= 4; k++) {
        double ang = k * 0.235;
        for (int j = 1; j <= h; j++) {
            double t = (double)j / h;
            double x = bx + sin(ang) * t * spread + sin(ph + t * 2.8 + k * 0.5) * 0.8 * t;
            double y = by - cos(ang) * t * h;
            int idx = ((k + j / 4) % 3 + 3) % 3;
            aq_rect_a(iround(x), iround(y), 1, 1, cols[idx], 215);
            if (j % 4 == 2) {
                int sgn = (k % 2 == 0) ? 1 : -1;
                aq_rect_a(iround(x) + sgn, iround(y) - 1, 1, 1, ((k + j) % 3 == 0) ? hi : cols[2], 205);
            }
            if (j == h && (k % 2 == 0)) aq_rect(iround(x), iround(y), 1, 1, hi);
        }
    }
    static const double fracs[3] = { 0.42, 0.66, 0.88 };
    for (int fi = 0; fi < 3; fi++) {
        double frac = fracs[fi];
        for (int k = -4; k < 4; k++) {
            double a1 = k * 0.235, a2 = (k + 1) * 0.235;
            double x1 = bx + sin(a1) * frac * spread, y1 = by - cos(a1) * frac * h;
            double x2 = bx + sin(a2) * frac * spread, y2 = by - cos(a2) * frac * h;
            static const double tts[2] = { 0.33, 0.66 };
            for (int ti = 0; ti < 2; ti++) {
                double tt = tts[ti];
                int idx = (k % 3 + 3) % 3;
                aq_rect_a(iround(x1 + (x2 - x1) * tt), iround(y1 + (y2 - y1) * tt), 1, 1, cols[idx], 180);
            }
        }
    }
}

/* ---- 精致水母：海月水母 / 桃花水母 / 水晶水母 / 夜光游水母 ---- */
typedef struct {
    int cx, cy, w, h, kind;
    uint16_t col, top, rim, glow;
    double off, range, yamp;
} aq_jelly_t;

static const aq_jelly_t g_aq_jelly[] = {
    /* 蓝色大水母和右上紫色水母会游到接近水面再慢慢下来 */
    { 258, 104, 26, 14, 0, RGB565(112, 168, 240), RGB565(206, 234, 255), RGB565(160, 214, 255), RGB565(50, 100, 220), 0.2, 26.0, 36.0 },
    { 112, 124, 18, 10, 1, RGB565(224, 112, 154), RGB565(255, 206, 224), RGB565(255, 168, 196), RGB565(230, 70, 140), 1.1, 22.0, 18.0 },
    { 188, 142, 22, 12, 2, RGB565(64, 198, 186), RGB565(190, 255, 244), RGB565(110, 236, 214), RGB565(24, 170, 160), 2.1, 20.0, 14.0 },
    { 342, 84, 15, 9, 3, RGB565(126, 86, 214), RGB565(196, 172, 255), RGB565(160, 226, 255), RGB565(86, 56, 210), 0.6, 24.0, 28.0 },
};

static void aq_draw_jellyfish(const aq_jelly_t *j, uint64_t phase)
{
    double tsec = (double)phase * 0.001;
    double pulse_w = 1.9 + 0.18 * j->kind;
    double ph = tsec * pulse_w + j->off * 1.7;
    double c = 0.5 + 0.5 * sin(ph + 0.15);          /* 0=舒张，1=收缩 */

    /* 随水流在较大范围内缓慢漂移，不再只原地小幅晃动 */
    double x = j->cx + j->range * 2.4 * (0.60 * (sin(tsec * 0.13 + j->off) - sin(j->off))
                                       + 0.40 * (sin(tsec * 0.27 + j->off * 1.7) - sin(j->off * 1.7)));
    if (x < 24.0) x = 24.0;
    if (x > 376.0) x = 376.0;
    /* 垂直推进：伞盖收缩时快速上浮，舒张时缓慢下沉/滑行 */
    double uu = fmod(ph, 6.283185307179586);
    if (uu < 0.0) uu += 6.283185307179586;
    uu /= 6.283185307179586;
    double rise;
    if (uu < 0.42) {
        double q = uu / 0.42;
        rise = q * q * (3.0 - 2.0 * q);
    } else {
        double q = (uu - 0.42) / 0.58;
        q = q * q * (3.0 - 2.0 * q);
        rise = 1.0 - q;
    }
    double lift = 10.0 + 1.2 * j->kind;
    double y = j->cy + j->yamp * (sin(tsec * 0.17 + j->off * 2.3) - sin(j->off * 2.3))
              - lift * rise + sin(tsec * 0.7 + j->off * 2.1) * 1.4;
    if (y < 20.0) y = 20.0;
    if (y > 188.0) y = 188.0;
    /* 随水流和推进轻微侧倾；伞盖收缩变窄变高，舒张变宽变扁 */
    double lean = 1.6 * sin(tsec * 0.35 + j->off * 1.3) + 0.9 * sin(ph * 0.5);
    double w = j->w * (1.10 - 0.30 * c);
    double h = j->h * (0.94 + 0.24 * c);
    if (w < 8) w = 8;
    if (h < 6) h = 6;
    double top_y = y - h / 2.0;

    /* 柔和荧光光晕 */
    {
        int xc = iround(x);
        int yc = iround(top_y + h * 0.35);
        int halfw = iround(w / 2);
        aq_rect(xc - halfw - 3, yc, 1, 1, j->glow);
        aq_rect(xc + halfw + 2, yc, 1, 1, j->glow);
        aq_rect(xc - iround(w / 4), iround(top_y) - 2, 1, 1, j->glow);
        aq_rect(xc + iround(w / 4), iround(top_y) - 2, 1, 1, j->glow);
    }

    /* 伞盖：收缩时边缘内收、伞体变高，行间带轻微倾斜 */
    int rows = iround(h);
    for (int jj = 0; jj < rows; jj++) {
        double tt = (jj + 0.5) / h;
        double half = (w / 2.0) * sqrt(fmax(0.0, 1.0 - (1.0 - tt) * (1.0 - tt)));
        half *= (1.0 - 0.22 * c * tt * tt * tt);   /* 底部伞缘收缩内扣 */
        double row_x = x + lean * (0.5 - tt);
        int x0 = iround(row_x - half), x1 = iround(row_x + half);
        int band = (int)(tt * 4.0);
        if (band > 3) band = 3;
        uint16_t col;
        if (band == 0) col = j->top;
        else if (band == 1) col = rgb_mix565(j->top, j->col, 140);
        else if (band == 2) col = j->col;
        else col = rgb_mix565(j->col, j->rim, 166);
        int py = iround(top_y + jj);
        for (int px = x0; px < x1; px++) {
            double hx = fabs(((px + 0.5) - row_x) / fmax(1.0, half));
            double ex = hx - 0.62;
            if (ex < 0) ex = 0;
            uint16_t cc = rgb_mix565(col, j->rim, (int)(ex * 0.8 * 255));
            aq_rect(px, py, 1, 1, cc);
        }
    }
    aq_ellipse(iround(x + lean * 0.28 - w * 0.22), iround(top_y + h * 0.12),
               iround(w * 0.28), iround(h * 0.22), j->top, 120);

    /* 伞底波浪裙边（随收缩轻微起伏） */
    int rim_y = iround(top_y + h - 1);
    double rim_cx = x - lean * 0.5;
    for (int kk = 0; kk < iround(w); kk += 3) {
        int seg = (w - kk >= 2) ? 2 : 1;
        int wob = (int)(sin(tsec * 2.2 + ph + kk * 0.35) * 0.8);
        aq_rect_a(iround(rim_cx - w / 2 + kk), rim_y + 1 + wob, seg, 1, j->rim, 190);
    }

    /* 内部花纹 */
    if (j->kind == 0) {
        int ccy = iround(y - 1);
        static const int offs[4][2] = { { -4, -2 }, { 0, -2 }, { -4, 1 }, { 0, 1 } };
        for (int i = 0; i < 4; i++) {
            aq_ellipse(iround(x + offs[i][0]), ccy + offs[i][1], 4, 3, j->top, 205);
            aq_ellipse(iround(x + offs[i][0]) + 1, ccy + offs[i][1], 2, 2, j->rim, 190);
        }
        for (int kk = 0; kk < 8; kk++) {
            double ang = kk * AQ_PI / 4.0;
            int px = iround(x + cos(ang) * w * 0.32);
            int py = iround(y - h * 0.18 + sin(ang) * h * 0.18);
            aq_rect_a(px, py, 1, 1, j->top, 160);
        }
    } else if (j->kind == 1) {
        aq_ellipse(iround(x - 2), iround(y - 3), 4, 3, j->top, 225);
        for (int kk = 0; kk < 6; kk++) {
            double ang = kk * AQ_PI / 3.0;
            int px = iround(x + cos(ang) * w * 0.26);
            int py = iround(y - h * 0.2 + sin(ang) * h * 0.2);
            aq_rect_a(px, py, 1, 1, j->rim, 200);
        }
    } else if (j->kind == 2) {
        static const double toffs[3] = { -0.45, 0.0, 0.45 };
        for (int ti = 0; ti < 3; ti++) {
            double x0 = x + toffs[ti] * w * 0.5;
            for (int jj = (int)(h * 0.25); jj < rows; jj++) {
                double q = (double)jj / h;
                int px = iround(x0 * (1 - q) + x * q);
                aq_rect_a(px, iround(top_y + jj), 1, 1, j->top, 190);
            }
        }
        for (int kk = 0; kk < iround(w); kk += 4)
            aq_rect_a(iround(rim_cx - w / 2 + kk), rim_y, 1, 1, RGB565(220, 255, 246), 235);
    } else {
        static const double spots[5][2] = { { -0.32, 0.2 }, { 0, 0.05 }, { 0.3, 0.28 }, { -0.15, 0.55 }, { 0.16, 0.62 } };
        for (int kk = 0; kk < 5; kk++) {
            double px = x + spots[kk][0] * w, py = top_y + spots[kk][1] * h;
            aq_ellipse(iround(px - 1), iround(py - 1), 3, 3,
                       (kk % 2 == 0) ? RGB565(160, 240, 255) : RGB565(255, 190, 240), 150);
            aq_rect_a(iround(px), iround(py), 1, 1, RGB565(230, 250, 255), 235);
        }
    }

    /* 口腕：收缩上浮时被水流收拢拉直，舒张滑行时散开飘动 */
    int arm_n = iround(h * 1.38 * (0.88 + 0.16 * (1.0 - c)));
    double stream = 0.66 + 0.55 * (1.0 - c);
    for (int s = 0; s < 4; s++) {
        double x0 = x - lean * 0.35 + (s - 1.5) * (w * 0.14);
        int y_start = iround(y + h * 0.45);
        for (int kk = 0; kk < arm_n; kk++) {
            int yy = y_start + kk;
            if (yy >= 238) break;
            double tt = (double)kk / arm_n;
            double wave = sin(tsec * 1.45 + j->off * 1.6 + tt * 4.6 + s * 1.3 - ph * 0.7)
                        * (1.1 + tt * 2.8) * stream;
            double xx = x0 - lean * tt * 0.65 + wave;
            int a = (int)(170 - 70 * tt);
            aq_rect_a(iround(xx), yy, 2, 1, kk < 5 ? j->top : j->col, a);
        }
    }

    /* 细长触手：随脉冲滞后摆动，收缩时靠拢、舒张时飘散 */
    int nt = (j->kind == 0 || j->kind == 1) ? 6 : 5;
    for (int s = 0; s < nt; s++) {
        double x0 = x - lean * 0.35 + (s - (nt - 1) / 2.0) * (w * 0.16);
        int tlen = (int)(h * (2.15 + 0.35 * (s % 3)) * (0.86 + 0.20 * (1.0 - c)));
        int y_start = iround(y + h * 0.42);
        for (int kk = 0; kk < tlen; kk++) {
            int yy = y_start + kk;
            if (yy >= 236) break;
            double tt = (double)kk / tlen;
            double wave = sin(tsec * 1.7 + j->off * 1.9 + tt * 6.2 + s * 1.6 - ph * 0.8)
                        * (0.9 + tt * 3.2) * stream
                        + sin(tsec * 2.9 + s * 0.9 + tt * 9.0) * 0.45 * tt;
            double xx = x0 - lean * tt * 0.95 + wave;
            int a = 160 - (int)(90 * tt);
            if (kk % 5 == 4) continue;
            if (kk % 6 == 2 && j->kind == 3) {
                aq_rect(iround(xx), yy, 1, 1, RGB565(190, 246, 255));
            } else if (kk % 4 == 1 && j->kind == 1) {
                aq_rect_a(iround(xx), yy, 1, 1, j->rim, a > 205 ? 230 : a + 25);
            } else {
                aq_rect_a(iround(xx), yy, 1, 1, kk < 7 ? j->top : j->col, a);
            }
        }
    }
}

/* ---- 精致观赏小鱼 ---- */
typedef struct {
    int x0, y0, dir, kind, speed;
    double L, H, off;
    uint16_t body, back, belly, fin, stripe;
} aq_fish_t;

static const aq_fish_t g_aq_fish[] = {
    {  74, 152,  1, 0,  8, 15.0, 6.0, 0.3, RGB565(246, 118, 44), RGB565(202, 74, 28), RGB565(255, 184, 120), RGB565(255, 190, 96), RGB565(250, 248, 242) },
    {  96, 164,  1, 0,  7, 11.0, 4.5, 1.6, RGB565(246, 118, 44), RGB565(202, 74, 28), RGB565(255, 184, 120), RGB565(255, 190, 96), RGB565(250, 248, 242) },
    { 142, 118, -1, 1,  9, 15.0, 6.5, 0.8, RGB565(50, 120, 238), RGB565(30, 78, 186), RGB565(122, 182, 255), RGB565(255, 214, 72), RGB565(16, 34, 92) },
    { 232, 176,  1, 2,  8, 15.0, 7.0, 2.0, RGB565(255, 210, 62), RGB565(212, 164, 32), RGB565(255, 238, 152), RGB565(255, 178, 74), 0 },
    { 118,  88,  1, 2, 10, 12.0, 5.0, 1.2, RGB565(255, 128, 176), RGB565(206, 86, 134), RGB565(255, 196, 220), RGB565(255, 206, 140), 0 },
    { 268, 146, -1, 4,  6, 13.0, 9.0, 0.2, RGB565(226, 232, 240), RGB565(160, 172, 194), RGB565(250, 252, 255), RGB565(210, 220, 236), RGB565(34, 42, 62) },
    { 182, 188,  1, 2,  7, 10.0, 4.5, 1.9, RGB565(126, 220, 142), RGB565(70, 158, 96), RGB565(198, 246, 196), RGB565(255, 218, 120), 0 },
    { 238,  92, -1, 5,  9, 11.0, 4.5, 0.5, RGB565(176, 134, 255), RGB565(110, 76, 190), RGB565(220, 204, 255), RGB565(255, 186, 236), RGB565(255, 226, 250) },
    { 306, 158,  1, 2,  8, 10.0, 4.5, 2.6, RGB565(255, 148, 72), RGB565(206, 96, 38), RGB565(255, 206, 156), RGB565(255, 206, 124), 0 },
    { 286, 114, -1, 3, 12,  9.0, 3.6, 0.4, RGB565(120, 210, 255), RGB565(48, 138, 220), RGB565(196, 242, 255), RGB565(210, 236, 255), RGB565(130, 244, 255) },
    { 296, 120, -1, 3, 12,  9.0, 3.6, 0.9, RGB565(120, 210, 255), RGB565(48, 138, 220), RGB565(196, 242, 255), RGB565(210, 236, 255), RGB565(130, 244, 255) },
    { 276, 124, -1, 3, 12,  9.0, 3.6, 1.5, RGB565(120, 210, 255), RGB565(48, 138, 220), RGB565(196, 242, 255), RGB565(210, 236, 255), RGB565(130, 244, 255) },
    { 304, 128, -1, 3, 12,  9.0, 3.6, 2.1, RGB565(120, 210, 255), RGB565(48, 138, 220), RGB565(196, 242, 255), RGB565(210, 236, 255), RGB565(130, 244, 255) },
    { 288, 132, -1, 3, 12,  9.0, 3.6, 2.7, RGB565(120, 210, 255), RGB565(48, 138, 220), RGB565(196, 242, 255), RGB565(210, 236, 255), RGB565(130, 244, 255) },
    { 174,  82,  1, 6,  8, 11.0, 4.5, 0.7, RGB565(110, 220, 196), RGB565(48, 154, 138), RGB565(200, 250, 236), RGB565(255, 170, 214), RGB565(255, 190, 230) },
    { 214, 166, -1, 2,  7,  9.0, 4.0, 1.4, RGB565(255, 206, 90), RGB565(198, 150, 40), RGB565(255, 236, 160), RGB565(255, 150, 90), 0 },
    /* 新增 3 条会围着珊瑚互动的小丑鱼（kind 7） */
    {  58, 157,  1, 7,  6, 12.0, 4.8, 0.25, RGB565(246, 118, 44), RGB565(202, 74, 28), RGB565(255, 184, 120), RGB565(255, 190, 96), RGB565(250, 248, 242) },
    {  86, 176, -1, 7,  6, 10.5, 4.3, 0.75, RGB565(242, 100, 32), RGB565(196, 64, 22), RGB565(255, 172, 108), RGB565(255, 180, 88), RGB565(250, 246, 238) },
    { 350, 170, -1, 7,  6, 11.0, 4.5, 0.55, RGB565(250, 124, 48), RGB565(206, 78, 30), RGB565(255, 192, 130), RGB565(255, 200, 110), RGB565(252, 250, 244) },
};

/* 小丑鱼互动的珊瑚位点：左侧花珊瑚/橙珊瑚/闪千手，右侧火柴头/花珊瑚与小粉珊瑚 */
static const double aq_coral_spots[5][2] = {
    { 53, 147 }, { 72, 166 }, { 50, 128 }, { 360, 148 }, { 354, 187 }
};
static const int aq_clown_routes[3][4] = {
    { 0, 2, 1, 2 },
    { 1, 0, 2, 0 },
    { 3, 4, 3, 4 }
};

/* 按鱼的种类区分游动轨迹：小丑鱼慢而恋家，蓝吊巡游，小型礁鱼短促窜停，
 * 小蓝鱼群集体绕圈，神仙鱼缓慢滑行，紫色鱼灵巧绕圈，青色鱼低处慢巡 */
static void aq_fish_xy(const aq_fish_t *f, double tsec, double *ox, double *oy)
{
    double x = f->x0, y = f->y0;
    switch (f->kind) {
    case 0: {   /* 小丑鱼：在礁石/海葵附近慢慢来回，不远离家 */
        double t = tsec * 0.45 + f->off * 1.3;
        x = f->x0 + sin(t * 0.90 + f->off) * 24.0 + sin(t * 0.37 + f->y0 * 0.02) * 9.0;
        y = f->y0 + sin(t * 1.25 + f->off * 1.7) * 8.0 + sin(t * 0.50) * 4.0;
        break;
    }
    case 1: {   /* 蓝吊：中水层平稳巡游，上下缓慢起伏 */
        double t = tsec * 0.55 + f->off * 1.1;
        x = f->x0 + sin(t * 0.55) * 68.0 + sin(t * 0.21 + 0.6) * 10.0;
        y = f->y0 + sin(t * 0.85 + 0.8) * 13.0 + sin(t * 0.31 + 1.2) * 5.0;
        break;
    }
    case 2: {   /* 小型礁鱼：短促窜动后停顿（时间扭曲产生快慢节奏） */
        double t = tsec * 0.48 + f->off * 1.5;
        double tw = t + 0.42 * sin(t * 1.7 + f->off);
        x = f->x0 + sin(tw * 0.75 + f->off) * 36.0 + sin(tw * 1.30 + 0.7) * 8.0;
        y = f->y0 + sin(tw * 1.05 + f->off * 0.8) * 13.0 + sin(tw * 0.40) * 4.0;
        break;
    }
    case 3: {   /* 小蓝鱼群：共享一条缓慢的 8 字大队形，个体只保留小偏移 */
        double st = tsec * 0.32;
        double pcx = 286.0 + cos(st + 0.4) * 38.0 + cos(st * 2.0) * 10.0;
        double pcy = 122.0 + sin(st * 1.2 + 0.6) * 16.0 + sin(st * 0.5) * 5.0;
        x = pcx + (f->x0 - 286.0) * 0.35 + sin(tsec * 1.1 + f->off) * 3.5;
        y = pcy + (f->y0 - 122.0) * 0.35 + cos(tsec * 1.3 + f->off) * 2.5;
        break;
    }
    case 4: {   /* 白神仙鱼：长鳍缓慢滑行 */
        double t = tsec * 0.32 + f->off;
        x = f->x0 + sin(t * 0.55 + f->off) * 42.0 + sin(t * 0.21) * 11.0;
        y = f->y0 + sin(t * 0.80 + 0.7) * 10.0 + sin(t * 0.33 + 1.4) * 4.0;
        break;
    }
    case 5: {   /* 紫色鱼：性情活泼，绕小圈探索 */
        double t = tsec * 0.58 + f->off * 1.2;
        double tw = t + 0.30 * sin(t * 1.5 + f->off);
        x = f->x0 + sin(tw * 0.80) * 44.0 + cos(tw * 0.45) * 12.0;
        y = f->y0 + sin(tw * 1.10 + f->off) * 16.0 + sin(tw * 0.50 + 1.0) * 4.0;
        break;
    }
    case 7: {   /* 互动小丑鱼：在珊瑚之间慢慢游动，并在珊瑚旁停留、轻蹭 */
        int route = (f->x0 < 70) ? 0 : ((f->x0 < 120) ? 1 : 2);
        double leg_time = 11.0 + 0.5 * route;
        double cyc = (tsec + f->off * 3.0) / leg_time;
        int leg = (int)floor(cyc);
        double u = cyc - leg;
        if (u < 0.0) u += 1.0;
        int idx = ((leg % 4) + 4) % 4;
        int ia = aq_clown_routes[route][idx];
        int ib = aq_clown_routes[route][(idx + 1) & 3];
        double sx = aq_coral_spots[ia][0], sy = aq_coral_spots[ia][1];
        double ex = aq_coral_spots[ib][0], ey = aq_coral_spots[ib][1];
        /* 前 18% 在珊瑚旁停留，随后 64% 慢慢游到下一丛，再停留 18% */
        double v = (u - 0.18) / 0.64;
        if (v < 0.0) v = 0.0;
        if (v > 1.0) v = 1.0;
        double ease = v * v * (3.0 - 2.0 * v);
        /* 靠近珊瑚时轻轻前后蹭动 + 上下浮动 */
        double hover = (v <= 0.0 || v >= 1.0) ? 1.0 : 0.55;
        double nuzzle = sin(tsec * 2.2 + f->off * 3.1 + idx * 1.3);
        x = sx + (ex - sx) * ease + sin(tsec * 1.25 + f->off * 2.0) * 1.5 * hover
          + nuzzle * 1.1;
        y = sy + (ey - sy) * ease + sin(tsec * 1.8 + f->off) * 2.2 * hover
          + sin(tsec * 2.6 + idx) * 0.9;
        break;
    }
    default: {  /* 青色鱼：靠近中下层缓慢巡航 */
        double t = tsec * 0.40 + f->off;
        x = f->x0 + sin(t * 0.60 + f->off) * 42.0 + sin(t * 0.25) * 8.0;
        y = f->y0 + sin(t * 0.90 + 1.3) * 8.0 + sin(t * 0.35 + 0.5) * 3.0;
        break;
    }
    }
    if (y < 30.0) y = 30.0;
    if (y > 194.0) y = 194.0;
    if (x < 20.0) x = 20.0;
    if (x > 380.0) x = 380.0;
    *ox = x; *oy = y;
}

static void aq_draw_fish(const aq_fish_t *f, uint64_t phase)
{
    double tsec = (double)phase * 0.001;
    double x, y, x2, y2;
    aq_fish_xy(f, tsec, &x, &y);
    aq_fish_xy(f, tsec + 0.15, &x2, &y2);
    double vx = (x2 - x) / 0.15;
    int dir;
    if (f->kind == 3) {
        /* 鱼群统一朝向大队形前进方向 */
        double st = tsec * 0.32;
        double svx = -sin(st + 0.4) * 38.0 * 0.32 - sin(st * 2.0) * 10.0 * 0.64;
        dir = (fabs(svx) > 0.8) ? (svx > 0.0 ? 1 : -1) : f->dir;
    } else if (f->kind == 7) {
        /* 互动小丑鱼朝向当前要去的珊瑚方向，停留时不乱翻面 */
        int route = (f->x0 < 70) ? 0 : ((f->x0 < 120) ? 1 : 2);
        double leg_time = 11.0 + 0.5 * route;
        double cyc = (tsec + f->off * 3.0) / leg_time;
        int leg = (int)floor(cyc);
        int idx = ((leg % 4) + 4) % 4;
        int ia = aq_clown_routes[route][idx];
        int ib = aq_clown_routes[route][(idx + 1) & 3];
        double dx = aq_coral_spots[ib][0] - aq_coral_spots[ia][0];
        dir = (dx >= 0.0) ? 1 : -1;
    } else {
        dir = (fabs(vx) > 1.2) ? (vx > 0.0 ? 1 : -1) : f->dir;
    }
    double L = f->L, H = f->H;
    int kind = f->kind;
    double top_y = y - H / 2.0;
    int rows = iround(H);
    if (rows < 1) rows = 1;
    if (rows > 9) rows = 9;

    /* 半透明叉形尾鳍 */
    double rear = x - dir * (L / 2.0 - 1.0);
    double tail_len = fmax(3.0, L * 0.34);
    double wag = sin((double)phase * 0.004 + f->off) * 1.2;
    double tail[8];
    if (dir > 0) {
        tail[0] = rear; tail[1] = y;
        tail[2] = rear - tail_len; tail[3] = y - H * 0.62 + wag;
        tail[4] = rear - tail_len * 0.6; tail[5] = y;
        tail[6] = rear - tail_len; tail[7] = y + H * 0.62 + wag;
    } else {
        tail[0] = rear; tail[1] = y;
        tail[2] = rear + tail_len; tail[3] = y - H * 0.62 + wag;
        tail[4] = rear + tail_len * 0.6; tail[5] = y;
        tail[6] = rear + tail_len; tail[7] = y + H * 0.62 + wag;
    }
    aq_poly_d(tail, 4, f->fin, 215);

    /* 背鳍 / 长鳍（神仙鱼） */
    if (kind == 4) {
        double d1[6], d2[6];
        if (dir > 0) {
            d1[0] = x - L * 0.2; d1[1] = y - H * 0.35; d1[2] = x + L * 0.12; d1[3] = y - H * 0.35; d1[4] = x - L * 0.32; d1[5] = y - H * 0.95;
            d2[0] = x - L * 0.2; d2[1] = y + H * 0.35; d2[2] = x + L * 0.05; d2[3] = y + H * 0.35; d2[4] = x - L * 0.28; d2[5] = y + H * 0.9;
        } else {
            d1[0] = x + L * 0.2; d1[1] = y - H * 0.35; d1[2] = x - L * 0.12; d1[3] = y - H * 0.35; d1[4] = x + L * 0.32; d1[5] = y - H * 0.95;
            d2[0] = x + L * 0.2; d2[1] = y + H * 0.35; d2[2] = x - L * 0.05; d2[3] = y + H * 0.35; d2[4] = x + L * 0.28; d2[5] = y + H * 0.9;
        }
        aq_poly_d(d1, 3, f->fin, 200);
        aq_poly_d(d2, 3, f->fin, 200);
    } else {
        double d[6];
        if (dir > 0) {
            d[0] = x - L * 0.22; d[1] = y - H * 0.35; d[2] = x + L * 0.10; d[3] = y - H * 0.35; d[4] = x - L * 0.12; d[5] = y - H * 0.72;
        } else {
            d[0] = x + L * 0.22; d[1] = y - H * 0.35; d[2] = x - L * 0.10; d[3] = y - H * 0.35; d[4] = x + L * 0.12; d[5] = y - H * 0.72;
        }
        aq_poly_d(d, 3, f->fin, 220);
    }

    /* 身体：椭圆轮廓 + 背部/腹部渐变 */
    for (int j = 0; j < rows; j++) {
        double prof = g_aq_fish_prof[rows][j];
        if (prof < 0.05) continue;
        double half = (L / 2.0) * prof;
        int yy = iround(top_y + j);
        int x0 = iround(x - half), x1 = iround(x + half);
        if (x1 <= x0) continue;
        double tj = (double)j / fmax(1.0, H - 1.0);
        uint16_t c;
        if (tj < 0.3) c = rgb_mix565(f->back, f->body, (int)(tj / 0.3 * 255));
        else if (tj > 0.68) c = rgb_mix565(f->body, f->belly, (int)((tj - 0.68) / 0.32 * 255));
        else c = f->body;
        aq_rect(x0, yy, x1 - x0, 1, c);
        if (j == (rows / 4 < 1 ? 1 : rows / 4)) {
            int hx = iround(x - dir * L * 0.1);
            if (hx < x0) hx = x0;
            int hw = iround(L * 0.22);
            if (hw < 1) hw = 1;
            aq_rect_a(hx, yy, hw, 1, rgb_mix565(c, RGB565(255, 255, 255), 90), 150);
        }
    }

    /* 条纹 / 斑纹 */
    if (f->stripe && (kind == 0 || kind == 7 || kind == 2 || kind == 4 || kind == 5)) {
        static const double soffs[2] = { -0.22, 0.06 };
        for (int s = 0; s < 2; s++) {
            int sx = iround(x + dir * L * soffs[s]);
            for (int j = 1; j < rows - 1; j++) {
                if (fabs(j - H / 2.0) < H * 0.33) {
                    int yy = iround(top_y + j);
                    aq_rect(sx, yy, 1, 1, (kind == 0 || kind == 7) ? RGB565(250, 248, 242) : f->stripe);
                    if (kind == 0 || kind == 7) aq_rect_a(sx + dir, yy, 1, 1, RGB565(24, 18, 18), 210);
                }
            }
        }
    } else if (f->stripe && kind == 1) {
        for (int j = 1; j < rows - 1; j++) {
            if (j < H * 0.5)
                aq_rect(iround(x - L * 0.1), iround(top_y + j), iround(L * 0.45), 1, f->stripe);
        }
    } else if (f->stripe && kind == 3) {
        int yy = iround(y - 0.5);
        aq_rect(iround(x - L * 0.38), yy, iround(L * 0.66), 1, f->stripe);
        aq_rect_a(iround(x - L * 0.38), yy + 1, iround(L * 0.5), 1, RGB565(230, 70, 70), 200);
    } else if (f->stripe && kind == 6) {
        for (int k = 0; k < 3; k++)
            aq_rect(iround(x - L * 0.12 + k * 2), iround(y - 1 + (k % 2)), 1, 1, f->stripe);
    }

    /* 胸鳍 */
    if (dir > 0) aq_ellipse(iround(x - L * 0.05), iround(y + H * 0.05), iround(L * 0.22), iround(H * 0.26), f->fin, 150);
    else aq_ellipse(iround(x + L * 0.05 - L * 0.22), iround(y + H * 0.05), iround(L * 0.22), iround(H * 0.26), f->fin, 150);

    /* 眼睛与鳃线 */
    int ex = iround(x + dir * L * 0.34), ey = iround(y - H * 0.13);
    if (L >= 9) {
        aq_rect(ex - 1, ey - 1, 2, 2, RGB565(242, 246, 244));
        aq_rect(ex - (dir > 0 ? 0 : 1), ey - 1, 1, 1, RGB565(14, 18, 26));
        aq_rect_a(ex - 1, ey - 1, 1, 1, RGB565(255, 255, 255), 210);
    } else {
        aq_rect(ex, ey, 1, 1, RGB565(14, 18, 26));
    }
    if (L >= 11) {
        int gx = iround(x + dir * L * 0.16);
        int gh = iround(H * 0.35);
        if (gh < 1) gh = 1;
        aq_rect_a(gx, iround(y - H * 0.12), 1, gh, rgb_mix565(f->body, f->back, 102), 160);
    }
}

static void aq_draw_crab(int base_x, int base_y, uint64_t phase)
{
    double t = (double)phase * 0.001;
    int cx = base_x + (int)(sin(t * 0.55 + 1.2) * 7.0);
    int cy = base_y + (sin(t * 2.0 + 0.5) > 0.92 ? -1 : 0);
    int lift = (sin(t * 2.3 + 0.4) > 0.3) ? -1 : 0;
    uint16_t body = RGB565(212, 82, 70), light = RGB565(250, 146, 108), dark = RGB565(124, 36, 46);
    uint16_t eye = RGB565(248, 250, 244);
    aq_ellipse(cx - 10, base_y + 3, 22, 4, RGB565(8, 8, 12), 120);
    for (int i = 0; i < 3; i++) {
        aq_rect(cx - 8 - i * 2, cy + 2 + i, 1, 3, dark);
        aq_rect(cx + 7 + i * 2, cy + 2 + i, 1, 3, dark);
    }
    aq_rect(cx - 10, cy - 2 + lift, 4, 2, body);
    aq_ellipse(cx - 14, cy - 5 + lift, 5, 4, light, 255);
    aq_rect(cx - 13, cy - 2 + lift, 2, 1, dark);
    aq_rect(cx + 6, cy - 2 + lift, 4, 2, body);
    aq_ellipse(cx + 9, cy - 5 + lift, 5, 4, light, 255);
    aq_rect(cx + 11, cy - 2 + lift, 2, 1, dark);
    aq_ellipse(cx - 7, cy - 3, 14, 7, body, 255);
    aq_ellipse(cx - 5, cy - 3, 10, 4, light, 255);
    aq_ellipse(cx - 3, cy + 1, 8, 3, dark, 255);
    aq_rect_a(cx - 2, cy - 1, 4, 1, dark, 180);
    aq_rect(cx - 4, cy - 6, 1, 3, body);
    aq_rect(cx + 2, cy - 6, 1, 3, body);
    aq_rect(cx - 5, cy - 8, 2, 2, eye);
    aq_rect(cx - 5, cy - 7, 1, 1, dark);
    aq_rect(cx + 3, cy - 8, 2, 2, eye);
    aq_rect(cx + 4, cy - 7, 1, 1, dark);
}

static void aq_bubble(int cx, int cy, int r, uint16_t col, int alpha)
{
    if (r <= 1) {
        aq_rect_a(cx, cy, 2, 2, col, alpha);
        aq_rect(cx, cy, 1, 1, RGB565(235, 250, 255));
        return;
    }
    int inner = (r - 1) * (r - 1), outer = r * r;
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 >= inner && d2 <= outer) aq_rect_a(cx + dx, cy + dy, 1, 1, col, alpha);
        }
    }
    aq_rect(cx - r / 2, cy - r / 2, 1, 1, RGB565(240, 252, 255));
}

static void aq_draw_hardscape(void)
{
    const uint16_t RD = RGB565(8, 16, 28), RM = RGB565(20, 38, 54), RL = RGB565(33, 60, 78);
    const uint16_t RT = RGB565(58, 92, 106), RE = RGB565(104, 146, 152), CR = RGB565(4, 10, 20);
    static const int lm[] = { 6,226, 8,182, 18,152, 32,124, 50,108, 68,112, 82,128, 96,154, 110,184, 122,208, 132,226 };
    static const int lml[] = { 8,182, 18,152, 32,124, 50,108, 58,124, 44,148, 34,176, 26,202, 14,220, 6,226 };
    static const int lmd[] = { 50,108, 68,112, 82,128, 96,154, 110,184, 122,208, 132,226, 106,226, 92,192, 76,160, 60,140, 54,126 };
    static const int lmr[] = { 8,182, 18,152, 32,124, 50,108, 68,112, 82,128 };
    static const int lmr2[] = { 8,183, 18,153, 32,125, 50,109, 68,113, 82,129 };
    static const int lmc1[] = { 24,184, 46,174, 64,178 };
    static const int lmc2[] = { 44,148, 66,146, 82,156 };
    static const int lmc3[] = { 82,196, 102,190, 116,200 };
    static const int lf[] = { 24,226, 32,204, 48,188, 70,190, 90,202, 104,226 };
    static const int lfl[] = { 32,204, 48,188, 70,190, 60,202, 44,212 };
    static const int lfd[] = { 60,202, 70,190, 90,202, 104,226, 78,226 };
    static const int lfr[] = { 32,204, 48,188, 70,190 };
    static const int lfc[] = { 44,212, 64,208, 78,218 };
    static const int lb[] = { 74,192, 82,160, 94,140, 104,164, 108,196, 96,210, 82,206 };
    static const int lbl[] = { 82,160, 94,140, 98,162, 90,174, 84,182 };
    static const int lbd[] = { 94,140, 104,164, 108,196, 96,210, 92,184 };
    static const int lbr[] = { 82,160, 94,140, 104,164 };
    static const int ls[] = { 86,226, 94,212, 108,206, 120,214, 126,226 };
    static const int lsl[] = { 94,212, 108,206, 118,212, 104,218 };
    static const int lsr[] = { 94,212, 108,206, 120,214 };
    static const int rm[] = { 286,226, 296,198, 312,174, 334,156, 354,150, 374,162, 388,184, 396,208, 400,226 };
    static const int rml[] = { 296,198, 312,174, 334,156, 354,150, 356,166, 338,178, 322,196, 312,216, 300,224, 288,226 };
    static const int rmd[] = { 354,150, 374,162, 388,184, 396,208, 400,226, 372,226, 360,200, 348,180, 350,164 };
    static const int rmr[] = { 296,198, 312,174, 334,156, 354,150, 374,162 };
    static const int rmr2[] = { 296,199, 312,175, 334,157, 354,151, 374,163 };
    static const int rmc1[] = { 316,190, 340,184, 360,190 };
    static const int rmc2[] = { 342,206, 364,198, 382,206 };
    static const int rf[] = { 262,228, 272,212, 288,204, 304,212, 314,228 };
    static const int rfl[] = { 272,212, 288,204, 300,212, 286,216 };
    static const int rfd[] = { 288,204, 304,212, 314,228, 288,228 };
    static const int rfr[] = { 272,212, 288,204, 304,212 };
    static const int rb[] = { 338,204, 346,180, 360,166, 374,180, 378,204 };
    static const int rbl[] = { 346,180, 360,166, 366,180, 354,190 };
    static const int rbd[] = { 360,166, 374,180, 378,204, 360,198 };
    static const int rbr[] = { 346,180, 360,166, 374,180 };

    aq_poly(lm, 11, RM, 255); aq_poly(lmd, 12, RD, 255); aq_poly(lml, 10, RL, 255);
    aq_polyline(lmr, 6, 1, RT); aq_polyline(lmr2, 6, 1, RE);
    aq_polyline(lmc1, 3, 1, CR); aq_polyline(lmc2, 3, 1, CR); aq_polyline(lmc3, 3, 1, CR);

    aq_poly(lf, 6, RM, 255); aq_poly(lfd, 5, RD, 255); aq_poly(lfl, 5, RL, 255);
    aq_polyline(lfr, 3, 1, RT); aq_polyline(lfc, 3, 1, CR);

    aq_poly(lb, 7, RM, 255); aq_poly(lbd, 5, RD, 255); aq_poly(lbl, 5, RL, 255);
    aq_polyline(lbr, 3, 1, RT);

    aq_poly(ls, 5, RM, 255); aq_poly(lsl, 4, RL, 255); aq_polyline(lsr, 3, 1, RT);

    aq_poly(rm, 9, RM, 255); aq_poly(rmd, 9, RD, 255); aq_poly(rml, 10, RL, 255);
    aq_polyline(rmr, 5, 1, RT); aq_polyline(rmr2, 5, 1, RE);
    aq_polyline(rmc1, 3, 1, CR); aq_polyline(rmc2, 3, 1, CR);

    aq_poly(rf, 5, RM, 255); aq_poly(rfd, 4, RD, 255); aq_poly(rfl, 4, RL, 255);
    aq_polyline(rfr, 3, 1, RT);

    aq_poly(rb, 5, RM, 255); aq_poly(rbd, 4, RD, 255); aq_poly(rbl, 4, RL, 255);
    aq_polyline(rbr, 3, 1, RT);

    aq_wood_curve(74, 168, 136, 108, 102, 116, 4);
    aq_wood_curve(106, 136, 144, 98, 122, 106, 2);
    aq_wood_curve(116, 128, 108, 106, 118, 112, 2);
}

static void aq_draw_background_plants(double tsec);
static void aq_optimize_plants_corals(double tsec);
static void aq_draw_midground_plants(double tsec);
static void aq_draw_foreground_plants(double tsec);

static void draw_bg_aquarium(void)
{
    uint64_t phase = aq_phase_ms();
    double tsec = (double)phase * 0.001;
    aq_init_tables();

    /* 深海渐变（行色缓存，直接写帧缓冲） */
    for (int oy = 0; oy < AQ_H; oy++) {
        uint16_t c = g_aq_bg_rows[(oy / 4) * 4];
        uint16_t *row = g_aq_buf + oy * AQ_W;
        for (int ox = 0; ox < AQ_W; ox++) row[ox] = c;
    }

    /* 顶部斜射柔光：预混实色，避免大面积 alpha blending */
    for (int r = 0; r < 4; r++) {
        double x0 = 112 + r * 34, w0 = 12 + r * 4;
        for (int ly = 0; ly < 175; ly += 2) {
            double w = w0 + ly * 0.11;
            double xx = x0 + ly * 0.22 - w / 2.0;
            uint16_t sc = rgb_mix565(g_aq_bg_rows[ly], RGB565(90, 170, 200), 7 + r);
            aq_rect(iround(xx), ly, iround(w), 2, sc);
        }
    }

    /* 漂浮微粒 */
    for (int i = 0; i < 34; i++) {
        int px = (i * 73 + 19) % 398;
        int py0 = 24 + (i * 97 + 41) % 190;
        int py = py0 - (int)(tsec * (1.5 + (i % 4) * 0.6));
        py = ((py % 214) + 214) % 214;
        int rr = (i % 4) ? 1 : 2;
        int a = 35 + (i * 17) % 55;
        aq_rect_a(px, py, rr, rr, RGB565(150, 215, 235), a);
    }

    /* 后景水草（小丑鱼鱼缸同款造型） */
    aq_draw_background_plants(tsec);

    /* 岩石造景 */
    aq_draw_hardscape();

    /* 前景沙地 */
    for (int x = 0; x < 400; x++) {
        double und = sin(x * 0.035 + 0.5) * 2.5 + sin(x * 0.11 + 1.7) * 1.2;
        int top = 214 + iround(und);
        for (int y = top; y < 240; y++) {
            int idx = ((y - top) * 7 / (239 - top)) * 9;
            aq_rect(x, y, 1, 1, g_aq_sand_pal[idx]);
        }
    }
    for (int i = 0; i < 140; i++) {
        int px = (i * 131 + 17) % 400;
        int py = 218 + (i * 53 + 7) % 21;
        aq_rect_a(px, py, 1, 1, (i % 3) ? RGB565(92, 84, 68) : RGB565(42, 38, 34), 190);
    }

    /* 苔藓点缀 */
    static const int moss[9][4] = {
        { 42, 118, 18, 6 }, { 62, 116, 16, 6 }, { 22, 158, 14, 5 }, { 90, 146, 14, 5 },
        { 102, 198, 16, 5 }, { 332, 160, 16, 5 }, { 358, 156, 16, 5 }, { 376, 184, 14, 5 },
        { 288, 212, 14, 4 }
    };
    for (int i = 0; i < 9; i++) aq_moss(moss[i][0], moss[i][1], moss[i][2], moss[i][3]);

    /* 礁石上的少量小珊瑚 */
    aq_optimize_plants_corals(tsec);

    /* 水母 */
    int njelly = (int)(sizeof(g_aq_jelly) / sizeof(g_aq_jelly[0]));
    for (int i = 0; i < njelly; i++) aq_draw_jellyfish(&g_aq_jelly[i], phase);

    int nfish = (int)(sizeof(g_aq_fish) / sizeof(g_aq_fish[0]));

    /* 后层小鱼：小型礁鱼 + 小蓝鱼群，先画在中层水草后面，形成穿行水草的效果 */
    for (int i = 0; i < nfish; i++) {
        int k = g_aq_fish[i].kind;
        if (k == 2 || k == 3) aq_draw_fish(&g_aq_fish[i], phase);
    }

    /* 中层稀疏水草，遮挡后层小鱼 */
    aq_draw_midground_plants(tsec);

    /* 前景小水草、贝壳与石子 */
    aq_draw_foreground_plants(tsec);

    /* 前层鱼：小丑鱼/蓝吊/神仙鱼/紫鱼/青鱼，在最前面游 */
    for (int i = 0; i < nfish; i++) {
        int k = g_aq_fish[i].kind;
        if (k != 2 && k != 3) aq_draw_fish(&g_aq_fish[i], phase);
    }

    /* 海底小螃蟹 */
    aq_draw_crab(282, 216, phase);

    /* 缓慢上升的小气泡 */
    for (int i = 0; i < 14; i++) {
        int bx = 32 + (i * 61 + i * i * 7) % 330;
        int span = 200;
        int by = 228 - (int)(((uint64_t)(i * 47) + (uint64_t)(phase * (3 + i % 3) / 1000u)) % (uint64_t)span);
        int wob = iround(sin(tsec * 1.4 + i * 1.3) * (1.0 + (i % 3) * 0.5));
        int r = 1 + (i % 2) + ((i % 5 == 0) ? 1 : 0);
        aq_bubble(bx + wob, by, r, RGB565(160, 225, 245), 120);
    }

    aq_present();
}

/* ---------------- 小丑鱼鱼缸（卡通描边荧光珊瑚礁，独立风格，纯观赏） ---------------- */
typedef struct {
    double x0, y0, speed, L, off;
    int dir, variant;
} cf_fish_t;

static const cf_fish_t g_cf_fish[] = {
    { 102,  26, 5.0, 34.0, 0.3,  1, 0 },
    { 292,  26, 5.8, 28.0, 1.5, -1, 1 },
    { 356,  80, 6.2, 24.0, 2.3, -1, 2 },
    {  32,  78, 5.3, 22.0, 0.9,  1, 0 },
    { 208,  48, 5.5, 27.0, 1.1, -1, 2 },
};

typedef struct { uint32_t s; } cf_rng_t;

static uint32_t cf_rng_next(cf_rng_t *r)
{
    uint32_t x = r->s ? r->s : 1u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    r->s = x;
    return x;
}

static double cf_randf(cf_rng_t *r)
{
    return (double)cf_rng_next(r) / 4294967296.0;
}

static uint16_t cf_mixc(uint16_t a, uint16_t b, double t)
{
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return rgb_mix565(a, b, (int)(t * 255.0 + 0.5));
}

static void cf_oval(double cx, double cy, double rx, double ry, uint16_t col, int alpha)
{
    if (rx <= 0.0 || ry <= 0.0) return;
    int iw = iround(rx * 2.0), ih = iround(ry * 2.0);
    if (iw < 1) iw = 1;
    if (ih < 1) ih = 1;
    aq_ellipse(iround(cx - rx), iround(cy - ry), iw, ih, col, alpha);
}

static void cf_line_d(double x0, double y0, double x1, double y1, int thick, uint16_t col)
{
    aq_pix_line(iround(x0), iround(y0), iround(x1), iround(y1), thick, col);
}

static void cf_rect_d(double x, double y, double w, double h, uint16_t col, int alpha)
{
    int x0 = iround(x), y0 = iround(y);
    int x1 = iround(x + w), y1 = iround(y + h);
    if (x1 <= x0) x1 = x0 + 1;
    if (y1 <= y0) y1 = y0 + 1;
    if (alpha >= 255) aq_rect(x0, y0, x1 - x0, y1 - y0, col);
    else aq_rect_a(x0, y0, x1 - x0, y1 - y0, col, alpha);
}

static void cf_poly_pts(const double *xs, const double *ys, int n, uint16_t col, int alpha, double dy)
{
    int ip[64];
    if (n > 32) n = 32;
    for (int i = 0; i < n; i++) {
        ip[i * 2] = iround(xs[i]);
        ip[i * 2 + 1] = iround(ys[i] + dy);
    }
    aq_poly(ip, n, col, alpha);
}

/* Catmull-Rom 平滑采样，用于珊瑚树干和枝条的有机曲线 */
static int cf_catmull(const double *px, const double *py, int n, int samples,
                      double *ox, double *oy, int cap)
{
    if (n < 2) {
        if (n == 1 && cap > 0) { ox[0] = px[0]; oy[0] = py[0]; return 1; }
        return 0;
    }
    int cnt = 0;
    for (int seg = 0; seg < n - 1; seg++) {
        double x0 = px[seg > 0 ? seg - 1 : 0], y0 = py[seg > 0 ? seg - 1 : 0];
        double x1 = px[seg], y1 = py[seg];
        double x2 = px[seg + 1], y2 = py[seg + 1];
        double x3 = px[seg + 2 < n ? seg + 2 : n - 1], y3 = py[seg + 2 < n ? seg + 2 : n - 1];
        for (int k = 0; k < samples && cnt < cap; k++) {
            double t = (double)k / samples;
            double t2 = t * t, t3 = t2 * t;
            double x = 0.5 * ((2.0 * x1) + (-x0 + x2) * t +
                              (2.0 * x0 - 5.0 * x1 + 4.0 * x2 - x3) * t2 +
                              (-x0 + 3.0 * x1 - 3.0 * x2 + x3) * t3);
            double y = 0.5 * ((2.0 * y1) + (-y0 + y2) * t +
                              (2.0 * y0 - 5.0 * y1 + 4.0 * y2 - y3) * t2 +
                              (-y0 + 3.0 * y1 - 3.0 * y2 + y3) * t3);
            ox[cnt] = x; oy[cnt] = y; cnt++;
        }
    }
    if (cnt < cap) { ox[cnt] = px[n - 1]; oy[cnt] = py[n - 1]; cnt++; }
    return cnt;
}

static void cf_stroke(const double *px, const double *py, int n,
                      double w0, double w1, uint16_t col,
                      uint16_t edge, double ew, int samples, uint16_t highlight)
{
    double dx[256], dy[256];
    int cnt = cf_catmull(px, py, n, samples, dx, dy, 256);
    if (cnt <= 0) return;
    if (edge) {
        for (int i = 0; i < cnt; i++) {
            double t = (double)i / (cnt > 1 ? cnt - 1 : 1);
            double r = (w0 + (w1 - w0) * t) * 0.5 + ew;
            cf_oval(dx[i], dy[i], r, r, edge, 255);
        }
    }
    for (int i = 0; i < cnt; i++) {
        double t = (double)i / (cnt > 1 ? cnt - 1 : 1);
        double r = (w0 + (w1 - w0) * t) * 0.5;
        cf_oval(dx[i], dy[i], r, r, col, 255);
    }
    if (highlight) {
        for (int i = 0; i < cnt; i++) {
            double t = (double)i / (cnt > 1 ? cnt - 1 : 1);
            double r = (w0 + (w1 - w0) * t) * 0.5;
            double hr = r * 0.26;
            if (hr > 0.55)
                cf_oval(dx[i] - r * 0.24, dy[i] - r * 0.26, hr, hr, highlight, 255);
        }
    }
}

/* 珊瑚树枝叶间的小丑鱼：修长体型、圆钝头部、三条黑边白带、圆扇形尾鳍 */
static double cf_fish_half(double u, double ry)
{
    if (u <= -1.0 || u >= 1.0) return 0.0;
    double base = pow(1.0 - u * u, 0.46);
    if (u < 0.0) base *= 0.52 + 0.48 * pow(1.0 + u, 0.75);
    return ry * base;
}

static int cf_fish_tail_pts(double *xs, double *ys, double bx, double cy, double Hh,
                            double tl, double wag, double scale, double width_scale, int dir)
{
    int n = 0;
    xs[n] = bx; ys[n] = cy - Hh * 0.30 * width_scale + wag; n++;
    for (int k = 0; k < 9; k++) {
        double a = -3.14159265358979323846 * 0.46 + k * (3.14159265358979323846 * 0.92 / 8.0);
        double ex = bx - dir * (tl * (0.36 + 0.64 * cos(a)) * scale);
        double ey = cy + wag + sin(a) * Hh * 0.64 * scale * (0.82 + 0.18 * cos(a));
        xs[n] = ex; ys[n] = ey; n++;
    }
    xs[n] = bx; ys[n] = cy + Hh * 0.30 * width_scale + wag; n++;
    return n;
}

static void cf_draw_clownfish(const cf_fish_t *f, double tsec)
{
    double span = 470.0;
    double pos = fmod(f->x0 + 30.0 + f->dir * f->speed * tsec, span);
    if (pos < 0.0) pos += span;
    double cx = pos - 30.0;
    double cy = f->y0 + sin(tsec * 1.1 + f->off) * 1.6;
    double L = f->L;
    double Hh = L * 0.365;
    double rx = L * 0.5;
    double ry = Hh * 0.5;
    int dir = f->dir;
    uint16_t top, mid, belly, fin, fin_pale, edge, band;
    if (f->variant == 1) {
        top = RGB565(226, 64, 20); mid = RGB565(248, 86, 24); belly = RGB565(255, 150, 74);
        fin = RGB565(250, 104, 38); fin_pale = RGB565(255, 170, 104);
        edge = RGB565(62, 24, 16); band = RGB565(255, 248, 236);
    } else if (f->variant == 2) {
        top = RGB565(236, 78, 30); mid = RGB565(255, 104, 38); belly = RGB565(255, 172, 96);
        fin = RGB565(255, 126, 56); fin_pale = RGB565(255, 188, 126);
        edge = RGB565(68, 28, 18); band = RGB565(255, 250, 240);
    } else {
        top = RGB565(220, 58, 16); mid = RGB565(246, 80, 22); belly = RGB565(255, 144, 68);
        fin = RGB565(248, 96, 34); fin_pale = RGB565(255, 162, 92);
        edge = RGB565(58, 20, 14); band = RGB565(255, 250, 240);
    }

    double wag = sin(tsec * 4.6 + f->off) * (L * 0.075);
    double rear = cx - dir * rx * 0.86;
    double tl = L * 0.30;
    double xs[16], ys[16];
    int n;

    /* 尾鳍：圆扇形，深色描边 + 橙色鳍面 + 淡色内层 + 鳍条 */
    double bx = rear + dir * L * 0.02;
    n = cf_fish_tail_pts(xs, ys, bx, cy, Hh, tl, wag, 1.12, 1.08, dir);
    cf_poly_pts(xs, ys, n, edge, 255, 0.0);
    n = cf_fish_tail_pts(xs, ys, bx, cy, Hh, tl, wag, 1.0, 1.0, dir);
    cf_poly_pts(xs, ys, n, fin, 255, 0.0);
    n = cf_fish_tail_pts(xs, ys, bx, cy, Hh, tl, wag * 0.9, 0.58, 0.62, dir);
    cf_poly_pts(xs, ys, n, cf_mixc(fin, fin_pale, 0.38), 255, 0.0);
    static const double ray_k[4] = { -0.45, -0.15, 0.15, 0.45 };
    for (int k = 0; k < 4; k++)
        cf_line_d(rear, cy + ray_k[k] * Hh * 0.2 + wag * 0.2,
                  rear - dir * tl * 0.78, cy + ray_k[k] * Hh * 0.85 + wag, 1,
                  cf_mixc(edge, fin, 0.45));

    /* 背鳍：低而圆的背鳍（略偏后软鳍叶） */
    double dxs[16], dys[16];
    for (int k = 0; k <= 12; k++) {
        double t = (double)k / 12.0;
        double xx = cx + dir * L * (-0.20 + 0.50 * t);
        double u = (xx - cx) / rx * dir;
        if (u < -0.95) u = -0.95;
        if (u > 0.95) u = 0.95;
        double top_y = cy - cf_fish_half(u, ry);
        double lift = pow(sin(t * 3.14159265358979323846), 0.55) * Hh * 0.34 * (0.78 + 0.22 * t);
        dxs[k] = xx; dys[k] = top_y - lift;
    }
    {
        double xr = cx + dir * L * 0.30, xl = cx - dir * L * 0.20;
        double ur = (xr - cx) / rx * dir, ul = (xl - cx) / rx * dir;
        if (ur < -0.95) ur = -0.95;
        if (ur > 0.95) ur = 0.95;
        if (ul < -0.95) ul = -0.95;
        if (ul > 0.95) ul = 0.95;
        dxs[13] = xr; dys[13] = cy - cf_fish_half(ur, ry) + 1.5;
        dxs[14] = xl; dys[14] = cy - cf_fish_half(ul, ry) + 1.5;
    }
    cf_poly_pts(dxs, dys, 15, edge, 255, -0.9);
    cf_poly_pts(dxs, dys, 15, fin, 255, 0.0);
    static const double dray_t[3] = { 0.35, 0.60, 0.82 };
    for (int k = 0; k < 3; k++) {
        double t = dray_t[k];
        double xx = cx + dir * L * (-0.20 + 0.50 * t);
        double u = (xx - cx) / rx * dir;
        if (u < -0.95) u = -0.95;
        if (u > 0.95) u = 0.95;
        double top_y = cy - cf_fish_half(u, ry);
        double lift = pow(sin(t * 3.14159265358979323846), 0.55) * Hh * 0.30;
        cf_line_d(xx, top_y - 0.8, xx + dir * L * 0.015, top_y - lift, 1,
                  cf_mixc(edge, fin, 0.35));
    }

    /* 腹鳍/臀鳍 */
    double axs[4], ays[4];
    axs[0] = cx - dir * L * 0.16; ays[0] = cy + Hh * 0.30;
    axs[1] = cx - dir * L * 0.02; ays[1] = cy + Hh * 0.34;
    axs[2] = cx - dir * L * 0.08; ays[2] = cy + Hh * 0.72;
    axs[3] = cx - dir * L * 0.22; ays[3] = cy + Hh * 0.50;
    cf_poly_pts(axs, ays, 4, edge, 255, 0.8);
    cf_poly_pts(axs, ays, 4, fin, 255, 0.0);

    /* 身体：按列绘制，修长流线型，深色描边 + 顶部/中部/腹部渐变 */
    int px0 = (int)floor(cx - rx - 2.0), px1 = (int)ceil(cx + rx + 2.0);
    for (int px = px0; px <= px1; px++) {
        double u = ((px - cx) * dir) / rx;
        if (u <= -1.0) u = -0.999;
        if (u >= 1.0) u = 0.999;
        double hh = cf_fish_half(u, ry);
        if (hh <= 0.2) continue;
        int y0 = iround(cy - hh - 1.25), y1 = iround(cy + hh + 1.25);
        if (y1 > y0) aq_rect(px, y0, 1, y1 - y0, edge);
    }
    for (int px = px0; px <= px1; px++) {
        double u = ((px - cx) * dir) / rx;
        if (u <= -1.0) u = -0.999;
        if (u >= 1.0) u = 0.999;
        double hh = cf_fish_half(u, ry);
        if (hh <= 0.2) continue;
        int y0 = iround(cy - hh), y1 = iround(cy + hh);
        if (y1 <= y0) y1 = y0 + 1;
        int h = y1 - y0;
        int yt = y0 + (int)(h * 0.26 + 0.5);
        int yb = y0 + (int)(h * 0.68 + 0.5);
        if (yt > y0) aq_rect(px, y0, 1, yt - y0, top);
        if (yb > yt) aq_rect(px, yt, 1, yb - yt, mid);
        if (y1 > yb) aq_rect(px, yb, 1, y1 - yb, belly);
        if (u > -0.45 && u < 0.62) {
            int ys = y0 + (int)(hh * 0.55 + 0.5), ye = y0 + (int)(hh * 0.77 + 0.5);
            if (ye > ys) aq_rect(px, ys, 1, ye - ys, cf_mixc(top, RGB565(255, 196, 150), 0.45));
        }
    }

    /* 三条白带：通体高度，黑边 + 顶部亮白 + 底部阴影 */
    static const double bpos[3] = { 0.455, 0.030, -0.405 };
    static const double bwid[3] = { 0.105, 0.125, 0.092 };
    for (int bi = 0; bi < 3; bi++) {
        for (int pass = 0; pass < 2; pass++) {
            double wfrac = bwid[bi] + (pass == 0 ? 0.034 : 0.0);
            uint16_t col = pass == 0 ? edge : band;
            double xa = cx + dir * (bpos[bi] - wfrac * 0.5) * L;
            double xb = cx + dir * (bpos[bi] + wfrac * 0.5) * L;
            if (xa > xb) { double tmp = xa; xa = xb; xb = tmp; }
            for (int px = (int)floor(xa); px <= (int)ceil(xb); px++) {
                double u = ((px - cx) * dir) / rx;
                if (u <= -0.98 || u >= 0.98) continue;
                double hh = cf_fish_half(u, ry);
                if (hh <= 0.7) continue;
                double hh2 = hh * 0.98;
                int y0 = iround(cy - hh2), y1 = iround(cy + hh2);
                if (y1 <= y0) y1 = y0 + 1;
                int h = y1 - y0;
                if (pass == 0) {
                    aq_rect(px, y0 - 1, 1, h + 2, edge);
                } else {
                    int yt = y0 + (int)(h * 0.30 + 0.5);
                    int yb = y0 + (int)(h * 0.72 + 0.5);
                    if (yt > y0) aq_rect(px, y0, 1, yt - y0, RGB565(255, 254, 248));
                    if (yb > yt) aq_rect(px, yt, 1, yb - yt, col);
                    if (y1 > yb) aq_rect(px, yb, 1, y1 - yb, RGB565(228, 220, 208));
                }
            }
        }
    }

    /* 胸鳍 */
    double pxs[4], pys[4];
    double pfx = cx + dir * L * 0.10, pfy = cy + Hh * 0.06;
    double ang = wag * 0.03;
    pxs[0] = pfx; pys[0] = pfy - Hh * 0.10;
    pxs[1] = pfx + dir * L * 0.16; pys[1] = pfy + Hh * 0.02 + ang;
    pxs[2] = pfx + dir * L * 0.10; pys[2] = pfy + Hh * 0.20 + ang;
    pxs[3] = pfx - dir * L * 0.02; pys[3] = pfy + Hh * 0.14;
    cf_poly_pts(pxs, pys, 4, edge, 230, 0.6);
    cf_poly_pts(pxs, pys, 4, cf_mixc(fin, fin_pale, 0.55), 240, 0.0);
    cf_line_d(pxs[0], pys[0], pxs[1], pys[1], 1, cf_mixc(edge, fin, 0.5));
    cf_line_d(pxs[3], pys[3], pxs[2], pys[2], 1, cf_mixc(edge, fin, 0.5));

    /* 眼睛、鳃线、嘴 */
    double ex = cx + dir * L * 0.335, ey = cy - Hh * 0.11;
    double er = Hh * 0.135;
    if (er < 1.25) er = 1.25;
    cf_oval(ex, ey, er + 0.8, er + 0.8, RGB565(255, 190, 84), 255);
    cf_oval(ex, ey, er, er, RGB565(255, 228, 150), 255);
    cf_oval(ex, ey, er * 0.66, er * 0.66, RGB565(16, 12, 10), 255);
    cf_oval(ex - er * 0.28, ey - er * 0.32, er * 0.26, er * 0.26, RGB565(255, 255, 255), 255);
    double mx = cx + dir * L * 0.452, my = cy + Hh * 0.11;
    cf_line_d(mx - dir * L * 0.03, my + 0.15, mx, my + 0.55, 1, cf_mixc(edge, mid, 0.15));
    cf_line_d(mx, my + 0.55, mx - dir * L * 0.028, my + 1.0, 1, cf_mixc(edge, mid, 0.15));
    double gx = cx + dir * L * 0.155;
    cf_line_d(gx, cy - Hh * 0.18, gx + dir * L * 0.028, cy + Hh * 0.02, 1, cf_mixc(edge, mid, 0.25));
    cf_line_d(gx + dir * L * 0.028, cy + Hh * 0.02, gx, cy + Hh * 0.22, 1, cf_mixc(edge, mid, 0.25));
}

/* ---------- cartoon outlined reef helpers (reference image 3 style) ---------- */
static void cf_disc(double cx, double cy, double r, uint16_t col)
{
    if (r <= 0.0) return;
    int ir = (int)(r + 0.5);
    if (ir < 1) ir = 1;
    int icx = iround(cx), icy = iround(cy);
    int x0 = icx - ir, x1 = icx + ir, y0 = icy - ir, y1 = icy + ir;
    if (x1 < 0 || x0 >= AQ_W || y1 < 0 || y0 >= AQ_H) return;
    if (x0 < 0) x0 = 0;
    if (x1 >= AQ_W) x1 = AQ_W - 1;
    if (y0 < 0) y0 = 0;
    if (y1 >= AQ_H) y1 = AQ_H - 1;
    for (int y = y0; y <= y1; y++) {
        int dy = y - icy;
        int v = ir * ir - dy * dy;
        if (v < 0) continue;
        int dx = (int)(sqrt((double)v) + 0.5);
        int xa = icx - dx, xb = icx + dx;
        if (xb < x0 || xa > x1) continue;
        if (xa < x0) xa = x0;
        if (xb > x1) xb = x1;
        uint16_t *row = g_aq_buf + y * AQ_W;
        for (int x = xa; x <= xb; x++) row[x] = col;
    }
}

typedef struct { double x[4], y[4]; int n; double w0, w1; } cart_seg_t;

static const cart_seg_t TPL_ORANGE[] = {
    { {-1,-1,0,0}, {0,9,15,0}, 3, 13, 11 },
    { {-1,-9,-16,0}, {11,17,25,0}, 3, 10.5, 8.2 },
    { {-11,-19,-23,0}, {20,21,27,0}, 3, 8.5, 6.5 },
    { {-8,-10,-13,0}, {18,28,35,0}, 3, 8.8, 6.8 },
    { {-1,1,0,0}, {15,25,36,0}, 3, 10, 7.2 },
    { {1,6,8,0}, {25,31,40,0}, 3, 8.5, 6.6 },
    { {1,9,15,0}, {12,18,24,0}, 3, 10.5, 8.2 },
    { {11,18,22,0}, {20,21,28,0}, 3, 8.5, 6.5 },
    { {9,13,15,0}, {19,27,34,0}, 3, 8.8, 6.8 },
};
static const cart_seg_t TPL_PINK[] = {
    { {0,0,0,0}, {0,8,13,0}, 3, 14, 11 },
    { {-1,-8,-14,0}, {12,18,24,0}, 3, 11, 8.6 },
    { {-8,-12,-15,0}, {20,29,37,0}, 3, 9.2, 7.0 },
    { {-3,-5,-4,0}, {17,28,39,0}, 3, 9.2, 7.0 },
    { {0,1,1,0}, {14,27,41,0}, 3, 10.5, 7.8 },
    { {1,5,7,0}, {16,27,38,0}, 3, 9.0, 7.0 },
    { {1,8,15,0}, {13,19,26,0}, 3, 11, 8.6 },
    { {9,13,16,0}, {21,30,37,0}, 3, 9.2, 7.0 },
};
static const cart_seg_t TPL_YELLOW[] = {
    { {0,0,1,0}, {0,8,14,0}, 3, 11, 9 },
    { {-1,-10,-18,0}, {11,17,23,0}, 3, 9.2, 7.0 },
    { {-10,-14,-18,0}, {19,28,35,0}, 3, 7.8, 5.8 },
    { {-6,-5,-7,0}, {16,27,36,0}, 3, 7.8, 5.8 },
    { {0,1,0,0}, {13,24,34,0}, 3, 8.8, 6.4 },
    { {1,7,8,0}, {17,25,35,0}, 3, 8.0, 6.0 },
    { {1,10,17,0}, {11,17,23,0}, 3, 9.2, 7.0 },
    { {10,16,21,0}, {19,23,29,0}, 3, 7.8, 5.8 },
    { {11,13,16,0}, {18,27,33,0}, 3, 7.8, 5.8 },
};
static const cart_seg_t TPL_BLUE[] = {
    { {0,0,0,0}, {0,7,12,0}, 3, 11, 9 },
    { {-1,-8,-15,0}, {10,16,22,0}, 3, 9.4, 7.4 },
    { {-8,-12,-17,0}, {17,25,31,0}, 3, 8.0, 6.0 },
    { {-7,-5,-7,0}, {16,25,33,0}, 3, 8.0, 6.0 },
    { {0,2,1,0}, {12,22,32,0}, 3, 9.0, 6.8 },
    { {2,7,8,0}, {21,27,35,0}, 3, 8.0, 6.0 },
    { {1,9,16,0}, {11,16,22,0}, 3, 9.4, 7.4 },
    { {10,15,20,0}, {17,22,27,0}, 3, 8.0, 6.0 },
    { {11,12,15,0}, {16,25,31,0}, 3, 8.0, 6.0 },
};

static void cf_dense_seg(const double *x, const double *y, int n, int samples,
                         double *ox, double *oy, int *on)
{
    *on = cf_catmull(x, y, n, samples, ox, oy, 40);
}

/* 圆润分叉珊瑚：先整体描边，再整体填充，避免枝杈接缝内部出现黑线 */
static void cf_cart_coral_sway_rot(double cx, double by, double scale, const cart_seg_t *segs, int ns,
                                   uint16_t fill, uint16_t hi, uint16_t dark, uint16_t outline, uint16_t speck,
                                   double tsec, double sway_amp, double sway_phase, double rot_deg)
{
    double sx[16][40], sy[16][40];
    int sn[16];
    if (ns > 16) ns = 16;
    double rot = rot_deg * 3.14159265358979323846 / 180.0;
    double rca = cos(rot), rsa = sin(rot);
    for (int s = 0; s < ns; s++) {
        double px[4], py[4];
        for (int k = 0; k < segs[s].n; k++) {
            double lx = segs[s].x[k], ly = segs[s].y[k];
            px[k] = cx + (lx * rca - ly * rsa) * scale;
            py[k] = by - (lx * rsa + ly * rca) * scale;
        }
        cf_dense_seg(px, py, segs[s].n, 7, sx[s], sy[s], &sn[s]);
        if (sway_amp > 0.0) {
            for (int j = 0; j < sn[s]; j++) {
                double t = (double)j / (sn[s] > 1 ? sn[s] - 1 : 1);
                sx[s][j] += sway_amp * pow(t, 1.55) * sin(tsec * 1.7 + sway_phase + s * 0.95)
                          + sway_amp * 0.35 * pow(t, 2.0) * sin(tsec * 1.05 + sway_phase * 1.7 + s * 1.6);
            }
        }
    }
    uint16_t outline_col = outline;
    for (int s = 0; s < ns; s++) {
        int n = sn[s];
        for (int i = 0; i < n; i++) {
            double t = (double)i / (n > 1 ? n - 1 : 1);
            double r = (segs[s].w0 + (segs[s].w1 - segs[s].w0) * t) * scale * 0.5 + 2.1;
            cf_disc(sx[s][i], sy[s][i], r, outline_col);
        }
    }
    for (int s = 0; s < ns; s++) {
        int n = sn[s];
        for (int i = 0; i < n; i++) {
            double t = (double)i / (n > 1 ? n - 1 : 1);
            double r = (segs[s].w0 + (segs[s].w1 - segs[s].w0) * t) * scale * 0.5;
            cf_disc(sx[s][i], sy[s][i], r, fill);
        }
    }
    uint16_t shade = cf_mixc(fill, dark, 0.55);
    for (int s = 0; s < ns; s++) {
        int n = sn[s];
        for (int i = 0; i < n; i++) {
            double t = (double)i / (n > 1 ? n - 1 : 1);
            double r = (segs[s].w0 + (segs[s].w1 - segs[s].w0) * t) * scale * 0.5;
            if (r < 2.4) continue;
            cf_disc(sx[s][i] + r * 0.22, sy[s][i] + r * 0.24, r * 0.50, shade);
            cf_disc(sx[s][i] - r * 0.26, sy[s][i] - r * 0.28, r * 0.30, hi);
        }
    }
    if (speck) {
        for (int s = 0; s < ns; s++) {
            int n = sn[s];
            if (n < 4) continue;
            int pts2[3] = { n / 4, n / 2, (n * 3) / 4 };
            for (int k = 0; k < 3; k++) {
                int i = pts2[k];
                cf_disc(sx[s][i] + 1.0, sy[s][i] + 0.8, 1.15, speck);
            }
        }
    }
}

static void cf_cart_coral_sway(double cx, double by, double scale, const cart_seg_t *segs, int ns,
                               uint16_t fill, uint16_t hi, uint16_t dark, uint16_t outline, uint16_t speck,
                               double tsec, double sway_amp, double sway_phase)
{
    cf_cart_coral_sway_rot(cx, by, scale, segs, ns, fill, hi, dark, outline, speck, tsec, sway_amp, sway_phase, 0.0);
}

static void cf_cart_coral(double cx, double by, double scale, const cart_seg_t *segs, int ns,
                          uint16_t fill, uint16_t hi, uint16_t dark, uint16_t outline, uint16_t speck)
{
    cf_cart_coral_sway_rot(cx, by, scale, segs, ns, fill, hi, dark, outline, speck, 0.0, 0.0, 0.0, 0.0);
}

/* 波浪水草叶片：粗黑描边 + 亮绿渐变叶片 + 中间叶脉 + 高光 */
static void cf_cart_blade(double bx, double by, const double *ptsx, const double *ptsy, int npt,
                          double width, uint16_t fill, uint16_t hi, uint16_t dark, uint16_t outline, double ow)
{
    double dx[36], dy[36];
    int samples = 15 / (npt > 1 ? npt - 1 : 1);
    if (samples < 3) samples = 3;
    if (samples > 7) samples = 7;
    int n = cf_catmull(ptsx, ptsy, npt, samples, dx, dy, 36);
    if (n < 3) return;
    if (n > 16) n = 16;
    int opoly[64], ipoly[64];
    double lx[16], ly[16], rx[16], ry[16], ww[16];
    for (int i = 0; i < n; i++) {
        double t = (double)i / (n - 1);
        int ia = i > 0 ? i - 1 : 0, ib = i < n - 1 ? i + 1 : n - 1;
        double tx = dx[ib] - dx[ia], ty = dy[ib] - dy[ia];
        double ln = sqrt(tx * tx + ty * ty);
        if (ln < 0.001) ln = 1.0;
        double nx = -ty / ln, ny = tx / ln;
        double prof = pow(sin(3.14159265358979323846 * (0.12 + 0.86 * t)), 0.62) *
                      (0.92 + 0.15 * sin(t * 3.14159265358979323846 * 2.2));
        if (prof < 0.0) prof = 0.0;
        ww[i] = width * (prof < 0.12 ? 0.12 : prof) * 0.5;
        lx[i] = dx[i] + nx * ww[i]; ly[i] = dy[i] + ny * ww[i];
        rx[i] = dx[i] - nx * ww[i]; ry[i] = dy[i] - ny * ww[i];
    }
    int np = 0;
    for (int i = 0; i < n; i++) {
        opoly[np * 2] = iround(lx[i]); opoly[np * 2 + 1] = iround(ly[i]); np++;
    }
    for (int i = n - 1; i >= 0; i--) {
        if (np >= 32) break;
        opoly[np * 2] = iround(rx[i]); opoly[np * 2 + 1] = iround(ry[i]); np++;
    }
    aq_poly(opoly, np, outline, 255);
    np = 0;
    for (int i = 0; i < n; i++) {
        double t = (double)i / (n - 1);
        int ia = i > 0 ? i - 1 : 0, ib = i < n - 1 ? i + 1 : n - 1;
        double tx = dx[ib] - dx[ia], ty = dy[ib] - dy[ia];
        double ln = sqrt(tx * tx + ty * ty);
        if (ln < 0.001) ln = 1.0;
        double nx = -ty / ln, ny = tx / ln;
        double prof = pow(sin(3.14159265358979323846 * (0.12 + 0.86 * t)), 0.62) *
                      (0.92 + 0.15 * sin(t * 3.14159265358979323846 * 2.2));
        if (prof < 0.0) prof = 0.0;
        double w = width * (prof < 0.12 ? 0.12 : prof) * 0.5 - ow;
        if (w < 0.6) w = 0.6;
        ipoly[np * 2] = iround(dx[i] + nx * w); ipoly[np * 2 + 1] = iround(dy[i] + ny * w); np++;
    }
    for (int i = n - 1; i >= 0; i--) {
        if (np >= 32) break;
        double t = (double)i / (n - 1);
        int ia = i > 0 ? i - 1 : 0, ib = i < n - 1 ? i + 1 : n - 1;
        double tx = dx[ib] - dx[ia], ty = dy[ib] - dy[ia];
        double ln = sqrt(tx * tx + ty * ty);
        if (ln < 0.001) ln = 1.0;
        double nx = -ty / ln, ny = tx / ln;
        double prof = pow(sin(3.14159265358979323846 * (0.12 + 0.86 * t)), 0.62) *
                      (0.92 + 0.15 * sin(t * 3.14159265358979323846 * 2.2));
        if (prof < 0.0) prof = 0.0;
        double w = width * (prof < 0.12 ? 0.12 : prof) * 0.5 - ow;
        if (w < 0.6) w = 0.6;
        ipoly[np * 2] = iround(dx[i] - nx * w); ipoly[np * 2 + 1] = iround(dy[i] - ny * w); np++;
    }
    aq_poly(ipoly, np, fill, 255);
    /* central vein + left highlight */
    for (int i = 0; i < n - 1; i += 2)
        cf_line_d(dx[i], dy[i], dx[i + 1], dy[i + 1], 1, dark);
    for (int i = 2; i < n - 3; i++) {
        int ia = i - 1, ib = i + 1;
        double tx = dx[ib] - dx[ia], ty = dy[ib] - dy[ia];
        double ln = sqrt(tx * tx + ty * ty);
        if (ln < 0.001) ln = 1.0;
        double nx = -ty / ln, ny = tx / ln;
        cf_disc(dx[i] + nx * width * 0.16, dy[i] + ny * width * 0.16, 0.62, hi);
    }
    (void)bx; (void)by;
}

static void cf_cart_seaweed_group(double bx, double by, int n, double hmin, double hmax,
                                  double spread, uint32_t seed,
                                  uint16_t dark, uint16_t fill, uint16_t bright, uint16_t hi,
                                  double detail)
{
    cf_rng_t rng = { seed ? seed : 1u };
    for (int i = 0; i < n; i++) {
        double u = (((double)i + 0.5) / n) * 2.0 - 1.0;
        double bx0 = bx + u * spread * 0.38;
        double hh = hmin + (hmax - hmin) * (0.4 + 0.6 * cf_randf(&rng));
        double lean = u * hmax * (0.30 + 0.16 * cf_randf(&rng)) + (cf_randf(&rng) - 0.5) * 6.0;
        double phase = cf_randf(&rng) * 6.283185307179586;
        double hw = (5.2 + 2.4 * cf_randf(&rng)) * (0.82 + hmax / 150.0) * detail;
        double px[5], py[5];
        px[0] = bx0; py[0] = by;
        px[1] = bx0 + lean * 0.22 + sin(phase) * 3.0; py[1] = by - hh * 0.32;
        px[2] = bx0 + lean * 0.55 - sin(phase + 0.8) * 4.0; py[2] = by - hh * 0.66;
        px[3] = bx0 + lean * 0.88 + sin(phase + 1.4) * 2.5; py[3] = by - hh * 0.93;
        px[4] = bx0 + lean; py[4] = by - hh;
        uint16_t col = (i % 3 == 0) ? cf_mixc(fill, dark, 0.35) :
                       ((i % 2 == 0) ? bright : fill);
        cf_cart_blade(bx, by, px, py, 5, hw, col, hi, cf_mixc(col, dark, 0.55), dark, 1.8 * detail);
    }
}

static void cf_cart_bush(double cx, double by, double size, uint32_t seed,
                         uint16_t dark, uint16_t fill, uint16_t bright, uint16_t hi)
{
    cf_rng_t rng = { seed ? seed : 1u };
    for (int i = 0; i < 9; i++) {
        double a = -3.14159265358979323846 * 0.5 + (i - 4) * 0.20 + (cf_randf(&rng) - 0.5) * 0.10;
        double hh = size * (0.62 + 0.42 * cf_randf(&rng));
        double ex = cx + cos(a) * hh, ey = by + sin(a) * hh;
        double mx = cx + cos(a) * hh * 0.5 + sin(i * 1.7) * 2.6, my = by + sin(a) * hh * 0.5;
        double px[3] = { cx + (i - 4) * 1.0, mx, ex };
        double py[3] = { by, my, ey };
        double hw = size * (0.17 + 0.06 * cf_randf(&rng));
        uint16_t col = (i % 3 == 0) ? cf_mixc(fill, dark, 0.25) : ((i % 2) ? bright : fill);
        cf_cart_blade(cx, by, px, py, 3, hw, col, hi, cf_mixc(col, dark, 0.5), dark, 1.5);
    }
    cf_oval(cx, by - 1, size * 0.22, size * 0.10, dark, 255);
}

static void cf_cart_flower(double cx, double top_y, double r, int n_pet,
                           uint16_t petal, uint16_t petal_hi, uint16_t petal_dark,
                           uint16_t center_col, uint16_t center_hi, uint16_t outline,
                           uint16_t tube_col, uint16_t tube_dark)
{
    double tw = r * 0.44;
    double base_y = top_y + r * 1.28;
    cf_oval(cx, base_y + 1, tw * 1.25, 3.2, RGB565(20, 24, 34), 130);
    for (int k = 0; k < 9; k++) {
        double yy = top_y + r * 0.45 + (base_y - (top_y + r * 0.45)) * (k / 8.0);
        double ww = tw * (0.85 + 0.18 * (k / 8.0));
        cf_oval(cx, yy, ww + 2.0, r * 0.20 + 1.5, outline, 255);
    }
    for (int k = 0; k < 9; k++) {
        double yy = top_y + r * 0.45 + (base_y - (top_y + r * 0.45)) * (k / 8.0);
        double ww = tw * (0.85 + 0.18 * (k / 8.0));
        cf_oval(cx, yy, ww, r * 0.20, tube_col, 255);
    }
    for (int k = 0; k < 4; k++) {
        double px = cx + (-0.5 + 0.34 * k) * tw;
        double py = top_y + r * 0.85 + (k % 2) * r * 0.3;
        cf_oval(px, py, 1.3, 1.8, tube_dark, 255);
    }
    cf_oval(cx - tw * 0.45, top_y + r * 0.85, 1.6, r * 0.35, cf_mixc(tube_col, RGB565(255, 255, 255), 0.45), 255);
    /* petals: outline pass then fill pass */
    for (int pass = 0; pass < 3; pass++) {
        for (int p = 0; p < n_pet; p++) {
            double a = ((double)p / n_pet) * 6.283185307179586 - 3.14159265358979323846 * 0.5 + 0.05;
            for (int k = 0; k < 6; k++) {
                double t = k / 5.0;
                double dist = r * (0.25 + 0.76 * t);
                double bend = sin(t * 3.14159265358979323846) * 0.09 * ((p % 2) ? 1.0 : -1.0);
                double px = cx + cos(a + bend) * dist;
                double py = top_y + sin(a + bend) * dist;
                double rad = r * (0.16 + 0.16 * sin(t * 3.14159265358979323846 * 0.9 + 0.2) + (t > 0.75 ? 0.05 : 0.0));
                if (pass == 0) {
                    cf_disc(px, py, rad + 1.9, outline);
                    cf_disc(px, py, rad + 1.7, outline);
                } else if (pass == 1) {
                    uint16_t col = k < 3 ? petal : cf_mixc(petal, petal_hi, 0.35 + 0.25 * (k - 3));
                    cf_disc(px, py, rad, col);
                    /* vertically compressed fill */
                    cf_disc(px, py, rad * 0.96, col);
                } else {
                    if (k == 5) cf_disc(px - rad * 0.3, py - rad * 0.3, rad * 0.34, petal_hi);
                    if (k == 2) cf_disc(px + rad * 0.25, py + rad * 0.25, rad * 0.38, cf_mixc(petal, petal_dark, 0.45));
                }
            }
        }
    }
    double ro = r * 0.42;
    cf_oval(cx, top_y, ro + 2.0, ro + 2.0, outline, 255);
    cf_oval(cx, top_y, ro, ro, center_col, 255);
    cf_oval(cx - r * 0.12, top_y - r * 0.12, r * 0.19, r * 0.18, center_hi, 255);
    for (int k = 0; k < 7; k++) {
        double a = k * 0.9 + 0.3;
        double rr = r * (0.12 + 0.07 * (k % 3));
        cf_disc(cx + cos(a) * rr, top_y + sin(a) * rr, 1.15, cf_mixc(center_hi, RGB565(255, 255, 255), 0.5));
    }
}

/* 会动的花朵珊瑚：花瓣随水流开合、轻摆，花头轻微摇动 */
static void cf_cart_flower_anim(double cx, double top_y, double r, int n_pet,
                                uint16_t petal, uint16_t petal_hi, uint16_t petal_dark,
                                uint16_t center_col, uint16_t center_hi, uint16_t outline,
                                uint16_t tube_col, uint16_t tube_dark,
                                double tsec, double phase)
{
    double tw = r * 0.44;
    double base_y = top_y + r * 1.28;
    double hx = cx + sin(tsec * 1.15 + phase) * (0.7 + 0.06 * r);
    double ty = top_y + sin(tsec * 1.55 + phase + 0.6) * 0.85;
    double open = 0.5 + 0.5 * sin(tsec * 1.65 + phase * 0.9);
    double pscale = 0.80 + 0.26 * open;
    cf_oval(cx, base_y + 1, tw * 1.25, 3.2, RGB565(20, 24, 34), 130);
    for (int k = 0; k < 9; k++) {
        double frac = k / 8.0;
        double tx = cx + (hx - cx) * (1.0 - frac);
        double yy = ty + r * 0.45 + (base_y - (ty + r * 0.45)) * frac;
        double ww = tw * (0.85 + 0.18 * frac);
        cf_oval(tx, yy, ww + 2.0, r * 0.20 + 1.5, outline, 255);
    }
    for (int k = 0; k < 9; k++) {
        double frac = k / 8.0;
        double tx = cx + (hx - cx) * (1.0 - frac);
        double yy = ty + r * 0.45 + (base_y - (ty + r * 0.45)) * frac;
        double ww = tw * (0.85 + 0.18 * frac);
        cf_oval(tx, yy, ww, r * 0.20, tube_col, 255);
    }
    for (int k = 0; k < 4; k++) {
        double frac = 0.25 + k * 0.12;
        double tx = cx + (hx - cx) * (1.0 - frac);
        double px = tx + (-0.5 + 0.34 * k) * tw;
        double py = ty + r * 0.85 + (k % 2) * r * 0.3;
        cf_oval(px, py, 1.3, 1.8, tube_dark, 255);
    }
    {
        double tx = cx + (hx - cx) * 0.15;
        cf_oval(tx - tw * 0.45, ty + r * 0.85, 1.6, r * 0.35,
                cf_mixc(tube_col, RGB565(255, 255, 255), 0.45), 255);
    }
    /* 花瓣：周期开合 + 每片花瓣独立轻摆 */
    for (int pass = 0; pass < 3; pass++) {
        for (int p = 0; p < n_pet; p++) {
            double base_a = ((double)p / n_pet) * 6.283185307179586
                          - 3.14159265358979323846 * 0.5 + 0.05;
            double sway_a = sin(tsec * 1.45 + phase + p * 0.85) * 0.075;
            double a = base_a + sway_a;
            double p_open = pscale + 0.045 * sin(tsec * 1.9 + phase + p * 1.1);
            for (int k = 0; k < 6; k++) {
                double t = k / 5.0;
                double dist = r * p_open * (0.25 + 0.76 * t);
                double bend = sin(t * 3.14159265358979323846) * 0.09 * ((p % 2) ? 1.0 : -1.0)
                            + sway_a * 0.5;
                double px = hx + cos(a + bend) * dist;
                double py = ty + sin(a + bend) * dist;
                double rad = r * (0.16 + 0.16 * sin(t * 3.14159265358979323846 * 0.9 + 0.2)
                                 + (t > 0.75 ? 0.05 : 0.0)) * (0.94 + 0.08 * open);
                if (pass == 0) {
                    cf_disc(px, py, rad + 1.9, outline);
                    cf_disc(px, py, rad + 1.7, outline);
                } else if (pass == 1) {
                    uint16_t col = k < 3 ? petal : cf_mixc(petal, petal_hi, 0.35 + 0.25 * (k - 3));
                    cf_disc(px, py, rad, col);
                    cf_disc(px, py, rad * 0.96, col);
                } else {
                    if (k == 5) cf_disc(px - rad * 0.3, py - rad * 0.3, rad * 0.34, petal_hi);
                    if (k == 2) cf_disc(px + rad * 0.25, py + rad * 0.25, rad * 0.38,
                                        cf_mixc(petal, petal_dark, 0.45));
                }
            }
        }
    }
    double ro = r * 0.42 * (0.94 + 0.08 * open);
    cf_oval(hx, ty, ro + 2.0, ro + 2.0, outline, 255);
    cf_oval(hx, ty, ro, ro, center_col, 255);
    cf_oval(hx - r * 0.12, ty - r * 0.12, r * 0.19, r * 0.18, center_hi, 255);
    for (int k = 0; k < 7; k++) {
        double a = k * 0.9 + 0.3 + tsec * 0.22;
        double rr = r * (0.12 + 0.07 * (k % 3));
        cf_disc(hx + cos(a) * rr, ty + sin(a) * rr, 1.15,
                cf_mixc(center_hi, RGB565(255, 255, 255), 0.5));
    }
}

static void cf_cart_club_cluster(double cx, double by, double scale,
                                 uint16_t fill, uint16_t hi, uint16_t dark, uint16_t outline, uint32_t seed)
{
    cf_rng_t rng = { seed ? seed : 1u };
    double sx[8][32], sy[8][32];
    int sn[8];
    double w0a[8], w1a[8];
    for (int i = 0; i < 8; i++) {
        double u = (((double)i + 0.5) / 8.0) * 2.0 - 1.0;
        double lean = u * 13.0;
        double hh = (22.0 + 9.0 * cos(u * 1.2)) * (0.86 + 0.22 * cf_randf(&rng));
        double basex = cx + u * 5.0 * scale;
        double px[4], py[4];
        px[0] = basex; py[0] = by;
        px[1] = basex + lean * 0.35 * scale; py[1] = by - hh * 0.48 * scale;
        px[2] = basex + lean * 0.78 * scale; py[2] = by - hh * 0.82 * scale;
        px[3] = basex + lean * scale; py[3] = by - hh * scale;
        cf_dense_seg(px, py, 4, 6, sx[i], sy[i], &sn[i]);
        w0a[i] = (6.8 - fabs(u) * 1.0) * scale;
        w1a[i] = (8.4 - fabs(u) * 0.8) * scale;
    }
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < sn[i]; j++) {
            double t = (double)j / (sn[i] > 1 ? sn[i] - 1 : 1);
            double r = (w0a[i] + (w1a[i] - w0a[i]) * t) * 0.5 + 2.1;
            cf_disc(sx[i][j], sy[i][j], r, outline);
        }
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < sn[i]; j++) {
            double t = (double)j / (sn[i] > 1 ? sn[i] - 1 : 1);
            double r = (w0a[i] + (w1a[i] - w0a[i]) * t) * 0.5;
            cf_disc(sx[i][j], sy[i][j], r, fill);
            if (r > 2.2) {
                cf_disc(sx[i][j] - r * 0.24, sy[i][j] - r * 0.26, r * 0.30, hi);
                cf_disc(sx[i][j] + r * 0.28, sy[i][j] + r * 0.24, r * 0.36, cf_mixc(fill, dark, 0.35));
            }
        }
    for (int i = 0; i < 5; i++) {
        double px = cx + (cf_randf(&rng) * 2 - 1) * 12 * scale;
        double py = by - (10 + cf_randf(&rng) * 14) * scale;
        cf_disc(px, py, 1.2, dark);
    }
}

static void cf_cart_pebble(double x, double y, double rx, double ry, uint16_t col, uint16_t hi, uint16_t outline)
{
    cf_oval(x, y + ry * 0.35, rx * 1.08, ry * 0.55, RGB565(90, 74, 54), 120);
    cf_oval(x, y, rx + 1.8, ry + 1.8, outline, 255);
    cf_oval(x, y, rx, ry, col, 255);
    cf_oval(x - rx * 0.28, y - ry * 0.30, rx * 0.34, ry * 0.28, hi, 220);
    cf_oval(x + rx * 0.25, y + ry * 0.25, rx * 0.38, ry * 0.30, cf_mixc(col, outline, 0.28), 150);
}

static void cf_cart_grass_tuft(double bx, double by, int n, double hmin, double hmax, uint32_t seed,
                               uint16_t dark, uint16_t fill, uint16_t bright, uint16_t hi)
{
    cf_rng_t rng = { seed ? seed : 1u };
    for (int i = 0; i < n; i++) {
        double u = (((double)i + 0.5) / n) * 2.0 - 1.0;
        double bx0 = bx + u * 5.0;
        double hh = hmin + (hmax - hmin) * cf_randf(&rng);
        double lean = u * hh * 0.35 + (cf_randf(&rng) - 0.5) * 3.0;
        double px[4] = { bx0, bx0 + lean * 0.35, bx0 + lean * 0.75, bx0 + lean };
        double py[4] = { by, by - hh * 0.45, by - hh * 0.80, by - hh };
        cf_cart_blade(bx, by, px, py, 4, 3.4, (i % 2) ? fill : bright, hi,
                      cf_mixc(fill, dark, 0.5), dark, 1.4);
    }
}

/* 动态海草：叶尖随时间轻柔摆动，水草更长 */
/* 动态海草：S 形软弯 + 叶尖随水流飘动 */
static void cf_cart_seaweed_group_anim(double bx, double by, int n, double hmin, double hmax,
                                       double spread, uint32_t seed,
                                       uint16_t dark, uint16_t fill, uint16_t bright, uint16_t hi,
                                       double detail, double tsec, double swing, double speed)
{
    cf_rng_t rng = { seed ? seed : 1u };
    for (int i = 0; i < n; i++) {
        double u = (((double)i + 0.5) / n) * 2.0 - 1.0;
        double bx0 = bx + u * spread * 0.38;
        double hh = hmin + (hmax - hmin) * (0.4 + 0.6 * cf_randf(&rng));
        double lean = u * hmax * (0.30 + 0.16 * cf_randf(&rng)) + (cf_randf(&rng) - 0.5) * 6.0;
        double phase = cf_randf(&rng) * 6.283185307179586;
        double hw = (5.2 + 2.4 * cf_randf(&rng)) * (0.82 + hmax / 150.0) * detail;
        /* 弯曲弧度完全沿用「小丑鱼鱼缸」水草：整体向一侧倾斜 + 三点轻微回摆，再叠加柔和的水流飘动 */
        double px[5], py[5];
        static const double tsv[5] = { 0.0, 0.32, 0.66, 0.93, 1.0 };
        static const double lfv[5] = { 0.0, 0.22, 0.55, 0.88, 1.0 };
        for (int k = 0; k < 5; k++) {
            double t = tsv[k];
            double base_x;
            if (k == 0) base_x = bx0;
            else if (k == 1) base_x = bx0 + lean * lfv[k] + sin(phase) * 3.0;
            else if (k == 2) base_x = bx0 + lean * lfv[k] - sin(phase + 0.8) * 4.0;
            else if (k == 3) base_x = bx0 + lean * lfv[k] + sin(phase + 1.4) * 2.5;
            else base_x = bx0 + lean;
            double sway = sin(tsec * speed + phase + t * 2.2) * (swing * 0.45) * pow(t, 1.4)
                        + sin(tsec * speed * 0.6 + phase * 1.2 + t * 3.4) * (swing * 0.14) * pow(t, 1.8);
            px[k] = base_x + sway;
            py[k] = by - hh * t;
        }
        uint16_t col = (i % 3 == 0) ? cf_mixc(fill, dark, 0.35) :
                       ((i % 2 == 0) ? bright : fill);
        cf_cart_blade(bx, by, px, py, 5, hw, col, hi, cf_mixc(col, dark, 0.55), dark, 1.7 * detail);
    }
}

/* 沙地上的小水草：3~5 片矮小弯叶，会随水轻摆 */
static void cf_cart_small_grass(double bx, double by, int n, double hmax, uint32_t seed,
                                uint16_t dark, uint16_t fill, uint16_t bright, uint16_t hi,
                                double tsec)
{
    cf_rng_t rng = { seed ? seed : 1u };
    for (int i = 0; i < n; i++) {
        double u = (((double)i + 0.5) / n) * 2.0 - 1.0;
        double bx0 = bx + u * 3.4;
        double hh = hmax * (0.55 + 0.45 * cf_randf(&rng));
        double lean = u * hh * 0.42 + (cf_randf(&rng) - 0.5) * 2.0;
        double phase = cf_randf(&rng) * 6.283185307179586;
        double px[4], py[4];
        for (int k = 0; k < 4; k++) {
            double t = k / 3.0;
            double sway = sin(tsec * 1.8 + phase + t * 2.0) * 1.8 * t * t;
            px[k] = bx0 + lean * pow(t, 1.35) + sway + sin(phase + t * 3.0) * 1.1 * t;
            py[k] = by - hh * t;
        }
        uint16_t col = (i % 3 == 0) ? cf_mixc(fill, dark, 0.25) :
                       ((i % 2 == 0) ? bright : fill);
        cf_cart_blade(bx, by, px, py, 4, 2.7, col, hi, cf_mixc(col, dark, 0.5), dark, 1.2);
    }
}

/* 贝壳：双壳绕底部铰链一张一合，张开时露出浅色内壁和珍珠 */
static void cf_cart_clam(double cx, double by, double size, double tsec, double phase,
                         uint16_t shell, uint16_t shell_hi, uint16_t shell_dark,
                         uint16_t outline, uint16_t inner, uint16_t pearl)
{
    double open = 0.08 + 0.42 * (0.5 + 0.5 * sin(tsec * 1.9 + phase));
    double hy = by - size * 0.18;
    cf_oval(cx, by + 0.5, size * 1.15, size * 0.28, RGB565(4, 10, 20), 140);
    /* 张开时可见的软体 / 珍珠 */
    if (open > 0.16) {
        double shown = (open - 0.16) / 0.34;
        cf_oval(cx, hy - size * 0.48, size * 0.42 * shown, size * 0.40 * shown, inner, 255);
        cf_oval(cx - size * 0.08, hy - size * 0.58, size * 0.20 * shown, size * 0.19 * shown, pearl, 255);
        cf_oval(cx - size * 0.14, hy - size * 0.65, size * 0.07 * shown, size * 0.065 * shown,
                RGB565(255, 255, 255), 230);
    }
    for (int side = -1; side <= 1; side += 2) {
        double ac = -3.14159265358979323846 * 0.5 + side * open;
        double hw = 0.62;
        for (int pass = 0; pass < 2; pass++) {
            double R = size + (pass == 0 ? 1.7 : 0.0);
            int pt[24], np = 0;
            pt[np * 2] = iround(cx); pt[np * 2 + 1] = iround(hy); np++;
            for (int k = 0; k <= 8; k++) {
                double a = ac - hw + (hw * 2.0) * (k / 8.0);
                double rr = R * (1.0 + 0.045 * sin(k * 2.2));
                pt[np * 2] = iround(cx + cos(a) * rr);
                pt[np * 2 + 1] = iround(hy + sin(a) * rr);
                if (np < 11) np++;
            }
            aq_poly(pt, np, pass == 0 ? outline : shell, 255);
        }
        /* 壳面放射纹 + 上缘高光 */
        for (int k = 1; k <= 4; k++) {
            double a = ac - hw * 0.72 + (hw * 1.44) * (k / 5.0);
            cf_line_d(cx + cos(a) * size * 0.20, hy + sin(a) * size * 0.20,
                      cx + cos(a) * size * 0.86, hy + sin(a) * size * 0.86, 1,
                      cf_mixc(shell, shell_dark, 0.55));
        }
        double a2 = ac - 0.12;
        cf_line_d(cx + cos(a2) * size * 0.32, hy + sin(a2) * size * 0.32,
                  cx + cos(a2) * size * 0.82, hy + sin(a2) * size * 0.82, 1, shell_hi);
    }
}

/* 圆球气泡珊瑚（用于左侧礁石，增加珊瑚种类） */
static void cf_aq_bubble_coral(double cx, double by, double scale, double tsec, double phase,
                               uint16_t fill, uint16_t hi, uint16_t dark, uint16_t outline)
{
    static const double bx[11] = { 0, -7, 7, -5, 5, 0, -10, 10, -4, 5, 0 };
    static const double byy[11] = { -6, -7, -7, -13, -13, -16, -12, -12, -21, -20, -24 };
    static const double br[11] = { 6.2, 5.4, 5.4, 5.8, 5.8, 6.4, 4.6, 4.6, 5.0, 4.8, 4.6 };
    cf_oval(cx, by + 0.5, 11.5 * scale, 3.2 * scale, RGB565(4, 10, 20), 130);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < 11; i++) {
            double wobx = sin(tsec * 1.8 + phase + i * 0.9) * 0.8 * scale;
            double woby = sin(tsec * 1.4 + phase * 0.7 + i * 1.3) * 0.5 * scale;
            double x = cx + bx[i] * scale + wobx;
            double y = by + byy[i] * scale + woby;
            double r = br[i] * scale;
            if (pass == 0) {
                cf_oval(x, y, r + 1.7, r + 1.7, outline, 255);
            } else {
                cf_oval(x, y, r, r, (i % 3 == 0) ? cf_mixc(fill, dark, 0.28) : fill, 255);
                cf_oval(x - r * 0.28, y - r * 0.30, r * 0.40, r * 0.34, hi, 180);
                cf_oval(x - r * 0.42, y - r * 0.44, r * 0.14, r * 0.12, RGB565(255, 255, 255), 160);
            }
        }
    }
}

/* 脑珊瑚：圆润半球迷宫纹，轻微呼吸 */
static void cf_aq_brain_coral(double cx, double by, double rx, double ry, double tsec, double phase,
                              uint16_t outline, uint16_t dark, uint16_t mid, uint16_t light, uint16_t ridge)
{
    double br = 1.0 + 0.04 * sin(tsec * 1.55 + phase);
    double cy = by - ry * 0.88;
    double sx = rx * br, sy = ry * br;
    cf_oval(cx, by + 0.5, rx * 1.15, 3.0, RGB565(4, 10, 20), 130);
    cf_oval(cx, cy, sx + 1.8, sy + 1.8, outline, 255);
    cf_oval(cx, cy, sx, sy, dark, 255);
    cf_oval(cx - sx * 0.06, cy - sy * 0.08, sx * 0.92, sy * 0.88, mid, 255);
    cf_oval(cx - sx * 0.24, cy - sy * 0.30, sx * 0.46, sy * 0.34, light, 160);
    double shift = 0.16 * sin(tsec * 1.3 + phase);
    for (int k = 0; k < 4; k++) {
        double sc = 0.80 - k * 0.17;
        double px[25], py[25];
        int nseg = 24;
        for (int j = 0; j <= nseg; j++) {
            double th = 2.0 * 3.14159265358979323846 * j / nseg;
            double rr = sc * (1.0 + 0.10 * sin(5 * th + k * 1.5 + shift * 4.0) + 0.04 * sin(9 * th + phase));
            px[j] = cx + cos(th) * sx * rr;
            py[j] = cy + sin(th) * sy * rr;
        }
        for (int j = 0; j < nseg; j++) cf_line_d(px[j], py[j], px[j + 1], py[j + 1], 1, dark);
        for (int j = 0; j < nseg; j++) cf_line_d(px[j], py[j] - 0.8, px[j + 1], py[j + 1] - 0.8, 1, ridge);
    }
    cf_oval(cx - sx * 0.22, cy - sy * 0.30, sx * 0.20, sy * 0.16, light, 140);
}

/* 纽扣珊瑚小丛：圆润小触手盘，轻轻扭动 */
static void cf_aq_zoa_cluster(double cx, double cy, double rx, double ry, int n, uint32_t seed,
                              double tsec, double phase,
                              uint16_t outline, uint16_t base_col,
                              uint16_t ring, uint16_t center,
                              uint16_t ring2, uint16_t center2)
{
    cf_rng_t rng = { seed ? seed : 1u };
    cf_oval(cx, cy + 1.0, rx * 0.95, ry * 0.75, RGB565(4, 10, 20), 120);
    cf_oval(cx, cy, rx + 1.6, ry + 1.6, outline, 255);
    cf_oval(cx, cy, rx, ry, base_col, 255);
    double base_r = (rx < ry ? rx : ry) * 0.44;
    for (int i = 0; i < n; i++) {
        double a = cf_randf(&rng) * 6.283185307179586;
        double rr = sqrt(cf_randf(&rng)) * 0.72;
        double bx = cx + cos(a) * rx * rr;
        double by = cy + sin(a) * ry * rr;
        double r = base_r * (0.85 + 0.30 * cf_randf(&rng));
        double wob = sin(tsec * 2.0 + phase + i * 0.9) * 0.4;
        double px = bx + wob, py = by + cos(tsec * 1.6 + phase + i) * 0.2;
        int use2 = (i % 3 == 0);
        uint16_t rc = use2 ? ring2 : ring;
        uint16_t cc = use2 ? center2 : center;
        cf_oval(px, py, r + 1.2, r * 0.92 + 1.2, outline, 255);
        cf_oval(px, py, r, r * 0.92, rc, 255);
        cf_oval(px - r * 0.10, py - r * 0.08, r * 0.52, r * 0.46, cc, 255);
        cf_oval(px - r * 0.32, py - r * 0.32, r * 0.22, r * 0.19, cf_mixc(cc, RGB565(255, 255, 255), 0.45), 180);
    }
}

/* 电子鱼缸造景：左右后景高草 + 中央开阔水域，高度有高有矮 */
static void aq_draw_background_plants(double tsec)
{
    /* 水草颜色整体压深 */
    uint16_t sea_d = RGB565(4, 28, 22);
    uint16_t sea_f = RGB565(10, 62, 34);
    uint16_t sea_b = RGB565(20, 92, 42);
    uint16_t sea_h = RGB565(62, 126, 64);
    uint16_t sea_fb = cf_mixc(sea_f, sea_d, 0.45);
    uint16_t sea_bb = cf_mixc(sea_b, sea_f, 0.48);
    /* 左边后景水草只增加高度，保持原有样式与弯曲方式 */
    /* 后景水草整体再密一点：左后保持高挑，左右内侧和右后各补少量叶片 */
    cf_cart_seaweed_group_anim(50, 229, 7, 176, 226, 30, 921, sea_d, sea_fb, sea_bb, sea_h, 0.94, tsec, 15.0, 1.05);
    cf_cart_seaweed_group_anim(116, 229, 3, 100, 146, 18, 922, sea_d, sea_fb, sea_bb, sea_h, 0.88, tsec, 12.0, 1.12);
    cf_cart_seaweed_group_anim(286, 229, 3, 100, 144, 18, 924, sea_d, sea_fb, sea_bb, sea_h, 0.88, tsec, 12.0, 1.12);
    cf_cart_seaweed_group_anim(352, 229, 6, 130, 198, 30, 925, sea_d, sea_fb, sea_bb, sea_h, 0.94, tsec, 15.0, 1.05);
}

/* 中层稀疏水草：比后景矮、比前景高，用来让部分小鱼在草间穿梭 */
static void aq_draw_midground_plants(double tsec)
{
    uint16_t sea_d = RGB565(4, 30, 24);
    uint16_t sea_f = RGB565(12, 66, 36);
    uint16_t sea_b = RGB565(24, 98, 44);
    uint16_t sea_h = RGB565(68, 136, 68);
    /* 中间不再放中层水草，只在左右各留一根让小鱼偶尔从后面穿过 */
    cf_cart_seaweed_group_anim(140, 230, 1, 88, 108, 4, 941, sea_d, sea_f, sea_b, sea_h, 0.72, tsec, 7.5, 1.30);
    cf_cart_seaweed_group_anim(304, 230, 1, 88, 108, 4, 943, sea_d, sea_f, sea_b, sea_h, 0.72, tsec, 7.5, 1.30);
}

/* 闪千手珊瑚：小丛，触手一张一合、亮点一闪一闪，贴在左侧主石轮廓上 */
static void cf_aq_pulsing_xenia(double cx, double by, double scale, double tsec, double phase,
                                uint16_t outline, uint16_t stalk, uint16_t stalk_hi,
                                uint16_t tip, uint16_t spark)
{
    double px[9], py[9];
    double heights[9] = { 10.0, 13.5, 12.0, 15.0, 11.0, 14.0, 9.5, 13.0, 10.5 };
    double fans[9] = { -10.5, -7.6, -5.0, -2.0, 0.5, 3.4, 6.2, 8.8, 11.2 };
    /* 附着底座 */
    cf_oval(cx, by + 0.8, 7.2 * scale, 2.6 * scale, RGB565(4, 12, 26), 135);
    cf_oval(cx - 0.5, by, 5.2 * scale, 2.2 * scale, outline, 255);
    for (int i = 0; i < 9; i++) {
        double p = sin(tsec * 2.2 + phase + i * 0.85);
        double open = 0.5 + 0.5 * p;
        double bend = sin(tsec * 1.3 + phase + i * 0.6) * 1.0;
        double base_x = cx + (i - 4) * 0.55 * scale;
        double tip_x = cx + (fans[i] + bend) * scale;
        double tip_y = by - heights[i] * scale * (0.88 + 0.14 * open);
        /* 柔软弯曲的触手茎：分 4 段 */
        double prev_x = base_x, prev_y = by - 1.0;
        for (int k = 1; k <= 4; k++) {
            double t = k / 4.0;
            double xx = base_x + (tip_x - base_x) * (t * t * 0.85 + t * 0.15)
                      + sin(t * 3.14159265358979323846) * (fans[i] * 0.12) * scale;
            double yy = by - 1.0 + (tip_y - (by - 1.0)) * t;
            cf_line_d(prev_x, prev_y, xx, yy, 2, outline);
            cf_line_d(prev_x, prev_y, xx, yy, 1, k < 2 ? stalk : stalk_hi);
            prev_x = xx; prev_y = yy;
        }
        px[i] = prev_x; py[i] = prev_y;
        /* 顶端水螅体：张开时呈星形亮手，闭合时缩成小点，形成一闪一闪 */
        if (open > 0.28) {
            double rad = (1.8 + 1.5 * open) * scale;
            int arm_n = (open > 0.68) ? 6 : 4;
            for (int a = 0; a < arm_n; a++) {
                double ang = a * (6.283185307179586 / arm_n) + i * 0.5 + tsec * 0.3;
                double ex = prev_x + cos(ang) * (rad + 1.3);
                double ey = prev_y + sin(ang) * (rad + 1.0);
                cf_line_d(prev_x, prev_y, ex, ey, 1, tip);
                if (open > 0.68) cf_disc(ex, ey, 0.85, spark);
            }
            cf_disc(prev_x, prev_y, 1.0 + 0.4 * open, tip);
            if (open > 0.6) cf_disc(prev_x, prev_y, 0.65, spark);
        } else {
            cf_disc(prev_x, prev_y, 1.1 * scale, stalk_hi);
        }
        /* 闪烁的星点，周期性出现 */
        double tw = sin(tsec * 3.1 + phase * 1.7 + i * 1.9);
        if (tw > 0.72) {
            double sx = prev_x + cos(i * 2.1) * 2.2, sy = prev_y - fabs(sin(i * 1.3)) * 2.0;
            cf_line_d(sx - 1.4, sy, sx + 1.4, sy, 1, spark);
            cf_line_d(sx, sy - 1.4, sx, sy + 1.4, 1, spark);
            cf_disc(sx, sy, 0.8, RGB565(255, 255, 255));
        }
    }
}

/* 火柴头（火炬）珊瑚：柔软弯曲的触手 + 圆鼓鼓的亮色触手尖，随水轻摆，不生硬 */
static void cf_aq_torch_coral(double cx, double base_y, double scale, double tsec, double phase,
                              uint16_t outline, uint16_t base_col, uint16_t stalk,
                              uint16_t body_hi, uint16_t tip, uint16_t spark)
{
    /* 附着处与肉质基座 */
    cf_oval(cx, base_y + 0.8, 8.5 * scale, 2.8 * scale, RGB565(4, 12, 26), 130);
    cf_oval(cx, base_y, 6.4 * scale + 1.6, 3.6 * scale + 1.6, outline, 255);
    cf_oval(cx, base_y, 6.4 * scale, 3.6 * scale, base_col, 255);
    cf_oval(cx - 1.2 * scale, base_y - 0.8 * scale, 3.6 * scale, 1.7 * scale,
            cf_mixc(base_col, body_hi, 0.35), 210);

    int total = 10;
    for (int i = 0; i < total; i++) {
        int inner = (i >= 8);
        double u = inner ? ((i - 8) - 0.5) * 0.55 : (((double)i / 7.0) * 2.0 - 1.0);
        double bx = cx + u * 3.6 * scale;
        double by = base_y - (0.6 + 0.6 * sin(i * 1.7)) * scale;
        double wphase = phase + i * 0.72;
        /* 外侧触手更向外舒展，内侧短一些；长度错落 */
        double lean = u * (inner ? 0.36 : 0.78) + 0.10 * sin(wphase * 0.7);
        double len = (inner ? 8.0 + 2.0 * (i - 8) : 13.0 + 4.2 * cos(u * 1.15) + 1.8 * sin(i * 2.1 + phase))
                   * scale;
        double s1 = sin(tsec * 1.55 + wphase) * (2.3 * scale);
        double s2 = sin(tsec * 1.05 + wphase * 1.4 + 0.8) * (1.2 * scale);
        double tipx = bx + sin(lean) * len * 0.82 + s1 + s2;
        double tipy = by - cos(lean) * len * 0.92 + fabs(u) * len * 0.10
                    + sin(tsec * 1.25 + wphase * 1.1) * 0.9 * scale;
        /* 三次贝塞尔让触手先弯再托起，触手尖带一点柔软回摆 */
        double p1x = bx + sin(lean) * len * 0.18 - sin(wphase) * 1.2 * scale;
        double p1y = by - cos(lean) * len * 0.38;
        double p2x = bx + sin(lean) * len * 0.68 + s1 * 0.45 + sin(wphase + 1.0) * 1.4 * scale;
        double p2y = by - cos(lean) * len * 0.78;
        double px[9], py[9];
        for (int k = 0; k < 9; k++) {
            double t = k / 8.0;
            double mt = 1.0 - t;
            px[k] = mt * mt * mt * bx + 3 * mt * mt * t * p1x + 3 * mt * t * t * p2x + t * t * t * tipx;
            py[k] = mt * mt * mt * by + 3 * mt * mt * t * p1y + 3 * mt * t * t * p2y + t * t * t * tipy;
        }
        /* 先描边再填充，形成粗描边卡通感 */
        for (int k = 0; k < 9; k++) {
            double t = k / 8.0;
            double r = (1.85 - 0.55 * t) * scale + 0.95;
            cf_disc(px[k], py[k], r, outline);
        }
        for (int k = 0; k < 9; k++) {
            double t = k / 8.0;
            double r = (1.85 - 0.55 * t) * scale;
            uint16_t col;
            if (t < 0.45) col = cf_mixc(stalk, body_hi, t / 0.45 * 0.65);
            else if (t < 0.8) col = cf_mixc(stalk, body_hi, 0.65 + (t - 0.45) / 0.35 * 0.35);
            else col = cf_mixc(body_hi, tip, (t - 0.8) / 0.2 * 0.7);
            cf_disc(px[k], py[k], r, col);
        }
        /* 触手尖的火柴头小球：深色描边 + 亮色球体 + 高光，轻轻上下弹动 */
        double bob = sin(tsec * 2.1 + wphase * 1.6) * 0.55 * scale;
        double tipr = (inner ? 2.0 : 2.35) * scale;
        cf_oval(tipx, tipy + bob, tipr + 1.15, tipr * 0.92 + 1.15, outline, 255);
        cf_oval(tipx, tipy + bob, tipr, tipr * 0.92, tip, 255);
        cf_oval(tipx - tipr * 0.28, tipy + bob - tipr * 0.28, tipr * 0.36, tipr * 0.32, spark, 230);
    }
}

/* 中景珊瑚：全部长在礁石上，按石面方向倾斜，大小与种类各有区别 */
static void aq_optimize_plants_corals(double tsec)
{
    uint16_t o_f = cf_mixc(RGB565(255, 142, 44), RGB565(18, 42, 60), 0.12);
    uint16_t o_h = cf_mixc(RGB565(255, 204, 112), RGB565(18, 42, 60), 0.10);
    uint16_t o_d = RGB565(170, 68, 28), o_o = RGB565(66, 30, 22);
    uint16_t p_f = cf_mixc(RGB565(246, 102, 148), RGB565(18, 42, 60), 0.12);
    uint16_t p_h = cf_mixc(RGB565(255, 176, 204), RGB565(18, 42, 60), 0.10);
    uint16_t p_d = RGB565(164, 48, 96), p_o = RGB565(64, 22, 46);
    uint16_t y_f = cf_mixc(RGB565(255, 212, 52), RGB565(18, 42, 60), 0.12);
    uint16_t y_h = cf_mixc(RGB565(255, 242, 150), RGB565(18, 42, 60), 0.10);
    uint16_t y_d = RGB565(170, 116, 22), y_o = RGB565(70, 44, 16);

    /* 分叉珊瑚：长在左右礁石不同坡面，大小与倾斜角度不同 */
    cf_oval(64, 185, 20, 4.8, RGB565(4, 12, 26), 140);
    cf_cart_coral_sway_rot(64, 184, 0.58, TPL_ORANGE, 9, o_f, o_h, o_d, o_o,
                           RGB565(196, 90, 38), tsec, 2.8, 0.4, 12.0);
    cf_oval(348, 187, 14, 3.8, RGB565(4, 12, 26), 135);
    cf_cart_coral_sway_rot(348, 186, 0.45, TPL_PINK, 8, p_f, p_h, p_d, p_o,
                           RGB565(196, 68, 112), tsec, 2.1, 1.7, -14.0);
    cf_oval(314, 207, 16, 4.2, RGB565(4, 12, 26), 130);
    cf_cart_coral_sway_rot(314, 206, 0.44, TPL_YELLOW, 9, y_f, y_h, y_d, y_o,
                           RGB565(196, 144, 34), tsec, 2.3, 2.9, 9.0);

    /* 左侧高主石：小花珊瑚、圆球珊瑚丛、脑珊瑚、气泡珊瑚、纽扣珊瑚，大小错落 */
    cf_oval(46, 154, 9.5, 3.0, RGB565(4, 12, 26), 135);
    cf_cart_flower_anim(46, 148, 5.8, 8, cf_mixc(RGB565(250, 148, 168), RGB565(18, 42, 60), 0.10),
                        RGB565(255, 220, 228), RGB565(190, 74, 108),
                        RGB565(255, 208, 64), RGB565(255, 246, 170), RGB565(62, 24, 38),
                        RGB565(228, 108, 132), RGB565(160, 56, 84), tsec, 0.4);
    cf_oval(88, 174, 11, 3.2, RGB565(4, 12, 26), 125);
    cf_cart_club_cluster(88, 172, 0.30, cf_mixc(RGB565(242, 214, 48), RGB565(18, 42, 60), 0.12),
                         RGB565(255, 246, 150), RGB565(160, 114, 22), RGB565(52, 36, 16), 941);
    cf_oval(32, 181, 11, 3.4, RGB565(4, 12, 26), 125);
    cf_cart_flower_anim(32, 173, 7.0, 9, cf_mixc(RGB565(190, 140, 250), RGB565(18, 42, 60), 0.12),
                        RGB565(232, 208, 255), RGB565(120, 68, 190),
                        RGB565(255, 220, 96), RGB565(255, 248, 180), RGB565(44, 24, 74),
                        RGB565(150, 96, 214), RGB565(98, 54, 160), tsec, 1.7);
    /* 新增：紫色小脑珊瑚（左上坡面） */
    cf_oval(76, 155, 9.5, 2.8, RGB565(4, 12, 26), 125);
    cf_aq_brain_coral(76, 155, 8.6, 6.4, tsec, 0.6,
                      RGB565(38, 22, 60), RGB565(64, 36, 104), RGB565(134, 90, 190),
                      RGB565(198, 168, 242), RGB565(232, 214, 255));
    /* 新增：蓝色小气泡珊瑚（左下坡面） */
    cf_oval(104, 195, 9, 2.6, RGB565(4, 12, 26), 120);
    cf_aq_bubble_coral(104, 194, 0.34, tsec, 1.4,
                       cf_mixc(RGB565(84, 160, 232), RGB565(18, 42, 60), 0.12),
                       RGB565(154, 214, 250), RGB565(34, 80, 150), RGB565(14, 34, 76));
    /* 新增：粉绿纽扣珊瑚小丛（左侧低处） */
    cf_oval(49, 203, 8.5, 2.4, RGB565(4, 12, 26), 115);
    cf_aq_zoa_cluster(49, 202, 7.4, 5.0, 6, 3001, tsec, 2.2,
                      RGB565(34, 16, 40), RGB565(46, 34, 62),
                      RGB565(232, 112, 170), RGB565(146, 226, 110),
                      RGB565(116, 200, 96), RGB565(255, 218, 96));

    /* 右侧礁石：一朵较小的橙花珊瑚 */
    cf_oval(368, 202, 9, 3.0, RGB565(4, 12, 26), 120);
    cf_cart_flower_anim(368, 194, 5.2, 8, cf_mixc(RGB565(255, 170, 96), RGB565(18, 42, 60), 0.10),
                        RGB565(255, 224, 178), RGB565(196, 102, 44),
                        RGB565(255, 226, 92), RGB565(255, 250, 190), RGB565(74, 40, 18),
                        RGB565(238, 126, 78), RGB565(178, 70, 44), tsec, 2.8);
    /* 左侧主石轮廓边缘：沿石头上缘往顶部延伸的一串闪千手珊瑚小丛，一闪一闪 */
    cf_aq_pulsing_xenia(22, 151, 0.50, tsec, 1.8,
                        RGB565(16, 40, 44), RGB565(46, 132, 120), RGB565(96, 196, 170),
                        RGB565(150, 240, 210), RGB565(240, 255, 250));
    cf_aq_pulsing_xenia(28, 137, 0.60, tsec, 0.7,
                        RGB565(16, 40, 44), RGB565(46, 132, 120), RGB565(96, 196, 170),
                        RGB565(150, 240, 210), RGB565(240, 255, 250));
    cf_aq_pulsing_xenia(36, 126, 0.56, tsec, 2.6,
                        RGB565(24, 32, 52), RGB565(66, 126, 168), RGB565(118, 188, 224),
                        RGB565(176, 236, 255), RGB565(244, 252, 255));
    cf_aq_pulsing_xenia(46, 117, 0.50, tsec, 3.4,
                        RGB565(16, 40, 44), RGB565(46, 132, 120), RGB565(96, 196, 170),
                        RGB565(150, 240, 210), RGB565(240, 255, 250));
    cf_aq_pulsing_xenia(56, 112, 0.44, tsec, 4.2,
                        RGB565(42, 20, 42), RGB565(128, 68, 132), RGB565(196, 112, 184),
                        RGB565(250, 170, 224), RGB565(255, 245, 252));
    cf_aq_pulsing_xenia(67, 116, 0.38, tsec, 5.0,
                        RGB565(16, 40, 44), RGB565(46, 132, 120), RGB565(96, 196, 170),
                        RGB565(150, 240, 210), RGB565(240, 255, 250));
    /* 右侧石头轮廓上点缀两小丛火柴头珊瑚：触手柔软弯曲、亮色火柴头轻摆 */
    cf_aq_torch_coral(352, 151, 0.72, tsec, 0.5,
                      RGB565(52, 30, 12), RGB565(84, 52, 20), RGB565(186, 108, 42),
                      RGB565(246, 176, 64), RGB565(255, 244, 168), RGB565(255, 255, 235));
    cf_aq_torch_coral(376, 166, 0.70, tsec, 2.3,
                      RGB565(12, 42, 28), RGB565(20, 72, 44), RGB565(44, 142, 72),
                      RGB565(98, 206, 86), RGB565(236, 255, 168), RGB565(255, 255, 225));
}

/* 前景：短水草 + 沙地极小水草 + 会张合的贝壳；为鱼群留出中间空间 */
static void aq_draw_foreground_plants(double tsec)
{
    uint16_t sea_d = RGB565(4, 28, 22);
    uint16_t sea_f = RGB565(11, 64, 36);
    uint16_t sea_b = RGB565(24, 100, 44);
    uint16_t sea_h = RGB565(68, 138, 70);
    /* 前景只留三处很短的水草，和礁石区保持距离 */
    cf_cart_seaweed_group_anim(104, 231, 2, 66, 86, 8, 931, sea_d, sea_f, sea_b, sea_h, 0.72, tsec, 6.5, 1.45);
    cf_cart_seaweed_group_anim(340, 231, 2, 78, 102, 8, 933, sea_d, sea_f, sea_b, sea_h, 0.74, tsec, 7.0, 1.4);
    /* 左右两片叶子的前景水草中间各保留一片小叶片 */
    cf_cart_seaweed_group_anim(104, 231, 1, 40, 56, 2, 934, sea_d, sea_f, sea_b, sea_h, 0.58, tsec, 5.0, 1.5);
    cf_cart_seaweed_group_anim(340, 231, 1, 46, 62, 2, 935, sea_d, sea_f, sea_b, sea_h, 0.60, tsec, 5.2, 1.45);
    /* 左下角加一丛比前景水草略高的三叶水草，位置更靠左前，清楚可见 */
    cf_cart_seaweed_group_anim(24, 231, 3, 90, 112, 8, 936, sea_d, sea_f, sea_b, sea_h, 0.78, tsec, 6.8, 1.38);
    /* 中间沙地只留 2 株略矮的宽叶小水草，前后错开、不排成一条直线 */
    cf_cart_seaweed_group_anim(176, 225, 3, 38, 52, 7, 937, sea_d, sea_f, sea_b, sea_h, 0.88, tsec, 5.4, 1.45);
    cf_cart_seaweed_group_anim(226, 235, 3, 44, 60, 7, 939, sea_d, sea_f, sea_b, sea_h, 0.92, tsec, 5.6, 1.42);
    /* 沙地前沿稀疏的极矮小水草 */
    static const struct { double x, y, h; int n; uint32_t sd; } tiny[] = {
        /* 沙地中间只留一丛小水草，其余点缀到两侧 */
        { 142, 224, 5, 3, 981 },
        { 18, 233, 7, 3, 971 }, { 70, 235, 5, 3, 972 }, { 112, 234, 4, 2, 973 },
        { 310, 235, 5, 3, 977 }, { 384, 233, 7, 3, 978 },
        /* 沿着左右石头底部边缘一排极矮小水草 */
        { 16, 227, 5, 3, 989 }, { 44, 227, 4, 2, 990 }, { 72, 227, 6, 3, 991 },
        { 100, 227, 5, 3, 995 }, { 128, 227, 4, 2, 996 },
        { 268, 228, 5, 3, 992 }, { 300, 228, 4, 2, 997 }, { 332, 228, 6, 3, 993 },
        { 364, 228, 5, 3, 994 }, { 396, 228, 4, 2, 999 },
    };
    for (int i = 0; i < (int)(sizeof(tiny) / sizeof(tiny[0])); i++)
        cf_cart_small_grass(tiny[i].x, tiny[i].y, tiny[i].n, tiny[i].h, tiny[i].sd,
                            sea_d, sea_f, sea_b, sea_h, tsec);
    /* 两张一张一合的贝壳 */
    cf_cart_clam(140, 232, 7.4, tsec, 0.4, RGB565(246, 182, 176), RGB565(255, 230, 222),
                 RGB565(176, 96, 104), RGB565(78, 40, 44), RGB565(255, 228, 220), RGB565(255, 248, 236));
    cf_cart_clam(292, 233, 8.0, tsec, 2.1, RGB565(214, 190, 246), RGB565(244, 230, 255),
                 RGB565(126, 100, 176), RGB565(52, 38, 78), RGB565(255, 232, 246), RGB565(255, 250, 240));
    /* 少量低饱和小石子 */
    struct { double x, y, rx, ry; uint16_t col, hi; } pbs[] = {
        { 42, 235, 4.0, 2.3, cf_mixc(RGB565(250,104,122),RGB565(20,40,50),0.22), RGB565(240,180,188) },
        { 172, 236, 3.8, 2.2, cf_mixc(RGB565(246,188,64),RGB565(20,40,50),0.22), RGB565(240,224,150) },
        { 242, 236, 3.6, 2.1, cf_mixc(RGB565(104,214,160),RGB565(20,40,50),0.22), RGB565(180,236,204) },
        { 356, 236, 3.8, 2.2, cf_mixc(RGB565(158,124,232),RGB565(20,40,50),0.22), RGB565(206,186,240) },
    };
    for (int i = 0; i < 4; i++)
        cf_cart_pebble(pbs[i].x, pbs[i].y, pbs[i].rx, pbs[i].ry, pbs[i].col, pbs[i].hi, RGB565(30, 24, 34));
}

static void draw_aq_reef_scene(double tsec, uint64_t phase)
{
    aq_init_tables();
    /* dark deep water */
    for (int y = 0; y < 240; y++) {
        double t = (double)y / 239.0;
        uint16_t c;
        if (t < 0.50) c = cf_mixc(RGB565(3, 10, 34), RGB565(5, 20, 58), t / 0.50);
        else c = cf_mixc(RGB565(5, 20, 58), RGB565(9, 34, 88), (t - 0.50) / 0.50);
        aq_rect(0, y, 400, 1, c);
    }
    for (int r = 0; r < 5; r++) {
        double x0 = 72 + r * 52, w0 = 18 + (r % 2) * 10;
        for (int y = 0; y < 190; y += 3) {
            double w = w0 + y * 0.22;
            double xx = x0 + y * 0.06 - w * 0.5;
            aq_rect_a(iround(xx), y, iround(w), 3, RGB565(90, 180, 245), 5 + (r % 2) * 2);
        }
    }
    for (int i = 0; i < 26; i++) {
        double f = 1.0 - i / 26.0;
        int a = (int)(34.0 * pow(f, 1.6));
        if (a <= 0) continue;
        aq_rect_a(i, 0, 1, 240, RGB565(0, 2, 10), a);
        aq_rect_a(399 - i, 0, 1, 240, RGB565(0, 2, 10), a);
    }
    cf_rng_t rng = { 20261225u };
    for (int i = 0; i < 50; i++) {
        double px = cf_randf(&rng) * 400.0;
        double py = cf_randf(&rng) * 200.0;
        double rr = 0.5 + cf_randf(&rng) * 1.0;
        int a = 45 + (int)(cf_randf(&rng) * 70.0);
        int wob = iround(sin(tsec * 0.5 + i) * 1.0);
        cf_oval(px + wob, py, rr, rr, RGB565(150, 220, 255), a);
    }
    /* bright cream sand */
    for (int x = 0; x < 400; x++) {
        double und = sin(x * 0.022 + 0.4) * 2.0 + sin(x * 0.065 + 1.1) * 1.0;
        double top = 197.0 + und;
        int y0 = (int)floor(top);
        for (int y = y0; y < 240; y++) {
            double t = (y - top) / (239.0 - top > 1.0 ? 239.0 - top : 1.0);
            if (t > 1.0) t = 1.0;
            aq_rect(x, y, 1, 1, cf_mixc(RGB565(248, 230, 154), RGB565(206, 176, 106), t * 1.05));
        }
    }
    {
        cf_rng_t r2 = { 551122u };
        for (int i = 0; i < 190; i++) {
            double px = cf_randf(&r2) * 400.0;
            double py = 204.0 + cf_randf(&r2) * 34.0;
            uint16_t c = (i % 4 == 0) ? RGB565(255, 245, 190) :
                         ((i % 3) ? RGB565(188, 158, 96) : RGB565(228, 202, 128));
            cf_oval(px, py, 1.0, 0.8, c, 150);
        }
    }
    cf_line_d(0, 212, 400, 212, 1, cf_mixc(RGB565(206, 176, 106), RGB565(214, 188, 116), 0.5));

    /* rock hardscape */
    {
        uint16_t ROCK_O = RGB565(12, 16, 38), ROCK_D = RGB565(20, 28, 58), ROCK_M = RGB565(38, 50, 90);
        uint16_t ROCK_L = RGB565(68, 86, 132), ROCK_H = RGB565(112, 138, 186);
        static const int b1[] = { 74,224, 80,206, 98,194, 128,186, 176,184, 228,186, 274,190, 310,200, 332,214, 338,228 };
        static const int b2[] = { 44,206, 52,184, 70,168, 100,158, 126,164, 140,184, 134,204, 108,216, 72,214 };
        static const int b3[] = { 132,198, 136,172, 150,148, 166,128, 188,118, 210,120, 228,136, 240,160, 242,186, 224,202, 180,204 };
        static const int b4[] = { 156,132, 164,112, 184,102, 212,100, 234,108, 244,124, 236,140, 208,144, 178,140 };
        static const int b5[] = { 242,204, 248,182, 264,164, 290,154, 318,158, 338,176, 346,198, 330,214, 286,216 };
        static const int b6[] = { 300,220, 306,204, 324,196, 342,204, 350,220, 330,228, 310,228 };
        aq_poly(b1, 10, ROCK_O, 255); aq_poly(b1, 10, ROCK_D, 255);
        aq_poly(b2, 9, ROCK_O, 255); aq_poly(b2, 9, ROCK_M, 255);
        aq_poly(b3, 11, ROCK_O, 255); aq_poly(b3, 11, ROCK_M, 255);
        aq_poly(b4, 9, ROCK_O, 255); aq_poly(b4, 9, ROCK_L, 255);
        aq_poly(b5, 9, ROCK_O, 255); aq_poly(b5, 9, ROCK_M, 255);
        aq_poly(b6, 7, ROCK_O, 255); aq_poly(b6, 7, ROCK_D, 255);
        /* inner fills slightly smaller to fake outlines */
        static const int i2[] = { 48,204, 55,186, 72,171, 100,161, 124,167, 137,185, 131,203, 106,213, 74,212 };
        static const int i3[] = { 136,196, 140,173, 153,151, 168,132, 188,122, 208,124, 225,138, 237,161, 239,185, 222,199, 180,201 };
        static const int i4[] = { 159,131, 166,114, 185,105, 211,103, 231,110, 240,124, 233,137, 208,141, 180,138 };
        static const int i5[] = { 245,202, 251,183, 266,167, 290,157, 316,161, 335,177, 342,197, 328,212, 286,213 };
        aq_poly(i2, 9, ROCK_M, 255); aq_poly(i3, 11, ROCK_M, 255);
        aq_poly(i4, 9, ROCK_L, 255); aq_poly(i5, 9, ROCK_M, 255);
        static const double ln[][10] = {
            { 70,170, 98,160, 124,166 }, { 136,174, 150,150, 166,130, 188,120 },
            { 164,114, 184,104, 212,102, 234,110 }, { 250,184, 264,166, 290,156, 316,160 },
            { 150,186, 176,174, 206,176, 228,188 }, { 262,192, 290,182, 318,186 },
            { 108,194, 136,190, 154,196 },
        };
        int lnn[7] = { 3, 4, 4, 4, 4, 3, 3 };
        for (int i = 0; i < 7; i++) {
            uint16_t lc = (i < 4) ? ROCK_H : ROCK_O;
            for (int j = 0; j < lnn[i] - 1; j++)
                cf_line_d(ln[i][j * 2], ln[i][j * 2 + 1], ln[i][(j + 1) * 2], ln[i][(j + 1) * 2 + 1], i < 4 ? 2 : 1, lc);
        }
        cf_oval(92, 184, 10, 6, RGB565(104, 76, 150), 155);
        cf_oval(178, 160, 12, 7, RGB565(120, 86, 160), 155);
        cf_oval(288, 176, 11, 6, RGB565(102, 74, 148), 155);
        cf_oval(196, 196, 10, 6, RGB565(92, 68, 138), 150);
    }

    uint16_t sea_d = RGB565(8, 58, 34), sea_f = RGB565(34, 142, 56);
    uint16_t sea_b = RGB565(72, 198, 64), sea_h = RGB565(178, 244, 112);
    /* back seaweed and bushes */
    cf_cart_seaweed_group_anim(36, 202, 6, 55, 98, 26, 801, sea_d, sea_f, sea_b, sea_h, 0.85, tsec, 5.5, 1.25);
    cf_cart_seaweed_group_anim(366, 204, 6, 52, 96, 24, 802, sea_d, sea_f, sea_b, sea_h, 0.85, tsec, 5.5, 1.25);
    cf_cart_seaweed_group_anim(288, 162, 5, 34, 62, 18, 803, sea_d, sea_f, sea_b, sea_h, 0.78, tsec, 4.5, 1.3);
    cf_cart_bush(52, 190, 20, 804, sea_d, sea_f, sea_b, sea_h);
    cf_cart_bush(348, 194, 19, 805, sea_d, sea_f, sea_b, sea_h);
    cf_cart_bush(214, 152, 15, 806, sea_d, sea_f, sea_b, sea_h);

    /* cartoon branching corals */
    uint16_t o_f = RGB565(255, 142, 44), o_h = RGB565(255, 204, 112), o_d = RGB565(180, 70, 26), o_o = RGB565(76, 32, 18);
    uint16_t p_f = RGB565(246, 102, 148), p_h = RGB565(255, 176, 204), p_d = RGB565(176, 48, 98), p_o = RGB565(74, 22, 48);
    uint16_t y_f = RGB565(255, 212, 52), y_h = RGB565(255, 242, 150), y_d = RGB565(186, 124, 16), y_o = RGB565(82, 48, 12);
    uint16_t b_f = RGB565(68, 168, 244), b_h = RGB565(154, 224, 255), b_d = RGB565(28, 76, 168), b_o = RGB565(12, 34, 84);
    uint16_t r_f = RGB565(246, 88, 84), r_h = RGB565(255, 164, 142), r_d = RGB565(176, 38, 48), r_o = RGB565(76, 22, 24);
    cf_cart_coral_sway(182, 124, 0.95, TPL_PINK, 8, p_f, p_h, p_d, p_o, RGB565(206, 68, 116), tsec, 1.9, 0.4);
    cf_cart_coral_sway(118, 158, 0.95, TPL_ORANGE, 9, o_f, o_h, o_d, o_o, RGB565(206, 94, 34), tsec, 1.9, 1.3);
    cf_cart_coral_sway(271, 156, 0.92, TPL_YELLOW, 9, y_f, y_h, y_d, y_o, RGB565(214, 154, 24), tsec, 1.9, 2.4);
    cf_cart_coral_sway(330, 174, 0.85, TPL_ORANGE, 9, r_f, r_h, r_d, r_o, RGB565(206, 58, 62), tsec, 1.8, 3.5);
    cf_cart_coral_sway(64, 208, 1.48, TPL_ORANGE, 9, o_f, o_h, o_d, o_o, RGB565(206, 94, 34), tsec, 2.6, 0.7);
    cf_cart_coral_sway(140, 211, 1.12, TPL_PINK, 8, p_f, p_h, p_d, p_o, RGB565(206, 68, 116), tsec, 2.3, 1.8);
    cf_cart_coral_sway(236, 212, 1.16, TPL_YELLOW, 9, y_f, y_h, y_d, y_o, RGB565(214, 154, 24), tsec, 2.3, 2.9);
    cf_cart_coral_sway(320, 214, 1.30, TPL_BLUE, 9, b_f, b_h, b_d, b_o, RGB565(40, 112, 196), tsec, 2.5, 4.0);

    /* flower anemones + club coral cluster */
    cf_cart_club_cluster(202, 222, 0.92, RGB565(242, 214, 48), RGB565(255, 246, 150), RGB565(176, 124, 16), RGB565(64, 42, 12), 701);
    cf_cart_flower(100, 199, 13.5, 11, RGB565(250, 148, 168), RGB565(255, 218, 226), RGB565(198, 74, 108),
                   RGB565(255, 208, 64), RGB565(255, 246, 170), RGB565(74, 24, 40), RGB565(238, 102, 132), RGB565(176, 52, 86));
    cf_cart_flower(292, 199, 12.5, 11, RGB565(255, 184, 84), RGB565(255, 230, 160), RGB565(196, 102, 32),
                   RGB565(255, 226, 92), RGB565(255, 250, 190), RGB565(82, 42, 14), RGB565(248, 128, 78), RGB565(188, 70, 44));
    cf_cart_flower(150, 220, 10.0, 9, RGB565(198, 132, 250), RGB565(238, 208, 255), RGB565(124, 64, 188),
                   RGB565(255, 220, 96), RGB565(255, 248, 180), RGB565(44, 24, 78), RGB565(162, 94, 222), RGB565(106, 54, 164));
    cf_cart_flower(356, 219, 9.5, 9, RGB565(250, 130, 150), RGB565(255, 204, 214), RGB565(184, 60, 88),
                   RGB565(255, 224, 96), RGB565(255, 250, 184), RGB565(74, 24, 38), RGB565(236, 96, 126), RGB565(174, 50, 84));
    cf_cart_grass_tuft(26, 222, 6, 10, 20, 811, sea_d, sea_f, sea_b, sea_h);
    cf_cart_grass_tuft(84, 214, 5, 8, 15, 812, sea_d, sea_f, sea_b, sea_h);
    cf_cart_grass_tuft(176, 224, 5, 8, 14, 813, sea_d, sea_f, sea_b, sea_h);
    cf_cart_grass_tuft(262, 224, 5, 8, 16, 814, sea_d, sea_f, sea_b, sea_h);
    cf_cart_grass_tuft(382, 222, 6, 10, 19, 815, sea_d, sea_f, sea_b, sea_h);

    /* colorful pebbles */
    uint16_t P_OUT = RGB565(46, 32, 42);
    struct { double x, y, rx, ry; uint16_t col, hi; } pbs[] = {
        { 34,229,7,4.2,RGB565(250,104,122),RGB565(255,190,196) },
        { 52,233,5,3.2,RGB565(246,188,64),RGB565(255,238,160) },
        { 74,231,6,3.8,RGB565(124,188,246),RGB565(196,232,255) },
        { 91,235,4,2.8,RGB565(158,124,232),RGB565(218,196,255) },
        { 122,232,6.5,3.8,RGB565(104,214,160),RGB565(190,250,214) },
        { 160,232,5.5,3.4,RGB565(248,134,72),RGB565(255,206,162) },
        { 184,235,5,3.0,RGB565(246,188,64),RGB565(255,238,160) },
        { 215,233,6,3.6,RGB565(124,188,246),RGB565(196,232,255) },
        { 238,235,4.5,2.8,RGB565(228,118,204),RGB565(255,190,244) },
        { 262,231,6,3.8,RGB565(250,104,122),RGB565(255,190,196) },
        { 282,235,4.5,3.0,RGB565(158,124,232),RGB565(218,196,255) },
        { 305,232,6.5,3.8,RGB565(104,214,160),RGB565(190,250,214) },
        { 330,234,5.5,3.4,RGB565(248,134,72),RGB565(255,206,162) },
        { 352,231,6,3.6,RGB565(246,188,64),RGB565(255,238,160) },
        { 374,234,4.5,2.8,RGB565(124,188,246),RGB565(196,232,255) },
        { 390,230,5,3.0,RGB565(228,118,204),RGB565(255,190,244) },
        { 108,226,4.5,2.8,RGB565(248,134,72),RGB565(255,206,162) },
        { 344,222,5,3.0,RGB565(250,104,122),RGB565(255,190,196) },
    };
    for (int i = 0; i < (int)(sizeof(pbs) / sizeof(pbs[0])); i++)
        cf_cart_pebble(pbs[i].x, pbs[i].y, pbs[i].rx, pbs[i].ry, pbs[i].col, pbs[i].hi, P_OUT);

    /* 水母、鱼群、螃蟹（保留电子鱼缸原有生物） */
    int njelly = (int)(sizeof(g_aq_jelly) / sizeof(g_aq_jelly[0]));
    for (int i = 0; i < njelly; i++) aq_draw_jellyfish(&g_aq_jelly[i], phase);

    int nfish = (int)(sizeof(g_aq_fish) / sizeof(g_aq_fish[0]));
    for (int i = 0; i < nfish; i++) aq_draw_fish(&g_aq_fish[i], phase);

    aq_draw_crab(282, 216, phase);

    /* 前景极少量长叶：让鱼和水母偶尔从叶后穿过，增加层次 */
    cf_cart_seaweed_group_anim(106, 229, 1, 72, 90, 4, 971, sea_d, sea_f, sea_b, sea_h, 0.72, tsec, 5.4, 1.35);
    cf_cart_seaweed_group_anim(250, 229, 1, 78, 94, 4, 972, sea_d, sea_f, sea_b, sea_h, 0.72, tsec, 5.4, 1.4);
    cf_cart_seaweed_group_anim(340, 229, 1, 76, 96, 4, 973, sea_d, sea_f, sea_b, sea_h, 0.72, tsec, 5.6, 1.3);

    /* 缓慢上升的小气泡 */
    for (int i = 0; i < 14; i++) {
        int bx = 32 + (i * 61 + i * i * 7) % 330;
        int span = 200;
        int by = 228 - (int)(((uint64_t)(i * 47) + (uint64_t)(phase * (3 + i % 3) / 1000u)) % (uint64_t)span);
        int wob = iround(sin(tsec * 1.4 + i * 1.3) * (1.0 + (i % 3) * 0.5));
        int r = 1 + (i % 2) + ((i % 5 == 0) ? 1 : 0);
        aq_bubble(bx + wob, by, r, RGB565(160, 225, 245), 120);
    }

    aq_present();
}

static void draw_bg_clownfish(void)
{
    double tsec = (double)aq_phase_ms() * 0.001;
    aq_init_tables();
    /* dark deep water */
    for (int y = 0; y < 240; y++) {
        double t = (double)y / 239.0;
        uint16_t c;
        if (t < 0.50) c = cf_mixc(RGB565(3, 10, 34), RGB565(5, 20, 58), t / 0.50);
        else c = cf_mixc(RGB565(5, 20, 58), RGB565(9, 34, 88), (t - 0.50) / 0.50);
        aq_rect(0, y, 400, 1, c);
    }
    for (int r = 0; r < 5; r++) {
        double x0 = 72 + r * 52, w0 = 18 + (r % 2) * 10;
        for (int y = 0; y < 190; y += 3) {
            double w = w0 + y * 0.22;
            double xx = x0 + y * 0.06 - w * 0.5;
            aq_rect_a(iround(xx), y, iround(w), 3, RGB565(90, 180, 245), 5 + (r % 2) * 2);
        }
    }
    for (int i = 0; i < 26; i++) {
        double f = 1.0 - i / 26.0;
        int a = (int)(34.0 * pow(f, 1.6));
        if (a <= 0) continue;
        aq_rect_a(i, 0, 1, 240, RGB565(0, 2, 10), a);
        aq_rect_a(399 - i, 0, 1, 240, RGB565(0, 2, 10), a);
    }
    cf_rng_t rng = { 20261225u };
    for (int i = 0; i < 50; i++) {
        double px = cf_randf(&rng) * 400.0;
        double py = cf_randf(&rng) * 200.0;
        double rr = 0.5 + cf_randf(&rng) * 1.0;
        int a = 45 + (int)(cf_randf(&rng) * 70.0);
        int wob = iround(sin(tsec * 0.5 + i) * 1.0);
        cf_oval(px + wob, py, rr, rr, RGB565(150, 220, 255), a);
    }
    /* bright cream sand */
    for (int x = 0; x < 400; x++) {
        double und = sin(x * 0.022 + 0.4) * 2.0 + sin(x * 0.065 + 1.1) * 1.0;
        double top = 197.0 + und;
        int y0 = (int)floor(top);
        for (int y = y0; y < 240; y++) {
            double t = (y - top) / (239.0 - top > 1.0 ? 239.0 - top : 1.0);
            if (t > 1.0) t = 1.0;
            aq_rect(x, y, 1, 1, cf_mixc(RGB565(248, 230, 154), RGB565(206, 176, 106), t * 1.05));
        }
    }
    {
        cf_rng_t r2 = { 551122u };
        for (int i = 0; i < 190; i++) {
            double px = cf_randf(&r2) * 400.0;
            double py = 204.0 + cf_randf(&r2) * 34.0;
            uint16_t c = (i % 4 == 0) ? RGB565(255, 245, 190) :
                         ((i % 3) ? RGB565(188, 158, 96) : RGB565(228, 202, 128));
            cf_oval(px, py, 1.0, 0.8, c, 150);
        }
    }
    cf_line_d(0, 212, 400, 212, 1, cf_mixc(RGB565(206, 176, 106), RGB565(214, 188, 116), 0.5));

    /* rock hardscape */
    {
        uint16_t ROCK_O = RGB565(12, 16, 38), ROCK_D = RGB565(20, 28, 58), ROCK_M = RGB565(38, 50, 90);
        uint16_t ROCK_L = RGB565(68, 86, 132), ROCK_H = RGB565(112, 138, 186);
        static const int b1[] = { 74,224, 80,206, 98,194, 128,186, 176,184, 228,186, 274,190, 310,200, 332,214, 338,228 };
        static const int b2[] = { 44,206, 52,184, 70,168, 100,158, 126,164, 140,184, 134,204, 108,216, 72,214 };
        static const int b3[] = { 132,198, 136,172, 150,148, 166,128, 188,118, 210,120, 228,136, 240,160, 242,186, 224,202, 180,204 };
        static const int b4[] = { 156,132, 164,112, 184,102, 212,100, 234,108, 244,124, 236,140, 208,144, 178,140 };
        static const int b5[] = { 242,204, 248,182, 264,164, 290,154, 318,158, 338,176, 346,198, 330,214, 286,216 };
        static const int b6[] = { 300,220, 306,204, 324,196, 342,204, 350,220, 330,228, 310,228 };
        aq_poly(b1, 10, ROCK_O, 255); aq_poly(b1, 10, ROCK_D, 255);
        aq_poly(b2, 9, ROCK_O, 255); aq_poly(b2, 9, ROCK_M, 255);
        aq_poly(b3, 11, ROCK_O, 255); aq_poly(b3, 11, ROCK_M, 255);
        aq_poly(b4, 9, ROCK_O, 255); aq_poly(b4, 9, ROCK_L, 255);
        aq_poly(b5, 9, ROCK_O, 255); aq_poly(b5, 9, ROCK_M, 255);
        aq_poly(b6, 7, ROCK_O, 255); aq_poly(b6, 7, ROCK_D, 255);
        /* inner fills slightly smaller to fake outlines */
        static const int i2[] = { 48,204, 55,186, 72,171, 100,161, 124,167, 137,185, 131,203, 106,213, 74,212 };
        static const int i3[] = { 136,196, 140,173, 153,151, 168,132, 188,122, 208,124, 225,138, 237,161, 239,185, 222,199, 180,201 };
        static const int i4[] = { 159,131, 166,114, 185,105, 211,103, 231,110, 240,124, 233,137, 208,141, 180,138 };
        static const int i5[] = { 245,202, 251,183, 266,167, 290,157, 316,161, 335,177, 342,197, 328,212, 286,213 };
        aq_poly(i2, 9, ROCK_M, 255); aq_poly(i3, 11, ROCK_M, 255);
        aq_poly(i4, 9, ROCK_L, 255); aq_poly(i5, 9, ROCK_M, 255);
        static const double ln[][10] = {
            { 70,170, 98,160, 124,166 }, { 136,174, 150,150, 166,130, 188,120 },
            { 164,114, 184,104, 212,102, 234,110 }, { 250,184, 264,166, 290,156, 316,160 },
            { 150,186, 176,174, 206,176, 228,188 }, { 262,192, 290,182, 318,186 },
            { 108,194, 136,190, 154,196 },
        };
        int lnn[7] = { 3, 4, 4, 4, 4, 3, 3 };
        for (int i = 0; i < 7; i++) {
            uint16_t lc = (i < 4) ? ROCK_H : ROCK_O;
            for (int j = 0; j < lnn[i] - 1; j++)
                cf_line_d(ln[i][j * 2], ln[i][j * 2 + 1], ln[i][(j + 1) * 2], ln[i][(j + 1) * 2 + 1], i < 4 ? 2 : 1, lc);
        }
        cf_oval(92, 184, 10, 6, RGB565(104, 76, 150), 155);
        cf_oval(178, 160, 12, 7, RGB565(120, 86, 160), 155);
        cf_oval(288, 176, 11, 6, RGB565(102, 74, 148), 155);
        cf_oval(196, 196, 10, 6, RGB565(92, 68, 138), 150);
    }

    uint16_t sea_d = RGB565(8, 58, 34), sea_f = RGB565(34, 142, 56);
    uint16_t sea_b = RGB565(72, 198, 64), sea_h = RGB565(178, 244, 112);
    /* back seaweed and bushes */
    cf_cart_seaweed_group(36, 202, 6, 55, 98, 26, 801, sea_d, sea_f, sea_b, sea_h, 0.85);
    cf_cart_seaweed_group(366, 204, 6, 52, 96, 24, 802, sea_d, sea_f, sea_b, sea_h, 0.85);
    cf_cart_seaweed_group(288, 162, 5, 34, 62, 18, 803, sea_d, sea_f, sea_b, sea_h, 0.78);
    cf_cart_bush(52, 190, 20, 804, sea_d, sea_f, sea_b, sea_h);
    cf_cart_bush(348, 194, 19, 805, sea_d, sea_f, sea_b, sea_h);
    cf_cart_bush(214, 152, 15, 806, sea_d, sea_f, sea_b, sea_h);

    /* cartoon branching corals */
    uint16_t o_f = RGB565(255, 142, 44), o_h = RGB565(255, 204, 112), o_d = RGB565(180, 70, 26), o_o = RGB565(76, 32, 18);
    uint16_t p_f = RGB565(246, 102, 148), p_h = RGB565(255, 176, 204), p_d = RGB565(176, 48, 98), p_o = RGB565(74, 22, 48);
    uint16_t y_f = RGB565(255, 212, 52), y_h = RGB565(255, 242, 150), y_d = RGB565(186, 124, 16), y_o = RGB565(82, 48, 12);
    uint16_t b_f = RGB565(68, 168, 244), b_h = RGB565(154, 224, 255), b_d = RGB565(28, 76, 168), b_o = RGB565(12, 34, 84);
    uint16_t r_f = RGB565(246, 88, 84), r_h = RGB565(255, 164, 142), r_d = RGB565(176, 38, 48), r_o = RGB565(76, 22, 24);
    cf_cart_coral(182, 124, 0.95, TPL_PINK, 8, p_f, p_h, p_d, p_o, RGB565(206, 68, 116));
    cf_cart_coral(118, 158, 0.95, TPL_ORANGE, 9, o_f, o_h, o_d, o_o, RGB565(206, 94, 34));
    cf_cart_coral(271, 156, 0.92, TPL_YELLOW, 9, y_f, y_h, y_d, y_o, RGB565(214, 154, 24));
    cf_cart_coral(330, 174, 0.85, TPL_ORANGE, 9, r_f, r_h, r_d, r_o, RGB565(206, 58, 62));
    cf_cart_coral(64, 208, 1.48, TPL_ORANGE, 9, o_f, o_h, o_d, o_o, RGB565(206, 94, 34));
    cf_cart_coral(140, 211, 1.12, TPL_PINK, 8, p_f, p_h, p_d, p_o, RGB565(206, 68, 116));
    cf_cart_coral(236, 212, 1.16, TPL_YELLOW, 9, y_f, y_h, y_d, y_o, RGB565(214, 154, 24));
    cf_cart_coral(320, 214, 1.30, TPL_BLUE, 9, b_f, b_h, b_d, b_o, RGB565(40, 112, 196));

    /* flower anemones + club coral cluster */
    cf_cart_club_cluster(202, 222, 0.92, RGB565(242, 214, 48), RGB565(255, 246, 150), RGB565(176, 124, 16), RGB565(64, 42, 12), 701);
    cf_cart_flower(100, 199, 13.5, 11, RGB565(250, 148, 168), RGB565(255, 218, 226), RGB565(198, 74, 108),
                   RGB565(255, 208, 64), RGB565(255, 246, 170), RGB565(74, 24, 40), RGB565(238, 102, 132), RGB565(176, 52, 86));
    cf_cart_flower(292, 199, 12.5, 11, RGB565(255, 184, 84), RGB565(255, 230, 160), RGB565(196, 102, 32),
                   RGB565(255, 226, 92), RGB565(255, 250, 190), RGB565(82, 42, 14), RGB565(248, 128, 78), RGB565(188, 70, 44));
    cf_cart_flower(150, 220, 10.0, 9, RGB565(198, 132, 250), RGB565(238, 208, 255), RGB565(124, 64, 188),
                   RGB565(255, 220, 96), RGB565(255, 248, 180), RGB565(44, 24, 78), RGB565(162, 94, 222), RGB565(106, 54, 164));
    cf_cart_flower(356, 219, 9.5, 9, RGB565(250, 130, 150), RGB565(255, 204, 214), RGB565(184, 60, 88),
                   RGB565(255, 224, 96), RGB565(255, 250, 184), RGB565(74, 24, 38), RGB565(236, 96, 126), RGB565(174, 50, 84));
    cf_cart_grass_tuft(26, 222, 6, 10, 20, 811, sea_d, sea_f, sea_b, sea_h);
    cf_cart_grass_tuft(84, 214, 5, 8, 15, 812, sea_d, sea_f, sea_b, sea_h);
    cf_cart_grass_tuft(176, 224, 5, 8, 14, 813, sea_d, sea_f, sea_b, sea_h);
    cf_cart_grass_tuft(262, 224, 5, 8, 16, 814, sea_d, sea_f, sea_b, sea_h);
    cf_cart_grass_tuft(382, 222, 6, 10, 19, 815, sea_d, sea_f, sea_b, sea_h);

    /* colorful pebbles */
    uint16_t P_OUT = RGB565(46, 32, 42);
    struct { double x, y, rx, ry; uint16_t col, hi; } pbs[] = {
        { 34,229,7,4.2,RGB565(250,104,122),RGB565(255,190,196) },
        { 52,233,5,3.2,RGB565(246,188,64),RGB565(255,238,160) },
        { 74,231,6,3.8,RGB565(124,188,246),RGB565(196,232,255) },
        { 91,235,4,2.8,RGB565(158,124,232),RGB565(218,196,255) },
        { 122,232,6.5,3.8,RGB565(104,214,160),RGB565(190,250,214) },
        { 160,232,5.5,3.4,RGB565(248,134,72),RGB565(255,206,162) },
        { 184,235,5,3.0,RGB565(246,188,64),RGB565(255,238,160) },
        { 215,233,6,3.6,RGB565(124,188,246),RGB565(196,232,255) },
        { 238,235,4.5,2.8,RGB565(228,118,204),RGB565(255,190,244) },
        { 262,231,6,3.8,RGB565(250,104,122),RGB565(255,190,196) },
        { 282,235,4.5,3.0,RGB565(158,124,232),RGB565(218,196,255) },
        { 305,232,6.5,3.8,RGB565(104,214,160),RGB565(190,250,214) },
        { 330,234,5.5,3.4,RGB565(248,134,72),RGB565(255,206,162) },
        { 352,231,6,3.6,RGB565(246,188,64),RGB565(255,238,160) },
        { 374,234,4.5,2.8,RGB565(124,188,246),RGB565(196,232,255) },
        { 390,230,5,3.0,RGB565(228,118,204),RGB565(255,190,244) },
        { 108,226,4.5,2.8,RGB565(248,134,72),RGB565(255,206,162) },
        { 344,222,5,3.0,RGB565(250,104,122),RGB565(255,190,196) },
    };
    for (int i = 0; i < (int)(sizeof(pbs) / sizeof(pbs[0])); i++)
        cf_cart_pebble(pbs[i].x, pbs[i].y, pbs[i].rx, pbs[i].ry, pbs[i].col, pbs[i].hi, P_OUT);

    /* clownfish */
    for (int i = 0; i < (int)(sizeof(g_cf_fish) / sizeof(g_cf_fish[0])); i++)
        cf_draw_clownfish(&g_cf_fish[i], tsec);

    /* bubbles */
    for (int i = 0; i < 12; i++) {
        int bx = 76 + (i * 47 + i * i * 3) % 250;
        int by = 20 + (i * 31 + 11) % 165;
        by -= (int)fmod(tsec * (1.4 + (i % 3) * 0.6), 170.0);
        if (by < 4) by += 170;
        double r = 0.9 + (i % 3) * 0.65;
        double wob = sin(tsec * 1.2 + i) * 1.2;
        cf_oval(bx + wob, by, r, r, RGB565(190, 236, 255), 78);
        cf_oval(bx + wob - r * 0.35, by - r * 0.4, r * 0.7, r * 0.7, RGB565(255, 255, 255), 215);
    }

    aq_present();
}

/* ---------------- 自定义时钟内置背景 ---------------- */
static void draw_bg_custom_blue(void)
{
    fill_vertical(RGB565(12, 22, 66), RGB565(4, 8, 24));
    for (int y = 0; y < LS_H; y++) {
        int dy = (y - 230) * 3;
        int ady = dy < 0 ? -dy : dy;
        for (int x = 0; x < LS_W; x++) {
            int dx = (x - 400) * 2;
            int adx = dx < 0 ? -dx : dx;
            int d = adx + ady;
            if (d < 560) {
                int a = (560 - d) * 150 / 560;
                blend_ls_px(x, y, RGB565(38, 92, 214), a);
            }
        }
    }
    draw_stars(0x13579bdfu, 90, RGB565(200, 225, 255));
}

static void draw_bg_custom_neon(void)
{
    fill_vertical(RGB565(20, 8, 46), RGB565(6, 4, 16));
    for (int y = 0; y < LS_H; y++) {
        for (int x = 0; x < LS_W; x++) {
            int dx = (x - 360) * 2;
            int dy = (y - 230) * 3;
            int d = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
            if (d < 560) {
                int a = (560 - d) * 155 / 560;
                blend_ls_px(x, y, RGB565(168, 30, 196), a);
            }
            int dx2 = (x - 660) * 2;
            int dy2 = (y - 120) * 2;
            int d2 = (dx2 < 0 ? -dx2 : dx2) + (dy2 < 0 ? -dy2 : dy2);
            if (d2 < 420) {
                int a = (420 - d2) * 110 / 420;
                blend_ls_px(x, y, RGB565(20, 150, 220), a);
            }
            int dx3 = (x - 120) * 2;
            int dy3 = (y - 360) * 2;
            int d3 = (dx3 < 0 ? -dx3 : dx3) + (dy3 < 0 ? -dy3 : dy3);
            if (d3 < 380) {
                int a = (380 - d3) * 80 / 380;
                blend_ls_px(x, y, RGB565(230, 60, 140), a);
            }
        }
    }
}

static void draw_bg_sunset(void)
{
    fill_vertical(RGB565(36, 20, 72), RGB565(92, 34, 46));
    for (int y = 0; y < LS_H; y++) {
        for (int x = 0; x < LS_W; x++) {
            int dx = (x - 400) * 2;
            int dy = (y - 320) * 2;
            int d = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
            if (d < 520) {
                int a = (520 - d) * 170 / 520;
                blend_ls_px(x, y, RGB565(255, 138, 82), a);
            }
            int dx2 = (x - 580) * 2;
            int dy2 = (y - 110) * 2;
            int d2 = (dx2 < 0 ? -dx2 : dx2) + (dy2 < 0 ? -dy2 : dy2);
            if (d2 < 460) {
                int a = (460 - d2) * 120 / 460;
                blend_ls_px(x, y, RGB565(206, 72, 150), a);
            }
            int dx3 = (x - 140) * 2;
            int dy3 = (y - 80) * 2;
            int d3 = (dx3 < 0 ? -dx3 : dx3) + (dy3 < 0 ? -dy3 : dy3);
            if (d3 < 400) {
                int a = (400 - d3) * 90 / 400;
                blend_ls_px(x, y, RGB565(96, 66, 190), a);
            }
        }
    }
}

static void draw_bg_custom_green(void)
{
    fill_vertical(RGB565(4, 34, 28), RGB565(2, 16, 12));
    for (int y = 0; y < LS_H; y++) {
        int dy = (y - 250) * 3;
        int ady = dy < 0 ? -dy : dy;
        for (int x = 0; x < LS_W; x++) {
            int dx = (x - 300) * 2;
            int adx = dx < 0 ? -dx : dx;
            int d = adx + ady;
            if (d < 520) {
                int a = (520 - d) * 145 / 520;
                blend_ls_px(x, y, RGB565(24, 168, 104), a);
            }
            int dx2 = (x - 620) * 2;
            int dy2 = (y - 120) * 2;
            int d2 = (dx2 < 0 ? -dx2 : dx2) + (dy2 < 0 ? -dy2 : dy2);
            if (d2 < 400) {
                int a = (400 - d2) * 85 / 400;
                blend_ls_px(x, y, RGB565(92, 196, 150), a);
            }
        }
    }
}

static void draw_custom_bg(void)
{
    switch (g_cfg.custom_bg) {
    case 1: draw_bg_aurora(); break;
    case 2: draw_bg_custom_neon(); break;
    case 3: draw_bg_sunset(); break;
    case 4: draw_bg_custom_green(); break;
    default: draw_bg_custom_blue(); break;
    }
}

static void custom_fill_bg_region(int x0, int y0, int x1, int y1, uint16_t top, uint16_t bot)
{
    for (int y = y0; y < y1; y++) {
        uint16_t rowc = rgb_mix565(top, bot, y * 255 / (LS_H - 1));
        for (int x = x0; x < x1; x++) put_ls_px(x, y, rowc);
    }
}

static void custom_stars_region(uint32_t seed, int count, uint16_t col, int x0, int y0, int x1, int y1)
{
    for (int i = 0; i < count; i++) {
        seed = seed * 1664525u + 1013904223u;
        int x = (int)((seed >> 16) % LS_W);
        seed = seed * 1664525u + 1013904223u;
        int y = (int)((seed >> 16) % (LS_H - 40));
        int b = 70 + (int)((seed >> 8) % 170);
        if (x < x0 || x >= x1 || y < y0 || y >= y1) continue;
        blend_ls_px(x, y, col, b);
        if (b > 205) {
            if (x + 1 < x1) blend_ls_px(x + 1, y, col, b / 3);
            if (x - 1 >= x0) blend_ls_px(x - 1, y, col, b / 3);
            if (y + 1 < y1) blend_ls_px(x, y + 1, col, b / 3);
            if (y - 1 >= y0) blend_ls_px(x, y - 1, col, b / 3);
        }
    }
}

static void draw_custom_bg_region(int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > LS_W) x1 = LS_W;
    if (y1 > LS_H) y1 = LS_H;
    if (x0 >= x1 || y0 >= y1) return;
    switch (g_cfg.custom_bg) {
    case 1: {
        custom_fill_bg_region(x0, y0, x1, y1, RGB565(2, 6, 20), RGB565(3, 24, 28));
        custom_stars_region(0x0a0b0c0du, 120, RGB565(200, 230, 255), x0, y0, x1, y1);
        struct { int baseY, amp, cycles, phase0, thick; uint16_t col; int maxA, amp2, cycles2; } rb[3] = {
            { 138, 48, 1, 0, 96, RGB565(40, 230, 150), 98, 18, 2 },
            { 178, 38, 1, 22, 82, RGB565(40, 190, 255), 72, 14, 2 },
            { 112, 28, 1, 45, 70, RGB565(145, 90, 255), 56, 12, 3 },
        };
        for (int k = 0; k < 3; k++) {
            for (int x = x0; x < x1; x++) {
                int p1 = rb[k].phase0 + (x * rb[k].cycles * 64) / LS_W;
                int p2 = rb[k].phase0 * 2 + (x * rb[k].cycles2 * 64) / LS_W + 17;
                int yc = rb[k].baseY + (isin_turn(p1) * rb[k].amp + isin_turn(p2) * rb[k].amp2) / 1000;
                int fade = 255;
                if (x < 90) fade = x * 255 / 90;
                else if (x > LS_W - 90) fade = (LS_W - x) * 255 / 90;
                if (fade < 0) fade = 0;
                for (int dy = -rb[k].thick; dy <= rb[k].thick; dy++) {
                    int y = yc + dy;
                    if (y < y0 || y >= y1) continue;
                    int d = dy < 0 ? -dy : dy;
                    int tt = rb[k].thick - d;
                    int inten = tt * tt * rb[k].maxA / (rb[k].thick * rb[k].thick);
                    blend_ls_px(x, y, rb[k].col, inten * fade / 255);
                }
            }
        }
        for (int x = x0; x < x1; x++) {
            int hy = 440 + (isin_turn((x * 48) / LS_W) * 16 + isin_turn((x * 104) / LS_W + 13) * 8) / 1000;
            int sy = hy < y0 ? y0 : hy;
            for (int y = sy; y < y1; y++) put_ls_px(x, y, RGB565(2, 14, 14));
        }
        break;
    }
    case 2:
        custom_fill_bg_region(x0, y0, x1, y1, RGB565(20, 8, 46), RGB565(6, 4, 16));
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                int dx = (x - 360) * 2, dy = (y - 230) * 3;
                int d = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
                if (d < 560) blend_ls_px(x, y, RGB565(168, 30, 196), (560 - d) * 155 / 560);
                int dx2 = (x - 660) * 2, dy2 = (y - 120) * 2;
                int d2 = (dx2 < 0 ? -dx2 : dx2) + (dy2 < 0 ? -dy2 : dy2);
                if (d2 < 420) blend_ls_px(x, y, RGB565(20, 150, 220), (420 - d2) * 110 / 420);
                int dx3 = (x - 120) * 2, dy3 = (y - 360) * 2;
                int d3 = (dx3 < 0 ? -dx3 : dx3) + (dy3 < 0 ? -dy3 : dy3);
                if (d3 < 380) blend_ls_px(x, y, RGB565(230, 60, 140), (380 - d3) * 80 / 380);
            }
        }
        break;
    case 3:
        custom_fill_bg_region(x0, y0, x1, y1, RGB565(36, 20, 72), RGB565(92, 34, 46));
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                int dx = (x - 400) * 2, dy = (y - 320) * 2;
                int d = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
                if (d < 520) blend_ls_px(x, y, RGB565(255, 138, 82), (520 - d) * 170 / 520);
                int dx2 = (x - 580) * 2, dy2 = (y - 110) * 2;
                int d2 = (dx2 < 0 ? -dx2 : dx2) + (dy2 < 0 ? -dy2 : dy2);
                if (d2 < 460) blend_ls_px(x, y, RGB565(206, 72, 150), (460 - d2) * 120 / 460);
                int dx3 = (x - 140) * 2, dy3 = (y - 80) * 2;
                int d3 = (dx3 < 0 ? -dx3 : dx3) + (dy3 < 0 ? -dy3 : dy3);
                if (d3 < 400) blend_ls_px(x, y, RGB565(96, 66, 190), (400 - d3) * 90 / 400);
            }
        }
        break;
    case 4:
        custom_fill_bg_region(x0, y0, x1, y1, RGB565(4, 34, 28), RGB565(2, 16, 12));
        for (int y = y0; y < y1; y++) {
            int dy = (y - 250) * 3;
            int ady = dy < 0 ? -dy : dy;
            for (int x = x0; x < x1; x++) {
                int dx = (x - 300) * 2;
                int adx = dx < 0 ? -dx : dx;
                int d = adx + ady;
                if (d < 520) blend_ls_px(x, y, RGB565(24, 168, 104), (520 - d) * 145 / 520);
                int dx2 = (x - 620) * 2, dy2 = (y - 120) * 2;
                int d2 = (dx2 < 0 ? -dx2 : dx2) + (dy2 < 0 ? -dy2 : dy2);
                if (d2 < 400) blend_ls_px(x, y, RGB565(92, 196, 150), (400 - d2) * 85 / 400);
            }
        }
        break;
    default:
        custom_fill_bg_region(x0, y0, x1, y1, RGB565(12, 22, 66), RGB565(4, 8, 24));
        for (int y = y0; y < y1; y++) {
            int dy = (y - 230) * 3;
            int ady = dy < 0 ? -dy : dy;
            for (int x = x0; x < x1; x++) {
                int dx = (x - 400) * 2;
                int adx = dx < 0 ? -dx : dx;
                int d = adx + ady;
                if (d < 560) blend_ls_px(x, y, RGB565(38, 92, 214), (560 - d) * 150 / 560);
            }
        }
        custom_stars_region(0x13579bdfu, 90, RGB565(200, 225, 255), x0, y0, x1, y1);
        break;
    }
}

static void draw_style_background(int style)
{
    switch (style) {
    case STYLE_AURORA:   draw_bg_aurora(); break;
    case STYLE_GRADIENT: draw_bg_gradient(); break;
    case STYLE_NEON:     draw_bg_neon_anim(); break;
    case STYLE_PIXEL:    draw_bg_pixel(); break;
    case STYLE_EINK:     draw_bg_eink(); break;
    case STYLE_FLIP:     draw_bg_flip(); break;
    case STYLE_SMART:    draw_bg_smart(); break;
    case STYLE_LED:      draw_bg_pixel(); break;
    case STYLE_AQUARIUM: draw_bg_aquarium(); break;
    case STYLE_CUSTOM:   draw_custom_bg(); break;
    case STYLE_FOREST:
    default:             draw_bg_forest(); break;
    }
}

static void draw_glow_ring(const glyph_t *g, int x, int y, uint16_t col, int scale, int r)
{
    if (!g || col == 0 || scale <= 0 || r <= 0) return;
    static const int dx[8] = { -1, 1, 0, 0, -1, 1, -1, 1 };
    static const int dy[8] = { 0, 0, -1, 1, -1, -1, 1, 1 };
    for (int i = 0; i < 8; i++) {
        int ox = dx[i] * r * ((dx[i] && dy[i]) ? 7 : 10) / 10;
        int oy = dy[i] * r * ((dx[i] && dy[i]) ? 7 : 10) / 10;
        draw_glyph_char(g, x + ox, y + oy, col, scale);
    }
}

/* ---------- 充电图标动画：脉冲/呼吸，供桌面与各时钟主题共用 ---------- */
static int charge_anim_level(void)
{
    uint64_t t = mono_ms() % 1200ull;
    if (t > 600ull) t = 1200ull - t;
    return (int)(t * 100ull / 600ull);   /* 0..100 三角波，周期 1.2s */
}

static uint16_t charge_mix565(uint16_t a, uint16_t b, int t)
{
    if (t < 0) t = 0;
    if (t > 100) t = 100;
    int ar = (a >> 11) & 31, ag = (a >> 5) & 63, ab = a & 31;
    int br = (b >> 11) & 31, bg = (b >> 5) & 63, bb = b & 31;
    int r = (ar * (100 - t) + br * t) / 100;
    int g = (ag * (100 - t) + bg * t) / 100;
    int bl = (ab * (100 - t) + bb * t) / 100;
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

static void draw_status_wifi(const clock_theme_t *th, int cx, int top, int wifi)
{
    if (wifi)
        blend_mask(g_assets + ASSET_WIFI_ON_OFF, WIFI_ON_W, WIFI_ON_H,
                   cx - WIFI_ON_W / 2, top, th->col_icon, 242);
    else
        blend_mask(g_assets + ASSET_WIFI_OFF_OFF, WIFI_OFF_W, WIFI_OFF_H,
                   cx - WIFI_OFF_W / 2, top, th->col_icon, 216);
}

static void draw_status_battery(const clock_theme_t *th, int cx, int top, int pct, int charging)
{
    int ca = charging ? charge_anim_level() : 0;
    int battX = cx - (BATT_W - 10) / 2;
    blend_mask(g_assets + ASSET_BATT_OUT_OFF, BATT_W, BATT_H, battX, top, th->col_icon, 242);

    int fminx = batt_fill_minx();
    int fmaxx = batt_fill_maxx();
    if (fmaxx >= fminx) {
        int fillW = fmaxx - fminx + 1;
        int clipW = (fillW * pct + 50) / 100;
        int maxCol = fminx + clipW;
        const uint8_t *fm = g_assets + ASSET_BATT_FILL_OFF;
        uint8_t clipped[BATT_W * BATT_H];
        memset(clipped, 0, sizeof(clipped));
        for (int y = 0; y < BATT_H; y++)
            for (int x = fminx; x < maxCol && x < BATT_W; x++)
                clipped[y * BATT_W + x] = fm[y * BATT_W + x];
        blend_mask(clipped, BATT_W, BATT_H, battX, top,
                   charging ? th->col_charge : th->col_fill,
                   charging ? (170 + ca * 85 / 100) : 242);
    }
    if (charging) {
        int bx = battX + (BATT_W - 8 - BOLT_W) / 2;
        int by = top + (BATT_H - BOLT_H) / 2;
        blend_mask(g_assets + ASSET_BOLT_OFF, BOLT_W, BOLT_H, bx, by, th->col_bolt,
                   70 + ca * 185 / 100);
    }
}

static void draw_status_wifi_scaled(const clock_theme_t *th, int cx, int top, int wifi, int sp)
{
    const uint8_t *mask;
    int aw, ah;
    if (wifi) { mask = g_assets + ASSET_WIFI_ON_OFF; aw = WIFI_ON_W; ah = WIFI_ON_H; }
    else { mask = g_assets + ASSET_WIFI_OFF_OFF; aw = WIFI_OFF_W; ah = WIFI_OFF_H; }
    int dw = (aw * sp + 50) / 100;
    int dh = (ah * sp + 50) / 100;
    blend_mask_scaled(mask, aw, ah, cx - dw / 2, top, dw, dh, th->col_icon, wifi ? 242 : 216);
}

static void draw_status_battery_scaled(const clock_theme_t *th, int cx, int top, int pct, int charging, int sp)
{
    int ca = charging ? charge_anim_level() : 0;
    int dw = (BATT_W * sp + 50) / 100;
    int dh = (BATT_H * sp + 50) / 100;
    int nub = (10 * sp + 50) / 100;
    int battX = cx - (dw - nub) / 2;
    blend_mask_scaled(g_assets + ASSET_BATT_OUT_OFF, BATT_W, BATT_H, battX, top, dw, dh, th->col_icon, 242);
    int fminx = batt_fill_minx();
    int fmaxx = batt_fill_maxx();
    if (fmaxx >= fminx) {
        int fillW = fmaxx - fminx + 1;
        int clipW = (fillW * pct + 50) / 100;
        int maxCol = fminx + clipW;
        const uint8_t *fm = g_assets + ASSET_BATT_FILL_OFF;
        uint8_t clipped[BATT_W * BATT_H];
        memset(clipped, 0, sizeof(clipped));
        for (int y = 0; y < BATT_H; y++)
            for (int x = fminx; x < maxCol && x < BATT_W; x++)
                clipped[y * BATT_W + x] = fm[y * BATT_W + x];
        blend_mask_scaled(clipped, BATT_W, BATT_H, battX, top, dw, dh,
                          charging ? th->col_charge : th->col_fill,
                          charging ? (170 + ca * 85 / 100) : 242);
    }
    if (charging) {
        int bw = (BOLT_W * sp + 50) / 100;
        int bh = (BOLT_H * sp + 50) / 100;
        int bx = battX + (dw - (8 * sp + 50) / 100 - bw) / 2;
        int by = top + (dh - bh) / 2;
        blend_mask_scaled(g_assets + ASSET_BOLT_OFF, BOLT_W, BOLT_H, bx, by, bw, bh, th->col_bolt,
                          70 + ca * 185 / 100);
    }
}

static void draw_status_pct(const clock_theme_t *th, int cx, int cy, int pct)
{
    char pctStr[16];
    snprintf(pctStr, sizeof(pctStr), "%d%%", pct);
    int pfont = th->pct_font;
    int pw = 0, pcnt = 0;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(pfont, (unsigned char)pctStr[i]);
        if (g) { pw += g->adv + 1; pcnt++; }
    }
    if (pcnt > 0) pw -= 1;
    int pyMin = 9999, pyMax = -9999;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(pfont, (unsigned char)pctStr[i]);
        if (g && g->h > 0) {
            if (g->yoff < pyMin) pyMin = g->yoff;
            if (g->yoff + g->h > pyMax) pyMax = g->yoff + g->h;
        }
    }
    int pctTop = cy - (pyMin + pyMax) / 2;
    int px = cx - pw / 2;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(pfont, (unsigned char)pctStr[i]);
        if (g) {
            draw_glyph_char(g, px + g->xoff, pctTop + g->yoff, th->col_pct, 242);
            px += g->adv + 1;
        }
    }
}

static void draw_status_pct_right(const clock_theme_t *th, int right_x, int cy, int pct)
{
    char pctStr[16];
    snprintf(pctStr, sizeof(pctStr), "%d%%", pct);
    int pfont = th->pct_font;
    int pw = 0, pcnt = 0;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(pfont, (unsigned char)pctStr[i]);
        if (g) { pw += g->adv + 1; pcnt++; }
    }
    if (pcnt > 0) pw -= 1;
    int pyMin = 9999, pyMax = -9999;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(pfont, (unsigned char)pctStr[i]);
        if (g && g->h > 0) {
            if (g->yoff < pyMin) pyMin = g->yoff;
            if (g->yoff + g->h > pyMax) pyMax = g->yoff + g->h;
        }
    }
    int pctTop = cy - (pyMin + pyMax) / 2;
    int px = right_x - pw;
    for (int i = 0; pctStr[i]; i++) {
        const glyph_t *g = find_glyph(pfont, (unsigned char)pctStr[i]);
        if (g) {
            draw_glyph_char(g, px + g->xoff, pctTop + g->yoff, th->col_pct, 242);
            px += g->adv + 1;
        }
    }
}

/* ---- 渐变填充字形（参考图 1：绿->青 垂直渐变） ---- */
static void draw_glyph_gradient_char(const glyph_t *g, int x, int y,
                                     uint16_t top, uint16_t bottom, int gy0, int gy1, int scale)
{
    if (!g || g->w <= 0 || g->h <= 0) return;
    const uint8_t *mask = g_assets + ASSET_GLYPH_OFF + g->off;
    for (int j = 0; j < g->h; j++) {
        int gy = y + j;
        if ((unsigned)gy >= (unsigned)LS_H) continue;
        int t = (gy - gy0) * 255 / (gy1 - gy0);
        if (t < 0) t = 0;
        if (t > 255) t = 255;
        uint16_t col = rgb_mix565(top, bottom, t);
        const uint8_t *mrow = mask + (size_t)j * g->w;
        for (int i = 0; i < g->w; i++) {
            int a = mrow[i];
            if (!a) continue;
            if (scale != 255) a = a * scale / 255;
            blend_ls_px(x + i, gy, col, a);
        }
    }
}

/* ---- 三段式垂直渐变字形（霓虹风格：粉 -> 紫 -> 青） ---- */
static void draw_glyph_gradient_tri_char(const glyph_t *g, int x, int y,
                                         uint16_t top, uint16_t mid, uint16_t bottom,
                                         int gy0, int gy1, int scale)
{
    if (!g || g->w <= 0 || g->h <= 0) return;
    const uint8_t *mask = g_assets + ASSET_GLYPH_OFF + g->off;
    for (int j = 0; j < g->h; j++) {
        int gy = y + j;
        if ((unsigned)gy >= (unsigned)LS_H) continue;
        int t = (gy - gy0) * 255 / (gy1 - gy0);
        if (t < 0) t = 0;
        if (t > 255) t = 255;
        uint16_t col = (t < 128) ? rgb_mix565(top, mid, t * 2)
                                 : rgb_mix565(mid, bottom, (t - 128) * 2);
        const uint8_t *mrow = mask + (size_t)j * g->w;
        for (int i = 0; i < g->w; i++) {
            int a = mrow[i];
            if (!a) continue;
            if (scale != 255) a = a * scale / 255;
            blend_ls_px(x + i, gy, col, a);
        }
    }
}

/* ---- 水平三段渐变字形（智能手表风格：青 -> 蓝 -> 紫） ---- */
static void draw_glyph_gradient_h_char(const glyph_t *g, int x, int y,
                                       uint16_t left, uint16_t mid, uint16_t right,
                                       int gx0, int gx1, int scale)
{
    if (!g || g->w <= 0 || g->h <= 0) return;
    const uint8_t *mask = g_assets + ASSET_GLYPH_OFF + g->off;
    for (int j = 0; j < g->h; j++) {
        int gy = y + j;
        if ((unsigned)gy >= (unsigned)LS_H) continue;
        const uint8_t *mrow = mask + (size_t)j * g->w;
        for (int i = 0; i < g->w; i++) {
            int a = mrow[i];
            if (!a) continue;
            int px = x + i;
            int t = (px - gx0) * 255 / (gx1 - gx0);
            if (t < 0) t = 0;
            if (t > 255) t = 255;
            uint16_t col = (t < 128) ? rgb_mix565(left, mid, t * 2)
                                     : rgb_mix565(mid, right, (t - 128) * 2);
            if (scale != 255) a = a * scale / 255;
            blend_ls_px(px, gy, col, a);
        }
    }
}

/* ---- 5x7 LED 点阵字体（参考图 2：像素时钟） ---- */
static const uint8_t g_pix5x7[40][7] = {
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* 0 */
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* 1 */
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, /* 2 */
    {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E}, /* 3 */
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, /* 4 */
    {0x1F, 0x10, 0x10, 0x1E, 0x01, 0x01, 0x1E}, /* 5 */
    {0x0E, 0x10, 0x10, 0x1E, 0x11, 0x11, 0x0E}, /* 6 */
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, /* 7 */
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, /* 8 */
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x01, 0x0E}, /* 9 */
    {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00}, /* : */
    {0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00}, /* - */
    {0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13}, /* % */
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* A */
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, /* B */
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, /* C */
    {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}, /* D */
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, /* E */
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, /* F */
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, /* G */
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* H */
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* I */
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, /* J */
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, /* K */
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, /* L */
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, /* M */
    {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, /* N */
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* O */
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, /* P */
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, /* Q */
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, /* R */
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, /* S */
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, /* T */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* U */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, /* V */
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, /* W */
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, /* X */
    {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, /* Y */
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, /* Z */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* space */
};

static const uint8_t *pix_glyph(char c)
{
    if (c >= '0' && c <= '9') return g_pix5x7[c - '0'];
    if (c == ':') return g_pix5x7[10];
    if (c == '-') return g_pix5x7[11];
    if (c == '%') return g_pix5x7[12];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return g_pix5x7[13 + (c - 'A')];
    if (c == ' ') return g_pix5x7[39];
    return NULL;
}

static void draw_led_dot(int x, int y, int cell, int lit, uint16_t col)
{
    if (!lit) {
        if (cell >= 12) {
            int s = cell - 8, o = (cell - s) / 2;
            for (int dy = 0; dy < s; dy++)
                for (int dx = 0; dx < s; dx++)
                    put_ls_px(x + o + dx, y + o + dy, RGB565(7, 12, 16));
        }
        return;
    }
    if (cell >= 12) {
        int halo = cell - 1, o = (cell - halo) / 2;
        for (int dy = 0; dy < halo; dy++)
            for (int dx = 0; dx < halo; dx++)
                blend_ls_px(x + o + dx, y + o + dy, RGB565(100, 175, 215), 42);
    }
    int s = (cell >= 12) ? (cell - 5) : (cell - 2);
    if (s < 2) s = 2;
    int o = (cell - s) / 2;
    for (int dy = 0; dy < s; dy++)
        for (int dx = 0; dx < s; dx++)
            put_ls_px(x + o + dx, y + o + dy, col);
}

/* 6x10 方块点阵字体（参考图：每个数字 6 列 × 10 行，笔画 2 格宽） */
static const uint8_t g_pix6x10[10][10] = {
    /* 0 */ {0x3F, 0x3F, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x3F, 0x3F},
    /* 1 */ {0x0C, 0x1C, 0x3C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x3F, 0x3F},
    /* 2 */ {0x3F, 0x3F, 0x03, 0x03, 0x3F, 0x3F, 0x30, 0x30, 0x3F, 0x3F},
    /* 3 */ {0x3F, 0x3F, 0x03, 0x03, 0x3F, 0x3F, 0x03, 0x03, 0x3F, 0x3F},
    /* 4 */ {0x33, 0x33, 0x33, 0x33, 0x3F, 0x3F, 0x03, 0x03, 0x03, 0x03},
    /* 5 */ {0x3F, 0x3F, 0x30, 0x30, 0x3F, 0x3F, 0x03, 0x03, 0x3F, 0x3F},
    /* 6 */ {0x3F, 0x3F, 0x30, 0x30, 0x3F, 0x3F, 0x33, 0x33, 0x3F, 0x3F},
    /* 7 */ {0x3F, 0x3F, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03},
    /* 8 */ {0x3F, 0x3F, 0x33, 0x33, 0x3F, 0x3F, 0x33, 0x33, 0x3F, 0x3F},
    /* 9 */ {0x3F, 0x3F, 0x33, 0x33, 0x3F, 0x3F, 0x03, 0x03, 0x3F, 0x3F},
};

/* 小方块像素：实心正方形，不切角 */
static void draw_square_dot(int x, int y, int size, uint16_t col)
{
    if (size <= 0) return;
    for (int dy = 0; dy < size; dy++) {
        for (int dx = 0; dx < size; dx++) {
            put_ls_px(x + dx, y + dy, col);
        }
    }
}

static void draw_pixel_square_string(const char *s, int left_x, int top_y, int cell,
                                     int dot, uint16_t col)
{
    int len = (int)strlen(s);
    int off = (cell - dot) / 2;
    for (int i = 0; i < len; i++) {
        const uint8_t *glyph = pix_glyph(s[i]);
        int base_col = i * 6;
        if (!glyph) continue;
        for (int r = 0; r < 7; r++) {
            uint8_t bits = glyph[r];
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10 >> c)) {
                    int x = left_x + (base_col + c) * cell + off;
                    int y = top_y + r * cell + off;
                    draw_square_dot(x, y, dot, col);
                }
            }
        }
    }
}

/* 参考图样式：六位 HH:MM:SS 同尺寸 6×10 方块点阵，冒号为上下两个 2×2 方块 */
static int pixel_hms_cols(const char *s)
{
    int cols = 0, n = 0;
    for (int i = 0; s[i]; i++) {
        cols += (s[i] == ':') ? 2 : 6;
        n++;
    }
    if (n > 1) cols += n - 1;
    return cols;
}

static void draw_pixel_hms_square(const char *s, int center_x, int top_y, int cell,
                                  int dot, uint16_t col)
{
    int cols = pixel_hms_cols(s);
    int left_x = center_x - (cols * cell) / 2;
    int off = (cell - dot) / 2;
    int pen = 0;
    for (int i = 0; s[i]; i++) {
        if (s[i] == ':') {
            for (int r = 0; r < 10; r++) {
                if (r == 2 || r == 3 || r == 6 || r == 7) {
                    for (int c = 0; c < 2; c++) {
                        int x = left_x + (pen + c) * cell + off;
                        int y = top_y + r * cell + off;
                        draw_square_dot(x, y, dot, col);
                    }
                }
            }
            pen += 2;
        } else if (s[i] >= '0' && s[i] <= '9') {
            const uint8_t *glyph = g_pix6x10[s[i] - '0'];
            for (int r = 0; r < 10; r++) {
                uint8_t bits = glyph[r];
                for (int c = 0; c < 6; c++) {
                    if (bits & (0x20 >> c)) {
                        int x = left_x + (pen + c) * cell + off;
                        int y = top_y + r * cell + off;
                        draw_square_dot(x, y, dot, col);
                    }
                }
            }
            pen += 6;
        } else {
            pen += 6;
        }
        pen += 1;
    }
}

/* 小号像素块图标：参考像素风 WiFi / 电池图标，实心方块拼接（非散点） */
static void draw_pixel_block(int x, int y, int w, int h, uint16_t col)
{
    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++)
            put_ls_px(x + xx, y + yy, col);
}

static void draw_status_wifi_pixel_sz(const clock_theme_t *th, int cx, int top, int wifi, int cell)
{
    static const char *rows[8] = {
        "...#####...",
        ".##.....##.",
        "#.........#",
        "....###....",
        "..##...##..",
        ".#.......#.",
        "....###....",
        ".....#.....",
    };
    int x = cx - (11 * cell) / 2;
    uint16_t col = wifi ? th->col_icon : th->col_date;
    for (int r = 0; r < 8; r++) {
        for (int c = 0; c < 11; c++) {
            if (rows[r][c] == '#')
                draw_pixel_block(x + c * cell, top + r * cell, cell, cell, col);
        }
    }
    if (!wifi) {
        /* 断开状态叠加斜杠 */
        for (int i = 0; i <= 7; i++) {
            int c = 1 + i;
            int r = (i * 7) / 8;
            draw_pixel_block(x + c * cell, top + r * cell, 2, 2, th->col_icon);
        }
    }
}

static void draw_status_wifi_pixel(const clock_theme_t *th, int cx, int top, int wifi)
{
    draw_status_wifi_pixel_sz(th, cx, top, wifi, 3);
}

static void draw_pct_pixel_right_sz(int right_x, int cy, int pct, uint16_t col, int cell, int dot)
{
    char s[16];
    snprintf(s, sizeof(s), "%d%%", pct);
    int len = (int)strlen(s);
    if (len <= 0) return;
    int cols = len * 5 + (len - 1);
    int x = right_x - cols * cell;
    int y = cy - (7 * cell) / 2;
    int off = (cell - dot) / 2;
    for (int i = 0; i < len; i++) {
        const uint8_t *g = pix_glyph(s[i]);
        if (!g) continue;
        int base_col = i * 6;
        for (int r = 0; r < 7; r++) {
            uint8_t bits = g[r];
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10 >> c))
                    draw_pixel_block(x + (base_col + c) * cell + off,
                                     y + r * cell + off, dot, dot, col);
            }
        }
    }
}

/* 小号像素电池（参考图 2）：左侧正极 + 矩形外框 + 5 格竖向电量条；充电时显示像素闪电 */
static void draw_pct_pixel_right(int right_x, int cy, int pct, uint16_t col)
{
    draw_pct_pixel_right_sz(right_x, cy, pct, col, 3, 2);
}

static void draw_status_battery_pixel_sz(const clock_theme_t *th, int left_x, int top, int pct, int charging, int ps)
{
    int x = left_x;
    int y = top;
    uint16_t outline = th->col_icon;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    /* 正极凸起（左侧） */
    draw_pixel_block(x, y + 3 * ps, ps, 3 * ps, outline);
    /* 电池外框：18 列 × 9 行 */
    draw_pixel_block(x + 1 * ps, y, 18 * ps, ps, outline);
    draw_pixel_block(x + 1 * ps, y + 8 * ps, 18 * ps, ps, outline);
    draw_pixel_block(x + 1 * ps, y, ps, 9 * ps, outline);
    draw_pixel_block(x + 18 * ps, y, ps, 9 * ps, outline);

    if (charging) {
        /* 充电闪电：亮度呼吸脉冲（周期 1.2s），像素风格 60ms 重绘因此能平滑闪动 */
        static const char *bolt[7] = {
            "..##..",
            ".##...",
            "##....",
            "#####.",
            "..##..",
            ".##...",
            "##....",
        };
        int ca = charge_anim_level();
        uint16_t dimc = charge_mix565(th->col_charge, RGB565(0, 0, 0), 82);
        uint16_t bc = charge_mix565(dimc, th->col_charge, ca);
        int bx = x + 6 * ps;
        int by = y + 1 * ps;
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 6; c++)
                if (bolt[r][c] == '#')
                    draw_pixel_block(bx + c * ps, by + r * ps, ps, ps, bc);
    } else {
        static const int bar_cols[5] = { 3, 6, 9, 12, 15 };
        int lit = (pct * 5 + 50) / 100;
        if (lit < 0) lit = 0;
        if (lit > 5) lit = 5;
        uint16_t empty_col = RGB565(46, 56, 74);
        uint16_t fill_col = (pct <= 20) ? RGB565(255, 165, 70) : th->col_fill;
        for (int i = 0; i < 5; i++) {
            uint16_t col = (i < lit) ? fill_col : empty_col;
            for (int r = 2; r <= 6; r++)
                draw_pixel_block(x + bar_cols[i] * ps, y + r * ps, 2 * ps, ps, col);
        }
    }
}

/* 顶部中间简洁小号像素猫脸：33x27px，4 种表情每 2.5 秒切换 */
static void draw_status_battery_pixel(const clock_theme_t *th, int left_x, int top, int pct, int charging)
{
    draw_status_battery_pixel_sz(th, left_x, top, pct, charging, 2);
}

static void draw_pixel_cat_face(const clock_theme_t *th, uint64_t phase_ms)
{
    static const char *head[9] = {
        ".#.......#.",
        ".##.....##.",
        ".#########.",
        "###########",
        "###########",
        "###########",
        "###########",
        ".#########.",
        "..#######..",
    };
    static const uint16_t holes[4][9] = {
        /* 正常 */ {0,0,0,0, 0x088,0,0x020,0,0},
        /* 眨眼 */ {0,0,0,0, 0,0x18C,0x020,0,0},
        /* 开心 */ {0,0,0,0, 0x088,0x154,0,0x070,0},
        /* 惊讶 */ {0,0,0,0, 0x088,0x088,0x020,0x020,0},
    };
    int kind = (int)((phase_ms % 10000ull) / 2500ull);
    if (kind < 0 || kind > 3) kind = 0;
    const int cell = 3;
    int x0 = 400 - (11 * cell) / 2;
    int y0 = 30;
    for (int r = 0; r < 9; r++) {
        uint16_t h = holes[kind][r];
        for (int c = 0; c < 11; c++) {
            if (head[r][c] != '#') continue;
            if (h & (1u << c)) continue;
            draw_pixel_block(x0 + c * cell, y0 + r * cell, cell, cell, th->col_time);
        }
    }
    /* 两侧各两根方块胡须（上排齐脸边，下排随脸颊收窄） */
    draw_pixel_block(x0 - 2 * cell, y0 + 5 * cell, 2 * cell, cell, th->col_time);
    draw_pixel_block(x0 + 11 * cell, y0 + 5 * cell, 2 * cell, cell, th->col_time);
    draw_pixel_block(x0 - 1 * cell, y0 + 7 * cell, 2 * cell, cell, th->col_time);
    draw_pixel_block(x0 + 10 * cell, y0 + 7 * cell, 2 * cell, cell, th->col_time);
}

/* 像素小猫底部奔跑：前腿/后腿成对摆动的腾跃跑姿 + 轻微起伏 + 速度线，10 秒一轮 */
static void draw_pixel_cat_scene(const clock_theme_t *th, uint64_t phase_ms)
{
    const int cell = 3;
    const int line_y = 438;
    draw_pixel_block(60, line_y, 680, 3, RGB565(76, 94, 118));

    int phase = (int)(phase_ms % 10000ull);
    const int x_left = 64;
    const int x_right = 736 - 18 * cell;
    int x = x_left + (int)((long long)phase * (x_right - x_left) / 10000);
    int frame = (phase / 80) & 3;
    int yoff = (frame == 1 || frame == 2) ? -2 : 0;
    int y = line_y - 11 * cell + yoff;
    uint16_t col = th->col_time;

    /* 身后两条速度线 */
    if (x > 42) {
        draw_pixel_block(x - 12, y + 5 * cell, 6, 3, RGB565(72, 88, 112));
        draw_pixel_block(x - 24, y + 5 * cell, 6, 3, RGB565(52, 66, 88));
    }

    /* 身体 */
    for (int c = 4; c <= 10; c++) draw_pixel_block(x + c * cell, y + 4 * cell, cell, cell, col);
    for (int r = 5; r <= 6; r++)
        for (int c = 3; c <= 11; c++) draw_pixel_block(x + c * cell, y + r * cell, cell, cell, col);
    for (int c = 4; c <= 10; c++) draw_pixel_block(x + c * cell, y + 7 * cell, cell, cell, col);

    /* 头部（朝右）与两只耳朵 */
    draw_pixel_block(x + 12 * cell, y + 1 * cell, cell, cell, col);
    draw_pixel_block(x + 16 * cell, y + 1 * cell, cell, cell, col);
    for (int c = 11; c <= 13; c++) draw_pixel_block(x + c * cell, y + 2 * cell, cell, cell, col);
    for (int c = 15; c <= 17; c++) draw_pixel_block(x + c * cell, y + 2 * cell, cell, cell, col);
    for (int c = 11; c <= 17; c++) {
        draw_pixel_block(x + c * cell, y + 3 * cell, cell, cell, col);
        if (c != 15) draw_pixel_block(x + c * cell, y + 4 * cell, cell, cell, col); /* 眼睛留黑 */
        draw_pixel_block(x + c * cell, y + 5 * cell, cell, cell, col);
    }
    for (int c = 12; c <= 17; c++) draw_pixel_block(x + c * cell, y + 6 * cell, cell, cell, col);
    for (int c = 13; c <= 16; c++) draw_pixel_block(x + c * cell, y + 7 * cell, cell, cell, col);

    /* 尾巴：根部略粗，向上弯曲并随步伐轻摆 */
    static const signed char tail[4][6][2] = {
        { {2,5}, {2,6}, {1,5}, {1,4}, {0,4}, {0,3} },
        { {2,5}, {2,6}, {1,5}, {1,4}, {1,3}, {0,3} },
        { {2,5}, {2,6}, {1,5}, {1,4}, {1,3}, {2,3} },
        { {2,5}, {2,6}, {1,5}, {1,4}, {1,3}, {0,3} },
    };
    for (int i = 0; i < 6; i++) {
        int tx = tail[frame][i][0], ty = tail[frame][i][1];
        draw_pixel_block(x + tx * cell, y + ty * cell, cell, cell, col);
    }

    /* 4 帧跑姿：伸展 → 收腿腾空 → 伸展腾空 → 落地 */
    static const signed char legs0[][2] = {
        {4,8},{3,9},{4,9},{3,10},
        {6,8},{5,9},{6,9},{5,10},
        {9,8},{9,9},{10,9},{10,10},
        {11,8},{11,9},{12,9},{12,10},
    };
    static const signed char legs1[][2] = {
        {4,8},{4,9}, {6,8},{6,9}, {9,8},{9,9}, {11,8},{11,9},
    };
    static const signed char legs3[][2] = {
        {4,8},{4,9},{4,10}, {6,8},{6,9},{6,10},
        {9,8},{9,9},{9,10}, {11,8},{11,9},{11,10},
    };
    const signed char (*legs)[2] = legs0;
    int leg_n = (int)(sizeof(legs0) / sizeof(legs0[0]));
    if (frame == 1) { legs = legs1; leg_n = (int)(sizeof(legs1) / sizeof(legs1[0])); }
    else if (frame == 3) { legs = legs3; leg_n = (int)(sizeof(legs3) / sizeof(legs3[0])); }
    for (int i = 0; i < leg_n; i++) {
        int lx = legs[i][0], ly = legs[i][1];
        draw_pixel_block(x + lx * cell, y + ly * cell, cell, cell, col);
    }
}

static int draw_pixel_string(const char *s, int left_x, int top_y, int cell,
                             uint16_t col, int with_unlit)
{
    int len = (int)strlen(s);
    if (len <= 0) return 0;
    int cols = len * 5 + (len - 1);
    int w = cols * cell;
    for (int i = 0; i < len; i++) {
        const uint8_t *glyph = pix_glyph(s[i]);
        int base_col = i * 6;
        for (int r = 0; r < 7; r++) {
            uint8_t rowbits = glyph ? glyph[r] : 0;
            for (int c = 0; c < 5; c++) {
                int lit = (rowbits & (0x10 >> c)) != 0;
                int x = left_x + (base_col + c) * cell;
                int y = top_y + r * cell;
                if (lit) draw_led_dot(x, y, cell, 1, col);
                else if (with_unlit) draw_led_dot(x, y, cell, 0, col);
            }
        }
    }
    return w;
}

/* 参考图 TC002 的“双排 LED 屏”效果：上 3 行 + 中间黑缝 + 下 4 行 */
static int draw_pixel_string_dual(const char *s, int left_x, int top_y, int cell,
                                  int band_gap, uint16_t col, int with_unlit)
{
    int len = (int)strlen(s);
    if (len <= 0) return 0;
    int cols = len * 5 + (len - 1);
    int w = cols * cell;
    for (int i = 0; i < len; i++) {
        const uint8_t *glyph = pix_glyph(s[i]);
        int base_col = i * 6;
        for (int r = 0; r < 7; r++) {
            uint8_t rowbits = glyph ? glyph[r] : 0;
            int y = top_y + r * cell + (r >= 3 ? band_gap : 0);
            for (int c = 0; c < 5; c++) {
                int lit = (rowbits & (0x10 >> c)) != 0;
                int x = left_x + (base_col + c) * cell;
                if (lit) draw_led_dot(x, y, cell, 1, col);
                else if (with_unlit) draw_led_dot(x, y, cell, 0, col);
            }
        }
    }
    return w;
}

static int pixel_string_width(const char *s, int cell)
{
    int len = (int)strlen(s);
    if (len <= 0) return 0;
    return (len * 5 + (len - 1)) * cell;
}

/* 单个 UTF-8 码点（调用方推进指针） */
static int utf8_cp(const char *s, int *step)
{
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) { *step = 1; return c; }
    if ((c & 0xE0) == 0xC0 && s[1]) {
        *step = 2;
        return ((c & 0x1F) << 6) | ((unsigned char)s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && s[1] && s[2]) {
        *step = 3;
        return ((c & 0x0F) << 12) | (((unsigned char)s[1] & 0x3F) << 6) |
               ((unsigned char)s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *step = 4;
        return ((c & 0x07) << 18) | (((unsigned char)s[1] & 0x3F) << 12) |
               (((unsigned char)s[2] & 0x3F) << 6) | ((unsigned char)s[3] & 0x3F);
    }
    *step = 1;
    return c;
}

static int measure_text_utf8(int font, const char *s, int gap, int *out_yMin, int *out_yMax)
{
    int w = 0, count = 0;
    int yMin = 9999, yMax = -9999;
    for (int i = 0; s[i]; ) {
        int step = 1;
        int cp = utf8_cp(s + i, &step);
        i += step;
        const glyph_t *g = find_glyph(font, cp);
        if (!g) continue;
        w += g->adv + gap;
        count++;
        if (g->h > 0) {
            if (g->yoff < yMin) yMin = g->yoff;
            if (g->yoff + g->h > yMax) yMax = g->yoff + g->h;
        }
    }
    if (count > 0) w -= gap;
    if (yMin > yMax) { yMin = 0; yMax = 0; }
    if (out_yMin) *out_yMin = yMin;
    if (out_yMax) *out_yMax = yMax;
    return w;
}

static void draw_text_utf8_centered(int font, const char *s, int left_x, int center_y,
                                    int gap, uint16_t col, int alpha)
{
    int yMin, yMax;
    measure_text_utf8(font, s, gap, &yMin, &yMax);
    int top = center_y - (yMin + yMax) / 2;
    int x = left_x;
    for (int i = 0; s[i]; ) {
        int step = 1;
        int cp = utf8_cp(s + i, &step);
        i += step;
        const glyph_t *g = find_glyph(font, cp);
        if (!g) continue;
        draw_glyph_char(g, x + g->xoff, top + g->yoff, col, alpha);
        x += g->adv + gap;
    }
}

/* 描边胶囊：深色底 + 彩色描边 + 居中文字 */
static void draw_outline_pill(int font, const char *text, int x, int y, int w, int h,
                              uint16_t border, uint16_t textCol, int gap)
{
    fill_round_rect(x, y, w, h, h / 2, RGB565(5, 10, 20));
    for (int py = y; py < y + h; py++) {
        for (int px = x; px < x + w; px++) {
            if (!in_round_rect(px, py, x, y, w, h, h / 2)) continue;
            if (in_round_rect(px, py, x + 2, y + 2, w - 4, h - 4, h / 2 - 2)) continue;
            blend_ls_px(px, py, border, 240);
        }
    }
    int tw = measure_text_utf8(font, text, gap, NULL, NULL);
    draw_text_utf8_centered(font, text, x + (w - tw) / 2, y + h / 2, gap, textCol, 255);
}

static void draw_smart_pills(const clock_theme_t *th, int year, int month, int mday,
                             const char *wd, int pct)
{
    char ds[16], wds[32], ps[16];
    snprintf(ds, sizeof(ds), "%04d-%02d-%02d", year, month, mday);
    snprintf(wds, sizeof(wds), "星期%s", wd);
    snprintf(ps, sizeof(ps), "%d%%", pct);
    int f1 = th->date_font, f2 = th->pct_font, gap = 1;
    int pad = 18, h = 46, y = 30, pgap = 14;
    int w1 = measure_text_utf8(f1, ds, gap, NULL, NULL) + pad * 2;
    int w2 = measure_text_utf8(f1, wds, gap, NULL, NULL) + pad * 2;
    int w3 = measure_text_utf8(f2, ps, gap, NULL, NULL) + pad * 2;
    if (w3 < 80) w3 = 80;
    int total = w1 + w2 + w3 + pgap * 2;
    int x = 400 - total / 2;
    draw_outline_pill(f1, ds, x, y, w1, h, RGB565(60, 222, 255), RGB565(178, 246, 255), gap);
    x += w1 + pgap;
    draw_outline_pill(f1, wds, x, y, w2, h, RGB565(160, 130, 255), RGB565(222, 212, 255), gap);
    x += w2 + pgap;
    draw_outline_pill(f2, ps, x, y, w3, h, RGB565(226, 112, 255), RGB565(255, 228, 250), gap);
}

static void draw_pixel_led_box(int x, int y, int w, int h, uint16_t border, uint16_t fill)
{
    const int b = 3, c = 3;
    fill_round_rect(x + b, y + b, w - 2 * b, h - 2 * b, 0, fill);
    fill_round_rect(x + c, y, w - 2 * c, b, 0, border);
    fill_round_rect(x + c, y + h - b, w - 2 * c, b, 0, border);
    fill_round_rect(x, y + c, b, h - 2 * c, 0, border);
    fill_round_rect(x + w - b, y + c, b, h - 2 * c, 0, border);
}

static void draw_pixel_center_string(const char *s, int cx, int cy, int cell, int dot, uint16_t col)
{
    int len = (int)strlen(s);
    if (len <= 0) return;
    int cols = len * 5 + (len - 1);
    int off = (cell - dot) / 2;
    int w = cols * cell - (cell - dot);
    int h = 7 * cell - (cell - dot);
    int vx = cx - w / 2;
    int vy = cy - h / 2;
    draw_pixel_square_string(s, vx - off, vy - off, cell, dot, col);
}

static void draw_seg7_digit(int x, int y, int w, int h, int t, int digit,
                            uint16_t on, uint16_t off);

static inline void put_aa_px(int px, int py, uint16_t col, int alpha)
{
    if (alpha <= 0) return;
    if ((unsigned)px >= (unsigned)LS_W || (unsigned)py >= (unsigned)LS_H) return;
    if (alpha >= 255) put_ls_px(px, py, col);
    else blend_ls_px(px, py, col, alpha);
}

/* 抗锯齿圆角矩形：直线部分整块填充，仅四个圆角做 4x4 超采样 */
static void fill_round_rect_aa(int x, int y, int w, int h, int r, uint16_t col, int alpha)
{
    if (w <= 0 || h <= 0 || alpha <= 0) return;
    if (r < 0) r = 0;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int py = y; py < y + h; py++) {
        int x0 = x, x1 = x + w;
        if (py < y + r || py >= y + h - r) { x0 = x + r; x1 = x + w - r; }
        for (int px = x0; px < x1; px++) put_aa_px(px, py, col, alpha);
    }
    if (r <= 0) return;
    int r8 = r * 8;
    long rr = (long)r8 * r8;
    for (int c = 0; c < 4; c++) {
        int px0 = (c & 1) ? x + w - r : x;
        int py0 = (c & 2) ? y + h - r : y;
        int cx = (c & 1) ? x + w - r : x + r;
        int cy = (c & 2) ? y + h - r : y + r;
        for (int py = py0; py < py0 + r; py++) {
            for (int px = px0; px < px0 + r; px++) {
                int inside = 0;
                for (int sy = 0; sy < 4; sy++) {
                    int dy = (py * 8 + 2 * sy + 1) - cy * 8;
                    for (int sx = 0; sx < 4; sx++) {
                        int dx = (px * 8 + 2 * sx + 1) - cx * 8;
                        if ((long)dx * dx + (long)dy * dy <= rr) inside++;
                    }
                }
                if (inside > 0) put_aa_px(px, py, col, alpha * inside / 16);
            }
        }
    }
}

static void fill_circle_aa(int cx, int cy, int r, uint16_t col, int alpha)
{
    if (r <= 0 || alpha <= 0) return;
    int r8 = r * 8;
    long rr = (long)r8 * r8;
    for (int py = cy - r; py <= cy + r; py++) {
        for (int px = cx - r; px <= cx + r; px++) {
            int inside = 0;
            for (int sy = 0; sy < 4; sy++) {
                int dy = (py * 8 + 2 * sy + 1) - cy * 8;
                for (int sx = 0; sx < 4; sx++) {
                    int dx = (px * 8 + 2 * sx + 1) - cx * 8;
                    if ((long)dx * dx + (long)dy * dy <= rr) inside++;
                }
            }
            if (inside > 0) put_aa_px(px, py, col, alpha * inside / 16);
        }
    }
}

static void draw_capsule_aa(int x0, int y0, int x1, int y1, int r, uint16_t col, int alpha)
{
    if (r <= 0 || alpha <= 0) return;
    int minx = (x0 < x1 ? x0 : x1) - r - 1;
    int maxx = (x0 > x1 ? x0 : x1) + r + 1;
    int miny = (y0 < y1 ? y0 : y1) - r - 1;
    int maxy = (y0 > y1 ? y0 : y1) + r + 1;
    double vx = x1 - x0, vy = y1 - y0;
    double len2 = vx * vx + vy * vy;
    double rr = (double)r * r;
    for (int py = miny; py <= maxy; py++) {
        for (int px = minx; px <= maxx; px++) {
            int inside = 0;
            for (int sy = 0; sy < 4; sy++) {
                double fy = py + (sy + 0.5) / 4.0;
                for (int sx = 0; sx < 4; sx++) {
                    double fx = px + (sx + 0.5) / 4.0;
                    double t = 0.0;
                    if (len2 > 0.0001) {
                        t = ((fx - x0) * vx + (fy - y0) * vy) / len2;
                        if (t < 0.0) t = 0.0;
                        else if (t > 1.0) t = 1.0;
                    }
                    double dx = fx - (x0 + t * vx);
                    double dy = fy - (y0 + t * vy);
                    if (dx * dx + dy * dy <= rr) inside++;
                }
            }
            if (inside > 0) put_aa_px(px, py, col, alpha * inside / 16);
        }
    }
}

static void draw_wifi_arc_led(int cx, int cy, int r, int thick, uint16_t col, int alpha)
{
    int rmax = r + thick / 2 + 1;
    int r8 = r * 8;
    int half4 = thick * 4;
    long rlo = (long)(r8 - half4) * (r8 - half4);
    long rhi = (long)(r8 + half4) * (r8 + half4);
    int cy8 = cy * 8;
    for (int py = cy - rmax; py < cy; py++) {
        for (int px = cx - rmax; px <= cx + rmax; px++) {
            int inside = 0;
            for (int sy = 0; sy < 4; sy++) {
                int f8y = py * 8 + 2 * sy + 1;
                int dy = cy8 - f8y;
                if (dy <= 0) continue;
                for (int sx = 0; sx < 4; sx++) {
                    int f8x = px * 8 + 2 * sx + 1;
                    int dx = f8x - cx * 8;
                    int adx = dx < 0 ? -dx : dx;
                    if (adx * 100 > dy * 94) continue;
                    long d2 = (long)dx * dx + (long)dy * dy;
                    if (d2 >= rlo && d2 <= rhi) inside++;
                }
            }
            if (inside > 0) put_aa_px(px, py, col, alpha * inside / 16);
        }
    }
}

/* LED 电子表风格图标：圆润弧线 WiFi / 圆角分段电池，与七段数码管同一视觉语言 */
static void draw_status_wifi_led(const clock_theme_t *th, int cx, int cy, int wifi)
{
    uint16_t col = wifi ? th->col_icon : RGB565(64, 88, 104);
    int alpha = wifi ? 255 : 190;
    static const int lens[4] = { 46, 36, 26, 16 };
    const int thk = 7, gap = 5;
    int y = cy - (4 * thk + 3 * gap) / 2;
    for (int i = 0; i < 4; i++) {
        int w = lens[i];
        fill_round_rect_aa(cx - w / 2, y + i * (thk + gap), w, thk, thk / 2, col, alpha);
    }
    if (!wifi) {
        draw_capsule_aa(cx - 26, cy - 30, cx + 26, cy + 30, 3, th->col_accent, 220);
    }
}

static void draw_status_battery_led(const clock_theme_t *th, int x, int y, int pct, int charging)
{
    int w = 68, h = 32, wall = 5, r = 7;
    uint16_t outline = th->col_icon;
    uint16_t bg = RGB565(0, 0, 0);
    fill_round_rect_aa(x, y, w, h, r, outline, 255);
    fill_round_rect_aa(x + wall, y + wall, w - 2 * wall, h - 2 * wall, r - wall, bg, 255);
    fill_round_rect_aa(x + w - 1, y + (h - 14) / 2, 6, 14, 2, outline, 255);

    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int lit = (pct * 5 + 99) / 100;
    if (lit < 1 && (pct > 0 || charging)) lit = 1;
    if (lit > 5) lit = 5;
    int ix = x + wall, iy = y + wall, iw = w - 2 * wall, ih = h - 2 * wall;
    int bw = 8, bgap = 4;
    int total = 5 * bw + 4 * bgap;
    int bx = ix + (iw - total) / 2;
    uint16_t litc = charging ? th->col_charge : th->col_icon;
    uint16_t offc = RGB565(10, 26, 34);
    for (int i = 0; i < 5; i++) {
        uint16_t col = (i < lit) ? litc : offc;
        if (charging && i < lit) {
            /* 充电时电量格波浪式明暗变化 */
            int ph = (int)((mono_ms() / 130ull + (uint64_t)i) % 8ull);
            int lv = (ph < 4) ? ph * 25 : (8 - ph) * 25;
            col = charge_mix565(RGB565(12, 34, 42), th->col_charge, 25 + lv * 75 / 100);
        }
        fill_round_rect_aa(bx + i * (bw + bgap), iy, bw, ih, 2, col, 255);
    }
}

static void draw_seg7_pct_led(int right_x, int cy, int pct, uint16_t on, uint16_t off)
{
    char s[8];
    snprintf(s, sizeof(s), "%d", pct);
    int len = (int)strlen(s);
    if (len <= 0) return;
    const int w = 18, h = 30, t = 5, gap = 6, pw = 18;
    int total = len * w + (len - 1) * gap + gap + pw;
    int x = right_x - total;
    int y = cy - h / 2;
    for (int i = 0; i < len; i++) {
        draw_seg7_digit(x, y, w, h, t, s[i] - '0', on, off);
        x += w + gap;
    }
    fill_circle_aa(x + 4, y + 8, 3, on, 255);
    fill_circle_aa(x + 14, y + h - 8, 3, on, 255);
    draw_capsule_aa(x + pw - 3, y + 4, x + 3, y + h - 4, 2, on, 255);
}

static void draw_seg7_digit(int x, int y, int w, int h, int t, int digit,
                            uint16_t on, uint16_t off)
{
    static const uint8_t segmap[10] = {
        0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F
    };
    if (digit < 0 || digit > 9) return;
    uint8_t m = segmap[digit];
    int half = h / 2;
    int vlen = half - t;
    int hx = x + t;
    int hw = w - 2 * t;
    int r = t / 2;
    fill_round_rect_aa(hx, y, hw, t, r, (m & 0x01) ? on : off, 255);
    fill_round_rect_aa(x + w - t, y + t / 2, t, vlen, r, (m & 0x02) ? on : off, 255);
    fill_round_rect_aa(x + w - t, y + half + t / 2, t, vlen, r, (m & 0x04) ? on : off, 255);
    fill_round_rect_aa(hx, y + h - t, hw, t, r, (m & 0x08) ? on : off, 255);
    fill_round_rect_aa(x, y + half + t / 2, t, vlen, r, (m & 0x10) ? on : off, 255);
    fill_round_rect_aa(x, y + t / 2, t, vlen, r, (m & 0x20) ? on : off, 255);
    fill_round_rect_aa(hx, y + half - t / 2, hw, t, r, (m & 0x40) ? on : off, 255);
}

static void draw_led_seg7_clock(int hour, int minute, int second, const clock_theme_t *th)
{
    int digits[4] = { hour / 10, hour % 10, minute / 10, minute % 10 };
    const int w = 118, h = 224, t = 22, gap = 22, colonW = 40;
    int total = 4 * w + 4 * gap + colonW;
    int x = (LS_W - total) / 2;
    int y = 132;
    uint16_t on = th->col_time;
    uint16_t off = RGB565(8, 20, 26);
    draw_seg7_digit(x, y, w, h, t, digits[0], on, off);
    x += w + gap;
    draw_seg7_digit(x, y, w, h, t, digits[1], on, off);
    x += w + gap;
    int cxm = x + colonW / 2;
    int r = t / 2 + 1;
    int c_on = ((second & 1) == 0);
    fill_circle_aa(cxm, y + h * 34 / 100, r, c_on ? th->col_accent : off, 255);
    fill_circle_aa(cxm, y + h * 66 / 100, r, c_on ? th->col_accent : off, 255);
    x += colonW + gap;
    draw_seg7_digit(x, y, w, h, t, digits[2], on, off);
    x += w + gap;
    draw_seg7_digit(x, y, w, h, t, digits[3], on, off);

    /* small seconds at right, like a classic digital watch */
    int sw = 34, sh = 70, st = 8, sgap = 9;
    int sx = 720, sy = 214;
    uint16_t son = th->col_accent;
    uint16_t soff = RGB565(8, 20, 26);
    draw_seg7_digit(sx, sy, sw, sh, st, second / 10, son, soff);
    draw_seg7_digit(sx + sw + sgap, sy, sw, sh, st, second % 10, son, soff);
}

static void draw_led_pills(const clock_theme_t *th, int year, int month, int mday,
                           const char *wd, int pct)
{
    (void)pct;
    char ds[16], wds[32];
    snprintf(ds, sizeof(ds), "%04d-%02d-%02d", year, month, mday);
    snprintf(wds, sizeof(wds), "星期%s", wd);

    const int w = 22, h = 40, t = 6, gap = 8, hw = 14;
    const int wd_gap = 28;
    int date_w = 0;
    int n = (int)strlen(ds);
    for (int i = 0; i < n; i++) {
        date_w += (ds[i] == '-') ? hw : w;
        if (i + 1 < n) date_w += gap;
    }
    int wd_w = measure_text_utf8(7, wds, 1, NULL, NULL);
    int total = date_w + wd_gap + wd_w;
    int x = (LS_W - total) / 2;
    int cy = 418;
    int dy = cy - h / 2;
    uint16_t on = th->col_date;
    uint16_t off = RGB565(8, 20, 26);
    uint16_t wd_col = RGB565(210, 238, 252);

    int pen = x;
    for (int i = 0; i < n; i++) {
        if (ds[i] == '-') {
            fill_round_rect(pen, dy + h / 2 - t / 2, hw, t, t / 2, on);
            pen += hw + gap;
        } else {
            draw_seg7_digit(pen, dy, w, h, t, ds[i] - '0', on, off);
            pen += w + gap;
        }
    }
    draw_text_utf8_centered(7, wds, x + date_w + wd_gap, cy, 1, wd_col, 255);
}

static void draw_hline_ink(int x0, int x1, int y, int thick, uint16_t col, int alpha)
{
    if (x1 < x0) { int t = x0; x0 = x1; x1 = t; }
    for (int py = y; py < y + thick; py++)
        for (int px = x0; px <= x1; px++)
            blend_ls_px(px, py, col, alpha);
}

/* ---- 墨水屏：日期两侧配细墨线 ---- */
static void draw_eink_date(const clock_theme_t *th, int year, int month, int mday,
                           const char *wd)
{
    char ds[64];
    snprintf(ds, sizeof(ds), "%04d-%02d-%02d 星期%s", year, month, mday, wd);
    int gap = 2;
    int yMin, yMax;
    int w = measure_text_utf8(th->date_font, ds, gap, &yMin, &yMax);
    int cx = 400, cy = 366;
    int lx = cx - w / 2 - 28, rx = cx + w / 2 + 28;
    draw_hline_ink(110, lx, cy - 1, 3, th->col_date, 190);
    draw_hline_ink(rx, 690, cy - 1, 3, th->col_date, 190);
    draw_hline_ink(lx - 8, lx, cy - 4, 9, th->col_date, 190);
    draw_hline_ink(rx, rx + 8, cy - 4, 9, th->col_date, 190);
    draw_text_utf8_centered(th->date_font, ds, cx - w / 2, cy, gap, th->col_date, 250);
}

/* ---- 翻页时钟：卡片 + 中缝 + 彩色胶囊 ---- */
static void draw_flip_card(int x, int y, int w, int h, int digit, const clock_theme_t *th)
{
    int r = 14;
    uint16_t topC = RGB565(216, 245, 252);
    uint16_t botC = RGB565(166, 218, 242);
    for (int py = y; py < y + h; py++) {
        int t = (py - y) * 255 / (h - 1);
        uint16_t rowC = rgb_mix565(topC, botC, t);
        for (int px = x; px < x + w; px++) {
            if (!in_round_rect(px, py, x, y, w, h, r)) continue;
            if (!in_round_rect(px, py, x + 2, y + 2, w - 4, h - 4, r - 2))
                put_ls_px(px, py, RGB565(118, 188, 220));
            else
                put_ls_px(px, py, rowC);
        }
    }
    const glyph_t *g = find_glyph(0, '0' + digit);
    if (g && g->w > 0 && g->h > 0) {
        int gx = x + (w - g->w) / 2;
        int gy = y + (h - g->h) / 2;
        draw_glyph_char(g, gx, gy, th->col_time, 255);
    }
    int ymid = y + h / 2;
    /* 翻页下半片轻微暗面 */
    for (int py = ymid + 2; py < y + h - 3; py++)
        for (int px = x + 3; px < x + w - 3; px++)
            if (in_round_rect(px, py, x, y, w, h, r))
                blend_ls_px(px, py, RGB565(20, 42, 66), 16);
    /* 中缝 */
    for (int px = x + 1; px < x + w - 1; px++) {
        blend_ls_px(px, ymid, RGB565(16, 30, 52), 235);
        blend_ls_px(px, ymid + 1, RGB565(16, 30, 52), 225);
    }
    /* 两侧铰链缺口 */
    fill_round_rect(x - 2, ymid - 7, 7, 15, 3, RGB565(8, 14, 28));
    fill_round_rect(x + w - 5, ymid - 7, 7, 15, 3, RGB565(8, 14, 28));
}

static void draw_flip_seconds_card(int x, int y, int w, int h, int second, const clock_theme_t *th)
{
    int r = 10;
    uint16_t topC = RGB565(216, 245, 252);
    uint16_t botC = RGB565(166, 218, 242);
    for (int py = y; py < y + h; py++) {
        int t = (py - y) * 255 / (h - 1);
        uint16_t rowC = rgb_mix565(topC, botC, t);
        for (int px = x; px < x + w; px++) {
            if (!in_round_rect(px, py, x, y, w, h, r)) continue;
            if (!in_round_rect(px, py, x + 2, y + 2, w - 4, h - 4, r - 2))
                put_ls_px(px, py, RGB565(118, 188, 220));
            else
                put_ls_px(px, py, rowC);
        }
    }
    char ss[4];
    snprintf(ss, sizeof(ss), "%02d", second);
    int f = th->date_font, gap = 1;
    int tw = measure_text_utf8(f, ss, gap, NULL, NULL);
    draw_text_utf8_centered(f, ss, x + (w - tw) / 2, y + h / 2, gap, th->col_time, 255);
    int ymid = y + h / 2;
    for (int px = x + 1; px < x + w - 1; px++) {
        blend_ls_px(px, ymid, RGB565(16, 30, 52), 230);
        blend_ls_px(px, ymid + 1, RGB565(16, 30, 52), 215);
    }
}

#define FLIP_MAIN_MS 620.0
#define FLIP_SEC_MS 380.0
static int g_flip_state_init = 0;
static int g_flip_from_digits[4] = { -1, -1, -1, -1 };
static int g_flip_to_digits[4] = { -1, -1, -1, -1 };
static int g_flip_from_sec = -1, g_flip_to_sec = -1;
static int g_flip_main_anim = 0, g_flip_sec_anim = 0;
static uint64_t g_flip_main_t0 = 0, g_flip_sec_t0 = 0;
static uint64_t g_flip_last_frame_ms = 0;

static void flip_anim_sync(int hour, int minute, int second)
{
    int cur[4] = { hour / 10, hour % 10, minute / 10, minute % 10 };
    uint64_t now = mono_ms();
    if (!g_flip_state_init) {
        for (int i = 0; i < 4; i++) {
            g_flip_from_digits[i] = cur[i];
            g_flip_to_digits[i] = cur[i];
        }
        g_flip_from_sec = second;
        g_flip_to_sec = second;
        g_flip_state_init = 1;
        return;
    }
    int diff = 0;
    for (int i = 0; i < 4; i++) {
        if (cur[i] != g_flip_to_digits[i]) diff = 1;
    }
    if (diff) {
        for (int i = 0; i < 4; i++) {
            g_flip_from_digits[i] = g_flip_to_digits[i];
            g_flip_to_digits[i] = cur[i];
        }
        g_flip_main_t0 = now;
        g_flip_main_anim = 1;
    }
    if (second != g_flip_to_sec) {
        g_flip_from_sec = g_flip_to_sec;
        g_flip_to_sec = second;
        g_flip_sec_t0 = now;
        g_flip_sec_anim = 1;
    }
}

static int flip_anim_active(uint64_t now)
{
    if (!g_flip_state_init) return 0;
    if (g_flip_main_anim && now < g_flip_main_t0 + (uint64_t)(FLIP_MAIN_MS + 120.0)) return 1;
    if (g_flip_sec_anim && now < g_flip_sec_t0 + (uint64_t)(FLIP_SEC_MS + 120.0)) return 1;
    return 0;
}

static void draw_flip_glyph_pixels(const glyph_t *g, int gx, int gy, uint16_t color,
                                   double scale_y, int anchor_y, int clip_top, int clip_bot)
{
    if (!g || g->w <= 0 || g->h <= 0) return;
    const uint8_t *mask = g_assets + ASSET_GLYPH_OFF + g->off;
    for (int yy = 0; yy < g->h; yy++) {
        int sy = gy + yy;
        int dy = (scale_y == 1.0) ? sy : iround(anchor_y + (sy - anchor_y) * scale_y);
        if (dy < clip_top || dy >= clip_bot) continue;
        if (dy < 0 || dy >= LS_H) continue;
        const uint8_t *mrow = mask + (size_t)yy * g->w;
        for (int xx = 0; xx < g->w; xx++) {
            int px = gx + xx;
            if (px < 0 || px >= LS_W) continue;
            int a = mrow[xx];
            if (!a) continue;
            blend_ls_px(px, dy, color, a);
        }
    }
}

static void draw_flip_text_masked(int font, const char *text, int left_x, int center_y,
                                  int gap, uint16_t color,
                                  double scale_y, int anchor_y, int clip_top, int clip_bot)
{
    int yMin, yMax;
    measure_text_utf8(font, text, gap, &yMin, &yMax);
    int top = center_y - (yMin + yMax) / 2;
    int x = left_x;
    for (int i = 0; text[i]; ) {
        int step = 1;
        int cp = utf8_cp(text + i, &step);
        i += step;
        const glyph_t *g = find_glyph(font, cp);
        if (!g) continue;
        draw_flip_glyph_pixels(g, x + g->xoff, top + g->yoff, color, scale_y, anchor_y, clip_top, clip_bot);
        x += g->adv + gap;
    }
}

static int flip_card_bg_px(int x, int y, int w, int h, int r, uint16_t topC, uint16_t botC,
                            int px, int py, uint16_t *out)
{
    if (px < x || px >= x + w || py < y || py >= y + h) return 0;
    if (!in_round_rect(px, py, x, y, w, h, r)) return 0;
    if (!in_round_rect(px, py, x + 2, y + 2, w - 4, h - 4, r - 2)) {
        *out = RGB565(118, 188, 220);
    } else {
        int t = (py - y) * 255 / (h - 1);
        *out = rgb_mix565(topC, botC, t);
    }
    return 1;
}

static void flip_draw_card_bg_half(int x, int y, int w, int h, int r,
                                   int clip_y0, int clip_y1)
{
    uint16_t topC = RGB565(216, 245, 252), botC = RGB565(166, 218, 242);
    for (int py = clip_y0; py < clip_y1; py++) {
        for (int px = x; px < x + w; px++) {
            uint16_t c;
            if (flip_card_bg_px(x, y, w, h, r, topC, botC, px, py, &c))
                put_ls_px(px, py, c);
        }
    }
}

static void flip_draw_card_bg_flap(int x, int y, int w, int h, int r,
                                   int src_y0, int src_y1, double scale, int anchor_y,
                                   int clip_y0, int clip_y1, int dark)
{
    uint16_t topC = RGB565(216, 245, 252), botC = RGB565(166, 218, 242);
    for (int py = src_y0; py < src_y1; py++) {
        int dy = iround(anchor_y + (py - anchor_y) * scale);
        if (dy < clip_y0 || dy >= clip_y1) continue;
        for (int px = x; px < x + w; px++) {
            uint16_t c;
            if (!flip_card_bg_px(x, y, w, h, r, topC, botC, px, py, &c)) continue;
            if (dark > 0) c = rgb_mix565(c, RGB565(8, 16, 30), dark);
            put_ls_px(px, dy, c);
        }
    }
}

/* 翻页动画主卡片：上半片先向下折，露出新数字上半；随后下半片展开成新数字 */
static void draw_flip_card_anim(int x, int y, int w, int h, int old_digit, int new_digit,
                                double prog, const clock_theme_t *th)
{
    if (old_digit == new_digit || prog >= 1.0) {
        draw_flip_card(x, y, w, h, new_digit, th);
        return;
    }
    if (prog < 0.0) prog = 0.0;
    int r = 14;
    const glyph_t *gOld = find_glyph(0, '0' + old_digit);
    const glyph_t *gNew = find_glyph(0, '0' + new_digit);
    int ymid = y + h / 2;
    uint16_t col = th->col_time;
    int gxOld = 0, gyOld = 0, gxNew = 0, gyNew = 0;
    int hasOld = (gOld && gOld->w > 0 && gOld->h > 0);
    int hasNew = (gNew && gNew->w > 0 && gNew->h > 0);
    if (hasOld) { gxOld = x + (w - gOld->w) / 2; gyOld = y + (h - gOld->h) / 2; }
    if (hasNew) { gxNew = x + (w - gNew->w) / 2; gyNew = y + (h - gNew->h) / 2; }

    if (prog < 0.5) {
        double u = prog / 0.5;
        double phi = pow(u, 1.5) * 1.5707963267948966;
        double s = cos(phi);
        int dark = (int)(170.0 * sin(phi));
        uint16_t flapCol = rgb_mix565(col, RGB565(8, 16, 30), dark);
        /* 上半：新卡片底 + 新数字上半（旧上半翻走后露出） */
        flip_draw_card_bg_half(x, y, w, h, r, y, ymid);
        if (hasNew) draw_flip_glyph_pixels(gNew, gxNew, gyNew, col, 1.0, 0, y, ymid);
        /* 下半：旧卡片底 + 旧数字下半 */
        flip_draw_card_bg_half(x, y, w, h, r, ymid, y + h);
        if (hasOld) draw_flip_glyph_pixels(gOld, gxOld, gyOld, col, 1.0, 0, ymid, y + h);
        /* 旧的上半张卡片与数字一起向下折叠变暗 */
        flip_draw_card_bg_flap(x, y, w, h, r, y, ymid, s, ymid, y, ymid, dark);
        if (hasOld) draw_flip_glyph_pixels(gOld, gxOld, gyOld, flapCol, s, ymid, y, ymid);
        /* 折叠片移动边缘高光 + 投影，让翻页动作更明显 */
        int edge_y = iround(ymid + (y - ymid) * s);
        if (edge_y > y && edge_y < ymid) {
            for (int px = x + 4; px < x + w - 4; px++) {
                blend_ls_px(px, edge_y, RGB565(236, 252, 255), 210);
                blend_ls_px(px, edge_y + 1, RGB565(8, 18, 32), 120);
            }
        }
    } else {
        double u = (prog - 0.5) / 0.5;
        double phi = (1.0 - pow(1.0 - u, 1.6)) * 1.5707963267948966;
        double q = sin(phi);
        int dark = (int)(155.0 * cos(phi));
        uint16_t flapCol = rgb_mix565(col, RGB565(8, 16, 30), dark);
        /* 上半：新卡片底 + 新数字上半 */
        flip_draw_card_bg_half(x, y, w, h, r, y, ymid);
        if (hasNew) draw_flip_glyph_pixels(gNew, gxNew, gyNew, col, 1.0, 0, y, ymid);
        /* 下半：旧卡片底 + 旧数字下半 */
        flip_draw_card_bg_half(x, y, w, h, r, ymid, y + h);
        if (hasOld) draw_flip_glyph_pixels(gOld, gxOld, gyOld, col, 1.0, 0, ymid, y + h);
        /* 新的下半张卡片与数字一起从中缝向下展开 */
        flip_draw_card_bg_flap(x, y, w, h, r, ymid, y + h, q, ymid, ymid, y + h, dark);
        if (hasNew) draw_flip_glyph_pixels(gNew, gxNew, gyNew, flapCol, q, ymid, ymid, y + h);
        /* 展开片下缘高光 + 投影 */
        int edge_y = iround(ymid + (y + h - ymid) * q);
        if (edge_y > ymid && edge_y < y + h - 2) {
            for (int px = x + 4; px < x + w - 4; px++) {
                blend_ls_px(px, edge_y, RGB565(236, 252, 255), 210);
                blend_ls_px(px, edge_y + 1, RGB565(8, 18, 32), 120);
            }
        }
    }
    /* 翻页下半片轻微暗面 */
    for (int py = ymid + 2; py < y + h - 3; py++)
        for (int px = x + 3; px < x + w - 3; px++)
            if (in_round_rect(px, py, x, y, w, h, r))
                blend_ls_px(px, py, RGB565(20, 42, 66), 16);
    /* 中缝 */
    for (int px = x + 1; px < x + w - 1; px++) {
        blend_ls_px(px, ymid, RGB565(16, 30, 52), 235);
        blend_ls_px(px, ymid + 1, RGB565(16, 30, 52), 225);
    }
    /* 两侧铰链缺口 */
    fill_round_rect(x - 2, ymid - 7, 7, 15, 3, RGB565(8, 14, 28));
    fill_round_rect(x + w - 5, ymid - 7, 7, 15, 3, RGB565(8, 14, 28));
}

static void draw_flip_seconds_card_anim(int x, int y, int w, int h, int old_second, int new_second,
                                        double prog, const clock_theme_t *th)
{
    if (old_second == new_second || prog >= 1.0) {
        draw_flip_seconds_card(x, y, w, h, new_second, th);
        return;
    }
    if (prog < 0.0) prog = 0.0;
    int r = 10;
    char so[4], sn[4];
    snprintf(so, sizeof(so), "%02d", old_second);
    snprintf(sn, sizeof(sn), "%02d", new_second);
    int f = th->date_font, gap = 1;
    int two = measure_text_utf8(f, so, gap, NULL, NULL);
    int twn = measure_text_utf8(f, sn, gap, NULL, NULL);
    int lxo = x + (w - two) / 2, lxn = x + (w - twn) / 2;
    int cy = y + h / 2, ymid = cy;
    uint16_t col = th->col_time;

    if (prog < 0.5) {
        double u = prog / 0.5;
        double phi = pow(u, 1.5) * 1.5707963267948966;
        double s = cos(phi);
        int dark = (int)(170.0 * sin(phi));
        uint16_t flapCol = rgb_mix565(col, RGB565(8, 16, 30), dark);
        flip_draw_card_bg_half(x, y, w, h, r, y, ymid);
        draw_flip_text_masked(f, sn, lxn, cy, gap, col, 1.0, 0, y, ymid);
        flip_draw_card_bg_half(x, y, w, h, r, ymid, y + h);
        draw_flip_text_masked(f, so, lxo, cy, gap, col, 1.0, 0, ymid, y + h);
        flip_draw_card_bg_flap(x, y, w, h, r, y, ymid, s, ymid, y, ymid, dark);
        draw_flip_text_masked(f, so, lxo, cy, gap, flapCol, s, ymid, y, ymid);
        int edge_y = iround(ymid + (y - ymid) * s);
        if (edge_y > y && edge_y < ymid) {
            for (int px = x + 3; px < x + w - 3; px++) {
                blend_ls_px(px, edge_y, RGB565(236, 252, 255), 210);
                blend_ls_px(px, edge_y + 1, RGB565(8, 18, 32), 120);
            }
        }
    } else {
        double u = (prog - 0.5) / 0.5;
        double phi = (1.0 - pow(1.0 - u, 1.6)) * 1.5707963267948966;
        double q = sin(phi);
        int dark = (int)(155.0 * cos(phi));
        uint16_t flapCol = rgb_mix565(col, RGB565(8, 16, 30), dark);
        flip_draw_card_bg_half(x, y, w, h, r, y, ymid);
        draw_flip_text_masked(f, sn, lxn, cy, gap, col, 1.0, 0, y, ymid);
        flip_draw_card_bg_half(x, y, w, h, r, ymid, y + h);
        draw_flip_text_masked(f, so, lxo, cy, gap, col, 1.0, 0, ymid, y + h);
        flip_draw_card_bg_flap(x, y, w, h, r, ymid, y + h, q, ymid, ymid, y + h, dark);
        draw_flip_text_masked(f, sn, lxn, cy, gap, flapCol, q, ymid, ymid, y + h);
        int edge_y = iround(ymid + (y + h - ymid) * q);
        if (edge_y > ymid && edge_y < y + h - 1) {
            for (int px = x + 3; px < x + w - 3; px++) {
                blend_ls_px(px, edge_y, RGB565(236, 252, 255), 210);
                blend_ls_px(px, edge_y + 1, RGB565(8, 18, 32), 120);
            }
        }
    }
    for (int px = x + 1; px < x + w - 1; px++) {
        blend_ls_px(px, ymid, RGB565(16, 30, 52), 230);
        blend_ls_px(px, ymid + 1, RGB565(16, 30, 52), 215);
    }
}

static void flip_get_progress(uint64_t now, double *out_mp, double *out_sp)
{
    double mp = 1.0;
    if (g_flip_main_anim) {
        mp = (now >= g_flip_main_t0) ? (double)(now - g_flip_main_t0) / FLIP_MAIN_MS : 1.0;
        if (mp >= 1.0) {
            mp = 1.0;
            g_flip_main_anim = 0;
            for (int i = 0; i < 4; i++) g_flip_from_digits[i] = g_flip_to_digits[i];
        }
    }
    double sp = 1.0;
    if (g_flip_sec_anim) {
        sp = (now >= g_flip_sec_t0) ? (double)(now - g_flip_sec_t0) / FLIP_SEC_MS : 1.0;
        if (sp >= 1.0) {
            sp = 1.0;
            g_flip_sec_anim = 0;
            g_flip_from_sec = g_flip_to_sec;
        }
    }
    *out_mp = mp;
    *out_sp = sp;
}

static void draw_flip_clock_cards(int hour, int minute, int second, const clock_theme_t *th,
                                  double mp, double sp)
{
    const int card_w = 118, card_h = 188, card_y = 114, pair_gap = 14;
    const int left = 124;
    const int xs[4] = {
        left,
        left + card_w + pair_gap,
        left + 2 * card_w + pair_gap + 52,
        left + 3 * card_w + 2 * pair_gap + 52
    };
    const int digits[4] = { hour / 10, hour % 10, minute / 10, minute % 10 };
    for (int i = 0; i < 4; i++) {
        if (g_flip_main_anim && g_flip_from_digits[i] != g_flip_to_digits[i]) {
            draw_flip_card_anim(xs[i], card_y, card_w, card_h,
                                g_flip_from_digits[i], g_flip_to_digits[i], mp, th);
        } else {
            draw_flip_card(xs[i], card_y, card_w, card_h, digits[i], th);
        }
    }
    int cx = 400;
    fill_circle(cx, card_y + 58, 7, RGB565(150, 226, 250));
    fill_circle(cx, card_y + 130, 7, RGB565(150, 226, 250));
    if (g_flip_sec_anim && g_flip_from_sec != g_flip_to_sec) {
        draw_flip_seconds_card_anim(692, card_y + 50, 72, 88,
                                    g_flip_from_sec, g_flip_to_sec, sp, th);
    } else {
        draw_flip_seconds_card(692, card_y + 50, 72, 88, second, th);
    }
}

static void draw_flip_clock(int hour, int minute, int second, const clock_theme_t *th)
{
    flip_anim_sync(hour, minute, second);
    double mp, sp;
    flip_get_progress(mono_ms(), &mp, &sp);
    draw_flip_clock_cards(hour, minute, second, th, mp, sp);
}

static void draw_flip_pills(const clock_theme_t *th, int year, int month, int mday,
                            const char *wd_day)
{
    char ys[16], ms[8], ds[8], wd[32];
    snprintf(ys, sizeof(ys), "%04d", year);
    snprintf(ms, sizeof(ms), "%02d", month);
    snprintf(ds, sizeof(ds), "%02d", mday);
    snprintf(wd, sizeof(wd), "星期%s", wd_day);
    const char *texts[4] = { ys, ms, ds, wd };
    const uint16_t cols[4] = {
        RGB565(38, 112, 236), RGB565(240, 88, 48),
        RGB565(44, 182, 214), RGB565(56, 176, 92)
    };
    const int font = th->date_font, gap = 1, pill_h = 46, pad = 24, pgap = 14, min_w = 62;
    int widths[4], total = 0;
    for (int i = 0; i < 4; i++) {
        int w = measure_text_utf8(font, texts[i], gap, NULL, NULL);
        widths[i] = w + pad * 2;
        if (widths[i] < min_w) widths[i] = min_w;
        total += widths[i];
    }
    total += pgap * 3;
    int x = 400 - total / 2;
    int y = 389, cy = y + pill_h / 2;
    for (int i = 0; i < 4; i++) {
        fill_round_rect(x, y, widths[i], pill_h, pill_h / 2, cols[i]);
        int tw = measure_text_utf8(font, texts[i], gap, NULL, NULL);
        draw_text_utf8_centered(font, texts[i], x + (widths[i] - tw) / 2, cy, gap,
                                RGB565(255, 255, 255), 255);
        x += widths[i] + pgap;
    }
}

static void draw_centered_text(int font, const char *text, int cx, int cy, int gap,
                               uint16_t col, int alpha)
{
    if (!text || !text[0]) return;
    int w = measure_text_utf8(font, text, gap, NULL, NULL);
    draw_text_utf8_centered(font, text, cx - w / 2, cy, gap, col, alpha);
}

static void draw_dash_card_bg(int x, int y, int w, int h)
{
    fill_round_rect(x, y, w, h, 16, RGB565(11, 24, 44));
    for (int py = y; py < y + h; py++) {
        for (int px = x; px < x + w; px++) {
            if (!in_round_rect(px, py, x, y, w, h, 16)) continue;
            if (in_round_rect(px, py, x + 2, y + 2, w - 4, h - 4, 14)) continue;
            blend_ls_px(px, py, RGB565(46, 92, 150), 220);
        }
    }
}

static void draw_dash_cards(const clock_theme_t *th)
{
    const int left = 35, w = 172, gap = 14, y = 276, h = 160;
    /* 天气卡片 */
    int x = left;
    draw_dash_card_bg(x, y, w, h);
    const char *cond = (g_dash.valid && g_dash.w_cond[0]) ? g_dash.w_cond : "天气";
    const char *temp = (g_dash.valid && g_dash.w_temp[0]) ? g_dash.w_temp : "--";
    const char *icon = (g_dash.valid && g_dash.w_icon[0]) ? g_dash.w_icon : "cloud";
    draw_centered_text(7, cond, x + w / 2, y + 28, 1, RGB565(120, 220, 255), 245);
    draw_weather_icon(x + 34, y + 96, 21, icon);
    draw_centered_text(6, temp, x + 116, y + 96, 1, RGB565(245, 250, 255), 255);

    /* 3 个智能家居传感器卡片 */
    for (int i = 0; i < 3; i++) {
        x = left + (i + 1) * (w + gap);
        draw_dash_card_bg(x, y, w, h);
        const char *label = (g_dash.valid && g_dash.label[i][0]) ? g_dash.label[i] : "数据";
        const char *value = (g_dash.valid && g_dash.value[i][0]) ? g_dash.value[i] : "--";
        draw_centered_text(7, label, x + w / 2, y + 28, 1, RGB565(140, 192, 232), 245);
        uint16_t vcol = (i == 0) ? RGB565(130, 235, 255) : RGB565(245, 250, 255);
        draw_centered_text(6, value, x + w / 2, y + 98, 1, vcol, 255);
    }
    (void)th;
}

static int style_shows_seconds(int style)
{
    if (style == STYLE_CUSTOM) return g_cfg.show_seconds ? 1 : 0;
    return style == STYLE_NEON || style == STYLE_FLIP || style == STYLE_PIXEL || style == STYLE_LED;
}

/* ---------------- 显示增强：农历/节气/节日/闹钟/状态栏 ---------------- */
static const unsigned int s_lunar_info[200] = {
    0x04bd8, 0x04ae0, 0x0a570, 0x054d5, 0x0d260, 0x0d950, 0x16554, 0x056a0, 0x09ad0, 0x055d2,
    0x04ae0, 0x0a5b6, 0x0a4d0, 0x0d250, 0x1d255, 0x0b540, 0x0d6a0, 0x0ada2, 0x095b0, 0x14977,
    0x04970, 0x0a4b0, 0x0b4b5, 0x06a50, 0x06d40, 0x1ab54, 0x02b60, 0x09570, 0x052f2, 0x04970,
    0x06566, 0x0d4a0, 0x0ea50, 0x16a95, 0x05ad0, 0x02b60, 0x186e3, 0x092e0, 0x1c8d7, 0x0c950,
    0x0d4a0, 0x1d8a6, 0x0b550, 0x056a0, 0x1a5b4, 0x025d0, 0x092d0, 0x0d2b2, 0x0a950, 0x0b557,
    0x06ca0, 0x0b550, 0x15355, 0x04da0, 0x0a5b0, 0x14573, 0x052b0, 0x0a9a8, 0x0e950, 0x06aa0,
    0x0aea6, 0x0ab50, 0x04b60, 0x0aae4, 0x0a570, 0x05260, 0x0f263, 0x0d950, 0x05b57, 0x056a0,
    0x096d0, 0x04dd5, 0x04ad0, 0x0a4d0, 0x0d4d4, 0x0d250, 0x0d558, 0x0b540, 0x0b6a0, 0x195a6,
    0x095b0, 0x049b0, 0x0a974, 0x0a4b0, 0x0b27a, 0x06a50, 0x06d40, 0x0af46, 0x0ab60, 0x09570,
    0x04af5, 0x04970, 0x064b0, 0x074a3, 0x0ea50, 0x06b58, 0x05ac0, 0x0ab60, 0x096d5, 0x092e0,
    0x0c960, 0x0d954, 0x0d4a0, 0x0da50, 0x07552, 0x056a0, 0x0abb7, 0x025d0, 0x092d0, 0x0cab5,
    0x0a950, 0x0b4a0, 0x0baa4, 0x0ad50, 0x055d9, 0x04ba0, 0x0a5b0, 0x15176, 0x052b0, 0x0a930,
    0x07954, 0x06aa0, 0x0ad50, 0x05b52, 0x04b60, 0x0a6e6, 0x0a4e0, 0x0d260, 0x0ea65, 0x0d530,
    0x05aa0, 0x076a3, 0x096d0, 0x04afb, 0x04ad0, 0x0a4d0, 0x1d0b6, 0x0d250, 0x0d520, 0x0dd45,
    0x0b5a0, 0x056d0, 0x055b2, 0x049b0, 0x0a577, 0x0a4b0, 0x0aa50, 0x1b255, 0x06d20, 0x0ada0,
    0x14b63, 0x09370, 0x049f8, 0x04970, 0x064b0, 0x168a6, 0x0ea50, 0x06aa0, 0x1a6c4, 0x0aae0,
    0x092e0, 0x0d2e3, 0x0c960, 0x0d557, 0x0d4a0, 0x0da50, 0x05d55, 0x056a0, 0x0a6d0, 0x055d4,
    0x052d0, 0x0a9b8, 0x0a950, 0x0b4a0, 0x0b6a6, 0x0ad50, 0x055a0, 0x0aba4, 0x0a5b0, 0x052b0,
    0x0b273, 0x06930, 0x07337, 0x06aa0, 0x0ad50, 0x14b55, 0x04b60, 0x0a570, 0x054e4, 0x0d160,
    0x0e968, 0x0d520, 0x0daa0, 0x16aa6, 0x056d0, 0x04ae0, 0x0a9d4, 0x0a2d0, 0x0d150, 0x0f252,
};

static int lunar_year_days_idx(int idx)
{
    if (idx < 0 || idx >= 200) return 354;
    unsigned int yi = s_lunar_info[idx];
    int leap = (yi & 0xF) ? 1 : 0;
    int days = (12 + leap) * 29;
    unsigned int bits = yi >> 4;
    for (int i = 0; i < 12 + leap; i++) {
        if (bits & 1) days++;
        bits >>= 1;
    }
    return days;
}

static int lunar_month_days(unsigned int yi, int month, int leap)
{
    if (leap) return 29 + (int)((yi >> 16) & 1);
    return 29 + (int)((yi >> (16 - month)) & 1);
}

static long civil_days(int y, int m, int d)
{
    y -= (m <= 2);
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)(d - 1);
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097L + (long)doe - 719468L;
}

static void civil_from_days(long z, int *y, int *m, int *d)
{
    z += 719468L;
    long era = (z >= 0 ? z : z - 146096L) / 146097L;
    unsigned doe = (unsigned)(z - era * 146097L);
    unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int yy = (int)yoe + (int)(era * 400L);
    unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;
    int dd = (int)(doy - (153u * mp + 2u) / 5u) + 1;
    int mm = (int)mp + (mp < 10u ? 3 : -9);
    yy += (mm <= 2);
    if (y) *y = yy;
    if (m) *m = mm;
    if (d) *d = dd;
}

static int solar_to_lunar(int y, int m, int d, int *ly, int *lm, int *ld, int *leap)
{
    long offset = civil_days(y, m, d) - civil_days(1900, 1, 31);
    if (offset < 0) return -1;
    int idx = 0;
    for (; idx < 200; idx++) {
        int yd = lunar_year_days_idx(idx);
        if (offset < yd) break;
        offset -= yd;
    }
    if (idx >= 200) return -1;
    unsigned int yi = s_lunar_info[idx];
    int lmo = (int)(yi & 0xF);
    int cur = 0;
    for (int mo = 1; mo <= 12; mo++) {
        if (lmo > 0 && cur == lmo - 1) {
            int dl = lunar_month_days(yi, mo, 1);
            if (offset < dl) {
                if (ly) *ly = 1900 + idx;
                if (lm) *lm = mo;
                if (ld) *ld = (int)offset + 1;
                if (leap) *leap = 1;
                return 0;
            }
            offset -= dl;
            cur++;
        }
        int dn = lunar_month_days(yi, mo, 0);
        if (offset < dn) {
            if (ly) *ly = 1900 + idx;
            if (lm) *lm = mo;
            if (ld) *ld = (int)offset + 1;
            if (leap) *leap = 0;
            return 0;
        }
        offset -= dn;
        cur++;
    }
    return -1;
}

static const char *k_lunar_months[12] = { "正", "二", "三", "四", "五", "六", "七", "八", "九", "十", "冬", "腊" };
static const char *k_lunar_days[30] = {
    "初一","初二","初三","初四","初五","初六","初七","初八","初九","初十",
    "十一","十二","十三","十四","十五","十六","十七","十八","十九","二十",
    "廿一","廿二","廿三","廿四","廿五","廿六","廿七","廿八","廿九","三十"
};

static void lunar_text(int y, int m, int d, char *out, int osz)
{
    int ly = 0, lm = 0, ld = 0, leap = 0;
    if (solar_to_lunar(y, m, d, &ly, &lm, &ld, &leap) != 0 || lm < 1 || lm > 12 || ld < 1 || ld > 30) {
        snprintf(out, (size_t)osz, "农历--");
        return;
    }
    snprintf(out, (size_t)osz, "农历%s%s%s", leap ? "闰" : "", k_lunar_months[lm - 1], k_lunar_days[ld - 1]);
}

static const char *solar_term_name(int y, int m, int d)
{
    static const struct { int month; double c; const char *name; } terms[24] = {
        {1, 5.4055, "小寒"}, {1, 20.12, "大寒"}, {2, 3.87, "立春"}, {2, 18.73, "雨水"},
        {3, 5.63, "惊蛰"}, {3, 20.646, "春分"}, {4, 4.81, "清明"}, {4, 20.1, "谷雨"},
        {5, 5.52, "立夏"}, {5, 21.04, "小满"}, {6, 5.678, "芒种"}, {6, 21.37, "夏至"},
        {7, 7.108, "小暑"}, {7, 22.83, "大暑"}, {8, 7.5, "立秋"}, {8, 23.13, "处暑"},
        {9, 7.646, "白露"}, {9, 23.042, "秋分"}, {10, 8.318, "寒露"}, {10, 23.438, "霜降"},
        {11, 7.438, "立冬"}, {11, 22.36, "小雪"}, {12, 7.18, "大雪"}, {12, 21.94, "冬至"}
    };
    int yy = y % 100;
    for (int i = 0; i < 24; i++) {
        if (terms[i].month != m) continue;
        int day = (int)(yy * 0.2422 + terms[i].c) - (yy - 1) / 4;
        if (day == d) return terms[i].name;
    }
    return NULL;
}

static const char *festival_on(int y, int m, int d)
{
    static const struct { int mo, day; const char *name; } fixed[] = {
        {1, 1, "元旦"}, {2, 14, "情人节"}, {3, 8, "妇女节"}, {3, 12, "植树节"},
        {5, 1, "劳动节"}, {5, 4, "青年节"}, {6, 1, "儿童节"}, {8, 1, "建军节"},
        {9, 10, "教师节"}, {10, 1, "国庆节"}, {12, 24, "平安夜"}, {12, 25, "圣诞节"}
    };
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        if (fixed[i].mo == m && fixed[i].day == d) return fixed[i].name;
    int ly = 0, lm = 0, ld = 0, leap = 0;
    if (solar_to_lunar(y, m, d, &ly, &lm, &ld, &leap) == 0 && !leap) {
        if (lm == 1 && ld == 1) return "春节";
        if (lm == 1 && ld == 15) return "元宵";
        if (lm == 5 && ld == 5) return "端午";
        if (lm == 7 && ld == 7) return "七夕";
        if (lm == 8 && ld == 15) return "中秋";
        if (lm == 9 && ld == 9) return "重阳";
        if (lm == 12 && ld == 8) return "腊八";
    }
    int ny, nm, nd;
    long next = civil_days(y, m, d) + 1;
    civil_from_days(next, &ny, &nm, &nd);
    int nly = 0, nlm = 0, nld = 0, nleap = 0;
    if (solar_to_lunar(ny, nm, nd, &nly, &nlm, &nld, &nleap) == 0 && !nleap && nlm == 1 && nld == 1)
        return "除夕";
    return NULL;
}

typedef struct {
    int day_key;
    char lunar[32];
    char today[24];
    char term[16];
    char countdown[40];
} display_day_cache_t;
static display_day_cache_t g_disp_cache;

static void display_cache_update(int y, int m, int d)
{
    int key = y * 10000 + m * 100 + d;
    if (g_disp_cache.day_key == key) return;
    g_disp_cache.day_key = key;
    lunar_text(y, m, d, g_disp_cache.lunar, sizeof(g_disp_cache.lunar));
    const char *f = festival_on(y, m, d);
    const char *t = solar_term_name(y, m, d);
    snprintf(g_disp_cache.today, sizeof(g_disp_cache.today), "%s", f ? f : "");
    snprintf(g_disp_cache.term, sizeof(g_disp_cache.term), "%s", t ? t : "");
    g_disp_cache.countdown[0] = '\0';
    if (!f && !t) {
        long base = civil_days(y, m, d);
        for (int off = 1; off <= 60; off++) {
            int yy, mm, dd;
            civil_from_days(base + off, &yy, &mm, &dd);
            const char *nf = festival_on(yy, mm, dd);
            if (nf) {
                if (off == 1) snprintf(g_disp_cache.countdown, sizeof(g_disp_cache.countdown), "明天%s", nf);
                else snprintf(g_disp_cache.countdown, sizeof(g_disp_cache.countdown), "距%s%d天", nf, off);
                break;
            }
        }
    }
}

#define ALARM_EV_MAX 12
static char g_alarm_events[ALARM_EV_MAX][96];
static int g_alarm_event_count = 0;
static long g_alarm_event_ts = 0;
static int g_bottom_marquee_active = 0;
static uint64_t g_marquee_last_tick_ms = 0;
static uint64_t g_alarm_check_ms = 0;

/* 从闹钟插件生成的 /tmp/alarm_ui.txt 读取已启用且有效的全部定时内容（插件已排序、格式化、过滤停用项） */
static int parse_alarm_ui_file(char out[][96], int maxn)
{
    FILE *f = fopen("/tmp/alarm_ui.txt", "r");
    if (!f) return -1;
    char line[256];
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        size_t ln = strlen(line);
        while (ln > 0 && (line[ln - 1] == '\n' || line[ln - 1] == '\r')) line[--ln] = '\0';
        if (strncmp(line, "line", 4) != 0) continue;
        if (line[4] < '1' || line[4] > '9') continue;
        if (line[5] != '=') continue;
        const char *v = line + 6;
        if (!v[0]) continue;
        if (n < maxn) {
            snprintf(out[n], 96, "%s", v);
            n++;
        }
    }
    fclose(f);
    return n;
}

/* 兜底：直接读取 alarm_items.txt，只输出已启用且有效的条目，避免把节日提醒的默认 07:30 当成闹钟时间 */
static int parse_alarm_items_file(char out[][96], int maxn, long now_epoch)
{
    FILE *f = fopen("/var/upgrade/alarm_items.txt", "r");
    if (!f) return 0;
    char line[512];
    int n = 0;
    while (fgets(line, sizeof(line), f) && n < maxn) {
        size_t ln = strlen(line);
        while (ln > 0 && (line[ln - 1] == '\n' || line[ln - 1] == '\r')) line[--ln] = '\0';
        if (!line[0]) continue;
        char *fields[15];
        char *p = line;
        int fi = 0;
        while (fi < 15) {
            fields[fi++] = p;
            char *bar = strchr(p, '|');
            if (bar) { *bar = '\0'; p = bar + 1; } else break;
        }
        if (fi < 8) continue;
        if (!atoi(fields[7])) continue; /* 仅已启用 */
        const char *kind = fields[1];
        const char *title = fields[2];
        const char *hm = fields[3];
        const char *date = fields[4];
        char tmp[96] = "";
        if (!strcmp(kind, "alarm")) {
            int hh = 0, mm = 0;
            if (sscanf(hm, "%d:%d", &hh, &mm) != 2) continue;
            long ep = (fi > 6) ? atol(fields[6]) : 0;
            int days = (fi > 5) ? atoi(fields[5]) : 0;
            if (ep > 0) {
                if (ep <= now_epoch) continue;
                char md[12] = "";
                if (strlen(date) >= 10) snprintf(md, sizeof(md), "%.2s-%.2s", date + 5, date + 8);
                snprintf(tmp, sizeof(tmp), "%s %s %s", md[0] ? md : "一次", hm, title[0] ? title : "闹钟");
            } else {
                if (days <= 0) continue;
                const char *d = "每天";
                if (days == 62) d = "工作日";
                else if (days == 65) d = "周末";
                else if (days != 127) d = "自定义";
                snprintf(tmp, sizeof(tmp), "%s %s %s", d, hm, title[0] ? title : "闹钟");
            }
        } else if (!strcmp(kind, "reminder")) {
            long ep = (fi > 6) ? atol(fields[6]) : 0;
            if (ep <= now_epoch) continue;
            snprintf(tmp, sizeof(tmp), "%s %s %s", date, hm, title[0] ? title : "定时提醒");
        } else if (!strcmp(kind, "annual")) {
            snprintf(tmp, sizeof(tmp), "%s 节日提醒", title[0] ? title : "节日提醒");
        } else if (!strcmp(kind, "countdown")) {
            snprintf(tmp, sizeof(tmp), "倒计时 %s", title[0] ? title : "倒计时");
        }
        if (tmp[0] && n < maxn) {
            snprintf(out[n], 96, "%s", tmp);
            n++;
        }
    }
    fclose(f);
    return n;
}

/* 刷新底部定时内容；返回是否发生变化，供时钟循环及时重绘 */
static int next_alarm_refresh(long now_epoch)
{
    static uint64_t last_ms = 0;
    uint64_t nowms = mono_ms();
    if (last_ms != 0 && nowms - last_ms < 1500) return 0;
    last_ms = nowms;
    char new_ev[ALARM_EV_MAX][96];
    int n = parse_alarm_ui_file(new_ev, ALARM_EV_MAX);
    if (n < 0) n = parse_alarm_items_file(new_ev, ALARM_EV_MAX, now_epoch);
    int changed = (n != g_alarm_event_count);
    if (!changed) {
        for (int i = 0; i < n; i++) {
            if (strcmp(new_ev[i], g_alarm_events[i]) != 0) { changed = 1; break; }
        }
    }
    if (changed) {
        g_alarm_event_count = n;
        for (int i = 0; i < n; i++)
            snprintf(g_alarm_events[i], sizeof(g_alarm_events[i]), "%s", new_ev[i]);
    }
    g_alarm_event_ts = now_epoch;
    return changed;
}

static void draw_text_utf8_right(int font, const char *s, int right_x, int center_y,
                                 int gap, uint16_t col, int alpha)
{
    int w = measure_text_utf8(font, s, gap, NULL, NULL);
    draw_text_utf8_centered(font, s, right_x - w, center_y, gap, col, alpha);
}

static void draw_text_utf8_left(int font, const char *s, int left_x, int center_y,
                                int gap, uint16_t col, int alpha)
{
    draw_text_utf8_centered(font, s, left_x, center_y, gap, col, alpha);
}

static int bar_fit_parts(int font, const char *const *parts, int nparts, int max_w, int gap,
                         char *out, int osz, const char **used, int *used_n)
{
    char buf[512];
    buf[0] = '\0';
    int used_cnt = 0;
    for (int i = 0; i < nparts; i++) {
        if (!parts[i] || !parts[i][0]) continue;
        char trial[512];
        if (buf[0]) snprintf(trial, sizeof(trial), "%s · %s", buf, parts[i]);
        else snprintf(trial, sizeof(trial), "%s", parts[i]);
        if (measure_text_utf8(font, trial, gap, NULL, NULL) > max_w) continue;
        snprintf(buf, sizeof(buf), "%s", trial);
        used_cnt++;
        (void)used;
    }
    snprintf(out, (size_t)osz, "%s", buf);
    if (used_n) *used_n = used_cnt;
    return (int)strlen(buf);
}

static int text_utf8_supported(int font, const char *s)
{
    if (!s) return 0;
    for (int i = 0; s[i]; ) {
        int step = 1;
        int cp = utf8_cp(s + i, &step);
        i += step;
        if (cp == ' ') continue;
        if (!find_glyph(font, cp)) return 0;
    }
    return 1;
}


static void c_rect(int x, int y, int w, int h, uint16_t col, int alpha)
{
    for (int py = y; py < y + h; py++)
        for (int px = x; px < x + w; px++)
            blend_ls_px(px, py, col, alpha);
}

static void c_round_rect(int x, int y, int w, int h, int r, uint16_t col, int alpha)
{
    for (int py = y; py < y + h; py++)
        for (int px = x; px < x + w; px++)
            if (in_round_rect(px, py, x, y, w, h, r))
                blend_ls_px(px, py, col, alpha);
}

static void c_circle(int cx, int cy, int r, uint16_t col, int alpha)
{
    if (r <= 0) { blend_ls_px(cx, cy, col, alpha); return; }
    for (int py = cy - r; py <= cy + r; py++)
        for (int px = cx - r; px <= cx + r; px++) {
            int dx = px - cx, dy = py - cy;
            if (dx * dx + dy * dy <= r * r)
                blend_ls_px(px, py, col, alpha);
        }
}

static void c_line(int x0, int y0, int x1, int y1, int thick, uint16_t col, int alpha)
{
    int dx = x1 - x0, dy = y1 - y0;
    int steps = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
    if (steps <= 0) { c_circle(x0, y0, thick / 2, col, alpha); return; }
    int r = thick / 2;
    if (r < 0) r = 0;
    for (int i = 0; i <= steps; i++) {
        int x = x0 + dx * i / steps;
        int y = y0 + dy * i / steps;
        c_circle(x, y, r, col, alpha);
    }
}

static void c_arc(int cx, int cy, int r, int a0, int a1, int thick, uint16_t col, int alpha)
{
    int steps = (a1 - a0) * 2;
    if (steps < 1) steps = 1;
    for (int i = 0; i <= steps; i++) {
        int deg = a0 + (a1 - a0) * i / steps;
        /* 角度制：0° 向右, 逆时针增加(屏幕 y 向下)，270° 为正上方 */
        int d = deg % 360;
        if (d < 0) d += 360;
        int ph = (d * 8) / 45;
        int sn = isin_turn(ph);
        int cs = isin_turn((ph + 16) & 63);
        int x = cx + (r * cs) / 1000;
        int y = cy - (r * sn) / 1000;
        c_circle(x, y, thick / 2, col, alpha);
    }
}

/* 拟物风 WiFi 图标：底部圆点 + 向上展开的三层弧线 */
static void draw_custom_wifi_icon(int cx, int cy, int wifi, uint16_t col)
{
    uint16_t base = wifi ? RGB565(232, 247, 255) : RGB565(120, 136, 158);
    uint16_t hi = wifi ? RGB565(255, 255, 255) : RGB565(150, 165, 185);
    int by = cy + 6;
    if (wifi) c_circle(cx, cy - 1, 16, RGB565(90, 200, 255), 16);
    const int rr[3] = { 6, 11, 16 };
    for (int i = 0; i < 3; i++) {
        /* 0° 向右、逆时针为正：40°~140° 即向上展开的弧形 */
        c_arc(cx, by, rr[i], 40, 140, 3, base, wifi ? 255 : 190);
        if (wifi) c_arc(cx, by, rr[i], 68, 112, 1, hi, 150);
    }
    c_circle(cx, by, 2, base, 255);
    if (wifi) c_circle(cx - 1, by - 1, 1, hi, 220);
    if (!wifi) c_line(cx - 9, by - 17, cx + 9, by - 1, 3, RGB565(255, 120, 110), 235);
    (void)col;
}

/* 拟物风电池图标：金属外壳 + 玻璃高光 + 渐变电量 + 充电闪电 */
static void draw_custom_battery_icon(int x, int cy, int pct, int charging)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int ca = charging ? charge_anim_level() : 0;
    int w = 28, h = 18;
    int y = cy - h / 2;
    c_round_rect(x - 1, y - 1, w + 2, h + 2, 5, RGB565(4, 8, 16), 130);
    c_round_rect(x, y, w, h, 4, RGB565(228, 240, 250), 245);
    c_round_rect(x + 1, y + 1, w - 2, h - 2, 3, RGB565(78, 96, 116), 255);
    c_round_rect(x + 2, y + 2, w - 4, h - 4, 2, RGB565(14, 22, 34), 248);
    c_round_rect(x + w, cy - 4, 4, 8, 2, RGB565(214, 228, 240), 240);
    c_rect(x + w, cy - 2, 3, 4, RGB565(248, 252, 255), 220);
    c_rect(x + 4, y + 1, w - 8, 1, RGB565(255, 255, 255), 155);

    int iw = w - 6;
    int fw = iw * pct / 100;
    if (pct > 0 && fw < 1) fw = 1;
    uint16_t fc, fhi, flo;
    if (charging) {
        fc = charge_mix565(RGB565(24, 96, 62), RGB565(96, 224, 146), ca);
        fhi = charge_mix565(fc, RGB565(220, 255, 236), 60);
        flo = charge_mix565(RGB565(14, 52, 34), fc, 70);
    }
    else if (pct > 50) { fc = RGB565(92, 220, 132); fhi = RGB565(184, 255, 208); flo = RGB565(34, 148, 84); }
    else if (pct > 20) { fc = RGB565(255, 190, 72); fhi = RGB565(255, 236, 164); flo = RGB565(182, 118, 24); }
    else { fc = RGB565(255, 96, 84); fhi = RGB565(255, 176, 164); flo = RGB565(172, 42, 38); }
    if (fw > 0) {
        c_round_rect(x + 3, y + 3, fw, h - 6, 1, fc, 255);
        c_rect(x + 4, y + 3, fw > 2 ? fw - 2 : fw, 2, fhi, 210);
        c_rect(x + 4, y + h - 5, fw > 2 ? fw - 2 : fw, 1, flo, 210);
    }
    if (charging) {
        uint16_t bolt = charge_mix565(RGB565(132, 96, 24), RGB565(255, 244, 140), ca);
        c_line(x + w / 2 + 3, y + 3, x + w / 2 - 3, y + 9, 3, bolt, 255);
        c_line(x + w / 2 - 3, y + 9, x + w / 2 + 3, y + 9, 3, bolt, 255);
        c_line(x + w / 2 + 3, y + 9, x + w / 2 - 2, y + 15, 3, bolt, 255);
    }
}

static void custom_weather_sun(int cx, int cy, int r)
{
    c_circle(cx, cy, r + 5, RGB565(255, 170, 60), 24);
    for (int i = 0; i < 8; i++) {
        int ph = (i * 45 * 8 / 45) & 63;
        int sn = isin_turn(ph);
        int cs = isin_turn((ph + 16) & 63);
        int sx = (cs * (r + 4)) / 1000;
        int sy = (sn * (r + 4)) / 1000;
        int ex = (cs * (r + 8)) / 1000;
        int ey = (sn * (r + 8)) / 1000;
        c_line(cx + sx, cy - sy, cx + ex, cy - ey, 2, RGB565(255, 206, 92), 235);
    }
    c_circle(cx, cy, r, RGB565(255, 190, 62), 255);
    c_circle(cx - 1, cy - 1, r - 2, RGB565(255, 214, 96), 255);
    int hr = r / 3;
    if (hr < 1) hr = 1;
    c_circle(cx - r / 3, cy - r / 3, hr, RGB565(255, 246, 196), 225);
}

static void custom_weather_cloud(int cx, int cy, int dim)
{
    uint16_t dark  = dim ? RGB565(92, 108, 132) : RGB565(74, 96, 128);
    uint16_t base  = dim ? RGB565(158, 176, 198) : RGB565(176, 198, 224);
    uint16_t mid   = dim ? RGB565(180, 198, 220) : RGB565(202, 220, 240);
    uint16_t light = dim ? RGB565(212, 226, 244) : RGB565(236, 245, 255);
    /* 阴影底层 */
    c_circle(cx - 7, cy + 3, 8, dark, 220);
    c_circle(cx + 1, cy + 2, 10, dark, 220);
    c_circle(cx + 9, cy + 4, 7, dark, 220);
    c_round_rect(cx - 13, cy + 3, 30, 8, 4, dark, 220);
    /* 云体 */
    c_circle(cx - 8, cy, 8, base, 255);
    c_circle(cx + 1, cy - 2, 10, mid, 255);
    c_circle(cx + 9, cy + 1, 7, base, 255);
    c_round_rect(cx - 14, cy + 1, 32, 7, 4, base, 255);
    /* 高光 */
    c_circle(cx + 1, cy - 4, 7, light, 190);
    c_circle(cx - 8, cy - 2, 5, light, 155);
}

static void draw_custom_weather_icon(int cx, int cy, int code)
{
    int sun_only = (code == 0);
    int partly = (code == 1 || code == 2);
    int rain = ((code >= 51 && code <= 67) || (code >= 80 && code <= 82));
    int snow = ((code >= 71 && code <= 77) || code == 85 || code == 86);
    int fog = (code == 45 || code == 48);
    int thunder = (code >= 95);
    if (sun_only) {
        custom_weather_sun(cx, cy, 8);
        return;
    }
    if (partly) {
        custom_weather_sun(cx + 7, cy - 6, 5);
        custom_weather_cloud(cx - 2, cy + 3, 0);
        return;
    }
    if (code < 0 || code == 3) {
        custom_weather_cloud(cx, cy - 1, code < 0 ? 1 : 0);
        return;
    }
    custom_weather_cloud(cx, cy - 2, 0);
    if (fog) {
        c_line(cx - 10, cy + 9, cx + 8, cy + 9, 2, RGB565(196, 214, 232), 220);
        c_line(cx - 6, cy + 12, cx + 10, cy + 12, 2, RGB565(176, 196, 218), 200);
        c_line(cx - 10, cy + 15, cx + 4, cy + 15, 2, RGB565(160, 182, 206), 180);
    } else if (rain) {
        c_line(cx - 6, cy + 9, cx - 8, cy + 14, 2, RGB565(120, 205, 255), 245);
        c_line(cx, cy + 10, cx - 2, cy + 15, 2, RGB565(120, 205, 255), 245);
        c_line(cx + 6, cy + 9, cx + 4, cy + 14, 2, RGB565(120, 205, 255), 245);
    } else if (snow) {
        c_circle(cx - 6, cy + 12, 2, RGB565(232, 246, 255), 245);
        c_circle(cx, cy + 14, 2, RGB565(232, 246, 255), 245);
        c_circle(cx + 6, cy + 12, 2, RGB565(232, 246, 255), 245);
    }
    if (thunder) {
        uint16_t bolt = RGB565(255, 236, 120);
        c_line(cx + 3, cy + 6, cx - 2, cy + 12, 3, bolt, 255);
        c_line(cx - 2, cy + 12, cx + 3, cy + 12, 3, bolt, 255);
        c_line(cx + 3, cy + 12, cx - 1, cy + 18, 3, bolt, 255);
    }
}

/* 自定义时钟与自定义桌面共用 gb2312.ttf UI 字体 */
static int ui_text_width(const char *s, int size);
static int ui_text_width_nocache(const char *s, int size);
static void ui_draw_text(int x, int top_y, const char *s, int size, uint16_t color);
static void ui_draw_text_clip_rect(int x, int top_y, const char *s, int size, uint16_t color, int clip_x0, int clip_x1);
static void ui_draw_text_weight(int x, int top_y, const char *s, int size, uint16_t color, int weight);
static int ui_glyph_vcenter_delta(int ref_cp, int cp, int size);
static void ui_glyph_vbounds(int cp, int size, int top_y, int *y0, int *y1);
static int ui_glyph_hcenter_delta(int cp, int size);

static void custom_ui_text_left(const char *s, int left_x, int center_y, int size, uint16_t col)
{
    int top_y = center_y - (int)(size * 0.52f);
    ui_draw_text(left_x, top_y, s, size, col);
}

static void custom_ui_text_bold(const char *s, int left_x, int center_y, int size, uint16_t col, int bold)
{
    int top_y = center_y - (int)(size * 0.52f);
    ui_draw_text(left_x, top_y, s, size, col);
    if (bold) ui_draw_text(left_x + 1, top_y, s, size, col);
}

static void custom_ui_text_clip(const char *s, int left_x, int center_y, int size, uint16_t col,
                                int clip_x0, int clip_x1)
{
    int top_y = center_y - (int)(size * 0.52f);
    ui_draw_text_clip_rect(left_x, top_y, s, size, col, clip_x0, clip_x1);
}

static int custom_fit_parts(int ttf_size, const char *const *parts, int nparts, int max_w,
                            char *out, int osz)
{
    char buf[512] = "";
    for (int i = 0; i < nparts; i++) {
        if (!parts[i] || !parts[i][0]) continue;
        char trial[512];
        if (buf[0]) snprintf(trial, sizeof(trial), "%s · %s", buf, parts[i]);
        else snprintf(trial, sizeof(trial), "%s", parts[i]);
        if (ui_text_width_nocache(trial, ttf_size) > max_w) continue;
        snprintf(buf, sizeof(buf), "%s", trial);
    }
    snprintf(out, (size_t)osz, "%s", buf);
    return ui_text_width_nocache(buf, ttf_size);
}

/* 精致简约的彩色日历图标 */
static void draw_custom_date_icon(int cx, int cy)
{
    int w = 18, h = 18;
    int x = cx - w / 2, y = cy - h / 2;
    c_round_rect(x, y, w, h, 4, RGB565(232, 245, 255), 245);
    c_round_rect(x, y, w, 7, 3, RGB565(255, 104, 104), 255);
    c_rect(x + 2, y + 5, w - 4, 2, RGB565(255, 104, 104), 255);
    c_rect(x + 3, y, w - 6, 1, RGB565(255, 190, 186), 210);
    c_round_rect(x + 4, y - 1, 2, 4, 1, RGB565(214, 234, 250), 250);
    c_round_rect(x + 11, y - 1, 2, 4, 1, RGB565(214, 234, 250), 250);
    c_rect(x + 3, y + 9, 3, 3, RGB565(76, 170, 255), 245);
    c_rect(x + 8, y + 9, 3, 3, RGB565(76, 170, 255), 245);
    c_rect(x + 13, y + 9, 2, 3, RGB565(126, 204, 255), 230);
    c_rect(x + 3, y + 13, 3, 2, RGB565(126, 204, 255), 230);
    c_rect(x + 8, y + 13, 3, 2, RGB565(126, 204, 255), 230);
}

/* 精致简约的彩色闹钟图标 */
static void draw_custom_alarm_icon(int cx, int cy)
{
    c_circle(cx - 7, cy - 7, 4, RGB565(255, 194, 76), 245);
    c_circle(cx + 7, cy - 7, 4, RGB565(255, 194, 76), 245);
    c_circle(cx - 8, cy - 8, 2, RGB565(255, 238, 176), 210);
    c_circle(cx + 6, cy - 8, 2, RGB565(255, 238, 176), 210);
    c_line(cx - 5, cy + 7, cx - 7, cy + 10, 2, RGB565(255, 180, 70), 240);
    c_line(cx + 5, cy + 7, cx + 7, cy + 10, 2, RGB565(255, 180, 70), 240);
    c_circle(cx, cy, 10, RGB565(255, 176, 58), 255);
    c_circle(cx - 1, cy - 1, 8, RGB565(255, 214, 110), 255);
    c_circle(cx, cy, 7, RGB565(255, 252, 240), 255);
    c_line(cx, cy, cx, cy - 5, 2, RGB565(58, 86, 138), 255);
    c_line(cx, cy, cx + 4, cy + 2, 2, RGB565(58, 86, 138), 255);
    c_circle(cx, cy, 1, RGB565(255, 112, 70), 255);
}

static void draw_custom_top_bar(const clock_theme_t *th, int year, int month, int mday,
                                int wday, int pct, int charging, int wifi)
{
    (void)year; (void)month; (void)mday; (void)wday;
    const int fsize = 15;
    const int cy = 40;
    uint16_t bcol = th->col_date;

    /* 最左侧：天气图标 + 城市 + 天气状况 + 温度区间（字体略小） */
    if (g_cfg.show_weather) {
        char city[48] = "", cond[32] = "", temp[24] = "", trange[24] = "", wtext[128] = "";
        int wcode = -1, wx_valid = 0;
        pthread_mutex_lock(&g_weather_mutex);
        snprintf(city, sizeof(city), "%s", g_weather_city);
        snprintf(cond, sizeof(cond), "%s", g_weather_cond);
        snprintf(temp, sizeof(temp), "%s", g_weather_temp);
        snprintf(trange, sizeof(trange), "%s", g_weather_temp_range);
        wcode = g_weather_code;
        wx_valid = g_weather_valid;
        pthread_mutex_unlock(&g_weather_mutex);
        if (wx_valid) {
            const char *tstr = trange[0] ? trange : (temp[0] ? temp : "--");
            int show_city = (g_cfg.show_city && city[0]);
            int show_cond = (cond[0] != 0);
            if (show_city && show_cond)
                snprintf(wtext, sizeof(wtext), "%s %s %s", city, cond, tstr);
            else if (show_city)
                snprintf(wtext, sizeof(wtext), "%s %s", city, tstr);
            else if (show_cond)
                snprintf(wtext, sizeof(wtext), "%s %s", cond, tstr);
            else
                snprintf(wtext, sizeof(wtext), "%s", tstr);
        } else {
            snprintf(wtext, sizeof(wtext), "--℃");
        }
        draw_custom_weather_icon(42, cy, wx_valid ? wcode : -1);
        custom_ui_text_left(wtext, 62, cy, fsize, bcol);
    }

    /* 右侧：WiFi 在电量左边 · 电量文字靠右 */
    int right = 772;
    if (g_cfg.show_battery) {
        char pctS[16];
        snprintf(pctS, sizeof(pctS), "%d%%", pct);
        int pw = ui_text_width(pctS, fsize);
        custom_ui_text_left(pctS, right - pw, cy, fsize, bcol);
        int batt_x = right - pw - 8 - 32;
        draw_custom_battery_icon(batt_x, cy, pct, charging);
        right = batt_x - 16;
    }
    if (g_cfg.show_wifi)
        draw_custom_wifi_icon(right - 15, cy, wifi, bcol);
}

static int custom_bottom_font_px(void)
{
    switch (g_cfg.bottom_font_size) {
    case 1: return 15;
    case 2: return 18;
    case 3: return 21;
    case 4: return 24;
    default: return 18;
    }
}

static void draw_custom_bottom_bar(const clock_theme_t *th, int year, int month, int mday,
                                   long now_epoch)
{
    display_cache_update(year, month, mday);
    next_alarm_refresh(now_epoch);
    const int fsize = custom_bottom_font_px();
    const int pad_l = 18, pad_r = 26, iconW = 18, gap = 8;
    const int max_box_w = 744;
    const int max_text_w = max_box_w - pad_l - iconW - gap - pad_r;
    uint16_t bcol = th->col_date;
    static const char *wd_cn[] = { "日", "一", "二", "三", "四", "五", "六" };
    int wday = (int)((civil_days(year, month, mday) + 4) % 7);
    if (wday < 0) wday += 7;

    /* 第一行：日历图标 + 阳历/星期 + 农历 + 节气/节日/倒计时 */
    char s_solar[64] = "", s_lunar[40] = "", s_term[24] = "", s_fest[24] = "", s_cd[40] = "";
    const char *p1[6];
    int n1 = 0;
    if (g_cfg.show_date && g_cfg.show_weekday)
        snprintf(s_solar, sizeof(s_solar), "%d月%d日 周%s", month, mday, wd_cn[wday % 7]);
    else if (g_cfg.show_date)
        snprintf(s_solar, sizeof(s_solar), "%d月%d日", month, mday);
    else if (g_cfg.show_weekday)
        snprintf(s_solar, sizeof(s_solar), "周%s", wd_cn[wday % 7]);
    if (s_solar[0]) p1[n1++] = s_solar;
    if (g_cfg.show_lunar) { snprintf(s_lunar, sizeof(s_lunar), "%s", g_disp_cache.lunar); p1[n1++] = s_lunar; }
    if (g_cfg.show_solar_term && g_disp_cache.term[0]) { snprintf(s_term, sizeof(s_term), "%s", g_disp_cache.term); p1[n1++] = s_term; }
    if (g_cfg.show_festival && g_disp_cache.today[0]) { snprintf(s_fest, sizeof(s_fest), "%s", g_disp_cache.today); p1[n1++] = s_fest; }
    if (g_cfg.show_festival_countdown && g_disp_cache.countdown[0]) { snprintf(s_cd, sizeof(s_cd), "%s", g_disp_cache.countdown); p1[n1++] = s_cd; }
    char line1[512];
    custom_fit_parts(fsize, p1, n1, max_text_w, line1, sizeof(line1));
    int w1 = line1[0] ? ui_text_width_nocache(line1, fsize) : 0;

    /* 第二行：闹钟图标 + 全部已启用且有效的定时内容 */
    const char *p2[ALARM_EV_MAX];
    int n2 = 0;
    if (g_cfg.show_next_alarm && g_alarm_event_count > 0) {
        for (int k = 0; k < g_alarm_event_count && k < ALARM_EV_MAX; k++)
            p2[n2++] = g_alarm_events[k];
    } else {
        p2[n2++] = "今日无闹钟提醒";
    }
    char line2[1024] = "";
    for (int k = 0; k < n2; k++) {
        if (line2[0]) strncat(line2, " · ", sizeof(line2) - strlen(line2) - 1);
        strncat(line2, p2[k], sizeof(line2) - strlen(line2) - 1);
    }
    if (!line2[0]) { g_bottom_marquee_active = 0; return; }
    int w2 = ui_text_width_nocache(line2, fsize);

    /* 显示框宽度按最长一行自适应，整体上移并居中；高度随底部字号变化 */
    int contentW = w1 > w2 ? w1 : w2;
    int box_w = pad_l + iconW + gap + contentW + pad_r;
    if (box_w < 220) box_w = 220;
    if (box_w > max_box_w) box_w = max_box_w;
    int box_x = (800 - box_w) / 2;
    int line_gap = fsize + 16;
    int box_h = 40 + 2 * fsize;
    const int box_y = 352;
    int cy1 = box_y + 12 + fsize / 2;
    int cy2 = cy1 + line_gap;
    int text_x = box_x + pad_l + iconW + gap;
    int text_max = box_w - pad_l - iconW - gap - pad_r;

    uint16_t box_col = (uint16_t)g_cfg.box_color;
    int alpha_pct = g_cfg.box_alpha;
    if (alpha_pct < 0) alpha_pct = 0;
    if (alpha_pct > 100) alpha_pct = 100;
    int fill_a = alpha_pct * 255 / 100;
    int border_a = fill_a * 3 / 4;
    uint16_t border_col = rgb_mix565(box_col, RGB565(255, 255, 255), 120);
    c_round_rect(box_x, box_y, box_w, box_h, 16, border_col, border_a);
    c_round_rect(box_x + 1, box_y + 1, box_w - 2, box_h - 2, 15, box_col, fill_a);

    draw_custom_date_icon(box_x + pad_l + iconW / 2, cy1);
    if (line1[0]) custom_ui_text_left(line1, text_x, cy1, fsize, bcol);

    static char s_marquee_line[1024] = "";
    static uint64_t s_marquee_start = 0;
    int should_scroll = (n2 > 1 || w2 > text_max) && !(g_pwr_low || g_pwr_critical);
    g_bottom_marquee_active = should_scroll;
    draw_custom_alarm_icon(box_x + pad_l + iconW / 2, cy2);
    if (should_scroll) {
        if (strcmp(s_marquee_line, line2) != 0) {
            snprintf(s_marquee_line, sizeof(s_marquee_line), "%s", line2);
            s_marquee_start = mono_ms();
        }
        uint64_t elapsed = mono_ms() - s_marquee_start;
        int totalW = w2 + text_max + 60;
        int off = (int)((elapsed / 100ull) * 2ull) % totalW;
        int x = text_x + text_max - off;
        custom_ui_text_clip(line2, x, cy2, fsize, bcol, text_x, text_x + text_max);
    } else {
        s_marquee_line[0] = '\0';
        if (w2 > text_max) {
            char fit[1024];
            custom_fit_parts(fsize, p2, n2, text_max, fit, sizeof(fit));
            snprintf(line2, sizeof(line2), "%s", fit);
        }
        custom_ui_text_left(line2, text_x, cy2, fsize, bcol);
    }
}

static void draw_glyph_scaled_solid(const glyph_t *g, int x, int y, uint16_t color, int alpha, int scale_pm)
{
    if (!g || g->w <= 0 || g->h <= 0) return;
    if (scale_pm == 1000) {
        draw_glyph_char(g, x, y, color, alpha);
        return;
    }
    const uint8_t *mask = g_assets + ASSET_GLYPH_OFF + g->off;
    int dw = (g->w * scale_pm + 500) / 1000;
    int dh = (g->h * scale_pm + 500) / 1000;
    if (dw <= 0 || dh <= 0) return;
    for (int dy = 0; dy < dh; dy++) {
        int sy = dy * g->h / dh;
        for (int dx = 0; dx < dw; dx++) {
            int sx = dx * g->w / dw;
            uint8_t a = mask[sy * g->w + sx];
            if (!a) continue;
            blend_ls_px(x + dx, y + dy, color, (a * alpha) / 255);
        }
    }
}

static int custom_time_scale_pm(void)
{
    switch (g_cfg.time_size) {
    case 1: return 820;
    case 2: return 1000;
    case 3: return 1080;
    case 4: return 1160;
    default: return 1000;
    }
}

static int g_custom_time_ready = 0;
static int g_custom_time_fsize = 0;
static int g_custom_time_top = 0;
static int g_custom_time_weight = 0;
static int g_custom_sec_x = 0;
static int g_custom_sec_w = 0;
static int g_custom_clear_y0 = 0;
static int g_custom_clear_y1 = 0;
static uint16_t g_custom_digit_col = 0;

static void home_weather_start(void);

static void render_custom_clock(void)
{
    /* 自定义时钟需要天气数据：无论是否打开过自定义桌面，首次显示时启动天气线程 */
    home_weather_start();
    const clock_theme_t *th = &g_themes[STYLE_CUSTOM];
    time_t now = time(NULL);
    time_t local = (time_t)((long long)now + (long long)g_cfg.utc_offset * 3600);
    struct tm tmv;
    gmtime_r(&local, &tmv);
    int hour = tmv.tm_hour, minute = tmv.tm_min, second = tmv.tm_sec;
    int year = tmv.tm_year + 1900, month = tmv.tm_mon + 1, mday = tmv.tm_mday, wday = tmv.tm_wday;
    int charging = 0;
    int pct = read_battery_pct(&charging);
    int wifi = read_wifi_connected();

    /* 时间：与自定义桌面共用 gb2312.ttf UI 字体 */
    char hms[12];
    if (g_cfg.show_seconds)
        snprintf(hms, sizeof(hms), "%02d:%02d:%02d", hour, minute, second);
    else
        snprintf(hms, sizeof(hms), "%02d:%02d", hour, minute);
    int fsize;
    switch (g_cfg.time_size) {
    case 1: fsize = 120; break;
    case 2: fsize = 152; break;
    case 3: fsize = 194; break;
    case 4: fsize = 224; break;
    default: fsize = 170; break;
    }
    int totalW = ui_text_width_nocache(hms, fsize);
    if (totalW > 752 && totalW > 0) {
        fsize = fsize * 752 / totalW;
        if (fsize < 64) fsize = 64;
        totalW = ui_text_width_nocache(hms, fsize);
        while (totalW > 752 && fsize > 60) {
            fsize--;
            totalW = ui_text_width_nocache(hms, fsize);
        }
    }
    int time_cy = 226;
    int top_y = time_cy - (int)(fsize * 0.52f);
    int weight = g_cfg.time_font;
    if (weight < 0 || weight > 2) weight = 0;
    uint16_t custom_col = g_cfg.time_color ? (uint16_t)g_cfg.time_color : 0;
    uint16_t col_digit = custom_col ? custom_col : th->col_time;
    uint16_t col_colon = custom_col ? custom_col : th->col_accent;
    /* 冒号视觉中心对齐数字，并水平居中于其间隔 */
    int colon_dy = ui_glyph_vcenter_delta('0', ':', fsize);
    int colon_dx = ui_glyph_hcenter_delta(':', fsize);
    int dmax = 0;
    for (int c = '0'; c <= '9'; c++) {
        char one[2] = { (char)c, 0 };
        int dw = ui_text_width_nocache(one, fsize);
        if (dw > dmax) dmax = dw;
    }
    int group_idx = 0;
    int sec_x = 0;
    int penX = 400 - totalW / 2;
    const char *pp = hms;
    while (*pp) {
        if (*pp == ':') {
            ui_draw_text_weight(penX + colon_dx, top_y + colon_dy, ":", fsize, col_colon, weight);
            penX += ui_text_width_nocache(":", fsize);
            pp++;
        } else {
            char seg[4];
            int si = 0;
            while (*pp && *pp != ':' && si < 3) seg[si++] = *pp++;
            seg[si] = '\0';
            if (g_cfg.show_seconds && group_idx == 2) sec_x = penX;
            ui_draw_text_weight(penX, top_y, seg, fsize, col_digit, weight);
            penX += ui_text_width_nocache(seg, fsize);
            group_idx++;
        }
    }
    {
        int vy0 = top_y, vy1 = top_y + fsize;
        ui_glyph_vbounds('0', fsize, top_y, &vy0, &vy1);
        g_custom_time_top = top_y;
        g_custom_time_fsize = fsize;
        g_custom_time_weight = weight;
        g_custom_digit_col = col_digit;
        g_custom_sec_x = sec_x;
        g_custom_sec_w = dmax * 2;
        g_custom_clear_y0 = vy0 - 6;
        if (g_custom_clear_y0 < 0) g_custom_clear_y0 = 0;
        g_custom_clear_y1 = vy1 + 8;
        if (g_custom_clear_y1 > LS_H) g_custom_clear_y1 = LS_H;
        g_custom_time_ready = g_cfg.show_seconds ? 1 : 0;
    }

    if (g_cfg.top_bar)
        draw_custom_top_bar(th, year, month, mday, wday, pct, charging, wifi);
    if (g_cfg.bottom_bar)
        draw_custom_bottom_bar(th, year, month, mday, (long)now);

    g_render_minute = hour * 60 + minute;
    g_render_second = second;
    g_render_date = (month * 100 + mday) * 10 + wday;
    g_render_pct = pct;
    g_render_wifi = wifi;
    g_render_charging = charging;
    g_render_style = g_cfg.style;
}

static int custom_update_seconds(int second)
{
    if (!g_page || !g_custom_time_ready || !g_cfg.show_seconds || g_clock_front < 0) return 0;
    int x0 = g_custom_sec_x - 2;
    int x1 = g_custom_sec_x + g_custom_sec_w + 10;
    int y0 = g_custom_clear_y0;
    int y1 = g_custom_clear_y1;
    if (x0 < 0) x0 = 0;
    if (x1 > LS_W) x1 = LS_W;
    if (y0 < 0) y0 = 0;
    if (y1 > LS_H) y1 = LS_H;
    if (x0 >= x1 || y0 >= y1) return 0;
    draw_custom_bg_region(x0, y0, x1, y1);
    char ss[4];
    snprintf(ss, sizeof(ss), "%02d", second);
    ui_draw_text_weight(g_custom_sec_x, g_custom_time_top, ss, g_custom_time_fsize, g_custom_digit_col, g_custom_time_weight);
    g_render_second = second;
    return 1;
}

static void render_clock_page(void)
{
    if (!g_page) return;
    const clock_theme_t *th = &g_themes[g_cfg.style];
    int style = (int)g_cfg.style;
    draw_style_background(style);

    if (style == STYLE_CUSTOM) {
        /* 自定义时钟：独立渲染，其他风格保持原样 */
        render_custom_clock();
        return;
    }

    if (style == STYLE_AQUARIUM) {
        /* 纯观赏电子鱼缸：不绘制时间、日期、WiFi、电量等任何 HUD */
        time_t now = time(NULL);
        time_t local = (time_t)((long long)now + (long long)g_cfg.utc_offset * 3600);
        struct tm tmv;
        gmtime_r(&local, &tmv);
        int charging = 0;
        int pct = read_battery_pct(&charging);
        int wifi = read_wifi_connected();
        g_render_minute = tmv.tm_hour * 60 + tmv.tm_min;
        g_render_second = tmv.tm_sec;
        g_render_date = ((tmv.tm_mon + 1) * 100 + tmv.tm_mday) * 10 + tmv.tm_wday;
        g_render_pct = pct;
        g_render_wifi = wifi;
        g_render_charging = charging;
        g_render_style = g_cfg.style;
        return;
    }

    /* 每个风格独立的布局参数 */
    int time_align = 0, time_anchor = TIME_CX, time_cy = TIME_CENTER_Y; /* 0=center 1=left 2=right */
    int date_align = 0, date_anchor = TIME_CX, date_cy = DATE_CENTER_Y;
    int date_gap = DATE_GAP;
    switch (style) {
    case STYLE_AURORA:
        /* 居中宽阔布局：日期置于上方, 状态图标分居顶部两角 */
        time_align = 0; time_anchor = 400; time_cy = 282;
        date_align = 0; date_anchor = 400; date_cy = 152; date_gap = 2;
        break;
    case STYLE_GRADIENT:
        /* 居中渐变大字 + 顶部两角状态 */
        time_align = 0; time_anchor = 400; time_cy = 234;
        date_align = 0; date_anchor = 400; date_cy = 414; date_gap = 2;
        break;
    case STYLE_NEON:
        /* 霓虹渐变：日期行下移，避免屏幕下方过空 */
        time_align = 0; time_anchor = 400; time_cy = 234;
        date_align = 0; date_anchor = 400; date_cy = 414; date_gap = 2;
        break;
    case STYLE_PIXEL:
        /* 参考图：居中六位 6×10 方块点阵 HH:MM:SS，小号暗色点阵日期 */
        time_align = 0; time_anchor = 400; time_cy = 210;
        date_align = 0; date_anchor = 400; date_cy = 350; date_gap = 2;
        break;
    case STYLE_EINK:
        /* 墨水屏表盘：居中黑墨大字 + 下方带墨线日期 */
        time_align = 0; time_anchor = 400; time_cy = 224;
        date_align = 0; date_anchor = 400; date_cy = 414; date_gap = 2;
        break;
    case STYLE_FLIP:
        /* 翻页钟：上方状态 + 中部卡片 + 底部彩色胶囊 */
        time_align = 0; time_anchor = 400; time_cy = 208;
        date_align = 0; date_anchor = 400; date_cy = 412; date_gap = 2;
        break;
    case STYLE_SMART:
        /* 渐变手表：顶部胶囊状态栏 + 青蓝紫渐变大字 */
        time_align = 0; time_anchor = 400; time_cy = 262;
        date_align = 0; date_anchor = 400; date_cy = 54; date_gap = 2;
        break;
    case STYLE_LED:
        /* LED 表盘：双排 LED 大时间 + 底部彩色描边胶囊 */
        time_align = 0; time_anchor = 400; time_cy = 236;
        date_align = 0; date_anchor = 400; date_cy = 419; date_gap = 2;
        break;
    case STYLE_FOREST:
    default:
        time_align = 0; time_anchor = 400; time_cy = TIME_CENTER_Y;
        date_align = 0; date_anchor = 400; date_cy = 414; date_gap = DATE_GAP;
        break;
    }

    /* 当前时间 (按配置时区偏移换算) */
    time_t now = time(NULL);
    time_t local = (time_t)((long long)now + (long long)g_cfg.utc_offset * 3600);
    struct tm tmv;
    gmtime_r(&local, &tmv);
    int hour = tmv.tm_hour, minute = tmv.tm_min, second = tmv.tm_sec;
    int year = tmv.tm_year + 1900;
    int month = tmv.tm_mon + 1, mday = tmv.tm_mday, wday = tmv.tm_wday;
    static const char *wd_cn[] = { "日", "一", "二", "三", "四", "五", "六" };

    int charging = 0;
    int pct = read_battery_pct(&charging);
    int wifi = read_wifi_connected();

    /* --- 时间 HH:MM --- */
    char hm[8];
    snprintf(hm, sizeof(hm), "%02d:%02d", hour, minute);

    if (style == STYLE_LED) {
        draw_led_seg7_clock(hour, minute, second, th);
    } else if (style == STYLE_PIXEL) {
        char hms[12];
        snprintf(hms, sizeof(hms), "%02d:%02d:%02d", hour, minute, second);
        const int pcell = 16;
        const int pdot = 12;
        int top = time_cy - (10 * pcell) / 2;
        draw_pixel_hms_square(hms, time_anchor, top, pcell, pdot, th->col_time);
    } else if (style == STYLE_FLIP) {
        draw_flip_clock(hour, minute, second, th);
    } else {
        int tfont = th->time_font;
        int digitW = 0;
        for (int c = '0'; c <= '9'; c++) {
            const glyph_t *g = find_glyph(tfont, c);
            if (g && g->w > digitW) digitW = g->w;
        }
        const glyph_t *colon = find_glyph(tfont, ':');
        int colonW = colon ? colon->w : 41;
        int cell = digitW + TIME_DIGIT_GAP;
        int colonCell = colonW + TIME_COLON_GAP * 2;
        int totalW = 4 * cell + colonCell - TIME_DIGIT_GAP;
        int xStart;
        if (time_align == 1) xStart = time_anchor;
        else if (time_align == 2) xStart = time_anchor - totalW;
        else xStart = time_anchor - totalW / 2;

        int tyMin = 9999, tyMax = -9999;
        for (int c = '0'; c <= '9'; c++) {
            const glyph_t *g = find_glyph(tfont, c);
            if (g && g->h > 0) {
                if (g->yoff < tyMin) tyMin = g->yoff;
                if (g->yoff + g->h > tyMax) tyMax = g->yoff + g->h;
            }
        }
        int lineTop = time_cy - (tyMin + tyMax) / 2;

        /* 先画两层辉光, 再画文字本体; gradient 风格用垂直渐变填充 */
        for (int pass = 0; pass < 3; pass++) {
            int penX = xStart;
            for (int i = 0; hm[i]; i++) {
                const glyph_t *g = find_glyph(tfont, (unsigned char)hm[i]);
                if (!g) continue;
                int gx = (hm[i] == ':') ? penX + (colonCell - g->w) / 2 : penX + (cell - g->w) / 2;
                int gy = lineTop + g->yoff;
                if (pass == 0) {
                    if (th->glow1_col && th->glow1_scale > 0)
                        draw_glow_ring(g, gx, gy, th->glow1_col, th->glow1_scale, th->glow1_r);
                } else if (pass == 1) {
                    if (th->glow2_col && th->glow2_scale > 0)
                        draw_glow_ring(g, gx, gy, th->glow2_col, th->glow2_scale, th->glow2_r);
                } else {
                    if (style == STYLE_GRADIENT) {
                        draw_glyph_gradient_char(g, gx, gy,
                            RGB565(140, 255, 125), RGB565(55, 222, 255),
                            lineTop + tyMin, lineTop + tyMax, 255);
                    } else if (style == STYLE_NEON) {
                        draw_glyph_gradient_tri_char(g, gx, gy,
                            RGB565(255, 214, 246), RGB565(238, 232, 255), RGB565(196, 248, 255),
                            lineTop + tyMin, lineTop + tyMax, 255);
                    } else if (style == STYLE_SMART) {
                        draw_glyph_gradient_h_char(g, gx, gy,
                            RGB565(0, 228, 255), RGB565(48, 120, 255), RGB565(192, 78, 255),
                            xStart, xStart + totalW, 255);
                    } else {
                        uint16_t c = (hm[i] == ':') ? th->col_accent : th->col_time;
                        draw_glyph_char(g, gx, gy, c, 255);
                    }
                }
                if (hm[i] == ':') penX += colonCell;
                else penX += cell;
            }
        }
        if (style == STYLE_NEON) {
            /* 小号秒：放在主时间右下角空白处, 不改变主时间位置 */
            char secStr[4];
            snprintf(secStr, sizeof(secStr), "%02d", second);
            int sf = th->date_font, sgap = 1;
            int sw = measure_text_utf8(sf, secStr, sgap, NULL, NULL);
            int sx = xStart + totalW + 14;
            if (sx + sw > 792) sx = 792 - sw;
            draw_text_utf8_centered(sf, secStr, sx, time_cy + 48, sgap,
                                    RGB565(220, 248, 255), 245);
        }
    }

    /* --- 日期/星期 --- */
    if (style == STYLE_PIXEL) {
        /* 底部小号暗色点阵日期 + 英文星期，白色大号时间占主导 */
        static const char *wd_en[] = { "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT" };
        char ds[16];
        snprintf(ds, sizeof(ds), "%04d-%02d-%02d", year, month, mday);
        const int dcell = 5, ddot = 4, dgap = 24;
        const char *we = wd_en[wday % 7];
        int dw = pixel_string_width(ds, dcell);
        int ww = pixel_string_width(we, dcell);
        int left = date_anchor - (dw + dgap + ww) / 2;
        int top = date_cy - (7 * dcell) / 2;
        draw_pixel_square_string(ds, left, top, dcell, ddot, th->col_date);
        draw_pixel_square_string(we, left + dw + dgap, top, dcell, ddot, th->col_accent);
    } else if (style == STYLE_SMART) {
        draw_smart_pills(th, year, month, mday, wd_cn[wday % 7], pct);
    } else if (style == STYLE_LED) {
        draw_led_pills(th, year, month, mday, wd_cn[wday % 7], pct);
    } else if (style == STYLE_EINK) {
        draw_eink_date(th, year, month, mday, wd_cn[wday % 7]);
    } else if (style == STYLE_FLIP) {
        draw_flip_pills(th, year, month, mday, wd_cn[wday % 7]);
    } else {
    char dateStr[64];
    if (style == STYLE_GRADIENT || style == STYLE_NEON)
        snprintf(dateStr, sizeof(dateStr), "%04d-%02d-%02d 星期%s", year, month, mday, wd_cn[wday % 7]);
    else
        snprintf(dateStr, sizeof(dateStr), "%d月%d日 星期%s", month, mday, wd_cn[wday % 7]);
    int dfont = th->date_font;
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
        const glyph_t *g = find_glyph(dfont, cp);
        if (g) { dateW += g->adv + date_gap; count++; }
        i += step;
    }
    if (count > 0) dateW -= date_gap;
    int dx;
    if (date_align == 1) dx = date_anchor;
    else if (date_align == 2) dx = date_anchor - dateW;
    else dx = date_anchor - dateW / 2;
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
        const glyph_t *g = find_glyph(dfont, cp);
        if (g && g->h > 0) {
            if (g->yoff < dyMin) dyMin = g->yoff;
            if (g->yoff + g->h > dyMax) dyMax = g->yoff + g->h;
        }
        i += step;
    }
    int dateTop = date_cy - (dyMin + dyMax) / 2;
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
        const glyph_t *g = find_glyph(dfont, cp);
        if (g) {
            draw_glyph_char(g, dx + g->xoff, dateTop + g->yoff, th->col_date, 242);
            dx += g->adv + date_gap;
        }
        i += step;
    }

    }

    if (style == STYLE_PIXEL) {
        draw_pixel_cat_scene(th, g_cat_phase_ms);
        draw_pixel_cat_face(th, g_cat_phase_ms);
    }

    /* --- 状态图标：按风格独立排版 --- */
    switch (style) {
    case STYLE_GRADIENT: /* 参考图1：WiFi 左上, 电量+电池右上 */
    case STYLE_NEON:     /* 同渐变圆体布局，霓虹配色 */
        draw_status_wifi(th, 68, 38, wifi);
        draw_status_pct_right(th, 666, 64, pct);
        draw_status_battery(th, 733, 42, pct, charging);
        break;
    case STYLE_PIXEL:    /* 小号像素图标：WiFi 左上，百分比 + 电池右上 */
        draw_status_wifi_pixel(th, 52, 38, wifi);
        draw_pct_pixel_right(732, 57, pct, th->col_pct);
        draw_status_battery_pixel(th, 752, 47, pct, charging);
        break;
    case STYLE_EINK:     /* 墨黑图标：WiFi 左上, 百分比+电池右上 */
        draw_status_wifi(th, 68, 38, wifi);
        draw_status_pct_right(th, 666, 64, pct);
        draw_status_battery(th, 733, 42, pct, charging);
        break;
    case STYLE_FLIP:     /* 深色底板：白色图标分居上方两角 */
        draw_status_wifi(th, 68, 38, wifi);
        draw_status_pct_right(th, 666, 64, pct);
        draw_status_battery(th, 733, 42, pct, charging);
        break;
    case STYLE_SMART:    /* 顶部胶囊栏两侧：WiFi 图标 + 电池图标与胶囊同一水平线 */
        draw_status_wifi(th, 54, 53 - (wifi ? WIFI_ON_H : WIFI_OFF_H) / 2, wifi);
        draw_status_battery(th, 728, 53 - BATT_H / 2, pct, charging);
        break;
    case STYLE_LED:      /* 电子表风格状态栏：圆润 LED WiFi + 七段百分比 + 分段电池 */
        draw_status_wifi_led(th, 64, 58, wifi);
        draw_seg7_pct_led(696, 58, pct, th->col_pct, RGB565(8, 20, 26));
        draw_status_battery_led(th, 712, 42, pct, charging);
        break;
    case STYLE_AURORA: /* 顶部两角分置 */
        draw_status_wifi(th, 66, 40, wifi);
        draw_status_battery(th, 724, 46, pct, charging);
        draw_status_pct(th, 724, 108, pct);
        break;
    case STYLE_FOREST:
    default:           /* 顶部两角小号状态：WiFi 左上，电量+百分比右上 */
        draw_status_wifi_scaled(th, 54, 17, wifi, 62);
        draw_status_battery_scaled(th, 742, 19, pct, charging, 62);
        draw_status_pct_right(th, 700, 33, pct);
        break;
    }

    g_render_minute = hour * 60 + minute;
    g_render_second = second;
    g_render_date = (month * 100 + mday) * 10 + wday;
    g_render_pct = pct;
    g_render_wifi = wifi;
    g_render_charging = charging;
    g_render_style = g_cfg.style;
}

/* 时钟双缓冲: 渲染到隐藏页后原子切换 fb pan 显示，避免(尤其 neon/flip 带秒时)
 * 每秒整屏重绘直接写入可见页造成闪烁/撕裂。未初始化时回退为两页同写。 */
static void render_clock_into_fb(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) {
        int back = g_clock_front ^ 1;
        fb_select_page(back);
        render_clock_page();
        fb_write_pan_page(back);
        g_clock_front = back;
        return;
    }
    fb_select_page(0);
    render_clock_page();
    memcpy((uint8_t *)g_fb + PAGE_BYTES, g_fb, PAGE_BYTES);
}

/* 翻页动画专用局部刷新：复制当前页到后台页，只重画卡片/冒号/秒卡，速度更快更顺滑 */
static void render_flip_anim_frame(void)
{
    if (!g_fb || g_clock_front < 0) {
        render_clock_into_fb();
        return;
    }
    int front = g_clock_front;
    int back = front ^ 1;
    uint8_t *base = (uint8_t *)g_fb;
    memcpy(base + (size_t)back * PAGE_BYTES, base + (size_t)front * PAGE_BYTES, PAGE_BYTES);
    fb_select_page(back);
    time_t t = time(NULL);
    time_t local = (time_t)((long long)t + (long long)g_cfg.utc_offset * 3600);
    struct tm tmv;
    gmtime_r(&local, &tmv);
    double mp, sp;
    flip_get_progress(mono_ms(), &mp, &sp);
    draw_flip_clock_cards(tmv.tm_hour, tmv.tm_min, tmv.tm_sec, &g_themes[STYLE_FLIP], mp, sp);
    fb_write_pan_page(back);
    g_clock_front = back;
}

/* ---------------- 状态切换 ---------------- */
static int key_backlight_master_enabled(void)
{
    /* 灯控插件 key_enable=0 表示按键背灯总开关关闭，任何场景不得点亮 */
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

static void set_key_backlight(int on)
{
    /* bl_onoff 实际极性: 1=亮, 0=灭; 总开关关闭时禁止点亮 */
    if (on && !key_backlight_master_enabled()) on = 0;
    write_sysfs_int(KEY_BL_PATH, on ? 1 : 0);
}

static void set_backlight_on(void)
{
    write_sysfs_int(BL_POWER, 0);
    if (g_saved_brightness > 0)
        write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
    set_key_backlight(1);
}

static void set_backlight_off(void)
{
    write_sysfs_int(BL_POWER, 1);
    set_key_backlight(0);
}

/* ---- 永久时钟: 按键背灯/顶部呼吸灯自动熄灭 ---- */
#define LED_SOCK_PATH       "/tmp/service/mqtt_custom_server"
#define CLOCK_LIGHTS_OFF_MS 15000ull
static int g_clock_lights_dimmed = 0;
static uint64_t g_clock_lights_dim_at_ms = 0;

static int lights_led_master_enabled(void)
{
    FILE *f = fopen(LIGHTS_CONF_PATH, "r");
    if (!f) return 1;
    char line[128];
    int val = 1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "led_enable=", 11) == 0) {
            val = atoi(line + 11) ? 1 : 0;
            break;
        }
    }
    fclose(f);
    return val;
}

static int top_led_send(int enable)
{
    if (access(LED_SOCK_PATH, F_OK) != 0) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = {1, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_un me;
    memset(&me, 0, sizeof(me));
    me.sun_family = AF_UNIX;
    snprintf(me.sun_path, sizeof(me.sun_path), "/tmp/xclock_led_%d", (int)getpid());
    unlink(me.sun_path);
    if (bind(fd, (struct sockaddr *)&me, sizeof(me)) < 0) { close(fd); return -1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, LED_SOCK_PATH, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd); unlink(me.sun_path); return -1;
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
    msg.data_size = 4;
    msg.data = enable ? 1 : 0;
    int ret = send(fd, &msg, sizeof(msg), 0);
    if (ret == (int)sizeof(msg) && msg.need_resp) {
        char resp[64];
        recv(fd, resp, sizeof(resp), 0);
    }
    close(fd);
    unlink(me.sun_path);
    return ret == (int)sizeof(msg) ? 0 : -1;
}

static void set_top_led(int on)
{
    if (on && !lights_led_master_enabled()) on = 0;
    top_led_send(on);
}

static void clock_restore_lights(void)
{
    set_key_backlight(1);
    if (lights_led_master_enabled()) set_top_led(1);
    g_clock_lights_dimmed = 0;
}

static void clock_schedule_lights(void)
{
    g_clock_lights_dimmed = 0;
    g_clock_lights_dim_at_ms = g_cfg.clock_always ? (mono_ms() + CLOCK_LIGHTS_OFF_MS) : 0;
}

static void clock_maybe_dim_lights(uint64_t now)
{
    if (!g_cfg.clock_always || g_state != ST_CLOCK || g_clock_lights_dimmed) return;
    if (g_clock_lights_dim_at_ms && now >= g_clock_lights_dim_at_ms) {
        set_key_backlight(0);
        if (lights_led_master_enabled()) set_top_led(0);
        g_clock_lights_dimmed = 1;
        log_msg("clock permanent: bottom keys/top led off after idle");
    }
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

static int fb_backup_save(void)
{
    if (!g_fb) return -1;
    if (!g_fb_backup) {
        void *m = mmap(NULL, FB_MAP_BYTES, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {
            g_fb_backup = NULL;
            log_msg("fb backup mmap failed: %s", strerror(errno));
            return -1;
        }
        g_fb_backup = (uint8_t *)m;
    }
    memcpy(g_fb_backup, g_fb, FB_MAP_BYTES);
    return 0;
}

static void fb_backup_free(void)
{
    if (g_fb_backup) {
        munmap(g_fb_backup, FB_MAP_BYTES);
        g_fb_backup = NULL;
    }
}

/* 恢复原始帧缓冲并立即释放备份（所有恢复点之后都直接返回桌面/息屏/退出） */
static void fb_backup_restore_free(void)
{
    if (g_fb && g_fb_backup) memcpy(g_fb, g_fb_backup, FB_MAP_BYTES);
    fb_backup_free();
}

static int enter_clock(const char *reason)
{
    g_clock_swipe_dir = 0;
    int from_screen_off = (g_state == ST_SCREEN_OFF);
    int from_home = (g_state == ST_HOME);
    if (from_home) {
        power_state_update();
        int low_power = g_pwr_low;
        int critical = g_pwr_critical;
        int eff_sec = power_effective_clock_sec(g_cfg.clock_sec);
        int eff_always = g_cfg.clock_always && !critical;
        g_clock_effective_sec = eff_sec;
        g_clock_start_ms = mono_ms();
        g_cat_phase_ms = 0;
        g_cat_last_ms = g_clock_start_ms;
        g_last_render_check_ms = g_clock_start_ms;
        render_clock_into_fb();
        int eff_bright = power_effective_bright(g_saved_brightness > 0 ? g_saved_brightness : read_file_int(BL_BRIGHTNESS, 400));
        write_sysfs_int(BL_BRIGHTNESS, eff_bright);
        write_sysfs_int(BL_POWER, 0);
        set_key_backlight(1);
        clock_schedule_lights();
        if (eff_always && lights_led_master_enabled()) set_top_led(1);
        g_clock_input_guard_ms = mono_ms() + 250;
        g_state = ST_CLOCK;
        log_msg("enter CLOCK (%s) from HOME: clock_sec=%d low_power=%d critical=%d always=%d bright=%d",
                reason ? reason : "?", eff_sec, low_power, critical, eff_always, eff_bright);
        return 0;
    }
    if (fb_open() != 0) return -1;

    /* 保存两页帧缓冲, 退出/息屏时整体恢复 */
    if (fb_backup_save() != 0) {
        log_msg("clock: backup framebuffer failed, cancel clock");
        return -1;
    }

    int pid = find_pid_by_comm("launcher");
    if (pid <= 0) {
        log_msg("launcher process not found, cancel clock");
        fb_backup_free();
        return -1;
    }

    /* 低电量省电策略：未充电且电量 <= 阈值时降低背光并缩短时钟显示时长 */
    power_state_update();
    int charging_now = g_pwr_charging;
    int pct_now = g_pwr_pct;
    int low_power = g_pwr_low;
    int critical = g_pwr_critical;
    int eff_sec = power_effective_clock_sec(g_cfg.clock_sec);

    /* 暂停 launcher 前确认看门狗余量充足 */
    int64_t wd = launcher_watchdog_remaining_ms(pid, "launcher");
    int64_t need = (int64_t)(eff_sec + WD_RESERVE_MS / 1000) * 1000;
    if (wd >= 0 && wd < need) {
        fb_backup_free();
        return -2; /* 看门狗余量不足, 由调用方稍后重试 */
    }

    /* 独占输入, 防止唤醒触摸传到 launcher/sair */
    grab_inputs(1);
    int dummy = 0;
    drain_inputs(&dummy);
    if (dummy && !from_screen_off) {
        drain_inputs(&dummy);
        grab_inputs(0);
        fb_backup_free();
        return -1;
    }
    if (from_screen_off) {
        drain_inputs(&dummy);
        g_tap_pending = 0;
        g_key_input = 0;
        g_last_key_code = 0;
        g_abs_tap_armed = 0;
        g_abs_tap_ready = 0;
        g_abs_active = 0;
        g_abs_fired = 0;
        g_abs_have_xy = 0;
        g_abs_have_x = 0;
        g_abs_have_y = 0;
        g_touch_down = 0;
    }

    if (kill(pid, SIGSTOP) != 0) {
        log_msg("SIGSTOP launcher(%d) failed: %s", pid, strerror(errno));
        grab_inputs(0);
        fb_backup_free();
        return -1;
    }
    if (wait_launcher_stopped(pid, 200) != 0) {
        log_msg("warning: launcher(%d) stop wait timeout", pid);
    }

    g_launcher_pid = pid;
/* Extend launcher/sair watchdog deadline */
    launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
    applist_watchdog_extend_all(60000);
    g_all_wd_refresh_ms = mono_ms();
    g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
    if (g_saved_brightness <= 0) g_saved_brightness = 400;
    int eff_bright = power_effective_bright(g_saved_brightness);
    g_clock_effective_sec = eff_sec;

    /* 确保背光亮起（即使之前被其它进程关闭也接管点亮） */
    g_clock_front = fb_read_pan_page();
    if (g_clock_front < 0) g_clock_front = 0;
    g_launcher_fb_page = g_clock_front;
    g_clock_start_ms = mono_ms();
    g_cat_phase_ms = 0;
    g_cat_last_ms = g_clock_start_ms;
    g_last_render_check_ms = g_clock_start_ms;
    render_clock_into_fb();
    write_sysfs_int(BL_BRIGHTNESS, eff_bright);
    write_sysfs_int(BL_POWER, 0);
    set_key_backlight(1);
    clock_schedule_lights();
    if (g_cfg.clock_always && !critical && lights_led_master_enabled()) set_top_led(1);
    g_clock_input_guard_ms = mono_ms() + (from_screen_off ? 500 : 250);
    g_state = ST_CLOCK;
    log_msg("enter CLOCK (%s): launcher pid=%d wd_remain=%lldms bright=%d low_power=%d critical=%d pct=%d clock_sec=%d always=%d",
            reason ? reason : "?", pid, (long long)wd, eff_bright, low_power, critical, pct_now, eff_sec, g_cfg.clock_always && !critical);
    return 0;
}

/* 恢复帧缓冲并恢复 launcher; keep_backlight_off=1 用于进入息屏 */
static void leave_clock(int keep_grabbed, int keep_backlight_off, const char *reason)
{
    if (g_clock_lights_dimmed && lights_led_master_enabled()) set_top_led(1);
    g_clock_lights_dimmed = 0;
    g_clock_lights_dim_at_ms = 0;
    fb_backup_restore_free();
    fb_write_pan_page(g_launcher_fb_page);
    g_clock_front = -1;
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

/* 关闭/隐藏闹钟界面：若闹钟是息屏状态下弹出来的，需按息屏唤醒流程通知 launcher 退出黑屏，
 * 否则只恢复旧帧并亮背光会停留在黑屏。 */
static void leave_alarm_screen(const char *reason)
{
    int from_off = g_alarm_from_screen_off;
    int from_home = g_alarm_from_home;
    int from_clock = g_alarm_from_clock;
    g_alarm_from_screen_off = 0;
    g_alarm_from_home = 0;
    g_alarm_from_clock = 0;
    if (from_clock && g_state == ST_ALARM) {
        g_state = ST_CLOCK;
        uint64_t t = mono_ms();
        g_clock_start_ms = t;
        g_last_render_check_ms = t;
        g_cat_phase_ms = 0;
        g_cat_last_ms = t;
        clock_schedule_lights();
        if (g_cfg.clock_always && lights_led_master_enabled()) set_top_led(1);
        render_clock_into_fb();
        log_msg("leave ALARM (%s) -> CLOCK", reason ? reason : "?");
        return;
    }
    if (from_home && g_state == ST_ALARM) {
        g_state = ST_HOME;
        grab_inputs(1);
        g_home_guard_ms = mono_ms() + 250;
        g_home_last_activity_ms = mono_ms();
        render_home_ui();
        log_msg("leave ALARM (%s) -> HOME", reason ? reason : "?");
        return;
    }
    if (!from_off) {
        leave_clock(0, 0, reason);
        return;
    }
    fb_backup_restore_free();
    fb_write_pan_page(g_launcher_fb_page);
    g_clock_front = -1;
    if (g_launcher_pid > 0) {
        kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
    }
    if (msg_server_send_cmd(0x2c30) == 0) {
        msleep(100);
        msg_server_send_cmd(0x2c2e);
        msleep(20);
    }
    set_backlight_on();
    grab_inputs(0);
    int dummy = 0;
    drain_inputs(&dummy);
    g_screen_off_since_ms = 0;
    g_voice_end_ms = 0;
    g_state = ST_NORMAL;
    g_last_activity_ms = mono_ms();
    log_msg("leave ALARM (%s) -> WAKE (was SCREEN_OFF)", reason);
}

static uint32_t fb_pair_sig(void)
{
    if (!g_fb) return 0;
    const uint8_t *b = (const uint8_t *)g_fb;
    uint32_t h = 2166136261u;
    for (int p = 0; p < 2; p++) {
        const uint8_t *pg = b + (size_t)p * PAGE_BYTES;
        for (int i = 0; i < (int)PAGE_BYTES; i += 997) {
            h ^= pg[i];
            h *= 16777619u;
        }
    }
    return h;
}

/* Fast exit from clock to launcher desktop menu without rendering the launcher idle eyes:
 * exit screensaver via msg_server first, then inject a single HOME while launcher is still
 * SIGSTOPped, keep clock frame visible until launcher redraws menu, then restore old frame
 * only if launcher did not redraw. No double-HOME injection. */
static void leave_clock_to_menu(const char *reason, int send_home)
{
    if (g_clock_lights_dimmed && lights_led_master_enabled()) set_top_led(1);
    g_clock_lights_dimmed = 0;
    g_clock_lights_dim_at_ms = 0;
    grab_inputs(0);
    int dummy = 0;
    drain_inputs(&dummy);
    g_tap_pending = 0;
    g_abs_tap_ready = 0;
    g_abs_tap_armed = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    g_abs_have_xy = 0;
        g_abs_have_x = 0;
        g_abs_have_y = 0;
    g_key_input = 0;
    g_last_key_code = 0;

    if (!send_home) {
        /* ???????????????/??????? launcher ???????? */
        msg_server_send_cmd(0x2c30);
        msg_server_send_cmd(0x2c2e);
        fb_backup_restore_free();
        fb_write_pan_page(g_launcher_fb_page);
        g_clock_front = -1;
        if (g_launcher_pid > 0) { kill(g_launcher_pid, SIGCONT); g_launcher_pid = 0; }
        set_backlight_on();
        g_state = ST_NORMAL;
        g_last_activity_ms = mono_ms();
        log_msg("leave CLOCK (%s) -> WAKE (fast)", reason);
        return;
    }

    if (msg_server_send_cmd(0x2c30) == 0) {
        msleep(100);
        msg_server_send_cmd(0x2c2e);
        msleep(20);
        if (send_home) inject_home_key(10);
    } else if (send_home) {
        inject_home_key(10);
    }
    msleep(20);
    uint32_t sig = fb_pair_sig();
    if (g_launcher_pid > 0) {
        kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
    }
    set_backlight_on();
    g_state = ST_NORMAL;
    g_last_activity_ms = mono_ms();
    int changed = 0;
    uint64_t t0 = mono_ms();
    while (mono_ms() - t0 < 250) {
        msleep(10);
        drain_inputs(&dummy);
        g_tap_pending = 0;
        g_abs_tap_ready = 0;
        g_abs_tap_armed = 0;
        g_key_input = 0;
        g_last_key_code = 0;
        if (fb_pair_sig() != sig) {
            changed = 1;
            msleep(20);
            break;
        }
    }
    if (!changed) {
        fb_backup_restore_free();
        fb_write_pan_page(g_launcher_fb_page);
    } else {
        fb_backup_free();
    }
    g_clock_front = -1;
    g_last_activity_ms = mono_ms();
    log_msg("leave CLOCK (%s) -> MENU (redraw=%d)", reason, changed);
}

/* ---------- 时钟/设置/消息/聊天状态下语音唤醒：等 launcher 画出对话眼睛再亮屏 ---------- */
/* 512 ??????????? Cortex-A5 CPU??????????? launcher ???? */
#define XWAKE_SAMPLE_N 512
#define XWAKE_SAMPLE_STEP ((FB_W * FB_H) / XWAKE_SAMPLE_N)
#define XWAKE_SIG_N XWAKE_SAMPLE_N

static int xwake_sample_page_full(int page, uint16_t *sig, int *nb_out, int *lum_out, int *cyan_out)
{
    if (!g_fb || page < 0 || page > 1) return -1;
    const uint16_t *pg = (const uint16_t *)((const uint8_t *)g_fb + (size_t)page * PAGE_BYTES);
    long lum = 0;
    int nb = 0, cyan = 0;
    for (int i = 0; i < XWAKE_SIG_N; i++) {
        uint16_t v = pg[i * XWAKE_SAMPLE_STEP];
        if (sig) sig[i] = v;
        int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
        int l = ((r * 8 + g * 4 + b * 8) * 86) >> 8;
        lum += l;
        if (l > 6) nb++;
        /* 纯黑底 OLED 眼睛：只统计高亮青色眼像素（约 15%），与白色像素时钟区分 */
        if (l > 10 && g >= 32 && b >= 16 && r <= 18) cyan++;
    }
    if (nb_out) *nb_out = nb;
    if (lum_out) *lum_out = (int)(lum / XWAKE_SIG_N);
    if (cyan_out) *cyan_out = cyan;
    return 0;
}

static int xwake_sample_page(int page, uint16_t *sig, int *nb_out, int *lum_out)
{
    return xwake_sample_page_full(page, sig, nb_out, lum_out, NULL);
}

static int xwake_diff(const uint16_t *a, const uint16_t *b, int tol)
{
    int n = 0;
    for (int i = 0; i < XWAKE_SIG_N; i++) {
        int ar = (a[i] >> 11) & 31, ag = (a[i] >> 5) & 63, ab = a[i] & 31;
        int br = (b[i] >> 11) & 31, bg = (b[i] >> 5) & 63, bb = b[i] & 31;
        if (abs(ar - br) + abs(ag - bg) + abs(ab - bb) > tol) n++;
    }
    return n;
}

/* ??????????????HOME/???????? sair ??????????
 * ???? launcher ?????????????????????????????
 * ????????????? */
/* ???? sair ??????????????/tmp/sair_voice_ui_ready??
 * ?? pan ???????????/??? HOME???????????????
 * ???????????????????????????? launcher ??? */
#define VOICE_UI_READY_MARKER "/tmp/sair_voice_ui_ready"
/* 语音唤醒过渡保护：launcher 恢复后会先用原版桌面/过渡帧频繁翻页，
 * 此时由 xclock 保持黑屏直到实时眼睛出现，并通知 sair display_ctrl 不要提前亮屏。 */
#define XWAKE_VOICE_HOLD "/tmp/xclock_voice_eye_hold"

static void xwake_voice_hold(int on)
{
    if (on) {
        int fd = open(XWAKE_VOICE_HOLD, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) close(fd);
    } else {
        unlink(XWAKE_VOICE_HOLD);
    }
}

#define XWAKE_TARGET_MARKER VOICE_UI_READY_MARKER
typedef struct {
    int have;
    uint16_t ref[XWAKE_SIG_N];
} xwake_refs_t;

static void xwake_capture_refs(xwake_refs_t *refs)
{
    if (!refs) return;
    int page = fb_read_pan_page();
    if (page < 0) page = 0;
    int nb = 0, lum = 0;
    refs->have = (g_fb && xwake_sample_page(page, refs->ref, &nb, &lum) == 0);
}

static int xwake_eye_like(int lum, int nb, int cyan)
{
    /* 兼容三类对话眼睛：
     * - 原厂/凯伦：深色背景亮度>6 的采样点占比 >=60%（实测 ~98%）；
     * - OLED：纯黑背景只有青色大眼睛，高亮青色像素约 15%（像素时钟青像素 <1%）；
     * 原版桌面亮度约 126 仍被排除。 */
    return (lum >= 6 && lum <= 90 &&
            (nb >= (XWAKE_SIG_N * 60) / 100 || cyan >= (XWAKE_SIG_N * 4) / 100));
}

static void xwake_write_marker(int page)
{
    char body[24];
    int n = snprintf(body, sizeof(body), "%d\n", page);
    int fd = open(XWAKE_TARGET_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        if (n > 0) {
            ssize_t wr = write(fd, body, (size_t)n);
            (void)wr;
        }
        close(fd);
    }
}

static int xwake_read_marker(void)
{
    int fd = open(XWAKE_TARGET_MARKER, O_RDONLY);
    if (fd < 0) return -1;
    char b[32] = {0};
    int n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    int p = -1;
    if (sscanf(b, "%d", &p) == 1 && (p == 0 || p == 1)) return p;
    return -1;
}

/* ---- 对话眼睛首帧缓存：上次唤醒成功显示过的眼睛画面存到 flash，
 * 下次从 HOME/CLOCK 唤醒时先贴出这张静态眼睛帧（立即有画面、不黑屏、不闪桌面），
 * launcher 在后台同步画出实时眼睛后无缝接替。缓存只在缺失时写一次。 ---- */
#define EYE_CACHE_PATH "/var/upgrade/clock/eyes_cache.raw"

typedef struct {
    const uint8_t *map;
    size_t len;
    int page;
    uint16_t sig[XWAKE_SIG_N];
} eye_cache_t;

static void eye_cache_close(eye_cache_t *c)
{
    if (!c) return;
    if (c->map) {
        munmap((void *)c->map, c->len);
        c->map = NULL;
    }
    c->len = 0;
    c->page = -1;
}

static int eye_cache_open(eye_cache_t *c)
{
    if (!c) return -1;
    memset(c, 0, sizeof(*c));
    c->page = -1;
    struct stat st;
    if (stat(EYE_CACHE_PATH, &st) != 0 || st.st_size != (off_t)PAGE_BYTES)
        return -1;
    int fd = open(EYE_CACHE_PATH, O_RDONLY);
    if (fd < 0) return -1;
    void *m = mmap(NULL, PAGE_BYTES, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;
    c->map = (const uint8_t *)m;
    c->len = PAGE_BYTES;
    const uint16_t *pg = (const uint16_t *)c->map;
    for (int i = 0; i < XWAKE_SIG_N; i++)
        c->sig[i] = pg[i * XWAKE_SAMPLE_STEP];
    return 0;
}

static int eye_cache_show(eye_cache_t *c)
{
    if (!g_fb || !c || !c->map) return -1;
    int page = fb_read_pan_page();
    if (page < 0) page = 0;
    /* 两页都铺上缓存眼睛：launcher 恢复/翻页时隐藏页不再残留旧原厂桌面帧，
     * 避免切页瞬间闪一下原版桌面。 */
    memcpy((uint8_t *)g_fb + (size_t)page * PAGE_BYTES, c->map, PAGE_BYTES);
    memcpy((uint8_t *)g_fb + (size_t)(page ^ 1) * PAGE_BYTES, c->map, PAGE_BYTES);
    fb_write_pan_page(page);
    c->page = page;
    return 0;
}

static void eye_cache_save_page(int page)
{
    if (!g_fb || page < 0 || page > 1) return;
    struct stat st;
    if (stat(EYE_CACHE_PATH, &st) == 0 && st.st_size == (off_t)PAGE_BYTES)
        return;
    char tmp[96];
    snprintf(tmp, sizeof(tmp), "%s.tmp", EYE_CACHE_PATH);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    const uint8_t *src = (const uint8_t *)g_fb + (size_t)page * PAGE_BYTES;
    size_t off = 0;
    int ok = 1;
    while (off < PAGE_BYTES) {
        size_t chunk = PAGE_BYTES - off;
        if (chunk > 32768) chunk = 32768;
        ssize_t w = write(fd, src + off, chunk);
        if (w != (ssize_t)chunk) { ok = 0; break; }
        off += chunk;
    }
    close(fd);
    if (ok && rename(tmp, EYE_CACHE_PATH) == 0)
        log_msg("eye cache saved (%d bytes, page=%d)", (int)PAGE_BYTES, page);
    else {
        unlink(tmp);
        log_msg("eye cache save failed");
    }
}

/* 有缓存时的唤醒过渡：缓存眼睛页保持可见并防止 launcher 过渡帧覆盖/翻走；
 * launcher 实时眼睛画到任一页后立刻切换过去。 */
static uint64_t voice_wait_eyes_cached(const xwake_refs_t *refs, eye_cache_t *cache,
                                       int *target_out, int *forced_out)
{
    uint64_t t0 = mono_ms();
    static uint16_t cur[XWAKE_SIG_N];
    int cache_page = cache->page;
    if (cache_page < 0) cache_page = 0;
    int other = cache_page ^ 1;
    int target = -1;
    int streak[2] = { 0, 0 };
    int cache_streak[2] = { 0, 0 };
    int last_eye[2] = { 0, 0 };
    int saw_good[2] = { 0, 0 };
    int restores = 0, pan_changes = 0;
    int bad_frames = 0, max_bad_lum = 0;
    int last_diff = 0, last_lum = 0, last_nb = 0, last_cyan = 0, last_dc = 0;
    int last_pan = fb_read_pan_page();
    const char *ready_why = "timeout";
    /* 用 12ms 周期替代 1ms 忙轮询：降低 A5 采样占用，让 launcher/wiki 尽快画出眼睛和字幕。
     * 不覆盖隐藏页（launcher 正在绘制的缓冲），只有可见页是坏帧时才回退缓存眼睛。
     * 关键：聆听态实时帧常与缓存帧完全相同，不能只靠“与缓存不同”判定实时就绪；
     * 同时也不能把被还原的坏帧当成实时就绪（否则过早退出导致字幕不刷新/闪过渡帧）。 */
    while (mono_ms() - t0 < 1500) {
        if (!g_fb) break;
        int pan = fb_read_pan_page();
        if (pan >= 0 && pan != last_pan) {
            pan_changes++;
            last_pan = pan;
        }
        for (int p = 0; p < 2; p++) {
            int nb = 0, lum = 0, cyan = 0;
            if (xwake_sample_page_full(p, cur, &nb, &lum, &cyan) != 0) {
                streak[p] = 0;
                cache_streak[p] = 0;
                last_eye[p] = 0;
                continue;
            }
            int dc = xwake_diff(cur, cache->sig, 10);
            int dr = refs->have ? xwake_diff(cur, refs->ref, 10) : XWAKE_SIG_N;
            int changed = (!refs->have) || (dr >= XWAKE_SIG_N / 40);
            int eye_like = xwake_eye_like(lum, nb, cyan);
            int good = changed && eye_like;
            int is_cache = (dc <= 4);
            last_eye[p] = good;
            if (p == other) {
                last_diff = dr; last_lum = lum; last_nb = nb; last_cyan = cyan; last_dc = dc;
            }
            if (!is_cache) cache_streak[p] = 0;
            else cache_streak[p]++;
            if (good) streak[p]++;
            else streak[p] = 0;
            if (good && !is_cache) saw_good[p] = 1; /* launcher 已在某页画出实时眼睛帧 */

            /* 1) 实时帧与缓存不同：确认是眼睛类画面即可切过去（带新字幕/新眼睛帧） */
            if (good && !is_cache && streak[p] >= 2) {
                target = p;
                ready_why = "live";
                break;
            }
            /* 2) launcher 已把可见页翻到另一页且该页是眼睛类（即使与缓存完全相同）：
             *    说明实时 wiki 已就绪，直接确认该页。 */
            if (p == pan && pan == other && good && streak[p] >= 2) {
                target = p;
                ready_why = "flip-same";
                break;
            }
            if (!good && !is_cache) {
                bad_frames++;
                if (lum > max_bad_lum) max_bad_lum = lum;
                /* 只有坏帧正处于可见页时才覆盖回缓存眼睛；隐藏页交给 launcher 继续绘制 */
                if (pan == p) {
                    memcpy((uint8_t *)g_fb + (size_t)p * PAGE_BYTES, cache->map, PAGE_BYTES);
                    if (p != cache_page) {
                        fb_write_pan_page(cache_page);
                        pan = cache_page;
                        last_pan = cache_page;
                    }
                    restores++;
                }
            }
        }
        if (target >= 0) break;
        /* 3) pan 仍在缓存页：
         *    - 隐藏页曾画出实时眼睛帧，随后又稳定为与缓存一致（实时内容==缓存）；
         *    - 兜底：经过 650ms 仍无新的实时帧，但缓存眼睛持续稳定（不拖满超时）。 */
        if (pan == cache_page) {
            if (saw_good[other] && cache_streak[other] >= 4 && last_eye[other]) {
                target = cache_page;
                ready_why = "same";
                break;
            }
            if (mono_ms() - t0 >= 650 && last_eye[cache_page] && cache_streak[cache_page] >= 4) {
                target = cache_page;
                ready_why = "fallback";
                break;
            }
        }
        /* launcher 若把可见页翻到尚未成形的过渡帧，立即切回仍铺着缓存眼睛的页面 */
        if (pan >= 0 && pan != cache_page) {
            if (!last_eye[pan]) {
                memcpy((uint8_t *)g_fb + (size_t)pan * PAGE_BYTES, cache->map, PAGE_BYTES);
                fb_write_pan_page(cache_page);
                last_pan = cache_page;
                restores++;
            }
        }
        usleep(12000);
    }
    if (target >= 0) {
        if (fb_read_pan_page() != target) fb_write_pan_page(target);
        xwake_write_marker(target);
    } else {
        if (fb_read_pan_page() != cache_page) fb_write_pan_page(cache_page);
        xwake_write_marker(-1);
    }
    if (target_out) *target_out = target;
    if (forced_out) *forced_out = pan_changes;
    uint64_t waited = mono_ms() - t0;
    log_msg("voice eye wait(cached): %llums target=%d why=%s restores=%d pan_changes=%d bad=%d maxbadlum=%d last(dc=%d diff=%d lum=%d nb=%d cyan=%d)",
            (unsigned long long)waited, target, ready_why, restores, pan_changes, bad_frames, max_bad_lum,
            last_dc, last_diff, last_lum, last_nb, last_cyan);
    return waited;
}

static uint64_t voice_wait_eyes(const xwake_refs_t *refs, int *target_out, int *forced_out)
{
    uint64_t t0 = mono_ms();
    static uint16_t cur[XWAKE_SIG_N];
    int streak[2] = {0, 0};
    int last_diff[2] = {0, 0}, last_lum[2] = {0, 0}, last_nb[2] = {0, 0};
    int target = -1, pan_changes = 0;
    int last_pan = fb_read_pan_page();
    while (mono_ms() - t0 < 1600) {
        if (g_fb) {
            for (int p = 0; p < 2 && target < 0; p++) {
                int nb = 0, lum = 0, cyan = 0;
                if (xwake_sample_page_full(p, cur, &nb, &lum, &cyan) != 0) {
                    streak[p] = 0;
                    continue;
                }
                int diff = refs->have ? xwake_diff(cur, refs->ref, 10) : XWAKE_SIG_N;
                int changed = (!refs->have) || (diff >= XWAKE_SIG_N / 40);
                int good = changed && xwake_eye_like(lum, nb, cyan);
                last_diff[p] = diff; last_lum[p] = lum; last_nb[p] = nb;
                if (good) {
                    streak[p]++;
                    if (streak[p] >= 2) { target = p; break; }
                } else {
                    streak[p] = 0;
                }
            }
        }
        int pan = fb_read_pan_page();
        if (pan >= 0 && pan != last_pan) {
            pan_changes++;
            last_pan = pan;
        }
        if (target >= 0) break;
        usleep(12000);
    }
    if (target >= 0) {
        fb_write_pan_page(target);
        xwake_write_marker(target);
    } else {
        xwake_write_marker(-1);
    }
    if (target_out) *target_out = target;
    if (forced_out) *forced_out = pan_changes;
    uint64_t waited = mono_ms() - t0;
    log_msg("voice eye wait: %llums target=%d pan_changes=%d p0(diff=%d lum=%d nb=%d) p1(diff=%d lum=%d nb=%d)",
            (unsigned long long)waited, target, pan_changes,
            last_diff[0], last_lum[0], last_nb[0],
            last_diff[1], last_lum[1], last_nb[1]);
    return waited;
}

static void leave_clock_to_voice_wake(const char *reason)
{
    uint64_t t0 = mono_ms();
    if (g_clock_lights_dimmed && lights_led_master_enabled()) set_top_led(1);
    g_clock_lights_dimmed = 0;
    g_clock_lights_dim_at_ms = 0;
    xwake_refs_t refs;
    xwake_capture_refs(&refs);
    unlink(VOICE_UI_READY_MARKER);
    eye_cache_t cache;
    int cache_used = (eye_cache_open(&cache) == 0 && eye_cache_show(&cache) == 0);
    if (cache_used) {
        set_backlight_on();
        set_key_backlight(1);
    } else {
        write_sysfs_int(BL_POWER, 1);
    }
    fb_backup_free();
    g_clock_front = -1;
    if (g_launcher_pid > 0) {
        kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
    }
    /* 替换 launcher 模式：恢复原厂 wiki 场景，显示对话眼睛和原生蓝色字幕框 */
    launcher_alt_launch("wiki");
    {
        int fd = open("/tmp/sair_rebroadcast_awake", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) close(fd);
    }
    int target = -1, pan_changes = 0;
    uint64_t waited;
    if (cache_used) {
        waited = voice_wait_eyes_cached(&refs, &cache, &target, &pan_changes);
        eye_cache_close(&cache);
    } else {
        waited = voice_wait_eyes(&refs, &target, &pan_changes);
    }
    if (cache_used || target >= 0) {
        set_backlight_on();
    } else {
        int vp = fb_read_pan_page();
        int cb = 0, cl = 0;
        if (vp < 0) vp = 0;
        if (xwake_sample_page(vp, NULL, &cb, &cl) == 0 && cl <= 90)
            set_backlight_on();
        else
            log_msg("voice eye timeout on bright frame, keep panel off");
    }
    set_key_backlight(1);
    if (target >= 0) eye_cache_save_page(target);
    grab_inputs(0);
    int dummy = 0;
    drain_inputs(&dummy);
    g_clock_front = -1;
    g_voice_end_ms = 0;
    g_screen_off_since_ms = 0;
    g_state = ST_NORMAL;
    g_last_activity_ms = mono_ms();
    log_msg("leave CLOCK/UI (%s) -> VOICE WAKE wait=%llums target=%d pan=%d total=%llums",
            reason ? reason : "?", (unsigned long long)waited, target, pan_changes,
            (unsigned long long)(mono_ms() - t0));
}

static void leave_home_to_voice_wake(const char *reason)
{
    uint64_t t0 = mono_ms();
    grab_inputs(0);
    int dummy = 0;
    drain_inputs(&dummy);
    g_tap_pending = 0;
    g_abs_tap_ready = 0;
    g_abs_tap_armed = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    g_abs_have_xy = 0;
    g_abs_have_x = 0;
    g_abs_have_y = 0;
    g_key_input = 0;
    g_last_key_code = 0;
    g_home_swipe_dir = 0;
    g_home_swipe_vert = 0;
    xwake_refs_t refs;
    xwake_capture_refs(&refs);
    unlink(VOICE_UI_READY_MARKER);
    eye_cache_t cache;
    int cache_used = (eye_cache_open(&cache) == 0 && eye_cache_show(&cache) == 0);
    if (cache_used) {
        set_backlight_on();
        set_key_backlight(1);
    } else {
        write_sysfs_int(BL_POWER, 1);
    }
    fb_backup_free();
    g_clock_front = -1;
    if (g_launcher_pid > 0) {
        kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
    }
    /* 替换 launcher 模式：恢复原厂 wiki 场景，显示对话眼睛和原生蓝色字幕框 */
    launcher_alt_launch("wiki");
    {
        int fd = open("/tmp/sair_rebroadcast_awake", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) close(fd);
    }
    int target = -1, pan_changes = 0;
    uint64_t waited;
    if (cache_used) {
        waited = voice_wait_eyes_cached(&refs, &cache, &target, &pan_changes);
        eye_cache_close(&cache);
    } else {
        waited = voice_wait_eyes(&refs, &target, &pan_changes);
    }
    if (cache_used || target >= 0) {
        set_backlight_on();
    } else {
        int vp = fb_read_pan_page();
        int cb = 0, cl = 0;
        if (vp < 0) vp = 0;
        if (xwake_sample_page(vp, NULL, &cb, &cl) == 0 && cl <= 90)
            set_backlight_on();
        else
            log_msg("voice eye timeout on bright frame, keep panel off");
    }
    set_key_backlight(1);
    if (target >= 0) eye_cache_save_page(target);
    g_state = ST_NORMAL;
    g_voice_end_ms = 0;
    g_screen_off_since_ms = 0;
    g_last_activity_ms = mono_ms();
    log_msg("leave HOME (%s) -> launcher (voice wait=%llums target=%d pan=%d total=%llums)",
            reason ? reason : "?", (unsigned long long)waited, target, pan_changes,
            (unsigned long long)(mono_ms() - t0));
}

static void touch_wakeup_trigger(void)
{
    int fd = open("/tmp/xiaozhi_wakeup_trigger", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) close(fd);
}

static void ui_font_release(void);

static void release_fb_and_font(void)
{
    if (g_fb_backup) return;
    if (g_fb) {
        munmap(g_fb, FB_MAP_BYTES);
        g_fb = NULL;
        g_page = NULL;
    }
    if (g_fb_fd >= 0) {
        close(g_fb_fd);
        g_fb_fd = -1;
    }
}

/* 退出自定义 HOME 并恢复 launcher 运行。
 * 不发送 msg_server 屏保指令、不覆盖帧缓冲：launcher 恢复后先处理唤醒队列并进入
 * 原生 AI 场景（wiki 蓝色字幕框），避免重复 0x2c30 把刚进入的 AI 场景重置成待机眼睛。 */
static void leave_home_to_launcher_ex(const char *reason, int keep_backlight_off)
{
    if (keep_backlight_off)
        set_backlight_off();
    grab_inputs(0);
    int dummy = 0;
    drain_inputs(&dummy);
    g_tap_pending = 0;
    g_abs_tap_ready = 0;
    g_abs_tap_armed = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    g_abs_have_xy = 0;
    g_abs_have_x = 0;
    g_abs_have_y = 0;
    g_key_input = 0;
    g_last_key_code = 0;
    g_home_swipe_dir = 0;
    g_home_swipe_vert = 0;
    if (!launcher_alt_mode()) {
        fb_backup_free();
        fb_write_pan_page(g_launcher_fb_page);
    } else {
        release_fb_and_font();
    }
    g_clock_front = -1;
    if (g_launcher_pid > 0) {
        kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
    }
    if (!keep_backlight_off) set_backlight_on();
    g_state = ST_NORMAL;
    g_voice_end_ms = 0;
    g_screen_off_since_ms = 0;
    g_last_activity_ms = mono_ms();
    log_msg("leave HOME (%s) -> launcher", reason ? reason : "?");
}

static void leave_home_to_launcher(const char *reason)
{
    leave_home_to_launcher_ex(reason, 0);
}

static void wake_from_screen_off(const char *reason)
{
    int voice_wake = (reason && strcmp(reason, "voice") == 0);
    if (!voice_wake) {
        /* Exit launcher screensaver and wait for redraw before enabling backlight */
        if (msg_server_send_cmd(0x2c30) == 0) {
            msleep(100);
            msg_server_send_cmd(0x2c2e);
            msleep(20);
        }
        set_backlight_on();
    } else {
        /* ????? sair display_ctrl ??????????????
         * xclock ??????????????????????????? */
        if (read_file_int(BL_POWER, 0) == 0)
            set_key_backlight(1);
    }
    g_screen_off_since_ms = 0;
    g_voice_end_ms = 0;
    grab_inputs(0);
    int dummy;
    drain_inputs(&dummy);
    g_state = ST_NORMAL;
    g_last_activity_ms = mono_ms();
    log_msg("wake from SCREEN_OFF (%s) -> NORMAL", reason);
}

/* ????????? display_ctrl ????????????? xclock ???
 * ?? msg_server 0x2c30/0x2c2e???? launcher ?????/??????? */
static void wake_from_external_backlight(void)
{
    g_screen_off_since_ms = 0;
    g_voice_end_ms = 0;
    g_tap_pending = 0;
    g_abs_tap_ready = 0;
    g_abs_tap_armed = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    g_abs_have_xy = 0;
    g_abs_have_x = 0;
    g_abs_have_y = 0;
    g_key_input = 0;
    g_last_key_code = 0;
    grab_inputs(0);
    int dummy = 0;
    drain_inputs(&dummy);
    set_key_backlight(1);
    g_state = ST_NORMAL;
    g_last_activity_ms = mono_ms();
    log_msg("wake from SCREEN_OFF (backlight-on) -> NORMAL (keep launcher UI)");
}

static void cleanup_on_exit(void)
{
    radio_stop_if_active("exit");
    music_stop_playback("exit");
    music_shadow_release();
    xwake_voice_hold(0);
    sleep_mode_leave("exit");
    if (g_state == ST_CLOCK || g_state == ST_SETTINGS || g_state == ST_MESSAGE || g_state == ST_CHAT || g_state == ST_ALARM || g_state == ST_RADIO || g_state == ST_MUSIC || g_state == ST_CALC || g_state == ST_HOME) {
        fb_backup_restore_free();
        if (g_launcher_pid > 0) kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
        set_backlight_on();
        grab_inputs(0);
    } else if (g_state == ST_SCREEN_OFF) {
        set_backlight_on();
        grab_inputs(0);
    }
    if (g_state == ST_CLOCK || g_state == ST_SETTINGS || g_state == ST_MESSAGE || g_state == ST_CHAT || g_state == ST_ALARM || g_state == ST_RADIO || g_state == ST_MUSIC || g_state == ST_CALC || g_state == ST_HOME || g_state == ST_NORMAL)
        set_key_backlight(1);
    if (g_fb) { munmap(g_fb, FB_MAP_BYTES); g_fb = NULL; }
    if (g_fb_fd >= 0) { close(g_fb_fd); g_fb_fd = -1; }
    if (g_web_fd >= 0) { close(g_web_fd); g_web_fd = -1; }
}

/* ---------------- 配置文件监听 & 内置 Web 风格中心 ---------------- */
static void config_watch_tick(uint64_t now)
{
    uint64_t interval = (g_state == ST_SCREEN_OFF) ? (g_sleep_active ? 10000 : 2000) : 1000;
    if (now - g_cfg_check_ms < interval) return;
    g_cfg_check_ms = now;
    struct stat st;
    if (stat(g_cfg_path, &st) != 0) return;
    if (st.st_mtime != g_cfg_mtime || st.st_size != g_cfg_size) {
        int old_style = g_cfg.style;
        load_config();
        log_msg("config changed on disk, reloaded (style %s -> %s)",
                g_themes[old_style].id, g_themes[g_cfg.style].id);
        if (g_state == ST_CLOCK) {
            uint64_t t = mono_ms();
            render_clock_into_fb();
            g_last_render_check_ms = t;
            g_clock_start_ms = t;
        }
    }
}

static int cfg_line_key(const char *line, const char *key)
{
    while (*line == ' ' || *line == '\t') line++;
    size_t n = strlen(key);
    return strncasecmp(line, key, n) == 0 && (line[n] == '=' || line[n] == ' ' || line[n] == '\t');
}

static int config_update_fields(int has_enabled, int enabled,
                                int has_idle, int idle_sec,
                                int has_clock, int clock_sec,
                                int has_voice, int voice_end_sec,
                                int has_style, const char *style_id,
                                int has_power, int power_save, int power_pct,
                                int power_bright, int power_clock,
                                int has_chat, const char *chat_url,
                                int has_sleep, int sleep_mode,
                                int has_lpsec, int low_power_sec,
                                int has_always, int clock_always)
{
    char buf[4096];
    int n = 0;
    int fd = open(g_cfg_path, O_RDONLY);
    if (fd >= 0) {
        n = (int)read(fd, buf, sizeof(buf) - 1);
        close(fd);
    }
    if (n < 0) n = 0;
    buf[n] = '\0';

    char out[4608];
    int o = 0;
    int r_enabled = !has_enabled, r_idle = !has_idle, r_clock = !has_clock;
    int r_voice = !has_voice, r_style = !has_style;
    int r_power = !has_power, r_ppct = !has_power, r_pbright = !has_power, r_pclock = !has_power;
    int r_chat = !has_chat;
    int r_sleep = !has_sleep, r_lpsec = !has_lpsec;
    int r_always = !has_always;
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);
    while (line) {
        int wrote = 0;
        if (!r_enabled && cfg_line_key(line, "ENABLE")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "ENABLE=%d\n", enabled ? 1 : 0);
            r_enabled = wrote = 1;
        } else if (!r_idle && cfg_line_key(line, "IDLE_SEC")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "IDLE_SEC=%d\n", idle_sec);
            r_idle = wrote = 1;
        } else if (!r_clock && cfg_line_key(line, "CLOCK_SEC")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "CLOCK_SEC=%d\n", clock_sec);
            r_clock = wrote = 1;
        } else if (!r_always && cfg_line_key(line, "CLOCK_ALWAYS")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "CLOCK_ALWAYS=%d\n", clock_always ? 1 : 0);
            r_always = wrote = 1;
        } else if (!r_voice && cfg_line_key(line, "VOICE_END_SEC")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "VOICE_END_SEC=%d\n", voice_end_sec);
            r_voice = wrote = 1;
        } else if (cfg_line_key(line, "HOME_LONGPRESS_MS")) {
            wrote = 1; /* obsolete long-press config: drop line */
        } else if (!r_style && style_id && cfg_line_key(line, "STYLE")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "STYLE=%s\n", style_id);
            r_style = wrote = 1;
        } else if (!r_power && cfg_line_key(line, "POWER_SAVE")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "POWER_SAVE=%d\n", power_save ? 1 : 0);
            r_power = wrote = 1;
        } else if (!r_ppct && cfg_line_key(line, "POWER_SAVE_PCT")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "POWER_SAVE_PCT=%d\n", power_pct);
            r_ppct = wrote = 1;
        } else if (!r_pbright && cfg_line_key(line, "POWER_SAVE_BRIGHT")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "POWER_SAVE_BRIGHT=%d\n", power_bright);
            r_pbright = wrote = 1;
        } else if (!r_pclock && cfg_line_key(line, "POWER_SAVE_CLOCK_SEC")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "POWER_SAVE_CLOCK_SEC=%d\n", power_clock);
            r_pclock = wrote = 1;
        } else if (!r_chat && cfg_line_key(line, "CHAT_URL")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "CHAT_URL=%s\n", chat_url ? chat_url : "");
            r_chat = wrote = 1;
        } else if (!r_sleep && cfg_line_key(line, "SLEEP_MODE")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "SLEEP_MODE=%d\n", sleep_mode ? 1 : 0);
            r_sleep = wrote = 1;
        } else if (!r_lpsec && cfg_line_key(line, "LOW_POWER_SEC")) {
            o += snprintf(out + o, sizeof(out) - (size_t)o, "LOW_POWER_SEC=%d\n", low_power_sec);
            r_lpsec = wrote = 1;
        } else if (cfg_line_key(line, "ENTER_TRIGGER")) {
            wrote = 1; /* obsolete button trigger config: drop line */
        }
        if (!wrote)
            o += snprintf(out + o, sizeof(out) - (size_t)o, "%s\n", line);
        if (o >= (int)sizeof(out) - 64) break;
        line = strtok_r(NULL, "\n", &save);
    }
    if (o < 0) o = 0;
    if (!r_enabled && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "ENABLE=%d\n", enabled ? 1 : 0);
    if (!r_idle && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "IDLE_SEC=%d\n", idle_sec);
    if (!r_clock && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "CLOCK_SEC=%d\n", clock_sec);
    if (!r_always && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "CLOCK_ALWAYS=%d\n", clock_always ? 1 : 0);
    if (!r_voice && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "VOICE_END_SEC=%d\n", voice_end_sec);
    if (!r_style && style_id && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "STYLE=%s\n", style_id);
    if (!r_power && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "POWER_SAVE=%d\n", power_save ? 1 : 0);
    if (!r_ppct && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "POWER_SAVE_PCT=%d\n", power_pct);
    if (!r_pbright && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "POWER_SAVE_BRIGHT=%d\n", power_bright);
    if (!r_pclock && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "POWER_SAVE_CLOCK_SEC=%d\n", power_clock);
    if (!r_chat && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "CHAT_URL=%s\n", chat_url ? chat_url : "");
    if (!r_sleep && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "SLEEP_MODE=%d\n", sleep_mode ? 1 : 0);
    if (!r_lpsec && o < (int)sizeof(out) - 64) o += snprintf(out + o, sizeof(out) - (size_t)o, "LOW_POWER_SEC=%d\n", low_power_sec);
    if (o < 0) o = 0;
    if (o >= (int)sizeof(out)) o = (int)sizeof(out) - 1;

    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_cfg_path);
    int wfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (wfd < 0) return -1;
    int wn = (int)write(wfd, out, (size_t)o);
    fsync(wfd);
    close(wfd);
    if (wn != o) { unlink(tmp); return -1; }
    if (rename(tmp, g_cfg_path) != 0) {
        unlink(g_cfg_path);
        if (rename(tmp, g_cfg_path) != 0) { unlink(tmp); return -1; }
    }
    load_config();
    if (g_state == ST_CLOCK) {
        uint64_t t = mono_ms();
        g_clock_start_ms = t;
        g_last_render_check_ms = t;
        g_cat_phase_ms = 0;
        g_cat_last_ms = t;
        if (!g_cfg.clock_always && g_clock_lights_dimmed) clock_restore_lights();
        clock_schedule_lights();
        if (g_cfg.clock_always && lights_led_master_enabled()) set_top_led(1);
        if (has_style) render_clock_into_fb();
    }
    return 0;
}

static int config_update_display(const clock_cfg_t *nc)
{
    static const char *keys[24] = {
        "TOP_BAR", "SHOW_WEATHER", "SHOW_CITY", "SHOW_DATE", "SHOW_WEEKDAY",
        "SHOW_BATTERY", "SHOW_WIFI", "BOTTOM_BAR", "SHOW_LUNAR", "SHOW_SOLAR_TERM",
        "SHOW_FESTIVAL", "SHOW_FESTIVAL_COUNTDOWN", "SHOW_NEXT_ALARM",
        "TIME_FONT", "TIME_COLOR", "TIME_SIZE", "SHOW_SECONDS", "BOTTOM_FONT_SIZE", "CUSTOM_BG",
        "BOX_COLOR", "BOX_ALPHA", "SCHED_ENABLE", "SCHED_ITEMS", NULL
    };
    char vals[23][192];
    snprintf(vals[0], sizeof(vals[0]), "%d", nc->top_bar ? 1 : 0);
    snprintf(vals[1], sizeof(vals[1]), "%d", nc->show_weather ? 1 : 0);
    snprintf(vals[2], sizeof(vals[2]), "%d", nc->show_city ? 1 : 0);
    snprintf(vals[3], sizeof(vals[3]), "%d", nc->show_date ? 1 : 0);
    snprintf(vals[4], sizeof(vals[4]), "%d", nc->show_weekday ? 1 : 0);
    snprintf(vals[5], sizeof(vals[5]), "%d", nc->show_battery ? 1 : 0);
    snprintf(vals[6], sizeof(vals[6]), "%d", nc->show_wifi ? 1 : 0);
    snprintf(vals[7], sizeof(vals[7]), "%d", nc->bottom_bar ? 1 : 0);
    snprintf(vals[8], sizeof(vals[8]), "%d", nc->show_lunar ? 1 : 0);
    snprintf(vals[9], sizeof(vals[9]), "%d", nc->show_solar_term ? 1 : 0);
    snprintf(vals[10], sizeof(vals[10]), "%d", nc->show_festival ? 1 : 0);
    snprintf(vals[11], sizeof(vals[11]), "%d", nc->show_festival_countdown ? 1 : 0);
    snprintf(vals[12], sizeof(vals[12]), "%d", nc->show_next_alarm ? 1 : 0);
    snprintf(vals[13], sizeof(vals[13]), "%d", nc->time_font);
    snprintf(vals[14], sizeof(vals[14]), "%d", nc->time_color);
    snprintf(vals[15], sizeof(vals[15]), "%d", nc->time_size);
    snprintf(vals[16], sizeof(vals[16]), "%d", nc->show_seconds ? 1 : 0);
    snprintf(vals[17], sizeof(vals[17]), "%d", nc->bottom_font_size);
    snprintf(vals[18], sizeof(vals[18]), "%d", nc->custom_bg);
    snprintf(vals[19], sizeof(vals[19]), "%d", nc->box_color);
    snprintf(vals[20], sizeof(vals[20]), "%d", nc->box_alpha);
    snprintf(vals[21], sizeof(vals[21]), "%d", nc->schedule_enabled ? 1 : 0);
    snprintf(vals[22], sizeof(vals[22]), "%s", nc->schedule_items);

    char buf[4096];
    int n = 0;
    int fd = open(g_cfg_path, O_RDONLY);
    if (fd >= 0) {
        n = (int)read(fd, buf, sizeof(buf) - 1);
        close(fd);
    }
    if (n < 0) n = 0;
    buf[n] = '\0';
    char out[4800];
    int o = 0;
    int written[23] = {0};
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);
    while (line) {
        int matched = 0;
        for (int k = 0; k < 23; k++) {
            if (cfg_line_key(line, keys[k])) {
                o += snprintf(out + o, sizeof(out) - (size_t)o, "%s=%s\n", keys[k], vals[k]);
                written[k] = 1;
                matched = 1;
                break;
            }
        }
        if (!matched)
            o += snprintf(out + o, sizeof(out) - (size_t)o, "%s\n", line);
        if (o >= (int)sizeof(out) - 64) break;
        line = strtok_r(NULL, "\n", &save);
    }
    for (int k = 0; k < 23; k++) {
        if (!written[k] && o < (int)sizeof(out) - 64)
            o += snprintf(out + o, sizeof(out) - (size_t)o, "%s=%s\n", keys[k], vals[k]);
    }
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_cfg_path);
    int wfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (wfd < 0) return -1;
    int wn = (int)write(wfd, out, (size_t)o);
    fsync(wfd);
    close(wfd);
    if (wn != o) { unlink(tmp); return -1; }
    if (rename(tmp, g_cfg_path) != 0) { unlink(tmp); return -1; }
    load_config();
    if (g_state == ST_CLOCK) render_clock_into_fb();
    return 0;
}

/* ---------------- 机器端设置界面（触摸操作） ---------------- */
#define UI_FONT_PATH "/usr/local/resource/gb2312.ttf"

typedef struct {
    int cp;
    int size;
    int w, h;
    int xoff, yoff;
    int adv;
    unsigned char *bmp;
} ui_glyph_t;

static int g_ui_font_state = 0;
static unsigned char *g_ui_font_data = NULL;
static size_t g_ui_font_map_len = 0;
static stbtt_fontinfo g_ui_font;
static ui_glyph_t g_ui_glyphs[2048];
static int g_ui_glyph_count = 0;

static void ui_font_release(void)
{
    if (g_ui_font_state <= 0 && !g_ui_font_data && g_ui_glyph_count == 0) return;
    for (int i = 0; i < g_ui_glyph_count; i++) {
        if (g_ui_glyphs[i].bmp) {
            free(g_ui_glyphs[i].bmp);
            g_ui_glyphs[i].bmp = NULL;
        }
    }
    g_ui_glyph_count = 0;
    if (g_ui_font_data) {
        if (g_ui_font_map_len > 0) munmap(g_ui_font_data, g_ui_font_map_len);
        else free(g_ui_font_data);
        g_ui_font_data = NULL;
        g_ui_font_map_len = 0;
    }
    g_ui_font_state = 0;
}

static int ui_font_load(void)
{
    if (g_ui_font_state > 0) return 1;
    if (g_ui_font_state < 0) return 0;
    g_ui_font_state = -1;
    int fd = open(UI_FONT_PATH, O_RDONLY);
    if (fd < 0) {
        log_msg("settings font open failed: %s", UI_FONT_PATH);
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 8 * 1024 * 1024) {
        close(fd);
        return 0;
    }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        log_msg("settings font mmap failed: %s", UI_FONT_PATH);
        return 0;
    }
    g_ui_font_data = (unsigned char *)m;
    g_ui_font_map_len = (size_t)st.st_size;
    int off = stbtt_GetFontOffsetForIndex(g_ui_font_data, 0);
    if (off < 0 || !stbtt_InitFont(&g_ui_font, g_ui_font_data, off)) {
        munmap(g_ui_font_data, g_ui_font_map_len);
        g_ui_font_data = NULL;
        g_ui_font_map_len = 0;
        return 0;
    }
    g_ui_font_state = 1;
    return 1;
}

static uint32_t ui_utf8_next(const unsigned char **pp)
{
    const unsigned char *p = *pp;
    unsigned char c = *p;
    if (!c) return 0;
    if (c < 0x80) { *pp = p + 1; return c; }
    if ((c & 0xE0) == 0xC0 && p[1]) { *pp = p + 2; return ((uint32_t)(c & 0x1F) << 6) | (p[1] & 0x3F); }
    if ((c & 0xF0) == 0xE0 && p[1] && p[2]) { *pp = p + 3; return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); }
    if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) { *pp = p + 4; return 0xFFFD; }
    *pp = p + 1;
    return 0xFFFD;
}

static ui_glyph_t *ui_get_glyph(int cp, int size)
{
    for (int i = 0; i < g_ui_glyph_count; i++) {
        if (g_ui_glyphs[i].cp == cp && g_ui_glyphs[i].size == size)
            return &g_ui_glyphs[i];
    }
    if (!ui_font_load() || g_ui_glyph_count >= (int)(sizeof(g_ui_glyphs) / sizeof(g_ui_glyphs[0])))
        return NULL;
    ui_glyph_t *g = &g_ui_glyphs[g_ui_glyph_count];
    memset(g, 0, sizeof(*g));
    g->cp = cp;
    g->size = size;
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    int gi = stbtt_FindGlyphIndex(&g_ui_font, cp);
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&g_ui_font, gi, &adv, &lsb);
    g->adv = adv;
    g->bmp = stbtt_GetCodepointBitmap(&g_ui_font, 0, scale, cp, &g->w, &g->h, &g->xoff, &g->yoff);
    g_ui_glyph_count++;
    return g;
}

static int ui_text_width(const char *s, int size)
{
    if (!ui_font_load()) return 0;
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    int w = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = ui_utf8_next(&p);
        if (!cp) break;
        ui_glyph_t *g = ui_get_glyph((int)cp, size);
        if (!g) continue;
        w += (int)(g->adv * scale + 0.5f);
    }
    return w;
}

static void ui_draw_text(int x, int top_y, const char *s, int size, uint16_t color)
{
    if (!ui_font_load()) return;
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    int asc = 0, desc = 0, lg = 0;
    stbtt_GetFontVMetrics(&g_ui_font, &asc, &desc, &lg);
    int baseline = top_y + (int)(asc * scale + 0.5f);
    int pen = x;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = ui_utf8_next(&p);
        if (!cp) break;
        ui_glyph_t *g = ui_get_glyph((int)cp, size);
        if (!g) continue;
        if (g->bmp && g->w > 0 && g->h > 0) {
            for (int gy = 0; gy < g->h; gy++) {
                for (int gx = 0; gx < g->w; gx++) {
                    int a = g->bmp[gy * g->w + gx];
                    if (a <= 12) continue;
                    blend_ls_px(pen + g->xoff + gx, baseline + g->yoff + gy, color, a);
                }
            }
        }
        pen += (int)(g->adv * scale + 0.5f);
    }
}

static void ui_draw_text_centered(int cx, int top_y, const char *s, int size, uint16_t color)
{
    int w = ui_text_width(s, size);
    ui_draw_text(cx - w / 2, top_y, s, size, color);
}

/* 计算文字行顶 y，使字形视觉中心落在 [y, y+h] 的垂直中心（按钮文字/图标统一居中） */
static int ui_text_top_center(int y, int h, int size)
{
    int mid = y + h / 2;
    return mid - (int)(size * 0.52f);
}

static int ui_text_width_nocache(const char *s, int size)
{
    if (!ui_font_load()) return 0;
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    int w = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = ui_utf8_next(&p);
        if (!cp) break;
        int gi = stbtt_FindGlyphIndex(&g_ui_font, (int)cp);
        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(&g_ui_font, gi, &adv, &lsb);
        w += (int)(adv * scale + 0.5f);
    }
    return w;
}

static void ui_draw_text_clip_rect(int x, int top_y, const char *s, int size, uint16_t color,
                                   int clip_x0, int clip_x1)
{
    if (!ui_font_load()) return;
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    int asc = 0, desc = 0, lg = 0;
    stbtt_GetFontVMetrics(&g_ui_font, &asc, &desc, &lg);
    int baseline = top_y + (int)(asc * scale + 0.5f);
    int pen = x;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = ui_utf8_next(&p);
        if (!cp) break;
        ui_glyph_t *g = ui_get_glyph((int)cp, size);
        if (!g) continue;
        if (g->bmp && g->w > 0 && g->h > 0) {
            for (int gy = 0; gy < g->h; gy++) {
                for (int gx = 0; gx < g->w; gx++) {
                    int a = g->bmp[gy * g->w + gx];
                    if (a <= 12) continue;
                    int px = pen + g->xoff + gx;
                    if (px < clip_x0 || px >= clip_x1) continue;
                    blend_ls_px(px, baseline + g->yoff + gy, color, a);
                }
            }
        }
        pen += (int)(g->adv * scale + 0.5f);
    }
}

static void ui_draw_text_weight(int x, int top_y, const char *s, int size, uint16_t color, int weight)
{
    if (!ui_font_load()) return;
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    int asc = 0, desc = 0, lg = 0;
    stbtt_GetFontVMetrics(&g_ui_font, &asc, &desc, &lg);
    int baseline = top_y + (int)(asc * scale + 0.5f);
    int pen = x;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = ui_utf8_next(&p);
        if (!cp) break;
        ui_glyph_t *g = ui_get_glyph((int)cp, size);
        if (!g) continue;
        if (g->bmp && g->w > 0 && g->h > 0) {
            if (weight == 2) {
                /* 细体：按笔画内缩腐蚀边缘 */
                int er = (size >= 120) ? 2 : 1;
                for (int gy = 0; gy < g->h; gy++) {
                    for (int gx = 0; gx < g->w; gx++) {
                        int a = g->bmp[gy * g->w + gx];
                        if (a <= 24) continue;
                        if (gx < er || gx + er >= g->w || gy < er || gy + er >= g->h) continue;
                        if (g->bmp[gy * g->w + (gx - er)] < 20 ||
                            g->bmp[gy * g->w + (gx + er)] < 20 ||
                            g->bmp[(gy - er) * g->w + gx] < 20 ||
                            g->bmp[(gy + er) * g->w + gx] < 20) continue;
                        blend_ls_px(pen + g->xoff + gx, baseline + g->yoff + gy, color, a);
                    }
                }
            } else if (weight == 1) {
                /* 粗体：多方向叠加加粗笔画 */
                int r = size / 55;
                if (r < 2) r = 2;
                if (r > 6) r = 6;
                static const int ox[3] = { 0, 0, 0 };
                const int dx3[3] = { 0, r, 0 };
                const int dy3[3] = { 0, 0, r };
                (void)ox;
                for (int k = 0; k < 3; k++) {
                    int sx = dx3[k], sy = dy3[k];
                    for (int gy = 0; gy < g->h; gy++) {
                        for (int gx = 0; gx < g->w; gx++) {
                            int a = g->bmp[gy * g->w + gx];
                            if (a <= 12) continue;
                            blend_ls_px(pen + g->xoff + gx + sx, baseline + g->yoff + gy + sy, color, a);
                        }
                    }
                }
            } else {
                for (int gy = 0; gy < g->h; gy++) {
                    for (int gx = 0; gx < g->w; gx++) {
                        int a = g->bmp[gy * g->w + gx];
                        if (a <= 12) continue;
                        blend_ls_px(pen + g->xoff + gx, baseline + g->yoff + gy, color, a);
                    }
                }
            }
        }
        pen += (int)(g->adv * scale + 0.5f);
    }
}

static int ui_glyph_vcenter_delta(int ref_cp, int cp, int size)
{
    if (!ui_font_load()) return 0;
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    int asc = 0, desc = 0, lg = 0;
    stbtt_GetFontVMetrics(&g_ui_font, &asc, &desc, &lg);
    ui_glyph_t *gr = ui_get_glyph(ref_cp, size);
    ui_glyph_t *g = ui_get_glyph(cp, size);
    if (!gr || !g) return 0;
    int base_px = (int)(asc * scale + 0.5f);
    int ref_c = base_px + gr->yoff + gr->h / 2;
    int cur_c = base_px + g->yoff + g->h / 2;
    return ref_c - cur_c;
}

static int ui_glyph_hcenter_delta(int cp, int size)
{
    if (!ui_font_load()) return 0;
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    ui_glyph_t *g = ui_get_glyph(cp, size);
    if (!g) return 0;
    int adv = (int)(g->adv * scale + 0.5f);
    int vis_c = g->xoff + g->w / 2;
    return adv / 2 - vis_c;
}

static void ui_glyph_vbounds(int cp, int size, int top_y, int *y0, int *y1)
{
    if (!ui_font_load()) { *y0 = top_y; *y1 = top_y + size; return; }
    float scale = stbtt_ScaleForPixelHeight(&g_ui_font, (float)size);
    int asc = 0, desc = 0, lg = 0;
    stbtt_GetFontVMetrics(&g_ui_font, &asc, &desc, &lg);
    int baseline = top_y + (int)(asc * scale + 0.5f);
    ui_glyph_t *g = ui_get_glyph(cp, size);
    if (!g) { *y0 = baseline - size; *y1 = baseline; return; }
    *y0 = baseline + g->yoff;
    *y1 = baseline + g->yoff + g->h;
}

static void ui_fill_rect(int x, int y, int w, int h, uint16_t c)
{
    for (int yy = y; yy < y + h; yy++) {
        if ((unsigned)yy >= (unsigned)LS_H) continue;
        for (int xx = x; xx < x + w; xx++) {
            if ((unsigned)xx >= (unsigned)LS_W) continue;
            put_ls_px(xx, yy, c);
        }
    }
}



static void ui_frame_rect(int x, int y, int w, int h, uint16_t c)
{
    ui_fill_rect(x, y, w, 1, c);
    ui_fill_rect(x, y + h - 1, w, 1, c);
    ui_fill_rect(x, y, 1, h, c);
    ui_fill_rect(x + w - 1, y, 1, h, c);
}

static int ui_pt_in(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

#define SET_ROW_COUNT 10
#define SET_BTN_CANCEL 10
#define SET_BTN_SAVE 11
#define SET_ITEM_COUNT 12
#define SET_CARD_Y 88
#define SET_CARD_H 286
#define SET_ROW_Y0 132
#define SET_ROW_H 38
#define SET_ROW_STEP 44

static void settings_row_rect(int i, int *rx, int *ry, int *rw, int *rh)
{
    if (i < 5) {
        *rx = 36; *ry = SET_ROW_Y0 + i * SET_ROW_STEP;
        *rw = 338; *rh = SET_ROW_H;
    } else {
        *rx = 416; *ry = SET_ROW_Y0 + (i - 5) * SET_ROW_STEP;
        *rw = 348; *rh = SET_ROW_H;
    }
}

static int settings_row_disabled(int i)
{
    if (i == 2 && g_set_cfg.clock_always) return 1;
    if ((i == 7 || i == 8) && !g_set_cfg.power_save) return 1;
    return 0;
}

static void ui_fill_round_rect(int x, int y, int w, int h, int r, uint16_t c)
{
    if (w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (int yy = 0; yy < h; yy++) {
        int inset = 0;
        if (yy < r) {
            int dy = r - yy - 1;
            inset = r - (int)(sqrtf((float)(r * r - dy * dy)) + 0.5f);
        } else if (yy >= h - r) {
            int dy = yy - (h - r);
            inset = r - (int)(sqrtf((float)(r * r - dy * dy)) + 0.5f);
        }
        if (inset < 0) inset = 0;
        ui_fill_rect(x + inset, y + yy, w - inset * 2, 1, c);
    }
}

static void ui_round_panel(int x, int y, int w, int h, int r, uint16_t fill, uint16_t border)
{
    ui_fill_round_rect(x, y, w, h, r, border);
    ui_fill_round_rect(x + 2, y + 2, w - 4, h - 4, r > 2 ? r - 2 : 1, fill);
}

/* 顶部七彩线条（内缩一点避开大 R 角，圆头分段） */
static void ui_draw_rainbow_bar(int x, int y, int w, int h)
{
    static const uint16_t cols[7] = {
        RGB565(242, 107, 78), RGB565(244, 169, 60), RGB565(242, 205, 80),
        RGB565(72, 202, 178), RGB565(86, 170, 244), RGB565(124, 140, 245),
        RGB565(210, 112, 220)
    };
    int gap = 4;
    int sw = (w - gap * 6) / 7;
    if (sw < 6) return;
    for (int i = 0; i < 7; i++)
        ui_fill_round_rect(x + i * (sw + gap), y, sw, h, h / 2, cols[i]);
}

/* 收藏标记：小圆点徽章，避免字体缺字和自定义星形毛边 */
static void ui_fill_circle(int cx, int cy, int r, uint16_t c);
static void ui_fill_fav_dot(int cx, int cy, int r, uint16_t col)
{
    ui_fill_circle(cx, cy, r, col);
    ui_fill_circle(cx, cy, r / 2, RGB565(255, 255, 255));
}

static void ui_fill_circle(int cx, int cy, int r, uint16_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        int dx = (int)(sqrtf((float)(r * r - dy * dy)) + 0.5f);
        ui_fill_rect(cx - dx, cy + dy, dx * 2 + 1, 1, c);
    }
}


/* ---------------- 自定义明亮圆润桌面（默认首页） ---------------- */
static int home_enabled(void)
{
    return access("/var/upgrade/clock/.home_disable", F_OK) != 0;
}

static void home_set_msg(const char *text)
{
    snprintf(g_home_msg, sizeof(g_home_msg), "%s", text ? text : "");
    g_home_msg_until_ms = mono_ms() + 1800;
    render_home_ui();
}

static uint16_t home_lerp565(uint16_t a, uint16_t b, int t)
{
    if (t < 0) t = 0;
    if (t > 255) t = 255;
    int ar = (a >> 11) & 31, ag = (a >> 5) & 63, ab = a & 31;
    int br = (b >> 11) & 31, bg = (b >> 5) & 63, bb = b & 31;
    int r = ar + ((br - ar) * t) / 255;
    int g = ag + ((bg - ag) * t) / 255;
    int bl = ab + ((bb - ab) * t) / 255;
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

static void home_fill_circle_aa(int cx, int cy, float r, uint16_t c)
{
    int ir = (int)(r + 1.5f);
    if (ir > 160) ir = 160;
    for (int py = cy - ir; py <= cy + ir; py++) {
        for (int px = cx - ir; px <= cx + ir; px++) {
            float dx = (float)(px - cx), dy = (float)(py - cy);
            float cov = 0.5f + r - sqrtf(dx * dx + dy * dy);
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            blend_ls_px(px, py, c, (int)(cov * 255.0f));
        }
    }
}

static void home_fill_round_aa(int x, int y, int w, int h, int r, uint16_t c)
{
    if (w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    float hw = (float)w * 0.5f, hh = (float)h * 0.5f;
    float cx = (float)x + hw, cy = (float)y + hh;
    for (int py = y - 1; py <= y + h; py++) {
        float fy = (float)py + 0.5f - cy;
        float qy = (fy >= 0 ? fy : -fy) - (hh - (float)r);
        float oy = qy > 0 ? qy : 0;
        for (int px = x - 1; px <= x + w; px++) {
            float fx = (float)px + 0.5f - cx;
            float qx = (fx >= 0 ? fx : -fx) - (hw - (float)r);
            float ox = qx > 0 ? qx : 0;
            float mx = qx > qy ? qx : qy;
            if (mx > 0) mx = 0;
            float dist = sqrtf(ox * ox + oy * oy) + mx - (float)r;
            float cov = 0.5f - dist;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            blend_ls_px(px, py, c, (int)(cov * 255.0f));
        }
    }
}

static void home_fill_grad_round_aa(int x, int y, int w, int h, int r, uint16_t c1, uint16_t c2)
{
    if (w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    float hw = (float)w * 0.5f, hh = (float)h * 0.5f;
    float cx = (float)x + hw, cy = (float)y + hh;
    for (int py = y - 1; py <= y + h; py++) {
        float fy = (float)py + 0.5f - cy;
        float qy = (fy >= 0 ? fy : -fy) - (hh - (float)r);
        float oy = qy > 0 ? qy : 0;
        int tt = (py - y) * 255 / (h > 1 ? h - 1 : 1);
        if (tt < 0) tt = 0;
        if (tt > 255) tt = 255;
        uint16_t col = home_lerp565(c1, c2, tt);
        for (int px = x - 1; px <= x + w; px++) {
            float fx = (float)px + 0.5f - cx;
            float qx = (fx >= 0 ? fx : -fx) - (hw - (float)r);
            float ox = qx > 0 ? qx : 0;
            float mx = qx > qy ? qx : qy;
            if (mx > 0) mx = 0;
            float dist = sqrtf(ox * ox + oy * oy) + mx - (float)r;
            float cov = 0.5f - dist;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            blend_ls_px(px, py, col, (int)(cov * 255.0f));
        }
    }
}

static void home_draw_arc(int cx, int cy, int r, int a0, int a1, float thick, uint16_t c)
{
    for (int a = a0; a <= a1; a += 2) {
        int x = cx + (int)(cosf(a * 3.14159265f / 180.0f) * (float)r);
        int y = cy + (int)(sinf(a * 3.14159265f / 180.0f) * (float)r);
        home_fill_circle_aa(x, y, thick, c);
    }
}

static void home_draw_wifi(int cx, int cy, int on, uint16_t color)
{
    int by = cy + 9;
    home_fill_circle_aa(cx, by, 2.3f, color);
    home_draw_arc(cx, by, 5, 225, 315, 2.0f, color);
    home_draw_arc(cx, by, 9, 225, 315, 2.0f, color);
    home_draw_arc(cx, by, 13, 225, 315, 2.0f, color);
    if (!on) {
        for (int i = -9; i <= 9; i += 2)
            home_fill_circle_aa(cx + i, by - 7 + i * 7 / 9, 1.5f, RGB565(235, 120, 120));
    }
}

/* 彩色圆角方块内的白色图标。bg 为方块中间色，用于绘制镂空细节。 */
static void home_draw_icon(int kind, int cx, int cy, uint16_t bg)
{
    uint16_t w = RGB565(255, 255, 255);
    if (kind == 0) { /* 找小智：声波 */
        static const int bh[5] = { 12, 24, 36, 24, 12 };
        for (int i = 0; i < 5; i++)
            home_fill_round_aa(cx - 20 + i * 9, cy - bh[i] / 2, 5, bh[i], 2, w);
    } else if (kind == 1) { /* 百科/学习：打开的书 */
        home_fill_round_aa(cx - 21, cy - 14, 19, 28, 4, w);
        home_fill_round_aa(cx + 2, cy - 14, 19, 28, 4, w);
        ui_fill_rect(cx - 3, cy - 14, 6, 28, bg);
        ui_fill_rect(cx - 17, cy - 7, 11, 2, bg);
        ui_fill_rect(cx + 6, cy - 7, 11, 2, bg);
        ui_fill_rect(cx - 17, cy + 2, 8, 2, bg);
        ui_fill_rect(cx + 6, cy + 2, 8, 2, bg);
    } else if (kind == 2) { /* calculator */
        home_fill_round_aa(cx - 18, cy - 23, 36, 46, 8, w);
        ui_fill_rect(cx - 13, cy - 17, 26, 11, bg);
        ui_fill_rect(cx - 12, cy - 1, 8, 7, bg);
        ui_fill_rect(cx + 5, cy - 1, 8, 7, bg);
        ui_fill_rect(cx - 12, cy + 10, 8, 7, bg);
        ui_fill_rect(cx + 5, cy + 10, 8, 7, bg);
    } else if (kind == 3) { /* 收音机 */
        for (int i = 0; i < 10; i++)
            home_fill_circle_aa(cx + 10 + i, cy - 11 - i, 1.7f, w);
        home_fill_circle_aa(cx + 20, cy - 21, 2.8f, w);
        home_fill_round_aa(cx - 22, cy - 11, 44, 29, 7, w);
        home_fill_circle_aa(cx - 10, cy + 4, 10, w);
        home_fill_circle_aa(cx - 10, cy + 4, 5, bg);
        home_fill_circle_aa(cx - 10, cy + 4, 2, w);
        ui_fill_rect(cx + 4, cy - 2, 14, 2, bg);
        ui_fill_rect(cx + 4, cy + 4, 14, 2, bg);
        ui_fill_rect(cx + 4, cy + 10, 10, 2, bg);
    } else if (kind == 4) { /* 画板：调色盘 */
        home_fill_circle_aa(cx, cy, 21, w);
        home_fill_circle_aa(cx + 8, cy + 7, 7, bg);
        home_fill_circle_aa(cx - 10, cy - 7, 4, RGB565(244, 120, 108));
        home_fill_circle_aa(cx - 1, cy - 12, 4, RGB565(250, 204, 72));
        home_fill_circle_aa(cx + 10, cy - 7, 4, RGB565(72, 196, 154));
        home_fill_circle_aa(cx - 12, cy + 4, 4, RGB565(76, 158, 244));
    } else if (kind == 5) { /* 便签 */
        home_fill_round_aa(cx - 18, cy - 21, 36, 42, 6, w);
        ui_fill_rect(cx - 11, cy - 11, 22, 3, bg);
        ui_fill_rect(cx - 11, cy - 2, 22, 3, bg);
        ui_fill_rect(cx - 11, cy + 7, 14, 3, bg);
    } else if (kind == 6) { /* 伙伴：小猫脸 */
        home_fill_circle_aa(cx - 12, cy - 13, 9, w);
        home_fill_circle_aa(cx + 12, cy - 13, 9, w);
        home_fill_circle_aa(cx, cy + 3, 19, w);
        home_fill_circle_aa(cx - 7, cy - 1, 3, bg);
        home_fill_circle_aa(cx + 7, cy - 1, 3, bg);
        home_fill_circle_aa(cx, cy + 6, 3, RGB565(244, 130, 114));
    } else if (kind == 7) { /* 时钟 */
        home_fill_circle_aa(cx, cy, 22, w);
        home_fill_circle_aa(cx, cy, 17, bg);
        home_fill_round_aa(cx - 2, cy - 11, 4, 13, 2, w);
        home_fill_round_aa(cx, cy - 2, 11, 4, 2, w);
        home_fill_circle_aa(cx, cy, 3, w);
    } else if (kind == 8) { /* 系统设置：齿轮 */
        for (int i = 0; i < 8; i++) {
            int a = i * 45;
            int dx = (int)(cosf(a * 3.14159265f / 180.0f) * 18.0f);
            int dy = (int)(sinf(a * 3.14159265f / 180.0f) * 18.0f);
            home_fill_circle_aa(cx + dx, cy + dy, 5, w);
        }
        home_fill_circle_aa(cx, cy, 17, w);
        home_fill_circle_aa(cx, cy, 8, bg);
        home_fill_circle_aa(cx, cy, 3, w);
    } else if (kind == 9) { /* 文件：文件夹 */
        home_fill_round_aa(cx - 21, cy - 16, 22, 12, 4, w);
        home_fill_round_aa(cx - 21, cy - 9, 42, 28, 5, w);
        ui_fill_rect(cx - 13, cy - 1, 26, 2, bg);
        ui_fill_rect(cx - 13, cy + 6, 18, 2, bg);
    } else if (kind == 10) { /* 微聊：对话气泡 */
        home_fill_round_aa(cx - 22, cy - 18, 44, 30, 12, w);
        home_fill_circle_aa(cx - 13, cy + 12, 5, w);
        home_fill_circle_aa(cx - 11, cy - 3, 3, bg);
        home_fill_circle_aa(cx, cy - 3, 3, bg);
        home_fill_circle_aa(cx + 11, cy - 3, 3, bg);
    } else if (kind == 11) { /* 通话：电话听筒 */
        home_draw_arc(cx, cy + 5, 19, 205, 335, 4, w);
        home_fill_circle_aa(cx - 16, cy - 4, 8, w);
        home_fill_circle_aa(cx + 16, cy - 4, 8, w);
    } else if (kind == 12) { /* 娱乐：游戏手柄 */
        home_fill_round_aa(cx - 22, cy - 12, 44, 25, 12, w);
        home_fill_circle_aa(cx - 21, cy + 3, 10, w);
        home_fill_circle_aa(cx + 21, cy + 3, 10, w);
        ui_fill_rect(cx - 26, cy - 1, 12, 4, bg);
        ui_fill_rect(cx - 22, cy - 5, 4, 12, bg);
        home_fill_circle_aa(cx + 16, cy, 3, bg);
        home_fill_circle_aa(cx + 23, cy + 5, 3, bg);
    } else if (kind == 13) { /* 时钟设置：滑杆 */
        static const int ky[3] = { -14, -1, 12 };
        static const int kx[3] = { -8, 8, -2 };
        for (int i = 0; i < 3; i++) {
            home_fill_round_aa(cx - 21, cy + ky[i] - 2, 42, 4, 2, w);
            home_fill_circle_aa(cx + kx[i], cy + ky[i], 6, w);
            home_fill_circle_aa(cx + kx[i], cy + ky[i], 2, bg);
        }
    } else if (kind == 14) { /* 闹钟 */
        home_fill_circle_aa(cx - 14, cy - 17, 7, w);
        home_fill_circle_aa(cx + 14, cy - 17, 7, w);
        home_fill_circle_aa(cx, cy + 3, 19, w);
        home_fill_circle_aa(cx, cy + 3, 14, bg);
        home_fill_round_aa(cx - 2, cy - 8, 4, 12, 2, w);
        home_fill_round_aa(cx, cy + 1, 9, 4, 2, w);
        home_fill_round_aa(cx - 12, cy + 19, 7, 4, 2, w);
        home_fill_round_aa(cx + 5, cy + 19, 7, 4, 2, w);
    } else if (kind == 15) { /* 学习：学士帽 */
        for (int yy = -13; yy <= 13; yy++) {
            int half = (24 * (13 - abs(yy))) / 13;
            if (half > 0) ui_fill_rect(cx - half, cy - 10 + yy, half * 2, 1, w);
        }
        home_fill_round_aa(cx - 14, cy + 1, 28, 11, 4, w);
        for (int i = 0; i < 12; i++)
            home_fill_circle_aa(cx + 20, cy - 8 + i, 2, w);
        home_fill_circle_aa(cx + 20, cy + 5, 4, w);
    } else if (kind == 16) { /* 休眠：月亮 */
        home_fill_circle_aa(cx, cy, 21, w);
        home_fill_circle_aa(cx + 9, cy - 7, 19, bg);
        home_fill_circle_aa(cx + 14, cy + 8, 2.5f, w);
        home_fill_circle_aa(cx + 8, cy + 14, 1.8f, w);
    } else if (kind == 17) { /* 音乐：双音符 */
        home_fill_round_aa(cx - 16, cy - 17, 4, 27, 2, w);
        home_fill_round_aa(cx + 6, cy - 21, 4, 27, 2, w);
        home_fill_round_aa(cx - 16, cy - 17, 26, 5, 2, w);
        home_fill_round_aa(cx - 16, cy - 10, 26, 4, 2, w);
        home_fill_circle_aa(cx - 17, cy + 10, 7, w);
        home_fill_circle_aa(cx + 5, cy + 6, 7, w);
    }
}

static void home_draw_tile(int cx, int cy, const char *label, int icon, uint16_t c1, uint16_t c2)
{
    int size = 104;
    int x = cx - size / 2, y = cy - size / 2;
    home_fill_round_aa(x + 2, y + 5, size, size, 28, RGB565(196, 204, 228));
    home_fill_grad_round_aa(x, y, size, size, 28, c1, c2);
    uint16_t mid = home_lerp565(c1, c2, 128);
    home_draw_icon(icon, cx, cy, mid);
    ui_draw_text_centered(cx, y + size + 10, label, 20, RGB565(44, 56, 92));
}

static int wx_json_str(const char *json, const char *key, char *out, int cap)
{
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
        if (c == '\\' && *p) c = (unsigned char)*p++;
        if (o + 1 < cap) out[o++] = (char)c;
    }
    out[o] = '\0';
    return 0;
}

static int wx_json_num(const char *json, const char *key, double *out)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
    if (*p == '"') p++;
    char *end = NULL;
    double v = strtod(p, &end);
    if (!end || end == p) return -1;
    *out = v;
    return 0;
}

static int wx_json_arr_num(const char *json, const char *key, double *out)
{
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + strlen(pat);
        while (*q == ' ' || *q == '\t' || *q == ':' || *q == '\r' || *q == '\n') q++;
        if (*q != '[') { p += strlen(pat); continue; }
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q == '"') q++;
        char *end = NULL;
        double v = strtod(q, &end);
        if (!end || end == q) return -1;
        *out = v;
        return 0;
    }
    return -1;
}

static int wx_http_get(const char *host, const char *path, char *out, int out_sz)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "/usr/bin/wget -T 8 -qO- 'http://%s%s' 2>/dev/null", host, path);
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    int o = 0;
    while (o < out_sz - 1) {
        size_t n = fread(out + o, 1, (size_t)(out_sz - 1 - o), fp);
        if (n == 0) break;
        o += (int)n;
    }
    int rc = pclose(fp);
    out[o] = '\0';
    return (rc == 0 && o > 0) ? 0 : -1;
}

static void weather_load_override(void)
{
    g_weather_override_lat = 0.0;
    g_weather_override_lon = 0.0;
    g_weather_override_city[0] = '\0';
    FILE *fp = fopen("/var/upgrade/clock/weather_location.txt", "r");
    if (!fp) return;
    char line[160] = {0};
    if (!fgets(line, sizeof(line), fp)) { fclose(fp); return; }
    fclose(fp);
    double lat = 0, lon = 0;
    char city[48] = {0};
    if (sscanf(line, " %lf , %lf , %47[^\r\n]", &lat, &lon, city) >= 2) {
        if (lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180 && (lat != 0 || lon != 0)) {
            g_weather_override_lat = lat;
            g_weather_override_lon = lon;
            char *s = city;
            while (*s == ' ' || *s == '\t') s++;
            char *e = s + strlen(s);
            while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = '\0';
            snprintf(g_weather_override_city, sizeof(g_weather_override_city), "%s", s);
        }
    }
}

static void weather_cache_save(const char *city, const char *cond, const char *temp,
                               const char *trange, const char *hum, int code)
{
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", WEATHER_CACHE_PATH);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp, "%s|%s|%s|%s|%s|%d\n",
            city ? city : "", cond ? cond : "", temp ? temp : "",
            trange ? trange : "", hum ? hum : "", code);
    fclose(fp);
    rename(tmp, WEATHER_CACHE_PATH);
}

static void weather_cache_load(void)
{
    FILE *fp = fopen(WEATHER_CACHE_PATH, "r");
    if (!fp) return;
    char buf[512] = {0};
    if (!fgets(buf, sizeof(buf), fp)) { fclose(fp); return; }
    fclose(fp);
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    char *fields[6];
    int nf = 0;
    char *cur = buf;
    while (nf < 6) {
        fields[nf++] = cur;
        char *bar = strchr(cur, '|');
        if (!bar) break;
        *bar = '\0';
        cur = bar + 1;
    }
    if (nf < 6 || !fields[0][0] || !fields[2][0]) return;
    int code = atoi(fields[5]);
    pthread_mutex_lock(&g_weather_mutex);
    snprintf(g_weather_city, sizeof(g_weather_city), "%s", fields[0]);
    snprintf(g_weather_cond, sizeof(g_weather_cond), "%s", fields[1]);
    snprintf(g_weather_temp, sizeof(g_weather_temp), "%s", fields[2]);
    snprintf(g_weather_temp_range, sizeof(g_weather_temp_range), "%s", fields[3]);
    snprintf(g_weather_hum, sizeof(g_weather_hum), "%s", fields[4]);
    g_weather_code = code;
    g_weather_valid = 1;
    pthread_mutex_unlock(&g_weather_mutex);
    g_weather_failed = 0;
    log_msg("weather cache loaded: %s %s %s", fields[0], fields[1], fields[2]);
}

static int weather_fetch_once(char *city, int city_sz, char *cond, int cond_sz, char *temp, int temp_sz, char *hum, int hum_sz, char *trange, int trange_sz, int *code_out)
{
    double lat = 0, lon = 0;
    char cbuf[64] = "", rbuf[64] = "";
    weather_load_override();
    if (g_weather_override_lat != 0.0 || g_weather_override_lon != 0.0) {
        lat = g_weather_override_lat;
        lon = g_weather_override_lon;
        snprintf(cbuf, sizeof(cbuf), "%s", g_weather_override_city[0] ? g_weather_override_city : "当前位置");
    } else {
        char loc[1024];
        int geo_ok = 0;
        if (wx_http_get("ip-api.com", "/json/?lang=zh-CN&fields=status,country,regionName,city,lat,lon", loc, sizeof(loc)) == 0 &&
            strstr(loc, "\"status\":\"success\"") &&
            wx_json_num(loc, "lat", &lat) == 0 && wx_json_num(loc, "lon", &lon) == 0) {
            wx_json_str(loc, "city", cbuf, sizeof(cbuf));
            wx_json_str(loc, "regionName", rbuf, sizeof(rbuf));
            geo_ok = 1;
        }
        if (!geo_ok) {
            /* ip-api 偶发/被网络策略拦截时回退到 ipwho.is */
            memset(loc, 0, sizeof(loc));
            cbuf[0] = rbuf[0] = '\0';
            lat = lon = 0;
            if (wx_http_get("ipwho.is", "/?lang=zh-CN", loc, sizeof(loc)) == 0 &&
                strstr(loc, "\"success\":true") &&
                wx_json_num(loc, "latitude", &lat) == 0 && wx_json_num(loc, "longitude", &lon) == 0) {
                wx_json_str(loc, "city", cbuf, sizeof(cbuf));
                wx_json_str(loc, "region", rbuf, sizeof(rbuf));
                geo_ok = 1;
            }
        }
        if (!geo_ok) return -1;
        if (!cbuf[0]) snprintf(cbuf, sizeof(cbuf), "%s", rbuf[0] ? rbuf : "当前位置");
    }
    char wpath[420];
    snprintf(wpath, sizeof(wpath),
             "/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,relative_humidity_2m,weather_code&daily=temperature_2m_max,temperature_2m_min&forecast_days=1&timezone=auto",
             lat, lon);
    char wx[3072];
    if (wx_http_get("api.open-meteo.com", wpath, wx, sizeof(wx)) != 0) return -1;
    const char *cur = strstr(wx, "\"current\"");
    if (!cur) cur = wx;
    double t = 0, h = 0, code = 0;
    if (wx_json_num(cur, "temperature_2m", &t) != 0) return -1;
    wx_json_num(cur, "relative_humidity_2m", &h);
    wx_json_num(cur, "weather_code", &code);
    int ic = (int)(code + 0.5);
    const char *cn = "多云";
    if (ic == 0) cn = "晴";
    else if (ic == 1) cn = "晴间多云";
    else if (ic == 2) cn = "多云";
    else if (ic == 3) cn = "阴";
    else if (ic == 45 || ic == 48) cn = "雾";
    else if (ic >= 51 && ic <= 57) cn = "毛毛雨";
    else if (ic >= 61 && ic <= 67) cn = "雨";
    else if (ic >= 71 && ic <= 77) cn = "雪";
    else if (ic >= 80 && ic <= 82) cn = "阵雨";
    else if (ic >= 85 && ic <= 86) cn = "阵雪";
    else if (ic >= 95) cn = "雷雨";
    snprintf(city, (size_t)city_sz, "%s", cbuf);
    snprintf(cond, (size_t)cond_sz, "%s", cn);
    snprintf(temp, (size_t)temp_sz, "%d℃", (int)lround(t));
    if (trange && trange_sz > 0) {
        double tmax = 0, tmin = 0;
        if (wx_json_arr_num(wx, "temperature_2m_max", &tmax) == 0 &&
            wx_json_arr_num(wx, "temperature_2m_min", &tmin) == 0) {
            int lo = (int)lround(tmin), hi = (int)lround(tmax);
            if (lo > hi) { int tt = lo; lo = hi; hi = tt; }
            snprintf(trange, (size_t)trange_sz, "%d~%d℃", lo, hi);
        } else {
            snprintf(trange, (size_t)trange_sz, "%s", temp);
        }
    }
    if (h > 0) snprintf(hum, (size_t)hum_sz, "%d%%", (int)lround(h));
    else hum[0] = '\0';
    if (code_out) *code_out = ic;
    return 0;
}

static void *weather_thread(void *arg)
{
    (void)arg;
    int fail_count = 0;
    while (!g_stop) {
        if (g_sleep_active || g_state == ST_SCREEN_OFF) {
            sleep(30);
            continue;
        }
        char city[48], cond[32], temp[24], hum[16], trange[24];
        int code = -1;
        int ok = (weather_fetch_once(city, sizeof(city), cond, sizeof(cond), temp, sizeof(temp), hum, sizeof(hum), trange, sizeof(trange), &code) == 0);
        if (ok) {
            fail_count = 0;
            pthread_mutex_lock(&g_weather_mutex);
            snprintf(g_weather_city, sizeof(g_weather_city), "%s", city);
            snprintf(g_weather_cond, sizeof(g_weather_cond), "%s", cond);
            snprintf(g_weather_temp, sizeof(g_weather_temp), "%s", temp);
            snprintf(g_weather_temp_range, sizeof(g_weather_temp_range), "%s", trange);
            snprintf(g_weather_hum, sizeof(g_weather_hum), "%s", hum);
            g_weather_code = code;
            g_weather_valid = 1;
            pthread_mutex_unlock(&g_weather_mutex);
            g_weather_failed = 0;
            weather_cache_save(city, cond, temp, trange, hum, code);
            g_weather_update_pending = 1;
            log_msg("weather updated: %s %s %s range=%s hum=%s code=%d", city, cond, temp, trange, hum, code);
        } else {
            fail_count++;
            int wait_fail = fail_count <= 2 ? 15 : (fail_count <= 4 ? 30 : 120);
            int had_valid = 0;
            pthread_mutex_lock(&g_weather_mutex);
            had_valid = g_weather_valid;
            pthread_mutex_unlock(&g_weather_mutex);
            if (!had_valid) {
                g_weather_failed = 1;
                g_weather_update_pending = 1;
            }
            log_msg("weather fetch failed (#%d), retry in %ds", fail_count, wait_fail);
        }
        int wait_s = ok ? 1800 : (fail_count <= 2 ? 15 : (fail_count <= 4 ? 30 : 120));
        sleep((unsigned int)wait_s);
    }
    return NULL;
}

static void home_weather_start(void)
{
    if (g_weather_started) return;
    g_weather_started = 1;
    weather_cache_load();
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, weather_thread, NULL) != 0)
        log_msg("weather thread create failed");
    pthread_attr_destroy(&attr);
}

static void home_draw_weather_icon(int cx, int cy, int code)
{
    uint16_t sun = RGB565(255, 205, 80);
    uint16_t sun2 = RGB565(255, 235, 165);
    uint16_t cloud = RGB565(255, 255, 255);
    if (code == 0 || code == 1) {
        home_fill_circle_aa(cx, cy, 7.5f, sun);
        home_fill_circle_aa(cx, cy, 5.0f, sun2);
        for (int i = 0; i < 8; i++) {
            int dx = (int)(cosf(i * 0.785398f) * 10.5f);
            int dy = (int)(sinf(i * 0.785398f) * 10.5f);
            home_fill_circle_aa(cx + dx, cy + dy, 1.4f, sun);
        }
    } else {
        home_fill_circle_aa(cx - 6, cy + 3, 6.0f, cloud);
        home_fill_circle_aa(cx, cy - 1, 8.0f, cloud);
        home_fill_circle_aa(cx + 7, cy + 3, 6.0f, cloud);
        home_fill_round_aa(cx - 9, cy + 2, 20, 8, 4, cloud);
        if (code >= 51) {
            for (int i = 0; i < 3; i++)
                home_fill_circle_aa(cx - 5 + i * 5, cy + 12, 1.4f, RGB565(84, 176, 246));
        }
    }
}

static void home_draw_mascot(int x, int y)
{
    /* 简洁圆润的云朵+小太阳装饰 */
    ui_fill_circle(x + 26, y + 24, 20, RGB565(255, 255, 255));
    ui_fill_circle(x + 50, y + 15, 25, RGB565(255, 255, 255));
    ui_fill_circle(x + 78, y + 25, 21, RGB565(255, 255, 255));
    ui_fill_round_rect(x + 20, y + 22, 74, 24, 12, RGB565(255, 255, 255));
    ui_fill_circle(x + 100, y + 6, 17, RGB565(255, 222, 120));
    ui_fill_circle(x + 100, y + 6, 11, RGB565(255, 239, 172));
}

typedef struct {
    const char *label;
    int icon;
    uint16_t top;
    uint16_t bot;
    const char *plugin;   /* 非空：需对应内置/已安装插件存在才显示 */
    int hidden;           /* 1=功能未开发完暂时隐藏，开发完成后改回0即可显示 */
} home_tile_t;

/* 第一页：当前可用功能；第二页：尚未开发/暂不可用功能（娱乐游戏入口按需求移除） */
static const home_tile_t g_home_tiles[2][8] = {
    {
        { "找小智", 0, RGB565(64, 184, 255), RGB565(30, 142, 242) },
        { "时钟", 7, RGB565(72, 196, 248), RGB565(28, 156, 226) },
        { "系统设置", 8, RGB565(132, 128, 255), RGB565(96, 86, 232) },
        { "文件", 9, RGB565(255, 206, 92), RGB565(248, 166, 40) },
        { "微聊", 10, RGB565(72, 212, 152), RGB565(28, 178, 114) },
        { "时钟设置", 13, RGB565(64, 206, 198), RGB565(26, 172, 178) },
        { "闹钟", 14, RGB565(84, 208, 142), RGB565(36, 176, 110) },
        { "一键休眠", 16, RGB565(255, 128, 160), RGB565(232, 72, 118) }
    },
    {
        { "百科", 1, RGB565(72, 206, 156), RGB565(30, 174, 126), NULL, 1 },
        { "计算器", 2, RGB565(255, 150, 190), RGB565(236, 88, 142), NULL, 0 },
        { "收音机", 3, RGB565(88, 194, 255), RGB565(40, 156, 240), "radio", 0 },
        { "画板", 4, RGB565(118, 146, 255), RGB565(86, 104, 238), NULL, 1 },
        { "便签", 5, RGB565(255, 206, 86), RGB565(246, 168, 46), NULL, 1 },
        { "伙伴", 6, RGB565(255, 166, 96), RGB565(248, 124, 62), NULL, 1 },
        { "音乐", 17, RGB565(255, 176, 84), RGB565(232, 104, 72), "music", 0 },
        { "通话", 11, RGB565(92, 176, 255), RGB565(48, 140, 240), NULL, 1 }
    }
};

static int home_plugin_installed(const char *plugin)
{
    if (!plugin || !plugin[0]) return 1;
    char path[160];
    snprintf(path, sizeof(path), "/var/upgrade/plugins/xwplug-%s", plugin);
    if (access(path, X_OK) != 0) return 0;
    /* 插件页手动停用标记存在时，桌面入口一并隐藏 */
    snprintf(path, sizeof(path), "/var/upgrade/plugins/%s.disabled", plugin);
    if (access(path, F_OK) == 0) return 0;
    return 1;
}

static const home_tile_t *home_tile_lookup(int icon)
{
    for (int pg = 0; pg < 2; pg++) {
        for (int i = 0; i < 8; i++) {
            if (g_home_tiles[pg][i].label[0] && g_home_tiles[pg][i].icon == icon)
                return &g_home_tiles[pg][i];
        }
    }
    return NULL;
}

static int home_icon_default_page(int icon)
{
    for (int pg = 0; pg < 2; pg++) {
        for (int i = 0; i < 8; i++) {
            if (g_home_tiles[pg][i].label[0] && g_home_tiles[pg][i].icon == icon)
                return pg;
        }
    }
    return -1;
}

static int home_order_has(int pg, int icon)
{
    for (int i = 0; i < g_home_order_n[pg]; i++)
        if (g_home_order[pg][i] == icon) return 1;
    return 0;
}

static void home_order_append(int pg, int icon)
{
    if (pg < 0 || pg > 1) return;
    if (g_home_order_n[pg] >= 16) return;
    if (home_order_has(0, icon) || home_order_has(1, icon)) return;
    g_home_order[pg][g_home_order_n[pg]++] = icon;
}

static int home_order_remove(int pg, int icon)
{
    for (int i = 0; i < g_home_order_n[pg]; i++) {
        if (g_home_order[pg][i] == icon) {
            for (int k = i; k + 1 < g_home_order_n[pg]; k++)
                g_home_order[pg][k] = g_home_order[pg][k + 1];
            g_home_order_n[pg]--;
            return 1;
        }
    }
    return 0;
}

static int home_visible_icons_all(int page, int out_icons[16]);
static void home_order_save(void);

static void home_order_load(void)
{
    for (int pg = 0; pg < 2; pg++) {
        g_home_order_n[pg] = 0;
        for (int i = 0; i < 8; i++) {
            if (g_home_tiles[pg][i].label[0] && g_home_tiles[pg][i].icon >= 0)
                g_home_order[pg][g_home_order_n[pg]++] = g_home_tiles[pg][i].icon;
        }
    }
    FILE *f = fopen(HOME_ORDER_PATH, "r");
    if (f) {
        char line[320];
        int loaded[2][16], loaded_n[2] = { 0, 0 };
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p != '0' && *p != '1') continue;
            int pg = *p - '0';
            p++;
            while (*p && loaded_n[pg] < 16) {
                if (*p == ',') { p++; continue; }
                if (*p >= '0' && *p <= '9') {
                    int v = 0;
                    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
                    if (home_tile_lookup(v) != NULL) {
                        int seen = 0;
                        for (int p2 = 0; p2 < 2; p2++)
                            for (int k = 0; k < loaded_n[p2]; k++) if (loaded[p2][k] == v) seen = 1;
                        if (!seen) loaded[pg][loaded_n[pg]++] = v;
                    }
                } else break;
            }
        }
        fclose(f);
        if (loaded_n[0] + loaded_n[1] > 0) {
            for (int pg = 0; pg < 2; pg++) {
                g_home_order_n[pg] = 0;
                for (int i = 0; i < 8; i++) {
                    if (g_home_tiles[pg][i].label[0] && g_home_tiles[pg][i].icon >= 0)
                        g_home_order[pg][g_home_order_n[pg]++] = g_home_tiles[pg][i].icon;
                }
            }
            /* 用保存的顺序覆盖，并把未出现的默认入口补回原页 */
            for (int pg = 0; pg < 2; pg++) g_home_order_n[pg] = 0;
            for (int pg = 0; pg < 2; pg++) {
                for (int k = 0; k < loaded_n[pg] && g_home_order_n[pg] < 16; k++)
                    g_home_order[pg][g_home_order_n[pg]++] = loaded[pg][k];
            }
            for (int pg = 0; pg < 2; pg++) {
                for (int i = 0; i < 8; i++) {
                    int icon = g_home_tiles[pg][i].icon;
                    if (!g_home_tiles[pg][i].label[0] || icon < 0) continue;
                    if (!home_order_has(0, icon) && !home_order_has(1, icon))
                        home_order_append(pg, icon);
                }
            }
        }
    }
    g_home_order_loaded = 1;
    /* 载入后自动修正每页超过 8 个可见入口的旧顺序，把溢出项补到另一页，避免入口消失 */
    {
        int fixed = 0;
        for (int guard = 0; guard < 16; guard++) {
            int moved = 0;
            for (int pg = 0; pg < 2 && !moved; pg++) {
                int all[16];
                int vn = home_visible_icons_all(pg, all);
                if (vn <= 8) continue;
                int overflow_icon = all[vn - 1];
                home_order_remove(pg, overflow_icon);
                home_order_append(pg ^ 1, overflow_icon);
                log_msg("home order rebalance: icon %d page %d -> %d", overflow_icon, pg, pg ^ 1);
                moved = 1;
                fixed = 1;
            }
            if (!moved) break;
        }
        if (fixed) home_order_save();
    }
    log_msg("home order loaded: page0=%d page1=%d", g_home_order_n[0], g_home_order_n[1]);
}

static void home_order_save(void)
{
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", HOME_ORDER_PATH);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        log_msg("home order save failed: open tmp");
        return;
    }
    for (int pg = 0; pg < 2; pg++) {
        fprintf(f, "%d", pg);
        for (int i = 0; i < g_home_order_n[pg]; i++) fprintf(f, ",%d", g_home_order[pg][i]);
        fputc('\n', f);
    }
    fclose(f);
    if (rename(tmp, HOME_ORDER_PATH) != 0) {
        unlink(tmp);
        log_msg("home order save failed: rename");
        return;
    }
    log_msg("home order saved: page0=%d page1=%d", g_home_order_n[0], g_home_order_n[1]);
}

/* 当前页全部可见图标（最多 16 个，用于溢出检测与重新平衡） */
static int home_visible_icons_all(int page, int out_icons[16])
{
    int n = 0;
    page &= 1;
    if (!g_home_order_loaded) home_order_load();
    for (int k = 0; k < g_home_order_n[page] && n < 16; k++) {
        int icon = g_home_order[page][k];
        const home_tile_t *t = home_tile_lookup(icon);
        if (!t || !t->label[0] || t->icon < 0 || t->hidden) continue;
        if (!home_plugin_installed(t->plugin)) continue;
        out_icons[n++] = icon;
    }
    return n;
}

/* 输出当前页前 8 个可见图标的 icon 编号（页面只显示 4×2 个位置） */
static int home_visible_tiles(int page, int out_icons[8])
{
    int all[16];
    int n = home_visible_icons_all(page, all);
    if (n > 8) n = 8;
    for (int i = 0; i < n; i++) out_icons[i] = all[i];
    return n;
}

static int home_slot_from_xy(int tx, int ty)
{
    static const int cols[4] = { 127, 309, 491, 673 };
    static const int rows[2] = { 162, 328 };
    int col = -1, row = -1;
    for (int c = 0; c < 4; c++)
        if (tx >= cols[c] - 58 && tx <= cols[c] + 58) col = c;
    for (int r = 0; r < 2; r++)
        if (ty >= rows[r] - 62 && ty <= rows[r] + 88) row = r;
    if (col < 0 || row < 0) return -1;
    int idx = row * 4 + col;
    int vis[8];
    int vn = home_visible_tiles(g_home_page, vis);
    if (idx < 0 || idx >= vn) return -1;
    return idx;
}

static int home_drag_cell_from_xy(int tx, int ty)
{
    static const int cols[4] = { 127, 309, 491, 673 };
    static const int rows[2] = { 162, 328 };
    int col = -1, row = -1;
    for (int c = 0; c < 4; c++)
        if (tx >= cols[c] - 66 && tx <= cols[c] + 66) col = c;
    for (int r = 0; r < 2; r++)
        if (ty >= rows[r] - 70 && ty <= rows[r] + 96) row = r;
    if (col < 0 || row < 0) return -1;
    return row * 4 + col;
}

/* 把 icon 从 src_page 移到 dst_page 的 dst_slot（按可见位置插入，目标页超过 8 个时溢出项挤到另一页） */
static void home_move_icon(int src_page, int icon, int dst_page, int dst_slot)
{
    if (!home_order_remove(src_page, icon)) return;
    int vis[8];
    int vn = home_visible_tiles(dst_page, vis);
    if (dst_slot < 0) dst_slot = vn;
    if (dst_slot > vn) dst_slot = vn;
    int insert_idx = g_home_order_n[dst_page];
    if (dst_slot < vn) {
        int target_icon = vis[dst_slot];
        for (int i = 0; i < g_home_order_n[dst_page]; i++) {
            if (g_home_order[dst_page][i] == target_icon) { insert_idx = i; break; }
        }
    }
    if (g_home_order_n[dst_page] >= 16) {
        /* 极端情况：目标页已满 16 个令牌，放回源页末尾 */
        home_order_append(src_page, icon);
        return;
    }
    for (int k = g_home_order_n[dst_page]; k > insert_idx; k--)
        g_home_order[dst_page][k] = g_home_order[dst_page][k - 1];
    g_home_order[dst_page][insert_idx] = icon;
    g_home_order_n[dst_page]++;

    /* 每页最多显示 8 个；超出时把末尾可见图标顺延到另一页末尾（两页都检查，避免任何图标消失） */
    for (int guard = 0; guard < 16; guard++) {
        int moved = 0;
        for (int pg = 0; pg < 2 && !moved; pg++) {
            int all[16];
            int vn2 = home_visible_icons_all(pg, all);
            if (vn2 <= 8) continue;
            int overflow_icon = all[vn2 - 1];
            home_order_remove(pg, overflow_icon);
            home_order_append(pg ^ 1, overflow_icon);
            log_msg("home page overflow: icon %d page %d -> %d", overflow_icon, pg, pg ^ 1);
            moved = 1;
        }
        if (!moved) break;
    }
    log_msg("home move icon=%d page %d -> %d slot=%d", icon, src_page, dst_page, dst_slot);
    home_order_save();
}

static void home_drag_reset(void)
{
    g_home_drag_active = 0;
    g_home_drag_src_page = -1;
    g_home_drag_src_slot = -1;
    g_home_drag_src_icon = -1;
    g_home_drag_dst = -1;
    g_home_drag_edge_dir = 0;
    g_home_drag_edge_ms = 0;
    g_home_drag_edge_cooldown_ms = 0;
    g_home_press_pending = 0;
    g_home_press_slot = -1;
}

static void home_drag_tick(uint64_t now)
{
    int pressed = (g_touch_down || g_abs_active);
    if (!pressed) {
        if (g_home_drag_active) {
            int dst_page = g_home_page & 1;
            if (g_home_drag_src_icon >= 0 && g_home_drag_dst >= 0) {
                if (!(g_home_drag_src_page == dst_page && g_home_drag_dst == g_home_drag_src_slot))
                    home_move_icon(g_home_drag_src_page, g_home_drag_src_icon, dst_page, g_home_drag_dst);
            }
            log_msg("home drag end icon=%d src_page=%d dst_page=%d dst_slot=%d",
                    g_home_drag_src_icon, g_home_drag_src_page, dst_page, g_home_drag_dst);
            home_drag_reset();
            g_tap_pending = 0;
            g_abs_tap_ready = 0;
            g_home_swipe_dir = 0;
            g_home_swipe_vert = 0;
            g_home_guard_ms = now + 260;
            render_home_ui();
        } else {
            g_home_press_pending = 0;
            g_home_press_slot = -1;
        }
        return;
    }
    if (g_home_drag_active) {
        g_home_last_activity_ms = now;
        /* 拖到屏幕左右边缘停留约 0.55s 自动翻页，继续拖动（跨页拖动） */
        int edge = 0;
        if (g_touch_x <= 26 && g_touch_y > 78) edge = -1;
        else if (g_touch_x >= LS_W - 27 && g_touch_y > 78) edge = 1;
        if (edge != 0 && now >= g_home_drag_edge_cooldown_ms &&
            ((edge < 0 && g_home_page > 0) || (edge > 0 && g_home_page < 1))) {
            if (g_home_drag_edge_dir != edge) {
                g_home_drag_edge_dir = edge;
                g_home_drag_edge_ms = now;
            } else if (now - g_home_drag_edge_ms >= 550) {
                g_home_page += edge;
                g_home_drag_edge_dir = 0;
                g_home_drag_edge_ms = 0;
                g_home_drag_edge_cooldown_ms = now + 750;
                g_home_drag_dst = -1;
                g_home_drag_last_render_ms = 0;
                log_msg("home drag edge flip -> page=%d", g_home_page);
                render_home_ui();
                return;
            }
        } else {
            g_home_drag_edge_dir = 0;
            g_home_drag_edge_ms = 0;
        }
        int cell = home_drag_cell_from_xy(g_touch_x, g_touch_y);
        int dst = (cell >= 0) ? cell : g_home_drag_dst;
        if (dst != g_home_drag_dst || now - g_home_drag_last_render_ms >= 80) {
            g_home_drag_dst = dst;
            g_home_drag_last_render_ms = now;
            render_home_ui();
        }
        return;
    }
    if (g_home_press_pending) {
        if (abs(g_touch_x - g_home_press_x) > 44 || abs(g_touch_y - g_home_press_y) > 44) {
            g_home_press_pending = 0;
            g_home_press_slot = -1;
            return;
        }
        if (now - g_home_press_ms >= 380) {
            int slot = home_slot_from_xy(g_home_press_x, g_home_press_y);
            int vis[8];
            int vn = home_visible_tiles(g_home_page, vis);
            if (slot < 0 || slot != g_home_press_slot || slot >= vn) {
                g_home_press_pending = 0;
                g_home_press_slot = -1;
                return;
            }
            g_home_drag_active = 1;
            g_home_drag_src_page = g_home_page & 1;
            g_home_drag_src_slot = slot;
            g_home_drag_src_icon = vis[slot];
            g_home_drag_dst = slot;
            g_home_drag_edge_dir = 0;
            g_home_drag_edge_ms = 0;
            g_home_drag_edge_cooldown_ms = 0;
            g_home_drag_last_render_ms = now;
            g_home_press_pending = 0;
            g_tap_pending = 0;
            g_abs_tap_ready = 0;
            g_home_swipe_dir = 0;
            g_home_swipe_vert = 0;
            log_msg("home drag start page=%d slot=%d icon=%d x=%d y=%d",
                    g_home_drag_src_page, slot, g_home_drag_src_icon, g_touch_x, g_touch_y);
            render_home_ui();
        }
        return;
    }
    if (g_abs_active) {
        int slot = home_slot_from_xy(g_touch_x, g_touch_y);
        if (slot >= 0) {
            g_home_press_pending = 1;
            g_home_press_slot = slot;
            g_home_press_ms = now;
            g_home_press_x = g_touch_x;
            g_home_press_y = g_touch_y;
        }
    }
}

static int xwplug_local_call(const char *plugin, const char *path, char *resp, int resp_sz)
{
    if (resp && resp_sz > 0) resp[0] = '\0';
    if (!plugin || !plugin[0]) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 300000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "/tmp/xwplug/%s.sock", plugin);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    char req[160];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.0\r\nHost: local\r\nContent-Length: 0\r\n\r\n", path);
    int ok = 0;
    if (n > 0 && write(fd, req, (size_t)n) == n) {
        ok = 1;
        if (resp && resp_sz > 0) {
            ssize_t rn = read(fd, resp, (size_t)(resp_sz - 1));
            if (rn > 0) resp[rn] = '\0';
            else resp[0] = '\0';
        }
    }
    close(fd);
    return ok ? 0 : -1;
}

/* 只刷新顶栏左侧的时间/天气区域：HOME 每秒走时不再整页重绘，避免滑动切页被卡住 */
static void render_home_clock_weather(void)
{
    if (!g_page) return;
    uint16_t c_ink = RGB565(34, 50, 84);
    uint16_t c_dim = RGB565(92, 104, 136);
    /* 背景渐变局部重绘（x=20..500 不覆盖右上装饰圆与电池/WiFi） */
    for (int y = 0; y < 84; y++) {
        int r = 228 + (244 - 228) * y / (LS_H - 1);
        int g = 232 + (238 - 232) * y / (LS_H - 1);
        ui_fill_rect(20, y, 480, 1, RGB565(r, g, 250));
    }
    time_t tt = time(NULL);
    time_t local = (time_t)((long long)tt + (long long)g_cfg.utc_offset * 3600);
    struct tm tmv;
    gmtime_r(&local, &tmv);
    char timebuf[16];
    snprintf(timebuf, sizeof(timebuf), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    ui_draw_text_centered(400, 19, timebuf, 34, c_ink);

    char city[48] = "", cond[32] = "", temp[24] = "", hum[16] = "";
    int wvalid = 0, wcode = -1;
    pthread_mutex_lock(&g_weather_mutex);
    wvalid = g_weather_valid;
    wcode = g_weather_code;
    if (wvalid) {
        snprintf(city, sizeof(city), "%s", g_weather_city);
        snprintf(cond, sizeof(cond), "%s", g_weather_cond);
        snprintf(temp, sizeof(temp), "%s", g_weather_temp);
        snprintf(hum, sizeof(hum), "%s", g_weather_hum);
    }
    pthread_mutex_unlock(&g_weather_mutex);
    home_draw_weather_icon(64, 36, wcode);
    if (wvalid) {
        char wline[128];
        if (hum[0]) snprintf(wline, sizeof(wline), "%s  %s %s  湿度%s", city, cond, temp, hum);
        else snprintf(wline, sizeof(wline), "%s  %s %s", city, cond, temp);
        ui_draw_text(86, 26, wline, 16, c_ink);
    } else if (g_weather_failed) {
        ui_draw_text(86, 26, "天气暂不可用", 16, c_dim);
    } else {
        ui_draw_text(86, 26, "正在获取天气…", 16, c_dim);
    }
}

static void render_home_time_only(void)
{
    if (!g_fb) return;
    int page = (g_clock_front >= 0) ? g_clock_front : 0;
    fb_select_page(page);
    render_home_clock_weather();
    g_home_last_tick_ms = mono_ms();
}

static void render_home_page(void)
{
    if (!g_page) return;
    /* 柔和淡紫蓝渐变背景 */
    for (int y = 0; y < LS_H; y++) {
        int r = 228 + (244 - 228) * y / (LS_H - 1);
        int g = 232 + (238 - 232) * y / (LS_H - 1);
        int b = 250;
        ui_fill_rect(0, y, LS_W, 1, RGB565(r, g, b));
    }
    ui_fill_circle(74, 438, 150, RGB565(222, 236, 252));
    ui_fill_circle(730, 436, 150, RGB565(232, 238, 252));
    ui_fill_circle(570, 46, 70, RGB565(238, 232, 250));

    uint16_t c_ink = RGB565(34, 50, 84);
    uint16_t c_dim = RGB565(92, 104, 136);

    render_home_clock_weather();

    /* 右上状态栏：WiFi + 电池 + 电量，统一高度与字号 */
    int wifi = read_wifi_connected();
    int charging = 0;
    int pct = read_battery_pct(&charging);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    g_home_render_charging = charging;
    uint16_t c_icon = RGB565(44, 66, 104);
    home_draw_wifi(608, 35, wifi, wifi ? RGB565(32, 130, 224) : RGB565(142, 152, 174));
    int bx = 640, by = 26, bw = 44, bh = 20;
    home_fill_round_aa(bx, by, bw, bh, 6, c_icon);
    home_fill_round_aa(bx + 2, by + 2, bw - 4, bh - 4, 4, RGB565(255, 255, 255));
    home_fill_round_aa(bx + bw, by + 5, 4, 10, 2, c_icon);
    int fillw = (bw - 8) * pct / 100;
    if (fillw < 2) fillw = 2;
    int ca = charging ? charge_anim_level() : 0;
    uint16_t fill_col;
    if (charging)
        fill_col = charge_mix565(RGB565(26, 122, 88), RGB565(64, 214, 152), ca);
    else
        fill_col = (pct <= 20) ? RGB565(246, 110, 100) : RGB565(64, 196, 142);
    home_fill_round_aa(bx + 4, by + 4, fillw, bh - 8, 3, fill_col);
    if (charging) {
        /* 桌面电池充电闪电：明暗呼吸闪烁 */
        uint16_t bolt_col = charge_mix565(RGB565(196, 118, 16), RGB565(255, 206, 64), ca);
        int cx = bx + bw / 2, btop = by + 3, bbot = by + bh - 3;
        c_line(cx + 3, btop, cx - 3, btop + 7, 2, bolt_col, 255);
        c_line(cx - 3, btop + 7, cx + 3, btop + 7, 2, bolt_col, 255);
        c_line(cx + 3, btop + 7, cx - 2, bbot, 2, bolt_col, 255);
    }
    char btxt[32];
    snprintf(btxt, sizeof(btxt), "%d%%", pct);
    ui_draw_text(692, 26, btxt, 16, c_ink);

    static const int cols[4] = { 127, 309, 491, 673 };
    static const int rows[2] = { 162, 328 };

    int vis[8];
    int vn = home_visible_tiles(g_home_page, vis);
    for (int i = 0; i < vn; i++) {
        const home_tile_t *t = home_tile_lookup(vis[i]);
        if (!t) continue;
        int cx = cols[i % 4], cy = rows[i / 4];
        home_draw_tile(cx, cy, t->label, t->icon, t->top, t->bot);
    }

    /* 页码指示点 */
    for (int i = 0; i < 2; i++) {
        int dx = 400 + (i == 0 ? -14 : 14);
        if (i == g_home_page)
            home_fill_round_aa(dx - 10, 452, 20, 8, 4, RGB565(64, 136, 244));
        else
            home_fill_circle_aa(dx, 456, 4.0f, RGB565(188, 196, 222));
    }

    if (g_home_drag_active) {
        /* 拖动排序：目标格四角高亮 + 跟随手指的浮动图标 + 底部提示 */
        static const int dcols[4] = { 127, 309, 491, 673 };
        static const int drows[2] = { 162, 328 };
        if (g_home_drag_dst >= 0 && g_home_drag_dst < 8) {
            int tcx = dcols[g_home_drag_dst % 4], tcy = drows[g_home_drag_dst / 4];
            uint16_t hc = RGB565(64, 136, 244);
            int x0 = tcx - 62, y0 = tcy - 62, x1 = tcx + 62, y1 = tcy + 62;
            for (int k = 0; k < 20; k++) {
                ui_fill_rect(x0, y0 + k, 5, 1, hc);
                ui_fill_rect(x0 + k, y0, 1, 5, hc);
                ui_fill_rect(x1 - 5, y1 - k, 5, 1, hc);
                ui_fill_rect(x1 - k, y1 - 5, 1, 5, hc);
                ui_fill_rect(x0, y1 - k, 5, 1, hc);
                ui_fill_rect(x0 + k, y1 - 5, 1, 5, hc);
                ui_fill_rect(x1 - 5, y0 + k, 5, 1, hc);
                ui_fill_rect(x1 - k, y0, 1, 5, hc);
            }
        }
        const home_tile_t *dt = home_tile_lookup(g_home_drag_src_icon);
        if (dt) {
            int fx = g_touch_x, fy = g_touch_y - 26;
            if (fx < 70) fx = 70;
            if (fx > LS_W - 70) fx = LS_W - 70;
            if (fy < 72) fy = 72;
            if (fy > LS_H - 96) fy = LS_H - 96;
            home_draw_tile(fx, fy, dt->label, dt->icon, dt->top, dt->bot);
        }
        int tw = 360;
        int bx = 400 - tw / 2, by = 430;
        home_fill_round_aa(bx, by, tw, 28, 14, RGB565(140, 170, 230));
        home_fill_round_aa(bx + 2, by + 2, tw - 4, 24, 12, RGB565(255, 255, 255));
        ui_draw_text_centered(400, ui_text_top_center(by, 28, 14), "拖到边缘停留可翻页 · 松手保存", 14, RGB565(38, 64, 112));
    }
    if (g_home_msg[0] && mono_ms() < g_home_msg_until_ms) {
        int mw = ui_text_width(g_home_msg, 16);
        int bx2 = 400 - mw / 2 - 18;
        if (bx2 < 20) bx2 = 20;
        home_fill_round_aa(bx2, 416, mw + 36, 32, 16, RGB565(140, 170, 230));
        home_fill_round_aa(bx2 + 2, 418, mw + 32, 28, 14, RGB565(255, 255, 255));
        ui_draw_text(bx2 + 18, ui_text_top_center(416, 32, 16), g_home_msg, 16, RGB565(38, 64, 112));
    }
}

static void render_home_ui(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) {
        int back = g_clock_front ^ 1;
        fb_select_page(back);
        render_home_page();
        fb_write_pan_page(back);
        g_clock_front = back;
    } else {
        fb_select_page(0);
        render_home_page();
        memcpy((uint8_t *)g_fb + PAGE_BYTES, g_fb, PAGE_BYTES);
    }
    g_home_last_tick_ms = mono_ms();
}

static int enter_home(const char *reason)
{
    if (!home_enabled()) return -1;
    if (g_state == ST_HOME) { render_home_ui(); return 0; }
    int from_screen_off = (g_state == ST_SCREEN_OFF);
    if (g_state == ST_NORMAL || g_state == ST_SCREEN_OFF) {
        if (fb_open() != 0) return -1;
        /* HOME overlays launcher; launcher redraws on resume, avoid keeping 1.5MB fb backup */
        fb_backup_free();
        int pid = find_pid_by_comm("launcher");
        if (pid <= 0) { fb_backup_free(); return -1; }
        int alt_launcher = launcher_alt_mode();
        int64_t wd = launcher_watchdog_remaining_ms(pid, "launcher");
        if (!alt_launcher && wd >= 0 && wd < 12000) { fb_backup_free(); return -2; }
        grab_inputs(1);
        int dummy = 0;
        drain_inputs(&dummy);
        if (dummy && !from_screen_off) {
            drain_inputs(&dummy);
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        if (from_screen_off) {
            drain_inputs(&dummy);
            g_tap_pending = 0; g_key_input = 0; g_last_key_code = 0;
            g_abs_tap_armed = 0; g_abs_tap_ready = 0; g_abs_active = 0; g_abs_fired = 0;
            g_abs_have_xy = 0; g_abs_have_x = 0; g_abs_have_y = 0; g_touch_down = 0;
        }
        if (!alt_launcher) {
            if (kill(pid, SIGSTOP) != 0) {
                log_msg("home: SIGSTOP launcher(%d) failed: %s", pid, strerror(errno));
                grab_inputs(0);
                fb_backup_free();
                return -1;
            }
            wait_launcher_stopped(pid, 200);
        } else {
            log_msg("home: alt launcher mode, keep launcher(%d) running", pid);
        }
        g_launcher_pid = pid;
        launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
        applist_watchdog_extend_all(60000);
        g_all_wd_refresh_ms = mono_ms();
        g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
        if (g_saved_brightness <= 0) g_saved_brightness = 400;
        g_clock_front = fb_read_pan_page();
        if (g_clock_front < 0) g_clock_front = 0;
        g_launcher_fb_page = g_clock_front;
    } else if (g_state == ST_CLOCK || g_state == ST_SETTINGS || g_state == ST_MESSAGE || g_state == ST_CHAT) {
        write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness > 0 ? g_saved_brightness : 400);
        write_sysfs_int(BL_POWER, 0);
        set_key_backlight(1);
    } else {
        return -1;
    }
    g_state = ST_HOME;
    g_home_last_activity_ms = mono_ms();
    g_home_guard_ms = mono_ms() + 250;
    g_home_msg[0] = '\0';
    g_home_msg_until_ms = 0;
    g_home_render_min = -1;
    g_home_render_date = -1;
    g_home_render_pct = -1;
    g_home_render_wifi = -1;
    g_home_render_sec = -1;
    g_home_page = 0;
    g_home_swipe_dir = 0;
    g_home_swipe_vert = 0;
    g_home_hold_until_ms = 0;
    g_home_fast_return = 0;
    g_tap_pending = 0;
    g_abs_tap_ready = 0;
    g_abs_tap_armed = 0;
    render_home_ui();
    power_state_update();
    write_sysfs_int(BL_BRIGHTNESS, power_effective_bright(g_saved_brightness > 0 ? g_saved_brightness : read_file_int(BL_BRIGHTNESS, 400)));
    write_sysfs_int(BL_POWER, 0);
    set_key_backlight(1);
    log_msg("enter HOME (%s): launcher pid=%d", reason ? reason : "?", g_launcher_pid);
    return 0;
}

static int home_manager_launch_app(const char *app)
{
    unsigned char pkt[0x450];
    memset(pkt, 0, sizeof(pkt));
    unsigned int *msg = (unsigned int *)(pkt + 0x48);
    msg[0] = 0x20; /* manager: launch app */
    strncpy((char *)(msg + 1), app, 0x400 - 1);
    *(unsigned int *)(pkt + 0x44c) = (unsigned int)getpid();
    mqd_t q = mq_open("/manager_mq", O_WRONLY | O_NONBLOCK);
    if (q == (mqd_t)-1) return -1;
    int r = mq_send(q, (const char *)pkt, sizeof(pkt), 0);
    mq_close(q);
    return r == 0 ? 0 : -1;
}

/* launcher 进程当前是否正在运行某个应用模块（setting.so/browser.so/wechat.so...）。
 * 官方应用退出回到桌面后，xclock 才重新进入自定义 HOME，避免盖住官方界面。 */
static int launcher_active_mod(char *out, int out_sz)
{
    if (out && out_sz > 0) out[0] = '\0';
    FILE *f = fopen(LAUNCHER_ACTIVE_FILE, "r");
    if (!f) return 0;
    char buf[96] = {0};
    if (fgets(buf, sizeof(buf), f)) {
        size_t n = strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
            buf[--n] = '\0';
    }
    fclose(f);
    if (out && out_sz > 0) snprintf(out, out_sz, "%s", buf);
    return buf[0] ? 1 : 0;
}

static int home_launcher_app_active(void)
{
    if (launcher_alt_mode() && access(LAUNCHER_CAP_FILE, F_OK) == 0)
        return launcher_active_mod(NULL, 0);
    int pid = find_pid_by_comm("launcher");
    if (pid <= 0) return 0;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    char line[512];
    int active = 0;
    while (fgets(line, sizeof(line), fp)) {
        char *p = strstr(line, "/usr/lib/");
        if (!p) continue;
        if (!strstr(p, ".so")) continue;
        char *base = strrchr(p, '/');
        base = base ? base + 1 : p;
        if (strncmp(base, "lib", 3) != 0) { active = 1; break; }
    }
    fclose(fp);
    return active;
}

/* 仅统计用户手工打开的原厂界面模块(setting/wechat/browser 等)，不含语音 wiki 场景。
 * wiki 可能在语音结束后仍驻留，不能因此阻止待机时钟。 */
static int home_launcher_official_active(void)
{
    if (launcher_alt_mode() && access(LAUNCHER_CAP_FILE, F_OK) == 0) {
        char mod[96];
        if (!launcher_active_mod(mod, sizeof(mod))) return 0;
        if (strncmp(mod, "wiki", 4) == 0) return 0;
        return 1;
    }
    int pid = find_pid_by_comm("launcher");
    if (pid <= 0) return 0;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    char line[512];
    int active = 0;
    while (fgets(line, sizeof(line), fp)) {
        char *p = strstr(line, "/usr/lib/");
        if (!p) continue;
        if (!strstr(p, ".so")) continue;
        char *base = strrchr(p, '/');
        base = base ? base + 1 : p;
        if (strncmp(base, "lib", 3) == 0) continue;
        if (strncmp(base, "wiki.so", 7) == 0) continue;
        active = 1; break;
    }
    fclose(fp);
    return active;
}

static void home_launch_official(const char *app)
{
    log_msg("home launch official app: %s", app);
    g_home_official_seen = 0;
    int alt_launch = launcher_alt_mode();
    if (!alt_launch) set_backlight_off();

    /* 记录自定义 HOME 画面，退出 HOME 后等 launcher 画出自己的桌面作为参考帧 */
    static uint16_t home_sig[XWAKE_SIG_N];
    static uint16_t desk_ref[XWAKE_SIG_N];
    static uint16_t cur_sig[XWAKE_SIG_N];
    int hp = fb_read_pan_page();
    if (hp < 0) hp = 0;
    int have_home = (xwake_sample_page(hp, home_sig, NULL, NULL) == 0);

    leave_home_to_launcher_ex(app, alt_launch ? 0 : 1);

    if (alt_launch) {
        /* 加载官方模块需要数百毫秒：期间继续抓住输入，避免用户以为没点上再次点击，
         * 把刚加载一半的 stock 应用误关掉（实测二次触摸会让 setting 立即退出）。 */
        grab_inputs(1);
        FILE *cf = fopen(LAUNCHER_ALT_CMD, "w");
        if (cf) {
            fprintf(cf, "%s\n", app);
            fclose(cf);
        } else {
            grab_inputs(0);
            log_msg("home launch official (alt): open cmd failed: %s", app);
            set_backlight_on();
            g_home_hold_until_ms = mono_ms() + 1200;
            return;
        }
        uint64_t t0 = mono_ms();
        int active = 0;
        for (int i = 0; i < 1200; i++) {
            if (home_launcher_app_active()) { active = 1; break; }
            msleep(5);
        }
        if (active) {
            g_home_official_seen = 1;
            /* stock 模块 dlopen/初始化约需 0.3~0.6s：短暂继续抓住输入，防止加载中误触关闭 */
            msleep(550);
            grab_inputs(0);
            int dummy = 0;
            drain_inputs(&dummy);
            g_home_hold_until_ms = mono_ms() + 150;
            log_msg("home launch official (alt) ready: %s load=%llums", app,
                    (unsigned long long)(mono_ms() - t0));
        } else {
            grab_inputs(0);
            log_msg("home launch official (alt) timeout loading app: %s", app);
            g_home_hold_until_ms = mono_ms() + 1500;
        }
        set_backlight_on();
        return;
    }

    uint64_t t0 = mono_ms();
    while (mono_ms() - t0 < 700) {
        msleep(20);
        int p = fb_read_pan_page();
        if (p < 0) p = 0;
        if (!have_home) break;
        if (xwake_sample_page(p, cur_sig, NULL, NULL) == 0 &&
            xwake_diff(cur_sig, home_sig, 10) >= XWAKE_SIG_N / 40)
            break;
    }
    msleep(60);
    int dp = fb_read_pan_page();
    if (dp < 0) dp = 0;
    int have_desk = (xwake_sample_page(dp, desk_ref, NULL, NULL) == 0);

    if (home_manager_launch_app(app) != 0)
        log_msg("home launch official app failed: %s", app);
    g_home_hold_until_ms = mono_ms() + 5000;
    g_home_fast_return = 1;
    int active = 0;
    for (int i = 0; i < 350; i++) {
        if (home_launcher_app_active()) { active = 1; break; }
        msleep(10);
    }
    if (active) {
        g_home_official_seen = 1;
        /* 等应用真正画出不同画面后再亮屏，避免 .so 已加载但仍是原版桌面时闪屏 */
        int painted = 0;
        if (have_desk) {
            for (int i = 0; i < 300; i++) {
                int p = fb_read_pan_page();
                if (p < 0) p = 0;
                if (xwake_sample_page(p, cur_sig, NULL, NULL) == 0 &&
                    xwake_diff(cur_sig, desk_ref, 10) >= XWAKE_SIG_N / 25) {
                    painted = 1;
                    break;
                }
                msleep(10);
            }
        }
        if (!painted)
            log_msg("home launch official app: UI frame wait%s (%s)",
                    have_desk ? " timeout" : " skipped", app);
        msleep(painted ? 180 : 450);
        g_home_hold_until_ms = mono_ms() + 150;
    } else {
        log_msg("home launch official app timeout waiting app module: %s", app);
        g_home_hold_until_ms = mono_ms() + 1500;
    }
    set_backlight_on();
}

/* ---------------- 开机自绘动画 + 联网提示音 ---------------- */
static int sair_voice_confirmed(uint64_t now, int sair_active)
{
    if (!sair_active) return 0;
    if (g_sim_wake) return 1;
    if (now < g_boot_quiet_until_ms) {
        uint64_t dur = (g_sair_active_since_ms && now > g_sair_active_since_ms)
                     ? now - g_sair_active_since_ms : 0;
        return dur >= 650;
    }
    return 1;
}

static void boot_anim_render(uint64_t now, int progress)
{
    if (!g_fb) return;
    int back = (g_boot_front >= 0) ? (g_boot_front ^ 1) : 0;
    fb_select_page(back);
    uint64_t el = (now >= g_boot_start_ms) ? (now - g_boot_start_ms) : 0;

    fill_vertical(RGB565(5, 11, 32), RGB565(7, 27, 46));

    for (int i = 0; i < 46; i++) {
        uint32_t s = 0x9e3779b9u * (uint32_t)(i + 1) + 0x13579bdfu;
        int x = (int)((s >> 16) % LS_W);
        s = s * 1664525u + 1013904223u;
        int y = 8 + (int)((s >> 16) % 360);
        int ph = ((int)(el / 55) + i * 13) & 63;
        int tw = isin_turn(ph);
        int a = 70 + (tw + 1000) * 150 / 2000;
        blend_ls_px(x, y, RGB565(190, 228, 255), a);
        if (a > 185) {
            blend_ls_px(x + 1, y, RGB565(190, 228, 255), a / 3);
            blend_ls_px(x - 1, y, RGB565(190, 228, 255), a / 3);
            blend_ls_px(x, y + 1, RGB565(190, 228, 255), a / 3);
            blend_ls_px(x, y - 1, RGB565(190, 228, 255), a / 3);
        }
    }
    draw_ribbon(398, 15, 2, (int)((el / 170) % 64), 7, RGB565(58, 168, 226), 38, 6, 1);

    int open = 255;
    if (el < 140) open = 0;
    else if (el < 640) {
        int t = (int)((el - 140) * 255 / 500);
        open = t * t * (3 * 255 - 2 * t) / (255 * 255);
    }
    if (el > 1900 && el < 2060) {
        int b = (int)((el - 1900) * 255 / 160);
        int tri = b < 128 ? b : 255 - b;
        open = open * tri / 128;
    }
    if (open < 0) open = 0;
    if (open > 255) open = 255;

    int look = isin_turn((int)((el / 480) & 63)) * 14 / 1000;
    int ey = 198, ew = 120, eh = 18 + 120 * open / 255;
    int cxl = 400 - 83 + look, cxr = 400 + 83 + look;
    int pulse = (isin_turn((int)((el / 260) & 63)) + 1000) / 2;
    uint16_t eye_col = rgb_mix565(RGB565(64, 196, 232), RGB565(142, 248, 255), 140 + pulse * 80 / 1000);

    ui_fill_round_rect(400 - 190, ey - 96, 380, 192, 78, RGB565(9, 26, 48));
    int er = eh > 70 ? 44 : eh / 2;
    if (er < 2) er = 2;
    ui_fill_round_rect(cxl - ew / 2, ey - eh / 2, ew, eh, er, eye_col);
    ui_fill_round_rect(cxr - ew / 2, ey - eh / 2, ew, eh, er, eye_col);
    if (open > 140) {
        int hy = ey - eh / 2 + 28;
        ui_fill_circle(cxl - 18, hy, 11, RGB565(228, 250, 255));
        ui_fill_circle(cxr - 18, hy, 11, RGB565(228, 250, 255));
        ui_fill_circle(cxl - 18, hy, 5, RGB565(255, 255, 255));
        ui_fill_circle(cxr - 18, hy, 5, RGB565(255, 255, 255));
    }
    ui_fill_circle(cxl - 64, ey + 50, 9, RGB565(74, 54, 96));
    ui_fill_circle(cxr + 64, ey + 50, 9, RGB565(74, 54, 96));

    ui_draw_text_centered(400, 316, "小智智伴", 28, RGB565(222, 242, 255));
    ui_draw_text_centered(400, 354, "正在启动", 15, RGB565(120, 162, 192));

    int bx = 300, by = 408, bw = 200, bh = 8;
    ui_fill_round_rect(bx, by, bw, bh, 4, RGB565(22, 48, 70));
    if (progress < 0) progress = 0;
    if (progress > 255) progress = 255;
    int pw = 16 + (bw - 16) * progress / 255;
    if (pw > bh) ui_fill_round_rect(bx, by, pw, bh, 4, RGB565(90, 220, 245));

    fb_write_pan_page(back);
    g_boot_front = back;
    g_clock_front = back;
}

static void boot_anim_begin(void)
{
    if (!home_enabled()) return;
    if (access(BOOT_ANIM_MARKER, F_OK) == 0) return;
    if (fb_open() != 0) return;
    fb_backup_free();
    g_boot_active = 1;
    g_boot_start_ms = mono_ms();
    g_boot_done_ms = 0;
    g_boot_last_frame_ms = g_boot_start_ms;
    g_boot_front = fb_read_pan_page();
    if (g_boot_front < 0) g_boot_front = 0;
    g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
    if (g_saved_brightness <= 0) g_saved_brightness = 400;
    write_sysfs_int(BL_BRIGHTNESS, power_effective_bright(g_saved_brightness));
    write_sysfs_int(BL_POWER, 0);
    set_key_backlight(1);
    g_clock_front = g_boot_front;
    boot_anim_render(g_boot_start_ms, 0);
    log_msg("boot animation start");
}

static void boot_anim_tick(uint64_t now)
{
    if (!g_boot_active) return;
    uint64_t el = now >= g_boot_start_ms ? now - g_boot_start_ms : 0;
    int lpid = find_pid_by_comm("launcher");
    int launcher_ready = (lpid > 0 && launcher_alt_mode() && !home_launcher_app_active());
    int inputs_ready = (g_in_count >= 1);
    int wifi_up = read_wifi_connected();

    if (el >= BOOT_ANIM_HARD_MS) {
        g_boot_active = 0;
        int mfd = open(BOOT_ANIM_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (mfd >= 0) close(mfd);
        g_boot_done_ms = now;
        g_last_activity_ms = now;
        g_home_official_seen = 0;
        log_msg("boot animation timeout (%llums): launcher_ready=%d inputs=%d wifi=%d",
                (unsigned long long)el, launcher_ready, g_in_count, wifi_up);
        return;
    }

    int ready = (el >= BOOT_ANIM_MIN_MS && inputs_ready && launcher_ready &&
                 (wifi_up || el >= BOOT_ANIM_MAX_MS));
    int progress;
    if (el >= BOOT_ANIM_MIN_MS)
        progress = 210 + (int)((el - BOOT_ANIM_MIN_MS) * 40 / (BOOT_ANIM_MAX_MS - BOOT_ANIM_MIN_MS));
    else
        progress = (int)(el * 210 / BOOT_ANIM_MIN_MS);
    if (progress > 235) progress = 235;
    if (ready) progress = 255;
    if (ready || now - g_boot_last_frame_ms >= 50) {
        g_boot_last_frame_ms = now;
        boot_anim_render(now, progress);
    }
    if (ready) {
        g_boot_active = 0;
        int mfd = open(BOOT_ANIM_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (mfd >= 0) close(mfd);
        g_boot_done_ms = now;
        g_last_activity_ms = now;
        g_home_official_seen = 0;
        g_voice_end_ms = 0;
        g_tap_pending = 0;
        g_abs_tap_ready = 0;
        g_abs_tap_armed = 0;
        g_abs_active = 0;
        g_abs_fired = 0;
        g_key_input = 0;
        g_last_key_code = 0;
        int hr = enter_home("boot");
        log_msg("boot animation done in %llums (wifi=%d launcher=%d inputs=%d) -> enter_home=%d",
                (unsigned long long)el, wifi_up, lpid, g_in_count, hr);
        if (hr != 0) {
            g_state = ST_NORMAL;
            g_last_activity_ms = now;
        }
    }
}

static void boot_pick_prompt_audio(int *is_file, char *out, size_t outsz)
{
    if (is_file) *is_file = 0;
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (access(NET_PROMPT_MP3, R_OK) == 0) {
        snprintf(out, outsz, "%s", NET_PROMPT_MP3);
        if (is_file) *is_file = 0;
        return;
    }
    int tone = 1;
    FILE *f = fopen("/var/upgrade/xwplug_wake_reply.conf", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "tone=", 5) == 0) tone = atoi(line + 5);
        }
        fclose(f);
    }
    if (tone < 1 || tone > 5) tone = 1;
    for (int i = 0; i < 5; i++) {
        int t = (tone - 1 + i) % 5 + 1;
        snprintf(out, outsz, "/var/upgrade/wake_tones/tone_%d.mp3", t);
        if (access(out, R_OK) == 0) return;
    }
    snprintf(out, outsz, "/usr/local/resource/key_tones/keytone1.wav");
    if (is_file) *is_file = 1;
}

static int spawn_prompt_helper(int is_file, const char *path)
{
    if (access(PROMPT_HELPER_PATH, X_OK) != 0) return -1;
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        pid_t q = fork();
        if (q == 0) {
            for (int fd = 3; fd < 128; fd++) close(fd);
            int n = open("/dev/null", O_RDWR);
            if (n >= 0) {
                dup2(n, 0);
                dup2(n, 1);
                dup2(n, 2);
                if (n > 2) close(n);
            }
            execl(PROMPT_HELPER_PATH, "batt_prompt", is_file ? "file" : "mp3", path, (char *)NULL);
            _exit(127);
        }
        _exit(q < 0 ? 1 : 0);
    }
    int st = 0;
    while (waitpid(p, &st, 0) < 0 && errno == EINTR) {}
    return 0;
}

static void net_prompt_tick(uint64_t now, int sair_active)
{
    if (g_net_prompt_done || g_boot_active || g_boot_done_ms == 0) return;
    if (now - g_boot_done_ms < 800 || now < g_net_prompt_check_ms) return;
    g_net_prompt_check_ms = now + 400;
    if (g_state != ST_HOME && g_state != ST_NORMAL) return;
    if (g_state == ST_NORMAL && home_launcher_app_active()) return;
    if (!g_sair_idle || sair_active || g_voice_end_ms) return;
    if (!read_wifi_connected()) return;
    int is_file = 0;
    char path[160];
    boot_pick_prompt_audio(&is_file, path, sizeof(path));
    if (!path[0] || access(path, R_OK) != 0) {
        g_net_prompt_done = 1;
        log_msg("net prompt: no existing tone file");
        return;
    }
    if (spawn_prompt_helper(is_file, path) == 0) {
        g_net_prompt_done = 1;
        log_msg("net connected -> play prompt %s", path);
    } else if (++g_net_prompt_tries >= 3) {
        g_net_prompt_done = 1;
        log_msg("net prompt: helper unavailable: %s", PROMPT_HELPER_PATH);
    }
}

static void home_handle_tap(int tx, int ty)
{
    g_home_last_activity_ms = mono_ms();
    log_msg("home tap x=%d y=%d page=%d", tx, ty, g_home_page);
    int idx = home_slot_from_xy(tx, ty);
    if (idx < 0) return;
    int vis[8];
    int vn = home_visible_tiles(g_home_page, vis);
    if (idx >= vn) return;
    const home_tile_t *t = home_tile_lookup(vis[idx]);
    if (!t) return;
    switch (t->icon) {
    case 0:
        g_boot_quiet_until_ms = 0;
        log_msg("home tap find-xiaozhi -> trigger assistant wake (keep HOME until sair active)");
        touch_wakeup_trigger();
        break;
    case 1: home_set_msg("百科功能后续接入"); break;
    case 2: {
        int cr = enter_calculator();
        if (cr != 0) home_set_msg("打开计算器失败");
        break;
    }
    case 3: {
        int rr = enter_radio();
        if (rr != 0) home_set_msg("进入收音机失败");
        break;
    }
    case 4: home_set_msg("画板功能后续接入"); break;
    case 5: home_set_msg("便签功能后续接入"); break;
    case 6: home_set_msg("伙伴功能后续接入"); break;
    case 7:
        if (enter_clock("home-tile") != 0) home_set_msg("进入时钟失败");
        break;
    case 8: home_launch_official("setting"); break;
    case 9: home_launch_official("browser"); break;
    case 10: home_launch_official("wechat"); break;
    case 11: home_launch_official("videochat"); break;
    case 12: home_launch_official("amuse"); break;
    case 13: enter_settings(); break;
    case 14: {
        int r = enter_alarm();
        if (r != 0) home_set_msg("进入闹钟失败");
        break;
    }
    case 15: home_launch_official("learn"); break;
    case 17: {
        int mr = enter_music();
        if (mr != 0) home_set_msg("进入音乐失败");
        break;
    }
    case 16:
        log_msg("home tap sleep -> manual sleep mode");
        leave_home_to_launcher_ex("home-sleep", 1);
        g_state = ST_SCREEN_OFF;
        g_screen_off_since_ms = mono_ms();
        g_voice_end_ms = 0;
        g_last_activity_ms = mono_ms();
        if (sleep_mode_enter(1) != 0)
            log_msg("manual sleep: sleep_mode_enter failed, keep SCREEN_OFF");
        else
            log_msg("manual sleep: entered SLEEP mode");
        break;
    default: break;
    }
}

/* ---------------- 儿童全能计算器 ---------------- */
static char g_calc_expr[160] = "";
static char g_calc_result[64] = "";
static char g_calc_preview[64] = "";
static char g_calc_last[64] = "";
static int g_calc_error = 0;
static int g_calc_just_eval = 0;
static uint64_t g_last_calc_tap_ms = 0;

static void calc_skip_ws(const char **pp)
{
    while (**pp == ' ' || **pp == '\t') (*pp)++;
}

static double calc_parse_expr(const char **pp, int *ok);

static double calc_parse_primary(const char **pp, int *ok)
{
    calc_skip_ws(pp);
    if (!*ok || !**pp) { *ok = 0; return 0.0; }
    double v = 0.0;
    if (strncmp(*pp, "sqrt(", 5) == 0) {
        *pp += 5;
        v = calc_parse_expr(pp, ok);
        calc_skip_ws(pp);
        if (!*ok || **pp != ')' || v < 0.0) { *ok = 0; return 0.0; }
        (*pp)++;
        v = sqrt(v);
    } else if (**pp == '(') {
        (*pp)++;
        v = calc_parse_expr(pp, ok);
        calc_skip_ws(pp);
        if (!*ok || **pp != ')') { *ok = 0; return 0.0; }
        (*pp)++;
    } else if ((**pp >= '0' && **pp <= '9') || **pp == '.') {
        const char *start = *pp;
        while ((**pp >= '0' && **pp <= '9') || **pp == '.') (*pp)++;
        size_t n = (size_t)(*pp - start);
        char num[64];
        if (n == 0 || n >= sizeof(num)) { *ok = 0; return 0.0; }
        memcpy(num, start, n);
        num[n] = '\0';
        char *end = NULL;
        v = strtod(num, &end);
        if (!end || *end) { *ok = 0; return 0.0; }
    } else {
        *ok = 0;
        return 0.0;
    }
    for (;;) {
        calc_skip_ws(pp);
        if (**pp == '%') {
            v /= 100.0;
            (*pp)++;
        } else if (**pp == '^') {
            (*pp)++;
            double ex = calc_parse_primary(pp, ok);
            if (!*ok) return 0.0;
            v = pow(v, ex);
        } else {
            break;
        }
    }
    if (!isfinite(v)) *ok = 0;
    return v;
}

static double calc_parse_factor(const char **pp, int *ok)
{
    calc_skip_ws(pp);
    if (**pp == '+') { (*pp)++; return calc_parse_factor(pp, ok); }
    if (**pp == '-') { (*pp)++; return -calc_parse_factor(pp, ok); }
    return calc_parse_primary(pp, ok);
}

static double calc_parse_term(const char **pp, int *ok)
{
    double v = calc_parse_factor(pp, ok);
    while (*ok) {
        calc_skip_ws(pp);
        if (**pp == '*') {
            (*pp)++;
            double r = calc_parse_factor(pp, ok);
            v *= r;
        } else if (**pp == '/') {
            (*pp)++;
            double r = calc_parse_factor(pp, ok);
            if (r == 0.0) { *ok = 0; return 0.0; }
            v /= r;
        } else {
            break;
        }
        if (!isfinite(v)) *ok = 0;
    }
    return v;
}

static double calc_parse_expr(const char **pp, int *ok)
{
    double v = calc_parse_term(pp, ok);
    while (*ok) {
        calc_skip_ws(pp);
        if (**pp == '+') {
            (*pp)++;
            double r = calc_parse_term(pp, ok);
            v += r;
        } else if (**pp == '-') {
            (*pp)++;
            double r = calc_parse_term(pp, ok);
            v -= r;
        } else {
            break;
        }
        if (!isfinite(v)) *ok = 0;
    }
    return v;
}

static int calc_eval(const char *expr, double *out)
{
    if (!expr || !expr[0]) return 0;
    const char *p = expr;
    int ok = 1;
    double v = calc_parse_expr(&p, &ok);
    calc_skip_ws(&p);
    if (!ok || *p || !isfinite(v)) return 0;
    if (out) *out = v;
    return 1;
}

static void calc_format_num(double v, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!isfinite(v)) { snprintf(out, cap, "错误"); return; }
    if (fabs(v) < 5e-10) v = 0.0;
    double rounded = v >= 0 ? floor(v + 0.5) : ceil(v - 0.5);
    if (fabs(v - rounded) < 1e-9 && fabs(v) < 1e15) {
        snprintf(out, cap, "%lld", (long long)rounded);
        return;
    }
    if (fabs(v) >= 1e12) {
        snprintf(out, cap, "%.8g", v);
        return;
    }
    snprintf(out, cap, "%.6f", v);
    char *dot = strchr(out, '.');
    if (dot) {
        char *e = out + strlen(out) - 1;
        while (e > dot && *e == '0') *e-- = '\0';
        if (e == dot) *e = '\0';
    }
    if (strcmp(out, "-0") == 0) snprintf(out, cap, "0");
}

static void calc_update_preview(void)
{
    g_calc_preview[0] = '\0';
    if (g_calc_just_eval || !g_calc_expr[0]) return;
    double v = 0.0;
    if (calc_eval(g_calc_expr, &v)) calc_format_num(v, g_calc_preview, sizeof(g_calc_preview));
}

static int calc_ends_value(void)
{
    size_t n = strlen(g_calc_expr);
    if (n == 0) return 0;
    char c = g_calc_expr[n - 1];
    return (c >= '0' && c <= '9') || c == '.' || c == ')' || c == '%';
}

static void calc_append(const char *s)
{
    size_t n = strlen(g_calc_expr);
    size_t l = strlen(s);
    if (n + l >= sizeof(g_calc_expr) - 1) return;
    memcpy(g_calc_expr + n, s, l + 1);
}

/* ---------- 计算器语音播报：走 HA 控制台自然语音 TTS，后台下载后交给 sair 播放 ---------- */
static pid_t g_calc_tts_pid = 0;
static pid_t g_calc_pre_pid = 0;
static char g_calc_pre_text[256] = "";
static int g_calc_pre_pending_play = 0;

static void calc_tts_cancel(void)
{
    if (g_calc_tts_pid > 0) {
        kill(g_calc_tts_pid, SIGKILL);
        waitpid(g_calc_tts_pid, NULL, WNOHANG);
        g_calc_tts_pid = 0;
    }
}

static void calc_pre_kill(void)
{
    if (g_calc_pre_pid > 0) {
        kill(g_calc_pre_pid, SIGKILL);
        waitpid(g_calc_pre_pid, NULL, WNOHANG);
        g_calc_pre_pid = 0;
    }
}

static void calc_pre_clear(void)
{
    calc_pre_kill();
    g_calc_pre_pending_play = 0;
    g_calc_pre_text[0] = '\0';
    unlink("/tmp/calc_pre.mp3.tmp");
    unlink("/tmp/calc_pre.mp3");
}

static int calc_tts_file_ok(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0 && st.st_size > 200);
}

static void calc_play_mp3_file(const char *path)
{
    if (!path || !path[0]) return;
    char buf[160];
    int n = snprintf(buf, sizeof(buf), "{\"cmd\":\"play_mp3\",\"path\":\"%s\"}", path);
    if (n <= 0 || n >= (int)sizeof(buf)) return;
    int fd = open("/tmp/sair_cmd.json.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    if (write(fd, buf, (size_t)n) != n) { close(fd); unlink("/tmp/sair_cmd.json.tmp"); return; }
    close(fd);
    if (rename("/tmp/sair_cmd.json.tmp", "/tmp/sair_cmd.json") != 0) return;
    int spid = find_pid_by_comm("sair");
    if (spid <= 0) spid = find_pid_by_comm("sair_main");
    if (spid > 0) kill(spid, SIGUSR1);
}

static int calc_read_tts_base(char *out, int osz)
{
    if (!out || osz < 16) return -1;
    out[0] = '\0';
    FILE *f = fopen("/var/upgrade/xwplug_alarm.conf", "r");
    if (!f) return -1;
    char line[256];
    int ok = -1;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "tts_base=", 9) != 0) continue;
        p += 9;
        size_t n = strlen(p);
        while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '/')) p[--n] = '\0';
        if (strncmp(p, "http://", 7) == 0 && n > 7) {
            snprintf(out, (size_t)osz, "%s", p);
            ok = 0;
            break;
        }
    }
    fclose(f);
    return ok;
}

static void calc_url_encode(const char *src, char *dst, int osz)
{
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    if (!dst || osz <= 0) return;
    for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p && o < osz - 4; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 15];
        }
    }
    dst[o] = '\0';
}

static void calc_sb_append(char *out, int osz, int *o, const char *s)
{
    if (!s) return;
    int n = (int)strlen(s);
    if (*o + n >= osz) n = osz - 1 - *o;
    if (n <= 0) return;
    memcpy(out + *o, s, (size_t)n);
    *o += n;
    out[*o] = '\0';
}

static void calc_build_speech(const char *expr, const char *result, int is_error, char *out, int osz)
{
    if (!out || osz <= 0) return;
    out[0] = '\0';
    int o = 0;
    if (is_error) {
        calc_sb_append(out, osz, &o, "算式有误，请检查一下");
        return;
    }
    if (expr) {
        for (size_t i = 0; expr[i] && o < osz - 16; ) {
            if (strncmp(expr + i, "sqrt(", 5) == 0) { calc_sb_append(out, osz, &o, "根号"); i += 5; continue; }
            if (strncmp(expr + i, "^2", 2) == 0) { calc_sb_append(out, osz, &o, "的平方"); i += 2; continue; }
            char c = expr[i];
            if (c == '+') calc_sb_append(out, osz, &o, "加");
            else if (c == '-') calc_sb_append(out, osz, &o, i == 0 ? "负" : "减");
            else if (c == '*') calc_sb_append(out, osz, &o, "乘");
            else if (c == '/') calc_sb_append(out, osz, &o, "除以");
            else if (c == '(' || c == ')') { /* 括号不念，避免机械冗长 */ }
            else { char t[2] = { c, '\0' }; calc_sb_append(out, osz, &o, t); }
            i++;
        }
    }
    calc_sb_append(out, osz, &o, "等于");
    if (result && result[0]) {
        if (result[0] == '-') { calc_sb_append(out, osz, &o, "负"); result++; }
        calc_sb_append(out, osz, &o, result);
    }
}

static void calc_speak_fetch(const char *text)
{
    if (!text || !text[0]) return;
    char base[200];
    if (calc_read_tts_base(base, sizeof(base)) != 0) return;
    char enc[768];
    calc_url_encode(text, enc, sizeof(enc));
    char url[1024];
    snprintf(url, sizeof(url), "%s%stext=%s", base, strchr(base, '?') ? "&" : "?", enc);
    char cmd[1400];
    snprintf(cmd, sizeof(cmd),
             "/usr/bin/wget -q -T 15 -O /tmp/calc_tts.mp3.tmp '%s' && "
             "mv /tmp/calc_tts.mp3.tmp /tmp/calc_tts.mp3 && "
             "printf '%%s' '{\"cmd\":\"play_mp3\",\"path\":\"/tmp/calc_tts.mp3\"}' > /tmp/sair_cmd.json.tmp && "
             "mv /tmp/sair_cmd.json.tmp /tmp/sair_cmd.json && "
             "kill -USR1 $(pidof sair 2>/dev/null || pidof sair_main 2>/dev/null) 2>/dev/null",
             url);
    pid_t p = fork();
    if (p == 0) {
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) { dup2(nullfd, 0); dup2(nullfd, 1); dup2(nullfd, 2); close(nullfd); }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    if (p > 0) {
        g_calc_tts_pid = p;
        log_msg("calc speak: %s", text);
    }
}

/* 每输入一个键就按预览结果预取自然语音；按 = 时命中即秒播，未完成则等预取完成再播，减少等待 */
static void calc_prefetch_from_preview(void)
{
    if (!g_calc_expr[0] || !g_calc_preview[0] || g_calc_error) { calc_pre_clear(); return; }
    char sp[256];
    calc_build_speech(g_calc_expr, g_calc_preview, 0, sp, sizeof(sp));
    if (!sp[0]) { calc_pre_clear(); return; }
    if (strcmp(sp, g_calc_pre_text) == 0) return;
    char base[200];
    if (calc_read_tts_base(base, sizeof(base)) != 0) { calc_pre_clear(); return; }
    calc_pre_clear();
    char enc[768];
    calc_url_encode(sp, enc, sizeof(enc));
    char url[1024];
    snprintf(url, sizeof(url), "%s%stext=%s", base, strchr(base, '?') ? "&" : "?", enc);
    char cmd[1200];
    snprintf(cmd, sizeof(cmd),
             "rm -f /tmp/calc_pre.mp3.tmp; /usr/bin/wget -q -T 15 -O /tmp/calc_pre.mp3.tmp '%s' && "
             "mv /tmp/calc_pre.mp3.tmp /tmp/calc_pre.mp3",
             url);
    snprintf(g_calc_pre_text, sizeof(g_calc_pre_text), "%s", sp);
    pid_t p = fork();
    if (p == 0) {
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) { dup2(nullfd, 0); dup2(nullfd, 1); dup2(nullfd, 2); close(nullfd); }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    if (p > 0) g_calc_pre_pid = p;
    else g_calc_pre_text[0] = '\0';
}

static void calc_speak_text(const char *text)
{
    if (!text || !text[0]) return;
    calc_tts_cancel();
    int same_pre = (g_calc_pre_text[0] && strcmp(text, g_calc_pre_text) == 0);
    if (same_pre) {
        if (calc_tts_file_ok("/tmp/calc_pre.mp3")) {
            calc_pre_kill();
            calc_play_mp3_file("/tmp/calc_pre.mp3");
            log_msg("calc speak(pre): %s", text);
            return;
        }
        if (g_calc_pre_pid > 0) {
            g_calc_pre_pending_play = 1;
            log_msg("calc speak(wait-pre): %s", text);
            return;
        }
    }
    calc_pre_clear();
    calc_speak_fetch(text);
}

/* ST_CALC 主循环每 50ms 调用：回收预取子进程，并在预取完成后立即播放 */
static void calc_tts_tick(void)
{
    if (g_calc_pre_pid > 0) {
        pid_t r = waitpid(g_calc_pre_pid, NULL, WNOHANG);
        if (r == g_calc_pre_pid) g_calc_pre_pid = 0;
    }
    if (!g_calc_pre_pending_play) return;
    if (calc_tts_file_ok("/tmp/calc_pre.mp3")) {
        g_calc_pre_pending_play = 0;
        calc_pre_kill();
        calc_play_mp3_file("/tmp/calc_pre.mp3");
        log_msg("calc speak(pre-ready)");
    } else if (g_calc_pre_pid == 0) {
        char txt[256];
        snprintf(txt, sizeof(txt), "%s", g_calc_pre_text);
        g_calc_pre_pending_play = 0;
        g_calc_pre_text[0] = '\0';
        unlink("/tmp/calc_pre.mp3.tmp");
        if (txt[0]) calc_speak_fetch(txt);
    }
}

static void calc_input_key(int key)
{
    if (key == 0) { /* C */
        g_calc_expr[0] = '\0';
        g_calc_result[0] = '\0';
        g_calc_preview[0] = '\0';
        g_calc_error = 0;
        g_calc_just_eval = 0;
        return;
    }
    if (key == 4) { /* backspace */
        size_t n = strlen(g_calc_expr);
        if (g_calc_just_eval) { g_calc_just_eval = 0; g_calc_result[0] = '\0'; }
        if (n > 0) g_calc_expr[n - 1] = '\0';
        g_calc_error = 0;
        calc_update_preview();
        return;
    }
    if (key == 22) { /* = */
        if (!g_calc_expr[0]) return;
        double v = 0.0;
        if (!calc_eval(g_calc_expr, &v)) {
            g_calc_error = 1;
            g_calc_result[0] = '\0';
            g_calc_preview[0] = '\0';
            calc_speak_text("算式有误，请检查一下");
            return;
        }
        calc_format_num(v, g_calc_result, sizeof(g_calc_result));
        snprintf(g_calc_last, sizeof(g_calc_last), "%s", g_calc_result);
        g_calc_error = 0;
        g_calc_just_eval = 1;
        g_calc_preview[0] = '\0';
        {
            char sp[256];
            calc_build_speech(g_calc_expr, g_calc_result, 0, sp, sizeof(sp));
            calc_speak_text(sp);
        }
        return;
    }
    if (key == 19) { /* +/- prefix */
        if (!g_calc_expr[0]) {
            snprintf(g_calc_expr, sizeof(g_calc_expr), "-");
        } else if (g_calc_expr[0] == '-') {
            memmove(g_calc_expr, g_calc_expr + 1, strlen(g_calc_expr));
        } else {
            size_t n = strlen(g_calc_expr);
            if (n + 2 < sizeof(g_calc_expr)) {
                memmove(g_calc_expr + 1, g_calc_expr, n + 1);
                g_calc_expr[0] = '-';
            }
        }
        g_calc_just_eval = 0;
        g_calc_result[0] = '\0';
        g_calc_error = 0;
        calc_update_preview();
        return;
    }
    if (key == 24) { /* ANS */
        if (!g_calc_last[0]) return;
        if (g_calc_just_eval) { g_calc_expr[0] = '\0'; g_calc_just_eval = 0; }
        if (calc_ends_value()) calc_append("*");
        calc_append(g_calc_last);
        g_calc_result[0] = '\0';
        g_calc_error = 0;
        calc_update_preview();
        return;
    }
    if (key == 14) { /* sqrt wrap */
        const char *base = g_calc_just_eval && g_calc_result[0] ? g_calc_result : g_calc_expr;
        if (!base[0]) {
            g_calc_just_eval = 0;
            g_calc_result[0] = '\0';
            calc_append("sqrt(");
        } else {
            size_t blen = strlen(base);
            if (blen + 8 < sizeof(g_calc_expr)) {
                char tmp[160];
                snprintf(tmp, sizeof(tmp), "sqrt(%s)", base);
                snprintf(g_calc_expr, sizeof(g_calc_expr), "%s", tmp);
                g_calc_just_eval = 0;
                g_calc_result[0] = '\0';
            }
        }
        g_calc_error = 0;
        calc_update_preview();
        return;
    }
    if (key == 9) { /* square */
        if (g_calc_just_eval && g_calc_result[0]) {
            snprintf(g_calc_expr, sizeof(g_calc_expr), "%s", g_calc_result);
            g_calc_just_eval = 0;
            g_calc_result[0] = '\0';
        }
        calc_append("^2");
        g_calc_error = 0;
        calc_update_preview();
        return;
    }

    const char *tok = NULL;
    switch (key) {
    case 1: tok = "("; break;
    case 2: tok = ")"; break;
    case 3: tok = "%"; break;
    case 5: tok = "7"; break;
    case 6: tok = "8"; break;
    case 7: tok = "9"; break;
    case 8: tok = "/"; break;
    case 10: tok = "4"; break;
    case 11: tok = "5"; break;
    case 12: tok = "6"; break;
    case 13: tok = "*"; break;
    case 15: tok = "1"; break;
    case 16: tok = "2"; break;
    case 17: tok = "3"; break;
    case 18: tok = "-"; break;
    case 20: tok = "0"; break;
    case 21: tok = "."; break;
    case 23: tok = "+"; break;
    default: return;
    }

    int is_op = (tok[0] == '+' || tok[0] == '-' || tok[0] == '*' || tok[0] == '/');
    int is_digit = (tok[0] >= '0' && tok[0] <= '9');
    int is_dot = (tok[0] == '.');

    if (g_calc_just_eval) {
        if (is_digit || is_dot || key == 1) {
            g_calc_expr[0] = '\0';
            g_calc_result[0] = '\0';
            g_calc_preview[0] = '\0';
        } else {
            snprintf(g_calc_expr, sizeof(g_calc_expr), "%s", g_calc_result);
            g_calc_result[0] = '\0';
        }
        g_calc_just_eval = 0;
        g_calc_error = 0;
    }

    size_t n = strlen(g_calc_expr);
    if (is_op) {
        if (n == 0) {
            if (tok[0] == '-') calc_append("-");
            return;
        }
        char last = g_calc_expr[n - 1];
        if (last == '+' || last == '-' || last == '*' || last == '/') {
            if (n == 1 && last == '-' && (tok[0] == '+' || tok[0] == '-' || tok[0] == '*' || tok[0] == '/'))
                return;
            g_calc_expr[n - 1] = tok[0];
        } else if (last == '(') {
            if (tok[0] == '-') calc_append("-");
            return;
        } else {
            if (last == '.') g_calc_expr[n - 1] = '\0';
            calc_append(tok);
        }
    } else if (is_dot) {
        size_t j = n;
        while (j > 0) {
            char c = g_calc_expr[j - 1];
            if (c >= '0' && c <= '9') { j--; continue; }
            if (c == '.') return;
            break;
        }
        if (n == 0 || g_calc_expr[n - 1] == '(' || strchr("+-*/", g_calc_expr[n - 1])) calc_append("0.");
        else calc_append(".");
    } else if (key == 1) { /* ( */
        if (calc_ends_value()) calc_append("*");
        calc_append("(");
    } else if (key == 2) { /* ) */
        int depth = 0;
        for (size_t i = 0; i < n; i++) {
            if (g_calc_expr[i] == '(') depth++;
            else if (g_calc_expr[i] == ')') depth--;
        }
        if (depth <= 0) return;
        char last = n ? g_calc_expr[n - 1] : '\0';
        if (last == '(' || last == '+' || last == '-' || last == '*' || last == '/' || last == '.') return;
        calc_append(")");
    } else {
        calc_append(tok);
    }
    g_calc_error = 0;
    calc_update_preview();
}

typedef struct {
    const char *label;
    uint16_t bg;
    uint16_t fg;
    int font;
    int key;   /* calc_input_key 语义键值（与布局顺序解耦） */
} calc_btn_t;

/* 无标题栏布局：宽而短的显示框置顶，底部「返回」键 + 侧滑返回
 *   顶部功能行(6键): ( ) % ANS 退格 C
 *   主区 5行×4列大键:
 *     7 8 9 +
 *     4 5 6 -
 *     1 2 3 ×
 *     0 . +/- ÷
 *     返回 平方 开方 = */
static const calc_btn_t g_calc_btns[26] = {
    /* 0..5 顶部功能行：退格紧挨 C 左侧，C 在最右侧 */
    { "(",    RGB565(232, 242, 255), RGB565(54, 106, 184), 22, 1 },
    { ")",    RGB565(232, 242, 255), RGB565(54, 106, 184), 22, 2 },
    { "%",    RGB565(232, 242, 255), RGB565(54, 106, 184), 22, 3 },
    { "ANS",  RGB565(242, 236, 255), RGB565(104, 76, 170), 20, 24 },
    { "退格", RGB565(242, 236, 255), RGB565(104, 76, 170), 20, 4 },
    { "C",    RGB565(255, 220, 228), RGB565(190, 58, 88),  22, 0 },
    /* 6..25 主区 5行×4列 */
    { "7",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 5 },
    { "8",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 6 },
    { "9",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 7 },
    { "+",    RGB565(255, 232, 200), RGB565(190, 90, 16),  40, 23 },
    { "4",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 10 },
    { "5",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 11 },
    { "6",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 12 },
    { "-",    RGB565(255, 232, 200), RGB565(190, 90, 16),  40, 18 },
    { "1",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 15 },
    { "2",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 16 },
    { "3",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 17 },
    { "×",    RGB565(255, 232, 200), RGB565(190, 90, 16),  40, 13 },
    { "0",    RGB565(255, 255, 255), RGB565(48, 64, 96),   40, 20 },
    { ".",    RGB565(255, 255, 255), RGB565(48, 64, 96),   44, 21 },
    { "+/-",  RGB565(242, 236, 255), RGB565(104, 76, 170), 24, 19 },
    { "÷",    RGB565(255, 232, 200), RGB565(190, 90, 16),  40, 8 },
    { "返回", RGB565(238, 240, 246), RGB565(72, 88, 122),  22, 100 },
    { "平方", RGB565(224, 248, 238), RGB565(34, 132, 108), 22, 9 },
    { "开方", RGB565(224, 248, 238), RGB565(34, 132, 108), 22, 14 },
    { "=",    RGB565(64, 156, 255),  RGB565(255, 255, 255), 40, 22 },
};

#define CALC_MX   15
#define CALC_GAP  6
#define CALC_FUNC_TOP 108
#define CALC_FUNC_H   42
#define CALC_MAIN_TOP 156
#define CALC_MAIN_BOTTOM 472

static void calc_button_rect(int idx, int *x, int *y, int *w, int *h)
{
    if (idx < 6) {
        /* 顶部 6 个功能键：123×42 */
        int bw=(LS_W - 2 * CALC_MX - 5 * CALC_GAP) / 6;     /* 123 */
        *x = CALC_MX + idx * (bw + CALC_GAP);
        *y = CALC_FUNC_TOP;
        *w = bw;
        *h = CALC_FUNC_H;
    } else {
        /* 主区 5行×4列等大键：188×64 */
        int i=idx - 6;
        int row=i / 4, col=i % 4;
        int bw=(LS_W - 2 * CALC_MX - 3 * CALC_GAP) / 4;     /* 188 */
        int bh=(CALC_MAIN_BOTTOM - CALC_MAIN_TOP - 4 * CALC_GAP) / 5; /* 64 */
        *x = CALC_MX + col * (bw + CALC_GAP);
        *y = CALC_MAIN_TOP + row * (bh + CALC_GAP);
        *w = bw;
        *h = bh;
    }
}

static void calc_draw_right_text(int right_x, int top_y, const char *s, int size, uint16_t color, int maxw)
{
    if (!s || !s[0]) return;
    const char *p = s;
    while (*p && ui_text_width(p, size) > maxw) p++;
    if (!*p) return;
    ui_draw_text(right_x - ui_text_width(p, size), top_y, p, size, color);
}

static int calc_is_op_key(int key)
{
    return (key == 23 || key == 18 || key == 13 || key == 8 || key == 22);
}

/* 运算符统一矢量绘制：+ - × ÷ = 同尺寸同线宽，避免字体字形大小/高低不一致 */
static void calc_draw_op_symbol(int key, int cx, int cy, uint16_t col)
{
    const int half = 14, thick = 4;
    if (key == 23) {           /* + */
        c_line(cx - half, cy, cx + half, cy, thick, col, 255);
        c_line(cx, cy - half, cx, cy + half, thick, col, 255);
    } else if (key == 18) {    /* - */
        c_line(cx - half, cy, cx + half, cy, thick, col, 255);
    } else if (key == 13) {    /* × */
        int d = 13;
        c_line(cx - d, cy - d, cx + d, cy + d, thick, col, 255);
        c_line(cx + d, cy - d, cx - d, cy + d, thick, col, 255);
    } else if (key == 8) {     /* ÷ */
        c_line(cx - half, cy, cx + half, cy, thick, col, 255);
        c_circle(cx, cy - 11, 3, col, 255);
        c_circle(cx, cy + 11, 3, col, 255);
    } else if (key == 22) {    /* = */
        c_line(cx - half, cy - 7, cx + half, cy - 7, thick, col, 255);
        c_line(cx - half, cy + 7, cx + half, cy + 7, thick, col, 255);
    }
}

static void render_calc_page(void)
{
    if (!g_page) return;
    uint16_t bg = RGB565(255, 247, 236);
    uint16_t card = RGB565(255, 255, 255);
    uint16_t line = RGB565(206, 224, 248);
    uint16_t ink = RGB565(44, 60, 92);
    uint16_t dim = RGB565(132, 146, 172);
    uint16_t accent = RGB565(64, 156, 255);
    uint16_t errc = RGB565(214, 66, 80);

    ui_fill_rect(0, 0, LS_W, LS_H, bg);
    ui_draw_rainbow_bar(20, 2, 760, 3);

    /* 无标题栏：全宽显示框，增高并放大数字，算式/结果更清晰 */
    ui_round_panel(15, 6, 770, 96, 16, card, line);
    if (g_calc_expr[0]) {
        calc_draw_right_text(772, 12, g_calc_expr, 40, ink, 742);
    } else {
        int w0 = ui_text_width("0", 40);
        ui_draw_text(772 - w0, 12, "0", 40, ink);
    }
    if (g_calc_error) {
        calc_draw_right_text(772, 58, "算式有误，请检查", 21, errc, 742);
    } else if (g_calc_just_eval && g_calc_result[0]) {
        char rbuf[96];
        snprintf(rbuf, sizeof(rbuf), "= %s", g_calc_result);
        calc_draw_right_text(772, 55, rbuf, 30, accent, 742);
    } else if (g_calc_preview[0]) {
        char rbuf[96];
        snprintf(rbuf, sizeof(rbuf), "= %s", g_calc_preview);
        calc_draw_right_text(772, 59, rbuf, 24, dim, 742);
    } else {
        calc_draw_right_text(772, 62, "输入算式后按 = 计算", 18, dim, 742);
    }

    for (int i = 0; i < 26; i++) {
        int x, y, w, h;
        calc_button_rect(i, &x, &y, &w, &h);
        const calc_btn_t *b = &g_calc_btns[i];
        uint16_t border = RGB565(226, 234, 246);
        int rad = (i < 6) ? 11 : 13;
        if (b->key == 22) border = RGB565(48, 132, 232);          /* = */
        else if (b->key == 0) border = RGB565(244, 196, 208);     /* C */
        else if (b->key == 23 || b->key == 18 || b->key == 13 || b->key == 8)
            border = RGB565(240, 172, 96);                        /* + - × ÷ 统一边框 */
        else if (b->key == 4 || b->key == 24 || b->key == 19)
            border = RGB565(214, 200, 242);                       /* 退格 ANS +/- */
        else if (b->key == 9 || b->key == 14)
            border = RGB565(176, 232, 212);                       /* 平方 开方 */
        else if (b->key == 100)
            border = RGB565(202, 210, 226);                       /* 返回 */
        ui_round_panel(x, y, w, h, rad, b->bg, border);
        if (calc_is_op_key(b->key))
            calc_draw_op_symbol(b->key, x + w / 2, y + h / 2, b->fg);
        else
            ui_draw_text_centered(x + w / 2, ui_text_top_center(y, h, b->font), b->label, b->font, b->fg);
    }
}

static void render_calc_ui(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) {
        int back = g_clock_front ^ 1;
        fb_select_page(back);
        render_calc_page();
        fb_write_pan_page(back);
        g_clock_front = back;
        return;
    }
    fb_select_page(0);
    render_calc_page();
    memcpy((uint8_t *)g_fb + PAGE_BYTES, g_fb, PAGE_BYTES);
}

static void calc_leave(const char *reason)
{
    if (g_state != ST_CALC) return;
    calc_tts_cancel();
    calc_pre_clear();
    g_calc_swipe_back = 0;
    g_abs_tap_ready = 0;
    g_tap_pending = 0;
    g_abs_tap_armed = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    g_state = ST_HOME;
    g_home_last_activity_ms = mono_ms();
    g_home_guard_ms = mono_ms() + 250;
    g_home_page = 1;
    render_home_ui();
    log_msg("leave CALC (%s) -> HOME", reason ? reason : "?");
}

static void calc_handle_tap(int x, int y)
{
    g_last_calc_tap_ms = mono_ms();
    for (int i = 0; i < 26; i++) {
        int bx, by, bw, bh;
        calc_button_rect(i, &bx, &by, &bw, &bh);
        if (!ui_pt_in(x, y, bx, by, bw, bh)) continue;
        int key = g_calc_btns[i].key;
        log_msg("calc key=%d (%s)", key, g_calc_btns[i].label);
        if (key == 100) {
            calc_leave("tap-back");
            return;
        }
        if (key != 22) {
            calc_tts_cancel();
            g_calc_pre_pending_play = 0;
        }
        calc_input_key(key);
        render_calc_ui();
        if (key != 22) calc_prefetch_from_preview();
        return;
    }
}

static int enter_calculator(void)
{
    if (g_state != ST_HOME) return -1;
    g_calc_expr[0] = '\0';
    g_calc_result[0] = '\0';
    g_calc_preview[0] = '\0';
    g_calc_last[0] = '\0';
    g_calc_error = 0;
    g_calc_just_eval = 0;
    g_abs_tap_armed = 0;
    g_abs_tap_ready = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    g_abs_have_xy = 0;
    g_abs_have_x = 0;
    g_abs_have_y = 0;
    g_tap_pending = 0;
    g_last_calc_tap_ms = 0;
    g_calc_swipe_back = 0;
    write_sysfs_int(BL_POWER, 0);
    set_key_backlight(1);
    g_state = ST_CALC;
    render_calc_ui();
    log_msg("enter CALC");
    return 0;
}

static void render_settings_page(void)
{
    if (!g_page) return;
    uint16_t c_bg = RGB565(255, 247, 252);
    uint16_t c_top = RGB565(255, 255, 255);
    uint16_t c_ink = RGB565(52, 62, 92);
    uint16_t c_dim = RGB565(132, 145, 172);
    uint16_t c_pink = RGB565(255, 128, 170);
    uint16_t c_pink_soft = RGB565(255, 224, 236);
    uint16_t c_mint = RGB565(72, 202, 178);
    uint16_t c_mint_soft = RGB565(214, 248, 240);
    uint16_t c_blue = RGB565(115, 178, 252);
    uint16_t c_blue_soft = RGB565(222, 238, 255);
    uint16_t c_yellow = RGB565(255, 196, 92);
    uint16_t c_yellow_soft = RGB565(255, 241, 208);
    uint16_t c_purple = RGB565(164, 144, 248);
    uint16_t c_purple_soft = RGB565(234, 228, 255);
    uint16_t c_card = RGB565(255, 255, 255);
    uint16_t c_line = RGB565(232, 238, 247);
    uint16_t c_row = RGB565(248, 250, 255);
    uint16_t c_dis_bg = RGB565(241, 244, 249);
    uint16_t c_dis_txt = RGB565(168, 178, 198);
    uint16_t c_off = RGB565(158, 170, 194);
    const uint16_t accents[5] = { c_pink, c_mint, c_blue, c_yellow, c_purple };
    const uint16_t softs[5] = { c_pink_soft, c_mint_soft, c_blue_soft, c_yellow_soft, c_purple_soft };

    ui_fill_rect(0, 0, LS_W, LS_H, c_bg);
    ui_draw_rainbow_bar(24, 5, 752, 5);
    ui_round_panel(20, 12, 760, 64, 16, c_top, c_line);
    ui_fill_circle(42, 44, 16, c_pink_soft);
    ui_fill_circle(42, 44, 10, c_pink);
    ui_fill_circle(42, 40, 4, c_top);
    ui_draw_text(70, 18, "时钟设置", 25, c_ink);
    ui_draw_text(70, 51, "时钟显示 · 待机与省电 · 点击调整后保存", 13, c_dim);

    ui_round_panel(626, 26, 148, 36, 14,
                   g_set_cfg.enabled ? c_mint_soft : c_row,
                   g_set_cfg.enabled ? c_mint : c_line);
    ui_draw_text_centered(700, ui_text_top_center(26, 36, 15), g_set_cfg.enabled ? "待机开启" : "待机关闭", 15, c_ink);

    /* 底部柔和装饰圆点 */
    ui_fill_circle(766, 366, 7, c_pink_soft);
    ui_fill_circle(18, 440, 6, c_mint_soft);

    /* 两张白色圆角卡片 */
    ui_round_panel(24, SET_CARD_Y, 362, SET_CARD_H, 24, c_card, c_line);
    ui_round_panel(404, SET_CARD_Y, 372, SET_CARD_H, 24, c_card, c_line);

    ui_fill_circle(48, 110, 6, c_pink);
    ui_draw_text(64, 98, "时钟显示", 18, c_ink);
    ui_fill_rect(40, 128, 330, 1, c_line);
    ui_fill_circle(428, 110, 6, c_mint);
    ui_draw_text(444, 98, "待机与省电", 18, c_ink);
    ui_fill_rect(420, 128, 340, 1, c_line);

    static const char *labels[SET_ROW_COUNT] = {
        "时钟风格", "无操作进入时钟", "时钟显示时长", "语音结束回时钟", "常亮显示",
        "待机时钟", "低电量省电", "低电量阈值", "省电显示时长", "休眠模式"
    };

    for (int i = 0; i < SET_ROW_COUNT; i++) {
        int rx, ry, rw, rh;
        settings_row_rect(i, &rx, &ry, &rw, &rh);
        int dis = settings_row_disabled(i);
        int sel = (i == g_settings_sel) && !dis;
        uint16_t acc = accents[i % 5];
        uint16_t soft = softs[i % 5];
        uint16_t row_bg = dis ? c_dis_bg : (sel ? soft : c_row);
        uint16_t row_bd = dis ? c_line : (sel ? acc : c_line);

        ui_round_panel(rx, ry, rw, rh, 12, row_bg, row_bd);
        if (!dis) {
            ui_fill_circle(rx + 18, ry + rh / 2, 5, soft);
            ui_fill_circle(rx + 18, ry + rh / 2, 2, acc);
        }
        ui_draw_text(rx + 30, ui_text_top_center(ry, rh, 15), labels[i], 15,
                     dis ? c_dis_txt : c_ink);

        char val[64] = "";
        int is_toggle = (i == 4 || i == 5 || i == 6 || i == 9);
        int is_on = 0;
        if (i == 0) {
            snprintf(val, sizeof(val), "%s", g_themes[g_set_cfg.style].name);
        } else if (i == 1) {
            snprintf(val, sizeof(val), "%d 秒", g_set_cfg.idle_sec);
        } else if (i == 2) {
            snprintf(val, sizeof(val), "%d 秒", g_set_cfg.clock_sec);
        } else if (i == 3) {
            snprintf(val, sizeof(val), "%d 秒", g_set_cfg.voice_end_sec);
        } else if (i == 4) {
            is_on = g_set_cfg.clock_always;
        } else if (i == 5) {
            is_on = g_set_cfg.enabled;
        } else if (i == 6) {
            is_on = g_set_cfg.power_save;
        } else if (i == 7) {
            snprintf(val, sizeof(val), "%d%%", g_set_cfg.power_save_pct);
        } else if (i == 8) {
            snprintf(val, sizeof(val), "%d 秒", g_set_cfg.power_save_clock_sec);
        } else if (i == 9) {
            is_on = g_set_cfg.sleep_mode;
        }

        if (is_toggle) {
            int sx = rx + rw - 68;
            int sy = ry + 7;
            uint16_t sw_bg = dis ? c_dis_bg : (is_on ? c_mint_soft : c_row);
            uint16_t sw_bd = dis ? c_line : (is_on ? c_mint : c_line);
            uint16_t sw_kn = dis ? c_dis_txt : (is_on ? c_mint : c_off);
            ui_round_panel(sx, sy, 56, 24, 12, sw_bg, sw_bd);
            int kx = is_on ? (sx + 56 - 12) : (sx + 12);
            ui_fill_circle(kx, sy + 12, 8, sw_kn);
            const char *st = is_on ? "开启" : "关闭";
            int tw = ui_text_width(st, 13);
            ui_draw_text(rx + rw - 76 - tw, ui_text_top_center(ry, rh, 13), st, 13,
                         dis ? c_dis_txt : (is_on ? c_ink : c_dim));
        } else {
            int vw = ui_text_width(val, 15);
            int vx = rx + rw - 92 - vw;
            if (vx < rx + 140) vx = rx + 140;
            ui_draw_text(vx, ui_text_top_center(ry, rh, 15), val, 15, dis ? c_dis_txt : c_ink);

            int mx = rx + rw - 82;
            int px = rx + rw - 42;
            ui_round_panel(mx, ry + 5, 34, 28, 10,
                           dis ? c_dis_bg : c_blue_soft,
                           dis ? c_line : c_blue);
            ui_draw_text_centered(mx + 17, ui_text_top_center(ry + 5, 28, 19), "-", 19, dis ? c_dis_txt : c_ink);
            ui_round_panel(px, ry + 5, 34, 28, 10,
                           dis ? c_dis_bg : c_yellow_soft,
                           dis ? c_line : c_yellow);
            ui_draw_text_centered(px + 17, ui_text_top_center(ry + 5, 28, 19), "+", 19, dis ? c_dis_txt : c_ink);
        }
    }

    /* 底部取消 / 保存并返回按钮 */
    int by = 390;
    int cancel_sel = (g_settings_sel == SET_BTN_CANCEL);
    ui_round_panel(430, by, 160, 46, 16,
                   cancel_sel ? c_blue : c_card,
                   cancel_sel ? c_blue : c_line);
    ui_draw_text_centered(510, ui_text_top_center(by, 46, 19), "取消", 19, cancel_sel ? c_top : c_ink);

    int save_sel = (g_settings_sel == SET_BTN_SAVE);
    ui_round_panel(600, by, 176, 46, 16,
                   save_sel ? c_mint : c_mint_soft,
                   c_mint);
    ui_draw_text_centered(688, ui_text_top_center(by, 46, 19), "保存并返回", 19, save_sel ? c_top : c_ink);

    ui_draw_text(34, 406, "HOME 下一项 · BACK 保存返回", 14, c_dim);
}

static void render_settings_ui(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) {
        int back = g_clock_front ^ 1;
        fb_select_page(back);
        render_settings_page();
        fb_write_pan_page(back);
        g_clock_front = back;
        return;
    }
    fb_select_page(0);
    render_settings_page();
    memcpy((uint8_t *)g_fb + PAGE_BYTES, g_fb, PAGE_BYTES);
}

static void settings_finish(int save)
{
    int style_i = (int)g_set_cfg.style;
    if (style_i < 0 || style_i >= STYLE_COUNT) style_i = (int)g_cfg.style;
    g_state = ST_SETTINGS;
    if (save) {
        int rc = config_update_fields(1, g_set_cfg.enabled,
                                      1, g_set_cfg.idle_sec,
                                      1, g_set_cfg.clock_sec,
                                      1, g_set_cfg.voice_end_sec,
                                      1, g_themes[style_i].id,
                                      1, g_set_cfg.power_save, g_set_cfg.power_save_pct,
                                      g_set_cfg.power_save_bright, g_set_cfg.power_save_clock_sec,
                                      0, NULL,
                                      1, g_set_cfg.sleep_mode,
                                      1, g_set_cfg.low_power_sec,
                                      1, g_set_cfg.clock_always);
        log_msg("settings saved rc=%d: ENABLE=%d IDLE=%d CLOCK=%d VOICE=%d STYLE=%s",
                rc, g_set_cfg.enabled, g_set_cfg.idle_sec, g_set_cfg.clock_sec,
                g_set_cfg.voice_end_sec,  g_themes[style_i].id);
    } else {
        log_msg("settings canceled");
    }
    if (g_settings_from_home) {
        g_settings_from_home = 0;
        g_state = ST_HOME;
        g_home_last_activity_ms = mono_ms();
        g_home_guard_ms = mono_ms() + 250;
        render_home_ui();
        log_msg("settings finish -> HOME");
        return;
    }
    g_state = ST_CLOCK;
    uint64_t t = mono_ms();
    g_clock_start_ms = t;
    g_last_render_check_ms = t;
    g_cat_phase_ms = 0;
    g_cat_last_ms = t;
    clock_schedule_lights();
    if (g_cfg.clock_always && lights_led_master_enabled()) set_top_led(1);
    render_clock_into_fb();
}

static void settings_adjust(int i, int dir)
{
    int left = (dir < 0);
    if (settings_row_disabled(i)) return;
    if (i == 0) {
        if (left) g_set_cfg.style = (style_id_t)((g_set_cfg.style + STYLE_COUNT - 1) % STYLE_COUNT);
        else g_set_cfg.style = (style_id_t)((g_set_cfg.style + 1) % STYLE_COUNT);
    } else if (i == 1) {
        g_set_cfg.idle_sec += left ? -10 : 10;
        if (g_set_cfg.idle_sec < 3) g_set_cfg.idle_sec = 3;
        if (g_set_cfg.idle_sec > 7200) g_set_cfg.idle_sec = 7200;
    } else if (i == 2) {
        g_set_cfg.clock_sec += left ? -5 : 5;
        if (g_set_cfg.clock_sec < 2) g_set_cfg.clock_sec = 2;
        if (g_set_cfg.clock_sec > CLOCK_SEC_MAX) g_set_cfg.clock_sec = CLOCK_SEC_MAX;
    } else if (i == 3) {
        g_set_cfg.voice_end_sec += left ? -5 : 5;
        if (g_set_cfg.voice_end_sec < 0) g_set_cfg.voice_end_sec = 0;
        if (g_set_cfg.voice_end_sec > 120) g_set_cfg.voice_end_sec = 120;
    } else if (i == 4) {
        g_set_cfg.clock_always = !g_set_cfg.clock_always;
    } else if (i == 5) {
        g_set_cfg.enabled = !g_set_cfg.enabled;
    } else if (i == 6) {
        g_set_cfg.power_save = !g_set_cfg.power_save;
    } else if (i == 7) {
        g_set_cfg.power_save_pct += left ? -5 : 5;
        if (g_set_cfg.power_save_pct < 5) g_set_cfg.power_save_pct = 5;
        if (g_set_cfg.power_save_pct > 50) g_set_cfg.power_save_pct = 50;
    } else if (i == 8) {
        g_set_cfg.power_save_clock_sec += left ? -2 : 2;
        if (g_set_cfg.power_save_clock_sec < 2) g_set_cfg.power_save_clock_sec = 2;
        if (g_set_cfg.power_save_clock_sec > CLOCK_SEC_MAX) g_set_cfg.power_save_clock_sec = CLOCK_SEC_MAX;
    } else if (i == 9) {
        g_set_cfg.sleep_mode = !g_set_cfg.sleep_mode;
    }
}

static void settings_handle_tap(int x, int y)
{
    g_settings_last_touch_ms = mono_ms();

    /* 底部取消 / 保存按钮 */
    if (ui_pt_in(x, y, 430, 388, 160, 50)) {
        settings_finish(0);
        return;
    }
    if (ui_pt_in(x, y, 600, 388, 176, 50)) {
        settings_finish(1);
        return;
    }

    /* 两列卡片中的 10 行设置项 */
    for (int i = 0; i < SET_ROW_COUNT; i++) {
        int rx, ry, rw, rh;
        settings_row_rect(i, &rx, &ry, &rw, &rh);
        if (!ui_pt_in(x, y, rx, ry, rw, rh)) continue;
        g_settings_sel = i;
        if (settings_row_disabled(i)) {
            render_settings_ui();
            return;
        }
        int is_toggle = (i == 4 || i == 5 || i == 6 || i == 9);
        if (is_toggle) {
            settings_adjust(i, 1);
        } else {
            int mx = rx + rw - 82;
            int px = rx + rw - 42;
            if (ui_pt_in(x, y, mx - 3, ry + 2, 40, rh - 4))
                settings_adjust(i, -1);
            else if (ui_pt_in(x, y, px - 3, ry + 2, 40, rh - 4))
                settings_adjust(i, 1);
        }
        render_settings_ui();
        return;
    }
}

static void enter_settings(void)
{
    if (g_state != ST_CLOCK && g_state != ST_HOME) return;
    g_settings_from_home = (g_state == ST_HOME);
    g_set_cfg = g_cfg;
    g_settings_sel = 0;
    g_abs_tap_armed = 0;
    g_abs_tap_ready = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    g_abs_have_xy = 0;
        g_abs_have_x = 0;
        g_abs_have_y = 0;
    g_last_settings_tap_ms = 0;
    g_state = ST_SETTINGS;
    g_settings_last_touch_ms = mono_ms();
    log_msg("enter SETTINGS");
    render_settings_ui();
}

/* ---------------- 家庭留言（HA / 局域网消息桥接） ---------------- */
static char g_family_msg_text[512] = {0};
static char g_family_msg_from[64] = {0};
static int g_message_request = 0;
static int g_chat_request = 0;
static int g_settings_request = 0;
static uint64_t g_message_start_ms = 0;
#define LAST_MSG_PATH "/var/upgrade/clock/last_message.txt"

static void save_last_message(void)
{
    FILE *fp = fopen(LAST_MSG_PATH, "w");
    if (!fp) return;
    fprintf(fp, "%s\n%s\n", g_family_msg_from, g_family_msg_text);
    fclose(fp);
}

static void load_last_message(void)
{
    FILE *fp = fopen(LAST_MSG_PATH, "r");
    if (!fp) return;
    char line[600] = {0};
    if (fgets(line, sizeof(line), fp)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
        strncpy(g_family_msg_from, line, sizeof(g_family_msg_from) - 1);
    }
    if (fgets(line, sizeof(line), fp)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
        strncpy(g_family_msg_text, line, sizeof(g_family_msg_text) - 1);
    }
    fclose(fp);
}

static void render_message_page(void)
{
    if (!g_page) return;
    uint16_t bg = RGB565(5, 9, 18);
    uint16_t accent = RGB565(80, 200, 255);
    uint16_t txt = RGB565(240, 246, 255);
    uint16_t dim = RGB565(150, 175, 205);
    ui_fill_rect(0, 0, LS_W, LS_H, bg);
    ui_draw_rainbow_bar(24, 5, 752, 5);
    ui_draw_text(32, 20, "家庭留言", 30, accent);
    if (g_family_msg_from[0]) {
        char frombuf[120];
        snprintf(frombuf, sizeof(frombuf), "来自：%s", g_family_msg_from);
        ui_draw_text(210, 30, frombuf, 18, dim);
    }
    ui_fill_rect(40, 92, 720, 310, RGB565(15, 25, 42));
    ui_frame_rect(40, 92, 720, 310, RGB565(38, 58, 88));

    char lines[6][256];
    int lc = 0;
    memset(lines, 0, sizeof(lines));
    const unsigned char *p = (const unsigned char *)g_family_msg_text;
    char cur[256] = {0};
    int curlen = 0;
    while (*p && lc < 6) {
        const unsigned char *start = p;
        uint32_t cp = ui_utf8_next(&p);
        if (!cp) break;
        int bytes = (int)(p - start);
        if (bytes <= 0 || bytes > 4) break;
        if (cp == '\r') continue;
        if (cp == '\n') {
            if (curlen > 0) {
                strncpy(lines[lc], cur, sizeof(lines[lc]) - 1);
                lc++;
                cur[0] = '\0';
                curlen = 0;
            }
            continue;
        }
        if (curlen + bytes >= (int)sizeof(cur)) break;
        memcpy(cur + curlen, start, bytes);
        curlen += bytes;
        cur[curlen] = '\0';
        if (ui_text_width(cur, 30) > 680 && curlen > bytes) {
            curlen -= bytes;
            cur[curlen] = '\0';
            strncpy(lines[lc], cur, sizeof(lines[lc]) - 1);
            lc++;
            memcpy(cur, start, bytes);
            curlen = bytes;
            cur[curlen] = '\0';
        }
    }
    if (curlen > 0 && lc < 6) {
        strncpy(lines[lc], cur, sizeof(lines[lc]) - 1);
        lc++;
    }
    int y = 124;
    for (int i = 0; i < lc; i++) {
        ui_draw_text(70, y, lines[i], 30, txt);
        y += 46;
    }
    ui_draw_text_centered(400, 444, "轻触屏幕关闭", 18, dim);
}

static void render_message_ui(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) {
        int back = g_clock_front ^ 1;
        fb_select_page(back);
        render_message_page();
        fb_write_pan_page(back);
        g_clock_front = back;
        return;
    }
    fb_select_page(0);
    render_message_page();
    memcpy((uint8_t *)g_fb + PAGE_BYTES, g_fb, PAGE_BYTES);
}

static int enter_message(void)
{
    if (g_state == ST_NORMAL || g_state == ST_SCREEN_OFF) {
        if (fb_open() != 0) return -1;
        if (fb_backup_save() != 0) return -1;
        int pid = find_pid_by_comm("launcher");
        if (pid <= 0) { fb_backup_free(); return -1; }
        int64_t wd = launcher_watchdog_remaining_ms(pid, "launcher");
        if (wd >= 0 && wd < 15000) { fb_backup_free(); return -2; }
        grab_inputs(1);
        int dummy = 0;
        drain_inputs(&dummy);
        if (dummy) {
            drain_inputs(&dummy);
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        if (kill(pid, SIGSTOP) != 0) {
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        wait_launcher_stopped(pid, 200);
        g_launcher_pid = pid;
        launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
        applist_watchdog_extend_all(60000);
        g_all_wd_refresh_ms = mono_ms();
        g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
        if (g_saved_brightness <= 0) g_saved_brightness = 400;
        write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
        write_sysfs_int(BL_POWER, 0);
        g_clock_front = fb_read_pan_page();
        if (g_clock_front < 0) g_clock_front = 0;
    } else if (g_state != ST_CLOCK && g_state != ST_SETTINGS) {
        return -1;
    }
    g_state = ST_MESSAGE;
    g_message_start_ms = mono_ms();
    render_message_ui();
    log_msg("enter MESSAGE from=%s text_len=%d", g_family_msg_from, (int)strlen(g_family_msg_text));
    return 0;
}

/* ---------------- 闹钟 / 番茄闹钟界面（由 alarm 插件触发） ---------------- */
static int chat_http_request(const char *base_url, const char *method, const char *path,
                             const char *json_body, char *out, size_t out_cap);
static int g_alarm_request = 0;
static int g_alarm_hide_request = 0;
static int g_alarm_resume_pending = 0;   /* 闹钟界面因语音唤醒暂时让出，语音结束后回到闹钟 */
static uint64_t g_alarm_return_due_ms = 0;
static char g_alarm_title[96] = "";
static char g_alarm_text[192] = "";
static uint64_t g_alarm_ui_ms = 0;
static uint64_t g_alarm_touch_guard_ms = 0;
static int g_alarm_minutes = 25;
static int g_pomo_state = 0;   /* 0=空闲 1=运行中 2=已暂停 */
static int g_pomo_mode = 0;    /* 0=倒计时 1=正计时 */
static int g_alarm_row_ids[6] = {0,0,0,0,0,0};
static int g_alarm_row_count = 0;
#define ALARM_BTN_START_X 44
#define ALARM_BTN_START_Y 346
#define ALARM_BTN_START_W 154
#define ALARM_BTN_START_H 48
#define ALARM_BTN_RESET_X 212
#define ALARM_BTN_RESET_Y 346
#define ALARM_BTN_RESET_W 154
#define ALARM_BTN_RESET_H 48
#define ALARM_BTN_MINUS_X 48
#define ALARM_BTN_MINUS_Y 194
#define ALARM_BTN_MINUS_W 44
#define ALARM_BTN_MINUS_H 44
#define ALARM_BTN_PLUS_X 318
#define ALARM_BTN_PLUS_Y 194
#define ALARM_BTN_PLUS_W 44
#define ALARM_BTN_PLUS_H 44

static void alarm_local_post_body(const char *path, const char *body)
{
    char out[320];
    chat_http_request("http://127.0.0.1:8080", "POST", path, body ? body : "{}", out, sizeof(out));
}

static void alarm_local_post(const char *path)
{
    alarm_local_post_body(path, "{}");
}

static void alarm_ui_load(int *ring, char *rtitle, int rtsz, char *rtext, int rxsz,
                          char lines[6][160], int line_ids[6],
                          char line_kinds[6][16], char line_names[6][96], int line_days[6],
                          long *pomo_rem, long *pomo_elapsed,
                          int *pomo_mode, int *pomo_state, char *pomo_title, int ptsz)
{
    *ring = 0;
    *pomo_rem = 0;
    *pomo_elapsed = 0;
    *pomo_mode = 0;
    *pomo_state = 0;
    rtitle[0] = '\0';
    rtext[0] = '\0';
    pomo_title[0] = '\0';
    for (int i = 0; i < 6; i++) {
        lines[i][0] = '\0'; line_ids[i] = 0;
        line_kinds[i][0] = '\0'; line_names[i][0] = '\0'; line_days[i] = -1;
    }
    FILE *f = fopen("/tmp/alarm_ui.txt", "r");
    if (!f) return;
    char line[200];
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (strncmp(line, "ring=", 5) == 0) *ring = atoi(line + 5) ? 1 : 0;
        else if (strncmp(line, "ring_title=", 11) == 0) snprintf(rtitle, (size_t)rtsz, "%s", line + 11);
        else if (strncmp(line, "ring_text=", 10) == 0) snprintf(rtext, (size_t)rxsz, "%s", line + 10);
        else if (strncmp(line, "pomo_rem=", 9) == 0) *pomo_rem = atol(line + 9);
        else if (strncmp(line, "pomo_elapsed=", 13) == 0) *pomo_elapsed = atol(line + 13);
        else if (strncmp(line, "pomo_mode=", 10) == 0) *pomo_mode = atoi(line + 10);
        else if (strncmp(line, "pomo_state=", 11) == 0) *pomo_state = atoi(line + 11);
        else if (strncmp(line, "pomo_title=", 11) == 0) snprintf(pomo_title, (size_t)ptsz, "%s", line + 11);
        else if (strncmp(line, "line_id", 7) == 0) {
            int idx = atoi(line + 7) - 1;
            char *eq = strchr(line, '=');
            if (idx >= 0 && idx < 6 && eq) line_ids[idx] = atoi(eq + 1);
        }
        else if (strncmp(line, "line_kind", 9) == 0) {
            int idx = atoi(line + 9) - 1;
            char *eq = strchr(line, '=');
            if (idx >= 0 && idx < 6 && eq) snprintf(line_kinds[idx], 16, "%s", eq + 1);
        }
        else if (strncmp(line, "line_name", 9) == 0) {
            int idx = atoi(line + 9) - 1;
            char *eq = strchr(line, '=');
            if (idx >= 0 && idx < 6 && eq) snprintf(line_names[idx], 96, "%s", eq + 1);
        }
        else if (strncmp(line, "line_days", 9) == 0) {
            int idx = atoi(line + 9) - 1;
            char *eq = strchr(line, '=');
            if (idx >= 0 && idx < 6) line_days[idx] = eq ? atoi(eq + 1) : -1;
        }
        else if (strncmp(line, "line", 4) == 0) {
            int idx = atoi(line + 4) - 1;
            char *eq = strchr(line, '=');
            if (idx >= 0 && idx < 6 && eq) snprintf(lines[idx], 160, "%s", eq + 1);
        }
    }
    fclose(f);
    if (g_alarm_title[0]) snprintf(rtitle, (size_t)rtsz, "%s", g_alarm_title);
    if (g_alarm_text[0]) snprintf(rtext, (size_t)rxsz, "%s", g_alarm_text);
}

static void ui_draw_text_clip(int x, int y, const char *s, int size, uint16_t color, int maxw)
{
    char buf[192];
    snprintf(buf, sizeof(buf), "%s", s ? s : "");
    while (strlen(buf) > 0 && ui_text_width(buf, size) > maxw) {
        size_t n = strlen(buf);
        if (n == 0) break;
        buf[--n] = '\0';
        while (n > 0 && (((unsigned char)buf[n - 1]) & 0xC0) == 0x80) buf[--n] = '\0';
    }
    ui_draw_text(x, y, buf, size, color);
}

static void render_alarm_page(void)
{
    if (!g_page) return;
    uint16_t c_bg = RGB565(255, 247, 252);
    uint16_t c_top = RGB565(255, 255, 255);
    uint16_t c_ink = RGB565(52, 62, 92);
    uint16_t c_dim = RGB565(132, 145, 172);
    uint16_t c_pink = RGB565(255, 128, 170);
    uint16_t c_pink_soft = RGB565(255, 224, 236);
    uint16_t c_mint = RGB565(72, 202, 178);
    uint16_t c_mint_soft = RGB565(214, 248, 240);
    uint16_t c_blue = RGB565(115, 178, 252);
    uint16_t c_blue_soft = RGB565(222, 238, 255);
    uint16_t c_yellow = RGB565(255, 196, 92);
    uint16_t c_yellow_soft = RGB565(255, 241, 208);
    uint16_t c_purple = RGB565(164, 144, 248);
    uint16_t c_card = RGB565(255, 255, 255);
    uint16_t c_line = RGB565(232, 238, 247);
    uint16_t c_row = RGB565(248, 250, 255);
    uint16_t c_hot = RGB565(255, 82, 112);
    uint16_t c_hot_bg = RGB565(255, 236, 240);
    uint16_t c_hot_line = RGB565(255, 170, 190);

    int ring = 0;
    long pomo_rem = 0, pomo_elapsed = 0;
    int pomo_mode = 0, pomo_state = 0;
    char rtitle[96], rtext[192], lines[6][160], pomo_title[80];
    int line_ids[6], line_days[6];
    char line_kinds[6][16], line_names[6][96];
    alarm_ui_load(&ring, rtitle, sizeof(rtitle), rtext, sizeof(rtext), lines, line_ids,
                  line_kinds, line_names, line_days,
                  &pomo_rem, &pomo_elapsed, &pomo_mode, &pomo_state,
                  pomo_title, sizeof(pomo_title));

    ui_fill_rect(0, 0, LS_W, LS_H, c_bg);
    ui_draw_rainbow_bar(24, 5, 752, 5);
    ui_round_panel(20, 12, 760, 64, 16, c_top, c_line);
    ui_fill_circle(42, 44, 16, c_pink_soft);
    ui_fill_circle(42, 44, 10, c_pink);
    ui_fill_circle(42, 40, 4, c_top);
    ui_draw_text(70, 18, ring ? "小智闹钟提醒" : "小智闹钟", 25, c_ink);
    ui_draw_text(70, 51, ring ? "时间到了，轻触屏幕关闭提醒" : "番茄专注 · 已定时内容 · 点顶部栏返回", 13, c_dim);

    if (ring) {
        g_pomo_state = 0;
        ui_round_panel(64, 110, 672, 300, 26, c_card, c_pink_soft);
        ui_fill_circle(LS_W / 2, 192, 52, c_yellow_soft);
        ui_fill_circle(LS_W / 2, 192, 38, c_yellow);
        ui_draw_text_centered(LS_W / 2, 172, "!", 40, c_ink);
        if (rtitle[0]) ui_draw_text_centered(LS_W / 2, 264, rtitle, 31, c_ink);
        if (rtext[0]) ui_draw_text_centered(LS_W / 2, 314, rtext, 18, c_dim);
        ui_round_panel(278, 358, 244, 38, 19, c_pink_soft, c_pink);
        ui_draw_text_centered(LS_W / 2, ui_text_top_center(358, 38, 17), "轻触屏幕关闭闹钟提醒", 17, c_ink);
        return;
    }

    ui_fill_circle(766, 110, 8, c_pink_soft);
    ui_fill_circle(778, 136, 4, c_yellow_soft);
    ui_fill_circle(20, 438, 7, c_mint_soft);

    /* 左侧卡片：番茄专注 / 正计时 */
    ui_round_panel(24, 92, 362, 366, 24, c_card, c_line);
    int cx = 205, cy = 212;
    g_pomo_state = pomo_state;
    g_pomo_mode = pomo_mode;
    int active = (pomo_state != 0);
    int paused = (pomo_state == 2);
    int countup = (pomo_mode == 1);
    long show_val = countup ? pomo_elapsed : pomo_rem;
    uint16_t ring_bg = active ? (paused ? c_yellow_soft : c_pink_soft) : c_blue_soft;
    uint16_t ring_fg = active ? (paused ? c_yellow : c_pink) : c_blue;
    ui_fill_circle(cx, cy, 94, ring_bg);
    ui_fill_circle(cx, cy, 86, ring_fg);
    ui_fill_circle(cx, cy, 78, c_card);
    char timebuf[24];
    if (active) {
        if (show_val >= 3600)
            snprintf(timebuf, sizeof(timebuf), "%ld:%02ld:%02ld", show_val / 3600, (show_val % 3600) / 60, show_val % 60);
        else
            snprintf(timebuf, sizeof(timebuf), "%02ld:%02ld", show_val / 60, show_val % 60);
    } else {
        snprintf(timebuf, sizeof(timebuf), "%02d:00", g_alarm_minutes);
    }
    const char *top_label = active ? (paused ? "已暂停" : (countup ? "正计时中" : "专注中"))
                                   : (g_alarm_minutes == 0 ? "正计时" : "番茄专注");
    ui_draw_text_centered(cx, cy - 44, top_label, 16, active ? ring_fg : c_blue);
    ui_draw_text_centered(cx, cy - 18, timebuf, (active && show_val >= 3600) ? 28 : 42, c_ink);
    {
        char sub[80];
        if (active) {
            if (paused) snprintf(sub, sizeof(sub), "%s · 已暂停", pomo_title[0] ? pomo_title : (countup ? "正计时" : "倒计时"));
            else snprintf(sub, sizeof(sub), "%s", pomo_title[0] ? pomo_title : (countup ? "正计时中" : "倒计时进行中"));
        } else if (g_alarm_minutes == 0) {
            snprintf(sub, sizeof(sub), "从 0 开始正计时");
        } else {
            snprintf(sub, sizeof(sub), "共 %d 分钟", g_alarm_minutes);
        }
        int sw = ui_text_width(sub, 14);
        ui_draw_text(cx - sw / 2, cy + 32, sub, 14, c_dim);
    }
    /* 圆形 -5 / +5 按钮（仅空闲时可调时长，0 表示正计时） */
    ui_round_panel(ALARM_BTN_MINUS_X, ALARM_BTN_MINUS_Y, ALARM_BTN_MINUS_W, ALARM_BTN_MINUS_H, 20,
                   active ? c_row : c_blue_soft, active ? c_line : c_blue);
    ui_draw_text_centered(ALARM_BTN_MINUS_X + ALARM_BTN_MINUS_W / 2,
                          ui_text_top_center(ALARM_BTN_MINUS_Y, ALARM_BTN_MINUS_H, 23), "-", 23,
                          active ? c_dim : c_ink);
    ui_round_panel(ALARM_BTN_PLUS_X, ALARM_BTN_PLUS_Y, ALARM_BTN_PLUS_W, ALARM_BTN_PLUS_H, 20,
                   active ? c_row : c_yellow_soft, active ? c_line : c_yellow);
    ui_draw_text_centered(ALARM_BTN_PLUS_X + ALARM_BTN_PLUS_W / 2,
                          ui_text_top_center(ALARM_BTN_PLUS_Y, ALARM_BTN_PLUS_H, 23), "+", 23,
                          active ? c_dim : c_ink);
    /* 左侧：开始 / 继续；运行中仅显示状态。右侧：暂停与归零共用同一按钮 */
    ui_round_panel(ALARM_BTN_START_X, ALARM_BTN_START_Y, ALARM_BTN_START_W, ALARM_BTN_START_H, 15,
                   active && !paused ? c_row : c_mint_soft, active && !paused ? c_line : c_mint);
    {
        const char *sb = active ? (paused ? "继续" : "计时中") : (g_alarm_minutes == 0 ? "开始计时" : "开始专注");
        ui_draw_text_centered(ALARM_BTN_START_X + ALARM_BTN_START_W / 2,
                              ui_text_top_center(ALARM_BTN_START_Y, ALARM_BTN_START_H, 18), sb, 18,
                              active && !paused ? c_dim : c_ink);
    }
    int right_is_pause = (pomo_state == 1);
    ui_round_panel(ALARM_BTN_RESET_X, ALARM_BTN_RESET_Y, ALARM_BTN_RESET_W, ALARM_BTN_RESET_H, 15,
                   right_is_pause ? c_yellow_soft : c_pink_soft, right_is_pause ? c_yellow : c_pink);
    ui_draw_text_centered(ALARM_BTN_RESET_X + ALARM_BTN_RESET_W / 2,
                          ui_text_top_center(ALARM_BTN_RESET_Y, ALARM_BTN_RESET_H, 18),
                          right_is_pause ? "暂停" : "归零", 18, c_ink);
    ui_draw_text_centered(201, 412, "-/+ 调时长(0=正计时) · 右键 暂停/归零", 13, c_dim);

    /* 右侧卡片：已定时内容 */
    ui_round_panel(404, 92, 372, 366, 24, c_card, c_line);
    ui_fill_circle(432, 121, 6, c_pink);
    ui_draw_text(448, 107, "已定时内容", 20, c_ink);
    ui_fill_rect(428, 145, 324, 1, c_line);
    uint16_t dots[5] = { c_pink, c_mint, c_blue, c_yellow, c_purple };
    uint16_t dot_bg[5] = { c_pink_soft, c_mint_soft, c_blue_soft, c_yellow_soft, RGB565(234, 228, 255) };
    int shown = 0;
    g_alarm_row_count = 0;
    for (int i = 0; i < 6; i++) {
        if (!lines[i][0]) continue;
        int y = 154 + shown * 46;
        ui_round_panel(420, y, 340, 40, 12, (shown == 0) ? dot_bg[0] : c_row, c_line);
        ui_fill_circle(440, y + 20, 8, dot_bg[shown % 5]);
        ui_fill_circle(440, y + 20, 4, dots[shown % 5]);
        if (strcmp(line_kinds[i], "annual") == 0 && line_days[i] >= 0) {
            const char *nm = line_names[i][0] ? line_names[i] : lines[i];
            int nm_size = 15;
            ui_draw_text_clip(458, ui_text_top_center(y, 40, nm_size), nm, nm_size, c_ink, 104);
            int nmw = ui_text_width(nm, nm_size);
            if (nmw > 104) nmw = 104;
            int x2 = 458 + nmw + 6;
            if (line_days[i] == 0) {
                int bw = 66;
                if (x2 + bw > 696) bw = 696 - x2;
                if (bw < 30) bw = 30;
                ui_round_panel(x2, y + 6, bw, 28, 14, c_hot_bg, c_hot_line);
                ui_draw_text_centered(x2 + bw / 2, ui_text_top_center(y + 6, 28, 16), "今天", 16, c_hot);
            } else {
                ui_draw_text(x2, y + 13, "还有", 12, c_dim);
                int w1 = ui_text_width("还有", 12);
                char dnum[16];
                snprintf(dnum, sizeof(dnum), "%d", line_days[i]);
                int numw = ui_text_width(dnum, 21);
                int dayw = ui_text_width("天", 12);
                int bx = x2 + w1 + 4;
                int bw = numw + dayw + 14;
                if (bx + bw > 696) bw = 696 - bx;
                if (bw < 30) bw = 30;
                ui_round_panel(bx, y + 5, bw, 30, 15, c_hot_bg, c_hot_line);
                ui_draw_text(bx + 7, y + 7, dnum, 21, c_hot);
                ui_draw_text(bx + 7 + numw + 2, y + 13, "天", 12, c_hot);
            }
        } else {
            ui_draw_text_clip(458, ui_text_top_center(y, 40, 17), lines[i], 17, c_ink, 236);
        }
        /* 每行右侧删除按钮（点击后单独删除该定时） */
        if (line_ids[i] > 0) {
            ui_round_panel(704, y + 5, 42, 30, 10, c_pink_soft, c_pink);
            ui_draw_text_centered(725, ui_text_top_center(y + 5, 30, 14), "删", 14, c_ink);
        }
        g_alarm_row_ids[shown] = line_ids[i];
        shown++;
    }
    g_alarm_row_count = shown;
    if (!shown) {
        ui_fill_circle(590, 222, 36, c_blue_soft);
        ui_fill_circle(590, 222, 13, c_blue);
        ui_draw_text_centered(590, 270, "还没有定时内容", 20, c_ink);
        ui_draw_text_centered(590, 302, "用语音或网页添加闹钟/提醒", 14, c_dim);
    } else if (shown < 4) {
        ui_round_panel(420, 364, 340, 52, 14, c_yellow_soft, c_yellow);
        ui_draw_text_centered(590, 374, "语音也可以添加", 15, c_ink);
        ui_draw_text_centered(590, 396, "例如：设一个明天早上七点的闹钟", 12, c_dim);
    }
    {
        char hint[64];
        snprintf(hint, sizeof(hint), "已显示 %d 项 · 点顶部栏返回", shown);
        ui_draw_text_centered(590, 432, hint, 13, c_dim);
    }
}

static void render_alarm_ui(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) {
        int back = g_clock_front ^ 1;
        fb_select_page(back);
        render_alarm_page();
        fb_write_pan_page(back);
        g_clock_front = back;
        return;
    }
    fb_select_page(0);
    render_alarm_page();
    memcpy((uint8_t *)g_fb + PAGE_BYTES, g_fb, PAGE_BYTES);
}

static int enter_alarm(void)
{
    int from_screen_off = (g_state == ST_SCREEN_OFF);
    int from_home = (g_state == ST_HOME);
    int from_clock = (g_state == ST_CLOCK);
    if (g_state == ST_NORMAL || g_state == ST_SCREEN_OFF) {
        if (fb_open() != 0) return -1;
        if (fb_backup_save() != 0) return -1;
        int pid = find_pid_by_comm("launcher");
        if (pid <= 0) { fb_backup_free(); return -1; }
        int64_t wd = launcher_watchdog_remaining_ms(pid, "launcher");
        if (wd >= 0 && wd < 15000) { fb_backup_free(); return -2; }
        grab_inputs(1);
        int dummy = 0;
        drain_inputs(&dummy);
        if (dummy) {
            drain_inputs(&dummy);
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        if (kill(pid, SIGSTOP) != 0) {
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        wait_launcher_stopped(pid, 200);
        g_launcher_pid = pid;
        launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
        applist_watchdog_extend_all(60000);
        g_all_wd_refresh_ms = mono_ms();
        g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
        if (g_saved_brightness <= 0) g_saved_brightness = 400;
        write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
        write_sysfs_int(BL_POWER, 0);
        g_clock_front = fb_read_pan_page();
        if (g_clock_front < 0) g_clock_front = 0;
    } else if (g_state != ST_CLOCK && g_state != ST_SETTINGS && g_state != ST_MESSAGE && g_state != ST_CHAT && g_state != ST_HOME) {
        return -1;
    }
    if (g_state == ST_CLOCK || g_state == ST_SETTINGS || g_state == ST_MESSAGE || g_state == ST_HOME) {
        /* already have clock/launcher paused context */
        if (from_home) { write_sysfs_int(BL_POWER, 0); set_key_backlight(1); }
    }
    g_state = ST_ALARM;
    g_alarm_from_screen_off = from_screen_off;
    g_alarm_from_home = from_home;
    g_alarm_from_clock = from_clock;
    g_alarm_swipe_dir = 0;
    g_alarm_resume_pending = 0;
    g_alarm_return_due_ms = 0;
    g_alarm_ui_ms = mono_ms();
    g_alarm_touch_guard_ms = mono_ms() + 250;
    g_abs_tap_armed = 0;
    g_abs_tap_ready = 0;
    g_tap_pending = 0;
    render_alarm_ui();
    log_msg("enter ALARM");
    return 0;
}

/* ---------------- 收音机界面（网络电台，主题参考闹钟） ---------------- */
#define RADIOCTL_PATH "/var/upgrade/radioctl"
#define RADIO_PAGE_SIZE 12   /* 每页可见 12 个（2 列 × 6 行），超出部分上下滑动滚动 */
#define RADIO_CAT_COUNT 6
#define RADIO_PAGE_COUNT (RADIO_CAT_COUNT + 1)
#define RADIO_FAV_PAGE 0
#define RADIO_STATION_COUNT 116
#define RADIO_FAV_PATH "/var/upgrade/clock/radio_favs.conf"
typedef struct {
    const char *name;
    const char *short_name;
    const char *sub;
    const char *url;
} radio_station_t;

static const char *g_radio_page_titles[RADIO_PAGE_COUNT] = {
    "我的收藏",
    "央广·国家台",
    "新闻资讯",
    "音乐广播",
    "交通广播",
    "综合·生活",
    "文艺生活",
};
static const int g_radio_page_start[RADIO_CAT_COUNT] = { 0, 17, 36, 56, 81, 100 };
static const int g_radio_page_count[RADIO_CAT_COUNT] = { 17, 19, 20, 25, 19, 16 };

static const radio_station_t g_radio_stations[RADIO_STATION_COUNT] = {
    { "中国之声", "中国之声", "新闻综合 · 国家电台", "http://ngcdn001.cnr.cn/live/zgzs/index.m3u8" }, /* 0 */
    { "经济之声", "经济之声", "财经资讯 · 深度解读", "http://ngcdn001.cnr.cn/live/jjzs/index.m3u8" },
    { "音乐之声", "音乐之声", "流行音乐 · 金曲相伴", "http://ngcdn001.cnr.cn/live/yyzs/index.m3u8" },
    { "经典音乐", "经典音乐", "经典音乐广播 101.8", "http://ngcdn001.cnr.cn/live/dszs/index.m3u8" },
    { "文艺之声", "文艺之声", "文化娱乐 · 相声评书", "http://ngcdn001.cnr.cn/live/wyzs/index.m3u8" },
    { "老年之声", "老年之声", "健康生活 · 戏曲养生", "http://ngcdn001.cnr.cn/live/lnzs/index.m3u8" },
    { "乡村之声", "乡村之声", "三农资讯 · 乡土乡情", "http://ngcdn001.cnr.cn/live/xczs/index.m3u8" },
    { "中华之声", "中华之声", "两岸资讯 · 文化亲缘", "http://ngcdn001.cnr.cn/live/zhzs/index.m3u8" },
    { "华夏之声", "华夏之声", "港澳资讯 · 文化交融", "http://ngcdn001.cnr.cn/live/hxzs/index.m3u8" },
    { "神州之声", "神州之声", "两岸乡音 · 华语传播", "http://ngcdn001.cnr.cn/live/szzs/index.m3u8" },
    { "香港之声", "香港之声", "香港资讯 · 湾区生活", "http://ngcdn001.cnr.cn/live/xgzs/index.m3u8" },
    { "藏语广播", "藏语广播", "雪域乡音 · 藏语节目", "http://ngcdn001.cnr.cn/live/zygb/index.m3u8" },
    { "CRI环球", "环球资讯", "CRI 环球资讯广播 FM90.5", "http://sk.cri.cn/905.m3u8" },
    { "CRI新闻", "CRI新闻", "CRI NEWS Plus AM1008", "http://sk.cri.cn/am846.m3u8" },
    { "中文环球", "中文环球", "CRI 中文环球广播", "http://sk.cri.cn/hyhq.m3u8" },
    { "南海之声", "南海之声", "CRI 南海之声", "http://sk.cri.cn/nhzs.m3u8" },
    { "海峡飞虹", "海峡飞虹", "CRI 海峡飞虹", "http://sk.cri.cn/hxfh.m3u8" },
    { "石家庄", "石家庄", "石家庄新闻广播 FM88.2", "http://live.xmcdn.com/live/502/64.m3u8" }, /* 17 */
    { "南通新闻", "南通新闻", "南通新闻广播 FM97.0", "http://live.xmcdn.com/live/739/64.m3u8" },
    { "江苏新闻", "江苏新闻", "江苏新闻广播 FM93.7", "http://live.xmcdn.com/live/534/64.m3u8" },
    { "浙江之声", "浙江之声", "浙江之声 FM88", "http://live.xmcdn.com/live/633/64.m3u8" },
    { "广东新闻", "广东新闻", "广东新闻广播 FM91.4", "http://live.xmcdn.com/live/245/64.m3u8" },
    { "湖南新闻", "湖南新闻", "湖南新闻综合广播", "http://satellitepull.cnr.cn/live/wx32hunxwgb/playlist.m3u8" },
    { "福建新闻", "福建新闻", "福建新闻广播", "http://live.xmcdn.com/live/792/64.m3u8" },
    { "杭州新闻", "杭州新闻", "杭州新闻广播 FM89", "http://live.xmcdn.com/live/646/64.m3u8" },
    { "温州新闻", "温州新闻", "温州新闻广播 FM94.9", "http://live.xmcdn.com/live/655/64.m3u8" },
    { "苏州新闻", "苏州新闻", "苏州新闻广播 FM91.1", "http://live.xmcdn.com/live/63/64.m3u8" },
    { "潍坊新闻", "潍坊新闻", "潍坊新闻广播 FM100.2", "http://live.xmcdn.com/live/849/64.m3u8" },
    { "郑州新闻", "郑州新闻", "郑州新闻广播 FM98.6", "http://live.xmcdn.com/live/470/64.m3u8" },
    { "衡阳新闻", "衡阳新闻", "衡阳新闻广播 FM98.9", "http://live.xmcdn.com/live/1185/64.m3u8" },
    { "广西新闻", "广西新闻", "广西新闻910 FM91.0", "http://live.xmcdn.com/live/299/64.m3u8" },
    { "运城新闻", "运城新闻", "运城新闻综合广播 FM93.2", "http://live.xmcdn.com/live/1252/64.m3u8" },
    { "江西新闻", "江西新闻", "江西综合新闻广播", "http://satellitepull.cnr.cn/live/wx32jiangxxwgb/playlist.m3u8" },
    { "湖北之声", "湖北之声", "湖北之声新闻综合广播", "http://satellitepull.cnr.cn/live/wx32hubzsgb/playlist.m3u8" },
    { "安徽新闻", "安徽新闻", "安徽综合广播", "http://satellitepull.cnr.cn/live/wxahxxgb/playlist.m3u8" },
    { "湖北经济", "湖北经济", "湖北经济资讯广播 FM99.8", "http://satellitepull.cnr.cn/live/wx32hubjjgb/playlist.m3u8" },
    { "动感101", "动感101", "上海动感101 FM101.7", "http://live.xmcdn.com/live/53/64.m3u8" }, /* 36 */
    { "经典947", "经典947", "上海经典947 FM94.7", "http://live.xmcdn.com/live/54/64.m3u8" },
    { "广东音乐", "广东音乐", "广东音乐之声 FM99.3", "http://satellitepull.cnr.cn/live/wxgdyyzs/playlist.m3u8" },
    { "飞扬971", "飞扬971", "深圳音乐广播飞扬971", "http://satellitepull.cnr.cn/live/wxszfy971/playlist.m3u8" },
    { "江苏音乐", "江苏音乐", "江苏音乐广播 FM89.7", "http://satellitepull.cnr.cn/live/wx32jsyygb/playlist.m3u8" },
    { "浙江音乐", "浙江音乐", "浙江音乐广播 FM96.8", "http://satellitepull.cnr.cn/live/wxzj968/playlist.m3u8" },
    { "湖北经典", "湖北经典", "湖北经典音乐广播", "http://satellitepull.cnr.cn/live/wx32hubyygb/playlist.m3u8" },
    { "安徽音乐", "安徽音乐", "安徽音乐广播", "http://satellitepull.cnr.cn/live/wxahyygb/playlist.m3u8" },
    { "海南音乐", "海南音乐", "海南音乐广播 FM94.5", "http://satellitepull.cnr.cn/live/wxhainyygb/playlist.m3u8" },
    { "贵州音乐", "贵州音乐", "贵州音乐广播", "http://satellitepull.cnr.cn/live/wx32gzyygb/playlist.m3u8" },
    { "重庆音乐", "重庆音乐", "重庆音乐广播 FM88.1", "http://live.xmcdn.com/live/131/64.m3u8" },
    { "西安音乐", "西安音乐", "西安音乐广播 FM93.1", "http://live.xmcdn.com/live/1442/64.m3u8" },
    { "河北音乐", "河北音乐", "河北音乐广播 FM102.4", "http://live.xmcdn.com/live/494/64.m3u8" },
    { "沈阳音乐", "沈阳音乐", "沈阳音乐广播 FM98.6", "http://live.xmcdn.com/live/329/64.m3u8" },
    { "云南音乐", "云南音乐", "云南音乐广播 FM97", "http://live.xmcdn.com/live/904/64.m3u8" },
    { "广西音乐", "广西音乐", "广西音乐台 FM95.0", "http://live.xmcdn.com/live/301/64.m3u8" },
    { "山东音乐", "山东音乐", "山东音乐广播 FM99.1", "http://live.xmcdn.com/live/794/64.m3u8" },
    { "江苏流行", "江苏流行", "江苏经典流行音乐广播", "http://satellitepull.cnr.cn/live/wx32jsjdlxyy/playlist.m3u8" },
    { "苏州音乐", "苏州音乐", "苏州音乐广播 FM94.8", "http://live.xmcdn.com/live/65/64.m3u8" },
    { "烟台音乐", "烟台音乐", "烟台音乐广播", "http://live.xmcdn.com/live/2716/64.m3u8" },
    { "北京交通", "北京交通", "北京交通广播 FM103.9", "http://live.xmcdn.com/live/93/64.m3u8" }, /* 56 */
    { "上海交通", "上海交通", "上海交通广播 FM105.7", "http://live.xmcdn.com/live/59/64.m3u8" },
    { "羊城交通", "羊城交通", "广东羊城交通广播 FM105.2", "http://live.xmcdn.com/live/248/64.m3u8" },
    { "深圳私家车", "深圳私家", "深圳私家车广播 FM94.2", "http://live.xmcdn.com/live/265/64.m3u8" },
    { "江苏交通", "江苏交通", "江苏交通广播 FM101.1", "http://live.xmcdn.com/live/536/64.m3u8" },
    { "浙江交通", "浙江交通", "浙江交通之声 FM93", "http://live.xmcdn.com/live/634/64.m3u8" },
    { "苏州交通", "苏州交通", "苏州交通广播 FM104.8", "http://live.xmcdn.com/live/64/64.m3u8" },
    { "南通交通", "南通交通", "南通交通广播 FM92.9", "http://live.xmcdn.com/live/741/64.m3u8" },
    { "洛阳交通", "洛阳交通", "洛阳交通广播", "http://live.xmcdn.com/live/492/64.m3u8" },
    { "楚天交通", "楚天交通", "湖北楚天交通广播 FM92.7", "http://satellitepull.cnr.cn/live/wx32hubctjtgb/playlist.m3u8" },
    { "湖南交通", "湖南交通", "湖南交通广播", "http://satellitepull.cnr.cn/live/wx32hunjtgb/playlist.m3u8" },
    { "西安交通", "西安交通", "西安交通广播 FM104.3", "http://live.xmcdn.com/live/1371/64.m3u8" },
    { "保定交通", "保定交通", "保定交通广播 FM104.8", "http://live.xmcdn.com/live/517/64.m3u8" },
    { "石家庄交通", "石家庄", "石家庄交通广播 FM94.6", "http://live.xmcdn.com/live/505/64.m3u8" },
    { "太原交通", "太原交通", "太原交通广播 FM107", "http://live.xmcdn.com/live/883/64.m3u8" },
    { "运城交通", "运城交通", "运城交通文艺广播 FM101.9", "http://live.xmcdn.com/live/1251/64.m3u8" },
    { "黑龙江交通", "黑龙江", "黑龙江交通广播", "http://satellitepull.cnr.cn/live/wx32hljjtgb/playlist.m3u8" },
    { "杭州交通", "杭州交通", "杭州交通广播 FM91.8", "http://live.xmcdn.com/live/632/64.m3u8" },
    { "浙江城市", "浙江城市", "浙江城市之声 FM107", "http://live.xmcdn.com/live/638/64.m3u8" },
    { "温州交通", "温州交通", "温州交通广播 FM103.9", "http://live.xmcdn.com/live/641/64.m3u8" },
    { "潍坊交通", "潍坊交通", "潍坊私家车广播 FM93.3", "http://live.xmcdn.com/live/841/64.m3u8" },
    { "衡阳交通", "衡阳交通", "衡阳交通广播 FM101.8", "http://live.xmcdn.com/live/1181/64.m3u8" },
    { "四川交通", "四川交通", "四川交通广播", "http://live.xmcdn.com/live/752/64.m3u8" },
    { "重庆交通", "重庆交通", "重庆交通广播 FM95.5", "http://live.xmcdn.com/live/130/64.m3u8" },
    { "福建交通", "福建交通", "福建交通广播 FM100.7", "http://live.xmcdn.com/live/790/64.m3u8" },
    { "北京城市", "北京城市", "北京城市广播 FM107.3", "http://live.xmcdn.com/live/97/64.m3u8" }, /* 81 */
    { "上海电台", "上海电台", "上海人民广播电台 FM93.4", "http://live.xmcdn.com/live/58/64.m3u8" },
    { "重庆都市", "重庆都市", "重庆都市广播 FM93.8", "http://live.xmcdn.com/live/132/64.m3u8" },
    { "珠江经济", "珠江经济", "广东珠江经济台 FM97.4", "http://live.xmcdn.com/live/252/64.m3u8" },
    { "广州新闻", "广州新闻", "广州新闻电台 FM96.2", "http://live.xmcdn.com/live/256/64.m3u8" },
    { "杭州综合", "杭州综合", "杭州综合广播 FM90.7", "http://live.xmcdn.com/live/1845/64.m3u8" },
    { "秦皇岛", "秦皇岛", "秦皇岛综合广播 FM89.1", "http://live.xmcdn.com/live/1114/64.m3u8" },
    { "临汾综合", "临汾综合", "临汾综合广播", "http://live.xmcdn.com/live/2514/64.m3u8" },
    { "盘锦综合", "盘锦综合", "盘锦综合广播", "http://live.xmcdn.com/live/348/64.m3u8" },
    { "烟台综合", "烟台综合", "烟台综合广播", "http://live.xmcdn.com/live/2717/64.m3u8" },
    { "洛阳综合", "洛阳综合", "洛阳综合广播", "http://live.xmcdn.com/live/491/64.m3u8" },
    { "南充综合", "南充综合", "南充综合广播", "http://live.xmcdn.com/live/1242/64.m3u8" },
    { "延安综合", "延安综合", "延安综合广播", "http://live.xmcdn.com/live/2699/64.m3u8" },
    { "浙江经济", "浙江经济", "浙江经济广播", "http://satellitepull.cnr.cn/live/wxzjjjgb/playlist.m3u8" },
    { "安徽经济", "安徽经济", "安徽经济广播", "http://satellitepull.cnr.cn/live/wxahjjgb/playlist.m3u8" },
    { "湖南经济", "湖南经济", "湖南经济广播", "http://satellitepull.cnr.cn/live/wx32hunjjgb/playlist.m3u8" },
    { "安徽生活", "安徽生活", "安徽生活广播", "http://satellitepull.cnr.cn/live/wxahshgb/playlist.m3u8" },
    { "江苏健康", "江苏健康", "江苏健康广播", "http://satellitepull.cnr.cn/live/wx32jsjkgb/playlist.m3u8" },
    { "龙广女性", "龙广女性", "黑龙江都市女性广播", "http://satellitepull.cnr.cn/live/wx32hljnxgb/playlist.m3u8" },
    { "上海戏曲", "上海戏曲", "上海戏剧曲艺 AM1197", "http://live.xmcdn.com/live/60/64.m3u8" }, /* 100 */
    { "江苏故事", "江苏故事", "江苏故事广播", "http://satellitepull.cnr.cn/live/wx32jsgsgb/playlist.m3u8" },
    { "安徽评书", "安徽评书", "安徽小说评书广播", "http://satellitepull.cnr.cn/live/wxahxspsgb/playlist.m3u8" },
    { "安徽戏曲", "安徽戏曲", "安徽戏曲广播", "http://satellitepull.cnr.cn/live/wxahxqgb/playlist.m3u8" },
    { "辽宁文艺", "辽宁文艺", "辽宁文艺广播 FM95.9", "http://satellitepull.cnr.cn/live/wxlnwygb/playlist.m3u8" },
    { "贵州故事", "贵州故事", "贵州故事广播", "http://satellitepull.cnr.cn/live/wx32gzgsgb/playlist.m3u8" },
    { "上海沸点", "上海沸点", "上海城市沸点 FM100.1", "http://live.xmcdn.com/live/1236/64.m3u8" },
    { "LoveRadio", "Love", "Love Radio FM103.7", "http://live.xmcdn.com/live/55/64.m3u8" },
    { "城市之音", "城市之音", "四川城市之音 FM102.6", "http://live.xmcdn.com/live/755/64.m3u8" },
    { "南方生活", "南方生活", "广东南方生活广播 FM93.6", "http://live.xmcdn.com/live/249/64.m3u8" },
    { "山东生活", "山东生活", "山东生活广播 MyFM105", "http://live.xmcdn.com/live/802/64.m3u8" },
    { "广西女主", "广西女主", "广西女主播电台 FM97.0", "http://live.xmcdn.com/live/300/64.m3u8" },
    { "广东优悦", "广东优悦", "广东优悦广播 FM105.7", "http://live.xmcdn.com/live/255/64.m3u8" },
    { "中山快乐", "中山快乐", "中山电台快乐888", "http://live.xmcdn.com/live/1191/64.m3u8" },
    { "中山新锐", "中山新锐", "中山电台新锐967", "http://live.xmcdn.com/live/1220/64.m3u8" },
    { "上海浦东", "上海浦东", "上海浦东广播 FM106.5", "http://live.xmcdn.com/live/1239/64.m3u8" },
};

#define RADIO_BTN_FAVLIST_X 590
#define RADIO_BTN_FAVLIST_Y 23
#define RADIO_BTN_FAVLIST_W 186
#define RADIO_BTN_FAVLIST_H 42
#define RADIO_BTN_PREV_X 30
#define RADIO_BTN_PREV_Y 200
#define RADIO_BTN_PREV_W 76
#define RADIO_BTN_PREV_H 68
#define RADIO_BTN_NEXT_X 304
#define RADIO_BTN_NEXT_Y 200
#define RADIO_BTN_NEXT_W 76
#define RADIO_BTN_NEXT_H 68
#define RADIO_BTN_PLAY_X 40
#define RADIO_BTN_PLAY_Y 330
#define RADIO_BTN_PLAY_W 158
#define RADIO_BTN_PLAY_H 56
#define RADIO_BTN_FAVBTN_X 212
#define RADIO_BTN_FAVBTN_Y 330
#define RADIO_BTN_FAVBTN_W 158
#define RADIO_BTN_FAVBTN_H 56

static int g_radio_from_screen_off = 0;
static int g_radio_from_home = 0;
static int g_radio_from_clock = 0;
static int g_radio_sel = 0;
static int g_radio_page = 0;
static int g_radio_phase = 0;       /* 0 未播放 1 连接中 2 播放中 3 已暂停 4 失败 */
static int g_radio_status_code = 5; /* smart_player 原始状态码 */
static int g_radio_active = 0;      /* 本界面已启动播放，退出时需要停止 */
static int g_radio_dimmed = 0;      /* 收音机息屏后台播放中 */
static uint64_t g_radio_last_activity_ms = 0;
static uint64_t g_radio_stop_since_ms = 0;
static int g_radio_saw_playing = 0;
static uint64_t g_radio_play_started_ms = 0;
static uint64_t g_radio_ui_ms = 0;
static uint64_t g_radio_anim_ms = 0;
static uint64_t g_radio_poll_ms = 0;
static int g_radio_vol_hud_pct = -1;
static uint64_t g_radio_vol_hud_until_ms = 0;
static uint64_t g_radio_touch_guard_ms = 0;
static char g_radio_msg[64] = "";
static uint64_t g_radio_msg_until_ms = 0;
static unsigned char g_radio_fav[RADIO_STATION_COUNT];
static int g_radio_fav_loaded = 0;
static int g_radio_fav_list[RADIO_STATION_COUNT];
static int g_radio_fav_n = 0;

static void render_radio_ui(void);
static void render_radio_list_direct(void);
static int radio_page_count_of(int page);
static int radio_page_station(int page, int slot);
static int radio_page_slot_of(int page, int idx);
static int radio_station_category_page(int idx);
static void radio_fav_rebuild(void);
static void radio_fav_load(void);
static void radio_fav_save(void);
static void radio_toggle_favorite(int idx);

/* 运行 radioctl 子进程并带回标准输出；带超时，避免 smart_player 卡住时拖死界面 */
static int radioctl_run(char *const argv[], char *out, int out_sz, int timeout_ms)
{
    if (out && out_sz > 0) out[0] = '\0';
    if (access(RADIOCTL_PATH, X_OK) != 0) return -1;
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        int nfd = open("/dev/null", O_RDWR);
        if (nfd >= 0) {
            dup2(nfd, 0);
            dup2(nfd, 2);
            close(nfd);
        }
        dup2(pfd[1], 1);
        close(pfd[1]);
        char *av[8];
        int ai = 0;
        while (ai < 7 && argv[ai]) { av[ai] = argv[ai]; ai++; }
        av[ai] = NULL;
        execv(RADIOCTL_PATH, av);
        _exit(127);
    }
    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    int total = 0, status = 0, exited = 0;
    uint64_t deadline = mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 1500);
    while (!exited) {
        char buf[128];
        for (;;) {
            ssize_t n = read(pfd[0], buf, sizeof(buf));
            if (n > 0) {
                if (out && out_sz > 0 && total < out_sz - 1) {
                    int cp = (int)n;
                    if (cp > out_sz - 1 - total) cp = out_sz - 1 - total;
                    memcpy(out + total, buf, (size_t)cp);
                    total += cp;
                }
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) { exited = 1; break; }
        if (w < 0 && errno == ECHILD) { exited = 1; status = 0; break; }
        if (mono_ms() >= deadline) {
            kill(pid, SIGKILL);
            /* ?????????????? RPC????????????? xclock ??? */
            for (int wi = 0; wi < 15; wi++) {
                pid_t ww = waitpid(pid, &status, WNOHANG);
                if (ww == pid) { exited = 1; break; }
                if (ww < 0 && errno == ECHILD) { exited = 1; status = 0; break; }
                usleep(20000);
            }
            break;
        }
        usleep(10000);
    }
    for (;;) {
        char buf[128];
        ssize_t n = read(pfd[0], buf, sizeof(buf));
        if (n > 0) {
            if (out && out_sz > 0 && total < out_sz - 1) {
                int cp = (int)n;
                if (cp > out_sz - 1 - total) cp = out_sz - 1 - total;
                memcpy(out + total, buf, (size_t)cp);
                total += cp;
            }
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    close(pfd[0]);
    if (out && out_sz > 0) out[total] = '\0';
    if (!exited) return -2;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -3;
}

static void radio_stop_if_active(const char *reason)
{
    if (g_radio_active) {
        char *argv[] = { "radioctl", "stop", NULL };
        int rc = radioctl_run(argv, NULL, 0, 1500);
        log_msg("radio stop (%s) rc=%d", reason ? reason : "?", rc);
    }
    g_radio_active = 0;
    g_radio_phase = 0;
    g_radio_status_code = 5;
    g_radio_saw_playing = 0;
    g_radio_msg[0] = '\0';
    g_radio_msg_until_ms = 0;
    g_radio_ui_ms = 0;
}

static const char *radio_phase_text(int phase)
{
    switch (phase) {
    case 1: return "连接中…";
    case 2: return "正在播放";
    case 3: return "已停止";
    case 4: return "播放失败";
    default: return "未播放";
    }
}

#define RADIO_LIST_TOP 150
#define RADIO_LIST_H 258
#define RADIO_ROW_H 54
#define RADIO_PANEL_H 46

static int radio_page_max_scroll_px(int page)
{
    if (page < 0 || page >= RADIO_PAGE_COUNT) return 0;
    int rows = (radio_page_count_of(page) + 1) / 2;
    int content_h = rows * RADIO_ROW_H - (RADIO_ROW_H - RADIO_PANEL_H);
    int maxp = content_h - RADIO_LIST_H;
    return maxp > 0 ? maxp : 0;
}

static void radio_stop_scroll_anim(void)
{
    g_radio_inertia_active = 0;
    g_radio_velocity = 0;
    g_radio_drag_init = 0;
    g_radio_drag_candidate = 0;
    g_radio_drag_active = 0;
}

static void radio_start_fling(int dir)
{
    int maxp = radio_page_max_scroll_px(g_radio_page);
    if (maxp <= 0) return;
    int ns = g_radio_scroll_px + dir * 110;
    if (ns < 0) ns = 0;
    if (ns > maxp) ns = maxp;
    g_radio_scroll_px = ns;
    g_radio_velocity = dir * 1150;
    g_radio_inertia_active = 1;
    g_radio_inertia_last_ms = mono_ms();
    g_radio_ui_ms = mono_ms();
    log_msg("radio fling scroll px=%d/%d vel=%d", g_radio_scroll_px, maxp, g_radio_velocity);
    render_radio_list_direct();
}

static void radio_fav_rebuild(void)
{
    g_radio_fav_n = 0;
    for (int i = 0; i < RADIO_STATION_COUNT; i++) {
        if (g_radio_fav[i]) g_radio_fav_list[g_radio_fav_n++] = i;
    }
}

static void radio_fav_load(void)
{
    if (g_radio_fav_loaded) return;
    memset(g_radio_fav, 0, sizeof(g_radio_fav));
    FILE *f = fopen(RADIO_FAV_PATH, "r");
    if (f) {
        char line[64];
        while (fgets(line, sizeof(line), f)) {
            int idx = atoi(line);
            if (idx >= 0 && idx < RADIO_STATION_COUNT) g_radio_fav[idx] = 1;
        }
        fclose(f);
    }
    g_radio_fav_loaded = 1;
    radio_fav_rebuild();
}

static void radio_fav_save(void)
{
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.tmp", RADIO_FAV_PATH);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        log_msg("radio favorite save failed: %s", tmp);
        return;
    }
    for (int i = 0; i < RADIO_STATION_COUNT; i++) {
        if (g_radio_fav[i]) fprintf(f, "%d\n", i);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (rename(tmp, RADIO_FAV_PATH) != 0) {
        unlink(tmp);
        log_msg("radio favorite rename failed: %s", RADIO_FAV_PATH);
    }
}

static int radio_page_count_of(int page)
{
    if (page == RADIO_FAV_PAGE) return g_radio_fav_n;
    int cat = page - 1;
    if (cat < 0 || cat >= RADIO_CAT_COUNT) return 0;
    return g_radio_page_count[cat];
}

static int radio_page_station(int page, int slot)
{
    if (slot < 0) return -1;
    if (page == RADIO_FAV_PAGE) {
        if (slot >= g_radio_fav_n) return -1;
        return g_radio_fav_list[slot];
    }
    int cat = page - 1;
    if (cat < 0 || cat >= RADIO_CAT_COUNT) return -1;
    if (slot >= g_radio_page_count[cat]) return -1;
    int idx = g_radio_page_start[cat] + slot;
    return idx < RADIO_STATION_COUNT ? idx : -1;
}

static int radio_page_slot_of(int page, int idx)
{
    int n = radio_page_count_of(page);
    for (int slot = 0; slot < n; slot++) {
        if (radio_page_station(page, slot) == idx) return slot;
    }
    return -1;
}

static int radio_station_category_page(int idx)
{
    for (int pg = 0; pg < RADIO_CAT_COUNT; pg++) {
        if (idx >= g_radio_page_start[pg] && idx < g_radio_page_start[pg] + g_radio_page_count[pg])
            return pg + 1;
    }
    return 1;
}

static void radio_focus_station(int idx)
{
    if (idx < 0) idx = 0;
    if (idx >= RADIO_STATION_COUNT) idx = RADIO_STATION_COUNT - 1;
    g_radio_sel = idx;
    int pg = g_radio_page;
    int slot = radio_page_slot_of(pg, idx);
    if (slot < 0) {
        pg = radio_station_category_page(idx);
        g_radio_page = pg;
        g_radio_scroll_px = 0;
        radio_stop_scroll_anim();
        slot = radio_page_slot_of(pg, idx);
        if (slot < 0) slot = 0;
    }
    int row = slot / 2;
    int item_y = row * RADIO_ROW_H;
    int maxp = radio_page_max_scroll_px(g_radio_page);
    if (item_y < g_radio_scroll_px) g_radio_scroll_px = item_y;
    else if (item_y + RADIO_PANEL_H > g_radio_scroll_px + RADIO_LIST_H)
        g_radio_scroll_px = item_y + RADIO_PANEL_H - RADIO_LIST_H;
    if (g_radio_scroll_px < 0) g_radio_scroll_px = 0;
    if (g_radio_scroll_px > maxp) g_radio_scroll_px = maxp;
}

static int radio_station_play(int idx)
{
    if (idx < 0 || idx >= RADIO_STATION_COUNT) idx = 0;
    const radio_station_t *st = &g_radio_stations[idx];
    radio_focus_station(idx);
    g_radio_msg[0] = '\0';
    g_radio_msg_until_ms = 0;
    g_radio_phase = 1;
    g_radio_status_code = 1;
    g_radio_active = 1;
    g_radio_saw_playing = 0;
    g_radio_play_started_ms = mono_ms();
    g_radio_ui_ms = 0;
    render_radio_ui();
    char url[192];
    snprintf(url, sizeof(url), "live://%s", st->url);
    char *argv[] = { "radioctl", "play", url, NULL };
    int rc = radioctl_run(argv, NULL, 0, 2500);
    g_radio_poll_ms = mono_ms() + 400;
    g_radio_ui_ms = 0;
    if (rc == 0) {
        log_msg("radio play station=%d (%s) url=%s", idx, st->name, url);
    } else {
        g_radio_active = 0;
        g_radio_phase = 4;
        g_radio_status_code = 6;
        snprintf(g_radio_msg, sizeof(g_radio_msg), "播放失败(%d)", rc);
        g_radio_msg_until_ms = mono_ms() + 2500;
        log_msg("radio play station=%d failed rc=%d", idx, rc);
    }
    render_radio_ui();
    return rc;
}

static void radio_toggle_play(void)
{
    if (g_radio_phase == 1) {
        log_msg("radio play ignored: connecting");
        return;
    }
    if (g_radio_phase == 2 || g_radio_phase == 3 || g_radio_active) {
        radio_stop_if_active("radio-toggle");
        snprintf(g_radio_msg, sizeof(g_radio_msg), "已停止播放");
        g_radio_msg_until_ms = mono_ms() + 1400;
        g_radio_ui_ms = 0;
        log_msg("radio stop by play button (live stream has no pause)");
        render_radio_ui();
    } else {
        radio_station_play(g_radio_sel);
    }
}

static void radio_toggle_favorite(int idx)
{
    if (idx < 0 || idx >= RADIO_STATION_COUNT) return;
    radio_fav_load();
    g_radio_fav[idx] = g_radio_fav[idx] ? 0 : 1;
    radio_fav_rebuild();
    radio_fav_save();
    snprintf(g_radio_msg, sizeof(g_radio_msg), g_radio_fav[idx] ? "已收藏：%s" : "已取消收藏：%s",
             g_radio_stations[idx].short_name);
    g_radio_msg_until_ms = mono_ms() + 1600;
    log_msg("radio favorite station=%d (%s) -> %d total=%d", idx, g_radio_stations[idx].name,
            (int)g_radio_fav[idx], g_radio_fav_n);
    if (g_radio_page == RADIO_FAV_PAGE) {
        int maxp = radio_page_max_scroll_px(g_radio_page);
        if (g_radio_scroll_px > maxp) g_radio_scroll_px = maxp;
        if (g_radio_scroll_px < 0) g_radio_scroll_px = 0;
    }
    g_radio_ui_ms = 0;
    render_radio_ui();
}

static void radio_step_station(int dir)
{
    int idx;
    if (g_radio_page == RADIO_FAV_PAGE && g_radio_fav_n > 0) {
        int slot = radio_page_slot_of(RADIO_FAV_PAGE, g_radio_sel);
        if (slot < 0) slot = 0;
        else slot = (slot + (dir >= 0 ? 1 : -1) + g_radio_fav_n) % g_radio_fav_n;
        idx = g_radio_fav_list[slot];
    } else {
        idx = (g_radio_sel + (dir >= 0 ? 1 : -1) + RADIO_STATION_COUNT) % RADIO_STATION_COUNT;
    }
    if (g_radio_active || g_radio_phase == 2 || g_radio_phase == 3) {
        radio_station_play(idx);
    } else {
        radio_focus_station(idx);
        g_radio_ui_ms = 0;
        log_msg("radio select station=%d page=%d scroll_px=%d", idx, g_radio_page, g_radio_scroll_px);
        render_radio_ui();
    }
}

static void radio_set_page(int page)
{
    while (page < 0) page += RADIO_PAGE_COUNT;
    page %= RADIO_PAGE_COUNT;
    if (page == g_radio_page) return;
    g_radio_page = page;
    g_radio_scroll_px = 0;
    radio_stop_scroll_anim();
    g_radio_ui_ms = 0;
    log_msg("radio page -> %d (%s) count=%d", page, g_radio_page_titles[page], radio_page_count_of(page));
    render_radio_ui();
}

static void radio_poll_status(void)
{
    if (!g_radio_active) return;
    char out[64];
    char *argv[] = { "radioctl", "status", NULL };
    int rc = radioctl_run(argv, out, sizeof(out), 800);
    if (rc != 0) return;
    int mode = -1, st = -1, vol = -1;
    if (sscanf(out, "%d %d %d", &mode, &st, &vol) < 2) return;
    int np = g_radio_phase;
    if (st == 2) {
        g_radio_saw_playing = 1;
        np = 2;
    } else if (st == 3) {
        np = 0;
        g_radio_active = 0;
    } else if (st == 0 || st == 1 || st == 4) {
        np = 1;
    } else if (st == 5) {
        if (g_radio_saw_playing || mono_ms() - g_radio_play_started_ms >= 5000) {
            np = 0;
            g_radio_active = 0;
        } else {
            np = 1;
        }
    } else if (st == 6) {
        np = 4;
        g_radio_active = 0;
    }
    if (np != g_radio_phase || st != g_radio_status_code) {
        log_msg("radio status: mode=%d status=%d -> phase=%d", mode, st, np);
        g_radio_phase = np;
        g_radio_status_code = st;
        g_radio_ui_ms = 0;
        render_radio_ui();
    }
}

static void draw_radio_list_items(void)
{
    uint16_t c_ink = RGB565(52, 62, 92);
    uint16_t c_pink = RGB565(255, 128, 170);
    uint16_t c_pink_soft = RGB565(255, 224, 236);
    uint16_t c_mint = RGB565(72, 202, 178);
    uint16_t c_mint_soft = RGB565(214, 248, 240);
    uint16_t c_blue = RGB565(115, 178, 252);
    uint16_t c_blue_soft = RGB565(222, 238, 255);
    uint16_t c_yellow = RGB565(255, 196, 92);
    uint16_t c_yellow_soft = RGB565(255, 241, 208);
    uint16_t c_purple = RGB565(164, 144, 248);
    uint16_t c_line = RGB565(232, 238, 247);
    uint16_t c_row = RGB565(248, 250, 255);
    uint16_t c_hot = RGB565(255, 82, 112);
    uint16_t c_hot_line = RGB565(255, 170, 190);
    uint16_t dots[5] = { c_pink, c_mint, c_blue, c_yellow, c_purple };
    uint16_t dot_bg[5] = { c_pink_soft, c_mint_soft, c_blue_soft, c_yellow_soft, RGB565(234, 228, 255) };

    int pcount = radio_page_count_of(g_radio_page);
    if (pcount <= 0 && g_radio_page == RADIO_FAV_PAGE) {
        ui_fill_rect(420, RADIO_LIST_TOP, 352, RADIO_LIST_H, c_row);
        ui_draw_text_centered(596, RADIO_LIST_TOP + 78, "还没有收藏的电台", 16, RGB565(132, 145, 172));
        ui_draw_text_centered(596, RADIO_LIST_TOP + 112, "点击左侧收藏按钮", 13, RGB565(160, 170, 190));
        return;
    }
    int total_rows = (pcount + 1) / 2;
    g_ls_clip_on = 1;
    g_ls_clip_x0 = 420; g_ls_clip_y0 = RADIO_LIST_TOP;
    g_ls_clip_x1 = 760; g_ls_clip_y1 = RADIO_LIST_TOP + RADIO_LIST_H;
    for (int row = 0; row < total_rows; row++) {
        int y = RADIO_LIST_TOP + row * RADIO_ROW_H - g_radio_scroll_px;
        if (y + RADIO_PANEL_H <= RADIO_LIST_TOP || y >= RADIO_LIST_TOP + RADIO_LIST_H) continue;
        for (int col = 0; col < 2; col++) {
            int slot = row * 2 + col;
            if (slot >= pcount) break;
            int i = radio_page_station(g_radio_page, slot);
            if (i < 0) continue;
            int x = 420 + col * 176;
            int sel = (i == g_radio_sel);
            uint16_t rb = sel ? c_pink : c_line;
            if (sel && g_radio_phase == 4) rb = c_hot_line;
            int cy = y + RADIO_PANEL_H / 2;
            ui_round_panel(x, y, 164, RADIO_PANEL_H, 12, sel ? c_pink_soft : c_row, rb);
            ui_fill_circle(x + 20, cy, 8, sel ? c_pink_soft : dot_bg[i % 5]);
            ui_fill_circle(x + 20, cy, 4, sel ? c_pink : dots[i % 5]);
            ui_draw_text_clip(x + 34, ui_text_top_center(y, RADIO_PANEL_H, 15),
                              g_radio_stations[i].name, 15, c_ink, 88);
            if (g_radio_fav[i])
                ui_fill_fav_dot(x + 132, cy, 5, RGB565(238, 168, 20));
            if (sel) {
                uint16_t scol = c_pink;
                if (g_radio_phase == 1) scol = c_blue;
                else if (g_radio_phase == 3) scol = RGB565(190, 140, 20);
                else if (g_radio_phase == 4) scol = c_hot;
                if (g_radio_phase == 2) {
                    ui_fill_round_rect(x + 146, cy - 5, 3, 9, 1, scol);
                    ui_fill_round_rect(x + 151, cy - 9, 3, 15, 1, scol);
                    ui_fill_round_rect(x + 156, cy - 6, 3, 12, 1, scol);
                } else if (g_radio_phase == 3) {
                    ui_fill_round_rect(x + 148, cy - 7, 4, 13, 2, scol);
                    ui_fill_round_rect(x + 155, cy - 7, 4, 13, 2, scol);
                } else {
                    ui_fill_circle(x + 152, cy, 4, scol);
                }
            }
        }
    }
    g_ls_clip_on = 0;
    int maxp = radio_page_max_scroll_px(g_radio_page);
    if (maxp > 0) {
        int tx = 765, ty = RADIO_LIST_TOP, th = RADIO_LIST_H;
        ui_fill_round_rect(tx, ty, 5, th, 2, RGB565(236, 240, 248));
        int content_h = th + maxp;
        int thumb_h = th * th / content_h;
        if (thumb_h < 26) thumb_h = 26;
        int thumb_y = ty + (th - thumb_h) * g_radio_scroll_px / maxp;
        ui_fill_round_rect(tx, thumb_y, 5, thumb_h, 2, c_pink);
    }
}

/* 滚动时只局部重绘右侧列表区域（直接画到当前可见页，不翻页，避免闪屏） */
static void render_radio_list_direct(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) fb_select_page(g_clock_front);
    else fb_select_page(0);
    uint16_t c_card = RGB565(255, 255, 255);
    ui_fill_rect(420, 147, 352, 264, c_card);
    draw_radio_list_items();
}

static int radio_is_freq_char(char c)
{
    return (c >= '0' && c <= '9') || c == '.';
}

/* 从电台简介中提取 FM/AM 频率信息，例如 "FM 103.9" / "AM 1008" */
static void radio_station_freq_text(const radio_station_t *st, char *out, int out_sz)
{
    out[0] = '\0';
    const char *sub = st ? st->sub : NULL;
    if (!sub) {
        snprintf(out, out_sz, "网络直播");
        return;
    }
    for (const char *p = sub; *p; p++) {
        int band = 0;
        if ((p[0] == 'F' || p[0] == 'f') && (p[1] == 'M' || p[1] == 'm')) band = 1;
        else if ((p[0] == 'A' || p[0] == 'a') && (p[1] == 'M' || p[1] == 'm')) band = 2;
        if (!band) continue;
        const char *q = p + 2;
        while (*q == ' ' || *q == '\t') q++;
        if (!(*q >= '0' && *q <= '9')) continue;
        const char *start = q;
        int dots = 0;
        while (radio_is_freq_char(*q)) {
            if (*q == '.') dots++;
            q++;
        }
        int len = (int)(q - start);
        if (len <= 0 || len > 10 || dots > 1) continue;
        snprintf(out, out_sz, "%s %.*s", band == 1 ? "FM" : "AM", len, start);
        return;
    }
    /* 简介末尾只有频率数字的情况（如 "经典音乐广播 101.8"） */
    const char *end = sub + strlen(sub);
    while (end > sub && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) end--;
    const char *start = end;
    int dots = 0;
    while (start > sub && radio_is_freq_char(start[-1])) {
        if (start[-1] == '.') dots++;
        start--;
    }
    if (start < end && dots <= 1) {
        int len = (int)(end - start);
        if (len >= 2 && len <= 6) {
            snprintf(out, out_sz, "FM %.*s", len, start);
            return;
        }
    }
    snprintf(out, out_sz, "网络直播");
}

static void radio_draw_nav_button(int x, int y, int w, int h, int dir)
{
    ui_round_panel(x, y, w, h, 18, RGB565(240, 245, 255), RGB565(196, 210, 236));
    int acx = x + w / 2, acy = y + h / 2;
    for (int dy = -13; dy <= 13; dy++) {
        int ady = dy < 0 ? -dy : dy;
        int ww = 26 - (ady * 26) / 13;
        if (ww <= 0) continue;
        int bx = (dir < 0) ? (acx + 13 - ww) : (acx - 13);
        ui_fill_rect(bx, acy + dy, ww, 1, RGB565(98, 132, 190));
    }
}

static void radio_dial_colors(uint16_t *ring_bg, uint16_t *ring_fg)
{
    uint16_t c_pink = RGB565(255, 128, 170);
    uint16_t c_pink_soft = RGB565(255, 224, 236);
    uint16_t c_mint = RGB565(72, 202, 178);
    uint16_t c_mint_soft = RGB565(214, 248, 240);
    uint16_t c_blue = RGB565(115, 178, 252);
    uint16_t c_blue_soft = RGB565(222, 238, 255);
    uint16_t c_yellow = RGB565(255, 196, 92);
    uint16_t c_yellow_soft = RGB565(255, 241, 208);
    uint16_t c_hot = RGB565(255, 82, 112);
    uint16_t c_hot_bg = RGB565(255, 236, 240);
    *ring_bg = c_blue_soft;
    *ring_fg = c_blue;
    if (g_radio_phase == 2) { *ring_bg = c_pink_soft; *ring_fg = c_pink; }
    else if (g_radio_phase == 3) { *ring_bg = c_yellow_soft; *ring_fg = c_yellow; }
    else if (g_radio_phase == 1) { *ring_bg = c_blue_soft; *ring_fg = c_blue; }
    else if (g_radio_phase == 4) { *ring_bg = c_hot_bg; *ring_fg = c_hot; }
}

/* 圆圈内动态画面：播放时律动频谱、连接时旋转等待、停止时呼吸播放键 */
static void radio_draw_dial_inner(int cx, int cy, uint64_t now)
{
    uint16_t ring_bg, ring_fg;
    radio_dial_colors(&ring_bg, &ring_fg);
    (void)ring_bg;
    ui_fill_circle(cx, cy, 64, RGB565(255, 255, 255));
    if (g_radio_vol_hud_until_ms && now < g_radio_vol_hud_until_ms) {
        int pct = g_radio_vol_hud_pct;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        char vbuf[16];
        snprintf(vbuf, sizeof(vbuf), "%d%%", pct);
        ui_draw_text_centered(cx, cy - 42, "音量", 14, RGB565(132, 145, 172));
        ui_draw_text_centered(cx, cy - 24, vbuf, 38, RGB565(52, 62, 92));
        int bx = cx - 40, by = cy + 28, bw = 80, bh = 12;
        ui_fill_round_rect(bx, by, bw, bh, 6, RGB565(232, 238, 247));
        int fw = (bw * pct + 50) / 100;
        if (fw < 10) fw = 10;
        if (fw > bw) fw = bw;
        ui_fill_round_rect(bx, by, fw, bh, 6, RGB565(255, 128, 170));
        return;
    }
    ui_draw_text_centered(cx, cy - 45, radio_phase_text(g_radio_phase), 13, ring_fg);

    if (g_radio_phase == 2) {
        static const uint16_t cols[5] = {
            RGB565(255, 128, 170), RGB565(72, 202, 178), RGB565(115, 178, 252),
            RGB565(255, 196, 92), RGB565(164, 144, 248)
        };
        float t = (float)(now % 100000) / 120.0f;
        int n = 7, bw = 8, gap = 4;
        int total = n * bw + (n - 1) * gap;
        int x0 = cx - total / 2;
        for (int i = 0; i < n; i++) {
            float a = sinf(t + i * 0.92f) * 0.5f + 0.5f;
            float b = sinf(t * 0.57f + i * 1.73f) * 0.5f + 0.5f;
            int h = 16 + (int)((a * 0.62f + b * 0.38f) * 40.0f);
            if (h > 58) h = 58;
            ui_fill_round_rect(x0 + i * (bw + gap), cy + 40 - h, bw, h, 4, cols[i % 5]);
        }
    } else if (g_radio_phase == 1) {
        int head = (int)((now / 110) % 8);
        for (int i = 0; i < 8; i++) {
            float ang = i * 0.785398f;
            int dx = (int)(cosf(ang) * 29.0f);
            int dy = (int)(sinf(ang) * 29.0f);
            int behind = (head - i + 8) % 8;
            int rad = (i == head) ? 6 : (behind <= 2 ? 4 : 3);
            uint16_t col = (i == head) ? ring_fg : (behind <= 2 ? RGB565(160, 205, 250) : RGB565(208, 228, 248));
            ui_fill_circle(cx + dx, cy + 8 + dy, rad, col);
        }
    } else if (g_radio_phase == 4) {
        ui_fill_circle(cx, cy + 8, 28, RGB565(255, 224, 230));
        ui_draw_text_centered(cx, cy - 6, "!", 44, ring_fg);
    } else {
        float pulse = sinf((float)(now % 1400) / 1400.0f * 6.2831853f) * 0.5f + 0.5f;
        int r = 28 + (int)(pulse * 4.0f);
        ui_fill_circle(cx, cy + 8, r + 5, RGB565(214, 248, 240));
        ui_fill_circle(cx, cy + 8, r, RGB565(72, 202, 178));
        for (int dy = -11; dy <= 11; dy++) {
            int ady = dy < 0 ? -dy : dy;
            int ww = 22 - (ady * 22) / 11;
            if (ww <= 0) continue;
            ui_fill_rect(cx - 7, cy + 8 + dy, ww, 1, RGB565(255, 255, 255));
        }
    }
}

static void render_radio_dial_anim_only(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) fb_select_page(g_clock_front);
    else fb_select_page(0);
    uint16_t ring_bg, ring_fg;
    radio_dial_colors(&ring_bg, &ring_fg);
    int cx = 205, cy = 236;
    ui_fill_circle(cx, cy, 78, ring_bg);
    ui_fill_circle(cx, cy, 71, ring_fg);
    ui_fill_circle(cx, cy, 64, RGB565(255, 255, 255));
    radio_draw_dial_inner(cx, cy, mono_ms());
}

static void render_radio_page(void)
{
    if (!g_page) return;
    uint16_t c_bg = RGB565(255, 247, 252);
    uint16_t c_top = RGB565(255, 255, 255);
    uint16_t c_ink = RGB565(52, 62, 92);
    uint16_t c_dim = RGB565(132, 145, 172);
    uint16_t c_pink = RGB565(255, 128, 170);
    uint16_t c_pink_soft = RGB565(255, 224, 236);
    uint16_t c_mint = RGB565(72, 202, 178);
    uint16_t c_mint_soft = RGB565(214, 248, 240);
    uint16_t c_blue = RGB565(115, 178, 252);
    uint16_t c_blue_soft = RGB565(222, 238, 255);
    uint16_t c_yellow = RGB565(255, 196, 92);
    uint16_t c_yellow_soft = RGB565(255, 241, 208);
    uint16_t c_purple = RGB565(164, 144, 248);
    uint16_t c_card = RGB565(255, 255, 255);
    uint16_t c_line = RGB565(232, 238, 247);
    uint16_t c_row = RGB565(248, 250, 255);
    uint16_t c_hot = RGB565(255, 82, 112);
    uint16_t c_hot_bg = RGB565(255, 236, 240);
    uint16_t c_hot_line = RGB565(255, 170, 190);

    ui_fill_rect(0, 0, LS_W, LS_H, c_bg);
    ui_draw_rainbow_bar(24, 5, 752, 5);
    ui_round_panel(20, 12, 760, 64, 16, c_top, c_line);
    ui_fill_circle(42, 44, 16, c_pink_soft);
    ui_fill_circle(42, 44, 10, c_pink);
    ui_fill_circle(42, 40, 4, c_top);
    ui_draw_text(70, 18, "小智收音机", 25, c_ink);
    const char *subtxt = g_radio_msg[0] ? g_radio_msg : "网络电台 · 点顶部栏返回";
    ui_draw_text(70, 51, subtxt, 13, g_radio_msg[0] ? c_pink : c_dim);
    {
        int on_fav = (g_radio_page == RADIO_FAV_PAGE);
        char fltxt[48];
        if (g_radio_fav_n > 0) snprintf(fltxt, sizeof(fltxt), "我的收藏 %d", g_radio_fav_n);
        else snprintf(fltxt, sizeof(fltxt), "我的收藏");
        ui_round_panel(RADIO_BTN_FAVLIST_X, RADIO_BTN_FAVLIST_Y, RADIO_BTN_FAVLIST_W, RADIO_BTN_FAVLIST_H, 17,
                       on_fav ? c_pink : c_yellow_soft, on_fav ? c_pink : c_yellow);
        ui_draw_text_centered(RADIO_BTN_FAVLIST_X + RADIO_BTN_FAVLIST_W / 2,
                              ui_text_top_center(RADIO_BTN_FAVLIST_Y, RADIO_BTN_FAVLIST_H, 14),
                              fltxt, 14, on_fav ? c_card : c_ink);
    }

    ui_fill_circle(766, 110, 8, c_pink_soft);
    ui_fill_circle(778, 136, 4, c_yellow_soft);
    ui_fill_circle(20, 438, 7, c_mint_soft);

    const radio_station_t *st = &g_radio_stations[g_radio_sel];

    /* 左侧卡片：电台信息、转盘、大号换台按钮与播放/收藏控制 */
    ui_round_panel(24, 92, 362, 366, 24, c_card, c_line);
    int cx = 205, cy = 236;
    ui_draw_text_centered(cx, 104, st->name, 23, c_ink);
    ui_draw_text_centered(cx, 132, st->sub, 12, c_dim);

    {
        uint16_t ring_bg, ring_fg;
        radio_dial_colors(&ring_bg, &ring_fg);
        ui_fill_circle(cx, cy, 78, ring_bg);
        ui_fill_circle(cx, cy, 71, ring_fg);
        ui_fill_circle(cx, cy, 64, c_card);
        radio_draw_dial_inner(cx, cy, mono_ms());
    }
    radio_draw_nav_button(RADIO_BTN_PREV_X, RADIO_BTN_PREV_Y, RADIO_BTN_PREV_W, RADIO_BTN_PREV_H, -1);
    radio_draw_nav_button(RADIO_BTN_NEXT_X, RADIO_BTN_NEXT_Y, RADIO_BTN_NEXT_W, RADIO_BTN_NEXT_H, 1);

    {
        uint16_t play_bg = c_mint_soft, play_border = c_mint;
        const char *play_txt = "播放";
        if (g_radio_phase == 2) { play_bg = c_pink_soft; play_border = c_pink; play_txt = "停止"; }
        else if (g_radio_phase == 1) { play_bg = c_blue_soft; play_border = c_blue; play_txt = "连接中"; }
        ui_round_panel(RADIO_BTN_PLAY_X, RADIO_BTN_PLAY_Y, RADIO_BTN_PLAY_W, RADIO_BTN_PLAY_H, 17, play_bg, play_border);
        ui_draw_text_centered(RADIO_BTN_PLAY_X + RADIO_BTN_PLAY_W / 2,
                              ui_text_top_center(RADIO_BTN_PLAY_Y, RADIO_BTN_PLAY_H, 19), play_txt, 19, c_ink);
        int fav = g_radio_fav[g_radio_sel] ? 1 : 0;
        ui_round_panel(RADIO_BTN_FAVBTN_X, RADIO_BTN_FAVBTN_Y, RADIO_BTN_FAVBTN_W, RADIO_BTN_FAVBTN_H, 17,
                       fav ? c_yellow_soft : c_row, fav ? c_yellow : c_line);
        ui_draw_text_centered(RADIO_BTN_FAVBTN_X + RADIO_BTN_FAVBTN_W / 2,
                              ui_text_top_center(RADIO_BTN_FAVBTN_Y, RADIO_BTN_FAVBTN_H, 19),
                              fav ? "已收藏" : "收藏", 19, fav ? c_ink : c_dim);
    }
    ui_draw_text_centered(cx, 400, "上一台/下一台换台 · 音量键调音量", 12, c_dim);

    /* 右侧卡片：电台列表 */
    ui_round_panel(404, 92, 372, 366, 24, c_card, c_line);
    ui_fill_circle(432, 121, 6, c_pink);
    ui_draw_text(448, 107, "电台列表", 20, c_ink);
    ui_round_panel(654, 104, 102, 22, 11, c_pink_soft, c_pink);
    ui_draw_text_centered(705, ui_text_top_center(104, 22, 12), g_radio_page_titles[g_radio_page], 12, c_ink);
    ui_fill_rect(428, 145, 324, 1, c_line);
    uint16_t dots[5] = { c_pink, c_mint, c_blue, c_yellow, c_purple };
    uint16_t dot_bg[5] = { c_pink_soft, c_mint_soft, c_blue_soft, c_yellow_soft, RGB565(234, 228, 255) };
    draw_radio_list_items();
    /* 底部滑动提示与页码点 */
    ui_draw_text_centered(590, 414, "左右切分类 · 点收藏按钮", 11, c_dim);
    {
        int n = RADIO_PAGE_COUNT;
        int step = 14;
        int x0 = 590 - (n - 1) * step / 2;
        for (int i = 0; i < n; i++) {
            int dx = x0 + i * step;
            if (i == g_radio_page)
                ui_fill_round_rect(dx - 6, 434, 12, 5, 2, c_pink);
            else
                ui_fill_circle(dx, 436, 3, c_pink_soft);
        }
    }
}

static void render_radio_ui(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) {
        int back = g_clock_front ^ 1;
        fb_select_page(back);
        render_radio_page();
        fb_write_pan_page(back);
        g_clock_front = back;
        return;
    }
    fb_select_page(0);
    render_radio_page();
    memcpy((uint8_t *)g_fb + PAGE_BYTES, g_fb, PAGE_BYTES);
}

static int enter_radio(void)
{
    if (!home_plugin_installed("radio")) {
        log_msg("enter RADIO blocked: radio plugin disabled or missing");
        return -1;
    }
    g_radio_stop_since_ms = 0;
    radio_fav_load();
    int from_screen_off = (g_state == ST_SCREEN_OFF);
    int from_home = (g_state == ST_HOME);
    int from_clock = (g_state == ST_CLOCK);
    if (g_state == ST_NORMAL || g_state == ST_SCREEN_OFF) {
        if (fb_open() != 0) return -1;
        if (fb_backup_save() != 0) return -1;
        int pid = find_pid_by_comm("launcher");
        if (pid <= 0) { fb_backup_free(); return -1; }
        int64_t wd = launcher_watchdog_remaining_ms(pid, "launcher");
        if (wd >= 0 && wd < 15000) { fb_backup_free(); return -2; }
        grab_inputs(1);
        int dummy = 0;
        drain_inputs(&dummy);
        if (dummy) {
            drain_inputs(&dummy);
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        if (kill(pid, SIGSTOP) != 0) {
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        wait_launcher_stopped(pid, 200);
        g_launcher_pid = pid;
        launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
        applist_watchdog_extend_all(60000);
        g_all_wd_refresh_ms = mono_ms();
        g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
        if (g_saved_brightness <= 0) g_saved_brightness = 400;
        write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
        write_sysfs_int(BL_POWER, 0);
        g_clock_front = fb_read_pan_page();
        if (g_clock_front < 0) g_clock_front = 0;
    } else if (g_state != ST_CLOCK && g_state != ST_SETTINGS && g_state != ST_MESSAGE && g_state != ST_CHAT && g_state != ST_HOME) {
        return -1;
    }
    if (g_state == ST_CLOCK || g_state == ST_SETTINGS || g_state == ST_MESSAGE || g_state == ST_HOME) {
        if (from_home) { write_sysfs_int(BL_POWER, 0); set_key_backlight(1); }
    }
    g_state = ST_RADIO;
    g_radio_page = radio_station_category_page(g_radio_sel);
    g_radio_scroll_px = 0;
    radio_stop_scroll_anim();
    radio_focus_station(g_radio_sel);
    g_radio_from_screen_off = from_screen_off;
    g_radio_from_home = from_home;
    g_radio_from_clock = from_clock;
    g_radio_swipe_dir = 0;
    g_radio_swipe_from_list = 0;
    g_radio_swipe_vert = 0;
    radio_stop_scroll_anim();
    g_radio_phase = 0;
    g_radio_status_code = 5;
    g_radio_active = 0;
    g_radio_dimmed = 0;
    g_radio_last_activity_ms = mono_ms();
    g_radio_saw_playing = 0;
    g_radio_msg[0] = '\0';
    g_radio_msg_until_ms = 0;
    g_radio_ui_ms = mono_ms();
    g_radio_anim_ms = 0;
    g_radio_poll_ms = 0;
    g_radio_vol_hud_pct = -1;
    g_radio_vol_hud_until_ms = 0;
    g_radio_touch_guard_ms = mono_ms() + 250;
    g_abs_tap_armed = 0;
    g_abs_tap_ready = 0;
    g_tap_pending = 0;
    render_radio_ui();
    log_msg("enter RADIO");
    return 0;
}

static void leave_radio_screen(const char *reason)
{
    radio_stop_if_active(reason);
    if (g_radio_dimmed) {
        g_radio_dimmed = 0;
        set_backlight_on();
        set_key_backlight(1);
    }
    int from_off = g_radio_from_screen_off;
    int from_home = g_radio_from_home;
    int from_clock = g_radio_from_clock;
    g_radio_from_screen_off = 0;
    g_radio_from_home = 0;
    g_radio_from_clock = 0;
    g_radio_swipe_dir = 0;
    g_radio_swipe_from_list = 0;
    g_radio_swipe_vert = 0;
    radio_stop_scroll_anim();
    g_radio_phase = 0;
    g_radio_status_code = 5;
    g_radio_msg[0] = '\0';
    g_radio_msg_until_ms = 0;
    g_radio_ui_ms = 0;
    if (from_clock && g_state == ST_RADIO) {
        g_state = ST_CLOCK;
        uint64_t t = mono_ms();
        g_clock_start_ms = t;
        g_last_render_check_ms = t;
        g_cat_phase_ms = 0;
        g_cat_last_ms = t;
        clock_schedule_lights();
        if (g_cfg.clock_always && lights_led_master_enabled()) set_top_led(1);
        render_clock_into_fb();
        log_msg("leave RADIO (%s) -> CLOCK", reason ? reason : "?");
        return;
    }
    if (from_home && g_state == ST_RADIO) {
        g_state = ST_HOME;
        grab_inputs(1);
        g_home_guard_ms = mono_ms() + 250;
        g_home_last_activity_ms = mono_ms();
        render_home_ui();
        log_msg("leave RADIO (%s) -> HOME", reason ? reason : "?");
        return;
    }
    if (!from_off) {
        leave_clock(0, 0, reason);
        return;
    }
    fb_backup_restore_free();
    fb_write_pan_page(g_launcher_fb_page);
    g_clock_front = -1;
    if (g_launcher_pid > 0) {
        kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
    }
    if (msg_server_send_cmd(0x2c30) == 0) {
        msleep(100);
        msg_server_send_cmd(0x2c2e);
        msleep(20);
    }
    set_backlight_on();
    grab_inputs(0);
    int dummy = 0;
    drain_inputs(&dummy);
    g_screen_off_since_ms = 0;
    g_voice_end_ms = 0;
    g_state = ST_NORMAL;
    g_last_activity_ms = mono_ms();
    log_msg("leave RADIO (%s) -> WAKE (was SCREEN_OFF)", reason);
}

/* ---------------- 音乐播放器界面（TF 本地音乐 / 控制当前播放） ----------------
 * 视觉风格：深色夜幕黑胶唱片 + 霓虹均衡器 + 滚动歌词（与浅色粉白收音机明显区分）。
 * 播放由 sair 的 music_player 通道完成（/tmp/sair_cmd.json + /tmp/sair_media.json）。 */
#define MUSIC_SAIR_CMD_FILE    "/tmp/sair_cmd.json"
#define MUSIC_SAIR_STATUS_FILE "/tmp/sair_media.json"
/* 语音点歌异步下载标记：sair 下载完成后起播，xclock 看到标记且歌曲在播时自动进播放器 */
#define VOICE_SONG_MARKER "/tmp/sair_voice_song"
#define MUSIC_MAX_TRACKS       128
#define MUSIC_MAX_LRC          80
#define MUSIC_ROW_H            38
#define MUSIC_LIST_Y           150
#define MUSIC_LIST_VIEW_H      266
#define MUSIC_ROWS_PER_PAGE    6
#define MUSIC_BTN_PREV_X       67
#define MUSIC_BTN_PREV_Y       384
#define MUSIC_BTN_PREV_W       50
#define MUSIC_BTN_PREV_H       48
#define MUSIC_BTN_PLAY_X       135
#define MUSIC_BTN_PLAY_Y       376
#define MUSIC_BTN_PLAY_W       72
#define MUSIC_BTN_PLAY_H       64
#define MUSIC_BTN_NEXT_X       225
#define MUSIC_BTN_NEXT_Y       384
#define MUSIC_BTN_NEXT_W       50
#define MUSIC_BTN_NEXT_H       48
#define MUSIC_BTN_STOP_X       293
#define MUSIC_BTN_STOP_Y       384
#define MUSIC_BTN_STOP_W       50
#define MUSIC_BTN_STOP_H       48
#define MUSIC_BTN_MODE_X       636
#define MUSIC_BTN_MODE_Y       23
#define MUSIC_BTN_MODE_W       136
#define MUSIC_BTN_MODE_H       42
#define MUSIC_SEEK_X           52
#define MUSIC_SEEK_Y           344
#define MUSIC_SEEK_W           306
#define MUSIC_SEEK_H           8
#define MUSIC_PLAYLIST_PREV_X  44
#define MUSIC_PLAYLIST_PREV_Y  408
#define MUSIC_PLAYLIST_PREV_W  104
#define MUSIC_PLAYLIST_PREV_H  32
#define MUSIC_PLAYLIST_NEXT_X  652
#define MUSIC_PLAYLIST_NEXT_Y  408
#define MUSIC_PLAYLIST_NEXT_W  104
#define MUSIC_PLAYLIST_NEXT_H  32

#define MUSIC_HA_MAX 100
#define MUSIC_MODE_PATH "/var/upgrade/clock/music_mode.conf"
#define MUSIC_FOLDER_PATH "/var/upgrade/clock/music_folder.conf"
#define MUSIC_HA_QUEUE_PATH "/music/queue"
#define MUSIC_MODE_PILL_X 438
#define MUSIC_MODE_PILL_Y 23
#define MUSIC_MODE_PILL_W 176
#define MUSIC_MODE_PILL_H 42

enum {
    MUSIC_MODE_ORDER = 0,
    MUSIC_MODE_RANDOM = 1,
    MUSIC_MODE_REPEAT = 2,
    MUSIC_MODE_ONE = 3
};

typedef struct {
    char id[48];       /* HA 歌曲库 ID；TF 本地曲目为空 */
    char path[256];    /* TF 本地路径；HA 曲目为空 */
    char title[96];
    char artist[64];
    int duration;      /* 秒（HA 曲目时长） */
    unsigned char is_local;
    unsigned char favorite;
} music_track_t;

static music_track_t g_music_tracks[MUSIC_MAX_TRACKS];      /* 统一播放队列：HA 歌单在前，TF 本地在后 */
static int g_music_track_n = 0;
static music_track_t g_music_tf_cache[MUSIC_MAX_TRACKS];
static int g_music_tf_cache_n = 0;
static music_track_t g_music_ha_cache[MUSIC_HA_MAX];
static int g_music_ha_n = 0;
static int g_music_mode = MUSIC_MODE_ORDER;
static int g_music_queue_active = 0;      /* 当前播放属于统一队列，可自动下一首 */
static int g_music_ending_handled = 0;    /* 本轮 ended=true 是否已处理，防止重复切歌 */
static uint64_t g_music_mode_watch_ms = 0;
static uint64_t g_music_folder_watch_ms = 0;
static long long g_music_folder_mtime = -1;
static uint64_t g_music_bg_poll_ms = 0;
/* 播放列表跟手滚动 + 松手惯性（与收音机列表同款手机式滑动，不再分页翻页） */
static int g_music_scroll_px = 0;
static int g_music_drag_init = 0;
static int g_music_drag_candidate = 0;
static int g_music_drag_active = 0;
static int g_music_drag_start_x = 0;
static int g_music_drag_start_y = 0;
static int g_music_drag_start_scroll = 0;
static int g_music_drag_last_y = 0;
static uint64_t g_music_drag_last_ms = 0;
static int g_music_velocity = 0;
static int g_music_inertia_active = 0;
static uint64_t g_music_inertia_last_ms = 0;
static int g_music_sel = 0;
static int g_music_page = 0;
static int g_music_view = 0;           /* 0=播放/歌词 1=歌单 */
static int g_music_playing = 0;
static int g_music_paused = 0;
static int g_music_pos = 0;
static int g_music_dur = 0;
static int g_music_was_playing = 0;
static int g_music_local_active = 0;   /* 本轮播放由本界面发起，用于自然播完自动下一首 */
static int g_music_external = 0;       /* 当前是外部歌曲（语音/HA 点歌），不套用本地歌词 */
static int g_music_status_song = 0;
static char g_music_title[128] = "";
static char g_music_msg[64] = "";
static uint64_t g_music_msg_until_ms = 0;
static uint64_t g_music_ui_ms = 0;
static uint64_t g_music_anim_ms = 0;
static uint8_t *g_music_shadow = NULL;   /* 音乐界面完整帧影子缓冲（RAM），动画帧复制到后台页再翻页，避免直接写可见页造成闪烁 */
static int g_music_shadow_failed = 0;
static uint64_t g_music_poll_ms = 0;
static uint64_t g_music_last_activity_ms = 0;
static uint64_t g_music_stop_since_ms = 0;
static uint64_t g_music_touch_guard_ms = 0;
static uint64_t g_music_no_autonext_until_ms = 0;
static uint64_t g_music_vol_hud_until_ms = 0;
static int g_music_vol_hud_pct = -1;
static int g_music_dimmed = 0;
static int g_music_from_screen_off = 0;
static int g_music_from_home = 0;
static int g_music_from_clock = 0;
static int g_music_lyric_idx = -2;
static int g_music_lyric_n = 0;
static void music_load_lyrics(int idx);
static void music_queue_rebuild(int preserve_ui);
static void music_scan_local_cache(void);
static int music_text_match(const char *a, const char *b);
static void music_fetch_tick(uint64_t now);
static void music_mode_watch(uint64_t now);
static void music_tf_folder_watch(uint64_t now);
static int g_music_lyric_times[MUSIC_MAX_LRC];
static char g_music_lyrics[MUSIC_MAX_LRC][120];

static int music_list_max_scroll(void)
{
    int content = g_music_track_n * MUSIC_ROW_H - 4;
    int maxp = content - MUSIC_LIST_VIEW_H;
    return maxp > 0 ? maxp : 0;
}

static void music_list_clamp_scroll(void)
{
    int maxp = music_list_max_scroll();
    if (g_music_scroll_px < 0) g_music_scroll_px = 0;
    if (g_music_scroll_px > maxp) g_music_scroll_px = maxp;
}

static int music_plugin_ready(void)
{
    return home_plugin_installed("music") && access("/var/upgrade/sair", X_OK) == 0;
}

static void music_json_escape_str(const char *src, char *dst, int cap)
{
    int o = 0;
    if (!dst || cap <= 0) return;
    if (!src) src = "";
    for (const unsigned char *p = (const unsigned char *)src; *p && o < cap - 6; p++) {
        if (*p == '"' || *p == '\\') { dst[o++] = '\\'; dst[o++] = (char)*p; }
        else if (*p == '\n' || *p == '\r' || *p == '\t') { dst[o++] = ' '; }
        else if (*p >= 0x20) dst[o++] = (char)*p;
    }
    dst[o] = '\0';
}

static int music_sair_send(const char *json)
{
    int pid = find_sair_pid();
    if (pid <= 0) return -1;
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp", MUSIC_SAIR_CMD_FILE);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t len = strlen(json);
    ssize_t wr = write(fd, json, len);
    close(fd);
    if (wr != (ssize_t)len) { unlink(tmp); return -1; }
    if (rename(tmp, MUSIC_SAIR_CMD_FILE) != 0) { unlink(tmp); return -1; }
    kill(pid, SIGUSR1);
    return 0;
}

static int music_sair_simple(const char *cmd)
{
    char j[96];
    snprintf(j, sizeof(j), "{\"cmd\":\"%s\"}", cmd);
    return music_sair_send(j);
}

/* ======================= 播放队列 / 播放模式 / HA 歌单 ======================= */
static const char *music_mode_name(int m)
{
    if (m == MUSIC_MODE_RANDOM) return "random";
    if (m == MUSIC_MODE_REPEAT) return "repeat";
    if (m == MUSIC_MODE_ONE) return "one";
    return "order";
}

static const char *music_mode_label(int m)
{
    if (m == MUSIC_MODE_RANDOM) return "随机播放";
    if (m == MUSIC_MODE_REPEAT) return "列表循环";
    if (m == MUSIC_MODE_ONE) return "单曲循环";
    return "顺序播放";
}

static int music_mode_parse(const char *s)
{
    if (!s) return -1;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (!strncmp(s, "random", 6)) return MUSIC_MODE_RANDOM;
    if (!strncmp(s, "repeat", 6)) return MUSIC_MODE_REPEAT;
    if (!strncmp(s, "one", 3)) return MUSIC_MODE_ONE;
    if (!strncmp(s, "order", 5)) return MUSIC_MODE_ORDER;
    return -1;
}

static int music_mode_read_disk(void)
{
    FILE *f = fopen(MUSIC_MODE_PATH, "r");
    if (!f) return MUSIC_MODE_ORDER;
    char line[32] = "";
    if (!fgets(line, sizeof(line), f)) { fclose(f); return MUSIC_MODE_ORDER; }
    fclose(f);
    int m = music_mode_parse(line);
    return m >= 0 ? m : MUSIC_MODE_ORDER;
}

static int music_mode_save_disk(int m)
{
    char tmp[96];
    snprintf(tmp, sizeof(tmp), "%s.tmp", MUSIC_MODE_PATH);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    char line[24];
    int len = snprintf(line, sizeof(line), "%s\n", music_mode_name(m));
    ssize_t w = write(fd, line, (size_t)len);
    close(fd);
    if (w != (ssize_t)len) { unlink(tmp); return -1; }
    if (rename(tmp, MUSIC_MODE_PATH) != 0) { unlink(tmp); return -1; }
    return 0;
}

static void music_mode_force_reload(void)
{
    g_music_mode = music_mode_read_disk();
}

static void music_mode_cycle(void)
{
    g_music_mode = (g_music_mode + 1) % 4;
    music_mode_save_disk(g_music_mode);
    g_music_ui_ms = 0;
    log_msg("music mode -> %s", music_mode_name(g_music_mode));
}

static void music_mode_watch(uint64_t now)
{
    if (now - g_music_mode_watch_ms < 1000) return;
    g_music_mode_watch_ms = now;
    int m = music_mode_read_disk();
    if (m != g_music_mode) {
        g_music_mode = m;
        log_msg("music mode changed -> %s", music_mode_name(m));
        if (g_state == ST_MUSIC) g_music_ui_ms = 0;
    }
}

static long long music_path_mtime(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_mtime : 0;
}

static void music_tf_folder_watch(uint64_t now)
{
    if (g_state != ST_MUSIC) return;
    if (now - g_music_folder_watch_ms < 1000) return;
    g_music_folder_watch_ms = now;
    long long mt = music_path_mtime(MUSIC_FOLDER_PATH);
    if (mt != g_music_folder_mtime) {
        g_music_folder_mtime = mt;
        music_scan_local_cache();
        music_queue_rebuild(1);
        log_msg("music folder conf changed -> queue updated: HA=%d TF=%d total=%d",
                g_music_ha_n, g_music_tf_cache_n, g_music_track_n);
    }
}

static int music_conf_get(const char *path, const char *key, char *out, int osz)
{
    if (out && osz > 0) out[0] = '\0';
    if (!path || !key || !out || osz <= 1) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[300], pat[80];
    snprintf(pat, sizeof(pat), "%s=", key);
    int found = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, pat, strlen(pat)) != 0) continue;
        char *p = line + strlen(pat);
        while (*p == ' ' || *p == '\t') p++;
        size_t n = strlen(p);
        while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ' || p[n - 1] == '\t'))
            p[--n] = '\0';
        snprintf(out, (size_t)osz, "%s", p);
        found = 0;
        break;
    }
    fclose(f);
    return found;
}

static void music_trim_url(char *s)
{
    size_t n = strlen(s);
    while (n > 7 && s[n - 1] == '/') s[--n] = '\0';
}

/* 与 sair 保持一致的 HA 控制台地址来源：sing.conf music_base、闹钟 tts_base、xclock CHAT_URL */
static int music_ha_base_find(char *out, int osz)
{
    if (!out || osz < 12) return -1;
    out[0] = '\0';
    char v[240];
    if (music_conf_get("/var/upgrade/sing.conf", "music_base", v, sizeof(v)) == 0 && v[0]) {
        music_trim_url(v);
        if (strncmp(v, "http://", 7) == 0 && strlen(v) > 7) {
            snprintf(out, (size_t)osz, "%s", v);
            return 0;
        }
    }
    if (music_conf_get("/var/upgrade/xwplug_alarm.conf", "tts_base", v, sizeof(v)) == 0 && v[0]) {
        music_trim_url(v);
        size_t n = strlen(v);
        if (n > 4 && strcmp(v + n - 4, "/tts") == 0) v[n - 4] = '\0';
        music_trim_url(v);
        if (strncmp(v, "http://", 7) == 0 && strlen(v) > 7) {
            snprintf(out, (size_t)osz, "%s", v);
            return 0;
        }
    }
    if (music_conf_get("/var/upgrade/clock/xclock.conf", "CHAT_URL", v, sizeof(v)) == 0 && v[0]) {
        music_trim_url(v);
        if (strncmp(v, "http://", 7) == 0 && strlen(v) > 7) {
            snprintf(out, (size_t)osz, "%s", v);
            return 0;
        }
    }
    return -1;
}

/* ---- HA /music/queue 精简 JSON 解析 ---- */
static char g_music_ha_buf[32768];

static void music_json_skip_ws(const char **pp)
{
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    *pp = p;
}

static int music_json_hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

static void music_json_utf8(char *out, int cap, int *o, unsigned cp)
{
    if (!out || cap <= 1) return;
    if (cp < 0x80) {
        if (*o + 1 < cap) out[(*o)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*o + 2 < cap) {
            out[(*o)++] = (char)(0xC0 | (cp >> 6));
            out[(*o)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (*o + 3 < cap) {
            out[(*o)++] = (char)(0xE0 | (cp >> 12));
            out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*o)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else {
        if (*o + 4 < cap) {
            out[(*o)++] = (char)(0xF0 | (cp >> 18));
            out[(*o)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*o)++] = (char)(0x80 | (cp & 0x3F));
        }
    }
}

static int music_json_read_str(const char **pp, char *out, int cap)
{
    const char *p = *pp;
    if (*p != '"') return -1;
    p++;
    int o = 0;
    if (out && cap > 0) out[0] = '\0';
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'u') {
                unsigned cp = 0;
                for (int k = 0; k < 4 && *p; k++) cp = (cp << 4) | (unsigned)music_json_hex(*p++);
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                    p += 2;
                    unsigned lo = 0;
                    for (int k = 0; k < 4 && *p; k++) lo = (lo << 4) | (unsigned)music_json_hex(*p++);
                    if (lo >= 0xDC00 && lo <= 0xDFFF)
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                music_json_utf8(out, cap, &o, cp);
                continue;
            }
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else c = (unsigned char)e;
        }
        if (out && o + 1 < cap) out[o++] = (char)c;
    }
    if (out && cap > 0) out[o < cap ? o : cap - 1] = '\0';
    if (*p != '"') return -1;
    *pp = p + 1;
    return 0;
}

static void music_json_skip_val(const char **pp)
{
    const char *p = *pp;
    music_json_skip_ws(&p);
    if (*p == '"') {
        music_json_read_str(&p, NULL, 0);
        *pp = p;
        return;
    }
    if (*p == '{' || *p == '[') {
        char open = *p, close = (open == '{') ? '}' : ']';
        int depth = 1, instr = 0, esc = 0;
        p++;
        while (*p && depth > 0) {
            char c = *p++;
            if (instr) {
                if (esc) esc = 0;
                else if (c == '\\') esc = 1;
                else if (c == '"') instr = 0;
            } else {
                if (c == '"') instr = 1;
                else if (c == open) depth++;
                else if (c == close) depth--;
            }
        }
        *pp = p;
        return;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    *pp = p;
}

static int music_ha_parse_song(const char *s, const char *e, music_track_t *tr)
{
    memset(tr, 0, sizeof(*tr));
    const char *p = s;
    if (*p != '{') return -1;
    p++;
    while (p < e) {
        music_json_skip_ws(&p);
        if (p >= e || *p == '}') break;
        if (*p == ',') { p++; continue; }
        char key[32] = "";
        if (music_json_read_str(&p, key, sizeof(key)) != 0) return -1;
        music_json_skip_ws(&p);
        if (*p != ':') return -1;
        p++;
        music_json_skip_ws(&p);
        if (!strcmp(key, "title")) {
            if (music_json_read_str(&p, tr->title, sizeof(tr->title)) != 0) return -1;
        } else if (!strcmp(key, "id")) {
            if (music_json_read_str(&p, tr->id, sizeof(tr->id)) != 0) return -1;
        } else if (!strcmp(key, "singer")) {
            if (music_json_read_str(&p, tr->artist, sizeof(tr->artist)) != 0) return -1;
        } else if (!strcmp(key, "duration")) {
            char *endp = NULL;
            double d = strtod(p, &endp);
            if (endp && endp > p) { tr->duration = (int)(d + 0.5); p = endp; }
            else music_json_skip_val(&p);
        } else if (!strcmp(key, "favorite")) {
            if (!strncmp(p, "true", 4)) { tr->favorite = 1; p += 4; }
            else if (!strncmp(p, "false", 5)) { p += 5; }
            else music_json_skip_val(&p);
        } else {
            music_json_skip_val(&p);
        }
        music_json_skip_ws(&p);
        if (p < e && *p == ',') p++;
    }
    if (!tr->id[0]) return -1;
    for (const char *q = tr->id; *q; q++) {
        unsigned char c = (unsigned char)*q;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_'))
            return -1;
    }
    if (!tr->title[0]) snprintf(tr->title, sizeof(tr->title), "%s", tr->id);
    tr->is_local = 0;
    tr->path[0] = '\0';
    return 0;
}

static int music_parse_ha_list(void)
{
    const char *songs = strstr(g_music_ha_buf, "\"songs\"");
    if (!songs) return -1;
    const char *p = strchr(songs, '[');
    if (!p) return -1;
    p++;
    int count = 0;
    while (*p && count < MUSIC_HA_MAX) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') p++;
        if (!*p || *p == ']') break;
        if (*p != '{') { p++; continue; }
        const char *q = p + 1;
        int depth = 1, instr = 0, esc = 0;
        while (*q && depth > 0) {
            char c = *q++;
            if (instr) {
                if (esc) esc = 0;
                else if (c == '\\') esc = 1;
                else if (c == '"') instr = 0;
            } else {
                if (c == '"') instr = 1;
                else if (c == '{') depth++;
                else if (c == '}') depth--;
            }
        }
        if (depth != 0) break;
        music_track_t tr;
        if (music_ha_parse_song(p, q, &tr) == 0) {
            int dup = 0;
            for (int i = 0; i < count; i++) {
                if (!strcmp(g_music_ha_cache[i].id, tr.id)) { dup = 1; break; }
            }
            if (!dup) g_music_ha_cache[count++] = tr;
        }
        p = q;
    }
    g_music_ha_n = count;
    return count;
}

/* ---- 后台线程拉取 HA 播放列表，不阻塞 xclock 主循环 / 触摸响应 ---- */
static char g_music_fetch_base[200];
static volatile int g_music_fetch_busy = 0;
static volatile int g_music_fetch_done = 0;
static volatile int g_music_fetch_rc = 0;
static uint64_t g_music_fetch_last_ms = 0;
static int g_music_fetch_failed_logged = 0;

static void *music_ha_fetch_thread(void *arg)
{
    (void)arg;
    char base[200];
    snprintf(base, sizeof(base), "%s", g_music_fetch_base);
    int rc = chat_http_request(base, "GET", MUSIC_HA_QUEUE_PATH, NULL, g_music_ha_buf, sizeof(g_music_ha_buf));
    /* 兼容旧版 HA 控制台（尚未提供 /music/queue）：退回使用现有 /music/list（字段兼容） */
    if (rc != 0)
        rc = chat_http_request(base, "GET", "/music/list", NULL, g_music_ha_buf, sizeof(g_music_ha_buf));
    g_music_fetch_rc = rc;
    __sync_synchronize();
    g_music_fetch_done = 1;
    return NULL;
}

static int music_ha_fetch_start(void)
{
    if (g_music_fetch_busy) return -1;
    char base[200];
    if (music_ha_base_find(base, sizeof(base)) != 0 || !base[0]) return -1;
    snprintf(g_music_fetch_base, sizeof(g_music_fetch_base), "%s", base);
    g_music_fetch_done = 0;
    g_music_fetch_rc = 0;
    __sync_synchronize();
    g_music_fetch_busy = 1;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 48 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, music_ha_fetch_thread, NULL) != 0) {
        pthread_attr_destroy(&attr);
        g_music_fetch_busy = 0;
        log_msg("music HA fetch thread create failed");
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}

static void music_fetch_tick(uint64_t now)
{
    if (g_music_fetch_done) {
        g_music_fetch_done = 0;
        int rc = g_music_fetch_rc;
        g_music_fetch_busy = 0;
        g_music_fetch_last_ms = now;
        if (rc == 0) {
            int n = music_parse_ha_list();
            if (n >= 0) {
                g_music_fetch_failed_logged = 0;
                music_queue_rebuild(1);
                log_msg("music queue updated: HA=%d TF=%d total=%d", g_music_ha_n, g_music_tf_cache_n, g_music_track_n);
            } else {
                log_msg("music HA list parse failed");
            }
        } else if (g_state == ST_MUSIC && !g_music_fetch_failed_logged) {
            g_music_fetch_failed_logged = 1;
            log_msg("music HA list fetch failed rc=%d", rc);
        }
    }
    if (g_state == ST_MUSIC && !g_music_fetch_busy) {
        if (g_music_fetch_last_ms == 0 || now - g_music_fetch_last_ms >= 45000) {
            g_music_fetch_last_ms = now;
            if (music_ha_fetch_start() == 0) log_msg("music HA list fetch start");
        }
    }
}

static int music_match_queue_index(const char *id, const char *title)
{
    if (id && id[0]) {
        for (int i = 0; i < g_music_track_n; i++)
            if (!g_music_tracks[i].is_local && !strcmp(g_music_tracks[i].id, id)) return i;
    }
    if (title && title[0]) {
        for (int i = 0; i < g_music_track_n; i++)
            if (music_text_match(g_music_tracks[i].title, title)) return i;
    }
    return -1;
}

static int music_auto_next_index(int *out)
{
    int n = g_music_track_n;
    if (n <= 0 || !out) return 0;
    int idx = g_music_sel;
    if (idx < 0 || idx >= n) idx = 0;
    int nxt = -1;
    if (g_music_mode == MUSIC_MODE_ONE) {
        nxt = idx;
    } else if (g_music_mode == MUSIC_MODE_RANDOM) {
        if (n == 1) nxt = 0;
        else {
            unsigned r = (unsigned)((mono_ms() / 13 + (uint64_t)(idx + 3) * 19) % (uint64_t)(n - 1));
            nxt = (idx + 1 + (int)r) % n;
        }
    } else if (idx + 1 < n) {
        nxt = idx + 1;
    } else if (g_music_mode == MUSIC_MODE_REPEAT) {
        nxt = 0;
    }
    if (nxt < 0) return 0;
    *out = nxt;
    return 1;
}

static int music_manual_step_index(int dir)
{
    int n = g_music_track_n;
    if (n <= 0) return -1;
    int idx = g_music_sel;
    if (idx < 0 || idx >= n) idx = 0;
    if (g_music_mode == MUSIC_MODE_RANDOM && n > 1) {
        unsigned r = (unsigned)((mono_ms() / 11 + (uint64_t)(idx + 5) * 17) % (uint64_t)(n - 1));
        return (idx + 1 + (int)r) % n;
    }
    int nxt = idx + (dir >= 0 ? 1 : -1);
    if (nxt < 0) nxt += n;
    if (nxt >= n) nxt -= n;
    return nxt;
}

static int music_play_index(int idx, int wrap)
{
    if (g_music_track_n <= 0) {
        snprintf(g_music_msg, sizeof(g_music_msg), "暂无歌曲：请连接 HA 控制台或添加 TF 音乐");
        g_music_msg_until_ms = mono_ms() + 2200;
        g_music_ui_ms = 0;
        return -1;
    }
    if (wrap) {
        while (idx < 0) idx += g_music_track_n;
        idx %= g_music_track_n;
    }
    if (idx < 0 || idx >= g_music_track_n) idx = 0;
    g_music_sel = idx;
    g_music_lyric_idx = -2;
    g_music_lyric_n = 0;
    music_track_t *tr = &g_music_tracks[idx];
    int rc;
    if (tr->is_local) {
        music_load_lyrics(idx);
        char epath[512], etitle[256];
        music_json_escape_str(tr->path, epath, sizeof(epath));
        music_json_escape_str(tr->title, etitle, sizeof(etitle));
        char cmd[1024];
        snprintf(cmd, sizeof(cmd), "{\"cmd\":\"play_local\",\"path\":\"%s\",\"title\":\"%s\"}", epath, etitle);
        rc = music_sair_send(cmd);
    } else {
        char eid[128];
        music_json_escape_str(tr->id, eid, sizeof(eid));
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "{\"cmd\":\"music_play\",\"query\":\"%s\"}", eid);
        rc = music_sair_send(cmd);
    }
    if (rc != 0) {
        snprintf(g_music_msg, sizeof(g_music_msg), "播放服务不可用");
        g_music_msg_until_ms = mono_ms() + 2000;
        log_msg("music play failed: sair not running (%s %s)", tr->is_local ? "TF" : "HA", tr->title);
        g_music_ui_ms = 0;
        return -1;
    }
    snprintf(g_music_title, sizeof(g_music_title), "%s", tr->title);
    g_music_playing = 1;
    g_music_paused = 0;
    g_music_pos = 0;
    g_music_dur = tr->duration;
    g_music_status_song = 1;
    g_music_external = 0;
    g_music_was_playing = 0;
    g_music_local_active = 1;
    g_music_queue_active = 1;
    g_music_ending_handled = 1;   /* 等待新状态离开 ended 后复位，防止旧 ended 重触发切歌 */
    g_music_no_autonext_until_ms = 0;
    g_music_poll_ms = mono_ms() + 500;
    g_music_ui_ms = 0;
    log_msg("music play #%d/%d [%s]: %s (%s)", idx + 1, g_music_track_n,
            tr->is_local ? "TF" : "HA", tr->title, tr->is_local ? tr->path : tr->id);
    return 0;
}

static void music_toggle_play(void)
{
    uint64_t now = mono_ms();
    if (g_music_playing || g_music_paused) {
        if (music_sair_simple("media_toggle") != 0) {
            snprintf(g_music_msg, sizeof(g_music_msg), "播放服务不可用");
            g_music_msg_until_ms = now + 1800;
        } else {
            g_music_paused = !g_music_paused;
            g_music_no_autonext_until_ms = 0;
            log_msg("music toggle -> paused=%d", g_music_paused);
        }
    } else if (g_music_track_n > 0) {
        music_play_index(g_music_sel, 1);
    } else if (g_music_title[0] && music_sair_simple("media_toggle") == 0) {
        g_music_no_autonext_until_ms = 0;
    } else {
        snprintf(g_music_msg, sizeof(g_music_msg), "暂无歌曲");
        g_music_msg_until_ms = now + 2000;
    }
    g_music_ui_ms = 0;
}

static void music_step(int dir)
{
    if (g_music_track_n <= 0) {
        snprintf(g_music_msg, sizeof(g_music_msg), "暂无歌曲");
        g_music_msg_until_ms = mono_ms() + 2000;
        g_music_ui_ms = 0;
        return;
    }
    int idx = music_manual_step_index(dir);
    if (idx >= 0) music_play_index(idx, 1);
}

static void music_stop_current(void)
{
    music_sair_simple("media_stop");
    g_music_playing = 0;
    g_music_paused = 0;
    g_music_pos = 0;
    g_music_local_active = 0;
    g_music_queue_active = 0;
    g_music_ending_handled = 1;
    g_music_was_playing = 0;
    g_music_no_autonext_until_ms = mono_ms() + 2500;
    g_music_poll_ms = mono_ms() + 650;
    g_music_ui_ms = 0;
    log_msg("music stop by user");
}

static void music_seek_to(int pos)
{
    if (pos < 0) pos = 0;
    if (g_music_dur > 0 && pos > g_music_dur) pos = g_music_dur;
    char j[96];
    snprintf(j, sizeof(j), "{\"cmd\":\"media_seek\",\"pos\":%d}", pos);
    if (music_sair_send(j) == 0) {
        g_music_pos = pos;
        g_music_ui_ms = 0;
        log_msg("music seek -> %d/%d", pos, g_music_dur);
    }
}

static int music_json_bool(const char *json, const char *key)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
    return strncmp(p, "true", 4) == 0 ? 1 : 0;
}

static int music_song_playing_now(void)
{
    FILE *f = fopen(MUSIC_SAIR_STATUS_FILE, "r");
    if (!f) return 0;
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return 0;
    buf[n] = '\0';
    int playing = music_json_bool(buf, "playing");
    int paused = music_json_bool(buf, "paused");
    int song = music_json_bool(buf, "song");
    return song && (playing || paused);
}

static int music_text_match(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a == ' ' || *a == '\t') a++;
    while (*b == ' ' || *b == '\t') b++;
    return strcmp(a, b) == 0;
}

static void music_poll_status(void)
{
    FILE *f = fopen(MUSIC_SAIR_STATUS_FILE, "r");
    if (!f) return;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return;
    buf[n] = '\0';
    int playing = music_json_bool(buf, "playing");
    int paused = music_json_bool(buf, "paused");
    int song = music_json_bool(buf, "song");
    int ended = music_json_bool(buf, "ended");
    char title[128] = "", id[64] = "";
    wx_json_str(buf, "title", title, sizeof(title));
    wx_json_str(buf, "id", id, sizeof(id));
    double pos = 0, dur = 0;
    wx_json_num(buf, "pos", &pos);
    wx_json_num(buf, "duration", &dur);
    int npos = (int)(pos + 0.5);
    int ndur = (int)(dur + 0.5);
    uint64_t now = mono_ms();

    /* 无播放且不是自然播完队列歌曲时忽略上一首残留标题；自然播完保留标题/id 供队列定位 */
    if (!playing && !paused && !g_music_local_active && !(ended && g_music_queue_active)) {
        title[0] = '\0';
        id[0] = '\0';
        song = 0;
        npos = 0;
        ndur = 0;
    }

    int changed = (playing != g_music_playing) || (paused != g_music_paused) ||
                  (song != g_music_status_song) ||
                  (strcmp(title, g_music_title) != 0) ||
                  (!playing && !paused && ((npos != g_music_pos) || (ndur != g_music_dur)));
    g_music_playing = playing;
    g_music_paused = paused;
    g_music_status_song = song;
    g_music_pos = npos;
    g_music_dur = ndur;

    /* 把当前播放/刚播完的歌曲对应到统一队列（HA 歌单 + TF 本地） */
    int qidx = -1;
    if (title[0] || id[0]) qidx = music_match_queue_index(id, title);
    if (qidx >= 0) {
        g_music_sel = qidx;
        g_music_external = 0;
        if (playing || paused || ended) g_music_queue_active = 1;
        if (g_music_tracks[qidx].is_local) {
            if (g_music_view == 0) music_load_lyrics(qidx);
        } else {
            g_music_lyric_idx = -2;
            g_music_lyric_n = 0;
        }
    } else if (playing || paused) {
        g_music_external = 1;
        g_music_queue_active = 0;
        g_music_lyric_idx = -2;
        g_music_lyric_n = 0;
    }
    if (title[0]) {
        if (strcmp(title, g_music_title) != 0) snprintf(g_music_title, sizeof(g_music_title), "%s", title);
    } else if (!playing && !paused && !g_music_local_active && !(ended && g_music_queue_active)) {
        g_music_title[0] = '\0';
        g_music_external = 0;
    }

    if (playing || paused || !ended) g_music_ending_handled = 0;

    /* 自然播完自动推进：由 sair 的 ended=true 触发，顺序/随机/列表循环/单曲循环 */
    if (ended && !playing && !paused) {
        if (!g_music_ending_handled) {
            g_music_ending_handled = 1;
            if (g_music_queue_active && now >= g_music_no_autonext_until_ms) {
                int nxt = -1;
                if (music_auto_next_index(&nxt)) {
                    log_msg("music ended -> auto next (%s) #%d/%d", music_mode_name(g_music_mode), nxt + 1, g_music_track_n);
                    music_play_index(nxt, 0);
                    g_music_ui_ms = 0;
                    return;
                }
                log_msg("music ended -> stop (order end)");
            }
        }
    }

    if (changed) g_music_ui_ms = 0;
}

/* ---- 文本编码 / ID3 / LRC 元数据（TF 卡中文歌曲名与歌词支持 UTF-8 / GBK / UTF-16） ---- */
static int music_utf8_valid(const unsigned char *s, int n)
{
    int i = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c < 0x80) { i++; continue; }
        int need;
        if ((c & 0xE0) == 0xC0) { if (c < 0xC2) return 0; need = 1; }
        else if ((c & 0xF0) == 0xE0) { need = 2; }
        else if ((c & 0xF8) == 0xF0) { need = 3; }
        else return 0;
        if (i + need >= n) return 0;
        for (int k = 1; k <= need; k++) {
            if ((s[i + k] & 0xC0) != 0x80) return 0;
        }
        i += need + 1;
    }
    return 1;
}

static int music_utf8_put(char *out, int cap, int pos, uint32_t cp)
{
    if (cp == 0 || cp > 0x10FFFF) return pos;
    if (cp < 0x80) {
        if (pos + 1 < cap) out[pos++] = (char)cp;
    } else if (cp < 0x800) {
        if (pos + 2 < cap) {
            out[pos++] = (char)(0xC0 | (cp >> 6));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (pos + 3 < cap) {
            out[pos++] = (char)(0xE0 | (cp >> 12));
            out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        }
    } else {
        if (pos + 4 < cap) {
            out[pos++] = (char)(0xF0 | (cp >> 18));
            out[pos++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    return pos;
}

static int music_gbk_decode(const unsigned char *in, int len, char *out, int cap)
{
    int o = 0;
    for (int i = 0; i < len && o < cap - 1; ) {
        unsigned char c = in[i];
        if (c == 0) break;
        if (c < 0x80) {
            out[o++] = (char)c;
            i++;
        } else if (c >= XCLOCK_GBK_LEAD_MIN && c <= XCLOCK_GBK_LEAD_MAX && i + 1 < len) {
            unsigned char t = in[i + 1];
            if (t >= XCLOCK_GBK_TRAIL_MIN && t <= XCLOCK_GBK_TRAIL_MAX) {
                int idx = (c - XCLOCK_GBK_LEAD_MIN) * XCLOCK_GBK_STRIDE + (t - XCLOCK_GBK_TRAIL_MIN);
                uint16_t cp = g_xclock_gbk_table[idx];
                if (cp) {
                    o = music_utf8_put(out, cap, o, cp);
                    i += 2;
                    continue;
                }
            }
            if (o < cap - 1) out[o++] = '?';
            i++;
        } else {
            if (o < cap - 1) out[o++] = '?';
            i++;
        }
    }
    out[o] = '\0';
    return o;
}

static int music_decode_text(const unsigned char *in, int len, int enc, char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    out[0] = '\0';
    if (!in || len <= 0) return 0;
    /* 去掉尾部 0 填充 */
    while (len > 0 && (in[len - 1] == 0 || in[len - 1] == ' ' || in[len - 1] == '\r' || in[len - 1] == '\n')) len--;
    if (len <= 0) return 0;
    if (enc == 1 || enc == 2) {
        int be = (enc == 2);
        int off = 0;
        if (enc == 1 && len >= 2) {
            if (in[0] == 0xFF && in[1] == 0xFE) { be = 0; off = 2; }
            else if (in[0] == 0xFE && in[1] == 0xFF) { be = 1; off = 2; }
        }
        int o = 0;
        for (int i = off; i + 1 < len && o < cap - 1; i += 2) {
            uint32_t w = be ? ((in[i] << 8) | in[i + 1]) : ((in[i + 1] << 8) | in[i]);
            if (w == 0) break;
            if (w >= 0xD800 && w <= 0xDBFF && i + 3 < len) {
                uint32_t w2 = be ? ((in[i + 2] << 8) | in[i + 3]) : ((in[i + 3] << 8) | in[i + 2]);
                if (w2 >= 0xDC00 && w2 <= 0xDFFF) {
                    w = 0x10000 + ((w - 0xD800) << 10) + (w2 - 0xDC00);
                    i += 2;
                }
            }
            o = music_utf8_put(out, cap, o, w);
        }
        out[o] = '\0';
        return o;
    }
    if (music_utf8_valid(in, len)) {
        int n = len < cap - 1 ? len : cap - 1;
        memcpy(out, in, (size_t)n);
        out[n] = '\0';
        return n;
    }
    return music_gbk_decode(in, len, out, cap);
}

static int music_sidecar_lrc_read(const char *mp3path, char *out, int cap)
{
    if (!mp3path || !out || cap <= 1) return 0;
    out[0] = '\0';
    char lrc[256];
    snprintf(lrc, sizeof(lrc), "%s", mp3path);
    char *dot = strrchr(lrc, '.');
    if (!dot) return 0;
    snprintf(dot, sizeof(lrc) - (size_t)(dot - lrc), ".lrc");
    FILE *f = fopen(lrc, "rb");
    if (!f) {
        char *dot2 = strrchr(lrc, '.');
        if (dot2) snprintf(dot2, sizeof(lrc) - (size_t)(dot2 - lrc), ".LRC");
        f = fopen(lrc, "rb");
    }
    if (!f) return 0;
    unsigned char raw[32768];
    size_t n = fread(raw, 1, sizeof(raw), f);
    fclose(f);
    if (n == 0) return 0;
    int off = 0;
    if (n >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) off = 3;
    int len = (int)n - off;
    if (music_utf8_valid(raw + off, len)) {
        int cp = len < cap - 1 ? len : cap - 1;
        memcpy(out, raw + off, (size_t)cp);
        out[cp] = '\0';
        return cp;
    }
    return music_gbk_decode(raw + off, len, out, cap);
}

static void music_read_lrc_header(const char *mp3path, char *title, int tcap, char *artist, int acap)
{
    char *buf = (char *)malloc(32768);
    if (!buf) return;
    if (music_sidecar_lrc_read(mp3path, buf, 32768) > 0) {
        char *p = buf;
        for (int lines = 0; lines < 30 && *p; lines++) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            size_t l = strlen(p);
            while (l > 0 && (p[l - 1] == '\r' || p[l - 1] == ' ')) p[--l] = '\0';
            if (strncmp(p, "[ti:", 4) == 0) {
                char *e = strchr(p + 4, ']');
                if (e && (!title[0])) {
                    *e = '\0';
                    if (p[4]) snprintf(title, (size_t)tcap, "%s", p + 4);
                }
            } else if (strncmp(p, "[ar:", 4) == 0) {
                char *e = strchr(p + 4, ']');
                if (e && (!artist[0])) {
                    *e = '\0';
                    if (p[4]) snprintf(artist, (size_t)acap, "%s", p + 4);
                }
            }
            if (title[0] && artist[0]) break;
            if (!nl) break;
            p = nl + 1;
        }
    }
    free(buf);
}

static void music_read_id3(const char *path, char *title, int tcap, char *artist, int acap)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    unsigned char hdr[10];
    if (fread(hdr, 1, 10, f) == 10 && hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3' && hdr[3] >= 3) {
        int ver = hdr[3];
        int flags = hdr[5];
        int size = ((hdr[6] & 0x7F) << 21) | ((hdr[7] & 0x7F) << 14) | ((hdr[8] & 0x7F) << 7) | (hdr[9] & 0x7F);
        if (size > 0 && size < 1024 * 1024) {
            int rlen = size > 65536 ? 65536 : size;
            unsigned char *buf = (unsigned char *)malloc((size_t)rlen);
            if (buf) {
                int got = (int)fread(buf, 1, (size_t)rlen, f);
                int pos = 0;
                if (ver == 3 && got > 4 && (flags & 0x80)) pos += 4; /* extended header 粗略跳过 */
                while (pos + 10 <= got) {
                    if (buf[pos] == 0) break;
                    char id[5];
                    memcpy(id, buf + pos, 4);
                    id[4] = '\0';
                    int ok = 1;
                    for (int k = 0; k < 4; k++) if (!isupper((unsigned char)id[k]) && !isdigit((unsigned char)id[k])) ok = 0;
                    if (!ok) break;
                    int fsz;
                    if (ver >= 4)
                        fsz = ((buf[pos + 4] & 0x7F) << 21) | ((buf[pos + 5] & 0x7F) << 14) | ((buf[pos + 6] & 0x7F) << 7) | (buf[pos + 7] & 0x7F);
                    else
                        fsz = (buf[pos + 4] << 24) | (buf[pos + 5] << 16) | (buf[pos + 6] << 8) | buf[pos + 7];
                    if (fsz <= 1 || pos + 10 + fsz > got) break;
                    unsigned char *data = buf + pos + 10;
                    int enc = data[0];
                    if (strcmp(id, "TIT2") == 0 && !title[0]) {
                        music_decode_text(data + 1, fsz - 1, enc, title, tcap);
                    } else if (strcmp(id, "TPE1") == 0 && !artist[0]) {
                        music_decode_text(data + 1, fsz - 1, enc, artist, acap);
                    }
                    if (title[0] && artist[0]) break;
                    pos += 10 + fsz;
                }
                free(buf);
            }
        }
    }
    /* ID3v1 兜底（最后 128 字节 TAG） */
    if (!title[0] || !artist[0]) {
        if (fseek(f, -128, SEEK_END) == 0) {
            unsigned char tag[128];
            if (fread(tag, 1, 128, f) == 128 && memcmp(tag, "TAG", 3) == 0) {
                if (!title[0]) music_decode_text(tag + 3, 30, 0, title, tcap);
                if (!artist[0]) music_decode_text(tag + 33, 30, 0, artist, acap);
            }
        }
    }
    fclose(f);
}

static void music_fill_meta(const char *full, music_track_t *tr)
{
    char title[96] = "";
    char artist[64] = "";
    music_read_id3(full, title, sizeof(title), artist, sizeof(artist));
    music_read_lrc_header(full, title, sizeof(title), artist, sizeof(artist));
    if (!title[0]) {
        const char *base = strrchr(full, '/');
        base = base ? base + 1 : full;
        snprintf(title, sizeof(title), "%s", base);
        char *dot = strrchr(title, '.');
        if (dot) *dot = '\0';
        /* 去掉常见编号前缀：01. / 01 - / 01_ */
        char *p = title;
        int digits = 0;
        while (*p && isdigit((unsigned char)*p)) { p++; digits++; }
        if (digits > 0 && (*p == '.' || *p == '-' || *p == '_' || *p == ' ')) {
            while (*p == '.' || *p == '-' || *p == '_' || *p == ' ') p++;
            if (*p) snprintf(title, sizeof(title), "%s", p);
        }
        if (!title[0]) snprintf(title, sizeof(title), "未知歌曲");
    }
    snprintf(tr->title, sizeof(tr->title), "%s", title);
    snprintf(tr->artist, sizeof(tr->artist), "%s", artist);
}

static int music_ext_ok(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    dot++;
    return strcasecmp(dot, "mp3") == 0 || strcasecmp(dot, "wav") == 0 ||
           strcasecmp(dot, "flac") == 0 || strcasecmp(dot, "m4a") == 0 ||
           strcasecmp(dot, "aac") == 0 || strcasecmp(dot, "ogg") == 0 ||
           strcasecmp(dot, "opus") == 0;
}

static int music_tf_dirs(char dirs[][160], int max)
{
    int n = 0;
    FILE *f = fopen(MUSIC_FOLDER_PATH, "r");
    if (f) {
        char line[220];
        while (fgets(line, sizeof(line), f) && n < max) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            size_t ln = strlen(p);
            while (ln > 0 && (p[ln - 1] == '\n' || p[ln - 1] == '\r' || p[ln - 1] == ' ' || p[ln - 1] == '\t'))
                p[--ln] = '\0';
            while (ln > 1 && p[ln - 1] == '/') p[--ln] = '\0';
            if (ln == 0) continue;
            if (strstr(p, "..")) continue;
            if (strncmp(p, "/mnt/", 5) != 0 && strcmp(p, "/var/upgrade/music") != 0 &&
                strncmp(p, "/var/upgrade/music/", 19) != 0) continue;
            int dup = 0;
            for (int i = 0; i < n; i++) if (!strcmp(dirs[i], p)) { dup = 1; break; }
            if (!dup) snprintf(dirs[n++], 160, "%s", p);
        }
        fclose(f);
    }
    if (n > 0) {
        int exist = 0;
        for (int i = 0; i < n; i++) {
            struct stat st;
            if (stat(dirs[i], &st) == 0 && S_ISDIR(st.st_mode)) { exist = 1; break; }
        }
        if (exist) return n;
        log_msg("music TF custom folders missing, fallback to defaults");
        n = 0;
    }
    static const char *defs[] = { "/mnt/udisk", "/mnt/card", "/mnt/external", "/mnt/sdcard", "/var/upgrade/music" };
    for (int i = 0; i < 5 && n < max; i++) snprintf(dirs[n++], 160, "%s", defs[i]);
    return n;
}

static void music_scan_dir_local(const char *dir, int depth)
{
    if (g_music_tf_cache_n >= MUSIC_MAX_TRACKS || depth > 2) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && g_music_tf_cache_n < MUSIC_MAX_TRACKS) {
        if (e->d_name[0] == '.') continue;
        char full[256];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 2) music_scan_dir_local(full, depth + 1);
            continue;
        }
        if (!S_ISREG(st.st_mode) || !music_ext_ok(e->d_name)) continue;
        music_track_t *tr = &g_music_tf_cache[g_music_tf_cache_n];
        memset(tr, 0, sizeof(*tr));
        snprintf(tr->path, sizeof(tr->path), "%s", full);
        music_fill_meta(full, tr);
        tr->is_local = 1;
        tr->favorite = 0;
        tr->duration = 0;
        g_music_tf_cache_n++;
    }
    closedir(d);
}

static void music_scan_local_cache(void)
{
    g_music_tf_cache_n = 0;
    char dirs[8][160];
    int nd = music_tf_dirs(dirs, 8);
    for (int i = 0; i < nd; i++) music_scan_dir_local(dirs[i], 0);
    log_msg("music scan TF: %d tracks in %d dirs (first=%s)", g_music_tf_cache_n, nd, nd > 0 ? dirs[0] : "");
}

static void music_queue_rebuild(int preserve_ui)
{
    char keep_id[48] = "", keep_path[256] = "";
    if (g_music_sel >= 0 && g_music_sel < g_music_track_n) {
        snprintf(keep_id, sizeof(keep_id), "%s", g_music_tracks[g_music_sel].id);
        snprintf(keep_path, sizeof(keep_path), "%s", g_music_tracks[g_music_sel].path);
    }
    int n = 0;
    for (int i = 0; i < g_music_ha_n && n < MUSIC_MAX_TRACKS; i++) {
        g_music_tracks[n] = g_music_ha_cache[i];
        g_music_tracks[n].is_local = 0;
        n++;
    }
    for (int i = 0; i < g_music_tf_cache_n && n < MUSIC_MAX_TRACKS; i++) {
        g_music_tracks[n] = g_music_tf_cache[i];
        g_music_tracks[n].is_local = 1;
        n++;
    }
    g_music_track_n = n;
    int sel = -1;
    if (keep_id[0]) {
        for (int i = 0; i < n; i++)
            if (!g_music_tracks[i].is_local && !strcmp(g_music_tracks[i].id, keep_id)) { sel = i; break; }
    } else if (keep_path[0]) {
        for (int i = 0; i < n; i++)
            if (g_music_tracks[i].is_local && !strcmp(g_music_tracks[i].path, keep_path)) { sel = i; break; }
    } else if (g_music_sel >= 0 && g_music_sel < n) {
        sel = g_music_sel;
    }
    if (sel < 0) sel = 0;
    if (n <= 0) sel = 0;
    g_music_sel = sel;
    g_music_lyric_idx = -2;
    g_music_lyric_n = 0;
    if (sel >= 0 && sel < n && g_music_tracks[sel].is_local && !g_music_external)
        music_load_lyrics(sel);
    music_list_clamp_scroll();
    if (preserve_ui) g_music_ui_ms = 0;
}

static void music_lrc_add(int t_ms, const char *txt)
{
    if (g_music_lyric_n >= MUSIC_MAX_LRC) return;
    while (*txt == ' ' || *txt == '\t') txt++;
    int n = (int)strlen(txt);
    while (n > 0 && (txt[n - 1] == '\n' || txt[n - 1] == '\r' || txt[n - 1] == ' ' || txt[n - 1] == '\t')) n--;
    if (n <= 0) return;
    int idx = g_music_lyric_n;
    g_music_lyric_times[idx] = t_ms;
    if (n > (int)sizeof(g_music_lyrics[0]) - 1) n = (int)sizeof(g_music_lyrics[0]) - 1;
    memcpy(g_music_lyrics[idx], txt, (size_t)n);
    g_music_lyrics[idx][n] = '\0';
    g_music_lyric_n++;
}

static void music_load_lyrics(int idx)
{
    if (idx == g_music_lyric_idx) return;
    g_music_lyric_idx = idx;
    g_music_lyric_n = 0;
    if (idx < 0 || idx >= g_music_track_n) return;
    if (!g_music_tracks[idx].is_local || !g_music_tracks[idx].path[0]) return;
    char *raw = (char *)malloc(32768);
    if (!raw) return;
    if (music_sidecar_lrc_read(g_music_tracks[idx].path, raw, 32768) <= 0) {
        free(raw);
        return;
    }
    char *p = raw;
    for (int line_no = 0; *p && g_music_lyric_n < MUSIC_MAX_LRC; line_no++) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        size_t ll = strlen(p);
        while (ll > 0 && (p[ll - 1] == '\r' || p[ll - 1] == ' ' || p[ll - 1] == '\t')) p[--ll] = '\0';
        if (*p == '[') {
            int times[8], tn = 0;
            char *q = p;
            while (*q == '[' && tn < 8) {
                char *end = strchr(q, ']');
                if (!end) break;
                char *c = memchr(q, ':', (size_t)(end - q));
                if (!c) break; /* [ti:] [ar:] 等标签 */
                int mm = atoi(q + 1);
                int ss = atoi(c + 1);
                int ms = 0;
                char *d = strchr(c + 1, '.');
                if (d && d < end) {
                    char frac[8] = "";
                    int fl = (int)(end - d - 1);
                    if (fl > 3) fl = 3;
                    if (fl > 0) memcpy(frac, d + 1, (size_t)fl);
                    while (strlen(frac) < 3) strcat(frac, "0");
                    ms = atoi(frac);
                }
                times[tn++] = (mm * 60 + ss) * 1000 + ms;
                q = end + 1;
                while (*q == ' ') q++;
            }
            if (tn > 0) {
                for (int i = 0; i < tn; i++) {
                    music_lrc_add(times[i], q);
                    if (g_music_lyric_n >= MUSIC_MAX_LRC) break;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(raw);
    /* 按时间插入排序 */
    for (int i = 1; i < g_music_lyric_n; i++) {
        int kt = g_music_lyric_times[i];
        char kl[120];
        snprintf(kl, sizeof(kl), "%s", g_music_lyrics[i]);
        int j = i - 1;
        while (j >= 0 && g_music_lyric_times[j] > kt) {
            g_music_lyric_times[j + 1] = g_music_lyric_times[j];
            snprintf(g_music_lyrics[j + 1], sizeof(g_music_lyrics[j + 1]), "%s", g_music_lyrics[j]);
            j--;
        }
        g_music_lyric_times[j + 1] = kt;
        snprintf(g_music_lyrics[j + 1], sizeof(g_music_lyrics[j + 1]), "%s", kl);
    }
    log_msg("music lrc loaded: %d lines for %s", g_music_lyric_n, g_music_tracks[idx].title);
}

static void music_draw_note_icon(int cx, int cy, uint16_t col, uint16_t bg)
{
    /* 双音符整体外接框相对 (cx,cy) 严格居中 */
    ui_fill_round_rect(cx - 9, cy - 18, 5, 27, 2, col);
    ui_fill_round_rect(cx + 11, cy - 22, 5, 27, 2, col);
    for (int i = 0; i < 6; i++) ui_fill_rect(cx - 9, cy - 18 + i, 20, 2, col);
    ui_fill_circle(cx - 10, cy + 9, 8, col);
    ui_fill_circle(cx + 10, cy + 5, 8, col);
    ui_fill_circle(cx - 10, cy + 9, 3, bg);
    ui_fill_circle(cx + 10, cy + 5, 3, bg);
}

static void music_draw_arrow(int cx, int cy, int dir, int sz, uint16_t col)
{
    /* 干净的实心三角：按外接框居中，加少量光学偏移让视觉不偏 */
    int shift = (sz >= 14) ? 2 : 1;
    cx += (dir > 0) ? shift : -shift;
    for (int dy = -sz; dy <= sz; dy++) {
        int ady = dy < 0 ? -dy : dy;
        int ww = 2 * sz - (ady * 2 * sz) / (sz + 1);
        if (ww <= 0) continue;
        int bx = (dir < 0) ? (cx + sz - ww) : (cx - sz);
        ui_fill_rect(bx, cy + dy, ww, 1, col);
    }
}

static void music_draw_vinyl(int cx, int cy, uint64_t now)
{
    /* 浅色卡片上的黑胶唱片：深炭色盘面 + 珊瑚橙标签，跳动的青绿/玫红标记点 */
    uint16_t c_ring = RGB565(255, 214, 196);
    uint16_t c_disc = RGB565(38, 43, 56);
    uint16_t c_groove = RGB565(62, 69, 86);
    uint16_t c_lbl = RGB565(244, 107, 78);
    uint16_t c_lbl2 = RGB565(255, 211, 143);
    ui_fill_circle(cx, cy, 80, RGB565(255, 240, 230));
    ui_fill_circle(cx, cy, 75, c_ring);
    ui_fill_circle(cx, cy, 70, c_disc);
    for (int r = 64; r >= 32; r -= 7) {
        ui_fill_circle(cx, cy, r, c_groove);
        ui_fill_circle(cx, cy, r - 2, c_disc);
    }
    float ang = (float)((now / 14) % 628) / 100.0f;
    int hx = cx + (int)(cosf(ang) * 52.0f), hy = cy + (int)(sinf(ang) * 52.0f);
    ui_fill_circle(hx, hy, 5, RGB565(35, 178, 166));
    int hx2 = cx + (int)(cosf(ang + 3.14159f) * 59.0f), hy2 = cy + (int)(sinf(ang + 3.14159f) * 59.0f);
    ui_fill_circle(hx2, hy2, 4, RGB565(233, 103, 145));
    ui_fill_circle(cx, cy, 26, c_lbl);
    ui_fill_circle(cx, cy, 21, c_lbl2);
    music_draw_note_icon(cx, cy, RGB565(48, 42, 52), c_lbl2);
    ui_fill_circle(cx, cy, 4, RGB565(38, 43, 56));
}

static void music_draw_eq(int cx, int base_y, int n, int bw, int gap, uint64_t now, int playing, int paused, uint16_t bg)
{
    static const uint16_t cols[4] = { RGB565(242, 107, 78), RGB565(38, 174, 162), RGB565(238, 166, 52), RGB565(104, 120, 214) };
    int total = n * bw + (n - 1) * gap;
    int x0 = cx - total / 2;
    float t = (float)(now % 100000) / 150.0f;
    for (int i = 0; i < n; i++) {
        int bx = x0 + i * (bw + gap);
        /* 只擦除每根均衡器柱自身的窄列，避免整块区域闪白 */
        ui_fill_rect(bx, base_y - 28, bw, 28, bg);
        int h;
        if (playing && !paused) {
            float a = sinf(t + i * 0.9f) * 0.5f + 0.5f;
            float b = sinf(t * 0.53f + i * 1.7f) * 0.5f + 0.5f;
            h = 7 + (int)((a * 0.6f + b * 0.4f) * 20.0f);
        } else if (paused) {
            h = 7;
        } else {
            h = 4;
        }
        if (h > 27) h = 27;
        uint16_t col = (playing && !paused) ? cols[i % 4] : RGB565(230, 214, 200);
        ui_fill_round_rect(bx, base_y - h, bw, h, 3, col);
    }
}

static void music_center_clip(int cx, int y, const char *s, int size, uint16_t col, int maxw)
{
    char buf[192];
    snprintf(buf, sizeof(buf), "%s", s ? s : "");
    while (strlen(buf) > 0 && ui_text_width(buf, size) > maxw) {
        size_t n = strlen(buf);
        if (n == 0) break;
        buf[--n] = '\0';
        while (n > 0 && (((unsigned char)buf[n - 1]) & 0xC0) == 0x80) buf[--n] = '\0';
    }
    int w = ui_text_width(buf, size);
    ui_draw_text(cx - w / 2, y, buf, size, col);
}

static void music_draw_progress_static(void)
{
    uint16_t c_card = RGB565(255, 255, 255);
    uint16_t c_dim = RGB565(137, 125, 144);
    uint16_t c_coral = RGB565(242, 107, 78);
    uint16_t c_track = RGB565(245, 229, 217);
    ui_fill_rect(MUSIC_SEEK_X - 4, MUSIC_SEEK_Y - 6, MUSIC_SEEK_W + 8, MUSIC_SEEK_H + 30, c_card);
    ui_fill_round_rect(MUSIC_SEEK_X, MUSIC_SEEK_Y, MUSIC_SEEK_W, MUSIC_SEEK_H, 4, c_track);
    int dur = g_music_dur > 0 ? g_music_dur : 0;
    int ratio = 0;
    if (dur > 0 && g_music_pos > 0) {
        ratio = (int)((long long)g_music_pos * 1000 / dur);
        if (ratio > 1000) ratio = 1000;
    }
    int fw = MUSIC_SEEK_W * ratio / 1000;
    if (fw > 4) ui_fill_round_rect(MUSIC_SEEK_X, MUSIC_SEEK_Y, fw, MUSIC_SEEK_H, 4, c_coral);
    int knob_x = MUSIC_SEEK_X + fw;
    if (knob_x < MUSIC_SEEK_X + 5) knob_x = MUSIC_SEEK_X + 5;
    if (knob_x > MUSIC_SEEK_X + MUSIC_SEEK_W - 5) knob_x = MUSIC_SEEK_X + MUSIC_SEEK_W - 5;
    ui_fill_circle(knob_x, MUSIC_SEEK_Y + MUSIC_SEEK_H / 2, 7, c_coral);
    ui_fill_circle(knob_x, MUSIC_SEEK_Y + MUSIC_SEEK_H / 2, 3, c_card);
    char ct[16], dt[16];
    int ps = g_music_pos < 0 ? 0 : g_music_pos;
    int ds = dur;
    snprintf(ct, sizeof(ct), "%d:%02d", ps / 60, ps % 60);
    snprintf(dt, sizeof(dt), "%d:%02d", ds / 60, ds % 60);
    ui_draw_text(MUSIC_SEEK_X, MUSIC_SEEK_Y + 14, ct, 12, c_dim);
    int dw = ui_text_width(dt, 12);
    ui_draw_text(MUSIC_SEEK_X + MUSIC_SEEK_W - dw, MUSIC_SEEK_Y + 14, dt, 12, c_dim);
}

static void music_draw_disc_anim_only(uint64_t now)
{
    if (!g_page) return;
    /* 调用方已选中后台缓冲页：按由外到内的顺序重绘黑胶同心圆覆盖旧标记点，
     * 均衡器只擦各自窄列；整帧完成后统一翻页显示，绝不直接修改可见页。 */
    int cx = 205, cy = 222;
    music_draw_vinyl(cx, cy, now);
    music_draw_eq(cx, 334, 11, 10, 6, now, g_music_playing, g_music_paused, RGB565(255, 255, 255));
}

static int music_current_lyric_index(void)
{
    if (g_music_lyric_n <= 0) return -1;
    int t = g_music_pos * 1000;
    int cur = -1;
    for (int i = 0; i < g_music_lyric_n; i++) {
        if (g_music_lyric_times[i] <= t) cur = i;
        else break;
    }
    return cur;
}

static void music_draw_controls(void)
{
    uint16_t c_ink = RGB565(43, 50, 71);
    uint16_t c_coral = RGB565(242, 107, 78);
    uint16_t c_coral_soft = RGB565(255, 228, 217);
    uint16_t c_teal = RGB565(27, 158, 148);
    uint16_t c_rose = RGB565(224, 92, 132);
    uint16_t c_btn = RGB565(255, 250, 244);
    uint16_t c_border = RGB565(240, 214, 190);

    /* 上一首 */
    ui_round_panel(MUSIC_BTN_PREV_X, MUSIC_BTN_PREV_Y, MUSIC_BTN_PREV_W, MUSIC_BTN_PREV_H, 22, c_btn, c_border);
    music_draw_arrow(MUSIC_BTN_PREV_X + MUSIC_BTN_PREV_W / 2, MUSIC_BTN_PREV_Y + MUSIC_BTN_PREV_H / 2, -1, 10, c_teal);
    /* 下一首 */
    ui_round_panel(MUSIC_BTN_NEXT_X, MUSIC_BTN_NEXT_Y, MUSIC_BTN_NEXT_W, MUSIC_BTN_NEXT_H, 22, c_btn, c_border);
    music_draw_arrow(MUSIC_BTN_NEXT_X + MUSIC_BTN_NEXT_W / 2, MUSIC_BTN_NEXT_Y + MUSIC_BTN_NEXT_H / 2, 1, 10, c_teal);
    /* 停止 */
    ui_round_panel(MUSIC_BTN_STOP_X, MUSIC_BTN_STOP_Y, MUSIC_BTN_STOP_W, MUSIC_BTN_STOP_H, 22, c_btn, c_border);
    int scx = MUSIC_BTN_STOP_X + MUSIC_BTN_STOP_W / 2, scy = MUSIC_BTN_STOP_Y + MUSIC_BTN_STOP_H / 2;
    ui_fill_round_rect(scx - 7, scy - 7, 14, 14, 3, c_rose);
    /* 播放/暂停：外圈柔光 + 珊瑚橙主按钮 */
    ui_round_panel(MUSIC_BTN_PLAY_X - 4, MUSIC_BTN_PLAY_Y - 4, MUSIC_BTN_PLAY_W + 8, MUSIC_BTN_PLAY_H + 8, 30, c_coral_soft, c_coral_soft);
    ui_round_panel(MUSIC_BTN_PLAY_X, MUSIC_BTN_PLAY_Y, MUSIC_BTN_PLAY_W, MUSIC_BTN_PLAY_H, 26, c_coral, RGB565(255, 164, 132));
    int pcx = MUSIC_BTN_PLAY_X + MUSIC_BTN_PLAY_W / 2, pcy = MUSIC_BTN_PLAY_Y + MUSIC_BTN_PLAY_H / 2;
    if (g_music_playing && !g_music_paused) {
        ui_fill_round_rect(pcx - 13, pcy - 15, 8, 30, 3, RGB565(255, 255, 255));
        ui_fill_round_rect(pcx + 5, pcy - 15, 8, 30, 3, RGB565(255, 255, 255));
    } else {
        music_draw_arrow(pcx, pcy, 1, 16, RGB565(255, 255, 255));
    }
    (void)c_ink;
}

static void music_draw_player_view(uint64_t now)
{
    uint16_t c_ink = RGB565(43, 50, 71);
    uint16_t c_dim = RGB565(137, 125, 144);
    uint16_t c_coral = RGB565(242, 107, 78);
    uint16_t c_teal = RGB565(27, 158, 148);
    uint16_t c_card = RGB565(255, 255, 255);
    uint16_t c_card2 = RGB565(255, 252, 247);
    uint16_t c_border = RGB565(242, 220, 200);
    ui_round_panel(24, 92, 362, 366, 24, c_card, c_border);
    ui_round_panel(404, 92, 372, 366, 24, c_card2, c_border);

    /* 左侧：歌曲名、黑胶唱片、均衡器、进度、控制键 */
    music_track_t *cur_tr = (g_music_sel >= 0 && g_music_sel < g_music_track_n) ? &g_music_tracks[g_music_sel] : NULL;
    const char *disp_title = g_music_title[0] ? g_music_title : (g_music_track_n > 0 ? "准备播放" : "暂无歌曲");
    music_center_clip(205, 104, disp_title, 21, c_ink, 330);
    char sub[96];
    if (g_music_external) {
        snprintf(sub, sizeof(sub), "当前设备播放");
    } else if (cur_tr) {
        const char *src = cur_tr->is_local ? "TF 本地" : "HA 歌单";
        if (cur_tr->artist[0])
            snprintf(sub, sizeof(sub), "%s · %s · %d / %d", src, cur_tr->artist, g_music_sel + 1, g_music_track_n);
        else
            snprintf(sub, sizeof(sub), "%s · %d / %d", src, g_music_sel + 1, g_music_track_n);
    } else if (g_music_title[0]) {
        snprintf(sub, sizeof(sub), "当前设备播放");
    } else {
        snprintf(sub, sizeof(sub), "连接 HA 控制台或在 TF 卡添加歌曲");
    }
    music_center_clip(205, 131, sub, 12, c_teal, 330);
    music_draw_vinyl(205, 222, now);
    music_draw_eq(205, 334, 11, 10, 6, now, g_music_playing, g_music_paused, RGB565(255, 255, 255));
    music_draw_progress_static();
    music_draw_controls();

    /* 右侧：滚动歌词 / 提示 */
    int has_lrc = (!g_music_external && cur_tr && cur_tr->is_local && g_music_lyric_n > 0);
    ui_fill_circle(432, 121, 6, c_coral);
    ui_draw_text(448, 107, "歌词", 20, c_ink);
    ui_draw_text(676, 112, has_lrc ? "LRC 同步" : "暂无歌词", 12, has_lrc ? c_teal : c_dim);
    ui_fill_rect(428, 145, 320, 1, c_border);
    if (has_lrc) {
        int cur = music_current_lyric_index();
        int cy = 248;
        for (int off = -2; off <= 2; off++) {
            int li = cur + off;
            if (li < 0 || li >= g_music_lyric_n) continue;
            int y = cy + off * 46;
            if (off == 0) {
                music_center_clip(590, y - 6, g_music_lyrics[li], 20, c_coral, 330);
                ui_fill_circle(444, y + 10, 4, c_coral);
            } else {
                uint16_t lc = (off < 0) ? RGB565(196, 184, 190) : RGB565(118, 108, 128);
                music_center_clip(590, y, g_music_lyrics[li], 14, lc, 320);
            }
        }
        ui_draw_text(432, 416, "点击进度条可拖动 · 音量键调音量", 11, c_dim);
    } else if (g_music_external) {
        music_center_clip(590, 196, g_music_title[0] ? g_music_title : "当前播放", 19, c_ink, 330);
        music_center_clip(590, 236, "外部歌曲（语音 / 在线点歌）", 15, c_teal, 330);
        music_center_clip(590, 270, "本地 TF 歌曲支持同名 .lrc 歌词", 13, c_dim, 330);
        music_draw_eq(590, 380, 9, 10, 8, now, g_music_playing, g_music_paused, c_card2);
    } else if (cur_tr && !cur_tr->is_local) {
        music_center_clip(590, 196, g_music_title[0] ? g_music_title : cur_tr->title, 19, c_ink, 330);
        char hsub[96];
        if (cur_tr->artist[0]) snprintf(hsub, sizeof(hsub), "HA 播放列表 · %s", cur_tr->artist);
        else snprintf(hsub, sizeof(hsub), "HA 播放列表");
        music_center_clip(590, 236, hsub, 15, c_teal, 330);
        music_center_clip(590, 272, "按需下载当前一首播放", 13, c_dim, 330);
        music_center_clip(590, 298, "点右上角「歌单」可选择其它歌曲", 13, c_dim, 330);
        music_draw_eq(590, 380, 9, 10, 8, now, g_music_playing, g_music_paused, c_card2);
    } else {
        music_center_clip(590, 196, g_music_title[0] ? g_music_title : "等待音乐", 19, c_ink, 330);
        music_center_clip(590, 236, "暂无歌词", 17, c_dim, 330);
        music_center_clip(590, 276, "TF 本地歌曲支持同名 .lrc 歌词", 13, c_teal, 330);
        music_center_clip(590, 302, "HA 歌单可在控制台或歌单中选择", 13, c_dim, 330);
        music_draw_eq(590, 380, 9, 10, 8, now, g_music_playing, g_music_paused, c_card2);
    }
}

static void music_draw_list_items(void)
{
    uint16_t c_ink = RGB565(43, 50, 71);
    uint16_t c_dim = RGB565(137, 125, 144);
    uint16_t c_coral = RGB565(242, 107, 78);
    uint16_t c_row = RGB565(255, 249, 242);
    uint16_t c_row_act = RGB565(255, 230, 216);
    int n = g_music_track_n;
    if (n <= 0) return;
    int top = MUSIC_LIST_Y;
    int height = MUSIC_LIST_VIEW_H;
    g_ls_clip_on = 1;
    g_ls_clip_x0 = 40;
    g_ls_clip_y0 = top;
    g_ls_clip_x1 = 760;
    g_ls_clip_y1 = top + height;
    int first = g_music_scroll_px / MUSIC_ROW_H - 1;
    if (first < 0) first = 0;
    for (int idx = first; idx < n; idx++) {
        int y = top + idx * MUSIC_ROW_H - g_music_scroll_px;
        if (y + MUSIC_ROW_H <= top) continue;
        if (y >= top + height) break;
        int active = (!g_music_external && idx == g_music_sel);
        ui_fill_round_rect(40, y, 720, MUSIC_ROW_H - 4, 10, active ? c_row_act : c_row);
        char num[16];
        snprintf(num, sizeof(num), "%02d", idx + 1);
        ui_draw_text(54, ui_text_top_center(y, MUSIC_ROW_H - 4, 15), num, 15, active ? c_coral : c_dim);
        music_track_t *tr = &g_music_tracks[idx];
        if (!tr->is_local && tr->favorite)
            ui_fill_fav_dot(86, y + (MUSIC_ROW_H - 4) / 2, 5, RGB565(236, 154, 30));
        char rowtxt[192];
        if (tr->is_local) {
            if (tr->artist[0]) snprintf(rowtxt, sizeof(rowtxt), "%s  ·  %s  ·  TF", tr->title, tr->artist);
            else snprintf(rowtxt, sizeof(rowtxt), "%s  ·  TF", tr->title);
        } else if (tr->artist[0]) {
            snprintf(rowtxt, sizeof(rowtxt), "%s  ·  %s", tr->title, tr->artist);
        } else {
            snprintf(rowtxt, sizeof(rowtxt), "%s", tr->title);
        }
        ui_draw_text_clip(98, ui_text_top_center(y, MUSIC_ROW_H - 4, 16), rowtxt, 16, active ? c_coral : c_ink, 600);
        if (active && g_music_playing && !g_music_paused) {
            ui_fill_circle(724, y + (MUSIC_ROW_H - 4) / 2, 5, c_coral);
            ui_draw_text(666, ui_text_top_center(y, MUSIC_ROW_H - 4, 12), "播放中", 12, c_coral);
        }
    }
    g_ls_clip_on = 0;
    int content = n * MUSIC_ROW_H - 4;
    if (content > height) {
        int maxp = content - height;
        int track_x = 763, track_w = 5;
        ui_fill_round_rect(track_x, top + 2, track_w, height - 4, 2, RGB565(245, 234, 224));
        int thumb_h = height * height / content;
        if (thumb_h < 36) thumb_h = 36;
        if (thumb_h > height - 4) thumb_h = height - 4;
        int thumb_y = top + 2 + (height - 4 - thumb_h) * g_music_scroll_px / maxp;
        ui_fill_round_rect(track_x, thumb_y, track_w, thumb_h, 2, RGB565(236, 164, 140));
    }
}

static void music_draw_playlist_view(void)
{
    uint16_t c_ink = RGB565(43, 50, 71);
    uint16_t c_dim = RGB565(137, 125, 144);
    uint16_t c_coral = RGB565(242, 107, 78);
    uint16_t c_teal = RGB565(27, 158, 148);
    uint16_t c_card = RGB565(255, 255, 255);
    uint16_t c_border = RGB565(242, 220, 200);
    ui_round_panel(24, 92, 752, 366, 24, c_card, c_border);
    ui_fill_circle(50, 121, 6, c_coral);
    ui_draw_text(66, 107, "播放列表", 20, c_ink);
    char cnt[64];
    if (g_music_track_n > MUSIC_ROWS_PER_PAGE) snprintf(cnt, sizeof(cnt), "共 %d 首 · 上下滑动", g_music_track_n);
    else snprintf(cnt, sizeof(cnt), "共 %d 首", g_music_track_n);
    int cw = ui_text_width(cnt, 12);
    ui_draw_text(752 - cw, 112, cnt, 12, c_dim);
    ui_fill_rect(44, 145, 712, 1, c_border);
    if (g_music_track_n <= 0) {
        music_center_clip(400, 210, "播放列表为空", 22, c_ink, 640);
        music_center_clip(400, 256, "在 HA 控制台歌曲页上传歌曲，或把 MP3 放到 TF 卡", 15, c_teal, 640);
        music_center_clip(400, 290, "自定义 TF 文件夹可在 HA 控制台歌曲页设置", 13, c_dim, 640);
        music_center_clip(400, 324, "同名 .lrc 会一起用于歌词显示", 13, c_dim, 640);
    } else {
        music_list_clamp_scroll();
        music_draw_list_items();
        if (g_music_track_n > MUSIC_ROWS_PER_PAGE)
            music_center_clip(400, 425, "上下滑动浏览 · 点击歌曲播放", 12, c_dim, 640);
    }
}

/* 列表滑动时只重绘歌单窗口区域（白底 + 可见行 + 滚动条），不整页翻页，保证跟手丝滑 */
static void render_music_list_direct(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) fb_select_page(g_clock_front);
    else fb_select_page(0);
    ui_fill_rect(40, MUSIC_LIST_Y, 728, MUSIC_LIST_VIEW_H, RGB565(255, 255, 255));
    music_list_clamp_scroll();
    if (g_music_track_n > 0) music_draw_list_items();
}

static void music_draw_topbar(uint64_t now)
{
    (void)now;
    uint16_t c_ink = RGB565(43, 50, 71);
    uint16_t c_dim = RGB565(137, 125, 144);
    uint16_t c_coral = RGB565(242, 107, 78);
    uint16_t c_teal = RGB565(27, 158, 148);
    uint16_t c_bar = RGB565(255, 253, 249);
    uint16_t c_border = RGB565(242, 220, 200);
    /* 顶部七彩线条 + 内缩圆角标题栏（避开屏幕大 R 角，但不过度圆） */
    ui_draw_rainbow_bar(24, 5, 752, 5);
    ui_round_panel(20, 12, 760, 64, 16, c_bar, c_border);
    ui_fill_circle(42, 44, 17, RGB565(255, 228, 216));
    ui_fill_circle(42, 44, 12, c_coral);
    ui_fill_circle(42, 44, 4, RGB565(255, 253, 249));
    ui_draw_text(70, 18, "小智音乐", 25, c_ink);
    int msg_on = (g_music_msg[0] && mono_ms() < g_music_msg_until_ms);
    const char *subt = msg_on ? g_music_msg : "HA 歌单 + TF 音乐 · 顶部栏返回";
    ui_draw_text(70, 51, subt, 12, msg_on ? c_coral : c_dim);
    uint16_t mbg, mbd;
    if (g_music_mode == MUSIC_MODE_RANDOM) { mbg = RGB565(238, 236, 255); mbd = RGB565(104, 120, 214); }
    else if (g_music_mode == MUSIC_MODE_REPEAT) { mbg = RGB565(255, 239, 229); mbd = c_coral; }
    else if (g_music_mode == MUSIC_MODE_ONE) { mbg = RGB565(255, 246, 224); mbd = RGB565(208, 140, 30); }
    else { mbg = RGB565(232, 249, 245); mbd = c_teal; }
    ui_round_panel(MUSIC_MODE_PILL_X, MUSIC_MODE_PILL_Y, MUSIC_MODE_PILL_W, MUSIC_MODE_PILL_H, 17, mbg, mbd);
    music_center_clip(MUSIC_MODE_PILL_X + MUSIC_MODE_PILL_W / 2,
                      ui_text_top_center(MUSIC_MODE_PILL_Y, MUSIC_MODE_PILL_H, 14),
                      music_mode_label(g_music_mode), 14, c_ink, 160);
    const char *mode_txt = g_music_view == 0 ? "歌单" : "返回播放";
    ui_round_panel(MUSIC_BTN_MODE_X, MUSIC_BTN_MODE_Y, MUSIC_BTN_MODE_W, MUSIC_BTN_MODE_H, 17,
                   g_music_view == 0 ? RGB565(232, 249, 245) : RGB565(255, 239, 229),
                   g_music_view == 0 ? c_teal : c_coral);
    music_center_clip(MUSIC_BTN_MODE_X + MUSIC_BTN_MODE_W / 2, ui_text_top_center(MUSIC_BTN_MODE_Y, MUSIC_BTN_MODE_H, 14), mode_txt, 14, c_ink, 120);
}

static void music_draw_vol_hud(void)
{
    uint16_t c_ink = RGB565(43, 50, 71);
    uint16_t c_coral = RGB565(242, 107, 78);
    int pct = g_music_vol_hud_pct;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    ui_fill_round_rect(292, 178, 216, 126, 24, RGB565(255, 236, 224));
    ui_fill_round_rect(298, 184, 204, 114, 20, RGB565(255, 255, 255));
    ui_frame_rect(298, 184, 204, 114, RGB565(242, 183, 154));
    char vb[16];
    snprintf(vb, sizeof(vb), "%d%%", pct);
    music_center_clip(400, 202, "音量", 14, c_ink, 160);
    music_center_clip(400, 226, vb, 40, c_coral, 180);
    ui_fill_round_rect(330, 276, 140, 10, 5, RGB565(245, 229, 217));
    int fw = 140 * pct / 100;
    if (fw > 6) ui_fill_round_rect(330, 276, fw, 10, 5, c_coral);
}

static void render_music_page(void)
{
    if (!g_page) return;
    uint64_t now = mono_ms();
    /* 暖奶油浅色渐变背景 */
    for (int y = 0; y < LS_H; y += 8) {
        int k = y * 100 / LS_H;
        int r = 255;
        int g = 247 - (247 - 236) * k / 100;
        int b = 238 - (238 - 224) * k / 100;
        ui_fill_rect(0, y, LS_W, 8, RGB565(r, g, b));
    }
    ui_fill_circle(74, 430, 120, RGB565(255, 232, 218));
    ui_fill_circle(742, 62, 96, RGB565(230, 247, 242));
    music_draw_topbar(now);
    if (g_music_view == 0) {
        music_draw_player_view(now);
    } else {
        music_draw_playlist_view();
    }
    if (g_music_vol_hud_until_ms && now < g_music_vol_hud_until_ms) music_draw_vol_hud();
}

static uint8_t *music_shadow_get(void)
{
    if (g_music_shadow) return g_music_shadow;
    if (g_music_shadow_failed) return NULL;
    void *m = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        g_music_shadow_failed = 1;
        log_msg("music shadow mmap failed: %s", strerror(errno));
        return NULL;
    }
    g_music_shadow = (uint8_t *)m;
    return g_music_shadow;
}

static void music_shadow_release(void)
{
    if (g_music_shadow) {
        munmap(g_music_shadow, PAGE_BYTES);
        g_music_shadow = NULL;
    }
    g_music_shadow_failed = 0;
}

/* 整页重绘：先完整画到 RAM 影子页，再一次性复制到后台缓冲并翻页。
 * 可见页在翻页前保持不变，避免绘制过程中的半成品画面暴露。 */
static void render_music_ui(void)
{
    if (!g_fb) return;
    int front = fb_read_pan_page();
    if (front < 0) front = (g_clock_front >= 0 ? g_clock_front : 0);
    int back = front ^ 1;
    uint8_t *shadow = music_shadow_get();
    if (shadow) {
        g_page = (uint16_t *)shadow;
        render_music_page();
        fb_select_page(back);
        memcpy((uint8_t *)g_fb + (size_t)back * PAGE_BYTES, shadow, PAGE_BYTES);
    } else {
        fb_select_page(back);
        render_music_page();
    }
    fb_write_pan_page(back);
    g_clock_front = back;
}

/* 动画帧：把影子页的完整静态帧复制到后台缓冲，只重绘黑胶/均衡器/进度（和音量 HUD），
 * 然后翻页。屏幕看到的每一帧都是完整画面，消除局部直写可见页造成的闪烁/撕裂。 */
static void music_compose_anim_frame(uint64_t now)
{
    if (!g_fb) return;
    int front = fb_read_pan_page();
    if (front < 0) front = (g_clock_front >= 0 ? g_clock_front : 0);
    int back = front ^ 1;
    uint64_t t0 = mono_ms();
    uint8_t *shadow = music_shadow_get();
    fb_select_page(back);
    if (shadow) {
        memcpy((uint8_t *)g_fb + (size_t)back * PAGE_BYTES, shadow, PAGE_BYTES);
    } else {
        memcpy((uint8_t *)g_fb + (size_t)back * PAGE_BYTES,
               (const uint8_t *)g_fb + (size_t)front * PAGE_BYTES, PAGE_BYTES);
    }
    music_draw_disc_anim_only(now);
    music_draw_progress_static();
    if (g_music_vol_hud_until_ms && now < g_music_vol_hud_until_ms) music_draw_vol_hud();
    fb_write_pan_page(back);
    g_clock_front = back;
    uint64_t dt = mono_ms() - t0;
    if (dt >= 100)
        log_msg("music anim frame slow: %llums", (unsigned long long)dt);
}

static void music_enter_playlist_view(void)
{
    g_music_view = g_music_view ? 0 : 1;
    g_music_drag_init = 0;
    g_music_drag_candidate = 0;
    g_music_drag_active = 0;
    g_music_inertia_active = 0;
    g_music_velocity = 0;
    if (g_music_view == 1) {
        int n = g_music_track_n;
        int want = 0;
        if (g_music_sel >= 0 && g_music_sel < n) want = g_music_sel * MUSIC_ROW_H - 2 * MUSIC_ROW_H;
        int maxp = n * MUSIC_ROW_H - 4 - MUSIC_LIST_VIEW_H;
        if (maxp < 0) maxp = 0;
        if (want < 0) want = 0;
        if (want > maxp) want = maxp;
        g_music_scroll_px = want;
        /* 打开歌单时后台刷新一次 HA 播放列表（不阻塞界面） */
        g_music_fetch_last_ms = 0;
        music_fetch_tick(mono_ms());
    }
    g_music_ui_ms = 0;
    render_music_ui();
}

static void music_touch_tap(int tx, int ty)
{
    uint64_t now = mono_ms();
    if (now < g_music_touch_guard_ms) return;
    if (tx >= MUSIC_MODE_PILL_X && tx < MUSIC_MODE_PILL_X + MUSIC_MODE_PILL_W &&
        ty >= MUSIC_MODE_PILL_Y && ty < MUSIC_MODE_PILL_Y + MUSIC_MODE_PILL_H) {
        music_mode_cycle();
        render_music_ui();
        g_music_touch_guard_ms = now + 220;
        return;
    }
    if (tx >= MUSIC_BTN_MODE_X && tx < MUSIC_BTN_MODE_X + MUSIC_BTN_MODE_W &&
        ty >= MUSIC_BTN_MODE_Y && ty < MUSIC_BTN_MODE_Y + MUSIC_BTN_MODE_H) {
        music_enter_playlist_view();
        g_music_touch_guard_ms = now + 220;
        return;
    }
    if (ty <= 78) {
        log_msg("music exit by top bar (x=%d y=%d)", tx, ty);
        leave_music_screen("music-exit");
        load_config();
        return;
    }
    if (g_music_view == 1) {
        if (tx >= 40 && tx < 760 && ty >= MUSIC_LIST_Y && ty < MUSIC_LIST_Y + MUSIC_LIST_VIEW_H) {
            int idx = (ty - MUSIC_LIST_Y + g_music_scroll_px) / MUSIC_ROW_H;
            if (idx >= 0 && idx < g_music_track_n) {
                g_music_view = 0;
                g_music_inertia_active = 0;
                g_music_velocity = 0;
                music_play_index(idx, 1);
                render_music_ui();
                g_music_touch_guard_ms = now + 220;
                return;
            }
        }
        g_music_touch_guard_ms = now + 180;
        return;
    }
    /* 播放视图控制区 */
    if (tx >= MUSIC_BTN_PREV_X && tx < MUSIC_BTN_PREV_X + MUSIC_BTN_PREV_W &&
        ty >= MUSIC_BTN_PREV_Y && ty < MUSIC_BTN_PREV_Y + MUSIC_BTN_PREV_H) {
        log_msg("music touch prev");
        music_step(-1);
        render_music_ui();
        g_music_touch_guard_ms = now + 220;
        return;
    }
    if (tx >= MUSIC_BTN_NEXT_X && tx < MUSIC_BTN_NEXT_X + MUSIC_BTN_NEXT_W &&
        ty >= MUSIC_BTN_NEXT_Y && ty < MUSIC_BTN_NEXT_Y + MUSIC_BTN_NEXT_H) {
        log_msg("music touch next");
        music_step(1);
        render_music_ui();
        g_music_touch_guard_ms = now + 220;
        return;
    }
    if (tx >= MUSIC_BTN_PLAY_X && tx < MUSIC_BTN_PLAY_X + MUSIC_BTN_PLAY_W &&
        ty >= MUSIC_BTN_PLAY_Y && ty < MUSIC_BTN_PLAY_Y + MUSIC_BTN_PLAY_H) {
        log_msg("music touch play/pause playing=%d paused=%d", g_music_playing, g_music_paused);
        music_toggle_play();
        render_music_ui();
        g_music_touch_guard_ms = now + 220;
        return;
    }
    if (tx >= MUSIC_BTN_STOP_X && tx < MUSIC_BTN_STOP_X + MUSIC_BTN_STOP_W &&
        ty >= MUSIC_BTN_STOP_Y && ty < MUSIC_BTN_STOP_Y + MUSIC_BTN_STOP_H) {
        music_stop_current();
        render_music_ui();
        g_music_touch_guard_ms = now + 220;
        return;
    }
    if (ty >= MUSIC_SEEK_Y - 14 && ty <= MUSIC_SEEK_Y + MUSIC_SEEK_H + 18 &&
        tx >= MUSIC_SEEK_X - 8 && tx <= MUSIC_SEEK_X + MUSIC_SEEK_W + 8) {
        if (g_music_dur > 0 && (g_music_playing || g_music_paused)) {
            int x = tx;
            if (x < MUSIC_SEEK_X) x = MUSIC_SEEK_X;
            if (x > MUSIC_SEEK_X + MUSIC_SEEK_W) x = MUSIC_SEEK_X + MUSIC_SEEK_W;
            int pos = (int)((long long)(x - MUSIC_SEEK_X) * g_music_dur / MUSIC_SEEK_W);
            music_seek_to(pos);
            render_music_ui();
        }
        g_music_touch_guard_ms = now + 180;
        return;
    }
    g_music_touch_guard_ms = now + 150;
}

static int enter_music(void)
{
    if (!music_plugin_ready()) {
        log_msg("enter MUSIC blocked: music plugin disabled or missing");
        return -1;
    }
    g_music_stop_since_ms = 0;
    int from_screen_off = (g_state == ST_SCREEN_OFF);
    int from_home = (g_state == ST_HOME);
    int from_clock = (g_state == ST_CLOCK);
    if (g_state == ST_NORMAL || g_state == ST_SCREEN_OFF) {
        if (fb_open() != 0) return -1;
        if (fb_backup_save() != 0) return -1;
        int pid = find_pid_by_comm("launcher");
        if (pid <= 0) { fb_backup_free(); return -1; }
        int64_t wd = launcher_watchdog_remaining_ms(pid, "launcher");
        if (wd >= 0 && wd < 15000) { fb_backup_free(); return -2; }
        grab_inputs(1);
        int dummy = 0;
        drain_inputs(&dummy);
        if (dummy) {
            drain_inputs(&dummy);
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        if (kill(pid, SIGSTOP) != 0) {
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        wait_launcher_stopped(pid, 200);
        g_launcher_pid = pid;
        launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
        applist_watchdog_extend_all(60000);
        g_all_wd_refresh_ms = mono_ms();
        g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
        if (g_saved_brightness <= 0) g_saved_brightness = 400;
        write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
        write_sysfs_int(BL_POWER, 0);
        g_clock_front = fb_read_pan_page();
        if (g_clock_front < 0) g_clock_front = 0;
    } else if (g_state != ST_CLOCK && g_state != ST_SETTINGS && g_state != ST_MESSAGE &&
               g_state != ST_CHAT && g_state != ST_HOME && g_state != ST_MUSIC) {
        return -1;
    }
    if (g_state == ST_HOME) {
        write_sysfs_int(BL_POWER, 0);
        set_key_backlight(1);
    }
    g_state = ST_MUSIC;
    unlink(VOICE_SONG_MARKER);
    g_music_from_screen_off = from_screen_off;
    g_music_from_home = from_home;
    g_music_from_clock = from_clock;
    g_music_view = 0;
    g_music_page = 0;
    g_music_msg[0] = '\0';
    g_music_msg_until_ms = 0;
    g_music_dimmed = 0;
    g_music_vol_hud_until_ms = 0;
    g_music_vol_hud_pct = -1;
    g_music_no_autonext_until_ms = mono_ms() + 1200;
    g_music_touch_guard_ms = mono_ms() + 260;
    g_music_last_activity_ms = mono_ms();
    g_abs_tap_armed = 0;
    g_abs_tap_ready = 0;
    g_tap_pending = 0;
    g_music_swipe_back = 0;
    g_music_title[0] = '\0';
    g_music_pos = 0;
    g_music_dur = 0;
    g_music_playing = 0;
    g_music_paused = 0;
    g_music_status_song = 0;
    g_music_local_active = 0;
    g_music_was_playing = 0;
    g_music_external = 0;
    g_music_ending_handled = 1;      /* 进入界面不因旧状态残留的 ended 立即切歌 */
    music_mode_force_reload();
    music_scan_local_cache();
    g_music_folder_mtime = music_path_mtime(MUSIC_FOLDER_PATH);
    g_music_folder_watch_ms = mono_ms();
    music_queue_rebuild(0);
    g_music_sel = 0;
    music_poll_status();
    if (g_music_track_n > 0 && !g_music_external && !g_music_title[0]) {
        g_music_sel = 0;
        snprintf(g_music_title, sizeof(g_music_title), "%s", g_music_tracks[0].title);
    }
    g_music_lyric_idx = -2;
    if (!g_music_external && g_music_sel >= 0 && g_music_sel < g_music_track_n &&
        g_music_tracks[g_music_sel].is_local)
        music_load_lyrics(g_music_sel);
    g_music_ui_ms = mono_ms();
    g_music_anim_ms = mono_ms();
    g_music_poll_ms = mono_ms() + 300;
    /* 进入界面立即后台拉取 HA 播放列表（不阻塞 UI） */
    g_music_fetch_last_ms = 0;
    g_music_fetch_failed_logged = 0;
    music_fetch_tick(mono_ms());
    render_music_ui();
    log_msg("enter MUSIC queue=%d (HA=%d TF=%d) playing=%d title=%s mode=%s",
            g_music_track_n, g_music_ha_n, g_music_tf_cache_n, g_music_playing, g_music_title,
            music_mode_name(g_music_mode));
    return 0;
}

/* 语音点歌改为后台下载后，歌曲可能在语音结束几秒后才起播：
 * 只在存在 sair 标记(本次是语音点歌)且确实在播放时才自动切入播放器，
 * 不会影响用户从播放器手动退出到时钟后继续后台听歌。 */
static uint64_t g_voice_song_check_ms = 0;
static int maybe_enter_music_for_voice_song(uint64_t now)
{
    if (now - g_voice_song_check_ms < 500) return 0;
    g_voice_song_check_ms = now;
    struct stat mst;
    if (stat(VOICE_SONG_MARKER, &mst) != 0) return 0;
    if (time(NULL) - mst.st_mtime > 120) {
        unlink(VOICE_SONG_MARKER);
        return 0;
    }
    if (!g_sair_idle || !music_plugin_ready() || !music_song_playing_now()) return 0;
    int mr = enter_music();
    if (mr == 0) {
        g_voice_end_ms = 0;
        log_msg("enter MUSIC (voice-song-ready)");
        load_config();
        return 1;
    }
    if (mr == -2) g_voice_song_check_ms = 0;
    return 0;
}

static void leave_music_screen(const char *reason)
{
    if (g_music_dimmed) {
        g_music_dimmed = 0;
        set_backlight_on();
        set_key_backlight(1);
    }
    int from_off = g_music_from_screen_off;
    int from_home = g_music_from_home;
    int from_clock = g_music_from_clock;
    g_music_from_screen_off = 0;
    g_music_from_home = 0;
    g_music_from_clock = 0;
    g_music_view = 0;
    g_music_swipe_back = 0;
    g_music_local_active = 0;   /* 离开界面后继续后台播放，队列模式继续在后台自动切歌 */
    g_music_msg[0] = '\0';
    g_music_msg_until_ms = 0;
    g_music_ui_ms = 0;
    music_shadow_release();
    if (from_clock && g_state == ST_MUSIC) {
        g_state = ST_CLOCK;
        uint64_t t = mono_ms();
        g_clock_start_ms = t;
        g_last_render_check_ms = t;
        g_cat_phase_ms = 0;
        g_cat_last_ms = t;
        clock_schedule_lights();
        if (g_cfg.clock_always && lights_led_master_enabled()) set_top_led(1);
        render_clock_into_fb();
        log_msg("leave MUSIC (%s) -> CLOCK", reason ? reason : "?");
        return;
    }
    if (from_home && g_state == ST_MUSIC) {
        g_state = ST_HOME;
        grab_inputs(1);
        g_home_guard_ms = mono_ms() + 250;
        g_home_last_activity_ms = mono_ms();
        render_home_ui();
        log_msg("leave MUSIC (%s) -> HOME", reason ? reason : "?");
        return;
    }
    if (!from_off) {
        leave_clock(0, 0, reason);
        return;
    }
    fb_backup_restore_free();
    fb_write_pan_page(g_launcher_fb_page);
    g_clock_front = -1;
    if (g_launcher_pid > 0) {
        kill(g_launcher_pid, SIGCONT);
        g_launcher_pid = 0;
    }
    if (msg_server_send_cmd(0x2c30) == 0) {
        msleep(100);
        msg_server_send_cmd(0x2c2e);
        msleep(20);
    }
    set_backlight_on();
    grab_inputs(0);
    int dummy = 0;
    drain_inputs(&dummy);
    g_screen_off_since_ms = 0;
    g_voice_end_ms = 0;
    g_state = ST_NORMAL;
    g_last_activity_ms = mono_ms();
    log_msg("leave MUSIC (%s) -> WAKE (was SCREEN_OFF)", reason);
}

static void music_stop_playback(const char *reason)
{
    /* 用于关机、语音唤醒等场景强制停止当前音乐 */
    if (g_music_playing || g_music_paused || g_music_local_active) {
        music_sair_simple("media_stop");
        log_msg("music stop playback (%s)", reason ? reason : "?");
    }
    g_music_playing = 0;
    g_music_paused = 0;
    g_music_pos = 0;
    g_music_local_active = 0;
    g_music_queue_active = 0;
    g_music_ending_handled = 1;
    g_music_was_playing = 0;
    g_music_no_autonext_until_ms = mono_ms() + 1500;
}

static int config_set_style(style_id_t sid)
{
    return config_update_fields(0, 0, 0, 0, 0, 0, 0, 0, 1, g_themes[sid].id, 0, 0, 0, 0, 0, 0, NULL, 0, 0, 0, 0, 0, 0);
}

static int schedule_style_id(const char *id)
{
    if (!id || !id[0]) return -1;
    for (int i = 0; i < STYLE_COUNT; i++) {
        if (!strcasecmp(id, g_themes[i].id)) return i;
    }
    return -1;
}

/* 校验 schedule_items 格式: HH:MM,style;HH:MM,style（最多 8 条，时间不可重复） */
static int schedule_items_valid(const char *items)
{
    if (!items) return -1;
    if (!items[0]) return 0;
    if (strlen(items) > 180) return -1;
    const char *p = items;
    int intervals[8];
    int nseen = 0;
    while (*p) {
        const char *semi = strchr(p, ';');
        int len = semi ? (int)(semi - p) : (int)strlen(p);
        if (len < 8 || len >= 48) return -1;
        char tok[48];
        memcpy(tok, p, (size_t)len);
        tok[len] = '\0';
        char *comma = strchr(tok, ',');
        if (!comma) return -1;
        *comma++ = '\0';
        if (strlen(tok) != 5 || tok[2] != ':' ||
            !isdigit((unsigned char)tok[0]) || !isdigit((unsigned char)tok[1]) ||
            !isdigit((unsigned char)tok[3]) || !isdigit((unsigned char)tok[4])) return -1;
        int hh = (tok[0] - '0') * 10 + (tok[1] - '0');
        int mm = (tok[3] - '0') * 10 + (tok[4] - '0');
        if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return -1;
        if (schedule_style_id(comma) < 0) return -1;
        int minute = hh * 60 + mm;
        for (int i = 0; i < nseen; i++) if (intervals[i] == minute) return -1;
        if (nseen >= 8) return -1;
        intervals[nseen++] = minute;
        if (!semi) break;
        p = semi + 1;
        if (!*p) return -1;
    }
    return 0;
}

static long g_sched_last_absmin = -1;
static uint64_t g_sched_last_check_ms = 0;

static void schedule_tick(uint64_t now)
{
    if (now - g_sched_last_check_ms < 500) return;
    g_sched_last_check_ms = now;
    if (!g_cfg.schedule_enabled || !g_cfg.schedule_items[0]) {
        g_sched_last_absmin = -1;
        return;
    }
    time_t tt = time(NULL);
    long long local = (long long)tt + (long long)g_cfg.utc_offset * 3600;
    long absmin = (long)(local / 60);
    if (absmin == g_sched_last_absmin) return;
    g_sched_last_absmin = absmin;
    time_t lt = (time_t)local;
    struct tm tmv;
    gmtime_r(&lt, &tmv);
    int cur = tmv.tm_hour * 60 + tmv.tm_min;
    const char *p = g_cfg.schedule_items;
    while (*p) {
        const char *semi = strchr(p, ';');
        int len = semi ? (int)(semi - p) : (int)strlen(p);
        if (len >= 8 && len < 48) {
            char tok[48];
            memcpy(tok, p, (size_t)len);
            tok[len] = '\0';
            char *comma = strchr(tok, ',');
            if (comma) {
                *comma++ = '\0';
                int hh = 0, mm = 0;
                if (strlen(tok) == 5 && tok[2] == ':' && sscanf(tok, "%d:%d", &hh, &mm) == 2 &&
                    hh >= 0 && hh < 24 && mm >= 0 && mm < 60 && hh * 60 + mm == cur) {
                    int sid = schedule_style_id(comma);
                    if (sid >= 0 && sid != (int)g_cfg.style) {
                        log_msg("schedule switch %02d:%02d style %s -> %s", hh, mm,
                                g_themes[g_cfg.style].id, g_themes[sid].id);
                        config_set_style((style_id_t)sid);
                    }
                    break;
                }
            }
        }
        if (!semi) break;
        p = semi + 1;
    }
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void web_send(int fd, const char *status, const char *ctype, const void *body, size_t len)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: Content-Type\r\n"
                     "Connection: close\r\n\r\n",
                     status, ctype, len);
    send_all(fd, hdr, (size_t)n);
    if (body && len > 0) send_all(fd, body, len);
}

static void web_send_json(int fd, const char *status, const char *json)
{
    web_send(fd, status, "application/json; charset=utf-8", json, strlen(json));
}

static void web_send_file(int fd, const char *path, const char *ctype)
{
    int f = open(path, O_RDONLY);
    if (f < 0) {
        web_send_json(fd, "404 Not Found", "{\"ok\":false,\"error\":\"file not found\"}");
        return;
    }
    struct stat st;
    if (fstat(f, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(f);
        web_send_json(fd, "404 Not Found", "{\"ok\":false,\"error\":\"file not found\"}");
        return;
    }
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
                     "Cache-Control: no-cache\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                     ctype, (long long)st.st_size);
    send_all(fd, hdr, (size_t)n);
    char buf[4096];
    ssize_t r;
    while ((r = read(f, buf, sizeof(buf))) > 0) {
        if (send_all(fd, buf, (size_t)r) != 0) break;
    }
    close(f);
}

static void json_escape_basic(const char *src, char *dst, size_t cap)
{
    size_t o = 0;
    if (!dst || cap == 0) return;
    for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p && o + 7 < cap; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
        else if (c == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
        else if (c == '\r') { dst[o++] = '\\'; dst[o++] = 'r'; }
        else if (c < 0x20) { dst[o++] = '?'; }
        else dst[o++] = (char)c;
    }
    dst[o] = '\0';
}

/* ---------------- 设备端家庭聊天页（小智控制台 /api/chat/ 接口） ---------------- */
#define CHAT_MAX_MSGS 30
#define CHAT_TEXT_MAX 640
#define CHAT_SENDER_MAX 48
#define CHAT_INPUT_MAX 480

typedef struct {
    int id;
    char side[16];
    char sender[CHAT_SENDER_MAX];
    char type[16];
    char text[CHAT_TEXT_MAX];
    char audio_url[96];
    long created_at;
    int duration;
} chat_msg_t;

static chat_msg_t g_chat_msgs[CHAT_MAX_MSGS];
static chat_msg_t g_chat_tmp_msgs[CHAT_MAX_MSGS];
static int g_chat_count = 0;
static int g_chat_last_id = 0;
static int g_chat_read_sent = 0;
static int g_chat_scroll = 0;
static char g_chat_error[160] = "";
static char g_chat_status[64] = "";
static int g_chat_need_fetch = 1;
static uint64_t g_chat_next_fetch_ms = 0;
static uint64_t g_chat_last_tap_ms = 0;
static int g_chat_kb = 0;
static char g_chat_input[CHAT_INPUT_MAX] = "";
static char g_chat_http_buf[32768];

typedef struct {
    int x, y, w, h;
    int action;
    char ch;
    char label[12];
} chat_key_t;
static chat_key_t g_chat_keys[64];
static int g_chat_key_count = 0;

enum {
    CK_CHAR = 1,
    CK_BACK,
    CK_CLEAR,
    CK_SPACE,
    CK_SEND,
    CK_CLOSE
};

static const char *chat_quick_replies[5] = { "好的", "收到", "马上来", "晚安", "想你" };

static int chat_utf8_put(char *out, size_t cap, size_t *o, unsigned cp)
{
    if (!out || !o) return 0;
    if (cp < 0x80) {
        if (*o + 1 < cap) out[(*o)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*o + 2 < cap) {
            out[(*o)++] = (char)(0xC0 | (cp >> 6));
            out[(*o)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (*o + 3 < cap) {
            out[(*o)++] = (char)(0xE0 | (cp >> 12));
            out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*o)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp <= 0x10FFFF) {
        if (*o + 4 < cap) {
            out[(*o)++] = (char)(0xF0 | (cp >> 18));
            out[(*o)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*o)++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    return 1;
}

static int chat_hex4(const char *p, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return -1;
    }
    *out = v;
    return 0;
}

static const char *chat_skip_ws(const char *p)
{
    if (!p) return NULL;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *chat_parse_json_string(const char *p, char *out, size_t cap)
{
    if (!p || *p != '"') return NULL;
    p++;
    size_t o = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            if (!*p) return NULL;
            char e = *p++;
            if (e == 'n') { if (out && o + 1 < cap) out[o++] = '\n'; }
            else if (e == 'r') { if (out && o + 1 < cap) out[o++] = '\r'; }
            else if (e == 't') { if (out && o + 1 < cap) out[o++] = '\t'; }
            else if (e == 'b') { if (out && o + 1 < cap) out[o++] = '\b'; }
            else if (e == 'f') { if (out && o + 1 < cap) out[o++] = '\f'; }
            else if (e == 'u') {
                unsigned cp = 0;
                if (chat_hex4(p, &cp) != 0) return NULL;
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                    unsigned lo = 0;
                    if (chat_hex4(p + 2, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                if (out) chat_utf8_put(out, cap, &o, cp);
            } else {
                if (out && o + 1 < cap) out[o++] = e;
            }
        } else {
            if (out && o + 1 < cap) out[o++] = (char)c;
        }
    }
    if (*p == '"') p++;
    if (out && cap > 0) out[o < cap ? o : cap - 1] = '\0';
    return p;
}

static const char *chat_skip_value(const char *p)
{
    p = chat_skip_ws(p);
    if (!p || !*p) return p;
    if (*p == '"') return chat_parse_json_string(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        int in_str = 0;
        while (*p) {
            char c = *p++;
            if (in_str) {
                if (c == '\\' && *p) p++;
                else if (c == '"') in_str = 0;
                continue;
            }
            if (c == '"') in_str = 1;
            else if (c == '{' || c == '[') depth++;
            else if (c == '}' || c == ']') {
                depth--;
                if (depth <= 0) break;
            }
        }
        return p;
    }
    while (*p && *p != ',' && *p != ']' && *p != '}' && *p != ' ' && *p != '\t' &&
           *p != '\r' && *p != '\n') p++;
    return p;
}

static int chat_parse_messages(const char *body)
{
    if (!body) return -1;
    const char *p = strstr(body, "\"messages\"");
    if (!p) return -1;
    p = strchr(p, ':');
    if (!p) return -1;
    p = chat_skip_ws(p + 1);
    if (*p != '[') return -1;
    p++;
    int count = 0;
    while (*p) {
        p = chat_skip_ws(p);
        if (*p == ']') break;
        if (*p == ',') { p++; p = chat_skip_ws(p); }
        if (*p != '{') break;
        chat_msg_t *m = (count < CHAT_MAX_MSGS) ? &g_chat_tmp_msgs[count] : NULL;
        if (m) memset(m, 0, sizeof(*m));
        p++;
        while (*p) {
            p = chat_skip_ws(p);
            if (*p == '}') { p++; break; }
            if (*p == ',') { p++; continue; }
            if (*p != '"') return -1;
            char key[32] = {0};
            p = chat_parse_json_string(p, key, sizeof(key));
            if (!p) return -1;
            p = chat_skip_ws(p);
            if (*p != ':') return -1;
            p = chat_skip_ws(p + 1);
            if (!strcmp(key, "id")) {
                char *end = NULL;
                long v = strtol(p, &end, 10);
                if (m) m->id = (int)v;
                p = (end && end != p) ? end : chat_skip_value(p);
            } else if (!strcmp(key, "side")) {
                p = chat_parse_json_string(p, m ? m->side : NULL, m ? sizeof(m->side) : 0);
            } else if (!strcmp(key, "sender_name")) {
                p = chat_parse_json_string(p, m ? m->sender : NULL, m ? sizeof(m->sender) : 0);
            } else if (!strcmp(key, "type")) {
                p = chat_parse_json_string(p, m ? m->type : NULL, m ? sizeof(m->type) : 0);
            } else if (!strcmp(key, "text")) {
                p = chat_parse_json_string(p, m ? m->text : NULL, m ? sizeof(m->text) : 0);
            } else if (!strcmp(key, "audio_url")) {
                p = chat_parse_json_string(p, m ? m->audio_url : NULL, m ? sizeof(m->audio_url) : 0);
            } else if (!strcmp(key, "created_at")) {
                char *end = NULL;
                long v = strtol(p, &end, 10);
                if (m) m->created_at = v;
                p = (end && end != p) ? end : chat_skip_value(p);
            } else if (!strcmp(key, "duration")) {
                char *end = NULL;
                double v = strtod(p, &end);
                if (m) m->duration = (int)(v + 0.5);
                p = (end && end != p) ? end : chat_skip_value(p);
            } else {
                p = chat_skip_value(p);
            }
            if (!p) return -1;
        }
        count++;
        p = chat_skip_ws(p);
        if (*p == ',') p++;
    }
    int keep = count > CHAT_MAX_MSGS ? CHAT_MAX_MSGS : count;
    if (keep > 0) memcpy(g_chat_msgs, g_chat_tmp_msgs, (size_t)keep * sizeof(chat_msg_t));
    g_chat_count = keep;
    g_chat_last_id = 0;
    for (int i = 0; i < g_chat_count; i++) {
        if (g_chat_msgs[i].id > g_chat_last_id) g_chat_last_id = g_chat_msgs[i].id;
    }
    return 0;
}

static int chat_sock_send_all(int fd, const char *data, size_t len)
{
    size_t off = 0;
    uint64_t deadline = mono_ms() + 2000;
    while (off < len && mono_ms() < deadline) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 300);
        if (pr <= 0) continue;
        ssize_t n = send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno != EAGAIN && errno != EINTR) return -1;
    }
    return off == len ? 0 : -1;
}

static int chat_http_request(const char *base_url, const char *method, const char *path,
                             const char *json_body, char *out, size_t out_cap)
{
    if (!base_url || !base_url[0] || !out || out_cap < 256) return -1;
    const char *u = base_url;
    if (!strncmp(u, "http://", 7)) u += 7;
    else if (strstr(u, "://")) return -2; /* 仅支持局域网 HTTP */
    char hostport[160];
    const char *slash = strchr(u, '/');
    if (slash) snprintf(hostport, sizeof(hostport), "%.*s", (int)(slash - u), u);
    else snprintf(hostport, sizeof(hostport), "%s", u);
    char base_path[160] = "";
    if (slash) snprintf(base_path, sizeof(base_path), "%s", slash);
    size_t bplen = strlen(base_path);
    while (bplen > 0 && base_path[bplen - 1] == '/') base_path[--bplen] = '\0';

    char host[128] = "";
    int port = 8095;
    char *colon = strrchr(hostport, ':');
    if (colon && !strchr(hostport, ']')) {
        *colon = '\0';
        port = atoi(colon + 1);
        if (port <= 0 || port > 65535) port = 8095;
    }
    snprintf(host, sizeof(host), "%s", hostport);
    if (!host[0]) return -3;

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char ps[12];
        snprintf(ps, sizeof(ps), "%d", port);
        if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) return -4;
        memcpy(&sa, res->ai_addr, sizeof(sa));
        freeaddrinfo(res);
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -5;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int cr = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (cr < 0 && errno != EINPROGRESS) {
        close(fd);
        return -6;
    }
    if (cr < 0) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 1200);
        if (pr <= 0) { close(fd); return -7; }
        int err = 0;
        socklen_t el = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
        if (err) { close(fd); return -6; }
    }

    char req[4096];
    int body_len = json_body ? (int)strlen(json_body) : 0;
    int rn = snprintf(req, sizeof(req),
                     "%s %s%s HTTP/1.0\r\n"
                     "Host: %s:%d\r\n"
                     "Connection: close\r\n"
                     "%s"
                     "Content-Length: %d\r\n"
                     "\r\n%s",
                     method, base_path, path, host, port,
                     body_len ? "Content-Type: application/json\r\n" : "",
                     body_len, body_len ? json_body : "");
    if (rn <= 0 || rn >= (int)sizeof(req)) {
        close(fd);
        return -8;
    }
    if (chat_sock_send_all(fd, req, (size_t)rn) != 0) {
        close(fd);
        return -9;
    }

    size_t total = 0;
    out[0] = '\0';
    uint64_t deadline = mono_ms() + 3000;
    int content_len = -1;
    size_t body_off = 0;
    while (total + 1 < out_cap && mono_ms() < deadline) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 400);
        if (pr <= 0) continue;
        ssize_t n = recv(fd, out + total, out_cap - 1 - total, 0);
        if (n > 0) {
            total += (size_t)n;
            out[total] = '\0';
            char *sep = strstr(out, "\r\n\r\n");
            int seplen = 4;
            if (!sep) { sep = strstr(out, "\n\n"); seplen = 2; }
            if (sep) {
                body_off = (size_t)(sep - out) + (size_t)seplen;
                if (content_len < 0) {
                    char *cl = strcasestr(out, "\r\nContent-Length:");
                    if (!cl) cl = strcasestr(out, "\nContent-Length:");
                    if (cl) content_len = atoi(strchr(cl, ':') + 1);
                }
                if (content_len >= 0 && total >= body_off + (size_t)content_len) break;
            }
        } else if (n == 0) {
            break;
        } else if (errno != EAGAIN && errno != EINTR) {
            break;
        }
    }
    close(fd);
    char *sep = strstr(out, "\r\n\r\n");
    int seplen = 4;
    if (!sep) { sep = strstr(out, "\n\n"); seplen = 2; }
    if (!sep) return -10;
    int code = 0;
    if (sscanf(out, "HTTP/%*s %d", &code) != 1) return -11;
    if (code != 200) return -code;
    char *bodyp = sep + seplen;
    size_t blen = total > (size_t)(bodyp - out) ? total - (size_t)(bodyp - out) : 0;
    if (blen >= out_cap) blen = out_cap - 1;
    memmove(out, bodyp, blen);
    out[blen] = '\0';
    return 0;
}

/* 自定义桌面物理音量键：通过本机 xwebd -> 助手配置通道调整系统音量 (0-40) */
static int home_volume_read(void)
{
    static char resp[4096];
    int rc = chat_http_request("http://127.0.0.1:8080", "GET",
                               "/api/assistant/config", NULL, resp, sizeof(resp));
    if (rc != 0) return -1;
    char *p = strstr(resp, "\"volume\"");
    if (!p) return -1;
    p = strchr(p, ':');
    if (!p) return -1;
    int v = atoi(p + 1);
    if (v < 0 || v > 40) return -1;
    return v;
}

static int home_volume_write(int vol)
{
    if (vol < 0) vol = 0;
    if (vol > 40) vol = 40;
    char body[48];
    snprintf(body, sizeof(body), "{\"volume\":%d}", vol);
    char resp[1024];
    int rc = chat_http_request("http://127.0.0.1:8080", "PUT",
                               "/api/assistant/config", body, resp, sizeof(resp));
    return rc == 0 ? 0 : rc;
}

static int home_adjust_volume(int dir, int *out_vol)
{
    int cur = home_volume_read();
    if (cur < 0) return -1;
    int nv = cur + (dir >= 0 ? 1 : -1);
    if (nv < 0) nv = 0;
    if (nv > 40) nv = 40;
    if (out_vol) *out_vol = nv;
    if (nv == cur) return 0;
    return home_volume_write(nv) == 0 ? 0 : -1;
}

static int chat_fetch_messages(void)
{
    if (!g_cfg.chat_url[0]) {
        snprintf(g_chat_error, sizeof(g_chat_error), "未配置聊天服务地址");
        return -1;
    }
    int rc = chat_http_request(g_cfg.chat_url, "GET", "/api/chat/messages?limit=20",
                               NULL, g_chat_http_buf, sizeof(g_chat_http_buf));
    if (rc != 0) {
        snprintf(g_chat_error, sizeof(g_chat_error), "连接失败 (%d)，请检查聊天服务地址", rc);
        return -1;
    }
    if (chat_parse_messages(g_chat_http_buf) != 0) {
        snprintf(g_chat_error, sizeof(g_chat_error), "聊天数据解析失败");
        return -1;
    }
    g_chat_error[0] = '\0';
    if (g_chat_scroll >= g_chat_count) g_chat_scroll = g_chat_count > 1 ? g_chat_count - 1 : 0;
    if (g_chat_last_id > g_chat_read_sent && g_chat_last_id > 0) {
        char rb[96];
        snprintf(rb, sizeof(rb), "{\"up_to\":%d,\"reader\":\"device\"}", g_chat_last_id);
        char tmp[512];
        if (chat_http_request(g_cfg.chat_url, "POST", "/api/chat/read", rb, tmp, sizeof(tmp)) == 0)
            g_chat_read_sent = g_chat_last_id;
    }
    return 0;
}

static int chat_send_text(const char *text)
{
    if (!text || !text[0]) return -1;
    if (!g_cfg.chat_url[0]) {
        snprintf(g_chat_error, sizeof(g_chat_error), "未配置聊天服务地址");
        return -1;
    }
    char esc[1536];
    json_escape_basic(text, esc, sizeof(esc));
    char body[1792];
    snprintf(body, sizeof(body), "{\"text\":\"%s\",\"from\":\"设备\",\"client\":\"device\"}", esc);
    int rc = chat_http_request(g_cfg.chat_url, "POST", "/api/chat/messages", body,
                               g_chat_http_buf, sizeof(g_chat_http_buf));
    if (rc != 0) {
        snprintf(g_chat_error, sizeof(g_chat_error), "发送失败 (%d)", rc);
        return -1;
    }
    if (!strstr(g_chat_http_buf, "\"ok\":true") && !strstr(g_chat_http_buf, "\"ok\": true")) {
        snprintf(g_chat_error, sizeof(g_chat_error), "发送被服务器拒绝");
        return -1;
    }
    g_chat_error[0] = '\0';
    chat_fetch_messages();
    return 0;
}

static int chat_wrap_text(const char *text, int size, int max_w,
                          char lines[][256], int max_lines, int *out_maxw)
{
    int lc = 0;
    int maxw = 0;
    char cur[256] = {0};
    int curlen = 0;
    const unsigned char *p = (const unsigned char *)(text ? text : "");
    while (*p && lc < max_lines) {
        const unsigned char *start = p;
        uint32_t cp = ui_utf8_next(&p);
        if (!cp) break;
        int bytes = (int)(p - start);
        if (bytes <= 0 || bytes > 4) break;
        if (cp == '\r') continue;
        if (cp == '\n') {
            if (curlen > 0) {
                strncpy(lines[lc], cur, 255);
                lines[lc][255] = '\0';
                int w = ui_text_width(lines[lc], size);
                if (w > maxw) maxw = w;
                lc++;
                cur[0] = '\0'; curlen = 0;
            }
            continue;
        }
        if (curlen + bytes >= (int)sizeof(cur)) {
            strncpy(lines[lc], cur, 255); lines[lc][255] = '\0';
            int w = ui_text_width(lines[lc], size); if (w > maxw) maxw = w;
            lc++;
            cur[0] = '\0'; curlen = 0;
            if (lc >= max_lines) break;
        }
        memcpy(cur + curlen, start, (size_t)bytes);
        curlen += bytes;
        cur[curlen] = '\0';
        if (curlen > bytes && ui_text_width(cur, size) > max_w) {
            curlen -= bytes;
            cur[curlen] = '\0';
            strncpy(lines[lc], cur, 255); lines[lc][255] = '\0';
            int w = ui_text_width(lines[lc], size); if (w > maxw) maxw = w;
            lc++;
            memcpy(cur, start, (size_t)bytes);
            curlen = bytes;
            cur[curlen] = '\0';
        }
    }
    if (curlen > 0 && lc < max_lines) {
        strncpy(lines[lc], cur, 255); lines[lc][255] = '\0';
        int w = ui_text_width(lines[lc], size); if (w > maxw) maxw = w;
        lc++;
    }
    if (*p && lc > 0) {
        size_t n = strlen(lines[lc - 1]);
        if (n + 4 < 255) {
            memcpy(lines[lc - 1] + n, "…", 3);
            lines[lc - 1][n + 3] = '\0';
            int w = ui_text_width(lines[lc - 1], size); if (w > maxw) maxw = w;
        }
    }
    if (out_maxw) *out_maxw = maxw;
    return lc;
}

static void chat_draw_button(int x, int y, int w, int h, const char *label, int active)
{
    uint16_t fill = active ? RGB565(26, 92, 140) : RGB565(20, 34, 56);
    uint16_t line = active ? RGB565(100, 220, 255) : RGB565(52, 80, 116);
    ui_round_panel(x, y, w, h, 10, fill, line);
    ui_draw_text_centered(x + w / 2, ui_text_top_center(y, h, 18), label, 18, RGB565(232, 242, 255));
}

static void chat_kb_build_keys(void)
{
    g_chat_key_count = 0;
    const char *rows[4] = {
        "qwertyuiop",
        "asdfghjkl",
        "zxcvbnm,.?",
        "1234567890"
    };
    const int x0 = 24, y0 = 132, kw = 68, kh = 46, gx = 8, gy = 6;
    for (int r = 0; r < 4; r++) {
        int n = (int)strlen(rows[r]);
        for (int i = 0; i < n; i++) {
            chat_key_t *k = &g_chat_keys[g_chat_key_count++];
            k->x = x0 + i * (kw + gx);
            k->y = y0 + r * (kh + gy);
            k->w = kw;
            k->h = kh;
            k->action = CK_CHAR;
            k->ch = rows[r][i];
            k->label[0] = rows[r][i];
            k->label[1] = '\0';
        }
        if (r == 1) {
            chat_key_t *k = &g_chat_keys[g_chat_key_count++];
            k->x = x0 + 9 * (kw + gx);
            k->y = y0 + r * (kh + gy);
            k->w = kw; k->h = kh;
            k->action = CK_BACK;
            k->ch = 0;
            strcpy(k->label, "退格");
        }
    }
    int y4 = y0 + 4 * (kh + gy);
    int xs[4] = { 24, 180, 468, 624 };
    int ws[4] = { 148, 280, 148, 152 };
    const char *labs[4] = { "清空", "空格", "发送", "关闭" };
    int acts[4] = { CK_CLEAR, CK_SPACE, CK_SEND, CK_CLOSE };
    for (int i = 0; i < 4; i++) {
        chat_key_t *k = &g_chat_keys[g_chat_key_count++];
        k->x = xs[i]; k->y = y4; k->w = ws[i]; k->h = kh;
        k->action = acts[i]; k->ch = 0;
        strncpy(k->label, labs[i], sizeof(k->label) - 1);
        k->label[sizeof(k->label) - 1] = '\0';
    }
}

static void render_chat_keyboard(void)
{
    uint16_t c_txt = RGB565(235, 245, 255);
    uint16_t c_dim = RGB565(150, 175, 205);
    uint16_t c_accent = RGB565(80, 200, 255);
    uint16_t c_kfill = RGB565(20, 34, 56);
    uint16_t c_kline = RGB565(52, 80, 116);

    ui_round_panel(24, 58, 752, 56, 12, RGB565(10, 18, 32), c_accent);
    if (g_chat_input[0]) {
        ui_draw_text(38, ui_text_top_center(58, 56, 22), g_chat_input, 22, c_txt);
    } else {
        ui_draw_text(38, ui_text_top_center(58, 56, 17), "输入文字（英文/数字/符号），中文可用快捷回复", 17, c_dim);
    }
    chat_kb_build_keys();
    for (int i = 0; i < g_chat_key_count; i++) {
        chat_key_t *k = &g_chat_keys[i];
        if (k->action == CK_SEND) {
            ui_round_panel(k->x, k->y, k->w, k->h, 8, RGB565(24, 110, 180), c_accent);
        } else if (k->action == CK_CLOSE) {
            ui_round_panel(k->x, k->y, k->w, k->h, 8, RGB565(45, 55, 75), RGB565(90, 105, 130));
        } else {
            ui_round_panel(k->x, k->y, k->w, k->h, 8, c_kfill, c_kline);
        }
        int sz = (strlen(k->label) > 1) ? 18 : 24;
        ui_draw_text_centered(k->x + k->w / 2, ui_text_top_center(k->y, k->h, sz), k->label, sz, c_txt);
    }
    ui_draw_text(24, 408, "英文/数字/符号可直接输入；中文请用快捷回复或手机聊天页", 15, c_dim);
}

static void render_chat_page(void)
{
    if (!g_page) return;
    uint16_t c_bg = RGB565(5, 9, 18);
    uint16_t c_box = RGB565(10, 16, 30);
    uint16_t c_line = RGB565(32, 52, 82);
    uint16_t c_accent = RGB565(80, 200, 255);
    uint16_t c_txt = RGB565(240, 246, 255);
    uint16_t c_dim = RGB565(150, 175, 205);

    ui_fill_rect(0, 0, LS_W, LS_H, c_bg);
    ui_draw_rainbow_bar(24, 5, 752, 5);
    ui_round_panel(16, 10, 768, 42, 14, RGB565(10, 18, 32), c_line);
    ui_draw_text(24, 17, g_chat_kb ? "发送消息" : "家庭聊天", 26, c_accent);

    if (!g_chat_kb && g_chat_error[0]) {
        ui_draw_text(160, 23, g_chat_error, 14, RGB565(255, 150, 150));
    } else if (!g_chat_kb) {
        const char *st = !g_cfg.chat_url[0] ? "未配置聊天服务地址" : g_chat_status;
        if (st && st[0]) ui_draw_text(160, 23, st, 14, c_dim);
    }

    chat_draw_button(546, 8, 56, 34, "旧", 0);
    chat_draw_button(610, 8, 56, 34, "新", 0);
    chat_draw_button(696, 8, 80, 36, "返回", 0);

    if (g_chat_kb) {
        render_chat_keyboard();
        return;
    }

    ui_round_panel(16, 54, 768, 344, 12, c_box, c_line);

    if (!g_cfg.chat_url[0]) {
        ui_draw_text_centered(400, 150, "未配置家庭聊天服务", 24, c_accent);
        ui_draw_text_centered(400, 204, "请在手机/电脑打开设备网页 :8090", 18, c_dim);
        ui_draw_text_centered(400, 236, "在「时间设置」填写小智控制台地址", 18, c_dim);
        ui_draw_text_centered(400, 268, "例如 http://192.168.1.10:8095", 18, c_dim);
    } else if (g_chat_count == 0) {
        if (g_chat_error[0])
            ui_draw_text_centered(400, 200, g_chat_error, 20, RGB565(255, 160, 160));
        else {
            ui_draw_text_centered(400, 180, "暂无聊天消息", 24, c_dim);
            ui_draw_text_centered(400, 220, "在手机聊天页或小智控制台发送消息", 18, c_dim);
            ui_draw_text_centered(400, 252, "设备会自动同步显示", 18, c_dim);
        }
    } else {
        int view_top = 60, view_bottom = 394;
        int idxs[CHAT_MAX_MSGS], ys[CHAT_MAX_MSGS], hs[CHAT_MAX_MSGS], bws[CHAT_MAX_MSGS];
        int built = 0;
        int skip = g_chat_scroll;
        int y_cursor = view_bottom;
        for (int i = g_chat_count - 1; i >= 0; i--) {
            if (skip > 0) { skip--; continue; }
            chat_msg_t *m = &g_chat_msgs[i];
            char lines[8][256];
            memset(lines, 0, sizeof(lines));
            const char *txt = m->text[0] ? m->text :
                (!strcmp(m->type, "voice") ? "[语音消息]" : "");
            int maxw = 0;
            int nlines = chat_wrap_text(txt, 18, 560, lines, 8, &maxw);
            if (nlines <= 0) {
                strcpy(lines[0], "[空消息]");
                nlines = 1;
                maxw = ui_text_width(lines[0], 18);
            }
            int local = (int)(m->created_at + (long)g_cfg.utc_offset * 3600);
            struct tm tmv;
            time_t tt = (time_t)local;
            gmtime_r(&tt, &tmv);
            char header[128];
            const char *who = m->sender[0] ? m->sender : (!strcmp(m->side, "device") ? "设备" : "家人");
            if (!strcmp(m->type, "voice"))
                snprintf(header, sizeof(header), "%s  %02d:%02d  语音 %d秒", who,
                         tmv.tm_hour, tmv.tm_min, m->duration > 0 ? m->duration : 1);
            else
                snprintf(header, sizeof(header), "%s  %02d:%02d", who, tmv.tm_hour, tmv.tm_min);
            int hw = ui_text_width(header, 13);
            int w = (hw > maxw ? hw : maxw) + 24;
            if (w < 140) w = 140;
            if (w > 620) w = 620;
            int h = 8 + 18 + nlines * 24 + 6;
            if (y_cursor - h < view_top) break;
            y_cursor -= h;
            if (built < CHAT_MAX_MSGS) {
                idxs[built] = i;
                ys[built] = y_cursor;
                hs[built] = h;
                bws[built] = w;
                built++;
            }
            y_cursor -= 8;
            if (y_cursor <= view_top) break;
        }
        if (built == 0 && g_chat_scroll > 0) {
            ui_draw_text_centered(400, 200, "没有更早消息了", 18, c_dim);
        }
        for (int k = built - 1; k >= 0; k--) {
            chat_msg_t *m = &g_chat_msgs[idxs[k]];
            int is_dev = !strcmp(m->side, "device");
            uint16_t fill = is_dev ? RGB565(18, 58, 78) : RGB565(22, 34, 54);
            uint16_t border = is_dev ? RGB565(52, 140, 172) : RGB565(42, 66, 100);
            int bx = is_dev ? (784 - bws[k]) : 24;
            int by = ys[k];
            ui_round_panel(bx, by, bws[k], hs[k], 10, fill, border);
            int local = (int)(m->created_at + (long)g_cfg.utc_offset * 3600);
            struct tm tmv;
            time_t tt = (time_t)local;
            gmtime_r(&tt, &tmv);
            char header[128];
            const char *who = m->sender[0] ? m->sender : (is_dev ? "设备" : "家人");
            if (!strcmp(m->type, "voice"))
                snprintf(header, sizeof(header), "%s  %02d:%02d  语音 %d秒", who,
                         tmv.tm_hour, tmv.tm_min, m->duration > 0 ? m->duration : 1);
            else
                snprintf(header, sizeof(header), "%s  %02d:%02d", who, tmv.tm_hour, tmv.tm_min);
            ui_draw_text(bx + 12, by + 7, header, 13,
                         is_dev ? RGB565(150, 230, 255) : RGB565(120, 200, 235));
            char lines[8][256];
            memset(lines, 0, sizeof(lines));
            const char *txt = m->text[0] ? m->text :
                (!strcmp(m->type, "voice") ? "[语音消息]" : "");
            int maxw = 0;
            int nlines = chat_wrap_text(txt, 18, 560, lines, 8, &maxw);
            if (nlines <= 0) { strcpy(lines[0], "[空消息]"); nlines = 1; }
            int ty = by + 8 + 18;
            for (int li = 0; li < nlines; li++) {
                ui_draw_text(bx + 12, ty, lines[li], 18, c_txt);
                ty += 24;
            }
        }
    }

    const char *labels[6] = { chat_quick_replies[0], chat_quick_replies[1],
                              chat_quick_replies[2], chat_quick_replies[3],
                              chat_quick_replies[4], "打字" };
    for (int i = 0; i < 6; i++) {
        int x = 20 + i * 128;
        if (i == 5) {
            ui_round_panel(x, 408, 120, 54, 12, RGB565(24, 88, 132), RGB565(80, 180, 230));
            ui_draw_text_centered(x + 60, ui_text_top_center(408, 54, 20), labels[i], 20, c_txt);
        } else {
            chat_draw_button(x, 408, 120, 54, labels[i], 0);
        }
    }
}

static void render_chat_ui(void)
{
    if (!g_fb) return;
    if (g_clock_front >= 0) {
        int back = g_clock_front ^ 1;
        fb_select_page(back);
        render_chat_page();
        fb_write_pan_page(back);
        g_clock_front = back;
        return;
    }
    fb_select_page(0);
    render_chat_page();
    memcpy((uint8_t *)g_fb + PAGE_BYTES, g_fb, PAGE_BYTES);
}

static void chat_kb_handle_tap(int x, int y)
{
    chat_kb_build_keys();
    for (int i = 0; i < g_chat_key_count; i++) {
        chat_key_t *k = &g_chat_keys[i];
        if (!ui_pt_in(x, y, k->x, k->y, k->w, k->h)) continue;
        if (k->action == CK_CHAR) {
            size_t n = strlen(g_chat_input);
            if (n + 2 < sizeof(g_chat_input)) {
                g_chat_input[n] = k->ch;
                g_chat_input[n + 1] = '\0';
            }
        } else if (k->action == CK_BACK) {
            size_t n = strlen(g_chat_input);
            while (n > 0 && ((unsigned char)g_chat_input[n - 1] & 0xC0) == 0x80) n--;
            if (n > 0) n--;
            g_chat_input[n] = '\0';
        } else if (k->action == CK_CLEAR) {
            g_chat_input[0] = '\0';
        } else if (k->action == CK_SPACE) {
            size_t n = strlen(g_chat_input);
            if (n + 2 < sizeof(g_chat_input)) {
                g_chat_input[n] = ' ';
                g_chat_input[n + 1] = '\0';
            }
        } else if (k->action == CK_SEND) {
            if (!g_chat_input[0]) {
                snprintf(g_chat_error, sizeof(g_chat_error), "请输入消息内容");
            } else {
                if (chat_send_text(g_chat_input) == 0) {
                    g_chat_input[0] = '\0';
                    g_chat_kb = 0;
                    g_chat_scroll = 0;
                }
            }
        } else if (k->action == CK_CLOSE) {
            g_chat_kb = 0;
        }
        return;
    }
}

static void chat_handle_tap(int x, int y)
{
    g_chat_last_tap_ms = mono_ms();
    if (y < 50) {
        if (x >= 690) {
            leave_clock(0, 0, "chat-back");
            load_config();
            return;
        }
        if (x >= 604 && x < 690) {
            g_chat_scroll = 0;
            if (chat_fetch_messages() != 0) g_chat_status[0] = '\0';
            render_chat_ui();
            return;
        }
        if (x >= 540 && x < 604) {
            g_chat_scroll += 4;
            if (g_chat_count > 1 && g_chat_scroll > g_chat_count - 1)
                g_chat_scroll = g_chat_count - 1;
            render_chat_ui();
            return;
        }
        return;
    }
    if (g_chat_kb) {
        chat_kb_handle_tap(x, y);
        render_chat_ui();
        return;
    }
    if (y >= 404) {
        int idx = (x - 20) / 128;
        if (idx < 0 || idx > 5) return;
        if (idx == 5) {
            g_chat_kb = 1;
            chat_kb_build_keys();
            render_chat_ui();
            return;
        }
        if (idx < 5) {
            if (chat_send_text(chat_quick_replies[idx]) == 0) {
                g_chat_scroll = 0;
            }
            render_chat_ui();
            return;
        }
    }
}

static int enter_chat(void)
{
    if (g_state == ST_NORMAL || g_state == ST_SCREEN_OFF) {
        if (fb_open() != 0) return -1;
        if (fb_backup_save() != 0) return -1;
        int pid = find_pid_by_comm("launcher");
        if (pid <= 0) { fb_backup_free(); return -1; }
        int64_t wd = launcher_watchdog_remaining_ms(pid, "launcher");
        if (wd >= 0 && wd < 15000) { fb_backup_free(); return -2; }
        grab_inputs(1);
        int dummy = 0;
        drain_inputs(&dummy);
        if (dummy) {
            drain_inputs(&dummy);
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        if (kill(pid, SIGSTOP) != 0) {
            grab_inputs(0);
            fb_backup_free();
            return -1;
        }
        wait_launcher_stopped(pid, 200);
        g_launcher_pid = pid;
        launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
        applist_watchdog_extend_all(60000);
        g_all_wd_refresh_ms = mono_ms();
        g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
        if (g_saved_brightness <= 0) g_saved_brightness = 400;
        write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
        write_sysfs_int(BL_POWER, 0);
        g_clock_front = fb_read_pan_page();
        if (g_clock_front < 0) g_clock_front = 0;
    } else if (g_state != ST_CLOCK && g_state != ST_SETTINGS && g_state != ST_MESSAGE) {
        return -1;
    }
    g_state = ST_CHAT;
    g_chat_scroll = 0;
    g_chat_kb = 0;
    g_chat_input[0] = '\0';
    g_chat_error[0] = '\0';
    g_chat_status[0] = '\0';
    g_chat_last_tap_ms = 0;
    g_chat_need_fetch = 1;
    g_chat_next_fetch_ms = 0;
    g_chat_read_sent = 0;
    g_abs_tap_ready = 0;
    g_abs_tap_armed = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    g_abs_have_xy = 0;
    g_abs_have_x = 0;
    g_abs_have_y = 0;
    g_tap_pending = 0;
    g_key_input = 0;
    g_last_key_code = 0;
    render_chat_ui();
    log_msg("enter CHAT url=%s", g_cfg.chat_url[0] ? "configured" : "empty");
    return 0;
}

static int json_append(char *buf, size_t cap, int pos, const char *fmt, ...)
{
    if (pos < 0 || (size_t)pos >= cap) return (int)cap;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + pos, cap - (size_t)pos, fmt, ap);
    va_end(ap);
    if (n < 0) return pos;
    if ((size_t)(pos + n) >= cap) return (int)cap;
    return pos + n;
}

static void web_api_styles(int fd)
{
    char out[4096];
    char sched_esc[384];
    json_escape_basic(g_cfg.schedule_items, sched_esc, sizeof(sched_esc));
    int pos = 0;
    pos = json_append(out, sizeof(out), pos,
                      "{\"ok\":true,\"current\":\"%s\",\"enabled\":%d,\"idle_sec\":%d,"
                      "\"clock_sec\":%d,\"clock_always\":%d,\"voice_end_sec\":%d,"
                      "\"utc_offset\":%d,\"power_save\":%d,\"power_save_pct\":%d,"
                      "\"power_save_bright\":%d,\"power_save_clock_sec\":%d,"
                      "\"sleep_mode\":%d,\"low_power_sec\":%d,"
                      "\"schedule_enabled\":%d,\"schedule_items\":\"%s\",\"styles\":[",
                      g_themes[g_cfg.style].id, g_cfg.enabled, g_cfg.idle_sec,
                      g_cfg.clock_sec, g_cfg.clock_always, g_cfg.voice_end_sec,
                      g_cfg.utc_offset, g_cfg.power_save, g_cfg.power_save_pct,
                      g_cfg.power_save_bright, g_cfg.power_save_clock_sec,
                      g_cfg.sleep_mode, g_cfg.low_power_sec,
                      g_cfg.schedule_enabled ? 1 : 0, sched_esc);
    for (int i = 0; i < STYLE_COUNT; i++) {
        char name[128], desc[256];
        json_escape_basic(g_themes[i].name, name, sizeof(name));
        json_escape_basic(g_themes[i].desc, desc, sizeof(desc));
        pos = json_append(out, sizeof(out), pos,
                          "%s{\"id\":\"%s\",\"name\":\"%s\",\"desc\":\"%s\",\"preview\":\"/previews/%s.png\"}",
                          i ? "," : "", g_themes[i].id, name, desc, g_themes[i].id);
    }
    pos = json_append(out, sizeof(out), pos, "]}");
    web_send_json(fd, "200 OK", out);
}

static const char *state_id_name(state_t st)
{
    switch (st) {
    case ST_CLOCK: return "clock";
    case ST_SETTINGS: return "settings";
    case ST_MESSAGE: return "message";
    case ST_CHAT: return "chat";
    case ST_ALARM: return "alarm";
    case ST_RADIO: return "radio";
    case ST_MUSIC: return "music";
    case ST_CALC: return "calc";
    case ST_HOME: return "home";
    case ST_SCREEN_OFF: return "screen_off";
    case ST_NORMAL:
    default: return "normal";
    }
}

static void web_api_status(int fd)
{
    char out[3072];
    char name[128];
    char sched_esc[384];
    json_escape_basic(g_themes[g_cfg.style].name, name, sizeof(name));
    json_escape_basic(g_cfg.schedule_items, sched_esc, sizeof(sched_esc));
    int charging = 0;
    int pct = read_battery_pct(&charging);
    int wifi = read_wifi_connected();
    int low_bat = (g_cfg.power_save && !charging && pct > 0 && pct <= g_cfg.power_save_pct) ? 1 : 0;
    int crit_bat = (g_cfg.power_save && !charging && pct > 0 && pct <= POWER_CRITICAL_PCT) ? 1 : 0;
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"online\":true,\"style\":\"%s\",\"style_name\":\"%s\","
             "\"enabled\":%d,\"idle_sec\":%d,\"clock_sec\":%d,\"clock_always\":%d,\"voice_end_sec\":%d,"
             "\"power_save\":%d,\"power_save_pct\":%d,"
             "\"power_save_bright\":%d,\"power_save_clock_sec\":%d,"
             "\"state\":\"%s\",\"clock_active\":%d,\"screen_off\":%d,"
             "\"low_power\":%d,\"sleeping\":%d,\"low_battery\":%d,\"critical_battery\":%d,"
             "\"sleep_mode\":%d,\"low_power_sec\":%d,"
             "\"top_bar\":%d,\"show_weather\":%d,\"show_city\":%d,"
             "\"show_date\":%d,\"show_weekday\":%d,\"show_battery\":%d,\"show_wifi\":%d,"
             "\"bottom_bar\":%d,\"show_lunar\":%d,\"show_solar_term\":%d,"
             "\"show_festival\":%d,\"show_festival_countdown\":%d,\"show_next_alarm\":%d,"
             "\"time_font\":%d,\"time_color\":%d,\"time_size\":%d,\"show_seconds\":%d,\"bottom_font_size\":%d,\"custom_bg\":%d,"
             "\"box_color\":%d,\"box_alpha\":%d,"
             "\"schedule_enabled\":%d,\"schedule_items\":\"%s\","
             "\"pct\":%d,\"charging\":%d,\"wifi\":%d}",
             g_themes[g_cfg.style].id, name,
             g_cfg.enabled, g_cfg.idle_sec, g_cfg.clock_sec, g_cfg.clock_always, g_cfg.voice_end_sec,
             g_cfg.power_save, g_cfg.power_save_pct,
             g_cfg.power_save_bright, g_cfg.power_save_clock_sec,
             state_id_name(g_state), g_state == ST_CLOCK ? 1 : 0, g_state == ST_SCREEN_OFF ? 1 : 0,
             g_sleep_active ? 1 : 0, g_sleep_active ? 1 : 0, low_bat, crit_bat,
             g_cfg.sleep_mode, g_cfg.low_power_sec,
             g_cfg.top_bar, g_cfg.show_weather, g_cfg.show_city,
             g_cfg.show_date, g_cfg.show_weekday, g_cfg.show_battery, g_cfg.show_wifi,
             g_cfg.bottom_bar, g_cfg.show_lunar, g_cfg.show_solar_term,
             g_cfg.show_festival, g_cfg.show_festival_countdown, g_cfg.show_next_alarm,
             g_cfg.time_font, g_cfg.time_color, g_cfg.time_size, g_cfg.show_seconds ? 1 : 0, g_cfg.bottom_font_size, g_cfg.custom_bg,
             g_cfg.box_color, g_cfg.box_alpha,
             g_cfg.schedule_enabled ? 1 : 0, sched_esc,
             pct, charging ? 1 : 0, wifi ? 1 : 0);
    web_send_json(fd, "200 OK", out);
}

static void json_flat_str(const char *body, const char *key, char *out, size_t out_sz)
{
    if (out_sz == 0) return;
    out[0] = '\0';
    if (!body || !key) return;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return;
    p++;
    size_t o = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            char e = p[1];
            if (e == 'u' && p[2] && p[3] && p[4] && p[5]) {
                unsigned cp = 0;
                if (chat_hex4(p + 2, &cp) == 0) {
                    chat_utf8_put(out, out_sz, &o, cp);
                    p += 6;
                    continue;
                }
            }
            p += 2;
            char c = e;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            if (o + 1 < out_sz) out[o++] = c;
            continue;
        }
        unsigned char c = (unsigned char)*p++;
        if (c >= 0x20 && o + 1 < out_sz) out[o++] = (char)c;
    }
    out[o] = '\0';
}

static int json_get_int_field(const char *body, const char *key, int *out)
{
    if (!body || !key || !out) return 0;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return 0;
    *out = (int)v;
    return 1;
}

static void web_api_config(int fd, const char *body)
{
    int enabled = 0, idle = 0, clock = 0, voice = 0;
    int clock_always = 0;
    int power_save = 0, power_pct = 0, power_bright = 0, power_clock = 0;
    int sleep_mode = 0, low_power_sec = 0;
    char chat_url[192] = {0};
    int has_chat = 0;
    if (body && strstr(body, "\"chat_url\"")) {
        char raw_url[192] = {0};
        json_flat_str(body, "chat_url", raw_url, sizeof(raw_url));
        normalize_chat_url(raw_url, chat_url, sizeof(chat_url));
        has_chat = 1;
    }
    int has_en = json_get_int_field(body, "enabled", &enabled);
    int has_idle = json_get_int_field(body, "idle_sec", &idle);
    int has_clock = json_get_int_field(body, "clock_sec", &clock);
    int has_always = json_get_int_field(body, "clock_always", &clock_always);
    int has_voice = json_get_int_field(body, "voice_end_sec", &voice);
    int has_psave = json_get_int_field(body, "power_save", &power_save);
    int has_ppct = json_get_int_field(body, "power_save_pct", &power_pct);
    int has_pbright = json_get_int_field(body, "power_save_bright", &power_bright);
    int has_pclock = json_get_int_field(body, "power_save_clock_sec", &power_clock);
    int has_sleep = json_get_int_field(body, "sleep_mode", &sleep_mode);
    int has_lpsec = json_get_int_field(body, "low_power_sec", &low_power_sec);
    int top_bar = 0, show_weather = 0, show_city = 0, show_date = 0, show_weekday = 0;
    int show_battery = 0, show_wifi = 0, bottom_bar = 0, show_lunar = 0, show_solar_term = 0;
    int show_festival = 0, show_festival_countdown = 0, show_next_alarm = 0;
    int time_font = 0, time_color = 0, time_size = 0, show_seconds = 0, bottom_font_size = 0, custom_bg = 0, box_color = 0, box_alpha = 0;
    int sched_enabled = 0;
    char sched_items[192] = {0};
    int has_sched_items = 0;
    if (body && strstr(body, "\"schedule_items\"")) {
        json_flat_str(body, "schedule_items", sched_items, sizeof(sched_items));
        has_sched_items = 1;
    }
    int has_top = json_get_int_field(body, "top_bar", &top_bar);
    int has_wx = json_get_int_field(body, "show_weather", &show_weather);
    int has_city = json_get_int_field(body, "show_city", &show_city);
    int has_date = json_get_int_field(body, "show_date", &show_date);
    int has_wd = json_get_int_field(body, "show_weekday", &show_weekday);
    int has_batt = json_get_int_field(body, "show_battery", &show_battery);
    int has_wifi = json_get_int_field(body, "show_wifi", &show_wifi);
    int has_bot = json_get_int_field(body, "bottom_bar", &bottom_bar);
    int has_lunar = json_get_int_field(body, "show_lunar", &show_lunar);
    int has_term = json_get_int_field(body, "show_solar_term", &show_solar_term);
    int has_fest = json_get_int_field(body, "show_festival", &show_festival);
    int has_cd = json_get_int_field(body, "show_festival_countdown", &show_festival_countdown);
    int has_alarm = json_get_int_field(body, "show_next_alarm", &show_next_alarm);
    int has_tfont = json_get_int_field(body, "time_font", &time_font);
    int has_tcolor = json_get_int_field(body, "time_color", &time_color);
    int has_tsize = json_get_int_field(body, "time_size", &time_size);
    int has_sec = json_get_int_field(body, "show_seconds", &show_seconds);
    int has_bfs = json_get_int_field(body, "bottom_font_size", &bottom_font_size);
    int has_bg = json_get_int_field(body, "custom_bg", &custom_bg);
    int has_bcol = json_get_int_field(body, "box_color", &box_color);
    int has_balpha = json_get_int_field(body, "box_alpha", &box_alpha);
    int has_sched = json_get_int_field(body, "schedule_enabled", &sched_enabled);
    int has_any_extra = has_top || has_wx || has_city || has_date || has_wd || has_batt || has_wifi ||
        has_bot || has_lunar || has_term || has_fest || has_cd || has_alarm || has_tfont || has_tcolor || has_tsize || has_sec || has_bfs || has_bg || has_bcol || has_balpha || has_sched || has_sched_items;
    if (!has_en && !has_idle && !has_clock && !has_always && !has_voice &&
        !has_psave && !has_ppct && !has_pbright && !has_pclock && !has_chat &&
        !has_sleep && !has_lpsec && !has_any_extra) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"no config fields\"}");
        return;
    }
    if (has_chat && chat_url[0] && !chat_url_ok(chat_url)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid chat_url\"}");
        return;
    }
    if (has_psave && (power_save < 0 || power_save > 1)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"power_save must be 0/1\"}");
        return;
    }
    if (has_ppct && (power_pct < 5 || power_pct > 50)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"power_save_pct out of range 5-50\"}");
        return;
    }
    if (has_pbright && (power_bright < 10 || power_bright > 900)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"power_save_bright out of range 10-900\"}");
        return;
    }
    if (has_pclock && (power_clock < 2 || power_clock > CLOCK_SEC_MAX)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"power_save_clock_sec out of range 2-45\"}");
        return;
    }
    if (has_en && (enabled < 0 || enabled > 1)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"enabled must be 0/1\"}");
        return;
    }
    if (has_idle && (idle < 3 || idle > 7200)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"idle_sec out of range 3-7200\"}");
        return;
    }
    if (has_clock && (clock < 2 || clock > CLOCK_SEC_MAX)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"clock_sec out of range 2-45\"}");
        return;
    }
    if (has_voice && (voice < 0 || voice > 120)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"voice_end_sec out of range 0-120\"}");
        return;
    }
    if (has_sleep && (sleep_mode < 0 || sleep_mode > 1)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"sleep_mode must be 0/1\"}");
        return;
    }
    if (has_always && (clock_always < 0 || clock_always > 1)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"clock_always must be 0/1\"}");
        return;
    }
    if (has_lpsec && (low_power_sec < 0 || low_power_sec > 3600)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"low_power_sec out of range 0-3600\"}");
        return;
    }
    if ((has_top && (top_bar < 0 || top_bar > 1)) || (has_wx && (show_weather < 0 || show_weather > 1)) ||
        (has_city && (show_city < 0 || show_city > 1)) || (has_date && (show_date < 0 || show_date > 1)) ||
        (has_wd && (show_weekday < 0 || show_weekday > 1)) || (has_batt && (show_battery < 0 || show_battery > 1)) ||
        (has_wifi && (show_wifi < 0 || show_wifi > 1)) || (has_bot && (bottom_bar < 0 || bottom_bar > 1)) ||
        (has_lunar && (show_lunar < 0 || show_lunar > 1)) || (has_term && (show_solar_term < 0 || show_solar_term > 1)) ||
        (has_fest && (show_festival < 0 || show_festival > 1)) || (has_cd && (show_festival_countdown < 0 || show_festival_countdown > 1)) ||
        (has_alarm && (show_next_alarm < 0 || show_next_alarm > 1)) ||
        (has_tfont && (time_font < 0 || time_font > 2)) || (has_tcolor && (time_color < 0 || time_color > 65535)) ||
        (has_tsize && (time_size < 0 || time_size > 4)) || (has_sec && (show_seconds < 0 || show_seconds > 1)) ||
        (has_bfs && (bottom_font_size < 0 || bottom_font_size > 4)) || (has_bg && (custom_bg < 0 || custom_bg > 4)) ||
        (has_bcol && (box_color < 0 || box_color > 65535)) || (has_balpha && (box_alpha < 0 || box_alpha > 100)) ||
        (has_sched && (sched_enabled < 0 || sched_enabled > 1)) ||
        (has_sched_items && schedule_items_valid(sched_items) != 0)) {
        web_send_json(fd, "400 Bad Request", "{\"ok\":false,\"error\":\"display config out of range\"}");
        return;
    }
    int any_power = has_psave || has_ppct || has_pbright || has_pclock;
    if (config_update_fields(has_en, enabled, has_idle, idle, has_clock, clock,
                             has_voice, voice, 0, NULL,
                             any_power, has_psave ? power_save : g_cfg.power_save,
                             has_ppct ? power_pct : g_cfg.power_save_pct,
                             has_pbright ? power_bright : g_cfg.power_save_bright,
                             has_pclock ? power_clock : g_cfg.power_save_clock_sec,
                             has_chat, has_chat ? chat_url : g_cfg.chat_url,
                             has_sleep, has_sleep ? sleep_mode : g_cfg.sleep_mode,
                             has_lpsec, has_lpsec ? low_power_sec : g_cfg.low_power_sec,
                             has_always, has_always ? clock_always : g_cfg.clock_always) != 0) {
        web_send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"save config failed\"}");
        return;
    }
    if (has_any_extra) {
        clock_cfg_t nc = g_cfg;
        if (has_top) nc.top_bar = top_bar ? 1 : 0;
        if (has_wx) nc.show_weather = show_weather ? 1 : 0;
        if (has_city) nc.show_city = show_city ? 1 : 0;
        if (has_date) nc.show_date = show_date ? 1 : 0;
        if (has_wd) nc.show_weekday = show_weekday ? 1 : 0;
        if (has_batt) nc.show_battery = show_battery ? 1 : 0;
        if (has_wifi) nc.show_wifi = show_wifi ? 1 : 0;
        if (has_bot) nc.bottom_bar = bottom_bar ? 1 : 0;
        if (has_lunar) nc.show_lunar = show_lunar ? 1 : 0;
        if (has_term) nc.show_solar_term = show_solar_term ? 1 : 0;
        if (has_fest) nc.show_festival = show_festival ? 1 : 0;
        if (has_cd) nc.show_festival_countdown = show_festival_countdown ? 1 : 0;
        if (has_alarm) nc.show_next_alarm = show_next_alarm ? 1 : 0;
        if (has_tfont) nc.time_font = time_font;
        if (has_tcolor) nc.time_color = time_color;
        if (has_tsize) nc.time_size = time_size;
        if (has_sec) nc.show_seconds = show_seconds ? 1 : 0;
        if (has_bfs) nc.bottom_font_size = bottom_font_size;
        if (has_bg) nc.custom_bg = custom_bg;
        if (has_bcol) nc.box_color = box_color;
        if (has_balpha) nc.box_alpha = box_alpha;
        if (has_sched) nc.schedule_enabled = sched_enabled ? 1 : 0;
        if (has_sched_items) snprintf(nc.schedule_items, sizeof(nc.schedule_items), "%s", sched_items);
        if (config_update_display(&nc) != 0) {
            web_send_json(fd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"save display config failed\"}");
            return;
        }
    }
    char resp[2560];
    char sched_esc[384];
    json_escape_basic(g_cfg.schedule_items, sched_esc, sizeof(sched_esc));
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"enabled\":%d,\"idle_sec\":%d,\"clock_sec\":%d,"
             "\"clock_always\":%d,\"voice_end_sec\":%d,"
             "\"power_save\":%d,\"power_save_pct\":%d,"
             "\"power_save_bright\":%d,\"power_save_clock_sec\":%d,"
             "\"sleep_mode\":%d,\"low_power_sec\":%d,"
             "\"top_bar\":%d,\"show_weather\":%d,\"show_city\":%d,"
             "\"show_date\":%d,\"show_weekday\":%d,\"show_battery\":%d,\"show_wifi\":%d,"
             "\"bottom_bar\":%d,\"show_lunar\":%d,\"show_solar_term\":%d,"
             "\"show_festival\":%d,\"show_festival_countdown\":%d,\"show_next_alarm\":%d,"
             "\"time_font\":%d,\"time_color\":%d,\"time_size\":%d,\"show_seconds\":%d,\"bottom_font_size\":%d,\"custom_bg\":%d,"
             "\"box_color\":%d,\"box_alpha\":%d,\"schedule_enabled\":%d,\"schedule_items\":\"%s\"}",
             g_cfg.enabled, g_cfg.idle_sec, g_cfg.clock_sec,
             g_cfg.clock_always, g_cfg.voice_end_sec,
             g_cfg.power_save, g_cfg.power_save_pct,
             g_cfg.power_save_bright, g_cfg.power_save_clock_sec,
             g_cfg.sleep_mode, g_cfg.low_power_sec,
             g_cfg.top_bar, g_cfg.show_weather, g_cfg.show_city,
             g_cfg.show_date, g_cfg.show_weekday, g_cfg.show_battery, g_cfg.show_wifi,
             g_cfg.bottom_bar, g_cfg.show_lunar, g_cfg.show_solar_term,
             g_cfg.show_festival, g_cfg.show_festival_countdown, g_cfg.show_next_alarm,
             g_cfg.time_font, g_cfg.time_color, g_cfg.time_size, g_cfg.show_seconds ? 1 : 0, g_cfg.bottom_font_size, g_cfg.custom_bg,
             g_cfg.box_color, g_cfg.box_alpha,
             g_cfg.schedule_enabled ? 1 : 0, sched_esc);
    log_msg("web config saved: ENABLE=%d IDLE_SEC=%d CLOCK_SEC=%d VOICE_END_SEC=%d",
            g_cfg.enabled, g_cfg.idle_sec, g_cfg.clock_sec, g_cfg.voice_end_sec);
    web_send_json(fd, "200 OK", resp);
}

static void web_api_dashboard(int fd, const char *body)
{
    json_flat_str(body, "w_icon", g_dash.w_icon, sizeof(g_dash.w_icon));
    json_flat_str(body, "w_cond", g_dash.w_cond, sizeof(g_dash.w_cond));
    json_flat_str(body, "w_temp", g_dash.w_temp, sizeof(g_dash.w_temp));
    json_flat_str(body, "w_hum", g_dash.w_hum, sizeof(g_dash.w_hum));
    for (int i = 0; i < 4; i++) {
        char k1[16], k2[16];
        snprintf(k1, sizeof(k1), "i%d_label", i + 1);
        snprintf(k2, sizeof(k2), "i%d_value", i + 1);
        json_flat_str(body, k1, g_dash.label[i], sizeof(g_dash.label[i]));
        json_flat_str(body, k2, g_dash.value[i], sizeof(g_dash.value[i]));
    }
    g_dash.valid = 1;
    web_send_json(fd, "200 OK", "{\"ok\":true}");
}

static void web_handle_client(int cfd)
{
    struct timeval tv = { 0, 250000 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char req[3072];
    int n = 0;
    while (n < (int)sizeof(req) - 1) {
        ssize_t r = recv(cfd, req + n, sizeof(req) - 1 - (size_t)n, 0);
        if (r <= 0) break;
        n += (int)r;
        req[n] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    if (n <= 0) return;
    req[n] = '\0';
    char method[16] = {0}, target[256] = {0};
    if (sscanf(req, "%15s %255s", method, target) != 2) {
        web_send_json(cfd, "400 Bad Request", "{\"ok\":false,\"error\":\"bad request\"}");
        return;
    }
    char *query = strchr(target, '?');
    if (query) *query = '\0';
    char *body = strstr(req, "\r\n\r\n");
    int body_len = 0;
    if (body) {
        body += 4;
        body_len = n - (int)(body - req);
    }
    int content_len = 0;
    char *cl = strcasestr(req, "Content-Length:");
    if (cl) content_len = atoi(cl + 15);
    if (content_len > body_len && body && content_len <= 1024) {
        int need = content_len - body_len;
        while (need > 0 && n < (int)sizeof(req) - 1) {
            ssize_t r = recv(cfd, req + n, sizeof(req) - 1 - (size_t)n, 0);
            if (r <= 0) break;
            n += (int)r; need -= (int)r;
        }
        req[n] = '\0';
        if (body) body_len = n - (int)(body - req);
    }
    if (body && content_len >= 0 && body_len > content_len) body_len = content_len;
    if (body) {
        int copy = body_len;
        if (copy > 1023) copy = 1023;
        memmove(body + copy, "", 1);
    }

    if (!strcmp(method, "OPTIONS")) {
        web_send(cfd, "204 No Content", "text/plain", "", 0);
        return;
    }
    if (!strcmp(method, "GET") && (!strcmp(target, "/") || !strcmp(target, "/index.html"))) {
        web_send_file(cfd, WEB_INDEX_PATH, "text/html; charset=utf-8");
        return;
    }
    if (!strcmp(method, "GET") && strncmp(target, "/previews/", 10) == 0) {
        const char *name = target + 10;
        int ok = (*name != '\0');
        for (const char *p = name; *p; p++) {
            if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.')) { ok = 0; break; }
        }
        if (ok && strstr(name, "..")) ok = 0;
        if (!ok) { web_send_json(cfd, "400 Bad Request", "{\"ok\":false,\"error\":\"bad preview name\"}"); return; }
        char path[256];
        snprintf(path, sizeof(path), PREVIEW_ROOT_DIR "/%s", name);
        web_send_file(cfd, path, "image/png");
        return;
    }
    if (!strcmp(method, "GET") && strncmp(target, "/api/styles", 11) == 0) {
        web_api_styles(cfd);
        return;
    }
    if (!strcmp(method, "GET") && !strcmp(target, "/api/status")) {
        web_api_status(cfd);
        return;
    }
    if ((!strcmp(method, "GET") || !strcmp(method, "POST")) && !strcmp(target, "/api/show")) {
        g_web_show_request = 1;
        web_send_json(cfd, "200 OK", "{\"ok\":true}");
        return;
    }
    if ((!strcmp(method, "GET") || !strcmp(method, "POST")) && !strcmp(target, "/api/sleep")) {
        g_sleep_request = 1;
        web_send_json(cfd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(target, "/api/config")) {
        web_api_config(cfd, body ? body : "");
        return;
    }
    if ((!strcmp(method, "GET") || !strcmp(method, "POST")) && !strcmp(target, "/api/settings/open")) {
        g_settings_request = 1;
        web_send_json(cfd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(target, "/api/alarm/show")) {
        g_alarm_title[0] = '\0';
        g_alarm_text[0] = '\0';
        if (body && body_len > 0) {
            const char *p = strstr(body, "\"title\"");
            if (p) {
                p = strchr(p + 7, ':');
                if (p) {
                    p++;
                    while (*p == ' ' || *p == '\t' || *p == '\"') p++;
                    int i = 0;
                    while (*p && *p != '\"' && *p != ',' && *p != '}' && i < (int)sizeof(g_alarm_title) - 1)
                        g_alarm_title[i++] = *p++;
                    g_alarm_title[i] = '\0';
                }
            }
            p = strstr(body, "\"text\"");
            if (p) {
                p = strchr(p + 6, ':');
                if (p) {
                    p++;
                    while (*p == ' ' || *p == '\t' || *p == '\"') p++;
                    int i = 0;
                    while (*p && *p != '\"' && *p != ',' && *p != '}' && i < (int)sizeof(g_alarm_text) - 1)
                        g_alarm_text[i++] = *p++;
                    g_alarm_text[i] = '\0';
                }
            }
        }
        g_alarm_hide_request = 0;
        g_alarm_request = 1;
        web_send_json(cfd, "200 OK", "{\"ok\":true}");
        return;
    }
    if ((!strcmp(method, "GET") || !strcmp(method, "POST")) && !strcmp(target, "/api/alarm/open")) {
        g_alarm_title[0] = '\0';
        g_alarm_text[0] = '\0';
        g_alarm_hide_request = 0;
        g_alarm_request = 1;
        web_send_json(cfd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(target, "/api/alarm/hide")) {
        g_alarm_hide_request = 1;
        web_send_json(cfd, "200 OK", "{\"ok\":true}");
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(target, "/api/dashboard")) {
        web_api_dashboard(cfd, body ? body : "");
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(target, "/api/style")) {
        char style[32] = {0};
        if (body && body_len > 0) {
            char *p = strstr(body, "\"style\"");
            if (p) {
                p = strchr(p + 7, ':');
                if (p) {
                    p++;
                    while (*p == ' ' || *p == '\t' || *p == '"') p++;
                    int i = 0;
                    while (*p && *p != '"' && *p != '}' && *p != ',' && *p != '&' && i < 31 && (unsigned char)*p > 0x20)
                        style[i++] = *p++;
                    style[i] = '\0';
                }
            } else if ((p = strstr(body, "style=")) != NULL) {
                p += 6;
                int i = 0;
                while (*p && *p != '&' && *p != ' ' && i < 31 && (unsigned char)*p > 0x20)
                    style[i++] = *p++;
                style[i] = '\0';
            }
        }
        int sid = -1;
        for (int i = 0; i < STYLE_COUNT; i++) {
            if (!strcasecmp(style, g_themes[i].id)) { sid = i; break; }
        }
        if (sid < 0) {
            web_send_json(cfd, "400 Bad Request", "{\"ok\":false,\"error\":\"unknown style\"}");
            return;
        }
        if (config_set_style((style_id_t)sid) != 0) {
            web_send_json(cfd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"save config failed\"}");
            return;
        }
        char resp[256];
        char name[128];
        json_escape_basic(g_themes[sid].name, name, sizeof(name));
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"style\":\"%s\",\"name\":\"%s\"}", g_themes[sid].id, name);
        log_msg("web style changed -> %s", g_themes[sid].id);
        web_send_json(cfd, "200 OK", resp);
        return;
    }
    if ((!strcmp(method, "GET") || !strcmp(method, "POST")) && !strcmp(target, "/api/style/next")) {
        int next = ((int)g_cfg.style + 1) % STYLE_COUNT;
        if (config_set_style((style_id_t)next) != 0) {
            web_send_json(cfd, "500 Internal Server Error", "{\"ok\":false,\"error\":\"save config failed\"}");
            return;
        }
        load_config();
        g_web_show_request = 1;
        char resp[256];
        char name[128];
        json_escape_basic(g_themes[next].name, name, sizeof(name));
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"style\":\"%s\",\"name\":\"%s\"}", g_themes[next].id, name);
        log_msg("web style next -> %s", g_themes[next].id);
        web_send_json(cfd, "200 OK", resp);
        return;
    }
    web_send_json(cfd, "404 Not Found", "{\"ok\":false,\"error\":\"not found\"}");
}

static void web_server_start(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        log_msg("web server socket failed: %s", strerror(errno));
        return;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(WEB_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        log_msg("web server bind :%d failed: %s", WEB_PORT, strerror(errno));
        close(fd);
        return;
    }
    if (listen(fd, 4) != 0) {
        log_msg("web server listen failed: %s", strerror(errno));
        close(fd);
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    g_web_fd = fd;
    log_msg("web style UI listening on :%d", WEB_PORT);
}

static void web_server_accept(void)
{
    if (g_web_fd < 0) return;
    for (;;) {
        int cfd = accept(g_web_fd, NULL, NULL);
        if (cfd < 0) break;
        web_handle_client(cfd);
        close(cfd);
    }
}

static void wait_for_events(int timeout_ms)
{
    if (g_power_key_down && !g_power_key_long_fired && timeout_ms > 40) timeout_ms = 40;
    struct pollfd pfd[3];
    int n = 0;
    for (int i = 0; i < g_in_count; i++) {
        pfd[n].fd = g_in_fds[i];
        pfd[n].events = POLLIN;
        pfd[n].revents = 0;
        n++;
    }
    int web_idx = -1;
    if (g_web_fd >= 0) {
        web_idx = n;
        pfd[n].fd = g_web_fd;
        pfd[n].events = POLLIN;
        pfd[n].revents = 0;
        n++;
    }
    if (n == 0) {
        msleep(timeout_ms);
        return;
    }
    poll(pfd, (nfds_t)n, timeout_ms);
    if (web_idx >= 0 && (pfd[web_idx].revents & POLLIN))
        web_server_accept();
}

/* ---------------- 主循环 ---------------- */
/* ---------------- 长按电源键菜单：关机 / 重启 / 取消 ---------------- */
#define PM_BTN_X 220
#define PM_BTN_W 360
#define PM_BTN_H 64

static void power_menu_draw(void)
{
    if (!g_fb && fb_open() != 0) return;
    int vp = fb_read_pan_page();
    if (vp < 0) vp = 0;
    fb_select_page(vp);
    ui_fill_rect(0, 0, LS_W, LS_H, RGB565(16, 20, 32));
    uint16_t ink = RGB565(40, 52, 80);
    ui_round_panel(160, 70, 480, 340, 22, RGB565(255, 255, 255), RGB565(210, 220, 238));
    ui_draw_text_centered(400, 94, "电源选项", 28, ink);
    ui_round_panel(PM_BTN_X, 150, PM_BTN_W, PM_BTN_H, 16, RGB565(255, 228, 228), RGB565(240, 170, 178));
    ui_draw_text_centered(400, ui_text_top_center(150, PM_BTN_H, 26), "关机", 26, RGB565(190, 50, 60));
    ui_round_panel(PM_BTN_X, 226, PM_BTN_W, PM_BTN_H, 16, RGB565(226, 240, 255), RGB565(162, 200, 246));
    ui_draw_text_centered(400, ui_text_top_center(226, PM_BTN_H, 26), "重启", 26, RGB565(40, 110, 200));
    ui_round_panel(PM_BTN_X, 302, PM_BTN_W, PM_BTN_H, 16, RGB565(236, 240, 246), RGB565(200, 210, 224));
    ui_draw_text_centered(400, ui_text_top_center(302, PM_BTN_H, 26), "取消", 26, RGB565(70, 86, 112));
}

static void power_menu_open(void)
{
    if (g_power_menu_active) return;
    if (g_state == ST_NORMAL) {
        log_msg("power menu ignored in NORMAL (official UI active)");
        return;
    }
    g_power_menu_active = 1;
    g_power_menu_open_ms = mono_ms();
    g_power_was_dark = (g_state == ST_SCREEN_OFF || g_sleep_active || read_file_int(BL_POWER, 0) == 1);
    if (g_power_was_dark) {
        int br = read_file_int(BL_BRIGHTNESS, 0);
        if (br <= 0) br = g_saved_brightness > 0 ? g_saved_brightness : 400;
        write_sysfs_int(BL_BRIGHTNESS, br);
        write_sysfs_int(BL_POWER, 0);
        set_key_backlight(1);
    }
    log_msg("power menu open (prev_dark=%d state=%d)", g_power_was_dark, g_state);
    power_menu_draw();
}

static void power_menu_close(const char *reason)
{
    if (!g_power_menu_active) return;
    g_power_menu_active = 0;
    g_abs_tap_ready = 0;
    g_tap_pending = 0;
    g_tap_x = 0; g_tap_y = 0;
    g_abs_tap_armed = 0;
    g_abs_active = 0;
    g_abs_fired = 0;
    log_msg("power menu close (%s)", reason);
    if (g_power_was_dark) {
        write_sysfs_int(BL_POWER, 1);
        set_key_backlight(0);
        return;
    }
    switch (g_state) {
    case ST_HOME: render_home_ui(); break;
    case ST_CLOCK: render_clock_into_fb(); break;
    case ST_CALC: render_calc_ui(); break;
    case ST_SETTINGS: render_settings_ui(); break;
    case ST_RADIO: render_radio_ui(); break;
    case ST_MUSIC: render_music_ui(); break;
    case ST_ALARM: render_alarm_ui(); break;
    case ST_MESSAGE: render_message_ui(); break;
    case ST_CHAT: render_chat_ui(); break;
    default: break;
    }
}

static void power_menu_do_reboot(void)
{
    log_msg("power menu: reboot");
    sync();
    pid_t p = fork();
    if (p == 0) {
        sleep(1);
        sync();
        reboot(RB_AUTOBOOT);
        _exit(0);
    }
    if (p < 0) {
        usleep(200000);
        reboot(RB_AUTOBOOT);
    }
}

static void power_menu_do_poweroff(void)
{
    log_msg("power menu: poweroff");
    int lf = open("/tmp/xiaozhi_poweroff.lock", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lf >= 0) close(lf);
    const char *cmd = "{\"cmd\":\"poweroff\"}";
    int sent = 0;
    int fd = open("/tmp/sair_cmd.json.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        size_t cl = strlen(cmd);
        if (write(fd, cmd, cl) == (ssize_t)cl) {
            close(fd);
            if (rename("/tmp/sair_cmd.json.tmp", "/tmp/sair_cmd.json") == 0) {
                int sp = find_pid_by_comm("sair");
                if (sp <= 0) sp = find_pid_by_comm("sair_main");
                if (sp > 0) { kill(sp, SIGUSR1); sent = 1; }
            }
        } else {
            close(fd);
        }
    }
    pid_t p = fork();
    if (p == 0) {
        sleep(sent ? 9 : 1);
        sync();
        reboot(RB_POWER_OFF);
        _exit(0);
    }
    if (!sent) {
        usleep(200000);
        sync();
        reboot(RB_POWER_OFF);
    }
}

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
    /* 降低待机时钟优先级：语音唤醒/桌面需要 CPU 时优先响应，避免时钟动画拖慢唤醒 */
    setpriority(PRIO_PROCESS, 0, 5);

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
    {
        struct sigaction fsa;
        memset(&fsa, 0, sizeof(fsa));
        fsa.sa_sigaction = handle_fatal_signal;
        sigemptyset(&fsa.sa_mask);
        fsa.sa_flags = SA_SIGINFO | SA_RESETHAND;
        sigaction(SIGSEGV, &fsa, NULL);
        sigaction(SIGBUS, &fsa, NULL);
        sigaction(SIGABRT, &fsa, NULL);
        sigaction(SIGILL, &fsa, NULL);
        sigaction(SIGFPE, &fsa, NULL);
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    g_startup_ms = mono_ms();
    g_boot_quiet_until_ms = g_startup_ms + 16000;
    log_msg("xclock starting (pid=%d)", (int)getpid());
    home_weather_start();
    load_config();
    home_order_load();
    sleep_mode_recover();

    /* 2026-12-17: 异常重启自愈: 上次实例若在 CLOCK/SCREEN_OFF 崩溃, launcher 可能仍停在
     * SIGSTOP(T) 且背光仍关闭; 新实例启动时先恢复, 避免黑板/launcher 看门狗超时重启。 */
    {
        int lpid = find_pid_by_comm("launcher");
        if (lpid > 0) {
            char spath[64], sbuf[512];
            snprintf(spath, sizeof(spath), "/proc/%d/stat", lpid);
            if (read_file_str(spath, sbuf, sizeof(sbuf)) > 0) {
                char *rp = strrchr(sbuf, ')');
                if (rp && rp[1] == ' ' && rp[2] == 'T') {
                    kill(lpid, SIGCONT);
                    log_msg("recover: resumed stopped launcher pid=%d", lpid);
                }
            }
        }
        {
            int boot_pending = (home_enabled() && access(BOOT_ANIM_MARKER, F_OK) != 0);
            if (read_file_int(BL_POWER, 0) != 0) {
                g_saved_brightness = read_file_int(BL_BRIGHTNESS, 400);
                if (g_saved_brightness <= 0) g_saved_brightness = 400;
                if (!boot_pending) fb_show_page0();
                write_sysfs_int(BL_BRIGHTNESS, g_saved_brightness);
                write_sysfs_int(BL_POWER, 0);
                set_key_backlight(1);
                log_msg("recover: restored backlight%s", boot_pending ? " (boot animation pending)" : " and fb page0");
            }
        }
    }

    if (read_file_int(BL_POWER, 0) == 0) set_key_backlight(1);
    boot_anim_begin();
    open_input_devices();
    if (g_in_count == 0) log_msg("warning: no input devices opened");
    web_server_start();

    g_last_activity_ms = mono_ms();
    g_state = ST_NORMAL;
    g_sair_idle = 0;
    unlink("/tmp/sair_manual_exit");

    /* 若启动时已有旧锁存(不应该), 做一次清理提示 */
    uint64_t ui_font_idle_since = 0;
    uint64_t voice_hold_refresh_ms = 0;
    while (!g_stop) {
        uint64_t now = mono_ms();
        int input_event = 0;
        drain_inputs(&input_event);
        int key_input = g_key_input;
        g_key_input = 0;
        int key_code = g_last_key_code;
        g_last_key_code = 0;
        /* 长按电源键 900ms 呼出电源菜单 */
        if (!g_power_menu_active && g_power_key_down && !g_power_key_long_fired &&
            now - g_power_key_down_ms >= 900) {
            g_power_key_long_fired = 1;
            power_menu_open();
        }
        if (g_power_menu_active) {
            if (now - g_last_wd_refresh_ms >= 1000) {
                g_last_wd_refresh_ms = now;
                g_all_wd_refresh_ms = now;
                if (g_launcher_pid > 0) launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
                applist_watchdog_extend_all(60000);
            }
            if (key_input && (key_code == GOODIX_KEY_BACK || key_code == GOODIX_KEY_HOME)) {
                power_menu_close("key");
                wait_for_events(30);
                continue;
            }
            if ((g_abs_tap_ready || g_tap_pending) && !g_abs_active) {
                int tx = g_abs_tap_ready ? g_abs_tap_x : g_tap_x;
                int ty = g_abs_tap_ready ? g_abs_tap_y : g_tap_y;
                g_abs_tap_ready = 0;
                g_tap_pending = 0;
                log_msg("power menu tap x=%d y=%d", tx, ty);
                if (ui_pt_in(tx, ty, PM_BTN_X, 150, PM_BTN_W, PM_BTN_H)) {
                    power_menu_do_poweroff();
                    wait_for_events(100);
                    continue;
                }
                if (ui_pt_in(tx, ty, PM_BTN_X, 226, PM_BTN_W, PM_BTN_H)) {
                    power_menu_do_reboot();
                    wait_for_events(100);
                    continue;
                }
                if (ui_pt_in(tx, ty, PM_BTN_X, 302, PM_BTN_W, PM_BTN_H)) {
                    power_menu_close("cancel");
                    wait_for_events(40);
                    continue;
                }
            }
            if (now - g_power_menu_open_ms > 15000) power_menu_close("timeout");
            wait_for_events(60);
            continue;
        }
        if (g_in_count < 2 && now - g_in_retry_ms >= 2000) {
            g_in_retry_ms = now;
            open_input_devices();
            if (g_in_count != g_in_last_logged) {
                g_in_last_logged = g_in_count;
                log_msg("input devices ready: count=%d", g_in_count);
            }
        }
        if (g_ui_font_state > 0) {
            int idle_ok = (g_state == ST_SCREEN_OFF ||
                           (g_state == ST_CLOCK && g_cfg.style != STYLE_CUSTOM));
            if (idle_ok) {
                if (ui_font_idle_since == 0) ui_font_idle_since = now;
                else if (now - ui_font_idle_since >= 5000) {
                    ui_font_release();
                    ui_font_idle_since = 0;
                }
            } else {
                ui_font_idle_since = 0;
            }
        } else {
            ui_font_idle_since = 0;
        }
        schedule_tick(now);
        {
            int hold_owner = (g_launcher_pid > 0 &&
                              (g_state == ST_CLOCK || g_state == ST_HOME || g_state == ST_SETTINGS ||
                               g_state == ST_MESSAGE || g_state == ST_CHAT || g_state == ST_CALC));
            if (hold_owner) {
                if (voice_hold_refresh_ms == 0 || now - voice_hold_refresh_ms >= 2000) {
                    voice_hold_refresh_ms = now;
                    xwake_voice_hold(1);
                }
            } else if (voice_hold_refresh_ms != 0) {
                voice_hold_refresh_ms = 0;
                xwake_voice_hold(0);
            }
        }
        config_watch_tick(now);
        music_mode_watch(now);
        music_fetch_tick(now);
        music_tf_folder_watch(now);
        if (g_state != ST_MUSIC && !g_sleep_active &&
            (g_state == ST_NORMAL || g_state == ST_HOME || g_state == ST_CLOCK || g_state == ST_SCREEN_OFF) &&
            now - g_music_bg_poll_ms >= 500) {
            g_music_bg_poll_ms = now;
            music_poll_status();
        }
        if (g_state == ST_SCREEN_OFF) {
            power_poll_tick(now);
            if (g_screen_off_since_ms == 0)
                g_screen_off_since_ms = now;
            uint64_t sleep_delay_ms = 0;
            if (g_cfg.sleep_mode && g_cfg.low_power_sec > 0)
                sleep_delay_ms = (uint64_t)g_cfg.low_power_sec * 1000ull;
            if (g_pwr_critical) {
                uint64_t crit_ms = (uint64_t)POWER_CRITICAL_SLEEP_SEC * 1000ull;
                if (sleep_delay_ms == 0 || crit_ms < sleep_delay_ms)
                    sleep_delay_ms = crit_ms;
            }
            if (g_sleep_active && !g_cfg.sleep_mode && !g_pwr_critical)
                sleep_mode_leave("disabled");
            else if (!g_sleep_active && sleep_delay_ms > 0 &&
                     now - g_screen_off_since_ms >= sleep_delay_ms)
                sleep_mode_enter(g_pwr_critical);
        } else {
            if (g_sleep_active)
                sleep_mode_leave(g_state == ST_SCREEN_OFF ? "disabled" : "wake");
            g_screen_off_since_ms = 0;
        }
        /* While launcher/sair are frozen by xclock (HOME/CLOCK/SLEEP), keep every
         * app_running_list watchdog entry alive; otherwise paused keeper processes
         * let smart_player/mqtt_handle expire and manager reboots the device. */
        if ((g_sleep_active || g_launcher_pid > 0) && now - g_all_wd_refresh_ms >= 5000) {
            g_all_wd_refresh_ms = now;
            g_sleep_wd_refresh_ms = now;
            applist_watchdog_extend_all(60000);
        }
        if (g_launcher_pid > 0) {
            if (now - g_last_wd_refresh_ms >= 1000) {
                g_last_wd_refresh_ms = now;
                launcher_watchdog_extend(g_launcher_pid, "launcher", 45000);
            }
            if (now - g_last_screen_timer_reset_ms >= 10000) {
                g_last_screen_timer_reset_ms = now;
                msg_server_send_cmd(0x2c2e);
            }
        } else if (g_state == ST_NORMAL && !g_boot_active) {
            /* 语音/原厂应用模块运行期间 launcher 主循环不处理命令且 watcher 暂停，
             * 由 xclock 持续续期 launcher 看门狗，避免长时间对话被 manager 误判超时重启 */
            if (now - g_last_wd_refresh_ms >= 1000) {
                g_last_wd_refresh_ms = now;
                int lpid = find_pid_by_comm("launcher");
                if (lpid > 0) launcher_watchdog_extend(lpid, "launcher", 45000);
            }
        }

        /* 收到 sair 唤醒信号时强制立即重读状态，避免沿用旧 sair_active 误走信号分支 */
        if (g_sim_wake) g_prev_sair_poll_ms = 0;
        /* 每 200ms 读一次 sair 状态 */
        if (!g_sleep_active && now - g_prev_sair_poll_ms >= 80) {
            g_prev_sair_poll_ms = now;
            int idle = 0;
            if (read_sair_state(&idle)) {
                int active = !idle;
                if (g_prev_sair_active && !active) {
                    if (g_alarm_resume_pending) {
                        if (access("/tmp/sair_manual_exit", F_OK) == 0)
                            unlink("/tmp/sair_manual_exit");
                        g_voice_end_ms = 0;
                        g_manual_dismiss_ms = 0;
                        g_alarm_return_due_ms = now + 500;
                        log_msg("voice session ended: schedule return to ALARM");
                    } else if (access("/tmp/sair_manual_exit", F_OK) == 0) {
                        unlink("/tmp/sair_manual_exit");
                        g_voice_end_ms = 0; /* manual key exit: keep desktop */
                        g_manual_dismiss_ms = now + 50;
                        log_msg("manual key exit: stay on launcher desktop");
                    } else {
                        uint64_t dur = (g_sair_active_since_ms && now > g_sair_active_since_ms)
                                       ? now - g_sair_active_since_ms : 0;
                        if (dur >= 800) {
                            g_voice_end_ms = now;
                        } else {
                            g_voice_end_ms = 0;
                            log_msg("ignore transient sair active (%llums)", (unsigned long long)dur);
                        }
                    }
                } else if (active) {
                    if (!g_prev_sair_active)
                        g_sair_active_since_ms = now;
                    g_voice_end_ms = 0;
                    g_manual_dismiss_ms = 0;
                    if (g_alarm_resume_pending)
                        g_alarm_return_due_ms = 0;
                }
                g_prev_sair_active = active;
                g_sair_idle = idle;
            } else {
                /* 状态文件暂缺(启动前/热更新删除瞬间)保持上一次状态, 避免误唤醒/误回时钟 */
            }
        }
        int sair_active = !g_sair_idle;
        /* 关机动画期间禁止自动回时钟/亮屏/弹出预览，避免关机动画后再次出现时钟界面 */
        if (access("/tmp/xiaozhi_poweroff.lock", F_OK) == 0) {
            g_web_show_request = 0;
            g_settings_request = 0;
            g_sleep_request = 0;
            g_alarm_request = 0;
            g_sim_wake = 0;
            if (g_state == ST_CALC) {
                calc_leave("poweroff-lock");
                wait_for_events(80);
                continue;
            }
            if (g_state == ST_CLOCK || g_state == ST_SETTINGS || g_state == ST_MESSAGE || g_state == ST_CHAT || g_state == ST_ALARM || g_state == ST_RADIO || g_state == ST_MUSIC) {
                if (g_state == ST_RADIO) radio_stop_if_active("poweroff-lock");
                if (g_state == ST_MUSIC) music_stop_playback("poweroff-lock");
                leave_clock(0, 0, "poweroff-lock");
            }
            if (g_state == ST_NORMAL || g_state == ST_SCREEN_OFF) {
                wait_for_events(80);
                continue;
            }
        }
        if (g_sleep_active) {
            if (g_web_show_request) {
                g_web_show_request = 0;
                log_msg("sleep mode: ignore show/preview request");
            }
            if (g_settings_request) {
                g_settings_request = 0;
                log_msg("sleep mode: ignore settings request");
            }
            if (g_sleep_request)
                g_sleep_request = 0;
            g_sim_wake = 0;
        }

        if (g_state == ST_CALC && (g_alarm_request || g_settings_request || g_web_show_request)) {
            calc_leave("system-request");
            continue;
        }
        if (g_alarm_request) {
            if (g_sleep_active) sleep_mode_leave("alarm");
            if (g_sair_idle && !sair_active) {
                if (g_state == ST_RADIO) {
                    /* 收音机界面到闹钟时间：先停止电台并退回 HOME/CLOCK，再进入闹钟 */
                    leave_radio_screen("radio-alarm");
                    load_config();
                    continue;
                }
                if (g_state == ST_MUSIC) {
                    music_stop_playback("music-alarm");
                    leave_music_screen("music-alarm");
                    load_config();
                    continue;
                }
                if (g_state == ST_ALARM) {
                    /* 已在闹钟页（例如手动打开的闹钟/番茄页）时到点：立即重绘为响铃提醒 */
                    g_alarm_request = 0;
                    g_alarm_touch_guard_ms = mono_ms() + 250;
                    g_alarm_ui_ms = 0;
                    render_alarm_ui();
                } else {
                    int ar = enter_alarm();
                    if (ar == 0) {
                        g_alarm_request = 0;
                        load_config();
                        continue;
                    }
                    /* 进入失败（launcher 看门狗余量不足/帧缓冲暂时占用）保留请求重试，避免静默丢弹窗 */
                    if (ar == -2) msleep(200); else usleep(150000);
                }
            }
        }
        if (g_alarm_hide_request) {
            g_alarm_hide_request = 0;
            if (g_state == ST_ALARM) {
                leave_alarm_screen("alarm-hide");
                load_config();
                continue;
            }
        }
        if (g_settings_request && g_sair_idle && !sair_active) {
            if (g_state == ST_HOME) {
                g_settings_request = 0;
                enter_settings();
                continue;
            }
            if (g_state == ST_CLOCK) {
                g_settings_request = 0;
                enter_settings();
                continue;
            }
            if (g_state == ST_NORMAL || g_state == ST_SCREEN_OFF) {
                int r = enter_clock("web-settings");
                if (r == 0) {
                    g_settings_request = 0;
                    enter_settings();
                    continue;
                }
                if (r == -2) {
                    msleep(200);
                    continue;
                }
                g_settings_request = 0;
                log_msg("enter settings failed (%d)", r);
            }
        }
        if (g_sleep_request) {
            if (!sair_active && g_sair_idle) {
                if (g_state == ST_NORMAL) {
                    g_sleep_request = 0;
                    grab_inputs(1);
                    int dummy = 0;
                    drain_inputs(&dummy);
                    g_tap_pending = 0;
                    g_abs_tap_ready = 0;
                    g_abs_tap_armed = 0;
                    g_abs_active = 0;
                    g_abs_fired = 0;
                    g_abs_have_xy = 0;
                    g_key_input = 0;
                    g_last_key_code = 0;
                    set_backlight_off();
                    g_clock_front = -1;
                    g_state = ST_SCREEN_OFF;
                    g_last_activity_ms = mono_ms();
                    log_msg("enter SCREEN_OFF (web-sleep)");
                    continue;
                } else if (g_state == ST_CLOCK) {
                    g_sleep_request = 0;
                    leave_clock(1, 1, "web-sleep");
                    continue;
                } else if (g_state == ST_SCREEN_OFF) {
                    g_sleep_request = 0;
                }
            }
        }

        net_prompt_tick(now, sair_active);
        if (g_state == ST_NORMAL) {
            int official_ui_active = home_enabled() ? home_launcher_official_active() : 0;
            if (official_ui_active) release_fb_and_font();
            if (g_boot_active) {
                boot_anim_tick(now);
                wait_for_events(20);
                continue;
            }
            if (launcher_alt_mode() && sair_voice_confirmed(now, sair_active) && !g_sleep_active) {
                static uint64_t s_wiki_kick_ms = 0;
                if (!home_launcher_app_active() && now - s_wiki_kick_ms >= 1000) {
                    s_wiki_kick_ms = now;
                    launcher_alt_launch("wiki");
                }
            }
            if (input_event || sair_active) g_last_activity_ms = now;
            if (input_event) {
                g_voice_end_ms = 0;
                g_manual_dismiss_ms = 0;
            }
            {
                static uint64_t last_eye_cache_chk = 0;
                if (!official_ui_active && now - last_eye_cache_chk >= 1000) {
                    last_eye_cache_chk = now;
                    struct stat cst;
                    if (stat(EYE_CACHE_PATH, &cst) != 0 || cst.st_size != (off_t)PAGE_BYTES) {
                        if (g_fb || fb_open() == 0) {
                            int vp = fb_read_pan_page();
                            int nb = 0, lum = 0, cyan = 0;
                            if (vp < 0) vp = 0;
                            if (xwake_sample_page_full(vp, NULL, &nb, &lum, &cyan) == 0 &&
                                xwake_eye_like(lum, nb, cyan))
                                eye_cache_save_page(vp);
                        }
                    }
                }
            }
            if (g_manual_dismiss_ms && now >= g_manual_dismiss_ms) {
                g_manual_dismiss_ms = 0;
                if (g_alarm_resume_pending) {
                    log_msg("alarm resume pending: skip desktop dismiss");
                } else if (home_enabled()) {
                    log_msg("home enabled: return to custom menu instead of desktop");
                } else if (inject_home_key_quiet(20) == 0) {
                    log_msg("manual exit: quietly dismissed launcher idle eyes");
                } else {
                    log_msg("manual exit: quiet HOME failed, fallback evdev HOME");
                    inject_home_key(10);
                }
            }
            if (g_sim_wake) g_sim_wake = 0;
            /* ???????????? */
            if (g_swipe_clock_ready) {
                g_swipe_clock_ready = 0;
                if (g_cfg.enabled && g_sair_idle && !sair_active) {
                    int sr = enter_clock("swipe-left-edge");
                    if (sr == 0) {
                        log_msg("left-edge swipe -> enter clock");
                        g_tap_pending = 0;
                        g_abs_tap_ready = 0;
                        g_abs_tap_armed = 0;
                        continue;
                    }
                    if (sr != -2) log_msg("swipe enter clock failed (%d)", sr);
                }
            }
            g_tap_pending = 0;
            g_abs_tap_ready = 0;
            g_abs_tap_armed = 0;

            if (g_wake_to_clock) {
                if (sair_active || !g_cfg.enabled || !g_sair_idle) {
                    g_wake_to_clock = 0;
                    g_wake_to_clock_retry = 0;
                } else {
                    int r = enter_clock("screen-wake");
                    if (r == 0) {
                        g_wake_to_clock = 0;
                        g_wake_to_clock_retry = 0;
                        continue;
                    }
                    if (r == -2 || g_wake_to_clock_retry++ < 5) {
                        msleep(80);
                        continue;
                    }
                    g_wake_to_clock = 0;
                    g_wake_to_clock_retry = 0;
                }
            }

            /* External screen-off (e.g. sair MCP screen_off_now): enter screen-off state
             * instead of later auto-entering clock and turning the screen back on. */
            if (g_sair_idle && !sair_active && read_file_int(BL_POWER, 0) == 1) {
                grab_inputs(1);
                int dummy = 0;
                drain_inputs(&dummy);
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                g_abs_tap_armed = 0;
                g_abs_active = 0;
                g_abs_fired = 0;
                g_abs_have_xy = 0;
                g_abs_have_x = 0;
                g_abs_have_y = 0;
                g_key_input = 0;
                g_last_key_code = 0;
                set_key_backlight(0);
                g_clock_front = -1;
                g_voice_end_ms = 0;
                g_state = ST_SCREEN_OFF;
                g_last_activity_ms = mono_ms();
                log_msg("enter SCREEN_OFF (external-off)");
                continue;
            }

            if (g_web_show_request && g_sair_idle && !sair_active) {
                int r = enter_clock("web-preview");
                if (r == 0) {
                    g_web_show_request = 0;
                    continue;
                }
                if (r == -2) {
                    msleep(100);
                    continue;
                }
                g_web_show_request = 0;
                log_msg("web preview enter failed (%d)", r);
                g_last_activity_ms = now;
            }

            if (g_alarm_resume_pending && g_alarm_return_due_ms &&
                now >= g_alarm_return_due_ms && g_sair_idle && !sair_active) {
                int ar = enter_alarm();
                if (ar == 0) {
                    g_voice_end_ms = 0;
                    g_manual_dismiss_ms = 0;
                    log_msg("voice ended -> return to ALARM");
                    continue;
                }
                if (now - g_alarm_return_due_ms > 3000) {
                    log_msg("return to ALARM failed (%d), fallback normal", ar);
                    g_alarm_resume_pending = 0;
                    g_alarm_return_due_ms = 0;
                } else {
                    msleep(100);
                    continue;
                }
            }

            /* 官方应用模块(setting/wechat/browser...)在前台时不要进入待机时钟：
             * 否则会 SIGSTOP 正在运行的 launcher，时钟覆盖官方界面且退出后状态错乱。 */
            if (official_ui_active) {
                g_home_official_seen = 1;
                g_last_activity_ms = now;
                /* 保持 msg_server 屏幕计时器不过期，避免原厂应用使用中被外部息屏打断 */
                if (now - g_last_screen_timer_reset_ms >= 10000) {
                    g_last_screen_timer_reset_ms = now;
                    msg_server_send_cmd(0x2c2e);
                }
            }
            if (g_cfg.enabled && g_sair_idle && !sair_active && !g_alarm_resume_pending) {
                /* 语音结束优先回到时钟(默认 2s 后), 其余无操作达到 IDLE_SEC 自动进入;
                 * 必须在自定义 HOME 自动进入之前判断, 否则语音结束会被 HOME 分支
                 * 抢先接管并清掉 g_voice_end_ms, 导致回不到时钟;
                 * 背光即使被其它进程关闭也接管点亮 */
                uint64_t voice_end_wait = g_cfg.voice_end_sec > 0
                    ? (uint64_t)g_cfg.voice_end_sec * 1000ull : 250ull;
                int voice_end_due = (g_voice_end_ms != 0 &&
                    now - g_voice_end_ms >= voice_end_wait);
                if (voice_end_due && music_plugin_ready() && music_song_playing_now()) {
                    int mr = enter_music();
                    if (mr == 0) {
                        g_voice_end_ms = 0;
                        log_msg("enter MUSIC (voice-music)");
                        load_config();
                        continue;
                    }
                    if (mr == -2) { msleep(200); continue; }
                    log_msg("enter MUSIC for voice song failed (%d), fallback clock", mr);
                }
                if (voice_end_due ||
                    (!official_ui_active && now - g_last_activity_ms >= (uint64_t)g_cfg.idle_sec * 1000ull)) {
                    int r = enter_clock(voice_end_due ? "voice-end" : "idle");
                    if (r == 0) {
                        g_voice_end_ms = 0;
                        continue;
                    }
                    if (r == -2) {
                        msleep(200);
                        continue;
                    }
                    log_msg("enter clock failed (%d), reset idle timer", r);
                    g_last_activity_ms = now;
                    g_voice_end_ms = 0;
                }
            } else {
                /* sair 活跃或时钟功能关闭时, 丢弃预览标记 */
                g_web_show_request = 0;
            }

            {
                int launcher_app_now = home_enabled() ? home_launcher_app_active() : 0;
                if (launcher_app_now)
                    g_home_official_seen = 1;
                if (home_enabled() && g_sair_idle && !sair_active && !g_alarm_resume_pending &&
                    g_voice_end_ms == 0 &&
                    mono_ms() - g_startup_ms >= 1500 &&
                    mono_ms() >= g_home_hold_until_ms &&
                    !launcher_app_now) {
                    int hide_desktop = g_home_official_seen && !launcher_alt_mode();
                    if (hide_desktop) set_backlight_off();
                    int hr = enter_home(hide_desktop ? "app-exit" : "default");
                    if (hr == 0) {
                        g_home_official_seen = 0;
                        g_voice_end_ms = 0;
                        g_manual_dismiss_ms = 0;
                        g_home_fail_log_ms = 0;
                        continue;
                    }
                    if (hide_desktop) set_backlight_on();
                    if (hr == -2) {
                        msleep(80);
                        continue;
                    }
                    if (now - g_home_fail_log_ms >= 3000) {
                        g_home_fail_log_ms = now;
                        log_msg("enter HOME failed (%d), fallback normal", hr);
                    }
                }
            }
            wait_for_events(official_ui_active ? 300 : (g_home_fast_return ? 10 : 80));
        } else if (g_state == ST_CLOCK) {
            if (g_web_show_request) {
                g_web_show_request = 0;
                uint64_t t = mono_ms();
                g_clock_start_ms = t;
                g_last_render_check_ms = t;
                g_cat_phase_ms = 0;
                g_cat_last_ms = t;
                render_clock_into_fb();
                clock_restore_lights();
                clock_schedule_lights();
                log_msg("web preview: re-render clock");
                continue;
            }
            clock_maybe_dim_lights(now);
            if (g_clock_lights_dimmed) {
                if (g_tap_pending || g_abs_tap_ready || input_event) {
                    g_tap_pending = 0;
                    g_abs_tap_ready = 0;
                    g_abs_tap_armed = 0;
                    g_abs_active = 0;
                    g_clock_input_guard_ms = mono_ms() + 600;
                    clock_restore_lights();
                    clock_schedule_lights();
                    log_msg("clock permanent: screen tap -> keys/top led on");
                    continue;
                }
                if (key_input && key_code != GOODIX_KEY_WAKE) {
                    clock_restore_lights();
                    clock_schedule_lights();
                    log_msg("clock permanent: key %d -> keys/top led on", key_code);
                    continue;
                }
                if (sair_active || g_sim_wake || key_input) {
                    clock_restore_lights();
                    clock_schedule_lights();
                    log_msg("clock permanent: wake -> keys/top led on");
                }
            }
            if (now < g_clock_input_guard_ms && !key_input) {
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                g_abs_tap_armed = 0;
                wait_for_events(30);
                continue;
            }
            if (g_clock_swipe_dir) {
                int sw = g_clock_swipe_dir;
                g_clock_swipe_dir = 0;
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                if (sw < 0) {
                    log_msg("clock swipe right -> HOME");
                    g_sim_wake = 0;
                    g_voice_end_ms = 0;
                    if (g_clock_lights_dimmed && lights_led_master_enabled()) set_top_led(1);
                    g_clock_lights_dimmed = 0;
                    g_clock_lights_dim_at_ms = 0;
                    if (home_enabled()) {
                        if (enter_home("clock-swipe") != 0)
                            leave_clock_to_menu("clock-swipe", 1);
                    } else {
                        leave_clock_to_menu("clock-swipe", 1);
                    }
                    load_config();
                    continue;
                }
                if (sw > 0) {
                    log_msg("clock swipe left -> ALARM");
                    g_sim_wake = 0;
                    g_voice_end_ms = 0;
                    if (enter_alarm() != 0) {
                        log_msg("clock swipe enter alarm failed");
                    } else {
                        load_config();
                        continue;
                    }
                }
                continue;
            }
            if ((g_tap_pending || g_abs_tap_ready) && !g_abs_active) {
                int tx = g_abs_tap_ready ? g_abs_tap_x : g_tap_x;
                int ty = g_abs_tap_ready ? g_abs_tap_y : g_tap_y;
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                log_msg("clock tap x=%d y=%d", tx, ty);
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                if (home_enabled()) {
                    if (enter_home("clock-tap") != 0) leave_clock_to_menu("input", 1);
                } else {
                    leave_clock_to_menu("input", 1);
                }
                load_config();
                continue;
            }
            if (key_input) {
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                int fwd_wake = (key_code == GOODIX_KEY_WAKE);
                if (fwd_wake) {
                    /* 时钟界面按唤醒键：不要先切进自定义 HOME/桌面再唤醒，
                     * 直接触发助手语音，留在时钟等待 sair_active，由
                     * leave_clock_to_voice_wake 从时钟画面无缝切到对话眼睛。 */
                    log_msg("clock wake key=%d -> trigger assistant wake directly (keep clock until sair active)", key_code);
                    touch_wakeup_trigger();
                    load_config();
                    continue;
                }
                log_msg("clock key=%d -> %s", key_code, home_enabled() ? "HOME menu" : "launcher menu");
                if (home_enabled()) {
                    if (enter_home("clock-key") != 0) leave_clock_to_menu("input", 1);
                } else {
                    leave_clock_to_menu("input", 1);
                }
                load_config();
                continue;
            }
            if (sair_voice_confirmed(now, sair_active) || g_sim_wake) {
                const char *why = sair_active ? "voice" : "signal";
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                leave_clock_to_voice_wake(why);
                load_config();
                continue;
            }
            {
                int low_power_now = g_pwr_low || g_pwr_critical;
                int pixel_cat = ((int)g_cfg.style == STYLE_PIXEL);
                int aquarium = ((int)g_cfg.style == STYLE_AQUARIUM);
                uint64_t cat_phase = (now >= g_clock_start_ms) ? ((now - g_clock_start_ms) % 10000ull) : 0;
                if (!low_power_now && pixel_cat && (now - g_cat_last_ms >= 60 || cat_phase < g_cat_phase_ms)) {
                    g_cat_last_ms = now;
                    g_cat_phase_ms = cat_phase;
                    render_clock_into_fb();
                }
                if (!low_power_now && aquarium && now - g_aq_last_ms >= 280) {
                    g_aq_last_ms = now;
                    render_clock_into_fb();
                }
                if (!low_power_now && (int)g_cfg.style == STYLE_NEON && now - g_neon_last_ms >= 360) {
                    g_neon_last_ms = now;
                    render_clock_into_fb();
                }
                if (!low_power_now && (int)g_cfg.style == STYLE_FLIP &&
                    flip_anim_active(now) && now - g_flip_last_frame_ms >= 45) {
                    g_flip_last_frame_ms = now;
                    render_flip_anim_frame();
                }
                int custom_clk = ((int)g_cfg.style == STYLE_CUSTOM);
                if (!low_power_now && custom_clk && now - g_alarm_check_ms >= 1500) {
                    g_alarm_check_ms = now;
                    if (next_alarm_refresh((long)time(NULL)))
                        render_clock_into_fb();
                }
                if (!low_power_now && custom_clk && g_bottom_marquee_active &&
                    now - g_marquee_last_tick_ms >= 100) {
                    g_marquee_last_tick_ms = now;
                    render_clock_into_fb();
                }
            }
            if (now - g_last_render_check_ms >= (((int)g_cfg.style == STYLE_LED) ? 60 : 500)) {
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
                int was_low = g_pwr_low, was_critical = g_pwr_critical;
                g_pwr_charging = charging;
                g_pwr_pct = pct;
                int ps = g_cfg.power_save && !charging && pct > 0;
                g_pwr_low = (ps && pct <= g_cfg.power_save_pct) ? 1 : 0;
                g_pwr_critical = (ps && pct <= POWER_CRITICAL_PCT) ? 1 : 0;
                int low_power_now = g_pwr_low || g_pwr_critical;
                if (g_pwr_low != was_low || g_pwr_critical != was_critical) {
                    int eb = power_effective_bright(g_saved_brightness > 0 ? g_saved_brightness : read_file_int(BL_BRIGHTNESS, 400));
                    write_sysfs_int(BL_BRIGHTNESS, eb);
                    log_msg("clock power state changed: pct=%d charging=%d low=%d critical=%d bright=%d",
                            pct, charging, g_pwr_low, g_pwr_critical, eb);
                }
                int secChanged = !low_power_now && style_shows_seconds((int)g_cfg.style) &&
                                 tmv.tm_sec != g_render_second;
                int full_need = (minute != g_render_minute || dateKey != g_render_date ||
                                 pct != g_render_pct || wifi != g_render_wifi || charging != g_render_charging ||
                                 (int)g_cfg.style != g_render_style);
                if (g_weather_update_pending) { g_weather_update_pending = 0; full_need = 1; }
                if (!full_need && charging && now - g_clock_charge_anim_ms >= 450) {
                    g_clock_charge_anim_ms = now;
                    full_need = 1;   /* 充电图标动画：每 ~0.45s 重绘一次 */
                }
                if (full_need) {
                    g_cat_phase_ms = (now >= g_clock_start_ms) ? ((now - g_clock_start_ms) % 10000ull) : 0;
                    render_clock_into_fb();
                } else if (secChanged) {
                    if (!((int)g_cfg.style == STYLE_CUSTOM && g_cfg.show_seconds && custom_update_seconds(tmv.tm_sec))) {
                        g_cat_phase_ms = (now >= g_clock_start_ms) ? ((now - g_clock_start_ms) % 10000ull) : 0;
                        render_clock_into_fb();
                    }
                }
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS) {
                    log_msg("launcher watchdog margin low (%lld ms), enter screen off early", (long long)wd);
                    leave_clock(1, 1, "watchdog-guard");
                    continue;
                }
            }
            {
                int eff_sec = power_effective_clock_sec(g_clock_effective_sec);
                int always_on = g_cfg.clock_always && !g_pwr_critical;
                if (!always_on &&
                    now - g_clock_start_ms >= (uint64_t)eff_sec * 1000ull) {
                    leave_clock(1, 1, g_pwr_critical ? "low-battery-timeout" : "timeout");
                    continue;
                }
            }
            if (maybe_enter_music_for_voice_song(now)) continue;
            wait_for_events((g_pwr_low || g_pwr_critical) ? 500 : (((int)g_cfg.style == STYLE_PIXEL) ? 40 : (((int)g_cfg.style == STYLE_FLIP && flip_anim_active(now)) ? 35 : (((int)g_cfg.style == STYLE_LED) ? 50 : (((int)g_cfg.style == STYLE_AQUARIUM) ? 100 : 100)))));
        } else if (g_state == ST_HOME) {
            if (g_web_show_request) {
                g_web_show_request = 0;
                if (enter_clock("web-show") != 0) home_set_msg("进入时钟失败");
                else { load_config(); continue; }
            }
            if (sair_voice_confirmed(now, sair_active)) {
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                g_home_last_activity_ms = now;
                log_msg("HOME paused for voice -> resume launcher (seamless freeze until eyes)");
                leave_home_to_voice_wake("home-voice");
                /* launcher 暂停期间可能未处理首轮 MSG_SAIR_AWAKE，恢复后补发一次 */
                {
                    int fd = open("/tmp/sair_rebroadcast_awake", O_WRONLY | O_CREAT | O_TRUNC, 0600);
                    if (fd >= 0) close(fd);
                }
                load_config();
                continue;
            }
            home_drag_tick(now);
            if (g_home_swipe_dir) {
                int sw = g_home_swipe_dir;
                g_home_swipe_dir = 0; g_home_swipe_vert = 0;
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                if (sw > 0 && g_home_page == 0) {
                    g_home_page = 1;
                    log_msg("home page -> 1");
                    render_home_ui();
                } else if (sw < 0 && g_home_page == 1) {
                    g_home_page = 0;
                    log_msg("home page -> 0");
                    render_home_ui();
                } else if (sw < 0 && g_home_page == 0) {
                    g_clock_swipe_dir = 0;
                    log_msg("home swipe right -> CLOCK");
                    if (enter_clock("home-swipe") != 0) {
                        home_set_msg("进入时钟失败");
                    } else {
                        load_config();
                        continue;
                    }
                }
                g_home_guard_ms = mono_ms() + 180;
                g_home_last_activity_ms = now;
                continue;
            }
            if ((g_abs_tap_ready || g_tap_pending) && !g_abs_active) {
                int tx = g_abs_tap_ready ? g_abs_tap_x : g_tap_x;
                int ty = g_abs_tap_ready ? g_abs_tap_y : g_tap_y;
                g_abs_tap_ready = 0;
                g_tap_pending = 0;
                if (now >= g_home_guard_ms) home_handle_tap(tx, ty);
                continue;
            }
            if (input_event || key_input || g_sim_wake) {
                g_home_last_activity_ms = now;
                g_sim_wake = 0;
                if (key_input && (key_code == 114 || key_code == 115)) {
                    if (g_home_volume_cache < 0)
                        g_home_volume_cache = home_volume_read();
                    int cur = g_home_volume_cache >= 0 ? g_home_volume_cache : 20;
                    int nv = cur + ((key_code == 115) ? 2 : -2);
                    if (nv < 0) nv = 0;
                    if (nv > 40) nv = 40;
                    if (nv != cur && home_volume_write(nv) != 0) {
                        home_set_msg("音量调节失败");
                        log_msg("home volume key=%d failed (cur=%d want=%d)", key_code, cur, nv);
                    } else {
                        g_home_volume_cache = nv;
                        int pv = (nv * 100 + 20) / 40;
                        char vm[48];
                        snprintf(vm, sizeof(vm), "音量 %d%%", pv);
                        home_set_msg(vm);
                        log_msg("home volume key=%d -> %d (%d%%)", key_code, nv, pv);
                    }
                } else if (key_input && key_code == GOODIX_KEY_WAKE) {
                    g_boot_quiet_until_ms = 0;
                    log_msg("home wake key=%d -> trigger assistant wake (keep HOME until sair active)", key_code);
                    touch_wakeup_trigger();
                } else if (key_input) {
                    log_msg("home key=%d ignored", key_code);
                }
                continue;
            }
            if (g_home_msg[0] && now >= g_home_msg_until_ms) {
                g_home_msg[0] = '\0';
                g_home_msg_until_ms = 0;
                render_home_ui();
            }
            if (g_weather_update_pending) {
                g_weather_update_pending = 0;
                render_home_ui();
            }
            if (now - g_home_last_tick_ms >= 200) {
                g_home_last_tick_ms = now;
                time_t tt = time(NULL);
                time_t local = (time_t)((long long)tt + (long long)g_cfg.utc_offset * 3600);
                struct tm tmv;
                gmtime_r(&local, &tmv);
                int minute = tmv.tm_hour * 60 + tmv.tm_min;
                int second = tmv.tm_sec;
                int dateKey = (tmv.tm_mon + 1) * 100 + tmv.tm_mday;
                int charging = 0;
                int pct = read_battery_pct(&charging);
                int wifi = read_wifi_connected();
                int was_low = g_pwr_low, was_critical = g_pwr_critical;
                g_pwr_charging = charging;
                g_pwr_pct = pct;
                int ps = g_cfg.power_save && !charging && pct > 0;
                g_pwr_low = (ps && pct <= g_cfg.power_save_pct) ? 1 : 0;
                g_pwr_critical = (ps && pct <= POWER_CRITICAL_PCT) ? 1 : 0;
                int low_power_now = g_pwr_low || g_pwr_critical;
                if (g_pwr_low != was_low || g_pwr_critical != was_critical) {
                    int eb = power_effective_bright(g_saved_brightness > 0 ? g_saved_brightness : read_file_int(BL_BRIGHTNESS, 400));
                    write_sysfs_int(BL_BRIGHTNESS, eb);
                    log_msg("home power state changed: pct=%d charging=%d low=%d critical=%d bright=%d",
                            pct, charging, g_pwr_low, g_pwr_critical, eb);
                }
                int secChanged = !low_power_now && second != g_home_render_sec;
                int need_full = (minute != g_home_render_min ||
                                 dateKey != g_home_render_date ||
                                 pct != g_home_render_pct || wifi != g_home_render_wifi ||
                                 charging != g_home_render_charging);
                if (!need_full && charging && now - g_home_charge_anim_ms >= 250) {
                    g_home_charge_anim_ms = now;
                    need_full = 1;
                }
                if (need_full) {
                    g_home_render_min = minute;
                    g_home_render_sec = second;
                    g_home_render_date = dateKey;
                    g_home_render_pct = pct;
                    g_home_render_wifi = wifi;
                    g_home_render_charging = charging;
                    render_home_ui();
                } else if (secChanged) {
                    g_home_render_sec = second;
                    render_home_time_only();
                } else {
                    g_home_render_sec = second;
                }
            }
            if (g_cfg.enabled && g_sair_idle && !sair_active &&
                now - g_home_last_activity_ms >= (uint64_t)g_cfg.idle_sec * 1000ull) {
                int r = enter_clock("home-idle");
                if (r == 0) { g_home_last_activity_ms = mono_ms(); load_config(); continue; }
            }
            {
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS) {
                    log_msg("home watchdog guard -> SCREEN_OFF");
                    leave_clock(1, 1, "home-guard");
                    load_config();
                    continue;
                }
            }
            wait_for_events(100);
        } else if (g_state == ST_MESSAGE) {
            if (g_tap_pending) {
                g_tap_pending = 0;
                leave_clock(0, 0, "message-tap");
                load_config();
                continue;
            }
            if (input_event || key_input || sair_active || g_sim_wake) {
                if (input_event)
                    log_msg("message dismiss input event (x=%d y=%d)", g_touch_x, g_touch_y);
                const char *why = key_input ? "input" : (sair_active ? "voice" : "signal");
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                leave_clock(0, 0, why);
                load_config();
                continue;
            }
            if (now - g_message_start_ms > 30000) {
                leave_clock(0, 0, "message-timeout");
                load_config();
                continue;
            }
            {
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS) {
                    leave_clock(1, 1, "message-guard");
                    load_config();
                    continue;
                }
            }
            wait_for_events(100);
        } else if (g_state == ST_ALARM) {
            /* 闹钟/计时界面保持常亮，任何外部息屏（如语音休眠）都恢复背光 */
            if (read_file_int(BL_POWER, 0) != 0) {
                log_msg("alarm: keep screen on (restore backlight)");
                set_backlight_on();
            }
            if (g_alarm_hide_request) {
                g_alarm_hide_request = 0;
                g_alarm_resume_pending = 0;
                g_alarm_return_due_ms = 0;
                leave_alarm_screen("alarm-hide");
                load_config();
                continue;
            }
            if (g_alarm_swipe_dir) {
                int sw = g_alarm_swipe_dir;
                g_alarm_swipe_dir = 0;
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                if (sw < 0) {
                    log_msg("alarm swipe right -> back");
                    leave_alarm_screen("alarm-swipe");
                    load_config();
                    continue;
                }
                continue;
            }
            if ((g_abs_tap_ready || g_tap_pending) && !g_abs_active) {
                int tx = g_abs_tap_ready ? g_abs_tap_x : g_tap_x;
                int ty = g_abs_tap_ready ? g_abs_tap_y : g_tap_y;
                g_abs_tap_ready = 0;
                g_tap_pending = 0;
                int ringing = (access("/tmp/alarm_ringing", F_OK) == 0);
                if (!ringing && g_pomo_state == 0 &&
                    tx >= ALARM_BTN_MINUS_X && tx < ALARM_BTN_MINUS_X + ALARM_BTN_MINUS_W &&
                    ty >= ALARM_BTN_MINUS_Y && ty < ALARM_BTN_MINUS_Y + ALARM_BTN_MINUS_H) {
                    g_alarm_minutes -= 5;
                    if (g_alarm_minutes < 0) g_alarm_minutes = 0;
                    g_alarm_touch_guard_ms = mono_ms() + 450;
                    g_alarm_ui_ms = 0;
                    render_alarm_ui();
                    log_msg("alarm touch: minutes -5 -> %d", g_alarm_minutes);
                    continue;
                }
                if (!ringing && g_pomo_state == 0 &&
                    tx >= ALARM_BTN_PLUS_X && tx < ALARM_BTN_PLUS_X + ALARM_BTN_PLUS_W &&
                    ty >= ALARM_BTN_PLUS_Y && ty < ALARM_BTN_PLUS_Y + ALARM_BTN_PLUS_H) {
                    g_alarm_minutes += 5;
                    if (g_alarm_minutes > 120) g_alarm_minutes = 120;
                    g_alarm_touch_guard_ms = mono_ms() + 450;
                    g_alarm_ui_ms = 0;
                    render_alarm_ui();
                    log_msg("alarm touch: minutes +5 -> %d", g_alarm_minutes);
                    continue;
                }
                if (!ringing &&
                    tx >= ALARM_BTN_START_X && tx < ALARM_BTN_START_X + ALARM_BTN_START_W &&
                    ty >= ALARM_BTN_START_Y && ty < ALARM_BTN_START_Y + ALARM_BTN_START_H) {
                    if (g_pomo_state == 2) {
                        alarm_local_post("/api/plugin/alarm/pomo/resume");
                        g_pomo_state = 1;
                        log_msg("alarm touch: resume timer");
                    } else if (g_pomo_state == 0) {
                        char jb[48];
                        snprintf(jb, sizeof(jb), "{\"minutes\":%d}", g_alarm_minutes);
                        alarm_local_post_body("/api/plugin/alarm/pomo/start", jb);
                        g_pomo_state = 1;
                        g_pomo_mode = (g_alarm_minutes > 0) ? 0 : 1;
                        log_msg("alarm touch: start %s %dmin", g_pomo_mode ? "countup" : "countdown", g_alarm_minutes);
                    } else {
                        log_msg("alarm touch: timer already running, ignore start");
                    }
                    usleep(320000);
                    g_alarm_touch_guard_ms = mono_ms() + 450;
                    g_alarm_ui_ms = 0;
                    render_alarm_ui();
                    continue;
                }
                if (!ringing &&
                    tx >= ALARM_BTN_RESET_X && tx < ALARM_BTN_RESET_X + ALARM_BTN_RESET_W &&
                    ty >= ALARM_BTN_RESET_Y && ty < ALARM_BTN_RESET_Y + ALARM_BTN_RESET_H) {
                    if (g_pomo_state == 1) {
                        alarm_local_post("/api/plugin/alarm/pomo/pause");
                        g_pomo_state = 2;
                        log_msg("alarm touch: pause timer");
                    } else {
                        alarm_local_post("/api/plugin/alarm/pomo/reset");
                        g_pomo_state = 0;
                        log_msg("alarm touch: reset timer");
                    }
                    usleep(320000);
                    g_alarm_touch_guard_ms = mono_ms() + 450;
                    g_alarm_ui_ms = 0;
                    render_alarm_ui();
                    continue;
                }
                if (!ringing) {
                    int del_handled = 0;
                    for (int ri = 0; ri < g_alarm_row_count; ri++) {
                        int ry = 154 + ri * 46;
                        if (g_alarm_row_ids[ri] > 0 &&
                            tx >= 698 && tx < 754 && ty >= ry + 2 && ty < ry + 42) {
                            char jb[48];
                            snprintf(jb, sizeof(jb), "{\"id\":%d}", g_alarm_row_ids[ri]);
                            alarm_local_post_body("/api/plugin/alarm/delete", jb);
                            log_msg("alarm touch: delete id=%d", g_alarm_row_ids[ri]);
                            g_alarm_row_ids[ri] = 0;
                            del_handled = 1;
                            usleep(250000);
                            g_alarm_touch_guard_ms = mono_ms() + 450;
                            g_alarm_ui_ms = 0;
                            render_alarm_ui();
                            break;
                        }
                    }
                    if (del_handled) continue;
                    if (ty >= 0 && ty <= 80) {
                        log_msg("alarm exit by top bar (x=%d y=%d)", tx, ty);
                        leave_alarm_screen("alarm-exit");
                        load_config();
                        continue;
                    }
                    /* 闹钟/番茄页仅顶部栏退出，空白处点击不再误退出 */
                    g_alarm_touch_guard_ms = mono_ms() + 250;
                    log_msg("alarm touch ignored outside top bar (x=%d y=%d)", tx, ty);
                    continue;
                }
                if (ringing) {
                    int dfd = open("/tmp/alarm_dismiss", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (dfd >= 0) close(dfd);
                }
                log_msg("alarm dismiss (tap x=%d y=%d ring=%d)", tx, ty, ringing);
                leave_alarm_screen("alarm-dismiss");
                load_config();
                continue;
            }
            if (input_event && !key_input && !sair_active && !g_sim_wake && now < g_alarm_touch_guard_ms) {
                /* 触摸按钮时手指抬起产生的 input_event 不应退出闹钟界面 */
                g_abs_tap_armed = 0;
                wait_for_events(30);
                continue;
            }
            if (sair_active) {
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                g_sim_wake = 0;
                g_abs_tap_armed = 0;
                int was_ring = (access("/tmp/alarm_ringing", F_OK) == 0);
                if (was_ring) {
                    int dfd = open("/tmp/alarm_dismiss", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (dfd >= 0) close(dfd);
                }
                g_alarm_resume_pending = 1;
                g_alarm_return_due_ms = 0;
                g_alarm_from_screen_off = 0;
                log_msg("alarm paused for voice (%s), return after session", was_ring ? "ring" : "timer");
                leave_clock_to_voice_wake("alarm-voice");
                load_config();
                continue;
            }
            if (input_event || key_input || g_sim_wake) {
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                g_sim_wake = 0;
                g_alarm_resume_pending = 0;
                g_alarm_return_due_ms = 0;
                int was_ring = (access("/tmp/alarm_ringing", F_OK) == 0);
                if (!was_ring && input_event && !key_input && !g_sim_wake) {
                    if (g_touch_y >= 0 && g_touch_y <= 80) {
                        log_msg("alarm exit by top bar input (x=%d y=%d)", g_touch_x, g_touch_y);
                        leave_alarm_screen("alarm-exit");
                        load_config();
                        continue;
                    }
                    log_msg("alarm input ignored outside top bar (x=%d y=%d)", g_touch_x, g_touch_y);
                    g_abs_tap_armed = 0;
                    wait_for_events(30);
                    continue;
                }
                if (was_ring) {
                    int dfd = open("/tmp/alarm_dismiss", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (dfd >= 0) close(dfd);
                }
                const char *why = (input_event || key_input) ? "input" : "tap";
                log_msg("alarm dismiss (%s, ring=%d)", why, was_ring);
                leave_alarm_screen("alarm-dismiss");
                load_config();
                continue;
            }
            if (now - g_alarm_ui_ms >= 500) {
                g_alarm_ui_ms = now;
                render_alarm_ui();
            }
            {
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS) {
                    leave_clock(1, 1, "alarm-guard");
                    load_config();
                    continue;
                }
            }
            wait_for_events(100);
        } else if (g_state == ST_RADIO) {
            if (g_radio_dimmed) {
                /* 息屏后台播放：电台不停止，触摸/按键仅点亮屏幕回到收音机界面 */
                if (input_event || key_input || g_abs_tap_ready || g_tap_pending) {
                    g_radio_dimmed = 0;
                    g_radio_last_activity_ms = now;
                    g_radio_touch_guard_ms = now + 350;
                    g_tap_pending = 0;
                    g_abs_tap_ready = 0;
                    g_abs_tap_armed = 0;
                    g_abs_active = 0;
                    g_sim_wake = 0;
                    g_radio_ui_ms = 0;
                    set_backlight_on();
                    set_key_backlight(1);
                    log_msg("radio screen on (background playback continues)");
                    continue;
                }
                if (!sair_active && read_file_int(BL_POWER, 0) == 0) {
                    g_radio_dimmed = 0;
                    g_radio_last_activity_ms = now;
                    g_radio_ui_ms = 0;
                    set_key_backlight(1);
                    continue;
                }
                if (!sair_active) {
                    wait_for_events(200);
                    continue;
                }
                /* 语音唤醒：退出后台收音机并进入原厂对话界面 */
                g_radio_dimmed = 0;
                g_radio_last_activity_ms = now;
            }
            if (read_file_int(BL_POWER, 0) != 0) {
                log_msg("radio external screen off -> background playback continues");
                g_radio_dimmed = 1;
                g_radio_last_activity_ms = now;
                set_key_backlight(0);
                wait_for_events(200);
                continue;
            }
            if (input_event || key_input || g_abs_tap_ready || g_tap_pending || g_radio_swipe_dir ||
                g_abs_active || g_radio_drag_active || g_radio_inertia_active)
                g_radio_last_activity_ms = now;
            /* 2026-12-29: radio / player screens stay on; only manual exit or leaving the screen turns off */
            /* 右侧电台列表：跟手拖动 + 松手惯性滚动 */
            if (g_abs_active) {
                g_radio_inertia_active = 0;
                if (!g_radio_drag_init) {
                    g_radio_drag_init = 1;
                    g_radio_drag_start_x = g_touch_start_x;
                    g_radio_drag_start_y = g_touch_start_y;
                    g_radio_drag_start_scroll = g_radio_scroll_px;
                    g_radio_drag_last_y = g_touch_y;
                    g_radio_drag_last_ms = now;
                    g_radio_drag_active = 0;
                    g_radio_drag_candidate = (g_touch_start_x >= 420 && g_touch_start_x < 760 &&
                                              g_touch_start_y >= RADIO_LIST_TOP &&
                                              g_touch_start_y < RADIO_LIST_TOP + RADIO_LIST_H &&
                                              radio_page_max_scroll_px(g_radio_page) > 0);
                    g_radio_velocity = 0;
                }
                if (g_radio_drag_candidate) {
                    int dy = g_touch_y - g_radio_drag_start_y;
                    int dx = g_touch_x - g_radio_drag_start_x;
                    if (!g_radio_drag_active) {
                        if (abs(dy) >= 8 && abs(dy) >= abs(dx)) {
                            g_radio_drag_active = 1;
                            g_abs_tap_ready = 0;
                            g_tap_pending = 0;
                            g_abs_fired = 1;
                            g_radio_drag_last_y = g_touch_y;
                            g_radio_drag_last_ms = now;
                            log_msg("radio drag start y=%d scroll_px=%d", g_touch_y, g_radio_scroll_px);
                        } else if (abs(dx) >= 10 && abs(dx) > abs(dy)) {
                            g_radio_drag_candidate = 0;
                        }
                    }
                    if (g_radio_drag_active) {
                        int maxp = radio_page_max_scroll_px(g_radio_page);
                        int ns = g_radio_drag_start_scroll - dy;
                        if (ns < 0) ns = 0;
                        if (ns > maxp) ns = maxp;
                        if (ns != g_radio_scroll_px) {
                            g_radio_scroll_px = ns;
                            render_radio_list_direct();
                        }
                        uint64_t dt = now - g_radio_drag_last_ms;
                        int ddy = g_touch_y - g_radio_drag_last_y;
                        if (dt >= 4 && dt <= 150) {
                            int v = (int)((long long)ddy * 1000 / (long long)dt);
                            g_radio_velocity = (g_radio_velocity * 2 - v) / 3;
                            g_radio_drag_last_y = g_touch_y;
                            g_radio_drag_last_ms = now;
                        }
                        wait_for_events(12);
                        continue;
                    }
                }
                wait_for_events(12);
                continue;
            } else if (g_radio_drag_init) {
                int was_drag = g_radio_drag_active;
                g_radio_drag_init = 0;
                g_radio_drag_active = 0;
                g_radio_drag_candidate = 0;
                if (was_drag) {
                    g_abs_tap_ready = 0;
                    g_tap_pending = 0;
                    if (g_radio_velocity > 2400) g_radio_velocity = 2400;
                    if (g_radio_velocity < -2400) g_radio_velocity = -2400;
                    log_msg("radio drag end px=%d vel=%d", g_radio_scroll_px, g_radio_velocity);
                    if (abs(g_radio_velocity) >= 100) {
                        g_radio_inertia_active = 1;
                        g_radio_inertia_last_ms = now;
                        wait_for_events(12);
                        continue;
                    }
                }
            }
            if (g_radio_inertia_active) {
                if (!g_abs_active) {
                    uint64_t dt = now - g_radio_inertia_last_ms;
                    if (dt > 0) {
                        if (dt > 50) dt = 50;
                        g_radio_inertia_last_ms = now;
                        int maxp = radio_page_max_scroll_px(g_radio_page);
                        int delta = (int)((long long)g_radio_velocity * (long long)dt / 1000);
                        if (delta == 0 && g_radio_velocity != 0) delta = g_radio_velocity > 0 ? 1 : -1;
                        int ns = g_radio_scroll_px + delta;
                        if (ns <= 0) {
                            ns = 0;
                            g_radio_velocity = 0;
                        } else if (ns >= maxp) {
                            ns = maxp;
                            g_radio_velocity = 0;
                        } else {
                            int dec = (int)(2400 * dt / 1000);
                            if (dec < 1) dec = 1;
                            if (g_radio_velocity > 0) { g_radio_velocity -= dec; if (g_radio_velocity < 0) g_radio_velocity = 0; }
                            else if (g_radio_velocity < 0) { g_radio_velocity += dec; if (g_radio_velocity > 0) g_radio_velocity = 0; }
                        }
                        if (abs(g_radio_velocity) < 35) g_radio_velocity = 0;
                        if (ns != g_radio_scroll_px) {
                            g_radio_scroll_px = ns;
                            render_radio_list_direct();
                        }
                    }
                }
                if (g_radio_velocity == 0) {
                    g_radio_inertia_active = 0;
                    log_msg("radio scroll settle px=%d", g_radio_scroll_px);
                } else {
                    wait_for_events(12);
                    continue;
                }
            }
            if (g_radio_swipe_dir) {
                int sw = g_radio_swipe_dir;
                int from_list = g_radio_swipe_from_list;
                int is_vert = g_radio_swipe_vert;
                g_radio_swipe_dir = 0;
                g_radio_swipe_from_list = 0;
                g_radio_swipe_vert = 0;
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                if (from_list) {
                    if (is_vert) {
                        log_msg("radio swipe vert fling -> %s", sw > 0 ? "down" : "up");
                        radio_start_fling(sw > 0 ? 1 : -1);
                    } else {
                        log_msg("radio swipe horiz -> %s page", sw > 0 ? "next" : "prev");
                        radio_set_page(g_radio_page + (sw > 0 ? 1 : -1));
                    }
                    continue;
                }
                log_msg("radio swipe right -> back");
                leave_radio_screen("radio-swipe");
                load_config();
                continue;
            }
            if ((g_abs_tap_ready || g_tap_pending) && !g_abs_active) {
                int tx = g_abs_tap_ready ? g_abs_tap_x : g_tap_x;
                int ty = g_abs_tap_ready ? g_abs_tap_y : g_tap_y;
                g_abs_tap_ready = 0;
                g_tap_pending = 0;
                g_sim_wake = 0;
                if (now < g_radio_touch_guard_ms) {
                    log_msg("radio touch ignored by guard (x=%d y=%d)", tx, ty);
                    continue;
                }
                if (tx >= RADIO_BTN_FAVLIST_X && tx < RADIO_BTN_FAVLIST_X + RADIO_BTN_FAVLIST_W &&
                    ty >= RADIO_BTN_FAVLIST_Y && ty < RADIO_BTN_FAVLIST_Y + RADIO_BTN_FAVLIST_H) {
                    if (g_radio_page == RADIO_FAV_PAGE) {
                        log_msg("radio top shortcut -> category page of current station");
                        radio_set_page(radio_station_category_page(g_radio_sel));
                    } else {
                        log_msg("radio top shortcut -> favorites page");
                        radio_set_page(RADIO_FAV_PAGE);
                    }
                    g_radio_touch_guard_ms = mono_ms() + 250;
                    continue;
                }
                if (ty >= 0 && ty <= 80) {
                    log_msg("radio exit by top bar (x=%d y=%d)", tx, ty);
                    leave_radio_screen("radio-exit");
                    load_config();
                    continue;
                }
                if (tx >= 420 && tx < 760 && ty >= RADIO_LIST_TOP && ty < RADIO_LIST_TOP + RADIO_LIST_H) {
                    int col = -1;
                    if (tx >= 420 && tx < 584) col = 0;
                    else if (tx >= 596 && tx < 760) col = 1;
                    int rel_y = ty - RADIO_LIST_TOP + g_radio_scroll_px;
                    int row = rel_y / RADIO_ROW_H;
                    int within = rel_y % RADIO_ROW_H;
                    int hit = -1;
                    if (col >= 0 && row >= 0 && within < RADIO_PANEL_H) {
                        int slot = row * 2 + col;
                        hit = radio_page_station(g_radio_page, slot);
                    }
                    if (hit >= 0) {
                        if (hit == g_radio_sel && g_radio_phase == 2) {
                            log_msg("radio tap current station=%d ignored (already playing)", hit);
                        } else if (g_radio_phase == 1 && hit != g_radio_sel) {
                            /* ????????????????? smart_player */
                            log_msg("radio tap station=%d ignored while connecting", hit);
                            snprintf(g_radio_msg, sizeof(g_radio_msg), "????????");
                            g_radio_msg_until_ms = mono_ms() + 1400;
                            g_radio_ui_ms = 0;
                            render_radio_ui();
                        } else {
                            log_msg("radio tap station=%d", hit);
                            radio_station_play(hit);
                        }
                        g_radio_touch_guard_ms = mono_ms() + 250;
                        continue;
                    }
                }
                if (tx >= RADIO_BTN_PREV_X && tx < RADIO_BTN_PREV_X + RADIO_BTN_PREV_W &&
                    ty >= RADIO_BTN_PREV_Y && ty < RADIO_BTN_PREV_Y + RADIO_BTN_PREV_H) {
                    log_msg("radio touch prev station");
                    radio_step_station(-1);
                    g_radio_touch_guard_ms = mono_ms() + 250;
                    continue;
                }
                if (tx >= RADIO_BTN_NEXT_X && tx < RADIO_BTN_NEXT_X + RADIO_BTN_NEXT_W &&
                    ty >= RADIO_BTN_NEXT_Y && ty < RADIO_BTN_NEXT_Y + RADIO_BTN_NEXT_H) {
                    log_msg("radio touch next station");
                    radio_step_station(1);
                    g_radio_touch_guard_ms = mono_ms() + 250;
                    continue;
                }
                if (tx >= RADIO_BTN_PLAY_X && tx < RADIO_BTN_PLAY_X + RADIO_BTN_PLAY_W &&
                    ty >= RADIO_BTN_PLAY_Y && ty < RADIO_BTN_PLAY_Y + RADIO_BTN_PLAY_H) {
                    log_msg("radio touch play/pause phase=%d", g_radio_phase);
                    radio_toggle_play();
                    g_radio_touch_guard_ms = mono_ms() + 250;
                    continue;
                }
                if (tx >= RADIO_BTN_FAVBTN_X && tx < RADIO_BTN_FAVBTN_X + RADIO_BTN_FAVBTN_W &&
                    ty >= RADIO_BTN_FAVBTN_Y && ty < RADIO_BTN_FAVBTN_Y + RADIO_BTN_FAVBTN_H) {
                    log_msg("radio touch favorite station=%d (%s)", g_radio_sel, g_radio_stations[g_radio_sel].name);
                    radio_toggle_favorite(g_radio_sel);
                    g_radio_touch_guard_ms = mono_ms() + 250;
                    continue;
                }
                log_msg("radio touch ignored (x=%d y=%d)", tx, ty);
                g_radio_touch_guard_ms = mono_ms() + 200;
                continue;
            }
            if (g_abs_tap_armed && g_touch_abs_ms && now - g_touch_abs_ms >= 120)
                g_abs_tap_armed = 0;
            if (sair_active) {
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                g_sim_wake = 0;
                g_abs_tap_armed = 0;
                log_msg("radio paused for voice -> stop playback, show wiki");
                radio_stop_if_active("radio-voice");
                g_radio_from_screen_off = 0;
                g_radio_from_home = 0;
                g_radio_from_clock = 0;
                g_radio_swipe_dir = 0;
                g_radio_swipe_from_list = 0;
                g_radio_swipe_vert = 0;
                leave_clock_to_voice_wake("radio-voice");
                load_config();
                continue;
            }
            if (key_input) {
                if (key_code == 114 || key_code == 115) {
                    if (g_home_volume_cache < 0)
                        g_home_volume_cache = home_volume_read();
                    int cur = g_home_volume_cache >= 0 ? g_home_volume_cache : 20;
                    int nv = cur + ((key_code == 115) ? 2 : -2);
                    if (nv < 0) nv = 0;
                    if (nv > 40) nv = 40;
                    if (nv != cur && home_volume_write(nv) != 0) {
                        snprintf(g_radio_msg, sizeof(g_radio_msg), "音量调节失败");
                        log_msg("radio volume key=%d failed (cur=%d want=%d)", key_code, cur, nv);
                    } else {
                        g_home_volume_cache = nv;
                        int pv = (nv * 100 + 20) / 40;
                        g_radio_vol_hud_pct = pv;
                        g_radio_vol_hud_until_ms = mono_ms() + 1600;
                        render_radio_dial_anim_only();
                        g_radio_anim_ms = mono_ms();
                        log_msg("radio volume key=%d -> %d (%d%%)", key_code, nv, pv);
                    }
                    continue;
                }
                log_msg("radio exit by key=%d", key_code);
                leave_radio_screen("radio-key");
                load_config();
                continue;
            }
            g_sim_wake = 0;
            if (g_radio_active && now >= g_radio_poll_ms) {
                g_radio_poll_ms = now + 500;
                radio_poll_status();
            }
            if (g_radio_msg[0] && now >= g_radio_msg_until_ms) {
                g_radio_msg[0] = '\0';
                g_radio_msg_until_ms = 0;
                g_radio_ui_ms = 0;
            }
            if (g_radio_vol_hud_until_ms && now >= g_radio_vol_hud_until_ms) {
                g_radio_vol_hud_until_ms = 0;
                g_radio_vol_hud_pct = -1;
                render_radio_dial_anim_only();
                g_radio_anim_ms = now;
            }
            if (now - g_radio_ui_ms >= 500) {
                g_radio_ui_ms = now;
                render_radio_ui();
            } else if ((g_radio_phase == 1 || g_radio_phase == 2) && now - g_radio_anim_ms >= 110) {
                g_radio_anim_ms = now;
                render_radio_dial_anim_only();
            }
            /* 停播状态（未播放/暂停/失败）空闲 30 秒后回时钟，再按时钟流程自动息屏 */
            if (g_radio_phase == 1 || g_radio_phase == 2) {
                g_radio_stop_since_ms = 0;
                if (g_radio_phase == 2 && media_play_sleep_enabled()) {
                    int idle_sec = g_cfg.idle_sec > 0 ? g_cfg.idle_sec : 30;
                    if (now - g_radio_last_activity_ms >= (uint64_t)idle_sec * 1000ull) {
                        log_msg("radio idle %ds playing -> screen off (playback continues)", idle_sec);
                        g_radio_dimmed = 1;
                        g_radio_last_activity_ms = now;
                        g_radio_ui_ms = 0;
                        set_backlight_off();
                        wait_for_events(200);
                        continue;
                    }
                }
            } else {
                if (g_radio_stop_since_ms == 0) g_radio_stop_since_ms = now;
                uint64_t ref = g_radio_last_activity_ms > g_radio_stop_since_ms ? g_radio_last_activity_ms : g_radio_stop_since_ms;
                int idle_sec = g_cfg.idle_sec > 0 ? g_cfg.idle_sec : 30;
                if (now - ref >= (uint64_t)idle_sec * 1000ull) {
                    log_msg("radio idle %ds in stopped state -> CLOCK", idle_sec);
                    g_radio_from_screen_off = 0;
                    g_radio_from_home = 0;
                    g_radio_from_clock = 1;
                    g_radio_stop_since_ms = 0;
                    leave_radio_screen("radio-idle");
                    load_config();
                    continue;
                }
            }
            {
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS) {
                    radio_stop_if_active("radio-guard");
                    leave_clock(1, 1, "radio-guard");
                    load_config();
                    continue;
                }
            }
            wait_for_events(100);
        } else if (g_state == ST_MUSIC) {
            if (g_music_dimmed) {
                /* 息屏后台播放：音乐继续，触摸/按键只点亮屏幕回到音乐界面 */
                if (input_event || key_input || g_abs_tap_ready || g_tap_pending) {
                    g_music_dimmed = 0;
                    g_music_last_activity_ms = now;
                    g_music_touch_guard_ms = now + 350;
                    g_tap_pending = 0;
                    g_abs_tap_ready = 0;
                    g_abs_tap_armed = 0;
                    g_abs_active = 0;
                    g_sim_wake = 0;
                    g_music_ui_ms = 0;
                    set_backlight_on();
                    set_key_backlight(1);
                    log_msg("music screen on (background playback continues)");
                    continue;
                }
                if (!sair_active && read_file_int(BL_POWER, 0) == 0) {
                    g_music_dimmed = 0;
                    g_music_last_activity_ms = now;
                    g_music_ui_ms = 0;
                    set_key_backlight(1);
                    continue;
                }
                if (!sair_active) {
                    if (now >= g_music_poll_ms) {
                        g_music_poll_ms = now + 600;
                        music_poll_status();
                    }
                    wait_for_events(200);
                    continue;
                }
                g_music_dimmed = 0;
                g_music_last_activity_ms = now;
            }
            if (read_file_int(BL_POWER, 0) != 0) {
                log_msg("music external screen off -> background playback continues");
                g_music_dimmed = 1;
                g_music_last_activity_ms = now;
                set_key_backlight(0);
                wait_for_events(200);
                continue;
            }
            if (input_event || key_input || g_abs_tap_ready || g_tap_pending || g_music_swipe_back ||
                g_abs_active || g_music_drag_active || g_music_inertia_active)
                g_music_last_activity_ms = now;
            /* 2026-12-29: radio / player screens stay on; only manual exit or leaving the screen turns off */
            /* 播放列表：跟手拖动 + 松手惯性滚动（手机式滑动，不再分页） */
            if (g_abs_active) {
                g_music_inertia_active = 0;
                if (!g_music_drag_init) {
                    g_music_drag_init = 1;
                    g_music_drag_start_x = g_touch_start_x;
                    g_music_drag_start_y = g_touch_start_y;
                    g_music_drag_start_scroll = g_music_scroll_px;
                    g_music_drag_last_y = g_touch_y;
                    g_music_drag_last_ms = now;
                    g_music_drag_active = 0;
                    g_music_drag_candidate = (g_music_view == 1 &&
                        g_touch_start_x >= 40 && g_touch_start_x < 760 &&
                        g_touch_start_y >= MUSIC_LIST_Y &&
                        g_touch_start_y < MUSIC_LIST_Y + MUSIC_LIST_VIEW_H &&
                        music_list_max_scroll() > 0);
                    g_music_velocity = 0;
                }
                if (g_music_drag_candidate) {
                    int dy = g_touch_y - g_music_drag_start_y;
                    int dx = g_touch_x - g_music_drag_start_x;
                    if (!g_music_drag_active) {
                        if (abs(dy) >= 8 && abs(dy) >= abs(dx)) {
                            g_music_drag_active = 1;
                            g_abs_tap_ready = 0;
                            g_tap_pending = 0;
                            g_abs_fired = 1;
                            g_music_drag_last_y = g_touch_y;
                            g_music_drag_last_ms = now;
                            log_msg("music drag start y=%d scroll_px=%d", g_touch_y, g_music_scroll_px);
                        } else if (abs(dx) >= 10 && abs(dx) > abs(dy)) {
                            g_music_drag_candidate = 0;
                        }
                    }
                    if (g_music_drag_active) {
                        int maxp = music_list_max_scroll();
                        int ns = g_music_drag_start_scroll - dy;
                        if (ns < 0) ns = 0;
                        if (ns > maxp) ns = maxp;
                        if (ns != g_music_scroll_px) {
                            g_music_scroll_px = ns;
                            render_music_list_direct();
                        }
                        uint64_t dt = now - g_music_drag_last_ms;
                        int ddy = g_touch_y - g_music_drag_last_y;
                        if (dt >= 4 && dt <= 150) {
                            int v = (int)((long long)ddy * 1000 / (long long)dt);
                            g_music_velocity = (g_music_velocity * 2 - v) / 3;
                            g_music_drag_last_y = g_touch_y;
                            g_music_drag_last_ms = now;
                        }
                        wait_for_events(12);
                        continue;
                    }
                }
                wait_for_events(12);
                continue;
            } else if (g_music_drag_init) {
                int was_drag = g_music_drag_active;
                g_music_drag_init = 0;
                g_music_drag_active = 0;
                g_music_drag_candidate = 0;
                if (was_drag) {
                    g_abs_tap_ready = 0;
                    g_tap_pending = 0;
                    if (g_music_velocity > 2400) g_music_velocity = 2400;
                    if (g_music_velocity < -2400) g_music_velocity = -2400;
                    log_msg("music drag end px=%d vel=%d", g_music_scroll_px, g_music_velocity);
                    if (abs(g_music_velocity) >= 100) {
                        g_music_inertia_active = 1;
                        g_music_inertia_last_ms = now;
                        wait_for_events(12);
                        continue;
                    }
                }
            }
            if (g_music_inertia_active) {
                if (!g_abs_active) {
                    uint64_t dt = now - g_music_inertia_last_ms;
                    if (dt > 0) {
                        if (dt > 50) dt = 50;
                        g_music_inertia_last_ms = now;
                        int maxp = music_list_max_scroll();
                        int delta = (int)((long long)g_music_velocity * (long long)dt / 1000);
                        if (delta == 0 && g_music_velocity != 0) delta = g_music_velocity > 0 ? 1 : -1;
                        int ns = g_music_scroll_px + delta;
                        if (ns <= 0) {
                            ns = 0;
                            g_music_velocity = 0;
                        } else if (ns >= maxp) {
                            ns = maxp;
                            g_music_velocity = 0;
                        } else {
                            int dec = (int)(2400 * dt / 1000);
                            if (dec < 1) dec = 1;
                            if (g_music_velocity > 0) { g_music_velocity -= dec; if (g_music_velocity < 0) g_music_velocity = 0; }
                            else if (g_music_velocity < 0) { g_music_velocity += dec; if (g_music_velocity > 0) g_music_velocity = 0; }
                        }
                        if (abs(g_music_velocity) < 35) g_music_velocity = 0;
                        if (ns != g_music_scroll_px) {
                            g_music_scroll_px = ns;
                            render_music_list_direct();
                        }
                    }
                }
                if (g_music_velocity == 0) {
                    g_music_inertia_active = 0;
                    g_music_ui_ms = now;
                    log_msg("music scroll settle px=%d", g_music_scroll_px);
                } else {
                    wait_for_events(12);
                    continue;
                }
            }
            if (g_music_swipe_back) {
                g_music_swipe_back = 0;
                leave_music_screen("music-swipe");
                load_config();
                continue;
            }
            if ((g_abs_tap_ready || g_tap_pending) && !g_abs_active) {
                int tx = g_abs_tap_ready ? g_abs_tap_x : g_tap_x;
                int ty = g_abs_tap_ready ? g_abs_tap_y : g_tap_y;
                g_abs_tap_ready = 0;
                g_tap_pending = 0;
                g_sim_wake = 0;
                music_touch_tap(tx, ty);
                continue;
            }
            if (g_abs_tap_armed && g_touch_abs_ms && now - g_touch_abs_ms >= 120)
                g_abs_tap_armed = 0;
            if (sair_active) {
                g_tap_pending = 0;
                g_abs_tap_ready = 0;
                g_sim_wake = 0;
                g_abs_tap_armed = 0;
                log_msg("music paused for voice -> stop playback, show wiki");
                music_stop_playback("music-voice");
                g_music_from_screen_off = 0;
                g_music_from_home = 0;
                g_music_from_clock = 0;
                g_music_swipe_back = 0;
                leave_clock_to_voice_wake("music-voice");
                load_config();
                continue;
            }
            if (key_input) {
                if (key_code == 114 || key_code == 115) {
                    if (g_home_volume_cache < 0)
                        g_home_volume_cache = home_volume_read();
                    int cur = g_home_volume_cache >= 0 ? g_home_volume_cache : 20;
                    int nv = cur + ((key_code == 115) ? 2 : -2);
                    if (nv < 0) nv = 0;
                    if (nv > 40) nv = 40;
                    if (nv != cur && home_volume_write(nv) != 0) {
                        snprintf(g_music_msg, sizeof(g_music_msg), "音量调节失败");
                        g_music_msg_until_ms = now + 1800;
                    } else {
                        g_home_volume_cache = nv;
                        int pv = (nv * 100 + 20) / 40;
                        g_music_vol_hud_pct = pv;
                        g_music_vol_hud_until_ms = now + 1600;
                        g_music_ui_ms = 0;
                        log_msg("music volume key=%d -> %d (%d%%)", key_code, nv, pv);
                    }
                    continue;
                }
                log_msg("music exit by key=%d", key_code);
                leave_music_screen("music-key");
                load_config();
                continue;
            }
            g_sim_wake = 0;
            if (now >= g_music_poll_ms) {
                g_music_poll_ms = now + 350;
                music_poll_status();
            }
            if (g_music_msg[0] && now >= g_music_msg_until_ms) {
                g_music_msg[0] = '\0';
                g_music_msg_until_ms = 0;
                g_music_ui_ms = 0;
            }
            if (g_music_vol_hud_until_ms && now >= g_music_vol_hud_until_ms) {
                g_music_vol_hud_until_ms = 0;
                g_music_vol_hud_pct = -1;
                g_music_ui_ms = 0;
            }
            if (g_music_ui_ms == 0 || now - g_music_ui_ms >= 500) {
                g_music_ui_ms = now;
                render_music_ui();
            } else if (g_music_view == 0 && (g_music_playing || g_music_paused) &&
                       now - g_music_anim_ms >= 130) {
                g_music_anim_ms = now;
                music_compose_anim_frame(now);
            }
            /* 停播状态（未播放/暂停）空闲 30 秒后回时钟，再按时钟流程自动息屏 */
            if (g_music_playing) {
                g_music_stop_since_ms = 0;
                if (media_play_sleep_enabled()) {
                    int idle_sec = g_cfg.idle_sec > 0 ? g_cfg.idle_sec : 30;
                    if (now - g_music_last_activity_ms >= (uint64_t)idle_sec * 1000ull) {
                        log_msg("music idle %ds playing -> screen off (playback continues)", idle_sec);
                        g_music_dimmed = 1;
                        g_music_last_activity_ms = now;
                        g_music_ui_ms = 0;
                        set_backlight_off();
                        wait_for_events(200);
                        continue;
                    }
                }
            } else {
                if (g_music_stop_since_ms == 0) g_music_stop_since_ms = now;
                uint64_t ref = g_music_last_activity_ms > g_music_stop_since_ms ? g_music_last_activity_ms : g_music_stop_since_ms;
                int idle_sec = g_cfg.idle_sec > 0 ? g_cfg.idle_sec : 30;
                if (now - ref >= (uint64_t)idle_sec * 1000ull) {
                    log_msg("music idle %ds in stopped state -> CLOCK", idle_sec);
                    g_music_from_screen_off = 0;
                    g_music_from_home = 0;
                    g_music_from_clock = 1;
                    g_music_stop_since_ms = 0;
                    leave_music_screen("music-idle");
                    load_config();
                    continue;
                }
            }
            {
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS) {
                    music_stop_playback("music-guard");
                    leave_clock(1, 1, "music-guard");
                    load_config();
                    continue;
                }
            }
            wait_for_events(80);
        } else if (g_state == ST_CHAT) {
            if (!g_chat_kb && now >= g_chat_next_fetch_ms) {
                int ok = 0;
                if (!g_cfg.chat_url[0]) {
                    snprintf(g_chat_error, sizeof(g_chat_error), "未配置聊天服务地址");
                    g_chat_status[0] = '\0';
                } else {
                    g_chat_status[0] = '\0';
                    ok = (chat_fetch_messages() == 0);
                }
                g_chat_need_fetch = 0;
                g_chat_next_fetch_ms = now + (ok ? 3000 : 5000);
                render_chat_ui();
                continue;
            }
            if (g_abs_tap_ready) {
                int tx = g_abs_tap_x, ty = g_abs_tap_y;
                g_abs_tap_ready = 0;
                if (now - g_chat_last_tap_ms > 80) {
                    g_chat_last_tap_ms = now;
                    log_msg("chat touch x=%d y=%d", tx, ty);
                    chat_handle_tap(tx, ty);
                }
                continue;
            }
            if (g_tap_pending) {
                g_tap_pending = 0;
                if (now - g_chat_last_tap_ms > 80) {
                    g_chat_last_tap_ms = now;
                    log_msg("chat touch fallback x=%d y=%d", g_tap_x, g_tap_y);
                    chat_handle_tap(g_tap_x, g_tap_y);
                }
                continue;
            }
            if (g_abs_tap_armed && g_touch_abs_ms && now - g_touch_abs_ms >= 120)
                g_abs_tap_armed = 0;
            if (key_input) {
                if (g_chat_kb) {
                    g_chat_kb = 0;
                    render_chat_ui();
                } else {
                    leave_clock(0, 0, "chat-key");
                    load_config();
                }
                continue;
            }
            if (sair_voice_confirmed(now, sair_active) || g_sim_wake) {
                const char *why = sair_active ? "voice" : "signal";
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                leave_clock_to_voice_wake(why);
                load_config();
                continue;
            }
            {
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS) {
                    leave_clock(1, 1, "chat-guard");
                    load_config();
                    continue;
                }
            }
            wait_for_events(60);
        } else if (g_state == ST_SETTINGS) {
            if (g_abs_tap_ready) {
                int tx = g_abs_tap_x, ty = g_abs_tap_y;
                g_abs_tap_ready = 0;
                if (now - g_last_settings_tap_ms > 100) {
                    g_last_settings_tap_ms = now;
                    log_msg("settings touch x=%d y=%d", tx, ty);
                    settings_handle_tap(tx, ty);
                }
                continue;
            }
            if (g_tap_pending) {
                g_tap_pending = 0;
                if (now - g_last_settings_tap_ms > 100) {
                    g_last_settings_tap_ms = now;
                    log_msg("settings touch fallback x=%d y=%d", g_tap_x, g_tap_y);
                    settings_handle_tap(g_tap_x, g_tap_y);
                }
                continue;
            }
            if (sair_voice_confirmed(now, sair_active) || g_sim_wake) {
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                leave_clock_to_voice_wake("voice-in-settings");
                load_config();
                continue;
            }
            if (g_abs_tap_armed && g_touch_abs_ms && now - g_touch_abs_ms >= 120) {
                g_abs_tap_armed = 0;
            }
            if (key_input) {
                if (key_code == GOODIX_KEY_HOME) {
                    if (g_settings_sel == SET_BTN_CANCEL) {
                        settings_finish(0);
                        continue;
                    }
                    if (g_settings_sel == SET_BTN_SAVE) {
                        settings_finish(1);
                        continue;
                    }
                    g_settings_sel = (g_settings_sel + 1) % SET_ITEM_COUNT;
                    g_settings_last_touch_ms = now;
                    log_msg("settings HOME select=%d", g_settings_sel);
                    render_settings_ui();
                    continue;
                }
                if (key_code == 114 || key_code == 115) {
                    if (g_settings_sel < SET_ROW_COUNT)
                        settings_adjust(g_settings_sel, key_code == 115 ? 1 : -1);
                    g_settings_last_touch_ms = now;
                    log_msg("settings key=%d row=%d dir=%d", key_code, g_settings_sel, key_code == 115 ? 1 : -1);
                    render_settings_ui();
                    continue;
                }
                log_msg("settings BACK key=%d -> save", key_code);
                settings_finish(1);
                continue;
            }
            if (now - g_settings_last_touch_ms > 60000) {
                log_msg("settings timeout, auto save");
                settings_finish(1);
                continue;
            }
            {
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS + 2000) {
                    log_msg("settings watchdog guard, auto save");
                    settings_finish(1);
                    continue;
                }
            }
            wait_for_events(50);
        } else if (g_state == ST_CALC) {
            calc_tts_tick();
            if (g_calc_swipe_back) {
                g_calc_swipe_back = 0;
                calc_leave("swipe-back");
                load_config();
                continue;
            }
            if (g_abs_tap_ready) {
                int tx = g_abs_tap_x, ty = g_abs_tap_y;
                g_abs_tap_ready = 0;
                if (now - g_last_calc_tap_ms > 80) {
                    log_msg("calc touch x=%d y=%d", tx, ty);
                    calc_handle_tap(tx, ty);
                }
                continue;
            }
            if (g_tap_pending) {
                g_tap_pending = 0;
                if (now - g_last_calc_tap_ms > 80) {
                    log_msg("calc touch fallback x=%d y=%d", g_tap_x, g_tap_y);
                    calc_handle_tap(g_tap_x, g_tap_y);
                }
                continue;
            }
            if (g_abs_tap_armed && g_touch_abs_ms && now - g_touch_abs_ms >= 120)
                g_abs_tap_armed = 0;
            if (sair_voice_confirmed(now, sair_active) || g_sim_wake) {
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                leave_clock_to_voice_wake("voice-in-calc");
                load_config();
                continue;
            }
            if (key_input) {
                if (key_code == 114 || key_code == 115)
                    continue;
                log_msg("calc exit by key=%d", key_code);
                calc_leave("key");
                load_config();
                continue;
            }
            {
                int64_t wd = launcher_watchdog_remaining_ms(g_launcher_pid, "launcher");
                if (wd >= 0 && wd < WD_EXIT_MS + 2000) {
                    calc_leave("calculator-guard");
                    load_config();
                    continue;
                }
            }
            wait_for_events(50);
        } else { /* ST_SCREEN_OFF */
            int manual_wake = (input_event || key_input || g_tap_pending || g_abs_tap_ready);
            if (!g_sleep_active && !manual_wake && maybe_enter_music_for_voice_song(now)) continue;
            if (g_sleep_active) {
                if (!manual_wake) {
                    g_tap_pending = 0;
                    g_abs_tap_ready = 0;
                    g_abs_tap_armed = 0;
                    g_abs_active = 0;
                    g_abs_fired = 0;
                    g_sim_wake = 0;
                    wait_for_events(5000);
                    continue;
                }
                log_msg("sleep mode: manual wake (input=%d key=%d tap=%d)", input_event, key_input, g_tap_pending);
                sleep_mode_leave("manual-wake");
            }
            /* ?????????? display_ctrl????????? xclock ???
             * SCREEN_OFF ???? screen-off ???? NORMAL??????/??/??
             * ????????????????? */
            if (!g_sleep_active && now - g_last_off_bl_check_ms >= 500) {
                g_last_off_bl_check_ms = now;
                if (read_file_int(BL_POWER, 1) == 0) {
                    log_msg("screen-off: backlight turned on externally -> NORMAL (keep launcher UI)");
                    wake_from_external_backlight();
                    load_config();
                    continue;
                }
            }
            if (g_web_show_request) {
                if (g_cfg.enabled && g_sair_idle && !sair_active) {
                    int r = enter_clock("web-preview");
                    if (r == 0) {
                        g_web_show_request = 0;
                        load_config();
                        continue;
                    }
                    if (r == -2) {
                        wake_from_screen_off("web-preview");
                        g_wake_to_clock = 1;
                        g_wake_to_clock_retry = 0;
                        load_config();
                        continue;
                    }
                }
                g_web_show_request = 0;
                wake_from_screen_off("web-preview");
                load_config();
                continue;
            }
            if (input_event || key_input || g_tap_pending || sair_active || g_sim_wake) {
                int user_input = (input_event || key_input || g_tap_pending);
                const char *why = input_event ? "input" : (key_input ? "input" : (sair_active ? "voice" : "signal"));
                g_sim_wake = 0;
                g_voice_end_ms = 0;
                g_tap_pending = 0;
                g_abs_tap_armed = 0;
                g_abs_tap_ready = 0;
                if (key_code == GOODIX_KEY_WAKE && user_input && !sair_active) {
                    /* 唤醒键统一走助手语音唤醒通道：不提前注入按键，由 sair
                     * display_ctrl 在 launcher 就绪后亮屏并拉起 AI 场景/字幕框，
                     * 与语音唤醒路径一致，避免按键转发丢失或字幕框不显示。 */
                    log_msg("screen-off wake key=%d -> assistant wake", key_code);
                    grab_inputs(0);
                    int dummy = 0;
                    drain_inputs(&dummy);
                    touch_wakeup_trigger();
                    g_screen_off_since_ms = 0;
                    continue;
                }
                if (user_input && !sair_active && g_cfg.enabled && g_sair_idle) {
                    int r = enter_clock("screen-wake");
                    if (r == 0) {
                        load_config();
                        continue;
                    }
                    if (r == -2) {
                        wake_from_screen_off("screen-wake");
                        g_wake_to_clock = 1;
                        g_wake_to_clock_retry = 0;
                        load_config();
                        continue;
                    }
                }
                wake_from_screen_off(why);
                load_config();
                continue;
            }
            wait_for_events(g_sleep_active ? 5000 : 100);
        }
    }

    log_msg("xclock stopping");
    cleanup_on_exit();
    if (lockfd >= 0) { flock(lockfd, LOCK_UN); close(lockfd); }
    return 0;
}
