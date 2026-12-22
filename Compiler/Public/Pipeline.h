#pragma once
#include "Syntax.h"
#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <optional>
#include <tuple>
#include <type_traits>

namespace duck {
// Stage artifacts belong to the caller. No stage uses global mutable state,
// except the table of source paths that tokens index (see SourceId).
// A comment: where its marker is, and its text without the markers.
struct Comment {
  int line, column;
  std::string text;
};
// With `comments`, also keeps the comments, which are no tokens; a source that
// fails to lex leaves those before the error.
std::vector<Token> lex(const std::string &source, SourceId sourceName = 0, std::vector<Comment> *comments = nullptr);
// Collects type names across all units, qualified by the static bodies that
// enclose them (`Name.Space`). An enum name is recorded both as Name and as
// #@Name so the parser can tell enums from containers.
void collectContainerNames(const std::vector<Token> &tokens, std::set<std::string> &names);
// One brace block of a container declaration. `Player { } #{ } T{ }` is one
// fragment with three blocks.
enum class BlockKind : std::uint8_t { Instance, Static, Getter, Setter, Test, Enum };
struct Block {
  BlockKind kind;
  int line, endLine;
};
// One declaration of a container or enum. The same name can have several, in
// one file or many: they merge.
struct Fragment {
  std::string name; // Qualified, as in Game.Inner.
  bool isEnum = false;
  int line, endLine; // The header line through the last block's closing brace.
  std::vector<Block> blocks;
};
// Finds one file's container and enum declarations where collectContainerNames
// does, so it also works on a file that does not parse.
std::vector<Fragment> collectFragments(const std::vector<Token> &tokens);
// A #define value. Defines are typed so #if never guesses what a word means.
struct DefineValue {
  enum Kind : std::uint8_t { Bool, Integer, Text } kind = Bool;
  bool truth = false;
  long long number = 0;
  std::string text;
};
using Defines = std::map<std::string, DefineValue>;
// Adds a define written as on duckc's command line: NAME=VALUE, with true,
// false, an integer, or text in double quotes (taken as it is, no escapes).
// Throws std::runtime_error when it is none of these or the name is taken.
void addDefine(Defines &defines, const std::string &argument);
// Resolves #define, #if, and #else over one file's tokens, before any names
// are collected, so an inactive branch publishes nothing. A define is visible
// from its line to the end of its file and to nothing but #if and #define.
// `given` holds those from outside the file, which it may not define again.
std::vector<Token> preprocess(std::vector<Token> tokens, const Defines &given = {});
// The code of one #if or #else, from its '{' to its '}'.
struct Branch {
  int line, column, endLine, endColumn;
  std::string condition; // As written: "#if MCP", or "#else of #if MCP".
  // Unknown when the condition has no value here, as without the project's flags.
  enum State : std::uint8_t { On, Off, Unknown } state;
};
// What preprocess() leaves out, for tools that read all code of a file.
struct Branches {
  std::vector<Branch> regions; // An outer one before those inside it.
  // The whole file again with other branches taken, as often as it needs for
  // every branch to be in one of them. Each could be compiled by itself, so
  // what two branches both declare never clashes.
  std::vector<std::vector<Token>> others;
  std::vector<Token> directives; // What follows #define and #if: flags and their values.
};
// Returns the same tokens, with the first branch taken for an unknown
// condition, and a #define it cannot make sense of ignored.
std::vector<Token> preprocess(std::vector<Token> tokens, const Defines &given, Branches &all);
// A macro is kept as syntax: its parameter types and body stay tokens until a
// call expands them in the caller's grammar context.
struct MacroParameter {
  std::vector<Token> type;
  Token name;
};
struct Macro {
  Token name;
  std::vector<MacroParameter> parameters;
  std::vector<Token> body; // Between the braces.
};
using MacroTable = std::map<std::string, Macro>; // By qualified name.
// Collects macros from file scope and container bodies across all units, so
// calls may precede definitions and cross files.
void collectMacros(const std::vector<Token> &tokens, MacroTable &macros);
// The compiler needs both, so scan each scope only once.
void collectNamesAndMacros(const std::vector<Token> &tokens, std::set<std::string> &names, MacroTable &macros);
Program parse(std::vector<Token> tokens);
Program parse(std::vector<Token> tokens, const std::set<std::string> &names);
Program parse(std::vector<Token> tokens, const std::set<std::string> &names, const MacroTable &macros);
// Parses in place and leaves `tokens` as they were given, macro calls
// unexpanded, so an interface can be made from them without a copy. They are
// given back when parsing throws, too.
// `written` asks for Program::written.
Program parseKeeping(std::vector<Token> &tokens, const std::set<std::string> &names, const MacroTable &macros,
                     bool written = false);
// Interface files (.dki) let a dependent module skip lexing and most parsing
// of its dependencies. One holds each source file's preprocessed tokens with
// the function bodies emptied that an importer never reads; the bodies kept
// are those an importer derives signature facts from (ownership of a pointer
// result, non-escaping heap pointer parameters, markup fields). `unit` is
// the parse of `tokens`, which are emptied in place and returned.
// `key` identifies the inputs the file was made from.
std::vector<Token> interfaceTokens(std::vector<Token> tokens, const Program &unit);
std::string writeInterface(const std::string &key, const std::vector<std::vector<Token>> &files);
// One source file of an interface. Its tokens have no source yet: the caller
// registers the path, on one thread, and stamps its index onto them.
struct InterfaceFile {
  std::string source;
  std::vector<Token> tokens;
};
std::vector<InterfaceFile> readInterface(const std::string &text, const std::string &path, std::string &key);
// Sets the source of every token to the given file.
inline void stampSource(std::vector<Token> &tokens, SourceId source) {
  for (auto &t : tokens) t.source = source;
}
// Keep units in input order. Combining is a barrier before declaration
// collection.
Program combineUnits(std::vector<Program> units);

std::string typeName(Type type);
// A constructor is an instance method keyed by its parameter types, as in
// `Gun.$$new$int` for Gun(int ammo) and `Gun.$$new` for Gun(); a partial
// constructor, `-Entity(World w)`, is `Entity.$$part$World`; the destructor
// is `Gun.$$destroy`. Source identifiers cannot contain '$', so these never
// collide with user members. Type names are escaped so the key has no '.'.
inline std::string constructorKey(const std::string &record, const std::vector<Parameter> &params,
                                  bool partial = false) {
  std::string member = partial ? "$part" : "$new";

  for (const auto &p : params) {
    member += '$';

    for (unsigned char c : typeName(p.type)) {
      if (std::isalnum(c)) member += char(c);
      else if (c == '_') member += "__";
      else if (c == '.') member += "_d";
      else if (c == '*') member += "_p";
      else member += "_x" + std::to_string(int(c));
    }

    if (p.reference) member += "_r";
  }

  return methodKey(record, member);
}
inline std::string destructorKey(const std::string &record) { return methodKey(record, "$destroy"); }
// An instance method written in source, as opposed to a constructor,
// destructor, or generated initializer. It can be overridden, and it takes
// its receiver's dispatch table as a hidden parameter after the receiver.
inline bool dispatched(const std::string &key, bool method) {
  return method && memberName(key).find('$') == std::string::npos;
}
// A reference parameter of container type, outside native functions, takes
// the dispatch table of the object it refers to as a hidden parameter after
// it, so calls through it reach the object's overrides.
inline bool carriesTable(const Parameter &parameter) {
  return parameter.reference && recordValue(parameter.type);
}
// A dispatch table describes one object of dynamic type `record` as seen
// through the parent state at `path` (empty for the object itself). Its
// layout, for the container B at path, is:
//   i64 the byte offset of path within record,
//   i64 the length of path, zero only for the whole object,
//   ptr the type descriptor of record, for duck calls,
//   ptr the table for each of B's parents, in order,
//   then, for each name of dispatchNames(B): ptr the final overrider,
//   i64 the byte offset of the overrider's receiver within record, and
//   ptr the overrider's own table.
using DispatchTable = std::pair<std::string, std::vector<size_t>>;
// One construction part of a container: the partial or regular
// constructors of the container or of a parent embedded at `path`. Any one
// overload completes the part; `automatic` is the zero-argument overload,
// which runs when no other is chosen, or empty.
struct ConstructionPart {
  std::vector<size_t> path;
  std::string record;
  bool partial = false;
  std::vector<std::string> overloads;
  std::string automatic;
  // Its position in Symbols::parts(record), which is its bit in a set of parts.
  std::uint32_t index = 0;
  // How diagnostics name the part, such as -Entity(...) or Gun(...).
  std::string text() const { return (partial ? "-" : "") + record + "(...)"; }
};
// One constructor run during a construction or completion: the overload,
// the parent path it applies to, and the call arguments it takes.
struct PartCall {
  std::vector<size_t> path;
  std::string key;
  size_t first = 0, count = 0;
};
struct Signature {
  Type result;
  std::vector<Parameter> parameters;
  std::string nativeSymbol;
  Token declaration;
  std::set<size_t> nonescapingParameters;
  bool method = false;
  bool protectedAccess = false;
  bool inferred = false; // An accessor whose property type is not known yet.
  std::vector<Tag> tags;
  // What a function with an owner-role result can hand back: ownership
  // (return ::x) and a tracked alias (return x). resolveReturnRoles fills these.
  bool owns = false;
  bool lends = false;
};
// The text a duck call site and a method descriptor compare: "void(float,int&)".
inline std::string signatureText(const Type &result, const std::vector<Parameter> &parameters, size_t first) {
  std::string text = typeName(result) + "(";

  for (size_t i = first; i < parameters.size(); ++i)
    text += (i > first ? "," : "") + typeName(parameters[i].type) + (parameters[i].reference ? "&" : "");

  return text + ")";
}
// One member of a type descriptor. Fields come first in layout order, then
// methods in dispatch order; inherited members keep their declaring parent.
struct TypeMember {
  std::string name, key, declaring; // key is empty for a field.
  bool isProtected = false;
  std::vector<size_t> path; // A field's indices, or a method's receiver state.
  std::vector<Tag> tags;
  const Signature *signature = nullptr; // Null for a field.
  Type type;                            // A field's type.
};
// Property accessors are instance methods named get-Name and set-Name, so
// they override, dispatch, and inherit like other methods.
inline std::string getterKey(const std::string &record, const std::string &property) {
  return methodKey(record, "get-" + property);
}
inline std::string setterKey(const std::string &record, const std::string &property) {
  return methodKey(record, "set-" + property);
}
// `T [K key] { ... }` in a container body declares how `x[key]` reads: an
// instance method named index-K, one per key type, so a container can be
// indexed by text and by number without overloading.
inline std::string indexerKey(const std::string &record, const std::string &keyType) {
  return methodKey(record, "index-" + keyType);
}
// The property an accessor key belongs to, or empty for other functions.
inline std::string propertyName(const std::string &key) {
  const auto member = memberName(key);
  return member.rfind("get-", 0) == 0 || member.rfind("set-", 0) == 0 ? member.substr(4) : "";
}
// A resolved enum. Values are in member order: signed decimal integers, LLVM
// hexadecimal floating constants, or UTF-8 text, depending on the type.
struct EnumInfo {
  Token declaration;
  Type type;
  std::vector<Token> members;
  std::vector<std::string> values;
  bool attribute = false; // Marked [args]: members can be used as attributes.
  size_t find(const std::string &member) const {
    size_t i = 0;

    while (i < members.size() && members[i].text != member) ++i;

    return i;
  }
};
// Where an instance member lives: field indices from the searched container
// down through parent views, and the container that declares the member.
struct MemberPath {
  std::vector<size_t> indices;
  std::string declaring;
  const Parameter *field = nullptr; // Null for a method.
};
// A static field's single storage location, keyed by its qualified name.
struct StaticInfo {
  Token declaration;
  Type type;
  bool constant = false;
  bool protectedAccess = false;
  const Expr *initializer = nullptr; // Refers to the input AST.
  bool imported = false;             // Storage is defined by another module.
  std::string value;                 // LLVM constant, set by resolveStaticInitializers.
  size_t order = 0;                  // Declaration order within its module.
  bool runtime = false;              // Initialized by a generated $eval before Main.
  Usings usings;                     // Visible where the field was declared.
  std::string scope;                 // A `[@Name]` field's scope, with its declared type.
  Type scopedType = Type::Void;
};
inline bool hasField(const Record &record, const std::string &name) {
  for (const auto &field : record.fields)
    if (field.name.text == name) return true;

  return false;
}
// What a module destroys at a normal exit, after every task has stopped.
// UserCode runs only cleanup that reaches a destructor or closes a file, and
// leaves memory to the system, as a release build does.
enum class ExitCleanup : std::uint8_t { None, UserCode, Full };
struct ConstantAnalyses;
struct Symbols : std::map<std::string, Signature> {
  std::map<std::string, Record> records;
  // Filled bottom-up after inline cycles have been rejected. Body workers
  // only read these. Standalone stages can still query uncached symbols.
  struct Layout {
    uint64_t bytes = 0, alignment = 1, scalars = 0;
    bool managed = false, destructible = false, zero = false, defaults = false;
    std::optional<bool> runtime;
  };
  std::unordered_map<std::string, Layout> layouts;
  Layout storage(const Type &type, const Token &at) const;
  std::map<std::string, EnumInfo> enums;
  std::map<std::string, StaticInfo> statics;
  ExitCleanup exitCleanup = ExitCleanup::Full;
  std::shared_ptr<ConstantAnalyses> constants; // Kept only when set.
  // The Exec table, keyed by sourceKey: this module's source files, the
  // hidden function of each one with statements, and its dependencies' files.
  std::set<std::string> sources, importedSources;
  std::map<std::string, std::string> scripts;
  // The hidden function an Exec call runs, or null for a file with no
  // statements. Rejects computed paths and files outside this module.
  const std::string *execTarget(const Expr &call) const;
  // Member lookup searches the container itself, then each parent left to
  // right, depth first, so the leftmost parent wins an overlap.
  bool findField(const std::string &record, const std::string &name, MemberPath &path) const;
  const_iterator findMethod(const std::string &record, const std::string &name,
                            MemberPath &path) const;
  bool derivesFrom(const std::string &record, const std::string &ancestor) const;
  // How many first-parent steps lead from record to a container without
  // parents. A first parent's state starts the container's own, so every
  // container on that chain shares the object's address.
  size_t firstParentDepth(const std::string &record) const;
  // Whether ancestor is on record's chain of first parents (and not record).
  bool firstParentAncestor(const std::string &record, const std::string &ancestor) const;
  // How many times base occurs among record's parents, transitively, and
  // the parent-view path to its first occurrence, left to right, depth first.
  size_t parentPath(const std::string &record, const std::string &base, std::vector<size_t> &path) const;
  // The container whose state sits at a parent-view path within record.
  std::string recordAt(std::string record, const std::vector<size_t> &path) const;
  // Overridable method names visible in a container, its own and inherited,
  // sorted: the order of its dispatch table's method slots.
  std::vector<std::string> dispatchNames(const std::string &record) const;
  // The method `name` runs for an object of type record seen through the
  // parent state at path: the most derived declaration on the path, else
  // what that parent state's own lookup finds. Returns its key and the path
  // of its receiver within record.
  DispatchTable overrider(const std::string &record, const std::vector<size_t> &path,
                          const std::string &name) const;
  // Fields an instance method may name directly, inherited ones included,
  // with each name bound to its highest-priority declaration.
  std::vector<MemberPath> visibleFields(const std::string &record) const;
  // Every member the container's type descriptor lists.
  std::vector<TypeMember> members(const std::string &record) const;
  // A container holding string, name, or big storage anywhere in its layout,
  // nested containers and parents included. Copies retain and cleanup releases.
  bool managedRecord(const std::string &record) const;
  // Whether an object of type holder can contain, or own through any chain of
  // owning fields, an object of type held; holder itself counts.
  bool canOwn(const std::string &holder, const std::string &held) const;
  // A container whose construction evaluates defaults at run time, in its
  // own fields, nested containers, or parents.
  bool runtimeDefaults(const std::string &record) const;
  // The container's own constructor keys, not inherited ones, regular or partial.
  std::vector<std::string> constructors(const std::string &record, bool partial = false) const;
  // Construction parts in run order: each parent's parts, left to right and
  // depth first, then the container's partial part, then its regular part.
  std::vector<ConstructionPart> parts(const std::string &record) const;
  // The zero-argument constructor's key, or empty when there is none.
  std::string defaultConstructor(const std::string &record) const {
    const auto key = constructorKey(record, {});
    return count(key) ? key : "";
  }
  // A container with a destructor, or with one anywhere in its layout
  // (fields and parents). Such values are move-only and destroyed once.
  bool destructible(const std::string &record) const;
  bool managed(const Type &type) const {
    return managedValue(type) || funcValue(type) || trackedAlias(type) ||
           (recordValue(type) && managedRecord(type.record));
  }
  // Whether cleaning up a value of type can run a destructor or close a file.
  bool runsUserCode(const Type &type) const;
  // Whether a static of type gets a $fini under exitCleanup. Tasks end in the
  // task runtime's own exit handler.
  bool finalized(const Type &type) const {
    if (exitCleanup == ExitCleanup::None || taskValue(type)) return false;
    if (exitCleanup == ExitCleanup::UserCode) return runsUserCode(type);
    return type.role == Type::Owner || needsCleanup(type);
  }
  // Storage that must release, destroy, or free something when it dies.
  bool needsCleanup(const Type &type) const {
    return managedValue(type) || funcValue(type) || trackedAlias(type) || collectionValue(type) || fileValue(type) ||
           taskValue(type) || channelValue(type) || dynamicArray(type) || (fixedArray(type) && needsCleanup(*type.element)) ||
           (recordValue(type) && (managedRecord(type.record) || destructible(type.record)));
  }
  // Values that cannot be copied, only moved: they own heap storage or
  // something destroyed exactly once.
  bool moveOnly(const Type &type) const {
    return collectionValue(type) || fileValue(type) || taskValue(type) || channelValue(type) || dynamicArray(type) ||
           (fixedArray(type) && needsCleanup(*type.element)) || (recordValue(type) && destructible(type.record));
  }
  // Values whose default is all zero bits: plain scalars, and containers
  // without constructors, defaults, or anything to clean up.
  bool zeroDefault(const Type &type) const;
  void validateType(const Type &type, const Token &token) const {
    if (funcValue(type)) {
      if (!type.signature) return; // Inferred from the initializer.

      validateType(type.signature->result, token);

      for (const auto &parameter : type.signature->parameters) validateType(parameter.type, token);

      return;
    }

    if (arrayValue(type)) {
      const auto &element = *type.element;
      const bool plain = trackedAlias(element) ||
                         (!element.depth && (numeric(element) || element == Type::Bool || element == Type::Char ||
                                             enumValue(element) || managedValue(element) || funcValue(element) ||
                                             decimalValue(element) || calendarValue(element)));

      if (!plain && !recordValue(element) && !arrayValue(element))
        fail(token, "an array cannot hold " + typeName(element) +
                        "; elements are numbers, bool, char, enums, string, name, big, tiny, dates and times, "
                        "func, containers, and arrays");

      validateType(element, token);
      if (fixedArray(type)) storage(type, token);
      return;
    }

    if (channelValue(type)) {
      // Elements cross threads by value: plain values, text, and containers
      // or fixed arrays of plain values, which Semantics checks where the
      // channel is used, once every container is known.
      const auto &t = *type.element;

      if (t.depth || !(numeric(t) || t == Type::Bool || t == Type::Char || enumValue(t) || managedText(t) ||
                       recordValue(t) || fixedArray(t)))
        fail(token, "a channel cannot hold " + typeName(t) +
                        "; elements are numbers, bool, char, enums, string, name, and containers or fixed "
                        "arrays of plain values");

      validateType(t, token);
      return;
    }

    if (collectionValue(type)) {
      // Elements are plain values or reference-counted text and big
      // integers; keys must also compare by value.
      auto element = [&](const Type &t) {
        if (elementValue(t)) return markupValue(type);
        if (trackedAlias(t)) return !gridValue(type);

        return !t.depth && (numeric(t) || t == Type::Bool || t == Type::Char || enumValue(t) ||
                            managedValue(t) || decimalValue(t) || calendarValue(t));
      };
      auto key = [](const Type &t) {
        return !t.depth && (integral(t) || t == Type::Bool || t == Type::Char || enumValue(t) ||
                            managedValue(t) || calendarValue(t));
      };

      if (!element(*type.element))
        fail(token, std::string(gridValue(type) ? "a grid" : "a collection") + " cannot hold " +
                        typeName(*type.element) +
                        "; elements are numbers, bool, char, enums, string, name, big, tiny, dates and times, "
                        "and heap references");

      if (gridValue(type)) return validateType(*type.element, token);

      if (type.key && !key(*type.key))
        fail(token, "a pair cannot be keyed by " + typeName(*type.key) +
                        "; keys are integers, bool, char, enums, string, name, big, and dates and times");

      validateType(*type.element, token);

      if (type.key) validateType(*type.key, token);

      return;
    }

    if (type.base == Type::Record && !records.count(type.record))
      fail(token, "unknown container '" + type.record + "'");

    if (type.base == Type::Enum && !enums.count(type.record))
      fail(token, "unknown enum '" + type.record + "'");
  }
};
// One spelling per file, for matching Exec paths against input paths.
std::string sourceKey(const std::string &path);
// Merges fragments by name in input order, then assigns implicit values.
std::map<std::string, EnumInfo> resolveEnums(const std::vector<EnumFragment> &fragments);
// The member a literal (or negated literal) names when converted to the enum,
// as in (Day)2, or empty when e is not a literal. No matching member is an error.
std::optional<size_t> enumLiteralMember(const EnumInfo &info, const Expr &e);
bool borrowsOnly(const Stmt &statement, const std::string &name);
Symbols collectSymbols(const Program &program, bool requireEntry = true);
// Checks parent lists, rejects inheritance cycles, redeclared inherited
// fields, and overrides whose signatures differ from an inherited method,
// and embeds each parent as a leading field. Runs once all
// containers, imported ones included, are known.
void resolveInheritance(Symbols &symbols);
// Gives each untyped property the type of its getter expression, checks
// property names and accessor types, and updates the accessor functions in
// both programs and every symbol table that holds them.
void resolveProperties(Symbols &symbols, const std::vector<const Program *> &programs,
                       const std::vector<Symbols *> &tables);
// Checks that every override keeps its overridden methods' signatures.
// Runs once property types are known.
void validateOverrides(const Symbols &symbols);
// Resolves every [Name] attribute on a field or method to its enum member.
void resolveAttributes(Symbols &symbols);
void validateLayouts(const Symbols &symbols, std::vector<const Record *> *order = nullptr);
// Static storage is initialized before Main from compile-time constants
// only, so no initialization order exists to observe. Fills each value.
void resolveStaticInitializers(Symbols &symbols);
// Evaluates container field defaults with the same constant rules as static
// initializers, plus string and name literals.
void resolveFieldDefaults(Symbols &symbols);
// Generates `Container.$default$Field` methods for runtime defaults and
// `Static$eval` functions for runtime static initializers. Signatures for
// imported containers go to declarations; bodies only for this module.
std::vector<Function> generateInitializers(Symbols &symbols, Symbols &declarations);
// Key of the generated method evaluating a field's runtime default.
inline std::string defaultKey(const std::string &record, const std::string &field) {
  return methodKey(record, "default$" + field);
}
// Finds which functions return tracked references, across every path, and
// gives those an owner-role result; repeats until functions returning other
// functions' results settle. Runs once field types and defaults are known.
void resolveReturnRoles(Symbols &symbols, const std::vector<const Program *> &programs,
                        const std::vector<Symbols *> &tables);
void validateNativeSymbols(const Symbols &symbols);
// Checks that every container field and parent with constructors can be
// default-constructed, and that values with destructors are never copied
// into by-value parameters or held in static storage.
void validateLifetimes(const Symbols &symbols);

// Identifies a declared local across analysis and lowering.
inline std::string captureKey(const Token &t) {
  return sourcePath(t.source) + ":" + std::to_string(t.line) + ":" + std::to_string(t.column) + ":" + t.text;
}
// Expression pointers refer to the input AST, which must outlive this artifact.
// Each function gets its own analysis, suitable for independent worker tasks.
struct FunctionAnalysis {
  std::set<const Expr *> threadQueries; // Read-only P scheduler properties.
  std::set<const Stmt *> parallelGroups;
  std::optional<bool> parallelWorkers; // Set after validating all explicit groups, including in sequential builds.
  // `P{ }` task starts, whose args[0] is the body's lambda, and `P.Stopping` reads.
  std::set<const Expr *> detached;
  std::set<const Expr *> stoppingQueries;
  // Statics shared with a task and used bare, so every access is atomic: the
  // module's set from checkTaskStatics, shared by its functions.
  std::shared_ptr<const std::set<std::string>> atomicStatics;
  std::map<const Expr *, Type> expressionTypes;
  std::map<const Expr *, Type> conversions;
  // Field position, through parent views for an inherited field.
  std::map<const Expr *, std::vector<size_t>> fieldIndices;
  // An inherited method call: the receiver's container and the parent-view
  // indices that reach the declaring parent's state.
  std::map<const Expr *, std::pair<std::string, std::vector<size_t>>> receiverPaths;
  std::map<const Expr *, std::string> integerConstants;
  std::map<const Expr *, std::string> floatingConstants;
  // tiny/utiny literals, already rounded: {signed coefficient, exponent}.
  std::map<const Expr *, std::pair<std::string, std::string>> decimalConstants;
  std::map<const Expr *, std::string> callTargets;
  // Names and paths that denote static field storage: the qualified name.
  std::map<const Expr *, std::string> staticFields;
  // Enum member constants such as Day.Monday: the member's index.
  std::map<const Expr *, size_t> enumMembers;
  // (Day)x conversions found at run time: the type both x and each member's
  // value are compared in.
  std::map<const Expr *, Type> enumCasts;
  // d.Name and d.Value reads on enum values.
  std::map<const Expr *, std::string> enumProperties;
  // `for item : Day` loops over an enum's members, by the enum's name.
  std::map<const Stmt *, std::string> enumLoops;
  // Calls of a file's methods, by method name: Open, Create, Append, Close,
  // Read, Write, ReadText.
  std::map<const Expr *, std::string> fileCalls;
  // t.Stop() and t.Join() on a task: Tok::Stop or Tok::Join.
  std::map<const Expr *, Tok> taskCalls;
  // Channel methods by name (Send, Take, TryTake, Close), and `ch += v` statements.
  std::map<const Expr *, std::string> channelCalls;
  std::set<const Stmt *> channelSends;
  // Container constructions (`Gun(5)`, `Gun g(w, 5)`, `Gun()`): the parts
  // run in order, automatic ones included. Empty without constructors.
  std::map<const Expr *, std::vector<PartCall>> constructions;
  // `g(w)` calls supplying the parts a local is still missing.
  std::map<const Expr *, std::vector<PartCall>> completions;
  // Reference arguments of a derived container passed for a parent
  // parameter: the parent-view path to the parameter's container.
  std::map<const Expr *, std::vector<size_t>> upcasts;
  // Property reads (`p.Age`, or `Age` inside a method) and assignment
  // targets: the receiver's container and the accessors used, with the
  // parent-view path from the receiver to each accessor's declaring state.
  struct PropertyAccess {
    std::string owner, getter, setter;
    std::vector<size_t> getterPath, setterPath;
  };
  std::map<const Expr *, PropertyAccess> properties;
  // Collection members read through `.`: Len, Front, Top, Last, LastKey.
  std::map<const Expr *, std::string> collectionMembers;
  // `g(5)`, `p(5)`, and `box.Inner(5)` calling a constructor on a complete
  // object: the new state is built first, then the old one is destroyed and
  // the new state moves into the same storage. A field target names the
  // receiver's record and the field's indices within it.
  struct Reinitialization {
    Type type;
    std::vector<PartCall> calls;
    std::string owner;
    std::vector<size_t> field;
  };
  std::map<const Expr *, Reinitialization> reinitializations;
  // `return local` statements that move a value with a destructor out of the
  // function instead of destroying it.
  std::set<const Stmt *> moves;
  // `r :: xs[i]` and `xs[i] :: r`: a move-only value moved out of or into an
  // array element, leaving the moved-from place with its default value.
  std::set<const Stmt *> elementMoves;
  // Calls resolved to a calendar built-in such as Year or AddDays.
  std::set<const Expr *> calendarCalls;
  // Bits(f), FloatFromBits(u) and DoubleFromBits(u): reinterpret, not convert.
  std::set<const Expr *> bitCasts;
  std::set<const Expr *> mathCalls; // Calls to the compiler's Math namespace.
  std::set<const Expr *> nativeMethods; // v.Length() and vec3.Identity().
  std::set<const Expr *> nativeInPlace; // The ones that also update stored receivers.
  std::map<const Stmt *, Type> localTypes;
  std::set<const Stmt *> scopedBorrows;
  std::set<const Expr *> receiverStorage;
  std::set<const Stmt *> terminatingLoops;
  // Filled by scheduleTasks. A spawned statement runs its call as a worker
  // task; pending tasks join before a statement that conflicts with them,
  // before a barrier statement, and at the end of their statement list.
  std::set<const Stmt *> taskSpawns;
  std::set<const Stmt *> taskBarriers;
  std::map<const Stmt *, std::set<const Stmt *>> taskConflicts; // The earlier spawns to join first.
  // Filled by planOrderedBlocks. A `${ }` block with no entry here (one inside
  // a lambda) takes the scheduler-wide exclusion.
  struct OrderedPlace {
    bool isStatic = false;
    Token root;             // The parameter or local, or the static's declaration.
    std::string staticName; // Qualified, for a static.
    std::vector<size_t> path;
  };
  struct OrderedLocks {
    bool exclusive = false;           // Effects unresolved before entry.
    std::vector<OrderedPlace> places; // One per scalar leaf of each resource.
  };
  std::map<const Stmt *, OrderedLocks> orderedLocks;
  // GetName, GetDeclaringName, and GetTags: the container, the member's index
  // in its descriptor (-1 for the container), and the attributes returned.
  struct Reflection {
    std::string record;
    long member = -1;
    std::string query;
    std::vector<size_t> tags;
    Type element;
  };
  std::map<const Expr *, Reflection> reflections;
  // `e..Foo(...)` and its checks: the shape the call site passes.
  struct DuckCall {
    Type record, result;
    std::vector<Parameter> parameters;
    std::string signature;
  };
  std::map<const Expr *, DuckCall> duckCalls;
  // `x.Label`: the child type's qualified name and where x stores children.
  struct MarkupLookup {
    std::string child;
    std::vector<size_t> holder;
  };
  std::map<const Expr *, MarkupLookup> markupLookups;
  std::set<const Expr *> markupIndexed;                      // `x.Label[i]` or `x.GetChildren()[i]`.
  std::map<const Expr *, std::vector<size_t>> markupChildren; // `x.GetChildren()`: where x stores them.
  std::set<const Expr *> elementNames;                       // `element.GetName()`.
  std::set<const Stmt *> markupSplices;                      // Content that is markup rather than a value.
  // Reads and writes of variables in a named scope, and their declared types.
  // The scope's name belongs to the field in the Symbols the function was
  // analyzed against, which outlive the analysis.
  struct ScopedPlace {
    const std::string *scope;
    Type type;
  };
  std::map<const Expr *, ScopedPlace> scopedPlaces;
  bool scopeEffects = false; // Starts, ends, queries, or loops inside a scope.
  bool endsScope = false;    // Contains @end.
  // Functions a call to which can leave through an @end, set per module.
  std::shared_ptr<const std::set<std::string>> unwinders;
  bool unwindIndirect = false; // Calls through values may also leave that way.
  // Calls through a func value. A field callee names its owner and field
  // indices, so a member lambda receives the object it was called on.
  struct IndirectCall {
    Type type;
    bool field = false;
    std::string owner;
    std::vector<size_t> path;
  };
  std::map<const Expr *, IndirectCall> indirectCalls;
  // Global functions used as values: the qualified name.
  std::map<const Expr *, std::string> functionValues;
  struct Capture {
    // Copy: a `P{ }` task's own copy of a plain-data local, taken when the
    // task starts, in a box of its own. Move: a local `P[::x]{ }` moves into
    // the task, which then owns it; the local is left empty.
    enum Kind { Box, Alias, Borrow, This, Copy, Move };
    Kind kind;
    Token token;
    Type type;
  };
  struct LambdaInfo {
    std::vector<Capture> captures;
    bool bound = false;    // A member lambda: its env is the receiver object.
    bool borrowed = false; // Holds this or a reference: it cannot outlive the frame.
    bool usesThis = false;
    bool task = false;  // The body of a `P{ }` task: its captures are copies.
    std::set<std::string> moved; // A task's `P[::x]` locals, which it owns instead.
    std::string record; // The receiver's container, when usesThis or bound.
  };
  std::map<const Expr *, LambdaInfo> lambdas;
  // `return x` from a function with an owner-role result: x stays with its
  // owner and is returned as a borrowed handle.
  std::set<const Stmt *> handleReturns;
  // `if p` on a tracked reference whose branch uses the evaluated reference:
  // the object is pinned through the branch.
  std::set<const Stmt *> boundConditions;
  // Pointers used as conditions outside a plain `if p`: !p, p && q, while p,
  // p ? a | b. Each evaluates to true when the pointer is not null.
  std::set<const Expr *> pointerTests;
  // Uses of that reference inside the branch: the `if` each one belongs to.
  std::map<const Expr *, const Stmt *> checkedUses;
  // Calls that cannot release any object the caller can reach: the callee
  // writes nothing outside its own locals, touches no storage the effect
  // analysis cannot name, and no override can replace it. Code that runs only
  // such calls needs no use (heap$pin) to keep its tracked objects alive.
  std::set<const Expr *> releaseFreeCalls;
  // Locals a lambda captures by reference; they live in a shared heap box.
  std::set<std::string> captured;
};
// What the analyses of one module's functions share. Every method of a
// container binds the same fields as its outermost scope, so the first one
// builds that scope and the others reuse it. Safe to use from several threads.
class AnalysisContext {
public:
  AnalysisContext();
  ~AnalysisContext();
  AnalysisContext(const AnalysisContext &) = delete;
  AnalysisContext &operator=(const AnalysisContext &) = delete;
  struct Shared;
  std::unique_ptr<Shared> shared;
};
// A name that means a local, a parameter or, inside a method, a field. One
// place can be noted more than once.
struct NameUse {
  Token use, declaration; // The declaration has the statement's place, not always the name's.
  bool receiver;          // A field of the object, or `this`.
};
// The analyses of field defaults and static initializers that are compile-time
// constants, which no function holds.
struct ConstantAnalyses {
  struct One {
    FunctionAnalysis analysis;
    std::vector<NameUse> names;
  };
  std::map<const Expr *, One> all; // By the initializer.
};
// A function that fails throws; what was found before that is left in `partial`
// and in `names`, which is only filled when given.
FunctionAnalysis analyzeFunction(const Function &function, const Symbols &symbols,
                                 AnalysisContext *context = nullptr, FunctionAnalysis *partial = nullptr,
                                 std::vector<NameUse> *names = nullptr);
// Evaluate explicit #Call expressions after all bodies have been typed, before
// scheduling or lowering. Results use the existing typed constant tables.
void evaluateCompileTimeCalls(const std::vector<const Function *> &functions,
                              std::vector<FunctionAnalysis> &analyses);

// A piece of storage a function touches: a static field, a reference
// parameter (the receiver is parameter 0), or a local. `path` holds field
// indices below the root, so two resources overlap when they share a root and
// one path is a prefix of the other. Array elements collapse to their array.
// The name a resource starts from: a static's qualified name, a local's unique
// id, or empty for a parameter. Effect sets copy resources constantly, so a
// root points at a string that outlives them instead of holding its own: a
// static's key in Symbols::statics, or a local's id kept by localResourceRoot.
// Roots compare by their text, so sets of resources keep the order of the
// names, which decides the order of locks and of reported conflicts.
class ResourceRoot {
  const std::string *text_ = nullptr; // Null is the empty name.

  static const std::string &empty() {
    static const std::string none;
    return none;
  }

public:
  ResourceRoot() = default;
  // `stable` must outlive every resource named by it.
  explicit ResourceRoot(const std::string &stable) : text_(&stable) {}
  const std::string &str() const { return text_ ? *text_ : empty(); }
  operator const std::string &() const { return str(); }
  int compare(const ResourceRoot &o) const { return text_ == o.text_ ? 0 : str().compare(o.str()); }
  friend bool operator==(const ResourceRoot &a, const ResourceRoot &b) { return a.compare(b) == 0; }
  friend bool operator!=(const ResourceRoot &a, const ResourceRoot &b) { return a.compare(b) != 0; }
};
// The root naming a local by its unique id. Ids are kept for the life of the
// process, once each; this takes a lock, so call it once per declaration.
ResourceRoot localResourceRoot(std::string id);
struct Resource {
  enum Kind { Static, Parameter, Local };
  Kind kind = Local;
  ResourceRoot root; // The static's qualified name, or the local's unique id.
  size_t parameter = 0;
  std::vector<size_t> path;
  bool operator<(const Resource &o) const {
    if (kind != o.kind) return kind < o.kind;
    if (const int byRoot = root.compare(o.root)) return byRoot < 0;
    if (parameter != o.parameter) return parameter < o.parameter;
    return path < o.path;
  }
  bool overlaps(const Resource &o) const {
    if (kind != o.kind || root != o.root || parameter != o.parameter) return false;

    const auto common = std::min(path.size(), o.path.size());
    return std::equal(path.begin(), path.begin() + common, o.path.begin());
  }
};
// Why code cannot run on a worker: the first cause found. A plain value that
// points into the program, its analyses and the interned names, which all
// outlive scheduling, so recording one never allocates. A call's cause names
// the callee; a diagnostic looks the callee's own cause up in the effect table
// to walk the chain down to the statement that is to blame.
struct UnsafeCause {
  enum Kind : unsigned char {
    None,
    // Something a body does.
    UntrackedStorage,   // A place the compiler cannot name.
    SharedValue,        // A value of `type` that threads cannot share.
    CleanupWrite,       // Overwrites a `type` with cleanup code.
    IndirectCall,       // Calls through a func value.
    Unanalyzed,         // Reflection, reinitialization and the like.
    PointerReceiver,    // An in-place method on a pointer's target.
    RuntimeDefaults,    // Constructs a `type` whose defaults run code.
    UnsafeCall,         // Calls `name`, which cannot run on a worker.
    Calls,              // Calls `name`, whose effects are the cause.
    OpaqueCall,         // Calls `name`, whose body the compiler cannot see.
    UnresolvedCall,     // A method call the compiler could not resolve.
    Overridable,        // Calls `name` on a reference: an override may run.
    ThreadState,        // P.Stopping or a task's Done.
    Channel,            // Sends to, takes from, or reads a channel.
    Address,            // Takes an address or dereferences a pointer.
    MarkupLookup,
    UnsupportedStatement,
    NamedScopes,
    UntrackedReference, // A reference argument the compiler cannot name.
    Output,             // Print and test reports.
    FileAccess,
    Clock,              // UtcNow or Sleep.
    RawMemory,          // NameFromBytes reads memory through a raw pointer.
    NestedGroup,        // Starts a P group of its own.
    // What a function is.
    NativeFunction,
    GeneratedFunction,
    SharedResult,       // Returns a `type`.
    SharedParameter,    // Takes `name` as a `type`.
    SharedReference,    // Takes `name` by reference as a `type`.
    SharedLocal,        // Declares `name` as a `type`.
    ScriptCall,
    InvokeCall,
    UnsafeBranch,       // A P branch operand that is not a known function or lambda.
  };
  Kind kind = None;
  const Token *where = nullptr;
  const std::string *name = nullptr; // A function's key or a variable's name, when the kind has one.
  const Type *type = nullptr;        // When the kind has one and it is known.
  explicit operator bool() const { return kind != None; }
};
static_assert(std::is_trivially_copyable_v<UnsafeCause>, "recording a cause must not allocate");
struct EffectSet {
  std::set<Resource> reads, writes;
  bool unknown = false;   // Touches storage the compiler cannot name: a synchronization barrier.
  bool external = false;  // Observable outside the program, as Print is: also a barrier.
  bool locks = false;     // Enters a `${ }` block that acquires something.
  bool exclusive = false; // Enters a `${ }` block needing the scheduler-wide exclusion.
  // Statics read or written outside any `${ }` block, by qualified name. A
  // static a `P{ }` task touches this way belongs to that task alone.
  std::set<std::string> bareStatics;
  // Bare statics used in a way one atomic operation cannot cover: twice in one
  // statement (`x = x + 1`), or passed by reference. Such a static, if shared
  // with a task, still needs ${ }.
  std::set<std::string> unatomicStatics;
  UnsafeCause cause; // Why it is unknown or external, if it is.
  void merge(const EffectSet &o) {
    if (!cause) cause = o.cause;
    reads.insert(o.reads.begin(), o.reads.end());
    writes.insert(o.writes.begin(), o.writes.end());
    bareStatics.insert(o.bareStatics.begin(), o.bareStatics.end());
    unatomicStatics.insert(o.unatomicStatics.begin(), o.unatomicStatics.end());
    unknown |= o.unknown;
    external |= o.external;
    locks |= o.locks;
    exclusive |= o.exclusive;
  }
  // The same union, moving o's entries over instead of copying them; o keeps
  // only the ones this set already had.
  void merge(EffectSet &&o) {
    if (!cause) cause = o.cause;
    reads.merge(o.reads);
    writes.merge(o.writes);
    bareStatics.merge(o.bareStatics);
    unatomicStatics.merge(o.unatomicStatics);
    unknown |= o.unknown;
    external |= o.external;
    locks |= o.locks;
    exclusive |= o.exclusive;
  }
  // Whether running this and `o` in either order could be told apart.
  bool conflicts(const EffectSet &o) const {
    auto meet = [](const std::set<Resource> &a, const std::set<Resource> &b) {
      if (a.empty() || b.empty()) return false;

      // An & parameter (including this) can designate another parameter
      // or part of a static. A local lives in this invocation alone.
      // Statics sort before parameters, which sort before locals.
      auto aliases = [](const std::set<Resource> &set, const Resource &first) {
        if (first.kind == Resource::Local) return false;
        for (const auto &r : set) {
          if (r.kind == Resource::Local) break;
          if (r.kind == Resource::Parameter &&
              (first.kind == Resource::Static || first.parameter != r.parameter)) return true;
        }
        return false;
      };
      if (aliases(a, *b.begin()) || aliases(b, *a.begin())) return true;

      // Resource paths are lexicographic. If neither is a prefix of the
      // other, the smaller one cannot overlap any later path either.
      auto x = a.begin(), y = b.begin();
      while (x != a.end() && y != b.end()) {
        if (x->overlaps(*y)) return true;
        if (*x < *y) ++x;
        else ++y;
      }

      return false;
    };
    return meet(writes, o.writes) || meet(writes, o.reads) || meet(reads, o.writes);
  }
};
// A function's read/write signature, in terms of its own parameters. Locals
// never appear: they die with the call.
struct EffectSummary : EffectSet {
  bool threadSafe = false; // Its body exchanges only plain data, so it may run on a worker.
  UnsafeCause unsafe; // Why it is not thread safe.
};
using EffectTable = std::map<std::string, EffectSummary>;
// The chain of causes as diagnostic text: a first clause for the error line,
// then one note per further step. `subject` names what the first step is
// about; each call's next step is the callee's cause in `table`.
std::string explainUnsafe(const UnsafeCause &cause, const std::string &subject, const EffectTable &table);
// Module-wide lookups the per-function scheduling passes share. Building them
// once per module, instead of once per function, keeps those passes linear.
struct SchedulingIndex {
  // Method keys that some derived container in this module overrides.
  std::set<std::string> overridden;
  // Position in the program of every function with a body, by name.
  std::map<std::string, size_t> functions;
};
SchedulingIndex indexScheduling(const Program &program, const Symbols &symbols);
// Least fixpoint over the call graph, so a recursive group shares its effects.
// Imported and native functions are unknown. A library (entry = false) can
// have its methods overridden by importers, so its virtual calls are too.
EffectTable summarizeEffects(const Program &program, const std::vector<FunctionAnalysis> &analyses,
                             const Symbols &symbols, bool entry = true, const SchedulingIndex *index = nullptr,
                             size_t workers = 0);
// Fills each analysis's releaseFreeCalls: calls to functions of the program
// whose bodies, and every body they call, release no tracked object they did
// not create. A library (entry = false) can have its methods overridden by
// importers, so none of its virtual calls qualify.
void markReleaseFreeCalls(const Program &program, std::vector<FunctionAnalysis> &analyses, const Symbols &symbols,
                          bool entry, const SchedulingIndex &index);
// A static that a `P{ }` task reads or writes outside `${ }` belongs to that
// task: no other code of the module, and no other task, may touch it outside
// `${ }`. Functions only tasks call count as part of the task. A shared
// static of one machine word (bool, a number, an enum) may instead be used
// bare everywhere when each statement touches it once; it is then accessed
// atomically, and its name is returned so lowering can do that.
// Whether a value of this type can be copied into a `P{ }` task: plain
// values, text, and containers and fixed arrays built only from plain values
// (no dynamic arrays or collections, whose storage a copy would share).
bool taskShareable(const Type &type, const Symbols &symbols);
// Whether a local of this type can move into a task with `P[::x]{ }`: what it
// holds must be reachable only through it. Channels and task handles;
// collections and dynamic arrays of plain values; and owners of containers
// built only from plain values, which must not be aliased when they move.
bool taskMovable(const Type &type, const Symbols &symbols);
std::set<std::string> checkTaskStatics(const std::vector<const Function *> &functions,
                                       const std::vector<FunctionAnalysis> &analyses, const EffectTable &effects,
                                       const Symbols &symbols, bool entry, const SchedulingIndex *index = nullptr);
// Whether a static of this type can be accessed with one atomic operation.
bool atomicStatic(const Type &type);
// Decides what each `${ }` block locks. This is part of the program's meaning,
// so it runs for sequential builds as well. Without an index, each call builds its own.
void planOrderedBlocks(const Function &function, const EffectTable &effects, const Symbols &symbols,
                       FunctionAnalysis &analysis, bool entry = true, bool parallel = true,
                       const SchedulingIndex *index = nullptr);
void scheduleTasks(const Program &program, size_t index, const EffectTable &effects, const Symbols &symbols,
                   std::vector<FunctionAnalysis> &analyses, bool entry = true,
                   const SchedulingIndex *scheduling = nullptr);

struct FunctionIR {
  std::string globals;
  std::string definition;
  bool usesTextRuntime = false;
  bool usesHeapRuntime = false;
  bool usesTaskRuntime = false;
  bool usesLockRuntime = false;
  bool usesCalendarRuntime = false;
  bool usesWideRuntime = false;
  bool usesBigRuntime = false;
  bool usesDecimalRuntime = false;
  bool usesCollectionRuntime = false;
  bool usesFuncRuntime = false;
  bool usesMetaRuntime = false;
  bool usesMarkupRuntime = false;
  bool usesScopeRuntime = false;
  // Containers whose heap cleanup functions this function's owners use.
  std::set<std::string> cleanups;
  // Containers whose @duck$destroy.<container> routines this function calls.
  std::set<std::string> destroys;
  // Dispatch tables this function passes to methods.
  std::set<DispatchTable> tables;
  // Module-level helper definitions by symbol, such as the cleanup of a
  // nested array element; emitted once per module.
  std::map<std::string, std::string> helpers;
  // Containers whose type descriptors this function reads.
  std::set<std::string> types;
  std::set<std::string> scopeNames; // Named scopes this function refers to.
  // Declarations by symbol of the intrinsics and C math functions Math calls use.
  std::map<std::string, std::string> mathImports;
  bool usesFileRuntime = false;
  bool usesPairRuntime = false;
};
// What lowering a module's functions shares: each container's dispatch
// names, dispatch table layout and visible fields. Every method of a
// container needs them and they depend only on the symbols, so each is built
// once per module rather than once per function. Safe to use from several
// threads; the symbols must not change while it is in use.
class LoweringContext {
public:
  explicit LoweringContext(const Symbols &symbols, bool entry = false);
  ~LoweringContext();
  LoweringContext(const LoweringContext &) = delete;
  LoweringContext &operator=(const LoweringContext &) = delete;
  const std::vector<std::string> &dispatchNames(const std::string &record) const;
  const std::string &tableLayout(const std::string &record) const;
  // Only an entry module can prove a local receiver has no derived types.
  bool exactReceiver(const std::string &record) const;
  const std::vector<MemberPath> &visibleFields(const std::string &record) const;

private:
  struct Cache;
  std::unique_ptr<Cache> cache;
};
// Without a context, the function builds what it needs for itself.
FunctionIR lowerFunction(const Function &function, const Symbols &symbols,
                         const FunctionAnalysis &analysis, const LoweringContext *context = nullptr);
// Makes each plain load and store of these statics atomic in lowered IR.
// Compound updates are already atomic (atomicrmw or compare-and-swap).
void makeStaticsAtomic(std::string &ir, const std::set<std::string> &statics, const Symbols &symbols);
// nativeSymbols lists symbols already declared by the program, so runtime
// imports are not declared twice.
// mainArguments selects the native entry for Main(string [] args).
// Windows and Linux are native 64-bit programs (x86-64 or AArch64); the IR
// names no triple, so clang compiles it for the system it targets. Linux
// programs link with lld, which reads the libraries a module asks for.
enum class Target { Windows, Linux, Wasm64 };
// The system duckc itself runs on: the target unless --target says otherwise.
#ifdef _WIN32
constexpr Target HostTarget = Target::Windows;
#else
constexpr Target HostTarget = Target::Linux;
#endif
std::string assembleModule(const std::vector<FunctionIR> &functions,
                           bool entry = true,
                           const std::set<std::string> &nativeSymbols = {},
                           bool mainArguments = false, bool fileFields = false, Target target = HostTarget,
                           bool taskFields = false);
std::string textRuntimeIR();
// The native entry that builds Main's argument array.
std::string entryArgumentsIR(Target target = HostTarget);
std::string collectionRuntimeIR();
std::string pairRuntimeIR();
std::string collectionBigKeyIR();
std::string heapRuntimeIR();
// (string)n and (name)n for numbers. Emitted through the math imports.
std::string numberTextRuntimeIR();
// withText adds Environment and NameFromBytes, which build text with the text runtime.
std::string calendarRuntimeIR(const std::set<std::string> &nativeSymbols, Target target, bool withText);
std::string wideRuntimeIR();
std::string bigRuntimeIR();
std::string decimalRuntimeIR();
// Closures, shared boxes, and the descriptor lookup behind duck calls.
std::string funcRuntimeIR();
std::string metaRuntimeIR();
std::string markupRuntimeIR();
std::string scopeRuntimeIR(const std::set<std::string> &nativeSymbols);
std::string fileRuntimeIR(const std::set<std::string> &nativeSymbols, Target target);
std::string taskRuntimeIR(const std::set<std::string> &nativeSymbols);
// The locks behind `${ }`, with the system thread layer that the task runtime
// uses too. The task runtime reads their per-thread state as well.
std::string lockRuntimeIR(const std::set<std::string> &nativeSymbols, Target target);
// One test case and its optional container-level SetupOnce/TeardownOnce suite.
struct TestCaseInfo {
  std::string name;
  std::string symbol;
  int suite = -1;
};
struct TestSuiteHooks {
  std::string setupSymbol;
  std::string teardownSymbol;
};
// The native entry of a test build: runs the tests given as TestCaseInfo,
// honoring --list, --timing, --case, --worker, and name filters from the command line.
std::string testRunnerIR(const std::vector<TestCaseInfo> &tests,
                         const std::vector<TestSuiteHooks> &suites,
                         const std::set<std::string> &nativeSymbols, Target target);
std::string emitRecords(const Symbols &symbols);
std::string emitNativeMathTypes(const Symbols &symbols, const std::string &module);
std::string emitEnums(const Symbols &symbols);
std::string emitDeclarations(const Symbols &symbols);
// Defines this module's static storage and declares imported storage.
std::string emitStatics(const Symbols &symbols);
// Defines @duck$cleanup.<container>, releasing a heap payload's string, name,
// and big fields before the heap runtime frees it.
// A destructible payload runs @duck$destroy.<container> first.
std::string emitCleanups(const Symbols &symbols, const std::set<std::string> &containers);
// Defines @duck$destroy.<container> for each container and every
// destructible container in their layouts: the user destructor, then the
// fields in reverse layout order, so parents are destroyed last.
std::string emitDestroys(const Symbols &symbols, std::set<std::string> containers);
// Module-private dispatch tables and type descriptors, with everything they reference.
std::string emitTables(const Symbols &symbols, std::set<DispatchTable> tables, std::set<std::string> types = {});

// Sequential orchestration. Analysis finishes before lowering begins.
// parallel = false keeps every call on the calling thread.
std::string compile(const Program &program, bool parallel = true);
// Linux: asks the linker for a library (a name such as "m", or a path), through
// the module's dependent libraries, which lld reads.
void addDependentLibrary(std::string &module, const std::string &library);
// Windows: adds a COFF linker option (such as /DEFAULTLIB:"name.lib") to the
// module's one !llvm.linker.options node.
void addLinkerOption(std::string &module, const std::string &option);

// How a module is compiled, for both halves below.
struct CheckOptions {
  bool entry = true;
  bool parallel = true; // False keeps every call on the calling thread.
  bool tests = false;
  Target target = HostTarget;
  // For tools that read code which may not compile: errors go into
  // CheckedModule::errors instead of being thrown.
  bool tolerant = false;
  bool names = false; // Keep what names mean: CheckedModule::names and Symbols::constants.
  // No code will be made: skips what only prepares it and reports nothing.
  bool errorsOnly = false;
  // Files whose functions had no errors before, with the same declarations
  // everywhere: their functions are not analyzed again. With errorsOnly, and
  // ignored in a module that is Program::joined or has scripts.
  const std::set<SourceId> *settled = nullptr;
  size_t workers = 0; // Threads for the bodies; 0 for the usual number.
};
// Everything known about a module once it is checked, before any code is made.
// It points into the program and its imports, which must outlive it, and into
// itself, so it is never copied or moved.
struct CheckedModule {
  // The last stage that finished. Errors come from the one after it.
  enum class Stage : std::uint8_t {
    Nothing,      // Declarations clash or have unknown types: symbols are incomplete.
    Declarations, // Symbols are complete; some bodies failed, as `failed` says.
    Bodies,       // Every body is valid on its own, but not how they run together.
    Complete,
  };
  Stage stage = Stage::Nothing;
  Symbols symbols, imported, declarations;
  std::vector<Function> generated;
  std::vector<const Function *> functions;  // The program's, then the generated ones.
  std::vector<FunctionAnalysis> analyses;   // By function; only what came before the error of one that failed.
  std::vector<char> failed;                 // By function.
  bool joined = false;                      // No function can be judged without the others.
  std::vector<std::vector<NameUse>> names;  // By function, when asked for.
  std::shared_ptr<const std::set<std::string>> atomicStatics;
  std::vector<CompileError> errors; // When tolerant.

  CheckedModule() = default;
  CheckedModule(const CheckedModule &) = delete;
  CheckedModule &operator=(const CheckedModule &) = delete;
};
// Does everything that can find a mistake in a module. The compiler and the
// tools that only read code share it, so they never disagree.
std::unique_ptr<CheckedModule> checkModule(const Program &program, const Program &imports, const CheckOptions &options);
// The LLVM IR of a module that was checked without errors, with the same options.
std::string generateModule(const Program &program, const CheckedModule &checked, const CheckOptions &options);
// Both in one. tests builds a test module: its entry is the generated runner and Main, if
// any, is compiled but not called. It requires entry = false.
std::string compileModule(const Program &program, const Program &imports,
                          bool entry, bool parallel = true, bool tests = false, Target target = HostTarget);
// For a process that exits once its module is written, as duckc does:
// compileModule then leaves the symbols, analyses and lowered functions it
// built for the system to reclaim at exit, instead of freeing them, which
// takes longer than the exit. Off by default, so a caller that compiles
// several modules frees each one.
void keepCompileStateUntilExit(bool keep);
// Release builds: at exit, destroy only statics whose cleanup runs a
// destructor or closes a file, and leave their memory to the system.
void freeStaticsAtExit(bool free);
// Moves the program's T{ } tests in among its functions and rejects duplicates.
void enableTests(Program &program);
} // namespace duck
