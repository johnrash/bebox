/*
 * BeBox emulator - how long a hard disk of 1996 takes for a transfer.
 * Copyright 2026, the BeBox emulator authors. MIT License.
 *
 * A 1 GB drive like the Quantum Fireball 1080S: 5400 rpm, about 12 ms for
 * an average seek, 4.6 MB/s from a track. The next track starts a head switch
 * later on the platter, which makes it 3.9 MB/s. The head stays where the last
 * transfer ended and the platter turns with emulated time. The drive reads
 * ahead into its buffer (a read that goes on where the last one ended finds
 * its data there or on the way) and writes through: a write that comes too
 * late for the next sector waits for a turn.
 */
#ifndef BEBOX_DISK_TIMING_H
#define BEBOX_DISK_TIMING_H

#include "../Types.h"

#include <algorithm>
#include <cmath>

namespace bebox {

class DiskTiming {
public:
	// Off (no time at all) until a tick rate is set.
			void				Enable(u64 ticksPerSecond)
									{ fTicksPerSecond = ticksPerSecond; }
			bool				IsEnabled() const
									{ return fTicksPerSecond != 0; }

			// Ticks from 'now' until the drive is done with the sectors
			// (512 bytes) from 'lba' on; 'total' is the disk's size.
			// 'goesOn': part of the last command, not a new one.
			u64					Transfer(u64 now, u64 lba, u32 count,
									bool write, u64 total,
									bool goesOn = false)
	{
		if (fTicksPerSecond == 0)
			return 0;
		double start = now / (double)fTicksPerSecond;
		double sector = kTurn / kSectorsPerTrack;
		double command = goesOn ? 0 : kCommand;
		double ready = start + command;
		double done;
		if (!write && fReading && lba == fNext) {
			// The drive went on reading, up to its buffer's size.
			double ahead = std::min((double)kBufferSectors,
				std::max(0.0, (start - fEnd) / sector));
			done = ready + std::max(0.0, _Span(lba, count) - ahead) * sector;
		} else {
			if (lba != fNext) {
				u64 distance = lba > fNext ? lba - fNext : fNext - lba;
				if (distance >= kSectorsPerTrack) {
					ready += kShortSeek + kLongSeek * std::sqrt(
						std::min(1.0, distance
							/ (double)std::max<u64>(1, total)));
				}
			}
			double angle = std::fmod(ready / sector, kSectorsPerTrack);
			double wait = std::fmod(_Span(0, lba), kSectorsPerTrack) - angle;
			if (wait < 0)
				wait += kSectorsPerTrack;
			done = ready + (wait + _Span(lba, count)) * sector;
		}
		// not faster than the bus
		done = std::max(done, start + command + count * kBusSector);
		fNext = lba + count;
		fEnd = done;
		fReading = !write;
		return (u64)((done - start) * fTicksPerSecond);
	}

private:
			// Sectors that pass under the head from 'lba' on, with the ones
			// that go by at each change of the track.
	static	double				_Span(u64 lba, u64 count)
	{
		return (double)(count + ((lba + count) / kSectorsPerTrack
			- lba / kSectorsPerTrack) * kTrackSkew);
	}

	static constexpr double		kTurn = 60.0 / 5400;
	static constexpr double		kCommand = 0.001;
	static constexpr double		kShortSeek = 0.002;
	static constexpr double		kLongSeek = 0.0175;
	static constexpr double		kBusSector = 512 / 10e6;
	static const u32			kSectorsPerTrack = 100;
	static const u32			kTrackSkew = 18;	// 2 ms
	static const u32			kBufferSectors = 256;

			u64					fTicksPerSecond = 0;
			u64					fNext = 0;		// sector under the head
			double				fEnd = 0;		// when it got there
			bool				fReading = false;
};

}	// namespace bebox

#endif	// BEBOX_DISK_TIMING_H
