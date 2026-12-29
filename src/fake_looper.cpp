#include "fake_looper.h"
#include "main.h"
#include "shader_error_patch.h"
#include "splitscreen_patch.h"
#include "gl_core_patch.h"
#include "core_patches.h"
#include "fake_egl.h"
#include "input_socket.h"
#include "quit_signal.h"

#include <sys/poll.h>

#include <game_window_manager.h>
#include <log.h>
#ifdef MCPELAUNCHER_ENABLE_ERROR_WINDOW
#include <errorwindow.h>
#endif

namespace {

// Hands the input socket's lines to the functions that the window's own events reach.
class WindowInputTarget : public InputTarget {
private:
    GameWindow &window;
    WindowCallbacks &callbacks;
    TextInputHandler &textInput;

public:
    WindowInputTarget(GameWindow &window, WindowCallbacks &callbacks, TextInputHandler &textInput) : window(window), callbacks(callbacks), textInput(textInput) {}

    State state() override {
        State state;
        window.getWindowSize(state.width, state.height);
        state.look = callbacks.isCursorLocked();
        state.text = textInput.isEnabled();
        return state;
    }
    bool takesInput() override { return callbacks.takeMouseMode(); }
    void key(KeyCode key, KeyAction action, int mods) override { callbacks.onKeyboard(key, action, mods); }
    void text(std::string const &text) override { callbacks.onKeyboardText(text); }
    void button(double x, double y, int button, MouseButtonAction action) override { callbacks.onMouseButton(x, y, button, action); }
    void move(double x, double y) override { callbacks.onMousePosition(x, y); }
    void turn(double dx, double dy) override { callbacks.onMouseRelativePosition(dx, dy); }
    void scroll(double x, double y, double dx, double dy) override { callbacks.onMouseScroll(x, y, dx, dy); }
};

}  // namespace

JniSupport *FakeLooper::jniSupport;
thread_local std::unique_ptr<FakeLooper> FakeLooper::currentLooper;

void FakeLooper::initWindow() {
    if(!currentLooper) {
        currentLooper = std::make_unique<FakeLooper>();
    }
    currentLooper->initializeWindow();
}

void FakeLooper::initHybrisHooks(std::unordered_map<std::string, void *> &syms) {
    syms["ALooper_prepare"] = (void *)+[]() {
        if(currentLooper && currentLooper->prepared)
            throw std::runtime_error("Looper already prepared");
        if(!currentLooper) {
            currentLooper = std::make_unique<FakeLooper>();
        }
        currentLooper->prepared = true;

        currentLooper->prepare();
        return (ALooper *)(void *)currentLooper.get();
    };
    syms["ALooper_addFd"] = (void *)+[](ALooper *looper, int fd, int ident, int events, ALooper_callbackFunc callback, void *data) {
        return ((FakeLooper *)(void *)looper)->addFd(fd, ident, events, callback, data);
    };
    syms["ALooper_pollAll"] = (void *)+[](int timeoutMillis, int *outFd, int *outEvents, void **outData) {
        return currentLooper->pollAll(timeoutMillis, outFd, outEvents, outData);
    };
    syms["ALooper_pollOnce"] = (void *)+[](int timeoutMillis, int *outFd, int *outEvents, void **outData) {
        return currentLooper->pollAll(timeoutMillis, outFd, outEvents, outData);
    };
    syms["ALooper_forThread"] = (void *)+[]() {
        if(!currentLooper) {
            currentLooper = std::make_unique<FakeLooper>();
        }
        return (ALooper *)(void *)currentLooper.get();
    };


    syms["AInputQueue_attachLooper"] = (void *)+[](AInputQueue *queue, ALooper *looper, int ident, ALooper_callbackFunc callback, void *data) {
        ((FakeLooper *)(void *)looper)->attachInputQueue(ident, callback, data);
    };

    syms["ANativeActivity_finish"] = (void *)+[](ANativeActivity *native) {
        FakeJni::JniEnvContext ctx(*(FakeJni::Jvm *)native->vm);
        auto activity = std::dynamic_pointer_cast<MainActivity>(ctx.getJniEnv().resolveReference(native->clazz));
        activity->quitCallback();
    };
}

void FakeLooper::onGameActivityClose(GameActivity *native) {
    FakeJni::JniEnvContext ctx(*(FakeJni::Jvm *)native->vm);
    auto activity = std::dynamic_pointer_cast<MainActivity>(ctx.getJniEnv().resolveReference(native->javaGameActivity));
    activity->quitCallback();
}


void FakeLooper::initializeWindow() {
    if(associatedWindow) {
        return;
    }
    Log::info("Launcher", "Loading gamepad mappings");
    WindowCallbacks::loadGamepadMappings();
#ifdef MCPELAUNCHER_ENABLE_ERROR_WINDOW
    GameWindowManager::getManager()->setErrorHandler(std::make_shared<ErrorWindow>());
#endif

    Log::info("Launcher", "Creating window");
    associatedWindow = GameWindowManager::getManager()->createWindow(options.windowTitle,
                                                                     options.windowWidth, options.windowHeight, options.graphicsApi);
    FakeEGL::setupGLOverrides();
}

void FakeLooper::prepare() {
    jniSupport->setLooperRunning(true);
    initializeWindow();
    jniSupport->onWindowCreated((ANativeWindow *)(void *)associatedWindow.get(),
                                (AInputQueue *)(void *)&fakeInputQueue);
    associatedWindowCallbacks = std::make_shared<WindowCallbacks>(*associatedWindow, *jniSupport, fakeInputQueue);
    associatedWindowCallbacks->registerCallbacks();
    if(auto socket = InputSocket::installed()) {
        auto callbacks = associatedWindowCallbacks.get();
        associatedWindow->setKeyboardCallback([socket, callbacks](KeyCode key, KeyAction action, int mods) {
            if(socket->onDeviceKey(key, action))
                callbacks->onKeyboard(key, action, mods);
        });
        associatedWindow->setMouseButtonCallback([socket, callbacks](double x, double y, int button, MouseButtonAction action) {
            if(socket->onDeviceButton(button, action))
                callbacks->onMouseButton(x, y, button, action);
        });
    }

    CorePatches::setGameWindow(associatedWindow);
    CorePatches::setGameWindowCallbacks(associatedWindowCallbacks);

    associatedWindow->show();
    SplitscreenPatch::onGLContextCreated();
    ShaderErrorPatch::onGLContextCreated();
    associatedWindow->makeCurrent(false);
}

FakeLooper::~FakeLooper() {
    CorePatches::setGameWindow(nullptr);
    associatedWindow.reset();
    associatedWindowCallbacks.reset();
}

int FakeLooper::addFd(int fd, int ident, int events, ALooper_callbackFunc callback, void *data) {
    androidEvents.emplace_back(fd, ident, events, data, callback);
    return 1;
}

void FakeLooper::attachInputQueue(int ident, ALooper_callbackFunc callback, void *data) {
    if(inputEntry)
        throw std::runtime_error("attachInputQueue already called on this looper");
    if(callback != nullptr)
        throw std::runtime_error("callback is not supported");
    inputEntry = EventEntry(-1, ident, 0, data, nullptr);
}

int FakeLooper::pollAll(int timeoutMillis, int *outFd, int *outEvents, void **outData) {
    if(QuitSignal::takeRequest()) {
        Log::info("Launcher", "SIGTERM: asking the game to quit");
        // Runs the activity's pause, stop and destroy callbacks on its own thread, which needs this looper to
        // keep turning. The game saves, its main function returns and the client exits 0.
        jniSupport->requestExitGame();
    }

    if(associatedWindowCallbacks != nullptr) {
        associatedWindowCallbacks->startSendEvents();
        if(textInput != jniSupport->getTextInputHandler().isEnabled()) {
            textInput = jniSupport->getTextInputHandler().isEnabled();
            if(textInput) {
                associatedWindow->startTextInput();
            } else {
                associatedWindow->stopTextInput();
            }
        }
    }

    bool hasCallback = false;
    
    for(auto&& androidEvent : androidEvents) {
        pollfd f;
        f.fd = androidEvent.fd;
        f.events = androidEvent.events;
        if(poll(&f, 1, 0) > 0) {
            if(androidEvent.callback) {
                hasCallback = true;
                androidEvent.callback(androidEvent.fd, androidEvent.events, androidEvent.data);
            } else {
                androidEvent.fill(outFd, outData);
                if(outEvents)
                    *outEvents = f.revents;
                return androidEvent.ident;
            }
        }
    }

    if(inputEntry && fakeInputQueue.hasEvents()) {
        inputEntry.fill(outFd, outData);
        return inputEntry.ident;
    }

    if(associatedWindow != nullptr) {
        associatedWindow->pollEvents();
    }
    if(associatedWindowCallbacks != nullptr) {
        if(auto socket = InputSocket::installed()) {
            WindowInputTarget target(*associatedWindow, *associatedWindowCallbacks, jniSupport->getTextInputHandler());
            socket->poll(target);
        }
        associatedWindowCallbacks->markRequeueGamepadInput();
    }
    return hasCallback ? ALOOPER_POLL_CALLBACK : ALOOPER_POLL_TIMEOUT;
}
