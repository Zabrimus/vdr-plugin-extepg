#pragma once
#include <map>
#include <string>
#include <vdr/epg.h>
#include "resthandler.h"

// Schreibt Titel, Kurztext und Beschreibung auf die Sendung, nur wenn sie sich unterscheiden. true bei Änderung.
bool ApplyEpgData(cEvent* event, const ShortEpgData& data);

// Überträgt den EPG-Cache auf Sendungen, die der VDR schon hat; geschrieben wird nur, was abweicht. Liefert die Zahl der
// geänderten Sendungen. cache muss bis zum Ende des Aufrufs bestehen bleiben; allEpgDataMutex darf beim Aufruf nicht
// gehalten werden (HandleEvent nimmt ihn, während der EIT-Thread die Schedules sperrt).
int ApplyEpgCache(const std::map<std::string, ShortEpgData>& cache);

class ExtEpgHandler : public cEpgHandler {
private:
    bool sendEpg;

public:
    explicit ExtEpgHandler(bool sendEpg);
    ~ExtEpgHandler() override;

    bool HandleEvent(cEvent* Event) override;
    bool DropOutdated(cSchedule* Schedule, time_t SegmentStart, time_t SegmentEnd, uchar TableID, uchar Version) override;
};
