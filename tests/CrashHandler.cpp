// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
// Load Windows COM declarations before Catch brings its IStream into scope.
#include "CrashHandler.h"
#include "openshot_catch.h"
#include <fstream>
#include <iterator>

#ifdef _WIN32
TEST_CASE("Windows crash filter records the fault and native stack", "[crash-handler]") {
    // The fault handle stays open for this test process's lifetime.
    const char* path = "openshot-CrashHandler-test.log";
    // Isolate the filter from Catch's own exception handling, then restore it
    // before calling the installed filter directly. No OS exception is raised.
    const auto previous = SetUnhandledExceptionFilter(nullptr);
    const bool installed = openshot::InstallCrashHandler(path);
    const auto filter = SetUnhandledExceptionFilter(previous);
    REQUIRE(installed);
    REQUIRE(filter != nullptr);

    CONTEXT context{};
    RtlCaptureContext(&context);
    EXCEPTION_RECORD record{};
    record.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
    record.NumberParameters = 2;
    record.ExceptionInformation[0] = 1;  // Write
    record.ExceptionInformation[1] = 12345;
    EXCEPTION_POINTERS fault{&record, &context};
    openshot::Logger::Instance()->Close();
    CHECK(filter(&fault) == EXCEPTION_CONTINUE_SEARCH);

    std::ifstream log(path);
    REQUIRE(log.good());
    const std::string text(std::istreambuf_iterator<char>(log), {});
    CHECK(text.find("Exception=0xc0000005\n") == 0);
    CHECK(text.find("Thread=" + std::to_string(GetCurrentThreadId()) + "\n") != std::string::npos);
    CHECK(text.find("Access=1\nFaultAddress=") != std::string::npos);
    const auto first = text.find("openshot-CrashHandler-test.exe+0x");
    REQUIRE(first != std::string::npos);
    CHECK(text.find("+0x", text.find('\n', first)) != std::string::npos);
}
#else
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

TEST_CASE("Editor crash handlers preserve fault details after the logger closes", "[crash-handler]") {
    char path[] = "/tmp/openshot-native-fault-XXXXXX";
    const int fd = mkstemp(path);
    REQUIRE(fd >= 0);
    const char stale[] = "Previous crash";
    const auto written = write(fd, stale, sizeof(stale));
    close(fd);
    REQUIRE(written == sizeof(stale));

    struct sigaction pipe_before{}, pipe_after{};
    REQUIRE(sigaction(SIGPIPE, nullptr, &pipe_before) == 0);
    // A failed open must allow a later retry with a writable file.
    CHECK_FALSE(openshot::InstallCrashHandler(std::string(path) + "/missing"));
    const bool installed = openshot::InstallCrashHandler(path);
    std::ifstream log(path);
    unlink(path);
    REQUIRE(installed);
    REQUIRE(log.good());
    CHECK(log.peek() == std::ifstream::traits_type::eof());
    log.clear();
    REQUIRE(sigaction(SIGPIPE, nullptr, &pipe_after) == 0);
    CHECK(pipe_after.sa_handler == pipe_before.sa_handler);

    for (int sig : {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE}) {
        struct sigaction action{};
        REQUIRE(sigaction(sig, nullptr, &action) == 0);
        CHECK((action.sa_flags & SA_SIGINFO) != 0);
        CHECK((action.sa_flags & SA_ONSTACK) != 0);
        CHECK(action.sa_sigaction == openshot::CrashHandler::abortHandler);
    }

    // A later timeline must leave Python's replacement handler in place.
    struct sigaction replacement{}, original{}, current{};
    replacement.sa_handler = SIG_IGN;
    sigemptyset(&replacement.sa_mask);
    REQUIRE(sigaction(SIGABRT, &replacement, &original) == 0);
    openshot::CrashHandler::Instance();
    CHECK(openshot::InstallCrashHandler(path));
    CHECK(sigaction(SIGABRT, nullptr, &current) == 0);
    CHECK(sigaction(SIGABRT, &original, nullptr) == 0);
    CHECK(current.sa_handler == SIG_IGN);

    // Only the terminal callback needs a child process. No real signal is raised.
    openshot::Logger::Instance()->Close();
    std::streamoff offset = 0;
    for (int sig : {SIGSEGV, SIGBUS, SIGABRT}) {
        CAPTURE(sig);
        siginfo_t info{};
        info.si_code = sig == SIGSEGV ? 0 : 1;
        info.si_addr = reinterpret_cast<void*>(12345);
        const pid_t pid = fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            openshot::CrashHandler::abortHandler(sig, &info, nullptr);
            _exit(92);
        }
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        REQUIRE(WIFEXITED(status));
        REQUIRE(WEXITSTATUS(status) == sig);
        log.seekg(offset);
        const std::string text(std::istreambuf_iterator<char>(log), {});
        REQUIRE_FALSE(text.empty());
        offset += text.size();
        CHECK(text.find("Signal=" + std::to_string(sig) + "\n") == 0);
#ifdef __linux__
        CHECK(text.find("Thread=" + std::to_string(pid) + "\n") != std::string::npos);
#endif
        // Only hardware faults carry a meaningful address, never re-raised signals.
        if (sig == SIGBUS)
            CHECK(text.find("FaultAddress=12345\n") != std::string::npos);
        else
            CHECK(text.find("FaultAddress=") == std::string::npos);
        CHECK(text.find("0x") != std::string::npos);
    }
}
#endif
