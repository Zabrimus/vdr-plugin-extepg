#pragma once
#include <vdr/epg.h>

class ExtEpgHandler : public cEpgHandler {
private:
    bool sendEpg;

public:
    explicit ExtEpgHandler(bool sendEpg);
    ~ExtEpgHandler() override;

    bool HandleEvent(cEvent* Event) override;
    bool DropOutdated(cSchedule* Schedule, time_t SegmentStart, time_t SegmentEnd, uchar TableID, uchar Version) override;
};
