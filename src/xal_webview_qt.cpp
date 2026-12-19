#include "xal_webview_qt.h"
#include <EnvPathUtil.h>
#include <array>
#include <memory>
#include <stdexcept>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <cstring>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <game_window_manager.h>
#include "util.h"

std::string XalWebViewQt::findWebView() {
    std::string path;
#ifdef MCPELAUNCHER_WEBVIEW_PATH
    if(EnvPathUtil::findInPath("mcpelauncher-webview", path, MCPELAUNCHER_WEBVIEW_PATH, EnvPathUtil::getAppDir().c_str()))
        return path;
#endif
    if(EnvPathUtil::findInPath("mcpelauncher-webview", path))
        return path;
    return std::string();
}

std::string XalWebViewQt::exec_get_stdout(std::string path, std::string title, std::string description) {
    char ret[4096];

    int pipes[3][2];
    static const int PIPE_STDOUT = 0;
    static const int PIPE_STDERR = 1;
    static const int PIPE_STDIN = 2;
    static const int PIPE_READ = 0;
    static const int PIPE_WRITE = 1;

    pipe(pipes[PIPE_STDOUT]);
    pipe(pipes[PIPE_STDERR]);
    pipe(pipes[PIPE_STDIN]);
    int pid;
    if(!(pid = fork())) {
        auto argv = buildCommandLine(path, title, description);
        auto argvc = convertToC(argv);
        dup2(pipes[PIPE_STDOUT][PIPE_WRITE], STDOUT_FILENO);
        dup2(pipes[PIPE_STDERR][PIPE_WRITE], STDERR_FILENO);
        dup2(pipes[PIPE_STDIN][PIPE_READ], STDIN_FILENO);
        close(pipes[PIPE_STDIN][PIPE_WRITE]);
        close(pipes[PIPE_STDOUT][PIPE_WRITE]);
        close(pipes[PIPE_STDERR][PIPE_WRITE]);
        close(pipes[PIPE_STDIN][PIPE_READ]);
        close(pipes[PIPE_STDOUT][PIPE_READ]);
        close(pipes[PIPE_STDERR][PIPE_READ]);
        int r = execv(argvc[0], (char**)argvc.data());
        dprintf(STDERR_FILENO, "Show: execv() error %i %s", r, strerror(errno));
        _exit(r);
    } else if(pid != -1) {
        close(pipes[PIPE_STDIN][PIPE_WRITE]);
        close(pipes[PIPE_STDIN][PIPE_READ]);

        close(pipes[PIPE_STDOUT][PIPE_WRITE]);
        close(pipes[PIPE_STDERR][PIPE_WRITE]);

        std::string outputStdOut;
        std::string outputStdErr;
        // Both pipes are drained together until the child closes them. The result can be longer than one read
        // returns, and a child that fills the stderr pipe would never finish if stdout were read to its end first.
        struct pollfd fds[2] = {
            {pipes[PIPE_STDOUT][PIPE_READ], POLLIN, 0},
            {pipes[PIPE_STDERR][PIPE_READ], POLLIN, 0},
        };
        std::string* outputs[2] = {&outputStdOut, &outputStdErr};
        int open_fds = 2;
        while(open_fds > 0) {
            if(poll(fds, 2, -1) < 0) {
                if(errno == EINTR)
                    continue;
                int poll_errno = errno;
                close(pipes[PIPE_STDOUT][PIPE_READ]);
                close(pipes[PIPE_STDERR][PIPE_READ]);
                // Nothing reads the helper any more, so it is stopped and reaped rather than left behind.
                kill(pid, SIGTERM);
                while(waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
                }
                throw std::runtime_error(std::string("Waiting for the sign-in window's output failed: ") + strerror(poll_errno));
            }
            for(int i = 0; i < 2; i++) {
                if(fds[i].fd < 0 || fds[i].revents == 0)
                    continue;
                ssize_t r = read(fds[i].fd, ret, sizeof(ret));
                if(r > 0) {
                    outputs[i]->append(ret, (size_t)r);
                } else if(r == 0 || errno != EINTR) {
                    // poll skips a negative descriptor, so a finished pipe is no longer waited for.
                    fds[i].fd = -1;
                    open_fds--;
                }
            }
        }

        close(pipes[PIPE_STDOUT][PIPE_READ]);
        close(pipes[PIPE_STDERR][PIPE_READ]);

        int status;
        pid_t waited;
        while((waited = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
        }
        if(waited < 0) {
            throw std::runtime_error(std::string("Waiting for the sign-in window to exit failed: ") + strerror(errno));
        }
        // stdout carries the sign-in result, which is a secret, so no error text includes it.
        if(WIFSIGNALED(status)) {
            throw std::runtime_error("Process was killed by signal=" + std::to_string(WTERMSIG(status)) + " stderr:`" + outputStdErr + "`");
        }
        if(!WIFEXITED(status)) {
            throw std::runtime_error("Process did not exit normally stderr:`" + outputStdErr + "`");
        }
        if(WEXITSTATUS(status) == 0) {
            return outputStdOut;
        } else {
            throw std::runtime_error("Process exited with status=" + std::to_string(WEXITSTATUS(status)) + " stderr:`" + outputStdErr + "`");
        }
    } else {
        throw std::runtime_error("Fork failed");
    }
}

std::string XalWebViewQt::show(std::string starturl, std::string endurlprefix) {
    try {
        auto webview_path = findWebView();
        if(webview_path.empty()) {
            throw std::runtime_error("mcpelauncher-webview not found");
        }
        auto result = exec_get_stdout(webview_path, starturl, endurlprefix);
        trim(result);
        // valid character list took from https://developers.google.com/maps/documentation/urls/url-encoding#special-characters
        // added space, because it isn't url encoded on account creation
        auto validUrlChars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~!*'();:@&=+$,/?%#[] ";
        if((result.rfind(endurlprefix, 0) != 0 || result.find_first_not_of(validUrlChars, 0) != std::string::npos) && !result.empty()) {
            auto iurl = result.find(endurlprefix);
            if(iurl != std::string::npos) {
                auto eurl = result.find_first_not_of(validUrlChars, iurl);
                auto url = result.substr(iurl, eurl);
                GameWindowManager::getManager()->getErrorHandler()->onError("XalWebViewQt", "The Launcher might failed to open the Xboxlive login Window successfully, please report if Minecraft tells you that sign in failed. The sign-in window returned more than an url starting with:`" + endurlprefix + "`; the url found in its output is used.");
                return url;
            }
            throw std::runtime_error("Process returned " + std::to_string(result.size()) + " bytes on stdout without an url starting with:`" + endurlprefix + "`");
        }
        return result;
    } catch(const std::exception& ex) {
        GameWindowManager::getManager()->getErrorHandler()->onError("XalWebViewQt", std::string("Failed to open Xboxlive login Window. Please look into the gamelog for more Information: ") + ex.what());
        return "";
    }
}

std::vector<std::string> XalWebViewQt::buildCommandLine(std::string path, std::string title, std::string description) {
    std::vector<std::string> cmd;
    cmd.emplace_back(path);
    cmd.emplace_back(title);
    cmd.emplace_back(description);
    return std::move(cmd);
}

std::vector<const char*> XalWebViewQt::convertToC(std::vector<std::string> const& v) {
    std::vector<const char*> ret;
    for(auto const& i : v)
        ret.push_back(i.c_str());
    ret.push_back(nullptr);
    return std::move(ret);
}
