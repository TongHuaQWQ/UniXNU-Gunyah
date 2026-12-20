# UniXNU-Gunyah

[English README](README.md)

**面向高通骁龙平台 UniXNU (macOS) 的 Gunyah EL2 硬件虚拟化全栈项目** —— 提供 macOS 用户态 Hypervisor 动态库（`libUkeHypervisor.dylib`）、原生 VirtIO-MMIO v2 虚拟机监控器（`uke-vmm`）以及免串口原生终端启动器（`uke-linux`）。

> **真机实证平台**：Xiaomi Pad 7 / POCO Pad X1（`uke`，高通 SM7675 / 骁龙 7+ Gen 3，8 GB RAM）运行 **macOS 27.3（`26C5035r`，16 KiB XNU 宿主内核）**，承载 4 KiB ARM64 Linux 6.12 虚拟机。

---

## 核心特性

- **打通 macOS 直接调用（`libUkeHypervisor.dylib`）**：提供清晰的 C ABI（`uke_hypervisor.h`）及 Apple `Hypervisor.framework` 风格兼容子集（`uke_hvf_*`）。C / C++ / Swift / Rust / Python `ctypes` / Go 均可直接 `-lUkeHypervisor` 或 `dlopen` 调起 Gunyah EL2 虚拟机，无需直接接触 IOKit。
- **XNU 内核控制面（`kext/`）**：ABI v2 `UkeGunyahService` IOUserClient，支持多核 SMP（最高 4 vCPU）、`MEM_APPEND` 内存扩容（上限 512 MiB）、多路 Gunyah Doorbell 硬件中断注入与 100% 零泄漏回收（`mask=0x0 last_err=0`）。
- **持久化块存储（`vmm/virtio_blk.h`）**：基于 Gunyah `MEM_SHARE`（`restricted-dma-pool`）+ Doorbell SPI 16 的 VirtIO-MMIO v2 磁盘。已真机实证免 `initramfs` 直挂 256 MiB ext4 Alpine 根文件系统并跨重启持久化读写。
- **虚拟机联网（`vmm/virtio_net.h`）**：VirtIO-MMIO v2 网卡 + 内置网关 ARP 代理 + macOS `utun` / `pfctl` NAT（Doorbell SPI 17）。已真机实证 `ping bilibili.com`（`33.8 ms`，0% 丢包）与 `apk update`（25,265 个软件包）。
- **免串口原生终端体验（`vmm/uke-linux`）**：后台静默拉起 VM（约 2 秒就绪）并自动免密 SSH 直连 `root@10.0.2.15`，支持全彩、窗口自动缩放、多窗口复用、`scp` 及自动落盘零泄漏关机。

---

## 仓库目录

| 目录 | 说明 |
|---|---|
| `kext/` | XNU 内核驱动（`UkeGunyahAbi.h`、`UkeGunyahProbe.cpp`、`UkeGunyahService.cpp`） |
| `hypervisor/` | `libUkeHypervisor.dylib` 动态库源码与头文件（`uke_hypervisor.h`、`uke_hv.h`） |
| `vmm/` | 原生 `uke-vmm.c`、`virtio_blk.h`、`virtio_net.h` 与 `uke-linux` 一键启动器 |
| `guest/` | 精简 Linux 6.12 内核配置片段（开启 `CONFIG_DMA_RESTRICTED_POOL=y`） |
| `tests/` | 宿主 ASan/UBSan VirtIO 单测 + 平板真机 `libUkeHypervisor.dylib` EL2 实测 |
| `docs/` | [架构说明 (ARCHITECTURE.md)](docs/ARCHITECTURE.md) 与 [UniXNU Feed 接入指南 (UNIXNU-FEED.md)](docs/UNIXNU-FEED.md) |

---

## 快速上手（平板 macOS）

### 1. 一键编译安装并真机自检

```sh
sudo make install
sudo make test-device
```

### 2. 从 macOS 直接调用 Gunyah EL2（C / Python）

**C（`-lUkeHypervisor`）**：
```c
#include <uke_hypervisor.h>

uke_hv_capabilities_t caps;
uke_hv_get_capabilities(&caps);
uke_hvf_vm_create(2 * 1024 * 1024, UKE_HV_DEFAULT_SHM_SIZE);
```

**Python（`ctypes`）**：
```python
import ctypes
lib = ctypes.CDLL("/usr/local/lib/libUkeHypervisor.dylib")
lib.uke_hv_version.restype = ctypes.c_char_p
print(lib.uke_hv_version().decode())
```

### 3. 一键启动持久化联网 Alpine Linux（免串口）

```sh
uke-linux                 # 后台静默起 VM 并自动免密 SSH 进原生终端
uke-linux exec "uname -a" # 直接在 Linux 中执行单条命令
uke-linux status          # 查看后台 VM 状态
uke-linux stop            # 自动 sync + 只读卸载 + 干净关机（零泄漏）
uke-linux --console       # 保留传统串口控制台调试模式
```

### 4. 宿主单测（Linux / macOS）

```sh
make test
```

使用 `-Wall -Wextra -Werror -fsanitize=address,undefined` 运行 `test_virtio_blk.c` 与 `test_virtio_net.c`。

---

## 开源协议

BSD-2-Clause-Patent，详见 [LICENSE](LICENSE)。
