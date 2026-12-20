/**
 * @file xwplug_wakecfg.c
 * @brief 唤醒词配置插件（xwplug-wakecfg）
 *
 * 端点（经 xwebd 转发 /api/plugin/wakecfg/<sub>）：
 *   GET  /config  -> 读取 MAIN/CUSTOM 唤醒词与阈值
 *   POST /config  -> 修改唤醒词与阈值（内部调用 /var/upgrade/wakecfg）
 *
 * 请求/响应 JSON：
 *   {"main_word":"zhi ban zhi ban","main_thresh":"0.28",
 *    "custom_words":"xiao zhi xiao zhi,ni hao xiao zhi","custom_thresh":"0.34,0.36"}
 *
 * 修改会写入设备配置分区，需要重启设备（或重启小智）后生效。
 * 插件只做参数校验和固定路径调用，不拼接 shell 命令。
 */

#include "xwplug_common.h"
#include <sys/wait.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>

#define WAKECFG_BIN "/var/upgrade/wakecfg"
#define OUT_MAX 2048

/* Zig 交叉编译会把 sscanf 引用改写为 glibc 的 __isoc99_sscanf，
 * 而设备 uClibc 只有 vsscanf/sscanf；这里提供兼容转发。 */
extern int real_vsscanf(const char *str, const char *fmt, va_list ap) __asm__("vsscanf");

int __isoc99_sscanf(const char *str, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = real_vsscanf(str, fmt, ap);
    va_end(ap);
    return r;
}

static int run_wakecfg(char *const argv[], char *out, int out_size)
{
    if (out && out_size > 0) out[0] = '\0';
    if (access(WAKECFG_BIN, X_OK) != 0) return -1;

    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        execv(WAKECFG_BIN, argv);
        _exit(127);
    }
    close(pipefd[1]);
    int total = 0;
    if (out && out_size > 1) {
        while (total < out_size - 1) {
            int n = (int)read(pipefd[0], out + total, (size_t)(out_size - 1 - total));
            if (n <= 0) break;
            total += n;
        }
        out[total] = '\0';
    } else {
        char tmp[128];
        while (read(pipefd[0], tmp, sizeof(tmp)) > 0) { }
    }
    close(pipefd[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

static void trim_spaces(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0) {
        char c = s[n - 1];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') s[--n] = '\0';
        else break;
    }
}

static int parse_show_line(const char *text, const char *key, char *out, int out_size)
{
    if (!text || !key || !out || out_size <= 0) return -1;
    out[0] = '\0';
    const char *p = text;
    size_t klen = strlen(key);
    while (*p) {
        const char *line_end = strchr(p, '\n');
        if (!line_end) line_end = p + strlen(p);
        if ((size_t)(line_end - p) >= klen && strncmp(p, key, klen) == 0) {
            const char *lb = memchr(p, '[', (size_t)(line_end - p));
            if (!lb) { p = *line_end ? line_end + 1 : line_end; continue; }
            const char *rb = memchr(lb + 1, ']', (size_t)(line_end - lb - 1));
            if (!rb) rb = line_end;
            int n = (int)(rb - lb - 1);
            if (n < 0) n = 0;
            if (n >= out_size) n = out_size - 1;
            memcpy(out, lb + 1, (size_t)n);
            out[n] = '\0';
            trim_spaces(out);
            return 0;
        }
        if (!*line_end) break;
        p = line_end + 1;
    }
    return -1;
}

static int get_values(char *main_word, char *main_thresh, char *custom_words, char *custom_thresh)
{
    char out[OUT_MAX];
    char *argv[] = {(char *)WAKECFG_BIN, (char *)"show", NULL};
    int rc = run_wakecfg(argv, out, sizeof(out));
    if (rc < 0) return -1;
    if (main_word) parse_show_line(out, "MAIN_WAKE_WORD", main_word, 128);
    if (main_thresh) parse_show_line(out, "MAIN_WAKE_THRESH", main_thresh, 32);
    if (custom_words) parse_show_line(out, "CUSTOM_WAKE_WORD", custom_words, 256);
    if (custom_thresh) parse_show_line(out, "CUSTOM_WAKE_THRESH", custom_thresh, 128);
    return 0;
}

static void json_escape(const char *in, char *out, int out_size)
{
    int j = 0;
    if (!out || out_size <= 0) return;
    for (const char *p = in ? in : ""; *p && j < out_size - 2; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out[j++] = '\\';
            out[j++] = (char)c;
        } else if (c == '\n') {
            out[j++] = '\\'; out[j++] = 'n';
        } else if (c == '\r') {
            out[j++] = '\\'; out[j++] = 'r';
        } else if (c == '\t') {
            out[j++] = '\\'; out[j++] = 't';
        } else if (c >= 0x20) {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
}

/* 校验单个拼音唤醒词：非空、长度受限、仅小写字母/空格，首尾不能是空格 */
static int validate_word(const char *word, int max_len)
{
    if (!word) return -1;
    size_t n = strlen(word);
    if (n == 0 || n >= (size_t)max_len) return -1;
    if (word[0] == ' ' || word[n - 1] == ' ') return -1;
    int has_letter = 0;
    for (size_t i = 0; i < n; i++) {
        char c = word[i];
        if (c >= 'a' && c <= 'z') { has_letter = 1; continue; }
        if (c == ' ') continue;
        return -1;
    }
    return has_letter ? 0 : -1;
}

/* 校验主唤醒词：单个词，不带逗号 */
static int validate_main_word(const char *word)
{
    if (!word) return -1;
    if (strchr(word, ',')) return -1;
    return validate_word(word, 64);
}

/* 校验逗号分隔的唤醒词列表：每项合法、数量 <= max_tokens */
static int validate_custom_words(const char *words, int max_tokens)
{
    if (!words) return -1;
    if (!words[0]) return 0;
    if (strlen(words) >= 128) return -1;
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s", words);
    int count = 0;
    char *save = NULL;
    char *tok = strtok_r(tmp, ",", &save);
    while (tok) {
        trim_spaces(tok);
        if (validate_word(tok, 64) != 0) return -1;
        count++;
        if (count > max_tokens) return -1;
        tok = strtok_r(NULL, ",", &save);
    }
    return count;
}

/* 校验逗号分隔的阈值列表：每项 0..1，数量必须等于 expected（0 表示要求为空） */
static int validate_thresholds(const char *thresh, int expected)
{
    if (!thresh) return -1;
    if (!thresh[0]) return expected == 0 ? 0 : -1;
    if (expected <= 0) return -1;
    char tmp[128];
    if (strlen(thresh) >= 64) return -1;
    snprintf(tmp, sizeof(tmp), "%s", thresh);
    int count = 0;
    char *save = NULL;
    char *tok = strtok_r(tmp, ",", &save);
    while (tok) {
        trim_spaces(tok);
        if (!tok[0]) return -1;
        double v = 0.0;
        int any_digit = 0;
        const char *p = tok;
        while (*p >= '0' && *p <= '9') { v = v * 10.0 + (double)(*p - '0'); p++; any_digit = 1; }
        if (*p == '.') {
            p++;
            double scale = 0.1;
            while (*p >= '0' && *p <= '9') { v += (double)(*p - '0') * scale; scale *= 0.1; p++; any_digit = 1; }
        }
        if (!any_digit || *p != '\0') return -1;
        if (v < 0.0 || v > 1.0) return -1;
        count++;
        if (count > expected) return -1;
        tok = strtok_r(NULL, ",", &save);
    }
    return count == expected ? 0 : -1;
}

static int build_config_json(char *resp, int resp_size, int ok, int changed,
                             const char *err,
                             const char *main_word, const char *main_thresh,
                             const char *custom_words, const char *custom_thresh)
{
    if (!ok) {
        char e[256];
        json_escape(err ? err : "error", e, sizeof(e));
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"%s\"}", e);
        return 0;
    }
    char mw[256], mt[96], cw[512], ct[256];
    json_escape(main_word, mw, sizeof(mw));
    json_escape(main_thresh, mt, sizeof(mt));
    json_escape(custom_words, cw, sizeof(cw));
    json_escape(custom_thresh, ct, sizeof(ct));
    snprintf(resp, resp_size,
             "{\"ok\":true,\"available\":true,\"main_word\":\"%s\","
             "\"main_thresh\":\"%s\",\"custom_words\":\"%s\","
             "\"custom_thresh\":\"%s\",\"restart_required\":%s}",
             mw, mt, cw, ct, changed ? "true" : "false");
    return 0;
}

static int handle_get_config(char *resp, int resp_size)
{
    char mw[128] = "", mt[32] = "", cw[256] = "", ct[128] = "";
    if (access(WAKECFG_BIN, X_OK) != 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"available\":false,\"error\":\"wakecfg not installed\"}");
        return 503;
    }
    if (get_values(mw, mt, cw, ct) != 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"available\":false,\"error\":\"wakecfg show failed\"}");
        return 500;
    }
    build_config_json(resp, resp_size, 1, 0, NULL, mw, mt, cw, ct);
    return 200;
}

static int handle_post_config(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (access(WAKECFG_BIN, X_OK) != 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"available\":false,\"error\":\"wakecfg not installed\"}");
        return 503;
    }

    char cur_mw[128] = "", cur_mt[32] = "", cur_cw[256] = "", cur_ct[128] = "";
    if (get_values(cur_mw, cur_mt, cur_cw, cur_ct) != 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"error\":\"wakecfg show failed\"}");
        return 500;
    }

    char in_mw[128], in_mt[64], in_cw[256], in_ct[128];
    int has_mw = (xwplug_json_str(req->body, "main_word", in_mw, sizeof(in_mw)) == 0);
    int has_mt = (xwplug_json_str(req->body, "main_thresh", in_mt, sizeof(in_mt)) == 0);
    int has_cw = (xwplug_json_str(req->body, "custom_words", in_cw, sizeof(in_cw)) == 0);
    int has_ct = (xwplug_json_str(req->body, "custom_thresh", in_ct, sizeof(in_ct)) == 0);

    if (!has_mw && !has_mt && !has_cw && !has_ct) {
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"no config fields\"}");
        return 400;
    }
    if (has_mw) trim_spaces(in_mw);
    if (has_mt) trim_spaces(in_mt);
    if (has_cw) trim_spaces(in_cw);
    if (has_ct) trim_spaces(in_ct);

    char new_mw[128], new_mt[64], new_cw[256], new_ct[128];
    snprintf(new_mw, sizeof(new_mw), "%s", has_mw ? in_mw : cur_mw);
    snprintf(new_mt, sizeof(new_mt), "%s", has_mt ? in_mt : cur_mt);
    snprintf(new_cw, sizeof(new_cw), "%s", has_cw ? in_cw : cur_cw);
    snprintf(new_ct, sizeof(new_ct), "%s", has_ct ? in_ct : cur_ct);

    if (validate_main_word(new_mw) != 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"error\":\"主唤醒词只能是小写拼音字母和空格（如 zhi ban zhi ban），长度 1-63\"}");
        return 400;
    }
    if (validate_thresholds(new_mt, 1) != 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"error\":\"主阈值必须是 0 到 1 之间的数字（如 0.28）\"}");
        return 400;
    }
    int custom_count = validate_custom_words(new_cw, 8);
    if (custom_count < 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"error\":\"自定义唤醒词只能是用英文逗号分隔的小写拼音（最多 8 个，如 xiao zhi xiao zhi）\"}");
        return 400;
    }
    if (validate_thresholds(new_ct, custom_count) != 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"error\":\"自定义阈值数量必须与自定义唤醒词一致，且每个值在 0 到 1 之间\"}");
        return 400;
    }

    int changed = 0;
    int rc;
    int main_changed = ((has_mw && strcmp(new_mw, cur_mw) != 0) ||
                        (has_mt && strcmp(new_mt, cur_mt) != 0));
    int custom_changed = ((has_cw && strcmp(new_cw, cur_cw) != 0) ||
                          (has_ct && strcmp(new_ct, cur_ct) != 0));

    /* 只有实际变化时才写配置，避免重复保存造成不必要的闪存写入 */
    if (main_changed) {
        char *argv[] = {(char *)WAKECFG_BIN, (char *)"set", new_mw, new_mt, NULL};
        rc = run_wakecfg(argv, NULL, 0);
        if (rc != 0) {
            snprintf(resp, resp_size,
                     "{\"ok\":false,\"error\":\"写入主唤醒词失败 (rc=%d)\"}", rc);
            return 500;
        }
        changed = 1;
    }
    if (custom_changed) {
        char *argv[] = {(char *)WAKECFG_BIN, (char *)"setcustom", new_cw, new_ct, NULL};
        rc = run_wakecfg(argv, NULL, 0);
        if (rc != 0) {
            snprintf(resp, resp_size,
                     "{\"ok\":false,\"error\":\"写入自定义唤醒词失败 (rc=%d)\"}", rc);
            return 500;
        }
        changed = 1;
    }

    char mw[128] = "", mt[32] = "", cw[256] = "", ct[128] = "";
    if (get_values(mw, mt, cw, ct) != 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"error\":\"wakecfg verify failed\"}");
        return 500;
    }
    build_config_json(resp, resp_size, 1, changed, NULL, mw, mt, cw, ct);
    return 200;
}

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/ping") == 0) {
        snprintf(resp, resp_size, "{\"ok\":true,\"plugin\":\"wakecfg\"}");
        return 200;
    }
    if (strcmp(req->path, "/config") == 0 && strcmp(req->method, "GET") == 0)
        return handle_get_config(resp, resp_size);
    if (strcmp(req->path, "/config") == 0 && strcmp(req->method, "POST") == 0)
        return handle_post_config(req, resp, resp_size);

    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("wakecfg")
