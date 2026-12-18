#include "Literals.h"
#include "Pipeline.h"
#include <array>
#include <charconv>
#include <limits>
#include <stdexcept>

namespace duck {
namespace {
using Constant = DefineValue;
const char *kindName(Constant::Kind kind) {
  return kind == Constant::Bool ? "bool" : kind == Constant::Integer ? "integer" : "string";
}

// Works in the lexer's token buffer: the output is the input with directives
// and untaken #if blocks removed, so kept tokens are compacted to the front
// and the same buffer goes on to the parser.
class Preprocessor {
  std::vector<Token> &in;
  size_t kept = 0; // Tokens kept so far, at in[0, kept).
  struct Definition {
    Token name;
    Constant value;
  };
  std::map<std::string, Definition> defines;
  const Defines &given; // From outside the file: --define, or the project's [defines].
  // For all branches: which were taken by this pass or an earlier one, with
  // everything inside them, by the position of their #if.
public:
  struct Coverage {
    Branches &found;
    bool first = true;
    std::map<size_t, std::array<bool, 2>> done; // #if, #else.
    std::set<size_t> defines;
  };

private:
  Coverage *all;
  static constexpr unsigned MaxNesting = 256;
  unsigned parentheses = 0, conditionals = 0;

  bool punct(size_t k, Tok kind) const { return k < in.size() && !in[k].string && in[k].text == kind; }
  bool directive(size_t k, Tok word) const { return punct(k, Tok::Hash) && punct(k + 1, word); }
  void requireLineStart(size_t k) const {
    if (k && !punct(k - 1, Tok::Newline) && !punct(k - 1, Tok::LeftBrace) && !punct(k - 1, Tok::RightBrace))
      fail(in[k], "'#" + in[k + 1].text + "' must start a line");
  }
  size_t skipLines(size_t k) const {
    while (punct(k, Tok::Newline)) ++k;

    return k;
  }
  // The '}' matching the '{' at open. Strings never count as braces.
  size_t closing(size_t open, const std::string &directiveName) const {
    int depth = 0;

    for (size_t k = open; k < in.size(); ++k) {
      if (punct(k, Tok::LeftBrace)) ++depth;
      else if (punct(k, Tok::RightBrace) && --depth == 0) return k;
    }

    fail(in[open], "unterminated " + directiveName + " block");
  }

  // Conditions and define values share one small typed expression language
  // over the tokens in [cursor, end).
  size_t cursor = 0, end = 0;
  bool at(Tok kind) const { return cursor < end && punct(cursor, kind); }
  bool accept(Tok kind) {
    if (!at(kind)) return false;

    ++cursor;
    return true;
  }
  const Token &current() const { return in[cursor < end ? cursor : end - 1]; }
  [[noreturn]] void wrongType(const Token &t, const std::string &what, const Constant &value) const {
    fail(t, what + " requires " + (what[0] == '!' || what[0] == '&' || what[0] == '|' ? "bool" : "integer") +
                " operands, got " + kindName(value.kind));
  }
  Constant literal(const Token &t) const {
    Constant value;
    value.kind = Constant::Integer;
    const int base = integerLiteralBase(t.text);
    const std::string digits = base == 10 ? t.text.str() : t.text.substr(2);

    if (digits.empty()) fail(t, "integer literal requires digits after its prefix");

    for (char c : digits) {
      const int digit = digitValue(c);

      if (digit < 0 || digit >= base) fail(t, "#define and #if support bool, integer, and string values, not '" + t.text + "'");

      if (value.number > (std::numeric_limits<long long>::max() - digit) / base)
        fail(t, "integer in #define or #if is out of range for int64");

      value.number = value.number * base + digit;
    }

    return value;
  }
  Constant primary() {
    if (cursor >= end) fail(current(), "expected a value in #define or #if expression");

    const auto &t = in[cursor];

    if (accept(Tok::LeftParen)) {
      if (++parentheses > MaxNesting) fail(t, "preprocessor expression nesting limit exceeded");
      auto value = logicalOr();
      --parentheses;

      if (!accept(Tok::RightParen)) fail(current(), "expected ')' in #define or #if expression");

      return value;
    }

    ++cursor;

    if (t.character) fail(t, "#define and #if support bool, integer, and string values, not char");

    if (t.string) {
      Constant value;
      value.kind = Constant::Text;
      value.text = t.text;
      return value;
    }

    if (std::isdigit(static_cast<unsigned char>(t.text[0]))) return literal(t);

    if (t.text == Tok::True || t.text == Tok::False) {
      Constant value;
      value.truth = t.text == Tok::True;
      return value;
    }

    if (!isWord(t)) fail(t, "unexpected '" + t.text + "' in #define or #if expression");

    if (const auto found = defines.find(t.text); found != defines.end()) return found->second.value;
    if (const auto found = given.find(t.text); found != given.end()) return found->second;

    fail(t, "'" + t.text + "' is not defined here; a #define is visible from its line to the end of its file, "
            "and a project's flags are those in its [defines]");
  }
  Constant unary() {
    const auto start = cursor;
    while (at(Tok::Bang) || at(Tok::Minus)) ++cursor;
    auto last = cursor;
    auto value = primary();

    while (last > start) {
      const auto &t = in[--last];
      if (t.text == Tok::Bang) {
        if (value.kind != Constant::Bool) wrongType(t, "!", value);
        value.truth = !value.truth;
      } else {
        if (value.kind != Constant::Integer) wrongType(t, "-", value);
        if (value.number == std::numeric_limits<long long>::min())
          fail(t, "integer in #define or #if is out of range for int64");
        value.number = -value.number;
      }
    }

    return value;
  }
  Constant relational() {
    auto left = unary();

    while (at(Tok::Less) || at(Tok::Greater) || at(Tok::LessEqual) || at(Tok::GreaterEqual)) {
      const auto &op = in[cursor++];
      const auto right = unary();

      if (left.kind != Constant::Integer) wrongType(op, op.text, left);
      if (right.kind != Constant::Integer) wrongType(op, op.text, right);

      Constant result;
      result.truth = op.text == Tok::Less    ? left.number < right.number
                     : op.text == Tok::Greater  ? left.number > right.number
                     : op.text == Tok::LessEqual ? left.number <= right.number
                                       : left.number >= right.number;
      left = result;
    }

    return left;
  }
  Constant equality() {
    auto left = relational();

    while (at(Tok::EqualEqual) || at(Tok::NotEqual)) {
      const auto &op = in[cursor++];
      const auto right = relational();

      if (left.kind != right.kind)
        fail(op, std::string("cannot compare ") + kindName(left.kind) + " with " + kindName(right.kind) +
                     " in #define or #if");

      const bool same = left.truth == right.truth && left.number == right.number && left.text == right.text;
      Constant result;
      result.truth = op.text == Tok::EqualEqual ? same : !same;
      left = result;
    }

    return left;
  }
  // Both operands of && and || are always checked: a misspelled define must
  // not hide behind a short circuit.
  Constant logicalAnd() {
    auto left = equality();

    while (at(Tok::AndAnd)) {
      const auto &op = in[cursor++];
      const auto right = equality();

      if (left.kind != Constant::Bool) wrongType(op, "&&", left);
      if (right.kind != Constant::Bool) wrongType(op, "&&", right);

      left.truth = left.truth && right.truth;
    }

    return left;
  }
  Constant logicalOr() {
    auto left = logicalAnd();

    while (at(Tok::OrOr)) {
      const auto &op = in[cursor++];
      const auto right = logicalAnd();

      if (left.kind != Constant::Bool) wrongType(op, "||", left);
      if (right.kind != Constant::Bool) wrongType(op, "||", right);

      left.truth = left.truth || right.truth;
    }

    return left;
  }
  Constant evaluate(size_t first, size_t last, const Token &directiveToken) {
    if (first >= last) fail(directiveToken, "'#" + directiveToken.text + "' requires a value");

    cursor = first;
    end = last;
    parentheses = 0; // A tolerant pass can recover after a malformed expression.
    auto value = logicalOr();

    if (cursor != end) fail(in[cursor], "unexpected '" + in[cursor].text + "' in #define or #if expression");

    return value;
  }

  // Returns the index of the directive's last token.
  size_t define(size_t k) {
    requireLineStart(k);
    const auto &keyword = in[k + 1];
    const size_t nameAt = k + 2;

    if (nameAt >= in.size() || !isWord(in[nameAt]) || in[nameAt].text == Tok::Eof)
      fail(keyword, "#define requires a name, as in #define WIN_64 true");

    size_t last = nameAt + 1;

    while (last < in.size() && !punct(last, Tok::Newline) && !punct(last, Tok::Eof)) ++last;

    if (const auto existing = defines.find(in[nameAt].text); existing != defines.end())
      fail(in[nameAt], "'" + in[nameAt].text + "' is already defined at " + where(existing->second.name));

    if (given.count(in[nameAt].text))
      fail(in[nameAt], "'" + in[nameAt].text + "' is already defined for the whole project; remove this #define");

    if (in[nameAt].text == Tok::True || in[nameAt].text == Tok::False)
      fail(in[nameAt], "cannot #define '" + in[nameAt].text + "'");

    auto value = evaluate(nameAt + 1, last, keyword);
    defines[in[nameAt].text] = {in[nameAt], std::move(value)};
    return last - 1;
  }
  std::string written(size_t first, size_t last) const {
    std::string text;

    for (size_t k = first; k < last; ++k) {
      const bool tight = k == first || punct(k - 1, Tok::Bang) || punct(k - 1, Tok::LeftParen) || punct(k, Tok::RightParen);
      text += (tight ? "" : " ") + (in[k].string ? "\"" + in[k].text.str() + "\"" : in[k].text.str());
    }

    return text;
  }
  void keepDirective(size_t first, size_t last) {
    all->found.directives.insert(all->found.directives.end(), in.begin() + long(first), in.begin() + long(last));
  }
  Branch::State state(size_t first, size_t last, const Token &keyword) {
    try {
      const auto value = evaluate(first, last, keyword);
      return value.kind != Constant::Bool ? Branch::Unknown : value.truth ? Branch::On : Branch::Off;
    } catch (const std::exception &) {
      return Branch::Unknown;
    }
  }
  // The branch this pass takes: the active one first, then one with code no
  // pass has seen.
  bool takesElse(size_t k, Branch::State condition) const {
    const bool active = condition == Branch::Off;

    if (all->first) return active;

    const auto &done = all->done.at(k);
    return done[active] && !done[!active] ? !active : active;
  }

  // Only the active branch is copied, with its braces removed, so its
  // declarations land in the surrounding scope. An inactive branch must only
  // balance its braces; nothing inside it is read.
  size_t conditional(size_t k, bool &complete) {
    if (++conditionals > MaxNesting) fail(in[k], "#if nesting limit exceeded");
    requireLineStart(k);
    const auto &keyword = in[k + 1];
    size_t last = k + 2;

    while (last < in.size() && !punct(last, Tok::Newline) && !punct(last, Tok::LeftBrace) && !punct(last, Tok::Eof)) ++last;

    Branch::State condition;

    if (all) condition = state(k + 2, last, keyword);
    else {
      const auto value = evaluate(k + 2, last, keyword);

      if (value.kind != Constant::Bool)
        fail(keyword, std::string("#if requires a bool condition, got ") + kindName(value.kind));

      condition = value.truth ? Branch::On : Branch::Off;
    }

    const size_t open = skipLines(last);

    if (!punct(open, Tok::LeftBrace)) fail(keyword, "#if requires a { ... } block");

    const size_t close = closing(open, "#if");

    size_t finish = close, elseOpen = 0;
    const size_t elseAt = skipLines(close + 1);

    if (directive(elseAt, Tok::Else)) {
      elseOpen = skipLines(elseAt + 2);

      if (!punct(elseOpen, Tok::LeftBrace)) fail(in[elseAt + 1], "#else requires a { ... } block");

      finish = closing(elseOpen, "#else");
    }

    if (all && all->done.emplace(k, std::array<bool, 2>{false, !elseOpen}).second) {
      const auto text = "#if " + written(k + 2, last);
      auto region = [&](size_t from, size_t to, std::string name, Branch::State state) {
        all->found.regions.push_back({in[from].line, in[from].column, in[to].line, in[to].column, std::move(name), state});
      };
      keepDirective(k + 2, last);
      region(open, close, text, condition);

      if (elseOpen)
        region(elseOpen, finish, "#else of " + text,
               condition == Branch::On ? Branch::Off : condition == Branch::Off ? Branch::On : Branch::Unknown);
    }

    const bool otherwise = all ? takesElse(k, condition) : condition == Branch::Off;
    bool whole = true;

    if (!otherwise) whole = run(open + 1, close);
    else if (elseOpen) whole = run(elseOpen + 1, finish);

    if (all) {
      auto &done = all->done.at(k);
      done[otherwise] = done[otherwise] || whole;
      complete = complete && done[0] && done[1];
    }

    if (!punct(finish + 1, Tok::Newline) && !punct(finish + 1, Tok::RightBrace) && !punct(finish + 1, Tok::Eof))
      fail(in[finish + 1], "expected a new line after the #if block");

    --conditionals;
    return finish;
  }
  // Whether every branch in it has been taken by now; only known for all branches.
  bool run(size_t first, size_t last) {
    bool complete = true;

    for (size_t k = first; k < last; ++k) {
      if (!punct(k, Tok::Hash)) keep(k);
      else if (directive(k, Tok::Define)) k = all ? tolerantDefine(k) : define(k);
      else if (directive(k, Tok::If)) k = conditional(k, complete);
      else if (directive(k, Tok::Else)) fail(in[k + 1], "#else without a matching #if");
      else keep(k);
    }

    return complete;
  }
  size_t tolerantDefine(size_t k) {
    size_t last = k + 2;

    while (last < in.size() && !punct(last, Tok::Newline) && !punct(last, Tok::Eof)) ++last;

    if (all->defines.insert(k).second) keepDirective(k + 2, last);

    try {
      define(k);
    } catch (const std::exception &) {
    }

    return last - 1;
  }

  // A write lands at or behind k, never past it, so every token still to be
  // read is intact: the ones ahead, and in[k - 1] for the line-start check.
  // A copy, not a move, keeps an overwritten-from token whole for diagnostics.
  void keep(size_t k) {
    if (kept != k) in[kept] = in[k];

    ++kept;
  }

public:
  Preprocessor(std::vector<Token> &tokens, const Defines &given, Coverage *all = nullptr) : in(tokens), given(given), all(all) {}
  bool run() {
    const bool complete = run(0, in.size());
    in.erase(in.begin() + long(kept), in.end());
    return complete;
  }
};
} // namespace

std::vector<Token> preprocess(std::vector<Token> tokens, const Defines &given) {
  Preprocessor(tokens, given).run();
  return tokens;
}

std::vector<Token> preprocess(std::vector<Token> tokens, const Defines &given, Branches &all) {
  Preprocessor::Coverage coverage{all};
  bool directives = false;

  for (size_t k = 0; k + 1 < tokens.size() && !directives; ++k)
    directives = !tokens[k].string && tokens[k].text == Tok::Hash && !tokens[k + 1].string && tokens[k + 1].text == Tok::If;

  // Most files have no #if, and need no copy.
  const auto original = directives ? tokens : std::vector<Token>();

  if (Preprocessor(tokens, given, &coverage).run()) return tokens;

  coverage.first = false;

  for (bool complete = false; !complete;) {
    auto other = original;
    complete = Preprocessor(other, given, &coverage).run();
    all.others.push_back(std::move(other));
  }

  return tokens;
}

void addDefine(Defines &defines, const std::string &argument) {
  const auto wrong = [&](const std::string &why) { throw std::runtime_error("invalid define '" + argument + "': " + why); };
  const auto equals = argument.find('=');

  if (equals == std::string::npos) wrong("expected NAME=VALUE");

  const auto name = argument.substr(0, equals), text = argument.substr(equals + 1);
  const auto letter = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; };
  const auto digit = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };

  if (name.empty() || !letter(name[0]) || !std::all_of(name.begin(), name.end(), [&](char c) { return letter(c) || digit(c); }) ||
      name == "true" || name == "false")
    wrong("the name must be an identifier");

  DefineValue value;

  if (text == "true" || text == "false") {
    value.truth = text == "true";
  } else if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
    value.kind = DefineValue::Text;
    value.text = text.substr(1, text.size() - 2);
  } else {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value.number);

    if (error != std::errc() || end != text.data() + text.size())
      wrong("the value must be true, false, an int64, or text in double quotes");

    value.kind = DefineValue::Integer;
  }

  if (!defines.emplace(name, std::move(value)).second) wrong("'" + name + "' is given twice");
}
} // namespace duck
