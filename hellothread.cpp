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
    int intervalMs = 10 * 60 * 1000;
    int iterations = intervalMs / 50;

    while (Running()) {
        // register always at first this VDR
        RestHandler::getInstance().SendHello();

        // wait for the next timer loop
        int counter = 0;
        while (counter++ < iterations && Running()) {
            cCondWait::SleepMs(50);
        }
    }
}