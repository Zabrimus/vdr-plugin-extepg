#include <format>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <atomic>
#include <deque>
#include <thread>
#include <condition_variable>
#include "resthandler.h"

#include "epgreader.h"

std::shared_mutex allEpgDataMutex;
std::map<std::string, ShortEpgData> allEpgData;

// Netzwerkfehler pro Endpunkt hoechstens alle 5 Minuten melden, dazwischen nur zaehlen
void LogNetworkError(const char* endpoint) {
    struct ErrorState {
        std::chrono::steady_clock::time_point last{};
        std::size_t suppressed{0};
    };
    static std::mutex stateMutex;
    static std::map<std::string, ErrorState> states;
    constexpr auto interval = std::chrono::minutes(5);

    std::scoped_lock lock(stateMutex);
    auto now = std::chrono::steady_clock::now();
    auto& state = states[endpoint];
    if (state.last == std::chrono::steady_clock::time_point{} || now - state.last >= interval) {
        if (state.suppressed > 0) {
            esyslog("[extepg] Network error: %s (%zu further messages suppressed)", endpoint, state.suppressed);
        } else {
            esyslog("[extepg] Network error: %s", endpoint);
        }
        state.last = now;
        state.suppressed = 0;
    } else {
        ++state.suppressed;
    }
}

// Wert fuer einen Query-Parameter kodieren
static std::string Enc(std::string_view value) {
    return glz::url_encode(value);
}

struct read_opts : glz::opts {
    bool skip_null_members = true;
    bool error_on_unknown_keys = false;
};

void RestHandler::Init(const std::string& url, const std::string& host, const std::string& port, bool sendEpg) {
    this->url = url;
    this->host = host;
    this->port = port;

    server.get("/trigger", [](const glz::request& req, glz::response& res) {
                   // Access parsed query parameters
                   std::string name;

                   if (auto it = req.query.find("name"); it != req.query.end()) {
                       name = it->second; // URL-decoded automatically
                   }

                   if (name == "epgcache") {
                       // Der Abruf laeuft im Reload-Thread. Hier wird nur begrenzt gewartet: Ist er
                       // rechtzeitig fertig, gilt wie frueher 200 = Cache ersetzt. Sonst 202, damit sich
                       // der Handler nicht mit einem Server verklemmt, der auf diese Antwort wartet.
                       // Unter 5 s bleiben: so lange wartet der TriggerClient des extepg-Servers.
                       const auto result = getInstance().ReloadEpgCache(std::chrono::seconds(4));
                       if (!result.has_value()) {
                           res.status(202);
                       } else if (*result) {
                           res.status(200);
                       } else {
                           res.status(502).body("Unable to load EPG cache");
                       }
                       return;
                   }

                   res.status(404);
               }
    );

    server.post("/triggerpost", [](const glz::request& req, glz::response& res) {
        // Access parsed query parameters
        std::string name;

        if (auto it = req.query.find("name"); it != req.query.end()) {
            name = it->second; // URL-decoded automatically
        }

        if (name == "epgupdate") {
            EpgUpdateLists list;

            if (auto ec = glz::read_json(list, req.body)) {
                esyslog("[extepg] glaze error in trigger epg update: %s\n", glz::format_error(ec, req.body).c_str());

                res.status(400).body("Invalid JSON");
                return;
            }

            if (!EpgReaderThread::getInstance().processEpgLists(list)) {
                // nicht angewendet, der Server muss es spaeter erneut versuchen
                res.status(503).body("EPG update in progress");
                return;
            }

            /*
            printf("NewXml: %ld\n", list.epg_new_xmltv.size());
            printf("Unknown XMLTV: %ld\n", list.epg_unknown_xmltv.size());
            printf("VdrXml: %ld\n", list.epg_xmltv_vdr.size());
            */
        } else {
            res.status(404);
            return;
        }

        res.status(200);
    });

    StartCacheReloader();

    // Port wurde in ProcessArgs geprueft (1..65535)
    const auto portNumber = static_cast<uint16_t>(std::atoi(this->port.c_str()));
    server.bind(portNumber);

    // glaze meldet einen Bind-Fehler nur ueber den error_handler (stderr) und start()
    // kehrt dann stillschweigend zurueck. Deshalb selbst pruefen, ob der Server gebunden ist.
    asio::error_code bindEc;
    server.port(bindEc);
    if (bindEc) {
        esyslog("[extepg] unable to bind local HTTP server to port %u (port in use or no permission). "
                "/trigger and /triggerpost are not available, EPG updates from the server will not be received",
                static_cast<unsigned>(portNumber));
    } else {
        // Laufzeitfehler des Servers (z.B. abgebrochene Verbindungen) ins VDR-Log statt nach stderr, gedrosselt
        server.on_error([](std::error_code ec, std::source_location) {
            LogNetworkError(std::format("local HTTP server: {}", ec.message()).c_str());
        });

        server.start();
        isyslog("[extepg] local HTTP server listening on port %u", static_cast<unsigned>(portNumber));
    }

    if (sendEpg) {
        StartEpgWorker();
    }
}

void RestHandler::Stop() {
    StopEpgWorker();

    // vor server.stop(): weckt einen /trigger-Handler, der noch auf das Neuladen wartet
    StopCacheReloader();

    server.stop();
}

void RestHandler::StartCacheReloader() {
    cacheStopping = false;
    cacheClient = std::make_unique<glz::http_client>();
    cacheReloadThread = std::thread([this] { CacheReloadLoop(); });
}

void RestHandler::StopCacheReloader() {
    {
        std::scoped_lock lock(cacheReloadMutex);
        cacheStopping = true;
    }
    cacheReloadCv.notify_all();

    // Der Thread bricht einen laufenden Abruf nach spaetestens ~100 ms ab
    if (cacheReloadThread.joinable()) {
        cacheReloadThread.join();
    }

    // stoppt den io_context des Clients, ein noch offener Abruf wird verworfen
    cacheClient.reset();
}

std::optional<bool> RestHandler::ReloadEpgCache(std::chrono::milliseconds maxWait) {
    std::unique_lock lock(cacheReloadMutex);
    if (cacheStopping) {
        return std::nullopt;
    }

    // Diese Anforderung gilt erst als erledigt, wenn ein Abruf fertig ist, der nach ihr begonnen hat.
    // Kommt sie waehrend eines laufenden Abrufs, folgt deshalb ein weiterer Abruf.
    const auto gen = ++cacheRequestedGen;
    cacheReloadCv.notify_all();

    const bool done = cacheReloadCv.wait_for(lock, maxWait, [this, gen] {
        return cacheCompletedGen >= gen || cacheStopping;
    });

    if (!done || cacheCompletedGen < gen) {
        return std::nullopt;
    }

    return cacheLastOk;
}

void RestHandler::CacheReloadLoop() {
    std::unique_lock lock(cacheReloadMutex);

    while (true) {
        cacheReloadCv.wait(lock, [this] { return cacheStopping || cacheRequestedGen > cacheCompletedGen; });
        if (cacheStopping) {
            break;
        }

        // alle bis jetzt angeforderten Generationen werden von diesem Abruf abgedeckt
        const auto target = cacheRequestedGen;
        lock.unlock();

        auto data = FetchEpgCacheAbortable();
        if (data && !data->empty()) {
            std::scoped_lock dataLock(allEpgDataMutex);
            allEpgData.swap(*data);
        }

        lock.lock();
        if (cacheStopping) {
            break;
        }
        cacheCompletedGen = target;
        cacheLastOk = data.has_value();
        cacheReloadCv.notify_all();
    }
}

std::optional<std::map<std::string, ShortEpgData>> RestHandler::FetchEpgCacheAbortable() {
    const glz::http_headers headers = {
        {"Content-Type", "text/plain"},
    };

    auto future = cacheClient->get_async(url + "/extepg/getepgcache", headers);

    const auto deadline = std::chrono::steady_clock::now() + CacheFetchTimeout;
    while (future.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
        if (cacheStopping) {
            // Beenden: nicht weiter warten, der Abruf wird mit dem Client verworfen
            return std::nullopt;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            esyslog("[extepg] timeout while loading EPG cache from server");
            return std::nullopt;
        }
    }

    try {
        return ParseEpgCacheResponse(future.get());
    } catch (const std::future_error& e) {
        esyslog("[extepg] loading EPG cache failed: %s", e.what());
        return std::nullopt;
    }
}

std::optional<std::map<std::string, ShortEpgData>> RestHandler::ParseEpgCacheResponse(
    const std::expected<glz::response, std::error_code>& response) {
    if (!response) {
        LogNetworkError("/extepg/getepgcache");
        return std::nullopt;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/getepgcache");
        return std::nullopt;
    }

    std::map<std::string, ShortEpgData> data{};
    if (auto ec = glz::read<read_opts{}>(data, response->response_body.c_str())) {
        esyslog("[extepg] Invalid Json: %s\n", glz::format_error(ec, response->response_body.c_str()).c_str());
        return std::nullopt;
    }

    return data;
}

bool RestHandler::AddEpgData(const char* channelId, const std::string& data) {
    if (data.empty()) {
        // no data, no error
        return true;
    }
    const glz::http_headers headers = {
        {"Content-Type", "text/plain"},
        {"X-ChannelId", channelId}
    };

    auto response = client.post(url + "/extepg/insertvdrepg", data, headers);

    if (!response) {
        LogNetworkError("/extepg/insertvdrepg");
        return false;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/insertvdrepg");
        return false;
    }

    return true;
}

bool RestHandler::AddVdrChannel(const std::string& data) {
    const glz::http_headers headers = {
        {"Content-Type", "text/plain"},
    };

    auto response = client.post(url + "/extepg/insertvdrchannel", data, headers);

    if (!response) {
        LogNetworkError("/extepg/insertvdrchannel");
        return false;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/insertvdrchannel");
        return false;
    }

    return true;
}

std::map<std::string, ShortEpgData> RestHandler::GetEpgCache() {
    const glz::http_headers headers = {
        {"Content-Type", "text/plain"},
    };

    auto data = ParseEpgCacheResponse(client.get(url + "/extepg/getepgcache", headers));
    return data ? std::move(*data) : std::map<std::string, ShortEpgData>{};
}

void RestHandler::SendCollectedEpg(const std::map<std::string, std::vector<unsigned int>>& events) {
    std::string buffer{};
    if (auto ec = glz::write_json(events, buffer)) {
        esyslog("[extepg] glaze error in SendCollectedEpg: %s\n", glz::format_error(ec).c_str());
        return;
    }

    auto cmdUrl = std::format("{}/extepg/collectedepg?vdr={}", url, Enc(Setup.SVDRPHostName));
    auto response = client.post(cmdUrl, buffer);

    if (!response) {
        LogNetworkError("/extepg/collectedepg");
        return;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/collectedepg");
    }
}

void RestHandler::DropOutdated(const char* ChannelId, time_t SegmentStart, time_t SegmentEnd, uchar TableId, uchar Version) {
    // Wird von VDR mit gehaltener Schedules-Schreibsperre aufgerufen: kein HTTP hier, nur einreihen.
    // Der EPG-Worker sendet die Anfrage spaeter.
    auto key = std::format("{}.{}.{}", ChannelId, SegmentStart, TableId);
    {
        std::scoped_lock lock(epgQueueMutex);
        if (auto pending = dropPending.find(key); pending != dropPending.end()) {
            // gleiches Segment noch nicht gesendet: nur aktualisieren
            pending->second.segmentEnd = SegmentEnd;
            pending->second.version = Version;
            return;
        }
        if (dropQueue.size() >= MaxDropQueueSize) {
            dropPending.erase(dropQueue.front());
            dropQueue.pop_front();
        }
        dropPending.emplace(key, PendingDrop{key, ChannelId, SegmentStart, SegmentEnd, TableId, Version});
        dropQueue.push_back(std::move(key));
    }
    epgQueueCv.notify_one();
}

bool RestHandler::SendDropOutdated(const PendingDrop& drop) {
    auto cmdUrl = std::format("{}/extepg/dropoutdated?channelid={}&segmentstart={}&segmentend={}&tableid={}&version={}",
                              url, Enc(drop.channelId), drop.segmentStart, drop.segmentEnd, drop.tableId, drop.version);

    auto response = client.get(cmdUrl);

    if (!response) {
        LogNetworkError("/extepg/dropoutdated");
        return false;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/dropoutdated");
    }

    // HTTP-Fehler werden nicht wiederholt, nur Netzwerkfehler
    return true;
}

bool RestHandler::TimerUpdate(const std::string& timerUpdate) {
    if (timerUpdate.empty()) {
        // no data, no error
        return true;
    }

    const glz::http_headers headers = {
        {"Content-Type", "text/plain"},
    };

    auto response = client.post(url + "/extepg/timerupdate", timerUpdate, headers);

    if (!response) {
        LogNetworkError("/extepg/timerupdate");
        return false;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/timerupdate");
        return false;
    }

    return true;
}

std::vector<TimerUpdateData> RestHandler::ReadTimerUpdates(char* vdr, char type) {
    auto cmdUrl = std::format("{}/extepg/gettimerupdates?vdr={}&type={}", url, Enc(vdr), type);
    auto response = client.get(cmdUrl);

    if (!response) {
        LogNetworkError("/extepg/gettimerupdates");
        return {};
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/gettimerupdates");
        return {};
    }

    std::vector<TimerUpdateData> data{};

    if (response->response_body.empty()) {
        return {};
    }

    if (auto ec = glz::read<read_opts{}>(data, response->response_body.c_str())) {
        esyslog("[extepg] glaze error in ReadTimerUpdates: %s\n", glz::format_error(ec, response->response_body.c_str()).c_str());
        return {};
    }

    return data;
}

void RestHandler::FinishTimerUpdates(const std::string& vdr, const std::string& timerUpdate, const std::string& mod) {
    if (timerUpdate.empty()) {
        // no data, no error
        return;
    }

    const glz::http_headers headers = {
        {"Content-Type", "text/plain"},
        {"X-VDR", vdr},
        {"X-MOD", mod}
    };

    auto response = client.post(url + "/extepg/marktimerupdate", timerUpdate, headers);

    if (!response) {
        LogNetworkError("/extepg/marktimerupdate");
        return;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/marktimerupdate");
    }
}

void RestHandler::UpdateMargins(char* vdr, int margin_start, int margin_stop) {
    static std::mutex marginMutex;
    static int savedStart = -1;
    static int savedStop = -1;

    {
        std::scoped_lock lock(marginMutex);
        if (savedStart == margin_start && savedStop == margin_stop) {
            return;
        }
    }

    auto cmdUrl = std::format("{}/extepg/updatemargins?machineName={}&marginStart={}&marginEnd={}", url, Enc(vdr), margin_start,
                              margin_stop);
    auto response = client.get(cmdUrl);

    if (!response) {
        LogNetworkError("/extepg/updatemargins");
        return;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/updatemargins");
        return;
    }

    std::scoped_lock lock(marginMutex);
    savedStart = margin_start;
    savedStop = margin_stop;
}

// Ermittelt den IANA-Zonennamen:
// Erst /etc/localtime vollstaendig aufgeloest,
// dann zuletzt current_zone() (das bei Zwischen-Symlinks wie /var/run/localtime auf Etc/UTC faellt)
static std::string GetLocalTimezoneName() {
    constexpr std::string_view zoneinfo = "zoneinfo/";

    std::error_code ec;
    auto target = std::filesystem::canonical("/etc/localtime", ec);
    if (!ec) {
        auto path = target.generic_string();
        if (auto pos = path.rfind(zoneinfo); pos != std::string::npos) {
            auto name = path.substr(pos + zoneinfo.size());
            if (!name.empty()) {
                return name;
            }
        }
    }

    // current_zone() wirft, wenn keine tzdata vorhanden ist (z.B. /etc/localtime als Kopie ohne zoneinfo)
    try {
        return std::string(std::chrono::current_zone()->name());
    } catch (const std::exception& e) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            esyslog("[extepg] unable to determine local timezone (%s), using UTC", e.what());
        }
    }

    return "UTC";
}

bool RestHandler::SendHello() {
    const glz::http_headers headers = {
        {"Content-Type", "text/plain"},
    };

    if (strlen(Setup.SVDRPHostName) == 0) {
        esyslog("[extepg] SVDRPHostName is not configured. Not all functionality of extepg is available");
        return false;
    }

    // get local timezone
    const auto localTimezone = GetLocalTimezoneName();

    auto cmdUrl = std::format("{}/extepg/hello?machineName={}&host={}&port={}&tz={}",
                              url, Enc(Setup.SVDRPHostName), Enc(host), Enc(port), Enc(localTimezone));

    auto response = client.get(cmdUrl, headers);

    if (!response) {
        LogNetworkError("/extepg/hello");
        return false;
    }

    if (response->status_code >= 400) {
        esyslog("[extepg] Server Error: %d: %s", response->status_code, "/extepg/hello");
        return false;
    }

    return true;
}

EpgData RestHandler::createEpgData(const cEvent* event) {
    EpgData data;

    data.event_id = event->EventID();
    data.start_time = event->StartTime();
    data.duration = event->Duration();
    data.table_id = event->TableID();
    data.version = event->Version();
    data.title = event->Title() ? event->Title() : "";
    data.short_text = event->ShortText() ? event->ShortText() : "";

    if (event->Description()) {
        data.description = event->Description();

        // remove illegal characters
        std::ranges::replace(data.description, static_cast<char>(0x1A), ' ');
    }

    data.parental_rating = event->ParentalRating();
    data.vps = event->Vps();

    if (event->Aux()) {
        data.aux = event->Aux();
    }

    return data;
}

std::string RestHandler::serializeEpgData(const EpgData& data) {
    std::vector<EpgData> epgData{data};
    return serializeEpgData(epgData);
}

std::string RestHandler::serializeEpgData(const std::vector<EpgData>& data) {
    std::string bufferEpg{};

    if (auto ec = glz::write_json(data, bufferEpg)) {
        esyslog("[extepg] glaze error in serializeEpgData: %s\n", glz::format_error(ec, bufferEpg).c_str());
        return "";
    }

    return bufferEpg;
}

void RestHandler::StartEpgWorker() {
    epgWorkerRunning = true;
    epgWorker = std::thread([this] { EpgWorkerLoop(); });
}

void RestHandler::StopEpgWorker() {
    {
        std::scoped_lock lock(epgQueueMutex);
        epgWorkerRunning = false;
    }
    epgQueueCv.notify_all();
    if (epgWorker.joinable()) {
        epgWorker.join();
    }
}

void RestHandler::HandleEvent(const cEvent* event) {
    // Nur serialisieren und einreihen, kein HTTP im VDR-Callback
    auto json = serializeEpgData(createEpgData(event));
    auto channelId = std::string(*event->ChannelID().ToString());
    auto key = std::format("{}.{}", channelId, event->EventID());
    auto hash = std::hash<std::string>{}(json);
    auto endTime = event->EndTime();
    {
        std::scoped_lock lock(epgQueueMutex);
        auto pending = epgPending.find(key);
        if (pending != epgPending.end()) {
            // Gleiches Event noch in der Queue: nur den Inhalt aktualisieren, kein neuer Queue-Eintrag.
            // Muss vor der epgSent-Pruefung stehen, sonst bleibt ein veralteter Stand in der Queue.
            pending->second.json = std::move(json);
            pending->second.hash = hash;
            pending->second.endTime = endTime;
            return;
        }
        if (auto sent = epgSent.find(key); sent != epgSent.end() && sent->second.hash == hash) {
            // unverändert, bereits erfolgreich gesendet
            return;
        }
        if (epgQueue.size() >= MaxEpgQueueSize) {
            epgPending.erase(epgQueue.front());
            epgQueue.pop_front();
            if (++droppedEpgEvents % 1000 == 1) {
                esyslog("[extepg] EPG queue full, dropped %zu events so far", droppedEpgEvents);
            }
        }
        epgPending.emplace(key, PendingEpg{key, std::move(channelId), std::move(json), hash, endTime});
        epgQueue.push_back(std::move(key));
    }
    epgQueueCv.notify_one();
}

void RestHandler::EpgWorkerLoop() {
    constexpr std::size_t reportInterval = 1000;

    std::size_t sentEpgEvents{0};
    std::size_t reportedEpgEvents{0};
    std::chrono::microseconds sendDuration{0};
    std::chrono::microseconds lastSendDuration{0};
    std::chrono::seconds backoff{0};
    constexpr std::chrono::seconds maxBackoff{60};

    while (true) {
        if (backoff.count() > 0) {
            std::unique_lock lock(epgQueueMutex);
            epgQueueCv.wait_for(lock, backoff, [this] { return !epgWorkerRunning; });
            if (!epgWorkerRunning) {
                break;
            }
        }

        std::deque<PendingEpg> batch;
        std::size_t queueSize{0};
        {
            std::unique_lock lock(epgQueueMutex);
            epgQueueCv.wait_for(lock, std::chrono::seconds(1), [this] {
                return !epgQueue.empty() || !dropQueue.empty() || !epgWorkerRunning;
            });
            if (!epgWorkerRunning) {
                break;
            }
            auto n = std::min(epgQueue.size(), EpgBatchSize);
            for (std::size_t i = 0; i < n; ++i) {
                auto node = epgPending.extract(epgQueue[i]);
                if (!node.empty()) {
                    batch.push_back(std::move(node.mapped()));
                }
            }
            epgQueue.erase(epgQueue.begin(), epgQueue.begin() + n);
            queueSize = epgQueue.size();
        }
        // HTTP ohne Sperre, damit HandleEvent nicht blockiert wird
        // Events pro Kanal zu einem Batch-Request bündeln, der Endpunkt nimmt eine JSON-Liste entgegen
        std::map<std::string, std::vector<const PendingEpg*>> perChannel;
        for (const auto& pending : batch) {
            if (pending.json.size() < 2) {
                // Serialisierung fehlgeschlagen oder leer, nichts zu senden
                continue;
            }
            perChannel[pending.channelId].push_back(&pending);
        }

        bool sendFailed = false;
        for (auto channelIt = perChannel.begin(); channelIt != perChannel.end(); ++channelIt) {
            const auto& [channelId, items] = *channelIt;
            // Serialisierte Listen "[...]" ohne äußere Klammern aneinanderhängen
            std::string body = "[";
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (i > 0) {
                    body += ',';
                }
                body.append(items[i]->json, 1, items[i]->json.size() - 2);
            }
            body += ']';

            auto start = std::chrono::steady_clock::now();
            bool ok = AddEpgData(channelId.c_str(), body);
            lastSendDuration = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
            sendDuration += lastSendDuration;
            sentEpgEvents += items.size();

            if (ok) {
                backoff = std::chrono::seconds{0};
                std::scoped_lock lock(epgQueueMutex);
                for (const auto* item : items) {
                    epgSent[item->key] = SentEpg{item->hash, item->endTime};
                }
            } else {
                backoff = backoff.count() == 0 ? std::chrono::seconds{1} : std::min(backoff * 2, maxBackoff);
                std::scoped_lock lock(epgQueueMutex);
                std::deque<std::string> requeue;
                for (auto it = channelIt; it != perChannel.end(); ++it) {
                    for (const auto* item : it->second) {
                        // Ist inzwischen eine neuere Version eingereiht, steht deren Key bereits in der Queue
                        if (epgPending.try_emplace(item->key, *item).second) {
                            requeue.push_back(item->key);
                        }
                    }
                }
                epgQueue.insert(epgQueue.begin(), requeue.begin(), requeue.end());
                sendFailed = true;
                break;
            }
        }

        // DropOutdated erst nach den EPG-Daten senden, damit die Reihenfolge ungefaehr erhalten bleibt
        if (!sendFailed) {
            std::vector<PendingDrop> drops;
            {
                std::scoped_lock lock(epgQueueMutex);
                drops.reserve(dropQueue.size());
                for (const auto& key : dropQueue) {
                    auto node = dropPending.extract(key);
                    if (!node.empty()) {
                        drops.push_back(std::move(node.mapped()));
                    }
                }
                dropQueue.clear();
            }

            for (std::size_t i = 0; i < drops.size(); ++i) {
                if (!epgWorkerRunning) {
                    break;
                }
                if (!SendDropOutdated(drops[i])) {
                    backoff = backoff.count() == 0 ? std::chrono::seconds{1} : std::min(backoff * 2, maxBackoff);
                    std::scoped_lock lock(epgQueueMutex);
                    std::deque<std::string> requeue;
                    for (std::size_t j = i; j < drops.size(); ++j) {
                        if (dropPending.try_emplace(drops[j].key, drops[j]).second) {
                            requeue.push_back(drops[j].key);
                        }
                    }
                    dropQueue.insert(dropQueue.begin(), requeue.begin(), requeue.end());
                    break;
                }
            }
        }

        {
            // abgelaufene Events aus epgSent entfernen, sonst wächst die Map unbegrenzt
            auto now = time(nullptr);
            std::scoped_lock lock(epgQueueMutex);
            std::erase_if(epgSent, [now](const auto& entry) { return entry.second.endTime < now; });
        }

        if (sentEpgEvents - reportedEpgEvents >= reportInterval) {
            isyslog("[extepg] EPG worker: queue size %zu, sent %zu events, last send %.2f ms, avg send %.2f ms",
                    queueSize, sentEpgEvents, lastSendDuration.count() / 1000.0,
                    static_cast<double>(sendDuration.count()) / 1000.0 / static_cast<double>(sentEpgEvents));
            reportedEpgEvents = sentEpgEvents;
        }
    }
}
