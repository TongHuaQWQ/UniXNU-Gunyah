# UniXNU-Gunyah

[English](README.md) | **简体中文**

面向 **UniXNU macOS** 的**高通 Gunyah EL2 全栈硬件虚拟化方案**（已在小米平板 7 / `uke`，SM7675，16 KiB XNU 宿主运行 4 KiB ARM64 Linux 6.12 实机全绿验证）。纯开源（`BSD-2-Clause-Patent`），不含任何闭源二进制资产。

## 核心组件

1. **L2 · XNU 内核控制面（`kext/`）**：`UkeGunyahService` IOUserClient 与 EL2/RM/SCM 驱动（支持 4 vCPU SMP、`MEM_APPEND` 最高 512 MiB 内存、多路硬件 Doorbell 中断注入、零泄漏回收），通过 `gunyah-probe=1` 按需开启。
2. **L3 · macOS 直接调用兼容库（`hv-compat/libGunyahHV.dylib`）**：提供 Darwin Hypervisor 风格 C API（`hv_vm_create` / `hv_vm_map` / `hv_vcpu_create` / `hv_vcpu_run` / `hv_vm_destroy`）及 Gunyah Proxy-VM 扩展接口（`gh_hv_get_caps` / `gh_hv_set_dtb` / `gh_hv_get_shm` / `gh_hv_ring_doorbell`），原生程序可直接链接调起 EL2 硬件虚拟化，无需直接操作 IOKit。
3. **L4 · 用户态 VMM 与 VirtIO 协议栈（`vmm/`）**：`uke-vmm` 内置 VirtIO-MMIO v2 `virtio-blk`（基于 `restricted-dma-pool` 的持久化 ext4，Doorbell SPI 16）、`virtio-net`（`utun` + `pfctl` NAT，Doorbell SPI 17）、`virtio-9p`（9P2000.L 宿主机目录直通 `--share <dir>[:tag]`，Doorbell SPI 18）及免串口一键启动器 `uke-linux`。
4. **L5 · 可复现 Guest 构建配方（`guest/`）**：6.5 MiB ARM64 Linux 6.12 配置片段（内建 `CONFIG_DMA_RESTRICTED_POOL=y`、`9P_FS`、`NET_9P_VIRTIO` 及容器所需的 namespaces / cgroups / overlayfs / veth / bridge / netfilter）与 256 MiB 持久化 Alpine 根镜像构建脚本。

## 全栈架构

```text
+-----------------------------------------------------------------------------+
| L5 · Guest OS（Alpine Linux 6.12 ARM64，4 KiB 页，持久化 ext4）              |
|      root=/dev/vda rw · 双核 SMP · eth0 (10.0.2.15/24) · dropbear SSH       |
+-----------------------------------------------------------------------------+
                       ^ MMIO Trap + 硬件 Doorbell 中断 (SPI 16 / 17 / 18)
+-----------------------------------------------------------------------------+
| L4 · 用户态 VMM（vmm/uke-vmm.c + virtio_{blk,net,9p}.h）                     |
|      vmm/uke-linux：后台静默起 VM + 免密 SSH 终端 + /mnt/mac 9P 共享目录      |
+-----------------------------------------------------------------------------+
                       ^ 直接调用 C API (hv_vm_*/hv_vcpu_* + gh_hv_*)
+-----------------------------------------------------------------------------+
| L3 · libGunyahHV.dylib（hv-compat/GunyahHV.h, GunyahHV.c）                  |
|      基于 IOKit UkeGunyahService 的 Darwin Hypervisor 风格 C ABI            |
+-----------------------------------------------------------------------------+
                       ^ IOConnectCallScalarMethod / IOConnectMapMemory64
+-----------------------------------------------------------------------------+
| L2 · XNU 16 KiB 内核驱动（kext/UkeGunyah{Abi.h,Probe.cpp,Service.cpp}）      |
|      按需开启：gunyah-probe=1 · 独占 MEM_LEND 主 RAM + MEM_SHARE DMA 池      |
+-----------------------------------------------------------------------------+
                       ^ HVC Hypercall + Gunyah RM RPC + QTEE SCM HYP_ASSIGN
+-----------------------------------------------------------------------------+
| L1 · 高通 SM7675 Gunyah EL2 Hypervisor 与 Resource Manager 固件              |
+-----------------------------------------------------------------------------+
```

### SM7675 实机固件约束

* **主 RAM 必须为独占 `MEM_LEND`**：实机验证 SM7675 Gunyah RM 在 `VM_START` 阶段硬性拒绝将 `MEM_SHARE` 作为主镜像内存块（返回 `RM_ERROR_NORESOURCE`）。
* **零拷贝 VirtIO DMA（`restricted-dma-pool`）**：另划独立 `MEM_SHARE` 窗口（默认 `512 KiB`）作为 `/reserved-memory`（严禁 `no-map` 且纳入 `/memory` 线性映射），由 Linux `CONFIG_DMA_RESTRICTED_POOL=y` 承接全部 VirtIO 队列与缓冲。
* **TX 队列深度**：`virtio-net` 暴露 `UKE_VNET_Q_MAX = 32`（满足 `>= 2 + MAX_SKB_FRAGS = 19`），避免 Linux `NETDEV WATCHDOG` 发送超时。
* **`libGunyahHV.dylib` 边界**：零售版 Gunyah 为 Proxy-VM 模型，初始 PC/DTB 由 RM 在 `VM_INIT` 阶段解析 FDT 设定；运行中任意寄存器修改（除 MMIO 读回写 `HV_REG_X0` 外）和动态 `hv_vm_unmap()` 返回 `HV_UNSUPPORTED`。

## 真机与 CI 实证

* **`libGunyahHV.dylib` 直调自测**（SM7675，macOS 27.3 `exp16k-r11`）：
  `hv_vcpu_run` 2 次循环正常关机（`HV_EXIT_REASON_POWERED_OFF`），SHM 读回 `magic=0xcafebabe1337c0de`、`msg=Hello from Gunyah EL1!`，`hv_vm_destroy: r=0x0`。
* **持久化与联网**：免 `initramfs` 直挂 `root=/dev/vda rw`，2.03 秒到达 `UKE_DAEMON_READY`，跨重启 ext4 读写零错误，`ping bilibili.com` 0% 丢包（`33.8 ms`），`apk update` 刷新 `25,265` 个包，`VM destroyed: kr=0x0 mask=0x0 last_err=0`。
* **GitHub Actions CI（`.github/workflows/ci.yml`）**：自动在 Linux 跑全套 ASan/UBSan 单测（`test_virtio_blk`、`test_virtio_net`、`test_hv_compat`），并在 `macos-15` 原生编译产出 `libGunyahHV.dylib`、`hv_selftest`、`uke-vmm` 构建产物。

## 快速上手

```sh
# 1. 宿主 ASan/UBSan 单测（Linux / macOS）
make test

# 2. 在 macOS ARM64 上原生编译与安装
make macos
sudo make install
sudo ./build/hv_selftest

# 3. 免串口原生终端启动器
uke-linux                  # 后台静默起 VM 并自动免密 SSH 进原生终端
uke-linux exec "uname -a"  # 单条命令直跑
uke-linux status           # 查看后台 VM 状态
uke-linux stop             # 自动 sync + 只读卸载 + 干净关机释放预留池
uke-linux --console        # 传统串口控制台调试模式
```

接入 UniXNU format-2 设备仓请参考 `integration/feeds.example.toml`。

## 开源协议

`BSD-2-Clause-Patent` — 详见 [LICENSE](LICENSE)。
