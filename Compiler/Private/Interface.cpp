#include "Pipeline.h"
#include <charconv>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace duck {
namespace {
using Position = std::pair<int, int>; // line, column

Position at(const Token &t) { return {t.line, t.column}; }

using MarkupPositions = std::set<std::pair<SourceId, Position>>;

// Whether an importer reads this function's body. collectSymbols works out
// which heap pointer parameters never escape from the body, the parser and
// resolveReturnRoles work out whether a pointer result hands over ownership,
// and markup in a body can add fields to the containers it names.
bool bodyNeeded(const Function &f, const MarkupPositions &markup) {
  if (f.bodyOpen.text != Tok::LeftBrace || f.bodyClose.text != Tok::RightBrace || f.bodyOpen.origin || f.bodyClose.origin) return true;
  if (f.result.depth) return true;

  for (const auto &p : f.params)
    if (p.type.depth && !p.reference) return true;

  const auto next = markup.upper_bound({f.bodyOpen.source, at(f.bodyOpen)});
  return next != markup.end() && next->first == f.bodyOpen.source && next->second < at(f.bodyClose);
}

void writeNumber(std::string &out, long long n) {
  char digits[24];
  out.append(digits, std::to_chars(digits, digits + sizeof digits, n).ptr);
  out += ' ';
}

class Reader {
  const std::string &text;
  const std::string &path;
  size_t i = 0;

public:
  Reader(const std::string &text, const std::string &path) : text(text), path(path) {}

  [[noreturn]] void bad() const { throw std::runtime_error(path + ": not a valid Duck interface file"); }

  void expectWord(const std::string &word) {
    if (text.compare(i, word.size(), word) != 0) bad();
    i += word.size();
  }

  size_t number() {
    size_t n;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data() + i, end, n);
    if (parsed.ec != std::errc{} || parsed.ptr == end || (*parsed.ptr != ' ' && *parsed.ptr != '\n')) bad();
    i = size_t(parsed.ptr - text.data()) + 1;
    return n;
  }

  int position() {
    const auto n = number();
    if (n > size_t(std::numeric_limits<int>::max())) bad();
    return int(n);
  }

  size_t count(size_t minimumBytes) {
    const auto n = number();
    if (n > (text.size() - i) / minimumBytes) bad();
    return n;
  }

  std::string_view bytes() {
    const auto length = number();

    if (length >= text.size() - i || text[i + length] != '\n') bad();

    const auto result = std::string_view(text).substr(i, length);
    i += length + 1;
    return result;
  }

  bool done() const { return i == text.size(); }
};
} // namespace

std::vector<Token> interfaceTokens(std::vector<Token> tokens, const Program &unit) {
  std::map<Position, Position> skipped; // A dropped body's '{' to its '}'.
  MarkupPositions markup;
  for (const auto &host : unit.markupHosts) markup.emplace(host.source, at(host));
  for (const auto &value : unit.markupValues) markup.emplace(value.tag.source, at(value.tag));

  auto consider = [&](const Function &f) {
    if (!bodyNeeded(f, markup)) skipped.emplace(at(f.bodyOpen), at(f.bodyClose));
  };

  for (const auto &f : unit) consider(f);
  for (const auto &f : unit.tests) consider(f);

  // Kept tokens move down over dropped bodies, so the vector is reused.
  size_t kept = 0;

  for (size_t k = 0; k < tokens.size(); ++k) {
    const bool open = !tokens[k].string && tokens[k].text == Tok::LeftBrace;
    const auto opened = at(tokens[k]);

    if (kept != k) tokens[kept] = std::move(tokens[k]);

    ++kept;

    if (!open) continue;

    const auto found = skipped.find(opened);

    if (found == skipped.end()) continue;

    // Keep the body's line breaks so the braces stay valid statement syntax.
    size_t close = k + 1;

    while (close < tokens.size() && !(!tokens[close].string && tokens[close].text == Tok::RightBrace && at(tokens[close]) == found->second))
      ++close;

    if (close == tokens.size()) continue; // Not found: keep the body as written.

    k = close - 1;
  }

  tokens.resize(kept);
  return tokens;
}

std::string writeInterface(const std::string &key, const std::vector<std::vector<Token>> &files) {
  std::string out = "duck-interface 2\nkey ";
  out += std::to_string(key.size()) + ' ' + key + '\n';
  out += "files ";
  writeNumber(out, static_cast<long long>(files.size()));
  out.back() = '\n';

  for (const auto &tokens : files) {
    const SourceId source = tokens.empty() ? 0 : tokens.front().source;
    const auto &path = sourcePath(source);
    out += std::to_string(path.size()) + ' ' + path + '\n';
    writeNumber(out, static_cast<long long>(tokens.size()));
    out.back() = '\n';

    for (const auto &t : tokens) {
      if (t.source != source) throw std::logic_error("interface tokens mix source files");

      writeNumber(out, t.line);
      writeNumber(out, t.column);
      writeNumber(out, (t.string ? 1 : 0) | (t.character ? 2 : 0));
      // A fixed spelling is written as its Tok number alone; only a literal
      // (Tok::Literal, 0) is followed by its text.
      writeNumber(out, static_cast<long long>(t.text.kind()));

      if (t.text.kind() == Tok::Literal) {
        const std::string &text = t.text;
        writeNumber(out, static_cast<long long>(text.size()));
        out += text;
        out += '\n';
      } else
        out.back() = '\n';
    }
  }

  return out;
}

std::vector<InterfaceFile> readInterface(const std::string &text, const std::string &path, std::string &key) {
  Reader in(text, path);
  in.expectWord("duck-interface 2\nkey ");
  key = in.bytes();
  in.expectWord("files ");
  // Even an empty file needs "0 <newline>0<newline>". Each token needs
  // four numbers and separators. Validate before reserving from disk data.
  const auto count = in.count(5);
  std::vector<InterfaceFile> files;
  files.reserve(count);
  std::unordered_map<std::string_view, TokenText> cache;
  for (size_t f = 0; f < count; ++f) {
    InterfaceFile file;
    file.source = in.bytes();
    const auto tokens = in.count(8);
    file.tokens.reserve(tokens);

    for (size_t k = 0; k < tokens; ++k) {
      Token t;
      t.line = in.position();
      t.column = in.position();
      const auto flags = in.number();
      if (flags != 0 && flags != 1 && flags != 3) in.bad();
      t.string = flags & 1;
      t.character = flags & 2;
      const auto kind = in.number();

      if (kind >= static_cast<size_t>(Tok::Count)) in.bad();

      if (kind == static_cast<size_t>(Tok::Literal)) {
        const auto bytes = in.bytes();
        const auto [it, added] = cache.try_emplace(bytes);
        if (added) it->second = TokenText::intern(bytes);
        t.text = it->second;
      } else t.text = TokenText(static_cast<Tok>(kind));
      file.tokens.push_back(std::move(t));
    }

    files.push_back(std::move(file));
  }

  if (!in.done()) in.bad();

  return files;
}
} // namespace duck
