// Unit test for the resume-token store (net-3, S3-1/S3-7).
//
// The token is the only proof a reconnect can present that it is the same running process; the
// server's seat tests call CmdLogin directly, so without this the store could silently never be
// written on the network-drop path (S3-1) and the seat would never be kept in production.
#include <cstdio>

#include "core/libraries/np/np_resume_token.h"

using Libraries::Np::ResumeTokens;

static int failures = 0;
#define CHECK(cond, msg)                                                                        \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::printf("FAIL %s\n", msg);                                                      \
            ++failures;                                                                         \
        }                                                                                       \
    } while (0)

int main() {
    ResumeTokens store;
    CHECK(store.Lookup(1) == 0, "a user with no finished session has no token");

    store.Remember(1, 0x1122334455667788ull);
    CHECK(store.Lookup(1) == 0x1122334455667788ull, "a session token is remembered");
    CHECK(store.Size() == 1, "one token per user");

    // A second session replaces the first: presenting the old one must not resume.
    store.Remember(1, 0x99);
    CHECK(store.Lookup(1) == 0x99, "a newer session replaces the older token");
    CHECK(store.Size() == 1, "replacing does not grow the store");

    // A cancelled connect or a legacy session has no token and must not erase a good one.
    store.Remember(1, 0);
    CHECK(store.Lookup(1) == 0x99, "a zero token is ignored");

    store.Remember(2, 7);
    CHECK(store.Lookup(1) == 0x99 && store.Lookup(2) == 7, "users are independent");
    CHECK(store.Size() == 2, "two users, two tokens");

    // An explicit sign-out clears only that user.
    store.Forget(2);
    CHECK(store.Lookup(2) == 0, "a signed-out user cannot resume");
    CHECK(store.Lookup(1) == 0x99, "another user is unaffected");
    CHECK(store.Size() == 1, "forget erases the entry");

    store.Forget(1);
    store.Forget(3); // unknown user: no-op
    CHECK(store.Size() == 0, "the store is empty after every sign-out");

    if (failures != 0) {
        std::printf("%d resume-token check(s) failed\n", failures);
        return 1;
    }
    std::printf("np resume-token test: ok\n");
    return 0;
}
