#include "Model.h"
#include "CheckerId.h"
#include "Diagnostics.h"
#include "Interfaces.h"
#include "Workers.h"
#include <algorithm>
#include <cstdio>
#ifdef _WIN32
#include <share.h>
#endif
#include <cstring>
#include <mutex>
#include <fstream>
#include <set>
#include <sstream>

namespace duckq {
namespace {
// Numbers and texts hashed as one, each text with its length.
class Hasher {
    std::uint64_t value = 0x9E3779B97F4A7C15ull;

public:
    void number(std::uint64_t n) { value = (value ^ n) * 0x100000001B3ull, value ^= value >> 29; }
    void text(std::string_view t) { number(t.size()), number(hashText(t)); }
    std::uint64_t result() const { return value ? value : 1; }
};
// An interface by what it says, not by which lines say it: an edit that only
// moves declarations changes nothing for the modules that use them.
std::uint64_t meaning(const std::vector<std::vector<duck::Token>> &files) {
    Hasher hash;
    for (const auto &tokens : files) {
        if (tokens.empty()) continue;
        hash.text(duck::sourcePath(tokens.front().source));
        int line = 0;
        bool ended = true; // Empty lines and comments leave several line ends in a row.
        for (const auto &t : tokens) {
            const bool end = t.text.kind() == duck::Tok::Newline;
            if (std::exchange(ended, end) && end) continue;
            hash.number(std::uint64_t(t.text.kind()) << 3 | std::uint64_t(t.string) << 1 | std::uint64_t(t.character) | (t.line != line ? 4 : 0));
            if (t.text.kind() == duck::Tok::Literal) hash.text(t.text.str());
            line = t.line;
        }
    }
    return hash.result();
}
// A module's result in a file: this, its values, a check of each page of its
// links, the links, and last what only another check needs. A question reads
// the first three, and of the links just the pages it asks about.
struct FileHead {
    std::uint64_t magic, checker, key, values, pages, links, rest;
    std::uint64_t firstCheck, restCheck; // Of the values and page checks; of the rest.
};
constexpr std::uint64_t Magic = 0x3351435144ull; // "DQCQ3"
constexpr size_t padded(size_t size) { return (size + 7) / 8 * 8; }

std::string valuesOf(const CheckedBuild &build) {
    ByteWriter out;
    out.number(build.problems.size());
    for (const auto &p : build.problems) out.text(p.path), out.number(std::uint64_t(p.line)), out.number(std::uint64_t(p.column)), out.text(p.message), out.text(p.text);
    out.number(std::uint64_t(build.broken) | std::uint64_t(build.unsure) << 1 | std::uint64_t(build.nameless) << 2);
    out.number(build.declares), out.number(build.surroundings);
    out.bytes.resize(padded(out.bytes.size()));
    return std::move(out.bytes);
}
std::string restOf(const CheckedBuild &build) {
    ByteWriter out;
    out.number(build.settled.size());
    for (const auto file : build.settled) out.number(file);
    out.text(build.interface);
    return std::move(out.bytes);
}
// Read in pages or whole, so without a buffer of its own.
class PageFile {
public:
    explicit PageFile(const fs::path &path) {
#ifdef _WIN32
        file = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
#else
        file = std::fopen(path.c_str(), "rb");
#endif
        if (file) std::setvbuf(file, nullptr, _IONBF, 0);
    }
    ~PageFile() {
        if (file) std::fclose(file);
    }
    PageFile(const PageFile &) = delete;
    PageFile &operator=(const PageFile &) = delete;
    // From any thread.
    bool read(std::uint64_t offset, char *into, size_t size) {
        std::lock_guard<std::mutex> guard(reading);
#ifdef _WIN32
        const bool there = file && _fseeki64(file, std::int64_t(offset), SEEK_SET) == 0;
#else
        const bool there = file && fseeko(file, off_t(offset), SEEK_SET) == 0;
#endif
        return there && std::fread(into, 1, size, file) == size;
    }

private:
    std::FILE *file = nullptr;
    std::mutex reading;
};
// The last result kept for a module, also when it is of older sources. With
// `whole`, all of it is read and checked now.
std::shared_ptr<CheckedBuild> readBuild(const fs::path &path, bool whole) {
    std::error_code error;
    const auto size = std::uint64_t(fs::file_size(path, error));
    FileHead head;
    if (error || size < sizeof head) return nullptr;
    const auto in = std::make_shared<PageFile>(path);
    std::string start(size_t(std::min<std::uint64_t>(size, LinkPage)), '\0');
    if (!in->read(0, start.data(), start.size())) return nullptr;
    std::memcpy(&head, start.data(), sizeof head);
    if (head.magic != Magic || head.checker != DUCKQ_CHECKER_ID) return nullptr;
    for (const auto part : {head.values, head.pages, head.links, head.rest})
        if (part > size) return nullptr;
    const auto first = size_t(head.values + head.pages * 8), blockAt = sizeof head + first;
    if (blockAt + head.links + head.rest != size) return nullptr;
    if (const auto had = start.size(); had < blockAt) {
        start.resize(blockAt);
        if (!in->read(had, start.data() + had, blockAt - had)) return nullptr;
    }
    const std::string_view checked(start.data() + sizeof head, first);
    if (hashText(checked) != head.firstCheck) return nullptr;

    auto build = std::make_shared<CheckedBuild>();
    build->key = head.key;
    try {
        ByteReader values(checked.substr(0, size_t(head.values)));
        for (auto n = values.number(); n; --n) {
            Problem p;
            p.path = values.text(), p.line = int(values.number()), p.column = int(values.number()), p.message = values.text(), p.text = values.text();
            build->problems.push_back(std::move(p));
        }
        const auto flags = values.number();
        build->broken = flags & 1, build->unsure = flags & 2, build->nameless = flags & 4;
        build->declares = values.number(), build->surroundings = values.number();
    } catch (const std::exception &) {
        return nullptr;
    }
    if (head.links) {
        LinkSource source;
        source.size = size_t(head.links);
        source.checks.resize(size_t(head.pages));
        std::memcpy(source.checks.data(), checked.data() + head.values, size_t(head.pages) * 8);
        source.read = [in, blockAt](size_t offset, char *into, size_t count) { return in->read(blockAt + offset, into, count); };
        if (!build->links.open(std::move(source))) return nullptr;
    }
    auto *into = build.get(); // It holds this, so it outlives it.
    build->complete = [into, in, at = blockAt + head.links, size = size_t(head.rest), check = head.restCheck] {
        std::string bytes(size, '\0');
        if (!in->read(at, bytes.data(), size) || hashText(bytes) != check) return false;
        try {
            ByteReader rest(bytes);
            for (auto n = rest.number(); n; --n) into->settled.push_back(rest.number());
            into->interface = rest.text();
        } catch (const std::exception &) {
            return false;
        }
        return true;
    };
    if (!whole) return build;
    if (!std::exchange(build->complete, nullptr)()) return nullptr;
    const std::string_view all = build->links.bytes();
    if (build->links.damaged()) return nullptr;
    if (!all.empty()) { // On its own, so that the file is closed.
        auto memory = std::make_shared<std::string>(all);
        ModuleLinks links;
        if (!links.view(memory, *memory)) return nullptr;
        build->links = std::move(links);
    }
    return build;
}
void writeBuild(const fs::path &path, const CheckedBuild &build) {
    auto first = valuesOf(build);
    const auto values = first.size();
    const auto block = build.links.bytes();
    const auto checks = pageChecks(block);
    first.append(reinterpret_cast<const char *>(checks.data()), checks.size() * 8);
    const auto rest = restOf(build);
    const FileHead head{Magic, DUCKQ_CHECKER_ID, build.key, values, checks.size(), block.size(), rest.size(), hashText(first), hashText(rest)};
    replaceFile(path, [&](std::ostream &out) {
        out.write(reinterpret_cast<const char *>(&head), sizeof head);
        for (const std::string_view part : {std::string_view(first), block, std::string_view(rest)}) out.write(part.data(), std::streamsize(part.size()));
    });
}
bool completed(CheckedBuild &build) {
    const auto complete = std::exchange(build.complete, nullptr);
    return !complete || complete();
}
// Of everything the standard libraries declare.
std::uint64_t librariesId() {
    static const auto id = [] {
        Hasher hash;
        for (const auto &info : duck::standard::libraries)
            for (const auto target : {duck::Target::Windows, duck::Target::Linux, duck::Target::Wasm64})
                if (const auto *text = duck::standard::interfaceText(info.id, target)) hash.text(text);
        return hash.result();
    }();
    return id;
}
std::shared_ptr<const duck::Defines> definesOf(const std::string &lines) {
    duck::Defines values;
    std::istringstream in(lines);
    for (std::string line; std::getline(in, line);) duck::addDefine(values, line);
    return std::make_shared<const duck::Defines>(std::move(values));
}
} // namespace

std::vector<std::uint32_t> Model::chosen(std::optional<duck::Target> target) const {
    const auto &plan = index.project();
    std::vector<std::uint32_t> builds;
    for (std::uint32_t i = 0; i < plan.builds.size(); ++i) {
        const auto &project = plan.projects[plan.builds[i].project];
        const auto wanted = target ? *target : project.web ? duck::Target::Wasm64 : duck::HostTarget;
        if (project.target == wanted) builds.push_back(i);
    }
    return builds;
}

std::string Model::describe(std::uint32_t build) const {
    const auto &plan = index.project();
    const auto &planned = plan.builds[build];
    const auto file = fs::u8path(plan.projects[planned.project].path).filename().u8string();
    return planned.module.empty() ? file : planned.module + " in " + file;
}

std::uint64_t Model::keyOf(const PlannedBuild &build) const {
    const auto &plan = index.project();
    Hasher hash;
    hash.number(std::uint64_t(plan.projects[build.project].target));
    hash.number(librariesId());
    hash.number(build.entry);
    hash.number(build.module.empty());
    hash.text(build.defines);
    for (const auto file : plan.sourceSets[build.sources]) {
        const auto key = index.key(file);
        hash.text(plan.files[file].path);
        hash.number(key.size), hash.number(std::uint64_t(key.time));
    }
    for (const auto dependency : build.depends) {
        const auto &result = *results.at(dependency);
        hash.number(result.declares), hash.number(std::uint64_t(result.broken) | std::uint64_t(result.nameless) << 1);
    }
    return hash.result();
}

void Model::check(const std::vector<std::uint32_t> &builds) {
    size_t checked = 0;
    const auto &plan = index.project();
    std::set<std::uint32_t> wanted(builds.begin(), builds.end());
    for (auto i = std::uint32_t(plan.builds.size()); i--;) // Dependencies come first, so one pass from the end finds all.
        if (wanted.count(i)) wanted.insert(plan.builds[i].depends.begin(), plan.builds[i].depends.end());
    results.clear();

    // Builds whose dependencies are done run side by side, the largest first.
    std::map<std::uint64_t, std::shared_ptr<CheckedBuild>> kept;
    while (!wanted.empty()) {
        struct Job { std::uint64_t key; std::uint32_t build; std::shared_ptr<CheckedBuild> result, earlier; };
        std::vector<Job> jobs;
        std::vector<std::pair<std::uint32_t, std::uint64_t>> ready;
        for (const auto i : wanted) {
            const auto &depends = plan.builds[i].depends;
            if (!std::all_of(depends.begin(), depends.end(), [&](std::uint32_t d) { return results.count(d) != 0; })) continue;
            const auto key = keyOf(plan.builds[i]);
            ready.emplace_back(i, key);
            const auto [at, added] = kept.emplace(key, nullptr);
            if (!added) continue;
            if (const auto old = known.find(key); old != known.end()) at->second = old->second;
            else jobs.push_back({key, i, nullptr, nullptr});
        }
        if (index.cached()) {
            duck::parallelFor(jobs.size(), [&](size_t k) {
                auto &job = jobs[k];
                const auto path = fileOf(job.build);
                const auto last = latest.find(path);
                job.earlier = last != latest.end() ? last->second : readBuild(path, whole);
                if (job.earlier && job.earlier->key == job.key) job.result = job.earlier;
            });
            for (const auto &job : jobs)
                if (job.result) kept[job.key] = job.result;
            jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [](const Job &job) { return job.result != nullptr; }), jobs.end());
        }
        for (auto &job : jobs) { // What a check reads of other results.
            if (job.earlier && (!completed(*job.earlier) || job.earlier->links.bytes().empty() || job.earlier->links.damaged())) job.earlier = nullptr;
            for (const auto dependency : plan.builds[job.build].depends)
                if (!completed(*results.at(dependency))) throw DamagedIndex();
        }
        if (!jobs.empty()) registerPaths();
        std::stable_sort(jobs.begin(), jobs.end(), [&](const Job &a, const Job &b) {
            auto size = [&](const Job &job) { return plan.sourceSets[plan.builds[job.build].sources].size(); };
            return size(a) > size(b);
        });
        const size_t threads = std::clamp<size_t>(std::thread::hardware_concurrency(), 2, 16), side = std::clamp<size_t>(jobs.size(), 1, threads / 2);
        duck::parallelFor(jobs.size(), [&](size_t k) { jobs[k].result = run(plan.builds[jobs[k].build], jobs[k].earlier.get(), std::max<size_t>(threads / side, 4)); },
                          side);
        checked += jobs.size();
        for (auto &job : jobs) {
            job.result->key = job.key;
            if (index.cached()) unwritten.emplace_back(fileOf(job.build), job.result);
            kept[job.key] = std::move(job.result);
        }
        for (const auto &[i, key] : ready) {
            results.emplace(i, kept.at(key));
            wanted.erase(i);
        }
    }
    known = std::move(kept);
    latest.clear();
    if (index.cached())
        for (const auto &[i, result] : results) latest.emplace(fileOf(i), result);
    index.phase(("check " + std::to_string(checked) + " module builds").c_str());
}

void Model::readWhole() {
    whole = true;
    known.clear(), results.clear(), latest.clear(), unwritten.clear();
}
bool Model::damaged() const {
    return std::any_of(results.begin(), results.end(), [](const auto &one) { return one.second->links.damaged(); });
}

fs::path Model::fileOf(std::uint32_t build) const {
    static const char digits[] = "0123456789abcdef";
    const auto &plan = index.project();
    Hasher hash;
    hash.text(plan.projects[plan.builds[build].project].path);
    hash.number(std::uint64_t(plan.projects[plan.builds[build].project].target));
    hash.text(plan.builds[build].module);
    std::string name;
    for (auto h = hash.result(); name.size() < 16; h >>= 4) name += digits[h & 15];
    return index.indexFile().parent_path() / (name + ".dkqc");
}

std::function<void()> Model::unsaved() {
    if (unwritten.empty()) return nullptr;
    return [files = std::exchange(unwritten, {})] {
        duck::parallelFor(files.size(), [&](size_t i) { writeBuild(files[i].first, *files[i].second); });
    };
}

// Every path the compiler will meet, before several modules are compiled at
// once: its table of them may then only be read.
void Model::registerPaths() {
    if (std::exchange(registered, true)) return;
    for (const auto &file : index.project().files) duck::registerSource(file.path);
    for (const auto &info : duck::standard::libraries)
        for (const auto target : {duck::HostTarget, duck::Target::Wasm64}) {
            const auto *text = duck::standard::interfaceText(info.id, target);
            std::string key;
            if (text)
                for (const auto &file : duck::readInterface(text, info.name, key)) duck::registerSource(file.source);
        }
}

std::shared_ptr<CheckedBuild> Model::run(const PlannedBuild &build, const CheckedBuild *earlier, size_t workers) const {
    const auto &plan = index.project();
    const auto target = plan.projects[build.project].target;
    const auto &sources = plan.sourceSets[build.sources];
    auto result = std::make_shared<CheckedBuild>();

    std::map<std::string, size_t> places;
    std::vector<duck::InputFile> inputs;
    const auto defines = definesOf(build.defines);
    for (const auto file : sources) {
        places.emplace(plan.files[file].path, file);
        inputs.push_back({plan.files[file].path});
        inputs.back().defines = defines;
    }
    duck::SourceTexts texts;
    auto problem = [&](const duck::CompileError &error) {
        Problem one;
        const auto &path = duck::sourcePath(error.token.source);
        if (const auto at = places.find(path); at != places.end()) one.path = path;
        one.line = error.token.line, one.column = error.token.column;
        std::ostringstream out;
        duck::printError(out, error, texts);
        one.text = out.str();
        one.message = error.what();
        one.message.resize(std::min(one.message.size(), one.message.find('\n')));
        if (const auto at = one.message.find(": error: "); at != std::string::npos) one.message.erase(0, at + 9);
        result->problems.push_back(std::move(one));
    };
    auto failure = [&](const std::exception_ptr &thrown) {
        try {
            std::rethrow_exception(thrown);
        } catch (const duck::CompileErrors &errors) {
            for (const auto &error : errors.errors) problem(error);
        } catch (const duck::CompileError &error) {
            problem(error);
        } catch (const std::logic_error &error) {
            result->problems.push_back({"", 0, 0, error.what(), std::string("internal compiler error: ") + error.what() + "\n"});
        } catch (const std::exception &error) {
            result->problems.push_back({"", 0, 0, error.what(), std::string(error.what()) + "\n"});
        }
        result->broken = true;
    };

    duck::FrontendOptions options;
    options.keepGoing = options.names = true;
    duck::Frontend front(std::move(inputs), fs::path(), std::move(options));
    front.lexAll(texts);
    std::vector<char> lost(sources.size()); // Files without code to check.
    for (size_t i = 0; i < sources.size(); ++i)
        if (front.failure(i)) lost[i] = 1, result->nameless = true, failure(front.failure(i));
    bool unsure = false; // A module it uses is broken, so errors here may be that one's.
    duck::Program program, imports;
    try {
        for (const auto dependency : build.depends) {
            const auto &used = *results.at(dependency);
            unsure = unsure || used.broken;
            result->nameless = result->nameless || used.nameless;
            if (!used.interface.empty()) duck::addInterface(front.inputs, used.interface, plan.builds[dependency].module);
        }
        duck::standard::addLibraries(front.inputs, duck::standard::usedLibraries(front.inputs, target), target);
        auto parsed = front.parseAll(true);
        std::vector<duck::Program> units, imported;
        std::vector<std::vector<duck::Token>> declared;
        result->unsure = unsure;
        for (size_t i = 0; i < parsed.size(); ++i) {
            if (parsed[i].failure) {
                const bool own = i < lost.size();
                // Parsing needs to know every container and macro by name, so
                // without some of them an error here may not be one. A file
                // of another module was reported there.
                if (own && lost[i]) continue;
                if (own ? !result->nameless : !unsure) failure(parsed[i].failure);
                if (!own) { // It was fine there: a name declared here confuses it, and the rest like it.
                    unsure = true;
                    continue;
                }
                lost[i] = 1, result->broken = true;
                // All its code stands in for its interface: the modules that
                // use it can't parse that either, but learn the names in it.
                declared.push_back(std::move(front.inputs.sources[i].tokens));
            } else if (front.inputs.sources[i].dependency) imported.push_back(std::move(parsed[i].unit));
            else if (!lost[i]) {
                units.push_back(std::move(parsed[i].unit));
                declared.push_back(std::move(parsed[i].interface));
            }
        }
        result->declares = meaning(declared);
        declared.erase(std::remove_if(declared.begin(), declared.end(), [](const auto &tokens) { return tokens.empty(); }), declared.end());
        result->interface = duck::writeInterface("", declared);
        if (units.empty()) return result;
        program = duck::combineUnits(std::move(units));
        imports = duck::combineUnits(std::move(imported));
    } catch (...) {
        failure(std::current_exception());
        return result;
    }

    const bool missing = std::count(lost.begin(), lost.end(), 1) != 0;
    try {
        // What a build leaves out until duck test: their mistakes count too.
        duck::enableTests(program);
        duck::CheckOptions how;
        how.entry = build.entry || (build.module.empty() && std::any_of(program.begin(), program.end(), [](const duck::Function &f) {
            return f.name.text == duck::Tok::Main;
        }));
        how.target = target;
        how.parallel = target != duck::Target::Wasm64;
        how.tolerant = how.names = how.errorsOnly = true;
        how.workers = workers;
        const bool certain = !missing && !unsure; // Only then is what is found here all there is to find.
        Hasher around;
        around.number(std::uint64_t(target) << 1 | std::uint64_t(how.entry)), around.number(librariesId());
        around.text(build.defines), around.number(result->declares);
        for (const auto dependency : build.depends) around.number(results.at(dependency)->declares);
        result->surroundings = around.result();
        auto keyed = [&](size_t i) {
            const auto key = index.key(sources[i]);
            Hasher hash;
            hash.text(plan.files[sources[i]].path), hash.number(key.size), hash.number(std::uint64_t(key.time));
            return hash.result();
        };
        EarlierLinks before;
        if (certain && earlier && earlier->links.known() && earlier->surroundings == result->surroundings) {
            before.links = &earlier->links;
            for (size_t i = 0; i < sources.size(); ++i)
                if (std::binary_search(earlier->settled.begin(), earlier->settled.end(), keyed(i))) before.settled.insert(duck::registerSource(plan.files[sources[i]].path));
            how.settled = &before.settled;
        }
        const auto checked = duck::checkModule(program, imports, how);
        // With files missing, or declarations of another module, most errors
        // would be about names that only seem unknown.
        if (!missing && !unsure)
            for (const auto &error : checked->errors) problem(error);
        if (checked->stage == duck::CheckedModule::Stage::Nothing) result->broken = true;
        else {
            if (checked->joined) before = {};
            result->links = collectLinks(program, imports, *checked, front.inputs.macros, before);
            if (certain && !checked->joined) {
                std::set<duck::SourceId> failed;
                for (size_t i = 0; i < checked->functions.size(); ++i)
                    if (checked->failed[i]) failed.insert(checked->functions[i]->name.source);
                for (size_t i = 0; i < sources.size(); ++i)
                    if (!failed.count(duck::registerSource(plan.files[sources[i]].path))) result->settled.push_back(keyed(i));
                std::sort(result->settled.begin(), result->settled.end());
            }
        }
    } catch (...) {
        if (!missing && !unsure) failure(std::current_exception());
    }
    return result;
}
} // namespace duckq
