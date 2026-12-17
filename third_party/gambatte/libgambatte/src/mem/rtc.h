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
#ifndef RTC_H
#define RTC_H

#include <ctime>
#include <stdint.h>

namespace gambatte
{

   struct SaveState;

   class Rtc
   {
      public:
         Rtc();

         const unsigned char* getActive() const
         {
            return activeData_;
         }

         /* The whole clock a battery keeps (not only its base time): the base, the halt time,
          * the halt and day-carry flags in dh, and the latched registers. A frontend stores and
          * restores these bytes; writing them replaces the live state. 24 bytes, little endian. */
         struct Persist
         {
            uint64_t base;
            uint64_t halt;
            unsigned char dh, dl, h, m, s, latch, pad[2];
         };

         Persist &persist()
         {
            return p_;
         }

         void latch(const unsigned data)
         {
            if (!p_.latch && data == 1)
               doLatch();

            p_.latch = data != 0;
         }

         void saveState(SaveState &state) const;
         void loadState(const SaveState &state);

         void set(const bool enabled, unsigned bank)
         {
            bank &= 0xF;
            bank -= 8;

            this->enabled_ = enabled;
            this->index_   = bank;

            doSwapActive();
         }

         void write(const unsigned data)
         {
            (this->*activeSet_)(data);
            *activeData_ = data;
         }

      private:
         unsigned char *activeData_;
         void (Rtc::*activeSet_)(unsigned);
         Persist p_;
         unsigned char index_;
         bool enabled_;

         uint64_t elapsed(uint64_t now);
         void setField(unsigned value, unsigned unit, unsigned range);
         void doLatch();
         void doSwapActive();
         void setDh(unsigned new_dh);
         void setDl(unsigned new_lowdays);
         void setH(unsigned new_hours);
         void setM(unsigned new_minutes);
         void setS(unsigned new_seconds);

   };

}

#endif
