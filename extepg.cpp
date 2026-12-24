/*
 * extepg.c: A plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 * $Id$
 */

#include <getopt.h>
#include <charconv>
#include <vdr/menu.h>
#include "extepg.h"
#include "epgreader.h"
#include "hellothread.h"
#include "switchtimer.h"
#include "macaddress.h"
#include "vdr/svdrp.h"

static const char* VERSION = "0.8.3";
static const char* DESCRIPTION = "Connects VDR with an external EPG server";

cPluginExtEpg::cPluginExtEpg() {
    // Initialize any member variables here.
    // DON'T DO ANYTHING ELSE THAT MAY HAVE SIDE EFFECTS, REQUIRE GLOBAL
    // VDR OBJECTS TO EXIST OR PRODUCE ANY OUTPUT!
}

cPluginExtEpg::~cPluginExtEpg() {
    // Clean up after yourself!
}

const char* cPluginExtEpg::Version() { return VERSION; }
const char* cPluginExtEpg::Description() { return DESCRIPTION; }
// kein Hauptmenue-Eintrag: das Plugin zeigt im OSD nur die Fragen der Umschalttimer
const char* cPluginExtEpg::MainMenuEntry() { return nullptr; }

const char* cPluginExtEpg::CommandLineHelp() {
    return "  -u URL,   --serverUrl=URL          base URL of the extepg server (required)\n"
           "                                     e.g. http://192.168.1.10:8080\n"
           "  -h HOST,  --localServerHost=HOST   host name or IP under which the server reaches\n"
           "                                     this plugin (required)\n"
           "  -p PORT,  --localServerPort=PORT   port of the plugin's local HTTP server (required)\n"
           "  -m MAC,   --mac=MAC                MAC address the server uses to wake this VDR (Wake-on-LAN),\n"
           "                                     e.g. 00:1a:2b:3c:4d:5e. Default: the MAC of the network\n"
           "                                     interface used to reach the server\n"
           "  -c,       --channel                send the channel list to the server\n"
           "  -e,       --epg                    send the VDR EPG to the server; also receives the\n"
           "                                     XMLTV programmes like -x\n"
           "  -x,       --xmltv                  receive programmes that exist only in XMLTV from the\n"
           "                                     server (and their changed times), without sending\n"
           "                                     the VDR EPG\n"
           "  -t,       --timer                  send the timers of this VDR to the server\n"
           "  -s,       --switch                 run switch timers: ask on the OSD 60 seconds before a\n"
           "                                     programme starts whether to switch to its channel\n";
}

bool cPluginExtEpg::ProcessArgs(int argc, char* argv[]) {
    int c, i;
    constexpr struct option l[] = {
        {"serverUrl", required_argument, nullptr, 'u'},
        {"localServerHost", required_argument, nullptr, 'h'},
        {"localServerPort", required_argument, nullptr, 'p'},
        {"mac", required_argument, nullptr, 'm'},
        {"channel", no_argument, nullptr, 'c'},
        {"epg", no_argument, nullptr, 'e'},
        {"xmltv", no_argument, nullptr, 'x'},
        {"timer", no_argument, nullptr, 't'},
        {"switch", no_argument, nullptr, 's'},
        {nullptr, no_argument, nullptr, 0}
    };

    while ((c = getopt_long(argc, argv, "u:h:p:m:cexts", l, &i)) != -1) {
        switch (c) {
        case 'u':
            serverUrl = optarg;
            break;
        case 'h':
            host = optarg;
            break;
        case 'p':
            port = optarg;
            break;
        case 'm':
            mac = NormalizeMacAddress(optarg);
            if (mac.empty()) {
                esyslog("extepg: invalid MAC address '%s', expected e.g. 00:1a:2b:3c:4d:5e", optarg);
                return false;
            }
            break;
        case 'c':
            sendChannels = true;
            break;
        case 'e':
            sendEpg = true;
            break;
        case 'x':
            receiveXmltv = true;
            break;
        case 't':
            sendTimer = true;
            break;
        case 's':
            switchTimers = true;
            break;
        default:
            return false;
        }
    }

    // check if all required parameters are set
    if (serverUrl.empty() || host.empty() || port.empty()) {
        esyslog("extepg: missing required parameters. Either serverUrl, localServerHost or localServerPort");
        return false;
    }

    // check the port number
    int portNumber = 0;
    const auto [ptr, ec] = std::from_chars(port.data(), port.data() + port.size(), portNumber);
    if (ec != std::errc() || ptr != port.data() + port.size() || portNumber < 1 || portNumber > 65535) {
        esyslog("extepg: invalid localServerPort '%s', expected a number between 1 and 65535", port.c_str());
        return false;
    }

    return true;
}

bool cPluginExtEpg::Initialize() {
    // Initialize any background activities the plugin shall perform.
    return true;
}

bool cPluginExtEpg::Start() {
    // Start any background activities the plugin shall perform.
    RestHandler::getInstance().Init(serverUrl, host, port, sendEpg, VERSION, mac, switchTimers);

    // Cache zuerst füllen. Das läuft über den Reload-Thread, damit allEpgData nur dort ersetzt wird; der erste Abruf
    // überträgt den ganzen Cache auch auf die beim Start aus epg.data gelesenen Sendungen. Dauert er länger, läuft er im
    // Hintergrund weiter.
    if (const auto loaded = RestHandler::getInstance().ReloadEpgCache(std::chrono::seconds(30)); !loaded) {
        isyslog("[extepg] EPG cache not yet loaded, continuing in background");
    } else if (!*loaded) {
        esyslog("[extepg] unable to load EPG cache, waiting for the next trigger from the server");
    }

    new ExtEpgHandler(sendEpg);

    if (sendChannels) {
        ChannelWriterThread::getInstance().Start();
    }

    // Abgleich der Event-IDs mit dem Server (collectedepg/epgupdate). Er sendet nur IDs und Zeiten, das EPG selbst
    // sendet der EPG-Worker, und der läuft nur mit -e.
    if (sendEpg || receiveXmltv) {
        EpgReaderThread::getInstance().Start();
    }

    if (sendTimer) {
        TimerWriterThread::getInstance().Start();
    }

    if (switchTimers) {
        SwitchTimerThread::getInstance().Start();
    }

    if (!sendChannels && !sendTimer) {
        HelloThread::getInstance().Start();
    }

    return true;
}

void cPluginExtEpg::Stop() {
    // Stop any background activities the plugin is performing.
    if (sendChannels) {
        ChannelWriterThread::getInstance().Stop();
    }

    if (sendEpg || receiveXmltv) {
        EpgReaderThread::getInstance().Stop();
    }

    if (sendTimer) {
        TimerWriterThread::getInstance().Stop();
    }

    if (switchTimers) {
        SwitchTimerThread::getInstance().Stop();
    }

    if (!sendChannels && !sendTimer) {
        HelloThread::getInstance().Stop();
    }

    RestHandler::getInstance().Stop();
}

void cPluginExtEpg::Housekeeping() {
    // Perform any cleanup or other regular tasks.
}

cString cPluginExtEpg::Active() {
    // Return a message string if shutdown should be postponed
    return nullptr;
}

time_t cPluginExtEpg::WakeupTime() {
    // Return custom wakeup time for shutdown script
    return 0;
}

cOsdObject* cPluginExtEpg::MainMenuAction() {
    // Perform the action when selected from the main VDR menu.
    return nullptr;
}

cMenuSetupPage* cPluginExtEpg::SetupMenu() {
    // Return a setup menu in case the plugin supports one.
    return nullptr;
}

bool cPluginExtEpg::SetupParse(const char* Name, const char* Value) {
    // Parse your own setup parameters and store their values.
    return true;
}

bool cPluginExtEpg::Service(const char* Id, void* Data) {
    // Handle custom service requests from other plugins
    return false;
}

const char** cPluginExtEpg::SVDRPHelpPages() {
    // keine SVDRP-Befehle
    return nullptr;
}

cString cPluginExtEpg::SVDRPCommand(const char* Command, const char* Option, int& ReplyCode) {
    return nullptr;
}

VDRPLUGINCREATOR(cPluginExtEpg); // Don't touch this!
