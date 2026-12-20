/**
 * @file xwplug_alarm.c
 * @brief 闹钟/倒计时/定时提醒/日程提醒/节日提醒插件
 *
 * 端点(经 /api/plugin/alarm/<sub> 访问):
 *   GET  /list      -> 定时列表
 *   POST /add       -> 新增定时
 *   POST /update    -> 修改定时
 *   POST /delete    -> 删除定时
 *   POST /toggle    -> 启用/停用
 *   POST /dismiss   -> 关闭当前响铃
 *
 * 数据持久化: /var/upgrade/alarm_items.txt
 * 运行态摘要: /tmp/alarm_ui.txt (供 xclock 闹钟界面读取)
 */
#include "xwplug_common.h"
#include <fcntl.h>
#include <time.h>
#include <ctype.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* 轻量 JSON 字段提取（仅顶层 key，够插件 API 使用） */
typedef struct {
    const char *start;
    size_t len;
} json_val_t;

static int jget_obj(const char *obj, size_t len, const char *key, json_val_t *out)
{
    if (!obj || !key || !out) return 0;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t plen = strlen(pat);
    const char *end = obj + len;
    const char *p = obj;
    while (p + plen <= end) {
        const char *q = p;
        while (q + plen <= end && strncmp(q, pat, plen) != 0) q++;
        if (q + plen > end) return 0;
        const char *r = q + plen;
        while (r < end && (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n')) r++;
        if (r < end && *r == ':') {
            r++;
            while (r < end && (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n')) r++;
            if (r >= end) return 0;
            if (*r == '"') {
                r++;
                const char *s = r;
                while (r < end && *r != '"') {
                    if (*r == '\\' && r + 1 < end) r++;
                    r++;
                }
                out->start = s;
                out->len = (size_t)(r - s);
                return 1;
            }
            const char *s = r;
            while (r < end && *r != ',' && *r != '}' && *r != ']' && *r != ' ' && *r != '\r' && *r != '\n') r++;
            out->start = s;
            out->len = (size_t)(r - s);
            return 1;
        }
        p = q + plen;
    }
    return 0;
}

static int jval_str(const json_val_t *v, char *out, int osz)
{
    if (!v || !out || osz <= 0) return 0;
    size_t n = v->len;
    if (n > (size_t)osz - 1) n = (size_t)osz - 1;
    memcpy(out, v->start, n);
    out[n] = '\0';
    return 1;
}

static int jval_int(const json_val_t *v, int64_t *out)
{
    if (!v || !out) return 0;
    char buf[32];
    int n = (int)(v->len < sizeof(buf) - 1 ? v->len : sizeof(buf) - 1);
    memcpy(buf, v->start, (size_t)n);
    buf[n] = '\0';
    char *ep = NULL;
    long long val = strtoll(buf, &ep, 10);
    if (ep == buf) return 0;
    *out = (int64_t)val;
    return 1;
}

static int json_object_get_str(const char *obj, size_t len, const char *key, char *out, int osz)
{
    json_val_t v;
    if (!jget_obj(obj, len, key, &v)) return 0;
    return jval_str(&v, out, osz) ? 1 : 0;
}

static int json_object_get_int64(const char *obj, size_t len, const char *key, int64_t *out)
{
    json_val_t v;
    if (!jget_obj(obj, len, key, &v)) return 0;
    return jval_int(&v, out);
}

static int json_object_get(const char *obj, size_t len, const char *key, json_val_t *out)
{
    return jget_obj(obj, len, key, out) ? 1 : 0;
}

static int json_val_to_str(const json_val_t *v, char *out, int osz)
{
    return jval_str(v, out, osz) ? 1 : 0;
}

static int json_val_to_int64(const json_val_t *v, int64_t *out)
{
    return jval_int(v, out);
}

#define ALARM_NAME "alarm"
#define ITEMS_PATH "/var/upgrade/alarm_items.txt"
#define LOCK_PATH  "/var/upgrade/.alarm.lock"
#define UI_PATH    "/tmp/alarm_ui.txt"
#define DISMISS_FLAG "/tmp/alarm_dismiss"
#define LOG_PATH   "/var/upgrade/alarm.log"
#define MAX_ITEMS  32
#define CHIME_BIN  "/var/upgrade/batt_prompt"
#define CHIME_MP3  "/var/upgrade/alarm_chime.mp3"
#define CHIME_WAV  "/var/upgrade/alarm.wav"
#define CUSTOM_CHIME_MP3 "/var/upgrade/alarm_custom.mp3"
#define CUSTOM_CHIME_WAV "/var/upgrade/alarm_custom.wav"
#define TTS_TMP    "/tmp/alarm_tts.mp3"
#define CONF_PATH  "/var/upgrade/xwplug_alarm.conf"

typedef struct {
    int id;
    char kind[16];      /* alarm / countdown / reminder / annual */
    char title[80];
    char time[8];       /* HH:MM */
    char date[16];      /* YYYY-MM-DD (reminder) or MM-DD (annual) */
    int days;           /* bit0=Sun ... bit6=Sat; 0=once */
    long epoch;         /* countdown/reminder/one-shot alarm target */
    int enabled;
    long last_fire;
    long created;
    /* 番茄/计时器扩展字段（旧格式缺省时按普通倒计时处理） */
    int timer_mode;       /* 0=倒计时 1=正计时 */
    int timer_running;    /* 1=运行中 0=暂停/空闲 */
    long timer_paused;    /* 倒计时暂停剩余秒 / 正计时暂停累计秒 */
    long timer_accum;     /* 正计时当前段之前的累计秒 */
    long timer_start;     /* 正计时当前段开始墙上时间 */
} alarm_item_t;

static void alarm_log(const char *msg)
{
    int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    char line[256];
    int n = snprintf(line, sizeof(line), "%ld %s\n", (long)time(NULL), msg);
    if (n > 0) write(fd, line, n);
    close(fd);
}

static int conf_get_str(const char *key, char *out, int osz)
{
    out[0] = '\0';
    FILE *f = fopen(CONF_PATH, "r");
    if (!f) return -1;
    char line[256], pat[48];
    snprintf(pat, sizeof(pat), "%s=", key);
    int found = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, pat, strlen(pat)) == 0) {
            size_t n = strlen(line);
            while (n > 0 && (line[n-1] == '\n' || line[n-1] == '\r' || line[n-1] == ' ' || line[n-1] == '\t')) line[--n] = '\0';
            snprintf(out, (size_t)osz, "%s", line + strlen(pat));
            found = 0;
            break;
        }
    }
    fclose(f);
    return found;
}

static void conf_set_str(const char *key, const char *val)
{
    char tmp[160], pat[48], body[1024];
    snprintf(tmp, sizeof(tmp), "%s.tmp", CONF_PATH);
    snprintf(pat, sizeof(pat), "%s=", key);
    int blen = 0;
    FILE *f = fopen(CONF_PATH, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, pat, strlen(pat)) == 0) continue;
            int n = (int)strlen(line);
            if (blen + n < (int)sizeof(body) - 1) { memcpy(body + blen, line, n); blen += n; }
        }
        fclose(f);
    }
    blen += snprintf(body + blen, sizeof(body) - blen, "%s=%s\n", key, val ? val : "");
    FILE *o = fopen(tmp, "w");
    if (o) { fwrite(body, 1, (size_t)blen, o); fclose(o); rename(tmp, CONF_PATH); }
}

static int lock_open(void)
{
    int fd = open(LOCK_PATH, O_CREAT | O_RDWR, 0644);
    if (fd >= 0) flock(fd, LOCK_EX);
    return fd;
}

static void lock_close(int fd)
{
    if (fd >= 0) { flock(fd, LOCK_UN); close(fd); }
}

static int parse_hm(const char *s, char out[8]);
static int parse_date_ymd(const char *s, int *y, int *mo, int *d);
static long make_epoch(int y, int mo, int d, const char *hm);

static int load_items(alarm_item_t *arr, int max)
{
    FILE *f = fopen(ITEMS_PATH, "r");
    if (!f) return 0;
    char line[512];
    int n = 0;
    while (n < max && fgets(line, sizeof(line), f)) {
        size_t ln = strlen(line);
        while (ln > 0 && (line[ln - 1] == '\n' || line[ln - 1] == '\r')) line[--ln] = '\0';
        if (!line[0]) continue;
        char *fields[15];
        char *p = line;
        int fi = 0;
        while (fi < 15) {
            fields[fi++] = p;
            char *bar = strchr(p, '|');
            if (bar) { *bar = '\0'; p = bar + 1; }
            else break;
        }
        if (fi < 10) continue;
        alarm_item_t it;
        memset(&it, 0, sizeof(it));
        it.id = atoi(fields[0]);
        snprintf(it.kind, sizeof(it.kind), "%s", fields[1]);
        snprintf(it.title, sizeof(it.title), "%s", fields[2]);
        snprintf(it.time, sizeof(it.time), "%s", fields[3]);
        snprintf(it.date, sizeof(it.date), "%s", fields[4]);
        it.days = atoi(fields[5]);
        it.epoch = atol(fields[6]);
        it.enabled = atoi(fields[7]);
        it.last_fire = atol(fields[8]);
        it.created = atol(fields[9]);
        if (fi > 10) it.timer_mode = atoi(fields[10]);
        if (fi > 11) it.timer_running = atoi(fields[11]);
        if (fi > 12) it.timer_paused = atol(fields[12]);
        if (fi > 13) it.timer_accum = atol(fields[13]);
        if (fi > 14) it.timer_start = atol(fields[14]);
        if (fi <= 11 && strcmp(it.kind, "countdown") == 0) {
            it.timer_mode = 0;
            it.timer_running = 1;
        }
        /* 迁移旧版本按 localtime 计算的一次性闹钟/提醒 epoch 到设备墙上时间(UTC 语义) */
        if ((strcmp(it.kind, "alarm") == 0 || strcmp(it.kind, "reminder") == 0) &&
            it.epoch > 0 && strlen(it.date) >= 10) {
            int y = 0, mo = 0, dd = 0;
            if (parse_date_ymd(it.date, &y, &mo, &dd) == 0 && it.time[0]) {
                char hm[8];
                if (parse_hm(it.time, hm) == 0) it.epoch = make_epoch(y, mo, dd, hm);
            }
        }
        arr[n++] = it;
    }
    fclose(f);
    return n;
}

static int save_items(const alarm_item_t *arr, int n)
{
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", ITEMS_PATH);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    for (int i = 0; i < n; i++) {
        fprintf(f, "%d|%s|%s|%s|%s|%d|%ld|%d|%ld|%ld|%d|%d|%ld|%ld|%ld\n",
                arr[i].id, arr[i].kind, arr[i].title, arr[i].time, arr[i].date,
                arr[i].days, arr[i].epoch, arr[i].enabled, arr[i].last_fire, arr[i].created,
                arr[i].timer_mode, arr[i].timer_running, arr[i].timer_paused,
                arr[i].timer_accum, arr[i].timer_start);
    }
    fclose(f);
    return rename(tmp, ITEMS_PATH);
}

static void clean_text(const char *src, char *dst, int size)
{
    int j = 0;
    if (!src) { dst[0] = '\0'; return; }
    while (*src && j < size - 1) {
        unsigned char c = (unsigned char)*src++;
        if (c == '|' || c == '\r' || c == '\n' || c == '\t' || c == '"' || c == '\\') continue;
        if (c < 0x20) continue;
        dst[j++] = (char)c;
    }
    dst[j] = '\0';
    while (j > 0 && dst[j - 1] == ' ') dst[--j] = '\0';
}

static int parse_hm(const char *s, char out[8])
{
    if (!s) return -1;
    while (*s == ' ') s++;
    int h = -1, m = -1;
    if (sscanf(s, "%d:%d", &h, &m) == 2 || sscanf(s, "%2d%2d", &h, &m) == 2) {
        if (h < 0 || h > 23 || m < 0 || m > 59) return -1;
        snprintf(out, 8, "%02d:%02d", h, m);
        return 0;
    }
    return -1;
}

static int parse_days_value(const char *s)
{
    if (!s || !s[0]) return -1;
    if (!strcasecmp(s, "daily") || !strcmp(s, "每天") || !strcmp(s, "每天")) return 127;
    if (!strcasecmp(s, "work") || !strcmp(s, "工作日")) return 62;
    if (!strcasecmp(s, "weekend") || !strcmp(s, "周末")) return 65;
    if (!strcasecmp(s, "once") || !strcmp(s, "一次")) return 0;
    if (isdigit((unsigned char)s[0]) && !strchr(s, ',')) return atoi(s);
    int mask = 0;
    const char *p = s;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == ';') p++;
        if (!*p) break;
        if (strncasecmp(p, "sun", 3) == 0) { mask |= 1; p += 3; }
        else if (strncasecmp(p, "mon", 3) == 0) { mask |= 2; p += 3; }
        else if (strncasecmp(p, "tue", 3) == 0) { mask |= 4; p += 3; }
        else if (strncasecmp(p, "wed", 3) == 0) { mask |= 8; p += 3; }
        else if (strncasecmp(p, "thu", 3) == 0) { mask |= 16; p += 3; }
        else if (strncasecmp(p, "fri", 3) == 0) { mask |= 32; p += 3; }
        else if (strncasecmp(p, "sat", 3) == 0) { mask |= 64; p += 3; }
        else if (isdigit((unsigned char)*p)) {
            int v = atoi(p);
            if (v >= 1 && v <= 7) mask |= (1 << (v % 7));
            while (isdigit((unsigned char)*p)) p++;
        } else {
            p++;
        }
    }
    return mask;
}

static int parse_date_ymd(const char *s, int *y, int *mo, int *d)
{
    if (!s) return -1;
    if (sscanf(s, "%d-%d-%d", y, mo, d) != 3) {
        if (sscanf(s, "%d/%d/%d", y, mo, d) != 3) return -1;
    }
    if (*y < 2000 || *y > 2099 || *mo < 1 || *mo > 12 || *d < 1 || *d > 31) return -1;
    return 0;
}

static int parse_date_md(const char *s, int *mo, int *d)
{
    if (!s) return -1;
    if (sscanf(s, "%d-%d", mo, d) != 2) {
        if (sscanf(s, "%d/%d", mo, d) != 2) return -1;
    }
    if (*mo < 1 || *mo > 12 || *d < 1 || *d > 31) return -1;
    return 0;
}

/* 设备系统时间按本地墙上时间存储（xclock 使用 gmtime_r + UTC_OFFSET=0），
 * 因此闹钟插件统一用 gmtime_r/UTC 计算，避免 gmtime_r 再叠加 +8 导致时间错位。 */
static long days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long)era * 146097L + (long)doe - 719468L;
}

static long make_epoch(int y, int mo, int d, const char *hm)
{
    int h = 0, mi = 0;
    sscanf(hm, "%d:%d", &h, &mi);
    return days_from_civil(y, mo, d) * 86400L + (long)h * 3600L + (long)mi * 60L;
}

static void json_esc(const char *src, char *dst, int size)
{
    int j = 0;
    if (!src) { dst[0] = '\0'; return; }
    for (int i = 0; src[i] && j < size - 2; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = (char)c; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (c == '\r') { dst[j++] = '\\'; dst[j++] = 'r'; }
        else if (c < 0x20) { dst[j++] = ' '; }
        else dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

static const char *body_str(const char *body, int blen, const char *key, char *out, int osz)
{
    out[0] = '\0';
    if (json_object_get_str(body, (size_t)blen, key, out, osz) != 1) out[0] = '\0';
    return out;
}

static int body_has(const char *body, int blen, const char *key, json_val_t *out)
{
    return json_object_get(body, (size_t)blen, key, out) == 1;
}

/* 中国农历/公历节日日期表（2025-2035），date 字段存 "CN:<id>" 表示每年按表计算 */
static const char *cn_holiday_md(const char *id, int year)
{
    static const int years[] = { 2025, 2026, 2027, 2028, 2029, 2030, 2031, 2032, 2033, 2034, 2035 };
    /* 顺序: chunjie, yuanxiao, qingming, duanwu, zhongqiu, chuxi */
    static const char *md[][6] = {
        { "01-29", "02-12", "04-04", "05-31", "10-06", "01-28" },
        { "02-17", "03-03", "04-05", "06-19", "09-25", "02-16" },
        { "02-06", "02-20", "04-05", "06-09", "09-15", "02-05" },
        { "01-26", "02-09", "04-04", "05-28", "10-03", "01-25" },
        { "02-13", "02-27", "04-04", "06-16", "09-22", "02-12" },
        { "02-03", "02-17", "04-05", "06-05", "09-12", "02-02" },
        { "01-23", "02-06", "04-05", "06-24", "10-01", "01-22" },
        { "02-11", "02-25", "04-04", "06-12", "09-19", "02-10" },
        { "01-31", "02-14", "04-04", "06-01", "09-08", "01-30" },
        { "02-19", "03-05", "04-05", "06-20", "09-27", "02-18" },
        { "02-08", "02-22", "04-05", "06-10", "09-16", "02-07" }
    };
    static const char *ids[] = { "chunjie", "yuanxiao", "qingming", "duanwu", "zhongqiu", "chuxi" };
    int idx = -1;
    for (int i = 0; i < 6; i++) if (strcmp(id, ids[i]) == 0) { idx = i; break; }
    if (idx < 0) return "";
    for (int y = 0; y < 11; y++) if (years[y] == year) return md[y][idx];
    return "";
}

static int is_cn_holiday_id(const char *id)
{
    return strcmp(id, "chunjie") == 0 || strcmp(id, "yuanxiao") == 0 ||
           strcmp(id, "qingming") == 0 || strcmp(id, "duanwu") == 0 ||
           strcmp(id, "zhongqiu") == 0 || strcmp(id, "chuxi") == 0;
}

static int annual_next_md(const alarm_item_t *it, long now, int *out_y, int *out_mo, int *out_d, int *out_days)
{
    if (!it || strcmp(it->kind, "annual") != 0) return -1;
    time_t tt = (time_t)now;
    struct tm tmv;
    gmtime_r(&tt, &tmv);
    int y = tmv.tm_year + 1900;
    long today = days_from_civil(y, tmv.tm_mon + 1, tmv.tm_mday);
    for (int add = 0; add <= 2; add++) {
        int yy = y + add, mo = 0, d = 0;
        if (strncmp(it->date, "CN:", 3) == 0) {
            const char *res = cn_holiday_md(it->date + 3, yy);
            if (!res[0] || parse_date_md(res, &mo, &d) != 0) continue;
        } else {
            if (parse_date_md(it->date, &mo, &d) != 0) return -1;
        }
        long target = days_from_civil(yy, mo, d);
        if (target < today) continue;
        if (out_y) *out_y = yy;
        if (out_mo) *out_mo = mo;
        if (out_d) *out_d = d;
        if (out_days) *out_days = (int)(target - today);
        return 0;
    }
    return -1;
}

static int alarm_kind_rank(const char *kind)
{
    if (strcmp(kind, "annual") == 0) return 0;      /* 节日提醒置顶 */
    if (strcmp(kind, "reminder") == 0) return 1;    /* 日程/定时提醒其次 */
    if (strcmp(kind, "countdown") == 0) return 2;   /* 倒计时/正计时 */
    if (strcmp(kind, "alarm") == 0) return 3;       /* 闹钟 */
    return 4;
}

static int alarm_days_left_of(const alarm_item_t *it, long now)
{
    if (!it || strcmp(it->kind, "annual") != 0) return 9999;
    int ny = 0, nmo = 0, nd = 0, dl = -1;
    if (annual_next_md(it, now, &ny, &nmo, &nd, &dl) != 0) return 9999;
    return dl;
}

static int alarm_sort_before(const alarm_item_t *a, const alarm_item_t *b, long now)
{
    int ra = alarm_kind_rank(a->kind), rb = alarm_kind_rank(b->kind);
    if (ra != rb) return ra < rb;
    if (strcmp(a->kind, "annual") == 0) {
        int da = alarm_days_left_of(a, now), db = alarm_days_left_of(b, now);
        if (da != db) return da < db;
        int tc = strcmp(a->time, b->time);
        if (tc != 0) return tc < 0;
    } else if (strcmp(a->kind, "reminder") == 0) {
        if (a->epoch != b->epoch) return a->epoch < b->epoch;
    } else if (strcmp(a->kind, "alarm") == 0) {
        /* 闹钟按时间由远到近（晚 -> 早）；同一时间按一次性目标更远优先 */
        int tc = strcmp(b->time, a->time);
        if (tc != 0) return tc < 0;
        if (a->epoch != b->epoch) return a->epoch > b->epoch;
    } else if (strcmp(a->kind, "countdown") == 0) {
        if (a->timer_running != b->timer_running) return a->timer_running > b->timer_running;
        if (a->epoch != b->epoch) return a->epoch < b->epoch;
    }
    return a->id < b->id;
}

static void sort_items_for_ui(alarm_item_t *arr, int n, long now)
{
    for (int i = 1; i < n; i++) {
        alarm_item_t key = arr[i];
        int j = i - 1;
        while (j >= 0 && alarm_sort_before(&key, &arr[j], now)) {
            arr[j + 1] = arr[j];
            j--;
        }
        arr[j + 1] = key;
    }
}

static void default_title(alarm_item_t *it)
{
    if (it->title[0]) return;
    if (strcmp(it->kind, "countdown") == 0) snprintf(it->title, sizeof(it->title), "倒计时");
    else if (strcmp(it->kind, "reminder") == 0) snprintf(it->title, sizeof(it->title), "定时提醒");
    else if (strcmp(it->kind, "annual") == 0) snprintf(it->title, sizeof(it->title), "节日提醒");
    else snprintf(it->title, sizeof(it->title), "闹钟");
}

static int apply_fields(alarm_item_t *it, const char *body, int blen, int is_new, char *err, int errsz)
{
    char buf[128];
    json_val_t v;
    long now = (long)time(NULL);

    if (body_has(body, blen, "kind", &v) || is_new) {
        if (body_has(body, blen, "kind", &v)) {
            if (json_val_to_str(&v, buf, sizeof(buf)) != 1) buf[0] = '\0';
        } else buf[0] = '\0';
        if (!buf[0]) snprintf(buf, sizeof(buf), "alarm");
        if (!strcasecmp(buf, "clock") || !strcasecmp(buf, "alarm") || !strcasecmp(buf, "闹钟")) snprintf(it->kind, sizeof(it->kind), "alarm");
        else if (!strcasecmp(buf, "timer") || !strcasecmp(buf, "countdown") || !strcasecmp(buf, "倒计时")) snprintf(it->kind, sizeof(it->kind), "countdown");
        else if (!strcasecmp(buf, "schedule") || !strcasecmp(buf, "reminder") || !strcasecmp(buf, "提醒")) snprintf(it->kind, sizeof(it->kind), "reminder");
        else if (!strcasecmp(buf, "annual") || !strcasecmp(buf, "holiday") || !strcasecmp(buf, "festival") || !strcasecmp(buf, "节日")) snprintf(it->kind, sizeof(it->kind), "annual");
        else { snprintf(err, errsz, "invalid kind"); return -1; }
        if (is_new) {
            it->enabled = 1;
            it->created = now;
            it->last_fire = 0;
            it->days = 127;
            it->epoch = 0;
            it->time[0] = '\0';
            it->date[0] = '\0';
            it->title[0] = '\0';
        }
    }

    if (body_has(body, blen, "title", &v)) {
        if (json_val_to_str(&v, buf, sizeof(buf)) == 1) clean_text(buf, it->title, sizeof(it->title));
    }

    if (strcmp(it->kind, "countdown") == 0) {
        int minutes = 0, seconds = 0;
        if (body_has(body, blen, "minutes", &v)) { int64_t n = 0; if (json_val_to_int64(&v, &n) == 1) minutes = (int)n; }
        if (body_has(body, blen, "seconds", &v)) { int64_t n = 0; if (json_val_to_int64(&v, &n) == 1) seconds = (int)n; }
        if (minutes <= 0 && seconds <= 0) {
            if (!body_has(body, blen, "minutes", &v) && !is_new) { /* keep old epoch on update */ }
            else { snprintf(err, errsz, "minutes or seconds required"); return -1; }
        } else {
            long dur = (long)minutes * 60L + seconds;
            if (dur <= 0 || dur > 7L * 86400L) { snprintf(err, errsz, "countdown out of range"); return -1; }
            it->epoch = now + dur;
        }
        if (it->epoch <= 0) { snprintf(err, errsz, "countdown target invalid"); return -1; }
        it->days = 0;
        it->timer_mode = 0;
        it->timer_running = 1;
        it->timer_paused = 0;
        it->timer_accum = 0;
        it->timer_start = 0;
    } else if (strcmp(it->kind, "annual") == 0) {
        char datebuf[32] = "", timebuf[16] = "";
        if (body_has(body, blen, "date", &v) && json_val_to_str(&v, buf, sizeof(buf)) == 1) clean_text(buf, datebuf, sizeof(datebuf));
        if (body_has(body, blen, "time", &v) && json_val_to_str(&v, buf, sizeof(buf)) == 1) clean_text(buf, timebuf, sizeof(timebuf));
        if (!datebuf[0]) snprintf(datebuf, sizeof(datebuf), "%s", it->date);
        if (!timebuf[0]) snprintf(timebuf, sizeof(timebuf), "%s", it->time);
        int mo = 0, d = 0, y = 0;
        char hm[8];
        if (parse_hm(timebuf, hm) != 0) { snprintf(err, errsz, "time must be HH:MM"); return -1; }
        if (strncmp(datebuf, "CN:", 3) == 0) {
            if (!is_cn_holiday_id(datebuf + 3)) { snprintf(err, errsz, "unknown chinese holiday"); return -1; }
            snprintf(it->date, sizeof(it->date), "%s", datebuf);
        } else {
            if (parse_date_ymd(datebuf, &y, &mo, &d) == 0) {
                /* YYYY-MM-DD -> MM-DD */
            } else if (parse_date_md(datebuf, &mo, &d) != 0) {
                snprintf(err, errsz, "date must be MM-DD or CN:<holiday>"); return -1;
            }
            snprintf(it->date, sizeof(it->date), "%02d-%02d", mo, d);
        }
        snprintf(it->time, sizeof(it->time), "%s", hm);
        it->days = 0;
        it->epoch = 0;
    } else {
        /* alarm / reminder */
        char datebuf[32] = "", timebuf[16] = "";
        if (body_has(body, blen, "date", &v) && json_val_to_str(&v, buf, sizeof(buf)) == 1) clean_text(buf, datebuf, sizeof(datebuf));
        if (body_has(body, blen, "time", &v) && json_val_to_str(&v, buf, sizeof(buf)) == 1) clean_text(buf, timebuf, sizeof(timebuf));
        if (!datebuf[0]) snprintf(datebuf, sizeof(datebuf), "%s", it->date);
        if (!timebuf[0]) snprintf(timebuf, sizeof(timebuf), "%s", it->time);
        char hm[8];
        if (parse_hm(timebuf, hm) != 0) { snprintf(err, errsz, "time must be HH:MM"); return -1; }
        snprintf(it->time, sizeof(it->time), "%s", hm);

        if (strcmp(it->kind, "reminder") == 0) {
            int y = 0, mo = 0, d = 0;
            time_t nowt = time(NULL);
            struct tm tmv;
            gmtime_r(&nowt, &tmv);
            if (datebuf[0]) {
                if (parse_date_ymd(datebuf, &y, &mo, &d) != 0) { snprintf(err, errsz, "date must be YYYY-MM-DD"); return -1; }
            } else {
                y = tmv.tm_year + 1900; mo = tmv.tm_mon + 1; d = tmv.tm_mday;
            }
            snprintf(it->date, sizeof(it->date), "%04d-%02d-%02d", y, mo, d);
            long ep = make_epoch(y, mo, d, hm);
            if (ep <= nowt) {
                if (datebuf[0]) { snprintf(err, errsz, "reminder time is in the past"); return -1; }
                /* no date and time already passed: roll to tomorrow */
                ep += 86400L;
                time_t t2 = (time_t)ep;
                gmtime_r(&t2, &tmv);
                snprintf(it->date, sizeof(it->date), "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
            }
            it->epoch = ep;
            it->days = 0;
        } else {
            int has_days = body_has(body, blen, "days", &v);
            int days_val = -1;
            if (has_days) {
                int64_t n = 0;
                if (json_val_to_int64(&v, &n) == 1) {
                    days_val = (int)n;
                } else if (json_val_to_str(&v, buf, sizeof(buf)) == 1) {
                    days_val = parse_days_value(buf);
                }
            }
            if (body_has(body, blen, "weekdays", &v)) {
                if (json_val_to_str(&v, buf, sizeof(buf)) == 1) { int dv = parse_days_value(buf); if (dv >= 0) days_val = dv; }
            }
            if (datebuf[0]) {
                int y = 0, mo = 0, d = 0;
                if (parse_date_ymd(datebuf, &y, &mo, &d) != 0) { snprintf(err, errsz, "date must be YYYY-MM-DD"); return -1; }
                snprintf(it->date, sizeof(it->date), "%04d-%02d-%02d", y, mo, d);
                long ep = make_epoch(y, mo, d, hm);
                long nowt = (long)time(NULL);
                if (ep <= nowt + 2) {
                    /* 目标时间已过（如“今天”的闹钟）：自动顺延到下一次未来时间，避免立刻响铃 */
                    do { ep += 86400L; } while (ep <= nowt + 2);
                    time_t t2 = (time_t)ep;
                    struct tm tmv2;
                    gmtime_r(&t2, &tmv2);
                    snprintf(it->date, sizeof(it->date), "%04d-%02d-%02d",
                             tmv2.tm_year + 1900, tmv2.tm_mon + 1, tmv2.tm_mday);
                }
                it->epoch = ep;
                it->days = 0;
                if (is_new) it->last_fire = now;
            } else {
                it->date[0] = '\0';
                it->epoch = 0;
                if (days_val >= 0) it->days = days_val & 127;
                else if (is_new) it->days = 127;
                if (is_new) it->last_fire = now;
            }
        }
    }
    default_title(it);
    return 0;
}

/* ---- 本地 HTTP 调用 xclock 闹钟界面 ---- */
static int local_post_9090(const char *path, const char *json_body)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(8090);
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); return -1; }
    char req[1024];
    int blen = json_body ? (int)strlen(json_body) : 0;
    int n = snprintf(req, sizeof(req),
                     "POST %s HTTP/1.0\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n%s",
                     path, blen, json_body ? json_body : "");
    if (n > 0) write(fd, req, (size_t)n);
    char buf[128];
    (void)read(fd, buf, sizeof(buf));
    close(fd);
    return 0;
}

static void stop_alarm_audio(void)
{
    const char *cmd = "{\"cmd\":\"stop_media\"}";
    int fd = open("/tmp/sair_cmd.json.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    (void)!write(fd, cmd, strlen(cmd));
    close(fd);
    rename("/tmp/sair_cmd.json.tmp", "/tmp/sair_cmd.json");
}

static pid_t play_audio_async(const char *path, int is_mp3)
{
    if (!path || !path[0]) return -1;
    if (access(CHIME_BIN, X_OK) != 0 || access(path, R_OK) != 0) return -1;
    pid_t p = fork();
    if (p != 0) return p;
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd >= 0) { dup2(nullfd, 1); dup2(nullfd, 2); close(nullfd); }
    if (is_mp3) execl(CHIME_BIN, "batt_prompt", "mp3", path, "/tmp/alarm_ringing", (char *)NULL);
    else execl(CHIME_BIN, "batt_prompt", "file", path, "/tmp/alarm_ringing", (char *)NULL);
    _exit(127);
}

static void play_chime(void)
{
    if (xwplug_conf_get("alarm", "custom_chime_enable", 0)) {
        if (access(CUSTOM_CHIME_MP3, R_OK) == 0) { play_audio_async(CUSTOM_CHIME_MP3, 1); return; }
        if (access(CUSTOM_CHIME_WAV, R_OK) == 0) { play_audio_async(CUSTOM_CHIME_WAV, 0); return; }
    }
    if (access(CHIME_MP3, R_OK) == 0) play_audio_async(CHIME_MP3, 1);
    else play_audio_async(CHIME_WAV, 0);
}

static const char *fallback_voice_path(const char *kind)
{
    if (kind && strcmp(kind, "countdown") == 0) return "/var/upgrade/alarm_voice_countdown.mp3";
    if (kind && strcmp(kind, "reminder") == 0) return "/var/upgrade/alarm_voice_reminder.mp3";
    if (kind && strcmp(kind, "annual") == 0) return "/var/upgrade/alarm_voice_annual.mp3";
    return "/var/upgrade/alarm_voice_alarm.mp3";
}

static int play_fallback_voice(const char *kind)
{
    const char *p = fallback_voice_path(kind);
    if (access(p, R_OK) != 0) return -1;
    return play_audio_async(p, 1) < 0 ? -1 : 0;
}

/* 默认名称（无自定义内容）不播报通用语音，避免只念“闹钟时间到了” */
static int is_generic_title(const char *t)
{
    if (!t || !t[0]) return 1;
    return strcmp(t, "闹钟") == 0 || strcmp(t, "倒计时") == 0 ||
           strcmp(t, "定时提醒") == 0 || strcmp(t, "节日提醒") == 0 ||
           strcmp(t, "提醒") == 0;
}

static void build_tts_text(const char *kind, const char *title, char *out, int osz)
{
    out[0] = '\0';
    if (is_generic_title(title)) return;
    if (kind && strcmp(kind, "annual") == 0)
        snprintf(out, (size_t)osz, "小智提醒你，今天是%s。", title);
    else if (kind && strcmp(kind, "alarm") == 0)
        snprintf(out, (size_t)osz, "小智提醒你，%s的时间到了。", title);
    else
        snprintf(out, (size_t)osz, "小智提醒你，%s时间到了。", title);
}

static void url_encode(const char *src, char *dst, int osz)
{
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && o < osz - 4; p++) {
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

/* 从 HA 控制台 :8095/tts?text=... 拉取 MP3 到 tmpfs，失败返回 -1（短超时） */
static int fetch_tts_to_file(const char *text, const char *out_path)
{
    char base[200];
    if (conf_get_str("tts_base", base, sizeof(base)) != 0 || !base[0]) return -1;
    while (strlen(base) > 7 && base[strlen(base) - 1] == '/') base[strlen(base) - 1] = '\0';
    if (strncmp(base, "http://", 7) != 0) return -1;
    const char *p = base + 7;
    const char *slash = strchr(p, '/');
    char hostport[128];
    size_t hplen = slash ? (size_t)(slash - p) : strlen(p);
    if (hplen == 0 || hplen >= sizeof(hostport)) return -1;
    memcpy(hostport, p, hplen);
    hostport[hplen] = '\0';
    const char *urlpath = slash ? slash : "/tts";
    char host[96];
    int port = 80;
    snprintf(host, sizeof(host), "%s", hostport);
    char *colon = strchr(host, ':');
    if (colon) { *colon = '\0'; port = atoi(colon + 1); if (port <= 0) port = 80; }
    if (!host[0] || port <= 0) return -1;

    char enc[640];
    url_encode(text, enc, sizeof(enc));
    char target[1024];
    snprintf(target, sizeof(target), "%s%stext=%s", urlpath, strchr(urlpath, '?') ? "&" : "?", enc);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = inet_addr(host);
    if (sa.sin_addr.s_addr == 0xffffffffu) { close(fd); return -1; }

    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int cr = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (cr != 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (cr != 0) {
        struct pollfd pfd;
        pfd.fd = fd; pfd.events = POLLOUT; pfd.revents = 0;
        if (poll(&pfd, 1, 2200) <= 0) { close(fd); return -1; }
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) { close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, fl);
    struct timeval tv;
    tv.tv_sec = 7; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[1400];
    int rn = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                      target, host);
    if (rn <= 0 || rn >= (int)sizeof(req)) { close(fd); return -1; }
    int sent = 0;
    while (sent < rn) {
        ssize_t w = write(fd, req + sent, (size_t)(rn - sent));
        if (w <= 0) { close(fd); return -1; }
        sent += (int)w;
    }

    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.tmp", out_path);
    int ofd = -1, body = 0, status_ok = 0, complete = 0, body_bytes = 0;
    char hdr[2048];
    int hlen = 0;
    unsigned char rbuf[1024];
    while (1) {
        ssize_t n = read(fd, rbuf, sizeof(rbuf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) { complete = 1; break; }
        if (!body) {
            int old_hlen = hlen;
            if (hlen + (int)n >= (int)sizeof(hdr) - 1) break;
            memcpy(hdr + hlen, rbuf, (size_t)n);
            hlen += (int)n;
            hdr[hlen] = '\0';
            char *sep = strstr(hdr, "\r\n\r\n");
            if (sep) {
                body = 1;
                if (strncmp(hdr, "HTTP/1.", 7) == 0 && strstr(hdr, " 200")) status_ok = 1;
                if (!status_ok) break;
                ofd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (ofd < 0) break;
                int consumed_this = (int)(sep + 4 - hdr) - old_hlen;
                int rem = (int)n - consumed_this;
                if (rem > 0) {
                    if (write(ofd, rbuf + consumed_this, (size_t)rem) != rem) break;
                    body_bytes += rem;
                }
            }
        } else {
            if (write(ofd, rbuf, (size_t)n) != (ssize_t)n) break;
            body_bytes += (int)n;
            if (body_bytes > 262144) break;
        }
    }
    close(fd);
    if (ofd >= 0) close(ofd);
    if (complete && status_ok && body_bytes > 200) {
        if (rename(tmp, out_path) == 0) return 0;
    }
    unlink(tmp);
    return -1;
}

static int play_voice_text(const char *text)
{
    static char cached[192] = "";
    if (!text || !text[0]) return -1;
    if (access(DISMISS_FLAG, F_OK) == 0) return -1;
    if (strcmp(cached, text) != 0 || access(TTS_TMP, R_OK) != 0) {
        if (fetch_tts_to_file(text, TTS_TMP) != 0) {
            cached[0] = '\0';
            alarm_log("tts fetch failed");
            return -1;
        }
        snprintf(cached, sizeof(cached), "%s", text);
    }
    if (access(DISMISS_FLAG, F_OK) == 0) return -1;
    if (play_audio_async(TTS_TMP, 1) < 0) return -1;
    return 0;
}

/* 播报策略：
 * - 已配置 TTS（HA 控制台）且有自定义名称：播报具体内容；
 * - 已配置 TTS 但名称为默认值（无内容）：不播通用语音；
 * - 未配置 TTS（无 HA）或 TTS 拉取失败：回退内置类型提示音 MP3，保证无 HA 兼容。 */
static int announce_ring(const char *kind, const char *title)
{
    char text[160], base[200];
    build_tts_text(kind, title, text, sizeof(text));
    conf_get_str("tts_base", base, sizeof(base));
    if (base[0]) {
        if (text[0]) {
            if (play_voice_text(text) == 0) return 1;
        } else {
            return 0;
        }
    }
    return play_fallback_voice(kind) == 0 ? 1 : 0;
}

static void alarm_child(void)
{
    prctl(PR_SET_NAME, "xwplug-alarm-t");
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() == 1) _exit(0);

    int ringing = 0;
    long next_chime = 0, next_voice = 0;
    char ring_title[96] = "", ring_text[160] = "", ring_kind[16] = "";
    alarm_item_t items[MAX_ITEMS];

    while (1) {
        long now = (long)time(NULL);
        while (waitpid(-1, NULL, WNOHANG) > 0) { }
        time_t tt = (time_t)now;
        struct tm tmv;
        gmtime_r(&tt, &tmv);
        char hm_now[8];
        snprintf(hm_now, sizeof(hm_now), "%02d:%02d", tmv.tm_hour, tmv.tm_min);

        if (ringing && access(DISMISS_FLAG, F_OK) == 0) {
            unlink(DISMISS_FLAG);
            unlink("/tmp/alarm_ringing");
            stop_alarm_audio();
            ringing = 0;
            local_post_9090("/api/alarm/hide", "{}");
            ring_title[0] = '\0';
            ring_text[0] = '\0';
            ring_kind[0] = '\0';
            next_chime = 0;
            next_voice = 0;
        }

        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        int changed = 0;
        char fire_title[96] = "", fire_text[160] = "", fire_kind[16] = "";
        for (int i = 0; i < n; i++) {
            alarm_item_t *it = &items[i];
            if (!it->enabled) continue;
            int fire = 0;
            if (strcmp(it->kind, "countdown") == 0) {
                if (it->timer_mode == 0 && it->timer_running && it->epoch > 0 &&
                    now >= it->epoch && now - it->last_fire >= 5) fire = 1;
            } else if (strcmp(it->kind, "reminder") == 0) {
                if (it->epoch > 0 && now >= it->epoch && now - it->last_fire >= 5) fire = 1;
            } else if (strcmp(it->kind, "alarm") == 0) {
                if (it->epoch > 0) {
                    if (now >= it->epoch && now - it->last_fire >= 5) fire = 1;
                } else if (strcmp(it->time, hm_now) == 0) {
                    int wd_ok = (it->days == 0) || (it->days & (1 << tmv.tm_wday));
                    if (wd_ok && (it->last_fire / 60 != now / 60)) fire = 1;
                }
            } else if (strcmp(it->kind, "annual") == 0) {
                char md[8];
                snprintf(md, sizeof(md), "%02d-%02d", tmv.tm_mon + 1, tmv.tm_mday + 0);
                const char *want_md = it->date;
                if (strncmp(it->date, "CN:", 3) == 0) {
                    const char *resolved = cn_holiday_md(it->date + 3, tmv.tm_year + 1900);
                    if (!resolved[0]) want_md = "";
                    else want_md = resolved;
                }
                if (want_md[0] && strcmp(want_md, md) == 0 && strcmp(it->time, hm_now) == 0 && now - it->last_fire >= 3600)
                    fire = 1;
            }
            if (fire) {
                it->last_fire = now;
                if (strcmp(it->kind, "countdown") == 0 || strcmp(it->kind, "reminder") == 0 ||
                    (strcmp(it->kind, "alarm") == 0 && (it->days == 0 || it->epoch > 0))) {
                    it->enabled = 0;
                    if (strcmp(it->kind, "countdown") == 0) {
                        it->timer_running = 0;
                        it->timer_paused = 0;
                        it->epoch = 0;
                    }
                }
                changed = 1;
                snprintf(fire_kind, sizeof(fire_kind), "%s", it->kind);
                snprintf(fire_title, sizeof(fire_title), "%s", it->title);
                const char *kind_cn = "闹钟";
                if (strcmp(it->kind, "countdown") == 0) kind_cn = "倒计时结束";
                else if (strcmp(it->kind, "reminder") == 0) kind_cn = "定时提醒";
                else if (strcmp(it->kind, "annual") == 0) kind_cn = "节日提醒";
                if (strcmp(it->kind, "alarm") == 0) {
                    if (it->time[0]) snprintf(fire_text, sizeof(fire_text), "%s · %s", kind_cn, it->time);
                    else snprintf(fire_text, sizeof(fire_text), "%s", kind_cn);
                } else if (strcmp(it->kind, "reminder") == 0) {
                    snprintf(fire_text, sizeof(fire_text), "%s · %s %s", kind_cn, it->date, it->time);
                } else if (strcmp(it->kind, "annual") == 0) {
                    snprintf(fire_text, sizeof(fire_text), "%s · %s", kind_cn, it->time);
                } else {
                    snprintf(fire_text, sizeof(fire_text), "%s", kind_cn);
                }
                alarm_log(fire_text);
            }
        }
        if (changed) save_items(items, n);
        lock_close(lk);

        if (fire_title[0]) {
            unlink(DISMISS_FLAG);
            int rfd = open("/tmp/alarm_ringing", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (rfd >= 0) close(rfd);
            snprintf(ring_title, sizeof(ring_title), "%s", fire_title);
            snprintf(ring_text, sizeof(ring_text), "%s", fire_text);
            snprintf(ring_kind, sizeof(ring_kind), "%s", fire_kind);
            ringing = 1;
            char esc_title[220], esc_text[360], showj[700];
            json_esc(ring_title, esc_title, sizeof(esc_title));
            json_esc(ring_text, esc_text, sizeof(esc_text));
            snprintf(showj, sizeof(showj), "{\"title\":\"%s\",\"text\":\"%s\"}", esc_title, esc_text);
            local_post_9090("/api/alarm/show", showj);
            int voice_en = xwplug_conf_get("alarm", "voice_enable", 1);
            int chime_en = xwplug_conf_get("alarm", "chime_enable", 1);
            int spoke = 0;
            if (voice_en && access(DISMISS_FLAG, F_OK) != 0) {
                if (announce_ring(ring_kind, ring_title) == 1) spoke = 1;
            }
            now = (long)time(NULL);
            if (access(DISMISS_FLAG, F_OK) == 0) {
                next_chime = 0;
                next_voice = 0;
            } else {
                if (chime_en && !spoke) {
                    play_chime();
                    next_chime = now + 4;
                } else {
                    next_chime = now + 6;
                }
                next_voice = now + 18;
            }
        }

        if (ringing) {
            long tnow = (long)time(NULL);
            if (next_voice > 0 && tnow >= next_voice) {
                int voice_en = xwplug_conf_get("alarm", "voice_enable", 1);
                if (voice_en) {
                    if (announce_ring(ring_kind, ring_title) == 1) {
                        long t2 = (long)time(NULL);
                        next_voice = t2 + 18;
                        next_chime = t2 + 6;
                    } else {
                        next_voice = (long)time(NULL) + 18;
                    }
                } else {
                    next_voice = tnow + 18;
                }
            }
            if (next_chime > 0 && (long)time(NULL) >= next_chime) {
                if (xwplug_conf_get("alarm", "chime_enable", 1)) play_chime();
                next_chime = (long)time(NULL) + 4;
            }
        }

        /* 写 UI 摘要文件（/tmp tmpfs, 1s 刷新无闪存磨损） */
        long ui_now = (long)time(NULL);
        sort_items_for_ui(items, n, ui_now);
        FILE *uf = fopen(UI_PATH, "w");
        if (uf) {
            fprintf(uf, "ring=%d\n", ringing ? 1 : 0);
            fprintf(uf, "ring_title=%s\n", ring_title);
            fprintf(uf, "ring_text=%s\n", ring_text);
            int line_no = 0;
            for (int i = 0; i < n && line_no < 6; i++) {
                alarm_item_t *it = &items[i];
                if (!it->enabled) continue;
                char desc[160] = "";
                int line_days = -1;
                const char *line_name = it->title;
                if (strcmp(it->kind, "alarm") == 0) {
                    if (it->epoch > 0) {
                        time_t ft = (time_t)it->epoch;
                        struct tm ftm;
                        gmtime_r(&ft, &ftm);
                        snprintf(desc, sizeof(desc), "%02d-%02d %02d:%02d %s", ftm.tm_mon + 1, ftm.tm_mday, ftm.tm_hour, ftm.tm_min, it->title);
                    } else {
                        const char *d = "每天";
                        if (it->days == 62) d = "工作日";
                        else if (it->days == 65) d = "周末";
                        else if (it->days == 0) d = "一次";
                        else if (it->days > 0 && it->days != 127) d = "自定义";
                        snprintf(desc, sizeof(desc), "%s %s %s", d, it->time, it->title);
                    }
                } else if (strcmp(it->kind, "countdown") == 0) {
                    if (it->timer_mode == 1) {
                        long el = it->timer_running ? (it->timer_accum + (ui_now - it->timer_start)) : it->timer_paused;
                        if (el < 0) el = 0;
                        if (el >= 3600) snprintf(desc, sizeof(desc), "正计时 %ld:%02ld:%02ld %s", el / 3600, (el % 3600) / 60, el % 60, it->title);
                        else snprintf(desc, sizeof(desc), "正计时 %02ld:%02ld %s", el / 60, el % 60, it->title);
                    } else {
                        long rem = it->timer_running ? (it->epoch - ui_now) : it->timer_paused;
                        if (rem < 0) rem = 0;
                        if (rem >= 3600) snprintf(desc, sizeof(desc), "倒计时 %ld:%02ld:%02ld %s", rem / 3600, (rem % 3600) / 60, rem % 60, it->title);
                        else snprintf(desc, sizeof(desc), "倒计时 %02ld:%02ld %s", rem / 60, rem % 60, it->title);
                    }
                } else if (strcmp(it->kind, "reminder") == 0) {
                    snprintf(desc, sizeof(desc), "%s %s %s", it->date, it->time, it->title);
                } else {
                    int ny = 0, nmo = 0, nd = 0, dl = -1;
                    if (annual_next_md(it, ui_now, &ny, &nmo, &nd, &dl) == 0) {
                        line_days = dl;
                        if (dl == 0) snprintf(desc, sizeof(desc), "%s 今天", it->title);
                        else snprintf(desc, sizeof(desc), "%s 还有%d天", it->title, dl);
                    } else {
                        snprintf(desc, sizeof(desc), "%s 节日提醒", it->title);
                    }
                }
                fprintf(uf, "line%d=%s\n", line_no + 1, desc);
                fprintf(uf, "line_id%d=%d\n", line_no + 1, it->id);
                fprintf(uf, "line_kind%d=%s\n", line_no + 1, it->kind);
                fprintf(uf, "line_name%d=%s\n", line_no + 1, line_name ? line_name : "");
                fprintf(uf, "line_days%d=%d\n", line_no + 1, line_days);
                line_no++;
            }
            for (int k = line_no + 1; k <= 6; k++) {
                fprintf(uf, "line%d=\n", k);
                fprintf(uf, "line_id%d=0\n", k);
                fprintf(uf, "line_kind%d=\n", k);
                fprintf(uf, "line_name%d=\n", k);
                fprintf(uf, "line_days%d=-1\n", k);
            }
            int focus = -1, first_cd = -1;
            for (int i = 0; i < n; i++) {
                if (!items[i].enabled || strcmp(items[i].kind, "countdown") != 0) continue;
                if (first_cd < 0) first_cd = i;
                if (strstr(items[i].title, "番茄") || strstr(items[i].title, "正计时")) { focus = i; break; }
            }
            if (focus < 0) focus = first_cd;
            long prem = 0, pelapsed = 0;
            int pmode = 0, pstate = 0;
            char ptitle[80] = "";
            if (focus >= 0) {
                pmode = items[focus].timer_mode ? 1 : 0;
                pstate = items[focus].timer_running ? 1 : 2;
                if (pmode == 1) {
                    pelapsed = items[focus].timer_running
                        ? (items[focus].timer_accum + (ui_now - items[focus].timer_start))
                        : items[focus].timer_paused;
                    if (pelapsed < 0) pelapsed = 0;
                } else {
                    prem = items[focus].timer_running ? (items[focus].epoch - ui_now) : items[focus].timer_paused;
                    if (prem < 0) prem = 0;
                }
                snprintf(ptitle, sizeof(ptitle), "%s", items[focus].title);
            }
            fprintf(uf, "pomo_mode=%d\n", pmode);
            fprintf(uf, "pomo_state=%d\n", pstate);
            fprintf(uf, "pomo_rem=%ld\n", prem);
            fprintf(uf, "pomo_elapsed=%ld\n", pelapsed);
            fprintf(uf, "pomo_title=%s\n", ptitle);
            fclose(uf);
        }

        usleep(200 * 1000); /* 200ms 刷新 UI 摘要，保证机器页面按钮状态及时同步 */
    }
}

int plug_init(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        alarm_child();
        _exit(0);
    }
    return 0;
}

/* ---- 请求处理 ---- */
static void put_item_json(const alarm_item_t *it, char *out, int outsz)
{
    char t[160], next_date[16] = "";
    int days_left = -1;
    if (strcmp(it->kind, "annual") == 0) {
        int ny = 0, nmo = 0, nd = 0, dl = -1;
        if (annual_next_md(it, (long)time(NULL), &ny, &nmo, &nd, &dl) == 0) {
            snprintf(next_date, sizeof(next_date), "%04d-%02d-%02d", ny, nmo, nd);
            days_left = dl;
        }
    }
    json_esc(it->title, t, sizeof(t));
    snprintf(out, outsz,
             "{\"id\":%d,\"kind\":\"%s\",\"title\":\"%s\",\"time\":\"%s\",\"date\":\"%s\","
             "\"days\":%d,\"epoch\":%ld,\"enabled\":%d,\"last_fire\":%ld,"
             "\"timer_mode\":%d,\"timer_running\":%d,\"timer_paused\":%ld,\"timer_accum\":%ld,\"timer_start\":%ld,"
             "\"next_date\":\"%s\",\"days_left\":%d}",
             it->id, it->kind, t, it->time, it->date, it->days, it->epoch,
             it->enabled, it->last_fire, it->timer_mode, it->timer_running,
             it->timer_paused, it->timer_accum, it->timer_start, next_date, days_left);
}

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/list") == 0 && strcmp(req->method, "GET") == 0) {
        alarm_item_t items[MAX_ITEMS];
        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        lock_close(lk);
        long nowt = (long)time(NULL);
        sort_items_for_ui(items, n, nowt);
        int voice_en = xwplug_conf_get("alarm", "voice_enable", 1) ? 1 : 0;
        int chime_en = xwplug_conf_get("alarm", "chime_enable", 1) ? 1 : 0;
        int custom_en = xwplug_conf_get("alarm", "custom_chime_enable", 0) ? 1 : 0;
        int custom_ok = (access(CUSTOM_CHIME_MP3, R_OK) == 0 || access(CUSTOM_CHIME_WAV, R_OK) == 0) ? 1 : 0;
        char tts_base[200]; conf_get_str("tts_base", tts_base, sizeof(tts_base));
        int pos = snprintf(resp, resp_size,
                           "{\"ok\":true,\"now\":%ld,\"config\":{\"voice_enable\":%d,\"chime_enable\":%d,\"custom_chime_enable\":%d,\"custom_chime_exists\":%d,\"tts_ready\":%d},\"items\":[",
                           nowt, voice_en, chime_en, custom_en, custom_ok, tts_base[0] ? 1 : 0);
        for (int i = 0; i < n && pos < resp_size - 520; i++) {
            char one[512];
            put_item_json(&items[i], one, sizeof(one));
            if (i) APPEND_PRINTF(resp, pos, resp_size, ",");
            APPEND_PRINTF(resp, pos, resp_size, "%s", one);
        }
        APPEND_PRINTF(resp, pos, resp_size, "]}");
        return 200;
    }

    if ((strcmp(req->path, "/add") == 0 || strcmp(req->path, "/update") == 0) && strcmp(req->method, "POST") == 0) {
        int is_update = (strcmp(req->path, "/update") == 0);
        alarm_item_t items[MAX_ITEMS];
        char err[64] = "";
        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        int idx = -1;
        int target_id = -1;
        if (is_update) {
            json_val_t v;
            if (json_object_get(req->body, (size_t)req->body_len, "id", &v) == 1) {
                int64_t idv = -1;
                if (json_val_to_int64(&v, &idv) == 1) target_id = (int)idv;
            }
            for (int i = 0; i < n; i++) if (items[i].id == target_id) { idx = i; break; }
            if (idx < 0) { lock_close(lk); snprintf(resp, resp_size, "{\"error\":\"item not found\"}"); return 404; }
        } else {
            if (n >= MAX_ITEMS) { lock_close(lk); snprintf(resp, resp_size, "{\"error\":\"too many items\"}"); return 400; }
            int max_id = 0;
            for (int i = 0; i < n; i++) if (items[i].id > max_id) max_id = items[i].id;
            idx = n++;
            memset(&items[idx], 0, sizeof(items[idx]));
            items[idx].id = max_id + 1;
        }
        if (apply_fields(&items[idx], req->body, req->body_len, !is_update, err, sizeof(err)) != 0) {
            lock_close(lk);
            snprintf(resp, resp_size, "{\"error\":\"%s\"}", err[0] ? err : "invalid fields");
            return 400;
        }
        if (is_update) {
            /* enabled 可选 */
            json_val_t ev;
            if (json_object_get(req->body, (size_t)req->body_len, "enabled", &ev) == 1) {
                int64_t nv = 1;
                if (json_val_to_int64(&ev, &nv) == 1) items[idx].enabled = nv ? 1 : 0;
            }
        }
        int rc = save_items(items, n);
        lock_close(lk);
        if (rc != 0) { snprintf(resp, resp_size, "{\"error\":\"save failed\"}"); return 500; }
        char one[512];
        put_item_json(&items[idx], one, sizeof(one));
        snprintf(resp, resp_size, "{\"ok\":true,\"item\":%s}", one);
        return 200;
    }

    if (strcmp(req->path, "/delete") == 0 && strcmp(req->method, "POST") == 0) {
        json_val_t v;
        int target = -1;
        if (json_object_get(req->body, (size_t)req->body_len, "id", &v) == 1) {
            int64_t iv = -1; if (json_val_to_int64(&v, &iv) == 1) target = (int)iv;
        }
        alarm_item_t items[MAX_ITEMS];
        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        int out_n = 0, found = 0;
        for (int i = 0; i < n; i++) {
            if (items[i].id == target) { found = 1; continue; }
            items[out_n++] = items[i];
        }
        if (found) save_items(items, out_n);
        lock_close(lk);
        if (!found) { snprintf(resp, resp_size, "{\"error\":\"item not found\"}"); return 404; }
        snprintf(resp, resp_size, "{\"ok\":true,\"deleted\":%d}", target);
        return 200;
    }

    if (strcmp(req->path, "/toggle") == 0 && strcmp(req->method, "POST") == 0) {
        json_val_t v;
        int target = -1, enable = -1;
        if (json_object_get(req->body, (size_t)req->body_len, "id", &v) == 1) {
            int64_t iv = -1; if (json_val_to_int64(&v, &iv) == 1) target = (int)iv;
        }
        if (json_object_get(req->body, (size_t)req->body_len, "enabled", &v) == 1) {
            int64_t iv = 1; if (json_val_to_int64(&v, &iv) == 1) enable = iv ? 1 : 0;
        }
        alarm_item_t items[MAX_ITEMS];
        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        int idx = -1;
        for (int i = 0; i < n; i++) if (items[i].id == target) { idx = i; break; }
        if (idx < 0) { lock_close(lk); snprintf(resp, resp_size, "{\"error\":\"item not found\"}"); return 404; }
        items[idx].enabled = (enable >= 0) ? enable : !items[idx].enabled;
        if (items[idx].enabled) {
            long nowt = (long)time(NULL);
            if (strcmp(items[idx].kind, "countdown") == 0 && items[idx].timer_mode == 0 && items[idx].epoch <= nowt) {
                items[idx].epoch = nowt + 25 * 60;
                items[idx].timer_running = 1;
                items[idx].timer_paused = 0;
            } else if (strcmp(items[idx].kind, "countdown") == 0 && items[idx].timer_mode == 1) {
                items[idx].timer_running = 1;
                items[idx].timer_start = nowt;
                items[idx].timer_accum = items[idx].timer_paused;
            } else if (strcmp(items[idx].kind, "alarm") == 0) {
                /* 重新启用已触发的一次性/过期闹钟时顺延到下一次未来时间，禁止本次立即响 */
                if (items[idx].epoch > 0 && items[idx].epoch <= nowt + 2) {
                    long ep = items[idx].epoch;
                    do { ep += 86400L; } while (ep <= nowt + 2);
                    items[idx].epoch = ep;
                    struct tm tmv2;
                    time_t t2 = (time_t)ep;
                    gmtime_r(&t2, &tmv2);
                    snprintf(items[idx].date, sizeof(items[idx].date), "%04d-%02d-%02d",
                             tmv2.tm_year + 1900, tmv2.tm_mon + 1, tmv2.tm_mday);
                }
                items[idx].last_fire = nowt;
            } else if (strcmp(items[idx].kind, "reminder") == 0 && items[idx].epoch <= nowt) {
                items[idx].enabled = 0;
                lock_close(lk);
                snprintf(resp, resp_size, "{\"error\":\"reminder time is in the past\"}");
                return 400;
            } else if (strcmp(items[idx].kind, "annual") == 0) {
                items[idx].last_fire = nowt;
            }
        }
        save_items(items, n);
        lock_close(lk);
        char one[512];
        put_item_json(&items[idx], one, sizeof(one));
        snprintf(resp, resp_size, "{\"ok\":true,\"item\":%s}", one);
        return 200;
    }

    if (strcmp(req->path, "/config") == 0 && strcmp(req->method, "GET") == 0) {
        int voice_en = xwplug_conf_get("alarm", "voice_enable", 1) ? 1 : 0;
        int chime_en = xwplug_conf_get("alarm", "chime_enable", 1) ? 1 : 0;
        int custom_en = xwplug_conf_get("alarm", "custom_chime_enable", 0) ? 1 : 0;
        int custom_ok = (access(CUSTOM_CHIME_MP3, R_OK) == 0 || access(CUSTOM_CHIME_WAV, R_OK) == 0) ? 1 : 0;
        char tts_base[200]; conf_get_str("tts_base", tts_base, sizeof(tts_base));
        char tts_esc[420]; json_esc(tts_base, tts_esc, sizeof(tts_esc));
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"voice_enable\":%d,\"chime_enable\":%d,\"custom_chime_enable\":%d,\"custom_chime_exists\":%d,\"tts_ready\":%d,\"tts_base\":\"%s\"}",
                 voice_en, chime_en, custom_en, custom_ok, tts_base[0] ? 1 : 0, tts_esc);
        return 200;
    }
    if (strcmp(req->path, "/config") == 0 && strcmp(req->method, "POST") == 0) {
        json_val_t v;
        if (json_object_get(req->body, (size_t)req->body_len, "voice_enable", &v) == 1) {
            int64_t n = 1;
            if (json_val_to_int64(&v, &n) == 1)
                xwplug_conf_set("alarm", "voice_enable", n ? 1 : 0);
        }
        if (json_object_get(req->body, (size_t)req->body_len, "chime_enable", &v) == 1) {
            int64_t n = 1;
            if (json_val_to_int64(&v, &n) == 1)
                xwplug_conf_set("alarm", "chime_enable", n ? 1 : 0);
        }
        if (json_object_get(req->body, (size_t)req->body_len, "custom_chime_enable", &v) == 1) {
            int64_t n = 0;
            if (json_val_to_int64(&v, &n) == 1)
                xwplug_conf_set("alarm", "custom_chime_enable", n ? 1 : 0);
        }
        if (json_object_get(req->body, (size_t)req->body_len, "tts_base", &v) == 1) {
            char nb[200];
            if (json_val_to_str(&v, nb, sizeof(nb)) == 1) {
                size_t ln = strlen(nb);
                while (ln > 7 && nb[ln - 1] == '/') nb[--ln] = '\0';
                if (ln == 0) conf_set_str("tts_base", "");
                else if (strncmp(nb, "http://", 7) == 0 && ln > 7) conf_set_str("tts_base", nb);
            }
        }
        int voice_en = xwplug_conf_get("alarm", "voice_enable", 1) ? 1 : 0;
        int chime_en = xwplug_conf_get("alarm", "chime_enable", 1) ? 1 : 0;
        int custom_en = xwplug_conf_get("alarm", "custom_chime_enable", 0) ? 1 : 0;
        int custom_ok = (access(CUSTOM_CHIME_MP3, R_OK) == 0 || access(CUSTOM_CHIME_WAV, R_OK) == 0) ? 1 : 0;
        char tts_base[200]; conf_get_str("tts_base", tts_base, sizeof(tts_base));
        char tts_esc[420]; json_esc(tts_base, tts_esc, sizeof(tts_esc));
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"voice_enable\":%d,\"chime_enable\":%d,\"custom_chime_enable\":%d,\"custom_chime_exists\":%d,\"tts_ready\":%d,\"tts_base\":\"%s\"}",
                 voice_en, chime_en, custom_en, custom_ok, tts_base[0] ? 1 : 0, tts_esc);
        return 200;
    }

    if (strcmp(req->path, "/pomo/start") == 0 && strcmp(req->method, "POST") == 0) {
        alarm_item_t items[MAX_ITEMS];
        long now = (long)time(NULL);
        int minutes = 25;
        json_val_t mv;
        if (json_object_get(req->body, (size_t)req->body_len, "minutes", &mv) == 1) {
            int64_t mn = 0;
            if (json_val_to_int64(&mv, &mn) == 1) minutes = (int)mn;
        }
        if (minutes < 0) minutes = 0;
        if (minutes > 180) minutes = 180;
        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        int idx = -1, max_id = 0;
        for (int i = 0; i < n; i++) {
            if (items[i].id > max_id) max_id = items[i].id;
            if (strcmp(items[i].kind, "countdown") == 0 &&
                (strstr(items[i].title, "番茄") || strstr(items[i].title, "正计时"))) { idx = i; break; }
        }
        if (idx < 0) {
            if (n >= MAX_ITEMS) { lock_close(lk); snprintf(resp, resp_size, "{\"error\":\"too many items\"}"); return 400; }
            idx = n++;
            memset(&items[idx], 0, sizeof(items[idx]));
            items[idx].id = max_id + 1;
            snprintf(items[idx].kind, sizeof(items[idx].kind), "countdown");
            items[idx].days = 0;
            items[idx].created = now;
        }
        snprintf(items[idx].title, sizeof(items[idx].title), "%s", minutes > 0 ? "番茄钟" : "正计时");
        items[idx].enabled = 1;
        items[idx].last_fire = 0;
        items[idx].timer_mode = (minutes > 0) ? 0 : 1;
        items[idx].timer_running = 1;
        items[idx].timer_paused = 0;
        items[idx].timer_accum = 0;
        if (minutes > 0) {
            items[idx].epoch = now + (long)minutes * 60;
            items[idx].timer_start = 0;
        } else {
            items[idx].epoch = 0;
            items[idx].timer_start = now;
        }
        save_items(items, n);
        lock_close(lk);
        snprintf(resp, resp_size, "{\"ok\":true,\"id\":%d,\"mode\":\"%s\",\"seconds\":%d,\"minutes\":%d}",
                 items[idx].id, minutes > 0 ? "countdown" : "countup", minutes * 60, minutes);
        return 200;
    }
    if (strcmp(req->path, "/pomo/pause") == 0 && strcmp(req->method, "POST") == 0) {
        alarm_item_t items[MAX_ITEMS];
        long now = (long)time(NULL);
        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        int idx = -1;
        for (int i = 0; i < n; i++) {
            if (items[i].enabled && strcmp(items[i].kind, "countdown") == 0 &&
                (strstr(items[i].title, "番茄") || strstr(items[i].title, "正计时"))) { idx = i; break; }
        }
        if (idx < 0) { lock_close(lk); snprintf(resp, resp_size, "{\"ok\":true,\"paused\":0}"); return 200; }
        if (items[idx].timer_running) {
            if (items[idx].timer_mode == 1) {
                long el = items[idx].timer_accum + (now - items[idx].timer_start);
                if (el < 0) el = 0;
                items[idx].timer_paused = el;
                items[idx].timer_accum = el;
                items[idx].timer_start = 0;
            } else {
                long rem = items[idx].epoch - now;
                if (rem < 0) rem = 0;
                items[idx].timer_paused = rem;
                items[idx].epoch = 0;
            }
            items[idx].timer_running = 0;
            save_items(items, n);
        }
        long rem = items[idx].timer_paused;
        lock_close(lk);
        snprintf(resp, resp_size, "{\"ok\":true,\"paused\":1,\"remaining\":%ld}", rem);
        return 200;
    }
    if (strcmp(req->path, "/pomo/resume") == 0 && strcmp(req->method, "POST") == 0) {
        alarm_item_t items[MAX_ITEMS];
        long now = (long)time(NULL);
        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        int idx = -1;
        for (int i = 0; i < n; i++) {
            if (items[i].enabled && strcmp(items[i].kind, "countdown") == 0 &&
                (strstr(items[i].title, "番茄") || strstr(items[i].title, "正计时"))) { idx = i; break; }
        }
        if (idx < 0) { lock_close(lk); snprintf(resp, resp_size, "{\"ok\":true,\"resumed\":0}"); return 200; }
        if (!items[idx].timer_running) {
            if (items[idx].timer_mode == 1) {
                items[idx].timer_accum = items[idx].timer_paused;
                items[idx].timer_start = now;
            } else {
                long rem = items[idx].timer_paused;
                if (rem <= 0) rem = 1;
                items[idx].epoch = now + rem;
            }
            items[idx].timer_running = 1;
            save_items(items, n);
        }
        lock_close(lk);
        snprintf(resp, resp_size, "{\"ok\":true,\"resumed\":1}");
        return 200;
    }
    if (strcmp(req->path, "/pomo/reset") == 0 && strcmp(req->method, "POST") == 0) {
        alarm_item_t items[MAX_ITEMS];
        int lk = lock_open();
        int n = load_items(items, MAX_ITEMS);
        int out_n = 0, removed = 0;
        for (int i = 0; i < n; i++) {
            if (strcmp(items[i].kind, "countdown") == 0 && items[i].enabled &&
                (strstr(items[i].title, "番茄") || strstr(items[i].title, "正计时"))) { removed++; continue; }
            items[out_n++] = items[i];
        }
        if (removed) save_items(items, out_n);
        lock_close(lk);
        snprintf(resp, resp_size, "{\"ok\":true,\"removed\":%d}", removed);
        return 200;
    }

    if (strcmp(req->path, "/dismiss") == 0 && strcmp(req->method, "POST") == 0) {
        int fd = open(DISMISS_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) close(fd);
        snprintf(resp, resp_size, "{\"ok\":true}");
        return 200;
    }

    if (strcmp(req->path, "/status") == 0 && strcmp(req->method, "GET") == 0) {
        int ringing = (access(DISMISS_FLAG, F_OK) != 0 && access("/tmp/alarm_ringing", F_OK) == 0) ? 1 : 0;
        snprintf(resp, resp_size, "{\"ok\":true,\"ringing\":%s}", ringing ? "true" : "false");
        return 200;
    }

    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN(ALARM_NAME)
