#include "NetClient.h"
#include "Protocol.h"
#include "Capture.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <atomic>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <thread>
#include <mutex>
#include <string>
#include <wtsapi32.h>
#include <userenv.h>
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "ws2_32.lib")

using namespace gdproto;

void LogLine(const char* fmt, ...)
{
	// 多线程串行化：主线程和网络线程都会打日志，旧实现对 g_logFile 的
	// 懒初始化无锁竞态、且整条文件链（wcscpy_s / _wfopen_s ccs=UTF-8 / fputs）
	// 任一环节的参数校验失败都会触发 CRT 的 invalid parameter 致命异常
	// （0xC0000417，实测崩在 fputs 行）。改为加锁 + 纯 Win32 文件 IO，
	// 每次打开-追加-关闭，不保留跨调用的 FILE* 状态，整类问题一并消除。
	static std::mutex logMutex;
	std::lock_guard<std::mutex> lock(logMutex);
	char msg[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	SYSTEMTIME st;
	GetLocalTime(&st);
	char line[1200];
	int lineLen = snprintf(line, sizeof(line), "[%02d:%02d:%02d] %s\n", st.wHour, st.wMinute, st.wSecond, msg);
	if (lineLen < 0) return;
	if (lineLen >= (int)sizeof(line)) lineLen = (int)sizeof(line) - 1;
	// 控制台用 WriteConsoleW 输出：printf + UTF-8 代码页在 MSVC 运行时下会把中文写坏（乱码），
	// 宽字符直写控制台不受代码页影响；日志文件仍存 UTF-8 原文。
	{
		int wn = MultiByteToWideChar(CP_UTF8, 0, line, -1, nullptr, 0);
		if (wn > 0)
		{
			std::wstring w((size_t)wn, L'\0');
			MultiByteToWideChar(CP_UTF8, 0, line, -1, &w[0], wn);
			HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
			DWORD written = 0;
			if (hOut && hOut != INVALID_HANDLE_VALUE)
				WriteConsoleW(hOut, w.c_str(), (DWORD)w.size() - 1, &written, nullptr);
		}
	}
	// 日志文件：exe 同目录 agent.log，UTF-8 原文追加
	{
		wchar_t modPath[MAX_PATH];
		if (GetModuleFileNameW(nullptr, modPath, MAX_PATH))
		{
			std::wstring path(modPath);
			size_t slash = path.find_last_of(L'\\');
			if (slash != std::wstring::npos) path.resize(slash + 1);
			path += L"agent.log";
			HANDLE hFile = CreateFileW(path.c_str(), FILE_APPEND_DATA,
				FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
				FILE_ATTRIBUTE_NORMAL, nullptr);
			if (hFile != INVALID_HANDLE_VALUE)
			{
				DWORD written = 0;
				WriteFile(hFile, line, (DWORD)lineLen, &written, nullptr);
				CloseHandle(hFile);
			}
		}
	}
}

// ---------- 帧 IO ----------

static bool SendAll(SOCKET s, const void* data, size_t len)
{
	const char* p = (const char*)data;
	while (len > 0)
	{
		int n = send(s, p, (int)(std::min)(len, (size_t)1 << 20), 0);
		if (n <= 0) return false;
		p += n; len -= n;
	}
	return true;
}

static bool SendFrame(SOCKET s, uint16_t cmd, const std::vector<uint8_t>& payload)
{
	FrameHead h;
	h.magic = kMagic; h.ver = kVer; h.cmd = cmd; h.len = (uint32_t)payload.size();
	return SendAll(s, &h, sizeof(h)) && (payload.empty() || SendAll(s, payload.data(), payload.size()));
}

// 带超时的精确读：先 select 等数据，再逐段收满
static bool RecvExact(SOCKET s, void* data, size_t len, int timeoutMs)
{
	char* p = (char*)data;
	DWORD deadline = GetTickCount() + (DWORD)timeoutMs;
	while (len > 0)
	{
		DWORD now = GetTickCount();
		if (now >= deadline) return false;
		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(s, &rf);
		timeval tv;
		tv.tv_sec = (long)((deadline - now) / 1000);
		tv.tv_usec = (long)(((deadline - now) % 1000) * 1000);
		int r = select(0, &rf, nullptr, nullptr, &tv);
		if (r <= 0) return false;
		int n = recv(s, p, (int)(std::min)(len, (size_t)1 << 20), 0);
		if (n <= 0) return false;
		p += n; len -= n;
	}
	return true;
}

static bool RecvFrame(SOCKET s, uint16_t& cmd, std::vector<uint8_t>& payload, int timeoutMs)
{
	FrameHead h;
	if (!RecvExact(s, &h, sizeof(h), timeoutMs)) return false;
	if (h.magic != kMagic || h.ver != kVer || h.len > kMaxPayload) return false;
	cmd = h.cmd;
	payload.resize(h.len);
	if (h.len && !RecvExact(s, payload.data(), h.len, timeoutMs)) return false;
	return true;
}

// ---------- HELLO ----------

static std::vector<uint8_t> BuildHello(const AgentConfig& cfg, const HwInfo& hw, const std::string& lanIp)
{
	Writer w;
	w.Str(cfg.code);
	w.Str(WideToUtf8(hw.hostname));
	w.Str(lanIp);
	w.Str(WideToUtf8(hw.cpu));
	w.U32(hw.memMB);
	w.Str(WideToUtf8(hw.mbVendor));
	w.Str(WideToUtf8(hw.mbProduct));
	w.U8((uint8_t)(std::min)(hw.disks.size(), (size_t)0xFF));
	for (auto& d : hw.disks)
	{
		w.U8((uint8_t)d.letter);
		w.U8(d.isSsd ? 1 : 0);
		w.U32(d.totalGB);
	}
	w.Str(hw.fp);
	w.Str(hw.fpGuid);
	w.Str(hw.fpMac);
	w.Str(hw.fpDisk);
	return w.b;
}

// 高精度计时（测 RTT 用）：QPC 频率进程内取一次即可
static LONGLONG QpcFreq()
{
	static LONGLONG f = [] { LARGE_INTEGER li; QueryPerformanceFrequency(&li); return li.QuadPart; }();
	return f;
}
static LONGLONG QpcNow()
{
	LARGE_INTEGER li;
	QueryPerformanceCounter(&li);
	return li.QuadPart;
}

// ---------- 抓帧看门狗 ----------
// 抓帧在独立线程里跑，主循环最多等 1.5 秒：PE/虚拟机里 GDI 抓帧偶发卡死
// （2026-11-26 PE 实测：远控开始后屏幕墙抓帧卡住，主循环停摆、心跳中断，
// 控制台把还活着的被控端判了离线）。卡死被关在抓帧线程里，主循环跳过本帧
// 继续跑；卡住的线程最多留一个（g_captureBusy 门控），它自己恢复后退出。
static std::atomic<bool> g_captureBusy{ false };
static bool CaptureWithWatchdog(int width, int quality, bool withCursor,
	std::vector<uint8_t>& jpeg, int& w, int& h, const char* what)
{
	if (g_captureBusy) return false;	// 上一帧还卡着：跳过本帧，别再堆线程
	struct CapRes { std::vector<uint8_t> jpeg; int w = 0, h = 0; bool ok = false; std::atomic<bool> done{ false }; };
	auto res = std::make_shared<CapRes>();
	g_captureBusy = true;
	std::thread([res, width, quality, withCursor] {
		// 抓帧线程先跟到当前输入桌面（锁屏时是 Winlogon 桌面）；切不过去
		// （普通用户无权进锁屏桌面）又确实在锁屏，就放弃本帧——调用方会
		// 改发纯锁屏标记帧。SYSTEM 身份运行时能切过去，锁屏画面照常抓。
		if (SyncThreadDesktop() < 0 && IsScreenLocked())
		{
			res->done = true;
			g_captureBusy = false;
			return;
		}
		std::vector<uint8_t> j;
		int w = 0, h = 0;
		if (CaptureScreenJpeg(width, quality, withCursor, j, w, h))
		{
			res->jpeg = std::move(j);
			res->w = w; res->h = h; res->ok = true;
		}
		res->done = true;
		g_captureBusy = false;
	}).detach();
	DWORD t0 = GetTickCount();
	while (!res->done && GetTickCount() - t0 < 1500) Sleep(5);
	if (!res->done)
	{
		LogLine("%s抓帧超时（>1.5 秒），跳过本帧", what);
		return false;
	}
	if (!res->ok) return false;
	jpeg = std::move(res->jpeg);
	w = res->w; h = res->h;
	return true;
}

// 组一帧图像帧 payload：u8 flags（bit0 = 锁屏）+ u16 w + u16 h + u32 jpeg_len + jpeg
static std::vector<uint8_t> BuildImageFrame(bool locked, int w, int h, const std::vector<uint8_t>& jpeg)
{
	// locked 只是 flags bit0 的状态标记，图像照常带上（锁屏画面也是真
	// 画面）；只有 jpeg 为空时才是纯标记帧
	Writer fw;
	fw.U8(locked ? 1 : 0);
	fw.U16((uint16_t)w);
	fw.U16((uint16_t)h);
	fw.U32((uint32_t)jpeg.size());
	if (!jpeg.empty()) fw.Raw(jpeg.data(), jpeg.size());
	return fw.b;
}

// ---------- 关机 / 重启 ----------
// 照搬 svchost 项目里实战验证过的 ShutdownSystem：先前提权，再
// InitiateSystemShutdownEx（正常系统与 PE 都先走这条），失败兜底 wpeutil
//（PE 下最可靠）。两条都失败只记日志、继续运行，不退出被控端。
static bool ShutdownSystem(bool reboot)
{
	HANDLE hToken;
	TOKEN_PRIVILEGES tp = {};
	if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken))
	{
		LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &tp.Privileges[0].Luid);
		tp.PrivilegeCount = 1;
		tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
		AdjustTokenPrivileges(hToken, FALSE, &tp, 0, NULL, 0);
		CloseHandle(hToken);
	}
	if (InitiateSystemShutdownExA(NULL, NULL, 0, TRUE, reboot, SHTDN_REASON_MAJOR_OTHER))
		return true;	// 已发起：系统进入关停流程，本进程随系统结束
	LogLine("InitiateSystemShutdownEx 失败（err=%lu），改走 wpeutil", GetLastError());
	const char* cmd = reboot ? "wpeutil reboot" : "wpeutil shutdown";
	char cmdBuf[64];
	strcpy_s(cmdBuf, cmd);
	STARTUPINFOA si = { sizeof(si) };
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION pi = {};
	if (CreateProcessA(NULL, cmdBuf, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
	{
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		return true;
	}
	LogLine("wpeutil 拉起失败（err=%lu）", GetLastError());
	return false;
}

// ---------- 远控子进程管理 ----------

static void StopRemoteChild(HANDLE& proc)
{
	if (proc)
	{
		TerminateProcess(proc, 0);
		CloseHandle(proc);
		proc = nullptr;
	}
}

static HANDLE StartRemoteChild(SOCKET s, const AgentConfig& cfg, const HwInfo& hw, uint16_t port, int quality, int mode)
{
	// 子进程回连地址 = 主连接的对端（控制台）IP
	sockaddr_in peer = {};
	int pl = sizeof(peer);
	if (getpeername(s, (sockaddr*)&peer, &pl) != 0) return nullptr;
	char ip[64] = {};
	if (!InetNtopA(AF_INET, &peer.sin_addr, ip, sizeof(ip))) return nullptr;

	wchar_t exe[MAX_PATH];
	if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return nullptr;
	wchar_t cmd[1024];
	_snwprintf_s(cmd, _TRUNCATE, L"\"%s\" remote %S %u %lu %S %S %d %d",
		exe, ip, (unsigned)port, GetCurrentProcessId(),
		cfg.code.c_str(), hw.fp.c_str(), quality, mode);

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION pi{};

	// ---------- 判断当前是否以服务（Session 0）方式运行 ----------
	DWORD selfSession = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &selfSession);

	if (selfSession == 0)
	{
		// 服务模式：用 CreateProcessAsUserW 把子进程注入到活动用户 Session
		// 这样子进程同时拥有 SYSTEM 权限 + 用户桌面（能抓屏/注入输入）
		DWORD activeSession = WTSGetActiveConsoleSessionId();
		if (activeSession == 0xFFFFFFFF)
		{
			LogLine("远控子进程拉起失败：没有活动用户会话");
			return nullptr;
		}

		// 复制当前进程（SYSTEM）令牌
		HANDLE hSelfToken = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(),
			TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &hSelfToken))
		{
			LogLine("远控子进程拉起失败：OpenProcessToken err=%lu", GetLastError());
			return nullptr;
		}

		HANDLE hDupToken = nullptr;
		BOOL ok = DuplicateTokenEx(hSelfToken, MAXIMUM_ALLOWED, nullptr,
			SecurityIdentification, TokenPrimary, &hDupToken);
		CloseHandle(hSelfToken);
		if (!ok)
		{
			LogLine("远控子进程拉起失败：DuplicateTokenEx err=%lu", GetLastError());
			return nullptr;
		}

		// 把令牌的 SessionId 改成活动用户 Session
		if (!SetTokenInformation(hDupToken, TokenSessionId,
			&activeSession, sizeof(activeSession)))
		{
			LogLine("远控子进程拉起失败：SetTokenInformation err=%lu", GetLastError());
			CloseHandle(hDupToken);
			return nullptr;
		}

		// 加载用户环境（环境变量等，部分程序依赖）
		LPVOID pEnv = nullptr;
		CreateEnvironmentBlock(&pEnv, hDupToken, FALSE);

		DWORD flags = CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS;
		if (pEnv) flags |= CREATE_UNICODE_ENVIRONMENT;

		ok = CreateProcessAsUserW(hDupToken, nullptr, cmd,
			nullptr, nullptr, FALSE, flags, pEnv, nullptr, &si, &pi);

		if (pEnv) DestroyEnvironmentBlock(pEnv);
		CloseHandle(hDupToken);

		if (!ok)
		{
			LogLine("远控子进程拉起失败（CreateProcessAsUserW err=%lu）", GetLastError());
			return nullptr;
		}
	}
	else
	{
		// 普通进程模式（双击运行/PE）：直接 CreateProcessW，行为与原来完全一致
		if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
			nullptr, nullptr, &si, &pi))
		{
			LogLine("远控子进程拉起失败（err=%lu）", GetLastError());
			return nullptr;
		}
	}

	CloseHandle(pi.hThread);
	LogLine("远控子进程已拉起（Session %lu -> %lu）：回连 %s:%u",
		selfSession,
		selfSession == 0 ? WTSGetActiveConsoleSessionId() : selfSession,
		ip, (unsigned)port);
	return pi.hProcess;
}

// 局域网发现状态在文件后部定义；会话收到 CMD_DIRECT_HINT 时经此函数写入
static void NoteDirectHint(const std::string& ip, int port);

// ---------- 一次会话：连接 -> HELLO -> 心跳循环；返回即断线，由外层重连 ----------

static thread_local ULONGLONG g_sessionStart = 0;	// 本次会话建立时刻（用于判断是否曾健康）；双连接并行后每个连接线程一份

static void RunSession(const AgentConfig& cfg, HwInfo& hw, ULONGLONG startTick,
	const std::function<bool()>* abortPred)
{
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET) return;

	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons((u_short)cfg.port);
	if (InetPtonA(AF_INET, cfg.host.c_str(), &addr.sin_addr) != 1)
	{
		LogLine("目标地址无效： %s", cfg.host.c_str());
		closesocket(s);
		Sleep(2000);
		return;
	}
	if (connect(s, (sockaddr*)&addr, sizeof(addr)) != 0)
	{
		LogLine("连接 %s:%d 失败（err=%d），稍后重试", cfg.host.c_str(), cfg.port, WSAGetLastError());
		closesocket(s);
		return;
	}
	// 小帧乒乓协议（心跳/控制）必须关 Nagle，否则与对端延迟 ACK 叠加出几十~上百 ms 假延迟
	{
		BOOL noDelay = TRUE;
		setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
		// 发送超时兜底：send 永久阻塞会把主循环（心跳）一起拖死、被控制台判离线；
		// 5 秒发不出去就让 SendFrame 失败 -> 会话结束走重连，自愈且日志留痕
		DWORD sndTmo = 5000;
		setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sndTmo, sizeof(sndTmo));
	}
	// 本地端地址 = 真正的局域网 IP（走对网卡的那张）；每条连接各算各的
	//（双连接并行后不能再借 hw.lanIp 传递，两条连接的出口地址可能不同）
	std::string myLanIp;
	{
		sockaddr_in local = {};
		int ll = sizeof(local);
		if (getsockname(s, (sockaddr*)&local, &ll) == 0)
		{
			char ip[64] = {};
			InetNtopA(AF_INET, &local.sin_addr, ip, sizeof(ip));
			myLanIp = ip;
		}
	}
	LogLine("已连接 %s:%d（本机 %s），发送 HELLO", cfg.host.c_str(), cfg.port, myLanIp.c_str());

	if (!SendFrame(s, CMD_HELLO, BuildHello(cfg, hw, myLanIp)))
	{
		closesocket(s);
		return;
	}
	uint16_t cmd;
	std::vector<uint8_t> payload;
	if (!RecvFrame(s, cmd, payload, 5000) || cmd != CMD_HELLO_ACK)
	{
		LogLine("等待 HELLO_ACK 失败，断开重连");
		closesocket(s);
		return;
	}
	{
		Reader r(payload.data(), payload.size());
		uint8_t ok = 0;
		std::string msg;
		r.U8(ok); r.Str(msg);
		if (!ok)
		{
			LogLine("控制端拒绝注册： %s（30 秒后重试）", msg.c_str());
			closesocket(s);
			Sleep(30000);
			return;
		}
	}
	LogLine("注册成功，心跳开始（3 秒一次）");
	g_sessionStart = GetTickCount64();

	// 屏幕墙推送状态（控制台 WALL_START/STOP 控制；断线即随会话结束）
	bool wallOn = false;
	uint32_t wallIntervalMs = 5000;
	uint16_t wallWidth = 480;
	DWORD lastWall = 0;
	// 远控子进程（REMOTE_START 拉起；会话结束或 REMOTE_STOP 时回收）
	HANDLE remoteProc = nullptr;

	uint32_t seq = 0;
	uint32_t lastRtt = 0;
	std::map<uint32_t, LONGLONG> sentAt;	// 存 QPC 计数：GetTickCount 粒度 15.6ms，测 1ms 级 RTT 会量化成 15ms
	DWORD lastHb = 0;
	DWORD lastRecv = GetTickCount();
	while (true)
	{
		// 直连会话的失效检查：控制台广播消失/地址变化时立刻收尾，交管理线程重建
		if (abortPred && (*abortPred)())
		{
			LogLine("直连目标失效（控制台广播消失或地址变化），结束直连会话");
			break;
		}
		DWORD now = GetTickCount();
		if (now - lastHb >= 3000 || seq == 0)
		{
			seq++;
			Writer w;
			w.U32(seq);
			w.U32(lastRtt);
			w.U32((uint32_t)((GetTickCount64() - startTick) / 1000));
			if (!SendFrame(s, CMD_HEARTBEAT, w.b)) break;
			sentAt[seq] = QpcNow();
			lastHb = now;
		}
		uint16_t c2;
		std::vector<uint8_t> p2;
		if (RecvFrame(s, c2, p2, 250))
		{
			lastRecv = GetTickCount();
			if (c2 == CMD_HEARTBEAT_ACK)
			{
				Reader r(p2.data(), p2.size());
				uint32_t ackSeq = 0;
				if (r.U32(ackSeq))
				{
					auto it = sentAt.find(ackSeq);
					if (it != sentAt.end())
					{
						lastRtt = (uint32_t)((QpcNow() - it->second) * 1000 / QpcFreq());
						sentAt.erase(sentAt.begin(), std::next(it));
					}
				}
			}
			else if (c2 == CMD_WALL_START)
			{
				Reader r(p2.data(), p2.size());
				uint32_t iv = 0;
				uint16_t w = 0;
				if (r.U32(iv) && r.U16(w) && iv >= 500)
				{
					wallOn = true;
					wallIntervalMs = iv;
					wallWidth = w ? w : 480;
					lastWall = 0;	// 立刻推第一帧
					LogLine("屏幕墙开启：间隔 %u ms，宽 %u", iv, (unsigned)wallWidth);
				}
			}
			else if (c2 == CMD_WALL_STOP)
			{
				wallOn = false;
				LogLine("屏幕墙关闭");
			}
			else if (c2 == CMD_DIRECT_HINT)
			{
				// 控制台经中继转告：它判过网段，咱俩在同一局域网，这是它的
				// 局域网地址——喂给与广播发现同一套状态机（广播被路由器/AP
				// 或多网卡挡住时靠这条兜底，直连照样建得起来）
				Reader r(p2.data(), p2.size());
				std::string ip;
				uint16_t port = 0;
				if (r.Str(ip) && r.U16(port) && port != 0 && ip != cfg.host)
					NoteDirectHint(ip, (int)port);
			}
			else if (c2 == CMD_SCREENSHOT_REQ)
			{
				std::vector<uint8_t> jpeg;
				int w = 0, h = 0;
				if (CaptureWithWatchdog(0, 70, true, jpeg, w, h, "全屏截图"))
				{
					bool locked = IsScreenLocked();
					if (!SendFrame(s, CMD_SCREENSHOT, BuildImageFrame(locked, w, h, jpeg))) break;
					LogLine("全屏截图已发送：%dx%d，%u KB%s", w, h, (unsigned)(jpeg.size() / 1024), locked ? "（锁屏画面）" : "");
				}
				else if (IsScreenLocked())
				{
					// 抓不到图（多为普通用户无权进锁屏桌面）：回纯锁屏标记
					int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
					if (!SendFrame(s, CMD_SCREENSHOT, BuildImageFrame(true, sw, sh, {}))) break;
					LogLine("全屏截图：锁屏中且无权抓取，已回锁屏标记");
				}
				else LogLine("全屏截图抓取失败");
			}
			else if (c2 == CMD_REMOTE_START)
			{
				Reader r(p2.data(), p2.size());
				uint16_t port = 0;
				uint8_t quality = 1, mode = 0;
				if (r.U16(port) && port != 0)
				{
					r.U8(quality);	// 旧控制台不带画质字段时保持默认流畅
					r.U8(mode);	// 旧控制台不带模式字段时保持默认全帧
					if (quality > 1) quality = 1;
					if (mode > 2) mode = 0;
					StopRemoteChild(remoteProc);	// 已有旧会话先回收
					remoteProc = StartRemoteChild(s, cfg, hw, port, quality, mode);
				}
			}
			else if (c2 == CMD_REMOTE_STOP)
			{
				StopRemoteChild(remoteProc);
				LogLine("远控会话结束（控制台下发停止）");
			}
			else if (c2 == CMD_REBOOT || c2 == CMD_SHUTDOWN)
			{
				bool reboot = (c2 == CMD_REBOOT);
				LogLine(reboot ? "收到重启命令，执行重启" : "收到关机命令，执行关机");
				if (ShutdownSystem(reboot))
					LogLine("关机/重启已发起");
				else
					LogLine("关机/重启未能发起，继续运行（详见上面的日志）");	// 不退出、不关会话，继续正常服务
			}
		}
		// 屏幕墙帧：到间隔就抓一帧推过去（抓屏+编码约几十 ms，不影响 3 秒心跳）；
		// 锁屏时照常抓（SYSTEM 身份能进锁屏桌面），帧带锁屏标记，控制台
		// 显示画面加"锁屏"角标；实在抓不到（无权进锁屏桌面）才发纯标记帧
		if (wallOn && GetTickCount() - lastWall >= wallIntervalMs)
		{
			lastWall = GetTickCount();
			std::vector<uint8_t> jpeg;
			int w = 0, h = 0;
			if (CaptureWithWatchdog(wallWidth, 55, true, jpeg, w, h, "屏幕墙"))
			{
				if (!SendFrame(s, CMD_WALL_FRAME, BuildImageFrame(IsScreenLocked(), w, h, jpeg))) break;
			}
			else if (IsScreenLocked())
			{
				int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
				if (!SendFrame(s, CMD_WALL_FRAME, BuildImageFrame(true, sw, sh, {}))) break;
			}
		}
		// 12 秒没收到任何帧（含心跳 ACK）= 死连接（对端崩溃/网络断），断开走重连
		if (GetTickCount() - lastRecv > 12000)
		{
			LogLine("心跳超时（12 秒无帧），断开重连");
			break;
		}
	}
	StopRemoteChild(remoteProc);	// 主会话结束，远控子进程一并回收
	LogLine("会话结束，准备重连");
	closesocket(s);
}

// ---------- 一条连接的重连循环（主连接与直连共用） ----------
// abortPred 非空（直连）时：失效条件成立就整条退出，交 DirectLoop 按最新
// 广播重建；主连接 abortPred 为空，无限重连到底。

static void RunConnectionLoop(const AgentConfig& cfg, HwInfo& hw, ULONGLONG startTick,
	const std::function<bool()>* abortPred)
{
	int backoffMs = 500;
	while (true)
	{
		if (abortPred && (*abortPred)()) return;
		g_sessionStart = 0;
		RunSession(cfg, hw, startTick, abortPred);
		if (abortPred && (*abortPred)()) return;
		// 会话曾建立且存活 >= 2 秒（真掉线，不是连上就被踢）：立即重连一次，
		// 局域网里应该是秒连；只有连不上时才退避，且上限压到 3 秒
		// （旧版上限 15 秒：控制台恢复时被控端常在长退避里干等，表现为"好几秒才上线"）
		if (g_sessionStart && GetTickCount64() - g_sessionStart >= 2000)
		{
			backoffMs = 500;
			continue;
		}
		// 退避切成 100ms 小片，直连失效时能及时退出（主连接无谓词，行为不变）
		for (int waited = 0; waited < backoffMs; waited += 100)
		{
			if (abortPred && (*abortPred)()) return;
			Sleep(100);
		}
		backoffMs = (std::min)(backoffMs * 2, 3000);
	}
}

// ---------- 局域网发现：听控制台广播，维持第二条直连 ----------
// 控制台在局域网里每 2 秒广播一次自己的存在（UDP GDS2 包：标识 + 监听
// 端口）。听到与自己标识一致的广播就记下控制台地址；广播超过 10 秒没再
// 来（控制台关了 / 离开局域网）视为失效。服务器主连接全程不断——两条
// 通道并存，控制台侧按指纹合并、优先直连，中继随时可切回。

static std::mutex g_discMutex;
static std::string g_discIp;		// 最近一次广播的来源 IP（控制台局域网地址）
static int g_discPort = 0;			// 广播里带的控制台 TCP 监听端口
static DWORD g_discLastSeen = 0;	// 最近一次广播时刻（GetTickCount）
static DWORD g_discFreshUntil = 0;	// 直连提示的保鲜期（绝对时刻）：控制台经中继每 10 秒重发一次提示，每次续 25 秒

static bool DiscoveryFresh(std::string& ip, int& port)
{
	std::lock_guard<std::mutex> lk(g_discMutex);
	DWORD now = GetTickCount();
	bool fresh = (g_discLastSeen != 0 && now - g_discLastSeen <= 10000)
		|| (g_discFreshUntil != 0 && (LONG)(g_discFreshUntil - now) > 0);
	if (!fresh || g_discIp.empty() || g_discPort == 0) return false;
	ip = g_discIp;
	port = g_discPort;
	return true;
}

// 记下一次直连提示（控制台经中继下发）：与广播发现共用同一份状态
static void NoteDirectHint(const std::string& ip, int port)
{
	bool changed = false;
	{
		std::lock_guard<std::mutex> lk(g_discMutex);
		changed = (g_discIp != ip || g_discPort != port);
		g_discIp = ip;
		g_discPort = port;
		g_discFreshUntil = GetTickCount() + 25000;	// 每次提示续 25 秒保鲜
	}
	if (changed) LogLine("收到控制台直连提示：%s:%d（将建立直连）", ip.c_str(), port);
}

static void DiscoveryLoop(const AgentConfig& cfg)
{
	SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (u == INVALID_SOCKET) return;
	BOOL reuse = TRUE;
	setsockopt(u, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons(kDiscoveryPort);
	if (bind(u, (sockaddr*)&addr, sizeof(addr)) != 0)
	{
		LogLine("局域网发现监听绑定失败（err=%d），直连发现不可用", WSAGetLastError());
		closesocket(u);
		return;
	}
	DWORD rcvTmo = 1000;
	setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTmo, sizeof(rcvTmo));
	char buf[512];
	while (true)
	{
		sockaddr_in from = {};
		int fl = sizeof(from);
		int n = recvfrom(u, buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
		if (n <= 0) continue;
		Reader r((const uint8_t*)buf, (size_t)n);
		uint32_t magic = 0;
		std::string code;
		uint16_t port = 0;
		if (!r.U32(magic) || magic != kDiscoveryMagic || !r.Str(code) || !r.U16(port)) continue;
		if (code != cfg.code || port == 0) continue;
		char ip[64] = {};
		if (!InetNtopA(AF_INET, &from.sin_addr, ip, sizeof(ip))) continue;
		bool changed = false;
		{
			std::lock_guard<std::mutex> lk(g_discMutex);
			changed = (g_discIp != ip || g_discPort != (int)port);
			g_discIp = ip;
			g_discPort = port;
			g_discLastSeen = GetTickCount();
		}
		if (changed) LogLine("发现局域网控制台：%s:%u（将建立直连）", ip, (unsigned)port);
	}
}

// 直连管理：有新鲜广播且目标不是主连接本身（ini 直接写控制台 IP 的纯
// 局域网模式下主连接就是直连，不必再开一条）时，维持一条到控制台的直连
static void DirectLoop(const AgentConfig& cfg, HwInfo& hw, ULONGLONG startTick)
{
	while (true)
	{
		std::string ip;
		int port = 0;
		if (!DiscoveryFresh(ip, port) || ip == cfg.host)
		{
			Sleep(500);
			continue;
		}
		AgentConfig dcfg = cfg;
		dcfg.host = ip;
		dcfg.port = port;
		const std::string targetIp = ip;
		// 直连会话的失效条件：广播消失（>10 秒）或控制台地址变了
		std::function<bool()> abortPred = [targetIp]() {
			std::string curIp;
			int curPort = 0;
			return !DiscoveryFresh(curIp, curPort) || curIp != targetIp;
		};
		LogLine("建立局域网直连：%s:%d（中继主连接保持）", dcfg.host.c_str(), dcfg.port);
		RunConnectionLoop(dcfg, hw, startTick, &abortPred);
		Sleep(500);	// 直连撤下后稍歇，下一轮按最新广播重建
	}
}

void RunAgent(const AgentConfig& cfg, HwInfo& hw)
{
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
	{
		LogLine("WSAStartup 失败");
		return;
	}
	ULONGLONG startTick = GetTickCount64();
	// 局域网发现 + 直连管理线程（与主连接并行；发现不到控制台时静默待命）
	std::thread(DiscoveryLoop, cfg).detach();
	std::thread(DirectLoop, cfg, std::ref(hw), startTick).detach();
	RunConnectionLoop(cfg, hw, startTick, nullptr);	// 主连接（ini 目标，通常是中继服务器）
}
