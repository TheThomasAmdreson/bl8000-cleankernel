#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Select original board assets for the owner's private local image.

The checked input is the original BL8000 vendor filesystem, never a phone
partition. No filesystem mount, arbitrary filename, external process, plugin
or Android library is required. Offsets are from vendor.img, not the UFS.
"""
import hashlib
import os
import stat

import voice_profile

VENDOR_BYTES = 755126272
VENDOR_SHA = "1e767f4c2f2fb2ea7cf84476b568c35f260d831a2304820e6064d56ba1affecf"
DIRECTORY = "lib/firmware/bl8000"
SPEAKER = DIRECTORY + "/aw883xx_acf.bin"
SPEECH = DIRECTORY + "/bl8000-voice-rcv.bin"
WIFI = ("soc5_0_ram_wmmcu_1_1_hdr.bin", "WIFI_RAM_CODE_soc5_0_1_1.bin")

# Paths are for human review. Actual reads use pinned offsets and sizes.
# Each tuple gives the digest and a sequence of (image_offset, length).
# A None offset denotes a verified sparse extent in the original file.
ASSETS = {
    "firmware/aw883xx_acf.bin": (
        "ba08d5180a54025d94ded52fe44fd36eeb68c6e44db9b7874c4fb82fa8dd7bb4",
        ((0x255e000, 78259),)),
    "etc/audio_param/AudioParamOptions.xml": (
        "34a408029301a43ee3a142a9fa67923095249e7691ff1bf4950aa5eef0a5fbc5",
        ((0x1bda000, 5135),)),
    "etc/audio_param/Speech_AudioParam.xml": (
        "518d53a5e8089c85f0c0bc324f05e09d798719536e48f4ed25af370cfdf4b130",
        ((0x1c43000, 664360),)),
    "etc/audio_param/Speech_ParamUnitDesc.xml": (
        "86718feda0d7fe173d76a1739eb8a009eb35b3f825ebbc975e28d24c8fd104ae",
        ((0x1cef000, 49277),)),
    "etc/audio_param/SpeechGeneral_AudioParam.xml": (
        "cd1a181a488b4ae11546849ae4b4bba3c0b2530e667f5c0c67c5756120344953",
        ((0x1c34000, 1047),)),
    "etc/audio_param/SpeechGeneral_ParamUnitDesc.xml": (
        "90afc406c3ca97207419faadb390a131c847ea9481b2c07f802827531d9ec3d0",
        ((0x1c35000, 614),)),
    "etc/audio_param/SpeechDMNR_AudioParam.xml": (
        "2c3afd380293e58bd9b970be7bedb9dad3b118d69f36e8f62092037dfe20f7a9",
        ((0x1c27000, 12636),)),
    "etc/audio_param/SpeechDMNR_ParamUnitDesc.xml": (
        "c19ca3062a25186f09c926e9b592d7b5c9a046e03057407c777785c325134e11",
        ((0x1c2b000, 25978),)),
    "etc/audio_param/SpeechNetwork_AudioParam.xml": (
        "bb1f9048cc5a0562c76a24f4387191adc782e2443104102ef154d5970c7fe6a3",
        ((0x1c38000, 322),)),
    "etc/audio_param/SpeechNetwork_ParamUnitDesc.xml": (
        "0012faa6897b876cef35d6c2f92cf104323d79cea1da880b5ea5be28e9edc306",
        ((0x1c39000, 328),)),
    "etc/audio_param/SpeechMagiClarity_AudioParam.xml": (
        "03c99cc749ee6d978c912729751d8d5186a150babb2b1363fa90d4d0b4d1a1bc",
        ((0x1c36000, 489),)),
    "etc/audio_param/SpeechMagiClarity_ParamUnitDesc.xml": (
        "d44ff70f4501913a7c85c01371c79867f61f6a330386f5539992230fd24be333",
        ((0x1c37000, 336),)),
    "firmware/soc5_0_ram_wmmcu_1_1_hdr.bin": (
        "644d9a57e9f7b2ba692e3f6dc4d85e0f52b1801f65c0f486dabdcdd6bfc61d63",
        ((0x2ae2000, 208896), (None, 241664), (0x2b15000, 57344), (None, 4668),)),
    "firmware/WIFI_RAM_CODE_soc5_0_1_1.bin": (
        "a0341abe8c761f672d9ff224725078f38dd359b0dd45b744a9f911a589b48eca",
        ((0x2489000, 868352), (None, 8192), (0x255d000, 460),)),
}


def _read_source(stream, path):
    digest, extents = ASSETS[path]
    parts = []
    for offset, size in extents:
        if offset is None and 0 < size <= 241664:
            parts.append(bytes(size))
            continue
        if size <= 0 or offset < 0 or offset > VENDOR_BYTES - size:
            raise ValueError("invalid stock extent")
        stream.seek(offset)
        data = stream.read(size)
        if len(data) != size:
            raise ValueError(f"short stock extent for {path}")
        parts.append(data)
    payload = b"".join(parts)
    if hashlib.sha256(payload).hexdigest() != digest:
        raise ValueError(f"unexpected stock bytes for {path}")
    return payload


def payloads(path):
    if path is None:
        return {}
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as src:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_size != VENDOR_BYTES:
            raise ValueError("expected a regular factory vendor.img of the BL8000 build")
        digest = hashlib.sha256()
        left = VENDOR_BYTES
        while left:
            data = src.read(min(left, 1024 * 1024))
            if not data:
                raise ValueError("truncated vendor.img")
            digest.update(data)
            left -= len(data)
        if digest.hexdigest() != VENDOR_SHA or src.read(1):
            raise ValueError("unexpected BL8000 vendor.img SHA-256 or size")
        result = {SPEAKER: _read_source(src, "firmware/aw883xx_acf.bin")}
        for name in WIFI:
            result[DIRECTORY + "/" + name] = _read_source(src, "firmware/" + name)
        xml = {name: _read_source(src, "etc/audio_param/" + name)
               for name in voice_profile.SOURCES}
        result[SPEECH] = voice_profile.build_profile_xml(xml)
        if len(result[SPEECH]) != 0xc000:
            raise ValueError("invalid generated BL8000 speech profile length")
        after = os.fstat(fd)
        if (st.st_size, st.st_mtime_ns, st.st_ctime_ns) != (
                after.st_size, after.st_mtime_ns, after.st_ctime_ns):
            raise ValueError("factory image changed while reading")
        return result


def verify(nodes, path):
    expected = payloads(path)
    if any(k.rsplit("/", 1)[-1].lower() == "aw_cali.bin" for k in nodes):
        raise ValueError("never include individual speaker calibration in boot images")
    actual = {k for k in nodes if k.startswith(DIRECTORY + "/")}
    if actual != set(expected):
        raise ValueError("unexpected or missing stock payloads, check --vendor-img")
    if not expected:
        return
    for name in ("lib", "lib/firmware", DIRECTORY):
        node = nodes.get(name)
        if not node or not stat.S_ISDIR(node.mode) or node.uid or node.gid or node.mode & 0o022:
            raise ValueError(f"unsafe firmware parent {name}")
    for name, data in expected.items():
        n = nodes[name]
        if n.mode != 0o100600 or n.uid or n.gid or n.links != 1 or n.data != data:
            raise ValueError(f"incorrect private stock payload {name}")
