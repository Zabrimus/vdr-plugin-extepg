#pragma once

#include <vdr/plugin.h>

#include "channelwriter.h"
#include "timerwriter.h"
#include "extepghandler.h"
#include "resthandler.h"
#include "epgreader.h"

class cPluginExtEpg : public cPlugin {
private:
    // Add any member variables or functions you may need here.
    std::string serverUrl;
    std::string host;
    std::string port;
    std::string mac; // --mac, leer = automatisch ermitteln
    bool sendChannels = false;
    bool sendEpg = false;
    bool receiveXmltv = false; // -x: XMLTV-Sendungen vom Server übernehmen, ohne das eigene EPG zu senden
    bool sendTimer = false;
    bool switchTimers = false; // -s: Umschalttimer ausführen

public:
    cPluginExtEpg();
    ~cPluginExtEpg() override;
    const char* Version() override;
    const char* Description() override;
    const char* CommandLineHelp() override;
    bool ProcessArgs(int argc, char* argv[]) override;
    bool Initialize() override;
    bool Start() override;
    void Stop() override;
    void Housekeeping() override;
    cString Active() override;
    time_t WakeupTime() override;
    const char* MainMenuEntry() override;
    cOsdObject* MainMenuAction() override;
    cMenuSetupPage* SetupMenu() override;
    bool SetupParse(const char* Name, const char* Value) override;
    bool Service(const char* Id, void* Data) override;
    const char** SVDRPHelpPages() override;
    cString SVDRPCommand(const char* Command, const char* Option, int& ReplyCode) override;
};

enum EpgMenuState {
    emsReload = os_User
};
