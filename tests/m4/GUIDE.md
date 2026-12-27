# Testing the QEMU integration on an M4 Pro

All development and testing so far was on an M2 Max. The M4 Pro can answer what that Mac cannot. Do the tests in this order:

| Test | Question |
| --- | --- |
| 1. x86 engine | Does it start on an M4, keep the right time, and calculate correctly? |
| 2. Nested virtualization | Does it work at all? The M2 Max does not have it |
| 3. Ordinary arm64 guests | Does anything break with the M4’s newer processor features? |
| 4. QEMU’s own tests | Are there failures that the M2 Max does not have? |

Tests 1 and 2 matter most. The commands below have not been run together on another Mac. If one is wrong, note it and carry on.

## Second round

The first round on an M4 Pro (macOS 15.6, 26 December 2026) found that ordinary
arm64 guests and the x86 engine work, and that nested virtualization does not.
Two faults of QEMU are fixed since: the abort at the start with macOS 15
(`MDCR_EL2`), and the abort when a guest is paused or saved after a guest of its
own has run (`AFSR1_EL1`). What is left to do:

1. 2b as described, but with Linux started by `-kernel`, `-initrd` and `-append`
   instead of `-bios`: the firmware hangs at EL2 with macOS 15. No patch should
   be needed now.
2. 2c: with an inner guest running, pause for 60 s and continue, five times,
   then `savevm`, `quit`, `-loadvm`, three times.
3. A snapshot of an ordinary arm64 guest, once, as a check that nothing broke.
4. If the Mac may sleep: the last line of the table in 1c.
5. If there is a Mac with an M3 or later and macOS 26 or 27: 2a. It decides
   whether the remaining faults, which are in Hypervisor.framework, are gone.

## Third round

QEMU now goes around the two faults of Hypervisor.framework that nested
virtualization ran into. NESTED.md says what to run; it replaces 2a and 2b.

## Get it and build it

The branch `testing/nested-fix` is `integrate/all` plus the folder `tests/m4` with test programs. It needs macOS 15 or later, and glib, pixman and libslirp.

```bash
git clone --branch testing/nested-fix https://github.com/UTMapp-bot/qemu.git qemu-m4
cd qemu-m4
ls tests/m4                     # the test programs and this guide
./configure --target-list=aarch64-softmmu,x86_64-softmmu --enable-slirp
make -j$(sysctl -n hw.ncpu)
```

In an existing QEMU checkout:

```bash
git remote add utmbot https://github.com/UTMapp-bot/qemu.git
git fetch utmbot testing/nested-fix && git checkout -b m4 FETCH_HEAD
```

The build signs the programs for Apple’s hypervisor by itself. Run all commands below in the source folder.

The Linux tests need two disks. Both images log in as `root` without a password; if the first start asks for one, set one. Your own Linux guests work as well.

```bash
U=https://cloud.debian.org/images/cloud/trixie/latest
curl -Lo amd64.qcow2 $U/debian-13-nocloud-amd64.qcow2
curl -Lo arm64.qcow2 $U/debian-13-nocloud-arm64.qcow2
build/qemu-img resize amd64.qcow2 +20G
build/qemu-img resize arm64.qcow2 +20G
```

In each guest, once:

```bash
apt update && apt install -y cloud-guest-utils stress-ng gcc 7zip
growpart /dev/vda 1; resize2fs /dev/vda1
```

## Test 1: the x86 engine

The engine is `-accel tcg,hybrid=on`. It has never run on an M3 or later, where it uses other floating-point code (FEAT_AFP).

### 1a. The clock

macOS gives a program a counter of 24 MHz if it has the entitlement for virtual
machines, as QEMU does, and one of 1 GHz on an M3 or later if it does not. The
engine needs the first. If QEMU prints `hybrid=on has no effect`, the engine is
not running: skip the rest of test 1 and report the message.

### 1b. Without an operating system

```bash
build/tests/unit/test-hvdbt-translate
build/tests/unit/test-hvdbt-write-span

for n in 1 2; do
  build/qemu-system-x86_64 -accel tcg,hybrid=on -cpu max -smp $n -m 256 \
    -display none -monitor none -serial none -no-reboot \
    -device isa-debugcon,chardev=o -chardev stdio,id=o \
    -device isa-debug-exit,iobase=0xf4,iosize=0x4 -kernel tests/m4/paging.elf
done

for seed in 1 2 3 4 5; do tests/m4/random.sh 4000 $seed; done
```

- `paging.elf` must say `0 failures` both times.
- `random.sh` runs the same random instructions in the emulator and in the engine. Send its whole output. A few differences are known: the choice of NaN in FMA, x87 flags, and the order of faults in CMPS. **Class 8 is the important one on an M4:** it covers SSE and AVX with other rounding modes. The first round had up to 11 differences per class, and only the x87 status in class 5 (50 to 62).

### 1c. Linux

Run this with `-smp` 1, 4 and 8, then once without `,hybrid=on` to compare.

```bash
build/qemu-system-x86_64 -accel tcg,thread=multi,hybrid=on -M q35 -cpu Skylake-Client \
  -smp 4 -m 4096 -drive file=amd64.qcow2,if=virtio -nic user,model=virtio-net-pci -nographic
```

| Check | How | Right |
| --- | --- | --- |
| Time | `date; sleep 30; date` against a watch | 30 seconds |
| Stability | `stress-ng --cpu 4 --vm 4 --fork 4 --switch 4 --verify -t 10m` | no errors |
| Kernel | `dmesg \| grep -iE "oops\|BUG:\|lockup"` | nothing |
| Speed | `7z b 1 -mmt1`, with and without the engine | about 3 times faster |
| Snapshot | Ctrl-A C, `savevm t1`, `quit`; start again with `-loadvm t1` | goes on where it was |
| Mac asleep | let the Mac sleep for 5 minutes during stress | guest goes on, no lockup |

If you have a Windows 10 or 11 disk for x64, start it with the engine too. No installed Windows newer than 7 has been tried.

## Test 2: nested virtualization

This runs a virtual machine inside a virtual machine. So far it was only checked in emulation.

### 2a. Without an operating system

```bash
M="-M virt,virtualization=on,gic-version=3 -cpu host"
for a in hvf,kernel-irqchip=on hvf,kernel-irqchip=on,ipa-granule-size=4096; do
  build/qemu-system-aarch64 $M -accel $a -m 256 -display none -monitor none \
    -serial stdio -kernel tests/m4/nested.elf
done
```

Both must end with `RESULT  passed`.

- **If** `flash commands in the guest (stage 2 unmaps are seen)` **fails:** stop test 2 and report it. Nested virtualization must then not be used together with GPU acceleration.
- **If it stops after** `now with WFI`: press Ctrl-C and report the last line.

### 2b. Linux as the outer guest

```bash
build/qemu-system-aarch64 -M virt,virtualization=on,gic-version=3 -accel hvf,kernel-irqchip=on \
  -cpu host -smp 4 -m 8192 -bios build/pc-bios/edk2-aarch64-code.fd \
  -drive file=arm64.qcow2,if=virtio -nic user,model=virtio-net-pci -nographic
```

`dmesg | grep -iE "EL2|hyp mode|kvm"` must show that the CPUs started at EL2, and `/dev/kvm` must exist. Restart the guest three times.

### 2c. A guest inside it

In the outer guest:

```bash
apt install -y qemu-system-arm qemu-efi-aarch64 curl
curl -Lo inner.qcow2 https://cloud.debian.org/images/cloud/trixie/latest/debian-13-nocloud-arm64.qcow2
qemu-system-aarch64 -accel kvm -cpu host -M virt,gic-version=3 -smp 2 -m 2048 \
  -bios /usr/share/qemu-efi-aarch64/QEMU_EFI.fd \
  -drive file=inner.qcow2,if=virtio -nic user,model=virtio-net-pci -nographic
```

In the inner guest, install `stress-ng` and run `stress-ng --vm 2 --cpu 2 --verify -t 10m`. While it runs, use the outer QEMU’s monitor (Ctrl-A C):

1. `stop`, wait a minute, `cont`; ten times. The clocks of both guests must go on.
2. `savevm n1`, `quit`, start again with `-loadvm n1`; five times. First without the inner guest, then with it.

Ctrl-A reaches the outer QEMU first. To send it to the inner one, press Ctrl-A twice.

## Test 3: ordinary arm64 guests

Use the command from 2b without `virtualization=on,`, and with `-smp 8`.

1. Start it ten times. It must reach the login each time.
2. `grep -o -w -E "sme|sme2" /proc/cpuinfo | sort | uniq -c` shows whether the guest gets the M4’s matrix unit (SME). Debian’s own kernel is built without it; the one from trixie-backports has it.
3. `stress-ng --cpu 8 --vm 4 --matrix 4 --verify -t 10m` must end without errors.
4. While `while sleep 1; do date; done` runs: `stop`, wait, `cont`, and `savevm`, `quit`, `-loadvm`; five times each. The seconds must go on.
5. If the guest has SME, repeat one snapshot while a program is using it. This is the only path here that an M2 cannot reach.

## Test 4: QEMU’s own tests

```bash
cd build
pyvenv/bin/meson test --suite unit --suite qtest-aarch64 --suite qtest-x86_64
```

`test-error-report` and `qtest-aarch64/bios-tables-test` fail on the M2 Max too, also in unmodified `utm-edition`. `readconfig-test` can time out when QEMU is built with SPICE. Report anything else, with `build/meson-logs/testlog.txt`.

## What to send back

First the output of `sw_vers` and `sysctl -n machdep.cpu.brand_string`. Then for each test: passed, failed or skipped, and the output of whatever failed. For a crash, add the report from `~/Library/Logs/DiagnosticReports`.

| Result | What it decides |
| --- | --- |
| Test 1 passes | One of the two conditions for offering the engine is met; the other is a review by a second person |
| Test 1 fails | The engine stays off, at least on such Macs |
| Tests 2a to 2c pass | UTM can offer nested virtualization for Linux guests |
| Only 2a passes | Nested virtualization stays unavailable in UTM |
| Test 3 fails | `integrate/all` must be fixed before it is merged, as it affects every arm64 VM on such Macs |
