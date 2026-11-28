// OneDriveSetup（被控端 agent）
// 进程名 OneDriveSetup 是有意取的普通名字（部分游戏会扫描异常进程名）。
#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include <fcntl.h>
#include <io.h>
#include <wtsapi32.h>
#include <userenv.h>
#include "HwInfo.h"
#include "NetClient.h"
#include "Remote.h"

#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")

// ---- 服务支持 ----
static AgentConfig LoadConfig();
static DWORD SafeCollect(HwInfo* hw);
static void EnsureSelfFirewallRule();

#include <winsvc.h>
#pragma comment(lib, "advapi32.lib")

static SERVICE_STATUS        g_svcStatus{};
static SERVICE_STATUS_HANDLE g_svcHandle = nullptr;

static void SvcSetStatus(DWORD state, DWORD exitCode = NO_ERROR)
{
    g_svcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svcStatus.dwCurrentState = state;
    g_svcStatus.dwControlsAccepted = (state == SERVICE_RUNNING) ? SERVICE_ACCEPT_STOP : 0;
    g_svcStatus.dwWin32ExitCode = exitCode;
    g_svcStatus.dwServiceSpecificExitCode = 0;
    g_svcStatus.dwCheckPoint = 0;
    g_svcStatus.dwWaitHint = (state == SERVICE_START_PENDING) ? 3000 : 0;
    if (g_svcHandle) SetServiceStatus(g_svcHandle, &g_svcStatus);
}

static VOID WINAPI SvcCtrlHandler(DWORD ctrl)
{
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN)
    {
        SvcSetStatus(SERVICE_STOP_PENDING);
        ExitProcess(0);
    }
}

// 把指定进程注入到当前活动用户 Session（SYSTEM令牌+用户桌面）
static HANDLE LaunchInActiveSession(const std::wstring& cmdLine)
{
    DWORD activeSession = WTSGetActiveConsoleSessionId();
    if (activeSession == 0xFFFFFFFF)
    {
        LogLine("LaunchInActiveSession：没有活动用户会话");
        return nullptr;
    }

    HANDLE hSelfToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
        TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &hSelfToken))
    {
        LogLine("LaunchInActiveSession：OpenProcessToken 失败 err=%lu", GetLastError());
        return nullptr;
    }

    HANDLE hDupToken = nullptr;
    BOOL ok = DuplicateTokenEx(hSelfToken, MAXIMUM_ALLOWED, nullptr,
        SecurityIdentification, TokenPrimary, &hDupToken);
    CloseHandle(hSelfToken);
    if (!ok)
    {
        LogLine("LaunchInActiveSession：DuplicateTokenEx 失败 err=%lu", GetLastError());
        return nullptr;
    }

    if (!SetTokenInformation(hDupToken, TokenSessionId,
        &activeSession, sizeof(activeSession)))
    {
        LogLine("LaunchInActiveSession：SetTokenInformation 失败 err=%lu", GetLastError());
        CloseHandle(hDupToken);
        return nullptr;
    }

    LPVOID pEnv = nullptr;
    CreateEnvironmentBlock(&pEnv, hDupToken, FALSE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;

    DWORD flags = CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS;
    if (pEnv) flags |= CREATE_UNICODE_ENVIRONMENT;

    ok = CreateProcessAsUserW(hDupToken, nullptr, mutableCmd.data(),
        nullptr, nullptr, FALSE, flags, pEnv, nullptr, &si, &pi);

    if (pEnv) DestroyEnvironmentBlock(pEnv);
    CloseHandle(hDupToken);

    if (!ok)
    {
        LogLine("LaunchInActiveSession：CreateProcessAsUserW 失败 err=%lu", GetLastError());
        return nullptr;
    }

    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// 服务守护模式：在 Session 0 里守护 agent 子进程
// agent 子进程在用户 Session 里跑（有桌面），服务只负责保活
static VOID WINAPI SvcMain(DWORD, LPWSTR*)
{
    g_svcHandle = RegisterServiceCtrlHandlerW(L"OneDriveSetup", SvcCtrlHandler);
    if (!g_svcHandle) return;
    SvcSetStatus(SERVICE_START_PENDING);

    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);

    // 传递 --agent 参数，agent 子进程走真正的业务逻辑
    std::wstring cmd = std::wstring(L"\"") + exe + L"\" --agent";

    SvcSetStatus(SERVICE_RUNNING);
    LogLine("服务守护模式启动，拉起 agent 子进程到用户 Session");

    // 守护循环：agent 子进程退出就重拉（断线重连逻辑在 RunAgent 里，
    // 正常不会退出；只有桌面切换等异常才会退出，服务负责重启）
    while (true)
    {
        // 等待有活动用户 Session（开机服务比用户登录早）
        DWORD session = WTSGetActiveConsoleSessionId();
        if (session == 0xFFFFFFFF)
        {
            Sleep(2000);
            continue;
        }

        HANDLE hAgent = LaunchInActiveSession(cmd);
        if (!hAgent)
        {
            LogLine("agent 子进程拉起失败，5 秒后重试");
            Sleep(5000);
            continue;
        }

        LogLine("agent 子进程已拉起，等待退出...");
        // 等待子进程退出（正常情况下永不退出）
        WaitForSingleObject(hAgent, INFINITE);
        CloseHandle(hAgent);
        LogLine("agent 子进程退出，2 秒后重拉");
        Sleep(2000);
    }
}

// 安装服务
static bool InstallSvc()
{
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring binPath = std::wstring(L"\"") + exe + L"\"";

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) return false;

    SC_HANDLE old = OpenServiceW(scm, L"OneDriveSetup", SERVICE_STOP | DELETE);
    if (old) {
        SERVICE_STATUS ss{};
        ControlService(old, SERVICE_CONTROL_STOP, &ss);
        Sleep(500);
        DeleteService(old);
        CloseServiceHandle(old);
        Sleep(300);
    }

    SC_HANDLE svc = CreateServiceW(
        scm,
        L"OneDriveSetup", L"OneDrive Setup Service",
        SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS,
        SERVICE_AUTO_START,
        SERVICE_ERROR_IGNORE,
        binPath.c_str(),
        nullptr, nullptr, nullptr,
        nullptr,                    // LocalSystem (SYSTEM)
        nullptr);

    if (!svc) {
        LogLine("CreateService 失败 err=%lu", GetLastError());
        CloseServiceHandle(scm);
        return false;
    }

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = (LPWSTR)L"Provides file synchronization for OneDrive.";
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    bool started = StartServiceW(svc, 0, nullptr) != 0;
    LogLine(started ? "服务已启动（SYSTEM）" : "服务启动失败，SCM 稍后会重试");
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return true;
}

// 卸载服务
static void UninstallSvc()
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return;
    SC_HANDLE svc = OpenServiceW(scm, L"OneDriveSetup",
        SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
    if (svc)
    {
        SERVICE_STATUS ss{};
        if (QueryServiceStatus(svc, &ss) &&
            ss.dwCurrentState != SERVICE_STOPPED &&
            ss.dwCurrentState != SERVICE_STOP_PENDING)
        {
            ControlService(svc, SERVICE_CONTROL_STOP, &ss);
            for (int i = 0; i < 50; i++)
            {
                Sleep(100);
                if (!QueryServiceStatus(svc, &ss)) break;
                if (ss.dwCurrentState == SERVICE_STOPPED) break;
            }
        }
        DeleteService(svc);
        CloseServiceHandle(svc);
        LogLine("服务已卸载");
    }
    CloseServiceHandle(scm);
}
// ---- 服务支持结束 ----

static std::wstring ExeDir()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash) *slash = 0;
    return std::wstring(path);
}

static AgentConfig LoadConfig()
{
    AgentConfig cfg;
    std::wstring ini = ExeDir() + L"\\agent.ini";
    wchar_t buf[256];
    GetPrivateProfileStringW(L"server", L"host", L"103.52.153.5", buf, 256, ini.c_str());
    cfg.host = WideToUtf8(std::wstring(buf));
    cfg.port = GetPrivateProfileIntW(L"server", L"port", 17117, ini.c_str());
    GetPrivateProfileStringW(L"id", L"code", L"SNAJDGAG2A", buf, 256, ini.c_str());
    cfg.code = WideToUtf8(std::wstring(buf));
    return cfg;
}

static DWORD SafeCollect(HwInfo* hw)
{
#ifdef _MSC_VER
    __try { CollectHwInfo(*hw); return 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return GetExceptionCode(); }
#else
    CollectHwInfo(*hw);
    return 0;
#endif
}

static void EnsureSelfFirewallRule()
{
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    auto runNetsh = [&](const std::wstring& args) -> bool {
        std::wstring cmd = std::wstring(sysDir) + L"\\netsh.exe " + args;
        STARTUPINFOW si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            return false;
        WaitForSingleObject(pi.hProcess, 8000);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return code == 0;
    };
    runNetsh(L"advfirewall firewall delete rule name=\"OneDriveSetup\"");
    bool ok = runNetsh(
        std::wstring(L"advfirewall firewall add rule name=\"OneDriveSetup\" "
            L"dir=in action=allow program=\"") + exe + L"\" enable=yes");
    LogLine(ok ? "防火墙入站规则已添加（OneDriveSetup）"
        : "防火墙规则添加失败（可能非管理员），继续运行");
}

// ---- 控制台关闭事件 ----
static BOOL WINAPI ConsoleCtrlHandler(DWORD dwCtrlType)
{
    if (dwCtrlType == CTRL_CLOSE_EVENT ||
        dwCtrlType == CTRL_C_EVENT ||
        dwCtrlType == CTRL_BREAK_EVENT)
    {
        wprintf(L"\n正在卸载服务...\n");
        UninstallSvc();
        wprintf(L"完成。\n");
        return FALSE;
    }
    return FALSE;
}

int main(int argc, char** argv)
{
    // 1. 远控子进程模式
    if (argc >= 7 && strcmp(argv[1], "remote") == 0)
        return RunRemoteChild(argv[2], atoi(argv[3]),
            strtoul(argv[4], nullptr, 10), argv[5], argv[6],
            argc >= 8 ? atoi(argv[7]) : 1,
            argc >= 9 ? atoi(argv[8]) : 0);

    // 2. agent 子进程模式（由服务守护进程在用户 Session 里拉起）
    //    走完整业务逻辑：采集硬件 -> 连接控制端 -> 心跳
    if (argc >= 2 && strcmp(argv[1], "--agent") == 0)
    {
        // 单实例（防止守护进程重复拉起时短暂重叠）
        HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\OneDriveSetup_Agent");
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS)
        {
            LogLine("agent 已有一个实例在运行，退出");
            return 0;
        }

        AgentConfig cfg = LoadConfig();
        LogLine("agent 子进程启动（用户 Session）：目标 %s:%d，设备标识 %s",
            cfg.host.c_str(), cfg.port, cfg.code.c_str());

        HwInfo hw;
        DWORD exCode = SafeCollect(&hw);
        if (exCode)
            LogLine("硬件采集发生系统异常（code=0x%08lX），以部分信息继续运行", exCode);
        LogLine("硬件：%s | %s | %d MB | 主板 %s %s | 磁盘 %d 块 | fp=%s",
            WideToUtf8(hw.hostname).c_str(), WideToUtf8(hw.cpu).c_str(), hw.memMB,
            WideToUtf8(hw.mbVendor).c_str(), WideToUtf8(hw.mbProduct).c_str(),
            (int)hw.disks.size(), hw.fp.c_str());

        EnsureSelfFirewallRule();
        RunAgent(cfg, hw);  // 无限重连，不返回
        return 0;
    }

    // 3. SCM 拉起时走这里（服务守护模式）
    static SERVICE_TABLE_ENTRYW svcTable[] = {
        { (LPWSTR)L"OneDriveSetup", SvcMain },
        { nullptr, nullptr }
    };
    if (StartServiceCtrlDispatcherW(svcTable))
        return 0;

    // 4. 双击运行（人机交互模式）
    _setmode(_fileno(stdout), _O_U16TEXT);

    // 强制卸载参数
    if (argc >= 2 && strcmp(argv[1], "--uninstall") == 0)
    {
        UninstallSvc();
        wprintf(L"服务已卸载。\n");
        return 0;
    }

    // 检查管理员权限，不足则 UAC 提权重启
    SC_HANDLE testScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!testScm)
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        SHELLEXECUTEINFOW sei = { sizeof(sei) };
        sei.lpVerb = L"runas";
        sei.lpFile = exe;
        sei.nShow = SW_NORMAL;
        ShellExecuteExW(&sei);
        return 0;
    }
    CloseServiceHandle(testScm);

    // 注册关闭事件（点×/Ctrl+C 时卸载服务）
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    wprintf(L"正在安装服务...\n");
    if (!InstallSvc())
    {
        wprintf(L"服务安装失败！按任意键退出...\n");
        getwchar();
        return 1;
    }
    wprintf(L"服务已以 SYSTEM 权限在后台运行。\n");
    wprintf(L"关闭此窗口或按 Ctrl+C 可停止并卸载服务。\n");

    while (true)
    {
        Sleep(1000);
    }

    return 0;
}