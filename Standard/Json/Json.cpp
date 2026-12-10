// Native side of Duck's Json namespace: a strict JSON (RFC 8259) parser and
// a writer.
//
// A parsed document is a flat array of nodes, in document order. Arrays and
// objects list their children in a second array, so x[i] and a member's
// lookup need no walk through siblings. Text is decoded once, into a pool.
//
// Duck code reaches a document through an id, not a pointer: a JsonValue is
// copied freely and may outlive its document, and an id whose document is
// gone simply finds nothing, so such a value reads as missing. Ids hold a
// slot and that slot's generation.
//
// Like the other standard runtimes this needs only the C library: no C++
// runtime, exceptions or RTTI.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace {

// The same numbers as Duck's JsonKind.
enum Kind : uint8_t { Missing = 0, Null, Bool, Number, String, Array, Object };

constexpr int MaxDepth = 512;

template <class T> bool grow(T *&items, uint32_t &capacity, uint32_t needed) {
  if (needed <= capacity) return true;
  uint32_t next = capacity ? capacity : 64;
  while (next < needed) next *= 2;
  T *moved = static_cast<T *>(realloc(items, size_t(next) * sizeof(T)));
  if (!moved) return false;
  items = moved;
  capacity = next;
  return true;
}

struct Node {
  Kind kind;
  bool whole;           // a number written without a fraction or exponent, in int64's range
  uint32_t first, count;  // arrays and objects: children in Document::children; text: pool offset and length
  uint32_t key, keySize;  // a member of an object: its key in the pool
  int64_t integer;
  double real;
};

struct Document {
  Node *nodes = nullptr;
  uint32_t nodeCount = 0, nodeCapacity = 0;
  uint32_t *children = nullptr;
  uint32_t childCount = 0, childCapacity = 0;
  char *pool = nullptr;
  uint32_t poolSize = 0, poolCapacity = 0;
  char message[200] = "";
  int line = 0, column = 0;  // where the text stopped being JSON, from 1
};

void destroy(Document *d) {
  free(d->nodes);
  free(d->children);
  free(d->pool);
  free(d);
}

// --------------------------------------------------------------- the ids --

#ifdef _WIN32
SRWLOCK lock = SRWLOCK_INIT;
void enter() { AcquireSRWLockExclusive(&lock); }
void leave() { ReleaseSRWLockExclusive(&lock); }
#else
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
void enter() { pthread_mutex_lock(&lock); }
void leave() { pthread_mutex_unlock(&lock); }
#endif

struct Slot {
  Document *doc;
  uint32_t generation;
  uint32_t nextFree;  // the next free slot, plus one; 0 ends the list
};
Slot *slots = nullptr;
uint32_t slotCount = 0, slotCapacity = 0, freeList = 0;

int64_t enlist(Document *d) {
  enter();
  uint32_t slot;
  if (freeList) {
    slot = freeList - 1;
    freeList = slots[slot].nextFree;
  } else {
    if (!grow(slots, slotCapacity, slotCount + 1)) {
      leave();
      return 0;
    }
    slot = slotCount++;
    slots[slot].generation = 0;
  }
  slots[slot].doc = d;
  slots[slot].generation++;
  slots[slot].nextFree = 0;
  const int64_t id = int64_t(uint64_t(slots[slot].generation) << 32 | (slot + 1));
  leave();
  return id;
}

// Under the lock: the document an id names, or null once it is gone.
Document *find(int64_t id) {
  const uint32_t slot = uint32_t(id & 0xFFFFFFFF), generation = uint32_t(uint64_t(id) >> 32);
  if (!slot || slot > slotCount) return nullptr;
  const Slot &s = slots[slot - 1];
  return s.generation == generation ? s.doc : nullptr;
}

// Under the lock: the node, or null when the id or node is not valid.
const Node *nodeOf(int64_t id, int node, Document **doc = nullptr) {
  Document *d = find(id);
  if (!d || node < 0 || uint32_t(node) >= d->nodeCount) return nullptr;
  if (doc) *doc = d;
  return &d->nodes[node];
}

// ---------------------------------------------------------------- parser --

struct Parser {
  Document *d;
  const char *start, *p, *end;
  uint32_t *stack = nullptr;  // children of the containers being read
  uint32_t stackSize = 0, stackCapacity = 0;
  bool failed = false;

  bool fail(const char *message) {
    if (failed) return false;
    failed = true;
    snprintf(d->message, sizeof d->message, "%s", message);
    int line = 1, column = 1;
    for (const char *q = start; q < p && q < end; ++q) {
      if (*q == '\n') {
        line++;
        column = 1;
      } else if ((static_cast<unsigned char>(*q) & 0xC0) != 0x80) {
        column++;  // columns count characters, not UTF-8 bytes
      }
    }
    d->line = line;
    d->column = column;
    return false;
  }

  void space() {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
  }

  bool newNode(Kind kind, uint32_t &index) {
    if (!grow(d->nodes, d->nodeCapacity, d->nodeCount + 1)) return fail("out of memory");
    index = d->nodeCount++;
    Node &n = d->nodes[index];
    memset(&n, 0, sizeof n);
    n.kind = kind;
    return true;
  }

  bool poolByte(char c) {
    if (!grow(d->pool, d->poolCapacity, d->poolSize + 1)) return fail("out of memory");
    d->pool[d->poolSize++] = c;
    return true;
  }

  bool poolCode(uint32_t c) {
    if (c < 0x80) return poolByte(char(c));
    if (c < 0x800) return poolByte(char(0xC0 | c >> 6)) && poolByte(char(0x80 | (c & 0x3F)));
    if (c < 0x10000)
      return poolByte(char(0xE0 | c >> 12)) && poolByte(char(0x80 | (c >> 6 & 0x3F))) && poolByte(char(0x80 | (c & 0x3F)));
    return poolByte(char(0xF0 | c >> 18)) && poolByte(char(0x80 | (c >> 12 & 0x3F))) &&
           poolByte(char(0x80 | (c >> 6 & 0x3F))) && poolByte(char(0x80 | (c & 0x3F)));
  }

  bool hex4(uint32_t &value) {
    value = 0;
    for (int i = 0; i < 4; ++i, ++p) {
      if (p >= end) return fail("unfinished \\u escape");
      const char c = *p;
      const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (digit < 0) return fail("a \\u escape needs four hexadecimal digits");
      value = value << 4 | uint32_t(digit);
    }
    return true;
  }

  // A quoted string at p, decoded into the pool.
  bool text(uint32_t &offset, uint32_t &size) {
    ++p;  // the opening quote
    offset = d->poolSize;
    for (;;) {
      if (p >= end) return fail("unterminated string");
      const unsigned char c = static_cast<unsigned char>(*p);
      if (c == '"') {
        ++p;
        break;
      }
      if (c < 0x20) return fail(c == '\n' ? "a string cannot hold a line break: write \\n" : "a string cannot hold a control character: escape it");
      if (c == '\\') {
        ++p;
        if (p >= end) return fail("unterminated string");
        const char e = *p++;
        switch (e) {
        case '"': case '\\': case '/':
          if (!poolByte(e)) return false;
          break;
        case 'b': if (!poolByte('\b')) return false; break;
        case 'f': if (!poolByte('\f')) return false; break;
        case 'n': if (!poolByte('\n')) return false; break;
        case 'r': if (!poolByte('\r')) return false; break;
        case 't': if (!poolByte('\t')) return false; break;
        case 'u': {
          uint32_t code;
          if (!hex4(code)) return false;
          if (code >= 0xD800 && code <= 0xDBFF) {  // a surrogate pair
            uint32_t low;
            if (end - p < 2 || p[0] != '\\' || p[1] != 'u') return fail("a high surrogate must be followed by a low one");
            p += 2;
            if (!hex4(low)) return false;
            if (low < 0xDC00 || low > 0xDFFF) return fail("a high surrogate must be followed by a low one");
            code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
          } else if (code >= 0xDC00 && code <= 0xDFFF) {
            return fail("a low surrogate without a high one");
          }
          if (!code) return fail("a string cannot hold a zero character (\\u0000)");
          if (!poolCode(code)) return false;
          break;
        }
        default:
          p -= 2;  // at the backslash
          return fail("unknown escape: JSON has \\\" \\\\ \\/ \\b \\f \\n \\r \\t and \\uXXXX");
        }
        continue;
      }
      // Plain bytes: check that a run of UTF-8 is well formed.
      if (c < 0x80) {
        if (!poolByte(char(c))) return false;
        ++p;
        continue;
      }
      const int extra = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
      if (extra < 0 || end - p <= extra) return fail("the text is not valid UTF-8");
      uint32_t code = c & (extra == 1 ? 0x1F : extra == 2 ? 0x0F : 0x07);
      for (int i = 1; i <= extra; ++i) {
        const unsigned char next = static_cast<unsigned char>(p[i]);
        if ((next & 0xC0) != 0x80) return fail("the text is not valid UTF-8");
        code = code << 6 | (next & 0x3F);
      }
      if ((extra == 1 && code < 0x80) || (extra == 2 && code < 0x800) || (extra == 3 && code < 0x10000) || code > 0x10FFFF ||
          (code >= 0xD800 && code <= 0xDFFF))
        return fail("the text is not valid UTF-8");
      for (int i = 0; i <= extra; ++i)
        if (!poolByte(p[i])) return false;
      p += extra + 1;
    }
    size = d->poolSize - offset;
    return true;
  }

  bool number(uint32_t index) {
    const char *begin = p;
    bool whole = true;
    if (p < end && *p == '-') ++p;
    if (p >= end || *p < '0' || *p > '9') return fail("expected a value");
    if (*p == '0') {
      ++p;
      if (p < end && *p >= '0' && *p <= '9') return fail("a number cannot start with 0 unless it is 0");
    } else {
      while (p < end && *p >= '0' && *p <= '9') ++p;
    }
    if (p < end && *p == '.') {
      whole = false;
      ++p;
      if (p >= end || *p < '0' || *p > '9') return fail("a decimal point needs digits after it");
      while (p < end && *p >= '0' && *p <= '9') ++p;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
      whole = false;
      ++p;
      if (p < end && (*p == '+' || *p == '-')) ++p;
      if (p >= end || *p < '0' || *p > '9') return fail("an exponent needs digits");
      while (p < end && *p >= '0' && *p <= '9') ++p;
    }
    char digits[64];
    const size_t n = size_t(p - begin);
    Node &node = d->nodes[index];
    if (n >= sizeof digits) {
      // Too long to keep exactly: read the leading digits as a real number.
      char *copy = static_cast<char *>(malloc(n + 1));
      if (!copy) return fail("out of memory");
      memcpy(copy, begin, n);
      copy[n] = 0;
      node.real = strtod(copy, nullptr);
      free(copy);
      whole = false;
    } else {
      memcpy(digits, begin, n);
      digits[n] = 0;
      node.real = strtod(digits, nullptr);
      if (whole) {
        // int64's range, checked by hand: strtoll's overflow report uses errno.
        const bool negative = digits[0] == '-';
        uint64_t value = 0;
        for (const char *q = digits + (negative ? 1 : 0); *q && whole; ++q) {
          const uint64_t digit = uint64_t(*q - '0');
          if (value > (UINT64_MAX - digit) / 10) whole = false;
          value = value * 10 + digit;
        }
        if (whole && (negative ? value > uint64_t(INT64_MAX) + 1 : value > uint64_t(INT64_MAX))) whole = false;
        if (whole) node.integer = negative ? int64_t(0 - value) : int64_t(value);
      }
    }
    node.whole = whole;
    return true;
  }

  bool literal(const char *word, Kind kind, uint32_t index, bool truth) {
    const size_t n = strlen(word);
    if (size_t(end - p) < n || memcmp(p, word, n) != 0) return fail("expected a value");
    p += n;
    d->nodes[index].kind = kind;
    d->nodes[index].integer = truth ? 1 : 0;
    return true;
  }

  bool push(uint32_t child) {
    if (!grow(stack, stackCapacity, stackSize + 1)) return fail("out of memory");
    stack[stackSize++] = child;
    return true;
  }

  // Moves the children pushed since `mark` into the document.
  bool settle(uint32_t index, uint32_t mark) {
    const uint32_t count = stackSize - mark;
    if (!grow(d->children, d->childCapacity, d->childCount + count)) return fail("out of memory");
    d->nodes[index].first = d->childCount;
    d->nodes[index].count = count;
    if (count) memcpy(d->children + d->childCount, stack + mark, count * sizeof(uint32_t));
    d->childCount += count;
    stackSize = mark;
    return true;
  }

  bool value(int depth, uint32_t &index) {
    space();
    if (p >= end) return fail("expected a value");
    if (depth > MaxDepth) return fail("nested more than 512 deep");
    const char c = *p;
    if (!newNode(Null, index)) return false;
    switch (c) {
    case '{': {
      d->nodes[index].kind = Object;
      ++p;
      const uint32_t mark = stackSize;
      space();
      if (p < end && *p == '}') {
        ++p;
        return settle(index, mark);
      }
      for (;;) {
        space();
        if (p >= end || *p != '"') return fail(p < end && *p == '}' ? "a comma cannot come before }" : "expected a key in quotes");
        uint32_t key, keySize;
        if (!text(key, keySize)) return false;
        space();
        if (p >= end || *p != ':') return fail("expected : after the key");
        ++p;
        uint32_t child;
        if (!value(depth + 1, child)) return false;
        d->nodes[child].key = key;
        d->nodes[child].keySize = keySize;
        if (!push(child)) return false;
        space();
        if (p < end && *p == ',') {
          ++p;
          continue;
        }
        if (p < end && *p == '}') {
          ++p;
          return settle(index, mark);
        }
        return fail("expected , or }");
      }
    }
    case '[': {
      d->nodes[index].kind = Array;
      ++p;
      const uint32_t mark = stackSize;
      space();
      if (p < end && *p == ']') {
        ++p;
        return settle(index, mark);
      }
      for (;;) {
        uint32_t child;
        space();
        if (p < end && *p == ']') return fail("a comma cannot come before ]");
        if (!value(depth + 1, child) || !push(child)) return false;
        space();
        if (p < end && *p == ',') {
          ++p;
          continue;
        }
        if (p < end && *p == ']') {
          ++p;
          return settle(index, mark);
        }
        return fail("expected , or ]");
      }
    }
    case '"': {
      uint32_t offset, size;
      if (!text(offset, size)) return false;
      d->nodes[index].kind = String;
      d->nodes[index].first = offset;
      d->nodes[index].count = size;
      return true;
    }
    case 't': return literal("true", Bool, index, true);
    case 'f': return literal("false", Bool, index, false);
    case 'n': return literal("null", Null, index, false);
    default:
      d->nodes[index].kind = Number;
      return number(index);
    }
  }
};

// The member of an object named `key`; the last one when a key repeats.
int memberOf(const Document *d, const Node &n, const char *key, size_t size) {
  if (n.kind != Object) return -1;
  for (uint32_t i = n.count; i-- > 0;) {
    const uint32_t child = d->children[n.first + i];
    const Node &c = d->nodes[child];
    if (c.keySize == size && memcmp(d->pool + c.key, key, size) == 0) return int(child);
  }
  return -1;
}

// ---------------------------------------------------------------- writer --

struct Writer {
  char *text = nullptr;
  uint32_t size = 0, capacity = 0;
  // One entry per open container: 'o' or 'a'; and whether it holds a value yet.
  char open[MaxDepth];
  bool filled[MaxDepth];
  int depth = 0;
  bool keyed = false;  // a key was written and waits for its value
  bool done = false;   // the top-level value is complete
  char message[160] = "";
};

bool put(Writer *w, const char *bytes, size_t n) {
  if (!grow(w->text, w->capacity, uint32_t(w->size + n + 1))) return false;
  memcpy(w->text + w->size, bytes, n);
  w->size += uint32_t(n);
  w->text[w->size] = 0;
  return true;
}

bool refuse(Writer *w, const char *message) {
  if (!w->message[0]) snprintf(w->message, sizeof w->message, "%s", message);
  return false;
}

// Before a value: a comma, or the check that a key came first.
bool beforeValue(Writer *w) {
  if (w->message[0]) return false;
  if (w->depth == 0) {
    if (w->done) return refuse(w, "the JSON already holds a complete value");
    return true;
  }
  if (w->open[w->depth - 1] == 'o') {
    if (!w->keyed) return refuse(w, "a value in an object needs a Key first");
    w->keyed = false;
    return true;
  }
  if (w->filled[w->depth - 1] && !put(w, ",", 1)) return refuse(w, "out of memory");
  w->filled[w->depth - 1] = true;
  return true;
}

void afterValue(Writer *w) {
  if (w->depth == 0) w->done = true;
}

bool quoted(Writer *w, const char *s, size_t n) {
  if (!put(w, "\"", 1)) return false;
  const char *run = s;
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c >= 0x20 && c != '"' && c != '\\') continue;
    if (!put(w, run, size_t(s + i - run))) return false;
    char escape[8];
    switch (c) {
    case '"': memcpy(escape, "\\\"", 3); break;
    case '\\': memcpy(escape, "\\\\", 3); break;
    case '\n': memcpy(escape, "\\n", 3); break;
    case '\r': memcpy(escape, "\\r", 3); break;
    case '\t': memcpy(escape, "\\t", 3); break;
    case '\b': memcpy(escape, "\\b", 3); break;
    case '\f': memcpy(escape, "\\f", 3); break;
    default: snprintf(escape, sizeof escape, "\\u%04x", c); break;
    }
    if (!put(w, escape, strlen(escape))) return false;
    run = s + i + 1;
  }
  return put(w, run, size_t(s + n - run)) && put(w, "\"", 1);
}

} // namespace

extern "C" {

// ------------------------------------------------------------- documents --

int64_t duck_json_parse(const char *text, int64_t size) {
  Document *d = static_cast<Document *>(calloc(1, sizeof(Document)));
  if (!d) return 0;
  Parser parser{d, text, text, text + size};
  uint32_t root;
  if (parser.value(0, root)) {
    parser.space();
    if (parser.p < parser.end) parser.fail("unexpected text after the JSON value");
  }
  free(parser.stack);
  if (parser.failed) d->nodeCount = 0;  // a failed document holds nothing to read
  const int64_t id = enlist(d);
  if (!id) destroy(d);
  return id;
}

void duck_json_release(int64_t id) {
  enter();
  Document *d = find(id);
  if (d) {
    const uint32_t slot = uint32_t(id & 0xFFFFFFFF) - 1;
    slots[slot].doc = nullptr;
    slots[slot].nextFree = freeList;
    freeList = slot + 1;
  }
  leave();
  if (d) destroy(d);
}

int duck_json_failed(int64_t id) {
  enter();
  Document *d = find(id);
  const int failed = !d || d->message[0] ? 1 : 0;
  leave();
  return failed;
}

const char *duck_json_message(int64_t id, int64_t *size) {
  enter();
  Document *d = find(id);
  const char *message = d ? d->message : "the document is gone";
  leave();
  *size = int64_t(strlen(message));
  return message;
}

int duck_json_line(int64_t id) {
  enter();
  Document *d = find(id);
  const int line = d ? d->line : 0;
  leave();
  return line;
}

int duck_json_column(int64_t id) {
  enter();
  Document *d = find(id);
  const int column = d ? d->column : 0;
  leave();
  return column;
}

// ---------------------------------------------------------------- values --

int duck_json_kind(int64_t id, int node) {
  enter();
  const Node *n = nodeOf(id, node);
  const int kind = n ? n->kind : Missing;
  leave();
  return kind;
}

int duck_json_count(int64_t id, int node) {
  enter();
  const Node *n = nodeOf(id, node);
  const int count = n && (n->kind == Array || n->kind == Object) ? int(n->count) : 0;
  leave();
  return count;
}

int duck_json_member(int64_t id, int node, const char *key, int64_t size) {
  enter();
  Document *d;
  const Node *n = nodeOf(id, node, &d);
  const int found = n ? memberOf(d, *n, key, size_t(size)) : -1;
  leave();
  return found;
}

// The index-th element of an array, or the index-th member of an object.
int duck_json_element(int64_t id, int node, int index) {
  enter();
  Document *d;
  const Node *n = nodeOf(id, node, &d);
  const int found = n && (n->kind == Array || n->kind == Object) && index >= 0 && uint32_t(index) < n->count
                        ? int(d->children[n->first + uint32_t(index)])
                        : -1;
  leave();
  return found;
}

const char *duck_json_key_at(int64_t id, int node, int index, int64_t *size) {
  enter();
  Document *d;
  const Node *n = nodeOf(id, node, &d);
  const char *key = "";
  *size = 0;
  if (n && n->kind == Object && index >= 0 && uint32_t(index) < n->count) {
    const Node &c = d->nodes[d->children[n->first + uint32_t(index)]];
    key = d->pool + c.key;
    *size = c.keySize;
  }
  leave();
  return key;
}

// The number if it is whole and fits; 0 otherwise.
int64_t duck_json_long(int64_t id, int node) {
  enter();
  const Node *n = nodeOf(id, node);
  int64_t value = 0;
  if (n && n->kind == Number) {
    if (n->whole) value = n->integer;
    else if (n->real == floor(n->real) && n->real >= -9223372036854775808.0 && n->real < 9223372036854775808.0)
      value = int64_t(n->real);
  }
  leave();
  return value;
}

double duck_json_double(int64_t id, int node) {
  enter();
  const Node *n = nodeOf(id, node);
  const double value = n && n->kind == Number ? n->real : 0.0;
  leave();
  return value;
}

int duck_json_bool(int64_t id, int node) {
  enter();
  const Node *n = nodeOf(id, node);
  const int value = n && n->kind == Bool && n->integer ? 1 : 0;
  leave();
  return value;
}

const char *duck_json_text(int64_t id, int node, int64_t *size) {
  enter();
  Document *d;
  const Node *n = nodeOf(id, node, &d);
  const char *text = "";
  *size = 0;
  if (n && n->kind == String) {
    text = d->pool + n->first;
    *size = n->count;
  }
  leave();
  return text;
}

// ---------------------------------------------------------------- writer --

void *duck_json_writer_create() {
  Writer *w = static_cast<Writer *>(calloc(1, sizeof(Writer)));
  return w;
}

void duck_json_writer_release(void *handle) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w) return;
  free(w->text);
  free(w);
}

void duck_json_writer_clear(void *handle) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w) return;
  w->size = 0;
  if (w->text) w->text[0] = 0;
  w->depth = 0;
  w->keyed = w->done = false;
  w->message[0] = 0;
}

int duck_json_writer_open(void *handle, int object) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || !beforeValue(w)) return 0;
  if (w->depth >= MaxDepth) return refuse(w, "nested more than 512 deep");
  if (!put(w, object ? "{" : "[", 1)) return refuse(w, "out of memory");
  w->open[w->depth] = object ? 'o' : 'a';
  w->filled[w->depth] = false;
  w->depth++;
  return 1;
}

int duck_json_writer_end(void *handle) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || w->message[0]) return 0;
  if (!w->depth) return refuse(w, "End has no Object or Array to close");
  if (w->keyed) return refuse(w, "a Key has no value before End");
  w->depth--;
  if (!put(w, w->open[w->depth] == 'o' ? "}" : "]", 1)) return refuse(w, "out of memory");
  afterValue(w);
  return 1;
}

int duck_json_writer_key(void *handle, const char *key, int64_t size) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || w->message[0]) return 0;
  if (!w->depth || w->open[w->depth - 1] != 'o') return refuse(w, "a Key belongs in an Object");
  if (w->keyed) return refuse(w, "two Keys in a row: the first has no value");
  if (w->filled[w->depth - 1] && !put(w, ",", 1)) return refuse(w, "out of memory");
  w->filled[w->depth - 1] = true;
  if (!quoted(w, key, size_t(size)) || !put(w, ":", 1)) return refuse(w, "out of memory");
  w->keyed = true;
  return 1;
}

int duck_json_writer_text(void *handle, const char *text, int64_t size) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || !beforeValue(w)) return 0;
  if (!quoted(w, text, size_t(size))) return refuse(w, "out of memory");
  afterValue(w);
  return 1;
}

int duck_json_writer_long(void *handle, int64_t value) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || !beforeValue(w)) return 0;
  char digits[32];
  snprintf(digits, sizeof digits, "%lld", static_cast<long long>(value));
  if (!put(w, digits, strlen(digits))) return refuse(w, "out of memory");
  afterValue(w);
  return 1;
}

// The shortest digits that read back as the same double.
int duck_json_writer_double(void *handle, double value) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || !beforeValue(w)) return 0;
  if (value != value || value == HUGE_VAL || value == -HUGE_VAL) return refuse(w, "JSON has no NaN or infinity");
  char digits[40];
  for (int precision = 1; precision <= 17; ++precision) {
    snprintf(digits, sizeof digits, "%.*g", precision, value);
    if (strtod(digits, nullptr) == value) break;
  }
  if (!put(w, digits, strlen(digits))) return refuse(w, "out of memory");
  afterValue(w);
  return 1;
}

int duck_json_writer_bool(void *handle, int value) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || !beforeValue(w)) return 0;
  if (!put(w, value ? "true" : "false", value ? 4 : 5)) return refuse(w, "out of memory");
  afterValue(w);
  return 1;
}

int duck_json_writer_null(void *handle) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || !beforeValue(w)) return 0;
  if (!put(w, "null", 4)) return refuse(w, "out of memory");
  afterValue(w);
  return 1;
}

int duck_json_writer_failed(void *handle) {
  Writer *w = static_cast<Writer *>(handle);
  return !w || w->message[0] ? 1 : 0;
}

const char *duck_json_writer_message(void *handle, int64_t *size) {
  Writer *w = static_cast<Writer *>(handle);
  const char *message = !w ? "out of memory" : w->message[0] ? w->message : !w->done ? "the JSON is not complete" : "";
  *size = int64_t(strlen(message));
  return message;
}

// The JSON written, once it is one complete value and nothing failed; "" otherwise.
const char *duck_json_writer_result(void *handle, int64_t *size) {
  Writer *w = static_cast<Writer *>(handle);
  if (!w || w->message[0] || !w->done || !w->text) {
    *size = 0;
    return "";
  }
  *size = w->size;
  return w->text;
}

} // extern "C"
