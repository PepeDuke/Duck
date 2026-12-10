#include "Pipeline.h"

namespace duck {
// The `file` type and the file.Remove, file.MakeFolder and file.List
// functions. A file value is the C runtime's FILE*, null while closed. Files
// are always opened in binary mode: Read and Write move bytes unchanged, and
// ReadText decodes them as UTF-8.
//
// Paths are Duck strings, which are UTF-16 and end in a zero unit. The native
// Windows target hands them straight to the wide C functions (_wfopen and
// the rest). Linux and wasm64 (emscripten) have no wide ones, so each path is
// converted to UTF-8 first and goes to fopen, remove, mkdir and opendir.
//
// Mode 0 opens an existing file for reading, 1 creates or replaces a file for
// writing, and 2 writes at the end of a file, creating it when missing.
// Opening closes whatever the value held before. Reading or writing a closed
// file moves nothing and gives 0.

// The part both targets share: closing, reading and writing a FILE*.
static const char *sharedFileIR = R"IR(
define internal void @duck.file$close(ptr %f) {
entry:
  %open = icmp ne ptr %f, null
  br i1 %open, label %close, label %done
close:
  %ignored = call i32 @fclose(ptr %f)
  br label %done
done:
  ret void
}
define internal void @duck.file$drop(ptr %slot) {
entry:
  %f = load ptr, ptr %slot
  call void @duck.file$close(ptr %f)
  store ptr null, ptr %slot
  ret void
}
define internal i64 @duck.file$read(ptr %f, ptr %buffer, i64 %size, i64 %count) {
entry:
  %open = icmp ne ptr %f, null
  br i1 %open, label %read, label %closed
read:
  %n = call i64 @fread(ptr %buffer, i64 %size, i64 %count, ptr %f)
  ret i64 %n
closed:
  ret i64 0
}
define internal i64 @duck.file$write(ptr %f, ptr %buffer, i64 %size, i64 %count) {
entry:
  %open = icmp ne ptr %f, null
  br i1 %open, label %write, label %closed
write:
  %n = call i64 @fwrite(ptr %buffer, i64 %size, i64 %count, ptr %f)
  ret i64 %n
closed:
  ret i64 0
}
; The rest of the file, from the current position, as a name (UTF-8).
define internal ptr @duck.file$text(ptr %f) {
entry:
  %open = icmp ne ptr %f, null
  br i1 %open, label %measure, label %empty
measure:
  %at = call i64 @duck.file$tell(ptr %f)
  %toEnd = call i32 @duck.file$seek(ptr %f, i64 0, i32 2)
  %end = call i64 @duck.file$tell(ptr %f)
  %back = call i32 @duck.file$seek(ptr %f, i64 %at, i32 0)
  %rest = sub i64 %end, %at
  %known = icmp sgt i64 %rest, 0
  %valid = icmp sge i64 %at, 0
  %sized = and i1 %known, %valid
  br i1 %sized, label %read, label %empty
read:
  %t = call ptr @duck.text.alloc(i64 %rest, i64 1)
  %data = getelementptr i8, ptr %t, i64 16
  %n = call i64 @fread(ptr %data, i64 1, i64 %rest, ptr %f)
  call void @duck.text.finish(ptr %t, i64 %n, i64 1)
  ret ptr %t
empty:
  %none = call ptr @duck.text.alloc(i64 0, i64 1)
  ret ptr %none
}
; Adds a text value to a string [] being built in %holder.
define internal void @duck.file$add(ptr %holder, ptr %text) {
  %slot = call ptr @duck.seq$push(ptr %holder, i64 8)
  store ptr %text, ptr %slot
  ret void
}
)IR";

// Windows: wide paths, _wfindfirst64 for listing. A _wfinddata64_t has its
// attributes at byte 0 and the UTF-16 name, 260 units, at byte 40; 560 bytes in all.
static const char *nativeFileIR = R"IR(
@duck.file$modes = private unnamed_addr constant [3 x [3 x i16]] [[3 x i16] [i16 114, i16 98, i16 0], [3 x i16] [i16 119, i16 98, i16 0], [3 x i16] [i16 97, i16 98, i16 0]]

define internal i64 @duck.file$tell(ptr %f) {
  %at = call i64 @_ftelli64(ptr %f)
  ret i64 %at
}
define internal i32 @duck.file$seek(ptr %f, i64 %offset, i32 %origin) {
  %r = call i32 @_fseeki64(ptr %f, i64 %offset, i32 %origin)
  ret i32 %r
}
define internal i1 @duck.file$open(ptr %slot, ptr %path, i32 %mode) {
entry:
  call void @duck.file$drop(ptr %slot)
  %units = getelementptr i8, ptr %path, i64 16
  %flags = getelementptr [3 x [3 x i16]], ptr @duck.file$modes, i32 0, i32 %mode
  %f = call ptr @_wfopen(ptr %units, ptr %flags)
  store ptr %f, ptr %slot
  %ok = icmp ne ptr %f, null
  ret i1 %ok
}
define internal i1 @duck.file$remove(ptr %path) {
  %units = getelementptr i8, ptr %path, i64 16
  %r = call i32 @_wremove(ptr %units)
  %ok = icmp eq i32 %r, 0
  ret i1 %ok
}
; True when the folder is there afterward, whether made now or before.
define internal i1 @duck.file$folder(ptr %path) {
entry:
  %units = getelementptr i8, ptr %path, i64 16
  %r = call i32 @_wmkdir(ptr %units)
  %made = icmp eq i32 %r, 0
  br i1 %made, label %yes, label %check
check:
  %attributes = call i32 @GetFileAttributesW(ptr %units)
  %missing = icmp eq i32 %attributes, -1
  %bit = and i32 %attributes, 16
  %folder = icmp ne i32 %bit, 0
  %there = select i1 %missing, i1 false, i1 %folder
  ret i1 %there
yes:
  ret i1 true
}
; The names of the files (not folders) in a folder, in the order the system
; gives them. Empty when the folder is missing; "" is the working folder.
define internal ptr @duck.file$list(ptr %folder) {
entry:
  %holder = alloca ptr
  store ptr null, ptr %holder
  %found = alloca [560 x i8], align 8
  %length = call i64 @duck.text.length(ptr %folder)
  %pattern = call ptr @duck.text.alloc(i64 %length, i64 2)
  %from = getelementptr i8, ptr %folder, i64 16
  %to = getelementptr i8, ptr %pattern, i64 16
  %bytes = mul i64 %length, 2
  call void @llvm.memcpy.p0.p0.i64(ptr %to, ptr %from, i64 %bytes, i1 false)
  %bare = icmp eq i64 %length, 0
  br i1 %bare, label %star, label %slash
slash:
  %slashText = call ptr @duck.char.text(i32 47, i64 2)
  %joined = call ptr @duck.text.concat(ptr %pattern, ptr %slashText, i64 2)
  call void @duck.text.release(ptr %slashText)
  call void @duck.text.release(ptr %pattern)
  br label %star
star:
  %base = phi ptr [%pattern, %entry], [%joined, %slash]
  %starText = call ptr @duck.char.text(i32 42, i64 2)
  %search = call ptr @duck.text.concat(ptr %base, ptr %starText, i64 2)
  call void @duck.text.release(ptr %starText)
  call void @duck.text.release(ptr %base)
  %searchUnits = getelementptr i8, ptr %search, i64 16
  %handle = call i64 @_wfindfirst64(ptr %searchUnits, ptr %found)
  call void @duck.text.release(ptr %search)
  %none = icmp eq i64 %handle, -1
  br i1 %none, label %done, label %visit
visit:
  %attributes = load i32, ptr %found
  %bit = and i32 %attributes, 16
  %isFolder = icmp ne i32 %bit, 0
  br i1 %isFolder, label %next, label %measure
measure:
  %name = getelementptr i8, ptr %found, i64 40
  br label %count
count:
  %i = phi i64 [0, %measure], [%i1, %more]
  %unitAt = getelementptr i16, ptr %name, i64 %i
  %unit = load i16, ptr %unitAt
  %end = icmp eq i16 %unit, 0
  %limit = icmp eq i64 %i, 260
  %stop = or i1 %end, %limit
  br i1 %stop, label %add, label %more
more:
  %i1 = add i64 %i, 1
  br label %count
add:
  %text = call ptr @duck.text.alloc(i64 %i, i64 2)
  %textUnits = getelementptr i8, ptr %text, i64 16
  %nameBytes = mul i64 %i, 2
  call void @llvm.memcpy.p0.p0.i64(ptr %textUnits, ptr %name, i64 %nameBytes, i1 false)
  call void @duck.file$add(ptr %holder, ptr %text)
  br label %next
next:
  %nextResult = call i32 @_wfindnext64(i64 %handle, ptr %found)
  %again = icmp eq i32 %nextResult, 0
  br i1 %again, label %visit, label %close
close:
  %closed = call i32 @_findclose(i64 %handle)
  br label %done
done:
  %list = load ptr, ptr %holder
  ret ptr %list
}
)IR";

// Linux and emscripten: UTF-8 paths. A struct dirent has d_type at byte 18
// and the name at byte 19 there (glibc and musl, x86-64 and AArch64); DT_DIR
// is 4.
static const char *wasmFileIR = R"IR(
@duck.file$modes = private unnamed_addr constant [3 x [3 x i8]] [[3 x i8] c"rb\00", [3 x i8] c"wb\00", [3 x i8] c"ab\00"]
@duck.file$here = private unnamed_addr constant [2 x i8] c".\00"

define internal i64 @duck.file$tell(ptr %f) {
  %at = call i64 @ftello(ptr %f)
  ret i64 %at
}
define internal i32 @duck.file$seek(ptr %f, i64 %offset, i32 %origin) {
  %r = call i32 @fseeko(ptr %f, i64 %offset, i32 %origin)
  ret i32 %r
}
define internal i1 @duck.file$open(ptr %slot, ptr %path, i32 %mode) {
entry:
  call void @duck.file$drop(ptr %slot)
  %utf8 = call ptr @duck.text.convert(ptr %path, i64 2, i64 1)
  %bytes = getelementptr i8, ptr %utf8, i64 16
  %flags = getelementptr [3 x [3 x i8]], ptr @duck.file$modes, i32 0, i32 %mode
  %f = call ptr @fopen(ptr %bytes, ptr %flags)
  call void @duck.text.release(ptr %utf8)
  store ptr %f, ptr %slot
  %ok = icmp ne ptr %f, null
  ret i1 %ok
}
define internal i1 @duck.file$remove(ptr %path) {
  %utf8 = call ptr @duck.text.convert(ptr %path, i64 2, i64 1)
  %bytes = getelementptr i8, ptr %utf8, i64 16
  %r = call i32 @remove(ptr %bytes)
  call void @duck.text.release(ptr %utf8)
  %ok = icmp eq i32 %r, 0
  ret i1 %ok
}
; True when the folder is there afterward, whether made now or before.
define internal i1 @duck.file$folder(ptr %path) {
entry:
  %utf8 = call ptr @duck.text.convert(ptr %path, i64 2, i64 1)
  %bytes = getelementptr i8, ptr %utf8, i64 16
  %r = call i32 @mkdir(ptr %bytes, i32 511)
  %made = icmp eq i32 %r, 0
  br i1 %made, label %yes, label %check
check:
  %dir = call ptr @opendir(ptr %bytes)
  %there = icmp ne ptr %dir, null
  br i1 %there, label %close, label %no
close:
  %closed = call i32 @closedir(ptr %dir)
  br label %yes
yes:
  call void @duck.text.release(ptr %utf8)
  ret i1 true
no:
  call void @duck.text.release(ptr %utf8)
  ret i1 false
}
; The names of the files (not folders) in a folder, in the order the system
; gives them. Empty when the folder is missing; "" is the working folder.
define internal ptr @duck.file$list(ptr %folder) {
entry:
  %holder = alloca ptr
  store ptr null, ptr %holder
  %utf8 = call ptr @duck.text.convert(ptr %folder, i64 2, i64 1)
  %given = getelementptr i8, ptr %utf8, i64 16
  %length = call i64 @duck.text.length(ptr %utf8)
  %bare = icmp eq i64 %length, 0
  %path = select i1 %bare, ptr @duck.file$here, ptr %given
  %dir = call ptr @opendir(ptr %path)
  call void @duck.text.release(ptr %utf8)
  %none = icmp eq ptr %dir, null
  br i1 %none, label %done, label %read
read:
  %item = call ptr @readdir(ptr %dir)
  %end = icmp eq ptr %item, null
  br i1 %end, label %close, label %visit
visit:
  %typeAt = getelementptr i8, ptr %item, i64 18
  %type = load i8, ptr %typeAt
  %isFolder = icmp eq i8 %type, 4
  br i1 %isFolder, label %read, label %measure
measure:
  %name = getelementptr i8, ptr %item, i64 19
  br label %count
count:
  %i = phi i64 [0, %measure], [%i1, %more]
  %byteAt = getelementptr i8, ptr %name, i64 %i
  %byte = load i8, ptr %byteAt
  %stop = icmp eq i8 %byte, 0
  br i1 %stop, label %add, label %more
more:
  %i1 = add i64 %i, 1
  br label %count
add:
  %narrow = call ptr @duck.text.alloc(i64 %i, i64 1)
  %narrowBytes = getelementptr i8, ptr %narrow, i64 16
  call void @llvm.memcpy.p0.p0.i64(ptr %narrowBytes, ptr %name, i64 %i, i1 false)
  %text = call ptr @duck.text.convert(ptr %narrow, i64 1, i64 2)
  call void @duck.text.release(ptr %narrow)
  call void @duck.file$add(ptr %holder, ptr %text)
  br label %read
close:
  %closed = call i32 @closedir(ptr %dir)
  br label %done
done:
  %list = load ptr, ptr %holder
  ret ptr %list
}
)IR";

std::string fileRuntimeIR(const std::set<std::string> &nativeSymbols, Target target) {
  using Import = std::pair<const char *, const char *>;
  static const Import shared[] = {
      {"fclose", "declare i32 @fclose(ptr)\n"},
      {"fread", "declare i64 @fread(ptr, i64, i64, ptr)\n"},
      {"fwrite", "declare i64 @fwrite(ptr, i64, i64, ptr)\n"},
  };
  static const Import native[] = {
      {"_wfopen", "declare ptr @_wfopen(ptr, ptr)\n"},
      {"_fseeki64", "declare i32 @_fseeki64(ptr, i64, i32)\n"},
      {"_ftelli64", "declare i64 @_ftelli64(ptr)\n"},
      {"_wremove", "declare i32 @_wremove(ptr)\n"},
      {"_wmkdir", "declare i32 @_wmkdir(ptr)\n"},
      {"GetFileAttributesW", "declare i32 @GetFileAttributesW(ptr)\n"},
      {"_wfindfirst64", "declare i64 @_wfindfirst64(ptr, ptr)\n"},
      {"_wfindnext64", "declare i32 @_wfindnext64(i64, ptr)\n"},
      {"_findclose", "declare i32 @_findclose(i64)\n"},
  };
  static const Import wasm[] = {
      {"fopen", "declare ptr @fopen(ptr, ptr)\n"},
      {"fseeko", "declare i32 @fseeko(ptr, i64, i32)\n"},
      {"ftello", "declare i64 @ftello(ptr)\n"},
      {"remove", "declare i32 @remove(ptr)\n"},
      {"mkdir", "declare i32 @mkdir(ptr, i32)\n"},
      {"opendir", "declare ptr @opendir(ptr)\n"},
      {"readdir", "declare ptr @readdir(ptr)\n"},
      {"closedir", "declare i32 @closedir(ptr)\n"},
  };
  std::string ir;
  const auto declare = [&](const auto &imports) {
    for (const auto &[symbol, declaration] : imports)
      if (!nativeSymbols.count(symbol)) ir += declaration;
  };

  declare(shared);

  if (target == Target::Windows) declare(native);
  else declare(wasm);

  ir += sharedFileIR;
  ir += target == Target::Windows ? nativeFileIR : wasmFileIR;
  return ir;
}
} // namespace duck
