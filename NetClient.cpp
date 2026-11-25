#include "NetClient.h"
#include "Protocol.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <map>
#include <string>

#pragma comment(lib, "ws2_32.lib")

using namespace gdproto;

static FILE* g_logFile = nullptr;

void LogLine(const char* fmt, ...)
{
	char msg[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	SYSTEMTIME st;
	GetLocalTime(&st);
	char line[1200];
	snprintf(line, sizeof(line), "[%02d:%02d:%02d] %s\n", st.wHour, st.wMinute, st.wSecond, msg);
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
	if (!g_logFile)
	{
		wchar_t path[MAX_PATH];
		GetModuleFileNameW(nullptr, path, MAX_PATH);
		wchar_t* slash = wcsrchr(path, L'\\');
		if (slash) wcscpy_s(slash + 1, (size_t)(MAX_PATH - (slash + 1 - path)), L"agent.log");
		_wfopen_s(&g_logFile, path, L"a, ccs=UTF-8");
	}
	if (g_logFile) { fputs(line, g_logFile); fflush(g_logFile); }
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

static std::vector<uint8_t> BuildHello(const AgentConfig& cfg, const HwInfo& hw)
{
	Writer w;
	w.Str(cfg.code);
	w.Str(WideToUtf8(hw.hostname));
	w.Str(hw.lanIp);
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

// ---------- 一次会话：连接 -> HELLO -> 心跳循环；返回即断线，由外层重连 ----------

static ULONGLONG g_sessionStart = 0;	// 本次会话建立时刻（用于判断是否曾健康）

static void RunSession(const AgentConfig& cfg, HwInfo& hw, ULONGLONG startTick)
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
	// 本地端地址 = 真正的局域网 IP（走对网卡的那张）
	{
		sockaddr_in local = {};
		int ll = sizeof(local);
		if (getsockname(s, (sockaddr*)&local, &ll) == 0)
		{
			char ip[64] = {};
			InetNtopA(AF_INET, &local.sin_addr, ip, sizeof(ip));
			hw.lanIp = ip;
		}
	}
	LogLine("已连接 %s:%d（本机 %s），发送 HELLO", cfg.host.c_str(), cfg.port, hw.lanIp.c_str());

	if (!SendFrame(s, CMD_HELLO, BuildHello(cfg, hw)))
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

	uint32_t seq = 0;
	uint32_t lastRtt = 0;
	std::map<uint32_t, DWORD> sentAt;
	DWORD lastHb = 0;
	DWORD lastRecv = GetTickCount();
	while (true)
	{
		DWORD now = GetTickCount();
		if (now - lastHb >= 3000 || seq == 0)
		{
			seq++;
			Writer w;
			w.U32(seq);
			w.U32(lastRtt);
			w.U32((uint32_t)((GetTickCount64() - startTick) / 1000));
			if (!SendFrame(s, CMD_HEARTBEAT, w.b)) break;
			sentAt[seq] = now;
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
						lastRtt = GetTickCount() - it->second;
						sentAt.erase(sentAt.begin(), std::next(it));
					}
				}
			}
			// 其余命令字（墙帧确认/关机/重启/截图）在后续步骤接入
		}
		// 12 秒没收到任何帧（含心跳 ACK）= 死连接（对端崩溃/网络断），断开走重连
		if (GetTickCount() - lastRecv > 12000)
		{
			LogLine("心跳超时（12 秒无帧），断开重连");
			break;
		}
	}
	LogLine("会话结束，准备重连");
	closesocket(s);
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
	int backoffMs = 1000;
	while (true)
	{
		g_sessionStart = 0;
		RunSession(cfg, hw, startTick);
		// 曾健康存活超过 30 秒的会话断开，退避从头算；连不上时才逐步拉长
		if (g_sessionStart && GetTickCount64() - g_sessionStart > 30000) backoffMs = 1000;
		Sleep((DWORD)backoffMs);
		backoffMs = (std::min)(backoffMs * 2, 15000);
	}
}
