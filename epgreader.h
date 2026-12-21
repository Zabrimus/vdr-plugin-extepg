#pragma once

#include <string>
#include <vector>
#include "resthandler.h"

class EpgReaderThread : public cThread {
private:
    EpgReaderThread();
    ~EpgReaderThread() override;

public:
    EpgReaderThread(const EpgReaderThread&) = delete;
    EpgReaderThread& operator=(const EpgReaderThread&) = delete;

    static EpgReaderThread& getInstance() {
        static EpgReaderThread instance;
        return instance;
    }

    void Stop();

private:
    std::map<std::string, std::vector<unsigned int>> collectSchedules(XmltvTimes& xmltvTimes);
    cEvent* createEvent(const Epg_Data& epgData, u_int32_t eventId);
    void updateEvent(const Epg_Data& epgData, cEvent* event);

    std::atomic<bool> updateInProgress{false};

protected:
    void Action() override;

public:
    bool IsRunning() { return Running(); }
    bool processEpgLists(const EpgUpdateLists& list);
};
