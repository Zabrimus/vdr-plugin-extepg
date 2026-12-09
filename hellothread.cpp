#include "resthandler.h"
#include "hellothread.h"


/*************************************************************************
* HelloThread
*************************************************************************/

HelloThread::HelloThread() : cThread("ExtEpg Hello Thread") {
    dsyslog("extepg: create hello thread");
}

HelloThread::~HelloThread() {
    Stop();
}

void HelloThread::Stop() {
    Cancel(-1);
    while (Active()) {
        cCondWait::SleepMs(10);
    }

    dsyslog("extepg: destroy hello thread");
}

void HelloThread::Action() {
    while (Running()) {
        // register always at first this VDR
        const bool ok = RestHandler::getInstance().SendHello();
        const int intervalMs = ok ? 10 * 60 * 1000 : 30 * 1000;
        const int iterations = intervalMs / 50;

        // wait for the next timer loop
        int counter = 0;
        while (counter++ < iterations && Running()) {
            cCondWait::SleepMs(50);
        }
    }
}