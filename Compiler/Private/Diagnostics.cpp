#include "Diagnostics.h"
#include <fstream>
#include <sstream>

namespace duck {
namespace {
std::string lineAt(const std::string &text, int number, bool &found) {
  size_t start = 0;

  for (int line = 1; line < number && start != std::string::npos; ++line) {
    start = text.find('\n', start);

    if (start != std::string::npos) ++start;
  }

  found = start != std::string::npos;

  if (!found) return "";

  auto line = text.substr(start, text.find('\n', start) - start);

  if (!line.empty() && line.back() == '\r') line.pop_back();

  return line;
}

// Display columns of line[from, to): tabs print as four spaces, and UTF-8
// continuation bytes take no column of their own.
size_t displayWidth(const std::string &line, size_t from, size_t to) {
  size_t width = 0;

  for (size_t i = from; i < to && i < line.size(); ++i)
    width += line[i] == '\t' ? 4 : (static_cast<unsigned char>(line[i]) & 0xC0) == 0x80 ? 0 : 1;

  return width;
}

// How many bytes of line the token covers, starting at index start.
size_t tokenLength(const Token &token, const std::string &line, size_t start) {
  if (start >= line.size()) return 1;

  if (token.string) {
    const char quote = line[start];
    size_t i = start + 1;

    while (i < line.size() && line[i] != quote) i += line[i] == '\\' ? 2 : 1;

    return std::min(i + 1, line.size()) - start;
  }

  if (line.compare(start, token.text.size(), token.text) == 0) return token.text.size();

  // A call token holds its qualified name but sits on the member, as in p.Get.
  const auto member = token.text.substr(token.text.rfind('.') + 1);
  return line.compare(start, member.size(), member) == 0 ? member.size() : 1;
}

// Prints the token's source line with a caret under the token. A location
// with no source text behind it, or on a blank line, prints nothing.
void printSourceLine(std::ostream &out, const Token &token, const SourceTexts &sources) {
  if (token.text.empty() || token.line < 1 || token.column < 1) return;

  // A dependency read from its interface file was never loaded as text.
  std::string read;
  const std::string *text = nullptr;
  const auto &path = sourcePath(token.source);

  if (const auto source = sources.find(path); source != sources.end()) text = &source->second;
  else {
    std::ifstream input(path, std::ios::binary);

    if (!input) return;

    std::ostringstream all;
    all << input.rdbuf();
    read = all.str();
    text = &read;
  }

  bool found = false;
  const auto line = lineAt(*text, token.line, found);

  if (!found || line.find_first_not_of(" \t") == std::string::npos) return;

  std::string shown;

  for (char c : line) shown += c == '\t' ? std::string(4, ' ') : std::string(1, c);

  const size_t start = size_t(token.column) - 1;
  const size_t length = tokenLength(token, line, start);
  const size_t pad = displayWidth(line, 0, start) + (start > line.size() ? start - line.size() : 0);
  const size_t width = std::max<size_t>(1, displayWidth(line, start, start + length));
  auto number = std::to_string(token.line);
  number.insert(0, number.size() < 5 ? 5 - number.size() : 0, ' ');
  out << number << " | " << shown << '\n'
      << std::string(number.size(), ' ') << " | " << std::string(pad, ' ') << '^' << std::string(width - 1, '~')
      << '\n';
}
} // namespace

// The first line of what() is the error; the rest are its notes.
void printError(std::ostream &out, const CompileError &error, const SourceTexts &sources) {
  const std::string text = error.what();
  const auto newline = text.find('\n');
  out << text.substr(0, newline) << '\n';
  printSourceLine(out, error.token, sources);

  if (newline != std::string::npos) out << text.substr(newline + 1) << '\n';
}

void printErrors(std::ostream &out, const std::vector<CompileError> &errors, const SourceTexts &sources) {
  constexpr size_t maxReportedErrors = 20;

  for (size_t i = 0; i < errors.size() && i < maxReportedErrors; ++i) printError(out, errors[i], sources);

  if (errors.size() > 1)
    out << errors.size() << " errors"
        << (errors.size() > maxReportedErrors ? " (showing the first " + std::to_string(maxReportedErrors) + ")" : "")
        << '\n';
}
} // namespace duck
