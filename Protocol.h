#pragma once
// =====================================================================
// 控制端 <-> 被控端 线协议（局域网直连测试版 v1）
//
// 本文件在控制端（gamedesks）与被控端（OneDriveSetup）两个仓库各存一份，
// 内容必须保持一致，改协议时两边同步改。
//
// 帧格式（TCP 流）：FrameHead(12 字节) + payload
//   magic u32 = 0x31534447 ("GDS1")，ver u16 = 1，cmd u16，len u32 = payload 字节数
//   所有整数小端；len 上限 4MB（超限断开）。
// payload 编码：Writer/Reader 小工具；字符串 = u16 长度 + UTF-8 字节（不带结尾 0）。
//
// 命令字：
//   HELLO          被控->控制  上线注册（字段顺序见 BuildHello/ParseHello 注释）
//   HELLO_ACK      控制->被控  u8 ok + str msg
//   HEARTBEAT      被控->控制  u32 seq + u32 rtt_ms（上次往返） + u32 uptime_sec
//   HEARTBEAT_ACK  控制->被控  u32 seq（原样回显，被控端据此算 RTT）
//   WALL_FRAME     被控->控制  屏幕墙帧：u8 flags + u16 w + u16 h + u32 jpeg_len + jpeg 字节
//   SCREENSHOT_REQ 控制->被控  全屏截图请求（空 payload）
//   SCREENSHOT     被控->控制  全屏截图：格式同 WALL_FRAME（全分辨率原图）
//   图像帧 flags：bit0 = 锁屏（此时 jpeg_len = 0，w/h 为屏幕尺寸，无图像数据）
//   WALL_START     控制->被控  开始推墙帧：u32 interval_ms + u16 width（目标宽，高等比缩放）
//   WALL_STOP      控制->被控  停止推墙帧（空 payload）
//   REMOTE_START   控制->被控  开远控会话（主连接下发）：u16 port（远控子进程回连控制台的端口，
//                  IP 取主连接对端地址）+ u8 quality（初始画质档）+ u8 mode（画面模式，见下）；
//                  主进程拉起子进程独立回连
//   REMOTE_STOP    控制->被控  结束远控会话（主连接下发，空 payload）；主进程回收子进程
//   REMOTE_HELLO   子进程->控制 远控连接注册：str code + str fp
//   REMOTE_FRAME   子进程->控制 远控实时帧：格式同 WALL_FRAME（flags + w + h + jpeg）
//   INPUT          控制->子进程 输入事件：u8 type + 变长
//                    1 移动：u16 nx + u16 ny（0..65535 归一化绝对坐标）
//                    2 按键（鼠标）：u8 btn（0 左 1 右 2 中）+ u8 down
//                    3 滚轮：i16 delta（正 = 上滚）
//                    4 按键（键盘）：u8 scan（扫描码）+ u8 ext（扩展键）+ u8 down
//                    5 剪贴板：str text（UTF-8，写入被控端剪贴板）
//   REMOTE_CFG     控制->子进程 会话中调参（远控连接）：u8 quality + u8 mode
//                  quality 画质档：0=流畅（1024 宽 / JPEG 质量 45）1=原画质（原生分辨率 / 质量 85）
//                  mode 画面模式：0=全帧 JPEG 1=脏块 JPEG 2=H.264 硬件编码（三者可会话中热切换）
//   REBOOT/SHUTDOWN 控制->被控 远程重启/关机（后续）
//
// HELLO payload 字段顺序（改顺序 = 改协议版本）：
//   str code          设备标识（10 字符）
//   str hostname      主机名
//   str lan_ip        被控端局域网 IP（连接的本地端地址）
//   str cpu           CPU 名称
//   u32 mem_mb        物理内存 MB
//   str mb_vendor     主板厂商
//   str mb_product    主板型号
//   u8  disk_count    固定磁盘数；每盘：u8 letter(ASCII) + u8 is_ssd + u32 total_gb
//   str fp            机器指纹（guid|mac|disk 三分量哈希再哈希，hex 16）
//   str fp_guid       MachineGuid 哈希
//   str fp_mac        MAC 哈希
//   str fp_disk       系统盘物理序列号哈希
// =====================================================================

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gdproto
{

constexpr uint32_t kMagic = 0x31534447;	// "GDS1"
constexpr uint16_t kVer = 3;	// v3：远控模式协商 + REMOTE_FRAME 自描述（脏块/H.264）
constexpr uint32_t kMaxPayload = 4u * 1024 * 1024;

// 局域网发现：控制台每 2 秒向 UDP kDiscoveryPort 广播一包（U32 幻数 +
// Str 设备标识 + U16 控制台 TCP 监听端口）；被控端听到与自己标识一致的
// 广播，就在服务器主连接之外再向广播来源 IP 开一条直连——同网段时控制台
// 优先走直连，中继作为随时可用的备用通道保留。
constexpr uint32_t kDiscoveryMagic = 0x32445347;	// "GDS2"
constexpr uint16_t kDiscoveryPort = 17119;

enum Cmd : uint16_t
{
	CMD_HELLO = 1,
	CMD_HELLO_ACK = 2,
	CMD_HEARTBEAT = 3,
	CMD_HEARTBEAT_ACK = 4,
	CMD_WALL_FRAME = 5,
	CMD_SCREENSHOT_REQ = 6,
	CMD_SCREENSHOT = 7,
	CMD_REBOOT = 8,
	CMD_SHUTDOWN = 9,
	CMD_WALL_START = 10,
	CMD_WALL_STOP = 11,
	CMD_REMOTE_START = 12,
	CMD_REMOTE_STOP = 13,
	CMD_REMOTE_HELLO = 14,
	CMD_REMOTE_FRAME = 15,
	CMD_INPUT = 16,
	CMD_REMOTE_CFG = 17,
	// 文件推送（远控连接）：BEGIN=str 文件名（仅名）+ u64 总字节；CHUNK=原始字节块
	// （<=256KB）；END=空，子进程校验落盘并把文件写进本机剪贴板（CF_HDROP）；
	// DONE 子进程->控制：str 文件名 + str 保存路径（空 = 失败）
	CMD_FILE_BEGIN = 18,
	CMD_FILE_CHUNK = 19,
	CMD_FILE_END = 20,
	CMD_FILE_DONE = 21,
	// 新一批文件开始（空载荷）：被控端清空历次累积列表，本批落盘后剪贴板只含
	// 本批——与本机"复制即替换剪贴板"的语义一致
	CMD_FILE_BATCH = 22,
	// 服务器中继（控制台 <-> 服务器之间专用，被控端不发这两个）：
	// CONSOLE_HELLO 控制台注册：str code + u8 channel（0 主通道 / 1 远控通道），
	//   服务器回 HELLO_ACK；同标识第二个控制台主通道连入时，旧控制台被踢下线
	// FWD 转发封装：str fp + u16 innerCmd + innerPayload 原始字节——服务器按 fp
	//   把内层帧原样转给对应被控端（主通道）或其远控子进程（远控通道），反向亦然
	// PEER_OFFLINE 只出现在 FWD 的 innerCmd 里（空载荷）：对端连接已断开
	CMD_CONSOLE_HELLO = 23,
	CMD_FWD = 24,
	CMD_PEER_OFFLINE = 25,
	CMD_DIRECT_HINT = 26,	// 控制台经中继告知被控端"咱俩在同一局域网，直连我"（Str 控制台局域网 IP + U16 端口）
};

#pragma pack(push, 1)
struct FrameHead
{
	uint32_t magic;
	uint16_t ver;
	uint16_t cmd;
	uint32_t len;
};
#pragma pack(pop)

struct Writer
{
	std::vector<uint8_t> b;
	void U8(uint8_t v) { b.push_back(v); }
	void U16(uint16_t v) { b.push_back((uint8_t)(v & 0xFF)); b.push_back((uint8_t)(v >> 8)); }
	void U32(uint32_t v) { for (int i = 0; i < 4; i++) b.push_back((uint8_t)(v >> (8 * i))); }
	void U64(uint64_t v) { for (int i = 0; i < 8; i++) b.push_back((uint8_t)(v >> (8 * i))); }
	void Str(const std::string& s)
	{
		U16((uint16_t)(std::min)(s.size(), (size_t)0xFFFF));
		b.insert(b.end(), s.begin(), s.end());
	}
	void Raw(const void* p, size_t n) { const uint8_t* q = (const uint8_t*)p; b.insert(b.end(), q, q + n); }
};

struct Reader
{
	const uint8_t* p = nullptr;
	size_t n = 0;
	size_t off = 0;
	Reader() {}
	Reader(const uint8_t* pp, size_t nn) : p(pp), n(nn) {}
	bool U8(uint8_t& v) { if (off + 1 > n) return false; v = p[off++]; return true; }
	bool U16(uint16_t& v) { if (off + 2 > n) return false; v = (uint16_t)(p[off] | (p[off + 1] << 8)); off += 2; return true; }
	bool U32(uint32_t& v) { if (off + 4 > n) return false; v = 0; for (int i = 0; i < 4; i++) v |= (uint32_t)p[off + i] << (8 * i); off += 4; return true; }
	bool U64(uint64_t& v) { if (off + 8 > n) return false; v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)p[off + i] << (8 * i); off += 8; return true; }
	bool Str(std::string& s)
	{
		uint16_t len = 0;
		if (!U16(len)) return false;
		if (off + len > n) return false;
		s.assign((const char*)p + off, len);
		off += len;
		return true;
	}
	bool Done() const { return off == n; }
};

} // namespace gdproto
