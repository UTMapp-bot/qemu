# Nested virtualization: what to run on an M3 or later

Needs macOS 15 or later, the build of this branch, and Python 3 (the one of Xcode is enough).

```bash
tests/m4/nested.py build                       # about 5 minutes, or less
tests/m4/nested.py build --disk arm64.qcow2    # also boots Linux with the firmware three times
```

The disk is not changed. Send back the whole output, not only the summary.

| Line | Meaning |
| --- | --- |
| `RESULT  passed` | everything works, with this exception: |
| `KNOWN   EL1 virtual timer interrupt at EL2` | expected on macOS 15.6 and 27.0. The framework does this; the firmware goes around it |
| `FAILED  memory replaced and removed ...` | the flush does not work: do not use nested virtualization |
| `FAILED  display ...` or `FAILED  nothing is lost by migration` | the same for write protection |
| `hvf: the guest is stopped, as its nested guests ...` | the flush itself failed: also send this message |
| nothing after `after: may stop here` | expected on some versions: the framework does not come back from this register. QEMU is then ended by force |

`us for ...` lines are times in microseconds. "taking memory away" is one flash command, including the flush.

By hand, if there is time, with the disk from GUIDE.md:

1. 2b of GUIDE.md with `-bios build/pc-bios/edk2-aarch64-el2-code.fd`. It must reach the login.
2. 2c, and with the inner guest under `stress-ng --vm 2 --verify` a live migration of the outer guest:
   start the same command again with `-incoming tcp:127.0.0.1:4444`, then `migrate -d tcp:127.0.0.1:4444` in the first monitor.
   stress-ng in the inner guest must report no failures.
