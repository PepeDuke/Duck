# Gets the libraries of others that Duck is built on into vendor folders, which
# git ignores: a checkout at the commit named below or, for SQLite, its release
# archive. A folder that came another way, such as an unpacked archive, is used
# as it is.
find_package(Git QUIET)

function(duck_vendor FOLDER URL COMMIT NEEDED)
  set(folder "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${FOLDER}")
  get_filename_component(name "${folder}" NAME)
  # Read from its own .git: without one, git would answer for Duck's repository.
  set(head)
  if(EXISTS "${folder}/.git/HEAD")
    file(STRINGS "${folder}/.git/HEAD" head LIMIT_COUNT 1)
  endif()
  if(EXISTS "${folder}/${NEEDED}" AND (NOT EXISTS "${folder}/.git" OR head STREQUAL COMMIT))
    return()
  endif()
  set(failed)
  if(NOT GIT_FOUND)
    set(failed "git was not found")
  else()
    message(STATUS "Getting ${name} from ${URL}")
    foreach(step IN ITEMS "init;-q" "fetch;-q;--depth;1;${URL};${COMMIT}" "checkout;-q;--detach;${COMMIT}")
      if(NOT failed)
        file(MAKE_DIRECTORY "${folder}")
        execute_process(COMMAND "${GIT_EXECUTABLE}" -c core.autocrlf=false ${step}
          WORKING_DIRECTORY "${folder}" RESULT_VARIABLE result ERROR_VARIABLE failed)
        if(result EQUAL 0)
          set(failed)
        elseif(NOT failed)
          set(failed "git ended with ${result}")
        endif()
      endif()
    endforeach()
  endif()
  if(failed)
    message(FATAL_ERROR "Duck needs ${name} and could not get it: ${failed}\n"
      "Without a connection, put commit ${COMMIT} of ${URL} in ${folder} yourself.")
  endif()
endfunction()

# For a project whose releases are not in git: a zip with one folder in it.
function(duck_vendor_archive FOLDER URL SHA3 NEEDED)
  set(folder "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${FOLDER}")
  get_filename_component(name "${folder}" NAME)
  set(stamp "${folder}/.duck-archive")  # the hash of what was unpacked here
  set(have)
  if(EXISTS "${stamp}")
    file(READ "${stamp}" have)
  endif()
  if(EXISTS "${folder}/${NEEDED}" AND (NOT EXISTS "${stamp}" OR have STREQUAL SHA3))
    return()
  endif()
  message(STATUS "Getting ${name} from ${URL}")
  set(work "${CMAKE_CURRENT_BINARY_DIR}/vendor/${name}")
  file(REMOVE_RECURSE "${work}")
  file(DOWNLOAD "${URL}" "${work}/archive.zip" TLS_VERIFY ON STATUS status)
  list(GET status 0 code)
  list(GET status 1 failed)
  if(code EQUAL 0)
    file(SHA3_256 "${work}/archive.zip" got)
    if(got STREQUAL SHA3)
      set(failed)
    else()
      set(failed "its SHA3-256 is ${got}, not ${SHA3}")
    endif()
  endif()
  if(NOT failed)
    file(ARCHIVE_EXTRACT INPUT "${work}/archive.zip" DESTINATION "${work}/out")
    file(GLOB unpacked "${work}/out/*")
    if(EXISTS "${unpacked}/${NEEDED}")
      file(REMOVE_RECURSE "${folder}")
      file(COPY "${unpacked}/" DESTINATION "${folder}")
      file(WRITE "${stamp}" "${SHA3}")
    else()
      set(failed "the archive has no ${NEEDED}")
    endif()
  endif()
  file(REMOVE_RECURSE "${work}")
  if(failed)
    message(FATAL_ERROR "Duck needs ${name} and could not get it: ${failed}\n"
      "Without a connection, unpack ${URL} yourself so that ${folder}/${NEEDED} exists.")
  endif()
endfunction()

# Reads .dkp files for the build tool, 3.4.0. MIT.
duck_vendor(BuildTool/vendor/tomlplusplus https://github.com/marzer/tomlplusplus
  30172438cee64926dc41fdd9c11fb3ba5b2ba9de toml.hpp)
# The database built into DB, 3.55.0: the amalgamation, with the hash that
# sqlite.org/download.html gives. Public domain.
duck_vendor_archive(Standard/DB/vendor/sqlite https://sqlite.org/2026/sqlite-amalgamation-3550000.zip
  d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214 sqlite3.c)
# The cryptography of Crypto, 4.0.3. CC0 or 2-clause BSD.
duck_vendor(Standard/Crypto/vendor/monocypher https://github.com/LoupVaillant/Monocypher
  ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f src/monocypher.c)
# The QUIC transport. MIT.
set(quic_ngtcp2_version 1.26.0)
duck_vendor(Standard/Quic/vendor/ngtcp2 https://github.com/ngtcp2/ngtcp2
  6a22a4d7a111f6b52391910e40ad3681a09cfb9c lib/ngtcp2_conn.c)
# The TLS 1.3 handshake. MIT.
duck_vendor(Standard/Quic/vendor/picotls https://github.com/h2o/picotls
  599baf2fed416f9d2acad15eb99b5489c96492ce lib/picotls.c)
