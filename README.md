# UniXNU-Gunyah

**English** | [简体中文](README.zh-CN.md)

Full-stack **Qualcomm Gunyah EL2 hardware virtualization** for **macOS on UniXNU** (hardware-verified on Xiaomi Pad 7 / `uke`, SM7675, 16 KiB XNU host running 4 KiB ARM64 Linux 6.12 guests and full Docker 27.3.1 containers). Pure open-source (`BSD-2-Clause-Patent`), zero proprietary blobs.

## Components

1. **L2 · XNU Kernel Control Plane & Pseudo-CMA (`kext/`, `patches/xnu-12377/`)** — `UkeGunyahService` IOUserClient + EL2/RM/SCM driver (ABI v2.1: up to 4 vCPUs SMP, up to 2048 MiB Guest RAM via `MEM_APPEND`, runtime `pool=0` zero static reservation, multi-doorbell hardware vIRQ injection, zero-leak teardown) paired with the strict-whitelist `uke_cma_free_q` 2 GiB pseudo-CMA XNU patch (`gunyah-probe=1 gunyah-cma-mb=2048`).
2. **L3 · Hypervisor & Virtualization.framework Compatibility Layers (`hv-compat/`, `vz-compat/`)**:
   - `hv-compat/libGunyahHV.dylib` — Darwin Hypervisor-style C API (`hv_vm_create`, `hv_vm_map`, `hv_vcpu_create`, `hv_vcpu_run`, `hv_vm_destroy`) + Gunyah Proxy-VM extensions (`gh_hv_get_caps`, `gh_hv_set_dtb`, `gh_hv_get_shm`, `gh_hv_ring_doorbell`).
   - `vz-compat/libGunyahVZ.dylib` — In-process Apple `Virtualization.framework` Objective-C translation layer (`VZVirtualMachine`, `VZVirtualMachineConfiguration`, `VZLinuxBootLoader`, `VZVirtioBlockDeviceConfiguration`, `VZVirtioNetworkDeviceConfiguration`, `VZVirtioFileSystemDeviceConfiguration`, `VZVirtioConsoleDeviceSerialPortConfiguration`, `VZVirtioSocketDeviceConfiguration`, `VZVirtioSocketDevice`, `VZVirtioSocketConnection`, `VZVirtioSocketListener`, `VZVirtioGraphicsDeviceConfiguration`, `VZVirtioGraphicsScanoutConfiguration`, `VZVirtualMachineDelegate`) backed directly by Gunyah EL2, bypassing Apple's closed-source `VirtualMachine.xpc`.
3. **L4 · Userspace VMM, `vfkit` Runner, Native GUI, 3D Vulkan Passthrough & Docker Bridge (`vmm/`, `vz-compat/gunyah-{vfkit,gui}.m`, `vk-passthrough/`)** — `uke-vmm` + shared FDT builder `uke_fdt.h` with VirtIO-MMIO v2 `virtio-blk` (64 KiB DMA segments / `seg_max=16` over `4–8 MiB` `restricted-dma-pool`, Doorbell SPI 16), `virtio-net` (64-deep ring, `utun` + `pfctl` NAT + offline static host route), `virtio-9p` (9P2000.L host directory sharing via `--share <dir>[:tag]`), `virtio-vsock` (Device ID 19, Guest CID 3 ↔ Host CID 2 stream sockets via `AF_UNIX` `socketpair`, 64 KiB TX / 256 KiB socket buffers), `virtio-gpu` (Device ID 16, 2D DRM/fbdev scanout + `gunyah-gui` native AppKit `NSWindow` + `CALayer` graphical launcher), **`Gunyah-VK` (`vk-passthrough/gunyah-vkd.c` + `libvulkan_gunyah.c`)** for Vulkan-over-VSOCK 3D GPU passthrough to host **[TurnipDarwinWSI](https://github.com/TongHuaQWQ/TurnipDarwinWSI)**, `gunyah-vfkit` (vfkit-compatible CLI runner linked to `libGunyahVZ.dylib`), WSL-style offline launcher `uke-linux`, and native macOS Docker CLI bridge `uke-docker` (`/usr/local/bin/docker`, auto VM/daemon bring-up, `/Users/Shared` path translation, automatic `127.0.0.1` port forwarding).
4. **L5 · Reproducible Guest Recipes (`guest/`)** — ARM64 Linux 6.12 config fragment (`CONFIG_DMA_RESTRICTED_POOL=y`, `CONFIG_9P_FS=y`, `CONFIG_NET_9P_VIRTIO=y`, `CONFIG_VSOCKETS=y`, `CONFIG_VIRTIO_VSOCKETS=y`, `CONFIG_DRM_VIRTIO_GPU=y`, `CONFIG_DRM_FBDEV_EMULATION=y`, `CONFIG_FRAMEBUFFER_CONSOLE=y`, `CONFIG_BPF_SYSCALL=y`, `CONFIG_CGROUP_BPF=y`, `CONFIG_SECCOMP_FILTER=y`, `CONFIG_NFT_COMPAT=y`, overlayfs/veth/bridge/netfilter) and persistent Alpine rootfs builder.

## Architecture

```text
+-----------------------------------------------------------------------------+
| L5 · Guest OS (Alpine Linux 6.12 ARM64, 4 KiB pages, persistent ext4)       |
|      root=/dev/vda rw · 4 vCPUs SMP · Docker 27.3.1 (overlay2 + cgroup2)    |
+-----------------------------------------------------------------------------+
              ^ MMIO Trap + 4 MiB MEM_SHARE DMA + Hardware Doorbell SPI 16
+-----------------------------------------------------------------------------+
| L4 · VMM & Apple VZ Translation Layer                                       |
|      • vmm/uke-vmm + uke-linux (WSL-style offline launcher & unix-sock TTY) |
|      • vz-compat/libGunyahVZ.dylib (Obj-C VZVirtualMachine / VZ* classes)   |
+-----------------------------------------------------------------------------+
              ^ Direct C API (hv_vm_*/hv_vcpu_* + gh_hv_*) / IOKit ABI v2.1
+-----------------------------------------------------------------------------+
| L3 · libGunyahHV.dylib (hv-compat/GunyahHV.h, GunyahHV.c)                   |
|      Darwin Hypervisor-style C ABI over IOKit UkeGunyahService              |
+-----------------------------------------------------------------------------+
              ^ IOConnectCallScalarMethod / IOConnectMapMemory64
+-----------------------------------------------------------------------------+
| L2 · XNU 16 KiB Kernel Driver & 2 GiB Pseudo-CMA (kext/ + patches/)         |
|      gunyah-probe=1 gunyah-cma-mb=2048 · pool=0 zero static reservation     |
|      Strict-whitelist uke_cma_free_q: macOS fills full 2 GiB before swap    |
+-----------------------------------------------------------------------------+
              ^ HVC Hypercall + Gunyah RM RPC + QTEE SCM HYP_ASSIGN
+-----------------------------------------------------------------------------+
| L1 · Qualcomm SM7675 Gunyah EL2 Hypervisor & Resource Manager Firmware      |
+-----------------------------------------------------------------------------+
```

### SM7675 Retail Firmware Constraints

* **Exclusive `MEM_LEND` for Main Guest RAM**: Retail SM7675 Gunyah RM rejects `MEM_SHARE` for the main image memparcel at `VM_START` with `RM_ERROR_NORESOURCE (0x2)`.
* **Zero-copy VirtIO DMA (`restricted-dma-pool`)**: A dedicated `MEM_SHARE` pool (`4 MiB` default, 2,048 SWIOTLB slots, automatic ladder fallback `4M -> 2M -> 1M -> 256K`) is exposed in `/reserved-memory` without `no-map` and inside `/memory` linear mapping so Linux `CONFIG_DMA_RESTRICTED_POOL=y` handles all VirtIO rings and buffers with zero `swiotlb buffer is full` drops.
* **TX Ring Depth**: `virtio-net` exposes `UKE_VNET_Q_MAX = 64` (`>= 2 + MAX_SKB_FRAGS = 19`) to prevent Linux `NETDEV WATCHDOG` TX stalls.
* **Compatibility Boundaries**: Retail Gunyah uses a Proxy-VM model (initial PC/DTB set via `VM_CONFIG_IMAGE` + `VM_INIT`). Arbitrary mid-flight `hv_vcpu_set_reg()` (outside MMIO read writeback via `HV_REG_X0`), dynamic `hv_vm_unmap()`, `VZMacOSBootLoader`, and VM pause/save/restore return `HV_UNSUPPORTED` / `VZErrorNotSupported`. `libGunyahVZ.dylib` supports `GUNYAH_VZ_KERNEL` to transparently substitute a Gunyah-enabled ARM64 Linux kernel when booting standard distro images.

### 3D GPU Acceleration (`Gunyah-VK`) & Relationship with [TurnipDarwinWSI](https://github.com/TongHuaQWQ/TurnipDarwinWSI)

`UniXNU-Gunyah` and **[TongHuaQWQ/TurnipDarwinWSI](https://github.com/TongHuaQWQ/TurnipDarwinWSI)** are companion repositories that compose end-to-end native Adreno 3D acceleration for Linux guests on UniXNU macOS without requiring a larger `MEM_SHARE` BAR or reflashing XNU:

```text
Linux Guest App (vulkaninfo / vk_gpu_smoke / future Zink OpenGL)
  -> Khronos vulkan-loader -> libvulkan_gunyah.so (UniXNU-Gunyah Guest ICD)
  -> AF_VSOCK (CID 2, port 5560) -> gunyah-vfkit / gunyah-gui (/tmp/gunyah-vk.sock)
  -> gunyah-vkd (UniXNU-Gunyah macOS Host Daemon)
  -> libvulkan_uke_wsi.dylib (TurnipDarwinWSI) -> libvulkan_freedreno_16k.dylib (Mesa Turnip)
  -> Qualcomm Adreno 732 Hardware (NativeAdrenoGpuPublished, Vulkan 1.4.354)
```

* **Host Prerequisites (required only for `gunyah-vkd` 3D passthrough)**:
  1. Install **[TurnipDarwinWSI](https://github.com/TongHuaQWQ/TurnipDarwinWSI)** on the macOS/UniXNU host (`/usr/local/lib/libvulkan_uke_wsi.dylib`).
  2. Install the Mesa Turnip Adreno Vulkan ICD (`/usr/local/lib/libvulkan_freedreno_16k.dylib`, or override with `GUNYAH_VK_LIB=/path/to/icd.dylib`).
  3. Core VM, Docker, `gunyah-vfkit`, and `VirtIO-GPU 2D` (`gunyah-gui`) features work standalone without `TurnipDarwinWSI`.
* **Future OpenGL Path**: Layering OpenGL / Zink onto `TurnipDarwinWSI` + `Gunyah-VK` reuses the exact same VSOCK-to-Turnip host pipeline.

## Verified Hardware & CI Evidence

* **On-Demand 2 GiB Pseudo-CMA (`exp16k-r19b`, `pool=0`, 8 GiB Xiaomi Pad 7)**:
  * **Host Memory Integrity & Utilization**: Boot swap `94.56 MiB`, `vm.memory_pressure=0`; stepped `4.2 GiB` non-zero fill drained `Pages free` to `77 MiB` (`Active+Inactive` `5.38 GiB`, `VERIFY_AFTER_4200M: ERRS=0`); real-world Chrome 16-tab stress (`+2.71 GiB` RSS) consumed the full 2 GiB CMA with **0 compressions / 0 swapouts** across the first `+1.65 GiB`, then smoothly transitioned to Compressor/Swap.
  * **Post-Stress On-Demand VM & 100% Reclaim**: Immediately after releasing the 4.2 GiB stress load, `1024 MiB` + 4 vCPUs booted & stopped in **3 s** (`30` chunks), `1536 MiB` + 4 vCPUs in **3 s** (`71` chunks), and `2048 MiB` probe dynamically allocated **`1,834 MiB`** (`89.5%` window utilization, `fb=0`, `comp=0`) in **2 s**, returning 100% of wired pages to macOS on shutdown.
* **Full Docker 27.3.1 & Native macOS `docker` CLI**: Verified end-to-end on a `24 GiB` APFS sparse ext4 image (`982 MiB` physical usage, `20.8 GiB` free) with `overlay2` + `cgroup2` + native `iptables` bridge + 9P `/Users/Shared` mount; running `docker run -d -p 18088:8080 ...` directly from macOS Terminal auto-starts the 4-vCPU VM, `dockerd`, and `127.0.0.1:18088` forwarding (`LOCALHOST_18088_RESP: UKE_DOCKER_OK`).
* **4 MiB SHM & High-Throughput VirtIO**: `64 MiB` `dd conv=fsync` sustained **`138.8 MB/s`** (`0.461 s`) with `SWIOTLB_FULL_COUNT=0` and `TXQ_FAIL_COUNT=0`; offline local `utun` static host route (`10.0.2.15`) responds in `549 ms` without Wi-Fi.
* **Apple `Virtualization.framework` Layer, `virtio-vsock`, `gunyah-vfkit`, `virtio-gpu` 2D (`gunyah-gui`) & `Gunyah-VK` 3D (`TurnipDarwinWSI`)**:
  * `vz_selftest --mem-mb 1024 --cpus 4 --vsock-test` (`5 s`) and `gunyah-vfkit --cpus 4 --memory 1024 --device virtio-vsock,port=5555,socketURL=...` (`4 s`) both passed end-to-end on SM7675 (`SMP: Total of 4 processors activated`, `4 MiB restricted DMA pool`, Guest `AF_VSOCK` ↔ Host `AF_UNIX` bridge `VFKIT_UNIX_BRIDGE_ACK:PING_FROM_GUEST`, `finalState=0`, 100% memory reclaimed).
  * `gunyah-gui --width 800 --height 600 --mem-mb 1024 --cpus 4 --headless-smoke` booted Linux 6.12 DRM + `virtio_gpudrmfb` over an **`8 MiB`** `restricted-dma-pool` (`/dev/dri/card0`, `/dev/fb0`, `44` flushes, exact RGB pixel readback `#2080E0` 65,248 px + `#40C060` 77,600 px + `fbcon` `#AAAAAA` 44,846 px, zero SWIOTLB errors, 100% memory reclaimed).
  * **`Gunyah-VK` 3D Hardware Passthrough (`gunyah-vkd` + `libvulkan_gunyah.so` → `TurnipDarwinWSI`)**:
    * End-to-end verified in **4 s** on SM7675 (`1024 MiB` / 4 vCPUs, 100% memory reclaimed): inside Alpine Linux 6.12, official `vulkaninfo --summary` enumerates **`Turnip Adreno (TM) 735` (`vendorID=0x5143`, `deviceID=0x43030b00`, `apiVersion=1.4.354`, `heap0=5520 MiB`)**, and `vk_gpu_smoke` executes `vkCmdClearColorImage` + `vkCmdCopyImageToBuffer` on the real Adreno 732 GPU with bit-exact pixel readback **`0xff2080e0 (EXACT_ADRENO732_GPU_MATCH!)`**.
    * **Full 3D Graphics Pipeline & Live Shaded Cube (`vk_cube_fb`)**: Supports SPIR-V `ShaderModule`, `ImageView`, `RenderPass`, `Framebuffer`, `PipelineLayout`, `GraphicsPipeline`, `PushConstants`, and `vkCmdDraw`; `gunyah-gui` automatically spawns `gunyah-vkd` and bridges Guest `AF_VSOCK` port `5560`. Verified on-device at `1024×768` (`384×288` hardware rasterization upscaled 2× to `/dev/fb0`, `30 frames` in `5.64 s` / `5.3 FPS`, `85` display flushes, `corner=0xff121721` vs `center=0xff293c5c`, `3D_CUBE_RENDERED_OK!`).
* **GitHub Actions CI (`.github/workflows/ci.yml`)**: Automatically runs Linux ASan/UBSan unit tests (`test_virtio_blk`, `test_virtio_net`, `test_virtio_9p`, `test_virtio_vsock`, `test_virtio_gpu`, `test_hv_compat`) and native `macos-15` ARM64 builds (`libGunyahHV.dylib`, `libGunyahVZ.dylib`, `gunyah-vfkit`, `gunyah-gui`, `gunyah-vkd`, `hv_selftest`, `vz_selftest --validate-only`, `uke-vmm`).

## Quick Start

```sh
# 1. Host ASan/UBSan unit tests (Linux / macOS)
make test

# 2. Native macOS ARM64 build, install & selftests
make macos
sudo make install
sudo ./build/hv_selftest
sudo ./build/vz_selftest --mem-mb 1024 --cpus 4

# 3. Offline-capable WSL-style terminal Linux launcher
uke-linux                                 # Start VM silently (1024 MiB / 4 vCPUs / 4 MiB SHM) & enter shell
UKE_LINUX_MEM_MB=1536 uke-linux           # Launch with 1.5 GiB RAM for Docker workloads
uke-linux exec "uname -a"                 # Run a single command
uke-linux attach                          # Direct attach to raw serial Unix socket (Ctrl-] to detach)
uke-linux status                          # Show background VM status
uke-linux stop                            # Sync, remount ro & power off (100% RAM reclaimed)

# 4. Native macOS GUI window with automatic Adreno 3D Vulkan passthrough (TurnipDarwinWSI)
sudo gunyah-gui --width 1024 --height 768 # Auto-spawns gunyah-vkd & bridges vsock port 5560
# Inside the Alpine Linux window:
#   vulkaninfo --summary                  # Verify Turnip Adreno GPU (Vulkan 1.4.354)
#   vk_cube_fb                            # Live hardware-rendered 3D rotating cube on /dev/fb0
```

See `integration/feeds.example.toml` for wiring `UniXNU-Gunyah` into UniXNU format-2 device repositories.

## License

`BSD-2-Clause-Patent` — see [LICENSE](LICENSE).
