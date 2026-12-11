#include "Pipeline.h"

namespace duck {
// The thread layer: the few system services the task and lock runtimes use,
// behind one set of internal functions so the runtimes read the same on every
// target.
//
//   %duck.os.lock     a plain lock; all zero bits is an unlocked lock
//   %duck.os.rwlock   a reader/writer lock; zero is unlocked as well
//   @duck.os$lock, $unlock                  take and release a plain lock
//   @duck.os$rwShared, $rwUnlockShared      share a reader/writer lock
//   @duck.os$rwExclusive, $rwUnlockExclusive  and take it alone
//   @duck.os$threadStart(fn, arg)  runs i32 fn(arg) on a new thread; null on failure
//   @duck.os$threadWait(handle)    waits until fn has returned; 0 on success
//   @duck.os$threadClose(handle)   ends the handle once fn has returned
//   @duck.os$threadRetain/Release  keep a handle valid while waiting on it
//   @duck.os$processors()          processors this process may run on
//   @duck.os$watchStop()           routes stop requests to @duck$process.stopping
//
// The module declares malloc and free whenever it has this layer.
//
// Windows uses slim reader/writer locks and thread handles. Linux uses
// pthreads through the C library, with storage sized for both glibc and musl
// on x86-64 and AArch64: a pthread_mutex_t or pthread_cond_t takes at most 48
// bytes there, and their static initializers are all zero bits.
static std::string threadSystemIR(const std::set<std::string> &nativeSymbols, Target target) {
  // Set once the process is asked to stop; read by P.Stopping.
  std::string ir = "$duck$process.stopping = comdat any\n"
                   "@duck$process.stopping = linkonce_odr global i32 0, comdat\n";
  const auto declare = [&](const auto &imports) {
    for (const auto &[symbol, declaration] : imports)
      if (!nativeSymbols.count(symbol)) ir += declaration;
  };

  if (target == Target::Windows) {
    const std::pair<const char *, const char *> imports[] = {
        {"AcquireSRWLockExclusive", "declare void @AcquireSRWLockExclusive(ptr)\n"},
        {"ReleaseSRWLockExclusive", "declare void @ReleaseSRWLockExclusive(ptr)\n"},
        {"AcquireSRWLockShared", "declare void @AcquireSRWLockShared(ptr)\n"},
        {"ReleaseSRWLockShared", "declare void @ReleaseSRWLockShared(ptr)\n"},
        {"CreateThread", "declare ptr @CreateThread(ptr, i64, ptr, ptr, i32, ptr)\n"},
        {"WaitForSingleObject", "declare i32 @WaitForSingleObject(ptr, i32)\n"},
        {"CloseHandle", "declare i32 @CloseHandle(ptr)\n"},
        {"GetActiveProcessorCount", "declare i32 @GetActiveProcessorCount(i16)\n"},
        {"SetConsoleCtrlHandler", "declare i32 @SetConsoleCtrlHandler(ptr, i32)\n"},
        {"SleepConditionVariableSRW", "declare i32 @SleepConditionVariableSRW(ptr, ptr, i32, i32)\n"},
        {"WakeAllConditionVariable", "declare void @WakeAllConditionVariable(ptr)\n"},
        {"Sleep", "declare void @Sleep(i32)\n"}};
    declare(imports);
    return ir + R"IR(
%duck.os.lock = type { ptr }
%duck.os.cond = type { ptr }
%duck.os.rwlock = type { ptr }

; Waits on a condition with the lock held, for at most %ms milliseconds.
define internal void @duck.os$condWait(ptr %cond, ptr %lock, i32 %ms) {
  %woken = call i32 @SleepConditionVariableSRW(ptr %cond, ptr %lock, i32 %ms, i32 0)
  ret void
}
define internal void @duck.os$condWakeAll(ptr %cond) {
  call void @WakeAllConditionVariable(ptr %cond)
  ret void
}

define internal void @duck.os$lock(ptr %l) alwaysinline {
  call void @AcquireSRWLockExclusive(ptr %l)
  ret void
}
define internal void @duck.os$unlock(ptr %l) alwaysinline {
  call void @ReleaseSRWLockExclusive(ptr %l)
  ret void
}
define internal void @duck.os$rwExclusive(ptr %l) alwaysinline {
  call void @AcquireSRWLockExclusive(ptr %l)
  ret void
}
define internal void @duck.os$rwUnlockExclusive(ptr %l) alwaysinline {
  call void @ReleaseSRWLockExclusive(ptr %l)
  ret void
}
define internal void @duck.os$rwShared(ptr %l) alwaysinline {
  call void @AcquireSRWLockShared(ptr %l)
  ret void
}
define internal void @duck.os$rwUnlockShared(ptr %l) alwaysinline {
  call void @ReleaseSRWLockShared(ptr %l)
  ret void
}
define internal ptr @duck.os$threadStart(ptr %fn, ptr %arg) {
  %handle = call ptr @CreateThread(ptr null, i64 0, ptr %fn, ptr %arg, i32 0, ptr null)
  ret ptr %handle
}
define internal i32 @duck.os$threadWait(ptr %handle) {
  %status = call i32 @WaitForSingleObject(ptr %handle, i32 -1)
  ret i32 %status
}
define internal i32 @duck.os$threadClose(ptr %handle) {
  %closed = call i32 @CloseHandle(ptr %handle)
  ret i32 %closed
}
; A closed handle makes a later wait fail at once, which every waiter treats
; as "look again", so Windows needs no reference here.
define internal void @duck.os$threadRetain(ptr %handle) alwaysinline {
  ret void
}
define internal void @duck.os$threadRelease(ptr %handle) alwaysinline {
  ret void
}
define internal i32 @duck.os$processors() {
  %cores = call i32 @GetActiveProcessorCount(i16 -1)
  ret i32 %cores
}

; Stop requests are Ctrl+C, Ctrl+Break, closing the console window, logging
; off and shutting down. Windows runs the handler on a thread of its own. It
; only sets the flag: the program reads it at a point of its choosing. A
; second request takes the default path, which ends the process, so a
; program that never looks can still be stopped. For Ctrl+C and Ctrl+Break
; (events 0 and 1) returning is enough. For close, logoff and shutdown
; Windows ends the process as soon as this returns, so it waits instead, and
; the program's own exit ends it (Windows allows about five seconds).
define internal void @duck.os$watchStop() {
  %ignored = call i32 @SetConsoleCtrlHandler(ptr @duck.os$console, i32 1)
  ret void
}
define internal i32 @duck.os$console(i32 %event) {
entry:
  %before = atomicrmw xchg ptr @duck$process.stopping, i32 1 acq_rel
  %again = icmp ne i32 %before, 0
  br i1 %again, label %default, label %first
default:
  ret i32 0
first:
  %interrupt = icmp ule i32 %event, 1
  br i1 %interrupt, label %handled, label %hold
handled:
  ret i32 1
hold:
  call void @Sleep(i32 100)
  br label %hold
}
)IR";
  }

  const std::pair<const char *, const char *> imports[] = {
      {"pthread_mutex_lock", "declare i32 @pthread_mutex_lock(ptr)\n"},
      {"pthread_mutex_unlock", "declare i32 @pthread_mutex_unlock(ptr)\n"},
      {"pthread_cond_wait", "declare i32 @pthread_cond_wait(ptr, ptr)\n"},
      {"pthread_cond_signal", "declare i32 @pthread_cond_signal(ptr)\n"},
      {"pthread_cond_broadcast", "declare i32 @pthread_cond_broadcast(ptr)\n"},
      {"pthread_cond_timedwait", "declare i32 @pthread_cond_timedwait(ptr, ptr, ptr)\n"},
      {"clock_gettime", "declare i32 @clock_gettime(i32, ptr)\n"},
      {"pthread_create", "declare i32 @pthread_create(ptr, ptr, ptr, ptr)\n"},
      {"pthread_join", "declare i32 @pthread_join(i64, ptr)\n"},
      {"sched_getaffinity", "declare i32 @sched_getaffinity(i32, i64, ptr)\n"},
      {"signal", "declare ptr @signal(i32, ptr)\n"},
      {"raise", "declare i32 @raise(i32)\n"}};
  declare(imports);
  return ir + R"IR(
%duck.os.lock = type { [8 x i64] }
%duck.os.cond = type { [8 x i64] }
; A reader/writer lock that lets a waiting writer in before new readers, so an
; exclusive ${ } block is never starved by a stream of shared ones:
; { mutex, readers' wake, writers' wake, readers inside, writer inside, writers waiting }
%duck.os.rwlock = type { %duck.os.lock, %duck.os.cond, %duck.os.cond, i32, i32, i32 }

define internal void @duck.os$lock(ptr %l) alwaysinline {
  %r = call i32 @pthread_mutex_lock(ptr %l)
  ret void
}
define internal void @duck.os$unlock(ptr %l) alwaysinline {
  %r = call i32 @pthread_mutex_unlock(ptr %l)
  ret void
}
; Waits on a condition with the lock held, for at most %ms milliseconds of
; CLOCK_REALTIME (0), which pthread_cond_timedwait measures by default.
define internal void @duck.os$condWait(ptr %cond, ptr %lock, i32 %ms) {
  %ts = alloca { i64, i64 }
  %got = call i32 @clock_gettime(i32 0, ptr %ts)
  %sp = getelementptr { i64, i64 }, ptr %ts, i32 0, i32 0
  %np = getelementptr { i64, i64 }, ptr %ts, i32 0, i32 1
  %s = load i64, ptr %sp
  %n = load i64, ptr %np
  %ms64 = zext i32 %ms to i64
  %more = mul i64 %ms64, 1000000
  %total = add i64 %n, %more
  %carry = udiv i64 %total, 1000000000
  %rest = urem i64 %total, 1000000000
  %later = add i64 %s, %carry
  store i64 %later, ptr %sp
  store i64 %rest, ptr %np
  %waited = call i32 @pthread_cond_timedwait(ptr %cond, ptr %lock, ptr %ts)
  ret void
}
define internal void @duck.os$condWakeAll(ptr %cond) {
  %r = call i32 @pthread_cond_broadcast(ptr %cond)
  ret void
}
define internal void @duck.os$rwShared(ptr %l) {
entry:
  %wake = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 1
  %readers = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 3
  %writer = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 4
  %waiting = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 5
  %locked = call i32 @pthread_mutex_lock(ptr %l)
  br label %check
check:
  %w = load i32, ptr %writer
  %q = load i32, ptr %waiting
  %busy = or i32 %w, %q
  %blocked = icmp ne i32 %busy, 0
  br i1 %blocked, label %wait, label %enter
wait:
  %waited = call i32 @pthread_cond_wait(ptr %wake, ptr %l)
  br label %check
enter:
  %n = load i32, ptr %readers
  %n1 = add i32 %n, 1
  store i32 %n1, ptr %readers
  %unlocked = call i32 @pthread_mutex_unlock(ptr %l)
  ret void
}
define internal void @duck.os$rwUnlockShared(ptr %l) {
entry:
  %wake = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 2
  %readers = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 3
  %waiting = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 5
  %locked = call i32 @pthread_mutex_lock(ptr %l)
  %n = load i32, ptr %readers
  %n1 = sub i32 %n, 1
  store i32 %n1, ptr %readers
  %last = icmp eq i32 %n1, 0
  %q = load i32, ptr %waiting
  %someone = icmp ne i32 %q, 0
  %hand = and i1 %last, %someone
  br i1 %hand, label %signal, label %done
signal:
  %signaled = call i32 @pthread_cond_signal(ptr %wake)
  br label %done
done:
  %unlocked = call i32 @pthread_mutex_unlock(ptr %l)
  ret void
}
define internal void @duck.os$rwExclusive(ptr %l) {
entry:
  %wake = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 2
  %readers = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 3
  %writer = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 4
  %waiting = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 5
  %locked = call i32 @pthread_mutex_lock(ptr %l)
  %q = load i32, ptr %waiting
  %q1 = add i32 %q, 1
  store i32 %q1, ptr %waiting
  br label %check
check:
  %w = load i32, ptr %writer
  %n = load i32, ptr %readers
  %busy = or i32 %w, %n
  %blocked = icmp ne i32 %busy, 0
  br i1 %blocked, label %wait, label %enter
wait:
  %waited = call i32 @pthread_cond_wait(ptr %wake, ptr %l)
  br label %check
enter:
  %left = load i32, ptr %waiting
  %left1 = sub i32 %left, 1
  store i32 %left1, ptr %waiting
  store i32 1, ptr %writer
  %unlocked = call i32 @pthread_mutex_unlock(ptr %l)
  ret void
}
define internal void @duck.os$rwUnlockExclusive(ptr %l) {
entry:
  %readersWake = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 1
  %writersWake = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 2
  %writer = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 4
  %waiting = getelementptr %duck.os.rwlock, ptr %l, i32 0, i32 5
  %locked = call i32 @pthread_mutex_lock(ptr %l)
  store i32 0, ptr %writer
  %q = load i32, ptr %waiting
  %writers = icmp ne i32 %q, 0
  br i1 %writers, label %next, label %all
next:
  %signaled = call i32 @pthread_cond_signal(ptr %writersWake)
  br label %done
all:
  %broadcast = call i32 @pthread_cond_broadcast(ptr %readersWake)
  br label %done
done:
  %unlocked = call i32 @pthread_mutex_unlock(ptr %l)
  ret void
}
)IR" R"IR(
; A thread record. A pthread can be joined only once, while a task may be
; waited for from several places, so waiting watches a flag the thread sets
; as its function returns, and only closing joins. The record is freed when
; its last reference goes: the handle's own, plus any taken by a waiter.
;   { pthread_t, mutex, cond, i32 done, i32 references, ptr fn, ptr arg }
%duck.os.thread = type { i64, %duck.os.lock, %duck.os.cond, i32, i32, ptr, ptr }

define internal ptr @duck.os$threadMain(ptr %t) {
entry:
  %fnAt = getelementptr %duck.os.thread, ptr %t, i32 0, i32 5
  %argAt = getelementptr %duck.os.thread, ptr %t, i32 0, i32 6
  %fn = load ptr, ptr %fnAt
  %arg = load ptr, ptr %argAt
  %result = call i32 %fn(ptr %arg)
  %m = getelementptr %duck.os.thread, ptr %t, i32 0, i32 1
  %c = getelementptr %duck.os.thread, ptr %t, i32 0, i32 2
  %doneAt = getelementptr %duck.os.thread, ptr %t, i32 0, i32 3
  %locked = call i32 @pthread_mutex_lock(ptr %m)
  store i32 1, ptr %doneAt
  %woken = call i32 @pthread_cond_broadcast(ptr %c)
  %unlocked = call i32 @pthread_mutex_unlock(ptr %m)
  ret ptr null
}
define internal ptr @duck.os$threadStart(ptr %fn, ptr %arg) {
entry:
  %size = ptrtoint ptr getelementptr (%duck.os.thread, ptr null, i32 1) to i64
  %t = call ptr @malloc(i64 %size)
  %none = icmp eq ptr %t, null
  br i1 %none, label %fail, label %fill
fill:
  call void @llvm.memset.p0.i64(ptr %t, i8 0, i64 %size, i1 false)
  %refs = getelementptr %duck.os.thread, ptr %t, i32 0, i32 4
  store i32 1, ptr %refs
  %fnAt = getelementptr %duck.os.thread, ptr %t, i32 0, i32 5
  %argAt = getelementptr %duck.os.thread, ptr %t, i32 0, i32 6
  store ptr %fn, ptr %fnAt
  store ptr %arg, ptr %argAt
  %r = call i32 @pthread_create(ptr %t, ptr null, ptr @duck.os$threadMain, ptr %t)
  %ok = icmp eq i32 %r, 0
  br i1 %ok, label %started, label %undo
started:
  ret ptr %t
undo:
  call void @free(ptr %t)
  br label %fail
fail:
  ret ptr null
}
define internal i32 @duck.os$threadWait(ptr %t) {
entry:
  %m = getelementptr %duck.os.thread, ptr %t, i32 0, i32 1
  %c = getelementptr %duck.os.thread, ptr %t, i32 0, i32 2
  %doneAt = getelementptr %duck.os.thread, ptr %t, i32 0, i32 3
  %locked = call i32 @pthread_mutex_lock(ptr %m)
  br label %check
check:
  %done = load i32, ptr %doneAt
  %over = icmp ne i32 %done, 0
  br i1 %over, label %finish, label %wait
wait:
  %waited = call i32 @pthread_cond_wait(ptr %c, ptr %m)
  br label %check
finish:
  %unlocked = call i32 @pthread_mutex_unlock(ptr %m)
  ret i32 0
}
define internal void @duck.os$threadRetain(ptr %t) {
  %refs = getelementptr %duck.os.thread, ptr %t, i32 0, i32 4
  %before = atomicrmw add ptr %refs, i32 1 acq_rel
  ret void
}
define internal void @duck.os$threadRelease(ptr %t) {
entry:
  %refs = getelementptr %duck.os.thread, ptr %t, i32 0, i32 4
  %before = atomicrmw sub ptr %refs, i32 1 acq_rel
  %last = icmp eq i32 %before, 1
  br i1 %last, label %free, label %done
free:
  call void @free(ptr %t)
  br label %done
done:
  ret void
}
define internal i32 @duck.os$threadClose(ptr %t) {
  %thread = load i64, ptr %t
  %joined = call i32 @pthread_join(i64 %thread, ptr null)
  call void @duck.os$threadRelease(ptr %t)
  ret i32 1
}

; The processors in this process's affinity mask, which a container's cpuset
; or taskset narrows; 0 when the mask cannot be read (up to 1024 processors).
declare <16 x i64> @llvm.ctpop.v16i64(<16 x i64>)
declare i64 @llvm.vector.reduce.add.v16i64(<16 x i64>)
define internal i32 @duck.os$processors() {
entry:
  %mask = alloca <16 x i64>, align 8
  store <16 x i64> zeroinitializer, ptr %mask, align 8
  %r = call i32 @sched_getaffinity(i32 0, i64 128, ptr %mask)
  %ok = icmp eq i32 %r, 0
  br i1 %ok, label %count, label %unknown
count:
  %bits = load <16 x i64>, ptr %mask, align 8
  %each = call <16 x i64> @llvm.ctpop.v16i64(<16 x i64> %bits)
  %total = call i64 @llvm.vector.reduce.add.v16i64(<16 x i64> %each)
  %cores = trunc i64 %total to i32
  ret i32 %cores
unknown:
  ret i32 0
}

; Stop requests are SIGTERM (systemctl stop, docker stop, kill), SIGINT
; (Ctrl+C) and SIGHUP (the terminal closed). The handler only sets the flag;
; a second request restores the default action and raises the signal again,
; which ends the process. A signal the process was started with ignored (nohup
; ignores SIGHUP, a background job SIGINT) stays ignored.
define internal void @duck.os$stopSignal(i32 %signal) {
entry:
  %before = atomicrmw xchg ptr @duck$process.stopping, i32 1 acq_rel
  %again = icmp ne i32 %before, 0
  br i1 %again, label %default, label %done
default:
  %previous = call ptr @signal(i32 %signal, ptr null)
  %raised = call i32 @raise(i32 %signal)
  br label %done
done:
  ret void
}
define internal void @duck.os$watchSignal(i32 %signal) {
entry:
  %previous = call ptr @signal(i32 %signal, ptr @duck.os$stopSignal)
  %ignored = icmp eq ptr %previous, inttoptr (i64 1 to ptr)
  br i1 %ignored, label %restore, label %done
restore:
  %again = call ptr @signal(i32 %signal, ptr inttoptr (i64 1 to ptr))
  br label %done
done:
  ret void
}
define internal void @duck.os$watchStop() {
  call void @duck.os$watchSignal(i32 15)
  call void @duck.os$watchSignal(i32 2)
  call void @duck.os$watchSignal(i32 1)
  ret void
}
)IR";
}

// Worker tasks for calls with known effects, on system threads (see the
// thread layer below).
// DUCK_WORKERS limits how many threads may run Duck code at once, including
// the caller; it defaults to the active processor count. When the limit is
// reached, or a thread cannot be created, the task runs inline on the caller,
// so nested spawns never wait for a free worker. DUCK_WORKERS=1 runs every
// task inline, in source order. A task record lives in the spawning frame;
// the compiler joins it before that frame can exit.
std::string taskRuntimeIR(const std::set<std::string> &nativeSymbols) {
  std::string ir;
  // Call sites state complete function types, so an existing program
  // declaration of the same symbol can be reused.
  const std::pair<const char *, const char *> imports[] = {
      {"getenv", "declare ptr @getenv(ptr)\n"},
      {"atoi", "declare i32 @atoi(ptr)\n"},
      {"atexit", "declare i32 @atexit(ptr)\n"}};

  for (const auto &[symbol, declaration] : imports)
    if (!nativeSymbols.count(symbol)) ir += declaration;

  return ir + R"IR(
$duck.task.limit = comdat any
$duck.task.active = comdat any
$duck.thread.registryLock = comdat any
@duck.task.limit = linkonce_odr global i32 0, comdat
@duck.task.active = linkonce_odr global i32 0, comdat
@duck.thread.registryLock = linkonce_odr global %duck.os.lock zeroinitializer, comdat
@duck.task.variable = private unnamed_addr constant [13 x i8] c"DUCK_WORKERS\00"

define internal i32 @duck.task$limit() {
entry:
  %cached = load atomic i32, ptr @duck.task.limit monotonic, align 4
  %known = icmp sgt i32 %cached, 0
  br i1 %known, label %done, label %read
read:
  %text = call ptr @getenv(ptr @duck.task.variable)
  %unset = icmp eq ptr %text, null
  br i1 %unset, label %hardware, label %parse
parse:
  %requested = call i32 @atoi(ptr %text)
  %valid = icmp sgt i32 %requested, 0
  br i1 %valid, label %store, label %hardware
hardware:
  %cores = call i32 @duck.os$processors()
  %some = icmp sgt i32 %cores, 0
  %count = select i1 %some, i32 %cores, i32 1
  br label %store
store:
  %limit = phi i32 [ %requested, %parse ], [ %count, %hardware ]
  store atomic i32 %limit, ptr @duck.task.limit monotonic, align 4
  ret i32 %limit
done:
  ret i32 %cached
}

; Slots stay at stable addresses until process exit. Only allocation and reuse
; take the registry lock. Readers follow atomically published next links.
define internal ptr @duck.thread$reserve(ptr %function, ptr %task) {
entry:
  call void @duck.os$lock(ptr @duck.thread.registryLock)
  br label %scan
scan:
  %previous = phi ptr [ @duck$thread.main, %entry ], [ %next, %inspect ]
  %link = getelementptr %duck.thread.slot, ptr %previous, i32 0, i32 1
  %next = load atomic ptr, ptr %link acquire, align 8
  %end = icmp eq ptr %next, null
  br i1 %end, label %allocate, label %inspect
inspect:
  %state = load atomic i32, ptr %next acquire, align 4
  %idle = icmp eq i32 %state, 0
  br i1 %idle, label %reuse, label %scan
allocate:
  %size = ptrtoint ptr getelementptr (%duck.thread.slot, ptr null, i32 1) to i64
  %new = call ptr @malloc(i64 %size)
  %failed = icmp eq ptr %new, null
  br i1 %failed, label %done, label %publish
publish:
  store %duck.thread.slot { i32 4, ptr null, ptr null, ptr null }, ptr %new
  store atomic ptr %new, ptr %link release, align 8
  br label %bind
reuse:
  store atomic i32 4, ptr %next release, align 4
  br label %bind
bind:
  %slot = phi ptr [ %new, %publish ], [ %next, %reuse ]
  %fn = getelementptr %duck.thread.slot, ptr %slot, i32 0, i32 2
  %arg = getelementptr %duck.thread.slot, ptr %slot, i32 0, i32 3
  store ptr %function, ptr %fn
  store ptr %task, ptr %arg
  br label %done
done:
  %result = phi ptr [ null, %allocate ], [ %slot, %bind ]
  call void @duck.os$unlock(ptr @duck.thread.registryLock)
  ret ptr %result
}

define internal i32 @duck.thread$run(ptr %slot) {
  store ptr %slot, ptr @duck$thread.self
  %f = getelementptr %duck.thread.slot, ptr %slot, i32 0, i32 2
  %a = getelementptr %duck.thread.slot, ptr %slot, i32 0, i32 3
  %fn = load ptr, ptr %f
  %arg = load ptr, ptr %a
  store atomic i32 1, ptr %slot release, align 4
  %result = call i32 %fn(ptr %arg)
  store ptr null, ptr @duck$thread.self
  store atomic i32 0, ptr %slot release, align 4
  ret i32 %result
}

; Sample each slot once. Mode 0 counts slots, 1 live threads, 2 running.
define internal i32 @duck.thread$count(i32 %mode) {
entry:
  br label %scan
scan:
  %slot = phi ptr [ @duck$thread.main, %entry ], [ %next, %scan ]
  %count = phi i32 [ 0, %entry ], [ %total, %scan ]
  %state = load atomic i32, ptr %slot acquire, align 4
  %running = icmp eq i32 %state, 1
  %positive = icmp uge i32 %state, 1
  %started = icmp ule i32 %state, 3
  %live = and i1 %positive, %started
  %all = icmp eq i32 %mode, 0
  %onlyLive = icmp eq i32 %mode, 1
  %matched = select i1 %onlyLive, i1 %live, i1 %running
  %included = or i1 %all, %matched
  %add = zext i1 %included to i32
  %total = add i32 %count, %add
  %link = getelementptr %duck.thread.slot, ptr %slot, i32 0, i32 1
  %next = load atomic ptr, ptr %link acquire, align 8
  %end = icmp eq ptr %next, null
  br i1 %end, label %done, label %scan
done:
  ret i32 %total
}

define internal i32 @duck.thread$status(i32 %index) {
entry:
  %negative = icmp slt i32 %index, 0
  br i1 %negative, label %invalid, label %scan
scan:
  %i = phi i32 [ 0, %entry ], [ %following, %advance ]
  %slot = phi ptr [ @duck$thread.main, %entry ], [ %next, %advance ]
  %found = icmp eq i32 %i, %index
  br i1 %found, label %read, label %advance
advance:
  %link = getelementptr %duck.thread.slot, ptr %slot, i32 0, i32 1
  %next = load atomic ptr, ptr %link acquire, align 8
  %end = icmp eq ptr %next, null
  %following = add i32 %i, 1
  br i1 %end, label %invalid, label %scan
read:
  %state = load atomic i32, ptr %slot acquire, align 4
  ret i32 %state
invalid:
  call void @llvm.trap()
  unreachable
}

; Returns the thread handle, or null when the task already ran inline.
define internal ptr @duck.task$spawn(ptr %function, ptr %task) {
entry:
  ; A thread holding ${ } locks must not wait on work that may need them.
  %ordered = load i32, ptr @duck$lock.mode
  %locked = icmp ne i32 %ordered, 0
  br i1 %locked, label %direct, label %measure
measure:
  %limit = call i32 @duck.task$limit()
  ; Saturated workers are the common case in recursive work; check without writing.
  %seen = load atomic i32, ptr @duck.task.active monotonic, align 4
  %projected = add i32 %seen, 2
  %room = icmp sle i32 %projected, %limit
  br i1 %room, label %claim, label %direct
direct:
  %result = call i32 %function(ptr %task)
  ret ptr null
claim:
  %previous = atomicrmw add ptr @duck.task.active, i32 1 seq_cst
  %running = add i32 %previous, 2
  %allowed = icmp sle i32 %running, %limit
  br i1 %allowed, label %create, label %inline
create:
  %slot = call ptr @duck.thread$reserve(ptr %function, ptr %task)
  %reserved = icmp ne ptr %slot, null
  br i1 %reserved, label %launch, label %inline
launch:
  %handle = call ptr @duck.os$threadStart(ptr @duck.thread$run, ptr %slot)
  %created = icmp ne ptr %handle, null
  br i1 %created, label %started, label %cancel
cancel:
  store atomic i32 0, ptr %slot release, align 4
  br label %inline
started:
  ret ptr %handle
inline:
  %undo = atomicrmw sub ptr @duck.task.active, i32 1 seq_cst
  %ignored = call i32 %function(ptr %task)
  ret ptr null
}

; Waiting for thread exit orders the worker's result store before the caller's load.
define internal void @duck.task$join(ptr %handle) {
entry:
  %inline = icmp eq ptr %handle, null
  br i1 %inline, label %done, label %wait
wait:
  call void @duck.thread$mark(i32 2)
  %status = call i32 @duck.os$threadWait(ptr %handle)
  call void @duck.thread$mark(i32 1)
  %failed = icmp ne i32 %status, 0
  br i1 %failed, label %trap, label %close
trap:
  call void @llvm.trap()
  unreachable
close:
  %closed = call i32 @duck.os$threadClose(ptr %handle)
  %finished = atomicrmw sub ptr @duck.task.active, i32 1 seq_cst
  br label %done
done:
  ret void
}

; Tasks started by P{ }. Each always gets a thread of its own: it never runs
; inline and does not count against DUCK_WORKERS, since its body may loop
; until asked to stop. A record is
;   { i32 finished, i32 stop requested, ptr thread handle, ptr body, ptr env, ptr next }
; and stays linked in one program-wide list until its handle is dropped, so
; the program can stop and wait for every task still running when it exits.
%duck.detached = type { i32, i32, ptr, ptr, ptr, ptr }
$duck.detached.list = comdat any
$duck.detached.lock = comdat any
$duck.detached.exit = comdat any
$duck$detached.self = comdat any
@duck.detached.list = linkonce_odr global ptr null, comdat
@duck.detached.lock = linkonce_odr global %duck.os.lock zeroinitializer, comdat
@duck.detached.exit = linkonce_odr global i32 0, comdat
; The record of the task running on this thread, or null.
@duck$detached.self = linkonce_odr thread_local global ptr null, comdat

define internal i32 @duck.detached$run(ptr %task) {
entry:
  store ptr %task, ptr @duck$detached.self
  %f = getelementptr %duck.detached, ptr %task, i32 0, i32 3
  %e = getelementptr %duck.detached, ptr %task, i32 0, i32 4
  %fn = load ptr, ptr %f
  %env = load ptr, ptr %e
  ; A scheduler slot makes the task visible to P.Thread[i].Status.
  %slot = call ptr @duck.thread$reserve(ptr %fn, ptr %env)
  %tracked = icmp ne ptr %slot, null
  br i1 %tracked, label %enter, label %body
enter:
  store ptr %slot, ptr @duck$thread.self
  store atomic i32 1, ptr %slot release, align 4
  br label %body
body:
  %ignored = call i32 %fn(ptr %env)
  br i1 %tracked, label %leave, label %finish
leave:
  store ptr null, ptr @duck$thread.self
  store atomic i32 0, ptr %slot release, align 4
  br label %finish
finish:
  store ptr null, ptr @duck$detached.self
  store atomic i32 1, ptr %task release, align 4
  ret i32 0
}

define internal ptr @duck.detached$start(ptr %fn, ptr %env) {
entry:
  %size = ptrtoint ptr getelementptr (%duck.detached, ptr null, i32 1) to i64
  %task = call ptr @malloc(i64 %size)
  %none = icmp eq ptr %task, null
  br i1 %none, label %fail, label %fill
fill:
  store %duck.detached zeroinitializer, ptr %task
  %f = getelementptr %duck.detached, ptr %task, i32 0, i32 3
  %e = getelementptr %duck.detached, ptr %task, i32 0, i32 4
  store ptr %fn, ptr %f
  store ptr %env, ptr %e
  ; Whatever is still running when Main returns is stopped and waited for.
  %registered = atomicrmw xchg ptr @duck.detached.exit, i32 1 seq_cst
  %first = icmp eq i32 %registered, 0
  br i1 %first, label %hook, label %link
hook:
  %hooked = call i32 @atexit(ptr @duck.detached$exit)
  br label %link
link:
  call void @duck.os$lock(ptr @duck.detached.lock)
  %head = load ptr, ptr @duck.detached.list
  %n = getelementptr %duck.detached, ptr %task, i32 0, i32 5
  store ptr %head, ptr %n
  store ptr %task, ptr @duck.detached.list
  call void @duck.os$unlock(ptr @duck.detached.lock)
  %handle = call ptr @duck.os$threadStart(ptr @duck.detached$run, ptr %task)
  %created = icmp ne ptr %handle, null
  br i1 %created, label %started, label %fail
started:
  %h = getelementptr %duck.detached, ptr %task, i32 0, i32 2
  store atomic ptr %handle, ptr %h release, align 8
  ret ptr %task
fail:
  call void @llvm.trap()
  unreachable
}

; t.Stop(): asks the task to stop. Its body sees P.Stopping become true.
define internal void @duck.detached$stop(ptr %task) {
entry:
  %none = icmp eq ptr %task, null
  br i1 %none, label %done, label %ask
ask:
  %s = getelementptr %duck.detached, ptr %task, i32 0, i32 1
  store atomic i32 1, ptr %s release, align 4
  br label %done
done:
  ret void
}

; t.Done: true once the body has returned, and for a task that holds nothing.
define internal i1 @duck.detached$done(ptr %task) {
entry:
  %none = icmp eq ptr %task, null
  br i1 %none, label %yes, label %read
read:
  %state = load atomic i32, ptr %task acquire, align 4
  %finished = icmp ne i32 %state, 0
  ret i1 %finished
yes:
  ret i1 1
}

)IR" R"IR(
; The process was asked to stop (see @duck.os$watchStop for what counts).
; One flag for the whole program, shared by every module, and the handler
; that sets it is installed the first time any code reads P.Stopping, so a
; program that never asks keeps the system's default.
$duck$process.watching = comdat any
@duck$process.watching = linkonce_odr global i32 0, comdat

define internal void @duck.process$watch() {
entry:
  %watching = load atomic i32, ptr @duck$process.watching acquire, align 4
  %installed = icmp ne i32 %watching, 0
  br i1 %installed, label %done, label %claim
claim:
  %before = atomicrmw xchg ptr @duck$process.watching, i32 1 acq_rel
  %first = icmp eq i32 %before, 0
  br i1 %first, label %install, label %done
install:
  call void @duck.os$watchStop()
  br label %done
done:
  ret void
}

; P.Stopping: the process was asked to stop, or, in a task, the task was.
define internal i1 @duck.detached$stopping() {
entry:
  call void @duck.process$watch()
  %process = load atomic i32, ptr @duck$process.stopping acquire, align 4
  %processStops = icmp ne i32 %process, 0
  br i1 %processStops, label %yes, label %own
yes:
  ret i1 1
own:
  %task = load ptr, ptr @duck$detached.self
  %none = icmp eq ptr %task, null
  br i1 %none, label %no, label %read
read:
  %s = getelementptr %duck.detached, ptr %task, i32 0, i32 1
  %asked = load atomic i32, ptr %s acquire, align 4
  %stopping = icmp ne i32 %asked, 0
  ret i1 %stopping
no:
  ret i1 0
}

; t.Join(): waits until the body has returned. A task cannot wait for itself,
; and a thread inside ${ } must not wait on work that may need its locks.
define internal void @duck.detached$join(ptr %task) {
entry:
  %none = icmp eq ptr %task, null
  br i1 %none, label %done, label %check
check:
  %self = load ptr, ptr @duck$detached.self
  %itself = icmp eq ptr %self, %task
  %mode = load i32, ptr @duck$lock.mode
  %locked = icmp ne i32 %mode, 0
  %invalid = or i1 %itself, %locked
  br i1 %invalid, label %trap, label %finished
finished:
  %state = load atomic i32, ptr %task acquire, align 4
  %over = icmp ne i32 %state, 0
  br i1 %over, label %done, label %wait
wait:
  %h = getelementptr %duck.detached, ptr %task, i32 0, i32 2
  %handle = load atomic ptr, ptr %h acquire, align 8
  call void @duck.thread$mark(i32 2)
  %status = call i32 @duck.os$threadWait(ptr %handle)
  call void @duck.thread$mark(i32 1)
  %failed = icmp ne i32 %status, 0
  br i1 %failed, label %trap, label %done
trap:
  call void @llvm.trap()
  unreachable
done:
  ret void
}

; Ends a task's handle: asks it to stop, waits for it, and frees its record.
define internal void @duck.detached$drop(ptr %task) {
entry:
  %none = icmp eq ptr %task, null
  br i1 %none, label %done, label %end
end:
  call void @duck.detached$stop(ptr %task)
  call void @duck.detached$join(ptr %task)
  ; Wait for the thread itself too, so its handle can be closed.
  %h = getelementptr %duck.detached, ptr %task, i32 0, i32 2
  %handle = load atomic ptr, ptr %h acquire, align 8
  %waited = call i32 @duck.os$threadWait(ptr %handle)
  call void @duck.os$lock(ptr @duck.detached.lock)
  br label %scan
scan:
  %link = phi ptr [ @duck.detached.list, %end ], [ %next, %advance ]
  %at = load ptr, ptr %link
  %missing = icmp eq ptr %at, null
  br i1 %missing, label %unlinked, label %compare
compare:
  %found = icmp eq ptr %at, %task
  br i1 %found, label %unlink, label %advance
advance:
  %next = getelementptr %duck.detached, ptr %at, i32 0, i32 5
  br label %scan
unlink:
  %n = getelementptr %duck.detached, ptr %task, i32 0, i32 5
  %after = load ptr, ptr %n
  store ptr %after, ptr %link
  br label %unlinked
unlinked:
  call void @duck.os$unlock(ptr @duck.detached.lock)
  %closed = call i32 @duck.os$threadClose(ptr %handle)
  call void @free(ptr %task)
  br label %done
done:
  ret void
}

; Drops the task held in a variable or field, leaving it null.
define internal void @duck.detached$dropSlot(ptr %slot) {
  %task = load ptr, ptr %slot
  store ptr null, ptr %slot
  call void @duck.detached$drop(ptr %task)
  ret void
}

; At exit: asks every task still running to stop, then waits until each body
; has returned, so none is cut off mid-step. Records are only read here, under
; the list lock; a task's owner may still drop it meanwhile, which unlinks it
; under the same lock first. Handles in static fields are never dropped, and
; end here.
define internal void @duck.detached$exit() {
entry:
  call void @duck.os$lock(ptr @duck.detached.lock)
  br label %ask
ask:
  %from = phi ptr [ @duck.detached.list, %entry ], [ %link, %asked ]
  %each = load ptr, ptr %from
  %end = icmp eq ptr %each, null
  br i1 %end, label %asking, label %asked
asked:
  call void @duck.detached$stop(ptr %each)
  %link = getelementptr %duck.detached, ptr %each, i32 0, i32 5
  br label %ask
asking:
  call void @duck.os$unlock(ptr @duck.detached.lock)
  br label %find
find:
  ; The first task still running, other than the one calling exit, if any.
  call void @duck.os$lock(ptr @duck.detached.lock)
  %self = load ptr, ptr @duck$detached.self
  br label %scan
scan:
  %at = phi ptr [ @duck.detached.list, %find ], [ %next, %skip ]
  %task = load ptr, ptr %at
  %none = icmp eq ptr %task, null
  br i1 %none, label %finished, label %inspect
inspect:
  %next = getelementptr %duck.detached, ptr %task, i32 0, i32 5
  %state = load atomic i32, ptr %task acquire, align 4
  %over = icmp ne i32 %state, 0
  %itself = icmp eq ptr %task, %self
  %pass = or i1 %over, %itself
  br i1 %pass, label %skip, label %wait
skip:
  br label %scan
wait:
  %h = getelementptr %duck.detached, ptr %task, i32 0, i32 2
  %handle = load atomic ptr, ptr %h acquire, align 8
  ; Its owner may drop the task while this waits, so hold the thread record.
  call void @duck.os$threadRetain(ptr %handle)
  call void @duck.os$unlock(ptr @duck.detached.lock)
  %status = call i32 @duck.os$threadWait(ptr %handle)
  call void @duck.os$threadRelease(ptr %handle)
  br label %find
finished:
  call void @duck.os$unlock(ptr @duck.detached.lock)
  ret void
}
)IR" R"IR(
; `T channel`: a queue threads share. Every operation takes its lock, so no
; access races; a Take with nothing to take waits on its condition.
; { lock, cond, i64 element size, ptr element cleanup, ptr ring buffer,
;   i64 capacity, i64 head, i64 count, i32 closed }
; A channel's slot starts null. The first operation creates the channel and
; publishes it with compare-and-swap, so two threads never make two.
%duck.channel = type { %duck.os.lock, %duck.os.cond, i64, ptr, ptr, i64, i64, i64, i32 }

define internal ptr @duck.channel$get(ptr %slot, i64 %size, ptr %cleanup) {
entry:
  %have = load atomic ptr, ptr %slot acquire, align 8
  %exists = icmp ne ptr %have, null
  br i1 %exists, label %done, label %make
done:
  ret ptr %have
make:
  %bytes = ptrtoint ptr getelementptr (%duck.channel, ptr null, i32 1) to i64
  %c = call ptr @malloc(i64 %bytes)
  %failed = icmp eq ptr %c, null
  br i1 %failed, label %trap, label %init
trap:
  call void @llvm.trap()
  unreachable
init:
  call void @llvm.memset.p0.i64(ptr %c, i8 0, i64 %bytes, i1 false)
  %sizeSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 2
  store i64 %size, ptr %sizeSlot
  %cleanupSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 3
  store ptr %cleanup, ptr %cleanupSlot
  %pair = cmpxchg ptr %slot, ptr null, ptr %c acq_rel acquire
  %won = extractvalue { ptr, i1 } %pair, 1
  br i1 %won, label %mine, label %lost
mine:
  ret ptr %c
lost:
  call void @free(ptr %c)
  %winner = extractvalue { ptr, i1 } %pair, 0
  ret ptr %winner
}

; Doubles the ring (at least 8 elements), unwrapping it to start at 0.
define internal void @duck.channel$grow(ptr %c, i64 %size) {
entry:
  %capSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 5
  %headSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 6
  %countSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 7
  %bufSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 4
  %cap = load i64, ptr %capSlot
  %head = load i64, ptr %headSlot
  %count = load i64, ptr %countSlot
  %buf = load ptr, ptr %bufSlot
  %doubled = shl i64 %cap, 1
  %small = icmp ult i64 %doubled, 8
  %newCap = select i1 %small, i64 8, i64 %doubled
  %bytes = mul i64 %newCap, %size
  %new = call ptr @malloc(i64 %bytes)
  %failed = icmp eq ptr %new, null
  br i1 %failed, label %trap, label %loop
trap:
  call void @llvm.trap()
  unreachable
loop:
  %i = phi i64 [ 0, %entry ], [ %next, %copy ]
  %more = icmp ult i64 %i, %count
  br i1 %more, label %copy, label %finish
copy:
  %position = add i64 %head, %i
  %wrapped = urem i64 %position, %cap
  %fromOffset = mul i64 %wrapped, %size
  %from = getelementptr i8, ptr %buf, i64 %fromOffset
  %toOffset = mul i64 %i, %size
  %to = getelementptr i8, ptr %new, i64 %toOffset
  call void @llvm.memmove.p0.p0.i64(ptr %to, ptr %from, i64 %size, i1 false)
  %next = add i64 %i, 1
  br label %loop
finish:
  call void @free(ptr %buf)
  store ptr %new, ptr %bufSlot
  store i64 %newCap, ptr %capSlot
  store i64 0, ptr %headSlot
  ret void
}

; Moves the element at %value into the channel. A closed channel takes
; nothing: the element is cleaned up instead.
define internal void @duck.channel$send(ptr %slot, i64 %size, ptr %cleanup, ptr %value) {
entry:
  %c = call ptr @duck.channel$get(ptr %slot, i64 %size, ptr %cleanup)
  call void @duck.os$lock(ptr %c)
  %closedSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 8
  %closed = load i32, ptr %closedSlot
  %isClosed = icmp ne i32 %closed, 0
  br i1 %isClosed, label %discard, label %room
discard:
  call void @duck.os$unlock(ptr %c)
  %none = icmp eq ptr %cleanup, null
  br i1 %none, label %out, label %clean
clean:
  call void %cleanup(ptr %value)
  br label %out
out:
  ret void
room:
  %capSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 5
  %countSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 7
  %count = load i64, ptr %countSlot
  %cap = load i64, ptr %capSlot
  %full = icmp eq i64 %count, %cap
  br i1 %full, label %grow, label %put
grow:
  call void @duck.channel$grow(ptr %c, i64 %size)
  br label %put
put:
  %bufSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 4
  %headSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 6
  %buf = load ptr, ptr %bufSlot
  %head = load i64, ptr %headSlot
  %cap2 = load i64, ptr %capSlot
  %sum = add i64 %head, %count
  %at = urem i64 %sum, %cap2
  %offset = mul i64 %at, %size
  %to = getelementptr i8, ptr %buf, i64 %offset
  call void @llvm.memmove.p0.p0.i64(ptr %to, ptr %value, i64 %size, i1 false)
  %grown = add i64 %count, 1
  store i64 %grown, ptr %countSlot
  call void @duck.os$unlock(ptr %c)
  %cond = getelementptr %duck.channel, ptr %c, i32 0, i32 1
  call void @duck.os$condWakeAll(ptr %cond)
  ret void
}

; Moves the oldest element to %out and gives true. With nothing to take it
; gives false at once, unless %wait, when it waits until an element comes,
; the channel closes, or the task (or process) is asked to stop. The wait
; looks again every 50 ms, since a stop request does not signal the channel.
define internal i1 @duck.channel$take(ptr %slot, i64 %size, ptr %cleanup, ptr %out, i1 %wait) {
entry:
  %c = call ptr @duck.channel$get(ptr %slot, i64 %size, ptr %cleanup)
  %countSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 7
  call void @duck.os$lock(ptr %c)
  br label %check
check:
  %count = load i64, ptr %countSlot
  %some = icmp ne i64 %count, 0
  br i1 %some, label %pop, label %empty
pop:
  %bufSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 4
  %headSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 6
  %capSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 5
  %buf = load ptr, ptr %bufSlot
  %head = load i64, ptr %headSlot
  %cap = load i64, ptr %capSlot
  %offset = mul i64 %head, %size
  %from = getelementptr i8, ptr %buf, i64 %offset
  call void @llvm.memmove.p0.p0.i64(ptr %out, ptr %from, i64 %size, i1 false)
  %after = add i64 %head, 1
  %wrapped = urem i64 %after, %cap
  store i64 %wrapped, ptr %headSlot
  %left = sub i64 %count, 1
  store i64 %left, ptr %countSlot
  call void @duck.os$unlock(ptr %c)
  ret i1 1
empty:
  %closedSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 8
  %closed = load i32, ptr %closedSlot
  %isClosed = icmp ne i32 %closed, 0
  %noWait = xor i1 %wait, true
  %give = or i1 %isClosed, %noWait
  br i1 %give, label %fail, label %stopped
stopped:
  %stopping = call i1 @duck.detached$stopping()
  br i1 %stopping, label %fail, label %sleep
sleep:
  %cond = getelementptr %duck.channel, ptr %c, i32 0, i32 1
  call void @duck.os$condWait(ptr %cond, ptr %c, i32 50)
  br label %check
fail:
  call void @duck.os$unlock(ptr %c)
  ret i1 0
}

; Close: later sends are dropped, and waiting takes give false once empty.
define internal void @duck.channel$close(ptr %slot, i64 %size, ptr %cleanup) {
  %c = call ptr @duck.channel$get(ptr %slot, i64 %size, ptr %cleanup)
  call void @duck.os$lock(ptr %c)
  %closedSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 8
  store i32 1, ptr %closedSlot
  call void @duck.os$unlock(ptr %c)
  %cond = getelementptr %duck.channel, ptr %c, i32 0, i32 1
  call void @duck.os$condWakeAll(ptr %cond)
  ret void
}

; How many elements wait in the channel; another thread may change it at once.
define internal i64 @duck.channel$count(ptr %slot) {
entry:
  %c = load atomic ptr, ptr %slot acquire, align 8
  %none = icmp eq ptr %c, null
  br i1 %none, label %zero, label %read
zero:
  ret i64 0
read:
  call void @duck.os$lock(ptr %c)
  %countSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 7
  %count = load i64, ptr %countSlot
  call void @duck.os$unlock(ptr %c)
  ret i64 %count
}

; Frees a channel and the elements still in it, when its owner goes away.
define internal void @duck.channel$free(ptr %c) {
entry:
  %none = icmp eq ptr %c, null
  br i1 %none, label %done, label %start
start:
  %sizeSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 2
  %cleanupSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 3
  %bufSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 4
  %capSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 5
  %headSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 6
  %countSlot = getelementptr %duck.channel, ptr %c, i32 0, i32 7
  %size = load i64, ptr %sizeSlot
  %cleanup = load ptr, ptr %cleanupSlot
  %buf = load ptr, ptr %bufSlot
  %cap = load i64, ptr %capSlot
  %head = load i64, ptr %headSlot
  %count = load i64, ptr %countSlot
  %plain = icmp eq ptr %cleanup, null
  br i1 %plain, label %release, label %loop
loop:
  %i = phi i64 [ 0, %start ], [ %next, %clean ]
  %more = icmp ult i64 %i, %count
  br i1 %more, label %clean, label %release
clean:
  %position = add i64 %head, %i
  %wrapped = urem i64 %position, %cap
  %offset = mul i64 %wrapped, %size
  %element = getelementptr i8, ptr %buf, i64 %offset
  call void %cleanup(ptr %element)
  %next = add i64 %i, 1
  br label %loop
release:
  call void @free(ptr %buf)
  call void @free(ptr %c)
  br label %done
done:
  ret void
}
define internal void @duck.channel$dropSlot(ptr %slot) {
  %c = load ptr, ptr %slot
  call void @duck.channel$free(ptr %c)
  store ptr null, ptr %slot
  ret void
}
)IR";
}

// The locks behind `${ }` blocks (system locks that need no setup, from the
// thread layer). A block hashes each resource's address to one of 64 stripes and
// takes them in ascending order, so two blocks can never wait on each other.
// Every block also takes one scheduler-wide lock: shared when it named its
// resources, exclusive when it could not, so the latter excludes all others.
//
// The transitive resource set of a block covers its callees, so a nested block
// finds its stripes already held and has nothing to acquire; everything is
// released when the outermost block exits. State is shared across modules.
std::string lockRuntimeIR(const std::set<std::string> &nativeSymbols, Target target) {
  return threadSystemIR(nativeSymbols, target) + R"IR(
declare i64 @llvm.cttz.i64(i64, i1)
$duck$lock.global = comdat any
$duck$lock.stripes = comdat any
$duck$lock.mode = comdat any
$duck$lock.held = comdat any
@duck$lock.global = linkonce_odr global %duck.os.rwlock zeroinitializer, comdat
@duck$lock.stripes = linkonce_odr global [64 x %duck.os.lock] zeroinitializer, comdat
; 0 outside any block, 1 holding stripes under the shared lock, 2 exclusive.
@duck$lock.mode = linkonce_odr thread_local global i32 0, comdat
@duck$lock.held = linkonce_odr thread_local global i64 0, comdat

define internal void @duck.thread$mark(i32 %state) {
  %slot = load ptr, ptr @duck$thread.self
  %tracked = icmp ne ptr %slot, null
  br i1 %tracked, label %mark, label %done
mark:
  store atomic i32 %state, ptr %slot release, align 4
  br label %done
done:
  ret void
}

define internal i64 @duck.lock$bit(ptr %address) {
entry:
  %bits = ptrtoint ptr %address to i64
  %word = lshr i64 %bits, 3
  %mixed = mul i64 %word, -7046029254386353131
  %index = lshr i64 %mixed, 58
  %bit = shl i64 1, %index
  ret i64 %bit
}

define internal void @duck.lock$acquire(i64 %mask) {
entry:
  br label %test
test:
  %left = phi i64 [ %mask, %entry ], [ %rest, %take ]
  %more = icmp ne i64 %left, 0
  br i1 %more, label %take, label %done
take:
  %index = call i64 @llvm.cttz.i64(i64 %left, i1 true)
  %stripe = getelementptr [64 x %duck.os.lock], ptr @duck$lock.stripes, i64 0, i64 %index
  call void @duck.os$lock(ptr %stripe)
  %less = sub i64 %left, 1
  %rest = and i64 %left, %less
  br label %test
done:
  ret void
}

define internal void @duck.lock$release(i64 %mask) {
entry:
  br label %test
test:
  %left = phi i64 [ %mask, %entry ], [ %rest, %drop ]
  %more = icmp ne i64 %left, 0
  br i1 %more, label %drop, label %done
drop:
  %index = call i64 @llvm.cttz.i64(i64 %left, i1 true)
  %stripe = getelementptr [64 x %duck.os.lock], ptr @duck$lock.stripes, i64 0, i64 %index
  call void @duck.os$unlock(ptr %stripe)
  %less = sub i64 %left, 1
  %rest = and i64 %left, %less
  br label %test
done:
  ret void
}

; Returns 1 for the outermost block, which is the one that releases.
define internal i32 @duck.lock$enter(i64 %mask, i1 %exclusive) {
entry:
  %mode = load i32, ptr @duck$lock.mode
  switch i32 %mode, label %within [ i32 0, label %outermost
                                    i32 2, label %covered ]
covered:
  ret i32 0
outermost:
  call void @duck.thread$mark(i32 3)
  br i1 %exclusive, label %alone, label %named
alone:
  call void @duck.os$rwExclusive(ptr @duck$lock.global)
  call void @duck.thread$mark(i32 1)
  store i32 2, ptr @duck$lock.mode
  ret i32 1
named:
  call void @duck.os$rwShared(ptr @duck$lock.global)
  store i32 1, ptr @duck$lock.mode
  call void @duck.lock$acquire(i64 %mask)
  call void @duck.thread$mark(i32 1)
  store i64 %mask, ptr @duck$lock.held
  ret i32 1
within:
  ; An enclosing block's resource set covers its callees, exclusion included.
  br i1 %exclusive, label %invariant, label %subset
invariant:
  call void @llvm.trap()
  unreachable
subset:
  %held = load i64, ptr @duck$lock.held
  %inverse = xor i64 %held, -1
  %needed = and i64 %mask, %inverse
  %none = icmp eq i64 %needed, 0
  br i1 %none, label %covered, label %grow
grow:
  call void @duck.thread$mark(i32 3)
  call void @duck.lock$acquire(i64 %needed)
  call void @duck.thread$mark(i32 1)
  %wider = or i64 %held, %needed
  store i64 %wider, ptr @duck$lock.held
  ret i32 0
}

define internal void @duck.lock$exit(i32 %outermost) {
entry:
  %last = icmp ne i32 %outermost, 0
  br i1 %last, label %leave, label %done
leave:
  %mode = load i32, ptr @duck$lock.mode
  store i32 0, ptr @duck$lock.mode
  %alone = icmp eq i32 %mode, 2
  br i1 %alone, label %whole, label %stripes
whole:
  call void @duck.os$rwUnlockExclusive(ptr @duck$lock.global)
  ret void
stripes:
  %held = load i64, ptr @duck$lock.held
  store i64 0, ptr @duck$lock.held
  call void @duck.lock$release(i64 %held)
  call void @duck.os$rwUnlockShared(ptr @duck$lock.global)
  ret void
done:
  ret void
}
)IR";
}
} // namespace duck
