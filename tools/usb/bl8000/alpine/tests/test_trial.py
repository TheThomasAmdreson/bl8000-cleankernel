#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Use a fake clock, fake sysfs and simulated input capability flags only."""
from pathlib import Path
import os
import subprocess
import shlex
import tempfile

here=Path(__file__).resolve().parent
src=(here.parent/'trial.c').read_text()
def piece(begin,end):
    return src[src.index(begin):src.index(end,src.index(begin))]
functions=piece('static bool field_value','static bool lab_kernel')
functions+=piece('static int state_read','static int show_line')
functions+=piece('static void trace_line','static int capture(')
assert 'read(fd,' not in piece('static void observe_hid','static void signal_stop')
assert 'EVIOCGLED' in src and 'EVIOCGRAB' not in src and 'EVIOCGKEY(' not in src
assert not any(s in src for s in ['system(', 'popen(', 'execve('])
assert 'setsid()' in src and 'LOCK_EX | LOCK_NB' in src
assert 'if (getuid() || geteuid()' in src
assert 'op >= CHARGE' in src and 'LAB_ID BL8000_KERNEL "-lab"' in src
assert '#define BL8000_KERNEL "4.19.191-bl8000-" BL8000_RELEASE' in (here.parent/'version.h').read_text()
test=(here/'trial_io.c.in').read_text().replace('/* FUNCTIONS */',functions)
with tempfile.TemporaryDirectory() as tmp:
    exe=Path(tmp)/'trial'
    subprocess.run(shlex.split(os.environ.get('HOSTCC','cc'))+['-std=gnu11','-O2','-Wall','-Wextra','-Werror',
                   '-I',here.parent,'-x','c','-','-o',exe],input=test,text=True,check=True)
    subprocess.run([exe],check=True)
