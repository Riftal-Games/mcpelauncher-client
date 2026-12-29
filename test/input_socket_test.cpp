// Tests of the input socket against real sockets and files in a temporary folder. Nothing of the game is started.

#include "../src/input_socket.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <utility>
#ifdef __APPLE__
#include <sys/acl.h>
#endif

static int failures = 0;
static std::string root;
static int originalStdout = -1;

#define CHECK(condition)                                                                        \
    do {                                                                                        \
        if(!(condition)) {                                                                      \
            failures++;                                                                         \
            dprintf(originalStdout, "  FAILED %s:%d: %s\n", __FILE_NAME__, __LINE__, #condition); \
        }                                                                                       \
    } while(false)

#define CHECK_EQ(actual, expected)                                                                                                     \
    do {                                                                                                                               \
        std::string a = (actual), e = (expected);                                                                                      \
        if(a != e) {                                                                                                                   \
            failures++;                                                                                                                \
            dprintf(originalStdout, "  FAILED %s:%d: %s\n    is       %s\n    expected %s\n", __FILE_NAME__, __LINE__, #actual, a.c_str(), e.c_str()); \
        }                                                                                                                              \
    } while(false)

// Writes down what reaches the game.
class Recorder : public InputTarget {
public:
    State now{1280, 720, false, false};
    bool takes = true;
    std::string seen;

    State state() override { return now; }
    bool takesInput() override { return takes; }
    void key(KeyCode key, KeyAction action, int mods) override {
        add("key " + std::to_string((int)key) + (action == KeyAction::PRESS ? " press" : action == KeyAction::RELEASE ? " release" : " repeat") + " mods " + std::to_string(mods));
    }
    void text(std::string const& text) override { add("text [" + text + "]"); }
    void button(double x, double y, int button, MouseButtonAction action) override {
        add("button " + std::to_string(button) + (action == MouseButtonAction::PRESS ? " press" : " release") + at(x, y));
    }
    void move(double x, double y) override { add("move" + at(x, y)); }
    void turn(double dx, double dy) override { add("turn" + at(dx, dy)); }
    void scroll(double x, double y, double dx, double dy) override { add("scroll" + at(x, y) + at(dx, dy)); }

    std::string take() { return std::exchange(seen, ""); }

private:
    void add(std::string const& event) { seen += (seen.empty() ? "" : "; ") + event; }
    static std::string at(double x, double y) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), " %g,%g", x, y);
        return buffer;
    }
};

class Client {
public:
    int fd = -1;

    explicit Client(std::string const& path) {
        sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        strlcpy(address.sun_path, path.c_str(), sizeof(address.sun_path));
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
        if(connect(fd, (sockaddr*)&address, sizeof(address)) != 0)
            close();
        else
            fcntl(fd, F_SETFL, O_NONBLOCK);
    }
    ~Client() { close(); }
    void close() {
        if(fd >= 0)
            ::close(fd);
        fd = -1;
    }
    void send(std::string const& data) { CHECK(::send(fd, data.data(), data.size(), 0) == (ssize_t)data.size()); }
    std::string receive() {
        std::string result;
        char buffer[4096];
        for(ssize_t count; (count = recv(fd, buffer, sizeof(buffer), 0)) > 0;)
            result.append(buffer, (size_t)count);
        return result;
    }
    bool isClosedByPeer() {
        char byte;
        return recv(fd, &byte, 1, 0) == 0;
    }
};

struct Session {
    std::string path = root + "/s";
    std::string error;
    std::unique_ptr<InputSocket> socket = InputSocket::create(path, error);
    Recorder game;

    Session() { CHECK_EQ(error, ""); }

    void poll(int times = 1) {
        for(int i = 0; i < times; i++)
            socket->poll(game);
    }
    // One line, polled until the game has had time for it.
    std::string ask(Client& client, std::string const& line) {
        client.send(line + "\n");
        poll();
        return client.receive();
    }
};

static std::string createError(std::string const& path) {
    std::string error;
    auto socket = InputSocket::create(path, error);
    CHECK((socket == nullptr) == !error.empty());
    return error;
}

static bool exists(std::string const& path) {
    struct stat st;
    return lstat(path.c_str(), &st) == 0;
}

static std::string logText() {
    fflush(stdout);
    std::ifstream file(root + "/log");
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

static std::string parseError(std::string const& line) {
    InputCommand command;
    auto error = InputCommand::parse(line, command);
    return error == nullptr ? "" : error;
}

static void parserTakesEveryCommand() {
    InputCommand c;
    CHECK(!InputCommand::parse("key down w", c) && c.kind == InputCommand::Kind::Key && c.down && c.key == KeyCode::W);
    CHECK(!InputCommand::parse("key up f12", c) && !c.down && c.key == KeyCode::FN12);
    CHECK(!InputCommand::parse("button down left", c) && c.kind == InputCommand::Kind::Button && c.button == 1 && c.down && !c.hasPoint);
    CHECK(!InputCommand::parse("button up right 3 4.5", c) && c.button == 2 && !c.down && c.hasPoint && c.x == 3 && c.y == 4.5);
    CHECK(!InputCommand::parse("button down middle", c) && c.button == 3);
    CHECK(!InputCommand::parse("move 10 20", c) && c.kind == InputCommand::Kind::Move && c.x == 10 && c.y == 20);
    CHECK(!InputCommand::parse("turn -200 199.25", c) && c.kind == InputCommand::Kind::Turn && c.x == -200 && c.y == 199.25);
    CHECK(!InputCommand::parse("scroll 0 -1", c) && c.kind == InputCommand::Kind::Scroll && c.x == 0 && c.y == -1);
    CHECK(!InputCommand::parse("text  a  b ", c) && c.kind == InputCommand::Kind::Text && c.text == " a  b ");
    CHECK(!InputCommand::parse("text gr\xC3\xBC\xC3\x9F \xF0\x9F\x99\x82", c) && c.text == "gr\xC3\xBC\xC3\x9F \xF0\x9F\x99\x82");
    CHECK(!InputCommand::parse("state", c) && c.kind == InputCommand::Kind::State);
    CHECK_EQ(parseError("text " + std::string(1019, 'x')), "");
}

static void parserRefusesBadLines() {
    for(auto line : {"", " ", "jump", "KEY down w", "key", "key w", "key down", "key down W", "key down w ", "key  down w", "key down w x",
                     "key press w", "key down command", "key down numpad-1", "button down", "button down fourth", "button down left 1", "button down left 1 2 3",
                     "move", "move 1", "move 1 2 3", "move a b", "move nan 1", "move inf 1", "move 1e3 1", "move 0x1 1", "move 1. 1", "move .5 1",
                     "move 1.2.3 1", "move + 1", "move - 1", "move 1,5 1", "move 1234567890123 1", "turn 201 0", "turn 0 -200.5", "turn 1", "scroll 1.5 0",
                     "scroll 0", "text", "text ", "state now", "state "})
        CHECK(!parseError(line).empty() || (dprintf(originalStdout, "  accepted: [%s]\n", line), false));
    CHECK(!parseError("text " + std::string(1020, 'x')).empty());
    CHECK(!parseError("text a\rb").empty());
    CHECK(!parseError("text a\x08").empty());
    CHECK(!parseError("text a\x7f").empty());
    CHECK(!parseError(std::string("text a\0b", 8)).empty());
    for(auto bad : {"\x80", "\xC3", "\xC0\xAF", "\xE0\x80\xAF", "\xED\xA0\x80", "\xF0\x80\x80\xAF", "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xE2\x82"})
        CHECK(!parseError(std::string("text ") + bad).empty());
}

static void everyKeyNameIsItsOwn() {
    std::string names;
    std::set<int> codes;
    int count = 0;
    for(int code = 0; code < 512; code++) {
        auto name = InputCommand::keyName((KeyCode)code);
        if(name == nullptr)
            continue;
        InputCommand c;
        CHECK(!InputCommand::parse(std::string("key down ") + name, c) && c.key == (KeyCode)code);
        names += std::string(names.empty() ? "" : " ") + name;
        count++;
    }
    CHECK(count == 72);
    dprintf(originalStdout, "  %d key names: %s\n", count, names.c_str());
    // The command key would hand the clipboard of the person at the Mac to the program.
    CHECK(InputCommand::keyName(KeyCode::LEFT_SUPER) == nullptr && InputCommand::keyName(KeyCode::RIGHT_SUPER) == nullptr);
}

static void theSocketIsOwnerOnlyWhateverTheUmask() {
    for(mode_t mask : {0000, 0022, 0077, 0277}) {
        auto old = umask(mask);
        std::string error;
        auto socket = InputSocket::create(root + "/s", error);
        CHECK(umask(old) == mask);
        struct stat st = {};
        CHECK_EQ(error, "");
        CHECK(lstat((root + "/s").c_str(), &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 07777) == 0600);
    }
}

static void thePathHasToBeSafe() {
    CHECK_EQ(createError(""), "the path is not absolute");
    CHECK_EQ(createError("s"), "the path is not absolute");
    CHECK_EQ(createError("/" + std::string(103, 'x')), "the path is longer than 103 bytes");
    CHECK_EQ(createError(root + "/none/s"), "its folder cannot be opened: No such file or directory");
    // Somebody else's folder, whoever runs this: root owns it.
    CHECK_EQ(createError("/usr/s"), "its folder belongs to another user");

    auto folder = root + "/folder";
    mkdir(folder.c_str(), 0700);
    for(mode_t mode : {0720, 0702, 0777, 01777}) {
        chmod(folder.c_str(), mode);
        CHECK_EQ(createError(folder + "/s"), "its folder can be written to by others");
    }
    chmod(folder.c_str(), 0755);
    CHECK_EQ(createError(folder + "/s"), "");

    symlink(folder.c_str(), (root + "/link").c_str());
    CHECK_EQ(createError(root + "/link/s"), "its folder is not a folder, or is a link");
    unlink((root + "/link").c_str());

    std::ofstream(folder + "/file") << "kept";
    CHECK_EQ(createError(folder + "/file"), "the path exists already");
    symlink("nowhere", (folder + "/dangling").c_str());
    CHECK_EQ(createError(folder + "/dangling"), "the path exists already");
    CHECK(exists(folder + "/file") && exists(folder + "/dangling"));
    unlink((folder + "/file").c_str());
    unlink((folder + "/dangling").c_str());

    std::string error;
    auto first = InputSocket::create(folder + "/s", error);
    CHECK_EQ(createError(folder + "/s"), "the path exists already");
    CHECK(exists(folder + "/s"));
}

#ifdef __APPLE__
static void anAccessListCountsToo() {
    auto folder = root + "/listed";
    mkdir(folder.c_str(), 0700);
    // As macOS sets on the folders of a home folder.
    auto deny = acl_from_text("!#acl 1\ngroup:ABCDEFAB-CDEF-ABCD-EFAB-CDEF0000000C:everyone:12:deny:delete\n");
    CHECK(deny != nullptr && acl_set_file(folder.c_str(), ACL_TYPE_EXTENDED, deny) == 0);
    CHECK_EQ(createError(folder + "/s"), "");
    auto allow = acl_from_text("!#acl 1\ngroup:ABCDEFAB-CDEF-ABCD-EFAB-CDEF0000000C:everyone:12:allow:write\n");
    CHECK(allow != nullptr && acl_set_file(folder.c_str(), ACL_TYPE_EXTENDED, allow) == 0);
    CHECK_EQ(createError(folder + "/s"), "its folder has an access list that lets others in");
    acl_free(deny);
    acl_free(allow);
}
#endif

static void theFileGoesWithTheSocketAndOnlyThen() {
    auto path = root + "/s";
    std::string error;
    auto socket = InputSocket::create(path, error);
    CHECK(exists(path));
    // The client forks to open a link or a sign-in window; the child's end is not the client's.
    if(fork() == 0) {
        socket.reset();
        _Exit(0);
    }
    wait(nullptr);
    CHECK(exists(path));
    unlink(path.c_str());
    std::ofstream(path) << "somebody else's";
    socket.reset();
    CHECK(exists(path));
    unlink(path.c_str());
}

static void everyOrdinaryExitRemovesTheFile() {
    auto path = root + "/s";
    auto run = [&](std::function<void()> leave) {
        if(fork() == 0) {
            std::string error;
            if(!InputSocket::install(path, error) || !exists(path))
                _Exit(9);
            leave();
        }
        int status = 0;
        wait(&status);
        CHECK(WIFSIGNALED(status) || WEXITSTATUS(status) == 3);
        return exists(path);
    };
    CHECK(!run([] { exit(3); }));
    CHECK(!run([] {
        InputSocket::removeInstalled();
        _Exit(3);
    }));
    // A crash leaves it, and the next launch then refuses the path.
    CHECK(run([] { kill(getpid(), SIGKILL); }));
    CHECK_EQ(createError(path), "the path exists already");
    unlink(path.c_str());
}

static void nothingIsInstalledUntilItIsAskedFor() {
    CHECK(InputSocket::installed() == nullptr);
    InputSocket::removeInstalled();
}

static void theSocketIsNotPassedOnToOtherPrograms() {
    Session s;
    Client client(s.path);
    s.poll();
    int sockets = 0;
    for(int fd = 3; fd < 64; fd++) {
        struct stat st;
        if(fd == client.fd || fstat(fd, &st) != 0 || !S_ISSOCK(st.st_mode))
            continue;
        sockets++;
        CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
        CHECK(fcntl(fd, F_GETFL) & O_NONBLOCK);
        sockaddr_storage address;
        socklen_t length = sizeof(address);
        CHECK(getsockname(fd, (sockaddr*)&address, &length) == 0 && address.ss_family == AF_UNIX);
    }
    CHECK(sockets == 2);
}

static void anotherUsersProgramIsRefused() {
    std::string error;
    Recorder game;
    // The peer is this user, so the socket is told to expect somebody else.
    auto socket = InputSocket::create(root + "/s", error, geteuid() + 1);
    Client client(root + "/s");
    client.send("key down w\n");
    socket->poll(game);
    socket->poll(game);
    CHECK_EQ(game.take(), "");
    CHECK(client.isClosedByPeer());
}

static void inputsReachTheGameInOrder() {
    Session s;
    Client c(s.path);
    s.poll();
    s.game.now.look = true;
    c.send("key down shift\nkey down w\nturn 5 -3\nbutton down left\nstate\n");
    s.poll();
    CHECK_EQ(s.game.take(), "key 16 press mods 1; key 87 press mods 1; turn 5,-3; button 1 press 640,360");
    CHECK_EQ(c.receive(), "ok\nok\nok\nok\nok size=1280x720 look=1 text=0 held=shift,w,button-left\n");
    c.send("button up left\nkey up shift\nkey up w\nscroll 0 -1\nstate\n");
    s.poll();
    CHECK_EQ(s.game.take(), "button 1 release 640,360; key 16 release mods 0; key 87 release mods 0; scroll 640,360 0,-1");
    CHECK_EQ(c.receive(), "ok\nok\nok\nok\nok size=1280x720 look=1 text=0 held=\n");
}

static void menusTakeThePointer() {
    Session s;
    Client c(s.path);
    s.poll();
    CHECK_EQ(s.ask(c, "move 10 20.5"), "ok\n");
    CHECK_EQ(s.game.take(), "move 10,20.5");
    CHECK_EQ(s.ask(c, "button down left"), "ok\n");
    CHECK_EQ(s.game.take(), "button 1 press 10,20.5");
    CHECK_EQ(s.ask(c, "button up left 30 40"), "ok\n");
    CHECK_EQ(s.game.take(), "move 30,40; button 1 release 30,40");
    CHECK_EQ(s.ask(c, "move 1280 5"), "err the point is outside the window\n");
    CHECK_EQ(s.ask(c, "move 5 720"), "err the point is outside the window\n");
    CHECK_EQ(s.ask(c, "button down left -1 5"), "err the point is outside the window\n");
    CHECK_EQ(s.ask(c, "turn 5 5"), "err the game has not taken the pointer for mouse look, so it takes move\n");
    CHECK_EQ(s.ask(c, "move 1279.5 719.5"), "ok\n");
    CHECK_EQ(s.game.take(), "move 1279.5,719.5");
    s.game.now.look = true;
    CHECK_EQ(s.ask(c, "move 5 5"), "err the game has the pointer for mouse look, which takes turn\n");
    CHECK_EQ(s.game.take(), "");
    CHECK_EQ(s.ask(c, "button down right 5 5"), "ok\n");
    CHECK_EQ(s.game.take(), "button 2 press 5,5");
}

static void aTapLastsOverAPoll() {
    Session s;
    Client c(s.path);
    s.poll();
    c.send("key down e\nkey up e\nkey down e\n");
    s.poll();
    CHECK_EQ(s.game.take(), "key 69 press mods 0");
    s.poll();
    CHECK_EQ(s.game.take(), "key 69 release mods 0");
    s.poll();
    CHECK_EQ(s.game.take(), "key 69 press mods 0");
    CHECK_EQ(c.receive(), "ok\nok\nok\n");
}

static void aPollDeliversOnlySoMuch() {
    Session s;
    Client c(s.path);
    s.poll();
    s.game.now.look = true;
    std::string lines;
    for(int i = 0; i < 20; i++)
        lines += "turn 1 0\n";
    c.send(lines);
    s.poll();
    CHECK(c.receive().size() == 8 * 3);
    s.poll(2);
    CHECK(c.receive().size() == 12 * 3);
}

static void badLinesChangeNothing() {
    Session s;
    Client c(s.path);
    s.poll();
    CHECK_EQ(s.ask(c, "key down w"), "ok\n");
    s.game.take();
    CHECK_EQ(s.ask(c, "key down w"), "err it is held already\n");
    CHECK_EQ(s.ask(c, "button up left 5 5"), "err it is not held\n");
    CHECK_EQ(s.ask(c, "key up q"), "err it is not held\n");
    CHECK_EQ(s.ask(c, "key down hyper"), "err unknown key name\n");
    CHECK_EQ(s.ask(c, "dance"), "err unknown command\n");
    CHECK_EQ(s.ask(c, ""), "err the line is empty\n");
    CHECK_EQ(s.ask(c, "text hello"), "err no text field has the focus\n");
    CHECK_EQ(s.game.take(), "");
    CHECK_EQ(s.ask(c, "state"), "ok size=1280x720 look=0 text=0 held=w\n");
}

static void anOverLongLineIsRefusedOnce() {
    Session s;
    Client c(s.path);
    s.poll();
    s.game.now.text = true;
    c.send("text " + std::string(5000, 'x'));
    s.poll();
    CHECK_EQ(c.receive(), "err the line is longer than 1024 bytes\n");
    c.send("key down w\nkey down s\n");
    s.poll();
    CHECK_EQ(c.receive(), "ok\n");
    CHECK_EQ(s.game.take(), "key 83 press mods 0");
    CHECK_EQ(s.ask(c, "text " + std::string(1019, 'x')), "ok\n");
}

static void linesMayArriveInPieces() {
    Session s;
    Client c(s.path);
    s.poll();
    c.send("key do");
    s.poll();
    CHECK_EQ(c.receive(), "");
    CHECK_EQ(s.ask(c, "wn w"), "ok\n");
    CHECK_EQ(s.game.take(), "key 87 press mods 0");
}

static void editingKeysReachATextField() {
    Session s;
    Client c(s.path);
    s.poll();
    s.game.now.text = true;
    CHECK_EQ(s.ask(c, "text hi you"), "ok\n");
    c.send("key down backspace\nkey down delete\nkey down enter\nkey down a\nstate\n");
    s.poll();
    CHECK_EQ(s.game.take(), "text [hi you]; text [\x08]; key 8 press mods 0; text [\x7f]; key 46 press mods 0; text [\n]; key 13 press mods 0; key 65 press mods 0");
    CHECK_EQ(c.receive(), "ok\nok\nok\nok\nok size=1280x720 look=0 text=1 held=backspace,delete,enter,a\n");
}

static void aSecondProgramIsClosedAtOnce() {
    Session s;
    Client first(s.path);
    s.poll();
    CHECK_EQ(s.ask(first, "key down w"), "ok\n");
    Client second(s.path);
    second.send("key up w\nkey down s\n");
    s.poll();
    CHECK(second.isClosedByPeer());
    s.poll(3);
    CHECK_EQ(s.game.take(), "key 87 press mods 0");
    CHECK_EQ(s.ask(first, "state"), "ok size=1280x720 look=0 text=0 held=w\n");
}

static void theEndOfAConnectionReleasesEverything() {
    Session s;
    {
        Client c(s.path);
        s.poll();
        c.send("key down ctrl\nkey down w\nbutton down left\n");
        s.poll();
        s.game.take();
    }
    s.poll();
    CHECK_EQ(s.game.take(), "button 1 release 640,360; key 87 release mods 2; key 17 release mods 0");
    // The place is free again, and nothing of the last connection is left.
    Client next(s.path);
    s.poll();
    CHECK_EQ(s.ask(next, "state"), "ok size=1280x720 look=0 text=0 held=\n");
}

static void aProgramThatDiesMidwayReleasesToo() {
    Session s;
    Client c(s.path);
    s.poll();
    std::string lines = "key down w\n";
    for(int i = 0; i < 100; i++)
        lines += "key down s\nkey up s\n";
    c.send(lines + "key down");
    c.close();
    s.poll(4);
    // The first answer finds nobody, which drops the other lines.
    CHECK_EQ(s.game.take(), "key 87 press mods 0; key 87 release mods 0");
}

static void aProgramMayStopSendingAndStillReadItsAnswers() {
    Session s;
    Client c(s.path);
    s.poll();
    c.send("key down w\nstate\n");
    shutdown(c.fd, SHUT_WR);
    s.poll(3);
    CHECK_EQ(c.receive(), "ok\nok size=1280x720 look=0 text=0 held=w\n");
    CHECK_EQ(s.game.take(), "key 87 press mods 0; key 87 release mods 0");
    CHECK(c.isClosedByPeer());
}

static void anotherKindOfInputIsNotTalkedOver() {
    Session s;
    Client c(s.path);
    s.poll();
    CHECK_EQ(s.ask(c, "key down w"), "ok\n");
    s.game.take();
    s.game.takes = false;
    CHECK_EQ(s.ask(c, "key up w"), "err the game is taking another kind of input\n");
    c.close();
    s.poll(3);
    CHECK_EQ(s.game.take(), "");
    s.game.takes = true;
    s.poll();
    CHECK_EQ(s.game.take(), "key 87 release mods 0");
}

// Runs a test in a process of its own, which can be ended when poll() never comes back.
static void inItsOwnProcess(std::function<void()> test) {
    pid_t child = fork();
    if(child == 0) {
        failures = 0;
        test();
        fflush(stdout);
        _Exit(failures == 0 ? 0 : 1);
    }
    int status = 0;
    int waits = 0;
    while(waitpid(child, &status, WNOHANG) != child) {
        usleep(10 * 1000);
        if(++waits == 1000) {
            dprintf(originalStdout, "  FAILED: not finished after 10 s\n");
            kill(child, SIGKILL);
        }
    }
    if(WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return;
    failures++;
    if(WIFSIGNALED(status) && waits < 1000)
        dprintf(originalStdout, "  FAILED: ended by signal %d\n", WTERMSIG(status));
    unlink((root + "/s").c_str());
}

static void aProgramMayLeaveBeforeItIsSeen() {
    // Answering one that is gone must not end the client with SIGPIPE.
    inItsOwnProcess([] {
        Session s;
        {
            Client c(s.path);
            c.send("state\nkey down w\n");
        }
        s.poll(3);
        CHECK_EQ(s.game.take(), "");
        Client next(s.path);
        s.poll();
        CHECK_EQ(s.ask(next, "state"), "ok size=1280x720 look=0 text=0 held=\n");
    });
}

// Polls for a second as a game at 120 frames would, and returns the longest time that one poll took.
static double pollForASecond(Session& s, std::function<void(int)> between) {
    double worst = 0;
    for(int i = 0; i < 120; i++) {
        auto start = std::chrono::steady_clock::now();
        s.poll();
        worst = std::max(worst, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        between(i);
        usleep(8 * 1000);
    }
    return worst;
}

static size_t logLines() {
    auto log = logText();
    return (size_t)std::count(log.begin(), log.end(), '\n');
}

static void anEndlessStreamDoesNotHoldUpTheGame(const char* what, std::string const& data, size_t mostLogLines) {
    inItsOwnProcess([&] {
        Session s;
        Client c(s.path);
        s.poll();
        CHECK_EQ(s.ask(c, "key down w"), "ok\n");
        s.game.take();
        int size = 4 * 1024 * 1024;
        setsockopt(c.fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        fcntl(c.fd, F_SETFL, 0);
        std::atomic<bool> stop{false};
        std::thread sender([&] {
            while(!stop && ::send(c.fd, data.data(), data.size(), 0) > 0) {
            }
        });
        std::thread reader([&] {
            char buffer[4096];
            while(!stop && recv(c.fd, buffer, sizeof(buffer), 0) > 0) {
            }
        });
        usleep(50 * 1000);
        double worst = pollForASecond(s, [](int) {});
        CHECK(worst < 100);
        dprintf(originalStdout, "  %s: the longest poll took %.2f ms\n", what, worst);
        CHECK_EQ(s.game.take(), "");
        CHECK(!s.socket->onDeviceKey(KeyCode::W, KeyAction::RELEASE));
        stop = true;
        shutdown(c.fd, SHUT_RDWR);
        sender.join();
        reader.join();
        c.close();
        // The system may still hold megabytes of the stream. A second of play is enough for them.
        for(int i = 0; i < 120 && s.game.seen.empty(); i++)
            s.poll();
        CHECK_EQ(s.game.take(), "key 87 release mods 0");
        CHECK(logLines() <= mostLogLines);
    });
}

static void aLineWithoutAnEndDoesNotHoldUpTheGame() {
    anEndlessStreamDoesNotHoldUpTheGame("a line without an end", std::string(64 * 1024, 'x'), 10);
}

static void aStreamOfBadLinesDoesNotHoldUpTheGame() {
    anEndlessStreamDoesNotHoldUpTheGame("a stream of empty lines", std::string(64 * 1024, '\n'), 200);
}

static void aFloodOfConnectionsDoesNotHoldUpTheGame() {
    inItsOwnProcess([] {
        Session s;
        Client c(s.path);
        s.poll();
        std::atomic<bool> stop{false};
        std::vector<std::thread> threads;
        for(int i = 0; i < 8; i++)
            threads.emplace_back([&] {
                while(!stop)
                    Client flood(s.path);
            });
        usleep(50 * 1000);
        int answered = 0;
        double worst = pollForASecond(s, [&](int i) {
            c.send(i % 2 == 0 ? "key down w\n" : "key up w\n");
            answered += (int)c.receive().size() / 3;
        });
        stop = true;
        for(auto&& thread : threads)
            thread.join();
        CHECK(worst < 100);
        CHECK(answered >= 118);
        dprintf(originalStdout, "  a flood of connections: the longest poll took %.2f ms, %d of 120 lines were answered meanwhile\n", worst, answered);
        // One line for each key, and a few for the refusals.
        CHECK(logLines() <= 120 + 40);
    });
}

static void aKeyBelongsToWhoeverStillHoldsIt() {
    Session s;
    Client c(s.path);
    s.poll();
    CHECK_EQ(s.ask(c, "key down w"), "ok\n");
    CHECK_EQ(s.game.take(), "key 87 press mods 0");
    // The person presses and lets go while the program holds.
    CHECK(!s.socket->onDeviceKey(KeyCode::W, KeyAction::PRESS));
    CHECK(s.socket->onDeviceKey(KeyCode::W, KeyAction::REPEAT));
    CHECK(!s.socket->onDeviceKey(KeyCode::W, KeyAction::RELEASE));
    // The program lets go while the person holds, and presses again.
    CHECK(!s.socket->onDeviceKey(KeyCode::W, KeyAction::PRESS));
    CHECK_EQ(s.ask(c, "key up w"), "ok\n");
    CHECK_EQ(s.ask(c, "key down w"), "ok\n");
    CHECK_EQ(s.ask(c, "key up w"), "ok\n");
    CHECK_EQ(s.game.take(), "");
    CHECK(s.socket->onDeviceKey(KeyCode::W, KeyAction::RELEASE));
    // Other keys and the buttons are the person's own.
    CHECK(s.socket->onDeviceKey(KeyCode::S, KeyAction::PRESS));
    CHECK(s.socket->onDeviceKey(KeyCode::S, KeyAction::RELEASE));
    CHECK(s.socket->onDeviceButton(1, MouseButtonAction::PRESS));
    CHECK_EQ(s.ask(c, "button down left"), "ok\n");
    CHECK_EQ(s.game.take(), "");
    CHECK(!s.socket->onDeviceButton(1, MouseButtonAction::RELEASE));
    CHECK_EQ(s.ask(c, "button up left"), "ok\n");
    CHECK_EQ(s.game.take(), "button 1 release 640,360");
}

static void theLogHasTheInputsButNotTheWords() {
    Session s;
    Client c(s.path);
    s.poll();
    s.game.now.text = true;
    CHECK_EQ(s.ask(c, "text s3cret words"), "ok\n");
    CHECK_EQ(s.ask(c, "text s3cret\x01"), "err the line holds a control character\n");
    CHECK_EQ(s.ask(c, "txt s3cret"), "err unknown command\n");
    CHECK_EQ(s.ask(c, "key down s3cret"), "err unknown key name\n");
    CHECK_EQ(s.ask(c, "text s3cret " + std::string(1100, 'x')), "err the line is longer than 1024 bytes\n");
    s.game.now.text = false;
    CHECK_EQ(s.ask(c, "text s3cret words"), "err no text field has the focus\n");
    CHECK_EQ(s.ask(c, "key down w"), "ok\n");
    usleep(60 * 1000);
    CHECK_EQ(s.ask(c, "key up w"), "ok\n");
    auto log = logText();
    CHECK(log.find("s3cret") == std::string::npos);
    CHECK(log.find("text of 12 bytes") != std::string::npos);
    CHECK(log.find("w down") != std::string::npos);
    auto up = log.find("w up after ");
    CHECK(up != std::string::npos && atoi(log.c_str() + up + 11) >= 60 && atoi(log.c_str() + up + 11) < 2000);
}

int main() {
    originalStdout = dup(1);
    const char* tmp = getenv("TMPDIR");
    std::string base = std::string(tmp != nullptr ? tmp : "/tmp") + "/ist.XXXXXX";
    if(mkdtemp(base.data()) == nullptr) {
        dprintf(originalStdout, "no temporary folder: %s\n", strerror(errno));
        return 1;
    }
    root = base;

    struct {
        const char* name;
        void (*run)();
    } tests[] = {
#define TEST(name) {#name, name}
        TEST(parserTakesEveryCommand),
        TEST(parserRefusesBadLines),
        TEST(everyKeyNameIsItsOwn),
        TEST(theSocketIsOwnerOnlyWhateverTheUmask),
        TEST(thePathHasToBeSafe),
#ifdef __APPLE__
        TEST(anAccessListCountsToo),
#endif
        TEST(theFileGoesWithTheSocketAndOnlyThen),
        TEST(nothingIsInstalledUntilItIsAskedFor),
        TEST(everyOrdinaryExitRemovesTheFile),
        TEST(theSocketIsNotPassedOnToOtherPrograms),
        TEST(anotherUsersProgramIsRefused),
        TEST(inputsReachTheGameInOrder),
        TEST(menusTakeThePointer),
        TEST(aTapLastsOverAPoll),
        TEST(aPollDeliversOnlySoMuch),
        TEST(badLinesChangeNothing),
        TEST(anOverLongLineIsRefusedOnce),
        TEST(linesMayArriveInPieces),
        TEST(editingKeysReachATextField),
        TEST(aSecondProgramIsClosedAtOnce),
        TEST(theEndOfAConnectionReleasesEverything),
        TEST(aProgramThatDiesMidwayReleasesToo),
        TEST(aProgramMayStopSendingAndStillReadItsAnswers),
        TEST(anotherKindOfInputIsNotTalkedOver),
        TEST(aProgramMayLeaveBeforeItIsSeen),
        TEST(aLineWithoutAnEndDoesNotHoldUpTheGame),
        TEST(aStreamOfBadLinesDoesNotHoldUpTheGame),
        TEST(aFloodOfConnectionsDoesNotHoldUpTheGame),
        TEST(aKeyBelongsToWhoeverStillHoldsIt),
        TEST(theLogHasTheInputsButNotTheWords),
    };
    int failed = 0;
    for(auto&& test : tests) {
        // The client's log goes to stdout. A new file for each test keeps them apart.
        fflush(stdout);
        int log = open((root + "/log").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600);
        dup2(log, 1);
        close(log);
        int before = failures;
        test.run();
        fflush(stdout);
        failed += failures != before;
        dprintf(originalStdout, "%s %s\n", failures == before ? "ok  " : "FAIL", test.name);
    }
    for(auto name : {"/log", "/folder/s", "/s"})
        unlink((root + name).c_str());
    for(auto name : {"/folder", "/listed", ""})
        rmdir((root + name).c_str());
    dprintf(originalStdout, "%zu tests, %d failed\n", std::size(tests), failed);
    return failed == 0 ? 0 : 1;
}
