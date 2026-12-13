// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_STANDBY_H
#define TB710FU_STANDBY_H

// The key that put us to sleep may still be held. Wait for release, then
// require two consecutive pressed samples at 20 ms intervals. A failed
// observer transaction cannot be interpreted as a release or a press.
struct Tb710fuWakeFilter {
    bool released;
    bool previousDown;

    bool sample(bool valid, bool down)
    {
        if (!valid) {
            previousDown = false;
            return false;
        }
        if (!down) released = true;
        const bool wake = released && previousDown && down;
        previousDown = released && down;
        return wake;
    }
};

#endif
