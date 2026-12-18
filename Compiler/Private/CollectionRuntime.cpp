#include "Pipeline.h"

namespace duck {
// Queues, stacks, and pairs. A collection variable holds a pointer to its
// storage, null while nothing has been added, so zeroed storage is a valid
// empty collection. Elements are copied in and out bytewise; the compiler
// stores and loads typed values through the slots these helpers return and
// passes a release function (or null) for reference-counted elements.
//
// A queue or stack is a ring buffer: { data, head, count, capacity, element
// size }. A queue adds at the back and removes at the head (first in, first
// out); a stack adds and removes at the back (last in, first out). Growing
// copies the elements into a new buffer in order, starting at head.
//
// A pair keeps its entries in insertion order: { entries, count, capacity,
// key size, entry stride, value offset }. Each entry is a key followed, at
// the value offset, by its value. An index of { bucket head, next, hash }
// triples follows the entries in the same allocation. Hash chains contain
// one-based positions, newest first. Moving the backing store never
// invalidates a link, and replacing a value never changes insertion order.
std::string collectionRuntimeIR() {
  return R"IR(
%duck.seq = type { ptr, i64, i64, i64, i64 }

define internal ptr @duck.collection$alloc(i64 %bytes) {
  %p = call ptr @malloc(i64 %bytes)
  %failed = icmp eq ptr %p, null
  br i1 %failed, label %trap, label %done
trap:
  call void @llvm.trap()
  unreachable
done:
  ret ptr %p
}

; Both capacity and allocation size must fit the signed offsets used to
; address slots. Check only on growth, never on a normal push.
declare {i64, i1} @llvm.umul.with.overflow.i64(i64, i64)
define internal ptr @duck.collection$buffer(i64 %capacity, i64 %size) {
  %product = call {i64, i1} @llvm.umul.with.overflow.i64(i64 %capacity, i64 %size)
  %bytes = extractvalue {i64, i1} %product, 0
  %overflow = extractvalue {i64, i1} %product, 1
  %invalid = icmp slt i64 %bytes, 0
  %bad = or i1 %overflow, %invalid
  br i1 %bad, label %trap, label %allocate
trap:
  call void @llvm.trap()
  unreachable
allocate:
  %buffer = call ptr @duck.collection$alloc(i64 %bytes)
  ret ptr %buffer
}

; Build a fresh sequence with the same power-of-two capacity as repeated
; pushes. Literal elements are plain values or immortal text constants.
define internal ptr @duck.seq$literal(ptr %values, i64 %count, i64 %cap, i64 %size) {
  %c = call ptr @duck.collection$alloc(i64 40)
  %data = call ptr @duck.collection$buffer(i64 %cap, i64 %size)
  %used = mul i64 %count, %size
  call void @llvm.memcpy.p0.p0.i64(ptr %data, ptr %values, i64 %used, i1 false)
  store ptr %data, ptr %c
  %headp = getelementptr %duck.seq, ptr %c, i32 0, i32 1
  store i64 0, ptr %headp
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  store i64 %count, ptr %countp
  %capp = getelementptr %duck.seq, ptr %c, i32 0, i32 3
  store i64 %cap, ptr %capp
  %sizep = getelementptr %duck.seq, ptr %c, i32 0, i32 4
  store i64 %size, ptr %sizep
  ret ptr %c
}

; Makes room for one more element: creates the storage on the first add and
; doubles the buffer when it is full. Returns the storage. Kept out of line
; so the common add, below, stays small enough to inline.
define internal ptr @duck.seq$grow(ptr %holder, i64 %size) noinline {
entry:
  %c0 = load ptr, ptr %holder
  %empty = icmp eq ptr %c0, null
  br i1 %empty, label %create, label %ready
create:
  %new = call ptr @duck.collection$alloc(i64 40)
  store ptr null, ptr %new
  %nh = getelementptr %duck.seq, ptr %new, i32 0, i32 1
  store i64 0, ptr %nh
  %nc = getelementptr %duck.seq, ptr %new, i32 0, i32 2
  store i64 0, ptr %nc
  %ncap = getelementptr %duck.seq, ptr %new, i32 0, i32 3
  store i64 0, ptr %ncap
  %ns = getelementptr %duck.seq, ptr %new, i32 0, i32 4
  store i64 %size, ptr %ns
  store ptr %new, ptr %holder
  br label %ready
ready:
  %c = phi ptr [%c0, %entry], [%new, %create]
  %datap = getelementptr %duck.seq, ptr %c, i32 0, i32 0
  %headp = getelementptr %duck.seq, ptr %c, i32 0, i32 1
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %capp = getelementptr %duck.seq, ptr %c, i32 0, i32 3
  %count = load i64, ptr %countp
  %cap = load i64, ptr %capp
  %full = icmp eq i64 %count, %cap
  br i1 %full, label %grow, label %done
grow:
  %doubled = shl i64 %cap, 1
  %small = icmp ult i64 %doubled, 4
  %newcap = select i1 %small, i64 4, i64 %doubled
  %data = call ptr @duck.collection$buffer(i64 %newcap, i64 %size)
  %old = load ptr, ptr %datap
  %head = load i64, ptr %headp
  %nonempty = icmp ne i64 %count, 0
  br i1 %nonempty, label %move, label %moveDone
move:
  ; The elements run from head to the end of the old buffer, then wrap to
  ; its start: copy both runs in order.
  %tail = sub i64 %cap, %head
  %wraps = icmp ult i64 %tail, %count
  %first = select i1 %wraps, i64 %tail, i64 %count
  %firstBytes = mul i64 %first, %size
  %headOff = mul i64 %head, %size
  %from = getelementptr i8, ptr %old, i64 %headOff
  call void @llvm.memcpy.p0.p0.i64(ptr %data, ptr %from, i64 %firstBytes, i1 false)
  %rest = sub i64 %count, %first
  %restBytes = mul i64 %rest, %size
  %restTo = getelementptr i8, ptr %data, i64 %firstBytes
  call void @llvm.memcpy.p0.p0.i64(ptr %restTo, ptr %old, i64 %restBytes, i1 false)
  br label %moveDone
moveDone:
  call void @free(ptr %old)
  store ptr %data, ptr %datap
  store i64 0, ptr %headp
  store i64 %newcap, ptr %capp
  br label %done
done:
  ret ptr %c
}

; The slot for a new element at the back, which the caller fills. Size is
; the element size, the same constant on every add to one collection.
define internal ptr @duck.seq$push(ptr %holder, i64 %size) {
entry:
  %c0 = load ptr, ptr %holder
  %empty = icmp eq ptr %c0, null
  br i1 %empty, label %slow, label %check
check:
  %countp0 = getelementptr %duck.seq, ptr %c0, i32 0, i32 2
  %count0 = load i64, ptr %countp0
  %capp0 = getelementptr %duck.seq, ptr %c0, i32 0, i32 3
  %cap0 = load i64, ptr %capp0
  %full = icmp eq i64 %count0, %cap0
  br i1 %full, label %slow, label %place
slow:
  %grown0 = call ptr @duck.seq$grow(ptr %holder, i64 %size)
  br label %place
place:
  %c = phi ptr [%c0, %check], [%grown0, %slow]
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %count = load i64, ptr %countp
  %headp = getelementptr %duck.seq, ptr %c, i32 0, i32 1
  %head = load i64, ptr %headp
  %capp = getelementptr %duck.seq, ptr %c, i32 0, i32 3
  %cap = load i64, ptr %capp
  %data = load ptr, ptr %c
  ; Capacity starts at four and always doubles.
  %at0 = add i64 %head, %count
  %mask = sub i64 %cap, 1
  %at = and i64 %at0, %mask
  %off = mul i64 %at, %size
  %slot = getelementptr i8, ptr %data, i64 %off
  %grown = add i64 %count, 1
  store i64 %grown, ptr %countp
  ret ptr %slot
}

; The slot at the head (fromBack false) or the back; traps when empty.
define internal ptr @duck.seq$at(ptr %c, i1 %fromBack) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %trap, label %check
check:
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %count = load i64, ptr %countp
  %empty = icmp eq i64 %count, 0
  br i1 %empty, label %trap, label %found
trap:
  call void @llvm.trap()
  unreachable
found:
  %data = load ptr, ptr %c
  %headp = getelementptr %duck.seq, ptr %c, i32 0, i32 1
  %head = load i64, ptr %headp
  %capp = getelementptr %duck.seq, ptr %c, i32 0, i32 3
  %cap = load i64, ptr %capp
  %sizep = getelementptr %duck.seq, ptr %c, i32 0, i32 4
  %size = load i64, ptr %sizep
  %end = add i64 %head, %count
  %last = sub i64 %end, 1
  %mask = sub i64 %cap, 1
  %back = and i64 %last, %mask
  %index = select i1 %fromBack, i64 %back, i64 %head
  %off = mul i64 %index, %size
  %slot = getelementptr i8, ptr %data, i64 %off
  ret ptr %slot
}

define internal void @duck.seq$drop(ptr %c, i1 %fromBack, ptr %release) {
entry:
  %slot = call ptr @duck.seq$at(ptr %c, i1 %fromBack)
  %managed = icmp ne ptr %release, null
  br i1 %managed, label %free, label %remove
free:
  call void %release(ptr %slot)
  br label %remove
remove:
  %headp = getelementptr %duck.seq, ptr %c, i32 0, i32 1
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %capp = getelementptr %duck.seq, ptr %c, i32 0, i32 3
  %count = load i64, ptr %countp
  %fewer = sub i64 %count, 1
  store i64 %fewer, ptr %countp
  br i1 %fromBack, label %done, label %advance
advance:
  %head = load i64, ptr %headp
  %cap = load i64, ptr %capp
  %next = add i64 %head, 1
  %mask = sub i64 %cap, 1
  %wrapped = and i64 %next, %mask
  store i64 %wrapped, ptr %headp
  br label %done
done:
  ret void
}

; A dynamic array's element i; its head stays 0, since it only adds and
; removes at the back. Traps outside 0 <= i < count. The caller passes the
; element size, a constant, so the offset folds instead of reading the
; header on every access.
define internal ptr @duck.seq$index(ptr %c, i64 %i, i64 %size) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %trap, label %check
check:
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %count = load i64, ptr %countp
  %inside = icmp ult i64 %i, %count
  br i1 %inside, label %found, label %trap
trap:
  call void @llvm.trap()
  unreachable
found:
  %data = load ptr, ptr %c
  %off = mul i64 %i, %size
  %slot = getelementptr i8, ptr %data, i64 %off
  ret ptr %slot
}

; The slot of element i, or null when i is outside the array.
define internal ptr @duck.seq$find(ptr %c, i64 %i, i64 %size) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %missing, label %check
check:
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %count = load i64, ptr %countp
  %inside = icmp ult i64 %i, %count
  br i1 %inside, label %found, label %missing
missing:
  ret ptr null
found:
  %data = load ptr, ptr %c
  %off = mul i64 %i, %size
  %slot = getelementptr i8, ptr %data, i64 %off
  ret ptr %slot
}

; Removes element i of a dynamic array, which the caller has already
; released or moved out, shifting the later elements down.
define internal void @duck.seq$removeAt(ptr %c, i64 %i) {
entry:
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %count = load i64, ptr %countp
  %sizep = getelementptr %duck.seq, ptr %c, i32 0, i32 4
  %size = load i64, ptr %sizep
  %data = load ptr, ptr %c
  %next = add i64 %i, 1
  %rest = sub i64 %count, %next
  %bytes = mul i64 %rest, %size
  %toff = mul i64 %i, %size
  %foff = mul i64 %next, %size
  %to = getelementptr i8, ptr %data, i64 %toff
  %from = getelementptr i8, ptr %data, i64 %foff
  call void @llvm.memmove.p0.p0.i64(ptr %to, ptr %from, i64 %bytes, i1 false)
  %fewer = sub i64 %count, 1
  store i64 %fewer, ptr %countp
  ret void
}

; Calls cleanup on each of count elements of a fixed array.
define internal void @duck.array$each(ptr %data, i64 %count, i64 %size, ptr %cleanup) {
entry:
  br label %loop
loop:
  %i = phi i64 [0, %entry], [%next, %body]
  %done = icmp uge i64 %i, %count
  br i1 %done, label %exit, label %body
body:
  %off = mul i64 %i, %size
  %slot = getelementptr i8, ptr %data, i64 %off
  call void %cleanup(ptr %slot)
  %next = add i64 %i, 1
  br label %loop
exit:
  ret void
}

; Copies the element at source into each of count elements.
define internal void @duck.array$fill(ptr %data, i64 %count, i64 %size, ptr %source) {
entry:
  br label %loop
loop:
  %i = phi i64 [0, %entry], [%next, %body]
  %done = icmp uge i64 %i, %count
  br i1 %done, label %exit, label %body
body:
  %off = mul i64 %i, %size
  %slot = getelementptr i8, ptr %data, i64 %off
  call void @llvm.memcpy.p0.p0.i64(ptr %slot, ptr %source, i64 %size, i1 false)
  %next = add i64 %i, 1
  br label %loop
exit:
  ret void
}

define internal i64 @duck.seq$length(ptr %c) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %zero, label %count
zero:
  ret i64 0
count:
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %n = load i64, ptr %countp
  ret i64 %n
}

define internal void @duck.seq$free(ptr %c, ptr %release) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %exit, label %start
start:
  %managed = icmp ne ptr %release, null
  %data = load ptr, ptr %c
  %headp = getelementptr %duck.seq, ptr %c, i32 0, i32 1
  %head = load i64, ptr %headp
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %count = load i64, ptr %countp
  %capp = getelementptr %duck.seq, ptr %c, i32 0, i32 3
  %cap = load i64, ptr %capp
  %sizep = getelementptr %duck.seq, ptr %c, i32 0, i32 4
  %size = load i64, ptr %sizep
  br i1 %managed, label %loop, label %freeAll
loop:
  %i = phi i64 [0, %start], [%next, %body]
  %done = icmp uge i64 %i, %count
  br i1 %done, label %freeAll, label %body
body:
  %at0 = add i64 %head, %i
  %mask = sub i64 %cap, 1
  %at = and i64 %at0, %mask
  %off = mul i64 %at, %size
  %slot = getelementptr i8, ptr %data, i64 %off
  call void %release(ptr %slot)
  %next = add i64 %i, 1
  br label %loop
freeAll:
  call void @free(ptr %data)
  call void @free(ptr %c)
  br label %exit
exit:
  ret void
}

)IR" // MSVC caps each string literal piece at 16 KB.
         R"IR(
; The slot at position i from the head of a queue or stack, for iteration.
; Traps outside 0 <= i < count.
define internal ptr @duck.seq$nth(ptr %c, i64 %i) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %trap, label %check
check:
  %countp = getelementptr %duck.seq, ptr %c, i32 0, i32 2
  %count = load i64, ptr %countp
  %inside = icmp ult i64 %i, %count
  br i1 %inside, label %found, label %trap
trap:
  call void @llvm.trap()
  unreachable
found:
  %data = load ptr, ptr %c
  %headp = getelementptr %duck.seq, ptr %c, i32 0, i32 1
  %head = load i64, ptr %headp
  %capp = getelementptr %duck.seq, ptr %c, i32 0, i32 3
  %cap = load i64, ptr %capp
  %sizep = getelementptr %duck.seq, ptr %c, i32 0, i32 4
  %size = load i64, ptr %sizep
  %at0 = add i64 %head, %i
  %mask = sub i64 %cap, 1
  %at = and i64 %at0, %mask
  %off = mul i64 %at, %size
  %slot = getelementptr i8, ptr %data, i64 %off
  ret ptr %slot
}

; Reference-counted elements and keys: string, name, and big slots hold a
; pointer to shared storage.
define internal void @duck$slot.release(ptr %slot) {
  %p = load ptr, ptr %slot
  call void @duck.text.release(ptr %p)
  ret void
}

)IR";
}
// Kept separate so ordinary arrays and queues never pay for the hash table.
std::string pairRuntimeIR() {
  return R"IR(
%duck.pair = type { ptr, i64, i64, i64, i64, i64 }
%duck.bucket = type { i64, i64, i64 }

define internal i1 @duck.mem$equal(ptr %a, ptr %b, i64 %n) {
entry:
  switch i64 %n, label %loop [ i64 4, label %word
                               i64 8, label %wide ]
word:
  %aw = load i32, ptr %a, align 1
  %bw = load i32, ptr %b, align 1
  %ew = icmp eq i32 %aw, %bw
  ret i1 %ew
wide:
  %al = load i64, ptr %a, align 1
  %bl = load i64, ptr %b, align 1
  %el = icmp eq i64 %al, %bl
  ret i1 %el
loop:
  %i = phi i64 [0, %entry], [%next, %same]
  %done = icmp uge i64 %i, %n
  br i1 %done, label %equal, label %body
body:
  %pa = getelementptr i8, ptr %a, i64 %i
  %pb = getelementptr i8, ptr %b, i64 %i
  %x = load i8, ptr %pa
  %y = load i8, ptr %pb
  %eq = icmp eq i8 %x, %y
  %next = add i64 %i, 1
  br i1 %eq, label %same, label %different
same:
  br label %loop
equal:
  ret i1 true
different:
  ret i1 false
}

; The entry at position i in insertion order, for iteration. Traps outside
; 0 <= i < count.
define internal ptr @duck.pair$nth(ptr %c, i64 %i) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %trap, label %check
check:
  %countp = getelementptr %duck.pair, ptr %c, i32 0, i32 1
  %count = load i64, ptr %countp
  %inside = icmp ult i64 %i, %count
  br i1 %inside, label %found, label %trap
trap:
  call void @llvm.trap()
  unreachable
found:
  %entries = load ptr, ptr %c
  %stridep = getelementptr %duck.pair, ptr %c, i32 0, i32 4
  %stride = load i64, ptr %stridep
  %off = mul i64 %i, %stride
  %e = getelementptr i8, ptr %entries, i64 %off
  ret ptr %e
}

; Managed keys hash their canonical contents, never the address, trailing
; terminator, or reference count. Each caller supplies the comparison
; function from this module, even when the pair came from another module.
define internal i64 @duck.pair$hash(ptr %key, i64 %ksize, ptr %equal) {
entry:
  %plain = icmp eq ptr %equal, null
  br i1 %plain, label %raw, label %managed
raw:
  switch i64 %ksize, label %bytes [ i64 4, label %word
                                    i64 8, label %wide ]
word:
  %w = load i32, ptr %key, align 1
  %wordBits = zext i32 %w to i64
  br label %mix
wide:
  %wideBits = load i64, ptr %key, align 1
  br label %mix
managed:
  %p = load ptr, ptr %key
  %np = getelementptr i8, ptr %p, i64 8
  %units = load i64, ptr %np
  %data = getelementptr i8, ptr %p, i64 16
  ; Text stores units from byte 16. For big, include the sign word there
  ; followed by the normalized magnitude limbs, each four bytes.
  %name = icmp eq ptr %equal, @duck$key.name
  %string = icmp eq ptr %equal, @duck$key.string
  %utf16 = shl i64 %units, 1
  %limbs = shl i64 %units, 2
  %big = add i64 %limbs, 8
  %other = select i1 %string, i64 %utf16, i64 %big
  %length = select i1 %name, i64 %units, i64 %other
  br label %bytes
bytes:
  %start = phi ptr [%key, %raw], [%data, %managed]
  %n = phi i64 [%ksize, %raw], [%length, %managed]
  br label %loop
loop:
  %i = phi i64 [0, %bytes], [%next, %body]
  %h = phi i64 [14695981039346656037, %bytes], [%hashed, %body]
  %done = icmp eq i64 %i, %n
  br i1 %done, label %mix, label %body
body:
  %at = getelementptr i8, ptr %start, i64 %i
  %b = load i8, ptr %at
  %byte = zext i8 %b to i64
  %bits = xor i64 %h, %byte
  %hashed = mul i64 %bits, 1099511628211
  %next = add i64 %i, 1
  br label %loop
mix:
  ; Spread high bits too, including the second coordinate of a 2D grid.
  %x = phi i64 [%h, %loop], [%wordBits, %word], [%wideBits, %wide]
  %hi = lshr i64 %x, 30
  %a = xor i64 %x, %hi
  %b1 = mul i64 %a, 13787848793156543929
  %hi2 = lshr i64 %b1, 27
  %a2 = xor i64 %b1, %hi2
  %b2 = mul i64 %a2, 10723151780598845931
  %hi3 = lshr i64 %b2, 31
  %hash = xor i64 %b2, %hi3
  ret i64 %hash
}

; Link the next entry at the front of its bucket's chain. Head and next
; use zero as the empty sentinel, so slot i is recorded as i + 1.
define internal void @duck.pair$link(ptr %table, i64 %mask, i64 %i, i64 %hash) {
  %bucket = and i64 %hash, %mask
  %head = getelementptr %duck.bucket, ptr %table, i64 %bucket, i32 0
  %previous = load i64, ptr %head
  %nextp = getelementptr %duck.bucket, ptr %table, i64 %i, i32 1
  store i64 %previous, ptr %nextp
  %hp = getelementptr %duck.bucket, ptr %table, i64 %i, i32 2
  store i64 %hash, ptr %hp
  %pos = add i64 %i, 1
  store i64 %pos, ptr %head
  ret void
}

define internal ptr @duck.pair$probe(ptr %c, ptr %key, ptr %equal, i64 %hash) {
entry:
  %entries = load ptr, ptr %c
  %capp = getelementptr %duck.pair, ptr %c, i32 0, i32 2
  %cap = load i64, ptr %capp
  %ksizep = getelementptr %duck.pair, ptr %c, i32 0, i32 3
  %ksize = load i64, ptr %ksizep
  %stridep = getelementptr %duck.pair, ptr %c, i32 0, i32 4
  %stride = load i64, ptr %stridep
  %bytewise = icmp eq ptr %equal, null
  %bytesUsed = mul i64 %stride, %cap
  %table = getelementptr i8, ptr %entries, i64 %bytesUsed
  %mask = sub i64 %cap, 1
  %bucket = and i64 %hash, %mask
  %head = getelementptr %duck.bucket, ptr %table, i64 %bucket, i32 0
  br label %loop
loop:
  %link = phi ptr [%head, %entry], [%next, %differ]
  %pos = load i64, ptr %link
  %done = icmp eq i64 %pos, 0
  br i1 %done, label %missing, label %check
check:
  %i = sub i64 %pos, 1
  %hp = getelementptr %duck.bucket, ptr %table, i64 %i, i32 2
  %h = load i64, ptr %hp
  %match = icmp eq i64 %h, %hash
  br i1 %match, label %body, label %differ
body:
  %off = mul i64 %i, %stride
  %e = getelementptr i8, ptr %entries, i64 %off
  br i1 %bytewise, label %bytes, label %custom
bytes:
  %sameBytes = call i1 @duck.mem$equal(ptr %e, ptr %key, i64 %ksize)
  br label %compared
custom:
  %sameCustom = call i1 %equal(ptr %e, ptr %key)
  br label %compared
compared:
  %same = phi i1 [%sameBytes, %bytes], [%sameCustom, %custom]
  br i1 %same, label %found, label %differ
differ:
  %next = getelementptr %duck.bucket, ptr %table, i64 %i, i32 1
  br label %loop
found:
  ret ptr %e
missing:
  ret ptr null
}

define internal ptr @duck.pair$find(ptr %c, ptr %key, ptr %equal) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %missing, label %start
start:
  %ksizep = getelementptr %duck.pair, ptr %c, i32 0, i32 3
  %ksize = load i64, ptr %ksizep
  %hash = call i64 @duck.pair$hash(ptr %key, i64 %ksize, ptr %equal)
  %e = call ptr @duck.pair$probe(ptr %c, ptr %key, ptr %equal, i64 %hash)
  ret ptr %e
missing:
  ret ptr null
}

; The value slot stored for key, or null when the key is missing.
define internal ptr @duck.pair$lookup(ptr %c, ptr %key, ptr %equal) {
entry:
  %e = call ptr @duck.pair$find(ptr %c, ptr %key, ptr %equal)
  %missing = icmp eq ptr %e, null
  br i1 %missing, label %none, label %found
none:
  ret ptr null
found:
  %v = call ptr @duck.pair$value(ptr %c, ptr %e)
  ret ptr %v
}

)IR"
         R"IR(
; New keys move in. On replacement the existing key keeps its position,
; while the duplicate key and old value are released. Keeping this helper
; out of line avoids duplicating the branches for every literal entry.
define internal ptr @duck.pair$put(ptr %holder, ptr %key, i64 %ksize, i64 %vsize, ptr %equal, ptr %releaseKey, ptr %releaseValue) noinline {
entry:
  %hash = call i64 @duck.pair$hash(ptr %key, i64 %ksize, ptr %equal)
  %c0 = load ptr, ptr %holder
  %empty = icmp eq ptr %c0, null
  br i1 %empty, label %create, label %probe
probe:
  %found = call ptr @duck.pair$probe(ptr %c0, ptr %key, ptr %equal, i64 %hash)
  %missing = icmp eq ptr %found, null
  br i1 %missing, label %ready, label %replace
replace:
  %managedKey = icmp ne ptr %releaseKey, null
  br i1 %managedKey, label %discardKey, label %value
discardKey:
  call void %releaseKey(ptr %key)
  br label %value
value:
  %managedValue = icmp ne ptr %releaseValue, null
  br i1 %managedValue, label %discardValue, label %existing
discardValue:
  %oldValue = call ptr @duck.pair$value(ptr %c0, ptr %found)
  call void %releaseValue(ptr %oldValue)
  br label %existing
existing:
  ret ptr %found
create:
  %new = call ptr @duck.collection$alloc(i64 48)
  store ptr null, ptr %new
  %nc = getelementptr %duck.pair, ptr %new, i32 0, i32 1
  store i64 0, ptr %nc
  %ncap = getelementptr %duck.pair, ptr %new, i32 0, i32 2
  store i64 0, ptr %ncap
  %nk = getelementptr %duck.pair, ptr %new, i32 0, i32 3
  store i64 %ksize, ptr %nk
  ; Slots up to one word need at most word alignment. Use the original
  ; 16-byte layout when either is wider.
  %kSmall = icmp ule i64 %ksize, 8
  %vSmall = icmp ule i64 %vsize, 8
  %compact = and i1 %kSmall, %vSmall
  %k15 = add i64 %ksize, 15
  %kround = and i64 %k15, -16
  %voffset = select i1 %compact, i64 8, i64 %kround
  %v15 = add i64 %vsize, 15
  %vwide = and i64 %v15, -16
  %vround = select i1 %compact, i64 8, i64 %vwide
  %stride0 = add i64 %voffset, %vround
  %nstride = getelementptr %duck.pair, ptr %new, i32 0, i32 4
  store i64 %stride0, ptr %nstride
  %nv = getelementptr %duck.pair, ptr %new, i32 0, i32 5
  store i64 %voffset, ptr %nv
  store ptr %new, ptr %holder
  br label %ready
ready:
  %c = phi ptr [%c0, %probe], [%new, %create]
  %entriesp = getelementptr %duck.pair, ptr %c, i32 0, i32 0
  %countp = getelementptr %duck.pair, ptr %c, i32 0, i32 1
  %capp = getelementptr %duck.pair, ptr %c, i32 0, i32 2
  %stridep = getelementptr %duck.pair, ptr %c, i32 0, i32 4
  %count = load i64, ptr %countp
  %cap = load i64, ptr %capp
  %stride = load i64, ptr %stridep
  %full = icmp eq i64 %count, %cap
  br i1 %full, label %grow, label %place
grow:
  %doubled = shl i64 %cap, 1
  %small = icmp ult i64 %doubled, 4
  %newcap = select i1 %small, i64 4, i64 %doubled
  %unit = add i64 %stride, 24
  %data = call ptr @duck.collection$buffer(i64 %newcap, i64 %unit)
  %old = load ptr, ptr %entriesp
  %used = mul i64 %count, %stride
  call void @llvm.memcpy.p0.p0.i64(ptr %data, ptr %old, i64 %used, i1 false)
  %oldTable = getelementptr i8, ptr %old, i64 %used
  %newBytes = mul i64 %newcap, %stride
  %newTable = getelementptr i8, ptr %data, i64 %newBytes
  %tableBytes = mul i64 %newcap, 24
  call void @llvm.memset.p0.i64(ptr %newTable, i8 0, i64 %tableBytes, i1 false)
  %newMask = sub i64 %newcap, 1
  br label %rehash
rehash:
  %i = phi i64 [0, %grow], [%next, %link]
  %done = icmp eq i64 %i, %count
  br i1 %done, label %moved, label %link
link:
  %hp = getelementptr %duck.bucket, ptr %oldTable, i64 %i, i32 2
  %saved = load i64, ptr %hp
  call void @duck.pair$link(ptr %newTable, i64 %newMask, i64 %i, i64 %saved)
  %next = add i64 %i, 1
  br label %rehash
moved:
  call void @free(ptr %old)
  store ptr %data, ptr %entriesp
  store i64 %newcap, ptr %capp
  br label %place
place:
  %entries = load ptr, ptr %entriesp
  %capacity = load i64, ptr %capp
  %bytes = mul i64 %capacity, %stride
  %table = getelementptr i8, ptr %entries, i64 %bytes
  %mask = sub i64 %capacity, 1
  call void @duck.pair$link(ptr %table, i64 %mask, i64 %count, i64 %hash)
  %off = mul i64 %count, %stride
  %e = getelementptr i8, ptr %entries, i64 %off
  call void @llvm.memcpy.p0.p0.i64(ptr %e, ptr %key, i64 %ksize, i1 false)
  %grown = add i64 %count, 1
  store i64 %grown, ptr %countp
  ret ptr %e
}

define internal ptr @duck.pair$value(ptr %c, ptr %entry) {
  %vp = getelementptr %duck.pair, ptr %c, i32 0, i32 5
  %voffset = load i64, ptr %vp
  %v = getelementptr i8, ptr %entry, i64 %voffset
  ret ptr %v
}

; Nonempty constant arrays of keys and values. The ordinary put path
; handles duplicates and preserves order, even when keys compare by value.
define internal ptr @duck.pair$literal(ptr %keys, ptr %values, i64 %count, i64 %ksize, i64 %vsize, ptr %equal, ptr %releaseKey, ptr %releaseValue) {
entry:
  %holder = alloca ptr
  store ptr null, ptr %holder
  br label %loop
loop:
  %i = phi i64 [0, %entry], [%next, %loop]
  %ko = mul i64 %i, %ksize
  %key = getelementptr i8, ptr %keys, i64 %ko
  %e = call ptr @duck.pair$put(ptr %holder, ptr %key, i64 %ksize, i64 %vsize, ptr %equal, ptr %releaseKey, ptr %releaseValue)
  %c = load ptr, ptr %holder
  %slot = call ptr @duck.pair$value(ptr %c, ptr %e)
  %vo = mul i64 %i, %vsize
  %value = getelementptr i8, ptr %values, i64 %vo
  call void @llvm.memcpy.p0.p0.i64(ptr %slot, ptr %value, i64 %vsize, i1 false)
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, %count
  br i1 %done, label %exit, label %loop
exit:
  ret ptr %c
}

; The last entry added; traps when empty.
define internal ptr @duck.pair$last(ptr %c) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %trap, label %check
check:
  %countp = getelementptr %duck.pair, ptr %c, i32 0, i32 1
  %count = load i64, ptr %countp
  %empty = icmp eq i64 %count, 0
  br i1 %empty, label %trap, label %found
trap:
  call void @llvm.trap()
  unreachable
found:
  %entries = load ptr, ptr %c
  %stridep = getelementptr %duck.pair, ptr %c, i32 0, i32 4
  %stride = load i64, ptr %stridep
  %last = sub i64 %count, 1
  %off = mul i64 %last, %stride
  %e = getelementptr i8, ptr %entries, i64 %off
  ret ptr %e
}

define internal void @duck.pair$dropLast(ptr %c, ptr %releaseKey, ptr %releaseValue) {
entry:
  %e = call ptr @duck.pair$last(ptr %c)
  %managedKey = icmp ne ptr %releaseKey, null
  br i1 %managedKey, label %key, label %value
key:
  call void %releaseKey(ptr %e)
  br label %value
value:
  %managedValue = icmp ne ptr %releaseValue, null
  br i1 %managedValue, label %releaseV, label %remove
releaseV:
  %v = call ptr @duck.pair$value(ptr %c, ptr %e)
  call void %releaseValue(ptr %v)
  br label %remove
remove:
  %countp = getelementptr %duck.pair, ptr %c, i32 0, i32 1
  %count = load i64, ptr %countp
  %fewer = sub i64 %count, 1
  call void @duck.pair$erase(ptr %c, ptr %e, i64 %fewer)
  ret void
}

; An entry's position in insertion order.
define internal i64 @duck.pair$position(ptr %c, ptr %entry) {
  %entries = load ptr, ptr %c
  %stridep = getelementptr %duck.pair, ptr %c, i32 0, i32 4
  %stride = load i64, ptr %stridep
  %start = ptrtoint ptr %entries to i64
  %at = ptrtoint ptr %entry to i64
  %off = sub i64 %at, %start
  %index = udiv i64 %off, %stride
  ret i64 %index
}

; The removed key may already have been freed. Unlink the suffix newest
; first using only stored hashes, then relink shifted positions oldest
; first. Popping the last entry only changes its own bucket head.
define internal void @duck.pair$erase(ptr %c, ptr %entry, i64 %index) {
start:
  %countp = getelementptr %duck.pair, ptr %c, i32 0, i32 1
  %count = load i64, ptr %countp
  %capp = getelementptr %duck.pair, ptr %c, i32 0, i32 2
  %cap = load i64, ptr %capp
  %stridep = getelementptr %duck.pair, ptr %c, i32 0, i32 4
  %stride = load i64, ptr %stridep
  %entries = load ptr, ptr %c
  %space = mul i64 %cap, %stride
  %table = getelementptr i8, ptr %entries, i64 %space
  %mask = sub i64 %cap, 1
  %fewer = sub i64 %count, 1
  store i64 %fewer, ptr %countp
  br label %unlink
unlink:
  %i = phi i64 [%fewer, %start], [%prev, %unlink]
  %hp = getelementptr %duck.bucket, ptr %table, i64 %i, i32 2
  %hash = load i64, ptr %hp
  %bucket = and i64 %hash, %mask
  %head = getelementptr %duck.bucket, ptr %table, i64 %bucket, i32 0
  %nextp = getelementptr %duck.bucket, ptr %table, i64 %i, i32 1
  %next = load i64, ptr %nextp
  store i64 %next, ptr %head
  %prev = sub i64 %i, 1
  %done = icmp eq i64 %i, %index
  br i1 %done, label %removed, label %unlink
removed:
  %last = icmp eq i64 %index, %fewer
  br i1 %last, label %exit, label %shift
shift:
  %rest = sub i64 %fewer, %index
  %bytes = mul i64 %rest, %stride
  %from = getelementptr i8, ptr %entry, i64 %stride
  call void @llvm.memmove.p0.p0.i64(ptr %entry, ptr %from, i64 %bytes, i1 false)
  br label %relink
relink:
  %j = phi i64 [%index, %shift], [%src, %relink]
  %src = add i64 %j, 1
  %old = getelementptr %duck.bucket, ptr %table, i64 %src, i32 2
  %saved = load i64, ptr %old
  call void @duck.pair$link(ptr %table, i64 %mask, i64 %j, i64 %saved)
  %end = icmp eq i64 %src, %fewer
  br i1 %end, label %exit, label %relink
exit:
  ret void
}

define internal void @duck.pair$remove(ptr %c, ptr %entry) {
  %index = call i64 @duck.pair$position(ptr %c, ptr %entry)
  call void @duck.pair$erase(ptr %c, ptr %entry, i64 %index)
  ret void
}

define internal i64 @duck.pair$length(ptr %c) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %zero, label %count
zero:
  ret i64 0
count:
  %countp = getelementptr %duck.pair, ptr %c, i32 0, i32 1
  %n = load i64, ptr %countp
  ret i64 %n
}

define internal void @duck.pair$free(ptr %c, ptr %releaseKey, ptr %releaseValue) {
entry:
  %null = icmp eq ptr %c, null
  br i1 %null, label %exit, label %start
start:
  %entries = load ptr, ptr %c
  %countp = getelementptr %duck.pair, ptr %c, i32 0, i32 1
  %count = load i64, ptr %countp
  %stridep = getelementptr %duck.pair, ptr %c, i32 0, i32 4
  %stride = load i64, ptr %stridep
  %vp = getelementptr %duck.pair, ptr %c, i32 0, i32 5
  %voffset = load i64, ptr %vp
  %managedKey = icmp ne ptr %releaseKey, null
  %managedValue = icmp ne ptr %releaseValue, null
  br label %loop
loop:
  %i = phi i64 [0, %start], [%next, %valueDone]
  %done = icmp uge i64 %i, %count
  br i1 %done, label %freeAll, label %body
body:
  %off = mul i64 %i, %stride
  %e = getelementptr i8, ptr %entries, i64 %off
  br i1 %managedKey, label %key, label %keyDone
key:
  call void %releaseKey(ptr %e)
  br label %keyDone
keyDone:
  br i1 %managedValue, label %value, label %valueDone
value:
  %v = getelementptr i8, ptr %e, i64 %voffset
  call void %releaseValue(ptr %v)
  br label %valueDone
valueDone:
  %next = add i64 %i, 1
  br label %loop
freeAll:
  call void @free(ptr %entries)
  call void @free(ptr %c)
  br label %exit
exit:
  ret void
}

define internal i1 @duck$key.string(ptr %a, ptr %b) {
  %x = load ptr, ptr %a
  %y = load ptr, ptr %b
  %eq = call i1 @duck.text.equal(ptr %x, ptr %y, i64 2)
  ret i1 %eq
}

define internal i1 @duck$key.name(ptr %a, ptr %b) {
  %x = load ptr, ptr %a
  %y = load ptr, ptr %b
  %eq = call i1 @duck.text.equal(ptr %x, ptr %y, i64 1)
  ret i1 %eq
}
)IR";
}
// Big keys compare through the big-integer runtime, emitted only with it.
std::string collectionBigKeyIR() {
  return R"IR(
define internal i1 @duck$key.big(ptr %a, ptr %b) {
  %x = load ptr, ptr %a
  %y = load ptr, ptr %b
  %order = call i32 @duck.big.compare(ptr %x, ptr %y)
  %eq = icmp eq i32 %order, 0
  ret i1 %eq
}
)IR";
}
} // namespace duck
