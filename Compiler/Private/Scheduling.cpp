#include "Pipeline.h"
#include "Timing.h"
#include "Workers.h"
#include <cmath>
#include <exception>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <utility>

namespace duck {
ResourceRoot localResourceRoot(std::string id) {
  // Never shrinks: a set's elements stay put as it grows, and a walk numbers
  // its locals from 0, so the same few ids recur across functions.
  static std::mutex lock;
  static std::unordered_set<std::string> ids;
  std::lock_guard<std::mutex> guard(lock);
  return ResourceRoot(*ids.insert(std::move(id)).first);
}

namespace {
// A function key as the program spells it: `Body.$Step` is `Body.Step`.
std::string functionName(const std::string &key) {
  std::string name = key;

  for (size_t at = name.find(".$"); at != std::string::npos; at = name.find(".$", at)) name.erase(at + 1, 1);

  return "'" + name + "'";
}
} // namespace

std::string explainUnsafe(const UnsafeCause &first, const std::string &firstSubject, const EffectTable &table) {
  static constexpr size_t MaxSteps = 16;
  std::string text, subject = firstSubject;
  bool sharing = false; // Whether to say what workers may share.
  std::vector<const UnsafeCause *> seen; // A recursive group's causes can lead back around.

  // A call's next step is the callee's own cause: its effects' one, or why it is not thread safe.
  auto callee = [&](const UnsafeCause &c, bool effects) -> const UnsafeCause * {
    const auto found = table.find(*c.name);
    if (found == table.end()) return nullptr;
    const auto &next = effects ? found->second.cause : found->second.unsafe;
    return next ? &next : nullptr;
  };

  for (const UnsafeCause *c = &first; c && c->kind != UnsafeCause::None && seen.size() < MaxSteps;) {
    seen.push_back(c);
    const auto at = " at " + where(*c->where);
    const auto type = c->type ? "'" + typeName(*c->type) + "'" : std::string("value");
    const auto name = c->name ? "'" + *c->name + "'" : std::string();
    const UnsafeCause *next = nullptr;
    std::string step;

    switch (c->kind) {
    case UnsafeCause::None: break;
    case UnsafeCause::Calls:
      step = subject + " calls " + functionName(*c->name) + at;
      next = callee(*c, true);
      if (!next) step += ", whose effects the compiler cannot track";
      break;
    case UnsafeCause::UnsafeCall:
      step = subject + " calls " + functionName(*c->name) + at + ", which cannot run on a worker";
      next = callee(*c, false);
      break;
    case UnsafeCause::OpaqueCall:
      step = subject + " calls " + functionName(*c->name) + at + ", whose body the compiler cannot see";
      break;
    case UnsafeCause::UntrackedStorage:
      step = !c->name ? subject + " accesses storage" + at +
                                   " that the compiler cannot track (through a pointer, a property, a guard or a computed place)"
                             : subject + " captures " + name + at + ", which the compiler cannot track";
      break;
    case UnsafeCause::SharedValue:
      step = !c->name ? subject + " uses a " + type + at : subject + " captures " + name + ", a " + type + "," + at;
      sharing = true;
      break;
    case UnsafeCause::CleanupWrite:
      step = !c->name ? subject + " overwrites a " + type + at + ", which runs cleanup code"
                             : subject + " declares " + name + " as a " + type + at + ", which runs cleanup code";
      break;
    case UnsafeCause::IndirectCall:
      step = subject + " calls a func value" + at + ", whose target the compiler cannot know";
      break;
    case UnsafeCause::Unanalyzed:
      step = subject + " uses an expression" + at + " that the scheduler cannot analyze";
      break;
    case UnsafeCause::PointerReceiver:
      step = subject + " changes a pointer's target in place" + at;
      break;
    case UnsafeCause::RuntimeDefaults:
      step = (!c->name ? subject + " constructs a " + type : subject + " declares " + name + " as a " + type) + at +
             ", whose field defaults run code";
      break;
    case UnsafeCause::UnresolvedCall:
      step = subject + " makes a method call" + at + " that the compiler could not resolve";
      break;
    case UnsafeCause::Overridable:
      step = subject + " calls " + functionName(*c->name) + at +
             " through a reference, so a derived container's override may run instead";
      break;
    case UnsafeCause::ThreadState:
      step = subject + " reads P.Stopping or a task's Done" + at + ", which another thread changes";
      break;
    case UnsafeCause::Channel:
      step = subject + " uses a channel" + at + ", which other threads share";
      break;
    case UnsafeCause::Address:
      step = subject + " takes an address or dereferences a pointer" + at;
      break;
    case UnsafeCause::MarkupLookup:
      step = subject + " looks up markup" + at;
      break;
    case UnsafeCause::UnsupportedStatement:
      step = subject + " uses a statement" + at + " that the scheduler cannot analyze (own, move, markup or a scope)";
      break;
    case UnsafeCause::NamedScopes:
      step = subject + " uses named lifetime scopes";
      break;
    case UnsafeCause::UntrackedReference:
      step = subject + " passes " + functionName(*c->name) + " a reference" + at + " to storage the compiler cannot name";
      break;
    case UnsafeCause::Output:
      step = subject + " prints or reports output" + at + ", which must stay in program order";
      break;
    case UnsafeCause::FileAccess:
      step = subject + " uses a file" + at + ", and I/O must stay in program order";
      break;
    case UnsafeCause::Clock:
      step = subject + " reads the clock or sleeps" + at + ", which must stay in program order";
      break;
    case UnsafeCause::RawMemory:
      step = subject + " reads memory through a raw pointer" + at + ", which must stay in program order";
      break;
    case UnsafeCause::NestedGroup:
      step = subject + " starts a P group of its own" + at;
      break;
    case UnsafeCause::NativeFunction:
      step = subject + " is a native function, whose effects the compiler cannot see";
      break;
    case UnsafeCause::GeneratedFunction:
      step = subject + " is generated by the compiler";
      break;
    case UnsafeCause::SharedResult:
      step = subject + " returns a " + type;
      sharing = true;
      break;
    case UnsafeCause::SharedParameter:
      step = subject + " takes " + name + " as a " + type + at;
      sharing = true;
      break;
    case UnsafeCause::SharedReference:
      step = subject + " takes " + name + " by reference as a " + type + at;
      sharing = true;
      break;
    case UnsafeCause::SharedLocal:
      step = subject + " declares " + name + " as a " + type + at;
      sharing = true;
      break;
    case UnsafeCause::ScriptCall:
      step = subject + " runs a Duck script" + at;
      break;
    case UnsafeCause::InvokeCall:
      step = subject + " invokes a func value" + at;
      break;
    case UnsafeCause::UnsafeBranch:
      step = !c->name ? subject + " is a lambda with parameters"
                             : name + " is not a function or lambda the compiler can follow";
      break;
    }

    text += (text.empty() ? "" : "\n  note: ") + step;
    if (next) subject = functionName(*c->name);
    if (next && std::find(seen.begin(), seen.end(), next) != seen.end()) {
      text += "\n  note: " + subject + " leads back into the calls above";
      break;
    }
    c = next;
  }

  if (sharing)
    text += "\n  note: worker code may only exchange numbers, bools, enums, math types (vec3, quat, mat4, ...), "
            "and arrays and containers built from them; text, pointers, owners and func values stay on one thread";

  return text;
}

namespace {
// A task may only exchange plain values with its caller. Text, pointers, and
// containers holding them would share storage that is not thread safe. The
// native math types (vecN, ivecN, dvecN, matN, dmatN, quat, rot) are packed
// scalars copied by value, so they are plain too.
bool plainValue(const Type &type) {
  return !type.depth && type.role == Type::Raw &&
         (numeric(type) || type == Type::Bool || enumValue(type) || nativeMath(type));
}
// What a task may reach through a reference: plain values, and containers and
// arrays built only from them. Reads and writes of it are tracked as resources.
using TaskDataCache = std::map<std::string, bool>;
bool taskData(const Type &type, const Symbols &symbols, TaskDataCache *known = nullptr) {
  if (type == Type::Void || plainValue(type)) return true;
  if (arrayValue(type)) return taskData(*type.element, symbols, known);
  if (!recordValue(type)) return false;

  if (known)
    if (const auto found = known->find(type.record); found != known->end()) return found->second;

  bool safe = !symbols.destructible(type.record);
  for (const auto &field : symbols.records.at(type.record).fields)
    if (!safe || !field.scope.empty() || !taskData(field.type, symbols, known)) {
      safe = false;
      break;
    }

  if (known) known->emplace(type.record, safe);
  return safe;
}
template <class Visit> void visitExpression(const Expr &e, Visit &visit) {
  visit(e);

  if (e.receiver) visitExpression(*e.receiver, visit);

  for (const auto &binding : e.bindings)
    if (binding->expr) visitExpression(*binding->expr, visit);

  for (const auto &child : e.args) visitExpression(*child, visit);
}
template <class VisitExpr, class VisitStmt>
void visitStatement(const Stmt &s, VisitExpr &expr, VisitStmt &stmt) {
  stmt(s);

  if (s.expr) visitExpression(*s.expr, expr);
  if (s.target) visitExpression(*s.target, expr);
  if (s.initializer) visitStatement(*s.initializer, expr, stmt);
  if (s.step) visitStatement(*s.step, expr, stmt);
  for (const auto &label : s.labels) visitExpression(*label, expr);
  for (const auto &child : s.body) visitStatement(*child, expr, stmt);
  for (const auto &child : s.alternate) visitStatement(*child, expr, stmt);
}
UnsafeCause cause(UnsafeCause::Kind kind, const Token &at, const std::string *name = nullptr,
                  const Type *type = nullptr) {
  return UnsafeCause{kind, &at, name, type};
}
// Why a function's signature keeps it off a worker, or null when it does not.
UnsafeCause signatureCause(const Function &f, const Symbols &symbols, TaskDataCache &known) {
  if (!f.nativeSymbol.empty()) return cause(UnsafeCause::NativeFunction, f.name);
  if (f.generated) return cause(UnsafeCause::GeneratedFunction, f.name);
  if (!(plainValue(f.result) || f.result == Type::Void)) return cause(UnsafeCause::SharedResult, f.name, nullptr, &f.result);

  for (const auto &p : f.params) {
    if (p.reference && !taskData(p.type, symbols, &known))
      return cause(UnsafeCause::SharedReference, p.name, &p.name.text.str(), &p.type);
    if (!p.reference && !plainValue(p.type)) return cause(UnsafeCause::SharedParameter, p.name, &p.name.text.str(), &p.type);
  }

  return {};
}
// Whether `a` comes before `b` in the source, so a diagnostic names the first cause.
bool before(const Token &a, const Token &b) {
  return a.source != b.source ? a.source < b.source : a.line != b.line ? a.line < b.line : a.column < b.column;
}

// Where the statements of one walk are recorded, for whichever pass wants them.
struct Recording {
  // Whether to record statements, calls and declared; off when a pass wants
  // only the `${ }` lock plans, as copying every statement's effects is most
  // of a walk's cost.
  bool effects = true;
  std::map<const Stmt *, EffectSet> statements;
  std::map<const Expr *, EffectSet> calls;      // A call's effects, without evaluating its arguments.
  std::map<const Stmt *, Resource> declared;    // The local a declaration creates.
  std::map<const Stmt *, FunctionAnalysis::OrderedLocks> ordered;
};

// Computes what a function body reads and writes, naming each piece of storage
// by its root and field path. Anything the walk does not understand is
// unknown, so a new kind of statement can only make scheduling more cautious.
class EffectWalker {
  struct Place {
    Resource resource;
    Type type;
    bool truncated = false; // Reached through an index: later fields do not refine it.
  };
  const Function &f;
  const FunctionAnalysis &a;
  const Symbols &symbols;
  const EffectTable &table;
  bool library;
  const std::set<std::string> &overridden; // From the module's SchedulingIndex.
  Recording *recording;
  std::vector<std::map<std::string, Place>> scopes;
  std::map<std::string, std::pair<Token, Type>> locals; // By unique id.
  std::vector<std::set<std::string> *> activeBlocks;    // Locals declared inside each open `${ }`.
  std::set<std::string> lockedLocals;                   // Locals some inner block locks by address.
  // A stored closure's resources are resolved at its declaration, before shadowing.
  bool checkingGroups = false;
  bool inBranch = false;
  std::set<const Stmt *> checkedGroups;
  std::set<std::string> branchNames, otherUses;
  std::set<size_t> boxedParameters; // Separate captured locals own distinct boxes.
  std::map<std::string, EffectSet> callableLocals;
  unsigned counter = 0;
  EffectSet current;
  // A `P{ }` body's copied captures: locals of its own, not shared storage.
  const FunctionAnalysis::LambdaInfo *task = nullptr;
  // How often the current statement touches each static outside ${ }, and how
  // many ${ } blocks enclose the walk.
  std::map<std::string, int> statementTouches;
  int orderedDepth = 0;

  Place *find(const std::string &name) {
    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
      if (auto found = scope->find(name); found != scope->end()) return &found->second;

    return nullptr;
  }
  Resource declare(const Token &token, const Type &type) {
    Resource resource;
    resource.root = localResourceRoot(token.text + "#" + std::to_string(counter++));
    locals[resource.root] = {token, type};

    for (auto *block : activeBlocks) block->insert(resource.root);

    scopes.back()[token.text] = {resource, type, false};
    return resource;
  }
  void declareAlias(const Token &token, const Place &place) { scopes.back()[token.text] = place; }
  void extend(Place &place, const MemberPath &member) const {
    if (!place.truncated) place.resource.path.insert(place.resource.path.end(), member.indices.begin(), member.indices.end());

    place.type = member.field->type;
  }
  bool captured(const std::string &name) const {
    const auto suffix = ":" + name;

    for (const auto &key : a.captured)
      if (key.size() >= suffix.size() && key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0) return true;

    return false;
  }
  // The storage an expression names, evaluating any index in it. Empty when
  // the storage cannot be named, as through a pointer.
  std::optional<Place> place(const Expr &e) {
    if (a.scopedPlaces.count(&e) || a.properties.count(&e)) return std::nullopt;

    if (auto found = a.staticFields.find(&e); found != a.staticFields.end()) {
      const auto stored = symbols.statics.find(found->second);

      if (stored == symbols.statics.end()) throw std::out_of_range("unknown static '" + found->second + "'");

      const auto &info = stored->second;

      if (!info.scope.empty()) return std::nullopt;

      Place result;
      result.resource.kind = Resource::Static;
      result.resource.root = ResourceRoot(stored->first); // Symbols outlives every pass that holds resources.
      result.type = info.type;
      return result;
    }

    if (e.kind == ExprKind::Name) {
      if (!checkingGroups && captured(e.token.text)) return std::nullopt;
      if (auto *local = find(e.token.text)) return *local;
      const auto *receiver = find("this");
      if (!receiver) return std::nullopt;

      MemberPath member;

      if (!symbols.findField(receiver->type.record, e.token.text, member) || !member.field->scope.empty()) return std::nullopt;

      auto self = *find("this");
      extend(self, member);
      return self;
    }

    if (e.kind == ExprKind::Member) {
      auto base = place(*e.args[0]);

      if (!base || !recordValue(base->type)) return std::nullopt;

      MemberPath member;

      if (!symbols.findField(base->type.record, e.token.text, member) || !member.field->scope.empty()) return std::nullopt;

      extend(*base, member);
      return base;
    }

    if (e.kind == ExprKind::Index && !a.markupIndexed.count(&e)) {
      auto base = place(*e.args[0]);

      for (size_t i = 1; i < e.args.size(); ++i) expression(*e.args[i]);
      if (!base) return std::nullopt;

      base->truncated = true;
      base->type = arrayValue(base->type) ? *base->type.element : Type::Void;
      return base;
    }

    return std::nullopt;
  }
  // Marks the effects unknown, keeping the first cause for diagnostics.
  // `name` and `type` must outlive the walk: AST, analysis or interned storage.
  void unknown(const Token &at, UnsafeCause::Kind kind, const std::string *name = nullptr, const Type *type = nullptr) {
    current.unknown = true;
    if (!current.cause) current.cause = cause(kind, at, name, type);
  }
  void external(const Token &at, UnsafeCause::Kind kind) {
    current.external = true;
    if (!current.cause) current.cause = cause(kind, at);
  }
  // A value a branch uses must be one threads can share.
  void requireTaskData(const Token &at, const Type &type) {
    if (inBranch && !taskData(type, symbols)) unknown(at, UnsafeCause::SharedValue, nullptr, &type);
  }
  // An expression's type as the analysis recorded it, which outlives the walk.
  const Type *typeOf(const Expr &e) const {
    const auto found = a.expressionTypes.find(&e);
    return found == a.expressionTypes.end() ? nullptr : &found->second;
  }
  // A static touched here counts as bare until an enclosing `${ }` claims it.
  // A channel synchronizes itself, so it never needs ${ }.
  void touched(const Resource &resource) {
    if (resource.kind == Resource::Static && !symbols.statics.at(resource.root).constant &&
        !channelValue(symbols.statics.at(resource.root).type)) {
      current.bareStatics.insert(resource.root);

      if (!orderedDepth) ++statementTouches[resource.root];
    }
  }
  // Storage reached through a pointer has no place of its own; the static
  // the pointer is read from is still touched.
  void touchBase(const Expr &e) {
    for (const Expr *base = &e; (base->kind == ExprKind::Member || base->kind == ExprKind::Index) && !base->args.empty();) {
      base = base->args[0].get();

      if (const auto found = place(*base); found && found->resource.kind == Resource::Static) {
        current.reads.insert(found->resource);
        touched(found->resource);
        return;
      }
    }
  }
  void read(const Expr &e) {
    auto found = place(e);

    if (!found) {
      touchBase(e);
      return unknown(e.token, UnsafeCause::UntrackedStorage);
    }
    if (inBranch && !taskData(found->type, symbols)) return unknown(e.token, UnsafeCause::SharedValue, nullptr, typeOf(e));

    current.reads.insert(found->resource);
    touched(found->resource);
  }
  void write(const Expr &e, bool alsoRead) {
    auto found = place(e);

    if (found) touched(found->resource);

    if (!found) {
      touchBase(e);
      return unknown(e.token, UnsafeCause::UntrackedStorage);
    }
    if (inBranch && !taskData(found->type, symbols)) return unknown(e.token, UnsafeCause::SharedValue, nullptr, typeOf(e));
    if (recordValue(found->type) && symbols.destructible(found->type.record))
      return unknown(e.token, UnsafeCause::CleanupWrite, nullptr, typeOf(e));

    current.writes.insert(found->resource);

    if (alsoRead) current.reads.insert(found->resource);
  }
  bool overridable(const std::string &key) const {
    if (!dispatched(key, true)) return false;
    if (library) return true;

    return overridden.count(methodKey(key.substr(0, key.rfind('.')), memberName(key))) != 0;
  }
  // Rewrites a callee's parameter-relative effects in the caller's terms.
  EffectSet apply(const Token &at, const std::string &key, const EffectSummary &callee,
                  const std::map<size_t, std::optional<Place>> &bound) {
    EffectSet result;
    apply(at, key, callee, bound, result);
    return result;
  }
  // The same, adding them to `result`. Adding straight to the caller's effects
  // copies only the resources it does not have yet, where a separate set would
  // copy every one the callee touches.
  void apply(const Token &at, const std::string &key, const EffectSummary &callee,
             const std::map<size_t, std::optional<Place>> &bound, EffectSet &result) {
    if ((callee.unknown || callee.external) && !result.cause) result.cause = cause(UnsafeCause::Calls, at, &key);
    result.unknown |= callee.unknown;
    result.external |= callee.external;
    result.locks |= callee.locks;
    result.exclusive |= callee.exclusive;
    auto map = [&](const std::set<Resource> &from, std::set<Resource> &into) {
      for (const auto &resource : from) {
        if (resource.kind != Resource::Parameter) {
          into.insert(resource);
          continue;
        }

        auto argument = bound.find(resource.parameter);

        if (argument == bound.end()) continue; // A temporary receiver: nobody else can see it.

        if (!argument->second) {
          result.unknown = true;
          if (!result.cause) result.cause = cause(UnsafeCause::UntrackedReference, at, &key);
          continue;
        }

        auto mapped = argument->second->resource;

        if (!argument->second->truncated) mapped.path.insert(mapped.path.end(), resource.path.begin(), resource.path.end());

        into.insert(mapped);
      }
    };
    map(callee.reads, result.reads);
    map(callee.writes, result.writes);
    result.bareStatics.insert(callee.bareStatics.begin(), callee.bareStatics.end());
    result.unatomicStatics.insert(callee.unatomicStatics.begin(), callee.unatomicStatics.end());

    // A static passed by reference is touched wherever the callee touches the
    // parameter. Parameters the callee only reaches inside `${ }` are not
    // tracked apart, so any use counts as bare: the check errs toward ${ }.
    // The callee reaches it through a pointer, so it cannot be made atomic.
    for (const auto &[index, argument] : bound)
      if (argument && argument->resource.kind == Resource::Static)
        for (const auto *set : {&callee.reads, &callee.writes})
          for (const auto &resource : *set)
            if (resource.kind == Resource::Parameter && resource.parameter == index &&
                !symbols.statics.at(argument->resource.root).constant) {
              result.bareStatics.insert(argument->resource.root);
              result.unatomicStatics.insert(argument->resource.root);
            }

    if (callee.locks)
      for (const auto &[index, argument] : bound) {
        (void)index;

        if (argument && argument->resource.kind == Resource::Local) lockedLocals.insert(argument->resource.root);
      }
  }
  // Reference arguments are bound to the caller's storage; the rest are read.
  void bindArguments(const Expr &e, const Signature &signature, size_t offset, size_t first, size_t count,
                     std::map<size_t, std::optional<Place>> &bound) {
    for (size_t i = 0; i < count; ++i) {
      const auto &argument = *e.args[first + i];
      const auto index = i + offset;

      if (!signature.parameters[index].reference) {
        expression(argument);
        continue;
      }

      auto storage = place(argument);

      if (storage)
        if (auto up = a.upcasts.find(&argument); up != a.upcasts.end() && !storage->truncated)
          storage->resource.path.insert(storage->resource.path.end(), up->second.begin(), up->second.end());

      bound[index] = storage;
    }
  }
  void call(const Expr &e) {
    const TokenText &op = e.token.text;

    if (a.indirectCalls.count(&e)) return unknown(e.token, UnsafeCause::IndirectCall);
    if (a.reinitializations.count(&e) || a.completions.count(&e) || a.reflections.count(&e) || a.elementNames.count(&e))
      return unknown(e.token, UnsafeCause::Unanalyzed);

    if (a.nativeInPlace.count(&e)) {
      // The target of a pointer receiver is not known here.
      if (a.expressionTypes.at(e.receiver.get()).depth) unknown(e.token, UnsafeCause::PointerReceiver);
      else write(*e.receiver, true);

      for (const auto &argument : e.args) expression(*argument);

      return;
    }

    if (nativeMath(e.castType) || a.nativeMethods.count(&e)) { // Pure: it only reads its operands.
      if (e.receiver) expression(*e.receiver);
      for (const auto &argument : e.args) expression(*argument);

      return;
    }

    if (auto built = a.constructions.find(&e); built != a.constructions.end() || recordValue(e.castType)) {
      const auto &type = a.expressionTypes.at(&e);

      if (recordValue(type) && symbols.runtimeDefaults(type.record)) unknown(e.token, UnsafeCause::RuntimeDefaults, nullptr, &type);
      if (built == a.constructions.end()) return;

      for (const auto &part : built->second) {
        const auto callee = table.find(part.key);

        if (callee == table.end()) {
          unknown(e.token, UnsafeCause::OpaqueCall, &part.key);
          continue;
        }
        if (inBranch && !callee->second.threadSafe) {
          unknown(e.token, UnsafeCause::UnsafeCall, &part.key);
          continue;
        }

        std::map<size_t, std::optional<Place>> bound;
        bindArguments(e, symbols.at(part.key), 1, part.first, part.count, bound);
        apply(e.token, part.key, callee->second, bound, current);
      }

      return;
    }

    if (a.mathCalls.count(&e)) { // Pure: it only reads its operands.
      for (const auto &argument : e.args) expression(*argument);

      return;
    }

    if (op == Tok::Print || op == Tok::PrintErr || op == Tok::TestFail || op == Tok::TestShow)
      external(e.token, UnsafeCause::Output);
    if ((op == Tok::UtcNow || op == Tok::Sleep) && a.calendarCalls.count(&e))
      external(e.token, UnsafeCause::Clock);
    // The bytes may have just been written by native code: stay in order with it.
    if (op == Tok::NameFromBytes && a.calendarCalls.count(&e)) external(e.token, UnsafeCause::RawMemory);
    if (e.receiver && memberName(op) == "Clear" && !a.callTargets.count(&e)) return write(*e.receiver, true);

    // Another thread may send or take at any moment: a channel call is a barrier.
    if (const auto channel = a.channelCalls.find(&e); channel != a.channelCalls.end()) {
      unknown(e.token, UnsafeCause::Channel);
      read(*e.receiver);

      for (const auto &argument : e.args)
        if (channel->second == "Take" || channel->second == "TryTake") write(*argument, false);
        else expression(*argument);

      return;
    }

    // File methods do I/O, so they stay in order with other external effects.
    if (const auto file = a.fileCalls.find(&e); file != a.fileCalls.end()) {
      external(e.token, UnsafeCause::FileAccess);
      // file.Remove(path) and the like ('.' names) have only the type as a receiver.
      if (file->second[0] != '.') write(*e.receiver, true);

      for (const auto &argument : e.args)
        if (file->second == "Read" && e.args.size() == 1) write(*argument, false);
        else expression(*argument);

      return;
    }
    if (op == Tok::IsValid && !e.receiver) return read(*e.args[0]);

    const auto target = a.callTargets.find(&e);

    if (target == a.callTargets.end()) {
      if (e.receiver) unknown(e.token, UnsafeCause::UnresolvedCall);
      for (const auto &argument : e.args) expression(*argument);

      return;
    }

    const auto callee = table.find(target->second);

    if (callee == table.end() || !symbols.count(target->second)) {
      unknown(e.token, UnsafeCause::OpaqueCall, &target->second);

      for (const auto &argument : e.args) expression(*argument);

      return;
    }

    std::map<size_t, std::optional<Place>> bound;

    if (op == Tok::Exec && !e.receiver) { // Its path names the script; the script takes no arguments.
      apply(e.token, target->second, callee->second, bound, current);
      return;
    }

    if (inBranch && !callee->second.threadSafe)
      unknown(e.token, UnsafeCause::UnsafeCall, &target->second);
    const auto &signature = symbols.at(target->second);

    if (signature.method) {
      std::optional<Place> self;
      bool temporary = false;

      if (!e.receiver) self = *find("this");
      else if (e.receiver->addressable() && !a.properties.count(e.receiver.get())) self = place(*e.receiver);
      else {
        temporary = true;
        expression(*e.receiver);
      }

      if (self && recordValue(self->type)) {
        // Calls on this or a reference parameter run the object's final overrider.
        if (self->resource.kind == Resource::Parameter && overridable(target->second))
          unknown(e.token, UnsafeCause::Overridable, &target->second);

        if (auto inherited = a.receiverPaths.find(&e); inherited != a.receiverPaths.end() && !self->truncated)
          self->resource.path.insert(self->resource.path.end(), inherited->second.second.begin(), inherited->second.second.end());
      } else if (!temporary) {
        self.reset();
      }

      if (!temporary) bound[0] = self;
    }

    bindArguments(e, signature, signature.method ? 1 : 0, 0, e.args.size(), bound);
    if (!recording || !recording->effects) return apply(e.token, target->second, callee->second, bound, current);

    auto mapped = apply(e.token, target->second, callee->second, bound);
    recording->calls[&e] = mapped;
    current.merge(std::move(mapped));
  }
  void expression(const Expr &e) {
    if (a.threadQueries.count(&e)) {
      if (e.token.text == Tok::Status) expression(*e.args[0]->args[1]);
      return;
    }
    if (inBranch)
      if (const auto type = a.expressionTypes.find(&e); type != a.expressionTypes.end()) requireTaskData(e.token, type->second);
    switch (e.kind) { // Constants.
    case ExprKind::Int:
    case ExprKind::Real:
    case ExprKind::Bool:
    case ExprKind::Char:
    case ExprKind::Text:
    case ExprKind::Null:
    case ExprKind::TypeMember:
    case ExprKind::CompileTime: return;
    default: break;
    }

    // Another thread changes what P.Stopping and t.Done read; starting a task
    // (ExprKind::Detached, below) is unknown too. All three are barriers.
    if (a.stoppingQueries.count(&e)) return unknown(e.token, UnsafeCause::ThreadState);

    if (e.kind == ExprKind::Name || e.kind == ExprKind::Member || e.kind == ExprKind::Index) {
      if (a.enumMembers.count(&e) || a.integerConstants.count(&e) || a.functionValues.count(&e)) return;
      if (const auto member = a.collectionMembers.find(&e); member != a.collectionMembers.end()) {
        if (TokenText(member->second).kind() == Tok::Done) unknown(e.token, UnsafeCause::ThreadState);
        if (member->second == "ChannelCount") unknown(e.token, UnsafeCause::Channel);
        return read(*e.args[0]);
      }
      if (a.enumProperties.count(&e)) return expression(*e.args[0]);

      if (a.markupLookups.count(&e)) return unknown(e.token, UnsafeCause::MarkupLookup);

      return read(e);
    }

    if (e.kind == ExprKind::Call) return call(e);

    if (e.kind == ExprKind::Unary && (e.token.text == Tok::Ampersand || e.token.text == Tok::Star))
      return unknown(e.token, UnsafeCause::Address);

    if (e.kind == ExprKind::FieldInitializer) return expression(*e.args[0]);

    if (e.kind == ExprKind::Binary || e.kind == ExprKind::Unary || e.kind == ExprKind::Conditional || e.kind == ExprKind::Cast || e.kind == ExprKind::Construct ||
        e.kind == ExprKind::Initializer || e.kind == ExprKind::Entry || e.kind == ExprKind::Removal || e.kind == ExprKind::Range) {
      for (const auto &child : e.args) expression(*child);

      return;
    }

    if (e.kind == ExprKind::MacroValue) {
      scopes.emplace_back();

      for (const auto &binding : e.bindings) statement(*binding);

      expression(*e.args[0]);
      scopes.pop_back();
      return;
    }

    if (e.kind == ExprKind::Mutation) {
      for (size_t i = 1; i < e.args.size(); ++i) expression(*e.args[i]);

      return write(*e.args[0], true);
    }

    // `xs += ::x` reads x and leaves it with its default.
    if (e.kind == ExprKind::Move) return write(*e.args[0], true);

    unknown(e.token, UnsafeCause::Unanalyzed);
  }
  void list(const Stmts &statements) {
    scopes.emplace_back();

    for (const auto &s : statements) statement(*s);

    scopes.pop_back();
  }
  // The leaves of a resource, each one lock. Elements of an array cannot be
  // named before entry, so an array needs the scheduler-wide exclusion.
  void leaves(const Type &type, std::vector<size_t> path, const Resource &root, FunctionAnalysis::OrderedLocks &locks) {
    if (arrayValue(type)) {
      locks.exclusive = true;
      return;
    }

    if (recordValue(type)) {
      const auto &fields = symbols.records.at(type.record).fields;

      for (size_t i = 0; i < fields.size(); ++i) {
        path.push_back(i);
        leaves(fields[i].type, path, root, locks);
        path.pop_back();
      }

      return;
    }

    FunctionAnalysis::OrderedPlace place;
    place.path = std::move(path);

    if (root.kind == Resource::Static) {
      place.isStatic = true;
      place.staticName = root.root;
    } else if (root.kind == Resource::Parameter) place.root = f.params[root.parameter].name;
    else place.root = locals.at(root.root).first;

    locks.places.push_back(std::move(place));
  }
  void ordered(const Stmt &s) {
    auto outer = std::move(current);
    current = {};
    std::set<std::string> inside;
    activeBlocks.push_back(&inside);
    ++orderedDepth;
    list(s.body);
    --orderedDepth;
    activeBlocks.pop_back();

    FunctionAnalysis::OrderedLocks locks;
    locks.exclusive = current.unknown || current.exclusive;
    std::set<Resource> resources = current.reads;
    resources.insert(current.writes.begin(), current.writes.end());

    for (const auto &resource : resources) {
      if (resource.kind == Resource::Local && inside.count(resource.root)) continue;
      if (resource.kind == Resource::Local) lockedLocals.insert(resource.root);

      Type type;

      if (resource.kind == Resource::Static) type = symbols.statics.at(resource.root).type;
      else if (resource.kind == Resource::Parameter) type = f.params[resource.parameter].type;
      else type = locals.at(resource.root).second;

      for (auto index : resource.path) type = symbols.records.at(type.record).fields[index].type;

      leaves(type, resource.path, resource, locks);
    }

    // A callee would lock a local born inside this block, whose address does
    // not exist yet: there is no way to take that lock in order.
    for (const auto &local : lockedLocals)
      if (inside.count(local)) locks.exclusive = true;

    // Locals of this block die with it, so nothing outside can conflict on them.
    auto outside = [&](std::set<Resource> &set) {
      for (auto it = set.begin(); it != set.end();)
        it = it->kind == Resource::Local && inside.count(it->root) ? set.erase(it) : std::next(it);
    };
    outside(current.reads);
    outside(current.writes);
    current.bareStatics.clear(); // Everything inside is touched under this block's locks.
    current.unatomicStatics.clear();
    current.locks = current.locks || locks.exclusive || !locks.places.empty();
    current.exclusive = current.exclusive || locks.exclusive;

    if (recording) recording->ordered[&s] = std::move(locks);

    outer.merge(std::move(current));
    current = std::move(outer);
  }
  void statement(const Stmt &s) {
    // Effects only ever add to `current` (a `${ }` block and a lambda keep
    // their own), so without a recording the statement can add to it directly
    // instead of collecting into a fresh set that is merged back level by level.
    // A static touched twice by one statement outside ${ } (as `x = x + 1`
    // does) cannot be one atomic operation; nested statements count apart.
    auto enclosing = std::move(statementTouches);
    statementTouches.clear();
    auto twice = [&] {
      for (const auto &[root, count] : statementTouches)
        if (count > 1) current.unatomicStatics.insert(root);

      statementTouches = std::move(enclosing);
    };

    if (!recording || !recording->effects) {
      effects(s);
      return twice();
    }

    auto outer = std::move(current);
    current = {};
    effects(s);
    twice();
    recording->statements[&s] = current;
    outer.merge(std::move(current));
    current = std::move(outer);
  }
  void letEffects(const Stmt &s) {
    if (s.expr) expression(*s.expr);

    const auto found = a.localTypes.find(&s);

    if (found == a.localTypes.end()) return unknown(s.token, UnsafeCause::Unanalyzed);

    const auto &type = found->second;

    if (recordValue(type) && symbols.destructible(type.record)) unknown(s.token, UnsafeCause::CleanupWrite, &s.name, &type);
    if (recordValue(type) && !s.expr && (symbols.runtimeDefaults(type.record) || !symbols.parts(type.record).empty()))
      unknown(s.token, UnsafeCause::RuntimeDefaults, &s.name, &type);

    auto name = s.token;
    name.text = s.name;
    std::optional<EffectSet> callable;
    if (checkingGroups && funcValue(type) && s.expr && branchNames.count(s.name) &&
        (s.constant || !otherUses.count(s.name)))
      callable = branchEffects(*s.expr);
    if (inBranch && !taskData(type, symbols)) unknown(s.token, UnsafeCause::SharedLocal, &s.name, &type);
    const auto local = declare(name, type);
    if (callable) callableLocals.emplace(local.root, std::move(*callable));
    current.writes.insert(local);

    if (recording && recording->effects) recording->declared[&s] = local;
  }
  void forEffects(const Stmt &s) {
    scopes.emplace_back();

    if (s.initializer) statement(*s.initializer);
    if (s.expr) expression(*s.expr);

    list(s.body);

    if (s.step) statement(*s.step);

    scopes.pop_back();
  }
  void rangeForEffects(const Stmt &s) {
    expression(*s.expr);
    scopes.emplace_back();
    auto name = s.token;
    name.text = s.name;
    declare(name, a.localTypes.at(&s));
    list(s.body);
    scopes.pop_back();
  }
  void forEachEffects(const Stmt &s) {
    if (auto loop = a.enumLoops.find(&s); loop != a.enumLoops.end()) {
      // Members are constants: the loop reads nothing but its own variables.
      Type type = Type::Enum;
      type.record = loop->second;
      scopes.emplace_back();
      auto name = s.token;
      name.text = s.name;
      declare(name, type);

      if (!s.key.empty()) {
        name.text = s.key;
        declare(name, Type::Int);
      }

      list(s.body);
      scopes.pop_back();
      return;
    }

    auto collection = place(*s.expr);
    scopes.emplace_back();

    if (collection) {
      current.reads.insert(collection->resource);
      // The loop variable has no storage of its own: it is the element.
      collection->truncated = true;
      collection->type = arrayValue(collection->type) ? *collection->type.element : Type::Void;
    } else unknown(s.expr->token, UnsafeCause::UntrackedStorage);

    auto name = s.token;
    name.text = s.name;

    if (collection) declareAlias(name, *collection);
    else declare(name, Type::Void);

    if (!s.key.empty()) {
      name.text = s.key;
      declare(name, Type::Void);
    }

    list(s.body);
    scopes.pop_back();
  }
  void switchEffects(const Stmt &s) {
    scopes.emplace_back();
    statement(*s.initializer);

    for (const auto &binding : s.alternate) statement(*binding);

    expression(*s.target);

    for (const auto &section : s.body) statement(*section);

    scopes.pop_back();
  }
  EffectSet branchEffects(const Expr &e) {
    EffectSet effects;
    effects.unknown = true;
    auto blame = [&](UnsafeCause::Kind kind, const Token &at, const std::string *name = nullptr, const Type *type = nullptr) {
      effects.cause = cause(kind, at, name, type);
      return effects;
    };
    if (const auto target = a.functionValues.find(&e); target != a.functionValues.end()) {
      const auto found = table.find(target->second);
      if (found != table.end() && found->second.threadSafe) return found->second;
      return blame(found == table.end() ? UnsafeCause::OpaqueCall : UnsafeCause::UnsafeCall, e.token, &target->second);
    }
    if (e.kind == ExprKind::Name) {
      if (auto *p = find(e.token.text)) {
        const auto known = callableLocals.find(p->resource.root);
        if (known != callableLocals.end()) return known->second;
      }
    }
    if (!e.lambda) return blame(UnsafeCause::UnsafeBranch, e.token, &e.token.text.str());
    if (!e.lambda->params.empty()) return blame(UnsafeCause::UnsafeBranch, e.token);
    if (!(e.lambda->result == Type::Void || plainValue(e.lambda->result)))
      return blame(UnsafeCause::SharedResult, e.token, nullptr, &e.lambda->result);

    std::map<std::string, Place> captures;
    for (const auto &capture : a.lambdas.at(&e).captures) {
      auto *p = find(capture.token.text);
      if (!p) return blame(UnsafeCause::UntrackedStorage, capture.token, &capture.token.text.str());
      if (!taskData(capture.type, symbols))
        return blame(UnsafeCause::SharedValue, capture.token, &capture.token.text.str(), &capture.type);
      captures.emplace(capture.token.text, *p);
    }
    std::set<std::string> outerLocals;
    for (const auto &[name, place] : captures)
      if (place.resource.kind == Resource::Local) outerLocals.insert(place.resource.root);
    auto enclosing = std::move(scopes);
    scopes = {std::move(captures)};
    auto outer = std::move(current);
    current = {};
    const bool previous = std::exchange(inBranch, true);
    list(e.lambda->body);
    inBranch = previous;
    effects = std::move(current);
    for (auto *set : {&effects.reads, &effects.writes})
      for (auto it = set->begin(); it != set->end();)
        it = it->kind == Resource::Local && !outerLocals.count(it->root) ? set->erase(it) : std::next(it);
    current = std::move(outer);
    scopes = std::move(enclosing);
    return effects;
  }
  // Distinct reference parameters can designate the same storage, including
  // a static or a subobject passed by the caller.
  std::string conflict(const EffectSet &first, const EffectSet &second) const {
    auto meets = [&](const auto &left, const auto &right) -> std::string {
      for (const auto &x : left)
        for (const auto &y : right) {
          if (x.overlaps(y)) {
            const auto &r = x.path.size() >= y.path.size() ? x : y;
            std::string name;
            Type type;
            if (r.kind == Resource::Local) {
              const auto &local = locals.at(r.root);
              name = local.first.text;
              type = local.second;
            } else if (r.kind == Resource::Static) {
              name = r.root;
              type = symbols.statics.at(r.root).type;
            } else {
              if (r.parameter >= f.params.size()) return "a captured reference";
              name = f.params[r.parameter].name.text;
              type = f.params[r.parameter].type;
            }
            for (auto index : r.path) {
              const auto &field = symbols.records.at(type.record).fields.at(index);
              name += "." + field.name.text;
              type = field.type;
            }
            return "'" + name + "'";
          }
          const bool xBox = x.kind == Resource::Parameter && boxedParameters.count(x.parameter);
          const bool yBox = y.kind == Resource::Parameter && boxedParameters.count(y.parameter);
          if ((xBox && (yBox || y.kind == Resource::Static)) || (yBox && x.kind == Resource::Static)) continue;
          if (x.kind != Resource::Local && y.kind != Resource::Local &&
              (x.kind == Resource::Parameter || y.kind == Resource::Parameter) &&
              (x.kind != y.kind || x.parameter != y.parameter)) return "potentially aliased references";
        }
      return {};
    };
    auto resource = meets(first.writes, second.reads);
    if (resource.empty()) resource = meets(first.reads, second.writes);
    if (resource.empty()) resource = meets(first.writes, second.writes);
    return resource;
  }
  void parallelGroup(const Stmt &s) {
    if (!checkingGroups) return unknown(s.token, UnsafeCause::NestedGroup); // Synchronize with automatic tasks on entry.
    checkedGroups.insert(&s);
    std::vector<EffectSet> branches;
    for (const auto &branch : s.labels) {
      auto effects = branchEffects(*branch);
      if (effects.unknown || effects.external) {
        std::string message = "cannot prove P branch " + std::to_string(branches.size() + 1) + " is safe for a worker";
        if (effects.cause) message += ": " + explainUnsafe(effects.cause, "the branch", table);
        fail(branch->token, message);
      }
      for (size_t i = 0; i < branches.size(); ++i)
        if (auto resource = conflict(branches[i], effects); !resource.empty())
          fail(branch->token, "P branches " + std::to_string(i + 1) + " and " +
                              std::to_string(branches.size() + 1) + " have conflicting accesses to " + resource);
      current.merge(effects);
      branches.push_back(std::move(effects));
    }
  }
  void effects(const Stmt &s) {
    if (s.kind == StmtKind::Parallel) return parallelGroup(s);

    if (s.kind == StmtKind::Ordered) {
      if (checkingGroups) return list(s.body);
      return ordered(s);
    }
    if (s.kind == StmtKind::Block) return list(s.body);

    if (s.kind == StmtKind::Return) {
      if (s.expr) expression(*s.expr);

      return;
    }

    if (s.kind == StmtKind::Break || s.kind == StmtKind::Continue) return;
    if (s.kind == StmtKind::Expr) return expression(*s.expr);
    if (s.kind == StmtKind::Let) return letEffects(s);

    if (assignment(s.kind)) {
      if (s.expr) expression(*s.expr);

      if (a.channelSends.count(&s)) {
        read(*s.target);
        return unknown(s.target->token, UnsafeCause::Channel);
      }

      if (s.target->kind == ExprKind::Guard || a.properties.count(s.target.get()))
        return unknown(s.target->token, UnsafeCause::UntrackedStorage);

      return write(*s.target, s.kind != StmtKind::Assign);
    }

    if (s.kind == StmtKind::If) {
      expression(*s.expr);
      list(s.body);
      list(s.alternate);
      return;
    }

    if (s.kind == StmtKind::While || s.kind == StmtKind::Do) {
      if (s.expr) expression(*s.expr);

      list(s.body);
      return;
    }

    if (s.kind == StmtKind::For) return forEffects(s);
    if (s.kind == StmtKind::RangeFor) return rangeForEffects(s);
    if (s.kind == StmtKind::ForEach) return forEachEffects(s);
    if (s.kind == StmtKind::Switch) return switchEffects(s);

    if (s.kind == StmtKind::Case) {
      for (const auto &label : s.labels) expression(*label);

      list(s.body);
      return;
    }

    unknown(s.token, UnsafeCause::UnsupportedStatement); // own, moveInto, markup, scopes, and whatever comes next.
  }

public:
  EffectWalker(const Function &f, const FunctionAnalysis &a, const Symbols &symbols, const EffectTable &table,
               bool library, const std::set<std::string> &overridden, Recording *recording)
      : f(f), a(a), symbols(symbols), table(table), library(library), overridden(overridden),
        recording(recording) {}
  void validateGroups() {
    checkingGroups = true;
    std::set<const Expr *> operands;
    for (auto *group : a.parallelGroups)
      for (const auto &branch : group->labels) {
        operands.insert(branch.get());
        if (branch->kind == ExprKind::Name) branchNames.insert(branch->token.text);
      }
    // A mutable local used only as a branch operand still has its initializer.
    // Any other use can pass it by reference or replace the callable.
    auto expr = [&](const Expr &e) {
      if (e.kind == ExprKind::Name && !operands.count(&e)) otherUses.insert(e.token.text);
    };
    auto stmt = [](const Stmt &) {};
    for (const auto &s : f.body) visitStatement(*s, expr, stmt);
    for (const auto &[lambda, info] : a.lambdas)
      for (const auto &s : lambda->lambda->body) visitStatement(*s, expr, stmt);
    run();
    // Lambdas outside a group are opaque to the automatic scheduler. Check
    // groups in their bodies too, treating borrowed inputs as possible aliases.
    for (const auto &[lambda, info] : a.lambdas) {
      bool needed = false;
      auto group = [&](const Stmt &s) {
        if (s.kind == StmtKind::Parallel && !checkedGroups.count(&s)) needed = true;
      };
      auto ignore = [](const Expr &) {};
      for (const auto &s : lambda->lambda->body) visitStatement(*s, ignore, group);
      if (!needed) continue;
      EffectWalker inner(*lambda->lambda, a, symbols, table, library, overridden, nullptr);
      inner.checkingGroups = true;
      inner.branchNames = branchNames;
      inner.otherUses = otherUses;
      inner.scopes.emplace_back();
      size_t index = lambda->lambda->params.size();
      for (const auto &capture : info.captures) {
        Place p;
        p.resource.kind = Resource::Parameter;
        if (capture.kind == FunctionAnalysis::Capture::Box) inner.boxedParameters.insert(index);
        p.resource.parameter = index++;
        p.type = capture.type;
        inner.declareAlias(capture.token, p);
      }
      if (info.bound) {
        Place self;
        self.resource.kind = Resource::Parameter;
        self.resource.parameter = index;
        self.type = Type::Record;
        self.type.record = info.record;
        inner.scopes.back()["this"] = self;
      }
      inner.run();
      checkedGroups.insert(inner.checkedGroups.begin(), inner.checkedGroups.end());
    }
    for (auto *group : a.parallelGroups)
      if (!checkedGroups.count(group)) fail(group->token, "cannot establish the capture effects of this P group");
  }
  EffectSet run() {
    scopes.emplace_back();

    for (size_t i = 0; i < f.params.size(); ++i) {
      const auto &p = f.params[i];

      if (p.reference) {
        Place place;
        place.resource.kind = Resource::Parameter;
        place.resource.parameter = i;
        place.type = p.type;
        scopes.back()[p.name.text] = place;
      } else declare(p.name, p.type);
    }

    if (task)
      for (const auto &capture : task->captures)
        if (capture.kind == FunctionAnalysis::Capture::Copy || capture.kind == FunctionAnalysis::Capture::Move)
          declare(capture.token, capture.type);

    if (a.scopeEffects) unknown(f.name, UnsafeCause::NamedScopes);

    list(f.body);
    return std::move(current);
  }
  // Walks a `P{ }` body, whose copied captures are its own locals.
  EffectWalker &forTask(const Expr &start) {
    task = &a.lambdas.at(start.args[0].get());
    return *this;
  }
};

// A rough number of simple operations a call performs, to decide whether a
// task pays for its thread. It only ever changes how fast a program runs.
// About what starting a thread costs, in the model's simple operations. A loop
// with no estimate of its length is assumed to clear it.
constexpr double TaskThreshold = 1000;

class CostModel {
  static constexpr double DefaultCount = 1000, HugeCost = 1e6;
  using Sizes = std::map<size_t, double>; // Element counts of array parameters.
  struct Frame {
    const Function &f;
    const FunctionAnalysis &a;
    Sizes sizes;
    mutable std::optional<std::map<std::string, Type>> locals;
  };
  const Program &program;
  const std::vector<FunctionAnalysis> &analyses;
  const Symbols &symbols;
  const std::map<std::string, size_t> &index;
  Frame caller;
  using Target = std::pair<size_t, Sizes>;
  std::map<Target, double> memo;
  struct Work {
    size_t index;
    double *result;
    double weight;
    double cost = 0;
    std::vector<std::pair<Target, double>> calls;
  };

  Type typeOf(const Expr &e, const Frame &frame) const {
    if (auto found = frame.a.expressionTypes.find(&e); found != frame.a.expressionTypes.end() && arrayValue(found->second))
      return found->second;

    if (e.kind == ExprKind::Name) {
      for (const auto &p : frame.f.params)
        if (p.name.text == e.token.text) return p.type;

      // Only needed for a reference argument or loop bound whose array
      // type was not recorded. Build this at most once per body walk.
      if (!frame.locals) {
        auto &locals = frame.locals.emplace();
        auto noExpr = [](const Expr &) {};
        auto collect = [&](const Stmt &s) {
          if (s.kind == StmtKind::Let || s.kind == StmtKind::Own)
            if (auto type = frame.a.localTypes.find(&s); type != frame.a.localTypes.end()) locals[s.name] = type->second;
        };
        for (const auto &s : frame.f.body) visitStatement(*s, noExpr, collect);
      }

      if (auto local = frame.locals->find(e.token.text); local != frame.locals->end()) return local->second;

      MemberPath member;

      if (frame.f.method && symbols.findField(frame.f.params[0].type.record, e.token.text, member)) return member.field->type;
      if (auto found = frame.a.staticFields.find(&e); found != frame.a.staticFields.end()) return symbols.statics.at(found->second).type;
    }

    if (e.kind == ExprKind::Member) {
      if (auto found = frame.a.staticFields.find(&e); found != frame.a.staticFields.end()) return symbols.statics.at(found->second).type;

      const auto base = typeOf(*e.args[0], frame);
      MemberPath member;

      if (recordValue(base) && symbols.findField(base.record, e.token.text, member)) return member.field->type;
    }

    if (e.kind == ExprKind::Index) {
      const auto base = typeOf(*e.args[0], frame);

      if (arrayValue(base)) return *base.element;
    }

    return Type::Void;
  }
  // The expected element count of a collection, or a negative number.
  double sizeOf(const Expr &e, const Frame &frame) const {
    if (e.kind == ExprKind::Name)
      for (size_t i = 0; i < frame.f.params.size(); ++i)
        if (frame.f.params[i].name.text == e.token.text)
          if (auto given = frame.sizes.find(i); given != frame.sizes.end()) return given->second;

    const auto type = typeOf(e, frame);

    if (fixedArray(type)) return double(type.extent);
    if (type.sizeHint == Type::HugeHint) return HugeCost;
    if (type.sizeHint) return double(type.sizeHint);

    return -1;
  }
  double bound(const Expr &e, const Frame &frame) const {
    if (e.kind == ExprKind::Int) {
      if (auto constant = frame.a.integerConstants.find(&e); constant != frame.a.integerConstants.end()) return std::stod(constant->second);

      return std::stod(e.token.text);
    }

    if (e.kind == ExprKind::Member && e.token.text == Tok::Len && frame.a.collectionMembers.count(&e)) return sizeOf(*e.args[0], frame);

    return -1;
  }
  double iterations(const Stmt &s, const Frame &frame) const {
    double count = -1;

    if (s.kind == StmtKind::ForEach && !frame.a.enumLoops.count(&s)) count = sizeOf(*s.expr, frame);
    else if (s.kind == StmtKind::RangeFor) {
      const auto low = bound(*s.expr->args[0], frame), high = bound(*s.expr->args[1], frame);

      if (low >= 0 && high >= 0) count = std::fabs(high - low) + 1;
    } else if ((s.kind == StmtKind::For || s.kind == StmtKind::While) && s.expr && s.expr->kind == ExprKind::Binary && s.expr->args.size() == 2) {
      const TokenText &op = s.expr->token.text;

      if (op == Tok::Less || op == Tok::LessEqual || op == Tok::Greater || op == Tok::GreaterEqual || op == Tok::NotEqual) {
        count = bound(*s.expr->args[1], frame);

        if (count < 0) count = bound(*s.expr->args[0], frame);
      }
    }

    return count < 0 ? DefaultCount : count;
  }
  Sizes argumentSizes(const Expr &e, const std::string &target, const Frame &frame) const {
    Sizes sizes;

    if (symbols.count(target)) {
      const auto &signature = symbols.at(target);
      const size_t offset = signature.method ? 1 : 0;

      for (size_t i = 0; i < e.args.size(); ++i)
        if (i + offset < signature.parameters.size() && signature.parameters[i + offset].reference)
          if (const auto size = sizeOf(*e.args[i], frame); size >= 0) sizes[i + offset] = size;
    }

    return sizes;
  }
  void expression(const Expr &e, const Frame &frame, Work &work, double weight) const {
    if (e.kind == ExprKind::Call) {
      if (auto target = frame.a.callTargets.find(&e); target != frame.a.callTargets.end()) {
        const auto found = index.find(target->second);
        if (found == index.end()) work.cost += weight;
        else work.calls.emplace_back(Target{found->second, argumentSizes(e, target->second, frame)}, weight);
      }
    }

    if (e.receiver) expression(*e.receiver, frame, work, weight);
    for (const auto &child : e.args) expression(*child, frame, work, weight);
  }
  void statement(const Stmt &s, const Frame &frame, Work &work, double weight) const {
    if (work.cost >= TaskThreshold) return;
    if (s.kind == StmtKind::For || s.kind == StmtKind::While || s.kind == StmtKind::Do ||
        s.kind == StmtKind::ForEach || s.kind == StmtKind::RangeFor) {
      weight = std::min(TaskThreshold, weight * iterations(s, frame));
      if (!weight) return;
    }

    work.cost += weight;
    if (work.cost >= TaskThreshold) return;
    if (s.expr) expression(*s.expr, frame, work, weight);
    if (s.target) expression(*s.target, frame, work, weight);
    if (s.initializer) statement(*s.initializer, frame, work, weight);
    if (s.step) statement(*s.step, frame, work, weight);
    for (const auto &child : s.body) statement(*child, frame, work, weight);
    for (const auto &child : s.alternate) statement(*child, frame, work, weight);
  }
  // Keep the call stack off the compiler's native stack. One walk per
  // (function, array sizes) also bounds diamonds in the call graph. Detect
  // recursion by function alone: even a recursive call permuting its size
  // hints is still a back edge.
  double function(Target target) {
    std::vector<Work> stack;
    std::set<size_t> active;
    auto visit = [&](Target key, double weight) {
      const auto i = key.first;
      if (active.count(i)) return TaskThreshold;
      const auto [it, added] = memo.try_emplace(std::move(key), 0.0);
      if (!added) return it->second;

      active.insert(i);
      stack.push_back({i, &it->second, weight, 0, {}});
      const Frame frame{program[i], analyses[i], it->first.second, {}};
      for (const auto &s : frame.f.body) statement(*s, frame, stack.back(), 1);
      return 0.0;
    };

    const auto cached = visit(std::move(target), 1);
    if (stack.empty()) return cached;

    for (;;) {
      auto &work = stack.back();
      if (work.cost < TaskThreshold && !work.calls.empty()) {
        auto [child, weight] = std::move(work.calls.back());
        work.calls.pop_back();
        const auto cost = visit(std::move(child), weight);
        // visit may have grown the stack. A new frame returns its cost
        // when it is popped, a cached one returns it immediately.
        if (cost) stack.back().cost += cost * weight;
        continue;
      }
      const double cost = *work.result = std::min(work.cost, TaskThreshold);
      const double weight = work.weight;
      active.erase(work.index);
      stack.pop_back();
      if (stack.empty()) return cost;
      stack.back().cost += cost * weight;
    }
  }

public:
  CostModel(const Program &program, const std::vector<FunctionAnalysis> &analyses, const Symbols &symbols,
            const std::map<std::string, size_t> &index, size_t root)
      : program(program), analyses(analyses), symbols(symbols), index(index), caller{program[root], analyses[root], {}, {}} {}
  double estimate(const Expr &e, const std::string &target) {
    const auto found = index.find(target);
    return found == index.end() ? 1 : function({found->second, argumentSizes(e, target, caller)});
  }
};

class Scheduler {
  const Function &function;
  const EffectTable &table;
  FunctionAnalysis &analysis;
  CostModel &cost;
  Recording recorded;

  // An external or unknown effect, or leaving the sequence, must observe every
  // earlier task as finished. This keeps output, traps, and nontermination in order.
  bool barrier(const Stmt &s) const {
    const auto &effects = recorded.statements.at(&s);

    if (effects.unknown || effects.external) return true;

    bool found = false;
    auto expr = [&](const Expr &e) {
      if (e.kind == ExprKind::Lambda || e.kind == ExprKind::DuckCall || e.kind == ExprKind::Invoke || e.kind == ExprKind::MarkupTake ||
          e.kind == ExprKind::ScopeActive || analysis.indirectCalls.count(&e))
        found = true;
    };
    auto stmt = [&](const Stmt &child) {
      if (child.kind == StmtKind::Break || child.kind == StmtKind::Continue || child.kind == StmtKind::Return || child.kind == StmtKind::ReturnOwner ||
          child.kind == StmtKind::ScopeStart || child.kind == StmtKind::ScopeEnd || child.kind == StmtKind::ScopedBody ||
          analysis.terminatingLoops.count(&child))
        found = true;
    };
    visitStatement(s, expr, stmt);
    return found;
  }
  // The task's own footprint: arguments are evaluated before it starts.
  EffectSet taskEffects(const Stmt &s) const {
    EffectSet effects = recorded.calls.at(s.expr.get());

    if (auto local = recorded.declared.find(&s); local != recorded.declared.end()) effects.writes.insert(local->second);

    return effects;
  }
  bool spawnable(const Stmt &s) {
    if ((s.kind != StmtKind::Let && s.kind != StmtKind::Expr) || !s.expr || s.expr->kind != ExprKind::Call) return false;
    if (s.kind == StmtKind::Let && !plainValue(analysis.localTypes.at(&s))) return false;
    if (s.expr->receiver && !s.expr->receiver->addressable()) return false;

    const auto target = analysis.callTargets.find(s.expr.get());

    if (target == analysis.callTargets.end() || !recorded.calls.count(s.expr.get())) return false;

    const auto summary = table.find(target->second);

    if (summary == table.end() || !summary->second.threadSafe || summary->second.unknown || summary->second.external) return false;
    if (recorded.calls.at(s.expr.get()).unknown) return false;

    return cost.estimate(*s.expr, target->second) >= TaskThreshold;
  }
  void list(const Stmts &statements) {
    for (const auto &s : statements) nested(*s);

    std::vector<std::pair<const Stmt *, EffectSet>> tasks;

    for (size_t i = 0; i + 1 < statements.size(); ++i) {
      const auto &s = *statements[i];

      if (!spawnable(s)) continue;

      // Starting a task that the next statement immediately joins only adds overhead.
      const auto &next = *statements[i + 1];
      auto effects = taskEffects(s);

      if (barrier(next) || effects.conflicts(recorded.statements.at(&next))) continue;

      analysis.taskSpawns.insert(&s);
      tasks.emplace_back(&s, std::move(effects));
    }

    if (tasks.empty()) return;

    // Drop each task at its first join. A later statement can never
    // conflict with completed work, or with a task not started yet.
    std::vector<const std::pair<const Stmt *, EffectSet> *> pending;
    auto next = tasks.begin();

    for (const auto &s : statements) {
      if (barrier(*s)) {
        analysis.taskBarriers.insert(s.get());
        pending.clear();
      } else if (!pending.empty()) {
        auto &waits = analysis.taskConflicts[s.get()];
        const auto &effects = recorded.statements.at(s.get());
        pending.erase(std::remove_if(pending.begin(), pending.end(), [&](const auto *task) {
          if (!task->second.conflicts(effects)) return false;
          waits.insert(task->first);
          return true;
        }), pending.end());
      }

      if (next != tasks.end() && next->first == s.get()) pending.push_back(&*next++);
    }
  }
  void nested(const Stmt &s) {
    // A `${ }` body runs strictly in order, on the thread holding its locks.
    if (s.kind == StmtKind::Ordered) return;
    // Only statement lists spawn; for-initializers, steps, and a Switch's
    // macro argument bindings run in place.
    if (!s.body.empty()) list(s.body);
    if (!s.alternate.empty() && s.kind != StmtKind::Switch) list(s.alternate);
  }

public:
  // Whether any statement could start a task, judged by the parts of
  // spawnable that need no effect walk. Every statement is checked, more than
  // list visits, so a function without one has nothing to schedule and no
  // use for the walk's recording.
  static bool anyCandidate(const Function &function, const FunctionAnalysis &analysis, const EffectTable &table,
                           CostModel &cost) {
    bool found = false;
    auto expr = [](const Expr &) {};
    auto stmt = [&](const Stmt &s) {
      if (found || (s.kind != StmtKind::Let && s.kind != StmtKind::Expr) || !s.expr || s.expr->kind != ExprKind::Call) return;

      if (s.kind == StmtKind::Let)
        if (const auto type = analysis.localTypes.find(&s); type != analysis.localTypes.end() && !plainValue(type->second))
          return;

      if (s.expr->receiver && !s.expr->receiver->addressable()) return;

      const auto target = analysis.callTargets.find(s.expr.get());

      if (target == analysis.callTargets.end()) return;

      const auto summary = table.find(target->second);

      if (summary == table.end() || !summary->second.threadSafe || summary->second.unknown || summary->second.external) return;

      found = cost.estimate(*s.expr, target->second) >= TaskThreshold;
    };

    for (const auto &s : function.body) visitStatement(*s, expr, stmt);

    return found;
  }
  Scheduler(const Function &function, const EffectTable &table, FunctionAnalysis &analysis, CostModel &cost,
            const Symbols &symbols, bool library, const std::set<std::string> &overridden)
      : function(function), table(table), analysis(analysis), cost(cost) {
    EffectWalker(function, analysis, symbols, table, library, overridden, &recorded).run();
  }
  void run() { list(function.body); }
};
} // namespace

SchedulingIndex indexScheduling(const Program &program, const Symbols &symbols) {
  SchedulingIndex result;

  for (size_t i = 0; i < program.size(); ++i)
    if (program[i].nativeSymbol.empty()) result.functions[program[i].name.text] = i;

  // A method is overridden when a container that derives from its owner,
  // directly or through other parents, has a method of the same name.
  for (const auto &[key, signature] : symbols) {
    (void)signature;
    const auto dot = key.rfind('.');

    if (dot == std::string::npos || dot + 1 >= key.size() || key[dot + 1] != '$') continue;

    const auto record = key.substr(0, dot);

    if (!symbols.records.count(record)) continue;

    const auto member = key.substr(dot + 2);
    std::set<std::string> seen;
    std::vector<std::string> pending{record};

    while (!pending.empty()) {
      const auto found = symbols.records.find(pending.back());
      pending.pop_back();

      if (found == symbols.records.end()) continue;

      for (const auto &parent : found->second.parents)
        if (parent.text != record && seen.insert(parent.text).second) {
          result.overridden.insert(methodKey(parent.text, member));
          pending.push_back(parent.text);
        }
    }
  }

  return result;
}

EffectTable summarizeEffects(const Program &program, const std::vector<FunctionAnalysis> &analyses,
                             const Symbols &symbols, bool entry, const SchedulingIndex *shared, size_t workers) {
  std::optional<SchedulingIndex> own;

  if (!shared) shared = &own.emplace(indexScheduling(program, symbols));

  EffectTable table;
  const auto &index = shared->functions;
  TaskDataCache known;

  for (size_t i = 0; i < program.size(); ++i) {
    const auto &f = program[i];
    auto &summary = table[f.name.text];

    if (!f.nativeSymbol.empty()) {
      summary.unknown = true; // Whatever native code touches is invisible here.
      summary.unsafe = summary.cause = cause(UnsafeCause::NativeFunction, f.name);
      continue;
    }

    auto unsafe = signatureCause(f, symbols, known);
    if (unsafe) {
      summary.unsafe = unsafe;
      continue;
    }

    // The maps are keyed by address, so keep whichever cause comes first in the source.
    auto consider = [&](UnsafeCause::Kind kind, const Token &at, const std::string *name, const Type *type) {
      if (!unsafe || before(at, *unsafe.where)) unsafe = cause(kind, at, name, type);
    };

    for (const auto &[expr, type] : analyses[i].expressionTypes) {
      if (expr->kind == ExprKind::DuckCall) consider(UnsafeCause::ScriptCall, expr->token, nullptr, nullptr);
      else if (expr->kind == ExprKind::Invoke) consider(UnsafeCause::InvokeCall, expr->token, nullptr, nullptr);
      else if (!taskData(type, symbols, &known)) consider(UnsafeCause::SharedValue, expr->token, nullptr, &type);
    }

    for (const auto &[stmt, type] : analyses[i].localTypes)
      if (!taskData(type, symbols, &known)) consider(UnsafeCause::SharedLocal, stmt->token, &stmt->name, &type);

    summary.threadSafe = !unsafe;
    summary.unsafe = unsafe;
  }

  // Least fixpoint: effects only grow, so recursive groups settle on their
  // union. A function is walked again only when a summary it read has grown,
  // instead of rewalking the whole module until a pass changes nothing. The
  // least fixpoint is the same in any order, so passes visit callees before
  // their callers (a post-order of the calls the analysis resolved): most
  // functions then read finished summaries and are walked once. A pass skips
  // functions whose inputs are unchanged; a reader later in the current pass
  // sees the new summary anyway.
  std::vector<size_t> order, rank(program.size()); // Walk position -> function, and back.
  std::vector<size_t> level(program.size());
  std::vector<std::vector<size_t>> callers(program.size());
  {
    std::vector<std::vector<size_t>> callees(program.size());

    for (const auto &[name, i] : index) {
      (void)name;
      std::set<std::string> targets;
      const auto &analysis = analyses[i];

      for (const auto &[call, target] : analysis.callTargets) targets.insert(target);
      for (const auto &[call, value] : analysis.functionValues) targets.insert(value);
      for (const auto &[call, parts] : analysis.constructions)
        for (const auto &part : parts) targets.insert(part.key);

      for (const auto &target : targets)
        if (const auto callee = index.find(target); callee != index.end()) {
          callees[i].push_back(callee->second);
          callers[callee->second].push_back(i);
        }
    }

    // Iterative depth-first search from each function in name order; a
    // function is placed after everything it reaches, except its own cycle.
    std::vector<char> seen(program.size(), 0);

    for (const auto &[name, root] : index) {
      (void)name;

      if (seen[root]) continue;

      seen[root] = 1;
      std::vector<std::pair<size_t, size_t>> stack{{root, 0}}; // Function, next callee to try.

      while (!stack.empty()) {
        const auto node = stack.back().first;

        if (stack.back().second < callees[node].size()) {
          const auto callee = callees[node][stack.back().second++];

          if (!seen[callee]) {
            seen[callee] = 1;
            stack.push_back({callee, 0});
          }

          continue;
        }

        for (const auto child : callees[node])
          if (seen[child] == 2) level[node] = std::max(level[node], level[child] + 1);
        seen[node] = 2;
        order.push_back(node);
        stack.pop_back();
      }
    }
  }

  // Independent subtrees at the same depth can run together. Recursive
  // edges may join peers, so they read the same immutable snapshot and
  // publish their results only once the entire batch has finished.
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return level[a] < level[b]; });
  std::set<size_t> pending; // By walk position.
  for (size_t position = 0; position < order.size(); ++position) {
    rank[order[position]] = position;
    pending.insert(pending.end(), position);
  }

  size_t walks = 0, passes = 0;
  auto walk = [&](size_t i) {
    auto effects = EffectWalker(program[i], analyses[i], symbols, table, !entry, shared->overridden, nullptr).run();
    // Locals sort last and never escape the callee.
    for (auto *set : {&effects.reads, &effects.writes})
      set->erase(set->lower_bound(Resource{}), set->end());
    return effects;
  };
  struct Result {
    std::optional<EffectSet> effects;
    std::exception_ptr failure;
  };
  std::vector<size_t> batch;
  std::vector<Result> results;

  while (!pending.empty()) {
    std::set<size_t> next;
    ++passes;

    for (auto current = pending.begin(); current != pending.end();) {
      const auto depth = level[order[*current]];
      batch.clear();
      while (current != pending.end() && level[order[*current]] == depth)
        batch.push_back(order[*current++]);
      walks += batch.size();
      results.clear();
      results.resize(batch.size());

      // Avoid spinning up workers for small groups, notably long chains
      // that have just one function per level.
      if (batch.size() < 32 || workers == 1) {
        for (size_t k = 0; k < batch.size(); ++k) results[k].effects.emplace(walk(batch[k]));
      } else {
        parallelFor(batch.size(), [&](size_t k) {
          try {
            results[k].effects.emplace(walk(batch[k]));
          } catch (...) {
            results[k].failure = std::current_exception();
          }
        }, workers ? workers : Workers);
      }

      for (size_t k = 0; k < batch.size(); ++k) {
        if (results[k].failure) std::rethrow_exception(results[k].failure);
        const auto i = batch[k];
        auto &effects = *results[k].effects;
        auto &summary = table.at(program[i].name.text);

        if (summary.reads.size() == effects.reads.size() && summary.writes.size() == effects.writes.size() &&
            summary.unknown == effects.unknown && summary.external == effects.external &&
            summary.locks == effects.locks && summary.exclusive == effects.exclusive &&
            summary.bareStatics.size() == effects.bareStatics.size() &&
            summary.unatomicStatics.size() == effects.unatomicStatics.size())
          continue;

        static_cast<EffectSet &>(summary) = std::move(effects);

        for (const auto caller : callers[i])
          if (level[caller] <= depth || !pending.count(rank[caller])) next.insert(rank[caller]);
      }
    }

    pending = std::move(next);
  }

  if (timingEnabled())
    std::fprintf(stderr, "duckc:   effects %zu walks of %zu functions in %zu passes\n", walks, index.size(), passes);

  // Propagate an unsafe callee only to its callers. Visit callees first so
  // only back edges in recursive groups normally need a second visit.
  auto check = order;
  for (size_t next = 0; next < check.size(); ++next) {
    const auto i = check[next];
    auto &summary = table.at(program[i].name.text);
    if (!summary.threadSafe) continue;
    // Calls are keyed by address: blame the first unsafe one in the source.
    const Expr *first = nullptr;
    for (const auto &[call, target] : analyses[i].callTargets) {
      const auto callee = table.find(target);
      if ((callee == table.end() || !callee->second.threadSafe) && (!first || before(call->token, first->token)))
        first = call;
    }
    if (!first) continue;
    const auto &target = analyses[i].callTargets.at(first);
    summary.threadSafe = false;
    summary.unsafe = cause(table.count(target) ? UnsafeCause::UnsafeCall : UnsafeCause::OpaqueCall, first->token, &target);
    for (const auto caller : callers[i])
      if (next >= order.size() || rank[caller] < rank[i]) check.push_back(caller);
  }

  return table;
}

namespace {
// Decides whether running a function can release a tracked object that it
// did not create: destroy an owner's object, or run code that might. Only
// forms known to be harmless pass, so anything new or unusual counts as
// releasing and keeps the caller's uses (heap$pin) in place.
class ReleaseCheck {
  const FunctionAnalysis &a;
  const Symbols &symbols;
  bool library;
  const SchedulingIndex &index;
  const std::vector<char> &releasing;

  // Storage of this type runs cleanup code, possibly a destructor, when it
  // is overwritten or dies.
  bool cleansUp(const Type &type) const { return type.role == Type::Owner || symbols.needsCleanup(type); }
  bool statements(const Stmts &list) const {
    for (const auto &s : list)
      if (statement(*s)) return true;

    return false;
  }

public:
  ReleaseCheck(const FunctionAnalysis &a, const Symbols &symbols, bool library, const SchedulingIndex &index,
               const std::vector<char> &releasing)
      : a(a), symbols(symbols), library(library), index(index), releasing(releasing) {}
  // Whether this call runs only code that releases nothing.
  bool safeCall(const Expr &e) const {
    if (a.mathCalls.count(&e)) return true;
    if (a.indirectCalls.count(&e) || a.constructions.count(&e) || a.reinitializations.count(&e)) return false;

    const auto target = a.callTargets.find(&e);

    // Imported and native calls have no visible body. Their callers must
    // also keep pins in place, even through several layers of local calls.
    if (target == a.callTargets.end()) return false;
    const auto body = index.functions.find(target->second);
    if (body == index.functions.end() || releasing[body->second]) return false;

    // An override has a body of its own, which nothing here has checked.
    const auto &key = target->second;

    return !(dispatched(key, true) &&
             (library || index.overridden.count(methodKey(key.substr(0, key.rfind('.')), memberName(key)))));
  }
  bool expression(const Expr &e) const {
    switch (e.kind) {
    case ExprKind::Binary:
    case ExprKind::Bool:
    case ExprKind::Call:
    case ExprKind::Cast:
    case ExprKind::Char:
    case ExprKind::Conditional:
    case ExprKind::Index:
    case ExprKind::Int:
    case ExprKind::Member:
    case ExprKind::Name:
    case ExprKind::Null:
    case ExprKind::Real:
    case ExprKind::Text:
    case ExprKind::TypeMember:
    case ExprKind::Unary: break;
    default: return true;
    }

    if (a.properties.count(&e) || a.indirectCalls.count(&e)) return true;
    if (e.kind == ExprKind::Call && !safeCall(e)) return true;

    // A temporary container with a destructor runs it when the statement ends.
    if (const auto type = a.expressionTypes.find(&e);
        type != a.expressionTypes.end() && recordValue(type->second) && symbols.needsCleanup(type->second))
      return true;

    if (e.receiver && expression(*e.receiver)) return true;

    for (const auto &argument : e.args)
      if (expression(*argument)) return true;

    return !e.bindings.empty();
  }
  bool statement(const Stmt &s) const {
    switch (s.kind) {
    case StmtKind::Expr:
    case StmtKind::If:
    case StmtKind::While:
    case StmtKind::Do:
    case StmtKind::For:
    case StmtKind::RangeFor:
    case StmtKind::Return:
    case StmtKind::Break:
    case StmtKind::Continue:
    case StmtKind::Let: break;
    default:
      if (assignmentOperator(s.kind) == Tok::Empty) return true;
    }

    if (s.kind == StmtKind::Let) {
      const auto local = a.localTypes.find(&s);

      if (local == a.localTypes.end() || cleansUp(local->second)) return true;
      // Even a plain container may run an implicit constructor or a field
      // initializer that calls arbitrary Duck code.
      if (!s.expr && recordValue(local->second) && symbols.runtimeDefaults(local->second.record)) return true;
    }

    if (s.target) {
      const auto type = a.expressionTypes.find(s.target.get());

      if (type == a.expressionTypes.end() || cleansUp(type->second) || expression(*s.target)) return true;
    }

    if (s.expr && expression(*s.expr)) return true;

    for (const auto &label : s.labels)
      if (expression(*label)) return true;

    if ((s.initializer && statement(*s.initializer)) || (s.step && statement(*s.step))) return true;

    return statements(s.body) || statements(s.alternate);
  }
  bool function(const Function &f) const {
    if (!f.nativeSymbol.empty() || f.generated || f.script) return true;

    // A by-value parameter dies when the function returns.
    for (const auto &p : f.params)
      if (!p.reference && cleansUp(p.type)) return true;

    return statements(f.body);
  }
};
} // namespace

void markReleaseFreeCalls(const Program &program, std::vector<FunctionAnalysis> &analyses, const Symbols &symbols,
                          bool entry, const SchedulingIndex &index) {
  // Inspect each body once. A local release taints all callers, whereas a
  // recursive group with no path to a release stays release-free.
  std::vector<char> releasing(program.size());
  std::vector<std::vector<size_t>> callers(program.size());
  std::vector<size_t> pending;
  for (size_t i = 0; i < program.size(); ++i) {
    if (ReleaseCheck(analyses[i], symbols, !entry, index, releasing).function(program[i])) {
      releasing[i] = 1;
      pending.push_back(i);
      continue;
    }
    for (const auto &[call, target] : analyses[i].callTargets)
      if (auto body = index.functions.find(target); body != index.functions.end())
        callers[body->second].push_back(i);
  }

  for (size_t next = 0; next < pending.size(); ++next)
    for (const auto caller : callers[pending[next]])
      if (!releasing[caller]) {
        releasing[caller] = 1;
        pending.push_back(caller);
      }

  for (auto &analysis : analyses) {
    const ReleaseCheck check(analysis, symbols, !entry, index, releasing);

    for (const auto &[call, target] : analysis.callTargets)
      if (check.safeCall(*call)) analysis.releaseFreeCalls.insert(call);
  }
}

namespace {
// Whether a `${ }` block appears anywhere in a function, lambda bodies included.
struct OrderedFinder {
  bool found = false;
  void operator()(const Stmt &s) { found = found || s.kind == StmtKind::Ordered; }
  void operator()(const Expr &e) {
    if (e.lambda)
      for (const auto &s : e.lambda->body) visitStatement(*s, *this, *this);
  }
};
} // namespace

void planOrderedBlocks(const Function &function, const EffectTable &effects, const Symbols &symbols,
                       FunctionAnalysis &analysis, bool entry, bool parallel, const SchedulingIndex *shared) {
  if (!function.nativeSymbol.empty()) return;

  std::optional<SchedulingIndex> own;

  if (!shared) shared = &own.emplace(indexScheduling(Program{}, symbols));

  // The walks only plan the locks of `${ }` blocks, so a function without one
  // has none to plan.
  OrderedFinder finder;

  for (const auto &s : function.body) visitStatement(*s, finder, finder);

  Recording recording;
  recording.effects = false; // Only the lock plans are kept.

  if (finder.found) {
    EffectWalker(function, analysis, symbols, effects, !entry, shared->overridden, &recording).run();

    // A task body captures nothing, so its `${ }` blocks can name their locks
    // like any function's, rather than taking the scheduler-wide exclusion
    // that other lambdas' blocks take.
    for (const auto *task : analysis.detached)
      EffectWalker(*task->args[0]->lambda, analysis, symbols, effects, !entry, shared->overridden, &recording)
          .forTask(*task)
          .run();
  }

  analysis.orderedLocks = std::move(recording.ordered);
  if (!analysis.parallelGroups.empty()) {
    EffectWalker(function, analysis, symbols, effects, !entry, shared->overridden, nullptr).validateGroups();
    analysis.parallelWorkers = parallel;
  }
}

namespace {
// Whether a value of type can lead to a tracked heap object.
bool holdsHeapReference(const Type &type, const Symbols &symbols, std::set<std::string> &seen) {
  if (type.depth) return type.role != Type::Raw;
  if (type.element && holdsHeapReference(*type.element, symbols, seen)) return true;
  if (type.key && holdsHeapReference(*type.key, symbols, seen)) return true;
  if (!recordValue(type) || !seen.insert(type.record).second) return false;

  for (const auto &field : symbols.records.at(type.record).fields)
    if (holdsHeapReference(field.type, symbols, seen)) return true;

  return false;
}
// Data whose bytes are the whole value: copying them shares nothing.
bool copiedByValue(const Type &type, const Symbols &symbols) {
  if (plainValue(type)) return true;
  if (fixedArray(type)) return copiedByValue(*type.element, symbols);
  if (!recordValue(type) || symbols.destructible(type.record)) return false;

  for (const auto &field : symbols.records.at(type.record).fields)
    if (!field.scope.empty() || !copiedByValue(field.type, symbols)) return false;

  return true;
}
} // namespace

bool atomicStatic(const Type &type) {
  if (type.depth || type.role != Type::Raw) return false;
  if (type == Type::Bool || floating(type) || enumValue(type)) return true;

  const auto width = integerWidth(type);
  return width == 8 || width == 16 || width == 32 || width == 64;
}

bool taskShareable(const Type &type, const Symbols &symbols) {
  return (managedText(type) && !type.depth && type.role == Type::Raw) || copiedByValue(type, symbols);
}

bool taskMovable(const Type &type, const Symbols &symbols) {
  if (channelValue(type) || taskValue(type)) return true;
  if (dynamicArray(type)) return copiedByValue(*type.element, symbols);
  if (collectionValue(type))
    return !markupValue(type) && copiedByValue(*type.element, symbols) &&
           (!type.key || copiedByValue(*type.key, symbols));

  if (type.depth == 1 && type.role == Type::Owner) return copiedByValue(type.pointee(), symbols);

  return false;
}

std::set<std::string> checkTaskStatics(const std::vector<const Function *> &functions,
                                       const std::vector<FunctionAnalysis> &analyses, const EffectTable &effects,
                                       const Symbols &symbols, bool entry, const SchedulingIndex *shared) {
  struct Task {
    const Expr *start;
    std::set<std::string> bare, all, unatomic;
  };
  // Every mutable static an effect set reads or writes, inside ${ } or not.
  auto touchedStatics = [&](const EffectSet &set) {
    std::set<std::string> names;

    for (const auto *resources : {&set.reads, &set.writes})
      for (const auto &resource : *resources)
        if (resource.kind == Resource::Static && !symbols.statics.at(resource.root).constant)
          names.insert(resource.root);

    names.insert(set.bareStatics.begin(), set.bareStatics.end());
    return names;
  };
  std::vector<Task> tasks;
  // Call sites inside task bodies, and functions used as values, which can be
  // called from anywhere.
  std::set<const Expr *> inTask;
  std::set<std::string> escaping;
  std::optional<SchedulingIndex> own;

  for (size_t i = 0; i < functions.size(); ++i) {
    for (const auto &[expr, target] : analyses[i].functionValues) {
      (void)expr;
      escaping.insert(target);
    }

    for (const auto *start : analyses[i].detached) {
      if (!shared) shared = &own.emplace(indexScheduling(Program{}, symbols));

      const auto &body = *start->args[0]->lambda;
      auto mark = [&](const Expr &e) { inTask.insert(&e); };
      auto ignore = [](const Stmt &) {};

      for (const auto &s : body.body) visitStatement(*s, mark, ignore);

      auto found =
          EffectWalker(body, analyses[i], symbols, effects, !entry, shared->overridden, nullptr).forTask(*start).run();
      tasks.push_back({start, found.bareStatics, touchedStatics(found), found.unatomicStatics});
    }
  }

  if (tasks.empty()) return {};

  // Statics some code uses bare in a way one atomic operation cannot cover.
  std::set<std::string> unatomic;

  for (const auto &task : tasks) unatomic.insert(task.unatomic.begin(), task.unatomic.end());

  for (const auto *function : functions)
    if (const auto summary = effects.find(function->name.text); summary != effects.end())
      unatomic.insert(summary->second.unatomicStatics.begin(), summary->second.unatomicStatics.end());

  // A shared word-sized static every bare use of which is one load, one store
  // or one update: each access is made atomic, so no access races.
  std::set<std::string> atomics;
  auto atomicOk = [&](const std::string &name) {
    if (!atomicStatic(symbols.statics.at(name).type) || unatomic.count(name)) return false;

    atomics.insert(name);
    return true;
  };

  // Who calls each function: a task body, or another function by name.
  std::map<std::string, std::set<std::string>> callers;
  std::set<std::string> calledFromTask;

  for (size_t i = 0; i < functions.size(); ++i)
    for (const auto &[call, target] : analyses[i].callTargets)
      if (inTask.count(call)) calledFromTask.insert(target);
      else callers[target].insert(functions[i]->name.text);

  // Greatest fixpoint: a function belongs to the tasks when only task bodies
  // and other such functions call it, and it is never passed around as a value.
  std::set<std::string> taskOnly;

  for (const auto &name : calledFromTask)
    if (!escaping.count(name)) taskOnly.insert(name);

  for (bool changed = true; changed;) {
    changed = false;

    for (auto it = taskOnly.begin(); it != taskOnly.end();) {
      bool owned = true;

      if (const auto found = callers.find(*it); found != callers.end())
        for (const auto &caller : found->second)
          if (!taskOnly.count(caller)) owned = false;

      if (owned) {
        ++it;
        continue;
      }

      it = taskOnly.erase(it);
      changed = true;
    }
  }

  auto shown = [](std::string name) {
    if (const auto at = name.find(".$"); at != std::string::npos) name.erase(at + 1, 1);
    return name;
  };
  auto rule = [&](const std::string &name) {
    std::string text = "a static shared with a task needs ${ } around every access to it, in the task and outside it; "
                       "put each access to '" + name + "' in a ${ } block, or leave the static to the task alone";

    if (atomicStatic(symbols.statics.at(name).type))
      text += "; or touch it at most once per statement everywhere (x += 1 rather than x = x + 1, and never by "
              "reference), and every access is made atomic";

    return text;
  };

  // A static touched by a task and by other code is shared, and every access
  // to it must then be inside ${ }: a lock taken on one side only orders nothing.
  for (size_t t = 0; t < tasks.size(); ++t) {
    const auto &task = tasks[t];

    for (const auto &name : task.all) {
      // A heap reference read out of a static would outlive any lock around
      // the read, and heap objects are pinned and freed on one thread.
      if (std::set<std::string> seen; holdsHeapReference(symbols.statics.at(name).type, symbols, seen))
        fail(task.start->token, "this task uses static '" + name + "' (" +
                                    typeName(symbols.statics.at(name).type) +
                                    "), which holds heap objects; only the main thread may use it. Move the data "
                                    "the task needs into it with P[::x]{ }, or send it over a channel");

      for (size_t i = 0; i < functions.size(); ++i) {
        const auto &function = *functions[i];

        if (taskOnly.count(function.name.text)) continue;

        const auto summary = effects.find(function.name.text);

        if (summary == effects.end() || !touchedStatics(summary->second).count(name)) continue;

        const auto where = "'" + shown(function.name.text) + "' (" + sourcePath(function.name.source) + ":" +
                           std::to_string(function.name.line) + ")";

        if (task.bare.count(name) && !atomicOk(name))
          fail(task.start->token, "this task uses static '" + name + "' outside ${ }, and " + where +
                                      " uses it too; " + rule(name));

        if (summary->second.bareStatics.count(name) && !atomicOk(name))
          fail(task.start->token, where + " uses static '" + name + "' outside ${ }, and this task uses it too; " +
                                      rule(name));
      }

      for (size_t other = 0; other < t; ++other)
        if (tasks[other].all.count(name) && (task.bare.count(name) || tasks[other].bare.count(name)) &&
            !atomicOk(name))
          fail(task.start->token, "this task and the one at line " + std::to_string(tasks[other].start->token.line) +
                                      " both use static '" + name + "', and one of them outside ${ }; " + rule(name));
    }
  }

  return atomics;
}

void scheduleTasks(const Program &program, size_t index, const EffectTable &effects, const Symbols &symbols,
                   std::vector<FunctionAnalysis> &analyses, bool entry, const SchedulingIndex *shared) {
  const auto &function = program[index];

  if (!function.nativeSymbol.empty() || analyses[index].callTargets.empty()) return;

  std::optional<SchedulingIndex> own;

  if (!shared) shared = &own.emplace(indexScheduling(program, symbols));

  CostModel cost(program, analyses, symbols, shared->functions, index);
  if (!Scheduler::anyCandidate(function, analyses[index], effects, cost)) return;
  Scheduler(function, effects, analyses[index], cost, symbols, !entry, shared->overridden).run();
}
} // namespace duck
