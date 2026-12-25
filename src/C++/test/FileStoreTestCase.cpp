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

#include "MessageStoreTestCase.h"
#include "TestHelper.h"
#include <FileStore.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <utility>
#include <vector>

#include "catch_amalgamated.hpp"

using namespace FIX;

struct fileStoreFixture
{
    fileStoreFixture(bool resetBefore, bool reset) : factory("store")
    {
        if (resetBefore)
        {
            deleteSession("SETGET", "TEST");
        }

        SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST"));

        object = factory.create(UtcTimeStamp::now(), sessionID);

        this->resetAfter = reset;
    }

    ~fileStoreFixture()
    {
        factory.destroy(object);

        if (resetAfter)
        {
            deleteSession("SETGET", "TEST");
        }
    }

    FileStoreFactory factory;
    MessageStore *object;
    bool resetAfter;
};

struct resetBeforeFileStoreFixture : fileStoreFixture
{
    resetBeforeFileStoreFixture() : fileStoreFixture(true, false) {}
};

struct resetAfterFileStoreFixture : fileStoreFixture
{
    resetAfterFileStoreFixture() : fileStoreFixture(false, true) {}
};

struct resetBeforeAndAfterFileStoreFixture : fileStoreFixture
{
    resetBeforeAndAfterFileStoreFixture() : fileStoreFixture(true, true) {}
};

struct noResetFileStoreFixture : fileStoreFixture
{
    noResetFileStoreFixture() : fileStoreFixture(false, false) {}
};

struct resetBeforeAndAfterWithTestFileManager : resetBeforeAndAfterFileStoreFixture
{
    resetBeforeAndAfterWithTestFileManager() : resetBeforeAndAfterFileStoreFixture()
    {
        factory.destroy(object);

        SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST"), "Test");

        object = new FileStore(UtcTimeStamp::now(), "store", sessionID);
    }
};

TEST_CASE_METHOD(resetBeforeFileStoreFixture,
                 "resetFileStoreTests"){SECTION("setGet"){CHECK_MESSAGE_STORE_SET_GET}

                                        SECTION("getRangeWhereverItBegins"){CHECK_MESSAGE_STORE_GET_RANGE}

                                        SECTION("setGetUint64"){CHECK_MESSAGE_STORE_SET_GET_UINT64}

                                        SECTION("setGetWithQuote"){CHECK_MESSAGE_STORE_SET_GET_WITH_QUOTE}

                                        SECTION("other"){CHECK_MESSAGE_STORE_OTHER}

                                        SECTION("otherUint64"){CHECK_MESSAGE_STORE_OTHER_UINT64}

                                        SET_SEQUENCE_NUMBERS}

TEST_CASE_METHOD(noResetFileStoreFixture, "noResetFileStoreTests")
{
    SECTION("reload"){CHECK_MESSAGE_STORE_RELOAD}

    SECTION("refresh")
    {
        CHECK_MESSAGE_STORE_RELOAD
    }
}

TEST_CASE_METHOD(noResetFileStoreFixture, "FileStoreTests_3")
{
    SECTION("refresh") { CHECK_MESSAGE_STORE_REFRESH }
}

TEST_CASE_METHOD(resetAfterFileStoreFixture, "FileStoreTests_4")
{
    SECTION("reload") { CHECK_MESSAGE_STORE_RELOAD }
}

TEST_CASE_METHOD(resetBeforeAndAfterFileStoreFixture, "FileStoreTests_5")
{
    SECTION("FileStore_refresh_reset")
    {
        // Init store with 3 messages
        CHECK_MESSAGE_STORE_SET_GET
        object->get(1, 10, messages);
        CHECK(3U == messages.size());

        // Still 3 messages after refresh
        object->refresh();
        object->get(1, 10, messages);
        CHECK(3U == messages.size());

        // Should be 0 messages after reset
        object->reset(UtcTimeStamp::now());
        object->get(1, 10, messages);
        CHECK(0U == messages.size());
    }
}

TEST_CASE_METHOD(resetBeforeAndAfterWithTestFileManager, "FileStoreTests_6")
{
    SECTION("Refresh_DeleteFileStartup_NoException")
    {
        try
        {
            object->refresh();
        }
        catch (Exception &e)
        {
            CHECK(false);
            throw e;
        }
    }

    SECTION("Reset_DeleteFileStartup_NoException")
    {
        try
        {
            object->reset(UtcTimeStamp::now());
        }
        catch (Exception &e)
        {
            CHECK(false);
            throw e;
        }
    }

    SECTION("FileStoreCreationTime")
    {
        UtcTimeStamp timeStamp = object->getCreationTime();
        UtcTimeStamp currentTimeStamp = UtcTimeStamp::now();
        CHECK(currentTimeStamp.getYear() == timeStamp.getYear());
    }

    SECTION("FileStoreFactory_FileStoreFromDictionary")
    {
        SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST"));
        Dictionary dictionary;
        dictionary.setString("ConnectionType", "acceptor");
        dictionary.setString("FileStorePath", "store");

        SessionSettings settings;
        settings.set(sessionID, dictionary);
        FileStoreFactory fileStoreFactory(settings);

        MessageStore *fileStore = fileStoreFactory.create(UtcTimeStamp::now(), sessionID);
        CHECK(fileStore != nullptr);
        fileStoreFactory.destroy(fileStore);
    }
}
// A store opened over damaged files (#126). The session file holds the creation
// time; it was read without a bound into 22 bytes on the stack.
TEST_CASE("FileStoreCorruptionTests")
{
    SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("CORRUPT"), TargetCompID("TEST"));
    const std::string prefix = "store/FIX.4.2-CORRUPT-TEST.";
    deleteSession("CORRUPT", "TEST");
    delete new FileStore(UtcTimeStamp::now(), "store", sessionID); // creates the files

    auto overwrite = [](const std::string &name, const std::string &content)
    {
        FILE *file = fopen(name.c_str(), "w");
        REQUIRE(file != nullptr);
        fputs(content.c_str(), file);
        fclose(file);
    };

    SECTION("anOverlongCreationTimeIsAConfigErrorNotAnOverflow")
    {
        overwrite(prefix + "session", std::string(200, '9'));
        CHECK_THROWS_AS(FileStore(UtcTimeStamp::now(), "store", sessionID), ConfigError);
    }

    SECTION("anUnreadableCreationTimeIsAConfigErrorNamingTheFile")
    {
        overwrite(prefix + "session", "not-a-time");
        try
        {
            FileStore store(UtcTimeStamp::now(), "store", sessionID);
            FAIL("opened a store with an unreadable creation time");
        }
        catch (ConfigError &e)
        {
            CHECK(std::string(e.what()).find(prefix + "session") != std::string::npos);
        }
    }

    SECTION("aTornHeaderEntryKeepsTheMessagesBeforeIt")
    {
        {
            FileStore store(UtcTimeStamp::now(), "store", sessionID);
            store.set(1, "first");
            store.set(2, "second");
        }
        // A crash between writing a message and finishing its header entry.
        FILE *header = fopen((prefix + "header").c_str(), "a");
        REQUIRE(header != nullptr);
        fputs("3,11,", header);
        fclose(header);

        FileStore store(UtcTimeStamp::now(), "store", sessionID);
        std::vector<std::string> messages;
        store.get(1, 3, messages);
        REQUIRE(messages.size() == 2);
        CHECK(messages[0] == "first");
        CHECK(messages[1] == "second");
    }

    deleteSession("CORRUPT", "TEST");
}

// set() writes through the files' descriptors and get() reads through their streams (#151): writes
// after reads must still append, reads must see them, and a reopened store must find everything.
TEST_CASE("FileStoreInterleavedTests")
{
    SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST"));
    {
        FileStore store(UtcTimeStamp::now(), "store", sessionID);
        store.reset(UtcTimeStamp::now());
        auto one = [&store](SEQNUM seqNum)
        {
            std::vector<std::string> messages;
            store.get(seqNum, seqNum, messages);
            return messages.size() == 1 ? messages.front() : std::string("<missing>");
        };
        CHECK(store.set(1, "first"));
        CHECK(store.set(2, "second message"));
        CHECK(one(1) == "first");
        CHECK(store.set(3, "third"));
        CHECK(one(3) == "third");
        CHECK(one(2) == "second message");
        store.setNextSenderMsgSeqNum(12345678901ULL);
        store.incrNextTargetMsgSeqNum();
        store.incrNextTargetMsgSeqNum();
    }
    FileStore reopened(UtcTimeStamp::now(), "store", sessionID);
    std::vector<std::string> messages;
    reopened.get(1, 3, messages);
    CHECK(messages == std::vector<std::string>{"first", "second message", "third"});
    CHECK(reopened.getNextSenderMsgSeqNum() == 12345678901ULL);
    CHECK(reopened.getNextTargetMsgSeqNum() == 3);
    reopened.reset(UtcTimeStamp::now());
}

// FileStoreSync=Y makes FileStoreFactory create a store that syncs every write to disk (#152).
TEST_CASE("FileStoreSyncTests")
{
    SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("SYNC"), TargetCompID("TEST"));
    auto factoryFor = [](const std::string &sync)
    {
        std::stringstream config("[DEFAULT]\nConnectionType=acceptor\nFileStorePath=store\n" + sync +
                                 "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=SYNC\nTargetCompID=TEST\n");
        return FileStoreFactory(SessionSettings(config));
    };

    FileStoreFactory plainFactory = factoryFor("");
    MessageStore *plain = plainFactory.create(UtcTimeStamp::now(), sessionID);
    CHECK(dynamic_cast<SyncFileStore *>(plain) == nullptr);
    plainFactory.destroy(plain);

    FileStoreFactory syncFactory = factoryFor("FileStoreSync=Y\n");
    MessageStore *store = syncFactory.create(UtcTimeStamp::now(), sessionID);
    REQUIRE(dynamic_cast<SyncFileStore *>(store) != nullptr);
    store->reset(UtcTimeStamp::now());
    CHECK(store->set(1, "synced"));
    store->incrNextSenderMsgSeqNum();
    store->incrNextTargetMsgSeqNum();
    syncFactory.destroy(store);

    FileStore reopened(UtcTimeStamp::now(), "store", sessionID);
    std::vector<std::string> messages;
    reopened.get(1, 1, messages);
    CHECK(messages == std::vector<std::string>{"synced"});
    CHECK(reopened.getNextSenderMsgSeqNum() == 2);
    CHECK(reopened.getNextTargetMsgSeqNum() == 2);
    reopened.reset(UtcTimeStamp::now());
}

namespace
{
// A store in a folder of its own, with the messages 1 and 2 and the numbers 3 and 5. The files it holds open go where
// the folder is moved to, and their names then lead nowhere.
template <class Store> class InAFolder
{
public:
    InAFolder() : store(created, folder.string(), sessionID)
    {
        store.set(1, "first");
        store.set(2, "second");
        store.setNextSenderMsgSeqNum(3);
        store.setNextTargetMsgSeqNum(5);
    }
    ~InAFolder()
    {
        std::filesystem::remove_all(folder);
        std::filesystem::remove_all(away);
    }

    void moveAway() { std::filesystem::rename(folder, away); }
    void moveBack() { std::filesystem::rename(away, folder); }

    std::filesystem::path file(const std::string &kind) const { return folder / ("FIX.4.2-FOLDER-TEST." + kind); }

    // How many files the folder holds: a store has four.
    std::size_t files() const
    {
        return static_cast<std::size_t>(
            std::distance(std::filesystem::directory_iterator(folder), std::filesystem::directory_iterator()));
    }

    static std::vector<std::string> messages(const FileStore &store)
    {
        std::vector<std::string> result;
        store.get(1, 9, result);
        return result;
    }

    // Everything a store does while it runs still works: it keeps what it is given, in its files as well.
    void checkItGoesOn(std::vector<std::string> expected)
    {
        CHECK(messages(store) == expected);
        CHECK(store.set(3, "third"));
        store.incrNextSenderMsgSeqNum();
        store.incrNextTargetMsgSeqNum();
        expected.push_back("third");
        CHECK(messages(store) == expected);
        checkNumbers(store, 4, 6, created);
    }

    const SessionID sessionID{BeginString("FIX.4.2"), SenderCompID("FOLDER"), TargetCompID("TEST")};
    const UtcTimeStamp created{UtcTimeStamp::now()};
    const std::filesystem::path folder{make()};
    const std::filesystem::path away{folder.string() + ".away"};
    Store store;

private:
    static std::string make()
    {
        std::string name = (std::filesystem::temp_directory_path() / "quickfix-ut-store-XXXXXX").string();
        if (!::mkdtemp(name.data()))
        {
            throw std::runtime_error("cannot make " + name);
        }
        return name;
    }
};
using StoreInAFolder = InAFolder<FileStore>;

// While one lives, no file of the process grows past a size, as on a full disk. Nothing else in the process writes to a
// file meanwhile.
class FileSizeLimit
{
public:
    explicit FileSizeLimit(std::uintmax_t size)
    {
        REQUIRE(::getrlimit(RLIMIT_FSIZE, &m_limit) == 0);
        const rlimit lower = {static_cast<rlim_t>(size), m_limit.rlim_max};
        REQUIRE(::setrlimit(RLIMIT_FSIZE, &lower) == 0);
    }
    ~FileSizeLimit()
    {
        ::setrlimit(RLIMIT_FSIZE, &m_limit);
        std::signal(SIGXFSZ, m_handler);
    }
    FileSizeLimit(const FileSizeLimit &) = delete;
    FileSizeLimit &operator=(const FileSizeLimit &) = delete;

private:
    void (*const m_handler)(int) = std::signal(SIGXFSZ, SIG_IGN);
    rlimit m_limit;
};
} // namespace

// A stored message comes back byte for byte, whatever it holds, or get() throws IOException.
TEST_CASE("FileStoreMessageTests")
{
    StoreInAFolder test;

    SECTION("aMessageHoldingANulComesBackWhole")
    {
        std::string message = "8=FIX.4.2\x01"
                              "95=3\x01"
                              "96=a";
        message.push_back('\0');
        message += "b\x01"
                   "10=000\x01";
        CHECK(test.store.set(1, message));
        CHECK(test.messages(test.store) == std::vector<std::string>{message, "second"});
    }

    SECTION("aMessageHoldingEveryByteComesBackWhole")
    {
        const auto length = GENERATE(as<size_t>{}, 1, 256, 70000);
        std::string message(length, '\0');
        for (size_t i = 0; i < length; ++i)
        {
            message[i] = static_cast<char>(i);
        }
        CHECK(test.store.set(1, message));
        test.store.refresh();
        const std::vector<std::string> messages = test.messages(test.store);
        REQUIRE(messages.size() == 2);
        CHECK(messages[0].size() == length);
        CHECK(messages[0] == message);
        CHECK(messages[1] == "second");
    }

    // The header file says where each message is. The body holds 11 bytes here: "firstsecond".
    SECTION("anEntryOutsideTheBodyIsAnIOException")
    {
        const auto entry = GENERATE(as<std::string>{}, "5,7", "5,-2", "5,-1", "-1,5");
        INFO(entry);
        std::ofstream(test.file("header")) << "1,0,5 2," << entry << " ";
        test.store.refresh();
        std::vector<std::string> messages;
        CHECK_THROWS_AS(test.store.get(1, 2, messages), IOException);
        // The next message asked for is not affected.
        CHECK_NOTHROW(test.store.get(1, 1, messages));
        CHECK(messages == std::vector<std::string>{"first"});
    }
}

// The header file is the store's index. Damage to an entry costs that one, never one that is stored after it.
TEST_CASE("FileStoreDamagedEntryTests")
{
    StoreInAFolder test;
    const std::filesystem::path header = test.file("header");
    auto contents = [&]
    {
        std::stringstream text;
        text << std::ifstream(header, std::ios::binary).rdbuf();
        return text.str();
    };
    // The store holds these messages, and what it is given from here on, now and after each of two starts.
    auto checkItStoresOn = [&](std::vector<std::string> expected)
    {
        CHECK(test.messages(test.store) == expected);
        for (const SEQNUM next : {4, 5})
        {
            const std::string message = "message " + std::to_string(next);
            CHECK(test.store.set(next, message));
            expected.push_back(message);
            CHECK(test.messages(test.store) == expected);
            test.store.refresh();
            CHECK(test.messages(test.store) == expected);
        }
    };
    CHECK(contents() == "1,0,5 2,5,6 ");

    SECTION("anUndamagedFileStaysAsItIs")
    {
        test.store.refresh();
        checkItStoresOn({"first", "second"});
        CHECK(contents() == "1,0,5 2,5,6 4,11,9 5,20,9 ");
    }

    // A power loss can cut the last entry anywhere. Without its end it does not count, as its size may be cut too.
    SECTION("theLastEntryIsCut")
    {
        const auto length = GENERATE(as<std::uintmax_t>{}, 7, 8, 9, 10, 11);
        std::filesystem::resize_file(header, length);
        INFO(contents());
        test.store.refresh();
        checkItStoresOn({"first"});
    }

    // On ext4 it leaves the file its new length, with NULs for the bytes that were still to be written out.
    SECTION("theFileEndsInNULs")
    {
        const auto length = GENERATE(as<std::uintmax_t>{}, 9, 11, 12);
        std::filesystem::resize_file(header, length);
        INFO(contents());
        std::filesystem::resize_file(header, 30);
        test.store.refresh();
        checkItStoresOn(length < 12 ? std::vector<std::string>{"first"} : std::vector<std::string>{"first", "second"});
    }

    // What earlier versions made of half an entry and the one after it, or this one's mark.
    SECTION("theDamageIsInTheMiddle")
    {
        const auto damage = GENERATE(as<std::string>{}, "3,41,0,5 ", "3,4,1,0,5 ", "3,4,! ", "3,4,5! ", "! ");
        std::ofstream(header) << damage << "2,5,6 ";
        INFO(damage);
        test.store.refresh();
        checkItStoresOn({"second"});
    }

    // A standby may read what the active engine is still writing, so reading changes nothing in the file.
    SECTION("theLastEntryIsStillBeingWritten")
    {
        std::ofstream(test.file("body"), std::ios::app) << "third";
        std::ofstream(header, std::ios::app) << "3,11";
        test.store.refresh();
        CHECK(test.messages(test.store) == std::vector<std::string>{"first", "second"});
        std::ofstream(header, std::ios::app) << ",5 ";
        test.store.refresh();
        checkItStoresOn({"first", "second", "third"});
        CHECK(contents() == "1,0,5 2,5,6 3,11,5 4,16,9 5,25,9 ");
    }

    // set() throws, so its message is not sent, and the next one takes the number.
    SECTION("aWriteFailsPartWay")
    {
        const auto written = GENERATE(as<std::uintmax_t>{}, 0, 1, 4, 5, 6);
        std::string expected = contents();
        for (const std::string entry : {"3,11,1 ", "! 3,12,1 "}) // as the disk stays full for a while
        {
            bool threw = false;
            {
                const FileSizeLimit limit(expected.size() + written);
                try
                {
                    test.store.set(3, "x");
                }
                catch (IOException &)
                {
                    threw = true;
                }
            }
            CHECK(threw);
            expected += entry.substr(0, written);
            CHECK(contents() == expected);
        }
        CHECK(test.messages(test.store) == std::vector<std::string>{"first", "second"});
        CHECK(test.store.set(3, "third"));
        checkItStoresOn({"first", "second", "third"});
    }

    SECTION("aResetStartsACleanFile")
    {
        std::filesystem::resize_file(header, 9);
        test.store.refresh();
        test.store.reset(test.created);
        CHECK(test.store.set(1, "another"));
        CHECK(contents() == "1,0,7 ");
    }
}

// refresh() and reset() either work, or throw IOException and leave a store that goes on working.
TEST_CASE("FileStoreFailedRefreshAndResetTests")
{
    StoreInAFolder test;
    UtcTimeStamp later = test.created;
    later += 3600;
    const std::vector<std::string> both = {"first", "second"};

    SECTION("theNumbersStay")
    {
        checkAFailedRefreshKeepsTheNumbers(test.store, [&] { test.moveAway(); }, [&] { test.moveBack(); });
        checkAFailedResetKeepsTheNumbers(test.store, [&] { test.moveAway(); }, [&] { test.moveBack(); });
    }

    SECTION("aRefreshThatFailsChangesNothing")
    {
        test.moveAway();
        CHECK_THROWS_AS(test.store.refresh(), IOException);
        test.checkItGoesOn(both);
        test.moveBack();

        test.store.refresh();
        CHECK(test.messages(test.store) == std::vector<std::string>{"first", "second", "third"});
        checkNumbers(test.store, 4, 6, test.created);
    }

    SECTION("aRefreshThatCannotOpenOneFileChangesNothing")
    {
        const std::string kind = GENERATE("body", "header", "seqnums", "session");
        const std::filesystem::path file = test.file(kind);
        std::filesystem::rename(file, test.file("kept"));
        std::filesystem::create_directory(file);
        CHECK_THROWS_AS(test.store.refresh(), IOException);
        test.checkItGoesOn(both);
        std::filesystem::remove(file);
        std::filesystem::rename(test.file("kept"), file);

        test.store.refresh();
        CHECK(test.messages(test.store) == std::vector<std::string>{"first", "second", "third"});
        checkNumbers(test.store, 4, 6, test.created);
    }

    SECTION("aResetThatCannotMakeItsFilesChangesNothing")
    {
        test.moveAway();
        CHECK_THROWS_AS(test.store.reset(later), IOException);
        test.checkItGoesOn(both);
        test.moveBack();
        CHECK(test.files() == 4);

        const FileStore reopened(UtcTimeStamp::now(), test.folder.string(), test.sessionID);
        CHECK(test.messages(reopened) == std::vector<std::string>{"first", "second", "third"});
        checkNumbers(reopened, 4, 6, test.created);
    }

    SECTION("aResetThatCannotWriteItsFilesKeepsTheNumbers")
    {
        bool threw = false;
        {
            const FileSizeLimit none(0);
            try
            {
                test.store.reset(later);
            }
            catch (IOException &)
            {
                threw = true;
            }
        }
        CHECK(threw);
        test.checkItGoesOn({}); // the messages were given up first, for the space they take
        CHECK(test.files() == 4);
    }

    SECTION("aResetThatCannotReplaceOneFileKeepsTheNumbers")
    {
        const std::string kind = GENERATE("body", "header", "seqnums", "session");
        const std::filesystem::path file = test.file(kind);
        std::filesystem::remove(file);
        std::filesystem::create_directory(file);
        CHECK_THROWS_AS(test.store.reset(later), IOException);
        checkNumbers(test.store, 3, 5, test.created);
        test.checkItGoesOn(kind == "body" || kind == "header" ? both : std::vector<std::string>{});
        CHECK(test.files() == 4);
        std::filesystem::remove(file);

        test.store.reset(later);
        CHECK(test.messages(test.store).empty());
        checkNumbers(test.store, 1, 1, later);
        CHECK(test.files() == 4);
    }

    SECTION("aResetThatWorksLeavesFourFilesAndWhatItWasGiven")
    {
        test.store.reset(later);
        CHECK(test.files() == 4);
        CHECK(test.messages(test.store).empty());
        checkNumbers(test.store, 1, 1, later);
        CHECK(test.store.set(1, "another"));
        test.store.incrNextSenderMsgSeqNum();

        const FileStore reopened(UtcTimeStamp::now(), test.folder.string(), test.sessionID);
        CHECK(test.messages(reopened) == std::vector<std::string>{"another"});
        checkNumbers(reopened, 2, 1, later);
    }
}

// The creation time decides when a session resets, so a store whose session file holds none records the time it was
// opened, and keeps to it from then on.
TEST_CASE("FileStoreWithoutACreationTimeRecordsOne")
{
    StoreInAFolder test;
    std::filesystem::resize_file(test.file("session"), 0);
    UtcTimeStamp first = test.created;
    first += -7200;
    checkNumbers(FileStore(first, test.folder.string(), test.sessionID), 3, 5, first);
    checkNumbers(FileStore(UtcTimeStamp::now(), test.folder.string(), test.sessionID), 3, 5, first);
}

namespace
{
// What a power loss leaves of a store's folder, going by what POSIX promises. What has been synced is there: the
// contents of each file, and the names in the folder. What has changed since may be there or not. While one lives, it
// sees every fsync() and fdatasync() made in this process.
class Disk
{
public:
    Disk() { s_disk = this; }
    ~Disk() { s_disk = nullptr; }
    Disk(const Disk &) = delete;
    Disk &operator=(const Disk &) = delete;

    static int sync(int fd, int (*libcSync)(int))
    {
        Disk *const disk = s_disk;
        if (!disk)
        {
            return libcSync(fd);
        }
        if (const auto look = std::exchange(disk->atEachSync, nullptr))
        {
            look();
            disk->atEachSync = look;
        }
        const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(fd));
        if (path.filename() == disk->fails && disk->passes-- <= 0)
        {
            errno = disk->reason;
            return -1;
        }
        const int result = libcSync(fd);
        if (result == 0)
        {
            disk->keep(path);
        }
        return result;
    }

    // The ways it can go. A bit says that the names, or one of a store's four files, are left as they are now.
    static constexpr unsigned ways = 32;

    // Writes what is left one way into another folder.
    void restore(const std::filesystem::path &folder, unsigned way)
    {
        const Names left = way & 1 ? names() : m_names;
        for (unsigned bit = 2; const auto &[name, file] : left)
        {
            if (!name.ends_with(".new")) // a reset's, which a start does not read
            {
                std::ofstream(folder / name, std::ios::binary) << (way & bit ? read(file->held) : file->synced);
                bit <<= 1;
            }
        }
    }

    std::function<void()> atEachSync; // called before it
    int syncs = 0;                    // how many have worked
    std::filesystem::path fails;      // the file or folder whose syncs fail,
    int passes = 0;                   // after this many that work,
    int reason = EIO;                 // and why

private:
    struct File
    {
        std::ifstream held; // so that its inode number goes to no other file
        std::string synced;
    };
    using Names = std::map<std::string, File *>;

    static std::string read(std::ifstream &file)
    {
        file.clear();
        file.seekg(0);
        return {std::istreambuf_iterator<char>(file), {}};
    }

    File &fileAt(const std::filesystem::path &path)
    {
        struct stat status = {};
        ::stat(path.c_str(), &status);
        File &file = m_files[status.st_ino];
        if (!file.held.is_open())
        {
            file.held.open(path, std::ios::binary);
        }
        return file;
    }

    Names names()
    {
        Names result;
        for (const auto &entry : std::filesystem::directory_iterator(m_folder))
        {
            result[entry.path().filename()] = &fileAt(entry.path());
        }
        return result;
    }

    void keep(const std::filesystem::path &path)
    {
        ++syncs;
        if (std::filesystem::is_directory(path))
        {
            m_folder = path;
            m_names = names();
            return;
        }
        m_folder = path.parent_path();
        File &file = fileAt(path);
        file.synced = read(file.held);
    }

    inline static Disk *s_disk = nullptr;
    std::map<ino_t, File> m_files;
    std::filesystem::path m_folder;
    Names m_names; // as last synced
};

// What a store holds: its messages, its numbers and its creation time.
std::string describe(const FileStore &store)
{
    std::string result;
    for (const std::string &message : StoreInAFolder::messages(store))
    {
        result += message + " ";
    }
    return result + std::to_string(store.getNextSenderMsgSeqNum()) + ":" +
           std::to_string(store.getNextTargetMsgSeqNum()) + " " +
           UtcTimeStampConvertor::convert(store.getCreationTime());
}
} // namespace

// fsync() and fdatasync() for the process, forwarding to libc's: an executable's definition of a symbol the library
// references takes the library's calls.
extern "C" int fsync(int fd)
{
    static const auto libcSync = reinterpret_cast<int (*)(int)>(::dlsym(RTLD_NEXT, "fsync"));
    return Disk::sync(fd, libcSync);
}

extern "C" int fdatasync(int fd)
{
    static const auto libcSync = reinterpret_cast<int (*)(int)>(::dlsym(RTLD_NEXT, "fdatasync"));
    return Disk::sync(fd, libcSync);
}

// With FileStoreSync=Y a power loss takes nothing that the store has said it holds.
TEST_CASE("SyncFileStoreTests")
{
    Disk disk;
    InAFolder<SyncFileStore> test;
    UtcTimeStamp later = test.created;
    later += 3600;
    UtcTimeStamp restarted = test.created;
    restarted += 7200;
    const std::string before = " " + UtcTimeStampConvertor::convert(test.created);
    const std::string after = " " + UtcTimeStampConvertor::convert(later);

    // All that a start two hours on could find, were the power lost now.
    auto left = [&]
    {
        std::set<std::string> result;
        const std::filesystem::path folder = test.folder.string() + ".left";
        for (unsigned way = 0; way < Disk::ways; ++way)
        {
            std::filesystem::create_directory(folder);
            disk.restore(folder, way);
            try
            {
                result.insert(describe(FileStore(restarted, folder.string(), test.sessionID)));
            }
            catch (std::exception &e)
            {
                result.insert(e.what());
            }
            std::filesystem::remove_all(folder);
        }
        return result;
    };
    // A power loss during a call leaves one of the states given, and one after it the last of them.
    auto checkAPowerLoss = [&](const std::function<void()> &call, const std::vector<std::string> &states)
    {
        std::set<std::string> others;
        disk.atEachSync = [&] { others.merge(left()); };
        call();
        disk.atEachSync = nullptr;
        for (const std::string &state : states)
        {
            others.erase(state);
        }
        CHECK(others == std::set<std::string>{});
        CHECK(left() == std::set<std::string>{states.back()});
    };

    SECTION("aNewStore")
    {
        checkAPowerLoss([] {}, {"first second 3:5" + before});
    }

    SECTION("aMessageAndItsNumber")
    {
        checkAPowerLoss([&] { test.store.set(3, "third"); },
                        {"first second 3:5" + before, "first second third 3:5" + before});
        checkAPowerLoss([&] { test.store.incrNextSenderMsgSeqNum(); },
                        {"first second third 3:5" + before, "first second third 4:5" + before});
        checkAPowerLoss([&] { test.store.incrNextTargetMsgSeqNum(); },
                        {"first second third 4:5" + before, "first second third 4:6" + before});
    }

    SECTION("aReset")
    {
        checkAPowerLoss([&] { test.store.reset(later); },
                        {"first second 3:5" + before, "3:5" + before, "1:1" + before, "1:1" + after});
        checkAPowerLoss([&] { test.store.set(1, "another"); }, {"1:1" + after, "another 1:1" + after});
    }

    SECTION("aRefreshThatMadeTheFilesAgain")
    {
        for (const char *kind : {"body", "header", "seqnums", "session"})
        {
            std::filesystem::remove(test.file(kind));
        }
        test.store.refresh();
        checkAPowerLoss([] {}, {"1:1 " + UtcTimeStampConvertor::convert(test.store.getCreationTime())});
    }

    SECTION("aStoreThatAnEarlierRunDidNotSync")
    {
        const StoreInAFolder earlier;
        const SyncFileStore store(restarted, earlier.folder.string(), earlier.sessionID);
        checkAPowerLoss([] {}, {"first second 3:5 " + UtcTimeStampConvertor::convert(earlier.created)});
    }

    SECTION("aResetWhoseSyncFailsKeepsTheNumbers")
    {
        // The folder is synced once the messages are gone, and at the end.
        const auto [kind, passes] = GENERATE(
            table<std::string, int>({{"seqnums.new", 0}, {"session.new", 0}, {"the folder", 0}, {"the folder", 1}}));
        INFO(kind << " after " << passes);
        const bool folder = kind == "the folder";
        disk.fails = folder ? test.folder.filename() : test.file(kind).filename();
        disk.passes = passes;
        CHECK_THROWS_AS(test.store.reset(later), IOException);
        disk.fails.clear();
        test.checkItGoesOn({});
        CHECK(test.files() == 4);

        // The next start finds the reset still due, after a power loss as well.
        CHECK(describe(FileStore(restarted, test.folder.string(), test.sessionID)) == "third 4:6" + before);
        const std::set<std::string> found = left();
        CHECK(std::ranges::all_of(found, [&](const std::string &state) { return state.ends_with(before); }));
        if (!folder)
        {
            CHECK(found == std::set<std::string>{"third 4:6" + before});
        }

        test.store.reset(later);
        checkAPowerLoss([] {}, {"1:1" + after});
    }

    SECTION("aRefreshWhoseSyncFailsChangesNothing")
    {
        disk.fails = test.folder.filename();
        CHECK_THROWS_AS(test.store.refresh(), IOException);
        disk.fails.clear();
        test.checkItGoesOn({"first", "second"});
    }

    SECTION("aStoreThatCannotSyncDoesNotOpen")
    {
        disk.fails = test.folder.filename();
        CHECK_THROWS_AS(SyncFileStore(later, test.folder.string(), test.sessionID), ConfigError);
    }

    SECTION("aFolderThatItsFileSystemCannotSyncIsLetPass")
    {
        disk.fails = test.folder.filename();
        disk.reason = EINVAL;
        test.store.refresh();
        test.store.reset(later);
        checkNumbers(test.store, 1, 1, later);
    }
}

TEST_CASE("APlainFileStoreNeverSyncs")
{
    Disk disk;
    StoreInAFolder test;
    test.store.refresh();
    test.store.reset(test.created);
    test.store.set(1, "first");
    CHECK(disk.syncs == 0);
}
