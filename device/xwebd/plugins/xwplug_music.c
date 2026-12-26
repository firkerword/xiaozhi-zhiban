/**
 * @file xwplug_music.c
 * @brief 音乐播放器插件：TF 卡本地音乐 / 当前歌曲控制（xclock 音乐界面入口）
 *
 * 播放由 sair 的 music_player 通道完成；本插件作为可选入口出现在插件管理页。
 * 未安装或停用/卸载后，xclock 自定义桌面「音乐」入口自动隐藏。
 */
#include "xwplug_common.h"
#include <sys/stat.h>

int plug_init(void)
{
    return 0;
}

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/ping") == 0) {
        snprintf(resp, resp_size, "{\"ok\":true,\"plugin\":\"music\"}");
        return 200;
    }
    if (strcmp(req->path, "/status") == 0) {
        int tf_udisk = (access("/mnt/udisk", F_OK) == 0) ? 1 : 0;
        int tf_card = (access("/mnt/card", F_OK) == 0) ? 1 : 0;
        int sair = (access("/var/upgrade/sair", X_OK) == 0) ? 1 : 0;
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"plugin\":\"music\",\"enabled\":1,\"sair\":%d,"
                 "\"tf_udisk\":%d,\"tf_card\":%d}",
                 sair, tf_udisk, tf_card);
        return 200;
    }
    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("music")
