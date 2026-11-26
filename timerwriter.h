#pragma once

#include <string>
#include <vector>
#include <vdr/thread.h>
#include <vdr/timers.h>

struct TimerDataType {
    int change;
    std::string vdr;
    char updateType;
    int timerId;

    uint flags;
    std::string channelId;

    time_t day;
    time_t firstDay;
    int weekdays;

    u_int32_t eventId;

    int start;
    int stop;
    time_t startTime;
    time_t stopTime;

    int priority;
    int lifetime;

    std::string file;
    std::string pattern;
    std::string aux;

    std::string text;
};

struct SendTimerData {
    std::string vdr;
    std::string type;
    std::vector<TimerDataType> data;
};

class TimerWriterThread : public cThread {
private:
    TimerWriterThread();
    ~TimerWriterThread() override;

public:
    TimerWriterThread(const TimerWriterThread&) = delete;
    TimerWriterThread& operator=(const TimerWriterThread&) = delete;

    static TimerWriterThread& getInstance() {
        static TimerWriterThread instance;
        return instance;
    }

    void Stop();

protected:
    void Action() override;

    void updateMargins();
    void updateDeletedTimers();
    void updateAddedTimers();
    void updateChangedTimers();

public:
    bool IsRunning() { return Running(); };

    static void SendTimer();

private:
    static TimerDataType createTimerData(const cTimer* timer);
    static std::string serializeTimerData(const SendTimerData& data);
    static std::string serializeIntVector(const std::vector<int>& data);
};
