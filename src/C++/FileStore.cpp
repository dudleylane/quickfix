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

#include "FileStore.h"
#include "Parser.h"
#include "SessionID.h"
#include "Utility.h"
#include "scope_guard.hpp"
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <inttypes.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#ifdef _MSC_VER
#define FILE_SEEK _fseeki64
#define FILE_TELL _ftelli64
#else
#define FILE_SEEK fseeko
#define FILE_TELL ftello
#endif

namespace
{
auto const seqNumFileFormat = "%" + std::to_string(std::numeric_limits<uint64_t>::digits10 + 1) + "." +
                              std::to_string(std::numeric_limits<uint64_t>::digits10 + 1) + SCNu64;

auto const seqNumPairFileFormat = (seqNumFileFormat + " : " + seqNumFileFormat);

auto constexpr sizeOf64BitSeqNumFile = 43;

void writeAll(int fd, const char *data, std::size_t size, const std::string &fileName)
{
    while (size > 0)
    {
        const ssize_t written = ::write(fd, data, size);
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written <= 0)
        {
            throw FIX::IOException("Unable to write to file " + fileName);
        }
        data += written;
        size -= static_cast<std::size_t>(written);
    }
}

// Writes to the body and header files go to the end whatever the stream's read position.
void appendOnly(FILE *file)
{
    const int fd = fileno(file);
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_APPEND);
}

struct CloseFile
{
    void operator()(FILE *file) const { fclose(file); }
};
using OpenedFile = std::unique_ptr<FILE, CloseFile>;

// Opens a file to read and write it, creating it if it does not exist. One that does keeps what it holds, unless it is
// to start empty.
OpenedFile openFile(const std::string &fileName, const std::string &kind, bool empty = false)
{
    const int fd = ::open(fileName.c_str(), O_RDWR | O_CREAT | (empty ? O_TRUNC : 0), 0666);
    OpenedFile file(fd < 0 ? nullptr : ::fdopen(fd, "r+"));
    if (!file)
    {
        const std::string reason = FIX::error_strerror();
        if (fd >= 0)
        {
            ::close(fd);
        }
        throw FIX::ConfigError("Could not open " + kind + " file: " + fileName + " " + reason);
    }
    return file;
}

// Puts an opened file in the place of the one a store holds, which is closed.
void hold(FILE *&held, OpenedFile &opened) { const OpenedFile previous(std::exchange(held, opened.release())); }

// Ends the names of a reset's files until they take the place of the store's.
auto constexpr NEW_FILE = ".new";

// Puts a file made by a reset in the place of the one a store holds, on disk as well.
void replaceFile(FILE *&held, OpenedFile &made, const std::string &fileName)
{
    if (FIX::file_rename((fileName + NEW_FILE).c_str(), fileName.c_str()) != 0)
    {
        throw FIX::IOException("Could not replace file: " + fileName + " " + FIX::error_strerror());
    }
    hold(held, made);
}

// Fixed width, so one positioned write replaces the record in place (#151).
void writeSeqNums(FILE *file, FIX::SEQNUM sender, FIX::SEQNUM target, const std::string &fileName)
{
    char record[64];
    const int length = snprintf(record, sizeof(record), seqNumPairFileFormat.c_str(), sender, target);
    if (::pwrite(fileno(file), record, static_cast<std::size_t>(length), 0) != length)
    {
        throw FIX::IOException("Unable to write to file " + fileName);
    }
}

void writeCreationTime(FILE *file, const FIX::UtcTimeStamp &time, const std::string &fileName)
{
    rewind(file);
    fprintf(file, "%s", FIX::UtcTimeStampConvertor::convert(time).c_str());
    if (ferror(file))
    {
        throw FIX::IOException("Unable to write to file " + fileName);
    }
    if (fflush(file))
    {
        throw FIX::IOException("Unable to flush file " + fileName);
    }
}
} // namespace
namespace FIX
{
FileStore::FileStore(const UtcTimeStamp &now, std::string path, const SessionID &sessionID)
    : FileStore(now, path, sessionID, false)
{
}

FileStore::FileStore(const UtcTimeStamp &now, std::string path, const SessionID &sessionID, bool sync)
    : m_cache(now), m_msgFile(0), m_headerFile(0), m_seqNumsFile(0), m_sessionFile(0), m_sync(sync)
{
    file_mkdir(path.c_str());

    if (path.empty())
    {
        path = ".";
    }
    const std::string &begin = sessionID.getBeginString().getString();
    const std::string &sender = sessionID.getSenderCompID().getString();
    const std::string &target = sessionID.getTargetCompID().getString();
    const std::string &qualifier = sessionID.getSessionQualifier();

    std::string sessionid = begin + "-" + sender + "-" + target;
    if (qualifier.size())
    {
        sessionid += "-" + qualifier;
    }

    std::string prefix = file_appendpath(path, sessionid + ".");

    m_msgFileName = prefix + "body";
    m_headerFileName = prefix + "header";
    m_seqNumsFileName = prefix + "seqnums";
    m_sessionFileName = prefix + "session";

    try
    {
        open(now);
    }
    catch (IOException &e)
    {
        throw ConfigError(e.what());
    }
}

FileStore::~FileStore()
{
    if (m_msgFile)
    {
        fclose(m_msgFile);
    }
    if (m_headerFile)
    {
        fclose(m_headerFile);
    }
    if (m_seqNumsFile)
    {
        fclose(m_seqNumsFile);
    }
    if (m_sessionFile)
    {
        fclose(m_sessionFile);
    }
}

void FileStore::open(const UtcTimeStamp &now)
{
    OpenedFile message = openFile(m_msgFileName, "body");
    OpenedFile header = openFile(m_headerFileName, "header");
    OpenedFile seqNums = openFile(m_seqNumsFileName, "seqnums");
    OpenedFile session = openFile(m_sessionFileName, "session");
    appendOnly(message.get());
    appendOnly(header.get());

    MemoryStore cache(now);
    NumToOffset offsets;
    bool halfEntry = false;
    if (!readFiles(header.get(), seqNums.get(), session.get(), cache, offsets, halfEntry))
    {
        writeCreationTime(session.get(), now, m_sessionFileName);
    }
    writeSeqNums(seqNums.get(), cache.getNextSenderMsgSeqNum(), cache.getNextTargetMsgSeqNum(), m_seqNumsFileName);

    // All of them, as an earlier run may not have synced what they hold, and the folder, as they may be new.
    syncFile(message.get(), m_msgFileName);
    syncFile(header.get(), m_headerFileName);
    syncFile(seqNums.get(), m_seqNumsFileName);
    syncFile(session.get(), m_sessionFileName);
    syncFolder();

    hold(m_msgFile, message);
    hold(m_headerFile, header);
    hold(m_seqNumsFile, seqNums);
    hold(m_sessionFile, session);
    m_cache = std::move(cache);
    m_offsets = std::move(offsets);
    m_halfEntry = halfEntry;
}

bool FileStore::readFiles(FILE *headerFile, FILE *seqNumsFile, FILE *sessionFile, MemoryStore &cache,
                          NumToOffset &offsets, bool &halfEntry) const
{
    // An entry ends in a space: without it, its size may have been cut. What a power loss or a failed write has damaged
    // costs only itself, as the entries after it are read all the same.
    std::string entry;
    for (int c = getc_unlocked(headerFile); c != EOF; c = getc_unlocked(headerFile))
    {
        if (!std::isspace(c))
        {
            entry += static_cast<char>(c);
            continue;
        }
        SEQNUM msgSeqNum;
        int64_t offset;
        std::size_t size;
        int length = 0;
        if (sscanf(entry.c_str(), "%" SCNu64 ",%" SCNi64 ",%zu%n", &msgSeqNum, &offset, &size, &length) == 3 &&
            static_cast<std::size_t>(length) == entry.size())
        {
            offsets.insert_or_assign(msgSeqNum, std::make_pair(offset, size));
        }
        entry.clear();
    }
    halfEntry = !entry.empty();

    struct stat seqNumsFileStat;
    if (::fstat(fileno(seqNumsFile), &seqNumsFileStat) == 0 && seqNumsFileStat.st_size == sizeOf64BitSeqNumFile)
    {
        SEQNUM sender, target;
        if (FILE_FSCANF(seqNumsFile, "%" SCNu64 " : %" SCNu64, &sender, &target) == 2)
        {
            cache.setNextSenderMsgSeqNum(sender);
            cache.setNextTargetMsgSeqNum(target);
        }
    }
    else // try old int seq num file format
    {
        int sender, target;
        if (FILE_FSCANF(seqNumsFile, "%d : %d", &sender, &target) == 2)
        {
            cache.setNextSenderMsgSeqNum(sender);
            cache.setNextTargetMsgSeqNum(target);
        }
    }

    // writeCreationTime writes 17 characters; 31 still fits a nanosecond timestamp, so a
    // longer token is cut short and fails to convert. The read was unbounded into
    // 22 bytes, and a corrupted file overflowed the stack (#126).
    char time[32];
#ifdef HAVE_FSCANF_S
    const int result = FILE_FSCANF(sessionFile, "%31s", time, 32);
#else
    const int result = FILE_FSCANF(sessionFile, "%31s", time);
#endif

    // A file that cannot be read is not an empty one, whose session would start from 1.
    if (ferror(headerFile) || ferror(seqNumsFile) || ferror(sessionFile))
    {
        throw IOException("Unable to read the files of " + m_sessionFileName);
    }
    if (result != 1)
    {
        return false;
    }
    try
    {
        cache.setCreationTime(UtcTimeStampConvertor::convert(time));
    }
    catch (FieldConvertError &)
    {
        // The creation time decides session resets, so fail rather than guess.
        throw IOException("Unreadable creation time in " + m_sessionFileName + ": " + time);
    }
    return true;
}

MessageStore *FileStoreFactory::create(const UtcTimeStamp &now, const SessionID &sessionID)
{
    if (m_path.size())
    {
        return new FileStore(now, m_path, sessionID);
    }

    std::string path;
    Dictionary settings = m_settings.get(sessionID);
    path = settings.getString(FILE_STORE_PATH);
    if (settings.has(FILE_STORE_SYNC) && settings.getBool(FILE_STORE_SYNC))
    {
        return new SyncFileStore(now, path, sessionID);
    }
    return new FileStore(now, path, sessionID);
}

void FileStoreFactory::destroy(MessageStore *pStore) { delete pStore; }

bool FileStore::set(SEQNUM msgSeqNum, const std::string &msg) EXCEPT(IOException)
{
    // The body and header files are written through their descriptors, in append mode, and the stdio
    // streams are kept for reading. Seeking both streams to the end, telling, printing and flushing each
    // took about five syscalls per message; this takes three (#151).
    const off_t offset = ::lseek(fileno(m_msgFile), 0, SEEK_END);
    if (offset < 0)
    {
        throw IOException("Cannot seek to end of " + m_msgFileName);
    }
    writeAll(fileno(m_msgFile), msg.data(), msg.size(), m_msgFileName);
    syncFile(m_msgFile, m_msgFileName); // before its index is written, which could reach the disk first

    // The mark after half an entry keeps it from running into this one, and from passing for a whole one.
    char header[96];
    const int length = snprintf(header, sizeof(header), "%s%" SCNu64 ",%" PRId64 ",%zu ", m_halfEntry ? "! " : "",
                                msgSeqNum, static_cast<int64_t>(offset), msg.size());
    m_halfEntry = true; // until all of this one is written
    writeAll(fileno(m_headerFile), header, static_cast<std::size_t>(length), m_headerFileName);
    m_halfEntry = false;
    syncFile(m_headerFile, m_headerFileName);

    std::pair<NumToOffset::iterator, bool> it =
        m_offsets.insert(NumToOffset::value_type(msgSeqNum, std::make_pair(offset, msg.size())));
    if (it.second == false)
    {
        it.first->second = std::make_pair(offset, msg.size());
    }
    return true;
}

void FileStore::get(SEQNUM begin, SEQNUM end, std::vector<std::string> &result) const EXCEPT(IOException)
{
    result.clear();
    std::string msg;
    for (auto i = begin; i <= end && i != 0; ++i)
    {
        if (get(i, msg))
        {
            result.push_back(msg);
        }
    }
}

SEQNUM FileStore::getNextSenderMsgSeqNum() const EXCEPT(IOException) { return m_cache.getNextSenderMsgSeqNum(); }

SEQNUM FileStore::getNextTargetMsgSeqNum() const EXCEPT(IOException) { return m_cache.getNextTargetMsgSeqNum(); }

void FileStore::setNextSenderMsgSeqNum(SEQNUM value) EXCEPT(IOException)
{
    m_cache.setNextSenderMsgSeqNum(value);
    setSeqNum();
}

void FileStore::setNextTargetMsgSeqNum(SEQNUM value) EXCEPT(IOException)
{
    m_cache.setNextTargetMsgSeqNum(value);
    setSeqNum();
}

void FileStore::incrNextSenderMsgSeqNum() EXCEPT(IOException)
{
    m_cache.incrNextSenderMsgSeqNum();
    setSeqNum();
}

void FileStore::incrNextTargetMsgSeqNum() EXCEPT(IOException)
{
    m_cache.incrNextTargetMsgSeqNum();
    setSeqNum();
}

UtcTimeStamp FileStore::getCreationTime() const EXCEPT(IOException) { return m_cache.getCreationTime(); }

void FileStore::reset(const UtcTimeStamp &now) EXCEPT(IOException)
{
    try
    {
        // All four files are made before one of them replaces the store's, so a reset that cannot make them changes
        // nothing. What is left of them goes at the end.
        auto discard = sg::make_scope_guard(
            [this]()
            {
                for (const std::string *fileName :
                     {&m_msgFileName, &m_headerFileName, &m_seqNumsFileName, &m_sessionFileName})
                {
                    file_unlink((*fileName + NEW_FILE).c_str());
                }
            });
        OpenedFile message = openFile(m_msgFileName + NEW_FILE, "body", true);
        OpenedFile header = openFile(m_headerFileName + NEW_FILE, "header", true);
        OpenedFile seqNums = openFile(m_seqNumsFileName + NEW_FILE, "seqnums", true);
        OpenedFile session = openFile(m_sessionFileName + NEW_FILE, "session", true);
        appendOnly(message.get());
        appendOnly(header.get());

        // The messages go first, as the rest may need their space on a full disk, and their index before them: it never
        // points into a body that is gone.
        replaceFile(m_headerFile, header, m_headerFileName);
        replaceFile(m_msgFile, message, m_msgFileName);
        m_offsets.clear();
        m_halfEntry = false;
        syncFolder(); // Should the rest fail, the store goes on with these two.

        // The creation time goes last: a store left with the old one is still due the reset.
        writeSeqNums(seqNums.get(), 1, 1, m_seqNumsFileName);
        writeCreationTime(session.get(), now, m_sessionFileName);
        syncFile(seqNums.get(), m_seqNumsFileName);
        syncFile(session.get(), m_sessionFileName);
        replaceFile(m_seqNumsFile, seqNums, m_seqNumsFileName);
        replaceFile(m_sessionFile, session, m_sessionFileName);
        try
        {
            syncFolder();
        }
        catch (IOException &)
        {
            // The store goes on with the numbers it had, so the reset is still due in its files as well.
            writeCreationTime(m_sessionFile, getCreationTime(), m_sessionFileName);
            syncFile(m_sessionFile, m_sessionFileName);
            throw;
        }
        m_cache.reset(now);
    }
    catch (std::exception &e)
    {
        throw IOException(e.what());
    }
}

void FileStore::refresh() EXCEPT(IOException)
{
    try
    {
        open(UtcTimeStamp::now());
    }
    catch (std::exception &e)
    {
        throw IOException(e.what());
    }
}

void FileStore::setSeqNum()
{
    writeSeqNums(m_seqNumsFile, getNextSenderMsgSeqNum(), getNextTargetMsgSeqNum(), m_seqNumsFileName);
    syncFile(m_seqNumsFile, m_seqNumsFileName);
}

void FileStore::syncFile(FILE *file, const std::string &fileName) const
{
    if (m_sync && ::fdatasync(fileno(file)) != 0)
    {
        throw IOException("Unable to sync file " + fileName + " to disk " + error_strerror());
    }
}

void FileStore::syncFolder() const
{
    if (!m_sync)
    {
        return;
    }
    const std::string folder = (std::filesystem::path(".") / m_sessionFileName).parent_path().string();
    const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const auto closing = sg::make_scope_guard([fd]() { ::close(fd); });
    // EINVAL is a file system's answer that it cannot sync a folder.
    if (fd < 0 || (::fsync(fd) != 0 && errno != EINVAL))
    {
        throw IOException("Unable to sync folder " + folder + " to disk " + error_strerror());
    }
}

bool FileStore::get(SEQNUM msgSeqNum, std::string &msg) const EXCEPT(IOException)
{
    NumToOffset::const_iterator find = m_offsets.find(msgSeqNum);
    if (find == m_offsets.end())
    {
        return false;
    }
    const auto &[offset, size] = find->second;
    // An entry that does not lie within the body file has no message: a power loss took it, or damaged the entry. The
    // store no longer has that one, and goes on giving the others (#317).
    struct stat body;
    if (::fstat(fileno(m_msgFile), &body) != 0)
    {
        throw IOException("Unable to get the size of file " + m_msgFileName);
    }
    if (offset < 0 || offset > body.st_size || size > static_cast<std::size_t>(body.st_size - offset))
    {
        return false;
    }
    if (FILE_SEEK(m_msgFile, offset, SEEK_SET))
    {
        throw IOException("Unable to seek in file " + m_msgFileName);
    }
    // By its length, as a data field may hold any byte, a NUL included.
    try
    {
        msg.resize_and_overwrite(size, [this](char *data, std::size_t length)
                                 { return fread(data, sizeof(char), length, m_msgFile); });
    }
    catch (std::exception &)
    {
        // No memory for it: the message is there all the same.
        msg.clear();
    }
    if (msg.size() != size)
    {
        throw IOException("Unable to read message " + std::to_string(msgSeqNum) + " from file " + m_msgFileName);
    }
    return true;
}
} // namespace FIX
