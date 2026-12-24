/*
 * BeBox emulator - device tests: the game port A/D converter, the S3
 * Vision864's RAMDAC access, graphics engine and cursor, the Cirrus
 * GD5434's cursor, the NE2000, the SCSI CD-ROM's disc changes, the
 * boot ROM's debug output key, the MPC105's memory banks, the threaded
 * mode's choice of one host thread or two, timers destroyed while armed,
 * disk image write errors, the log's settings, frames that only pass
 * on what changed, the floppy controller (short images, the drive the
 * DOR selects, the end of the reset polling), ISA DMA across 64 KB and
 * real timing (the S3's engine, hard disks).
 * Copyright 2026, the BeBox emulator authors. MIT License.
 */
#include "core/board/BootItems.h"
#include "core/board/Scheduler.h"
#include "core/Log.h"
#include "core/board/ThreadGovernor.h"
#include "core/bus/IoSpace.h"
#include "core/bus/Mpc105.h"
#include "core/bus/PciBus.h"
#include "core/bus/PhysBus.h"
#include "core/host/NetworkBackend.h"
#include "core/host/VideoSink.h"
#include "core/isa/Dma8237.h"
#include "core/isa/Fdc82077.h"
#include "core/isa/IdeController.h"
#include "core/isa/JoystickAdc.h"
#include "core/isa/Kbc8042.h"
#include "core/isa/Pic8259.h"
#include "core/isa/Ne2000.h"
#include "core/isa/Rtc146818.h"
#include "core/isa/Uart16550.h"
#include "core/host/SerialBackend.h"

#include <deque>
#include "core/pci/Ncr53c810.h"
#include "core/pci/ScsiDevice.h"
#include "core/storage/CdImage.h"
#include "core/storage/DiskImage.h"
#include "core/storage/DiskTiming.h"
#include "core/video/CirrusGd5434.h"
#include "core/video/S3Vision864.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace bebox;

namespace {

int sFailures = 0;

void
Check(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok" : "FAILED", what);
	if (!ok)
		sFailures++;
}


// The BeOS a2d driver's sequence: select the multiplexer input, write the
// MAX186 control byte, wait for done, read the 12-bit result.
u16
ReadAxis(Scheduler& scheduler, u64& now, JoystickAdc& adc, u8 control,
	int mux)
{
	adc.IoWrite(0x36e, (u32)mux << 8, 2);
	adc.IoWrite8(0x360, control);
	now += 1000000;
	scheduler.SetNow(now);
	scheduler.RunDue(now);
	if ((adc.IoRead(0x360, 2) & 0x800) == 0)
		return 0xffff;
	return (u16)(adc.IoRead(0x362, 2) & 0xfff);
}


void
TestGamePorts()
{
	Scheduler scheduler;
	u64 now = 0;
	JoystickAdc adc(scheduler, 264000000, 5);
	adc.SetStick(0, 100, 200, true, false);
	adc.SetStick(1, 300, 400, false, true);
	adc.SetStick(2, 500, 600, false, false);
	adc.SetStick(3, 700, 800, true, true);
	Check(ReadAxis(scheduler, now, adc, 0x2c, 0) == 100, "stick 1 X");
	Check(ReadAxis(scheduler, now, adc, 0x2c, 1) == 200, "stick 1 Y");
	Check(ReadAxis(scheduler, now, adc, 0x2c, 2) == 300, "stick 2 X");
	Check(ReadAxis(scheduler, now, adc, 0x2c, 3) == 400, "stick 2 Y");
	Check(ReadAxis(scheduler, now, adc, 0x6c, 0) == 500, "stick 3 X");
	Check(ReadAxis(scheduler, now, adc, 0x6c, 3) == 800, "stick 4 Y");
	Check(ReadAxis(scheduler, now, adc, 0x3c, 0) == 0xfff,
		"channel 6: I/O card revision 5");
	// active low: stick 1 button 1 (01h), stick 2 button 2 (04h), stick 4
	// both (20h, 40h)
	Check(adc.IoRead8(0x397) == (0xff & ~0x01 & ~0x04 & ~0x20 & ~0x40),
		"buttons");
}


class S3Test {
public:
	S3Test()
		:
		fCard(fBus, fIo, fScheduler, 264000000, 2 << 20)
	{
		Crtc(0x38, 0x48);
		Crtc(0x39, 0xa5);
		Crtc(0x40, 0x01);		// enhanced registers
		Crtc(0x50, 0x40);		// engine: 640 pixels, 8 bpp
	}

	void Crtc(u8 index, u8 value)
	{
		fIo.Write(0x3d4, index, 1);
		fIo.Write(0x3d5, value, 1);
	}

	void Write16(u32 port, u16 value) { fIo.Write(port, value, 2); }
	u8 Pixel(int x, int y) { return fCard.Vram()[y * 640 + x]; }

	Scheduler	fScheduler;
	PhysBus		fBus;
	IoSpace		fIo;
	S3Vision864	fCard;
};



void
TestPciNoOptionRom()
{
	S3Test t;
	t.fCard.ConfigWrite(0x30, 0xfffffffe, 4);	// size the expansion ROM
	Check(t.fCard.ConfigRead(0x30, 4, 0) == 0,
		"PCI: no expansion ROM, its base register reads 0");
	t.fCard.ConfigWrite(0x30, 0x00800130, 4);
	Check(t.fCard.ConfigRead(0x30, 4, 0) == 0,
		"PCI: expansion ROM base ignores writes");
}

void
TestS3Dac()
{
	S3Test t;
	for (int i = 0; i < 4; i++)
		t.fIo.Read(0x3c6, 1);
	t.fIo.Write(0x3c6, 0x56, 1);		// command register: 32 bpp, 8-bit
	for (int i = 0; i < 4; i++)
		t.fIo.Read(0x3c6, 1);
	u8 command = (u8)t.fIo.Read(0x3c6, 1);
	u8 vendor = (u8)t.fIo.Read(0x3c6, 1);
	u8 device = (u8)t.fIo.Read(0x3c6, 1);
	Check(command == 0x56, "21C498 command register after four reads");
	Check(vendor == 0x84 && device == 0x98, "21C498 identification");
	Check(t.fIo.Read(0x3c6, 1) == 0xff, "pixel mask afterwards");
}


void
TestS3Engine()
{
	S3Test t;
	// rectangle fill 10x4 at (20, 30); the color written as one byte, as
	// BeOS does in 8 bpp
	t.Write16(0x86e8, 20);
	t.Write16(0x82e8, 30);
	t.Write16(0x96e8, 9);
	t.Write16(0xbee8, 0x0000 | 3);
	t.fIo.Write(0xa6e8, 0x5a, 1);
	t.Write16(0xbae8, 0x27);
	t.Write16(0x9ae8, 0x40b3);
	Check(t.Pixel(20, 30) == 0x5a && t.Pixel(29, 33) == 0x5a,
		"rectangle fill");
	Check(t.Pixel(19, 30) == 0 && t.Pixel(30, 30) == 0
		&& t.Pixel(20, 34) == 0, "rectangle fill bounds");

	// BitBLT the rectangle to (100, 50)
	t.Write16(0x86e8, 20);
	t.Write16(0x82e8, 30);
	t.Write16(0x8ee8, 100);
	t.Write16(0x8ae8, 50);
	t.Write16(0x96e8, 9);
	t.Write16(0xbee8, 0x0000 | 3);
	t.Write16(0xbae8, 0x67);
	t.Write16(0x9ae8, 0xc0b3);
	Check(t.Pixel(100, 50) == 0x5a && t.Pixel(109, 53) == 0x5a
		&& t.Pixel(110, 53) == 0, "BitBLT");

	// scissors clip a fill
	t.Write16(0xbee8, 0x1000 | 0);			// top
	t.Write16(0xbee8, 0x2000 | 0);			// left
	t.Write16(0xbee8, 0x3000 | 479);		// bottom
	t.Write16(0xbee8, 0x4000 | 204);		// right
	t.Write16(0x86e8, 200);
	t.Write16(0x82e8, 10);
	t.Write16(0x96e8, 9);
	t.Write16(0xbee8, 0x0000);
	t.fIo.Write(0xa6e8, 0x33, 1);
	t.Write16(0xbae8, 0x27);
	t.Write16(0x9ae8, 0x40b3);
	Check(t.Pixel(204, 10) == 0x33 && t.Pixel(205, 10) == 0,
		"scissors");

	// horizontal Bresenham line of 5 pixels from (300, 100)
	t.Write16(0xbee8, 0x4000 | 639);
	t.Write16(0x86e8, 300);
	t.Write16(0x82e8, 100);
	t.Write16(0x96e8, 4);
	t.Write16(0x8ae8, 0);					// axial step
	t.Write16(0x8ee8, (u16)-8);				// diagonal step
	t.Write16(0x92e8, (u16)-5);				// error term
	t.fIo.Write(0xa6e8, 0x77, 1);
	t.Write16(0x9ae8, 0x2033 | 0x0400);
	Check(t.Pixel(300, 100) == 0x77 && t.Pixel(304, 100) == 0x77
		&& t.Pixel(305, 100) == 0 && t.Pixel(302, 99) == 0, "line");

	// monochrome image transfer: 16x1 with CPU data selecting the mix
	t.Write16(0x86e8, 400);
	t.Write16(0x82e8, 200);
	t.Write16(0x96e8, 15);
	t.Write16(0xbee8, 0x0000);
	t.Write16(0xbee8, 0xa000 | 0x080);		// mix select: CPU data
	t.fIo.Write(0xa6e8, 0x11, 1);
	t.fIo.Write(0xa2e8, 0x22, 1);
	t.Write16(0xbae8, 0x27);
	t.Write16(0xb6e8, 0x07);
	t.Write16(0x9ae8, 0x4000 | 0x1000 | 0x0200 | 0x01b3);	// 16-bit bus
	t.Write16(0xe2e8, 0x0ff0);				// low byte first: f0 0f
	Check(t.Pixel(400, 200) == 0x11 && t.Pixel(403, 200) == 0x11
		&& t.Pixel(404, 200) == 0x22 && t.Pixel(411, 200) == 0x22
		&& t.Pixel(412, 200) == 0x11, "monochrome transfer");
}

// Real timing: the drawing is there at once, and the engine's status shows
// it busy for as long as the chip would draw.
void
TestS3RealTiming()
{
	auto fill = [](S3Test& t, int height) {
		t.Write16(0x86e8, 0);
		t.Write16(0x82e8, 0);
		t.Write16(0x96e8, 99);
		t.Write16(0xbee8, 0x0000 | (height - 1));
		t.fIo.Write(0xa6e8, 0x5a, 1);
		t.Write16(0xbae8, 0x27);
		t.Write16(0x9ae8, 0x40b3);
	};
	auto busy = [](S3Test& t) {
		return (t.fIo.Read(0x9ae8, 2) & 0x0200) != 0;
	};
	S3Test plain;
	fill(plain, 100);
	Check(!busy(plain), "S3: idle at once without real timing");

	S3Test t;
	t.fCard.SetRealTiming(true);
	fill(t, 100);
	Check(t.Pixel(99, 99) == 0x5a, "S3 real timing: drawn at once");
	Check(busy(t), "S3 real timing: busy after a fill");
	t.fScheduler.SetNow(264);
	Check(busy(t), "S3 real timing: still busy after 1 us");
	t.fScheduler.SetNow(2640000);
	Check(!busy(t), "S3 real timing: idle after 10 ms");
}


void
TestDiskTiming()
{
	const u64 kSecond = 264000000;
	const u64 kTotal = 2000000;
	DiskTiming off;
	Check(!off.IsEnabled() && off.Transfer(0, 1000, 8, false, kTotal) == 0,
		"disk timing: none until enabled");

	DiskTiming disk;
	disk.Enable(kSecond);
	u64 now = disk.Transfer(0, 0, 128, false, kTotal);
	u64 next = disk.Transfer(now, 128, 128, false, kTotal);
	u64 far = disk.Transfer(now + next, 1500000, 8, false, kTotal);
	Check(far > kSecond / 100 && far < kSecond / 25,
		"disk timing: a long seek takes 10 to 40 ms");

	// 4 MB in a row
	DiskTiming stream;
	stream.Enable(kSecond);
	now = 0;
	for (u64 lba = 0; lba < 8192; lba += 128)
		now += stream.Transfer(now, lba, 128, false, kTotal);
	double rate = 8192 * 512 / (now / (double)kSecond) / 1e6;
	Check(rate > 3 && rate < 4.7, "disk timing: 3 to 4.7 MB/s in a row");
}


class FrameCapture : public VideoSink {
public:
	virtual void FrameReady(const u32* pixels, int width, int height,
		int stride, int top, int bottom)
	{
		fPixels.assign(pixels, pixels + (size_t)stride * height);
		fWidth = width;
		fStride = stride;
		fTop = top;
		fBottom = bottom;
		fCalls++;
	}

	u32 Pixel(int x, int y) const
	{
		return x < fWidth ? fPixels[(size_t)y * fStride + x] : 0xdeadbeef;
	}

	std::vector<u32> fPixels;
	int fWidth = 0;
	int fStride = 0;
	int fTop = 0;
	int fBottom = 0;
	int fCalls = 0;
};


void
TestS3Cursor()
{
	S3Test t;
	t.Crtc(0x45, 0x01);			// cursor on
	t.Crtc(0x46, 0x03);			// x = 840
	t.Crtc(0x47, 0x48);
	t.Crtc(0x48, 0x01);			// y = 263
	t.Crtc(0x49, 0x07);
	int x, y;
	Check(t.fCard.HardwareCursor(x, y) && x == 840 && y == 263,
		"cursor position in 8 bpp: pixels");
	// 32 bpp through the 21C498 (CR67 pixel mode 7): BeOS's drivers write
	// twice the pointer's x
	t.Crtc(0x67, 0x70);
	Check(t.fCard.HardwareCursor(x, y) && x == 420 && y == 263,
		"cursor position in 32 bpp: half pixels");

	// The pattern columns are half pixels too (BeOS doubles every pixel of
	// its cursor in 32 bpp): two inverting columns cover one pixel.
	S3Test r;
	FrameCapture frame;
	r.fCard.SetVideoSink(&frame);
	r.Crtc(0x3a, 0x10);				// enhanced mode
	r.Crtc(0x01, 79);				// 640 / 8 - 1
	r.Crtc(0x12, 479 & 0xff);
	r.Crtc(0x07, 0x02);
	r.Crtc(0x13, 80);
	r.fIo.Read(0x3da, 1);
	r.fIo.Write(0x3c0, 0x20, 1);		// display on
	r.Crtc(0x4c, 0x01);				// pattern at 256 KB
	r.Crtc(0x4d, 0x00);
	// row 0, columns 0 and 1: A and B set (invert)
	r.fCard.Vram()[0x40000] = 0xc0;
	r.fCard.Vram()[0x40002] = 0xc0;
	r.Crtc(0x45, 0x01);
	r.Crtc(0x46, 0x00);				// x = 40 (cursor units)
	r.Crtc(0x47, 40);
	r.Crtc(0x48, 0x00);
	r.Crtc(0x49, 10);
	r.fCard.RenderFrame();
	Check(frame.Pixel(40, 10) == 0xffffff && frame.Pixel(41, 10) == 0xffffff
		&& frame.Pixel(42, 10) == 0, "cursor pattern in 8 bpp: pixels");
	r.Crtc(0x67, 0x70);				// 32 bpp pixel mode: 2 units a pixel
	r.fCard.RenderFrame();
	Check(frame.Pixel(20, 10) == 0xffffff && frame.Pixel(21, 10) == 0
		&& frame.Pixel(19, 10) == 0, "cursor pattern in 32 bpp: half pixels");
}


// Interlaced modes: the CRTC counts the lines of one field, the memory
// holds the whole frame (NetBSD's X picks 1024x768 interlaced when the
// pixel clock limits rule out the progressive modes).
void
TestInterlace()
{
	S3Test t;
	FrameCapture frame;
	t.fCard.SetVideoSink(&frame);
	t.Crtc(0x3a, 0x10);				// enhanced mode, 8 bpp
	t.Crtc(0x01, 79);				// 640 / 8 - 1
	t.Crtc(0x12, 239);				// 240 lines a field
	t.Crtc(0x07, 0x00);
	t.Crtc(0x13, 80);
	t.fIo.Read(0x3da, 1);
	t.fIo.Write(0x3c0, 0x20, 1);
	t.fCard.RenderFrame();
	Check(t.fCard.CurrentMode().height == 240, "S3: progressive, 240 lines");
	t.Crtc(0x42, 0x20);				// interlaced
	t.fCard.RenderFrame();
	Check(t.fCard.CurrentMode().height == 480
		&& frame.fPixels.size() >= (size_t)frame.fStride * 480,
		"S3: interlaced, 480 lines");

	Scheduler scheduler;
	PhysBus bus;
	IoSpace io;
	CirrusGd5434 card(bus, io, scheduler, 264000000, 2 << 20);
	card.SetVideoSink(&frame);
	auto crtc = [&](u8 index, u8 value) {
		io.Write(0x3d4, index, 1);
		io.Write(0x3d5, value, 1);
	};
	crtc(0x01, 79);
	crtc(0x12, 239);
	crtc(0x07, 0x00);
	crtc(0x13, 80);
	io.Read(0x3da, 1);
	io.Write(0x3c0, 0x20, 1);
	io.Write(0x3c4, 0x06, 1);			// unlock the extensions
	io.Write(0x3c5, 0x12, 1);
	io.Write(0x3c4, 0x07, 1);			// extended 8 bpp
	io.Write(0x3c5, 0x01, 1);
	card.RenderFrame();
	int progressive = card.CurrentMode().height;
	crtc(0x1a, 0x01);				// interlaced
	card.RenderFrame();
	Check(card.CurrentMode().height == 2 * progressive,
		"Cirrus: interlaced, twice the lines of a field");
	crtc(0x1a, 0x00);
	crtc(0x17, 0xc7);				// vertical counter: every second line
	card.RenderFrame();
	Check(card.CurrentMode().height == 2 * progressive,
		"Cirrus: CR17 bit 2, the vertical registers count line pairs");
	t.Crtc(0x42, 0x00);
	t.Crtc(0x17, 0xe7);
	t.fCard.RenderFrame();
	Check(t.fCard.CurrentMode().height == 480,
		"S3: CR17 bit 2, the vertical registers count line pairs");
}




// A frame passes on only the lines that changed: none when nothing did, a
// line written, all of them for a palette change, the cursor's lines that
// look different.
void
TestChangedLines()
{
	S3Test t;
	FrameCapture frame;
	t.fCard.SetVideoSink(&frame);
	t.Crtc(0x3a, 0x10);				// enhanced mode, 640x480, 8 bpp
	t.Crtc(0x01, 79);
	t.Crtc(0x12, 479 & 0xff);
	t.Crtc(0x07, 0x02);
	t.Crtc(0x13, 80);
	t.fIo.Read(0x3da, 1);
	t.fIo.Write(0x3c0, 0x20, 1);		// display on
	auto color = [&](u8 index, u8 r, u8 g, u8 b) {
		t.fIo.Write(0x3c8, index, 1);
		t.fIo.Write(0x3c9, r, 1);
		t.fIo.Write(0x3c9, g, 1);
		t.fIo.Write(0x3c9, b, 1);
	};
	color(1, 63, 0, 0);
	t.fCard.RenderFrame();
	Check(frame.fCalls == 1 && frame.fTop == 0 && frame.fBottom == 480,
		"changed lines: the first frame whole");
	t.fCard.RenderFrame();
	Check(frame.fCalls == 1, "changed lines: no frame when nothing changed");
	t.fCard.Vram()[100 * 640 + 5] = 1;
	t.fCard.RenderFrame();
	Check(frame.fCalls == 2 && frame.fTop == 100 && frame.fBottom == 101
		&& frame.Pixel(5, 100) == 0xff0000 && frame.Pixel(6, 100) == 0,
		"changed lines: a line written");
	color(1, 0, 63, 0);
	t.fCard.RenderFrame();
	Check(frame.fCalls == 3 && frame.fTop == 0 && frame.fBottom == 480
		&& frame.Pixel(5, 100) == 0x00ff00, "changed lines: a palette change");
	// the cursor (its pattern past the picture): its first row inverts two
	// pixels, the rest is clear
	t.Crtc(0x4c, 0x02);				// pattern at 512 KB
	t.Crtc(0x4d, 0x00);
	for (int row = 0; row < 64; row++) {
		for (int group = 0; group < 4; group++) {
			// A set (transparent) except row 0's first two pixels: A, B
			t.fCard.Vram()[0x80000 + row * 16 + group * 4] = 0xff;
			t.fCard.Vram()[0x80000 + row * 16 + group * 4 + 1] = 0xff;
		}
	}
	t.fCard.Vram()[0x80002] = 0xc0;
	t.Crtc(0x46, 0x00);				// x = 40
	t.Crtc(0x47, 40);
	t.Crtc(0x48, 0x00);				// y = 10
	t.Crtc(0x49, 10);
	t.Crtc(0x45, 0x01);
	t.fCard.RenderFrame();
	Check(frame.fCalls == 4 && frame.fTop == 10 && frame.fBottom == 11
		&& frame.Pixel(40, 10) == 0xffffff,
		"changed lines: the cursor's line that changed");
	t.Crtc(0x49, 20);				// y = 20
	t.fCard.RenderFrame();
	Check(frame.fCalls == 5 && frame.fTop == 10 && frame.fBottom == 21
		&& frame.Pixel(40, 10) == 0 && frame.Pixel(40, 20) == 0xffffff,
		"changed lines: the cursor moved");
	t.fCard.RenderFrame();
	Check(frame.fCalls == 5, "changed lines: no frame for a cursor at rest");
}


// The cursor patterns are in the last 16 KB of the memory in use: with 4 MB
// installed but DRAM bank switching off (as BeOS's driver sets SR0F), that
// is below 2 MB.
void
TestCirrusCursor()
{
	Scheduler scheduler;
	PhysBus bus;
	IoSpace io;
	CirrusGd5434 card(bus, io, scheduler, 264000000, 4 << 20);
	FrameCapture frame;
	card.SetVideoSink(&frame);
	auto seq = [&](u8 index, u8 value) {
		io.Write(0x3c4, index, 1);
		io.Write(0x3c5, value, 1);
	};
	auto crtc = [&](u8 index, u8 value) {
		io.Write(0x3d4, index, 1);
		io.Write(0x3d5, value, 1);
	};
	// a 640x480 display, all black
	crtc(0x01, 79);
	crtc(0x12, 479 & 0xff);
	crtc(0x07, 0x02);
	crtc(0x13, 80);
	io.Read(0x3da, 1);
	io.Write(0x3c0, 0x20, 1);			// palette address source: display on
	seq(0x06, 0x12);					// unlock the extensions
	seq(0x0f, 0x38);					// 64-bit bus, bank switching off
	seq(0x13, 0x3f);					// 32x32 pattern 63
	seq(0x10 | (4 << 5), 100 >> 3);		// x = 100
	seq(0x11, 50 >> 3);
	seq(0x11 | (2 << 5), 50 >> 3);		// y = 50
	seq(0x12, 0x01);					// cursor on
	// first row of pattern 63 below 2 MB: plane 0 set, plane 1 clear
	// (inverts the screen)
	u32 pattern = (2u << 20) - 16384 + 63 * 256;
	memset(card.Vram() + pattern, 0xff, 4);
	card.RenderFrame();
	Check(frame.Pixel(100, 50) == 0xffffff && frame.Pixel(131, 50) == 0xffffff
		&& frame.Pixel(132, 50) == 0 && frame.Pixel(100, 51) == 0,
		"cursor pattern below 2 MB without bank switching");
	seq(0x0f, 0xb8);					// bank switching: 4 MB in use
	card.RenderFrame();
	Check(frame.Pixel(100, 50) == 0, "cursor pattern below 4 MB with it");
}


// The BeBox clock runs in binary mode (BeOS DR6-PR2 read it so); clocks
// saved in BCD mode by earlier versions become binary.
void
TestRtc()
{
	Scheduler scheduler;
	Rtc146818 rtc(scheduler, 264000000);
	rtc.SetTimeOffset(Rtc146818::UtcSeconds(2026, 10, 11, 12, 34, 20)
		- (s64)time(nullptr));
	auto read = [&](u8 index) {
		rtc.IoWrite8(0x70, index);
		return rtc.IoRead8(0x71);
	};
	Check(read(0x0b) == 0x06, "clock in binary 24 hour mode");
	Check(read(9) == 26 && read(8) == 10 && read(7) == 11 && read(4) == 12
		&& read(2) == 34, "binary date and time");
	// a guest choosing BCD gets BCD
	rtc.IoWrite8(0x70, 0x0b);
	rtc.IoWrite8(0x71, 0x02);
	Check(read(9) == 0x26 && read(8) == 0x10 && read(4) == 0x12,
		"BCD when the guest sets it");
	// saved by an earlier version (BCD mode): binary
	u8 saved[Rtc146818::kRamSize] = {};
	saved[0x0a] = 0x26;
	saved[0x0b] = 0x02;
	rtc.LoadRam(saved);
	Check(read(0x0b) == 0x06 && read(9) == 26, "saved BCD clock becomes "
		"binary");
}


// The boot ROM 1.1d7's PCI table for a kernel that only knows the older
// "pci_table_v2" (BeOS DR6): converted in place at the jump into the kernel.
void
TestBootItems()
{
	PhysBus bus;
	std::vector<u8> ram(8 << 20);
	bus.MapMemory(0, (u32)ram.size(), ram.data(), true);
	u8* m = ram.data();
	const u32 kItem = 0x700000;
	const u32 kData = kItem + 16;
	const u32 kName = kData + 120;
	// the memory test's address pattern: not an entry point yet
	StoreBE32(m + 0x3018, 0x3018);
	Check(BootItems::EntryPoint(bus) == 0, "no entry point during the "
		"memory test");
	StoreBE32(m + 0x3014, 0xfeedbabe);
	StoreBE32(m + 0x3018, 0x36ed0);
	StoreBE32(m + 0x301c, kItem);
	Check(BootItems::EntryPoint(bus) == 0x36ed0, "entry point");
	// one item: the 53C810 with an I/O and a memory BAR
	StoreBE32(m + kItem, 0);
	StoreBE32(m + kItem + 4, kName);
	StoreBE32(m + kItem + 8, 120);
	StoreBE32(m + kItem + 12, kData);
	strcpy((char*)m + kName, "pci_table_v5");
	u8* v5 = m + kData;
	StoreBE16(v5 + 0, 0x1000);			// vendor
	StoreBE16(v5 + 2, 0x0001);			// device
	v5[4] = 0;							// bus
	v5[5] = 12;							// device number
	v5[6] = 0;							// function
	v5[7] = 2;							// revision
	v5[10] = 1;							// class: mass storage
	StoreBE32(v5 + 24, 0xc2002000);		// expansion ROM
	StoreBE32(v5 + 32, 0x800);
	StoreBE32(v5 + 36, 0x81000000);		// BAR 0, processor view
	StoreBE32(v5 + 40, 0xc2002800);
	StoreBE32(v5 + 60, 0x01000000);		// BAR 0, PCI view
	StoreBE32(v5 + 84, 0x100);			// sizes
	StoreBE32(v5 + 88, 0x100);
	v5[108] = 1;						// BAR 0 is I/O space
	v5[114] = 20;						// interrupt line
	v5[115] = 1;						// pin

	// a kernel that knows the newer table: nothing changes
	strcpy((char*)m + 0x20000, "pci_table_v2");
	strcpy((char*)m + 0x20010, "pci_table_v5");
	std::string log;
	Check(!BootItems::AdaptForKernel(bus, log)
		&& strcmp((char*)m + kName, "pci_table_v5") == 0,
		"boot items kept for a kernel that knows pci_table_v5");
	// DR6's kernel
	memset(m + 0x20010, 0, 16);
	Check(BootItems::AdaptForKernel(bus, log), "boot items adapted");
	const u8* v2 = m + kData;
	Check(strcmp((char*)m + kName, "pci_table_v2") == 0
		&& LoadBE32(m + kItem + 8) == 112, "pci_table_v2 item");
	Check(v2[0] == 0 && v2[1] == 12 && v2[2] == 0
		&& LoadBE16(v2 + 4) == 0x1000 && LoadBE16(v2 + 6) == 0x0001
		&& v2[8] == 2 && v2[11] == 1, "v2 record: identification");
	Check(LoadBE32(v2 + 16) == 0xc2002000 && LoadBE32(v2 + 24) == 0x800
		&& LoadBE32(v2 + 28) == 0x81000000 && LoadBE32(v2 + 32) == 0xc2002800
		&& LoadBE32(v2 + 52) == 0x01000000 && LoadBE32(v2 + 76) == 0x100
		&& LoadBE32(v2 + 80) == 0x100 && v2[100] == 1 && v2[106] == 20
		&& v2[107] == 1, "v2 record: resources");
	Check(!BootItems::AdaptForKernel(bus, log), "adapted only once");
}


class FakeNetwork : public NetworkBackend {
public:
	virtual void Send(const u8* frame, size_t length)
	{
		sent.assign(frame, frame + length);
	}

	virtual void Poll() {}

	bool Deliver(const u8* frame, size_t length)
	{
		return fReceiver(frame, length);
	}

	std::vector<u8> sent;
};


void
TestNe2000()
{
	Scheduler scheduler;
	const u8 mac[6] = { 0x00, 0x00, 0xe8, 0x01, 0x02, 0x03 };
	Ne2000 card(scheduler, 264000000, mac);
	FakeNetwork network;
	card.SetBackend(&network);
	bool irq = false;
	card.SetIrqCallback([&irq](bool level) { irq = level; });
	const u32 base = 0x300;
	auto out = [&card](u32 port, u32 value) { card.IoWrite(port, value, 1); };
	auto in = [&card](u32 port) { return card.IoRead(port, 1); };

	// reading the reset port resets; ISR shows RST
	card.IoRead(base + 0x1f, 1);
	Check((in(base + 7) & 0x80) != 0, "reset");

	// station address PROM through byte wide remote DMA
	out(base + 0x0e, 0x48);		// DCR: byte transfers
	out(base + 0x0a, 32);		// RBCR
	out(base + 0x0b, 0);
	out(base + 0x08, 0);		// RSAR
	out(base + 0x09, 0);
	out(base, 0x0a);			// remote read, stop
	u8 prom[32];
	for (int i = 0; i < 32; i++)
		prom[i] = (u8)card.IoRead(base + 0x10, 1);
	bool macOk = true;
	for (int i = 0; i < 6; i++)
		macOk &= prom[i * 2] == mac[i] && prom[i * 2 + 1] == mac[i];
	Check(macOk && prom[28] == 0x57 && prom[30] == 0x57,
		"address PROM (NE2000 signature)");
	Check((in(base + 7) & 0x40) != 0, "remote DMA done");

	// start: ring 46h-80h, broadcasts accepted, interrupts enabled
	out(base + 0x0e, 0x49);		// word transfers
	out(base + 0x01, 0x46);
	out(base + 0x02, 0x80);
	out(base + 0x03, 0x46);
	out(base, 0x61);			// page 1
	for (int i = 0; i < 6; i++)
		out(base + 1 + i, mac[i]);
	out(base + 0x07, 0x47);		// CURR
	out(base, 0x22);			// page 0, start
	out(base + 0x0c, 0x04);		// RCR: broadcast
	out(base + 0x07, 0xff);		// clear ISR
	out(base + 0x0f, 0x03);		// IMR: received, transmitted

	// transmit 64 bytes from page 40h
	u8 frame[64];
	for (int i = 0; i < 64; i++)
		frame[i] = (u8)(i * 3);
	out(base + 0x0a, 64);
	out(base + 0x0b, 0);
	out(base + 0x08, 0x00);
	out(base + 0x09, 0x40);
	out(base, 0x12);			// remote write
	for (int i = 0; i < 64; i += 2)
		card.IoWrite(base + 0x10, frame[i] | (frame[i + 1] << 8), 2);
	out(base + 0x04, 0x40);		// TPSR
	out(base + 0x05, 64);
	out(base + 0x06, 0);
	out(base, 0x26);			// transmit
	Check(network.sent.size() == 64
		&& memcmp(network.sent.data(), frame, 64) == 0, "transmit");
	Check((in(base + 7) & 0x02) != 0 && irq, "transmit interrupt");
	out(base + 0x07, 0xff);
	Check(!irq, "interrupt cleared");

	// a broadcast from the network lands in the ring at CURR
	u8 broadcast[42];
	memset(broadcast, 0xff, 6);
	for (int i = 6; i < 42; i++)
		broadcast[i] = (u8)i;
	Check(network.Deliver(broadcast, sizeof(broadcast)), "receive");
	Check((in(base + 7) & 0x01) != 0 && irq, "receive interrupt");
	out(base + 0x0a, 4 + 60);
	out(base + 0x0b, 0);
	out(base + 0x08, 0x00);
	out(base + 0x09, 0x47);
	out(base, 0x0a);
	u8 received[64];
	for (int i = 0; i < 64; i += 2) {
		u16 word = (u16)card.IoRead(base + 0x10, 2);
		received[i] = (u8)word;
		received[i + 1] = (u8)(word >> 8);
	}
	int length = received[2] | (received[3] << 8);
	Check((received[0] & 1) != 0 && received[1] == 0x48 && length == 64
		&& memcmp(received + 4, broadcast, sizeof(broadcast)) == 0
		&& received[4 + 42] == 0, "receive header and padding");
	out(base, 0x61);
	Check(in(base + 0x07) == 0x48, "CURR advanced");
	out(base, 0x22);

	// a unicast for another station is ignored
	u8 other[60] = { 0x00, 0x00, 0xe8, 0x09, 0x09, 0x09 };
	network.Deliver(other, sizeof(other));
	out(base, 0x61);
	Check(in(base + 0x07) == 0x48, "address filter");
	out(base, 0x22);
}

// One command (CDB bytes) on a SCSI device; returns the status.
u8
RunScsi(ScsiDevice& device, std::initializer_list<u8> cdb,
	std::vector<u8>* dataIn = nullptr)
{
	ScsiCommand command;
	memset(command.cdb, 0, sizeof(command.cdb));
	for (u8 byte : cdb)
		command.cdb[command.cdbLength++] = byte;
	device.Execute(command);
	if (dataIn != nullptr)
		*dataIn = command.dataIn;
	return command.status;
}


// The sense key and code REQUEST SENSE reports, as 0xKKAA.
u32
ScsiSense(ScsiDevice& device)
{
	std::vector<u8> sense;
	if (RunScsi(device, { 0x03, 0, 0, 0, 18, 0 }, &sense) != kScsiStatusGood
		|| sense.size() < 13)
		return 0xffff;
	return (u32)(sense[2] & 0x0f) << 8 | sense[12];
}


// A disc changed while the machine runs: unit attention "medium may have
// changed" once, the guest's eject reported to the front end, and the
// host's eject even of a disc the guest has locked in.
void
TestCdChange()
{
	char path[] = "/tmp/bebox-cd-XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) {
		Check(false, "CD: temporary image");
		return;
	}
	std::vector<u8> sectors(16 * 2048, 0);
	memcpy(&sectors[2048], "DISC", 4);
	bool written = write(fd, sectors.data(), sectors.size())
		== (ssize_t)sectors.size();
	close(fd);
	std::string isoPath = std::string(path) + ".iso";
	rename(path, isoPath.c_str());
	Check(written, "CD: temporary image");
	std::string error;

	Scheduler scheduler;
	const u64 ticksPerSecond = 1000;
	ScsiCd cd(scheduler, ticksPerSecond, "TOSHIBA", "CD-ROM XM-3401TA");
	std::string ejected;
	cd.SetEjectCallback([&ejected](const std::string& image) {
		ejected = image;
	});
	cd.Reset();
	static const std::initializer_list<u8> kTestUnitReady
		= { 0x00, 0, 0, 0, 0, 0 };
	Check(RunScsi(cd, kTestUnitReady) == kScsiStatusCheckCondition
		&& ScsiSense(cd) == 0x23a, "CD: empty drive is not ready");

	cd.Insert(CdImage::Open(isoPath, error));
	Check(RunScsi(cd, kTestUnitReady) == kScsiStatusCheckCondition
		&& ScsiSense(cd) == 0x628, "CD: insert reports a medium change");
	Check(RunScsi(cd, kTestUnitReady) == kScsiStatusGood,
		"CD: then ready");
	std::vector<u8> data;
	Check(RunScsi(cd, { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 }, &data)
			== kScsiStatusGood && data.size() == 2048
			&& memcmp(data.data(), "DISC", 4) == 0,
		"CD: reads the new disc");
	Check(cd.MediumPath() == isoPath, "CD: medium path");

	// locked by the guest: its eject is refused, the host's is not
	RunScsi(cd, { 0x1e, 0, 0, 0, 1, 0 });
	Check(RunScsi(cd, { 0x1b, 0, 0, 0, 2, 0 }) == kScsiStatusCheckCondition
		&& cd.HasMedium() && ejected.empty(),
		"CD: guest eject refused while locked");
	cd.Eject();
	Check(RunScsi(cd, kTestUnitReady) == kScsiStatusCheckCondition
		&& ScsiSense(cd) == 0x628
		&& RunScsi(cd, kTestUnitReady) == kScsiStatusCheckCondition
		&& ScsiSense(cd) == 0x23a, "CD: host eject, then not ready");

	// the guest's eject
	cd.Insert(CdImage::Open(isoPath, error));
	RunScsi(cd, kTestUnitReady);
	RunScsi(cd, { 0x1e, 0, 0, 0, 0, 0 });
	Check(RunScsi(cd, { 0x1b, 0, 0, 0, 2, 0 }) == kScsiStatusGood
		&& !cd.HasMedium() && ejected == isoPath,
		"CD: guest eject reported");

	// a disc in the drive at power on raises no unit attention
	cd.Insert(CdImage::Open(isoPath, error));
	cd.Reset();
	Check(RunScsi(cd, kTestUnitReady) == kScsiStatusGood,
		"CD: no unit attention after reset");

	// a change: the old disc comes out at once, the new one goes in
	// kChangeSeconds later
	cd.Change(CdImage::Open(isoPath, error));
	Check(RunScsi(cd, kTestUnitReady) == kScsiStatusCheckCondition
		&& ScsiSense(cd) == 0x628
		&& RunScsi(cd, kTestUnitReady) == kScsiStatusCheckCondition
		&& ScsiSense(cd) == 0x23a, "CD: change takes the old disc out");
	u64 now = (ScsiCd::kChangeSeconds - 1) * ticksPerSecond;
	scheduler.SetNow(now);
	scheduler.RunDue(now);
	Check(!cd.HasMedium(), "CD: drive empty during the change");
	now = ScsiCd::kChangeSeconds * ticksPerSecond;
	scheduler.SetNow(now);
	scheduler.RunDue(now);
	Check(cd.HasMedium()
		&& RunScsi(cd, kTestUnitReady) == kScsiStatusCheckCondition
		&& ScsiSense(cd) == 0x628
		&& RunScsi(cd, kTestUnitReady) == kScsiStatusGood,
		"CD: then the new disc is in");
	// ejected during a change: stays empty
	cd.Change(CdImage::Open(isoPath, error));
	cd.Change(nullptr);
	now += (ScsiCd::kChangeSeconds + 1) * ticksPerSecond;
	scheduler.SetNow(now);
	scheduler.RunDue(now);
	Check(!cd.HasMedium(), "CD: eject cancels a change");
	// into an empty drive: at once
	cd.Change(CdImage::Open(isoPath, error));
	Check(cd.HasMedium(), "CD: change into an empty drive");
	unlink(isoPath.c_str());
}


// A byte below the FIFO trigger level raises the IRQ only with the
// character timeout, when IIR reports it (NetBSD's com driver sets an
// 8-byte trigger and found IIR "none" on an earlier IRQ, which left no
// edge on the ISA line for the timeout: typed input was lost).
void
TestUartFifoTriggerIrq()
{
	struct OneByte : SerialBackend {
		std::deque<u8> input;
		void Transmit(u8) override {}
		int Receive() override
		{
			if (input.empty())
				return -1;
			u8 byte = input.front();
			input.pop_front();
			return byte;
		}
	} backend;
	Scheduler scheduler;
	const u64 ticksPerSecond = 1000000;
	u64 now = 0;
	auto run = [&](u64 ticks) {
		now += ticks;
		scheduler.SetNow(now);
		scheduler.RunDue(now);
	};
	Uart16550 uart("serial1", 0x3f8, 1843200, scheduler, ticksPerSecond,
		true);
	bool irq = false;
	int edges = 0;
	uart.SetIrqCallback([&](bool level) {
		if (level && !irq)
			edges++;
		irq = level;
	});
	uart.SetBackend(&backend);
	uart.IoWrite8(0x3fb, 0x80);		// DLAB: 115200 baud
	uart.IoWrite8(0x3f8, 1);
	uart.IoWrite8(0x3f9, 0);
	uart.IoWrite8(0x3fb, 0x03);
	uart.IoWrite8(0x3fc, 0x0b);		// DTR, RTS, OUT2
	uart.IoWrite8(0x3fa, 0x81);		// FIFO on, trigger 8
	uart.IoWrite8(0x3f9, 0x01);		// IER: received data
	run(1000);
	Check(!irq && uart.IoRead8(0x3fa) == 0xc1, "uart fifo: idle");
	backend.input.push_back('\r');
	u64 waited = 0;
	while ((uart.IoRead8(0x3fd) & 0x01) == 0 && waited < 10000) {
		run(10);
		waited += 10;
	}
	Check(!irq && uart.IoRead8(0x3fa) == 0xc1,
		"uart fifo: no IRQ below the trigger level before the timeout");
	run(2000);		// 4 character times at 115200 baud: 0.35 ms
	Check(irq && edges == 1 && uart.IoRead8(0x3fa) == 0xcc,
		"uart fifo: character timeout raises the IRQ");
	Check(uart.IoRead8(0x3f8) == '\r' && !irq
			&& uart.IoRead8(0x3fa) == 0xc1,
		"uart fifo: reading the byte clears the timeout");
	for (int i = 0; i < 8; i++)
		backend.input.push_back('a' + i);
	waited = 0;
	while (!irq && waited < 10000) {	// 87 us per byte once arriving
		run(10);
		waited += 10;
	}
	Check(irq && edges == 2 && uart.IoRead8(0x3fa) == 0xc4,
		"uart fifo: trigger level raises the IRQ");
}

// F1 held for the boot ROM's debug output (BeBoxMachine::HoldDebugOutputKey)
// goes down once the ROM turns scan code translation off and up as soon as
// serial 4 sends a byte: the UART reports the bytes it sends (not those
// looped back), the keyboard controller presses a key only untranslated and
// releases it before its time.
void
TestDebugKeyRelease()
{
	Scheduler scheduler;
	const u64 ticksPerSecond = 1000000;		// 1 tick = 1 us
	u64 now = 0;
	auto run = [&](u64 ticks) {
		now += ticks;
		scheduler.SetNow(now);
		scheduler.RunDue(now);
	};

	Uart16550 uart("serial4", 0x388, 8000000, scheduler, ticksPerSecond,
		false);
	std::vector<u8> sent;
	uart.SetTransmitCallback([&sent](u8 byte) { sent.push_back(byte); });
	uart.IoWrite8(0x38c, 0x10);		// MCR: loopback
	uart.IoWrite8(0x388, 'x');
	run(1000);
	Check(sent.empty() && uart.IoRead8(0x388) == 'x',
		"debug key: looped back bytes are not sent");
	uart.IoWrite8(0x38c, 0x00);
	uart.IoWrite8(0x388, 'B');
	Check(sent.empty(), "debug key: byte reported once sent");
	run(1000);		// divisor 12 at 8 MHz: 0.24 ms per character
	Check(sent.size() == 1 && sent[0] == 'B', "debug key: sent byte reported");

	Kbc8042 kbc(scheduler, ticksPerSecond);
	auto read = [&]() {
		std::vector<u8> bytes;
		for (int i = 0; i < 100; i++) {
			run(200);
			if ((kbc.IoRead8(0x64) & 0x01) != 0)
				bytes.push_back(kbc.IoRead8(0x60));
		}
		return bytes;
	};
	kbc.HoldKey(0x05, 60 * ticksPerSecond);	// F1 (set 1: 3b)
	std::vector<u8> bytes = read();
	Check(bytes.size() == 1 && bytes[0] == 0x3b, "debug key: F1 down");
	kbc.ReleaseHeldKey();
	bytes = read();
	Check(bytes.size() == 1 && bytes[0] == 0xbb,
		"debug key: F1 up before its time");
	run(61 * ticksPerSecond);
	bytes = read();
	Check(bytes.empty(), "debug key: no repeat or second release");

	// the boot ROM's keyboard setup: controller self-test, keyboard
	// interface on, translation off (command byte 05)
	kbc.Reset();
	kbc.HoldKeyUntranslated(0x05, 60 * ticksPerSecond);
	run(2 * ticksPerSecond);
	kbc.IoWrite8(0x64, 0xaa);
	bytes = read();
	kbc.IoWrite8(0x64, 0xae);
	run(1000);
	Check(bytes.size() == 1 && bytes[0] == 0x55 && read().empty()
			&& !kbc.HoldingKey(),
		"debug key: F1 up while translating");
	kbc.IoWrite8(0x64, 0x60);
	run(100);
	kbc.IoWrite8(0x60, 0x05);
	bytes = read();
	Check(bytes.size() == 1 && bytes[0] == 0x05 && kbc.HoldingKey(),
		"debug key: F1 down once untranslated");
	run(ticksPerSecond);
	bytes = read();
	Check(bytes.size() > 5 && bytes.back() == 0x05,
		"debug key: F1 repeats");
	kbc.ReleaseHeldKey();
	bytes = read();
	Check(bytes.size() == 2 && bytes[0] == 0xf0 && bytes[1] == 0x05,
		"debug key: then up");
}


// PS/2 mouse packets: a move larger than 127 a direction goes out as
// several packets, each delta within a signed byte (NetBSD's pms reads
// them as such, ignoring the status byte's sign bits), in 3 or, once the
// IntelliMouse rate sequence is set, 4 bytes; a command drops the movement
// not sent yet, so its reply is the next byte.
void
TestMousePackets()
{
	Scheduler scheduler;
	const u64 ticksPerSecond = 1000000;
	u64 now = 0;
	auto run = [&](u64 ticks) {
		now += ticks;
		scheduler.SetNow(now);
		scheduler.RunDue(now);
	};
	Kbc8042 kbc(scheduler, ticksPerSecond);
	auto read = [&]() {
		std::vector<u8> bytes;
		for (int i = 0; i < 400; i++) {
			run(200);
			if ((kbc.IoRead8(0x64) & 0x01) != 0)
				bytes.push_back(kbc.IoRead8(0x60));
		}
		return bytes;
	};
	auto command = [&](u8 value) {
		kbc.IoWrite8(0x64, 0xd4);
		kbc.IoWrite8(0x60, value);
	};
	auto sum = [](const std::vector<u8>& bytes, size_t size, int& dx,
			int& dy, bool& ok) {
		dx = dy = 0;
		ok = bytes.size() % size == 0;
		for (size_t i = 0; ok && i < bytes.size(); i += size) {
			int x = (s8)bytes[i + 1], y = (s8)bytes[i + 2];
			ok = (bytes[i] & 0xc8) == 0x08 && x != -128 && y != -128
				&& ((bytes[i] & 0x10) != 0) == (x < 0)
				&& ((bytes[i] & 0x20) != 0) == (y < 0);
			dx += x;
			dy += y;
		}
	};
	command(0xf4);
	std::vector<u8> bytes = read();
	Check(bytes.size() == 1 && bytes[0] == 0xfa, "mouse: enable");
	kbc.MouseMoved(130, -200, 0, 0);
	bytes = read();
	int dx, dy;
	bool ok;
	sum(bytes, 3, dx, dy, ok);
	Check(ok && bytes.size() == 6 && dx == 130 && dy == -200,
		"mouse: a large move in packets of signed bytes");
	kbc.MouseMoved(-1000, 3, 0, 1);
	bytes = read();
	sum(bytes, 3, dx, dy, ok);
	Check(ok && bytes.size() == 8 * 3 && dx == -1000 && dy == 3
			&& (bytes[0] & 7) == 1,
		"mouse: a very large move");
	for (u8 rate : { 200, 100, 80 }) {
		command(0xf3);
		command(rate);
	}
	command(0xf2);
	bytes = read();
	Check(bytes.size() == 8 && bytes[7] == 3, "mouse: IntelliMouse ID");
	kbc.MouseMoved(5, 300, 1, 0);
	bytes = read();
	sum(bytes, 4, dx, dy, ok);
	Check(ok && bytes.size() == 12 && dx == 5 && dy == 300
			&& bytes[3] == 1 && bytes[7] == 0,
		"mouse: 4-byte packets");
	kbc.MouseMoved(100000, 0, 0, 0);
	for (int i = 0; i < 3; i++)
		kbc.MouseMoved(1, 1, 0, 0);
	bytes = read();
	Check(bytes.size() <= 256 && bytes.size() % 4 == 0,
		"mouse: a flood queues whole packets only");
	kbc.MouseMoved(50, 50, 0, 0);
	kbc.MouseMoved(50, 50, 0, 0);
	command(0xf5);
	bytes = read();
	Check(bytes.size() == 1 && bytes[0] == 0xfa,
		"mouse: a command drops unsent movement");
	command(0xf4);
	kbc.MouseMoved(2, 0, 0, 0);
	kbc.MouseMoved(2, 0, 0, 0);
	command(0xff);
	bytes = read();
	Check(bytes.size() == 4 && bytes[0] == 0xfa && bytes[1] == 0xfa
			&& bytes[2] == 0xaa && bytes[3] == 0x00,
		"mouse: reset replies after dropped movement");
}


// The 1.1d7 nub's bank sizing (0xfff00570): the bank gets a 128 MB window
// at 'base'; the row bit count (MCCR1) is the largest whose top row bit
// does not alias the window's start, then the size halves while the top
// column bit aliases (three times at most).
u32
NubBankSize(PhysBus& bus, Mpc105& bridge, int bank, u32 base)
{
	u32 end = base + 0x08000000 - 1;
	bridge.ConfigWrite(0x80 + bank, (base >> 20) & 0xff, 1);
	bridge.ConfigWrite(0x88 + bank, base >> 28, 1);
	bridge.ConfigWrite(0x90 + bank, (end >> 20) & 0xff, 1);
	bridge.ConfigWrite(0x98 + bank, end >> 28, 1);
	bridge.ConfigWrite(0xa0, 1 << bank, 1);
	auto aliases = [&](u32 offset) {	// 0xfff00708
		bus.Write32(base + offset, 0xb6db6db6, 0);
		bus.Write32(base, 0x6db6db6d, 0);
		return bus.Read32(base + offset, 0) != 0xb6db6db6;
	};
	u32 size = 0x08000000;
	int rows = 3;
	for (; rows >= 0; rows--, size >>= 1) {
		u32 mccr1 = bridge.ConfigRead(0xf0, 4, 0);
		mccr1 = (mccr1 & ~(3u << (2 * bank))) | (u32)rows << (2 * bank);
		bridge.ConfigWrite(0xf0, mccr1, 4);
		if (!aliases(size >> 5))
			break;
	}
	if (rows < 0)
		return 0;
	for (int i = 0; i < 3 && aliases(size >> 1); i++)
		size >>= 1;
	return size;
}


// The MPC105 multiplexes the address onto the DRAMs' rows and columns by
// MCCR1's row bit count for the bank: the nub finds every bank size from
// 2 to 128 MB that way (8 MB: 10 x 10 bits), in any probe window, and the
// bank is then linear memory.
void
TestMemoryBanks()
{
	char what[80];
	for (u32 megabytes = 2; megabytes <= 128; megabytes *= 2) {
		for (u32 base = 0; base <= 0x08000000; base += 0x08000000) {
			PhysBus bus;
			IoSpace io;
			PciBus pci;
			Mpc105 bridge(bus, io, pci);
			u32 bytes = megabytes << 20;
			std::vector<u8> memory(bytes);
			bridge.SetBank(2, memory.data(), bytes);
			u32 found = NubBankSize(bus, bridge, 2, base);
			snprintf(what, sizeof(what), "memory: nub sizes a %u MB bank "
				"at %u MB", megabytes, base >> 20);
			Check(found == bytes, what);
			if (found != bytes || base != 0)
				continue;
			// moved to the bottom (the 1.1d7 nub moves the banks down
			// after the ones found before)
			bridge.ConfigWrite(0x80 + 2, 0, 1);
			bridge.ConfigWrite(0x88 + 2, 0, 1);
			bridge.ConfigWrite(0x90 + 2, (bytes - 1) >> 20, 1);
			bridge.ConfigWrite(0x98 + 2, (bytes - 1) >> 28, 1);
			bool linear = true;
			for (u32 address = 0; address < bytes; address += 0x800)
				bus.Write32(address, address, 0);
			for (u32 address = 0; address < bytes; address += 0x800) {
				if (bus.Read32(address, 0) != address
					|| LoadBE32(&memory[address]) != address)
					linear = false;
			}
			snprintf(what, sizeof(what), "memory: %u MB bank linear",
				megabytes);
			Check(linear, what);
		}
	}
}


// A disk image whose writes fail while 'failing' is set.
class FailingImage : public DiskImage {
public:
	virtual u64 Size() const { return 1 << 20; }
	virtual bool IsReadOnly() const { return false; }
	virtual bool Read(u64 offset, void* buffer, size_t length)
		{ memset(buffer, 0, length); return true; }
	virtual bool Write(u64 offset, const void* buffer, size_t length)
		{ return !failing; }
	virtual std::string Path() const { return "/failing.img"; }
	virtual const char* Format() const { return "raw"; }
	virtual bool Flush() { flushes++; return !failing; }

	bool failing = true;
	int flushes = 0;
};


std::vector<std::string> sStorageErrors;

void
StorageErrorSink(LogCategory category, LogLevel level, const char* message,
	void*)
{
	if (category == kLogStorage && level == kLogError)
		sStorageErrors.push_back(message);
}


// A SCSI disk image that cannot be written: BeOS gets a medium error, the
// log (shown by the app) one error until a write works again.
void
TestDiskWriteErrors()
{
	FailingImage* image = new FailingImage;
	ScsiDisk disk(std::unique_ptr<DiskImage>(image), "BeBox", "Disk");
	disk.Reset();
	RunScsi(disk, { 0x00, 0, 0, 0, 0, 0 });		// the unit attention
	ScsiSense(disk);
	auto write = [&disk]() {
		ScsiCommand command;
		memset(command.cdb, 0, sizeof(command.cdb));
		u8 cdb[10] = { 0x2a, 0, 0, 0, 0, 8, 0, 0, 1, 0 };	// WRITE(10)
		memcpy(command.cdb, cdb, sizeof(cdb));
		command.cdbLength = 10;
		disk.Execute(command);
		if (command.status != kScsiStatusGood
			|| command.dataOutLength != 512)
			return (u8)0xff;
		disk.DataOut(command, std::vector<u8>(512, 0x55));
		return command.status;
	};
	sStorageErrors.clear();
	Log::SetSink(StorageErrorSink, nullptr);
	bool failed = write() == kScsiStatusCheckCondition
		&& ScsiSense(disk) == 0x30c;
	write();
	Check(failed && sStorageErrors.size() == 1
		&& sStorageErrors[0].find("/failing.img") != std::string::npos,
		"disk write errors: medium error, logged once");
	image->failing = false;
	bool works = write() == kScsiStatusGood;
	image->failing = true;
	write();
	Check(works && sStorageErrors.size() == 2,
		"disk write errors: logged again after a write worked");
	Log::SetSink(nullptr, nullptr);
}


// FLUSH CACHE and FLUSH CACHE EXT flush the ATA disk's image; a flush
// that fails ends the command with an error (aborted).
void
TestAtaFlush()
{
	Scheduler scheduler;
	u64 now = 0;
	IdeController ide(scheduler, 1000);
	FailingImage* image = new FailingImage;
	image->failing = false;
	ide.AttachDevice(0, std::unique_ptr<IdeDevice>(
		new AtaDisk(std::unique_ptr<DiskImage>(image))));
	ide.Reset();
	auto flush = [&](u8 command) {
		ide.IoWrite(0x1f6, 0xe0, 1);
		ide.IoWrite(0x1f7, command, 1);
		now += 1000;
		scheduler.SetNow(now);
		scheduler.RunDue(now);
		u8 status = (u8)ide.IoRead(0x1f7, 1);
		u8 error = (u8)ide.IoRead(0x1f1, 1);
		return (u16)(status << 8 | error);
	};
	u16 cache = flush(0xe7);
	u16 cacheExt = flush(0xea);
	Check((cache >> 8 & (kIdeStatusBusy | kIdeStatusError)) == 0
		&& (cacheExt >> 8 & (kIdeStatusBusy | kIdeStatusError)) == 0
		&& image->flushes == 2, "ATA flush: the image flushed");
	image->failing = true;
	Log::SetSink(StorageErrorSink, nullptr);
	sStorageErrors.clear();
	cache = flush(0xe7);
	cacheExt = flush(0xea);
	Log::SetSink(nullptr, nullptr);
	Check((cache >> 8 & (kIdeStatusBusy | kIdeStatusError))
			== kIdeStatusError && (cache & 0xff) == kIdeErrorAbort
		&& (cacheExt >> 8 & (kIdeStatusBusy | kIdeStatusError))
			== kIdeStatusError && (cacheExt & 0xff) == kIdeErrorAbort
		&& sStorageErrors.size() == 2,
		"ATA flush: a failed flush is reported (status ERR, error ABRT)");
}


// SYNCHRONIZE CACHE flushes the disk image; a flush that fails is a write
// error (medium error, write error). A CD-ROM has nothing to flush.
void
TestScsiSynchronizeCache()
{
	FailingImage* image = new FailingImage;
	image->failing = false;
	ScsiDisk disk(std::unique_ptr<DiskImage>(image), "BeBox", "Disk");
	disk.Reset();
	RunScsi(disk, { 0x00, 0, 0, 0, 0, 0 });		// the unit attention
	ScsiSense(disk);
	auto sync = [](ScsiDevice& device) {
		return RunScsi(device, { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 });
	};
	bool good = sync(disk) == kScsiStatusGood
		&& image->flushes == 1;
	Check(good, "synchronize cache: the image flushed");
	image->failing = true;
	Log::SetSink(StorageErrorSink, nullptr);
	sStorageErrors.clear();
	bool failed = sync(disk) == kScsiStatusCheckCondition
		&& ScsiSense(disk) == 0x30c && sStorageErrors.size() == 1;
	Log::SetSink(nullptr, nullptr);
	Check(failed, "synchronize cache: a failed flush is a write error");

	Scheduler scheduler;
	ScsiCd cd(scheduler, 1000, "TOSHIBA", "CD-ROM XM-3401TA");
	cd.Reset();
	RunScsi(cd, { 0x00, 0, 0, 0, 0, 0 });
	ScsiSense(cd);
	Check(sync(cd) == kScsiStatusGood,
		"synchronize cache: good on a CD-ROM");
}


// A floppy image in memory (shorter than the disk it stands for).
class MemoryFloppy : public DiskImage {
public:
	MemoryFloppy(size_t size) : data(size)
	{
		for (size_t i = 0; i < size; i++)
			data[i] = (u8)(i / 512 + 1);
	}
	virtual u64 Size() const { return data.size(); }
	virtual bool IsReadOnly() const { return false; }
	virtual bool Read(u64 offset, void* buffer, size_t length)
	{
		u8* out = (u8*)buffer;
		for (size_t i = 0; i < length; i++)
			out[i] = offset + i < data.size() ? data[offset + i] : 0;
		return true;
	}
	virtual bool Write(u64 offset, const void* buffer, size_t length)
	{
		if (offset + length > data.size())
			data.resize(offset + length);
		memcpy(data.data() + offset, buffer, length);
		return true;
	}
	virtual std::string Path() const { return "/memory.img"; }
	virtual const char* Format() const { return "raw"; }

	std::vector<u8> data;
};


// ISA DMA channel 2 into a 256 KB memory.
struct FloppyRig {
	FloppyRig()
		:
		memory(0x40000, 0xee),
		fdc(scheduler, 1000000, dma)
	{
		dma.SetMemoryAccess(
			[this](u32 address, void* buffer, u32 length) {
				memcpy(buffer, &memory[address % memory.size()], length);
			},
			[this](u32 address, const void* buffer, u32 length) {
				memcpy(&memory[address % memory.size()], buffer, length);
			});
		fdc.SetIrqCallback([this](bool level) { irq = level; });
	}

	void Run(u64 us)
	{
		now += us;
		scheduler.SetNow(now);
		scheduler.RunDue(now);
	}

	void Out(u8 value)
	{
		fdc.IoWrite8(0x3f5, value);
	}

	std::vector<u8> Command(std::initializer_list<u8> bytes, bool wait)
	{
		for (u8 b : bytes)
			Out(b);
		for (int i = 0; wait && i < 300; i++)		// 300 ms
			Run(1000);
		std::vector<u8> result;
		while ((fdc.IoRead8(0x3f4) & 0xc0) == 0xc0)
			result.push_back(fdc.IoRead8(0x3f5));
		return result;
	}

	// DMA channel 2 to memory at 'address' for 'length' bytes.
	void SetupDma(u32 address, u32 length)
	{
		dma.IoWrite8(0x0a, 0x06);			// mask channel 2
		dma.IoWrite8(0x0b, 0x46);			// single, write to memory
		dma.IoWrite8(0x0c, 0);
		dma.IoWrite8(0x04, address & 0xff);
		dma.IoWrite8(0x04, (address >> 8) & 0xff);
		dma.IoWrite8(0x81, (address >> 16) & 0xff);
		dma.IoWrite8(0x05, (length - 1) & 0xff);
		dma.IoWrite8(0x05, ((length - 1) >> 8) & 0xff);
		dma.IoWrite8(0x0a, 0x02);			// unmask
	}

	Scheduler scheduler;
	u64 now = 0;
	std::vector<u8> memory;
	Dma8237 dma;
	Fdc82077 fdc;
	bool irq = false;
};


void
TestFloppy()
{
	// NetBSD/bebox's boot.fs: 134656 bytes, a 1.44 MB disk
	{
		FloppyRig rig;
		std::string error;
		Check(rig.fdc.InsertDisk(1,
				std::unique_ptr<DiskImage>(new MemoryFloppy(134656)), false,
				error), "floppy: a short image is taken");
		Check(!rig.fdc.InsertDisk(0,
				std::unique_ptr<DiskImage>(new MemoryFloppy(1000)), false,
				error), "floppy: not a whole number of sectors");
		Check(!rig.fdc.InsertDisk(0,
				std::unique_ptr<DiskImage>(new MemoryFloppy(3000000)), false,
				error), "floppy: larger than 2.88 MB");
	}

	// the boot ROM's way: DOR 0x2d (drive 1, motor B) and commands to
	// unit 1; NetBSD's boot program: the same DOR, reads from unit 0
	FloppyRig rig;
	std::string error;
	MemoryFloppy* image = new MemoryFloppy(134656);
	rig.fdc.InsertDisk(1, std::unique_ptr<DiskImage>(image), false, error);
	rig.fdc.IoWrite8(0x3f2, 0x00);
	rig.fdc.IoWrite8(0x3f2, 0x2d);
	rig.Run(2000);
	Check(rig.irq, "floppy: the reset interrupts");
	// no sense interrupts after the reset: the recalibrate's own status
	std::vector<u8> sense;
	rig.Command({ 0x07, 0x01 }, true);
	sense = rig.Command({ 0x08 }, false);
	Check(sense.size() == 2 && sense[0] == 0x21 && sense[1] == 0,
		"floppy: a seek interrupt ends the reset polling");
	rig.Command({ 0x0f, 0x00, 0x02 }, true);	// seek unit 0, cylinder 2
	sense = rig.Command({ 0x08 }, false);
	Check(sense.size() == 2 && sense[0] == 0x20 && sense[1] == 2,
		"floppy: seek of unit 0 with drive 1 selected");
	rig.fdc.IoWrite8(0x3f7, 0);					// 500 kbit/s
	// cylinder 2, head 1, sector 3 of unit 0 (the DOR's drive 1)
	rig.SetupDma(0x1000, 512);
	std::vector<u8> result = rig.Command({ 0xe6, 0x04, 2, 1, 3, 2, 18, 0x1b,
		0xff }, true);
	u32 lba = (2 * 2 + 1) * 18 + 3 - 1;
	Check(result.size() == 7 && (result[0] & 0xc0) == 0
		&& rig.memory[0x1000] == (u8)(lba + 1)
		&& rig.memory[0x11ff] == (u8)(lba + 1),
		"floppy: unit 0 reads the drive the DOR selects");
	// the ROM: a whole cylinder (18 KB) from 0xec20, across 64 KB
	rig.Command({ 0x0f, 0x01, 0x00 }, true);
	rig.Command({ 0x08 }, false);
	rig.SetupDma(0xec20, 36 * 512);
	result = rig.Command({ 0xe6, 0x01, 0, 0, 1, 2, 18, 0x1b, 0xff }, true);
	u32 crossing = 0x10000 - 0xec20;		// at offset 0x13e0 of sector 9
	Check(result.size() == 7 && rig.memory[0x10000] == (u8)(crossing / 512 + 1)
		&& rig.memory[0x13420 - 1] == 36 && rig.memory[0x0000] == 0xee,
		"floppy: DMA across a 64 KB boundary goes on into the next page");
	// past the end of the short image: zeros
	rig.SetupDma(0x2000, 512);
	result = rig.Command({ 0xe6, 0x01, 79, 1, 18, 2, 18, 0x1b, 0xff }, true);
	Check(result.size() == 7 && (result[0] & 0xc0) == 0
		&& rig.memory[0x2000] == 0 && rig.memory[0x21ff] == 0,
		"floppy: sectors past a short image read as zeros");
	// drive 0 selected in the DOR: no disk there
	rig.fdc.IoWrite8(0x3f2, 0x1c);
	rig.SetupDma(0x3000, 512);
	result = rig.Command({ 0xe6, 0x01, 0, 0, 1, 2, 18, 0x1b, 0xff }, true);
	Check(result.size() == 7 && (result[0] & 0xc0) == 0x40
		&& rig.memory[0x3000] == 0xee,
		"floppy: drive 0 selected, no disk read");
}


// "CATEGORY=LEVEL" settings (the app's and bebox-headless' --log).
// The 53C810 goes on with SCRIPTS while it selects, up to the first
// instruction that needs the bus; a selection timeout comes later, once.
// NetBSD's siop scheduler clears its slot by a memory move right after
// the SELECT: halting at the SELECT left the slot set, and the driver
// selected the finished command again (the kernel panicked).
void
TestScsiSelectionTimeout()
{
	PhysBus bus;
	IoSpace io;
	PciBus pci;
	Mpc105 bridge(bus, io, pci);
	Scheduler scheduler;
	const u64 ticksPerSecond = 1000000;
	std::vector<u8> memory(0x10000, 0);
	bus.MapMemory(0, (u32)memory.size(), memory.data(), true);
	Ncr53c810 scsi(bus, io, bridge, scheduler, ticksPerSecond);
	bool irq = false;
	scsi.SetIrqCallback([&irq](bool level) { irq = level; });
	u64 now = 0;
	auto run = [&](u64 us) {
		for (u64 i = 0; i < us; i += 100) {
			now += 100;
			scheduler.SetNow(now);
			scheduler.RunDue(now);
		}
	};
	// SCRIPTS at 0x1000, seen from PCI at 0x80000000 + address
	const u32 pciBase = 0x80000000;
	auto put = [&](u32 address, u32 value) {
		memory[address] = (u8)value;
		memory[address + 1] = (u8)(value >> 8);
		memory[address + 2] = (u8)(value >> 16);
		memory[address + 3] = (u8)(value >> 24);
	};
	auto get = [&](u32 address) {
		return memory[address] | memory[address + 1] << 8
			| memory[address + 2] << 16 | (u32)memory[address + 3] << 24;
	};
	put(0x1000, 0x41030000);				// SELECT ATN 3, alternate
	put(0x1004, pciBase + 0x1100);
	put(0x1008, 0xc0000004);				// MOVE MEMORY 4, 0x2000, 0x2004
	put(0x100c, pciBase + 0x2000);
	put(0x1010, pciBase + 0x2004);
	put(0x1014, 0x0e000001);				// MOVE 1, 0x2010, WHEN MSG_OUT
	put(0x1018, pciBase + 0x2010);
	put(0x101c, 0x98080000);				// INT 0x99
	put(0x1020, 0x99);
	put(0x2000, 0x80000000);				// "JUMP IF FALSE": slot free
	put(0x2004, 0x80080000);				// the busy slot

	scsi.WriteRegister(0x48, 0x0b);			// STIME0: 128 ms
	scsi.WriteRegister(0x40, 0xff);			// SIEN0
	scsi.WriteRegister(0x41, 0xff);			// SIEN1
	scsi.WriteRegister(0x39, 0xff);			// DIEN
	u32 start = pciBase + 0x1000;
	for (int i = 0; i < 4; i++)
		scsi.WriteRegister(0x2c + i, (u8)(start >> (i * 8)));
	run(1000);
	u32 dsp = 0;
	for (int i = 0; i < 4; i++)
		dsp |= (u32)scsi.ReadRegister(0x2c + i) << (i * 8);
	Check(get(0x2004) == 0x80000000 && !irq
		&& (scsi.ReadRegister(0x14) & 0x03) == 0
		&& dsp == pciBase + 0x1014,
		"SCSI: SCRIPTS go on while selecting an absent target");
	run(130000);
	bool raised = irq;
	u8 istat = scsi.ReadRegister(0x14);
	u8 sist0 = scsi.ReadRegister(0x42);
	u8 sist1 = scsi.ReadRegister(0x43);
	Check(raised && (istat & 0x02) != 0 && sist0 == 0 && sist1 == 0x04,
		"SCSI: then a selection timeout (SIST1 STO)");
	run(300000);
	dsp = 0;
	for (int i = 0; i < 4; i++)
		dsp |= (u32)scsi.ReadRegister(0x2c + i) << (i * 8);
	Check(!irq && (scsi.ReadRegister(0x14) & 0x03) == 0
		&& dsp == pciBase + 0x1014,
		"SCSI: one timeout, SCRIPTS halted at the bus instruction");
}

// VGA text mode as NetBSD's boot_vga sets it up (mode 3, CR13 = 40): a
// row is 80 character cells. The rows were drawn 40 cells apart, so every
// line showed twice, once at the start of its row and once halfway along
// the row above.
void
TestVgaTextRows()
{
	S3Test t;
	FrameCapture frame;
	t.fCard.SetVideoSink(&frame);
	auto seq = [&](u8 index, u8 value) {
		t.fIo.Write(0x3c4, index, 1);
		t.fIo.Write(0x3c5, value, 1);
	};
	auto gc = [&](u8 index, u8 value) {
		t.fIo.Write(0x3ce, index, 1);
		t.fIo.Write(0x3cf, value, 1);
	};
	seq(1, 0x00);			// 9 dot characters
	seq(2, 0x03);
	seq(3, 0x00);
	seq(4, 0x02);			// odd/even
	t.Crtc(0x01, 0x4f);		// 80 columns
	t.Crtc(0x07, 0x1f);
	t.Crtc(0x09, 0x4f);		// 16 lines a character
	t.Crtc(0x0a, 0x20);		// no cursor
	t.Crtc(0x12, 0x8f);		// 400 lines
	t.Crtc(0x13, 0x28);
	t.Crtc(0x17, 0xa3);
	gc(5, 0x10);
	gc(6, 0x0e);			// text, B8000
	t.fIo.Read(0x3da, 1);
	t.fIo.Write(0x3c0, 0x07, 1);	// attribute 7: color 0x3f
	t.fIo.Write(0x3c0, 0x3f, 1);
	t.fIo.Write(0x3c0, 0x20, 1);	// display on
	t.fIo.Write(0x3c8, 0x3f, 1);	// DAC 0x3f: white
	for (int i = 0; i < 3; i++)
		t.fIo.Write(0x3c9, 0x3f, 1);
	for (int line = 0; line < 16; line++)		// character 'A': all on
		t.fCard.Vram()[(('A' * 32 + line) * 4 + 2)] = 0xff;
	// 'A' at row 1, column 0: cell 80 (bytes 160 and 161)
	t.fCard.LegacyWrite(0x18000 + 160, 'A');
	t.fCard.LegacyWrite(0x18000 + 161, 0x07);
	t.fCard.RenderFrame();
	Check(frame.Pixel(0, 16) == 0xffffff && frame.Pixel(0, 32) == 0
		&& frame.Pixel(360, 0) == 0,
		"VGA text: 80 cells a row (CR13 = 40), the line shown once");
}

// A disk reports its geometry in MODE SENSE pages 3 and 4. NetBSD's boot
// program and sd driver ask for page 4 (with and without block
// descriptors), and got "illegal request" (ASC 0x24) four times a boot.
void
TestScsiDiskGeometry()
{
	ScsiDisk disk(std::unique_ptr<DiskImage>(new MemoryFloppy(8 << 20)),
		"BeBox", "Disk");
	RunScsi(disk, { 0x00, 0, 0, 0, 0, 0 });		// the unit attention
	std::vector<u8> data;
	u8 status = RunScsi(disk, { 0x1a, 0x08, 0x04, 0, 28, 0 }, &data);
	Check(status == kScsiStatusGood && data.size() == 28 && data[3] == 0
		&& data[4] == 0x04 && data[5] == 0x16
		&& ((data[6] << 16) | (data[7] << 8) | data[8]) == 8
		&& data[9] == 64,
		"SCSI disk: rigid geometry page, 8 cylinders of 64 heads");
	status = RunScsi(disk, { 0x1a, 0x00, 0x03, 0, 36, 0 }, &data);
	Check(status == kScsiStatusGood && data.size() == 36 && data[3] == 8
		&& data[12] == 0x03 && data[22] == 0 && data[23] == 32
		&& data[24] == 0x02 && data[25] == 0x00,
		"SCSI disk: format device page, 32 sectors of 512 bytes");
	status = RunScsi(disk, { 0x1a, 0x08, 0x05, 0, 36, 0 }, &data);
	Check(status == kScsiStatusCheckCondition && ScsiSense(disk) == 0x524,
		"SCSI disk: no flexible disk page");
}

// The 8259's poll command as NetBSD/powerpc uses it (OCW3 0x0c, then a
// read): the highest request with bit 7 set, or level 7 without it when
// nothing is pending. NetBSD polls again after each interrupt until it
// reads 7; reading 0 (IRQ 0 to it) kept it polling forever and the
// keyboard stayed dead at the installer.
void
TestPicPoll()
{
	Pic8259 pic("test");
	pic.Write(0, 0x11);			// ICW1: cascade, ICW4
	pic.Write(1, 0x08);			// ICW2: vectors 8-15
	pic.Write(1, 0x04);			// ICW3
	pic.Write(1, 0x01);			// ICW4: 8086 mode
	pic.Write(1, 0xa5);			// IRQ 1 open (NetBSD's mask)
	pic.Write(0, 0x0c);
	Check(pic.Read(0) == 0x07, "8259 poll: nothing pending reads level 7");
	pic.SetLine(1, true);
	pic.Write(0, 0x0c);
	u8 polled = pic.Read(0);
	pic.Write(0, 0xe1);			// rotate on specific EOI, IRQ 1
	pic.SetLine(1, false);
	pic.Write(0, 0x0c);
	Check(polled == 0x81 && pic.Read(0) == 0x07 && pic.Isr() == 0,
		"8259 poll: IRQ 1 once, then level 7");
}

// Polling a master whose request comes from the slave reads the cascade
// line and leaves the slave's request for its own poll (NetBSD/powerpc
// polls the master, then the slave: the PS/2 mouse is IRQ 12).
void
TestPicPollCascade()
{
	Pic8259 master("pic1");
	Pic8259 slave("pic2");
	master.SetSlave(&slave, 2);
	slave.SetOutputCallback([&](bool level) { master.SetLine(2, level); });
	const u8 icw[2][4] = { { 0x11, 0x00, 0x04, 0x01 },
		{ 0x11, 0x08, 0x02, 0x01 } };
	master.Write(0, icw[0][0]); master.Write(1, icw[0][1]);
	master.Write(1, icw[0][2]); master.Write(1, icw[0][3]);
	slave.Write(0, icw[1][0]); slave.Write(1, icw[1][1]);
	slave.Write(1, icw[1][2]); slave.Write(1, icw[1][3]);
	master.Write(1, 0xfb);		// cascade open
	slave.Write(1, 0xef);		// IRQ 12 open
	slave.SetLine(4, true);
	master.Write(0, 0x0c);
	u8 first = master.Read(0);
	slave.Write(0, 0x0c);
	u8 second = slave.Read(0);
	Check(first == 0x82 && second == 0x84,
		"8259 poll: IRQ 12 through the cascade reads 2, then 4 on the slave");
	slave.Write(0, 0x64);		// specific EOI, IRQ 4
	master.Write(0, 0x62);		// specific EOI, IRQ 2
	slave.SetLine(4, false);
	master.Write(0, 0x0c);
	Check(master.Read(0) == 0x07 && master.Isr() == 0 && slave.Isr() == 0,
		"8259 poll: nothing left after the EOIs");
}

void
TestLogConfigure()
{
	Check(Log::Configure("scsi=info") && Log::Level(kLogScsi) == kLogInfo
		&& Log::Level(kLogIde) == kLogWarning, "log: a category's level");
	Check(Log::Configure("ide") && Log::Level(kLogIde) == kLogDebug,
		"log: debug without a level");
	Check(!Log::Configure("nonsense=debug"), "log: unknown category");
	Check(Log::Configure("all=warning") && Log::Level(kLogScsi) == kLogWarning
		&& Log::Level(kLogIde) == kLogWarning, "log: all categories");
}


// A timer destroyed while armed takes its queue entries with it (the
// scheduler keeps pointers; AddressSanitizer would see a stale one read).
void
TestTimerDestroyed()
{
	Scheduler scheduler;
	int fired = 0;
	int stayed = 0;
	Timer staying(scheduler, [&stayed]() { stayed++; }, "staying");
	staying.Arm(300);
	{
		std::unique_ptr<Timer> going(new Timer(scheduler,
			[&fired]() { fired++; }, "going"));
		going->Arm(100);
		going->Arm(200);	// a stale entry too
	}
	Check(scheduler.NextEventTime() == 300,
		"timers: a destroyed timer is not due");
	scheduler.RunDue(1000);
	Check(fired == 0 && stayed == 1,
		"timers: the others still fire, the destroyed one does not");
}


// Threaded mode (ThreadGovernor): one host thread once the two wait for
// each other longer than two are faster (the speedup a trial measured on
// a calm host), probes of two threads backing off while they still wait.
void
TestThreadGovernor()
{
	ThreadGovernor governor;
	double now = 100;
	// 1 ms stretches with both CPUs running on two threads that waited
	// this share of the time
	auto both = [&](double seconds, double share) {
		for (int i = 0; i <= (int)(seconds * 1000 + 0.5); i++) {
			governor.Waited(0.001 * share);
			now += 0.001;
			governor.BothRan(now, 0.001);
			governor.RunEnded(now);
		}
	};
	// a trial: 0.1 ms slices at these instructions per second
	auto trial = [&](double oneRate, double twoRate) {
		for (int i = 0; i < 2000 && governor.Timing(); i++) {
			double rate = governor.TwoThreads() ? twoRate : oneRate;
			governor.SliceTimed((u64)(rate / 10000), now, now + 0.0001);
			now += 0.0001;
		}
	};
	auto runEnded = [&](double seconds) {
		now += seconds;
		governor.RunEnded(now);
	};

	Check(governor.TwoThreads() && !governor.Timing(),
		"threads: two at first");
	both(0.2, 0.01);
	Check(governor.Timing(), "threads: a trial while the threads hardly "
		"wait");
	trial(100e6, 150e6);
	Check(governor.TwoThreads() && !governor.Timing()
		&& std::fabs(governor.Speedup() - 1.5) < 0.01,
		"threads: the trial measures the speedup (1.5), two threads");
	// break-even: waiting a third of the time
	both(0.2, 0.25);
	Check(governor.TwoThreads(), "threads: two while waiting 25%");
	both(0.2, 0.5);
	Check(!governor.TwoThreads(), "threads: one when waiting 50%");
	runEnded(0.5);
	Check(!governor.TwoThreads(), "threads: no probe after 0.5 s");
	runEnded(0.6);
	Check(governor.TwoThreads(), "threads: a probe of two after 1 s");
	both(0.06, 0.5);
	Check(!governor.TwoThreads(), "threads: one after a probe waiting "
		"50%");
	runEnded(1.1);
	Check(!governor.TwoThreads(), "threads: no probe 1 s later");
	runEnded(1);
	Check(governor.TwoThreads(), "threads: the next probe after 2 s");
	both(0.06, 0.1);
	Check(governor.TwoThreads() && !governor.Timing(),
		"threads: two after a probe waiting 10%");
	both(0.3, 0.1);
	Check(governor.TwoThreads(), "threads: two keep waiting 10%");
}

}	// namespace


// A device remaps pages while the other processor's thread reads the
// page tables (the Cirrus aperture moves for every blit): every entry read
// is one of the mappings, never a mix, also from L2 tables made meanwhile.
// Under TSAN=1 this is also a data race check.
class RemapDevice : public MmioDevice {
public:
	virtual u32 MmioRead(u32 addr, int size, int initiator) { return 0; }
	virtual void MmioWrite(u32 addr, u32 value, int size, int initiator) {}
	virtual const char* MmioName() const { return "remap"; }
};


void
TestConcurrentRemap()
{
	PhysBus bus;
	bus.SetThreaded(true);
	RemapDevice device;
	std::vector<u8> memory(16 * PhysBus::kPageSize);
	std::vector<u8> fresh(PhysBus::kPageSize);
	const u32 kAperture = 0x40000000;
	const u32 kSize = (u32)memory.size();
	const int kFreshTables = 256;	// one new L2 table (1 MB) each
	const u32 kFreshBase = 0x80000000;
	bus.MapDevice(kAperture, kSize, &device);
	std::atomic<bool> done(false);
	std::atomic<int> published(0);
	std::thread writer([&]() {
		for (int i = 0; i < 4000; i++) {
			if ((i & 1) == 0)
				bus.MapMemory(kAperture, kSize, memory.data(), true);
			else
				bus.MapDevice(kAperture, kSize, &device);
			if (i % 8 == 0 && i / 8 < kFreshTables) {
				bus.MapMemory(kFreshBase + ((u32)(i / 8) << 20),
					PhysBus::kPageSize, fresh.data(), false);
				published.store(i / 8 + 1, std::memory_order_relaxed);
			}
		}
		done = true;
	});
	bool consistent = true;
	u64 reads = 0;
	while (!done || reads < 1000) {
		for (u32 page = 0; page < kSize / PhysBus::kPageSize; page++) {
			u32 address = kAperture + page * PhysBus::kPageSize;
			BusPage entry = bus.PageSnapshot(address);
			u8* host = memory.data() + page * PhysBus::kPageSize;
			bool asMemory = entry.read == host && entry.write == host
				&& entry.device == nullptr;
			bool asDevice = entry.read == nullptr && entry.write == nullptr
				&& entry.device == &device;
			consistent &= asMemory || asDevice;
			reads++;
		}
		int tables = published.load(std::memory_order_relaxed);
		for (int table = 0; table < tables; table++) {
			BusPage entry = bus.PageSnapshot(kFreshBase + ((u32)table << 20));
			bool unmapped = entry.read == nullptr && entry.write == nullptr
				&& entry.device == nullptr;
			bool mapped = entry.read == fresh.data() && entry.write == nullptr;
			consistent &= unmapped || mapped;
		}
	}
	writer.join();
	Check(consistent, "concurrent remap: entries read whole");
}


int
main()
{
	TestGamePorts();
	TestBootItems();
	TestRtc();
	TestNe2000();
	TestS3Dac();
	TestS3Engine();
	TestS3RealTiming();
	TestDiskTiming();
	TestS3Cursor();
	TestVgaTextRows();
	TestChangedLines();
	TestCirrusCursor();
	TestInterlace();
	TestCdChange();
	TestDebugKeyRelease();
	TestMousePackets();
	TestUartFifoTriggerIrq();
	TestMemoryBanks();
	TestThreadGovernor();
	TestTimerDestroyed();
	TestDiskWriteErrors();
	TestFloppy();
	TestScsiSelectionTimeout();
	TestScsiDiskGeometry();
	TestScsiSynchronizeCache();
	TestAtaFlush();
	TestConcurrentRemap();
	TestPicPoll();
	TestPicPollCascade();
	TestPciNoOptionRom();
	TestLogConfigure();
	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
