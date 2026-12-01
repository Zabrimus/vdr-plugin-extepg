#include <vdr/plugin.h>
#include "epgreader.h"

EpgReaderThread::EpgReaderThread() : cThread("ExtEpg EpgReader Thread") {
    dsyslog("extepg: create epg reader thread");
}

EpgReaderThread::~EpgReaderThread() {
    Stop();
}

void EpgReaderThread::Stop() {
    Cancel(-1);
    while (Active()) {
        cCondWait::SleepMs(10);
    }

    dsyslog("extepg: destroy epg reader thread");
}

void EpgReaderThread::collectSchedules() {
    std::map<std::string, std::vector<unsigned int>> events = {};

    {
        const auto now = time(nullptr);
        LOCK_SCHEDULES_READ;
        for (const cSchedule* p = Schedules->First(); p; p = Schedules->Next(p)) {
            auto channelId = p->ChannelID().ToString();

            for (const cEvent* e = p->Events()->First(); e; e = p->Events()->Next(e)) {
                if (e->EndTime() > now) {
                    events[*channelId].push_back(e->EventID());
                }
            }
        }
    }

    RestHandler::getInstance().SendCollectedEpg(events);
    events.clear();
}

void EpgReaderThread::Action() {
    int intervalMs = 2 * 60 * 1000;
    int iterations = intervalMs / 50;

    while (Running()) {
        bool expected = false;
        if (updateInProgress.compare_exchange_strong(expected, true)) {
            collectSchedules();
            updateInProgress = false;
        }

        // wait for the next timer loop
        int counter = 0;
        while (counter++ < iterations && Running()) {
            cCondWait::SleepMs(50);
        }
    }
}

void EpgReaderThread::processEpgLists(const EpgUpdateLists& list) {
    if (updateInProgress) {
        // multiple calls shall not happen
        esyslog("Error: Multiple calls to processEpgLists detected. This should not happen.\n");
        return;
    }

    updateInProgress = true;

    auto start = std::chrono::high_resolution_clock::now();

    // 4. Events, die normalerweise aus dem DVB Stream gelesen werden, hier aber nicht vorhanden sind
    {
        int count = 0;
        LOCK_SCHEDULES_WRITE;
        for (const auto& epg_new_vdr : list.epg_new_vdr) {
            const auto schedules = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(epg_new_vdr.first.c_str())));
            if (schedules != nullptr) {
                for (auto& epg_entry : epg_new_vdr.second) {
                    if (schedules->GetEventById(epg_entry.event_id) == nullptr) {
                        schedules->AddEvent(createEvent(epg_entry, epg_entry.event_id));
                        count++;
                    }
                }

                if (count > 0) {
                    schedules->Sort();
                }
            }
        }

        printf("Anzahl der neuen VDR-Einträge: %d\n", count);
    }

    // 1. new XML entries
    {
        int count = 0;
        LOCK_SCHEDULES_WRITE;
        for (const auto& epg_new_xmltv : list.epg_new_xmltv) {
            const auto schedules = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(epg_new_xmltv.first.c_str())));
            if (schedules != nullptr) {
                for (auto& epg_entry : epg_new_xmltv.second) {
                    schedules->AddEvent(createEvent(epg_entry, epg_entry.xmltv_event_id));
                    count++;
                }

                if (count > 0) {
                    schedules->Sort();
                }
            }
        }
    }

    // 2. Events with an xmltv_event_id which does not exists
    {
        int count = 0;
        LOCK_SCHEDULES_WRITE;

        for (const auto& epg_unknown : list.epg_unknown_xmltv) {
            auto schedules = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(epg_unknown.first.c_str())));
            if (schedules != nullptr) {
                for (auto& epg_entry : epg_unknown.second) {
                    const auto c = const_cast<cEvent*>(schedules->GetEventById(epg_entry));
                    if (c) {
                        schedules->DelEvent(c);
                        count++;
                    }
                }

                if (count > 0) {
                    schedules->Sort();
                }
            }
        }
    }

    // 4. Events with both xmltv_event_id and vdr_event_id
    {
        int count = 0;
        LOCK_SCHEDULES_WRITE;

        for (const auto& epg_xmltv_vdr : list.epg_xmltv_vdr) {
            auto schedules = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(epg_xmltv_vdr.first.c_str())));
            if (schedules != nullptr) {
                for (auto& epg_entry : epg_xmltv_vdr.second) {
                    if (const auto c = const_cast<cEvent*>(schedules->GetEventById(epg_entry.xmltv_event_id)); c != nullptr) {
                        schedules->DelEvent(c);
                        count++;
                    }
                }

                if (count > 0) {
                    schedules->Sort();
                }
            }
        }

        updateInProgress = false;
    }

    auto stop = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(stop - start);

    dsyslog("[extepg] Update epg took %ld ms.", duration.count());
}

cEvent* EpgReaderThread::createEvent(const Epg_Data& epgData, u_int32_t eventId) {
    auto event = new cEvent(eventId);
    updateEvent(epgData, event);

    return event;
}

void EpgReaderThread::updateEvent(const Epg_Data& epgData, cEvent* event) {
    event->SetStartTime(epgData.start_time);
    event->SetDuration(epgData.duration);
    event->SetTitle(epgData.title.c_str());
    event->SetDescription(epgData.description.c_str());

    if (!epgData.short_text.empty()) {
        event->SetShortText(epgData.short_text.c_str());
    }

    event->SetParentalRating(epgData.parental_rating);
    // event->SetVps(epgData.vps);
    event->SetAux(epgData.aux.c_str());
}
