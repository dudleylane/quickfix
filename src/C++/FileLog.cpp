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

#include "FileLog.h"

namespace FIX
{
namespace
{
/// The log all the transports of a factory share. Its calls take a lock, as a session's take the session's.
class SharedFileLog : public FileLog
{
public:
    using FileLog::FileLog;

    void clear() override
    {
        Locker l(m_mutex);
        FileLog::clear();
    }
    void backup() override
    {
        Locker l(m_mutex);
        FileLog::backup();
    }
    void onIncoming(const std::string &value) override
    {
        Locker l(m_mutex);
        FileLog::onIncoming(value);
    }
    void onOutgoing(const std::string &value) override
    {
        Locker l(m_mutex);
        FileLog::onOutgoing(value);
    }
    void onEvent(const std::string &value) override
    {
        Locker l(m_mutex);
        FileLog::onEvent(value);
    }

private:
    Mutex m_mutex;
};
} // namespace

Log *FileLogFactory::create()
{
    if (!m_globalLog)
    {
        std::string path = m_path;
        std::string backupPath = m_backupPath;
        if (path.empty())
        {
            const Dictionary &settings = m_settings.get();
            path = settings.getString(FILE_LOG_PATH);
            backupPath = settings.has(FILE_LOG_BACKUP_PATH) ? settings.getString(FILE_LOG_BACKUP_PATH) : path;
        }
        m_globalLog = new SharedFileLog(path, backupPath);
    }
    ++m_globalLogCount;
    return m_globalLog;
}

Log *FileLogFactory::create(const SessionID &s)
{
    if (m_path.size() && m_backupPath.size())
    {
        return new FileLog(m_path, m_backupPath, s);
    }
    if (m_path.size())
    {
        return new FileLog(m_path, s);
    }

    std::string path;
    std::string backupPath;
    Dictionary settings = m_settings.get(s);
    path = settings.getString(FILE_LOG_PATH);
    backupPath = path;
    if (settings.has(FILE_LOG_BACKUP_PATH))
    {
        backupPath = settings.getString(FILE_LOG_BACKUP_PATH);
    }

    if (settings.has(FILE_LOG_FLUSH) && !settings.getBool(FILE_LOG_FLUSH))
    {
        return new BufferedFileLog(path, backupPath, s);
    }
    return new FileLog(path, backupPath, s);
}

void FileLogFactory::destroy(Log *pLog)
{
    if (pLog != m_globalLog)
    {
        delete pLog;
    }
    else if (pLog && --m_globalLogCount == 0)
    {
        delete pLog;
        m_globalLog = 0;
    }
}

FileLog::FileLog(const std::string &path) { init(path, path, "GLOBAL"); }

FileLog::FileLog(const std::string &path, const std::string &backupPath) { init(path, backupPath, "GLOBAL"); }

FileLog::FileLog(const std::string &path, const SessionID &s) { init(path, path, generatePrefix(s)); }

FileLog::FileLog(const std::string &path, const std::string &backupPath, const SessionID &s)
{
    init(path, backupPath, generatePrefix(s));
}

std::string FileLog::generatePrefix(const SessionID &s)
{
    const std::string &begin = s.getBeginString().getString();
    const std::string &sender = s.getSenderCompID().getString();
    const std::string &target = s.getTargetCompID().getString();
    const std::string &qualifier = s.getSessionQualifier();

    std::string prefix = begin + "-" + sender + "-" + target;
    if (qualifier.size())
    {
        prefix += "-" + qualifier;
    }

    return prefix;
}

void FileLog::init(std::string path, std::string backupPath, const std::string &prefix)
{
    file_mkdir(path.c_str());
    file_mkdir(backupPath.c_str());

    if (path.empty())
    {
        path = ".";
    }
    if (backupPath.empty())
    {
        backupPath = path;
    }

    m_fullPrefix = file_appendpath(path, prefix + ".");
    m_fullBackupPrefix = file_appendpath(backupPath, prefix + ".");

    m_messagesFileName = m_fullPrefix + "messages.current.log";
    m_eventFileName = m_fullPrefix + "event.current.log";

    m_messages.open(m_messagesFileName.c_str(), std::ios::out | std::ios::app);
    if (!m_messages.is_open())
    {
        throw ConfigError("Could not open messages file: " + m_messagesFileName);
    }
    m_event.open(m_eventFileName.c_str(), std::ios::out | std::ios::app);
    if (!m_event.is_open())
    {
        throw ConfigError("Could not open event file: " + m_eventFileName);
    }
}

FileLog::~FileLog()
{
    m_messages.close();
    m_event.close();
}

void FileLog::clear()
{
    m_messages.close();
    m_event.close();

    m_messages.open(m_messagesFileName.c_str(), std::ios::out | std::ios::trunc);
    m_event.open(m_eventFileName.c_str(), std::ios::out | std::ios::trunc);
}

void FileLog::backup()
{
    m_messages.close();
    m_event.close();

    int i = 0;
    while (true)
    {
        std::stringstream messagesFileName;
        std::stringstream eventFileName;

        messagesFileName << m_fullBackupPrefix << "messages.backup." << ++i << ".log";
        eventFileName << m_fullBackupPrefix << "event.backup." << i << ".log";
        FILE *messagesLogFile = file_fopen(messagesFileName.str().c_str(), "r");
        FILE *eventLogFile = file_fopen(eventFileName.str().c_str(), "r");

        if (messagesLogFile == NULL && eventLogFile == NULL)
        {
            file_rename(m_messagesFileName.c_str(), messagesFileName.str().c_str());
            file_rename(m_eventFileName.c_str(), eventFileName.str().c_str());
            m_messages.open(m_messagesFileName.c_str(), std::ios::out | std::ios::trunc);
            m_event.open(m_eventFileName.c_str(), std::ios::out | std::ios::trunc);
            return;
        }

        if (messagesLogFile != NULL)
        {
            file_fclose(messagesLogFile);
        }
        if (eventLogFile != NULL)
        {
            file_fclose(eventLogFile);
        }
    }
}

} // namespace FIX
