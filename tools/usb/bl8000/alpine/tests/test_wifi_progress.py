#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Optional offline parser check for the bench host. No phone or wireless traffic."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
wlan = here.parent / "wlan"
sys.path.insert(0, str(here.parents[4] / "scripts/bl8000"))
import check_report

with tempfile.TemporaryDirectory() as directory:
    prog = Path(directory) / "progress"
    subprocess.run([*shlex.split(os.environ.get("HOSTCC", "cc")), "-std=gnu11", "-O2",
                    "-Wall", "-Wextra", "-Wformat=2", "-Werror", "-I", str(wlan),
                    "-x", "c", str(here / "wifi_progress.c.in"), str(wlan / "progress.c"),
                    "-o", str(prog)], check=True)
    result = subprocess.check_output([str(prog)], text=True)
assert "PRIVATE_TOKEN" not in result
live = ("wlan=off profile=none internet=0 up=0 associated=0 dhcp=0 "
        "address=0 subnet=0 default=0 dns=none error=-110 cleanup=0")
_, p, ms, events = check_report.join_client([live, *result.splitlines()], "wpa2", 17, security=True)
assert p["last"] == "DISCONNECTED" and p["peak"] == "4WAY_HANDSHAKE"
assert events["results"] == 1 and events["assoc_reject"] == 1 and not events["connected"]
assert ms["cleanup"] == 0
print("Wi-Fi station progress and redaction checks passed")


# Isolate this UAPI header from both a newer host nl80211 and unrelated
# kernel internals. Use the normal Linux host types from libc headers.
tree = here.parents[4]
source = (tree / "net/wireless/nl80211.c").read_text()
begin = source.index("static bool nl80211_valid_wpa_versions(")
end = source.index("static int nl80211_authenticate(", begin)
checks = source[begin:end]
assert "nl80211_external_sae_version(" in checks
assert "!nl80211_external_sae_version(rdev, info, settings)" in source
model = (here / "wifi_sae.c.in").read_text().replace("/* VERSION_CHECKS */", checks)
with tempfile.TemporaryDirectory() as directory:
    folder = Path(directory)
    (folder / "linux").mkdir()
    (folder / "linux/nl80211.h").write_bytes((tree / "include/uapi/linux/nl80211.h").read_bytes())
    (folder / "policy.c").write_text(model)
    subprocess.run([*shlex.split(os.environ.get("HOSTCC", "cc")), "-std=gnu11", "-O2",
                    "-Wall", "-Wextra", "-Wformat=2", "-Werror", "-I", directory,
                    str(folder / "policy.c"), "-o", str(folder / "policy")], check=True)
    subprocess.run([str(folder / "policy")], check=True)
print("Wi-Fi external SAE version and ownership checks passed")


# Exercise only the ownership/receipt portion of the exit path. All phone
# operations are stubs. Never source the complete collector on the host.
collector = (here.parent / "phone-check").read_text()
start = collector.index("release_own() {")
end = collector.index('            if [ "$mode" = wifi ] && [ "$wifi_emi" = yes ]; then', start)
finish = collector[start:end]
assert "/sbin/phone" not in finish and "dmesg" not in finish
harness = r'''
set -u
owner=wifi
mode=wifi
dir=$1
join=$2
interrupted=0
stop_owned() { echo "stop"; return 0; }
matches() { return 0; }
probe() {
    echo "$1"
    if [ "$1" = wifi-join ]; then
        cp "$dir/receipt" "$dir/wifi-join.log" || return 1
    fi
}
''' + finish + r'''
            ;;
    esac
    echo "result=$code clean=$clean owner=$owner"
}
(exit "$3")
finish
'''
with tempfile.TemporaryDirectory() as directory:
    dest = Path(directory)
    for mode in ("wpa2", "wpa3"):
        (dest / "wifi-start.log").write_text("state=on attempt=9\n")
        (dest / "wifi-join-before.log").write_text("wlan_join=1 attempt=9 open=0\n")
        for key in ("wifi-client", "wifi-link"):
            (dest / (key + ".log")).write_text("wlan_attempt=9 mode=" + mode + "\n")
        for attempt, rc, result in ((9, 0, 0), (9, 1, 1), (10, 0, 1)):
            (dest / "receipt").write_text(
                f"wlan_join=1 attempt={attempt} open=1 down=1 connect=1 submitted=1 grant=1 "
                "media=1 eapol_rx=1 eapol_tx=1 key=1 external=1 ext_reply=1\n")
            lines = subprocess.check_output(["sh", "-c", harness, "check",
                                             directory, mode, str(rc)], text=True).splitlines()
            assert lines == ["stop", "wifi-final", "wifi-after", "wifi-join",
                             f"result={result} clean=0 owner=none"], lines
print("Wi-Fi collector retains the matching receipt after successful teardown")



# Isolate the iw 6.17 text decoder. No device commands or real network data.
lo = collector.index("profile_decode() {")
hi = collector.index("profile_run() {", lo)
decoder = collector[lo:hi]
assert "/sbin/" not in decoder and "profile_identity" not in decoder
awk_body = decoder.split('awk -v id="$profile_id" ', 1)[1].split("'", 2)[1]
assert "system(" not in awk_body and "getline" not in awk_body


def advertised(name, group, pairs, akm, mfp="", band=2442):
    return (f"BSS 02:00:00:00:00:01(on wlan0)\n\tfreq: {band}\n\tSSID: {name}\n"
            f"\tRSN:\t * Version: 1\n\t\t * Group cipher: {group}\n"
            f"\t\t * Pairwise ciphers: {pairs}\n\t\t * Authentication suites: {akm}\n"
            f"\t\t * Capabilities: 1-PTKSA-RC 1-GTKSA-RC {mfp}\n")


def observed(name, body):
    result = subprocess.run(["awk", "-v", "id=2", awk_body], input=(name+"\n"+body).encode(),
                            capture_output=True, check=True, env={**os.environ, "LC_ALL": "C"})
    assert not result.stderr and b"PRIVATE_TOKEN" not in result.stdout
    return check_report.join_row(result.stdout.decode("ascii").strip(), check_report.PROFILE_FIELDS)


sample = "PRIVATE_TOKEN"
mixed = advertised(sample, "TKIP", "TKIP CCMP", "PSK")
clear = advertised(sample, "CCMP", "CCMP", "PSK", band=5180)
third = advertised(sample, "CCMP", "CCMP", "SAE", "MFP-capable")
assert observed(sample, mixed)["group_tkip"] == 1 and not observed(sample, mixed)["wpa2"]
assert observed(sample, clear)["wpa2"] == 1 and not observed(sample, clear)["wpa3"]
assert observed(sample, third)["wpa3"] == 1
assert not observed(sample, mixed + third)["wpa2"]
assert not observed(sample, clear.replace("PSK", "FT/PSK PSK/SHA-256"))["wpa2"]
assert not observed(sample, third.replace("MFP-capable", "PreAuth"))["wpa3"]
assert not observed(sample, mixed + "\tWPA:\t * Version: 1\n\t\t * Group cipher: CCMP\n")["wpa2"]
assert observed(sample, mixed + clear)["hits"] == 2
assert not observed(sample + ".*", mixed)["hits"]
assert not observed("01", advertised("1", "CCMP", "CCMP", "PSK"))["hits"]
assert observed(" a\\b ", advertised(r"\x20a\x5cb\x20", "CCMP", "CCMP", "PSK"))["hits"] == 1
assert observed(sample, clear + "\tSSID: other\n")["unclear"] == 1
print("Wi-Fi privacy and per-BSS profile checks passed")


def groups11(name, body):
    data = subprocess.check_output(["awk", "-v", "id=2", "-v", "v2=yes", awk_body],
                                   input=(name+"\n"+body).encode(), env={**os.environ, "LC_ALL": "C"})
    assert b"PRIVATE_TOKEN" not in data and data.startswith(b"wifi_profile=2 ")
    return check_report.join_row(data.decode("ascii").strip(), check_report.PROFILE_FIELDS + ["mixed"])

assert groups11(sample, mixed)["mixed"] == 1
assert groups11(sample, clear)["mixed"] == 0
assert groups11(sample, third)["mixed"] == 0
assert groups11(sample, advertised(sample, "TKIP", "TKIP", "PSK") + clear)["mixed"] == 0
assert groups11(sample, mixed.replace("PSK", "FT/PSK"))["mixed"] == 0
