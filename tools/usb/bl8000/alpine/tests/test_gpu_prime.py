#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the native Mali client and error unwinds without opening devices."""
import hashlib
import os
import struct
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
APP = HERE.parent
ROOT = APP.parents[3]
JM = ROOT / 'drivers/gpu/mediatek/bl8000/jm'
UAPI = JM / 'include/uapi/gpu/arm/midgard'


def section(text, first, last):
    start = text.index(first)
    return text[start:text.index(last, start)]


def client_source():
    frame = (APP / 'gpu-frame.c').read_text()
    parts = {
        'BUDGETS': section(frame, '#define FRAME_BUDGET_MS', 'struct screen_state'),
        'FRAME_IO': section(frame, 'static int frame_sync(', 'static int frame_submit('),
        'CLEANUP': section(frame, 'static void record_cleanup(', 'static int frame_render('),
    }
    code = (HERE / 'gpu_prime.c.in').read_text()
    for key, value in parts.items():
        code = code.replace('/* ' + key + ' */', value)
    return code


def umm_source():
    mem = (JM / 'mali_kbase_mem.c').read_text()
    linux = (JM / 'mali_kbase_mem_linux.c').read_text()
    destructor = section(mem, 'void kbase_mem_kref_free(', 'KBASE_EXPORT_TEST_API(kbase_mem_kref_free)')
    release = section(destructor, 'case KBASE_MEM_TYPE_IMPORTED_UMM:',
                      'case KBASE_MEM_TYPE_IMPORTED_USER_BUF:')
    mapping = section(linux, 'static void kbase_mem_umm_unmap_attachment(',
                      'int kbase_mem_umm_map(')
    acquire = section(linux, 'static struct kbase_va_region *kbase_mem_from_umm(',
                      'u32 kbase_get_cache_line_alignment(')
    code = (HERE / 'gpu_umm.c.in').read_text()
    return (code.replace('/* PUT */', release).replace('/* MAP */', mapping)
                .replace('/* GET */', acquire))


def factory_image(path):
    """Check named call sites in the exact, uncompressed stock kernel."""
    if not path.is_file() or path.stat().st_size != 32860160:
        raise ValueError("Expected stock ARM64 Image")
    image = path.read_bytes()
    if hashlib.sha256(image).hexdigest() != "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35":
        raise ValueError("Different stock kernel")
    calls = {
        0x7c0690: 0x7ba084,   # MEM_IMPORT
        0x7ba9d0: 0xb87820,   # dma_buf_get
        0x7ba9f0: 0xb878f0,   # dma_buf_attach
        0x7bae24: 0x7b9710,   # kbase_mem_umm_map_attachment
        0x7b981c: 0xb87afc,   # dma_buf_map_attachment
        0x7b9a5c: 0x7c81c0,   # kbase_add_dma_buf_usage
        0x7bb93c: 0x7a72b0,   # kbase_gpu_mmap
        0x7cc858: 0x7ab470,   # kbase_map_external_resource
        0x7ab6c8: 0x7b9560,   # kbase_mem_umm_map
        0x7b68b4: 0x7c8464,   # kbase_sync_fence_out_create
        0x7c8480: 0xb8bdac,   # sync_file_create
        0x7c84a4: 0x3b2ac4,   # fd_install
        0x7b6014: 0x7c85a8,   # kbase_sync_fence_out_trigger
        0x7c8574: 0xb8be5c,   # sync_file_get_fence
        0x7a931c: 0xb87b9c,   # dma_buf_unmap_attachment
        0x7a9328: 0x7c7fac,   # kbase_remove_dma_buf_usage
        0x7a9330: 0xb87a20,   # dma_buf_detach
        0x7a9338: 0xb87878,   # dma_buf_put
    }
    for site, target in calls.items():
        word, = struct.unpack_from("<I", image, site)
        delta = ((word & 0x3ffffff) ^ 0x2000000) - 0x2000000
        if word >> 26 != 0x25 or site + 4 * delta != target:
            raise ValueError(f"Unexpected Mali branch at Image+{site:x}")
    if not image.startswith(b"mali\0mali.timeline\0", 0x1a15b80):
        raise ValueError("Unexpected Mali fence labels")
    print("Mali PRIME: verified 18 stock ARM64 calls and timeline labels")


def main():
    config = Path(os.environ.get('KERNEL_INCLUDE', ROOT / 'include')).resolve()
    if not (config / 'generated/autoconf.h').is_file():
        raise SystemExit('Set KERNEL_INCLUDE to the configured kernel output include/ directory')
    if os.environ.get("BL8000_FACTORY_IMAGE"):
        factory_image(Path(os.environ["BL8000_FACTORY_IMAGE"]))
    common = shlex.split(os.environ.get('HOSTCC', 'cc')) + [
        '-std=gnu11', '-UNDEBUG', '-O2', '-Wall', '-Wextra', '-Wformat=2', '-Werror']
    with tempfile.TemporaryDirectory() as td:
        for name, source, extra in (
            ('frame', client_source(), ['-I', str(APP), '-I', str(UAPI), '-I', str(config),
                                         '-include', str(ROOT / 'include/linux/kconfig.h')]),
            ('umm', umm_source(), ['-DTEST_ION=0']),
            ('umm-ion', umm_source(), ['-DTEST_ION=1']),
        ):
            exe = Path(td) / name
            subprocess.run(common + extra + ['-x', 'c', '-', '-o', str(exe)],
                           input=source, text=True, check=True)
            result = subprocess.run([exe], timeout=60, check=True, text=True, stdout=subprocess.PIPE)
            lines = result.stdout.splitlines()
            if name == 'frame':
                if (len(lines) != 62 or sum(x.startswith('gpu_prime=ok ') for x in lines) != 4
                        or sum(x.startswith('gpu_prime=failed ') for x in lines) != 57):
                    raise ValueError('Unexpected PRIME scenario results')
            print(lines[-1])


if __name__ == '__main__':
    main()
