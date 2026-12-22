# Linux PCIe Driver Labs

Hands-on Linux kernel driver experiments using the QEMU EDU PCI device. The project explores how the Linux PCI subsystem interacts with device registers, interrupts, and DMA, from device discovery through asynchronous I/O and error recovery.

QEMU provides a reproducible virtual hardware environment without requiring a physical PCIe endpoint. The emphasis is on understanding driver mechanisms, validating behavior, and documenting the hardware/software interface rather than benchmarking real PCIe link performance.

## Lab environment

| Component | Configuration |
| --- | --- |
| Host | Windows 11 / WSL2 Ubuntu |
| Virtual platform | QEMU x86_64, Q35 machine |
| Guest | Alpine Linux 3.24.4 |
| Test device | QEMU EDU (`1234:11e8`) |
| Device resources | 1 MiB MMIO BAR0, MSI, DMA engine |
| Driver | Out-of-tree Linux kernel module written in C |

## Experiments

| Lab | Topics | Implementation |
| --- | --- | --- |
| [01 — Device Enumeration](labs/01-device-enumeration/) | PCI ID matching, probe/remove, BAR0 mapping, MMIO verification, MSI, asynchronous factorial operation, sysfs | [edu_demo.c](labs/01-device-enumeration/edu_demo.c) |
| [02 — BAR/MMIO and DMA](labs/02-bar-mmio/) | Extended MMIO driver, coherent DMA, interrupt-driven completion, loopback validation, missing-interrupt fault injection and recovery | [edu_demo_v2.c](labs/02-bar-mmio/edu_demo_v2.c) |

Both labs are versions of the same educational device driver, not two modules intended to bind the device simultaneously.

### Observed results

An earlier guest run successfully demonstrated:

| Check | Observed value |
| --- | --- |
| PCI discovery | `00:03.0`, vendor/device ID `1234:11e8` |
| BAR0 size | 1 MiB |
| MSI allocation | Linux IRQ 27 |
| Factorial result through sysfs | `120` (5!) |

PCI bus addresses and Linux IRQ numbers may change between boots or VM configurations.

The second driver also implements a 128-byte RAM → device → RAM DMA loopback, completion interrupts with bounded waits, a missing-interrupt test, and recovery handling. These paths are present in the source; the above table reports only the available verified run results, not a completed DMA validation report.

## Repository layout

```text
linux-pcie-driver-labs/
├── labs/
│   ├── 01-device-enumeration/
│   │   └── edu_demo.c
│   └── 02-bar-mmio/
│       └── edu_demo_v2.c
├── scripts/
│   └── start.sh
└── README.md
```

## Quick start

### 1. Prepare the QEMU guest

Clone this repository on your Linux host:

```bash
git clone https://github.com/papaya213/linux-pcie-driver-labs.git
cd linux-pcie-driver-labs
```

Prepare a bootable Alpine Linux QCOW2 image. The repository's [start script](scripts/start.sh) launches a Q35 guest with `-device edu` and a host-shared directory.

Before running it, adjust the local working directory, disk image path, and shared directory path in `scripts/start.sh` to match your host environment. The disk image is not included in this repository.

```bash
bash scripts/start.sh
```

The script uses KVM and `-cpu host` when available. For a host without KVM, adjust the script to use TCG and omit `-cpu host`.

Run all module builds and tests **inside the guest**, not on the WSL host.

### 2. Enumerate the device

In the Alpine guest:

```sh
lspci -Dnn -d 1234:11e8
lspci -vv -d 1234:11e8
```

Install `pciutils`, a C compiler, make, and the development package matching the running guest kernel if they are not already present. Use a kernel build directory with the matching configuration and generated headers:

```sh
uname -r
test -f /lib/modules/"$(uname -r)"/build/Makefile
```

For example, an Alpine guest using the `linux-virt` kernel typically needs its matching `linux-virt-dev` package.

### 3. Build the module

Copy the source file of the chosen lab into its own working directory inside the guest. Create an external-module Kbuild Makefile (these Makefiles are not currently included in the repository):

For Lab 01, next to `edu_demo.c`:

```sh
printf 'obj-m := edu_demo.o\n' > Makefile
make -C /lib/modules/"$(uname -r)"/build M="$PWD" modules
```

For Lab 02, next to `edu_demo_v2.c`:

```sh
printf 'obj-m := edu_demo_v2.o\n' > Makefile
make -C /lib/modules/"$(uname -r)"/build M="$PWD" modules
```

### 4. Load the driver and inspect the results

Run as root in the guest. Load only one lab at a time:

```sh
# Lab 01
insmod ./edu_demo.ko
dmesg | tail -n 40

# Find the device's current BDF, then read its factorial result.
BDF=$(lspci -Dnn -d 1234:11e8 | awk 'NR == 1 {print $1}')
DEV="/sys/bus/pci/devices/$BDF"
cat "$DEV/factorial_result"
cat /proc/interrupts | grep edu_demo

# Unload before switching to Lab 02.
rmmod edu_demo
```

The factorial operation is asynchronous: the result can initially read `busy`, then should become `120`.

### 5. Exercise the extended driver

After building Lab 02:

```sh
insmod ./edu_demo_v2.ko
cat "$DEV/factorial_result"

# Normal DMA loopback
echo run > "$DEV/dma_test"
cat "$DEV/dma_test"

# Inject a missing DMA completion interrupt
echo noirq > "$DEV/dma_test"
cat "$DEV/dma_test"

# Retry after a recoverable timeout
echo run > "$DEV/dma_test"
cat "$DEV/dma_test"

dmesg | tail -n 50
rmmod edu_demo_v2
```

The `noirq` write is expected to return a timeout error. A recoverable timeout requires the DMA engine to be idle; if it remains busy, the driver rejects further DMA tests instead. Do not retry after a stuck-engine fault; reset the lab VM. The expected normal loopback result is a successful comparison of 128 bytes. These commands exercise the implementation; they do not imply that all paths have already been experimentally verified.

## Learning objectives and next steps

- PCI configuration, enumeration, resource discovery, and driver binding.
- BAR mapping and safe register access through Linux MMIO APIs.
- MSI delivery, device interrupt acknowledgement, and completion synchronization.
- DMA address masks, coherent allocation, device versus CPU addresses, and data validation.
- Timeout handling, cleanup paths, fault injection, and repeatable testing.

Planned extensions include IOMMU/DMA address translation, interrupt and transfer latency measurements, concurrent I/O, and comparison with physical PCIe endpoints.

## References and licensing

- [QEMU EDU device specification](https://www.qemu.org/docs/master/specs/edu.html)
- [Linux PCI driver documentation](https://docs.kernel.org/PCI/pci.html)
- [Linux DMA API HOWTO](https://docs.kernel.org/core-api/dma-api-howto.html)
- [Linux external module build documentation](https://docs.kernel.org/kbuild/modules.html)

See the source files for applicable licensing declarations. The driver modules declare GPL licensing.

## Related project

[FreeRTOS ARM Labs](https://github.com/papaya213/freertos-arm-labs) — bare-metal ARM, real-time scheduling, and low-level performance analysis on the Raspberry Pi 2.
