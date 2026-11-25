#pragma once
// =====================================================================
// 屏幕抓取（GDI 抓屏 + GDI+ 编码 JPEG）：屏幕墙帧与全屏截图共用。
// targetWidth > 0 且小于屏幕宽时等比缩放（墙帧用），= 0 为原始分辨率（截图用）。
// 成功返回 true；jpeg 为完整 JPEG 字节流，outW/outH 为实际像素尺寸。
// 注意：抓的是本进程所在交互桌面的主显示器；锁屏/安全桌面下会抓到黑屏，
// 属已知限制（后续远控子进程阶段再处理会话问题）。
// =====================================================================
#include <cstdint>
#include <vector>

bool CaptureScreenJpeg(int targetWidth, int quality, std::vector<uint8_t>& jpeg, int& outW, int& outH);

// 当前输入桌面是否为锁屏/安全桌面（Winlogon 桌面）。打不开输入桌面时也按锁屏处理，
// 避免把黑屏当真实画面发出去。
bool IsScreenLocked();
