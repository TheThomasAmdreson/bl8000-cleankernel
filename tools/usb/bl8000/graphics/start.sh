#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# One foreground session. Power only the GPU actually acquired here.
set +a
set +x
set -eu
umask 077
export PATH=/sbin:/bin:/usr/sbin:/usr/bin LC_ALL=C
unset ENV BASH_ENV CDPATH LD_PRELOAD LD_LIBRARY_PATH
die() { printf 'BL8000 GL: %s\n' "$*" >&2; exit 1; }
[ "$#" = 1 ] || die 'Usage: sh start.sh inspect|probe|weston'
mode=$1
case "$mode" in inspect|probe|weston) ;; *) die 'Unknown operation.' ;; esac
[ "$(id -u)" = 0 ] && [ "$(uname -rm)" = '4.19.191-bl8000-0.16 aarch64' ] &&
    [ "$(/sbin/phone release)" = 0.16 ] || die 'Use the 0.16 NCM USB2 native image.'
g=/run/bl8000-gl-0161
w=/run/bl8000-west
logs=/run/bl8000-check
d=/sys/kernel/bl8000_display
state=$d/status
[ ! -L /run ] && [ "$(stat -c '%u:%a' /run)" = 0:755 ] &&
    awk '$2=="/run" {n++;ram=($3=="tmpfs")} END {exit !(n==1 && ram)}' /proc/mounts ||
    die 'Expected the lab RAM filesystem.'
for dir in "$g" "$w" "$logs"; do
    [ -d "$dir" ] && [ ! -L "$dir" ] && [ "$(stat -c '%u:%a' "$dir")" = 0:700 ] ||
        die 'Expected both private RAM kits and an earlier phone-check.'
done
[ -d /run/bl8000 ] && [ ! -L /run/bl8000 ] || die 'Missing lock directory.'
exec 9>"$logs/lock" 8>/run/bl8000/trial.lock 7>/run/bl8000/preview.lock
flock -n 9 && flock -s -n 8 && flock -n 7 || die 'Another check, preview or cable trial is active.'
[ ! -e /run/seatd.sock ] && [ ! -L /run/seatd.sock ] || die 'Close any running compositor first.'
[ -c /dev/dri/card0 ] && [ -c /dev/fb0 ] &&
    [ "$(cat /sys/class/graphics/fb0/name)" = bl8000-lk ] &&
    [ "$(cat /sys/class/drm/card0-DSI-1/status)" = connected ] || die 'Main display not ready.'
cd "$w"
sha256sum -c FILES.sha256 >/dev/null || die 'Weston runtime verification failed.'
[ "$(sha256sum FILES.sha256 | cut -d" " -f1)" = "24897b40438a7966a4999aa44547ca423ae779aba65b96fcf94fda8555750b93" ] ||
    die 'Different Weston release.'
. ./receipt.sh
cd "$g"
sha256sum -c FILES.sha256 >/dev/null || die 'GL runtime verification failed.'
. ./gl-check.sh
proof=$logs/gl-0161-probe.ok
guard=$logs/gl-busy
[ ! -e "$guard" ] && [ ! -L "$guard" ] || die 'A previous GL session is marked busy. Keep reports. Use a clean boot of the same 0.16 image.'
ticket=$(mktemp /run/bl8000-gl.XXXXXX) || die 'No space in RAM.'
stage=baseline
guard_step=none
supply=
owned=no
started=no
signal=0
release=not-started
note() { printf '%s\n' "$*" >>"$ticket"; }
off() {
    text=$(phone gpu status) || return 1
    gl_fields "$text" state= 'state=off clients=0 khz=0 cleanup_error=0 error=0' || return 1
    case " $text " in
        *' rail_return=none '*|*' rail_return=restored '*) return 0 ;;
        *) return 1 ;;
    esac
}
armed() {
    gl_fields "$1" state= 'state=armed mode=min clients=0 khz=385000 ceiling_khz=385000 error=0 cleanup_error=0 power_step=ready'
}
power_down() {
    [ "$owned" = yes ] || return 1
    owned=no
    release=unconfirmed
    stopped=
    if ! stopped=$(phone gpu stop); then
        gl_gpu_record stop "$stopped" || :
        return 1
    fi
    gl_gpu_record stop "$stopped" || return 1
    gl_fields "$stopped" state= 'state=off clients=0 khz=0 cleanup_error=0 error=0' || return 1
    off || return 1
    gl_gpu_record off "$text" || return 1
    # If the paired rails were changed at start, verify their return.
    case " ${state_line:-} " in
        *' rail_return=pending '*)
            gl_fields "$stopped" state= 'rail_return=restored' &&
                gl_fields "$text" state= 'rail_return=restored' || return 1 ;;
    esac
    release=confirmed
}
finish() {
    rc=$?
    trap - EXIT
    trap '' HUP INT TERM
    set +e
    if [ "$owned" = yes ]; then power_down || rc=1; fi
    if [ "$signal" != 0 ]; then rc=1; fi
    if [ "$started" = yes ]; then
        if [ -f session.log ]; then
            gl_jm_records >>"$ticket" || rc=1
            # Copy only fixed evidence. Never export the seat or raw logs.
            grep -E '^(bl8000_gl=(ready model=G68 abi=11\.38 cores=4 backend=jm|failed step=[a-z-]+ rc=-?[0-9]+( submitted=[0-9]+)?|closed jobs=[0-9]+ fragment=[0-9]+ published=[0-9]+ bytes=[0-9]+ failed=[01])|egl_identity=ok egl=[0-9.]+ renderer=Mali-G68 backend=Panfrost api=GLES|egl_stage=[a-z0-9-]{1,32}|egl_probe=(ok|failed) stage=[a-z]+ pixels=[0-9]+ shown=[0-9]+ flips=[0-9]+ sequence=[0-9]+ cleanup=[01]|gl_desktop=(started|done)|gl_client=complete commits=8 callbacks=8|gl_session=closed result=[0-9]+ forced=[01])$' session.log >>"$ticket"
        fi
        if [ "$mode" = weston ] && [ -f weston.log ]; then
            if grep -Eq 'GL renderer: Mali-G68 \(Panfrost\)$' weston.log; then note 'weston_renderer=Mali-G68'; fi
            if grep -Fq 'Using GL renderer' weston.log; then note 'weston_gl=1'; fi
            if grep -Fq 'Disabling render GPU timeline and explicit synchronization' weston.log; then note 'weston_explicit_sync=disabled'; fi
        fi
        gl_irq_record after || rc=1
    fi
    if [ "$rc" != 0 ]; then
        case "$stage" in guards|console) note "guard=$guard_step" ;; esac
        grep -E '^jm_init=failed ' "$ticket" >&2 || :
        snap=$(gl_sample) && note "stopped $snap"
        echo "STOP at $stage. Do not repeat an active failure. Save phone display and phone gpu status." >&2
    fi
    if [ "$rc" = 0 ] && [ "$release" = confirmed ]; then
        if [ "$mode" = inspect ]; then
            # A monitor-only session never qualifies Weston.
            rmdir "$guard" || rc=1
        else
            printf '%s\n' "$after" >"$guard/next" && mv "$guard/next" "$proof" && rmdir "$guard" || rc=1
        fi
    else
        rc=1
    fi
    note "result=$rc stage=$stage gpu_release=$release signal=$signal" || exit 1
    file=$ticket.txt
    [ ! -e "$file" ] && [ ! -L "$file" ] && chgrp 2200 "$ticket" &&
        chmod 0640 "$ticket" && mv "$ticket" "$file" || exit 1
    sha256sum "$file" || exit 1
    printf 'SFTP: get %s %s\n' "$file" "${file##*/}"
    if [ "$rc" = 0 ]; then
        printf 'BL8000 GL %s OK. %s. Console returned and GPU off.\n' "$mode" "$delta"
    fi
    exit "$rc"
}
trap finish EXIT
trap 'signal=129' HUP
trap 'signal=130' INT
trap 'signal=143' TERM
note "format=BL8000-GL-2 version=0.16 kit=0.16.1 mode=$mode"
gl_prior || die 'Complete phone-check gpu-prime first. Resolve any earlier failure.'
note "prime_runs=$prime"
kms_read_profile && [ "$profile" = native ] && kms_before=$(kms_record) || die 'KMS not qualified.'
before=$(gl_sample) || die 'Check the returned console and PRIME counters.'
note "before $before"
if [ "$mode" = weston ]; then
    [ -f "$proof" ] && [ ! -L "$proof" ] && [ "$(cat "$proof")" = "$before" ] ||
        die 'Run the GL probe successfully first, with no intervening display tests.'
fi
stage=guards
guard_step=gpu
off && gl_gpu_record before "$text" && gl_guard && gl_irq_record before ||
    die 'Check GPU, panel, cable, power, other drivers and temperatures.'
[ "$signal" = 0 ] || exit 1
mkdir -m 700 "$guard" || die 'Cannot record session state.'
stage=start
release=unconfirmed
if state_line=$(phone gpu start); then
    owned=yes
else
    gl_gpu_record start "$state_line" || :
    die 'GPU start was not acknowledged. Save status before any further action.'
fi
gl_gpu_record start "$state_line" && armed "$state_line" && [ "$signal" = 0 ] || die 'GPU state changed. No rendering.'
note 'gpu_start=confirmed khz=385000'
stage=$mode
: >session.log
: >weston.log
started=yes
rc=0
env -i PATH="$PATH" HOME=/root TERM=vt100 BL_GL_SESSION=verified \
    /usr/bin/timeout -k 9 30 /bin/sh "$g/run-gl.sh" "$mode" \
    7>&- 8>&- 9>&- </dev/null >session.log 2>&1 || rc=$?
note "worker=$rc"
text=$(phone gpu status) || die 'Cannot read GPU status after worker.'
gl_gpu_record worker "$text" || die 'Incomplete GPU status after worker.'
[ "$rc" = 0 ] && [ "$signal" = 0 ] || die 'GL worker stopped.'
stage=release
armed "$text" || die 'GPU still has a client or did not finish normally.'
power_down || die 'GPU release not confirmed.'
stage=console
guard_step=kms
if [ "$mode" = inspect ]; then
    current=$(kms_record) && [ "$current" = "$kms_before" ] || die 'Unexpected DRM change during inspection.'
else
    kms_returned || die 'Console return not confirmed.'
fi
gl_guard || die 'Display, cable or power state changed.'
after=$(gl_sample) || die 'Unexpected post-run counters.'
note "after $after"
stage=evidence
gl_jm_verified || die 'Incomplete or inconsistent JM receipt.'
if [ "$mode" = inspect ]; then
    [ "$before" = "$after" ] || die 'Monitor changed frame or GPU counters.'
    delta='jobs=0 frames=0'
    note 'monitor=verified jobs=0 frames=0'
else
    delta=$(gl_delta "$before" "$after" "$mode") || die 'Presentation could not be correlated with JM jobs.'
    note "delta $delta"
    published=${delta#* published=}
    gl_receipt "${published%% *}" || die 'Renderer or end-of-session proof missing.'
fi
[ "$signal" = 0 ] || exit 1
stage=complete
