#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline contact, motion and redraw tests. No input devices or compositor."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
code = r'''
#include "touch-stats.h"
#include <assert.h>
#include <limits.h>
static void done(struct stats *s)
{
    s->frames++;
    s->commits++;
    s->callbacks++;
    s->ack_up=s->up;
}

int main(void)
{
    struct stats s={0};
    assert(!strcmp(outcome(&s),"no-input"));
    done(&s);
    assert(finger_down(&s,0,200,280));
    done(&s);
    assert(!strcmp(outcome(&s),"not-lifted"));
    finger_up(&s,0);
    done(&s);
    assert(!strcmp(outcome(&s),"no-stroke"));
    assert(finger_down(&s,1,200,280));
    assert(finger_motion(&s,1,214,280));
    finger_up(&s,1);
    done(&s);
    assert(!strcmp(outcome(&s),"no-stroke"));
    assert(finger_down(&s,3,200,280));
    assert(finger_motion(&s,3,216,280));
    finger_up(&s,3);
    assert(!strcmp(outcome(&s),"no-redraw"));
    done(&s);
    assert(!outcome(&s) && s.drags==1);
    assert(!lookup(&s,3));
    struct stats shadow=s;
    shadow.frames=0;
    assert(!strcmp(outcome(&shadow),"no-frame"));
    shadow=s;
    shadow.callbacks=shadow.commits+1;
    assert(!strcmp(outcome(&shadow),"no-redraw"));
    touch_cancelled(&s);
    assert(!strcmp(outcome(&s),"cancelled"));
    s=(struct stats){0};
    done(&s);
    /* A drag in the title or outside the grid cannot satisfy the test. */
    assert(finger_down(&s,0,30,10));
    assert(finger_motion(&s,0,60,80));
    finger_up(&s,0);done(&s);
    assert(!strcmp(outcome(&s),"no-stroke"));
    assert(finger_down(&s,INT_MAX,70,500));
    assert(finger_down(&s,11,280,405));
    assert(finger_motion(&s,11,279,283));
    assert(finger_motion(&s,INT_MAX,83,816));
    finger_up(&s,11);done(&s);
    assert(!strcmp(outcome(&s),"not-lifted"));
    finger_up(&s,INT_MAX);done(&s);
    assert(!outcome(&s) && s.peak==2 && s.drags==2 && !s.active);
    assert(finger_down(&s,11,15,28)); /* ID reused after lift */
    assert(!finger_down(&s,11,15,28));
    assert(!strcmp(outcome(&s),"invalid-down"));
    s=(struct stats){0};
    assert(!finger_motion(&s,9,500,501));
    assert(!strcmp(outcome(&s),"invalid-motion"));
    s=(struct stats){0};
    finger_up(&s,9);
    assert(!strcmp(outcome(&s),"invalid-up"));
    s=(struct stats){0};
    for (unsigned i=0;i<TOUCH_SLOTS;i++)
        assert(finger_down(&s,(int32_t)i,90,999));
    assert(!finger_down(&s,(int32_t)TOUCH_SLOTS,90,999));
    assert(outcome(&s));
    s=(struct stats){0};
    assert(finger_down(&s,7,50,550));
    touch_cancelled(&s);
    assert(!lookup(&s,7) && !s.active && s.cancel==1 && outcome(&s));
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp)/"touch"
    subprocess.run(shlex.split(os.environ.get("HOSTCC","cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
                    "-I", str(here), "-x", "c", "-", "-o", str(exe)],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True, timeout=8)
print("Wayland touch: empty, stationary, outside grid, drag, multi-touch, cancelled and unpainted states checked.")
