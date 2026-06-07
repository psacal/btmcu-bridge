/*
 * uinput_sink.c — uinput evdev device creation and event emission
 *
 * Creates two uinput devices from userspace:
 *   1. "BT-MCU Stylus"       — pen input (ABS_X/Y, ABS_PRESSURE, etc.)
 *   2. "BT-MCU Tablet Switch" — keyboard detach (SW_TABLET_MODE)
 *
 * No kernel module changes needed — uses the standard uinput interface
 * (/dev/uinput) which is included in all mainline Linux kernels.
 */

#include "uinput_sink.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ── Internal helpers ───────────────────────────────────────────────── */

/*
 * Call ioctl in a loop to handle EINTR.
 * Returns 0 on success, -1 on error (errno set).
 */
static int uinput_ioctl(int fd, unsigned long request, void *arg)
{
    int ret;
    do {
        ret = ioctl(fd, request, arg);
    } while (ret < 0 && errno == EINTR);
    return ret;
}

/*
 * Write a single evdev event.
 */
static void emit(int fd, uint16_t type, uint16_t code, int32_t value)
{
    struct input_event ev = {
        .type  = type,
        .code  = code,
        .value = value,
    };
    /* time is left as {0,0} — kernel fills it in */

    if (write(fd, &ev, sizeof(ev)) != sizeof(ev))
        fprintf(stderr, "uinput_sink: write event failed (type=%u code=%u)\n",
                type, code);
}

/*
 * Write a SYN_REPORT to flush the event frame.
 */
static void syn(int fd)
{
    emit(fd, EV_SYN, SYN_REPORT, 0);
}

/* ── Stylus device ──────────────────────────────────────────────────── */

int uinput_sink_create_stylus(void)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        perror("uinput_sink: open /dev/uinput");
        return -1;
    }

    /* ── Enable event types ──────────────────────────────────────── */

    /* EV_ABS: absolute axes */
    if (uinput_ioctl(fd, UI_SET_EVBIT, (void *)(long)EV_ABS) < 0)
        goto fail;

    struct {
        uint16_t code;
        int32_t  min, max;
        int32_t  fuzz, flat;
        int32_t  resolution;
    } abs_axes[] = {
        { ABS_X,        0, 32767, 0, 0, 100 },
        { ABS_Y,        0, 32767, 0, 0, 100 },
        { ABS_PRESSURE, 0,  4095, 0, 0,   1 },
        { ABS_TILT_X,  -90,  90, 0, 0,   1 },
        { ABS_TILT_Y,  -90,  90, 0, 0,   1 },
        { ABS_DISTANCE, 0,     1, 0, 0,   1 },
    };

    for (size_t i = 0; i < sizeof(abs_axes) / sizeof(abs_axes[0]); i++) {
        if (uinput_ioctl(fd, UI_SET_ABSBIT,
                         (void *)(long)abs_axes[i].code) < 0)
            goto fail;

        struct uinput_abs_setup abs_setup = {
            .code = abs_axes[i].code,
            .absinfo = {
                .minimum    = abs_axes[i].min,
                .maximum    = abs_axes[i].max,
                .fuzz       = abs_axes[i].fuzz,
                .flat       = abs_axes[i].flat,
                .resolution = abs_axes[i].resolution,
            },
        };

        if (uinput_ioctl(fd, UI_ABS_SETUP, &abs_setup) < 0)
            goto fail;
    }

    /* EV_KEY: buttons */
    if (uinput_ioctl(fd, UI_SET_EVBIT, (void *)(long)EV_KEY) < 0)
        goto fail;

    uint16_t keys[] = {
        BTN_STYLUS,
        BTN_STYLUS2,
        BTN_TOUCH,
        BTN_TOOL_PEN,
        BTN_TOOL_RUBBER,
    };

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (uinput_ioctl(fd, UI_SET_KEYBIT, (void *)(long)keys[i]) < 0)
            goto fail;
    }

    /* EV_MSC: misc events */
    if (uinput_ioctl(fd, UI_SET_EVBIT, (void *)(long)EV_MSC) < 0)
        goto fail;
    if (uinput_ioctl(fd, UI_SET_MSCBIT, (void *)(long)MSC_SCAN) < 0)
        goto fail;

    /* ── Device identity ─────────────────────────────────────────── */

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "BT-MCU Stylus");
    usetup.id.bustype = BUS_USB;
    usetup.id.vendor   = 0x12D1;   /* Huawei */
    usetup.id.product = 0x10B8;
    usetup.id.version = 1;

    if (uinput_ioctl(fd, UI_DEV_SETUP, &usetup) < 0)
        goto fail;

    /* ── Create the device ───────────────────────────────────────── */

    if (uinput_ioctl(fd, UI_DEV_CREATE, NULL) < 0)
        goto fail;

    fprintf(stderr, "uinput_sink: created stylus device \"%s\" (fd=%d)\n",
            usetup.name, fd);

    return fd;

fail:
    perror("uinput_sink: stylus creation failed");
    close(fd);
    return -1;
}

void uinput_sink_emit_stylus(int fd,
                             int x, int y,
                             int pressure,
                             int tool,
                             bool touch,
                             bool stylus_btn,
                             bool stylus_btn2)
{
    if (fd < 0)
        return;

    /* Tool selection */
    if (tool == 1) {
        /* Eraser */
        emit(fd, EV_KEY, BTN_TOOL_RUBBER, 1);
        emit(fd, EV_KEY, BTN_TOOL_PEN,    0);
    } else {
        /* Pen */
        emit(fd, EV_KEY, BTN_TOOL_PEN,    1);
        emit(fd, EV_KEY, BTN_TOOL_RUBBER, 0);
    }

    /* Touch / proximity */
    emit(fd, EV_KEY, BTN_TOUCH, touch ? 1 : 0);
    emit(fd, EV_ABS, ABS_DISTANCE, touch ? 0 : 1);

    /* Buttons */
    emit(fd, EV_KEY, BTN_STYLUS,  stylus_btn  ? 1 : 0);
    emit(fd, EV_KEY, BTN_STYLUS2, stylus_btn2 ? 1 : 0);

    /* Axes */
    emit(fd, EV_ABS, ABS_X,        x);
    emit(fd, EV_ABS, ABS_Y,        y);
    emit(fd, EV_ABS, ABS_PRESSURE, pressure);
    emit(fd, EV_ABS, ABS_TILT_X,   0);   /* stub: no tilt data source */
    emit(fd, EV_ABS, ABS_TILT_Y,   0);   /* stub: no tilt data source */

    syn(fd);
}

/* ── Tablet-mode switch device ──────────────────────────────────────── */

int uinput_sink_create_tablet_switch(void)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        perror("uinput_sink: open /dev/uinput");
        return -1;
    }

    /* EV_SW: switches */
    if (uinput_ioctl(fd, UI_SET_EVBIT, (void *)(long)EV_SW) < 0)
        goto fail_switch;

    if (uinput_ioctl(fd, UI_SET_SWBIT, (void *)(long)SW_TABLET_MODE) < 0)
        goto fail_switch;

    /* Device identity */
    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "BT-MCU Tablet Switch");
    usetup.id.bustype = BUS_USB;
    usetup.id.vendor   = 0x12D1;
    usetup.id.product = 0x10B8;
    usetup.id.version = 1;

    if (uinput_ioctl(fd, UI_DEV_SETUP, &usetup) < 0)
        goto fail_switch;

    if (uinput_ioctl(fd, UI_DEV_CREATE, NULL) < 0)
        goto fail_switch;

    fprintf(stderr, "uinput_sink: created tablet-switch device \"%s\" (fd=%d)\n",
            usetup.name, fd);

    return fd;

fail_switch:
    perror("uinput_sink: tablet-switch creation failed");
    close(fd);
    return -1;
}

void uinput_sink_emit_tablet_switch(int fd, bool tablet_mode)
{
    if (fd < 0)
        return;

    emit(fd, EV_SW, SW_TABLET_MODE, tablet_mode ? 1 : 0);
    syn(fd);
}

/* ── Cleanup ────────────────────────────────────────────────────────── */

void uinput_sink_destroy(int fd)
{
    if (fd < 0)
        return;

    /* Best-effort: tell kernel to destroy the device */
    ioctl(fd, UI_DEV_DESTROY, NULL);
    close(fd);
}
