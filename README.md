# UniXNU-Gunyah

[中文文档 (README.zh-CN.md)](README.zh-CN.md)

**Hardware-accelerated EL2 virtualization for macOS on Qualcomm Snapdragon (UniXNU)** — bringing a macOS userspace Hypervisor library (`libUkeHypervisor.dylib`), a native VirtIO-MMIO v2 VMM (`uke-vmm`), and a headless SSH Linux launcher (`uke-linux`) to Qualcomm Gunyah EL2.

> **Hardware Verified**: Xiaomi Pad 7 / POCO Pad X1 (`uke`, Qualcomm SM7675 / Snapdragon 7+ Gen 3, 8 GB RAM) running **macOS 27.3 (`26C5035r`, 16 KiB XNU host kernel)** with 4 KiB ARM64 Linux 6.12 guests.

---

## Highlights

- **Direct macOS Hypervisor Library (`libUkeHypervisor.dylib`)**: Clean C ABI (`uke_hypervisor.h`) plus an Apple `Hypervisor.framework`-style compatibility subset (`uke_hvf_*`). Callable directly from C, C++, Swift, Rust, Python `ctypes`, or Go without touching IOKit.
- **XNU Kernel Control Plane (`kext/`)**: ABI v2 `UkeGunyahService` IOUserClient with multi-vCPU SMP (up to 4 vCPUs), `MEM_APPEND` up to 512 MiB, Gunyah Doorbell IRQ injection, and zero-leak teardown (`mask=0x0 last_err=0`).
- **Persistent Block Storage (`vmm/virtio_blk.h`)**: VirtIO-MMIO v2 disk over Gunyah `MEM_SHARE` (`restricted-dma-pool`) + Doorbell SPI 16. Verified cross-reboot ext4 persistence on 256 MiB Alpine Linux rootfs (no initramfs required).
- **Networking (`vmm/virtio_net.h`)**: VirtIO-MMIO v2 NIC + built-in ARP responder + macOS `utun` / `pfctl` NAT over Doorbell SPI 17. Verified `ping bilibili.com` (`33.8 ms`, 0% loss) and `apk update` (`25,265` packages).
- **Native Terminal Experience (`vmm/uke-linux`)**: Starts the VM silently in the background (~2 s) and connects automatically via passwordless SSH (`root@10.0.2.15`) — full color, automatic window resize, multi-window support, `scp`, and clean disk-syncing shutdown.

---

## Repository Layout

| Directory | Role |
|---|---|
| `kext/` | XNU kernel driver (`UkeGunyahAbi.h`, `UkeGunyahProbe.cpp`, `UkeGunyahService.cpp`) |
| `hypervisor/` | `libUkeHypervisor.dylib` + `uke_hypervisor.h` + low-level `uke_hv.h` |
| `vmm/` | Native `uke-vmm.c`, `virtio_blk.h`, `virtio_net.h`, and `uke-linux` launcher |
| `guest/` | Minimal Linux 6.12 kernel config fragment (`CONFIG_DMA_RESTRICTED_POOL=y`) |
| `tests/` | Host ASan/UBSan VirtIO tests + on-device `libUkeHypervisor.dylib` EL2 test |
| `docs/` | [ARCHITECTURE.md](docs/ARCHITECTURE.md) and [UNIXNU-FEED.md](docs/UNIXNU-FEED.md) |

---

## Quick Start (macOS on UniXNU)

### 1. Build & Install

```sh
sudo make install
sudo make test-device
```

### 2. Call Gunyah EL2 Directly from macOS (C / Python)

**C (`-lUkeHypervisor`)**:
```c
#include <uke_hypervisor.h>

uke_hv_capabilities_t caps;
uke_hv_get_capabilities(&caps);
uke_hvf_vm_create(2 * 1024 * 1024, UKE_HV_DEFAULT_SHM_SIZE);
```

**Python (`ctypes`)**:
```python
import ctypes
lib = ctypes.CDLL("/usr/local/lib/libUkeHypervisor.dylib")
lib.uke_hv_version.restype = ctypes.c_char_p
print(lib.uke_hv_version().decode())
```

### 3. Launch Persistent Networked Alpine Linux (No Serial Console)

```sh
uke-linux                 # Start silently in background & enter native SSH terminal
uke-linux exec "uname -a" # Run a single command inside Linux
uke-linux status          # Check background VM status
uke-linux stop            # Cleanly sync, remount ro, and power off (zero leak)
uke-linux --console       # Optional serial console debug mode
```

### 4. Host Unit Tests (Linux / macOS)

```sh
make test
```

Runs `test_virtio_blk.c` and `test_virtio_net.c` with `-Wall -Wextra -Werror -fsanitize=address,undefined`.

---

## License

BSD-2-Clause-Patent — see [LICENSE](LICENSE).
