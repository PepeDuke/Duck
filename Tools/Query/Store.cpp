#include "Store.h"
#include "Workers.h"
#include <cstring>
#include <fstream>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace duckq {
namespace fs = std::filesystem;
namespace {
constexpr std::uint64_t Magic = 0x3349514B44ull; // "DKQI3"
struct Header {
    std::uint64_t magic, frontend, planBytes, planCheck, files;
};
size_t padded(size_t size) { return (size + 7) / 8 * 8; }
} // namespace

std::uint64_t ByteReader::number() {
    std::uint64_t value;
    if (left.size() < sizeof value) throw std::runtime_error("index file ends early");
    std::memcpy(&value, left.data(), sizeof value);
    left.remove_prefix(sizeof value);
    return value;
}
std::string ByteReader::text() {
    const auto size = number();
    if (left.size() < size) throw std::runtime_error("index file ends early");
    std::string value(left.substr(0, size_t(size)));
    left.remove_prefix(size_t(size));
    return value;
}

bool readStore(const fs::path &path, Store &store) {
    std::error_code error;
    const auto size = size_t(fs::file_size(path, error));
    if (error || size < sizeof(Header)) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::shared_ptr<std::uint64_t[]> memory(new std::uint64_t[padded(size) / 8]);
    const auto *data = reinterpret_cast<const char *>(memory.get());
    if (!in.read(reinterpret_cast<char *>(memory.get()), std::streamsize(size))) return false;

    Header header;
    std::memcpy(&header, data, sizeof header);
    size_t at = sizeof header;
    if (header.magic != Magic || header.frontend != frontendId() || header.planBytes > size - at) return false;
    store.plan.assign(data + at, size_t(header.planBytes));
    if (hashText(store.plan) != header.planCheck) return false;
    at += padded(size_t(header.planBytes));

    // Each entry is its path's length, the path, then its block. Walking them
    // only reads lengths; the blocks are checked in parallel afterwards.
    struct Entry { size_t path, pathSize, block; };
    std::vector<Entry> entries;
    for (std::uint64_t i = 0; i < header.files; ++i) {
        std::uint64_t pathSize, blockSize;
        if (at + 8 > size) break;
        std::memcpy(&pathSize, data + at, 8);
        if (pathSize > size - at - 8) break;
        const size_t block = at + 8 + padded(size_t(pathSize));
        if (block + sizeof(Facts::Head) > size) break;
        std::memcpy(&blockSize, data + block + offsetof(Facts::Head, bytes), 8);
        if (blockSize % 8 || blockSize > size - block) break;
        entries.push_back({at + 8, size_t(pathSize), block});
        at = block + size_t(blockSize);
    }
    store.files.resize(entries.size());
    duck::parallelFor(entries.size(), [&](size_t i) {
        store.files[i].path.assign(data + entries[i].path, entries[i].pathSize);
        store.files[i].facts = Facts::view(memory, data + entries[i].block, size - entries[i].block);
    });
    return true;
}

bool replaceFile(const fs::path &path, const std::function<void(std::ostream &)> &write) {
#ifdef _WIN32
    const auto process = _getpid();
#else
    const auto process = getpid();
#endif
    auto pending = path;
    pending += "." + std::to_string(process) + ".tmp";
    std::error_code error;
    {
        std::ofstream out(pending, std::ios::binary);
        if (!out) return false;
        write(out);
        if (!out.flush()) {
            out.close();
            fs::remove(pending, error);
            return false;
        }
    }
    fs::rename(pending, path, error);
    if (!error) return true;
    // Another process has the old file open; its next writer tries again.
    fs::remove(pending, error);
    return false;
}

bool writeStore(const fs::path &path, const Store &store) {
    return replaceFile(path, [&](std::ostream &out) {
        static const char zeros[8] = {};
        auto pad = [&](size_t size) { out.write(zeros, std::streamsize(padded(size) - size)); };
        const Header header{Magic, frontendId(), store.plan.size(), hashText(store.plan), store.files.size()};
        out.write(reinterpret_cast<const char *>(&header), sizeof header);
        out.write(store.plan.data(), std::streamsize(store.plan.size()));
        pad(store.plan.size());
        for (const auto &file : store.files) {
            const std::uint64_t pathSize = file.path.size();
            out.write(reinterpret_cast<const char *>(&pathSize), 8);
            out.write(file.path.data(), std::streamsize(pathSize));
            pad(file.path.size());
            const auto bytes = file.facts.bytes();
            out.write(bytes.data(), std::streamsize(bytes.size()));
        }
    });
}
} // namespace duckq
