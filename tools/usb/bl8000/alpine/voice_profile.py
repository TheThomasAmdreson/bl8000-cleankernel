#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Pack the BL8000 stock default handset speech profile offline.

Input is an unmodified vendor/etc/audio_param directory, or a mapping of
the named files supplied by an offline image reader. No native vendor
library is executed. No source XML or packed file is distributed here.
Offsets below refer to libspeechparser_vendor.so from the BL8000 image.
"""

import argparse
import hashlib
import os
from pathlib import Path
import re
import stat
import struct
import xml.etree.ElementTree as ET


# An explicit input manifest, not built-in modem coefficients.
SOURCES = {
    "AudioParamOptions.xml": (5135,
        "34a408029301a43ee3a142a9fa67923095249e7691ff1bf4950aa5eef0a5fbc5"),
    "Speech_AudioParam.xml": (664360,
        "518d53a5e8089c85f0c0bc324f05e09d798719536e48f4ed25af370cfdf4b130"),
    "Speech_ParamUnitDesc.xml": (49277,
        "86718feda0d7fe173d76a1739eb8a009eb35b3f825ebbc975e28d24c8fd104ae"),
    "SpeechGeneral_AudioParam.xml": (1047,
        "cd1a181a488b4ae11546849ae4b4bba3c0b2530e667f5c0c67c5756120344953"),
    "SpeechGeneral_ParamUnitDesc.xml": (614,
        "90afc406c3ca97207419faadb390a131c847ea9481b2c07f802827531d9ec3d0"),
    "SpeechDMNR_AudioParam.xml": (12636,
        "2c3afd380293e58bd9b970be7bedb9dad3b118d69f36e8f62092037dfe20f7a9"),
    "SpeechDMNR_ParamUnitDesc.xml": (25978,
        "c19ca3062a25186f09c926e9b592d7b5c9a046e03057407c777785c325134e11"),
    "SpeechNetwork_AudioParam.xml": (322,
        "bb1f9048cc5a0562c76a24f4387191adc782e2443104102ef154d5970c7fe6a3"),
    "SpeechNetwork_ParamUnitDesc.xml": (328,
        "0012faa6897b876cef35d6c2f92cf104323d79cea1da880b5ea5be28e9edc306"),
    "SpeechMagiClarity_AudioParam.xml": (489,
        "03c99cc749ee6d978c912729751d8d5186a150babb2b1363fa90d4d0b4d1a1bc"),
    "SpeechMagiClarity_ParamUnitDesc.xml": (336,
        "d44ff70f4501913a7c85c01371c79867f61f6a330386f5539992230fd24be333"),
}

PROFILE_SIZE = 0xC000
# Initialization at 0x51d4..0x5424 binds these arrays in this order.
FIELDS = (
    ("speech_mode_para", 64),
    ("sph_in_fir", 90),
    ("sph_out_fir", 90),
    ("sph_in_iir_mic1_dsp", 20),
    ("sph_in_iir_mic2_dsp", 20),
    ("sph_in_iir_enh_dsp", 42),
    ("sph_out_iir_enh_dsp", 42),
    ("speech_mode_para_ext", 162),
)
BANDS = (("NB", 44, 16), ("WB", 76, 20), ("SWB", 120, 27))


def _one(nodes, what):
    if len(nodes) != 1:
        raise ValueError(f"Missing or ambiguous stock entry {what}")
    return nodes[0]


def _manifest(xml):
    docs = {}
    for filename, (length, digest) in SOURCES.items():
        data = xml[filename]
        if len(data) != length or hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"Unsupported or damaged BL8000 file {filename}")
        docs[filename] = ET.fromstring(data)
    options = docs["AudioParamOptions.xml"]
    for key, expected in (
        ("SPH_PARAM_VERSION", "3.0"),
        ("MTK_AUDIO_NUMBER_OF_MIC", "1"),
        ("MTK_AUDIO_NUMBER_OF_SPEAKER", "1"),
        ("MTK_DUAL_MIC_SUPPORT", "no"),
        ("MTK_PHONE_CALL_FIXED_48K_SAMPLERATE", "yes"),
        ("MTK_AUDIODSP_SUPPORT", "no"),
    ):
        entry = _one(options.findall(f"./Param[@name='{key}']"), key)
        if entry.get("value") != expected:
            raise ValueError(f"Different board option {key}")
    return docs


def _values(docs, table, path, unit_id, name, count):
    root = docs[f"{table}_AudioParam.xml"]
    desc = docs[f"{table}_ParamUnitDesc.xml"]
    attr = _one(desc.findall(f"./ParamUnit/Param[@name='{name}']"), name)
    if attr.get("type") != "ushort_array":
        raise ValueError(f"Unexpected field type {name}")
    selected = _one(root.findall(f"./ParamTree/Param[@path='{path}']"), path)
    if selected.get("param_id") != str(unit_id):
        raise ValueError(f"Unexpected mapping in {table}")
    unit = _one(root.findall(f"./ParamUnitPool/ParamUnit[@param_id='{unit_id}']"), table)
    attr = _one(unit.findall(f"./Param[@name='{name}']"), name)
    raw = [x.strip() for x in attr.attrib["value"].split(",")]
    if len(raw) != count or not all(re.fullmatch(r"0[xX][0-9A-Fa-f]+", x) for x in raw):
        raise ValueError(f"Unexpected element count or encoding for {name}")
    values = [int(x, 16) for x in raw]
    if any(x > 65535 for x in values):
        raise ValueError(f"Out of range element in {name}")
    return values


def _header(buf, offset, group):
    # 0x775c..0x77d4, 0x79d4, 0x7d58, 0x7ee4. Common includes
    # count (cold start), output=earpiece, and default volume index 3.
    fields = (0, 1, 3) if group == 11 else (0, 0, 0)
    struct.pack_into("<8H", buf, offset, 1, group, 0x1010, 0, 0, *fields)
    return offset + 16


def _put(buf, at, values):
    # 0x6054..0x6068 uses a 16-bit element count, then 0x60e4
    # copies the typed bytes. BL8000 uses ushort_array for these rows.
    struct.pack_into(f"<{len(values) + 1}H", buf, at, len(values), *values)
    return at + 2 + 2 * len(values)


def build_profile_xml(xml):
    """Return only the local AP parameter block for the verified XML set."""
    docs = _manifest(xml)
    buf = bytearray(PROFILE_SIZE)
    pos = _header(buf, 0xC00, 11)
    for name, count in (("speech_common_para", 12), ("debug_info", 16)):
        words = _values(docs, "SpeechGeneral", "Common", 0, name, count)
        if name == "debug_info" and any(words):
            raise ValueError("Diagnostic profile is not supported")
        pos = _put(buf, pos, words)
    if pos != 0xC4C:
        raise ValueError("Common size mismatch")
    # The second 60-byte slot stays empty. +0x7948.
    struct.pack_into("<H", buf, pos + 0x3C, 0x0B0B)

    pos = _header(buf, 0xC90, 12)
    for band_no, (band, count, _) in enumerate(BANDS):
        for channel, pair in enumerate(("Handset", "MagiConference")):
            words = _values(docs, "SpeechDMNR", f"{band},{pair}",
                            2 * band_no + channel, "dmnr_para", count)
            struct.pack_into("<H", buf, pos, (0x1000 << band_no) | (channel + 1))
            # +0x60fc..0x6104 adds a second, empty span to DMNR.
            pos = _put(buf, pos + 2, words) + 2 * count
    # +0x7cdc reserves another 0x3c8 on the three-band path.
    if pos + 0x3C8 != 0x1800:
        raise ValueError("DMNR size mismatch")
    struct.pack_into("<H", buf, 0x1800, 0x0C0C)

    pos = _header(buf, 0x1808, 13)
    pos = _put(buf, pos, _values(docs, "SpeechMagiClarity", "Common", 0,
                                 "shape_rx_fir_para", 32))
    if pos + 0x3C != 0x1896:
        raise ValueError("MagiClarity size mismatch")
    struct.pack_into("<H", buf, pos + 0x3C, 0x0D0D)

    # One stock network category supplies all eight slots. The selection
    # expresses a parameter map, not the active RAT of a live call.
    mask = _values(docs, "SpeechNetwork", "GSM", 0, "speech_network_support", 1)
    if mask != [0x0FFF]:
        raise ValueError("Different network category mask")
    pos = _header(buf, 0x189E, 10)
    for slot in range(8):
        if slot == 2:
            pos = 0x4C00
        if slot == 5:
            pos = 0x8C00
        for band_no, (band, _, unit_id) in enumerate(BANDS):
            first = pos
            # setMDParamDataHdr +0x5658..+0x57fc selects NB/WB/SWB and GSM.
            struct.pack_into("<H", buf, pos, ((band_no + 1) << 12) | 1)
            pos += 2
            path = f"Default,{band},Normal,3,GSM"
            for field, count in FIELDS:
                words = _values(docs, "Speech", path, unit_id, field, count)
                pos = _put(buf, pos, words)
            pos += 2  # +0x86d4 advances by data bytes plus four.
            if pos - first != 0x438:
                raise ValueError("Unexpected band size")
        pos += 0x438  # +0x8460, unused fourth band
    if pos != 0xBEA0 or len(buf) != PROFILE_SIZE:
        raise ValueError("Unexpected end of speech block")
    struct.pack_into("<H", buf, pos, 0x0A0A)
    return bytes(buf)


def build_profile(directory):
    """Read the exact stock files below vendor/etc/audio_param."""
    docs = {}
    for name, (length, _) in SOURCES.items():
        path = Path(directory) / name
        with path.open("rb") as src:
            info = os.fstat(src.fileno())
            if not stat.S_ISREG(info.st_mode) or info.st_size != length:
                raise ValueError(f"Bad source {name}")
            docs[name] = src.read(length + 1)
    return build_profile_xml(docs)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("directory", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    data = build_profile(args.directory)
    # Never overwrite an existing operator profile.
    fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, "wb") as out:
            if out.write(data) != len(data):
                raise OSError("Incomplete profile write")
    except BaseException:
        args.output.unlink()
        raise


if __name__ == "__main__":
    main()
