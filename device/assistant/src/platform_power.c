/**
 * @file platform_power.c
 * @brief 平台电源/音效封装实现（白名单隔离层，见 platform_power.h）
 */
#include "platform_power.h"
#include "plog.h"
#include "reverse/applib_api.h" /* broadcast_msg */

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

/* ---- libmsg_server_api: sound_tts_play(id) ------------------------------- */

typedef int (*snd_tts_fn_t)(int id);

static snd_tts_fn_t load_sound_tts_play(void)
{
    static snd_tts_fn_t fn;
    static int resolved;

    if (!resolved)
    {
        resolved = 1;
        void *h = dlopen("libmsg_server_api.so", RTLD_NOW | RTLD_LAZY);
        if (h)
        {
            fn = (snd_tts_fn_t)dlsym(h, "sound_tts_play");
        }
        if (!fn)
            PLOG_W("PW", "sound_tts_play 不可用: %s", h ? dlerror() : "dlopen failed");
    }
    return fn;
}

void platform_tts_play(int id)
{
    if (id < 0)
        return;

    snd_tts_fn_t fn = load_sound_tts_play();
    if (fn)
    {
        /* 返回值语义未逆向确认, 但必须记录: 占位音是触限回退的最后
         * 一道提示, 静默失败只能靠听感发现(2026-10-09 23:42 事故) */
        int ret = fn(id);
        PLOG_I("PW", "tts_play(%d) -> %d", id, ret);
    }
}

/* ---- libmusic_player_api: 本地音频文件播放 (原生 music_player 服务) ----
 * ABI 依据 M2 §5.1/§11.5 + alarm_play.so 调用序列印证:
 *   mp_open() 无参返回 handle (内部 start_service("music_player")+RPC 1000)
 *   mp_set_file(handle, url) / mp_play / mp_stop / mp_close(handle)
 *   mp_get_cur_time / mp_get_total_time 返回值即秒
 * 红线: 只经库函数调用, 绝不发裸 RPC(1001 close 裸发曾致服务死亡→整机重启) */

typedef void *(*mp_open_fn)(void);
typedef int (*mp_handle_fn)(void *);
typedef int (*mp_set_file_fn)(void *, const char *);
typedef int (*mp_time_fn)(void *);
typedef int (*mp_seek_fn)(void *, int);

/* 提示音播放中标志: 起播成功置位, 播完线程清零, use_limit 据此
 * 在播放期+播后冷却窗内静默拦截唤醒(提示音人声被 ASR 误判自我触发) */
static volatile int g_media_playing = 0;
static volatile int g_media_stop = 0;
static volatile int g_media_paused = 0;
static void *g_media_mp = NULL;
static pthread_mutex_t g_media_ctrl_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_media_title[128] = "";
static char g_media_id[48] = "";
static char g_media_path[256] = "";
static int g_media_is_song = 0;
static volatile int g_media_ended = 0;   /* 自然播完=1，用户停止/切歌/超时=0 */
static char g_pending_media_title[128] = "";
static int g_has_pending_media_title = 0;

static void media_json_escape(const char *s, char *out, int out_size)
{
    int i = 0;
    if (!out || out_size <= 0) return;
    if (!s) s = "";
    while (*s && i < out_size - 2)
    {
        unsigned char c = (unsigned char)*s++;
        if (c == '"' || c == '\\') { out[i++] = '\\'; out[i++] = (char)c; }
        else if (c == '\n') { out[i++] = '\\'; out[i++] = 'n'; }
        else if (c == '\r') { out[i++] = '\\'; out[i++] = 'r'; }
        else if (c == '\t') { out[i++] = '\\'; out[i++] = 't'; }
        else if (c >= 0x20) out[i++] = (char)c;
    }
    out[i] = '\0';
}

static void media_write_status(int playing, int paused, int song, int pos, int duration)
{
    char etitle[256], eid[96];
    char buf[768];
    char tmp[64];
    media_json_escape(g_media_title, etitle, sizeof(etitle));
    media_json_escape(g_media_id, eid, sizeof(eid));
    int n = snprintf(buf, sizeof(buf),
                     "{\"ok\":true,\"playing\":%s,\"paused\":%s,\"song\":%s,"
                     "\"title\":\"%s\",\"id\":\"%s\",\"pos\":%d,\"duration\":%d,\"ended\":%s}\n",
                     playing ? "true" : "false", paused ? "true" : "false",
                     song ? "true" : "false", etitle, eid,
                     pos < 0 ? 0 : pos, duration < 0 ? 0 : duration,
                     (playing || paused) ? "false" : (g_media_ended ? "true" : "false"));
    if (n <= 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    snprintf(tmp, sizeof(tmp), "/tmp/sair_media.json.tmp");
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    (void)!write(fd, buf, (size_t)n);
    close(fd);
    rename(tmp, "/tmp/sair_media.json");
}

int platform_media_is_playing(void)
{
    return g_media_playing;
}

void platform_media_stop(void)
{
    if (g_media_playing)
        g_media_stop = 1;
}

/* music_player 符号缓存: 进程内首次播放时解析一次, 后续复用 */
static void *s_mp_lib;
static mp_open_fn s_f_open;
static mp_set_file_fn s_f_set;
static mp_handle_fn s_f_play, s_f_stop, s_f_close;
static mp_time_fn s_f_cur, s_f_total, s_f_status;
static mp_handle_fn s_f_pause, s_f_resume;
static mp_seek_fn s_f_seek;

static int mp_api_resolve(void)
{
    if (s_f_open)
        return 0;
    s_mp_lib = dlopen("libmusic_player_api.so", RTLD_NOW);
    if (!s_mp_lib)
    {
        PLOG_W("PW", "libmusic_player_api 加载失败: %s", dlerror());
        return -1;
    }
    s_f_open = (mp_open_fn)dlsym(s_mp_lib, "mp_open");
    s_f_set = (mp_set_file_fn)dlsym(s_mp_lib, "mp_set_file");
    s_f_play = (mp_handle_fn)dlsym(s_mp_lib, "mp_play");
    s_f_stop = (mp_handle_fn)dlsym(s_mp_lib, "mp_stop");
    s_f_close = (mp_handle_fn)dlsym(s_mp_lib, "mp_close");
    s_f_cur = (mp_time_fn)dlsym(s_mp_lib, "mp_get_cur_time");
    s_f_total = (mp_time_fn)dlsym(s_mp_lib, "mp_get_total_time");
    s_f_status = (mp_time_fn)dlsym(s_mp_lib, "mp_get_status");
    s_f_pause = (mp_handle_fn)dlsym(s_mp_lib, "mp_pause");
    s_f_resume = (mp_handle_fn)dlsym(s_mp_lib, "mp_resume");
    s_f_seek = (mp_seek_fn)dlsym(s_mp_lib, "mp_seek");
    /* mp_get_total_time 仅用于播放进度展示: 该值对 16kHz 单声道 mp3 偏短,
     * 播完判定仍走 media_play_thread 的停滞检测 */
    if (!s_f_open || !s_f_set || !s_f_play || !s_f_stop || !s_f_close)
    {
        PLOG_W("PW", "music_player API 符号缺失");
        s_f_open = NULL;
        return -1;
    }
    return 0;
}

typedef struct
{
    void *mp;    /* music_player handle */
    char *path;  /* 仅播完日志用 */
    int max_seconds;
} mp_play_ctx_t;

static void *media_play_thread(void *arg)
{
    mp_play_ctx_t *ctx = (mp_play_ctx_t *)arg;
    /* 轮询播完(纯停滞检测, max_seconds 超时兜底):
     * 不用 cur>=total 判定——music_player 对 16kHz 单声道 mp3 报的
     * total 偏短(实测 4.0s 文件报 ~3.5s), 到 total 即 stop 会截掉
     * 末尾 ~0.5s, 末字戛然而止(2026-08-31 实测事故). 改等播放位置
     * 真正停滞(播完引擎归位): cur 连续 3 轮(1.5s)不变视为播完.
     * 暂停期间不判播完；每次循环刷新 /tmp/sair_media.json 供控制台显示进度 */
    int prev_cur = -1;
    int stagnant = 0;
    int total_s = 0;
    int natural_end = 0;
    int max_iters = ctx->max_seconds > 0 ? ctx->max_seconds * 2 : 60;
    for (int i = 0; i < max_iters; i++)
    {
        usleep(500 * 1000);
        if (g_media_stop)
            break;
        if (!s_f_cur)
            continue;
        /* 实测 mp_get_cur_time / mp_get_total_time 返回毫秒；状态文件统一用秒 */
        int cur_ms = s_f_cur(ctx->mp);
        if (s_f_total)
        {
            int t_ms = s_f_total(ctx->mp);
            if (t_ms > 0) total_s = t_ms / 1000;
        }
        media_write_status(1, g_media_paused, g_media_is_song, cur_ms / 1000, total_s);
        stagnant = (!g_media_paused && cur_ms == prev_cur) ? stagnant + 1 : 0;
        prev_cur = cur_ms;
        if (!g_media_paused && stagnant >= 3 && (cur_ms > 0 || i >= 10)) {
            natural_end = 1;
            break;
        }
    }
    pthread_mutex_lock(&g_media_ctrl_mu);
    if (g_media_mp == ctx->mp)
        g_media_mp = NULL;
    s_f_stop(ctx->mp);
    s_f_close(ctx->mp); /* 内含 stop_service, music_player 进程随之退出 */
    g_media_playing = 0;
    g_media_paused = 0;
    g_media_ended = natural_end;
    pthread_mutex_unlock(&g_media_ctrl_mu);
    media_write_status(0, 0, g_media_is_song, 0, total_s);
    PLOG_I("PW", "音频播完: %s (ended=%d)", ctx->path, natural_end);
    free(ctx->path);
    free(ctx);
    return NULL;
}

int platform_media_play_file_ex(const char *path, int max_seconds)
{
    if (!path || access(path, R_OK) != 0)
        return -1;
    if (max_seconds < 1) max_seconds = 1;
    if (max_seconds > 900) max_seconds = 900;
    if (g_media_playing)
    {
        g_media_stop = 1;
        for (int i = 0; i < 24 && g_media_playing; i++)
            usleep(100 * 1000);
    }
    g_media_stop = 0;
    g_media_ended = 0;
    if (mp_api_resolve() != 0)
        return -1;

    /* 更新当前播放元信息（歌曲/提示音/闹钟都写入状态文件；控制台只在 song=true 时显示为歌曲） */
    {
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        char new_title[128] = "";
        char new_id[48] = "";
        int is_song = 0;
        const char *mc = strstr(path, "/music_cache/");
        if (mc)
        {
            is_song = 1;
            snprintf(new_id, sizeof(new_id), "%s", base);
            char *dot = strrchr(new_id, '.');
            if (dot) *dot = '\0';
        }
        pthread_mutex_lock(&g_media_ctrl_mu);
        if (g_has_pending_media_title && g_pending_media_title[0])
        {
            is_song = 1; /* TF 本地歌曲由 xclock 传入标题，也按歌曲状态展示 */
            snprintf(new_title, sizeof(new_title), "%s", g_pending_media_title);
        }
        else if (is_song)
            snprintf(new_title, sizeof(new_title), "%s", new_id);
        else
            snprintf(new_title, sizeof(new_title), "%s", base);
        g_has_pending_media_title = 0;
        g_pending_media_title[0] = '\0';
        snprintf(g_media_title, sizeof(g_media_title), "%s", new_title);
        snprintf(g_media_id, sizeof(g_media_id), "%s", new_id);
        snprintf(g_media_path, sizeof(g_media_path), "%s", path);
        g_media_is_song = is_song;
        g_media_paused = 0;
        pthread_mutex_unlock(&g_media_ctrl_mu);
    }

    /* 同步起播: 返回 0 = 确已出声。此前整个流程跑在 detached 线程里,
     * dlopen/mp_open/set_file/play 任一失败都只在线程内打 WARN 就退出,
     * 调用方照样拿到 0 且不再回退占位音——应播提示音的场合全静默
     * (2026-10-09 事故形态)。可失败步骤必须放调用线程 */
    void *mp = s_f_open();
    if (!mp)
    {
        PLOG_W("PW", "mp_open 失败: %s", path);
        return -1;
    }
    /* music_player URL 校验要求 file:// 前缀(M2 §5.3: check_url 家族) */
    char url[1100];
    snprintf(url, sizeof(url), "file://%s", path);
    /* 返回值语义(反汇编 0xa70): set_file 成功返回 strlen(url)(>0), 失败 -1;
     * play/stop 失败返回负数 */
    if (s_f_set(mp, url) < 0 || s_f_play(mp) < 0)
    {
        PLOG_W("PW", "mp_set_file/mp_play 失败: %s", path);
        s_f_close(mp);
        return -1;
    }
    PLOG_I("PW", "播放提示音: %s", path);
    pthread_mutex_lock(&g_media_ctrl_mu);
    g_media_mp = mp;
    g_media_playing = 1;
    g_media_paused = 0;
    pthread_mutex_unlock(&g_media_ctrl_mu);
    media_write_status(1, 0, g_media_is_song, 0, 0);

    mp_play_ctx_t *ctx = (mp_play_ctx_t *)malloc(sizeof(*ctx));
    if (!ctx)
        goto fail_stop;
    ctx->mp = mp;
    ctx->path = strdup(path);
    ctx->max_seconds = max_seconds;
    if (!ctx->path)
    {
        free(ctx);
        goto fail_stop;
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 32 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, media_play_thread, ctx) != 0)
    {
        pthread_attr_destroy(&attr);
        free(ctx->path);
        free(ctx);
        goto fail_stop;
    }
    pthread_attr_destroy(&attr);
    return 0;

fail_stop:
    pthread_mutex_lock(&g_media_ctrl_mu);
    if (g_media_mp == mp) g_media_mp = NULL;
    s_f_stop(mp);
    s_f_close(mp);
    g_media_playing = 0;
    g_media_paused = 0;
    pthread_mutex_unlock(&g_media_ctrl_mu);
    media_write_status(0, 0, g_media_is_song, 0, 0);
    return -1;
}

int platform_media_play_file(const char *path)
{
    return platform_media_play_file_ex(path, 30);
}

void platform_media_set_song_title(const char *title)
{
    pthread_mutex_lock(&g_media_ctrl_mu);
    if (title && title[0])
    {
        snprintf(g_pending_media_title, sizeof(g_pending_media_title), "%s", title);
        g_has_pending_media_title = 1;
    }
    else
    {
        g_pending_media_title[0] = '\0';
        g_has_pending_media_title = 0;
    }
    pthread_mutex_unlock(&g_media_ctrl_mu);
}

int platform_media_toggle_pause(void)
{
    int r = -1;
    pthread_mutex_lock(&g_media_ctrl_mu);
    if (g_media_playing && g_media_mp)
    {
        if (g_media_paused)
        {
            if (s_f_resume) r = s_f_resume(g_media_mp);
            if (r >= 0) g_media_paused = 0;
        }
        else
        {
            if (s_f_pause) r = s_f_pause(g_media_mp);
            if (r >= 0) g_media_paused = 1;
        }
        if (r >= 0)
        {
            int cur = s_f_cur ? s_f_cur(g_media_mp) / 1000 : 0;
            int total = s_f_total ? s_f_total(g_media_mp) / 1000 : 0;
            media_write_status(1, g_media_paused, g_media_is_song, cur, total);
        }
    }
    pthread_mutex_unlock(&g_media_ctrl_mu);
    PLOG_I("PW", "media toggle_pause -> %d (paused=%d)", r, g_media_paused);
    return r;
}

int platform_media_seek(int seconds)
{
    int r = -1;
    if (seconds < 0) seconds = 0;
    pthread_mutex_lock(&g_media_ctrl_mu);
    if (g_media_playing && g_media_mp && s_f_seek)
    {
        /* mp_seek 参数实测为毫秒 */
        r = s_f_seek(g_media_mp, seconds * 1000);
        if (r >= 0)
        {
            int total = s_f_total ? s_f_total(g_media_mp) / 1000 : 0;
            media_write_status(1, g_media_paused, g_media_is_song, seconds, total);
        }
    }
    pthread_mutex_unlock(&g_media_ctrl_mu);
    PLOG_I("PW", "media seek(%d) -> %d", seconds, r);
    return r;
}

/* ---- 唱歌歌曲待播队列 ----
 * 云端 MCP 调用 self.sing_song 时先把歌曲路径挂起，等本轮 TTS 结束/会话清理
 * 进入 Idle 后再真正起播，避免与小智确认语音重叠，也避免在 Listening 态把歌声
 * 当成用户输入上行云端。 */
static pthread_mutex_t g_song_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_song_pending = 0;
static char g_song_pending_path[256] = "";
static char g_song_pending_title[96] = "";
static uint64_t g_song_pending_ms = 0;

static uint64_t song_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void platform_song_queue(const char *path, const char *title)
{
    if (!path || !path[0])
        return;
    pthread_mutex_lock(&g_song_mu);
    snprintf(g_song_pending_path, sizeof(g_song_pending_path), "%s", path);
    snprintf(g_song_pending_title, sizeof(g_song_pending_title), "%s", title ? title : "");
    g_song_pending = 1;
    g_song_pending_ms = song_now_ms();
    pthread_mutex_unlock(&g_song_mu);
    PLOG_I("PW", "sing queued: %s (%s)", g_song_pending_title, path);
}

void platform_song_cancel(void)
{
    pthread_mutex_lock(&g_song_mu);
    g_song_pending = 0;
    g_song_pending_path[0] = '\0';
    g_song_pending_title[0] = '\0';
    pthread_mutex_unlock(&g_song_mu);
}

int platform_song_has_pending(void)
{
    int v;
    pthread_mutex_lock(&g_song_mu);
    v = g_song_pending;
    pthread_mutex_unlock(&g_song_mu);
    return v;
}

uint64_t platform_song_pending_elapsed_ms(void)
{
    uint64_t el = 0;
    pthread_mutex_lock(&g_song_mu);
    if (g_song_pending && g_song_pending_ms > 0)
    {
        uint64_t now = song_now_ms();
        if (now > g_song_pending_ms)
            el = now - g_song_pending_ms;
    }
    pthread_mutex_unlock(&g_song_mu);
    return el;
}

void platform_song_play_pending(void)
{
    char path[256], title[96];
    pthread_mutex_lock(&g_song_mu);
    if (!g_song_pending)
    {
        pthread_mutex_unlock(&g_song_mu);
        return;
    }
    snprintf(path, sizeof(path), "%s", g_song_pending_path);
    snprintf(title, sizeof(title), "%s", g_song_pending_title);
    g_song_pending = 0;
    g_song_pending_path[0] = '\0';
    g_song_pending_title[0] = '\0';
    pthread_mutex_unlock(&g_song_mu);
    if (!path[0])
        return;
    PLOG_I("PW", "sing start: %s (%s)", title, path);
    platform_media_set_song_title(title);
    if (platform_media_play_file_ex(path, 600) != 0)
        PLOG_W("PW", "sing start failed: %s", path);
}

/* ---- 优雅关机 ---- */

/**
 * 关机兜底线程：给原生动画链 12s 时窗(关机动画 + manager 杀应用)。
 * 正常关机会经由 manager 杀死本进程，该线程根本活不到执行 system()；
 * 一旦活着执行到说明优雅链路失效，硬关兜底。时窗不宜过短，否则会
 * 在动画播放中途 poweroff -f 打断动画(实测教训)。
 */
static void *shutdown_fallback_thread(void *arg)
{
    (void)arg;
    sleep(12);
    PLOG_W("PW", "优雅关机 12s 未生效, fallback poweroff -f");
    system("poweroff -f");
    return NULL;
}

/* 广播 MSG_SHORTCUT_POWER(63) 子码 200 —— 定时关机到期消息
 * (libsystime __systime_broadcast_msg2(63,200) 同款, P3 §5).
 * launcher 收到后: 先弹"定时关机"提示 msgbox(libcommonui
 * msgbox_proc_sys 0x1aeb8: msg63/子码200 → msgbox(40,5,7), 弹窗为
 * 定时关机链固有 UI, 无法从 sair 侧消除), 随后进关机场景播
 * shut_down.swf 动画, manager 杀应用后断电.
 * 已试路线对比(2026-08-30 实机):
 *   systime_set_timed_shutdown_time(1): 同样弹窗+动画(殊途同归 63,200)
 *   send_async_msg("launcher",[113]): 无弹窗但无动画(直接关)
 * 用户决策: 接受弹窗换取原生动画, 观感代价记录在案. */
int platform_power_shutdown_elegant(void)
{
    /* 关机动画期间通知 xclock 抑制自动回时钟（/tmp 重启自动清理） */
    FILE *lk = fopen("/tmp/xiaozhi_poweroff.lock", "w");
    if (lk) { fputs("1\n", lk); fclose(lk); }

    char msg[8];
    memset(msg, 0, sizeof(msg));
    *(int *)msg = 63;        /* MSG_SHORTCUT_POWER */
    *(int *)(msg + 4) = 200; /* 子码: 定时关机到期 */
    int ret = broadcast_msg(msg);
    PLOG_I("PW", "已广播 MSG_SHORTCUT_POWER(63,200), 弹窗+动画+关机 (ret=%d)", ret);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 24 * 1024);
    if (pthread_create(&tid, &attr, shutdown_fallback_thread, NULL) != 0)
        PLOG_W("PW", "fallback 线程创建失败");
    pthread_attr_destroy(&attr);
    return 0;
}

void platform_power_reboot(void)
{
    /* 原生无重启动画链（03 §8.3 仅关机有）；system("reboot") 即等价路径 */
    system("reboot");
}
