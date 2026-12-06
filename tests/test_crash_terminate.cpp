// SPDX-License-Identifier: GPL-2.0-or-later
// std::terminate is reported as a crash with the uncaught exception's what(), then exits 3.
#include "crash_handler.h"

#include <cstdio>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>

#include <sys/wait.h>
#include <unistd.h>

int main() {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        std::fprintf(stderr, "FAIL: pipe\n");
        return 1;
    }
    const pid_t child = fork();
    if (child < 0) {
        std::fprintf(stderr, "FAIL: fork\n");
        return 1;
    }
    if (child == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], 2);
        close(pipefd[1]);
        exmbo_crash_install();
        exmbo_install_terminate_handler();
        throw std::runtime_error("boom from a test");
    }
    close(pipefd[1]);
    char report[2048];
    const ssize_t got = read(pipefd[0], report, sizeof(report) - 1);
    close(pipefd[0]);
    int status = 0;
    waitpid(child, &status, 0);
    if (got <= 0) {
        std::fprintf(stderr, "FAIL: no terminate report\n");
        return 1;
    }
    report[got] = '\0';
    if (std::strstr(report, "Crash: std::terminate (uncaught exception: boom from a test)") ==
        nullptr) {
        std::fprintf(stderr, "FAIL: report: %s\n", report);
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 3) {
        std::fprintf(stderr, "FAIL: terminate exit status\n");
        return 1;
    }
    std::printf("crash-terminate-ok: %s", report);
    return 0;
}
