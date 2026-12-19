#include "quit_signal.h"

#include <signal.h>

static volatile sig_atomic_t quitRequested = 0;
static bool quitTaken = false;

void QuitSignal::install() {
    struct sigaction act = {};
    act.sa_handler = +[](int) { quitRequested = 1; };
    sigemptyset(&act.sa_mask);
    // Blocking calls on the thread that takes the signal carry on instead of failing with EINTR.
    act.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &act, nullptr);
}

bool QuitSignal::takeRequest() {
    if(quitTaken || !quitRequested)
        return false;
    quitTaken = true;
    return true;
}
