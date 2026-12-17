//
//   Copyright (C) 2007 by sinamas <sinamas at users.sourceforge.net>
//
//   This program is free software; you can redistribute it and/or modify
//   it under the terms of the GNU General Public License version 2 as
//   published by the Free Software Foundation.
//
//   This program is distributed in the hope that it will be useful,
//   but WITHOUT ANY WARRANTY; without even the implied warranty of
//   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//   GNU General Public License version 2 for more details.
//
//   You should have received a copy of the GNU General Public License
//   version 2 along with this program; if not, write to the
//   Free Software Foundation, Inc.,
//   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
//

#include "channel3.h"
#include "../savestate.h"
#include <algorithm>
#include <cstring>

static inline unsigned toPeriod(unsigned nr3, unsigned nr4) {
	return 0x800 - ((nr4 << 8 & 0x700) | nr3);
}

/* At a period of 2 or less the wave steps at 1 MHz or faster and repeats at 32.8 kHz or faster
 * (65536 / period Hz), above the 16.4 kHz output Nyquist. Bionic Commando: Elite Forces keeps
 * channel 3 at period 1 (up to 2 million steps a second). Within one update the registers and wave RAM
 * are fixed (every write first brings the sound up to date), so any window one whole wave long
 * (32 * period cycles) holds exactly the sum of all 32 samples, whatever its phase. The output is written
 * as such whole-wave block averages with the remainder carried (block_average.h); only the last, partial
 * block of an update uses the average share. Position, buffer and timing advance exactly. The resampler
 * cannot remove a wave at an exact multiple of its 32768 Hz rate: stepped through it, the wave folds
 * down to a false low-frequency level (68% too high for a 65.5 kHz wave, tests/gb_wave). Tests build
 * with BB_GB_WAVE_EXACT to compare. */
#ifdef BB_GB_WAVE_EXACT
enum { ultrasonic_period = 0 };
#else
enum { ultrasonic_period = 2 };
#endif

namespace gambatte {

void Channel3::updateUltrasonic(uint_least32_t *buf, unsigned long const outBase, unsigned long const cycles) {
	unsigned long const endCycles = cycleCounter_ + cycles;
	unsigned long const period = toPeriod(nr3_, nr4_);
	unsigned long const block = 32 * period;  // one whole wave
	unsigned sum = 0;
	for (unsigned i = 0; i < sizeof waveRam_; ++i)
		sum += (waveRam_[i] >> 4 >> rshift_) + ((waveRam_[i] & 0xF) >> rshift_);

	for (;;) {
		unsigned long const nextMajorEvent = std::min(lengthCounter_.counter(), endCycles);
		while (cycleCounter_ < nextMajorEvent) {
			if (!master_ || waveCounter_ > cycleCounter_ + period) {
				/* No fetch within one step: after a trigger (period + 3 cycles), after a frequency write
				 * without trigger (the old countdown runs on), or while stopped. The exact path holds the
				 * current sample until the next fetch; so does this. */
				unsigned long const holdEnd = std::min(waveCounter_, nextMajorEvent);
				unsigned long const out = (master_ ? waveSample() * 2 - 15ul : 0 - 15ul) * outBase;
				if (out != prevOut_) {
					*buf += out - prevOut_;
					prevOut_ = out;
				}
				average_.reset();
				buf += holdEnd - cycleCounter_;
				cycleCounter_ = holdEnd;
				updateWaveCounter(cycleCounter_);
				continue;
			}
			unsigned long const len = std::min(block, nextMajorEvent - cycleCounter_);
			/* (sample * 2 - 15) + 15 = 2 * sample over len cycles of the repeating wave is 2 * sum * len / 32:
			 * passed with the cycles counted in 32nds so no fraction is dropped on a partial block. */
			average_.emit(buf, outBase, long(2 * sum * len), long(32 * len), prevOut_);
			buf += len;
			cycleCounter_ += len;
		}
		updateWaveCounter(cycleCounter_);

		if (lengthCounter_.counter() == nextMajorEvent) {
			lengthCounter_.event();
		} else
			break;
	}
}

Channel3::Channel3()
: disableMaster_(master_, waveCounter_)
, lengthCounter_(disableMaster_, 0xFF)
, cycleCounter_(0)
, soMask_(0)
, prevOut_(0)
, waveCounter_(SoundUnit::counter_disabled)
, lastReadTime_(0)
, nr0_(0)
, nr3_(0)
, nr4_(0)
, wavePos_(0)
, rshift_(4)
, sampleBuf_(0)
, master_(false)
, cgb_(false)
{
}

void Channel3::setNr0(unsigned data) {
	nr0_ = data & 0x80;

	if (!(data & 0x80))
		disableMaster_();
}

void Channel3::setNr2(unsigned data) {
	rshift_ = (data >> 5 & 3U) - 1;
	if (rshift_ > 3)
		rshift_ = 4;
}

void Channel3::setNr4(unsigned const data) {
	lengthCounter_.nr4Change(nr4_, data, cycleCounter_);
	nr4_ = data & 0x7F;

	if (data & nr0_/* & 0x80*/) {
		if (!cgb_ && waveCounter_ == cycleCounter_ + 1) {
			unsigned const pos = ((wavePos_ + 1) & 0x1F) >> 1;

			if (pos < 4)
				waveRam_[0] = waveRam_[pos];
			else
				std::memcpy(waveRam_, waveRam_ + (pos & ~3), 4);
		}

		// A trigger keeps the last fetched sample even if the channel
		// stopped. Preserve it when the position resets to the high nibble.
		if (wavePos_ & 1)
			sampleBuf_ = (sampleBuf_ & 0x0F) * 0x11;

		master_ = true;
		wavePos_ = 0;
		lastReadTime_ = waveCounter_ = cycleCounter_ + toPeriod(nr3_, data) + 3;
	}
}

void Channel3::setSo(unsigned long soMask) {
	soMask_ = soMask;
}

void Channel3::reset() {
	average_.reset();
	// cycleCounter >> 12 & 7 represents the frame sequencer position.
	cycleCounter_ &= 0xFFF;
	cycleCounter_ += ~(cycleCounter_ + 2) << 1 & 0x1000;

	sampleBuf_ = 0;
}

void Channel3::init(bool cgb) {
	cgb_ = cgb;
}

void Channel3::setStatePtrs(SaveState &state) {
	state.spu.ch3.waveRam.set(waveRam_, sizeof waveRam_);
}

void Channel3::saveState(SaveState &state) const {
	state.spu.out3.prevOut = prevOut_;
	state.spu.out3.avgResidual = static_cast<unsigned long>(average_.residual());
	state.spu.out3.avgOutBase = average_.outBase();
	lengthCounter_.saveState(state.spu.ch3.lcounter);

	state.spu.ch3.waveCounter = waveCounter_;
	state.spu.ch3.lastReadTime = lastReadTime_;
	state.spu.ch3.nr3 = nr3_;
	state.spu.ch3.nr4 = nr4_;
	state.spu.ch3.wavePos = wavePos_;
	state.spu.ch3.sampleBuf = sampleBuf_;
	state.spu.ch3.master = master_;
}

void Channel3::loadState(SaveState const &state) {
	average_.restore(state.spu.out3.avgResidual, state.spu.out3.avgOutBase);
	prevOut_ = state.spu.out3.prevOut;
	lengthCounter_.loadState(state.spu.ch3.lcounter, state.spu.cycleCounter);

	cycleCounter_ = state.spu.cycleCounter;
	waveCounter_ = std::max(state.spu.ch3.waveCounter, state.spu.cycleCounter);
	lastReadTime_ = state.spu.ch3.lastReadTime;
	nr3_ = state.spu.ch3.nr3;
	nr4_ = state.spu.ch3.nr4;
	wavePos_ = state.spu.ch3.wavePos & 0x1F;
	sampleBuf_ = state.spu.ch3.sampleBuf;
	master_ = state.spu.ch3.master;

	nr0_ = state.mem.ioamhram.get()[0x11A] & 0x80;
	setNr2(state.mem.ioamhram.get()[0x11C]);
}

void Channel3::updateWaveCounter(unsigned long const cc) {
	if (cc >= waveCounter_) {
		unsigned const period = toPeriod(nr3_, nr4_);
		unsigned long const periods = (cc - waveCounter_) / period;

		lastReadTime_ = waveCounter_ + periods * period;
		waveCounter_ = lastReadTime_ + period;

		wavePos_ += periods + 1;
		wavePos_ &= 0x1F;

		sampleBuf_ = waveRam_[wavePos_ >> 1];
	}
}

void Channel3::update(uint_least32_t *buf, unsigned long const soBaseVol, unsigned long cycles) {
	unsigned long const outBase = nr0_/* & 0x80*/ ? soBaseVol & soMask_ : 0;

	if (outBase && rshift_ != 4 && toPeriod(nr3_, nr4_) <= ultrasonic_period) {
		updateUltrasonic(buf, outBase, cycles);
	} else if (outBase && rshift_ != 4) {
		average_.reset();  // a remainder never outlives the fast path
		unsigned long const endCycles = cycleCounter_ + cycles;

		for (;;) {
			unsigned long const nextMajorEvent =
				std::min(lengthCounter_.counter(), endCycles);
			unsigned long out = master_
				? waveSample() * 2 - 15ul
				: 0 - 15ul;
			out *= outBase;

			while (waveCounter_ <= nextMajorEvent) {
				*buf += out - prevOut_;
				prevOut_ = out;
				buf += waveCounter_ - cycleCounter_;
				cycleCounter_ = waveCounter_;

				lastReadTime_ = waveCounter_;
				waveCounter_ += toPeriod(nr3_, nr4_);
				++wavePos_;
				wavePos_ &= 0x1F;
				sampleBuf_ = waveRam_[wavePos_ >> 1];
				out = waveSample() * 2 - 15ul;
				out *= outBase;
			}

			if (cycleCounter_ < nextMajorEvent) {
				*buf += out - prevOut_;
				prevOut_ = out;
				buf += nextMajorEvent - cycleCounter_;
				cycleCounter_ = nextMajorEvent;
			}

			if (lengthCounter_.counter() == nextMajorEvent) {
				lengthCounter_.event();
			} else
				break;
		}
	} else {
		average_.reset();
		unsigned long const out = outBase * (0 - 15ul);
		*buf += out - prevOut_;
		prevOut_ = out;
		cycleCounter_ += cycles;

		while (lengthCounter_.counter() <= cycleCounter_) {
			updateWaveCounter(lengthCounter_.counter());
			lengthCounter_.event();
		}

		updateWaveCounter(cycleCounter_);
	}

	if (cycleCounter_ >= SoundUnit::counter_max) {
		lengthCounter_.resetCounters(cycleCounter_);

		if (waveCounter_ != SoundUnit::counter_disabled)
			waveCounter_ -= SoundUnit::counter_max;

		lastReadTime_ -= SoundUnit::counter_max;
		cycleCounter_ -= SoundUnit::counter_max;
	}
}

}
