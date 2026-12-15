# Writes a header naming the front end by a hash of its SOURCES ("|" between
# them). Line endings are left out, so a checkout on any system agrees.
string(REPLACE "|" ";" SOURCES "${SOURCES}")
set(all "")
foreach(source ${SOURCES})
  file(READ ${source} text)
  string(REPLACE "\r\n" "\n" text "${text}")
  string(SHA256 hash "${text}")
  string(APPEND all ${hash})
endforeach()
string(SHA256 all ${all})
string(SUBSTRING ${all} 0 16 all)
file(WRITE ${OUTPUT} "#pragma once\n#define DUCKQ_FRONTEND_ID 0x${all}ull\n")
