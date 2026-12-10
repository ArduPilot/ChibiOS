/*
    ChibiOS - Copyright (C) 2006-2026 Giovanni Di Sirio.

    Licensed under the Apache License, Version 2.0 (the "License");
    you may not use this file except in compliance with the License.
    You may obtain a copy of the License at

        http://www.apache.org/licenses/LICENSE-2.0

    Unless required by applicable law or agreed to in writing, software
    distributed under the License is distributed on an "AS IS" BASIS,
    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
    See the License for the specific language governing permissions and
    limitations under the License.
*/

/**
 * @file    hal_rtc_lld.c
 * @brief   RP2350 RTC subsystem low level driver source.
 * @details This driver is built on the POWMAN "Always-On" timer.
 *
 * @addtogroup RTC
 * @{
 */

#include "hal.h"

#if (HAL_USE_RTC == TRUE) || defined(__DOXYGEN__)

/*===========================================================================*/
/* Driver local definitions.                                                 */
/*===========================================================================*/

/* Nominal LPOSC frequency, matching the RP2350 power-on-reset default
   for these registers (32.768kHz target for the internal low power
   oscillator).*/
#define RP_LPOSC_NOMINAL_FREQ_KHZ_INT   32UL
#define RP_LPOSC_NOMINAL_FREQ_KHZ_FRAC  0xC49CUL

#define MS_PER_DAY                   86400000ULL

/* The days_from_civil()/civil_from_days() helpers below are expressed in
   days since 1970-01-01. The driver's own time base is ms since
   RTC_BASE_YEAR (1980-01-01, see hal_rtc.h).*/
#define RTC_BASE_YEAR_EPOCH_DAYS     3652 /* Value of days_from_civil(1980, 1, 1).*/

/* The Gregorian calendar, weekdays included, repeats every 400 years: a
   date that does not match an alarm within this many months never
   matches it.*/
#define RTC_CALENDAR_CYCLE_MONTHS    (400U * 12U)

/*===========================================================================*/
/* Driver exported variables.                                               */
/*===========================================================================*/

/**
 * @brief RTC driver identifier.
 */
RTCDriver RTCD1;

/*===========================================================================*/
/* Driver local variables and types.                                        */
/*===========================================================================*/

/*===========================================================================*/
/* Driver local functions.                                                   */
/*===========================================================================*/

/**
 * @brief   Returns the current AON timer value.
 * @details Value is expressed in milliseconds since RTC_BASE_YEAR.
 *
 * @notapi
 */
static uint64_t powman_now_ms(void) {
  uint32_t upper_word, lower_word, upper_word_recheck;

  /* The 64-bit counter is exposed as two 32-bit halves; re-reading the
     upper word after the lower one detects a rollover race between the
     two reads.*/
  upper_word = POWMAN->READ_TIME_UPPER;
  for (;;) {
    lower_word = POWMAN->READ_TIME_LOWER;
    upper_word_recheck = POWMAN->READ_TIME_UPPER;
    if (upper_word_recheck == upper_word) {
      break;
    }
    upper_word = upper_word_recheck;
  }
  return ((uint64_t)upper_word << 32) | lower_word;
}

/**
 * @brief   Converts a calendar date to days since 1970-01-01.
 * @details Howard Hinnant's public-domain civil calendar algorithm.
 *
 * @notapi
 */
static int64_t days_from_civil(int64_t year, unsigned month, unsigned day) {
  int64_t era, day_of_era_i64;
  unsigned year_of_era, months_since_march, day_of_year, day_of_era;

  year -= (month <= 2U) ? 1 : 0;

  era = (year >= 0 ? year : year - 399) / 400;
  year_of_era = (unsigned)(year - era * 400);
  months_since_march = (month > 2U) ? (month - 3U) : (month + 9U);
  day_of_year = (153U * months_since_march + 2U) / 5U + day - 1U;
  day_of_era = year_of_era * 365U + year_of_era / 4U - year_of_era / 100U +
               day_of_year;
  day_of_era_i64 = (int64_t)day_of_era;

  return era * 146097 + day_of_era_i64 - 719468;
}

/**
 * @brief   Converts days since 1970-01-01 to a calendar date.
 * @details Howard Hinnant's public-domain civil calendar algorithm.
 *
 * @notapi
 */
static void civil_from_days(int64_t days_since_unix_epoch,
                            int *yearp,
                            unsigned *monthp,
                            unsigned *dayp) {
  int64_t z, era, year;
  unsigned day_of_era, year_of_era, day_of_year, months_since_march;

  z = days_since_unix_epoch + 719468;

  era = (z >= 0 ? z : z - 146096) / 146097;
  day_of_era = (unsigned)(z - era * 146097);
  year_of_era = (day_of_era - day_of_era / 1460U + day_of_era / 36524U -
                day_of_era / 146096U) / 365U;
  year = (int64_t)year_of_era + era * 400;
  day_of_year = day_of_era - (365U * year_of_era + year_of_era / 4U -
               year_of_era / 100U);
  months_since_march = (5U * day_of_year + 2U) / 153U;

  *dayp = day_of_year - (153U * months_since_march + 2U) / 5U + 1U;
  *monthp = (months_since_march < 10U) ? (months_since_march + 3U) :
                                         (months_since_march - 9U);
  /* Undo the "year starts in March" shift from days_from_civil().*/
  *yearp = (int)(year + (*monthp <= 2U ? 1 : 0));
}

/**
 * @brief   Checks the fields of a date/time against their valid ranges.
 * @note    The length of the month is not checked.
 *
 * @param[in] timespec  pointer to a @p RTCDateTime structure
 * @return              The check result.
 *
 * @notapi
 */
static bool rtc_datetime_is_valid(const RTCDateTime *timespec) {

  return (timespec->month >= 1U) && (timespec->month <= 12U) &&
         (timespec->day >= 1U) &&
         (timespec->millisecond < MS_PER_DAY);
}

/**
 * @brief   Converts an @p RTCDateTime to POWMAN milliseconds.
 *
 * @notapi
 */
static uint64_t rtcdt_to_ms64(const RTCDateTime *dt) {
  int64_t days_since_base_year;

  days_since_base_year = days_from_civil((int64_t)dt->year + RTC_BASE_YEAR,
                                         dt->month, dt->day) -
                         RTC_BASE_YEAR_EPOCH_DAYS;

  return (uint64_t)days_since_base_year * MS_PER_DAY +
         (uint64_t)dt->millisecond;
}

/**
 * @brief   Converts POWMAN milliseconds to an @p RTCDateTime.
 *
 * @notapi
 */
static void ms64_to_rtcdt(uint64_t milliseconds, RTCDateTime *dt) {
  int64_t days_since_unix_epoch;
  uint32_t millisecond_of_day, day_of_week_from_sunday;
  int year;
  unsigned month, day;

  /* Rebased to days since 1970 here, matching what civil_from_days()
     and the weekday calculation below expect.*/
  days_since_unix_epoch = (int64_t)(milliseconds / MS_PER_DAY) +
                          RTC_BASE_YEAR_EPOCH_DAYS;
  millisecond_of_day = (uint32_t)(milliseconds % MS_PER_DAY);

  civil_from_days(days_since_unix_epoch, &year, &month, &day);

  dt->year        = (uint32_t)(year - RTC_BASE_YEAR);
  dt->month       = month;
  dt->day         = day;
  dt->millisecond = millisecond_of_day;
  dt->dstflag     = 0;

  day_of_week_from_sunday = (uint32_t)(((days_since_unix_epoch % 7) + 7 + 4) % 7);
  dt->dayofweek = ((day_of_week_from_sunday + 6U) % 7U) + 1U;
}

#if (RTC_ALARMS > 0) || defined(__DOXYGEN__)
/**
 * @brief   Finds the next second-of-day satisfying the alarm mask.
 * @details Searches for the smallest second-of-day (0..86399) greater
 *          than or equal to @p min_second_of_day that satisfies the
 *          hour/minute/second alarm mask against @p wanted_time.
 *
 * @return              Whether a matching second-of-day was found.
 * @retval false         no match exists in
 *                       [min_second_of_day, 86399].
 *
 * @notapi
 */
static bool find_time_of_day(const RTCDateTime *wanted_time,
                             rtcdtmask_t mask,
                             uint32_t min_second_of_day,
                             uint32_t *second_of_day) {
  uint32_t wanted_second_of_day, wanted_hour, wanted_minute, wanted_second;
  uint32_t hour_low, hour_high, minute_low, minute_high, second_low, second_high;
  uint32_t hour, minute, second, candidate_second_of_day;
  bool hour_fixed, minute_fixed, second_fixed;

  wanted_second_of_day = wanted_time->millisecond / 1000U;
  wanted_hour = wanted_second_of_day / 3600U;
  wanted_minute = (wanted_second_of_day / 60U) % 60U;
  wanted_second = wanted_second_of_day % 60U;

  hour_fixed = RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_HOUR);
  minute_fixed = RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_MINUTE);
  second_fixed = RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_SECOND);

  if (!hour_fixed && !minute_fixed && !second_fixed) {
    /* Every second of the day matches.*/
    if (min_second_of_day > 86399U) {
      return false;
    }
    *second_of_day = min_second_of_day;
    return true;
  }

  hour_low    = hour_fixed   ? wanted_hour   : 0U;
  hour_high   = hour_fixed   ? wanted_hour   : 23U;
  minute_low  = minute_fixed ? wanted_minute : 0U;
  minute_high = minute_fixed ? wanted_minute : 59U;
  second_low  = second_fixed ? wanted_second : 0U;
  second_high = second_fixed ? wanted_second : 59U;

  for (hour = hour_low; hour <= hour_high; hour++) {
    for (minute = minute_low; minute <= minute_high; minute++) {
      for (second = second_low; second <= second_high; second++) {
        candidate_second_of_day = hour * 3600U + minute * 60U + second;
        if (candidate_second_of_day >= min_second_of_day) {
          *second_of_day = candidate_second_of_day;
          return true;
        }
      }
    }
  }
  return false;
}

/**
 * @brief   Checks whether a date matches the alarm mask.
 *
 * @notapi
 */
static bool date_matches(const RTCDateTime *candidate,
                         const RTCDateTime *wanted_time,
                         rtcdtmask_t mask) {

  if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_YEAR) &&
      (candidate->year != wanted_time->year)) {
    return false;
  }
  if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_MONTH) &&
      (candidate->month != wanted_time->month)) {
    return false;
  }
  if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_DAY) &&
      (candidate->day != wanted_time->day)) {
    return false;
  }
  if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_DOTW) &&
      (candidate->dayofweek != wanted_time->dayofweek)) {
    return false;
  }
  return true;
}

/**
 * @brief   Finds the next day satisfying an alarm mask that matches the
 *          day of the month.
 * @details Searches the days starting at or after @p scan_start_ms that
 *          have the wanted day of the month, one month at a time, or one
 *          year at a time when the month is matched too. Such a day can be
 *          years away: a 29 February, or a day of the month together with
 *          a day of the week.
 * @note    The search stops after 400 years, one cycle of the Gregorian
 *          calendar, so it is bounded to 4800 months or 400 years.
 *
 * @return              The start of the matching day, or zero if the mask
 *                      can never match again.
 *
 * @notapi
 */
static uint64_t next_day_match_ms(const RTCDateTime *wanted_time,
                                  rtcdtmask_t mask,
                                  uint64_t scan_start_ms) {
  static const uint8_t month_max_days[12] = {
    31U, 29U, 31U, 30U, 31U, 30U, 31U, 31U, 30U, 31U, 30U, 31U
  };
  RTCDateTime candidate;
  uint64_t candidate_ms;
  uint32_t year, month, step, months;
  int civil_year;
  unsigned civil_month, civil_day;

  if (wanted_time->day < 1U) {
    return 0;
  }

  /* The year is taken from the calendar: the year field of RTCDateTime
     has 8 bits and wraps after 2235.*/
  civil_from_days((int64_t)(scan_start_ms / MS_PER_DAY) +
                  RTC_BASE_YEAR_EPOCH_DAYS,
                  &civil_year, &civil_month, &civil_day);
  year  = (uint32_t)(civil_year - RTC_BASE_YEAR);
  month = civil_month;
  step  = 1U;
  if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_MONTH)) {
    /* A day that the month never has, such as 30 February, would
       otherwise be searched for 400 years.*/
    if ((wanted_time->month < 1U) || (wanted_time->month > 12U) ||
        (wanted_time->day > month_max_days[wanted_time->month - 1U])) {
      return 0;
    }
    if (wanted_time->month < month) {
      year++;
    }
    month = wanted_time->month;
    step  = 12U;
  }

  for (months = 0U; months < RTC_CALENDAR_CYCLE_MONTHS; months += step) {
    if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_YEAR) &&
        (year > wanted_time->year)) {
      return 0;
    }

    /* A day past the end of the month, such as 29 February in a common
       year, converts to a day of the next month and does not match.*/
    candidate_ms = (uint64_t)(days_from_civil((int64_t)year + RTC_BASE_YEAR,
                                              month, wanted_time->day) -
                              RTC_BASE_YEAR_EPOCH_DAYS) * MS_PER_DAY;
    if (candidate_ms >= scan_start_ms) {
      ms64_to_rtcdt(candidate_ms, &candidate);
      if (date_matches(&candidate, wanted_time, mask)) {
        return candidate_ms;
      }
    }

    month += step;
    if (month > 12U) {
      month -= 12U;
      year++;
    }
  }

  return 0;
}

/**
 * @brief   Finds the next absolute AON time satisfying the alarm mask.
 * @details Searches strictly after @p from_ms for the next POWMAN
 *          timestamp (ms since RTC_BASE_YEAR) that satisfies the alarm
 *          mask against @p wanted_time.
 * @note    A mask matching the day of the month is searched month by
 *          month, or year by year if it matches the month too, over one
 *          400-year cycle of the calendar. Any other mask matches within
 *          the current day and the following 366 days, which are searched
 *          day by day.
 *
 * @return              The next matching timestamp, or zero if the
 *                      mask can never match again (e.g. a requested
 *                      year already in the past).
 *
 * @notapi
 */
static uint64_t next_match_ms(const RTCDateTime *wanted_time,
                              rtcdtmask_t mask,
                              uint64_t from_ms) {
  RTCDateTime candidate;
  uint32_t second_of_day, current_second_of_day, day_offset;
  uint64_t day_start_ms, scan_start_ms, year_start_ms, candidate_day_start_ms;
  RTCDateTime year_start;

  /* Day of the week 0 is out of the range 1..7, it never matches.*/
  if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_DOTW) &&
      (wanted_time->dayofweek == 0U)) {
    return 0;
  }

  day_start_ms = (from_ms / MS_PER_DAY) * MS_PER_DAY;
  current_second_of_day = (uint32_t)((from_ms - day_start_ms) / 1000U);

  ms64_to_rtcdt(day_start_ms, &candidate);
  if (date_matches(&candidate, wanted_time, mask) &&
      find_time_of_day(wanted_time, mask, current_second_of_day + 1U,
                       &second_of_day)) {
    return day_start_ms + (uint64_t)second_of_day * 1000U;
  }

  if (!find_time_of_day(wanted_time, mask, 0U, &second_of_day)) {
    return 0;
  }

  scan_start_ms = day_start_ms + MS_PER_DAY;
  if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_YEAR) &&
      (wanted_time->year != candidate.year)) {
    if (wanted_time->year < candidate.year) {
      /* The requested year has already passed: unsatisfiable.*/
      return 0;
    }
    year_start.year  = wanted_time->year;
    year_start.month = 1U;
    year_start.day   = 1U;
    year_start.millisecond = 0U;
    year_start.dstflag = 0U;
    year_start.dayofweek = 0U;
    year_start_ms = rtcdt_to_ms64(&year_start);
    if (year_start_ms > scan_start_ms) {
      scan_start_ms = year_start_ms;
    }
  }

  if (RTC_ALARM_TEST_MATCH(mask, RTC_DT_ALARM_DAY)) {
    candidate_day_start_ms = next_day_match_ms(wanted_time, mask,
                                               scan_start_ms);
    if (candidate_day_start_ms == 0U) {
      return 0;
    }
    return candidate_day_start_ms + (uint64_t)second_of_day * 1000U;
  }

  for (day_offset = 0U; day_offset <= 366U; day_offset++) {
    candidate_day_start_ms = scan_start_ms + (uint64_t)day_offset * MS_PER_DAY;
    ms64_to_rtcdt(candidate_day_start_ms, &candidate);
    if (date_matches(&candidate, wanted_time, mask)) {
      return candidate_day_start_ms + (uint64_t)second_of_day * 1000U;
    }
  }

  return 0;
}

/**
 * @brief   Disables the alarm comparator and its interrupt.
 *
 * @notapi
 */
static void rtc_disable_alarm(RTCDriver *rtcp) {

  (void)rtcp;
  POWMAN->CLR.INTE  = POWMAN_PASSWORD | POWMAN_INTE_TIMER;
  POWMAN->CLR.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_ALARM_ENAB;
}

/**
 * @brief   Programs the alarm comparator and enables it.
 * @note    The comparator must be disabled while its registers are
 *          written.
 *
 * @notapi
 */
static void rtc_arm_alarm(uint64_t alarm_ms) {

  POWMAN->CLR.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_ALARM_ENAB;
  POWMAN->ALARM_TIME_15TO0 = POWMAN_PASSWORD |
                             (uint32_t)(alarm_ms & 0xFFFFUL);
  POWMAN->ALARM_TIME_31TO16 = POWMAN_PASSWORD |
                              (uint32_t)((alarm_ms >> 16) & 0xFFFFUL);
  POWMAN->ALARM_TIME_47TO32 = POWMAN_PASSWORD |
                              (uint32_t)((alarm_ms >> 32) & 0xFFFFUL);
  POWMAN->ALARM_TIME_63TO48 = POWMAN_PASSWORD |
                              (uint32_t)((alarm_ms >> 48) & 0xFFFFUL);

  POWMAN->CLR.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_ALARM;

  /* An interrupt pended by a previous alarm must not be misattributed
     to the new one: the handler would disable the comparator enabled
     below. Pending state is cleared after the latched flag has been
     cleared and before the interrupt is enabled again.*/
  nvicClearPending(RP_POWMAN_IRQ_TIMER_NUMBER);

  POWMAN->SET.INTE  = POWMAN_PASSWORD | POWMAN_INTE_TIMER;
  POWMAN->SET.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_ALARM_ENAB;
}
#endif /* RTC_ALARMS > 0 */

/*===========================================================================*/
/* Driver interrupt handlers.                                                */
/*===========================================================================*/

#if (RTC_ALARMS > 0) || defined(__DOXYGEN__)
/**
 * @brief   POWMAN timer alarm interrupt handler.
 *
 * @isr
 */
OSAL_IRQ_HANDLER(RP_POWMAN_IRQ_TIMER_HANDLER) {

  OSAL_IRQ_PROLOGUE();

  /* The alarm comparator is level-sensitive (alarm_time >= current_time),
     so it must be disabled before the latched flag is cleared.*/
  rtc_disable_alarm(&RTCD1);
  POWMAN->CLR.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_ALARM;

  /* A stale pending interrupt taken after the alarm has been disabled
     must neither re-arm the alarm nor invoke the callback: an empty
     mask would otherwise be handled as an alarm repeating every
     second.*/
  if (RTCD1.mask != RTC_ALARM_DISABLE_ALL_MATCHING) {
    if ((RTCD1.mask & RTC_ALARM_NON_REPEATING) != RTC_ALARM_NON_REPEATING) {
      uint64_t next_alarm_ms = next_match_ms(&RTCD1.alarm, RTCD1.mask,
                                             powman_now_ms());
      if (next_alarm_ms != 0) {
        rtc_arm_alarm(next_alarm_ms);
      }
    }

#if RTC_SUPPORTS_CALLBACKS == TRUE
    if (RTCD1.callback != NULL) {
      RTCD1.callback(&RTCD1, RTC_EVENT_ALARM);
    }
#endif
  }

  OSAL_IRQ_EPILOGUE();
}
#endif

/*===========================================================================*/
/* Driver exported functions.                                                */
/*===========================================================================*/

/**
 * @brief   Enable access to the POWMAN AON timer.
 *
 * @notapi
 */
void rtc_lld_init(void) {

  /* RTC object initialization.*/
  rtcObjectInit(&RTCD1);

  /* Callback initially disabled.*/
  RTCD1.callback = NULL;

#if (RTC_ALARMS > 0)
  RTCD1.mask = RTC_ALARM_DISABLE_ALL_MATCHING;
#endif

  /* POWMAN is in the Always-On power domain: it is not part of the
     RESETS block and survives ordinary chip resets by design.*/
  POWMAN->LPOSC_FREQ_KHZ_INT = POWMAN_PASSWORD |
                               RP_LPOSC_NOMINAL_FREQ_KHZ_INT;
  POWMAN->LPOSC_FREQ_KHZ_FRAC = POWMAN_PASSWORD |
                                RP_LPOSC_NOMINAL_FREQ_KHZ_FRAC;
  POWMAN->SET.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_USE_LPOSC;

  if ((POWMAN->TIMER & POWMAN_TIMER_RUN) == 0) {
    /* Timer not running: either first power-up of the AON domain, or a
       previous explicit stop.*/
    POWMAN->SET.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_RUN;
  }

  rtc_disable_alarm(&RTCD1);
  POWMAN->CLR.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_ALARM;

  nvicEnableVector(RP_POWMAN_IRQ_TIMER_NUMBER, RP_IRQ_RTC_PRIORITY);
}

/**
 * @brief   Set current time.
 * @note    Fractional seconds part will be silently ignored. There is no
 *          possibility to set it on RP2350 platform.
 * @note    The function can be called from any context.
 *
 * @param[in] rtcp      pointer to RTC driver structure
 * @param[in] timespec  pointer to a @p RTCDateTime structure
 *
 * @notapi
 */
void rtc_lld_set_time(RTCDriver *rtcp, const RTCDateTime *timespec) {
  uint64_t milliseconds;

  osalDbgCheck(rtc_datetime_is_valid(timespec));

  (void)rtcp;
  milliseconds = rtcdt_to_ms64(timespec);

  /* Entering a reentrant critical zone.*/
  syssts_t sts = osalSysGetStatusAndLockX();

  /* SET_TIME_* may only be written while the timer is stopped.*/
  POWMAN->CLR.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_RUN;
  POWMAN->SET_TIME_15TO0 = POWMAN_PASSWORD |
                           (uint32_t)(milliseconds & 0xFFFFUL);
  POWMAN->SET_TIME_31TO16 = POWMAN_PASSWORD |
                            (uint32_t)((milliseconds >> 16) & 0xFFFFUL);
  POWMAN->SET_TIME_47TO32 = POWMAN_PASSWORD |
                            (uint32_t)((milliseconds >> 32) & 0xFFFFUL);
  POWMAN->SET_TIME_63TO48 = POWMAN_PASSWORD |
                            (uint32_t)((milliseconds >> 48) & 0xFFFFUL);
  POWMAN->SET.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_RUN;

  /* Leaving a reentrant critical zone.*/
  osalSysRestoreStatusX(sts);
}

/**
 * @brief   Get current time.
 * @note    The function can be called from any context.
 *
 * @param[in]  rtcp      pointer to RTC driver structure
 * @param[out] timespec pointer to a @p RTCDateTime structure
 *
 * @notapi
 */
void rtc_lld_get_time(RTCDriver *rtcp, RTCDateTime *timespec) {

  (void)rtcp;
  ms64_to_rtcdt(powman_now_ms(), timespec);
}

#if (RTC_ALARMS > 0) || defined(__DOXYGEN__)
/**
 * @brief   Set alarm time.
 * @note    The alarm time can be partially specified by leaving fields as
 *          zero and excluding them from the mask.
 * @note    A specification that can never match again, such as a year
 *          already past or a day that no month has, is not armed. A
 *          specification matching the day of the month is searched over
 *          one 400-year cycle of the calendar, so a repeating alarm on
 *          29 February or on a day of the month and a day of the week is
 *          re-armed however far its next match is.
 * @note    A specification with no matching fields enabled disables the
 *          alarm.
 * @note    The function can be called from any context.
 *
 * @param[in] rtcp      pointer to RTC driver structure.
 * @param[in] alarm     alarm identifier. Can be 0.
 * @param[in] alarmspec pointer to a @p RTCAlarm structure.
 *
 * @notapi
 */
void rtc_lld_set_alarm(RTCDriver *rtcp,
                       rtcalarm_t alarm,
                       const RTCAlarm *alarmspec) {

  uint64_t next_alarm_ms;

  (void)alarm;

  if ((alarmspec == NULL) || (alarmspec->mask == RTC_ALARM_DISABLE_ALL_MATCHING)) {
    /* Entering a reentrant critical zone.*/
    syssts_t sts = osalSysGetStatusAndLockX();

    rtc_disable_alarm(rtcp);
    rtcp->mask = RTC_ALARM_DISABLE_ALL_MATCHING;

    /* Leaving a reentrant critical zone.*/
    osalSysRestoreStatusX(sts);
    return;
  }

  next_alarm_ms = next_match_ms(&alarmspec->alarm, alarmspec->mask, powman_now_ms());

  /* Entering a reentrant critical zone.*/
  syssts_t sts = osalSysGetStatusAndLockX();

  if (next_alarm_ms != 0) {
    rtc_arm_alarm(next_alarm_ms);
  }
  else {
    /* The specification can never match again, the alarm is left
       disabled. An interrupt pended by a previous alarm is discarded
       here too, the handler would otherwise report it against the new
       settings.*/
    rtc_disable_alarm(rtcp);
    POWMAN->CLR.TIMER = POWMAN_PASSWORD | POWMAN_TIMER_ALARM;
    nvicClearPending(RP_POWMAN_IRQ_TIMER_NUMBER);
  }

  rtcp->alarm = alarmspec->alarm;
  rtcp->mask = alarmspec->mask;

  /* Leaving a reentrant critical zone.*/
  osalSysRestoreStatusX(sts);
}

/**
 * @brief   Get alarm time.
 * @note    The function can be called from any context.
 *
 * @param[in]  rtcp       pointer to RTC driver structure
 * @param[in]  alarm      alarm identifier
 * @param[in]  alarmspec pointer to a @p RTCAlarm structure
 *
 * @notapi
 */
void rtc_lld_get_alarm(RTCDriver *rtcp,
                       rtcalarm_t alarm,
                       RTCAlarm *alarmspec) {

  (void)alarm;
  alarmspec->alarm = rtcp->alarm;
  alarmspec->mask = rtcp->mask;
}
#endif /* RTC_ALARMS > 0 */

#if RTC_SUPPORTS_CALLBACKS == TRUE
/**
 * @brief   Enables or disables RTC callbacks.
 * @details This function enables or disables callbacks. Use a @p NULL pointer
 *          in order to disable a callback.
 * @note    The function can be called from any context.
 *
 * @param[in] rtcp      pointer to RTC driver structure
 * @param[in] callback  callback function pointer or @p NULL
 *
 * @notapi
 */
void rtc_lld_set_callback(RTCDriver *rtcp, rtccb_t callback) {

  rtcp->callback = callback;
}
#endif /* RTC_SUPPORTS_CALLBACKS == TRUE */

#endif /* HAL_USE_RTC */

/** @} */
