#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define TOUCHD_VERSION "0.4.0"
#define DEFAULT_SCROLL_SCALE 3.0
#define DEFAULT_EDGE_WIDTH_MM 12.0
#define MAX_FRAME_EVENTS 256
#define MAX_MT_SLOTS 64
#define READ_BATCH_EVENTS 64
/* Scroll amounts are Q32.32 fixed point, in REL_WHEEL_HI_RES units. */
#define SCROLL_ONE (INT64_C(1) << 32)
#define TICK_US 4000                /* output pacing: 250 Hz */
#define MIN_FRAME_US 4000
#define MAX_FRAME_US 16000          /* bounds the added latency */

#define BITS_PER_LONG (sizeof(unsigned long) * 8U)
#define NBITS(n) (((n) + BITS_PER_LONG - 1U) / BITS_PER_LONG)

static volatile sig_atomic_t g_running = 1;

struct mt_slot {
    int tracking_id;
    int x;
    int y;
    bool active;
    bool have_x;
    bool have_y;
};

enum gesture_mode {
    GESTURE_IDLE,
    GESTURE_POINTER,
    GESTURE_EDGE_SCROLL,
    GESTURE_MULTITOUCH,
};

struct options {
    const char *device;
    double scroll_scale;
    double edge_width_mm;
    bool natural_scroll;
    bool smooth;
    bool debug;
    bool list_devices;
};

struct touchd {
    int source_fd;
    int touch_uinput_fd;
    int wheel_uinput_fd;
    char source_path[256];
    char source_name[256];
    struct input_id source_id;
    struct input_absinfo slot_info;
    struct input_absinfo x_info;
    int slot_min;
    int slot_max;
    int current_slot;
    int edge_width_units;
    int edge_threshold;
    struct mt_slot slots[MAX_MT_SLOTS];
    enum gesture_mode gesture_mode;
    bool scroll_anchor_valid;
    int scroll_anchor_y;
    int scroll_anchor_id;
    int64_t scroll_pending;     /* Q32.32, not yet written out */
    int64_t scroll_scale_q;     /* Q32.32 copy of scroll_scale */
    int ticks_left;
    int timer_fd;
    int64_t last_scroll_us;     /* source timestamp of the last movement */
    int64_t frame_us;           /* source timestamp of the current frame */
    bool smooth;
    int legacy_wheel_accum;
    double scroll_scale;
    double edge_width_mm;
    bool natural_scroll;
    bool debug;
};

static void on_signal(int signo)
{
    (void)signo;
    g_running = 0;
}



static bool bit_is_set(const unsigned long *bits, unsigned int bit)
{
    return (bits[bit / BITS_PER_LONG] & (1UL << (bit % BITS_PER_LONG))) != 0;
}

static void log_errno(const char *what)
{
    fprintf(stderr, "touchd: %s: %s\n", what, strerror(errno));
}

static void debug_log(const struct touchd *td, const char *message)
{
    if (td->debug)
        fprintf(stderr, "touchd: debug: %s\n", message);
}

static void usage(FILE *stream, const char *argv0)
{
    fprintf(stream,
        "touchd %s - userspace multitouch touchpad gesture daemon\n\n"
        "Usage: %s [options]\n\n"
        "Options:\n"
        "  --device PATH       evdev node, or 'auto' (default: auto)\n"
        "  --scroll-scale N    high-resolution scroll units per ABS unit (default: %.1f)\n"
        "  --edge-width-mm N   width of each side scroll zone in mm (default: %.1f)\n"
        "  --natural-scroll    reverse the conventional scroll direction\n"
        "  --no-smooth         write each movement at once, without 250 Hz pacing\n"
        "  --debug             print diagnostic messages\n"
        "  --list-devices      list compatible touchpads and exit\n"
        "  --version           print version\n"
        "  --help              show this help\n\n"
        "Auto-discovery scans /dev/input/event* and selects a device by its\n"
        "multitouch axes, touch/button capabilities, and input properties.\n",
        TOUCHD_VERSION, argv0, DEFAULT_SCROLL_SCALE, DEFAULT_EDGE_WIDTH_MM);
}

static int parse_options(int argc, char **argv, struct options *opts)
{
    *opts = (struct options) {
        .device = "auto",
        .scroll_scale = DEFAULT_SCROLL_SCALE,
        .edge_width_mm = DEFAULT_EDGE_WIDTH_MM,
        .natural_scroll = false,
        .smooth = true,
        .debug = false,
        .list_devices = false,
    };

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout, argv[0]);
            exit(EXIT_SUCCESS);
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("touchd %s\n", TOUCHD_VERSION);
            exit(EXIT_SUCCESS);
        } else if (strcmp(argv[i], "--debug") == 0) {
            opts->debug = true;
        } else if (strcmp(argv[i], "--list-devices") == 0) {
            opts->list_devices = true;
        } else if (strcmp(argv[i], "--edge-width-mm") == 0 && i + 1 < argc) {
            char *end = NULL;
            errno = 0;
            double value = strtod(argv[++i], &end);
            if (errno != 0 || end == argv[i] || *end != '\0' || !isfinite(value) ||
                value < 2.0 || value > 30.0) {
                fprintf(stderr, "touchd: invalid --edge-width-mm (expected 2..30)\n");
                return -1;
            }
            opts->edge_width_mm = value;
        } else if (strcmp(argv[i], "--no-smooth") == 0) {
            opts->smooth = false;
        } else if (strcmp(argv[i], "--natural-scroll") == 0) {
            opts->natural_scroll = true;
        } else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            opts->device = argv[++i];
        } else if (strcmp(argv[i], "--scroll-scale") == 0 && i + 1 < argc) {
            char *end = NULL;
            errno = 0;
            double value = strtod(argv[++i], &end);
            if (errno != 0 || end == argv[i] || *end != '\0' || !isfinite(value) ||
                value < 0.05 || value > 50.0) {
                fprintf(stderr, "touchd: invalid --scroll-scale (expected 0.05..50)\n");
                return -1;
            }
            opts->scroll_scale = value;
        } else {
            fprintf(stderr, "touchd: unknown or incomplete option: %s\n", argv[i]);
            usage(stderr, argv[0]);
            return -1;
        }
    }
    return 0;
}

static bool name_has_touchpad_hint(const char *name)
{
    return strcasestr(name, "touchpad") != NULL ||
           strcasestr(name, "trackpad") != NULL ||
           strcasestr(name, "clickpad") != NULL;
}

static unsigned long event_node_number(const char *path)
{
    const char *base = strrchr(path, '/');
    base = base != NULL ? base + 1 : path;
    if (strncmp(base, "event", 5) != 0)
        return ULONG_MAX;

    char *end = NULL;
    errno = 0;
    unsigned long number = strtoul(base + 5, &end, 10);
    if (errno != 0 || end == base + 5 || *end != '\0')
        return ULONG_MAX;
    return number;
}

/*
 * Recognize a touchpad from its evdev protocol rather than a fixed USB/I2C
 * vendor/product ID or event-node number.  The mandatory MT slot protocol
 * excludes ordinary mice; BTN_TOUCH plus pointer/buttonpad properties and
 * the absence of INPUT_PROP_DIRECT distinguish touchpads from touchscreens.
 */
static bool inspect_touchpad(int fd, char *name_out, size_t name_size,
                             struct input_id *id_out, int *score_out)
{
    struct input_id id;
    char name[256] = {0};
    unsigned long abs_bits[NBITS(ABS_MAX + 1)] = {0};
    unsigned long key_bits[NBITS(KEY_MAX + 1)] = {0};
    unsigned long prop_bits[NBITS(INPUT_PROP_MAX + 1)] = {0};

    if (ioctl(fd, EVIOCGID, &id) < 0 ||
        ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0 ||
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0 ||
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
        return false;

    (void)ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits);

    /* Never select touchd's own virtual touchpad if it is still present. */
    if (strcasestr(name, "touchd virtual") != NULL)
        return false;

    if (bit_is_set(prop_bits, INPUT_PROP_DIRECT) ||
        bit_is_set(prop_bits, INPUT_PROP_POINTING_STICK))
        return false;

    const bool has_mt_protocol =
        bit_is_set(abs_bits, ABS_MT_SLOT) &&
        bit_is_set(abs_bits, ABS_MT_TRACKING_ID) &&
        bit_is_set(abs_bits, ABS_MT_POSITION_X) &&
        bit_is_set(abs_bits, ABS_MT_POSITION_Y);
    const bool has_touch_and_click =
        bit_is_set(key_bits, BTN_TOUCH) && bit_is_set(key_bits, BTN_LEFT);
    const bool has_pointer_property =
        bit_is_set(prop_bits, INPUT_PROP_POINTER) ||
        bit_is_set(prop_bits, INPUT_PROP_BUTTONPAD) ||
        bit_is_set(prop_bits, INPUT_PROP_SEMI_MT);
    const bool named_as_touchpad = name_has_touchpad_hint(name);

    if (!has_mt_protocol || !has_touch_and_click ||
        (!has_pointer_property && !named_as_touchpad) ||
        (strcasestr(name, "mouse") != NULL && !named_as_touchpad))
        return false;

    struct input_absinfo slot_info;
    if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slot_info) < 0 ||
        slot_info.maximum < slot_info.minimum ||
        slot_info.maximum - slot_info.minimum + 1 > MAX_MT_SLOTS)
        return false;

    int score = 0;
    if (strcasestr(name, "touchpad") != NULL)
        score += 100;
    else if (strcasestr(name, "trackpad") != NULL)
        score += 95;
    else if (strcasestr(name, "clickpad") != NULL)
        score += 90;
    if (bit_is_set(prop_bits, INPUT_PROP_BUTTONPAD))
        score += 30;
    if (bit_is_set(prop_bits, INPUT_PROP_POINTER))
        score += 20;
    if (bit_is_set(prop_bits, INPUT_PROP_SEMI_MT))
        score += 5;
    if (bit_is_set(key_bits, BTN_TOOL_FINGER))
        score += 10;
    if (bit_is_set(key_bits, BTN_TOOL_DOUBLETAP))
        score += 2;
    if (bit_is_set(key_bits, BTN_TOOL_TRIPLETAP))
        score += 2;

    snprintf(name_out, name_size, "%s", name);
    *id_out = id;
    *score_out = score;
    return true;
}

static int open_touchpad_device(const char *path, char *name_out, size_t name_size,
                                struct input_id *id_out, int *score_out)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;

    if (!inspect_touchpad(fd, name_out, name_size, id_out, score_out)) {
        close(fd);
        errno = ENODEV;
        return -1;
    }
    return fd;
}

static int discover_device(char *path_out, size_t path_size, char *name_out,
                           size_t name_size, struct input_id *id_out,
                           int *score_out)
{
    DIR *dir = opendir("/dev/input");
    if (dir == NULL)
        return -1;

    struct dirent *entry;
    int best_fd = -1;
    int best_score = -1;
    unsigned long best_number = ULONG_MAX;
    int denied_errno = 0;

    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "event", 5) != 0)
            continue;

        char path[256];
        if (snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name) >= (int)sizeof(path))
            continue;

        char candidate_name[256] = {0};
        struct input_id candidate_id = {0};
        int candidate_score = 0;
        int candidate_fd = open_touchpad_device(path, candidate_name,
                                                sizeof(candidate_name),
                                                &candidate_id, &candidate_score);
        if (candidate_fd < 0) {
            if (errno == EACCES || errno == EPERM)
                denied_errno = errno;
            continue;
        }

        unsigned long candidate_number = event_node_number(path);
        bool better = best_fd < 0 || candidate_score > best_score ||
                      (candidate_score == best_score && candidate_number < best_number);
        if (better) {
            if (best_fd >= 0)
                close(best_fd);
            best_fd = candidate_fd;
            best_score = candidate_score;
            best_number = candidate_number;
            snprintf(path_out, path_size, "%s", path);
            snprintf(name_out, name_size, "%s", candidate_name);
            *id_out = candidate_id;
        } else {
            close(candidate_fd);
        }
    }

    closedir(dir);
    if (best_fd < 0) {
        errno = denied_errno != 0 ? denied_errno : ENODEV;
        return -1;
    }
    *score_out = best_score;
    return best_fd;
}

static int list_touchpad_devices(void)
{
    DIR *dir = opendir("/dev/input");
    if (dir == NULL) {
        log_errno("opening /dev/input");
        return EXIT_FAILURE;
    }

    struct dirent *entry;
    unsigned int count = 0;
    int best_score = -1;
    unsigned long best_number = ULONG_MAX;
    char best_path[256] = {0};
    int denied_errno = 0;

    puts("touchd: scanning /dev/input/event* for compatible multitouch touchpads");
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "event", 5) != 0)
            continue;

        char path[256];
        if (snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name) >= (int)sizeof(path))
            continue;

        char name[256] = {0};
        struct input_id id = {0};
        int score = 0;
        int fd = open_touchpad_device(path, name, sizeof(name), &id, &score);
        if (fd < 0) {
            if (errno == EACCES || errno == EPERM)
                denied_errno = errno;
            continue;
        }
        close(fd);

        printf("  candidate: %-24s score=%d id=%04x:%04x bus=%04x  %s\n",
               path, score, id.vendor, id.product, id.bustype, name);
        count++;

        unsigned long number = event_node_number(path);
        if (score > best_score || (score == best_score && number < best_number)) {
            best_score = score;
            best_number = number;
            snprintf(best_path, sizeof(best_path), "%s", path);
        }
    }
    closedir(dir);

    if (count == 0 && denied_errno != 0) {
        fprintf(stderr, "touchd: cannot inspect input devices: %s (try sudo)\n",
                strerror(denied_errno));
        return EXIT_FAILURE;
    }
    if (count == 0) {
        puts("touchd: no compatible touchpads found");
        return EXIT_FAILURE;
    }

    printf("touchd: auto would select %s (score %d)\n", best_path, best_score);
    if (count > 1)
        puts("touchd: multiple candidates found; use --device PATH to select a different one");
    return EXIT_SUCCESS;
}

static int open_source(struct touchd *td, const char *device, int *match_score)
{
    if (strcmp(device, "auto") == 0) {
        td->source_fd = discover_device(td->source_path, sizeof(td->source_path),
                                        td->source_name, sizeof(td->source_name),
                                        &td->source_id, match_score);
        return td->source_fd;
    }

    td->source_fd = open_touchpad_device(device, td->source_name,
                                         sizeof(td->source_name),
                                         &td->source_id, match_score);
    if (td->source_fd >= 0)
        snprintf(td->source_path, sizeof(td->source_path), "%s", device);
    return td->source_fd;
}

static int set_uinput_event_bit(int fd, unsigned int type)
{
    return ioctl(fd, UI_SET_EVBIT, (int)type);
}

static int create_touchpad_uinput(struct touchd *td)
{
    int fd = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;

    unsigned long ev_bits[NBITS(EV_MAX + 1)] = {0};
    if (ioctl(td->source_fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0)
        goto fail;

    const unsigned int event_types[] = { EV_KEY, EV_ABS, EV_MSC, EV_REL };
    for (size_t i = 0; i < sizeof(event_types) / sizeof(event_types[0]); i++) {
        unsigned int type = event_types[i];
        if (!bit_is_set(ev_bits, type))
            continue;
        if (set_uinput_event_bit(fd, type) < 0)
            goto fail;
    }

    if (bit_is_set(ev_bits, EV_KEY)) {
        unsigned long bits[NBITS(KEY_MAX + 1)] = {0};
        if (ioctl(td->source_fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) < 0)
            goto fail;
        for (unsigned int code = 0; code <= KEY_MAX; code++)
            if (bit_is_set(bits, code) && ioctl(fd, UI_SET_KEYBIT, (int)code) < 0)
                goto fail;
    }

    if (bit_is_set(ev_bits, EV_ABS)) {
        unsigned long bits[NBITS(ABS_MAX + 1)] = {0};
        if (ioctl(td->source_fd, EVIOCGBIT(EV_ABS, sizeof(bits)), bits) < 0)
            goto fail;
        for (unsigned int code = 0; code <= ABS_MAX; code++) {
            if (!bit_is_set(bits, code))
                continue;
            if (ioctl(fd, UI_SET_ABSBIT, (int)code) < 0)
                goto fail;
            struct input_absinfo absinfo;
            if (ioctl(td->source_fd, EVIOCGABS(code), &absinfo) < 0)
                goto fail;
            struct uinput_abs_setup abs_setup = {
                .code = (uint16_t)code,
                .absinfo = absinfo,
            };
            if (ioctl(fd, UI_ABS_SETUP, &abs_setup) < 0)
                goto fail;
        }
    }

    if (bit_is_set(ev_bits, EV_MSC)) {
        unsigned long bits[NBITS(MSC_MAX + 1)] = {0};
        if (ioctl(td->source_fd, EVIOCGBIT(EV_MSC, sizeof(bits)), bits) < 0)
            goto fail;
        for (unsigned int code = 0; code <= MSC_MAX; code++)
            if (bit_is_set(bits, code) && ioctl(fd, UI_SET_MSCBIT, (int)code) < 0)
                goto fail;
    }

    if (bit_is_set(ev_bits, EV_REL)) {
        unsigned long bits[NBITS(REL_MAX + 1)] = {0};
        if (ioctl(td->source_fd, EVIOCGBIT(EV_REL, sizeof(bits)), bits) < 0)
            goto fail;
        for (unsigned int code = 0; code <= REL_MAX; code++)
            if (bit_is_set(bits, code) && ioctl(fd, UI_SET_RELBIT, (int)code) < 0)
                goto fail;
    }

    unsigned long prop_bits[NBITS(INPUT_PROP_MAX + 1)] = {0};
    if (ioctl(td->source_fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits) >= 0) {
        for (unsigned int prop = 0; prop <= INPUT_PROP_MAX; prop++)
            if (bit_is_set(prop_bits, prop) && ioctl(fd, UI_SET_PROPBIT, (int)prop) < 0)
                goto fail;
    }

    struct uinput_setup setup = {0};
    setup.id = td->source_id;
    snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "touchd virtual touchpad");
    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0)
        goto fail;
    if (ioctl(fd, UI_DEV_CREATE) < 0)
        goto fail;

    td->touch_uinput_fd = fd;
    return fd;

fail:
    {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
}

static int create_wheel_uinput(struct touchd *td)
{
    int fd = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (ioctl(fd, UI_SET_EVBIT, EV_REL) < 0 ||
        ioctl(fd, UI_SET_RELBIT, REL_WHEEL_HI_RES) < 0 ||
        ioctl(fd, UI_SET_RELBIT, REL_WHEEL) < 0 ||
        ioctl(fd, UI_SET_RELBIT, REL_X) < 0 ||
        ioctl(fd, UI_SET_RELBIT, REL_Y) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) < 0 ||
        ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_POINTER) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    struct uinput_setup setup = {0};
    setup.id.bustype = BUS_VIRTUAL;
    setup.id.vendor = 0x0001;
    setup.id.product = 0x0001;
    setup.id.version = 1;
    snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "touchd virtual scroll wheel");
    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    td->wheel_uinput_fd = fd;
    return fd;
}

static int write_events(int fd, const struct input_event *events, size_t count)
{
    const unsigned char *data = (const unsigned char *)events;
    size_t remaining = count * sizeof(*events);
    while (remaining > 0) {
        ssize_t written = write(fd, data, remaining);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (written == 0) {
            errno = EIO;
            return -1;
        }
        data += (size_t)written;
        remaining -= (size_t)written;
    }
    return 0;
}

static struct input_event make_event(unsigned int type, unsigned int code, int value)
{
    struct input_event ev = {0};
    ev.type = (uint16_t)type;
    ev.code = (uint16_t)code;
    ev.value = value;
    return ev;
}

static void emit_cancelled_contacts(struct touchd *td)
{
    struct input_event out[(MAX_MT_SLOTS * 2) + 8];
    size_t n = 0;
    for (int slot = td->slot_min; slot <= td->slot_max; slot++) {
        struct mt_slot *s = &td->slots[slot - td->slot_min];
        if (!s->active)
            continue;
        out[n++] = make_event(EV_ABS, ABS_MT_SLOT, slot);
        out[n++] = make_event(EV_ABS, ABS_MT_TRACKING_ID, -1);
    }
    out[n++] = make_event(EV_KEY, BTN_TOUCH, 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_FINGER, 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_DOUBLETAP, 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_TRIPLETAP, 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_QUADTAP, 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_QUINTTAP, 0);
    out[n++] = make_event(EV_SYN, SYN_REPORT, 0);
    (void)write_events(td->touch_uinput_fd, out, n);
}

static void emit_restored_contacts(struct touchd *td)
{
    struct input_event out[(MAX_MT_SLOTS * 4) + 12];
    size_t n = 0;
    int count = 0;
    int first_x = 0;
    int first_y = 0;
    bool first_valid = false;

    for (int slot = td->slot_min; slot <= td->slot_max; slot++) {
        struct mt_slot *s = &td->slots[slot - td->slot_min];
        if (!s->active)
            continue;
        if (!first_valid && s->have_x && s->have_y) {
            first_x = s->x;
            first_y = s->y;
            first_valid = true;
        }
        count++;
        out[n++] = make_event(EV_ABS, ABS_MT_SLOT, slot);
        out[n++] = make_event(EV_ABS, ABS_MT_TRACKING_ID, s->tracking_id);
        if (s->have_x)
            out[n++] = make_event(EV_ABS, ABS_MT_POSITION_X, s->x);
        if (s->have_y)
            out[n++] = make_event(EV_ABS, ABS_MT_POSITION_Y, s->y);
    }

    out[n++] = make_event(EV_KEY, BTN_TOUCH, count > 0 ? 1 : 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_FINGER, count == 1 ? 1 : 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_DOUBLETAP, count == 2 ? 1 : 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_TRIPLETAP, count == 3 ? 1 : 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_QUADTAP, count == 4 ? 1 : 0);
    out[n++] = make_event(EV_KEY, BTN_TOOL_QUINTTAP, count >= 5 ? 1 : 0);
    if (count > 0 && first_valid) {
        out[n++] = make_event(EV_ABS, ABS_X, first_x);
        out[n++] = make_event(EV_ABS, ABS_Y, first_y);
    }
    /* Later source frames may omit ABS_MT_SLOT: leave the virtual device on
     * the same slot as the physical one. */
    out[n++] = make_event(EV_ABS, ABS_MT_SLOT, td->current_slot);
    out[n++] = make_event(EV_SYN, SYN_REPORT, 0);
    (void)write_events(td->touch_uinput_fd, out, n);
}



/* Withheld frames leave the virtual device with old slot values, and the
 * kernel only resends changes, so copy positions and the current slot over. */
static int emit_slot_state(struct touchd *td)
{
    struct input_event out[(MAX_MT_SLOTS * 3) + 2];
    size_t n = 0;

    for (int slot = td->slot_min; slot <= td->slot_max; slot++) {
        const struct mt_slot *s = &td->slots[slot - td->slot_min];
        out[n++] = make_event(EV_ABS, ABS_MT_SLOT, slot);
        if (s->have_x)
            out[n++] = make_event(EV_ABS, ABS_MT_POSITION_X, s->x);
        if (s->have_y)
            out[n++] = make_event(EV_ABS, ABS_MT_POSITION_Y, s->y);
    }
    out[n++] = make_event(EV_ABS, ABS_MT_SLOT, td->current_slot);
    out[n++] = make_event(EV_SYN, SYN_REPORT, 0);
    return write_events(td->touch_uinput_fd, out, n);
}

static int active_slot_count(const struct touchd *td, const struct mt_slot **single)
{
    int count = 0;
    *single = NULL;

    for (int slot = td->slot_min; slot <= td->slot_max; slot++) {
        const struct mt_slot *s = &td->slots[slot - td->slot_min];
        if (!s->active)
            continue;
        count++;
        if (count == 1)
            *single = s;
        else
            *single = NULL;
    }
    return count;
}

static void update_touch_state(struct touchd *td, const struct input_event *ev)
{
    if (ev->type != EV_ABS)
        return;

    if (ev->code == ABS_MT_SLOT) {
        if (ev->value >= td->slot_min && ev->value <= td->slot_max)
            td->current_slot = ev->value;
    } else if (ev->code == ABS_MT_TRACKING_ID) {
        struct mt_slot *slot = &td->slots[td->current_slot - td->slot_min];
        /* Keep x/y: the kernel does not resend a slot value that has not
         * changed, even for a new contact. */
        slot->active = ev->value >= 0;
        slot->tracking_id = slot->active ? ev->value : -1;
    } else if (ev->code == ABS_MT_POSITION_X) {
        struct mt_slot *slot = &td->slots[td->current_slot - td->slot_min];
        slot->x = ev->value;
        slot->have_x = true;
    } else if (ev->code == ABS_MT_POSITION_Y) {
        struct mt_slot *slot = &td->slots[td->current_slot - td->slot_min];
        slot->y = ev->value;
        slot->have_y = true;
    }
}

static bool is_pointer_button(const struct input_event *ev)
{
    return ev->type == EV_KEY && ev->code >= BTN_MOUSE && ev->code <= BTN_TASK;
}

static int emit_scroll(struct touchd *td, int delta_y);
static int flush_scroll(struct touchd *td);

static bool frame_has_pointer_button_press(const struct input_event *frame, size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (is_pointer_button(&frame[i]) && frame[i].value > 0)
            return true;
    return false;
}

static int forward_pointer_buttons(struct touchd *td,
                                   const struct input_event *frame, size_t count)
{
    struct input_event buttons[MAX_FRAME_EVENTS + 1];
    size_t n = 0;

    for (size_t i = 0; i < count; i++)
        if (is_pointer_button(&frame[i]))
            buttons[n++] = frame[i];

    if (n == 0)
        return 0;
    buttons[n++] = make_event(EV_SYN, SYN_REPORT, 0);
    return write_events(td->touch_uinput_fd, buttons, n);
}

static bool is_edge_contact(const struct touchd *td,
                                  const struct mt_slot *slot)
{
    return slot != NULL && slot->have_x &&
           (slot->x >= td->edge_threshold ||
            slot->x < td->x_info.minimum + td->edge_width_units);
}

static void reset_scroll_accumulator(struct touchd *td)
{
    /* A write error here will show up again on the next write. */
    (void)flush_scroll(td);
    td->scroll_anchor_valid = false;
    td->scroll_anchor_id = -1;
    td->last_scroll_us = 0;
    td->legacy_wheel_accum = 0;
}

static int process_edge_scroll(struct touchd *td, const struct mt_slot *single)
{
    if (single == NULL || !single->have_y) {
        td->scroll_anchor_valid = false;
        return 0;
    }

    if (td->scroll_anchor_valid && td->scroll_anchor_id == single->tracking_id) {
        int delta = single->y - td->scroll_anchor_y;
        if (emit_scroll(td, delta) < 0)
            return -1;
    }

    td->scroll_anchor_y = single->y;
    td->scroll_anchor_id = single->tracking_id;
    td->scroll_anchor_valid = true;
    return 0;
}

static int write_wheel(struct touchd *td, int amount)
{
    if (amount == 0)
        return 0;

    td->legacy_wheel_accum += amount;
    int legacy_amount = td->legacy_wheel_accum / 120;
    td->legacy_wheel_accum %= 120;

    struct input_event out[3];
    size_t n = 0;
    if (legacy_amount != 0)
        out[n++] = make_event(EV_REL, REL_WHEEL, legacy_amount);
    out[n++] = make_event(EV_REL, REL_WHEEL_HI_RES, amount);
    out[n++] = make_event(EV_SYN, SYN_REPORT, 0);
    return write_events(td->wheel_uinput_fd, out, n);
}

/* One-shot timer for the next slice; us == 0 disarms it. */
static int arm_timer(struct touchd *td, long us)
{
    if (td->timer_fd < 0)
        return 0;
    struct itimerspec its = { .it_value = { .tv_nsec = us * 1000L } };
    return timerfd_settime(td->timer_fd, 0, &its, NULL);
}

/* Write this tick's share. The last tick takes every whole unit left, and
 * only a fraction below one unit stays behind for the next movement. */
static int step_scroll(struct touchd *td)
{
    if (td->ticks_left <= 0)
        return 0;

    int64_t whole = td->scroll_pending / SCROLL_ONE;
    int64_t bias = whole > 0 ? td->ticks_left - 1 : -(td->ticks_left - 1);
    int64_t slice = whole == 0 ? 0 : (whole + bias) / td->ticks_left;

    td->scroll_pending -= slice * SCROLL_ONE;
    td->ticks_left--;
    if (arm_timer(td, td->ticks_left > 0 ? TICK_US : 0) < 0)
        return -1;
    return write_wheel(td, (int)slice);
}

static int flush_scroll(struct touchd *td)
{
    if (td->ticks_left <= 0)
        return 0;
    td->ticks_left = 1;
    return step_scroll(td);
}

static int emit_scroll(struct touchd *td, int delta_y)
{
    if (delta_y == 0)
        return 0;

    int64_t direction = td->natural_scroll ? 1 : -1;
    td->scroll_pending += direction * (int64_t)delta_y * td->scroll_scale_q;

    /* Spread the movement over one source report interval. */
    int ticks = 1;
    if (td->smooth) {
        int64_t interval = td->frame_us - td->last_scroll_us;
        if (td->last_scroll_us == 0 || interval > MAX_FRAME_US)
            interval = 2 * TICK_US;    /* first movement or after a pause */
        else if (interval < MIN_FRAME_US)
            interval = MIN_FRAME_US;
        ticks = (int)((interval + TICK_US / 2) / TICK_US);
    }
    td->last_scroll_us = td->frame_us;
    td->ticks_left = ticks;
    return step_scroll(td);    /* the first slice goes out immediately */
}

static int process_frame(struct touchd *td, struct input_event *frame, size_t count)
{
    bool button_pressed = frame_has_pointer_button_press(frame, count);
    if (count > 0)
        td->frame_us = (int64_t)frame[count - 1].input_event_sec * 1000000 +
                       (int64_t)frame[count - 1].input_event_usec;

    for (size_t i = 0; i < count; i++)
        update_touch_state(td, &frame[i]);

    const struct mt_slot *single = NULL;
    int fingers = active_slot_count(td, &single);

    switch (td->gesture_mode) {
    case GESTURE_IDLE:
        if (fingers == 0)
            return write_events(td->touch_uinput_fd, frame, count);

        if (fingers > 1) {
            td->gesture_mode = GESTURE_MULTITOUCH;
            return write_events(td->touch_uinput_fd, frame, count);
        }

        /* A click on the edge should remain a normal click/drag interaction. */
        if (button_pressed || !is_edge_contact(td, single)) {
            td->gesture_mode = GESTURE_POINTER;
            return write_events(td->touch_uinput_fd, frame, count);
        }

        td->gesture_mode = GESTURE_EDGE_SCROLL;
        reset_scroll_accumulator(td);
        if (td->debug)
            fprintf(stderr, "touchd: debug: edge scroll gesture started\n");
        /* Anchor on the touchdown frame so the first movement counts. */
        if (process_edge_scroll(td, single) < 0)
            return -1;
        return forward_pointer_buttons(td, frame, count);

    case GESTURE_POINTER:
        if (fingers == 0)
            td->gesture_mode = GESTURE_IDLE;
        else if (fingers > 1)
            td->gesture_mode = GESTURE_MULTITOUCH;
        return write_events(td->touch_uinput_fd, frame, count);

    case GESTURE_MULTITOUCH:
        if (fingers == 0)
            td->gesture_mode = GESTURE_IDLE;
        return write_events(td->touch_uinput_fd, frame, count);

    case GESTURE_EDGE_SCROLL:
        if (fingers == 0) {
            td->gesture_mode = GESTURE_IDLE;
            reset_scroll_accumulator(td);
            if (td->debug)
                fprintf(stderr, "touchd: debug: edge scroll gesture ended\n");
            if (emit_slot_state(td) < 0)
                return -1;
            return forward_pointer_buttons(td, frame, count);
        }

        /* A second finger hands the complete live contact snapshot to libinput.
         * Stay in passthrough mode until every finger has been lifted, so a
         * two-finger gesture never turns into a surprise one-finger scroll. */
        if (fingers > 1) {
            td->gesture_mode = GESTURE_MULTITOUCH;
            reset_scroll_accumulator(td);
            emit_restored_contacts(td);
            return forward_pointer_buttons(td, frame, count);
        }

        /* A physical click in the edge zone takes precedence over scrolling. */
        if (button_pressed) {
            td->gesture_mode = GESTURE_POINTER;
            reset_scroll_accumulator(td);
            emit_restored_contacts(td);
            return forward_pointer_buttons(td, frame, count);
        }

        return process_edge_scroll(td, single);
    }

    return write_events(td->touch_uinput_fd, frame, count);
}

static void restore_gesture_after_resync(struct touchd *td)
{
    const struct mt_slot *single = NULL;
    int fingers = active_slot_count(td, &single);

    td->gesture_mode = GESTURE_IDLE;
    reset_scroll_accumulator(td);

    if (fingers == 1 && is_edge_contact(td, single)) {
        td->gesture_mode = GESTURE_EDGE_SCROLL;
        if (single->have_y) {
            td->scroll_anchor_y = single->y;
            td->scroll_anchor_id = single->tracking_id;
            td->scroll_anchor_valid = true;
        }
        return;
    }

    if (fingers == 1)
        td->gesture_mode = GESTURE_POINTER;
    else if (fingers > 1)
        td->gesture_mode = GESTURE_MULTITOUCH;

    if (fingers > 0)
        emit_restored_contacts(td);
}

static int configure_edge_zone(struct touchd *td)
{
    int range = td->x_info.maximum - td->x_info.minimum + 1;
    if (range < 2) {
        errno = ERANGE;
        return -1;
    }

    double width_units;
    if (td->x_info.resolution > 0) {
        width_units = td->edge_width_mm * (double)td->x_info.resolution;
    } else {
        /* A missing axis resolution is common.  Approximate 120 mm as the
         * physical width and preserve the requested width as a fraction. */
        width_units = (double)range * (td->edge_width_mm / 120.0);
    }

    double max_width = (double)range / 4.0;
    if (width_units > max_width)
        width_units = max_width;
    if (width_units < 1.0)
        width_units = 1.0;

    td->edge_width_units = (int)(width_units + 0.5);
    if (td->edge_width_units >= range)
        td->edge_width_units = range / 4;
    td->edge_threshold = td->x_info.maximum - td->edge_width_units + 1;
    if (td->debug) {
        fprintf(stderr,
                "touchd: debug: edge zones x=%d..%d and %d..%d (%.1f mm each)\n",
                td->x_info.minimum, td->x_info.minimum + td->edge_width_units - 1,
                td->edge_threshold, td->x_info.maximum, td->edge_width_mm);
    }
    return 0;
}

static void initialize_gesture_state(struct touchd *td)
{
    restore_gesture_after_resync(td);
}


static int synchronize_slots(struct touchd *td)
{
    int values[MAX_MT_SLOTS + 1] = { ABS_MT_TRACKING_ID };
    int count = td->slot_max - td->slot_min + 1;
    if (count <= 0 || count > MAX_MT_SLOTS)
        return -1;
    if (ioctl(td->source_fd, EVIOCGMTSLOTS(sizeof(int) * (size_t)(count + 1)), values) < 0)
        return -1;
    for (int i = 0; i < count; i++) {
        struct mt_slot *slot = &td->slots[i];
        slot->tracking_id = values[i + 1];
        slot->active = values[i + 1] >= 0;
    }

    values[0] = ABS_MT_POSITION_X;
    if (ioctl(td->source_fd, EVIOCGMTSLOTS(sizeof(int) * (size_t)(count + 1)), values) == 0) {
        for (int i = 0; i < count; i++) {
            td->slots[i].x = values[i + 1];
            td->slots[i].have_x = true;
        }
    }
    values[0] = ABS_MT_POSITION_Y;
    if (ioctl(td->source_fd, EVIOCGMTSLOTS(sizeof(int) * (size_t)(count + 1)), values) == 0) {
        for (int i = 0; i < count; i++) {
            td->slots[i].y = values[i + 1];
            td->slots[i].have_y = true;
        }
    }
    struct input_absinfo info;
    if (ioctl(td->source_fd, EVIOCGABS(ABS_MT_SLOT), &info) < 0 ||
        info.value < td->slot_min || info.value > td->slot_max)
        return -1;
    td->current_slot = info.value;
    td->scroll_anchor_valid = false;
    return 0;
}

/* Events were lost: release everything on the virtual device first. */
static void begin_resync(struct touchd *td)
{
    emit_cancelled_contacts(td); /* needs the old slot state */
    for (int s = 0; s < MAX_MT_SLOTS; s++) {
        td->slots[s].active = false;
        td->slots[s].tracking_id = -1;
    }
    td->gesture_mode = GESTURE_IDLE;
    reset_scroll_accumulator(td);
}

/* Lost events may include a button release, so read the real button state. */
static int synchronize_buttons(struct touchd *td)
{
    unsigned long keys[NBITS(KEY_MAX + 1)] = {0};
    if (ioctl(td->source_fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
        return -1;

    struct input_event out[BTN_TASK - BTN_MOUSE + 2];
    size_t n = 0;
    for (unsigned int code = BTN_MOUSE; code <= BTN_TASK; code++)
        out[n++] = make_event(EV_KEY, code, bit_is_set(keys, code) ? 1 : 0);
    out[n++] = make_event(EV_SYN, SYN_REPORT, 0);

    return write_events(td->touch_uinput_fd, out, n);
}

static void cleanup(struct touchd *td, bool grabbed)
{
    if (td->source_fd >= 0 && grabbed)
        (void)ioctl(td->source_fd, EVIOCGRAB, 0);
    if (td->timer_fd >= 0) {
        close(td->timer_fd);
        td->timer_fd = -1;
    }
    if (td->wheel_uinput_fd >= 0) {
        (void)ioctl(td->wheel_uinput_fd, UI_DEV_DESTROY);
        close(td->wheel_uinput_fd);
        td->wheel_uinput_fd = -1;
    }
    if (td->touch_uinput_fd >= 0) {
        (void)ioctl(td->touch_uinput_fd, UI_DEV_DESTROY);
        close(td->touch_uinput_fd);
        td->touch_uinput_fd = -1;
    }
    if (td->source_fd >= 0) {
        close(td->source_fd);
        td->source_fd = -1;
    }
}

static int run_daemon(struct touchd *td, const struct options *opts)
{
    td->source_fd = -1;
    td->touch_uinput_fd = -1;
    td->wheel_uinput_fd = -1;
    td->timer_fd = -1;
    td->smooth = opts->smooth;
    td->scroll_scale = opts->scroll_scale;
    td->scroll_scale_q = (int64_t)(opts->scroll_scale * (double)SCROLL_ONE + 0.5);
    td->edge_width_mm = opts->edge_width_mm;
    td->natural_scroll = opts->natural_scroll;
    td->debug = opts->debug;
    td->gesture_mode = GESTURE_IDLE;

    int detection_score = 0;
    if (open_source(td, opts->device, &detection_score) < 0) {
        if (strcmp(opts->device, "auto") == 0)
            fprintf(stderr, "touchd: no supported multitouch touchpad found under /dev/input: %s\n",
                    strerror(errno));
        else
            fprintf(stderr, "touchd: %s is not a supported multitouch touchpad: %s\n",
                    opts->device, strerror(errno));
        return EXIT_FAILURE;
    }

    if (ioctl(td->source_fd, EVIOCGABS(ABS_MT_SLOT), &td->slot_info) < 0) {
        log_errno("querying multitouch slots");
        cleanup(td, false);
        return EXIT_FAILURE;
    }
    td->slot_min = td->slot_info.minimum;
    td->slot_max = td->slot_info.maximum;
    if (ioctl(td->source_fd, EVIOCGABS(ABS_MT_POSITION_X), &td->x_info) < 0) {
        log_errno("querying multitouch X axis");
        cleanup(td, false);
        return EXIT_FAILURE;
    }
    if (td->slot_max < td->slot_min ||
        td->slot_max - td->slot_min + 1 > MAX_MT_SLOTS) {
        fprintf(stderr, "touchd: unsupported slot range %d..%d\n", td->slot_min, td->slot_max);
        cleanup(td, false);
        return EXIT_FAILURE;
    }
    if (configure_edge_zone(td) < 0) {
        log_errno("calculating edge scroll zone");
        cleanup(td, false);
        return EXIT_FAILURE;
    }
    td->current_slot = td->slot_min;
    for (int i = 0; i < MAX_MT_SLOTS; i++)
        td->slots[i].tracking_id = -1;

    if (ioctl(td->source_fd, EVIOCGRAB, 1) < 0) {
        log_errno("grabbing physical touchpad");
        cleanup(td, false);
        return EXIT_FAILURE;
    }
    bool grabbed = true;

    if (synchronize_slots(td) < 0) {
        log_errno("reading initial touch state");
        cleanup(td, grabbed);
        return EXIT_FAILURE;
    }

    if (create_touchpad_uinput(td) < 0) {
        log_errno("creating virtual touchpad (is /dev/uinput available?)");
        cleanup(td, grabbed);
        return EXIT_FAILURE;
    }
    if (create_wheel_uinput(td) < 0) {
        log_errno("creating virtual scroll wheel");
        cleanup(td, grabbed);
        return EXIT_FAILURE;
    }
    td->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (td->timer_fd < 0) {
        log_errno("creating scroll timer");
        cleanup(td, grabbed);
        return EXIT_FAILURE;
    }
    initialize_gesture_state(td);

    fprintf(stdout, "touchd %s: active\n", TOUCHD_VERSION);
    fprintf(stdout, "touchd: physical device: %s (%s)\n", td->source_name, td->source_path);
    if (strcmp(opts->device, "auto") == 0)
        fprintf(stdout, "touchd: auto-detection matched multitouch touchpad capabilities (score %d)\n",
                detection_score);
    debug_log(td, "physical device grabbed; input events are routed through uinput");
    fprintf(stdout, "touchd: virtual touchpad and scroll wheel created\n");
    fprintf(stdout, "touchd: left and right edge scrolling enabled (%.1f mm zones)\n",
            td->edge_width_mm);
    fprintf(stdout, "touchd: scroll scale %.2f, natural scrolling %s\n",
            td->scroll_scale, td->natural_scroll ? "enabled" : "disabled");
    fprintf(stdout, "touchd: press Ctrl-C or stop the systemd service to exit\n");
    fflush(stdout);

    struct input_event frame[MAX_FRAME_EVENTS];
    size_t frame_count = 0;
    bool dropping = false;
    struct pollfd fds[2] = {
        { .fd = td->source_fd, .events = POLLIN },
        { .fd = td->timer_fd, .events = POLLIN },
    };
    int result = EXIT_SUCCESS;

    while (g_running) {
        int pr = poll(fds, 2, 250);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            log_errno("poll");
            result = EXIT_FAILURE;
            break;
        }
        if (pr == 0)
            continue;
        if (fds[1].revents & POLLIN) {
            uint64_t expired = 0;
            if (read(td->timer_fd, &expired, sizeof(expired)) == (ssize_t)sizeof(expired) &&
                step_scroll(td) < 0) {
                log_errno("writing scroll events");
                result = EXIT_FAILURE;
                break;
            }
        }
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "touchd: physical touchpad became unavailable\n");
            result = EXIT_FAILURE;
            break;
        }
        if (!(fds[0].revents & POLLIN))
            continue;

        struct input_event batch[READ_BATCH_EVENTS];
        ssize_t bytes = read(td->source_fd, batch, sizeof(batch));
        if (bytes < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            log_errno("reading touchpad events");
            result = EXIT_FAILURE;
            break;
        }
        if (bytes == 0)
            continue;
        if ((size_t)bytes % sizeof(struct input_event) != 0) {
            fprintf(stderr, "touchd: received a partial input_event record\n");
            result = EXIT_FAILURE;
            break;
        }

        size_t event_count = (size_t)bytes / sizeof(struct input_event);
        for (size_t i = 0; i < event_count; i++) {
            const struct input_event *ev = &batch[i];
            if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
                frame_count = 0;
                dropping = true;
                begin_resync(td);
                continue;
            }
            if (dropping) {
                if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
                    dropping = false;
                    if (synchronize_slots(td) < 0 || synchronize_buttons(td) < 0) {
                        log_errno("resynchronizing touchpad state");
                        result = EXIT_FAILURE;
                        g_running = 0;
                    } else {
                        restore_gesture_after_resync(td);
                    }
                }
                continue;
            }
            if (frame_count >= MAX_FRAME_EVENTS) {
                fprintf(stderr, "touchd: input frame overflow; resynchronizing\n");
                frame_count = 0;
                dropping = true;
                begin_resync(td);
                /* this event may already be the end of the oversized frame */
                if (ev->type == EV_SYN && ev->code == SYN_REPORT)
                    i--;
                continue;
            }
            frame[frame_count++] = *ev;
            if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
                if (process_frame(td, frame, frame_count) < 0) {
                    log_errno("writing virtual input events");
                    result = EXIT_FAILURE;
                    g_running = 0;
                }
                frame_count = 0;
            }
        }
    }

    fprintf(stdout, "touchd: stopping; releasing physical touchpad\n");
    fflush(stdout);
    cleanup(td, grabbed);
    return result;
}

int main(int argc, char **argv)
{
    struct options opts;
    if (parse_options(argc, argv, &opts) < 0)
        return EXIT_FAILURE;
    if (opts.list_devices)
        return list_touchpad_devices();

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0) {
        log_errno("installing signal handlers");
        return EXIT_FAILURE;
    }

    struct touchd td = {0};
    return run_daemon(&td, &opts);
}
