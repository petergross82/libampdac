#!/bin/bash
# Keep pcm.volumio on the ampdac plugin while that output is selected.
# Volumio rewrites /etc/asound.conf on startup and the in-memory hook is
# gone after reboot, so this script is what puts the route back.
set -eu

CONF=/etc/asound.conf
FLAG=/var/lib/ampdac.route
# live-off clears the route flag before Volumio rewrites asound.conf.
# For a moment the JSON still says ampdac, and the path unit would put
# the plugin route back over the kernel card. Sound starts, then stops.
HANDOFF=/var/lib/ampdac.handoff
VCONF=/data/configuration/audio_interface/alsa_controller/config.json
LOCK=/run/ampdac-asound.lock
MODE="${1:-apply}"
RESTART_MPD=0

exec 9>"$LOCK"
flock 9

# The installer's sudo ticket dies on reboot. volumio is in group sudo, and a
# later sudoers.d file can require a password for every command. This name
# sorts last, so NOPASSWD stays the matching rule. Arguments need their own
# line: a bare path does not allow "ampdac-asound sync".
ensure_sudoers() {
    local dest=/etc/sudoers.d/zzzz-ampdac
    local work
    work="$(mktemp)"
    cat > "$work" << 'EOF'
volumio ALL=(ALL) NOPASSWD: /usr/local/sbin/ampdac-patch-mpd
volumio ALL=(ALL) NOPASSWD: /usr/local/sbin/ampdac-unpatch-mpd
volumio ALL=(ALL) NOPASSWD: /usr/local/sbin/ampdac-asound
volumio ALL=(ALL) NOPASSWD: /usr/local/sbin/ampdac-asound *
EOF
    if [ ! -f "$dest" ] || ! cmp -s "$dest" "$work"; then
        cp "$work" "$dest"
    fi
    chown root:root "$dest"
    chmod 440 "$dest"
    rm -f "$work" /etc/sudoers.d/ampdac
}

ensure_sudoers

config_is_ampdac() {
    [ -f "$VCONF" ] || return 1
    # Match a compact one-line config as well as the pretty v-conf file.
    # "ampdac USB DAC" is a different value and must not count.
    grep -qE '"value"[[:space:]]*:[[:space:]]*"ampdac"' "$VCONF"
}

want_route() {
    if [ -f "$VCONF" ]; then
        config_is_ampdac && return 0
        return 1
    fi
    [ -f "$FLAG" ]
}

write_route() {
    local work peppy
    work="$(mktemp)"
    cat > "$work" << 'EOF'
# ampdac-route
# Bit-perfect: no plug, no softvol. Volume stays on the DAC.
pcm.!default {
    type empty
    slave.pcm "volumio"
}

pcm.volumio {
    type empty
    slave.pcm "ampdac"
}
EOF
    # PeppyMeter reads a second MPD output, device "mpd_peppyalsa".
    # Volumio's own asound.conf defines that PCM. This route replaces
    # the whole file, so the meter output has to come along. It is not
    # on the path to the DAC.
    peppy=/data/plugins/user_interface/peppy_screensaver/asound/Peppyalsa.postPeppyalsa.5.conf
    if [ -f "$peppy" ]; then
        printf '\n' >> "$work"
        cat "$peppy" >> "$work"
    fi
    # mktemp is mode 600. Leaving that mode on /etc/asound.conf hides the
    # route from `ampdac show status` and from any player that is not root.
    if [ -f "$CONF" ] && cmp -s "$CONF" "$work"; then
        chmod 644 "$CONF" || true
        rm -f "$work"
        return 1
    fi
    local tmp
    tmp="$(mktemp "${CONF}.XXXXXX")"
    cat "$work" > "$tmp"
    chmod 644 "$tmp"
    mv -f "$tmp" "$CONF"
    chmod 644 "$CONF" || true
    rm -f "$work"
    return 0
}

enable_watch() {
    systemctl enable ampdac-asound.service >/dev/null 2>&1 || true
    systemctl enable --now ampdac-asound.path >/dev/null 2>&1 || true
}

disable_watch() {
    # The boot service stays enabled: it rewrites the sudoers rule after reboot.
    systemctl disable --now ampdac-asound.path >/dev/null 2>&1 || true
}

apply_route() {
    mkdir -p /var/lib
    touch "$FLAG"
    enable_watch
    if write_route; then
        echo changed
        # Restarting mpd while this lock is held deadlocks: the path unit
        # starts this same script, and mpd waits for that start.
        RESTART_MPD=1
        return 0
    fi
    echo unchanged
}

# `ampdac show status` runs as the volumio user. asound.conf, the Volumio
# config and mpd.conf are often root-only, and a bare `sudo cat` asks for a
# password. This mode is covered by the NOPASSWD rule above.
report_status() {
    if [ -f "$CONF" ]; then
        chmod 644 "$CONF" || true
    fi
    if [ -r "$CONF" ]; then
        if grep -q 'ampdac-route' "$CONF" || grep -q 'slave.pcm[[:space:]]*"ampdac"' "$CONF"; then
            echo "route|ampdac|"
        else
            local card
            card="$(awk '
                {
                    p = index($0, "card \"")
                    if (p == 0) next
                    line = substr($0, p + 6)
                    q = index(line, "\"")
                    if (q > 1) print substr(line, 1, q - 1)
                }
            ' "$CONF" | head -1)"
            echo "route|kernel|$card"
        fi
    elif [ -f "$CONF" ]; then
        echo "route|unreadable|"
    else
        echo "route|missing|"
    fi

    if [ -r "$VCONF" ]; then
        local web_name web_id web_card
        web_name="$(json_field outputdevicename)"
        web_id="$(json_field outputdevice)"
        web_card="$(json_field outputdevicecardname)"
        echo "web|$web_name|$web_id|$web_card"
        if [ -z "$web_name$web_id$web_card" ]; then
            local snip
            snip="$(grep -E 'outputdevice' "$VCONF" | head -2 | tr '\n' ' ' | tr '|' '/' | cut -c1-180 || true)"
            echo "websnippet|${snip}"
        fi
    elif [ -f "$VCONF" ]; then
        echo "webstate|unreadable"
    else
        echo "webstate|missing"
    fi

    local mpd=/etc/mpd.conf
    if [ -r "$mpd" ]; then
        local mpd_out
        mpd_out="$(awk '
            function trim(s) {
                gsub(/^[ \t]+|[ \t]+$/, "", s)
                return s
            }
            function quoted(s,    p, rest, q) {
                p = index(s, "\"")
                if (p == 0) return ""
                rest = substr(s, p + 1)
                q = index(rest, "\"")
                if (q == 0) return ""
                return substr(rest, 1, q - 1)
            }
            function field(s, name) {
                t = trim(s)
                return index(t, name) == 1
            }
            {
                t = trim($0)
                if (t == "undefined") broken = 1
            }
            index($0, "audio_output") && index($0, "{") {
                inblk = 1
                name = ""
                device = ""
                enabled = "yes"
                dop = ""
                next
            }
            inblk && trim($0) == "}" {
                printf "mpd|%s|%s|%s|%s\n", name, device, enabled, dop
                inblk = 0
                next
            }
            inblk && (field($0, "name") || field($0, "device") || field($0, "enabled") || field($0, "dop")) {
                t = trim($0)
                val = quoted($0)
                if (index(t, "name") == 1) name = val
                else if (index(t, "device") == 1) device = val
                else if (index(t, "enabled") == 1) enabled = val
                else if (index(t, "dop") == 1) dop = val
                next
            }
            END { if (broken) print "mpdwarn|undefined" }
        ' "$mpd")"
        if [ -n "$mpd_out" ]; then
            printf '%s\n' "$mpd_out"
        else
            local bytes hits
            bytes="$(wc -c < "$mpd" | tr -d ' ')"
            hits="$(grep -c audio_output "$mpd" || true)"
            echo "mpdstate|empty|$bytes|$hits"
        fi
    elif [ -f "$mpd" ]; then
        echo "mpdstate|unreadable"
    else
        echo "mpdstate|missing"
    fi

    # A connected socket means a player opened the DAC. The kernel card
    # disappears at that moment, so /proc/asound no longer says RUNNING.
    local player
    player="$(ss -xHp 2>/dev/null | awk '
        index($0, "/run/ampdac.sock") && index($0, "ESTAB") {
            if (match($0, /\* [0-9]+/)) {
                want[substr($0, RSTART + 2, RLENGTH - 2)] = 1
            }
        }
        { lines[++n] = $0 }
        END {
            for (i = 1; i <= n; i++) {
                line = lines[i]
                if (index(line, "ESTAB") == 0 || index(line, "ampdacd")) continue
                hit = 0
                for (ino in want) {
                    if (index(line, "* " ino " *")) hit = 1
                }
                if (!hit) continue
                name = ""
                pid = ""
                if (match(line, /users:\(\("[^"]+"/)) {
                    name = substr(line, RSTART, RLENGTH)
                    sub(/^users:\(\("/, "", name)
                    sub(/"$/, "", name)
                }
                if (match(line, /pid=[0-9]+/)) {
                    pid = substr(line, RSTART + 4, RLENGTH - 4)
                }
                if (name != "") {
                    printf "%s|%s\n", name, pid
                    exit
                }
            }
        }
    ' || true)"
    if [ -n "$player" ]; then
        echo "client|$player"
    elif [ -r /proc/net/unix ] && awk '$NF == "/run/ampdac.sock" && $6 == "03" { found = 1 } END { exit found ? 0 : 1 }' /proc/net/unix; then
        echo "client|open|"
    fi
}

json_field() {
    local key="$1"
    [ -r "$VCONF" ] || return 0
    # index(), not a regex class: the awk on Volumio does not apply
    # [[:space:]] inside a pattern built from a string, so the old parser
    # returned empty values.
    awk -v key="$key" '
        function qvalue(s,    p, rest, q) {
            p = index(s, "\"value\"")
            if (p == 0) return ""
            rest = substr(s, p + 7)
            p = index(rest, "\"")
            if (p == 0) return ""
            rest = substr(rest, p + 1)
            q = index(rest, "\"")
            if (q <= 1) return ""
            return substr(rest, 1, q - 1)
        }
        BEGIN { want = "\"" key "\""; left = 0 }
        {
            if (index($0, want) && index($0, ":")) {
                v = qvalue($0)
                if (v != "") { print v; exit }
                left = 6
                next
            }
            if (left > 0) {
                left--
                v = qvalue($0)
                if (v != "") { print v; exit }
            }
        }
    ' "$VCONF"
}

reload_alsa_config() {
    # libasound reads conf.d once per process. Touching the master file
    # makes the next snd_pcm_open in this MPD pick up the new slave.
    if [ -e /usr/share/alsa/alsa.conf ]; then
        touch /usr/share/alsa/alsa.conf
    fi
    if [ -e /etc/alsa/alsa.conf ]; then
        touch /etc/alsa/alsa.conf
    fi
}

mpd_alsa_output_id() {
    mpc outputs 2>/dev/null | awk '
        /^Output / {
            id = $2
            gsub(/[^0-9]/, "", id)
            if (index($0, "(alsa)") || index($0, " alsa")) {
                print id
                exit
            }
        }
    '
}

# HDMI, Headphones and Volumio's Dummy card have no USB id. The DAC is
# the card whose usbid file is non-empty. Empty while libampdac holds it.
kernel_usb_card() {
    local id usbid
    for id in $(aplay -l 2>/dev/null | awk '/^card / { n = $2; gsub(":", "", n); print n }'); do
        [ -r "/proc/asound/card${id}/usbid" ] || continue
        usbid="$(tr -d ' \r\n' < "/proc/asound/card${id}/usbid" || true)"
        [ -n "$usbid" ] || continue
        printf '%s\n' "$id"
        return 0
    done
    return 1
}

# True while a switch to the kernel card is in progress and the JSON
# has not caught up. The path unit must leave Volumio's asound.conf alone.
handoff_blocks_route() {
    [ -f "$HANDOFF" ] || return 1
    local now mtime
    now=$(date +%s)
    mtime=$(stat -c %Y "$HANDOFF" 2>/dev/null || echo 0)
    if [ $((now - mtime)) -gt 8 ]; then
        rm -f "$HANDOFF"
        return 1
    fi
    config_is_ampdac
}

kernel_card_visible() {
    kernel_usb_card >/dev/null 2>&1
}

playback_mixer() {
    amixer -c "$1" scontents 2>/dev/null | awk '
        index($0, "Simple mixer control") {
            q1 = index($0, "'\''")
            rest = substr($0, q1 + 1)
            q2 = index(rest, "'\''")
            name = ""
            if (q2 > 1) name = substr(rest, 1, q2 - 1)
            skip = (name ~ /Clock Validity|Tx Source|Internal Validity/)
        }
        name != "" && !skip && index($0, "Playback") && index($0, "%") {
            print name
            exit
        }
    '
}

# The kernel card comes up at the DAC default (KA17 reports 20%, KA13 at
# 0 dB). Volumio then reads that control and shows it. Keep the level the
# user last had on this card and put it back when the control reappears.
# KA13's feature unit and this mixer are one control. The integer in
# HWLEVEL is that level in 1/256 dB, so the transport does not keep a
# second attenuation of its own.
VOL=/var/lib/ampdac.volume
HWLEVEL=/var/lib/ampdac.hwlevel

save_kernel_volume() {
    local card mixer vol
    card="$(kernel_usb_card || true)"
    [ -n "$card" ] || return 0
    mixer="$(playback_mixer "$card" || true)"
    [ -n "$mixer" ] || return 0
    save_ka13_hwlevel "$card" "$mixer" || true
    vol="$(amixer -M get -c "$card" "$mixer" 2>/dev/null | awk -F'[][]' '
        index($0, "Playback") {
            for (i = 1; i <= NF; i++) if ($i ~ /^[0-9]+%$/) {
                gsub("%", "", $i)
                print $i
                exit
            }
        }
    ')"
    case "$vol" in
        ''|*[!0-9]*) return 0 ;;
    esac
    mkdir -p /var/lib
    printf '%s\n' "$vol" > "$VOL"
    chmod 644 "$VOL" || true
}

# KA13 only. The dB shown by amixer is the feature-unit level.
save_ka13_hwlevel() {
    local card="$1" mixer="$2" usbid db level
    usbid="$(tr -d ' \r\n' < "/proc/asound/card${card}/usbid" 2>/dev/null || true)"
    [ "$usbid" = "2972:0062" ] || return 0
    db="$(amixer -c "$card" sget "$mixer" 2>/dev/null | sed -n \
        's/.*\[\(-\{0,1\}[0-9][0-9]*\.[0-9][0-9]*\)dB\].*/\1/p' | head -1)"
    [ -n "$db" ] || return 0
    level="$(awk -v d="$db" 'BEGIN { printf "%d\n", int(d * 256 + (d < 0 ? -0.5 : 0.5)) }')"
    mkdir -p /var/lib
    printf '%s\n' "$level" > "$HWLEVEL"
    chmod 644 "$HWLEVEL" || true
}

# Returns 0 when this card is a KA13 and its level was applied here.
# Other cards return 1 so the percent restore still runs.
restore_ka13_level() {
    local card usbid mixer level max raw
    card="$(kernel_usb_card || true)"
    [ -n "$card" ] || return 1
    usbid="$(tr -d ' \r\n' < "/proc/asound/card${card}/usbid" 2>/dev/null || true)"
    [ "$usbid" = "2972:0062" ] || return 1
    [ -f "$HWLEVEL" ] || return 0
    level="$(tr -cd '0-9-' < "$HWLEVEL")"
    case "$level" in
        ''|'-'|*[!0-9-]*) return 0 ;;
    esac
    mixer="$(playback_mixer "$card" || true)"
    [ -n "$mixer" ] || return 0
    max="$(amixer -c "$card" sget "$mixer" 2>/dev/null | awk '/Limits:/ { print $NF; exit }')"
    case "$max" in
        ''|*[!0-9]*) max=63 ;;
    esac
    raw=$((max + level / 256))
    [ "$raw" -lt 0 ] && raw=0
    [ "$raw" -gt "$max" ] && raw=$max
    # The kernel card comes up unmuted at 0 dB. Mute before the level
    # is written so that moment is not full scale.
    amixer -q -c "$card" set "$mixer" mute >/dev/null 2>&1 || true
    amixer -q -c "$card" set "$mixer" "$raw" >/dev/null 2>&1 || true
    amixer -q -c "$card" set "$mixer" unmute >/dev/null 2>&1 || true
    return 0
}

restore_kernel_volume() {
    local card mixer vol
    if restore_ka13_level; then
        return 0
    fi
    [ -f "$VOL" ] || return 0
    vol="$(tr -cd '0-9' < "$VOL")"
    [ -n "$vol" ] || return 0
    card="$(kernel_usb_card || true)"
    [ -n "$card" ] || return 0
    mixer="$(playback_mixer "$card" || true)"
    [ -n "$mixer" ] || return 0
    amixer -M -q set -c "$card" "$mixer" "${vol}%" >/dev/null 2>&1 || true
    if command -v volumio >/dev/null 2>&1; then
        sudo -u volumio volumio volume "$vol" >/dev/null 2>&1 || true
    fi
}

# MM:SS or H:MM:SS from `mpc status` into whole seconds.
clock_to_seconds() {
    local t="$1" a="" b="" c=""
    [ -n "$t" ] || { echo 0; return; }
    IFS=: read -r a b c <<EOF
$t
EOF
    if [ -n "$c" ]; then
        echo $((10#$a * 3600 + 10#$b * 60 + 10#$c))
    elif [ -n "$b" ]; then
        echo $((10#$a * 60 + 10#$b))
    else
        echo $((10#$a))
    fi
}

# Disabling the only output stops MPD and zeros the elapsed time.
# `seek SONGPOS SECONDS` still works in that stopped state, so the
# following play continues the same queue entry instead of its start.
remember_place() {
    local line song clock
    line="$(mpc status 2>/dev/null | sed -n 's/.*#\([0-9][0-9]*\)\/[0-9][0-9]*[[:space:]]\+\([0-9:][0-9:]*\)\/.*/\1 \2/p' | head -1 || true)"
    song="${line%% *}"
    clock="${line#* }"
    if [ -z "$line" ] || [ -z "$song" ] || [ "$song" = "$clock" ]; then
        PLACE_POS=""
        PLACE_SEC=0
        return
    fi
    PLACE_POS=$((song - 1))
    PLACE_SEC="$(clock_to_seconds "$clock")"
}

restore_place() {
    local reply
    [ -n "${PLACE_POS:-}" ] || return 0
    [ "${PLACE_SEC:-0}" -gt 0 ] || return 0
    exec 8<>/dev/tcp/127.0.0.1/6600 || return 0
    IFS= read -r -t 2 reply <&8 || true
    printf 'seek %s %s\nclose\n' "$PLACE_POS" "$PLACE_SEC" >&8 || true
    while IFS= read -r -t 2 reply <&8; do
        case "$reply" in
            OK*) break ;;
            ACK*) printf '%s\n' "$reply" >&2; break ;;
        esac
    done || true
    exec 8<&- || true
    exec 8>&- || true
}

# Close the open PCM, then open whatever slave is in asound.conf now.
# The flag and the file are already written by the caller. No mpd restart.
reopen_output() {
    local id i
    id="$(mpd_alsa_output_id || true)"
    remember_place
    mpc -q pause >/dev/null 2>&1 || true
    if [ -n "$id" ]; then
        mpc -q disable "$id" >/dev/null 2>&1 || true
    fi
    if ! grep -q 'slave.pcm[[:space:]]*"ampdac"' "$CONF" 2>/dev/null; then
        i=0
        while [ "$i" -lt 40 ]; do
            if kernel_card_visible; then
                restore_kernel_volume || true
                break
            fi
            i=$((i + 1))
            sleep 0.1
        done
    fi
    reload_alsa_config
    if [ -n "$id" ]; then
        i=0
        while [ "$i" -lt 15 ]; do
            if mpc -q enable "$id" >/dev/null 2>&1; then
                break
            fi
            i=$((i + 1))
            sleep 0.1
        done
    fi
    restore_place
    echo reopened
}

PREV=/var/lib/ampdac.previous

remember_args() {
    local id="$1" name="$2" card="$3"
    # HDMI and Headphones stay in aplay while the USB DAC is claimed.
    # Remembering them erases the DAC the output list has to keep showing.
    [ -n "$id" ] || return 0
    [ "$id" = "ampdac" ] && return 0
    [ "$card" = "ampdac" ] && return 0
    printf '%s %s %s\n' "$id" "$name" "$card" | grep -Eiq 'bcm2835|hdmi|headphone|dummy|loopback' && return 0
    case "$id" in
        ''|*[!0-9]*) return 0 ;;
    esac
    [ -n "$(tr -d ' \r\n' < "/proc/asound/card${id}/usbid" 2>/dev/null || true)" ] || return 0
    mkdir -p /var/lib
    printf '%s\t%s\t%s\n' "$id" "$name" "$card" > "$PREV"
    chmod 644 "$PREV" || true
}

remember_from_config() {
    config_is_ampdac && return 0
    local id name card
    id="$(json_field outputdevice)"
    name="$(json_field outputdevicename)"
    card="$(json_field outputdevicecardname)"
    [ -n "$id" ] || return 0
    remember_args "$id" "$name" "$card"
}

case "$MODE" in
    sudoers)
        echo sudoers
        ;;
    report)
        report_status
        ;;
    relax)
        if [ -f "$CONF" ]; then
            chmod 644 "$CONF" || true
        fi
        echo relax
        ;;
    remember)
        remember_args "${2:-}" "${3:-}" "${4:-}"
        echo remember
        ;;
    off)
        rm -f "$FLAG"
        disable_watch
        echo off
        ;;
    live-off)
        rm -f "$FLAG"
        mkdir -p /var/lib
        touch "$HANDOFF"
        echo off
        ;;
    remember-volume)
        save_kernel_volume
        echo remember-volume
        ;;
    apply-hwlevel)
        dev="${2:-}"
        case "$dev" in
            controlC*)
                n="${dev#controlC}"
                id="$(tr -d ' \r\n' < "/proc/asound/card${n}/usbid" 2>/dev/null || true)"
                [ "$id" = "2972:0062" ] || { echo apply-hwlevel; exit 0; }
                ;;
        esac
        restore_ka13_level || true
        echo apply-hwlevel
        ;;
    live-on)
        # remember-volume already stored the mixer. Reading it again here
        # happens after Volumio has written 0 dB into the same control.
        mkdir -p /var/lib
        rm -f "$HANDOFF"
        touch "$FLAG"
        if write_route; then
            echo changed
        else
            echo unchanged
        fi
        ;;
    reopen)
        reopen_output
        ;;
    on|sync)
        if [ "$MODE" != "on" ] && handoff_blocks_route; then
            echo idle
        elif want_route || [ "$MODE" = "on" ]; then
            apply_route
        elif [ -f "$FLAG" ]; then
            rm -f "$FLAG"
            disable_watch
            echo off
        else
            remember_from_config
            echo idle
        fi
        ;;
    apply)
        if handoff_blocks_route; then
            echo idle
            exit 0
        fi
        rm -f "$HANDOFF"
        if want_route || [ -f "$FLAG" ]; then
            if [ -f "$VCONF" ] && ! config_is_ampdac; then
                rm -f "$FLAG"
                remember_from_config
                echo idle
                exit 0
            fi
            apply_route
        else
            remember_from_config
            echo idle
        fi
        ;;
    *)
        echo "ampdac-asound: неизвестный режим $MODE" >&2
        exit 1
        ;;
esac
exec 9>&-
if [ "$RESTART_MPD" = 1 ]; then
    systemctl restart mpd >/dev/null 2>&1 || true
fi
exit 0
