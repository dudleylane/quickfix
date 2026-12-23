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

#ifdef HAVE_POSTGRESQL

#include "FieldConvertors.h"
#include "Parser.h"
#include "PortSetting.h"
#include "PostgreSQLStore.h"
#include "SessionID.h"
#include "SessionSettings.h"
#include "Utility.h"
#include <fstream>
#include <string>

namespace FIX
{

const std::string PostgreSQLStoreFactory::DEFAULT_DATABASE = "quickfix";
const std::string PostgreSQLStoreFactory::DEFAULT_USER = "postgres";
const std::string PostgreSQLStoreFactory::DEFAULT_PASSWORD = "";
const std::string PostgreSQLStoreFactory::DEFAULT_HOST = "localhost";
const unsigned short PostgreSQLStoreFactory::DEFAULT_PORT = 0;

namespace
{
std::string sessionIs(PostgreSQLConnection &connection, const SessionID &sessionID)
{
    return "beginstring=" + connection.quote(sessionID.getBeginString().getValue()) +
           " and sendercompid=" + connection.quote(sessionID.getSenderCompID().getValue()) +
           " and targetcompid=" + connection.quote(sessionID.getTargetCompID().getValue()) +
           " and session_qualifier=" + connection.quote(sessionID.getSessionQualifier());
}

std::string sessionValues(PostgreSQLConnection &connection, const SessionID &sessionID)
{
    return connection.quote(sessionID.getBeginString().getValue()) + "," +
           connection.quote(sessionID.getSenderCompID().getValue()) + "," +
           connection.quote(sessionID.getTargetCompID().getValue()) + "," +
           connection.quote(sessionID.getSessionQualifier());
}
} // namespace

PostgreSQLStore::PostgreSQLStore(const UtcTimeStamp &now, const SessionID &sessionID,
                                 const DatabaseConnectionID &connection, PostgreSQLConnectionPool *pool)
    : m_cache(now), m_pConnectionPool(pool), m_sessionID(sessionID)
{
    m_pConnection = m_pConnectionPool->create(connection);
    start();
}

PostgreSQLStore::PostgreSQLStore(const UtcTimeStamp &now, const SessionID &sessionID, const std::string &database,
                                 const std::string &user, const std::string &password, const std::string &host,
                                 unsigned short port)
    : m_cache(now), m_pConnectionPool(0), m_sessionID(sessionID)
{
    m_pConnection = new PostgreSQLConnection(database, user, password, host, port);
    start();
}

PostgreSQLStore::~PostgreSQLStore() { release(); }

void PostgreSQLStore::start()
{
    try
    {
        populateCache();
    }
    catch (...)
    {
        // No destructor runs after a constructor throws.
        release();
        throw;
    }
}

void PostgreSQLStore::release()
{
    if (m_pConnectionPool)
    {
        m_pConnectionPool->destroy(m_pConnection);
    }
    else
    {
        delete m_pConnection;
    }
}

void PostgreSQLStore::populateCache()
{
    std::stringstream queryString;

    queryString << "SELECT creation_time, incoming_seqnum, outgoing_seqnum FROM sessions WHERE "
                << sessionIs(*m_pConnection, m_sessionID);

    PostgreSQLQuery query(queryString.str());
    if (!m_pConnection->execute(query))
    {
        throw ConfigError("Unable to query sessions table");
    }

    int rows = query.rows();
    if (rows > 1)
    {
        throw ConfigError("Multiple entries found for session in database");
    }

    if (rows == 1)
    {
        struct tm time;
        std::string sqlTime = query.getValue(0, 0);
        strptime(sqlTime.c_str(), "%Y-%m-%d %H:%M:%S", &time);
        m_cache.setCreationTime(UtcTimeStamp(&time));
        m_cache.setNextTargetMsgSeqNum(std::stoull(query.getValue(0, 1)));
        m_cache.setNextSenderMsgSeqNum(std::stoull(query.getValue(0, 2)));
    }
    else
    {
        UtcTimeStamp time = m_cache.getCreationTime();
        char sqlTime[100];
        int year, month, day, hour, minute, second, millis;
        time.getYMD(year, month, day);
        time.getHMS(hour, minute, second, millis);
        STRING_SPRINTF(sqlTime, "%d-%02d-%02d %02d:%02d:%02d", year, month, day, hour, minute, second);
        std::stringstream queryString2;
        queryString2 << "INSERT INTO sessions (beginstring, sendercompid, targetcompid, session_qualifier,"
                     << "creation_time, incoming_seqnum, outgoing_seqnum) VALUES("
                     << sessionValues(*m_pConnection, m_sessionID) << ","
                     << "'" << sqlTime << "'," << m_cache.getNextTargetMsgSeqNum() << ","
                     << m_cache.getNextSenderMsgSeqNum() << ")";

        PostgreSQLQuery query2(queryString2.str());
        if (!m_pConnection->execute(query2))
        {
            throw ConfigError("Unable to create session in database");
        }
    }
}

MessageStore *PostgreSQLStoreFactory::create(const UtcTimeStamp &now, const SessionID &sessionID)
{
    if (m_useSettings)
    {
        return create(now, sessionID, m_settings.get(sessionID));
    }
    else if (m_useDictionary)
    {
        return create(now, sessionID, m_dictionary);
    }
    else
    {
        DatabaseConnectionID id(m_database, m_user, m_password, m_host, m_port);
        return new PostgreSQLStore(now, sessionID, id, m_connectionPoolPtr.get());
    }
}

MessageStore *PostgreSQLStoreFactory::create(const UtcTimeStamp &now, const SessionID &sessionID,
                                             const Dictionary &settings)
{
    std::string database = DEFAULT_DATABASE;
    std::string user = DEFAULT_USER;
    std::string password = DEFAULT_PASSWORD;
    std::string host = DEFAULT_HOST;
    unsigned short port = DEFAULT_PORT;

    try
    {
        database = settings.getString(POSTGRESQL_STORE_DATABASE);
    }
    catch (ConfigError &)
    {
    }

    try
    {
        user = settings.getString(POSTGRESQL_STORE_USER);
    }
    catch (ConfigError &)
    {
    }

    try
    {
        password = settings.getString(POSTGRESQL_STORE_PASSWORD);
    }
    catch (ConfigError &)
    {
    }

    try
    {
        host = settings.getString(POSTGRESQL_STORE_HOST);
    }
    catch (ConfigError &)
    {
    }

    if (settings.has(POSTGRESQL_STORE_PORT))
    {
        port = getPortSetting(settings, POSTGRESQL_STORE_PORT, true);
    }

    DatabaseConnectionID id(database, user, password, host, port);
    return new PostgreSQLStore(now, sessionID, id, m_connectionPoolPtr.get());
}

void PostgreSQLStoreFactory::destroy(MessageStore *pStore) { delete pStore; }

bool PostgreSQLStore::set(SEQNUM msgSeqNum, const std::string &msg) EXCEPT(IOException)
{
    std::stringstream queryString;
    queryString << "INSERT INTO messages "
                << "(beginstring, sendercompid, targetcompid, session_qualifier, msgseqnum, message) "
                << "VALUES (" << sessionValues(*m_pConnection, m_sessionID) << "," << msgSeqNum << ",$1) "
                << "ON CONFLICT (beginstring, sendercompid, targetcompid, session_qualifier, msgseqnum) "
                << "DO UPDATE SET message = EXCLUDED.message";

    // The column is BYTEA, or TEXT in a database not altered yet, where the server refuses what TEXT cannot hold.
    PostgreSQLQuery query(queryString.str(), msg);
    if (!m_pConnection->execute(query))
    {
        query.throwException();
    }

    return true;
}

void PostgreSQLStore::get(SEQNUM begin, SEQNUM end, std::vector<std::string> &result) const EXCEPT(IOException)
{
    result.clear();
    std::stringstream queryString;
    queryString << "SELECT message FROM messages WHERE " << sessionIs(*m_pConnection, m_sessionID) << " and "
                << "msgseqnum>=" << begin << " and " << "msgseqnum<=" << end << " "
                << "ORDER BY msgseqnum";

    PostgreSQLQuery query(queryString.str());
    query.resultsAsBytes();
    if (!m_pConnection->execute(query))
    {
        query.throwException();
    }

    int rows = query.rows();
    for (int row = 0; row < rows; row++)
    {
        result.push_back(std::string(query.getValue(row, 0), query.getLength(row, 0)));
    }
}

SEQNUM PostgreSQLStore::getNextSenderMsgSeqNum() const EXCEPT(IOException) { return m_cache.getNextSenderMsgSeqNum(); }

SEQNUM PostgreSQLStore::getNextTargetMsgSeqNum() const EXCEPT(IOException) { return m_cache.getNextTargetMsgSeqNum(); }

void PostgreSQLStore::setNextSenderMsgSeqNum(SEQNUM value) EXCEPT(IOException)
{
    std::stringstream queryString;
    queryString << "UPDATE sessions SET outgoing_seqnum=" << value << " WHERE "
                << sessionIs(*m_pConnection, m_sessionID);

    PostgreSQLQuery query(queryString.str());
    if (!m_pConnection->execute(query))
    {
        query.throwException();
    }

    m_cache.setNextSenderMsgSeqNum(value);
}

void PostgreSQLStore::setNextTargetMsgSeqNum(SEQNUM value) EXCEPT(IOException)
{
    std::stringstream queryString;
    queryString << "UPDATE sessions SET incoming_seqnum=" << value << " WHERE "
                << sessionIs(*m_pConnection, m_sessionID);

    PostgreSQLQuery query(queryString.str());
    if (!m_pConnection->execute(query))
    {
        query.throwException();
    }

    m_cache.setNextTargetMsgSeqNum(value);
}

void PostgreSQLStore::incrNextSenderMsgSeqNum() EXCEPT(IOException)
{
    m_cache.incrNextSenderMsgSeqNum();
    setNextSenderMsgSeqNum(m_cache.getNextSenderMsgSeqNum());
}

void PostgreSQLStore::incrNextTargetMsgSeqNum() EXCEPT(IOException)
{
    m_cache.incrNextTargetMsgSeqNum();
    setNextTargetMsgSeqNum(m_cache.getNextTargetMsgSeqNum());
}

UtcTimeStamp PostgreSQLStore::getCreationTime() const EXCEPT(IOException) { return m_cache.getCreationTime(); }

void PostgreSQLStore::reset(const UtcTimeStamp &now) EXCEPT(IOException)
{
    std::stringstream queryString;
    queryString << "DELETE FROM messages WHERE " << sessionIs(*m_pConnection, m_sessionID);

    PostgreSQLQuery query(queryString.str());
    if (!m_pConnection->execute(query))
    {
        query.throwException();
    }

    // The numbers a reset starts from. The store takes them once the database has.
    MemoryStore cache(now);
    UtcTimeStamp time = cache.getCreationTime();

    int year, month, day, hour, minute, second, millis;
    time.getYMD(year, month, day);
    time.getHMS(hour, minute, second, millis);

    char sqlTime[100];
    STRING_SPRINTF(sqlTime, "%d-%02d-%02d %02d:%02d:%02d", year, month, day, hour, minute, second);

    std::stringstream queryString2;
    queryString2 << "UPDATE sessions SET creation_time='" << sqlTime << "', "
                 << "incoming_seqnum=" << cache.getNextTargetMsgSeqNum() << ", "
                 << "outgoing_seqnum=" << cache.getNextSenderMsgSeqNum() << " WHERE "
                 << sessionIs(*m_pConnection, m_sessionID);

    PostgreSQLQuery query2(queryString2.str());
    if (!m_pConnection->execute(query2))
    {
        query2.throwException();
    }
    m_cache = cache;
}

void PostgreSQLStore::refresh() EXCEPT(IOException)
{
    const MemoryStore before = m_cache;
    try
    {
        m_cache.reset(UtcTimeStamp::now());
        populateCache();
    }
    catch (std::exception &e)
    {
        m_cache = before;
        throw IOException(e.what());
    }
}

} // namespace FIX

#endif
