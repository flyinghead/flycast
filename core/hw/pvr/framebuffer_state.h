#pragma once
#include "types.h"
#include <vector>

// Snapshot of the PowerVR2 frame buffer registers and the displayed frame,
// captured on the emulation thread at vblank for the frame buffer panel.
namespace framebufferState
{
struct Snapshot
{
	bool valid = false;
	u64 vblanks = 0;
	// Raw register values
	u32 fbRCtrl = 0, fbRSize = 0, fbRSof1 = 0, fbRSof2 = 0;
	u32 fbWCtrl = 0, fbWLinestride = 0, fbWSof1 = 0, fbWSof2 = 0;
	u32 fbXClip = 0, fbYClip = 0;
	u32 spgControl = 0, spgStatus = 0;
	u32 voControl = 0, voStartX = 0, voStartY = 0, voBorderCol = 0, scalerCtl = 0;
	// Last two distinct frame buffer addresses rendered to (render-to-texture excluded)
	u32 lastRenderAddr = 0, previousRenderAddr = 0;
	bool emulateFramebuffer = false;
	// Cumulative counters
	u64 renders = 0, textureRenders = 0, displayFlips = 0, directWrites = 0;
	// Decoded size of the displayed frame (pixels)
	int displayWidth = 0, displayHeight = 0;
	// Latest decoded displayed frame, 32-bit BGRA, top-down
	int imageWidth = 0, imageHeight = 0;
	u64 imageVblank = 0;
	std::vector<u32> image;
};

// Any thread. Capture only happens while enabled.
void setEnabled(bool enabled);
// Emulation thread hooks
void vblank(bool directWrite);
void onRender(u32 fbWSof1);
// Any thread. Copies the latest snapshot; the image only when its vblank
// differs from imageVblank already held by the caller.
void get(Snapshot& snapshot);
// Decoded displayed size in pixels, as ReadFramebuffer computes it.
void decodeDisplaySize(u32 fbRCtrl, u32 fbRSize, u32 fbRSof1, u32 fbRSof2, u32 spgControl,
		int& width, int& height);
}
