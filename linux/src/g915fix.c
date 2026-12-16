// SPDX-License-Identifier: MIT
//
// g915fix - Linux port of G915-Stutter-Fix's keyboard debounce.
//
// The Windows filter sits in a WH_KEYBOARD_LL hook and the macOS port in a
// CGEventTap. Linux has no equivalent user-mode hook, so this daemon works one
// level lower: it takes an exclusive grab (EVIOCGRAB) on the physical keyboard,
// reads its evdev events, runs the same debounce state machine, and forwards
// what survives through a uinput clone of the device. Every application, X11,
// Wayland, the console and raw-input games see the cleaned-up stream, and
// closing the daemon returns the physical keyboard untouched.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "filter.h"
#include "keynames.h"
#include "log.h"

#define G915FIX_VERSION "1.3.0"
#define ORIGINAL_VERSION "3.4.0"

#define MAX_PROXIES 8
#define MAX_FRAME_EVENTS 256
#define MAX_DEFERRED_EVENTS 4
#define MAX_CLI_DEVICES 16
#define MAX_CLI_EXCLUDES 32

#define LED_POLL_NS (200ULL * 1000ULL * 1000ULL)
#define SCAN_INTERVAL_NS (2ULL * 1000ULL * 1000ULL * 1000ULL)
#define IDLE_SCAN_INTERVAL_NS (1ULL * 1000ULL * 1000ULL * 1000ULL)
#define SUMMARY_INTERVAL_NS (60ULL * 1000ULL * 1000ULL * 1000ULL)
#define RETRY_LOG_INTERVAL_NS (30ULL * 1000ULL * 1000ULL * 1000ULL)
#define STATS_WRITE_INTERVAL_NS (200ULL * 1000ULL * 1000ULL)
#define STATS_HEARTBEAT_NS (5ULL * 1000ULL * 1000ULL * 1000ULL)
#define GAME_SCAN_INTERVAL_NS (2ULL * 1000ULL * 1000ULL * 1000ULL)

typedef struct {
    struct input_event events[MAX_DEFERRED_EVENTS];
    size_t length;
} deferred_release;

typedef struct {
    char path[PATH_MAX];
    int fd;               // physical device, O_RDWR
    int uinput_fd;        // uinput control fd, -1 when not created
    int led_fd;           // virtual event node, read-only, for EVIOCGLED
    char name[256];
    char phys[256];
    char uniq[256];
    struct input_id id;
    bool use_event_time;
    bool led_valid;
    unsigned long led_state;
    uint64_t next_led_poll_ns;
    filter *flt;

    struct input_event frame[MAX_FRAME_EVENTS];
    size_t frame_length;

    deferred_release deferred[FILTER_KEY_COUNT];
} proxy;

typedef struct {
    config cfg;
    proxy proxies[MAX_PROXIES];
    size_t proxy_count;

    uint64_t next_scan_ns;
    uint64_t next_summary_ns;

    uint64_t filtered_total;
    uint64_t filtered_by_key[FILTER_KEY_COUNT];

    // Cumulative counters for the live stats file. These are not reset with
    // the once-a-minute journal summary; they cover the daemon's run.
    uint64_t stats_total;
    uint64_t stats_by_key[FILTER_KEY_COUNT];
    uint16_t stats_last_key;
    char stats_last_action[16];
    time_t stats_last_time;
    time_t stats_started;
    bool stats_enabled;
    bool stats_dirty;
    bool stats_failed;
    char stats_path[PATH_MAX];
    uint64_t next_stats_write_ns;
    uint64_t next_stats_heartbeat_ns;

    // Game detection: while a matching process exists, use cfg.game_mode
    // instead of cfg.mode.
    bool game_active;
    const char *game_match;
    uint64_t next_game_scan_ns;

    uint64_t last_retry_log_ns;
    char last_retry_path[PATH_MAX];
    int last_retry_errno;
    bool hinted_no_device;
} runtime;

typedef struct {
    const char *config_path;
    bool config_explicit;

    const char *mode;
    bool mode_set;

    double threshold_ms;
    bool threshold_set;

    const char *match;
    bool match_set;

    const char *stats_file;
    bool stats_file_set;

    const char *game_processes[8];
    size_t game_process_count;

    const char *game_mode;
    bool game_mode_set;

    const char *devices[MAX_CLI_DEVICES];
    size_t device_count;

    const char *excludes[MAX_CLI_EXCLUDES];
    size_t exclude_count;

    bool burst_bypass;
    bool burst_set;

    bool led_sync;
    bool led_set;

    bool keyboard_only;
    bool keyboard_set;

    bool debug;
    bool quiet;
    bool list;
    bool monitor;
    bool help;
    bool version;
} cli_options;

static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t stats_requested;

static void handle_signal(int signal_number)
{
    if (signal_number == SIGUSR1) {
        stats_requested = 1;
    } else {
        stop_requested = 1;
    }
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t timeval_ns(const struct timeval *tv)
{
    return (uint64_t)tv->tv_sec * 1000000000ULL + (uint64_t)tv->tv_usec * 1000ULL;
}

static bool bit_set(const uint8_t *bits, unsigned int index)
{
    return (bits[index / 8] & (uint8_t)(1u << (index % 8))) != 0;
}

static bool ulong_bit_set(const unsigned long *bits, unsigned int index)
{
    return (bits[index / (8 * sizeof(unsigned long))] &
            (1UL << (index % (8 * sizeof(unsigned long))))) != 0;
}

static const char *device_label(const char *name)
{
    return (name != NULL && name[0] != '\0') ? name : "(unnamed)";
}

static int read_device_info(int fd, char *name, size_t name_len, char *phys,
                            size_t phys_len, char *uniq, size_t uniq_len,
                            struct input_id *id)
{
    memset(name, 0, name_len);
    memset(phys, 0, phys_len);
    memset(uniq, 0, uniq_len);
    memset(id, 0, sizeof(*id));

    if (ioctl(fd, EVIOCGNAME(name_len - 1), name) < 0) {
        return -1;
    }
    // EVIOCGNAME leaves at least one NUL because the kernel copies at most
    // name_len - 1 bytes; the buffers are zeroed above.
    (void)ioctl(fd, EVIOCGPHYS(phys_len - 1), phys);
    (void)ioctl(fd, EVIOCGUNIQ(uniq_len - 1), uniq);
    (void)ioctl(fd, EVIOCGID, id);
    return 0;
}

static bool is_our_virtual(const char *phys)
{
    return strncmp(phys, "g915fix/", 8) == 0;
}

static bool device_is_keyboard(int fd)
{
    uint8_t keys[(KEY_MAX + 8) / 8];
    memset(keys, 0, sizeof(keys));
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0) {
        return false;
    }

    // A space bar (or a full letter block) is the cheapest reliable way to
    // tell the keyboard interface of a combo device from its mouse, consumer
    // control and system control siblings. The G915 exposes all four.
    return bit_set(keys, KEY_SPACE) ||
           (bit_set(keys, KEY_A) && bit_set(keys, KEY_ENTER));
}

static bool resolve_path(const char *path, char *out, size_t out_len)
{
    char resolved[PATH_MAX];
    if (realpath(path, resolved) != NULL) {
        snprintf(out, out_len, "%s", resolved);
        return true;
    }
    snprintf(out, out_len, "%s", path);
    return false;
}

static bool path_matches(const char *candidate, const char *configured)
{
    char a[PATH_MAX];
    char b[PATH_MAX];
    bool a_ok = resolve_path(candidate, a, sizeof(a));
    bool b_ok = resolve_path(configured, b, sizeof(b));
    if (a_ok && b_ok) {
        return strcmp(a, b) == 0;
    }
    return strcmp(candidate, configured) == 0;
}

static bool config_matches_device(const config *cfg, const char *path)
{
    if (cfg->device_count > 0) {
        for (size_t i = 0; i < cfg->device_count; i++) {
            if (path_matches(path, cfg->devices[i])) {
                return true;
            }
        }
        return false;
    }

    return true; // name match happens after the device is opened
}

static int set_monotonic_clock(int fd)
{
    clockid_t clock = CLOCK_MONOTONIC;
    return ioctl(fd, EVIOCSCLOCKID, &clock);
}

static bool write_all(int fd, const struct input_event *events, size_t count)
{
    const uint8_t *data = (const uint8_t *)events;
    size_t remaining = count * sizeof(*events);

    while (remaining > 0) {
        ssize_t written = write(fd, data, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                if (poll(&pfd, 1, 10) > 0) {
                    continue;
                }
            }
            return false;
        }
        data += written;
        remaining -= (size_t)written;
        if (written == 0) {
            return false;
        }
    }

    return true;
}

static void write_syn(int fd)
{
    struct input_event syn;
    memset(&syn, 0, sizeof(syn));
    syn.type = EV_SYN;
    syn.code = SYN_REPORT;
    syn.value = 0;
    (void)write_all(fd, &syn, 1);
}

/* ---------------------------------------------------------------- uinput -- */

static int clone_abs_axis(int phys_fd, int uinput_fd, unsigned int code)
{
    struct input_absinfo info;
    memset(&info, 0, sizeof(info));
    if (ioctl(phys_fd, EVIOCGABS(code), &info) < 0) {
        return -1;
    }

    struct uinput_abs_setup setup;
    memset(&setup, 0, sizeof(setup));
    setup.code = (uint16_t)code;
    setup.absinfo = info;
    return ioctl(uinput_fd, UI_ABS_SETUP, &setup);
}

static bool set_code_capability(int phys_fd, int uinput_fd, unsigned int type,
                                unsigned int code)
{
    switch (type) {
    case EV_KEY:
        return ioctl(uinput_fd, UI_SET_KEYBIT, code) == 0;
    case EV_REL:
        return ioctl(uinput_fd, UI_SET_RELBIT, code) == 0;
    case EV_ABS:
        if (clone_abs_axis(phys_fd, uinput_fd, code) < 0) {
            return false;
        }
        return ioctl(uinput_fd, UI_SET_ABSBIT, code) == 0;
    case EV_MSC:
        return ioctl(uinput_fd, UI_SET_MSCBIT, code) == 0;
    case EV_LED:
        return ioctl(uinput_fd, UI_SET_LEDBIT, code) == 0;
    case EV_SND:
        return ioctl(uinput_fd, UI_SET_SNDBIT, code) == 0;
    case EV_SW:
        return ioctl(uinput_fd, UI_SET_SWBIT, code) == 0;
    default:
        return true;
    }
}

static int max_code_for_type(unsigned int type)
{
    switch (type) {
    case EV_KEY:
        return KEY_MAX;
    case EV_REL:
        return REL_MAX;
    case EV_ABS:
        return ABS_MAX;
    case EV_MSC:
        return MSC_MAX;
    case EV_LED:
        return LED_MAX;
    case EV_SND:
        return SND_MAX;
    case EV_SW:
        return SW_MAX;
    default:
        return -1;
    }
}

static bool clone_capabilities(int phys_fd, int uinput_fd)
{
    uint8_t types[(EV_MAX + 8) / 8];
    memset(types, 0, sizeof(types));
    if (ioctl(phys_fd, EVIOCGBIT(0, sizeof(types)), types) < 0) {
        return false;
    }

    if (ioctl(uinput_fd, UI_SET_EVBIT, EV_SYN) < 0) {
        return false;
    }

    for (unsigned int type = 0; type <= EV_MAX; type++) {
        if (!bit_set(types, type)) {
            continue;
        }
        if (type == EV_SYN) {
            continue;
        }
        // Force feedback has no business on a keyboard and needs an effect
        // upload implementation; leave it out.
        if (type == EV_FF) {
            continue;
        }

        if (ioctl(uinput_fd, UI_SET_EVBIT, type) < 0) {
            return false;
        }

        int max_code = max_code_for_type(type);
        if (max_code < 0) {
            continue;
        }

        size_t size = ((size_t)max_code + 8) / 8;
        uint8_t *codes = calloc(1, size);
        if (codes == NULL) {
            return false;
        }

        if (ioctl(phys_fd, EVIOCGBIT(type, size), codes) >= 0) {
            for (int code = 0; code <= max_code; code++) {
                if (!bit_set(codes, (unsigned int)code)) {
                    continue;
                }
                if (!set_code_capability(phys_fd, uinput_fd, type, (unsigned int)code)) {
                    free(codes);
                    return false;
                }
            }
        }
        free(codes);
    }

    uint8_t props[(INPUT_PROP_MAX + 8) / 8];
    memset(props, 0, sizeof(props));
    if (ioctl(phys_fd, EVIOCGPROP(sizeof(props)), props) >= 0) {
        for (unsigned int prop = 0; prop <= INPUT_PROP_MAX; prop++) {
            if (bit_set(props, prop)) {
                (void)ioctl(uinput_fd, UI_SET_PROPBIT, prop);
            }
        }
    }

    return true;
}

// uinput creates the event node asynchronously; poll sysfs briefly for it.
static int open_virtual_event(const char *sysname, char *path, size_t path_len)
{
    char directory[PATH_MAX];
    snprintf(directory, sizeof(directory), "/sys/devices/virtual/input/%s", sysname);

    for (int attempt = 0; attempt < 100; attempt++) {
        DIR *dir = opendir(directory);
        if (dir != NULL) {
            struct dirent *entry;
            while ((entry = readdir(dir)) != NULL) {
                if (strncmp(entry->d_name, "event", 5) != 0) {
                    continue;
                }
                snprintf(path, path_len, "/dev/input/%s", entry->d_name);
                int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                if (fd >= 0) {
                    closedir(dir);
                    return fd;
                }
            }
            closedir(dir);
        }
        usleep(20000);
    }

    return -1;
}

static void sync_held_keys(proxy *p)
{
    uint8_t keys[(KEY_MAX + 8) / 8];
    memset(keys, 0, sizeof(keys));
    if (ioctl(p->fd, EVIOCGKEY(sizeof(keys)), keys) < 0) {
        return;
    }

    bool any = false;
    for (unsigned int code = 1; code <= KEY_MAX; code++) {
        if (!bit_set(keys, code)) {
            continue;
        }
        struct input_event event;
        memset(&event, 0, sizeof(event));
        event.type = EV_KEY;
        event.code = (uint16_t)code;
        event.value = 1;
        if (write_all(p->uinput_fd, &event, 1)) {
            filter_set_pressed(p->flt, (uint16_t)code, true);
            any = true;
        }
    }

    if (any) {
        write_syn(p->uinput_fd);
        log_msg(LOG_DEBUG, "forwarded keys already held while attaching");
    }
}

static void sync_leds(proxy *p)
{
    if (p->led_fd < 0) {
        return;
    }

    unsigned long leds[LED_CNT / (8 * sizeof(unsigned long)) + 1];
    memset(leds, 0, sizeof(leds));
    if (ioctl(p->led_fd, EVIOCGLED(sizeof(leds)), leds) < 0) {
        return;
    }

    unsigned long state = 0;
    for (unsigned int code = 0; code <= LED_MAX; code++) {
        if (ulong_bit_set(leds, code)) {
            state |= 1UL << code;
        }
    }

    if (p->led_valid && state == p->led_state) {
        return;
    }

    struct input_event events[LED_MAX + 2];
    size_t count = 0;
    for (unsigned int code = 0; code <= LED_MAX; code++) {
        bool before = p->led_valid && (p->led_state & (1UL << code)) != 0;
        bool after = (state & (1UL << code)) != 0;
        if (!p->led_valid || before != after) {
            memset(&events[count], 0, sizeof(events[count]));
            events[count].type = EV_LED;
            events[count].code = (uint16_t)code;
            events[count].value = after ? 1 : 0;
            count++;
        }
    }

    if (count == 0) {
        p->led_valid = true;
        p->led_state = state;
        return;
    }

    memset(&events[count], 0, sizeof(events[count]));
    events[count].type = EV_SYN;
    events[count].code = SYN_REPORT;
    count++;

    if (write_all(p->fd, events, count)) {
        if (p->led_valid && state != p->led_state) {
            log_msg(LOG_DEBUG, "mirrored LED state 0x%lx to %s", state, p->path);
        }
        p->led_valid = true;
        p->led_state = state;
    }
}

static void deferred_clear(proxy *p, uint16_t code)
{
    p->deferred[code].length = 0;
}

static void emit_deferred_release(proxy *p, uint16_t code)
{
    struct input_event events[MAX_DEFERRED_EVENTS + 1];
    size_t count = 0;

    for (size_t i = 0; i < p->deferred[code].length; i++) {
        events[count++] = p->deferred[code].events[i];
    }
    if (count == 0) {
        // Should not happen, but never leave a key stuck down.
        memset(&events[count], 0, sizeof(events[count]));
        events[count].type = EV_KEY;
        events[count].code = code;
        events[count].value = 0;
        count++;
    }

    memset(&events[count], 0, sizeof(events[count]));
    events[count].type = EV_SYN;
    events[count].code = SYN_REPORT;
    count++;

    if (!write_all(p->uinput_fd, events, count)) {
        log_msg(LOG_WARN, "could not forward the deferred release of %s",
                keycode_name(code) != NULL ? keycode_name(code) : "?");
    }
    deferred_clear(p, code);
}

static void proxy_flush_deferred(proxy *p)
{
    for (size_t code = 0; code < FILTER_KEY_COUNT; code++) {
        if (p->deferred[code].length > 0) {
            emit_deferred_release(p, (uint16_t)code);
        }
    }
}

static size_t collect_ancestors(pid_t *out, size_t max)
{
    size_t count = 0;
    pid_t pid = getppid();
    while (pid > 1 && count < max) {
        out[count++] = pid;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
        FILE *file = fopen(path, "r");
        if (file == NULL) {
            break;
        }
        pid_t parent = 0;
        char line[256];
        while (fgets(line, sizeof(line), file) != NULL) {
            if (strncmp(line, "PPid:", 5) == 0) {
                parent = (pid_t)strtol(line + 5, NULL, 10);
                break;
            }
        }
        fclose(file);
        if (parent <= 1 || parent == pid) {
            break;
        }
        pid = parent;
    }
    return count;
}

static bool read_proc_file(const char *path, char *buffer, size_t size,
                           ssize_t *length)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t count = read(fd, buffer, size - 1);
    close(fd);
    if (count <= 0) {
        return false;
    }
    buffer[count] = '\0';
    if (length != NULL) {
        *length = count;
    }
    return true;
}

static bool process_matches_token(pid_t pid, const char *token)
{
    char path[64];
    char buffer[4096];

    snprintf(path, sizeof(path), "/proc/%ld/comm", (long)pid);
    if (read_proc_file(path, buffer, sizeof(buffer), NULL) &&
        strcasestr(buffer, token) != NULL) {
        return true;
    }

    snprintf(path, sizeof(path), "/proc/%ld/cmdline", (long)pid);
    ssize_t length = 0;
    if (read_proc_file(path, buffer, sizeof(buffer), &length)) {
        // The daemon's own command line can contain the --game-process value;
        // callers skip self and ancestors, so joining argv here is safe and
        // catches Wine/Proton processes whose argv[0] is the wrapper.
        for (ssize_t i = 0; i < length; i++) {
            if (buffer[i] == '\0') {
                buffer[i] = ' ';
            }
        }
        if (strcasestr(buffer, token) != NULL) {
            return true;
        }
    }
    return false;
}

static bool game_is_running(const config *cfg, const char **matched)
{
    if (cfg->game_process_count == 0) {
        return false;
    }

    pid_t ancestors[16];
    size_t ancestor_count = collect_ancestors(ancestors, 16);
    pid_t self = getpid();

    DIR *dir = opendir("/proc");
    if (dir == NULL) {
        return false;
    }

    bool found = false;
    struct dirent *entry;
    while (!found && (entry = readdir(dir)) != NULL) {
        char *end = NULL;
        long value = strtol(entry->d_name, &end, 10);
        if (entry->d_name[0] == '\0' || end == entry->d_name || *end != '\0' ||
            value <= 1) {
            continue;
        }
        pid_t pid = (pid_t)value;
        if (pid == self) {
            continue;
        }
        bool ancestor = false;
        for (size_t i = 0; i < ancestor_count; i++) {
            if (ancestors[i] == pid) {
                ancestor = true;
                break;
            }
        }
        if (ancestor) {
            continue;
        }

        for (size_t i = 0; i < cfg->game_process_count; i++) {
            if (process_matches_token(pid, cfg->game_processes[i])) {
                if (matched != NULL) {
                    *matched = cfg->game_processes[i];
                }
                found = true;
                break;
            }
        }
    }

    closedir(dir);
    return found;
}

static void update_game_state(runtime *rt, bool initial)
{
    if (rt->cfg.game_process_count == 0) {
        return;
    }

    const char *match = NULL;
    bool running = game_is_running(&rt->cfg, &match);
    if (!initial && running == rt->game_active &&
        (!running || match == rt->game_match)) {
        return;
    }

    bool was_active = rt->game_active;
    rt->game_active = running;
    rt->game_match = running ? match : NULL;
    filter_mode target = running ? rt->cfg.game_mode : rt->cfg.mode;

    for (size_t i = 0; i < rt->proxy_count; i++) {
        proxy_flush_deferred(&rt->proxies[i]);
        filter_set_mode(rt->proxies[i].flt, target);
    }

    if (running) {
        log_msg(LOG_INFO, "game detected (%s): filter mode -> %s",
                match != NULL ? match : "?", config_mode_name(target));
    } else if (was_active) {
        log_msg(LOG_INFO, "game exited: filter mode -> %s",
                config_mode_name(target));
    }
}

static void expire_deferred(proxy *p, uint64_t now)
{
    uint16_t released[64];
    size_t count = filter_expire(p->flt, now, released,
                                 sizeof(released) / sizeof(released[0]));
    for (size_t i = 0; i < count; i++) {
        log_msg(LOG_DEBUG, "release %s forwarded after the %0.1f ms window",
                keycode_name(released[i]) != NULL ? keycode_name(released[i]) : "?",
                filter_threshold_ms(p->flt, released[i]));
        emit_deferred_release(p, released[i]);
    }
}

static void count_filtered(runtime *rt, uint16_t code, const char *action)
{
    rt->filtered_total++;
    rt->stats_total++;
    if (code < FILTER_KEY_COUNT) {
        rt->filtered_by_key[code]++;
        rt->stats_by_key[code]++;
    }

    rt->stats_last_key = code;
    snprintf(rt->stats_last_action, sizeof(rt->stats_last_action), "%s", action);
    rt->stats_last_time = time(NULL);
    rt->stats_dirty = true;
}

static bool write_bytes(int fd, const char *data, size_t length)
{
    size_t remaining = length;
    while (remaining > 0) {
        ssize_t written = write(fd, data, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (written == 0) {
            return false;
        }
        data += written;
        remaining -= (size_t)written;
    }
    return true;
}

static bool ensure_parent_directory(const char *path, mode_t mode)
{
    char directory[PATH_MAX];
    snprintf(directory, sizeof(directory), "%s", path);
    char *slash = strrchr(directory, '/');
    if (slash == NULL || slash == directory) {
        return true;
    }
    *slash = '\0';
    if (mkdir(directory, mode) == 0 || errno == EEXIST) {
        return true;
    }
    return false;
}

static bool resolve_stats_path(runtime *rt, char *out, size_t out_len)
{
    const char *configured = rt->cfg.stats_file;
    if (configured == NULL || configured[0] == '\0' ||
        strcasecmp(configured, "none") == 0 ||
        strcasecmp(configured, "off") == 0) {
        return false;
    }

    // "auto" is the tmpfs runtime path; anything else is an explicit path.
    if (strcasecmp(configured, "auto") != 0) {
        snprintf(out, out_len, "%s", configured);
        return true;
    }

    if (geteuid() == 0) {
        snprintf(out, out_len, "/run/g915fix/stats.json");
    } else {
        const char *xdg_runtime = getenv("XDG_RUNTIME_DIR");
        if (xdg_runtime != NULL && xdg_runtime[0] != '\0') {
            snprintf(out, out_len, "%s/g915fix/stats.json", xdg_runtime);
        } else {
            snprintf(out, out_len, "/tmp/g915fix-%u/stats.json", (unsigned)getuid());
        }
    }
    return true;
}

static bool write_stats(runtime *rt)
{
    if (!rt->stats_enabled) {
        return false;
    }

    size_t capacity = 65536;
    char *json = malloc(capacity);
    if (json == NULL) {
        return false;
    }

    time_t now = time(NULL);
    int written = snprintf(json, capacity,
        "{\"version\":\"%s\",\"mode\":\"%s\",\"threshold_ms\":%.1f,"
        "\"started\":%lld,\"updated\":%lld,\"total\":%llu,\"keys\":{",
        G915FIX_VERSION, config_mode_name(rt->cfg.mode), rt->cfg.threshold_ms,
        (long long)rt->stats_started, (long long)now,
        (unsigned long long)rt->stats_total);
    if (written < 0 || (size_t)written >= capacity) {
        free(json);
        return false;
    }
    size_t used = (size_t)written;

    bool first = true;
    for (size_t code = 0; code < FILTER_KEY_COUNT; code++) {
        if (rt->stats_by_key[code] == 0) {
            continue;
        }
        const char *name = keycode_name((uint16_t)code);
        written = snprintf(json + used, capacity - used, "%s\"%s\":%llu",
                           first ? "" : ",", name != NULL ? name : "?",
                           (unsigned long long)rt->stats_by_key[code]);
        if (written < 0 || used + (size_t)written >= capacity) {
            free(json);
            return false;
        }
        used += (size_t)written;
        first = false;
    }

    if (rt->stats_last_action[0] != '\0') {
        const char *last_name = keycode_name(rt->stats_last_key);
        written = snprintf(json + used, capacity - used,
            "},\"last\":{\"key\":\"%s\",\"action\":\"%s\",\"time\":%lld}}",
            last_name != NULL ? last_name : "?", rt->stats_last_action,
            (long long)rt->stats_last_time);
    } else {
        written = snprintf(json + used, capacity - used, "},\"last\":null}");
    }
    if (written < 0 || used + (size_t)written >= capacity) {
        free(json);
        return false;
    }
    used += (size_t)written;

    char temporary[PATH_MAX + 5];
    snprintf(temporary, sizeof(temporary), "%s.tmp", rt->stats_path);
    mode_t mode = geteuid() == 0 ? 0644 : 0600;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) {
        if (!rt->stats_failed) {
            log_msg(LOG_WARN, "cannot write live stats %s: %s", rt->stats_path,
                    strerror(errno));
        }
        rt->stats_failed = true;
        free(json);
        return false;
    }

    bool ok = write_bytes(fd, json, used);
    close(fd);
    if (!ok) {
        unlink(temporary);
        if (!rt->stats_failed) {
            log_msg(LOG_WARN, "cannot write live stats %s", rt->stats_path);
        }
        rt->stats_failed = true;
        free(json);
        return false;
    }

    if (rename(temporary, rt->stats_path) < 0) {
        unlink(temporary);
        if (!rt->stats_failed) {
            log_msg(LOG_WARN, "cannot publish live stats %s: %s", rt->stats_path,
                    strerror(errno));
        }
        rt->stats_failed = true;
        free(json);
        return false;
    }

    rt->stats_failed = false;
    free(json);
    return true;
}

static void start_stats(runtime *rt)
{
    rt->stats_started = time(NULL);
    if (!resolve_stats_path(rt, rt->stats_path, sizeof(rt->stats_path))) {
        log_msg(LOG_INFO,
                "live stats disabled; set stats_file = auto for the live heatmap");
        return;
    }

    mode_t directory_mode = geteuid() == 0 ? 0755 : 0700;
    if (!ensure_parent_directory(rt->stats_path, directory_mode)) {
        log_msg(LOG_WARN, "cannot create the live stats directory for %s: %s",
                rt->stats_path, strerror(errno));
        return;
    }

    rt->stats_enabled = true;
    rt->next_stats_write_ns = now_ns() + STATS_WRITE_INTERVAL_NS;
    rt->next_stats_heartbeat_ns = now_ns() + STATS_HEARTBEAT_NS;

    if (write_stats(rt)) {
        log_msg(LOG_INFO, "live stats: %s", rt->stats_path);
    } else {
        log_msg(LOG_WARN,
                "live stats file %s is not writable; the live heatmap will be empty",
                rt->stats_path);
    }
}

static void process_frame(runtime *rt, proxy *p, uint64_t fallback_time)
{
    struct input_event out[MAX_FRAME_EVENTS + 1];
    size_t out_length = 0;

    for (size_t i = 0; i < p->frame_length; i++) {
        struct input_event event = p->frame[i];

        if (event.type != EV_KEY ||
            (event.value != 0 && event.value != 1 && event.value != 2)) {
            out[out_length++] = event;
            continue;
        }

        uint64_t event_time = timeval_ns(&event.time);
        if (event_time == 0) {
            event_time = fallback_time;
        }

        filter_result result = filter_key(p->flt, event.code, event.value, event_time);
        if (result.cancelled_pending) {
            deferred_clear(p, event.code);
        }

        if (result.action == FILTER_PASS) {
            out[out_length++] = event;
            continue;
        }

        // A scan code and its key event travel together. If the key is
        // dropped or deferred, the MSC_SCAN immediately before it must go
        // with it, or the receiver sees a scan code for an event it never got.
        struct input_event scan;
        bool has_scan = false;
        if (out_length > 0 && out[out_length - 1].type == EV_MSC &&
            out[out_length - 1].code == MSC_SCAN) {
            scan = out[out_length - 1];
            has_scan = true;
            out_length--;
        }

        if (result.action == FILTER_DROP) {
            if (filter_mode_of(p->flt) == FILTER_MODE_REPRESS) {
                // Only the phantom re-press is a chatter event. The matching
                // key-up that swallow_next_up drops is silent, exactly as the
                // Windows filter logs it, so one bounce counts once.
                if (event.value == 1) {
                    count_filtered(rt, event.code, "filtered");
                    log_msg(LOG_DEBUG, "filtered %s press (%.1f ms after release)",
                            keycode_name(event.code) != NULL
                                ? keycode_name(event.code)
                                : "?",
                            (double)result.gap_ns / 1000000.0);
                }
            } else if (event.value == 1 && result.cancelled_pending) {
                count_filtered(rt, event.code, "held");
                log_msg(LOG_DEBUG, "held %s through a bounce (%.1f ms after release)",
                        keycode_name(event.code) != NULL ? keycode_name(event.code) : "?",
                        (double)result.gap_ns / 1000000.0);
            }
            continue;
        }

        // FILTER_DEFER_UP: store the scan code and key event, to be written
        // when the release window expires.
        deferred_release *pending = &p->deferred[event.code];
        pending->length = 0;
        if (has_scan) {
            pending->events[pending->length++] = scan;
        }
        pending->events[pending->length++] = event;
        log_msg(LOG_DEBUG, "deferred %s release for %0.1f ms",
                keycode_name(event.code) != NULL ? keycode_name(event.code) : "?",
                (double)result.delay_ns / 1000000.0);
    }

    if (out_length > 0) {
        memset(&out[out_length], 0, sizeof(out[out_length]));
        out[out_length].type = EV_SYN;
        out[out_length].code = SYN_REPORT;
        out_length++;
        if (!write_all(p->uinput_fd, out, out_length)) {
            log_msg(LOG_WARN, "could not forward events to the virtual keyboard");
        }
    }

    p->frame_length = 0;
}

static bool read_proxy(runtime *rt, proxy *p)
{
    struct input_event events[64];

    for (;;) {
        ssize_t count = read(p->fd, events, sizeof(events));
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            }
            log_msg(LOG_WARN, "read %s: %s", p->path, strerror(errno));
            return false;
        }
        if (count == 0) {
            log_msg(LOG_INFO, "device %s went away", p->path);
            return false;
        }
        if (count % (ssize_t)sizeof(events[0]) != 0) {
            log_msg(LOG_WARN, "short read from %s", p->path);
        }

        size_t received = (size_t)count / sizeof(events[0]);
        for (size_t i = 0; i < received; i++) {
            struct input_event *event = &events[i];

            // Kernels before 2.6.36 cannot be switched to CLOCK_MONOTONIC for
            // event timestamps. Stamp each event as it arrives so the debounce
            // windows still measure real time instead of the frame's age.
            if (!p->use_event_time) {
                struct timespec stamp;
                clock_gettime(CLOCK_MONOTONIC, &stamp);
                event->time.tv_sec = stamp.tv_sec;
                event->time.tv_usec = stamp.tv_nsec / 1000;
            }

            if (event->type == EV_SYN && event->code == SYN_REPORT) {
                process_frame(rt, p, now_ns());
                continue;
            }

            if (event->type == EV_SYN && event->code == SYN_DROPPED) {
                // The kernel lost events for this client. Forward what we
                // have plus the marker so receivers resync; the lost events
                // themselves cannot be recovered.
                log_msg(LOG_WARN, "%s reported SYN_DROPPED; input may have been lost", p->path);
                if (p->frame_length > 0) {
                    (void)write_all(p->uinput_fd, p->frame, p->frame_length);
                    p->frame_length = 0;
                }
                struct input_event dropped;
                memset(&dropped, 0, sizeof(dropped));
                dropped.type = EV_SYN;
                dropped.code = SYN_DROPPED;
                (void)write_all(p->uinput_fd, &dropped, 1);
                continue;
            }

            if (p->frame_length < MAX_FRAME_EVENTS) {
                p->frame[p->frame_length++] = *event;
            } else {
                // A frame this large is not a keyboard; forward it raw.
                (void)write_all(p->uinput_fd, p->frame, p->frame_length);
                p->frame_length = 0;
                p->frame[p->frame_length++] = *event;
            }
        }
    }
}

static void apply_filter_config(filter *flt, const config *cfg)
{
    for (size_t i = 0; i < cfg->exclude_count; i++) {
        uint16_t codes[2];
        size_t count = keycode_resolve(cfg->excludes[i], codes);
        if (count == 0) {
            log_msg(LOG_WARN, "unknown key name in ExcludedKeys: %s (ignored)",
                    cfg->excludes[i]);
            continue;
        }
        for (size_t c = 0; c < count; c++) {
            filter_set_excluded(flt, codes[c], true);
        }
    }

    for (size_t i = 0; i < cfg->threshold_count; i++) {
        uint16_t codes[2];
        size_t count = keycode_resolve(cfg->thresholds[i].token, codes);
        if (count == 0) {
            log_msg(LOG_WARN, "unknown key name in threshold: %s (ignored)",
                    cfg->thresholds[i].token);
            continue;
        }
        for (size_t c = 0; c < count; c++) {
            filter_set_threshold(flt, codes[c], cfg->thresholds[i].ms);
        }
    }

    // CapsLock is a toggle: swallowing or deferring either edge desyncs its
    // state and LED. Always exclude it, as the Windows and macOS ports do.
    filter_set_excluded(flt, KEY_CAPSLOCK, true);
    filter_set_burst_bypass(flt, cfg->burst_bypass);
}

/* --------------------------------------------------------------- proxies -- */

static void proxy_destroy(proxy *p)
{
    if (p->uinput_fd >= 0) {
        (void)ioctl(p->uinput_fd, UI_DEV_DESTROY);
        close(p->uinput_fd);
        p->uinput_fd = -1;
    }
    if (p->led_fd >= 0) {
        close(p->led_fd);
        p->led_fd = -1;
    }
    if (p->fd >= 0) {
        (void)ioctl(p->fd, EVIOCGRAB, 0);
        close(p->fd);
        p->fd = -1;
    }
    filter_destroy(p->flt);
    p->flt = NULL;
}

enum create_result {
    CREATE_OK,
    CREATE_SKIP,
    CREATE_FAIL
};

static enum create_result create_proxy(runtime *rt, const char *path, int *error_out)
{
    proxy *p = &rt->proxies[rt->proxy_count];
    memset(p, 0, sizeof(*p));
    p->fd = -1;
    p->uinput_fd = -1;
    p->led_fd = -1;
    snprintf(p->path, sizeof(p->path), "%s", path);

    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *error_out = errno;
        return CREATE_FAIL;
    }
    p->fd = fd;
    p->use_event_time = set_monotonic_clock(fd) == 0;

    if (read_device_info(fd, p->name, sizeof(p->name), p->phys, sizeof(p->phys),
                         p->uniq, sizeof(p->uniq), &p->id) < 0) {
        proxy_destroy(p);
        return CREATE_SKIP;
    }

    if (is_our_virtual(p->phys)) {
        proxy_destroy(p);
        return CREATE_SKIP;
    }

    // With no explicit `device` settings, only attach a name-matched device.
    // config_matches_device() returns true until the name is known, so this is
    // the one place the match is enforced. Without it the daemon would grab
    // every keyboard on the machine, not just the G915.
    if (rt->cfg.device_count == 0 &&
        strcasestr(p->name, rt->cfg.match) == NULL) {
        proxy_destroy(p);
        return CREATE_SKIP;
    }

    bool keyboard = device_is_keyboard(fd);
    if (rt->cfg.keyboard_only && rt->cfg.device_count == 0 && !keyboard) {
        proxy_destroy(p);
        return CREATE_SKIP;
    }
    if (!keyboard) {
        log_msg(LOG_WARN,
                "attaching %s, which has no space bar; it may be a mouse, media or "
                "system-control interface",
                device_label(p->name));
    }

    // Open uinput before grabbing. If the module is missing, the keyboard is
    // never grabbed at all, so the daemon cannot interrupt typing every time
    // it retries.
    p->uinput_fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (p->uinput_fd < 0) {
        *error_out = errno;
        proxy_destroy(p);
        return CREATE_FAIL;
    }

    if (ioctl(fd, EVIOCGRAB, 1) < 0) {
        *error_out = errno;
        proxy_destroy(p);
        return CREATE_FAIL;
    }

    if (!clone_capabilities(fd, p->uinput_fd)) {
        *error_out = errno;
        log_msg(LOG_ERROR, "cannot clone the capabilities of %s", device_label(p->name));
        proxy_destroy(p);
        return CREATE_FAIL;
    }

    // The phys string is how a later scan recognises and skips the clone.
    // Refuse to create one without it, or the daemon could grab its own
    // virtual keyboard and recurse.
    char phys[UINPUT_MAX_NAME_SIZE];
    memset(phys, 0, sizeof(phys));
    snprintf(phys, sizeof(phys), "g915fix/%s", p->phys[0] != '\0' ? p->phys : "virtual");
    if (ioctl(p->uinput_fd, UI_SET_PHYS, phys) < 0) {
        *error_out = errno;
        log_msg(LOG_ERROR, "cannot set the virtual device's phys string: %s",
                strerror(errno));
        proxy_destroy(p);
        return CREATE_FAIL;
    }

    struct uinput_setup setup;
    memset(&setup, 0, sizeof(setup));
    setup.id = p->id;
    snprintf(setup.name, sizeof(setup.name), "%s", p->name);
    if (ioctl(p->uinput_fd, UI_DEV_SETUP, &setup) < 0) {
        *error_out = errno;
        log_msg(LOG_ERROR, "UI_DEV_SETUP failed: %s", strerror(errno));
        proxy_destroy(p);
        return CREATE_FAIL;
    }
    if (ioctl(p->uinput_fd, UI_DEV_CREATE) < 0) {
        *error_out = errno;
        log_msg(LOG_ERROR, "UI_DEV_CREATE failed: %s", strerror(errno));
        proxy_destroy(p);
        return CREATE_FAIL;
    }

    char sysname[64];
    memset(sysname, 0, sizeof(sysname));
    if (ioctl(p->uinput_fd, UI_GET_SYSNAME(sizeof(sysname)), sysname) < 0) {
        log_msg(LOG_WARN, "UI_GET_SYSNAME failed; LED mirroring disabled");
        p->led_fd = -1;
    } else {
        char event_path[PATH_MAX];
        p->led_fd = open_virtual_event(sysname, event_path, sizeof(event_path));
        if (p->led_fd < 0) {
            log_msg(LOG_WARN, "cannot open %s's event node; LED mirroring disabled",
                    sysname);
        }
    }

    p->flt = filter_create(rt->cfg.mode, rt->cfg.threshold_ms);
    if (p->flt == NULL) {
        *error_out = ENOMEM;
        log_msg(LOG_ERROR, "out of memory");
        proxy_destroy(p);
        return CREATE_FAIL;
    }
    apply_filter_config(p->flt, &rt->cfg);
    if (rt->game_active) {
        filter_set_mode(p->flt, rt->cfg.game_mode);
    }

    p->next_led_poll_ns = now_ns();
    sync_held_keys(p);

    log_msg(LOG_INFO, "grabbed %s \"%s\" (%04x:%04x) -> %s", p->path, p->name,
            p->id.vendor, p->id.product, sysname[0] != '\0' ? sysname : "virtual");

    rt->proxy_count++;
    return CREATE_OK;
}

static void remove_proxy(runtime *rt, size_t index)
{
    proxy *p = &rt->proxies[index];
    log_msg(LOG_INFO, "released %s", device_label(p->name));
    proxy_destroy(p);
    memset(p, 0, sizeof(*p));
    p->fd = -1;
    p->uinput_fd = -1;
    p->led_fd = -1;

    if (index + 1 < rt->proxy_count) {
        memmove(&rt->proxies[index], &rt->proxies[index + 1],
                (rt->proxy_count - index - 1) * sizeof(rt->proxies[0]));
    }
    rt->proxy_count--;

    // Recheck immediately: a reconnect should be picked up without waiting
    // for the regular scan tick.
    rt->next_scan_ns = now_ns();
}

static bool proxy_for_path(const runtime *rt, const char *path)
{
    for (size_t i = 0; i < rt->proxy_count; i++) {
        if (strcmp(rt->proxies[i].path, path) == 0) {
            return true;
        }
    }
    return false;
}

static void scan_devices(runtime *rt)
{
    DIR *dir = opendir("/dev/input");
    if (dir == NULL) {
        log_msg(LOG_ERROR, "cannot open /dev/input: %s", strerror(errno));
        return;
    }

    bool failed = false;
    char failed_path[PATH_MAX] = "";
    int failed_errno = 0;

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && rt->proxy_count < MAX_PROXIES) {
        if (strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }

        char path[PATH_MAX];
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        if (proxy_for_path(rt, path) || !config_matches_device(&rt->cfg, path)) {
            continue;
        }

        int error = 0;
        enum create_result result = create_proxy(rt, path, &error);
        if (result == CREATE_FAIL) {
            failed = true;
            failed_errno = error;
            snprintf(failed_path, sizeof(failed_path), "%s", path);
        }
    }
    closedir(dir);

    uint64_t now = now_ns();
    if (failed) {
        if (now - rt->last_retry_log_ns >= RETRY_LOG_INTERVAL_NS ||
            strcmp(rt->last_retry_path, failed_path) != 0 ||
            rt->last_retry_errno != failed_errno) {
            if (failed_errno == EACCES || failed_errno == EPERM) {
                log_msg(LOG_WARN,
                        "cannot open %s: permission denied (run as root, or add this "
                        "user to the input group)",
                        failed_path);
            } else if (failed_errno == EBUSY) {
                log_msg(LOG_WARN, "%s is grabbed by another program; retrying", failed_path);
            } else if (failed_errno == ENODEV || failed_errno == ENOENT) {
                log_msg(LOG_WARN,
                        "cannot attach %s: %s; is the uinput module loaded? "
                        "(sudo modprobe uinput), retrying",
                        failed_path, strerror(failed_errno));
            } else {
                log_msg(LOG_WARN, "cannot attach %s: %s; retrying", failed_path,
                        strerror(failed_errno));
            }
            rt->last_retry_log_ns = now;
            rt->last_retry_errno = failed_errno;
            snprintf(rt->last_retry_path, sizeof(rt->last_retry_path), "%s", failed_path);
        }
    }

    if (rt->proxy_count == 0 && !rt->hinted_no_device) {
        if (failed) {
            log_msg(LOG_INFO, "matching keyboard found but not attached yet; retrying");
        } else {
            log_msg(LOG_INFO,
                    "no matching keyboard found yet; waiting for it (try --list to see devices)");
        }
        rt->hinted_no_device = true;
    } else if (rt->proxy_count > 0) {
        rt->hinted_no_device = false;
    }
}

/* --------------------------------------------------------------- summary -- */

static void log_summary(runtime *rt, bool force)
{
    if (rt->filtered_total == 0) {
        return;
    }
    if (!force && log_get_level() < LOG_INFO) {
        return;
    }

    char line[512];
    size_t used = 0;
    int written = snprintf(line, sizeof(line), "filtered %llu event(s) in the last minute: ",
                           (unsigned long long)rt->filtered_total);
    if (written > 0) {
        used = (size_t)written < sizeof(line) ? (size_t)written : sizeof(line) - 1;
    }

    bool first = true;
    for (size_t code = 0; code < FILTER_KEY_COUNT && used + 24 < sizeof(line); code++) {
        if (rt->filtered_by_key[code] == 0) {
            continue;
        }
        const char *name = keycode_name((uint16_t)code);
        written = snprintf(line + used, sizeof(line) - used, "%s%s %llu",
                           first ? "" : ", ", name != NULL ? name : "?",
                           (unsigned long long)rt->filtered_by_key[code]);
        first = false;
        if (written > 0) {
            used += (size_t)written;
            if (used >= sizeof(line)) {
                used = sizeof(line) - 1;
                break;
            }
        }
    }

    log_msg(LOG_INFO, "%s", line);
    rt->filtered_total = 0;
    memset(rt->filtered_by_key, 0, sizeof(rt->filtered_by_key));
}

/* --------------------------------------------------------------- listing -- */

static int compare_strings(const void *left, const void *right)
{
    return strcmp((const char *)left, (const char *)right);
}

static void list_devices(const config *cfg)
{
    printf("Configured match: \"%s\"%s\n", cfg->match,
           cfg->device_count > 0 ? " (explicit devices take precedence)" : "");
    for (size_t i = 0; i < cfg->device_count; i++) {
        printf("Configured device: %s\n", cfg->devices[i]);
    }
    printf("\n%-22s %-40s %-10s %s\n", "DEVICE", "NAME", "KIND", "ID / PHYS");
    printf("--------------------------------------------------------------------------------\n");

    DIR *dir = opendir("/dev/input");
    if (dir == NULL) {
        printf("cannot open /dev/input: %s\n", strerror(errno));
        return;
    }

    char paths[64][PATH_MAX];
    size_t path_count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && path_count < 64) {
        if (strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }
        snprintf(paths[path_count], sizeof(paths[path_count]), "/dev/input/%s",
                 entry->d_name);
        path_count++;
    }
    closedir(dir);
    qsort(paths, path_count, sizeof(paths[0]), compare_strings);

    int readable = 0;
    int denied = 0;
    for (size_t i = 0; i < path_count; i++) {
        const char *path = paths[i];
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            denied++;
            continue;
        }
        readable++;

        char name[256];
        char phys[256];
        char uniq[256];
        struct input_id id;
        if (read_device_info(fd, name, sizeof(name), phys, sizeof(phys), uniq,
                             sizeof(uniq), &id) == 0) {
            bool keyboard = device_is_keyboard(fd);
            bool ours = is_our_virtual(phys);
            bool matched = strcasestr(name, cfg->match) != NULL;
            if (cfg->device_count > 0) {
                matched = config_matches_device(cfg, path);
            }
            bool eligible = matched && !ours;
            if (cfg->device_count == 0 && cfg->keyboard_only && !keyboard) {
                eligible = false;
            }
            printf("%s%-21s %-40s %-10s %04x:%04x %s%s%s%s\n",
                   eligible ? "* " : "  ", path, name, keyboard ? "keyboard" : "other",
                   id.vendor, id.product, phys[0] != '\0' ? phys : "-",
                   uniq[0] != '\0' ? " uniq=" : "", uniq[0] != '\0' ? uniq : "",
                   ours ? " (g915fix virtual)" : "");
        }
        close(fd);
    }

    if (readable == 0 && denied > 0) {
        printf("\nNo readable input devices. Run with sudo, or add this user to the "
               "input group.\n");
    }
    printf("\n* = would be attached with the current match/settings\n");
}

/* --------------------------------------------------------------- monitor -- */

typedef struct {
    char path[PATH_MAX];
    char name[256];
    int fd;
    filter *flt;
    struct input_event frame[MAX_FRAME_EVENTS];
    size_t frame_length;
    bool use_event_time;
} monitor_device;

static void monitor_flush(monitor_device *device, uint64_t started, uint64_t fallback)
{
    for (size_t i = 0; i < device->frame_length; i++) {
        struct input_event *event = &device->frame[i];
        if (event->type != EV_KEY ||
            (event->value != 0 && event->value != 1 && event->value != 2)) {
            continue;
        }

        uint64_t time = device->use_event_time ? timeval_ns(&event->time) : 0;
        if (time == 0) {
            time = fallback;
        }
        filter_result result =
            filter_key(device->flt, event->code, event->value, time);
        const char *name = keycode_name(event->code);
        if (name == NULL) {
            name = "?";
        }

        const char *action = "pass";
        if (result.action == FILTER_DROP) {
            action = event->value == 1 ? "DROP press" : "DROP release";
        } else if (result.action == FILTER_DEFER_UP) {
            action = "defer release";
        }

        printf("%8.3fs  %-14s %-6s  %-14s", (double)(time - started) / 1e9, name,
               event->value == 1 ? "press" : event->value == 0 ? "release" : "repeat",
               action);
        if (result.action == FILTER_DROP && result.gap_ns > 0) {
            printf("  (%.1f ms after release)", (double)result.gap_ns / 1000000.0);
        }
        if (result.action == FILTER_DEFER_UP) {
            printf("  (%0.1f ms)", (double)result.delay_ns / 1000000.0);
        }
        printf("\n");
        fflush(stdout);
    }
    device->frame_length = 0;
}

static int run_monitor(runtime *rt)
{
    monitor_device devices[MAX_PROXIES];
    size_t count = 0;

    DIR *dir = opendir("/dev/input");
    if (dir == NULL) {
        log_msg(LOG_ERROR, "cannot open /dev/input: %s", strerror(errno));
        return 1;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && count < MAX_PROXIES) {
        if (strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }

        char path[PATH_MAX];
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        if (!config_matches_device(&rt->cfg, path)) {
            continue;
        }

        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }

        monitor_device *device = &devices[count];
        memset(device, 0, sizeof(*device));
        device->fd = -1;
        snprintf(device->path, sizeof(device->path), "%s", path);

        char phys[256];
        char uniq[256];
        struct input_id id;
        if (read_device_info(fd, device->name, sizeof(device->name), phys, sizeof(phys),
                             uniq, sizeof(uniq), &id) < 0) {
            close(fd);
            continue;
        }
        if (is_our_virtual(phys)) {
            close(fd);
            continue;
        }

        if (rt->cfg.keyboard_only && rt->cfg.device_count == 0 &&
            !device_is_keyboard(fd)) {
            close(fd);
            continue;
        }
        if (rt->cfg.device_count == 0 && strcasestr(device->name, rt->cfg.match) == NULL) {
            close(fd);
            continue;
        }

        device->fd = fd;
        device->use_event_time = set_monotonic_clock(fd) == 0;
        device->flt = filter_create(rt->cfg.mode, rt->cfg.threshold_ms);
        if (device->flt == NULL) {
            close(fd);
            continue;
        }
        apply_filter_config(device->flt, &rt->cfg);
        count++;
    }
    closedir(dir);

    if (count == 0) {
        log_msg(LOG_ERROR, "no matching device to monitor (try --list)");
        return 1;
    }

    for (size_t i = 0; i < count; i++) {
        printf("monitoring %s \"%s\"  mode=%s threshold=%0.1f ms%s\n",
               devices[i].path, devices[i].name,
               config_mode_name(rt->cfg.mode), rt->cfg.threshold_ms,
               rt->cfg.mode == FILTER_MODE_RELEASE
                   ? "  (releases are shown as 'defer' by design)"
                   : "");
    }
    printf("This only observes; it does not grab or block anything. Ctrl+C to stop.\n");
    printf("If nothing appears, stop g915fix first: a running service grabs the\n");
    printf("keyboard, and a grabbed device produces no events for this monitor.\n\n");
    fflush(stdout);

    uint64_t started = now_ns();
    int result = 0;
    while (!stop_requested) {
        struct pollfd fds[MAX_PROXIES];
        for (size_t i = 0; i < count; i++) {
            fds[i].fd = devices[i].fd;
            fds[i].events = POLLIN;
            fds[i].revents = 0;
        }

        int ready = poll(fds, count, 500);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_msg(LOG_ERROR, "poll: %s", strerror(errno));
            result = 1;
            break;
        }

        for (size_t i = 0; i < count; i++) {
            if (fds[i].revents == 0) {
                continue;
            }

            monitor_device *device = &devices[i];
            struct input_event events[64];
            for (;;) {
                ssize_t bytes = read(device->fd, events, sizeof(events));
                if (bytes < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }
                if (bytes == 0) {
                    break;
                }

                size_t received = (size_t)bytes / sizeof(events[0]);
                for (size_t e = 0; e < received; e++) {
                    if (events[e].type == EV_SYN && events[e].code == SYN_REPORT) {
                        monitor_flush(device, started, now_ns());
                    } else if (device->frame_length < MAX_FRAME_EVENTS) {
                        device->frame[device->frame_length++] = events[e];
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < count; i++) {
        close(devices[i].fd);
        filter_destroy(devices[i].flt);
    }
    return result;
}

/* ------------------------------------------------------------------ main -- */

static void print_usage(FILE *stream)
{
    fprintf(stream,
            "g915fix %s - Linux keyboard chatter filter (port of G915-Stutter-Fix %s)\n"
            "\n"
            "Usage: g915fix [options]\n"
            "\n"
            "  --config PATH        read settings from PATH (default: /etc/g915fix.conf,\n"
            "                       then ~/.config/g915fix/config, then built-ins)\n"
            "  --device PATH        attach this exact device (repeatable; disables --match)\n"
            "  --match TEXT         device name substring (default: G915)\n"
            "  --mode MODE          repress (default) or release\n"
            "  --threshold MS       debounce window in milliseconds (default: 28)\n"
            "  --exclude LIST       comma-separated keys never filtered\n"
            "  --stats-file PATH    live heatmap stats file (default: off; auto = tmpfs)\n"
            "  --no-stats           do not write the live stats file (the default)\n"
            "  --game-process LIST  switch mode while a matching process runs (comma-separated)\n"
            "  --game-mode MODE     mode during a game: off (default), release, repress\n"
            "  --burst-bypass       pass machine-speed bursts (YubiKey and similar)\n"
            "  --led, --no-led      mirror CapsLock/NumLock LEDs (default: on)\n"
            "  --any-keyboard       also attach matching devices without a space bar\n"
            "                       (prefer --device; combo devices expose mice too)\n"
            "  --debug              log every filtered event\n"
            "  --quiet              only warnings and errors\n"
            "  --list               list input devices and exit\n"
            "  --monitor            show raw events and what would be filtered\n"
            "  --version            print the version and exit\n"
            "  --help               this text\n"
            "\n"
            "Modes: 'repress' drops the phantom second press (double letters, spaces).\n"
            "       'release' withholds a phantom release (held Ctrl/Shift, movement keys).\n",
            G915FIX_VERSION, ORIGINAL_VERSION);
}

static bool parse_cli(int argc, char **argv, cli_options *cli)
{
    memset(cli, 0, sizeof(*cli));

    enum {
        OPT_CONFIG = 1000,
        OPT_DEVICE,
        OPT_MATCH,
        OPT_MODE,
        OPT_THRESHOLD,
        OPT_EXCLUDE,
        OPT_STATS_FILE,
        OPT_NO_STATS,
        OPT_GAME_PROCESS,
        OPT_GAME_MODE,
        OPT_BURST,
        OPT_LED,
        OPT_NO_LED,
        OPT_ANY_KEYBOARD,
        OPT_DEBUG,
        OPT_QUIET,
        OPT_LIST,
        OPT_MONITOR,
        OPT_VERSION,
        OPT_HELP
    };

    static const struct option options[] = {
        {"config", required_argument, NULL, OPT_CONFIG},
        {"device", required_argument, NULL, OPT_DEVICE},
        {"match", required_argument, NULL, OPT_MATCH},
        {"mode", required_argument, NULL, OPT_MODE},
        {"threshold", required_argument, NULL, OPT_THRESHOLD},
        {"exclude", required_argument, NULL, OPT_EXCLUDE},
        {"stats-file", required_argument, NULL, OPT_STATS_FILE},
        {"no-stats", no_argument, NULL, OPT_NO_STATS},
        {"game-process", required_argument, NULL, OPT_GAME_PROCESS},
        {"game-mode", required_argument, NULL, OPT_GAME_MODE},
        {"burst-bypass", no_argument, NULL, OPT_BURST},
        {"led", no_argument, NULL, OPT_LED},
        {"no-led", no_argument, NULL, OPT_NO_LED},
        {"any-keyboard", no_argument, NULL, OPT_ANY_KEYBOARD},
        {"debug", no_argument, NULL, OPT_DEBUG},
        {"verbose", no_argument, NULL, OPT_DEBUG},
        {"quiet", no_argument, NULL, OPT_QUIET},
        {"list", no_argument, NULL, OPT_LIST},
        {"monitor", no_argument, NULL, OPT_MONITOR},
        {"version", no_argument, NULL, OPT_VERSION},
        {"help", no_argument, NULL, OPT_HELP},
        {NULL, 0, NULL, 0}};

    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
        case OPT_CONFIG:
            cli->config_path = optarg;
            cli->config_explicit = true;
            break;
        case OPT_DEVICE:
            if (cli->device_count < MAX_CLI_DEVICES) {
                cli->devices[cli->device_count++] = optarg;
            }
            break;
        case OPT_MATCH:
            cli->match = optarg;
            cli->match_set = true;
            break;
        case OPT_MODE:
            cli->mode = optarg;
            cli->mode_set = true;
            break;
        case OPT_THRESHOLD: {
            char *end = NULL;
            errno = 0;
            double value = strtod(optarg, &end);
            if (errno != 0 || end == optarg || *end != '\0' || value <= 0.0) {
                fprintf(stderr, "g915fix: invalid --threshold '%s'\n", optarg);
                return false;
            }
            cli->threshold_ms = value;
            cli->threshold_set = true;
            break;
        }
        case OPT_EXCLUDE:
            if (cli->exclude_count < MAX_CLI_EXCLUDES) {
                cli->excludes[cli->exclude_count++] = optarg;
            }
            break;
        case OPT_STATS_FILE:
            cli->stats_file = optarg;
            cli->stats_file_set = true;
            break;
        case OPT_NO_STATS:
            cli->stats_file = "none";
            cli->stats_file_set = true;
            break;
        case OPT_GAME_PROCESS:
            if (cli->game_process_count < 8) {
                cli->game_processes[cli->game_process_count++] = optarg;
            }
            break;
        case OPT_GAME_MODE:
            cli->game_mode = optarg;
            cli->game_mode_set = true;
            break;
        case OPT_BURST:
            cli->burst_bypass = true;
            cli->burst_set = true;
            break;
        case OPT_LED:
            cli->led_sync = true;
            cli->led_set = true;
            break;
        case OPT_NO_LED:
            cli->led_sync = false;
            cli->led_set = true;
            break;
        case OPT_ANY_KEYBOARD:
            cli->keyboard_only = false;
            cli->keyboard_set = true;
            break;
        case OPT_DEBUG:
            cli->debug = true;
            break;
        case OPT_QUIET:
            cli->quiet = true;
            break;
        case OPT_LIST:
            cli->list = true;
            break;
        case OPT_MONITOR:
            cli->monitor = true;
            break;
        case OPT_VERSION:
            cli->version = true;
            break;
        case OPT_HELP:
            cli->help = true;
            break;
        default:
            return false;
        }
    }

    if (optind < argc) {
        fprintf(stderr, "g915fix: unexpected argument '%s'\n", argv[optind]);
        return false;
    }
    return true;
}

static const char *default_config_path(void)
{
    const char *env = getenv("G915FIX_CONFIG");
    if (env != NULL && env[0] != '\0') {
        return env;
    }

    static char path[PATH_MAX];
    if (access("/etc/g915fix.conf", R_OK) == 0) {
        return "/etc/g915fix.conf";
    }

    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg != NULL && xdg[0] != '\0') {
        snprintf(path, sizeof(path), "%s/g915fix/config", xdg);
    } else {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            return NULL;
        }
        snprintf(path, sizeof(path), "%s/.config/g915fix/config", home);
    }

    if (access(path, R_OK) == 0) {
        return path;
    }
    return NULL;
}

static void apply_cli_overrides(runtime *rt, const cli_options *cli)
{
    config *cfg = &rt->cfg;

    if (cli->mode_set) {
        if (!config_parse_mode(cli->mode, &cfg->mode)) {
            log_msg(LOG_WARN, "unknown mode '%s'; keeping %s", cli->mode,
                    config_mode_name(cfg->mode));
        }
    }
    if (cli->threshold_set) {
        cfg->threshold_ms = cli->threshold_ms;
    }
    if (cli->match_set) {
        config_set_match(cfg, cli->match);
    }
    if (cli->stats_file_set) {
        config_set_stats_file(cfg, cli->stats_file);
    }
    for (size_t i = 0; i < cli->game_process_count; i++) {
        config_add_game_process_list(cfg, cli->game_processes[i]);
    }
    if (cli->game_mode_set) {
        if (!config_parse_mode(cli->game_mode, &cfg->game_mode)) {
            log_msg(LOG_WARN, "unknown game mode '%s'; keeping %s", cli->game_mode,
                    config_mode_name(cfg->game_mode));
        }
    }
    for (size_t i = 0; i < cli->device_count; i++) {
        config_add_device(cfg, cli->devices[i]);
    }
    for (size_t i = 0; i < cli->exclude_count; i++) {
        config_add_exclude_list(cfg, cli->excludes[i]);
    }
    if (cli->burst_set) {
        cfg->burst_bypass = cli->burst_bypass;
    }
    if (cli->led_set) {
        cfg->led_sync = cli->led_sync;
    }
    if (cli->keyboard_set) {
        cfg->keyboard_only = cli->keyboard_only;
    }

    if (cli->debug) {
        cfg->level = LOG_DEBUG;
    } else if (cli->quiet && cfg->level > LOG_WARN) {
        cfg->level = LOG_WARN;
    }
}

static void install_signal_handlers(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0; // no SA_RESTART: poll() must wake for SIGTERM
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGUSR1, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static uint64_t next_wakeup(runtime *rt, uint64_t now)
{
    uint64_t wake = rt->next_scan_ns;
    if (rt->next_summary_ns < wake) {
        wake = rt->next_summary_ns;
    }
    if (rt->stats_enabled) {
        if (rt->stats_dirty && rt->next_stats_write_ns < wake) {
            wake = rt->next_stats_write_ns;
        }
        if (rt->next_stats_heartbeat_ns < wake) {
            wake = rt->next_stats_heartbeat_ns;
        }
    }
    if (rt->cfg.game_process_count > 0 && rt->next_game_scan_ns > 0 &&
        rt->next_game_scan_ns < wake) {
        wake = rt->next_game_scan_ns;
    }

    for (size_t i = 0; i < rt->proxy_count; i++) {
        uint64_t deadline;
        if (filter_next_deadline(rt->proxies[i].flt, &deadline) && deadline < wake) {
            wake = deadline;
        }
        if (rt->proxies[i].next_led_poll_ns < wake) {
            wake = rt->proxies[i].next_led_poll_ns;
        }
    }

    if (wake < now) {
        return 0;
    }
    return wake;
}

static int run_daemon(runtime *rt)
{
    log_msg(LOG_INFO,
            "g915fix %s: mode=%s threshold=%0.1f ms match=\"%s\" burst=%s led=%s",
            G915FIX_VERSION, config_mode_name(rt->cfg.mode), rt->cfg.threshold_ms,
            rt->cfg.match, rt->cfg.burst_bypass ? "on" : "off",
            rt->cfg.led_sync ? "on" : "off");

    start_stats(rt);
    if (rt->cfg.game_process_count > 0) {
        log_msg(LOG_INFO, "game detection: %zu process name(s), game mode=%s",
                rt->cfg.game_process_count, config_mode_name(rt->cfg.game_mode));
        update_game_state(rt, true);
        rt->next_game_scan_ns = now_ns() + GAME_SCAN_INTERVAL_NS;
    }
    rt->next_scan_ns = now_ns();
    rt->next_summary_ns = now_ns() + SUMMARY_INTERVAL_NS;

    while (!stop_requested) {
        uint64_t now = now_ns();

        if (now >= rt->next_scan_ns) {
            scan_devices(rt);
            rt->next_scan_ns = now + (rt->proxy_count > 0 ? SCAN_INTERVAL_NS
                                                          : IDLE_SCAN_INTERVAL_NS);
        }
        if (rt->cfg.game_process_count > 0 && now >= rt->next_game_scan_ns) {
            update_game_state(rt, false);
            rt->next_game_scan_ns = now + GAME_SCAN_INTERVAL_NS;
        }

        struct pollfd fds[MAX_PROXIES];
        for (size_t i = 0; i < rt->proxy_count; i++) {
            fds[i].fd = rt->proxies[i].fd;
            fds[i].events = POLLIN;
            fds[i].revents = 0;
        }

        uint64_t wake = next_wakeup(rt, now);
        int timeout_ms = -1;
        if (wake > 0) {
            uint64_t delta = wake > now ? wake - now : 0;
            timeout_ms = (int)((delta + 999999ULL) / 1000000ULL);
            if (timeout_ms > 1000) {
                timeout_ms = 1000;
            }
        }

        int ready = poll(fds, rt->proxy_count, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_msg(LOG_ERROR, "poll: %s", strerror(errno));
            break;
        }

        // Read every ready device before expiring any deferred release: a
        // bounce that arrived in the same batch must be able to cancel it.
        bool alive[MAX_PROXIES];
        for (size_t i = 0; i < rt->proxy_count; i++) {
            alive[i] = true;
            if (ready == 0 || fds[i].revents == 0) {
                continue;
            }
            if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                alive[i] = false;
            }
            if (fds[i].revents & POLLIN) {
                if (!read_proxy(rt, &rt->proxies[i])) {
                    alive[i] = false;
                }
            } else if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                // Try one read so a final batch is not lost.
                (void)read_proxy(rt, &rt->proxies[i]);
                alive[i] = false;
            }
        }

        uint64_t after = now_ns();
        // Walk backwards so removing a dead proxy cannot move an unvisited
        // entry into the slot we already inspected.
        for (size_t remaining = rt->proxy_count; remaining > 0; remaining--) {
            size_t i = remaining - 1;
            if (!alive[i]) {
                remove_proxy(rt, i);
                continue;
            }
            expire_deferred(&rt->proxies[i], after);
            if (rt->proxies[i].next_led_poll_ns <= after) {
                if (rt->cfg.led_sync) {
                    sync_leds(&rt->proxies[i]);
                }
                rt->proxies[i].next_led_poll_ns = after + LED_POLL_NS;
            }
        }

        if (rt->stats_enabled) {
            bool heartbeat = after >= rt->next_stats_heartbeat_ns;
            if ((rt->stats_dirty || heartbeat) && after >= rt->next_stats_write_ns) {
                (void)write_stats(rt);
                rt->stats_dirty = false;
                rt->next_stats_write_ns = after + STATS_WRITE_INTERVAL_NS;
                if (heartbeat) {
                    rt->next_stats_heartbeat_ns = after + STATS_HEARTBEAT_NS;
                }
            }
        }

        if (stats_requested) {
            stats_requested = 0;
            log_summary(rt, true);
            log_msg(LOG_INFO, "running: %zu device(s) attached, %llu filtered so far this minute",
                    rt->proxy_count, (unsigned long long)rt->filtered_total);
        }

        if (after >= rt->next_summary_ns) {
            log_summary(rt, false);
            rt->next_summary_ns = after + SUMMARY_INTERVAL_NS;
        }
    }

    while (rt->proxy_count > 0) {
        remove_proxy(rt, rt->proxy_count - 1);
    }
    if (rt->stats_enabled) {
        (void)write_stats(rt);
    }
    return 0;
}

int main(int argc, char **argv)
{
    cli_options cli;
    if (!parse_cli(argc, argv, &cli)) {
        print_usage(stderr);
        return 2;
    }

    if (cli.help) {
        print_usage(stdout);
        return 0;
    }
    if (cli.version) {
        printf("g915fix %s (Linux port of G915-Stutter-Fix %s)\n", G915FIX_VERSION,
               ORIGINAL_VERSION);
        return 0;
    }

    runtime *rt = calloc(1, sizeof(*rt));
    if (rt == NULL) {
        fprintf(stderr, "g915fix: out of memory\n");
        return 1;
    }
    config_init(&rt->cfg);

    const char *config_path = cli.config_path;
    if (config_path == NULL) {
        config_path = default_config_path();
    }
    if (config_path != NULL) {
        if (!config_load(&rt->cfg, config_path, cli.config_explicit)) {
            config_free(&rt->cfg);
            free(rt);
            return 1;
        }
        log_set_level(rt->cfg.level);
    }

    apply_cli_overrides(rt, &cli);
    log_set_level(rt->cfg.level);

    if (cli.list) {
        list_devices(&rt->cfg);
        config_free(&rt->cfg);
        free(rt);
        return 0;
    }

    install_signal_handlers();

    int result;
    if (cli.monitor) {
        result = run_monitor(rt);
    } else {
        result = run_daemon(rt);
    }

    config_free(&rt->cfg);
    free(rt);
    return result;
}
