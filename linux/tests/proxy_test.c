// SPDX-License-Identifier: MIT
//
// End-to-end test with two virtual devices, no physical keyboard involved:
// a "source" keyboard stands in for the G915, the daemon grabs it and creates
// its own virtual clone, and this program reads that clone. The clone is
// grabbed by the test before any events are injected, so the test can never
// type into the running desktop.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TEST_NAME "ZZTEST_KEYBOARD"
#define TEST_PHYS "uinput/zztest-keyboard"
#define OTHER_NAME "ZZTEST_OTHER"
#define OTHER_PHYS "uinput/zztest-other"

static int failures;
static bool proxy_writable;

static void fail(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fprintf(stderr, "FAIL: ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    failures++;
}

#define CHECK(condition, ...)                                                  \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fail(__VA_ARGS__);                                                 \
        }                                                                      \
    } while (0)

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_ms(int milliseconds)
{
    struct timespec ts;
    ts.tv_sec = milliseconds / 1000;
    ts.tv_nsec = (long)(milliseconds % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

static bool read_name(int fd, char *name, size_t name_len, char *phys, size_t phys_len)
{
    memset(name, 0, name_len);
    memset(phys, 0, phys_len);
    if (ioctl(fd, EVIOCGNAME(name_len - 1), name) < 0) {
        return false;
    }
    (void)ioctl(fd, EVIOCGPHYS(phys_len - 1), phys);
    return true;
}

static int find_event_node(const char *sysname, char *path, size_t path_len)
{
    char directory[PATH_MAX];
    snprintf(directory, sizeof(directory), "/sys/devices/virtual/input/%s", sysname);

    for (int attempt = 0; attempt < 250; attempt++) {
        DIR *dir = opendir(directory);
        if (dir != NULL) {
            struct dirent *entry;
            while ((entry = readdir(dir)) != NULL) {
                if (strncmp(entry->d_name, "event", 5) != 0) {
                    continue;
                }
                snprintf(path, path_len, "/dev/input/%s", entry->d_name);
                int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
                if (fd < 0) {
                    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                }
                if (fd >= 0) {
                    closedir(dir);
                    return fd;
                }
            }
            closedir(dir);
        }
        sleep_ms(20);
    }
    return -1;
}

static int create_source_keyboard(const char *name, const char *phys,
                                  char *event_path, size_t event_path_len,
                                  int *uinput_fd)
{
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "create_source(%s): open /dev/uinput: %s\n", name,
                strerror(errno));
        return -1;
    }

    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_MSC) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_LED) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_REP) < 0 ||
        ioctl(fd, UI_SET_MSCBIT, MSC_SCAN) < 0) {
        fprintf(stderr, "create_source(%s): capability ioctl: %s\n", name,
                strerror(errno));
        close(fd);
        return -1;
    }

    for (unsigned int code = 1; code <= KEY_MAX; code++) {
        (void)ioctl(fd, UI_SET_KEYBIT, code);
    }
    for (unsigned int code = 0; code <= LED_MAX; code++) {
        (void)ioctl(fd, UI_SET_LEDBIT, code);
    }

    (void)ioctl(fd, UI_SET_PHYS, phys);

    struct uinput_setup setup;
    memset(&setup, 0, sizeof(setup));
    setup.id.bustype = BUS_USB;
    setup.id.vendor = 0x046d;
    setup.id.product = 0xc356;
    setup.id.version = 0x0111;
    snprintf(setup.name, sizeof(setup.name), "%s", name);

    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0) {
        fprintf(stderr, "create_source(%s): UI_DEV_SETUP: %s\n", name, strerror(errno));
        close(fd);
        return -1;
    }
    if (ioctl(fd, UI_DEV_CREATE) < 0) {
        fprintf(stderr, "create_source(%s): UI_DEV_CREATE: %s\n", name, strerror(errno));
        close(fd);
        return -1;
    }

    char sysname[64];
    memset(sysname, 0, sizeof(sysname));
    if (ioctl(fd, UI_GET_SYSNAME(sizeof(sysname)), sysname) < 0) {
        fprintf(stderr, "create_source(%s): UI_GET_SYSNAME: %s\n", name, strerror(errno));
        (void)ioctl(fd, UI_DEV_DESTROY);
        close(fd);
        return -1;
    }

    int event_fd = find_event_node(sysname, event_path, event_path_len);
    if (event_fd < 0) {
        fprintf(stderr, "create_source(%s): cannot open %s's event node: %s\n", name,
                sysname, strerror(errno));
        (void)ioctl(fd, UI_DEV_DESTROY);
        close(fd);
        return -1;
    }

    *uinput_fd = fd;
    return event_fd;
}

static bool emit_event(int uinput_fd, uint16_t type, uint16_t code, int32_t value)
{
    struct input_event event;
    memset(&event, 0, sizeof(event));
    event.type = type;
    event.code = code;
    event.value = value;
    return write(uinput_fd, &event, sizeof(event)) == (ssize_t)sizeof(event);
}

static bool emit_key(int uinput_fd, uint16_t code, int value)
{
    if (!emit_event(uinput_fd, EV_MSC, MSC_SCAN, code)) {
        return false;
    }
    if (!emit_event(uinput_fd, EV_KEY, code, value)) {
        return false;
    }
    return emit_event(uinput_fd, EV_SYN, SYN_REPORT, 0);
}

typedef struct {
    int key_count;
    int msc_count;
    int other_count;
    uint64_t key_time[64];
    int key_code[64];
    int key_value[64];
} capture;

static void capture_reset(capture *cap)
{
    memset(cap, 0, sizeof(*cap));
}

static void capture_add_key(capture *cap, int code, int value, uint64_t when)
{
    if (cap->key_count < 64) {
        cap->key_time[cap->key_count] = when;
        cap->key_code[cap->key_count] = code;
        cap->key_value[cap->key_count] = value;
        cap->key_count++;
    }
}

// Read the proxy for duration_ms. Poll timeouts are short so the recorded
// receive time is close to the actual arrival (the release-mode timing check
// depends on that).
static void drain(int fd, int duration_ms, capture *cap)
{
    uint64_t deadline = now_ns() + (uint64_t)duration_ms * 1000000ULL;

    while (now_ns() < deadline) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int ready = poll(&pfd, 1, 5);
        if (ready <= 0) {
            continue;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return;
        }

        struct input_event events[64];
        for (;;) {
            ssize_t bytes = read(fd, events, sizeof(events));
            if (bytes < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (bytes == 0) {
                break;
            }
            size_t count = (size_t)bytes / sizeof(events[0]);
            uint64_t when = now_ns();
            for (size_t i = 0; i < count; i++) {
                if (events[i].type == EV_KEY) {
                    capture_add_key(cap, events[i].code, events[i].value, when);
                } else if (events[i].type == EV_MSC && events[i].code == MSC_SCAN) {
                    cap->msc_count++;
                } else if (events[i].type != EV_SYN) {
                    cap->other_count++;
                }
            }
        }
    }
}

static int scan_for_proxy(const char *name, char *path_out, size_t path_len)
{
    DIR *dir = opendir("/dev/input");
    if (dir == NULL) {
        return -1;
    }

    int found = -1;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }

        char path[PATH_MAX];
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);

        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        bool writable = true;
        if (fd < 0) {
            fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            writable = false;
        }
        if (fd < 0) {
            continue;
        }

        char device_name[256];
        char device_phys[256];
        if (read_name(fd, device_name, sizeof(device_name), device_phys,
                      sizeof(device_phys)) &&
            strcmp(device_name, name) == 0 &&
            strncmp(device_phys, "g915fix/", 8) == 0) {
            // Grab the clone before returning it. Everything the daemon
            // forwards (including real keystrokes, if this test ever used a
            // physical device) now goes only to this test process, never to
            // the desktop or the console.
            if (ioctl(fd, EVIOCGRAB, 1) == 0) {
                snprintf(path_out, path_len, "%s", path);
                proxy_writable = writable;
                found = fd;
                break;
            }
        }
        close(fd);
    }

    closedir(dir);
    return found;
}

static int wait_for_proxy(const char *name, char *path_out, size_t path_len,
                          int timeout_ms)
{
    uint64_t deadline = now_ns() + (uint64_t)timeout_ms * 1000000ULL;
    while (now_ns() < deadline) {
        int fd = scan_for_proxy(name, path_out, path_len);
        if (fd >= 0) {
            return fd;
        }
        sleep_ms(25);
    }
    return -1;
}

static bool wait_for_proxy_gone(const char *path, int timeout_ms)
{
    uint64_t deadline = now_ns() + (uint64_t)timeout_ms * 1000000ULL;
    while (now_ns() < deadline) {
        if (access(path, F_OK) != 0) {
            return true;
        }
        sleep_ms(25);
    }
    return false;
}

static pid_t start_daemon(const char *binary, const char *mode, const char *log_path,
                          const char *selector_flag, const char *selector,
                          const char *stats_path)
{
    pid_t pid = fork();
    if (pid != 0) {
        return pid;
    }

    int log = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (log >= 0) {
        dup2(log, STDOUT_FILENO);
        dup2(log, STDERR_FILENO);
        close(log);
    }

    execl(binary, binary, "--config", "/dev/null", selector_flag, selector,
          "--stats-file", stats_path, "--mode", mode, "--threshold", "50",
          "--debug", (char *)NULL);
    _exit(127);
}

static pid_t start_daemon_game(const char *binary, const char *device,
                               const char *log_path, const char *stats_path,
                               const char *game_process, const char *game_mode)
{
    pid_t pid = fork();
    if (pid != 0) {
        return pid;
    }

    int log = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (log >= 0) {
        dup2(log, STDOUT_FILENO);
        dup2(log, STDERR_FILENO);
        close(log);
    }

    execl(binary, binary, "--config", "/dev/null", "--device", device,
          "--stats-file", stats_path, "--mode", "repress", "--threshold", "50",
          "--game-process", game_process, "--game-mode", game_mode, "--debug",
          (char *)NULL);
    _exit(127);
}

static int stop_daemon(pid_t pid)
{
    if (pid <= 0) {
        return -1;
    }

    kill(pid, SIGTERM);
    for (int attempt = 0; attempt < 200; attempt++) {
        int status = 0;
        pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            return status;
        }
        sleep_ms(10);
    }

    kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    return status;
}

static bool read_stats_file(const char *path, char *out, size_t out_len)
{
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return false;
    }
    size_t count = fread(out, 1, out_len - 1, file);
    fclose(file);
    out[count] = '\0';
    return count > 0;
}

static long json_int(const char *json, const char *key)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\":", key);
    const char *found = strstr(json, pattern);
    if (found == NULL) {
        return -1;
    }
    return strtol(found + strlen(pattern), NULL, 10);
}

static bool wait_for_stats(const char *path, const char *key, long expected,
                           char *out, size_t out_len)
{
    for (int attempt = 0; attempt < 50; attempt++) {
        if (read_stats_file(path, out, out_len) && json_int(out, key) == expected) {
            return true;
        }
        sleep_ms(25);
    }
    return false;
}

static void print_log(const char *path)
{
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return;
    }
    fprintf(stderr, "---- daemon log (%s) ----\n", path);
    char line[512];
    while (fgets(line, sizeof(line), file) != NULL) {
        fputs(line, stderr);
    }
    fprintf(stderr, "---- end log ----\n");
    fclose(file);
}

static void dump_capture(const char *label, const capture *cap)
{
    fprintf(stderr, "%s: %d key event(s), %d scan code(s):", label, cap->key_count,
            cap->msc_count);
    for (int i = 0; i < cap->key_count; i++) {
        fprintf(stderr, " %s%c", cap->key_value[i] ? "down" : "up",
                i + 1 == cap->key_count ? '\n' : ',');
    }
    if (cap->key_count == 0) {
        fprintf(stderr, " (none)\n");
    }
}

int main(int argc, char **argv)
{
    const char *binary = argc > 1 ? argv[1] : "build/g915fix";
    const char *log_path = "build/proxy_test.log";

    int probe = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (probe < 0) {
        printf("proxy_test: SKIP (/dev/uinput not accessible: %s)\n", strerror(errno));
        return 0;
    }
    close(probe);

    if (access(binary, X_OK) != 0) {
        fprintf(stderr, "proxy_test: cannot execute %s: %s\n", binary, strerror(errno));
        return 1;
    }

    char source_event_path[PATH_MAX] = "";
    char other_event_path[PATH_MAX] = "";
    int source_uinput = -1;
    int source_event = -1;
    int other_uinput = -1;
    int other_event = -1;
    char proxy_path[PATH_MAX] = "";
    char repress_stats[PATH_MAX] = "";
    char release_stats[PATH_MAX] = "";
    char match_stats[PATH_MAX] = "";
    char game_stats[PATH_MAX] = "";
    int proxy_fd = -1;
    pid_t daemon_pid = -1;
    pid_t game_pid = -1;
    int result = 1;
    int status = 0;
    bool skipped = false;

    snprintf(repress_stats, sizeof(repress_stats),
             "/tmp/g915fix-proxy-%d-repress.json", (int)getpid());
    snprintf(release_stats, sizeof(release_stats),
             "/tmp/g915fix-proxy-%d-release.json", (int)getpid());
    snprintf(match_stats, sizeof(match_stats),
             "/tmp/g915fix-proxy-%d-match.json", (int)getpid());
    snprintf(game_stats, sizeof(game_stats),
             "/tmp/g915fix-proxy-%d-game.json", (int)getpid());
    unlink(repress_stats);
    unlink(release_stats);
    unlink(match_stats);
    unlink(game_stats);

    source_event = create_source_keyboard(TEST_NAME, TEST_PHYS, source_event_path,
                                          sizeof(source_event_path), &source_uinput);
    other_event = create_source_keyboard(OTHER_NAME, OTHER_PHYS, other_event_path,
                                         sizeof(other_event_path), &other_uinput);
    if (source_event < 0 || other_event < 0) {
        printf("proxy_test: SKIP (cannot open the test keyboards' event nodes: %s)\n",
               strerror(errno));
        printf("proxy_test: run as root or from a user in the input group for the "
               "full integration test\n");
        skipped = true;
        result = 0;
        goto cleanup;
    }
    printf("proxy_test: sources %s and %s, daemon %s\n", source_event_path,
           other_event_path, binary);

    /* ---------------------------------------------------------- repress -- */
    daemon_pid = start_daemon(binary, "repress", log_path, "--device", source_event_path,
                              repress_stats);
    if (daemon_pid < 0) {
        fail("fork failed");
        goto cleanup;
    }

    proxy_fd = wait_for_proxy(TEST_NAME, proxy_path, sizeof(proxy_path), 4000);
    if (proxy_fd < 0) {
        fail("the repress daemon never created its virtual keyboard");
        print_log(log_path);
        goto cleanup;
    }
    printf("proxy_test: repress proxy %s\n", proxy_path);

    capture cap;
    capture_reset(&cap);
    drain(proxy_fd, 100, &cap); // settle

    // One physical tap with a 4 ms bounce: one down/up pair gets through, the
    // phantom second pair is dropped.
    capture_reset(&cap);
    CHECK(emit_key(source_uinput, KEY_SPACE, 1), "could not emit down");
    sleep_ms(4);
    CHECK(emit_key(source_uinput, KEY_SPACE, 0), "could not emit up");
    sleep_ms(4);
    CHECK(emit_key(source_uinput, KEY_SPACE, 1), "could not emit bounce down");
    sleep_ms(60);
    CHECK(emit_key(source_uinput, KEY_SPACE, 0), "could not emit bounce up");
    drain(proxy_fd, 400, &cap);

    dump_capture("repress chatter", &cap);
    CHECK(cap.key_count == 2, "repress chatter: expected 2 key events, got %d",
          cap.key_count);
    if (cap.key_count == 2) {
        CHECK(cap.key_code[0] == KEY_SPACE && cap.key_value[0] == 1,
              "repress chatter: first event should be SPACE down");
        CHECK(cap.key_code[1] == KEY_SPACE && cap.key_value[1] == 0,
              "repress chatter: second event should be SPACE up");
    }
    CHECK(cap.msc_count == cap.key_count,
          "repress chatter: %d scan codes for %d key events", cap.msc_count,
          cap.key_count);

    // The live stats file must count the single phantom re-press, not both
    // halves of the bounce pair.
    char stats_json[16384];
    CHECK(wait_for_stats(repress_stats, "total", 1, stats_json, sizeof(stats_json)),
          "the live stats file never reported the chatter event");
    if (read_stats_file(repress_stats, stats_json, sizeof(stats_json))) {
        CHECK(json_int(stats_json, "SPACE") == 1,
              "live stats: expected SPACE=1, got %ld", json_int(stats_json, "SPACE"));
    }

    // A deliberate slow tap must pass untouched.
    capture_reset(&cap);
    emit_key(source_uinput, KEY_A, 1);
    sleep_ms(80);
    emit_key(source_uinput, KEY_A, 0);
    drain(proxy_fd, 300, &cap);
    dump_capture("repress clean tap", &cap);
    CHECK(cap.key_count == 2, "repress clean tap: expected 2 key events, got %d",
          cap.key_count);

    // CapsLock is excluded even at a 4 ms bounce.
    capture_reset(&cap);
    emit_key(source_uinput, KEY_CAPSLOCK, 1);
    sleep_ms(4);
    emit_key(source_uinput, KEY_CAPSLOCK, 0);
    sleep_ms(4);
    emit_key(source_uinput, KEY_CAPSLOCK, 1);
    sleep_ms(60);
    emit_key(source_uinput, KEY_CAPSLOCK, 0);
    drain(proxy_fd, 300, &cap);
    dump_capture("capslock bounce", &cap);
    CHECK(cap.key_count == 4, "capslock must never be filtered (got %d events)",
          cap.key_count);

    // LED mirroring: the compositor sets the clone's CapsLock LED, the daemon
    // should copy it to the physical device within one 200 ms poll. LED state
    // is set by writing EV_LED output events to the event node (there is no
    // EVIOCSLED ioctl in the kernel UAPI).
    struct input_event led_event;
    memset(&led_event, 0, sizeof(led_event));
    led_event.type = EV_LED;
    led_event.code = LED_CAPSL;
    led_event.value = 1;
    bool led_written =
        write(proxy_fd, &led_event, sizeof(led_event)) == (ssize_t)sizeof(led_event);
    memset(&led_event, 0, sizeof(led_event));
    led_event.type = EV_SYN;
    led_event.code = SYN_REPORT;
    led_written = led_written &&
                  write(proxy_fd, &led_event, sizeof(led_event)) ==
                      (ssize_t)sizeof(led_event);

    if (!proxy_writable) {
        printf("proxy_test: SKIP LED check (proxy opened read-only)\n");
    } else if (led_written) {
        sleep_ms(500);
        unsigned long mirrored = 0;
        if (ioctl(source_event, EVIOCGLED(sizeof(mirrored)), &mirrored) >= 0) {
            CHECK((mirrored & (1UL << LED_CAPSL)) != 0,
                  "the CapsLock LED was not mirrored to the physical device");
        } else {
            fail("EVIOCGLED on the source failed: %s", strerror(errno));
        }
        memset(&led_event, 0, sizeof(led_event));
        led_event.type = EV_LED;
        led_event.code = LED_CAPSL;
        led_event.value = 0;
        (void)write(proxy_fd, &led_event, sizeof(led_event));
    } else {
        fail("could not set the proxy's LED state: %s", strerror(errno));
    }

    status = stop_daemon(daemon_pid);
    daemon_pid = -1;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "repress daemon did not exit cleanly (status 0x%x)", status);
    close(proxy_fd);
    proxy_fd = -1;

    if (!wait_for_proxy_gone(proxy_path, 2000)) {
        fail("the repress virtual keyboard did not disappear after shutdown");
        print_log(log_path);
        goto cleanup;
    }

    /* ---------------------------------------------------------- release -- */
    daemon_pid = start_daemon(binary, "release", log_path, "--device", source_event_path,
                              release_stats);
    if (daemon_pid < 0) {
        fail("fork failed");
        goto cleanup;
    }

    proxy_fd = wait_for_proxy(TEST_NAME, proxy_path, sizeof(proxy_path), 4000);
    if (proxy_fd < 0) {
        fail("the release daemon never created its virtual keyboard");
        print_log(log_path);
        goto cleanup;
    }
    printf("proxy_test: release proxy %s\n", proxy_path);

    capture_reset(&cap);
    drain(proxy_fd, 100, &cap);

    // A quick tap in release mode: the down passes immediately and the up is
    // withheld for the full threshold.
    capture_reset(&cap);
    emit_key(source_uinput, KEY_SPACE, 1);
    sleep_ms(4);
    uint64_t up_sent = now_ns();
    emit_key(source_uinput, KEY_SPACE, 0);
    drain(proxy_fd, 400, &cap);

    dump_capture("release quick tap", &cap);
    CHECK(cap.key_count == 2, "release quick tap: expected 2 key events, got %d",
          cap.key_count);
    if (cap.key_count == 2) {
        CHECK(cap.key_value[0] == 1 && cap.key_value[1] == 0,
              "release quick tap: expected down then up");
        uint64_t delayed = cap.key_time[1] - up_sent;
        CHECK(delayed >= 30ULL * 1000000ULL,
              "release quick tap: the up was only delayed %.1f ms",
              (double)delayed / 1000000.0);
        printf("proxy_test: quick-tap release delayed %.1f ms\n",
               (double)delayed / 1000000.0);
    }

    // A bounce while the key is held: the first up is cancelled, the bounce
    // down is swallowed, and the key stays held until the real release.
    capture_reset(&cap);
    emit_key(source_uinput, KEY_A, 1);
    sleep_ms(4);
    emit_key(source_uinput, KEY_A, 0);
    sleep_ms(4);
    emit_key(source_uinput, KEY_A, 1);
    sleep_ms(60);
    up_sent = now_ns();
    emit_key(source_uinput, KEY_A, 0);
    drain(proxy_fd, 400, &cap);

    dump_capture("release bounce", &cap);
    CHECK(cap.key_count == 2, "release bounce: expected 2 key events, got %d",
          cap.key_count);
    if (cap.key_count == 2) {
        CHECK(cap.key_value[0] == 1 && cap.key_value[1] == 0,
              "release bounce: expected one down and one up");
        uint64_t delayed = cap.key_time[1] - up_sent;
        CHECK(delayed >= 30ULL * 1000000ULL,
              "release bounce: the final up was only delayed %.1f ms",
              (double)delayed / 1000000.0);
    }

    CHECK(wait_for_stats(release_stats, "total", 1, stats_json, sizeof(stats_json)),
          "the release daemon's live stats file never reported the held event");
    if (read_stats_file(release_stats, stats_json, sizeof(stats_json))) {
        CHECK(json_int(stats_json, "A") == 1,
              "release live stats: expected A=1, got %ld", json_int(stats_json, "A"));
    }

    status = stop_daemon(daemon_pid);
    daemon_pid = -1;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "release daemon did not exit cleanly (status 0x%x)", status);
    close(proxy_fd);
    proxy_fd = -1;

    if (!wait_for_proxy_gone(proxy_path, 2000)) {
        fail("the release virtual keyboard did not disappear after shutdown");
        print_log(log_path);
        goto cleanup;
    }

    /* --------------------------------------------------- name selection -- */
    // No --device here: the daemon must attach only the keyboard whose name
    // matches, leaving the second (non-matching) keyboard alone. This is the
    // regression test for a scan that grabbed every keyboard on the machine.
    daemon_pid = start_daemon(binary, "repress", log_path, "--match", TEST_NAME,
                              match_stats);
    if (daemon_pid < 0) {
        fail("fork failed");
        goto cleanup;
    }

    proxy_fd = wait_for_proxy(TEST_NAME, proxy_path, sizeof(proxy_path), 4000);
    if (proxy_fd < 0) {
        fail("the name-matching daemon never created its virtual keyboard");
        print_log(log_path);
        goto cleanup;
    }
    printf("proxy_test: name-matched proxy %s\n", proxy_path);

    errno = 0;
    int matching_grab = ioctl(source_event, EVIOCGRAB, 1);
    CHECK(matching_grab < 0 && errno == EBUSY,
          "the matching keyboard was not grabbed by the daemon (result %d, errno %d)",
          matching_grab, errno);
    if (matching_grab == 0) {
        (void)ioctl(source_event, EVIOCGRAB, 0);
    }

    errno = 0;
    int other_grab = ioctl(other_event, EVIOCGRAB, 1);
    CHECK(other_grab == 0,
          "the non-matching keyboard %s was grabbed too (errno %d)", OTHER_NAME,
          errno);
    if (other_grab == 0) {
        (void)ioctl(other_event, EVIOCGRAB, 0);
    }

    status = stop_daemon(daemon_pid);
    daemon_pid = -1;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "name-matching daemon did not exit cleanly (status 0x%x)", status);
    close(proxy_fd);
    proxy_fd = -1;

    if (!wait_for_proxy_gone(proxy_path, 2000)) {
        fail("the name-matching virtual keyboard did not disappear after shutdown");
        print_log(log_path);
        goto cleanup;
    }

    /* ------------------------------------------------------ game detect -- */
    // A fake "game" process (argv[0] contains the configured token) makes the
    // daemon switch to game_mode=off: the same chatter must then pass through
    // untouched. Once the process exits, the base repress mode returns.
    game_pid = fork();
    if (game_pid == 0) {
        (void)prctl(PR_SET_NAME, "ZZTEST_FORTNITE", 0, 0, 0);
        for (;;) {
            pause();
        }
    }
    sleep_ms(150);

    daemon_pid = start_daemon_game(binary, source_event_path, log_path, game_stats,
                                   "ZZTEST_FORTNITE", "off");
    if (daemon_pid < 0) {
        fail("fork failed");
        goto cleanup;
    }

    proxy_fd = wait_for_proxy(TEST_NAME, proxy_path, sizeof(proxy_path), 4000);
    if (proxy_fd < 0) {
        fail("the game-detecting daemon never created its virtual keyboard");
        print_log(log_path);
        goto cleanup;
    }
    printf("proxy_test: game-mode proxy %s\n", proxy_path);
    drain(proxy_fd, 100, &cap);

    capture_reset(&cap);
    emit_key(source_uinput, KEY_SPACE, 1);
    sleep_ms(4);
    emit_key(source_uinput, KEY_SPACE, 0);
    sleep_ms(4);
    emit_key(source_uinput, KEY_SPACE, 1);
    sleep_ms(60);
    emit_key(source_uinput, KEY_SPACE, 0);
    drain(proxy_fd, 400, &cap);
    dump_capture("game mode off chatter", &cap);
    CHECK(cap.key_count == 4,
          "game mode off: expected all 4 key events to pass, got %d",
          cap.key_count);

    kill(game_pid, SIGTERM);
    waitpid(game_pid, &status, 0);
    game_pid = -1;
    sleep_ms(2400); // next 2 s /proc scan restores the base mode

    capture_reset(&cap);
    emit_key(source_uinput, KEY_SPACE, 1);
    sleep_ms(4);
    emit_key(source_uinput, KEY_SPACE, 0);
    sleep_ms(4);
    emit_key(source_uinput, KEY_SPACE, 1);
    sleep_ms(60);
    emit_key(source_uinput, KEY_SPACE, 0);
    drain(proxy_fd, 400, &cap);
    dump_capture("base mode restored", &cap);
    CHECK(cap.key_count == 2,
          "after the game exited: expected 2 key events, got %d",
          cap.key_count);

    status = stop_daemon(daemon_pid);
    daemon_pid = -1;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "game-detecting daemon did not exit cleanly (status 0x%x)", status);

    result = failures == 0 ? 0 : 1;

cleanup:
    if (daemon_pid > 0) {
        status = stop_daemon(daemon_pid);
        if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
            print_log(log_path);
        }
    }
    if (game_pid > 0) {
        kill(game_pid, SIGTERM);
        waitpid(game_pid, &status, 0);
        game_pid = -1;
    }
    if (proxy_fd >= 0) {
        (void)ioctl(proxy_fd, EVIOCGRAB, 0);
        close(proxy_fd);
    }
    if (source_event >= 0) {
        close(source_event);
    }
    if (other_event >= 0) {
        close(other_event);
    }
    if (source_uinput >= 0) {
        (void)ioctl(source_uinput, UI_DEV_DESTROY);
        close(source_uinput);
    }
    if (other_uinput >= 0) {
        (void)ioctl(other_uinput, UI_DEV_DESTROY);
        close(other_uinput);
    }

    if (skipped) {
        // The reason was printed above.
    } else if (result != 0) {
        print_log(log_path);
        fprintf(stderr, "proxy_test: %d check(s) failed\n", failures);
    } else {
        printf("proxy_test: all checks passed\n");
    }
    return result;
}
