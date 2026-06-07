/*
 * transport.c — Linux hidraw transport layer
 *
 * Port of EGoTouchRev's IPenUsbTransport / PenUsbTransportWin32
 * to the Linux hidraw kernel interface.
 *
 * The BT-MCU composite HID device exposes two interfaces:
 *   col00 (input0) — Event channel: commands + events (Report ID 0x07)
 *   col01 (input1) — Pressure channel: 0x55 pressure reports
 *
 * Both use 64-byte HID reports read via /dev/hidraw.
 */

#include "transport.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/hidraw.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

/* ── Transport context ──────────────────────────────────────────────── */

struct transport_ctx {
    int  fd;
    char dev_path[TRANSPORT_MAX_PATH];
    char dev_name[TRANSPORT_MAX_NAME];
    char dev_phys[TRANSPORT_MAX_PHYS];
    uint16_t vendor_id;
    uint16_t product_id;
    bool is_open;
};

/* ── Helper: probe a single /dev/hidrawN ───────────────────────────── */

static bool probe_hidraw(const char *path,
                         uint16_t *vid, uint16_t *pid,
                         char *name, size_t name_sz,
                         char *phys, size_t phys_sz)
{
    int fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd < 0)
        return false;

    struct hidraw_devinfo info;
    memset(&info, 0, sizeof(info));

    bool ok = true;

    if (ioctl(fd, HIDIOCGRAWINFO, &info) < 0)
        ok = false;

    if (ok && vid)  *vid  = info.vendor;
    if (ok && pid)  *pid  = info.product;

    if (ok && name) {
        memset(name, 0, name_sz);
        if (ioctl(fd, HIDIOCGRAWNAME(name_sz), name) < 0)
            name[0] = '\0';
    }

    if (ok && phys) {
        memset(phys, 0, phys_sz);
        if (ioctl(fd, HIDIOCGRAWPHYS(phys_sz), phys) < 0)
            phys[0] = '\0';
    }

    close(fd);
    return ok;
}

/* ── Device scanning ────────────────────────────────────────────────── */

int transport_scan_devices(hidraw_device_t *devices, int max_devices)
{
    int count = 0;

    for (int i = 0; i < TRANSPORT_MAX_DEVICES && count < max_devices; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/hidraw%d", i);

        struct stat st;
        if (stat(path, &st) < 0)
            continue;  /* device does not exist, keep scanning */

        uint16_t vid = 0, pid = 0;
        char name[TRANSPORT_MAX_NAME] = {0};
        char phys[TRANSPORT_MAX_PHYS] = {0};

        if (!probe_hidraw(path, &vid, &pid, name, sizeof(name),
                          phys, sizeof(phys)))
            continue;

        /* Match BT-MCU: Vendor 0x12D1 (Huawei), Product 0x10B8 */
        if (vid != 0x12D1 || pid != 0x10B8)
            continue;

        hidraw_device_t *dev = &devices[count];
        memset(dev, 0, sizeof(*dev));
        strncpy(dev->dev_path, path, TRANSPORT_MAX_PATH - 1);
        strncpy(dev->name, name, TRANSPORT_MAX_NAME - 1);
        strncpy(dev->phys, phys, TRANSPORT_MAX_PHYS - 1);
        dev->vendor_id  = vid;
        dev->product_id = pid;
        dev->bus_type   = BUS_USB;   /* all BT-MCU devices are USB HID */
        count++;
    }

    return count;
}

hidraw_device_t *transport_find_by_phys_suffix(const char *suffix)
{
    hidraw_device_t devices[TRANSPORT_MAX_DEVICES];
    int n = transport_scan_devices(devices, TRANSPORT_MAX_DEVICES);

    for (int i = 0; i < n; i++) {
        size_t phys_len = strlen(devices[i].phys);
        size_t suffix_len = strlen(suffix);

        if (phys_len >= suffix_len &&
            strcmp(devices[i].phys + phys_len - suffix_len, suffix) == 0) {
            hidraw_device_t *result = malloc(sizeof(hidraw_device_t));
            if (result)
                memcpy(result, &devices[i], sizeof(hidraw_device_t));
            return result;
        }
    }

    return NULL;
}

void transport_free_device_list(hidraw_device_t *devices)
{
    free(devices);
}

/* ── Transport open / close ─────────────────────────────────────────── */

transport_ctx_t *transport_open(const char *path)
{
    transport_ctx_t *ctx = calloc(1, sizeof(transport_ctx_t));
    if (!ctx)
        return NULL;

    ctx->fd = open(path, O_RDWR);
    if (ctx->fd < 0) {
        free(ctx);
        return NULL;
    }

    strncpy(ctx->dev_path, path, TRANSPORT_MAX_PATH - 1);
    ctx->is_open = true;

    /* Read device metadata */
    struct hidraw_devinfo info;
    if (ioctl(ctx->fd, HIDIOCGRAWINFO, &info) == 0) {
        ctx->vendor_id  = info.vendor;
        ctx->product_id = info.product;
    }

    if (ioctl(ctx->fd, HIDIOCGRAWNAME(TRANSPORT_MAX_NAME), ctx->dev_name) < 0)
        ctx->dev_name[0] = '\0';

    if (ioctl(ctx->fd, HIDIOCGRAWPHYS(TRANSPORT_MAX_PHYS), ctx->dev_phys) < 0)
        ctx->dev_phys[0] = '\0';

    return ctx;
}

void transport_close(transport_ctx_t *ctx)
{
    if (!ctx)
        return;

    if (ctx->fd >= 0)
        close(ctx->fd);

    ctx->fd      = -1;
    ctx->is_open = false;
    free(ctx);
}

/* ── I/O ────────────────────────────────────────────────────────────── */

int transport_get_fd(transport_ctx_t *ctx)
{
    if (!ctx || !ctx->is_open)
        return -1;
    return ctx->fd;
}

int transport_read(transport_ctx_t *ctx, uint8_t *buf, int timeout_ms)
{
    if (!ctx || !ctx->is_open)
        return -1;

    if (timeout_ms != 0) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(ctx->fd, &fds);

        struct timeval tv;
        struct timeval *tvp = NULL;

        if (timeout_ms > 0) {
            tv.tv_sec  = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            tvp = &tv;
        }
        /* timeout_ms == -1: tvp stays NULL → block indefinitely */

        int ready = select(ctx->fd + 1, &fds, NULL, NULL, tvp);
        if (ready < 0)
            return -1;
        if (ready == 0)
            return 0;   /* timeout */
    }

    ssize_t n = read(ctx->fd, buf, HID_REPORT_SIZE);
    if (n < 0)
        return -1;

    return (int)n;
}

int transport_write(transport_ctx_t *ctx, const uint8_t *buf, size_t len)
{
    if (!ctx || !ctx->is_open)
        return -1;

    /* hidraw expects exactly the report size for writes too.
     * If the caller passes less, we pad with zeros. */
    uint8_t tx_buf[HID_REPORT_SIZE];
    memset(tx_buf, 0, HID_REPORT_SIZE);

    size_t copy_len = len < HID_REPORT_SIZE ? len : HID_REPORT_SIZE;
    memcpy(tx_buf, buf, copy_len);

    ssize_t n = write(ctx->fd, tx_buf, HID_REPORT_SIZE);
    if (n < 0)
        return -1;

    return 0;
}

/* ── State queries ──────────────────────────────────────────────────── */

bool transport_is_open(const transport_ctx_t *ctx)
{
    return ctx && ctx->is_open;
}

const char *transport_get_path(const transport_ctx_t *ctx)
{
    if (!ctx)
        return NULL;
    return ctx->dev_path;
}

const char *transport_get_name(const transport_ctx_t *ctx)
{
    if (!ctx)
        return NULL;
    return ctx->dev_name;
}
