#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <vdr/status.h>
#include <vdr/thread.h>
#include "resthandler.h"

// Laufende Wiedergaben, wie VDR sie über cStatus::Replaying meldet (Aufnahmen, Wiedergabe-Plugins). Live-Bild im
// Transfer-Modus (Tuner und Ausgabegerät verschieden, z.B. softhddevice) ist zwar auch ein cControl, wird hier aber
// nicht gemeldet und gilt deshalb nicht als Wiedergabe.
class ReplayStatus : public cStatus {
public:
    bool Active();

protected:
    void Replaying(const cControl* control, const char* name, const char* fileName, bool on) override;

private:
    std::mutex mutex;
    std::set<const cControl*> controls;
};

// Umschalttimer (Option -s): holt die wartenden Umschalttimer dieses VDR vom Server und fragt 60 Sekunden vor Beginn
// einer Sendung im OSD, ob umgeschaltet werden soll. Das Ergebnis geht an den Server zurück.
class SwitchTimerThread : public cThread {
private:
    SwitchTimerThread();
    ~SwitchTimerThread() override;

public:
    SwitchTimerThread(const SwitchTimerThread&) = delete;
    SwitchTimerThread& operator=(const SwitchTimerThread&) = delete;

    static SwitchTimerThread& getInstance() {
        static SwitchTimerThread instance;
        return instance;
    }

    // Start legt den Wiedergabe-Monitor an (im Hauptthread, vor dem Thread selbst)
    void Start();
    void Stop();

    // holt die Liste sofort beim Server ab (Trigger des Servers nach Anlegen oder Löschen eines Umschalttimers)
    void FetchNow();

    // so viele Sekunden vor Beginn fragt der VDR
    static constexpr int LeadSeconds = 60;
    // bis zum Ende der Sendung wird noch gefragt (laufende Sendung, VDR gerade erst gestartet, OSD war belegt),
    // mindestens aber bis so viele Sekunden nach Beginn
    static constexpr int LateSeconds = 300;
    // so oft wird die Liste beim Server abgeholt
    static constexpr int FetchIntervalSeconds = 30;

protected:
    void Action() override;

private:
    // fragt im OSD und schaltet um; Ergebnis für den Server: "S" umgeschaltet, "D" nicht umgeschaltet, "F" nicht möglich
    std::string Handle(const SwitchTimerData& timer);

    std::unique_ptr<ReplayStatus> replayStatus;

    std::vector<SwitchTimerData> timers;
    // schon behandelte Umschalttimer, damit nicht zweimal gefragt wird, solange der Server sie noch als wartend liefert
    std::set<int> handled;
    // Ergebnisse, die der Server noch nicht angenommen hat
    std::map<int, std::string> unreported;

    std::atomic<bool> fetchNow{false};
    cCondWait wakeup;
};
