#include "framebuffer_state.h"
#include "Renderer_if.h"
#include "pvr_regs.h"
#include "cfg/option.h"
#include "rend/TexCache.h"
#include <algorithm>
#include <atomic>
#include <mutex>

namespace framebufferState
{
namespace
{
// Decode the displayed frame a few times per second: it reads VRAM on the
// emulation thread, so keep the cost bounded.
constexpr u64 imageInterval = 6;
constexpr int maxImagePixels = 2048 * 2048;

std::atomic<bool> capturing{};
std::mutex mutex;
Snapshot shared;	// protected by mutex

// Emulation thread only
struct Counters
{
	u64 vblanks = 0, renders = 0, textureRenders = 0, displayFlips = 0, directWrites = 0;
	u32 lastRenderAddr = 0, previousRenderAddr = 0;
	u32 lastDisplayAddr = 0;
} counters;
PixelBuffer<u32> pixels;
}

void decodeDisplaySize(u32 fbRCtrl, u32 fbRSize, u32 fbRSof1, u32 fbRSof2, u32 spgControl,
		int& width, int& height)
{
	FB_R_CTRL_type ctrl{};
	ctrl.full = fbRCtrl;
	FB_R_SIZE_type size{};
	size.full = fbRSize;
	SPG_CONTROL_type spg{};
	spg.full = spgControl;
	width = (size.fb_x_size + 1) * 2;	// 16-bit words
	height = size.fb_y_size + 1;
	int modulus = (size.fb_modulus - 1) * 2;
	int bpp = 2;
	switch (ctrl.fb_depth)
	{
	case fbde_888:
		bpp = 3;
		width = width * 2 / 3;
		modulus = modulus * 2 / 3;
		break;
	case fbde_C888:
		bpp = 4;
		width /= 2;
		modulus /= 2;
		break;
	default:
		break;
	}
	if (spg.interlace)
	{
		if (width == modulus && fbRSof2 == fbRSof1 + (u32)(width * bpp))
			height *= 2;
	}
	else if (ctrl.vclk_div == 0)
	{
		height = std::min(height, 240);
	}
}

void setEnabled(bool enabled)
{
	if (capturing.exchange(enabled) == enabled)
		return;
	if (!enabled)
	{
		// Release the image memory; counters restart on the next opening.
		const std::lock_guard<std::mutex> lock(mutex);
		shared = Snapshot{};
	}
}

void onRender(u32 fbWSof1)
{
	if (!capturing)
		return;
	if (fbWSof1 & 0x1000000)
		counters.textureRenders++;
	else
	{
		counters.renders++;
		const u32 addr = fbWSof1 & 0x00fffffc;
		if (addr != counters.lastRenderAddr)
		{
			counters.previousRenderAddr = counters.lastRenderAddr;
			counters.lastRenderAddr = addr;
		}
	}
}

void vblank(bool directWrite)
{
	if (!capturing)
	{
		if (counters.vblanks != 0)
		{
			counters = Counters{};
			pixels.deinit();
		}
		return;
	}
	counters.vblanks++;
	// A flip is a change of the displayed buffer between two vblanks.
	const u32 displayAddr = FB_R_SOF1 & 0x00fffffc;
	if (counters.vblanks > 1 && displayAddr != counters.lastDisplayAddr)
		counters.displayFlips++;
	counters.lastDisplayAddr = displayAddr;
	if (directWrite)
		counters.directWrites++;

	Snapshot snapshot;
	snapshot.valid = true;
	snapshot.vblanks = counters.vblanks;
	snapshot.fbRCtrl = FB_R_CTRL.full;
	snapshot.fbRSize = FB_R_SIZE.full;
	snapshot.fbRSof1 = FB_R_SOF1;
	snapshot.fbRSof2 = FB_R_SOF2;
	snapshot.fbWCtrl = FB_W_CTRL.full;
	snapshot.fbWLinestride = FB_W_LINESTRIDE.full;
	snapshot.fbWSof1 = FB_W_SOF1;
	snapshot.fbWSof2 = FB_W_SOF2;
	snapshot.fbXClip = FB_X_CLIP.full;
	snapshot.fbYClip = FB_Y_CLIP.full;
	snapshot.spgControl = SPG_CONTROL.full;
	snapshot.spgStatus = SPG_STATUS.full;
	snapshot.voControl = VO_CONTROL.full;
	snapshot.voStartX = VO_STARTX.full;
	snapshot.voStartY = VO_STARTY.full;
	snapshot.voBorderCol = VO_BORDER_COL.full;
	snapshot.scalerCtl = SCALER_CTL.full;
	snapshot.lastRenderAddr = counters.lastRenderAddr;
	snapshot.previousRenderAddr = counters.previousRenderAddr;
	snapshot.emulateFramebuffer = config::EmulateFramebuffer;
	snapshot.renders = counters.renders;
	snapshot.textureRenders = counters.textureRenders;
	snapshot.displayFlips = counters.displayFlips;
	snapshot.directWrites = counters.directWrites;
	decodeDisplaySize(snapshot.fbRCtrl, snapshot.fbRSize, snapshot.fbRSof1, snapshot.fbRSof2,
			snapshot.spgControl, snapshot.displayWidth, snapshot.displayHeight);

	const bool decodeImage = counters.vblanks % imageInterval == 1;
	bool hasImage = false;
	if (decodeImage && FB_R_CTRL.fb_enable
			&& snapshot.displayWidth > 0 && snapshot.displayHeight > 0
			&& snapshot.displayWidth * snapshot.displayHeight <= maxImagePixels)
	{
		FramebufferInfo info;
		info.update();
		int width, height;
		ReadFramebuffer<BGRAPacker>(info, pixels, width, height);
		snapshot.imageWidth = width;
		snapshot.imageHeight = height;
		snapshot.imageVblank = counters.vblanks;
		snapshot.image.assign(pixels.data(), pixels.data() + (size_t)width * height);
		hasImage = true;
	}

	const std::lock_guard<std::mutex> lock(mutex);
	if (!hasImage)
	{
		if (decodeImage)
		{
			// Display disabled: drop the stale picture.
			snapshot.imageVblank = counters.vblanks;
		}
		else
		{
			snapshot.imageWidth = shared.imageWidth;
			snapshot.imageHeight = shared.imageHeight;
			snapshot.imageVblank = shared.imageVblank;
			snapshot.image.swap(shared.image);
		}
	}
	shared = std::move(snapshot);
}

void get(Snapshot& snapshot)
{
	const std::lock_guard<std::mutex> lock(mutex);
	std::vector<u32> image;
	const bool newImage = shared.imageVblank != snapshot.imageVblank || !shared.valid;
	if (!newImage)
		image.swap(snapshot.image);
	const u64 imageVblank = snapshot.imageVblank;
	const int imageWidth = snapshot.imageWidth, imageHeight = snapshot.imageHeight;
	// Copy everything but the image, then the image only when it changed.
	std::vector<u32> sharedImage;
	sharedImage.swap(shared.image);
	snapshot = shared;
	shared.image.swap(sharedImage);
	if (newImage)
		snapshot.image = shared.image;
	else
	{
		snapshot.image.swap(image);
		snapshot.imageVblank = imageVblank;
		snapshot.imageWidth = imageWidth;
		snapshot.imageHeight = imageHeight;
	}
}
}
