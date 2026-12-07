/*
 * extepg.c: A plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 * $Id$
 */

#include <getopt.h>
#include <vdr/menu.h>
#include "extepg.h"
#include "epgreader.h"
#include "hellothread.h"
#include "vdr/svdrp.h"

static const char* VERSION = "0.0.1";
static const char* DESCRIPTION = "Enter description for 'extepg' plugin";
static const char* MAINMENUENTRY = "Extepg";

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
const char* cPluginExtEpg::MainMenuEntry() { return MAINMENUENTRY; }

const char* cPluginExtEpg::CommandLineHelp() {
    // Return a string that describes all known command line options.
    return nullptr;
}

bool cPluginExtEpg::ProcessArgs(int argc, char* argv[]) {
    int c, i;
    constexpr struct option l[] = {
        {"serverUrl", required_argument, nullptr, 'u'},
        {"localServerHost", required_argument, nullptr, 'h'},
        {"localServerPort", required_argument, nullptr, 'p'},
        {"channel", no_argument, nullptr, 'c'},
        {"epg", no_argument, nullptr, 'e'},
        {"timer", no_argument, nullptr, 't'},
        {nullptr, no_argument, nullptr, 0}
    };

    while ((c = getopt_long(argc, argv, "u:h:p:cet", l, &i)) != -1) {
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
        case 'c':
            sendChannels = true;
            break;
        case 'e':
            sendEpg = true;
            break;
        case 't':
            sendTimer = true;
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

    return true;
}

bool cPluginExtEpg::Initialize() {
    // Initialize any background activities the plugin shall perform.
    return true;
}

bool cPluginExtEpg::Start() {
    // Start any background activities the plugin shall perform.
    RestHandler::getInstance().Init(serverUrl, host, port, sendEpg);

    // fill at first the cache
    {
        const auto ca = RestHandler::getInstance().GetEpgCache();

        allEpgDataMutex.lock();
        if (!ca.empty()) {
            allEpgData = ca;
        }
        allEpgDataMutex.unlock();

    }

    new ExtEpgHandler(sendEpg);

    if (sendChannels) {
        ChannelWriterThread::getInstance().Start();
    }

    if (sendEpg) {
        EpgReaderThread::getInstance().Start();
    }

    if (sendTimer) {
        TimerWriterThread::getInstance().Start();
    }

    if (!sendChannels && !sendEpg && !sendTimer) {
        // we need to start a discrete hello thread
        HelloThread::getInstance().Start();
    }

    return true;
}

void cPluginExtEpg::Stop() {
    // Stop any background activities the plugin is performing.
    if (sendChannels) {
        ChannelWriterThread::getInstance().Stop();
    }

    if (sendEpg) {
        EpgReaderThread::getInstance().Stop();
    }

    if (sendTimer) {
        TimerWriterThread::getInstance().Stop();
    }

    if (!sendChannels && !sendEpg && !sendTimer) {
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
    static const char* HelpPages[] = {
        "DATE\n"
        "    Print the current date.",
        "TIME [ raw ]\n"
        "    Print the current time.\n"
        "    If the optional keyword 'raw' is given, the result will be the\n"
        "    raw time_t data.",
        nullptr
    };

    return HelpPages;
}

cString cPluginExtEpg::SVDRPCommand(const char* Command, const char* Option, int& ReplyCode) {
    if (strcasecmp(Command, "TUPD") == 0) {
        return nullptr;
    }

    return nullptr;
}

VDRPLUGINCREATOR(cPluginExtEpg); // Don't touch this!
