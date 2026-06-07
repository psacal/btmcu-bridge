#!/bin/bash
# find-btmcu-devices.sh — scan /dev/hidraw* for BT-MCU (Huawei pen/keyboard)
#
# Lists matching devices with their physical paths.
# The BT-MCU composite HID presents two interfaces:
#   input0 (col00) — Event channel  (commands + pen events)
#   input1 (col01) — Pressure channel (0x55 reports)
#
# This script is a diagnostic helper; the daemon does its own
# auto-discovery via transport_scan_devices().

set -e

SCAN_COUNT=0
MATCHED=0

echo "Scanning /dev/hidraw* for BT-MCU devices (VID=0x12D1 PID=0x10B8)..."
echo ""

for dev in /dev/hidraw*; do
    [ -e "$dev" ] || continue
    SCAN_COUNT=$((SCAN_COUNT + 1))

    # Read device info from sysfs (doesn't require opening the device)
    dev_name=$(basename "$dev")

    vid_hex=$(cat "/sys/class/hidraw/${dev_name}/device/uevent" 2>/dev/null \
              | grep HID_ID | sed 's/.*://' | cut -d' ' -f1 | cut -d: -f1 || true)
    pid_hex=$(cat "/sys/class/hidraw/${dev_name}/device/uevent" 2>/dev/null \
              | grep HID_ID | sed 's/.*://' | cut -d' ' -f1 | cut -d: -f2 || true)

    if [ "$vid_hex" = "0003" ]; then
        # HID_ID format: HID_ID=0003:000012D1:000010B8
        full_id=$(cat "/sys/class/hidraw/${dev_name}/device/uevent" 2>/dev/null \
                  | grep HID_ID | sed 's/HID_ID=//')
        vid_hex=$(echo "$full_id" | cut -d: -f2)
        pid_hex=$(echo "$full_id" | cut -d: -f3)
    fi

    # Convert hex to uppercase for comparison
    vid_upper=$(echo "$vid_hex" | tr 'a-f' 'A-F')
    pid_upper=$(echo "$pid_hex" | tr 'a-f' 'A-F')

    if [ "$vid_upper" = "000012D1" ] && [ "$pid_upper" = "000010B8" ]; then
        MATCHED=$((MATCHED + 1))
        phys=$(cat "/sys/class/hidraw/${dev_name}/device/phys" 2>/dev/null || echo "unknown")
        name=$(cat "/sys/class/hidraw/${dev_name}/device/name" 2>/dev/null || echo "unknown")

        # Determine channel type from physical path
        channel="unknown"
        case "$phys" in
            *input0*) channel="Event (col00)" ;;
            *input1*) channel="Pressure (col01)" ;;
        esac

        echo "  $dev → $channel"
        echo "    phys: $phys"
        echo "    name: $name"
        echo ""
    fi
done

echo "Scanned: $SCAN_COUNT device(s), matched: $MATCHED"
