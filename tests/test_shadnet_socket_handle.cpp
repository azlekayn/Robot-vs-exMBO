// Deterministic test for the ShadNet SocketHandle ownership helper.
// Shutdown() must not close the descriptor (so a reader/select snapshot stays valid); only
// Close(), after the owning network threads are joined, may close it.
#include "../gpu/bbnet/shadps4/shadnet/client.h"
#include <cassert>
#include <cstdio>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <thread>

using namespace ShadNet;

int main() {
    int sv[2];
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    SocketHandle handle;
    handle.Set(sv[0]);
    assert(handle.Get() == sv[0]);

    // A reader is in recv() while another thread cancels. Shutdown must wake it without
    // closing/reusing the descriptor.
    std::atomic<bool> reader_done{false};
    std::thread reader([&] {
        char c = 0;
        while (::recv(sv[0], &c, 1, 0) > 0) {
        }
        reader_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    handle.Shutdown();
    reader.join();
    assert(reader_done.load());

    // Still open and not yet reusable by another socket: the snapshot is still the same fd.
    assert(handle.Get() == sv[0]);
    assert(::fcntl(sv[0], F_GETFD) != -1);

    handle.Close();
    assert(handle.Get() == SHAD_INVALID_SOCK);
    assert(::fcntl(sv[0], F_GETFD) == -1);
    ::close(sv[1]);

    // Close is idempotent; Set after Close accepts a fresh descriptor.
    handle.Close();
    int sv2[2];
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
    handle.Set(sv2[0]);
    assert(handle.Get() == sv2[0]);
    handle.Close();
    ::close(sv2[1]);

    std::puts("shadnet socket handle: ok");
    return 0;
}
#else
int main() {
    std::puts("shadnet socket handle: skipped on Windows host test");
    return 0;
}
#endif
