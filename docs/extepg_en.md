### Documentation: VDR plugin `extepg`

`extepg` is a VDR plugin. It transfers channels, EPG data and timers from VDR to a server via HTTP and receives commands from the server, for example to reload the EPG cache.

### Architecture

- `cPluginExtEpg` (`extepg.cpp`): Entry point. Processes the options and starts and stops the services.
- `RestHandler` (`resthandler.cpp`, `resthandler.h`): Singleton with an HTTP client to the server, a local HTTP server and the EPG queue.
- `ChannelWriterThread`, `TimerWriterThread`, `EpgReaderThread`: Background threads for channels, timers and EPG lists.
- `SwitchTimerThread` (`switchtimer.cpp`): Switch timers (`--switch`). Fetches the pending switch timers from the server every 30 seconds, right away after `/trigger?name=switchtimers`, asks on the OSD 60 seconds before the start, right away for a running programme (`Skins.QueueMessage` with a timeout) and switches with `cDevice::PrimaryDevice()->SwitchChannel` on OK. If the switch timer was created for a programme that was already running (`immediate`), it switches without asking. It reports the result to the server.
- `ExtEpgHandler` (`extepghandler.cpp`): Forwards VDR EPG events to `RestHandler::HandleEvent` and enhances them from the EPG cache. After every reload, `ApplyEpgCache` also applies the cache to the events the VDR already has.
- `allEpgData`: Global short EPG data, protected by `allEpgDataMutex`.

### Command-line options

| Option | Meaning |
|---|---|
| `-u`, `--serverUrl=<url>` | Base URL of the server, e.g. `http://server:8080` |
| `-h`, `--localServerHost=<host>` | Host under which VDR is reachable for the server |
| `-p`, `--localServerPort=<port>` | Port of the plugin's local HTTP server |
| `-m`, `--mac=<mac>` | Optional: MAC address for Wake-on-LAN by the server, e.g. `00:1a:2b:3c:4d:5e`. Default: the MAC of the network interface used to reach the server |
| `-c`, `--channel` | Sends the channel list to the server. Without this option it is not sent and the thread is not started |
| `-e`, `--epg` | Sends the VDR EPG to the server. Without this option it is not sent and the EPG threads are not started |
| `-x`, `--xmltv` | Receives the events that exist only in XMLTV from the server (and their changed times) without sending the VDR EPG. Starts only the `EpgReaderThread` (sends event IDs, no EPG data). For clients without `--epg`; `--epg` includes it |
| `-t`, `--timer` | Sends the timers of this VDR to the server. Without this option they are not sent and the timer thread is not started. Should always be set together with `--channel` |
| `-s`, `--switch` | Runs switch timers: asks on the OSD 60 seconds before a programme starts (right away for a running one) whether to switch to its channel (OK switches, during a replay only a note; created for a programme that was already running: without asking). Sends `switch=1` with `hello` so that the server offers switch timers for this VDR |

The timer list should always be sent to the server together with the channel list: if you set `--timer`, also set `--channel`.

Example:

```
vdr -P "extepg --serverUrl=http://192.168.1.10:8080 --localServerHost=vdr.local --localServerPort=8090 --channel --epg --timer"
```

The hostname for VDR comes from `Setup.SVDRPHostName`. If it is not set, the plugin reports an error and skips the hello call.
The hostname must be unique for each plugin, because it is used for communication with the server.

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
More information about the API can be found in extepg-rest-api_en.md.

### EPG processing

- `HandleEvent` only serializes the event and queues it. The VDR callback does not wait for the network.
- Each event is hashed. Unchanged events that were already sent successfully are skipped (`epgSent`). Expired entries are removed.
- Pending events are updated instead of being queued twice (`epgPending`).
- The queue is limited to `MaxEpgQueueSize`. On overflow the oldest event is dropped. The message about this appears every 1000 drops.
- The worker takes up to `EpgBatchSize` events, groups them per channel and sends them to `/extepg/insertvdrepg`.
- After success, the events are marked as sent. On errors they are put back and retried with a backoff of 1 s to 60 s.
- Network errors are reported at most once every 5 minutes per endpoint. In between, they are only counted.

### Log messages

All messages start with `[extepg]` and go to the syslog. The important ones are:

- `Network error: <endpoint>`: The server was not reachable (throttled).
- `Server Error: <code>: <endpoint>`: The server responded with status 400 or higher.
- `EPG queue full, dropped N events so far`: The worker cannot keep up with the incoming events.
- `EPG worker: queue size ..., sent ..., last send ..., avg send ...`: Throughput statistics, every 1000 events.
- `switch timer <id>: ...`: Result of a switch timer (switched, not confirmed, replay running, channel not found, switching failed).
