#!/usr/bin/env python3
"""btmcu-bridge BT-MCU 笔/键盘调参与状态监控 GUI

GTK4 + Adwaita, 提供:
  1. 运行状态 — btmcu-bridge 是否运行、启用、通道连接状态
  2. 数据监控 — 握手状态、笔模式、压力值、键盘状态
  3. 数据包日志 — 实时 hex dump（Evt/Press/Tx 分色）
  4. 命令注入 — 快捷握手/查询/ACK + 自定义 hex 命令发送

IPC: 轮询 /run/btmcu-bridge/* 文本文件
模式: 与 ssc-bridge-tuner 完全一致的 pkexec + Gtk.Stack 架构
"""

import os
import re
import subprocess
import sys
import uuid
from datetime import datetime
from pathlib import Path

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, GLib, Gtk

# ── Constants ────────────────────────────────────────────────────────

SERVICE_NAME = "btmcu-bridge"
CONFIG_FILE = Path("/etc/default/btmcu-bridge")
DATA_DIR = Path("/run/btmcu-bridge")

POLL_INTERVAL_MS = 200

DEFAULT_CONFIG = {
    "BTM_EVT_DEVICE": "",
    "BTM_PRESS_DEVICE": "",
    "BTM_EXTRA_ARGS": "",
}

WRITE_ENABLED = "--write-enabled" in sys.argv


def _arg_value(name):
    for idx, arg in enumerate(sys.argv):
        if arg == name and idx + 1 < len(sys.argv):
            return sys.argv[idx + 1]
        if arg.startswith(f"{name}="):
            return arg.split("=", 1)[1]
    return None


WRITE_READY_FILE = _arg_value("--ready-file")

# ── Localization ──────────────────────────────────────────────────────

_TR = {
    "app_title":           "btmcu-bridge 笔/键盘调试",
    "tab_status":          "运行状态",
    "tab_monitor":         "数据监控",
    "tab_packet_log":      "数据包日志",
    "tab_inject":          "命令注入",
    "status_running":      "运行中",
    "status_stopped":      "已停止",
    "status_unknown":      "未知",
    "status_enabled":      "开机自启：是",
    "status_disabled":     "开机自启：否",
    "btn_start":           "启动",
    "btn_stop":            "停止",
    "btn_restart":         "重启",
    "btn_enable_auto":     "启用开机自启",
    "btn_disable_auto":    "禁用开机自启",
    "btn_enable_edit":     "解锁配置修改",
    "btn_apply":           "应用",
    "btn_reset_defaults":  "恢复默认配置",
    "btn_pause":           "暂停滚动",
    "btn_resume":          "恢复滚动",
    "btn_clear":           "清除日志",
    "btn_handshake":       "握手 (0x7101+0x7701)",
    "btn_query_status":    "查询状态 (0x7101)",
    "btn_query_info":      "查询信息 (0x7701)",
    "btn_send_custom":     "发送",
    "evt_channel_label":   "事件通道",
    "press_channel_label": "压力通道",
    "handshake_label":     "握手状态",
    "pen_connected":       "笔连接",
    "pen_mode":            "笔模式",
    "stylus_id":           "笔 ID",
    "eraser":              "橡皮擦",
    "holster":             "笔套",
    "ac_status":           "AC 电源",
    "touch_mode":          "触摸模式",
    "pressure_title":      "实时压力",
    "freq_label":          "频率",
    "hint_no_data":        "等待数据...",
    "hint_not_running":    "btmcu-bridge 未运行",
    "hint_data_fresh":     "数据已更新",
    "hint_paused":         "（已暂停）",
    "err_perm":            "权限不足",
    "err_config_read":     "无法读取配置文件：{err}",
    "err_config_write":    "无法写入配置文件：{err}",
    "err_service":         "systemd 操作失败：{err}",
    "keyboard_label":      "键盘",
    "kb_connected":        "键盘连接",
    "kb_battery":          "键盘电量",
    "kb_detached":         "物理分离",
    "kb_charging":         "充电中",
    "yes":                 "是",
    "no":                  "否",
    "stub":                "(stub)",
    "log_evt_rx":          "Evt Rx",
    "log_evt_tx":          "Evt Tx",
    "log_press":           "Press",
    "cmd_history":         "命令历史",
    "hint_restart_warn":   "参数已更新，需重启 btmcu-bridge 生效",
    "hint_reset_done":     "已恢复默认配置",
    "control_label":       "控制",
    "channel_label":       "通道",
}


def t(key, **kwargs):
    s = _TR.get(key, key)
    return s.format(**kwargs) if kwargs else s


# ── System helpers ────────────────────────────────────────────────────

def _run(*args):
    try:
        r = subprocess.run(args, capture_output=True, text=True, timeout=5)
        return r.returncode, r.stdout.strip()
    except (subprocess.TimeoutExpired, FileNotFoundError):
        return -1, ""


def systemctl_is_active():
    code, _ = _run("systemctl", "is-active", "--quiet", SERVICE_NAME)
    return code == 0


def systemctl_is_enabled():
    code, _ = _run("systemctl", "is-enabled", "--quiet", SERVICE_NAME)
    return code == 0


def systemctl_start():
    code, out = _run("systemctl", "start", SERVICE_NAME)
    if code != 0:
        raise OSError(out or f"exit code {code}")


def systemctl_stop():
    code, out = _run("systemctl", "stop", SERVICE_NAME)
    if code != 0:
        raise OSError(out or f"exit code {code}")


def systemctl_enable():
    code, out = _run("systemctl", "enable", "--quiet", SERVICE_NAME)
    if code != 0:
        raise OSError(out or f"exit code {code}")


def systemctl_disable():
    code, out = _run("systemctl", "disable", "--quiet", SERVICE_NAME)
    if code != 0:
        raise OSError(out or f"exit code {code}")


# ── Config read/write ─────────────────────────────────────────────────

def read_config():
    cfg = dict(DEFAULT_CONFIG)
    if not CONFIG_FILE.is_file():
        return cfg
    try:
        text = CONFIG_FILE.read_text()
    except Exception:
        return cfg
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        m = re.match(r'^(\w+)\s*=\s*["\']?(.+?)["\']?\s*$', line)
        if m:
            cfg[m.group(1)] = m.group(2)
    return cfg


def write_config(cfg):
    lines = []
    for key in DEFAULT_CONFIG:
        lines.append(f'{key}="{cfg.get(key, DEFAULT_CONFIG[key])}"')
    try:
        CONFIG_FILE.parent.mkdir(parents=True, exist_ok=True)
        CONFIG_FILE.write_text("\n".join(lines) + "\n")
    except PermissionError:
        raise
    except Exception as e:
        raise OSError(str(e))


# ── Data readers ──────────────────────────────────────────────────────

def _read_file(path):
    try:
        return path.read_text().strip()
    except (OSError, FileNotFoundError):
        return None


def parse_keyvalue(text):
    result = {}
    for part in text.split():
        if "=" in part:
            k, v = part.split("=", 1)
            result[k] = v
    return result


# ── GUI Window ────────────────────────────────────────────────────────

class BtmcuTunerWindow(Gtk.Window):
    def __init__(self):
        super().__init__()
        self.set_title(t("app_title"))
        self.set_default_size(820, 700)
        self.set_size_request(500, 400)

        # State
        self.paused = False
        self.packet_lines = []
        self._is_active = False
        self._is_enabled = False

        # Toast overlay
        self._overlay = Adw.ToastOverlay()
        self._root = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        self._overlay.set_child(self._root)
        self.set_child(self._overlay)

        self._build_ui()
        GLib.timeout_add(POLL_INTERVAL_MS, self._poll_tick)

        if WRITE_ENABLED and WRITE_READY_FILE:
            self._announce_write_ready()

    # ── Toast ─────────────────────────────────────────────────────────

    def _toast(self, msg, timeout=3):
        toast = Adw.Toast.new(msg)
        toast.set_timeout(timeout)
        self._overlay.add_toast(toast)

    # ── Card helpers (matching ssc-bridge-tuner pattern) ──────────────

    def _make_card(self):
        frame = Gtk.Frame()
        frame.add_css_class("card")
        return frame

    def _make_card_box(self, spacing=6, margins=12):
        return Gtk.Box(
            orientation=Gtk.Orientation.VERTICAL,
            spacing=spacing,
            margin_start=margins,
            margin_end=margins,
            margin_top=10,
            margin_bottom=10,
        )

    def _heading(self, text):
        lbl = Gtk.Label(label=text, xalign=0)
        lbl.add_css_class("heading")
        return lbl

    def _caption(self, text):
        lbl = Gtk.Label(label=text, xalign=0)
        lbl.add_css_class("caption")
        return lbl

    def _mono_label(self, text="—"):
        lbl = Gtk.Label(label=text, xalign=0)
        lbl.add_css_class("monospace")
        return lbl

    def _kv_row(self, grid, row, key_text):
        key_lbl = Gtk.Label(label=key_text, xalign=1)
        key_lbl.add_css_class("caption")
        grid.attach(key_lbl, 0, row, 1, 1)

        val_lbl = self._mono_label()
        grid.attach(val_lbl, 1, row, 1, 1)
        return val_lbl

    # ── Build UI ──────────────────────────────────────────────────────

    def _build_ui(self):
        outer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL,
                        margin_top=8, margin_bottom=8)
        outer.set_vexpand(True)

        clamp = Adw.Clamp(maximum_size=820, tightening_threshold=420)
        content = Gtk.Box(orientation=Gtk.Orientation.VERTICAL,
                          spacing=10, margin_start=8, margin_end=8)
        clamp.set_child(content)
        outer.append(clamp)

        switcher = Gtk.StackSwitcher(halign=Gtk.Align.CENTER)
        self.stack = Gtk.Stack(
            vexpand=True, hexpand=True,
            transition_type=Gtk.StackTransitionType.SLIDE_LEFT_RIGHT,
        )
        switcher.set_stack(self.stack)
        content.append(switcher)
        content.append(self.stack)

        self.stack.add_titled(self._build_status_page(),   "status",     t("tab_status"))
        self.stack.add_titled(self._build_monitor_page(),  "monitor",    t("tab_monitor"))
        self.stack.add_titled(self._build_packet_log_page(), "packet_log", t("tab_packet_log"))
        self.stack.add_titled(self._build_inject_page(),   "inject",     t("tab_inject"))

        content.append(self._build_action_row())
        self._root.append(outer)

    # ═══════════════════════════════════════════════════════════════════
    #  Tab 1: Status
    # ═══════════════════════════════════════════════════════════════════

    def _build_status_page(self):
        scroll = Gtk.ScrolledWindow(
            hscrollbar_policy=Gtk.PolicyType.NEVER,
            vscrollbar_policy=Gtk.PolicyType.AUTOMATIC,
            vexpand=True,
        )
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL,
                      spacing=8, margin_start=4, margin_end=4)

        # ── Status card ───────────────────────────────────────────────
        card1 = self._make_card()
        cb1 = self._make_card_box(spacing=8)
        card1.set_child(cb1)

        cb1.append(self._heading(t("tab_status")))
        cb1.append(self._caption(f"systemd: {SERVICE_NAME}.service"))

        self._status_label = Gtk.Label(label=t("status_unknown"), xalign=0)
        self._status_label.add_css_class("title-1")
        cb1.append(self._status_label)

        self._auto_start_label = Gtk.Label(label="", xalign=0)
        self._auto_start_label.add_css_class("caption")
        cb1.append(self._auto_start_label)

        self._data_fresh_label = Gtk.Label(label=t("hint_no_data"), xalign=0)
        self._data_fresh_label.add_css_class("caption")
        cb1.append(self._data_fresh_label)

        box.append(card1)

        # ── Control card ──────────────────────────────────────────────
        card2 = self._make_card()
        cb2 = self._make_card_box(spacing=8)
        card2.set_child(cb2)

        cb2.append(self._heading(t("control_label")))

        btn_box1 = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        start_btn = Gtk.Button(label=t("btn_start"))
        start_btn.connect("clicked", lambda *_: self._service_action("start"))
        stop_btn = Gtk.Button(label=t("btn_stop"))
        stop_btn.connect("clicked", lambda *_: self._service_action("stop"))
        restart_btn = Gtk.Button(label=t("btn_restart"))
        restart_btn.connect("clicked", lambda *_: self._service_action("restart"))
        btn_box1.append(start_btn)
        btn_box1.append(stop_btn)
        btn_box1.append(restart_btn)
        cb2.append(btn_box1)

        self._auto_toggle_btn = Gtk.Button(label="")
        self._auto_toggle_btn.connect("clicked", lambda *_: self._toggle_auto_start())
        btn_box2 = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        btn_box2.append(self._auto_toggle_btn)
        cb2.append(btn_box2)

        box.append(card2)

        # ── Channel info card ─────────────────────────────────────────
        card3 = self._make_card()
        cb3 = self._make_card_box()
        card3.set_child(cb3)

        cb3.append(self._heading(t("channel_label")))
        self._evt_channel_label = self._caption("—")
        cb3.append(self._evt_channel_label)
        self._press_channel_label = self._caption("—")
        cb3.append(self._press_channel_label)

        box.append(card3)
        scroll.set_child(box)
        return scroll

    # ═══════════════════════════════════════════════════════════════════
    #  Tab 2: Monitor
    # ═══════════════════════════════════════════════════════════════════

    def _build_monitor_page(self):
        scroll = Gtk.ScrolledWindow(
            hscrollbar_policy=Gtk.PolicyType.NEVER,
            vscrollbar_policy=Gtk.PolicyType.AUTOMATIC,
            vexpand=True,
        )
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL,
                      spacing=8, margin_start=4, margin_end=4)

        # ── Pen state card ────────────────────────────────────────────
        pen_card = self._make_card()
        pen_cb = self._make_card_box()
        pen_card.set_child(pen_cb)

        pen_cb.append(self._heading("手写笔"))

        self._pen_grid = Gtk.Grid()
        self._pen_grid.set_row_spacing(4)
        self._pen_grid.set_column_spacing(20)
        self._pen_grid.set_margin_top(6)

        pen_rows = [
            t("handshake_label"), t("pen_connected"),
            t("pen_mode"), t("stylus_id"),
            t("eraser"), t("holster"),
            t("ac_status"), t("touch_mode"),
        ]
        self._pen_value_labels = []
        for i, key in enumerate(pen_rows):
            lbl = self._kv_row(self._pen_grid, i, key)
            self._pen_value_labels.append(lbl)

        pen_cb.append(self._pen_grid)
        box.append(pen_card)

        # ── Pressure card ─────────────────────────────────────────────
        press_card = self._make_card()
        press_cb = self._make_card_box()
        press_card.set_child(press_cb)

        press_cb.append(self._heading(t("pressure_title")))

        self._press_grid = Gtk.Grid()
        self._press_grid.set_row_spacing(4)
        self._press_grid.set_column_spacing(20)
        self._press_grid.set_margin_top(6)

        press_rows = [t("freq_label"), "Ch1", "Ch2", "Ch3", "Ch4", "Max"]
        self._press_value_labels = []
        for i, key in enumerate(press_rows):
            lbl = self._kv_row(self._press_grid, i, key)
            self._press_value_labels.append(lbl)

        press_cb.append(self._press_grid)
        box.append(press_card)

        # ── Keyboard card ─────────────────────────────────────────────
        kb_card = self._make_card()
        kb_cb = self._make_card_box()
        kb_card.set_child(kb_cb)

        kb_cb.append(self._heading(t("keyboard_label")))

        self._kb_grid = Gtk.Grid()
        self._kb_grid.set_row_spacing(4)
        self._kb_grid.set_column_spacing(20)
        self._kb_grid.set_margin_top(6)

        kb_rows = [t("kb_connected"), t("kb_battery"),
                    t("kb_detached"), t("kb_charging")]
        self._kb_value_labels = []
        for i, key in enumerate(kb_rows):
            lbl = self._kv_row(self._kb_grid, i, key)
            self._kb_value_labels.append(lbl)

        kb_cb.append(self._kb_grid)
        box.append(kb_card)

        scroll.set_child(box)
        return scroll

    # ═══════════════════════════════════════════════════════════════════
    #  Tab 3: Packet Log
    # ═══════════════════════════════════════════════════════════════════

    def _build_packet_log_page(self):
        scroll = Gtk.ScrolledWindow(
            hscrollbar_policy=Gtk.PolicyType.NEVER,
            vscrollbar_policy=Gtk.PolicyType.AUTOMATIC,
            vexpand=True,
        )
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL,
                      spacing=8, margin_start=4, margin_end=4)

        # Control row
        ctrl_box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        self._pause_btn = Gtk.Button(label=t("btn_pause"))
        self._pause_btn.connect("clicked", lambda *_: self._toggle_pause())
        ctrl_box.append(self._pause_btn)

        clear_btn = Gtk.Button(label=t("btn_clear"))
        clear_btn.connect("clicked", lambda *_: self._clear_log())
        ctrl_box.append(clear_btn)

        self._paused_label = Gtk.Label(label="", xalign=0)
        self._paused_label.add_css_class("caption")
        ctrl_box.append(self._paused_label)

        box.append(ctrl_box)

        # Log view
        log_card = self._make_card()
        log_cb = self._make_card_box()
        log_card.set_child(log_cb)

        self._log_buffer = Gtk.TextBuffer()
        self._setup_log_tags()

        log_view = Gtk.TextView(buffer=self._log_buffer)
        log_view.set_editable(False)
        log_view.set_monospace(True)
        log_view.set_wrap_mode(Gtk.WrapMode.NONE)
        log_view.set_vexpand(True)

        log_inner_scroll = Gtk.ScrolledWindow(
            hscrollbar_policy=Gtk.PolicyType.AUTOMATIC,
            vscrollbar_policy=Gtk.PolicyType.NEVER,
            vexpand=True,
            min_content_height=300,
        )
        log_inner_scroll.set_child(log_view)
        log_cb.append(log_inner_scroll)

        box.append(log_card)

        # Legend
        legend = Gtk.Label(
            label="Evt Rx = 蓝  |  Evt Tx = 灰  |  Press = 橙",
            xalign=0,
        )
        legend.add_css_class("caption")
        box.append(legend)

        scroll.set_child(box)
        return scroll

    def _setup_log_tags(self):
        tag_table = self._log_buffer.get_tag_table()

        tag_evt_rx = Gtk.TextTag(name="evt_rx")
        tag_evt_rx.set_property("foreground", "#0078D0")
        tag_table.add(tag_evt_rx)

        tag_evt_tx = Gtk.TextTag(name="evt_tx")
        tag_evt_tx.set_property("foreground", "#888888")
        tag_table.add(tag_evt_tx)

        tag_press = Gtk.TextTag(name="press")
        tag_press.set_property("foreground", "#C07000")
        tag_table.add(tag_press)

    # ═══════════════════════════════════════════════════════════════════
    #  Tab 4: Inject
    # ═══════════════════════════════════════════════════════════════════

    def _build_inject_page(self):
        scroll = Gtk.ScrolledWindow(
            hscrollbar_policy=Gtk.PolicyType.NEVER,
            vscrollbar_policy=Gtk.PolicyType.AUTOMATIC,
            vexpand=True,
        )
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL,
                      spacing=8, margin_start=4, margin_end=4)

        # ── Quick commands ────────────────────────────────────────────
        quick_card = self._make_card()
        quick_cb = self._make_card_box()
        quick_card.set_child(quick_cb)

        quick_cb.append(self._heading("快捷命令"))

        quick_btn_box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        hs_btn = Gtk.Button(label=t("btn_handshake"))
        hs_btn.connect("clicked", lambda *_: self._inject_history("HANDSHAKE: 0x7101 + 0x7701"))
        qs_btn = Gtk.Button(label=t("btn_query_status"))
        qs_btn.connect("clicked", lambda *_: self._inject_history("CMD: 0x7101"))
        qi_btn = Gtk.Button(label=t("btn_query_info"))
        qi_btn.connect("clicked", lambda *_: self._inject_history("CMD: 0x7701"))
        quick_btn_box.append(hs_btn)
        quick_btn_box.append(qs_btn)
        quick_btn_box.append(qi_btn)
        quick_cb.append(quick_btn_box)

        box.append(quick_card)

        # ── Custom command ────────────────────────────────────────────
        custom_card = self._make_card()
        custom_cb = self._make_card_box()
        custom_card.set_child(custom_cb)

        custom_cb.append(self._heading("自定义命令"))

        cmd_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        cmd_row.append(Gtk.Label(label="Cmd ID (hex):", xalign=0))
        self._cmd_entry = Gtk.Entry()
        self._cmd_entry.set_placeholder_text("7101")
        self._cmd_entry.set_max_length(4)
        self._cmd_entry.set_width_chars(6)
        cmd_row.append(self._cmd_entry)

        cmd_row.append(Gtk.Label(label="Payload (hex):", xalign=0))
        self._payload_entry = Gtk.Entry()
        self._payload_entry.set_placeholder_text="00 01 02 ..."
        self._payload_entry.set_width_chars(20)
        cmd_row.append(self._payload_entry)

        send_btn = Gtk.Button(label=t("btn_send_custom"))
        send_btn.connect("clicked", lambda *_: self._inject_custom())
        send_btn.add_css_class("suggested-action")
        cmd_row.append(send_btn)

        custom_cb.append(cmd_row)
        box.append(custom_card)

        # ── Command history ───────────────────────────────────────────
        hist_card = self._make_card()
        hist_cb = self._make_card_box()
        hist_card.set_child(hist_cb)

        hist_cb.append(self._heading(t("cmd_history")))

        self._hist_buffer = Gtk.TextBuffer()
        hist_view = Gtk.TextView(buffer=self._hist_buffer)
        hist_view.set_editable(False)
        hist_view.set_monospace(True)

        hist_scroll = Gtk.ScrolledWindow(
            hscrollbar_policy=Gtk.PolicyType.NEVER,
            vscrollbar_policy=Gtk.PolicyType.AUTOMATIC,
            vexpand=True,
            min_content_height=120,
        )
        hist_scroll.set_child(hist_view)
        hist_cb.append(hist_scroll)

        box.append(hist_card)
        scroll.set_child(box)
        return scroll

    # ═══════════════════════════════════════════════════════════════════
    #  Bottom action row
    # ═══════════════════════════════════════════════════════════════════

    def _build_action_row(self):
        row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        if not WRITE_ENABLED:
            unlock_btn = Gtk.Button(label=t("btn_enable_edit"))
            unlock_btn.connect("clicked", lambda *_: self._request_write_mode())
            row.append(unlock_btn)
        else:
            reset_btn = Gtk.Button(label=t("btn_reset_defaults"))
            reset_btn.connect("clicked", lambda *_: self._reset_defaults())
            row.append(reset_btn)
        return row

    # ═══════════════════════════════════════════════════════════════════
    #  Polling
    # ═══════════════════════════════════════════════════════════════════

    def _poll_tick(self):
        self._refresh_status()
        self._refresh_monitor()
        self._refresh_packet_log()
        return True

    def _refresh_status(self):
        try:
            self._is_active = systemctl_is_active()
            self._is_enabled = systemctl_is_enabled()
        except Exception:
            pass

        self._status_label.set_label(
            t("status_running") if self._is_active else t("status_stopped")
        )
        self._auto_start_label.set_label(
            t("status_enabled") if self._is_enabled else t("status_disabled")
        )
        self._auto_toggle_btn.set_label(
            t("btn_disable_auto") if self._is_enabled else t("btn_enable_auto")
        )

        evt = _read_file(DATA_DIR / "evt_channel")
        press = _read_file(DATA_DIR / "press_channel")
        self._evt_channel_label.set_label(
            f"{t('evt_channel_label')}: {evt if evt else '—'}"
        )
        self._press_channel_label.set_label(
            f"{t('press_channel_label')}: {press if press else '—'}"
        )

        status = _read_file(DATA_DIR / "status")
        if status == "running":
            self._data_fresh_label.set_label(t("hint_data_fresh"))
        elif status == "stopped":
            self._data_fresh_label.set_label(t("hint_not_running"))
        else:
            self._data_fresh_label.set_label(t("hint_no_data"))

    def _refresh_monitor(self):
        # Pen state
        pen_text = _read_file(DATA_DIR / "pen_state")
        hs_text = _read_file(DATA_DIR / "handshake_state")

        if pen_text:
            ps = parse_keyvalue(pen_text)
            vals = [
                hs_text if hs_text else ps.get("handshake_state", "—"),
                t("yes") if ps.get("connected") == "1" else t("no"),
                ps.get("mode", "—"),
                ps.get("stylus_id", "—"),
                t("yes") if ps.get("eraser") == "1" else t("no"),
                t("yes") if ps.get("holster") == "1" else t("no"),
                t("yes") if ps.get("ac") == "1" else t("no"),
                t("yes") if ps.get("touch") == "1" else t("no"),
            ]
            for lbl, val in zip(self._pen_value_labels, vals):
                lbl.set_label(val)
        else:
            for lbl in self._pen_value_labels:
                lbl.set_label("—")

        # Pressure
        press_text = _read_file(DATA_DIR / "pressure")
        if press_text:
            pp = parse_keyvalue(press_text)
            vals = [
                f"{pp.get('f1', '—')} / {pp.get('f2', '—')}",
                pp.get("p1", "—"), pp.get("p2", "—"),
                pp.get("p3", "—"), pp.get("p4", "—"),
                pp.get("max", "—"),
            ]
            for lbl, val in zip(self._press_value_labels, vals):
                lbl.set_label(val)
        else:
            for lbl in self._press_value_labels:
                lbl.set_label("—")

        # Keyboard
        kb_text = _read_file(DATA_DIR / "keyboard_state")
        if kb_text:
            kp = parse_keyvalue(kb_text)
            batt = kp.get("battery", "0")
            vals = [
                t("yes") if kp.get("connected") == "1" else (
                    t("stub") if kp.get("connected") == "0" else "—"
                ),
                f"{batt}%" if batt != "0" and batt != "255" else t("stub"),
                t("yes") if kp.get("detached") == "1" else t("no"),
                t("yes") if kp.get("charging") == "1" else t("no"),
            ]
            for lbl, val in zip(self._kb_value_labels, vals):
                lbl.set_label(val)
        else:
            for lbl in self._kb_value_labels:
                lbl.set_label("—")

    def _refresh_packet_log(self):
        if self.paused:
            return

        text = _read_file(DATA_DIR / "packet_log")
        if not text:
            return

        lines = text.strip().split("\n")
        new_lines = lines[len(self.packet_lines):]
        self.packet_lines = lines

        for line in new_lines:
            self._append_log_line(line)

    def _append_log_line(self, line):
        end_iter = self._log_buffer.get_end_iter()

        if "[EvtRx]" in line:
            tag = "evt_rx"
        elif "[EvtTx]" in line:
            tag = "evt_tx"
        elif "[Press]" in line:
            tag = "press"
        else:
            tag = None

        if tag:
            self._log_buffer.insert_with_tags_by_name(end_iter, line + "\n", tag)
        else:
            self._log_buffer.insert(end_iter, line + "\n")

        end_mark = self._log_buffer.get_end_iter()
        self._log_buffer.place_cursor(end_mark)
        # scroll to bottom via the textview
        adj = self._log_buffer.get_end_iter()

    # ═══════════════════════════════════════════════════════════════════
    #  Service control
    # ═══════════════════════════════════════════════════════════════════

    def _service_action(self, action):
        try:
            if action == "start":
                systemctl_start()
                self._toast("已启动 btmcu-bridge")
            elif action == "stop":
                systemctl_stop()
                self._toast("已停止 btmcu-bridge")
            elif action == "restart":
                systemctl_stop()
                systemctl_start()
                self._toast("已重启 btmcu-bridge")
        except Exception as e:
            self._toast(t("err_service", err=str(e)))

    def _toggle_auto_start(self):
        try:
            if self._is_enabled:
                systemctl_disable()
                self._toast("已禁用开机自启")
            else:
                systemctl_enable()
                self._toast("已启用开机自启")
        except Exception as e:
            self._toast(t("err_service", err=str(e)))

    # ═══════════════════════════════════════════════════════════════════
    #  Privilege escalation
    # ═══════════════════════════════════════════════════════════════════

    def _request_write_mode(self):
        script_path = os.path.abspath(__file__)
        if not os.path.exists(script_path):
            script_path = "/usr/local/lib/gaokun-btmcu-bridge-tuner/tune.py"

        ready_file = f"/tmp/btmcu-bridge-tuner-ready-{uuid.uuid4().hex}.txt"

        env_vars = []
        for v in ["DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY",
                   "XDG_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS"]:
            val = os.environ.get(v)
            if val:
                env_vars.append(f"{v}={val}")

        env_str = " ".join(env_vars)
        cmd = (f"pkexec env {env_str} python3 {script_path} "
               f"--write-enabled --ready-file {ready_file}")

        subprocess.Popen(cmd, shell=True,
                         stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)

        def _check_ready():
            if os.path.exists(ready_file):
                try:
                    os.unlink(ready_file)
                except Exception:
                    pass
                self.close()
                return False
            return True

        GLib.timeout_add(200, _check_ready)

    def _announce_write_ready(self):
        if WRITE_READY_FILE:
            try:
                Path(WRITE_READY_FILE).write_text("ready")
            except Exception:
                pass

    def _reset_defaults(self):
        try:
            write_config(dict(DEFAULT_CONFIG))
            self._toast(t("hint_reset_done"))
        except Exception as e:
            self._toast(t("err_config_write", err=str(e)))

    # ═══════════════════════════════════════════════════════════════════
    #  Packet log controls
    # ═══════════════════════════════════════════════════════════════════

    def _toggle_pause(self):
        self.paused = not self.paused
        if self.paused:
            self._pause_btn.set_label(t("btn_resume"))
            self._paused_label.set_label(t("hint_paused"))
        else:
            self._pause_btn.set_label(t("btn_pause"))
            self._paused_label.set_label("")
            text = _read_file(DATA_DIR / "packet_log")
            if text:
                self.packet_lines = []
                self._log_buffer.set_text("")
                for line in text.strip().split("\n"):
                    self.packet_lines.append(line)
                    self._append_log_line(line)

    def _clear_log(self):
        self._log_buffer.set_text("")
        self.packet_lines = []

    # ═══════════════════════════════════════════════════════════════════
    #  Command injection
    # ═══════════════════════════════════════════════════════════════════

    def _inject_history(self, msg):
        ts = datetime.now().strftime("%H:%M:%S")
        end_iter = self._hist_buffer.get_end_iter()
        self._hist_buffer.insert(end_iter, f"{ts}  {msg}\n")
        self._toast(f"已排队: {msg}")

    def _inject_custom(self):
        cmd_hex = self._cmd_entry.get_text().strip()
        payload_hex = self._payload_entry.get_text().strip()

        if not cmd_hex:
            self._toast("请输入命令 ID")
            return
        try:
            int(cmd_hex, 16)
        except ValueError:
            self._toast("命令 ID 格式错误")
            return

        if payload_hex:
            payload_hex = payload_hex.replace(" ", "")
            try:
                bytes.fromhex(payload_hex)
            except ValueError:
                self._toast("Payload 格式错误")
                return

        msg = f"CUSTOM: 0x{cmd_hex}"
        if payload_hex:
            msg += f" payload={payload_hex}"
        self._inject_history(msg)


# ── Application ──────────────────────────────────────────────────────

class BtmcuTunerApp(Adw.Application):
    def __init__(self):
        super().__init__(application_id="io.github.psacal.btmcu-bridge-tuner")
        self.connect("activate", self._on_activate)

    def _on_activate(self, app):
        window = BtmcuTunerWindow()
        window.set_application(app)
        window.present()


def main():
    app = BtmcuTunerApp()
    return app.run(sys.argv)


if __name__ == "__main__":
    sys.exit(main())
