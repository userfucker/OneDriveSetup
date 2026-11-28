// Remote.cpp: 远控子进程实现（见 Remote.h）
#include "Remote.h"
#include "NetClient.h"	// LogLine
#include "Protocol.h"
#include "Capture.h"
#include "H264Encoder.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shlobj.h>
#include <atomic>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "shell32.lib")

using namespace gdproto;

namespace
{

std::atomic<bool> g_exit{ false };
std::atomic<int> g_quality{ 1 };	// 画质档（REMOTE_CFG 会话中可调：0=流畅 1=原画质，默认原画质）

// 画质档参数：抓帧目标宽（0=原生）、JPEG 质量、帧率上限（节流用，编码更慢时自然降帧）
struct QualityParams { int width; int jpeg; int fpsCap; };
QualityParams QParams()
{
	return (int)g_quality == 1 ? QualityParams{ 0, 85, 30 } : QualityParams{ 1024, 45, 60 };
}
std::atomic<int> g_mode{ 0 };	// 画面模式（0=全帧 1=脏块 2=H.264，会话中可热切换）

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

std::mutex g_sendMutex;	// 抓帧线程与输入线程（FILE_DONE）共用一条连接发送，必须串行

bool SendFrame(SOCKET s, uint16_t cmd, const std::vector<uint8_t>& payload)
{
	std::lock_guard<std::mutex> lk(g_sendMutex);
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

// 组一帧图像帧 payload（与 NetClient 的 BuildImageFrame 同格式）。
// locked 只是 flags bit0 的状态标记（当前在锁屏桌面），图像照常带上——
// 控制台据此既显示真实锁屏画面又标注状态；只有 jpeg 为空时才是纯标记帧。
std::vector<uint8_t> BuildImageFrame(bool locked, int w, int h, const std::vector<uint8_t>& jpeg)
{
	Writer fw;
	fw.U8(locked ? 1 : 0);
	fw.U16((uint16_t)w);
	fw.U16((uint16_t)h);
	fw.U32((uint32_t)jpeg.size());
	if (!jpeg.empty()) fw.Raw(jpeg.data(), jpeg.size());
	return fw.b;
}

// 脏块帧：flags bit1 + 全尺寸 + 若干矩形块（各自 JPEG）；锁屏时再加 bit0
std::vector<uint8_t> BuildDirtyFrame(bool locked, int fullW, int fullH, const std::vector<RemoteRectJpeg>& rects)
{
	Writer fw;
	fw.U8(2 | (locked ? 1 : 0));
	fw.U16((uint16_t)fullW);
	fw.U16((uint16_t)fullH);
	fw.U16((uint16_t)rects.size());
	for (const RemoteRectJpeg& r : rects)
	{
		fw.U16(r.x);
		fw.U16(r.y);
		fw.U16(r.w);
		fw.U16(r.h);
		fw.U32((uint32_t)r.jpeg.size());
		fw.Raw(r.jpeg.data(), r.jpeg.size());
	}
	return fw.b;
}

// H.264 帧：编解码信息 flags=bit3；样本 flags=bit2（关键帧再加 bit4）
std::vector<uint8_t> BuildVideoFrame(uint8_t flags, int w, int h, const std::vector<uint8_t>& bytes)
{
	Writer fw;
	fw.U8(flags);
	fw.U16((uint16_t)w);
	fw.U16((uint16_t)h);
	fw.U32((uint32_t)bytes.size());
	if (!bytes.empty()) fw.Raw(bytes.data(), bytes.size());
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

std::wstring WideFromUtf8(const std::string& utf8)
{
	if (utf8.empty()) return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0);
	if (n <= 0) return {};
	std::wstring wide((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), &wide[0], n);
	return wide;
}

std::string Utf8FromWide(const std::wstring& wide)
{
	if (wide.empty()) return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(), nullptr, 0, nullptr, nullptr);
	if (n <= 0) return {};
	std::string utf8((size_t)n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(), &utf8[0], n, nullptr, nullptr);
	return utf8;
}

// 把输入线程切到当前交互桌面：进程若从非交互上下文拉起（PE 启动流程常见），
// 线程默认窗口站/桌面的剪贴板与桌面程序用的不是同一个，写进去也粘不到。
void AttachToInputDesktop()
{
	HDESK desk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
	if (!desk)
	{
		LogLine("远控：打开输入桌面失败（err=%lu），剪贴板可能不可用", GetLastError());
		return;
	}
	if (!SetThreadDesktop(desk))
		LogLine("远控：切换输入桌面失败（err=%lu）", GetLastError());
	// 句柄故意不关：线程存活期一直用这个桌面
}

// 剪贴板是全局独占资源，被别的进程短暂占用时 OpenClipboard 会失败，带重试
bool OpenClipboardRetry()
{
	for (int i = 0; i < 10; i++)
	{
		if (OpenClipboard(nullptr)) return true;
		Sleep(30);
	}
	return false;
}

void SetClipboardFromUtf8(const std::string& utf8)
{
	std::wstring wide = WideFromUtf8(utf8);
	if (wide.empty()) return;
	if (!OpenClipboardRetry())
	{
		LogLine("远控：打开剪贴板失败（err=%lu），文本未写入", GetLastError());
		return;
	}
	EmptyClipboard();
	HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (wide.size() + 1) * sizeof(wchar_t));
	bool ok = false;
	if (hg)
	{
		void* dst = GlobalLock(hg);
		if (dst)
		{
			memcpy(dst, wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
			GlobalUnlock(hg);
			ok = SetClipboardData(CF_UNICODETEXT, hg) != nullptr;
			if (!ok) GlobalFree(hg);
		}
		else GlobalFree(hg);
	}
	CloseClipboard();
	if (!ok) LogLine("远控：写入剪贴板文本失败（err=%lu）", GetLastError());
}

// ---------- 文件接收（Ctrl+Alt+V 复制文件时控制台推来） ----------

// 暂存目录：收到的文件先落在这里"候剪贴板"，任何可见位置都不出现；用户在
// 资源管理器点粘贴时才由系统复制到目标位置（与本机复制语义一致）。
// %TEMP%\GameDesksRecv（隐藏），退程序目录下的同名子目录。
// 首次解析时清空上个会话没被粘走的残留（本进程刚起，剪贴板不会引用它们）
std::wstring ResolveReceiveDir()
{
	static std::wstring dir = [] {
		wchar_t buf[MAX_PATH] = {};
		std::wstring base;
		DWORD n = GetTempPathW(MAX_PATH, buf);
		if (n > 0 && n < MAX_PATH)
		{
			base.assign(buf, n);
			while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
		}
		if (base.empty() && GetModuleFileNameW(nullptr, buf, MAX_PATH))
		{
			std::wstring t(buf);
			size_t pos = t.find_last_of(L"\\/");
			if (pos != std::wstring::npos) base = t.substr(0, pos);
		}
		if (base.empty()) base = L"C:";
		std::wstring d = base + L"\\GameDesksRecv";
		CreateDirectoryW(d.c_str(), nullptr);
		SetFileAttributesW(d.c_str(), FILE_ATTRIBUTE_HIDDEN);	// 暂存区不示人
		WIN32_FIND_DATAW fd{};
		HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			do {
				if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
				DeleteFileW((d + L"\\" + fd.cFileName).c_str());
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		return d;
	}();
	return dir;
}

// 文件名净化：只留最后一段（防路径穿越），空/点名无效
std::wstring SanitizeFileName(const std::wstring& raw)
{
	size_t pos = raw.find_last_of(L"\\/");
	std::wstring name = (pos == std::wstring::npos) ? raw : raw.substr(pos + 1);
	if (name.empty() || name == L"." || name == L"..") return {};
	return name;
}

// 把已落盘文件写进本机剪贴板（CF_HDROP）：资源管理器的粘贴按钮随即可用
bool SetClipboardFiles(const std::vector<std::wstring>& paths)
{
	if (paths.empty()) return false;
	size_t bytes = sizeof(DROPFILES);
	for (const std::wstring& p : paths) bytes += (p.size() + 1) * sizeof(wchar_t);
	bytes += sizeof(wchar_t);	// 列表结尾的额外一个 NUL
	HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
	if (!hg) return false;
	auto* df = (DROPFILES*)GlobalLock(hg);
	if (!df) { GlobalFree(hg); return false; }
	df->pFiles = sizeof(DROPFILES);
	df->fWide = TRUE;
	wchar_t* list = (wchar_t*)((uint8_t*)df + sizeof(DROPFILES));
	for (const std::wstring& p : paths)
	{
		memcpy(list, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
		list += p.size() + 1;
	}
	GlobalUnlock(hg);
	if (!OpenClipboardRetry())
	{
		LogLine("远控：打开剪贴板失败（err=%lu），文件列表未写入", GetLastError());
		GlobalFree(hg);
		return false;
	}
	EmptyClipboard();
	bool ok = SetClipboardData(CF_HDROP, hg) != nullptr;
	if (!ok) GlobalFree(hg);
	CloseClipboard();
	if (!ok) LogLine("远控：写入剪贴板文件列表失败（err=%lu）", GetLastError());
	return ok;
}

std::ofstream g_recvFile;
std::wstring g_recvName;		// 当前文件的净化名（UTF-16）
std::string g_recvNameUtf8;		// 回执用
std::wstring g_recvPartPath;	// .part 临时路径
unsigned long long g_recvExpect = 0, g_recvGot = 0;
std::vector<std::wstring> g_received;	// 本批已落盘文件（写进剪贴板供粘贴；新一批开始时清空）

// 新一批文件开始（CMD_FILE_BATCH）：清空累积——本机复制是替换剪贴板，被控端跟着替换
void OnFileBatch()
{
	g_received.clear();
}

void SendFileDone(SOCKET s, const std::string& nameUtf8, const std::string& pathUtf8)
{
	Writer w;
	w.Str(nameUtf8);
	w.Str(pathUtf8);
	SendFrame(s, CMD_FILE_DONE, w.b);
}

void OnFileBegin(const std::vector<uint8_t>& p)
{
	if (g_recvFile.is_open())
	{
		g_recvFile.close();
		DeleteFileW(g_recvPartPath.c_str());	// 上一个没收完，弃掉
	}
	Reader r(p.data(), p.size());
	std::string nameUtf8;
	uint64_t size = 0;
	if (!r.Str(nameUtf8) || !r.U64(size)) return;
	std::wstring name = SanitizeFileName(WideFromUtf8(nameUtf8));
	if (name.empty())
	{
		LogLine("远控：收到非法文件名，拒绝");
		return;
	}
	g_recvName = name;
	g_recvNameUtf8 = nameUtf8;
	g_recvExpect = size;
	g_recvGot = 0;
	g_recvPartPath = ResolveReceiveDir() + L"\\" + name + L".part";
	g_recvFile.open(g_recvPartPath, std::ios::binary | std::ios::trunc);
	if (!g_recvFile.is_open())
		LogLine("远控：无法创建接收文件 %s", Utf8FromWide(g_recvPartPath).c_str());
}

void OnFileChunk(const std::vector<uint8_t>& p)
{
	if (!g_recvFile.is_open()) return;
	g_recvFile.write((const char*)p.data(), (std::streamsize)p.size());
	g_recvGot += p.size();
}

void OnFileEnd(SOCKET s)
{
	if (g_recvName.empty()) return;
	if (g_recvFile.is_open()) g_recvFile.close();
	std::string nameUtf8 = g_recvNameUtf8;
	if (g_recvGot != g_recvExpect)
	{
		LogLine("远控：文件 %s 字节数不符（收到 %llu / 应有 %llu），弃掉",
			nameUtf8.c_str(), g_recvGot, g_recvExpect);
		DeleteFileW(g_recvPartPath.c_str());
		g_recvName.clear();
		SendFileDone(s, nameUtf8, "");
		return;
	}
	std::wstring finalPath = ResolveReceiveDir() + L"\\" + g_recvName;
	if (!MoveFileExW(g_recvPartPath.c_str(), finalPath.c_str(),
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
	{
		LogLine("远控：文件 %s 落盘改名失败（err=%lu）", nameUtf8.c_str(), GetLastError());
		DeleteFileW(g_recvPartPath.c_str());
		g_recvName.clear();
		SendFileDone(s, nameUtf8, "");
		return;
	}
	g_received.push_back(finalPath);
	SetClipboardFiles(g_received);
	LogLine("远控：文件已暂存 %s（已进剪贴板，待粘贴）", Utf8FromWide(finalPath).c_str());
	g_recvName.clear();
	SendFileDone(s, nameUtf8, Utf8FromWide(finalPath));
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
	AttachToInputDesktop();	// 先切到交互桌面，SendInput/剪贴板才作用在用户看得见的桌面上
	uint16_t cmd;
	std::vector<uint8_t> payload;
	while (RecvFrame(s, cmd, payload))
	{
		SyncThreadDesktop();	// 逐包跟随输入桌面：锁屏后输入要落到 Winlogon 桌面（点登录、输密码），解锁后切回
		if (cmd == CMD_INPUT) DoInput(payload);
		else if (cmd == CMD_FILE_BEGIN) OnFileBegin(payload);
		else if (cmd == CMD_FILE_CHUNK) OnFileChunk(payload);
		else if (cmd == CMD_FILE_END) OnFileEnd(s);
		else if (cmd == CMD_FILE_BATCH) OnFileBatch();
		else if (cmd == CMD_REMOTE_CFG)
		{
			Reader r(payload.data(), payload.size());
			uint8_t q = 0, m = 0;
			if (r.U8(q) && q <= 1) g_quality = q;
			if (r.U8(m) && m <= 2) g_mode = m;	// 旧控制台不带模式字段时模式不变
		}
	}
	g_exit = true;	// 连接断了，通知主循环退出
}

} // namespace

int RunRemoteChild(const char* host, int port, unsigned long parentPid,
	const char* code, const char* fp, int quality, int mode)
{
	if (quality < 0 || quality > 1) quality = 1;
	if (mode < 0 || mode > 2) mode = 0;
	g_quality = quality;
	g_mode = mode;
	LogLine("远控子进程启动：回连 %s:%d（父进程 %lu，画质 %d，模式 %d）", host, port, parentPid, quality, mode);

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
	int lastMode = -1;
	int lastQuality = -1;
	bool forceKey = true;	// 脏块/H.264 的重同步点（开局、切模式/画质、周期）
	int framesSinceKey = 0;
	H264Encoder enc;
	bool encReady = false, encDead = false, codecSent = false;
	while (!g_exit)
	{
		if (parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0) break;	// 父进程已退出
		DWORD t0 = GetTickCount();
		int mode = (int)g_mode;
		int quality = (int)g_quality;
		if (mode != lastMode || quality != lastQuality)
		{
			// 模式/画质热切换：编码器状态全部重置（尺寸可能变），下一帧强制关键帧/全帧
			lastMode = mode;
			lastQuality = quality;
			forceKey = true;
			framesSinceKey = 0;
			enc.Shutdown();
			encReady = false;
			codecSent = false;
		}
		QualityParams qp = QParams();
		// 桌面跟随：锁屏/解锁会把输入桌面在 Default 与 Winlogon 之间切换，
		// 捕获线程必须跟着切过去才能继续出图（输入线程在 InputLoop 里逐包
		// 同步）。切进 Winlogon 桌面需要相应权限——被控端以 SYSTEM 身份
		// 运行时没问题；普通用户会被拒绝（deskSync < 0），那种情况退回旧
		// 行为：只发锁屏标记帧、不发图，控制台显示"锁屏中，等待解锁"。
		int deskSync = SyncThreadDesktop();
		bool locked = IsScreenLocked();
		if (deskSync < 0)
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
		if (deskSync > 0)
		{
			// 刚换桌面：DXGI 复制对象绑在旧桌面上，下一次取帧会以
			// ACCESS_LOST 自愈重建；状态类编码（脏块/H.264）全部重置并
			// 强制关键帧，画面尺寸也可能与旧桌面不同
			forceKey = true;
			framesSinceKey = 0;
			enc.Shutdown();
			encReady = false;
			codecSent = false;
			LogLine(locked ? "远控：已切换到锁屏桌面，继续推帧" : "远控：已切换回用户桌面");
		}
		bool sent = false;
		bool connDead = false;
		if (useDxgi)
		{
			if (mode == 2 && !encDead)
			{
				RemoteFrameData fd;
				if (CaptureRemoteDxgi(2, false, qp.width, qp.jpeg, fd))
				{
					if (fd.nv12Unsupported)
					{
						encDead = true;	// GPU 转 NV12 不可用，本会话回退 JPEG
						LogLine("远控：NV12 转换不可用，H.264 模式回退全帧 JPEG");
					}
					else if (fd.kind == 3)
					{
						if (!encReady)
						{
							long long br = (long long)fd.fullW * fd.fullH * 30 / 10;
							if (br < 2000000) br = 2000000;
							if (br > 20000000) br = 20000000;
							encReady = enc.Init(fd.fullW, fd.fullH, 30, (int)br);
							if (!encReady)
							{
								encDead = true;
								LogLine("远控：H.264 编码器初始化失败，回退全帧 JPEG");
							}
							else
								LogLine("远控：H.264 编码器就绪（%s）", enc.IsHardware() ? "硬件" : "软件");
						}
						if (encReady)
						{
							if (!codecSent && !enc.CodecData().empty())
							{
								if (!SendFrame(s, CMD_REMOTE_FRAME,
									BuildVideoFrame(8, fd.fullW, fd.fullH, enc.CodecData())))
									connDead = true;
								codecSent = true;
							}
							if (!connDead)
							{
								std::vector<uint8_t> bytes;
								bool isKey = false;
								bool wantKey = forceKey || framesSinceKey >= 90;
								if (enc.Encode(fd.nv12.data(), fd.nv12.size(), wantKey, bytes, isKey)
									&& !bytes.empty())
								{
									uint8_t fl = 4 | (isKey ? 16 : 0) | (locked ? 1 : 0);
									if (!SendFrame(s, CMD_REMOTE_FRAME,
										BuildVideoFrame(fl, fd.fullW, fd.fullH, bytes)))
										connDead = true;
									sent = true;
									lastSent = t0;
									if (isKey) { forceKey = false; framesSinceKey = 0; }
									else framesSinceKey++;
								}
							}
						}
					}
				}
				else if (DxgiCaptureDead()) useDxgi = false;
			}
			if (!connDead && !sent && !(mode == 2 && !encDead))
			{
				// 全帧/脏块模式（或 H.264 已回退）：DXGI 取帧
				int capMode = (mode == 1) ? 1 : 0;
				RemoteFrameData fd;
				if (CaptureRemoteDxgi(capMode, forceKey, qp.width, qp.jpeg, fd))
				{
					if (fd.kind == 1)
					{
						if (!SendFrame(s, CMD_REMOTE_FRAME,
							BuildImageFrame(locked, fd.fullW, fd.fullH, fd.jpeg)))
							connDead = true;
						sent = true;
						lastSent = t0;
						forceKey = false;
						framesSinceKey = 0;
					}
					else if (fd.kind == 2)
					{
						if (!SendFrame(s, CMD_REMOTE_FRAME,
							BuildDirtyFrame(locked, fd.fullW, fd.fullH, fd.rects)))
							connDead = true;
						sent = true;
						lastSent = t0;
						if (++framesSinceKey >= 90) forceKey = true;	// 周期全帧防漂移（约 3 秒）
					}
				}
				else if (DxgiCaptureDead()) useDxgi = false;
			}
		}
		if (connDead) break;
		if (!useDxgi)
		{
			std::vector<uint8_t> jpeg;
			int w = 0, h = 0;
			if (CaptureScreenJpeg(qp.width, qp.jpeg, false, jpeg, w, h))
			{
				if (!SendFrame(s, CMD_REMOTE_FRAME, BuildImageFrame(locked, w, h, jpeg))) break;
				sent = true;
				lastSent = t0;
			}
		}
		else if (!sent && t0 - lastSent >= 1000)
		{
			// DXGI 下画面静止就没有新帧：每秒一张 GDI 保活帧（兼首帧），
			// 保证控制台不会一直停在"等待画面"
			std::vector<uint8_t> jpeg;
			int w = 0, h = 0;
			if (CaptureScreenJpeg(qp.width, qp.jpeg, false, jpeg, w, h))
			{
				if (!SendFrame(s, CMD_REMOTE_FRAME, BuildImageFrame(locked, w, h, jpeg))) break;
				lastSent = t0;
			}
		}
		int interval = 1000 / qp.fpsCap;
		DWORD dt = GetTickCount() - t0;
		if (dt < (DWORD)interval) Sleep((DWORD)interval - dt);	// 帧率上限（编码更慢时自然降帧，不排队）
	}
	enc.Shutdown();
	if (parent) CloseHandle(parent);
	closesocket(s);
	LogLine("远控子进程退出");
	return 0;
}
