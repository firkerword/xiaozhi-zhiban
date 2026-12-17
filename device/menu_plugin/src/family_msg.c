#include <stdlib.h>
#include <unistd.h>
extern int applib_init(int argc, char **argv);
extern int applib_quit(void);
int main(int argc, char **argv) {
    applib_init(argc, argv);
    int rc = system("wget -q -O /dev/null http://127.0.0.1:8090/api/chat/open || wget -q -O /dev/null http://127.0.0.1:8090/api/message/open");
    (void)rc;
    system("touch /var/upgrade/menu_plugin.ok");
    applib_quit();
    return 0;
}
