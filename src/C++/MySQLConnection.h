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

#ifndef FIX_MYSQLCONNECTION_H
#define FIX_MYSQLCONNECTION_H

// Defines HAVE_MYSQL for a program built against an install that has it (#137); within the library's own
// build, and in builds with no build tree, config.h or -DHAVE_MYSQL does instead.
#ifndef SWIG
#if __has_include("QuickFIXBuildConfig.h")
#include "QuickFIXBuildConfig.h"
#endif
#endif

#ifndef HAVE_MYSQL
#error MySQLConnection.h included, but HAVE_MYSQL not defined
#endif

#ifdef HAVE_MYSQL

#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786 4290)
#pragma comment(lib, "libMySQL")
#endif

#include "DatabaseConnectionID.h"
#include "DatabaseConnectionPool.h"
#include "Exceptions.h"
#include "Mutex.h"
#include "Utility.h"
#include <algorithm>
#include <errmsg.h>
#include <mysql.h>
#include <string>
#include <vector>

#undef MYSQL_PORT

namespace FIX
{
class MySQLQuery
{
public:
    MySQLQuery(const std::string &query) : m_result(0), m_query(query) {}

    ~MySQLQuery()
    {
        if (m_result)
        {
            mysql_free_result(m_result);
        }
    }

    bool execute(MYSQL *pConnection)
    {
        int retry = 0;

        do
        {
            if (m_result)
            {
                mysql_free_result(m_result);
            }
            int errcode = mysql_real_query(pConnection, m_query.data(), m_query.size());
            m_result = mysql_store_result(pConnection);
            if (errcode == 0)
            {
                return true;
            }
            m_status = mysql_errno(pConnection);
            m_reason = mysql_error(pConnection);
            mysql_ping(pConnection);
            retry++;
        } while (retry <= 1);
        return success();
    }

    bool success() { return m_status == 0; }

    int rows() { return (int)mysql_num_rows(m_result); }

    const std::string &reason() { return m_reason; }

    char *getValue(int row, int column)
    {
        if (m_rows.empty())
        {
            mysql_data_seek(m_result, 0);
            MYSQL_ROW row = 0;
            while ((row = mysql_fetch_row(m_result)))
            {
                m_rows.push_back(row);
            }
        }
        return m_rows[row][column];
    }

#ifndef SWIG
    /// Appends every row's value in a column, whole: getValue's C string stops at a NUL, which a data field can hold.
    void getValues(int column, std::vector<std::string> &values)
    {
        mysql_data_seek(m_result, 0);
        while (MYSQL_ROW row = mysql_fetch_row(m_result))
        {
            values.emplace_back(row[column], mysql_fetch_lengths(m_result)[column]);
        }
    }
#endif

    void throwException() EXCEPT(IOException)
    {
        if (!success())
        {
            throw IOException("Query failed [" + m_query + "] " + reason());
        }
    }

private:
    MYSQL_RES *m_result;
    int m_status;
    std::string m_query;
    std::string m_reason;
    std::vector<MYSQL_ROW> m_rows;
};

class MySQLConnection
{
public:
    MySQLConnection(const DatabaseConnectionID &id) : m_connectionID(id) { connect(); }

    MySQLConnection(const std::string &database, const std::string &user, const std::string &password,
                    const std::string &host, unsigned short port)
        : m_connectionID(database, user, password, host, port)
    {
        connect();
    }

    ~MySQLConnection()
    {
        if (m_pConnection)
        {
            mysql_close(m_pConnection);
        }
    }

    const DatabaseConnectionID &connectionID() { return m_connectionID; }

    bool connected()
    {
        Locker locker(m_mutex);
        return mysql_ping(m_pConnection) == 0;
    }

    bool reconnect()
    {
        Locker locker(m_mutex);
        return mysql_ping(m_pConnection) == 0;
    }

    bool execute(MySQLQuery &pQuery)
    {
        Locker locker(m_mutex);
        return pQuery.execute(m_pConnection);
    }

#ifndef SWIG
    /// Executes statements that return no rows in one transaction: either all of them take effect or none does (#324).
    /// In tables that have no transactions, MyISAM's for one, each takes effect by itself.
    void executeTogether(const std::vector<std::string> &statements) EXCEPT(IOException)
    {
        std::string reason;
        const auto run = [this, &reason](const std::string &statement)
        {
            if (mysql_real_query(m_pConnection, statement.data(), statement.size()) == 0)
            {
                return true;
            }
            reason = "Query failed [" + statement + "] " + mysql_error(m_pConnection);
            return false;
        };

        Locker locker(m_mutex);
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            // The client makes a lost connection again by itself, but not during a transaction: the statement fails.
            if (run("START TRANSACTION") && std::ranges::all_of(statements, run) && run("COMMIT"))
            {
                return;
            }
            mysql_rollback(m_pConnection);
            mysql_ping(m_pConnection);
        }
        throw IOException(reason);
    }

    /// A value as a string literal this connection reads back as the same bytes. Single quotes, because with
    /// ANSI_QUOTES a double-quoted string is an identifier. Oracle's client can refuse to escape without knowing the
    /// quote character, which is known here; doubling it is then what the server's mode calls for.
    std::string quote(const std::string &value)
    {
        std::string escaped((value.size() * 2) + 1, '\0');
        Locker locker(m_mutex);
        const unsigned long length =
            mysql_real_escape_string(m_pConnection, escaped.data(), value.data(), (unsigned long)value.size());
        if (length == (unsigned long)-1)
        {
            escaped = value;
            string_replace("'", "''", escaped);
        }
        else
        {
            escaped.resize(length);
        }
        return "'" + escaped + "'";
    }
#endif

private:
    void connect()
    {
        unsigned short port = m_connectionID.getPort();
        m_pConnection = mysql_init(NULL);
        if (!mysql_real_connect(m_pConnection, m_connectionID.getHost().c_str(), m_connectionID.getUser().c_str(),
                                m_connectionID.getPassword().c_str(), m_connectionID.getDatabase().c_str(), port, 0, 0))
        {
            // The destructor will not run, and a ping of this handle would only replace the reason with its own.
            const std::string reason = mysql_error(m_pConnection);
            mysql_close(m_pConnection);
            throw ConfigError(std::string("Unable to connect to mysql database: ") + "'" +
                              m_connectionID.getDatabase() + "': " + m_connectionID.getUser() + '@' +
                              m_connectionID.getHost() + ":" + std::to_string(port) + " [" + reason + "]");
        }

#if (MYSQL_VERSION_ID > 80000)
        bool reconnect = true;
        mysql_options(m_pConnection, MYSQL_OPT_RECONNECT, &reconnect);
#else
        my_bool reconnect = 1;
        mysql_options(m_pConnection, MYSQL_OPT_RECONNECT, static_cast<char *>(&reconnect));
#endif
    }

    MYSQL *m_pConnection;
    DatabaseConnectionID m_connectionID;
    Mutex m_mutex;
};

typedef DatabaseConnectionPool<MySQLConnection> MySQLConnectionPool;
typedef std::unique_ptr<MySQLConnectionPool> MySQLConnectionPoolPtr;
} // namespace FIX

#endif // FIX_MYSQLCONNECTION_H
#endif // HAVE_MYSQL
