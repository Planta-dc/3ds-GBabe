//   GPL-2.0-or-later. Shared by the ultrasonic square, wave and noise paths.
#ifndef BLOCK_AVERAGE_H
#define BLOCK_AVERAGE_H

#include "gbint.h"

namespace gambatte {

enum { block_cycles = 32 };

/* A channel whose output changes far faster than the 16.4 kHz output Nyquist is played as one level per
 * short block (32 cycles, 15 microseconds) instead of one change per step. The level is the block's exact
 * average, rounded down, and the rounding remainder is carried to the next block, so the running sum of
 * the output stays exact: everything the resampler keeps (the audible band, including level changes made
 * by rewriting volume or wave data) is unchanged, and the rounding only adds a small error far above it.
 * Levels are in channel units, -15 (low) to 15. */
class BlockAverage {
public:
	BlockAverage() : residual_(0), outBase_(0) {}
	void reset() { residual_ = 0; }
	/* Save states carry the remainder and the output base it was made at, so a restored state plays the same
	 * samples as the run it was saved from. */
	long residual() const { return residual_; }
	unsigned long outBase() const { return outBase_; }
	void restore(unsigned long residual, unsigned long outBase) {
		// The wave channel measures a whole 32-step wave in 32nds of a cycle.
		enum { max_wave_remainder = 32 * 32 * 0x800 };
		residual_ = residual < max_wave_remainder ? residual : 0;
		outBase_ = outBase;
	}

	/* area: the block's sum over its cycles of (level + 15), 0 to 30 per cycle; len: its cycles (in the same
	 * units). The level is clamped to the channel's range (a short block after a long one could otherwise
	 * carry its remainder above 15 and overflow the packed stereo sum); the surplus stays in the remainder,
	 * which never grows past the longest block. */
	long level(long area, long len) {
		long const total = area + residual_;
		long whole = total / len;
		if (whole > 30)
			whole = 30;
		residual_ = total - whole * len;
		return whole - 15;
	}

	/* Writes the block's level as a change at `at` when it differs from the previous output. A remainder made
	 * at another volume or routing (outBase) is dropped rather than carried into the new one. */
	void emit(uint_least32_t *at, unsigned long outBase, long area, long len, unsigned long &previous) {
		if (outBase != outBase_) {
			outBase_ = outBase;
			residual_ = 0;
		}
		unsigned long const out = outBase * static_cast<unsigned long>(level(area, len));
		if (out != previous) {
			*at += out - previous;
			previous = out;
		}
	}

private:
	long residual_;
	unsigned long outBase_;
};

}

#endif
