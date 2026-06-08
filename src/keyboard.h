#ifndef KEYBOARD_H
#define KEYBOARD_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Forward declaration ────────────────────────────────────────────── */

struct transport_ctx;

/* ── HID report / target IDs ───────────────────────────────────────── */

#define KB_REPORT_ID_CMD    0x05
#define KB_REPORT_ID_DETACH 0x09
#define KB_REPORT_ID_PEN    0x07

/*
 * Target IDs — confirmed by Ghidra decompilation of
 * InteractInfoWithMCU.dll CoreHidCommand (FUN_180009a40).
 *
 * Keyboard battery uses Target=0x38 (non-standard).
 * Pen battery uses Target=0x08 (non-standard).
 * Detach module uses Target=0x00.
 */
#define KB_TARGET_ID_DETACH         0x00
#define KB_TARGET_ID_PEN            0x01
#define KB_TARGET_ID_KBD            0x02
#define KB_TARGET_ID_PEN_BATTERY    0x08   /* GetPenBattery */
#define KB_TARGET_ID_KBD_BATTERY    0x38   /* GetKbdBattery */

/* ── Known commands ─────────────────────────────────────────────────── */

/* ── Ghidra-confirmed command IDs (CoreHidCommand case table @ FUN_180009a40) ── */
#define KB_CMD_MODULE_VERSION   0x00
#define KB_CMD_SERIAL_NUMBER    0x01
#define KB_CMD_HARDWARE_VERSION 0x02
#define KB_CMD_FIRMWARE_VERSION 0x01   /* Ghidra: QueryFirmwareInfo case 1 → Report=0x05 Target=0x02 Cmd=0x01 */
#define KB_CMD_KBD_BATTERY      0x0C   /* Ghidra: CoreHidCommand case 12 → Report=0x05 Target=0x38 Cmd=0x0C */
#define KB_CMD_PEN_BATTERY      0x0B   /* Ghidra: CoreHidCommand case 11 → Report=0x07 Target=0x08 Cmd=0x0B */
#define KB_CMD_DETACH_QUERY     0x09   /* Ghidra: CoreHidCommand case 9  → Report=0x09 Target=0x00 Cmd=0x09 */
#define KB_CMD_DETACH_STATUS    0x31
#define KB_CMD_CONN_STATUS      0x12

/* ── Response packet offsets (Ghidra-confirmed) ────────────────────── */

/*
 * Response format (from ReadThread FUN_180009440):
 *   Offset 0-3:  reserved
 *   Offset 4:    Target ID (echo)
 *   Offset 5:    Command ID (echo)
 *   Offset 6:    (unknown)
 *   Offset 7:    Payload Length
 *   Offset 8-63: Payload Data
 */
#define KB_RESP_OFF_TARGET  4
#define KB_RESP_OFF_CMD     5
#define KB_RESP_OFF_LEN     7
#define KB_RESP_OFF_PAYLOAD 8

/* ── Keyboard battery fields ───────────────────────────────────────── */

#define KB_BATT_FIELD_COUNT     15

typedef struct {
    uint8_t  raw[32];
    size_t   raw_len;

    uint8_t  percentage;         /* selector 0:  response[0]    */
    uint16_t field_1;            /* selector 1:  response[1-2]  */
    uint16_t field_2;            /* selector 2:  response[3-4]  */
    uint16_t field_3;            /* selector 3:  response[5-6]  */
    uint16_t field_4;            /* selector 4:  response[7-8]  */
    uint16_t field_6;            /* selector 6:  response[11-12] */
    uint16_t field_7;            /* selector 7:  response[13-14] */
    uint16_t field_8;            /* selector 8:  response[15-16] */
    uint16_t field_9;            /* selector 9:  response[17-18] */
    uint16_t field_10;           /* selector 10: response[19-20] */
    uint16_t field_11;           /* selector 11: response[21-22] */
    uint16_t field_12;           /* selector 12: response[23-24] */
    uint16_t field_13;           /* selector 13: response[25-26] */
    uint16_t field_14;           /* selector 14: response[27-28] */
} kb_battery_t;

/* ── Keyboard engine ────────────────────────────────────────────────── */

/*
 * All byte-level parsing below is confirmed by Ghidra decompilation of
 * InteractInfoWithMCU.dll (HidWriteRead + HidReadThread).
 *
 * Remaining work:
 *   - firmware version string extraction (Cmd 0x03 response)
 *   - keyboard connection/charging event semantics (field interpretation)
 */
typedef struct {
    bool         connected;
    bool         detached;          /* true = keyboard physically detached */
    bool         charging;

    kb_battery_t battery;
    bool         battery_valid;

    char         fw_version[32];
    bool         fw_valid;
} keyboard_engine_t;

/* ── Initialisation ─────────────────────────────────────────────────── */

void keyboard_engine_init(keyboard_engine_t *eng);

/* ── Packet building ────────────────────────────────────────────────── */

/*
 * Build a HID command packet (8-byte header, no payload).
 *
 *   out[0] = report_id     out[4] = target
 *   out[1] = 0x00           out[5] = cmd
 *   out[2] = 0x02           out[6] = 0x11
 *   out[3] = 0x00           out[7] = 0x00
 *
 * Returns 8 (bytes written).
 */
size_t keyboard_build_packet(uint8_t *out, uint8_t report_id,
                             uint8_t target, uint8_t cmd);

/* ── Queries (synchronous: send + wait for response) ────────────────── */

/* keyboard_query_battery — Report=0x05, Target=0x38, Cmd=0x08.
 * Blocks ~1 s. Fills eng->battery from 15-field response. */
int keyboard_query_battery(keyboard_engine_t *eng,
                           struct transport_ctx *transport);

/* keyboard_query_firmware — Report=0x05, Target=0x02, Cmd=0x03.
 * 50ms post-send delay per DLL. String extraction TODO. */
int keyboard_query_firmware(keyboard_engine_t *eng,
                            struct transport_ctx *transport);

/* keyboard_query_pen_battery — Report=0x07, Target=0x08, Cmd=0x08.
 * Returns battery pct (0-100), -1 error, -2 timeout. */
int keyboard_query_pen_battery(struct transport_ctx *transport);

/* keyboard_query_detach — Report=0x09, Target=0x00, Cmd=0x09.
 * Active detach-status query. Blocks ~1 s.
 * Sets eng->detached from response payload[0].
 * Returns 0 on success, -1 on error, -2 on timeout. */
int keyboard_query_detach(keyboard_engine_t *eng,
                          struct transport_ctx *transport);

/* ── Passive event detection ────────────────────────────────────────── */

/*
 * Check if a raw HID packet is a detach notification (Report 0x09).
 * Returns true if packet[0] == 0x09.
 */
bool keyboard_is_detach_packet(const uint8_t *packet, size_t len);

/*
 * Process a passive detach event pushed by the MCU (Report 0x09).
 * Extracts the detach flag from payload[0]:
 *   payload[0] != 0  →  keyboard detached (SW_TABLET_MODE=1)
 *   payload[0] == 0  →  keyboard attached (SW_TABLET_MODE=0)
 *
 * Sets eng->detached accordingly.
 * Returns true if the packet was successfully parsed.
 */
bool keyboard_process_detach_event(keyboard_engine_t *eng,
                                   const uint8_t *packet, size_t len);

/* ── Generic packet processor ───────────────────────────────────────── */

/*
 * Dispatch keyboard HID packets:
 *   Report 0x05 → command response (battery, firmware, etc.)
 *   Report 0x09 → detach event
 * Returns true if the packet was recognised.
 */
bool keyboard_process_packet(keyboard_engine_t *eng,
                             const uint8_t *packet, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* KEYBOARD_H */
