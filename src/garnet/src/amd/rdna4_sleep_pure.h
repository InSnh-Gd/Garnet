#ifndef RDNA4_SLEEP_PURE_H
#define RDNA4_SLEEP_PURE_H

#include <stdint.h>

namespace rdna4sleep {

enum class Phase { Awake = 0, Sleeping = 1, Waking = 2 };
enum class Message { WillSleep = 0, WillNotSleep = 1, WillPowerOn = 2, HasPoweredOn = 3 };

struct Actions {
    bool logPci = false;
    bool quiesceEngines = false;
    bool resumeEngines = false;
    bool recoverDisplayPads = false;
};

struct State {
    Phase phase = Phase::Awake;
    bool coldWakePending = false;
    uint32_t sleepCount = 0;
    uint32_t wakeCount = 0;
    uint32_t abortedSleepCount = 0;

    Actions on_message(Message msg) {
        Actions actions {};
        switch (msg) {
        case Message::WillSleep:
            phase = Phase::Sleeping;
            coldWakePending = false;
            ++sleepCount;
            actions.logPci = true;
            actions.quiesceEngines = true;
            break;
        case Message::WillNotSleep:
            phase = Phase::Awake;
            coldWakePending = false;
            ++abortedSleepCount;
            actions.resumeEngines = true;
            break;
        case Message::WillPowerOn:
            phase = Phase::Waking;
            coldWakePending = true;
            actions.logPci = true;
            break;
        case Message::HasPoweredOn:
            phase = Phase::Awake;
            coldWakePending = false;
            ++wakeCount;
            actions.logPci = true;
            actions.resumeEngines = true;
            actions.recoverDisplayPads = true;
            break;
        }
        return actions;
    }
};

}

#endif
