// SPDX-License-Identifier: GPL-2.0-or-later
//
// The one proof a reconnecting client can present that it is the *same running process*: the UDP
// binding token of the session that ended. It is issued per login over the authenticated TCP
// connection, is never written to disk and dies with its session, so a relaunched game starts
// without one. The server keeps a room seat only when the login carries it.
//
// Kept independent of the emulator so it can be unit-tested. Thread-safe: the worker writes on
// session end while the connect path reads it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>

#include "common/types.h"

namespace Libraries::Np {

class ResumeTokens {
public:
    // A session ended. Only a non-zero token is worth remembering: 0 is what a cancelled connect
    // and a legacy (token-less) session produce, and presenting 0 proves nothing.
    void Remember(s32 user_id, u64 token) {
        if (token == 0) return;
        std::lock_guard lock(m_mutex);
        m_tokens[user_id] = token;
    }

    u64 Lookup(s32 user_id) const {
        std::lock_guard lock(m_mutex);
        const auto it = m_tokens.find(user_id);
        return it == m_tokens.end() ? 0 : it->second;
    }

    // An explicit sign-out must not resume: the next login is a new session.
    void Forget(s32 user_id) {
        std::lock_guard lock(m_mutex);
        m_tokens.erase(user_id);
    }

    std::size_t Size() const {
        std::lock_guard lock(m_mutex);
        return m_tokens.size();
    }

private:
    mutable std::mutex m_mutex;
    std::map<s32, u64> m_tokens; // bounded by the number of local users (max 16)
};

} // namespace Libraries::Np
