# OpenSSL config-autoload regression test

A planted `openssl.cnf` must not be able to load a provider/engine module. The net-deps build
uses `no-autoload-config` and `no-dso`; the module also calls
`OPENSSL_init_crypto/OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, NULL)` before any TLS use.

`evil_provider.c` builds a harmless provider whose constructor writes a marker if it is loaded.
`test_init.c` calls `OPENSSL_init_ssl(0,NULL)` and `SSL_CTX_new`; `call_module.c` loads
`exmbonet.dll` and calls `exmbonet_init(NULL)`, which initialises OpenSSL before the
host check.

Linux (from a net-deps build image):

```sh
gcc -shared -fPIC -o evil.so evil_provider.c
gcc -O2 -I"$prefix/include" test_init.c -L"$prefix/lib" -lssl -lcrypto -ldl -pthread -o test
sed 's|REPLACE_MODULE|'"$PWD"'/evil.so|' evil.cnf > evil-linux.cnf
OPENSSL_CONF=$PWD/evil-linux.cnf EXMBO_OSSL_TEST_MARKER=$PWD/marker ./test
test ! -e marker            # must pass
mkdir -p /etc/ssl && cp evil-linux.cnf /etc/ssl/openssl.cnf
EXMBO_OSSL_TEST_MARKER=$PWD/marker-default ./test
test ! -e marker-default    # must pass
```

Windows (Wine; the DLLs are next to `bin/`):

```sh
x86_64-w64-mingw32-gcc -O2 -shared -o evil.dll evil_provider.c
x86_64-w64-mingw32-gcc -O2 -o call-init.exe call_module.c
sed 's|REPLACE_MODULE|Z:/work/evil.dll|' evil.cnf > evil-win.cnf
# put call-init.exe in <package>/bin so libc++.dll/libwinpthread-1.dll resolve
OPENSSL_CONF='Z:\work\evil-win.cnf' EXMBO_OSSL_TEST_MARKER='Z:\work\marker' \
  wine ./call-init.exe 'Z:\work\pkg\bin\gpu\exmbonet.dll'
test ! -e marker
# default path: C:\etc\ssl\openssl.cnf in the Wine prefix, no OPENSSL_CONF
```

The rc4 evidence is `rc4/ossl-test-linux.log` and `rc4/ossl-test-win.log`; the module prints
`init(NULL)=-1` after OpenSSL initialisation and the marker files must be absent.
