#ifndef UINPUT_SINK_H
#define UINPUT_SINK_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Stylus device ──────────────────────────────────────────────────── */

/*
 * Create and register a uinput stylus device.
 *
 * Capabilities registered:
 *   ABS_X, ABS_Y          (0..32767, screen coordinates)
 *   ABS_PRESSURE           (0..4095, 12-bit compatible)
 *   ABS_TILT_X, ABS_TILT_Y (-90..90, stub – no real data source yet)
 *   ABS_DISTANCE           (0..1, pen in/out of proximity)
 *   BTN_STYLUS, BTN_STYLUS2
 *   BTN_TOUCH
 *   BTN_TOOL_PEN, BTN_TOOL_RUBBER
 *
 * Device identity: Vendor 0x12D1 (Huawei), Product 0x10B8, name "BT-MCU Stylus"
 *
 * Returns the uinput fd on success, -1 on error (errno set).
 */
int uinput_sink_create_stylus(void);

/*
 * Emit a complete stylus state report.
 *
 *   x, y:        coordinates (0..32767).
 *                NOTE: Real coordinate data comes from the touch raw-data
 *                pipeline (Himax controller), not from the BT-MCU pen
 *                HID channel.  This function accepts coordinates from
 *                whatever source provides them; if unavailable, pass
 *                fixed values (e.g. 16384, 16384 for screen centre).
 *
 *   pressure:    pressure value (0..4095).
 *   tool:        0 = pen (BTN_TOOL_PEN), 1 = eraser (BTN_TOOL_RUBBER).
 *   touch:       true = tip contacting surface (BTN_TOUCH pressed).
 *   stylus_btn:  true = barrel button pressed (BTN_STYLUS pressed).
 *   stylus_btn2: true = secondary button (BTN_STYLUS2 pressed).
 */
void uinput_sink_emit_stylus(int fd,
                             int x, int y,
                             int pressure,
                             int tool,
                             bool touch,
                             bool stylus_btn,
                             bool stylus_btn2);

/* ── Tablet-mode switch device ──────────────────────────────────────── */

/*
 * Create a uinput switch device that reports SW_TABLET_MODE.
 * This allows GNOME / KDE to react to keyboard detach / attach events.
 *
 * Device identity: name "BT-MCU Tablet Switch"
 *
 * Returns the uinput fd on success, -1 on error.
 */
int uinput_sink_create_tablet_switch(void);

/*
 * Emit a tablet-mode switch event.
 *   tablet_mode: true  = keyboard detached → tablet mode.
 *                false = keyboard attached → laptop mode.
 */
void uinput_sink_emit_tablet_switch(int fd, bool tablet_mode);

/* ── Cleanup ────────────────────────────────────────────────────────── */

/*
 * Destroy a uinput device (ioctl UI_DEV_DESTROY) and close the fd.
 * Safe to call with -1 (no-op).
 */
void uinput_sink_destroy(int fd);

#ifdef __cplusplus
}
#endif

#endif /* UINPUT_SINK_H */
