#pragma once

#include <string>
#include <vector>
#include <vdr/thread.h>

struct ChannelInformation {
    std::string channelId;
    std::string channelName;
    int channelNumber;
    int lcn;
    std::string group;
    std::string raw;
    std::string vdr;
};

class ChannelWriterThread : public cThread {
private:
    ChannelWriterThread();
    ~ChannelWriterThread() override;

public:
    ChannelWriterThread(const ChannelWriterThread&) = delete;
    ChannelWriterThread& operator=(const ChannelWriterThread&) = delete;

    static ChannelWriterThread& getInstance() {
        static ChannelWriterThread instance;
        return instance;
    }

    void Stop();

protected:
    void Action() override;

public:
    bool IsRunning() { return Running(); };

    static void SendChannels();

private:
    static std::string serializeChannelInformation(const std::vector<ChannelInformation>& data);
};
