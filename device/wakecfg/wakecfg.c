/*
 * wakecfg - 安全读写设备配置分区的唤醒词配置
 * 仅调用平台自带的 libapconfig.so：get_config / set_config / sync_config
 * 不修改 sair 本体。
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern int get_config(const char *key, char *value, int value_size);
extern int set_config(const char *key, const char *value, int value_size);
extern int sync_config(void);

static int show_one(const char *key)
{
    char buf[256];
    memset(buf, 0, sizeof(buf));
    int ret = get_config(key, buf, sizeof(buf) - 1);
    printf("%s = [%s] (ret=%d)\n", key, buf, ret);
    return ret;
}

static int set_key(const char *key, const char *val)
{
    int r = set_config(key, val, (int)strlen(val));
    printf("set %s ret=%d\n", key, r);
    return r;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "show") == 0) {
        show_one("MAIN_WAKE_WORD");
        show_one("MAIN_WAKE_THRESH");
        show_one("CUSTOM_WAKE_WORD");
        show_one("CUSTOM_WAKE_THRESH");
        return 0;
    }
    if (strcmp(argv[1], "get") == 0 && argc >= 3) {
        show_one(argv[2]);
        return 0;
    }
    if (strcmp(argv[1], "set") == 0 && argc >= 4) {
        const char *word = argv[2];
        const char *thresh = argv[3];
        if (!word[0] || strlen(word) >= 64 || strlen(thresh) >= 16) {
            fprintf(stderr, "invalid length: word<64, thresh<16\n");
            return 2;
        }
        int r1 = set_key("MAIN_WAKE_WORD", word);
        int r2 = set_key("MAIN_WAKE_THRESH", thresh);
        int r3 = sync_config();
        printf("sync_config ret=%d\n", r3);
        show_one("MAIN_WAKE_WORD");
        show_one("MAIN_WAKE_THRESH");
        return (r1 >= 0 && r2 >= 0 && r3 >= 0) ? 0 : 1;
    }
    if (strcmp(argv[1], "setcustom") == 0 && argc >= 4) {
        const char *word = argv[2];
        const char *thresh = argv[3];
        if (strlen(word) >= 128 || strlen(thresh) >= 64) {
            fprintf(stderr, "invalid length\n");
            return 2;
        }
        int r1 = set_key("CUSTOM_WAKE_WORD", word);
        int r2 = set_key("CUSTOM_WAKE_THRESH", thresh);
        int r3 = sync_config();
        printf("sync_config ret=%d\n", r3);
        show_one("CUSTOM_WAKE_WORD");
        show_one("CUSTOM_WAKE_THRESH");
        return (r1 >= 0 && r2 >= 0 && r3 >= 0) ? 0 : 1;
    }
    if (strcmp(argv[1], "setkey") == 0 && argc >= 4) {
        int r1 = set_key(argv[2], argv[3]);
        int r2 = sync_config();
        printf("sync_config ret=%d\n", r2);
        show_one(argv[2]);
        return (r1 >= 0 && r2 >= 0) ? 0 : 1;
    }
    fprintf(stderr, "Usage:\n  %s show\n  %s get <key>\n  %s set \"<main_words>\" \"<thresholds>\"\n  %s setcustom \"<custom_words>\" \"<thresholds>\"\n  %s setkey <key> <value>\n", argv[0], argv[0], argv[0], argv[0], argv[0]);
    return 2;
}
