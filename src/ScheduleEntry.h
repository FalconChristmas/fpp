#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include <map>
#include <string>
#include "fpp-json.h"
#include <time.h>
#include <utility>
#include <vector>

#define SECONDS_PER_MINUTE 60
#define SECONDS_PER_HOUR 3600
#define SECONDS_PER_DAY 86400
#define SECONDS_PER_WEEK 604800
#define DAYS_PER_WEEK 7

// Longest a scheduled FPP command may fire after its second has passed (a
// stall, a clock step, a reload landing just after it).
#define SCHEDULE_COMMAND_CATCHUP_S 60
// How far ahead repeat-interval entries are expanded into occurrences.  The
// schedule reloads every day, so two days always covers what can run; a full
// schedule-distance expansion of a 5-minute repeat was hundreds of thousands
// of items.
#define SCHEDULE_REPEAT_HORIZON_S (2 * SECONDS_PER_DAY)

// Values for ScheduleEntry::dayIndex
#define INX_SUN 0
#define INX_MON 1
#define INX_TUE 2
#define INX_WED 3
#define INX_THU 4
#define INX_FRI 5
#define INX_SAT 6
#define INX_EVERYDAY 7
#define INX_WKDAYS 8
#define INX_WKEND 9
#define INX_M_W_F 10
#define INX_T_TH 11
#define INX_SUN_TO_THURS 12
#define INX_FRI_SAT 13
#define INX_ODD_DAY 14
#define INX_EVEN_DAY 15
#define INX_DAY_MASK 0x10000
#define INX_DAY_MASK_SUNDAY 0x04000
#define INX_DAY_MASK_MONDAY 0x02000
#define INX_DAY_MASK_TUESDAY 0x01000
#define INX_DAY_MASK_WEDNESDAY 0x00800
#define INX_DAY_MASK_THURSDAY 0x00400
#define INX_DAY_MASK_FRIDAY 0x00200
#define INX_DAY_MASK_SATURDAY 0x00100
// The masks below are for internal use only, not in UI
#define INX_DAY_MASK_EVERYDAY 0x07F00
#define INX_DAY_MASK_WEEKDAYS 0x03E00
#define INX_DAY_MASK_WEEKEND 0x04100
#define INX_DAY_MASK_M_W_F 0x02A00
#define INX_DAY_MASK_T_TH 0x01400
#define INX_DAY_MASK_SUN_TO_THURS 0x07C00
#define INX_DAY_MASK_FRI_SAT 0x00300
#define INX_DAY_MASK_START_ODD 0x05500
#define INX_DAY_MASK_START_EVEN 0x02A00

// Warnings about the schedule's configuration (a bad time, an unknown
// holiday, a missing playlist...).  Raised while the schedule is loaded or
// expanded; ClearScheduleLoadWarnings() at the start of each load retracts the
// previous set, so fixing and saving the schedule clears the banner and an
// entry that was deleted stops warning.
void ScheduleLoadWarning(int id, const std::string& msg);
void ClearScheduleLoadWarnings();

// While one of these is alive on a thread, ScheduleLoadWarning() on that
// thread raises no banner and records nothing for ClearScheduleLoadWarnings();
// the warnings are collected here instead.  For expanding the schedule outside
// a load -- the calendar preview runs on an API thread over any range the
// viewer browses to, and a far-future year past the lunar tables raised a
// load warning that only the next schedule load would clear.
class SchedulePreviewScope {
public:
    SchedulePreviewScope();
    ~SchedulePreviewScope();
    SchedulePreviewScope(const SchedulePreviewScope&) = delete;
    SchedulePreviewScope& operator=(const SchedulePreviewScope&) = delete;

    const std::vector<std::pair<int, std::string>>& warnings() const { return m_warnings; }

private:
    friend void ScheduleLoadWarning(int id, const std::string& msg);
    std::vector<std::pair<int, std::string>> m_warnings;
    SchedulePreviewScope* m_prev;
};

class ScheduleEntry {
public:
    ScheduleEntry();
    ~ScheduleEntry();

    void CalculateEaster(int year, int& month, int& day);
    void CalculateChineseNewYear(int year, int& month, int& day);
    void CalculateHebrewDate(int year, const std::string& hebrewMonth, int hebrewDay, int& month, int& day);
    void CalculateIslamicDate(int year, int islamicMonth, int islamicDay, int& month, int& day);
    void CalculateHinduDiwali(int year, int& month, int& day);

    // refYear resolves a floating holiday against a specific year.  Pass 0 (the
    // default) for the historic behaviour of resolving against the current year
    // and rolling forward to the next one once the date has passed.
    std::string DateFromLocaleHoliday(Json::Value& holiday, int refYear = 0);
    std::string CheckHoliday(std::string date, int refYear = 0);
    std::string ResolveDate(const std::string& date, int offsetDays, int refYear = 0);

    int LoadFromJson(Json::Value& entry);

    // Map a UI dayIndex (INX_SUN..INX_FRI_SAT) to its INX_DAY_MASK_* bitmask.
    // A custom mask or an odd/even index is returned unchanged, matching the
    // switch this replaces: both the live scheduler and the calendar preview
    // resolve day selections through here so they cannot drift apart.
    static int DayIndexToMask(int dayIndex);

    // For an INX_ODD_DAY / INX_EVEN_DAY entry, does the given day's parity
    // (counted from the FPP epoch, the first commit on 2013-07-15) match this
    // entry's odd/even selection?  Meaningless for non-odd/even entries.
    bool IsOddEvenMatch(time_t dayTime) const;

    // 'now' is taken once per schedule load and passed to every call, so
    // that every occurrence of the load is anchored to the same week.
    void pushStartEndTimes(int day, int &delta, time_t deltaThreshold, time_t now);

    // Occurrence expansion anchored to an absolute calendar date rather than to
    // an offset from today.  pushStartEndTimes() can only ever describe the
    // rolling window fppd actually schedules out; these let the schedule be
    // expanded over an arbitrary range for the calendar preview.
    void GetDateRangeForYear(int year, int& sDate, int& eDate);
    // Whether the entry's date range includes the day 'when' falls on.  Both
    // the live schedule and the calendar ask this, so that they agree.
    bool DateRangeIncludes(time_t when);
    // Look the dates up again when next asked, and warn again about a year
    // that has none.
    void ForgetYearDates() { m_yearDates.clear(); }
    bool OccursOnDate(int year, int month, int mday);
    void GetOccurrencesOnDate(int year, int month, int mday,
                              std::vector<std::pair<time_t, time_t>>& occurrences);

    void GetTimeFromSun(time_t& when, const std::string info,
                        const int infoOffset, int& h, int& m, int& s);

    Json::Value GetJson(void);

    bool enabled;
    std::string playlist;
    bool sequence;
    std::string command;
    Json::Value args;
    bool multisyncCommand;
    std::string multisyncHosts;

    int dayIndex;
    int startHour;
    int startMinute;
    int startSecond;
    int endHour;
    int endMinute;
    int endSecond;
    bool repeat;
    int repeatInterval;

    std::vector<std::pair<int, int>> startEndSeconds;
    std::vector<std::pair<time_t, time_t>> startEndTimes;

    int startDate; // YYYYMMDD format as an integer
    int endDate;   // YYYYMMDD format as an integer
    int stopType;

    int startTimeOffset;
    int endTimeOffset;
    int startDateOffset; // days, applied only when startDate is a holiday name
    int endDateOffset;   // days, applied only when endDate is a holiday name
    std::string startTimeStr;
    std::string endTimeStr;
    std::string startDateStr;
    std::string endDateStr;

private:
    // The start and end date looked up for a year, for DateRangeIncludes().
    // Kept because it asks for every day; never saved or reported.
    struct YearDates {
        int sDate; // as GetDateRangeForYear() has them
        int eDate;
        long startDay; // days since 1970-01-01, with the date offset added: can
        long endDay;   // be in the year before or after
    };
    const YearDates& DatesForYear(int year);

    std::map<int, YearDates> m_yearDates;
};
