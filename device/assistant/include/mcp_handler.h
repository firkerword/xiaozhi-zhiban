#ifndef MCP_HANDLER_H
#define MCP_HANDLER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef int (*mcp_send_json_cb_t)(const char *json, size_t len, void *user_data);

typedef struct {
    void *lib_handle;

    int (*sound_set_sys_volume)(int volume);
    int (*sound_get_sys_volume)(void);
    int (*sound_set_sys_mute)(int mute);
    int (*sound_is_sys_mute)(void);
    int (*power_get_charge_status)(int *out);
    int (*power_get_battery_cap)(void);
    int (*power_get_battery_voltage)(void);
    void (*sound_tts_play)(int index);

    mcp_send_json_cb_t send_json;
    void *user_data;
} mcp_handler_t;

int mcp_handler_init(mcp_handler_t *mcp);
void mcp_handler_destroy(mcp_handler_t *mcp);
void mcp_handler_set_send_cb(mcp_handler_t *mcp, mcp_send_json_cb_t send_cb, void *user_data);
void mcp_handler_process_message(mcp_handler_t *mcp, const char *json, size_t len);
int mcp_handler_try_voice_command(mcp_handler_t *mcp, const char *word);

/* 系统音量(0-40): 直接走原生 sound 库并持久化到 /var/upgrade/clock/volume.conf */
int sys_volume_get(mcp_handler_t *mcp);
int sys_volume_set_level(mcp_handler_t *mcp, int level);
int sys_volume_set_percent(mcp_handler_t *mcp, int percent);
void sys_volume_restore_saved(mcp_handler_t *mcp);
void sys_volume_sync_tick(mcp_handler_t *mcp);

/* 取消语音点歌的后台下载(唤醒/停止/关机时调用)，避免过时下载完成后突然起播 */
void mcp_music_cancel_pending_download(void);

#endif
