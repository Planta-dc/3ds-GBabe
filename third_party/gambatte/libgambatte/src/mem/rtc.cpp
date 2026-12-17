/***************************************************************************
 *   Copyright (C) 2007 by Sindre Aamås                                    *
 *   aamas@stud.ntnu.no                                                    *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License version 2 as     *
 *   published by the Free Software Foundation.                            *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License version 2 for more details.                *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   version 2 along with this program; if not, write to the               *
 *   Free Software Foundation, Inc.,                                       *
 *   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             *
 ***************************************************************************/
#include "rtc.h"
#include "../savestate.h"

namespace gambatte
{

   Rtc::Rtc()
      : activeData_(NULL),
      activeSet_(NULL),
      p_(),
      index_(5),
      enabled_(false)
   {
   }

   static uint64_t wallTime()
   {
      const std::time_t now = std::time(NULL);
      return now < 0 ? 0 : static_cast<uint64_t>(now);
   }

   uint64_t Rtc::elapsed(uint64_t now)
   {
      // Adopt the corrected wall clock instead of subtracting from a future epoch.
      if (p_.base > now)
         p_.base = now;
      return now - p_.base;
   }

   void Rtc::doLatch()
   {
      const uint64_t period = 512ULL * 86400;
      uint64_t tmp = elapsed((p_.dh & 0x40) ? p_.halt : wallTime());
      if (tmp >= period)
      {
         const uint64_t withinPeriod = tmp % period;
         p_.base += tmp - withinPeriod;
         tmp = withinPeriod;
         p_.dh |= 0x80;
      }

      p_.dl  = (tmp / 86400) & 0xFF;
      p_.dh &= 0xFE;
      p_.dh |= ((tmp / 86400) & 0x100) >> 8;
      tmp    %= 86400;

      p_.h   = tmp / 3600;
      tmp    %= 3600;

      p_.m   = tmp / 60;
      tmp     %= 60;

      p_.s = tmp;
   }

   void Rtc::doSwapActive()
   {
      if (!enabled_ || index_ > 4)
      {
         activeData_ = NULL;
         activeSet_ = NULL;
      }
      else switch (index_)
      {
         case 0x00:
            activeData_ = &p_.s;
            activeSet_ = &Rtc::setS;
            break;
         case 0x01:
            activeData_ = &p_.m;
            activeSet_ = &Rtc::setM;
            break;
         case 0x02:
            activeData_ = &p_.h;
            activeSet_ = &Rtc::setH;
            break;
         case 0x03:
            activeData_ = &p_.dl;
            activeSet_ = &Rtc::setDl;
            break;
         case 0x04:
            activeData_ = &p_.dh;
            activeSet_ = &Rtc::setDh;
            break;
      }
   }

   void Rtc::saveState(SaveState &state) const
   {
      state.rtc.baseTime      = p_.base;
      state.rtc.haltTime      = p_.halt;
      state.rtc.dataDh        = p_.dh;
      state.rtc.dataDl        = p_.dl;
      state.rtc.dataH         = p_.h;
      state.rtc.dataM         = p_.m;
      state.rtc.dataS         = p_.s;
      state.rtc.lastLatchData = p_.latch;
   }

   void Rtc::loadState(const SaveState &state)
   {
      p_.base      = state.rtc.baseTime;
      p_.halt      = state.rtc.haltTime;
      p_.dh        = state.rtc.dataDh;
      p_.dl        = state.rtc.dataDl;
      p_.h         = state.rtc.dataH;
      p_.m         = state.rtc.dataM;
      p_.s         = state.rtc.dataS;
      p_.latch = state.rtc.lastLatchData;

      doSwapActive();
   }

   void Rtc::setField(unsigned value, unsigned unit, unsigned range)
   {
      const uint64_t now = (p_.dh & 0x40) ? p_.halt : wallTime();
      const uint64_t total = elapsed(now);
      const uint64_t next = total - (total / unit % range) * unit + value * unit;
      p_.base = next > now ? 0 : now - next;
   }

   void Rtc::setDh(const unsigned new_dh)
   {
      const uint64_t wall = wallTime();
      const bool halted = p_.dh & 0x40;
      const uint64_t total = elapsed(halted ? p_.halt : wall);
      const unsigned unit = 256 * 86400;
      const uint64_t next = total - (total / unit % 2) * unit + (new_dh & 1) * unit;

      if (!halted && (new_dh & 0x40))
         p_.halt = wall;
      const uint64_t now = (new_dh & 0x40) ? p_.halt : wall;
      p_.base = next > now ? 0 : now - next;
   }

   void Rtc::setDl(const unsigned new_lowdays)
   {
      setField(new_lowdays, 86400, 256);
   }

   void Rtc::setH(const unsigned new_hours)
   {
      setField(new_hours, 3600, 24);
   }

   void Rtc::setM(const unsigned new_minutes)
   {
      setField(new_minutes, 60, 60);
   }

   void Rtc::setS(const unsigned new_seconds)
   {
      setField(new_seconds, 1, 60);
   }
}
