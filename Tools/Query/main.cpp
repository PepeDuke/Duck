// duckq: search a Duck project by writing the code you are looking for.
#include "Server.h"
#include "Edit.h"
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#ifdef _WIN32
#define NOMINMAX
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <csignal>
#include <unistd.h>
#endif

namespace {
// Everything piped in. False when standard input is a keyboard, where waiting
// for text would look like hanging.
bool readInput(std::string &input) {
#ifdef _WIN32
    if (_isatty(_fileno(stdin))) return false;
    _setmode(_fileno(stdin), _O_BINARY);
#else
    if (isatty(fileno(stdin))) return false;
#endif
    char buffer[65536];
    for (size_t n; (n = std::fread(buffer, 1, sizeof buffer, stdin)) > 0;) input.append(buffer, n);
    if (std::ferror(stdin)) return false;
    if (input.compare(0, 3, "\xEF\xBB\xBF") == 0) input.erase(0, 3); // PowerShell may add a byte order mark.
    return true;
}
int run(const std::vector<std::string> &arguments) {
    if (arguments.size() > 1 && arguments[1] == "serve") return duckq::serve(arguments);
    // Edits run only in the invoking process. Never send or replay one over the server.
    // Keep searches like "write in Game" and "append or remove" working.
    if (arguments.size() >= 3 && duckq::isEdit(arguments[1]) &&
        arguments[2] != "in" && arguments[2] != "or" && arguments[2] != "not") {
        try {
            return duckq::edit(arguments, readInput);
        } catch (const std::exception &error) {
            std::cerr << "duckq: " << error.what() << '\n';
            return 2;
        }
    }
    const auto folder = std::filesystem::current_path();
    std::string input;
    if (duckq::readsInput(arguments, folder) && !readInput(input)) {
        std::cerr << "duckq: `-` reads what another command pipes in, as in: duckq \"Update()\" | duckq \"Spawn(...)\" in -\n";
        return 2;
    }
    duckq::Answer answer;
    duckq::Outcome outcome;
    if (duckq::askServer(arguments, folder, input, answer)) {
        std::cerr << answer.error;
        outcome.status = answer.status;
    } else {
        std::ostringstream out;
        outcome = duckq::runCommand(arguments, folder, input, out, std::cerr, duckq::timingsWanted());
        answer.out = out.str();
    }
    const auto &text = answer.out;
    std::fwrite(text.data(), 1, text.size(), stdout);
    // Closed before the index is written, so `duckq ... | head` ends now.
    std::fclose(stdout);
    if (outcome.writer.joinable()) outcome.writer.join();
    std::fflush(stderr);
    std::_Exit(outcome.status);
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> arguments;
    for (int i = 0; i < argc; ++i) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string text(size_t(size > 0 ? size - 1 : 0), '\0');
        if (size > 1) WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, text.data(), size, nullptr, nullptr);
        arguments.push_back(std::move(text));
    }
    return run(arguments);
}
#else
int main(int argc, char **argv) {
    // `duckq ... | head` may leave before the answer is written; the index still has to be.
    std::signal(SIGPIPE, SIG_IGN);
    return run(std::vector<std::string>(argv, argv + argc));
}
#endif
