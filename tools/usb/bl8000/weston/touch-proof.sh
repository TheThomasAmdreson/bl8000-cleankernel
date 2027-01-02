#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Source from a verified private kit. Only aggregate counts leave it.
# Do not include evdev events, paths, finger IDs or raw compositor output.
touch_sample() {
    awk '
        NR==1 {
            for (i=1; i<=NF; ++i) {
                if (split($i,p,"=")!=2 || p[1] in val) bad=1
                val[p[1]]=p[2]
            }
        }
        END {
            if (NR!=1 || bad || val["running"]!="1" || val["step"]!="running" ||
                val["lit"]!="1" || val["contacts"]!="0" || val["blocked"]!="0" ||
                val["error"]!="0") exit 1
            # The optional IRAM backend names its suppressed counter dark.
            if (("dark" in val) == ("suppressed" in val)) exit 1
            if ("dark" in val) val["suppressed"]=val["dark"]
            if (("pm_hold" in val && val["pm_hold"]!="0") ||
                ("pm_pending" in val && val["pm_pending"]!="0") ||
                ("pm_lift" in val && val["pm_lift"]!="0")) exit 1
            n=split("epoch rejected suppressed frames",keys," ")
            for (i=1;i<=n;i++) {
                v=val[keys[i]]
                if (v !~ /^(0|[1-9][0-9]*)$/ || length(v)>10 || v+0>4294967295) exit 1
            }
            print val["epoch"], val["rejected"], val["suppressed"], val["frames"]
        }' /sys/kernel/bl8000_touch/state
}

touch_delta() {
    printf '%s\n%s\n' "$1" "$2" | awk '
        NR==1 { for(i=1;i<=4;++i)b[i]=$i }
        END {
            if (NR!=2 || NF!=4 || $1!=b[1] || $2!=b[2] || $3!=b[3] || $4<b[4])
                exit 1
            printf "%.0f\n",$4-b[4]
        }'
}

touch_client_record() {
    [ -f client.log ] && [ ! -L client.log ] && [ "$(wc -c <client.log)" -le 256 ] || return 1
    awk '
        BEGIN {
            n=split("touch_probe stage down motion up cancel frames peak active drags commits callbacks ack_up",keys," ")
        }
        NR!=1 || NF!=n { bad=1; next }
        {
            for(i=1;i<=n;++i) {
                if(split($i,p,"=")!=2 || p[1]!=keys[i]) bad=1
                v[i]=p[2]
                if(i>2 && (v[i] !~ /^(0|[1-9][0-9]*)$/ || length(v[i])>7 || v[i]+0>1000000)) bad=1
            }
        }
        END {
            if (bad || NR!=1) exit 1
            if(v[1]=="ok") {
                if (v[2]!="complete" || v[3]+0<1 || v[4]+0<1 || v[3]!=v[5] || v[6]+0 ||
                    v[7]+0<1 || v[8]+0<1 || v[8]+0>10 || v[8]+0>v[3]+0 || v[9]+0 ||
                    v[10]+0<1 || v[10]+0>v[3]+0 || v[10]+0>v[4]+0 ||
                    v[12]+0<2 || v[12]+0>v[11]+0 || v[13]!=v[5]) exit 1
            } else if (v[1]!="failed" ||
                v[2] !~ /^(environment|memory|connect|surface|invalid-down|invalid-up|invalid-motion|invalid-frame|cancelled|seat-lost|touch-bind|shell-bind|ambiguous-seat|seat-bind|geometry|closed|first-frame|connection|draw|interrupted|no-input|no-stroke|no-redraw|no-frame|not-lifted|callback|no-seat-touch|capacity)$/)
                exit 1
            for(i=1;i<=n;++i)printf "%s=%s%s",keys[i],v[i],(i==n?"\n":" ")
        }' client.log
}

touch_save() {
    proof=$(mktemp /run/bl8000-touch.XXXXXX) || return 1
    {
        printf 'BL8000 Weston touch v1\nrelease=0.16 profile=%s\n' "$profile" &&
        printf '%s\n%s\n' "$summary" "$overall"
    } > "$proof" || return 1
    chgrp 2200 "$proof" && chmod 0640 "$proof" && sha256sum "$proof" || return 1
    printf 'SFTP: get %s %s\n' "$proof" "${proof##*/}"
}

touch_finish() {
    status=$1
    trap - EXIT
    trap '' INT TERM HUP
    set +e
    summary='touch_probe=failed stage=missing'
    sensor=unavailable
    delta=unknown
    cleanup=0
    client_result=missing
    if [ "$touch_started" = yes ]; then
        if report=$(touch_client_record); then
            summary=$report
            case "$report" in
                'touch_probe=ok '*)
                    if grep -Fqx "$report" session.log &&
                       grep -qx 'TOUCH-SEAT-READY' session.log &&
                       grep -qx 'CLIENT-END' session.log &&
                       grep -qx 'SESSION-CLOSED' session.log; then
                        client_result=ok
                    fi ;;
                *) client_result=failed ;;
            esac
        fi
        if after=$(touch_sample); then
            sensor=changed
            if difference=$(touch_delta "$touch_before" "$after"); then
                delta=$difference
                sensor=quiet
                if [ "$delta" -ge 2 ]; then sensor=stable; fi
            fi
        fi
    fi
    touch_release || cleanup=1
    if [ "$cleanup" != 0 ]; then
        touch_step=cleanup
    elif [ "$touch_step" = complete ]; then
        if [ "$client_result" != ok ]; then
            touch_step=client
        elif [ "$sensor" != stable ]; then
            touch_step=sensor
        elif [ "$touch_kms" != returned ]; then
            touch_step=kms
        elif [ "$status" != 0 ]; then
            touch_step=interrupted
        fi
    fi
    answer=failed
    if [ "$status" = 0 ] && [ "$touch_step" = complete ]; then
        answer=ok
    elif [ "$status" = 0 ]; then
        status=1
    fi
    overall="touch_run=$answer stage=$touch_step sensor=$sensor reports_delta=$delta kms=$touch_kms cleanup=$cleanup"
    printf '%s\n%s\n' "$summary" "$overall"
    if ! touch_save; then
        echo 'Touch receipt was not saved. Keep the aggregate lines above.' >&2
        status=1
    fi
    exit "$status"
}
