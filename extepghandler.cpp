#include "extepghandler.h"
#include "resthandler.h"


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
        const auto& epg = dbEpg->second;
        Event->SetTitle(epg.title.c_str());
        Event->SetShortText(epg.short_text.c_str());
        Event->SetDescription(epg.description.c_str());
    }

    return false;
}

bool ExtEpgHandler::DropOutdated(cSchedule* Schedule, time_t SegmentStart, time_t SegmentEnd, uchar TableID, uchar Version) {
    if (sendEpg) {
        RestHandler::getInstance().DropOutdated(*Schedule->ChannelID().ToString(), SegmentStart, SegmentEnd, TableID, Version);
    }

    return false;
}
