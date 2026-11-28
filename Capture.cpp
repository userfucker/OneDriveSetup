// Capture.cpp: 抓屏 + 编码（见 Capture.h）
// GDI 路线：StretchBlt + GDI+ JPEG（墙帧/截图/兜底）。
// DXGI 路线（远控专用）：桌面复制取帧 -> VideoProcessor 在 GPU 上缩放/转 NV12
//   -> 暂存纹理映射（零拷贝包装）-> TurboJPEG（无则 GDI+）编码。
//   产出三态：全帧 JPEG / 脏块 JPEG（只编变化矩形）/ 紧凑 NV12（喂 H.264 编码器）。
#include "Capture.h"

#include <windows.h>
#include <gdiplus.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

#if __has_include("turbojpeg.h")
#include <turbojpeg.h>
#define GD_HAS_TURBO 1
#endif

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

#ifdef GD_HAS_TURBO
// TurboJPEG 编码原始 BGRA 像素（SIMD，比 GDI+ 快数倍）。src 可指向大图中的
// 子矩形（pitch 为大图行距），脏块编码直接借此零拷贝取块。
bool TurboEncode(const uint8_t* bgra, int pitch, int w, int h, int quality,
	std::vector<uint8_t>& jpeg)
{
	static tjhandle tj = nullptr;
	if (!tj) tj = tjInitCompress();
	if (!tj) return false;
	unsigned char* out = nullptr;
	unsigned long outSize = 0;
	if (tjCompress2(tj, (unsigned char*)bgra, w, pitch, h, TJPF_BGRA,
		&out, &outSize, TJSAMP_420, quality, TJFLAG_FASTDCT) != 0 || !out)
		return false;
	jpeg.assign(out, out + outSize);
	tjFree(out);
	return true;
}
#endif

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

// 从映射好的 BGRA 内存编码一帧（或其中一个子矩形区域）：
// TurboJPEG 可用时直接编原始像素；否则包成 GDI+ 位图走 GDI+ 编码。
bool EncodeBgraRegion(const uint8_t* pData, int rowPitch, int x, int y, int w, int h,
	int quality, std::vector<uint8_t>& jpeg)
{
	const uint8_t* ptr = pData + (size_t)y * rowPitch + (size_t)x * 4;
#ifdef GD_HAS_TURBO
	if (TurboEncode(ptr, rowPitch, w, h, quality, jpeg)) return true;
#endif
	Bitmap wrap(w, h, rowPitch, PixelFormat32bppARGB, (BYTE*)ptr);
	if (wrap.GetLastStatus() != Ok) return false;
	return EncodeBitmapToJpeg(wrap, quality, jpeg);
}

// ---------- DXGI 桌面复制（进程内单例；远控子进程专用） ----------

ID3D11Device* g_d3dDev = nullptr;
ID3D11DeviceContext* g_d3dCtx = nullptr;
IDXGIOutputDuplication* g_dupl = nullptr;
ID3D11Texture2D* g_stage = nullptr;
int g_stageW = 0, g_stageH = 0;
DXGI_FORMAT g_stageFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
bool g_dxgiDead = false;

// VideoProcessor（GPU 缩放/色彩转换）：处理器与枚举器按输入/输出尺寸缓存，
// 输出槽分 BGRA 与 NV12 两个（远控 JPEG 路线 / H.264 路线各用其一）
ID3D11VideoDevice* g_vd = nullptr;
ID3D11VideoContext* g_vctx = nullptr;
ID3D11VideoProcessorEnumerator* g_vpEnum = nullptr;
ID3D11VideoProcessor* g_vp = nullptr;
int g_vpSrcW = 0, g_vpSrcH = 0, g_vpDstW = 0, g_vpDstH = 0;
bool g_vpDead = false;
struct VpSlot
{
	ID3D11Texture2D* tex = nullptr;
	ID3D11VideoProcessorOutputView* view = nullptr;
	DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
};
VpSlot g_vpBgra{ nullptr, nullptr, DXGI_FORMAT_B8G8R8A8_UNORM };
VpSlot g_vpNv12{ nullptr, nullptr, DXGI_FORMAT_NV12 };

// CPU 缩放时的目标位图缓存（VP 不可用时的全帧回退路径）
Bitmap* g_scaleBmp = nullptr;
int g_scaleW = 0, g_scaleH = 0;

void ReleaseVpSlot(VpSlot& slot)
{
	if (slot.view) { slot.view->Release(); slot.view = nullptr; }
	if (slot.tex) { slot.tex->Release(); slot.tex = nullptr; }
}

void ReleaseVp()
{
	ReleaseVpSlot(g_vpBgra);
	ReleaseVpSlot(g_vpNv12);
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

// 把桌面纹理在 GPU 上缩放/转换到 slot 的输出纹理；不可用返回 false
bool VpConvert(ID3D11Texture2D* srcTex, int srcW, int srcH, int dstW, int dstH, VpSlot& slot)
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
		g_vpSrcW = srcW; g_vpSrcH = srcH; g_vpDstW = dstW; g_vpDstH = dstH;
	}
	if (!slot.tex)
	{
		D3D11_TEXTURE2D_DESC td{};
		td.Width = (UINT)dstW;
		td.Height = (UINT)dstH;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = slot.fmt;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET;
		if (FAILED(g_d3dDev->CreateTexture2D(&td, nullptr, &slot.tex)) || !slot.tex)
		{ g_vpDead = true; return false; }
		D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
		ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
		ovd.Texture2D.MipSlice = 0;
		if (FAILED(g_vd->CreateVideoProcessorOutputView(slot.tex, g_vpEnum, &ovd, &slot.view)) || !slot.view)
		{ g_vpDead = true; return false; }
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
	HRESULT hr = g_vctx->VideoProcessorBlt(g_vp, slot.view, 0, 1, &stream);
	iv->Release();
	if (FAILED(hr)) { g_vpDead = true; return false; }
	return true;
}

// 一次取帧的上下文：Acquire -> (GPU 转换) -> 暂存 -> Map，End 时逆序释放
struct DxgiShot
{
	ID3D11Texture2D* tex = nullptr;
	D3D11_MAPPED_SUBRESOURCE map{};
	bool mapped = false;
	bool presented = false;		// 本帧有真实画面更新（纯光标移动时为 false）
	int srcW = 0, srcH = 0;		// 桌面尺寸
	int dstW = 0, dstH = 0;		// 目标尺寸
	int copyW = 0, copyH = 0;	// 映射内存尺寸（GPU 已缩放时 = 目标尺寸）
	bool gpuConverted = false;
	std::vector<RECT> dirty;	// 源坐标脏矩形（wantDirty 时取）
	bool hasDirty = false;
};

bool DxgiBegin(int targetWidth, bool nv12Out, bool wantDirty, DxgiShot& sh)
{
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
	if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;	// 无新帧（非错误，调用方看 kind）
	if (hr == DXGI_ERROR_ACCESS_LOST)
	{
		g_dupl->Release();
		g_dupl = nullptr;
		ReleaseVp();	// 尺寸可能已变，VP 一并重建
		if (!InitDxgi()) { g_dxgiDead = true; ReleaseDxgi(); }
		return false;
	}
	if (FAILED(hr) || !res)
	{
		g_dxgiDead = true;
		ReleaseDxgi();
		return false;
	}
	hr = res->QueryInterface(&sh.tex);
	res->Release();
	if (FAILED(hr) || !sh.tex)
	{
		g_dupl->ReleaseFrame();
		return false;
	}
	sh.presented = info.LastPresentTime.QuadPart != 0;

	D3D11_TEXTURE2D_DESC desc{};
	sh.tex->GetDesc(&desc);
	sh.srcW = (int)desc.Width;
	sh.srcH = (int)desc.Height;
	sh.dstW = sh.srcW;
	sh.dstH = sh.srcH;
	if (targetWidth > 0 && targetWidth < sh.srcW)
	{
		sh.dstW = targetWidth;
		sh.dstH = (int)((long long)sh.srcH * targetWidth / sh.srcW);
		if (sh.dstH < 1) sh.dstH = 1;
	}
	// NV12 要求偶数尺寸
	if (nv12Out)
	{
		sh.dstW &= ~1;
		sh.dstH &= ~1;
	}

	if (wantDirty && sh.presented)
	{
		UINT req = 0;
		if (SUCCEEDED(g_dupl->GetFrameDirtyRects(0, nullptr, &req)) && req > 0)
		{
			std::vector<uint8_t> buf(req);
			UINT got = req;
			if (SUCCEEDED(g_dupl->GetFrameDirtyRects(req, (RECT*)buf.data(), &got)))
			{
				size_t cnt = got / sizeof(RECT);
				const RECT* rects = (const RECT*)buf.data();
				sh.dirty.assign(rects, rects + cnt);
				sh.hasDirty = true;
			}
		}
	}

	VpSlot& slot = nv12Out ? g_vpNv12 : g_vpBgra;
	bool needConvert = nv12Out || sh.dstW != sh.srcW || sh.dstH != sh.srcH;
	sh.gpuConverted = needConvert && VpConvert(sh.tex, sh.srcW, sh.srcH, sh.dstW, sh.dstH, slot);
	ID3D11Texture2D* copySrc = sh.gpuConverted ? slot.tex : sh.tex;
	sh.copyW = sh.gpuConverted ? sh.dstW : sh.srcW;
	sh.copyH = sh.gpuConverted ? sh.dstH : sh.srcH;
	DXGI_FORMAT copyFmt = nv12Out && sh.gpuConverted ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;

	if (!g_stage || g_stageW != sh.copyW || g_stageH != sh.copyH || g_stageFmt != copyFmt)
	{
		if (g_stage) { g_stage->Release(); g_stage = nullptr; }
		D3D11_TEXTURE2D_DESC sd{};
		sd.Width = (UINT)sh.copyW;
		sd.Height = (UINT)sh.copyH;
		sd.MipLevels = 1;
		sd.ArraySize = 1;
		sd.Format = copyFmt;
		sd.SampleDesc.Count = 1;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (SUCCEEDED(g_d3dDev->CreateTexture2D(&sd, nullptr, &g_stage)) && g_stage)
		{
			g_stageW = sh.copyW;
			g_stageH = sh.copyH;
			g_stageFmt = copyFmt;
		}
	}
	if (!g_stage) return false;	// End 会释放桌面帧
	g_d3dCtx->CopyResource(g_stage, copySrc);
	if (FAILED(g_d3dCtx->Map(g_stage, 0, D3D11_MAP_READ, 0, &sh.map)))
		return false;
	sh.mapped = true;
	return true;
}

void DxgiEnd(DxgiShot& sh)
{
	if (sh.mapped && g_stage) g_d3dCtx->Unmap(g_stage, 0);
	sh.mapped = false;
	if (sh.tex)
	{
		sh.tex->Release();
		sh.tex = nullptr;
		if (g_dupl) g_dupl->ReleaseFrame();
	}
}

// 从映射内存编码全帧 JPEG（mapped 空间即 copyW x copyH）
bool EncodeFullFromShot(DxgiShot& sh, int quality, std::vector<uint8_t>& jpeg)
{
	const uint8_t* pData = (const uint8_t*)sh.map.pData;
	int pitch = (int)sh.map.RowPitch;
	if (sh.copyW == sh.dstW && sh.copyH == sh.dstH)
		return EncodeBgraRegion(pData, pitch, 0, 0, sh.copyW, sh.copyH, quality, jpeg);
	// VP 不可用时的 CPU 缩放回退：画进缓存位图（双线性）再编码
	if (!g_scaleBmp || g_scaleW != sh.dstW || g_scaleH != sh.dstH)
	{
		delete g_scaleBmp;
		g_scaleBmp = new Bitmap(sh.dstW, sh.dstH, PixelFormat32bppARGB);
		g_scaleW = sh.dstW;
		g_scaleH = sh.dstH;
	}
	if (!g_scaleBmp || g_scaleBmp->GetLastStatus() != Ok) return false;
	Bitmap wrap(sh.copyW, sh.copyH, pitch, PixelFormat32bppARGB, (BYTE*)pData);
	if (wrap.GetLastStatus() != Ok) return false;
	{
		Graphics g(g_scaleBmp);
		g.SetInterpolationMode(InterpolationModeBilinear);
		g.DrawImage(&wrap, Rect(0, 0, sh.dstW, sh.dstH), 0, 0, sh.copyW, sh.copyH, UnitPixel);
	}
	BitmapData bd{};
	Rect fullRc(0, 0, sh.dstW, sh.dstH);
	if (g_scaleBmp->LockBits(&fullRc, ImageLockModeRead,
		PixelFormat32bppARGB, &bd) != Ok)
		return false;
	bool ok = EncodeBgraRegion((const uint8_t*)bd.Scan0, bd.Stride, 0, 0, sh.dstW, sh.dstH, quality, jpeg);
	g_scaleBmp->UnlockBits(&bd);
	return ok;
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

int SyncThreadDesktop()
{
	thread_local HDESK heldDesk = nullptr;	// 本线程已切入并持有的输入桌面句柄
	thread_local wchar_t heldName[128] = {};
	HDESK input = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
	if (!input) return -1;
	wchar_t name[128] = {};
	DWORD needed = 0;
	if (!GetUserObjectInformationW(input, UOI_NAME, name, sizeof(name), &needed))
		name[0] = 0;
	if (heldDesk && wcscmp(name, heldName) == 0)
	{
		CloseDesktop(input);	// 已经在这个桌面上
		return 0;
	}
	if (!SetThreadDesktop(input))
	{
		CloseDesktop(input);
		return -1;	// 多半是普通用户进 Winlogon 桌面被拒
	}
	if (heldDesk) CloseDesktop(heldDesk);
	heldDesk = input;
	wcscpy_s(heldName, name);
	return 1;
}

bool DxgiCaptureDead()
{
	return g_dxgiDead;
}

bool CaptureScreenJpeg(int targetWidth, int quality, bool withCursor,
	std::vector<uint8_t>& jpeg, int& outW, int& outH)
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
			if (withCursor) DrawCursorOnto(memDc, (double)dstW / srcW);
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

bool CaptureRemoteDxgi(int mode, bool forceKey, int targetWidth, int quality, RemoteFrameData& out)
{
	out = RemoteFrameData();
	bool nv12Out = (mode == 2);
	bool wantDirty = (mode == 1);
	DxgiShot sh;
	if (!DxgiBegin(targetWidth, nv12Out, wantDirty, sh))
	{
		DxgiEnd(sh);
		return false;
	}
	out.fullW = sh.dstW;
	out.fullH = sh.dstH;
	if (!sh.presented)
	{
		DxgiEnd(sh);
		return true;	// kind=0：纯光标移动/无更新，本 tick 无帧
	}

	if (mode == 2 && !sh.gpuConverted)
	{
		// VP 转 NV12 不可用：通知调用方改走 JPEG（映射内存是 BGRA，不能冒充 NV12）
		out.nv12Unsupported = true;
		DxgiEnd(sh);
		return true;
	}

	if (mode == 2)
	{
		// NV12 紧凑拷贝：Y 平面逐行 + UV 平面逐行（源行距可能带填充）
		const uint8_t* pData = (const uint8_t*)sh.map.pData;
		int pitch = (int)sh.map.RowPitch;
		int w = sh.copyW, h = sh.copyH;
		out.nv12.resize((size_t)w * h * 3 / 2);
		uint8_t* dst = out.nv12.data();
		for (int y = 0; y < h; y++)
			memcpy(dst + (size_t)y * w, pData + (size_t)y * pitch, w);
		const uint8_t* uvSrc = pData + (size_t)pitch * h;
		uint8_t* uvDst = dst + (size_t)w * h;
		for (int y = 0; y < h / 2; y++)
			memcpy(uvDst + (size_t)y * w, uvSrc + (size_t)y * pitch, w);
		out.kind = 3;
		DxgiEnd(sh);
		return true;
	}

	if (mode == 1 && !forceKey && sh.hasDirty && !sh.dirty.empty())
	{
		// 脏矩形（源坐标）换算到映射空间，逐块编码；块数/面积过大不如整帧
		double fx = (double)sh.copyW / sh.srcW;
		double fy = (double)sh.copyH / sh.srcH;
		struct R { int x, y, w, h; };
		std::vector<R> rs;
		long long area = 0;
		for (const RECT& rc : sh.dirty)
		{
			int x = (int)(rc.left * fx), y = (int)(rc.top * fy);
			int x2 = (int)(rc.right * fx + 0.5), y2 = (int)(rc.bottom * fy + 0.5);
			if (x < 0) x = 0;
			if (y < 0) y = 0;
			if (x2 > sh.copyW) x2 = sh.copyW;
			if (y2 > sh.copyH) y2 = sh.copyH;
			if (x2 - x < 2 || y2 - y < 2) continue;
			rs.push_back({ x, y, x2 - x, y2 - y });
			area += (long long)(x2 - x) * (y2 - y);
		}
		long long fullArea = (long long)sh.copyW * sh.copyH;
		if (!rs.empty() && rs.size() <= 24 && area * 100 <= fullArea * 55)
		{
			const uint8_t* pData = (const uint8_t*)sh.map.pData;
			int pitch = (int)sh.map.RowPitch;
			std::vector<RemoteRectJpeg> rects;
			bool allOk = true;
			for (const R& r : rs)
			{
				RemoteRectJpeg rj;
				rj.x = (uint16_t)r.x;
				rj.y = (uint16_t)r.y;
				rj.w = (uint16_t)r.w;
				rj.h = (uint16_t)r.h;
				if (!EncodeBgraRegion(pData, pitch, r.x, r.y, r.w, r.h, quality, rj.jpeg))
				{ allOk = false; break; }
				rects.push_back(std::move(rj));
			}
			if (allOk)
			{
				out.rects = std::move(rects);
				out.kind = 2;
				DxgiEnd(sh);
				return true;
			}
		}
		// 落回整帧
	}

	// 全帧（mode 0，或脏块模式的关键帧/回退）
	if (EncodeFullFromShot(sh, quality, out.jpeg))
		out.kind = 1;
	DxgiEnd(sh);
	return true;
}
