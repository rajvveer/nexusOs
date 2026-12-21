#!/bin/sh
# One radio per session. Credentials are read only from a root-owned private file.
set -eu
umask 077
check_device() {
    case "$1" in ''|*[!a-zA-Z0-9_-]*) exit 2 ;; esac
    dev=/sys/class/net/$1/device
    [ "$(cat "$dev/vendor")" = 0x14c3 ] && [ "$(cat "$dev/device")" = 0x0616 ] &&
        [ "$(basename "$(readlink -f "$dev/driver")")" = mt7921e ] || {
            echo 'Expected RZ616 bound to mt7921e' >&2
            exit 2
        }
}
radio() {
    # Limit changes to the selected wiphy. A physical switch always wins.
    for control in "/sys/class/net/$1/phy80211"/rfkill*; do
        [ -e "$control/soft" ] || continue
        if [ "$2" = 0 ] && [ "$(cat "$control/hard")" != 0 ]; then
            echo 'Radio blocked by hardware switch' >&2
            return 1
        fi
        echo "$2" >"$control/soft"
        [ "$(cat "$control/soft")" = "$2" ] || return 1
        return 0
    done
    echo 'No per-radio rfkill control' >&2
    return 1
}
stop_lease() {
    pidfile=/run/udhcpc-$1.pid
    if [ -r "$pidfile" ]; then
        pid=$(cat "$pidfile")
        case "$pid" in ''|*[!0-9]*) return 1 ;; esac
        if [ -r "/proc/$pid/comm" ] && [ "$(cat "/proc/$pid/comm")" = udhcpc ]; then
            kill "$pid"
        fi
        rm -f "$pidfile"
    fi
}
connect() {
    iface=$1
    file=$2
    [ -f "$file" ] && [ "$(stat -Lc '%u:%a' "$file")" = 0:600 ] || {
        echo 'Expected root-owned mode 0600 wpa_supplicant configuration' >&2
        exit 2
    }
    radio "$iface" 0
    ip link set "$iface" up
    wpa_supplicant -B -Dnl80211 -i "$iface" -c "$file" -C /run/wpa_supplicant
    trap 'wpa_cli -p /run/wpa_supplicant -i "$iface" terminate >/dev/null 2>&1 || true' EXIT
    left=60
    until wpa_cli -p /run/wpa_supplicant -i "$iface" status | grep -qx wpa_state=COMPLETED; do
        left=$((left-1))
        [ "$left" -gt 0 ] || { echo 'Association timeout' >&2; exit 1; }
        sleep 0.25
    done
    echo 'WPA association complete'
    udhcpc -n -p "/run/udhcpc-$iface.pid" -i "$iface" -s /usr/bin/nexus-wifi -t 4 -T 2
    ip -4 addr show dev "$iface" | grep 'inet '
    trap - EXIT
}
case "${1:-}" in
    deconfig) ip addr flush dev "$interface" scope global ;;
    bound|renew)
        ifconfig "$interface" "$ip" netmask "$subnet" up
        for gateway in ${router:-}; do ip route replace default via "$gateway" dev "$interface"; break; done
        : >/etc/resolv.conf
        for server in ${dns:-}; do printf 'nameserver %s\n' "$server" >>/etc/resolv.conf; done ;;
    status) iw dev ;;
    scan|on|off|connect|disconnect)
        check_device "$2"
        case "$1" in
            scan) radio "$2" 0; ip link set "$2" up; iw dev "$2" scan ;;
            on) radio "$2" 0; ip link set "$2" up ;;
            connect) connect "$2" "$3" ;;
            disconnect|off)
                stop_lease "$2"
                wpa_cli -p /run/wpa_supplicant -i "$2" terminate || true
                ip addr flush dev "$2"
                ip link set "$2" down
                if [ "$1" = off ]; then radio "$2" 1; fi ;;
        esac ;;
    simulate)
        grep -qw 'nexus.test' /proc/cmdline
        for n in 0 1; do
            readlink -f "/sys/class/ieee80211/phy$n/device" | grep -q hwsim
        done
        # Separate the AP namespace so that a ping must cross the two simulated radios.
        unshare -n sh -c 'echo $$ >/run/ap.pid; exec sleep 90' &
        sleep 0.3
        ap=$(cat /run/ap.pid)
        iw phy phy0 set netns "$ap"
        in_ap() { nsenter -t "$ap" -n "$@"; }
        cat >/run/ap.conf <<'EOF'
interface=wlan0
driver=nl80211
ssid=NexusLab
hw_mode=g
channel=1
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_passphrase=local-virtual-test
EOF
        in_ap hostapd -B /run/ap.conf
        in_ap ifconfig wlan0 192.0.2.1 netmask 255.255.255.0 up
        cat >/run/dhcp.conf <<'EOF'
interface wlan0
start 192.0.2.10
end 192.0.2.20
option subnet 255.255.255.0
option router 192.0.2.1
EOF
        in_ap udhcpd /run/dhcp.conf
        cat >/run/client.conf <<'EOF'
network={
 ssid="NexusLab"
 scan_freq=2412
 key_mgmt=WPA-PSK
 psk="local-virtual-test"
}
EOF
        if (check_device wlan1) 2>/dev/null; then exit 1; fi
        chmod 0644 /run/client.conf
        if (connect wlan1 /run/client.conf) 2>/dev/null; then exit 1; fi
        chmod 0600 /run/client.conf
        echo 'Rejected simulated PCI device and public profile'
        radio wlan1 1
        radio wlan1 0
        echo "Radio soft block and unblock passed"
        connect wlan1 /run/client.conf
        ping -I wlan1 -c 2 -W 3 192.0.2.1 > /run/ping.log
        cat /run/ping.log
        grep -q "2 packets received" /run/ping.log
        stop_lease wlan1
        wpa_cli -p /run/wpa_supplicant -i wlan1 terminate
        ip addr flush dev wlan1
        ip link set wlan1 down
        radio wlan1 1
        echo 'WIFI PASS simulated WPA2 DHCP ICMP disconnect' ;;
    *) echo 'nexus-wifi status | scan/on/off/disconnect IFACE | connect IFACE CONFIG' >&2; exit 2 ;;
esac
