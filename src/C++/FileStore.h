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

#ifndef FIX_FILESTORE_H
#define FIX_FILESTORE_H

#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786 4290)
#endif

#include "MessageStore.h"
#include "SessionSettings.h"
#include <cstdint>
#include <fstream>
#include <string>

namespace FIX
{
class Session;

/// Creates a file based implementation of MessageStore.
class FileStoreFactory : public MessageStoreFactory
{
public:
    FileStoreFactory(const SessionSettings &settings) : m_settings(settings) {};
    FileStoreFactory(const std::string &path) : m_path(path) {};

    MessageStore *create(const UtcTimeStamp &, const SessionID &);
    void destroy(MessageStore *);

private:
    std::string m_path;
    SessionSettings m_settings;
};
/*! @} */

/**
 * File based implementation of MessageStore.
 *
 * Four files are created by this implementation.  One for storing outgoing
 * messages, one for indexing message locations, one for storing sequence numbers,
 * and one for storing the session creation time.
 *
 * The formats of the files are:<br>
 * &nbsp;&nbsp;
 *   [path]+[BeginString]-[SenderCompID]-[TargetCompID].body<br>
 * &nbsp;&nbsp;
 *   [path]+[BeginString]-[SenderCompID]-[TargetCompID].header<br>
 * &nbsp;&nbsp;
 *   [path]+[BeginString]-[SenderCompID]-[TargetCompID].seqnums<br>
 * &nbsp;&nbsp;
 *   [path]+[BeginString]-[SenderCompID]-[TargetCompID].session<br>
 *
 *
 * The messages file is a pure stream of %FIX messages.<br><br>
 * The header file has an entry for each of them, which ends in a space, in the format of<br>
 * &nbsp;&nbsp;
 *   [MsgSeqNum],[offset],[size]<br>
 * What a power loss or a failed write can leave at its end, NULs or half an entry, is followed by an
 * exclamation mark and a space. What is not an entry is ignored.<br><br>
 * The sequence number file is in the format of<br>
 * &nbsp;&nbsp;
 *   [SenderMsgSeqNum] : [TargetMsgSeqNum]<br><br>
 * The session file is a UTC timestamp in the format of<br>
 * &nbsp;&nbsp;
 *   YYYYMMDD-HH:MM:SS
 */
class FileStore : public MessageStore
{
public:
    FileStore(const UtcTimeStamp &now, std::string, const SessionID &sessionID);
    virtual ~FileStore();

    bool set(SEQNUM, const std::string &) EXCEPT(IOException);
    void get(SEQNUM, SEQNUM, std::vector<std::string> &) const EXCEPT(IOException);

    SEQNUM getNextSenderMsgSeqNum() const EXCEPT(IOException);
    SEQNUM getNextTargetMsgSeqNum() const EXCEPT(IOException);
    void setNextSenderMsgSeqNum(SEQNUM value) EXCEPT(IOException);
    void setNextTargetMsgSeqNum(SEQNUM value) EXCEPT(IOException);
    void incrNextSenderMsgSeqNum() EXCEPT(IOException);
    void incrNextTargetMsgSeqNum() EXCEPT(IOException);

    UtcTimeStamp getCreationTime() const EXCEPT(IOException);

    void reset(const UtcTimeStamp &now) EXCEPT(IOException);
    void refresh() EXCEPT(IOException);

protected:
    /// With sync, the store waits for all it writes to reach the disk.
    FileStore(const UtcTimeStamp &now, std::string, const SessionID &sessionID, bool sync);

private:
    typedef std::pair<int64_t, std::size_t> OffsetSize;
    typedef std::map<SEQNUM, OffsetSize> NumToOffset;

    /// Opens the session's files, creating those that do not exist, and takes the messages and numbers they hold. The
    /// store changes only once all of that has worked.
    void open(const UtcTimeStamp &now);
    /// Reads the files into cache and offsets, and whether the header file ends in half an entry or in NULs. Returns
    /// whether they hold a creation time.
    bool readFiles(FILE *headerFile, FILE *seqNumsFile, FILE *sessionFile, MemoryStore &cache, NumToOffset &offsets,
                   bool &halfEntry) const;
    bool readFromFile(int64_t offset, int size, std::string &msg);
    void setSeqNum();
    /// In a store that syncs, waits for what a file holds to reach the disk.
    void syncFile(FILE *file, const std::string &fileName) const;
    /// The same for the names in the store's folder, which syncing a file does not cover.
    void syncFolder() const;

    bool get(SEQNUM, std::string &) const EXCEPT(IOException);

    MemoryStore m_cache;
    NumToOffset m_offsets;
    bool m_halfEntry = false; // whether the header file may end in one, or in NULs

    std::string m_msgFileName;
    std::string m_headerFileName;
    std::string m_seqNumsFileName;
    std::string m_sessionFileName;

    FILE *m_msgFile;
    FILE *m_headerFile;
    FILE *m_seqNumsFile;
    FILE *m_sessionFile;

    const bool m_sync;
};

/**
 * A FileStore that waits for each write to reach the disk, made by FileStoreFactory when a session sets
 * FileStoreSync=Y (#152).
 *
 * FileStore's writes reach the operating system at once, so they survive the process crashing, but not
 * the host: an operating system crash or a power loss can lose stored messages and sequence numbers.
 * This one fdatasync()s after every write, at the cost of the device's write latency on each message, and
 * fsync()s its folder when it has made or replaced files.
 */
class SyncFileStore : public FileStore
{
public:
    SyncFileStore(const UtcTimeStamp &now, std::string path, const SessionID &sessionID)
        : FileStore(now, path, sessionID, true)
    {
    }
};
} // namespace FIX

#endif // FIX_FILESTORE_H
