#include "Server.h"
#include <cstdio>
#include <iostream>
#include <sstream>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <cerrno>
#include <csignal>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace duckq {
namespace {
constexpr int IdleLimit = 30 * 60 * 1000; // Milliseconds, as are the others.
constexpr int RequestLimit = 2000;        // For a client to send its request or take its answer.
constexpr int BusyLimit = 250;            // For a client to wait for the server to finish another's.
constexpr int AnswerLimit = 60 * 1000;
constexpr std::uint64_t MessageLimit = 1ull << 30;

enum class Request : std::uint64_t { Run, Stop };
enum class Reply : std::uint64_t { Answered, OtherBuild };

// One connection. Both ends write whole messages: a length, then the bytes.
// A failure or a timeout ends the connection.
class Connection {
public:
    Connection() = default;
    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;
    ~Connection() { close(); }

    bool send(const std::string &message) {
        const std::uint64_t size = message.size();
        std::string framed(reinterpret_cast<const char *>(&size), sizeof size);
        framed += message;
        return transfer(framed.data(), framed.size(), true, RequestLimit);
    }
    bool receive(std::string &message, int limit) {
        std::uint64_t size;
        if (!transfer(reinterpret_cast<char *>(&size), sizeof size, false, limit) || size > MessageLimit) return false;
        message.resize(size_t(size));
        return transfer(message.data(), message.size(), false, limit);
    }

#ifdef _WIN32
    HANDLE pipe = INVALID_HANDLE_VALUE;
    void close() {
        if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
        pipe = INVALID_HANDLE_VALUE;
    }
    // Waits for an operation started on `pipe`; cancels it after the limit.
    bool finish(BOOL started, OVERLAPPED &operation, DWORD &done, int limit) {
        if (!started && GetLastError() != ERROR_IO_PENDING) return false;
        if (WaitForSingleObject(operation.hEvent, DWORD(limit)) != WAIT_OBJECT_0) CancelIoEx(pipe, &operation);
        return GetOverlappedResult(pipe, &operation, &done, TRUE) != 0;
    }

private:
    bool transfer(char *data, size_t size, bool writing, int limit) {
        OVERLAPPED operation{};
        operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool whole = operation.hEvent != nullptr;
        while (whole && size) {
            const DWORD part = DWORD(std::min<size_t>(size, 1 << 20));
            DWORD done = 0;
            const BOOL started = writing ? WriteFile(pipe, data, part, nullptr, &operation) : ReadFile(pipe, data, part, nullptr, &operation);
            whole = finish(started, operation, done, limit) && done;
            data += done;
            size -= done;
        }
        if (operation.hEvent) CloseHandle(operation.hEvent);
        return whole;
    }
#else
    int socket = -1;
    void close() {
        if (socket >= 0) ::close(socket);
        socket = -1;
    }

private:
    bool transfer(char *data, size_t size, bool writing, int limit) {
        while (size) {
            pollfd wait{socket, short(writing ? POLLOUT : POLLIN), 0};
            const int ready = poll(&wait, 1, limit);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) return false;
            const ssize_t done = writing ? ::write(socket, data, size) : ::read(socket, data, size);
            if (done < 0 && errno == EINTR) continue;
            if (done <= 0) return false;
            data += done;
            size -= size_t(done);
        }
        return true;
    }
#endif
    bool transfer(const char *data, size_t size, bool writing, int limit) {
        return transfer(const_cast<char *>(data), size, writing, limit); // Writing leaves it alone.
    }
};

// ---- Where the server of a project listens ----
#ifdef _WIN32
// The user this process runs as, as text: S-1-5-21-...
std::string userId() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<std::uint64_t> buffer(size / 8 + 1);
    std::string id;
    char *text;
    if (GetTokenInformation(token, TokenUser, buffer.data(), size, &size) &&
        ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER *>(buffer.data())->User.Sid, &text)) {
        id = text;
        LocalFree(text);
    }
    CloseHandle(token);
    return id;
}
std::string address(const Selection &selection) {
    return "\\\\.\\pipe\\duckq-" + selection.indexFile().stem().u8string() + "-" + userId();
}
// Only this user's pipes are trusted: anyone may create one of any name.
bool ownPipe(HANDLE pipe) {
    PSID owner;
    PSECURITY_DESCRIPTOR descriptor;
    if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &descriptor)) return false;
    char *text;
    bool own = false;
    if (ConvertSidToStringSidA(owner, &text)) {
        own = userId() == text;
        LocalFree(text);
    }
    LocalFree(descriptor);
    return own;
}
bool connect(const std::string &address, Connection &connection) {
    for (const auto start = GetTickCount64();;) {
        // The server may learn who asks, but not act as them.
        connection.pipe = CreateFileA(address.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (connection.pipe != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_PIPE_BUSY || GetTickCount64() - start > BusyLimit) return false;
        WaitNamedPipeA(address.c_str(), BusyLimit);
    }
    if (ownPipe(connection.pipe)) return true;
    connection.close();
    return false;
}

class Listener {
public:
    // False when a server for this address runs already.
    bool open(const std::string &address) {
        const auto user = userId();
        const auto access = "O:" + user + "D:P(A;;GA;;;" + user + ")"; // This user only.
        SECURITY_ATTRIBUTES security{sizeof security, nullptr, FALSE};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(access.c_str(), SDDL_REVISION_1, &security.lpSecurityDescriptor, nullptr))
            return false;
        connection.pipe = CreateNamedPipeA(address.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                                           PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 16, 1 << 16, 0, &security);
        LocalFree(security.lpSecurityDescriptor);
        return connection.pipe != INVALID_HANDLE_VALUE;
    }
    // The next client, or null after the idle limit.
    Connection *next() {
        DisconnectNamedPipe(connection.pipe);
        OVERLAPPED operation{};
        operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD none = 0;
        BOOL started = ConnectNamedPipe(connection.pipe, &operation);
        bool connected = !started && GetLastError() == ERROR_PIPE_CONNECTED;
        if (!connected) connected = connection.finish(started, operation, none, IdleLimit);
        const auto reason = GetLastError();
        CloseHandle(operation.hEvent);
        // A client that came and left at once is no reason to stop.
        if (!connected && reason == ERROR_NO_DATA) return next();
        return connected ? &connection : nullptr;
    }
    // Lets the client read everything before the connection ends.
    void done() {
        char end;
        OVERLAPPED operation{};
        operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD none = 0;
        connection.finish(ReadFile(connection.pipe, &end, 1, nullptr, &operation), operation, none, RequestLimit);
        CloseHandle(operation.hEvent);
    }

private:
    Connection connection;
};

fs::path program() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
    return path;
}
#else
// A folder only this user can enter; empty when there is none to trust.
std::string address(const Selection &selection) {
    const auto folder = "/tmp/duckq-" + std::to_string(getuid());
    mkdir(folder.c_str(), 0700);
    struct stat info;
    if (lstat(folder.c_str(), &info) || !S_ISDIR(info.st_mode) || info.st_uid != getuid() || (info.st_mode & 077)) return {};
    return folder + "/" + selection.indexFile().stem().u8string();
}
bool connect(const std::string &address, Connection &connection) {
    sockaddr_un at{};
    at.sun_family = AF_UNIX;
    if (address.empty() || address.size() >= sizeof at.sun_path) return false;
    address.copy(at.sun_path, address.size());
    connection.socket = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (connection.socket >= 0 && ::connect(connection.socket, reinterpret_cast<sockaddr *>(&at), sizeof at) == 0) return true;
    connection.close();
    return false;
}

class Listener {
public:
    ~Listener() {
        if (socket < 0) return;
        ::close(socket);
        unlink(path.c_str());
    }
    bool open(const std::string &address) {
        sockaddr_un at{};
        at.sun_family = AF_UNIX;
        if (address.empty() || address.size() >= sizeof at.sun_path) return false;
        if (Connection other; connect(address, other)) return false;
        unlink(address.c_str()); // Left by a server that was killed.
        address.copy(at.sun_path, address.size());
        const int made = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (made < 0) return false;
        if (bind(made, reinterpret_cast<sockaddr *>(&at), sizeof at) || listen(made, 16)) {
            ::close(made);
            return false;
        }
        socket = made;
        path = address;
        return true;
    }
    Connection *next() {
        for (;;) {
            connection.close();
            pollfd wait{socket, POLLIN, 0};
            const int ready = poll(&wait, 1, IdleLimit);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) return nullptr;
            connection.socket = accept(socket, nullptr, nullptr);
            if (connection.socket >= 0) return &connection;
        }
    }
    void done() {}

private:
    Connection connection;
    int socket = -1;
    std::string path;
};

fs::path program() {
#ifdef __APPLE__
    char path[4096];
    std::uint32_t size = sizeof path;
    return _NSGetExecutablePath(path, &size) ? fs::path() : fs::path(path);
#else
    std::error_code error;
    return fs::read_symlink("/proc/self/exe", error);
#endif
}
#endif

// Tells two builds of duckq apart, so a new one never shows an old one's answers.
std::uint64_t build() {
    const auto key = fileKey(program().u8string());
    return key.size * 0x9E3779B97F4A7C15ull ^ std::uint64_t(key.time);
}
} // namespace

bool askServer(const std::vector<std::string> &arguments, const fs::path &workingFolder, const std::string &input, Answer &answer) {
    try {
        LoadOptions load;
        if (!servable(arguments, load)) return false;
        const auto selection = Selection::find(load, workingFolder);
        Connection connection;
        if (selection.folder.empty() || !connect(address(selection), connection)) return false;
        ByteWriter request;
        request.number(std::uint64_t(Request::Run));
        request.number(build());
        request.number(timingsWanted());
        request.text(workingFolder.u8string());
        request.number(arguments.size());
        for (const auto &a : arguments) request.text(a);
        request.text(input);
        std::string reply;
        if (!connection.send(request.bytes) || !connection.receive(reply, AnswerLimit)) return false;
        ByteReader in(reply);
        if (Reply(in.number()) != Reply::Answered) return false;
        answer.status = int(in.number());
        answer.out = in.text();
        answer.error = in.text();
        return true;
    } catch (const std::exception &) {
        return false; // Running it here reports what is wrong.
    }
}

int serve(const std::vector<std::string> &arguments) {
    LoadOptions load;
    bool stop = false;
    for (size_t i = 2; i < arguments.size(); ++i) {
        if (arguments[i] == "--stop") stop = true;
        else if ((arguments[i] == "-p" || arguments[i] == "--project") && i + 1 < arguments.size()) load.project = fs::u8path(arguments[++i]);
        else {
            std::cerr << "duckq: serve takes only -p <path> and --stop, not " << arguments[i] << '\n';
            return 2;
        }
    }
    try {
        const auto folder = fs::current_path();
        const auto selection = Selection::find(load, folder);
        if (selection.folder.empty()) throw std::runtime_error("serve needs a project or a folder, not a single file");
        const auto where = address(selection);
        if (stop) {
            Connection connection;
            ByteWriter request;
            request.number(std::uint64_t(Request::Stop));
            std::string reply;
            if (!connect(where, connection) || !connection.send(request.bytes) || !connection.receive(reply, AnswerLimit)) {
                std::cerr << "duckq: no server runs for " << selection.folder.u8string() << '\n';
                return 1;
            }
            return 0;
        }

        Listener listener;
        if (!listener.open(where)) throw std::runtime_error("a server for " + selection.folder.u8string() + " runs already");
#ifndef _WIN32
        std::signal(SIGPIPE, SIG_IGN); // A client that left shows as a failed write.
#endif
        const auto version = build();
        // Load the project now, so the first query is quick too.
        Resident resident;
        {
            std::vector<std::string> first{"duckq"};
            if (!load.project.empty()) first.insert(first.end(), {"-p", load.project.u8string()});
            first.insert(first.end(), {"list", "files"});
            std::ostringstream ignored;
            auto outcome = runCommand(first, folder, {}, ignored, std::cerr, false, &resident);
            if (outcome.writer.joinable()) outcome.writer.join();
            if (!resident.index) return outcome.status;
            resident.index->trim();
        }
        // Keep no folder of the project open: on Windows that blocks deleting it.
        std::error_code error;
        fs::current_path(fs::temp_directory_path(error), error);
        std::cout << "duckq: serving " << selection.folder.u8string() << "; stop it with: duckq serve --stop" << std::endl;

        while (auto *client = listener.next()) {
            std::string message;
            if (!client->receive(message, RequestLimit)) continue;
            ByteWriter reply;
            Outcome outcome;
            bool last = false;
            try {
                ByteReader in(message);
                if (Request(in.number()) == Request::Stop) {
                    last = true;
                    reply.number(std::uint64_t(Reply::Answered));
                } else if (in.number() != version) {
                    reply.number(std::uint64_t(Reply::OtherBuild));
                } else {
                    const bool timings = in.number() != 0;
                    const auto workingFolder = fs::u8path(in.text());
                    std::vector<std::string> asked(size_t(std::min<std::uint64_t>(in.number(), message.size())));
                    for (auto &a : asked) a = in.text();
                    const std::string input(in.text());
                    std::ostringstream out, problems;
                    outcome = runCommand(asked, workingFolder, input, out, problems, timings, &resident);
                    reply.number(std::uint64_t(Reply::Answered));
                    reply.number(std::uint64_t(outcome.status));
                    reply.text(out.str());
                    reply.text(problems.str());
                }
                if (client->send(reply.bytes)) listener.done();
            } catch (const std::exception &e) {
                std::cerr << "duckq: " << e.what() << '\n'; // Not a duckq's request; go on with the next.
            }
            if (outcome.writer.joinable()) outcome.writer.join();
            if (resident.index) resident.index->trim();
            if (last) return 0;
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "duckq: " << e.what() << '\n';
        return 2;
    }
}
} // namespace duckq
