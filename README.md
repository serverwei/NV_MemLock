# NV_MemLock

[English](README.md) | [简体中文](README_CN.md)

A lightweight **native Windows Service** written in C++ using NVML to keep GPU memory clocks locked within the stable high-frequency range (`6801–7001 MHz`, P2–P0) on **16GB-modded NVIDIA GeForce RTX 3070** graphics cards.

## Background

RTX 3070 cards hardware-modded from 8GB to 16GB GDDR6 still run signed 8GB VBIOS power/voltage tables. Under full 3D/compute load they are typically rock-solid, but at idle or during light UI transitions (such as Windows boot, lock-screen animations, or waking from display sleep), dropping to low P-states (`P8: 405 MHz` / `P5: 810 MHz` / `P3: 5001 MHz`) and transitioning back to `P0` frequently triggers display driver crashes (TDR / black screen).

`NV_MemLock` starts early during Windows boot as a native service, locks the memory clock immediately, and listens directly to Windows power, display, and session events to re-lock within milliseconds whenever the GPU wakes up.

## Features

- **Native Windows Service (No NSSM required)**: Runs directly under Windows Service Control Manager (`SERVICE_AUTO_START`) with automatic failure recovery, minimizing startup latency.
- **Model + VRAM Auto-Matching**: Automatically identifies 16GB-modded RTX 3070 GPUs via `nvmlDeviceGetName` (`RTX 3070`, excluding `Ti` / `Laptop`) and `nvmlDeviceGetMemoryInfo` (`15000–17000 MiB`). No hardcoded GPU UUID needed; supports multi-GPU setups and exits cleanly if no matching GPU is present.
- **Immediate Unconditional Lock**: Applies `nvmlDeviceSetMemoryLockedClocks(6801, 7001)` immediately upon initialization without waiting for a clock drop.
- **CUDA-Friendly Lock Range (`6801–7001 MHz`)**: Allows natural switching between `P2` (`6801 MHz`, NVIDIA CUDA Force P2 State) and `P0` (`7001 MHz`, 3D/Gaming) without fighting the driver, while blocking `P3` (`5001 MHz`), `P5` (`810 MHz`), and `P8` (`405 MHz`).
- **Instant Event-Driven Re-Lock**: Subscribes to `SERVICE_CONTROL_POWEREVENT` (resume from sleep/hibernate, `GUID_CONSOLE_DISPLAY_STATE`, `GUID_SESSION_DISPLAY_STATUS`) and `SERVICE_CONTROL_SESSIONCHANGE` (logon, lock, unlock, console connect) to re-apply the lock immediately.
- **Adaptive Guard & TDR Recovery**: Polls at `250 ms` during the first 30s after boot and 10s after any wake event, then relaxes to `1000 ms` steady-state; automatically re-initializes NVML if a driver reset (`NVML_ERROR_GPU_IS_LOST`) occurs.
- **Built-in Rotating Logs**: Writes timestamped logs to `NV_MemLock.log` in the executable directory (auto-rotates at 2 MB).

## Prerequisites

- Windows 10 / 11 (x64)
- NVIDIA Display Driver (provides `nvml.dll`)
- To build from source:
  - Visual Studio 2022 (`v143` toolset, C++20)
  - NVIDIA CUDA Toolkit (`CUDA_PATH` environment variable set, used for `nvml.h` and `nvml.lib`)

## Build

Open `NV_MemLock.sln` in Visual Studio 2022 and build **Release | x64**, or build from a VS 2022 Developer Command Prompt:

```bat
msbuild NV_MemLock.sln /p:Configuration=Release /p:Platform=x64 /m
```

Output binary: `x64\Release\NV_MemLock.exe`

## Installation & Usage

### Option 1: Using Helper Scripts (Recommended)

1. Right-click `install_service.bat` and select **Run as administrator**.
   - Automatically stops/removes any existing `NV_MemLock` service (including older NSSM wrappers), installs the native service, and starts it.
2. To uninstall, right-click `uninstall_service.bat` and select **Run as administrator**.

*(Note: If you copy `NV_MemLock.exe` and the `.bat` scripts to a custom deployment folder such as `Program Files\NV_MemLock`, make sure `EXE_PATH` in the scripts points to `%~dp0NV_MemLock.exe`.)*

### Option 2: Command-Line Flags

Run from an **Administrator** command prompt:

```bat
NV_MemLock.exe --install     # Install and start the native Windows service
NV_MemLock.exe --uninstall   # Stop and remove the Windows service
NV_MemLock.exe --console     # Run interactively in console for debugging (Ctrl+C to exit)
NV_MemLock.exe --help        # Show usage
```

## Configuration

All tunable parameters are defined at the top of `NV_MemLock.cpp`:

| Macro | Default | Description |
| :--- | :--- | :--- |
| `TARGET_GPU_NAME_MATCH` | `"RTX 3070"` | Substring required in GPU model name |
| `TARGET_GPU_NAME_EXCLUDE` | `"Ti"` | Substring excluded from GPU model name |
| `TARGET_GPU_NAME_EXCLUDE2` | `"Laptop"` | Second excluded substring |
| `TARGET_VRAM_MIN_MIB` | `15000ULL` | Minimum total VRAM (MiB) to match |
| `TARGET_VRAM_MAX_MIB` | `17000ULL` | Maximum total VRAM (MiB) to match |
| `TRIGGER_MIN_CLOCK` | `6500` | Re-lock trigger threshold (MHz), sits between P3 (`5001`) and P2 (`6801`) |
| `MEM_MIN_CLOCK` | `6801` | Minimum locked memory clock (MHz, P2) |
| `MEM_MAX_CLOCK` | `7001` | Maximum locked memory clock (MHz, P0) |
| `LOCK_GPU_CLOCK_ENABLE` | `0` | Set to `1` to also enforce a GPU core clock floor (`GPU_MIN_CLOCK`–`GPU_MAX_CLOCK`) |

## Recommended System Settings

Because no user-mode service can run before the kernel display driver (`nvlddmkm.sys`) initializes, pairing `NV_MemLock` with the following settings gives the best boot-time stability:

1. **NVIDIA Control Panel** → *Manage 3D Settings* → Global *Power management mode* → **Prefer maximum performance**.
2. **Disable Windows Fast Startup** (*Control Panel → Power Options → Choose what the power buttons do* → uncheck *Turn on fast startup*), preventing hibernate-resume clock resets on boot.

## Sample Log (`NV_MemLock.log`)

```text
[2026-12-23 15:13:27.357] > [Service] Native service running.
[2026-12-23 15:13:27.357] > Guard loop started.
[2026-12-23 15:13:27.418] > [Init] NVML initialized.
[2026-12-23 15:13:27.446] > [Init] Matched GPU #0: NVIDIA GeForce RTX 3070 (16384 MiB, GPU-xxxxxxxx-...)
[2026-12-23 15:13:27.463] > [Lock] [GPU #0] (startup) Memory clock locked to 6801-7001 MHz.
[2026-12-23 15:13:28.249] > [Event] WTS_SESSION_LOGON -> triggering immediate re-lock.
[2026-12-23 15:13:28.251] > [Lock] [GPU #0] (wake-event) Memory clock locked to 6801-7001 MHz.
```
