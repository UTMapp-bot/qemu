#!/usr/bin/env python3
"""
nested.py [BUILD]: all tests of nested virtualization that need no operating
system, for a Mac with an M3 or later. BUILD is the build directory of QEMU
(default: build). Takes about five minutes and ends with a summary.

    nested.py BUILD --disk debian.qcow2   also boots this arm64 Linux disk three
                                          times at EL2, with the firmware
    nested.py BUILD --tcg                 checks the tests, without the framework

SPDX-License-Identifier: GPL-2.0-or-later
"""
import argparse, json, os, shutil, socket, subprocess, sys, tempfile, time

ap = argparse.ArgumentParser()
ap.add_argument('build', nargs='?', default='build')
ap.add_argument('--disk')
ap.add_argument('--tcg', action='store_true')
opt = ap.parse_args()
here = os.path.dirname(os.path.abspath(__file__))
qemu = os.environ.get('QEMU', opt.build + '/qemu-system-aarch64').split()
tmp = tempfile.mkdtemp(prefix='nested')
serial = 0
results = []


class VM:
    def __init__(self, accel, args, incoming=None):
        global serial
        serial += 1
        base = f'{tmp}/{serial}'
        self.err = open(base + '.err', 'w+')
        self.text = ''
        accel = ('tcg,thread=multi' if opt.tcg else 'hvf,kernel-irqchip=on' + accel)
        cmd = qemu + ['-M', 'virt,virtualization=on,gic-version=3,highmem-ecam=off',
                      '-accel', accel, '-cpu', 'cortex-a72' if opt.tcg else 'host',
                      '-display', 'none', '-monitor', 'none', '-nic', 'none',
                      '-chardev', f'socket,id=s,path={base}.ser,server=on,wait=off',
                      '-serial', 'chardev:s',
                      '-qmp', f'unix:{base}.qmp,server=on,wait=off'] + args
        cmd += ['-incoming', incoming] if incoming else ['-S']
        self.p = subprocess.Popen(cmd, stderr=self.err, stdin=subprocess.DEVNULL)
        self.ser = self.connect(base + '.ser')
        self.qmp = self.connect(base + '.qmp').makefile('rw')
        self.qmp.readline()
        self.cmd('qmp_capabilities')
        if not incoming:
            self.cmd('cont')

    def connect(self, path):
        for _ in range(100):
            s = socket.socket(socket.AF_UNIX)
            try:
                s.connect(path)
                return s
            except OSError:
                s.close()
                if self.p.poll() is not None:
                    break
                time.sleep(0.1)
        raise RuntimeError('QEMU does not start: ' + self.errors())

    def errors(self):
        self.err.seek(0)
        return '\n'.join(l for l in self.err.read().split('\n')
                         if l and 'terminating on signal 15' not in l)

    def cmd(self, name, **args):
        self.qmp.write(json.dumps({'execute': name, 'arguments': args}) + '\n')
        self.qmp.flush()
        while True:
            line = self.qmp.readline()
            if not line:
                raise RuntimeError('QEMU has ended: ' + self.errors())
            r = json.loads(line)
            if 'error' in r:
                raise RuntimeError(r['error']['desc'])
            if 'return' in r:
                return r['return']

    def line(self, timeout):
        """The next line of the guest, or None"""
        end = time.time() + timeout
        while '\n' not in self.text:
            self.ser.settimeout(max(0.01, end - time.time()))
            try:
                data = self.ser.recv(4096)
            except socket.timeout:
                return None
            except OSError:
                data = b''
            if not data:
                line, self.text = self.text, ''
                return line or None
            self.text += data.decode('latin1')
        line, self.text = self.text.split('\n', 1)
        return line.strip('\r')

    def go(self):
        self.ser.sendall(b'x')

    def close(self):
        """Returns whether QEMU could be ended in the usual way"""
        if self.p.poll() is None:
            self.p.terminate()
        try:
            self.p.wait(10)
            return True
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
            return False


def picture_ok(vm, color):
    """Whether the display shows only this color"""
    name = tmp + '/shot.ppm'
    vm.cmd('screendump', filename=name, device='d1')
    with open(name, 'rb') as f:
        data = f.read()
    pixels = data[-640 * 480 * 3:]
    return data.startswith(b'P6') and pixels == color.to_bytes(3, 'big') * (640 * 480)


def migrate(vm, accel, args):
    """Migrates three times while the guest writes, returns the last VM"""
    for i in range(3):
        path = f'unix:{tmp}/mig{serial}'
        new = VM(accel, args, path)
        vm.cmd('migrate-set-parameters', **{'max-bandwidth': 1 << 32, 'downtime-limit': 300})
        vm.cmd('migrate', uri=path)
        start = time.time()
        while True:
            r = vm.cmd('query-migrate')
            if r['status'] in ('completed', 'failed'):
                break
            if time.time() - start > 30:
                vm.cmd('migrate-set-parameters', **{'downtime-limit': 20000})
            time.sleep(0.2)
        print(f"        migration {i + 1}: {r['status']}, {r.get('total-time')} ms, "
              f"{r['ram']['dirty-sync-count']} rounds", flush=True)
        vm.close()
        vm = new
        time.sleep(1)
    return vm


def bare(accel):
    args = ['-m', '256', '-smp', '2', '-device', 'bochs-display,id=d1,addr=1',
            '-device', 'bochs-display,id=d2,addr=2', '-kernel', here + '/nested.elf']
    vm = VM(accel, args)
    result, wrong, frames, after = 'no result', [], 0, 'did not begin'
    while True:
        line = vm.line(25)
        if line is None:
            if result == 'no result':
                result = 'stopped after the last line above'
            break
        if line.startswith('HOST'):
            what, value = line.split()[1], int(line.split()[2], 16)
            if what == 'frame':
                frames += 1
                if not picture_ok(vm, value & 0xffffff):
                    wrong.append(frames)
            elif what == 'migrate':
                print(f"{'FAILED  ' if wrong else 'ok      '}display of what the guest writes, "
                      f"{frames} pictures" + (f', wrong: {wrong}' if wrong else ''), flush=True)
                vm = migrate(vm, accel, args)
            vm.go()
            continue
        print(line, flush=True)
        if line.startswith('RESULT'):
            result, after = line.split()[1], 'stops here, as known'
        if line.startswith(('ok      after: undefined register in', 'FAILED  after: undefined register in')):
            after = 'comes back'
    if wrong:
        result = 'FAILED'
    ended = vm.close()
    err = vm.errors()
    if err:
        print('QEMU says: ' + err)
    return result, f'register that is not trapped: {after}' + ('' if ended else '; QEMU had to be killed')


def linux(n):
    disk = f'{tmp}/disk'
    subprocess.check_call([opt.build + '/qemu-img', 'create', '-q', '-f', 'qcow2', '-F', 'qcow2',
                           '-b', os.path.abspath(opt.disk), disk])
    with open(f'{tmp}/vars', 'wb') as f:
        f.truncate(64 << 20)
    fw = os.environ.get('FIRMWARE', opt.build + '/pc-bios/edk2-aarch64-el2-code.fd')
    vm = VM('', ['-m', '4096', '-smp', '4',
                 '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={fw}',
                 '-drive', f'if=pflash,format=raw,unit=1,file={tmp}/vars',
                 '-drive', f'file={disk},if=virtio,format=qcow2'])
    start, el2, login = time.time(), False, False
    while time.time() - start < 180 and not login:
        line = vm.line(1)
        text = (line or '') + vm.text
        el2 = el2 or 'started at EL2' in text
        # Debian's image asks for a password and more when it is new.
        login = 'login:' in text or 'Press any key to proceed' in text
    print(f"start {n}: {'login or first setup' if login else 'no login'} after {time.time() - start:.0f} s, "
          f"EL2 {'seen' if el2 else 'not seen (needs the kernel messages on the serial port)'}")
    vm.close()
    if vm.errors():
        print('QEMU says: ' + vm.errors())
    os.unlink(disk)
    return login


try:
    for accel in ('', ',ipa-granule-size=4096'):
        if opt.tcg and accel:
            continue
        name = 'nested.elf' + (', pages of 4 KiB' if accel else '')
        print(f'### {name}', flush=True)
        try:
            results.append((name,) + bare(accel))
        except Exception as e:
            results.append((name, 'FAILED', str(e)))
        print()
    if opt.disk:
        print('### Linux at EL2 with the firmware', flush=True)
        good = sum(linux(i + 1) for i in range(3))
        results.append(('Linux at EL2 with the firmware', 'passed' if good == 3 else 'FAILED', f'{good} of 3 starts'))
        print()
    print('### SUMMARY')
    subprocess.call(['sw_vers', '-productVersion'])
    subprocess.call(['sysctl', '-n', 'machdep.cpu.brand_string'])
    for r in results:
        print(f'{r[0]:36} {r[1]:10} {r[2]}')
finally:
    shutil.rmtree(tmp, ignore_errors=True)
sys.exit(any(r[1] != 'passed' for r in results))
