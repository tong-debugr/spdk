# SPDK Windows + WSL2（D 盘）最小化搭建、调试与 NVMe / NVMe-oF（RDMA）学习实践笔记

> 本文档完整整理了在 Windows 11 环境下从零解决 SPDK 头文件报错、安装落盘 D 盘的 WSL2 Ubuntu 24.04、复用系统 DPDK 23.11.7 最小化编译运行 SPDK、配置 VS Code Remote-WSL 与 GDB 断点调试、聚焦 **NVMe 与 NVMe-oF（重点 RDMA）** 的源码学习与调试路线，以及 **SPDK vs Linux 内核实现对比、本地 PCIe 4 KiB Read 快速路径剖析和 `examples/nvme/hello_world/hello_world.c` 源码精读**。

---

## 一、Windows 下 VS Code 打开 SPDK 报头文件错误的根因与解法

在 Windows 上直接用 VS Code（Microsoft C/C++ 插件）打开 SPDK 源码（如 `examples/nvme/hello_world/hello_world.c`），常见报错：

- `无法打开 源 文件 "assert.h" (dependency of "spdk/stdinc.h"). 请运行“选择 IntelliSense 配置...”命令以定位系统标头。`
- `无法打开 源 文件 "sys/cdefs.h" (dependency of "spdk/nvme.h")`

### 1.1 根因分析（三层叠加）

1. **缺少编译器路径配置**：`.vscode/c_cpp_properties.json` 未设置 `compilerPath` 且 Windows 本机 PATH 无 C 编译器，导致找不到 C 标准库头文件（如 `include/spdk/stdinc.h` 引用的 `<assert.h>` 等）。
2. **目标平台不匹配（POSIX/glibc vs Win32）**：
   - `include/spdk/stdinc.h` 直接包含大量 POSIX / Linux 专属头文件（`<unistd.h>`、`<pthread.h>`、`<sys/mman.h>`、`<sys/ioctl.h>`、`<arpa/inet.h>`、`<sys/epoll.h>` 等）。
   - `include/spdk/nvme.h` 间接依赖 `include/spdk/queue.h` 与 `include/spdk/tree.h`，二者直接 `#include <sys/cdefs.h>`。
   - 这些头文件在 Windows 原生 SDK（MSVC）或纯 MinGW 中不存在。
3. **宏定义与构建生成文件缺失**：
   - Windows 下默认按 `Win32`（`_WIN32`）解析，而非 `__linux__` / `_GNU_SOURCE`，导致条件编译分支失效。
   - `include/spdk/config.h` 需由 Linux 下 `./configure` 生成；DPDK（`<rte_*.h>`）等外部依赖头需安装或初始化子模块。

### 1.2 纯 Windows 只读源码的轻量方案（利用 Zig 内置 Linux glibc 头文件）

如果仅需在 Windows 本地无红线阅读代码，可利用 Zig 发行版内置的完整 Linux x86_64 glibc + Linux 内核头文件 + Clang 内置头文件：

1. 从 Zig 压缩包（例如 `zig-x86_64-windows-0.15.2.zip`）按需提取 5 个头文件目录到 `.vscode/linux-headers/`（共约 1799 个文件）：
   - `lib/include/` → `clang-include`（`stdint.h`、`limits.h`、`x86intrin.h` 等）
   - `lib/libc/include/x86-linux-gnu/` → `x86-linux-gnu`（`gnu/stubs.h`、`gnu/stubs-64.h`、`bits/wordsize.h`）
   - `lib/libc/include/generic-glibc/` → `generic-glibc`（`assert.h`、`sys/cdefs.h`、`pthread.h`、`sys/epoll.h` 等）
   - `lib/libc/include/x86-linux-any/` → `x86-linux-any`
   - `lib/libc/include/any-linux-any/` → `any-linux-any`
2. 在 `.vscode/c_cpp_properties.json` 中切换为 `linux-clang-x64` 模式、清空 `compilerPath`、补充 Linux x64 宏，并按正确优先级配置 `includePath`（架构特定目录在前，通用目录在后）：

```json
{
    "configurations": [
        {
            "name": "Linux",
            "intelliSenseMode": "linux-clang-x64",
            "compilerPath": "",
            "cStandard": "gnu11",
            "cppStandard": "gnu++17",
            "defines": [
                "__linux__",
                "__x86_64__",
                "__LP64__",
                "__STDC_HOSTED__=1",
                "_GNU_SOURCE"
            ],
            "includePath": [
                "${workspaceFolder}/include",
                "${workspaceFolder}/.vscode/spdk-headers",
                "${workspaceFolder}/.vscode/linux-headers/clang-include",
                "${workspaceFolder}/.vscode/linux-headers/x86-linux-gnu",
                "${workspaceFolder}/.vscode/linux-headers/generic-glibc",
                "${workspaceFolder}/.vscode/linux-headers/x86-linux-any",
                "${workspaceFolder}/.vscode/linux-headers/any-linux-any"
            ]
        }
    ],
    "version": 4
}
```

3. 在 VS Code 中执行 `C/C++: Reset IntelliSense Database` 即可刷新消除缓存红线。

> **注**：要真正编译、运行和单步调试 SPDK，最佳实践是在 **WSL2 / Linux** 环境中通过 VS Code Remote-WSL 开发。

---

## 二、Windows 11 安装 WSL2（大头全部落盘 D 盘）

### 2.1 安装 WSL2 运行时

- 实测环境：Windows 11 专业版 Build 26100，`VirtualMachinePlatform` 与虚拟化已开启。
- 通过 `winget install --id Microsoft.WSL` 安装现代 MSIX 版 WSL（实测版本 `3.0.5.0`，Linux 内核 `6.18.58.1-microsoft-standard-WSL2`），默认版本为 WSL2，**无需重启**。

### 2.2 导入精简版 Ubuntu 24.04 到 D 盘（零 C 盘大文件）

直接从国内镜像下载官方精简版 `ubuntu-base-24.04.5-base-amd64.tar.gz`（仅约 28.6 MB，远小于 340 MB 的云镜像），导入到 `D:\WSL\Ubuntu-24.04`：

```powershell
New-Item -ItemType Directory -Force -Path "D:\WSL\downloads", "D:\WSL\Ubuntu-24.04" | Out-Null
curl.exe -L --fail -o "D:\WSL\downloads\ubuntu-base-24.04.5-base-amd64.tar.gz" `
  "https://mirrors.aliyun.com/ubuntu-cdimage/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-amd64.tar.gz"

wsl --import Ubuntu-24.04 D:\WSL\Ubuntu-24.04 D:\WSL\downloads\ubuntu-base-24.04.5-base-amd64.tar.gz --version 2
wsl --set-default Ubuntu-24.04
Remove-Item "D:\WSL\downloads\ubuntu-base-24.04.5-base-amd64.tar.gz" -Force
```

> 导入后整个 Linux 根文件系统、apt 包、源码与编译产物全部存于 `D:\WSL\Ubuntu-24.04\ext4.vhdx`（初始编译完成后约 1.9 GB），不占用 C 盘空间。

### 2.3 切换阿里云 APT 源并安装基础与 RDMA/调试依赖

```bash
sed -i 's|http://archive.ubuntu.com/ubuntu|http://mirrors.aliyun.com/ubuntu|g; s|http://security.ubuntu.com/ubuntu|http://mirrors.aliyun.com/ubuntu|g' \
  /etc/apt/sources.list.d/ubuntu.sources

apt-get update && apt-get install -y --no-install-recommends \
  ca-certificates curl wget tar gzip git \
  gcc g++ make gdb pkgconf meson ninja-build nasm patchelf bear \
  python3 python3-pip python3-venv python3-pyelftools python3-tabulate python3-yaml python3-jinja2 \
  libaio-dev libssl-dev uuid-dev libnuma-dev libjson-c-dev libkeyutils-dev libncurses-dev procps iproute2 \
  libdpdk-dev libibverbs-dev librdmacm-dev rdma-core ibverbs-utils \
  libcunit1-dev libcmocka-dev
```

---

## 三、SPDK 最小化编译与系统 DPDK 23.11.7 兼容适配

### 3.1 避坑：在 WSL2 ext4 内本地克隆（解决 CRLF 与 9P 性能问题）

不要直接在 `/mnt/d/project/spdk` 上编译（Windows 检出可能带 `\r\n` 导致 `./configure` 报 `bash\r`，且跨 NTFS 9P 编译速度极慢）。推荐本地无硬链克隆到 `/root/spdk`（物理上仍存于 `D:\WSL\Ubuntu-24.04\ext4.vhdx`）：

```bash
git config --global --add safe.directory /mnt/d/project/spdk
git clone -c core.autocrlf=false --no-hardlinks /mnt/d/project/spdk /root/spdk
cd /root/spdk
```

### 3.2 复用 Ubuntu 系统 `libdpdk-dev`（DPDK 23.11.7）快速编译

使用 `--with-dpdk` 复用 Ubuntu 24.04 自带的 `libdpdk-dev`（`23.11.7`），可免去从 GitHub 拉取与编译庞大的 `dpdk` / `isa-l` 等子模块。配合 `--with-rdma --enable-debug` 完整编入 RDMA 代码与 `-g3 -O0` 调试符号，并用 `bear` 生成 `compile_commands.json`：

```bash
./configure --with-dpdk --with-rdma --enable-debug \
  --without-isal --without-isal-crypto \
  --disable-tests \
  --without-vhost --without-virtio --without-fsdev \
  --without-nvme-cuse --without-amd-ntb --without-aio-fsdev

sed -i 's/^CONFIG_IPSEC_MB?=y/CONFIG_IPSEC_MB?=n/' mk/config.mk
bear -- make -j"$(nproc)"
```

### 3.3 面向 Ubuntu 系统 DPDK 23.11.7 的 3 处必要兼容适配

每次重新运行 `./configure` 后需注意保持这 3 处适配：

1. **`mk/config.mk`**：将 `CONFIG_IPSEC_MB?=y` 改为 `CONFIG_IPSEC_MB?=n`
   - 原因：`--with-dpdk` 检测到系统 DPDK 依赖 `libIPSec_MB` 后会置位 `CONFIG_IPSEC_MB=y`，导致顶层 `Makefile` 尝试进入未初始化的 `ipsecbuild` 子模块；而 Ubuntu 已通过 `libipsec-mb-dev` 提供了系统库。
2. **`lib/env_dpdk/env.mk`**：将 `rte_argparse` 改为按文件存在条件链接
   - 原因：`librte_argparse` 是 DPDK 24.03+ 新增的库，DPDK 23.11.7 中不存在：
     ```makefile
     DPDK_LIB_LIST = rte_eal rte_kvargs rte_log rte_telemetry
     ifneq (, $(wildcard $(DPDK_LIB_DIR)/librte_argparse.*))
     DPDK_LIB_LIST += rte_argparse
     endif
     ```
3. **`lib/env_dpdk/pci_dpdk.c`**：第 62 行放宽 23.11 LTS 小版本号检查
   - 原因：原代码仅放行 `23.11.0`，Ubuntu 24.04 提供的 LTS 补丁版本为 `23.11.7`（PCI 内部 ABI 一致），修改为：
     ```c
     if ((month != 11 || minor > 7) &&
     ```

---

## 四、最小化运行验证与 VS Code Remote-WSL 工程化调试

### 4.1 WSL2 大页（Hugepages）配置

WSL2 6.18 内核原生支持 2MB 大页，已封装为 `scripts/wsl_setup_hugepages.sh`（幂等可执行）：

```bash
mkdir -p /dev/hugepages
mountpoint -q /dev/hugepages || mount -t hugetlbfs -o pagesize=2M nodev /dev/hugepages
echo 256 > /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
```

### 4.2 已验证跑通的最小化运行场景

1. **`examples/bdev/hello_world`（`hello_bdev` + `Malloc0` 内存块设备）**：
   - 成功启动 Reactor，完成 `Malloc0` 写入与读回 `Hello World!`。
2. **`nvmf_tgt`（NVMe-oF TCP Target）+ `examples/nvme/hello_world`**（已固化为 `run_minimal_demo.sh`）：
   - 在本机 `127.0.0.1:4420` 暴露 16 MB `Malloc0` 命名空间（`nqn.2016-06.io.spdk:cnode1`），用 `hello_world` 通过 NVMe-oF TCP 连接并完成写入/读取：
     ```text
     Attaching to 127.0.0.1
     Attached to 127.0.0.1
       Namespace ID: 1 size: 0GB
     Initialization complete.
     INFO: using host memory buffer for IO
     Hello world!
     ```

### 4.3 VS Code Remote-WSL 与调试配置

- Windows 侧已安装 **`ms-vscode-remote.remote-wsl`**，一键拉起 WSL 工作区：
  ```powershell
  code --remote wsl+Ubuntu-24.04 /root/spdk
  ```
- 分支已提交完整工程配置文件：
  - `.vscode/c_cpp_properties.json`：接入 `compile_commands.json`（415 条记录，覆盖 Host/Target 及全部 RDMA 模块），Linux GCC 原生跳转零红线。
  - `.vscode/tasks.json`：
    - `SPDK: Build (Incremental)`
    - `SPDK: Setup Hugepages`（调用 `scripts/wsl_setup_hugepages.sh`）
    - `SPDK: Start nvmf_tgt (TCP 127.0.0.1:4420)` / `SPDK: Stop nvmf_tgt`（调用 `scripts/wsl_nvmf_target.sh`）
  - `.vscode/launch.json`（4 个可直接 F5 命中断点的 GDB 配置）：
    1. `Debug UT: nvme_rdma_ut (Host RDMA 状态机/WR)`
    2. `Debug UT: nvmf_rdma_ut (Target RDMA 状态机/SGL/MR)`
    3. `Debug nvme/hello_world (NVMe-oF TCP 实跑)`（自动触发 `preLaunchTask` 启动 `nvmf_tgt`）
    4. `Debug bdev/hello_bdev (Malloc0)`

### 4.4 阶段 1 实测验收结果

| 验证项 | 结果 | 关键信息 |
| :--- | :--- | :--- |
| `--with-rdma --enable-debug` 全量构建 | PASS | `-g3 -O0`，生成 `compile_commands.json`（415 条） |
| `nvme_rdma_ut`（Host RDMA 单测） | **28/28 PASS** | GDB 实测命中 `lib/nvme/nvme_rdma.c:3034` (`nvme_rdma_qpair_submit_request`) |
| `rdma_ut`（Target RDMA 单测） | **8/8 PASS** | GDB 实测命中 `lib/nvmf/rdma.c:1911` (`nvmf_rdma_request_process`) |
| `hello_world`（TCP 回环实跑） | PASS | GDB 命中 `read_complete` 并读回 `Hello world!` |
| `hello_bdev`（Malloc0 实跑） | PASS | GDB 命中 `hello_start` 并完成读写 |

---

## 五、聚焦 NVMe 与 NVMe-oF（重点 RDMA）的深度学习与调试路线

### 5.1 WSL2 下运行 RDMA 的关键实测结论与三层渐进方案

经检查 `/proc/config.gz`，默认微软 WSL2 内核（`6.18.58.1-microsoft-standard-WSL2`）中 **`# CONFIG_INFINIBAND is not set`**，即默认内核不含 `/dev/infiniband/uverbs*` 与 Soft-RoCE (`rdma_rxe`) / Soft-iWARP (`siw`) 驱动。

为此采用 **三层渐进式 RDMA 学习与调试方案**：

1. **第 1 层（已就绪，免改内核）**：开启 `--with-rdma --enable-debug` 全量编译并生成 `compile_commands.json`，所有 RDMA 源码与宏（`SPDK_CONFIG_RDMA`）精准索引跳转。
2. **第 2 层（已就绪，免改内核即可 GDB 单步调 RDMA）**：
   - 调试仓库自带的 Mock RDMA 单元测试 `nvme_rdma_ut` 与 `rdma_ut`，直接单步踩入 `lib/nvme/nvme_rdma.c` 与 `lib/nvmf/rdma.c` 的状态机、Keyed SGL（`rkey`）、MR 映射与 WR 批处理；
   - 配合 **NVMe-oF TCP 本地回环**实操调试 Host/Target 80% 共享的公共框架层。
3. **第 3 层（可选进阶：零硬件在 WSL2 内真跑 Soft-RoCE `rdma_rxe`）**：
   - 在 D 盘拉取对应 `6.x` 的 `WSL2-Linux-Kernel`，在微软默认配置基础上开启：
     - `CONFIG_INFINIBAND=y`
     - `CONFIG_INFINIBAND_USER_VERBS=y`
     - `CONFIG_INFINIBAND_USER_ACCESS=y`
     - `CONFIG_INFINIBAND_ADDR_TRANS=y`
     - `CONFIG_RDMA_RXE=y`（Soft-RoCE）
     - `CONFIG_RDMA_SIW=y`（Soft-iWARP）
   - 将编出的 `bzImage` 放至 `D:\WSL\kernel\bzImage`，在 Windows `%USERPROFILE%\.wslconfig` 配置：
     ```ini
     [wsl2]
     kernel=D:\\WSL\\kernel\\bzImage
     ```
   - `wsl --shutdown` 重启后在 WSL2 中创建 Soft-RoCE 设备即可零硬件真跑 RDMA Target + Initiator：
     ```bash
     rdma link add rxe0 type rxe netdev eth0
     ibv_devices
     # 启动 nvmf_tgt 后：rpc.py nvmf_create_transport -t RDMA 并添加 RDMA listener
     ./build/examples/hello_world -g -r 'trtype:RDMA adrfam:IPv4 traddr:<eth0_IP> trsvcid:4420 subnqn:nqn.2016-06.io.spdk:cnode1'
     ```

### 5.2 五阶段系统学习与源码剖析大纲

#### 阶段 1：环境与工程化落地（已完成）
- `--with-rdma --enable-debug` 编译、`compile_commands.json`、`tasks.json`、`launch.json`、大页脚本与 4 组 GDB 验收。

#### 阶段 2：编译体系与基础架构原理
- `CONFIG` → `./configure` → `mk/config.mk` / `include/spdk/config.h` → `lib/rdma` + `lib/rdma_cm` + `lib/rdma_utils` → `libspdk_nvme` / `libspdk_nvmf` 的构建与链接链路、`scripts/genrpc.py` 代码生成、`lib/env_dpdk/env.mk` 抽象层。
- `__attribute__((constructor))` 自动注册机制：`SPDK_SUBSYSTEM_REGISTER`、`SPDK_NVME_TRANSPORT_REGISTER`、`SPDK_NVMF_TRANSPORT_REGISTER`、`SPDK_RPC_REGISTER`。
- 无锁轮询模型：`spdk_reactor` / `spdk_thread` / `spdk_poller` / `spdk_io_channel`。

#### 阶段 3：NVMe 与 NVMe-oF（重点 RDMA）深度源码剖析

| 层次 | 核心文件 | 重点关注内容 |
| :--- | :--- | :--- |
| **NVMe Host 公共层** | `lib/nvme/nvme.c`, `nvme_ctrlr.c`, `nvme_ns.c`, `nvme_ns_cmd.c`, `nvme_qpair.c`, `nvme_transport.c`, `nvme_fabric.c`, `nvme_poll_group.c` | `spdk_nvme_transport_ops` 虚表抽象；`spdk_nvme_probe()` 与 Fabrics Connect 流程；`spdk_nvme_ns_cmd_write/read()` → `_nvme_ns_cmd_rw()` → `nvme_qpair_submit_request()` → `spdk_nvme_qpair_process_completions()` 异步闭环 |
| **NVMe-oF Target 公共层** | `lib/nvmf/nvmf.c`, `subsystem.c`, `ctrlr.c`, `ctrlr_bdev.c`, `ctrlr_discovery.c`, `transport.c` | `nvmf_tgt` → `subsystem` → `ctrlr` → `qpair` → `poll_group` 对象层级；`spdk_nvmf_request_exec()` → `nvmf_ctrlr_process_io_cmd()` → `nvmf_bdev_ctrlr_read/write_cmd()` 转发到 bdev 与 CQE 回写 |
| **RDMA 公共抽象层** | `lib/rdma/common.c`, `rdma_verbs.c`, `rdma_mlx5_dv.c`, `lib/rdma_cm/rdma_cm_cma.c`, `lib/rdma_utils/rdma_utils.c` | ibverbs vs `mlx5_dv` 封装；RDMA CM 建连事件状态机；`spdk_rdma_utils_mem_map` 将 DPDK Hugepages 缓存为 RDMA MR（避免热路径频繁 `ibv_reg_mr`） |
| **RDMA Initiator（Host 侧）** | `lib/nvme/nvme_rdma.c` | QP/CQ/SRQ/Poller 初始化；`nvme_rdma_req_init` 中的 **In-capsule Data（Inline）vs Keyed SGL（传递 Host 地址 + `rkey`）**；`nvme_rdma_qpair_submit_sends/recvs` WR 链式批量提交；`nvme_rdma_qpair_process_completions` 轮询回调 |
| **RDMA Target 侧（核心）** | `lib/nvmf/rdma.c` | **Single-sided RDMA 语义**（Host Write 由 Target 发起 `RDMA READ` 拉取，Host Read 由 Target 发起 `RDMA WRITE` 推送）；`nvmf_rdma_request_process()` 完整状态机（`NEW` → `NEED_BUFFER` → `DATA_TRANSFER_TO_TARGET_PENDING` → `EXECUTING` → `DATA_TRANSFER_TO_HOST_PENDING` → `COMPLETING` → `FREE`）；`in_capsule_data_size`、SRQ、`iobuf` 与零拷贝；与 `lib/nvmf/tcp.c` 对比 |

#### 阶段 4：GDB 实战断点清单
- **Host RDMA（`nvme_rdma_ut`）**：`nvme_rdma_qpair_submit_request` → `nvme_rdma_build_sgl_request` → `nvme_rdma_qpair_submit_sends`（观察 `ibv_send_wr`、`ibv_sge` 与 `spdk_nvme_sgl_descriptor.keyed.key`）。
- **Target RDMA（`rdma_ut`）**：`nvmf_rdma_request_process` → `nvmf_rdma_request_parse_sgl` → `nvmf_rdma_request_transfer_data`（观察 `spdk_nvmf_rdma_request.state` 状态迁移）。
- **端到端 NVMe-oF（`nvmf_tgt` + `hello_world` TCP / 可选 Soft-RoCE RDMA）**：`spdk_nvme_probe` → `attach_cb` → `register_ns` → `hello_world` → `spdk_nvme_ns_cmd_write` → `write_complete` → `read_complete`。

#### 阶段 5：动手源码微改动实验
1. 在 `lib/nvme/nvme_rdma.c` 与 `lib/nvmf/rdma.c` 关键状态迁移点添加 `SPDK_DEBUGLOG`/`SPDK_NOTICELOG`，直观追踪 SGL 类型、In-capsule vs RDMA Read/Write 分支选择与状态流转。
2. 修改 `examples/nvme/hello_world/hello_world.c` 测试超过 `in_capsule_data_size`（如 16 KB / 64 KB）的读写，观察从 In-capsule 切换为 RDMA 数据传输的触发条件。
3. 对比观察 `nvmf_tgt` 在 TCP 与 RDMA（启用 Soft-RoCE 后）下的 RPC 配置、Transport 参数及请求生命周期差异。

---

## 六、SPDK 与 Linux 内核 NVMe / NVMe-oF 实现异同对比

SPDK 与 Linux 内核都完整实现了 NVMe（Host/驱动）与 NVMe-oF（Host 与 Target）。二者遵循相同的 NVMe 规范，**协议层完全兼容且可以互通**，但在软件架构、执行模型、内存管理、网络栈与生态集成上走了两条不同路线：Linux 追求通用性、多租户隔离与操作系统生态集成；SPDK 面向极致 IOPS 与超低时延，采用全用户态、轮询、无锁的 Share-Nothing 架构。

### 6.1 相同点

1. **协议规范与互操作性**：均遵循 NVMe / NVMe-oF 标准规范（SQ/CQ 队列、Doorbell、Admin/IO 命令集、Fabrics Capsule/SGL、Discovery、ANA 多路径、DH-HMAC-CHAP 认证等），可无缝混用（如 Linux NVMe-oF Host 连接 SPDK `nvmf_tgt`，或 SPDK Host 连接 Linux `nvmet`）。
2. **核心层与传输层（Transport）解耦**：均采用“通用协议核心 + 可插拔 Transport”的分层设计：
   - **Linux**：Host 侧 `drivers/nvme/host/core.c` + `pci.c / rdma.c / tcp.c / fc.c`；Target 侧 `drivers/nvme/target/core.c` + `rdma.c / tcp.c / fc.c / loop.c`。
   - **SPDK**：Host 侧 `lib/nvme/`（`nvme_ctrlr.c`、`nvme_transport.c` + `nvme_pcie.c` / `nvme_rdma.c` / `nvme_tcp.c` / `nvme_vfio_user.c`）；Target 侧 `lib/nvmf/`（`nvmf.c`、`transport.c` + `rdma.c` / `tcp.c` / `fc.c` / `vfio_user.c`）。
3. **多队列并发思想**：均利用 NVMe 原生多 Queue Pair 特性，将队列分散到多个 CPU 核上并行提交与收割 I/O，减少跨核争用。

### 6.2 核心架构差异总览

| 维度 | Linux 内核实现 | SPDK 实现 |
| :--- | :--- | :--- |
| **运行空间** | 内核态（驱动 + 块层 `blk-mq`） | 全用户态（通过 VFIO/UIO 直接映射 PCI BAR 进行 MMIO） |
| **I/O 触发机制** | **中断驱动为主**（辅以 `io_poll` / hybrid poll、NAPI） | **用户态轮询（PMD）为主**（现亦可选中断模式用于空闲节能） |
| **并发与锁模型** | `blk-mq` + workqueue，虽有 per-CPU 优化，但仍存在锁、原子操作和调度开销 | **Share-Nothing + 消息传递**；单核/单线程独占 qpair/poll group，I/O 路径**完全无锁** |
| **内存与 DMA** | 内核页分配器 + `bio`/`scatterlist` 动态 DMA 映射；缓冲 I/O 有拷贝和 Page Cache | 基于 DPDK **Hugepages** 预分配固定 DMA 内存，用户态直接**零拷贝** |
| **对外暴露形态** | 标准块设备 `/dev/nvmeXnY`、字符设备 `/dev/nvmeX`、完整 `sysfs`/`udev` 生态 | C 库直链应用（无内核块设备、不更新 `sysfs`）；通过 CUSE 可选暴露 `/dev/spdk/nvme*` |
| **配置与管理** | `configfs`（`nvmetcli`）、`ioctl`（`nvme-cli`） | JSON-RPC（`lib/nvmf/nvmf_rpc.c` / `scripts/rpc.py`）或 C API |

### 6.3 NVMe（本地与 Host 侧）实现细节对比

1. **主动驱动 vs 被动库**：
   - Linux 驱动是主动的，由硬件中断、软中断、内核线程和 `blk-mq` 自动推进 I/O 提交与完成。
   - SPDK `lib/nvme` 是**完全被动**的库（不自建后台线程，见 `doc/nvme.md`）。应用必须自行调度线程，并主动调用 `spdk_nvme_qpair_process_completions()` 轮询 CQ 并触发回调。
2. **I/O 路径开销**：
   - Linux：应用 I/O 需经系统调用（或 `io_uring`）→ VFS / 文件系统 → 通用块层（合并、调度、cgroups、`blk-mq`）→ NVMe 驱动 → 写 Doorbell → 中断返回。
   - SPDK：应用直调 `spdk_nvme_ns_cmd_read/write()`，用户态直接写 SQE 并通过 MMIO 写 Doorbell，绕过内核存储栈与上下文切换。
3. **中断模式双向演进**：
   - SPDK 发起端（PCIe 与 NVMe-oF RDMA，见 `doc/nvme_interrupt_mode.md`）现已支持**中断模式**，允许空闲时通过 fd 休眠降低 CPU 占用与功耗；Linux 则以中断为主，高负载时可选 `io_uring` + `HIPRI` 轮询。
4. **多进程共享与设备管理**：
   - Linux 由内核统一仲裁，任意进程可直接读写 `/dev/nvmeXnY`。
   - SPDK 解绑内核 `nvme` 驱动后由单进程独占 PCIe 设备；多进程访问需依赖 DPDK Primary/Secondary 共享内存模式（进程间不能共享 CPU 核，逻辑块互斥需应用自理），并通过 **NVMe-CUSE**（`lib/nvme/nvme_cuse.c`）在 `/dev/spdk/` 下模拟字符设备以兼容 `nvme-cli`/`smartctl`。
5. **热插拔处理**：
   - Linux 由 `pciehp` 直接响应并清理在途请求；SPDK 用户态访问已拔出设备的 PCI BAR 会触发 `SIGBUS`，驱动注册 `SIGBUS` 信号处理器将 BAR 重映射到占位内存，使在途 I/O 优雅报错而不致进程崩溃。
6. **多路径（Multipath）位置**：
   - Linux 在内核 NVMe 核心层原生集成多路径（`nvme_core.multipath=Y`）；SPDK 将底层 `lib/nvme` 保持轻量化，多路径与 ANA 故障切换实现在上层 `bdev_nvme` 模块（见 `doc/nvme_multipath.md`）。

### 6.4 NVMe-oF（Target 与网络传输）实现细节对比

1. **Target 端并发与调度模型**：
   - Linux (`nvmet`) 依赖内核 `workqueue` 与网络/RDMA 中断上下文协同处理，由 OS 调度器调度，存在跨核迁移与锁竞争。
   - SPDK (`lib/nvmf`) 引入规范之外的核心抽象 **`spdk_nvmf_poll_group`**（见 `doc/nvmf_tgt_pg.md`）：每个核/线程独占一个 Poll Group，统一轮询归属的网络 qpair 并在同一核上提交后端 bdev I/O，保持极高缓存亲和性；修改 Subsystem 配置时不对 I/O 路径加锁，而是通过异步 `pause` → 修改 → `resume` 状态机协调各线程。
2. **后端存储抽象**：
   - Linux `nvmet` 支持 `bdev`、`file` 与 `passthru`；SPDK `lib/nvmf` 将 Namespace 统一抽象为 **SPDK Bdev**（`lib/nvmf/ctrlr_bdev.c`），前端 RDMA/XLIO + 后端 SPDK NVMe bdev 组合可实现**全用户态零拷贝**。
3. **传输层差异**：
   - **RDMA**：Linux 调用内核 verbs；SPDK 调用用户态 `libibverbs`/`librdmacm`（`lib/nvmf/rdma.c`），对大页内存注册 MR（受网卡最大 MR 数限制，通常建议用 1GB 大页或 `-s` 预分配，见 `doc/nvmf.md`）。
   - **TCP**：Linux `nvme-tcp`/`nvmet-tcp` 运行在内核协议栈内，纯内核 TCP 场景免用户/内核拷贝；SPDK TCP（`lib/nvmf/tcp.c`）基于可插拔 `spdk_sock` 层，默认 POSIX/`io_uring` 会跨越内核栈，可通过对接**用户态 TCP 协议栈（如 NVIDIA XLIO）**实现全用户态 TCP NVMe-oF。
   - **FC 与特殊传输**：Linux 原生支持 `fc`/`loop`/`pci-epf`；SPDK Target 支持 `RDMA`/`TCP`/`FC`（依赖厂商用户态 LLD），还独有 **`vfio-user`**（`lib/nvmf/vfio_user.c` / `lib/nvme/nvme_vfio_user.c`），可将用户态 Subsystem 模拟为虚拟 NVMe PCIe 控制器暴露给 QEMU 虚拟机。

### 6.5 适用场景总结

- **优先选择 Linux 内核 NVMe / NVMe-oF**：需要标准块设备与文件系统（ext4/XFS）、依赖 LVM/dm-crypt/cgroups 等内核特性、追求低负载节能或纯内核 TCP 场景。
- **优先选择 SPDK NVMe / NVMe-oF**：构建高性能存储引擎、分布式存储后端、专用 NVMe-oF 存储阵列/JBOF 网关或虚拟化存储后端（vhost / vfio-user），目标是在有限 CPU 核数下榨干高速 NVMe SSD 与 RDMA/高速网卡的极限 IOPS 与微秒级尾延迟。

---

## 七、SPDK 本地 PCIe 4 KiB Read 快速路径剖析（流程图与源码入口）

以一笔典型 **4 KiB Read** 为例：`NSID = 1`（逻辑块 4 KiB）、`Opcode = 0x02`、`SLBA = 100`、`NLB = 0`（`lba_count = 1`）、`CID = 0x0007`，4 KiB 对齐缓冲区 **B**（由 `spdk_zmalloc(..., SPDK_MALLOC_DMA)` 从大页内存预先分配）。

### 7.1 概念层整体流程图

SQ、CQ 和缓冲区 B 均位于主机 **DPDK 大页（Hugepages）** 并提前完成固定 DMA/IOVA 映射；用户态应用直接通过 VFIO 映射的 PCI BAR 写 Doorbell，默认采用**无中断轮询**消费 CQE：

```mermaid
sequenceDiagram
    participant H as 应用 / SPDK 用户态驱动
    participant M as 主机大页内存：SQ、B、CQ
    participant D as SSD 控制器
    H->>M: ① 将 Read 命令写入 SQ[0]（含 B 的物理/IOVA 地址 PRP1）
    H->>D: ② 用户态直接 MMIO 写 SQ Tail 门铃，值为 1
    D->>M: ③ 发起 DMA 读，取走 SQ[0] 的命令
    D->>M: ④ 将 LBA 100 的 4 KiB 数据 DMA 写入 B
    D->>M: ⑤ 将完成条目写入 CQ[0]（置 Phase Tag = 1）
    Note over H,D: 默认轮询模式不触发中断，由应用主动轮询 CQ
    H->>M: ⑥ 轮询检查 CQ[0] 的 Phase Tag，按 CID 找回请求并执行回调
    H->>D: ⑦ 用户态直接 MMIO 写 CQ Head 门铃，值为 1
```

### 7.2 函数级时序图（PRP + 立即敲门铃 + 轮询完成）

```mermaid
sequenceDiagram
    participant APP as 用户态应用
    participant NVME as SPDK NVMe 通用层
    participant PCIE as SPDK PCIe 传输层
    participant M as 主机大页内存 SQ / B / CQ
    participant D as SSD 控制器

    Note over APP,D: ① 应用提交 Read（全用户态无锁）
    APP->>NVME: spdk_nvme_ns_cmd_read(ns, qpair, B, 100, 1, cb_fn, cb_arg, 0)
    NVME->>NVME: _nvme_ns_cmd_rw_req_init_contig() → nvme_allocate_request()<br/>从 qpair->free_req 取出预分配 nvme_request，记录 B 和 cb_fn
    NVME->>NVME: _nvme_ns_cmd_rw() → _nvme_ns_cmd_setup_request()<br/>填写 opc=0x02、nsid=1、SLBA=100、NLB=0
    NVME->>PCIE: nvme_qpair_submit_request() → _nvme_qpair_submit_request()<br/>→ nvme_transport_qpair_submit_request() → nvme_pcie_qpair_submit_request()
    PCIE->>PCIE: 从 pqpair->free_tr 取出空闲 nvme_tracker（挂入 outstanding_tr）<br/>赋值 req->cmd.cid = tr->cid（本例 0x0007）
    PCIE->>PCIE: nvme_pcie_qpair_build_contig_request() → nvme_pcie_prp_list_append()<br/>调用 nvme_pcie_vtophys() → spdk_vtophys() 查表得到 B 的 DMA 地址，填入 PRP1
    PCIE->>M: nvme_pcie_qpair_submit_tracker() → nvme_pcie_copy_command()<br/>将 64B 命令写入 pqpair->cmd[0]（SQ[0]），推进 sq_tail 为 1
    PCIE->>D: nvme_pcie_qpair_ring_sq_doorbell()<br/>spdk_wmb() 后 spdk_mmio_write_4(pqpair->sq_tdbl, 1)
    PCIE-->>APP: 逐层返回 0（异步提交结束，立即返回）

    Note over M,D: ② SSD 控制器取命令、DMA 搬运数据并写 CQE
    D->>M: 收到 SQ Tail=1，发起 PCIe DMA 读，取走 SQ[0] 的 Read 命令
    D->>M: 从介质/缓存读取 LBA 100，按 PRP1 发起 PCIe DMA 写入 B
    D->>M: 将 16B CQE（CID=0x0007、SQHD、状态、Phase=1）写入 CQ[0]

    Note over APP,D: ③ 应用主动轮询 CQ 并完成请求
    APP->>NVME: spdk_nvme_qpair_process_completions(qpair, max_completions)
    NVME->>PCIE: nvme_transport_qpair_process_completions()<br/>→ nvme_pcie_qpair_process_completions()
    PCIE->>M: 读取 cpl = &pqpair->cpl[cq_head]（CQ[0]）<br/>检查 cpl->status.p == pqpair->flags.phase，推进 cq_head 为 1
    PCIE->>PCIE: tr = &pqpair->tr[cpl->cid] 按 CID O(1) 定位原 tracker<br/>更新 pqpair->sq_head = cpl->sqhd
    PCIE->>NVME: nvme_pcie_qpair_complete_tracker()<br/>移出 outstanding_tr、queue_depth-- → nvme_complete_request()
    NVME->>NVME: _nvme_free_request() 归还 req 到 qpair->free_req
    NVME->>APP: 调用 cb_fn(cb_arg, cpl) 通知应用 B 中数据已就绪
    PCIE->>PCIE: 归还 tr 到 pqpair->free_tr（无需解除 DMA 映射）
    PCIE->>D: 本轮收割完毕 → nvme_pcie_qpair_ring_cq_doorbell()<br/>spdk_mmio_write_4(pqpair->cq_hdbl, 1)
    NVME->>NVME: 若 queued_req 非空，nvme_qpair_resubmit_requests() 补发排队请求
    NVME-->>APP: 返回本轮完成的 I/O 数量
```

### 7.3 四个核心源码入口对照

| 想弄清的问题 | 源码入口 |
| :--- | :--- |
| 如何从应用请求构造 NVMe Read 命令？ | `lib/nvme/nvme_ns_cmd.c`：`spdk_nvme_ns_cmd_read()`（L941-L968）、`_nvme_ns_cmd_rw_req_init_contig()`（L684-L702）、`_nvme_ns_cmd_setup_request()`（L207-L240） |
| 如何分配 `CID`、查 `B` 的物理地址并填 `PRP1`？ | `lib/nvme/nvme_pcie_common.c`：`nvme_pcie_qpair_submit_request()`（L1900-L1984）、`nvme_pcie_qpair_build_contig_request()`（L1329-L1345）、`nvme_pcie_prp_list_append()`（L1244-L1314） |
| 如何把命令写入 SQ 并直接敲用户态门铃？ | `lib/nvme/nvme_pcie_common.c`：`nvme_pcie_copy_command()` & `nvme_pcie_qpair_submit_tracker()`（L650-L710）；`lib/nvme/nvme_pcie_internal.h`：`nvme_pcie_qpair_ring_sq_doorbell()`（L249-L275） |
| 如何轮询 CQ、按 `CID` 匹配请求并触发回调？ | `lib/nvme/nvme_qpair.c`：`spdk_nvme_qpair_process_completions()`（L934-L1004）；`lib/nvme/nvme_pcie_common.c`：`nvme_pcie_qpair_process_completions()`（L873-L999）、`nvme_pcie_qpair_complete_tracker()`（L713-L761）；`lib/nvme/nvme_internal.h`：`nvme_complete_request()`（L1779-L1829） |

### 7.4 与 Linux PCIe 路径的关键差异点

- **零 `dma_map` / `dma_unmap` 开销**：Linux 每次提交要 `dma_map_bvec()`、完成时 `nvme_unmap_data()`；SPDK 的缓冲区 B 位于启动时已固定映射的大页中，提交时只需 `spdk_vtophys()` 做一次内存查表，完成时无需 unmap。
- **预分配与 `CID` O(1) 索引**：`nvme_request`（`qpair->free_req`）与 `nvme_tracker`（`pqpair->free_tr`）在创建 I/O qpair 时一次性预分配（`nvme_pcie_qpair_construct()`），直接用数组下标 `i` 作为 `tr->cid`，完成时通过 `&pqpair->tr[cpl->cid]` 实现 O(1) 定位。
- **微架构与门铃优化**：
  - `nvme_pcie_copy_command()` 在 x86 SSE2 下用 4 条 `_mm_stream_si128` 写合并指令写 64B SQE，减少 CPU Cache 污染。
  - 开启 `delay_cmd_submit` 时提交阶段只写 SQ 不敲门铃，等到 `nvme_pcie_qpair_process_completions()` 统一合批敲门铃；支持 Shadow Doorbell 的设备会先检查 `eventidx` 减少无谓 MMIO 写。
- **PCIe SGL 分支**：若控制器宣告支持 `SPDK_NVME_CTRLR_SGL_SUPPORTED`，会改走 `nvme_pcie_qpair_build_contig_hw_sgl_request()`，填入 `SPDK_NVME_SGL_TYPE_DATA_BLOCK` 到 `cmd.dptr.sgl1` 替代 `PRP1`。

---

## 八、`examples/nvme/hello_world/hello_world.c` 端到端源码精读

`examples/nvme/hello_world/hello_world.c` 是 `lib/nvme` 最基础的官方示例，演示了**不依赖 SPDK App/Bdev 框架、直调 NVMe 用户态驱动 API** 对所有 active namespace 完成“异步写 `"Hello world!"` 到 LBA 0 → 回调中异步读回校验 → 打印并清理”的完整闭环。默认探测本地 PCIe，加 `-r` 参数即可直接测试远端 NVMe-oF（TCP/RDMA）。

> ⚠️ **警告**：该示例会**直接覆写目标 NVMe 设备每个 active namespace 的 LBA 0（MBR/分区表位置）**，切勿在存有重要数据的盘上直接运行。

### 8.1 整体执行流程图

```mermaid
flowchart TD
    Start(["程序启动 main()"]) --> Init

    subgraph Init["1. 参数解析与环境初始化"]
        A1["parse_args() 解析参数（默认 PCIe，可 -r 指定 NVMe-oF）"]
        A2["spdk_env_init() 初始化大页内存与 PCI 环境"]
        A3{"启用 -V (VMD)?"}
        A4["spdk_vmd_init()"]
        A1 --> A2 --> A3
        A3 -- "是" --> A4
    end

    A3 -- "否" --> Probe
    A4 --> Probe

    subgraph Probe["2. 探测并挂载控制器与 Namespace"]
        B1["spdk_nvme_probe() 扫描设备"]
        B2["probe_cb() 返回 true，决定挂载"]
        B3["attach_cb() 控制器初始化完成，加入 g_controllers"]
        B4["遍历 active NS → register_ns() 加入 g_namespaces"]
        B1 --> B2 --> B3 --> B4
    end

    B4 --> CheckCtrlr{"g_controllers 为空?"}
    CheckCtrlr -- "是" --> Cleanup
    CheckCtrlr -- "否" --> LoopNS

    subgraph IO["3. hello_world() 逐个 Namespace 执行写-读校验"]
        LoopNS{"遍历下一个 ns_entry"}
        C1["spdk_nvme_ctrlr_alloc_io_qpair() 分配无锁 I/O 队列"]
        C2["准备 4 KiB 写缓冲（优先 map_cmb，否则 spdk_zmalloc DMA 内存）"]
        C3{"是 ZNS Namespace?"}
        C4["reset_zone_and_wait_for_completion() 重置 Zone 0"]
        C5["写入 'Hello world!' 到 buf → spdk_nvme_ns_cmd_write(LBA 0, cb=write_complete)"]
        Poll{"while (!is_completed)<br/>spdk_nvme_qpair_process_completions()"}

        WCB["write_complete() 回调<br/>释放写缓冲/unmap CMB → 新分配 4 KiB DMA 读缓冲<br/>提交 spdk_nvme_ns_cmd_read(LBA 0, cb=read_complete)"]
        RCB["read_complete() 回调<br/>校验 CQE 与 strcmp('Hello world!')<br/>打印结果 → spdk_free(buf) → is_completed = 1"]
        FreeQP["spdk_nvme_ctrlr_free_io_qpair() 释放队列"]

        LoopNS -- "有下一个" --> C1 --> C2 --> C3
        C3 -- "是" --> C4 --> C5
        C3 -- "否" --> C5
        C5 --> Poll
        Poll -- "无新 CQE" --> Poll
        Poll -- "收到 Write CQE" --> WCB --> Poll
        Poll -- "收到 Read CQE" --> RCB --> Poll
        Poll -- "is_completed == 1 退出循环" --> FreeQP --> LoopNS
    end

    LoopNS -- "全部处理完" --> Cleanup

    subgraph Cleanup["4. 清理与退出"]
        D1["cleanup() 释放链表节点"]
        D2["spdk_nvme_detach_async() + spdk_nvme_detach_poll() 卸载控制器"]
        D3["spdk_vmd_fini()（如启用）→ spdk_env_fini()"]
        D1 --> D2 --> D3
    end

    D3 --> End(["程序退出"])
```

### 8.2 启动与设备发现关键函数解析

#### 1) `parse_args()` 的作用（L422-L489）
在 `spdk_env_init()` 与 `spdk_nvme_probe()` 之前，设置默认探测目标并解析命令行选项：
- **默认配置**：`spdk_nvme_trid_populate_transport(&g_trid, SPDK_NVME_TRANSPORT_PCIE)` 默认扫描本地 PCIe；`g_trid.subnqn` 默认设为 `SPDK_NVMF_DISCOVERY_NQN`。
- **常用选项对照**：

| 选项 | 写入目标 | 作用 |
| :--- | :--- | :--- |
| `-r` / `--transport` | `g_trid`（`spdk_nvme_transport_id_parse()`） | 指定本地特定设备或远端 NVMe-oF（TCP/RDMA）地址、端口、NQN |
| `-d` / `--hugemem-size <MB>` | `env_opts->mem_size` | 指定 DPDK 预分配的大页内存大小（MB） |
| `-g` / `--mem-single-seg` | `env_opts->hugepage_single_segments` | 使用单个文件描述符管理 DPDK 内存段 |
| `-i` / `--shmem-grp-id <id>` | `env_opts->shm_id` | 共享内存组 ID（多进程共享同一 NVMe 设备） |
| `--iova-mode <va\|pa>` | `env_opts->iova_mode` | 指定 DPDK IOVA 模式（`va` 或 `pa`） |
| `-V` / `--enable-vmd` | `g_vmd = true` | 启用 Intel VMD 枚举（需编译时 `CONFIG_VMD=y`） |
| `-L` / `--logflag` | `spdk_log_set_flag()` | 打开特定模块调试日志（如 `-L nvme`） |

#### 2) `spdk_vmd_init()` 的作用（`lib/vmd/vmd.c`）
- **背景**：Intel VMD（Volume Management Device）将一批 NVMe SSD 收纳到独立 PCIe 子域中管理。当 BIOS 开启 VMD 且 VMD 控制器交给 SPDK（`vfio-pci`）后，其后的 NVMe 盘对常规 PCI 扫描不可见。
- **内部流程**：`spdk_vmd_init()` → `spdk_pci_enumerate()` 枚举 VMD 控制器 → `vmd_enum_cb()` 映射 VMD 配置空间与内存 BAR 并递归扫描子总线（`vmd_enumerate_devices()`）→ `vmd_init_end_device()` 对发现的 NVMe 控制器调用 `spdk_pci_hook_device()` 注册到 `spdk_pci_nvme_get_driver()`。
- **调用顺序**：必须在 `spdk_env_init()` **之后**、`spdk_nvme_probe()` **之前**调用；退出时对应调用 `spdk_vmd_fini()`。普通直连 PCIe 或 NVMe-oF 场景无需启用 `-V`。

### 8.3 `hello_world()` 核心代码逐段精讲（L187-L300）

#### 阶段 1：遍历 `g_namespaces` 与申请无锁 I/O Qpair（L189-L211）

- **局部变量职责**：
  - `ns_entry`：遍历 `g_namespaces`（由 `attach_cb()` → `register_ns()` 填充）的游标节点；若控制器下无 active namespace，循环体不会执行。
  - `sequence`：本轮“写 → 读”异步流程的上下文结构体（`struct hello_world_sequence`）。它是栈变量，之所以能安全传指针给异步回调，是因为本轮循环末尾会 `while (!sequence.is_completed)` 一直轮询至彻底结束。
  - `rc` / `sz`：分别接收 I/O 提交返回码和 `spdk_nvme_ctrlr_map_cmb()` 输出的 CMB 大小。
- **`spdk_nvme_ctrlr_alloc_io_qpair()` 4 大核心要点**（见 `include/spdk/nvme.h` L1959-L1979）：
  1. **I/O Qpair = SQ + CQ**：专门承载普通读写等 I/O 命令（区别于驱动内部维护的 Admin Queue）。
  2. **归属 Controller 而非 Namespace**：向 `ns_entry->ctrlr` 申请的任意 I/O qpair 均可向该控制器下任意 namespace 发 I/O。示例为简化按每轮现申请现释放；生产代码通常按 **工作线程 × 控制器** 分配并长期复用。
  3. **单线程无锁约束**：驱动层不对 qpair 加锁，提交 I/O 与轮询完成（`spdk_nvme_qpair_process_completions()`）必须在同一线程中执行。
  4. **默认自动建连与参数规则**：传 `NULL, 0` 时采用 `spdk_nvme_ctrlr_get_default_io_qpair_opts()` 默认配置并**默认完成连接（connect）**；`opts` 为 `NULL` 时第 3 参数必须传 `0`，否则传 `sizeof(struct spdk_nvme_io_qpair_opts)` 用于 ABI 兼容。

```c
static void
hello_world(void)
{
	struct ns_entry			*ns_entry;  // 遍历 g_namespaces 的当前节点
	struct hello_world_sequence	sequence;   // 本轮异步 写->读 上下文（靠本轮末尾轮询保证生命周期）
	int				rc;         // I/O 提交返回码
	size_t				sz;         // 接收 CMB 映射出来的缓冲区大小

	// 遍历 probe 阶段注册到 g_namespaces 链表的所有 active namespace
	TAILQ_FOREACH(ns_entry, &g_namespaces, link) {
		// 向所属控制器申请一个 I/O qpair（SQ+CQ），并默认完成建连
		ns_entry->qpair = spdk_nvme_ctrlr_alloc_io_qpair(ns_entry->ctrlr, // 目标控制器
								 NULL,            // 使用默认队列配置（同时自动 connect）
								 0);              // opts 为 NULL 时必须为 0；否则填 sizeof(*opts)
		if (ns_entry->qpair == NULL) {
			printf("ERROR: spdk_nvme_ctrlr_alloc_io_qpair() failed\n");
			return;
		}
```

#### 阶段 2：准备 4 KiB 写缓冲区（CMB 优先 + DMA 大页回退）与上下文初始化（L213-L235）

- **仅用于 Write I/O，以及 `using_cmb_io` 的真正作用**：此处准备的 `sequence.buf` 专供 Write 使用；写完后在 `write_complete()`（L129-L135）会根据 `using_cmb_io` 决定调 `spdk_nvme_ctrlr_unmap_cmb()` 还是 `spdk_free()` 释放它，并**重新 `spdk_zmalloc()` 一块清零主机内存**用于 Read I/O。
- **`spdk_nvme_ctrlr_map_cmb()` 返回 `NULL` 的常见原因**（见 `lib/nvme/nvme_pcie.c` L425-L482）：硬件未开 CMB、传输为 NVMe-oF（非本地 PCIe）、CMB 已被用于 SQ（`opts.use_cmb_sqs`）、CMB 仅支持 SQS 不支持数据读写（WDS/RDS），或可用 CMB 空间小于 4 MiB。
- **为什么不能用 `malloc()`**：`spdk_zmalloc(..., SPDK_MALLOC_DMA)` 分配的 DPDK 大页内存是 **pinned（锁定物理内存不被 OS 换出）** 且已在 SPDK 内存子系统中注册 VA → IOVA 映射，硬件才能安全 DMA。
- **⚠️ `spdk_zmalloc()` 第 3 参数注意**（见 `include/spdk/env.h` L114-L121）：第 3 参数是历史遗留的 `uint64_t *unused`，**现已废弃且必须传 `NULL`**（传入非 `NULL` 会直接分配失败返回 `NULL`；SPDK 提交命令时内部会自动完成 VA → IOVA 地址转换）。

```c
		// 优先尝试映射 CMB（Controller Memory Buffer：控制器通过 PCIe BAR 暴露给主机的板载 DRAM）
		// using_cmb_io 用于记录来源，供 write_complete() 选择 unmap_cmb 或 spdk_free 释放
		sequence.using_cmb_io = 1;
		sequence.buf = spdk_nvme_ctrlr_map_cmb(ns_entry->ctrlr, &sz);

		// 不支持 CMB 或可用空间不足 4KB，回退到主机侧 pinned DMA 大页内存
		if (sequence.buf == NULL || sz < 0x1000) {
			sequence.using_cmb_io = 0;
			/*
			 * spdk_zmalloc 参数：
			 *   size      0x1000               : 分配 4KB 并清零（够放 1 个 512B/4KB LBA；正式代码建议按扇区大小动态计算）
			 *   align     0x1000               : 按 4KB 对齐（须为 2 的幂）
			 *   unused    NULL                 : 废弃参数，必须传 NULL，否则直接分配失败
			 *   numa_id   SPDK_ENV_NUMA_ID_ANY : 允许从任意 NUMA 节点分配
			 *   flags     SPDK_MALLOC_DMA      : 分配可用于硬件 DMA 的内存
			 */
			sequence.buf = spdk_zmalloc(0x1000, 0x1000, NULL, SPDK_ENV_NUMA_ID_ANY, SPDK_MALLOC_DMA);
		}
		if (sequence.buf == NULL) {
			printf("ERROR: write buffer allocation failed\n");
			return; // 示例简化直接返回（长期运行服务中应先释放前面申请的 ns_entry->qpair）
		}

		// 初始化异步上下文
		sequence.is_completed = 0;      // 0: 未完成；read_complete() 置 1 表示整套 写->读 结束，置 2 表示出错
		sequence.ns_entry = ns_entry;   // 绑定当前 namespace 节点，供回调获取 ns/ctrlr/qpair
```

#### 阶段 3：`spdk_nvme_ns_cmd_write()` 异步提交与链式回调闭环（L250-L298）

1. **8 个参数详解**（见 `include/spdk/nvme.h` L3721-L3745）：
   ```c
   rc = spdk_nvme_ns_cmd_write(ns_entry->ns,     // 目标 Namespace（决定 NSID）
                               ns_entry->qpair,  // 无锁 I/O qpair（须与轮询同线程）
                               sequence.buf,     // 待写数据虚拟地址（回调触发前不可释放/修改）
                               0,                // 起始 LBA（LBA 0，会覆写分区表！）
                               1,                // 写入扇区数（lba_count）
                               write_complete,   // 完成回调：void (*)(void *arg, const struct spdk_nvme_cpl *cpl)
                               &sequence,        // 透传给回调的上下文指针（arg）
                               0);               // io_flags（如 FUA/LIMITED_RETRY/PRCHK_*，0 为默认）
   ```
2. **底层 4 步执行**（`lib/nvme/nvme_ns_cmd.c` L1251-L1277）：
   - 校验 `io_flags` 合法性 → 从 `qpair` 请求池取 `struct nvme_request` → 构造 `SPDK_NVME_OPC_WRITE` SQE（若超过 MDTS 则自动拆分）→ `nvme_qpair_submit_request()` 将虚拟地址转 IOVA 填入 PRP/SGL，写入 SQ 并敲 Doorbell（或经 Fabrics 发送）后立即返回。
3. **两阶段错误处理区分**：
   - **提交阶段失败（`rc != 0`）**：命令未发出，不会触发回调。常见返回码：`-EINVAL`（参数/标志非法）、`-ENOMEM`（qpair 请求池满，生产代码通常先轮询收割再重试）、`-ENXIO`（qpair 传输层断开/失败）。
   - **硬件执行失败（`rc == 0`，但回调报错）**：如介质错误、LBA 越界、ZNS 未 Reset Zone 等，由硬件写入 CQE，在 `write_complete()` / `read_complete()` 中通过 `spdk_nvme_cpl_is_error(completion)` 检出。
4. **异步链式流转闭环**：
   ```text
   snprintf(sequence.buf, ..., "Hello world!")
           │
           ▼
   spdk_nvme_ns_cmd_write(..., write_complete, &sequence, 0)   ← 异步投递写命令，立刻返回 rc=0
           │
           ▼
   while (!sequence.is_completed)
       spdk_nvme_qpair_process_completions(ns_entry->qpair, 0) ← 应用主动轮询 CQ
           │
           ├─ 收到 Write CQE ──► write_complete(&sequence, cpl)
           │                      ├─ 释放写缓冲（unmap_cmb 或 spdk_free）
           │                      ├─ spdk_zmalloc 新读缓冲
           │                      └─ spdk_nvme_ns_cmd_read(..., read_complete, &sequence, 0)
           │
           └─ 收到 Read CQE  ──► read_complete(&sequence, cpl)
                                  ├─ 校验内容 == "Hello world!" 并打印
                                  ├─ spdk_free 释放读缓冲
                                  └─ sequence.is_completed = 1 ──► 退出 while 循环并释放 qpair
   ```
