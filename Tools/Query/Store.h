#pragma once
// Index files (.dkqi): the facts of many source files in one file, with the
// project plan they were gathered for. One file per project, not one per
// source: Windows checks every freshly written file when it is first opened,
// and for a few hundred small ones that costs more than parsing the project.
#include "Facts.h"
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <unordered_map>

namespace duckq {
struct StoredFile {
    std::string path; // Canonical, UTF-8.
    Facts facts;
};
struct Store {
    // See Plan.h. In a file duckc wrote, the defines its sources were
    // preprocessed with, as in PlannedFile::defines.
    std::string plan;
    std::vector<StoredFile> files;
};
// False when there is no such file, or it is damaged or from another build.
// A damaged block only loses that source's facts.
bool readStore(const std::filesystem::path &path, Store &store);
// Replaces the file in one step, so a reader sees the old one or the new one.
bool writeStore(const std::filesystem::path &path, const Store &store);

// Writes a file in one step. A reader sees the old one or the new one, and
// nothing changes when writing fails.
bool replaceFile(const std::filesystem::path &path, const std::function<void(std::ostream &)> &write);

// Plain values in a row, for the plan.
class ByteWriter {
public:
    std::string bytes;
    void number(std::uint64_t value) { bytes.append(reinterpret_cast<const char *>(&value), sizeof value); }
    void text(std::string_view value) {
        number(value.size());
        bytes.append(value);
    }
};
// Throws std::runtime_error past the end.
class ByteReader {
public:
    explicit ByteReader(std::string_view bytes) : left(bytes) {}
    std::uint64_t number();
    std::string text();

private:
    std::string_view left;
};
} // namespace duckq
