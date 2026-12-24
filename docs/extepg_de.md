### Dokumentation: VDR-Plugin `extepg`

`extepg` ist ein VDR-Plugin. Es überträgt Kanäle, EPG-Daten und Timer von VDR per HTTP an einen Server und nimmt Befehle vom Server entgegen, zum Beispiel zum Neuladen des EPG-Caches.

### Architektur

- `cPluginExtEpg` (`extepg.cpp`): Einstiegspunkt. Verarbeitet die Optionen und startet bzw. stoppt die Dienste.
- `RestHandler` (`resthandler.cpp`, `resthandler.h`): Singleton mit HTTP-Client zum Server, lokalem HTTP-Server und EPG-Warteschlange.
- `ChannelWriterThread`, `TimerWriterThread`, `EpgReaderThread`: Hintergrund-Threads für Kanäle, Timer und EPG-Listen.
- `SwitchTimerThread` (`switchtimer.cpp`): Umschalttimer (`--switch`). Holt die wartenden Umschalttimer alle 30 Sekunden vom Server, nach `/trigger?name=switchtimers` sofort, fragt 60 Sekunden vor Beginn, bei einer laufenden Sendung sofort, im OSD (`Skins.QueueMessage` mit Wartezeit) und schaltet bei OK mit `cDevice::PrimaryDevice()->SwitchChannel` um. Wurde der Umschalttimer für eine schon laufende Sendung angelegt (`immediate`), schaltet er ohne Frage um. Das Ergebnis meldet er an den Server.
- `ExtEpgHandler` (`extepghandler.cpp`): Reicht VDR-EPG-Events an `RestHandler::HandleEvent` weiter und ergänzt sie aus dem EPG-Cache. `ApplyEpgCache` überträgt den Cache nach jedem Neuladen auch auf die Sendungen, die der VDR schon hat.
- `allEpgData`: globale EPG-Kurzdaten, geschützt durch `allEpgDataMutex`.

### Kommandozeilenoptionen

| Option | Bedeutung |
|---|---|
| `-u`, `--serverUrl=<url>` | Basis-URL des Servers, z. B. `http://server:8080` |
| `-h`, `--localServerHost=<host>` | Host, unter dem VDR für den Server erreichbar ist |
| `-p`, `--localServerPort=<port>` | Port des lokalen HTTP-Servers des Plugins |
| `-m`, `--mac=<mac>` | Optional: MAC-Adresse für Wake-on-LAN durch den Server, z. B. `00:1a:2b:3c:4d:5e`. Ohne Angabe die MAC der Netzwerkkarte, über die der Server erreicht wird |
| `-c`, `--channel` | Sendet die Kanalliste an den Server. Ohne Option wird sie nicht gesendet und der Thread nicht gestartet |
| `-e`, `--epg` | Sendet das VDR-EPG an den Server. Ohne Option wird es nicht gesendet und die EPG-Threads nicht gestartet |
| `-x`, `--xmltv` | Übernimmt die Sendungen, die es nur in XMLTV gibt, vom Server (samt geänderter Zeiten), ohne das VDR-EPG zu senden. Startet nur den `EpgReaderThread` (sendet Event-IDs, keine EPG-Daten). Für Clients ohne `--epg`; `--epg` schließt es ein |
| `-t`, `--timer` | Sendet die Timer dieses VDR an den Server. Ohne Option werden sie nicht gesendet und der Timer-Thread nicht gestartet. Sollte immer zusammen mit `--channel` gesetzt werden |
| `-s`, `--switch` | Führt Umschalttimer aus: fragt 60 Sekunden vor Beginn einer Sendung (bei einer laufenden sofort) im OSD, ob auf ihren Kanal umgeschaltet werden soll (OK schaltet um, während einer Wiedergabe nur ein Hinweis; für eine schon laufende Sendung angelegt: ohne Frage). Meldet mit `hello` `switch=1`, damit der Server Umschalttimer für diesen VDR anbietet |

Die Timer-Liste sollte immer zusammen mit der Kanalliste an den Server gesendet werden: Wer `--timer` setzt, sollte auch `--channel` setzen.

Beispiel:

```
vdr -P "extepg --serverUrl=http://192.168.1.10:8080 --localServerHost=vdr.local --localServerPort=8090 --channel --epg --timer"
```

Der Hostname für VDR kommt aus `Setup.SVDRPHostName`. Ist er nicht gesetzt, meldet das Plugin einen Fehler und überspringt den Hello-Aufruf.
Der Hostname muss für jedes Plugin eindeutig sein, da er für die Kommunikation mit dem Server verwendet wird.

### REST-API des VDR-Plugins `extepg`

Diese Dokumentation beschreibt die HTTP-Schnittstellen in beide Richtungen: Endpunkte, die das Plugin empfängt, und Endpunkte, an die das Plugin sendet. URLs, Methoden, Query-Parameter und Header orientieren sich an `resthandler.cpp`. Feldnamen und Body-Formate in den Beispielen wurden nicht vollständig gegen den Quellcode und die Serverseite geprüft, sie sind als Orientierung gedacht und mit `Offene Punkte` gekennzeichnet.

#### Übersicht

| Richtung | Methode | Pfad | Zweck |
|---|---|---|---|
| Eingehend | GET | `/trigger?name=epgcache` | EPG-Cache neu laden |
| Eingehend | GET | `/trigger?name=switchtimers` | Umschalttimer sofort abrufen (`--switch`) |
| Eingehend | POST | `/triggerpost?name=epgupdate` | XMLTV-Update als JSON anwenden |
| Ausgehend | GET | `/extepg/hello` | Anmeldung beim Start |
| Ausgehend | POST | `/extepg/insertvdrchannel` | Kanalliste senden |
| Ausgehend | POST | `/extepg/insertvdrepg` | EPG-Events eines Kanals senden |
| Ausgehend | GET | `/extepg/getepgcache` | EPG-Cache abrufen |
| Ausgehend | POST | `/extepg/collectedepg` | Event-IDs pro Kanal senden |
| Ausgehend | GET | `/extepg/dropoutdated` | veraltete Segmente entfernen |
| Ausgehend | POST | `/extepg/timerupdate` | Timer-Änderung senden |
| Ausgehend | GET | `/extepg/gettimerupdates` | Timer-Änderungen abrufen |
| Ausgehend | POST | `/extepg/marktimerupdate` | Timer-Änderung als verarbeitet markieren |
| Ausgehend | GET | `/extepg/updatemargins` | Aufnahmerand abrufen |
| Ausgehend | GET | `/extepg/getswitchtimers` | Wartende Umschalttimer abrufen (`--switch`) |
| Ausgehend | GET | `/extepg/markswitchtimer` | Ergebnis eines Umschalttimers melden (`--switch`) |

Alle ausgehenden Aufrufe verwenden die Basis-URL aus `--serverUrl`. Der lokale Server des Plugins hört auf `--localServerPort`.
Weiter Informationen zur der API befindet sich in extepg-rest-api.md.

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
- `switch timer <id>: ...`: Ergebnis eines Umschalttimers (umgeschaltet, nicht bestätigt, Wiedergabe lief, Kanal nicht gefunden, Umschalten fehlgeschlagen).
