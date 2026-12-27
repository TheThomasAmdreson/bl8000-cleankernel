#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host fixtures for the read-only BL8000 board and UFS inventories."""
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
if (here / 'bl8000-touch-state.c').is_file():  # standalone review directory
    fb = here
    app = here
    headers = here.parents[2] / 'kernel/tools/usb/bl8000/alpine'
else:
    fb = here.parents[4] / 'drivers/video/fbdev'
    app = headers = here.parent

source = (fb / 'bl8000-touch-state.c').read_text()
cli = (app / 'devices.c').read_text()
assert cli.count('#define DEVICE_SYSFS "/sys"') == 1
assert all(symbol not in source for symbol in (
    'gpio_request(', 'gpiod_', 'gpio_to_irq(', 'pinctrl_select_state(',
    'regmap_write(', 'regmap_update_bits(', 'writel(', 'spi_sync(',
    'request_firmware(', 'request_irq(', 'request_threaded_irq('))
assert not any(item in cli for item in ('/dev/', 'ioctl(', 'system(', 'popen('))

preamble = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint64_t phys_addr_t;
#define __init
#define __initconst
#define __ro_after_init
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define IS_ERR_OR_NULL(ptr) ((ptr) == NULL)
#define IORESOURCE_MEM 0x200
#define SZ_4K 4096U
#define PAGE_SIZE 4096U
#define scnprintf snprintf
#define pr_warn(...) ((void)0)
struct resource { uint64_t start; unsigned int size; };
#define resource_size(r) ((r)->size)
#define resource_type(r) ((void)(r), IORESOURCE_MEM)
struct device_node { struct device_node *parent; int refs; };
struct regmap { int dummy; };
struct of_phandle_args { struct device_node *np; unsigned int args_count; u32 args[2]; };
struct kobject { int dummy; };
struct attribute { unsigned int mode; };
struct kobj_attribute {
    struct attribute attr;
    ssize_t (*show)(struct kobject *, struct kobj_attribute *, char *);
    void *store;
};
#define __ATTR(name, a, b, c) { { (a) }, (b), (c) }
enum { SPI, TP, PIO, GPIO, HCT, ST, PIN = ST + 5, NUM = PIN + 5 };
static struct device_node dt[NUM];
static struct regmap bank;
static struct kobject dir;
static int maps, reads, files;
static const char *const paths[] = {
    "/spi1@11010000", "/spi1@11010000/ilitek@0", "/pinctrl",
    "/gpio@10005000", "/hct_device"
};
static const char *const compatibles[] = {
    "mediatek,mt6765-spi", "tchip,ilitek", "mediatek,mt6877-pinctrl",
    "mediatek,gpio", "mediatek,hct_devices"
};
static const char *const names[] = {
    "state_gpio_cs_low", "state_spi_cs_high", "state_spi_cs", "state_spi_clk",
    "state_irq_gpio"
};
enum fault {
    VALID, BOARD, SPI_ADDRESS, SPI_SIZE, SPI_OFF, CHIP, CHILD, CS, HZ,
    PAD, GPIO_BANK, RANGE, BUS_OFF, LINE, POLARITY, EXTRA_LINE,
    PROVIDER, SHARED, HCT_MISSING, EXTRA_GROUP, STATE_NAME, PIN_PARENT,
    PIN_COUNT, PIN_MUX, WRONG_PULL, REG_WIDTH, WRONG_ENDIAN, CLK,
    NO_MAP, READ_FAIL
};
static enum fault fault;
static struct device_node *ref(int i)
{
    assert(i >= 0 && i < NUM);
    dt[i].refs++;
    return &dt[i];
}
static void of_node_put(struct device_node *p)
{
    if (p) assert(--p->refs >= 0);
}
static bool of_machine_is_compatible(const char *v)
{
    return !strcmp(v, "mediatek,MT6877") && fault != BOARD;
}
static struct device_node *of_find_node_by_path(const char *path)
{
    for (unsigned int i = 0; i < ARRAY_SIZE(paths); i++) {
        if (!strcmp(path, paths[i])) {
            if (i == HCT && fault == HCT_MISSING) return NULL;
            return ref(i);
        }
    }
    abort();
}
static bool of_device_is_compatible(struct device_node *p, const char *name)
{
    assert(p && p < dt + ST);
    if (p == dt + GPIO && !strcmp(name, "syscon")) return true;
    if (p == dt + TP && fault == CHIP) return false;
    return !strcmp(name, compatibles[p-dt]);
}
static bool of_device_is_available(struct device_node *p)
{
    return !(p == dt + SPI && fault == SPI_OFF) && !(p == dt + GPIO && fault == BUS_OFF);
}
static int of_address_to_resource(struct device_node *p, int index, struct resource *r)
{
    assert(index == 0 && (p == dt + SPI || p == dt + GPIO));
    if (p == dt + SPI) {
        r->start = fault == SPI_ADDRESS ? 0x1100a000 : 0x11010000;
        r->size = fault == SPI_SIZE ? 4096 : 256;
    } else {
        r->start = 0x10005000;
        r->size = fault == RANGE ? 0x100 : 4096;
    }
    return 0;
}
static bool of_find_property(struct device_node *p, const char *key, void *len)
{
    (void)p;
    assert(!len);
    return (!strcmp(key, "pinctrl-5") && fault == EXTRA_GROUP) ||
           (!strcmp(key, "reg-io-width") && fault == REG_WIDTH) ||
           (!strcmp(key, "clocks") && fault == CLK);
}
static bool of_property_read_bool(struct device_node *p, const char *key)
{
    if (p == dt + GPIO) return fault == WRONG_ENDIAN && !strcmp(key, "big-endian");
    if (p == dt + PIO) return !strcmp(key, "gpio-controller");
    if (!strcmp(key, "bias-pull-up") && fault == WRONG_PULL) return false;
    return true;
}
static int of_property_count_u32_elems(struct device_node *p, const char *k)
{
    (void)p;
    if (strstr(k,"touch,") || !strcmp(k,"gpio-tp-master"))
        return fault == EXTRA_LINE ? 6 : 3;
    return 1;
}
static int of_property_read_u32(struct device_node *p, const char *key, u32 *out)
{
    static const u32 mux[] = { 0xb700, 0xb701, 0xb701, 0xb601, 0x0e00 };
    if (!strcmp(key,"pinmux")) {
        assert(p >= dt + PIN && p < dt + NUM);
        *out = fault == PIN_MUX && p == dt+PIN+2 ? 0xb600 : mux[p - dt - PIN];
    } else if (!strcmp(key, "slew-rate")) *out = p == dt + PIN;
    else if (!strcmp(key, "reg")) *out = fault == CS;
    else if (!strcmp(key, "spi-max-frequency")) *out = fault == HZ ? 15000000 : 10000000;
    else if (!strcmp(key, "#address-cells")) *out = 1;
    else if (!strcmp(key, "#size-cells")) *out = 0;
    else if (!strcmp(key, "mediatek,pad-select")) *out = fault == PAD;
    else if (!strcmp(key, "#gpio-cells")) *out = 2;
    else if (!strcmp(key, "reg-io-width")) *out = 2;
    else abort();
    return 0;
}
static int of_parse_phandle_with_args(struct device_node *p, const char *key,
                                     const char *cells, int i, struct of_phandle_args *spec)
{
    assert(!i && !strcmp(cells, "#gpio-cells"));
    spec->np = ref(fault == PROVIDER ? GPIO : PIO);
    spec->args_count = 2;
    spec->args[1] = fault == POLARITY;
    if (!strcmp(key, "gpio-tp-master") && p == dt + HCT) spec->args[0] = fault == SHARED ? 99 : 25;
    else if (!strcmp(key, "touch,irq-gpio") && p == dt + TP) spec->args[0] = fault == LINE ? 15 : 14;
    else if (!strcmp(key, "touch,reset-gpio") && p == dt + TP) spec->args[0] = 25;
    else if (!strcmp(key, "touch,avdd-gpio") && p == dt + TP) spec->args[0] = 110;
    else abort();
    return 0;
}
static int of_property_count_strings(struct device_node *p, const char *prop)
{
    assert(p == dt + TP && !strcmp(prop,"pinctrl-names"));
    return 5;
}
static int of_property_read_string_index(struct device_node *p, const char *prop,
                                        unsigned int i, const char **name)
{
    assert(p == dt + TP && !strcmp(prop,"pinctrl-names") && i < 5);
    *name = fault == STATE_NAME && i == 3 ? "bad" : names[i];
    return 0;
}
static struct device_node *of_parse_phandle(struct device_node *p, const char *key, int i)
{
    assert(!i);
    if (p == dt + PIO && !strcmp(key,"reg_bases")) return ref(fault == GPIO_BANK ? HCT : GPIO);
    assert(p == dt + TP && !strncmp(key, "pinctrl-", 8));
    return ref(ST + key[8] - '0');
}
static int of_get_child_count(struct device_node *p)
{
    assert(p >= dt + ST && p < dt + PIN);
    return fault == PIN_COUNT ? 2 : 1;
}
static struct device_node *of_get_child_by_name(struct device_node *p, const char *name)
{
    assert(!strcmp(name, "pins_cmd_dat") && p >= dt+ST && p < dt+PIN);
    return ref((int)(p-dt)+5);
}
static bool of_node_name_eq(struct device_node *p, const char *name)
{
    assert(p >= dt + ST && p < dt + PIN);
    return !strcmp(names[p-dt-ST], name);
}
static struct regmap *syscon_node_to_regmap(struct device_node *p)
{
    assert(p == dt + GPIO && (fault == VALID || fault >= NO_MAP));
    maps++;
    return fault == NO_MAP ? NULL : &bank;
}
static int regmap_read(struct regmap *map, u16 offset, unsigned int *value)
{
    static const u16 expected[] = {
        0x310,0x330,0x3d0,0x460,0x470,0x000,0x100,0x200,0x030,0x130,0x230
    };
    static const unsigned words[] = {
        0xf0ffffff,0xffffff0f,0xf0ffffff,0x11ffffff,0xffffff11,
        0xffffbfff,0xffffbfff,0xffffffff,0xffffffff,0xffffffff,0xffffffff
    };
    assert(map == &bank && reads < 11 && expected[reads] == offset);
    *value = words[reads++];
    return fault == READ_FAIL && offset == 0x130 ? -1 : 0;
}
static int sysfs_create_file(struct kobject *root, struct attribute *a)
{
    assert(root == &dir && a->mode == 0400);
    files++;
    return 0;
}
'''

kernel_test = r'''
int main(void)
{
    char output[PAGE_SIZE];

    bl8000_touch_status_init(NULL);
    assert(!files);
    for (int test = VALID; test <= READ_FAIL; test++) {
        fault = (enum fault)test;
        maps = reads = files = 0;
        touch_gpio = NULL;
        touch_stage = "board";
        dt[TP].parent = dt + (fault == CHILD ? PIO : SPI);
        for (int i = 0; i < 5; i++)
            dt[ST+i].parent = dt + (fault == PIN_PARENT ? GPIO : PIO);
        bl8000_touch_status_init(&dir);
        assert(files == 1 && !touch_attr.store && !reads);
        for (int i = 0; i < NUM; i++) assert(!dt[i].refs);
        assert(touch_attr.show(&dir, &touch_attr, output) > 0);
        if (fault == VALID) {
            assert(maps == 1 && reads == 11);
            assert(!strcmp(output, "dt=ok bus=spi1 cs=0 max_hz=10000000 sample=gpio "
                           "irq14=0/0/0/1 reset25=0/1/1/1 avdd110=0/1/1/1 spi_mux=1/1/1/1\n"));
            fputs(output, stdout);
        } else if (fault == READ_FAIL) {
            assert(maps == 1 && reads == 10);
            assert(!strcmp(output, "dt=ok sample=none stage=read\n"));
        } else if (fault == NO_MAP) {
            assert(maps == 1 && !reads);
            assert(!strcmp(output, "dt=ok sample=none stage=regmap\n"));
        } else {
            assert(!maps && !reads);
            assert(strstr(output, "dt=reject sample=none stage=") == output);
        }
    }
    return 0;
}
'''

cli_guard = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static int checked_open(const char *path, int flags)
{
    assert(!strcmp(path, TEST_DIRECTORY));
    assert(flags == (O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
    return open(path,flags);
}
static int checked_openat(int dir, const char *path, int flags)
{
    assert(!strchr(path, '/') && strcmp(path, ".") && strcmp(path, ".."));
    assert((flags & O_ACCMODE) == O_RDONLY && (flags & O_NOFOLLOW));
    if (flags & O_DIRECTORY) {
        assert(flags == (O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
        assert(strcmp(path,"block") && strcmp(path,"bsg") && strcmp(path,"scsi_generic"));
        assert(!strstr(path,"494") && !strstr(path,"PRIVATE"));
    } else {
        struct stat st;

        assert(flags == (O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        assert(!strcmp(path,"state") || !strcmp(path,"type") ||
               !strcmp(path,"proc_name") || !strcmp(path,"touch"));
        assert(!fstatat(dir, path, &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode));
    }
    return openat(dir,path,flags);
}
#define open checked_open
#define openat checked_openat
'''

cli_main = r'''
int main(int argc, char **argv)
{
    assert(devices_cmd(NULL) == 2);
    return devices_cmd(argc == 2 ? argv[1] : "");
}
'''


def build(src, exe):
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wformat=2",
                    "-Werror", "-I", str(headers), "-x", "c", "-", "-o", str(exe)],
                   text=True, input=src, check=True)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    sysfs = root / "mock sysfs"
    kernel = root / "gpio"
    binary = root / "devices"
    stripped = '\n'.join(line for line in source.splitlines() if not line.startswith('#include '))
    build(preamble + stripped + kernel_test, kernel)
    sample = subprocess.run([kernel], capture_output=True, check=True).stdout
    build("#define TEST_DIRECTORY " + json.dumps(str(sysfs)) + "\n" +
          cli_guard + cli.replace('#define DEVICE_SYSFS "/sys"', '#define DEVICE_SYSFS TEST_DIRECTORY')
          + cli_main, binary)

    def invoke(cmd, expected=0):
        proc = subprocess.run([binary, cmd], capture_output=True, timeout=5)
        assert proc.returncode == expected, (cmd, proc.returncode, proc.stderr)
        assert b"PRIVATE" not in proc.stdout + proc.stderr
        return proc.stdout.decode()

    invoke("storage", 1)
    invoke("touch", 1)
    invoke("nonsense", 2)
    display = sysfs / "kernel/bl8000_display"
    display.mkdir(parents=True)
    touch = display / "touch"
    touch.write_bytes(sample)
    assert "spi_mux=1/1/1/1" in invoke("touch")
    for bad in (b"dt=reject sample=none stage=spi1\n",
                b"dt=ok sample=none stage=regmap\n",
                b"dt=ok sample=none stage=read\n", b"PRIVATE\n",
                b"dt=reject sample=none stage=PRIVATE\n",
                sample + b"PRIVATE\n", sample.rstrip() + b"\0PRIVATE\n",
                sample.replace(b"irq14=0/", b"irq14=0/2/"),
                sample.replace(b"avdd110=0/1/1/1", b"avdd110=0/1/1/2"),
                sample.replace(b"spi_mux=1/1/1/1", b"spi_mux=1/1/1/1/"),
                sample.rstrip(), b"A" * 256 + b"\n"):
        touch.write_bytes(bad)
        invoke("touch", 1)
    touch.unlink()
    secret = root / "foreign-file"
    secret.write_bytes(sample)
    touch.symlink_to(secret)
    invoke("touch", 1)
    touch.unlink()
    os.mkfifo(touch)
    invoke("touch", 1)

    ctl = sysfs / 'devices/platform/11270000.ufshci'
    ctl.mkdir(parents=True)
    status = invoke("storage", 1)
    assert "binding not confirmed" in status
    driver = ctl / "driver"
    driver.symlink_to('../../../bus/platform/drivers/PRIVATE')
    invoke("storage", 1)
    driver.unlink()
    driver.symlink_to('../../../bus/platform/drivers/ufshcd-mtk')
    assert "hosts=0" in invoke("storage", 1)
    host = ctl / "host7"
    host_attrs = host / "scsi_host/host7"
    host_attrs.mkdir(parents=True)
    (host_attrs / "state").write_text("running\n")
    proc_name = host_attrs / "proc_name"
    proc_name.write_text("usb-storage\n")
    assert "hosts=0" in invoke("storage", 1)
    proc_name.write_text("ufshcd\n")
    assert "general_luns=0" in invoke("storage")
    target = host / "target7:0:0"
    target.mkdir()
    for i in [0, 3, 7, 8, 49456, 49476, 49488]:
        lun = target / ("7:0:0:" + str(i))
        lun.mkdir()
        (lun / 'state').write_text("running\n")
        (lun / 'type').write_text("0\n")
        (lun / 'wwid').write_text("PRIVATE\n")
        (lun / 'model').write_text("PRIVATE\n")
        (lun / 'bsg').mkdir()
    (target / '7:0:0:3/block').mkdir()
    (target / '7:0:0:7/state').write_text('PRIVATE\n')
    (target / '7:0:0:7/type').write_text('0PRIVATE\n')
    (target / '7:0:0:6').symlink_to(target / '7:0:0:3')
    (target / '7:0:0:0/block').symlink_to(secret)
    (ctl / 'host1').symlink_to(host)
    (ctl / "host32").mkdir()
    report = invoke("storage")
    assert "host=7 state=running" in report and "hosts=1 general_luns=3" in report
    assert "lun=0 type=0 state=running block_dir=unknown" in report
    assert "lun=3 type=0 state=running block_dir=present" in report
    assert "lun=7 type=-1 state=unknown block_dir=absent" in report
    assert "lun=8" not in report and "lun=494" not in report
    proc_name.unlink()
    proc_name.symlink_to(secret)
    assert "hosts=0" in invoke("storage", 1)
    renamed = ctl.with_name('wrong-controller')
    ctl.rename(renamed)
    ctl.symlink_to(renamed)
    invoke("storage", 1)
    print("BL8000 DT validation, passive GPIO sampling, sysfs storage and redaction fixtures passed.")
