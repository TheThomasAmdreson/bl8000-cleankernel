# SPDX-License-Identifier: GPL-2.0-only
"""Exercise only a temporary sysfs and a logging ip stub."""
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory

root = Path(__file__).resolve().parent
script = root.parent / 'arch-link.sh'
source = script.read_text()
run(['/bin/bash', '-n', str(script)], check=True)
print('Bash syntax: OK')

with TemporaryDirectory() as tmp:
    w = Path(tmp)
    sys = w / 'sys'
    net = sys / 'class/net'
    net.mkdir(parents=True)
    usb = sys / 'bus/usb'
    for driver in ['cdc_ether', 'cdc_ncm', 'rndis_host']:
        (usb / 'drivers' / driver).mkdir(parents=True)
    host = w / 'arch-link.sh'
    fakeip = w / 'mock-ip'
    assert source.count('sys=/sys ip=/usr/bin/ip ') == 1
    transformed = source.replace('sys=/sys ip=/usr/bin/ip ', f'sys="{sys}" ip="{fakeip}" ')
    assert '/usr/bin/ip' not in transformed and 'sudo' not in transformed
    host.write_text(transformed)
    fakeip.write_text('''#!/bin/bash
echo "$*" >> trace
case "$*" in
    "-o -4 address show") if [[ "${STATE-}" == error ]]; then exit 7; fi; printf "%s\\n" "$STATE";;
    "-brief -4 address show dev "*) echo "fake summary";;
    "link set dev "*|" -4 address "*|"-4 address "*) ;;
    *) exit 99;;
esac
''')
    fakeip.chmod(0o700)
    (w / 'cat').symlink_to('/bin/cat')

    def device(name, driver, mac='02:42:4c:80:00:01', bus='usb'):
        p = sys / 'devices' / name
        pdev = p/'1-1:1.0'
        cls = pdev/'net'/name
        cls.mkdir(parents=True)
        (p/'subsystem').symlink_to(sys/'bus'/bus)
        (p/'idVendor').write_text('1d6b\n')
        (p/'serial').write_text('BL8000LINUX')
        (p/'idProduct').write_text('0104\n')
        (pdev/'driver').symlink_to(usb/'drivers'/driver)
        (cls/'device').symlink_to(pdev)
        (cls/'address').write_text(mac+'\n')
        (net/name).symlink_to(cls)

    def case(name, argv, status=0, writes=(), state='', needle=''):
        trace = w / 'trace'
        trace.write_text('')
        r = run(['/bin/bash', str(host), *argv], env={'PATH': str(w), 'STATE': state},
                cwd=w, capture_output=True, text=True)
        cmd = trace.read_text().splitlines()
        actual = [c for c in cmd if c != '-o -4 address show' and not c.startswith('-brief -4 address show dev ')]
        assert r.returncode==status and actual==list(writes) and needle in r.stdout+r.stderr, (name,cmd,r)
        if status and status != 7 and not state:
            assert not cmd, (name,cmd)
        print('OK',name)
        return r.stdout

    case('empty',[],1,needle='Нет USB')
    case('usage',['--help'],needle='INTERFACE')
    case('action',['add'],2)
    case('too many',['up','foo','bad'],2)
    device('enx1234','cdc_ncm')
    device('wifi','cdc_ncm',bus='pci')
    device('wrong','rndis_host')
    device('eth0','cdc_ether',mac='00:00:00:00:00:00')
    for iface in ['wifi','wrong','eth0','../net/enx1234','/sys/class/net/enx1234','enx1234/','*','', '-4','enx1234\n','enx1234; touch file']:
        case('invalid '+repr(iface),['up',iface],1)
    message = case('show',[],needle='StrictHostKeyChecking=ask')
    assert 'StrictHostKeyChecking=yes' in message and 'enx1234' in message and 'UserKnownHostsFile=' in message
    wrapper=message[message.index('kh=$('):]
    run(['/bin/bash','-n'], input=wrapper, text=True, check=True)
    case('set',['up'],writes=['link set dev enx1234 up','-4 address add 192.168.77.1/30 dev enx1234'])
    ours='17: enx1234    inet 192.168.77.1/30 scope global enx1234'
    other='17: enx1234    inet 192.168.78.1/30 scope global enx1234'
    case('repeat',['up'],writes=['link set dev enx1234 up'],state=ours)
    case('unset',['down'],writes=['-4 address del 192.168.77.1/30 dev enx1234'],state=ours+'\n'+other)
    case('already unset',['down'],state=other)
    case('prefix mismatch',['down'],1,state=ours.replace('/30','/24'))
    case('secondary',['down'],1,state=ours+'\n'+ours.replace('.1/30','.2/30'))
    case('address collision',['up'],1,state=ours.replace('enx1234','wifi'))
    case('overlapping LAN',['up'],1,state='3: eth3 inet 192.168.77.154/24')
    case('overlapping VPN',['up'],1,state='4: vpn0 inet 192.168.0.10/16')
    case('host address',['up'],1,state='5: tun0 inet 192.168.77.2/32')
    case('narrow LAN',['up'],writes=['link set dev enx1234 up','-4 address add 192.168.77.1/30 dev enx1234'],state='4: eth4 inet 192.168.77.64/26')
    (sys/'devices/enx1234/serial').write_text('other')
    case('wrong serial',['up'],1)
    (sys/'devices/enx1234/serial').write_text('BL8000LINUX')
    case('read failed',['up'],7,state='error')
    device('usb0','cdc_ether')
    case('multiple',['up'],1,needle='Укажите интерфейс явно')
    case('chosen ECM',['up','usb0'],writes=['link set dev usb0 up','-4 address add 192.168.77.1/30 dev usb0'])
    case('chosen NCM',['show','enx1234'],needle='enx1234')
print('Finished (mock sysfs and fake ip only)')
