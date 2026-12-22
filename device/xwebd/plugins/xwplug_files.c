/**
 * @file xwplug_files.c
 * @brief 文件管理插件（《09 方案》B1, 首个功能迁移样板）
 *
 * 端点(经 /api/plugin/files/<sub> 或旧路径 /api/files* 改写访问):
 *   GET  /list?path=/var/upgrade  -> 目录清单 JSON
 *   GET  /delete?path=...         -> 删除单个文件
 *   POST /batch-delete {"paths":[...]} -> 批量删除
 *   GET  /cleanup                 -> 清理垃圾文件
 *
 * download/upload(大文件流式)留 xwebd 核心内置, 不迁插件。
 * 安全: validate_path(路径逃逸防护)+is_protected_file(保护清单)与 xwebd 内置同源。
 */

#include "xwplug_common.h"
#include <sys/stat.h>
#include <dirent.h>
#include <limits.h>
#include <fcntl.h>
#include <time.h>
#include <strings.h>
#include <sys/vfs.h>

#define FILES_BASE_DIR    "/var/upgrade"
#define FILES_BASE_DIR_LEN (sizeof(FILES_BASE_DIR) - 1)
#define FILES_RESP_MAX    32768

/* 受保护文件(与 xwebd XWEBD_PROTECT_FILES 同源) */
static const char *k_protect[] = {
    "xwebd", "sair", "sair_backup", "boot_watchdog.sh",
    "test.sh", "test.sh.new", "xiaozhi.log", "xwebd_persist.conf", NULL,
};
/* 文件页系统保护：核心程序/脚本/配置/插件/授权文件禁止删除（后端强制，UI 也隐藏删除） */
static int is_in_list(const char **list, const char *name);
static const char *k_protect_root[] = {
    "xwebd", "sair", "sair_backup", "sair_new", "sair_old",
    "boot_watchdog.sh", "watchdog_guard.sh", "memwatch.sh", "restore_stock.sh",
    "test.sh", "test.sh.new", "xiaozhi.log", "xwebd_persist.conf",
    "eventlogd", "eventlogd_init.sh", "wakecfg", "saveprofile.txt",
    "libsair_asr.so", "dui_auth_patch.sh", "batt_prompt",
    "battery_low.mp3", "battery_full.mp3", "alarm.wav", "alarm_chime.mp3",
    "alarm_voice_alarm.mp3", "alarm_voice_countdown.mp3",
    "alarm_voice_reminder.mp3", "alarm_voice_annual.mp3",
    "use_limit_exhausted.mp3", "silent_hi.wav",
    "say_hi_mute.sh", "menu_plugin_apply.sh",
    NULL
};
static const char *k_protect_dirs[] = {
    "/var/upgrade/clock", "/var/upgrade/plugins",
    "/var/upgrade/menu_plugin", "/var/upgrade/eyes",
    "/var/upgrade/wxbridge", NULL
};
static int has_suffix(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}
static int is_protected_path(const char *full_path)
{
    if (!full_path) return 1;
    if (strncmp(full_path, FILES_BASE_DIR, FILES_BASE_DIR_LEN) != 0) return 1;
    for (int i = 0; k_protect_dirs[i]; i++) {
        size_t n = strlen(k_protect_dirs[i]);
        if (strncmp(full_path, k_protect_dirs[i], n) == 0 &&
            (full_path[n] == '/' || full_path[n] == '\0'))
            return 1;
    }
    const char *rel = full_path + FILES_BASE_DIR_LEN;
    if (*rel == '/') rel++;
    if (!*rel) return 1;
    if (strchr(rel, '/') != NULL) return 0; /* music 等用户数据子目录可管理 */
    if (is_in_list(k_protect_root, rel)) return 1;
    if (strncmp(rel, "xwplug_", 7) == 0) return 1;
    if (has_suffix(rel, ".conf") || has_suffix(rel, ".sh") ||
        has_suffix(rel, ".so") || has_suffix(rel, ".log"))
        return 1;
    return 0;
}
/* 清理时直接删除的废弃/临时文件 */
static const char *k_cleanup[] = {
    "sair_new", "sair_old", ".upload_pid", ".api_token",
    "xwebd_old", "xwebd_new", "xwebd.bak", "xwplug-usb",
    "xwplug-eyes", "mqtt_handle.bin.disabled", "mqtt_handle.disabled",
    "config_nand0p3.bak",
    "dm_check.txt", "dm_safe.txt",
    "battery_low.wav", "battery_full.wav",
    "alarm_voice_alarm.wav", "alarm_voice_countdown.wav",
    "alarm_voice_reminder.wav", "alarm_voice_annual.wav",
    "charge_log.csv.old", "test.sh.clock_backup",
    NULL
};
/* 受保护子目录内仍可清理的旧版本备份（相对 /var/upgrade） */
static const char *k_cleanup_subpaths[] = {
    "clock/xclock.bak",
    "clock/xclock_supervisor.sh.bak_fix",
    NULL
};
/* 超大日志仅保留尾部，避免一次性清空影响排查 */
typedef struct { const char *path; long max_size; long keep_size; } log_trim_rule_t;
static const log_trim_rule_t k_trim_logs[] = {
    { "xwebd.log",            128*1024, 32*1024 },
    { "xiaozhi.log",          128*1024, 32*1024 },
    { "clock/clock.log",      128*1024, 32*1024 },
    { "xwplug.log",            64*1024, 16*1024 },
    { "memwatch.log",          64*1024, 16*1024 },
    { "boot_events.log",       64*1024, 16*1024 },
    { "wxbridge.log",          64*1024, 16*1024 },
    { "menu_plugin.log",       64*1024, 16*1024 },
    { "crash.log",             64*1024, 16*1024 },
    { "alarm.log",             64*1024, 16*1024 },
    { "battery_reminder.log",  64*1024, 16*1024 },
    { "charge_log.csv",        64*1024, 32*1024 },
    { "poweroff_guard.log",    16*1024,  4*1024 },
    { "lowbattery.log",        16*1024,  4*1024 },
    { NULL, 0, 0 }
};

static int is_in_list(const char **list, const char *name)
{
    for (int i = 0; list[i]; i++)
        if (strcmp(name, list[i]) == 0) return 1;
    return 0;
}

static int isxdigit_(int c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static void url_decode(const char *src, char *dst, int dst_size)
{
    int o = 0;
    for (int i = 0; src[i] && o < dst_size - 1; i++) {
        if (src[i] == '%' && isxdigit_((unsigned char)src[i + 1]) && isxdigit_((unsigned char)src[i + 2])) {
            char hex[3] = {src[i + 1], src[i + 2], 0};
            dst[o++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (src[i] == '+') {
            dst[o++] = ' ';
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

/* 路径校验: 解码+..拒绝+realpath 收敛到 BASE_DIR 内 */
static int validate_path(const char *raw_path, char *resolved, int resolved_size)
{
    char decoded[PATH_MAX];
    url_decode(raw_path, decoded, sizeof(decoded));
    if (strstr(decoded, "..")) return -1;

    char real_resolved[PATH_MAX];
    if (realpath(decoded, real_resolved) == NULL) {
        if (errno != ENOENT) return -1;
        snprintf(resolved, resolved_size, "%s", decoded);
    } else {
        snprintf(resolved, resolved_size, "%s", real_resolved);
    }
    if (strncmp(resolved, FILES_BASE_DIR, FILES_BASE_DIR_LEN) != 0) return -1;
    char next_char = resolved[FILES_BASE_DIR_LEN];
    if (next_char != '/' && next_char != '\0') return -1;
    return 0;
}

static void json_escape(const char *src, char *dst, int dst_size)
{
    int j = 0;
    for (int i = 0; src[i] && j < dst_size - 2; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = c; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (c == '\r') { dst[j++] = '\\'; dst[j++] = 'r'; }
        else if (c == '\t') { dst[j++] = '\\'; dst[j++] = 't'; }
        else if (c < 0x20) { j += snprintf(dst + j, dst_size - j, "\\u%04x", c); }
        else dst[j++] = c;
    }
    dst[j] = '\0';
}

/* 从 query 中取 "key=value"(到 & 或串尾) */
static int query_get(const char *query, const char *key, char *out, int out_size)
{
    if (!query || !*query) return -1;
    char pat[16];
    snprintf(pat, sizeof(pat), "%s=", key);
    const char *p = strstr(query, pat);
    if (!p) return -1;
    p += strlen(pat);
    const char *end = strchr(p, '&');
    int n = end ? (int)(end - p) : (int)strlen(p);
    if (n >= out_size) n = out_size - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return 0;
}

/* ---- 各端点 ---- */

typedef struct {
    char name[256];
    long size;
    long mtime;
    int is_dir;
    int is_prot;
} file_entry_t;

static int file_entry_cmp(const void *a, const void *b)
{
    const file_entry_t *x = (const file_entry_t *)a;
    const file_entry_t *y = (const file_entry_t *)b;
    if (x->is_dir != y->is_dir) return y->is_dir - x->is_dir;
    return strcasecmp(x->name, y->name);
}

static int ep_list(const xwplug_req_t *req, char *resp, int resp_size)
{
    char path_val[PATH_MAX] = "";
    query_get(req->query, "path", path_val, sizeof(path_val));

    char resolved[PATH_MAX];
    if (validate_path(path_val, resolved, sizeof(resolved)) != 0) {
        snprintf(resp, resp_size, "{\"error\":\"Invalid or unsafe path\"}");
        return 400;
    }

    DIR *dir = opendir(resolved);
    if (!dir) {
        snprintf(resp, resp_size, "{\"error\":\"Directory not found\"}");
        return 404;
    }

    enum { MAX_LIST = 240 };
    file_entry_t *entries = (file_entry_t *)malloc(sizeof(file_entry_t) * MAX_LIST);
    if (!entries) { closedir(dir); snprintf(resp, resp_size, "{\"error\":\"out of memory\"}"); return 500; }
    int count = 0, truncated = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        if (count >= MAX_LIST) { truncated = 1; break; }
        char full_path[PATH_MAX];
        snprintf(full_path, sizeof(full_path), "%s/%s", resolved, ent->d_name);
        struct stat st;
        if (stat(full_path, &st) != 0) continue;
        file_entry_t *fe = &entries[count++];
        snprintf(fe->name, sizeof(fe->name), "%s", ent->d_name);
        fe->size = (long)st.st_size;
        fe->mtime = (long)st.st_mtime;
        fe->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        fe->is_prot = is_protected_path(full_path) ? 1 : 0;
    }
    closedir(dir);
    qsort(entries, (size_t)count, sizeof(file_entry_t), file_entry_cmp);

    unsigned long long total_kb = 0, free_kb = 0;
    struct statfs sfs;
    if (statfs(resolved, &sfs) == 0) {
        unsigned long long bs = (unsigned long long)sfs.f_bsize;
        total_kb = (unsigned long long)sfs.f_blocks * bs / 1024ull;
        free_kb = (unsigned long long)sfs.f_bavail * bs / 1024ull;
    }

    char esc_path[PATH_MAX];
    json_escape(resolved, esc_path, sizeof(esc_path));
    int len = 0;
    APPEND_PRINTF(resp, len, resp_size,
                  "{\"path\":\"%s\",\"total_kb\":%llu,\"free_kb\":%llu,\"truncated\":%s,\"files\":[",
                  esc_path, total_kb, free_kb, truncated ? "true" : "false");
    for (int i = 0; i < count; i++) {
        if (len >= resp_size - 384) { truncated = 1; break; }
        char esc_name[512];
        json_escape(entries[i].name, esc_name, sizeof(esc_name));
        APPEND_PRINTF(resp, len, resp_size, "%s{\"name\":\"%s\",\"size\":%ld,\"is_dir\":%s,\"mtime\":%ld,\"protected\":%s}",
            i ? "," : "", esc_name, entries[i].size,
            entries[i].is_dir ? "true" : "false", entries[i].mtime,
            entries[i].is_prot ? "true" : "false");
    }
    APPEND_PRINTF(resp, len, resp_size, "]}");
    free(entries);
    return 200;
}

static int ep_delete(const xwplug_req_t *req, char *resp, int resp_size)
{
    char path_val[PATH_MAX] = "";
    query_get(req->query, "path", path_val, sizeof(path_val));

    char resolved[PATH_MAX];
    if (validate_path(path_val, resolved, sizeof(resolved)) != 0) {
        snprintf(resp, resp_size, "{\"error\":\"Invalid or unsafe path\"}");
        return 400;
    }
    if (is_protected_path(resolved)) {
        snprintf(resp, resp_size, "{\"error\":\"Protected system file\"}");
        return 403;
    }
    struct stat st;
    if (lstat(resolved, &st) != 0) {
        snprintf(resp, resp_size, "{\"error\":\"File not found\"}");
        return 404;
    }
    if (!S_ISREG(st.st_mode)) {
        snprintf(resp, resp_size, "{\"error\":\"Only regular files can be deleted\"}");
        return 400;
    }
    if (remove(resolved) != 0) {
        snprintf(resp, resp_size, "{\"error\":\"Delete failed\"}");
        return 500;
    }
    snprintf(resp, resp_size, "{\"ok\":true}");
    return 200;
}

static int ep_batch_delete(const xwplug_req_t *req, char *resp, int resp_size)
{
    int deleted = 0, skipped = 0;
    const char *p = strstr(req->body, "\"paths\"");
    if (!p) { snprintf(resp, resp_size, "{\"error\":\"Missing paths field\"}"); return 400; }
    p = strchr(p, '[');
    if (!p) { snprintf(resp, resp_size, "{\"error\":\"Invalid paths format\"}"); return 400; }
    p++;

    while (*p && *p != ']') {
        while (*p && (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (*p != '"') { p++; continue; }
        p++;
        char path_val[PATH_MAX];
        int i = 0;
        while (*p && *p != '"' && i < PATH_MAX - 1) {
            if (*p == '\\' && *(p + 1)) { p++; path_val[i++] = *p++; }
            else path_val[i++] = *p++;
        }
        path_val[i] = '\0';
        if (*p == '"') p++;

        char resolved[PATH_MAX];
        if (validate_path(path_val, resolved, sizeof(resolved)) == 0 &&
            !is_protected_path(resolved)) {
            struct stat st;
            if (lstat(resolved, &st) == 0 && S_ISREG(st.st_mode) && remove(resolved) == 0)
                deleted++;
            else
                skipped++;
        } else {
            skipped++;
        }
    }
    snprintf(resp, resp_size, "{\"deleted\":%d,\"skipped\":%d}", deleted, skipped);
    return 200;
}

static int trim_log_tail(const char *full_path, long max_size, long keep_size, long *saved)
{
    struct stat st;
    if (stat(full_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= max_size) return 0;
    if (keep_size < 1024) keep_size = 1024;
    if (keep_size > st.st_size) keep_size = (long)st.st_size;
    char *buf = (char *)malloc((size_t)keep_size + 1);
    if (!buf) return -1;
    int in = open(full_path, O_RDONLY);
    if (in < 0) { free(buf); return -1; }
    if (lseek(in, st.st_size - keep_size, SEEK_SET) < 0) { close(in); free(buf); return -1; }
    int rn = (int)read(in, buf, (size_t)keep_size);
    close(in);
    if (rn <= 0) { free(buf); return -1; }
    buf[rn] = '\0';
    int start = 0;
    while (start < rn && buf[start] != '\n') start++;
    if (start < rn) start++;
    if (start >= rn) start = 0;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", full_path);
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { free(buf); return -1; }
    int wn = rn - start;
    int ok = (wn > 0) ? (write(out, buf + start, (size_t)wn) == wn) : 1;
    close(out);
    free(buf);
    if (!ok || rename(tmp, full_path) != 0) { unlink(tmp); return -1; }
    *saved += (long)st.st_size - wn;
    return 1;
}

static void cleanup_add_item(char *items, int *ipos, int isz, int *count,
                             const char *rel_path, long size, const char *action)
{
    if (!items || !ipos || !count || *ipos >= isz - 256) return;
    char esc_path[512];
    json_escape(rel_path, esc_path, sizeof(esc_path));
    *ipos += snprintf(items + *ipos, (size_t)(isz - *ipos),
                      "%s{\"path\":\"%s\",\"size\":%ld,\"action\":\"%s\"}",
                      (*count) ? "," : "", esc_path, size, action);
    (*count)++;
}

static void cleanup_one_file(const char *full_path, const char *shown_path, int preview,
                             char *items, int *ipos, int isz, int *icount,
                             long *cleaned_bytes, int *cleaned_files)
{
    struct stat st;
    if (stat(full_path, &st) != 0 || !S_ISREG(st.st_mode)) return;
    if (preview) {
        cleanup_add_item(items, ipos, isz, icount, shown_path, (long)st.st_size, "delete");
        *cleaned_bytes += (long)st.st_size;
        (*cleaned_files)++;
    } else if (remove(full_path) == 0) {
        *cleaned_bytes += (long)st.st_size;
        (*cleaned_files)++;
    }
}

static int ep_cleanup(const xwplug_req_t *req, char *resp, int resp_size)
{
    int preview = (req && req->query && strstr(req->query, "preview=1") != NULL);
    long cleaned_bytes = 0;
    int cleaned_files = 0;
    char *items = NULL;
    int ipos = 0, icount = 0, isz = 16384;
    if (preview) {
        items = (char *)calloc(1, (size_t)isz);
        if (!items) { snprintf(resp, resp_size, "{\"error\":\"out of memory\"}"); return 500; }
    }
    long now = (long)time(NULL);

    for (int i = 0; k_trim_logs[i].path; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", FILES_BASE_DIR, k_trim_logs[i].path);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > k_trim_logs[i].max_size) {
            if (preview) {
                long keep = k_trim_logs[i].keep_size;
                if (keep < 1024) keep = 1024;
                if (keep > st.st_size) keep = (long)st.st_size;
                long saved = (long)st.st_size - keep;
                cleanup_add_item(items, &ipos, isz, &icount, k_trim_logs[i].path, saved, "trim");
                cleaned_bytes += saved;
                cleaned_files++;
            } else {
                long saved = 0;
                if (trim_log_tail(p, k_trim_logs[i].max_size, k_trim_logs[i].keep_size, &saved) == 1) {
                    cleaned_bytes += saved;
                    cleaned_files++;
                }
            }
        }
    }

    DIR *dir = opendir(FILES_BASE_DIR);
    if (!dir) {
        free(items);
        snprintf(resp, resp_size, "{\"error\":\"Cannot open base directory\"}");
        return 500;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;

        char full_path[PATH_MAX];
        snprintf(full_path, sizeof(full_path), "%s/%s", FILES_BASE_DIR, ent->d_name);
        struct stat st;
        if (lstat(full_path, &st) != 0 || S_ISDIR(st.st_mode)) continue;
        if (is_in_list(k_protect, ent->d_name) || is_protected_path(full_path)) continue;

        int junk = 0;
        if (!strcmp(ent->d_name, ".upload_pid")) {
            /* 上传 pid 文件: 进程不在或非 xwebd 时删除 */
            char pid_buf[16] = {0};
            int fd = open(full_path, O_RDONLY);
            if (fd >= 0) {
                int n = read(fd, pid_buf, sizeof(pid_buf) - 1);
                close(fd);
                while (n > 0 && (pid_buf[n-1]=='\n'||pid_buf[n-1]=='\r'||pid_buf[n-1]==' ')) n--;
                pid_buf[n] = '\0';
                int pid = atoi(pid_buf);
                char comm_path[64], comm[64] = {0};
                snprintf(comm_path, sizeof(comm_path), "/proc/%d/comm", pid);
                int cfd = open(comm_path, O_RDONLY);
                if (cfd >= 0) { read(cfd, comm, sizeof(comm)-1); close(cfd); }
                if (pid <= 0 || !strstr(comm, "xwebd")) junk = 1;
            }
        } else {
            junk = is_in_list(k_cleanup, ent->d_name);
            size_t namelen = strlen(ent->d_name);
            if (!junk && namelen >= 4 && !strcmp(ent->d_name + namelen - 4, ".tmp")) junk = 1;
            if (!junk && namelen >= 4 && !strcmp(ent->d_name + namelen - 4, ".old")) junk = 1;
            if (!junk && namelen >= 11 && !strncmp(ent->d_name, "test.sh.bak", 11)) junk = 1;
            if (!junk && namelen >= 24 && !strncmp(ent->d_name, "menu_plugin_apply.sh.bak", 24)) junk = 1;
            /* 插件安装中转遗留：运行时插件在 plugins/ 子目录，根目录 xwplug-* 为上传中转副本 */
            if (!junk && !strncmp(ent->d_name, "xwplug-", 7)) junk = 1;
            /* 上传中的 .upload_XXXXXX 可能仍在写入，仅清理超过 10 分钟的残留 */
            if (!junk && !strncmp(ent->d_name, ".upload_", 8) && (now - st.st_mtime) > 600) junk = 1;
        }

        if (junk) {
            if (preview) {
                cleanup_add_item(items, &ipos, isz, &icount, ent->d_name, (long)st.st_size, "delete");
                cleaned_bytes += st.st_size;
                cleaned_files++;
            } else if (remove(full_path) == 0) {
                cleaned_bytes += st.st_size;
                cleaned_files++;
            }
        }
    }
    closedir(dir);

    /* 受保护子目录内遗留的旧版本备份 */
    for (int i = 0; k_cleanup_subpaths[i]; i++) {
        char fp[PATH_MAX];
        snprintf(fp, sizeof(fp), "%s/%s", FILES_BASE_DIR, k_cleanup_subpaths[i]);
        cleanup_one_file(fp, k_cleanup_subpaths[i], preview, items, &ipos, isz, &icount,
                         &cleaned_bytes, &cleaned_files);
    }

    /* /tmp 中调试/升级留下的旧备份（tmpfs 占用 RAM，优先清理） */
    DIR *td = opendir("/tmp");
    if (td) {
        while ((ent = readdir(td)) != NULL) {
            if (strncmp(ent->d_name, "xclock.bak", 10) != 0 &&
                strncmp(ent->d_name, "xwebd.bak", 9) != 0)
                continue;
            char fp[PATH_MAX], shown[PATH_MAX];
            snprintf(fp, sizeof(fp), "/tmp/%s", ent->d_name);
            snprintf(shown, sizeof(shown), "/tmp/%s", ent->d_name);
            cleanup_one_file(fp, shown, preview, items, &ipos, isz, &icount,
                             &cleaned_bytes, &cleaned_files);
        }
        closedir(td);
    }

    /* menu_plugin 目录下遗留的 .new/.tmp 覆盖临时文件 */
    char mp_dir[PATH_MAX];
    snprintf(mp_dir, sizeof(mp_dir), "%s/menu_plugin", FILES_BASE_DIR);
    DIR *md = opendir(mp_dir);
    if (md) {
        while ((ent = readdir(md)) != NULL) {
            size_t namelen = strlen(ent->d_name);
            int is_tmp = (namelen >= 4 && (!strcmp(ent->d_name + namelen - 4, ".tmp") ||
                                           !strcmp(ent->d_name + namelen - 4, ".new")));
            if (!is_tmp) continue;
            char fp[PATH_MAX];
            snprintf(fp, sizeof(fp), "%s/%s", mp_dir, ent->d_name);
            struct stat st;
            if (stat(fp, &st) == 0 && S_ISREG(st.st_mode)) {
                if (preview) {
                    char rel[512];
                    snprintf(rel, sizeof(rel), "menu_plugin/%s", ent->d_name);
                    cleanup_add_item(items, &ipos, isz, &icount, rel, (long)st.st_size, "delete");
                    cleaned_bytes += st.st_size;
                    cleaned_files++;
                } else if (remove(fp) == 0) {
                    cleaned_bytes += st.st_size;
                    cleaned_files++;
                }
            }
        }
        closedir(md);
    }

    if (preview) {
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"dry_run\":true,\"cleaned_files\":%d,\"cleaned_bytes\":%ld,\"items\":[%s]}",
                 cleaned_files, cleaned_bytes, items ? items : "");
        free(items);
        return 200;
    }
    snprintf(resp, resp_size, "{\"ok\":true,\"cleaned_files\":%d,\"cleaned_bytes\":%ld}",
             cleaned_files, cleaned_bytes);
    return 200;
}

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/list") == 0 && strcmp(req->method, "GET") == 0)
        return ep_list(req, resp, resp_size);
    if (strcmp(req->path, "/delete") == 0 && strcmp(req->method, "GET") == 0)
        return ep_delete(req, resp, resp_size);
    if (strcmp(req->path, "/batch-delete") == 0 && strcmp(req->method, "POST") == 0)
        return ep_batch_delete(req, resp, resp_size);
    if (strcmp(req->path, "/cleanup") == 0 && strcmp(req->method, "GET") == 0)
        return ep_cleanup(req, resp, resp_size);

    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

/* files 插件响应较大(list 可达 32KB), 覆盖骨架默认缓冲 */
#undef XWPLUG_RESP_MAX
#define XWPLUG_RESP_MAX 32768
XWPLUG_MAIN("files")
