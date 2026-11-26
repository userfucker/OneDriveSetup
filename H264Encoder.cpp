// H264Encoder.cpp: Media Foundation H.264 编码实现（见 H264Encoder.h）
#include "H264Encoder.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <wmcodecdsp.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

namespace
{

template <typename T> void SafeRelease(T*& p)
{
	if (p) { p->Release(); p = nullptr; }
}

// IID_ICodecAPI（icodecapi.h 中的定义值；直接写死以免头文件组合差异）
const GUID kIidCodecApi = { 0x901db4c7, 0x31ce, 0x41a2, { 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda } };

} // namespace

H264Encoder::~H264Encoder()
{
	Shutdown();
}

void H264Encoder::Shutdown()
{
	if (m_mft)
	{
		if (m_streaming)
			m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
		SafeRelease(m_mft);
	}
	m_streaming = false;
	m_async = false;
	m_hw = false;
	m_frameIdx = 0;
	m_codec.clear();
	MFShutdown();
}

bool H264Encoder::Init(int w, int h, int fps, int bitrateBps)
{
	Shutdown();
	if (FAILED(MFStartup(MF_VERSION))) return false;
	m_w = w;
	m_h = h;
	m_fps = fps;

	// 1) 选编码器：优先硬件 MFT，否则系统内置软件编码器
	IMFActivate** activates = nullptr;
	UINT32 count = 0;
	MFT_REGISTER_TYPE_INFO inType{ MFMediaType_Video, MFVideoFormat_NV12 };
	MFT_REGISTER_TYPE_INFO outType{ MFMediaType_Video, MFVideoFormat_H264 };
	HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
		MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
		&inType, &outType, &activates, &count);
	if (SUCCEEDED(hr) && count > 0)
	{
		hr = activates[0]->ActivateObject(IID_PPV_ARGS(&m_mft));
		for (UINT32 i = 0; i < count; i++) activates[i]->Release();
		CoTaskMemFree(activates);
		if (SUCCEEDED(hr) && m_mft) m_hw = true;
	}
	if (!m_mft)
	{
		hr = CoCreateInstance(__uuidof(CMSH264EncoderMFT), nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(&m_mft));
		if (FAILED(hr) || !m_mft) { Shutdown(); return false; }
	}

	// 异步 MFT（多数硬件编码器）必须先解锁才能用
	IMFAttributes* attrs = nullptr;
	if (SUCCEEDED(m_mft->GetAttributes(&attrs)) && attrs)
	{
		UINT32 async = 0;
		if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async)) && async)
		{
			attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
			m_async = true;
		}
		attrs->Release();
	}

	// 2) 输出类型（编码器必须先设输出）：H.264 + 码率 + 尺寸 + 帧率
	IMFMediaType* outMt = nullptr;
	if (FAILED(MFCreateMediaType(&outMt))) { Shutdown(); return false; }
	outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	outMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
	outMt->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)bitrateBps);
	outMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	outMt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
	MFSetAttributeSize(outMt, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
	MFSetAttributeRatio(outMt, MF_MT_FRAME_RATE, (UINT32)fps, 1);
	MFSetAttributeRatio(outMt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
	hr = m_mft->SetOutputType(0, outMt, 0);
	outMt->Release();
	if (FAILED(hr)) { Shutdown(); return false; }

	// 3) 输入类型：NV12 同尺寸
	IMFMediaType* inMt = nullptr;
	if (FAILED(MFCreateMediaType(&inMt))) { Shutdown(); return false; }
	inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	inMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
	inMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	inMt->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)w);
	MFSetAttributeSize(inMt, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
	MFSetAttributeRatio(inMt, MF_MT_FRAME_RATE, (UINT32)fps, 1);
	MFSetAttributeRatio(inMt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
	hr = m_mft->SetInputType(0, inMt, 0);
	inMt->Release();
	if (FAILED(hr)) { Shutdown(); return false; }

	// 4) 编码参数：CBR、无 B 帧（低延迟）、关键帧间隔 1 秒
	ICodecAPI* codecApi = nullptr;
	if (SUCCEEDED(m_mft->QueryInterface(kIidCodecApi, (void**)&codecApi)) && codecApi)
	{
		VARIANT v;
		VariantInit(&v);
		v.vt = VT_UI4;
		v.ulVal = eAVEncCommonRateControlMode_CBR;
		codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
		v.ulVal = 0;
		codecApi->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
		codecApi->Release();
	}

	hr = m_mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
	hr = m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
	if (SUCCEEDED(hr))
		hr = m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
	if (FAILED(hr)) { Shutdown(); return false; }
	m_streaming = true;
	RefreshCodecData();
	return true;
}

bool H264Encoder::RefreshCodecData()
{
	if (!m_mft) return false;
	IMFMediaType* cur = nullptr;
	if (FAILED(m_mft->GetOutputCurrentType(0, &cur)) || !cur) return false;
	UINT32 size = 0;
	HRESULT hr = cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size);
	if (SUCCEEDED(hr) && size > 0)
	{
		m_codec.resize(size);
		UINT32 got = 0;
		hr = cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, m_codec.data(), size, &got);
		if (FAILED(hr)) m_codec.clear();
	}
	cur->Release();
	return !m_codec.empty();
}

void* H264Encoder::MakeSample(const uint8_t* nv12, size_t size, bool forceKey)
{
	IMFMediaBuffer* buf = nullptr;
	if (FAILED(MFCreateMemoryBuffer((DWORD)size, &buf))) return nullptr;
	BYTE* dst = nullptr;
	DWORD maxLen = 0;
	if (FAILED(buf->Lock(&dst, &maxLen, nullptr)) || maxLen < size)
	{
		buf->Unlock();
		buf->Release();
		return nullptr;
	}
	memcpy(dst, nv12, size);
	buf->Unlock();
	buf->SetCurrentLength((DWORD)size);
	IMFSample* sample = nullptr;
	if (FAILED(MFCreateSample(&sample)))
	{
		buf->Release();
		return nullptr;
	}
	sample->AddBuffer(buf);
	buf->Release();
	long long dur = 10000000LL / (m_fps > 0 ? m_fps : 30);
	sample->SetSampleTime(m_frameIdx * dur);
	sample->SetSampleDuration(dur);
	if (forceKey)
	{
		ICodecAPI* codecApi = nullptr;
		if (SUCCEEDED(m_mft->QueryInterface(kIidCodecApi, (void**)&codecApi)) && codecApi)
		{
			VARIANT v;
			VariantInit(&v);
			v.vt = VT_UI8;
			v.ullVal = (ULONGLONG)(m_frameIdx * dur);
			codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
			codecApi->Release();
		}
	}
	m_frameIdx++;
	return sample;
}

bool H264Encoder::Drain(std::vector<uint8_t>& outBytes, bool& isKey)
{
	MFT_OUTPUT_STREAM_INFO info{};
	if (FAILED(m_mft->GetOutputStreamInfo(0, &info))) return false;
	bool gotAny = false;
	for (;;)
	{
		IMFSample* outSample = nullptr;
		IMFMediaBuffer* outBuf = nullptr;
		if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES))
		{
			if (FAILED(MFCreateMemoryBuffer(info.cbSize > 0 ? info.cbSize : 0x100000, &outBuf)))
				return gotAny;
			if (FAILED(MFCreateSample(&outSample)))
			{
				outBuf->Release();
				return gotAny;
			}
			outSample->AddBuffer(outBuf);
			outBuf->Release();
			outBuf = nullptr;
		}
		MFT_OUTPUT_DATA_BUFFER outData{};
		outData.dwStreamID = 0;
		outData.pSample = outSample;
		DWORD status = 0;
		HRESULT hr = m_mft->ProcessOutput(0, 1, &outData, &status);
		if (outData.pEvents) { outData.pEvents->Release(); outData.pEvents = nullptr; }
		if (hr == MF_E_TRANSFORM_STREAM_CHANGE)
		{
			// 输出格式变了（序列头就绪）：刷新编解码数据，重新取输出类型后继续
			IMFMediaType* cur = nullptr;
			if (SUCCEEDED(m_mft->GetOutputAvailableType(0, 0, &cur)) && cur)
			{
				m_mft->SetOutputType(0, cur, 0);
				cur->Release();
			}
			RefreshCodecData();
			SafeRelease(outSample);
			continue;
		}
		if (FAILED(hr) || !outSample)
		{
			SafeRelease(outSample);
			break;	// MF_E_TRANSFORM_NEED_MORE_INPUT 等：本轮取完
		}
		UINT32 clean = 0;
		if (SUCCEEDED(outSample->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean)
			isKey = true;
		IMFMediaBuffer* buf = nullptr;
		if (SUCCEEDED(outSample->ConvertToContiguousBuffer(&buf)) && buf)
		{
			BYTE* p = nullptr;
			DWORD curLen = 0, maxLen = 0;
			if (SUCCEEDED(buf->Lock(&p, &maxLen, &curLen)) && p && curLen > 0)
			{
				outBytes.insert(outBytes.end(), p, p + curLen);
				gotAny = true;
			}
			buf->Unlock();
			buf->Release();
		}
		SafeRelease(outSample);
	}
	return gotAny;
}

bool H264Encoder::Encode(const uint8_t* nv12, size_t size, bool forceKey,
	std::vector<uint8_t>& outBytes, bool& isKey)
{
	outBytes.clear();
	isKey = false;
	if (!m_mft || !m_streaming) return false;
	IMFSample* sample = (IMFSample*)MakeSample(nv12, size, forceKey);
	if (!sample) return false;

	if (!m_async)
	{
		HRESULT hr = m_mft->ProcessInput(0, sample, 0);
		sample->Release();
		if (hr == MF_E_NOTACCEPTING)
		{
			Drain(outBytes, isKey);
			return true;	// 本帧被丢弃（编码器忙），输出已取走，不算失败
		}
		if (FAILED(hr)) return false;
		Drain(outBytes, isKey);
		return true;
	}

	// 异步 MFT：事件驱动——NeedInput 时喂帧，HaveOutput 时取输出
	IMFMediaEventGenerator* gen = nullptr;
	if (FAILED(m_mft->QueryInterface(&gen)) || !gen)
	{
		sample->Release();
		return false;
	}
	bool fed = false;
	for (int i = 0; i < 300; i++)
	{
		IMFMediaEvent* ev = nullptr;
		HRESULT hr = gen->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
		if (hr == MF_E_NO_EVENTS_AVAILABLE)
		{
			if (fed) break;	// 已喂入且暂无输出事件：输出可能滞后，下帧再取
			Sleep(1);
			continue;
		}
		if (FAILED(hr)) break;
		MediaEventType met = MEUnknown;
		ev->GetType(&met);
		ev->Release();
		if (met == METransformNeedInput)
		{
			if (!fed && SUCCEEDED(m_mft->ProcessInput(0, sample, 0)))
				fed = true;
		}
		else if (met == METransformHaveOutput)
		{
			Drain(outBytes, isKey);
		}
	}
	gen->Release();
	sample->Release();
	return fed;
}
