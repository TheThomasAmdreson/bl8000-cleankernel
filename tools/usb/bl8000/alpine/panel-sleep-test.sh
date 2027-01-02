#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# BL8000 Alpine 0.16. One explicit console trial. Never part of init.
set +x
set +a
set -eu
umask 077
export PATH=/sbin:/bin:/usr/sbin:/usr/bin LC_ALL=C
unset ENV BASH_ENV CDPATH LD_PRELOAD LD_LIBRARY_PATH TAR_OPTIONS GZIP
refuse() { printf '%s\n' "STOP. $*" >&2; exit 1; }
[ "$#" = 1 ] && [ "$1" = once ] || refuse 'Usage: sh panel-sleep-test.sh once'
ram=/run
diag=/sys/kernel/bl8000_display
touch=/sys/kernel/bl8000_touch/state
backlight=/sys/class/backlight/bl8000
udc=/sys/class/udc/usb0/state
phone=/sbin/phone
[ "$(id -u)" = 0 ] && [ "$(uname -m)" = aarch64 ] || refuse 'Use the phone in the local ACM root console.'
[ "$(uname -r)" = 4.19.191-bl8000-0.16 ] && [ "$("$phone" release)" = 0.16 ] ||
    refuse 'Use the matching Alpine 0.16 image.'
for fd in 0 1 2; do
    [ -t "$fd" ] && [ "$(readlink "/proc/$$/fd/$fd")" = /dev/ttyGS0 ] ||
        refuse 'Use the foreground ACM console. No SSH, piping or redirection.'
done
[ ! -L "$ram" ] && [ "$(stat -c '%u:%a' "$ram")" = 0:755 ] &&
    awk '$2=="/run" { n++; ram=($3=="tmpfs") } END { exit !(n==1 && ram) }' /proc/mounts ||
    refuse 'Expected a private RAM workspace.'
[ "$(cat "$udc")" = configured ] || refuse 'Keep trusted ACM connected.'
[ ! -e "$ram/seatd.sock" ] && [ ! -L "$ram/seatd.sock" ] || refuse 'Stop the graphical session first.'

# Exclude other diagnostics. The phone command protects each individual
# display change. No display or preview lock is held during the dark pause.
checks=$ram/bl8000-check
if [ ! -d "$checks" ]; then mkdir -m 700 "$checks"; fi
[ ! -L "$checks" ] && [ "$(stat -c '%u:%a' "$checks")" = 0:700 ] &&
    [ ! -L "$checks/lock" ] || refuse 'Unexpected diagnostic lock directory.'
exec 9>>"$checks/lock"
flock -n 9 || refuse 'Another diagnostic is active.'
dir=$(mktemp -d "$ram/bl8000-panel.XXXXXX") || refuse 'Cannot create private run directory.'
step=baseline
action=none
snapshot() {
    # Only cached fields. In particular this path also works after a
    # blocked transfer; do not power anything up to collect an error.
    for name in panel_sleep native status native_route dsi_irq gce; do
        printf '%s ' "$name" || return 1
        cat "$diag/$name" || return 1
    done
}

finish() {
    code=$?
    trap - EXIT
    trap '' HUP INT TERM
    set +e
    snapshot >"$dir/final.txt" || code=1
    printf 'step=%s result=%s wake=%s\n' "$step" "$code" "$action" >"$dir/result.txt" || code=1
    if [ "$code" != 0 ]; then
        echo "Stopped during $step. No automatic retry or recovery." >&2
        cat "$dir/final.txt" >&2
        echo 'If blocked or uncertain use the known fallback on the next boot.' >&2
    fi
    # The archive contains only this run. Keep all failure logs in RAM
    # if export fails. Never write to the boot or storage partitions.
    (cd "$dir" && sha256sum ./*.txt >SHA256SUMS && tar -czf result.tgz ./*.txt SHA256SUMS) &&
        archive=$ram/${dir##*/}.tar.gz &&
        [ ! -e "$archive" ] && [ ! -L "$archive" ] &&
        chgrp 2200 "$dir/result.tgz" && chmod 0640 "$dir/result.tgz" &&
        mv "$dir/result.tgz" "$archive" && sha256sum "$archive" &&
        printf 'SFTP: get %s %s\n' "$archive" "${archive##*/}" ||
        { printf 'Export failed. RAM logs in %s\n' "$dir" >&2; code=1; }
    exit "$code"
}
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

read_state() {
    snapshot || return 1
    printf 'touch ' && cat "$touch" || return 1
    printf 'pwm target=%s actual=%s power=%s\n' \
        "$(cat "$backlight/brightness")" "$(cat "$backlight/actual_brightness")" "$(cat "$backlight/bl_power")"
}

# Normalise the increments for this phase to the initial counter values.
# Mismatches, duplicate/malformed keys and activity by a second owner stop
# the test. No token is ever executed as shell input.
checked() {
    awk -v phase="$1" '
      function num(k) {return (k in x) && x[k] ~ /^(0|[1-9][0-9]*)$/ && length(x[k])<=10}
      function match_all(list, expected,    keys,n,j) {
          n=split(list,keys," ")
          for(j=1;j<=n;j++) if(!(keys[j] in x) || ("x" x[keys[j]])!=("x" expected)) bad=1
      }
      {
          if(($1 in seen) || NF<2)bad=1
          seen[$1]=1
          for(i=2;i<=NF;i++){
              if(split($i,item,"=")!=2 || item[2]=="")bad=1
              k=$1 "." item[1]
              if(k in x)bad=1
              x[k]=item[2]
          }
      }
      END {
          if(bad || NR!=8)exit 1
          match_all("panel_sleep.blocked panel_sleep.error panel_sleep.cleanup native.error native.cleanup native.failures native.cancelled native.irq native.buffers status.result status.link status.kms_front status.kms_copies status.kms_error status.preview native_route.error dsi_irq.error dsi_irq.cleanup dsi_irq.owned dsi_irq.active dsi_irq.timeouts dsi_irq.stream_errors gce.error gce.stop_error gce.faults gce.timeouts touch.error touch.blocked touch.pm_hold",0)
          match_all("native.qualified status.first gce.idle touch.running",1)
          match_all("native.profile","native")
          match_all("native.owner native.stage","console")
          match_all("gce.gce dsi_irq.state","off")
          match_all("status.stage","active")
          match_all("native_route.route","checked")
          match_all("native_route.translation","identity")
          match_all("native_route.alpha","lk")
          match_all("touch.pid","78071c05")
          match_all("touch.verified",90624)
          n=split("panel_sleep.submitted panel_sleep.done panel_sleep.sleeps panel_sleep.wakes panel_sleep.pm_sleeps panel_sleep.pm_wakes panel_sleep.pwm_only native.delivered native.shows native.switches native.restores native.created native.freed native.home native.active native_route.slot gce.submits gce.done touch.rejected pwm.target pwm.actual pwm.power", keys," ")
          for(j=1;j<=n;j++) if(!num(keys[j]))bad=1
          if(bad || x["native.home"]!~/^(0|2)$/ || x["native.home"]!=x["native.active"] ||
             x["native.home"]!=x["native_route.slot"] || x["native.delivered"]+0<4 ||
             x["native.restores"]+0<1 || x["native.created"]!=x["native.freed"] ||
             x["gce.submits"]!=x["gce.done"] || x["native.hz"]!~/^(60|90|120)$/ ||
             x["status.panel"]!~/^(LS|DJ)$/ || x["status.panel"]!=x["panel_sleep.panel"] ||
             x["panel_sleep.submitted"]!=x["panel_sleep.done"] ||
             x["pwm.target"]+0<1 || x["pwm.target"]+0>255)exit 1
          sleeps=wakes=advance=active=0
          stage=x["panel_sleep.stage"]
          if(phase=="before"){
              if(stage!="idle" && stage!="disarmed")exit 1
          }else if(phase=="armed"){
              if(stage!="armed")exit 1
              active=1
          }else if(phase=="off"){
              if(stage!="sleep-in" || x["panel_sleep.cmd"]!="10")exit 1
              advance=2
              active=sleeps=1
          }else if(phase=="on" || phase=="after"){
              active=(phase=="on")
              if(stage!=(active?"sleep-out":"disarmed") || (active && x["panel_sleep.cmd"]!="29"))exit 1
              advance=(x["status.panel"]=="DJ"?5:6)
              sleeps=wakes=1
          }else exit 1
          if(phase=="before" || phase=="armed")match_all("touch.contacts touch.pm_lift",0)
          dark=(phase=="off")
          if(phase!="before" && x["panel_sleep.hz"]!=x["native.hz"])exit 1
          if(sleeps)match_all("panel_sleep.payload_verified",1)
          match_all("panel_sleep.mode",active?"manual":"default")
          match_all("panel_sleep.armed",active)
          match_all("panel_sleep.state",dark?"asleep":"awake")
          match_all("pwm.power",dark?4:0)
          match_all("pwm.actual",dark?0:x["pwm.target"])
          match_all("touch.lit",dark?0:1)
          if(bad)exit 1
          print x["status.panel"],x["native.hz"],x["native.home"],x["pwm.target"],
                x["panel_sleep.done"]-advance,x["panel_sleep.sleeps"]-sleeps,
                x["panel_sleep.wakes"]-wakes,x["panel_sleep.pm_sleeps"],x["panel_sleep.pm_wakes"],
                x["panel_sleep.pwm_only"],x["native.shows"],x["native.switches"],
                x["native.restores"],x["native.delivered"],x["native.created"],x["gce.done"],x["touch.rejected"]
      }' "$2"
}

probe() {
    name=$1
    shift
    "$phone" "$@" 9>&- </dev/null >"$dir/$name.txt" 2>&1 || refuse "Cannot complete $name."
}
require_row() {
    awk -v prefix="$2" -v fields="$3" '
        index($0,prefix)==1 {
            rows++
            for(i=1;i<=NF;i++){
                if(split($i,q,"=")!=2 || q[1] in seen)bad=1
                seen[q[1]]=1
                value[$i]=1
            }
        }
        END {
            n=split(fields,f," ")
            for(i=1;i<=n;i++)if(!(f[i] in value))bad=1
            exit !(rows==1 && !bad)
        }' "$dir/$1.txt" || refuse "Unexpected $1 status."
}
observe() {
    read_state >"$dir/$1.txt" || refuse "Cannot capture $1."
    stamp=$(checked "$2" "$dir/$1.txt") || refuse "Cannot confirm $1."
    [ "$stamp" = "$initial" ] || refuse "Counter mismatch at $1."
}
echo "BL8000 panel. One manual sleep and wake. Watch the main screen. RAM logs $dir"
read_state >"$dir/before.txt" || refuse 'Display information unavailable.'
initial=$(checked before "$dir/before.txt") || refuse 'Expected a successful native check, bright console, idle touch and no other owner.'
probe gpu gpu status
require_row gpu state= 'state=off clients=0 cleanup_error=0'
probe wifi wifi status
require_row wifi state= 'state=off grant=0 power=0 parked=0 cleanup=0'
probe md modem status
require_row md lk= 'ready=0 prepared=0 grant=0 fs=0 power=0 cleanup=0'
probe charger charger
require_row charger state= 'thermal_regulation=0 timer_flag=0 vbus_overvoltage=0'
require_row charger device= 'device=sc8541 enabled=0'
if grep -q '^state=fault ' "$dir/charger.txt"; then refuse 'Charger fault.'; fi
probe charge charge
require_row charge lab= 'lab=0 owner=none active=0 blocked=0 busy=0 off_unknown=0 wdt_inhibit=0 sourcing=0 cleanup=0 error=0'
probe limits gpu limits
require_row limits thermal_valid= 'thermal_valid=1 inhibit=0 error=0'
probe initial-heat heat
[ "$(cat "$udc")" = configured ] || refuse 'ACM disconnected before the trial.'
step=arm
probe arm panel-sleep arm
observe armed armed
step=screen-off
probe off-command screen off
observe off off
echo 'Requested Sleep In. The Power key remains usable. A healthy panel will wake in about two seconds.'
step=dark
saved=$(cat "$diag/panel_sleep")
ticks=0
while [ "$ticks" -lt 20 ]; do
    [ "$(cat "$diag/panel_sleep")" = "$saved" ] || break
    sleep 0.1
    ticks=$((ticks+1))
done
read_state >"$dir/prewake.txt" || refuse 'Unreadable state during the dark pause.'
if previous=$(checked off "$dir/prewake.txt") && [ "$previous" = "$initial" ]; then
    step=screen-on
    action=script
    probe on-command screen on
elif previous=$(checked on "$dir/prewake.txt") && [ "$previous" = "$initial" ]; then
    action=operator
else
    refuse 'Panel or owner changed. No automatic wake command.'
fi
step=wake
observe on on
step=disarm
probe disarm panel-sleep disarm
observe after after
step=complete
probe final-heat heat
echo 'Confirmed the command sequence and restored brightness. Check the image, console and a fresh touch on the phone.'
