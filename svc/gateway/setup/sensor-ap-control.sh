#!/usr/bin/env bash
# Briefly pause/resume hostapd during BLE GATT admit so Raspberry Pi combo
# Wi-Fi/BLE radios (CYW43455) do not starve LE Create Connection.
# Installed on the Pi as /usr/local/sbin/bh-sensor-ap (root only).
#
#   sudo /usr/local/sbin/bh-sensor-ap pause
#   sudo /usr/local/sbin/bh-sensor-ap resume
set -euo pipefail

AP_IFACE="${AP_IFACE:-wlan0}"

die() { printf 'error: %s\n' "$*" >&2; exit 1; }

if [[ "$(id -u)" -ne 0 ]]; then
  die "run as root"
fi
[[ $# -eq 1 ]] || die "usage: $0 <pause|resume>"

case "$1" in
  pause)
    if systemctl is-active --quiet hostapd 2>/dev/null; then
      systemctl stop hostapd
      printf 'paused\n'
    else
      printf 'inactive\n'
    fi
    ;;
  resume)
    systemctl start hostapd
    if ! ip -4 -o addr show dev "${AP_IFACE}" 2>/dev/null | grep -q 'inet '; then
      systemctl restart bh-sensor-ap-net.service 2>/dev/null || true
      systemctl restart dnsmasq 2>/dev/null || true
    fi
    printf 'resumed\n'
    ;;
  *)
    die "usage: $0 <pause|resume>"
    ;;
esac
