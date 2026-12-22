/**
 * @file xwplug_brief.c
 * @brief 今日播报插件：日期/星期/天气 + HA 控制台 TTS 语音播报
 *
 * 端点：
 *   GET  /status -> {"ok":true,"plugin":"brief","tts_ready":0/1}
 *   GET/POST /run -> 立即触发一次播报（异步子进程执行，不阻塞插件与新请求）
 *
 * 设计：常驻进程只负责响应，播报逻辑 fork 子进程按需执行；复用 HA 控制台
 * tts_base（/var/upgrade/xwplug_alarm.conf）和 batt_prompt 原生播放器，
 * 不常驻音频/解码内存。
 */
#include "xwplug_common.h"
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define BRIEF_CONF_PATH "/var/upgrade/xwplug_alarm.conf"
#define BRIEF_CHIME_BIN "/var/upgrade/batt_prompt"
#define BRIEF_TTS_TMP   "/tmp/brief_tts.mp3"
#define WEATHER_LOC     "/var/upgrade/clock/weather_location.txt"

static void brief_log(const char *msg)
{
    fprintf(stderr, "[%ld] [brief] %s\n", (long)time(NULL), msg ? msg : "");
    fflush(stderr);
}

static int conf_get_str(const char *key, char *out, int osz)
{
    out[0] = '\0';
    FILE *f = fopen(BRIEF_CONF_PATH, "r");
    if (!f) return -1;
    char line[256], pat[48];
    snprintf(pat, sizeof(pat), "%s=", key);
    int found = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, pat, strlen(pat)) == 0) {
            size_t n = strlen(line);
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' ||
                             line[n - 1] == ' ' || line[n - 1] == '\t'))
                line[--n] = '\0';
            snprintf(out, (size_t)osz, "%s", line + strlen(pat));
            found = 0;
            break;
        }
    }
    fclose(f);
    return found;
}

/* 纯 socket HTTP GET（不依赖 wget/popen；插件 SIGCHLD=SIG_IGN 时 pclose 会失败） */
static int http_get_simple(const char *url, char *out, int osz, int timeout_sec)
{
    if (!url || !out || osz <= 1) return -1;
    out[0] = '\0';
    if (strncmp(url, "http://", 7) != 0) return -1;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    char hostport[128];
    size_t hplen = slash ? (size_t)(slash - p) : strlen(p);
    if (hplen == 0 || hplen >= sizeof(hostport)) return -1;
    memcpy(hostport, p, hplen);
    hostport[hplen] = '\0';
    const char *path = slash ? slash : "/";
    char host[96];
    snprintf(host, sizeof(host), "%s", hostport);
    int port = 80;
    char *colon = strchr(host, ':');
    if (colon) { *colon = '\0'; port = atoi(colon + 1); if (port <= 0) port = 80; }
    if (!host[0]) return -1;

    /* ??????????????????? inet_addr? */
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res) return -1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    struct sockaddr_in sa;
    memcpy(&sa, res->ai_addr, sizeof(sa));
    freeaddrinfo(res);

    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int cr = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (cr != 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (cr != 0) {
        struct pollfd pfd;
        pfd.fd = fd; pfd.events = POLLOUT; pfd.revents = 0;
        if (poll(&pfd, 1, timeout_sec * 1000) <= 0) { close(fd); return -1; }
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) { close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, fl);
    struct timeval tv;
    tv.tv_sec = timeout_sec; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[512];
    int rn = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: brief\r\nConnection: close\r\n\r\n",
                      path, host);
    if (rn <= 0 || rn >= (int)sizeof(req)) { close(fd); return -1; }
    int sent = 0;
    while (sent < rn) {
        ssize_t w = write(fd, req + sent, (size_t)(rn - sent));
        if (w <= 0) { close(fd); return -1; }
        sent += (int)w;
    }

    char hdr[1536];
    int hlen = 0, body = 0, status_ok = 0, complete = 0, o = 0;
    char rbuf[1024];
    while (o < osz - 1) {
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
                if (strncmp(hdr, "HTTP/1.", 7) != 0 || !strstr(hdr, " 200")) break;
                status_ok = 1;
                body = 1;
                int used = (int)(sep + 4 - hdr) - old_hlen;
                int rem = (int)n - used;
                if (rem > 0) {
                    int cp = rem < osz - 1 - o ? rem : osz - 1 - o;
                    memcpy(out + o, rbuf + used, (size_t)cp);
                    o += cp;
                }
                continue;
            }
        } else {
            int cp = (int)n < osz - 1 - o ? (int)n : osz - 1 - o;
            memcpy(out + o, rbuf, (size_t)cp);
            o += cp;
        }
    }
    close(fd);
    out[o] = '\0';
    return (complete && status_ok && o > 0) ? 0 : -1;
}

static int json_num(const char *json, const char *key, double *out)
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

static int json_str(const char *json, const char *key, char *out, int osz)
{
    if (osz <= 0) return -1;
    out[0] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return -1;
    p++;
    int o = 0;
    while (*p && *p != '"' && o < osz - 1) {
        if (*p == '\\' && p[1]) p++;
        out[o++] = *p++;
    }
    out[o] = '\0';
    return o > 0 ? 0 : -1;
}

static void url_encode(const char *src, char *dst, int osz)
{
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && o < osz - 4; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 15];
        }
    }
    dst[o] = '\0';
}

/* 从 HA 控制台 tts_base 拉取 MP3 到 tmpfs（与闹钟插件同源地址） */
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

    char enc[768];
    url_encode(text, enc, sizeof(enc));
    char target[1280];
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
    tv.tv_sec = 12; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[1500];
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
            if (body_bytes > 393216) break;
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

static pid_t play_audio_async(const char *path, int is_mp3)
{
    if (!path || !path[0]) return -1;
    if (access(BRIEF_CHIME_BIN, X_OK) != 0 || access(path, R_OK) != 0) return -1;
    pid_t p = fork();
    if (p != 0) return p;
    signal(SIGCHLD, SIG_DFL);
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd >= 0) { dup2(nullfd, 1); dup2(nullfd, 2); close(nullfd); }
    if (is_mp3) execl(BRIEF_CHIME_BIN, "batt_prompt", "mp3", path, (char *)NULL);
    else execl(BRIEF_CHIME_BIN, "batt_prompt", "file", path, (char *)NULL);
    _exit(127);
}

static int get_weather(char *city, int city_sz, char *cond, int cond_sz, char *temp, int temp_sz, char *hum, int hum_sz)
{
    double lat = 0, lon = 0;
    char cbuf[64] = "";
    int have_loc = 0;
    FILE *fp = fopen(WEATHER_LOC, "r");
    if (fp) {
        char line[192] = {0};
        if (fgets(line, sizeof(line), fp)) {
            if (sscanf(line, " %lf , %lf , %63[^\r\n]", &lat, &lon, cbuf) >= 2 &&
                lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180 && (lat != 0 || lon != 0))
                have_loc = 1;
        }
        fclose(fp);
    }
    if (!have_loc) {
        char loc[4096];
        if (http_get_simple("http://ip-api.com/json/?lang=zh-CN&fields=status,country,regionName,city,lat,lon", loc, sizeof(loc), 6) != 0)
            return -1;
        if (!strstr(loc, "\"status\":\"success\"")) return -1;
        if (json_num(loc, "lat", &lat) != 0 || json_num(loc, "lon", &lon) != 0) return -1;
        if (json_str(loc, "city", cbuf, sizeof(cbuf)) != 0) {
            if (json_str(loc, "regionName", cbuf, sizeof(cbuf)) != 0)
                snprintf(cbuf, sizeof(cbuf), "当前位置");
        }
    }
    char url[384];
    snprintf(url, sizeof(url),
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,relative_humidity_2m,weather_code&timezone=auto",
             lat, lon);
    char wx[4096];
    if (http_get_simple(url, wx, sizeof(wx), 8) != 0) return -1;
    const char *cur = strstr(wx, "\"current\"");
    if (!cur) cur = wx;
    double t = 0, h = 0, code = 0;
    if (json_num(cur, "temperature_2m", &t) != 0) return -1;
    json_num(cur, "relative_humidity_2m", &h);
    json_num(cur, "weather_code", &code);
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
    snprintf(city, (size_t)city_sz, "%s", cbuf[0] ? cbuf : "当前位置");
    snprintf(cond, (size_t)cond_sz, "%s", cn);
    snprintf(temp, (size_t)temp_sz, "%d℃", (int)(t >= 0 ? t + 0.5 : t - 0.5));
    if (h > 0) snprintf(hum, (size_t)hum_sz, "%d%%", (int)(h + 0.5));
    else hum[0] = '\0';
    return 0;
}

static void build_brief_text(char *out, int osz)
{
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    static const char *wd[7] = { "日", "一", "二", "三", "四", "五", "六" };
    char city[64] = "", cond[32] = "", temp[24] = "", hum[16] = "";
    int have_wx = (get_weather(city, sizeof(city), cond, sizeof(cond), temp, sizeof(temp), hum, sizeof(hum)) == 0);
    int o = snprintf(out, (size_t)osz, "小智为你播报，今天是%d月%d日，星期%s。",
                     tmv.tm_mon + 1, tmv.tm_mday, wd[tmv.tm_wday]);
    if (o < 0) o = 0;
    if (have_wx && o < osz - 1) {
        if (hum[0])
            o += snprintf(out + o, (size_t)(osz - o), "%s，%s，%s，湿度%s。", city, cond, temp, hum);
        else
            o += snprintf(out + o, (size_t)(osz - o), "%s，%s，%s。", city, cond, temp);
    }
    if (o < osz - 1)
        snprintf(out + o, (size_t)(osz - o), "祝你今天开开心心。");
}

static void run_brief_worker(void)
{
    alarm(0);
    char base[200];
    if (conf_get_str("tts_base", base, sizeof(base)) != 0 || !base[0]) {
        brief_log("tts_base not configured");
        _exit(2);
    }
    char text[512];
    build_brief_text(text, sizeof(text));
    brief_log(text);
    if (fetch_tts_to_file(text, BRIEF_TTS_TMP) != 0) {
        char emsg[256];
        snprintf(emsg, sizeof(emsg), "tts fetch failed base=%s", base);
        brief_log(emsg);
        _exit(3);
    }
    if (play_audio_async(BRIEF_TTS_TMP, 1) < 0) {
        brief_log("play audio failed");
        _exit(4);
    }
    _exit(0);
}

int plug_init(void)
{
    signal(SIGCHLD, SIG_IGN);
    return 0;
}

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/ping") == 0) {
        snprintf(resp, resp_size, "{\"ok\":true,\"plugin\":\"brief\"}");
        return 200;
    }
    if (strcmp(req->path, "/status") == 0) {
        char base[200];
        int ready = (conf_get_str("tts_base", base, sizeof(base)) == 0 && base[0]) ? 1 : 0;
        snprintf(resp, resp_size, "{\"ok\":true,\"plugin\":\"brief\",\"tts_ready\":%d}", ready);
        return 200;
    }
    if (strcmp(req->path, "/run") == 0) {
        char base[200];
        if (conf_get_str("tts_base", base, sizeof(base)) != 0 || !base[0]) {
            snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"tts_not_configured\"}");
            return 200;
        }
        pid_t p = fork();
        if (p == 0) {
            for (int fd_i = 3; fd_i < 128; fd_i++) close(fd_i);
            run_brief_worker();
            _exit(0);
        }
        if (p < 0) {
            snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"fork_failed\"}");
            return 500;
        }
        snprintf(resp, resp_size, "{\"ok\":true,\"started\":true}");
        return 200;
    }
    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("brief")
