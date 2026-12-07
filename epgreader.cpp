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

std::map<std::string, std::vector<unsigned int>> EpgReaderThread::collectSchedules() {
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

    return events;
}

void EpgReaderThread::Action() {
    int intervalMs = 2 * 60 * 1000;
    int iterations = intervalMs / 50;

    while (Running()) {
        bool expected = false;
        if (updateInProgress.compare_exchange_strong(expected, true)) {
            // Das Flag schuetzt nur das Einsammeln (processEpgLists gibt die Schedules-Sperre
            // zwischen den Kanaelen frei). Vor dem Senden freigeben: Der Server antwortet sofort
            // und schickt sein /triggerpost epgupdate evtl. noch, bevor dieser HTTP-Aufruf
            // zurueckkehrt. Mit gesetztem Flag wuerde das Update dann mit 503 abgelehnt.
            auto events = collectSchedules();
            updateInProgress = false;

            RestHandler::getInstance().SendCollectedEpg(events);
        }

        // wait for the next timer loop
        int counter = 0;
        while (counter++ < iterations && Running()) {
            cCondWait::SleepMs(50);
        }
    }
}

bool EpgReaderThread::processEpgLists(const EpgUpdateLists& list) {
    bool expected = false;
    if (!updateInProgress.compare_exchange_strong(expected, true)) {
        // collectSchedules or another update is running, the caller has to retry later
        esyslog("[extepg] EPG update rejected, another EPG operation is in progress");
        return false;
    }

    auto start = std::chrono::high_resolution_clock::now();

    int addedVdr = 0;
    int addedXmltv = 0;
    int deletedUnknown = 0;
    int deletedXmltvVdr = 0;

    // Liste 4: Events, die normalerweise aus dem DVB-Stream gelesen werden, hier aber nicht vorhanden sind
    for (const auto& epg_new_vdr : list.epg_new_vdr) {
        LOCK_SCHEDULES_WRITE;

        const auto schedules = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(epg_new_vdr.first.c_str())));
        if (schedules != nullptr) {
            int changed = 0;
            for (auto& epg_entry : epg_new_vdr.second) {
                if (schedules->GetEventById(epg_entry.event_id) == nullptr) {
                    schedules->AddEvent(createEvent(epg_entry, epg_entry.event_id));
                    changed++;
                }
            }

            if (changed > 0) {
                schedules->Sort();
            }
            addedVdr += changed;
        }
    }

    // Liste 1: neue XMLTV-Events
    for (const auto& epg_new_xmltv : list.epg_new_xmltv) {
        LOCK_SCHEDULES_WRITE;

        const auto schedules = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(epg_new_xmltv.first.c_str())));
        if (schedules != nullptr) {
            int changed = 0;
            for (auto& epg_entry : epg_new_xmltv.second) {
                // bei wiederholtem Update nicht doppelt anlegen
                if (schedules->GetEventById(epg_entry.xmltv_event_id) == nullptr) {
                    schedules->AddEvent(createEvent(epg_entry, epg_entry.xmltv_event_id));
                    changed++;
                }
            }

            if (changed > 0) {
                schedules->Sort();
            }
            addedXmltv += changed;
        }
    }

    // Liste 2: Events mit einer xmltv_event_id, die es nicht mehr gibt
    for (const auto& epg_unknown : list.epg_unknown_xmltv) {
        LOCK_SCHEDULES_WRITE;

        auto schedules = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(epg_unknown.first.c_str())));
        if (schedules != nullptr) {
            bool changed = false;
            for (auto& epg_entry : epg_unknown.second) {
                if (const auto c = const_cast<cEvent*>(schedules->GetEventById(epg_entry)); c != nullptr) {
                    schedules->DelEvent(c);
                    deletedUnknown++;
                    changed = true;
                }
            }

            if (changed) {
                // DelEvent haelt die Sortierung, markiert den Schedule aber nicht als geaendert
                schedules->SetModified();
            }
        }
    }

    // Liste 3: Events mit xmltv_event_id und vdr_event_id, das XMLTV-Event wird nicht mehr benoetigt
    for (const auto& epg_xmltv_vdr : list.epg_xmltv_vdr) {
        LOCK_SCHEDULES_WRITE;

        auto schedules = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(epg_xmltv_vdr.first.c_str())));
        if (schedules != nullptr) {
            bool changed = false;
            for (auto& epg_entry : epg_xmltv_vdr.second) {
                if (const auto c = const_cast<cEvent*>(schedules->GetEventById(epg_entry.xmltv_event_id)); c != nullptr) {
                    schedules->DelEvent(c);
                    deletedXmltvVdr++;
                    changed = true;
                }
            }

            if (changed) {
                // DelEvent haelt die Sortierung, markiert den Schedule aber nicht als geaendert
                schedules->SetModified();
            }
        }
    }

    updateInProgress = false;

    auto stop = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(stop - start);

    dsyslog("[extepg] Update epg took %lld ms: added %d VDR and %d XMLTV events, deleted %d unknown and %d replaced XMLTV events",
            static_cast<long long>(duration.count()), addedVdr, addedXmltv, deletedUnknown, deletedXmltvVdr);

    return true;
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
