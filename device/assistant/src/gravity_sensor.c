/**
 * @file gravity_sensor.c
 * @brief 重力感应（加速度计）与小智语音联动
 *
 * 设备 /dev/input/event1 为 accelerometer（Name="accelerometer"），
 * EV_ABS 上报 ABS_X/ABS_Y/ABS_Z，单位约 mg（静止约 1000）。
 * 采用阻塞 read()：静止时驱动不产生事件、不周期性唤醒 CPU；只有明显晃动
 * 才收到事件。检测到摇晃（合加速度明显偏离重力）后写
 * /tmp/xiaozhi_wakeup_trigger，由主循环走既有唤醒链路：
 *   - Idle：唤醒小智进入语音对话
 *   - Speaking：打断当前回复
 *   - 唱歌播放中：先停歌再进入对话
 * 配置 /var/upgrade/gravity.conf（均可选）：
 *   ENABLE=1           0=只上报数据/计数，不触发语音唤醒
 *   SHAKE_THRESHOLD=600  合加速度相对 1000mg 的偏离阈值
 *   COOLDOWN_MS=2000   两次触发最小间隔
 */
#include "gravity_sensor.h"
#include "plog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <sys/time.h>
#include <sys/prctl.h>
#include <pthread.h>
#include <linux/input.h>

static volatile int g_run = 0;
static volatile int g_valid = 0;
static volatile int g_x = 0, g_y = 0, g_z = 0, g_mag = 0;
static volatile unsigned int g_shake_count = 0;
static volatile unsigned int g_last_shake_ms = 0;
static volatile int g_enable = 1;
static volatile int g_threshold = 600;
static volatile int g_cooldown_ms = 2000;

static unsigned int grav_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned int)((unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull);
}

static int grav_conf_int(const char *key, int def)
{
    FILE *f = fopen("/var/upgrade/gravity.conf", "r");
    if (!f) return def;
    char line[128], pat[48];
    snprintf(pat, sizeof(pat), "%s=", key);
    int val = def;
    while (fgets(line, sizeof(line), f))
    {
        if (strncmp(line, pat, strlen(pat)) != 0) continue;
        char *p = line + strlen(pat);
        while (*p == ' ' || *p == '\t') p++;
        val = atoi(p);
        break;
    }
    fclose(f);
    return val;
}

static void grav_load_conf(void)
{
    g_enable = grav_conf_int("ENABLE", 1) ? 1 : 0;
    int th = grav_conf_int("SHAKE_THRESHOLD", 600);
    if (th < 250) th = 250;
    if (th > 2000) th = 2000;
    g_threshold = th;
    int cd = grav_conf_int("COOLDOWN_MS", 2000);
    if (cd < 500) cd = 500;
    if (cd > 10000) cd = 10000;
    g_cooldown_ms = cd;
}

/* 从 /proc/bus/input/devices 找 accelerometer 的 eventN 节点 */
static int grav_find_event(char *out, int osz)
{
    FILE *f = fopen("/proc/bus/input/devices", "r");
    if (!f) return -1;
    char line[256];
    int in_accel = 0, got = 0;
    char path[64] = "";
    while (fgets(line, sizeof(line), f))
    {
        if (line[0] == '\n' || line[0] == '\r')
        {
            if (in_accel && path[0]) break;
            in_accel = 0;
            path[0] = '\0';
            continue;
        }
        if (strstr(line, "Name=\"accelerometer\""))
            in_accel = 1;
        else if (in_accel && strstr(line, "Handlers="))
        {
            char *p = strstr(line, "event");
            if (p)
            {
                int n = atoi(p + 5);
                if (n >= 0 && n < 32)
                    snprintf(path, sizeof(path), "/dev/input/event%d", n);
            }
        }
    }
    if (in_accel && path[0]) got = 1;
    fclose(f);
    if (!got) return -1;
    snprintf(out, (size_t)osz, "%s", path);
    return 0;
}

static int grav_read_sysfs(int *x, int *y, int *z)
{
    /* 兼容直接读取 sysfs 当前三轴（静止时 driver 可能不推 evdev 事件） */
    FILE *f = fopen("/sys/class/input/event1/device/axis_data", "r");
    if (!f) f = fopen("/sys/class/input/input1/axis_data", "r");
    if (!f) return -1;
    char buf[96] = "";
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    int a = 0, b = 0, c = 0;
    if (sscanf(buf, "x=%d;y=%d;z=%d", &a, &b, &c) != 3)
        return -1;
    if (x) *x = a;
    if (y) *y = b;
    if (z) *z = c;
    return 0;
}

static int grav_magnitude(int x, int y, int z)
{
    double v = sqrt((double)x * x + (double)y * y + (double)z * z);
    return (int)(v + 0.5);
}

static void grav_update_state(int x, int y, int z)
{
    g_x = x;
    g_y = y;
    g_z = z;
    g_mag = grav_magnitude(x, y, z);
    g_valid = 1;
}

static void grav_write_trigger(void)
{
    int fd = open("/tmp/xiaozhi_wakeup_trigger", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        (void)write(fd, "1\n", 2);
        close(fd);
    }
}

static void *grav_thread_func(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "gravity_sensor");
    grav_load_conf();
    int fd = -1;
    int x = 0, y = 0, z = 0;
    int sysfs_ok = 0;
    unsigned int last_try_ms = 0;
    int logged_missing = 0;

    while (g_run)
    {
        if (fd < 0)
        {
            char path[64] = "/dev/input/event1";
            if (grav_find_event(path, sizeof(path)) != 0)
                snprintf(path, sizeof(path), "/dev/input/event1");
            fd = open(path, O_RDONLY);
            if (fd < 0)
            {
                if (!logged_missing)
                {
                    PLOG_W("GRAV", "加速度计节点 %s 打开失败(errno=%d)，稍后重试", path, errno);
                    logged_missing = 1;
                }
                sleep(2);
                continue;
            }
            PLOG_I("GRAV", "已打开加速度计 %s", path);
            if (grav_read_sysfs(&x, &y, &z) == 0)
            {
                sysfs_ok = 1;
                grav_update_state(x, y, z);
            }
            else
            {
                PLOG_W("GRAV", "读取初始重力值失败，等待首组事件");
            }
        }

        /* 阻塞读：静止时驱动不产生事件，几乎零 CPU 唤醒；有效事件到来时处理 */
        struct input_event ev;
        int n = read(fd, &ev, sizeof(ev));
        if (n < 0)
        {
            if (errno == EINTR) continue;
            if (!g_run) break;
            PLOG_W("GRAV", "读取事件失败(errno=%d)，重开设备", errno);
            close(fd);
            fd = -1;
            sleep(1);
            continue;
        }
        if (n != (int)sizeof(ev))
            continue;

        if (ev.type == EV_ABS)
        {
            if (ev.code == ABS_X) x = ev.value;
            else if (ev.code == ABS_Y) y = ev.value;
            else if (ev.code == ABS_Z) z = ev.value;
            continue;
        }
        if (ev.type == EV_SYN && ev.code == SYN_REPORT)
        {
            /* 某些情况下只靠事件即可拿到三轴；若从未拿到 sysfs 初始值，
             * 等三轴都收到一次再判定（用 valid 标志避免把 0 当重力） */
            if (!sysfs_ok && x == 0 && y == 0 && z == 0)
                continue;
            grav_update_state(x, y, z);
            int mag = g_mag;
            int dev = mag - 1000;
            if (dev < 0) dev = -dev;
            if (dev >= g_threshold)
            {
                static unsigned int last_high_ms = 0;
                static int high_cnt = 0;
                static unsigned int last_trig_ms = 0;
                unsigned int now = grav_now_ms();
                if (last_high_ms && now - last_high_ms <= 450)
                    high_cnt++;
                else
                    high_cnt = 1;
                last_high_ms = now;
                if ((high_cnt >= 2 || dev >= g_threshold * 2) && g_enable)
                {
                    if (last_trig_ms == 0 || now - last_trig_ms >= (unsigned int)g_cooldown_ms)
                    {
                        last_trig_ms = now;
                        g_last_shake_ms = now;
                        g_shake_count++;
                        high_cnt = 0;
                        PLOG_I("GRAV", "检测到摇晃 mag=%d dev=%d count=%u -> 触发小智语音", mag, dev, g_shake_count);
                        grav_write_trigger();
                    }
                }
            }
            /* 静止较久后允许低频刷新一次 sysfs（仅在尚未收到事件基准值时） */
            (void)last_try_ms;
        }
    }
    if (fd >= 0) close(fd);
    return NULL;
}

int gravity_sensor_start(void)
{
    if (g_run)
        return 0;
    g_run = 1;
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 24 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&tid, &attr, grav_thread_func, NULL);
    pthread_attr_destroy(&attr);
    if (r != 0)
    {
        g_run = 0;
        PLOG_W("GRAV", "创建重力感应线程失败: %d", r);
        return -1;
    }
    return 0;
}

int gravity_sensor_get(int *x, int *y, int *z, int *magnitude,
                       unsigned int *shake_count, int *last_shake_age_ms)
{
    if (!g_valid)
        return 0;
    if (x) *x = g_x;
    if (y) *y = g_y;
    if (z) *z = g_z;
    if (magnitude) *magnitude = g_mag;
    if (shake_count) *shake_count = g_shake_count;
    if (last_shake_age_ms)
    {
        unsigned int last = g_last_shake_ms;
        if (last == 0)
            *last_shake_age_ms = -1;
        else
        {
            unsigned int now = grav_now_ms();
            *last_shake_age_ms = now >= last ? (int)(now - last) : 0;
        }
    }
    return 1;
}
