#include <algorithm>
#include <vdr/channels.h>
#include <vdr/device.h>
#include <vdr/i18n.h>
#include <vdr/keys.h>
#include <vdr/skins.h>
#include <vdr/tools.h>
#include "switchtimer.h"

/*************************************************************************
* SwitchTimerThread
*************************************************************************/

SwitchTimerThread::SwitchTimerThread() : cThread("ExtEpg Switch Timer Thread") {
    dsyslog("extepg: create switch timer thread");
}

SwitchTimerThread::~SwitchTimerThread() {
    Stop();
}

bool ReplayStatus::Active() {
    std::scoped_lock lock(mutex);
    return !controls.empty();
}

void ReplayStatus::Replaying(const cControl* control, const char* /*name*/, const char* /*fileName*/, bool on) {
    std::scoped_lock lock(mutex);
    if (on) {
        controls.insert(control);
    } else {
        controls.erase(control);
    }
}

void SwitchTimerThread::Start() {
    if (!replayStatus) {
        replayStatus = std::make_unique<ReplayStatus>();
    }
    cThread::Start();
}

void SwitchTimerThread::Stop() {
    // Wartet der Thread gerade auf eine Antwort im OSD, endet er erst danach (höchstens rund 90 Sekunden)
    Cancel(-1);
    wakeup.Signal();
    while (Active()) {
        cCondWait::SleepMs(10);
    }

    replayStatus.reset();
    dsyslog("extepg: destroy switch timer thread");
}

void SwitchTimerThread::FetchNow() {
    fetchNow = true;
    wakeup.Signal();
}

std::string SwitchTimerThread::Handle(const SwitchTimerData& timer) {
    const tChannelID channelId = tChannelID::FromString(timer.channel_id.c_str());
    std::string channelName;
    int channelNumber = 0;
    {
        LOCK_CHANNELS_READ;
        if (const cChannel* channel = Channels->GetByChannelID(channelId)) {
            channelName = channel->Name();
            channelNumber = channel->Number();
        }
    }

    const char* title = timer.title.c_str();
    if (channelNumber == 0) {
        isyslog("[extepg] switch timer %d: channel %s of '%s' not found", timer.id, timer.channel_id.c_str(), title);
        Skins.QueueMessage(mtError, cString::sprintf(tr("Switch timer: channel of '%s' not found"), title));
        return "F";
    }

    if (cDevice::CurrentChannel() == channelNumber) {
        dsyslog("[extepg] switch timer %d: already on channel %s", timer.id, channelName.c_str());
        return "S";
    }

    const cString startTime = TimeString(static_cast<time_t>(timer.start_time));
    const auto now = time(nullptr);
    const bool running = timer.start_time <= now;

    if (replayStatus && replayStatus->Active()) {
        // während einer Wiedergabe nur Bescheid geben: Umschalten würde sie nicht beenden
        Skins.QueueMessage(mtInfo, running ? cString::sprintf(tr("%s is running on %s"), title, channelName.c_str())
                                           : cString::sprintf(tr("%s starts at %s on %s"), title, *startTime,
                                                              channelName.c_str()));
        isyslog("[extepg] switch timer %d: replay active, not switched", timer.id);
        return "D";
    }

    if (running && timer.immediate) {
        // für eine laufende Sendung angelegt: der Benutzer will gerade jetzt umschalten, daher ohne Frage
        dsyslog("[extepg] switch timer %d: created for a running programme, switching without asking", timer.id);
    } else {
        // die Frage bleibt bis zum Beginn stehen (mindestens 15 Sekunden); die Wartezeit lässt Luft, falls das OSD
        // gerade belegt ist und die Meldung später erscheint
        const int seconds = static_cast<int>(std::clamp<int64_t>(timer.start_time - now, 15, LeadSeconds));
        const cString question = running ? cString::sprintf(tr("%s is running on %s - OK to switch"), title,
                                                            channelName.c_str())
                                         : cString::sprintf(tr("%s at %s on %s - OK to switch"), title, *startTime,
                                                            channelName.c_str());
        const int key = Skins.QueueMessage(mtInfo, question, seconds, seconds + 30);
        if (key < 0 || NORMALKEY(static_cast<eKeys>(key)) != kOk) {
            isyslog("[extepg] switch timer %d: not confirmed, not switched to %s", timer.id, channelName.c_str());
            return "D";
        }
    }

    bool switched = false;
    {
        LOCK_CHANNELS_READ;
        if (const cChannel* channel = Channels->GetByChannelID(channelId)) {
            switched = cDevice::PrimaryDevice()->SwitchChannel(channel, true);
        }
    }

    if (!switched) {
        // die Meldung (z.B. "Kanal nicht verfügbar!") zeigt VDR selbst an
        isyslog("[extepg] switch timer %d: switching to %s failed", timer.id, channelName.c_str());
        return "F";
    }

    isyslog("[extepg] switch timer %d: switched to %s for '%s'", timer.id, channelName.c_str(), title);
    return "S";
}

void SwitchTimerThread::Action() {
    time_t lastFetch = 0;

    while (Running()) {
        time_t now = time(nullptr);

        if (fetchNow.exchange(false) || now - lastFetch >= FetchIntervalSeconds) {
            lastFetch = now;

            for (auto it = unreported.begin(); it != unreported.end() && Running();) {
                if (RestHandler::getInstance().MarkSwitchTimer(Setup.SVDRPHostName, it->first, it->second)) {
                    it = unreported.erase(it);
                } else {
                    ++it;
                }
            }

            if (auto list = RestHandler::getInstance().GetSwitchTimers(Setup.SVDRPHostName)) {
                timers = std::move(*list);

                // nur merken, was der Server noch liefert oder noch nicht angenommen hat
                std::erase_if(handled, [this](int id) {
                    return !unreported.contains(id)
                           && std::ranges::none_of(timers, [id](const SwitchTimerData& t) { return t.id == id; });
                });
            }
        }

        for (const auto& timer : timers) {
            if (!Running()) {
                break;
            }
            if (handled.contains(timer.id)) {
                continue;
            }

            now = time(nullptr);
            if (now < timer.start_time - LeadSeconds
                || now > std::max(timer.start_time + LateSeconds, timer.stop_time)) {
                continue;
            }

            handled.insert(timer.id);
            const std::string status = Handle(timer);
            if (!RestHandler::getInstance().MarkSwitchTimer(Setup.SVDRPHostName, timer.id, status)) {
                unreported[timer.id] = status;
            }
        }

        // jede Sekunde prüfen; FetchNow und Stop wecken sofort
        if (Running() && !fetchNow) {
            wakeup.Wait(1000);
        }
    }
}
