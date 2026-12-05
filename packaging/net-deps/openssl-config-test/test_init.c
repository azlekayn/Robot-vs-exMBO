/* Fails the regression test by writing the marker through a planted config if OpenSSL
 * auto-loads it. The build under test must have no-autoload-config and no-dso. */
#include <stdio.h>
#include <openssl/ssl.h>
#include <openssl/crypto.h>
int main(void) {
    if (!OPENSSL_init_ssl(0, NULL)) return 2;
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    printf("ctx=%s\n", ctx ? "ok" : "nil");
    SSL_CTX_free(ctx);
    return 0;
}
