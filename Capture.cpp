// Capture.cpp: GDI 抓屏 + GDI+ JPEG 编码（见 Capture.h）
#include "Capture.h"

#include <windows.h>
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")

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
			Bitmap img(bmp, nullptr);
			CLSID clsid;
			if (img.GetLastStatus() == Ok && GetJpegClsid(clsid))
			{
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
							{
								ok = true;
								outW = dstW;
								outH = dstH;
							}
						}
					}
					stream->Release();
				}
			}
		}
		SelectObject(memDc, old);
	}
	if (bmp) DeleteObject(bmp);
	if (memDc) DeleteDC(memDc);
	ReleaseDC(nullptr, screenDc);
	if (!ok) jpeg.clear();
	return ok;
}
