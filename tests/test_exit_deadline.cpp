// The window-close exit (gpu/shim/sanctuary_exit.cpp): it ends a process whose exit is stuck, with
// the exit code it was given, and runs no exit handler. Each mode is its own process:
//   --now       Now(7) while another thread holds a lock an exit handler wants
//   --deadline  a step that never returns; the deadline ends it with code 9
#include "../gpu/shim/sanctuary_exit.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

static std::mutex held;

static void stuck_handler() {
    std::puts("exit-handler-ran");
    std::fflush(stdout);
    held.lock();
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::atexit(stuck_handler);
    held.lock();
    if (!std::strcmp(argv[1], "--now")) {
        SanctuaryExit::Now(7);
    }
    if (!std::strcmp(argv[1], "--deadline")) {
        SanctuaryExit::Deadline(200, 9);
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    return 2;
}
