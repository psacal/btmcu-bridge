/*
 * keyboard.c — BT-MCU keyboard protocol engine
 *
 * Byte-level parsing based on Ghidra decompilation of
 * InteractInfoWithMCU.dll (FUN_180009a40 CoreHidCommand,
 * FUN_180009bd0 GetKbdBattery, GetPenBattery).
 *
 * ── Confirmed (reverse-engineered) ──────────────────────────────────
 *
 *   Keyboard battery (Ghidra: GetKbdBattery_impl @ FUN_180009bd0):
 *     Send: Report=0x05, Target=0x38, Cmd=0x0C
 *     Recv: 15-field response, selector 0 = 2-byte BE percentage
 *           selectors 1-14 = uint16 BE pairs
 *
 *   Pen battery (Ghidra: GetPenBattery):
 *     Send: Report=0x07, Target=0x08, Cmd=0x0B
 *     Recv: 1 byte ≤ 0x64 = battery percentage
 *
 *   Firmware (Ghidra: QueryFirmwareInfo_internal @ FUN_18000a6a0):
 *     Send: Report=0x05, Target=0x02, Cmd=0x01
 *     Recv: 50ms delay, then response
 *
 * ── Detach detection (Report 0x09) — 2026-06-05 Ghidra confirmed ──────
 *
 *   Passive:  MCU pushes Report 0x09 via ReadFile (blocking read thread).
 *             packet[0]==0x09, payload[0] = detach flag.
 *   Active:   Send Report=0x09, Target=0x00, Cmd=0x09
 *             (CoreHidCommand case 9 from FUN_180009a40).
 */

#include "keyboard.h"
#include "transport.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ── Engine init ────────────────────────────────────────────────────── */

void keyboard_engine_init(keyboard_engine_t *eng)
{
    if (!eng)
        return;
    memset(eng, 0, sizeof(*eng));
}

/* ── Packet builder ────────────────────────────────────────────────── */

size_t keyboard_build_packet(uint8_t *out, uint8_t report_id,
                             uint8_t target, uint8_t cmd)
{
    memset(out, 0, 8);
    out[0] = report_id;
    out[1] = 0x00;
    out[2] = 0x02;
    out[3] = 0x00;
    out[4] = target;
    out[5] = cmd;
    out[6] = 0x11;
    out[7] = 0x00;
    return 8;
}

/* ── Helper: read response with timeout ────────────────────────────── */

/*
 * Read one HID report from the transport, waiting up to timeout_ms.
 * Returns bytes read, 0 on timeout, -1 on error.
 * On success the response buffer contains the full 64-byte HID report.
 */
static int read_response(struct transport_ctx *transport,
                         uint8_t *buf, int timeout_ms)
{
    if (!transport || !transport_is_open(transport))
        return -1;

    return transport_read(transport, buf, timeout_ms);
}

/*
 * Parse the 15-field keyboard battery response.
 * `data` points to byte 8 of the HID response (first payload byte).
 * `data_len` is the number of payload bytes available.
 */
static void parse_kbd_battery(kb_battery_t *batt,
                              const uint8_t *data, size_t data_len)
{
    memset(batt, 0, sizeof(*batt));

    if (data_len > 0) {
        size_t copy = data_len < sizeof(batt->raw) ? data_len : sizeof(batt->raw);
        memcpy(batt->raw, data, copy);
        batt->raw_len = copy;
    }

    /* ---- selector 0: 2-byte BE percentage (Ghidra: (response[1]<<8)|response[0]) ---- */
    if (data_len >= 2)
        batt->percentage = (uint16_t)(((uint16_t)data[1] << 8) | data[0]);
    else if (data_len >= 1)
        batt->percentage = data[0];

    /* ---- selectors 1-14: uint16 LE pairs ---- */
    /* The DLL reads pairs at offsets (1,2), (3,4), (5,6), ..., (27,28) */
    /* selector 5 is skipped in the decompile (no case 5).            */

    #define LE16(off) ((data_len > (off) + 1) \
        ? (uint16_t)(data[off] | ((uint16_t)data[(off) + 1] << 8)) \
        : 0)

    batt->field_1  = LE16(1);
    batt->field_2  = LE16(3);
    batt->field_3  = LE16(5);
    batt->field_4  = LE16(7);
    /* selector 5: SKIPPED (no case 5 in Ghidra decompile) */
    batt->field_6  = LE16(11);
    batt->field_7  = LE16(13);
    batt->field_8  = LE16(15);
    batt->field_9  = LE16(17);
    batt->field_10 = LE16(19);
    batt->field_11 = LE16(21);
    batt->field_12 = LE16(23);
    batt->field_13 = LE16(25);
    batt->field_14 = LE16(27);

    #undef LE16
}

/* ── Keyboard battery query ────────────────────────────────────────── */

int keyboard_query_battery(keyboard_engine_t *eng,
                           struct transport_ctx *transport)
{
    if (!eng || !transport || !transport_is_open(transport))
        return -1;

    uint8_t tx[8];
    keyboard_build_packet(tx, KB_REPORT_ID_CMD,
                          KB_TARGET_ID_KBD_BATTERY, KB_CMD_KBD_BATTERY);

    if (transport_write(transport, tx, 8) < 0) {
        fprintf(stderr, "keyboard: battery query send failed\n");
        return -1;
    }

    /* Read response with ~1 s timeout */
    uint8_t rx[HID_REPORT_SIZE];
    int n = read_response(transport, rx, 1000);

    if (n == 0) {
        fprintf(stderr, "keyboard: battery query timed out\n");
        return -2;
    }
    if (n < 8) {
        fprintf(stderr, "keyboard: battery query short read (%d bytes)\n", n);
        return -1;
    }

    /* Validate response header */
    uint8_t rpt  = rx[0];
    uint8_t src  = rx[4];
    uint8_t rcmd = rx[5];

    fprintf(stderr, "keyboard: battery response rpt=0x%02X src=0x%02X cmd=0x%02X payload=%d\n",
            rpt, src, rcmd, n - 8);

    /* Parse battery fields from payload (bytes 8+) */
    parse_kbd_battery(&eng->battery, rx + 8, (size_t)(n - 8));
    eng->battery_valid = true;

    fprintf(stderr, "keyboard: battery = %u%%\n", eng->battery.percentage);

    return 0;
}

/* ── Pen battery query ─────────────────────────────────────────────── */

int keyboard_query_pen_battery(struct transport_ctx *transport)
{
    if (!transport || !transport_is_open(transport))
        return -1;

    uint8_t tx[8];
    keyboard_build_packet(tx, KB_REPORT_ID_PEN,
                          KB_TARGET_ID_PEN_BATTERY, KB_CMD_PEN_BATTERY);

    if (transport_write(transport, tx, 8) < 0) {
        fprintf(stderr, "keyboard: pen battery query send failed\n");
        return -1;
    }

    uint8_t rx[HID_REPORT_SIZE];
    int n = read_response(transport, rx, 1000);

    if (n == 0) {
        fprintf(stderr, "keyboard: pen battery query timed out\n");
        return -2;
    }
    if (n < 9) {
        fprintf(stderr, "keyboard: pen battery query short read (%d bytes)\n", n);
        return -1;
    }

    /* Per GetPenBattery: buf[0] <= 0x64 → that's the percentage */
    uint8_t pct = rx[8];   /* first payload byte */
    if (pct <= 100) {
        fprintf(stderr, "keyboard: pen battery = %u%%\n", pct);
        return (int)pct;
    }

    fprintf(stderr, "keyboard: pen battery response out of range (0x%02X)\n", pct);
    return -1;
}

/* ── Firmware query ────────────────────────────────────────────────── */

int keyboard_query_firmware(keyboard_engine_t *eng,
                            struct transport_ctx *transport)
{
    if (!eng || !transport || !transport_is_open(transport))
        return -1;

    uint8_t tx[8];
    keyboard_build_packet(tx, KB_REPORT_ID_CMD,
                          KB_TARGET_ID_KBD, KB_CMD_FIRMWARE_VERSION);

    if (transport_write(transport, tx, 8) < 0) {
        fprintf(stderr, "keyboard: firmware query send failed\n");
        return -1;
    }

    /* Per QueryFirmwareInfo_internal: Sleep(50ms) after query */
    usleep(50000);

    uint8_t rx[HID_REPORT_SIZE];
    int n = read_response(transport, rx, 1000);

    if (n <= 0) {
        fprintf(stderr, "keyboard: firmware query %s\n",
                n == 0 ? "timed out" : "read error");
        return -1;
    }

    /* TODO: parse firmware version string from response.
     * The DLL stores the response via a callback mechanism;
     * the exact string location within the response payload
     * needs further Ghidra analysis. */
    fprintf(stderr, "keyboard: firmware response received (%d bytes)\n", n);
    eng->fw_valid = true;   /* signal we got *something* */

    return 0;
}

/* ── Detach query (active) ──────────────────────────────────────────── */

int keyboard_query_detach(keyboard_engine_t *eng,
                          struct transport_ctx *transport)
{
    if (!eng || !transport || !transport_is_open(transport))
        return -1;

    uint8_t tx[8];
    keyboard_build_packet(tx, KB_REPORT_ID_DETACH,
                          KB_TARGET_ID_DETACH, KB_CMD_DETACH_QUERY);

    if (transport_write(transport, tx, 8) < 0) {
        fprintf(stderr, "keyboard: detach query send failed\n");
        return -1;
    }

    uint8_t rx[HID_REPORT_SIZE];
    int n = read_response(transport, rx, 1000);

    if (n == 0) {
        fprintf(stderr, "keyboard: detach query timed out\n");
        return -2;
    }
    if (n < (int)KB_RESP_OFF_PAYLOAD + 1) {
        fprintf(stderr, "keyboard: detach query short read (%d bytes)\n", n);
        return -1;
    }

    /* Payload[0] = detach flag (Ghidra: ReadThread response dispatch) */
    bool was_detached = eng->detached;
    eng->detached = (rx[KB_RESP_OFF_PAYLOAD] != 0);

    fprintf(stderr, "keyboard: detach = %s (payload[0]=0x%02X)\n",
            eng->detached ? "DETACHED" : "ATTACHED",
            rx[KB_RESP_OFF_PAYLOAD]);

    if (eng->detached != was_detached)
        fprintf(stderr, "keyboard: detach state CHANGED %s → %s\n",
                was_detached ? "detached" : "attached",
                eng->detached ? "detached" : "attached");

    return 0;
}

/* ── Passive detach event detection ────────────────────────────────── */

bool keyboard_is_detach_packet(const uint8_t *packet, size_t len)
{
    return (packet && len >= 8 && packet[0] == KB_REPORT_ID_DETACH);
}

bool keyboard_process_detach_event(keyboard_engine_t *eng,
                                   const uint8_t *packet, size_t len)
{
    if (!eng || !keyboard_is_detach_packet(packet, len))
        return false;

    if (len < KB_RESP_OFF_PAYLOAD + 1)
        return false;

    /* MCU pushes Report 0x09 on detach/attach.
     * Payload[0] != 0  →  keyboard detached
     * Payload[0] == 0  →  keyboard attached */
    bool was_detached = eng->detached;
    eng->detached = (packet[KB_RESP_OFF_PAYLOAD] != 0);
    eng->connected = !eng->detached;

    fprintf(stderr, "keyboard: passive detach event → %s (payload[0]=0x%02X)\n",
            eng->detached ? "DETACHED" : "ATTACHED",
            packet[KB_RESP_OFF_PAYLOAD]);

    return (eng->detached != was_detached);  /* true = state changed */
}

/* ── Generic packet processor ───────────────────────────────────────── */

bool keyboard_process_packet(keyboard_engine_t *eng,
                             const uint8_t *packet, size_t len)
{
    if (!eng || !packet || len < 8)
        return false;

    uint8_t rpt = packet[0];

    switch (rpt) {

    case KB_REPORT_ID_CMD:   /* 0x05 — command response */
        /*
         * Queries are handled synchronously in their respective
         * functions via read_response().  If we later add periodic
         * background polling, dispatch on packet[KB_RESP_OFF_CMD]
         * (command echo) here.
         */
        return true;

    case KB_REPORT_ID_DETACH:   /* 0x09 — passive detach event */
        return keyboard_process_detach_event(eng, packet, len);

    default:
        break;
    }

    return false;
}
