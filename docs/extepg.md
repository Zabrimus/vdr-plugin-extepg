### Dokumentation: VDR-Plugin `extepg`

`extepg` ist ein VDR-Plugin. Es überträgt Kanäle, EPG-Daten und Timer von VDR per HTTP an einen Server und nimmt Befehle vom Server entgegen, zum Beispiel zum Neuladen des EPG-Caches.

### Architektur

- `cPluginExtEpg` (`extepg.cpp`): Einstiegspunkt. Verarbeitet die Optionen und startet bzw. stoppt die Dienste.
- `RestHandler` (`resthandler.cpp`, `resthandler.h`): Singleton mit HTTP-Client zum Server, lokalem HTTP-Server und EPG-Warteschlange.
- `ChannelWriterThread`, `TimerWriterThread`, `EpgReaderThread`: Hintergrund-Threads für Kanäle, Timer und EPG-Listen.
- `ExtEpgHandler` (`extepghandler.cpp`): Reicht VDR-EPG-Events an `RestHandler::HandleEvent` weiter.
- `allEpgData`: globale EPG-Kurzdaten, geschützt durch `allEpgDataMutex`.

### Kommandozeilenoptionen

| Option | Bedeutung |
|---|---|
| `-u`, `--serverUrl=<url>` | Basis-URL des Servers, z. B. `http://server:8080` |
| `-h`, `--localServerHost=<host>` | Host, unter dem VDR für den Server erreichbar ist |
| `-p`, `--localServerPort=<port>` | Port des lokalen HTTP-Servers des Plugins |
| `-c`, `--channel` | Sendet die Kanalliste an den Server. Ohne Option wird sie nicht gesendet und der Thread nicht gestartet |
| `-e`, `--epg` | Sendet das VDR-EPG an den Server. Ohne Option wird es nicht gesendet und die EPG-Threads nicht gestartet |
| `-t`, `--timer` | Sendet die Timer dieses VDR an den Server. Ohne Option werden sie nicht gesendet und der Timer-Thread nicht gestartet |

Beispiel:

```
vdr -P "extepg --serverUrl=http://192.168.1.10:8080 --localServerHost=vdr.local --localServerPort=8090 --channel --epg --timer"
```

Der Hostname für VDR kommt aus `Setup.SVDRPHostName`. Ist er nicht gesetzt, meldet das Plugin einen Fehler und überspringt den Hello-Aufruf.

### Lokale Endpunkte (Plugin empfängt)

| Methode | Pfad | Funktion |
|---|---|---|
| GET | `/trigger?name=epgcache` | Lädt den EPG-Cache vom Server neu |
| POST | `/triggerpost?name=epgupdate` | Verarbeitet eine JSON-Liste `EpgUpdateLists` |

Ungültiges JSON wird mit HTTP 400 beantwortet, ein unbekannter `name` mit HTTP 404.

### Ausgehende Endpunkte (Plugin sendet)

- `POST /extepg/insertvdrchannel`: Kanalliste (Textkörper)
- `POST /extepg/insertvdrepg`: EPG-Events, eine JSON-Liste pro Kanal (Header `X-ChannelId`)
- `GET /extepg/getepgcache`: EPG-Cache als JSON-Map
- `POST /extepg/collectedepg?vdr=<host>`: Event-IDs pro Kanal
- `GET /extepg/dropoutdated?channelid=&segmentstart=&segmentend=&tableid=&version=`: entfernt veraltete Segmente
- `POST /extepg/timerupdate`, `GET /extepg/gettimerupdates?vdr=&type=`, `POST /extepg/marktimerupdate` (Header `X-VDR`, `X-MOD`): Timer-Synchronisation
- `GET /extepg/updatemargins?machineName=&marginStart=&marginEnd=`: Aufnahmerand
- `GET /extepg/hello?machineName=&host=&port=&tz=`: Anmeldung beim Start

### EPG-Verarbeitung

- `HandleEvent` serialisiert das Event nur und reiht es ein. Der VDR-Callback wartet nicht auf das Netzwerk.
- Jedes Event wird gehasht. Unveränderte, bereits erfolgreich gesendete Events werden übersprungen (`epgSent`). Abgelaufene Einträge werden entfernt.
- Wartende Events werden aktualisiert, statt doppelt eingereiht zu werden (`epgPending`).
- Die Warteschlange ist auf `MaxEpgQueueSize` begrenzt. Bei Überlauf wird das älteste Event verworfen. Die Meldung dazu erscheint alle 1000 Verwerfungen.
- Der Worker entnimmt bis zu `EpgBatchSize` Events, bündelt sie pro Kanal und sendet sie an `/extepg/insertvdrepg`.
- Nach Erfolg werden die Events als gesendet markiert. Bei Fehlern werden sie zurückgestellt und mit Backoff von 1 s bis 60 s erneut versucht.
- Netzwerkfehler werden pro Endpunkt höchstens alle 5 Minuten gemeldet. Dazwischen wird nur mitgezählt.

### Logmeldungen

Alle Meldungen beginnen mit `[extepg]` und gehen an das Syslog. Wichtig sind:

- `Network error: <endpoint>`: Der Server war nicht erreichbar (gedrosselt).
- `Server Error: <code>: <endpoint>`: Der Server antwortete mit Status 400 oder höher.
- `EPG queue full, dropped N events so far`: Der Worker kommt mit dem Zulauf nicht mit.
- `EPG worker: queue size ..., sent ..., last send ..., avg send ...`: Durchsatz-Statistik, alle 1000 Events.

### Bekannte Einschränkungen

- Keine Request-Timeouts am HTTP-Client. Ein hängender Request kann das Beenden blockieren.
- Die Thread-Sicherheit von `glz::http_client` ist nicht belegt.
- Die Warteschlange liegt nur im Speicher. Nicht gesendete Events gehen beim Beenden oder Neustart verloren.
- Das Batch-Format für `/extepg/insertvdrepg` (JSON-Liste mehrerer Events in einem Request) ist noch nicht gegen den Server geprüft.
- Die Änderungserkennung nutzt `std::hash` über das JSON. Eine Kollision würde ein Event überspringen.
