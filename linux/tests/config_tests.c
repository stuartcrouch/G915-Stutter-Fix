// SPDX-License-Identifier: MIT
//
// Exercise every config setting once, including `exclude = none` clearing the
// built-in Back/Return defaults and the dynamic threshold.KEY syntax.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static bool write_file(const char *path, const char *text)
{
    FILE *file = fopen(path, "w");
    if (file == NULL) {
        return false;
    }
    fputs(text, file);
    fclose(file);
    return true;
}

int main(void)
{
    char path[] = "/tmp/g915fix-config-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        perror("mkstemp");
        return 1;
    }
    close(fd);

    const char *text =
        "# comment\n"
        "mode = release\n"
        "threshold_ms = 45.5\n"
        "match = G915 X\n"
        "device = /dev/input/event9\n"
        "exclude = none\n"
        "exclude = F1, Ctrl\n"
        "threshold.SPACE = 60\n"
        "threshold.Mouse = 33\n"
        "burst_bypass = true\n"
        "game_processes = ZZTEST_GAME, FortniteClient-Win64-Shipping\n"
        "game_mode = release\n"
        "stats_file = auto\n"
        "led_sync = false\n"
        "keyboard_only = false\n"
        "log_level = debug\n";

    if (!write_file(path, text)) {
        perror("write");
        unlink(path);
        return 1;
    }

    config cfg;
    config_init(&cfg);
    CHECK(config_load(&cfg, path, true));

    CHECK(cfg.mode == FILTER_MODE_RELEASE);
    CHECK(cfg.threshold_ms == 45.5);
    CHECK(strcmp(cfg.match, "G915 X") == 0);
    CHECK(cfg.device_count == 1);
    CHECK(strcmp(cfg.devices[0], "/dev/input/event9") == 0);
    CHECK(cfg.exclude_count == 2);
    CHECK(strcmp(cfg.excludes[0], "F1") == 0);
    CHECK(strcmp(cfg.excludes[1], "Ctrl") == 0);
    CHECK(cfg.threshold_count == 2);
    CHECK(strcmp(cfg.thresholds[0].token, "SPACE") == 0);
    CHECK(cfg.thresholds[0].ms == 60.0);
    CHECK(strcmp(cfg.thresholds[1].token, "Mouse") == 0);
    CHECK(cfg.thresholds[1].ms == 33.0);
    CHECK(cfg.burst_bypass);
    CHECK(cfg.game_process_count == 2);
    CHECK(strcmp(cfg.game_processes[0], "ZZTEST_GAME") == 0);
    CHECK(strcmp(cfg.game_processes[1], "FortniteClient-Win64-Shipping") == 0);
    CHECK(cfg.game_mode == FILTER_MODE_RELEASE);
    CHECK(strcmp(cfg.stats_file, "auto") == 0);
    CHECK(!cfg.led_sync);
    CHECK(!cfg.keyboard_only);
    CHECK(cfg.level == LOG_DEBUG);

    config_free(&cfg);

    // A missing optional file is not an error, and the built-in Back/Return
    // exclusions survive when no file is loaded.
    config_init(&cfg);
    CHECK(config_load(&cfg, "/tmp/g915fix-does-not-exist", false));
    CHECK(cfg.exclude_count == 2);
    CHECK(cfg.game_process_count == 0);
    CHECK(cfg.game_mode == FILTER_MODE_OFF);
    CHECK(strcmp(cfg.stats_file, "none") == 0);
    config_free(&cfg);

    unlink(path);

    if (failures != 0) {
        fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    printf("config_tests: all tests passed\n");
    return 0;
}
