/**
 * @file xwplug_radio.c
 * @brief 收音机插件：网络电台功能开关与状态展示
 *
 * 实际播放控制由 xclock 收音机界面调用 /var/upgrade/radioctl 完成；
 * 本插件作为独立插件出现在插件管理页，可启用/停用；
 * 停用或卸载后，自定义桌面「收音机」入口自动隐藏。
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
        snprintf(resp, resp_size, "{\"ok\":true,\"plugin\":\"radio\"}");
        return 200;
    }
    if (strcmp(req->path, "/status") == 0) {
        int helper = (access("/var/upgrade/radioctl", X_OK) == 0) ? 1 : 0;
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"plugin\":\"radio\",\"enabled\":1,\"helper\":%d,\"stations\":116}",
                 helper);
        return 200;
    }
    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("radio")
