#include "framebuffer_window.h"
#include "types.h"
#include "hw/pvr/framebuffer_state.h"
#include "hw/pvr/pvr_regs.h"
#include "oslib/i18n.h"
#include <nowide/convert.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

namespace framebufferWindow
{
namespace
{
constexpr wchar_t windowClass[] = L"FlycastFramebufferState";
constexpr UINT stopMessage = WM_APP + 1;
std::atomic<HWND> fbWindow{};
std::atomic<bool> stopping{}, closed{}, finished{true};

// Every user-visible string, translated on the main thread before the
// native window thread starts.
enum Text
{
	Title, Waiting, Paused, Live, DisplayedFrame, NoImage, ImageInfo,
	ReadSection, Output, ReadAddress, PixelFormat, Size, Modulus, LineDoubling, Concat,
	ChromaThreshold, StripBuffer,
	WriteSection, WriteAddress, PackMode, Dithering, LineStride, ClipX, ClipY, Scaler,
	AlphaThreshold, KValue,
	VideoSection, VideoMode, Interlace, CurrentField, PixelDoubling, StartPosition,
	BorderColor, Blanking,
	ActivitySection, FbRenders, TextureRenders, DisplayFlips, CpuWrites, DisplayedBuffer,
	LastRender, FbEmulation,
	Enabled, Disabled, On, Off, PerSecond, MatchesRender, PreviousRender, DiffersRender, NotRendered,
	EmulationFull, EmulationFast, RenderToTexture, HalfWidth, Field1, Field2, Note,
	TextCount
};

constexpr std::array<const char *, TextCount> englishText{
	"Frame Buffer Panel",
	"Waiting for the emulator...",
	"Paused - showing the last captured state.",
	"Live - registers sampled every vblank.",
	"Displayed frame (VRAM)",
	"No image: the display is disabled.",
	"%d x %d pixels, decoded about 10 times per second",
	"Display (read)",
	"Display output",
	"Read address",
	"Pixel format",
	"Size",
	"Line modulus",
	"Line doubling",
	"Padding bits",
	"Chroma threshold",
	"Strip buffer",
	"Render target (write)",
	"Write address",
	"Pack mode",
	"Dithering",
	"Line stride",
	"Clip X",
	"Clip Y",
	"Scaler",
	"Alpha threshold",
	"K value",
	"Video output",
	"Video mode",
	"Interlace",
	"Current field",
	"Pixel doubling",
	"Start position",
	"Border color",
	"Video blanking",
	"Activity",
	"Renders to frame buffer",
	"Renders to texture",
	"Displayed buffer flips",
	"CPU writes to the displayed buffer",
	"Displayed buffer",
	"Render addresses (latest / previous)",
	"Frame buffer emulation",
	"Enabled",
	"Disabled",
	"On",
	"Off",
	"%.1f / s",
	"Latest render",
	"Previous render (double buffering)",
	"Not a recent render target",
	"No render yet",
	"Full (Emulate frame buffer)",
	"Fast (renderer output only)",
	"Render to texture",
	"horizontal 1/2",
	"Field 1",
	"Field 2",
	"Registers are read from the PowerVR2 at each vblank. The preview is decoded from emulated VRAM: "
	"unless frame buffer emulation is enabled, rendered 3D frames are not written back to VRAM, "
	"so the preview may be black or stale while the game window shows the picture.",
};

using Labels = std::array<std::wstring, TextCount>;

template<typename... Args>
std::wstring format(const std::wstring& pattern, Args... args)
{
	wchar_t text[512]{};
	swprintf(text, std::size(text), pattern.c_str(), args...);
	return text;
}

std::wstring hex(u32 value, int digits = 6)
{
	wchar_t text[16];
	swprintf(text, std::size(text), L"0x%0*X", digits, value);
	return text;
}

enum class RowType { Text, Heading, Pair, Image };
struct Row
{
	RowType type;
	std::wstring label, value;
};

struct Rate
{
	u64 lastCount = 0;
	double perSecond = 0;
};

struct View
{
	HWND window{};
	HFONT font{}, boldFont{};
	int dpi = 96, width = 0, height = 0, scroll = 0, wheel = 0;
	Labels labels;
	std::vector<Row> rows;
	framebufferState::Snapshot snapshot;
	u64 lastVblanks = 0;
	ULONGLONG lastAdvance = 0, rateTime = 0;
	std::array<Rate, 4> rates{};

	int px(int value) const { return MulDiv(value, dpi, 96); }
	const std::wstring& tr(Text text) const { return labels[text]; }

	void setFont()
	{
		if (font)
			DeleteObject(font);
		if (boldFont)
			DeleteObject(boldFont);
		auto create = [&](int weight) {
			return CreateFontW(-px(15), 0, 0, 0, weight, FALSE, FALSE, FALSE,
					DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
					DEFAULT_PITCH, L"Segoe UI");
		};
		font = create(FW_NORMAL);
		boldFont = create(FW_SEMIBOLD);
	}

	void updateRates(ULONGLONG now)
	{
		const std::array<u64, 4> counts{ snapshot.renders, snapshot.textureRenders,
			snapshot.displayFlips, snapshot.directWrites };
		if (rateTime == 0 || counts[0] < rates[0].lastCount)
		{
			// First sample or capture restarted
			for (size_t i = 0; i < rates.size(); i++)
				rates[i] = { counts[i], 0 };
			rateTime = now;
			return;
		}
		if (now - rateTime < 1000)
			return;
		const double seconds = (now - rateTime) / 1000.0;
		for (size_t i = 0; i < rates.size(); i++)
		{
			rates[i].perSecond = (counts[i] - rates[i].lastCount) / seconds;
			rates[i].lastCount = counts[i];
		}
		rateTime = now;
	}

	void refresh()
	{
		framebufferState::get(snapshot);
		const ULONGLONG now = GetTickCount64();
		const bool advanced = snapshot.vblanks != lastVblanks;
		if (advanced)
		{
			lastVblanks = snapshot.vblanks;
			lastAdvance = now;
		}
		const bool live = snapshot.valid && now - lastAdvance < 500;
		if (live)
			updateRates(now);
		else
			rateTime = 0;
		buildRows(live);
		updateScroll();
		InvalidateRect(window, nullptr, FALSE);
	}

	void buildRows(bool live)
	{
		rows.clear();
		auto text = [&](const std::wstring& value) { rows.push_back({ RowType::Text, value, {} }); };
		auto heading = [&](Text label) { rows.push_back({ RowType::Heading, tr(label), {} }); };
		auto pair = [&](Text label, const std::wstring& value) { rows.push_back({ RowType::Pair, tr(label), value }); };
		auto onOff = [&](bool value) { return value ? tr(On) : tr(Off); };
		auto rate = [&](int index) { return format(tr(PerSecond), rates[index].perSecond); };

		if (!snapshot.valid)
		{
			text(tr(Waiting));
			text(tr(Note));
			return;
		}
		text(live ? tr(Live) : tr(Paused));

		FB_R_CTRL_type rctrl{};
		rctrl.full = snapshot.fbRCtrl;
		FB_R_SIZE_type rsize{};
		rsize.full = snapshot.fbRSize;
		FB_W_CTRL_type wctrl{};
		wctrl.full = snapshot.fbWCtrl;
		FB_W_LINESTRIDE_type stride{};
		stride.full = snapshot.fbWLinestride;
		FB_X_CLIP_type xclip{};
		xclip.full = snapshot.fbXClip;
		FB_Y_CLIP_type yclip{};
		yclip.full = snapshot.fbYClip;
		SPG_CONTROL_type spg{};
		spg.full = snapshot.spgControl;
		SPG_STATUS_type status{};
		status.full = snapshot.spgStatus;
		VO_CONTROL_type vo{};
		vo.full = snapshot.voControl;
		VO_STARTX_type startx{};
		startx.full = snapshot.voStartX;
		VO_STARTY_type starty{};
		starty.full = snapshot.voStartY;
		SCALER_CTL_type scaler{};
		scaler.full = snapshot.scalerCtl;

		heading(DisplayedFrame);
		rows.push_back({ RowType::Image, {}, {} });
		if (!snapshot.image.empty())
			text(format(tr(ImageInfo), snapshot.imageWidth, snapshot.imageHeight));

		heading(ReadSection);
		pair(Output, rctrl.fb_enable ? tr(Enabled) : tr(Disabled));
		std::wstring address = hex(snapshot.fbRSof1);
		if (spg.interlace || snapshot.fbRSof2 != snapshot.fbRSof1)
			address += L"  /  " + hex(snapshot.fbRSof2);
		pair(ReadAddress, address);
		static constexpr const wchar_t *readFormats[] {
			L"RGB 0555 (16-bit)", L"RGB 565 (16-bit)", L"RGB 888 (24-bit packed)", L"RGB C888 (32-bit)"
		};
		pair(PixelFormat, readFormats[rctrl.fb_depth & 3]);
		pair(Size, format(L"%d x %d  (FB_R_SIZE %u x %u)", snapshot.displayWidth, snapshot.displayHeight,
				rsize.fb_x_size + 1u, rsize.fb_y_size + 1u));
		pair(Modulus, std::to_wstring(rsize.fb_modulus));
		pair(LineDoubling, onOff(rctrl.fb_line_double));
		pair(Concat, std::to_wstring(rctrl.fb_concat));
		pair(ChromaThreshold, std::to_wstring(rctrl.fb_chroma_threshold));
		pair(StripBuffer, rctrl.fb_strip_buf_en ? format(L"%ls (%u)", tr(On).c_str(), rctrl.fb_stripsize) : tr(Off));

		heading(WriteSection);
		if (snapshot.fbWSof1 & 0x1000000)
			pair(WriteAddress, hex(snapshot.fbWSof1 & 0xfffffc) + L"  (" + tr(RenderToTexture) + L")");
		else
			pair(WriteAddress, hex(snapshot.fbWSof1) + L"  /  " + hex(snapshot.fbWSof2));
		static constexpr const wchar_t *packModes[] {
			L"KRGB 0555 (16-bit)", L"RGB 565 (16-bit)", L"ARGB 4444 (16-bit)", L"ARGB 1555 (16-bit)",
			L"RGB 888 (24-bit packed)", L"KRGB 0888 (32-bit)", L"ARGB 8888 (32-bit)", L"Reserved (7)"
		};
		pair(PackMode, packModes[wctrl.fb_packmode & 7]);
		pair(Dithering, onOff(wctrl.fb_dither));
		pair(LineStride, format(L"%u bytes", stride.stride * 8u));
		pair(ClipX, format(L"%u - %u", xclip.min, xclip.max));
		pair(ClipY, format(L"%u - %u", yclip.min, yclip.max));
		std::wstring scale = format(L"vertical x%.3f", 1024.0 / std::max(1u, (unsigned)scaler.vscalefactor));
		if (scaler.hscale)
			scale += L", " + tr(HalfWidth);
		pair(Scaler, scale + L"  (" + hex(snapshot.scalerCtl, 5) + L")");
		pair(AlphaThreshold, std::to_wstring(wctrl.fb_alpha_threshold));
		pair(KValue, std::to_wstring(wctrl.fb_kval));

		heading(VideoSection);
		pair(VideoMode, spg.isNTSC() ? L"NTSC" : spg.isPAL() ? L"PAL" : spg.isVGA() ? L"VGA" : L"?");
		pair(Interlace, onOff(spg.interlace));
		pair(CurrentField, status.fieldnum ? tr(Field2) : tr(Field1));
		pair(PixelDoubling, onOff(vo.pixel_double));
		pair(StartPosition, format(L"X %u, Y %u / %u", startx.HStart, starty.VStart_field1, starty.VStart_field2));
		VO_BORDER_COL_type border{};
		border.full = snapshot.voBorderCol;
		pair(BorderColor, format(L"#%02X%02X%02X", border._red, border._green, border._blue));
		pair(Blanking, onOff(vo.blank_video));

		heading(ActivitySection);
		pair(FbRenders, rate(0));
		pair(TextureRenders, rate(1));
		pair(DisplayFlips, rate(2));
		pair(CpuWrites, rate(3));
		if (snapshot.renders == 0)
		{
			pair(DisplayedBuffer, tr(NotRendered));
		}
		else
		{
			const u32 displayed = snapshot.fbRSof1 & 0xfffffc;
			const u32 displayed2 = snapshot.fbRSof2 & 0xfffffc;
			auto shows = [&](u32 addr) { return addr != 0 && (displayed == addr || displayed2 == addr); };
			pair(DisplayedBuffer, shows(snapshot.lastRenderAddr) ? tr(MatchesRender)
					: shows(snapshot.previousRenderAddr) ? tr(PreviousRender) : tr(DiffersRender));
			std::wstring renders = hex(snapshot.lastRenderAddr);
			if (snapshot.previousRenderAddr != 0)
				renders += L"  /  " + hex(snapshot.previousRenderAddr);
			pair(LastRender, renders);
		}
		pair(FbEmulation, snapshot.emulateFramebuffer ? tr(EmulationFull) : tr(EmulationFast));
		text(tr(Note));
	}

	// Measure and draw the same layout.
	int layout(HDC dc, bool draw)
	{
		const int padding = px(14), right = std::max(padding + 1, width - padding);
		int y = padding;
		HGDIOBJ oldFont = GetCurrentObject(dc, OBJ_FONT);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));

		SelectObject(dc, font);
		int labelWidth = 0;
		for (const Row& row : rows)
			if (row.type == RowType::Pair)
			{
				SIZE size;
				GetTextExtentPoint32W(dc, row.label.c_str(), (int)row.label.size(), &size);
				labelWidth = std::max(labelWidth, (int)size.cx);
			}
		labelWidth = std::min(labelWidth + px(16), (right - padding) / 2);

		auto block = [&](const std::wstring& value, int left, int top, bool bold) {
			SelectObject(dc, bold ? boldFont : font);
			RECT measure{ left, 0, right, 0 };
			DrawTextW(dc, value.c_str(), -1, &measure, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
			if (draw)
			{
				RECT line{ left, top - scroll, right, top + measure.bottom - scroll };
				DrawTextW(dc, value.c_str(), -1, &line, DT_WORDBREAK | DT_NOPREFIX);
			}
			return (int)measure.bottom;
		};

		for (const Row& row : rows)
		{
			switch (row.type)
			{
			case RowType::Heading:
			{
				y += px(12);
				const int h = block(row.label, padding, y, true);
				if (draw)
				{
					RECT line{ padding, y + h + px(2) - scroll, right, y + h + px(3) - scroll };
					FillRect(dc, &line, GetSysColorBrush(COLOR_BTNSHADOW));
				}
				y += h + px(8);
				break;
			}
			case RowType::Text:
				y += block(row.label, padding, y, false) + px(6);
				break;
			case RowType::Pair:
			{
				SelectObject(dc, font);
				if (draw)
				{
					SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
					RECT label{ padding, y - scroll, padding + labelWidth - px(8), y + px(40) - scroll };
					DrawTextW(dc, row.label.c_str(), -1, &label, DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
					SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
				}
				const int h = block(row.value, padding + labelWidth, y, false);
				y += std::max(h, px(18)) + px(4);
				break;
			}
			case RowType::Image:
			{
				const int boxWidth = std::min(right - padding, px(480));
				const int boxHeight = boxWidth * 3 / 4;
				if (draw)
					drawImage(dc, padding, y - scroll, boxWidth, boxHeight);
				y += boxHeight + px(6);
				break;
			}
			}
		}
		SelectObject(dc, oldFont);
		return y + padding;
	}

	void drawImage(HDC dc, int x, int y, int w, int h)
	{
		RECT box{ x, y, x + w, y + h };
		if (snapshot.image.empty() || snapshot.imageWidth <= 0 || snapshot.imageHeight <= 0)
		{
			FillRect(dc, &box, GetSysColorBrush(COLOR_BTNFACE));
			SelectObject(dc, font);
			SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
			DrawTextW(dc, tr(NoImage).c_str(), -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
			SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
		}
		else
		{
			BITMAPINFO info{};
			info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			info.bmiHeader.biWidth = snapshot.imageWidth;
			info.bmiHeader.biHeight = -snapshot.imageHeight;	// top-down
			info.bmiHeader.biPlanes = 1;
			info.bmiHeader.biBitCount = 32;
			info.bmiHeader.biCompression = BI_RGB;
			SetStretchBltMode(dc, HALFTONE);
			SetBrushOrgEx(dc, 0, 0, nullptr);
			StretchDIBits(dc, x, y, w, h, 0, 0, snapshot.imageWidth, snapshot.imageHeight,
					snapshot.image.data(), &info, DIB_RGB_COLORS, SRCCOPY);
		}
		FrameRect(dc, &box, GetSysColorBrush(COLOR_BTNSHADOW));
	}

	void updateScroll()
	{
		HDC dc = GetDC(window);
		SCROLLINFO info{ sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL };
		info.nMax = layout(dc, false) - 1;
		info.nPage = std::max(1, height);
		info.nPos = scroll;
		ReleaseDC(window, dc);
		SetScrollInfo(window, SB_VERT, &info, TRUE);
		scroll = GetScrollPos(window, SB_VERT);
	}

	void scrollTo(int position)
	{
		SetScrollPos(window, SB_VERT, position, TRUE);
		scroll = GetScrollPos(window, SB_VERT);
		InvalidateRect(window, nullptr, FALSE);
	}

	void paint()
	{
		PAINTSTRUCT paint;
		HDC target = BeginPaint(window, &paint);
		if (width > 0 && height > 0)
		{
			HDC dc = CreateCompatibleDC(target);
			HBITMAP bitmap = CreateCompatibleBitmap(target, width, height);
			HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
			RECT client{ 0, 0, width, height };
			FillRect(dc, &client, GetSysColorBrush(COLOR_WINDOW));
			layout(dc, true);
			BitBlt(target, 0, 0, width, height, dc, 0, 0, SRCCOPY);
			SelectObject(dc, oldBitmap);
			DeleteObject(bitmap);
			DeleteDC(dc);
		}
		EndPaint(window, &paint);
	}
};

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	View *view = (View *)GetWindowLongPtrW(window, GWLP_USERDATA);
	if (message == WM_NCCREATE)
	{
		view = (View *)((CREATESTRUCTW *)lParam)->lpCreateParams;
		view->window = window;
		SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)view);
	}
	if (view == nullptr)
		return DefWindowProcW(window, message, wParam, lParam);
	switch (message)
	{
	case WM_CREATE:
	{
		using GetDpi = UINT(WINAPI *)(HWND);
		auto getDpi = (GetDpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
		if (getDpi)
			view->dpi = getDpi(window);
		view->setFont();
		view->refresh();
		SetTimer(window, 1, 100, nullptr);
		return 0;
	}
	case WM_TIMER:
		if (!IsIconic(window))
			view->refresh();
		return 0;
	case WM_SIZE:
	{
		RECT client;
		GetClientRect(window, &client);
		view->width = client.right;
		view->height = client.bottom;
		view->updateScroll();
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	}
	case WM_DPICHANGED:
	{
		view->dpi = HIWORD(wParam);
		view->setFont();
		const RECT& bounds = *(RECT *)lParam;
		SetWindowPos(window, nullptr, bounds.left, bounds.top, bounds.right - bounds.left,
				bounds.bottom - bounds.top, SWP_NOZORDER | SWP_NOACTIVATE);
		view->updateScroll();
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	}
	case WM_GETMINMAXINFO:
		((MINMAXINFO *)lParam)->ptMinTrackSize = { view->px(380), view->px(260) };
		return 0;
	case WM_VSCROLL:
	{
		SCROLLINFO info{ sizeof(info), SIF_ALL };
		GetScrollInfo(window, SB_VERT, &info);
		int position = info.nPos;
		switch (LOWORD(wParam))
		{
		case SB_LINEUP: position -= view->px(32); break;
		case SB_LINEDOWN: position += view->px(32); break;
		case SB_PAGEUP: position -= info.nPage; break;
		case SB_PAGEDOWN: position += info.nPage; break;
		case SB_THUMBTRACK: position = info.nTrackPos; break;
		case SB_TOP: position = 0; break;
		case SB_BOTTOM: position = info.nMax; break;
		}
		view->scrollTo(position);
		return 0;
	}
	case WM_MOUSEWHEEL:
		view->wheel += GET_WHEEL_DELTA_WPARAM(wParam);
		view->scrollTo(view->scroll - (view->wheel / WHEEL_DELTA) * view->px(80));
		view->wheel %= WHEEL_DELTA;
		return 0;
	case WM_PAINT:
		view->paint();
		return 0;
	case WM_ERASEBKGND:
		return 1;
	case WM_CLOSE:
		closed = true;
		DestroyWindow(window);
		return 0;
	case stopMessage:
		DestroyWindow(window);
		return 0;
	case WM_DESTROY:
		KillTimer(window, 1);
		PostQuitMessage(0); // Only the frame buffer panel thread; keep the game running.
		return 0;
	case WM_NCDESTROY:
		fbWindow = nullptr;
		SetWindowLongPtrW(window, GWLP_USERDATA, 0);
		break;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

void run(Labels labels)
{
	struct Completion
	{
		~Completion() { finished = true; }
	} completion;
	WNDCLASSW wc{};
	wc.lpfnWndProc = windowProc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wc.lpszClassName = windowClass;
	if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
	{
		ERROR_LOG(COMMON, "Cannot register frame buffer window: %lu", GetLastError());
		closed = true;
		return;
	}
	View view;
	view.labels = std::move(labels);
	HWND window = CreateWindowExW(WS_EX_APPWINDOW, windowClass, view.labels[Title].c_str(),
			WS_OVERLAPPEDWINDOW | WS_VSCROLL, CW_USEDEFAULT, CW_USEDEFAULT, 560, 820,
			nullptr, nullptr, wc.hInstance, &view);
	fbWindow = window;
	if (window)
	{
		if (!stopping)
			ShowWindow(window, SW_SHOWNOACTIVATE);
		else
			PostMessageW(window, stopMessage, 0, 0);
		MSG message;
		while (GetMessageW(&message, nullptr, 0, 0) > 0)
		{
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	else
	{
		ERROR_LOG(COMMON, "Cannot create frame buffer window: %lu", GetLastError());
		closed = true;
	}
	if (view.font)
		DeleteObject(view.font);
	if (view.boldFont)
		DeleteObject(view.boldFont);
	UnregisterClassW(windowClass, wc.hInstance);
}

struct Worker
{
	std::thread thread;
	~Worker() { term(); }
} worker;
}

bool update(bool enabled)
{
	const bool userClosed = closed.exchange(false);
	framebufferState::setEnabled(enabled && !userClosed);
	if (!enabled || userClosed)
	{
		stopping = true;
		if (HWND window = fbWindow.load())
			PostMessageW(window, stopMessage, 0, 0);
		if (worker.thread.joinable() && finished)
			worker.thread.join();
		return !userClosed;
	}
	// DestroyWindow can send focus messages synchronously to the game thread.
	// Keep processing SDL events until the native worker has actually exited.
	if (worker.thread.joinable() && finished)
		worker.thread.join();
	if (!worker.thread.joinable())
	{
		stopping = false;
		finished = false;
		Labels labels;
		for (int i = 0; i < TextCount; i++)
			labels[i] = nowide::widen(i18n::T(englishText[i]));
		labels[Title] = L"Flycast - " + labels[Title];
		worker.thread = std::thread(run, std::move(labels));
	}
	return true;
}

void term()
{
	framebufferState::setEnabled(false);
	stopping = true;
	if (HWND window = fbWindow.load())
		PostMessageW(window, stopMessage, 0, 0);
	if (worker.thread.joinable())
	{
		// During application shutdown, service cross-thread SendMessage calls
		// without consuming SDL's queued messages while waiting for destruction.
		while (!finished)
		{
			MSG message;
			PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
			MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_SENDMESSAGE);
		}
		worker.thread.join();
	}
}

bool hasFocus()
{
	HWND window = fbWindow.load();
	return window != nullptr && GetForegroundWindow() == window;
}
}
