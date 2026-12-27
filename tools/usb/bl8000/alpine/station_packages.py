# SPDX-License-Identifier: GPL-2.0-only
"""Pinned Alpine 3.24 aarch64 station files. No APK hooks or network."""
import hashlib
import io
import stat
import tarfile

HOOK = "lib/bl8000/wlan-lease"
TARGET = b"/sbin/phone"

# Complete APK hashes pinned after authenticating the signed aarch64 index,
# each signed control stream and its datahash. Only selected files are used.
APKS = {
    "dbus-libs-1.16.6-r0.apk":
        "d6d4b19b38f04f0f64be8fc8cf6c73e319063f2e7d47e243a877faf5105fcf29",
    "iw-6.17-r0.apk":
        "21664411ffc3d612a8b467bea9b9c2d4cf15588dc1c4b16950d0f42b392d2c9e",
    "libnl3-3.11.0-r0.apk":
        "b32d23e45bde6d77989362ce4ca2989ea0f85e319eca10b9d5d73cf5b65a5460",
    "pcsc-lite-libs-2.4.0-r4.apk":
        "c83dc3ba5a15ae9e3bfe3f50d6322ffab7949863376f5d88ae6773a6884ec8df",
    "wireless-regdb-2025.10.07-r0.apk":
        "630695a73d08fde54c1a0ea40d160a37cc50746977885a882ddd062e09161e1d",
    "wpa_supplicant-2.11-r4.apk":
        "efaaf2cf6a5e02f83f7e803de605e075b1a6411b97d6b3dedc0bbc3a80f2008b",
}

# Target -> APK, regular member name, mode, extracted bytes SHA-256
FILES = {
    "lib/firmware/regulatory.db": (
        "wireless-regdb-2025.10.07-r0.apk", "lib/firmware/regulatory.db", 0o644,
        "5560f4f0fdac7d1bb2adf8d4d083f39e3bee5ba55192feadadc091df55a813eb"),
    "lib/firmware/regulatory.db.p7s": (
        "wireless-regdb-2025.10.07-r0.apk", "lib/firmware/regulatory.db.p7s", 0o644,
        "5dd27969661bed1e021ce435f535a53f201705bda14c2dba0db6353d1cdc6fff"),
    "sbin/wpa_cli": (
        "wpa_supplicant-2.11-r4.apk", "sbin/wpa_cli", 0o755,
        "86e4b710c05539699cae721aeb1bfaaa01a2c07431a08fb57f5909194426d8d8"),
    "sbin/wpa_supplicant": (
        "wpa_supplicant-2.11-r4.apk", "sbin/wpa_supplicant", 0o755,
        "865c587f8f4b7d18fda458723212b76e1cc022906c14707a58fe1955a1479029"),
    "usr/lib/libdbus-1.so.3": (
        "dbus-libs-1.16.6-r0.apk", "usr/lib/libdbus-1.so.3.38.5", 0o755,
        "59a40a31b02567e22b04679a953726a07c597b1941ad3de0578d00af1b7c7f0d"),
    "usr/lib/libnl-3.so.200": (
        "libnl3-3.11.0-r0.apk", "usr/lib/libnl-3.so.200.26.0", 0o755,
        "b944f063786e6536b6afa5d6f167128edcb1caa9479ac6449d19682dcc1d8310"),
    "usr/lib/libnl-genl-3.so.200": (
        "libnl3-3.11.0-r0.apk", "usr/lib/libnl-genl-3.so.200.26.0", 0o755,
        "187df9a79d411a5a08fbc65d432e24819863a56104e3154dc706b9ec27b121ba"),
    "usr/lib/libpcsclite.so.1": (
        "pcsc-lite-libs-2.4.0-r4.apk", "usr/lib/libpcsclite.so.1", 0o755,
        "a3f9fcb44da96017f83210b54fa6043c943de40c0bc63e2560fa4ececd8932d0"),
    "usr/lib/libpcsclite_real.so.1": (
        "pcsc-lite-libs-2.4.0-r4.apk", "usr/lib/libpcsclite_real.so.1", 0o755,
        "269d77067b32824c532007de8869b7f120ad8a0a8fe0c0b745445f6cc5eb20ff"),
    "usr/sbin/iw": (
        "iw-6.17-r0.apk", "usr/sbin/iw", 0o755,
        "7c4acd49986de597d2318fdbb22444bf116999ee4d14b6a518e7d2e21f490256"),
}


# Present in the fixed Alpine 3.24.3 donor. Do not silently upgrade
# libraries used by SSH or change the existing BusyBox installation.
BASE = {
    "bin/busybox": "97d52efa149563c8d886e3670e2496d4140d3c54138017afd3a105e0397fae2e",
    "usr/lib/libcrypto.so.3": "699d362147ff3d99d23aa84bdb353a86cc5cdc56a6bf3e1fafea7a9304f37b3e",
    "usr/lib/libssl.so.3": "74d73f8a6ded282a7e5c305b92772815b2b9ceee9fb67e3082e2412d282658e6",
}


def files(directory, read):
    for name, digest in APKS.items():
        apk = read(directory / name, 2 * 1024 * 1024)
        if hashlib.sha256(apk).hexdigest() != digest:
            raise ValueError(f"unexpected Alpine station package {name}")
        with tarfile.open(fileobj=io.BytesIO(apk), mode="r:gz", ignore_zeros=True) as archive:
            for target, (package, path, mode, sha) in FILES.items():
                if name != package:
                    continue
                members = [m for m in archive.getmembers() if m.name == path]
                if len(members) != 1 or not members[0].isfile() or members[0].mode != mode:
                    raise ValueError(f"missing or invalid station member {path}")
                data = archive.extractfile(members[0]).read()
                if hashlib.sha256(data).hexdigest() != sha:
                    raise ValueError(f"incorrect station bytes {path}")
                yield target, data, mode


def verify(nodes, enabled):
    def entry(path, mode):
        n = nodes.get(path)
        if not n or n.uid or n.gid or n.links != 1 or n.mode != mode:
            raise ValueError(f"missing or unsafe station file {path}")
        return n.data

    optional = set(FILES) | {HOOK}
    if not enabled:
        if optional.intersection(nodes):
            raise ValueError("unexpected station files without --vendor-img")
        return
    for name in ("bin", "sbin", "usr", "usr/lib", "usr/sbin", "lib",
                 "lib/firmware", "lib/bl8000"):
        p = nodes.get(name)
        if not p or not stat.S_ISDIR(p.mode) or p.uid or p.gid or p.mode & 0o022:
            raise ValueError(f"unsafe station parent {name}")
    if (entry(HOOK, 0o120777) != TARGET or
            entry("sbin/udhcpc", 0o120777) != b"/bin/busybox"):
        raise ValueError("unexpected station DHCP helper")
    for name, (_, _, mode, digest) in FILES.items():
        if hashlib.sha256(entry(name, stat.S_IFREG | mode)).hexdigest() != digest:
            raise ValueError(f"station payload mismatch {name}")
    for name, digest in BASE.items():
        if hashlib.sha256(entry(name, 0o100755)).hexdigest() != digest:
            raise ValueError(f"changed Alpine station dependency {name}")
