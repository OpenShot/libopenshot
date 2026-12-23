// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "openshot_catch.h"

#ifndef _WIN32
#include "CrashHandler.h"
#include <cerrno>
#include <csignal>
#include <unistd.h>
#include <sys/wait.h>

TEST_CASE("Crash handler preserves ignored SIGPIPE", "[crash-handler]") {
    // Python ignores SIGPIPE so a disconnected console raises EPIPE instead
    // of terminating the editor. Native initialization must preserve that.
    struct sigaction ignored = {};
    ignored.sa_handler = SIG_IGN;
    sigemptyset(&ignored.sa_mask);
    REQUIRE(sigaction(SIGPIPE, &ignored, nullptr) == 0);
    openshot::CrashHandler::Instance();
    struct sigaction current = {};
    REQUIRE(sigaction(SIGPIPE, nullptr, &current) == 0);
    REQUIRE(current.sa_handler == SIG_IGN);

    int pipe_fds[2];
    REQUIRE(pipe(pipe_fds) == 0);
    close(pipe_fds[0]);
    const auto result = write(pipe_fds[1], "x", 1);
    const auto error = errno;
    close(pipe_fds[1]);
    CHECK(result == -1);
    CHECK(error == EPIPE);
}

TEST_CASE("Editor fault output survives a closed rotating logger", "[crash-handler]") {
    // Exercise the terminal callback in a child, without generating a real fault.
    char path[] = "/tmp/openshot-native-fault-XXXXXX";
    const int fd = mkstemp(path);
    REQUIRE(fd >= 0);
    const pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        if (!openshot::InstallCrashHandler(path)) _exit(90);
        openshot::Logger::Instance()->Close();
        struct sigaction action{};
        if (sigaction(SIGSEGV, nullptr, &action) != 0 ||
            !(action.sa_flags & SA_SIGINFO) ||
            action.sa_sigaction != openshot::CrashHandler::abortHandler) _exit(91);
        action.sa_sigaction(SIGSEGV, nullptr, nullptr);
        _exit(92);
    }
    int status = 0;
    const pid_t waited = waitpid(pid, &status, 0);
    char log[4096] = {};
    const auto length = read(fd, log, sizeof(log) - 1);
    close(fd);
    unlink(path);
    REQUIRE(waited == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == SIGSEGV);
    REQUIRE(length > 0);
    const std::string text(log);
    CHECK(text.find("Signal=" + std::to_string(SIGSEGV)) == 0);
    CHECK(text.find("FaultAddress=") == std::string::npos);
    CHECK(text.find("0x") != std::string::npos);
}
#endif
