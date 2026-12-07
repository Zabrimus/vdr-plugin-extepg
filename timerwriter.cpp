#include <vdr/tools.h>
#include <vdr/timers.h>
#include <vdr/menu.h>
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
            // nur lokale Timer: Remote-Timer meldet der jeweilige VDR selbst
            if (Timer->Remote() || Timer->Channel() == nullptr) {
                continue;
            }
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

// Hinweis: Eintraege, die sich nicht parsen lassen, werden trotzdem als erledigt gemeldet.
// Ein fehlerhafter Eintrag wird auch beim naechsten Versuch nicht gueltig und wuerde sonst
// alle 20 Sekunden erneut geliefert.

void TimerWriterThread::updateDeletedTimers() {
    std::vector<TimerUpdateData> deletes = RestHandler::getInstance().ReadTimerUpdates(Setup.SVDRPHostName, 'D');

    if (!deletes.empty()) {
        std::vector<int> deletedTimers;

        {
            LOCK_TIMERS_WRITE;
            Timers->SetExplicitModify();

            for (const auto& [f1, f2, f3] : deletes) {
                cTimer t;

                if (!t.Parse(f1.c_str())) {
                    esyslog("[extepg] invalid timer in delete request %d: %s", f3, f1.c_str());
                }
                else if (cTimer* tVdr = Timers->GetTimer(&t)) {
                    if (tVdr->Recording()) {
                        cRecordControls::Stop(tVdr);
                    }
#if APIVERSNUM >= 20502
                    tVdr->TriggerRespawn();
#endif
                    isyslog("[extepg] delete timer %s", *tVdr->ToDescr());
                    Timers->Del(tVdr);
                    Timers->SetModified();
                }

                deletedTimers.push_back(f3);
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
            Timers->SetExplicitModify();

            for (const auto& [f1, f2, f3] : adds) {
                auto* t = new cTimer();

                if (!t->Parse(f1.c_str())) {
                    esyslog("[extepg] invalid timer in add request %d: %s", f3, f1.c_str());
                    delete t;
                }
                else if (const cTimer* existing = Timers->GetTimer(t); existing && !existing->IsPatternTimer() && !t->IsPatternTimer()) {
                    // z.B. wenn die letzte Bestaetigung an den Server verloren ging
                    isyslog("[extepg] timer already exists as %s", *existing->ToDescr());
                    delete t;
                }
                else {
                    t->ClrFlags(tfRecording);
                    Timers->Add(t);
                    Timers->SetModified();
                    isyslog("[extepg] added timer %s", *t->ToDescr());
                }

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
            Timers->SetExplicitModify();

            for (const auto& [f1, f2, f3] : updates) {
                cTimer tOld;
                if (!tOld.Parse(f2.c_str())) {
                    esyslog("[extepg] invalid old timer in update request %d: %s", f3, f2.c_str());
                    changedTimers.push_back(f3);
                    continue;
                }

                if (cTimer* tVdr = Timers->GetTimer(&tOld)) {
                    // wie SVDRP MODT: Kopie parsen und als Ganzes zuweisen (inkl. Kanal und Pattern)
                    const bool isRecording = tVdr->HasFlags(tfRecording);
                    cTimer t = *tVdr;

                    if (!t.Parse(f1.c_str())) {
                        esyslog("[extepg] invalid new timer in update request %d: %s", f3, f1.c_str());
                    }
                    else if (isRecording && t.IsPatternTimer()) {
                        esyslog("[extepg] timer %s is recording, update to pattern timer refused", *tVdr->ToDescr());
                    }
                    else {
                        *tVdr = t;
                        if (isRecording) {
                            tVdr->SetFlags(tfRecording);
                        }
                        else {
                            tVdr->ClrFlags(tfRecording);
                        }
                        Timers->SetModified();
                        if (tVdr->IsPatternTimer()) {
                            tVdr->SetEvent(nullptr);
                        }
#if APIVERSNUM >= 20502
                        tVdr->TriggerRespawn();
#endif
                        isyslog("[extepg] modified timer %s", *tVdr->ToDescr());
                    }
                }
                else {
                    // timer not found. Add new timer
                    auto* tNew = new cTimer();
                    if (!tNew->Parse(f1.c_str())) {
                        esyslog("[extepg] invalid new timer in update request %d: %s", f3, f1.c_str());
                        delete tNew;
                    }
                    else {
                        tNew->ClrFlags(tfRecording);
                        Timers->Add(tNew);
                        Timers->SetModified();
                        isyslog("[extepg] added timer %s", *tNew->ToDescr());
                    }
                }

                changedTimers.push_back(f3);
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
