#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host fixtures for the MT6877 USB link and MT6360 charge state diagnostics.

Run from the Alpine tests directory or next to a staged tree/. No actual
USB, sysfs, I2C, host drivers, or target execution is involved.
"""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
tree = here / "tree"
if not tree.is_dir():
    tree = here.parents[4]


def section(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


power = (tree / "drivers/power/supply/mt6360_bc12.c").read_text()
header = (tree / "drivers/usb/mtu3/mtu3.h").read_text()
link = (tree / "drivers/usb/mtu3/mtu3_mt6877.c").read_text()
def c_function(text, signature):
    start = text.index(signature)
    return text[start:text.index("\n}\n", start) + 3]


charge = c_function(power, "static ssize_t chg_state_show(")
cable = c_function(power, "static ssize_t cable_state_show(")
assert "__ATTR_RO_MODE(cable_state, 0400)" in power
assert "mt6360_pmu_reg_" not in cable
assert "__ATTR_RO_MODE(chg_state, 0400)" in power
assert "__ATTR_RO_MODE(link_state, 0400)" in link
assert charge.count("mt6360_pmu_reg_read(") == 1
assert "MT6360_CHG_CTRL1" not in charge and "update_bits" not in charge
assert "CHG_STATUS" not in section(power, "static enum power_supply_property mt6360_bc12_props[]",
                                  "static enum power_supply_usb_type mt6360_bc12_usb_types[]")
assert power.index("devm_device_add_group") > power.index("devm_power_supply_register")
register = section(link, "int ssusb_role_sw_register(", "void ssusb_role_sw_unregister(")
source = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <sys/types.h>

typedef uint32_t u32;
struct kobject { int placeholder; };
struct device { void *data; struct kobject kobj; };
struct device_attribute;
#define PAGE_SIZE 4096
#define dev_get_drvdata(dev) ((dev)->data)
#define dev_to_ssusb(dev) dev_get_drvdata(dev)
#define scnprintf snprintf
#define mutex_lock(p) assert(!pthread_mutex_lock(p))
#define mutex_unlock(p) assert(!pthread_mutex_unlock(p))
#define spin_lock_init(p) assert(!pthread_mutex_init(p, NULL))
#define spin_lock(p) mutex_lock(p)
#define spin_unlock(p) mutex_unlock(p)
#define READ_ONCE(v) (v)
struct mt6360_bc12 {
    pthread_mutex_t lock;
    bool removing, attach, online;
    int type, detected;
    void *pmu;
};
static int raw_value, transfers;
static int mt6360_pmu_reg_read(void *pmu, int reg)
{
    struct mt6360_bc12 *bc = pmu;
    assert(reg == 0x4a && !bc->removing);
    assert(pthread_mutex_trylock(&bc->lock) == EBUSY);
    ++transfers;
    return raw_value;
}
""" + section(power, "#define MT6360_CHG_STATUS", "#define MT6360_CHRDET_STATUS") + charge + cable + r"""
enum usb_role { USB_ROLE_NONE, USB_ROLE_HOST, USB_ROLE_DEVICE };
""" + section(header, "struct ssusb_link_snapshot {", "\n\n/**") + r"""
struct ssusb_mtk {
    struct device *dev;
    enum usb_role role;
    bool phys_on, clks_on, initial_host, is_host;
    pthread_mutex_t snapshot_lock;
    struct ssusb_link_snapshot snapshot;
    struct device *role_sw;
};
static struct device dev;
static struct ssusb_mtk controller;
static char latest[PAGE_SIZE];
static int reports, errors, start_error, group_error;
static void sysfs_notify(struct kobject *obj, const char *dir, const char *name);
""" + c_function(link, "static void ssusb_publish_link(") + c_function(link, "static ssize_t link_state_show(") + r"""
static void sysfs_notify(struct kobject *obj, const char *dir, const char *name)
{
    assert(obj == &dev.kobj && !dir && !strcmp(name, "link_state"));
    assert(link_state_show(&dev, NULL, latest) > 0);
    ++reports;
}
static void ssusb_role_leave(struct ssusb_mtk *s)
{
    char buf[PAGE_SIZE];
    s->role = USB_ROLE_NONE;
    s->phys_on = false;
    s->clks_on = false;
    if (reports) {
        assert(link_state_show(&dev, NULL, buf) > 0);
        assert(!strcmp(buf, latest)); /* No partial transition published. */
    }
}
static int ssusb_role_enter(struct ssusb_mtk *s, enum usb_role role)
{
    if (start_error)
        return start_error;
    s->role = role;
    s->phys_on = s->clks_on = true;
    s->is_host = role == USB_ROLE_HOST;
    return 0;
}
""" + section(link, "static int ssusb_role_sw_set(", "int ssusb_role_sw_register(") + r"""
struct usb_role_switch_desc {
    int (*set)(struct device *, enum usb_role);
    enum usb_role (*get)(struct device *);
    bool allow_userspace_control;
};
#define IS_ERR(ptr) (!(ptr))
#define PTR_ERR(ptr) (-ENODEV)
#define dev_warn(d, ...) do { assert((d) == &dev); errors++; } while (0)
#define usb_role_switch_set_role(d,r) ssusb_role_sw_set(d,r)
static const int ssusb_diag_group;
static struct device *usb_role_switch_register(struct device *d, struct usb_role_switch_desc *desc)
{
    assert(desc->set == ssusb_role_sw_set && desc->get == ssusb_role_sw_get);
    return d;
}
static int devm_device_add_group(struct device *d, const int *group)
{
    assert(d == &dev && group == &ssusb_diag_group);
    return group_error;
}
""" + register + r"""
static void *read_link(void *arg)
{
    struct device *d = arg;
    char buf[PAGE_SIZE], role[12];
    unsigned int phys, clocks, count;
    int error;
    for (unsigned int i = 0; i < 2500; i++) {
        assert(link_state_show(d, NULL, buf) > 0);
        assert(sscanf(buf, "role=%11s phys=%u clocks=%u transitions=%u error=%d",
                      role, &phys, &clocks, &count, &error) == 5);
        assert(phys == clocks && phys == (unsigned int)(strcmp(role, "none") != 0));
        assert(count >= 5 && error == 0);
    }
    return NULL;
}
int main(void)
{
    static const char * const names[] = { "ready", "progress", "done", "fault" };
    struct mt6360_bc12 bc = { .lock = PTHREAD_MUTEX_INITIALIZER };
    char buf[PAGE_SIZE], expected[PAGE_SIZE];
    pthread_t reader;
    assert(chg_state_show(&dev, NULL, buf) == -ENODEV);
    assert(link_state_show(&dev, NULL, buf) == -ENODEV);
    dev.data = &bc;
    bc.pmu = &bc;
    for (int i = 0; i < 256; i++) {
        raw_value = i;
        snprintf(expected, sizeof(expected), "state=%s code=%d raw=%02x\n", names[i >> 6], i >> 6, i);
        assert(chg_state_show(&dev, NULL, buf) == (ssize_t)strlen(expected));
        assert(!strcmp(buf, expected) && transfers == i + 1);
    }
    raw_value = -EIO;
    assert(chg_state_show(&dev, NULL, buf) == -EIO && transfers == 257);
    bc.attach = bc.online = true;
    bc.detected = 1;
    bc.type = 2;
    assert(cable_state_show(&dev, NULL, buf) > 0);
    assert(!strcmp(buf, "attach=1 online=1 detected=1 type=2\n"));
    bc.detected = -EIO;
    snprintf(expected, sizeof(expected), "attach=1 online=1 detected=%d type=2\n", -EIO);
    assert(cable_state_show(&dev, NULL, buf) > 0);
    assert(!strcmp(buf, expected) && transfers == 257);
    bc.removing = true;
    assert(cable_state_show(&dev, NULL, buf) == -ENODEV && transfers == 257);
    assert(chg_state_show(&dev, NULL, buf) == -ENODEV && transfers == 257);
    assert(!pthread_mutex_destroy(&bc.lock));

    dev.data = &controller;
    controller.dev = &dev;
    controller.is_host = true;
    group_error = -ENOMEM;
    assert(!ssusb_role_sw_register(&controller) && errors == 1);
    assert(!strcmp(latest, "role=none phys=0 clocks=0 transitions=1 error=0\n"));
    assert(!ssusb_role_sw_set(&dev, USB_ROLE_DEVICE));
    assert(!strcmp(latest, "role=device phys=1 clocks=1 transitions=2 error=0\n"));
    assert(!ssusb_role_sw_set(&dev, USB_ROLE_DEVICE));
    assert(ssusb_role_sw_set(&dev, (enum usb_role)99) == -EINVAL);
    assert(reports == 2);
    start_error = -EIO;
    assert(ssusb_role_sw_set(&dev, USB_ROLE_HOST) == -EIO);
    snprintf(expected, sizeof(expected), "role=none phys=0 clocks=0 transitions=3 error=%d\n", -EIO);
    assert(!strcmp(latest, expected));
    start_error = 0;
    assert(!ssusb_role_sw_set(&dev, USB_ROLE_HOST));
    assert(!strcmp(latest, "role=host phys=1 clocks=1 transitions=4 error=0\n"));
    assert(!ssusb_role_sw_set(&dev, USB_ROLE_NONE) && reports == 5);
    assert(!pthread_create(&reader, NULL, read_link, &dev));
    for (int i = 0; i < 2500; i++) {
        assert(!ssusb_role_sw_set(&dev, i & 1 ? USB_ROLE_NONE : USB_ROLE_DEVICE));
    }
    assert(!pthread_join(reader, NULL));
    assert(reports == 2505 && controller.snapshot.transitions == 2505);
    assert(!pthread_mutex_destroy(&controller.snapshot_lock));
    puts("MT6360 256 codes, cached cable state, refusal/error and MTU3 snapshot/notification fixtures passed.");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'usb-diag'
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-O2", "-Wall", "-Wformat=2", "-Werror", "-pthread",
                    "-x", "c", "-", "-o", str(exe)], text=True, input=source, check=True)
    subprocess.run([exe], check=True, timeout=30)
