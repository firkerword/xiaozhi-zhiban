/**
 * @file xwplug_battery.c
 * @brief 电池监控插件（《09 方案》B6, 自 sair 外移）
 *
 * 职责(自 main.c charge_log/battery_guard 迁入, 逻辑同源):
 * - charge_log: 60s 采样 电压/电流/查表容量/状态 -> /var/upgrade/charge_log.csv
 *   (>2MB 轮转 .old), 供 PC 端 ∫I·dt 积分定容
 * - 伪低电守卫: 30s 检查, 换电池后查表 cap<=15% 但真实电压>=3.4V 且未充电
 *   时写 /tmp/.fake_low_power 标记(配合 poweroff 守卫脚本拦截误关机)
 * - poweroff 守卫脚本: 启动幂等安装 /var/upgrade/poweroff(PATH 优先级拦截)
 * - 低电自护关机: 2026-08-30 实测原生低电链不触发(查表 cap 38->0 跳变,
 *   深放至 3.12V 硬断电)。连续 2 轮(60s) 电压<=3.35V 且未充电 -> 写
 *   /tmp/sair_cmd.json 走 sair 优雅关机链; 150s 后仍未关机则兜底
 *   system("poweroff")。留痕 /var/upgrade/lowbattery.log
 *
 * 端点: GET /status -> 当前电池采样(兼作网关健康探测)
 */

#include "xwplug_common.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

#define BATT_SYS "/sys/class/power_supply/battery"
#define CHARGE_LOG_PATH "/var/upgrade/charge_log.csv"
#define CHARGE_LOG_MAX  (64 * 1024)
#define CHARGE_LOG_KEEP (32 * 1024)
#define FAKE_LOW_FLAG   "/tmp/.fake_low_power"
#define GUARD_VOLT_UV   3400000
#define GUARD_LOW_CAP   15
#define LOWBAT_VOLT_UV  3350000
#define LOWBAT_LOG      "/var/upgrade/lowbattery.log"
#define SAIR_CMD_PATH   "/tmp/sair_cmd.json"
#define EST_FULL_MAH    2864  /* 实测等效满容(2026-08-30 定容) */
#define PROMPT_BIN      "/var/upgrade/batt_prompt"
#define REMINDER_LOG    "/var/upgrade/battery_reminder.log"
#define REMINDER_LOW_CAP 20      /* 放电且电量 <=20% 提醒充电 */
#define REMINDER_LOW_VOLT_UV 3550000 /* 放电且电压 <=3.55V 提醒充电 */
#define REMINDER_LOW_COOLDOWN_SEC (10 * 60) /* 持续低电每 10 分钟提醒一次 */

static int node_int(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char buf[32] = {0};
    int n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    return atoi(buf);
}

static int node_str(const char *path, char *buf, int size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = read(fd, buf, size - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    return 0;
}

/* ---- charge_log (原 main.c charge_log_tick) ---- */

static void charge_log_once(void)
{
    int volt = node_int(BATT_SYS "/voltage_now");
    int cur = node_int(BATT_SYS "/current_now");
    int cap = node_int(BATT_SYS "/capacity");
    char status[32] = {0};
    node_str(BATT_SYS "/status", status, sizeof(status));
    if (volt < 0 && cur < 0) return; /* 节点全缺失则不记 */

    struct stat st;
    if (stat(CHARGE_LOG_PATH, &st) == 0 && st.st_size > CHARGE_LOG_MAX) {
        /* 仅保留尾部 32KB（按行对齐），不再累积 .old，防止长期占满设备空间 */
        int in = open(CHARGE_LOG_PATH, O_RDONLY);
        if (in >= 0) {
            off_t skip = st.st_size > CHARGE_LOG_KEEP ? st.st_size - CHARGE_LOG_KEEP : 0;
            if (lseek(in, skip, SEEK_SET) >= 0) {
                char *buf = (char *)malloc(CHARGE_LOG_KEEP + 1);
                if (buf) {
                    int rn = (int)read(in, buf, CHARGE_LOG_KEEP);
                    if (rn > 0) {
                        int start = 0;
                        while (start < rn && buf[start] != '\n') start++;
                        if (start < rn) start++;
                        int out = open(CHARGE_LOG_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                        if (out >= 0) {
                            if (rn > start) (void)!write(out, buf + start, (size_t)(rn - start));
                            close(out);
                            rename(CHARGE_LOG_PATH ".tmp", CHARGE_LOG_PATH);
                        }
                    }
                    free(buf);
                }
            }
            close(in);
        }
        unlink(CHARGE_LOG_PATH ".old");
    }

    int fd = open(CHARGE_LOG_PATH, O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd < 0) return;
    char line[96];
    int len = snprintf(line, sizeof(line), "%ld,%d,%d,%d,%s\n",
                       (long)time(NULL), volt, cur, cap, status);
    if (len > 0) write(fd, line, len);
    close(fd);
}

/* ---- 伪低电守卫 (原 main.c battery_guard_tick) ---- */

static void battery_guard_once(int *last_flagged)
{
    int volt = node_int(BATT_SYS "/voltage_now");
    int cap = node_int(BATT_SYS "/capacity");
    if (volt < 0 || cap < 0) return;

    /* 充电中不标记(msg_server 低电监控仅放电时触发, 且充电期用户关机不应被误拦) */
    int usb_on = node_int("/sys/class/power_supply/atc260x-usb/online");
    int wall_on = node_int("/sys/class/power_supply/atc260x-wall/online");
    int charging = (usb_on > 0 || wall_on > 0);

    int flagged = (!charging && cap <= GUARD_LOW_CAP && volt >= GUARD_VOLT_UV);
    if (flagged != *last_flagged) {
        if (flagged) {
            int fd = open(FAKE_LOW_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) close(fd);
        } else {
            unlink(FAKE_LOW_FLAG);
        }
        *last_flagged = flagged;
    }
}

/* ---- 低电自护关机 ---- */

static void lowbattery_guard_once(int *low_streak, int *fired, int *fired_rounds)
{
    int volt = node_int(BATT_SYS "/voltage_now");
    if (volt < 0) return;

    int usb_on = node_int("/sys/class/power_supply/atc260x-usb/online");
    int wall_on = node_int("/sys/class/power_supply/atc260x-wall/online");
    if (usb_on > 0 || wall_on > 0) {
        *low_streak = 0; /* 充电即解除, 插线瞬间不关机 */
        return;
    }

    if (volt <= LOWBAT_VOLT_UV) (*low_streak)++; else *low_streak = 0;
    if (*low_streak < 2) return;

    if (!*fired) {
        *fired = 1;
        int cur = node_int(BATT_SYS "/current_now");
        int cap = node_int(BATT_SYS "/capacity");
        int fd = open(LOWBAT_LOG, O_WRONLY | O_APPEND | O_CREAT, 0644);
        if (fd >= 0) {
            char line[96];
            int len = snprintf(line, sizeof(line), "LOWBAT v=%d i=%d cap=%d -> sair poweroff\n", volt, cur, cap);
            if (len > 0) write(fd, line, len);
            close(fd);
        }
    }

    /* 命令不在位则补写(sair 读取后删除, panel 命令可能覆盖) */
    if (access(SAIR_CMD_PATH, F_OK) != 0) {
        int fd = open(SAIR_CMD_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            write(fd, "{\"cmd\":\"poweroff\"}", 19);
            close(fd);
        }
    }

    /* 5 轮(150s)后仍在运行 = sair 未执行(崩溃/丢命令), 兜底裸关机 */
    if (++*fired_rounds >= 5) {
        int fd = open(LOWBAT_LOG, O_WRONLY | O_APPEND | O_CREAT, 0644);
        if (fd >= 0) {
            write(fd, "FALLBACK poweroff (sair not responsive)\n", 40);
            close(fd);
        }
        system("poweroff");
        sleep(60); /* poweroff 生效前不再重复触发 */
        *fired_rounds = 0;
    }
}

/* ---- poweroff 守卫脚本 (原 main.c install_poweroff_guard) ---- */

static void install_poweroff_guard(void)
{
    const char *guard_path = "/var/upgrade/poweroff";

    int fd = open(guard_path, O_RDONLY);
    if (fd >= 0) {
        char head[64] = {0};
        int n = read(fd, head, sizeof(head) - 1);
        close(fd);
        if (n > 9 && strncmp(head, "#!/bin/sh", 9) == 0) return; /* 已安装 */
    }

    const char *guard =
        "#!/bin/sh\n"
        "# poweroff_guard: 伪低电关机拦截 (battery 插件自动安装, 删本文件即卸载)\n"
        "V=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)\n"
        "P=$(cat /proc/$PPID/comm 2>/dev/null)\n"
        "if [ \"$P\" = \"sh\" ] || [ \"$P\" = \"ash\" ]; then\n"
        "  GP=$(awk '{print $4}' /proc/$PPID/stat 2>/dev/null)\n"
        "  [ -n \"$GP\" ] && P=$(cat /proc/$GP/comm 2>/dev/null)\n"
        "fi\n"
        "if [ \"$V\" -ge 3400000 ] 2>/dev/null; then\n"
        "  if [ \"$P\" = \"msg_server\" ]; then\n"
        "    echo \"$(date '+%m-%d %H:%M:%S') BLOCK msg_server v=$V\" >> /var/upgrade/poweroff_guard.log\n"
        "    exit 0\n"
        "  fi\n"
        "  if [ \"$P\" = \"manager\" ] && [ -f /tmp/.fake_low_power ]; then\n"
        "    rm -f /tmp/.fake_low_power\n"
        "    echo \"$(date '+%m-%d %H:%M:%S') BLOCK manager-fakelow v=$V\" >> /var/upgrade/poweroff_guard.log\n"
        "    exit 0\n"
        "  fi\n"
        "fi\n"
        "exec /sbin/poweroff \"$@\"\n";

    fd = open(guard_path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0) return;
    int len = (int)strlen(guard);
    if (write(fd, guard, len) == len) chmod(guard_path, 0755);
    else unlink(guard_path);
    close(fd);
}

/* ---- 低电量 / 充满电语音提醒 ---- */

typedef struct {
    int low_streak;
    int full_streak;
    int full_notified;
    int last_low_ts;
} reminder_state_t;

static void reminder_log_line(const char *msg)
{
    int fd = open(REMINDER_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    char line[256];
    int len = snprintf(line, sizeof(line), "%ld %s\n", (long)time(NULL), msg);
    if (len > 0) write(fd, line, len);
    close(fd);
}

static void play_reminder(const char *kind)
{
    if (access(PROMPT_BIN, X_OK) != 0) {
        reminder_log_line("batt_prompt missing, skip");
        return;
    }
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t p2 = fork();
        if (p2 == 0) {
            int logfd = open(REMINDER_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (logfd >= 0) { dup2(logfd, 1); dup2(logfd, 2); close(logfd); }
            execl(PROMPT_BIN, "batt_prompt", kind, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    waitpid(pid, NULL, 0); /* 只回收第一层子进程，播放 helper 由 init 回收 */
}

static void reminder_state_init(reminder_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->full_notified = xwplug_conf_get("battery", "full_notified", 0);
    st->last_low_ts = xwplug_conf_get("battery", "last_low_ts", 0);
}

static void battery_reminder_once(reminder_state_t *st)
{
    int volt = node_int(BATT_SYS "/voltage_now");
    int cur = node_int(BATT_SYS "/current_now");
    int cap = node_int(BATT_SYS "/capacity");
    char status[32] = {0};
    node_str(BATT_SYS "/status", status, sizeof(status));
    int usb_on = node_int("/sys/class/power_supply/atc260x-usb/online");
    int wall_on = node_int("/sys/class/power_supply/atc260x-wall/online");
    int plugged = (usb_on > 0 || wall_on > 0);
    long now = (long)time(NULL);
    if (volt < 0 && cap < 0) return;

    /* 低电量提醒：未插电，电量 <=20% 或电压 <=3.55V，连续 2 个采样周期确认 */
    int low_cond = 0;
    if (!plugged) {
        if (cap >= 0 && cap <= REMINDER_LOW_CAP) low_cond = 1;
        if (volt > 0 && volt <= REMINDER_LOW_VOLT_UV) low_cond = 1;
    }
    if (low_cond) {
        if (st->low_streak < 2) st->low_streak++;
    } else {
        st->low_streak = 0;
    }
    if (plugged && st->last_low_ts != 0) {
        st->last_low_ts = 0;
        xwplug_conf_set("battery", "last_low_ts", 0);
    }
    if (st->low_streak >= 2) {
        if (st->last_low_ts == 0 || now - st->last_low_ts >= REMINDER_LOW_COOLDOWN_SEC) {
            char msg[160];
            snprintf(msg, sizeof(msg), "LOW v=%d i=%d cap=%d -> play low prompt", volt, cur, cap);
            reminder_log_line(msg);
            play_reminder("low");
            st->last_low_ts = (int)now;
            xwplug_conf_set("battery", "last_low_ts", (int)now);
            st->low_streak = 0;
        }
    }

    /* 充满提醒：插电且状态 Full 或 (100% 且电流接近 0)，连续 2 个周期确认；每轮充电只提醒一次 */
    int full_cond = 0;
    if (plugged) {
        int abs_cur = cur < 0 ? -cur : cur;
        if (strcasecmp(status, "Full") == 0) full_cond = 1;
        if (cap >= 100 && abs_cur <= 50000) full_cond = 1;
    }
    if (full_cond) {
        if (st->full_streak < 2) st->full_streak++;
    } else {
        st->full_streak = 0;
    }
    int full_prompt_enable = xwplug_conf_get("battery", "full_prompt_enable", 1);
    if (plugged && st->full_streak >= 2 && !st->full_notified && full_prompt_enable) {
        char msg[160];
        snprintf(msg, sizeof(msg), "FULL v=%d i=%d cap=%d status=%s -> play full prompt", volt, cur, cap, status);
        reminder_log_line(msg);
        play_reminder("full");
        st->full_notified = 1;
        xwplug_conf_set("battery", "full_notified", 1);
        st->full_streak = 0;
    }
    if (!plugged && st->full_notified) {
        st->full_notified = 0;
        xwplug_conf_set("battery", "full_notified", 0);
    } else if (plugged && !full_cond && cap > 0 && cap < 99 && st->full_notified) {
        st->full_notified = 0;
        xwplug_conf_set("battery", "full_notified", 0);
    }
}

/* ---- 后台采集子进程: 30s 循环, charge_log 每 2 轮写一次 ---- */

static void sampler_child(void)
{
    prctl(PR_SET_NAME, "xwplug-bat-c");
    /* 插件进程被网关重启/卸载时随之终止, 防采样进程泄漏
     * (2026-08-31 实测: 插件 reinstall 后旧子进程变孤儿继续跑, 双份 charge_log) */
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() == 1) _exit(0); /* fork 后父已死的竞态兜底 */
    int last_flagged = -1;
    int low_streak = 0, fired = 0, fired_rounds = 0;
    int cycle = 0;
    reminder_state_t rst;
    reminder_state_init(&rst);
    while (1) {
        battery_guard_once(&last_flagged);
        lowbattery_guard_once(&low_streak, &fired, &fired_rounds);
        battery_reminder_once(&rst);
        if (++cycle % 2 == 1) charge_log_once(); /* 60s 一点 */
        sleep(30);
    }
}

int plug_init(void)
{
    install_poweroff_guard();
    pid_t pid = fork();
    if (pid == 0) {
        sampler_child();
        _exit(0);
    }
    return 0;
}

/* ---- 端点 ---- */

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/config") == 0 && strcmp(req->method, "GET") == 0) {
        int full_en = xwplug_conf_get("battery", "full_prompt_enable", 1);
        snprintf(resp, resp_size, "{\"full_prompt_enable\":%d}", full_en);
        return 200;
    }
    if (strcmp(req->path, "/config") == 0 && strcmp(req->method, "POST") == 0) {
        int v = xwplug_json_int(req->body, "full_prompt_enable", -1);
        if (v != 0 && v != 1) {
            snprintf(resp, resp_size, "{\"error\":\"full_prompt_enable must be 0/1\"}");
            return 400;
        }
        xwplug_conf_set("battery", "full_prompt_enable", v);
        snprintf(resp, resp_size, "{\"ok\":true,\"full_prompt_enable\":%d}", v);
        return 200;
    }
    if (strcmp(req->path, "/status") == 0 && strcmp(req->method, "GET") == 0) {
        int volt = node_int(BATT_SYS "/voltage_now");
        int cur = node_int(BATT_SYS "/current_now");
        int cap = node_int(BATT_SYS "/capacity");
        char status[32] = {0};
        node_str(BATT_SYS "/status", status, sizeof(status));
        int usb_on = node_int("/sys/class/power_supply/atc260x-usb/online");
        int wall_on = node_int("/sys/class/power_supply/atc260x-wall/online");
        int charging = (usb_on > 0 || wall_on > 0);

        /* 预测(2026-08-31): 等效满容为实测校准值(2026-08-30 charge_log ∫I·dt
         * 定容 2864mAh, 平均放电 596mA); 剩余/充满时长按当前电流线性外推,
         * 电流过小(<50mA, 深度待机)时预测无意义置 -1 */
        int cur_ma = cur < 0 ? -cur / 1000 : cur / 1000;
        int est_remain_min = -1, est_charge_min = -1;
        if (cur_ma >= 50 && cap >= 0) {
            if (charging)
                est_charge_min = (100 - cap) * EST_FULL_MAH / 100 / cur_ma * 60;
            else
                est_remain_min = cap * EST_FULL_MAH / 100 / cur_ma * 60;
        }

        snprintf(resp, resp_size,
                 "{\"voltage_uv\":%d,\"current_ua\":%d,\"capacity\":%d,\"status\":\"%s\","
                 "\"charging\":%s,\"fake_low_flag\":%s,"
                 "\"est_full_mah\":%d,\"est_remain_min\":%d,\"est_charge_min\":%d}",
                 volt, cur, cap, status,
                 charging ? "true" : "false",
                 access(FAKE_LOW_FLAG, F_OK) == 0 ? "true" : "false",
                 EST_FULL_MAH, est_remain_min, est_charge_min);
        return 200;
    }
    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("battery")
