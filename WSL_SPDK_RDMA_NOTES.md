# SPDK Windows + WSL2（D 盘）最小化搭建、调试与 NVMe / NVMe-oF（RDMA）学习实践笔记

> 本文档完整整理了在 Windows 11 环境下从零解决 SPDK 头文件报错、安装落盘 D 盘的 WSL2 Ubuntu 24.04、复用系统 DPDK 23.11.7 最小化编译运行 SPDK、配置 VS Code Remote-WSL 与 GDB 断点调试，以及聚焦 **NVMe 与 NVMe-oF（重点 RDMA）** 的源码学习与调试路线。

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
