#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build-host check of the pre-shell ACM exchange. No USB, sshd or real keys."""
import base64
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
c = (HERE.parent / "supervise.c").read_text()
fragment = c[c.index("#define LAB_ENQ"):c.index("static void acm_shell(")]
code = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define RUN ""
#define HOST_PUB "sample.pub"
static int64_t monotonic_us(void) { return 100; }
static bool enrolled, ready;
static int fixture_access(const char *p, int mode)
{
    assert(mode == R_OK);
    if (!strcmp(p, "/etc/bl8000/authorized_keys"))
        return enrolled ? 0 : -1;
    assert(!strcmp(p, "net") || !strcmp(p, "sshd.pid"));
    return ready ? 0 : -1;
}
#define access fixture_access
''' + fragment + r'''
#undef access

#define RECORD "ssh-ed25519 BLOB"
static void receive(int fd, const char *expect)
{
    char b[160] = {0};
    size_t i = 0;
    do {
        assert(i < sizeof(b) - 1 && read(fd, b + i, 1) == 1);
    } while (b[i++] != '\n');
    assert(!strcmp(expect, b));
}
/* Two private line disciplines, no connection to a serial device. */
#define RACING_LINE 0x7fffffffU
static void reflect(int master, unsigned flags)
{
    struct termios t;
    int in, out;
    int size = 0;
    struct pollfd p;
    char bytes[256];

    assert(!openpty(&in, &out, NULL, NULL, NULL));
    assert(!tcgetattr(out, &t));
    t.c_iflag |= ICRNL;
    t.c_iflag &= ~(INLCR | IGNCR);
    t.c_lflag &= ~(ECHO|ECHONL);
    t.c_lflag |= ICANON | flags;
    t.c_oflag |= OPOST|ONLCR;
    assert(!tcsetattr(out, TCSANOW, &t));
    assert(write(in, ACM_CHECK, sizeof(ACM_CHECK)-1) == (ssize_t)sizeof(ACM_CHECK)-1);
    p = (struct pollfd){.fd=in,.events=POLLIN};
    while (poll(&p,1,size?15:80)>0) {
        int n=read(in, bytes+size, sizeof(bytes)-size);
        assert(n>0 && (p.revents & POLLIN));
        size+=n;
        assert((size_t)size<sizeof(bytes));
    }
    assert(size>0 && bytes[size-1]=='\n');
    assert(write(master,bytes,size)==size);
    close(in);
    close(out);
}

static void check_session(bool sideband, unsigned reflect_flags)
{
    int master, slave, status;
    struct termios t;
    pid_t p;
    struct pollfd serial;
    const char probe[] = "#BL8000-ACM-CHECK Wait for the prompt.\r\n";

    assert(!openpty(&master, &slave, NULL, NULL, NULL));
    assert(!tcgetattr(slave, &t));
    t.c_iflag |= ICRNL;
    t.c_iflag &= ~(IGNCR|INLCR);
    t.c_lflag |= ICANON;
    t.c_lflag &= ~(ECHO|ECHONL);
    t.c_oflag |= OPOST|ONLCR;
    if (sideband)
        t.c_cc[VEOL] = LAB_ENQ;
    assert(!tcsetattr(slave,TCSANOW,&t));
    p=fork();
    assert(p>=0);
    if (!p) {
        close(master);
        alarm(5);
        assert(!acm_accept_console(slave,sideband));
        /* Only a clean first command and its already-queued successor
         * may reach the shell. Do not instantiate an actual shell. */
        receive(slave,"first input\n");
        receive(slave,"second\n");
        assert(write(slave,"ready\n",6)==6);
        _exit(0);
    }
    close(slave);
    serial=(struct pollfd){ .fd=master, .events=POLLIN };
    if (reflect_flags) {
        assert(write(master,"\r",1)==1);
        receive(master,probe);
        if (reflect_flags == RACING_LINE)
            assert(write(master,"racing line\n",12)==12);
        else
            reflect(master,reflect_flags);
        /* Neither an automatic second challenge nor a prompt. */
        assert(poll(&serial,1,ACM_SETTLE_MS+120)==0);
    }
    if (sideband) {
        assert(write(master,"\005",1)==1);
        receive(master,LAB_FRAME RECORD "\r\n");
    }
    assert(write(master,"first input\rsecond\n",19)==19);
    receive(master,probe);
    receive(master,"ready\r\n");
    assert(waitpid(p,&status,0)==p && WIFEXITED(status) && !WEXITSTATUS(status));
    close(master);
}

int main(void)
{
    int master, slave, status;
    struct termios t;
    char pub[] = RECORD " bl8000\n", tmp[128];
    pid_t p;
    alarm(18);
    assert(acm_host_frame(tmp, sizeof(tmp), pub, strlen(pub)) > 0);
    assert(!strcmp(tmp, LAB_FRAME RECORD "\n"));
    assert(acm_host_frame(tmp, 10, pub, strlen(pub)) == -EOVERFLOW);
    assert(acm_host_frame(tmp, sizeof(tmp), pub, sizeof(pub)) == -EBADMSG);
    pub[18] = '\n';
    assert(acm_host_frame(tmp, sizeof(tmp), pub, sizeof(pub)-1) == -EBADMSG);
    pub[18] = 0;
    assert(acm_host_frame(tmp, sizeof(tmp), pub, sizeof(pub)-1) == -EBADMSG);
    assert(!openpty(&master, &slave, NULL, NULL, NULL));
    assert(!tcgetattr(slave, &t));
    t.c_lflag |= ICANON;
    t.c_lflag &= ~(ECHO|ECHONL);
    t.c_oflag |= OPOST|ONLCR;
    t.c_cc[VEOL] = LAB_ENQ;
    assert(!tcsetattr(slave, TCSANOW, &t));
    assert(acm_public_reply(slave, false) == 1);
    receive(master, LAB_FRAME "unpaired\r\n");
    enrolled = true;
    assert(!acm_public_reply(slave, false));
    assert(acm_public_reply(slave, true) == 1);
    receive(master, LAB_FRAME "not-ready\r\n");
    ready = true;
    p = fork();
    assert(p >= 0);
    if (!p) {
        close(master);
        alarm(6);
        assert(!acm_wait_for_console(slave, true));
        receive(slave, "ordinary input\n");
        _exit(0);
    }
    close(slave);
    for (int i = 0; i < 2; i++) {
        assert(write(master, "\005", 1) == 1);
        receive(master, LAB_FRAME RECORD "\r\n");
    }
    assert(write(master, "ordinary input\n", 15) == 15);
    assert(waitpid(p, &status, 0) == p && WIFEXITED(status) && !WEXITSTATUS(status));
    close(master);
    check_session(true, 0);
    check_session(false,0);
    check_session(true,ECHO);
    check_session(true,ECHONL);
    check_session(false,ECHO);
    check_session(true,RACING_LINE);
    puts("ACM: repeated ENQ, ECHO/ECHONL, concurrent input, raw recovery, first commands and direct mode passed.");
    return 0;
}
'''
blob = base64.b64encode(b"\0\0\0\x0bssh-ed25519\0\0\0\x20" + bytes(range(32))).decode()
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp) / "acm"
    (Path(tmp) / "sample.pub").write_text("ssh-ed25519 " + blob + " bl8000\n")
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-x", "c",
                    "-", "-o", str(test), "-lutil"], text=True, input=code.replace("BLOB", blob),
                   check=True)
    r = subprocess.run([test], cwd=tmp, timeout=21, capture_output=True, text=True)
    if r.returncode:
        raise AssertionError(r.stderr)
    assert r.stderr.count("ACM pre-shell not quiet") == 4 and "first input" not in r.stderr
    print(r.stdout.strip())
