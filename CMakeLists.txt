cmake_minimum_required(VERSION 3.20)
project(Duck VERSION 0.1.0 LANGUAGES C CXX)
include(Vendor.cmake)

set(DUCK_COMPILER_SOURCES
  Lexer.cpp Preprocessor.cpp Parser.cpp Frontend.cpp Symbols.cpp
  Semantics.cpp Codegen.cpp Pipeline.cpp TextRuntime.cpp HeapRuntime.cpp
  CalendarRuntime.cpp WideRuntime.cpp BigRuntime.cpp
  DecimalRuntime.cpp CollectionRuntime.cpp
  Scheduling.cpp TaskRuntime.cpp FuncRuntime.cpp
  CompileTime.cpp TestRuntime.cpp MarkupRuntime.cpp ScopeRuntime.cpp FileRuntime.cpp
  Interface.cpp Diagnostics.cpp NodePool.cpp DeterministicMath.cpp NumberText.cpp)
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
# The standard libraries' interfaces, which Standard/Libraries.cmake generates.
add_library(duck_standard_interfaces STATIC Standard/Interfaces.cpp Standard/Interfaces.h)
target_include_directories(duck_standard_interfaces PUBLIC Standard)
target_link_libraries(duck_standard_interfaces PUBLIC duck_compiler)
add_executable(duckc Compiler/Private/main.cpp)
target_link_libraries(duckc PRIVATE duck_compiler duck_standard_interfaces)
target_include_directories(duckc PRIVATE Standard)
add_executable(duck BuildTool/main.cpp BuildTool/Process.cpp BuildTool/Web.cpp)
target_compile_features(duck PRIVATE cxx_std_17)
target_include_directories(duck PRIVATE Compiler/Public Standard)
target_compile_definitions(duck PRIVATE DUCK_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
find_package(Threads REQUIRED)
target_link_libraries(duck PRIVATE Threads::Threads)
target_link_libraries(duckc PRIVATE Threads::Threads)
target_link_libraries(duck_compiler PUBLIC Threads::Threads)
if(MSVC)
  target_compile_options(duck_compiler PRIVATE /W4 /permissive-)
  # Reserve stack address space for recursive syntax walks, including
  # debug builds and worker threads. Windows commits pages on demand.
  target_link_options(duck_compiler INTERFACE /STACK:16777216)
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
  COMMAND ${CMAKE_COMMAND} "-DSOURCES=${duck_frontend_list}" -DOUTPUT=${duck_frontend_id} -DNAME=DUCKQ_FRONTEND_ID
    -P ${CMAKE_CURRENT_SOURCE_DIR}/Tools/Query/FrontendId.cmake
  DEPENDS ${duck_frontend_sources} Tools/Query/FrontendId.cmake VERBATIM)
add_library(duck_facts STATIC ${duck_facts_sources} ${duck_frontend_id})
target_link_libraries(duck_facts PUBLIC duck_compiler)
target_link_libraries(duckc PRIVATE duck_facts)
target_include_directories(duck_facts PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/query)

# duckq searches a project's code by shape: it parses the sources that could
# match with the compiler front end and reads projects as the build tool does.
add_executable(duckq Tools/Query/main.cpp Tools/Query/Edit.cpp Tools/Query/Command.cpp Tools/Query/Server.cpp Tools/Query/Plan.cpp Tools/Query/Index.cpp
  Tools/Query/Model.cpp Tools/Query/Links.cpp Tools/Query/Relations.cpp Tools/Query/Check.cpp
  Tools/Query/Query.cpp Tools/Query/Search.cpp Tools/Query/Places.cpp Tools/Query/Request.cpp Tools/Query/Read.cpp Tools/Query/Hints.cpp Tools/Query/Output.cpp)
target_link_libraries(duckq PRIVATE duck_facts duck_standard_interfaces)
# What it keeps of a checked module only holds for the compiler that checked it.
file(GLOB duck_checker_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Compiler/Public/*.h ${CMAKE_CURRENT_SOURCE_DIR}/Compiler/Private/*.h
  ${CMAKE_CURRENT_SOURCE_DIR}/Compiler/Private/*.cpp)
list(APPEND duck_checker_sources ${duck_frontend_sources})
foreach(source Tools/Query/Links.cpp Tools/Query/Links.h Tools/Query/Model.cpp Tools/Query/Model.h)
  list(APPEND duck_checker_sources ${CMAKE_CURRENT_SOURCE_DIR}/${source})
endforeach()
list(REMOVE_DUPLICATES duck_checker_sources)
string(JOIN "|" duck_checker_list ${duck_checker_sources})
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/query/CheckerId.h
  COMMAND ${CMAKE_COMMAND} "-DSOURCES=${duck_checker_list}" -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/query/CheckerId.h -DNAME=DUCKQ_CHECKER_ID
    -P ${CMAKE_CURRENT_SOURCE_DIR}/Tools/Query/FrontendId.cmake
  DEPENDS ${duck_checker_sources} Tools/Query/FrontendId.cmake VERBATIM)
target_sources(duckq PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/query/CheckerId.h)
target_include_directories(duckq PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/query)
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
include(Standard/Libraries.cmake)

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
  # The cryptography under HTTP/3.
  if(TARGET duck_quic)
    add_executable(duck_quic_check Tests/Quic/primitives.cpp)
    target_link_libraries(duck_quic_check PRIVATE duck_quic)
    if(WIN32)
      set_property(TARGET duck_quic_check PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
      target_compile_definitions(duck_quic_check PRIVATE _CRT_SECURE_NO_WARNINGS)
      target_link_libraries(duck_quic_check PRIVATE ws2_32 bcrypt ncrypt crypt32)
    else()
      target_link_libraries(duck_quic_check PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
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
        set(duck_test_browser)
        if(DUCK_BROWSER)
          set(duck_test_browser --browser "${DUCK_BROWSER}")
        endif()
        add_test(NAME buildtool.web COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/web_build.py --builder $<TARGET_FILE:duck>
          --compiler $<TARGET_FILE:duckc> --emcc ${DUCK_EMCC} --node ${DUCK_NODE})
        add_test(NAME compiler.http_web COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/http_web.py --builder $<TARGET_FILE:duck>
          --compiler $<TARGET_FILE:duckc> --emcc ${DUCK_EMCC} --node ${DUCK_NODE} ${duck_test_browser})
      endif()
    endif()
    if(TARGET duck_net)
      add_test(NAME compiler.net COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/Tests/net.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
    endif()
    if(TARGET duck_crypto)
      # With the Emscripten SDK the same checks also run as wasm64, in Node.
      set(crypto_web_test)
      if(DEFINED ENV{EMSDK} AND DUCK_EMCC AND DUCK_NODE)
        set(crypto_web_test --builder $<TARGET_FILE:duck> --emcc ${DUCK_EMCC} --node ${DUCK_NODE} ${duck_test_browser})
      endif()
      add_test(NAME compiler.crypto COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/Tests/crypto.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG} ${crypto_web_test})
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
        # HTTP/3 is tested with a client written by others: aioquic.
        set(DUCK_AIOQUIC_PYTHON "${Python3_EXECUTABLE}" CACHE FILEPATH "A Python with aioquic, for the HTTP/3 tests")
        add_test(NAME compiler.http3_server COMMAND ${DUCK_AIOQUIC_PYTHON}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/http3_server.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG}
          --openssl ${DUCK_OPENSSL})
        add_test(NAME compiler.http3_client COMMAND ${DUCK_AIOQUIC_PYTHON}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/http3_client.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG}
          --openssl ${DUCK_OPENSSL})
        add_test(NAME quic.primitives COMMAND ${DUCK_AIOQUIC_PYTHON}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/Quic/primitives.py $<TARGET_FILE:duck_quic_check>)
        set_tests_properties(compiler.http3_server quic.primitives PROPERTIES SKIP_RETURN_CODE 77)
        # With the Emscripten SDK and a browser, the client also runs there.
        set(webtransport_web)
        if(DEFINED ENV{EMSDK} AND DUCK_EMCC AND DUCK_BROWSER)
          set(webtransport_web --builder $<TARGET_FILE:duck> --emcc ${DUCK_EMCC} ${duck_test_browser})
        endif()
        add_test(NAME compiler.webtransport COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/Tests/webtransport.py --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG}
          --openssl ${DUCK_OPENSSL} ${webtransport_web})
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
    add_test(NAME compiler.codegen COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/Tests/codegen.py
      --compiler $<TARGET_FILE:duckc> --clang ${DUCK_TEST_CLANG})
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
