# btmcu-bridge

BT-MCU 键盘/手写笔 Linux 用户态适配层 — hidraw → uinput → evdev。

## 概述

将华为 MateBook E Go (gaokun3) 的 BT-MCU 手写笔/键盘 HID 数据包
转换为标准 Linux evdev 事件，使键盘分离检测和手写笔功能在 Linux 下
原生可用。

```
/dev/hidrawX ──→ btmcu-bridge ──→ uinput ──→ evdev ──→ Wayland / X11
```

纯用户态实现，不需要修改内核。

## 构建

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make
```

依赖：仅 Linux 内核头文件 + libc（无第三方库）。

## 安装

```bash
sudo make install
```

安装内容：
- `/usr/bin/btmcu-bridge` — daemon
- `/usr/lib/systemd/system/btmcu-bridge.service` — systemd 服务
- `/etc/default/btmcu-bridge` — 配置文件
- `/usr/local/lib/gaokun-btmcu-bridge-tuner/` — GTK4 调试界面
- `/usr/bin/find-btmcu-devices.sh` — 设备扫描脚本

## 使用

### 1. 查找设备

```bash
find-btmcu-devices.sh
```

输出示例：
```
/dev/hidraw3 → Event (col00)
/dev/hidraw4 → Pressure (col01)
```

### 2. 加载 uinput 模块

```bash
sudo modprobe uinput
```

### 3. 启动 daemon

```bash
# 自动发现设备
sudo btmcu-bridge

# 手动指定设备
sudo btmcu-bridge --evt-device /dev/hidraw3 --press-device /dev/hidraw4

# 后台运行
sudo btmcu-bridge --daemon
```

### 4. 启动调试界面

```bash
btmcu-bridge-tune
```

### 5. 验证 uinput 设备

```bash
sudo evtest
# 应列出 "BT-MCU Stylus" 和 "BT-MCU Tablet Switch"
```

### 6. 使用 systemd 服务（推荐）

```bash
sudo systemctl enable --now btmcu-bridge
sudo systemctl status btmcu-bridge
```

## 架构

```
src/
├── transport.c/h      Linux hidraw 传输层
├── pen.c/h            手写笔协议引擎 (EGoTouchRev 移植)
├── keyboard.c/h       键盘协议引擎 (骨架)
├── uinput_sink.c/h    uinput evdev 输出
└── main.c             daemon 主循环 (epoll)
```

## 开发状态

| 模块 | 状态 | 说明 |
|------|------|------|
| transport | ✅ 完成 | hidraw open/read/write + 设备发现 |
| pen | ✅ 完成 | 100% EGoTouchRev 协议移植 |
| keyboard | 🔶 骨架 | 等待逆向 worker 补充字节级解析 |
| uinput_sink | ✅ 完成 | 触摸笔 + 平板模式开关设备 |
| tuner | ✅ 完成 | GTK4 Python，与 ssc-bridge-tuner 同架构 |

### 键盘部分阻塞

键盘响应包的字节级格式正在逆向分析中。见：
`/home/user/.claude/projects/-home-user-claude-ws-slpi-fix/memory/windows-re-handoff.md`

## 许可证

待定
