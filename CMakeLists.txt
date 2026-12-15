cmake_minimum_required(VERSION 3.20)
project(Duck VERSION 0.1.0 LANGUAGES C CXX)

set(DUCK_COMPILER_SOURCES
  Lexer.cpp Preprocessor.cpp Parser.cpp Frontend.cpp Symbols.cpp
  Semantics.cpp Codegen.cpp Pipeline.cpp TextRuntime.cpp HeapRuntime.cpp
  CalendarRuntime.cpp WideRuntime.cpp BigRuntime.cpp
  DecimalRuntime.cpp CollectionRuntime.cpp
  Scheduling.cpp TaskRuntime.cpp FuncRuntime.cpp
  CompileTime.cpp TestRuntime.cpp MarkupRuntime.cpp ScopeRuntime.cpp FileRuntime.cpp
  Interface.cpp NodePool.cpp DeterministicMath.cpp NumberText.cpp)
list(TRANSFORM DUCK_COMPILER_SOURCES PREPEND Compiler/Private/)
# SQL"..." literals are checked with the DB runtime's translator.
list(APPEND DUCK_COMPILER_SOURCES Standard/DB/Sql.cpp)
add_library(duck_compiler ${DUCK_COMPILER_SOURCES})
# Compile-time Math must round each operation exactly as the emitted IR does.
if(MSVC)
  set_source_files_properties(Compiler/Private/DeterministicMath.cpp PROPERTIES COMPILE_OPTIONS "/fp:precise")
else()
  set_source_files_properties(Compiler/Private/DeterministicMath.cpp PROPERTIES COMPILE_OPTIONS "-ffp-contract=off;-fno-fast-math")
endif()
target_compile_features(duck_compiler PUBLIC cxx_std_17)
target_include_directories(duck_compiler PUBLIC Compiler/Public PRIVATE Compiler/Private Standard/DB)
add_executable(duckc Compiler/Private/main.cpp)
target_link_libraries(duckc PRIVATE duck_compiler)
add_executable(duck BuildTool/main.cpp BuildTool/Process.cpp)
target_compile_features(duck PRIVATE cxx_std_17)
target_compile_definitions(duck PRIVATE DUCK_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
find_package(Threads REQUIRED)
target_link_libraries(duck PRIVATE Threads::Threads)
target_link_libraries(duckc PRIVATE Threads::Threads)
target_link_libraries(duck_compiler PUBLIC Threads::Threads)
if(MSVC)
  target_compile_options(duck_compiler PRIVATE /W4 /permissive-)
  target_compile_options(duck PRIVATE /W4 /permissive- /utf-8)
else()
  target_compile_options(duck_compiler PRIVATE -Wall -Wextra -Wpedantic)
  target_compile_options(duck PRIVATE -Wall -Wextra -Wpedantic)
  if(MINGW)
    target_link_options(duck PRIVATE -municode)
  endif()
endif()

# What duckq keeps about a source file, and the index files it goes into. duckc
# writes them too, so a build leaves them ready. They only fit the front end
# that made them, which FrontendId.h names: a hash of these sources.
set(duck_facts_sources Tools/Query/Facts.cpp Tools/Query/Facts.h Tools/Query/Store.cpp Tools/Query/Store.h)
set(duck_frontend_sources ${duck_facts_sources} Compiler/Public/Syntax.h Compiler/Public/Pipeline.h Compiler/Public/Frontend.h
  Compiler/Private/Lexer.cpp Compiler/Private/Preprocessor.cpp Compiler/Private/Parser.cpp Compiler/Private/Frontend.cpp
  Compiler/Private/Literals.h Compiler/Private/Unicode.h Standard/DB/Sql.cpp)
list(TRANSFORM duck_frontend_sources PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/)
set(duck_frontend_id ${CMAKE_CURRENT_BINARY_DIR}/query/FrontendId.h)
string(JOIN "|" duck_frontend_list ${duck_frontend_sources})
add_custom_command(OUTPUT ${duck_frontend_id}
  COMMAND ${CMAKE_COMMAND} "-DSOURCES=${duck_frontend_list}" -DOUTPUT=${duck_frontend_id}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/Tools/Query/FrontendId.cmake
  DEPENDS ${duck_frontend_sources} Tools/Query/FrontendId.cmake VERBATIM)
add_library(duck_facts STATIC ${duck_facts_sources} ${duck_frontend_id})
target_link_libraries(duck_facts PUBLIC duck_compiler)
target_link_libraries(duckc PRIVATE duck_facts)
target_include_directories(duck_facts PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/query)

# duckq searches a project's code by shape: it parses the sources that could
# match with the compiler front end and reads projects as the build tool does.
add_executable(duckq Tools/Query/main.cpp Tools/Query/Command.cpp Tools/Query/Server.cpp Tools/Query/Plan.cpp Tools/Query/Index.cpp
  Tools/Query/Query.cpp Tools/Query/Search.cpp Tools/Query/Places.cpp Tools/Query/Request.cpp Tools/Query/Read.cpp Tools/Query/Hints.cpp Tools/Query/Output.cpp)
target_link_libraries(duckq PRIVATE duck_facts)
# The standard library's sources, read for its container names.
target_compile_definitions(duckq PRIVATE DUCK_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
# A folder on PATH to keep a copy of duckq in, so it runs from anywhere. Adding
# the build folder to PATH instead would also change which duckc `duck` finds.
set(DUCKQ_INSTALL_DIR "" CACHE PATH "Folder on PATH that each Release build copies duckq into")
if(DUCKQ_INSTALL_DIR)
  add_custom_command(TARGET duckq POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DCONFIG=$<CONFIG> -DFROM=$<TARGET_FILE:duckq> -DTO=${DUCKQ_INSTALL_DIR}/$<TARGET_FILE_NAME:duckq>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/Tools/Query/Install.cmake
    VERBATIM)
endif()
if(MSVC)
  target_compile_options(duck_facts PRIVATE /W4 /permissive- /utf-8)
  target_compile_options(duckq PRIVATE /W4 /permissive- /utf-8)
else()
  target_compile_options(duck_facts PRIVATE -Wall -Wextra -Wpedantic)
  target_compile_options(duckq PRIVATE -Wall -Wextra -Wpedantic)
  if(MINGW)
    target_link_options(duckq PRIVATE -municode)
  endif()
endif()

# clang compiles the IR duckc emits. apt.llvm.org installs it with its version
# in the name, so look for those too.
set(duck_clang_names clang)
foreach(version RANGE 30 18 -1)
  list(APPEND duck_clang_names clang-${version})
endforeach()
find_program(DUCK_CLANG NAMES ${duck_clang_names} HINTS "C:/Program Files/LLVM/bin" REQUIRED)

add_executable(duck_std_compiler Standard/Compile.cpp)
target_link_libraries(duck_std_compiler PRIVATE duck_compiler)
set(net_src "${CMAKE_CURRENT_SOURCE_DIR}/Standard/Net")
set(net_gen "${CMAKE_CURRENT_BINARY_DIR}/standard/$<CONFIG>")
# Crypto is built like Net: Crypto.dk, its native side and Monocypher make one
# runtime library that duckc links into programs that use Crypto.
set(crypto_src "${CMAKE_CURRENT_SOURCE_DIR}/Standard/Crypto")
set(crypto_gen "${net_gen}")
set(crypto_native Standard/Crypto/Crypto.cpp Standard/Crypto/vendor/monocypher/monocypher.c
  Standard/Crypto/vendor/monocypher/monocypher-ed25519.c)
# DB too: DB.dk, its native side (DB.cpp), the MySQL-syntax translator
# (Sql.cpp) and SQLite. Postgres's libpq is loaded when a program connects.
set(db_src "${CMAKE_CURRENT_SOURCE_DIR}/Standard/DB")
set(db_native Standard/DB/DB.cpp Standard/DB/Sql.cpp Standard/DB/vendor/sqlite/sqlite3.c)
# Http: Http.dk and Http.cpp (WinHTTP on Windows, libcurl loaded at run time
# on Linux).
set(http_src "${CMAKE_CURRENT_SOURCE_DIR}/Standard/Http")
# Json: Json.dk and its parser and writer, Json.cpp.
set(json_src "${CMAKE_CURRENT_SOURCE_DIR}/Standard/Json")
set(db_sqlite_options SQLITE_ENABLE_MATH_FUNCTIONS SQLITE_THREADSAFE=1 SQLITE_DQS=0 SQLITE_DEFAULT_MEMSTATUS=0
  SQLITE_OMIT_LOAD_EXTENSION SQLITE_LIKE_DOESNT_MATCH_BLOBS)
add_custom_command(OUTPUT "${net_gen}/WebTransport.ll" "${net_gen}/WebTransport.dki" "${net_gen}/WebInterface.h"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
  COMMAND duck_std_compiler "${net_src}/WebTransport.dk" "${net_gen}/WebTransport.ll" "${net_gen}/WebTransport.dki" wasm64
  COMMAND ${CMAKE_COMMAND} "-DINPUT=${net_gen}/WebTransport.dki" "-DLIBRARY=${net_gen}/WebTransport.ll"
    "-DTEMPLATE=${net_src}/WebInterface.h.in" "-DOUTPUT=${net_gen}/WebInterface.h" -P "${net_src}/Embed.cmake"
  DEPENDS duck_std_compiler "${net_src}/WebTransport.dk" "${net_src}/WebInterface.h.in" "${net_src}/Embed.cmake"
  VERBATIM)
# Http for wasm64: the same Http.dk over the browser's fetch (HttpFetch.js).
add_custom_command(OUTPUT "${net_gen}/HttpWeb.ll" "${net_gen}/HttpWeb.dki" "${net_gen}/WebHttpInterface.h"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
  COMMAND duck_std_compiler "${http_src}/Http.dk" "${net_gen}/HttpWeb.ll" "${net_gen}/HttpWeb.dki" wasm64
  COMMAND ${CMAKE_COMMAND} "-DINPUT=${net_gen}/HttpWeb.dki" "-DLIBRARY=${net_gen}/HttpWeb.ll"
    "-DTEMPLATE=${http_src}/WebInterface.h.in" "-DOUTPUT=${net_gen}/WebHttpInterface.h" -P "${net_src}/Embed.cmake"
  DEPENDS duck_std_compiler "${http_src}/Http.dk" "${http_src}/WebInterface.h.in" "${net_src}/Embed.cmake"
  VERBATIM)
# Json for wasm64: Json.dk built here, and Json.cpp, which needs only the C
# library, shipped as JsonWeb.cpp for emcc to compile when it links.
add_custom_command(OUTPUT "${net_gen}/JsonWeb.ll" "${net_gen}/JsonWeb.dki" "${net_gen}/WebJsonInterface.h"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
  COMMAND duck_std_compiler "${json_src}/Json.dk" "${net_gen}/JsonWeb.ll" "${net_gen}/JsonWeb.dki" wasm64
  COMMAND ${CMAKE_COMMAND} "-DINPUT=${net_gen}/JsonWeb.dki" "-DLIBRARY=${net_gen}/JsonWeb.ll"
    "-DTEMPLATE=${json_src}/WebInterface.h.in" "-DOUTPUT=${net_gen}/WebJsonInterface.h" -P "${net_src}/Embed.cmake"
  DEPENDS duck_std_compiler "${json_src}/Json.dk" "${json_src}/WebInterface.h.in" "${net_src}/Embed.cmake"
  VERBATIM)
add_custom_target(duck_web_net
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${net_gen}/WebTransport.ll" "${net_src}/WebTransport.js"
    "${net_gen}/HttpWeb.ll" "${http_src}/HttpFetch.js" "${net_gen}/JsonWeb.ll" "$<TARGET_FILE_DIR:duckc>"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${json_src}/Json.cpp" "$<TARGET_FILE_DIR:duckc>/JsonWeb.cpp"
  DEPENDS "${net_gen}/WebInterface.h" "${net_gen}/WebHttpInterface.h" "${http_src}/HttpFetch.js"
    "${net_gen}/WebJsonInterface.h" "${json_src}/Json.cpp"
  VERBATIM)
add_dependencies(duckc duck_web_net)
target_include_directories(duckc PRIVATE "${net_gen}")

if(WIN32)
  enable_language(RC)
  target_sources(duckc PRIVATE Branding/duckc.rc)
  target_include_directories(duckc PRIVATE Branding)
  target_sources(duck PRIVATE Branding/duckc.rc)
  target_include_directories(duck PRIVATE Branding)
  target_sources(duckq PRIVATE Branding/duckc.rc)
  target_include_directories(duckq PRIVATE Branding)
  # duck test links this resource into each test runner it builds.
  add_custom_command(TARGET duck POST_BUILD
    COMMAND "${CMAKE_RC_COMPILER}" /nologo /I "${CMAKE_CURRENT_SOURCE_DIR}/Branding"
      /fo "$<TARGET_FILE_DIR:duck>/duck.res" "${CMAKE_CURRENT_SOURCE_DIR}/Branding/duckc.rc"
    VERBATIM)
  add_custom_command(OUTPUT "${net_gen}/Net.obj" "${net_gen}/Net.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
    COMMAND duck_std_compiler "${net_src}/Net.dk" "${net_gen}/Net.ll" "${net_gen}/Net.dki"
    COMMAND "${DUCK_CLANG}" -O2 -c "${net_gen}/Net.ll" -o "${net_gen}/Net.obj"
    DEPENDS duck_std_compiler "${net_src}/Net.dk"
    VERBATIM)
  add_library(duck_net STATIC Standard/Net/Windows.cpp Standard/Net/Channel.cpp "${net_gen}/Net.obj")
  set_property(TARGET duck_net PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
  add_custom_command(OUTPUT "${crypto_gen}/Crypto.obj" "${crypto_gen}/Crypto.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${crypto_gen}"
    COMMAND duck_std_compiler "${crypto_src}/Crypto.dk" "${crypto_gen}/Crypto.ll" "${crypto_gen}/Crypto.dki"
    COMMAND "${DUCK_CLANG}" -O2 -c "${crypto_gen}/Crypto.ll" -o "${crypto_gen}/Crypto.obj"
    DEPENDS duck_std_compiler "${crypto_src}/Crypto.dk"
    VERBATIM)
  add_library(duck_crypto STATIC ${crypto_native} "${crypto_gen}/Crypto.obj")
  set_property(TARGET duck_crypto PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
  add_custom_command(OUTPUT "${net_gen}/DB.obj" "${net_gen}/DB.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
    COMMAND duck_std_compiler "${db_src}/DB.dk" "${net_gen}/DB.ll" "${net_gen}/DB.dki"
    COMMAND "${DUCK_CLANG}" -O2 -c "${net_gen}/DB.ll" -o "${net_gen}/DB.obj"
    DEPENDS duck_std_compiler "${db_src}/DB.dk"
    VERBATIM)
  add_library(duck_db STATIC ${db_native} "${net_gen}/DB.obj")
  set_property(TARGET duck_db PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
  target_compile_definitions(duck_db PRIVATE _CRT_SECURE_NO_WARNINGS)
  add_custom_command(OUTPUT "${net_gen}/Http.obj" "${net_gen}/Http.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
    COMMAND duck_std_compiler "${http_src}/Http.dk" "${net_gen}/Http.ll" "${net_gen}/Http.dki"
    COMMAND "${DUCK_CLANG}" -O2 -c "${net_gen}/Http.ll" -o "${net_gen}/Http.obj"
    DEPENDS duck_std_compiler "${http_src}/Http.dk"
    VERBATIM)
  add_library(duck_http STATIC Standard/Http/Http.cpp Standard/Http/Server.cpp Standard/Http/ServerTls.cpp Standard/Http/Hpack.cpp "${net_gen}/Http.obj")
  set_property(TARGET duck_http PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
  target_compile_definitions(duck_http PRIVATE _CRT_SECURE_NO_WARNINGS)
  add_custom_command(OUTPUT "${net_gen}/Json.obj" "${net_gen}/Json.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
    COMMAND duck_std_compiler "${json_src}/Json.dk" "${net_gen}/Json.ll" "${net_gen}/Json.dki"
    COMMAND "${DUCK_CLANG}" -O2 -c "${net_gen}/Json.ll" -o "${net_gen}/Json.obj"
    DEPENDS duck_std_compiler "${json_src}/Json.dk"
    VERBATIM)
  add_library(duck_json STATIC Standard/Json/Json.cpp "${net_gen}/Json.obj")
  set_property(TARGET duck_json PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
  target_compile_definitions(duck_json PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(UNIX AND NOT APPLE)
  # Linux: libduck_net.a beside duckc. Duck programs link it through the
  # dependent libraries duckc writes, which lld reads. It needs only the C
  # library: no C++ runtime, exceptions or RTTI.
  add_custom_command(OUTPUT "${net_gen}/Net.o" "${net_gen}/Net.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
    COMMAND duck_std_compiler "${net_src}/Net.dk" "${net_gen}/Net.ll" "${net_gen}/Net.dki"
    COMMAND "${DUCK_CLANG}" -O2 -fPIC -c "${net_gen}/Net.ll" -o "${net_gen}/Net.o"
    DEPENDS duck_std_compiler "${net_src}/Net.dk"
    VERBATIM)
  add_library(duck_net STATIC Standard/Net/Linux.cpp Standard/Net/Channel.cpp "${net_gen}/Net.o")
  set_target_properties(duck_net PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_features(duck_net PRIVATE cxx_std_17)
  target_compile_options(duck_net PRIVATE -O2 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall -Wextra)
  add_custom_command(OUTPUT "${crypto_gen}/Crypto.o" "${crypto_gen}/Crypto.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${crypto_gen}"
    COMMAND duck_std_compiler "${crypto_src}/Crypto.dk" "${crypto_gen}/Crypto.ll" "${crypto_gen}/Crypto.dki"
    COMMAND "${DUCK_CLANG}" -O2 -fPIC -c "${crypto_gen}/Crypto.ll" -o "${crypto_gen}/Crypto.o"
    DEPENDS duck_std_compiler "${crypto_src}/Crypto.dk"
    VERBATIM)
  add_library(duck_crypto STATIC ${crypto_native} "${crypto_gen}/Crypto.o")
  set_target_properties(duck_crypto PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_options(duck_crypto PRIVATE -O2 $<$<COMPILE_LANGUAGE:CXX>:-std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics>)
  add_custom_command(OUTPUT "${net_gen}/DB.o" "${net_gen}/DB.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
    COMMAND duck_std_compiler "${db_src}/DB.dk" "${net_gen}/DB.ll" "${net_gen}/DB.dki"
    COMMAND "${DUCK_CLANG}" -O2 -fPIC -c "${net_gen}/DB.ll" -o "${net_gen}/DB.o"
    DEPENDS duck_std_compiler "${db_src}/DB.dk"
    VERBATIM)
  add_library(duck_db STATIC ${db_native} "${net_gen}/DB.o")
  set_target_properties(duck_db PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_options(duck_db PRIVATE -O2 $<$<COMPILE_LANGUAGE:CXX>:-std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall>)
  add_custom_command(OUTPUT "${net_gen}/Http.o" "${net_gen}/Http.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
    COMMAND duck_std_compiler "${http_src}/Http.dk" "${net_gen}/Http.ll" "${net_gen}/Http.dki"
    COMMAND "${DUCK_CLANG}" -O2 -fPIC -c "${net_gen}/Http.ll" -o "${net_gen}/Http.o"
    DEPENDS duck_std_compiler "${http_src}/Http.dk"
    VERBATIM)
  add_library(duck_http STATIC Standard/Http/Http.cpp Standard/Http/Server.cpp Standard/Http/ServerTls.cpp Standard/Http/Hpack.cpp "${net_gen}/Http.o")
  set_target_properties(duck_http PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_options(duck_http PRIVATE -O2 -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall -Wextra)
  add_custom_command(OUTPUT "${net_gen}/Json.o" "${net_gen}/Json.dki"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${net_gen}"
    COMMAND duck_std_compiler "${json_src}/Json.dk" "${net_gen}/Json.ll" "${net_gen}/Json.dki"
    COMMAND "${DUCK_CLANG}" -O2 -fPIC -c "${net_gen}/Json.ll" -o "${net_gen}/Json.o"
    DEPENDS duck_std_compiler "${json_src}/Json.dk"
    VERBATIM)
  add_library(duck_json STATIC Standard/Json/Json.cpp "${net_gen}/Json.o")
  set_target_properties(duck_json PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_options(duck_json PRIVATE -O2 -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall -Wextra)
endif()
if(TARGET duck_json)
  add_custom_command(OUTPUT "${net_gen}/JsonInterface.h"
    COMMAND ${CMAKE_COMMAND} "-DINPUT=${net_gen}/Json.dki" "-DLIBRARY=$<TARGET_FILE:duck_json>"
      "-DTEMPLATE=${json_src}/Interface.h.in" "-DOUTPUT=${net_gen}/JsonInterface.h" -P "${net_src}/Embed.cmake"
    DEPENDS duck_json "${net_gen}/Json.dki" "${json_src}/Interface.h.in" "${net_src}/Embed.cmake"
    VERBATIM)
  target_sources(duckc PRIVATE "${net_gen}/JsonInterface.h")
  target_compile_definitions(duckc PRIVATE DUCK_JSON_LIBRARY="$<TARGET_FILE_NAME:duck_json>")
endif()
if(TARGET duck_http)
  add_custom_command(OUTPUT "${net_gen}/HttpInterface.h"
    COMMAND ${CMAKE_COMMAND} "-DINPUT=${net_gen}/Http.dki" "-DLIBRARY=$<TARGET_FILE:duck_http>"
      "-DTEMPLATE=${http_src}/Interface.h.in" "-DOUTPUT=${net_gen}/HttpInterface.h" -P "${net_src}/Embed.cmake"
    DEPENDS duck_http "${net_gen}/Http.dki" "${http_src}/Interface.h.in" "${net_src}/Embed.cmake"
    VERBATIM)
  target_sources(duckc PRIVATE "${net_gen}/HttpInterface.h")
  target_compile_definitions(duckc PRIVATE DUCK_HTTP_LIBRARY="$<TARGET_FILE_NAME:duck_http>")
endif()
if(TARGET duck_db)
  target_include_directories(duck_db PUBLIC "${db_src}" PRIVATE "${db_src}/vendor/sqlite")
  target_compile_definitions(duck_db PRIVATE ${db_sqlite_options})
  add_custom_command(OUTPUT "${net_gen}/DBInterface.h"
    COMMAND ${CMAKE_COMMAND} "-DINPUT=${net_gen}/DB.dki" "-DLIBRARY=$<TARGET_FILE:duck_db>"
      "-DTEMPLATE=${db_src}/Interface.h.in" "-DOUTPUT=${net_gen}/DBInterface.h" -P "${net_src}/Embed.cmake"
    DEPENDS duck_db "${net_gen}/DB.dki" "${db_src}/Interface.h.in" "${net_src}/Embed.cmake"
    VERBATIM)
  target_sources(duckc PRIVATE "${net_gen}/DBInterface.h")
  target_compile_definitions(duckc PRIVATE DUCK_DB_LIBRARY="$<TARGET_FILE_NAME:duck_db>")
endif()
if(TARGET duck_crypto)
  target_include_directories(duck_crypto PRIVATE "${crypto_src}/vendor/monocypher")
  add_custom_command(OUTPUT "${crypto_gen}/CryptoInterface.h"
    COMMAND ${CMAKE_COMMAND} "-DINPUT=${crypto_gen}/Crypto.dki" "-DLIBRARY=$<TARGET_FILE:duck_crypto>"
      "-DTEMPLATE=${crypto_src}/Interface.h.in" "-DOUTPUT=${crypto_gen}/CryptoInterface.h" -P "${net_src}/Embed.cmake"
    DEPENDS duck_crypto "${crypto_gen}/Crypto.dki" "${crypto_src}/Interface.h.in" "${net_src}/Embed.cmake"
    VERBATIM)
  target_sources(duckc PRIVATE "${crypto_gen}/CryptoInterface.h")
  target_compile_definitions(duckc PRIVATE DUCK_CRYPTO_LIBRARY="$<TARGET_FILE_NAME:duck_crypto>")
endif()
if(TARGET duck_net)
  add_custom_command(OUTPUT "${net_gen}/NetInterface.h"
    COMMAND ${CMAKE_COMMAND} "-DINPUT=${net_gen}/Net.dki" "-DLIBRARY=$<TARGET_FILE:duck_net>"
      "-DTEMPLATE=${net_src}/Interface.h.in" "-DOUTPUT=${net_gen}/NetInterface.h" -P "${net_src}/Embed.cmake"
    DEPENDS duck_net "${net_gen}/Net.dki" "${net_src}/Interface.h.in" "${net_src}/Embed.cmake"
    VERBATIM)
  target_sources(duckc PRIVATE "${net_gen}/NetInterface.h")
  target_compile_definitions(duckc PRIVATE DUCK_NET_LIBRARY="$<TARGET_FILE_NAME:duck_net>")
endif()

# Linux programs built from Windows (duck build --target linux) link a Linux
# build of the Net runtime: linux-<cpu>/libduck_net.a beside duckc. Each entry
# of DUCK_LINUX_SYSROOTS is an unpacked Tools/linux-sysroot.sh archive; its CPU
# comes from the GCC folder inside it.
set(DUCK_LINUX_SYSROOTS "" CACHE STRING "Linux sysroots to build the Net runtime for (semicolon-separated)")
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
    set(gen "${net_gen}/linux-${cpu}")
    set(cross --target=${triples} "--sysroot=${sysroot}" -O2 -fPIC)
    set(cxx ${cross} -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall -Wextra)
    add_custom_command(OUTPUT "${gen}/libduck_net.a"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
      COMMAND duck_std_compiler "${net_src}/Net.dk" "${gen}/Net.ll" "${gen}/Net.dki" linux
      COMMAND "${DUCK_CLANG}" ${cross} -Wno-override-module -c "${gen}/Net.ll" -o "${gen}/Net.o"
      COMMAND "${DUCK_CLANG}" ${cxx} -c "${net_src}/Linux.cpp" -o "${gen}/Linux.o"
      COMMAND "${DUCK_CLANG}" ${cxx} -c "${net_src}/Channel.cpp" -o "${gen}/Channel.o"
      COMMAND ${CMAKE_COMMAND} -E rm -f "${gen}/libduck_net.a"
      COMMAND "${DUCK_LLVM_AR}" rcs "${gen}/libduck_net.a" "${gen}/Net.o" "${gen}/Linux.o" "${gen}/Channel.o"
      DEPENDS duck_std_compiler "${net_src}/Net.dk" "${net_src}/Linux.cpp" "${net_src}/Channel.cpp"
        "${net_src}/Channel.h"
      VERBATIM)
    set(mono "${crypto_src}/vendor/monocypher")
    add_custom_command(OUTPUT "${gen}/libduck_crypto.a"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
      COMMAND duck_std_compiler "${crypto_src}/Crypto.dk" "${gen}/Crypto.ll" "${gen}/Crypto.dki" linux
      COMMAND "${DUCK_CLANG}" ${cross} -Wno-override-module -c "${gen}/Crypto.ll" -o "${gen}/CryptoDuck.o"
      COMMAND "${DUCK_CLANG}" ${cxx} "-I${mono}" -c "${crypto_src}/Crypto.cpp" -o "${gen}/Crypto.o"
      COMMAND "${DUCK_CLANG}" ${cross} -std=c99 -c "${mono}/monocypher.c" -o "${gen}/monocypher.o"
      COMMAND "${DUCK_CLANG}" ${cross} -std=c99 "-I${mono}" -c "${mono}/monocypher-ed25519.c" -o "${gen}/monocypher-ed25519.o"
      COMMAND ${CMAKE_COMMAND} -E rm -f "${gen}/libduck_crypto.a"
      COMMAND "${DUCK_LLVM_AR}" rcs "${gen}/libduck_crypto.a" "${gen}/CryptoDuck.o" "${gen}/Crypto.o" "${gen}/monocypher.o"
        "${gen}/monocypher-ed25519.o"
      DEPENDS duck_std_compiler "${crypto_src}/Crypto.dk" "${crypto_src}/Crypto.cpp" "${mono}/monocypher.c"
        "${mono}/monocypher-ed25519.c" "${mono}/monocypher.h" "${mono}/monocypher-ed25519.h"
      VERBATIM)
    set(sqlite "${db_src}/vendor/sqlite")
    list(TRANSFORM db_sqlite_options PREPEND "-D" OUTPUT_VARIABLE sqlite_defines)
    add_custom_command(OUTPUT "${gen}/libduck_db.a"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
      COMMAND duck_std_compiler "${db_src}/DB.dk" "${gen}/DB.ll" "${gen}/DB.dki" linux
      COMMAND "${DUCK_CLANG}" ${cross} -Wno-override-module -c "${gen}/DB.ll" -o "${gen}/DBDuck.o"
      COMMAND "${DUCK_CLANG}" ${cxx} "-I${db_src}" "-I${sqlite}" -c "${db_src}/DB.cpp" -o "${gen}/DB.o"
      COMMAND "${DUCK_CLANG}" ${cxx} "-I${db_src}" -c "${db_src}/Sql.cpp" -o "${gen}/Sql.o"
      COMMAND "${DUCK_CLANG}" ${cross} ${sqlite_defines} -c "${sqlite}/sqlite3.c" -o "${gen}/sqlite3.o"
      COMMAND ${CMAKE_COMMAND} -E rm -f "${gen}/libduck_db.a"
      COMMAND "${DUCK_LLVM_AR}" rcs "${gen}/libduck_db.a" "${gen}/DBDuck.o" "${gen}/DB.o" "${gen}/Sql.o" "${gen}/sqlite3.o"
      DEPENDS duck_std_compiler "${db_src}/DB.dk" "${db_src}/DB.cpp" "${db_src}/Sql.cpp" "${db_src}/Sql.h"
        "${sqlite}/sqlite3.c" "${sqlite}/sqlite3.h"
      VERBATIM)
    add_custom_command(OUTPUT "${gen}/libduck_http.a"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
      COMMAND duck_std_compiler "${http_src}/Http.dk" "${gen}/Http.ll" "${gen}/Http.dki" linux
      COMMAND "${DUCK_CLANG}" ${cross} -Wno-override-module -c "${gen}/Http.ll" -o "${gen}/HttpDuck.o"
      COMMAND "${DUCK_CLANG}" ${cxx} -c "${http_src}/Http.cpp" -o "${gen}/Http.o"
      COMMAND ${CMAKE_COMMAND} -E rm -f "${gen}/libduck_http.a"
      COMMAND "${DUCK_LLVM_AR}" rcs "${gen}/libduck_http.a" "${gen}/HttpDuck.o" "${gen}/Http.o"
      DEPENDS duck_std_compiler "${http_src}/Http.dk" "${http_src}/Http.cpp"
      VERBATIM)
    add_custom_command(OUTPUT "${gen}/libduck_json.a"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
      COMMAND duck_std_compiler "${json_src}/Json.dk" "${gen}/Json.ll" "${gen}/Json.dki" linux
      COMMAND "${DUCK_CLANG}" ${cross} -Wno-override-module -c "${gen}/Json.ll" -o "${gen}/JsonDuck.o"
      COMMAND "${DUCK_CLANG}" ${cxx} -c "${json_src}/Json.cpp" -o "${gen}/Json.o"
      COMMAND ${CMAKE_COMMAND} -E rm -f "${gen}/libduck_json.a"
      COMMAND "${DUCK_LLVM_AR}" rcs "${gen}/libduck_json.a" "${gen}/JsonDuck.o" "${gen}/Json.o"
      DEPENDS duck_std_compiler "${json_src}/Json.dk" "${json_src}/Json.cpp"
      VERBATIM)
    add_custom_target(duck_net_linux_${cpu} ALL
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:duckc>/linux-${cpu}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${gen}/libduck_net.a" "${gen}/libduck_crypto.a" "${gen}/libduck_db.a"
        "${gen}/libduck_http.a" "${gen}/libduck_json.a" "$<TARGET_FILE_DIR:duckc>/linux-${cpu}"
      DEPENDS "${gen}/libduck_net.a" "${gen}/libduck_crypto.a" "${gen}/libduck_db.a" "${gen}/libduck_http.a"
        "${gen}/libduck_json.a"
      VERBATIM)
  endforeach()
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(duck_stage_tests Tests/stages.cpp)
  target_link_libraries(duck_stage_tests PRIVATE duck_compiler Threads::Threads)
  add_test(NAME compiler.stages COMMAND duck_stage_tests)
  if(TARGET duck_db)
    add_executable(duck_db_check Tests/DbCheck.cpp)
    target_link_libraries(duck_db_check PRIVATE duck_db)
    if(MSVC)
      set_property(TARGET duck_db_check PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
      target_compile_definitions(duck_db_check PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
      target_link_libraries(duck_db_check PRIVATE m ${CMAKE_DL_LIBS} Threads::Threads)
    endif()
  endif()
  add_executable(duck_math_eval Tests/DeterministicMathEval.cpp)
  target_include_directories(duck_math_eval PRIVATE Compiler/Private)
  target_link_libraries(duck_math_eval PRIVATE duck_compiler)
  # Tests compile and link with plain clang commands. On Linux the link goes
  # through lld, which reads the libraries duckc names in each object.
  set(DUCK_TEST_CLANG "${DUCK_CLANG}")
  if(UNIX AND NOT APPLE)
    set(DUCK_TEST_CLANG "${CMAKE_CURRENT_BINARY_DIR}/duck-clang")
    file(WRITE "${DUCK_TEST_CLANG}"
      "#!/bin/sh\nexec \"${DUCK_CLANG}\" -fuse-ld=lld -Wno-unused-command-line-argument \"$@\"\n")
    file(CHMOD "${DUCK_TEST_CLANG}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
      WORLD_READ WORLD_EXECUTE)
  endif()
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    if(DEFINED ENV{EMSDK})
      find_program(DUCK_EMCC NAMES emcc HINTS "$ENV{EMSDK}/upstream/emscripten")
      find_program(DUCK_WASM_DIS NAMES wasm-dis HINTS "$ENV{EMSDK}/upstream/bin")
      find_program(DUCK_NODE NAMES node)
      if(DUCK_EMCC AND DUCK_WASM_DIS AND DUCK_NODE)
        add_test(NAME buildtool.wasm64 COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/wasm64.py --builder $<TARGET_FILE:duck>
          --compiler $<TARGET_FILE:duckc> --emcc ${DUCK_EMCC} --node ${DUCK_NODE}
          --wasm-dis ${DUCK_WASM_DIS})
      endif()
      # Http over fetch, in Node (which needs JSPI: Node 24 or later) and,
      # when DUCK_BROWSER names a Chrome or Edge, in a headless browser too.
      if(DUCK_EMCC AND DUCK_NODE)
        set(DUCK_BROWSER "" CACHE FILEPATH "Chrome or Edge for the browser tests")
        set(http_web_browser)
        if(DUCK_BROWSER)
          set(http_web_browser --browser "${DUCK_BROWSER}")
        endif()
        add_test(NAME compiler.http_web COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/http_web.py --builder $<TARGET_FILE:duck>
          --compiler $<TARGET_FILE:duckc> --emcc ${DUCK_EMCC} --node ${DUCK_NODE} ${http_web_browser})
      endif()
    endif()
    if(TARGET duck_net)
      add_test(NAME compiler.net COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/Tests/net.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    endif()
    if(TARGET duck_crypto)
      add_test(NAME compiler.crypto COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/Tests/crypto.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    endif()
    if(TARGET duck_db)
      # DUCK_TEST_POSTGRES (such as postgres:///duck_test) also runs the cases on Postgres.
      add_test(NAME compiler.db COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/Tests/db.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG}
        --check $<TARGET_FILE:duck_db_check>)
    endif()
    if(TARGET duck_http)
      # A local HTTP and HTTPS server; openssl makes its certificates.
      find_program(DUCK_OPENSSL openssl)
      if(DUCK_OPENSSL)
        add_test(NAME compiler.http COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/http_client.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG}
          --openssl ${DUCK_OPENSSL})
      endif()
      if(DUCK_OPENSSL)
        add_test(NAME compiler.http_server COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/http_server.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG}
          --openssl ${DUCK_OPENSSL})
      else()
        add_test(NAME compiler.http_server COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/http_server.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
      endif()
    endif()
    if(TARGET duck_json)
      # With the Emscripten SDK the same checks also run as wasm64, in Node.
      set(json_web)
      if(DEFINED ENV{EMSDK} AND DUCK_EMCC AND DUCK_NODE)
        set(json_web --builder $<TARGET_FILE:duck> --emcc ${DUCK_EMCC} --node ${DUCK_NODE})
      endif()
      add_test(NAME compiler.json COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/Tests/json.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG} ${json_web})
    endif()
    add_test(NAME compiler.compile_time COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/compile_time.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME buildtool.integration COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/build_tool.py
      --builder $<TARGET_FILE:duck> --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME tools.query COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/query_tool.py --query $<TARGET_FILE:duckq>)
    if(duck_linux_sysroot)
      # Also cross-build a Linux program with --target linux.
      set_tests_properties(buildtool.integration PROPERTIES ENVIRONMENT "DUCK_LINUX_SYSROOT=${duck_linux_sysroot}")
    endif()
    add_test(NAME compiler.text COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/text.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.calendar COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/calendar.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.wide_integers COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/wide_integers.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.vectors COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/vectors.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.math COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/math.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    # Float Math must give the same bits at -O0, -O2 and compile time. Point
    # DUCK_COREMATH at a CORE-MATH checkout to also check accuracy.
    set(DUCK_COREMATH "" CACHE PATH "CORE-MATH source root for the Math accuracy check")
    set(duck_math_reference)
    if(DUCK_COREMATH)
      set(duck_math_reference --coremath ${DUCK_COREMATH})
    endif()
    # With the Emscripten SDK, wasm64 must give the same bits as native.
    set(duck_math_web)
    if(DEFINED ENV{EMSDK} AND DUCK_EMCC AND DUCK_NODE)
      set(duck_math_web --emcc ${DUCK_EMCC} --node ${DUCK_NODE})
    endif()
    add_test(NAME compiler.deterministic_math COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/deterministic_math.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG} --eval $<TARGET_FILE:duck_math_eval>
      --step 65521 --pairs 100000 ${duck_math_reference} ${duck_math_web})
    add_test(NAME compiler.output COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/output.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.process_stop COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/process_stop.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.number_text COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/number_text.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.diagnostics COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/diagnostics.py
      --compiler $<TARGET_FILE:duckc>)
    add_test(NAME compiler.arbitrary_numbers COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/arbitrary_numbers.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.ownership COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ownership.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.unit_tests COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/unit_tests.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.markup COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/markup.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.lifetimes COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/lifetimes.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.ordered COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ordered.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    add_test(NAME compiler.native COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/native_interop.py
      --builder $<TARGET_FILE:duck> --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
  endif()
  add_test(NAME compiler.integration COMMAND ${CMAKE_COMMAND}
    -DCOMPILER=$<TARGET_FILE:duckc> -DCLANG=${DUCK_TEST_CLANG}
    -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/tests
    -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/run.cmake)
  add_test(NAME compiler.tasks COMMAND ${CMAKE_COMMAND}
    -DCOMPILER=$<TARGET_FILE:duckc> -DCLANG=${DUCK_TEST_CLANG}
    -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/task-tests
    -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/tasks.cmake)
endif()
