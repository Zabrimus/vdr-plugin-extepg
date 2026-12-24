#pragma once

#include <string>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <atomic>
#include <array>
#include <map>
#include <vector>
#include <unordered_map>
#include <functional>
#include <memory>
#include <optional>
#include "glaze/net/http_client.hpp"
#include "glaze/net/http_server.hpp"
#include "vdr/tools.h"
#include "vdr/epg.h"

// JSON-Ausgabe: Steuerzeichen ohne eigene Escape-Sequenz als \u00XX schreiben. Ohne diese Option
// schreibt glaze sie als zwei NUL-Bytes, das ergibt ungültiges JSON und der Server lehnt es ab.
struct write_opts : glz::opts {
    bool escape_control_characters = true;
};

// wartender Umschalttimer vom Server (getswitchtimers), start_time/stop_time wie die Sendung jetzt im EPG steht
// (stop_time 0 bei einem Server, der sie nicht liefert); immediate: für eine laufende Sendung angelegt, ohne Frage
// umschalten
struct SwitchTimerData {
    int id{};
    std::string channel_id;
    int64_t start_time{};
    int64_t stop_time{};
    std::string title;
    bool immediate{};
};

typedef struct TimerUpdateData {
    std::string f1;
    std::string f2;
    int f3;
} TimerUpdateData;

struct ShortEpgData {
    std::string title;
    std::string short_text;
    std::string description;
};

struct EpgData {
    std::string title;
    std::string short_text;
    std::string description;

    u_int32_t event_id = 0;
    u_int32_t xmltv_event_id = 0;
    time_t start_time{};
    int duration{};
    uchar table_id{};
    uchar version{};
    int parental_rating{};
    time_t vps{};
    std::string aux;
};

typedef struct Epg_Data {
    std::string title;
    std::string short_text;
    std::string description;
    unsigned int start_time;
    int duration;
    std::string aux;
    int parental_rating;

    unsigned int event_id;
    unsigned int xmltv_event_id;
} Epg_Data;

typedef struct Epg_Both {
    unsigned int vdr_event_id;
    unsigned int xmltv_event_id;
} Epg_Both;

// Start und Dauer der vom Plugin angelegten XMLTV-Sendungen (Event-ID > 0xFFFF) je Kanal: [id, start_time, duration].
// Damit erkennt der Server, ob sich ihre Zeiten seitdem geändert haben, und schickt sie in Liste 1 erneut.
using XmltvTimes = std::map<std::string, std::vector<std::array<int64_t, 3>>>;

typedef struct EpgUpdateLists {
    std::map<std::string, std::vector<Epg_Data>> epg_new_xmltv; // Liste 1
    std::map<std::string, std::vector<unsigned int>> epg_unknown_xmltv; // Liste 2
    std::map<std::string, std::vector<Epg_Both>> epg_xmltv_vdr; // Liste 3
    std::map<std::string, std::vector<Epg_Data>> epg_new_vdr; // Liste 4
} EpgUpdateLists;

// all database epg data (Key: channelId + '.' + eventId, Value: EpgData)
extern std::shared_mutex allEpgDataMutex;
extern std::map<std::string, ShortEpgData> allEpgData;

class RestHandler {
private:
    RestHandler() = default;

public:
    RestHandler(const RestHandler&) = delete;
    RestHandler& operator=(const RestHandler&) = delete;

    static RestHandler& getInstance() {
        static RestHandler instance;
        return instance;
    }

private:
    asio::io_context io_ctx = asio::io_context();
    glz::http_client client{io_ctx.get_executor()};
    glz::http_server<false> server;
    glz::opts options{.skip_null_members = true};

    std::string url;
    std::string host;
    std::string port;
    // Version des Plugins, wird bei hello mitgeschickt und in der GUI des Servers angezeigt
    std::string pluginVersion;
    // MAC-Adresse für Wake-on-LAN, wird bei hello mitgeschickt. configuredMac: --mac, sonst einmal erfolgreich
    // ermittelt (detectedMac); solange das nicht gelingt (Netz beim Start noch nicht bereit), bei jedem hello erneut
    std::string configuredMac;
    std::string detectedMac;
    std::mutex macMutex;
    std::string MacAddress();
    // Wake-on-LAN-Zustand der Karte mit dieser MAC für hello ("on", "off", "unsupported", leer = unbekannt);
    // eine Änderung wird einmal geloggt
    std::string lastWolState;
    std::string WakeOnLanState(const std::string& mac);
    // Option -s: das Plugin führt Umschalttimer aus, wird mit hello gemeldet
    bool switchTimers = false;

public:
    void Init(const std::string& url, const std::string& host, const std::string& port, bool sendEpg,
              const std::string& pluginVersion, const std::string& mac, bool switchTimers);
    void Stop();

    // client
    bool AddEpgData(const char* channelId, const std::string& data);
    bool AddVdrChannel(const std::string& string);

    void SendCollectedEpg(const std::map<std::string, std::vector<unsigned int>>& events, const XmltvTimes& xmltvTimes);

    void DropOutdated(const char* ChannelId, time_t SegmentStart, time_t SegmentEnd, uchar TableId, uchar Version);
    void HandleEvent(const cEvent* event);

    bool TimerUpdate(const std::string& timerUpdate);
    std::vector<TimerUpdateData> ReadTimerUpdates(char* str, char type);
    void FinishTimerUpdates(const std::string& vdr, const std::string& timerUpdate, const std::string& mod);
    void UpdateMargins(char* vdr, int margin_start, int margin_stop);

    // Umschalttimer: wartende des VDR holen (nullopt bei einem Fehler) und das Ergebnis melden ("S", "D", "F")
    std::optional<std::vector<SwitchTimerData>> GetSwitchTimers(const char* vdr);
    bool MarkSwitchTimer(const char* vdr, int id, const std::string& status);

    bool SendHello();

    static constexpr std::chrono::minutes FullResendInterval{10};

    bool HelloSucceeded() const { return helloSucceeded; }

    std::optional<bool> ReloadEpgCache(std::chrono::milliseconds maxWait);

private:
    static EpgData createEpgData(const cEvent* event);
    std::string serializeEpgData(const EpgData& data);
    std::string serializeEpgData(const std::vector<EpgData>& data);

    void StartEpgWorker();
    void StopEpgWorker();
    void EpgWorkerLoop();

    static constexpr std::size_t MaxEpgQueueSize = 10000;
    static constexpr std::size_t EpgBatchSize = 2000;
    static constexpr std::size_t MaxDropQueueSize = 2000;

    struct PendingEpg {
        std::string key;
        std::string channelId;
        std::string json;
        std::size_t hash{0};
        time_t endTime{0};
        std::uint64_t seq{0}; // Reihenfolge beim Einreihen, siehe PendingDrop::seq
    };

    struct PendingDrop {
        std::string key;
        std::string channelId;
        time_t segmentStart{0};
        time_t segmentEnd{0};
        uchar tableId{0};
        uchar version{0};
        // Ein DropOutdated darf erst gesendet werden, wenn alle vorher eingereihten Events gesendet sind
        // (VDR meldet zuerst die Events eines Segments und danach DropOutdated). Sonst löscht der Server die
        // Zeilen der alten Version, und die noch wartenden Events werden danach neu eingefügt statt geändert.
        std::uint64_t seq{0};
    };

    bool SendDropOutdated(const PendingDrop& drop);

    struct SentEpg {
        std::size_t hash{0};
        time_t endTime{0};
    };

    std::deque<std::string> epgQueue; // keys (channelId.eventId) in insertion order
    std::unordered_map<std::string, PendingEpg> epgPending; // key -> pending event
    std::deque<std::string> dropQueue; // keys (channelId.segmentStart.tableId) in insertion order
    std::unordered_map<std::string, PendingDrop> dropPending; // key -> latest drop request
    std::unordered_map<std::string, SentEpg> epgSent; // key -> hash and end time of last successfully sent JSON
    std::uint64_t nextQueueSeq{0}; // gemeinsamer Zähler für PendingEpg::seq und PendingDrop::seq
    std::mutex epgQueueMutex;
    std::condition_variable epgQueueCv;
    std::thread epgWorker;
    std::atomic<bool> epgWorkerRunning{false};
    std::atomic<bool> helloSucceeded{false};

    void StartCacheReloader();
    void StopCacheReloader();
    void CacheReloadLoop();
    std::optional<std::map<std::string, ShortEpgData>> FetchEpgCacheAbortable();
    static std::optional<std::map<std::string, ShortEpgData>> ParseEpgCacheResponse(
        const std::expected<glz::response, std::error_code>& response);

    static constexpr std::chrono::seconds CacheFetchTimeout{120};
    // Höchstgröße einer Antwort des Servers und einer Anfrage an den lokalen HTTP-Server. glaze erlaubt sonst nur
    // 100 MB; der EPG-Cache (getepgcache) und die EPG-Nachlieferung (triggerpost epgupdate) haben bei vielen Kanälen
    // schon rund 80 MB.
    static constexpr std::size_t MaxBodySize = 512 * 1024 * 1024;

    std::unique_ptr<glz::http_client> cacheClient;
    std::thread cacheReloadThread;
    std::mutex cacheReloadMutex;
    std::condition_variable cacheReloadCv;
    std::uint64_t cacheRequestedGen{0}; // letzte angeforderte Generation
    std::uint64_t cacheCompletedGen{0}; // Generation, die der zuletzt beendete Abruf abdeckt
    bool cacheLastOk{false}; // Ergebnis des zuletzt beendeten Abrufs
    std::atomic<bool> cacheStopping{false};
    std::size_t droppedEpgEvents{0};
};
