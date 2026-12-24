### REST API of the VDR plugin `extepg`

This documentation describes the HTTP interfaces in both directions: endpoints the plugin receives, and endpoints the plugin sends to. URLs, methods, query parameters and headers follow `resthandler.cpp`. Field names and body formats in the examples have not been fully verified against the source code and the server side; they are meant as guidance and are marked with `Open points`.

#### Overview

| Direction | Method | Path | Purpose |
|---|---|---|---|
| Incoming | GET | `/trigger?name=epgcache` | Reload the EPG cache |
| Incoming | GET | `/trigger?name=switchtimers` | Fetch switch timers right away (`--switch`) |
| Incoming | POST | `/triggerpost?name=epgupdate` | Apply an XMLTV update as JSON |
| Outgoing | GET | `/extepg/hello` | Registration at startup |
| Outgoing | POST | `/extepg/insertvdrchannel` | Send the channel list |
| Outgoing | POST | `/extepg/insertvdrepg` | Send EPG events of a channel |
| Outgoing | GET | `/extepg/getepgcache` | Retrieve the EPG cache |
| Outgoing | POST | `/extepg/collectedepg` | Send event IDs per channel |
| Outgoing | GET | `/extepg/dropoutdated` | Remove outdated segments |
| Outgoing | POST | `/extepg/timerupdate` | Send a timer change |
| Outgoing | GET | `/extepg/gettimerupdates` | Retrieve timer changes |
| Outgoing | POST | `/extepg/marktimerupdate` | Mark a timer change as processed |
| Outgoing | GET | `/extepg/updatemargins` | Retrieve the recording margin |
| Outgoing | GET | `/extepg/getswitchtimers` | Fetch pending switch timers (`--switch`) |
| Outgoing | GET | `/extepg/markswitchtimer` | Report the result of a switch timer (`--switch`) |

All outgoing calls use the base URL from `--serverUrl`. The plugin's local server listens on `--localServerPort`.

#### Incoming endpoints (plugin receives)

##### GET `/trigger`

With `name=epgcache`: reloads the EPG cache from the server and replaces the local copy. The fetch runs in its own thread. The call waits up to 4 seconds for the result. If it takes longer, it responds with 202 and the reload continues in the background. If a call arrives while a fetch is already running, another fetch follows so that no change on the server is lost.

Parameters (query):

- `name` (required): `epgcache` or `switchtimers`

With `name=switchtimers` (only with `--switch`): the switch timer thread fetches `getswitchtimers` right away instead of with the next fetch every 30 seconds. The server sends this after a switch timer was created or deleted; for a running programme the plugin thus switches or asks at once. Answers HTTP 200 right away, without `--switch` HTTP 404.

Responses (`epgcache`):

- HTTP 200: cache reloaded and replaced (if the server returns an empty cache, the previous one is kept)
- HTTP 202: reload is still running in the background
- HTTP 502 (body `Unable to load EPG cache`): fetch failed, the previous cache is kept
- HTTP 404: unknown `name`

Example:

```bash
curl "http://vdr.local:8090/trigger?name=epgcache"
```

##### POST `/triggerpost`

Accepts an XMLTV update as JSON and applies it to the VDR schedules.

Parameters (query):

- `name` (required): `epgupdate`

Body: JSON object `EpgUpdateLists` with three lists. With `Content-Encoding: gzip` the body is decompressed before reading; the server sends that because the plugin calls `collectedepg` with `Accept-Encoding: gzip`. A broken gzip body results in HTTP 400.

Lists:

- `epg_new_xmltv`: map from channel ID to a list of `Epg_Data`. If the event is missing in the VDR it is created; if it already exists and its start or duration changed, times and texts are applied
- `epg_unknown_xmltv`: map from channel ID to a list of event IDs (`unsigned int`)
- `epg_xmltv_vdr`: map from channel ID to a list of `Epg_Both`

Structure of `Epg_Data`:

| Field | Type | Meaning |
|---|---|---|
| `title` | string | Title |
| `short_text` | string | Short text |
| `description` | string | Description |
| `start_time` | unsigned int | Start time (Unix time) |
| `duration` | int | Duration in seconds |
| `aux` | string | Additional data |
| `parental_rating` | int | Age rating |
| `event_id` | unsigned int | VDR event ID |
| `xmltv_event_id` | unsigned int | XMLTV event ID |

Structure of `Epg_Both`:

| Field | Type |
|---|---|
| `vdr_event_id` | unsigned int |
| `xmltv_event_id` | unsigned int |

Example body:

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

Responses:

- HTTP 200: update applied
- HTTP 400 (body `Invalid JSON`): JSON could not be parsed
- HTTP 404: unknown `name`
- HTTP 503 (body `EPG update in progress`): another EPG operation is running, the update was **not** applied and has to be sent again later

Example:

```bash
curl -X POST "http://vdr.local:8090/triggerpost?name=epgupdate" \
     -H "Content-Type: application/json" \
     -d @epgupdate.json
```

#### Outgoing endpoints (plugin sends)

All calls use `Content-Type: text/plain` or JSON in the body, unless stated otherwise. On network errors the message is written at most once every 5 minutes per endpoint. For HTTP status 400 or higher the plugin reports `Server Error: <code>: <endpoint>`, also at most once every 5 minutes per endpoint and status.

##### GET `/extepg/hello`

Registers the VDR with the server, then every 10 minutes (channel or hello thread) or every 20 seconds (timer thread). If registration fails, it is retried after 30 seconds. Only called if `Setup.SVDRPHostName` is set. The EPG thread (`--epg`) only sends `collectedepg` after the first successful registration.

`tz` is the IANA name of the local time zone (e.g. `Europe/Berlin`), determined from `/etc/localtime`; the prefixes `posix/` and `right/` are removed. If the server answers 400, the plugin logs the values it sent.

Query: `machineName`, `host`, `port`, `tz`, `version` (plugin version), `mac` (MAC address for Wake-on-LAN), `wol` (Wake-on-LAN on the card: `on`, `off`, `unsupported`), `switch` (`1` with `--switch`, otherwise missing). Older servers ignore `version`, `mac`, `wol` and `switch`.

`mac` is the value of `--mac` or, without this option, the MAC of the network interface used to reach the server (route to the address from `--serverUrl`). It is logged once it was determined. If the server runs on the same machine (loopback) or the address cannot be determined yet (network not ready at start-up), the parameter is omitted; the plugin retries with the next `hello`.

```bash
curl "http://server:8080/extepg/hello?machineName=vdr1&host=vdr.local&port=8090&tz=Europe/Berlin&version=0.5&mac=00:1a:2b:3c:4d:5e"
```

##### POST `/extepg/insertvdrchannel`

Sends the channel list as text. Each line contains the channel information as a JSON object (fields `channelId`, `channelNumber`, `channelName`, `vdr`).
Group separators from `channels.conf` (`:Name`) are not sent as channels; their name is put in the `group` field of the following channels.

Example body (excerpt):

```json
{"channelId":"C-1-1001-1","channelNumber":1,"channelName":"Das Erste","vdr":"vdr.local"}
```

```bash
curl -X POST "http://server:8080/extepg/insertvdrchannel" \
     -H "Content-Type: text/plain" \
     --data-binary @channels.txt
```

##### POST `/extepg/insertvdrepg`

Sends EPG events of a channel as a JSON array. The channel ID is in the header `X-ChannelId`. The plugin bundles all events of a channel into one request.

Headers: `Content-Type: text/plain`, `X-ChannelId: <channelId>`

Example body:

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

Note: The batch format (multiple events in one array) is implemented in the plugin but not yet verified against the server.

##### GET `/extepg/getepgcache`

Returns the EPG cache as a JSON map. The key is `channelId.eventId`, the value is `ShortEpgData`. The plugin asks with `Accept-Encoding: gzip` and decompresses a gzip response itself.

Response example:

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

Sends the currently running and upcoming event IDs per channel, plus, under `xmltv_times`, the start and duration of the XMLTV events the plugin created itself (ID above `0xFFFF`) as `[id, start, duration]`. From this the server detects changed times and sends these events again in `epg_new_xmltv`. With `Accept-Encoding: gzip` the server may send the response (`triggerpost?name=epgupdate`) compressed.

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

Removes outdated segments on the server.

Query: `channelid`, `segmentstart`, `segmentend` (Unix time), `tableid`, `version`

```bash
curl "http://server:8080/extepg/dropoutdated?channelid=C-1-1001-1&segmentstart=1764061200&segmentend=1764064800&tableid=78&version=3"
```

##### POST `/extepg/timerupdate`

Sends the complete list of local timers of this VDR as JSON. The plugin checks every 20 seconds and sends on every change, without a change at least every 10 minutes (the server also answers 200 for an unknown VDR, e.g. after its database was reset). A response with status 400 or higher counts as an error; the list is then sent again in the next run.

The timer list should always be sent together with the channel list (`/extepg/insertvdrchannel`), so a plugin started with `--timer` should also be started with `--channel`.

```bash
curl -X POST "http://server:8080/extepg/timerupdate" \
     -H "Content-Type: text/plain" \
     -d "<timer-record>"
```

##### GET `/extepg/gettimerupdates`

Fetches pending timer changes for this VDR.

Query: `vdr=<host>`, `type=<type>`

Response: lines with three fields (`f1`, `f2`, `f3`), read internally as `TimerUpdateData` (`f1` and `f2` text, `f3` integer).

```bash
curl "http://server:8080/extepg/gettimerupdates?vdr=vdr.local&type=1"
```

##### POST `/extepg/marktimerupdate`

Marks a timer change as processed.

Headers: `X-VDR: <host>`, `X-MOD: <mode>`

```bash
curl -X POST "http://server:8080/extepg/marktimerupdate" \
     -H "X-VDR: vdr.local" \
     -H "X-MOD: done" \
     -H "Content-Type: text/plain" \
     -d "<timer-record>"
```

##### GET `/extepg/updatemargins`

Sends the recording margins (`Setup.MarginStart`/`MarginStop` in minutes) of this VDR to the server: on change, otherwise at least every 10 minutes.

Query: `machineName`, `marginStart`, `marginEnd`

```bash
curl "http://server:8080/extepg/updatemargins?machineName=vdr1&marginStart=2&marginEnd=10"
```

##### GET `/extepg/getswitchtimers`

Only with `--switch`: fetches this VDR's pending switch timers every 30 seconds, right away after `/trigger?name=switchtimers`. Response: JSON array with `id`, `channel_id`, `start_time`, `stop_time` (Unix time, as the programme is in the EPG now), `title` and `immediate` (created for a programme that was already running). From 60 seconds before `start_time` until `stop_time` (at least until 5 minutes after the start) the plugin asks on the OSD, so right away for a running programme. If `immediate` is set and the programme is running, it switches without asking; each switch timer is handled only once. On an error the previous list stays valid.

Query: `vdr` (`Setup.SVDRPHostName`)

```bash
curl "http://server:8080/extepg/getswitchtimers?vdr=vdr1"
```

##### GET `/extepg/markswitchtimer`

Reports the result of a switch timer: `S` switched (or the channel was already on), `D` not switched (not confirmed with OK, replay running), `F` not possible (channel missing, switching failed). If the report fails, the plugin repeats it at the next fetch of the list; not on HTTP 400.

Query: `vdr`, `id`, `status`

```bash
curl "http://server:8080/extepg/markswitchtimer?vdr=vdr1&id=17&status=S"
```

#### Error behavior

- Network error: entry in the log, the call returns `false` or an empty value.
- HTTP status 400 or higher: entry `Server Error: <code>: <endpoint>`.
- The EPG worker puts failed events back and retries them with a backoff of 1 s to 60 s.
