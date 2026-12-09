#include <vdr/tools.h>
#include <vdr/channels.h>
#include "channelwriter.h"
#include "resthandler.h"

/*************************************************************************
* ChannelWriterThread
*************************************************************************/

ChannelWriterThread::ChannelWriterThread() : cThread("ExtEpg ChannelWriter Thread") {
    dsyslog("extepg: create channel writer thread");
}

ChannelWriterThread::~ChannelWriterThread() {
    Stop();
}

void ChannelWriterThread::Stop() {
    Cancel(-1);
    while (Active()) {
        cCondWait::SleepMs(10);
    }

    dsyslog("extepg: destroy channel writer thread");
}

void ChannelWriterThread::SendChannels() {
    std::vector<ChannelInformation> data;

    std::string lastGroupSep = "";

    {
        LOCK_CHANNELS_READ;
        data.reserve(Channels->Count());

        for (const cChannel* Channel = Channels->First(); Channel; Channel = Channels->Next(Channel)) {
            ChannelInformation ch;

            ch.channelId = *Channel->GetChannelID().ToString();
            ch.channelNumber = Channel->Number();
            ch.channelName = Channel->Name();
            ch.lcn = Channel->Lcn();
            ch.raw = Channel->ToText();

            // TODO: Muss der VDR-Name wirklich gesendet werden?
            ch.vdr = Setup.SVDRPHostName;

            if (Channel->GroupSep() && !ch.raw.empty()) {
                lastGroupSep = ch.raw.substr(1);
            }
            ch.group = lastGroupSep;

            data.push_back(std::move(ch));
        }
    }

    auto serializedChannels = serializeChannelInformation(data);
    if (!serializedChannels.empty()) {
        RestHandler::getInstance().AddVdrChannel(serializedChannels);
    }
}

void ChannelWriterThread::Action() {
    while (Running()) {
        // register always at first this VDR
        const bool ok = RestHandler::getInstance().SendHello();
        if (ok) {
            // only send everything else if hello was successful
            SendChannels();
        }

        // nach einem Fehlschlag frueher wiederholen, der EPG-Thread wartet auf das erste erfolgreiche Hello
        const int intervalMs = ok ? 10 * 60 * 1000 : 30 * 1000;
        const int iterations = intervalMs / 50;

        // wait for the next timer loop
        int counter = 0;
        while (counter++ < iterations && Running()) {
            cCondWait::SleepMs(50);
        }
    }
}

std::string ChannelWriterThread::serializeChannelInformation(const std::vector<ChannelInformation>& data) {
    std::string bufferChannel{};

    if (auto ec = glz::write_json(data, bufferChannel)) {
        esyslog("[extepg] glaze error in serializeChannelInformation: %s\n", glz::format_error(ec, bufferChannel).c_str());
        return "";
    }

    return bufferChannel;
}
