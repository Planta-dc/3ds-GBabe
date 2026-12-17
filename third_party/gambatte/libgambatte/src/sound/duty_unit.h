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

#ifndef DUTY_UNIT_H
#define DUTY_UNIT_H

#include "block_average.h"
#include "sound_unit.h"
#include "master_disabler.h"
#include "../savestate.h"

namespace gambatte {

class DutyUnit : public SoundUnit {
public:
	DutyUnit();
	virtual void event();
	virtual void resetCounters(unsigned long oldCc);
	bool isHighState() const { return high_; }
	/* Period 8 or less: the square repeats at 32.8 kHz or faster, above the output Nyquist, so its
	 * channel is played as 32-cycle block averages (block_average.h; tests build with BB_GB_SQUARE_EXACT). */
#ifdef BB_GB_SQUARE_EXACT
	bool ultrasonic() const { return false; }
#else
	bool ultrasonic() const { return period_ <= 8; }
#endif
	/* Steps every edge at or before `until`, writing block averages for [clock, last edge); the caller
	 * writes the level after the last edge, as for the exact path. span = level + 15 while high. */
	uint_least32_t *renderBlocks(uint_least32_t *buf, unsigned long outBase, long span, unsigned long until,
	                             unsigned long &clock, unsigned long &previous, BlockAverage &average);
	bool isHighState(unsigned long cc) {
		if (!enableEvents_)
			updatePos(cc);
		return high_;
	}
	void nr1Change(unsigned newNr1, unsigned long cc);
	void nr3Change(unsigned newNr3, unsigned long cc);
	void nr4Change(unsigned newNr4, unsigned long cc);
	void reset();
	void saveState(SaveState::SPU::Duty &dstate, unsigned long cc);
	void loadState(SaveState::SPU::Duty const &dstate, unsigned nr1, unsigned nr4, unsigned long cc);
	void killCounter();
	void reviveCounter(unsigned long cc);

	//intended for use by SweepUnit only.
	unsigned freq() const { return 2048 - (period_ >> 1); }
	void setFreq(unsigned newFreq, unsigned long cc);

private:
	unsigned long nextPosUpdate_;
	unsigned short period_;
	unsigned char pos_;
	unsigned char duty_;
	unsigned char inc_;
	bool high_;
	bool enableEvents_;

	void setCounter();
	void setDuty(unsigned nr1);
	void updatePos(unsigned long cc);
};

class DutyMasterDisabler : public MasterDisabler {
public:
	DutyMasterDisabler(bool &m, DutyUnit &dutyUnit) : MasterDisabler(m), dutyUnit_(dutyUnit) {}
	virtual void operator()() { MasterDisabler::operator()(); dutyUnit_.killCounter(); }

private:
	DutyUnit &dutyUnit_;
};

}

#endif
