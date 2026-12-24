# NV_MemLock

[English](README.md) | [简体中文](README_CN.md)

一个基于 NVML 编写的轻量级 **Windows 原生系统服务**，用于将 **魔改 16G 显存的 NVIDIA GeForce RTX 3070** 显卡的显存频率锁定在稳定的高频区间（`6801–7001 MHz`，即 P2–P0），防止开机、锁屏动画或息屏唤醒时因低功耗切频导致驱动崩溃。

## 背景说明

由 8GB 魔改至 16GB GDDR6 的 RTX 3070 依然运行官方签名的 8GB VBIOS 功耗与电压表。这类显卡在游戏、AI 等高负载下通常非常稳定，但在桌面待机、开机加载或锁屏全屏动画等轻负载场景下，显卡降频至低功耗档位（`P8: 405 MHz` / `P5: 810 MHz` / `P3: 5001 MHz`）并瞬间拉回 `P0` 时，极易掉压触发显卡驱动崩溃（TDR / 黑屏 / 花屏）。

`NV_MemLock` 以原生 Windows 服务形式在开机早期启动，初始化后无条件立即锁频，并直接监听系统电源、显示器亮屏及会话锁屏/解锁事件，在毫秒级内完成重锁。

## 核心特性

- **原生 Windows 服务（无需 NSSM）**：直接接入 Windows 服务控制管理器（`SERVICE_AUTO_START`），自带异常 1 秒自动重启恢复策略，省去 NSSM 包装开销，开机介入更早。
- **按“型号 + 显存容量”自动识别**：通过 `nvmlDeviceGetName`（包含 `RTX 3070` 且排除 `Ti` / `Laptop`）与 `nvmlDeviceGetMemoryInfo`（`15000–17000 MiB`）精准匹配 16G 魔改卡。无需硬编码显卡 UUID，支持多卡，换回其他显卡时自动识别并干净退出，不会误锁。
- **启动即无条件锁频**：初始化拿到显卡后立刻调用 `nvmlDeviceSetMemoryLockedClocks(6801, 7001)`，不会因开机瞬间恰好处于高频而跳过锁定。
- **兼容 CUDA 的高频安全区间（`6801–7001 MHz`）**：允许驱动在 `P2`（`6801 MHz`，CUDA 默认 Force P2 State 档位）和 `P0`（`7001 MHz`，3D/游戏满速）之间自然切换，不与 CUDA 冲突，同时彻底屏蔽 `P3`（`5001 MHz`）、`P5`（`810 MHz`）与 `P8`（`405 MHz`）。
- **毫秒级事件驱动重锁**：监听 `SERVICE_CONTROL_POWEREVENT`（睡眠/休眠唤醒、显示器亮屏 `GUID_CONSOLE_DISPLAY_STATE` / `GUID_SESSION_DISPLAY_STATUS`）和 `SERVICE_CONTROL_SESSIONCHANGE`（登录、锁屏、解锁、控制台切换），事件到达瞬间立刻重新锁频。
- **两阶段自适应守护 + TDR 自动恢复**：开机前 30 秒及每次唤醒后 10 秒内以 `250 ms` 高频巡检，稳定后降为 `1000 ms` 低开销巡检；发生驱动重置（`NVML_ERROR_GPU_IS_LOST`）时自动重建 NVML 会话。
- **内置日志轮转**：日志自动输出至程序同目录的 `NV_MemLock.log`（超过 2 MB 自动轮转备份为 `.old`）。

## 环境要求

- Windows 10 / 11 (x64)
- NVIDIA 显卡驱动（系统自带 `nvml.dll`）
- 如需自行编译：
  - Visual Studio 2022（`v143` 工具集，C++20）
  - NVIDIA CUDA Toolkit（需配置 `CUDA_PATH` 环境变量，用于引用 `nvml.h` 和 `nvml.lib`）

## 编译方法

使用 Visual Studio 2022 打开 `NV_MemLock.sln`，选择 **Release | x64** 生成；或在 VS 2022 开发者命令提示符中执行：

```bat
msbuild NV_MemLock.sln /p:Configuration=Release /p:Platform=x64 /m
```

编译产物：`x64\Release\NV_MemLock.exe`

## 安装与使用

### 方式一：使用批处理脚本（推荐）

1. 右键 `install_service.bat`，选择 **以管理员身份运行**。
   - 自动停止并清理旧版 `NV_MemLock` 服务（包括此前用 NSSM 安装的同名服务），注册并启动新版原生服务。
2. 卸载时右键 `uninstall_service.bat`，选择 **以管理员身份运行**。

*（提示：如果将 `NV_MemLock.exe` 和脚本复制到独立目录如 `Program Files\NV_MemLock` 部署，请确保脚本中的 `EXE_PATH` 使用 `%~dp0NV_MemLock.exe`，避免以管理员运行时工作目录切换导致找不到文件。）*

### 方式二：命令行参数

在 **管理员** 命令行中执行：

```bat
NV_MemLock.exe --install     # 安装并启动原生 Windows 服务
NV_MemLock.exe --uninstall   # 停止并卸载服务
NV_MemLock.exe --console     # 控制台前台交互模式运行（调试用，Ctrl+C 退出）
NV_MemLock.exe --help        # 查看帮助
```

## 参数配置

所有可调参数均位于 `NV_MemLock.cpp` 顶部：

| 宏定义 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `TARGET_GPU_NAME_MATCH` | `"RTX 3070"` | 目标显卡型号需包含的关键字 |
| `TARGET_GPU_NAME_EXCLUDE` | `"Ti"` | 排除的型号关键字 |
| `TARGET_GPU_NAME_EXCLUDE2` | `"Laptop"` | 第二个排除的型号关键字 |
| `TARGET_VRAM_MIN_MIB` | `15000ULL` | 匹配的显存总量下限（MiB） |
| `TARGET_VRAM_MAX_MIB` | `17000ULL` | 匹配的显存总量上限（MiB） |
| `TRIGGER_MIN_CLOCK` | `6500` | 巡检重锁阈值（MHz），位于 P3（`5001`）与 P2（`6801`）之间 |
| `MEM_MIN_CLOCK` | `6801` | 锁定显存频率下限（MHz，对应 P2 档） |
| `MEM_MAX_CLOCK` | `7001` | 锁定显存频率上限（MHz，对应 P0 档） |
| `LOCK_GPU_CLOCK_ENABLE` | `0` | 设为 `1` 可同时开启核心最低频率保底（`GPU_MIN_CLOCK`–`GPU_MAX_CLOCK`） |

## 推荐配合的系统设置

由于任何用户态服务都晚于内核显卡驱动（`nvlddmkm.sys`）初始化，强烈建议同时配置以下两项以覆盖服务启动前的真空期：

1. **NVIDIA 控制面板** → `管理 3D 设置` → 全局 `电源管理模式` 设为 **最高性能优先**。
2. **关闭 Windows 快速启动**（`控制面板 → 电源选项 → 选择电源按钮的功能` → 取消勾选 **启用快速启动**），避免开机实际走休眠恢复流程导致锁频失效。

## 运行日志示例（`NV_MemLock.log`）

```text
[2026-12-23 15:13:27.357] > [Service] Native service running.
[2026-12-23 15:13:27.357] > Guard loop started.
[2026-12-23 15:13:27.418] > [Init] NVML initialized.
[2026-12-23 15:13:27.446] > [Init] Matched GPU #0: NVIDIA GeForce RTX 3070 (16384 MiB, GPU-xxxxxxxx-...)
[2026-12-23 15:13:27.463] > [Lock] [GPU #0] (startup) Memory clock locked to 6801-7001 MHz.
[2026-12-23 15:13:28.249] > [Event] WTS_SESSION_LOGON -> triggering immediate re-lock.
[2026-12-23 15:13:28.251] > [Lock] [GPU #0] (wake-event) Memory clock locked to 6801-7001 MHz.
```
