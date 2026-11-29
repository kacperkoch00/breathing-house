#!/usr/bin/env bash
# Configure wlan0 on the Raspberry Pi as an isolated 2.4 GHz sensor-only AP.
# The Pi must be connected to the LAN via Ethernet (eth0); sensors on wlan0
# can only reach the Pi itself (10.42.0.1) and are never routed to eth0/LAN.
#
# Run on the Pi:
#   sudo ./svc/gateway/setup/setup-pi-ap.sh [app-user]
#
# Optional overrides:
#   AP_IFACE=wlan0  AP_SSID=BreathingHouse-Sensors  AP_PASSWORD=...
#   AP_COUNTRY=PL   AP_CHANNEL=6  AP_IP=10.42.0.1   MQTT_PORT=1883
#   FORCE_AP=1      (skip default-route safety check)
set -euo pipefail

APP_USER="${1:-${SUDO_USER:-root}}"
AP_IFACE="${AP_IFACE:-wlan0}"
AP_SSID="${AP_SSID:-BreathingHouse-Sensors}"
AP_PASSWORD="${AP_PASSWORD:-}"
AP_COUNTRY="${AP_COUNTRY:-PL}"
AP_CHANNEL="${AP_CHANNEL:-6}"
AP_IP="${AP_IP:-10.42.0.1}"
AP_NET_PREFIX="${AP_IP%.*}"
AP_DHCP_START="${AP_DHCP_START:-${AP_NET_PREFIX}.10}"
AP_DHCP_END="${AP_DHCP_END:-${AP_NET_PREFIX}.200}"
MQTT_PORT="${MQTT_PORT:-1883}"

STATE_DIR="/etc/breathing-house"
AP_ENV_FILE="${STATE_DIR}/sensor-ap.env"
HOSTAPD_CONF="/etc/hostapd/hostapd.conf"
DNSMASQ_CONF="/etc/dnsmasq.d/breathing-house-ap.conf"
NM_UNMANAGED_CONF="/etc/NetworkManager/conf.d/99-breathing-house-ap.conf"
NET_UNIT="/etc/systemd/system/bh-sensor-ap-net.service"

log() { printf '==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

require_root() {
  if [[ "$(id -u)" -ne 0 ]]; then
    die "run as root (sudo $0)"
  fi
}

check_interface_safe() {
  ip link show "${AP_IFACE}" >/dev/null 2>&1 || die "wireless interface not found: ${AP_IFACE}"

  local other_iface
  other_iface="$(ip -4 -o addr show scope global 2>/dev/null | awk -v ap="${AP_IFACE}" '$2 != ap {print $2; exit}' || true)"
  if [[ -z "${other_iface}" && "${FORCE_AP:-0}" != "1" ]]; then
    die "no IPv4 address found on any interface other than ${AP_IFACE}; configure Ethernet first so turning ${AP_IFACE} into an AP does not cut off SSH (override with FORCE_AP=1)"
  fi
}

load_or_generate_password() {
  if [[ -n "${AP_PASSWORD}" ]]; then
    return
  fi
  if [[ -f "${AP_ENV_FILE}" ]]; then
    local existing
    existing="$(awk -F= '/^SENSOR_WIFI_PASS=/{sub(/^[^=]*=/, ""); print; exit}' "${AP_ENV_FILE}" || true)"
    if [[ ${#existing} -ge 8 ]]; then
      AP_PASSWORD="${existing}"
      log "reusing existing AP passphrase from ${AP_ENV_FILE}"
      return
    fi
  fi
  AP_PASSWORD="$(od -An -tx1 -N12 /dev/urandom | tr -d ' \n')"
  log "generated new WPA2 passphrase for ${AP_SSID}"
}

install_packages() {
  if dpkg -s hostapd dnsmasq iw rfkill >/dev/null 2>&1; then
    log "hostapd, dnsmasq, iw, rfkill already installed"
    return
  fi
  command -v apt-get >/dev/null 2>&1 || die "apt-get not found; this script targets Raspberry Pi OS / Debian"
  log "installing hostapd and dnsmasq"
  apt-get update -y
  DEBIAN_FRONTEND=noninteractive apt-get install -y hostapd dnsmasq iw rfkill
}

unmanage_wifi_interface() {
  if [[ -d /etc/NetworkManager ]]; then
    log "marking ${AP_IFACE} unmanaged in NetworkManager"
    mkdir -p /etc/NetworkManager/conf.d
    cat > "${NM_UNMANAGED_CONF}" <<EOF
[keyfile]
unmanaged-devices=interface-name:${AP_IFACE}
EOF
    chmod 644 "${NM_UNMANAGED_CONF}"
    if systemctl is-active --quiet NetworkManager; then
      nmcli device disconnect "${AP_IFACE}" >/dev/null 2>&1 || true
      nmcli device set "${AP_IFACE}" managed no >/dev/null 2>&1 || true
      systemctl reload NetworkManager || true
    fi
  fi

  if [[ -f /etc/dhcpcd.conf ]] && ! grep -qE "^denyinterfaces[[:space:]]+${AP_IFACE}\b" /etc/dhcpcd.conf; then
    log "adding denyinterfaces ${AP_IFACE} to /etc/dhcpcd.conf"
    printf '\ndenyinterfaces %s\n' "${AP_IFACE}" >> /etc/dhcpcd.conf
    if systemctl is-active --quiet dhcpcd; then
      systemctl restart dhcpcd || true
    fi
  fi
}

configure_static_ip_unit() {
  local rfkill_bin iw_bin ip_bin
  rfkill_bin="$(command -v rfkill)"
  iw_bin="$(command -v iw)"
  ip_bin="$(command -v ip)"

  log "configuring static IP ${AP_IP}/24 on ${AP_IFACE}"
  cat > "${NET_UNIT}" <<EOF
[Unit]
Description=Breathing House sensor AP interface (${AP_IFACE})
After=network-pre.target NetworkManager.service
Before=hostapd.service dnsmasq.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=${rfkill_bin} unblock wifi
ExecStart=-${iw_bin} reg set ${AP_COUNTRY}
ExecStart=${ip_bin} addr flush dev ${AP_IFACE}
ExecStart=${ip_bin} addr add ${AP_IP}/24 dev ${AP_IFACE}
ExecStart=${ip_bin} link set ${AP_IFACE} up

[Install]
WantedBy=multi-user.target
EOF
  chmod 644 "${NET_UNIT}"
  systemctl daemon-reload
  systemctl enable bh-sensor-ap-net.service
  systemctl restart bh-sensor-ap-net.service
}

configure_hostapd() {
  log "configuring hostapd (${AP_SSID}, 2.4 GHz ch ${AP_CHANNEL}, client-isolated)"
  install -d -m 755 /etc/hostapd
  cat > "${HOSTAPD_CONF}" <<EOF
interface=${AP_IFACE}
driver=nl80211
country_code=${AP_COUNTRY}
ssid=${AP_SSID}
hw_mode=g
channel=${AP_CHANNEL}
ieee80211n=1
wmm_enabled=1
auth_algs=1
ignore_broadcast_ssid=0
wpa=2
wpa_passphrase=${AP_PASSWORD}
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
ap_isolate=1
EOF
  chmod 600 "${HOSTAPD_CONF}"

  if [[ -f /etc/default/hostapd ]]; then
    if grep -qE '^#?DAEMON_CONF=' /etc/default/hostapd; then
      sed -i 's|^#\?DAEMON_CONF=.*|DAEMON_CONF="/etc/hostapd/hostapd.conf"|' /etc/default/hostapd
    else
      printf '\nDAEMON_CONF="/etc/hostapd/hostapd.conf"\n' >> /etc/default/hostapd
    fi
  fi

  systemctl unmask hostapd || true
  systemctl enable hostapd
  systemctl restart hostapd
  systemctl is-active --quiet hostapd || die "hostapd failed to start (check: journalctl -u hostapd -n 30)"
}

configure_dnsmasq() {
  log "configuring dnsmasq DHCP-only on ${AP_IFACE} (${AP_DHCP_START}-${AP_DHCP_END})"
  install -d -m 755 /etc/dnsmasq.d
  cat > "${DNSMASQ_CONF}" <<EOF
interface=${AP_IFACE}
except-interface=lo
bind-interfaces
port=0
dhcp-range=${AP_DHCP_START},${AP_DHCP_END},255.255.255.0,24h
# Do not advertise a default gateway or DNS: sensors only talk to this Pi.
dhcp-option=3
dhcp-option=6
EOF
  chmod 644 "${DNSMASQ_CONF}"

  # Re-assert static IP in case hostapd reset link state before dnsmasq binds.
  ip addr replace "${AP_IP}/24" dev "${AP_IFACE}"
  ip link set "${AP_IFACE}" up

  systemctl enable dnsmasq
  systemctl restart dnsmasq
  systemctl is-active --quiet dnsmasq || die "dnsmasq failed to start (check: journalctl -u dnsmasq -n 30)"
}

write_ap_env() {
  local group="root"
  if id -u "${APP_USER}" >/dev/null 2>&1; then
    group="$(id -gn "${APP_USER}")"
  fi
  install -d -m 755 "${STATE_DIR}"
  cat > "${AP_ENV_FILE}" <<EOF
SENSOR_WIFI_SSID=${AP_SSID}
SENSOR_WIFI_PASS=${AP_PASSWORD}
SENSOR_MQTT_BROKER=${AP_IP}:${MQTT_PORT}
EOF
  chown "root:${group}" "${AP_ENV_FILE}"
  chmod 640 "${AP_ENV_FILE}"
  log "wrote sensor AP credentials to ${AP_ENV_FILE} (group=${group})"

  if systemctl is-enabled --quiet breathing-house-gateway 2>/dev/null || systemctl is-active --quiet breathing-house-gateway 2>/dev/null; then
    log "restarting breathing-house-gateway to load ${AP_ENV_FILE}"
    systemctl restart breathing-house-gateway
  fi
}

require_root
check_interface_safe
load_or_generate_password
install_packages
unmanage_wifi_interface
configure_static_ip_unit
configure_hostapd
configure_dnsmasq
write_ap_env
log "Sensor AP ready: SSID=${AP_SSID} broker=${AP_IP}:${MQTT_PORT} on ${AP_IFACE}"
