#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check refresh requests, brightness and mutual exclusion on mock descriptors."""
from pathlib import Path
import os
import subprocess
import shlex
import tempfile

root=Path(__file__).resolve().parents[1]
display=(root/"display.c").read_text()
start=display.index("int refresh_readback(")
body=display[start:display.index("\n}\n",display.index("int panel_sleep_cmd("))+3]
program=r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#define RUN "mock/"
#define DIAG "bl/"
#define FB_BLANK_UNBLANK 0
static int uid, level=100,power, busy,locks, writes, invalid, io_error;
static const char *requested;
#define geteuid() uid
static int mock_open(const char *name,int flags,int mode){
    assert((flags&O_NOFOLLOW)&&mode==0600);
    ++locks;
    return !strcmp(name,"mock/trial.lock")?3:!strcmp(name,"mock/display.lock")?1:2;
}
static int mock_flock(int fd,int mode){
    assert(mode==((fd==3?LOCK_SH:LOCK_EX)|LOCK_NB));errno=EWOULDBLOCK;return busy==fd?-1:0;
}
static int mock_close(int fd){assert(locks && fd>=1 && fd<=3);locks--;return 0;}
#define open mock_open
#define close mock_close
#define flock mock_flock
static int get_power(void){return power;}
static int get_level(void){return level;}
static int attr_write(const char *name,const char *op){
    if(!strcmp(name,"bl/panel_sleep")) {
        assert(locks==3&&!power&&level>0);
        assert(!strcmp(op,"arm")||!strcmp(op,"disarm"));
        writes++;requested=op;return io_error;
    }
    assert(!strcmp(name,"bl/refresh")&&(locks==2||locks==3)&&!power&&level>0);writes++;requested=op;return io_error;
}
static int attr_read(const char *name,char *text,size_t sz){
    int hz=(!requested||!strcmp(requested,"restore"))?120:!strcmp(requested,"measure")?90:atoi(requested);
    int vfp=hz==120?40:hz==90?889:2584;
    if(!strcmp(name,"bl/panel_sleep")) {
        int a=requested&&!strcmp(requested,"arm");
        snprintf(text,sz, "mode=%s state=%s armed=%d blocked=%d stage=%s error=%d cleanup=%d source=%s panel=DJ",
            a?"manual":"default",invalid==1?"asleep":"awake",invalid==2?!a:a,invalid==3,
            invalid==4?"idle":a?"armed":"disarmed",invalid==5?-11:0,invalid==6?-5:0,
            invalid==7?"screen":"control");
        return invalid==8?-EIO:0;
    }
    assert(!strcmp(name,"bl/refresh"));
    snprintf(text,sz,"available=%d hz=%d boot_hz=120 vfp=%d measured_mhz=%d stage=measured error=%d blocked=%d changes=2 requested=0 live=%d read_err=0 vram_match=%d allowed=1",
             invalid!=1,hz,invalid==2?19:vfp,invalid==3?1:hz*1000,invalid==4?-5:0,invalid==5,invalid!=6,invalid==7?0:1);
    return invalid==8?-EIO:0;
}
''' + body + r'''
int main(void){
    const char *actions[]={"60","90","120","restore","measure"};
    assert(refresh_cmd(NULL)==0&&!writes&&!locks);
    assert(refresh_cmd("61")==2&&refresh_cmd("60\n")==2&&refresh_cmd("")==2&&!writes);
    for(uid=1;uid<=2;uid++)assert(refresh_cmd("measure")==2);
    uid=0;
    for(busy=1;busy<=3;busy++)assert(refresh_cmd("60")==1&&!writes&&!locks);
    busy=0;level=0;assert(refresh_cmd("120")==1&&!locks&&!writes);
    level=100;power=4;assert(refresh_cmd("restore")==1&&!writes&&!locks);power=0;
    for(int i=0;i<5;i++){assert(!refresh_cmd(actions[i])&&!locks&&!strcmp(requested,actions[i]));}
    assert(writes==5);
    for(invalid=1;invalid<=8;invalid++)assert(refresh_cmd("measure")==1&&!locks);
    invalid=0;io_error=-EBUSY;assert(refresh_cmd("120")==1&&!locks);
    char result[1024]="old";
    assert(refresh_readback("measure",result,sizeof(result))==1&&!result[0]);
    io_error=0;busy=2;strcpy(result,"old");
    assert(refresh_readback("measure",result,sizeof(result))==1&&!result[0]);
    busy=0;assert(refresh_readback("measure",result,3)==1&&!result[0]);
    assert(!refresh_readback("measure",result,sizeof(result))&&!locks&&strstr(result,"stage=measured "));
    writes=0;requested=NULL;
    assert(!panel_sleep_cmd(NULL)&&!writes&&!locks);
    assert(panel_sleep_cmd("arm\n")==2&&panel_sleep_cmd("sleep")==2&&!writes);
    uid=1;assert(panel_sleep_cmd("arm")==2&&!writes);uid=0;
    for(busy=1;busy<=3;busy++)assert(panel_sleep_cmd("arm")==1&&!writes&&!locks);
    busy=0;level=0;assert(panel_sleep_cmd("arm")==1&&!writes&&!locks);level=50;
    power=4;assert(panel_sleep_cmd("disarm")==1&&!writes&&!locks);power=0;
    assert(!panel_sleep_cmd("arm")&&!locks&&writes==1);
    assert(!panel_sleep_cmd("disarm")&&!locks&&writes==2);
    for(invalid=1;invalid<=8;invalid++)assert(panel_sleep_cmd("arm")==1&&!locks);
    assert(writes==10);invalid=3;assert(panel_sleep_cmd(NULL)==1&&!locks);
    invalid=0;io_error=-EBUSY;assert(panel_sleep_cmd("arm")==1&&!locks&&writes==11);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    exe=Path(d)/'test'
    subprocess.run(shlex.split(os.environ.get('HOSTCC','cc'))+
                   ['-std=gnu11','-O2','-Wall','-Wextra','-Werror','-x','c','-','-o',exe],
                   input=program,text=True,check=True)
    subprocess.run([exe],stdout=subprocess.PIPE,stderr=None if os.getenv('DEBUG') else subprocess.PIPE,check=True)
print('Refresh and DCS CLI: allowlist, preview and brightness locks, verified readback, faults and VRAM mismatch passed.')
