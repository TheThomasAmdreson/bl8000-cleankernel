#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Source in the verified RAM kit. All comparisons use two snapshots of
# the same boot. Never accept just the application exit status or GL name.
gl_fields() {
    printf '%s\n' "$1" | awk -v start="$2" -v must="$3" -v keys="${4:-}" '
        index($0,start)==1 {
            if (++seen!=1 || length($0)>4096) bad=1
            for(i=1;i<=NF;i++) {
                if(split($i,p,"=")!=2 || (p[1] in a)) bad=1
                a[p[1]]=p[2]
                ok[$i]=1
            }
        }
        END {
            n=split(must,w," ")
            for(i=1;i<=n;i++) if(!(w[i] in ok)) bad=1
            n=split(keys,k," ")
            for(i=1;i<=n;i++) {
                v=a[k[i]]
                if(length(v)>15 || v!~/^(0|-?[1-9][0-9]*)$/)bad=1
                row=row (i>1?" ":"") k[i] "=" v
            }
            if(bad || seen!=1)exit 1
            if(n)print row
        }'
}
gl_prior() {
    # phone-check puts run directories on the root-only tmpfs. Read
    # only the benchmark proof and status. No network or other payload.
    prime=0
    for trial in "$logs"/run.??????; do
        [ -d "$trial" ] && [ ! -L "$trial" ] || continue
        grep -q '^kernel=4\.19\.191-bl8000-0\.16 mode=gpu-prime ' "$trial/steps.log" || continue
        grep -q '^last=gpu-running result=0 cleanup_failed=0 signal=0 uptime_s=' "$trial/steps.log" || return 1
        text=$(cat "$trial/gpu-prime.log") || return 1
        gl_fields "$text" gpu_prime= 'gpu_prime=ok stage=verified result=0 renderer=jm-fragment imported=1 planned=93 submitted=93 completed=93 event=1 pending=0 fence=1 guards=1 detached=1 pixels=1 cleanup=0' || return 1
        gl_fields "$text" native_test= 'native_test=ok kind=mali stage=console result=0 done=1 expected=1 copies=0 release=0 cleanup=0' || return 1
        prime=$((prime+1))
    done
    [ "$prime" -ge 1 ]
}
gl_guard() {
    [ "$(cat /sys/class/udc/usb0/state)" = configured ] || return 1
    [ "$(cat /sys/class/backlight/bl8000/bl_power)" = 0 ] || return 1
    level=$(cat /sys/class/backlight/bl8000/actual_brightness) || return 1
    case "$level" in ''|*[!0-9]*|0*) return 1 ;; esac
    [ "$level" -le 255 ] || return 1
    text=$(phone wifi status) || return 1
    gl_fields "$text" state= 'state=off grant=0 power=0 parked=0 cleanup=0' || return 1
    text=$(phone modem status) || return 1
    gl_fields "$text" lk= 'ready=0 prepared=0 grant=0 fs=0 power=0 cleanup=0' || return 1
    text=$(phone charger) || return 1
    gl_fields "$text" device= 'device=sc8541 enabled=0' || return 1
    gl_fields "$text" state= 'thermal_regulation=0 vbus_overvoltage=0 timer_flag=0' || return 1
    text=$(phone charge) || return 1
    power=$(gl_fields "$text" lab= 'lab=0 owner=none attach=1 online=1 detected=1 active=0 blocked=0 busy=0 off_unknown=0 wdt_inhibit=0 sourcing=0 cleanup=0 error=0 pps=0' 'source generation') || return 1
    case "$power" in 'source=1 generation='[1-9]*|'source=2 generation='[1-9]*) ;; *) return 1 ;; esac
    if [ -z "$supply" ]; then supply="$level $power"; fi
    [ "$supply" = "$level $power" ] || return 1
    text=$(phone gpu limits) || return 1
    thermal=$(gl_fields "$text" thermal_valid= 'thermal_valid=1 inhibit=0 error=0' 'gpu_mc hottest_mc') || return 1
    printf 'supply brightness=%s %s %s\n' "$level" "$power" "$thermal" >>"$ticket" || return 1
    text=$(cat "$d/panel_sleep") || return 1
    gl_fields "$text" mode= 'mode=default state=awake armed=0 blocked=0 error=0 cleanup=0' || return 1
    text=$(cat "$d/gce") || return 1
    gl_fields "$text" gce= 'gce=off idle=1 error=0 stop_error=0 faults=0 timeouts=0' || return 1
    text=$(cat "$d/dsi_irq") || return 1
    gl_fields "$text" source= 'source=dsi0-frame state=off owned=0 active=0 error=0 cleanup=0 timeouts=0 stream_errors=0'
}
gl_sample() {
    text=$(cat "$d/native") || return 1
    counts=$(gl_fields "$text" profile= 'profile=native stage=console qualified=1 owner=console error=0 cleanup=0 irq=0 buffers=0 failures=0 cancelled=0' 'hz home active shows switches restores delivered vblanks receipt created freed exports attaches detaches maps unmaps fences cpu_reads') || return 1
    text=$(cat "$d/gbm") || return 1
    stats=$(gl_fields "$text" abi= 'abi=1 faults=0' 'armed jobs raster sealed accepted') || return 1
    printf '%s %s\n' "$counts" "$stats" | awk '
        {
            for(i=1;i<=NF;i++) {
                split($i,p,"=")
                if (p[2]!~/^[0-9]+$/ || p[1] in m)exit 1
                m[p[1]]=p[2]+0
            }
            if(NF!=23 || (m["hz"]!=60 && m["hz"]!=90 && m["hz"]!=120) ||
               m["active"]!=m["home"] || (m["home"]!=0 && m["home"]!=2) ||
               m["created"]!=m["freed"] || m["delivered"]<5 || m["restores"]<2 ||
               m["exports"]!=m["attaches"] || m["attaches"]!=m["detaches"] ||
               m["maps"]!=m["unmaps"] || m["fences"]<1 || m["cpu_reads"]<2 ||
               m["jobs"]<m["raster"] || m["raster"]!=m["sealed"] ||
               m["sealed"]<m["accepted"])exit 1
            print
        }'
}
gl_delta() {
    printf '%s\n%s\n' "$1" "$2" | awk -v mode="$3" '
        {
            for(i=1;i<=NF;i++) {
                if (split($i,p,"=")!=2 || p[1] in seen || p[2]!~/^[0-9]+$/) exit 1
                seen[p[1]]=1
                if (NR==1) b[p[1]]=p[2]+0
                else {
                    if(!(p[1] in b) || p[2]+0<b[p[1]]) exit 1
                    d[p[1]]=p[2]-b[p[1]]
                }
            }
            for(k in seen)delete seen[k]
            if(NF!=23)exit 1
            if(NR==2){
                f=d["shows"]; r=d["restores"]; v=d["delivered"]
                if(d["home"] || d["hz"] || d["cpu_reads"] || d["armed"]!=2 ||
                   d["created"]!=2 || d["exports"]!=2 || d["attaches"]!=2 ||
                   d["jobs"]!=d["maps"] || d["jobs"]<d["raster"] ||
                   d["raster"]!=d["sealed"] || d["fences"]!=d["sealed"] ||
                   d["sealed"]<d["accepted"] || d["accepted"]<2 ||
                   d["accepted"]>f || r!=1 || d["switches"]<d["accepted"]+r ||
                   d["switches"]>f+r || v<1 || v>f ||
                   d["vblanks"]<2*(f+r) || d["receipt"]<2*(f+r))exit 1
                # A compositor can repeat an already visible buffer. Repeats
                # are not new producer frames. The probe has no repeats.
                if(mode=="probe" && (f!=5 || v!=4 || d["accepted"]!=5 ||
                    d["switches"]!=6 || d["sealed"]!=5))exit 1
                if(mode=="weston" && (d["accepted"]<8 || v<7))exit 1
                if(mode!="weston" && mode!="probe")exit 1
                print "frames=" d["accepted"] " confirmations=" f " flips=" v " jobs=" d["jobs"] " published=" d["sealed"] " vblanks=" d["vblanks"]
            }
        }
        END { if(NR!=2)exit 1 }'
}
gl_receipt() {
    # One real JM context with no failed jobs. Match publications to
    # the kernel independently of the compositor and of its log wording.
    awk -v sealed="$1" '
        /^bl8000_gl=ready model=G68 abi=11\.38 cores=4 backend=jm$/ { ready++ }
        /bl8000_gl=failed|egl_probe=failed/ { bad=1 }
        /^bl8000_gl=closed jobs=[0-9]+ fragment=[0-9]+ published=[0-9]+ bytes=0 failed=0$/ {
            closed++
            split($2,j,"=");split($3,f,"=");split($4,p,"=")
            if(j[2]+0<f[2]+0 || f[2]+0<p[2]+0 || p[2]+0!=sealed+0)bad=1
        }
        END{exit (bad || ready!=1 || closed!=1)}' session.log || return 1
    if [ "$mode" = probe ]; then
        grep -Eq '^egl_identity=ok egl=1\.[0-9]+ renderer=Mali-G68 backend=Panfrost api=GLES$' session.log &&
        grep -Eq '^egl_probe=ok stage=console pixels=1024 shown=5 flips=4 sequence=[1-9][0-9]* cleanup=0$' session.log
    else
        grep -qx 'gl_session=closed result=0 forced=0' session.log &&
        grep -qx gl_desktop=done session.log && grep -qx 'gl_client=complete commits=8 callbacks=8' session.log &&
        grep -Fq 'Using GL renderer' weston.log &&
        grep -Eq 'GL renderer: Mali-G68 \(Panfrost\)$' weston.log &&
        grep -Eq 'GL version: OpenGL ES [23]\.[0-9] .*Mesa 24\.3\.4' weston.log &&
        ! grep -Eiq 'softpipe|llvmpipe|pixman renderer|page flip failed|set mode failed|apply state for output|clearing repaint status|failed to (create|bind|import|make)|shader compilation failed|fatal:' weston.log
    fi
}
