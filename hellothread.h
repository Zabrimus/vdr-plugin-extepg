#pragma once

#include <vdr/thread.h>

class HelloThread : public cThread {
private:
    HelloThread();
    ~HelloThread() override;

public:
    HelloThread(const HelloThread&) = delete;
    HelloThread& operator=(const HelloThread&) = delete;

    static HelloThread& getInstance() {
        static HelloThread instance;
        return instance;
    }

    void Stop();

protected:
    void Action() override;

public:
    bool IsRunning() { return Running(); };
};
