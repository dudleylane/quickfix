/****************************************************************************
** Copyright (c) 2001-2014
**
** This file is part of the QuickFIX FIX Engine
**
** This file may be distributed under the terms of the quickfixengine.org
** license as defined by quickfixengine.org and appearing in the file
** LICENSE included in the packaging of this file.
**
** This file is provided AS IS with NO WARRANTY OF ANY KIND, INCLUDING THE
** WARRANTY OF DESIGN, MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE.
**
** See http://www.quickfixengine.org/LICENSE for licensing information.
**
** Contact ask@quickfixengine.org if any conditions of this licensing are
** not clear to you.
**
****************************************************************************/

#include "config.h"

#include "TimeRange.h"
#include "Utility.h"

namespace FIX
{
namespace
{
// The date on which the daily range that holds this time started: a time of day before the start belongs to the range
// that began the day before.
int rangeStartDate(const DateTime &time, const DateTime &start)
{
    return time.getJulianDate() - (UtcTimeOnly(time) < UtcTimeOnly(start) ? 1 : 0);
}
} // namespace

TimeRange::TimeRange(const UtcTimeOnly &startTime, const UtcTimeOnly &endTime, int startDay, int endDay)
    : m_startTime(startTime), m_endTime(endTime), m_startDay(startDay), m_endDay(endDay), m_useLocalTime(false)
{
    if (startDay > 0 && endDay > 0 && startDay == endDay && endTime > startTime)
    {
        m_endTime = m_startTime;
    }
}

TimeRange::TimeRange(const LocalTimeOnly &startTime, const LocalTimeOnly &endTime, int startDay, int endDay)
    : m_startTime(startTime), m_endTime(endTime), m_startDay(startDay), m_endDay(endDay), m_useLocalTime(true)
{
    if (startDay > 0 && endDay > 0 && startDay == endDay && endTime > startTime)
    {
        m_endTime = m_startTime;
    }
}

int TimeRange::getRangeStartDate(const DateTime &time, int startDay, const DateTime &startTime)
{
    if (time.getWeekDay() > startDay)
    {
        return time.getJulianDate() - time.getWeekDay() + startDay;
    }
    else if (time.getWeekDay() < startDay)
    {
        return time.getJulianDate() - time.getWeekDay() + startDay - 7;
    }
    else
    {
        if (UtcTimeOnly(time) >= UtcTimeOnly(startTime))
        {
            return time.getJulianDate();
        }
        else
        {
            return time.getJulianDate() - 7;
        }
    }
}

bool TimeRange::isInRange(const DateTime &start, const DateTime &end, const DateTime &time)
{
    UtcTimeOnly timeOnly(time);

    if (start < end)
    {
        return (timeOnly >= start && timeOnly <= end);
    }
    else
    {
        return (timeOnly >= start || timeOnly <= end);
    }
}

bool TimeRange::isInRange(const DateTime &startTime, const DateTime &endTime, int startDay, int endDay,
                          const DateTime &time, int day)
{
    UtcTimeOnly timeOnly(time);

    if (startDay == endDay)
    {
        if (day != startDay)
        {
            return true;
        }
        return isInRange(startTime, endTime, time);
    }
    else if (startDay < endDay)
    {
        if (day < startDay || day > endDay)
        {
            return false;
        }
        else if (day == startDay && timeOnly < startTime)
        {
            return false;
        }
        else if (day == endDay && timeOnly > endTime)
        {
            return false;
        }
    }
    else if (startDay > endDay)
    {
        if (day < startDay && day > endDay)
        {
            return false;
        }
        else if (day == startDay && timeOnly < startTime)
        {
            return false;
        }
        else if (day == endDay && timeOnly > endTime)
        {
            return false;
        }
    }
    return true;
}

bool TimeRange::isInRange(const DateTime &startTime, const DateTime &endTime, int startDay, int endDay,
                          const DateTime &time)
{
    return isInRange(startTime, endTime, startDay, endDay, time, time.getWeekDay());
}

bool TimeRange::isInSameRange(const DateTime &start, const DateTime &end, const DateTime &time1, const DateTime &time2)
{
    // A range is known by the date it started on. The dates of the two times stood for it while start and end were the
    // same, so a session from 17:00 to 17:00 began its new period at 00:00 (#371).
    return isInRange(start, end, time1) && isInRange(start, end, time2) &&
           rangeStartDate(time1, start) == rangeStartDate(time2, start);
}

bool TimeRange::isInSameRange(const DateTime &startTime, const DateTime &endTime, int startDay, int endDay,
                              const DateTime &time1, const DateTime &time2)
{
    return isInRange(startTime, endTime, startDay, endDay, time1) &&
           isInRange(startTime, endTime, startDay, endDay, time2) &&
           getRangeStartDate(time1, startDay, startTime) == getRangeStartDate(time2, startDay, startTime);
}
} // namespace FIX
