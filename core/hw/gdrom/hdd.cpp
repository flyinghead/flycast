/*
	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
*/
#include "hdd.h"
#include "hdd_storage.h"
#include "gdromv3.h"
#include "cfg/option.h"
#include "hw/holly/holly_intc.h"
#include "hw/holly/sb.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "oslib/storage.h"
#include "serialize.h"
#include <algorithm>
#include <cstring>

namespace hdd
{

constexpr u32 HEADS = 16;
constexpr u32 SECTORS_PER_TRACK = 63;
constexpr u64 MAX_LBA28 = 0x0fffffff;
// Multiword DMA mode 2, the fastest one supported by the G1 bus
constexpr u32 DMA_RATE = 16'600'000;
constexpr u32 DMA_CHUNK = 8192;
// Time needed by the drive to process a read or write command: 100 us
constexpr int COMMAND_CYCLES = SH4_MAIN_CLOCK / 10000;

// Status register
constexpr u8 ST_ERR = 0x01;
constexpr u8 ST_DRQ = 0x08;
constexpr u8 ST_DSC = 0x10;
constexpr u8 ST_DRDY = 0x40;
constexpr u8 ST_BSY = 0x80;
constexpr u8 ST_READY = ST_DRDY | ST_DSC;

// Error register
constexpr u8 ER_ABRT = 0x04;
constexpr u8 ER_IDNF = 0x10;
constexpr u8 ER_UNC = 0x40;

// Device/head register
constexpr u8 DEV_SLAVE = 0x10;
constexpr u8 DEV_LBA = 0x40;

// Device control register
constexpr u8 CTL_NIEN = 0x02;
constexpr u8 CTL_SRST = 0x04;

enum Command : u8
{
	CMD_NOP = 0x00,
	CMD_READ_SECTORS = 0x20,
	CMD_READ_SECTORS_NORETRY = 0x21,
	CMD_READ_SECTORS_EXT = 0x24,
	CMD_READ_DMA_EXT = 0x25,
	CMD_WRITE_SECTORS = 0x30,
	CMD_WRITE_SECTORS_NORETRY = 0x31,
	CMD_WRITE_SECTORS_EXT = 0x34,
	CMD_WRITE_DMA_EXT = 0x35,
	CMD_READ_DMA = 0xC8,
	CMD_READ_DMA_NORETRY = 0xC9,
	CMD_WRITE_DMA = 0xCA,
	CMD_WRITE_DMA_NORETRY = 0xCB,
	CMD_STANDBY_IMMEDIATE = 0xE0,
	CMD_IDLE_IMMEDIATE = 0xE1,
	CMD_STANDBY = 0xE2,
	CMD_IDLE = 0xE3,
	CMD_CHECK_POWER_MODE = 0xE5,
	CMD_FLUSH_CACHE = 0xE7,
	CMD_FLUSH_CACHE_EXT = 0xEA,
	CMD_IDENTIFY = 0xEC,
	CMD_SET_FEATURES = 0xEF,
};

enum class Phase : u32
{
	Idle,
	// A command is being processed before the first data transfer
	Busy,
	PioIn,
	PioOut,
	Dma,
};

// The sector count and address registers keep their previous value, used by the 48-bit commands
struct Register
{
	u8 current;
	u8 previous;

	void write(u8 v) {
		previous = current;
		current = v;
	}
	void set(u8 v) {
		current = v;
		previous = 0;
	}
};

static struct
{
	Phase phase;
	Register count;
	Register lbaLow;
	Register lbaMid;
	Register lbaHigh;
	u8 device;
	u8 control;
	u8 features;
	u8 status;
	u8 error;
	u8 transferMode;
	bool irqPending;
	bool dma;			// current command uses DMA
	bool write;			// current command writes to the disk
	u64 position;		// in bytes, of the next data to read from or write to the disk
	u32 remaining;		// in bytes, not counting what is in the PIO buffer
	u32 bufferIndex;	// in 16-bit words
	u16 buffer[SECTOR_SIZE / 2];
} state;

static std::unique_ptr<DiskStorage> storage;
static u64 sectorCount;
static int schedId = -1;

static void closeStorage()
{
	storage.reset();
	sectorCount = 0;
}

static void openStorage(const std::string& path)
{
	closeStorage();
	if (path.empty())
		return;
	bool folder = false;
	try {
		folder = hostfs::storage().getFileInfo(path).isDirectory;
	} catch (const FlycastException& e) {
		ERROR_LOG(GDROM, "HDD: %s", e.what());
		return;
	}
	storage = folder ? openDiskFolder(path) : openDiskImage(path);
	if (storage == nullptr)
		return;
	sectorCount = storage->getSectorCount();
	NOTICE_LOG(GDROM, "HDD: %s %s: %d MB%s", folder ? "folder" : "image", path.c_str(), (int)(sectorCount / 2048),
			storage->isReadOnly() ? " (read only)" : "");
}

static bool readStorage(void *data, u32 size)
{
	if (!storage->read(state.position, data, size))
	{
		ERROR_LOG(GDROM, "HDD: read error at %llx", (unsigned long long)state.position);
		return false;
	}
	state.position += size;
	state.remaining -= size;
	return true;
}

static bool writeStorage(const void *data, u32 size)
{
	if (!storage->write(state.position, data, size))
	{
		ERROR_LOG(GDROM, "HDD: write error at %llx", (unsigned long long)state.position);
		return false;
	}
	state.position += size;
	state.remaining -= size;
	return true;
}

static void raiseInterrupt()
{
	state.irqPending = true;
	if ((state.control & CTL_NIEN) == 0)
		asic_RaiseInterrupt(holly_GDROM_CMD);
}

static void clearInterrupt()
{
	state.irqPending = false;
	asic_CancelInterrupt(holly_GDROM_CMD);
}

static void endCommand(u8 error = 0)
{
	state.phase = Phase::Idle;
	state.remaining = 0;
	state.error = error;
	state.status = ST_READY | (error != 0 ? ST_ERR : 0);
	raiseInterrupt();
}

// Make the current content of the PIO buffer available to the host
static void startPioIn()
{
	state.phase = Phase::PioIn;
	state.bufferIndex = 0;
	state.status = ST_READY | ST_DRQ;
	raiseInterrupt();
}

static void readNextSector()
{
	if (readStorage(state.buffer, SECTOR_SIZE))
		startPioIn();
	else
		endCommand(ER_UNC);
}

// Size of the next DMA block, limited by what is left to transfer on both sides
static u32 getDmaChunk()
{
	const u32 length = SB_GDLEN == 0 ? 0x02000000 : SB_GDLEN & ~0x1f;
	return std::min({ length - std::min(length, (u32)SB_GDLEND), state.remaining, DMA_CHUNK });
}

static int getDmaCycles()
{
	return std::max<int>(1, sh4CyclesForXfer(getDmaChunk(), DMA_RATE));
}

static int transferDma()
{
	// The host may stop the transfer, and resume it later for the same command
	if ((SB_GDST & 1) == 0 || (SB_GDEN & 1) == 0)
		return 0;
	if (state.write != (SB_GDDIR == 0))
	{
		WARN_LOG(GDROM, "HDD: wrong DMA direction");
		return 0;
	}

	alignas(4) static u8 data[DMA_CHUNK];
	const u32 size = getDmaChunk();
	bool success;
	if (state.write)
	{
		for (u32 i = 0; i < size; i += 4)
		{
			const u32 v = ReadMem32_nommu(SB_GDSTARD + i);
			memcpy(&data[i], &v, sizeof(v));
		}
		success = writeStorage(data, size);
	}
	else
	{
		success = readStorage(data, size);
		if (success)
			WriteMemBlock_nommu_ptr(SB_GDSTARD, (const u32 *)data, size);
	}
	if (!success)
	{
		endCommand(ER_UNC);
		return 0;
	}
	SB_GDSTARD += size;
	SB_GDLEND += size;

	if (state.remaining == 0)
		endCommand();
	if (SB_GDLEND == (SB_GDLEN == 0 ? 0x02000000 : SB_GDLEN & ~0x1f))
	{
		SB_GDST = 0;
		asic_RaiseInterrupt(holly_GDROM_DMA);
		return 0;
	}
	// If there is no more data, the DMA never completes, like on real hardware
	return state.phase == Phase::Dma ? getDmaCycles() : 0;
}

static int schedCallback(int tag, int cycles, int jitter, void *arg)
{
	switch (state.phase)
	{
	case Phase::Busy:
		if (!state.dma) {
			readNextSector();
			return 0;
		}
		state.phase = Phase::Dma;
		state.status = ST_READY | ST_DRQ;
		// The DMA may have been started before the command
		return (SB_GDST & 1) != 0 ? getDmaCycles() : 0;

	case Phase::Dma:
		return transferDma();

	default:
		return 0;
	}
}

static void startTransfer(bool ext, bool dma, bool write)
{
	u32 count;
	u64 lba;
	if (ext)
	{
		count = (state.count.previous << 8) | state.count.current;
		if (count == 0)
			count = 0x10000;
		lba = state.lbaLow.current | (state.lbaMid.current << 8) | (state.lbaHigh.current << 16)
			| ((u64)state.lbaLow.previous << 24) | ((u64)state.lbaMid.previous << 32) | ((u64)state.lbaHigh.previous << 40);
	}
	else
	{
		count = state.count.current == 0 ? 0x100 : state.count.current;
		lba = state.lbaLow.current;
		const u32 head = state.device & 0xf;
		const u32 cylinder = state.lbaMid.current | (state.lbaHigh.current << 8);
		if (state.device & DEV_LBA)
			lba |= (cylinder << 8) | (head << 24);
		else
			lba = ((u64)cylinder * HEADS + head) * SECTORS_PER_TRACK + lba - 1;
	}
	DEBUG_LOG(GDROM, "HDD: %s %s lba %llx count %x", dma ? "DMA" : "PIO", write ? "write" : "read", (unsigned long long)lba, count);
	if (lba >= sectorCount || count > sectorCount - lba)
	{
		WARN_LOG(GDROM, "HDD: invalid sector %llx count %x", (unsigned long long)lba, count);
		endCommand(ER_IDNF);
		return;
	}
	if (write && storage->isReadOnly())
	{
		endCommand(ER_ABRT);
		return;
	}
	state.position = lba * SECTOR_SIZE;
	state.remaining = count * SECTOR_SIZE;
	state.dma = dma;
	state.write = write;
	if (write && !dma)
	{
		// No interrupt for the first sector
		state.phase = Phase::PioOut;
		state.bufferIndex = 0;
		state.status = ST_READY | ST_DRQ;
	}
	else
	{
		state.phase = Phase::Busy;
		state.status = ST_BSY | ST_READY;
		sh4_sched_request(schedId, COMMAND_CYCLES);
	}
}

static void setString(u16 *dest, const char *s, size_t words)
{
	const size_t length = strlen(s);
	for (size_t i = 0; i < words; i++)
	{
		const u8 c1 = i * 2 < length ? s[i * 2] : ' ';
		const u8 c2 = i * 2 + 1 < length ? s[i * 2 + 1] : ' ';
		dest[i] = (c1 << 8) | c2;
	}
}

static void identify()
{
	u16 *id = state.buffer;
	memset(id, 0, sizeof(state.buffer));
	const u32 cylinders = std::min<u64>(sectorCount / (HEADS * SECTORS_PER_TRACK), 16383);
	const u32 lba28 = std::min(sectorCount, MAX_LBA28);

	id[0] = 0x0040;		// fixed disk
	id[1] = cylinders;
	id[3] = HEADS;
	id[6] = SECTORS_PER_TRACK;
	setString(&id[10], "FC00000001", 10);
	setString(&id[23], "1.0", 4);
	setString(&id[27], "FLYCAST HARD DISK", 20);
	id[47] = 0x8000;	// no multiple sector commands
	id[49] = 0x0b00;	// IORDY, LBA, DMA
	id[50] = 0x4000;
	id[53] = 0x0002;	// words 64-70 are valid
	id[60] = (u16)lba28;
	id[61] = lba28 >> 16;
	id[63] = 0x0007;	// multiword DMA modes 0-2
	if (state.transferMode & 0x20)
		id[63] |= 0x100 << (state.transferMode & 7);
	id[64] = 0x0003;	// PIO modes 3-4
	id[65] = id[66] = id[67] = id[68] = 120;	// cycle times (ns)
	id[80] = 0x007e;	// ATA-1 to ATA-6
	id[82] = 0x4000;	// NOP
	id[83] = 0x7400;	// FLUSH CACHE (EXT), 48-bit addresses
	id[84] = 0x4000;
	id[85] = id[82];
	id[86] = id[83] & 0x3fff;
	id[87] = id[84];
	for (int i = 0; i < 4; i++)
		id[100 + i] = (u16)(sectorCount >> (i * 16));
	id[255] = 0x00a5;
	u8 sum = 0;
	for (u16 word : state.buffer)
		sum += (word & 0xff) + (word >> 8);
	id[255] |= (u8)-sum << 8;

	state.remaining = 0;
	startPioIn();
}

static void setFeatures()
{
	if (state.features != 3)
	{
		INFO_LOG(GDROM, "HDD: unsupported feature %x", state.features);
		endCommand(ER_ABRT);
		return;
	}
	// Transfer mode: default PIO, PIO 0-4 or multiword DMA 0-2
	const u8 mode = state.count.current;
	if (mode <= 1 || (mode >= 0x08 && mode <= 0x0c) || (mode >= 0x20 && mode <= 0x22))
	{
		// The PIO and DMA modes are independent
		if (mode & 0x20)
			state.transferMode = mode;
		endCommand();
	}
	else {
		endCommand(ER_ABRT);
	}
}

static void startCommand(u8 command)
{
	// This also aborts the current command, if any
	sh4_sched_request(schedId, -1);
	clearInterrupt();
	state.phase = Phase::Idle;
	state.remaining = 0;
	state.error = 0;
	state.status = ST_READY;

	switch (command)
	{
	case CMD_READ_SECTORS:
	case CMD_READ_SECTORS_NORETRY:
		startTransfer(false, false, false);
		break;
	case CMD_READ_SECTORS_EXT:
		startTransfer(true, false, false);
		break;
	case CMD_READ_DMA:
	case CMD_READ_DMA_NORETRY:
		startTransfer(false, true, false);
		break;
	case CMD_READ_DMA_EXT:
		startTransfer(true, true, false);
		break;
	case CMD_WRITE_SECTORS:
	case CMD_WRITE_SECTORS_NORETRY:
		startTransfer(false, false, true);
		break;
	case CMD_WRITE_SECTORS_EXT:
		startTransfer(true, false, true);
		break;
	case CMD_WRITE_DMA:
	case CMD_WRITE_DMA_NORETRY:
		startTransfer(false, true, true);
		break;
	case CMD_WRITE_DMA_EXT:
		startTransfer(true, true, true);
		break;

	case CMD_IDENTIFY:
		identify();
		break;
	case CMD_SET_FEATURES:
		setFeatures();
		break;

	case CMD_FLUSH_CACHE:
	case CMD_FLUSH_CACHE_EXT:
		endCommand(storage->flush() ? 0 : ER_ABRT);
		break;
	case CMD_CHECK_POWER_MODE:
		state.count.set(0xff);	// active
		endCommand();
		break;
	case CMD_STANDBY_IMMEDIATE:
	case CMD_IDLE_IMMEDIATE:
	case CMD_STANDBY:
	case CMD_IDLE:
		endCommand();
		break;

	default:
		INFO_LOG(GDROM, "HDD: unsupported command %x", command);
		[[fallthrough]];
	case CMD_NOP:
		endCommand(ER_ABRT);
		break;
	}
}

static void resetDrive()
{
	if (schedId != -1)
		sh4_sched_request(schedId, -1);
	state = {};
	state.status = ST_READY;
	state.error = 1;		// diagnostics passed
	// ATA drive signature
	state.count.set(1);
	state.lbaLow.set(1);
}

static void writeControl(u8 data)
{
	const u8 previous = state.control;
	if ((data & CTL_SRST) != 0)
	{
		const u8 device = state.device;
		resetDrive();
		state.device = device & DEV_SLAVE;
		state.status = ST_BSY;
	}
	else if ((previous & CTL_SRST) != 0) {
		state.status = ST_READY;
	}
	state.control = data;

	if ((data & CTL_NIEN) != 0)
		asic_CancelInterrupt(holly_GDROM_CMD);
	else if ((previous & CTL_NIEN) != 0 && state.irqPending)
		asic_RaiseInterrupt(holly_GDROM_CMD);
}

static u16 readData()
{
	if (state.phase != Phase::PioIn)
	{
		INFO_LOG(GDROM, "HDD: unexpected data read");
		return 0;
	}
	const u16 data = state.buffer[state.bufferIndex++];
	if (state.bufferIndex == std::size(state.buffer))
	{
		if (state.remaining != 0) {
			readNextSector();
		}
		else {
			state.phase = Phase::Idle;
			state.status = ST_READY;
		}
	}
	return data;
}

static void writeData(u16 data)
{
	if (state.phase != Phase::PioOut)
	{
		INFO_LOG(GDROM, "HDD: unexpected data write");
		return;
	}
	state.buffer[state.bufferIndex++] = data;
	if (state.bufferIndex == std::size(state.buffer))
	{
		state.bufferIndex = 0;
		if (!writeStorage(state.buffer, SECTOR_SIZE))
			endCommand(ER_UNC);
		else if (state.remaining == 0)
			endCommand();
		else
			raiseInterrupt();
	}
}

bool isPresent() {
	return storage != nullptr;
}

bool isSelected() {
	return isPresent() && (state.device & DEV_SLAVE) != 0;
}

void selectDrive(u8 data) {
	state.device = data;
}

u32 readRegister(u32 addr, u32 size)
{
	switch (addr)
	{
	case GD_DATA:
		return readData();
	case GD_ERROR_Read:
		return state.error;
	case GD_SECTCNT_Write:
		return state.count.current;
	case GD_SECTNUM:
		return state.lbaLow.current;
	case GD_BYCTLLO:
		return state.lbaMid.current;
	case GD_BYCTLHI:
		return state.lbaHigh.current;
	case GD_DRVSEL:
		return state.device | 0xa0;
	case GD_STATUS_Read:
		clearInterrupt();
		return state.status;
	case GD_ALTSTAT_Read:
		return state.status;
	default:
		INFO_LOG(GDROM, "HDD: unhandled read from %x size %d", addr, size);
		return 0;
	}
}

void writeRegister(u32 addr, u32 data, u32 size)
{
	switch (addr)
	{
	case GD_DATA:
		writeData(data);
		break;
	case GD_FEATURES_Write:
		state.features = data;
		break;
	case GD_SECTCNT_Write:
		state.count.write(data);
		break;
	case GD_SECTNUM:
		state.lbaLow.write(data);
		break;
	case GD_BYCTLLO:
		state.lbaMid.write(data);
		break;
	case GD_BYCTLHI:
		state.lbaHigh.write(data);
		break;
	case GD_COMMAND_Write:
		startCommand(data);
		break;
	case GD_DEVCTRL_Write:
		writeControl(data);
		break;
	default:
		INFO_LOG(GDROM, "HDD: unhandled write to %x: %x size %d", addr, data, size);
		break;
	}
}

void startDma()
{
	// Otherwise wait for a DMA command
	if (state.phase == Phase::Dma)
		sh4_sched_request(schedId, getDmaCycles());
}

void init()
{
	schedId = sh4_sched_register(0, schedCallback);
	if (settings.platform.isConsole())
		openStorage(config::HardDiskPath);
	resetDrive();
}

void term()
{
	closeStorage();
	sh4_sched_unregister(schedId);
	schedId = -1;
}

void reset() {
	resetDrive();
}

void serialize(Serializer& ser)
{
	ser << isPresent();
	if (!isPresent())
		return;
	ser << state;
	sh4_sched_serialize(ser, schedId);
}

void deserialize(Deserializer& deser)
{
	resetDrive();
	if (deser.version() < Deserializer::V63)
		return;
	bool present;
	deser >> present;
	if (!present)
		return;
	deser >> state;
	sh4_sched_deserialize(deser, schedId);
	if (state.bufferIndex >= std::size(state.buffer) || state.remaining % 32 != 0)
		throw Deserializer::Exception("Invalid hard disk state");
	if (!isPresent()
			|| state.position + state.remaining > sectorCount * SECTOR_SIZE)
		// The disk has been removed or replaced
		resetDrive();
}

}
