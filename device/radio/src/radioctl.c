/*
 * radioctl.c - ??????????
 *
 * ???? libsmart_player_api.so ?? smart_player ????????
 *   radioctl play <live://http://...>   ?? olmedia ???????
 *   radioctl pause / stop               ?? / ??????
 *   radioctl status                     ?? "mode status volume"
 *
 * ????????????????? xclock ??????????
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int splayer_set_mode(int mode);
extern int splayer_set_file(const char *url);
extern int splayer_play(void);
extern int splayer_pause(void);
extern int splayer_stop(void);
extern int splayer_get_status(void *buf);

#define SPLAYER_MODE_OLMEDIA 8

static int read_status(int *mode, int *status, int *volume)
{
    unsigned char buf[0x80];
    memset(buf, 0, sizeof(buf));
    int r = splayer_get_status(buf);
    if (r < 0)
        return r;
    if (mode) memcpy(mode, buf + 0, sizeof(int));
    if (status) memcpy(status, buf + 4, sizeof(int));
    if (volume) memcpy(volume, buf + 20, sizeof(int));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: radioctl play <url> | pause | stop | status\n");
        return 2;
    }

    if (strcmp(argv[1], "play") == 0) {
        if (argc < 3 || !argv[2][0])
            return 2;
        int mode = -1;
        if (read_status(&mode, NULL, NULL) == 0 && mode != SPLAYER_MODE_OLMEDIA) {
            if (splayer_set_mode(SPLAYER_MODE_OLMEDIA) < 0)
                return 10;
            usleep(150000);
        }
        if (splayer_set_file(argv[2]) < 0)
            return 11;
        usleep(30000);
        if (splayer_play() < 0)
            return 12;
        return 0;
    }

    if (strcmp(argv[1], "pause") == 0) {
        return splayer_pause() < 0 ? 1 : 0;
    }

    if (strcmp(argv[1], "stop") == 0) {
        return splayer_stop() < 0 ? 1 : 0;
    }

    if (strcmp(argv[1], "status") == 0) {
        int mode = -1, status = -1, volume = -1;
        if (read_status(&mode, &status, &volume) < 0) {
            printf("-1 -1 -1\n");
            return 1;
        }
        printf("%d %d %d\n", mode, status, volume);
        return 0;
    }

    return 2;
}
