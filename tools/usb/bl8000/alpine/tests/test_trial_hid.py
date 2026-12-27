#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual USB/HID observer over private numeric device-tree fixtures."""
import json
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1]/"trial.c").read_text()
read = src[src.index("static int line_read("):src.index("/* A command write")]
observe = src[src.index("static int usb_count("):src.index("static void signal_stop(")]
assert "read(fd," not in observe and "EVIOCGKEY(" not in observe
code = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#define USB_SYS BASE "/usb"
#define INPUT_SYS BASE "/input/event"
#define INPUT_DEV BASE "/file/event"
#define EV_KEY 1
#define EV_LED 17
#define KEY_MAX 767
#define KEY_A 30
#define KEY_Z 44
#define KEY_ENTER 28
#define LED_MAX 15
#define LED_CAPSL 1
#define BUS_USB 3
#define EVIOCGID 23
#define EVIOCGBIT(t,n) (1000+(t)*100+(n))
#define EVIOCGLED(n) (5000+(n))
struct input_id { unsigned short bustype; };
static int led, fail, keyboard, no_led, bus = BUS_USB;
static int count, files;
static int event_open(const char *name, int flags)
{
    assert(!strcmp(name,INPUT_DEV "1"));
    assert((flags & (O_ACCMODE|O_NONBLOCK|O_NOFOLLOW))==(O_RDONLY|O_NONBLOCK|O_NOFOLLOW));
    files++;
    return 42;
}
static int done(int fd){assert(fd==42&&files==1);files--;return 0;}
static int event_ioctl(int fd, int command, void *arg)
{
    unsigned long *mask=arg;
    assert(fd==42);
    if(++count==fail)return -1;
    if(command==EVIOCGID){
        ((struct input_id *)arg)->bustype=bus;
        return 0;
    }
    if(command==EVIOCGBIT(EV_KEY,96)){
        mask[0]=(1UL<<KEY_A)|(1UL<<KEY_ENTER);
        if(keyboard)mask[0]|=1UL<<KEY_Z;
        return 96;
    }
    if(command==EVIOCGBIT(EV_LED,8)){
        mask[0]=no_led?0:1UL<<LED_CAPSL;
        return 8;
    }
    assert(command==EVIOCGLED(8));
    mask[0]=(unsigned long)led<<LED_CAPSL;
    return 8;
}
""" + read + r"""
#define open event_open
#define close done
#define ioctl event_ioctl
""" + observe + r"""
int main(void)
{
    struct hid_observation h={.event=-1,.led=-1};
    assert(sizeof(unsigned long)==8);
    observe_hid(&h);
    assert(h.devices==2&&!h.keyboards&&h.led==-1&&!files);
    keyboard=1;bus=0x19;
    observe_hid(&h);assert(!h.keyboards&&h.led==-1);
    bus=BUS_USB;no_led=1;
    observe_hid(&h);assert(h.keyboards==1&&h.led==-1);
    no_led=0;
    for(int i=0;i<5;i++){
        count=0;fail=i;observe_hid(&h);
        assert(h.keyboards==(i==0||i>2)&&h.led==(i?-1:0)&&!files);
    }
    count=0;fail=0;
    observe_hid(&h);assert(!h.changes&&h.event==1&&!h.led);
    led=1;observe_hid(&h);assert(h.changes==1&&h.led==1);
    observe_hid(&h);assert(h.changes==1);
    led=0;observe_hid(&h);assert(h.changes==2&&!files);
    puts("OTG observation: device count, bus, keyboard flags, LED changes and ioctl failures passed.");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="bl8000-test-hid-") as td:
    base=Path(td)
    for name,value in (("usb1",1),("1-1",1),("1-1:1.0",1),("1-1.2",1),("1-1.3",0),("2-2","invalid")):
        p=base/"usb"/name
        p.mkdir(parents=True)
        (p/"authorized").write_text(str(value)+"\n")
    for event,value in enumerate(["0019","0003","001c","0003x"]):
        p=base/"input"/f"event{event}"/"device/id"
        p.mkdir(parents=True)
        (p/"bustype").write_text(value+"\n")
    exe=base/"hid"
    subprocess.run(shlex.split(os.environ.get("HOSTCC","cc")) +
                   ["-std=gnu11","-Wall","-Wextra","-Wformat=2","-O2","-Werror",
                    "-DBASE="+json.dumps(td),"-x","c","-","-o",str(exe)],
                   input=code,text=True,check=True)
    subprocess.run([exe], check=True)
