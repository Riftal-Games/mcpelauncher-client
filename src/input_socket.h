#pragma once

#include <chrono>
#include <deque>
#include <memory>
#include <set>
#include <string>
#include <sys/types.h>
#include <unistd.h>
#include <vector>
#include <game_window.h>
#include "input_command.h"

// Where the socket's input goes: the same functions the window system's own events reach.
class InputTarget {
public:
    struct State {
        int width = 0, height = 0;
        // The game has taken the pointer for mouse look.
        bool look = false;
        // A text field has the focus.
        bool text = false;
    };

    virtual ~InputTarget() = default;

    virtual State state() = 0;

    // False while the client drops keyboard and mouse input in favour of another kind of device.
    virtual bool takesInput() = 0;

    virtual void key(KeyCode key, KeyAction action, int mods) = 0;
    virtual void text(std::string const& text) = 0;
    virtual void button(double x, double y, int button, MouseButtonAction action) = 0;
    virtual void move(double x, double y) = 0;
    virtual void turn(double dx, double dy) = 0;
    virtual void scroll(double x, double y, double dx, double dy) = 0;
};

// A Unix socket through which one program of the same user presses keys and moves the mouse of the game, whether or
// not its window is in front. It has no thread: everything happens in poll().
class InputSocket {
public:
    // Fewer than the 16 motion events that the game activity's library may keep between two frames.
    static constexpr int linesPerPoll = 8;

    // Null when the path breaks a rule or the socket cannot be made, with the reason in error.
    static std::unique_ptr<InputSocket> create(std::string const& path, std::string& error, uid_t allowedPeer = geteuid());

    ~InputSocket();

    // The client's socket, for as long as the process runs. Its file goes when the process ends through exit().
    static bool install(std::string const& path, std::string& error);

    // Null unless the launch asked for the socket.
    static InputSocket* installed();

    // For the ways out that skip exit()'s handlers.
    static void removeInstalled();

    // Takes what the program sent and hands it to the target. Never blocks.
    void poll(InputTarget& target);

    // To be asked about each event of the real keyboard and mouse, on the thread of poll(). Returns whether the game
    // should get it: a key is down for the game from the first of the two that press it to the last that lets go.
    bool onDeviceKey(KeyCode key, KeyAction action);
    bool onDeviceButton(int button, MouseButtonAction action);

private:
    struct Line {
        std::string text;
        bool tooLong;
    };
    struct Held {
        // The key's code, or buttonInput plus the button's number.
        int input;
        std::chrono::steady_clock::time_point since;
    };
    static constexpr int buttonInput = 1024;
    // A program can send and connect faster than the client reads and refuses, so each poll does only so much.
    static constexpr int readsPerPoll = 16;
    static constexpr int acceptsPerPoll = 4;

    // Lets a few log lines through each second and counts the rest, so that a program cannot flood the log.
    class LogLimit {
        std::chrono::steady_clock::time_point start;
        int passed = 0;
        int dropped = 0;

    public:
        bool passes();
    };

    std::string path;
    dev_t device = 0;
    ino_t inode = 0;
    pid_t creator = 0;
    uid_t allowedPeer = 0;
    int listener = -1;

    int client = -1;
    bool ended = false;
    std::deque<Line> lines;
    std::string partial;
    bool skipping = false;
    std::string unsent;

    LogLimit connectionLog;
    LogLimit lineLog;

    std::vector<Held> held;
    std::set<int> deviceHeld;
    // Inputs that went down or up in this poll.
    std::set<int> changed;
    bool hasPointer = false;
    double pointerX = 0, pointerY = 0;

    InputSocket() = default;

    void removeFile();
    void acceptClients();
    void receive();
    void addBytes(const char* data, size_t size);
    void send();
    void runLines(InputTarget& target);
    void endClient(InputTarget& target);

    // Null when the command was delivered, otherwise the reason it was not.
    const char* run(InputCommand const& command, InputTarget& target);
    std::string stateAnswer(InputTarget& target) const;
    const char* press(int input, InputTarget& target);
    const char* release(int input, InputTarget& target);
    void deliver(int input, bool down, InputTarget& target);
    void pointer(InputTarget& target, double& x, double& y) const;
    int modifiers() const;
    bool isHeld(int input) const;
    bool onDevice(int input, bool down);

    static int inputOf(InputCommand const& command);
    static std::string nameOf(int input);
};
