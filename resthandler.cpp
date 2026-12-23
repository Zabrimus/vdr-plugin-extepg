#include <algorithm>
#include <limits>
#include <string_view>
#include <format>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <atomic>
#include <deque>
#include <thread>
#include <condition_variable>
#include <zlib.h>
#include "resthandler.h"
#include "macaddress.h"

#include "epgreader.h"
#include "extepghandler.h"
#include "switchtimer.h"

std::shared_mutex allEpgDataMutex;
std::map<std::string, ShortEpgData> allEpgData;

// Entpackt einen gzip-Body (Content-Encoding: gzip). Liefert nullopt bei kaputten Daten oder wenn das Ergebnis
// größer als maxSize würde.
static std::optional<std::string> Gunzip(std::string_view compressed, std::size_t maxSize) {
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 16) != Z_OK) { // 15 + 16: nur gzip-Format
        return std::nullopt;
    }

    std::string out;
    // gzip speichert die unkomprimierte Größe (mod 2^32) in den letzten 4 Bytes; nur als Startgröße benutzt und auf
    // das bei deflate mögliche Verhältnis (~1:1032) begrenzt, damit kaputte Daten keinen riesigen Puffer anlegen.
    std::size_t expected = compressed.size() * 4;
    if (compressed.size() >= 4) {
        const auto* tail = reinterpret_cast<const unsigned char*>(compressed.data() + compressed.size() - 4);
        const std::size_t isize = std::size_t{tail[0]} | (std::size_t{tail[1]} << 8) | (std::size_t{tail[2]} << 16)
                                  | (std::size_t{tail[3]} << 24);
        if (isize > 0 && isize <= compressed.size() * 1032) {
            expected = isize;
        }
    }
    out.resize(std::min(expected + 1, maxSize));

    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
    zs.avail_in = static_cast<uInt>(compressed.size());

    int ret = Z_OK;
    std::size_t written = 0;
    while (ret != Z_STREAM_END) {
        if (written == out.size()) {
            if (out.size() >= maxSize) {
                inflateEnd(&zs);
                esyslog("[extepg] gzip body exceeds %zu bytes", maxSize);
                return std::nullopt;
            }
            out.resize(std::min(out.size() * 2, maxSize));
        }
        zs.next_out = reinterpret_cast<Bytef*>(out.data() + written);
        zs.avail_out = static_cast<uInt>(std::min<std::size_t>(out.size() - written, std::numeric_limits<uInt>::max()));
        const auto before = zs.avail_out;

        ret = inflate(&zs, Z_NO_FLUSH);
        written += before - zs.avail_out;

        if (ret != Z_OK && ret != Z_STREAM_END) {
            esyslog("[extepg] invalid gzip body: %s", zs.msg ? zs.msg : "unknown error");
            inflateEnd(&zs);
            return std::nullopt;
        }
        if (ret == Z_OK && zs.avail_in == 0 && zs.avail_out != 0) {
            esyslog("[extepg] truncated gzip body");
            inflateEnd(&zs);
            return std::nullopt;
        }
    }

    inflateEnd(&zs);
    out.resize(written);
    return out;
}

static bool ShouldLog(const std::string& key, std::size_t& suppressed) {
    struct ErrorState {
        std::chrono::steady_clock::time_point last{};
        std::size_t suppressed{0};
    };
    static std::mutex stateMutex;
    static std::map<std::string, ErrorState> states;
    constexpr auto interval = std::chrono::minutes(30);

    std::scoped_lock lock(stateMutex);
    auto now = std::chrono::steady_clock::now();
    auto& state = states[key];
    if (state.last == std::chrono::steady_clock::time_point{} || now - state.last >= interval) {
        suppressed = state.suppressed;
        state.last = now;
        state.suppressed = 0;
        return true;
    }

    ++state.suppressed;
    return false;
}

void LogNetworkError(const char* endpoint) {
    std::size_t suppressed = 0;
    if (!ShouldLog(std::string("net:") + endpoint, suppressed)) {
        return;
    }

    if (suppressed > 0) {
        esyslog("[extepg] Network error: %s (%zu further messages suppressed)", endpoint, suppressed);
    } else {
        esyslog("[extepg] Network error: %s", endpoint);
    }
}

static void LogServerError(const char* endpoint, int status) {
    std::size_t suppressed = 0;
    if (!ShouldLog(std::format("http:{}:{}", endpoint, status), suppressed)) {
        return;
    }

    if (suppressed > 0) {
        esyslog("[extepg] Server Error: %d: %s (%zu further messages suppressed)", status, endpoint, suppressed);
    } else {
        esyslog("[extepg] Server Error: %d: %s", status, endpoint);
    }
}

static std::string Enc(std::string_view value) {
    return glz::url_encode(value);
}

struct read_opts : glz::opts {
    bool skip_null_members = true;
    bool error_on_unknown_keys = false;
};

void RestHandler::Init(const std::string& url, const std::string& host, const std::string& port, bool sendEpg,
                       const std::string& pluginVersion, const std::string& mac, bool switchTimers) {
    this->url = url;
    this->switchTimers = switchTimers;
    this->host = host;
    this->port = port;
    this->pluginVersion = pluginVersion;
    this->configuredMac = mac;
    client.max_response_body_size(MaxBodySize);
    server.max_request_body_size(MaxBodySize);

    server.get("/trigger", [](const glz::request& req, glz::response& res) {
                   // Access parsed query parameters
                   std::string name;

                   if (auto it = req.query.find("name"); it != req.query.end()) {
                       name = it->second; // URL-decoded automatically
                   }

                   if (name == "epgcache") {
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

                   if (name == "switchtimers") {
                       // nur mit --switch; der Thread holt die Liste dann sofort ab statt beim nächsten Intervall
                       if (!getInstance().switchTimers) {
                           res.status(404).body("Switch timers not enabled (option -s)");
                           return;
                       }
                       SwitchTimerThread::getInstance().FetchNow();
                       res.status(200);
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
            // Der Server schickt gzip, weil SendCollectedEpg Accept-Encoding: gzip mitsendet.
            std::optional<std::string> unzipped;
            if (req.headers.contains_token("Content-Encoding", "gzip")) {
                unzipped = Gunzip(req.body, MaxBodySize);
                if (!unzipped) {
                    res.status(400).body("Invalid gzip body");
                    return;
                }
            }
            const std::string& body = unzipped ? *unzipped : req.body;

            EpgUpdateLists list;

            if (auto ec = glz::read<read_opts{}>(list, body)) {
                esyslog("[extepg] glaze error in trigger epg update: %s\n", glz::format_error(ec, body).c_str());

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

    const auto portNumber = static_cast<uint16_t>(std::atoi(this->port.c_str()));
    server.bind(portNumber);

    asio::error_code bindEc;
    server.port(bindEc);
    if (bindEc) {
        esyslog("[extepg] unable to bind local HTTP server to port %u (port in use or no permission). "
                "/trigger and /triggerpost are not available, EPG updates from the server will not be received",
                static_cast<unsigned>(portNumber));
    } else {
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

    StopCacheReloader();

    server.stop();
}

void RestHandler::StartCacheReloader() {
    cacheStopping = false;
    cacheClient = std::make_unique<glz::http_client>();
    cacheClient->max_response_body_size(MaxBodySize);
    cacheReloadThread = std::thread([this] { CacheReloadLoop(); });
}

void RestHandler::StopCacheReloader() {
    {
        std::scoped_lock lock(cacheReloadMutex);
        cacheStopping = true;
    }
    cacheReloadCv.notify_all();

    if (cacheReloadThread.joinable()) {
        cacheReloadThread.join();
    }

    cacheClient.reset();
}

std::optional<bool> RestHandler::ReloadEpgCache(std::chrono::milliseconds maxWait) {
    std::unique_lock lock(cacheReloadMutex);
    if (cacheStopping) {
        return std::nullopt;
    }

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

        const auto target = cacheRequestedGen;
        lock.unlock();

        auto data = FetchEpgCacheAbortable();
        if (data && !data->empty()) {
            {
                std::scoped_lock dataLock(allEpgDataMutex);
                allEpgData.swap(*data);
            }
            data->clear(); // alter Stand, Speicher freigeben

            // Nur dieser Thread ersetzt allEpgData, der neue Stand bleibt also bis zum Ende des Aufrufs gültig.
            // Ohne allEpgDataMutex aufrufen, siehe ApplyEpgCache.
            if (const int updated = ApplyEpgCache(allEpgData); updated > 0) {
                dsyslog("[extepg] EPG cache applied to %d existing events", updated);
            }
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
        {"Accept-Encoding", "gzip"},
    };

    auto future = cacheClient->get_async(url + "/extepg/getepgcache", headers);

    const auto deadline = std::chrono::steady_clock::now() + CacheFetchTimeout;
    while (future.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
        if (cacheStopping) {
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
        LogServerError("/extepg/getepgcache", response->status_code);
        return std::nullopt;
    }

    // Der Server liefert gzip, wenn er darum gebeten wird (Accept-Encoding); ältere Server liefern unkomprimiert.
    std::optional<std::string> unzipped;
    if (response->response_headers.contains_token("Content-Encoding", "gzip")) {
        unzipped = Gunzip(response->response_body, MaxBodySize);
        if (!unzipped) {
            return std::nullopt;
        }
    }
    const std::string& body = unzipped ? *unzipped : response->response_body;

    std::map<std::string, ShortEpgData> data{};
    if (auto ec = glz::read<read_opts{}>(data, body.c_str())) {
        esyslog("[extepg] Invalid Json: %s\n", glz::format_error(ec, body.c_str()).c_str());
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
        LogServerError("/extepg/insertvdrepg", response->status_code);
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
        LogServerError("/extepg/insertvdrchannel", response->status_code);
        return false;
    }

    return true;
}

void RestHandler::SendCollectedEpg(const std::map<std::string, std::vector<unsigned int>>& events,
                                   const XmltvTimes& xmltvTimes) {
    std::string buffer{};
    if (auto ec = glz::write<write_opts{}>(events, buffer)) {
        esyslog("[extepg] glaze error in SendCollectedEpg: %s\n", glz::format_error(ec).c_str());
        return;
    }

    // Zeiten als weiterer Schlüssel neben den Kanälen: {"<Kanal>": [...], ..., "xmltv_times": {...}}. Ältere Server
    // behandeln ihn wie einen Kanal ohne Event-IDs und ignorieren ihn damit.
    if (!xmltvTimes.empty()) {
        std::string times{};
        if (auto ec = glz::write<write_opts{}>(xmltvTimes, times)) {
            esyslog("[extepg] glaze error in SendCollectedEpg: %s\n", glz::format_error(ec).c_str());
            return;
        }
        buffer.pop_back(); // schließende Klammer
        if (!events.empty()) {
            buffer.push_back(',');
        }
        buffer.append("\"xmltv_times\":").append(times).push_back('}');
    }

    // Accept-Encoding: gzip sagt dem Server, dass er die Antwort (triggerpost epgupdate) komprimiert schicken darf
    const glz::http_headers headers = {
        {"Accept-Encoding", "gzip"},
    };

    auto cmdUrl = std::format("{}/extepg/collectedepg?vdr={}", url, Enc(Setup.SVDRPHostName));
    auto response = client.post(cmdUrl, buffer, headers);

    if (!response) {
        LogNetworkError("/extepg/collectedepg");
        return;
    }

    if (response->status_code >= 400) {
        LogServerError("/extepg/collectedepg", response->status_code);
    }
}

void RestHandler::DropOutdated(const char* ChannelId, time_t SegmentStart, time_t SegmentEnd, uchar TableId, uchar Version) {
    auto key = std::format("{}.{}.{}", ChannelId, SegmentStart, TableId);
    {
        std::scoped_lock lock(epgQueueMutex);
        if (auto pending = dropPending.find(key); pending != dropPending.end()) {
            pending->second.segmentEnd = SegmentEnd;
            pending->second.version = Version;
            // auf die Events warten, die seit dem ersten Auftrag für dieses Segment eingereiht wurden
            pending->second.seq = ++nextQueueSeq;
            return;
        }
        if (dropQueue.size() >= MaxDropQueueSize) {
            dropPending.erase(dropQueue.front());
            dropQueue.pop_front();
        }
        dropPending.emplace(key, PendingDrop{key, ChannelId, SegmentStart, SegmentEnd, TableId, Version, ++nextQueueSeq});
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
        LogServerError("/extepg/dropoutdated", response->status_code);
    }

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
        LogServerError("/extepg/timerupdate", response->status_code);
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
        LogServerError("/extepg/gettimerupdates", response->status_code);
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
        LogServerError("/extepg/marktimerupdate", response->status_code);
    }
}

void RestHandler::UpdateMargins(char* vdr, int margin_start, int margin_stop) {
    static std::mutex marginMutex;
    static int savedStart = -1;
    static int savedStop = -1;
    static std::chrono::steady_clock::time_point savedAt{};

    {
        std::scoped_lock lock(marginMutex);
        if (savedStart == margin_start && savedStop == margin_stop
            && std::chrono::steady_clock::now() - savedAt < FullResendInterval) {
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
        LogServerError("/extepg/updatemargins", response->status_code);
        return;
    }

    std::scoped_lock lock(marginMutex);
    savedStart = margin_start;
    savedStop = margin_stop;
    savedAt = std::chrono::steady_clock::now();
}

static std::string GetLocalTimezoneName() {
    constexpr std::string_view zoneinfo = "zoneinfo/";

    std::error_code ec;
    auto target = std::filesystem::canonical("/etc/localtime", ec);
    if (!ec) {
        auto path = target.generic_string();
        if (auto pos = path.rfind(zoneinfo); pos != std::string::npos) {
            auto name = path.substr(pos + zoneinfo.size());

            for (std::string_view prefix : {"posix/", "right/"}) {
                if (name.starts_with(prefix)) {
                    name.erase(0, prefix.size());
                    break;
                }
            }

            if (!name.empty()) {
                return name;
            }
        }
    }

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

std::string RestHandler::MacAddress() {
    if (!configuredMac.empty()) {
        return configuredMac;
    }
    std::lock_guard lock(macMutex);
    if (detectedMac.empty()) {
        detectedMac = DetectMacAddress(url);
        if (!detectedMac.empty()) {
            isyslog("[extepg] MAC address for Wake-on-LAN: %s", detectedMac.c_str());
        }
    }
    return detectedMac;
}

std::string RestHandler::WakeOnLanState(const std::string& mac) {
    const auto state = DetectWakeOnLan(mac);
    std::lock_guard lock(macMutex);
    if (state != lastWolState) {
        if (state == "off") {
            isyslog("[extepg] Wake-on-LAN is disabled on the network card with MAC %s (ethtool -s <if> wol g)",
                    mac.c_str());
        } else if (state == "unsupported") {
            isyslog("[extepg] the network card with MAC %s does not support Wake-on-LAN by magic packet", mac.c_str());
        } else if (state == "on") {
            isyslog("[extepg] Wake-on-LAN is enabled on the network card with MAC %s", mac.c_str());
        }
        lastWolState = state;
    }
    return state;
}

std::optional<std::vector<SwitchTimerData>> RestHandler::GetSwitchTimers(const char* vdr) {
    auto cmdUrl = std::format("{}/extepg/getswitchtimers?vdr={}", url, Enc(vdr));
    auto response = client.get(cmdUrl);

    if (!response) {
        LogNetworkError("/extepg/getswitchtimers");
        return std::nullopt;
    }

    if (response->status_code >= 400) {
        LogServerError("/extepg/getswitchtimers", response->status_code);
        return std::nullopt;
    }

    std::vector<SwitchTimerData> data{};
    if (response->response_body.empty()) {
        return data;
    }

    if (auto ec = glz::read<read_opts{}>(data, response->response_body.c_str())) {
        esyslog("[extepg] glaze error in GetSwitchTimers: %s\n",
                glz::format_error(ec, response->response_body.c_str()).c_str());
        return std::nullopt;
    }

    return data;
}

bool RestHandler::MarkSwitchTimer(const char* vdr, int id, const std::string& status) {
    auto cmdUrl = std::format("{}/extepg/markswitchtimer?vdr={}&id={}&status={}", url, Enc(vdr), id, Enc(status));
    auto response = client.get(cmdUrl);

    if (!response) {
        LogNetworkError("/extepg/markswitchtimer");
        return false;
    }

    if (response->status_code >= 400) {
        LogServerError("/extepg/markswitchtimer", response->status_code);
        // 400: der Server kennt den Aufruf oder den Wert nicht, ein erneuter Versuch hilft nicht
        return response->status_code == 400;
    }

    return true;
}

bool RestHandler::SendHello() {
    const glz::http_headers headers = {
        {"Content-Type", "text/plain"},
    };

    if (strlen(Setup.SVDRPHostName) == 0) {
        std::size_t suppressed = 0;
        if (ShouldLog("hello:nohostname", suppressed)) {
            esyslog("[extepg] SVDRPHostName is not configured. Not all functionality of extepg is available");
        }
        return false;
    }

    // get local timezone
    const auto localTimezone = GetLocalTimezoneName();

    // version, mac, wol, switch: ältere Server ignorieren die unbekannten Parameter. mac fehlt, wenn sie nicht
    // ermittelt werden kann, wol, wenn sich der Wake-on-LAN-Zustand ihrer Karte nicht ermitteln lässt. wol wird bei
    // jedem hello neu gelesen, weil er sich ändern kann (ethtool, Neustart des Treibers). switch=1 nur mit Option -s.
    const auto mac = MacAddress();
    const auto wol = WakeOnLanState(mac);
    auto cmdUrl = std::format("{}/extepg/hello?machineName={}&host={}&port={}&tz={}&version={}{}{}{}",
                              url, Enc(Setup.SVDRPHostName), Enc(host), Enc(port), Enc(localTimezone),
                              Enc(pluginVersion), mac.empty() ? std::string() : "&mac=" + Enc(mac),
                              wol.empty() ? std::string() : "&wol=" + Enc(wol),
                              switchTimers ? "&switch=1" : "");

    auto response = client.get(cmdUrl, headers);

    if (!response) {
        LogNetworkError("/extepg/hello");
        return false;
    }

    if (response->status_code == 400) {
        std::size_t suppressed = 0;
        if (ShouldLog("hello:400", suppressed)) {
            esyslog("[extepg] server rejected hello (HTTP 400). Check the parameters: machineName='%s', "
                    "localServerHost='%s' (only A-Z, a-z, 0-9, '.' and '-'), localServerPort='%s', timezone='%s'",
                    Setup.SVDRPHostName, host.c_str(), port.c_str(), localTimezone.c_str());
        }
        return false;
    }

    if (response->status_code >= 400) {
        LogServerError("/extepg/hello", response->status_code);
        return false;
    }

    helloSucceeded = true;
    return true;
}

// Steuerzeichen (0x00-0x1F) durch Leerzeichen ersetzen. Mit keepLineBreaks bleiben Zeilenumbruch und Tab erhalten.
static void ReplaceControlCharacters(std::string& text, bool keepLineBreaks) {
    for (auto& c : text) {
        if (static_cast<unsigned char>(c) < 0x20 && !(keepLineBreaks && (c == '\n' || c == '\t'))) {
            c = ' ';
        }
    }
}

EpgData RestHandler::createEpgData(const cEvent* event) {
    EpgData data;

    data.event_id = event->EventID();
    data.start_time = event->StartTime();
    data.duration = event->Duration();
    data.table_id = event->TableID();
    data.version = event->Version();
    data.title = event->Title() ? event->Title() : "";
    ReplaceControlCharacters(data.title, false);
    data.short_text = event->ShortText() ? event->ShortText() : "";
    ReplaceControlCharacters(data.short_text, false);

    if (event->Description()) {
        data.description = event->Description();
        ReplaceControlCharacters(data.description, true);
    }

    data.parental_rating = event->ParentalRating();
    data.vps = event->Vps();

    if (event->Aux()) {
        data.aux = event->Aux();
        ReplaceControlCharacters(data.aux, true);
    }

    return data;
}

std::string RestHandler::serializeEpgData(const EpgData& data) {
    std::vector<EpgData> epgData{data};
    return serializeEpgData(epgData);
}

std::string RestHandler::serializeEpgData(const std::vector<EpgData>& data) {
    std::string bufferEpg{};

    if (auto ec = glz::write<write_opts{}>(data, bufferEpg)) {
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
            pending->second.json = std::move(json);
            pending->second.hash = hash;
            pending->second.endTime = endTime;
            return;
        }
        if (auto sent = epgSent.find(key); sent != epgSent.end() && sent->second.hash == hash) {
            return;
        }
        if (epgQueue.size() >= MaxEpgQueueSize) {
            epgPending.erase(epgQueue.front());
            epgQueue.pop_front();
            if (++droppedEpgEvents % 1000 == 1) {
                esyslog("[extepg] EPG queue full, dropped %zu events so far", droppedEpgEvents);
            }
        }
        epgPending.emplace(key, PendingEpg{key, std::move(channelId), std::move(json), hash, endTime, ++nextQueueSeq});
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

        if (!sendFailed) {
            std::vector<PendingDrop> drops;
            {
                std::scoped_lock lock(epgQueueMutex);
                // Nur Aufträge senden, vor denen kein Event mehr wartet (siehe PendingDrop::seq). Die übrigen
                // bleiben in der Queue, bis ihre Events in einem der nächsten Durchläufe gesendet sind.
                auto oldestWaiting = std::numeric_limits<std::uint64_t>::max();
                for (const auto& key : epgQueue) {
                    if (auto pending = epgPending.find(key); pending != epgPending.end()) {
                        oldestWaiting = std::min(oldestWaiting, pending->second.seq);
                    }
                }
                drops.reserve(dropQueue.size());
                std::deque<std::string> waiting;
                for (auto& key : dropQueue) {
                    auto pending = dropPending.find(key);
                    if (pending == dropPending.end()) {
                        continue;
                    }
                    if (pending->second.seq < oldestWaiting) {
                        drops.push_back(std::move(dropPending.extract(pending).mapped()));
                    } else {
                        waiting.push_back(std::move(key));
                    }
                }
                dropQueue = std::move(waiting);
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
