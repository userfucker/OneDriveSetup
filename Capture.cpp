// Capture.cpp: 抓屏 + JPEG 编码（见 Capture.h）
// 两条抓屏路线：
//   GDI：StretchBlt 从屏幕 DC 抓（通用兜底，PE/无 GPU 环境可用）；
//   DXGI 桌面复制：GPU 帧缓冲直读，不扰动桌面渲染（GDI 路线高频抓屏会让
//   被控端桌面图标闪烁），Win10 首选；不可用时本进程内标记失效、回退 GDI。
// 两条路线都把光标合成进画面（硬件光标不在帧缓冲里），再统一 JPEG 编码。
#include "Capture.h"

#include <windows.h>
#include <gdiplus.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using namespace Gdiplus;

namespace
{

bool EnsureGdiplus()
{
	static bool ok = [] {
		GdiplusStartupInput input;
		ULONG_PTR token = 0;
		return GdiplusStartup(&token, &input, nullptr) == Ok;
	}();
	return ok;
}

bool GetJpegClsid(CLSID& clsid)
{
	UINT num = 0, size = 0;
	if (GetImageEncodersSize(&num, &size) != Ok || size == 0) return false;
	std::vector<uint8_t> buf(size);
	auto* codecs = (ImageCodecInfo*)buf.data();
	if (GetImageEncoders(num, size, codecs) != Ok) return false;
	for (UINT i = 0; i < num; i++)
	{
		if (wcscmp(codecs[i].MimeType, L"image/jpeg") == 0)
		{
			clsid = codecs[i].Clsid;
			return true;
		}
	}
	return false;
}

// GDI+ Bitmap -> JPEG 字节（不接管 img 所有权）
bool EncodeBitmapToJpeg(Bitmap& img, int quality, std::vector<uint8_t>& jpeg)
{
	jpeg.clear();
	CLSID clsid;
	if (img.GetLastStatus() != Ok || !GetJpegClsid(clsid)) return false;
	ULONG q = (ULONG)quality;
	EncoderParameter param;
	param.Guid = EncoderQuality;
	param.Type = EncoderParameterValueTypeLong;
	param.NumberOfValues = 1;
	param.Value = &q;
	EncoderParameters params;
	params.Count = 1;
	params.Parameter[0] = param;

	IStream* stream = nullptr;
	bool ok = false;
	if (CreateStreamOnHGlobal(nullptr, TRUE, &stream) == S_OK && stream)
	{
		if (img.Save(stream, &clsid, &params) == Ok)
		{
			STATSTG st{};
			LARGE_INTEGER zero{};
			if (stream->Stat(&st, STATFLAG_NONAME) == S_OK
				&& stream->Seek(zero, STREAM_SEEK_SET, nullptr) == S_OK
				&& st.cbSize.QuadPart > 0)
			{
				jpeg.resize((size_t)st.cbSize.QuadPart);
				ULONG read = 0;
				if (stream->Read(jpeg.data(), (ULONG)jpeg.size(), &read) == S_OK
					&& read == (ULONG)jpeg.size())
					ok = true;
			}
		}
		stream->Release();
	}
	if (!ok) jpeg.clear();
	return ok;
}

// HBITMAP -> JPEG 字节（不接管 bmp 所有权）
bool EncodeHbitmapToJpeg(HBITMAP bmp, int quality, std::vector<uint8_t>& jpeg)
{
	Bitmap img(bmp, nullptr);
	return EncodeBitmapToJpeg(img, quality, jpeg);
}

// 把当前光标画到 dc 上（坐标/尺寸按 scale 缩放，与目标图一致）
void DrawCursorOnto(HDC dc, double scale)
{
	CURSORINFO ci{};
	ci.cbSize = sizeof(ci);
	if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
	ICONINFO ii{};
	if (!GetIconInfo(ci.hCursor, &ii)) return;
	int cw = (int)(GetSystemMetrics(SM_CXCURSOR) * scale);
	int ch = (int)(GetSystemMetrics(SM_CYCURSOR) * scale);
	if (cw < 4) cw = 4;
	if (ch < 4) ch = 4;
	int x = (int)((ci.ptScreenPos.x - (LONG)ii.xHotspot) * scale);
	int y = (int)((ci.ptScreenPos.y - (LONG)ii.yHotspot) * scale);
	DrawIconEx(dc, x, y, ci.hCursor, cw, ch, 0, nullptr, DI_NORMAL);
	if (ii.hbmMask) DeleteObject(ii.hbmMask);
	if (ii.hbmColor) DeleteObject(ii.hbmColor);
}

// ---------- DXGI 桌面复制（进程内单例；远控子进程专用） ----------

ID3D11Device* g_d3dDev = nullptr;
ID3D11DeviceContext* g_d3dCtx = nullptr;
IDXGIOutputDuplication* g_dupl = nullptr;
ID3D11Texture2D* g_stage = nullptr;
int g_stageW = 0, g_stageH = 0;
bool g_dxgiDead = false;

// GPU 缩放（VideoProcessor）：桌面纹理先在 GPU 上缩到目标尺寸，CPU 侧暂存
// 只需目标大小（1080p 暂存从 8.3MB 降到 3.7MB），也省掉整帧 CPU 拷贝/拉伸
ID3D11VideoDevice* g_vd = nullptr;
ID3D11VideoContext* g_vctx = nullptr;
ID3D11VideoProcessorEnumerator* g_vpEnum = nullptr;
ID3D11VideoProcessor* g_vp = nullptr;
ID3D11Texture2D* g_vpOut = nullptr;
ID3D11VideoProcessorOutputView* g_vpOv = nullptr;
int g_vpSrcW = 0, g_vpSrcH = 0, g_vpDstW = 0, g_vpDstH = 0;
bool g_vpDead = false;

// CPU 缩放时的目标位图缓存（避免每帧分配/释放数 MB 位图造成内存抖动）
Bitmap* g_scaleBmp = nullptr;
int g_scaleW = 0, g_scaleH = 0;

void ReleaseVp()
{
	if (g_vpOv) { g_vpOv->Release(); g_vpOv = nullptr; }
	if (g_vpOut) { g_vpOut->Release(); g_vpOut = nullptr; }
	if (g_vp) { g_vp->Release(); g_vp = nullptr; }
	if (g_vpEnum) { g_vpEnum->Release(); g_vpEnum = nullptr; }
	g_vpSrcW = g_vpSrcH = g_vpDstW = g_vpDstH = 0;
}

void ReleaseDxgi()
{
	ReleaseVp();
	if (g_vctx) { g_vctx->Release(); g_vctx = nullptr; }
	if (g_vd) { g_vd->Release(); g_vd = nullptr; }
	if (g_stage) { g_stage->Release(); g_stage = nullptr; }
	if (g_dupl) { g_dupl->Release(); g_dupl = nullptr; }
	if (g_d3dCtx) { g_d3dCtx->Release(); g_d3dCtx = nullptr; }
	if (g_d3dDev) { g_d3dDev->Release(); g_d3dDev = nullptr; }
	g_stageW = g_stageH = 0;
}

bool InitDxgi()
{
	D3D_FEATURE_LEVEL fl{};
	HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
		&g_d3dDev, &fl, &g_d3dCtx);
	if (FAILED(hr) || !g_d3dDev) return false;
	IDXGIDevice* dxgiDev = nullptr;
	if (FAILED(g_d3dDev->QueryInterface(&dxgiDev)) || !dxgiDev) return false;
	IDXGIAdapter* adapter = nullptr;
	HRESULT hrA = dxgiDev->GetAdapter(&adapter);
	dxgiDev->Release();
	if (FAILED(hrA) || !adapter) return false;
	IDXGIOutput* output = nullptr;
	HRESULT hrO = adapter->EnumOutputs(0, &output);
	adapter->Release();
	if (FAILED(hrO) || !output) return false;
	IDXGIOutput1* output1 = nullptr;
	HRESULT hr1 = output->QueryInterface(&output1);
	output->Release();
	if (FAILED(hr1) || !output1) return false;
	hr = output1->DuplicateOutput(g_d3dDev, &g_dupl);
	output1->Release();
	return SUCCEEDED(hr) && g_dupl != nullptr;
}

// 把桌面纹理在 GPU 上缩放到 g_vpOut（目标尺寸）；不可用返回 false，调用方走 CPU 路径
bool VpScale(ID3D11Texture2D* srcTex, int srcW, int srcH, int dstW, int dstH)
{
	if (g_vpDead || !g_d3dDev || !g_d3dCtx) return false;
	if (!g_vp || g_vpSrcW != srcW || g_vpSrcH != srcH || g_vpDstW != dstW || g_vpDstH != dstH)
	{
		ReleaseVp();
		if (!g_vd && FAILED(g_d3dDev->QueryInterface(&g_vd))) { g_vpDead = true; return false; }
		if (!g_vctx && FAILED(g_d3dCtx->QueryInterface(&g_vctx))) { g_vpDead = true; return false; }
		D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
		cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
		cd.InputWidth = (UINT)srcW;
		cd.InputHeight = (UINT)srcH;
		cd.OutputWidth = (UINT)dstW;
		cd.OutputHeight = (UINT)dstH;
		cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
		if (FAILED(g_vd->CreateVideoProcessorEnumerator(&cd, &g_vpEnum)) || !g_vpEnum)
		{ g_vpDead = true; return false; }
		if (FAILED(g_vd->CreateVideoProcessor(g_vpEnum, 0, &g_vp)) || !g_vp)
		{ g_vpDead = true; return false; }
		D3D11_TEXTURE2D_DESC td{};
		td.Width = (UINT)dstW;
		td.Height = (UINT)dstH;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET;
		if (FAILED(g_d3dDev->CreateTexture2D(&td, nullptr, &g_vpOut)) || !g_vpOut)
		{ g_vpDead = true; return false; }
		D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
		ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
		ovd.Texture2D.MipSlice = 0;
		if (FAILED(g_vd->CreateVideoProcessorOutputView(g_vpOut, g_vpEnum, &ovd, &g_vpOv)) || !g_vpOv)
		{ g_vpDead = true; return false; }
		g_vpSrcW = srcW; g_vpSrcH = srcH; g_vpDstW = dstW; g_vpDstH = dstH;
	}
	D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
	ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
	ivd.Texture2D.MipSlice = 0;
	ivd.Texture2D.ArraySlice = 0;
	ID3D11VideoProcessorInputView* iv = nullptr;
	if (FAILED(g_vd->CreateVideoProcessorInputView(srcTex, g_vpEnum, &ivd, &iv)) || !iv)
	{ g_vpDead = true; return false; }
	D3D11_VIDEO_PROCESSOR_STREAM stream{};
	stream.Enable = TRUE;
	stream.pInputSurface = iv;
	HRESULT hr = g_vctx->VideoProcessorBlt(g_vp, g_vpOv, 0, 1, &stream);
	iv->Release();
	if (FAILED(hr)) { g_vpDead = true; return false; }
	return true;
}

} // namespace

bool IsScreenLocked()
{
	HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
	if (!desk) return true;	// 安全桌面切换瞬间打不开，按锁屏处理
	wchar_t name[128] = {};
	DWORD needed = 0;
	bool locked = false;
	if (GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed))
		locked = (wcscmp(name, L"Winlogon") == 0);
	CloseDesktop(desk);
	return locked;
}

bool DxgiCaptureDead()
{
	return g_dxgiDead;
}

bool CaptureScreenJpeg(int targetWidth, int quality, std::vector<uint8_t>& jpeg, int& outW, int& outH)
{
	jpeg.clear();
	outW = 0;
	outH = 0;
	if (!EnsureGdiplus()) return false;

	int srcW = GetSystemMetrics(SM_CXSCREEN);
	int srcH = GetSystemMetrics(SM_CYSCREEN);
	if (srcW <= 0 || srcH <= 0) return false;
	int dstW = srcW, dstH = srcH;
	if (targetWidth > 0 && targetWidth < srcW)
	{
		dstW = targetWidth;
		dstH = (int)((long long)srcH * targetWidth / srcW);
		if (dstH < 1) dstH = 1;
	}

	HDC screenDc = GetDC(nullptr);
	if (!screenDc) return false;
	HDC memDc = CreateCompatibleDC(screenDc);
	HBITMAP bmp = memDc ? CreateCompatibleBitmap(screenDc, dstW, dstH) : nullptr;

	bool ok = false;
	if (memDc && bmp)
	{
		HGDIOBJ old = SelectObject(memDc, bmp);
		SetStretchBltMode(memDc, HALFTONE);
		SetBrushOrgEx(memDc, 0, 0, nullptr);
		if (StretchBlt(memDc, 0, 0, dstW, dstH, screenDc, 0, 0, srcW, srcH, SRCCOPY | CAPTUREBLT))
		{
			DrawCursorOnto(memDc, (double)dstW / srcW);
			ok = EncodeHbitmapToJpeg(bmp, quality, jpeg);
			if (ok) { outW = dstW; outH = dstH; }
		}
		SelectObject(memDc, old);
	}
	if (bmp) DeleteObject(bmp);
	if (memDc) DeleteDC(memDc);
	ReleaseDC(nullptr, screenDc);
	if (!ok) jpeg.clear();
	return ok;
}

bool CaptureDxgiJpeg(int targetWidth, int quality, std::vector<uint8_t>& jpeg, int& outW, int& outH)
{
	jpeg.clear();
	outW = 0;
	outH = 0;
	if (g_dxgiDead) return false;
	if (!EnsureGdiplus()) return false;
	if (!g_dupl && !InitDxgi())
	{
		g_dxgiDead = true;
		ReleaseDxgi();
		return false;
	}

	IDXGIResource* res = nullptr;
	DXGI_OUTDUPL_FRAME_INFO info{};
	HRESULT hr = g_dupl->AcquireNextFrame(0, &info, &res);
	if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;	// 画面无变化，本tick无帧（非错误）
	if (hr == DXGI_ERROR_ACCESS_LOST)
	{
		// 全屏切换/分辨率变化/锁屏切换会让复制接口失效：重建一次，再失败回退 GDI
		g_dupl->Release();
		g_dupl = nullptr;
		ReleaseVp();	// 输入尺寸可能已变，VP 一并重建
		if (!InitDxgi()) { g_dxgiDead = true; ReleaseDxgi(); }
		return false;
	}
	if (FAILED(hr) || !res)
	{
		g_dxgiDead = true;
		ReleaseDxgi();
		return false;
	}
	ID3D11Texture2D* tex = nullptr;
	hr = res->QueryInterface(&tex);
	res->Release();
	if (FAILED(hr) || !tex)
	{
		g_dupl->ReleaseFrame();
		return false;
	}

	D3D11_TEXTURE2D_DESC desc{};
	tex->GetDesc(&desc);
	int srcW = (int)desc.Width, srcH = (int)desc.Height;
	int dstW = srcW, dstH = srcH;
	if (targetWidth > 0 && targetWidth < srcW)
	{
		dstW = targetWidth;
		dstH = (int)((long long)srcH * targetWidth / srcW);
		if (dstH < 1) dstH = 1;
	}

	// 优先 GPU 缩放：暂存纹理只需目标尺寸；不可用则整帧拷入大暂存走 CPU 缩放
	bool gpuScaled = (dstW != srcW || dstH != srcH) && VpScale(tex, srcW, srcH, dstW, dstH);
	ID3D11Texture2D* copySrc = gpuScaled ? g_vpOut : tex;
	int copyW = gpuScaled ? dstW : srcW;
	int copyH = gpuScaled ? dstH : srcH;

	bool ok = false;
	if (!g_stage || g_stageW != copyW || g_stageH != copyH)
	{
		if (g_stage) { g_stage->Release(); g_stage = nullptr; }
		D3D11_TEXTURE2D_DESC sd{};
		sd.Width = (UINT)copyW;
		sd.Height = (UINT)copyH;
		sd.MipLevels = 1;
		sd.ArraySize = 1;
		sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		sd.SampleDesc.Count = 1;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (SUCCEEDED(g_d3dDev->CreateTexture2D(&sd, nullptr, &g_stage)) && g_stage)
		{
			g_stageW = copyW;
			g_stageH = copyH;
		}
	}
	if (g_stage)
	{
		g_d3dCtx->CopyResource(g_stage, copySrc);
		D3D11_MAPPED_SUBRESOURCE map{};
		if (SUCCEEDED(g_d3dCtx->Map(g_stage, 0, D3D11_MAP_READ, 0, &map)))
		{
			// 直接把映射内存包成 GDI+ 位图（零拷贝；旧路径要先整帧 memcpy 进 DIB 再拉伸）
			Bitmap wrap(copyW, copyH, (INT)map.RowPitch, PixelFormat32bppARGB, (BYTE*)map.pData);
			if (wrap.GetLastStatus() == Ok)
			{
				if (gpuScaled || (dstW == srcW && dstH == srcH))
				{
					// 已是目标尺寸：光标直接画在包装位图上再编码
					Graphics g(&wrap);
					HDC hdc = g.GetHDC();
					if (hdc) { DrawCursorOnto(hdc, (double)dstW / srcW); g.ReleaseHDC(hdc); }
					ok = EncodeBitmapToJpeg(wrap, quality, jpeg);
				}
				else
				{
					// CPU 缩放：画进缓存的目标位图（双线性，比 HALFTONE 拉伸快数倍）
					if (!g_scaleBmp || g_scaleW != dstW || g_scaleH != dstH)
					{
						delete g_scaleBmp;
						g_scaleBmp = new Bitmap(dstW, dstH, PixelFormat32bppARGB);
						g_scaleW = dstW;
						g_scaleH = dstH;
					}
					if (g_scaleBmp && g_scaleBmp->GetLastStatus() == Ok)
					{
						Graphics g(g_scaleBmp);
						g.SetInterpolationMode(InterpolationModeBilinear);
						g.DrawImage(&wrap, Rect(0, 0, dstW, dstH), 0, 0, srcW, srcH, UnitPixel);
						HDC hdc = g.GetHDC();
						if (hdc) { DrawCursorOnto(hdc, (double)dstW / srcW); g.ReleaseHDC(hdc); }
						ok = EncodeBitmapToJpeg(*g_scaleBmp, quality, jpeg);
					}
				}
			}
			g_d3dCtx->Unmap(g_stage, 0);
		}
	}
	tex->Release();
	g_dupl->ReleaseFrame();
	if (ok) { outW = dstW; outH = dstH; }
	if (!ok) jpeg.clear();
	return ok;
}
