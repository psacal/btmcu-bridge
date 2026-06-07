/*
 * pen.c — BT-MCU pen protocol engine
 *
 * 100% port of EGoTouchRev's pen protocol stack:
 *   - PenUsbTypes.h   → event codes, command IDs, ACK table, frame parser
 *   - PenUsbPacketBuilder.h → packet construction
 *   - PenUsbInitSession.h   → handshake state machine
 *   - PenPressurePacketParser.h → 0x55 pressure report parsing
 *
 * References:
 *   /home/user/project/EGoTouchRev/EGoTouchService/Device/btmcu/
 */

#include "pen.h"
#include "transport.h"

#include <stdio.h>
#include <string.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  Lookup tables
 * ═══════════════════════════════════════════════════════════════════════ */

/* ── Event name table ───────────────────────────────────────────────── */

typedef struct {
    uint8_t     code;
    const char *name;
    int         ack_code;   /* -1 = do NOT ACK */
} pen_event_info_t;

static const pen_event_info_t pen_event_table[] = {
    { 0x00, "PEN_MODULE",          -1   },
    { 0x2F, "PEN_CURRENT_FUNC",     0x0B },
    { 0x6F, "PEN_UNKNOWN_6F",      -1   },
    { 0x70, "PEN_AC_STATUS",        0x00 },
    { 0x71, "PEN_CONN_STATUS",      0x01 },
    { 0x72, "PEN_CUR_STATUS",       0x02 },
    { 0x73, "PEN_TYPE_INFO",        0x0D },
    { 0x74, "PEN_ROTATE_ANGLE",     0x03 },
    { 0x75, "PEN_TOUCH_MODE",       0x04 },
    { 0x76, "PEN_GLOBAL_PREVENT",   0x05 },
    { 0x77, "PEN_SCREEN_STATUS",    0x06 },
    { 0x78, "PEN_HOLSTER",          0x07 },
    { 0x79, "PEN_FREQ_JUMP",        0x08 },
    { 0x7B, "PEN_REP_PARAM",        0x0A },
    { 0x7C, "PEN_GLOBAL_ANNOT",     0x0C },
    { 0x7F, "ERASER_TOGGLE",        0x09 },
};

static const size_t pen_event_table_size =
    sizeof(pen_event_table) / sizeof(pen_event_table[0]);

/* ── Command name table ─────────────────────────────────────────────── */

typedef struct {
    uint16_t    id;
    const char *name;
} pen_cmd_info_t;

static const pen_cmd_info_t pen_cmd_table[] = {
    { 0x7101, "QueryPenStatus"   },
    { 0x7701, "QueryPenInfo"     },
    { 0x7D01, "InitParamSet"     },
    { 0x7E01, "PairInfoSet"      },
    { 0x8001, "EventAck"         },
};

static const size_t pen_cmd_table_size =
    sizeof(pen_cmd_table) / sizeof(pen_cmd_table[0]);

/* ── Mode name table ────────────────────────────────────────────────── */

static const char *pen_mode_names[] = {
    [PEN_MODE_UNKNOWN]  = "Unknown",
    [PEN_MODE_WRITING]  = "Writing",
    [PEN_MODE_HOVERING] = "Hovering",
    [PEN_MODE_ERASER]   = "Eraser",
};

static const char *pen_hs_names[] = {
    [PEN_HS_IDLE]                = "IDLE",
    [PEN_HS_SENT_FIRST_QUERIES]  = "SENT_FIRST_QUERIES",
    [PEN_HS_AWAITING_0x77]       = "AWAITING_0x77",
    [PEN_HS_SENT_SECOND_0x7701]  = "SENT_SECOND_0x7701",
    [PEN_HS_AWAITING_0x7B]       = "AWAITING_0x7B",
    [PEN_HS_RUNNING]             = "RUNNING",
};

/* ── Lookup helpers ─────────────────────────────────────────────────── */

static const pen_event_info_t *find_event_info(uint8_t code)
{
    for (size_t i = 0; i < pen_event_table_size; i++) {
        if (pen_event_table[i].code == code)
            return &pen_event_table[i];
    }
    return NULL;
}

static const pen_cmd_info_t *find_cmd_info(uint16_t id)
{
    for (size_t i = 0; i < pen_cmd_table_size; i++) {
        if (pen_cmd_table[i].id == id)
            return &pen_cmd_table[i];
    }
    return NULL;
}

const char *pen_event_name(uint8_t event_code)
{
    const pen_event_info_t *info = find_event_info(event_code);
    return info ? info->name : NULL;
}

const char *pen_command_name(uint16_t command_id)
{
    const pen_cmd_info_t *info = find_cmd_info(command_id);
    return info ? info->name : NULL;
}

const char *pen_mode_name(uint8_t mode)
{
    if (mode > PEN_MODE_ERASER)
        return "Unknown";
    return pen_mode_names[mode];
}

const char *pen_handshake_state_name(pen_handshake_state_t state)
{
    if (state > PEN_HS_RUNNING)
        return "UNKNOWN";
    return pen_hs_names[state];
}

int pen_ack_code_for_event(uint8_t event_code)
{
    const pen_event_info_t *info = find_event_info(event_code);
    if (!info)
        return -1;
    return info->ack_code;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Packet builders  (EGoTouchRev PenUsbPacketBuilder.h)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Outgoing packet header (Host → MCU), 8 bytes:
 *   [0] reportId    = 0x07
 *   [1] hasPayload  = 0x00 or 0x01
 *   [2] protocol    = 0x02
 *   [3] reserved    = 0x00
 *   [4] cmdId LSB
 *   [5] cmdId MSB
 *   [6] transportTag = 0x11
 *   [7] payloadTag   = 0x00 or 0x20
 */

static void build_header(uint8_t *out, pen_command_id_t cmd,
                         bool has_payload)
{
    out[0] = 0x07;                      /* reportId              */
    out[1] = has_payload ? 0x01 : 0x00; /* hasPayload            */
    out[2] = 0x02;                      /* protocol              */
    out[3] = 0x00;                      /* reserved              */
    out[4] = (uint8_t)(cmd & 0xFF);     /* cmdId LSB             */
    out[5] = (uint8_t)((cmd >> 8) & 0xFF); /* cmdId MSB          */
    out[6] = 0x11;                      /* transportTag          */
    out[7] = has_payload ? 0x20 : 0x00; /* payloadTag            */
}

size_t pen_build_command(uint8_t *out, pen_command_id_t cmd)
{
    memset(out, 0, 8);
    build_header(out, cmd, false);
    return 8;
}

size_t pen_build_command_payload(uint8_t *out, pen_command_id_t cmd,
                                  const uint8_t *payload, size_t payload_len)
{
    memset(out, 0, 8 + payload_len);
    build_header(out, cmd, true);
    if (payload && payload_len > 0)
        memcpy(out + 8, payload, payload_len);
    return 8 + payload_len;
}

size_t pen_build_ack(uint8_t *out, uint8_t ack_code)
{
    memset(out, 0, 9);
    build_header(out, PEN_CMD_EVENT_ACK, true);
    out[8] = ack_code;
    return 9;
}

/*
 * Factory init-protocol-params payload (from EGoTouchRev
 * BuildFactoryInitProtocolParamsCommand):
 *
 * "3333,3333,2e7,412,258,411a,10f,1,"  → Type-3 token encoding
 *   = 33 33 33 33 E7 02 12 04 58 02 1A 41 0F 01 01 00
 *     00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
 */
static const uint8_t factory_init_payload[32] = {
    0x33, 0x33, 0x33, 0x33, 0xE7, 0x02, 0x12, 0x04,
    0x58, 0x02, 0x1A, 0x41, 0x0F, 0x01, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

size_t pen_build_factory_init_params(uint8_t *out)
{
    return pen_build_command_payload(out, PEN_CMD_INIT_PARAM_SET,
                                     factory_init_payload, 32);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Frame parsing  (EGoTouchRev TryParsePenUsbEventFrame)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Incoming event frame (MCU → Host):
 *   [0,1] padding    = 0x00 0x00
 *   [2]   signature  = MUST be 0x07
 *   [3]   padding    = 0x00
 *   [4]   marker     = MUST be 0x01
 *   [5]   eventCode
 *   [6,7] padding    = 0x00 0x00
 *   [8+]  payload
 *
 * Minimum size: 9 bytes.
 */

bool pen_parse_event(const uint8_t *packet, size_t len,
                     pen_parsed_event_t *event)
{
    if (!packet || !event)
        return false;

    if (len < 9)
        return false;

    /* Check signature: packet[2] == 0x07 && packet[4] == 0x01 */
    if (packet[2] != 0x07 || packet[4] != 0x01)
        return false;

    event->event_code = packet[5];

    if (len > 8) {
        event->payload     = packet + 8;
        event->payload_len = len - 8;
    } else {
        event->payload     = NULL;
        event->payload_len = 0;
    }

    return true;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Pressure parsing  (EGoTouchRev TryParsePenPressurePacket)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Pressure packet (0x55 report), from col01 channel:
 *   [0]     signature  = MUST be 0x55
 *   [1]     freq1
 *   [2]     freq2
 *   [3-4]   press[0]   uint16 LE
 *   [5-6]   press[1]   uint16 LE
 *   [7-8]   press[2]   uint16 LE
 *   [9-10]  press[3]   uint16 LE
 *
 * Minimum size: 11 bytes.
 */

bool pen_parse_pressure(const uint8_t *packet, size_t len,
                        pen_pressure_report_t *report)
{
    if (!packet || !report)
        return false;

    if (len < 11)
        return false;

    if (packet[0] != 0x55)
        return false;

    report->freq1 = packet[1];
    report->freq2 = packet[2];

    report->pressure[0] = (uint16_t)packet[3] | ((uint16_t)packet[4] << 8);
    report->pressure[1] = (uint16_t)packet[5] | ((uint16_t)packet[6] << 8);
    report->pressure[2] = (uint16_t)packet[7] | ((uint16_t)packet[8] << 8);
    report->pressure[3] = (uint16_t)packet[9] | ((uint16_t)packet[10] << 8);

    /* Compute max */
    report->pressure_max = report->pressure[0];
    for (int i = 1; i < 4; i++) {
        if (report->pressure[i] > report->pressure_max)
            report->pressure_max = report->pressure[i];
    }

    return true;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Engine / handshake state machine  (EGoTouchRev PenUsbInitSession)
 * ═══════════════════════════════════════════════════════════════════════ */

void pen_engine_init(pen_engine_t *eng)
{
    memset(eng, 0, sizeof(*eng));
    eng->hs_state      = PEN_HS_IDLE;
    eng->current_mode  = PEN_MODE_UNKNOWN;
}

int pen_start_handshake(pen_engine_t *eng, struct transport_ctx *evt_trans)
{
    if (!eng || !evt_trans)
        return -1;

    uint8_t buf[8];

    /* Send 0x7101 QueryPenStatus */
    pen_build_command(buf, PEN_CMD_QUERY_PEN_STATUS);
    if (transport_write(evt_trans, buf, 8) < 0)
        return -1;

    /* Send 0x7701 QueryPenInfo */
    pen_build_command(buf, PEN_CMD_QUERY_PEN_INFO);
    if (transport_write(evt_trans, buf, 8) < 0)
        return -1;

    eng->hs_state = PEN_HS_SENT_FIRST_QUERIES;

    return 0;
}

void pen_process_event(pen_engine_t *eng, const pen_parsed_event_t *event)
{
    if (!eng || !event)
        return;

    uint8_t code = event->event_code;

    /* ── Update semantic state from event payload ───────────────── */

    switch (code) {
    case PEN_EVT_PEN_CONN_STATUS:
        if (event->payload_len >= 1)
            eng->pen_connected = (event->payload[0] != 0);
        break;

    case PEN_EVT_PEN_CUR_STATUS:
        if (event->payload_len >= 1)
            eng->current_mode = event->payload[0];
        break;

    case PEN_EVT_PEN_TYPE_INFO:
        if (event->payload_len >= 1)
            eng->stylus_id = event->payload[0];
        break;

    case PEN_EVT_PEN_AC_STATUS:
        if (event->payload_len >= 1)
            eng->ac_connected = (event->payload[0] & 0x01);
        break;

    case PEN_EVT_PEN_TOUCH_MODE:
        if (event->payload_len >= 1)
            eng->touch_mode = (event->payload[0] & 0x01);
        break;

    case PEN_EVT_ERASER_TOGGLE:
        if (event->payload_len >= 1)
            eng->eraser_toggle = (event->payload[0] != 0);
        break;

    case PEN_EVT_PEN_HOLSTER:
        if (event->payload_len >= 1)
            eng->holster = (event->payload[0] & 0x01);
        break;

    case PEN_EVT_PEN_ROTATE_ANGLE:
        if (event->payload_len >= 1)
            eng->rotate_angle = event->payload[0];
        break;

    case PEN_EVT_PEN_REP_PARAM:
        /* Save the init-param payload for later echo */
        if (event->payload_len > 0 &&
            event->payload_len <= sizeof(eng->init_param_payload)) {
            memcpy(eng->init_param_payload, event->payload,
                   event->payload_len);
            eng->init_param_len = event->payload_len;
        }
        break;

    default:
        break;
    }

    /* ── Advance handshake state machine ──────────────────────────── */

    switch (eng->hs_state) {
    case PEN_HS_SENT_FIRST_QUERIES:
        /* MCU sends 0x77 (PenScreenStatus) → trigger second query */
        if (code == PEN_EVT_PEN_SCREEN_STATUS) {
            eng->hs_state = PEN_HS_AWAITING_0x77;
        }
        break;

    case PEN_HS_AWAITING_0x77:
        /* Already saw 0x77; next time we send the second 0x7701.
         * The actual send happens in pen_send_pending(). */
        break;

    case PEN_HS_SENT_SECOND_0x7701:
        /* MCU sends 0x7B (PenRepParam) → echo via 0x7D01 */
        if (code == PEN_EVT_PEN_REP_PARAM) {
            eng->hs_state = PEN_HS_AWAITING_0x7B;
        }
        break;

    case PEN_HS_AWAITING_0x7B:
        /* The 0x7D01 echo happens in pen_send_pending(). */
        break;

    default:
        break;
    }
}

int pen_send_pending(pen_engine_t *eng, struct transport_ctx *evt_trans)
{
    if (!eng || !evt_trans)
        return -1;

    uint8_t buf[64];

    /* ── Step 1: After seeing 0x77, send second 0x7701 ───────────── */

    if (eng->hs_state == PEN_HS_AWAITING_0x77) {
        pen_build_command(buf, PEN_CMD_QUERY_PEN_INFO);
        if (transport_write(evt_trans, buf, 8) < 0)
            return -1;
        eng->hs_state = PEN_HS_SENT_SECOND_0x7701;
    }

    /* ── Step 2: After receiving 0x7B, echo via 0x7D01 ───────────── */

    if (eng->hs_state == PEN_HS_AWAITING_0x7B &&
        eng->init_param_len > 0 && !eng->init_param_sent) {

        pen_build_command_payload(buf, PEN_CMD_INIT_PARAM_SET,
                                  eng->init_param_payload,
                                  eng->init_param_len);
        if (transport_write(evt_trans, buf, 8 + eng->init_param_len) < 0)
            return -1;

        eng->init_param_sent = true;
        eng->hs_state = PEN_HS_RUNNING;
    }

    return 0;
}

/* ── Pen module info parser (event 0x00) ────────────────────────────── */

/*
 * Parse a pen-module event (0x00).
 * payload[0] = length of module ID string, followed by the ID bytes.
 * Returns the length of the module ID (0 if not available).
 */
int pen_parse_module_info(const pen_parsed_event_t *event,
                          uint8_t *module_id, size_t max_len)
{
    if (!event || event->event_code != PEN_EVT_PEN_MODULE)
        return 0;

    if (event->payload_len < 1)
        return 0;

    size_t id_len = event->payload[0];
    if (id_len > event->payload_len - 1)
        id_len = event->payload_len - 1;

    if (id_len > max_len - 1)
        id_len = max_len - 1;

    if (module_id && id_len > 0)
        memcpy(module_id, event->payload + 1, id_len);

    return (int)id_len;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Pen battery query  (InteractInfoWithMCU.dll GetPenBattery)
 * ═══════════════════════════════════════════════════════════════════════ */

/*
 * Uses the keyboard-style 8-byte HID header (not the pen 16-bit command):
 *   Report=0x07, Target=0x08, Cmd=0x08
 *
 * The MCU responds with a single byte (payload[0]) which is the
 * battery percentage (0-100, validated against 0x64 = 100 in the DLL).
 */

int pen_query_battery(struct transport_ctx *evt_trans)
{
    if (!evt_trans || !transport_is_open(evt_trans))
        return -1;

    /* Build 8-byte HID header */
    uint8_t tx[8];
    memset(tx, 0, 8);
    tx[0] = 0x07;    /* Report ID = pen */
    tx[1] = 0x00;
    tx[2] = 0x02;
    tx[3] = 0x00;
    tx[4] = 0x08;    /* Target = pen battery (DLL-confirmed) */
    tx[5] = 0x08;    /* Cmd = battery */
    tx[6] = 0x11;
    tx[7] = 0x00;

    if (transport_write(evt_trans, tx, 8) < 0) {
        fprintf(stderr, "pen: battery query send failed\n");
        return -1;
    }

    uint8_t rx[HID_REPORT_SIZE];
    int n = transport_read(evt_trans, rx, 1000);

    if (n == 0) {
        fprintf(stderr, "pen: battery query timed out\n");
        return -2;
    }
    if (n < 9) {
        fprintf(stderr, "pen: battery query short read (%d bytes)\n", n);
        return -1;
    }

    /* GetPenBattery: buf[0] <= 0x64 → battery percentage */
    uint8_t pct = rx[8];   /* byte 8 = first payload byte */
    if (pct <= 100) {
        fprintf(stderr, "pen: battery = %u%%\n", pct);
        return (int)pct;
    }

    fprintf(stderr, "pen: battery response out of range (0x%02X)\n", pct);
    return -1;
}
