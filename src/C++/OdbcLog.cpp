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

#ifdef HAVE_ODBC

#include "DatabaseLogOutages.h"
#include "DatabaseLogText.h"
#include "OdbcLog.h"
#include "SessionID.h"
#include "SessionSettings.h"
#include "Utility.h"
#include <fstream>
#include <iostream>

namespace FIX
{

const std::string OdbcLogFactory::DEFAULT_USER = "sa";
const std::string OdbcLogFactory::DEFAULT_PASSWORD = "";
const std::string OdbcLogFactory::DEFAULT_CONNECTION_STRING = "DATABASE=quickfix;DRIVER={SQL Server};SERVER=(local);";

OdbcLog::OdbcLog(const SessionID &s, const std::string &user, const std::string &password,
                 const std::string &connectionString)
{
    init();
    m_pSessionID = new SessionID(s);
    m_pConnection = new OdbcConnection(user, password, connectionString);
}

OdbcLog::OdbcLog(const std::string &user, const std::string &password, const std::string &connectionString)
    : m_pSessionID(0)
{
    init();
    m_pConnection = new OdbcConnection(user, password, connectionString);
}

void OdbcLog::init()
{
    setIncomingTable("messages_log");
    setOutgoingTable("messages_log");
    setEventTable("event_log");
}

OdbcLog::~OdbcLog()
{
    DatabaseLogOutages::logDeleted(this);
    delete m_pSessionID;
    delete m_pConnection;
}

OdbcLogFactory::OdbcLogFactory(const std::string &user, const std::string &password,
                               const std::string &connectionString)
    : m_user(user), m_password(password), m_connectionString(connectionString), m_useSettings(false)
{
}

OdbcLogFactory::OdbcLogFactory()
    : m_user(DEFAULT_USER), m_password(DEFAULT_PASSWORD), m_connectionString(DEFAULT_CONNECTION_STRING),
      m_useSettings(false)
{
}

OdbcLogFactory::~OdbcLogFactory() {}

Log *OdbcLogFactory::create()
{
    std::string database;
    std::string user;
    std::string connectionString;

    init(m_settings.get(), database, user, connectionString);
    OdbcLog *result = new OdbcLog(database, user, connectionString);
    initLog(m_settings.get(), *result);
    return result;
}

Log *OdbcLogFactory::create(const SessionID &s)
{
    std::string database;
    std::string user;
    std::string connectionString;

    Dictionary settings;
    if (m_settings.has(s))
    {
        settings = m_settings.get(s);
    }

    init(settings, database, user, connectionString);
    OdbcLog *result = new OdbcLog(s, database, user, connectionString);
    initLog(settings, *result);
    return result;
}

void OdbcLogFactory::init(const Dictionary &settings, std::string &user, std::string &password,
                          std::string &connectionString)
{
    user = DEFAULT_USER;
    password = DEFAULT_PASSWORD;
    connectionString = DEFAULT_CONNECTION_STRING;

    if (m_useSettings)
    {
        try
        {
            user = settings.getString(ODBC_LOG_USER);
        }
        catch (ConfigError &)
        {
        }

        try
        {
            password = settings.getString(ODBC_LOG_PASSWORD);
        }
        catch (ConfigError &)
        {
        }

        try
        {
            connectionString = settings.getString(ODBC_LOG_CONNECTION_STRING);
        }
        catch (ConfigError &)
        {
        }
    }
    else
    {
        user = m_user;
        password = m_password;
        connectionString = m_connectionString;
    }
}

void OdbcLogFactory::initLog(const Dictionary &settings, OdbcLog &log)
{
    try
    {
        log.setIncomingTable(settings.getString(ODBC_LOG_INCOMING_TABLE));
    }
    catch (ConfigError &)
    {
    }

    try
    {
        log.setOutgoingTable(settings.getString(ODBC_LOG_OUTGOING_TABLE));
    }
    catch (ConfigError &)
    {
    }

    try
    {
        log.setEventTable(settings.getString(ODBC_LOG_EVENT_TABLE));
    }
    catch (ConfigError &)
    {
    }
}

void OdbcLogFactory::destroy(Log *pLog) { delete pLog; }

void OdbcLog::clear()
{
    std::stringstream whereClause;

    whereClause << "WHERE ";

    if (m_pSessionID)
    {
        whereClause << "BeginString = " << odbcQuote(m_pSessionID->getBeginString().getValue()) << " "
                    << "AND SenderCompID = " << odbcQuote(m_pSessionID->getSenderCompID().getValue()) << " "
                    << "AND TargetCompID = " << odbcQuote(m_pSessionID->getTargetCompID().getValue()) << " ";

        if (m_pSessionID->getSessionQualifier().size())
        {
            whereClause << "AND session_qualifier = " << odbcQuote(m_pSessionID->getSessionQualifier());
        }
        else
        {
            whereClause << "AND session_qualifier IS NULL";
        }
    }
    else
    {
        whereClause << "BeginString IS NULL AND SenderCompID IS NULL AND TargetCompID IS NULL";
    }

    std::stringstream incomingQuery;
    std::stringstream outgoingQuery;
    std::stringstream eventQuery;

    incomingQuery << "DELETE FROM " << m_incomingTable << " " << whereClause.str();
    outgoingQuery << "DELETE FROM " << m_outgoingTable << " " << whereClause.str();
    eventQuery << "DELETE FROM " << m_eventTable << " " << whereClause.str();

    OdbcQuery incoming(incomingQuery.str());
    OdbcQuery outgoing(outgoingQuery.str());
    OdbcQuery event(eventQuery.str());
    for (auto *query : {&incoming, &outgoing, &event})
    {
        if (!m_pConnection->execute(*query))
        {
            std::cerr << "OdbcLog: clear() did not delete the log's rows: " +
                             DatabaseLogOutages::firstLine(query->reason()) + "\n";
        }
    }
}

void OdbcLog::backup() {}

void OdbcLog::insert(const std::string &table, const std::string value)
{
    UtcTimeStamp time = UtcTimeStamp::now();
    int year, month, day, hour, minute, second, millis;
    time.getYMD(year, month, day);
    time.getHMS(hour, minute, second, millis);

    char sqlTime[100];
    STRING_SPRINTF(sqlTime, "%d-%02d-%02d %02d:%02d:%02d.%003d", year, month, day, hour, minute, second, millis);

    std::stringstream queryString;
    queryString << "INSERT INTO " << table << " "
                << "(time, beginstring, sendercompid, targetcompid, session_qualifier, text) "
                << "VALUES ("
                << "{ts '" << sqlTime << "'},";

    if (m_pSessionID)
    {
        queryString << odbcQuote(m_pSessionID->getBeginString().getValue()) << ","
                    << odbcQuote(m_pSessionID->getSenderCompID().getValue()) << ","
                    << odbcQuote(m_pSessionID->getTargetCompID().getValue()) << ",";
        if (m_pSessionID->getSessionQualifier() == "")
        {
            queryString << "NULL" << ",";
        }
        else
        {
            queryString << odbcQuote(m_pSessionID->getSessionQualifier()) << ",";
        }
    }
    else
    {
        queryString << "NULL, NULL, NULL, NULL, ";
    }

    queryString << "?)";

    // ODBC does not say how the server keeps text, so only ASCII is written as it is.
    OdbcQuery query(queryString.str(), databaseLogText(value, false));
    if (m_pConnection->execute(query))
    {
        DatabaseLogOutages::rowWritten(this);
    }
    else
    {
        DatabaseLogOutages::rowLost(this, m_pSessionID ? "OdbcLog " + m_pSessionID->toString() : "OdbcLog",
                                    query.reason());
    }
}

} // namespace FIX

#endif
