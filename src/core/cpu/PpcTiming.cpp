/*
 * BeBox emulator - PowerPC 603/603e: how long instructions, cache misses
 * and bus accesses take (Config::ticksPerBusClock).
 * Copyright 2026, the BeBox emulator authors. MIT License.
 *
 * Not a cycle exact pipeline: an instruction takes one cycle, as without
 * real timing, plus what a slow one takes longer on average. The caches
 * have the size, ways and lines of the processor's and replace the least
 * recently used line, but keep tags only: the data always come from memory.
 * The 603 knows no shared lines (its caches are "MEI"): a line that one
 * processor loads leaves the other one's data cache.
 */
#include "PpcCpu.h"

namespace bebox {

namespace {

// Bus clocks (33 MHz). The memory delivers a line's four doublewords after
// about 5, 2, 2 and 2 clocks. The processor goes on with the first, but
// mostly needs the rest of the line or the bus soon after.
const u32 kLineFill = 11;
const u32 kLineWriteBack = 8;
const u32 kBoardAccess = 6;			// the BeBox's own registers
const u32 kPciWrite = 8;			// one transaction each, no bursts
const u32 kPciRead = 20;
const u32 kPciSecondWord = 1;		// of a doubleword
const u32 kIsaAccess = 20;			// 0.6 us

const u32 kIoBase = 0x80000000;		// PCI and ISA ports
const u32 kIoEnd = 0xc0000000;
const u32 kIsaPorts = 0x1000;

const u8 kSpecial = 0xff;			// PpcCpu::kSpecialCost

struct CostTables {
	u8 primary[64] = {};
	u8 op19[1024] = {};
	u8 op31[1024] = {};
	u8 op59[32] = {};
	u8 op63[32] = {};

	CostTables(bool is603e)
	{
		u8 divide = is603e ? 19 : 36;
		primary[7] = 1;							// mulli
		primary[17] = 2;						// sc
		primary[19] = primary[31] = kSpecial;
		primary[46] = primary[47] = kSpecial;	// lmw, stmw
		primary[59] = primary[63] = kSpecial;
		op19[50] = 2;							// rfi
		op19[150] = 3;							// isync
		op31[235] = op31[235 | 512] = 2;		// mullw
		op31[75] = op31[11] = 3;				// mulhw, mulhwu
		op31[491] = op31[491 | 512] = divide;	// divw
		op31[459] = op31[459 | 512] = divide;	// divwu
		op31[146] = op31[467] = 1;				// mtmsr, mtspr
		op31[210] = op31[242] = 1;				// mtsr, mtsrin
		op31[595] = op31[659] = 2;				// mfsr, mfsrin
		op31[150] = 7;							// stwcx.
		op31[306] = 2;							// tlbie
		op31[978] = op31[1010] = 1;				// tlbld, tlbli
		op31[598] = 8;							// sync
		op31[597] = op31[725] = kSpecial;		// lswi, stswi
		op31[533] = op31[661] = 5;				// lswx, stswx
		op31[1014] = 9;							// dcbz
		op31[86] = op31[54] = op31[470] = 1;	// dcbf, dcbst, dcbi
		op31[982] = 2;							// icbi
		// Floating point: a double precision product keeps the unit busy
		// for a second cycle. Waiting for operands (results take 3 or 4
		// cycles) is not counted: with it, BeRometer's kind of code came
		// out slower than on a real BeBox.
		op59[18] = op59[24] = 17;				// fdivs, fres
		op63[18] = 32;							// fdiv
		op63[25] = 1;							// fmul
		for (int i = 28; i < 32; i++)			// multiply-add
			op63[i] = 1;
	}
};

const CostTables kCosts603(false);
const CostTables kCosts603e(true);

}	// namespace


void
PpcCpu::_ResetTiming()
{
	for (int set = 0; set < kCacheSets; set++) {
		for (int way = 0; way < kCacheWays; way++) {
			fDataTags.way[set][way].store(0, std::memory_order_relaxed);
			fFetchTags.way[set][way].store(0, std::memory_order_relaxed);
		}
	}
	fFetchLine = kInvalidTag;
	fPrimaryCosts = (fConfig.model == kPpc603e ? kCosts603e : kCosts603)
		.primary;
}


// The cycles an instruction takes besides the first, for the primary
// opcodes that kSpecialCost marks.
u32
PpcCpu::_ExtraCycles(u32 i) const
{
	const CostTables& costs = fConfig.model == kPpc603e ? kCosts603e
		: kCosts603;
	u32 cost;
	switch (i >> 26) {
		case 19:
			return costs.op19[(i >> 1) & 0x3ff];
		case 31:
			cost = costs.op31[(i >> 1) & 0x3ff];
			if (cost == kSpecial) {
				u32 bytes = (i >> 11) & 31;
				return ((bytes == 0 ? 32 : bytes) + 3) / 4 + 1;
			}
			return cost;
		case 59:
			return costs.op59[(i >> 1) & 31];
		case 63:
			return costs.op63[(i >> 1) & 31];
	}
	return 32 - ((i >> 21) & 31) + 1;		// lmw, stmw
}


// Looks a line up and makes it the most recently used. On a miss it takes
// the place of the oldest; that one goes back to memory first if
// it was modified. So does the line itself if the other processor has it
// modified.
// In threaded mode the other processor may take a line out meanwhile. The
// tags may then miss a line or keep one too long, which only changes the
// time a later access takes.
bool
PpcCpu::_CacheAccess(CacheTags& cache, u32 line, bool store)
{
	std::atomic<u32>* ways = cache.way[(line >> 5) & (kCacheSets - 1)];
	int count = fConfig.model == kPpc603e ? kCacheWays : 2;
	u32 wanted = line | 1;
	u32 entry = wanted;
	int hit = 0;
	for (; hit < count; hit++) {
		u32 tag = ways[hit].load(std::memory_order_relaxed);
		if ((tag & ~2u) == wanted) {
			entry = tag;
			break;
		}
	}
	bool found = hit < count;
	if (!found) {
		hit = count - 1;
		if ((ways[hit].load(std::memory_order_relaxed) & 2) != 0)
			fNow += kLineWriteBack * fConfig.ticksPerBusClock;
		if (&cache == &fDataTags && fCachePeer != nullptr
			&& fCachePeer->_DropLine(line)) {
			fNow += kLineWriteBack * fConfig.ticksPerBusClock;
		}
	}
	for (; hit > 0; hit--) {
		ways[hit].store(ways[hit - 1].load(std::memory_order_relaxed),
			std::memory_order_relaxed);
	}
	ways[0].store(entry | (store ? 2 : 0), std::memory_order_relaxed);
	return found;
}


// Takes a line out of the data cache. Returns whether it was modified.
bool
PpcCpu::_DropLine(u32 line)
{
	std::atomic<u32>* ways = fDataTags.way[(line >> 5) & (kCacheSets - 1)];
	for (int i = 0; i < kCacheWays; i++) {
		u32 tag = ways[i].load(std::memory_order_relaxed);
		if ((tag & ~2u) != (line | 1))
			continue;
		for (; i < kCacheWays - 1; i++) {
			ways[i].store(ways[i + 1].load(std::memory_order_relaxed),
				std::memory_order_relaxed);
		}
		ways[kCacheWays - 1].store(0, std::memory_order_relaxed);
		return (tag & 2) != 0;
	}
	return false;
}


void
PpcCpu::_TimeFetch(u32 pa)
{
	if ((fHid0 & HID0_ICE) == 0 || pa >= kIoBase)
		return;
	if (!_CacheAccess(fFetchTags, pa & ~31u, false))
		fNow += kLineFill * fConfig.ticksPerBusClock;
}


// A load or store that did not hit the most recently used line of its set.
void
PpcCpu::_TimeData(u32 pa, int size, bool store)
{
	if (pa >= kIoBase) {
		u32 clocks;
		u32 port = pa - kIoBase;
		if (pa < kIoEnd && port < kIsaPorts
			&& (port < 0x3b0 || port >= 0x3e0)) {
			clocks = kIsaAccess;
		} else {
			clocks = store ? kPciWrite : kPciRead;
			if (size == 8)
				clocks += kPciSecondWord;
		}
		fNow += clocks * fConfig.ticksPerBusClock;
		return;
	}
	if (fBus.PageSnapshot(pa).read == nullptr) {
		fNow += kBoardAccess * fConfig.ticksPerBusClock;
		return;
	}
	// With the cache off (the boot ROM's memory test) accesses take no
	// extra time: that test's length was measured.
	if ((fHid0 & HID0_DCE) == 0)
		return;
	if (!_CacheAccess(fDataTags, pa & ~31u, store))
		fNow += kLineFill * fConfig.ticksPerBusClock;
}


// dcbz makes a line without reading it.
void
PpcCpu::TimeDcbz(u32 pa)
{
	if (fConfig.ticksPerBusClock != 0 && pa < kIoBase
		&& (fHid0 & HID0_DCE) != 0)
		_CacheAccess(fDataTags, pa & ~31u, true);
}


// dcbf, dcbi and (keeping the line) dcbst: a modified line goes to memory.
void
PpcCpu::TimeFlushLine(u32 pa, bool keep)
{
	if (fConfig.ticksPerBusClock == 0)
		return;
	if (!keep) {
		if (_DropLine(pa & ~31u))
			fNow += kLineWriteBack * fConfig.ticksPerBusClock;
		return;
	}
	std::atomic<u32>* ways = fDataTags.way[(pa >> 5) & (kCacheSets - 1)];
	for (int i = 0; i < kCacheWays; i++) {
		if (ways[i].load(std::memory_order_relaxed) != ((pa & ~31u) | 3))
			continue;
		fNow += kLineWriteBack * fConfig.ticksPerBusClock;
		ways[i].store((pa & ~31u) | 1, std::memory_order_relaxed);
		return;
	}
}

}	// namespace bebox
