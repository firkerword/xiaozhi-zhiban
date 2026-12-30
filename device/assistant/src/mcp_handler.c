/**
 * @file mcp_handler.c
 * @brief MCP（Model Context Protocol）处理器实现
 *
 * 实现MCP协议的设备端处理，包括：
 * - 动态加载设备控制库（libmsg_server_api.so）
 * - MCP工具调用处理（获取设备状态、设置音量/亮度、重启/关机等）
 * - IoT指令处理
 * - JSON-RPC协议响应
 * - 系统信息读取（/proc文件系统）
 *
 * 注意：MCP协议中的 "xiaozhi-assistant" 是服务名标识，保留不改
 */

#include "mcp_handler.h"
#include "plog.h"
#include "xiaozhi_config.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <ctype.h>
#include <strings.h>
#include <time.h>
#include <poll.h>
#include <pthread.h>
#include <linux/input.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "platform_power.h"
#include "gravity_sensor.h"
#include "use_limit.h"
#include "display_ctrl.h"
#include "json_util.h"
#include "reverse/applib_api.h"   /* get_config/set_config/sync_config (libapconfig) */

/* 动态加载符号的宏，加载失败时输出警告日志 */
#define LOAD_SYM(h, name, type)                     \
    do                                              \
    {                                               \
        mcp->name = (type)dlsym(h, #name);          \
        if (!mcp->name)                             \
            PLOG_W("MCP", "符号未找到: %s", #name); \
    } while (0)

/**
 * @brief 初始化MCP处理器
 * @param mcp MCP处理器实例指针
 * @return 0成功，-1失败
 *
 * 动态加载libmsg_server_api.so库并解析所需的函数符号
 */
int mcp_handler_init(mcp_handler_t *mcp)
{
    if (!mcp)
        return -1;
    memset(mcp, 0, sizeof(*mcp));

    /* 动态加载设备控制库 */
    mcp->lib_handle = dlopen("libmsg_server_api.so", RTLD_NOW);
    if (!mcp->lib_handle)
    {
        PLOG_E("MCP", "加载 libmsg_server_api.so 失败: %s", dlerror());
        return -1;
    }

    /* 加载音频控制函数 */
    LOAD_SYM(mcp->lib_handle, sound_set_sys_volume, int (*)(int));
    LOAD_SYM(mcp->lib_handle, sound_get_sys_volume, int (*)(void));
    LOAD_SYM(mcp->lib_handle, sound_set_sys_mute, int (*)(int));
    LOAD_SYM(mcp->lib_handle, sound_is_sys_mute, int (*)(void));

    LOAD_SYM(mcp->lib_handle, power_get_charge_status, int (*)(int *));
    LOAD_SYM(mcp->lib_handle, power_get_battery_cap, int (*)(void));
    LOAD_SYM(mcp->lib_handle, power_get_battery_voltage, int (*)(void));

    /* 加载TTS播放函数 */
    LOAD_SYM(mcp->lib_handle, sound_tts_play, void (*)(int));

    PLOG_I("MCP", "初始化完成，已加载 libmsg_server_api.so");
    return 0;
}

/**
 * @brief 销毁MCP处理器，释放资源
 * @param mcp MCP处理器实例指针
 */
void mcp_handler_destroy(mcp_handler_t *mcp)
{
    if (!mcp)
        return;
    if (mcp->lib_handle)
    {
        dlclose(mcp->lib_handle);
        mcp->lib_handle = NULL;
    }
    PLOG_I("MCP", "已销毁");
}

/**
 * @brief 设置JSON消息发送回调
 * @param mcp MCP处理器实例指针
 * @param send_cb 发送回调函数
 * @param user_data 传递给回调的用户数据
 */
void mcp_handler_set_send_cb(mcp_handler_t *mcp, mcp_send_json_cb_t send_cb, void *user_data)
{
    if (!mcp)
        return;
    mcp->send_json = send_cb;
    mcp->user_data = user_data;
}

/**
 * @brief 发送MCP成功响应（文本做 JSON 转义，截断/超长时放弃发送，避免发出非法 JSON）
 */
static void send_mcp_response(mcp_handler_t *mcp, int64_t id, const char *text)
{
    if (!mcp || !mcp->send_json)
        return;

    char esc[1024];
    char json[1536];
    int er = json_escape_into(esc, sizeof(esc), text ? text : "");
    if (er < 0)
    {
        PLOG_W("MCP", "响应文本转义失败, 按空串发送");
        esc[0] = '\0';
    }
    else if (er == 1)
    {
        PLOG_W("MCP", "响应文本过长, 已安全截断");
    }
    int n = snprintf(json, sizeof(json),
                     "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"%s\"}]}}}",
                     (long long)id, esc);
    if (n < 0 || n >= (int)sizeof(json))
    {
        PLOG_E("MCP", "响应JSON构造失败/超长(%d>=%d), 放弃发送", n, (int)sizeof(json));
        return;
    }
    mcp->send_json(json, (size_t)n, mcp->user_data);
}

/**
 * @brief 发送MCP错误响应（消息做 JSON 转义，截断/超长时放弃发送）
 */
static void send_mcp_error(mcp_handler_t *mcp, int64_t id, int code, const char *message)
{
    if (!mcp || !mcp->send_json)
        return;

    char esc[1024];
    char json[1536];
    int er = json_escape_into(esc, sizeof(esc), message ? message : "");
    if (er < 0)
    {
        PLOG_W("MCP", "错误消息转义失败, 按空串发送");
        esc[0] = '\0';
    }
    else if (er == 1)
    {
        PLOG_W("MCP", "错误消息过长, 已安全截断");
    }
    int n = snprintf(json, sizeof(json),
                     "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":%d,\"message\":\"%s\"}}}",
                     (long long)id, code, esc);
    if (n < 0 || n >= (int)sizeof(json))
    {
        PLOG_E("MCP", "错误响应JSON构造失败/超长(%d>=%d), 放弃发送", n, (int)sizeof(json));
        return;
    }
    mcp->send_json(json, (size_t)n, mcp->user_data);
}

/**
 * @brief 从/proc文件中读取指定键的整数值
 * @param path /proc文件路径
 * @param key 要查找的键名
 * @return 找到的整数值，未找到返回-1
 */
static int read_proc_int(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256];
    int val = -1;
    while (fgets(line, sizeof(line), f))
    {
        if (strstr(line, key) == line)
        {
            char *p = line + strlen(key);
            while (*p == ' ' || *p == ':')
                p++;
            val = atoi(p);
            break;
        }
    }
    fclose(f);
    return val;
}

/* ======================= 系统音量(0-40, 对应 0-100%) =======================
 * 语音调音量统一走原生 sound 库并读回实际值，不再注入物理音量键：
 *  - 注入按键在桌面/音乐界面由 xclock 按 +2 处理，在语音界面由原厂服务按 +4 处理，
 *    步进不一致，而且工具返回值只是假设值，模型会反复调用直到卡住；
 *  - 音频服务重启后系统音量会回到 0，持久化到 clock/volume.conf 启动恢复。 */
#define SYS_VOLUME_MAX 40
#define SYS_VOLUME_CONF "/var/upgrade/clock/volume.conf"

static pthread_mutex_t g_sys_vol_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sys_vol_known = -1;

static int sys_volume_pct(int level)
{
    if (level < 0) return 0;
    if (level > SYS_VOLUME_MAX) level = SYS_VOLUME_MAX;
    return (level * 100 + SYS_VOLUME_MAX / 2) / SYS_VOLUME_MAX;
}

static void sys_volume_save_locked(int level)
{
    if (level < 0) return;
    if (level > SYS_VOLUME_MAX) level = SYS_VOLUME_MAX;
    FILE *f = fopen(SYS_VOLUME_CONF, "w");
    if (!f) return;
    fprintf(f, "%d\n", level);
    fclose(f);
}

static int sys_volume_read_locked(mcp_handler_t *mcp)
{
    if (!mcp || !mcp->sound_get_sys_volume) return -1;
    int v = mcp->sound_get_sys_volume();
    if (v < 0) return -1;
    if (v > SYS_VOLUME_MAX) v = SYS_VOLUME_MAX;
    return v;
}

int sys_volume_get(mcp_handler_t *mcp)
{
    pthread_mutex_lock(&g_sys_vol_mu);
    int v = sys_volume_read_locked(mcp);
    if (v >= 0) g_sys_vol_known = v;
    pthread_mutex_unlock(&g_sys_vol_mu);
    return v;
}

int sys_volume_set_level(mcp_handler_t *mcp, int level)
{
    if (level < 0) level = 0;
    if (level > SYS_VOLUME_MAX) level = SYS_VOLUME_MAX;
    pthread_mutex_lock(&g_sys_vol_mu);
    int ret = -1;
    if (mcp && mcp->sound_set_sys_volume)
        ret = mcp->sound_set_sys_volume(level);
    int actual = sys_volume_read_locked(mcp);
    if (actual < 0) actual = (ret == 0) ? level : g_sys_vol_known;
    if (actual >= 0 && actual != g_sys_vol_known)
    {
        g_sys_vol_known = actual;
        sys_volume_save_locked(actual);
    }
    pthread_mutex_unlock(&g_sys_vol_mu);
    PLOG_I("VOL", "set level %d -> actual=%d (%d%%) ret=%d", level, actual, sys_volume_pct(actual), ret);
    return actual;
}

int sys_volume_set_percent(mcp_handler_t *mcp, int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    int level = (percent * SYS_VOLUME_MAX + 50) / 100;
    return sys_volume_set_level(mcp, level);
}

void sys_volume_restore_saved(mcp_handler_t *mcp)
{
    if (!mcp || !mcp->sound_set_sys_volume) return;
    pthread_mutex_lock(&g_sys_vol_mu);
    int saved = -1;
    FILE *f = fopen(SYS_VOLUME_CONF, "r");
    if (f)
    {
        if (fscanf(f, "%d", &saved) != 1) saved = -1;
        fclose(f);
    }
    if (saved >= 0 && saved <= SYS_VOLUME_MAX)
    {
        mcp->sound_set_sys_volume(saved);
        int actual = sys_volume_read_locked(mcp);
        if (actual < 0) actual = saved;
        g_sys_vol_known = actual;
        PLOG_I("VOL", "restore saved volume=%d -> actual=%d (%d%%)", saved, actual, sys_volume_pct(actual));
    }
    else
    {
        int cur = sys_volume_read_locked(mcp);
        if (cur >= 0)
        {
            g_sys_vol_known = cur;
            sys_volume_save_locked(cur);
            PLOG_I("VOL", "no saved volume, init from native=%d (%d%%)", cur, sys_volume_pct(cur));
        }
    }
    pthread_mutex_unlock(&g_sys_vol_mu);
}

/* 主循环低频同步：物理音量键/原厂界面直接改原生音量时，把最新值落盘 */
void sys_volume_sync_tick(mcp_handler_t *mcp)
{
    if (!mcp || !mcp->sound_get_sys_volume) return;
    pthread_mutex_lock(&g_sys_vol_mu);
    int cur = sys_volume_read_locked(mcp);
    if (cur >= 0 && cur != g_sys_vol_known)
    {
        PLOG_I("VOL", "external volume change %d -> %d (%d%%), persist", g_sys_vol_known, cur, sys_volume_pct(cur));
        g_sys_vol_known = cur;
        sys_volume_save_locked(cur);
    }
    pthread_mutex_unlock(&g_sys_vol_mu);
}

static int sys_volume_step(mcp_handler_t *mcp, int delta, int *out_before, int *out_after)
{
    pthread_mutex_lock(&g_sys_vol_mu);
    int cur = sys_volume_read_locked(mcp);
    if (cur < 0)
    {
        pthread_mutex_unlock(&g_sys_vol_mu);
        return -1;
    }
    int want = cur + delta;
    if (want < 0) want = 0;
    if (want > SYS_VOLUME_MAX) want = SYS_VOLUME_MAX;
    int ret = -1;
    if (want != cur && mcp->sound_set_sys_volume)
        ret = mcp->sound_set_sys_volume(want);
    int actual = sys_volume_read_locked(mcp);
    if (actual < 0) actual = (ret == 0) ? want : cur;
    if (actual != g_sys_vol_known)
    {
        g_sys_vol_known = actual;
        sys_volume_save_locked(actual);
    }
    pthread_mutex_unlock(&g_sys_vol_mu);
    if (out_before) *out_before = cur;
    if (out_after) *out_after = actual;
    PLOG_I("VOL", "step %+d: %d -> %d (%d%% -> %d%%)", delta, cur, actual, sys_volume_pct(cur), sys_volume_pct(actual));
    return 0;
}

/* Local voice commands carried by 0x239 wake word. */
int mcp_handler_try_voice_command(mcp_handler_t *mcp, const char *word)
{
    if (!mcp || !word || !word[0])
        return 0;

    if (strcmp(word, "sheng yin da yi dian") == 0)
    {
        int b = -1, a = -1;
        if (sys_volume_step(mcp, 2, &b, &a) == 0)
            PLOG_I("VOICE", "volume+ %d -> %d", b, a);
        return 1;
    }
    if (strcmp(word, "sheng yin xiao yi dian") == 0)
    {
        int b = -1, a = -1;
        if (sys_volume_step(mcp, -2, &b, &a) == 0)
            PLOG_I("VOICE", "volume- %d -> %d", b, a);
        return 1;
    }
    if (strcmp(word, "sheng yin tiao dao zui da") == 0)
    {
        int a = sys_volume_set_level(mcp, 40);
        PLOG_I("VOICE", "volume max -> %d", a);
        return 1;
    }
    if (strcmp(word, "sheng yin tiao dao zui xiao") == 0)
    {
        int a = sys_volume_set_level(mcp, 0);
        PLOG_I("VOICE", "volume min -> %d", a);
        return 1;
    }
    return 0;
}

/* 调用本机 xwebd 插件网关（闹钟插件），返回响应体到 out */
static int local_plugin_http(const char *method, const char *path, const char *body, char *out, int outsz)
{
    if (out && outsz > 0) out[0] = '\0';
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(8080);
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); return -1; }
    int blen = body ? (int)strlen(body) : 0;
    char head[256];
    int hn = snprintf(head, sizeof(head),
                      "%s %s HTTP/1.0\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n",
                      method, path, blen);
    if (hn > 0) (void)write(fd, head, (size_t)hn);
    if (body && blen > 0) (void)write(fd, body, (size_t)blen);
    char buf[2048];
    int total = 0;
    while (total < (int)sizeof(buf) - 1) {
        int n = (int)read(fd, buf + total, sizeof(buf) - 1 - (size_t)total);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    close(fd);
    char *sep = strstr(buf, "\r\n\r\n");
    char *bodyp = sep ? sep + 4 : buf;
    if (out && outsz > 0) snprintf(out, (size_t)outsz, "%s", bodyp);
    if (strncmp(buf, "HTTP/1.", 7) == 0 && !strstr(buf, " 200 ")) return -2;
    return 0;
}

static int alarm_tool_add(const char *args, size_t alen, char *result, int result_size)
{
    char kind[24] = "", title[96] = "", timebuf[16] = "", datebuf[32] = "", daysbuf[32] = "";
    char esc_title[220];
    int64_t minutes = 0, seconds = 0;
    (void)json_object_get_str(args, alen, "kind", kind, sizeof(kind));
    if (!kind[0]) (void)json_object_get_str(args, alen, "type", kind, sizeof(kind));
    (void)json_object_get_str(args, alen, "title", title, sizeof(title));
    (void)json_object_get_str(args, alen, "time", timebuf, sizeof(timebuf));
    (void)json_object_get_str(args, alen, "date", datebuf, sizeof(datebuf));
    int64_t v = 0;
    if (json_object_get_int64(args, alen, "days", &v) == 1) snprintf(daysbuf, sizeof(daysbuf), "%lld", (long long)v);
    else if (json_object_get_str(args, alen, "days", daysbuf, sizeof(daysbuf)) != 1)
        (void)json_object_get_str(args, alen, "weekdays", daysbuf, sizeof(daysbuf));
    if (json_object_get_int64(args, alen, "minutes", &v) == 1) minutes = v;
    if (json_object_get_int64(args, alen, "seconds", &v) == 1) seconds = v;
    if (!kind[0]) kind[0] ? 0 : snprintf(kind, sizeof(kind), minutes > 0 || seconds > 0 ? "countdown" : "alarm");
    json_escape_into(esc_title, sizeof(esc_title), title);
    char body[640];
    int n = snprintf(body, sizeof(body),
                     "{\"kind\":\"%s\",\"title\":\"%s\",\"time\":\"%s\",\"date\":\"%s\"",
                     kind, esc_title, timebuf, datebuf);
    if (daysbuf[0]) n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"days\":\"%s\"", daysbuf);
    if (minutes > 0) n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"minutes\":%lld", (long long)minutes);
    if (seconds > 0) n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"seconds\":%lld", (long long)seconds);
    snprintf(body + n, sizeof(body) - (size_t)n, "}");
    char resp[512];
    int r = local_plugin_http("POST", "/api/plugin/alarm/add", body, resp, sizeof(resp));
    if (r == 0 && strstr(resp, "\"ok\":true")) {
        snprintf(result, result_size, "ok, 已添加定时：%s", title[0] ? title : kind);
        return 0;
    }
    snprintf(result, result_size, "添加失败：%s", resp[0] ? resp : "alarm plugin unavailable");
    return -1;
}

static const char *alarm_kind_cn(const char *kind)
{
    if (strcmp(kind, "countdown") == 0) return "倒计时";
    if (strcmp(kind, "reminder") == 0) return "定时提醒";
    if (strcmp(kind, "annual") == 0) return "节日提醒";
    return "闹钟";
}

static int alarm_json_get_items(char *resp, int resp_size, const char *path,
                                json_val_t *root, json_val_t *items, int *total)
{
    if (local_plugin_http("GET", path, NULL, resp, resp_size) != 0)
        return -1;
    size_t len = strlen(resp);
    if (json_parse_value(resp, len, root) != 0 || root->type != JSON_OBJECT)
        return -1;
    if (json_object_get(root->start, root->len, "items", items) != 1 || items->type != JSON_ARRAY)
        return -1;
    int n = 0;
    for (int i = 0; i < 64; i++) {
        json_val_t it;
        if (json_array_get(items->start, items->len, i, &it) != 1) break;
        n++;
    }
    *total = n;
    return 0;
}

static int alarm_tool_list(char *result, int result_size)
{
    char resp[4096];
    json_val_t root, items;
    int total = 0;
    if (alarm_json_get_items(resp, sizeof(resp), "/api/plugin/alarm/list", &root, &items, &total) != 0) {
        snprintf(result, result_size, "闹钟插件不可用或列表读取失败");
        return -1;
    }
    int o = snprintf(result, result_size, "共%d个定时（取消前请用 id 指明具体哪一条）：", total);
    if (o < 0) o = 0;
    if (o >= result_size) o = result_size - 1;
    for (int i = 0; i < total && i < 10; i++) {
        json_val_t it;
        if (json_array_get(items.start, items.len, i, &it) != 1) break;
        int64_t id = 0, enabled = 0, days = 0, tm_mode = 0, tm_running = 0, tm_paused = 0;
        char kind[24] = "alarm", title[96] = "", time[12] = "", date[24] = "";
        json_object_get_int64(it.start, it.len, "id", &id);
        json_object_get_str(it.start, it.len, "kind", kind, sizeof(kind));
        json_object_get_str(it.start, it.len, "title", title, sizeof(title));
        json_object_get_str(it.start, it.len, "time", time, sizeof(time));
        json_object_get_str(it.start, it.len, "date", date, sizeof(date));
        json_object_get_int64(it.start, it.len, "enabled", &enabled);
        json_object_get_int64(it.start, it.len, "days", &days);
        json_object_get_int64(it.start, it.len, "timer_mode", &tm_mode);
        json_object_get_int64(it.start, it.len, "timer_running", &tm_running);
        json_object_get_int64(it.start, it.len, "timer_paused", &tm_paused);
        char one[256];
        int n = 0;
        if (strcmp(kind, "countdown") == 0) {
            if (tm_mode == 1) {
                n = snprintf(one, sizeof(one), "id=%lld 正计时「%s」%s",
                             (long long)id, title[0] ? title : "正计时",
                             tm_running ? "进行中" : "已暂停");
            } else {
                long rem = (long)tm_paused;
                n = snprintf(one, sizeof(one), "id=%lld 倒计时「%s」%s 剩余%ld分%ld秒",
                             (long long)id, title[0] ? title : "倒计时",
                             enabled ? (tm_running ? "运行中" : "已暂停") : "已结束",
                             rem / 60, rem % 60);
            }
        } else if (strcmp(kind, "reminder") == 0) {
            n = snprintf(one, sizeof(one), "id=%lld 定时提醒 %s %s「%s」%s",
                         (long long)id, date, time, title[0] ? title : "提醒",
                         enabled ? "已启用" : "已停用");
        } else if (strcmp(kind, "annual") == 0) {
            n = snprintf(one, sizeof(one), "id=%lld 节日提醒 %s %s「%s」%s",
                         (long long)id, date, time, title[0] ? title : "节日",
                         enabled ? "已启用" : "已停用");
        } else {
            const char *day_txt = (days == 127) ? "每天" : (days == 62 ? "工作日" :
                                  (days == 65 ? "周末" : (days == 0 ? "一次" : "指定星期")));
            n = snprintf(one, sizeof(one), "id=%lld 闹钟 %s %s「%s」%s",
                         (long long)id, date[0] ? date : day_txt, time,
                         title[0] ? title : "闹钟", enabled ? "已启用" : "已停用");
        }
        if (n < 0) continue;
        if (o + n + 8 >= result_size) {
            snprintf(result + o, (size_t)(result_size - o), "…");
            break;
        }
        o += snprintf(result + o, (size_t)(result_size - o), "%s%s", i ? "；" : "", one);
    }
    return 0;
}

static int alarm_title_is_generic(const char *title)
{
    if (!title || !title[0]) return 1;
    if (strlen(title) <= 1) return 1;
    static const char *generic[] = {
        "闹钟", "定时", "提醒", "定时提醒", "倒计时", "节日提醒", "全部", "所有",
        "全部定时", "所有定时", "全部闹钟", "所有闹钟", "all", "alarm", "alarms",
        "timer", "timers", "reminder", "reminders", NULL
    };
    for (int i = 0; generic[i]; i++) {
        if (strcasecmp(title, generic[i]) == 0) return 1;
    }
    return 0;
}

static int alarm_tool_cancel(const char *args, size_t alen, char *result, int result_size)
{
    char title[96] = "";
    int64_t id = -1;
    (void)json_object_get_str(args, alen, "title", title, sizeof(title));
    if (json_object_get_int64(args, alen, "id", &id) != 1) id = -1;

    char matched_desc[192] = "";
    if (id < 0) {
        if (!title[0]) {
            snprintf(result, result_size,
                     "请说明要取消哪一条定时；请先查询闹钟列表并确认具体 id 或名称，不要一次删除全部");
            return -1;
        }
        char resp[4096];
        json_val_t root, items;
        int total = 0;
        if (alarm_json_get_items(resp, sizeof(resp), "/api/plugin/alarm/list", &root, &items, &total) != 0) {
            snprintf(result, result_size, "无法读取闹钟列表，取消前请确认");
            return -1;
        }
        if (alarm_title_is_generic(title)) {
            snprintf(result, result_size,
                     "「%s」不够具体，已取消操作以防误删全部定时；请先列出定时并确认要取消的 id/名称", title);
            return -1;
        }
        int matches = 0;
        long long mid = -1;
        char candidates[640] = "";
        int co = 0;
        for (int i = 0; i < total; i++) {
            json_val_t it;
            if (json_array_get(items.start, items.len, i, &it) != 1) break;
            int64_t iid = -1;
            char kind[24] = "alarm", t[96] = "", time[12] = "", date[24] = "";
            json_object_get_int64(it.start, it.len, "id", &iid);
            json_object_get_str(it.start, it.len, "kind", kind, sizeof(kind));
            json_object_get_str(it.start, it.len, "title", t, sizeof(t));
            json_object_get_str(it.start, it.len, "time", time, sizeof(time));
            json_object_get_str(it.start, it.len, "date", date, sizeof(date));
            int match = (strstr(t, title) != NULL) || (strstr(title, t) != NULL && strlen(t) >= 2) ||
                        (time[0] && strcmp(time, title) == 0);
            if (!match) continue;
            matches++;
            char one[160];
            snprintf(one, sizeof(one), "id=%lld %s %s%s「%s」",
                     (long long)iid, alarm_kind_cn(kind),
                     date[0] ? date : "", time, t[0] ? t : "未命名");
            if (matches == 1) {
                mid = (long long)iid;
                snprintf(matched_desc, sizeof(matched_desc), "%s", one);
            }
            if (matches <= 4 && co < (int)sizeof(candidates) - 160) {
                co += snprintf(candidates + co, sizeof(candidates) - (size_t)co,
                               "%s%s", matches > 1 ? "；" : "", one);
            }
        }
        if (matches == 0) {
            snprintf(result, result_size, "未找到匹配「%s」的定时；请先查询闹钟列表确认", title);
            return -1;
        }
        if (matches > 1) {
            snprintf(result, result_size,
                     "找到%d条匹配「%s」的定时：%s。已取消操作，请确认要取消哪一条（提供 id 或更完整的名称）",
                     matches, title, candidates);
            return -1;
        }
        id = mid;
    }

    char body[64], resp[256];
    snprintf(body, sizeof(body), "{\"id\":%lld}", (long long)id);
    if (local_plugin_http("POST", "/api/plugin/alarm/delete", body, resp, sizeof(resp)) == 0 &&
        strstr(resp, "\"ok\":true")) {
        if (matched_desc[0])
            snprintf(result, result_size, "已取消定时：%s", matched_desc);
        else
            snprintf(result, result_size, "已取消定时（id=%lld）", (long long)id);
        return 0;
    }
    snprintf(result, result_size, "取消失败：%s", resp[0] ? resp : "plugin error");
    return -1;
}

/* ======================= 唱歌歌曲库（本地兼容 + HAOS 歌曲库） =======================
 * 目标：
 *  - HAOS 用户：歌曲存 HA 控制台 /data/xiaozhi_music/，设备只按需 HTTP 下载
 *    当前一首（16k 单声道 32k mp3，HA 侧已转码缓存）到 /var/upgrade/music_cache/
 *    并用原生 music_player 播放，避免占设备闪存/RAM、避免高码率解码压力。
 *  - 无 HAOS 用户：读取 /var/upgrade/music/ 下的本地 mp3/wav 直接播放，功能可用。
 *  - HA 地址复用闹钟 TTS 已同步的 xwplug_alarm.conf tts_base（去掉 /tts），
 *    也支持 /var/upgrade/sing.conf 的 music_base 手动覆盖。 */
#define MUSIC_LOCAL_DIR   "/var/upgrade/music"
#define MUSIC_CACHE_INTERNAL "/var/upgrade/music_cache"
#define MUSIC_CACHE_TF       "/mnt/card/music_cache"
#define MUSIC_CACHE_MODE_CONF "/var/upgrade/clock/music_cache_dir.conf"
/* /var/upgrade 分区剩余空间通常只有 ~3MB：单曲下载上限 1.6MB（32kbps 约 6 分钟），
 * 缓存只保留当前一首，下载前先清理旧缓存，避免写满闪存。 */
#define MUSIC_MAX_DOWNLOAD (1600 * 1024)

/* 歌曲缓存目录：配置 auto(默认，有 TF 卡优先用 TF) / tf / internal；
 * 无 TF 卡或未挂载时自动回退内置存储。 */
static int music_cache_dir_get(char *out, int osz)
{
    if (!out || osz < 16) return -1;
    char mode[24] = "auto";
    FILE *f = fopen(MUSIC_CACHE_MODE_CONF, "r");
    if (f) {
        if (fgets(mode, sizeof(mode), f)) {
            size_t n = strlen(mode);
            while (n > 0 && (mode[n - 1] == '\n' || mode[n - 1] == '\r' || mode[n - 1] == ' ' || mode[n - 1] == '\t'))
                mode[--n] = '\0';
        }
        fclose(f);
    }
    int tf_ok = (access("/mnt/card", R_OK | W_OK) == 0);
    int use_tf = (strcmp(mode, "internal") != 0 && tf_ok);   /* auto 或 tf 且卡可用 */
    snprintf(out, (size_t)osz, "%s", use_tf ? MUSIC_CACHE_TF : MUSIC_CACHE_INTERNAL);
    if (mkdir(out, 0755) != 0 && errno != EEXIST) {
        if (use_tf) {
            snprintf(out, (size_t)osz, "%s", MUSIC_CACHE_INTERNAL);
            mkdir(out, 0755);
        }
    }
    return 0;
}

static int music_conf_get(const char *path, const char *key, char *out, int osz)
{
    if (out && osz > 0) out[0] = '\0';
    if (!path || !key || !out || osz <= 1) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256], pat[64];
    snprintf(pat, sizeof(pat), "%s=", key);
    int found = -1;
    while (fgets(line, sizeof(line), f))
    {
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

static void music_trim_slashes(char *s)
{
    if (!s) return;
    size_t n = strlen(s);
    while (n > 7 && s[n - 1] == '/') s[--n] = '\0';
}

/* 读取 HA 控制台地址（不带末尾 /；闹钟 tts_base 形如 http://ip:8095/tts） */
static int music_ha_base(char *out, int osz)
{
    if (!out || osz < 12) return -1;
    out[0] = '\0';
    char v[240];
    if (music_conf_get("/var/upgrade/sing.conf", "music_base", v, sizeof(v)) == 0 && v[0])
    {
        music_trim_slashes(v);
        if (strncmp(v, "http://", 7) == 0 && strlen(v) > 7)
        {
            snprintf(out, (size_t)osz, "%s", v);
            return 0;
        }
    }
    if (music_conf_get("/var/upgrade/xwplug_alarm.conf", "tts_base", v, sizeof(v)) == 0 && v[0])
    {
        music_trim_slashes(v);
        size_t n = strlen(v);
        if (n > 4 && strcmp(v + n - 4, "/tts") == 0) v[n - 4] = '\0';
        music_trim_slashes(v);
        if (strncmp(v, "http://", 7) == 0 && strlen(v) > 7)
        {
            snprintf(out, (size_t)osz, "%s", v);
            return 0;
        }
    }
    if (music_conf_get("/var/upgrade/clock/xclock.conf", "CHAT_URL", v, sizeof(v)) == 0 && v[0])
    {
        music_trim_slashes(v);
        if (strncmp(v, "http://", 7) == 0 && strlen(v) > 7)
        {
            snprintf(out, (size_t)osz, "%s", v);
            return 0;
        }
    }
    return -1;
}

static void music_url_encode(const char *src, char *dst, int osz)
{
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    if (!dst || osz <= 0) return;
    for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p && o < osz - 4; p++)
    {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~')
            dst[o++] = (char)c;
        else
        {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 15];
        }
    }
    dst[o] = '\0';
}

static int music_parse_url(const char *url, char *host, int hostsz, int *port, char *path, int pathsz)
{
    if (!url || strncmp(url, "http://", 7) != 0) return -1;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');
    if (colon && slash && colon > slash) colon = NULL;
    int hp = 80;
    char hb[128];
    if (colon)
    {
        size_t hl = (size_t)(colon - p);
        if (hl == 0 || hl >= sizeof(hb)) return -1;
        memcpy(hb, p, hl);
        hb[hl] = '\0';
        hp = atoi(colon + 1);
        if (hp <= 0) hp = 80;
    }
    else if (slash)
    {
        size_t hl = (size_t)(slash - p);
        if (hl == 0 || hl >= sizeof(hb)) return -1;
        memcpy(hb, p, hl);
        hb[hl] = '\0';
    }
    else
    {
        if (strlen(p) == 0 || strlen(p) >= sizeof(hb)) return -1;
        snprintf(hb, sizeof(hb), "%s", p);
    }
    if (host && hostsz > 0) snprintf(host, (size_t)hostsz, "%s", hb);
    if (port) *port = hp;
    if (path && pathsz > 0)
    {
        if (slash) snprintf(path, (size_t)pathsz, "%s", slash);
        else snprintf(path, (size_t)pathsz, "/");
    }
    return 0;
}

static int music_tcp_connect(const char *host, int port, int timeout_ms)
{
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = inet_addr(host);
    if (sa.sin_addr.s_addr == 0xffffffffu) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int cr = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (cr != 0 && errno != EINPROGRESS)
    {
        close(fd);
        return -1;
    }
    if (cr != 0)
    {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, timeout_ms) <= 0)
        {
            close(fd);
            return -1;
        }
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0)
        {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, fl);
    struct timeval tv;
    tv.tv_sec = 8;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

static int music_http_send_get(int fd, const char *host, const char *path)
{
    char req[1024];
    int rn = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                      path ? path : "/", host ? host : "127.0.0.1");
    if (rn <= 0 || rn >= (int)sizeof(req)) return -1;
    int sent = 0;
    while (sent < rn)
    {
        ssize_t w = write(fd, req + sent, (size_t)(rn - sent));
        if (w <= 0)
        {
            if (w < 0 && errno == EINTR) continue;
            return -1;
        }
        sent += (int)w;
    }
    return 0;
}

/* 简单 HTTP GET 文本（用于 /music/list.txt、/music/resolve） */
static int music_http_get_text(const char *url, char *out, int outsz)
{
    if (!out || outsz <= 1) return -1;
    out[0] = '\0';
    char host[128], path[768];
    int port = 80;
    if (music_parse_url(url, host, sizeof(host), &port, path, sizeof(path)) != 0) return -1;
    int fd = music_tcp_connect(host, port, 1500);
    if (fd < 0) return -1;
    if (music_http_send_get(fd, host, path) != 0)
    {
        close(fd);
        return -1;
    }
    char hdr[2048];
    int hlen = 0, body = 0, status_ok = 0, o = 0;
    unsigned char rbuf[1024];
    while (o < outsz - 1)
    {
        ssize_t n = read(fd, rbuf, sizeof(rbuf));
        if (n < 0)
        {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (!body)
        {
            int old = hlen;
            if (hlen + (int)n >= (int)sizeof(hdr) - 1) break;
            memcpy(hdr + hlen, rbuf, (size_t)n);
            hlen += (int)n;
            hdr[hlen] = '\0';
            char *sep = strstr(hdr, "\r\n\r\n");
            if (sep)
            {
                body = 1;
                if (strncmp(hdr, "HTTP/1.", 7) == 0 && strstr(hdr, " 200")) status_ok = 1;
                if (!status_ok) break;
                int consumed = (int)(sep + 4 - hdr) - old;
                int rem = (int)n - consumed;
                if (rem > 0)
                {
                    int cp = rem < outsz - 1 - o ? rem : outsz - 1 - o;
                    memcpy(out + o, rbuf + consumed, (size_t)cp);
                    o += cp;
                }
            }
        }
        else
        {
            int cp = (int)n < outsz - 1 - o ? (int)n : outsz - 1 - o;
            memcpy(out + o, rbuf, (size_t)cp);
            o += cp;
        }
    }
    close(fd);
    out[o] = '\0';
    return (status_ok && o > 0) ? 0 : -1;
}

/* 下载歌曲到闪存缓存文件（流式写盘，不在内存里放大文件） */
static int music_http_download(const char *url, const char *out_path, unsigned int gen)
{
    char host[128], path[512];
    int port = 80;
    if (music_parse_url(url, host, sizeof(host), &port, path, sizeof(path)) != 0) return -1;
    int fd = music_tcp_connect(host, port, 2500);
    if (fd < 0) return -1;
    {
        /* 下载在后台线程进行，仍给 read 设超时，避免 HA 卡住时线程永久挂起 */
        struct timeval rtv;
        rtv.tv_sec = 15;
        rtv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    }
    if (music_http_send_get(fd, host, path) != 0)
    {
        close(fd);
        return -1;
    }
    char tmp[280];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%u", out_path, gen);
    int ofd = -1, hlen = 0, body = 0, status_ok = 0, complete = 0, total = 0;
    char hdr[2048];
    unsigned char rbuf[2048];
    while (1)
    {
        ssize_t n = read(fd, rbuf, sizeof(rbuf));
        if (n < 0)
        {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0)
        {
            complete = 1;
            break;
        }
        if (!body)
        {
            int old = hlen;
            if (hlen + (int)n >= (int)sizeof(hdr) - 1) break;
            memcpy(hdr + hlen, rbuf, (size_t)n);
            hlen += (int)n;
            hdr[hlen] = '\0';
            char *sep = strstr(hdr, "\r\n\r\n");
            if (sep)
            {
                body = 1;
                if (strncmp(hdr, "HTTP/1.", 7) == 0 && strstr(hdr, " 200")) status_ok = 1;
                if (!status_ok) break;
                ofd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (ofd < 0) break;
                int consumed = (int)(sep + 4 - hdr) - old;
                int rem = (int)n - consumed;
                if (rem > 0)
                {
                    if (write(ofd, rbuf + consumed, (size_t)rem) != rem) break;
                    total += rem;
                }
            }
        }
        else
        {
            if (total + (int)n > MUSIC_MAX_DOWNLOAD) break;
            if (write(ofd, rbuf, (size_t)n) != n) break;
            total += (int)n;
        }
    }
    close(fd);
    if (ofd >= 0) close(ofd);
    if (complete && status_ok && total > 200)
    {
        if (rename(tmp, out_path) == 0) return 0;
    }
    unlink(tmp);
    return -1;
}

static void music_norm(const char *src, char *dst, int osz)
{
    int o = 0;
    if (!dst || osz <= 0) return;
    if (src)
    {
        for (const unsigned char *p = (const unsigned char *)src; *p && o < osz - 1; p++)
        {
            unsigned char c = *p;
            if (c >= 0x80) dst[o++] = (char)c;
            else if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
            {
                if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
                dst[o++] = (char)c;
            }
        }
    }
    dst[o] = '\0';
}

static int music_audio_ext(const char *name)
{
    const char *dot = strrchr(name ? name : "", '.');
    return dot && (strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".wav") == 0);
}

static int music_is_random_query(const char *query)
{
    char nq[64];
    music_norm(query, nq, sizeof(nq));
    if (!nq[0]) return 1;
    static const char *words[] = {
        "random", "any", "suibian", "suiyi", "laishou", "laishouge",
        "随便", "任意", "随机", "随便唱", "随机播放", "任意一首", "来一首", "唱一首", "一首", "一首歌", "你选一首"
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        if (strcmp(nq, words[i]) == 0) return 1;
    return 0;
}

static void music_stem(const char *name, char *out, int osz)
{
    snprintf(out, (size_t)osz, "%s", name ? name : "");
    char *dot = strrchr(out, '.');
    if (dot && strcasecmp(dot, ".mp3") == 0) *dot = '\0';
    else if (dot && strcasecmp(dot, ".wav") == 0) *dot = '\0';
}

static int music_local_find(const char *query, int random_pick, char *path, int psz, char *title, int tsz)
{
    mkdir(MUSIC_LOCAL_DIR, 0755);
    DIR *d = opendir(MUSIC_LOCAL_DIR);
    if (!d) return 0;
    char nq[96];
    music_norm(query, nq, sizeof(nq));
    if (random_pick)
    {
        int count = 0;
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (music_audio_ext(e->d_name) && e->d_name[0] != '.') count++;
        if (count <= 0)
        {
            closedir(d);
            return 0;
        }
        int pick = (int)((unsigned)time(NULL) % (unsigned)count);
        rewinddir(d);
        while ((e = readdir(d)) != NULL)
        {
            if (!music_audio_ext(e->d_name) || e->d_name[0] == '.') continue;
            if (pick-- == 0)
            {
                snprintf(path, (size_t)psz, "%s/%s", MUSIC_LOCAL_DIR, e->d_name);
                music_stem(e->d_name, title, tsz);
                closedir(d);
                return 1;
            }
        }
        closedir(d);
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        if (!music_audio_ext(e->d_name) || e->d_name[0] == '.') continue;
        char stem[160], nstem[160];
        music_stem(e->d_name, stem, sizeof(stem));
        music_norm(stem, nstem, sizeof(nstem));
        if (!nstem[0] || !nq[0]) continue;
        if (strstr(nstem, nq) || strstr(nq, nstem))
        {
            snprintf(path, (size_t)psz, "%s/%s", MUSIC_LOCAL_DIR, e->d_name);
            snprintf(title, (size_t)tsz, "%s", stem);
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

static int music_append_text(char *result, int result_size, int *o, const char *text, int *count)
{
    if (!text || !text[0]) return 0;
    size_t tl = strlen(text);
    if (*o + (int)tl + 8 >= result_size) return 0;
    if (*count > 0 && *o + 2 < result_size)
    {
        result[(*o)++] = '\xE3';
        result[(*o)++] = '\x80';
        result[(*o)++] = '\x81'; /* 、 */
    }
    memcpy(result + *o, text, tl);
    *o += (int)tl;
    result[*o] = '\0';
    (*count)++;
    return 1;
}

static int music_tool_list(char *result, int result_size)
{
    int o = snprintf(result, result_size, "可用歌曲：");
    if (o < 0) o = 0;
    if (o >= result_size) o = result_size - 1;
    int count = 0;
    mkdir(MUSIC_LOCAL_DIR, 0755);
    DIR *d = opendir(MUSIC_LOCAL_DIR);
    if (d)
    {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
        {
            if (!music_audio_ext(e->d_name) || e->d_name[0] == '.') continue;
            char stem[160];
            music_stem(e->d_name, stem, sizeof(stem));
            if (!music_append_text(result, result_size, &o, stem, &count)) break;
        }
        closedir(d);
    }
    while (o > 0 && (result[o - 1] == ' ' || result[o - 1] == '\n')) result[--o] = '\0';
    char base[240];
    if (music_ha_base(base, sizeof(base)) == 0)
    {
        char url[512], buf[1024];
        snprintf(url, sizeof(url), "%s/music/list.txt", base);
        if (music_http_get_text(url, buf, sizeof(buf)) == 0)
        {
            char *save = NULL;
            for (char *line = strtok_r(buf, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save))
            {
                while (*line == ' ' || *line == '\t') line++;
                if (!line[0]) continue;
                if (strcmp(line, "暂无歌曲") == 0) continue;
                if (!music_append_text(result, result_size, &o, line, &count)) break;
            }
        }
    }
    if (count == 0)
    {
        snprintf(result, result_size,
                 "暂无歌曲。请在小智控制台「歌曲」页上传歌曲，或把 MP3 放到设备 /var/upgrade/music/ 目录。");
        return 0;
    }
    if (o + 24 < result_size) snprintf(result + o, (size_t)(result_size - o), "（共%d首）", count);
    return 0;
}

/* 只保留当前这一首缓存（连同 .tmp 一起清理），把 /var/upgrade 空间让给新歌 */
static void music_cache_keep_only(const char *keep_path)
{
    char cache_dir[256];
    if (music_cache_dir_get(cache_dir, sizeof(cache_dir)) != 0) return;
    DIR *d = opendir(cache_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        if (e->d_name[0] == '.') continue;
        char p[256];
        snprintf(p, sizeof(p), "%s/%s", cache_dir, e->d_name);
        if (keep_path && strcmp(p, keep_path) == 0) continue;
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) unlink(p);
    }
    closedir(d);
}

static int music_ha_lookup(const char *base, const char *query, char *title, int tsz,
                           char *out_id, int idsz, char *out_path, int psz)
{
    char enc[512], url[1024], resp[1024];
    music_url_encode(query, enc, sizeof(enc));
    snprintf(url, sizeof(url), "%s/music/resolve?q=%s", base, enc);
    if (music_http_get_text(url, resp, sizeof(resp)) != 0)
    {
        PLOG_W("MUSIC", "HA resolve 请求失败: %s", url);
        return -1;
    }
    json_val_t root;
    size_t rlen = strlen(resp);
    if (json_parse_value(resp, rlen, &root) != 0 || root.type != JSON_OBJECT)
    {
        PLOG_W("MUSIC", "HA resolve 响应不是 JSON 对象");
        return -1;
    }
    char id[64] = "", t[128] = "", p[256] = "";
    if (json_object_get_str(root.start, root.len, "id", id, sizeof(id)) != 1 || !id[0])
        return -1;
    if (json_object_get_str(root.start, root.len, "title", t, sizeof(t)) != 1) t[0] = '\0';
    if (json_object_get_str(root.start, root.len, "path", p, sizeof(p)) != 1 || p[0] != '/')
        return -1;
    for (const char *s = id; *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                 (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        if (!ok) return -1;
    }
    if (title && tsz > 0) snprintf(title, (size_t)tsz, "%s", t[0] ? t : query);
    if (out_id && idsz > 0) snprintf(out_id, (size_t)idsz, "%s", id);
    if (out_path && psz > 0) snprintf(out_path, (size_t)psz, "%s", p);
    return 0;
}

/* 语音点歌自动进播放器标记：异步下载期间由 sair 写入，xclock 看到标记且歌曲起播后
 * 自动切到播放器界面；进播放器/取消/失败时删除。 */
#define MUSIC_VOICE_AUTO_FILE "/tmp/sair_voice_song"

static pthread_mutex_t g_music_dl_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned int g_music_dl_gen = 0;
static char g_music_dl_path[256] = "";

static uint64_t music_dl_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void music_voice_auto_mark(const char *title)
{
    FILE *f = fopen(MUSIC_VOICE_AUTO_FILE, "w");
    if (!f) return;
    fprintf(f, "%lld %s\n", (long long)time(NULL), title ? title : "");
    fclose(f);
}

static void music_voice_auto_clear(void)
{
    unlink(MUSIC_VOICE_AUTO_FILE);
}

void mcp_music_cancel_pending_download(void)
{
    pthread_mutex_lock(&g_music_dl_mu);
    g_music_dl_gen++;
    g_music_dl_path[0] = '\0';
    pthread_mutex_unlock(&g_music_dl_mu);
    music_voice_auto_clear();
}

typedef struct
{
    unsigned int gen;
    char url[1024];
    char cache_path[256];
    char title[128];
} music_dl_job_t;

/* 后台下载线程：不阻塞云端对话回合，下载完成后在 Idle 态自动起播 */
static void *music_download_thread(void *arg)
{
    music_dl_job_t *job = (music_dl_job_t *)arg;
    uint64_t t0 = music_dl_now_ms();
    PLOG_I("MUSIC", "async download start: %s gen=%u", job->title, job->gen);
    int rc = music_http_download(job->url, job->cache_path, job->gen);
    uint64_t ms = music_dl_now_ms() - t0;
    int queued = 0, dropped = 0, failed = 0;
    pthread_mutex_lock(&g_music_dl_mu);
    if (job->gen == g_music_dl_gen)
    {
        if (rc == 0)
        {
            platform_song_queue(job->cache_path, job->title);
            queued = 1;
        }
        else
        {
            failed = 1;
            music_voice_auto_clear();
        }
    }
    else
    {
        dropped = 1;
        if (rc == 0 && strcmp(job->cache_path, g_music_dl_path) != 0)
            unlink(job->cache_path);
    }
    pthread_mutex_unlock(&g_music_dl_mu);
    if (queued)
        PLOG_I("MUSIC", "async download done in %llums, queued: %s (%s)",
               (unsigned long long)ms, job->title, job->cache_path);
    else if (failed)
        PLOG_W("MUSIC", "async download failed in %llums: %s (%s)",
               (unsigned long long)ms, job->title, job->url);
    else if (dropped)
        PLOG_I("MUSIC", "async download stale gen=%u (cur=%u), discarded: %s",
               job->gen, g_music_dl_gen, job->title);
    free(job);
    return NULL;
}

static int music_tool_sing(const char *args, size_t alen, char *result, int result_size)
{
    char query[128] = "", title[128] = "";
    (void)json_object_get_str(args, alen, "song", query, sizeof(query));
    if (!query[0]) (void)json_object_get_str(args, alen, "title", query, sizeof(query));
    if (!query[0]) (void)json_object_get_str(args, alen, "name", query, sizeof(query));
    if (!query[0]) snprintf(query, sizeof(query), "random");
    int random_pick = music_is_random_query(query);
    char local_path[256] = "";
    if (music_local_find(query, random_pick, local_path, sizeof(local_path), title, sizeof(title)))
    {
        platform_song_queue(local_path, title);
        music_voice_auto_mark(title);
        snprintf(result, result_size, "好的，马上播放《%s》", title);
        PLOG_I("MUSIC", "local sing: %s (%s)", title, local_path);
        return 0;
    }
    char base[240];
    if (music_ha_base(base, sizeof(base)) == 0)
    {
        char id[64] = "", ha_path[256] = "";
        if (music_ha_lookup(base, query, title, sizeof(title), id, sizeof(id), ha_path, sizeof(ha_path)) == 0)
        {
            char cache_dir[256];
            music_cache_dir_get(cache_dir, sizeof(cache_dir));
            char cache_path[256];
            snprintf(cache_path, sizeof(cache_path), "%s/%s.mp3", cache_dir, id);
            /* 新请求生效：旧的下载线程结果作废；清理旧缓存/残留临时文件腾出空间 */
            pthread_mutex_lock(&g_music_dl_mu);
            g_music_dl_gen++;
            unsigned int gen = g_music_dl_gen;
            snprintf(g_music_dl_path, sizeof(g_music_dl_path), "%s", cache_path);
            pthread_mutex_unlock(&g_music_dl_mu);
            music_cache_keep_only(cache_path);
            struct stat st;
            if (stat(cache_path, &st) == 0 && st.st_size > 200)
            {
                platform_song_queue(cache_path, title);
                music_voice_auto_mark(title);
                snprintf(result, result_size, "好的，马上播放《%s》", title);
                PLOG_I("MUSIC", "HA sing cached: %s (%s)", title, cache_path);
                return 0;
            }
            char url[1024];
            snprintf(url, sizeof(url), "%s%s", base, ha_path);
            music_dl_job_t *job = (music_dl_job_t *)calloc(1, sizeof(*job));
            if (job)
            {
                job->gen = gen;
                snprintf(job->url, sizeof(job->url), "%s", url);
                snprintf(job->cache_path, sizeof(job->cache_path), "%s", cache_path);
                snprintf(job->title, sizeof(job->title), "%s", title);
                music_voice_auto_mark(title);
                pthread_t tid;
                pthread_attr_t attr;
                pthread_attr_init(&attr);
                pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                pthread_attr_setstacksize(&attr, 32 * 1024);
                int pr = pthread_create(&tid, &attr, music_download_thread, job);
                pthread_attr_destroy(&attr);
                if (pr == 0)
                {
                    /* 立即返回，不让慢速下载卡住语音回合；下载完成后自动起播 */
                    snprintf(result, result_size, "好的，正在准备《%s》，马上播放", title);
                    PLOG_I("MUSIC", "HA sing async start: %s gen=%u url=%s", title, gen, url);
                    return 0;
                }
                free(job);
            }
            music_voice_auto_clear();
            snprintf(result, result_size, "《%s》下载任务创建失败，请稍后再试", title);
            PLOG_W("MUSIC", "async download thread create failed: %s", url);
            return 0;
        }
    }
    /* 找不到歌：返回简短提示（不拼接歌单，避免截断到半个 UTF-8 字符） */
    snprintf(result, result_size, "没有找到歌曲：%s。请用 self.song_list 查看会唱哪些歌。", query);
    PLOG_I("MUSIC", "sing not found: %s", query);
    return 0;
}

/* HA 控制台设备播放器入口: 按歌曲 ID/歌名触发与 self.sing_song 相同的下载+播放链路 */
int music_api_play(const char *query, char *result, int result_size)
{
    char esc[256] = "";
    int oi = 0;
    if (!query) query = "random";
    for (const unsigned char *p = (const unsigned char *)query; *p && oi < (int)sizeof(esc) - 8; p++)
    {
        if (*p == '"' || *p == '\\') { esc[oi++] = '\\'; esc[oi++] = (char)*p; }
        else if (*p == '\n' || *p == '\r' || *p == '\t') { esc[oi++] = ' '; }
        else if (*p >= 0x20) { esc[oi++] = (char)*p; }
    }
    esc[oi] = '\0';
    char args[384];
    snprintf(args, sizeof(args), "{\"song\":\"%s\"}", esc);
    return music_tool_sing(args, strlen(args), result, result_size);
}

static int music_tool_stop(char *result, int result_size)
{
    mcp_music_cancel_pending_download();
    platform_song_cancel();
    platform_media_stop();
    snprintf(result, result_size, "好的，已停止唱歌");
    PLOG_I("MUSIC", "stop_song");
    return 0;
}

static int exec_tool(mcp_handler_t *mcp, const char *name, const char *args_json, size_t args_len, char *result, int result_size)
{
    /* 获取设备状态：音量、亮度、充电状态、电池、CPU负载、内存 */
    if (strcmp(name, "self.get_device_status") == 0)
    {
        int vol = sys_volume_get(mcp), charge_st = 0, battery = 0;
        if (mcp->power_get_charge_status)
            mcp->power_get_charge_status(&charge_st);
        if (mcp->power_get_battery_cap)
            battery = mcp->power_get_battery_cap();

        int mem_total = read_proc_int("/proc/meminfo", "MemTotal");
        int mem_free = read_proc_int("/proc/meminfo", "MemFree");
        int cached = read_proc_int("/proc/meminfo", "Cached");

        char loadbuf[64] = "";
        FILE *lf = fopen("/proc/loadavg", "r");
        if (lf)
        {
            fgets(loadbuf, sizeof(loadbuf), lf);
            fclose(lf);
        }
        char *sp = strchr(loadbuf, ' ');
        if (sp)
            *sp = '\0';

        int mem_used_kb = (mem_total > 0 && mem_free >= 0) ? (mem_total - mem_free - (cached > 0 ? cached : 0)) : 0;
        int vol_pct = (vol >= 0) ? (vol * 100 + 20) / 40 : 0;

        snprintf(result, result_size,
                 "volume=%d%% (level %d/40) charging=%s battery=%d%% cpu_load=%s mem_used=%dKB mem_free=%dKB mem_total=%dKB",
                 vol_pct, vol >= 0 ? vol : 0, charge_st ? "yes" : "no", battery,
                 loadbuf[0] ? loadbuf : "N/A",
                 mem_used_kb, mem_free >= 0 ? mem_free : 0, mem_total >= 0 ? mem_total : 0);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.volume_up") == 0)
    {
        int before = -1, after = -1;
        if (sys_volume_step(mcp, 2, &before, &after) != 0)
        {
            snprintf(result, result_size, "volume control unavailable");
            return -1;
        }
        if (after >= 40)
            snprintf(result, result_size, "volume up: %d%% -> %d%% (level %d/40); already at maximum, do NOT call volume_up again",
                     sys_volume_pct(before), sys_volume_pct(after), after);
        else
            snprintf(result, result_size, "volume up: %d%% -> %d%% (level %d/40 -> %d/40)",
                     sys_volume_pct(before), sys_volume_pct(after), before, after);
        PLOG_I("MCP", "volume_up: %d -> %d", before, after);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.volume_down") == 0)
    {
        int before = -1, after = -1;
        if (sys_volume_step(mcp, -2, &before, &after) != 0)
        {
            snprintf(result, result_size, "volume control unavailable");
            return -1;
        }
        if (after <= 0)
            snprintf(result, result_size, "volume down: %d%% -> %d%% (level %d/40); already at minimum, do NOT call volume_down again",
                     sys_volume_pct(before), sys_volume_pct(after), after);
        else
            snprintf(result, result_size, "volume down: %d%% -> %d%% (level %d/40 -> %d/40)",
                     sys_volume_pct(before), sys_volume_pct(after), before, after);
        PLOG_I("MCP", "volume_down: %d -> %d", before, after);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.set_volume") == 0 ||
        strcmp(name, "self.audio_speaker.volume_set") == 0)
    {
        long long pct = -1, level = -1, volume = -1;
        int after = -1;
        if (json_object_get_int64(args_json, args_len, "percent", &pct) == 1 ||
            json_object_get_int64(args_json, args_len, "volume", &volume) == 1)
        {
            if (pct < 0 && volume >= 0) pct = volume;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            after = sys_volume_set_percent(mcp, (int)pct);
        }
        else if (json_object_get_int64(args_json, args_len, "level", &level) == 1)
        {
            if (level < 0) level = 0;
            if (level > 40) level = 40;
            after = sys_volume_set_level(mcp, (int)level);
        }
        else
        {
            snprintf(result, result_size, "missing percent (0-100)");
            return -1;
        }
        if (after < 0)
        {
            snprintf(result, result_size, "volume control unavailable");
            return -1;
        }
        snprintf(result, result_size, "volume set to %d%% (level %d/40)", sys_volume_pct(after), after);
        PLOG_I("MCP", "set_volume: percent=%lld level=%lld -> %d", pct, level, after);
        return 0;
    }

    if (strcmp(name, "self.reboot") == 0)
    {
        snprintf(result, result_size, "rebooting");
        PLOG_I("MCP", "收到重启请求");
        platform_power_reboot();
        return 0;
    }

    /* 关机: 仅明确说「关机」时触发（描述已收紧，禁止把睡觉/晚安/再见映射为关机） */
    if (strcmp(name, "self.poweroff") == 0)
    {
        /* Q4/R-03: 走原生 MSG_SHORTCUT_POWER 动画关机链(P3/M1 §8), 弃 system("poweroff")
         * 注: 不播任何预置语音——原生关机动画链零播报(launcher 反汇编实证),
         * 旧代码误调 sound_tts_play(10), 而 id=10 实为低电提醒语音
         * "小主人我快没电了"(Package.dat/tts_10.mp3, 5.8s), 关机时会
         * 误播低电提醒(2026-08-30 实机实测) */
        snprintf(result, result_size, "powering off");
        PLOG_I("MCP", "收到明确关机请求");
        platform_power_shutdown_elegant();
        return 0;
    }

    /* 休眠/待机: 我要睡了、晚安、再见、拜拜、不玩了等 -> 只息屏待机，不关机 */
    if (strcmp(name, "self.sleep_now") == 0)
    {
        platform_song_cancel();
        platform_media_stop();
        int r = display_ctrl_manual_off();
        snprintf(result, result_size,
                 r == 0 ? "ok, entering sleep mode; screen off" : "already in sleep/screen-off");
        PLOG_I("MCP", "sleep_now: ret=%d (manual screen off, no poweroff)", r);
        return 0;
    }

    /* 每日使用时长状态（§四, 只读; 配置键真库接口为 get_config(C1 §5)） */
    if (strcmp(name, "self.limit_info") == 0)
    {
        long spent = use_limit_spent_sec();
        int locked = use_limit_is_locked();
        int enable = use_limit_get_enable();
        int minutes = use_limit_get_minutes();
        long delay = use_limit_delay_until();

        if (!enable)
        {
            snprintf(result, result_size,
                     "今日已使用%d分钟。每日使用时长限制当前未开启。",
                     (int)(spent / 60));
        }
        else if (locked)
        {
            snprintf(result, result_size,
                     "今日使用时长已用完，已使用%d分钟，上限%d分钟，现在是锁定状态。",
                     (int)(spent / 60), minutes);
        }
        else if (minutes > 0)
        {
            long remain = (long)minutes * 60 - spent;
            if (remain < 0)
                remain = 0; /* 延迟窗口内: 已超限但豁免中 */
            snprintf(result, result_size,
                     "今日已使用%d分钟，上限%d分钟，还剩%d分钟%s。",
                     (int)(spent / 60), minutes, (int)(remain / 60),
                     delay > 0 ? "（临时延长中）" : "");
        }
        else
        {
            snprintf(result, result_size,
                     "今日已使用%d分钟。每日使用时长限制未设置上限。",
                     (int)(spent / 60));
        }
        /* 时段限制状态附加 */
        if (use_limit_out_of_span())
        {
            int nlen = strlen(result);
            snprintf(result + nlen, result_size - nlen, "现在不在允许使用的时段哦。");
        }
        PLOG_I("MCP", "limit_info: enable=%d min=%d spent=%lds locked=%d",
               enable, minutes, spent, locked);
        return 0;
    }

    /* 每日时长临时延迟: "再延长10分钟" (名字后缀带分钟数, 同 screen_off_set 模式)
     * 家长开关 USE_LIMIT_DELAY_TOOL 控制, 默认关闭(防孩子语音绕过限制) */
    if (strncmp(name, "self.limit_delay ", 18) == 0)
    {
        if (!use_limit_delay_tool_enabled())
        {
            snprintf(result, result_size,
                     "延长使用时间的功能没有开启，请让爸爸妈妈在设置里打开哦");
            PLOG_I("MCP", "limit_delay 被拒: 语音延迟工具未开启");
            return 0;
        }
        int mins = atoi(name + 18);
        if (mins <= 0 || mins > 720)
        {
            snprintf(result, result_size, "延长时间须为1到720分钟");
            return 0;
        }
        long until = use_limit_request_delay(mins);
        (void)until;
        snprintf(result, result_size,
                 "好的，已延长使用时间%d分钟", mins);
        PLOG_I("MCP", "limit_delay %d分钟, 到期epoch=%ld", mins, until);
        return 0;
    }

    /* 重力感应状态/摇晃计数（摇一摇联动小智语音） */
    if (strcmp(name, "self.get_gravity") == 0)
    {
        int gx = 0, gy = 0, gz = 0, gmag = 0, gage = -1;
        unsigned int gshakes = 0;
        if (gravity_sensor_get(&gx, &gy, &gz, &gmag, &gshakes, &gage))
        {
            if (gage >= 0 && gage <= 5000)
                snprintf(result, result_size,
                         "重力感应正常，刚刚检测到摇晃（%d 毫秒前，共 %u 次）：x=%d y=%d z=%d 合加速度=%dmg。摇晃会联动小智语音。",
                         gage, gshakes, gx, gy, gz, gmag);
            else
                snprintf(result, result_size,
                         "重力感应正常：x=%d y=%d z=%d 合加速度=%dmg，累计摇晃 %u 次。摇一摇可以唤醒/打断小智语音。",
                         gx, gy, gz, gmag, gshakes);
        }
        else
        {
            snprintf(result, result_size, "重力感应暂不可用（未收到加速度计数据）");
        }
        return 0;
    }

    /* 主动息屏: 立即灭屏, 交流不受影响(§八③延伸, 2026-08-30) */
    if (strcmp(name, "self.screen_off_now") == 0)
    {
        int r = display_ctrl_manual_off();
        snprintf(result, result_size,
                 r == 0 ? "好的，屏幕已关闭，随时可以聊天" : "屏幕当前已是关闭状态");
        PLOG_I("MCP", "screen_off_now: ret=%d", r);
        return 0;
    }

    /* 主动亮屏: 手动息屏后语音唤醒屏幕(2026-08-30) */
    if (strcmp(name, "self.screen_on_now") == 0)
    {
        int r = display_ctrl_manual_on();
        snprintf(result, result_size,
                 r == 0 ? "好的，屏幕已打开" : "屏幕现在就是亮着的");
        PLOG_I("MCP", "screen_on_now: ret=%d", r);
        return 0;
    }

    /* 闹钟 / 倒计时 / 提醒 / 节日提醒（调用本机 xwebd alarm 插件） */
    if (strcmp(name, "self.alarm_add") == 0)
        return alarm_tool_add(args_json, (size_t)args_len, result, result_size);
    if (strcmp(name, "self.alarm_list") == 0)
        return alarm_tool_list(result, result_size);
    if (strcmp(name, "self.alarm_cancel") == 0 || strcmp(name, "self.alarm_delete") == 0)
        return alarm_tool_cancel(args_json, (size_t)args_len, result, result_size);
    if (strcmp(name, "self.alarm_dismiss") == 0 || strcmp(name, "self.alarm_stop") == 0)
    {
        char resp[128];
        local_plugin_http("POST", "/api/plugin/alarm/dismiss", "{}", resp, sizeof(resp));
        snprintf(result, result_size, "已停止闹钟响铃");
        PLOG_I("MCP", "alarm_dismiss");
        return 0;
    }

    /* 唱歌：播放真实演唱音频（HA 歌曲库按需下载 / 本地 music 目录兼容） */
    if (strcmp(name, "self.sing_song") == 0 || strcmp(name, "self.play_song") == 0 ||
        strcmp(name, "self.sing") == 0)
        return music_tool_sing(args_json, (size_t)args_len, result, result_size);
    if (strcmp(name, "self.song_list") == 0 || strcmp(name, "self.sing_list") == 0 ||
        strcmp(name, "self.list_songs") == 0)
        return music_tool_list(result, result_size);
    if (strcmp(name, "self.stop_song") == 0 || strcmp(name, "self.stop_singing") == 0)
        return music_tool_stop(result, result_size);

    /* 会话域息屏秒数设置（§八③, 形如 "self.screen_off_set 30"） */
    if (strncmp(name, "self.screen_off_set ", 20) == 0)
    {
        extern void display_ctrl_reload_config(void);
        int sec = atoi(name + 20);
        if (sec < 0) sec = 0;
        char _v[16];
        snprintf(_v, sizeof(_v), "%d", sec);
        set_config("SCREEN_OFF_IDLE_SEC", _v, strlen(_v));
        sync_config();
        display_ctrl_reload_config();
        snprintf(result, result_size, "screen-off idle seconds = %d%s",
                 sec, sec > 0 ? "" : " (disabled)");
        PLOG_I("MCP", "screen_off_set(%d)", sec);
        return 0;
    }

    /* 获取系统信息 */
    if (strcmp(name, "self.get_system_info") == 0)
    {
        int vol = sys_volume_get(mcp), charge_st = 0, battery = 0;
        if (mcp->power_get_charge_status)
            mcp->power_get_charge_status(&charge_st);
        if (mcp->power_get_battery_cap)
            battery = mcp->power_get_battery_cap();

        snprintf(result, result_size,
                 "xiaozhi-assistant P5 | vol=%d%% (%d/40) chg=%d bat=%d%%",
                 vol >= 0 ? (vol * 100 + 20) / 40 : 0, vol >= 0 ? vol : 0, charge_st, battery);
        return 0;
    }

    /* 清理垃圾文件和缓存 */
    if (strcmp(name, "self.clean_junk") == 0)
    {
        int freed_kb = 0;

        /* 清理/tmp目录下的日志和临时文件 */
        DIR *d = opendir("/tmp");
        if (d)
        {
            struct dirent *ent;
            char path[320];
            while ((ent = readdir(d)) != NULL)
            {
                if (ent->d_name[0] == '.')
                    continue;
                if (strstr(ent->d_name, "log.") || strstr(ent->d_name, ".log") ||
                    strstr(ent->d_name, ".tmp") || strstr(ent->d_name, ".bak") ||
                    strstr(ent->d_name, "core."))
                {
                    snprintf(path, sizeof(path), "/tmp/%s", ent->d_name);
                    struct stat st;
                    if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
                    {
                        freed_kb += (int)(st.st_size / 1024);
                        unlink(path);
                        PLOG_I("MCP", "已清理 %s (%lld 字节)", path, (long long)st.st_size);
                    }
                }
            }
            closedir(d);
        }

        /* 释放系统页面缓存 */
        int mem_free_before = read_proc_int("/proc/meminfo", "MemFree");

        system("echo 3 > /proc/sys/vm/drop_caches 2>/dev/null");

        int mem_free_after = read_proc_int("/proc/meminfo", "MemFree");
        int reclaimed = (mem_free_after >= 0 && mem_free_before >= 0) ? (mem_free_after - mem_free_before) : 0;

        snprintf(result, result_size,
                 "cleaned %dKB from tmp files, cache dropped, mem reclaimed ~%dKB",
                 freed_kb, reclaimed > 0 ? reclaimed : 0);
        return 0;
    }

    /* 列出所有可用的MCP工具 */
    if (strcmp(name, "self.get_mcp_tools") == 0)
    {
        snprintf(result, result_size,
                 "Available MCP tools: "
                 "1.self.sing_song song - Sing/play REAL song audio (唱歌/唱首歌/唱XX/来首歌), NEVER recite lyrics; "
                 "2.self.song_list - List songs available for singing (会唱哪些歌/歌单); "
                 "3.self.stop_song - Stop the playing song (别唱了/停/停止唱歌); "
                 "4.self.get_gravity - Gravity/accelerometer state and shake count (重力感应/摇晃/姿势); "
                 "5.self.get_device_status - Get device status (volume%%,battery,CPU,memory); "
                 "5.self.audio_speaker.set_volume percent - Set absolute volume percent 0-100; "
                 "6.self.audio_speaker.volume_up - Increase volume by 5%% one step; "
                 "7.self.audio_speaker.volume_down - Decrease volume by 5%% one step; "
                 "4.self.get_system_info - Get system info; "
                 "5.self.clean_junk - Clean temp files and drop caches; "
                 "6.self.get_mcp_tools - List all MCP tools; "
                 "7.self.reboot - Restart device, ONLY for explicit 重启/重新启动 requests (user only); "
                 "8.self.poweroff - Power off ONLY for explicit 关机/立即关机/关掉设备/关闭电源 requests; NEVER for 睡觉/晚安/再见/拜拜/那我不玩了 (user only); "
                 "9.self.sleep_now - Sleep/standby/screen off for 我要睡了/睡觉/晚安/再见/拜拜/不玩了/待机/休眠/息屏; DOES NOT power off; "
                 "10.self.limit_info - Ask today's usage time (今日已用/上限/剩余); "
                 "11.self.limit_delay N - Extend usage time N minutes when daily limit reached (再延长N分钟); "
                 "12.self.screen_off_set N - Set screen-off idle seconds (0=off); "
                 "13.self.screen_off_now - Turn off screen immediately, voice chat continues; "
                 "14.self.screen_on_now - Turn screen back on. 亮屏/打开屏幕; "
                 "15.self.alarm_add - Add alarm/countdown/reminder/annual reminder (闹钟/倒计时/提醒/节日); "
                 "16.self.alarm_list - List alarms and reminders; "
                 "17.self.alarm_cancel - Cancel alarm/reminder by id or title; "
                 "18.self.alarm_dismiss - Stop current ringing alarm");
        return 0;
    }

    snprintf(result, result_size, "unknown tool: %s", name);
    return -1;
}

/**
 * @brief 处理MCP/IoT消息
 * @param mcp MCP处理器实例指针
 * @param json JSON消息字符串
 * @param len JSON消息长度
 *
 * 支持的消息类型：
 * - mcp: MCP协议消息（tools/call、tools/list、initialize等）
 * - iot: IoT设备控制消息（批量执行设备命令）
 */
void mcp_handler_process_message(mcp_handler_t *mcp, const char *json, size_t len)
{
    if (!mcp || !json || len == 0)
        return;

    char type_str[64] = {0};
    json_object_get_str(json, len, "type", type_str, sizeof(type_str));

    if (strcmp(type_str, "mcp") == 0)
    {
        /* 解析MCP消息的payload部分（按 JSON 层级精确取直接成员, 不再全文搜索） */
        json_val_t payload;
        if (json_object_get(json, len, "payload", &payload) != 1 || payload.type != JSON_OBJECT)
        {
            PLOG_W("MCP", "MCP消息缺少payload或payload非对象");
            return;
        }

        char method[128] = {0};
        json_object_get_str(payload.start, payload.len, "method", method, sizeof(method));

        int64_t id = -1;
        json_object_get_int64(payload.start, payload.len, "id", &id);

        if (strcmp(method, "tools/call") == 0)
        {
            /* 处理工具调用请求 */
            json_val_t params;
            if (json_object_get(payload.start, payload.len, "params", &params) != 1 ||
                params.type != JSON_OBJECT)
            {
                send_mcp_error(mcp, id, -32602, "missing params");
                return;
            }

            /* 解析工具名称和参数 */
            char tool_name[128] = {0};
            json_object_get_str(params.start, params.len, "name", tool_name, sizeof(tool_name));

            /* 取 arguments 值范围（解析器已处理字符串内括号/转义, 范围精确） */
            json_val_t args;
            int has_args = (json_object_get(params.start, params.len, "arguments", &args) == 1);

            if (tool_name[0] == '\0')
            {
                send_mcp_error(mcp, id, -32602, "missing tool name");
                return;
            }

            /* 执行工具并返回结果 */
            char result[512];
            int ret = exec_tool(mcp, tool_name,
                                has_args ? args.start : json,
                                has_args ? args.len : len,
                                result, sizeof(result));

            PLOG_I("MCP", "工具=%s ID=%lld 结果=%s", tool_name, (long long)id, result);

            if (ret == 0)
            {
                send_mcp_response(mcp, id, result);
            }
            else
            {
                send_mcp_error(mcp, id, -32603, result);
            }
        }
        else if (strcmp(method, "tools/list") == 0)
        {
            /* 返回可用工具列表 */
            PLOG_I("MCP", "tools/list 请求, ID=%lld", (long long)id);
            if (mcp->send_json)
            {
                /* 11 个工具的长描述实测逼近 5K(2026-08-30 事故: 5120 截断
                 * 产生非法 JSON, 云端解析失败即断连 → "唤醒后秒退"),
                 * 扩到 8192 并加截断熔断日志 */
                char json[8192];
                int n = snprintf(json, sizeof(json),
                                 "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,"
                                 "\"result\":{\"tools\":["
                                 "{\"name\":\"self.get_device_status\",\"description\":\"Device status: volume, battery, charging, CPU, memory. 问设备状态/电量/音量\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.audio_speaker.set_volume\",\"description\":\"Set ABSOLUTE system volume to a percent 0-100. MUST use this when user gives a target volume such as 声音调到60/音量60/调到一半/调到最大/调到最小. Call once; do not repeat volume_up.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"percent\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100,\"description\":\"target volume percent 0-100\"}},\"required\":[\"percent\"]}},"
                                 "{\"name\":\"self.audio_speaker.volume_up\",\"description\":\"Increase volume by 5%% one step. Use for 大点声/声音大一点 when no target number is given. Max 100%%; stop calling once result says maximum.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.audio_speaker.volume_down\",\"description\":\"Decrease volume by 5%% one step. Use for 小点声/声音小一点 when no target number is given. Min 0%%; stop calling once result says minimum.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.get_system_info\",\"description\":\"System info: version, volume, battery. 查版本/系统信息\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.clean_junk\",\"description\":\"Clean temp files and caches to free memory. 清理垃圾/清理内存\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.get_mcp_tools\",\"description\":\"List all device MCP tools. 有哪些工具\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.reboot\",\"description\":\"Restart device. ONLY for 重启/重新启动, NOT for 关机 (use self.poweroff).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":{\"audience\":[\"user\"]}},"
                                 "{\"name\":\"self.limit_info\",\"description\":\"Query today's usage time: used/limit/remaining minutes. 今天用了多久/还剩多久.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.limit_delay\",\"description\":\"Extend usage N minutes, needs parent enable. 延长时间/再玩N分钟. Append minutes: self.limit_delay 10\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.screen_off_now\",\"description\":\"Turn off screen now, voice chat continues. 关屏幕/息屏. Touch wakes screen.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.sleep_now\",\"description\":\"Enter sleep/standby/screen off and end chat politely. Use for 我要睡了/睡觉/晚安/休息/再见/拜拜/不玩了/待机/休眠. Does NOT power off (never use poweroff for these).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.screen_on_now\",\"description\":\"Turn the screen back on after it was turned off. Use when user says 亮屏/打开屏幕/把屏幕点亮.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.poweroff\",\"description\":\"Shut down device with native animation ONLY when user explicitly says 关机/关闭设备/关掉电源/请关机. NEVER call for 睡觉/待机/休息/暂停/休眠/再见/拜拜/晚安/不玩了 (call self.sleep_now). NOT for 重启 (use self.reboot).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":{\"audience\":[\"user\"]}},"
                                 "{\"name\":\"self.alarm_add\",\"description\":\"Add alarm, countdown or reminder. 添加闹钟/倒计时/提醒. kind=alarm|countdown|reminder|annual; alarm needs time HH:MM and optional date YYYY-MM-DD or days (daily/work/weekend/once); countdown needs minutes; reminder needs date+time; annual needs date MM-DD and time.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"time\":{\"type\":\"string\"},\"date\":{\"type\":\"string\"},\"days\":{\"type\":\"string\"},\"minutes\":{\"type\":\"integer\"},\"seconds\":{\"type\":\"integer\"}}},\"annotations\":{\"audience\":[\"user\"]}},"
                                 "{\"name\":\"self.alarm_list\",\"description\":\"List all alarms, countdowns and reminders with exact id, kind, time/date, title and enabled state. Always call this before cancelling to identify the exact item. 查看闹钟/定时列表\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.alarm_cancel\",\"description\":\"Cancel exactly ONE alarm/countdown/reminder by id (preferred, from self.alarm_list) or a specific unique title. NEVER delete all items. If user did not specify which item, or multiple items match, call self.alarm_list first, show matching items with id/time/title and ask user to confirm which one before cancelling. Never guess. 取消单个定时\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"},\"title\":{\"type\":\"string\"}}}},"
                                 "{\"name\":\"self.alarm_dismiss\",\"description\":\"Stop the currently ringing alarm. 停止闹钟/关闭闹钟\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
                                 ",{\"name\":\"self.sing_song\",\"description\":\"Sing/play REAL song audio on device (HA song library or local /var/upgrade/music). MUST call this when user asks to sing: 唱歌/唱首歌/唱XX/来首歌/想听歌/唱一个. Never recite lyrics. After calling, keep your spoken reply extremely short (or empty).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"song\":{\"type\":\"string\",\"description\":\"song title / 歌名; use random when user did not specify\"}},\"required\":[\"song\"]}}"
                                 ",{\"name\":\"self.song_list\",\"description\":\"List songs available for singing (HA library + local device). 会唱哪些歌/有什么歌/歌单/你能唱什么.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
                                 ",{\"name\":\"self.stop_song\",\"description\":\"Stop the currently playing song. 别唱了/停/停止唱歌/不要唱了.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
                                 ",{\"name\":\"self.get_gravity\",\"description\":\"Read the accelerometer/gravity sensor state and shake count of the device. 重力感应/摇晃/是不是在动/你是不是被拿起来了. Shake gesture wakes or interrupts Xiaozhi voice.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
                                 "]}}}",
                                 (long long)id);
                if (n < 0 || n >= (int)sizeof(json))
                {
                    PLOG_E("MCP", "tools/list 响应被截断(%d>=%d), 放弃发送!", n, (int)sizeof(json));
                    return;
                }
                mcp->send_json(json, (size_t)n, mcp->user_data);
            }
        }
        else if (strcmp(method, "initialize") == 0)
        {
            /* MCP协议初始化响应 */
            PLOG_I("MCP", "初始化: 协议版本=2024-11-05");
            if (mcp->send_json)
            {
                char json[512];
                int n = snprintf(json, sizeof(json),
                                 "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,"
                                 "\"result\":{\"protocolVersion\":\"2024-11-05\","
                                 "\"capabilities\":{\"tools\":{}},"
                                 "\"serverInfo\":{\"name\":\"xiaozhi-assistant\",\"version\":\"P5\"}}}}",
                                 (long long)id);
                if (n < 0 || n >= (int)sizeof(json))
                {
                    PLOG_E("MCP", "initialize 响应被截断(%d>=%d), 放弃发送!", n, (int)sizeof(json));
                    return;
                }
                mcp->send_json(json, (size_t)n, mcp->user_data);
            }
        }
        else if (strcmp(method, "notifications/initialized") == 0)
        {
            /* 服务器初始化完成通知 */
            PLOG_I("MCP", "服务器初始化完成通知");
        }
        else
        {
            PLOG_W("MCP", "未知方法: %s", method);
        }
    }
    else if (strcmp(type_str, "iot") == 0)
    {
        /* 处理IoT设备控制消息 */
        PLOG_I("MCP", "IoT消息: %.*s", (int)(len > 200 ? 200 : len), json);

        /* 解析commands数组（按 JSON 层级取数组元素, 正确处理字符串内括号/转义） */
        json_val_t commands;
        if (json_object_get(json, len, "commands", &commands) != 1 || commands.type != JSON_ARRAY)
            return;

        /* 逐个解析并执行命令 */
        for (int idx = 0; ; idx++)
        {
            json_val_t item;
            int r = json_array_get(commands.start, commands.len, idx, &item);
            if (r != 1)
                break;
            if (item.type != JSON_OBJECT)
                continue;

            /* 提取命令名称并执行 */
            char cmd_name[128] = {0};
            json_object_get_str(item.start, item.len, "name", cmd_name, sizeof(cmd_name));

            if (cmd_name[0])
            {
                char result[256];
                exec_tool(mcp, cmd_name, item.start, item.len, result, sizeof(result));
            }
        }
    }
}
