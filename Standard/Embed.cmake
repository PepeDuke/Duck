# Writes OUTPUT, a header with the interface file INPUT as text and a hash of
# the library built with it. NAME starts the names of both. QUIC is the engine
# that library links, if it does.
file(SHA256 "${LIBRARY}" HASH)
if(QUIC)
  file(SHA256 "${QUIC}" quic)
  string(SHA256 HASH "${HASH}${quic}")
endif()
file(READ "${INPUT}" remaining)
# MSVC limits a single string literal to 16 KiB.
set(INTERFACE "")
string(LENGTH "${remaining}" length)
while(length GREATER 0)
  string(SUBSTRING "${remaining}" 0 8000 chunk)
  string(APPEND INTERFACE "R\"DUCK(${chunk})DUCK\"\n")
  if(length LESS_EQUAL 8000)
    break()
  endif()
  string(SUBSTRING "${remaining}" 8000 -1 remaining)
  string(LENGTH "${remaining}" length)
endwhile()
configure_file("${CMAKE_CURRENT_LIST_DIR}/Interface.h.in" "${OUTPUT}" @ONLY)
