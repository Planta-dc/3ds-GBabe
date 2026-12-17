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

#include "channel4.h"
#include "../savestate.h"
#include <algorithm>

static unsigned long toPeriod(unsigned const nr3) {
	unsigned s = (nr3 >> 4) + 3;
	unsigned r = nr3 & 7;

	if (!r) {
		r = 1;
		--s;
	}

	return r << s;
}

/* Noise clocked every 8 cycles or faster (262 kHz and up; Shantae uses 524 kHz, Bionic Commando
 * 262 kHz) is played as aligned 32-cycle block averages with the remainder carried (block_average.h):
 * at most one output change per block instead of one per toggle. The generator steps exactly. The
 * block acts as a 15-microsecond box filter: -0.65 dB at 14 kHz, inside the resampler's own roll-off.
 * Tests build with BB_GB_NOISE_EXACT. */
#ifdef BB_GB_NOISE_EXACT
enum { noise_binned_period = 0 };
#else
enum { noise_binned_period = 8 };
#endif

namespace gambatte {

Channel4::Lfsr::Lfsr()
: backupCounter_(counter_disabled)
, reg_(0x7FFF)
, nr3_(0)
, master_(false)
{
}

void Channel4::Lfsr::updateBackupCounter(unsigned long const cc) {
	if (backupCounter_ <= cc) {
		unsigned long const period = toPeriod(nr3_);
		unsigned long periods = (cc - backupCounter_) / period + 1;
		backupCounter_ += periods * period;

		if (master_ && nr3_ < 0xE0) {
			if (nr3_ & 8) {
				while (periods > 6) {
					unsigned const xored = (reg_ << 1 ^ reg_) & 0x7E;
					reg_ = (reg_ >> 6 & ~0x7E) | xored | xored << 8;
					periods -= 6;
				}

				unsigned const xored = ((reg_ ^ reg_ >> 1) << (7 - periods)) & 0x7F;
				reg_ = (reg_ >> periods & ~(0x80 - (0x80 >> periods))) | xored | xored << 8;
			} else {
				while (periods > 15) {
					reg_ = reg_ ^ reg_ >> 1;
					periods -= 15;
				}

				reg_ = reg_ >> periods | (((reg_ ^ reg_ >> 1) << (15 - periods)) & 0x7FFF);
			}
		}
	}
}

void Channel4::Lfsr::reviveCounter(unsigned long cc) {
	updateBackupCounter(cc);
	counter_ = backupCounter_;
}

inline void Channel4::Lfsr::event() {
	if (nr3_ < 0xE0) {
		unsigned const shifted = reg_ >> 1;
		unsigned const xored = (reg_ ^ shifted) & 1;
		reg_ = shifted | xored << 14;

		if (nr3_ & 8)
			reg_ = (reg_ & ~0x40) | xored << 6;
	}

	counter_ += toPeriod(nr3_);
	backupCounter_ = counter_;
}

uint_least32_t *Channel4::Lfsr::render(uint_least32_t *buf, unsigned long low,
		unsigned long high, unsigned long until, unsigned long &clock, unsigned long &previous) {
	if (counter_ > until)
		return buf;

	const unsigned long period = toPeriod(nr3_);
	const bool clocksLfsr = nr3_ < 0xE0;
	const unsigned feedbackMask = nr3_ & 8 ? 0x4040 : 0x4000;
	unsigned reg = reg_;
	unsigned long next = counter_;
	do {
		const unsigned long output = reg & 1 ? low : high;
		if (output != previous)
			*buf += output - previous;
		previous = output;
		buf += next - clock;
		clock = next;
		next += period;
		if (clocksLfsr) {
			const unsigned bit = (reg ^ (reg >> 1)) & 1;
			reg = (reg >> 1 & ~feedbackMask) | (0u - bit & feedbackMask);
		}
	} while (next <= until);
	reg_ = reg;
	counter_ = backupCounter_ = next;
	return buf;
}

bool Channel4::Lfsr::ultrasonic() const {
	return nr3_ < 0xE0 && toPeriod(nr3_) <= noise_binned_period;
}

static inline unsigned stepLfsr(unsigned const reg, unsigned const feedbackMask) {
	unsigned const bit = (reg ^ (reg >> 1)) & 1;
	return ((reg >> 1) & ~feedbackMask) | ((0u - bit) & feedbackMask);
}

uint_least32_t *Channel4::Lfsr::renderBinned(uint_least32_t *buf, unsigned long const outBase, long const vHigh,
		unsigned long const until, unsigned long &clock, unsigned long &previous, BlockAverage &average) {
	if (counter_ > until)
		return buf;

	unsigned long const period = toPeriod(nr3_);
	unsigned const feedbackMask = nr3_ & 8 ? 0x4040 : 0x4000;
	long const span = vHigh + 15;
	unsigned reg = reg_;
	unsigned long next = counter_;
	unsigned long const last = next + (until - next) / period * period;  // the last step at or before `until`
	unsigned long const start = clock;
	unsigned long t = clock;
	unsigned long binStart = clock;

	while (t < last) {
		unsigned long const binEnd = std::min((binStart | (block_cycles - 1)) + 1, last);
		unsigned long high = 0;
		while (t < binEnd) {
			unsigned long const segEnd = std::min(next, binEnd);
			if (~reg & 1)
				high += segEnd - t;
			t = segEnd;
			if (t == next) {
				reg = stepLfsr(reg, feedbackMask);
				next += period;
			}
		}
		average.emit(buf + (binStart - start), outBase, span * long(high), long(binEnd - binStart), previous);
		binStart = binEnd;
	}
	while (next <= until) {  // the step at `last`; its level is written by the caller
		reg = stepLfsr(reg, feedbackMask);
		next += period;
	}
	reg_ = reg;
	counter_ = backupCounter_ = next;
	clock = last;
	return buf + (last - start);
}

void Channel4::Lfsr::nr3Change(unsigned newNr3, unsigned long cc) {
	updateBackupCounter(cc);
	nr3_ = newNr3;
	counter_ = cc;
}

void Channel4::Lfsr::nr4Init(unsigned long cc) {
	disableMaster();
	updateBackupCounter(cc);
	master_ = true;
	backupCounter_ += 4;
	counter_ = backupCounter_;
}

void Channel4::Lfsr::reset(unsigned long cc) {
	nr3_ = 0;
	disableMaster();
	backupCounter_ = cc + toPeriod(nr3_);
}

void Channel4::Lfsr::resetCounters(unsigned long oldCc) {
	updateBackupCounter(oldCc);
	backupCounter_ -= counter_max;
	SoundUnit::resetCounters(oldCc);
}

void Channel4::Lfsr::saveState(SaveState &state, unsigned long cc) {
	updateBackupCounter(cc);
	state.spu.ch4.lfsr.counter = backupCounter_;
	state.spu.ch4.lfsr.reg = reg_;
}

void Channel4::Lfsr::loadState(SaveState const &state) {
	counter_ = backupCounter_ = std::max(state.spu.ch4.lfsr.counter, state.spu.cycleCounter);
	reg_ = state.spu.ch4.lfsr.reg;
	master_ = state.spu.ch4.master;
	nr3_ = state.mem.ioamhram.get()[0x122];
}

Channel4::Channel4()
: staticOutputTest_(*this, lfsr_)
, disableMaster_(master_, lfsr_)
, lengthCounter_(disableMaster_, 0x3F)
, envelopeUnit_(staticOutputTest_)
, nextEventUnit_(0)
, cycleCounter_(0)
, soMask_(0)
, prevOut_(0)
, nr4_(0)
, envelopeClocks_(0)
, nr2_(0)
, dividerEnvelope_(false)
, master_(false)
{
	setEvent();
}

void Channel4::setEvent() {
	nextEventUnit_ = &envelopeUnit_;
	if (lengthCounter_.counter() < nextEventUnit_->counter())
		nextEventUnit_ = &lengthCounter_;
}

void Channel4::setNr1(unsigned data) {
	lengthCounter_.nr1Change(data, nr4_, cycleCounter_);
	setEvent();
}

void Channel4::setNr2(unsigned data) {
	nr2_ = data;
	if (envelopeUnit_.nr2Change(data, envelopeClocks_ != 0))
		disableMaster_();
	else
		staticOutputTest_(cycleCounter_);

	setEvent();
}

void Channel4::setNr4(unsigned const data) {
	lengthCounter_.nr4Change(nr4_, data, cycleCounter_);
	nr4_ = data;

	if (data & 0x80) { // init-bit
		nr4_ &= 0x7F;
		master_ = !envelopeUnit_.nr4Init(cycleCounter_);
		if (dividerEnvelope_)
			setEnvelopeClocks(master_ ? ((nr2_ & 7) ? nr2_ & 7 : 8) : 0);

		if (master_)
			lfsr_.nr4Init(cycleCounter_);

		staticOutputTest_(cycleCounter_);
	}

	setEvent();
}

void Channel4::setEnvelopeClocks(unsigned clocks) {
	envelopeClocks_ = clocks;
	envelopeUnit_.reset();
	setEvent();
}

void Channel4::clockEnvelope() {
	if (!master_ || !envelopeClocks_ || --envelopeClocks_)
		return;
	const unsigned pace = nr2_ & 7;
	if (!pace)
		envelopeClocks_ = 8;
	else if (envelopeUnit_.clockVolume(cycleCounter_))
		envelopeClocks_ = pace;
}

void Channel4::setSo(unsigned long soMask) {
	soMask_ = soMask;
	staticOutputTest_(cycleCounter_);
	setEvent();
}

void Channel4::reset() {
	noiseAverage_.reset();
	// cycleCounter >> 12 & 7 represents the frame sequencer position.
	cycleCounter_ &= 0xFFF;
	cycleCounter_ += ~(cycleCounter_ + 2) << 1 & 0x1000;

	lfsr_.reset(cycleCounter_);
	envelopeClocks_ = 0;
	envelopeUnit_.reset();
	setEvent();
}

void Channel4::saveState(SaveState &state) {
	state.spu.out4.prevOut = prevOut_;
	state.spu.out4.avgResidual = static_cast<unsigned long>(noiseAverage_.residual());
	state.spu.out4.avgOutBase = noiseAverage_.outBase();
	lfsr_.saveState(state, cycleCounter_);
	envelopeUnit_.saveState(state.spu.ch4.env);
	lengthCounter_.saveState(state.spu.ch4.lcounter);

	state.spu.ch4.nr4 = nr4_;
	state.spu.ch4.master = master_;
}

void Channel4::loadState(SaveState const &state) {
	noiseAverage_.restore(state.spu.out4.avgResidual, state.spu.out4.avgOutBase);
	prevOut_ = state.spu.out4.prevOut;
	lfsr_.loadState(state);
	nr2_ = state.mem.ioamhram.get()[0x121];
	envelopeUnit_.loadState(state.spu.ch4.env, nr2_,
	                        state.spu.cycleCounter);
	lengthCounter_.loadState(state.spu.ch4.lcounter, state.spu.cycleCounter);

	cycleCounter_ = state.spu.cycleCounter;
	nr4_ = state.spu.ch4.nr4;
	master_ = state.spu.ch4.master;
}

void Channel4::update(uint_least32_t *buf, unsigned long const soBaseVol, unsigned long cycles) {
	unsigned long const outBase = envelopeUnit_.dacIsOn() ? soBaseVol & soMask_ : 0;
	unsigned long const outLow = outBase * (0 - 15ul);
	unsigned long const endCycles = cycleCounter_ + cycles;

	for (;;) {
		unsigned long const outHigh = outBase * (envelopeUnit_.getVolume() * 2 - 15ul);
		unsigned long const nextMajorEvent = std::min(nextEventUnit_->counter(), endCycles);
		if (outBase && lfsr_.ultrasonic()) {
			buf = lfsr_.renderBinned(buf, outBase, long(envelopeUnit_.getVolume()) * 2 - 15, nextMajorEvent,
			                         cycleCounter_, prevOut_, noiseAverage_);
		} else {
			noiseAverage_.reset();  // a remainder never outlives the fast path
			buf = lfsr_.render(buf, outLow, outHigh, nextMajorEvent, cycleCounter_, prevOut_);
		}
		unsigned long const out = lfsr_.isHighState() ? outHigh : outLow;

		if (cycleCounter_ < nextMajorEvent) {
			*buf += out - prevOut_;
			prevOut_ = out;
			buf += nextMajorEvent - cycleCounter_;
			cycleCounter_ = nextMajorEvent;
		}

		if (nextEventUnit_->counter() == nextMajorEvent) {
			nextEventUnit_->event();
			setEvent();
		} else
			break;
	}

	if (cycleCounter_ >= SoundUnit::counter_max) {
		lengthCounter_.resetCounters(cycleCounter_);
		lfsr_.resetCounters(cycleCounter_);
		envelopeUnit_.resetCounters(cycleCounter_);
		cycleCounter_ -= SoundUnit::counter_max;
	}
}

}
