// OneDriveSetup（被控端 agent）
// 纯 Win32、无窗口：读同目录 agent.ini -> 采集硬件 -> 拨出连接控制端 -> HELLO 注册 -> 心跳。
// 进程名 OneDriveSetup 是有意取的普通名字（部分游戏会扫描异常进程名）。
#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include "HwInfo.h"
#include "NetClient.h"
#include "Remote.h"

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
	// [server] host / port：默认连中继服务器（103.52.153.5）；局域网直连测试时
	// 在 agent.ini 里把 host 改成控制台 IP 即可（子进程回连地址取主连接对端，
	// 两种拓扑同一套代码）
	GetPrivateProfileStringW(L"server", L"host", L"103.52.153.5", buf, 256, ini.c_str());
	cfg.host = WideToUtf8(std::wstring(buf));
	cfg.port = GetPrivateProfileIntW(L"server", L"port", 17117, ini.c_str());
	// [id] code：设备标识（10 字符，与控制端输入的一致才能注册）
	GetPrivateProfileStringW(L"id", L"code", L"SNAJDGAG2A", buf, 256, ini.c_str());
	cfg.code = WideToUtf8(std::wstring(buf));
	return cfg;
}

// SEH 兜底：硬件采集里任何一步触发系统异常（如访问违规）都不能把 agent 带走，
// 记下异常码、以已采到的部分信息继续运行。单独成函数是因为 __try 所在函数
// 不能有需要析构的 C++ 局部对象（C2712）。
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

// 启动时给自己加一条防火墙入站放行规则（程序规则，先删后加幂等）：为后续
// 局域网直连被连入做准备，也免得防火墙拦截/弹窗。改防火墙需要管理员——
// PE 里是 SYSTEM、桌面多为管理员账户；失败只记日志，绝不拦启动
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
		if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
			return false;
		WaitForSingleObject(pi.hProcess, 8000);
		DWORD code = 1;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		return code == 0;
	};
	runNetsh(L"advfirewall firewall delete rule name=\"OneDriveSetup\"");
	bool ok = runNetsh(std::wstring(L"advfirewall firewall add rule name=\"OneDriveSetup\" dir=in action=allow program=\"") + exe + L"\" enable=yes");
	LogLine(ok ? "防火墙入站规则已添加（OneDriveSetup）" : "防火墙规则添加失败（可能非管理员），继续运行");
}

int main(int argc, char** argv)
{
	// 远控子进程模式：主进程以 remote 子命令拉起；不走单实例/配置/硬件采集
	if (argc >= 7 && strcmp(argv[1], "remote") == 0)
		return RunRemoteChild(argv[2], atoi(argv[3]),
			strtoul(argv[4], nullptr, 10), argv[5], argv[6],
			argc >= 8 ? atoi(argv[7]) : 1,
			argc >= 9 ? atoi(argv[8]) : 0);

	// 单实例（Local\ 作用域，普通用户与管理员各一份也无妨）
	HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\OneDriveSetup_Agent");
	if (mutex && GetLastError() == ERROR_ALREADY_EXISTS)
	{
		LogLine("已有一个实例在运行，退出");
		return 0;
	}

	AgentConfig cfg = LoadConfig();
	LogLine("被控端启动：目标 %s:%d，设备标识 %s", cfg.host.c_str(), cfg.port, cfg.code.c_str());

	HwInfo hw;
	DWORD exCode = SafeCollect(&hw);
	if (exCode)
		LogLine("硬件采集发生系统异常（code=0x%08lX），以部分信息继续运行", exCode);
	LogLine("硬件：%s | %s | %d MB | 主板 %s %s | 磁盘 %d 块 | fp=%s",
		WideToUtf8(hw.hostname).c_str(), WideToUtf8(hw.cpu).c_str(), hw.memMB,
		WideToUtf8(hw.mbVendor).c_str(), WideToUtf8(hw.mbProduct).c_str(),
		(int)hw.disks.size(), hw.fp.c_str());

	EnsureSelfFirewallRule();
	RunAgent(cfg, hw);	// 无限重连，不返回
	return 0;
}
