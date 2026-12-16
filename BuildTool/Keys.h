#pragma once
// Keys: hashes of everything an output was built from, kept in a stamp file
// beside it. An output is up to date while its stamp holds its current key.
#include "Project.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace duckbuild {
// getenv, which MSVC deprecates only for its thread safety; the build tool
// reads the environment before it starts any thread.
inline const char* environment(const char* name) {
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    return std::getenv(name);
#ifdef _MSC_VER
#pragma warning(pop)
#endif
}

// FNV-1a over each part, with each part's length mixed in so parts cannot
// run together.
inline void mix(uint64_t& hash, const std::string& bytes) {
    for (unsigned char c : bytes + '\0' + std::to_string(bytes.size())) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
}

inline std::string hashOf(const Strings& parts) {
    uint64_t hash = 14695981039346656037ull;
    for (const auto& part : parts) mix(hash, part);
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

inline void append(Strings& to, const Strings& parts) { to.insert(to.end(), parts.begin(), parts.end()); }

// A file's identity for keys: rebuilding or replacing it changes these.
inline Strings toolIdentity(const std::string& tool) {
    std::error_code error;
    const auto path = fs::u8path(tool);
    const auto stamp = fs::last_write_time(path, error).time_since_epoch().count();
    const auto size = error ? 0 : fs::file_size(path, error);
    return {tool, std::to_string(size), std::to_string(stamp)};
}

// The variables that add options to every clang or emcc command.
inline Strings optionVariables(bool wasm64) {
    return wasm64 ? Strings{"CCC_OVERRIDE_OPTIONS", "EMCC_CFLAGS"} : Strings{"CCC_OVERRIDE_OPTIONS"};
}

// clang's or emcc's identity: the program, and the options the environment
// adds to its commands.
inline Strings clangIdentity(const std::string& clang, bool wasm64) {
    auto parts = toolIdentity(clang);
    for (const auto& variable : optionVariables(wasm64)) {
        const char* value = environment(variable.c_str());
        if (value && *value) parts.push_back(variable + "=" + value);
    }
    return parts;
}

// The key in a stamp file: its first line.
inline std::string stampKey(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::string key;
    std::getline(input, key);
    return key;
}

inline void writeStamp(const fs::path& path, const std::string& key) {
    std::ofstream output(path, std::ios::binary);
    if (!(output << key << '\n') || !output.flush()) fail("cannot write " + path.u8string());
}
} // namespace duckbuild
