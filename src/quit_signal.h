#pragma once

// SIGTERM as a request to quit: the handler records it, and the game's looper acts on it between frames.
class QuitSignal {
public:
    // Call before SDL starts. SDL takes SIGTERM for its own event queue when no handler is set, and nothing in
    // the client reads that queue, so the signal would be dropped.
    static void install();

    // True once, on the first call after SIGTERM arrived.
    static bool takeRequest();
};
