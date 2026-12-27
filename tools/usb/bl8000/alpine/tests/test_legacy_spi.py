#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the merged MediaTek SPI path against a private register model."""
from pathlib import Path
import tempfile
import subprocess
import shlex
import os

here = Path(__file__).resolve().parent
tree = here.parents[4]
s = (tree / "drivers/spi/spi-mt65xx.c").read_text()


def section(start, end):
    return s[s.index(start):s.index(end, s.index(start))]


parts = [
    section("#define SPI_CFG0_REG", "static const struct mtk_spi_compatible mtk_common_compat"),
    section("static void mtk_spi_reset(", "static int mtk_spi_prepare_message("),
    section("static void mt6765_forget(", "static int mtk_spi_setup("),
    section("static irqreturn_t mtk_spi_interrupt(", "static int mtk_spi_probe("),
]
assert 'master->handle_err = mt6765_handle_err;' in s
assert s.index('irq_set_status_flags(irq, IRQ_NOAUTOEN)') < s.index('devm_request_irq(')
assert s.index('irq_clear_status_flags(irq, IRQ_NOAUTOEN)') > s.index('devm_request_irq(')
core = (tree / "drivers/spi/spi.c").read_text()
assert core.index('ctlr->handle_err(ctlr, msg)') < core.index('spi_finalize_current_message(ctlr);',
                                                              core.index('ctlr->handle_err(ctlr, msg)'))
model = (here / 'legacy_spi_io.c.in').read_text().replace('/* DRIVER */', '\n'.join(parts))
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp)/"bus"
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-x", "c", "-", "-o", str(exe)],
                   input=model, text=True, check=True)
    subprocess.run([exe], check=True)
