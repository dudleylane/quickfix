#ifndef FIX_TEST_RECORDING_LOGS_H
#define FIX_TEST_RECORDING_LOGS_H

#include <Log.h>
#include <SessionID.h>

#include <mutex>
#include <string>

namespace FIX
{
// Logs that keep what they are given, each entry a line: whose log it is, "in", "out" or "event", and the text. Whose
// is the session's ID, or "transport" for the transport's own log. Any thread may read them while others write.
class RecordingLogs : public LogFactory
{
public:
    Log *create() override { return new RecordingLog(*this, "transport"); }
    Log *create(const SessionID &sessionID) override { return new RecordingLog(*this, sessionID.toString()); }
    void destroy(Log *pLog) override { delete pLog; }

    bool holds(const std::string &entry)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return ("\n" + m_recorded).find("\n" + entry + "\n") != std::string::npos;
    }

    // Whether any entry has this text in it.
    bool contain(const std::string &text)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_recorded.find(text) != std::string::npos;
    }

private:
    class RecordingLog : public NullLog
    {
    public:
        RecordingLog(RecordingLogs &logs, const std::string &whose) : m_logs(logs), m_whose(whose) {}
        void onIncoming(const std::string &text) override { m_logs.record(m_whose + " in " + text); }
        void onOutgoing(const std::string &text) override { m_logs.record(m_whose + " out " + text); }
        void onEvent(const std::string &text) override { m_logs.record(m_whose + " event " + text); }

    private:
        RecordingLogs &m_logs;
        const std::string m_whose;
    };

    void record(const std::string &entry)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_recorded += entry + "\n";
    }

    std::mutex m_mutex;
    std::string m_recorded;
};
} // namespace FIX

#endif
