#include <vdr/tools.h>
#include <vdr/timers.h>
#include "timerwriter.h"
#include "resthandler.h"

/*************************************************************************
* TimerWriterThread
*************************************************************************/

TimerWriterThread::TimerWriterThread() : cThread("ExtEpg Timer Thread") {
    dsyslog("extepg: create timer writer thread");
}

TimerWriterThread::~TimerWriterThread() {
    Stop();
}

void TimerWriterThread::Stop() {
    Cancel(-1);
    while (Active()) {
        cCondWait::SleepMs(10);
    }

    dsyslog("extepg: destroy timer writer thread");
}

void TimerWriterThread::SendTimer() {
    static unsigned long lastHash = 0;
    struct SendTimerData sendData;

    {
        LOCK_TIMERS_READ;
        sendData.data.reserve(Timers->Count());

        for (const cTimer* Timer = Timers->First(); Timer; Timer = Timers->Next(Timer)) {
            sendData.data.push_back(createTimerData(Timer));
        }
    }

    sendData.type = "upd";
    sendData.vdr = Setup.SVDRPHostName;

    // send only, if something has been changed.
    const std::string json = serializeTimerData(sendData);

    const unsigned long newHash = static_cast<unsigned long>(std::hash<std::string>()(json));

    if (newHash != lastHash) {
        if (RestHandler::getInstance().TimerUpdate(json)) {
            lastHash = newHash;
        }
    }
}

void TimerWriterThread::updateMargins() {
    RestHandler::getInstance().UpdateMargins(Setup.SVDRPHostName, Setup.MarginStart, Setup.MarginStop);
}

void TimerWriterThread::updateDeletedTimers() {
    std::vector<TimerUpdateData> deletes = RestHandler::getInstance().ReadTimerUpdates(Setup.SVDRPHostName, 'D');

    if (!deletes.empty()) {
        std::vector<int> deletedTimers;

        {
            LOCK_TIMERS_WRITE;

            for (const auto& [f1, f2, f3] : deletes) {
                cTimer* t = new cTimer();

                /// cTimer* t = new cTimer();
                t->Parse(f1.c_str());

                if (cTimer* tVdr = Timers->GetTimer(t)) {
                    Timers->Del(tVdr);
                }

                deletedTimers.push_back(f3);

                delete t;
            }
        }

        RestHandler::getInstance().FinishTimerUpdates(Setup.SVDRPHostName, serializeIntVector(deletedTimers), "del");
    }
}

void TimerWriterThread::updateAddedTimers() {
    std::vector<TimerUpdateData> adds = RestHandler::getInstance().ReadTimerUpdates(Setup.SVDRPHostName, 'A');

    if (!adds.empty()) {
        std::vector<int> addedTimers;

        {
            LOCK_TIMERS_WRITE;

            for (const auto& [f1, f2, f3] : adds) {
                cTimer* t = new cTimer();
                t->Parse(f1.c_str());

                Timers->Add(t);

                addedTimers.push_back(f3);
            }
        }

        RestHandler::getInstance().FinishTimerUpdates(Setup.SVDRPHostName, serializeIntVector(addedTimers), "add");
    }
}

void TimerWriterThread::updateChangedTimers() {
    std::vector<TimerUpdateData> updates = RestHandler::getInstance().ReadTimerUpdates(Setup.SVDRPHostName, 'U');

    if (!updates.empty()) {
        std::vector<int> changedTimers;

        {
            LOCK_TIMERS_WRITE;

            for (const auto& [f1, f2, f3] : updates) {
                cTimer* tOld = new cTimer();
                tOld->Parse(f2.c_str());

                cTimer* tNew = new cTimer();
                tNew->Parse(f1.c_str());

                if (cTimer* tVdr = Timers->GetTimer(tOld)) {
                    // change existing timer
                    tVdr->ClrFlags(0xffff);
                    tVdr->SetFlags(tNew->Flags());
                    tVdr->SetFile(tNew->File());
                    tVdr->SetWeekDays(tNew->WeekDays());
                    tVdr->SetDay(tNew->Day());
                    tVdr->SetStart(tNew->Start());
                    tVdr->SetStop(tNew->Stop());
                    tVdr->SetPriority(tNew->Priority());
                    tVdr->SetLifetime(tNew->Lifetime());
                    tVdr->SetAux(tNew->Aux());

                    changedTimers.emplace_back(f3);

                    delete tOld;
                    delete tNew;
                }
                else {
                    // timer not found. Add new timer
                    Timers->Add(tNew);

                    changedTimers.push_back(f3);
                    delete tOld;
                }
            }
        }

        RestHandler::getInstance().FinishTimerUpdates(Setup.SVDRPHostName, serializeIntVector(changedTimers), "upd");
    }
}

void TimerWriterThread::Action() {
    int intervalMs = 20 * 1000;
    int iterations = intervalMs / 50;

    while (Running()) {
        // register always at first this VDR
        if (RestHandler::getInstance().SendHello()) {
            // only send everything else if hello was successful
            updateMargins();
            updateDeletedTimers();
            updateChangedTimers();
            updateAddedTimers();

            SendTimer();
        }

        // wait for the next timer loop
        int counter = 0;
        while (counter++ < iterations && Running()) {
            cCondWait::SleepMs(50);
        }
    }
}

std::string TimerWriterThread::serializeTimerData(const SendTimerData& data) {
    std::string bufferTimer{};

    if (auto ec = glz::write_json(data, bufferTimer)) {
        esyslog("[extepg] glaze error in serializeEpgData: %s\n", glz::format_error(ec, bufferTimer).c_str());
        return "";
    }

    return bufferTimer;
}

TimerDataType TimerWriterThread::createTimerData(const cTimer* Timer) {
    TimerDataType data = {};

    if (Timer->Channel() == nullptr) {
        return data;
    }

    data.change = 0; // default
    data.vdr = Setup.SVDRPHostName;
    data.timerId = Timer->Id();
    data.updateType = 'V'; // VDR Timer
    data.flags = Timer->Flags();
    data.channelId = *Timer->Channel()->GetChannelID().ToString();
    data.day = Timer->Day();
    data.firstDay = Timer->FirstDay();
    data.weekdays = Timer->WeekDays();
    data.eventId = Timer->Event() ? Timer->Event()->EventID() : 0;
    data.start = Timer->Start();
    data.stop = Timer->Stop();
    data.startTime = Timer->StartTime();
    data.stopTime = Timer->StopTime();
    data.priority = Timer->Priority();
    data.lifetime = Timer->Lifetime();
    data.file = Timer->File();
    data.pattern = Timer->Pattern();
    data.aux = Timer->Aux() != nullptr ? Timer->Aux() : "";

    data.text = Timer->ToText(true);

    return data;
}

std::string TimerWriterThread::serializeIntVector(const std::vector<int>& data) {
    std::string buffer{};

    if (auto ec = glz::write_json(data, buffer)) {
        esyslog("[extepg] glaze error in serializeIntVector: %s\n", glz::format_error(ec, buffer).c_str());
        return "";
    }

    return buffer;
}
