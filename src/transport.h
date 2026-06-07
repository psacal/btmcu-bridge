#ifndef TRANSPORT_H
#define TRANSPORT_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Constants ─────────────────────────────────────────────────────── */

#define HID_REPORT_SIZE       64
#define TRANSPORT_MAX_PATH    256
#define TRANSPORT_MAX_PHYS    256
#define TRANSPORT_MAX_NAME    256
#define TRANSPORT_MAX_DEVICES 64

/* ── Device descriptor ──────────────────────────────────────────────── */

typedef struct {
    char     dev_path[TRANSPORT_MAX_PATH];   /* /dev/hidrawN       */
    char     phys[TRANSPORT_MAX_PHYS];       /* HID physical path  */
    char     name[TRANSPORT_MAX_NAME];       /* HID device name    */
    uint16_t vendor_id;
    uint16_t product_id;
    int      bus_type;                       /* BUS_USB etc.       */
} hidraw_device_t;

/* ── Transport context (opaque) ─────────────────────────────────────── */

typedef struct transport_ctx transport_ctx_t;

/* ── Device scanning ────────────────────────────────────────────────── */

/*
 * Scan /dev/hidraw* for matching BT-MCU devices.
 *
 * On Linux there is no GUID-based HID discovery.  We iterate
 * /dev/hidraw0 through /dev/hidraw63 and probe each one via
 * HIDIOCGRAWINFO / HIDIOCGRAWPHYS.
 *
 * Matching rules (from EGoTouchRev dual-channel architecture):
 *   Event channel:    VID 0x12D1, PID 0x10B8, phys ends with "input0"
 *   Pressure channel: VID 0x12D1, PID 0x10B8, phys ends with "input1"
 *
 * Returns the number of matched devices written to `devices`.
 * `max_devices` is the capacity of the caller-supplied array.
 */
int transport_scan_devices(hidraw_device_t *devices, int max_devices);

/*
 * Convenience: return the first device matching the given phys
 * suffix (e.g. "input0" for event, "input1" for pressure).
 * Returns NULL if not found.  The returned pointer is heap-allocated
 * and must be freed by the caller via transport_free_device_list().
 */
hidraw_device_t *transport_find_by_phys_suffix(const char *suffix);

/*
 * Free the result of transport_scan_devices / transport_find_by_phys_suffix.
 */
void transport_free_device_list(hidraw_device_t *devices);

/* ── Transport open / close ─────────────────────────────────────────── */

/*
 * Open a hidraw device by path (e.g. "/dev/hidraw3").
 * Returns NULL on failure; errno is set.
 */
transport_ctx_t *transport_open(const char *path);

/*
 * Close the transport and free all resources.
 * Safe to call with NULL.
 */
void transport_close(transport_ctx_t *ctx);

/* ── I/O ────────────────────────────────────────────────────────────── */

/*
 * Return the underlying file descriptor for epoll / select integration.
 * Returns -1 if the transport is not open.
 */
int transport_get_fd(transport_ctx_t *ctx);

/*
 * Read one HID report into buf (must be at least HID_REPORT_SIZE bytes).
 * Returns the number of bytes read on success.
 * Returns 0 on timeout (no data within timeout_ms).
 * Returns -1 on error; errno is set.
 *
 * timeout_ms:  0 = non-blocking, -1 = block forever, >0 = timeout.
 */
int transport_read(transport_ctx_t *ctx, uint8_t *buf, int timeout_ms);

/*
 * Write a HID report.  len is typically HID_REPORT_SIZE for hidraw.
 * Returns 0 on success, -1 on error.
 */
int transport_write(transport_ctx_t *ctx, const uint8_t *buf, size_t len);

/* ── State queries ──────────────────────────────────────────────────── */

bool transport_is_open(const transport_ctx_t *ctx);
const char *transport_get_path(const transport_ctx_t *ctx);
const char *transport_get_name(const transport_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* TRANSPORT_H */
