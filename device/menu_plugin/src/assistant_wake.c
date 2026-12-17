#include "xclock_common.h"

extern int applib_init(int argc, char **argv);
extern int applib_quit(void);

int main(int argc, char **argv)
{
    applib_init(argc, argv);
    xc_touch_once("/tmp/xiaozhi_wakeup_trigger");
    xc_touch_once("/var/upgrade/menu_plugin.ok");
    xc_touch_once("/var/upgrade/menu_plugin2_assistant.ok");
    applib_quit();
    return 0;
}
