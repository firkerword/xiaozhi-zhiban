/**
 * @file xwplug_wake_reply.c
 * @brief 唤醒回复方式插件：人声回复 / 内置消息提示音（5 种固定可选，不随机）
 *
 * 配置：/var/upgrade/xwplug_wake_reply.conf
 *   mode=tone|voice
 *   tone=1..5
 * sair 唤醒时读取该配置；插件未安装（xwplug-wake_reply 不存在）时自动回退人声回复。
 *
 * 端点：
 *   GET  /config  -> 当前配置与提示音列表
 *   POST /config  -> {"mode":"tone|voice","tone":1..5} 保存
 *   POST /preview -> {"tone":1..5} 试听提示音
 */
#include "xwplug_common.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define WR_CONF_PATH  "/var/upgrade/xwplug_wake_reply.conf"
#define WR_TONE_DIR   "/var/upgrade/wake_tones"
#define WR_CHIME_BIN  "/var/upgrade/batt_prompt"

static const char *k_tone_names[5] = { "提示音 1", "提示音 2", "提示音 3", "提示音 4", "提示音 5" };

/* 严格匹配 JSON 键（避免把 mode 的值 "tone" 误当成 tone 字段） */
static int wr_json_int(const char *hay, const char *key, int def)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = hay;
    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        const char *q = p;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q == ':') {
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            return atoi(q);
        }
    }
    return def;
}

static int wr_json_str(const char *hay, const char *key, char *out, int out_size)
{
    if (!out || out_size <= 0) return -1;
    out[0] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = hay;
    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        const char *q = p;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != ':') continue;
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != '"') continue;
        q++;
        int i = 0;
        while (*q && *q != '"' && i < out_size - 1) out[i++] = *q++;
        out[i] = '\0';
        return i > 0 ? 0 : -1;
    }
    return -1;
}

static void read_cfg(int *mode_tone, int *tone)
{
    int mt = 1, tn = 1;
    FILE *f = fopen(WR_CONF_PATH, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "mode=", 5) == 0) {
                mt = (strstr(line, "voice") != NULL) ? 0 : 1;
            } else if (strncmp(line, "tone=", 5) == 0) {
                tn = atoi(line + 5);
            }
        }
        fclose(f);
    }
    if (tn < 1 || tn > 5) tn = 1;
    if (mode_tone) *mode_tone = mt;
    if (tone) *tone = tn;
}

static int write_cfg(int mode_tone, int tone)
{
    if (tone < 1 || tone > 5) tone = 1;
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.tmp", WR_CONF_PATH);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "mode=%s\ntone=%d\n", mode_tone ? "tone" : "voice", tone);
    fclose(f);
    if (rename(tmp, WR_CONF_PATH) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int preview_tone(int tone)
{
    if (tone < 1 || tone > 5) tone = 1;
    char path[160];
    snprintf(path, sizeof(path), "%s/tone_%d.mp3", WR_TONE_DIR, tone);
    if (access(WR_CHIME_BIN, X_OK) != 0 || access(path, R_OK) != 0) return -1;
    pid_t p = fork();
    if (p != 0) return p < 0 ? -1 : 0;
    for (int fd = 3; fd < 128; fd++) close(fd);
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd >= 0) { dup2(nullfd, 1); dup2(nullfd, 2); close(nullfd); }
    execl(WR_CHIME_BIN, "batt_prompt", "mp3", path, (char *)NULL);
    _exit(127);
}

static void respond_config(char *resp, int resp_size)
{
    int mt = 1, tn = 1;
    read_cfg(&mt, &tn);
    int o = snprintf(resp, (size_t)resp_size,
                     "{\"ok\":true,\"mode\":\"%s\",\"tone\":%d,\"tones\":[",
                     mt ? "tone" : "voice", tn);
    for (int i = 0; i < 5; i++) {
        o += snprintf(resp + o, (size_t)(resp_size - o),
                      "%s{\"id\":%d,\"name\":\"%s\"}", i ? "," : "", i + 1, k_tone_names[i]);
    }
    snprintf(resp + o, (size_t)(resp_size - o), "]}");
}

int plug_init(void)
{
    signal(SIGCHLD, SIG_IGN);
    if (access(WR_CONF_PATH, R_OK) != 0) write_cfg(1, 1);
    return 0;
}

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/ping") == 0) {
        snprintf(resp, resp_size, "{\"ok\":true,\"plugin\":\"wake_reply\"}");
        return 200;
    }
    if (strcmp(req->path, "/status") == 0 || (strcmp(req->path, "/config") == 0 && strcmp(req->method, "GET") == 0)) {
        respond_config(resp, resp_size);
        return 200;
    }
    if (strcmp(req->path, "/config") == 0 && strcmp(req->method, "POST") == 0) {
        int mt = 1, tn = 1;
        read_cfg(&mt, &tn);
        char mode[16];
        if (wr_json_str(req->body, "mode", mode, sizeof(mode)) == 0) {
            if (strcmp(mode, "voice") == 0) mt = 0;
            else if (strcmp(mode, "tone") == 0) mt = 1;
            else {
                snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"invalid mode\"}");
                return 400;
            }
        }
        int t = wr_json_int(req->body, "tone", tn);
        if (t < 1 || t > 5) {
            snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"tone must be 1-5\"}");
            return 400;
        }
        tn = t;
        if (write_cfg(mt, tn) != 0) {
            snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"save failed\"}");
            return 500;
        }
        respond_config(resp, resp_size);
        return 200;
    }
    if (strcmp(req->path, "/preview") == 0 && strcmp(req->method, "POST") == 0) {
        int mt = 1, tn = 1;
        read_cfg(&mt, &tn);
        int t = wr_json_int(req->body, "tone", tn);
        if (t < 1 || t > 5) t = tn;
        if (preview_tone(t) != 0) {
            snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"tone file missing\"}");
            return 404;
        }
        snprintf(resp, resp_size, "{\"ok\":true,\"tone\":%d}", t);
        return 200;
    }
    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("wake_reply")
