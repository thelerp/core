#!/bin/sh
# NetworkManager and Bluetooth one-shot helper.
set -eu

cmd=${1:-}
shift || true

need_nmcli() {
    command -v nmcli >/dev/null 2>&1 || { echo "NetworkManager (nmcli) is not installed." >&2; exit 127; }
}

wifi_dev() {
    nmcli -t -f DEVICE,TYPE device 2>/dev/null | awk -F: '$2=="wifi" {print $1; exit}'
}

unescape_nm() {
    NM_RAW="$1" awk 'BEGIN {
        s = ENVIRON["NM_RAW"]
        out = ""
        n = length(s)
        for (i = 1; i <= n; i++) {
            c = substr(s, i, 1)
            if (c == "\\" && i < n) {
                i++
                out = out substr(s, i, 1)
            } else {
                out = out c
            }
        }
        printf "%s", out
    }'
}

nm_find_field() {
    # Match terse nmcli rows where literal colons are backslash-escaped.
    NM_MATCH_COL=$1 NM_TARGET=$2 NM_OUT_COL=$3 NM_FILTER_COL=${4:-0} NM_FILTER_VAL=${5:-} awk '
        function split_nm(line, out,    i, n, c, field, idx) {
            delete out
            idx = 1
            field = ""
            n = length(line)
            for (i = 1; i <= n; i++) {
                c = substr(line, i, 1)
                if (c == "\\" && i < n) {
                    i++
                    field = field substr(line, i, 1)
                } else if (c == ":") {
                    out[idx++] = field
                    field = ""
                } else {
                    field = field c
                }
            }
            out[idx] = field
            return idx
        }
        {
            split_nm($0, f)
            mc = ENVIRON["NM_MATCH_COL"] + 0
            fc = ENVIRON["NM_FILTER_COL"] + 0
            oc = ENVIRON["NM_OUT_COL"] + 0
            if (f[mc] == ENVIRON["NM_TARGET"] && (fc == 0 || f[fc] == ENVIRON["NM_FILTER_VAL"])) {
                print f[oc]
                exit
            }
        }
    '
}

wifi_dev_for_connection() {
    nmcli -t -f DEVICE,TYPE,STATE,CONNECTION device 2>/dev/null \
        | nm_find_field 4 "$1" 1 2 wifi
}

active_dev_for_connection() {
    nmcli -t -f NAME,DEVICE connection show --active 2>/dev/null \
        | nm_find_field 1 "$1" 2
}

nm_con() {
    nmcli -g "$1" connection show id "$2" 2>/dev/null | head -n 1 || true
}

nm_dev() {
    nmcli -g "$1" device show "$2" 2>/dev/null | head -n 1 || true
}

sec_label() {
    case "$1" in
        "") echo "Open" ;;
        sae) echo "WPA3 Personal" ;;
        wpa-psk) echo "WPA2 Personal" ;;
        wpa-eap|wpa-eap-suite-b-192) echo "WPA Enterprise" ;;
        none) echo "WEP" ;;
        *) printf '%s\n' "$1" ;;
    esac
}

prefix_to_mask() {
    p=$1
    case "$p" in ''|*[!0-9]*) echo ""; return ;; esac
    if [ "$p" -lt 0 ] || [ "$p" -gt 32 ]; then echo ""; return; fi
    out=""; i=0
    while [ "$i" -lt 4 ]; do
        bits=$(( p - i * 8 ))
        if [ "$bits" -ge 8 ]; then oct=255
        elif [ "$bits" -le 0 ]; then oct=0
        else oct=$(( 256 - (1 << (8 - bits)) ))
        fi
        out="${out}${out:+.}${oct}"
        i=$(( i + 1 ))
    done
    echo "$out"
}

mask_to_prefix() {
    case "$1" in *.*.*.*) ;; *) echo "24"; return ;; esac
    oldifs=$IFS; IFS=.; set -- $1; IFS=$oldifs
    [ "$#" -eq 4 ] || { echo "24"; return; }
    total=0
    for oct in "$1" "$2" "$3" "$4"; do
        case "$oct" in
            255) total=$(( total + 8 )) ;;
            254) total=$(( total + 7 )) ;;
            252) total=$(( total + 6 )) ;;
            248) total=$(( total + 5 )) ;;
            240) total=$(( total + 4 )) ;;
            224) total=$(( total + 3 )) ;;
            192) total=$(( total + 2 )) ;;
            128) total=$(( total + 1 )) ;;
            0) ;;
            *) echo "24"; return ;;
        esac
    done
    echo "$total"
}

has_gsettings_proxy() {
    command -v gsettings >/dev/null 2>&1 \
        && gsettings list-schemas 2>/dev/null | grep -qx 'org.gnome.system.proxy'
}

case "$cmd" in
    wifi-state)
        need_nmcli
        dev=$(wifi_dev || true)
        printf 'device=%s\n' "$dev"
        if [ -n "$dev" ]; then
            printf 'autoconnect=%s\nmac=%s\n' "$(nm_dev GENERAL.AUTOCONNECT "$dev")" "$(nm_dev GENERAL.HWADDR "$dev")"
        fi
        ;;

    wifi-autoconnect-device)
        need_nmcli
        dev=$(wifi_dev || true)
        [ -n "$dev" ] || { echo "No Wi-Fi device found." >&2; exit 1; }
        nmcli device set "$dev" autoconnect "${1:-yes}"
        ;;

    wifi-autoconnect)
        need_nmcli
        nmcli connection modify id "${1:?missing connection name}" connection.autoconnect "${2:-yes}"
        ;;

    wifi-hotspot-autoconnect)
        need_nmcli
        val=${1:-yes}
        # Apply autoconnect to metered Wi-Fi profiles (tethered hotspots).
        nmcli -t -f NAME,TYPE connection show 2>/dev/null | while IFS= read -r line; do
            [ "${line##*:}" = "802-11-wireless" ] || continue
            n=$(unescape_nm "${line%:*}")
            m=$(nm_con connection.metered "$n")
            if [ "$m" = "yes" ] || [ "$m" = "1" ]; then
                nmcli connection modify id "$n" connection.autoconnect "$val" 2>/dev/null || true
            fi
        done
        ;;

    wifi-advanced)
        need_nmcli
        dev=$(wifi_dev || true)
        hw=""
        [ -n "$dev" ] && hw=$(nm_dev GENERAL.HWADDR "$dev")
        printf 'mac=%s\n' "$hw"
        nmcli -t -f NAME,TYPE,ACTIVE,AUTOCONNECT connection show 2>/dev/null | while IFS= read -r line; do
            # Parse from the right so escaped colons in SSIDs stay intact.
            ac=${line##*:}; rest=${line%:*}
            act=${rest##*:}; rest=${rest%:*}
            typ=${rest##*:}; raw=${rest%:*}
            [ "$typ" = "802-11-wireless" ] || continue
            name=$(unescape_nm "$raw")
            km=$(nm_con 802-11-wireless-security.key-mgmt "$name")
            sec=1; [ -z "$km" ] && sec=0
            printf 'known=%s\t%s\t%s\t%s\t%s\n' "$name" "$(sec_label "$km")" "$ac" "$act" "$sec"
        done
        ;;

    wifi-details)
        need_nmcli
        name=${1:-}
        [ -n "$name" ] || exit 0
        nmcli -g connection.id connection show id "$name" >/dev/null 2>&1 || exit 1

        cat <<EOF
name=$name
autoconnect=$(nm_con connection.autoconnect "$name")
lastused=$(nm_con connection.timestamp "$name")
security=$(nm_con 802-11-wireless-security.key-mgmt "$name")
metered=$(nm_con connection.metered "$name")
cloned_mac=$(nm_con 802-11-wireless.cloned-mac-address "$name")
mtu=$(nm_con 802-11-wireless.mtu "$name")
ipv4_method=$(nm_con ipv4.method "$name")
ipv4_addresses=$(nm_con ipv4.addresses "$name")
ipv4_gateway_cfg=$(nm_con ipv4.gateway "$name")
ipv4_dhcp_client_id=$(nm_con ipv4.dhcp-client-id "$name")
ipv4_dns_cfg=$(nm_con ipv4.dns "$name")
ipv4_dns_search_cfg=$(nm_con ipv4.dns-search "$name")
ipv4_ignore_auto_dns=$(nm_con ipv4.ignore-auto-dns "$name")
ipv6_method=$(nm_con ipv6.method "$name")
proxy_method=$(nm_con proxy.method "$name")
proxy_pac_url=$(nm_con proxy.pac-url "$name")
EOF

        wdev=$(wifi_dev || true)
        if [ -n "$wdev" ]; then
            hw=$(nm_dev GENERAL.HWADDR "$wdev")
            perm=$(cat "/sys/class/net/$wdev/address" 2>/dev/null || true)
            printf 'hw_mac=%s\nactive_mac=%s\n' "${hw:-$perm}" "${perm:-$hw}"
        fi

        dev=$(wifi_dev_for_connection "$name")
        if [ -n "$dev" ]; then
            printf 'device=%s\n' "$dev"
            nmcli -t -f IP4.ADDRESS,IP4.GATEWAY,IP4.DNS,IP4.DOMAIN,IP6.ADDRESS,IP6.GATEWAY device show "$dev" 2>/dev/null || true
            first_ip=$(nmcli -t -f IP4.ADDRESS device show "$dev" 2>/dev/null | head -n 1 | cut -d: -f2- || true)
            case "$first_ip" in
                */*)
                    pfx=${first_ip##*/}
                    printf 'live_ipv4=%s\nlive_prefix=%s\nlive_mask=%s\n' \
                        "${first_ip%%/*}" "$pfx" "$(prefix_to_mask "$pfx")"
                    ;;
            esac
        fi

        if has_gsettings_proxy; then
            gs() { gsettings get "$1" "$2" 2>/dev/null | tr -d "'"; }
            cat <<EOF
gsettings_proxy=1
gs_mode=$(gs org.gnome.system.proxy mode)
gs_pac=$(gs org.gnome.system.proxy autoconfig-url)
gs_http_host=$(gs org.gnome.system.proxy.http host)
gs_http_port=$(gsettings get org.gnome.system.proxy.http port 2>/dev/null)
gs_https_host=$(gs org.gnome.system.proxy.https host)
gs_https_port=$(gsettings get org.gnome.system.proxy.https port 2>/dev/null)
gs_socks_host=$(gs org.gnome.system.proxy.socks host)
gs_socks_port=$(gsettings get org.gnome.system.proxy.socks port 2>/dev/null)
gs_ignore=$(gsettings get org.gnome.system.proxy ignore-hosts 2>/dev/null | tr -d "[]' ")
EOF
        else
            printf 'gsettings_proxy=0\n'
        fi
        ;;

    wifi-apply)
        need_nmcli
        name=${1:?missing connection name}
        shift
        autoconnect=""; metered=""; cloned_mac=""; mtu=""
        ipv4_method=""; ipv4_ip=""; ipv4_mask=""; ipv4_gw=""; dhcp_id=""
        ipv6_method=""; dns_list=""; dns_search=""; dns_custom=""
        proxy_auto=""; proxy_pac=""; proxy_pac_url=""
        http_on=""; http_srv=""; https_on=""; https_srv=""; socks_on=""; socks_srv=""; bypass=""
        reapply=0

        for arg in "$@"; do
            k=${arg%%=*}; v=${arg#*=}
            case "$k" in
                autoconnect) autoconnect=$v ;;
                metered) metered=$v ;;
                cloned_mac) cloned_mac=$v ;;
                mtu) mtu=$v ;;
                ipv4_method) ipv4_method=$v ;;
                ipv4_ip) ipv4_ip=$v ;;
                ipv4_mask) ipv4_mask=$v ;;
                ipv4_gw) ipv4_gw=$v ;;
                dhcp_id) dhcp_id=$v ;;
                ipv6_method) ipv6_method=$v ;;
                dns_list) dns_list=$v ;;
                dns_search) dns_search=$v ;;
                dns_custom) dns_custom=$v ;;
                proxy_auto) proxy_auto=$v ;;
                proxy_pac) proxy_pac=$v ;;
                proxy_pac_url) proxy_pac_url=$v ;;
                http_on) http_on=$v ;;
                http_srv) http_srv=$v ;;
                https_on) https_on=$v ;;
                https_srv) https_srv=$v ;;
                socks_on) socks_on=$v ;;
                socks_srv) socks_srv=$v ;;
                bypass) bypass=$v ;;
                reapply) reapply=$v ;;
            esac
        done

        [ -n "$autoconnect" ] && nmcli connection modify id "$name" connection.autoconnect "$autoconnect"
        [ -n "$metered" ] && nmcli connection modify id "$name" connection.metered "$metered"
        [ -n "$cloned_mac" ] && nmcli connection modify id "$name" 802-11-wireless.cloned-mac-address "$cloned_mac"
        if [ -n "$mtu" ]; then
            [ "$mtu" = "auto" ] && mtu=0
            nmcli connection modify id "$name" 802-11-wireless.mtu "$mtu"
        fi

        if [ -n "$ipv4_method" ]; then
            if [ "$ipv4_method" = "manual" ]; then
                addr="$ipv4_ip"
                case "$addr" in
                    */*) ;;
                    *) [ -n "$addr" ] && addr="${addr}/$(mask_to_prefix "$ipv4_mask")" ;;
                esac
                [ -n "$addr" ] || { echo "Enter an IPv4 address for manual configuration." >&2; exit 1; }
                nmcli connection modify id "$name" ipv4.method manual ipv4.addresses "$addr" ipv4.gateway "$ipv4_gw"
            else
                nmcli connection modify id "$name" ipv4.method "$ipv4_method" ipv4.addresses "" ipv4.gateway ""
            fi
        fi
        nmcli connection modify id "$name" ipv4.dhcp-client-id "$dhcp_id"
        [ -n "$ipv6_method" ] && nmcli connection modify id "$name" ipv6.method "$ipv6_method"

        if [ "$dns_custom" = "1" ] && [ -n "$dns_list" ]; then
            nmcli connection modify id "$name" ipv4.dns "$dns_list" ipv4.ignore-auto-dns yes
        else
            nmcli connection modify id "$name" ipv4.dns "" ipv4.ignore-auto-dns no
        fi
        nmcli connection modify id "$name" ipv4.dns-search "$dns_search"

        if [ "$proxy_pac" = "1" ] && [ -n "$proxy_pac_url" ]; then
            nmcli connection modify id "$name" proxy.method auto proxy.pac-url "$proxy_pac_url"
        elif [ "$proxy_auto" = "1" ]; then
            nmcli connection modify id "$name" proxy.method auto proxy.pac-url ""
        else
            nmcli connection modify id "$name" proxy.method none proxy.pac-url ""
        fi

        if has_gsettings_proxy; then
            if [ "$proxy_pac" = "1" ] || [ "$proxy_auto" = "1" ]; then
                gsettings set org.gnome.system.proxy mode 'auto' 2>/dev/null || true
                gsettings set org.gnome.system.proxy autoconfig-url "$proxy_pac_url" 2>/dev/null || true
            elif [ "$http_on" = "1" ] || [ "$https_on" = "1" ] || [ "$socks_on" = "1" ]; then
                gsettings set org.gnome.system.proxy mode 'manual' 2>/dev/null || true
            else
                gsettings set org.gnome.system.proxy mode 'none' 2>/dev/null || true
            fi
            set_hp() {
                if [ "$2" = "1" ] && [ -n "$3" ]; then
                    h=${3%:*}; p=${3##*:}
                    [ "$h" = "$p" ] && p=0
                    gsettings set "$1" host "$h" 2>/dev/null || true
                    gsettings set "$1" port "$p" 2>/dev/null || true
                else
                    gsettings set "$1" host "" 2>/dev/null || true
                    gsettings set "$1" port 0 2>/dev/null || true
                fi
            }
            set_hp org.gnome.system.proxy.http "$http_on" "$http_srv"
            set_hp org.gnome.system.proxy.https "$https_on" "$https_srv"
            set_hp org.gnome.system.proxy.socks "$socks_on" "$socks_srv"
            if [ -n "$bypass" ]; then
                arr=$(printf '%s' "$bypass" | awk -F, '{
                    printf "["
                    for (i=1; i<=NF; i++) {
                        gsub(/^[ \t]+|[ \t]+$/, "", $i)
                        if ($i != "") {
                            if (n++) printf ", "
                            gsub(/\x27/, "", $i)
                            printf "\x27%s\x27", $i
                        }
                    }
                    printf "]"
                }')
                gsettings set org.gnome.system.proxy ignore-hosts "$arr" 2>/dev/null || true
            fi
        fi

        if [ "$reapply" = "1" ]; then
            nmcli connection up id "$name" >/dev/null 2>&1 || true
        fi
        ;;

    wifi-renew)
        need_nmcli
        name=${1:?missing connection name}
        dev=$(wifi_dev_for_connection "$name")
        if [ -n "$dev" ]; then
            nmcli device reapply "$dev" || nmcli connection up id "$name"
        else
            nmcli connection up id "$name"
        fi
        ;;

    services)
        need_nmcli
        nmcli -t -f NAME,TYPE,ACTIVE,DEVICE connection show 2>/dev/null | while IFS= read -r line; do
            dev=${line##*:}; rest=${line%:*}
            act=${rest##*:}; rest=${rest%:*}
            typ=${rest##*:}; raw=${rest%:*}
            case "$typ" in
                802-3-ethernet|bridge|bond|vlan|tun|dummy|bluetooth) ;;
                *) continue ;;
            esac
            name=$(unescape_nm "$raw")
            metric=$(nm_con ipv4.route-metric "$name")
            [ -n "$metric" ] || metric="-1"
            ip=""; mac=""
            if [ -n "$dev" ] && [ "$dev" != "--" ]; then
                ip=$(nmcli -t -f IP4.ADDRESS device show "$dev" 2>/dev/null | head -n 1 | cut -d: -f2- | cut -d/ -f1 || true)
                mac=$(nm_dev GENERAL.HWADDR "$dev")
            fi
            printf 'svc=%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$name" "$typ" "$act" "$dev" "$ip" "$mac" "$metric"
        done
        ;;

    service-order)
        need_nmcli
        m=100
        for name in "$@"; do
            nmcli connection modify id "$name" ipv4.route-metric "$m"
            m=$(( m + 100 ))
        done
        ;;

    service-add)
        need_nmcli
        typ=${1:?missing type}; name=${2:?missing name}; ifname=${3:-}
        case "$typ" in
            ethernet) nmcli connection add type ethernet con-name "$name" ifname "${ifname:-*}" ;;
            bridge)   nmcli connection add type bridge con-name "$name" ifname "${ifname:-br0}" ;;
            bond)     nmcli connection add type bond con-name "$name" ifname "${ifname:-bond0}" ;;
            vlan)
                [ -n "$ifname" ] || { echo "Parent interface is required for VLAN." >&2; exit 1; }
                nmcli connection add type vlan con-name "$name" dev "$ifname" id 10
                ;;
            *) echo "Unsupported service type: $typ" >&2; exit 1 ;;
        esac
        ;;

    service-toggle)
        need_nmcli
        name=${1:?missing name}
        if [ "${2:-up}" = "up" ]; then nmcli connection up id "$name"
        else nmcli connection down id "$name"
        fi
        ;;

    service-delete)
        need_nmcli
        nmcli connection delete id "${1:?missing name}"
        ;;

    vpn-list)
        need_nmcli
        nmcli -t -f NAME,TYPE,ACTIVE,DEVICE,AUTOCONNECT connection show 2>/dev/null | while IFS= read -r line; do
            ac=${line##*:}; rest=${line%:*}
            dev=${rest##*:}; rest=${rest%:*}
            act=${rest##*:}; rest=${rest%:*}
            typ=${rest##*:}; raw=${rest%:*}
            case "$typ" in vpn|wireguard|tun) ;; *) continue ;; esac
            printf 'vpn=%s\t%s\t%s\t%s\t%s\n' "$(unescape_nm "$raw")" "$typ" "$act" "$dev" "$ac"
        done
        ;;

    vpn-details)
        need_nmcli
        name=${1:?missing vpn name}
        nmcli -g connection.id connection show id "$name" >/dev/null 2>&1 || exit 1
        vdata=$(nm_con vpn.data "$name")
        remote=$(printf '%s' "$vdata" | sed -n 's/.*remote[[:space:]]*=[[:space:]]*\([^,]*\).*/\1/p')
        dev=$(active_dev_for_connection "$name")
        ip=""
        if [ -n "$dev" ] && [ "$dev" != "--" ]; then
            ip=$(nmcli -t -f IP4.ADDRESS device show "$dev" 2>/dev/null | head -n 1 | cut -d: -f2- | cut -d/ -f1 || true)
        fi
        cat <<EOF
name=$name
type=$(nm_con connection.type "$name")
service_type=$(nm_con vpn.service-type "$name")
autoconnect=$(nm_con connection.autoconnect "$name")
lastused=$(nm_con connection.timestamp "$name")
remote=$remote
device=$dev
ip=$ip
EOF
        ;;

    vpn-autoconnect)
        need_nmcli
        nmcli connection modify id "${1:?missing vpn name}" connection.autoconnect "${2:-no}"
        ;;

    vpn-delete)
        need_nmcli
        nmcli connection delete id "${1:?missing vpn name}"
        ;;

    bt-info)
        mac=${1:?missing mac}
        command -v bluetoothctl >/dev/null 2>&1 || { printf 'available=0\n'; exit 0; }
        printf 'available=1\n'
        info=$(bluetoothctl info "$mac" 2>/dev/null || true)
        [ -n "$info" ] || exit 0
        extract() { printf '%s\n' "$info" | sed -n "s/^[[:space:]]*$1:[[:space:]]*//p" | head -n 1; }
        cat <<EOF
name=$(extract Name)
alias=$(extract Alias)
icon=$(extract Icon)
trusted=$(extract Trusted)
blocked=$(extract Blocked)
paired=$(extract Paired)
connected=$(extract Connected)
modalias=$(extract Modalias)
EOF
        ;;

    bt-trust)
        mac=${1:?missing mac}
        command -v bluetoothctl >/dev/null 2>&1 || { echo "bluetoothctl is not installed." >&2; exit 127; }
        if [ "${2:-yes}" = "yes" ]; then bluetoothctl trust "$mac"
        else bluetoothctl untrust "$mac"
        fi
        ;;

    *)
        echo "unknown command: $cmd" >&2
        exit 2
        ;;
esac
