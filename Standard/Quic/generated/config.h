// What ngtcp2's own configure script would find, for the systems Duck's
// native libraries are built for: Windows, and Linux with glibc.
#pragma once
#ifndef _WIN32
#define HAVE_ARPA_INET_H 1
#define HAVE_NETINET_IN_H 1
#define HAVE_UNISTD_H 1
#define HAVE_ENDIAN_H 1
#define HAVE_BYTESWAP_H 1
#define HAVE_DECL_BE64TOH 1
#define HAVE_DECL_BSWAP_64 1
#define HAVE_EXPLICIT_BZERO 1
#else
#define HAVE_DECL_BE64TOH 0
#define HAVE_DECL_BSWAP_64 0
#endif
