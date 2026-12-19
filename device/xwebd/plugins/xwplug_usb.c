/**
 * @file xwplug_usb.c
 * @brief USB 模式插件（《09 方案》B3）
 *
 * 端点(经 /api/plugin/usb/<sub> 或旧路径改写访问):
 *   GET  /mode  -> 当前 USB 模式(functions/enable/lun0) 与存储卡状态
 *   POST /mode  -> 触发 hotplug 重检测(设备重新弹模式选择)
 *   PUT  /lun   -> {"enable":0|1} 向电脑暴露/取消存储卡(仅支持 mass_storage 节点的固件)
 *
 * 纯 sysfs 读写, 无持久化依赖。
 */

#include "xwplug_common.h"
#include <fcntl.h>

#define USB_SYS_BASE "/sys/class/android_usb/android0"
#define USB_LUN_FILE USB_SYS_BASE "/f_mass_storage/lun0/file"

static int read_node(const char *path, char *buf, int buf_size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = read(fd, buf, buf_size - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    return 0;
}

static int write_node(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return (n == (ssize_t)strlen(val)) ? 0 : -1;
}

int plug_handle(const xwplug_req_t *req, char *resp, int resp_size)
{
    if (strcmp(req->path, "/mode") == 0 && strcmp(req->method, "GET") == 0) {
        char functions[64] = "";
        char enable[8] = "";
        char lun0[128] = "";
        read_node(USB_SYS_BASE "/functions", functions, sizeof(functions));
        read_node(USB_SYS_BASE "/enable", enable, sizeof(enable));
        read_node(USB_LUN_FILE, lun0, sizeof(lun0));
        int lun_supported = (access(USB_LUN_FILE, F_OK) == 0);
        int lun_enabled = (lun0[0] != '\0');

        const char *mode = "disabled";
        if (enable[0] == '1') {
            if (strstr(functions, "mass_storage") && strstr(functions, "adb"))
                mode = "mass_adb";
            else if (strstr(functions, "mass_storage"))
                mode = "charge";
            else if (strstr(functions, "adb"))
                mode = "adb";
        }
        snprintf(resp, resp_size,
                 "{\"mode\":\"%s\",\"functions\":\"%s\",\"enabled\":%s,\"lun0\":\"%s\","
                 "\"lun_supported\":%s,\"lun_enabled\":%s}",
                 mode, functions, enable[0] == '1' ? "true" : "false", lun0,
                 lun_supported ? "true" : "false", lun_enabled ? "true" : "false");
        return 200;
    }

    if (strcmp(req->path, "/mode") == 0 && strcmp(req->method, "POST") == 0) {
        snprintf(resp, resp_size, "{\"ok\":true}");
        int fd = open("/sys/monitor/usb_port/config/run", O_WRONLY);
        if (fd >= 0) {
            write(fd, "1", 1);
            close(fd);
        }
        return 200;
    }

    if (strcmp(req->path, "/lun") == 0 && strcmp(req->method, "PUT") == 0) {
        int enable = xwplug_json_int(req->body, "enable", -1);
        if (enable != 0 && enable != 1) {
            snprintf(resp, resp_size, "{\"error\":\"Missing enable field\"}");
            return 400;
        }
        if (access(USB_LUN_FILE, F_OK) != 0) {
            snprintf(resp, resp_size, "{\"error\":\"storage switch not supported\"}");
            return 400;
        }
        const char *val = enable ? "/dev/mmcblk0p1\n" : "\n";
        if (write_node(USB_LUN_FILE, val) != 0) {
            snprintf(resp, resp_size, "{\"error\":\"sysfs write fail\"}");
            return 500;
        }
        snprintf(resp, resp_size, "{\"ok\":true,\"lun_enabled\":%s}", enable ? "true" : "false");
        return 200;
    }

    snprintf(resp, resp_size, "{\"error\":\"not found\",\"path\":\"%s\"}", req->path);
    return 404;
}

XWPLUG_MAIN("usb")
