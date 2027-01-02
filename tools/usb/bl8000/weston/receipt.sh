#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Sourced from a verified, private RAM kit. The caller sets state to the
# framebuffer status attribute. Reading counters does not qualify hardware.
kms_state=/sys/kernel/bl8000_display/native
kms_read_profile() {
    kms_start=$(cat "$kms_state") || return 1
    case "$kms_start" in
        'profile=lk irq=0') profile=lk ;;
        'profile=native '*)
            profile=native
            case "$kms_start" in
                *' error=0 cleanup=0 qualified=1 owner=console '*' irq=0 '*' buffers=0 '*) ;;
                *) return 1 ;;
            esac ;;
        *) return 1 ;;
    esac
}
kms_record() {
    kms_sample=$(cat "$kms_state") || return 1
    kms_fb=$(cat "$state") || return 1
    printf '%s\n%s\n' "$kms_sample" "$kms_fb" | awk -v profile="$profile" '
        function num(k) { return (k in m) && m[k] ~ /^(0|[1-9][0-9]*)$/ }
        {
            for (i=1; i<=NF; ++i) {
                split($i,v,"=")
                if (v[1] in m) bad=1
                m[v[1]]=v[2]
            }
            if (NR==1) {
                if (m["profile"]!=profile || m["irq"]!="0") bad=1
                if (profile=="native") {
                    n=split("home active shows switches restores delivered vblanks receipt created freed maps unmaps failures cancelled buffers error cleanup qualified", keys, " ")
                    for (i=1; i<=n; ++i) if (!num(keys[i])) bad=1
                    if (m["stage"]!="console" || m["owner"]!="console" ||
                        m["error"]+0 || m["cleanup"]+0 || m["qualified"]!=1 ||
                        m["failures"]+0 || m["cancelled"]+0 || m["buffers"]+0 ||
                        m["created"]!=m["freed"] || m["maps"]!=m["unmaps"] ||
                        m["active"]!=m["home"] || (m["home"]!=0 && m["home"]!=2) ||
                        m["delivered"]+0<4 || m["restores"]+0<1) bad=1
                    stats=m["home"]" "m["shows"]" "m["switches"]" "m["restores"]" "m["delivered"]" "m["vblanks"]" "m["receipt"]
                }
                for (k in m) delete m[k]
            }
        }
        END {
            if (bad || NR!=2 || !num("kms_copies") || m["kms_front"]!="0" ||
                m["kms_error"]!="0" || m["preview"]!="0" ||
                m["stage"]!="active" || m["link"]!="0" || m["result"]!="0") exit 1
            if (profile=="native") {
                if (m["kms_copies"]!="0") exit 1
                print stats
            } else print m["kms_copies"]
        }'
}
kms_returned() {
    kms_end=$(kms_record) || return 1
    printf '%s\n%s\n' "$kms_before" "$kms_end" | awk -v profile="$profile" '
        NR==1 { for (i=1;i<=NF;++i) b[i]=$i; n=NF }
        END {
            if (NR!=2 || NF!=n) exit 1
            if (profile=="lk") exit !(n==1 && $1>b[1])
            # home, shows, switches, restores, delivered, IRQ, receipt
            frames=$2-b[2]
            returns=$4-b[4]
            events=$5-b[5]
            floor=2*(frames+returns)
            exit !(n==7 && $1==b[1] && frames>=2 && $3-b[3]>=3 &&
                   returns>=1 && events>=1 && events<=frames &&
                   $6-b[6]>=floor && $7-b[7]>=floor)
        }'
}
