# HTTP/3 and WebTransport

The engine `Net` and `Http` share, built as `duck_quic`. It is Duck's own code
around two MIT libraries that are not part of this repository:

| Library | What for |
| --- | --- |
| [ngtcp2](https://github.com/ngtcp2/ngtcp2) | The QUIC transport |
| [picotls](https://github.com/h2o/picotls) | The TLS 1.3 handshake |

CMake clones them into `vendor/`, which git ignores, the first time it
configures. [Vendor.cmake](../../Vendor.cmake) names the exact commits. That takes
git and a connection, once. To build without a connection, put those commits
in `vendor/ngtcp2` and `vendor/picotls` yourself, as checkouts or unpacked
archives.

They are used unedited, and only in part: ngtcp2's `lib` and
`crypto/shared.c`, and picotls' `lib/picotls.c` with its Windows helpers.
Their cryptography needs OpenSSL or the like when it is compiled, so `Tls.cpp`
and `Primitives*.cpp` use the system's instead. `generated/config.h` is what
ngtcp2's configure script would find.

To update one, change its commit in `Vendor.cmake` (and ngtcp2's version),
configure again, and run the HTTP/3 and WebTransport tests.
