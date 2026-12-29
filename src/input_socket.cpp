#include "input_socket.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#ifdef __APPLE__
#include <sys/acl.h>
#endif
#include <log.h>

static const char* const TAG = "InputSocket";
static InputSocket* installedSocket = nullptr;

static std::string systemError(const char* what) {
    return std::string(what) + ": " + strerror(errno);
}

static bool closeOnExecAndNonBlocking(int fd) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}

// Empty when only the user can put files in the folder, otherwise the reason.
static std::string checkFolder(std::string const& folder) {
    int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if(fd < 0)
        return errno == ELOOP || errno == ENOTDIR ? "its folder is not a folder, or is a link" : systemError("its folder cannot be opened");
    struct stat st;
    std::string error;
    if(fstat(fd, &st) != 0)
        error = systemError("its folder cannot be read");
    else if(st.st_uid != geteuid())
        error = "its folder belongs to another user";
    else if(st.st_mode & (S_IWGRP | S_IWOTH))
        error = "its folder can be written to by others";
#ifdef __APPLE__
    // An access list can let others in whatever the mode says. The "deny" entries macOS sets by itself are fine.
    acl_t acl = error.empty() ? acl_get_fd_np(fd, ACL_TYPE_EXTENDED) : nullptr;
    if(acl != nullptr) {
        acl_entry_t entry;
        for(int id = ACL_FIRST_ENTRY; acl_get_entry(acl, id, &entry) == 0; id = ACL_NEXT_ENTRY) {
            acl_tag_t tag;
            if(acl_get_tag_type(entry, &tag) != 0 || tag != ACL_EXTENDED_DENY)
                error = "its folder has an access list that lets others in";
        }
        acl_free(acl);
    }
#endif
    ::close(fd);
    return error;
}

bool InputSocket::LogLimit::passes() {
    auto now = std::chrono::steady_clock::now();
    if(now - start >= std::chrono::seconds(1)) {
        if(dropped > 0)
            Log::warn(TAG, "%d more messages like the next one were left out", dropped);
        start = now;
        passed = dropped = 0;
    }
    if(passed < 10) {
        passed++;
        return true;
    }
    dropped++;
    return false;
}

std::unique_ptr<InputSocket> InputSocket::create(std::string const& path, std::string& error, uid_t allowedPeer) {
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    if(path.empty() || path[0] != '/') {
        error = "the path is not absolute";
        return nullptr;
    }
    if(path.size() >= sizeof(address.sun_path)) {
        error = "the path is longer than " + std::to_string(sizeof(address.sun_path) - 1) + " bytes";
        return nullptr;
    }
    memcpy(address.sun_path, path.c_str(), path.size() + 1);

    error = checkFolder(path.substr(0, std::max<size_t>(path.rfind('/'), 1)));
    if(!error.empty())
        return nullptr;
    struct stat st;
    if(lstat(path.c_str(), &st) == 0) {
        error = "the path exists already";
        return nullptr;
    }

    std::unique_ptr<InputSocket> result(new InputSocket());
    result->allowedPeer = allowedPeer;
    result->listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if(result->listener < 0 || !closeOnExecAndNonBlocking(result->listener)) {
        error = systemError("no socket");
        return nullptr;
    }
#ifdef SO_NOSIGPIPE
    // Connections inherit it. It cannot be set on one whose program has left before accept().
    int on = 1;
    setsockopt(result->listener, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    // macOS has no other way to give a socket its mode at birth: fchmod fails on one, and chmod comes too late.
    auto oldMask = umask(S_IXUSR | S_IRWXG | S_IRWXO);
    int bound = ::bind(result->listener, (sockaddr*)&address, sizeof(address));
    int bindError = errno;
    umask(oldMask);
    if(bound != 0) {
        errno = bindError;
        error = errno == EADDRINUSE ? "the path exists already" : systemError("the socket cannot be created there");
        return nullptr;
    }
    if(lstat(path.c_str(), &st) != 0) {
        error = systemError("the socket is gone");
        return nullptr;
    }
    // With these set the destructor removes the file.
    result->path = path;
    result->device = st.st_dev;
    result->inode = st.st_ino;
    result->creator = getpid();
    if(!S_ISSOCK(st.st_mode) || (st.st_mode & 07777) != (S_IRUSR | S_IWUSR) || st.st_uid != geteuid()) {
        error = "the socket did not come out as the user's own";
        return nullptr;
    }
    if(::listen(result->listener, 8) != 0) {
        error = systemError("the socket does not listen");
        return nullptr;
    }
    return result;
}

InputSocket::~InputSocket() {
    removeFile();
    if(client >= 0)
        ::close(client);
    if(listener >= 0)
        ::close(listener);
}

void InputSocket::removeFile() {
    struct stat st;
    // A child of fork() that ends is not the client ending, and another file may have taken the path.
    if(!path.empty() && getpid() == creator && lstat(path.c_str(), &st) == 0 && st.st_dev == device && st.st_ino == inode)
        unlink(path.c_str());
}

bool InputSocket::install(std::string const& path, std::string& error) {
    // Never destroyed: the game's threads may still be running while the process exits.
    installedSocket = create(path, error).release();
    if(installedSocket == nullptr)
        return false;
    atexit(removeInstalled);
    return true;
}

InputSocket* InputSocket::installed() {
    return installedSocket;
}

void InputSocket::removeInstalled() {
    if(installedSocket != nullptr)
        installedSocket->removeFile();
}

void InputSocket::poll(InputTarget& target) {
    changed.clear();
    if(client >= 0) {
        receive();
        runLines(target);
        // An input that changed in this poll stays as it is until the next one, as in runLines.
        if(ended && lines.empty() && changed.empty())
            endClient(target);
    }
    acceptClients();
}

void InputSocket::acceptClients() {
    // The next program waits while the last one's inputs are being let go.
    for(int i = 0; i < acceptsPerPoll && !ended; i++) {
        int fd = ::accept(listener, nullptr, nullptr);
        if(fd < 0)
            return;
        uid_t uid;
        gid_t gid;
        if(getpeereid(fd, &uid, &gid) != 0 || uid != allowedPeer) {
            if(connectionLog.passes())
                Log::warn(TAG, "Refused a program of another user");
            ::close(fd);
        } else if(client >= 0) {
            if(connectionLog.passes())
                Log::warn(TAG, "Refused a second program");
            ::close(fd);
        } else if(!closeOnExecAndNonBlocking(fd)) {
            ::close(fd);
        } else {
            if(connectionLog.passes())
                Log::info(TAG, "A program connected");
            client = fd;
        }
    }
}

void InputSocket::receive() {
    char buffer[4096];
    // What stays unread waits in the system's buffer, which stops a sender that is ahead of the game.
    for(int i = 0; i < readsPerPoll && !ended && lines.size() < 256; i++) {
        auto count = ::recv(client, buffer, sizeof(buffer), 0);
        if(count > 0)
            addBytes(buffer, (size_t)count);
        else if(count == 0 || (errno != EAGAIN && errno != EINTR))
            ended = true;
        else
            return;
    }
}

void InputSocket::addBytes(const char* data, size_t size) {
    for(size_t i = 0; i < size; i++) {
        if(data[i] == '\n') {
            if(!skipping)
                lines.push_back({partial, false});
            partial.clear();
            skipping = false;
        } else if(!skipping) {
            partial += data[i];
            if(partial.size() > InputCommand::maxLine) {
                lines.push_back({"", true});
                skipping = true;
            }
        }
    }
}

void InputSocket::send() {
    while(!unsent.empty()) {
        auto count = ::send(client, unsent.data(), unsent.size(), 0);
        if(count > 0) {
            unsent.erase(0, (size_t)count);
        } else if(errno == EAGAIN) {
            return;
        } else if(errno != EINTR) {
            // Nobody is there to read the answers, so nobody is steering: the lines that are left are dropped.
            ended = true;
            lines.clear();
            unsent.clear();
        }
    }
}

void InputSocket::runLines(InputTarget& target) {
    send();
    for(int i = 0; i < linesPerPoll && !lines.empty() && unsent.empty(); i++) {
        InputCommand command;
        const char* error = lines.front().tooLong ? "the line is longer than 1024 bytes" : InputCommand::parse(lines.front().text, command);
        std::string answer = "ok";
        if(error != nullptr) {
            if(lineLog.passes())
                Log::warn(TAG, "Refused a line: %s", error);
        } else if(command.kind == InputCommand::Kind::State) {
            answer = stateAnswer(target);
        } else {
            // A press and its release in one poll could both reach the game between two looks at the key.
            bool holds = command.kind == InputCommand::Kind::Key || command.kind == InputCommand::Kind::Button;
            if(holds && changed.count(inputOf(command)))
                return;
            error = target.takesInput() ? run(command, target) : "the game is taking another kind of input";
            if(error != nullptr && lineLog.passes())
                Log::warn(TAG, "Did not deliver a line: %s", error);
        }
        lines.pop_front();
        unsent = (error != nullptr ? std::string("err ") + error : answer) + "\n";
        send();
    }
}

void InputSocket::endClient(InputTarget& target) {
    if(!held.empty() && !target.takesInput())
        return;
    if(connectionLog.passes())
        Log::info(TAG, "The program disconnected");
    // The last one pressed goes first, so that a modifier outlasts the key it was held for.
    while(!held.empty())
        release(held.back().input, target);
    ::close(client);
    client = -1;
    ended = false;
    partial.clear();
    skipping = false;
    unsent.clear();
    hasPointer = false;
}

const char* InputSocket::run(InputCommand const& command, InputTarget& target) {
    auto state = target.state();
    if(command.hasPoint && (command.x < 0 || command.y < 0 || command.x >= state.width || command.y >= state.height))
        return "the point is outside the window";
    switch(command.kind) {
    case InputCommand::Kind::Key:
        return command.down ? press(inputOf(command), target) : release(inputOf(command), target);
    case InputCommand::Kind::Button:
        if(command.hasPoint && isHeld(inputOf(command)) != command.down) {
            hasPointer = true;
            pointerX = command.x;
            pointerY = command.y;
            // A real pointer passes over a menu's button before it presses it. In mouse look it has no place.
            if(!state.look)
                target.move(command.x, command.y);
        }
        return command.down ? press(inputOf(command), target) : release(inputOf(command), target);
    case InputCommand::Kind::Move:
        if(state.look)
            return "the game has the pointer for mouse look, which takes turn";
        hasPointer = true;
        pointerX = command.x;
        pointerY = command.y;
        target.move(command.x, command.y);
        Log::info(TAG, "move %g %g", command.x, command.y);
        return nullptr;
    case InputCommand::Kind::Turn:
        if(!state.look)
            return "the game has not taken the pointer for mouse look, so it takes move";
        target.turn(command.x, command.y);
        Log::info(TAG, "turn %g %g", command.x, command.y);
        return nullptr;
    case InputCommand::Kind::Scroll: {
        double x, y;
        pointer(target, x, y);
        target.scroll(x, y, command.x, command.y);
        Log::info(TAG, "scroll %g %g", command.x, command.y);
        return nullptr;
    }
    case InputCommand::Kind::Text:
        if(!state.text)
            return "no text field has the focus";
        target.text(command.text);
        Log::info(TAG, "text of %zu bytes", command.text.size());
        return nullptr;
    case InputCommand::Kind::State:
        break;
    }
    return nullptr;
}

std::string InputSocket::stateAnswer(InputTarget& target) const {
    auto state = target.state();
    std::string answer = "ok size=" + std::to_string(state.width) + "x" + std::to_string(state.height) +
                         " look=" + (state.look ? "1" : "0") + " text=" + (state.text ? "1" : "0") + " held=";
    for(size_t i = 0; i < held.size(); i++)
        answer += (i == 0 ? "" : ",") + nameOf(held[i].input);
    return answer;
}

const char* InputSocket::press(int input, InputTarget& target) {
    if(isHeld(input))
        return "it is held already";
    held.push_back({input, std::chrono::steady_clock::now()});
    changed.insert(input);
    bool byPerson = deviceHeld.count(input);
    if(!byPerson)
        deliver(input, true, target);
    Log::info(TAG, "%s down%s", nameOf(input).c_str(), byPerson ? ", which the person holds already" : "");
    return nullptr;
}

const char* InputSocket::release(int input, InputTarget& target) {
    auto entry = std::find_if(held.begin(), held.end(), [&](Held const& h) { return h.input == input; });
    if(entry == held.end())
        return "it is not held";
    auto time = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - entry->since);
    held.erase(entry);
    changed.insert(input);
    bool byPerson = deviceHeld.count(input);
    if(!byPerson)
        deliver(input, false, target);
    Log::info(TAG, "%s up after %lld ms%s", nameOf(input).c_str(), (long long)time.count(), byPerson ? ", but the person still holds it" : "");
    return nullptr;
}

void InputSocket::deliver(int input, bool down, InputTarget& target) {
    if(input >= buttonInput) {
        double x, y;
        pointer(target, x, y);
        target.button(x, y, input - buttonInput, down ? MouseButtonAction::PRESS : MouseButtonAction::RELEASE);
        return;
    }
    auto key = (KeyCode)input;
    if(down) {
        // The window reports these three as text as well, which is all that a text field listens to.
        if(key == KeyCode::BACKSPACE)
            target.text("\x08");
        else if(key == KeyCode::DELETE)
            target.text("\x7f");
        else if(key == KeyCode::ENTER)
            target.text("\n");
    }
    target.key(key, down ? KeyAction::PRESS : KeyAction::RELEASE, modifiers());
}

void InputSocket::pointer(InputTarget& target, double& x, double& y) const {
    x = pointerX;
    y = pointerY;
    if(!hasPointer) {
        auto state = target.state();
        x = state.width / 2.0;
        y = state.height / 2.0;
    }
}

int InputSocket::modifiers() const {
    return (isHeld((int)KeyCode::LEFT_SHIFT) ? KEY_MOD_SHIFT : 0) |
           (isHeld((int)KeyCode::LEFT_CTRL) ? KEY_MOD_CTRL : 0) |
           (isHeld((int)KeyCode::LEFT_ALT) ? KEY_MOD_ALT : 0);
}

bool InputSocket::isHeld(int input) const {
    return std::any_of(held.begin(), held.end(), [&](Held const& h) { return h.input == input; });
}

bool InputSocket::onDevice(int input, bool down) {
    if(down)
        deviceHeld.insert(input);
    else
        deviceHeld.erase(input);
    return !isHeld(input);
}

bool InputSocket::onDeviceKey(KeyCode key, KeyAction action) {
    // A repeat moves the caret of a text field and changes no key.
    return action == KeyAction::REPEAT || onDevice((int)key, action == KeyAction::PRESS);
}

bool InputSocket::onDeviceButton(int button, MouseButtonAction action) {
    return onDevice(buttonInput + button, action == MouseButtonAction::PRESS);
}

int InputSocket::inputOf(InputCommand const& command) {
    return command.kind == InputCommand::Kind::Button ? buttonInput + command.button : (int)command.key;
}

std::string InputSocket::nameOf(int input) {
    if(input >= buttonInput)
        return std::string("button-") + InputCommand::buttonName(input - buttonInput);
    return InputCommand::keyName((KeyCode)input);
}
