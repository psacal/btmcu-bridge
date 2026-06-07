/*
 * main.c — btmcu-bridge daemon entry point
 *
 * BT-MCU keyboard/pen → uinput evdev bridge.
 *
 * Architecture:
 *   epoll-driven main loop with:
 *     - Event channel fd   → pen protocol processing
 *     - Pressure channel fd → pressure data → uinput
 *     - Timer fd (1 Hz)     → IPC file writing to /run/btmcu-bridge/
 *     - Signal fd           → graceful shutdown
 *
 * IPC files (polled by btmcu-tune GTK4 tuner):
 *     /run/btmcu-bridge/status           "running" | "stopped"
 *     /run/btmcu-bridge/evt_channel      /dev/hidrawN
 *     /run/btmcu-bridge/press_channel    /dev/hidrawN
 *     /run/btmcu-bridge/pen_state        key=value text
 *     /run/btmcu-bridge/pressure         p1=... p2=... p3=... p4=...
 *     /run/btmcu-bridge/handshake_state  IDLE|RUNNING|...
 *     /run/btmcu-bridge/packet_log       last 200 lines hex dump
 */

#include "transport.h"
#include "pen.h"
#include "keyboard.h"
#include "uinput_sink.h"
#include "version.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

/* ── Constants ─────────────────────────────────────────────────────── */

#define IPC_DIR             "/run/btmcu-bridge"
#define PACKET_LOG_MAX_LINES 200
#define MAX_EVENTS           8
#define TIMER_INTERVAL_SEC   1

/* ── Daemon state ──────────────────────────────────────────────────── */

typedef struct {
    transport_ctx_t *evt_trans;
    transport_ctx_t *press_trans;
    pen_engine_t     pen;
    keyboard_engine_t keyboard;

    int uinput_stylus_fd;
    int uinput_switch_fd;

    /* epoll */
    int epoll_fd;
    int timer_fd;
    int signal_fd;

    /* IPC */
    FILE *packet_log_fp;
    int   packet_log_lines;

    /* CLI */
    const char *evt_device_path;
    const char *press_device_path;
    bool no_auto_connect;
    bool daemonize;

    volatile sig_atomic_t running;
} daemon_t;

static daemon_t g_daemon;

/* ── IPC file helpers ──────────────────────────────────────────────── */

static int ipc_mkdir(void)
{
    return mkdir(IPC_DIR, 0755);
}

static int ipc_write_str(const char *filename, const char *fmt, ...)
{
    char path[256];
    snprintf(path, sizeof(path), IPC_DIR "/%s", filename);

    FILE *fp = fopen(path, "w");
    if (!fp)
        return -1;

    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);

    fclose(fp);
    return 0;
}

/*
 * Append a line to the packet log, keeping at most PACKET_LOG_MAX_LINES.
 * The log is a simple ring buffer implemented by rewriting the whole file
 * when it exceeds the limit.  Since we write once per second this is
 * fine for the expected throughput.
 */
static void ipc_packet_log_append(const char *line)
{
    if (!g_daemon.packet_log_fp)
        return;

    fprintf(g_daemon.packet_log_fp, "%s\n", line);
    fflush(g_daemon.packet_log_fp);
    g_daemon.packet_log_lines++;
}

static void ipc_packet_log_trim(void)
{
    if (g_daemon.packet_log_lines <= PACKET_LOG_MAX_LINES)
        return;

    char path[256];
    snprintf(path, sizeof(path), IPC_DIR "/packet_log");

    /* Read all lines */
    FILE *fp = fopen(path, "r");
    if (!fp)
        return;

    char **lines = NULL;
    int    count = 0;
    char   buf[512];

    while (fgets(buf, sizeof(buf), fp)) {
        char **tmp = realloc(lines, (size_t)(count + 1) * sizeof(char *));
        if (!tmp)
            break;
        lines = tmp;
        lines[count] = strdup(buf);
        if (!lines[count])
            break;
        count++;
    }
    fclose(fp);

    /* Keep only the last PACKET_LOG_MAX_LINES */
    int skip = count - PACKET_LOG_MAX_LINES;
    if (skip <= 0) {
        for (int i = 0; i < count; i++)
            free(lines[i]);
        free(lines);
        return;
    }

    g_daemon.packet_log_fp = freopen(path, "w", g_daemon.packet_log_fp);
    if (!g_daemon.packet_log_fp) {
        for (int i = 0; i < count; i++)
            free(lines[i]);
        free(lines);
        return;
    }

    for (int i = skip; i < count; i++) {
        fprintf(g_daemon.packet_log_fp, "%s", lines[i]);
        free(lines[i]);
    }
    for (int i = 0; i < skip; i++)
        free(lines[i]);
    free(lines);

    fflush(g_daemon.packet_log_fp);
    g_daemon.packet_log_lines = PACKET_LOG_MAX_LINES;
}

/* ── IPC write tick (called from timer) ────────────────────────────── */

static void ipc_write_tick(void)
{
    daemon_t *d = &g_daemon;

    ipc_write_str("status", "running");

    ipc_write_str("evt_channel", "%s",
                  d->evt_trans ? transport_get_path(d->evt_trans) : "none");

    ipc_write_str("press_channel", "%s",
                  d->press_trans ? transport_get_path(d->press_trans) : "none");

    ipc_write_str("pen_state",
                  "connected=%d mode=%s stylus_id=0x%02X eraser=%d "
                  "holster=%d ac=%d touch=%d",
                  d->pen.pen_connected,
                  pen_mode_name(d->pen.current_mode),
                  d->pen.stylus_id,
                  d->pen.eraser_toggle,
                  d->pen.holster,
                  d->pen.ac_connected,
                  d->pen.touch_mode);

    ipc_write_str("handshake_state", "%s",
                  pen_handshake_state_name(d->pen.hs_state));

    /* keyboard state */
    ipc_write_str("keyboard_state",
                  "connected=%d battery=%d detached=%d charging=%d",
                  d->keyboard.connected,
                  d->keyboard.battery.percentage,
                  d->keyboard.detached,
                  d->keyboard.charging);

    ipc_packet_log_trim();
}

/* ── Hex dump helper ───────────────────────────────────────────────── */

static void hex_dump(const char *label, const uint8_t *data, size_t len)
{
    char line[512];
    int  pos = 0;

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);

    pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                    "%02d:%02d:%02d.%03ld [%s] ",
                    tm.tm_hour, tm.tm_min, tm.tm_sec,
                    ts.tv_nsec / 1000000,
                    label);

    for (size_t i = 0; i < len && pos < (int)sizeof(line) - 4; i++) {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        "%02X ", data[i]);
    }

    ipc_packet_log_append(line);
}

/* ── Event channel callback ────────────────────────────────────────── */

static void handle_event_channel(daemon_t *d)
{
    uint8_t buf[HID_REPORT_SIZE];
    int n = transport_read(d->evt_trans, buf, 0);   /* non-blocking */
    if (n <= 0)
        return;

    hex_dump("EvtRx", buf, (size_t)n);

    /* Try to parse as a pen event frame */
    pen_parsed_event_t event;
    if (pen_parse_event(buf, (size_t)n, &event)) {
        const char *name = pen_event_name(event.event_code);
        fprintf(stderr, "pen: event %s (0x%02X) payload_len=%zu\n",
                name ? name : "UNKNOWN", event.event_code, event.payload_len);

        pen_process_event(&d->pen, &event);

        /* Send ACK + advance handshake */
        int ack_code = pen_ack_code_for_event(event.event_code);
        if (ack_code >= 0) {
            uint8_t ack_buf[9];
            pen_build_ack(ack_buf, (uint8_t)ack_code);
            transport_write(d->evt_trans, ack_buf, 9);
            hex_dump("EvtTx", ack_buf, 9);
        }

        pen_send_pending(&d->pen, d->evt_trans);

        /* ── Update uinput based on pen state ────────────────────── */

        if (d->uinput_stylus_fd >= 0) {
            int tool = (d->pen.current_mode == PEN_MODE_ERASER ||
                        d->pen.eraser_toggle) ? 1 : 0;
            bool touch = (d->pen.current_mode == PEN_MODE_WRITING);

            /* Coordinates: centre of screen as placeholder.
             * Real coordinate data comes from the Himax touch raw-data
             * pipeline, not from the BT-MCU pen HID channel. */
            uinput_sink_emit_stylus(d->uinput_stylus_fd,
                                    16384, 16384,  /* x, y — placeholder */
                                    0,              /* pressure — from pressure channel */
                                    tool,
                                    touch,
                                    false, false);
        }
        return;
    }

    /* ── Try keyboard passive event (Report 0x09 detach) ───────── */

    if (keyboard_is_detach_packet(buf, (size_t)n)) {
        bool changed = keyboard_process_detach_event(&d->keyboard, buf, (size_t)n);

        if (changed && d->uinput_switch_fd >= 0) {
            uinput_sink_emit_tablet_switch(d->uinput_switch_fd,
                                           d->keyboard.detached);
            fprintf(stderr, "main: SW_TABLET_MODE → %d\n",
                    d->keyboard.detached);
        }
    }
}

/* ── Pressure channel callback ─────────────────────────────────────── */

static void handle_pressure_channel(daemon_t *d)
{
    uint8_t buf[HID_REPORT_SIZE];
    int n = transport_read(d->press_trans, buf, 0);   /* non-blocking */
    if (n <= 0)
        return;

    hex_dump("Press", buf, (size_t)n);

    pen_pressure_report_t report;
    if (pen_parse_pressure(buf, (size_t)n, &report)) {
        ipc_write_str("pressure",
                      "f1=%u f2=%u p1=%u p2=%u p3=%u p4=%u max=%u",
                      report.freq1, report.freq2,
                      report.pressure[0], report.pressure[1],
                      report.pressure[2], report.pressure[3],
                      report.pressure_max);

        /* Emit pressure to uinput */
        if (d->uinput_stylus_fd >= 0) {
            int tool = (d->pen.current_mode == PEN_MODE_ERASER ||
                        d->pen.eraser_toggle) ? 1 : 0;
            bool touch = (report.pressure_max > 0);

            uinput_sink_emit_stylus(d->uinput_stylus_fd,
                                    16384, 16384,   /* x, y — placeholder */
                                    (int)report.pressure_max,
                                    tool,
                                    touch,
                                    false, false);
        }
    }
}

/* ── Timer callback ────────────────────────────────────────────────── */

static void handle_timer(daemon_t *d)
{
    uint64_t expirations;
    ssize_t r = read(d->timer_fd, &expirations, sizeof(expirations));
    if (r < 0)
        return;

    ipc_write_tick();
}

/* ── Signal handler ────────────────────────────────────────────────── */

static void handle_signal(daemon_t *d)
{
    struct signalfd_siginfo si;
    ssize_t r = read(d->signal_fd, &si, sizeof(si));
    if (r < 0)
        return;

    fprintf(stderr, "btmcu-bridge: received signal %d, shutting down\n",
            si.ssi_signo);
    d->running = 0;
}

/* ── Startup ───────────────────────────────────────────────────────── */

static int setup_signals(daemon_t *d)
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);

    /* Block signals in the main thread; they'll be delivered via signalfd */
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0) {
        perror("sigprocmask");
        return -1;
    }

    d->signal_fd = signalfd(-1, &mask, SFD_NONBLOCK);
    if (d->signal_fd < 0) {
        perror("signalfd");
        return -1;
    }

    return 0;
}

static int setup_timer(daemon_t *d)
{
    d->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (d->timer_fd < 0) {
        perror("timerfd_create");
        return -1;
    }

    struct itimerspec its = {
        .it_interval = { TIMER_INTERVAL_SEC, 0 },
        .it_value    = { TIMER_INTERVAL_SEC, 0 },
    };

    if (timerfd_settime(d->timer_fd, 0, &its, NULL) < 0) {
        perror("timerfd_settime");
        return -1;
    }

    return 0;
}

static int setup_epoll(daemon_t *d)
{
    d->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (d->epoll_fd < 0) {
        perror("epoll_create1");
        return -1;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;

    /* Event channel */
    if (d->evt_trans) {
        ev.data.fd = transport_get_fd(d->evt_trans);
        if (epoll_ctl(d->epoll_fd, EPOLL_CTL_ADD, ev.data.fd, &ev) < 0) {
            perror("epoll_ctl evt");
            return -1;
        }
    }

    /* Pressure channel */
    if (d->press_trans) {
        ev.data.fd = transport_get_fd(d->press_trans);
        if (epoll_ctl(d->epoll_fd, EPOLL_CTL_ADD, ev.data.fd, &ev) < 0) {
            perror("epoll_ctl press");
            return -1;
        }
    }

    /* Timer */
    ev.data.fd = d->timer_fd;
    if (epoll_ctl(d->epoll_fd, EPOLL_CTL_ADD, d->timer_fd, &ev) < 0) {
        perror("epoll_ctl timer");
        return -1;
    }

    /* Signal */
    ev.data.fd = d->signal_fd;
    if (epoll_ctl(d->epoll_fd, EPOLL_CTL_ADD, d->signal_fd, &ev) < 0) {
        perror("epoll_ctl signal");
        return -1;
    }

    return 0;
}

/* ── Auto-connect: discover devices ────────────────────────────────── */

static int auto_connect(daemon_t *d)
{
    hidraw_device_t *evt_dev, *press_dev;

    fprintf(stderr, "btmcu-bridge: scanning for BT-MCU devices...\n");

    evt_dev = transport_find_by_phys_suffix("input0");
    press_dev = transport_find_by_phys_suffix("input1");

    if (evt_dev) {
        fprintf(stderr, "btmcu-bridge: found event channel at %s (phys: %s)\n",
                evt_dev->dev_path, evt_dev->phys);
        d->evt_trans = transport_open(evt_dev->dev_path);
        free(evt_dev);
    } else {
        fprintf(stderr, "btmcu-bridge: WARNING - no event channel found "
                        "(phys suffix 'input0')\n");
    }

    if (press_dev) {
        fprintf(stderr, "btmcu-bridge: found pressure channel at %s (phys: %s)\n",
                press_dev->dev_path, press_dev->phys);
        d->press_trans = transport_open(press_dev->dev_path);
        free(press_dev);
    } else {
        fprintf(stderr, "btmcu-bridge: WARNING - no pressure channel found "
                        "(phys suffix 'input1')\n");
    }

    return (d->evt_trans != NULL) ? 0 : -1;
}

/* ── Daemonize ─────────────────────────────────────────────────────── */

static void daemonize(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(EXIT_FAILURE);
    }
    if (pid > 0)
        _exit(EXIT_SUCCESS);   /* parent exits */

    /* Child continues */
    if (setsid() < 0) {
        perror("setsid");
        exit(EXIT_FAILURE);
    }

    /* Redirect standard fds to /dev/null */
    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
        dup2(null_fd, STDIN_FILENO);
        dup2(null_fd, STDOUT_FILENO);
        dup2(null_fd, STDERR_FILENO);
        if (null_fd > 2)
            close(null_fd);
    }
}

/* ── Cleanup ───────────────────────────────────────────────────────── */

static void cleanup(daemon_t *d)
{
    ipc_write_str("status", "stopped");

    if (d->packet_log_fp) {
        fclose(d->packet_log_fp);
        d->packet_log_fp = NULL;
    }

    transport_close(d->evt_trans);
    transport_close(d->press_trans);

    uinput_sink_destroy(d->uinput_stylus_fd);
    uinput_sink_destroy(d->uinput_switch_fd);

    if (d->timer_fd >= 0)
        close(d->timer_fd);
    if (d->signal_fd >= 0)
        close(d->signal_fd);
    if (d->epoll_fd >= 0)
        close(d->epoll_fd);

    fprintf(stderr, "btmcu-bridge: shutdown complete\n");
}

/* ── Usage ─────────────────────────────────────────────────────────── */

static void print_usage(const char *prog)
{
    fprintf(stderr,
        "btmcu-bridge " BTM_BRIDGE_VERSION " — BT-MCU pen/keyboard → evdev bridge\n"
        "\n"
        "Usage: %s [OPTIONS]\n"
        "\n"
        "Options:\n"
        "  --evt-device PATH     Event channel hidraw device (auto-detect if omitted)\n"
        "  --press-device PATH   Pressure channel hidraw device (auto-detect if omitted)\n"
        "  --no-auto-connect     Skip device auto-discovery\n"
        "  --daemon              Fork and run in the background\n"
        "  --version             Print version and exit\n"
        "  --help                Show this help\n"
        "\n"
        "IPC files (for btmcu-tune):\n"
        "  " IPC_DIR "/status\n"
        "  " IPC_DIR "/pen_state\n"
        "  " IPC_DIR "/pressure\n"
        "  " IPC_DIR "/packet_log\n"
        "\n",
        prog);
}

/* ── CLI parsing (no getopt dependency) ────────────────────────────── */

static void parse_args(int argc, char **argv, daemon_t *d)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            exit(EXIT_SUCCESS);
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("btmcu-bridge %s (built %s)\n",
                   BTM_BRIDGE_VERSION, BTM_BRIDGE_BUILD_DATE);
            exit(EXIT_SUCCESS);
        } else if (strcmp(argv[i], "--evt-device") == 0 && i + 1 < argc) {
            d->evt_device_path = argv[++i];
        } else if (strcmp(argv[i], "--press-device") == 0 && i + 1 < argc) {
            d->press_device_path = argv[++i];
        } else if (strcmp(argv[i], "--no-auto-connect") == 0) {
            d->no_auto_connect = true;
        } else if (strcmp(argv[i], "--daemon") == 0) {
            d->daemonize = true;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            exit(EXIT_FAILURE);
        }
    }
}

/* ── Main ──────────────────────────────────────────────────────────── */

int main(int argc, char **argv)
{
    daemon_t *d = &g_daemon;
    memset(d, 0, sizeof(*d));
    d->running           = 1;
    d->uinput_stylus_fd  = -1;
    d->uinput_switch_fd  = -1;
    d->epoll_fd          = -1;
    d->timer_fd          = -1;
    d->signal_fd         = -1;

    parse_args(argc, argv, d);

    /* ── Daemonize if requested ──────────────────────────────────── */

    if (d->daemonize)
        daemonize();

    /* ── Discover / open devices ─────────────────────────────────── */

    if (d->evt_device_path) {
        d->evt_trans = transport_open(d->evt_device_path);
        if (!d->evt_trans) {
            fprintf(stderr, "btmcu-bridge: failed to open event device %s\n",
                    d->evt_device_path);
        }
    }

    if (d->press_device_path) {
        d->press_trans = transport_open(d->press_device_path);
        if (!d->press_trans) {
            fprintf(stderr, "btmcu-bridge: failed to open pressure device %s\n",
                    d->press_device_path);
        }
    }

    if (!d->no_auto_connect && (!d->evt_trans || !d->press_trans))
        auto_connect(d);

    /* ── Initialise engines ──────────────────────────────────────── */

    pen_engine_init(&d->pen);
    keyboard_engine_init(&d->keyboard);

    /* ── Create uinput devices ───────────────────────────────────── */

    d->uinput_stylus_fd = uinput_sink_create_stylus();
    d->uinput_switch_fd = uinput_sink_create_tablet_switch();

    /* ── Setup IPC ───────────────────────────────────────────────── */

    ipc_mkdir();
    ipc_write_str("status", "starting");

    /* Open packet log */
    {
        char log_path[256];
        snprintf(log_path, sizeof(log_path), IPC_DIR "/packet_log");
        d->packet_log_fp = fopen(log_path, "w");
    }

    /* ── Setup epoll / signals / timer ───────────────────────────── */

    if (setup_signals(d) < 0)
        goto exit;

    if (setup_timer(d) < 0)
        goto exit;

    if (setup_epoll(d) < 0)
        goto exit;

    /* ── Start pen handshake ─────────────────────────────────────── */

    if (d->evt_trans) {
        fprintf(stderr, "btmcu-bridge: starting pen handshake...\n");
        pen_start_handshake(&d->pen, d->evt_trans);
    }

    ipc_write_str("status", "running");
    fprintf(stderr, "btmcu-bridge: running (epoll main loop)\n");

    /* ── Main loop ──────────────────────────────────────────────── */

    struct epoll_event events[MAX_EVENTS];

    while (d->running) {
        int nfds = epoll_wait(d->epoll_fd, events, MAX_EVENTS, -1);
        if (nfds < 0) {
            if (errno == EINTR)
                continue;
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < nfds; i++) {
            int fd = events[i].data.fd;

            if (d->evt_trans && fd == transport_get_fd(d->evt_trans)) {
                handle_event_channel(d);
            } else if (d->press_trans && fd == transport_get_fd(d->press_trans)) {
                handle_pressure_channel(d);
            } else if (fd == d->timer_fd) {
                handle_timer(d);
            } else if (fd == d->signal_fd) {
                handle_signal(d);
            }
        }
    }

exit:
    cleanup(d);
    return 0;
}
