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

// DXGI 桌面复制抓帧（Win10 首选）：GPU 帧缓冲直读，不扰动桌面渲染（GDI 高频
// 抓屏会让被控端桌面图标闪烁）。返回 false 有两种含义：画面无变化（本 tick
// 无帧，非错误）或 DXGI 不可用/失效——用 DxgiCaptureDead() 区分，后者为真时
// 调用方应在本进程内永久回退 GDI 路线。
bool CaptureDxgiJpeg(int targetWidth, int quality, std::vector<uint8_t>& jpeg, int& outW, int& outH);
bool DxgiCaptureDead();

// 当前输入桌面是否为锁屏/安全桌面（Winlogon 桌面）。打不开输入桌面时也按锁屏处理，
// 避免把黑屏当真实画面发出去。
bool IsScreenLocked();
