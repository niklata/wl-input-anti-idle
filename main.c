// SPDX-License-Identifier: MIT
// Copyright 2026 Nicholas J. Kain
// Credit to David Rosca's wljoywake for the original concept

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <dirent.h>
#include <getopt.h>
#include <signal.h>
#include <unistd.h>
#include <libudev.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <wayland-client.h>
#include <nk/posix/safe_io.h>

// Increase if your machine has more controller devices
// Keep in mind that Steam input will create virtual
// controller devices, too, if you use it.
#define INPUTDEV_MAX 16

enum filter_level {
    FILTER_IDLE = 0, // so initialization is synchronized
    FILTER_ALL, // conceptually should be level 0
    FILTER_ACTIVE,
};

#define FDS_SIGPIPE 0
#define FDS_UDEV 1
#define FDS_INPUT_TIMER 2
#define FDS_WL_RECON_TIMER 3
#define FDS_WL 4
#define FDS_START 5
#define FDS_MAX FDS_START + INPUTDEV_MAX

static struct pollfd fds[FDS_MAX];
static enum filter_level flvl[FDS_MAX];
static dev_t slot_rdev[INPUTDEV_MAX];

static int g_timeout_sec = 30;
static int pipefd[2];

static bool was_active[FDS_MAX]; // true if it was the device that set inhibit
static bool filtering_all;
static bool using_udev_group = false;

static bool g_paused;
static bool g_verbose;
#define PRN(...) do { if (g_verbose) { printf(__VA_ARGS__); } } while (0)

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x) ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(arr, bit) (((arr)[(unsigned long)(bit) / BITS_PER_LONG] >> ((unsigned long)(bit) % BITS_PER_LONG)) & 1)
#define SET_BIT(arr, bit) ((arr)[(unsigned long)(bit) / BITS_PER_LONG] |= (1UL << ((unsigned long)(bit) % BITS_PER_LONG)))

#include "xdg-shell-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

struct wayland_ctx {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zwp_idle_inhibit_manager_v1 *idle_manager;

    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wl_buffer *buffer;
    struct zwp_idle_inhibitor_v1 *inhibitor;

    int output_count;
    bool want_inhibit;
    bool configured;
};
static struct wayland_ctx wl_ctx;

static struct wl_buffer *create_transparent_1x1_buffer(struct wl_shm *shm)
{
    constexpr off_t size = 4;
    int fd = memfd_create("wl-inhibit-shm", MFD_CLOEXEC);
    if (fd < 0) {
        perror("memfd_create");
        return NULL;
    }

    if (ftruncate(fd, size) < 0) {
        perror("ftruncate");
        close(fd);
        return NULL;
    }

    // Memory is zero-initialized by memfd_create
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);

    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

static void layer_surface_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                                    uint32_t serial, uint32_t w, uint32_t h)
{
    (void)w; (void)h;
    struct wayland_ctx *ctx = data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);

    if (!ctx->configured) {
        ctx->configured = true;
        wl_surface_attach(ctx->surface, ctx->buffer, 0, 0);
        wl_surface_commit(ctx->surface);

        if (ctx->want_inhibit) {
            ctx->inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(
                ctx->idle_manager, ctx->surface);
            wl_display_flush(ctx->display);
        }
    }
}

static void layer_surface_rebuild(struct wayland_ctx *ctx);

static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
    (void)surface;
    struct wayland_ctx *ctx = data;

    if (ctx->inhibitor) {
        zwp_idle_inhibitor_v1_destroy(ctx->inhibitor);
        ctx->inhibitor = NULL;
    }
    zwlr_layer_surface_v1_destroy(ctx->layer_surface);
    ctx->layer_surface = NULL;
    ctx->configured = false;

    if (ctx->output_count > 0) layer_surface_rebuild(ctx);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

static void layer_surface_rebuild(struct wayland_ctx *ctx)
{
    if (!ctx->surface) return;

    // Set empty input region so clicks/pointer events pass right through
    struct wl_region *empty_region = wl_compositor_create_region(ctx->compositor);
    wl_surface_set_input_region(ctx->surface, empty_region);
    wl_region_destroy(empty_region);

    // Attach to overlay layer with exclusive_zone = -1 (ignore panels/bars)
    ctx->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        ctx->layer_shell, ctx->surface, NULL,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "gamepad-inhibit");

    zwlr_layer_surface_v1_set_size(ctx->layer_surface, 1, 1);
    zwlr_layer_surface_v1_set_exclusive_zone(ctx->layer_surface, -1);
    zwlr_layer_surface_v1_add_listener(ctx->layer_surface, &layer_listener, ctx);

    // Initial commit triggers the compositor's configure event
    wl_surface_commit(ctx->surface);
}

#define MAX_OUTPUTS 32
static uint32_t output_names[MAX_OUTPUTS];

static void registry_global(void *data, struct wl_registry *reg,
                            uint32_t name, const char *iface, uint32_t ver)
{
    (void)ver;
    struct wayland_ctx *ctx = data;
    if (!strcmp(iface, wl_output_interface.name)) {
        ++ctx->output_count;
        if (ctx->output_count == 1 && !ctx->layer_surface && ctx->idle_manager) {
            layer_surface_rebuild(ctx);
        }
        for (size_t i = 0; i < MAX_OUTPUTS; ++i) {
            if (!output_names[i]) output_names[i] = name;
            break;
        }
    } else if (!strcmp(iface, wl_compositor_interface.name)) {
        ctx->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        ctx->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
        ctx->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (!strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name)) {
        ctx->idle_manager = wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1);
    }
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)reg;
    struct wayland_ctx *ctx = data;
    for (size_t i = 0; i < MAX_OUTPUTS; ++i) {
        if (output_names[i] == name) {
            output_names[i] = 0;
            --ctx->output_count;
            break;
        }
    }
}

static const struct wl_registry_listener reg_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

static void wayland_inhibit_destroy(struct wayland_ctx *ctx)
{
    if (!ctx->display) return;

    if (ctx->inhibitor)     zwp_idle_inhibitor_v1_destroy(ctx->inhibitor);
    if (ctx->layer_surface) zwlr_layer_surface_v1_destroy(ctx->layer_surface);
    if (ctx->surface)       wl_surface_destroy(ctx->surface);
    if (ctx->buffer)        wl_buffer_destroy(ctx->buffer);
    if (ctx->idle_manager)  zwp_idle_inhibit_manager_v1_destroy(ctx->idle_manager);
    if (ctx->layer_shell)   zwlr_layer_shell_v1_destroy(ctx->layer_shell);
    if (ctx->shm)           wl_shm_destroy(ctx->shm);
    if (ctx->compositor)    wl_compositor_destroy(ctx->compositor);
    if (ctx->registry)      wl_registry_destroy(ctx->registry);

    wl_display_disconnect(ctx->display);
    bool old_wi = ctx->want_inhibit;
    *ctx = (struct wayland_ctx){ .want_inhibit = old_wi };
}

// Initialize connection and map the 1x1 invisible layer surface
static bool wayland_inhibit_init(struct wayland_ctx *ctx)
{
    bool old_wi = ctx->want_inhibit;
    *ctx = (struct wayland_ctx){
        .display = wl_display_connect(NULL),
        .want_inhibit = old_wi,
    };
    if (!ctx->display) return false;

    memset(output_names, 0, sizeof output_names);

    ctx->registry = wl_display_get_registry(ctx->display);
    wl_registry_add_listener(ctx->registry, &reg_listener, ctx);
    wl_display_roundtrip(ctx->display);

    if (!ctx->compositor || !ctx->shm || !ctx->layer_shell || !ctx->idle_manager) {
        wayland_inhibit_destroy(ctx);
        fprintf(stderr, "Compositor missing required Wayland globals\n");
        return false;
    }

    if (ctx->buffer || ctx->surface) abort();
    ctx->buffer = create_transparent_1x1_buffer(ctx->shm);
    if (!ctx->buffer) {
        fprintf(stderr, "Failed to create buffer for surface\n");
        return false;
    }
    ctx->surface = wl_compositor_create_surface(ctx->compositor);

    if (ctx->output_count > 0) {
        layer_surface_rebuild(ctx);
        wl_display_roundtrip(ctx->display); // make layer_surface_configure run now
    }
    return true;
}

static void wayland_set_inhibited(struct wayland_ctx *ctx, bool inhibit)
{
    ctx->want_inhibit = inhibit;
    if (!ctx->display || !ctx->configured) return;

    if (inhibit && !ctx->inhibitor) {
        ctx->inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(
            ctx->idle_manager, ctx->surface);
        wl_display_flush(ctx->display);
        PRN("+ set idle inhibitor\n");
    } else if (!inhibit && ctx->inhibitor) {
        zwp_idle_inhibitor_v1_destroy(ctx->inhibitor);
        ctx->inhibitor = NULL;
        wl_display_flush(ctx->display);
        PRN("- unset idle inhibitor\n");
    }
}

/*
There are three levels of kernel event filtering.
FILTER_ALL - Ignore all (EV_KEY, EV_ABS, EV_MSC, EV_REL)
FILTER_IDLE - Permit EV_KEY buttons and Z/RZ + HAT0X/HAT0Y EV_ABS axes
FILTER_ACTIVE - Permit EV_KEY and all EV_ABS axes

The default background state is FILTER_IDLE.  If idle inhibit is
engaged, filter state becomes FILTER_ALL and an expiration timer is
armed.  When the timer expires, filter state becomes FILTER_ACTIVE and
another expiration timer is armed.  If that timer expires, then the
filter state becomes FILTER_IDLE.  It is also disarmed if idle inhibit
is engaged, similar to filter state FILTER_IDLE.

The total effect of this behavior is that when the device is in active
use, it pays attention to analog stick events.  If it is not, then it
ignores them.  The idea is to ensure the screensaver does not activate
while the controller is in use, but also to minimize idle context
switches when it is not.
 */

static void filter_all_ev(size_t slot)
{
    unsigned long mask_bits[NBITS(KEY_MAX)] = {0};
    struct input_mask mask = {
        .codes_size = sizeof mask_bits,
        .codes_ptr = (uint64_t)(uintptr_t)mask_bits,
    };
    int fd = fds[slot].fd;

    mask.type = EV_KEY; ioctl(fd, EVIOCSMASK, &mask);
    mask.type = EV_ABS; ioctl(fd, EVIOCSMASK, &mask);
    flvl[slot] = FILTER_ALL;
}

static void filter_idle_ev(size_t slot)
{
    unsigned long mask_bits[NBITS(KEY_MAX)] = {0};
    struct input_mask mask = {
        .codes_size = sizeof mask_bits,
        .codes_ptr = (uint64_t)(uintptr_t)mask_bits,
    };
    int fd = fds[slot].fd;

    // Buttons / D-Pad are allowed
    memset(mask_bits, 0xff, sizeof mask_bits);
    mask.type = EV_KEY; ioctl(fd, EVIOCSMASK, &mask);

    memset(mask_bits, 0, sizeof mask_bits);
    SET_BIT(mask_bits, ABS_Z);     // DS4 L2 trigger
    SET_BIT(mask_bits, ABS_RZ);    // DS4 R2 trigger
    SET_BIT(mask_bits, ABS_HAT0X); // DS4, RAP3 D-pad X
    SET_BIT(mask_bits, ABS_HAT0Y); // DS4, RAP3 D-pad Y
    mask.type = EV_ABS;
    mask.codes_size = sizeof mask_bits;
    mask.codes_ptr = (uint64_t)(uintptr_t)mask_bits;
    ioctl(fd, EVIOCSMASK, &mask);
    flvl[slot] = FILTER_IDLE;
}

static void filter_active_ev(size_t slot)
{
    unsigned long mask_bits[NBITS(KEY_MAX)] = {0};
    struct input_mask mask = {
        .codes_size = sizeof mask_bits,
        .codes_ptr = (uint64_t)(uintptr_t)mask_bits,
    };
    int fd = fds[slot].fd;

    // Buttons / D-Pad and Analog Axes are allowed
    memset(mask_bits, 0xff, sizeof mask_bits);
    mask.type = EV_KEY; ioctl(fd, EVIOCSMASK, &mask);
    mask.type = EV_ABS; ioctl(fd, EVIOCSMASK, &mask);
    flvl[slot] = FILTER_ACTIVE;
}

static void init_filter_ev(size_t slot)
{
    unsigned long mask_bits[NBITS(KEY_MAX)] = {0};
    struct input_mask mask = {
        .codes_size = sizeof mask_bits,
        .codes_ptr = (uint64_t)(uintptr_t)mask_bits,
    };
    int fd = fds[slot].fd;

    mask.type = EV_MSC; ioctl(fd, EVIOCSMASK, &mask);
    mask.type = EV_REL; ioctl(fd, EVIOCSMASK, &mask);
    filter_idle_ev(slot);
}

static void apply_filter_state_all_devs(enum filter_level fl)
{
    for (size_t i = 0; i < INPUTDEV_MAX; ++i) {
        size_t slot = FDS_START + i;
        int fd = fds[slot].fd;
        if (fd < 0) continue;

        if (flvl[slot] == fl) continue;
        switch (fl) {
        case FILTER_IDLE: filter_idle_ev(slot); break;
        case FILTER_ALL: filter_all_ev(slot); break;
        case FILTER_ACTIVE: filter_active_ev(slot); break;
        }
    }
}

static bool timer_expire_apply_filters(void)
{
    bool any_active = false;
    for (size_t i = 0; i < INPUTDEV_MAX; ++i) {
        size_t slot = FDS_START + i;
        int fd = fds[slot].fd;
        if (fd < 0) continue;

        if (flvl[slot] == FILTER_ALL) {
            if (was_active[slot]) {
                filter_active_ev(slot);
                was_active[slot] = false;
                any_active = true;
                PRN(". [%d] set FILTER_ACTIVE\n", fd);
            } else {
                filter_idle_ev(slot);
                PRN(". [%d] set FILTER_IDLE\n", fd);
            }
        } else if (flvl[slot] == FILTER_ACTIVE) {
            filter_idle_ev(slot);
            PRN(". [%d] set FILTER_IDLE\n", fd);
        }
    }
    if (any_active) {
        timerfd_settime(fds[FDS_INPUT_TIMER].fd, 0, &(struct itimerspec){
                .it_value.tv_sec = g_timeout_sec }, NULL);
    }
    return any_active;
}

static bool is_already_open(dev_t rdev)
{
    for (size_t i = 0; i < INPUTDEV_MAX; ++i) {
        if (fds[FDS_START + i].fd >= 0 && slot_rdev[i] == rdev) return true;
    }
    return false;
}

static bool is_joystick(int fd)
{
    unsigned long evbit[NBITS(EV_MAX)] = {0};
    unsigned long keybit[NBITS(KEY_MAX)] = {0};

    if (ioctl(fd, EVIOCGBIT(0, sizeof evbit), evbit) < 0) return false;
    if (!TEST_BIT(evbit, EV_KEY)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keybit), keybit) < 0) return false;

    for (int btn = BTN_JOYSTICK; btn <= BTN_THUMBR; btn++) {
        if (TEST_BIT(keybit, btn)) return true;
    }
    for (int btn = BTN_DPAD_UP; btn <= BTN_DPAD_RIGHT; btn++) {
        if (TEST_BIT(keybit, btn)) return true;
    }
    return false;
}

static void add_event_device(const char *event_name)
{
    if (strncmp(event_name, "event", 5) != 0 || event_name[5] < '0' || event_name[5] > '9')
        return;

    char path[1024];
    int t = snprintf(path, sizeof path, "/dev/input/%s", event_name);
    if (t < 0) abort();

    // If not root, keyboards/mice/power buttons will fail here with EACCES.
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;

    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISCHR(st.st_mode) || is_already_open(st.st_rdev)) {
        close(fd);
        return;
    }

    if (!is_joystick(fd)) {
        close(fd);
        return;
    }

    for (size_t i = 0; i < INPUTDEV_MAX; ++i) {
        size_t slot = FDS_START + i;
        if (fds[slot].fd >= 0) continue;

        slot_rdev[i] = st.st_rdev;
        fds[slot].fd = fd;
        fds[slot].events = POLLIN | POLLERR | POLLHUP;

        init_filter_ev(slot);
        if (filtering_all) filter_all_ev(slot);
        else if (was_active[slot]) filter_active_ev(slot);
        PRN(". added '%s' => [%d]\n", path, fd);
        return;
    }

    close(fd);
    fprintf(stderr, "Increase INPUTDEV_MAX: reached limit\n");
}

static void remove_device_slot(size_t slot)
{
    if (fds[slot].fd >= 0) {
        PRN(". removed slot %zu => [%d]\n", slot, fds[slot].fd);
        close(fds[slot].fd);
        fds[slot].fd = -1;
        slot_rdev[slot - FDS_START] = 0;
    }
    was_active[slot] = false;
    fds[slot].events = 0;
    fds[slot].revents = 0;
}

static void scan_input_devices(void)
{
    DIR *dir = opendir("/sys/class/input");
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir))) add_event_device(ent->d_name);
        closedir(dir);
    }
}

static int init_input_monitor(void)
{
    using_udev_group = access("/run/udev/control", F_OK) == 0;

    int nl_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (nl_fd < 0) {
        perror("socket");
        return -1;
    }
    int rcvbuf = 256 * 1024;
    setsockopt(nl_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);

    struct sockaddr_nl addr = {
        .nl_family = AF_NETLINK,
        .nl_groups = using_udev_group ? 2 : 1,
    };

    if (bind(nl_fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        close(nl_fd);
        return -1;
    }

    scan_input_devices();
    return nl_fd;
}

static void handle_netlink_events(int nl_fd)
{
    char buf[8192];

    for (;;) {
        ssize_t len = recv(nl_fd, buf, sizeof buf - 1, 0);
        if (len < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == ENOBUFS) {
                PRN("! netlink ENOBUFS: rescanning /sys/class/input\n");
                scan_input_devices();
                continue;
            }
            perror("recv");
            break;
        }
        if (!len) break;
        buf[len] = '\0';

        ssize_t i = 0;
        if (len > 40 && !memcmp(buf, "libudev", 8)) {
            uint32_t props_off;
            memcpy(&props_off, buf + 16, sizeof props_off);
            if (props_off < (uint32_t)len) i = props_off;
        } else {
            // skip first "ACTION@DEVPATH" line in raw kernel msgs
            size_t buf_len = strlen(buf);
            if (buf_len > SSIZE_MAX - 1) abort();
            i = (ssize_t)buf_len + 1;
        }

        bool is_add = false;
        bool is_input = false;
        bool is_joy = false;
        const char *devname = NULL;

        while (i < len) {
            const char *line = buf + i;
            size_t line_len = strlen(line);
            if (line_len > SSIZE_MAX - 1) abort();
            i += (ssize_t)line_len + 1;

            if (!strcmp(line, "ACTION=add")) is_add = true;
            else if (!strcmp(line, "SUBSYSTEM=input")) is_input = true;
            else if (!strcmp(line, "ID_INPUT_JOYSTICK=1")) is_joy = true;
            else if (!strncmp(line, "DEVNAME=/dev/input/", 19)) devname = line + 19;
            else if (!strncmp(line, "DEVNAME=input/", 14)) devname = line + 14;
        }

        if (is_add && is_input && devname && (!using_udev_group || is_joy)) {
            add_event_device(devname);
        }
    }
}

static void input_timer_event(void)
{
    uint64_t expirations;
    if (nk_posix_read(fds[FDS_INPUT_TIMER].fd, &expirations, sizeof(uint64_t)) < 0) return;
    if (!timer_expire_apply_filters()) {
        wayland_set_inhibited(&wl_ctx, false);
    }
    filtering_all = false;
}

static void wayland_reconnect_timer_event(void)
{
    uint64_t expirations;
    if (nk_posix_read(fds[FDS_WL_RECON_TIMER].fd, &expirations, sizeof(uint64_t)) < 0) return;
    if (!wl_ctx.display) {
        if (wayland_inhibit_init(&wl_ctx)) {
            fds[FDS_WL].fd = wl_display_get_fd(wl_ctx.display);
            fds[FDS_WL].events = POLLIN;
        } else {
            wayland_inhibit_destroy(&wl_ctx);
            timerfd_settime(fds[FDS_WL_RECON_TIMER].fd, 0, &(struct itimerspec){
                    .it_value.tv_sec = 2 }, NULL);
        }
    }
}

static bool accept_event(int fd, struct input_event *ev)
{
    if (ev->type == EV_KEY || ev->type == EV_REL) {
        PRN("* EV_KEY or EV_REL\n");
        return true;
    }
    if (ev->type == EV_ABS) {
        // Triggers
        if (ev->code == ABS_Z || ev->code == ABS_RZ) {
            PRN("* EV_ABS: ABS_Z or ABS_RZ\n");
            return true;
        }
        // D-Pad
        if (ev->code == ABS_HAT0X || ev->code == ABS_HAT0Y) {
            PRN("* EV_ABS: ABS_HAT0X or ABS_HAT0Y\n");
            return true;
        }
        // Analog Sticks
        if (ev->code == ABS_X || ev->code == ABS_Y || ev->code == ABS_RX || ev->code == ABS_RY) {
            struct input_absinfo info;
            if (ioctl(fd, EVIOCGABS((unsigned int)ev->code), &info)) {
                return false;
            }
            int fuzz = (info.maximum - info.minimum) / 4;
            bool not_deadzone = ev->value < info.minimum + fuzz || ev->value > info.maximum - fuzz;
            if (not_deadzone) PRN("* EV_ABS: ABS_X or ABS_Y or ABS_RX or ABS_RY\n");
            return not_deadzone;
        }
    }
    return false;
}

static void device_event(size_t slot)
{
    if (fds[slot].revents & (POLLHUP | POLLERR | POLLNVAL)) {
        remove_device_slot(slot);
        return;
    }
    if (fds[slot].revents & POLLIN) {
        ssize_t ret = 0;
        bool accepted = false;
        struct input_event ev[128];
        while ((ret = nk_posix_read(fds[slot].fd, ev, sizeof ev)) > 0) {
            if (ret < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                remove_device_slot(slot);
                return;
            }
            if (ret < 0) return;
            if (accepted || g_paused) continue;
            for (size_t i = 0; i < (size_t)ret / sizeof(struct input_event); ++i) {
                if (!accept_event(fds[slot].fd, &ev[i])) continue;

                timerfd_settime(fds[FDS_INPUT_TIMER].fd, 0, &(struct itimerspec){
                        .it_value.tv_sec = g_timeout_sec }, NULL);
                apply_filter_state_all_devs(FILTER_ALL);
                filtering_all = true;
                was_active[slot] = true;
                wayland_set_inhibited(&wl_ctx, true);
                accepted = true;
                break;
            }
        }
    }
}

static void print_help(const char *execname)
{
    const char *p = strrchr(execname, '/');
    printf("wl-input-anti-idle v" PROG_VERSION "\n");
    printf("Copyright 2026 Nicholas J. Kain, licensed under MIT\n");
    printf("Usage: %s [options]\n", p ? p : execname);
    printf("\n");
    printf("Options:\n");
    printf("  -t TIMEOUT_SECONDS    Set idle inhibit timeout\n");
    printf("  -h --help             Show this help message\n");
    printf("  -v --verbose          Print a trace of actions taken\n");
}

static void sig_handler(int sig)
{
    int saved_errno = errno;
    if (sig == SIGUSR1 || sig == SIGUSR2) {
        if (write(pipefd[1], sig == SIGUSR1 ? "+" : "-", 1) && errno != EAGAIN) {
            _exit(EXIT_FAILURE);
        }
    }
    errno = saved_errno;
}

static void init_signals(void)
{
    if (pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == -1) {
        perror("pipe");
        exit(EXIT_FAILURE);
    }
    struct sigaction sa = {
        .sa_handler = sig_handler,
        .sa_flags = SA_RESTART,
    };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
}

static void process_signals(void)
{
    bool orig_paused = g_paused;
    char buf[64];
    for (;;) {
        ssize_t r = nk_posix_read(pipefd[0], buf, sizeof buf);
        if (r <= 0) break;
        for (ssize_t i = 0; i < r; ++i) {
            if (buf[i] == '+') g_paused = true;
            else if (buf[i] == '-') g_paused = false;
        }
    }
    if (g_paused == orig_paused) return;
    if (g_paused) {
        PRN("~ pausing anti-idle\n");
        if (wl_ctx.display && wl_ctx.want_inhibit)
            wayland_set_inhibited(&wl_ctx, false);
    } else {
        PRN("~ resuming anti-idle\n");
    }
}

int main(int argc, char *argv[])
{
    static const struct option long_options[] = {
        {"timeout", 1, NULL, 't'},
        {"verbose", 0, NULL, 'v'},
        {"help", 0, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    for (;;) {
        int c = getopt_long(argc, argv, "t:vhV", long_options, NULL);
        if (c == -1) break;
        switch (c) {
        case 't': {
            int s = atoi(optarg);
            if (s > 0) g_timeout_sec = s;
            break;
        }
        case 'v': g_verbose = true; break;
        case 'h': print_help(argv[0]); exit(EXIT_SUCCESS); break;
        default: break;
        }
    }

    for (int i = 0; i < FDS_MAX; ++i) fds[i].fd = -1;
    init_signals();
    fds[FDS_SIGPIPE].fd = pipefd[0];
    fds[FDS_SIGPIPE].events = POLLIN;
    fds[FDS_UDEV].fd = init_input_monitor();
    if (fds[FDS_UDEV].fd < 0) {
        fprintf(stderr, "failed to open netlink socket to udev\n");
        exit(EXIT_FAILURE);
    }
    fds[FDS_UDEV].events = POLLIN;
    fds[FDS_INPUT_TIMER].fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK|TFD_CLOEXEC);
    fds[FDS_INPUT_TIMER].events = POLLIN;
    fds[FDS_WL_RECON_TIMER].fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK|TFD_CLOEXEC);
    fds[FDS_WL_RECON_TIMER].events = POLLIN;

    if (wayland_inhibit_init(&wl_ctx)) {
        fds[FDS_WL].fd = wl_display_get_fd(wl_ctx.display);
        fds[FDS_WL].events = POLLIN;
    } else {
        wayland_inhibit_destroy(&wl_ctx);
        timerfd_settime(fds[FDS_WL_RECON_TIMER].fd, 0, &(struct itimerspec){
                .it_value.tv_sec = 2 }, NULL);
    }

poll_loop:
    for (;;) {
        if (wl_ctx.display) {
            while (wl_display_prepare_read(wl_ctx.display)) {
                if (wl_display_dispatch_pending(wl_ctx.display) < 0) goto wl_disconnected;
            }
            if (wl_display_flush(wl_ctx.display) < 0 && errno != EAGAIN) {
                wl_display_cancel_read(wl_ctx.display);
                goto wl_disconnected;
            }
        }
        int ret = poll(fds, FDS_MAX, -1);
        if (!ret) continue;
        if (ret == -1 && errno != EINTR) abort();
        if (ret == -1 && errno == EINTR) goto wl_signal;
        if (fds[FDS_SIGPIPE].revents) process_signals();
        if (fds[FDS_UDEV].revents & POLLIN) {
            handle_netlink_events(fds[FDS_UDEV].fd);
        }
        if (fds[FDS_INPUT_TIMER].revents) input_timer_event();
        if (fds[FDS_WL_RECON_TIMER].revents) wayland_reconnect_timer_event();
        for (size_t i = FDS_START; i < FDS_MAX; ++i) {
            if (fds[i].fd < 0) continue;
            if (fds[i].revents) device_event(i);
        }
        if (wl_ctx.display) {
            if (fds[FDS_WL].revents & (POLLERR|POLLHUP|POLLNVAL)) {
                wl_display_cancel_read(wl_ctx.display);
                goto wl_disconnected;
            }
            if (fds[FDS_WL].revents & POLLIN) {
                if (wl_display_read_events(wl_ctx.display) < 0
                    || wl_display_dispatch_pending(wl_ctx.display) < 0) {
                    goto wl_disconnected;
                }
            } else {
                wl_display_cancel_read(wl_ctx.display);
            }
        }
    }
    if (wl_ctx.display) wl_display_disconnect(wl_ctx.display);
    close(pipefd[0]);
    close(pipefd[1]);
    return 0;
wl_disconnected:
    wayland_inhibit_destroy(&wl_ctx);
    fds[FDS_WL].fd = -1;
    fds[FDS_WL].events = 0;
    timerfd_settime(fds[FDS_WL_RECON_TIMER].fd, 0, &(struct itimerspec){
            .it_value.tv_sec = 2 }, NULL);
    goto poll_loop;
wl_signal:
    if (wl_ctx.display) wl_display_cancel_read(wl_ctx.display);
    goto poll_loop;
}
