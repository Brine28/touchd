#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define TOUCHD_VERSION "0.2.0"
#define DEFAULT_VENDOR 0x06cb
#define DEFAULT_PRODUCT 0xce7d
#define DEFAULT_SCROLL_SCALE 3.0
#define MAX_CLICK_HOLD_NS (250ULL * 1000000ULL)
#define MAX_CLICK_GAP_NS  (350ULL * 1000000ULL)
#define MAX_CLICK_WINDOW_NS (650ULL * 1000000ULL)
#define MAX_FRAME_EVENTS 256
#define MAX_MT_SLOTS 64
#define READ_BATCH_EVENTS 64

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

struct click_detector {
    bool button_down;
    uint64_t press_ns;
    uint64_t sequence_start_ns;
    uint64_t last_release_ns;
    unsigned int click_count;
};

struct options {
    const char *device;
    double scroll_scale;
    bool natural_scroll;
    bool debug;
};

struct touchd {
    int source_fd;
    int touch_uinput_fd;
    int wheel_uinput_fd;
    char source_path[256];
    char source_name[256];
    struct input_id source_id;
    struct input_absinfo slot_info;
    int slot_min;
    int slot_max;
    int current_slot;
    struct mt_slot slots[MAX_MT_SLOTS];
    bool scroll_mode;
    bool scroll_anchor_valid;
    int scroll_anchor_y;
    double wheel_remainder;
    int legacy_wheel_accum;
    double scroll_scale;
    bool natural_scroll;
    bool debug;
    struct click_detector clicks;
};

static void on_signal(int signo)
{
    (void)signo;
    g_running = 0;
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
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
        "touchd %s - userspace Synaptics touchpad gesture daemon\n\n"
        "Usage: %s [options]\n\n"
        "Options:\n"
        "  --device PATH       evdev node, or 'auto' (default: auto)\n"
        "  --scroll-scale N    high-resolution scroll units per ABS unit (default: %.1f)\n"
        "  --natural-scroll    reverse the conventional scroll direction\n"
        "  --debug             print diagnostic messages\n"
        "  --version           print version\n"
        "  --help              show this help\n\n"
        "The default auto-discovery target is Synaptics USB/I2C ID %04x:%04x.\n",
        TOUCHD_VERSION, argv0, DEFAULT_SCROLL_SCALE, DEFAULT_VENDOR, DEFAULT_PRODUCT);
}

static int parse_options(int argc, char **argv, struct options *opts)
{
    *opts = (struct options) {
        .device = "auto",
        .scroll_scale = DEFAULT_SCROLL_SCALE,
        .natural_scroll = false,
        .debug = false,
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

static bool device_has_mt_axes(int fd)
{
    unsigned long abs_bits[NBITS(ABS_MAX + 1)] = {0};
    unsigned long key_bits[NBITS(KEY_MAX + 1)] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0)
        return false;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
        return false;
    return bit_is_set(abs_bits, ABS_MT_SLOT) &&
           bit_is_set(abs_bits, ABS_MT_TRACKING_ID) &&
           bit_is_set(abs_bits, ABS_MT_POSITION_Y) &&
           bit_is_set(key_bits, BTN_LEFT);
}

static int open_matching_device(const char *path, char *name_out, size_t name_size,
                                struct input_id *id_out)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;

    struct input_id id;
    char name[sizeof(((struct touchd *)0)->source_name)] = {0};
    if (ioctl(fd, EVIOCGID, &id) < 0 || ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0) {
        close(fd);
        return -1;
    }

    if (id.vendor != DEFAULT_VENDOR || id.product != DEFAULT_PRODUCT ||
        strstr(name, "Touchpad") == NULL || !device_has_mt_axes(fd)) {
        close(fd);
        errno = ENODEV;
        return -1;
    }

    snprintf(name_out, name_size, "%s", name);
    *id_out = id;
    return fd;
}

static int discover_device(char *path_out, size_t path_size, char *name_out,
                           size_t name_size, struct input_id *id_out)
{
    DIR *dir = opendir("/dev/input");
    if (dir == NULL)
        return -1;

    struct dirent *entry;
    int found_fd = -1;
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "event", 5) != 0)
            continue;
        char path[256];
        if (snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name) >= (int)sizeof(path))
            continue;
        found_fd = open_matching_device(path, name_out, name_size, id_out);
        if (found_fd >= 0) {
            snprintf(path_out, path_size, "%s", path);
            break;
        }
    }
    closedir(dir);
    if (found_fd < 0)
        errno = ENODEV;
    return found_fd;
}

static int open_source(struct touchd *td, const char *device)
{
    if (strcmp(device, "auto") == 0) {
        td->source_fd = discover_device(td->source_path, sizeof(td->source_path),
                                        td->source_name, sizeof(td->source_name),
                                        &td->source_id);
        return td->source_fd;
    }

    td->source_fd = open_matching_device(device, td->source_name,
                                         sizeof(td->source_name), &td->source_id);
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
    out[n++] = make_event(EV_SYN, SYN_REPORT, 0);
    (void)write_events(td->touch_uinput_fd, out, n);
}

static void toggle_scroll_mode(struct touchd *td)
{
    td->scroll_mode = !td->scroll_mode;
    td->scroll_anchor_valid = false;
    td->wheel_remainder = 0.0;
    td->legacy_wheel_accum = 0;
    if (td->scroll_mode) {
        emit_cancelled_contacts(td);
        fprintf(stdout, "touchd: single-finger scroll mode ON\n");
    } else {
        emit_restored_contacts(td);
        fprintf(stdout, "touchd: single-finger scroll mode OFF\n");
    }
    fflush(stdout);
}

static void reset_click_sequence(struct click_detector *cd)
{
    cd->click_count = 0;
    cd->sequence_start_ns = 0;
    cd->last_release_ns = 0;
}

static void process_click(struct touchd *td, const struct input_event *ev)
{
    struct click_detector *cd = &td->clicks;
    uint64_t now = monotonic_ns();

    if (ev->value == 1) {
        if (cd->button_down)
            return;
        if (cd->click_count != 0 &&
            (now < cd->last_release_ns || now - cd->last_release_ns > MAX_CLICK_GAP_NS ||
             now < cd->sequence_start_ns || now - cd->sequence_start_ns > MAX_CLICK_WINDOW_NS))
            reset_click_sequence(cd);
        if (cd->click_count == 0)
            cd->sequence_start_ns = now;
        cd->button_down = true;
        cd->press_ns = now;
    } else if (ev->value == 0 && cd->button_down) {
        cd->button_down = false;
        if (now < cd->press_ns || now - cd->press_ns > MAX_CLICK_HOLD_NS) {
            if (td->debug)
                fprintf(stderr, "touchd: debug: long click ignored\n");
            reset_click_sequence(cd);
            return;
        }
        if (cd->click_count == 0)
            cd->sequence_start_ns = cd->press_ns;
        cd->click_count++;
        cd->last_release_ns = now;
        if (td->debug)
            fprintf(stderr, "touchd: debug: short click %u/3\n", cd->click_count);
        if (cd->click_count == 3) {
            if (now >= cd->sequence_start_ns &&
                now - cd->sequence_start_ns <= MAX_CLICK_WINDOW_NS)
                toggle_scroll_mode(td);
            reset_click_sequence(cd);
        }
    }
}

static int active_slot_count(const struct touchd *td, int *single_y, bool *single_y_valid)
{
    int count = 0;
    *single_y_valid = false;
    for (int slot = td->slot_min; slot <= td->slot_max; slot++) {
        const struct mt_slot *s = &td->slots[slot - td->slot_min];
        if (!s->active)
            continue;
        count++;
        if (count == 1 && s->have_y) {
            *single_y = s->y;
            *single_y_valid = true;
        }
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
        if (ev->value < 0) {
            slot->active = false;
            slot->tracking_id = -1;
            slot->have_x = false;
            slot->have_y = false;
        } else {
            slot->active = true;
            slot->tracking_id = ev->value;
            slot->have_x = false;
            slot->have_y = false;
        }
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

static int emit_scroll(struct touchd *td, int delta_y)
{
    if (delta_y == 0)
        return 0;
    double direction = td->natural_scroll ? 1.0 : -1.0;
    td->wheel_remainder += direction * (double)delta_y * td->scroll_scale;
    int amount = (int)td->wheel_remainder;
    if (amount == 0)
        return 0;
    td->wheel_remainder -= (double)amount;

    td->legacy_wheel_accum += amount;
    int legacy_amount = 0;
    while (td->legacy_wheel_accum >= 120) {
        legacy_amount++;
        td->legacy_wheel_accum -= 120;
    }
    while (td->legacy_wheel_accum <= -120) {
        legacy_amount--;
        td->legacy_wheel_accum += 120;
    }

    struct input_event out[3];
    size_t n = 0;
    if (legacy_amount != 0)
        out[n++] = make_event(EV_REL, REL_WHEEL, legacy_amount);
    out[n++] = make_event(EV_REL, REL_WHEEL_HI_RES, amount);
    out[n++] = make_event(EV_SYN, SYN_REPORT, 0);
    if (write_events(td->wheel_uinput_fd, out, n) < 0)
        return -1;
    return 0;
}

static int process_frame(struct touchd *td, struct input_event *frame, size_t count)
{
    bool had_pointer_button = false;

    for (size_t i = 0; i < count; i++) {
        const struct input_event *ev = &frame[i];
        if (ev->type == EV_KEY && ev->code == BTN_LEFT)
            process_click(td, ev);
        update_touch_state(td, ev);
        if (is_pointer_button(ev))
            had_pointer_button = true;
    }

    if (!td->scroll_mode) {
        return write_events(td->touch_uinput_fd, frame, count);
    }

    /* In scroll mode the pad becomes an exclusive one-finger scroll surface.
     * Physical click buttons continue to work; touch/motion events are withheld. */
    if (had_pointer_button) {
        struct input_event buttons[MAX_FRAME_EVENTS + 1];
        size_t n = 0;
        for (size_t i = 0; i < count; i++)
            if (is_pointer_button(&frame[i]))
                buttons[n++] = frame[i];
        buttons[n++] = make_event(EV_SYN, SYN_REPORT, 0);
        if (write_events(td->touch_uinput_fd, buttons, n) < 0)
            return -1;
    }

    int y = 0;
    bool y_valid = false;
    int fingers = active_slot_count(td, &y, &y_valid);
    bool left_button_down = td->clicks.button_down;
    if (fingers == 1 && y_valid && !left_button_down) {
        if (td->scroll_anchor_valid) {
            int delta = y - td->scroll_anchor_y;
            if (emit_scroll(td, delta) < 0)
                return -1;
        }
        td->scroll_anchor_y = y;
        td->scroll_anchor_valid = true;
    } else {
        td->scroll_anchor_valid = false;
        td->wheel_remainder = 0.0;
    }
    return 0;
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
        slot->have_x = false;
        slot->have_y = false;
    }

    values[0] = ABS_MT_POSITION_X;
    if (ioctl(td->source_fd, EVIOCGMTSLOTS(sizeof(int) * (size_t)(count + 1)), values) == 0) {
        for (int i = 0; i < count; i++) {
            td->slots[i].x = values[i + 1];
            td->slots[i].have_x = td->slots[i].active;
        }
    }
    values[0] = ABS_MT_POSITION_Y;
    if (ioctl(td->source_fd, EVIOCGMTSLOTS(sizeof(int) * (size_t)(count + 1)), values) == 0) {
        for (int i = 0; i < count; i++) {
            td->slots[i].y = values[i + 1];
            td->slots[i].have_y = td->slots[i].active;
        }
    }
    td->current_slot = td->slot_min;
    td->scroll_anchor_valid = false;
    return 0;
}

static void cleanup(struct touchd *td, bool grabbed)
{
    if (td->source_fd >= 0 && grabbed)
        (void)ioctl(td->source_fd, EVIOCGRAB, 0);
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
    td->scroll_scale = opts->scroll_scale;
    td->natural_scroll = opts->natural_scroll;
    td->debug = opts->debug;

    if (open_source(td, opts->device) < 0) {
        if (strcmp(opts->device, "auto") == 0)
            fprintf(stderr, "touchd: could not find Synaptics touchpad %04x:%04x under /dev/input\n",
                    DEFAULT_VENDOR, DEFAULT_PRODUCT);
        else
            fprintf(stderr, "touchd: cannot open supported touchpad %s: %s\n",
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
    if (td->slot_max < td->slot_min ||
        td->slot_max - td->slot_min + 1 > MAX_MT_SLOTS) {
        fprintf(stderr, "touchd: unsupported slot range %d..%d\n", td->slot_min, td->slot_max);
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

    fprintf(stdout, "touchd %s: active\n", TOUCHD_VERSION);
    fprintf(stdout, "touchd: physical device: %s (%s)\n", td->source_name, td->source_path);
    debug_log(td, "physical device grabbed; input events are routed through uinput");
    fprintf(stdout, "touchd: virtual touchpad and scroll wheel created\n");
    fprintf(stdout, "touchd: triple physical click toggles single-finger scroll mode\n");
    fprintf(stdout, "touchd: scroll scale %.2f, natural scrolling %s\n",
            td->scroll_scale, td->natural_scroll ? "enabled" : "disabled");
    fprintf(stdout, "touchd: press Ctrl-C or stop the systemd service to exit\n");
    fflush(stdout);

    struct input_event frame[MAX_FRAME_EVENTS];
    size_t frame_count = 0;
    bool dropping = false;
    bool frame_overflow = false;
    struct pollfd pfd = { .fd = td->source_fd, .events = POLLIN };
    int result = EXIT_SUCCESS;

    while (g_running) {
        int pr = poll(&pfd, 1, 250);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            log_errno("poll");
            result = EXIT_FAILURE;
            break;
        }
        if (pr == 0)
            continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "touchd: physical touchpad became unavailable\n");
            result = EXIT_FAILURE;
            break;
        }
        if (!(pfd.revents & POLLIN))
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
                frame_overflow = false;
                dropping = true;
                for (int s = 0; s < MAX_MT_SLOTS; s++) {
                    td->slots[s].active = false;
                    td->slots[s].tracking_id = -1;
                    td->slots[s].have_x = false;
                    td->slots[s].have_y = false;
                }
                td->scroll_anchor_valid = false;
                emit_cancelled_contacts(td);
                continue;
            }
            if (dropping) {
                if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
                    dropping = false;
                    if (synchronize_slots(td) == 0 && !td->scroll_mode)
                        emit_restored_contacts(td);
                }
                continue;
            }
            if (frame_overflow) {
                if (ev->type == EV_SYN && ev->code == SYN_REPORT)
                    frame_overflow = false;
                continue;
            }
            if (frame_count >= MAX_FRAME_EVENTS) {
                fprintf(stderr, "touchd: input frame overflow; discarding whole frame\n");
                frame_count = 0;
                frame_overflow = true;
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

    if (td->scroll_mode)
        emit_restored_contacts(td);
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
