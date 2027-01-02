/* -*- C++ -*- */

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

#ifndef FIX_DATABASEPOOLCHECKS_H
#define FIX_DATABASEPOOLCHECKS_H

#include "TestHelper.h"
#include <SessionSettings.h>

#include "catch_amalgamated.hpp"

#include <cstddef>
#include <filesystem>
#include <iterator>
#include <string>

namespace FIX
{
/// The [DEFAULT] settings of the two sessions that checkPoolSetting() makes stores or logs for.
inline SessionSettings poolSessions(const Dictionary &defaults)
{
    SessionSettings settings;
    settings.set(defaults);
    settings.set(SessionID("FIX.4.2", "POOL", "FIRST"), Dictionary());
    settings.set(SessionID("FIX.4.2", "POOL", "SECOND"), Dictionary());
    return settings;
}

/// What a database factory does with its pool setting (#353): two sessions share a connection with Y, have one each
/// with N, and anything else is refused. makeFactory(settings) returns the factory, and create(factory, sessionID) has
/// it make a session's store or log.
template <typename MakeFactory, typename Create>
void checkPoolSetting(const std::string &key, MakeFactory makeFactory, Create create)
{
    const auto descriptors = []
    {
        return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                             std::filesystem::directory_iterator());
    };
    const auto connections = [&](const std::string &value)
    {
        Dictionary settings = TestSettings::sessionSettings.get();
        settings.setString(CONNECTION_TYPE, "acceptor");
        settings.setString(key, value);
        auto factory = makeFactory(settings);
        const std::ptrdiff_t before = descriptors();
        auto *first = create(factory, SessionID("FIX.4.2", "POOL", "FIRST"));
        auto *second = create(factory, SessionID("FIX.4.2", "POOL", "SECOND"));
        const std::ptrdiff_t opened = descriptors() - before; // a socket for each connection
        factory.destroy(first);
        factory.destroy(second);
        return opened;
    };
    CHECK(connections("Y") == 1);
    CHECK(connections("N") == 2);
    CHECK_THROWS_MATCHES(connections("yes"), ConfigError,
                         Catch::Matchers::Message("Configuration failed: Illegal value yes for " + key));
}
} // namespace FIX

#endif // FIX_DATABASEPOOLCHECKS_H
