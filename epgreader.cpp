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

std::map<std::string, std::vector<unsigned int>> EpgReaderThread::collectSchedules(XmltvTimes& xmltvTimes) {
    std::map<std::string, std::vector<unsigned int>> events = {};

    {
        const auto now = time(nullptr);
        LOCK_SCHEDULES_READ;
        for (const cSchedule* p = Schedules->First(); p; p = Schedules->Next(p)) {
            auto channelId = p->ChannelID().ToString();

            for (const cEvent* e = p->Events()->First(); e; e = p->Events()->Next(e)) {
                if (e->EndTime() > now) {
                    events[*channelId].push_back(e->EventID());
                    // vom Plugin angelegte XMLTV-Sendung (EIT-Event-IDs sind 16 Bit)
                    if (e->EventID() > 0xFFFF) {
                        xmltvTimes[*channelId].push_back({static_cast<int64_t>(e->EventID()),
                                                          static_cast<int64_t>(e->StartTime()),
                                                          static_cast<int64_t>(e->Duration())});
                    }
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
        if (!RestHandler::getInstance().HelloSucceeded()) {
            cCondWait::SleepMs(1000);
            continue;
        }

        bool expected = false;
        if (updateInProgress.compare_exchange_strong(expected, true)) {
            XmltvTimes xmltvTimes;
            auto events = collectSchedules(xmltvTimes);
            updateInProgress = false;

            RestHandler::getInstance().SendCollectedEpg(events, xmltvTimes);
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
        esyslog("[extepg] EPG update rejected, another EPG operation is in progress");
        return false;
    }

    auto start = std::chrono::high_resolution_clock::now();

    int addedVdr = 0;
    int addedXmltv = 0;
    int updatedXmltv = 0;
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
            int updated = 0;
            for (auto& epg_entry : epg_new_xmltv.second) {
                if (auto existing = const_cast<cEvent*>(schedules->GetEventById(epg_entry.xmltv_event_id));
                    existing == nullptr) {
                    schedules->AddEvent(createEvent(epg_entry, epg_entry.xmltv_event_id));
                    changed++;
                } else if (existing->StartTime() != static_cast<time_t>(epg_entry.start_time)
                           || existing->Duration() != static_cast<int>(epg_entry.duration)) {
                    // schon vorhanden, aber der Server hat die Zeiten geändert (z.B. auf eine Lücke zugeschnitten)
                    updateEvent(epg_entry, existing);
                    updated++;
                }
            }

            if (changed > 0 || updated > 0) {
                schedules->Sort();
                schedules->SetModified();
            }
            addedXmltv += changed;
            updatedXmltv += updated;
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
                schedules->SetModified();
            }
        }
    }

    updateInProgress = false;

    auto stop = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(stop - start);

    dsyslog("[extepg] Update epg took %lld ms: added %d VDR and %d XMLTV events, updated times of %d XMLTV events, "
            "deleted %d unknown and %d replaced XMLTV events",
            static_cast<long long>(duration.count()), addedVdr, addedXmltv, updatedXmltv, deletedUnknown, deletedXmltvVdr);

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
