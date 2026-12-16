#pragma once
// Every standard library that duckc links in when a program names one of its
// types. duckc and the build tool both read this table, so a library is wired
// in by one row here, its folder in Standard, and one duck_standard_library
// call in CMakeLists.txt. `file` is not one: duckc emits it into each module.
#include "Syntax.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace duck::standard {

enum class Library : std::uint8_t { Net, Crypto, DB, Http, Json, Count };
inline constexpr std::size_t LibraryCount = static_cast<std::size_t>(Library::Count);

// A set of libraries: bit n is the Library with value n.
using LibrarySet = std::uint32_t;
constexpr LibrarySet bit(Library library) { return LibrarySet{1} << static_cast<unsigned>(library); }

using Types = std::array<Tok, 11>;                   // Ends at the first Tok::Literal.
using SystemLibraries = std::array<const char *, 7>; // Ends at the first null.

struct LibraryInfo {
  Library id;
  const char *name; // Its folder in Standard, and how messages name it.
  const char *key;  // In --runtime KEY=PATH, and in duck_KEY.lib and libduck_KEY.a.
  // Naming one of these types links the library, unless the program has its own.
  Types types;
  Types webTypes;
  SystemLibraries windowsLibraries, linuxLibraries; // What its native build links besides itself.
  const char *webRefusal;                           // Why wasm64 has none; null when it has.
  // Its web build needs a growing heap: without one a failed malloc ends the page.
  bool webMemoryGrowth;
  // Its native build links the QUIC engine (Standard/Quic) too, duck_quic.lib
  // or libduck_quic.a, which lies beside its own library.
  bool quic;
};

inline constexpr std::array<LibraryInfo, LibraryCount> libraries{{
    {Library::Net, "Net", "net",
     {Tok::Net, Tok::TcpListener, Tok::TcpConnection, Tok::UdpSocket, Tok::UdpEndpoint, Tok::NetReceiveSettings,
      Tok::NetReceiveEvent, Tok::NetIncoming, Tok::WebTransportSession, Tok::WebTransportStream},
     {Tok::Net, Tok::NetReceiveEvent, Tok::WebTransportSession, Tok::WebTransportStream},
     {"Ws2_32.lib", "Bcrypt.lib", "Ncrypt.lib", "Crypt32.lib"}, {"dl", "pthread"}, nullptr, false, true},
    // Bcrypt: BCryptGenRandom. Growth: PasswordHash takes 64 MiB by default.
    {Library::Crypto, "Crypto", "crypto", {Tok::Crypto, Tok::CryptoHash}, {Tok::Crypto, Tok::CryptoHash},
     {"Bcrypt.lib"}, {}, nullptr, true, false},
    // m: SQLite's math functions. dl: dlopen for libpq, before glibc 2.34.
    {Library::DB, "DB", "db", {Tok::DB, Tok::DbConnection, Tok::DbRows, Tok::DbStatement, Tok::DbError},
     {Tok::DB, Tok::DbConnection, Tok::DbRows, Tok::DbStatement, Tok::DbError},
     {}, {"m", "dl", "pthread"}, "a browser reaches a database through its server", false, false},
    // Crypt32 checks a Trust file's certificates; Ws2_32 is HttpServer's
    // sockets, and Secur32 and Ncrypt its TLS. dl: dlopen for libcurl.
    {Library::Http, "Http", "http", {Tok::Http, Tok::HttpRequest, Tok::HttpError, Tok::HttpServer, Tok::HttpServerRequest},
     {Tok::Http, Tok::HttpRequest, Tok::HttpError, Tok::HttpServer, Tok::HttpServerRequest},
     {"Winhttp.lib", "Crypt32.lib", "Ws2_32.lib", "Secur32.lib", "Ncrypt.lib", "Bcrypt.lib"}, {"dl", "pthread"}, nullptr, false, true},
    {Library::Json, "Json", "json", {Tok::Json, Tok::JsonValue, Tok::JsonDocument, Tok::JsonWriter, Tok::JsonKind},
     {Tok::Json, Tok::JsonValue, Tok::JsonDocument, Tok::JsonWriter, Tok::JsonKind},
     {}, {"m", "pthread"}, nullptr, false, false},
}};

constexpr bool inOrder() {
  for (std::size_t i = 0; i < LibraryCount; ++i)
    if (static_cast<std::size_t>(libraries[i].id) != i) return false;
  return true;
}
static_assert(inOrder(), "a row's place in the table is its Library value");

// A wasm64 module that uses libraries starts with this comment and their
// LibrarySet in hexadecimal: duck build links those libraries.
inline constexpr char webMark[] = "; duck-libraries ";

// Beside duckc, web/NAME holds a library's web build, and this file lists the
// files it is made of, one per line.
inline constexpr char webFolder[] = "web";
inline constexpr char webFileList[] = "files.txt";

// The QUIC engine's file in a library's folder.
constexpr const char *quicFile(bool windows) { return windows ? "duck_quic.lib" : "libduck_quic.a"; }

} // namespace duck::standard
