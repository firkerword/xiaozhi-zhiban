/**
 * @file xwplug_eyes.c
 * @brief 眼睛/对话界面 SWF 风格插件（xwplug-eyes）
 *
 * 端点（/api/plugin/eyes/<sub>）：
 *   GET  /status  -> 当前激活风格、已挂载数量、可用风格列表
 *   POST /apply   -> {"style":"karen"} 应用风格
 *   POST /reset   -> 卸载当前风格，恢复原厂 SWF
 *
 * 风格包目录：/var/upgrade/eyes/<style>/
 *   files.list   每行一个相对路径，例如 idle.swf / happy.swf / sentiment/kai_xin.swf
 *   其余文件按相对路径存放，bind mount 到 /usr/local/resource/swf/<相对路径>
 *
 * 只修改运行时挂载，不修改只读系统分区；重启后由 plug_init() 自动重新挂载。
 * 风格配置保存在 /var/upgrade/xwplug_eyes.conf。
 */

#include "xwplug_common.h"
#include <sys/wait.h>
#include <sys/stat.h>
#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>

#define EYES_ROOT      "/var/upgrade/eyes"
#define SWF_TARGET     "/usr/local/resource/swf"
#define EYES_CONF      "/var/upgrade/xwplug_eyes.conf"
#define MOUNTED_LIST   "/tmp/xwplug_eyes_mounted.list"
#define MAX_STYLES     32
#define MAX_LINE       192
#define MAX_MOUNTED    160

static char g_mounted[MAX_MOUNTED][MAX_LINE];
static int g_mounted_count = 0;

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

static void trim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

static int valid_style_name(const char *s)
{
    if (!s) return 0;
    size_t n = strlen(s);
    if (n == 0 || n >= 32) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')
            continue;
        return 0;
    }
    return 1;
}

static int valid_rel_path(const char *s)
{
    if (!s || !s[0]) return 0;
    size_t n = strlen(s);
    if (n >= 160) return 0;
    if (s[0] == '/') return 0;
    if (strstr(s, "..")) return 0;
    if (strchr(s, '\\')) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n' || c == '\r' || c == '\"' || c < 0x20) return 0;
    }
    return 1;
}

static int run_cmd(const char *path, char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execv(path, argv);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    if (!WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

static int bind_mount(const char *src, const char *dst)
{
    char *argv[] = {(char *)"mount", (char *)"--bind", (char *)src, (char *)dst, NULL};
    if (run_cmd("/bin/mount", argv) == 0) return 0;
    char *argv2[] = {(char *)"mount", (char *)"-o", (char *)"bind", (char *)src, (char *)dst, NULL};
    if (run_cmd("/bin/mount", argv2) == 0) return 0;
    char *argv3[] = {(char *)"busybox", (char *)"mount", (char *)"--bind", (char *)src, (char *)dst, NULL};
    return run_cmd("/bin/busybox", argv3) == 0 ? 0 : -1;
}

static int umount_target(const char *dst)
{
    char *argv[] = {(char *)"umount", (char *)dst, NULL};
    if (run_cmd("/bin/umount", argv) == 0) return 0;
    char *argv2[] = {(char *)"busybox", (char *)"umount", (char *)dst, NULL};
    return run_cmd("/bin/busybox", argv2) == 0 ? 0 : -1;
}

static int read_active_style(char *out, int out_size)
{
    if (out && out_size > 0) out[0] = '\0';
    FILE *f = fopen(EYES_CONF, "r");
    if (!f) return -1;
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (strncmp(line, "style=", 6) == 0) {
            snprintf(out, out_size, "%s", line + 6);
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return -1;
}

static int write_active_style(const char *style)
{
    FILE *f = fopen(EYES_CONF, "w");
    if (!f) return -1;
    if (style && style[0])
        fprintf(f, "style=%s\n", style);
    else
        fprintf(f, "style=\n");
    fclose(f);
    return 0;
}

static void load_mounted_list(void)
{
    g_mounted_count = 0;
    FILE *f = fopen(MOUNTED_LIST, "r");
    if (!f) return;
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f) && g_mounted_count < MAX_MOUNTED) {
        trim(line);
        if (!line[0]) continue;
        snprintf(g_mounted[g_mounted_count], MAX_LINE, "%s", line);
        g_mounted_count++;
    }
    fclose(f);
}

static void unmount_all(void)
{
    load_mounted_list();
    for (int i = g_mounted_count - 1; i >= 0; i--) {
        if (strncmp(g_mounted[i], SWF_TARGET "/", sizeof(SWF_TARGET)) == 0)
            umount_target(g_mounted[i]);
    }
    g_mounted_count = 0;
    FILE *f = fopen(MOUNTED_LIST, "w");
    if (f) fclose(f);
}

static void record_mounted(const char *dst)
{
    FILE *f = fopen(MOUNTED_LIST, "a");
    if (!f) return;
    fprintf(f, "%s\n", dst);
    fclose(f);
    if (g_mounted_count < MAX_MOUNTED)
        snprintf(g_mounted[g_mounted_count++], MAX_LINE, "%s", dst);
}

static int mount_style(const char *style, char *err, int err_size)
{
    if (err && err_size > 0) err[0] = '\0';
    char list_path[MAX_LINE];
    snprintf(list_path, sizeof(list_path), "%s/%s/files.list", EYES_ROOT, style);
    FILE *f = fopen(list_path, "r");
    if (!f) {
        snprintf(err, err_size, "style files.list not found: %s", style);
        return -1;
    }
    /* 先检查目标是否存在，避免只挂一半 */
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        if (!valid_rel_path(line)) {
            snprintf(err, err_size, "invalid path: %s", line);
            fclose(f);
            return -1;
        }
        char dst[MAX_LINE];
        snprintf(dst, sizeof(dst), "%s/%s", SWF_TARGET, line);
        struct stat st;
        if (stat(dst, &st) != 0) {
            snprintf(err, err_size, "target missing: %s", line);
            fclose(f);
            return -1;
        }
    }
    rewind(f);
    int count = 0;
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        char src[MAX_LINE], dst[MAX_LINE];
        snprintf(src, sizeof(src), "%s/%s/%s", EYES_ROOT, style, line);
        snprintf(dst, sizeof(dst), "%s/%s", SWF_TARGET, line);
        struct stat st;
        if (stat(src, &st) != 0) {
            snprintf(err, err_size, "source missing: %s", line);
            fclose(f);
            unmount_all();
            return -1;
        }
        if (bind_mount(src, dst) != 0) {
            snprintf(err, err_size, "mount failed: %s", line);
            fclose(f);
            unmount_all();
            return -1;
        }
        record_mounted(dst);
        count++;
    }
    fclose(f);
    if (count == 0) {
        snprintf(err, err_size, "empty style: %s", style);
        return -1;
    }
    return count;
}

static void list_styles(char *resp, int resp_size)
{
    char buf[1024];
    int pos = 0;
    APPEND_PRINTF(buf, pos, sizeof(buf), "[");
    DIR *d = opendir(EYES_ROOT);
    int n = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && n < MAX_STYLES) {
            if (e->d_name[0] == '.') continue;
            if (!valid_style_name(e->d_name)) continue;
            char lp[MAX_LINE];
            snprintf(lp, sizeof(lp), "%s/%s/files.list", EYES_ROOT, e->d_name);
            if (access(lp, R_OK) != 0) continue;
            APPEND_PRINTF(buf, pos, sizeof(buf), "%s\"%s\"", n ? "," : "", e->d_name);
            n++;
        }
        closedir(d);
    }
    APPEND_PRINTF(buf, pos, sizeof(buf), "]");
    char active[64] = "";
    read_active_style(active, sizeof(active));
    load_mounted_list();
    snprintf(resp, resp_size,
             "{\"ok\":true,\"style\":\"%s\",\"mounted\":%d,\"styles\":%s}",
             active, g_mounted_count, buf);
}

static int apply_style(const char *style, char *resp, int resp_size)
{
    if (!valid_style_name(style)) {
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"invalid style\"}");
        return 400;
    }
    char dir[MAX_LINE];
    snprintf(dir, sizeof(dir), "%s/%s", EYES_ROOT, style);
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"style not installed\"}");
        return 404;
    }
    char old_style[64] = "";
    read_active_style(old_style, sizeof(old_style));
    unmount_all();
    char err[200] = "";
    int count = mount_style(style, err, sizeof(err));
    if (count < 0) {
        int restored = 0;
        if (old_style[0] && strcmp(old_style, style) != 0) {
            char err2[200];
            restored = mount_style(old_style, err2, sizeof(err2));
            if (restored >= 0) write_active_style(old_style);
        }
        char e[256];
        int j = 0;
        for (const char *p = err; *p && j < (int)sizeof(e) - 2; p++) {
            if (*p == '\"' || *p == '\\') e[j++] = '\\';
            e[j++] = *p;
        }
        e[j] = '\0';
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"error\":\"%s\",\"restored\":%s}",
                 e, restored > 0 ? "true" : "false");
        return 500;
    }
    write_active_style(style);
    snprintf(resp, resp_size,
             "{\"ok\":true,\"style\":\"%s\",\"mounted\":%d}",
             style, count);
    return 200;
}

int plug_init(void)
{
    char style[64] = "";
    if (read_active_style(style, sizeof(style)) == 0 && valid_style_name(style)) {
        char dir[MAX_LINE];
        snprintf(dir, sizeof(dir), "%s/%s", EYES_ROOT, style);
        struct stat st;
        if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) {
            char err[200] = "";
            mount_style(style, err, sizeof(err)); /* 启动时自动恢复风格，失败则不影响原厂 */
        }
    }
    return 0;
}

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/ping") == 0) {
        snprintf(resp, resp_size, "{\"ok\":true,\"plugin\":\"eyes\"}");
        return 200;
    }
    if (strcmp(req->path, "/status") == 0 && strcmp(req->method, "GET") == 0) {
        list_styles(resp, resp_size);
        return 200;
    }
    if (strcmp(req->path, "/reset") == 0 && strcmp(req->method, "POST") == 0) {
        unmount_all();
        write_active_style("");
        snprintf(resp, resp_size, "{\"ok\":true,\"style\":\"\",\"mounted\":0}");
        return 200;
    }
    if (strcmp(req->path, "/apply") == 0 && strcmp(req->method, "POST") == 0) {
        char style[64];
        if (xwplug_json_str(req->body, "style", style, sizeof(style)) != 0) {
            snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"style required\"}");
            return 400;
        }
        trim(style);
        return apply_style(style, resp, resp_size);
    }
    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("eyes")
