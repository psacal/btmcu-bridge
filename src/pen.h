#ifndef PEN_H
#define PEN_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Forward declaration ────────────────────────────────────────────── */

struct transport_ctx;

/* ── Event codes (MCU → Host, offset 5 in incoming frame) ──────────── */

typedef enum {
    PEN_EVT_PEN_MODULE          = 0x00,
    PEN_EVT_PEN_CURRENT_FUNC    = 0x2F,
    PEN_EVT_PEN_UNKNOWN_6F      = 0x6F,
    PEN_EVT_PEN_AC_STATUS       = 0x70,
    PEN_EVT_PEN_CONN_STATUS     = 0x71,
    PEN_EVT_PEN_CUR_STATUS      = 0x72,
    PEN_EVT_PEN_TYPE_INFO       = 0x73,
    PEN_EVT_PEN_ROTATE_ANGLE    = 0x74,
    PEN_EVT_PEN_TOUCH_MODE      = 0x75,
    PEN_EVT_PEN_GLOBAL_PREVENT  = 0x76,
    PEN_EVT_PEN_SCREEN_STATUS   = 0x77,
    PEN_EVT_PEN_HOLSTER         = 0x78,
    PEN_EVT_PEN_FREQ_JUMP       = 0x79,
    PEN_EVT_PEN_REP_PARAM       = 0x7B,
    PEN_EVT_PEN_GLOBAL_ANNOT    = 0x7C,
    PEN_EVT_ERASER_TOGGLE       = 0x7F,
} pen_event_code_t;

/* ── Command IDs (Host → MCU, uint16 LE in header offset 4-5) ──────── */

typedef enum {
    PEN_CMD_QUERY_PEN_STATUS = 0x7101,
    PEN_CMD_QUERY_PEN_INFO   = 0x7701,
    PEN_CMD_INIT_PARAM_SET   = 0x7D01,
    PEN_CMD_PAIR_INFO_SET    = 0x7E01,
    PEN_CMD_EVENT_ACK        = 0x8001,
} pen_command_id_t;

/* ── Pen current mode (payload[0] of event 0x72) ───────────────────── */

typedef enum {
    PEN_MODE_UNKNOWN  = 0,
    PEN_MODE_WRITING  = 1,
    PEN_MODE_HOVERING = 2,
    PEN_MODE_ERASER   = 3,
} pen_mode_t;

/* ── Parsed results ─────────────────────────────────────────────────── */

typedef struct {
    uint8_t        event_code;
    const uint8_t *payload;
    size_t         payload_len;
} pen_parsed_event_t;

typedef struct {
    uint8_t  freq1;
    uint8_t  freq2;
    uint16_t pressure[4];    /* raw uint16 LE from packet */
    uint16_t pressure_max;   /* max of the four channels    */
} pen_pressure_report_t;

/* ── Handshake state machine ────────────────────────────────────────── */

typedef enum {
    PEN_HS_IDLE = 0,
    PEN_HS_SENT_FIRST_QUERIES,      /* sent 0x7101 + 0x7701              */
    PEN_HS_AWAITING_0x77,            /* waiting for PEN_SCREEN_STATUS     */
    PEN_HS_SENT_SECOND_0x7701,       /* sent second 0x7701 after 0x77     */
    PEN_HS_AWAITING_0x7B,            /* waiting for PEN_REP_PARAM (0x7B)  */
    PEN_HS_RUNNING,                  /* pressure data now flowing         */
} pen_handshake_state_t;

/* ── Engine ─────────────────────────────────────────────────────────── */

typedef struct {
    pen_handshake_state_t  hs_state;
    bool                   init_param_sent;

    /* Semantic state (mirrors MCU-reported state) */
    bool     pen_connected;
    uint8_t  stylus_id;
    uint8_t  current_mode;       /* pen_mode_t */
    bool     eraser_toggle;
    uint8_t  rotate_angle;
    bool     holster;
    bool     ac_connected;
    bool     touch_mode;

    /* Handshake internals */
    uint8_t  init_param_payload[32];
    size_t   init_param_len;
} pen_engine_t;

/* ── Lookup helpers (shared with btmcu-tune for display) ────────────── */

const char *pen_event_name(uint8_t event_code);
const char *pen_command_name(uint16_t command_id);
const char *pen_mode_name(uint8_t mode);
const char *pen_handshake_state_name(pen_handshake_state_t state);

/*
 * Return the ACK code for an event, or -1 if no ACK should be sent.
 * (Events 0x00 and 0x6F must NOT be ACKed per EGoTouchRev.)
 */
int pen_ack_code_for_event(uint8_t event_code);

/* ── Packet builders ────────────────────────────────────────────────── */

/*
 * Build a command packet (8 bytes, no payload) into `out`.
 * `out` must be at least 8 bytes.  Returns the length written (8).
 */
size_t pen_build_command(uint8_t *out, pen_command_id_t cmd);

/*
 * Build a command packet with payload (8 + payload_len bytes).
 * Returns total length written.
 */
size_t pen_build_command_payload(uint8_t *out, pen_command_id_t cmd,
                                 const uint8_t *payload, size_t payload_len);

/*
 * Build an ACK packet (8 + 1 byte ACK code).  Returns total length (9).
 */
size_t pen_build_ack(uint8_t *out, uint8_t ack_code);

/*
 * Build the factory init-protocol-params command (0x7D01 with the
 * standard 32-byte factory payload).  Returns total length (40).
 */
size_t pen_build_factory_init_params(uint8_t *out);

/* ── Core engine API ────────────────────────────────────────────────── */

void pen_engine_init(pen_engine_t *eng);

/*
 * Start handshake on the event channel.
 * Sends 0x7101 + 0x7701 and advances state to AWAITING_0x77.
 * Returns 0 on success, -1 on transport write failure.
 */
int pen_start_handshake(pen_engine_t *eng, struct transport_ctx *evt_trans);

/*
 * Try to parse an incoming packet as an MCU event frame.
 * The frame signature is: packet[2] == 0x07 && packet[4] == 0x01.
 * Returns true if parsed successfully and fills *event.
 */
bool pen_parse_event(const uint8_t *packet, size_t len,
                     pen_parsed_event_t *event);

/*
 * Process an event through the stateful engine and advance the handshake
 * FSM.  This updates eng->hs_state and eng's semantic fields.
 * Call pen_send_pending() after this to send any required responses.
 */
void pen_process_event(pen_engine_t *eng, const pen_parsed_event_t *event);

/*
 * Send any pending handshake actions (ACK, second 0x7701, 0x7D01 echo).
 * Call after pen_process_event().
 * Returns 0 on success, -1 on failure.
 */
int pen_send_pending(pen_engine_t *eng, struct transport_ctx *evt_trans);

/*
 * Try to parse a pressure packet (0x55 report) from the pressure channel.
 * Signature: packet[0] == 0x55.
 * Returns true if parsed successfully and fills *report.
 */
bool pen_parse_pressure(const uint8_t *packet, size_t len,
                        pen_pressure_report_t *report);

/* ── Battery query ──────────────────────────────────────────────────── */

/*
 * Query pen battery via the event channel.
 *
 * Uses the keyboard-style 8-byte HID header (not the pen 16-bit command):
 *   Report=0x07, Target=0x08, Cmd=0x08
 *
 * Confirmed by Ghidra decompilation of InteractInfoWithMCU.dll
 * GetPenBattery.
 *
 * Blocks up to ~1 s for the response.  Returns battery percentage
 * (0-100) on success, -1 on error, -2 on timeout.
 */
int pen_query_battery(struct transport_ctx *evt_trans);

#ifdef __cplusplus
}
#endif

#endif /* PEN_H */
