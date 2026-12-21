#include <algorithm>
#include <charconv>
#include <string_view>
#include <vector>
#include "extepghandler.h"
#include "resthandler.h"

static bool Differs(const char* current, const std::string& value) {
    return value != (current ? current : "");
}

bool ApplyEpgData(cEvent* event, const ShortEpgData& data) {
    bool changed = false;
    if (Differs(event->Title(), data.title)) {
        event->SetTitle(data.title.c_str());
        changed = true;
    }
    if (Differs(event->ShortText(), data.short_text)) {
        event->SetShortText(data.short_text.c_str());
        changed = true;
    }
    if (Differs(event->Description(), data.description)) {
        event->SetDescription(data.description.c_str());
        changed = true;
    }
    return changed;
}

// HandleEvent ergänzt eine Sendung nur, wenn der VDR ihre EIT-Daten verarbeitet, und das geschieht je Tabellenversion
// nur einmal. Kannte der Server die Event-ID in diesem Moment noch nicht (die Sendung stand bis dahin nur aus XMLTV in
// der Datenbank), bliebe sie bis zur nächsten EIT-Version des Senders unergänzt. Deshalb wird nach jedem Laden des
// Caches nachgezogen. Es wird immer der ganze Cache geprüft, nicht nur die Unterschiede zum vorigen Stand: Beim Start
// liest der VDR epg.data in einem eigenen Thread, der erste Abgleich kann also vor dem Einlesen laufen.
int ApplyEpgCache(const std::map<std::string, ShortEpgData>& cache) {
    struct Entry {
        std::string_view channel;
        tEventID eventId;
        const ShortEpgData* data;
    };

    std::vector<Entry> entries;
    entries.reserve(cache.size());
    for (const auto& [key, data] : cache) {
        // Schlüssel: <Kanal-ID>.<Event-ID>; die Kanal-ID enthält selbst Punkte (z.B. S19.2E-...)
        const auto dot = key.rfind('.');
        if (dot == std::string::npos || dot == 0) {
            continue;
        }
        tEventID eventId = 0;
        const char* first = key.data() + dot + 1;
        const char* last = key.data() + key.size();
        if (auto [ptr, ec] = std::from_chars(first, last, eventId); ec != std::errc() || ptr != last) {
            continue;
        }
        entries.push_back({std::string_view(key).substr(0, dot), eventId, &data});
    }

    // je Kanal einmal sperren, damit der EIT-Thread nicht lange warten muss
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.channel < b.channel; });

    int updated = 0;
    for (std::size_t i = 0; i < entries.size();) {
        const auto channel = entries[i].channel;
        std::size_t end = i;
        while (end < entries.size() && entries[end].channel == channel) {
            end++;
        }

        {
            LOCK_SCHEDULES_WRITE;
            const std::string channelId(channel);
            auto schedule = const_cast<cSchedule*>(Schedules->GetSchedule(tChannelID::FromString(channelId.c_str())));
            if (schedule != nullptr) {
                bool modified = false;
                for (std::size_t j = i; j < end; j++) {
                    auto event = const_cast<cEvent*>(schedule->GetEventById(entries[j].eventId));
                    if (event != nullptr && ApplyEpgData(event, *entries[j].data)) {
                        modified = true;
                        updated++;
                    }
                }
                if (modified) {
                    schedule->SetModified();
                }
            }
        }

        i = end;
    }

    return updated;
}


ExtEpgHandler::ExtEpgHandler(bool sendEpg) : sendEpg(sendEpg) {
}

ExtEpgHandler::~ExtEpgHandler() {
}

bool ExtEpgHandler::HandleEvent(cEvent* Event) {
    if (sendEpg) {
        RestHandler::getInstance().HandleEvent(Event);
    }

    std::string key = "";
    key.append(Event->ChannelID().ToString()).append(".").append(std::to_string(Event->EventID()));

    std::shared_lock lock(allEpgDataMutex);
    auto dbEpg = allEpgData.find(key);
    if (dbEpg != allEpgData.end()) {
        ApplyEpgData(Event, dbEpg->second);
    }

    return false;
}

bool ExtEpgHandler::DropOutdated(cSchedule* Schedule, time_t SegmentStart, time_t SegmentEnd, uchar TableID, uchar Version) {
    if (sendEpg) {
        RestHandler::getInstance().DropOutdated(*Schedule->ChannelID().ToString(), SegmentStart, SegmentEnd, TableID, Version);
    }

    return false;
}
