// One thread-safe, refcounted Winsock lifetime shared by the network module, the shadNet client
// and the server probe. No DllMain, no independent WSAStartup calls.
#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <mutex>

namespace SanctuaryWinsock {
inline std::mutex& Mutex() {
    static std::mutex mutex;
    return mutex;
}
inline int& Refs() {
    static int refs = 0;
    return refs;
}
inline bool Add() {
    std::lock_guard lock(Mutex());
    if (Refs() == 0) {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    }
    ++Refs();
    return true;
}
inline void Release() {
    std::lock_guard lock(Mutex());
    if (Refs() > 0 && --Refs() == 0) {
        WSACleanup();
    }
}
} // namespace SanctuaryWinsock
#endif
