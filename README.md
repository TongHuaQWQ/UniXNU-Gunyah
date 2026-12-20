# UniXNU-Gunyah

**English** | [简体中文](README.zh-CN.md)

Full-stack **Qualcomm Gunyah EL2 hardware virtualization** for **macOS on UniXNU** (hardware-verified on Xiaomi Pad 7 / `uke`, SM7675, 16 KiB XNU host running 4 KiB ARM64 Linux 6.12 guests). Pure open-source (`BSD-2-Clause-Patent`), zero proprietary blobs.

## Components

1. **L2 · XNU Kernel Control Plane (`kext/`)** — `UkeGunyahService` IOUserClient + EL2/RM/SCM driver (SMP up to 4 vCPUs, `MEM_APPEND` up to 512 MiB, multi-doorbell hardware vIRQ injection, zero-leak teardown). Opt-in via `gunyah-probe=1`.
2. **L3 · Direct-Call Hypervisor Library (`hv-compat/libGunyahHV.dylib`)** — Darwin Hypervisor-style C API (`hv_vm_create`, `hv_vm_map`, `hv_vcpu_create`, `hv_vcpu_run`, `hv_vm_destroy`) + Gunyah Proxy-VM extensions (`gh_hv_get_caps`, `gh_hv_set_dtb`, `gh_hv_get_shm`, `gh_hv_ring_doorbell`) so native macOS apps can invoke Gunyah EL2 directly without touching IOKit.
3. **L4 · Userspace VMM & VirtIO Stack (`vmm/`)** — `uke-vmm` with VirtIO-MMIO v2 `virtio-blk` (persistent ext4 over `restricted-dma-pool`, Doorbell SPI 16) + `virtio-net` (`utun` + `pfctl` NAT, Doorbell SPI 17) + `virtio-9p` (9P2000.L host directory sharing via `--share <dir>[:tag]`, Doorbell SPI 18) + headless SSH launcher `uke-linux`.
4. **L5 · Reproducible Guest Recipes (`guest/`)** — 6.5 MiB ARM64 Linux 6.12 config fragment (`CONFIG_DMA_RESTRICTED_POOL=y`, `CONFIG_9P_FS=y`, `CONFIG_NET_9P_VIRTIO=y`, plus container namespaces/cgroups/overlayfs/veth/bridge/netfilter) and 256 MiB persistent Alpine rootfs builder.

## Architecture

```text
+-----------------------------------------------------------------------------+
| L5 · Guest OS (Alpine Linux 6.12 ARM64, 4 KiB pages, persistent ext4)       |
|      root=/dev/vda rw · 2 vCPUs SMP · eth0 (10.0.2.15/24) · dropbear SSH    |
+-----------------------------------------------------------------------------+
                       ^ MMIO Trap + Hardware Doorbell vIRQ (SPI 16 / 17 / 18)
+-----------------------------------------------------------------------------+
| L4 · Userspace VMM (vmm/uke-vmm.c + virtio_{blk,net,9p}.h)                  |
|      vmm/uke-linux: headless background VM + SSH TTY + /mnt/mac 9P share    |
+-----------------------------------------------------------------------------+
                       ^ Direct C API (hv_vm_*/hv_vcpu_* + gh_hv_*)
+-----------------------------------------------------------------------------+
| L3 · libGunyahHV.dylib (hv-compat/GunyahHV.h, GunyahHV.c)                   |
|      Darwin Hypervisor-style C ABI over IOKit UkeGunyahService              |
+-----------------------------------------------------------------------------+
                       ^ IOConnectCallScalarMethod / IOConnectMapMemory64
+-----------------------------------------------------------------------------+
| L2 · XNU 16 KiB Kernel Driver (kext/UkeGunyah{Abi.h,Probe.cpp,Service.cpp}) |
|      Opt-in boot-arg: gunyah-probe=1 · MEM_LEND RAM + MEM_SHARE DMA pool    |
+-----------------------------------------------------------------------------+
                       ^ HVC Hypercall + Gunyah RM RPC + QTEE SCM HYP_ASSIGN
+-----------------------------------------------------------------------------+
| L1 · Qualcomm SM7675 Gunyah EL2 Hypervisor & Resource Manager Firmware      |
+-----------------------------------------------------------------------------+
```

### SM7675 Retail Firmware Constraints

* **Exclusive `MEM_LEND` for Main Guest RAM**: Retail SM7675 Gunyah RM rejects `MEM_SHARE` for the main image memparcel at `VM_START` with `RM_ERROR_NORESOURCE (0x2)`.
* **Zero-copy VirtIO DMA (`restricted-dma-pool`)**: A dedicated `MEM_SHARE` pool (`512 KiB` default) is exposed in `/reserved-memory` without `no-map` and inside `/memory` linear mapping so Linux `CONFIG_DMA_RESTRICTED_POOL=y` handles all VirtIO rings and buffers cleanly.
* **TX Ring Depth**: `virtio-net` exposes `UKE_VNET_Q_MAX = 32` (`>= 2 + MAX_SKB_FRAGS = 19`) to prevent Linux `NETDEV WATCHDOG` TX stalls.
* **`libGunyahHV.dylib` Scope**: Retail Gunyah uses a Proxy-VM model (initial PC/DTB set via `VM_CONFIG_IMAGE` + `VM_INIT`). Arbitrary mid-flight `hv_vcpu_set_reg()` (outside MMIO read writeback via `HV_REG_X0`) and dynamic `hv_vm_unmap()` return `HV_UNSUPPORTED`.

## Verified Hardware & CI Evidence

* **Direct-call `libGunyahHV.dylib` selftest** (SM7675, macOS 27.3 `exp16k-r11`):
  `hv_vcpu_run` completed in 2 iterations (`HV_EXIT_REASON_POWERED_OFF`), SHM readback `magic=0xcafebabe1337c0de`, `msg=Hello from Gunyah EL1!`, `hv_vm_destroy: r=0x0`.
* **Persistent Linux & Networking**: Direct `root=/dev/vda rw` (no initramfs), 2.03 s to `UKE_DAEMON_READY`, cross-reboot ext4 verified, `ping bilibili.com` 0% loss (`33.8 ms`), `apk update` (`25,265` packages), `VM destroyed: kr=0x0 mask=0x0 last_err=0`.
* **GitHub Actions CI (`.github/workflows/ci.yml`)**: Automatically runs Linux ASan/UBSan unit tests (`test_virtio_blk`, `test_virtio_net`, `test_hv_compat`) and native macOS ARM64 builds (`libGunyahHV.dylib`, `hv_selftest`, `uke-vmm`) with downloadable artifacts.

## Quick Start

```sh
# 1. Host ASan/UBSan unit tests (Linux / macOS)
make test

# 2. Native macOS ARM64 build & install
make macos
sudo make install
sudo ./build/hv_selftest

# 3. Headless native terminal Linux launcher
uke-linux                  # Start background VM & attach via SSH
uke-linux exec "uname -a"  # Run a single command
uke-linux status           # Check background VM status
uke-linux stop             # Sync, remount ro & power off cleanly
uke-linux --console        # Serial console debug mode
```

See `integration/feeds.example.toml` for wiring `UniXNU-Gunyah` into UniXNU format-2 device repositories.

## License

`BSD-2-Clause-Patent` — see [LICENSE](LICENSE).
