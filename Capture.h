#pragma once
// =====================================================================
// 屏幕抓取：
//   GDI 路线（CaptureScreenJpeg）：屏幕墙帧与全屏截图共用，PE/无 GPU 兜底。
//     targetWidth > 0 且小于屏幕宽时等比缩放（墙帧用），= 0 为原始分辨率（截图用）。
//   DXGI 路线（CaptureRemoteDxgi）：远控专用。GPU 帧缓冲直读，不扰动桌面渲染
//     （GDI 高频抓屏会让被控端桌面图标闪烁）；支持全帧/脏块/NV12 三种产出。
// 注意：抓的是本进程所在交互桌面的主显示器。
// 远控画面不合成光标：控制台用本地光标（零延迟），帧里烤入的光标只会拖尾成重影。
// =====================================================================
#include <cstdint>
#include <vector>

// withCursor：把当前光标合成进画面（截图/墙帧用；远控传 false，用本地光标）
bool CaptureScreenJpeg(int targetWidth, int quality, bool withCursor,
	std::vector<uint8_t>& jpeg, int& outW, int& outH);

struct RemoteRectJpeg
{
	uint16_t x = 0, y = 0, w = 0, h = 0;
	std::vector<uint8_t> jpeg;
};

struct RemoteFrameData
{
	int kind = 0;	// 0=本 tick 无帧 1=全帧 JPEG 2=脏块 3=NV12（H.264 编码输入）
	bool nv12Unsupported = false;	// mode=2 时 GPU 转 NV12 不可用：调用方应改走 JPEG
	int fullW = 0, fullH = 0;	// 目标尺寸（脏块/NV12 时即完整画面尺寸）
	std::vector<uint8_t> jpeg;				// kind=1
	std::vector<RemoteRectJpeg> rects;		// kind=2
	std::vector<uint8_t> nv12;				// kind=3（紧凑布局，fullW*fullH*3/2 字节）
};

// mode：0=全帧 1=脏块 2=NV12。forceKey：脏块模式强制出全帧（重同步）。
// 返回 false 表示 DXGI 本 tick 不可用；DxgiCaptureDead() 为真时是永久失效，
// 调用方应回退 GDI 全帧。返回 true 且 kind=0 表示画面无变化（非错误）。
bool CaptureRemoteDxgi(int mode, bool forceKey, int targetWidth, int quality, RemoteFrameData& out);
bool DxgiCaptureDead();

// 当前输入桌面是否为锁屏/安全桌面（Winlogon 桌面）。打不开输入桌面时也按锁屏处理，
// 避免把黑屏当真实画面发出去。
bool IsScreenLocked();

// 把调用线程切到当前输入桌面：锁屏/解锁时输入桌面在 Default 与 Winlogon
// 之间切换，捕获与输入线程不跟过去，就只能看到旧桌面、输入也落不到锁屏
// 界面。返回 1 = 刚切换（调用方应重置状态类捕获，如强制关键帧）；
// 0 = 已在当前输入桌面；-1 = 打不开/切不过去（普通用户无权进 Winlogon
// 桌面时），调用方按"看不见安全桌面"处理（只发锁屏标记帧）。
// 桌面句柄由实现按线程持有，调用方不要关。
int SyncThreadDesktop();
