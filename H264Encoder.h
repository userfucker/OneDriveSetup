#pragma once
// =====================================================================
// Media Foundation H.264 编码（远控模式 2）：优先硬件编码 MFT（异步），
// 无硬件时回退系统内置软件编码 MFT（同步）。输入紧凑 NV12，输出带
// SPS/PPS 的样本字节流；CodecData() 为解码端建会话所需的私有数据。
// 任一步失败调用方应回退 JPEG 模式——本类不抛异常、只返回 false。
// =====================================================================
#include <cstdint>
#include <vector>

struct IMFTransform;

class H264Encoder
{
public:
	~H264Encoder();
	bool Init(int w, int h, int fps, int bitrateBps);
	void Shutdown();
	bool Encode(const uint8_t* nv12, size_t size, bool forceKey,
		std::vector<uint8_t>& outBytes, bool& isKey);
	const std::vector<uint8_t>& CodecData() const { return m_codec; }
	bool IsHardware() const { return m_hw; }
	bool Ready() const { return m_mft != nullptr; }

private:
	bool Drain(std::vector<uint8_t>& outBytes, bool& isKey);
	bool RefreshCodecData();
	void* MakeSample(const uint8_t* nv12, size_t size, bool forceKey);	// IMFSample*（失败 nullptr）

	IMFTransform* m_mft = nullptr;
	bool m_async = false;
	bool m_hw = false;
	bool m_streaming = false;
	int m_w = 0, m_h = 0, m_fps = 30;
	long long m_frameIdx = 0;
	std::vector<uint8_t> m_codec;
};
