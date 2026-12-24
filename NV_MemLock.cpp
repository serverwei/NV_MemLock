#include <Windows.h>
#include <WtsApi32.h>
#include <nvml.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#pragma comment(lib, "nvml.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")

// ============================================================================
// Configuration
// ============================================================================
// Target GPU matching criteria (model name + VRAM range in MiB)
#define TARGET_GPU_NAME_MATCH    "RTX 3070"
#define TARGET_GPU_NAME_EXCLUDE  "Ti"     // Exclude non-target variants; set "" to disable
#define TARGET_GPU_NAME_EXCLUDE2 "Laptop" // Exclude mobile variants; set "" to disable
#define TARGET_VRAM_MIN_MIB      15000ULL // 16 GB modded VRAM lower bound (excludes 8 GB stock)
#define TARGET_VRAM_MAX_MIB      17000ULL // 16 GB modded VRAM upper bound
#define NO_MATCH_RETRY_MAX       100      // Max retries (~10s) when GPUs are enumerated but none match

#define SERVICE_NAME             "NV_MemLock"
#define SERVICE_DISPLAY_NAME     "NVIDIA Memory Clock Lock Service"
#define SERVICE_DESCRIPTION_TEXT "Locks RTX 3070 16GB GPU memory clock at boot and on display/power wake to prevent P8-P0 transition crashes."

#define TRIGGER_MIN_CLOCK        6500 // MHz: below P2 (6801 MHz), triggers re-lock on P3/P5/P8 drop
#define MEM_MIN_CLOCK            6801 // MHz: P2 (CUDA) floor, allows smooth P2 <-> P0 switching
#define MEM_MAX_CLOCK            7001 // MHz: P0 max memory clock

// Optional: also enforce a minimum GPU core clock floor (0 = disabled, 1 = enabled)
#define LOCK_GPU_CLOCK_ENABLE    0
#define GPU_MIN_CLOCK            1000 // MHz
#define GPU_MAX_CLOCK            2100 // MHz

// Timing parameters (milliseconds)
#define INIT_RETRY_INTERVAL_MS   100   // Fast retry while waiting for nvlddmkm / NVML at early boot
#define FAST_POLL_INTERVAL_MS    250   // High-frequency guard during boot / wake window
#define NORMAL_POLL_INTERVAL_MS  1000  // Steady-state guard interval
#define BOOT_FAST_GUARD_MS       30000 // Keep fast polling for 30s after startup/recovery
#define WAKE_FAST_GUARD_MS       10000 // Keep fast polling for 10s after wake/unlock/display-on
#define LOG_MAX_BYTES            (2 * 1024 * 1024)

// GUID_CONSOLE_DISPLAY_STATE: {6FE69556-704A-47A0-8F24-C28D936FDA47}
static const GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

// GUID_SESSION_DISPLAY_STATUS: {2B84C20E-AD23-4DDF-93DB-05FFBD7EFCA5}
static const GUID kGuidSessionDisplayStatus = {
    0x2b84c20e, 0xad23, 0x4ddf, { 0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5 }
};

// ============================================================================
// Global State
// ============================================================================
static SERVICE_STATUS        g_serviceStatus        = {};
static SERVICE_STATUS_HANDLE g_serviceStatusHandle  = nullptr;
static HPOWERNOTIFY          g_hConsoleDisplayNotif = nullptr;
static HPOWERNOTIFY          g_hSessionDisplayNotif = nullptr;

static HANDLE                g_hStopEvent           = nullptr;
static HANDLE                g_hWakeEvent           = nullptr;
static std::atomic<bool>     g_forceRelock{ false };
static std::atomic<ULONGLONG> g_fastGuardUntilMs{ 0 };
static std::atomic<bool>     g_consoleMode{ false };

static std::mutex            g_logMutex;
static std::string           g_logFilePath;

// ============================================================================
// Utilities & Logging
// ============================================================================
static std::string GetExePath()
{
    char buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    return std::string(buf, len);
}

static std::string GetExeDir()
{
    std::string exe = GetExePath();
    size_t pos      = exe.find_last_of("\\/");
    return (pos == std::string::npos) ? "." : exe.substr(0, pos);
}

static std::string GetTimeStamp()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "[%04u-%02u-%02u %02u:%02u:%02u.%03u]",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

static void InitLogPath()
{
    g_logFilePath = GetExeDir() + "\\NV_MemLock.log";
}

static void RotateLogIfNeeded()
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(g_logFilePath.c_str(), GetFileExInfoStandard, &fad)) {
        return;
    }
    ULONGLONG fileSize = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    if (fileSize >= LOG_MAX_BYTES) {
        std::string backupPath = g_logFilePath + ".old";
        MoveFileExA(g_logFilePath.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

static void LogMessage(const std::string &msg)
{
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::string line = GetTimeStamp() + " > " + msg;

    if (g_consoleMode.load()) {
        std::cout << line << std::endl;
    }

    if (!g_logFilePath.empty()) {
        RotateLogIfNeeded();
        std::ofstream ofs(g_logFilePath, std::ios::app);
        if (ofs.is_open()) {
            ofs << line << '\n';
        }
    }
}

static bool WaitInterruptible(DWORD timeoutMs)
{
    if (!g_hStopEvent) {
        Sleep(timeoutMs);
        return false;
    }
    DWORD ret = WaitForSingleObject(g_hStopEvent, timeoutMs);
    return (ret == WAIT_OBJECT_0);
}

static void ExtendFastGuard(DWORD durationMs)
{
    ULONGLONG target = GetTickCount64() + durationMs;
    ULONGLONG cur    = g_fastGuardUntilMs.load();
    while (cur < target && !g_fastGuardUntilMs.compare_exchange_weak(cur, target)) {
    }
}

static void TriggerImmediateRelock(const char *reason)
{
    LogMessage(std::string("[Event] ") + reason + " -> triggering immediate re-lock.");
    ExtendFastGuard(WAKE_FAST_GUARD_MS);
    g_forceRelock.store(true);
    if (g_hWakeEvent) {
        SetEvent(g_hWakeEvent);
    }
}

// ============================================================================
// NVML Clock Locking & Recovery
// ============================================================================
struct TargetGpu
{
    nvmlDevice_t       handle  = nullptr;
    unsigned int       index   = 0;
    std::string        name;
    std::string        uuid;
    unsigned long long vramMiB = 0;
};

static bool IsTargetGpu(const char *name, unsigned long long vramMiB)
{
    if (!name || std::strstr(name, TARGET_GPU_NAME_MATCH) == nullptr) {
        return false;
    }
    if (TARGET_GPU_NAME_EXCLUDE[0] != '\0' && std::strstr(name, TARGET_GPU_NAME_EXCLUDE) != nullptr) {
        return false;
    }
    if (TARGET_GPU_NAME_EXCLUDE2[0] != '\0' && std::strstr(name, TARGET_GPU_NAME_EXCLUDE2) != nullptr) {
        return false;
    }
    return (vramMiB >= TARGET_VRAM_MIN_MIB && vramMiB <= TARGET_VRAM_MAX_MIB);
}

static nvmlReturn_t DiscoverTargetGpus(std::vector<TargetGpu> &outTargets, unsigned int &outTotalCount)
{
    outTargets.clear();
    outTotalCount = 0;

    nvmlReturn_t ret = nvmlDeviceGetCount(&outTotalCount);
    if (ret != NVML_SUCCESS) {
        return ret;
    }

    for (unsigned int i = 0; i < outTotalCount; ++i) {
        nvmlDevice_t dev = nullptr;
        if (nvmlDeviceGetHandleByIndex(i, &dev) != NVML_SUCCESS) {
            continue;
        }

        char name[NVML_DEVICE_NAME_V2_BUFFER_SIZE] = "Unknown GPU";
        if (nvmlDeviceGetName(dev, name, sizeof(name)) != NVML_SUCCESS) {
            continue;
        }

        nvmlMemory_t memInfo{};
        if (nvmlDeviceGetMemoryInfo(dev, &memInfo) != NVML_SUCCESS) {
            continue;
        }

        unsigned long long vramMiB = memInfo.total / (1024ULL * 1024ULL);
        if (IsTargetGpu(name, vramMiB)) {
            char uuid[NVML_DEVICE_UUID_V2_BUFFER_SIZE] = "Unknown UUID";
            nvmlDeviceGetUUID(dev, uuid, sizeof(uuid));

            TargetGpu gpu{};
            gpu.handle  = dev;
            gpu.index   = i;
            gpu.name    = name;
            gpu.uuid    = uuid;
            gpu.vramMiB = vramMiB;
            outTargets.push_back(std::move(gpu));
        }
    }

    return NVML_SUCCESS;
}

static void LogDetectedGpus(unsigned int totalCount)
{
    for (unsigned int i = 0; i < totalCount; ++i) {
        nvmlDevice_t dev = nullptr;
        if (nvmlDeviceGetHandleByIndex(i, &dev) != NVML_SUCCESS) {
            continue;
        }
        char name[NVML_DEVICE_NAME_V2_BUFFER_SIZE] = "Unknown GPU";
        nvmlDeviceGetName(dev, name, sizeof(name));

        nvmlMemory_t memInfo{};
        unsigned long long vramMiB = 0;
        if (nvmlDeviceGetMemoryInfo(dev, &memInfo) == NVML_SUCCESS) {
            vramMiB = memInfo.total / (1024ULL * 1024ULL);
        }

        std::ostringstream oss;
        oss << "[Info] Detected GPU #" << i << ": " << name << " (" << vramMiB << " MiB)";
        LogMessage(oss.str());
    }
}

static bool IsFatalNvmlError(nvmlReturn_t ret)
{
    return ret == NVML_ERROR_GPU_IS_LOST ||
           ret == NVML_ERROR_UNINITIALIZED ||
           ret == NVML_ERROR_DRIVER_NOT_LOADED ||
           ret == NVML_ERROR_RESET_REQUIRED ||
           ret == NVML_ERROR_UNKNOWN;
}

static nvmlReturn_t ApplyClockLock(const TargetGpu &gpu, const char *reason, unsigned int prevClock = 0, bool hasPrevClock = false)
{
    nvmlReturn_t memRet = nvmlDeviceSetMemoryLockedClocks(gpu.handle, MEM_MIN_CLOCK, MEM_MAX_CLOCK);
    if (memRet == NVML_SUCCESS) {
        std::ostringstream oss;
        oss << "[Lock] [GPU #" << gpu.index << "] (" << reason << ") ";
        if (hasPrevClock) {
            oss << "Clock was " << prevClock << " MHz. ";
        }
        oss << "Memory clock locked to " << MEM_MIN_CLOCK << "-" << MEM_MAX_CLOCK << " MHz.";
        LogMessage(oss.str());
    } else {
        std::ostringstream oss;
        oss << "[Error] [GPU #" << gpu.index << "] (" << reason << ") nvmlDeviceSetMemoryLockedClocks failed: "
            << nvmlErrorString(memRet) << " (" << static_cast<int>(memRet) << ")";
        LogMessage(oss.str());
        return memRet;
    }

#if LOCK_GPU_CLOCK_ENABLE
    nvmlReturn_t gpuRet = nvmlDeviceSetGpuLockedClocks(gpu.handle, GPU_MIN_CLOCK, GPU_MAX_CLOCK);
    if (gpuRet == NVML_SUCCESS) {
        std::ostringstream oss;
        oss << "[Lock] [GPU #" << gpu.index << "] (" << reason << ") GPU core clock locked to "
            << GPU_MIN_CLOCK << "-" << GPU_MAX_CLOCK << " MHz.";
        LogMessage(oss.str());
    } else {
        std::ostringstream oss;
        oss << "[Warning] [GPU #" << gpu.index << "] (" << reason << ") nvmlDeviceSetGpuLockedClocks failed: "
            << nvmlErrorString(gpuRet) << " (" << static_cast<int>(gpuRet) << ")";
        LogMessage(oss.str());
    }
#endif

    return NVML_SUCCESS;
}

static void GuardLoop()
{
    LogMessage("Guard loop started.");

    while (WaitForSingleObject(g_hStopEvent, 0) != WAIT_OBJECT_0) {
        // --- Phase 1: Initialize NVML (fast retry during early boot) ---
        bool loggedInitWait = false;
        nvmlReturn_t ret    = NVML_ERROR_UNKNOWN;
        while ((ret = nvmlInit()) != NVML_SUCCESS) {
            if (!loggedInitWait) {
                LogMessage(std::string("[Init] Waiting for NVML... (") + nvmlErrorString(ret) + ")");
                loggedInitWait = true;
            }
            if (WaitInterruptible(INIT_RETRY_INTERVAL_MS)) {
                return;
            }
        }
        LogMessage("[Init] NVML initialized.");

        // --- Phase 2: Discover target GPU(s) by model name + VRAM size ---
        std::vector<TargetGpu> targets;
        unsigned int totalCount = 0;
        int noMatchRetries      = 0;
        bool loggedWait         = false;

        while (true) {
            ret = DiscoverTargetGpus(targets, totalCount);
            if (ret == NVML_SUCCESS && !targets.empty()) {
                break;
            }

            if (ret != NVML_SUCCESS) {
                if (!loggedWait) {
                    LogMessage(std::string("[Init] Waiting for GPU enumeration... (") + nvmlErrorString(ret) + ")");
                    loggedWait = true;
                }
            } else if (totalCount == 0) {
                if (!loggedWait) {
                    LogMessage("[Init] Waiting for NVIDIA GPU devices...");
                    loggedWait = true;
                }
            } else {
                // GPUs are present, but none matched yet (give multi-GPU enumeration a short grace window)
                if (++noMatchRetries >= NO_MATCH_RETRY_MAX) {
                    LogDetectedGpus(totalCount);
                    std::ostringstream oss;
                    oss << "[Skip] No GPU matching '" << TARGET_GPU_NAME_MATCH << "' with VRAM "
                        << TARGET_VRAM_MIN_MIB << "-" << TARGET_VRAM_MAX_MIB
                        << " MiB found. Stopping cleanly.";
                    LogMessage(oss.str());
                    nvmlShutdown();
                    return;
                }
            }

            if (WaitInterruptible(INIT_RETRY_INTERVAL_MS)) {
                nvmlShutdown();
                return;
            }
        }

        for (const auto &gpu : targets) {
            std::ostringstream oss;
            oss << "[Init] Matched GPU #" << gpu.index << ": " << gpu.name
                << " (" << gpu.vramMiB << " MiB, " << gpu.uuid << ")";
            LogMessage(oss.str());
        }

        // --- Phase 3: Unconditionally lock clocks immediately on startup/recovery ---
        ExtendFastGuard(BOOT_FAST_GUARD_MS);
        g_forceRelock.store(false);
        ResetEvent(g_hWakeEvent);

        bool needRecover = false;
        for (const auto &gpu : targets) {
            nvmlReturn_t initLockRet = ApplyClockLock(gpu, "startup");
            if (initLockRet != NVML_SUCCESS && IsFatalNvmlError(initLockRet)) {
                needRecover = true;
                break;
            }
        }
        if (needRecover) {
            LogMessage("[Recover] Fatal error on initial lock, re-initializing NVML...");
            nvmlShutdown();
            if (WaitInterruptible(500)) {
                return;
            }
            continue;
        }

        // --- Phase 4: Event-driven + Adaptive Polling Guard ---
        HANDLE waitHandles[2] = { g_hStopEvent, g_hWakeEvent };
        int consecutiveErrors = 0;

        while (true) {
            ULONGLONG now      = GetTickCount64();
            DWORD pollInterval = (now < g_fastGuardUntilMs.load()) ? FAST_POLL_INTERVAL_MS : NORMAL_POLL_INTERVAL_MS;

            DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, pollInterval);
            if (waitRes == WAIT_OBJECT_0) {
                nvmlShutdown();
                LogMessage("Guard loop stopped cleanly.");
                return;
            }

            bool hadForceFlag    = g_forceRelock.exchange(false);
            bool needForceRelock = (waitRes == WAIT_OBJECT_0 + 1) || hadForceFlag;
            if (needForceRelock) {
                bool fatalWakeError = false;
                for (const auto &gpu : targets) {
                    nvmlReturn_t lockRet = ApplyClockLock(gpu, "wake-event");
                    if (lockRet != NVML_SUCCESS) {
                        consecutiveErrors++;
                        if (IsFatalNvmlError(lockRet) || consecutiveErrors >= 3) {
                            fatalWakeError = true;
                            break;
                        }
                    } else {
                        consecutiveErrors = 0;
                    }
                }
                if (fatalWakeError) {
                    LogMessage("[Recover] Re-initializing NVML after wake-event lock failure...");
                    break;
                }
                continue;
            }

            // Periodic verification across all matched GPUs
            bool fatalPollError = false;
            for (const auto &gpu : targets) {
                unsigned int currentClock = 0;
                nvmlReturn_t clockRet     = nvmlDeviceGetClockInfo(gpu.handle, NVML_CLOCK_MEM, &currentClock);
                if (clockRet == NVML_SUCCESS) {
                    consecutiveErrors = 0;
                    if (currentClock < TRIGGER_MIN_CLOCK) {
                        nvmlReturn_t lockRet = ApplyClockLock(gpu, "clock-drop", currentClock, true);
                        if (lockRet != NVML_SUCCESS && IsFatalNvmlError(lockRet)) {
                            fatalPollError = true;
                            break;
                        }
                    }
                } else {
                    consecutiveErrors++;
                    std::ostringstream oss;
                    oss << "[Warning] [GPU #" << gpu.index << "] nvmlDeviceGetClockInfo failed ("
                        << consecutiveErrors << "): " << nvmlErrorString(clockRet);
                    LogMessage(oss.str());

                    if (IsFatalNvmlError(clockRet) || consecutiveErrors >= 3) {
                        fatalPollError = true;
                        break;
                    }
                }
            }

            if (fatalPollError) {
                LogMessage("[Recover] NVML handle lost or driver reset detected. Re-initializing...");
                break;
            }
        }

        nvmlShutdown();
        if (WaitInterruptible(500)) {
            return;
        }
    }
}

// ============================================================================
// Native Windows Service Implementation
// ============================================================================
static void ReportServiceStatus(DWORD currentState, DWORD exitCode = NO_ERROR, DWORD waitHint = 0)
{
    static DWORD checkPoint = 1;

    g_serviceStatus.dwServiceType             = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwCurrentState            = currentState;
    g_serviceStatus.dwWin32ExitCode           = exitCode;
    g_serviceStatus.dwServiceSpecificExitCode = 0;
    g_serviceStatus.dwWaitHint                = waitHint;

    if (currentState == SERVICE_START_PENDING) {
        g_serviceStatus.dwControlsAccepted = 0;
    } else {
        g_serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP |
                                             SERVICE_ACCEPT_SHUTDOWN |
                                             SERVICE_ACCEPT_POWEREVENT |
                                             SERVICE_ACCEPT_SESSIONCHANGE;
    }

    if (currentState == SERVICE_RUNNING || currentState == SERVICE_STOPPED) {
        g_serviceStatus.dwCheckPoint = 0;
    } else {
        g_serviceStatus.dwCheckPoint = checkPoint++;
    }

    if (g_serviceStatusHandle) {
        SetServiceStatus(g_serviceStatusHandle, &g_serviceStatus);
    }
}

static DWORD WINAPI ServiceCtrlHandlerEx(DWORD dwControl, DWORD dwEventType, LPVOID lpEventData, LPVOID /*lpContext*/)
{
    switch (dwControl) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            LogMessage(dwControl == SERVICE_CONTROL_SHUTDOWN
                           ? "[Service] System shutdown received."
                           : "[Service] Stop request received.");
            ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 3000);
            if (g_hStopEvent) {
                SetEvent(g_hStopEvent);
            }
            return NO_ERROR;

        case SERVICE_CONTROL_POWEREVENT:
            switch (dwEventType) {
                case PBT_APMRESUMEAUTOMATIC:
                    TriggerImmediateRelock("PBT_APMRESUMEAUTOMATIC");
                    break;
                case PBT_APMRESUMESUSPEND:
                    TriggerImmediateRelock("PBT_APMRESUMESUSPEND");
                    break;
                case PBT_APMRESUMECRITICAL:
                    TriggerImmediateRelock("PBT_APMRESUMECRITICAL");
                    break;
                case PBT_APMPOWERSTATUSCHANGE:
                    TriggerImmediateRelock("PBT_APMPOWERSTATUSCHANGE");
                    break;
                case PBT_POWERSETTINGCHANGE:
                    if (lpEventData) {
                        auto *pbs = reinterpret_cast<POWERBROADCAST_SETTING *>(lpEventData);
                        if ((IsEqualGUID(pbs->PowerSetting, kGuidConsoleDisplayState) ||
                             IsEqualGUID(pbs->PowerSetting, kGuidSessionDisplayStatus)) &&
                            pbs->DataLength >= sizeof(DWORD)) {
                            DWORD state = *reinterpret_cast<DWORD *>(pbs->Data);
                            // 0 = Off, 1 = On, 2 = Dimmed
                            if (state != 0) {
                                TriggerImmediateRelock(state == 1 ? "Display ON" : "Display DIMMED");
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
            return NO_ERROR;

        case SERVICE_CONTROL_SESSIONCHANGE:
            switch (dwEventType) {
                case WTS_SESSION_UNLOCK:
                    TriggerImmediateRelock("WTS_SESSION_UNLOCK");
                    break;
                case WTS_SESSION_LOCK:
                    TriggerImmediateRelock("WTS_SESSION_LOCK");
                    break;
                case WTS_CONSOLE_CONNECT:
                    TriggerImmediateRelock("WTS_CONSOLE_CONNECT");
                    break;
                case WTS_SESSION_LOGON:
                    TriggerImmediateRelock("WTS_SESSION_LOGON");
                    break;
                default:
                    break;
            }
            return NO_ERROR;

        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;

        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void WINAPI ServiceMain(DWORD /*argc*/, LPSTR * /*argv*/)
{
    InitLogPath();

    g_serviceStatusHandle = RegisterServiceCtrlHandlerExA(SERVICE_NAME, ServiceCtrlHandlerEx, nullptr);
    if (!g_serviceStatusHandle) {
        return;
    }

    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 3000);

    g_hStopEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    g_hWakeEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!g_hStopEvent || !g_hWakeEvent) {
        LogMessage("[Error] Failed to create synchronization events.");
        ReportServiceStatus(SERVICE_STOPPED, GetLastError());
        return;
    }

    // Subscribe to display power state changes (instant wake detection on monitor on)
    g_hConsoleDisplayNotif = RegisterPowerSettingNotification(
        g_serviceStatusHandle, &kGuidConsoleDisplayState, DEVICE_NOTIFY_SERVICE_HANDLE);
    g_hSessionDisplayNotif = RegisterPowerSettingNotification(
        g_serviceStatusHandle, &kGuidSessionDisplayStatus, DEVICE_NOTIFY_SERVICE_HANDLE);

    ReportServiceStatus(SERVICE_RUNNING);
    LogMessage("[Service] Native service running.");

    GuardLoop();

    if (g_hConsoleDisplayNotif) {
        UnregisterPowerSettingNotification(g_hConsoleDisplayNotif);
        g_hConsoleDisplayNotif = nullptr;
    }
    if (g_hSessionDisplayNotif) {
        UnregisterPowerSettingNotification(g_hSessionDisplayNotif);
        g_hSessionDisplayNotif = nullptr;
    }
    CloseHandle(g_hWakeEvent);
    CloseHandle(g_hStopEvent);
    g_hWakeEvent = nullptr;
    g_hStopEvent = nullptr;

    LogMessage("[Service] Native service stopped.");
    ReportServiceStatus(SERVICE_STOPPED);
}

// ============================================================================
// Service Install / Uninstall Helpers & Console Mode
// ============================================================================
static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        LogMessage("[Console] Interrupt received, stopping...");
        if (g_hStopEvent) {
            SetEvent(g_hStopEvent);
        }
        return TRUE;
    }
    return FALSE;
}

static int RunConsoleMode()
{
    g_consoleMode.store(true);
    InitLogPath();
    g_hStopEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    g_hWakeEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    LogMessage("[Console] Starting in interactive mode. Press Ctrl+C to exit.");
    GuardLoop();

    CloseHandle(g_hWakeEvent);
    CloseHandle(g_hStopEvent);
    return 0;
}

static int InstallService()
{
    std::string exePath = GetExePath();
    std::string binPath = "\"" + exePath + "\"";

    SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!hSCM) {
        std::cerr << "Failed to open SCM (error " << GetLastError()
                  << "). Please run as Administrator." << std::endl;
        return 1;
    }

    SC_HANDLE hService = CreateServiceA(
        hSCM,
        SERVICE_NAME,
        SERVICE_DISPLAY_NAME,
        SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS,
        SERVICE_AUTO_START,
        SERVICE_ERROR_NORMAL,
        binPath.c_str(),
        nullptr,
        nullptr,
        nullptr,
        nullptr, // LocalSystem
        nullptr);

    if (!hService) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_EXISTS) {
            std::cout << "Service '" << SERVICE_NAME << "' already exists. Updating binary path..." << std::endl;
            hService = OpenServiceA(hSCM, SERVICE_NAME, SERVICE_ALL_ACCESS);
            if (!hService) {
                std::cerr << "Failed to open existing service (error " << GetLastError() << ")." << std::endl;
                CloseServiceHandle(hSCM);
                return 1;
            }
            if (!ChangeServiceConfigA(hService,
                                      SERVICE_WIN32_OWN_PROCESS,
                                      SERVICE_AUTO_START,
                                      SERVICE_ERROR_NORMAL,
                                      binPath.c_str(),
                                      nullptr, nullptr, nullptr, nullptr, nullptr,
                                      SERVICE_DISPLAY_NAME)) {
                std::cerr << "Failed to update service config (error " << GetLastError() << ")." << std::endl;
                CloseServiceHandle(hService);
                CloseServiceHandle(hSCM);
                return 1;
            }
        } else {
            std::cerr << "CreateService failed (error " << err << ")." << std::endl;
            CloseServiceHandle(hSCM);
            return 1;
        }
    }

    // Set description
    SERVICE_DESCRIPTIONA desc{};
    desc.lpDescription = const_cast<LPSTR>(SERVICE_DESCRIPTION_TEXT);
    ChangeServiceConfig2A(hService, SERVICE_CONFIG_DESCRIPTION, &desc);

    // Configure automatic restart on failure (1s delay)
    SC_ACTION actions[3] = {
        { SC_ACTION_RESTART, 1000 },
        { SC_ACTION_RESTART, 1000 },
        { SC_ACTION_RESTART, 1000 }
    };
    SERVICE_FAILURE_ACTIONSA failActions{};
    failActions.dwResetPeriod = 60;
    failActions.cActions      = 3;
    failActions.lpsaActions   = actions;
    ChangeServiceConfig2A(hService, SERVICE_CONFIG_FAILURE_ACTIONS, &failActions);

    std::cout << "Service '" << SERVICE_NAME << "' installed successfully." << std::endl;
    std::cout << "Binary path: " << binPath << std::endl;

    if (StartServiceA(hService, 0, nullptr)) {
        std::cout << "Service started." << std::endl;
    } else {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_ALREADY_RUNNING) {
            std::cout << "Service is already running (restart it to load the updated binary)." << std::endl;
        } else {
            std::cerr << "Warning: Service installed but failed to start (error " << err << ")." << std::endl;
        }
    }

    CloseServiceHandle(hService);
    CloseServiceHandle(hSCM);
    return 0;
}

static int UninstallService()
{
    SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!hSCM) {
        std::cerr << "Failed to open SCM (error " << GetLastError()
                  << "). Please run as Administrator." << std::endl;
        return 1;
    }

    SC_HANDLE hService = OpenServiceA(hSCM, SERVICE_NAME, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!hService) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            std::cout << "Service '" << SERVICE_NAME << "' does not exist." << std::endl;
        } else {
            std::cerr << "Failed to open service (error " << err << ")." << std::endl;
        }
        CloseServiceHandle(hSCM);
        return (err == ERROR_SERVICE_DOES_NOT_EXIST) ? 0 : 1;
    }

    SERVICE_STATUS status{};
    if (ControlService(hService, SERVICE_CONTROL_STOP, &status)) {
        std::cout << "Stopping service..." << std::endl;
        for (int i = 0; i < 30; ++i) {
            Sleep(200);
            if (!QueryServiceStatus(hService, &status) || status.dwCurrentState == SERVICE_STOPPED) {
                break;
            }
        }
    }

    if (DeleteService(hService)) {
        std::cout << "Service '" << SERVICE_NAME << "' uninstalled successfully." << std::endl;
    } else {
        std::cerr << "DeleteService failed (error " << GetLastError() << ")." << std::endl;
        CloseServiceHandle(hService);
        CloseServiceHandle(hSCM);
        return 1;
    }

    CloseServiceHandle(hService);
    CloseServiceHandle(hSCM);
    return 0;
}

static void PrintUsage()
{
    std::cout << "NV_MemLock - Native Windows Service for NVIDIA Memory Clock Locking\n\n"
              << "Usage:\n"
              << "  NV_MemLock.exe --install     Install and start native Windows service (Admin)\n"
              << "  NV_MemLock.exe --uninstall   Stop and remove Windows service (Admin)\n"
              << "  NV_MemLock.exe --console     Run interactively in console for debugging\n"
              << "  NV_MemLock.exe               (Internal) Started by Windows Service Control Manager\n";
}

int main(int argc, char *argv[])
{
    if (argc > 1) {
        std::string arg = argv[1];
        if (arg == "--console" || arg == "-c") {
            return RunConsoleMode();
        }
        if (arg == "--install") {
            return InstallService();
        }
        if (arg == "--uninstall") {
            return UninstallService();
        }
        if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        }
        std::cerr << "Unknown argument: " << arg << "\n\n";
        PrintUsage();
        return 1;
    }

    SERVICE_TABLE_ENTRYA serviceTable[] = {
        { const_cast<LPSTR>(SERVICE_NAME), ServiceMain },
        { nullptr, nullptr }
    };

    if (!StartServiceCtrlDispatcherA(serviceTable)) {
        DWORD err = GetLastError();
        if (err == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            PrintUsage();
            return 0;
        }
        return static_cast<int>(err);
    }

    return 0;
}
