/**
 * @file xwplug_eyes.c
 * @brief 眼睛/对话界面 SWF 风格插件（xwplug-eyes）
 *
 * 端点（/api/plugin/eyes/<sub>）：
 *   GET  /status  -> 当前激活风格、已覆盖文件数量、可用风格列表
 *   POST /apply   -> {"style":"karen"} 应用风格
 *   POST /reset   -> 卸载当前风格，恢复原厂 SWF
 *
 * 风格包目录：/var/upgrade/eyes/<style>/
 *   files.list   每行一个相对路径，例如 idle.swf / happy.swf / sentiment/kai_xin.swf
 *   其余文件按相对路径存放。
 *
 * 实现方式（合并目录，支持原厂根目录不存在的文件）：
 *   1. bind mount 原厂 /usr/local/resource/swf 到 /tmp/eyes_orig 作为只读来源
 *   2. 在 /tmp/eyes_merged 镜像原厂目录（目录真实创建，文件用符号链接指向 /tmp/eyes_orig）
 *   3. 把风格包文件复制覆盖到 /tmp/eyes_merged 对应路径（补齐 touch_*.swf / dizziness.swf 等）
 *   4. bind mount /tmp/eyes_merged 覆盖 /usr/local/resource/swf
 * 只修改运行时挂载，不修改只读系统分区；重启后由 plug_init() 自动重新挂载；
 * 风格配置保存在 /var/upgrade/xwplug_eyes.conf。
 */

#include "xwplug_common.h"
#include <sys/wait.h>
#include <sys/stat.h>
#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>

#define EYES_ROOT      "/var/upgrade/eyes"
#define SWF_TARGET     "/usr/local/resource/swf"
#define EYES_ORIG      "/tmp/eyes_orig"
#define EYES_MERGED    "/tmp/eyes_merged"
#define EYES_CONF      "/var/upgrade/xwplug_eyes.conf"
#define EYE_CACHE_PATH "/var/upgrade/clock/eyes_cache.raw"
#define MOUNTED_LIST   "/tmp/xwplug_eyes_mounted.list"
#define MAX_STYLES     32
#define MAX_LINE       192
#define MAX_PATH_BUF   512
#define MAX_STYLE_FILES 192

/* Zig 交叉编译会把 sscanf 引用改写成 glibc 的 __isoc99_sscanf，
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

/* 表情风格切换后旧风格的首帧缓存必须失效，否则下次唤醒时 xclock 会先贴出
 * 旧风格眼睛再被实时新眼睛替换，出现“闪之前的表情”。 */
static void clear_eye_cache(void)
{
    unlink(EYE_CACHE_PATH);
    unlink(EYE_CACHE_PATH ".tmp");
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

static int mkdir_if_needed(const char *path, mode_t mode)
{
    if (mkdir(path, mode) == 0) return 0;
    if (errno == EEXIST) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
    }
    return -1;
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char child[MAX_PATH_BUF];
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            remove_tree(child);
        }
        closedir(d);
    }
    rmdir(path);
}

static int ensure_parent_dirs(const char *filepath)
{
    char tmp[MAX_PATH_BUF];
    snprintf(tmp, sizeof(tmp), "%s", filepath);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir_if_needed(tmp, 0755) != 0) return -1;
            *p = '/';
        }
    }
    return 0;
}

static int mirror_dir(const char *orig, const char *merged)
{
    if (mkdir_if_needed(merged, 0755) != 0) return -1;
    DIR *d = opendir(orig);
    if (!d) return -1;
    int ret = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char src[MAX_PATH_BUF], dst[MAX_PATH_BUF];
        snprintf(src, sizeof(src), "%s/%s", orig, e->d_name);
        snprintf(dst, sizeof(dst), "%s/%s", merged, e->d_name);
        struct stat st;
        if (lstat(src, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (mirror_dir(src, dst) != 0) { ret = -1; break; }
        } else {
            if (symlink(src, dst) != 0) { ret = -1; break; }
        }
    }
    closedir(d);
    return ret;
}

static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { close(in); return -1; }
    char buf[4096];
    ssize_t n;
    int ok = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        char *p = buf;
        ssize_t left = n;
        while (left > 0) {
            ssize_t w = write(out, p, left);
            if (w <= 0) { ok = -1; break; }
            p += w;
            left -= w;
        }
        if (ok != 0) break;
    }
    if (n < 0) ok = -1;
    close(in);
    close(out);
    if (ok != 0) {
        unlink(dst);
        return -1;
    }
    return 0;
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

static int read_mounted_list(char entries[][MAX_LINE], int max_entries)
{
    int count = 0;
    FILE *f = fopen(MOUNTED_LIST, "r");
    if (!f) return 0;
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f) && count < max_entries) {
        trim(line);
        if (!line[0]) continue;
        snprintf(entries[count], MAX_LINE, "%s", line);
        count++;
    }
    fclose(f);
    return count;
}

static void write_mounted_list(char (*entries)[MAX_LINE], int count)
{
    FILE *f = fopen(MOUNTED_LIST, "w");
    if (!f) return;
    for (int i = 0; i < count; i++)
        fprintf(f, "%s\n", entries[i]);
    fclose(f);
}

static void clear_mounted_marker(void)
{
    FILE *f = fopen(MOUNTED_LIST, "w");
    if (f) fclose(f);
}

/* legacy compatibility for unused old overlay helpers */
static void write_mounted_marker(void)
{
    clear_mounted_marker();
}

#define APPLIED_LIST   "/tmp/xwplug_eyes_applied.list"

static int is_mounted(const char *target)
{
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    char line[1024];
    int found = 0;
    size_t tlen = strlen(target);
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p && *p != ' ' && *p != '\t') p++;
        while (*p == ' ' || *p == '\t') p++;
        char *e = p;
        while (*e && *e != ' ' && *e != '\t' && *e != '\n') e++;
        if ((size_t)(e - p) == tlen && strncmp(p, target, tlen) == 0) {
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

/* 覆盖挂载是否仍处于生效状态 */
static int overlay_is_active(void)
{
    if (is_mounted(SWF_TARGET) || is_mounted(EYES_ORIG)) return 1;
    FILE *f = fopen(MOUNTED_LIST, "r");
    if (!f) return 0;
    char line[MAX_LINE];
    int active = 0;
    size_t plen = strlen(SWF_TARGET);
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (strncmp(line, SWF_TARGET, plen) != 0) continue;
        if (line[plen] != '/' && line[plen] != '\0') continue;
        if (is_mounted(line)) { active = 1; break; }
    }
    fclose(f);
    return active;
}

static int count_mounted_targets(void)
{
    FILE *f = fopen(MOUNTED_LIST, "r");
    if (!f) return 0;
    char line[MAX_LINE];
    int count = 0;
    size_t plen = strlen(SWF_TARGET);
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (strncmp(line, SWF_TARGET, plen) != 0) continue;
        if (line[plen] != '/') continue;
        if (is_mounted(line)) count++;
    }
    fclose(f);
    return count;
}

static int read_applied_list(char (*entries)[MAX_LINE], int max_entries)
{
    if (!entries || max_entries <= 0) return 0;
    FILE *f = fopen(APPLIED_LIST, "r");
    if (!f) return 0;
    int count = 0;
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f) && count < max_entries) {
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        if (!valid_rel_path(line)) continue;
        snprintf(entries[count], MAX_LINE, "%s", line);
        count++;
    }
    fclose(f);
    return count;
}

static int write_applied_list(char (*entries)[MAX_LINE], int count)
{
    FILE *f = fopen(APPLIED_LIST, "w");
    if (!f) return -1;
    for (int i = 0; i < count; i++)
        fprintf(f, "%s\n", entries[i]);
    fclose(f);
    return 0;
}

static int read_style_targets(const char *style, char (*entries)[MAX_LINE], int max_entries)
{
    if (!style || !entries || max_entries <= 0) return 0;
    char list_path[MAX_PATH_BUF];
    snprintf(list_path, sizeof(list_path), "%s/%s/files.list", EYES_ROOT, style);
    FILE *f = fopen(list_path, "r");
    if (!f) return 0;
    int count = 0;
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f) && count < max_entries) {
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        if (!valid_rel_path(line)) continue;
        snprintf(entries[count], MAX_LINE, "%s", line);
        count++;
    }
    fclose(f);
    return count;
}

static int style_has_target(char (*targets)[MAX_LINE], int count, const char *path)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(targets[i], path) == 0) return 1;
    }
    return 0;
}

static int copy_file_atomic(const char *src, const char *dst)
{
    char tmp[MAX_PATH_BUF];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", dst, (int)getpid());
    unlink(tmp);
    if (copy_file(src, tmp) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* 把镜像里的单个路径恢复成原厂内容（原厂存在则用指向 EYES_ORIG 的符号链接，否则移除补充文件） */
static int restore_original_path(const char *rel)
{
    char dst[MAX_PATH_BUF], orig[MAX_PATH_BUF], tmp[MAX_PATH_BUF];
    snprintf(dst, sizeof(dst), "%s/%s", EYES_MERGED, rel);
    snprintf(orig, sizeof(orig), "%s/%s", EYES_ORIG, rel);
    if (ensure_parent_dirs(dst) != 0) return -1;
    struct stat st;
    if (stat(orig, &st) == 0 && S_ISREG(st.st_mode)) {
        snprintf(tmp, sizeof(tmp), "%s.tmp.%d", dst, (int)getpid());
        unlink(tmp);
        if (symlink(orig, tmp) != 0) return -1;
        if (rename(tmp, dst) != 0) {
            unlink(tmp);
            return -1;
        }
        return 0;
    }
    unlink(dst);
    return 0;
}

/* 确保合并镜像已建立并挂载；已存在覆盖挂载时直接复用，绝不卸载/删除正在使用的目录 */
static int ensure_overlay(char *err, int err_size)
{
    if (err && err_size > 0) err[0] = '\0';
    if (overlay_is_active()) {
        struct stat st;
        if (is_mounted(EYES_ORIG) && stat(EYES_MERGED, &st) == 0 && S_ISDIR(st.st_mode))
            return 0;
        /* 覆盖状态不完整：只在能够安全卸下旧覆盖层时重建，绝不删除仍被占用的目录 */
        if (umount_target(SWF_TARGET) != 0) {
            snprintf(err, err_size, "overlay busy: cannot unmount %s", SWF_TARGET);
            return -1;
        }
        if (umount_target(EYES_ORIG) != 0) {
            bind_mount(EYES_MERGED, SWF_TARGET);
            snprintf(err, err_size, "overlay busy: cannot unmount %s", EYES_ORIG);
            return -1;
        }
        clear_mounted_marker();
    } else {
        /* 清理旧版逐文件挂载残留 */
        char entries[16][MAX_LINE];
        int n = read_mounted_list(entries, 16);
        for (int i = 0; i < n; i++) {
            if (strncmp(entries[i], SWF_TARGET "/", sizeof(SWF_TARGET)) == 0)
                umount_target(entries[i]);
        }
        if (is_mounted(EYES_ORIG)) {
            if (umount_target(EYES_ORIG) != 0) {
                snprintf(err, err_size, "overlay busy: %s", EYES_ORIG);
                return -1;
            }
        }
        clear_mounted_marker();
    }

    remove_tree(EYES_MERGED);
    if (mkdir_if_needed(EYES_MERGED, 0755) != 0) {
        snprintf(err, err_size, "mkdir merged failed");
        return -1;
    }
    if (!is_mounted(EYES_ORIG)) {
        if (mkdir_if_needed(EYES_ORIG, 0755) != 0) {
            snprintf(err, err_size, "mkdir orig failed");
            return -1;
        }
        if (bind_mount(SWF_TARGET, EYES_ORIG) != 0) {
            snprintf(err, err_size, "backup original swf failed");
            rmdir(EYES_ORIG);
            return -1;
        }
    }
    if (mirror_dir(EYES_ORIG, EYES_MERGED) != 0) {
        snprintf(err, err_size, "mirror original swf failed");
        return -1;
    }
    if (bind_mount(EYES_MERGED, SWF_TARGET) != 0) {
        snprintf(err, err_size, "mount merged swf failed");
        return -1;
    }
    write_mounted_marker();
    return 0;
}

/* 应用风格：在已挂载的合并目录内原子替换文件，不卸载/重建挂载点，避免运行中的 UI 读到空目录 */
static void unmount_all_swf(void)
{
    FILE *f = fopen(MOUNTED_LIST, "r");
    if (f) {
        char line[MAX_LINE];
        while (fgets(line, sizeof(line), f)) {
            trim(line);
            if (!line[0]) continue;
            if (strcmp(line, SWF_TARGET) == 0 ||
                strcmp(line, EYES_ORIG) == 0 ||
                strncmp(line, SWF_TARGET "/", strlen(SWF_TARGET) + 1) == 0) {
                umount_target(line);
            }
        }
        fclose(f);
    }
    if (is_mounted(SWF_TARGET)) umount_target(SWF_TARGET);
    if (is_mounted(EYES_ORIG)) umount_target(EYES_ORIG);
    remove_tree(EYES_MERGED);
    rmdir(EYES_ORIG);
    clear_mounted_marker();
}

/* Apply a style with per-file bind mounts from vfat directly onto existing
 * original SWF files. This avoids mirroring the whole SWF dir into tmpfs
 * (saves ~0.45MB RAM) and avoids touching original files. */
static int mount_style(const char *style, char *err, int err_size)
{
    if (err && err_size > 0) err[0] = '\0';
    char targets[MAX_STYLE_FILES][MAX_LINE];
    int count = read_style_targets(style, targets, MAX_STYLE_FILES);
    if (count <= 0) {
        snprintf(err, err_size, "style files.list not found: %s", style);
        return -1;
    }
    for (int i = 0; i < count; i++) {
        char src[MAX_PATH_BUF];
        struct stat st;
        snprintf(src, sizeof(src), "%s/%s/%s", EYES_ROOT, style, targets[i]);
        if (stat(src, &st) != 0 || !S_ISREG(st.st_mode)) {
            snprintf(err, err_size, "source missing: %s", targets[i]);
            return -1;
        }
    }
    unmount_all_swf();
    char mounted[MAX_STYLE_FILES][MAX_LINE];
    int mcount = 0;
    int skipped = 0;
    for (int i = 0; i < count; i++) {
        char src[MAX_PATH_BUF], dst[MAX_PATH_BUF];
        struct stat st;
        snprintf(src, sizeof(src), "%s/%s/%s", EYES_ROOT, style, targets[i]);
        snprintf(dst, sizeof(dst), "%s/%s", SWF_TARGET, targets[i]);
        if (stat(dst, &st) != 0) {
            /* Original root has no such alias file (e.g. root touch_*.swf);
             * skip without creating tmpfs copies. */
            skipped++;
            continue;
        }
        if (bind_mount(src, dst) != 0) {
            snprintf(err, err_size, "bind failed: %s", targets[i]);
            for (int j = 0; j < mcount; j++) umount_target(mounted[j]);
            clear_mounted_marker();
            return -1;
        }
        snprintf(mounted[mcount], MAX_LINE, "%s", dst);
        mcount++;
    }
    if (mcount <= 0) {
        snprintf(err, err_size, "no original SWF target mounted");
        return -1;
    }
    write_mounted_list(mounted, mcount);
    write_applied_list(targets, count);
    return mcount;
}

static int max_entries_for_style(const char *style)
{
    char entries[MAX_STYLE_FILES][MAX_LINE];
    return read_style_targets(style, entries, MAX_STYLE_FILES);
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
            char lp[MAX_PATH_BUF];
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
    int mounted = active[0] ? count_mounted_targets() : 0;
    snprintf(resp, resp_size,
             "{\"ok\":true,\"style\":\"%s\",\"mounted\":%d,\"merged\":%s,\"styles\":%s}",
             active, mounted, (active[0] && mounted > 0) ? "true" : "false", buf);
}

static int apply_style(const char *style, char *resp, int resp_size)
{
    if (!valid_style_name(style)) {
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"invalid style\"}");
        return 400;
    }
    char dir[MAX_PATH_BUF];
    snprintf(dir, sizeof(dir), "%s/%s", EYES_ROOT, style);
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"style not installed\"}");
        return 404;
    }
    char err[200] = "";
    int count = mount_style(style, err, sizeof(err));
    if (count < 0) {
        char e[256];
        int j = 0;
        for (const char *p = err; *p && j < (int)sizeof(e) - 2; p++) {
            if (*p == '"' || *p == '\\') e[j++] = '\\';
            e[j++] = *p;
        }
        e[j] = '\0';
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"%s\"}", e);
        return 500;
    }
    write_active_style(style);
    clear_eye_cache();
    snprintf(resp, resp_size,
             "{\"ok\":true,\"style\":\"%s\",\"mounted\":%d,\"merged\":true}",
             style, count);
    return 200;
}

static int reset_style(char *resp, int resp_size)
{
    unmount_all_swf();
    write_applied_list(NULL, 0);
    write_active_style("");
    clear_eye_cache();
    snprintf(resp, resp_size, "{\"ok\":true,\"style\":\"\",\"mounted\":0,\"merged\":false}");
    return 200;
}

static int delete_style(const char *style, char *resp, int resp_size)
{
    if (!valid_style_name(style)) {
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"invalid style\"}");
        return 400;
    }
    char dir[MAX_PATH_BUF];
    snprintf(dir, sizeof(dir), "%s/%s", EYES_ROOT, style);
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"style not installed\"}");
        return 404;
    }
    char active[64] = "";
    read_active_style(active, sizeof(active));
    if (strcmp(active, style) == 0) {
        /* ????????????? bind mount ????? */
        unmount_all_swf();
        write_applied_list(NULL, 0);
        write_active_style("");
        clear_eye_cache();
    }
    remove_tree(dir);
    if (stat(dir, &st) == 0) {
        snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"remove style failed\"}");
        return 500;
    }
    snprintf(resp, resp_size, "{\"ok\":true,\"removed\":\"%s\",\"style\":\"%s\"}", style,
             (active[0] && strcmp(active, style) == 0) ? "" : active);
    return 200;
}

int plug_init(void)
{
    char style[64] = "";
    if (read_active_style(style, sizeof(style)) == 0 && valid_style_name(style)) {
        char dir[MAX_PATH_BUF];
        snprintf(dir, sizeof(dir), "%s/%s", EYES_ROOT, style);
        struct stat st;
        if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) {
            char err[200] = "";
            if (mount_style(style, err, sizeof(err)) > 0) {
                write_active_style(style);
            }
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
        return reset_style(resp, resp_size);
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
    if (strcmp(req->path, "/delete") == 0 && strcmp(req->method, "POST") == 0) {
        char style[64];
        if (xwplug_json_str(req->body, "style", style, sizeof(style)) != 0) {
            snprintf(resp, resp_size, "{\"ok\":false,\"error\":\"style required\"}");
            return 400;
        }
        trim(style);
        return delete_style(style, resp, resp_size);
    }
    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("eyes")
