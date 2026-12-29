#pragma once

#include <string>
#include <string_view>
#include <key_mapping.h>

// One line of the input socket's protocol.
struct InputCommand {
    enum class Kind {
        Key,
        Button,
        Move,
        Turn,
        Scroll,
        Text,
        State,
    };
    static constexpr size_t maxLine = 1024;
    static constexpr double maxTurn = 200;
    // WindowCallbacks::onMouseScroll cuts one event off at a whole step.
    static constexpr double maxScroll = 1;

    Kind kind = Kind::State;
    KeyCode key = KeyCode::UNKNOWN;
    // Numbered as WindowCallbacks::onMouseButton takes them.
    int button = 0;
    bool down = false;
    bool hasPoint = false;
    double x = 0, y = 0;
    std::string text;

    // Null when the line is a command. Otherwise the reason it is not, which never quotes the line.
    static const char* parse(std::string_view line, InputCommand& out);

    // Null for a key the protocol has no name for.
    static const char* keyName(KeyCode key);

    static const char* buttonName(int button);
};
