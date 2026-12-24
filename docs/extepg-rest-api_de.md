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

#### Eingehende Endpunkte (Plugin empfängt)

##### GET `/trigger`

Mit `name=epgcache`: lädt den EPG-Cache vom Server neu und ersetzt die lokale Kopie. Der Abruf läuft in einem eigenen Thread. Der Aufruf wartet bis zu 4 Sekunden auf das Ergebnis. Dauert es länger, antwortet er mit 202 und das Neuladen läuft im Hintergrund weiter. Kommt ein Aufruf, während bereits ein Abruf läuft, folgt danach ein weiterer Abruf, damit keine Änderung des Servers verloren geht.

Parameter (Query):

- `name` (Pflicht): `epgcache` oder `switchtimers`

Mit `name=switchtimers` (nur mit `--switch`): der Umschalttimer-Thread holt `getswitchtimers` sofort ab statt beim nächsten Abruf alle 30 Sekunden. Der Server schickt das nach dem Anlegen oder Löschen eines Umschalttimers; bei einer laufenden Sendung schaltet bzw. fragt das Plugin damit gleich. Antwort sofort mit HTTP 200, ohne `--switch` HTTP 404.

Antworten (`epgcache`):

- HTTP 200: Cache neu geladen und ersetzt (liefert der Server einen leeren Cache, bleibt der bisherige erhalten)
- HTTP 202: Neuladen läuft noch im Hintergrund
- HTTP 502 (Body `Unable to load EPG cache`): Abruf fehlgeschlagen, der bisherige Cache bleibt erhalten
- HTTP 404: unbekannter `name`

Beispiel:

```bash
curl "http://vdr.local:8090/trigger?name=epgcache"
```

##### POST `/triggerpost`

Nimmt ein XMLTV-Update als JSON entgegen und wendet es auf die VDR-Schedules an.

Parameter (Query):

- `name` (Pflicht): `epgupdate`

Body: JSON-Objekt `EpgUpdateLists` mit drei Listen. Mit `Content-Encoding: gzip` wird der Body vor dem Lesen entpackt; das schickt der Server, weil das Plugin `collectedepg` mit `Accept-Encoding: gzip` aufruft. Ein kaputter gzip-Body ergibt HTTP 400.

Listen:

- `epg_new_xmltv`: Map Kanal-ID auf Liste von `Epg_Data`. Fehlt das Event im VDR, wird es angelegt; ist es schon da und haben sich Start oder Dauer geändert, werden Zeiten und Texte übernommen
- `epg_unknown_xmltv`: Map Kanal-ID auf Liste von Event-IDs (`unsigned int`)
- `epg_xmltv_vdr`: Map Kanal-ID auf Liste von `Epg_Both`

Struktur von `Epg_Data`:

| Feld | Typ | Bedeutung |
|---|---|---|
| `title` | string | Titel |
| `short_text` | string | Kurztext |
| `description` | string | Beschreibung |
| `start_time` | unsigned int | Startzeit (Unix-Zeit) |
| `duration` | int | Dauer in Sekunden |
| `aux` | string | Zusatzdaten |
| `parental_rating` | int | Altersfreigabe |
| `event_id` | unsigned int | VDR-Event-ID |
| `xmltv_event_id` | unsigned int | XMLTV-Event-ID |

Struktur von `Epg_Both`:

| Feld | Typ |
|---|---|
| `vdr_event_id` | unsigned int |
| `xmltv_event_id` | unsigned int |

Beispiel-Body:

```json
{
  "epg_new_xmltv": {
    "C-1-1001-1": [
      {
        "title": "Tagesschau",
        "short_text": "Nachrichten",
        "description": "Die Nachrichten des Tages.",
        "start_time": 1764061200,
        "duration": 900,
        "aux": "",
        "parental_rating": 0,
        "event_id": 4711,
        "xmltv_event_id": 98765
      }
    ]
  },
  "epg_unknown_xmltv": {
    "C-1-1001-1": [12345]
  },
  "epg_xmltv_vdr": {
    "C-1-1001-1": [
      { "vdr_event_id": 4711, "xmltv_event_id": 98765 }
    ]
  }
}
```

Antworten:

- HTTP 200: Update angewendet
- HTTP 400 (Body `Invalid JSON`): JSON konnte nicht gelesen werden
- HTTP 404: unbekannter `name`
- HTTP 503 (Body `EPG update in progress`): eine andere EPG-Operation läuft gerade, das Update wurde **nicht** angewendet und muss später erneut gesendet werden

Beispiel:

```bash
curl -X POST "http://vdr.local:8090/triggerpost?name=epgupdate" \
     -H "Content-Type: application/json" \
     -d @epgupdate.json
```

#### Ausgehende Endpunkte (Plugin sendet)

Alle Aufrufe nutzen `Content-Type: text/plain` bzw. JSON im Body, sofern nicht anders angegeben. Bei Netzwerkfehlern wird die Meldung pro Endpunkt höchstens alle 5 Minuten geschrieben. Bei HTTP-Status 400 oder höher meldet das Plugin `Server Error: <code>: <endpoint>`, ebenfalls höchstens alle 5 Minuten pro Endpunkt und Status.

##### GET `/extepg/hello`

Meldet den VDR beim Server an, danach alle 10 Minuten (Channel- bzw. Hello-Thread) oder alle 20 Sekunden (Timer-Thread). Schlägt die Anmeldung fehl, wird sie nach 30 Sekunden wiederholt. Wird nur aufgerufen, wenn `Setup.SVDRPHostName` gesetzt ist. Der EPG-Thread (`--epg`) sendet `collectedepg` erst nach der ersten erfolgreichen Anmeldung.

`tz` ist der IANA-Name der lokalen Zeitzone (z.B. `Europe/Berlin`), ermittelt aus `/etc/localtime`; Präfixe `posix/` und `right/` werden entfernt. Antwortet der Server mit 400, meldet das Plugin die gesendeten Werte im Log.

Query: `machineName`, `host`, `port`, `tz`, `version` (Version des Plugins), `mac` (MAC-Adresse für Wake-on-LAN), `wol` (Wake-on-LAN an der Karte: `on`, `off`, `unsupported`), `switch` (`1` mit `--switch`, sonst fehlt er). Ältere Server ignorieren `version`, `mac`, `wol` und `switch`.

`mac` ist der Wert von `--mac` oder, ohne diese Option, die MAC der Netzwerkkarte, über die der Server erreicht wird (Route zur Adresse aus `--serverUrl`). Sie wird beim ersten erfolgreichen Ermitteln ins Log geschrieben. Läuft der Server auf demselben Rechner (Loopback) oder lässt sich die Adresse noch nicht ermitteln (Netz beim Start noch nicht bereit), fehlt der Parameter; das Plugin versucht es beim nächsten `hello` erneut.

```bash
curl "http://server:8080/extepg/hello?machineName=vdr1&host=vdr.local&port=8090&tz=Europe/Berlin&version=0.5&mac=00:1a:2b:3c:4d:5e"
```

##### POST `/extepg/insertvdrchannel`

Sendet die Kanalliste als Text. Jede Zeile enthält die Kanalinformationen als JSON-Objekt (Felder `channelId`, `channelNumber`, `channelName`, `vdr`).
Gruppentrenner der `channels.conf` (`:Name`) werden nicht als Kanal gesendet, ihr Name steht im Feld `group` der folgenden Kanäle.

Beispiel-Body (Ausschnitt):

```json
{"channelId":"C-1-1001-1","channelNumber":1,"channelName":"Das Erste","vdr":"vdr.local"}
```

```bash
curl -X POST "http://server:8080/extepg/insertvdrchannel" \
     -H "Content-Type: text/plain" \
     --data-binary @channels.txt
```

##### POST `/extepg/insertvdrepg`

Sendet EPG-Events eines Kanals als JSON-Array. Die Kanal-ID steht im Header `X-ChannelId`. Das Plugin bündelt alle Events eines Kanals in einem Request.

Header: `Content-Type: text/plain`, `X-ChannelId: <channelId>`

Beispiel-Body:

```json
[
  {
    "event_id": 4711,
    "start_time": 1764061200,
    "duration": 900,
    "title": "Tagesschau",
    "short_text": "Nachrichten",
    "description": "Die Nachrichten des Tages.",
    "table_id": 78,
    "version": 3,
    "parental_rating": 0,
    "vps": 0,
    "aux": ""
  }
]
```

```bash
curl -X POST "http://server:8080/extepg/insertvdrepg" \
     -H "Content-Type: text/plain" \
     -H "X-ChannelId: C-1-1001-1" \
     -d '[{"event_id":4711,"start_time":1764061200,"duration":900,"title":"Tagesschau","short_text":"Nachrichten","description":"Die Nachrichten des Tages.","table_id":78,"version":3,"parental_rating":0,"vps":0,"aux":""}]'
```

Hinweis: Das Batch-Format (mehrere Events in einem Array) ist im Plugin umgesetzt, aber noch nicht gegen den Server geprüft.

##### GET `/extepg/getepgcache`

Liefert den EPG-Cache als JSON-Map. Schlüssel ist `channelId.eventId`, Wert ist `ShortEpgData`. Das Plugin fragt mit `Accept-Encoding: gzip` und entpackt eine gzip-Antwort selbst.

Antwort-Beispiel:

```json
{
  "C-1-1001-1.4711": {
    "title": "Tagesschau",
    "short_text": "Nachrichten",
    "description": "Die Nachrichten des Tages."
  }
}
```

```bash
curl "http://server:8080/extepg/getepgcache"
```

##### POST `/extepg/collectedepg`

Sendet die aktuell laufenden und kommenden Event-IDs pro Kanal, dazu unter `xmltv_times` Start und Dauer der selbst angelegten XMLTV-Events (ID über `0xFFFF`) als `[id, start, dauer]`. Daran erkennt der Server geänderte Zeiten und schickt diese Events in `epg_new_xmltv` erneut. Mit `Accept-Encoding: gzip` darf der Server die Antwort (`triggerpost?name=epgupdate`) komprimiert schicken.

Query: `vdr=<Setup.SVDRPHostName>`

Body:

```json
{
  "C-1-1001-1": [4711, 4712, 4713, 70001],
  "xmltv_times": {"C-1-1001-1": [[70001, 1797865200, 3600]]}
}
```

```bash
curl -X POST "http://server:8080/extepg/collectedepg?vdr=vdr.local" \
     -H "Content-Type: application/json" \
     -d '{"C-1-1001-1":[4711,4712,4713]}'
```

##### GET `/extepg/dropoutdated`

Entfernt veraltete Segmente auf dem Server.

Query: `channelid`, `segmentstart`, `segmentend` (Unix-Zeit), `tableid`, `version`

```bash
curl "http://server:8080/extepg/dropoutdated?channelid=C-1-1001-1&segmentstart=1764061200&segmentend=1764064800&tableid=78&version=3"
```

##### POST `/extepg/timerupdate`

Sendet die vollständige Liste der lokalen Timer dieses VDR als JSON. Das Plugin prüft alle 20 Sekunden und sendet bei jeder Änderung, ohne Änderung spätestens alle 10 Minuten (der Server meldet auch für einen unbekannten VDR 200, etwa nach dem Zurücksetzen seiner Datenbank). Antwort mit Status 400 oder höher gilt als Fehler; dann wird beim nächsten Durchlauf erneut gesendet.

Die Timer-Liste sollte immer zusammen mit der Kanalliste (`/extepg/insertvdrchannel`) gesendet werden, das Plugin also mit `--timer` immer auch mit `--channel` gestartet werden.

```bash
curl -X POST "http://server:8080/extepg/timerupdate" \
     -H "Content-Type: text/plain" \
     -d "<timer-datensatz>"
```

##### GET `/extepg/gettimerupdates`

Holt ausstehende Timer-Änderungen für diesen VDR.

Query: `vdr=<Host>`, `type=<Typ>`

Antwort: Zeilen mit drei Feldern (`f1`, `f2`, `f3`), intern als `TimerUpdateData` gelesen (`f1` und `f2` Text, `f3` Ganzzahl).

```bash
curl "http://server:8080/extepg/gettimerupdates?vdr=vdr.local&type=1"
```

##### POST `/extepg/marktimerupdate`

Markiert eine Timer-Änderung als verarbeitet.

Header: `X-VDR: <Host>`, `X-MOD: <Modus>`

```bash
curl -X POST "http://server:8080/extepg/marktimerupdate" \
     -H "X-VDR: vdr.local" \
     -H "X-MOD: done" \
     -H "Content-Type: text/plain" \
     -d "<timer-datensatz>"
```

##### GET `/extepg/updatemargins`

Sendet die Aufnahmeränder (`Setup.MarginStart`/`MarginStop` in Minuten) dieses VDR an den Server: bei Änderung, sonst spätestens alle 10 Minuten.

Query: `machineName`, `marginStart`, `marginEnd`

```bash
curl "http://server:8080/extepg/updatemargins?machineName=vdr1&marginStart=2&marginEnd=10"
```

##### GET `/extepg/getswitchtimers`

Nur mit `--switch`: holt alle 30 Sekunden die wartenden Umschalttimer dieses VDR, nach `/trigger?name=switchtimers` sofort. Antwort: JSON-Array mit `id`, `channel_id`, `start_time`, `stop_time` (Unixzeit, wie die Sendung jetzt im EPG steht), `title` und `immediate` (für eine schon laufende Sendung angelegt). Ab 60 Sekunden vor `start_time` bis `stop_time` (mindestens bis 5 Minuten nach Beginn) fragt das Plugin im OSD, bei einer laufenden Sendung also sofort. Ist `immediate` gesetzt und läuft die Sendung, schaltet es ohne Frage um; jeder Umschalttimer wird nur einmal behandelt. Bei einem Fehler bleibt die bisherige Liste gültig.

Query: `vdr` (`Setup.SVDRPHostName`)

```bash
curl "http://server:8080/extepg/getswitchtimers?vdr=vdr1"
```

##### GET `/extepg/markswitchtimer`

Meldet das Ergebnis eines Umschalttimers: `S` umgeschaltet (oder der Kanal lief schon), `D` nicht umgeschaltet (nicht mit OK bestätigt, Wiedergabe lief), `F` nicht möglich (Kanal fehlt, Umschalten fehlgeschlagen). Schlägt die Meldung fehl, wiederholt das Plugin sie beim nächsten Abruf der Liste; bei HTTP 400 nicht.

Query: `vdr`, `id`, `status`

```bash
curl "http://server:8080/extepg/markswitchtimer?vdr=vdr1&id=17&status=S"
```

#### Fehlerverhalten

- Netzwerkfehler: Eintrag im Log, Aufruf gibt `false` oder einen leeren Wert zurück.
- HTTP-Status 400 oder höher: Eintrag `Server Error: <code>: <endpoint>`.
- Der EPG-Worker stellt fehlgeschlagene Events zurück und wiederholt sie mit Backoff von 1 s bis 60 s.
