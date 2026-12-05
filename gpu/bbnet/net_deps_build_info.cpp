// SPDX-License-Identifier: GPL-2.0-or-later
// Build-info assertion for the shared Linux+Windows dependency set (packaging/net-deps).
//
// The compile-time check rejects a header that is not the pinned OpenSSL. The function is kept in
// the module by the linker (see gpu/bbnet/CMakeLists.txt) and returns the version of the library
// that was actually linked, so the packaged artifact carries OPENSSL_VERSION_TEXT and the package
// smoke test can prove which OpenSSL produced it.
#include <string_view>

#include <openssl/crypto.h>
#include <openssl/opensslv.h>

namespace {
constexpr std::string_view kPinnedOpenSSL = OPENSSL_VERSION_TEXT;
static_assert(kPinnedOpenSSL.rfind("OpenSSL 4.1.1 ", 0) == 0,
              "net-deps OpenSSL is not the pinned 4.1.1");
} // namespace

extern "C" const char* sanctuary_net_deps_openssl_version() {
    return OpenSSL_version(OPENSSL_VERSION);
}
