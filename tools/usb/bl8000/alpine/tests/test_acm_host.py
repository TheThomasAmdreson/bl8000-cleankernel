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
#include <pty.h>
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
int main(void)
{
    int master, slave, status;
    struct termios t;
    char pub[] = RECORD " bl8000\n", tmp[128];
    pid_t p;
    alarm(8);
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
    puts("ACM host record and first console input checked on a private PTY.");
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
    subprocess.run([test], cwd=tmp, timeout=12, check=True)
