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

// HBITMAP -> JPEG 字节（不接管 bmp 所有权）
bool EncodeHbitmapToJpeg(HBITMAP bmp, int quality, std::vector<uint8_t>& jpeg)
{
	jpeg.clear();
	Bitmap img(bmp, nullptr);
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

// 创建 32bpp top-down DIB section（BGRA 布局，与 DXGI 桌面纹理一致）
HBITMAP CreateDib(HDC dc, int w, int h, void** bits)
{
	BITMAPINFO bi{};
	bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = -h;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	return CreateDIBSection(dc, &bi, DIB_RGB_COLORS, bits, nullptr, 0);
}

// ---------- DXGI 桌面复制（进程内单例；远控子进程专用） ----------

ID3D11Device* g_d3dDev = nullptr;
ID3D11DeviceContext* g_d3dCtx = nullptr;
IDXGIOutputDuplication* g_dupl = nullptr;
ID3D11Texture2D* g_stage = nullptr;
int g_stageW = 0, g_stageH = 0;
bool g_dxgiDead = false;

void ReleaseDxgi()
{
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

	bool ok = false;
	if (!g_stage || g_stageW != srcW || g_stageH != srcH)
	{
		if (g_stage) { g_stage->Release(); g_stage = nullptr; }
		D3D11_TEXTURE2D_DESC sd = desc;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.BindFlags = 0;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		sd.MiscFlags = 0;
		if (SUCCEEDED(g_d3dDev->CreateTexture2D(&sd, nullptr, &g_stage)) && g_stage)
		{
			g_stageW = srcW;
			g_stageH = srcH;
		}
	}
	if (g_stage)
	{
		g_d3dCtx->CopyResource(g_stage, tex);
		D3D11_MAPPED_SUBRESOURCE map{};
		if (SUCCEEDED(g_d3dCtx->Map(g_stage, 0, D3D11_MAP_READ, 0, &map)))
		{
			HDC screenDc = GetDC(nullptr);
			void* fullBits = nullptr;
			HBITMAP fullDib = screenDc ? CreateDib(screenDc, srcW, srcH, &fullBits) : nullptr;
			if (fullDib && fullBits)
			{
				const uint8_t* src = (const uint8_t*)map.pData;
				uint8_t* dst = (uint8_t*)fullBits;
				for (int y = 0; y < srcH; y++)
					memcpy(dst + (size_t)y * srcW * 4, src + (size_t)y * map.RowPitch, (size_t)srcW * 4);
			}
			g_d3dCtx->Unmap(g_stage, 0);
			if (fullDib && fullBits)
			{
				if (dstW == srcW && dstH == srcH)
				{
					HDC memDc = CreateCompatibleDC(screenDc);
					if (memDc)
					{
						HGDIOBJ old = SelectObject(memDc, fullDib);
						DrawCursorOnto(memDc, 1.0);
						SelectObject(memDc, old);
						DeleteDC(memDc);
					}
					ok = EncodeHbitmapToJpeg(fullDib, quality, jpeg);
				}
				else
				{
					void* dstBits = nullptr;
					HBITMAP dstDib = CreateDib(screenDc, dstW, dstH, &dstBits);
					HDC srcDc = CreateCompatibleDC(screenDc);
					HDC dstDc = CreateCompatibleDC(screenDc);
					if (dstDib && srcDc && dstDc)
					{
						HGDIOBJ o1 = SelectObject(srcDc, fullDib);
						HGDIOBJ o2 = SelectObject(dstDc, dstDib);
						SetStretchBltMode(dstDc, HALFTONE);
						SetBrushOrgEx(dstDc, 0, 0, nullptr);
						if (StretchBlt(dstDc, 0, 0, dstW, dstH, srcDc, 0, 0, srcW, srcH, SRCCOPY))
						{
							DrawCursorOnto(dstDc, (double)dstW / srcW);
							ok = EncodeHbitmapToJpeg(dstDib, quality, jpeg);
						}
						SelectObject(srcDc, o1);
						SelectObject(dstDc, o2);
					}
					if (srcDc) DeleteDC(srcDc);
					if (dstDc) DeleteDC(dstDc);
					if (dstDib) DeleteObject(dstDib);
				}
				if (ok) { outW = dstW; outH = dstH; }
				DeleteObject(fullDib);
			}
			if (screenDc) ReleaseDC(nullptr, screenDc);
		}
	}
	tex->Release();
	g_dupl->ReleaseFrame();
	if (!ok) jpeg.clear();
	return ok;
}
