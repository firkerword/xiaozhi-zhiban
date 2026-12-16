#include <stdlib.h>
extern int applib_init(int argc, char **argv);
extern int applib_quit(void);
int main(int argc, char **argv) {
    applib_init(argc, argv);
    int rc = system("wget -q -O /dev/null http://127.0.0.1:8090/api/settings/open && touch /var/upgrade/menu_plugin.ok && touch /var/upgrade/menu_plugin2_clock.ok");
    (void)rc;
    applib_quit();
    return 0;
}
