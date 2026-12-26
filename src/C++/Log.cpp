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

#include "Log.h"

#include <new>
#include <pthread.h>

namespace FIX
{
// A process made with fork gets a new lock, since a thread it does not have may hold the one it has a copy of (#342).
// The fork does not wait for that thread, which may be writing to a pipe that nobody reads.
Mutex ScreenLog::s_mutex = []
{
    pthread_atfork(nullptr, nullptr, [] { new (&s_mutex) Mutex; });
    return Mutex();
}();

Log *ScreenLogFactory::create()
{
    bool incoming, outgoing, event;
    init(m_settings.get(), incoming, outgoing, event);
    return new ScreenLog(incoming, outgoing, event);
}

Log *ScreenLogFactory::create(const SessionID &sessionID)
{
    Dictionary settings;
    if (m_settings.has(sessionID))
    {
        settings = m_settings.get(sessionID);
    }

    bool incoming, outgoing, event;
    init(settings, incoming, outgoing, event);
    return new ScreenLog(sessionID, incoming, outgoing, event);
}

void ScreenLogFactory::init(const Dictionary &settings, bool &incoming, bool &outgoing, bool &event) const
{
    if (m_useSettings)
    {
        incoming = true;
        outgoing = true;
        event = true;

        if (settings.has(SCREEN_LOG_SHOW_INCOMING))
        {
            incoming = settings.getBool(SCREEN_LOG_SHOW_INCOMING);
        }
        if (settings.has(SCREEN_LOG_SHOW_OUTGOING))
        {
            outgoing = settings.getBool(SCREEN_LOG_SHOW_OUTGOING);
        }
        if (settings.has(SCREEN_LOG_SHOW_EVENTS))
        {
            event = settings.getBool(SCREEN_LOG_SHOW_EVENTS);
        }
    }
    else
    {
        incoming = m_incoming;
        outgoing = m_outgoing;
        event = m_event;
    }
}

void ScreenLogFactory::destroy(Log *pLog) { delete pLog; }
} // namespace FIX
