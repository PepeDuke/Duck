# The standard libraries duckc links into programs that use them. Each is one
# call here, a folder in Standard and a row in Standard/Libraries.h.
#
# duck_standard_library(NAME
#   SOURCES file...          C and C++ sources of the native library
#   WINDOWS_SOURCES file...  more of them for one system
#   LINUX_SOURCES file...
#   INCLUDES folder...       where those sources find headers
#   DEFINES name...          preprocessor definitions for them
#   HEADERS file...          a change to one rebuilds the Linux and web builds
#   QUIC                     it links the QUIC engine, in Standard/Quic
#   DUCK_SOURCES file...     more .dk files of its native Duck side
#   WEB_MODULE file...       the .dk for wasm64; without it there is no web build
#   WEB_FILES file...)       its C sources and their headers, which duck build
#                            compiles with emcc, and Emscripten JS libraries
# Paths are relative to Standard/NAME, where NAME.dk is the Duck side.
#
# It makes duck_<name>.lib or libduck_<name>.a beside duckc, linux-<cpu>/ builds
# for each of DUCK_LINUX_SYSROOTS, and web/NAME with a files.txt that lists it.

# Linux programs built from Windows (duck build --target linux) link a Linux
# build of each library: linux-<cpu>/libduck_<name>.a beside duckc. Each entry
# is an unpacked Tools/linux-sysroot.sh archive; its CPU comes from the GCC
# folder inside it.
set(DUCK_LINUX_SYSROOTS "" CACHE STRING "Linux sysroots to build the standard libraries for (semicolon-separated)")
set(duck_linux_cpus)
if(WIN32 AND DUCK_LINUX_SYSROOTS)
  get_filename_component(duck_llvm_bin "${DUCK_CLANG}" DIRECTORY)
  find_program(DUCK_LLVM_AR NAMES llvm-ar HINTS "${duck_llvm_bin}" REQUIRED)
  foreach(sysroot IN LISTS DUCK_LINUX_SYSROOTS)
    file(GLOB triples LIST_DIRECTORIES true RELATIVE "${sysroot}/usr/lib/gcc" "${sysroot}/usr/lib/gcc/*-linux-gnu*")
    list(LENGTH triples count)
    if(NOT count EQUAL 1)
      message(FATAL_ERROR "${sysroot}: expected one usr/lib/gcc/<cpu>-linux-gnu folder, found [${triples}]")
    endif()
    string(REGEX MATCH "^[^-]+" cpu "${triples}")
    if(cpu STREQUAL "x86_64")
      set(duck_linux_sysroot "${sysroot}")
    endif()
    list(APPEND duck_linux_cpus "${cpu}")
    set(duck_linux_clang_${cpu} "${DUCK_CLANG}" "--target=${triples}" "--sysroot=${sysroot}" -O2 -fPIC -ffunction-sections)
  endforeach()
endif()

set(duck_standard_src "${CMAKE_CURRENT_LIST_DIR}")
set(duck_standard_gen "${CMAKE_CURRENT_BINARY_DIR}/standard/$<CONFIG>")
# No C++ runtime, exceptions or RTTI: the libraries need only the C library.
set(duck_standard_cxx -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall -Wextra)

function(duck_standard_library NAME)
  cmake_parse_arguments(PARSE_ARGV 1 LIB "QUIC" ""
    "WEB_MODULE;DUCK_SOURCES;SOURCES;WINDOWS_SOURCES;LINUX_SOURCES;INCLUDES;DEFINES;HEADERS;WEB_FILES")
  if(LIB_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "duck_standard_library(${NAME}): unknown arguments ${LIB_UNPARSED_ARGUMENTS}")
  endif()
  string(TOLOWER "${NAME}" key)
  set(src "${duck_standard_src}/${NAME}")
  set(gen "${duck_standard_gen}/${NAME}")
  list(PREPEND LIB_DUCK_SOURCES "${NAME}.dk")
  foreach(list WEB_MODULE DUCK_SOURCES SOURCES WINDOWS_SOURCES LINUX_SOURCES INCLUDES HEADERS WEB_FILES)
    list(TRANSFORM LIB_${list} PREPEND "${src}/")
  endforeach()
  set(embed "${duck_standard_src}/Embed.cmake")
  set(native nullptr)
  set(hash nullptr)
  set(file nullptr)
  set(web nullptr)
  set(includes)

  # This system's library, compiled into duckc as an interface and a hash.
  if(WIN32 OR (UNIX AND NOT APPLE))
    if(WIN32)
      set(object "${gen}/${NAME}.dk.obj")
      set(pic)
      set(sources ${LIB_SOURCES} ${LIB_WINDOWS_SOURCES})
    else()
      set(object "${gen}/${NAME}.dk.o")
      set(pic -fPIC)
      set(sources ${LIB_SOURCES} ${LIB_LINUX_SOURCES})
    endif()
    add_custom_command(OUTPUT "${object}" "${gen}/${NAME}.dki"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
      COMMAND duck_std_compiler ${LIB_DUCK_SOURCES} "${gen}/${NAME}.ll" "${gen}/${NAME}.dki"
      COMMAND "${DUCK_CLANG}" -O2 -ffunction-sections ${pic} -Wno-override-module -c "${gen}/${NAME}.ll" -o "${object}"
      DEPENDS duck_std_compiler ${LIB_DUCK_SOURCES}
      VERBATIM)
    set(target duck_${key})
    add_library(${target} STATIC ${sources} "${object}")
    target_include_directories(${target} PUBLIC "${src}" PRIVATE ${LIB_INCLUDES})
    target_compile_definitions(${target} PRIVATE ${LIB_DEFINES})
    if(WIN32)
      set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
      target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
      set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
      target_compile_options(${target} PRIVATE -O2 -ffunction-sections "$<$<COMPILE_LANGUAGE:CXX>:${duck_standard_cxx}>")
    endif()
    set(quic)
    if(LIB_QUIC)
      target_link_libraries(${target} PUBLIC duck_quic)
      set(quic "-DQUIC=$<TARGET_FILE:duck_quic>")
    endif()
    add_custom_command(OUTPUT "${gen}/${NAME}Native.h"
      COMMAND ${CMAKE_COMMAND} "-DNAME=native${NAME}" "-DINPUT=${gen}/${NAME}.dki" "-DLIBRARY=$<TARGET_FILE:${target}>" ${quic}
        "-DOUTPUT=${gen}/${NAME}Native.h" -P "${embed}"
      DEPENDS ${target} "${gen}/${NAME}.dki" "${embed}" "${duck_standard_src}/Interface.h.in"
      VERBATIM)
    target_sources(duck_standard_interfaces PRIVATE "${gen}/${NAME}Native.h")
    string(APPEND includes "#include \"${NAME}/${NAME}Native.h\"\n")
    set(native native${NAME}Interface)
    set(hash native${NAME}Hash)
    set(file "\"$<TARGET_FILE_NAME:${target}>\"")
  endif()

  # The same library for Linux, built here.
  foreach(cpu IN LISTS duck_linux_cpus)
    set(out "${gen}/linux-${cpu}")
    set(library "${out}/libduck_${key}.a")
    set(clang ${duck_linux_clang_${cpu}})
    set(flags ${LIB_INCLUDES} "${src}")
    list(TRANSFORM flags PREPEND "-I")
    list(TRANSFORM LIB_DEFINES PREPEND "-D" OUTPUT_VARIABLE defines)
    set(objects "${out}/${NAME}.dk.o")
    set(commands COMMAND ${clang} -Wno-override-module -c "${out}/${NAME}.ll" -o "${out}/${NAME}.dk.o")
    foreach(source IN LISTS LIB_SOURCES LIB_LINUX_SOURCES)
      get_filename_component(filename "${source}" NAME)
      set(language)
      if(source MATCHES "\\.cpp$")
        set(language ${duck_standard_cxx})
      endif()
      list(APPEND commands COMMAND ${clang} ${language} ${flags} ${defines} -c "${source}" -o "${out}/${filename}.o")
      list(APPEND objects "${out}/${filename}.o")
    endforeach()
    add_custom_command(OUTPUT "${library}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${out}"
      COMMAND duck_std_compiler ${LIB_DUCK_SOURCES} "${out}/${NAME}.ll" "${out}/${NAME}.dki" linux
      ${commands}
      COMMAND ${CMAKE_COMMAND} -E rm -f "${library}"
      COMMAND "${DUCK_LLVM_AR}" rcs "${library}" ${objects}
      DEPENDS duck_std_compiler ${LIB_DUCK_SOURCES} ${LIB_SOURCES} ${LIB_LINUX_SOURCES} ${LIB_HEADERS}
      VERBATIM)
    add_custom_target(duck_${key}_linux_${cpu} ALL
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:duckc>/linux-${cpu}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${library}" "$<TARGET_FILE_DIR:duckc>/linux-${cpu}"
      DEPENDS "${library}"
      VERBATIM)
  endforeach()

  # The browser's: its Duck side compiled here, and the files emcc needs.
  if(LIB_WEB_MODULE)
    set(module "${gen}/web/${NAME}.ll")
    add_custom_command(OUTPUT "${module}" "${gen}/web/${NAME}.dki"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}/web"
      COMMAND duck_std_compiler ${LIB_WEB_MODULE} "${module}" "${gen}/web/${NAME}.dki" wasm64
      DEPENDS duck_std_compiler ${LIB_WEB_MODULE}
      VERBATIM)
    add_custom_command(OUTPUT "${gen}/${NAME}Web.h"
      COMMAND ${CMAKE_COMMAND} "-DNAME=web${NAME}" "-DINPUT=${gen}/web/${NAME}.dki" "-DLIBRARY=${module}"
        "-DOUTPUT=${gen}/${NAME}Web.h" -P "${embed}"
      DEPENDS "${module}" "${gen}/web/${NAME}.dki" "${embed}" "${duck_standard_src}/Interface.h.in"
      VERBATIM)
    set(names "${NAME}.ll")
    foreach(path IN LISTS LIB_WEB_FILES)
      get_filename_component(filename "${path}" NAME)
      list(APPEND names "${filename}")
    endforeach()
    string(JOIN "\n" listing ${names})
    set(list "${CMAKE_CURRENT_BINARY_DIR}/standard/web/${NAME}/files.txt")
    file(CONFIGURE OUTPUT "${list}" CONTENT "${listing}\n" @ONLY)
    set(folder "$<TARGET_FILE_DIR:duckc>/web/${NAME}")
    add_custom_target(duck_${key}_web
      COMMAND ${CMAKE_COMMAND} -E make_directory "${folder}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${module}" ${LIB_WEB_FILES} "${list}" "${folder}"
      DEPENDS "${module}" "${gen}/${NAME}Web.h" ${LIB_WEB_FILES} "${list}"
      VERBATIM)
    add_dependencies(duck_standard_interfaces duck_${key}_web)
    string(APPEND includes "#include \"${NAME}/${NAME}Web.h\"\n")
    set(web web${NAME}Interface)
  endif()

  set_property(GLOBAL APPEND_STRING PROPERTY duck_standard_includes "${includes}")
  set_property(GLOBAL APPEND_STRING PROPERTY duck_standard_rows
    "    {Library::${NAME}, ${native}, ${hash}, ${file}, ${web}},\n")
endfunction()

# Call it after the last library, in the table's order: it writes the header
# that gives duckc each library's interface.
function(duck_standard_libraries_done)
  get_property(includes GLOBAL PROPERTY duck_standard_includes)
  get_property(rows GLOBAL PROPERTY duck_standard_rows)
  file(GENERATE OUTPUT "${duck_standard_gen}/StandardInterfaces.h" CONTENT "#pragma once
// Written by Standard/Libraries.cmake.
#include \"Libraries.h\"
${includes}
namespace duck::standard {
struct Embedded {
  Library id;
  const char *native, *hash, *file; // Its native interface, and the library file beside duckc.
  const char *web;                  // Its wasm64 interface.
};
inline constexpr std::array<Embedded, LibraryCount> embedded{{
${rows}}};
constexpr bool embeddedInOrder() {
  for (std::size_t i = 0; i < LibraryCount; ++i)
    if (static_cast<std::size_t>(embedded[i].id) != i || !embedded[i].web != !!libraries[i].webRefusal) return false;
  return true;
}
static_assert(embeddedInOrder(), \"Libraries.cmake and Libraries.h list the same libraries in the same order, \"
                                 \"and each has either a web build or a reason it has none\");
} // namespace duck::standard
")
  target_include_directories(duck_standard_interfaces PUBLIC "${duck_standard_gen}")
endfunction()

# QUIC with HTTP/3 and WebTransport, which Net and Http link: one archive, so
# a program that uses both has one engine. ngtcp2 and picotls are C.
set(quic "${duck_standard_src}/Quic")
# What ngtcp2's own build would write.
set(quic_generated "${CMAKE_CURRENT_BINARY_DIR}/standard/quic")
set(PACKAGE_VERSION ${quic_ngtcp2_version})
string(REPLACE "." ";" quic_version_parts ${quic_ngtcp2_version})
list(GET quic_version_parts 0 quic_major)
list(GET quic_version_parts 1 quic_minor)
list(GET quic_version_parts 2 quic_patch)
math(EXPR PACKAGE_VERSION_NUM "(${quic_major} << 16) | (${quic_minor} << 8) | ${quic_patch}" OUTPUT_FORMAT HEXADECIMAL)
configure_file("${quic}/vendor/ngtcp2/lib/includes/ngtcp2/version.h.in" "${quic_generated}/ngtcp2/version.h" @ONLY)
file(GLOB quic_ngtcp2 "${quic}/vendor/ngtcp2/lib/*.c")
set(quic_vendor ${quic_ngtcp2} "${quic}/vendor/ngtcp2/crypto/shared.c" "${quic}/vendor/picotls/lib/picotls.c")
set(quic_common Quic Tls Http3 WebTransport Qpack Fields HeaderCoding)
list(TRANSFORM quic_common REPLACE "(.+)" "${quic}/\\1.cpp")
set(quic_linux "${quic}/PrimitivesLinux.cpp" "${quic}/SystemLinux.cpp")
set(quic_windows "${quic}/PrimitivesWindows.cpp" "${quic}/SystemWindows.cpp")
set(quic_includes "${quic}/generated" "${quic_generated}" "${quic}/vendor/ngtcp2/lib/includes" "${quic}/vendor/ngtcp2/crypto/includes"
  "${quic}/vendor/ngtcp2/lib" "${quic}/vendor/ngtcp2/crypto" "${quic}/vendor/picotls/include")
set(quic_defines NGTCP2_STATICLIB BUILDING_NGTCP2 HAVE_CONFIG_H PTLS_HAVE_LOG=0)
file(GLOB quic_headers "${quic}/*.h")

# MSVC cannot compile ngtcp2, whose headers use C11's _Generic in ways it
# refuses, so on Windows clang makes the C objects.
if(WIN32)
  set(quic_objects)
  set(flags ${quic_includes} "${quic}/vendor/picotls/picotlsvs/picotls")
  list(TRANSFORM flags PREPEND "-isystem")
  list(TRANSFORM quic_defines PREPEND "-D" OUTPUT_VARIABLE defines)
  foreach(source IN LISTS quic_vendor ITEMS "${quic}/vendor/picotls/picotlsvs/picotls/wintimeofday.c")
    get_filename_component(filename "${source}" NAME)
    set(object "${duck_standard_gen}/Quic/${filename}.obj")
    add_custom_command(OUTPUT "${object}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${duck_standard_gen}/Quic"
      COMMAND "${DUCK_CLANG}" -O2 -ffunction-sections -w ${flags} ${defines} -D_WINDOWS -DWIN32 -D_CRT_SECURE_NO_WARNINGS
        "-DPTLS_BUILD_ASSERT_EXPR(x)=1" -c "${source}" -o "${object}"
      DEPENDS "${source}" "${quic}/generated/config.h"
      VERBATIM)
    list(APPEND quic_objects "${object}")
  endforeach()
  add_library(duck_quic STATIC ${quic_common} ${quic_windows} ${quic_objects})
  set_property(TARGET duck_quic PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
  target_include_directories(duck_quic SYSTEM PRIVATE ${quic_includes} "${quic}/vendor/picotls/picotlsvs/picotls")
  target_compile_definitions(duck_quic PRIVATE ${quic_defines} _WINDOWS WIN32 _CRT_SECURE_NO_WARNINGS)
else()
  add_library(duck_quic STATIC ${quic_vendor} ${quic_common} ${quic_linux})
  set_target_properties(duck_quic PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 11)
  target_include_directories(duck_quic SYSTEM PRIVATE ${quic_includes})
  target_compile_definitions(duck_quic PRIVATE ${quic_defines} _GNU_SOURCE)
  target_compile_options(duck_quic PRIVATE -O2 -ffunction-sections "$<$<COMPILE_LANGUAGE:CXX>:${duck_standard_cxx}>")
  set_source_files_properties(${quic_vendor} PROPERTIES COMPILE_OPTIONS -w)
endif()

foreach(cpu IN LISTS duck_linux_cpus)
  set(out "${duck_standard_gen}/Quic/linux-${cpu}")
  set(flags ${quic_includes})
  list(TRANSFORM flags PREPEND "-isystem")
  list(TRANSFORM quic_defines PREPEND "-D" OUTPUT_VARIABLE defines)
  set(objects)
  foreach(source IN LISTS quic_vendor quic_common quic_linux)
    get_filename_component(filename "${source}" NAME)
    set(language -w)
    if(source MATCHES "\\.cpp$")
      set(language ${duck_standard_cxx})
    endif()
    add_custom_command(OUTPUT "${out}/${filename}.o"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${out}"
      COMMAND ${duck_linux_clang_${cpu}} ${language} ${flags} ${defines} -D_GNU_SOURCE -c "${source}" -o "${out}/${filename}.o"
      DEPENDS "${source}" ${quic_headers}
      VERBATIM)
    list(APPEND objects "${out}/${filename}.o")
  endforeach()
  add_custom_command(OUTPUT "${out}/libduck_quic.a"
    COMMAND ${CMAKE_COMMAND} -E rm -f "${out}/libduck_quic.a"
    COMMAND "${DUCK_LLVM_AR}" rcs "${out}/libduck_quic.a" ${objects}
    DEPENDS ${objects}
    VERBATIM)
  add_custom_target(duck_quic_linux_${cpu} ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:duckc>/linux-${cpu}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${out}/libduck_quic.a" "$<TARGET_FILE_DIR:duckc>/linux-${cpu}"
    DEPENDS "${out}/libduck_quic.a"
    VERBATIM)
endforeach()

duck_standard_library(Net
  QUIC
  DUCK_SOURCES WebTransport.dk
  SOURCES Channel.cpp
  WINDOWS_SOURCES Windows.cpp
  LINUX_SOURCES Linux.cpp
  HEADERS Channel.h
  WEB_MODULE WebTransport.dk WebReceive.dk
  WEB_FILES WebTransport.js)
set(mono vendor/monocypher/src)
duck_standard_library(Crypto
  SOURCES Crypto.cpp ${mono}/monocypher.c ${mono}/optional/monocypher-ed25519.c
  INCLUDES ${mono} ${mono}/optional
  HEADERS ${mono}/monocypher.h ${mono}/optional/monocypher-ed25519.h
  WEB_MODULE Crypto.dk
  WEB_FILES Crypto.cpp ${mono}/monocypher.c ${mono}/monocypher.h ${mono}/optional/monocypher-ed25519.c
    ${mono}/optional/monocypher-ed25519.h vendor/monocypher/LICENCE.md)
# DB.cpp, the MySQL-syntax translator (Sql.cpp) and SQLite. Postgres's libpq
# is loaded when a program connects.
duck_standard_library(DB
  SOURCES DB.cpp Sql.cpp vendor/sqlite/sqlite3.c
  INCLUDES vendor/sqlite
  DEFINES SQLITE_ENABLE_MATH_FUNCTIONS SQLITE_THREADSAFE=1 SQLITE_DQS=0 SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_OMIT_LOAD_EXTENSION SQLITE_LIKE_DOESNT_MATCH_BLOBS
  HEADERS DB.h Sql.h vendor/sqlite/sqlite3.h)
# WinHTTP on Windows, libcurl loaded at run time on Linux, fetch in a browser.
duck_standard_library(Http
  QUIC
  SOURCES Http.cpp Server.cpp ServerTls.cpp Hpack.cpp
  HEADERS ServerParts.h ../Quic/Http3.h ../Quic/Fields.h ../Quic/HeaderCoding.h ../Quic/Bytes.h
  WEB_MODULE Http.dk
  WEB_FILES HttpFetch.js)
duck_standard_library(Json
  SOURCES Json.cpp
  WEB_MODULE Json.dk
  WEB_FILES Json.cpp)
duck_standard_libraries_done()
