/**
 * @file batt_prompt.c
 * @brief 低电量 / 充满电语音提醒播放器（短生命周期 helper，由 xwplug-battery 触发）
 *
 * 用法:
 *   batt_prompt low    -> 播放 /var/upgrade/battery_low.wav，缺失/失败回退原生 TTS id=10
 *   batt_prompt full   -> 播放 /var/upgrade/battery_full.wav
 *   batt_prompt file <path> -> 播放指定 16-bit PCM WAV
 *   batt_prompt tts <id>    -> 播放原生 msg_server TTS 提示音
 *
 * 通过 dlopen 加载设备原生 uClibc 库：
 *   先加载 libapconfig/libconfigpart/libapplib 到全局符号表，
 *   再加载 libaudio_service_api 直接写入 PCM 播放轨（不占用 music_player），
 *   或加载 libmsg_server_api 调用 sound_tts_play。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>

#define LOW_WAV   "/var/upgrade/battery_low.wav"
#define FULL_WAV  "/var/upgrade/battery_full.wav"
#define LOW_MP3   "/var/upgrade/battery_low.mp3"
#define FULL_MP3  "/var/upgrade/battery_full.mp3"
#define AUDIO_TRACK_TYPE_MUSIC 1

typedef struct {
    int32_t *channel_data[6];
    int32_t num_channels;
    int32_t num_samples;
    int32_t shift_bits;
    int32_t reserved[3];
} audio_params_t;

static int preload_native_libs(void)
{
    static int loaded = 0;
    if (loaded) return 0;
    /* 依 NEEDED 顺序先入全局符号表，避免 libapplib/libmsg_server_api 缺少 get_config 等符号 */
    const char *order[] = {
        "libconfigpart.so", "libapconfig.so", "libapplib.so", NULL
    };
    for (int i = 0; order[i]; i++) {
        if (!dlopen(order[i], RTLD_NOW | RTLD_GLOBAL)) {
            fprintf(stderr, "batt_prompt: preload %s failed: %s\n", order[i], dlerror());
            return -1;
        }
    }
    loaded = 1;
    return 0;
}

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

typedef void *(*create_fn)(const char *);
typedef int (*init_fn)(void *, int, int, int);
typedef int (*play_fn)(void *);
typedef int (*flush_fn)(void *);
typedef int (*stop_fn)(void *);
typedef void (*delete_fn)(void *);
typedef int (*write_fn)(void *, audio_params_t *);

/* 主程序导出 g_this_app_info，满足 libapplib / libaudio_service_api 对当前应用信息的引用 */
typedef struct {
    int pid;
    char name[32];
    char mq_name[64];
    unsigned char rest[292];
} fake_app_info_t;
static fake_app_info_t g_fake_app;
void *g_this_app_info = &g_fake_app;

static int play_wav(const char *path, const char *stopflag)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "batt_prompt: open %s failed\n", path); return -1; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 44 || fsz > 4 * 1024 * 1024) { fclose(f); return -1; }
    unsigned char *buf = (unsigned char *)malloc((size_t)fsz);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) { free(buf); fclose(f); return -1; }
    fclose(f);

    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "batt_prompt: not WAV: %s\n", path);
        free(buf);
        return -1;
    }
    int rate = 0, channels = 0, bits = 0;
    const unsigned char *pcm = NULL;
    int pcm_len = 0;
    long pos = 12;
    while (pos + 8 <= fsz) {
        const unsigned char *ch = buf + pos;
        uint32_t csz = rd32(ch + 4);
        if (memcmp(ch, "fmt ", 4) == 0 && csz >= 16 && pos + 8 + 16 <= fsz) {
            uint16_t fmt = rd16(ch + 8);
            channels = rd16(ch + 10);
            rate = (int)rd32(ch + 12);
            bits = rd16(ch + 22);
            if (fmt != 1) { fprintf(stderr, "batt_prompt: non-PCM WAV\n"); free(buf); return -1; }
        } else if (memcmp(ch, "data", 4) == 0) {
            long avail = fsz - (pos + 8);
            pcm = ch + 8;
            pcm_len = (int)((csz <= (uint32_t)avail) ? csz : avail);
            break;
        }
        pos += 8 + (long)csz + (csz & 1u);
    }
    if (!pcm || !rate || !channels || bits != 16 || channels < 1 || channels > 2) {
        fprintf(stderr, "batt_prompt: unsupported WAV (rate=%d ch=%d bits=%d)\n", rate, channels, bits);
        free(buf);
        return -1;
    }

    if (preload_native_libs() != 0) { free(buf); return -1; }
    void *h = dlopen("libaudio_service_api.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { fprintf(stderr, "batt_prompt: dlopen audio api failed: %s\n", dlerror()); free(buf); return -1; }
    create_fn f_create = (create_fn)dlsym(h, "audio_track_create");
    init_fn f_init = (init_fn)dlsym(h, "audio_track_init");
    play_fn f_play = (play_fn)dlsym(h, "audio_track_play");
    flush_fn f_flush = (flush_fn)dlsym(h, "audio_track_flush");
    stop_fn f_stop = (stop_fn)dlsym(h, "audio_track_stop");
    delete_fn f_delete = (delete_fn)dlsym(h, "audio_track_delete");
    write_fn f_write = (write_fn)dlsym(h, "audio_track_write_data");
    if (!f_create || !f_init || !f_play || !f_flush || !f_stop || !f_delete || !f_write) {
        fprintf(stderr, "batt_prompt: audio api symbols missing\n");
        dlclose(h); free(buf); return -1;
    }

    void *track = f_create(NULL);
    if (!track) { fprintf(stderr, "batt_prompt: audio_track_create failed\n"); dlclose(h); free(buf); return -1; }
    if (f_init(track, channels, rate, AUDIO_TRACK_TYPE_MUSIC) != 0) {
        fprintf(stderr, "batt_prompt: audio_track_init failed\n");
        f_delete(track); dlclose(h); free(buf); return -1;
    }
    if (f_play(track) != 0) {
        fprintf(stderr, "batt_prompt: audio_track_play failed\n");
        f_delete(track); dlclose(h); free(buf); return -1;
    }

    int frames_total = pcm_len / (2 * channels);
    int chunk_frames = rate / 10; /* 100ms */
    if (chunk_frames < 160) chunk_frames = 160;
    if (chunk_frames > 4096) chunk_frames = 4096;
    int32_t *chbuf[2] = {NULL, NULL};
    for (int c = 0; c < channels; c++) chbuf[c] = (int32_t *)malloc(sizeof(int32_t) * chunk_frames);
    if (!chbuf[0] || (channels > 1 && !chbuf[1])) {
        f_flush(track); f_stop(track); f_delete(track); dlclose(h); free(buf);
        if (chbuf[0]) free(chbuf[0]);
        if (chbuf[1]) free(chbuf[1]);
        return -1;
    }

    int done = 0;
    while (done < frames_total) {
        if (stopflag && stopflag[0] && access(stopflag, F_OK) != 0) break;
        int n = frames_total - done;
        if (n > chunk_frames) n = chunk_frames;
        const unsigned char *src = pcm + (size_t)done * 2 * channels;
        for (int i = 0; i < n; i++) {
            for (int c = 0; c < channels; c++) {
                const unsigned char *q = src + (size_t)(i * channels + c) * 2;
                int16_t s = (int16_t)rd16(q);
                chbuf[c][i] = (int32_t)s;
            }
        }
        audio_params_t params;
        memset(&params, 0, sizeof(params));
        for (int c = 0; c < channels; c++) params.channel_data[c] = chbuf[c];
        params.num_channels = channels;
        params.num_samples = n;
        params.shift_bits = 0;
        if (f_write(track, &params) != 0) {
            fprintf(stderr, "batt_prompt: audio write failed at %d/%d\n", done, frames_total);
            break;
        }
        done += n;
        /* 约 90% 实时节奏写入，避免一次性灌满音频缓冲 */
        int us = (int)((long long)n * 1000000LL / rate * 90 / 100);
        if (us > 0) usleep((useconds_t)us);
    }
    usleep(500 * 1000);
    f_flush(track);
    f_stop(track);
    f_delete(track);
    dlclose(h);
    if (chbuf[0]) free(chbuf[0]);
    if (chbuf[1]) free(chbuf[1]);
    free(buf);
    return 0;
}

/* ??? libmusic_player_api ?? MP3?16kHz ??? 32kbps ????? */
typedef void *(*mp_open_fn)(void);
typedef int (*mp_handle_fn)(void *);
typedef int (*mp_set_file_fn)(void *, const char *);
typedef int (*mp_time_fn)(void *);

static int play_mp3(const char *path, const char *stopflag)
{
    if (!path || access(path, R_OK) != 0) return -1;
    if (preload_native_libs() != 0) return -1;
    void *h = dlopen("libmusic_player_api.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { fprintf(stderr, "batt_prompt: dlopen music_player api failed: %s\n", dlerror()); return -1; }
    mp_open_fn f_open = (mp_open_fn)dlsym(h, "mp_open");
    mp_set_file_fn f_set = (mp_set_file_fn)dlsym(h, "mp_set_file");
    mp_handle_fn f_play = (mp_handle_fn)dlsym(h, "mp_play");
    mp_handle_fn f_stop = (mp_handle_fn)dlsym(h, "mp_stop");
    mp_handle_fn f_close = (mp_handle_fn)dlsym(h, "mp_close");
    mp_time_fn f_cur = (mp_time_fn)dlsym(h, "mp_get_cur_time");
    if (!f_open || !f_set || !f_play || !f_stop || !f_close) {
        fprintf(stderr, "batt_prompt: music_player api symbols missing\n");
        dlclose(h);
        return -1;
    }
    void *mp = f_open();
    if (!mp) { fprintf(stderr, "batt_prompt: mp_open failed\n"); dlclose(h); return -1; }
    char url[512];
    snprintf(url, sizeof(url), "file://%s", path);
    if (f_set(mp, url) < 0 || f_play(mp) < 0) {
        fprintf(stderr, "batt_prompt: mp_set_file/mp_play failed: %s\n", path);
        f_close(mp); dlclose(h); return -1;
    }
    int prev_cur = -1, stagnant = 0;
    for (int i = 0; i < 160; i++) { /* ??? 40s */
        usleep(250 * 1000);
        if (stopflag && stopflag[0] && access(stopflag, F_OK) != 0) break;
        if (!f_cur) continue;
        int cur = f_cur(mp);
        stagnant = (cur == prev_cur) ? stagnant + 1 : 0;
        prev_cur = cur;
        if (stagnant >= 6 && (cur > 0 || i >= 12)) break;
    }
    f_stop(mp);
    f_close(mp);
    dlclose(h);
    return 0;
}

static int play_tts(int id)
{
    if (preload_native_libs() != 0) return -1;
    void *h = dlopen("libmsg_server_api.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { fprintf(stderr, "batt_prompt: dlopen msg_server api failed: %s\n", dlerror()); return -1; }
    int (*fn)(int) = (int (*)(int))dlsym(h, "sound_tts_play");
    if (!fn) { fprintf(stderr, "batt_prompt: sound_tts_play missing\n"); dlclose(h); return -1; }
    (void)fn(id);
    dlclose(h);
    return 0;
}

int main(int argc, char **argv)
{
    memset(&g_fake_app, 0, sizeof(g_fake_app));
    g_fake_app.pid = getpid();
    snprintf(g_fake_app.name, sizeof(g_fake_app.name), "batt_prompt");
    snprintf(g_fake_app.mq_name, sizeof(g_fake_app.mq_name), "/batt_prompt");
    if (argc < 2) return 2;
    if (strcmp(argv[1], "file") == 0 && argc >= 3) return play_wav(argv[2], argc >= 4 ? argv[3] : NULL) == 0 ? 0 : 1;
    if (strcmp(argv[1], "mp3") == 0 && argc >= 3) return play_mp3(argv[2], argc >= 4 ? argv[3] : NULL) == 0 ? 0 : 1;
    if (strcmp(argv[1], "tts") == 0 && argc >= 3) return play_tts(atoi(argv[2])) == 0 ? 0 : 1;
    if (strcmp(argv[1], "low") == 0) {
        if (access(LOW_MP3, R_OK) == 0 && play_mp3(LOW_MP3, NULL) == 0) return 0;
        if (access(LOW_WAV, R_OK) == 0 && play_wav(LOW_WAV, NULL) == 0) return 0;
        return play_tts(10) == 0 ? 0 : 1;
    }
    if (strcmp(argv[1], "full") == 0) {
        if (access(FULL_MP3, R_OK) == 0 && play_mp3(FULL_MP3, NULL) == 0) return 0;
        if (access(FULL_WAV, R_OK) == 0 && play_wav(FULL_WAV, NULL) == 0) return 0;
        return 1;
    }
    return 2;
}
