#include "xclock_common.h"

extern int applib_init(int argc, char **argv);
extern int applib_quit(void);

int main(int argc, char **argv)
{
    applib_init(argc, argv);
    if (xc_api_get("/api/style/next") == 0) {
        xc_touch_once("/var/upgrade/menu_plugin.ok");
        xc_touch_once("/var/upgrade/menu_plugin3_style.ok");
    }
    applib_quit();
    return 0;
}
