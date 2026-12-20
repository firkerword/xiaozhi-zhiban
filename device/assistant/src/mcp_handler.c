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
#include <linux/input.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "platform_power.h"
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

static int inject_key_event(int key_code)
{
    int fd = open("/dev/input/event2", O_WRONLY | O_NONBLOCK);
    if (fd < 0)
    {
        PLOG_W("MCP", "inject_key: 打开/dev/input/event2失败: %m");
        return -1;
    }
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_KEY;
    ev.code = key_code;
    ev.value = 1;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_SYN;
    ev.code = SYN_REPORT;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_KEY;
    ev.code = key_code;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_SYN;
    ev.code = SYN_REPORT;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    close(fd);
    return 0;
}

static int inject_key_repeat(int key_code, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (inject_key_event(key_code) < 0)
            return -1;
        if (i < count - 1)
            usleep(80000);
    }
    PLOG_I("MCP", "inject_key_repeat: code=%d count=%d", key_code, count);
    return 0;
}

/* Local voice commands carried by 0x239 wake word. */
int mcp_handler_try_voice_command(mcp_handler_t *mcp, const char *word)
{
    if (!mcp || !word || !word[0])
        return 0;

    if (strcmp(word, "sheng yin da yi dian") == 0)
    {
        int vol = mcp->sound_get_sys_volume ? mcp->sound_get_sys_volume() : 0;
        int steps = (vol < 40) ? 2 : 0;
        int ret = -1;
        if (steps > 0)
            ret = inject_key_repeat(INJECT_KEY_VOLUP, steps);
        if (ret < 0 && mcp->sound_set_sys_volume && vol < 40)
            mcp->sound_set_sys_volume(vol + 2);
        PLOG_I("VOICE", "??+: vol=%d steps=%d ret=%d", vol, steps, ret);
        return 1;
    }
    if (strcmp(word, "sheng yin xiao yi dian") == 0)
    {
        int vol = mcp->sound_get_sys_volume ? mcp->sound_get_sys_volume() : 0;
        int steps = (vol > 0) ? 2 : 0;
        int ret = -1;
        if (steps > 0)
            ret = inject_key_repeat(INJECT_KEY_VOLDOWN, steps);
        if (ret < 0 && mcp->sound_set_sys_volume && vol > 0)
            mcp->sound_set_sys_volume(vol - 2);
        PLOG_I("VOICE", "??-: vol=%d steps=%d ret=%d", vol, steps, ret);
        return 1;
    }
    if (strcmp(word, "sheng yin tiao dao zui da") == 0)
    {
        if (mcp->sound_set_sys_volume)
        {
            mcp->sound_set_sys_volume(40);
            PLOG_I("VOICE", "volume set to max (40)");
        }
        else
            PLOG_W("VOICE", "volume max failed: sound_set_sys_volume unavailable");
        return 1;
    }
    if (strcmp(word, "sheng yin tiao dao zui xiao") == 0)
    {
        if (mcp->sound_set_sys_volume)
        {
            mcp->sound_set_sys_volume(0);
            PLOG_I("VOICE", "volume set to min (0)");
        }
        else
            PLOG_W("VOICE", "volume min failed: sound_set_sys_volume unavailable");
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

static int exec_tool(mcp_handler_t *mcp, const char *name, const char *args_json, size_t args_len, char *result, int result_size)
{
    /* 获取设备状态：音量、亮度、充电状态、电池、CPU负载、内存 */
    if (strcmp(name, "self.get_device_status") == 0)
    {
        int vol = 0, charge_st = 0, battery = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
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
        int vol_pct = (vol >= 0 && vol <= 40) ? vol * 100 / 40 : 0;

        snprintf(result, result_size,
                 "volume=%d%% charging=%s battery=%d%% cpu_load=%s mem_used=%dKB mem_free=%dKB mem_total=%dKB",
                 vol_pct, charge_st ? "yes" : "no", battery,
                 loadbuf[0] ? loadbuf : "N/A",
                 mem_used_kb, mem_free >= 0 ? mem_free : 0, mem_total >= 0 ? mem_total : 0);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.volume_up") == 0)
    {
        int vol = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        int steps = (vol < 40) ? 2 : 0;
        int ret = -1;
        if (steps > 0)
            ret = inject_key_repeat(INJECT_KEY_VOLUP, steps);
        if (ret < 0 && mcp->sound_set_sys_volume && vol < 40)
        {
            mcp->sound_set_sys_volume(vol + 2);
            PLOG_I("MCP", "volume_up: 按键注入失败, 后备sound_set %d->%d", vol, vol + 2);
        }
        else
        {
            PLOG_I("MCP", "volume_up: 按键注入%d步 (vol=%d)", steps, vol);
        }
        snprintf(result, result_size, "volume up (%d->%d)", vol, vol < 40 ? vol + 2 : vol);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.volume_down") == 0)
    {
        int vol = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        int steps = (vol > 0) ? 2 : 0;
        int ret = -1;
        if (steps > 0)
            ret = inject_key_repeat(INJECT_KEY_VOLDOWN, steps);
        if (ret < 0 && mcp->sound_set_sys_volume && vol > 0)
        {
            mcp->sound_set_sys_volume(vol - 2);
            PLOG_I("MCP", "volume_down: 按键注入失败, 后备sound_set %d->%d", vol, vol - 2);
        }
        else
        {
            PLOG_I("MCP", "volume_down: 按键注入%d步 (vol=%d)", steps, vol);
        }
        snprintf(result, result_size, "volume down (%d->%d)", vol, vol > 0 ? vol - 2 : vol);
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
        int vol = 0, charge_st = 0, battery = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        if (mcp->power_get_charge_status)
            mcp->power_get_charge_status(&charge_st);
        if (mcp->power_get_battery_cap)
            battery = mcp->power_get_battery_cap();

        snprintf(result, result_size,
                 "xiaozhi-assistant P5 | vol=%d/40 chg=%d bat=%d%%",
                 vol, charge_st, battery);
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
                 "1.self.get_device_status - Get device status (volume%%,battery,CPU,memory); "
                 "2.self.audio_speaker.volume_up - Increase volume by one step (shows native volume bar); "
                 "3.self.audio_speaker.volume_down - Decrease volume by one step (shows native volume bar); "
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
                                 "{\"name\":\"self.audio_speaker.volume_up\",\"description\":\"Volume up one step, native volume bar shown. 大点声/调大音量\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.audio_speaker.volume_down\",\"description\":\"Volume down one step, native volume bar shown. 小点声/调小音量\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.get_system_info\",\"description\":\"System info: version, volume, battery. 查版本/系统信息\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.clean_junk\",\"description\":\"Clean temp files and caches to free memory. 清理垃圾/清理内存\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.get_mcp_tools\",\"description\":\"List all device MCP tools. 有哪些工具\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.reboot\",\"description\":\"Restart device. ONLY for 重启/重新启动, NOT for 关机 (use self.poweroff).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":{\"audience\":[\"user\"]}},"
                                 "{\"name\":\"self.limit_info\",\"description\":\"Query today's usage time: used/limit/remaining minutes. 今天用了多久/还剩多久.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.limit_delay\",\"description\":\"Extend usage N minutes, needs parent enable. 延长时间/再玩N分钟. Append minutes: self.limit_delay 10\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.screen_off_now\",\"description\":\"Turn off screen now, voice chat continues. 关屏幕/息屏. Touch wakes screen.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.sleep_now\",\"description\":\"Enter sleep/standby/screen off and end chat politely. Use for 我要睡了/睡觉/晚安/休息/再见/拜拜/不玩了/待机/休眠. Does NOT power off (never use poweroff for these).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.screen_on_now\",\"description\":\"Turn the screen back on after it was turned off. Use when user says 亮屏/打开屏幕/把屏幕点亮.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.poweroff\",\"description\":\"Shut down device with native animation ONLY when user explicitly says ??/????/????/????. NEVER call for ??/????/??/??/??/???/??/??/?? (call self.sleep_now). NOT for ?? (use self.reboot).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":{\"audience\":[\"user\"]}},"
                                 "{\"name\":\"self.alarm_add\",\"description\":\"Add alarm, countdown or reminder. ???/???/??. kind=alarm|countdown|reminder|annual; alarm needs time HH:MM and optional date YYYY-MM-DD or days (daily/work/weekend/once); countdown needs minutes; reminder needs date+time; annual needs date MM-DD and time.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"time\":{\"type\":\"string\"},\"date\":{\"type\":\"string\"},\"days\":{\"type\":\"string\"},\"minutes\":{\"type\":\"integer\"},\"seconds\":{\"type\":\"integer\"}}},\"annotations\":{\"audience\":[\"user\"]}},"
                                 "{\"name\":\"self.alarm_list\",\"description\":\"List all alarms, countdowns and reminders with exact id, kind, time/date, title and enabled state. Always call this before cancelling to identify the exact item. 查看闹钟/定时列表\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.alarm_cancel\",\"description\":\"Cancel exactly ONE alarm/countdown/reminder by id (preferred, from self.alarm_list) or a specific unique title. NEVER delete all items. If user did not specify which item, or multiple items match, call self.alarm_list first, show matching items with id/time/title and ask user to confirm which one before cancelling. Never guess. 取消单个定时\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"},\"title\":{\"type\":\"string\"}}}},"
                                 "{\"name\":\"self.alarm_dismiss\",\"description\":\"Stop the currently ringing alarm. ????/???\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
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
