// Remote.cpp: 远控子进程实现（见 Remote.h）
#include "Remote.h"
#include "NetClient.h"	// LogLine
#include "Protocol.h"
#include "Capture.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

using namespace gdproto;

namespace
{

std::atomic<bool> g_exit{ false };
std::atomic<int> g_fps{ 30 };	// 当前帧率上限（REMOTE_CFG 会话中可调：15/30/60）

// ---------- 帧 IO（与 NetClient 同款，本文件自带一份避免互相耦合） ----------

bool SendAll(SOCKET s, const void* data, size_t len)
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

bool SendFrame(SOCKET s, uint16_t cmd, const std::vector<uint8_t>& payload)
{
	FrameHead h;
	h.magic = kMagic; h.ver = kVer; h.cmd = cmd; h.len = (uint32_t)payload.size();
	return SendAll(s, &h, sizeof(h)) && (payload.empty() || SendAll(s, payload.data(), payload.size()));
}

bool RecvExact(SOCKET s, void* data, size_t len)
{
	char* p = (char*)data;
	while (len > 0)
	{
		int n = recv(s, p, (int)(std::min)(len, (size_t)1 << 20), 0);
		if (n <= 0) return false;
		p += n; len -= n;
	}
	return true;
}

bool RecvFrame(SOCKET s, uint16_t& cmd, std::vector<uint8_t>& payload)
{
	FrameHead h;
	if (!RecvExact(s, &h, sizeof(h))) return false;
	if (h.magic != kMagic || h.ver != kVer || h.len > kMaxPayload) return false;
	cmd = h.cmd;
	payload.resize(h.len);
	if (h.len && !RecvExact(s, payload.data(), h.len)) return false;
	return true;
}

// 组一帧图像帧 payload（与 NetClient 的 BuildImageFrame 同格式）
std::vector<uint8_t> BuildImageFrame(bool locked, int w, int h, const std::vector<uint8_t>& jpeg)
{
	Writer fw;
	fw.U8(locked ? 1 : 0);
	fw.U16((uint16_t)w);
	fw.U16((uint16_t)h);
	fw.U32(locked ? 0u : (uint32_t)jpeg.size());
	if (!locked && !jpeg.empty()) fw.Raw(jpeg.data(), jpeg.size());
	return fw.b;
}

// ---------- 输入执行 ----------

void SendMouse(DWORD flags, LONG dx, LONG dy, DWORD data)
{
	INPUT in{};
	in.type = INPUT_MOUSE;
	in.mi.dx = dx;
	in.mi.dy = dy;
	in.mi.dwFlags = flags;
	in.mi.mouseData = data;
	SendInput(1, &in, sizeof(in));
}

void SetClipboardFromUtf8(const std::string& utf8)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0);
	if (n <= 0) return;
	std::wstring wide((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), &wide[0], n);
	if (!OpenClipboard(nullptr)) return;
	EmptyClipboard();
	HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (wide.size() + 1) * sizeof(wchar_t));
	if (hg)
	{
		void* dst = GlobalLock(hg);
		if (dst)
		{
			memcpy(dst, wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
			GlobalUnlock(hg);
			SetClipboardData(CF_UNICODETEXT, hg);
		}
		else GlobalFree(hg);
	}
	CloseClipboard();
}

void DoInput(const std::vector<uint8_t>& p)
{
	Reader r(p.data(), p.size());
	uint8_t type = 0;
	if (!r.U8(type)) return;
	if (type == 1)	// 移动（归一化绝对坐标）
	{
		uint16_t nx = 0, ny = 0;
		if (r.U16(nx) && r.U16(ny))
			SendMouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE, nx, ny, 0);
	}
	else if (type == 2)	// 鼠标按键
	{
		uint8_t btn = 0, down = 0;
		if (r.U8(btn) && r.U8(down))
		{
			DWORD f = 0;
			if (btn == 0) f = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
			else if (btn == 1) f = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
			else if (btn == 2) f = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
			if (f) SendMouse(f, 0, 0, 0);
		}
	}
	else if (type == 3)	// 滚轮
	{
		uint16_t raw = 0;
		if (r.U16(raw))
			SendMouse(MOUSEEVENTF_WHEEL, 0, 0, (DWORD)(int)(short)raw);
	}
	else if (type == 4)	// 键盘（扫描码）
	{
		uint8_t scan = 0, ext = 0, down = 0;
		if (r.U8(scan) && r.U8(ext) && r.U8(down))
		{
			INPUT in{};
			in.type = INPUT_KEYBOARD;
			in.ki.wScan = scan;
			in.ki.dwFlags = KEYEVENTF_SCANCODE
				| (ext ? KEYEVENTF_EXTENDEDKEY : 0)
				| (down ? 0 : KEYEVENTF_KEYUP);
			SendInput(1, &in, sizeof(in));
		}
	}
	else if (type == 5)	// 剪贴板文本
	{
		std::string text;
		if (r.Str(text)) SetClipboardFromUtf8(text);
	}
}

void InputLoop(SOCKET s)
{
	uint16_t cmd;
	std::vector<uint8_t> payload;
	while (RecvFrame(s, cmd, payload))
	{
		if (cmd == CMD_INPUT) DoInput(payload);
		else if (cmd == CMD_REMOTE_CFG)
		{
			Reader r(payload.data(), payload.size());
			uint8_t f = 0;
			if (r.U8(f) && (f == 15 || f == 30 || f == 60)) g_fps = f;
		}
	}
	g_exit = true;	// 连接断了，通知主循环退出
}

} // namespace

int RunRemoteChild(const char* host, int port, unsigned long parentPid,
	const char* code, const char* fp, int fps)
{
	if (fps != 15 && fps != 30 && fps != 60) fps = 30;
	g_fps = fps;
	LogLine("远控子进程启动：回连 %s:%d（父进程 %lu，帧率 %d）", host, port, parentPid, fps);

	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET) return 1;
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons((u_short)port);
	if (InetPtonA(AF_INET, host, &addr.sin_addr) != 1
		|| connect(s, (sockaddr*)&addr, sizeof(addr)) != 0)
	{
		LogLine("远控子进程：回连失败（err=%d）", WSAGetLastError());
		closesocket(s);
		return 1;
	}
	{
		BOOL noDelay = TRUE;
		setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
	}
	{
		Writer w;
		w.Str(code);
		w.Str(fp);
		if (!SendFrame(s, CMD_REMOTE_HELLO, w.b)) { closesocket(s); return 1; }
	}
	LogLine("远控子进程：已连接，开始推帧");

	std::thread inputThread(InputLoop, s);
	inputThread.detach();

	HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)parentPid);
	DWORD lastLockedSent = 0;
	DWORD lastSent = 0;
	bool useDxgi = true;	// 首选 DXGI 桌面复制；不可用（PE/无 GPU）回退 GDI
	while (!g_exit)
	{
		if (parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0) break;	// 父进程已退出
		DWORD t0 = GetTickCount();
		if (IsScreenLocked())
		{
			if (t0 - lastLockedSent >= 1000)
			{
				lastLockedSent = t0;
				int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
				if (!SendFrame(s, CMD_REMOTE_FRAME, BuildImageFrame(true, sw, sh, {}))) break;
			}
			Sleep(100);
			continue;
		}
		std::vector<uint8_t> jpeg;
		int w = 0, h = 0;
		bool sent = false;
		if (useDxgi)
		{
			if (CaptureDxgiJpeg(1280, 60, jpeg, w, h))
			{
				if (!SendFrame(s, CMD_REMOTE_FRAME, BuildImageFrame(false, w, h, jpeg))) break;
				sent = true;
				lastSent = t0;
			}
			else if (DxgiCaptureDead()) useDxgi = false;	// 本进程内永久回退
		}
		if (!useDxgi)
		{
			if (CaptureScreenJpeg(1280, 60, jpeg, w, h))
			{
				if (!SendFrame(s, CMD_REMOTE_FRAME, BuildImageFrame(false, w, h, jpeg))) break;
				sent = true;
				lastSent = t0;
			}
		}
		else if (!sent && t0 - lastSent >= 1000)
		{
			// DXGI 下画面静止就没有新帧：每秒一张 GDI 保活帧（兼首帧），
			// 保证控制台不会一直停在"等待画面"
			if (CaptureScreenJpeg(1280, 60, jpeg, w, h))
			{
				if (!SendFrame(s, CMD_REMOTE_FRAME, BuildImageFrame(false, w, h, jpeg))) break;
				lastSent = t0;
			}
		}
		int interval = 1000 / (std::max)(1, (int)g_fps);
		DWORD dt = GetTickCount() - t0;
		if (dt < (DWORD)interval) Sleep((DWORD)interval - dt);	// 帧率上限（编码更慢时自然降帧，不排队）
	}
	if (parent) CloseHandle(parent);
	closesocket(s);
	LogLine("远控子进程退出");
	return 0;
}
