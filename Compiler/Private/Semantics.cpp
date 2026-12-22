#include "Literals.h"
#include "Pipeline.h"
#include "WideInteger.h"
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <algorithm>
#include <bitset>
#include <mutex>
#include <functional>
#include <optional>
#include <sstream>

namespace duck {
std::string typeName(Type type) {
  if (markupValue(type)) return "markup";
  if (elementValue(type)) return "element";

  if (arrayValue(type)) {
    std::string dimensions;

    for (; arrayValue(type); type = *type.element)
      dimensions += "[" + (type.extent ? std::to_string(type.extent) : std::string()) + "]";

    return typeName(type) + " " + dimensions;
  }

  if (gridValue(type)) {
    std::string dimensions;

    for (unsigned i = 0; i < type.extent; ++i) dimensions += "[-]";

    return typeName(*type.element) + " " + dimensions;
  }

  if (channelValue(type)) return typeName(*type.element) + " channel";

  if (collectionValue(type)) {
    if (type.base == Type::Queue) return typeName(*type.element) + " queue";
    if (type.base == Type::Stack) return typeName(*type.element) + " stack";

    return typeName(*type.key) + ", " + typeName(*type.element) + " pair";
  }

  if (type.depth) {
    auto prefix = type.role == Type::Owner ? "owning " : type.role == Type::Alias ? "tracked " : "";
    return prefix + typeName(type.pointee()) + "*";
  }

  if (recordValue(type) || enumValue(type)) return type.record;

  if (funcValue(type)) {
    if (!type.signature) return "func";

    std::string text = "func " + typeName(type.signature->result) + "(";

    for (size_t i = 0; i < type.signature->parameters.size(); ++i)
      text += (i ? "," : "") + typeName(type.signature->parameters[i].type) +
              (type.signature->parameters[i].reference ? "&" : "");

    return text + ")";
  }

  if (customInteger(type))
    return (type.base == Type::UIntN ? "u" : "i") + std::to_string(type.bits / 8);

  switch (type.base) {
  case Type::Int8:
    return "int8";
  case Type::Short:
    return "short";
  case Type::Int:
    return "int";
  case Type::Long:
    return "long";
  case Type::UInt8:
    return "uint8";
  case Type::UInt16:
    return "uint16";
  case Type::UInt32:
    return "uint32";
  case Type::UInt64:
    return "uint64";
  case Type::Float:
    return "float";
  case Type::Double:
    return "double";
  case Type::Bool:
    return "bool";
  case Type::String: return "string";
  case Type::Name: return "name";
  case Type::Char: return "char";
  case Type::Date: return "date";
  case Type::File: return "file";
  case Type::Task: return "task";
  case Type::Time: return "time";
  case Type::DateTime: return "datetime";
  case Type::Big: return "big";
  case Type::UBig: return "ubig";
  case Type::Tiny: return "tiny";
  case Type::UTiny: return "utiny";
  case Type::Text:
    return "cstring";
  default:
    return "void";
  }
}
namespace {
bool leapYear(long long year) {
  return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}
long long daysInMonth(long long year, long long month) {
  if (month == 2) return leapYear(year) ? 29 : 28;

  return month == 4 || month == 6 || month == 9 || month == 11 ? 30 : 31;
}
// Mirrors the runtime checks in CalendarRuntime.cpp for constructors whose
// fields are all integer literals, so invalid constants never compile.
void validateCalendar(Type type, const std::vector<long long> &v, const Token &token) {
  const auto kind = typeName(type);
  auto range = [&](long long value, long long low, long long high, const std::string &field) {
    if (value < low || value > high)
      fail(token, "invalid " + kind + ": " + field + " " + std::to_string(value) +
                      " is outside " + std::to_string(low) + ".." + std::to_string(high));
  };

  if (type == Type::Char) {
    range(v[0], 0, 0x10FFFF, "code point");

    if (v[0] >= 0xD800 && v[0] <= 0xDFFF)
      fail(token, "invalid char: surrogate code point " + std::to_string(v[0]) +
                      " is not a Unicode scalar value");

    return;
  }

  size_t time = 0;

  if (type == Type::Date || type == Type::DateTime) {
    range(v[0], 1, 9999, "year");
    range(v[1], 1, 12, "month");
    const auto limit = daysInMonth(v[0], v[1]);

    if (v[2] < 1 || v[2] > limit)
      fail(token, "invalid " + kind + ": day " + std::to_string(v[2]) + " is outside 1.." +
                      std::to_string(limit) + " for month " + std::to_string(v[1]) +
                      " of year " + std::to_string(v[0]));

    time = 3;
  }

  if (type == Type::Time || type == Type::DateTime) {
    range(v[time], 0, 23, "hour");
    range(v[time + 1], 0, 59, "minute");
    range(v[time + 2], 0, 59, "second");

    if (v.size() > time + 3) range(v[time + 3], 0, 999999999, "nanosecond");
  }
}
// Rounds a decimal literal (digits * 10^exponent) to tiny's 69 significant
// digits, ties to even, exactly like the runtime. Returns the signed
// coefficient and exponent as LLVM integer constants.
std::pair<std::string, std::string> decimalLiteral(std::string digits, long long exponent,
                                                   bool negative, Type type, const Token &token) {
  const auto first = digits.find_first_not_of('0');

  if (first == std::string::npos) return {"0", "0"};

  digits = digits.substr(first);

  if (digits.size() > 69) {
    const auto dropped = digits.substr(69);
    digits.resize(69);
    exponent += (long long)dropped.size();
    const bool rest = dropped.find_first_not_of('0', 1) != std::string::npos;
    const bool odd = (digits.back() - '0') % 2 != 0;

    if (dropped[0] > '5' || (dropped[0] == '5' && (rest || odd))) {
      int i = 68;

      while (i >= 0 && digits[size_t(i)] == '9') digits[size_t(i--)] = '0';

      if (i < 0) {
        digits = "1" + std::string(68, '0');
        ++exponent;
      } else
        ++digits[size_t(i)];
    }
  }

  while (digits.size() > 1 && digits.back() == '0') {
    digits.pop_back();
    ++exponent;
  }

  const long long adjusted = exponent + (long long)digits.size() - 1;

  if (adjusted < -999999999 || adjusted > 999999999)
    fail(token, "decimal literal out of range for " + typeName(type) +
                    ": its leading digit must be within 10^-999999999..10^999999999");

  return {(negative ? "-" : "") + digits, std::to_string(exponent)};
}
// Construction parts of one container, as bits over Symbols::parts(record):
// bit i is part i, so a local missing none holds 0.
using PartSet = std::uint64_t;
inline PartSet partBit(const ConstructionPart &part) { return PartSet(1) << part.index; }
inline size_t partCount(PartSet parts) { return std::bitset<64>(parts).count(); }

struct Local {
  Type type;
  bool constant;
  bool initialized = true;
  bool receiver = false;
  bool borrowed = false; // A reference parameter: the caller owns the storage.
  // A for-each variable: its loop's position in Analyzer::iterations plus
  // one (0 for any other local), which holds the place of the collection it
  // iterates; and whether its element sits in storage that moves when the
  // collection grows.
  std::uint32_t iterating = 0;
  bool growable = false;
  // Construction parts a container local may (on some path) or must (on
  // every path) still be missing.
  PartSet mayMiss = 0, mustMiss = 0;
  Token declaration;
  bool memberLambda = false; // A func field that can only be called through its object.
  bool callOnly = false;     // Holds a lambda over this frame: it can be called, not copied.
  bool lent = false;         // Received from a function that may lend: it may not own its object.
  bool taskCopy = false;     // A `P{ }` body's copy of the starter's local: writing it changes nothing outside.
  // A field in a named scope, bound by its bare name: the scope's name, owned
  // by the field's declaration in Symbols. Null for any other local.
  const std::string *scope = nullptr;
  const Expr *constantValue = nullptr; // A # local's initializer, for Switch label checks.
};
// One block's locals. Its move is noexcept, which MSVC's std::map is not, so
// the scope stack moves its maps when it grows instead of copying them all.
struct Scope : std::map<std::string, Local> {
  Scope() = default;
  Scope(const Scope &) = default;
  Scope(Scope &&other) noexcept : std::map<std::string, Local>(std::move(other)) {}
  Scope &operator=(const Scope &) = default;
  Scope &operator=(Scope &&other) noexcept {
    std::map<std::string, Local>::operator=(std::move(other));
    return *this;
  }
};

// A scope on the stack, shared by every snapshot of the stack taken while it
// is unchanged. Branches and loops copy the stack at each split, which only
// copies these handles; a scope is copied once a path actually changes it
// (edit), so the receiver's fields and outer locals are shared by all paths.
class ScopeRef {
  std::shared_ptr<Scope> scope = std::make_shared<Scope>();

public:
  const Scope &operator*() const { return *scope; }
  const Scope *operator->() const { return scope.get(); }
  // The scope to change, made private to this stack first if it is shared.
  Scope &edit() {
    if (scope.use_count() > 1) scope = std::make_shared<Scope>(*scope);

    return *scope;
  }
  bool sameAs(const ScopeRef &other) const { return scope == other.scope; }
  size_t size() const { return scope->size(); }
  Scope::const_iterator find(const std::string &name) const { return scope->find(name); }
  Scope::const_iterator begin() const { return scope->begin(); }
  Scope::const_iterator end() const { return scope->end(); }
  const Local &at(const std::string &name) const { return scope->at(name); }
  size_t count(const std::string &name) const { return scope->count(name); }
};

} // namespace

struct AnalysisContext::Shared {
  std::mutex lock;
  std::map<std::string, ScopeRef> fields; // Each container's field scope, by container.
};
AnalysisContext::AnalysisContext() : shared(std::make_unique<Shared>()) {}
AnalysisContext::~AnalysisContext() = default;

namespace {
class Analyzer {
  const Symbols &symbols;
  AnalysisContext::Shared *shared = nullptr; // Field scopes other methods built, if any.
  using Scopes = std::vector<ScopeRef>;
  Scopes scopes;
  struct LoopFlow {
    std::vector<Scopes> continues;
    std::vector<Scopes> breaks;
    size_t depth = 0; // Scopes at or past this index belong to the loop body.
    bool isSwitch = false; // A break target only; continue passes through it.
  };
  std::vector<LoopFlow> loops;
  LoopFlow *enclosingLoop() {
    for (auto loop = loops.rbegin(); loop != loops.rend(); ++loop)
      if (!loop->isSwitch) return &*loop;

    return nullptr;
  }
  // The for-each loops being analyzed, innermost last: each collection's
  // place (see placeKey) and the variable the place starts at.
  struct Iteration {
    std::string place, root;
  };
  std::vector<Iteration> iterations;
  FunctionAnalysis analysis;
  Type result;
  const Expr *ownerDestination = nullptr;
  // Finding what a function's returns can be, before callers are analyzed.
  std::set<const Signature *> *roleInputs = nullptr;
  bool probedOwns = false, probedLends = false;
  std::string container;
  Usings usings; // Directives visible where the analyzed code was written.
  bool method = false;
  // The construction a local declaration may leave incomplete, and what it left.
  const Expr *incompleteAllowed = nullptr;
  PartSet incompleteMissing = 0;
  // The local a `return` statement may move instead of copying.
  const Expr *movable = nullptr;
  // Set in a generated static $eval: the static it initializes, and the
  // assignment target that may write it.
  std::string initializing;
  const Expr *initializationTarget = nullptr;
  bool initializerScope = false; // Analyzing a default or static initializer.
  // Inferring an untyped getter's type: its return sets the result.
  bool inferring = false;
  // A generated `$default$Field` method: the lambda it assigns is a member lambda.
  const Expr *memberLambdaSite = nullptr;
  // The lambda a local declaration may keep over this frame, and whether it did.
  const Expr *scopedLambda = nullptr;
  bool scopedLambdaBorrowed = false;
  // The enclosing states of the lambdas being analyzed, outermost first.
  // frames[i].scopes are the scopes lambda i was written in, and
  // frames[i].info describes lambda i.
  struct Frame {
    Scopes scopes;
    std::vector<LoopFlow> loops;
    std::vector<Iteration> iterations;
    Type result;
    const Expr *ownerDestination, *incompleteAllowed, *movable, *scopedLambda;
    FunctionAnalysis::LambdaInfo info;
  };
  std::vector<Frame> frames;
  const Expr *pendingTask = nullptr; // The body of the `P{ }` being checked, until its frame opens.
  std::set<std::string> pendingMoves; // Its `P[::x]` locals.
  // The `if p` branches being analyzed, whose uses of p are bound to it.
  struct CheckedPlace {
    std::string place;
    const Stmt *statement;
    size_t frame;
  };
  std::vector<CheckedPlace> checks;

  void require(Type actual, Type expected, const Token &token) {
    if (actual != expected)
      fail(token, "type mismatch: expected " + typeName(expected) + ", got " +
                      typeName(actual));
  }
  std::vector<NameUse> *noted = nullptr; // Where findLocal records what it finds, if anywhere.
  // One name is looked up several times in a row.
  static bool sameUse(const NameUse &last, const Token &token, const Local &local) {
    const auto same = [](const Token &a, const Token &b) {
      return a.line == b.line && a.column == b.column && a.text == b.text && a.source == b.source && a.mark == b.mark;
    };
    return same(last.use, token) && same(last.declaration, local.declaration);
  }
  const Local *findLocal(const Token &token) {
    const auto *local = searchLocal(token);

    if (noted && local && !(noted->size() && sameUse(noted->back(), token, *local)))
      noted->push_back({token, local->declaration, local->receiver});

    return local;
  }
  const Local *searchLocal(const Token &token) {
    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
      auto local = scope->find(token.text);

      if (local != scope->end())
        return &local->second;
    }

    return frames.empty() ? nullptr : capture(frames.size() - 1, token, scopes);
  }
  // Finds token in the scopes lambda `level` was written in, capturing through
  // any lambdas between, and binds it in `into`, the scopes of that lambda.
  const Local *capture(size_t level, const Token &token, Scopes &into) {
    const Local *outer = nullptr;
    auto &enclosing = frames[level].scopes;

    for (auto scope = enclosing.rbegin(); scope != enclosing.rend() && !outer; ++scope) {
      auto found = scope->find(token.text);

      if (found != scope->end()) outer = &found->second;
    }

    if (!outer && level > 0) outer = capture(level - 1, token, enclosing);
    if (!outer) return nullptr;

    auto &info = frames[level].info;

    if (outer->iterating)
      fail(token, "a lambda cannot capture the for loop variable '" + token.text +
                      "': it names the current element only while the loop runs; copy it into a local first");

    if (!outer->initialized) fail(token, "variable '" + token.text + "' may be read before assignment");

    if (outer->mayMiss)
      fail(token, "a lambda cannot capture '" + token.text + "' while it may be incomplete");

    if (outer->callOnly)
      fail(token, "'" + token.text + "' holds a lambda over this frame; it can be called here but not captured");

    Local inner = *outer;
    inner.borrowed = inner.growable = false;
    inner.iterating = 0;
    auto add = [&](FunctionAnalysis::Capture::Kind kind, Token named, const Type &type) {
      for (const auto &existing : info.captures)
        if (existing.token.text == named.text) return;

      info.captures.push_back({kind, named, type});
    };
    using Capture = FunctionAnalysis::Capture;

    if (info.task && info.moved.count(token.text)) {
      // Moved in with P[::x]: the task owns it, so it may change it.
      inner.constant = inner.taskCopy = inner.lent = false;
      add(Capture::Move, token, outer->type);
    } else if (outer->receiver) {
      // this and fields are reached through the captured receiver.
      Token self = token;
      self.text = Tok::This;
      Type record = Type::Record;
      record.record = container;
      add(Capture::This, self, record);
      info.usesThis = info.borrowed = true;
      info.record = container;
    } else if (info.task && outer->type.role != Type::Raw) {
      fail(token, "a task started with P{ } cannot use '" + token.text +
                      "': it refers to a heap object that other code can still reach while the task runs; "
                      "share state through static fields instead");
    } else if (outer->type.role != Type::Raw) {
      // A tracked pointer is captured as an alias: the lambda never owns it.
      inner.type.role = Type::Alias;
      inner.constant = true;
      add(Capture::Alias, token, inner.type);
    } else if (info.task && outer->borrowed) {
      fail(token, "a task started with P{ } cannot use the reference parameter '" + token.text +
                      "': the caller owns that storage and may change or free it while the task runs; "
                      "copy it into a local first, and the task gets its own copy");
    } else if (outer->borrowed) {
      add(Capture::Borrow, token, outer->type);
      info.borrowed = true;
    } else if (info.task) {
      // The task can outlive this frame and runs beside it, so it gets its own
      // copy, taken when it starts, and the local is never shared.
      if (!taskShareable(outer->type, symbols))
        fail(token, "a task started with P{ } gets its own copy of '" + token.text + "', and a '" +
                        typeName(outer->type) +
                        "' cannot be copied to another thread; copy plain values (numbers, bool, enums, text, "
                        "and containers or fixed arrays of those), or share it through a static field");

      inner.constant = inner.taskCopy = true;
      add(Capture::Copy, token, outer->type);
    } else {
      add(Capture::Box, token, outer->type);
      analysis.captured.insert(captureKey(outer->declaration));
    }

    return &into[0].edit().insert_or_assign(token.text, inner).first->second;
  }
  // The local a name refers to, to change it: lookup resolves it (capturing
  // it, or reporting an unknown name), then the scope holding it is edited.
  Local &editLocal(const Token &token) {
    lookup(token);

    for (size_t i = scopes.size(); i-- > 0;)
      if (scopes[i].count(token.text)) return scopes[i].edit().at(token.text);

    throw std::logic_error("assigned local '" + token.text + "' is not in scope");
  }
  // A use of the receiver that names no local: an implicit method or property.
  void useReceiver(const Token &token) {
    if (frames.empty() || !method) return;

    Token self = token;
    self.text = Tok::This;
    findLocal(self);
  }
  const Local &lookup(const Token &token) {
    if (auto local = findLocal(token)) return *local;

    // Initializers are analyzed without fields in scope.
    MemberPath path;

    if (initializerScope && symbols.records.count(container) &&
        symbols.findField(container, token.text, path))
      fail(token, "initializers cannot read fields; '" + token.text + "' is a field of '" + container + "'");

    fail(token, "unknown variable '" + token.text + "'" + didYouMean(token.text, visibleNames()));
  }
  // Every name a bare identifier could have meant here, nearest scope first.
  std::vector<std::string> visibleNames() const {
    std::vector<std::string> names;
    auto add = [&](const Scopes &all) {
      for (auto scope = all.rbegin(); scope != all.rend(); ++scope)
        for (const auto &[name, local] : *scope) {
          (void)local;
          names.push_back(name);
        }
    };
    add(scopes);

    for (auto frame = frames.rbegin(); frame != frames.rend(); ++frame) add(frame->scopes);

    const auto prefix = container + ".";

    for (const auto &[key, info] : symbols.statics) {
      (void)info;

      if (key.rfind(prefix, 0) == 0) names.push_back(key.substr(prefix.size()));
    }

    for (const auto &[record, info] : symbols.records) {
      (void)info;
      names.push_back(record);
    }

    return names;
  }
  // Fields and readable properties of a container, inherited ones included.
  std::vector<std::string> fieldNames(const std::string &record) const {
    std::vector<std::string> names;

    for (const auto &path : symbols.visibleFields(record))
      if (!path.field->parentView) names.push_back(path.field->name.text);

    for (const auto &member : symbols.dispatchNames(record))
      if (member.rfind("get-", 0) == 0) names.push_back(member.substr(4));

    return names;
  }
  // The likely target of a misspelled call, written as the call would be.
  std::string functionSuggestion(const std::string &op) const {
    const auto dot = op.rfind('.');
    const auto qualifier = dot == std::string::npos ? std::string() : op.substr(0, dot + 1);
    const auto scope = qualifier.empty() && !container.empty() ? container + "." : qualifier;
    std::vector<std::string> names;

    if (qualifier.empty()) names = {"Print", "Length", "CodeUnitAt", "Exec", "IsValid"};

    for (const auto &[key, signature] : symbols) {
      (void)signature;

      if (qualifier.empty() && key.find('.') == std::string::npos) names.push_back(key);
      else if (!scope.empty() && key.rfind(scope, 0) == 0 && key.find('.', scope.size()) == std::string::npos)
        names.push_back(memberName(key));
    }

    if (qualifier.empty())
      for (const auto &[record, info] : symbols.records) {
        (void)info;
        names.push_back(record);
      }

    const auto match = closestName(op.substr(qualifier.size()), names);
    return match.empty() ? "" : "; did you mean '" + qualifier + match + "'?";
  }
  void requireInitialized(const Token &token) {
    if (!lookup(token).initialized)
      fail(token,
           "variable '" + token.text + "' may be read before assignment");
  }
  // Merge only bindings visible at the join, ignoring inner scopes captured
  // on a continue edge. A variable must be initialized on every incoming edge.
  // The facts every path agrees on: initialized only if it is on every path,
  // a part may be missing if it is on some path, and must be if on all.
  Scopes merge(Scopes visible, const std::vector<Scopes> &incoming) {
    std::vector<const Local *> others(incoming.size());

    for (size_t i = 0; i < visible.size(); ++i) {
      // Every path still shares this scope unchanged, so merging changes nothing.
      if (!incoming.empty() && std::all_of(incoming.begin(), incoming.end(), [&](const Scopes &state) {
            return state.at(i).sameAs(visible[i]);
          }))
        continue;

      // Merged facts for the locals that change, applied after the walk.
      struct Change {
        std::string name;
        bool initialized;
        PartSet mayMiss, mustMiss;
        bool parts; // mayMiss and mustMiss are set.
      };
      std::vector<Change> changes;

      for (const auto &entry : visible[i]) {
        bool initialized = !incoming.empty();
        bool anyMissing = false;

        // Each incoming state's copy of this local, looked up once.
        for (size_t n = 0; n < incoming.size(); ++n) {
          others[n] = &incoming[n].at(i).at(entry.first);
          initialized = initialized && others[n]->initialized;
          anyMissing = anyMissing || others[n]->mayMiss || others[n]->mustMiss;
        }

        Change change{entry.first, initialized, 0, 0, !incoming.empty()};

        // Missing on some incoming path, or on every one.
        if (anyMissing) {
          change.mustMiss = ~PartSet(0);

          for (const auto *other : others) {
            change.mayMiss |= other->mayMiss;
            change.mustMiss &= other->mustMiss;
          }
        }

        const auto &local = entry.second;

        if (local.initialized != change.initialized ||
            (change.parts && (local.mayMiss != change.mayMiss || local.mustMiss != change.mustMiss)))
          changes.push_back(std::move(change));
      }

      if (changes.empty()) continue;

      auto &scope = visible[i].edit();

      for (auto &change : changes) {
        auto &local = scope.at(change.name);
        local.initialized = change.initialized;

        if (change.parts) {
          local.mayMiss = change.mayMiss;
          local.mustMiss = change.mustMiss;
        }
      }
    }

    return visible;
  }
  void bind(const Token &token, Local local) {
    // Lowering names the collection again on each use of the loop variable.
    for (const auto &iteration : iterations)
      if (iteration.root == token.text)
        fail(token, "'" + token.text + "' names the collection a for loop is iterating; use another name here");

    if (local.declaration.text.empty()) local.declaration = token;

    const auto [existing, added] = scopes.back().edit().emplace(token.text, local);

    if (!added)
      fail(token, "duplicate variable '" + token.text + "'" +
                      (existing->second.declaration.text.empty()
                           ? ""
                           : "; it is already declared at " + where(existing->second.declaration)));
  }
  // An enum operand decays to its underlying value; Print alone keeps the name.
  Type decay(const Expr &e, Type type) {
    if (!enumValue(type)) return type;

    const auto underlying = symbols.enums.at(type.record).type;
    analysis.conversions[&e] = underlying;
    return underlying;
  }
  // Day.Monday or Outer.Day.Monday, unless Day is a local whose field is
  // being read. The enum path resolves like a static name: from the
  // enclosing containers outward, then through using directives.
  const EnumInfo *enumOf(const Expr &e, std::string *name = nullptr) {
    if (e.kind != ExprKind::Member) return nullptr;

    std::string path;
    const Expr *root = dottedRoot(*e.args[0], path);

    if (root->kind != ExprKind::Name || findLocal(root->token)) return nullptr;

    const auto qualified = qualify(root->token.text + path, e.token,
                                   [&](const std::string &n) { return symbols.enums.count(n) != 0; });

    if (qualified.empty()) return nullptr;
    if (name) *name = qualified;

    return &symbols.enums.at(qualified);
  }
  // The member holding the smallest (Min) or largest (Max) value; the first
  // declared one when several share it. Text values have no order.
  static size_t enumExtreme(const EnumInfo &info, const std::string &name, const Token &token) {
    if (managedText(info.type))
      fail(token, "'" + name + "' holds " + typeName(info.type) + " values, which have no order, so it has no " +
                      token.text + "; it has Count");

    if (info.members.empty()) fail(token, "enum '" + name + "' has no members, so it has no " + token.text);

    // Integers are signed decimal text; floating values are LLVM hex doubles.
    auto compare = [&](const std::string &a, const std::string &b) {
      if (floating(info.type)) {
        double x = 0, y = 0;
        const uint64_t rx = std::stoull(a.substr(2), nullptr, 16), ry = std::stoull(b.substr(2), nullptr, 16);
        std::memcpy(&x, &rx, sizeof(x));
        std::memcpy(&y, &ry, sizeof(y));
        return x < y ? -1 : x > y ? 1 : 0;
      }

      const bool na = a[0] == '-', nb = b[0] == '-';

      if (na != nb) return na ? -1 : 1;

      const auto ma = na ? a.substr(1) : a, mb = nb ? b.substr(1) : b;
      const int order = ma.size() != mb.size() ? (ma.size() < mb.size() ? -1 : 1) : ma.compare(mb) < 0 ? -1 : ma == mb ? 0 : 1;
      return na ? -order : order;
    };
    const bool largest = token.text == Tok::Max;
    size_t best = 0;

    for (size_t i = 1; i < info.values.size(); ++i)
      if (const int order = compare(info.values[i], info.values[best]); largest ? order > 0 : order < 0) best = i;

    return best;
  }
  // The enum a name or dotted path such as Game.Mode denotes, or empty.
  std::string enumNamed(const Expr &e) {
    if (e.kind != ExprKind::Name && e.kind != ExprKind::Member) return "";

    std::string path;
    const Expr *root = dottedRoot(e, path);

    if (root->kind != ExprKind::Name || findLocal(root->token)) return "";

    return qualify(root->token.text + path, e.token,
                   [&](const std::string &n) { return symbols.enums.count(n) != 0; });
  }
  // `for item : Day` visits each member in declaration order (`for -item`
  // in reverse); `for i, item : Day` also numbers them from 0 as ints. The
  // loop variables are constants.
  void bindEnumIteration(const Stmt &s, const std::string &record) {
    analysis.enumLoops[&s] = record;
    Type type = Type::Enum;
    type.record = record;
    auto name = s.token;
    name.text = s.name;
    bind(name, {type, true});

    if (s.key.empty()) return;

    name.text = s.key;
    bind(name, {Type::Int, true});
  }
  // d.Name (the member's name) and d.Value (its underlying value) on an enum
  // value; Void for any other expression.
  Type enumProperty(const Expr &e) {
    if (e.kind != ExprKind::Member || (e.token.text != Tok::NameProperty && e.token.text != Tok::Value)) return Type::Void;
    if (analysis.enumProperties.count(&e)) return analysis.expressionTypes.at(&e);
    if (enumOf(e) || !staticPath(e).empty()) return Type::Void;

    const auto &base = *e.args[0];
    const bool constant = enumOf(base) != nullptr;
    const auto type = !constant && storage(base) ? location(base).type : expression(base);

    if (!enumValue(type)) return Type::Void;

    const auto result = e.token.text == Tok::NameProperty ? Type(Type::Name) : symbols.enums.at(type.record).type;
    requireComplete(base);
    analysis.expressionTypes[&base] = type;
    analysis.enumProperties[&e] = e.token.text;
    analysis.expressionTypes[&e] = result;
    return result;
  }
  // The function a direct call resolves to, or null.
  const Signature *calledFunction(const Expr &e) const {
    if (e.kind != ExprKind::Call) return nullptr;

    const auto target = analysis.callTargets.find(&e);
    return target == analysis.callTargets.end() ? nullptr : &symbols.at(target->second);
  }
  // `::` takes ownership, which a function that only lends never gives.
  void requireOwningResult(const Expr &source, const Token &token) const {
    if (const auto *called = calledFunction(source); called && called->lends && !called->owns)
      fail(token, "'" + source.token.text + "' only lends its result, so '::' cannot take ownership of it; "
                  "receive it with ':'");
  }
  // A condition takes a bool or a pointer, which is true when it is not null.
  Type truth(const Expr &e, Type type, const Token &token) {
    if (type.depth) {
      analysis.pointerTests.insert(&e);
      return Type::Bool;
    }

    require(type, Type::Bool, token);
    return type;
  }
  // Named storage holding a tracked reference, which an alias can be taken from.
  bool trackedPlace(const Expr &e) {
    std::string owner;
    return (e.kind == ExprKind::Name || e.kind == ExprKind::Member || e.kind == ExprKind::Index) && !propertyOf(e, owner) &&
           !analysis.collectionMembers.count(&e);
  }
  // How a chain of names and fields was written, without `this`; empty for
  // anything else. Conservative: it ignores shadowing.
  static std::string pathText(const Expr &e) {
    if (e.kind == ExprKind::Name) return e.token.text;
    if (e.kind != ExprKind::Member) return "";

    const auto base = pathText(*e.args[0]);

    if (base.empty()) return "";

    return base == "this" ? e.token.text.str() : base + "." + e.token.text;
  }
  static bool writesPath(const Expr *e, const std::string &path) {
    if (!e) return false;

    const auto written = pathText(*e);
    return !written.empty() && (written == path || path.rfind(written + ".", 0) == 0);
  }
  // Whether a statement assigns the path or one it goes through, or moves it.
  static bool writesPlace(const Stmt &s, const std::string &path) {
    if (writesPath(s.target.get(), path)) return true;

    if ((s.kind == StmtKind::Own || s.kind == StmtKind::MoveInto || s.kind == StmtKind::ReturnOwner) && writesPath(s.expr.get(), path))
      return true;

    if ((s.initializer && writesPlace(*s.initializer, path)) || (s.step && writesPlace(*s.step, path))) return true;
    for (const auto &child : s.body) if (writesPlace(*child, path)) return true;
    for (const auto &child : s.alternate) if (writesPlace(*child, path)) return true;

    return false;
  }
  // An owner a transfer can take: a call result or mutable owning storage.
  bool ownerSource(const Expr &e) {
    return e.kind == ExprKind::Call || ((e.kind == ExprKind::Name || e.kind == ExprKind::Member) && !location(e).constant);
  }
  // `target :: source` moves or allocates into an owning field.
  void ownershipMove(const Expr &target, const Expr &source, const Token &token) {
    requireComplete(target);
    const auto destination = location(target);

    if (destination.type.role != Type::Owner)
      fail(token, "'::' into a field needs an owning field, declared as T* " + target.token.text + "() or T* " +
                      target.token.text + " :: null");

    if (destination.constant) constantTarget(target, token);

    const auto payload = destination.type.pointee();
    const bool literal = source.kind == ExprKind::Int || source.kind == ExprKind::Real ||
                         (source.kind == ExprKind::Unary && source.token.text == Tok::Minus && source.args[0]->kind == ExprKind::Int);
    ownerDestination = &source;
    const auto type = expression(source, (literal && numeric(payload)) || source.kind == ExprKind::Initializer
                                             ? payload : Type(Type::Void));
    ownerDestination = nullptr;

    if (!type.depth) {
      if (!heapValue(type)) fail(token, "heap allocation requires a scalar or container value");

      convert(source, type, payload);
      return;
    }

    if (type.role != Type::Owner || !ownerSource(source))
      fail(token, "ownership transfer requires a mutable owning source");

    require(type.pointee(), payload, token);
    requireOwningResult(source, token);
    const auto moved = pathText(source);

    if (!moved.empty() && pathText(target).rfind(moved + ".", 0) == 0)
      fail(token, "cannot move '" + moved + "' into its own field '" + pathText(target) +
                      "': it would create an ownership cycle");
  }
  // Whether a tracked or owning `from` may be stored in the alias slot `to`
  // of a parent container's type, as a Reactor in a Part* []. The parent must
  // be on the first-parent chain, whose states all start at the object's
  // address, so the alias word needs no adjusting; calls through it reach the
  // object's own overrides by the dispatch views its heap block records.
  bool upcast(const Expr &e, const Type &from, const Type &to) {
    if (to.role != Type::Alias || from.role == Type::Raw || from.depth != 1 || to.depth != 1 ||
        !recordValue(from.pointee()) || !recordValue(to.pointee()) || from.record == to.record ||
        !symbols.derivesFrom(from.record, to.record))
      return false;

    if (!symbols.firstParentAncestor(from.record, to.record))
      fail(e.token, "a tracked " + to.record + "* can refer to a " + from.record + " only through first parents: " +
                        to.record + " must be the first parent of " + from.record + ", or of its first parent, and so on");

    return true;
  }
  void convert(const Expr &e, Type from, Type to) {
    // A tracked reference stored in an alias slot takes a counted reference.
    if (to.role == Type::Alias && from.role != Type::Raw && from.depth &&
        (from.pointee() == to.pointee() || upcast(e, from, to))) {
      if (!trackedPlace(e)) fail(e.token, "tracked aliases require a named source");

      analysis.conversions[&e] = to;
      return;
    }

    if (from == to)
      return;

    if (enumValue(from)) {
      const auto underlying = symbols.enums.at(from.record).type;

      if (underlying == to || (numeric(underlying) && numeric(to) && commonNumeric(underlying, to) == to) ||
          (arbitraryNumber(to) && arbitraryCommon(underlying, to) == to)) {
        analysis.conversions[&e] = to;
        return;
      }
    }

    if ((from.role == Type::Raw && from.depth && to == Type::Pointer) ||
        (numeric(from) && numeric(to) && commonNumeric(from, to) == to) ||
        (arbitraryNumber(to) && arbitraryCommon(from, to) == to)) {
      analysis.conversions[&e] = to;
      return;
    }

    if (numeric(from) && numeric(to))
      fail(e.token, "type mismatch: expected " + typeName(to) + ", got " + typeName(from) +
                        "; this conversion can lose data, so write an explicit cast: (" + typeName(to) + ")value");

    require(from, to, e.token);
  }
  Type common(Type a, Type b, const Token &token) {
    const auto type = commonNumeric(a, b);

    if (type == Type::Void)
      fail(token, "mixed signed and unsigned values require an explicit cast: "
                  "no common integer type can represent both ranges");

    return type;
  }
  // How storage was written, for diagnostics: rows[...], box.Items.
  static std::string storageText(const Expr &e) {
    if (e.kind == ExprKind::Index) return storageText(*e.args[0]) + "[...]";
    if (e.kind == ExprKind::Member) return storageText(*e.args[0]) + "." + e.token.text;
    if (e.kind == ExprKind::Unary) return "*" + storageText(*e.args[0]);

    return e.token.text;
  }
  Type expression(const Expr &e, Type expected = Type::Void) {
    requireComplete(e);
    auto type = checkExpression(e, expected);
    analysis.expressionTypes.emplace(&e, type);

    // Reading stored container state as a value copies it. A container
    // with a destructor is destroyed exactly once, so it is move-only.
    if (recordValue(type) && e.addressable() && !analysis.properties.count(&e) && &e != movable &&
        symbols.destructible(type.record))
      fail(e.token, "cannot copy '" + type.record + "': " +
                        (moveOnlyByCollection(type.record) ? "it holds a collection, so it is move-only"
                                                           : "it has a destructor") +
                        "; pass it by reference (&), or return a local to move it");

    if (collectionValue(type) && e.addressable() && !analysis.properties.count(&e) && &e != movable)
      fail(e.token, "cannot copy " + typeName(type) + " '" + storageText(e) +
                        "': collections are move-only; pass it by reference (&), or return a local to move it");

    if (fileValue(type) && e.addressable() && &e != movable)
      fail(e.token, "cannot copy file '" + storageText(e) +
                        "': a file is move-only; pass it by reference (file&), or return a local to move it");

    if (taskValue(type) && e.addressable() && &e != movable)
      fail(e.token, "cannot copy task '" + storageText(e) +
                        "': a task is move-only; pass it by reference (task&), or return a local to move it");

    if (channelValue(type) && e.addressable() && &e != movable)
      fail(e.token, "cannot copy channel '" + storageText(e) + "': a channel is move-only; pass it by reference (" +
                        typeName(type) + "&), or share it through a static field");

    if (arrayValue(type) && symbols.moveOnly(type) && e.addressable() && !analysis.properties.count(&e) &&
        &e != movable)
      fail(e.token, "cannot copy " + typeName(type) + " '" + storageText(e) + "': " +
                        (dynamicArray(type) ? "dynamic arrays are move-only"
                                            : "its elements cannot be copied implicitly, so it is move-only") +
                        "; pass it by reference (&), or return a local to move it");

    if (expected != Type::Void) {
      convert(e, type, expected);
      return expected;
    }

    return type;
  }
  // A container that is move-only only because collections live in it.
  bool moveOnlyByCollection(const std::string &record) const {
    if (symbols.count(destructorKey(record))) return false;

    for (const auto &field : symbols.records.at(record).fields)
      if (recordValue(field.type) && symbols.destructible(field.type.record) &&
          !moveOnlyByCollection(field.type.record))
        return false;

    return true;
  }
  // A protected member is visible inside its declaring container, the
  // static containers nested in it, and containers that derive from it.
  void requireAccess(bool isProtected, const std::string &declaring,
                     const std::string &member, const Token &token) const {
    if (!isProtected || container == declaring || container.rfind(declaring + ".", 0) == 0 ||
        symbols.derivesFrom(container, declaring))
      return;

    fail(token, "'" + member + "' is a protected member of '" + declaring +
                    "'; access it through a public member instead");
  }
  void requireAccess(Symbols::const_iterator function, const Token &token) const {
    const auto &name = function->first;
    const auto dot = name.rfind('.');

    if (dot != std::string::npos)
      requireAccess(function->second.protectedAccess, name.substr(0, dot),
                    propertyName(name).empty() ? memberName(name) : propertyName(name), token);
  }
  std::string constructorText(const std::string &key) const {
    const auto &params = symbols.at(key).parameters;
    const bool partial = memberName(key).rfind("$part", 0) == 0;
    std::string text = (partial ? "-" : "") + key.substr(0, key.rfind('.')) + "(";

    for (size_t i = 1; i < params.size(); ++i)
      text += (i > 1 ? ", " : "") + typeName(params[i].type) + (params[i].reference ? "&" : "");

    return text + ")";
  }
  std::string partsText(const std::string &record, PartSet ids) const {
    std::string text;

    for (const auto &part : symbols.parts(record))
      if (ids & partBit(part)) text += (text.empty() ? "" : ", ") + part.text();

    return text;
  }
  struct ConstructionSplit {
    std::vector<PartCall> calls;
    PartSet missing = 0;
    bool exact = true;
  };
  ConstructionSplit chooseSplit(const Expr &e, const std::string &record, const std::string &given, const std::vector<ConstructionSplit> &splits) {
    size_t fewest = partCount(splits.front().missing);

    for (const auto &split : splits) fewest = std::min(fewest, partCount(split.missing));

    std::vector<ConstructionSplit> best, exact;

    for (const auto &split : splits)
      if (partCount(split.missing) == fewest) {
        best.push_back(split);

        if (split.exact) exact.push_back(split);
      }

    if (best.size() > 1 && exact.size() == 1) best = exact;

    auto describe = [&](const ConstructionSplit &split) {
      std::string text;

      for (const auto &call : split.calls)
        if (call.count) text += (text.empty() ? "" : " + ") + constructorText(call.key);

      return text.empty() ? std::string("no arguments") : text;
    };

    if (best.size() > 1)
      fail(e.token, "constructor call " + record + "(" + given + ") is ambiguous between " +
                        describe(best[0]) + " and " + describe(best[1]));

    return best.front();
  }
  // Code analyzed only to learn its types, and analyzed again for real later:
  // what it records is dropped. A trial starts with an empty record, so its
  // cost does not grow with the function around it.
  class Trial {
    Analyzer &self;
    FunctionAnalysis before;
    const Scopes scopes;
    bool open = true;

  public:
    explicit Trial(Analyzer &self) : self(self), before(std::move(self.analysis)), scopes(self.scopes) { clear(); }
    Trial(const Trial &) = delete;
    Trial &operator=(const Trial &) = delete;
    ~Trial() { end(); }
    void again() {
      clear();
      self.scopes = scopes;
    }
    void end() {
      if (!open) return;

      open = false;
      self.analysis = std::move(before);
      self.scopes = scopes;
    }

  private:
    void clear() {
      self.analysis = FunctionAnalysis();
      self.analysis.captured = before.captured; // All that is read of the code around it.
    }
  };
  // Splits a call's arguments across construction parts in order. Each part
  // takes the arguments of one of its overloads (none for its automatic
  // overload), or, when it has no automatic overload, may be left missing.
  // The split leaving the fewest parts missing wins, then one whose
  // overloads match the argument types exactly; others are ambiguous.
  std::vector<PartCall> plan(const Expr &e, const std::string &record,
                             const std::vector<ConstructionPart> &parts, PartSet &missing) {
    Trial trial(*this);
    // Argument types without a target type. Addressable arguments are read
    // as storage, so reference parameters and move-only values compare too.
    std::vector<Type> natural;
    std::vector<bool> addressable;

    for (const auto &argument : e.args) {
      addressable.push_back(storage(*argument));
      natural.push_back(addressable.back() ? location(*argument).type : expression(*argument));
    }

    trial.again();
    std::map<std::pair<std::string, size_t>, std::pair<bool, bool>> checked;
    auto check = [&](const std::string &key, size_t first) {
      auto found = checked.find({key, first});

      if (found != checked.end()) return found->second;

      const auto &params = symbols.at(key).parameters;
      bool exact = true, viable = true;

      for (size_t i = 1; i < params.size(); ++i)
        exact = exact && natural[first + i - 1] == params[i].type &&
                (!params[i].reference || addressable[first + i - 1]);

      try {
        arguments(e, symbols.at(key), 1, first, params.size() - 1);
      } catch (const std::runtime_error &) {
        viable = false;
      }

      trial.again();
      return checked[{key, first}] = {viable, exact};
    };
    std::vector<ConstructionSplit> splits;
    ConstructionSplit current;
    std::function<void(size_t, size_t)> search = [&](size_t index, size_t position) {
      if (index == parts.size()) {
        if (position == e.args.size()) splits.push_back(current);

        return;
      }

      const auto &part = parts[index];

      for (const auto &key : part.overloads) {
        const size_t count = symbols.at(key).parameters.size() - 1;

        if (position + count > e.args.size()) continue;

        const auto [viable, exact] = count ? check(key, position) : std::pair<bool, bool>{true, true};

        if (!viable) continue;

        const auto saved = current;
        current.calls.push_back({part.path, key, position, count});
        current.exact = current.exact && exact;
        search(index + 1, position + count);
        current = saved;
      }

      if (part.automatic.empty()) {
        const auto saved = current;
        current.missing |= partBit(part);
        search(index + 1, position);
        current = saved;
      }
    };
    search(0, 0);
    trial.end();
    std::string given;

    for (size_t i = 0; i < natural.size(); ++i) given += (i ? ", " : "") + typeName(natural[i]);

    if (splits.empty()) {
      std::string list;

      for (const auto &part : parts)
        for (const auto &key : part.overloads) list += (list.empty() ? "" : ", ") + constructorText(key);

      fail(e.token, "no constructor of '" + record + "' accepts (" + given + "); candidates: " + list);
    }

    const auto chosen = chooseSplit(e, record, given, splits);

    for (const auto &call : chosen.calls)
      if (call.count) arguments(e, symbols.at(call.key), 1, call.first, call.count);

    missing = chosen.missing;
    return chosen.calls;
  }
  // Construction of `record` from a call's arguments. Only a declared local
  // may be left incomplete; it is completed later with `local(...)`.
  Type construction(const Expr &e, const std::string &record) {
    Type type = Type::Record;
    type.record = record;
    const auto parts = symbols.parts(record);

    if (parts.empty()) {
      if (!e.args.empty())
        fail(e.token, "'" + record + "' declares no constructors; default container construction takes no arguments");

      analysis.constructions[&e] = {};
      return type;
    }

    PartSet missing = 0;
    analysis.constructions[&e] = plan(e, record, parts, missing);

    if (&e == incompleteAllowed) incompleteMissing = missing;
    else if (missing) incomplete(e.token, record, missing);

    return type;
  }
  [[noreturn]] void incomplete(const Token &token, const std::string &record,
                               PartSet missing) const {
    fail(token, "this construction of '" + record + "' leaves " + partsText(record, missing) +
                    " missing; pass arguments for every part, or declare a local (" + record +
                    " x(...)) and complete it later with x(...)");
  }
  // The parts a default construction leaves missing: those without an
  // automatic overload.
  PartSet defaultMissing(const std::string &record) const {
    PartSet missing = 0;

    for (const auto &part : symbols.parts(record))
      if (part.automatic.empty()) missing |= partBit(part);

    return missing;
  }
  // A local that may still miss construction parts cannot be used as a
  // whole: no method calls, references, copies, moves, or assignment.
  void requireComplete(const Expr &e) const {
    if (e.kind != ExprKind::Name) return;

    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
      auto local = scope->find(e.token.text);

      if (local == scope->end()) continue;

      if (local->second.mayMiss)
        fail(e.token, "'" + e.token.text + "' may be incomplete: " +
                          partsText(local->second.type.record, local->second.mayMiss) +
                          " may still be missing; complete it with " + e.token.text + "(...) first");

      return;
    }
  }
  // Every local in scopes[first..] must be complete where they end.
  void requireCompleteScopes(size_t first) const {
    for (size_t i = first; i < scopes.size(); ++i)
      for (const auto &[name, local] : scopes[i])
        if (local.mayMiss)
          fail(local.declaration, "'" + name + "' may be incomplete when its scope ends: " +
                                      partsText(local.type.record, local.mayMiss) +
                                      " may still be missing; complete it with " + name +
                                      "(...) on every path");
  }
  // `g(w)` supplies parts the local g is missing on every path.
  Type completion(const Expr &e) {
    size_t depth = scopes.size();

    while (depth > 0 && !scopes[depth - 1].count(e.token.text)) --depth;

    --depth; // The scope index holding the local; findLocal found it.
    // plan() restores the scopes after each trial, so look the local up again
    // after it rather than holding a pointer across it.
    auto local = [&]() -> const Local & { return scopes[depth].at(e.token.text); };
    const auto record = local().type.record;

    if (const auto *loop = enclosingLoop(); loop && depth < loop->depth)
      fail(e.token, "complete '" + e.token.text + "' outside the loop; a loop body can run more than "
                    "once, which would construct a part twice");

    std::vector<ConstructionPart> parts;

    for (const auto &part : symbols.parts(record))
      if (local().mustMiss & partBit(part)) parts.push_back(part);

    if (parts.empty())
      fail(e.token, "'" + e.token.text + "' was completed on some paths but not others; " +
                        partsText(record, local().mayMiss) + " may already have run");

    PartSet missing = 0;
    auto calls = plan(e, record, parts, missing);

    if (calls.empty()) fail(e.token, "completing '" + e.token.text + "' requires arguments for " +
                                         partsText(record, local().mustMiss));

    for (const auto &call : calls)
      for (const auto &part : parts)
        if (part.path == call.path && std::find(part.overloads.begin(), part.overloads.end(), call.key) !=
                                          part.overloads.end()) {
          auto &completed = scopes[depth].edit().at(e.token.text);
          completed.mayMiss &= ~partBit(part);
          completed.mustMiss &= ~partBit(part);
        }

    analysis.completions[&e] = std::move(calls);
    return Type::Void;
  }
  // `g(5)` on a complete object of `record` (a local, a reference, a
  // pointer's payload, or owner's field at `field`) constructs a new state,
  // which must be complete, and replaces the old one in the same storage.
  // Takes names by value: plan() restores the scopes, which may hold them.
  Type reinitialization(const Expr &e, const std::string record, const std::string owner = "",
                        const std::vector<size_t> field = {}) {
    const auto saved = incompleteAllowed;
    incompleteAllowed = &e;
    const auto type = construction(e, record);
    incompleteAllowed = saved;

    if (incompleteMissing) {
      const auto missing = incompleteMissing;
      incompleteMissing = 0;
      fail(e.token, "reinitializing '" + e.token.text + "' leaves " + partsText(record, missing) +
                        " missing; a reinitialization must pass arguments for every part");
    }

    auto calls = std::move(analysis.constructions.at(&e));
    analysis.constructions.erase(&e);
    analysis.reinitializations[&e] = {type, std::move(calls), owner, field};
    return Type::Void;
  }
  // Checks a call's arguments [first, first + count) against a signature's
  // parameters from offset.
  void arguments(const Expr &e, const Signature &signature, size_t offset, size_t first = 0,
                 size_t count = std::string::npos) {
    if (count == std::string::npos) count = e.args.size();

    for (size_t i = 0; i < count; ++i) {
      const auto &argument = *e.args[first + i];
      const auto &parameter = signature.parameters[i + offset];

      if (parameter.reference) {
        requireComplete(argument);
        auto local = location(argument);

        if (heapStorage(argument)) fail(argument.token, "cannot expose tracked heap storage by reference");

        if (growableElement(argument))
          fail(argument.token, "cannot pass an element of a dynamic array by reference, nor a pair value: "
                               "adding elements can move it; copy it into a local first");

        if (local.constant) fail(argument.token, "cannot pass a constant to a mutable reference");

        // A derived container passes its state for the parameter's parent.
        std::vector<size_t> path;

        if (recordValue(local.type) && recordValue(parameter.type) && local.type != parameter.type) {
          const auto count = symbols.parentPath(local.type.record, parameter.type.record, path);

          if (count > 1)
            fail(argument.token, "'" + local.type.record + "' contains '" + parameter.type.record +
                                     "' through more than one parent, so the reference would be ambiguous");

          if (count) {
            analysis.upcasts[&argument] = path;
            continue;
          }
        }

        require(local.type, parameter.type, argument.token);
      } else if (auto tracked = argument.addressable() && parameter.type.depth ? expression(argument) : Type(Type::Void);
                 tracked.role != Type::Raw) {
        tracked.role = Type::Raw;

        if (!signature.nonescapingParameters.count(i + offset) || tracked != parameter.type)
          fail(argument.token, "tracked pointer requires a proven nonescaping parameter of matching type");

        analysis.conversions[&argument] = parameter.type;
      } else
        expression(argument, parameter.type);
    }
  }
  // The qualified name a relative name or path denotes, or empty. Each scope
  // from the innermost container outward, then file scope, is searched for
  // its own member first and then through the using directives declared in
  // it; two directives that both provide the name make it ambiguous.
  template <class Exists>
  std::string qualify(const std::string &op, const Token &token, Exists exists) const {
    for (auto scope = container;;) {
      const auto direct = scope.empty() ? op : scope + "." + op;

      if (exists(direct)) return direct;

      std::string found, via;

      if (usings)
        for (const auto &directive : *usings) {
          const auto candidate = directive.target + "." + op;

          if (directive.level != scope || !exists(candidate) || candidate == found) continue;

          if (!found.empty())
            fail(token, "'" + op + "' is ambiguous between '" + found + "' (using " + via +
                            ") and '" + candidate + "' (using " + directive.target + ")");

          found = candidate;
          via = directive.target;
        }

      if (!found.empty()) return found;
      if (scope.empty()) return "";

      const auto dot = scope.rfind('.');
      scope = dot == std::string::npos ? "" : scope.substr(0, dot);
    }
  }
  Symbols::const_iterator resolve(const std::string &op, const Token &token) const {
    const auto name = qualify(op, token, [&](const std::string &n) { return symbols.count(n) != 0; });
    return name.empty() ? symbols.end() : symbols.find(name);
  }
  // The qualified container a construction call such as `Space()` or
  // `Name.Space()` names, resolved like a function, or empty.
  std::string resolveRecord(const std::string &op, const Token &token) const {
    return qualify(op, token, [&](const std::string &n) { return symbols.records.count(n) != 0; });
  }
  // The expression a dotted path starts from, with the rest of the path, as
  // ".a.b", appended to suffix's front.
  static const Expr *dottedRoot(const Expr &e, std::string &suffix) {
    const Expr *root = &e;

    while (root->kind == ExprKind::Member) {
      suffix = "." + root->token.text + suffix;
      root = root->args[0].get();
    }

    return root;
  }
  // The qualified static field a name or dotted path denotes, resolved from
  // the innermost static container outward, or empty. Locals shadow statics.
  std::string staticPath(const Expr &e) {
    std::string path;
    const Expr *root = dottedRoot(e, path);

    if (root->kind != ExprKind::Name || findLocal(root->token)) return "";

    path = root->token.text + path;
    return qualify(path, e.token, [&](const std::string &n) { return symbols.statics.count(n) != 0; });
  }
  // `Game.Scor` where Game is a container and no local: name the missing
  // field rather than calling the container an unknown variable.
  void rejectUnknownStatic(const Expr &e) {
    std::string path;
    const Expr *root = dottedRoot(*e.args[0], path);

    if (root->kind != ExprKind::Name || findLocal(root->token) || !staticPath(e).empty()) return;

    if (std::string owner; propertyOf(*root, owner)) return;

    // A static-only container has no record: its members are what show it exists.
    const auto record = qualify(root->token.text + path, root->token, [&](const std::string &n) {
      auto holds = [&](const auto &table) {
        const auto member = table.lower_bound(n + ".");
        return member != table.end() && member->first.rfind(n + ".", 0) == 0;
      };
      return symbols.records.count(n) != 0 || holds(symbols.statics) || holds(symbols);
    });

    if (record.empty()) return;

    std::vector<std::string> names;

    for (const auto &[key, info] : symbols.statics) {
      (void)info;

      if (key.rfind(record + ".", 0) == 0 && key.find('.', record.size() + 1) == std::string::npos)
        names.push_back(memberName(key));
    }

    fail(e.token, "container '" + record + "' has no static field '" + e.token.text + "'" +
                      didYouMean(e.token.text, names));
  }
  // True when e, or a dotted prefix of it, is static storage.
  bool staticStorage(const Expr &e) {
    for (const Expr *part = &e;; part = part->args[0].get()) {
      if (!staticPath(*part).empty()) return true;
      if (part->kind != ExprKind::Member) return false;
    }
  }
  bool accessible(bool isProtected, const std::string &declaring) const {
    return !isProtected || container == declaring || container.rfind(declaring + ".", 0) == 0 ||
           symbols.derivesFrom(container, declaring);
  }
  // Whether e names a property: `Age` inside a method of a container that
  // has one and no local or field of that name, or `p.Age` where p's
  // container has no accessible field Age. A property may share its name
  // with a protected field, which it then exposes to outside code. Sets
  // owner to the receiver's container.
  bool propertyOf(const Expr &e, std::string &owner) {
    if (threadProperty(e)) return false;
    auto has = [&](const std::string &record, const std::string &name) {
      MemberPath path;
      return symbols.findMethod(record, "get-" + name, path) != symbols.end() ||
             symbols.findMethod(record, "set-" + name, path) != symbols.end();
    };

    if (e.kind == ExprKind::Name) {
      if (findLocal(e.token) || !method || !symbols.records.count(container) || !staticPath(e).empty())
        return false;

      if (!has(container, e.token.text)) return false;

      owner = container;
      useReceiver(e.token);
      return true;
    }

    if (e.kind == ExprKind::Index) {
      // grid[x][y] and markup's x.Label[i] index in their own ways.
      const auto &base = *e.args[0];
      indexedBases.insert(&base);

      if (std::vector<const Expr *> coordinates; gridAccess(e, coordinates)) return false;
      Type type = storage(base) ? location(base).type : expression(base);

      if (analysis.markupLookups.count(&base)) return false;

      if (type.depth) type = type.pointee();
      if (!recordValue(type) || indexer(e, type.record).empty()) return false;

      owner = type.record;
      return true;
    }

    if (e.kind != ExprKind::Member || enumOf(e) || !staticPath(e).empty() || enumProperty(e) != Type::Void) return false;

    const auto &base = *e.args[0];
    Type type = storage(base) ? location(base).type : expression(base);

    if (type.depth) type = type.pointee();
    if (!recordValue(type)) return false;

    MemberPath field;

    if (symbols.findField(type.record, e.token.text, field) &&
        accessible(field.field->protectedAccess, field.declaring))
      return false;

    if (!has(type.record, e.token.text)) return false;

    owner = type.record;
    return true;
  }
  // The [] declaration `x[key]` calls on a container: the one taking the
  // key's own type, else for text a name or string key, and for an integer
  // an int or long key. Empty when the container declares none of them.
  std::string indexer(const Expr &e, const std::string &record) {
    // A literal takes its type from the declaration chosen, so it is not
    // typed here: it would keep the type it got first.
    const auto &keyExpr = *e.args[1];
    std::vector<std::string> candidates;

    if (keyExpr.kind == ExprKind::Text) {
      candidates = {"name", "string"};
    } else if (keyExpr.kind == ExprKind::Int) {
      candidates = {"int", "long"};
    } else {
      const auto key = expression(keyExpr);
      candidates.push_back(typeName(key));

      if (key == Type::Name || key == Type::String) candidates.insert(candidates.end(), {"name", "string"});
      if (integral(key) || enumValue(key)) candidates.insert(candidates.end(), {"int", "long"});
    }

    for (const auto &candidate : candidates) {
      MemberPath path;

      if (symbols.findMethod(record, "index-" + candidate, path) != symbols.end()) return "index-" + candidate;
    }

    return "";
  }
  // q.Front, s.Top, p.Last, p.LastKey, and .Len on stored collections; Void
  // when e is not such a read.
  Type collectionMember(const Expr &e) {
    if (e.kind != ExprKind::Member || enumOf(e) || !staticPath(e).empty() || enumProperty(e) != Type::Void) return Type::Void;

    const auto &base = *e.args[0];

    if (!storage(base)) return Type::Void;

    const auto type = location(base).type;

    if (fileValue(type)) {
      if (e.token.text != Tok::IsOpen)
        fail(e.token, "file has no member '" + e.token.text + "'; a file has IsOpen and the methods Open, Create, "
                      "Append, Read, ReadText, Write, and Close");

      requireComplete(base);
      analysis.collectionMembers[&e] = "IsOpen";
      analysis.expressionTypes[&e] = Type::Bool;
      return Type::Bool;
    }

    if (channelValue(type)) {
      if (e.token.text != Tok::CountProperty)
        fail(e.token, "channel has no member '" + e.token.text +
                          "'; a channel has Count and the methods Send, Take, TryTake, and Close");

      requireComplete(base);
      analysis.collectionMembers[&e] = "ChannelCount";
      analysis.expressionTypes[&e] = Type::Long;
      return Type::Long;
    }

    if (taskValue(type)) {
      if (e.token.text != Tok::Done)
        fail(e.token, "task has no member '" + e.token.text + "'; a task has Done and the methods Stop and Join");

      requireComplete(base);
      analysis.collectionMembers[&e] = TokenText(Tok::Done).str();
      analysis.expressionTypes[&e] = Type::Bool;
      return Type::Bool;
    }

    if (arrayValue(type)) {
      if (e.token.text != Tok::Len) fail(e.token, typeName(type) + " has no member '" + e.token.text + "'; an array has Len");

      requireComplete(base);
      analysis.collectionMembers[&e] = "Len";
      analysis.expressionTypes[&e] = Type::Long;
      return Type::Long;
    }

    if (!collectionValue(type)) return Type::Void;

    const std::string &member = e.token.text;

    if (gridValue(type) && member != "Len")
      fail(e.token, typeName(type) + " has no member '" + member + "'; a grid has Len, the number of stored cells");

    Type result = Type::Void;

    if (member == "Len") result = Type::Long;
    else if (type.base == Type::Queue && member == "Front") result = *type.element;
    else if (type.base == Type::Stack && member == "Top") result = *type.element;
    else if (type.base == Type::Pair && member == "Last") result = *type.element;
    else if (type.base == Type::Pair && member == "LastKey") result = *type.key;

    if (result == Type::Void)
      fail(e.token, typeName(type) + " has no member '" + member + "'; " +
                        (type.base == Type::Queue   ? "a queue has Front and Len"
                         : type.base == Type::Stack ? "a stack has Top and Len"
                                                    : "a pair has Last, LastKey, Len, and p[key]"));

    requireComplete(base);
    analysis.collectionMembers[&e] = member;
    analysis.expressionTypes[&e] = result;
    return result;
  }
  // Checks a sequence or pair literal's entries against its type.
  void checkLiteral(const Expr &e, const Type &type) {
    if (gridValue(type))
      fail(e.token, typeName(type) + " starts empty and has no literal; write cells as g[x][y] = v");

    if (fixedArray(type) && e.args.size() != type.extent)
      fail(e.token, "a literal of type " + typeName(type) + " needs exactly " + std::to_string(type.extent) +
                        " element" + (type.extent == 1 ? "" : "s") + ", got " + std::to_string(e.args.size()));

    for (const auto &entry : e.args) {
      const bool keyed = entry->kind == ExprKind::Entry || entry->kind == ExprKind::FieldInitializer;

      if (type.base != Type::Pair) {
        if (keyed)
          fail(entry->token, "a literal of type " + typeName(type) + " lists values, not key : value entries");

        expression(*entry, *type.element);
        continue;
      }

      if (!keyed) fail(entry->token, "a literal of type " + typeName(type) + " lists key : value entries");

      if (entry->kind == ExprKind::Entry) {
        expression(*entry->args[0], *type.key);
        expression(*entry->args[1], *type.element);
        continue;
      }

      // A bare name is the key itself in a name-keyed pair, and a variable
      // holding the key otherwise.
      if (*type.key != Type::Name) expression(*entry->args[1], *type.key);

      expression(*entry->args[0], *type.element);
    }
  }
  // The type of a literal with no expected type: values make a dynamic
  // array of their common type, and key : value entries a pair of the
  // keys' and values' common types; bare-name keys are names.
  Type inferLiteral(const Expr &e) {
    if (e.args.empty())
      fail(e.token, "cannot infer the type of an empty literal {}; declare its type, as in int [] values = {}");

    std::vector<Type> keys, values;
    std::vector<const Expr *> keyAt, valueAt;
    bool keyed = false, plain = false;
    Trial trial(*this);

    for (const auto &entry : e.args) {
      if (entry->kind == ExprKind::Entry) {
        keyed = true;
        keys.push_back(expression(*entry->args[0]));
        keyAt.push_back(entry->args[0].get());
        values.push_back(expression(*entry->args[1]));
        valueAt.push_back(entry->args[1].get());
      } else if (entry->kind == ExprKind::FieldInitializer) {
        keyed = true;
        keys.push_back(Type::Name);
        keyAt.push_back(entry.get());
        values.push_back(expression(*entry->args[0]));
        valueAt.push_back(entry->args[0].get());
      } else {
        plain = true;
        values.push_back(expression(*entry));
        valueAt.push_back(entry.get());
      }
    }

    trial.end();

    if (keyed && plain) fail(e.token, "a literal cannot mix values and key : value entries");

    auto unify = [&](const std::vector<Type> &types, const std::vector<const Expr *> &at, const std::string &what) {
      // A collection holds aliases, whichever kind of reference filled it.
      auto stored = [](Type t) {
        if (t.role != Type::Raw) t.role = Type::Alias;

        return t;
      };
      Type common = stored(types.front());

      for (size_t i = 1; i < types.size(); ++i) {
        const auto next = stored(types[i]);

        if (next == common) continue;

        if (numeric(common) && numeric(next)) {
          const auto widened = commonNumeric(common, next);

          if (widened == Type::Void)
            fail(at[i]->token, "the " + what + " of this literal mix signed and unsigned types (" +
                                   typeName(common) + " and " + typeName(next) + "); declare its type");

          common = widened;
          continue;
        }

        fail(at[i]->token, "the " + what + " of this literal have incompatible types, " + typeName(common) +
                               " and " + typeName(next) + "; declare its type");
      }

      return common;
    };
    const auto type = keyed ? Type::collection(Type::Pair, unify(values, valueAt, "values"),
                                               unify(keys, keyAt, "keys"))
                            : Type::array(unify(values, valueAt, "elements"), 0);
    symbols.validateType(type, e.token);
    return type;
  }
  // A mutation of a dynamic array, queue, stack, or pair. a += x appends,
  // q += x adds at a queue's back or a stack's top, p += key : value adds
  // or replaces an entry, and ++ adds a default element (a pair's next
  // integer key). -- removes the last element, the queue's front, the
  // stack's top, or the pair's last added entry; a -= [i] and p -= [key]
  // remove one element. Gives the type of the parenthesized form's result:
  // the inserted index for += and ++, the removed element otherwise.
  Type collectionMutation(const Expr &target, const Type &type, const TokenText &op, const Expr *operand,
                          const Token &token) {
    if (fixedArray(type))
      fail(token, typeName(type) + " has a fixed length; '" + op + "' needs a dynamic array (" +
                      typeName(*type.element) + " [])");

    const auto &element = *type.element;

    if (removesCurrent(target, type, op, operand, token)) return element;

    if (gridValue(type)) {
      if (op != Tok::MinusAssign || operand->kind != ExprKind::Removal)
        fail(token, "'" + op + "' does not apply to " + typeName(type) +
                        "; write cells as g[x][y] = v and remove them as g -= [x][y]");

      if (operand->args.size() != type.extent)
        fail(operand->token, typeName(type) + " removes a cell by its " + std::to_string(type.extent) +
                                 " coordinate" + (type.extent == 1 ? "" : "s") + "; got " +
                                 std::to_string(operand->args.size()));

      std::vector<const Expr *> coordinates;

      for (const auto &coordinate : operand->args) coordinates.push_back(coordinate.get());

      gridCoordinates(coordinates);
      return element;
    }

    if (op == Tok::MinusAssign && operand->kind == ExprKind::Removal && operand->args.size() != 1)
      fail(operand->token, "-= [i][j] removes a cell from a grid; remove from a nested array as a[i] -= [j]");

    const bool pair = type.base == Type::Pair;

    if (op == Tok::PlusAssign) {
      if (operand->kind == ExprKind::Entry && !pair)
        fail(operand->token, "key : value entries belong in a pair, not in " + typeName(type));

      if (operand->kind == ExprKind::Move) {
        if (pair) fail(operand->token, "add to a pair as p += key : value");

        return moveAppend(target, *operand, element);
      }

      if (!pair && operand->kind == ExprKind::Name && movesOnly(element) && findLocal(operand->token)) {
        movable = operand;
        const auto copied = expression(*operand);
        movable = nullptr;

        if (copied == element)
          fail(operand->token, "cannot copy " + typeName(element) + " '" + operand->token.text + "' into " +
                                   storageText(target) + ": it is move-only; move it with " + storageText(target) +
                                   " += ::" + operand->token.text);
      }

      if (pair) {
        if (operand->kind != ExprKind::Entry) fail(operand->token, "add to a pair as p += key : value");

        expression(*operand->args[0], *type.key);
        expression(*operand->args[1], element);
      } else
        expression(*operand, element);

      return Type::Long;
    }

    if (op == Tok::PlusPlus) {
      if (pair && !integral(*type.key))
        fail(token, "p++ adds the next integer key, but " + typeName(type) + " is keyed by " +
                        typeName(*type.key) + "; add entries as p += key : value");

      return Type::Long;
    }

    if (op == Tok::MinusMinus) return element;

    if (op == Tok::MinusAssign) {
      if (operand->kind != ExprKind::Removal)
        fail(operand->token, pair ? std::string("remove from a pair as p -= [key]")
                                  : "remove from " + typeName(type) + " with " +
                                        (type.base == Type::Array ? "a -= [i] or a--" : "--"));

      if (!pair && type.base != Type::Array)
        fail(operand->token, typeName(type) + " removes only at its end with --; -= [i] needs an array or a pair");

      if (pair) expression(*operand->args[0], *type.key);
      else {
        if (const auto index = expression(*operand->args[0]); !integral(index) && !enumValue(index))
          fail(operand->args[0]->token, "an array index must be an integer, not " + typeName(index));

        expression(*operand->args[0], Type::Long);
      }

      return element;
    }

    fail(token, "'" + op + "' is not supported on " + typeName(type) +
                    "; collections support +=, ++, --, -= [i], and Clear()");
  }
  // A name for the storage a chain of names and fields reaches, the same
  // for every spelling of it; empty for any other expression.
  std::string placeKey(const Expr &e) const {
    if (e.kind == ExprKind::Call && e.receiver) {
      const auto prefix = placeKey(*e.receiver);
      return prefix.empty() ? "" : prefix + ".GetChildren()";
    }

    if (e.kind == ExprKind::Member) {
      const auto &base = *e.args[0];

      if (base.kind == ExprKind::Name && base.token.text == Tok::This) return "0:" + e.token.text; // Fields bind in scope 0.

      const auto prefix = placeKey(base);
      return prefix.empty() ? "" : prefix + "." + e.token.text;
    }

    if (e.kind != ExprKind::Name) return "";

    for (size_t i = scopes.size(); i-- > 0;)
      if (scopes[i].count(e.token.text)) return std::to_string(i) + ":" + e.token.text;

    return "static:" + e.token.text;
  }
  // A for-each body changes the length of its collection only by removing
  // the current element, as `c -= x`. Whether op on target does that; any
  // other length change of a collection being iterated is rejected.
  bool removesCurrent(const Expr &target, const Type &type, const TokenText &op, const Expr *operand,
                      const Token &token) {
    const auto place = placeKey(target);
    const auto active = std::count_if(iterations.begin(), iterations.end(),
                                      [&](const Iteration &i) { return i.place == place; });

    if (!active || place.empty()) return false;

    const auto *current = op == Tok::MinusAssign && operand->kind == ExprKind::Name ? findLocal(operand->token) : nullptr;

    if (!current || !current->iterating || iterations[current->iterating - 1].place != place)
      fail(token, "'" + op + "' changes '" + target.token.text +
                      "' while a for loop iterates it; the body can only remove the current element, as " +
                      target.token.text + " -= x");

    if (active > 1)
      fail(token, "cannot remove from '" + target.token.text +
                      "' while more than one for loop iterates it: the other loop would lose its place");

    if (type.base == Type::Queue || type.base == Type::Stack)
      fail(token, typeName(type) + " removes only at its end; drain it with while " + target.token.text +
                      ".Len > 0 and -- instead of removing inside a for loop");

    return true;
  }
  // Declares a for-each's variables. Each names the current element's
  // storage rather than a copy of it.
  void bindIteration(const Stmt &s) {
    const auto &collection = *s.expr;
    const auto place = placeKey(collection);

    if (place.empty() || !storage(collection))
      fail(collection.token, "a for loop iterates a named collection or field; store this value in a local first");

    requireComplete(collection);
    const auto source = location(collection);
    const auto type = source.type;

    if (!arrayValue(type) && !collectionValue(type))
      fail(collection.token, "cannot iterate over " + typeName(type) +
                                 "; a for loop takes an array, queue, stack, pair, grid, or enum");

    if (!s.key.empty() && type.base != Type::Pair)
      fail(collection.token, "for k, v : c needs a pair or a grid; " + typeName(type) + " has no keys");

    const Expr *root = &collection;

    while (root->kind == ExprKind::Member) root = root->args[0].get();

    iterations.push_back({place, root->token.text});
    Local value{*type.element, source.constant};
    value.borrowed = true;
    value.growable = !fixedArray(type) || growableElement(collection);
    value.iterating = static_cast<std::uint32_t>(iterations.size()); // The entry just pushed.
    auto name = s.token;
    name.text = s.name;
    bind(name, value);

    if (s.key.empty()) return;

    value.type = *type.key;
    value.constant = true;
    name.text = s.key;
    bind(name, value);
  }
  // Checks a range's endpoints and gives their integer type: expected if
  // there is one, else their common type. A literal endpoint takes the type
  // of the other endpoint.
  Type rangeEndpoints(const Expr &e, Type expected) {
    const auto &first = *e.args[0], &second = *e.args[1];
    auto literal = [](const Expr &x) {
      return x.kind == ExprKind::Int || (x.kind == ExprKind::Unary && x.token.text == Tok::Minus && x.args[0]->kind == ExprKind::Int);
    };
    auto integer = [](const Expr &x, const Type &type) {
      if (!integral(type)) fail(x.token, "a range needs integer endpoints, not " + typeName(type));

      return type;
    };

    if (expected != Type::Void) {
      expression(first, expected);
      expression(second, expected);
      return expected;
    }

    if (literal(first) != literal(second)) {
      const auto &typed = literal(first) ? second : first;
      const auto type = integer(typed, expression(typed));
      expression(literal(first) ? first : second, type);
      return type;
    }

    const auto a = integer(first, expression(first)), b = integer(second, expression(second));
    const auto type = common(a, b, e.token);
    convert(first, a, type);
    convert(second, b, type);
    return type;
  }
  // A grid's coordinates are ints, from int.Min to int.Max.
  void gridCoordinates(const std::vector<const Expr *> &coordinates) {
    for (const auto *coordinate : coordinates) {
      if (const auto type = expression(*coordinate); !integral(type) && !enumValue(type))
        fail(coordinate->token, "a grid coordinate must be an integer, not " + typeName(type));

      expression(*coordinate, Type::Int);
    }
  }
  [[noreturn]] void constantTarget(const Expr &target, const Token &token) const {
    const Expr *root = &target;

    // Stop at a static field, so `G.P[0]` names G.P rather than G.
    while ((root->kind == ExprKind::Member || root->kind == ExprKind::Index) && !root->args.empty()) {
      if (const auto field = analysis.staticFields.find(root); field != analysis.staticFields.end())
        fail(token, "cannot modify constant '" + field->second + "'");

      root = root->args[0].get();
    }

    if (root->kind == ExprKind::Name)
      for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
        if (const auto found = scope->find(root->token.text); found != scope->end()) {
          if (found->second.taskCopy)
            fail(token, "this task has its own copy of '" + root->token.text +
                            "', taken when it started, so writing it would not change the caller's; "
                            "copy it into a local of the task to change it, or share it through a static field");
          break;
        }

    fail(token, "cannot modify constant '" + root->token.text + "'");
  }
  // Existing storage: an addressable expression that is not a property.
  bool storage(const Expr &e) {
    if (threadProperty(e)) return false;
    if (childrenCall(e)) return true;
    if (enumProperty(e) != Type::Void) return false;

    std::string owner;
    // q.Front gives a copy of an element, so q.Front.X reads through that.
    return e.addressable() && !propertyOf(e, owner) && !(e.kind == ExprKind::Index && pairIndex(e)) &&
           !(e.kind == ExprKind::Member && collectionMember(e) != Type::Void);
  }
  // Whether a local-rooted receiver can be read as storage.
  bool localReceiver(const Expr &e) {
    const Expr *root = &e;

    while (root->kind == ExprKind::Member || root->kind == ExprKind::Index || (root->kind == ExprKind::Call && root->receiver))
      root = root->kind == ExprKind::Call ? root->receiver.get() : root->args[0].get();

    return root->kind == ExprKind::Name && findLocal(root->token);
  }
  // x.GetChildren() names x's child storage, so reading it copies nothing.
  // A method the container declares with that name keeps priority.
  bool childrenCall(const Expr &e) {
    if (e.kind != ExprKind::Call || !e.receiver || !e.args.empty() || memberName(e.token.text) != "GetChildren" ||
        !localReceiver(*e.receiver) || !storage(*e.receiver))
      return false;

    auto type = location(*e.receiver).type;

    if (elementValue(type)) return true;
    if (type.depth) type = type.pointee();
    if (!recordValue(type)) return false;

    MemberPath path;
    return symbols.findMethod(type.record, "GetChildren", path) == symbols.end();
  }
  // p[key] on a stored pair, which reads a copy rather than naming storage.
  bool pairIndex(const Expr &e) {
    indexedBases.insert(e.args[0].get());
    const auto &base = *e.args[0];

    if (!storage(base)) return false;
    if (std::vector<const Expr *> coordinates; gridAccess(e, coordinates)) return false;

    return pairValue(location(base).type);
  }
  // grid[x][y]: the stored grid it indexes, with one coordinate per index,
  // outermost first; null when e does not index into a grid.
  const Expr *gridAccess(const Expr &e, std::vector<const Expr *> &coordinates) {
    std::vector<const Expr *> found;
    const Expr *root = &e;

    while (root->kind == ExprKind::Index) {
      found.insert(found.begin(), root->args[1].get());
      root = root->args[0].get();
    }

    if (!storage(*root) || !gridValue(location(*root).type)) return nullptr;

    coordinates = std::move(found);
    return root;
  }
  // Storage inside a dynamic array or a pair, which moves when the
  // collection grows, so it cannot be borrowed by reference or address.
  bool growableElement(const Expr &e) const {
    const Expr *part = &e;

    for (; part->kind == ExprKind::Member || part->kind == ExprKind::Index; part = part->args[0].get())
      if (part->kind == ExprKind::Index) {
        const auto &holder = analysis.expressionTypes.at(part->args[0].get());

        if (dynamicArray(holder) || collectionValue(holder)) return true;
      }

    if (part->kind != ExprKind::Name) return false;

    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
      if (auto local = scope->find(part->token.text); local != scope->end()) return local->second.growable;

    return false;
  }
  [[noreturn]] void notStorage(const Expr &e) const {
    fail(e.token, "'" + e.token.text + "' is a property, not storage; it cannot be passed by reference, "
                  "have its address taken, or be reinitialized");
  }
  // A property's receiver: a constant receiver cannot run accessors, which
  // may modify it, and a setter cannot run on a temporary.
  void propertyReceiver(const Expr &e, const std::string &verb) {
    if (e.kind != ExprKind::Member) return;

    const auto &base = *e.args[0];

    if (!storage(base)) {
      const auto type = expression(base);

      if (verb == "set" && !type.depth)
        fail(e.token, "cannot set property '" + e.token.text + "' of a temporary");

      return;
    }

    requireComplete(base);
    const auto local = location(base);

    if (!local.type.depth && local.constant)
      fail(e.token, "cannot " + verb + " property '" + e.token.text +
                        "' of a constant; its accessors may modify it");
  }
  struct PendingProperty : std::runtime_error {
    const std::string &key; // Owned by the symbol table.
    explicit PendingProperty(const std::string &target) : std::runtime_error("property type pending"), key(target) {}
  };
  Symbols::const_iterator accessor(const Expr &e, const std::string &owner, const std::string &kind,
                                   std::vector<size_t> &path) {
    MemberPath member;

    if (e.kind == ExprKind::Index && kind != "get")
      fail(e.token, "'" + owner + "' can only be read with []; x[key] = value is not supported yet");

    const auto found =
        symbols.findMethod(owner, e.kind == ExprKind::Index ? indexer(e, owner) : kind + "-" + e.token.text, member);

    if (found == symbols.end())
      fail(e.token, "property '" + e.token.text + "' of '" + owner + "' has no " +
                        (kind == "get" ? "getter; it can only be assigned" : "setter; it is read-only"));

    requireAccess(found, e.token);

    if (found->second.inferred) throw PendingProperty(found->first);

    path = member.indices;
    return found;
  }
  // `p.Age` calls the getter.
  Type propertyRead(const Expr &e, const std::string &owner) {
    propertyReceiver(e, "read");
    auto &access = analysis.properties[&e];
    access.owner = owner;
    const auto getter = accessor(e, owner, "get", access.getterPath);
    access.getter = getter->first;

    if (e.kind == ExprKind::Index) expression(*e.args[1], getter->second.parameters.back().type);

    analysis.expressionTypes[&e] = getter->second.result;
    return getter->second.result;
  }
  // `p.Age = v` calls the setter; `p.Age += v` and `p.Age++` call the getter
  // and then the setter on a receiver evaluated once.
  Type propertyWrite(const Expr &e, const std::string &owner, bool read) {
    propertyReceiver(e, "set");
    auto &access = analysis.properties[&e];
    access.owner = owner;
    const auto setter = accessor(e, owner, "set", access.setterPath);
    access.setter = setter->first;

    if (read) access.getter = accessor(e, owner, "get", access.getterPath)->first;

    const auto type = setter->second.parameters.back().type;
    analysis.expressionTypes[&e] = type;
    return type;
  }
  Local childrenLocation(const Expr &e) {
    auto type = location(*e.receiver).type;
    MemberPath path;

    if (!elementValue(type)) {
      if (type.depth) type = type.pointee();

      if (!symbols.findField(type.record, "$children", path))
        fail(e.token, "'" + type.record + "' has no markup children; give it a this{ } block or nest elements in its tag");
    }

    analysis.markupChildren[&e] = path.indices;
    analysis.expressionTypes[&e] = markupType();
    return {markupType(), true};
  }
  Local staticLocation(const Expr &e, const std::string &qualified) {
    Local local{Type::Void, false};
    const auto &info = symbols.statics.at(qualified);

    // Statics initialize in declaration order, after every imported static.
    if (!initializing.empty() && &e != initializationTarget && !info.imported &&
        info.order >= symbols.statics.at(initializing).order)
      fail(e.token, qualified == initializing
                        ? "static field '" + qualified + "' cannot read itself in its initializer"
                        : "static field '" + qualified + "' is initialized after '" + initializing +
                              "'; static fields initialize in declaration order");

    const auto dot = qualified.rfind('.');
    requireAccess(info.protectedAccess, qualified.substr(0, dot), qualified.substr(dot + 1), e.token);
    analysis.staticFields[&e] = qualified;
    local = {info.scope.empty() ? info.type : info.scopedType, info.constant && &e != initializationTarget};

    if (!info.scope.empty()) analysis.scopedPlaces[&e] = {&info.scope, info.scopedType};

    return local;
  }
  bool indexLocation(const Expr &e, bool read, Local &local) {
    indexedBases.insert(e.args[0].get());

    // grid[x][y] names a cell: reading an unwritten one gives the element
    // default, and writing one stores it.
    if (std::vector<const Expr *> coordinates; const auto *grid = gridAccess(e, coordinates)) {
      local = location(*grid, read);
      requireComplete(*grid);
      const auto gridType = local.type;

      if (coordinates.size() != gridType.extent)
        fail(e.token, typeName(gridType) + " takes " + std::to_string(gridType.extent) + " coordinate" +
                          (gridType.extent == 1 ? "" : "s") + ", as g" +
                          (gridType.extent == 1 ? "[x]" : gridType.extent == 2 ? "[x][y]" : "[x][y][z]") +
                          "; got " + std::to_string(coordinates.size()));

      gridCoordinates(coordinates);

      // The partial indexes in between stand for the grid itself.
      for (const Expr *part = e.args[0].get(); part->kind == ExprKind::Index; part = part->args[0].get())
        analysis.expressionTypes[part] = gridType;

      local.type = *gridType.element;
      analysis.expressionTypes[&e] = local.type;
      return true;
    }

    // a[i] names an element; an index outside the array traps. p[key]
    // names the value stored for key, which must be present.
    const auto &base = *e.args[0];

    if (!storage(base)) fail(e.token, "index a stored array");

    local = location(base, read);
    requireComplete(base);

    if (analysis.markupLookups.count(&base)) {
      expression(*e.args[1], Type::Long);
      analysis.markupIndexed.insert(&e);
      analysis.expressionTypes[&e] = local.type;
      return true;
    }

    if (markupValue(local.type)) {
      expression(*e.args[1], Type::Long);
      local.type = elementType();
      analysis.markupIndexed.insert(&e);
      analysis.expressionTypes[&e] = local.type;
      return true;
    }

    if (!local.type.depth && local.type.base == Type::Pair) {
      expression(*e.args[1], *local.type.key);
      local.type = *local.type.element;
      analysis.expressionTypes[&e] = local.type;
      return true;
    }

    const auto shape = nativeMath(local.type);

    if (!arrayValue(local.type) && !shape) {
      // A container with [] declarations, none of which takes this key.
      if (recordValue(local.type)) {
        const auto prefix = indexerKey(local.type.record, "");
        std::string taken;

        for (auto it = symbols.lower_bound(prefix); it != symbols.end() && it->first.rfind(prefix, 0) == 0; ++it)
          taken += (taken.empty() ? "" : ", ") + it->first.substr(prefix.size());

        if (!taken.empty())
          fail(e.args[1]->token, "'" + local.type.record + "' has no [] taking " + typeName(expression(*e.args[1])) +
                                     "; its [] declarations take " + taken);
      }

      fail(e.token, "only arrays and pairs can be indexed; " + typeName(local.type) + " cannot");
    }

    if (const auto index = expression(*e.args[1]); !integral(index) && !enumValue(index))
      fail(e.args[1]->token, "an array index must be an integer, not " + typeName(index));

    expression(*e.args[1], Type::Long);
    local.type = shape ? shape.element() : *local.type.element;
    return false;
  }
  bool memberLocation(const Expr &e, bool read, Local &local) {
    if (std::string name; enumOf(e, &name))
      fail(e.token, "enum member '" + name + "." + e.token.text + "' is a constant");
    if (enumProperty(e) != Type::Void)
      fail(e.token, "'" + e.token.text + "' of an enum value is read-only");

    const auto &base = *e.args[0];

    if (std::string owner; propertyOf(e, owner)) notStorage(e);

    rejectUnknownStatic(e);

    if (storage(base)) local = location(base);
    else {
      local.type = expression(base);

      if (recordValue(local.type)) fail(e.token, "field access requires addressable container storage");
    }

    if (local.type.depth) {
      local.type = local.type.pointee();
      local.constant = false; // A constant pointer can point to mutable storage.
    }

    if (collectionValue(local.type) || arrayValue(local.type))
      fail(e.token, "'" + e.token.text + "' is a read-only member of " + typeName(local.type));

    if (!recordValue(local.type)) fail(e.token, "field access requires a container or a pointer to a container");

    MemberPath path;

    if (!symbols.findField(local.type.record, e.token.text, path)) {
      if (const auto child = componentLookup(e, local.type.record); !child.empty()) {
        Type found = Type::Record;
        found.record = child;
        found = found.pointerTo();
        found.role = Type::Owner;
        local.type = found;
        local.constant = true;
        analysis.expressionTypes[&e] = found;
        return true;
      }

      fail(e.token, "unknown container field '" + e.token.text + "'" +
                        didYouMean(e.token.text, fieldNames(local.type.record)));
    }

    requireAccess(path.field->protectedAccess, path.declaring, e.token.text, e.token);

    if (read && path.field->memberLambda) notFuncValue(e.token);

    analysis.fieldIndices[&e] = path.indices;
    local.type = path.field->scope.empty() ? path.field->type : path.field->scopedType;

    if (!path.field->scope.empty()) analysis.scopedPlaces[&e] = {&path.field->scope, local.type};

    return false;
  }
  // An addressable expression denotes existing storage. Dot inherits the
  // mutability of its base; dereferencing borrows the pointed-to storage.
  Local location(const Expr &e, bool read = true) {
    if (threadProperty(e)) fail(e.token, "thread inspection properties are read-only");
    Local local{Type::Void, false};

    if (childrenCall(e)) return childrenLocation(e);

    if (const auto qualified = staticPath(e); !qualified.empty()) {
      local = staticLocation(e, qualified);
    } else if (e.kind == ExprKind::Name) {
      if (std::string owner; !findLocal(e.token) && propertyOf(e, owner)) notStorage(e);

      local = lookup(e.token);

      if (local.scope) analysis.scopedPlaces[&e] = {local.scope, local.type};
      if (read && local.memberLambda) notFuncValue(e.token);

      if (read && local.callOnly && scopedLambda != &e)
        fail(e.token, "'" + e.token.text + "' holds a lambda that uses this frame's storage; it can only be called here");

      if (local.receiver) analysis.receiverStorage.insert(&e);
      if (read) requireInitialized(e.token);
    } else if (e.kind == ExprKind::Index) {
      if (indexLocation(e, read, local)) return local;
    } else if (e.kind == ExprKind::Unary && e.token.text == Tok::Star) {
      auto ptr = expression(*e.args[0]);

      if (!ptr.depth || ptr == Type::Pointer) fail(e.token, "dereference requires a typed pointer");

      local.type = ptr.pointee();
    } else if (e.kind == ExprKind::Member) {
      if (memberLocation(e, read, local)) return local;
    } else fail(e.token, "operand must be a mutable variable, field, or dereference");

    analysis.expressionTypes[&e] = local.type;

    if (local.type.role != Type::Raw)
      for (auto check = checks.rbegin(); check != checks.rend(); ++check)
        if (check->frame == frames.size() && check->place == placeKey(e)) {
          analysis.checkedUses[&e] = check->statement;
          break;
        }

    return local;
  }
  // Bases of index expressions: an indexed `x.Label[i]` may name a repeated child.
  std::set<const Expr *> indexedBases;
  // x.Label names x's child of container type Label: the type's qualified
  // name, or empty when e is not a component of a container with children.
  std::string componentLookup(const Expr &e, const std::string &record) {
    MemberPath holder;

    if (!symbols.findField(record, "$children", holder)) return "";

    const auto child = resolveRecord(e.token.text, e.token);

    if (child.empty()) return "";

    const auto &owner = symbols.records.at(record);

    if (owner.markupClosed) {
      const auto found = owner.markupChildren.find(child);
      const int count = found == owner.markupChildren.end() ? 0 : found->second;

      if (!count) fail(e.token, "'" + record + "' has no component '" + e.token.text + "'");

      if (count > 1 && !indexedBases.count(&e))
        fail(e.token, "component '" + e.token.text + "' has duplicates in '" + record + "'; choose one with " +
                          e.token.text + "[index]");
    }

    analysis.markupLookups[&e] = {child, holder.indices};
    return child;
  }
  bool heapStorage(const Expr &e) const {
    if (analysis.receiverStorage.count(&e)) return true;
    if (analysis.expressionTypes.at(&e).role != Type::Raw) return true;
    if (analysis.staticFields.count(&e)) return false; // What is left of it is a container name, not storage.

    if (e.kind == ExprKind::Member || e.kind == ExprKind::Index || (e.kind == ExprKind::Unary && e.token.text == Tok::Star))
      return heapStorage(*e.args[0]);

    return false;
  }
  [[noreturn]] void notFuncValue(const Token &token) const {
    fail(token, "'" + token.text + "' is a lambda field that runs against its object; call it, as in x." +
                    token.text + "(), instead of reading it");
  }
  // A signature as parameters for arguments().
  static Signature shapeOf(const Type &func, const Token &token) {
    Signature shape;
    shape.result = func.signature->result;

    for (const auto &parameter : func.signature->parameters) {
      Parameter p;
      p.name = token;
      p.type = parameter.type;
      p.reference = parameter.reference;
      shape.parameters.push_back(p);
    }

    return shape;
  }
  Type indirectCall(const Expr &e, const Type &type, FunctionAnalysis::IndirectCall call) {
    const auto shape = shapeOf(type, e.token);

    if (shape.parameters.size() != e.args.size())
      fail(e.token, "wrong argument count for a call through " + typeName(type));

    arguments(e, shape, 0);
    call.type = type;
    analysis.indirectCalls[&e] = std::move(call);
    return shape.result;
  }
  // Binds every field an instance method can name directly.
  // The receiver's fields, bound in the scope just opened for them. They are
  // the same for every method of a container, so with a shared context the
  // first method builds the scope and the others take it as it is. A build
  // that fails stores nothing, so each method still reports the error.
  void bindVisibleFields() {
    if (!shared || scopes.back().size() != 0) return bindFields();

    {
      std::lock_guard<std::mutex> guard(shared->lock);

      if (const auto found = shared->fields.find(container); found != shared->fields.end()) {
        scopes.back() = found->second;
        return;
      }
    }

    bindFields();
    std::lock_guard<std::mutex> guard(shared->lock);
    shared->fields.emplace(container, scopes.back());
  }
  void bindFields() {
    for (const auto &path : symbols.visibleFields(container)) {
      Local field{path.field->scope.empty() ? path.field->type : path.field->scopedType, false, true, true};
      field.memberLambda = path.field->memberLambda;
      if (!path.field->scope.empty()) field.scope = &path.field->scope;
      bind(path.field->name, field);
    }
  }
  // A global or static function named where a value is expected, or Void.
  Type functionValue(const Expr &e) {
    std::string path;
    const Expr *root = dottedRoot(e, path);

    if (root->kind != ExprKind::Name || findLocal(root->token) || !staticPath(e).empty()) return Type::Void;

    path = root->token.text + path;
    const auto found = resolve(path, e.token);

    if (found == symbols.end() || found->second.method) return Type::Void;

    const auto &signature = found->second;

    if (!signature.nativeSymbol.empty())
      fail(e.token, "native function '" + path + "' cannot be a func value; pass &" + path + " as a callback");

    if (roleInputs && signature.result.depth == 1) roleInputs->insert(&signature);
    if (signature.result.role != Type::Raw)
      fail(e.token, "a function that returns ownership cannot be a func value");

    requireAccess(found, e.token);
    auto shape = std::make_shared<FuncSignature>();
    shape->result = signature.result;

    for (const auto &parameter : signature.parameters) shape->parameters.push_back({parameter.type, parameter.reference});

    Type type(Type::Func);
    type.signature = shape;
    analysis.functionValues[&e] = found->first;
    return type;
  }
  Type lambdaExpression(const Expr &e) {
    const auto &f = *e.lambda;
    Frame frame{std::move(scopes), std::move(loops), std::move(iterations), result,
                ownerDestination, incompleteAllowed, movable, scopedLambda, {}};
    const bool bound = &e == memberLambdaSite;
    frames.push_back(std::move(frame));
    frames.back().info.task = &e == std::exchange(pendingTask, nullptr);

    if (frames.back().info.task) frames.back().info.moved = std::exchange(pendingMoves, {});
    scopes.clear();
    loops.clear();
    iterations.clear();
    result = f.result;
    ownerDestination = incompleteAllowed = movable = scopedLambda = nullptr;
    scopes.emplace_back(); // Captures, or the receiver's fields of a member lambda.

    if (bound) {
      frames.back().info.bound = true;
      frames.back().info.usesThis = true;
      frames.back().info.record = container;
      bindVisibleFields();
      scopes.emplace_back();
      Token self = f.name;
      self.text = Tok::This;
      Type record = Type::Record;
      record.record = container;
      bind(self, {record, false, true, true, true});
    }

    scopes.emplace_back();
    symbols.validateType(result, f.name);

    for (const auto &parameter : f.params) {
      symbols.validateType(parameter.type, parameter.name);
      bind(parameter.name, {parameter.type, false, true, false, parameter.reference});
    }

    const bool terminated = sequence(f.body);

    if (!terminated) requireCompleteScopes(0);
    if (!terminated && result != Type::Void) fail(e.token, "not all paths of this lambda return a value");

    auto info = std::move(frames.back().info);
    scopes = std::move(frames.back().scopes);
    loops = std::move(frames.back().loops);
    iterations = std::move(frames.back().iterations);
    result = frames.back().result;
    ownerDestination = frames.back().ownerDestination;
    incompleteAllowed = frames.back().incompleteAllowed;
    movable = frames.back().movable;
    scopedLambda = frames.back().scopedLambda;
    frames.pop_back();

    if (info.borrowed) {
      if (info.task)
        fail(e.token, "a task started with P{ } cannot use this or its fields: the task can outlive the object; "
                      "copy the values it needs into locals first, or share state through static fields");

      if (&e != scopedLambda)
        fail(e.token, "this lambda uses 'this' or a reference parameter, so it cannot outlive the call; "
                      "store it directly in a local and call it there");

      scopedLambdaBorrowed = true;
    }

    analysis.lambdas[&e] = std::move(info);
    return e.castType;
  }
  // The container a reflection path such as this.Example names, or empty.
  std::string reflectedContainer(const Expr &path) {
    if (path.kind != ExprKind::Member) return "";

    const auto &base = *path.args[0];
    auto record = reflectedContainer(base);

    if (record.empty()) {
      if (!storage(base)) return "";

      auto type = location(base).type;

      if (type.depth) type = type.pointee();
      if (!recordValue(type)) return "";

      record = type.record;
    }

    MemberPath field;

    if (symbols.findField(record, path.token.text, field) && !field.field->parentView) return "";

    auto named = [&](const std::string &candidate) {
      return candidate == path.token.text ||
             (candidate.size() > path.token.text.size() &&
              candidate.compare(candidate.size() - path.token.text.size() - 1, std::string::npos,
                                "." + path.token.text) == 0);
    };

    if (named(record)) return record;

    std::function<std::string(const std::string &)> ancestor = [&](const std::string &current) -> std::string {
      for (const auto &parent : symbols.records.at(current).parents) {
        if (named(parent.text)) return parent.text;
        if (auto found = ancestor(parent.text); !found.empty()) return found;
      }

      return "";
    };
    return ancestor(record);
  }
  // this.Example.GetName(), this.Example.Money.GetName(), .GetTags(), and
  // .GetDeclaringName(). Nothing on the path is evaluated.
  bool reflectionCall(const Expr &e, Type expected, Type &type) {
    const auto query = memberName(e.token.text);

    if (query != "GetName" && query != "GetTags" && query != "GetDeclaringName") return false;
    if (!e.receiver || e.receiver->kind != ExprKind::Member) return false;

    const Expr *root = e.receiver.get();

    while (root->kind == ExprKind::Member) root = root->args[0].get();
    if (root->kind != ExprKind::Name || !findLocal(root->token)) return false;

    FunctionAnalysis::Reflection reflection;
    reflection.query = query;
    const auto &path = *e.receiver;
    auto owner = reflectedContainer(*path.args[0]);
    const TypeMember *member = nullptr;
    std::vector<TypeMember> members;

    if (!owner.empty()) {
      members = symbols.members(owner);

      for (size_t i = 0; i < members.size(); ++i)
        if (members[i].name == path.token.text) {
          member = &members[i];
          reflection.member = long(i);
        }
    }

    if (!member) {
      owner = reflectedContainer(path);

      if (owner.empty()) return false;

      // A parent's own GetName method stays callable through its view.
      MemberPath own;

      if (symbols.findMethod(owner, query, own) != symbols.end()) return false;
    }

    if (!e.args.empty()) fail(e.token, query + " takes no arguments");

    reflection.record = owner;

    if (member) requireAccess(member->isProtected, member->declaring, member->name, e.token);

    if (query != "GetTags") {
      if (query == "GetDeclaringName" && !member) fail(e.token, "GetDeclaringName applies to a member, not a container");

      type = expected == Type::Name ? Type(Type::Name) : Type(Type::String);
      analysis.reflections[&e] = std::move(reflection);
      return true;
    }

    if (!member) fail(e.token, "GetTags applies to a field or method, not a container");

    // The expected element type selects the attributes; without one, they
    // must all share an underlying type.
    Type element = dynamicArray(expected) ? *expected.element : Type(Type::Void);

    if (expected != Type::Void && !dynamicArray(expected))
      fail(e.token, "GetTags gives a dynamic array, not " + typeName(expected));

    for (size_t i = 0; i < member->tags.size(); ++i) {
      const auto &tag = member->tags[i];
      Type tagType = Type::Enum;
      tagType.record = tag.type;
      const auto underlying = symbols.enums.at(tag.type).type;

      if (element == Type::Void) element = underlying;
      else if (expected == Type::Void && element != underlying)
        fail(e.token, "the attributes of '" + member->name + "' have different underlying types; "
                      "declare the result, as in " + typeName(underlying) + " [] tags = ...");

      if (element == underlying || element == tagType) reflection.tags.push_back(i);
    }

    if (element == Type::Void) element = Type::UInt8;

    if (!enumValue(element) && !integral(element) && !floating(element) && !managedText(element))
      fail(e.token, "GetTags cannot give " + typeName(element) + " elements");

    reflection.element = element;
    type = Type::array(element, 0);
    analysis.reflections[&e] = std::move(reflection);
    return true;
  }
  // `e..Foo(...)`, `e..?Foo(...)`, and `e..?Foo`. The site's shape comes from
  // the methods its receiver could dispatch to when they agree; otherwise
  // from the arguments. The runtime lookup compares that shape, so a method
  // of the right name but a different signature counts as absent.
  Type duckCall(const Expr &e, Type expected) {
    const auto &base = *e.receiver;
    requireComplete(base);
    Type type;
    bool constant = false;

    if (storage(base)) {
      const auto local = location(base);
      type = local.type;
      constant = !type.depth && local.constant;
    } else
      type = expression(base);

    const bool element = elementValue(type);

    if (type.depth && !element) type = type.pointee();
    if (!element && !recordValue(type)) fail(base.token, "a duck call needs a container receiver, not " + typeName(type));

    FunctionAnalysis::DuckCall call;
    call.record = type;

    if (e.kind == ExprKind::DuckExists) {
      analysis.duckCalls[&e] = std::move(call);
      return Type::Bool;
    }

    if (constant && e.kind == ExprKind::DuckCall) fail(base.token, "cannot call a mutable method on a constant");

    std::vector<const Signature *> candidates;

    for (const auto &[key, signature] : symbols) {
      if (!dispatched(key, signature.method) || signature.protectedAccess || memberName(key) != e.token.text ||
          signature.parameters.size() != e.args.size() + 1)
        continue;

      const auto owner = key.substr(0, key.rfind('.'));

      if (element || owner == type.record || symbols.derivesFrom(owner, type.record) || symbols.derivesFrom(type.record, owner))
        candidates.push_back(&signature);
    }

    Signature shape;

    for (size_t i = 0; i < e.args.size(); ++i) {
      bool agree = !candidates.empty();

      for (const auto *candidate : candidates)
        agree = agree && candidate->parameters[i + 1].type == candidates.front()->parameters[i + 1].type &&
                candidate->parameters[i + 1].reference == candidates.front()->parameters[i + 1].reference;

      Parameter parameter;
      Trial trial(*this);

      // An argument that cannot convert is not a compile error: the call
      // keeps its own shape, and the runtime lookup reports the mismatch.
      if (agree && !candidates.front()->parameters[i + 1].reference) {
        try {
          expression(*e.args[i], candidates.front()->parameters[i + 1].type);
        } catch (const std::runtime_error &) {
          agree = false;
        }

        trial.again();
      }

      if (agree) parameter = candidates.front()->parameters[i + 1];
      else {
        parameter.name = e.args[i]->token;
        parameter.type = expression(*e.args[i]);
        trial.again();

        if (parameter.type == Type::Void) fail(e.args[i]->token, "a duck call argument must produce a value");
      }

      shape.parameters.push_back(parameter);
    }

    arguments(e, shape, 0);
    bool agree = !candidates.empty();

    for (const auto *candidate : candidates) agree = agree && candidate->result == candidates.front()->result;

    if (agree) call.result = candidates.front()->result;
    else if (expected != Type::Void) call.result = expected;
    else if (candidates.empty()) call.result = Type::Void;
    else fail(e.token, "methods named '" + e.token.text + "' disagree on their result; declare the type you expect");

    if (call.result.role != Type::Raw) fail(e.token, "a duck call cannot receive ownership");

    call.parameters = shape.parameters;
    call.signature = signatureText(call.result, call.parameters, 0);
    const auto produced = e.kind == ExprKind::DuckCheck ? Type(Type::Bool) : call.result;
    analysis.duckCalls[&e] = std::move(call);
    return produced;
  }
  Type checkRecordInitializer(const Expr &e, const Type &expected) {
    for (const auto &field : e.args)
      if (field->kind != ExprKind::FieldInitializer)
        fail(field->token, "a '" + expected.record + "' literal names its fields, as in {X: 1}");

    if (!symbols.constructors(expected.record).empty())
      fail(e.token, "'" + expected.record + "' has constructors; construct it with " + expected.record +
                        "(...) instead of a { field: value } initializer");

    std::set<std::string> assigned;

    for (const auto &field : e.args) {
      MemberPath path;

      if (!symbols.findField(expected.record, field->token.text, path))
        fail(field->token, "unknown container field '" + field->token.text + "'" +
                               didYouMean(field->token.text, fieldNames(expected.record)));

      requireAccess(path.field->protectedAccess, path.declaring, field->token.text, field->token);

      if (path.field->parentView)
        fail(field->token, "initialize inherited fields by name, not through parent '" +
                               field->token.text + "'");

      if (!assigned.insert(field->token.text).second) fail(field->token, "duplicate field initializer");

      analysis.fieldIndices[field.get()] = path.indices;
      expression(*field->args.front(), path.field->type);
    }

    return expected;
  }
  Type checkConstruct(const Expr &e) {
    const auto type = e.castType;
    const auto count = e.args.size();

    if (type == Type::DateTime && count == 2) {
      expression(*e.args[0], Type::Date);
      expression(*e.args[1], Type::Time);
      return type;
    }

    const bool valid = type == Type::Char ? count == 1
                     : type == Type::Date ? count == 3
                     : type == Type::Time ? count == 3 || count == 4
                                          : count == 6 || count == 7;

    if (!valid)
      fail(e.token, "wrong argument count for " + typeName(type) + "(" +
                        (type == Type::Char ? "code point"
                         : type == Type::Date ? "year, month, day"
                         : type == Type::Time ? "hour, minute, second[, nanosecond]"
                                              : "date, time) or datetime(year, month, day, "
                                                "hour, minute, second[, nanosecond]") + ")");

    // Fields are integers evaluated left to right, then validated together.
    std::vector<long long> values;
    bool constant = true;

    for (const auto &argument : e.args) {
      expression(*argument, Type::Long);
      auto literal = analysis.integerConstants.find(argument.get());
      constant = constant && literal != analysis.integerConstants.end();

      if (constant) values.push_back(std::stoll(literal->second));
    }

    if (constant) validateCalendar(type, values, e.token);

    return type;
  }
  // (Day)x: the first member whose value equals x. A literal is matched
  // now; any other value is looked up at run time and traps when no member
  // holds it, unless IsValid((Day)x) is asking whether one does.
  bool probingEnumCast = false;
  Type checkEnumCast(const Expr &e) {
    symbols.validateType(e.castType, e.token);

    const auto &info = symbols.enums.at(e.castType.record);
    const auto &operand = *e.args[0];
    const bool probing = probingEnumCast;
    probingEnumCast = false;

    if (!probing)
      if (const auto member = enumLiteralMember(info, operand)) {
        analysis.enumMembers[&e] = *member;
        return e.castType;
      }

    auto source = expression(operand);

    if (source == e.castType) {
      analysis.enumCasts[&e] = e.castType;
      return e.castType;
    }

    source = decay(operand, source);
    const auto &underlying = info.type;
    Type compared = Type::Void;

    if ((integral(underlying) && integral(source)) || (floating(underlying) && numeric(source)))
      compared = commonNumeric(source, underlying);
    else if (managedText(underlying) && managedText(source))
      compared = underlying;
    else
      fail(e.token, "cannot convert " + typeName(source) + " to enum '" + e.castType.record + "', whose values are " +
                        typeName(underlying));

    if (compared == Type::Void)
      fail(e.token, "cannot compare " + typeName(source) + " with the " + typeName(underlying) + " values of '" +
                        e.castType.record + "'; cast it to a type that holds both first");

    analysis.enumCasts[&e] = compared;
    return e.castType;
  }
  // Why a raw pointer cannot reach record: the first field, through nested
  // containers, that holds a counted or tracked value.
  std::string rawBlocker(const std::string &record, const std::string &path = "") const {
    for (const auto &field : symbols.records.at(record).fields) {
      const auto &type = field.type;
      const auto named = "its field '" + path + field.name.text + "'";

      if (type.role == Type::Owner) return named + " owns a heap object";
      if (trackedAlias(type)) return named + " is a " + typeName(type);
      if (funcValue(type)) return named + " holds a func";
      if (managedValue(type)) return named + " holds reference-counted " + typeName(type);
      if (recordValue(type) && symbols.managedRecord(type.record))
        return rawBlocker(type.record, path + field.name.text + ".");
    }

    return "it holds reference-counted values";
  }
  Type checkCast(const Expr &e) {
    if (enumValue(e.castType)) return checkEnumCast(e);

    if (e.castType.depth && e.castType.base == Type::Record && symbols.records.count(e.castType.record) &&
        symbols.managedRecord(e.castType.record))
      fail(e.token, "cannot cast to " + typeName(e.castType) + ": " + rawBlocker(e.castType.record) +
                        ", which an untracked pointer cannot carry safely; reach the container through a "
                        "tracked reference instead, or keep the link as void*");

    auto source = decay(*e.args[0], expression(*e.args[0]));

    if (source.role != Type::Raw) fail(e.token, "cannot cast a tracked heap reference");

    symbols.validateType(e.castType, e.token);

    if ((source.depth && e.castType.depth) ||
        (source.depth && integerWidth(e.castType) == 64) ||
        (integerWidth(source) == 64 && e.castType.depth)) return e.castType;

    if (managedText(source) && managedText(e.castType)) return e.castType;

    if (source == Type::Char && (integral(e.castType) || managedText(e.castType)))
      return e.castType;

    // Numbers to text: decimal integers, shortest round-trip floats.
    if (managedText(e.castType) && source != Type::Bool && !arbitraryNumber(source) &&
        (integral(source) || floating(source))) {
      if (integral(source) && integerWidth(source) > 64)
        fail(e.token, "cannot convert " + typeName(source) + " to text yet; only integers up to 64 bits");

      return e.castType;
    }

    if (calendarValue(e.castType))
      fail(e.token, "use " + typeName(e.castType) + "(...) to construct a validated " +
                        typeName(e.castType));

    if (calendarValue(source))
      fail(e.token, "only char has explicit conversions: to an integer scalar value or "
                    "to string/name");

    if (arbitraryNumber(source) || arbitraryNumber(e.castType)) {
      const auto &target = e.castType;
      auto hostInteger = [](const Type &t) { return integral(t) && integerWidth(t) <= 64; };

      if ((bigInteger(target) && (bigInteger(source) || hostInteger(source))) ||
          (bigInteger(source) && hostInteger(target)) ||
          (decimalValue(target) && (decimalValue(source) || hostInteger(source))))
        return target;

      fail(e.token, "big/ubig convert only to and from each other and integers up to 64 bits; "
                    "tiny/utiny accept tiny/utiny and integers up to 64 bits");
    }

    if ((!numeric(source) && source != Type::Bool) ||
        (!numeric(e.castType) && e.castType != Type::Bool))
      fail(e.token, "casts currently require numeric/bool types or string/name encoding conversions");

    return e.castType;
  }
  Type checkDecimalLiteral(const Expr &e, const Type &expected) {
    const TokenText &op = e.token.text;
    // Exact decimal parsing: 0.1 is one tenth, not the nearest binary float.
    const auto marker = op.find_first_of("eE");
    const auto mantissa = op.substr(0, marker);
    long long exponent = 0;

    if (marker != std::string::npos) {
      try {
        exponent = std::stoll(op.substr(marker + 1));
      } catch (...) {
        fail(e.token, "decimal literal out of range for " + typeName(expected));
      }

      if (exponent < -4000000000LL || exponent > 4000000000LL)
        fail(e.token, "decimal literal out of range for " + typeName(expected));
    }

    const auto point = mantissa.find('.');
    auto digits = mantissa;

    if (point != std::string::npos) {
      digits.erase(point, 1);
      exponent -= (long long)(mantissa.size() - point - 1);
    }

    analysis.decimalConstants[&e] = decimalLiteral(digits, exponent, false, expected, e.token);
    return expected;
  }
  Type checkFloatingLiteral(const Expr &e, const Type &expected) {
    const TokenText &op = e.token.text;
    Type type = expected == Type::Double ? Type::Double : Type::Float;
    double value = 0;

    if (!parseFloatingLiteral(op, type == Type::Float, value))
      fail(e.token, "invalid or out-of-range floating literal");

    analysis.floatingConstants[&e] = floatingConstantText(value);
    return type;
  }
  Type checkIntegerLiteral(const Expr &e, const Type &expected, bool negativeLiteral) {
    const TokenText &op = e.token.text;
    const std::string &digits = negativeLiteral ? e.args[0]->token.text.str() : op.str();
    const auto base = integerLiteralBase(digits);
    const auto magnitude = base == 10 ? digits : digits.substr(2);

    if (magnitude.empty())
      fail(e.token, "integer literal requires digits after its prefix");

    // Validate before conversion so malformed huge literals do not hide
    // invalid digits behind an overflow diagnostic.
    for (char digit : magnitude) {
      const int value = digitValue(digit);

      if (value < 0 || value >= base)
        fail(e.token, "invalid integer literal");
    }

    // Magnitudes are arbitrary precision so wide iN/uN destinations can
    // accept literals beyond uint64. Bounds compare significant bit counts.
    const auto value = Magnitude::parse(magnitude, base);
    const auto bits = int(value.bits());
    // Signed range of a width: up to 2^(w-1)-1, or exactly 2^(w-1) when negated.
    auto fitsSigned = [&](int width) {
      return bits <= width - 1 || (negativeLiteral && bits == width && value.powerOfTwo());
    };
    Type type = negativeLiteral ? (fitsSigned(32) ? Type::Int : fitsSigned(64) ? Type::Long : Type::Void)
              : bits <= 31 ? Type::Int : bits <= 63 ? Type::Long : bits <= 64 ? Type::UInt64
                                                                   : Type::Void;

    if ((expected == Type::UBig || expected == Type::UTiny) && negativeLiteral && bits)
      fail(e.token, "integer literal out of range for " + typeName(expected));

    if (decimalValue(expected)) {
      analysis.decimalConstants[&e] =
          decimalLiteral(value.decimal(), 0, negativeLiteral && bits, expected, e.token);

      if (negativeLiteral) analysis.expressionTypes.emplace(e.args[0].get(), expected);

      return expected;
    }

    if (bigInteger(expected))
      type = expected; // Any magnitude; big literals become constant storage.
    else if (integral(expected) && expected != Type::Int) {
      const bool fits = unsignedInteger(expected) ? (negativeLiteral ? bits == 0 : bits <= integerWidth(expected))
                                                  : fitsSigned(integerWidth(expected));

      if (!fits)
        fail(e.token, "integer literal out of range for " + typeName(expected));

      type = expected;
    }

    if (type == Type::Void)
      fail(e.token, "integer literal out of range; a literal beyond the 64-bit types "
                    "needs a wider iN or uN destination or operand");

    const auto decimal = value.decimal();
    analysis.integerConstants[&e] = (negativeLiteral && bits ? "-" : "") + decimal;

    if (negativeLiteral) {
      analysis.expressionTypes.emplace(e.args[0].get(), type);
      analysis.integerConstants[e.args[0].get()] = decimal;
    }

    return type;
  }
  Type checkGuardedDuckCall(const Expr &e, const Type &expected) {
    // ?e..Foo() skips a missing method, and reads as the result type's default.
    const auto type = duckCall(*e.args[0], expected);
    analysis.expressionTypes.emplace(e.args[0].get(), type);

    if (recordValue(type) && symbols.runtimeDefaults(type.record))
      fail(e.token, "?.. cannot read '" + type.record + "': its default is built at run time; check e..?Foo() first");

    return type;
  }
  Type checkGuardedCall(const Expr &e) {
    // ?p.q.Foo(x) runs only when every link is valid.
    const auto &call = *e.args[0];
    const auto type = expression(call);
    const auto target = analysis.callTargets.find(&call);
    const auto indirect = analysis.indirectCalls.find(&call);

    if (!(target != analysis.callTargets.end() && symbols.at(target->second).method) &&
        !(indirect != analysis.indirectCalls.end() && indirect->second.field))
      fail(e.token, "'?' guards a method called through a reference, such as ?p.Foo(); "
                    "this call has no reference to check");

    if (recordValue(type) && symbols.runtimeDefaults(type.record))
      fail(e.token, "'?' cannot read '" + type.record + "': its default is built at run time; check the reference with if first");

    return type;
  }
  Type checkGuardedRead(const Expr &e) {
    // ?a[i] and ?p[key] read the element, or the element type's default
    // when the index is outside the array or the key is missing.
    const auto type = expression(*e.args[0]);

    if (e.args[0]->kind != ExprKind::Index && !analysis.scopedPlaces.count(e.args[0].get()))
      fail(e.token, "'?' guards an index such as ?a[i], a method call such as ?p.Foo(), a duck call such as ?e..Foo(), or a scoped variable");

    if (e.args[0]->kind != ExprKind::Index) return type;

    if (recordValue(type) && symbols.runtimeDefaults(type.record))
      fail(e.token, "?" + e.args[0]->args[0]->token.text + "[...] cannot read '" + type.record +
                        "': its default is built at run time (constructors or computed defaults); "
                        "check IsValid first");

    return type;
  }
  Type checkMutationResult(const Expr &e) {
    const TokenText &op = e.token.text;
    // (s += x) gives the inserted index; (s--) and (s -= [i]) give the
    // removed element.
    const auto &target = *e.args[0];

    if (!storage(target)) fail(e.token, "'" + op + "' needs a stored collection");

    requireComplete(target);
    const auto local = location(target);

    if (!arrayValue(local.type) && !collectionValue(local.type))
      fail(e.token, "only collection mutations give a result; '" + op + "' on " + typeName(local.type) +
                        " is a statement");

    if (local.constant) constantTarget(target, e.token);

    const auto mutated = collectionMutation(target, local.type, op, e.args.size() > 1 ? e.args[1].get() : nullptr, e.token);

    if (trackedAlias(mutated))
      fail(e.token, "a removed alias is released, not returned; read the element first, then remove it");

    return mutated;
  }
  Type checkAddressOf(const Expr &e) {
    const auto &arg = *e.args[0];
    requireComplete(arg);
    std::string suffix;
    const Expr *root = dottedRoot(arg, suffix);

    if (root->kind == ExprKind::Name) {
      bool local = false;

      for (const auto &scope : scopes) local |= scope.count(root->token.text) != 0;

      auto function = resolve(root->token.text + suffix, arg.token);

      if (!local && function != symbols.end()) {
        const auto &sig = function->second;

        if (sig.method) fail(arg.token, "instance method requires a receiver");

        requireAccess(function, arg.token);

        if (sig.result.role != Type::Raw || (sig.result != Type::Void && !nativeScalar(sig.result)))
          fail(arg.token, "unsupported callback return ABI");

        for (const auto &p : sig.parameters)
          if (p.reference || !nativeScalar(p.type)) fail(arg.token, "unsupported callback parameter ABI");

        analysis.callTargets[&e] = function->first;
        return Type::Pointer;
      }
    }

    auto local = location(arg);

    if (heapStorage(arg)) fail(arg.token, "cannot expose the address of tracked heap storage");

    if (growableElement(arg))
      fail(arg.token, "cannot take the address of a dynamic array or pair element: adding elements can move it");

    if (local.constant || managedValue(local.type))
      fail(arg.token, "cannot take the address of constant or managed text storage");

    return local.type.pointerTo();
  }
  Type checkCall(const Expr &e, const Type &expected) {
    const TokenText &op = e.token.text;

    // `Gun g(5)` and `Gun* p(5)` arrive with the constructed type resolved.
    if (nativeMath(e.castType)) return checkNativeConstruct(e);
    if (recordValue(e.castType)) return construction(e, e.castType.record);

    if (const auto dot = op.find('.'); dot != std::string::npos && !e.receiver && nativeMath(op.substr(0, dot)))
      return checkNativeStatic(e, op.substr(0, dot), op.substr(dot + 1));

    if (op.rfind("Math.", 0) == 0) return checkMathCall(e, expected);

    // file.Remove(path) and the other folder functions, unless a local or a
    // container is called file. The parser gives them `file` as a receiver.
    if (e.receiver && e.receiver->kind == ExprKind::Name && e.receiver->token.text == Tok::File &&
        op.rfind("file.", 0) == 0 && !findLocal(e.receiver->token) && !symbols.records.count("file"))
      return checkFileStatic(e, op.substr(5));

    if (childrenCall(e))
      fail(e.token, "GetChildren() is a view of stored children; use its Len, index it, or loop over it");

    if (Type reflected; reflectionCall(e, expected, reflected)) return reflected;

    if (e.receiver && localReceiver(*e.receiver) && storage(*e.receiver) && elementValue(location(*e.receiver).type)) {
      if (memberName(op) != "GetName" || !e.args.empty())
        fail(e.token, "an element from GetChildren() has GetName() and GetChildren(); use .. to call its methods");

      analysis.elementNames.insert(&e);
      return Type::Text;
    }

    // `g(w)` on a container local supplies its missing parts; on a
    // complete one, or on a pointer to one, it reinitializes the object.
    if (auto handled = checkLocalCallee(e)) return *handled;
    if (auto handled = checkBuiltinCall(e)) return *handled;

    auto found = resolve(op, e.token);

    // Inside an instance method an unqualified name finds the container's
    // own or inherited methods before static or global functions.
    if (method && !e.receiver && op.find('.') == std::string::npos) {
      MemberPath path;
      auto member = symbols.findMethod(container, op, path);

      if (member != symbols.end()) {
        found = member;
        useReceiver(e.token);

        if (!path.indices.empty()) analysis.receiverPaths[&e] = {container, path.indices};
      }
    }

    bool instance = false;

    if (e.receiver) {
      const Expr *root = e.receiver.get();

      while (root->kind == ExprKind::Member) root = root->args[0].get();

      instance = root->kind != ExprKind::Name || findLocal(root->token) || staticStorage(*e.receiver);

      if (instance)
          if (auto handled = checkInstanceCall(e, found)) return *handled;
    }

    const auto constructed = found == symbols.end() && !instance ? resolveRecord(op, e.token) : "";

    if (found == symbols.end() && !e.receiver && constructed.empty()) {
      Type builtin;

      if (calendarCall(e, builtin) || bitCall(e, builtin)) return builtin;
    }

    if (!constructed.empty()) return construction(e, constructed);

    if (found == symbols.end()) {
      // Meter.Read() or a bare Read() in a static body naming an instance method.
      const auto dot = op.rfind('.');
      const auto owner = dot == std::string::npos ? container : op.substr(0, dot);

      if (!instance && symbols.records.count(owner) &&
          symbols.count(methodKey(owner, op.substr(dot == std::string::npos ? 0 : dot + 1))))
        fail(e.token, "'" + op + "' is an instance method; call it on a '" + owner + "' object");

      fail(e.token, "unknown function '" + op + "'" + functionSuggestion(op));
    }

    requireAccess(found, e.token);
    analysis.callTargets[&e] = found->first;
    const auto &signature = found->second;
    // Record before any check that could abort a probe. A caller blocked
    // on receiving ownership must be retried when the callee settles.
    if (roleInputs && signature.result.depth == 1) roleInputs->insert(&signature);

    if (signature.result.role == Type::Owner && ownerDestination != &e)
      fail(e.token, "receive an owning function result with : or ::");

    if (signature.method && !instance && (!method || e.receiver))
      fail(e.token, "instance method requires a receiver");

    const size_t offset = signature.method ? 1 : 0;

    if (signature.parameters.size() != e.args.size() + offset)
      fail(e.token, "wrong argument count for '" + op + "': expected " +
                        std::to_string(signature.parameters.size() - offset) + ", got " +
                        std::to_string(e.args.size()) +
                        (signature.declaration.text.empty()
                             ? ""
                             : "; declared at " + where(signature.declaration) + " as " +
                                   signatureText(signature.result, signature.parameters, offset)));

    arguments(e, signature, offset);
    return signature.result;
  }
  static bool numberLiteral(const Expr &e) {
    const auto &value = e.kind == ExprKind::Unary && e.token.text == Tok::Minus ? *e.args[0] : e;
    return value.kind == ExprKind::Int || value.kind == ExprKind::Real;
  }
  // The scalar a literal should be parsed as beside a native vector or matrix.
  static Type nativeLiteralHint(const Expr &e, const NativeMath &shape) {
    if (!numberLiteral(e)) return Type::Void;

    const auto &literal = e.kind == ExprKind::Unary ? *e.args[0] : e;
    const Type scalar = shape.scalar;
    return (literal.kind == ExprKind::Real ? floating(scalar) : integral(scalar)) ? scalar : Type(Type::Void);
  }
  // vec3(x, y, z), vec3(s), vec4(v, w), vec3(other), mat3(s), mat3(a, b, c),
  // mat3(nine scalars) and mat3(other). A constructor is the explicit way to
  // change a vector's scalar type; lone scalars still convert only implicitly.
  Type checkNativeConstruct(const Expr &e) {
    const auto type = e.castType;
    const auto shape = nativeMath(type);
    const auto total = shape.columns * shape.rows;
    const Type scalar = shape.scalar;
    const bool single = e.args.size() == 1;
    unsigned supplied = 0;
    bool whole = e.args.empty();

    for (const auto &argument : e.args) {
      const auto given = decay(*argument, expression(*argument, nativeLiteralHint(*argument, shape)));
      const auto source = nativeMath(given);

      if (!source) {
        if (!numeric(given)) fail(argument->token, typeName(type) + " requires numbers or vectors, got " + typeName(given));

        convert(*argument, given, scalar);
        supplied += 1;
        whole = whole || single;
      } else if (source.matrix()) {
        if (!single || !shape.matrix()) fail(argument->token, "a matrix can only be passed alone to a matrix constructor");

        whole = true;
      } else {
        if (shape.matrix() && source.rows != shape.rows)
          fail(argument->token, typeName(type) + " takes columns of " + std::to_string(shape.rows) + " components, got " + typeName(given));

        supplied += source.rows;
        whole = whole || (single && !shape.matrix() && source.rows >= shape.rows);
      }
    }

    if (!whole && supplied != total)
      fail(e.token, typeName(type) + " needs " + std::to_string(total) + " components, got " + std::to_string(supplied));

    return type;
  }
  void floatArgument(const Expr &argument, const std::string &name) {
    const auto given = decay(argument, expression(argument, nativeLiteralHint(argument, {Type::Float, 1, 1})));

    if (!numeric(given)) fail(argument.token, name + " requires a number, got " + typeName(given));

    convert(argument, given, Type::Float);
  }
  // A rotation built from a rot, or from pitch, yaw and roll.
  void checkEulerArguments(const Expr &e) {
    if (e.args.size() == 1) {
      const auto given = expression(*e.args[0]);

      if (!nativeMath(given).euler) fail(e.args[0]->token, "FromEuler requires a rot or pitch, yaw and roll, got " + typeName(given));
    } else if (e.args.size() == 3) {
      for (const auto &argument : e.args) floatArgument(*argument, "FromEuler");
    } else
      fail(e.token, "wrong argument count for 'FromEuler'");
  }
  void checkAxisAngleArguments(const Expr &e) {
    if (e.args.size() != 2) fail(e.token, "wrong argument count for 'FromAxisAngle'");

    const auto axis = expression(*e.args[0]);

    if (axis != nativeNamed("vec3")) fail(e.args[0]->token, "FromAxisAngle requires a vec3 axis, got " + typeName(axis));

    floatArgument(*e.args[1], "FromAxisAngle");
  }
  // vec3.Identity(), mat4.Zero(), quat.FromEuler(...) and the like.
  Type checkNativeStatic(const Expr &e, const std::string &record, const std::string &name) {
    const auto type = nativeNamed(record);
    const auto shape = nativeMath(record);

    if (shape.quaternion && (name == "FromEuler" || name == "FromAxisAngle")) {
      analysis.nativeMethods.insert(&e);

      if (name == "FromEuler") checkEulerArguments(e);
      else checkAxisAngleArguments(e);

      return type;
    }

    const bool known = name == "Identity" || (name == "Zero" && !shape.quaternion) ||
                       (name == "One" && !shape.matrix() && !shape.quaternion && !shape.euler);

    if (!known) fail(e.token, record + " has no function '" + name + "'");
    if (!e.args.empty()) fail(e.token, "wrong argument count for '" + e.token.text + "'");

    analysis.nativeMethods.insert(&e);
    return type;
  }
  // The methods of quat and rot that do not fit the vector table below.
  std::optional<Type> checkRotationMethod(const Expr &e, const Type &type) {
    const auto shape = nativeMath(type);
    const auto name = memberName(e.token.text);
    const auto noArguments = [&]() {
      if (!e.args.empty()) fail(e.token, "wrong argument count for '" + name + "'");
    };
    Type result = Type::Void;

    if (name == "Rotate") {
      if (e.args.size() != 1) fail(e.token, "wrong argument count for 'Rotate'");

      const auto given = expression(*e.args[0]);

      if (given != nativeNamed("vec3")) fail(e.args[0]->token, "Rotate requires a vec3, got " + typeName(given));

      result = given;
    } else if (name == "ToMat3" || name == "ToMat4") {
      noArguments();
      result = nativeNamed(name == "ToMat3" ? "mat3" : "mat4");
    } else if (shape.euler && name == "ToQuat") {
      noArguments();
      result = nativeNamed("quat");
    } else if (shape.quaternion && name == "ToEuler") {
      noArguments();
      result = nativeNamed("rot");
    } else if (shape.quaternion && (name == "Conjugate" || name == "Inverse")) {
      noArguments();
      result = type;
    } else if (shape.quaternion && name == "FromEuler") {
      checkEulerArguments(e);
      result = type;
    } else if (shape.quaternion && name == "FromAxisAngle") {
      checkAxisAngleArguments(e);
      result = type;
    } else
      return std::nullopt;

    analysis.nativeMethods.insert(&e);
    return result;
  }
  // Every method returns its result; only Normalize also changes the receiver.
  Type checkNativeMethod(const Expr &e, const Type &type) {
    const auto shape = nativeMath(type);
    const auto name = memberName(e.token.text);
    const Type scalar = shape.scalar;
    const bool fractional = floating(scalar);
    Type result = Type::Void;
    size_t count = 0;

    if (shape.quaternion || shape.euler)
      if (const auto rotation = checkRotationMethod(e, type)) return *rotation;

    if (shape.euler) {
      // Only the conversions above.
    } else if (shape.quaternion) {
      if (name == "Length" || name == "LengthSquared") result = scalar;
      else if (name == "Normalize") result = type;
      else if (name == "Dot") { result = scalar; count = 1; }
      else if (name == "Slerp") { result = type; count = 2; }
    } else if (shape.matrix()) {
      if (name == "Transpose" || name == "Inverse") result = type;
      else if (name == "Determinant") result = scalar;
    } else if (name == "Abs") result = type;
    else if (name == "Min" || name == "Max") { result = type; count = 1; }
    else if (fractional) {
      if (name == "Length" || name == "LengthSquared") result = scalar;
      else if (name == "Normalize") result = type;
      else if (name == "Dot" || name == "Distance") { result = scalar; count = 1; }
      else if (name == "Cross" && shape.rows == 3) { result = type; count = 1; }
      else if (name == "Lerp") { result = type; count = 2; }
    }

    if (result == Type::Void) fail(e.token, typeName(type) + " has no method '" + name + "'");
    if (e.args.size() != count) fail(e.token, "wrong argument count for '" + name + "'");

    analysis.nativeMethods.insert(&e);

    if (count) {
      const auto other = expression(*e.args[0]);

      if (other != type) fail(e.args[0]->token, name + " requires " + typeName(type) + ", got " + typeName(other));
    }

    if (count == 2) {
      const auto amount = decay(*e.args[1], expression(*e.args[1], nativeLiteralHint(*e.args[1], shape)));

      if (!numeric(amount)) fail(e.args[1]->token, name + " requires a number, got " + typeName(amount));

      convert(*e.args[1], amount, scalar);
    }

    return result;
  }
  Type nativeOperation(const TokenText &op, const Token &token, const Type &first, const Type &second,
                       const Expr *left, const Expr &right) {
    const auto a = nativeMath(first), b = nativeMath(second);
    auto refuse = [&]() { fail(token, "operator '" + op + "' does not apply to " + typeName(first) + " and " + typeName(second)); };
    const bool equality = op == Tok::EqualEqual || op == Tok::NotEqual;

    if (!equality && op != Tok::Plus && op != Tok::Minus && op != Tok::Star && op != Tok::Slash) refuse();

    // A quaternion only composes with another and rotates a vec3.
    if (a.quaternion || b.quaternion) {
      if (first == second && equality) return Type::Bool;
      if (first == second && op == Tok::Star) return first;
      if (a.quaternion && op == Tok::Star && second == nativeNamed("vec3")) return second;

      refuse();
    }

    if (a.euler && b.euler && (op == Tok::Star || op == Tok::Slash)) refuse();

    if (a && b) {
      if (first == second) {
        if (a.matrix() && op == Tok::Slash) refuse();

        return equality ? Type(Type::Bool) : first;
      }

      if (op == Tok::Star && a.matrix() && !b.matrix() && !b.euler && a.scalar == b.scalar && a.rows == b.rows) return second;

      refuse();
    }

    const auto &shape = a ? a : b;

    if (equality || !numeric(a ? second : first) || (shape.matrix() && (op == Tok::Plus || op == Tok::Minus || (!a && op == Tok::Slash))))
      refuse();

    convert(a ? right : *left, a ? second : first, shape.scalar);
    return a ? first : second;
  }
  // Math.Name(...): the compiler's own namespace. Every operand takes one
  // type, and a function that needs a fraction turns integers into one.
  Type checkMathCall(const Expr &e, const Type &expected) {
    enum class Domain { Real, Number, Vector, Vector3 };
    struct Entry {
      size_t arguments;
      Domain domain;
    };
    static const std::map<std::string, Entry> functions{
        {"Sqrt", {1, Domain::Real}},    {"Cbrt", {1, Domain::Real}},     {"Exp", {1, Domain::Real}},
        {"Exp2", {1, Domain::Real}},    {"Log", {1, Domain::Real}},      {"Log2", {1, Domain::Real}},
        {"Log10", {1, Domain::Real}},   {"Sin", {1, Domain::Real}},      {"Cos", {1, Domain::Real}},
        {"Tan", {1, Domain::Real}},     {"Asin", {1, Domain::Real}},     {"Acos", {1, Domain::Real}},
        {"Atan", {1, Domain::Real}},    {"Sinh", {1, Domain::Real}},     {"Cosh", {1, Domain::Real}},
        {"Tanh", {1, Domain::Real}},    {"Floor", {1, Domain::Real}},    {"Ceil", {1, Domain::Real}},
        {"Round", {1, Domain::Real}},   {"Trunc", {1, Domain::Real}},    {"Pow", {2, Domain::Real}},
        {"Atan2", {2, Domain::Real}},   {"Hypot", {2, Domain::Real}},    {"Mod", {2, Domain::Real}},
        {"Lerp", {3, Domain::Real}},    {"Abs", {1, Domain::Number}},    {"Sign", {1, Domain::Number}},
        {"Min", {2, Domain::Number}},   {"Max", {2, Domain::Number}},    {"Clamp", {3, Domain::Number}},
        {"Dot", {2, Domain::Vector}},   {"Length", {1, Domain::Vector}}, {"Distance", {2, Domain::Vector}},
        {"Normalize", {1, Domain::Vector}}, {"Cross", {2, Domain::Vector3}}};
    const TokenText &op = e.token.text;
    const auto found = functions.find(op.substr(5));

    if (found == functions.end()) fail(e.token, "the Math namespace has no function '" + op.substr(5) + "'");
    if (e.args.size() != found->second.arguments) fail(e.token, "wrong argument count for '" + op + "'");

    analysis.mathCalls.insert(&e);
    const auto domain = found->second.domain;

    if (domain == Domain::Vector || domain == Domain::Vector3) return checkMathVectors(e, domain == Domain::Vector3);

    // Named operands decide the type first, so a literal beside a double is
    // parsed at double precision wherever it is written.
    std::vector<Type> types(e.args.size());
    Type target = Type::Void;
    auto merge = [&](size_t i, Type type) {
      if (!numeric(type)) fail(e.args[i]->token, op + " requires numbers, got " + typeName(type));

      types[i] = type;
      target = target == Type::Void ? type : common(target, type, e.token);
    };

    for (size_t i = 0; i < e.args.size(); ++i)
      if (!numberLiteral(*e.args[i]))
        merge(i, decay(*e.args[i], expression(*e.args[i], floating(expected) ? expected : Type(Type::Void))));

    const Type wanted = target != Type::Void ? target : numeric(expected) ? expected : Type(Type::Void);

    for (size_t i = 0; i < e.args.size(); ++i) {
      if (!numberLiteral(*e.args[i])) continue;

      const auto &literal = e.args[i]->kind == ExprKind::Unary ? *e.args[i]->args[0] : *e.args[i];
      const bool fits = literal.kind == ExprKind::Real ? floating(wanted) : integral(wanted);
      merge(i, expression(*e.args[i], fits ? wanted : Type(Type::Void)));
    }

    if (domain == Domain::Real && !floating(target)) target = floating(expected) ? expected : Type(Type::Double);

    for (size_t i = 0; i < e.args.size(); ++i) convert(*e.args[i], types[i], target);

    return target;
  }
  // Duck has no vector type: a vector is any container whose fields are
  // exactly X, Y and optionally Z and W, all of one floating type.
  Type checkMathVectors(const Expr &e, bool threeOnly) {
    const TokenText &op = e.token.text;
    static const std::vector<std::string> names{"X", "Y", "Z", "W"};
    const auto first = expression(*e.args[0]);

    if (!recordValue(first)) fail(e.args[0]->token, op + " requires a vector container, got " + typeName(first));

    for (size_t i = 1; i < e.args.size(); ++i) {
      const auto other = expression(*e.args[i]);

      if (!(other == first))
        fail(e.args[i]->token, op + " requires both vectors to be '" + typeName(first) + "', got " + typeName(other));
    }

    const auto &record = symbols.records.at(first.record);
    const auto &fields = record.fields;
    bool vector = record.parents.empty() && fields.size() >= 2 && fields.size() <= 4 && floating(fields[0].type);

    for (size_t i = 0; vector && i < fields.size(); ++i)
      vector = fields[i].name.text == names[i] && fields[i].type == fields[0].type;

    if (!vector)
      fail(e.args[0]->token, op + " requires a container with only the fields X, Y and optionally Z and W, "
                                  "all float or all double; '" + first.record + "' does not qualify");

    if (threeOnly && fields.size() != 3) fail(e.args[0]->token, op + " requires a container with the fields X, Y and Z");

    for (const auto &field : fields) {
      MemberPath path;
      symbols.findField(first.record, field.name.text, path);
      requireAccess(path.field->protectedAccess, path.declaring, field.name.text, e.token);
    }

    return memberName(op) == "Cross" || memberName(op) == "Normalize" ? first : fields[0].type;
  }
  std::optional<Type> checkLocalCallee(const Expr &e) {
    const TokenText &op = e.token.text;

    if (!e.receiver && op.find('.') == std::string::npos)
      if (const auto *local = findLocal(e.token)) {
        if (funcValue(local->type)) {
          requireInitialized(e.token);
          FunctionAnalysis::IndirectCall call;

          if (local->receiver) {
            MemberPath field;
            symbols.findField(container, e.token.text, field);
            call.field = true;
            call.owner = container;
            call.path = field.indices;
          }

          const auto type = local->type;
          return indirectCall(e, type, call);
        }

        const bool pointer = local->type.depth == 1 && local->type.base == Type::Record;

        if ((recordValue(local->type) || pointer) && local->receiver)
          fail(e.token, "cannot reinitialize the receiver inside its own method");

        if (recordValue(local->type) && local->mayMiss) return completion(e);

        if (recordValue(local->type)) {
          if (local->constant) fail(e.token, "cannot reinitialize constant '" + e.token.text + "'");

          return reinitialization(e, local->type.record);
        }

        if (pointer) {
          requireInitialized(e.token);
          return reinitialization(e, local->type.record);
        }
      }

    return std::nullopt;
  }
  std::optional<Type> checkBuiltinCall(const Expr &e) {
    const TokenText &op = e.token.text;

    if (op == Tok::Length || op == Tok::CodeUnitAt) {
      if (e.args.size() != (op == Tok::Length ? 1u : 2u))
        fail(e.token, "wrong argument count for '" + op + "'");

      auto text = expression(*e.args[0]);

      if (!managedText(text)) fail(e.token, op + " requires string or name");
      if (op == Tok::CodeUnitAt) expression(*e.args[1], Type::Long);

      return op == Tok::Length ? Type::Long : Type::UInt32;
    }

    if (op == Tok::IsValid && !e.receiver) {
      // IsValid((Day)x) asks whether some member of Day holds x.
      if (e.args.size() == 1 && e.args[0]->kind == ExprKind::Cast && enumValue(e.args[0]->castType)) {
        probingEnumCast = true;
        expression(*e.args[0]);
        return Type::Bool;
      }

      // IsValid(a[i]) checks the index without reading the element.
      if (e.args.size() != 1 || e.args[0]->kind != ExprKind::Index)
        fail(e.token, "IsValid expects one indexed element, as in IsValid(a[i]), or an enum conversion, "
                      "as in IsValid((Day)n)");

      expression(*e.args[0]);
      return Type::Bool;
    }

    if (op == Tok::Exec && !e.receiver) {
      // The call target also makes Exec a barrier for task scheduling.
      if (const auto *script = symbols.execTarget(e)) analysis.callTargets[&e] = *script;

      return Type::Void;
    }

    // Parts of a lowered T assertion. A value Print cannot show is left out
    // of the report rather than rejected: such values can still be compared.
    if (op == Tok::TestFail) return Type::Void;

    if (op == Tok::TestShow) {
      expression(*e.args[0]);
      return Type::Void;
    }

    if (op == Tok::PrintErr) {
      if (e.args.size() != 1) fail(e.token, "PrintErr expects one argument");

      const auto printed = expression(*e.args[0]);

      if (!managedText(printed) && printed != Type::Char && printed != Type::Bool && !floating(printed) &&
          !(integral(printed) && !arbitraryNumber(printed) && !printed.depth && integerWidth(printed) <= 64))
        fail(e.args[0]->token, "PrintErr takes text, a char, a number or a bool, got " + typeName(printed));

      return Type::Void;
    }

    if (op == Tok::Print) {
      if (e.args.size() != 1)
        fail(e.token, "Print expects one argument");

      auto printed = expression(*e.args[0]);

      if (printed == Type::Void)
        fail(e.token, "cannot print void");

      if (recordValue(printed) && !nativeMath(printed)) fail(e.token, "cannot print a container");

      if (arrayValue(printed) || collectionValue(printed))
        fail(e.token, "cannot print " + typeName(printed) + " directly; print its elements");

      if (fileValue(printed)) fail(e.token, "cannot print a file; print its IsOpen or ReadText() instead");

      if (taskValue(printed)) fail(e.token, "cannot print a task; print its Done instead");

      if (channelValue(printed)) fail(e.token, "cannot print a channel; print its Count instead");

      if (printed.depth && e.args[0]->kind != ExprKind::Null)
        fail(e.token, "cannot print an opaque pointer; compare it with null instead");

      if (funcValue(printed)) fail(e.token, "cannot print a func value; call it instead");

      return Type::Void;
    }

    return std::nullopt;
  }
  std::optional<Type> checkInstanceCall(const Expr &e, Symbols::const_iterator &found) {
    const TokenText &op = e.token.text;
    const auto &base = *e.receiver;
    requireComplete(base);
    Type t;
    bool constant = false, stored = true;

    if (storage(base)) {
      auto local = location(base);
      t = local.type;
      constant = !t.depth && local.constant;
    } else {
      t = expression(base);
      stored = t.depth != 0;
    }

    if (t.depth) t = t.pointee();
    if (nativeMath(t)) {
      const auto result = checkNativeMethod(e, t);

      // These update what they were called on and also return it. A
      // temporary has nothing to update, so it only gives the result.
      const auto member = memberName(op);

      if ((member == "Normalize" || member == "FromEuler" || member == "FromAxisAngle") && stored) {
        if (constant) fail(base.token, "cannot call a mutable method on a constant");

        analysis.nativeInPlace.insert(&e);
      }

      return result;
    }
    if (stored && !t.depth && (arrayValue(t) || collectionValue(t))) return checkCollectionClear(e, base, t, constant);
    if (fileValue(t)) {
      if (!stored) fail(base.token, "store the file in a variable before calling its methods");

      return checkFileMethod(e, base, constant);
    }
    if (channelValue(t)) {
      if (!stored) fail(base.token, "store the channel in a variable before calling its methods");

      return checkChannelMethod(e, t);
    }
    if (taskValue(t)) {
      if (!stored) fail(base.token, "store the task in a variable before calling its methods");

      const auto name = memberName(e.token.text);
      const auto method = TokenText(name).kind();

      if (method != Tok::Stop && method != Tok::Join)
        fail(e.token, "task has no method '" + name + "'; a task has Stop and Join, and the member Done");
      if (!e.args.empty()) fail(e.token, "wrong argument count for '" + name + "'; write " + name + "()");

      analysis.taskCalls[&e] = method;
      return Type(Type::Void);
    }
    if (!recordValue(t)) fail(base.token, "method receiver requires a container");

    MemberPath path;
    const auto name = op.substr(op.rfind('.') + 1);
    found = symbols.findMethod(t.record, name, path);

    if (found == symbols.end() && symbols.findField(t.record, name, path) && funcValue(path.field->type)) {
      requireAccess(path.field->protectedAccess, path.declaring, name, e.token);
      FunctionAnalysis::IndirectCall call;
      call.field = true;
      call.owner = t.record;
      call.path = path.indices;
      const auto callee = path.field->type;
      return indirectCall(e, callee, call);
    }

    // `box.Inner(5)` on a container field reinitializes the field.
    if (found == symbols.end() && symbols.findField(t.record, name, path) &&
        recordValue(path.field->type) && !path.field->parentView) {
      requireAccess(path.field->protectedAccess, path.declaring, name, e.token);

      if (constant) fail(e.token, "cannot reinitialize field '" + name + "' of a constant");
      if (!stored) fail(e.token, "cannot reinitialize field '" + name + "' of a temporary");

      return reinitialization(e, path.field->type.record, t.record, path.indices);
    }

    if (found == symbols.end())
      fail(e.token, "unknown instance method '" + op + "'" + didYouMean(name, symbols.dispatchNames(t.record)));
    if (constant) fail(base.token, "cannot call a mutable method on a constant");
    if (!path.indices.empty()) analysis.receiverPaths[&e] = {t.record, path.indices};

    return std::nullopt;
  }
  // file.Remove(path), file.MakeFolder(path) and file.List(folder): the file
  // system around files, with no file value. Recorded with fileCalls under a
  // leading '.', so the scheduler keeps them in order with other I/O.
  Type checkFileStatic(const Expr &e, const std::string &name) {
    if (name != "Remove" && name != "MakeFolder" && name != "List")
      fail(e.token, "file has no function '" + name + "'; write file.Remove(path), file.MakeFolder(path), or "
                    "file.List(folder)");

    const auto form = name == "List" ? std::string("List(folder)") : name + "(path)";

    if (e.args.size() != 1) fail(e.token, "wrong argument count for '" + name + "'; write file." + form);

    if (const auto given = expression(*e.args[0]); !managedText(given))
      fail(e.args[0]->token, name + " requires a string or name, got " + typeName(given));

    analysis.fileCalls[&e] = "." + name;
    return name == "List" ? Type::array(Type::String, 0) : Type(Type::Bool);
  }
  // f.Open(path), f.Read(buffer), f.Write(text), and the rest; see FileRuntime.cpp.
  // An element crosses threads by value, so it must be one that copies whole.
  void requireChannelElement(const Type &channel, const Token &at) {
    if (!taskShareable(*channel.element, symbols))
      fail(at, "a channel cannot hold " + typeName(*channel.element) +
                   ": its elements cross threads by value; use plain values, text, or containers and fixed "
                   "arrays built only from plain values");
  }
  // ch.Send(v), ch.Take(x), ch.TryTake(x), ch.Close(). A channel synchronizes
  // itself, so these work from any thread without ${ }.
  Type checkChannelMethod(const Expr &e, const Type &channel) {
    const auto name = memberName(e.token.text);
    const auto &element = *channel.element;
    requireChannelElement(channel, e.token);
    auto arguments = [&](size_t count, const std::string &form) {
      if (e.args.size() != count) fail(e.token, "wrong argument count for '" + name + "'; write " + form);
    };
    Type result = Type::Void;

    if (name == "Send") {
      arguments(1, "Send(value)");
      const auto given = expression(*e.args[0], element);
      convert(*e.args[0], given, element);
    } else if (name == "Take" || name == "TryTake") {
      arguments(1, name + "(variable)");
      const auto &argument = *e.args[0];

      if (!storage(argument)) fail(argument.token, name + " requires a variable to receive the element");

      const auto place = location(argument, false);

      if (place.constant) constantTarget(argument, e.token);
      if (place.type != element)
        fail(argument.token, name + " requires a " + typeName(element) + " variable, got " + typeName(place.type));

      // It always assigns: the element, or the type's default when there is none.
      if (argument.kind == ExprKind::Name) editLocal(argument.token).initialized = true;

      analysis.expressionTypes[&argument] = place.type;
      result = Type::Bool;
    } else if (name == "Close") {
      arguments(0, "Close()");
    } else
      fail(e.token, "channel has no method '" + name + "'; a channel has Send, Take, TryTake, and Close, "
                    "and the member Count");

    analysis.channelCalls[&e] = name;
    return result;
  }
  Type checkFileMethod(const Expr &e, const Expr &base, bool constant) {
    const auto name = memberName(e.token.text);
    auto arguments = [&](size_t count, const char *form) {
      if (e.args.size() != count) fail(e.token, "wrong argument count for '" + name + "'; write " + form);
    };
    auto text = [&](const Expr &argument) {
      if (const auto given = expression(argument); !managedText(given))
        fail(argument.token, name + " requires a string or name, got " + typeName(given));
    };
    // The leaf element of a fixed array of numbers, which is read or written
    // as raw bytes; Void for anything else.
    auto numbers = [&](Type type) {
      while (fixedArray(type)) type = *type.element;

      return numeric(type) && !arbitraryNumber(type) ? type : Type(Type::Void);
    };
    Type result = Type::Void;

    if (name == "Open" || name == "Create" || name == "Append") {
      arguments(1, (name + "(path)").c_str());
      text(*e.args[0]);
      result = Type::Bool;
    } else if (name == "Close") {
      arguments(0, "Close()");
    } else if (name == "ReadText") {
      arguments(0, "ReadText()");
      result = Type::String;
    } else if (name == "Read" || name == "Write") {
      result = Type::Long;

      if (e.args.size() == 2) {
        // f.Read(&buffer[0], bytes): raw memory, as native code would pass it.
        const auto pointer = expression(*e.args[0]);

        if (!pointer.depth || pointer.role != Type::Raw)
          fail(e.args[0]->token, name + "(buffer, bytes) requires a raw pointer such as &chunk[0], got " +
                                     typeName(pointer));

        expression(*e.args[1], Type::Long);
      } else if (e.args.size() == 1) {
        const auto &argument = *e.args[0];

        if (name == "Write" && !storage(argument)) text(argument);
        else {
          if (!storage(argument)) fail(argument.token, name + " requires an array variable to " +
                                                          (name == "Read" ? "fill" : "write from"));

          const auto place = location(argument);

          if (managedText(place.type) && name == "Write") {
            text(argument);
          } else {
            if (numbers(place.type) == Type::Void)
              fail(argument.token, name + " requires a fixed array of numbers, such as uint8 [4096], got " +
                                       typeName(place.type) + (name == "Write" ? ", or text" : ""));

            if (name == "Read" && place.constant) constantTarget(argument, e.token);

            analysis.expressionTypes[&argument] = place.type;
          }
        }
      } else
        fail(e.token, "wrong argument count for '" + name + "'; write " + name + "(array), " + name +
                          "(&buffer[0], bytes)" + (name == "Write" ? ", or Write(text)" : ""));
    } else
      fail(e.token, "file has no method '" + name + "'; a file has Open, Create, Append, Read, ReadText, Write, "
                    "and Close, and the member IsOpen");

    if (constant) constantTarget(base, e.token);

    analysis.fileCalls[&e] = name;
    return result;
  }
  Type checkCollectionClear(const Expr &e, const Expr &base, const Type &t, bool constant) {
    const TokenText &op = e.token.text;

    // s.Clear() removes every element and frees the storage.
    if (memberName(op) != "Clear")
      fail(e.token, typeName(t) + " has no method '" + memberName(op) + "'; collections have Clear()");

    if (!e.args.empty()) fail(e.token, "Clear takes no arguments");

    if (fixedArray(t))
      fail(e.token, typeName(t) + " has a fixed length; Clear() needs a dynamic array (" +
                        typeName(*t.element) + " [])");

    if (constant) constantTarget(base, e.token);

    removesCurrent(base, t, Tok::Clear, nullptr, e.token);
    return Type::Void;
  }
  Type checkConditional(const Expr &e, const Type &expected, const Type &first) {
    truth(*e.args[0], first, e.token);
    auto yes = expression(*e.args[1], expected);

    if (yes.role != Type::Raw) fail(e.token, "tracked aliases require a named source");

    if (yes == Type::Void)
      fail(e.token, "conditional branches must produce values");

    auto hint = expected;

    if (hint == Type::Void && textType(yes) && e.args[1]->kind != ExprKind::Text) hint = yes;

    auto no = expression(*e.args[2], hint);

    if (no.role != Type::Raw) fail(e.token, "tracked aliases require a named source");

    if (expected == Type::Void && e.args[1]->kind == ExprKind::Text && textType(no)) {
      yes = no;
      analysis.expressionTypes[e.args[1].get()] = no;
    }

    if (arbitraryNumber(yes) || arbitraryNumber(no)) {
      const auto type = arbitraryCommon(yes, no);

      if (type == Type::Void) require(no, yes, e.token);

      convert(*e.args[1], yes, type);
      convert(*e.args[2], no, type);
      return type;
    }

    if (numeric(yes) && numeric(no)) {
      auto type = common(yes, no, e.token);
      convert(*e.args[1], yes, type);
      convert(*e.args[2], no, type);
      return type;
    }

    if (yes.depth && no.depth && (e.args[1]->kind == ExprKind::Null || e.args[2]->kind == ExprKind::Null)) {
      Type t = e.args[1]->kind == ExprKind::Null ? no : yes;

      if (e.args[1]->kind == ExprKind::Null) analysis.expressionTypes[e.args[1].get()] = t;
      if (e.args[2]->kind == ExprKind::Null) analysis.expressionTypes[e.args[2].get()] = t;

      return t;
    }

    require(no, yes, e.token);
    return yes;
  }
  Type checkBinary(const Expr &e, const Type &expected, Type first) {
    const TokenText &op = e.token.text;
    const Type hint = binaryOperandHint(e, expected, first);
    auto second = decay(*e.args[1], expression(*e.args[1], hint));

    if (e.args.size() == 3) checkTolerance(e, first, second);

    if (nativeMath(first) || nativeMath(second))
      return nativeOperation(op, e.token, first, second, e.args[0].get(), *e.args[1]);

    // Literals adopt the other operand's text type; named values never change encoding implicitly.
    if (e.args[0]->kind == ExprKind::Text && textType(second) && textType(first)) {
      first = second;
      analysis.expressionTypes[e.args[0].get()] = second;
    }

    if ((op == Tok::EqualEqual || op == Tok::NotEqual) && first.depth && second.depth &&
        (first.pointee() == second.pointee() || first == Type::Pointer || second == Type::Pointer))
      return Type::Bool;

    if (managedText(first) && managedText(second)) {
      require(second, first, e.token);

      if (op == Tok::Plus) return first;
      if (op == Tok::EqualEqual || op == Tok::NotEqual) return Type::Bool;

      fail(e.token, "text supports only concatenation and equality");
    }

    if (arbitraryNumber(first) || arbitraryNumber(second)) return checkArbitraryBinary(e, first, second);

    if (calendarValue(first) || calendarValue(second)) {
      if (!isComparison(op))
        fail(e.token, typeName(calendarValue(first) ? first : second) +
                          " values support only comparison operators");

      require(second, first, e.token);
      return Type::Bool;
    }

    if (op == Tok::Ampersand || op == Tok::Pipe || op == Tok::Caret || op == Tok::ShiftLeft || op == Tok::ShiftRight) {
      if (!integral(first) || !integral(second))
        fail(e.token, "bitwise operators require integer operands");

      // Shift counts retain their own type until the backend checks bounds.
      if (op == Tok::ShiftLeft || op == Tok::ShiftRight)
        return first;
    }

    if (numeric(first) && numeric(second)) {
      auto type = common(first, second, e.token);
      convert(*e.args[0], first, type);
      convert(*e.args[1], second, type);
      first = type;
    } else {
      if (first != second)
        fail(e.token, "type mismatch: operator '" + op + "' cannot combine " + typeName(first) + " and " +
                          typeName(second));

      require(second, first, e.token);
    }

    if (op == Tok::EqualEqual || op == Tok::NotEqual) {
      if (!numeric(first) && first != Type::Bool && first != Type::Pointer)
        fail(e.token, "equality supports numeric, bool, and opaque pointer values only");

      return Type::Bool;
    }

    if (!numeric(first) || (op == Tok::Percent && !integral(first)))
      require(first, Type::Int, e.token);

    return isOrdering(op) ? Type::Bool : first;
  }
  // `a (0.5)== b`: the tolerance takes the scalar type being compared.
  void checkTolerance(const Expr &e, const Type &first, const Type &second) {
    const auto shape = nativeMath(first) ? nativeMath(first) : nativeMath(second);
    const Type scalar = shape ? Type(shape.scalar)
                        : numeric(first) && numeric(second) ? commonNumeric(first, second) : Type(Type::Void);

    if (!floating(scalar))
      fail(e.token, "a comparison tolerance needs float or double operands, got " + typeName(first) + " and " + typeName(second));

    const auto &tolerance = *e.args[2];
    const auto given = decay(tolerance, expression(tolerance, nativeLiteralHint(tolerance, {scalar.base, 1, 1})));

    if (!numeric(given)) fail(tolerance.token, "a comparison tolerance must be a number, got " + typeName(given));

    convert(tolerance, given, scalar);
  }
  Type binaryOperandHint(const Expr &e, const Type &expected, const Type &first) {
    const TokenText &op = e.token.text;
    Type hint = Type::Void;

    if (const auto shape = nativeMath(first)) return nativeLiteralHint(*e.args[1], shape);

    if (op == Tok::Plus && managedText(expected)) hint = expected;
    // Only beyond 64 bits can a literal need its operand's width to be representable.
    else if (customInteger(first) && integerWidth(first) > 64 && op != Tok::ShiftLeft && op != Tok::ShiftRight &&
             (e.args[1]->kind == ExprKind::Int ||
              (e.args[1]->kind == ExprKind::Unary && e.args[1]->token.text == Tok::Minus &&
               e.args[1]->args[0]->kind == ExprKind::Int)))
      hint = first;
    else if (arbitraryNumber(first) && op != Tok::ShiftLeft && op != Tok::ShiftRight &&
             (e.args[1]->kind == ExprKind::Int || e.args[1]->kind == ExprKind::Real ||
              (e.args[1]->kind == ExprKind::Unary && e.args[1]->token.text == Tok::Minus &&
               (e.args[1]->args[0]->kind == ExprKind::Int || e.args[1]->args[0]->kind == ExprKind::Real))))
      hint = first; // Literals take big/tiny precision from the left operand.
    else if (textType(first) &&
             (e.args[0]->kind != ExprKind::Text || e.args[1]->kind == ExprKind::Text)) hint = first;

    return hint;
  }
  Type checkArbitraryBinary(const Expr &e, const Type &first, const Type &second) {
    const TokenText &op = e.token.text;
    const auto type = arbitraryCommon(first, second);

    if (type == Type::Void)
      fail(e.token, "big/ubig and tiny/utiny combine only with their own kind and integers "
                    "up to 64 bits; got " + typeName(first) + " and " + typeName(second));

    const bool comparison = isComparison(op);

    if (!comparison && op != Tok::Plus && op != Tok::Minus && op != Tok::Star && op != Tok::Slash &&
        !(op == Tok::Percent && bigInteger(type)))
      fail(e.token, typeName(type) + " supports + - * /" +
                        (bigInteger(type) ? " %" : "") + " and comparisons");

    convert(*e.args[0], first, type);
    convert(*e.args[1], second, type);
    return comparison ? Type::Bool : type;
  }
  bool threadProperty(const Expr &e) {
    if (e.kind != ExprKind::Member) return false;
    const auto &base = *e.args[0];
    const Expr *root = &base;
    if (e.token.text == Tok::Status && base.kind == ExprKind::Index) {
      const auto &threads = *base.args[0];
      if (threads.kind != ExprKind::Member || threads.token.text != Tok::Thread) return false;
      root = threads.args[0].get();
      if (!staticPath(threads).empty()) return false;
    } else {
      static const std::set<std::string> properties{"ThreadCount", "RunningThreads", "ThreadSlots",
          "Idle", "Running", "WaitingForJoin", "WaitingForLock", "Starting"};
      if (!properties.count(e.token.text)) return false;
    }
    return root->kind == ExprKind::Name && root->token.text == Tok::P && !findLocal(root->token) &&
           staticPath(e).empty() && staticPath(*root).empty();
  }
  // `P.Stopping`: whether the process was asked to stop (Ctrl+C, a stop
  // signal) or, in a task, whether the task was.
  bool stoppingProperty(const Expr &e) {
    if (e.kind != ExprKind::Member || e.token.text != Tok::Stopping) return false;
    const auto &root = *e.args[0];
    return root.kind == ExprKind::Name && root.token.text == Tok::P && !findLocal(root.token) &&
           staticPath(e).empty() && staticPath(root).empty();
  }
  // A value that cannot be copied, so it changes places only by a move.
  bool movesOnly(const Type &type) const {
    return (recordValue(type) && symbols.destructible(type.record)) || collectionValue(type) || fileValue(type) ||
           taskValue(type) || channelValue(type) || (arrayValue(type) && symbols.moveOnly(type));
  }
  // The local named by `::x` in `xs += ::x` or `xs[i] :: x`. Moving leaves it
  // with its default value, so it must be storage this function owns.
  const Local &movedLocal(const Expr &e, const std::string &into) {
    if (e.kind != ExprKind::Name)
      fail(e.token, "'::' moves a local variable; to add a new value, write " + into + " += value without '::'");

    const auto &name = e.token;
    const Local *local = findLocal(name);

    if (!local || local->receiver || local->scope)
      fail(name, "'::' moves a local variable of this function into " + into + ", and '" + name.text +
                     "' is not one");
    if (local->borrowed)
      fail(name, "cannot move the reference parameter '" + name.text + "' into " + into +
                     ": the caller owns that storage");
    if (local->iterating) fail(name, "cannot move the for loop variable '" + name.text + "' into " + into);
    if (local->constant) fail(name, "cannot move constant '" + name.text + "' into " + into);
    if (local->taskCopy)
      fail(name, "cannot move '" + name.text + "': this task has its own copy, which it cannot change");
    if (!local->initialized) fail(name, "variable '" + name.text + "' may be read before assignment");

    return *local;
  }
  // An owner moved into storage of tracked aliases: say what to write instead.
  void aliasesOnly(const Token &token, const Type &type, const Type &element, const std::string &storage) {
    if (type.role != Type::Owner || element.role != Type::Alias || type.depth != 1 || element.depth != 1 ||
        (type.pointee() != element.pointee() &&
         !(recordValue(type.pointee()) && recordValue(element.pointee()) && symbols.derivesFrom(type.record, element.record))))
      return;

    fail(token, storage + " holds tracked aliases, which do not keep objects alive, so it cannot own '" + token.text +
                    "': keep the owner elsewhere and store an alias, without '::'");
  }
  // `xs += ::x`: x moves into a new last element and is left with its default.
  Type moveAppend(const Expr &target, const Expr &move, const Type &element) {
    const auto &source = *move.args[0];
    movedLocal(source, storageText(target));
    movable = &source;
    const auto type = expression(source);
    movable = nullptr;

    if (type != element) {
      aliasesOnly(source.token, type, element, storageText(target));
      fail(source.token, "cannot move '" + source.token.text + "' (" + typeName(type) + ") into " +
                             storageText(target) + ", which holds " + typeName(element));
    }

    analysis.expressionTypes[&move] = element;
    return Type::Long;
  }
  // `xs[i] :: x` moves x into an array element, destroying what was there.
  // `xs[i] :: Run()` stores a new value the same way.
  void elementMoveIn(const Stmt &s) {
    const auto destination = location(*s.target, false);
    const auto base = analysis.expressionTypes.find(s.target->args[0].get());

    if (base == analysis.expressionTypes.end() || !arrayValue(base->second) || gridValue(base->second) ||
        analysis.markupIndexed.count(s.target.get()))
      fail(s.token, "'::' into an element needs an array element, as xs[i] :: x");

    if (destination.constant) constantTarget(*s.target, s.token);

    const auto &element = destination.type;

    if (s.expr->kind == ExprKind::Name) {
      movedLocal(*s.expr, storageText(*s.target));
      movable = s.expr.get();
      const auto type = expression(*s.expr);
      movable = nullptr;

      if (type != element) aliasesOnly(s.expr->token, type, element, storageText(*s.target));
      if (type != element)
        fail(s.expr->token, "cannot move '" + s.expr->token.text + "' (" + typeName(type) + ") into " +
                                storageText(*s.target) + ", which holds " + typeName(element));
    } else
      expression(*s.expr, element);

    analysis.elementMoves.insert(&s);
  }
  // `P{ body }` runs its body on a thread of its own, which can outlive the
  // statement and the frame that started it. So the body shares nothing with
  // that frame: no locals, parameters, or `this`. It reaches shared state
  // through statics, and Scheduling checks how it does.
  Type checkDetached(const Expr &e) {
    const auto &body = *e.args[0];
    std::set<std::string> moved;

    // `P[::x]`: each must be a local of this frame that nothing else can reach.
    for (size_t i = 1; i < e.args.size(); ++i) {
      const auto &name = e.args[i]->token;
      const Local *local = nullptr;

      for (auto scope = scopes.rbegin(); scope != scopes.rend() && !local; ++scope)
        if (const auto found = scope->find(name.text); found != scope->end()) local = &found->second;

      if (!moved.insert(name.text).second) fail(name, "'" + name.text + "' is moved into this task twice");
      if (!local || local->receiver || local->scope)
        fail(name, "P[::x] moves a local variable of this function into the task, and '" + name.text +
                       "' is not one");
      if (local->borrowed)
        fail(name, "cannot move the reference parameter '" + name.text +
                       "' into a task: the caller owns that storage");
      if (local->iterating) fail(name, "cannot move the for loop variable '" + name.text + "' into a task");
      if (local->constant) fail(name, "cannot move constant '" + name.text + "' into a task");
      if (!local->initialized) fail(name, "variable '" + name.text + "' may be read before assignment");
      if (local->lent)
        fail(name, "cannot move '" + name.text +
                       "' into a task: it may only borrow its object; take ownership with :: first");
      if (!taskMovable(local->type, symbols))
        fail(name, "cannot move '" + name.text + "' (" + typeName(local->type) +
                       ") into a task: what it holds must be reachable only through it, so move channels, tasks, "
                       "collections and dynamic arrays of plain values, or owners of containers built only from "
                       "plain values");

      analysis.expressionTypes[e.args[i].get()] = local->type;
    }

    pendingTask = &body;
    pendingMoves = moved;
    const auto type = expression(body);
    auto &info = analysis.lambdas.at(&body);

    // A moved local the body never names still leaves the caller.
    for (size_t i = 1; i < e.args.size(); ++i) {
      const auto &name = e.args[i]->token;
      bool held = false;

      for (const auto &capture : info.captures) held = held || capture.token.text == name.text;

      if (!held) info.captures.push_back({FunctionAnalysis::Capture::Move, name, analysis.expressionTypes.at(e.args[i].get())});
    }

    if (!funcValue(type) || !type.signature || !type.signature->parameters.empty() ||
        type.signature->result != Type::Void)
      fail(e.token, "a task started with P{ } takes no parameters and returns nothing");

    if (info.usesThis || info.bound)
      fail(e.token, "a task started with P{ } cannot use this or its fields: the task can outlive the object; "
                    "share state through static fields instead");

    analysis.detached.insert(&e);
    analysis.expressionTypes[&e] = Type::Task;
    return Type::Task;
  }
  Type checkExpression(const Expr &e, Type expected) {
    if (e.kind == ExprKind::Detached) return checkDetached(e);
    if (e.kind == ExprKind::Move) fail(e.token, "'::x' moves a value only as xs += ::x");

    if (stoppingProperty(e)) {
      analysis.stoppingQueries.insert(&e);
      analysis.expressionTypes[&e] = Type::Bool;
      return Type::Bool;
    }

    if (threadProperty(e)) {
      static const std::map<std::string, std::string> states{{"Idle", "0"}, {"Running", "1"},
          {"WaitingForJoin", "2"}, {"WaitingForLock", "3"}, {"Starting", "4"}};
      if (const auto state = states.find(e.token.text); state != states.end())
        analysis.integerConstants[&e] = state->second;
      else {
        if (e.token.text == Tok::Status) expression(*e.args[0]->args[1], Type::Int);
        analysis.threadQueries.insert(&e);
      }
      return Type::Int;
    }
    if (e.kind == ExprKind::CompileTime) return expression(*e.args[0], expected);

    if (e.kind == ExprKind::ScopeActive) {
      analysis.scopeEffects = true;
      analysis.expressionTypes[&e] = Type::Bool;
      return Type::Bool;
    }

    if (e.kind == ExprKind::MarkupTake) {
      analysis.expressionTypes[&e] = markupType();
      return markupType();
    }

    if (e.kind == ExprKind::MacroValue) {
      scopes.emplace_back();

      for (const auto &binding : e.bindings) statement(*binding);

      const auto type = expression(*e.args[0], expected);
      scopes.pop_back();
      return type;
    }

    const TokenText &op = e.token.text;

    if (e.kind == ExprKind::Lambda) return lambdaExpression(e);
    if (e.kind == ExprKind::DuckCall || e.kind == ExprKind::DuckCheck || e.kind == ExprKind::DuckExists) return duckCall(e, expected);

    if (e.kind == ExprKind::Invoke) {
      const auto callee = expression(*e.receiver);

      if (!funcValue(callee)) fail(e.token, "only a func value can be called this way, not " + typeName(callee));

      return indirectCall(e, callee, {});
    }

    // Outside a for header a range is the array of its values.
    if (e.kind == ExprKind::Range) {
      if (expected != Type::Void && (!dynamicArray(expected) || !integral(*expected.element)))
        fail(e.token, "a range makes a dynamic array of integers, not " + typeName(expected));

      return Type::array(rangeEndpoints(e, expected == Type::Void ? expected : *expected.element), 0);
    }

    if (e.kind == ExprKind::Initializer && !recordValue(expected)) {
      Type type = expected;

      if (expected == Type::Void) type = inferLiteral(e);
      else if (!arrayValue(expected) && !collectionValue(expected))
        fail(e.token, "a { ... } literal builds a container, array, queue, stack, or pair, not " +
                          typeName(expected));

      checkLiteral(e, type);
      return type;
    }

    if (e.kind == ExprKind::Initializer) return checkRecordInitializer(e, expected);

    if (e.kind == ExprKind::Char)
      return Type::Char;

    if (e.kind == ExprKind::TypeMember) return typeLimit(e);
    if (e.kind == ExprKind::Construct && nativeMath(e.castType)) return checkNativeConstruct(e);
    if (e.kind == ExprKind::Construct) return checkConstruct(e);
    if (e.kind == ExprKind::Cast) return checkCast(e);
    if (e.kind == ExprKind::Real && decimalValue(expected)) return checkDecimalLiteral(e, expected);
    if (e.kind == ExprKind::Real) return checkFloatingLiteral(e, expected);

    // Parse magnitudes without passing through a signed host integer. A
    // negated literal is checked as a whole, including the signed minima.
    const bool negativeLiteral = e.kind == ExprKind::Unary && op == Tok::Minus &&
                                 e.args[0]->kind == ExprKind::Int;

    if (e.kind == ExprKind::Int || negativeLiteral) return checkIntegerLiteral(e, expected, negativeLiteral);

    if (e.kind == ExprKind::Null)
      return expected.depth || funcValue(expected) ? expected : Type::Pointer;

    if (e.kind == ExprKind::Bool)
      return Type::Bool;

    if (e.kind == ExprKind::Text)
      return textType(expected) ? expected : Type::String;

    if (std::string name; auto info = enumOf(e, &name)) {
      const auto index = info->find(e.token.text);

      // Day.Count, Day.Min, and Day.Max, unless a member has that name.
      if (index == info->members.size() && e.token.text == Tok::CountProperty) {
        analysis.integerConstants[&e] = std::to_string(info->members.size());
        return Type::Int;
      }

      if (index == info->members.size() && (e.token.text == Tok::Min || e.token.text == Tok::Max)) {
        analysis.enumMembers[&e] = enumExtreme(*info, name, e.token);
        Type type = Type::Enum;
        type.record = name;
        return type;
      }

      if (index == info->members.size()) {
        std::vector<std::string> members;

        for (const auto &member : info->members) members.push_back(member.text);

        fail(e.token, "unknown member '" + e.token.text + "' in enum '" + name + "'" +
                          didYouMean(e.token.text, members));
      }

      analysis.enumMembers[&e] = index;
      Type type = Type::Enum;
      type.record = name;
      return type;
    }

    if (const auto property = enumProperty(e); property != Type::Void) return property;

    if (e.kind == ExprKind::Guard && e.args[0]->kind == ExprKind::DuckCall) return checkGuardedDuckCall(e, expected);
    if (e.kind == ExprKind::Guard && e.args[0]->kind == ExprKind::Call) return checkGuardedCall(e);
    if (e.kind == ExprKind::Guard) return checkGuardedRead(e);

    if (e.kind == ExprKind::Index && pairIndex(e)) {
      // p[key] reads the value stored for key; a missing key traps.
      const auto &base = *e.args[0];
      requireComplete(base);
      const auto type = location(base).type;
      expression(*e.args[1], *type.key);
      analysis.expressionTypes[&e] = *type.element;
      return *type.element;
    }

    if (e.kind == ExprKind::Name || e.kind == ExprKind::Member)
      if (const auto function = functionValue(e); function != Type::Void) return function;

    if (e.kind == ExprKind::Member) rejectUnknownStatic(e);

    if (e.addressable()) {
      if (std::string owner; propertyOf(e, owner)) return propertyRead(e, owner);
      if (const auto member = collectionMember(e); member != Type::Void) return member;

      return location(e).type;
    }

    if (e.kind == ExprKind::Entry) fail(e.token, "key : value entries can only be added to a pair, as p += key : value");
    if (e.kind == ExprKind::Removal) fail(e.token, "-= [i] removes an element from an array or a pair");
    if (e.kind == ExprKind::Mutation) return checkMutationResult(e);

    if (e.kind == ExprKind::MoveCheck) {
      ownershipMove(*e.args[0], *e.args[1], e.token);
      return Type::Bool;
    }

    if (e.kind == ExprKind::Unary && op == Tok::Ampersand) return checkAddressOf(e);
    if (e.kind == ExprKind::Call) return checkCall(e, expected);

    auto first = expression(*e.args[0],
                            (e.kind == ExprKind::Unary && op == Tok::Minus &&
                             (numeric(expected) || arbitraryNumber(expected))) ||
                            (e.kind == ExprKind::Binary && op == Tok::Plus && managedText(expected)) ||
                            leftLiteralAdopts(e, expected)
                                ? expected
                                : e.kind == ExprKind::Binary ? nativeLiteralHint(*e.args[0], nativeMath(expected))
                                                     : Type(Type::Void));

    // Both conditional branches keep their enum type.
    if (e.kind != ExprKind::Conditional) first = decay(*e.args[0], first);

    if (funcValue(first) && e.kind == ExprKind::Binary) {
      if ((op != Tok::EqualEqual && op != Tok::NotEqual) || e.args[1]->kind != ExprKind::Null)
        fail(e.token, "a func value only compares with null, as in f != null");

      expression(*e.args[1], first);
      return Type::Bool;
    }

    if (e.kind == ExprKind::Conditional) return checkConditional(e, expected, first);

    if (e.kind == ExprKind::Unary && arbitraryNumber(first)) {
      if (op != Tok::Minus) fail(e.token, typeName(first) + " supports only arithmetic negation");

      if (first == Type::UBig || first == Type::UTiny)
        fail(e.token, "cannot negate unsigned " + typeName(first));

      return first;
    }

    if (e.kind == ExprKind::Unary && nativeMath(first)) {
      if (op != Tok::Minus) fail(e.token, "operator '" + op + "' does not apply to " + typeName(first));

      return first;
    }

    if (e.kind == ExprKind::Unary) {
      if (op == Tok::Bang)
        return truth(*e.args[0], first, e.token);

      if (op == Tok::Tilde && !integral(first))
        fail(e.token, "bitwise operators require integer operands");
      else if (!numeric(first))
        require(first, Type::Int, e.token);

      return first;
    }

    if (op == Tok::AndAnd || op == Tok::OrOr) {
      truth(*e.args[0], first, e.token);
      truth(*e.args[1], decay(*e.args[1], expression(*e.args[1])), e.token);
      return Type::Bool;
    }

    return checkBinary(e, expected, first);
  }
  // T.Min and T.Max for integer and floating types, as typed constants. For
  // float and double, Min is the lowest finite value, -Max.
  Type typeLimit(const Expr &e) {
    const auto type = e.castType;
    const std::string &member = e.token.text;

    if (!integral(type) && !floating(type))
      fail(e.token, "type '" + typeName(type) + "' has no Min or Max" +
                        (arbitraryNumber(type) ? "; its range is unbounded" : ""));

    if (member != "Min" && member != "Max")
      fail(e.token, "type '" + typeName(type) + "' has no member '" + member +
                        "'; use Min or Max");

    if (floating(type)) {
      double value = type == Type::Float ? double(std::numeric_limits<float>::max())
                                         : std::numeric_limits<double>::max();

      if (member == "Min") value = -value;

      analysis.floatingConstants[&e] = floatingConstantText(value);
      return type;
    }

    const auto width = unsigned(integerWidth(type));
    const bool isUnsigned = unsignedInteger(type);

    if (member == "Min") {
      analysis.integerConstants[&e] =
          isUnsigned ? "0" : "-" + Magnitude::powerOfTwo(width - 1).decimal();
      return type;
    }

    // All ones in the value bits: width bits unsigned, width - 1 signed.
    const auto bits = isUnsigned ? width : width - 1;
    Magnitude maximum;
    maximum.limbs.assign((bits + 31) / 32, 0xFFFFFFFFu);

    if (bits % 32) maximum.limbs.back() = (uint32_t{1} << (bits % 32)) - 1;

    analysis.integerConstants[&e] = maximum.decimal();
    return type;
  }
  // A left literal operand of big/tiny arithmetic takes the destination type
  // where it could not convert implicitly anyway: integer literals beyond 64
  // bits into big, and real literals into tiny. Integer literals into tiny keep
  // integer arithmetic, so tiny x = 1 / 3 is 0, as for double.
  static bool leftLiteralAdopts(const Expr &e, Type expected) {
    const TokenText &op = e.token.text;

    if (e.kind != ExprKind::Binary || e.args.empty() ||
        (op != Tok::Plus && op != Tok::Minus && op != Tok::Star && op != Tok::Slash && op != Tok::Percent))
      return false;

    const Expr *literal = e.args[0].get();

    if (literal->kind == ExprKind::Unary && literal->token.text == Tok::Minus) literal = literal->args[0].get();

    return (bigInteger(expected) && literal->kind == ExprKind::Int) ||
           (decimalValue(expected) && literal->kind == ExprKind::Real);
  }
  // Calendar accessors are built-ins only when no user function or container
  // has the same name, so existing programs keep their own Day or Second.
  // Bits(f) gives the IEEE bits of a float (uint32) or double (uint64), and
  // FloatFromBits and DoubleFromBits turn them back. A cast converts the value
  // instead. Built-ins under the same rule as the calendar ones.
  bool bitCall(const Expr &e, Type &type) {
    const TokenText &op = e.token.text;

    if (op != Tok::Bits && op != Tok::FloatFromBits && op != Tok::DoubleFromBits) return false;

    if (e.args.size() != 1) fail(e.token, "wrong argument count for '" + op + "'");

    analysis.bitCasts.insert(&e);

    if (op == Tok::Bits) {
      const auto value = expression(*e.args[0]);

      if (value != Type::Float && value != Type::Double)
        fail(e.args[0]->token, "Bits requires a float or double, got " + typeName(value));

      type = value == Type::Float ? Type::UInt32 : Type::UInt64;
    } else {
      type = op == Tok::FloatFromBits ? Type::Float : Type::Double;
      expression(*e.args[0], op == Tok::FloatFromBits ? Type::UInt32 : Type::UInt64);
    }

    return true;
  }
  bool calendarCall(const Expr &e, Type &type) {
    const TokenText &op = e.token.text;

    // UtcNow() reads the system clock: the current UTC date and time.
    if (op == Tok::UtcNow) {
      if (!e.args.empty()) fail(e.token, "wrong argument count for 'UtcNow'");

      analysis.calendarCalls.insert(&e);
      type = Type::DateTime;
      return true;
    }

    // Environment(name) reads an environment variable: "" when it is not set.
    if (op == Tok::Environment) {
      if (e.args.size() != 1) fail(e.token, "wrong argument count for 'Environment'");

      const auto name = expression(*e.args[0]);

      if (!managedText(name)) fail(e.args[0]->token, "Environment takes the variable's name as text, got " + typeName(name));

      analysis.calendarCalls.insert(&e);
      type = Type::String;
      return true;
    }

    // NameFromBytes(data, size) copies size bytes of UTF-8 from native memory
    // into a new name; broken sequences become U+FFFD.
    if (op == Tok::NameFromBytes) {
      if (e.args.size() != 2) fail(e.token, "wrong argument count for 'NameFromBytes'");

      const auto data = expression(*e.args[0]);

      if (!data.depth) fail(e.args[0]->token, "NameFromBytes takes a pointer to the bytes, got " + typeName(data));

      const auto size = expression(*e.args[1]);

      if (!(integral(size) && !arbitraryNumber(size) && !size.depth && integerWidth(size) <= 64))
        fail(e.args[1]->token, "NameFromBytes takes a byte count, got " + typeName(size));

      analysis.calendarCalls.insert(&e);
      type = Type::Name;
      return true;
    }

    // Sleep(seconds) pauses the calling thread; any number of seconds.
    if (op == Tok::Sleep) {
      if (e.args.size() != 1) fail(e.token, "wrong argument count for 'Sleep'");

      const auto seconds = expression(*e.args[0]);

      if (!floating(seconds) && !(integral(seconds) && !arbitraryNumber(seconds) && !seconds.depth && integerWidth(seconds) <= 64))
        fail(e.args[0]->token, "Sleep takes a number of seconds, got " + typeName(seconds));

      analysis.calendarCalls.insert(&e);
      type = Type::Void;
      return true;
    }

    const bool datePart = op == Tok::Year || op == Tok::Month || op == Tok::Day || op == Tok::DayOfWeek;
    const bool timePart = op == Tok::Hour || op == Tok::Minute || op == Tok::Second || op == Tok::Nanosecond;

    if (!datePart && !timePart && op != Tok::DateOf && op != Tok::TimeOf && op != Tok::AddDays &&
        op != Tok::DaysBetween)
      return false;

    const size_t count = op == Tok::AddDays || op == Tok::DaysBetween ? 2 : 1;

    if (e.args.size() != count) fail(e.token, "wrong argument count for '" + op + "'");

    analysis.calendarCalls.insert(&e);
    const auto value = expression(*e.args[0]);
    auto accept = [&](bool valid, const std::string &expected) {
      if (!valid)
        fail(e.args[0]->token, op + " requires " + expected + ", got " + typeName(value));
    };

    if (datePart) {
      accept(value == Type::Date || value == Type::DateTime, "a date or datetime");
      type = Type::Int;
    } else if (timePart) {
      accept(value == Type::Time || value == Type::DateTime, "a time or datetime");
      type = Type::Int;
    } else if (op == Tok::DateOf || op == Tok::TimeOf) {
      accept(value == Type::DateTime, "a datetime");
      type = op == Tok::DateOf ? Type::Date : Type::Time;
    } else if (op == Tok::AddDays) {
      accept(value == Type::Date || value == Type::DateTime, "a date or datetime");
      expression(*e.args[1], Type::Long);
      type = value;
    } else {
      accept(value == Type::Date, "a date");
      expression(*e.args[1], Type::Date);
      type = Type::Long;
    }

    return true;
  }
  bool sequence(const Stmts &statements) {
    bool terminated = false;

    for (const auto &s : statements) {
      if (terminated)
        fail(s->token, "unreachable statement");

      terminated = statement(*s);
    }

    // A local alias may use the payload directly when neither binding can
    // escape or be cleared/moved for the rest of this lexical scope.
    for (size_t i = 0; i < statements.size(); ++i) {
      const auto &s = *statements[i];

      if (s.kind != StmtKind::Let || analysis.localTypes.at(&s).role != Type::Alias ||
          analysis.expressionTypes.at(s.expr.get()).role != Type::Owner || s.expr->kind != ExprKind::Name ||
          analysis.receiverStorage.count(s.expr.get())) continue;

      bool scoped = true;

      for (size_t j = i + 1; scoped && j < statements.size(); ++j)
        scoped = borrowsOnly(*statements[j], s.name) &&
                 borrowsOnly(*statements[j], s.expr->token.text);

      if (scoped) analysis.scopedBorrows.insert(&s);
    }

    return terminated;
  }
  bool block(const Stmts &statements) {
    scopes.emplace_back();
    bool terminated = sequence(statements);

    if (!terminated) requireCompleteScopes(scopes.size() - 1);

    scopes.pop_back();
    return terminated;
  }
  // Literals, enum members, type limits, #Call(...), and # constants.
  bool constantLabel(const Expr &e) {
    if (e.kind == ExprKind::Int || e.kind == ExprKind::Bool || e.kind == ExprKind::Char || e.kind == ExprKind::Text || e.kind == ExprKind::TypeMember ||
        e.kind == ExprKind::CompileTime || analysis.enumMembers.count(&e) ||
        (e.kind == ExprKind::Member && analysis.integerConstants.count(&e)) ||
        (e.kind == ExprKind::Unary && e.token.text == Tok::Minus && e.args[0]->kind == ExprKind::Int))
      return true;

    if (const auto field = analysis.staticFields.find(&e); field != analysis.staticFields.end())
      return symbols.statics.at(field->second).constant;

    if (e.kind != ExprKind::Name) return false;

    const auto *local = findLocal(e.token);
    return local && local->constant;
  }
  // Two labels with the same key can never both be reached. Empty when the
  // value is not known until later, as with #Call(...).
  std::string labelKey(const Expr &e) {
    if (const auto number = analysis.integerConstants.find(&e); number != analysis.integerConstants.end())
      return "integer " + number->second;

    if (const auto member = analysis.enumMembers.find(&e); member != analysis.enumMembers.end())
      return "member " + std::to_string(member->second);

    if (e.kind == ExprKind::Bool || e.kind == ExprKind::Char || e.kind == ExprKind::Text) return kindName(e.kind) + (" " + e.token.text);

    if (e.kind == ExprKind::Name)
      if (const auto *local = findLocal(e.token); local && local->constantValue)
        return labelKey(*local->constantValue);

    return "";
  }
  // Each section ends control, so entry facts hold at the start of every one
  // and only breaks, plus a missing default, reach the code after the Switch.
  bool switchStatement(const Stmt &s) {
    scopes.emplace_back();
    statement(*s.initializer);
    const auto selector = analysis.localTypes.at(s.initializer.get());

    if (!integral(selector) && selector != Type::Bool && selector != Type::Char && !enumValue(selector) &&
        !managedText(selector))
      fail(s.initializer->token, "a Switch selector must be an integer, bool, char, enum, string, or name, not " +
                                     typeName(selector));

    for (const auto &binding : s.alternate) statement(*binding);

    expression(*s.target);
    const auto entry = scopes;
    loops.emplace_back();
    loops.back().depth = scopes.size();
    loops.back().isSwitch = true;
    std::map<std::string, Token> seen;
    bool hasDefault = false;

    for (const auto &section : s.body) {
      if (section->isDefault) {
        if (hasDefault) fail(section->token, "a Switch can have only one default");

        hasDefault = true;
      }

      for (const auto &label : section->labels) {
        expression(*label, selector);

        if (!constantLabel(*label))
          fail(label->token, "a case label must be a literal, enum member, type limit, #Call(...), or # constant");

        const auto key = labelKey(*label);

        if (key.empty()) continue;

        const auto inserted = seen.emplace(key, label->token);

        if (!inserted.second)
          fail(label->token, "duplicate case label; the same value is used at " + where(inserted.first->second));
      }

      scopes = entry;

      if (!block(section->body))
        fail(section->token, "this Switch section can run off its end; finish it with break, continue, or return "
                             "(Duck has no implicit fallthrough; stack labels to share a body)");
    }

    auto exits = std::move(loops.back().breaks);
    loops.pop_back();

    if (!hasDefault) exits.push_back(entry);

    const bool terminated = exits.empty();
    scopes = terminated ? entry : merge(entry, exits);

    if (terminated) analysis.terminatingLoops.insert(&s);
    else requireCompleteScopes(scopes.size() - 1);

    scopes.pop_back();
    return terminated;
  }
  bool checkMarkupSplice(const Stmt &s) {
    const auto &content = *s.alternate.front();

    // A stored markup value moves in: nothing is copied.
    if (content.expr->addressable() && storage(*content.expr) && markupValue(location(*content.expr).type)) {
      location(*s.target, false);
      analysis.markupSplices.insert(&s);
      return false;
    }

    Trial trial(*this);
    const auto type = expression(*content.expr);
    trial.end();

    if (markupValue(type)) {
      location(*s.target, false);
      expression(*content.expr);
      analysis.markupSplices.insert(&s);
      return false;
    }

    bool holdsValue = false;

    if (content.target) {
      auto owner = location(*content.target->args[0]).type;

      if (owner.depth) owner = owner.pointee();

      MemberPath field;
      holdsValue = recordValue(owner) && symbols.findField(owner.record, "value", field);
    }

    if (!holdsValue)
      fail(content.token, "markup content must be an element or a markup value, or a value for a declared "
                          "value field; got " + typeName(type));

    return statement(content);
  }
  bool checkReturn(const Stmt &s) {
    if (inferring) {
      result = expression(*s.expr);

      if (result == Type::Void) fail(s.expr->token, "a getter must produce a value");

      inferring = false;
      return true;
    }

    if (s.expr && frames.empty() && (result.role == Type::Owner || (roleInputs && result.depth == 1))) return checkTrackedReturn(s);
    if (s.expr) requireComplete(*s.expr);

    requireCompleteScopes(0);

    // `return local` moves a value with a destructor out of the function.
    if (s.expr && s.expr->kind == ExprKind::Name &&
        (collectionValue(result) || fileValue(result) || taskValue(result) || channelValue(result) ||
         (arrayValue(result) && symbols.moveOnly(result)) ||
         (recordValue(result) && symbols.destructible(result.record)))) {
      const auto *local = findLocal(s.expr->token);

      if (local && analysis.captured.count(captureKey(local->declaration)))
        fail(s.expr->token, "cannot move '" + s.expr->token.text + "' out of this function: a lambda captured it");

      if (local && !local->receiver && !local->borrowed) {
        movable = s.expr.get();
        analysis.moves.insert(&s);
      }
    }

    require(s.expr ? expression(*s.expr, result) : Type::Void, result,
            s.token);
    movable = nullptr;
    return true;
  }
  bool checkTrackedReturn(const Stmt &s) {
    // Any path can hand back a tracked reference. The caller learns which
    // kind it got from the returned handle.
    requireCompleteScopes(0);
    analysis.handleReturns.insert(&s);

    if (s.expr->kind == ExprKind::Null) {
      expression(*s.expr, result);
      return true;
    }

    if (s.expr->kind == ExprKind::Call) ownerDestination = s.expr.get();

    const auto type = expression(*s.expr);
    ownerDestination = nullptr;
    const auto *called = calledFunction(*s.expr);

    if (roleInputs) {
      probedOwns = probedOwns || (called && called->owns);
      probedLends = probedLends || (called ? called->lends : type.role != Type::Raw);
      return true;
    }

    if (type.role == Type::Raw || type.pointee() != result.pointee() ||
        (s.expr->kind != ExprKind::Call && !trackedPlace(*s.expr)))
      fail(s.token, "this function returns tracked heap references, so it cannot return " + typeName(type) +
                        "; return a tracked reference, ::owner, or null");

    return true;
  }
  bool checkIf(const Stmt &s) {
    const auto tested = expression(*s.expr);

    if (!tested.depth) require(tested, Type::Bool, s.token);

    // The branch uses the reference `if p` evaluated, unless it replaces p.
    // A local owner needs no binding: nothing else can clear it.
    const auto place = tested.role != Type::Raw ? placeKey(*s.expr) : std::string();
    const bool localOwner = tested.role == Type::Owner && s.expr->kind == ExprKind::Name &&
                            !analysis.receiverStorage.count(s.expr.get()) && !lookup(s.expr->token).lent;
    bool bound = !place.empty() && !localOwner;

    for (const auto &child : s.body) bound = bound && !writesPlace(*child, pathText(*s.expr));

    if (bound) {
      analysis.boundConditions.insert(&s);
      checks.push_back({place, &s, frames.size()});
    }

    // Each branch state is used once below, so move rather than copy: a
    // scope stack holds every visible local and an if is everywhere.
    auto before = scopes;
    bool yes = block(s.body);

    if (bound) checks.pop_back();

    auto yesState = std::move(scopes);
    scopes = before;
    bool no = block(s.alternate);
    auto noState = std::move(scopes);

    if (yes && no)
      scopes = std::move(before);
    else if (yes)
      scopes = std::move(noState);
    else if (no)
      scopes = std::move(yesState);
    else {
      std::vector<Scopes> incoming;
      incoming.reserve(2);
      incoming.push_back(std::move(yesState));
      incoming.push_back(std::move(noState));
      scopes = merge(std::move(before), incoming);
    }

    return yes && no;
  }
  // Analyzes a loop body and leaves `scopes` holding the facts at its end:
  // the merge of normal completion and every continue. Returns those states
  // and the states at each break.
  std::pair<std::vector<Scopes>, std::vector<Scopes>> loopBody(const Stmt &s, const Scopes &entry) {
    loops.emplace_back();
    loops.back().depth = scopes.size();
    const bool terminated = block(s.body);
    auto incoming = std::move(loops.back().continues);
    auto exits = std::move(loops.back().breaks);
    loops.pop_back();

    if (!terminated) incoming.push_back(std::move(scopes));

    scopes = incoming.empty() ? entry : merge(entry, incoming);
    return {std::move(incoming), std::move(exits)};
  }
  bool checkDo(const Stmt &s) {
    const auto entry = scopes;
    auto [incoming, exits] = loopBody(s, entry);

    // Without a condition only break leaves, so its facts are all that hold.
    if (s.expr) truth(*s.expr, expression(*s.expr), s.token);

    if (s.expr && !incoming.empty())
      exits.push_back(std::move(scopes));

    scopes = exits.empty() ? entry : merge(entry, exits);

    // An @end anywhere below a marked loop leaves it, so it can always finish.
    if (exits.empty() && !(s.body.size() == 1 && s.body.front()->kind == StmtKind::ScopedBody)) {
      analysis.terminatingLoops.insert(&s);
      return true;
    }

    return false;
  }
  bool checkPreconditionLoop(const Stmt &s) {
    scopes.emplace_back();

    if (s.initializer)
      statement(*s.initializer);

    if (const auto record = s.kind == StmtKind::ForEach ? enumNamed(*s.expr) : ""; !record.empty())
      bindEnumIteration(s, record);
    else if (s.kind == StmtKind::ForEach)
      bindIteration(s);
    else if (s.kind == StmtKind::RangeFor) {
      const auto type = rangeEndpoints(*s.expr, Type::Void);
      analysis.expressionTypes[s.expr.get()] = type;
      analysis.localTypes[&s] = type;
      auto name = s.token;
      name.text = s.name;
      bind(name, {type, false});
    } else if (s.expr)
      truth(*s.expr, expression(*s.expr), s.token);

    auto entry = scopes;
    // Still type-check an unreachable step, using conservative entry facts.
    loopBody(s, entry);

    if (s.step)
      statement(*s.step);

    scopes = std::move(entry); // A precondition loop can execute zero times.
    requireCompleteScopes(scopes.size() - 1);
    scopes.pop_back();

    if (s.kind == StmtKind::ForEach && !analysis.enumLoops.count(&s)) iterations.pop_back();

    return false;
  }
  void checkLocalDeclaration(const Stmt &s) {
    symbols.validateType(s.type, s.token);
    // Inspect the initializer before choosing between raw storage and an alias.
    const bool inferredFunc = funcValue(s.type) && !s.type.signature;
    const Type hint = declarationHint(s, inferredFunc);

    // A fresh inferred local receives a call's result as it comes.
    if (s.kind == StmtKind::Own || (s.kind == StmtKind::Let && s.type == Type::Void && s.expr && s.expr->kind == ExprKind::Call))
      ownerDestination = s.expr.get();

    PartSet missing = 0;
    bool lent = false;

    if (!s.expr && s.kind == StmtKind::Own && recordValue(s.type.pointee())) {
      missing = defaultMissing(s.type.pointee().record);

      if (missing) incomplete(s.token, s.type.pointee().record, missing);
    } else if (!s.expr && recordValue(s.type))
      missing = defaultMissing(s.type.record);

    if (s.kind == StmtKind::Let && s.expr && recordValue(s.expr->castType)) incompleteAllowed = s.expr.get();

    incompleteMissing = 0;

    if (s.kind == StmtKind::Let && s.expr && s.expr->kind == ExprKind::Lambda) scopedLambda = s.expr.get();

    scopedLambdaBorrowed = false;
    // `r :: xs[i]` with a move-only element moves it out, leaving the
    // element's default; a copyable element still gives a new heap copy.
    const bool fromElement = s.kind == StmtKind::Own && s.type == Type::Void && s.expr &&
                             s.expr->kind == ExprKind::Index;
    bool elementMove = false;

    if (fromElement) {
      ownerDestination = nullptr;
      movable = s.expr.get();
    }

    auto type = s.expr ? expression(*s.expr, hint) : s.type;
    movable = nullptr;

    if (fromElement && movesOnly(type)) {
      const auto place = location(*s.expr, false);
      const auto base = analysis.expressionTypes.find(s.expr->args[0].get());

      if (base == analysis.expressionTypes.end() || !arrayValue(base->second) || gridValue(base->second))
        fail(s.token, "'" + s.name + " :: ...' moves out of an array element, as r :: xs[i]");
      if (place.constant) constantTarget(*s.expr, s.token);

      elementMove = true;
      analysis.elementMoves.insert(&s);
    }

    scopedLambda = nullptr;
    const bool keepsFrame = scopedLambdaBorrowed;
    scopedLambdaBorrowed = false;

    if (inferredFunc && !funcValue(type)) fail(s.token, "func local '" + s.name + "' needs a func value, not " + typeName(type));
    if (incompleteAllowed) missing = incompleteMissing;

    incompleteAllowed = nullptr;
    ownerDestination = nullptr;

    if (!elementMove) resolveLocalRole(s, type, lent);

    if (type == Type::Void)
      fail(s.token, "locals currently support only values, not void");

    if (s.type != Type::Void && !inferredFunc) {
      auto declared = s.type;
      declared.role = type.role;
      require(type, declared, s.token);
    }

    analysis.localTypes[&s] = type;
    auto name = s.token;
    name.text = s.name;
    // A fixed array without an initializer gives each element its
    // default, which must not need running code.
    Type leaf = type;

    while (fixedArray(leaf)) leaf = *leaf.element;

    if (fixedArray(type) && !s.expr && recordValue(leaf) && symbols.runtimeDefaults(leaf.record))
      fail(s.token, "'" + s.name + "' cannot default its elements: '" + leaf.record +
                        "' is built at run time (constructors or computed defaults); use a dynamic array (" +
                        leaf.record + " []) and add elements to it");

    bind(name, {type, s.constant,
                s.kind == StmtKind::Own || s.expr != nullptr || recordValue(type) || collectionValue(type) ||
                    fileValue(type) || taskValue(type) || channelValue(type) || arrayValue(type)});

    if (s.kind == StmtKind::Own && s.type == Type::Void && method && !scopes.empty())
      if (const auto field = scopes.front().find(s.name);
          field != scopes.front().end() && field->second.receiver && field->second.type.role == Type::Owner)
        fail(s.token, "'" + s.name + "' is an owning field; write this." + s.name + " :: ... to move into it");

    auto &bound = scopes.back().edit().at(name.text);
    bound.mayMiss = bound.mustMiss = missing;
    bound.lent = lent;
    bound.declaration = name;
    bound.callOnly = keepsFrame;
    bound.constantValue = s.constant ? s.expr.get() : nullptr;
  }
  Type declarationHint(const Stmt &s, bool inferredFunc) {
    Type hint = s.type;

    if (inferredFunc) {
      if (!s.expr) fail(s.token, "func local '" + s.name + "' needs an initializer or a signature, as in func int() " + s.name);

      hint = Type::Void;
    }

    if (s.expr && s.type.depth && s.expr->kind != ExprKind::Null) {
      const bool literal = s.expr->kind == ExprKind::Int || s.expr->kind == ExprKind::Real ||
          (s.expr->kind == ExprKind::Unary && s.expr->token.text == Tok::Minus && s.expr->args[0]->kind == ExprKind::Int);
      hint = (literal && numeric(s.type.pointee())) || s.expr->kind == ExprKind::Initializer
                 ? s.type.pointee() : Type(Type::Void);
    }

    return hint;
  }
  void resolveLocalRole(const Stmt &s, Type &type, bool &lent) {
    if (s.kind == StmtKind::Let && s.type.depth && heapValue(s.type.pointee()) && heapValue(type)) {
      convert(*s.expr, type, s.type.pointee());
      type = s.type;
      type.role = Type::Owner;
    } else if (s.kind == StmtKind::Own) {
      if (s.expr && type.depth) {
        if (type.role != Type::Owner || !ownerSource(*s.expr))
          fail(s.token, "ownership transfer requires a mutable owning source");

        requireOwningResult(*s.expr, s.token);
      } else if (s.expr) {
        if (!heapValue(type))
          fail(s.token, "heap allocation requires a scalar or container value");

        type = type.pointerTo();
      }

      type.role = Type::Owner;
    } else if (type.role != Type::Raw && s.expr->kind == ExprKind::Call) {
      // Consumes an owning result and keeps a borrowed one as an alias.
      const auto *called = calledFunction(*s.expr);
      lent = called && called->lends;
    } else if (type.role != Type::Raw) {
      if (!trackedPlace(*s.expr)) fail(s.token, "tracked aliases require a named source");

      type.role = Type::Alias;
    } else if (s.expr && s.type.depth) {
      convert(*s.expr, type, s.type);
      type = s.type;
    }
  }
  bool checkAssignment(const Stmt &s) {
    // `?a[i] = v` assigns only when the element exists.
    const auto &target = s.target->kind == ExprKind::Guard ? *s.target->args[0] : *s.target;

    if (target.kind == ExprKind::Member) rejectUnknownStatic(target);

    requireComplete(target);
    std::string owner;
    auto local = propertyOf(target, owner) ? Local{propertyWrite(target, owner, s.kind != StmtKind::Assign), false}
                                           : location(target, s.kind != StmtKind::Assign);

    if (&target != s.target.get() && target.kind != ExprKind::Index && !analysis.scopedPlaces.count(&target))
      fail(s.token, "'?' guards an index such as ?a[i], a method call such as ?p.Foo(), a duck call such as ?e..Foo(), or a scoped variable");

    if (&target != s.target.get()) analysis.expressionTypes[s.target.get()] = local.type;
    if (local.constant) constantTarget(target, s.token);

    // Replacing a collection, or storing a new grid cell, changes its length.
    if (s.kind == StmtKind::Assign && (arrayValue(local.type) || collectionValue(local.type)))
      removesCurrent(target, local.type, Tok::Assign, nullptr, s.token);

    if (std::vector<const Expr *> coordinates; &target == s.target.get() && target.kind == ExprKind::Index)
      if (const auto *grid = gridAccess(target, coordinates))
        removesCurrent(*grid, location(*grid).type, Tok::CellAssign, nullptr, s.token);

    if (local.type.role != Type::Raw) {
      if (s.kind != StmtKind::Assign) fail(s.token, "tracked binding requires null or an alias assignment");

      auto source = expression(*s.expr);

      if (s.expr->kind != ExprKind::Null && (local.type.role != Type::Alias || !trackedPlace(*s.expr)))
        fail(s.token, "tracked binding requires null or an alias assignment");

      if (s.expr->kind != ExprKind::Null && (source.role == Type::Raw ||
          (source.pointee() != local.type.pointee() && !upcast(*s.expr, source, local.type))))
        fail(s.token, "incompatible tracked alias source");

      return false;
    }

    if ((arrayValue(local.type) || collectionValue(local.type)) && s.kind != StmtKind::Assign) {
      collectionMutation(target, local.type, assignmentOperator(s.kind), s.expr.get(), s.token);
      return false;
    }

    if (channelValue(local.type)) {
      if (s.kind != StmtKind::PlusAssign)
        fail(s.token, "a channel can only be sent to, with ch += value or ch.Send(value); it cannot be replaced");

      requireChannelElement(local.type, s.token);
      const auto given = expression(*s.expr, *local.type.element);
      convert(*s.expr, given, *local.type.element);
      analysis.channelSends.insert(&s);
      return false;
    }

    const bool bitwise = s.kind == StmtKind::AmpersandAssign || s.kind == StmtKind::PipeAssign || s.kind == StmtKind::CaretAssign ||
                         s.kind == StmtKind::ShiftLeftAssign || s.kind == StmtKind::ShiftRightAssign;

    if (bitwise && !integral(local.type))
      fail(s.token, "bitwise operators require integer operands");

    const bool arbitraryArithmetic =
        arbitraryNumber(local.type) &&
        (s.kind == StmtKind::PlusAssign || s.kind == StmtKind::MinusAssign || s.kind == StmtKind::StarAssign || s.kind == StmtKind::SlashAssign ||
         s.kind == StmtKind::Increment || s.kind == StmtKind::Decrement || (s.kind == StmtKind::PercentAssign && bigInteger(local.type)));

    const bool nativeCompound = s.kind != StmtKind::Assign && nativeMath(local.type);

    if (nativeCompound) {
      if (s.kind != StmtKind::PlusAssign && s.kind != StmtKind::MinusAssign && s.kind != StmtKind::StarAssign && s.kind != StmtKind::SlashAssign)
        fail(s.token, "'" + std::string(kindName(s.kind)) + "' does not apply to " + typeName(local.type));

      const auto right = decay(*s.expr, expression(*s.expr, nativeLiteralHint(*s.expr, nativeMath(local.type))));

      if (nativeOperation(compoundOperator(s.kind), s.token, local.type, right, nullptr, *s.expr) != local.type)
        fail(s.token, "'" + std::string(kindName(s.kind)) + "' must leave " + typeName(local.type) + " the same type");
    } else if (s.kind != StmtKind::Assign && !(s.kind == StmtKind::PlusAssign && managedText(local.type)) && !arbitraryArithmetic &&
               (!numeric(local.type) || (s.kind == StmtKind::PercentAssign && !integral(local.type))))
      require(local.type, Type::Int, s.token);

    if (s.expr && !nativeCompound) {
      if (s.kind == StmtKind::ShiftLeftAssign || s.kind == StmtKind::ShiftRightAssign) {
        if (!integral(expression(*s.expr)))
          fail(s.expr->token, "bitwise operators require integer operands");
      } else
        expression(*s.expr, local.type);
    }

    if (s.target->kind == ExprKind::Name && !analysis.staticFields.count(s.target.get()) &&
        !analysis.properties.count(s.target.get()))
      editLocal(s.target->token).initialized = true;

    return false;
  }
  bool statement(const Stmt &s) {
    if (s.kind == StmtKind::Parallel) {
      analysis.parallelGroups.insert(&s);
      for (const auto &branch : s.labels) {
        scopedLambda = branch.get();
        const auto type = expression(*branch);
        scopedLambda = nullptr;
        scopedLambdaBorrowed = false;
        if (!funcValue(type) || !type.signature || !type.signature->parameters.empty())
          fail(branch->token, "P requires a callable with zero parameters");
      }
      return false;
    }
    if (s.kind == StmtKind::Block || s.kind == StmtKind::Ordered)
      return block(s.body);

    if (s.kind == StmtKind::Switch) return switchStatement(s);

    if (s.kind == StmtKind::ScopeStart || s.kind == StmtKind::ScopeEnd) {
      analysis.scopeEffects = true;
      analysis.endsScope = analysis.endsScope || s.kind == StmtKind::ScopeEnd;
      return false;
    }

    if (s.kind == StmtKind::ScopedBody) {
      analysis.scopeEffects = true;
      return block(s.body);
    }

    if (s.kind == StmtKind::MarkupAdd) {
      location(*s.target, false);
      expression(*s.expr);
      return false;
    }

    if (s.kind == StmtKind::MarkupSplice) return checkMarkupSplice(s);

    if (s.kind == StmtKind::Break) {
      if (loops.empty())
        fail(s.token, "break requires an enclosing loop or Switch");

      requireCompleteScopes(loops.back().depth);
      loops.back().breaks.push_back(scopes);
      return true;
    }

    if (s.kind == StmtKind::Continue) {
      auto *loop = enclosingLoop();

      if (!loop)
        fail(s.token, "continue requires an enclosing loop");

      requireCompleteScopes(loop->depth);
      loop->continues.push_back(scopes);
      return true;
    }

    if (s.kind == StmtKind::ReturnOwner) {
      requireCompleteScopes(0);

      if (!s.expr || s.expr->kind != ExprKind::Name || lookup(s.expr->token).constant ||
          expression(*s.expr) != result)
        fail(s.token, "return :: requires a mutable owning local of the declared type");

      return true;
    }

    if (s.kind == StmtKind::Return) return checkReturn(s);

    if (s.kind == StmtKind::MoveInto && s.target->kind == ExprKind::Index) {
      elementMoveIn(s);
      return false;
    }

    if (s.kind == StmtKind::MoveInto) {
      ownershipMove(*s.target, *s.expr, s.token);
      return false;
    }

    if (s.kind == StmtKind::If) return checkIf(s);
    if (s.kind == StmtKind::Do) return checkDo(s);
    if (s.kind == StmtKind::While || s.kind == StmtKind::For || s.kind == StmtKind::ForEach || s.kind == StmtKind::RangeFor) return checkPreconditionLoop(s);

    if (s.kind == StmtKind::Let || s.kind == StmtKind::Own) {
      checkLocalDeclaration(s);
    } else if (s.kind == StmtKind::Expr) {
      expression(*s.expr);

      if (analysis.nativeMethods.count(s.expr.get()) && !analysis.nativeInPlace.count(s.expr.get()))
        fail(s.expr->token, "'" + s.expr->token.text + "()' returns a new value and changes nothing; use its result");
    }
    else {
      return checkAssignment(s);
    }

    return false;
  }

public:
  Analyzer(const Symbols &symbols, Type result)
      : symbols(symbols), result(result) {}
  // What is known so far, also after a failure.
  FunctionAnalysis found() { return std::move(analysis); }
  void noteNames(std::vector<NameUse> *into) { noted = into; }
  void shareFields(AnalysisContext *context) { shared = context ? context->shared.get() : nullptr; }
  // What the function's returns can hand back, as far as is known so far: a
  // body that does not analyze yet is reported by its real analysis later.
  std::pair<bool, bool> probeReturns(const Function &function, std::set<const Signature *> &inputs) {
    roleInputs = &inputs;

    try {
      run(function);
    } catch (const std::runtime_error &) {
    }

    return {probedOwns, probedLends};
  }
  // The type an untyped getter's expression produces, or Void while it
  // reads another property whose type is not known yet.
  Type inferGetter(const Function &getter, const std::string *&dependency) {
    inferring = true;

    try {
      run(getter);
    } catch (const PendingProperty &pending) {
      dependency = &pending.key;
      return Type::Void;
    }

    return result;
  }
  // The LLVM constant for a static field initializer. Only literals, type
  // limits, and enum members of the field's type are compile-time constants.
  // Type-checks an initializer in its container's scope, without locals or
  // fields. Returns its LLVM constant, or nothing when it must be evaluated
  // at run time; an empty string is a string/name literal.
  std::optional<std::string> constant(const std::string &qualified, const Expr &e, Type type,
                                      Usings visible = nullptr) {
    container = qualified.substr(0, qualified.rfind('.'));
    usings = std::move(visible);
    initializerScope = true;
    scopes.emplace_back();

    // A lambda default is built at run time, and analyzed with its generated method.
    if (e.kind == ExprKind::Lambda) return std::nullopt;

    expression(e, type);

    if (bigInteger(type) || recordValue(type)) return std::nullopt;
    // A string or name literal; lowering emits it as immortal constant storage.
    if (e.kind == ExprKind::Text && managedText(type)) return "";

    const bool converted = analysis.conversions.count(&e) != 0;
    auto encode = [](double value) {
      return floatingConstantText(value);
    };

    if (e.kind == ExprKind::Bool) return e.token.text;
    if (e.kind == ExprKind::Null) return "null";

    if (auto member = analysis.enumMembers.find(&e); member != analysis.enumMembers.end() && !converted)
      return std::to_string(member->second);

    if (auto integer = analysis.integerConstants.find(&e); integer != analysis.integerConstants.end()) {
      if (!converted || integral(type)) return integer->second;

      if (floating(type)) {
        const auto value = std::stold(integer->second);
        return encode(type == Type::Float ? double(float(value)) : double(value));
      }
    }

    if (auto real = analysis.floatingConstants.find(&e); real != analysis.floatingConstants.end() && !converted)
      return real->second;

    // A negated floating literal: flip the sign bit of the encoded value.
    if (e.kind == ExprKind::Unary && e.token.text == Tok::Minus && !converted) {
      auto real = analysis.floatingConstants.find(e.args[0].get());

      if (real != analysis.floatingConstants.end()) {
        auto bits = std::stoull(real->second.substr(2), nullptr, 16) ^ (uint64_t(1) << 63);
        double value = 0;
        std::memcpy(&value, &bits, sizeof(bits));
        return encode(value);
      }
    }

    return std::nullopt;
  }
  FunctionAnalysis run(const Function &function) {
    usings = function.usings;
    auto dot = function.name.text.rfind('.');

    if (dot != std::string::npos)
      container = function.name.text.substr(0, dot);

    scopes.emplace_back();
    method = function.method;

    if (!function.initializes.empty()) {
      initializing = function.initializes;
      initializationTarget = function.body.front()->target.get();
    }

    if (method && !function.generated) {
      bindVisibleFields();
      scopes.emplace_back();
    }

    if (function.generated && method && !function.body.empty() && function.body.front()->expr &&
        function.body.front()->expr->kind == ExprKind::Lambda)
      memberLambdaSite = function.body.front()->expr.get();

    symbols.validateType(result, function.name);

    for (const auto &parameter : function.params) {
      symbols.validateType(parameter.type, parameter.name);
      bind(parameter.name, {parameter.type, false, true, method && &parameter == &function.params.front(),
                            parameter.reference});
    }

    if (!function.nativeSymbol.empty())
      return std::move(analysis);

    const bool terminated = sequence(function.body);

    if (!terminated) requireCompleteScopes(0);

    if (!terminated && result != Type::Void)
      fail(function.name, "not all paths return a value");

    return std::move(analysis);
  }
};
} // namespace
FunctionAnalysis analyzeFunction(const Function &function, const Symbols &symbols, AnalysisContext *context, FunctionAnalysis *partial,
                                 std::vector<NameUse> *names) {
  Analyzer analyzer(symbols, function.result);
  analyzer.noteNames(names);
  analyzer.shareFields(context);

  try {
    return analyzer.run(function);
  } catch (...) {
    if (partial) *partial = analyzer.found();

    throw;
  }
}
void resolveProperties(Symbols &symbols, const std::vector<const Program *> &programs,
                       const std::vector<Symbols *> &tables) {
  std::vector<const Function *> accessors;

  for (const auto *program : programs)
    for (const auto &f : *program)
      if (f.method && !propertyName(f.name.text).empty()) accessors.push_back(&f);

  auto update = [&](const Function &f) {
    for (auto *table : tables)
      if (auto found = table->find(f.name.text); found != table->end()) {
        found->second.result = f.result;
        found->second.parameters = f.params;
        found->second.inferred = false;
      }
  };

  // Retry a blocked getter only when the property it read gets its type.
  // A forward chain thus takes two visits per getter instead of a full
  // pass over the remaining getters for each link in the chain.
  std::vector<const Function *> pending;
  std::map<std::string, std::vector<const Function *>> readers;
  for (const auto *f : accessors)
    if (f->inferred && memberName(f->name.text)[0] == 'g') pending.push_back(f);

  AnalysisContext context;
  for (size_t next = 0; next < pending.size(); ++next) {
    const auto *f = pending[next];
    const std::string *dependency = nullptr;
    Analyzer analyzer(symbols, Type::Void);
    analyzer.shareFields(&context);
    const auto type = analyzer.inferGetter(*f, dependency);
    if (type == Type::Void) {
      if (dependency) readers[*dependency].push_back(f);
      continue;
    }

    f->result = type;
    f->inferred = false;
    update(*f);
    if (const auto waiting = readers.find(f->name.text); waiting != readers.end())
      pending.insert(pending.end(), waiting->second.begin(), waiting->second.end());
  }
  for (auto it = accessors.rbegin(); it != accessors.rend(); ++it) {
    const auto &f = **it;
    if (!f.inferred || memberName(f.name.text)[0] != 'g') continue;
    const auto waiting = propertyName(f.name.text);
    fail(f.name, "cannot infer the type of property '" + waiting +
                     "': its getter reads a property whose type is not known yet; declare one of them "
                     "with a type, as in int " + waiting + ": ...");
  }

  // An untyped setter takes its container's getter's type; a typed one
  // must agree with it.
  for (const auto *f : accessors) {
    if (memberName(f->name.text)[0] != 's') continue;

    const auto record = f->name.text.substr(0, f->name.text.rfind('.'));
    const auto property = propertyName(f->name.text);
    const auto getter = symbols.find(getterKey(record, property));
    auto &value = f->params.back();

    if (f->inferred) {
      if (getter == symbols.end())
        fail(f->name, "setter of property '" + property + "' needs a type, as in int " + property +
                          ": ..., because '" + record + "' declares no getter for it");

      value.type = getter->second.result;
      f->inferred = false;
      update(*f);
    } else if (getter != symbols.end() && getter->second.result != value.type)
      fail(f->name, "the getter and setter of property '" + property + "' disagree on its type: " +
                        typeName(getter->second.result) + " and " + typeName(value.type));
  }

  // A property may share its name only with a protected field of its own
  // container, which it then exposes.
  for (const auto *f : accessors) {
    const auto record = f->name.text.substr(0, f->name.text.rfind('.'));
    const auto property = propertyName(f->name.text);

    for (const auto &field : symbols.records.at(record).fields)
      if (!field.parentView && field.name.text == property && !field.protectedAccess)
        fail(f->name, "property '" + property + "' has the name of a public field of '" + record +
                          "'; a property may only share its name with a protected field it exposes");

    if (symbols.count(methodKey(record, property)))
      fail(f->name, "property '" + property + "' has the name of a method of '" + record + "'");
  }
}
void resolveReturnRoles(Symbols &symbols, const std::vector<const Program *> &programs,
                        const std::vector<Symbols *> &tables) {
  std::vector<const Function *> candidates;

  for (const auto *program : programs)
    for (const auto &f : *program)
      if (f.nativeSymbol.empty() && f.result.depth == 1 && heapValue(f.result.pointee()) &&
          propertyName(f.name.text).empty())
        candidates.push_back(&f);

  auto update = [&](const Function &f, bool owns, bool lends) {
    if (owns || lends) f.result.role = Type::Owner;

    for (auto *table : tables)
      if (auto found = table->find(f.name.text); found != table->end()) {
        found->second.result = f.result;
        found->second.owns = owns;
        found->second.lends = lends;
      }
  };

  for (const auto *f : candidates)
    if (f->result.role == Type::Owner) update(*f, true, false);

  // A return may forward another function's result. Each signature can
  // gain ownership and lending once each. Revisit only callers that read
  // it, including probes that failed before reaching all their returns.
  std::map<const Signature *, std::set<size_t>> readers;
  std::vector<size_t> pending;
  std::vector<char> queued(candidates.size(), 1);
  for (size_t i = 0; i < candidates.size(); ++i) pending.push_back(i);

  AnalysisContext context;
  for (size_t next = 0; next < pending.size(); ++next) {
    const auto i = pending[next];
    queued[i] = 0;
    const auto *f = candidates[i];
    const auto &known = symbols.at(f->name.text);
    std::set<const Signature *> inputs;
    Analyzer analyzer(symbols, f->result);
    analyzer.shareFields(&context);
    const auto [owns, lends] = analyzer.probeReturns(*f, inputs);
    for (const auto *input : inputs) readers[input].insert(i);

    const bool allOwns = known.owns || owns, allLends = known.lends || lends;
    if (allOwns == known.owns && allLends == known.lends) continue;

    update(*f, allOwns, allLends);
    if (const auto affected = readers.find(&known); affected != readers.end())
      for (const auto caller : affected->second)
        if (!queued[caller]) {
          queued[caller] = 1;
          pending.push_back(caller);
        }
  }
}
static std::optional<std::string> constantOf(Symbols &symbols, const std::string &qualified, const Expr &e, const Type &type,
                                             const Usings &usings) {
  Analyzer analyzer(symbols, Type::Void);

  if (!symbols.constants) return analyzer.constant(qualified, e, type, usings);

  auto &kept = symbols.constants->all[&e];
  analyzer.noteNames(&kept.names);
  auto value = analyzer.constant(qualified, e, type, usings);
  kept.analysis = analyzer.found();
  return value;
}
void resolveFieldDefaults(Symbols &symbols) {
  for (auto &[name, record] : symbols.records)
    for (auto &field : record.fields)
      if (field.initializer && (field.type.role == Type::Owner || markupValue(field.type))) {
        // Allocated at run time; analyzed with its generated method.
        field.runtimeDefault = true;
      } else if (field.initializer) {
        auto value = constantOf(symbols, name + "." + field.name.text, *field.initializer, field.type, field.usings);
        field.runtimeDefault = !value;

        if (value) field.initialValue = *value;
      }
}
void resolveStaticInitializers(Symbols &symbols) {
  for (auto &[name, info] : symbols.statics) {
    if (info.imported) continue;

    if (!info.initializer) {
      info.value = info.type.role == Type::Owner ? "null" : "zeroinitializer";
      info.runtime = recordValue(info.type) && symbols.runtimeDefaults(info.type.record);
      continue;
    }

    // An owner starts null, and its object is built before Main.
    if (info.type.role == Type::Owner) {
      info.value = "null";
      info.runtime = true;
      continue;
    }

    auto value = constantOf(symbols, name, *info.initializer, info.type, info.usings);
    info.runtime = !value;

    if (value) info.value = *value;
  }
}
namespace {
std::unique_ptr<Expr> clone(const Expr &e) {
  auto copy = std::make_unique<Expr>();
  copy->token = e.token;
  copy->kind = e.kind;
  copy->castType = e.castType;
  copy->lambda = e.lambda;

  for (const auto &binding : e.bindings) {
    auto local = std::make_unique<Stmt>();
    local->token = binding->token;
    local->kind = binding->kind;
    local->name = binding->name;
    local->type = binding->type;
    local->constant = binding->constant;
    local->expr = clone(*binding->expr);
    copy->bindings.push_back(std::move(local));
  }

  for (const auto &arg : e.args) copy->args.push_back(clone(*arg));
  if (e.receiver) copy->receiver = clone(*e.receiver);

  return copy;
}
// `target = value` as the generated function's whole body.
Function assignment(Token name, std::vector<Parameter> params, std::unique_ptr<Expr> target,
                    std::unique_ptr<Expr> value) {
  Function f{name, Type::Void, std::move(params), {}, false, {}};
  auto s = std::make_unique<Stmt>();
  s->token = value->token;
  s->kind = StmtKind::Assign;
  s->target = std::move(target);
  s->expr = std::move(value);
  f.body.push_back(std::move(s));
  f.generated = true;
  return f;
}
} // namespace
std::vector<Function> generateInitializers(Symbols &symbols, Symbols &declarations) {
  std::vector<Function> generated;

  for (const auto &[name, record] : symbols.records)
    for (const auto &field : record.fields) {
      if (!field.runtimeDefault) continue;

      // A method whose receiver, $self, cannot be named by the default itself.
      Token self = field.name, key = field.name;
      self.text = Tok::Self;
      key.text = defaultKey(name, field.name.text);
      Type type = Type::Record;
      type.record = name;
      std::vector<Parameter> params{{self, type, true}};
      Signature signature{Type::Void, params, "", key, {}, true, false};
      symbols.emplace(key.text, signature);

      if (record.imported) {
        declarations.emplace(key.text, signature);
        continue;
      }

      auto target = std::make_unique<Expr>();
      target->kind = ExprKind::Member;
      target->token = field.name;
      auto receiver = std::make_unique<Expr>();
      receiver->kind = ExprKind::Name;
      receiver->token = self;
      target->args.push_back(std::move(receiver));
      generated.push_back(assignment(key, params, std::move(target), clone(*field.initializer)));

      if (field.type.role == Type::Owner) generated.back().body.front()->kind = StmtKind::MoveInto;

      generated.back().method = true;
      generated.back().usings = field.usings;
    }

  for (const auto &[name, info] : symbols.statics) {
    if (info.imported || !info.runtime) continue;

    Token key = info.declaration;
    key.text = name + "$eval";
    symbols.emplace(key.text, Signature{Type::Void, {}, "", key, {}, false, false});
    // The bare name resolves to this static from its container's scope.
    auto target = std::make_unique<Expr>();
    target->kind = ExprKind::Name;
    target->token = info.declaration;
    target->token.text = name.substr(name.rfind('.') + 1);
    std::unique_ptr<Expr> value;

    if (info.initializer) value = clone(*info.initializer);
    else {
      // A container whose defaults run at construction: default-construct it.
      value = std::make_unique<Expr>();
      value->kind = ExprKind::Call;
      value->token = info.declaration;
      value->token.text = info.type.record;
    }

    generated.push_back(assignment(key, {}, std::move(target), std::move(value)));

    if (info.type.role == Type::Owner) generated.back().body.front()->kind = StmtKind::MoveInto;

    generated.back().initializes = name;
    generated.back().usings = info.usings;
  }

  // A static whose storage owns something is destroyed at exit; codegen
  // gives the empty body its one job.
  for (const auto &[name, info] : symbols.statics) {
    if (info.imported || !info.scope.empty() || info.constant || !symbols.finalized(info.type)) continue;

    Token key = info.declaration;
    key.text = name + "$fini";
    symbols.emplace(key.text, Signature{Type::Void, {}, "", key, {}, false, false});
    Function f{key, Type::Void, {}, {}, false, {}};
    f.generated = true;
    f.finalizes = name;
    f.usings = info.usings;
    generated.push_back(std::move(f));
  }

  return generated;
}
} // namespace duck
