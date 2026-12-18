file(MAKE_DIRECTORY "${WORK}")

function(run_program name source expected)
  file(WRITE "${WORK}/${name}.dk" "${source}")
  run_files("${name}" "${expected}" "${WORK}/${name}.dk")
endfunction()

function(trap_program name source)
  file(WRITE "${WORK}/${name}.dk" "${source}")
  execute_process(COMMAND "${COMPILER}" "${WORK}/${name}.dk" -o "${WORK}/${name}.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
  if(NOT status EQUAL 0)
    message(FATAL_ERROR "${name}: compilation failed: ${errors}")
  endif()
  file(READ "${WORK}/${name}.ll" ir)
  if(NOT ir MATCHES "call void @llvm.trap")
    message(FATAL_ERROR "${name}: missing runtime trap")
  endif()
  foreach(optimization IN ITEMS -O0 -O2)
    execute_process(COMMAND "${CLANG}" ${optimization} "${WORK}/${name}.ll" -o "${WORK}/${name}.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
    if(NOT status EQUAL 0)
      message(FATAL_ERROR "${name} ${optimization}: LLVM/link failure: ${errors}")
    endif()
    execute_process(COMMAND "${WORK}/${name}.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual ERROR_VARIABLE errors TIMEOUT 10)
    if("${status}" STREQUAL "0" OR "${status}" MATCHES "[Tt]imeout|[Nn]o such|[Pp]ermission")
      message(FATAL_ERROR "${name} ${optimization}: expected runtime trap, got ${status}: ${errors}")
    endif()
  endforeach()
endfunction()

function(run_files name expected)
  execute_process(COMMAND "${COMPILER}" ${ARGN} -o "${WORK}/${name}.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
  if(NOT status EQUAL 0)
    message(FATAL_ERROR "${name}: compilation failed: ${errors}")
  endif()
  foreach(optimization IN ITEMS -O0 -O2)
    execute_process(COMMAND "${CLANG}" ${optimization} "${WORK}/${name}.ll" -o "${WORK}/${name}.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
    if(NOT status EQUAL 0)
      message(FATAL_ERROR "${name} ${optimization}: LLVM/link failure: ${errors}")
    endif()
    execute_process(COMMAND "${WORK}/${name}.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual ERROR_VARIABLE errors TIMEOUT 10)
    string(REPLACE "\r\n" "\n" actual "${actual}")
    if(NOT status EQUAL 0 OR NOT actual STREQUAL expected)
      message(FATAL_ERROR "${name} ${optimization}: exit=${status}, expected=[${expected}], actual=[${actual}], stderr=${errors}")
    endif()
  endforeach()
endfunction()

function(reject name source diagnostic)
  file(WRITE "${WORK}/${name}.dk" "${source}")
  file(REMOVE "${WORK}/${name}.ll")
  execute_process(COMMAND "${COMPILER}" "${WORK}/${name}.dk" -o "${WORK}/${name}.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
  if(NOT status EQUAL 1 OR NOT errors MATCHES "${diagnostic}" OR NOT errors MATCHES ":[0-9]+:[0-9]+: error:" OR EXISTS "${WORK}/${name}.ll")
    message(FATAL_ERROR "${name}: expected rejection matching ${diagnostic}, got ${status}: ${errors}")
  endif()
endfunction()

file(READ "${SOURCE}/Examples/Tutorial/01_HelloWorld.dk" hello)
run_program(hello "${hello}" "Hello world\n")
run_program(print_flush [=[
Main() {
 Print(null)
 Print("first")
 Print(null)
 Print("second")
 Print(null)
}
]=] "first\nsecond\n")
file(READ "${SOURCE}/Examples/Bootstrap/01_Core.dk" core)
run_program(core "${core}" "42\n0\n1\n2\n120\n1\n100% Duck\n")
run_program(scopes [=[
Main() {
 int n = 7
 if true { int n = 3
 Print(n) }
 Print(n)
 Print(-2147483648)
 Print(2 + 3 * 4)
 Print((2 + 3) * 4)
 Print(!false)
 Print(-7 / 2)
 Print(7 % 3)
}
]=] "3\n7\n-2147483648\n14\n20\n1\n-3\n1\n")
run_program(early_return [=[
int Choose(bool yes) {
 if yes { return 10 } else { return 20 }
}
Main() { Print(Choose(false))
Print(Choose(true)) }
]=] "20\n10\n")

file(READ "${SOURCE}/Examples/Tutorial/06_ConditionsAndLoops.dk" conditions)
run_program(conditions "${conditions}" "small\n0\n1\n2\n")
file(READ "${SOURCE}/Examples/Tutorial/03_FunctionsAndReferences.dk" references)
run_program(references "${references}" "10\n6\n")
file(READ "${SOURCE}/Examples/Bootstrap/03_ReferencesAndConstants.dk" constants)
run_program(constants "${constants}" "12\n1\n10\n")
run_program(reference_aliases [=[
Change(int& first, int& second) { first = 10
second += first }
Forward(int& value) { Change(value, value) }
Copy(int value) { value = 99
Print(value) }
Count(int& value, int remaining) {
 if remaining > 0 { value++
 Count(value, remaining - 1) }
}
bool Flip(bool& flag) { flag = !flag
return flag }
Main() {
 n : 1
 Forward(n)
 Print(n)
 Copy(n)
 Print(n)
 Count(n, 3)
 Print(n)
 bool flag = false
 Print(false && Flip(flag))
 Print(flag)
 Print(true ? Flip(flag) | false)
 Print(flag)
}
]=] "20\n99\n20\n23\n0\n0\n1\n1\n")
run_program(reference_evaluation [=[
int Increment(int& value) { value++
return value }
Show(int first, int second) { Print(first)
Print(second) }
Main() {
 n : 1
 Show(Increment(n), Increment(n))
 Print(n)
 for int i = 0; i < 2; i++ { Increment(n) }
 Print(n)
}
]=] "2\n3\n3\n5\n")
run_program(constant_scopes [=[
int Value(int n) { return n + 1 }
Main() {
 #int limit = Value(4)
 #bool enabled = limit > 0
 if enabled { int limit = 2
 limit++
 Print(limit) }
 Print(limit)
 Print(Value(limit))
}
]=] "3\n5\n6\n")
file(READ "${SOURCE}/Examples/Bootstrap/02_ControlFlow.dk" control)
run_program(control "${control}" "9\nselected\n1\n")
run_program(short_circuit [=[
bool Mark(int n) { Print(n)
return true }
int Value(int n) { Print(n)
return n }
Main() {
 Print(false && Mark(100))
 Print(true || Mark(200))
 Print(true && Mark(3))
 Print(false || Mark(4))
 Print(false || true && false)
 Print((true || false) && (false || Mark(5)))
 Print(true ? Value(6) | Value(100))
 Print(false ? Value(100) | false ? Value(100) | Value(7))
 Print(true ? false ? 100 | 8 | 100)
 Print((true ? false | true) || (false ? true | Mark(9)))
}
]=] "0\n1\n3\n1\n4\n1\n0\n5\n1\n6\n6\n7\n7\n8\n9\n1\n")
run_program(nested_loops [=[
Main() {
 int sum = 0
 int i = 99
 for int i = 0; i < 3; i++ {
  for int j = 0; j < 4; j++ {
   if j == 1 { continue }
   if j == 3 { break }
   sum += i * 10 + j
  }
 }
 Print(sum)
 Print(i)
 int n = 0
 while n < 5 {
  n++
  if n < 3 { continue } else if n == 4 { break } else { Print(n) }
 }
 for ;; { break }
 for ; n < 6; { n++ }
 Print(n)
 for int skipped = 0; false; skipped++ { Print(100) }
}
]=] "66\n99\n3\n6\n")
run_program(compound [=[
Main() {
 n : 10
 n += 4
 n -= 2
 n *= 3
 n /= 4
 n %= 5
 Print(n)
 n += true ? 2 | 100
 Print(n)
 label : true ? "left" | "right"
 label = "updated"
 Print(label)
}
]=] "4\n6\nupdated\n")
run_program(loop_returns [=[
int Find() {
 for int i = 0; i < 3; i++ {
  if i == 1 { return i } else { continue }
 }
 return -1
}
Main() {
 Print(Find())
 for int i = 0; i < 3; i++ {
  if i == 0 { continue } else { break }
 }
 Print(2)
}
]=] "1\n2\n")

reject(type "Main() { int n = true }" "type mismatch")
reject(unknown "Main() { Print(missing) }" "unknown variable")
reject(case "Main() { print(1) }" "unknown function")
reject(return "int F() { if true { return 1 } }\nMain() {}" "not all paths return")
reject(duplicate "Main() { n : 1\nn : 2 }" "duplicate variable")
reject(parameter "F(int n, int n) {}\nMain() {}" "duplicate variable")
reject(arity "F(int n) {}\nMain() { F() }" "wrong argument count")
reject(condition "Main() { while 1 {} }" "type mismatch")
reject(scope "Main() { if true { n : 1 }\nPrint(n) }" "unknown variable")
reject(unreachable "Main() { return\nPrint(1) }" "unreachable")
reject(overflow "Main() { int n = 2147483648 }" "type mismatch")
reject(literal "Main() { Print(123abc) }" "invalid integer literal")
reject(string "Main() { Print(\"oops) }" "unterminated string")
reject(comment "Main() { /* oops" "unterminated comment")
reject(brace "Main() {" "expected '}'")
reject(semicolon_commands "Main() { Print(1); Print(2) }" "expected newline")
reject(semicolon_trailing "Main() { Print(1); }" "expected newline")
reject(semicolon_fields "Example { int first; int second }\nMain() {}" "member terminator")
reject(compound_without_newline "Main() { if true {} Print(1) }" "newline between statements")
run_program(instance_container [=[
Main()
{
    Example local()
    local.Increment()
    Example copy = local
    Example named = {Val : 9}
    Example* cloned = named
    Print(cloned.Val)
    Example* owner = {Val : 5}
    owner.Increment()
    Print(copy.Val)
    Print(owner.Val)
    inferred :: Example()
    Print(inferred.Val)
}
Example
{
    int Val
    Increment()
    {
        Val++
    }
}
]=] "9\n1\n6\n0\n")
reject(separator "Main() { Print(1) Print(2) }" "expected newline")
reject(entry "main() {}" "program requires Main")
reject(entry_signature "int Main() { return 0 }" "bootstrap entry point")
reject(unsupported "Main() { element n = 1 }" "syntax may not be supported")
reject(void_value "F() {}\nMain() { n : F() }" "locals currently support")
reject(break_outside "Main() { break }" "requires an enclosing loop")
reject(continue_outside "Main() { continue }" "requires an enclosing loop")
reject(loop_scope "Main() { for int i = 0; i < 1; i++ {} \nPrint(i) }" "unknown variable")
reject(loop_step_scope "Main() { for int i = 0; i < 1; n++ { n : 0 } }" "unknown variable")
reject(loop_step_declaration "Main() { for ;; int n = 0 {} }" "step cannot declare")
reject(loop_condition "Main() { for ; 1; {} }" "type mismatch")
reject(loop_separator "Main() { for int i = 0 i < 1; i++ {} }" "expected ';'")
reject(after_break "Main() { while true { break\nPrint(1) } }" "unreachable")
reject(compound_bool "Main() { b : true\nb += 1 }" "type mismatch")
reject(compound_operand "Main() { n : 1\nn += false }" "type mismatch")
reject(logical_operand "Main() { Print(true && 1) }" "type mismatch")
reject(logical_unselected "Main() { Print(false && Missing()) }" "unknown function")
reject(conditional_type "Main() { Print(true ? 1 | false) }" "type mismatch")
reject(conditional_void "Main() { true ? Print(1) | Print(2) }" "must produce values")
reject(conditional_condition "Main() { Print(1 ? 2 | 3) }" "type mismatch")
reject(conditional_separator "Main() { Print(true ? 2 : 3) }" "expected '\\|'")
reject(keyword_name "Main() { int break = 1 }" "reserved keyword")
reject(reference_literal "F(int& n) {}\nMain() { F(1) }" "must be a mutable variable")
reject(reference_expression "F(int& n) {}\nMain() { n : 1\nF(n + 1) }" "must be a mutable variable")
reject(reference_call "int Get() { return 1 }\nF(int& n) {}\nMain() { F(Get()) }" "must be a mutable variable")
reject(reference_type "F(int& n) {}\nMain() { b : true\nF(b) }" "type mismatch")
reject(reference_unknown "F(int& n) {}\nMain() { F(missing) }" "unknown variable")
reject(reference_constant "F(int& n) {}\nMain() { #int n = 1\nF(n) }" "cannot pass a constant")
reject(reference_duplicate "F(int& n, int& n) {}\nMain() {}" "duplicate variable")
reject(reference_local_duplicate "F(int& n) { int n = 1 }\nMain() {}" "duplicate variable")
reject(reference_return "int& F(int& n) { return n }\nMain() {}" "expected identifier")
reject(constant_assignment "Main() { #int n = 1\nn = 2 }" "cannot modify constant")
reject(constant_increment "Main() { #int n = 1\nn++ }" "cannot modify constant")
reject(constant_compound "Main() { #int n = 1\nn += 2 }" "cannot modify constant")
reject(constant_inference "Main() { #n : 1 }" "requires an explicit type")
reject(constant_initializer "Main() { #int n }" "requires an initializer")
# README: #int age = 5 is a constant, so a later age = 6 is rejected.
run_program(constant_readme "Main() {\n#int age = 5\nPrint(age)\n}" "5\n")
reject(constant_readme_reassign "Main() { #int age = 5\nage = 6 }" "cannot modify constant 'age'")
file(READ "${SOURCE}/Examples/Tutorial/02_ValuesAndInference.dk" values)
run_program(values "${values}" "54\n55\n8\n")
file(READ "${SOURCE}/Examples/Bootstrap/04_FloatingPoint.dk" floating)
run_program(floating "${floating}" "2.5\n5\n3\n1\n")
run_program(numeric_operations [=[
double ReturnInt() { return 3 }
double ReturnLiteral() { return -1.25 }
Main() {
 x : 1.5
 Print(x + 2)
 Print(2 * x)
 Print(x / 2)
 Print(-x)
 x += 2
 x -= 1
 x *= 2
 x /= 4
 x++
 x--
 Print(x)
 Print(1.25e+2)
 Print(125e-2)
 Print(ReturnInt())
 Print(ReturnLiteral())
 double d = 2
 d = x
 Print(d)
 Print(false ? 1 | x)
 Print(true ? d | 1)
}
]=] "3.5\n3\n0.75\n-1.5\n1.25\n125\n1.25\n3\n-1.25\n1.25\n1.25\n1.25\n")
run_program(numeric_precision [=[
double Identity(double n) { return n }
double Literal() { return 16777217.0 }
Main() {
 double precise = 16777217.0
 inferred : 16777217.0
 Print(precise == 16777217)
 Print(inferred == precise)
 Print(Identity(16777217.0) == precise)
 Print(Literal() == precise)
 double chosen = true ? 16777217.0 | 0
 Print(chosen == precise)
 double negative = -16777217.0
 Print(negative == -precise)
}
]=] "1\n0\n1\n1\n1\n1\n")
run_program(numeric_comparisons [=[
Main() {
 double zero = 0.0
 nan : zero / zero
 Print(nan == nan)
 Print(nan != nan)
 Print(nan < zero)
 Print(nan >= zero)
 Print(1.5 < 2)
 Print(2 > 1.5)
 Print(2.0 <= 2)
 Print(2 >= 2.0)
 double count = 0
 while count < 2 { count += 0.5 }
 Print(count)
}
]=] "0\n1\n0\n0\n1\n1\n1\n1\n2\n")
reject(narrow_int "Main() { int n = 1.5 }" "type mismatch")
reject(narrow_float "Main() { double d = 1.5\nfloat f = d }" "type mismatch")
reject(narrow_return "int F() { return 1.5 }\nMain() {}" "type mismatch")
reject(narrow_compound "Main() { n : 1\nn += 1.5 }" "type mismatch")
reject(float_bool "Main() { float f = true }" "type mismatch")
reject(float_condition "Main() { if 1.5 {} }" "type mismatch")
reject(float_remainder "Main() { Print(1.5 % 1.0) }" "type mismatch")
reject(float_remainder_assign "Main() { f : 1.5\nf %= 1 }" "type mismatch")
reject(float_reference "F(double& n) {}\nMain() { f : 1.0\nF(f) }" "type mismatch")
reject(float_constant "Main() { #double d = 1\nd++ }" "cannot modify constant")
reject(float_overflow "Main() { f : 1e100 }" "out-of-range floating literal")
reject(double_overflow "Main() { double d = 1e999 }" "out-of-range floating literal")
reject(float_suffix "Main() { f : 1.5abc }" "invalid or out-of-range")
reject(float_exponent "Main() { f : 1e+ }" "exponent requires digits")
file(READ "${SOURCE}/Examples/Bootstrap/05_DefiniteAssignment.dk" initialization)
run_program(initialization "${initialization}" "10\n2.5\n1\n")
run_program(initialization_branches [=[
int Choose(bool a, bool b) {
 int n
 if a {
  if b { n = 1 } else { n = 2 }
 } else { n = 3 }
 return n
}
int Guard(bool early) {
 int n
 if early { return 7 } else { n = 8 }
 return n
}
Main() {
 Print(Choose(true, false))
 Print(Choose(false, false))
 Print(Guard(true))
 Print(Guard(false))
 int n
 n = 5
 if true { int n
 n = 9
 Print(n) }
 Print(n)
}
]=] "2\n3\n7\n8\n9\n5\n")
run_program(initialization_loops [=[
Main() {
 int n
 for n = 0; n < 3; n++ { Print(n) }
 Print(n)
 int step
 for int i = 0; i < 3; i += step {
  if i == 0 { step = 1
  continue } else { step = 2 }
 }
 int count = 0
 while count < 3 {
  int local
  if count == 0 { count++
  continue } else { local = count }
  Print(local)
  count++
 }
 int j
 j = 0
 while j < 3 {
  int local
  if j == 2 { break } else { local = j + 10 }
  Print(local)
  j++
 }
}
]=] "0\n1\n2\n3\n1\n2\n10\n11\n")
run_program(initialization_types [=[
Increment(int& n) { n++ }
Main() {
 int n
 n = 4
 Increment(n)
 float f
 f = n
 double d
 d = f
 bool b
 b = d == 5
 Print(f)
 Print(d)
 Print(b)
 int unused
}
]=] "5\n5\n1\n")
reject(uninitialized_read "Main() { int n\nPrint(n) }" "read before assignment")
reject(uninitialized_self "Main() { int n\nn = n + 1 }" "read before assignment")
reject(uninitialized_increment "Main() { int n\nn++ }" "read before assignment")
reject(uninitialized_compound "Main() { int n\nn += 1 }" "read before assignment")
reject(uninitialized_reference "Set(int& n) { n = 1 }\nMain() { int n\nSet(n) }" "read before assignment")
reject(uninitialized_branch "Main() { int n\nif true { n = 1 }\nPrint(n) }" "read before assignment")
reject(uninitialized_else "Main() { int n\nif true { n = 1 } else { Print(n) } }" "read before assignment")
reject(uninitialized_shadow "Main() { int n\nif true { int n = 1 } else { int n = 2 }\nPrint(n) }" "read before assignment")
reject(uninitialized_loop "Main() { int n\nwhile false { n = 1 }\nPrint(n) }" "read before assignment")
reject(uninitialized_break "Main() { int n\nwhile true { n = 1\nbreak }\nPrint(n) }" "read before assignment")
reject(uninitialized_step "Main() { int step\nfor int i = 0; i < 3; i += step { if i == 0 { continue }\nstep = 1 } }" "read before assignment")
reject(uninitialized_after_step "Main() { int n\nfor int i = 0; i < 0; n = 1 { break }\nPrint(n) }" "read before assignment")
reject(uninitialized_next_iteration "Main() { int n\nfor int i = 0; i < 2; i++ { Print(n)\nn = 1 } }" "read before assignment")
reject(uninitialized_short_circuit "Main() { bool b\nPrint(false && b) }" "read before assignment")
reject(uninitialized_ternary "Main() { int n\nPrint(true ? 1 | n) }" "read before assignment")
reject(uninitialized_bool "Main() { bool b\nif b {} }" "read before assignment")
reject(uninitialized_duplicate "Main() { int n\nint n }" "duplicate variable")
file(READ "${SOURCE}/Examples/Bootstrap/06_LoopBodies.dk" loop_bodies)
run_program(loop_bodies "${loop_bodies}" "2\n3\n9\n4\n")
run_program(single_statements [=[
int Choose(bool first, bool second) {
 if first
  if second
   return 1
  else
   return 2
 else
  return 3
}
Main() {
 Print(Choose(true, true))
 Print(Choose(true, false))
 Print(Choose(false, true))
 if false Print(100)
 else Print(4)
 int count = 0
 for int i = 0; i < 3; i++
  count += i
 Print(count)
 do count++
 while count < 5
 Print(count)
 if false
  Print(100)
 Print(6)
}
]=] "1\n2\n3\n4\n3\n5\n6\n")
run_program(do_assignment [=[
int Choose(bool stop) {
 int n
 do {
  if stop { n = 7
  break }
  n = 8
 } while false
 return n
}
int Early(bool first) {
 do { if first return 9
 else return 10 } while false
}
Main() {
 int n
 do n = 1
 while false
 Print(n)
 int result
 bool again = true
 do {
  result = 5
  again = false
  continue
 } while again
 Print(result)
 Print(Choose(true))
 Print(Choose(false))
 Print(Early(true))
 Print(Early(false))
}
]=] "1\n5\n7\n8\n9\n10\n")
run_program(nested_do [=[
bool Check(int& calls) { calls++
return calls < 3 }
Main() {
 int calls = 0
 int bodies = 0
 do {
  bodies++
  do { break } while true
  continue
 } while Check(calls)
 Print(bodies)
 Print(calls)
 do { break } while Check(calls)
 Print(calls)
 int n
 { n = 12 }
 Print(n)
 { int n = 20
 Print(n) }
 Print(n)
}
]=] "3\n3\n3\n12\n20\n12\n")
reject(do_condition "Main() { do {} while 1 }" "type mismatch")
reject(do_condition_unassigned "Main() { bool again\ndo { continue } while again }" "read before assignment")
reject(do_break_unassigned "Main() { int n\ndo { if true break\nn = 1 } while false\nPrint(n) }" "read before assignment")
reject(do_body_scope "Main() { do { int n = 1 } while n > 0 }" "unknown variable")
reject(do_unreachable "Main() { do { return } while false\nPrint(1) }" "unreachable statement")
reject(single_body_scope "Main() { if true int n = 1\nPrint(n) }" "unknown variable")
reject(block_scope "Main() { { int n = 1 }\nPrint(n) }" "unknown variable")
reject(block_unreachable "Main() { { return }\nPrint(1) }" "unreachable statement")
reject(empty_body "Main() { if true; }" "expected identifier")
reject(do_keyword "Main() { int do = 1 }" "reserved keyword")
run_files(multiple_files "42\n1\n"
  "${SOURCE}/Examples/Bootstrap/MultiFile/Main.dk"
  "${SOURCE}/Examples/Bootstrap/MultiFile/Even.dk"
  "${SOURCE}/Examples/Bootstrap/MultiFile/Odd.dk")
run_files(multiple_files_reversed "42\n1\n"
  "${SOURCE}/Examples/Bootstrap/MultiFile/Odd.dk"
  "${SOURCE}/Examples/Bootstrap/MultiFile/Even.dk"
  "${SOURCE}/Examples/Bootstrap/MultiFile/Main.dk")
file(WRITE "${WORK}/helper with spaces.dk" "int Helper() { return 12 }")
file(WRITE "${WORK}/caller with spaces.dk" "Main() { Print(Helper()) }")
run_files(paths_with_spaces "12\n" "${WORK}/caller with spaces.dk" "${WORK}/helper with spaces.dk")

function(reject_file name source diagnostic)
  file(WRITE "${WORK}/${name}.dk" "${source}")
  file(REMOVE "${WORK}/${name}.ll")
  execute_process(COMMAND "${COMPILER}" "${WORK}/caller with spaces.dk" "${WORK}/${name}.dk" -o "${WORK}/${name}.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
  string(FIND "${errors}" "${WORK}/${name}.dk:" location)
  if(NOT status EQUAL 1 OR location LESS 0 OR NOT errors MATCHES "${diagnostic}" OR EXISTS "${WORK}/${name}.ll")
    message(FATAL_ERROR "${name}: expected file-specific ${diagnostic}, got ${status}: ${errors}")
  endif()
endfunction()
reject_file(file_lexical "/* unclosed" "unterminated comment")
reject_file(file_parse "int Helper() {" "expected '}'")
reject_file(file_semantic "int Helper() { return true }" "type mismatch")
reject_file(file_duplicate "Main() {}" "duplicate or reserved function")

# Container declarations merge across files in input order.
file(WRITE "${WORK}/merge_first.dk" [=[
Animal
{
    int Legs = 4
}
Cat : Animal
{
    string Name = "Tom"
    int Lives = 9
}
#{
    int Count
}
]=])
file(WRITE "${WORK}/merge_second.dk" [=[
Cat : Animal
{
    int Whiskers = 12
    int Total() { return Legs + Lives + Whiskers + Count }
}
Cat
#{
    Cat Make()
    {
        Count++
        Cat c()
        return c
    }
}
Main()
{
    Cat c = Cat.Make()
    Print(c.Total())
    Print(c.Name)
    Cat d = {Whiskers: 1, Name: "Kit"}
    Print(d.Whiskers + d.Lives)
}
]=])
run_files(merge_containers "26\nTom\n10\n" "${WORK}/merge_first.dk" "${WORK}/merge_second.dk")
run_files(merge_containers_reversed "26\nTom\n10\n" "${WORK}/merge_second.dk" "${WORK}/merge_first.dk")
file(READ "${WORK}/merge_containers.ll" merged_ir)
file(READ "${WORK}/merge_containers_reversed.ll" reversed_ir)
if(NOT merged_ir MATCHES "%struct.Cat = type { %struct.Animal, ptr, i32, i32 }" OR
   NOT reversed_ir MATCHES "%struct.Cat = type { %struct.Animal, i32, ptr, i32 }")
  message(FATAL_ERROR "merged container layout must follow input order")
endif()
# The second file's declaration is the one diagnosed, pointing back at the first.
function(reject_merge name first second diagnostic)
  file(WRITE "${WORK}/${name}_a.dk" "${first}")
  file(WRITE "${WORK}/${name}_b.dk" "${second}")
  execute_process(COMMAND "${COMPILER}" "${WORK}/${name}_a.dk" "${WORK}/${name}_b.dk" -o "${WORK}/${name}.ll"
                  RESULT_VARIABLE status ERROR_VARIABLE errors)
  string(FIND "${errors}" "${WORK}/${name}_b.dk:" location)
  string(FIND "${errors}" " at ${WORK}/${name}_a.dk:" earlier)
  if(NOT status EQUAL 1 OR location LESS 0 OR earlier LESS 0 OR NOT errors MATCHES "${diagnostic}")
    message(FATAL_ERROR "${name}: expected ${diagnostic} in the second file, got ${status}: ${errors}")
  endif()
endfunction()
reject_merge(merge_missing_parents "Animal { int L }\nCat : Animal { int a }\n" "Cat { int b }\nMain() {}\n" "is declared with parents 'Animal'")
reject_merge(merge_extra_parents "Animal { int L }\nCat { int a }\n" "Cat : Animal { int b }\nMain() {}\n" "is declared with no parents")
reject_merge(merge_parent_order "A { int a }\nB { int b }\nCat : A, B { int x }\n" "Cat : B, A { int y }\nMain() {}\n" "parents 'A, B'")
reject_merge(merge_duplicate_field "Cat { int a }\n" "Cat { int a }\nMain() {}\n" "'a' is already declared in container 'Cat'")
reject_merge(merge_duplicate_method "Cat { F() {} }\n" "Cat { F() {} }\nMain() {}\n" "'F' is already declared in container 'Cat'")
reject_merge(merge_field_after_method "Cat { F() {} }\n" "Cat { int F }\nMain() {}\n" "'F' is already declared in container 'Cat'")
reject_merge(merge_method_after_field "Cat { int F }\n" "Cat { F() {} }\nMain() {}\n" "'F' is already declared in container 'Cat'")
execute_process(COMMAND "${COMPILER}" "${WORK}/caller with spaces.dk" "${WORK}/nonexistent_input.dk" -o "${WORK}/missing.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 1 OR NOT errors MATCHES "nonexistent_input.dk: cannot open input file")
  message(FATAL_ERROR "Missing input diagnostic: ${errors}")
endif()
file(WRITE "${WORK}/protected_input.dk" "Main() {}")
execute_process(COMMAND "${COMPILER}" "${WORK}/protected_input.dk" -o "${WORK}/protected_input.dk" RESULT_VARIABLE status ERROR_VARIABLE errors)
file(READ "${WORK}/protected_input.dk" preserved)
if(NOT status EQUAL 1 OR NOT preserved STREQUAL "Main() {}")
  message(FATAL_ERROR "Input file was not protected from output overwrite")
endif()
file(READ "${SOURCE}/Examples/Bootstrap/07_StaticContainers.dk" static_containers)
run_program(static_containers "${static_containers}" "14\n28\n1\n")
run_program(container_lookup [=[
int Value() { return 1 }
int GlobalOnly() { return 9 }
Outer #{
 int Value() { return 2 }
 int Child() { return Inner.Value() }
 Inner #{
  int Value() { return 3 }
  int Local() { return Value() }
  int Parent() { return Outer.Value() }
  int Fallback() { return GlobalOnly() }
 }
}
Other #{ int Value() { return 4 } }
Main() {
 Print(Value())
 Print(Outer.Value())
 Print(Outer.Child())
 Print(Outer.Inner.Local())
 Print(Outer.Inner.Parent())
 Print(Outer.Inner.Fallback())
 Print(Other.Value())
}
]=] "1\n2\n3\n3\n2\n9\n4\n")
run_program(container_recursion [=[
Numbers #{
 bool Even(int n) { if n == 0 return true
 return Odd(n - 1) }
 Advance(int& n) { n++ }
}
Numbers #{
 bool Odd(int n) { if n == 0 return false
 return Even(n - 1) }
 double Scale(double n) { return n * 2 }
}
Main() {
 n : 5
 Numbers.Advance(n)
 Print(Numbers.Even(n))
 Print(Numbers.Scale(1.25))
}
]=] "1\n2.5\n")
reject(container_duplicate "Calc #{ F() {} }\nCalc #{ F() {} }\nMain() {}" "duplicate or reserved function")
reject(container_missing "Calc #{ F() {} }\nMain() { Calc.Missing() }" "unknown function")
reject(container_no_global_entry "Calc #{ Main() {} }" "program requires Main")
reject(container_private_lookup "Calc #{ F() {} }\nMain() { F() }" "unknown function")
reject(container_instance "Calc { int n = true }\nMain() {}" "type mismatch")
reject(container_field "Calc #{ #F() {} }\nMain() {}" "constant static field requires an explicit type")
run_program(static_fields [=[
Point
{
    int X
    int Y
    Move(int d) { X += d }
}
Size : int #@{ Small, Large }
Game #{
    int Score = 10
    #int Max = 100
    long Big = int.Max
    double Speed = 2
    float Gravity = -9.5
    bool Running = true
    Size Mode = Size.Large
    Point Origin
    int Zero
    -int Secret = 7
    void* Handle = null
    Add(int n) { Score += n }
    int Reveal() { return Secret }
    Level #{
        int Number = 3
        int Twice() { return Number * 2 + Score }
    }
}
Main()
{
    Game.Add(5)
    Print(Game.Score)
    Print(Game.Max)
    Print(Game.Big)
    Print(Game.Speed)
    Print(Game.Gravity)
    Print(Game.Running)
    Print(Game.Mode)
    Game.Origin.Move(4)
    Game.Origin.Y = 2
    Print(Game.Origin.X + Game.Origin.Y + Game.Zero)
    Print(Game.Reveal())
    Game.Level.Number++
    Print(Game.Level.Twice())
    Print(Game.Handle == null)
    int Score = 1
    Print(Score)
}
]=] "15\n100\n2147483647\n2\n-9.5\n1\nLarge\n6\n7\n23\n1\n1\n")
reject(static_constant_write "Game #{ #int Max = 1 }\nMain() { Game.Max = 2 }" "cannot modify constant")
reject(static_constant_missing "Game #{ #int Max }\nMain() {}" "requires an initializer")
reject(static_protected "Game #{ -int Secret }\nMain() { Print(Game.Secret) }" "'Secret' is a protected member of 'Game'")
reject(static_reads_later "Game #{ int B = A + 1\nint A = 1 }\nMain() {}" "static field 'Game.A' is initialized after 'Game.B'; static fields initialize in declaration order")
reject(static_reads_itself "Game #{ int A = A + 1 }\nMain() {}" "static field 'Game.A' cannot read itself")
reject(static_out_of_range "Game #{ byte A = 300 }\nMain() {}" "out of range")
reject(static_managed "Game #{ cstring Title }\nMain() {}" "static fields of type cstring are not supported yet")
run_program(static_arrays [=[
Cell
{
    int A
    float B
}
Board #{
 int [4] Cells
 int [] Items
 float [3] Weights = {1.0, 2.0, 3.0}
 int [2][3] Grid
 Cell [2] Pair
 Cell [] Many
 #int [3] Primes = {2, 3, 5}
 Fill()
 {
  Cells[3] = 9
  Items += 7
 }
}
Main()
{
 Board.Cells[1] = 5
 Board.Fill()
 Print(Board.Cells[1] + Board.Cells[3])
 Board.Items += 3
 Print(Board.Items.Len)
 Print(Board.Weights[2])
 Board.Grid[1][2] = 6
 Print(Board.Grid[1][2])
 Board.Pair[1].B = 2.5
 Print(Board.Pair[1].B)
 Cell c
 c.A = 4
 Board.Many += c
 Print(Board.Many[0].A)
 for x : Board.Items
  x *= 2
 Print(Board.Items[0])
 Print(Board.Primes[2])
 Board.Items -= [0]
 Print(Board.Items.Len)
}
]=] "14\n2\n3\n6\n2.5\n4\n14\n5\n1\n")
reject(static_array_constant "Game #{ #int [2] Max = {1, 2} }\nMain() { Game.Max[0] = 3 }" "cannot modify constant 'Game.Max'")
run_program(static_array_text "Game #{ string [] Names }\nMain() {\n Game.Names += \"a\"\n Print(Game.Names.Len)\n}" "1\n")
reject(static_array_fixed_text "Game #{ string [2] Names }\nMain() {}" "static field 'Game.Names' cannot hold string \\[2\\] yet")
reject(static_array_nested "Game #{ int [][] Rows }\nMain() {}" "static field 'Game.Rows' cannot hold int \\[\\]\\[\\] yet")
reject(static_array_copy "Game #{ int [] Items }\nMain() { copy : Game.Items }" "dynamic arrays are move-only")
run_program(field_defaults [=[
Named
{
    string Title = "Duck"
    name Tag = "tag"
    int Count = 3
    big Total
    string Note
    Rename(string s) { Title = s }
}
Pair
{
    Named Left
    Named Right
    double Weight = 1.5
}
Hero : Named
{
    string Motto = "quack"
}
Registry #{
    string Banner = "Welcome"
    name Code
    Named Last
}
Named Make(string s)
{
    Named n()
    n.Title = s + "!"
    return n
}
string Describe(Named n)
{
    return n.Title + "/" + (string)n.Tag
}
Main()
{
    Named a()
    Print(a.Title)
    Print(a.Count)
    Named b = a
    b.Rename("Goose" + "!")
    Print(a.Title)
    a = b
    b.Title = "Swan"
    Print(a.Title)
    Print(Describe(a))
    Named c = Make("Made")
    Print(c.Title)
    Make("Gone").Rename("x")
    Named d = {Count: 9}
    Print(d.Title)
    Print(d.Count)
    Print(Length(d.Note))
    Print(d.Total + 1)
    Pair p()
    p.Left.Title = "L" + "eft"
    p.Right = p.Left
    Print(p.Right.Title)
    Print(p.Weight)
    Hero h()
    Print(h.Title + " " + h.Motto)
    Registry.Banner = Registry.Banner + "!"
    Registry.Last = c
    Print(Registry.Banner + " " + Registry.Last.Title)
    Print(Length(Registry.Code))
    for i : 0; i < 1000; i++ {
        Named t = Make("loop")
        Pair q()
        q.Left = t
        q.Right = q.Left
        t = q.Right
    }
}
]=] "Duck\n3\nDuck\nGoose!\nGoose!/tag\nMade!\nDuck\n9\n0\n1\nLeft\n1.5\nDuck quack\nWelcome! Made!\n0\n")
reject(field_default_type "A { int n = \"x\" }\nMain() {}" "type mismatch")
reject(field_default_reads_field "A { int m = 1\nint n = m }\nMain() {}" "initializers cannot read fields; 'm' is a field of 'A'")
reject(field_default_calls_method "A { int n = Read()\nint Read() { return 1 } }\nMain() {}" "'Read' is an instance method")
reject(static_runtime_constant_write "G #{ #int A = 1 + 1 }\nMain() { G.A = 2 }" "cannot modify constant")
run_program(runtime_initializers [=[
Point
{
    int X = Seed()
    int Y = 2
    big Mass = 12345678901234567890
}
Named : Point
{
    string Title = Label("duck")
    Point Origin = {X: 100}
    int Count = Counter.Next()
}
Counter #{
    int Value = 10
    int Next()
    {
        Value++
        return Value
    }
}
Config #{
    int Base = 40
    int Answer = Base + 2
    #int Limit = Base * 10
    string Banner = "v" + Label("1")
    big Huge = 99999999999999999999
    Point Home = {X: Answer, Y: 7}
    Named Default
}
int Seed()
{
    Print("seed")
    return 5
}
string Label(string s) { return "<" + s + ">" }
Main()
{
    Print("main")
    Print(Config.Answer)
    Print(Config.Limit)
    Print(Config.Banner)
    Print(Config.Huge + 1)
    Print(Config.Home.X + Config.Home.Y)
    Print(Config.Default.Title)
    Print(Config.Default.Count)
    Named n()
    Print(n.X + n.Y)
    Print(n.Title)
    Print(n.Origin.X + n.Origin.Y)
    Print(n.Count)
    Print(n.Mass)
    Named m = {Title: "given", X: 1}
    Print(m.Title)
    Print(m.X)
    Print(m.Count)
    for i : 0; i < 1000; i++ {
        Named t = m
        t.Title = t.Title + "!"
    }
}
]=] "seed\nmain\n42\n400\nv<1>\n100000000000000000000\n49\n<duck>\n11\nseed\n7\n<duck>\n102\n12\n12345678901234567890\ngiven\n1\n13\n")
run_program(managed_heap_containers [=[
Tag
{
    name Label = "t"
}
Named
{
    string Title = "Duck"
    big Mass = 12345678901234567890
    Tag Inner
    Rename(string s) { Title = s }
}
Named* Make(string s)
{
    Named* p()
    p.Title = s + "!"
    return ::p
}
Main()
{
    for i : 0; i < 1000; i++ {
        Named* a()
        a.Rename("a" + "b")
        a.Inner.Label = (name)("x" + "y")
        a.Mass = a.Mass + 1
        Named local()
        local.Title = "l" + "m"
        Named* b = local
        c :: Make("made")
        alias : c
        d :: c
        e : d
        d = null
        Named* f()
        f = null
    }
    p :: Make("final")
    Print(p.Title)
    Print(p.Inner.Label)
    Print(p.Mass + 1)
    alias : p
    p = null
    Print(alias == null)
}
]=] "final!\nt\n12345678901234567891\n1\n")
file(READ "${WORK}/managed_heap_containers.ll" heap_ir)
if(NOT heap_ir MATCHES "call void @duck.heap\\$drop\\(ptr [^,]+, i1 true, ptr @duck\\$cleanup.Named\\)")
  message(FATAL_ERROR "managed heap owners must drop with the container's cleanup")
endif()
reject(managed_pointer_cast "A { string s }\nMain() { void* v = null\nA* p = (A*)v }" "cannot cast to A\\*: its field 's' holds reference-counted string")
reject(tracked_pointer_cast "Lib { int [] Xs }\nHolder { int [] Ys\n Lib* Models }\nMain() { void* v = null\nHolder* p = (Holder*)v }" "cannot cast to Holder\\*: its field 'Models' is a tracked Lib\\*")
reject(owner_pointer_cast "Lib { int N }\nH { Lib* L() }\nMain() { void* v = null\nH* p = (H*)v }" "its field 'L' owns a heap object")
reject(nested_pointer_cast "In { func int() F }\nOut { In Inner }\nMain() { void* v = null\nOut* p = (Out*)v }" "its field 'Inner.F' holds a func")
reject(managed_inherited_cast "A { name s }\nB : A { int x }\nMain() { void* v = null\nB* p = (B*)v }" "cannot cast to B\\*: its field 'A.s' holds reference-counted name")
reject(managed_native_reference "A { string s }\nextern \"C\" F(A& a)\nMain() {}" "native parameters cannot reference a container with string, name, or big fields")
reject(managed_native_nested "A { string s }\nB { A a }\nextern \"C\" F(B& b)\nMain() {}" "native parameters cannot reference")
reject(static_duplicate "Game #{ int A\nint A }\nMain() {}" "duplicate static field or member 'Game.A'")
reject(static_function_clash "Game #{ int A\nA() {} }\nMain() {}" "duplicate static field or member 'Game.A'")
reject(static_void "Game #{ void A }\nMain() {}" "static field cannot have void type")
reject(static_file_scope "int Count = 1\nMain() {}" "file-scope statement never runs")
reject(container_separated_chain "Calc #{}\n\n#{}\nMain() {}" "chained container bodies must be adjacent")
reject(container_separated_instance "Calc #{}\n\n{ int x }\nMain() {}" "chained container bodies must be adjacent")
file(READ "${SOURCE}/Examples/Tutorial/04_ContainersAndStaticBlocks.dk" containers_tutorial)
run_program(containers_tutorial "${containers_tutorial}" "7\n14\n")
run_program(container_chain [=[
Animal
{
    Walk() { Print("walk") }
}
Example : Animal
#{
    int Created
    Foo() { Print("static foo") }
    Example Make()
    {
        Created++
        Foo()
        Example e()
        return e
    }
}
{
    int Value = 7
    Foo()
    {
        Print("instance foo")
        Walk()
    }
    int Read() { return Value + Created }
}
#{
    int Twice(int n) { return n * 2 }
}
#{}
{
    Bump() { Value++ }
}
Main()
{
    Example.Foo()
    Example e = Example.Make()
    e.Foo()
    e.Bump()
    Print(e.Read())
    Print(Example.Twice(e.Value))
}
]=] "static foo\nstatic foo\ninstance foo\nwalk\n9\n16\n")
reject(chain_static_calls_instance "A\n#{\n int S() { return Read() }\n}\n{\n int Read() { return 1 }\n}\nMain() {}" "'Read' is an instance method; call it on a 'A' object")
reject(chain_type_calls_instance "A { int Read() { return 1 } }\nMain() { Print(A.Read()) }" "'A.Read' is an instance method")
reject(chain_instance_calls_static "A\n#{\n int S() { return 1 }\n}\n{\n int x\n}\nMain() { A a()\nPrint(a.S()) }" "unknown instance method")
reject(chain_duplicate_instance_member "A { int x }\n{ int x }\nMain() {}" "duplicate container member")
reject(chain_duplicate_static_member "A #{ F() {} }\n#{ F() {} }\nMain() {}" "duplicate or reserved function")
reject(chain_parents_without_instance "A : B #{}\nB { int x }\nMain() {}" "a parent list requires an instance body")
# Instance containers nested in static bodies are named by their enclosing
# path. Type paths resolve from the innermost container outward, then at file
# scope, in declarations, casts, parent lists, and construction.
run_program(nested_instance_types [=[
Space { int Value = 1 }
Name
#{
    Space
    #{
        int Count = 2
        Space Make()
        {
            Space s = {Value: Count}
            return s
        }
    }
    {
        int Value = 5
        int Twice() { return Value * 2 }
        Space Copy()
        {
            Space c = {Value: Value + 1}
            return c
        }
    }
    -int Secret = 7
    A
    #{
        B
        #{
            C
            {
                int V = 4
                int Peek() { return Secret }
            }
        }
        int FromA()
        {
            B.C c()
            return c.V
        }
    }
    Base { int X = 10 }
    Derived : Base { int Y = 1 }
    Space Build()
    {
        Space t = Space()
        return t
    }
}
Outer
{
    int X = 1
}
#{
    Inner : Outer { int Y = 2 }
}
Main()
{
    Space top()
    Print(top.Value)
    Name.Space sp()
    Print(sp.Twice())
    Name.Space made = Name.Space.Make()
    Print(made.Value)
    Name.Space copy = sp.Copy()
    Print(copy.Value)
    Name.Space built = Name.Build()
    Print(built.Value)
    Name.Space* p = (Name.Space*)null
    Print(p == null)
    Name.Space* h()
    Print(h.Value)
    Name.A.B.C c()
    Print(c.V + Name.A.FromA())
    Print(c.Peek())
    Name.Derived d()
    Print(d.X + d.Y)
    Outer.Inner i()
    Print(i.X + i.Y)
}
]=] "1\n10\n2\n6\n5\n1\n5\n8\n7\n11\n3\n")
file(WRITE "${WORK}/nested_first.dk" "Name #{ Space { int a = 1 } }\n")
file(WRITE "${WORK}/nested_second.dk" "Name #{ Space { int b = 2 } }\nMain() { Name.Space s()\nPrint(s.a + s.b) }\n")
run_files(nested_merge "3\n" "${WORK}/nested_first.dk" "${WORK}/nested_second.dk")
# An importing module uses a nested managed type by its qualified name,
# including the heap cleanup generated for it.
file(WRITE "${WORK}/nested_library.dk" "Lib\n#{\n    Item\n    {\n        string Label = \"lib\"\n        int N = 3\n        int Twice() { return N * 2 }\n    }\n    Item Make()\n    {\n        Item i = {N: 4}\n        return i\n    }\n}\n")
file(WRITE "${WORK}/nested_client.dk" "Main()\n{\n    Lib.Item i = Lib.Make()\n    Print(i.Twice())\n    Lib.Item* h()\n    Print(h.Label)\n}\n")
execute_process(COMMAND "${COMPILER}" --library "${WORK}/nested_library.dk" -o "${WORK}/nested_library.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "nested_library: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/nested_library.dk" "${WORK}/nested_client.dk" -o "${WORK}/nested_client.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "nested_client: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${CLANG}" "${WORK}/nested_library.ll" "${WORK}/nested_client.ll" -o "${WORK}/nested_client.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
execute_process(COMMAND "${WORK}/nested_client.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual)
string(REPLACE "\r\n" "\n" actual "${actual}")
if(NOT status EQUAL 0 OR NOT actual STREQUAL "8\nlib\n")
  message(FATAL_ERROR "nested_client: exit=${status}, actual=[${actual}]")
endif()
reject(nested_type_unqualified "Name #{ Space { int x } }\nMain() { Space s() }" "unknown type 'Space'; did you mean 'Name.Space'")
reject(nested_type_function_clash "Name #{ Space() {}\n Space { int x } }\nMain() {}" "'Name.Space' is already declared as a container")
reject(nested_type_static_clash "Name #{ int Space\n Space { int x } }\nMain() {}" "duplicate static field or member 'Name.Space'")
reject(nested_type_protected "Name #{ Space { -int x } }\nMain() { Name.Space s()\nPrint(s.x) }" "'x' is a protected member of 'Name.Space'")
# `using` imports a container's members into the file or static body that
# declares it. Each scope searches its own members, then its directives, before
# the enclosing scope, so an inner directive wins over an outer one.
file(WRITE "${WORK}/using_library.dk" [=[
Name
#{
    Space
    #{
        int Foo() { return 1 }
        int Count = 5
    }
    {
        int Foo2() { return 2 }
    }
}
Other
#{
    int Helper() { return 30 }
    Space { int V = 7 }
}
X #{ int Helper() { return 1 } }
]=])
file(WRITE "${WORK}/using_main.dk" [=[
using Name

Holder
#{
    using Other
    int Total = Helper() + Space.Count
    int Pick()
    {
        Space s()
        return s.V
    }
}
Defaults
{
    int Seed = Space.Foo() + 40
}
Main()
{
    Print(Space.Foo())
    Space sp()
    Print(sp.Foo2())
    Print(Space.Count)
    Space d = Space()
    Print(d.Foo2())
    Print(Holder.Total)
    Print(Holder.Pick())
    Defaults f()
    Print(f.Seed)
}
]=])
run_files(using_directives "1\n2\n5\n2\n35\n7\n41\n" "${WORK}/using_library.dk" "${WORK}/using_main.dk")
file(WRITE "${WORK}/using_own.dk" "using X\nusing Other\nint Helper() { return 9 }\nMain()\n{\n    Print(Helper())\n    int Space = 4\n    Print(Space)\n}\n")
run_files(using_own_and_local_win "9\n4\n" "${WORK}/using_library.dk" "${WORK}/using_own.dk")
function(reject_using name source diagnostic)
  file(WRITE "${WORK}/${name}.dk" "${source}")
  execute_process(COMMAND "${COMPILER}" "${WORK}/using_library.dk" "${WORK}/${name}.dk" -o "${WORK}/${name}.ll"
                  RESULT_VARIABLE status ERROR_VARIABLE errors)
  if(NOT status EQUAL 1 OR NOT errors MATCHES "${diagnostic}")
    message(FATAL_ERROR "${name}: expected ${diagnostic}, got ${status}: ${errors}")
  endif()
endfunction()
reject_using(using_ambiguous_type "using Name\nusing Other\nMain() { Space s() }" "'Space' is ambiguous between 'Name.Space' \\(using Name\\) and 'Other.Space' \\(using Other\\)")
reject_using(using_ambiguous_function "using X\nusing Other\nMain() { Print(Helper()) }" "'Helper' is ambiguous between 'X.Helper' \\(using X\\) and 'Other.Helper' \\(using Other\\)")
reject_using(using_unknown "using Nope\nMain() {}" "unknown container 'Nope' in using directive")
reject_using(using_duplicate "using Name\nusing Name\nMain() {}" "duplicate using directive for 'Name'")
reject_using(using_after_declaration "Main() {}\nusing Name\n" "using directives must come before the other declarations")
reject_using(using_lexical_scope "Holder #{ using Name }\nMain() { Print(Space.Foo()) }" "unknown function 'Space.Foo'")
# Constructors are chosen by argument types; destructors run exactly once per
# constructed object: at scope exit in reverse declaration order, when an
# assignment replaces the value, for temporaries, and when an owner drops a
# heap payload. Construction runs parents, then fields, then the body;
# destruction runs the body, then fields in reverse, then parents.
run_program(constructors_destructors [=[
Probe
{
    int Id
    Probe() { Print(0) }
    Probe(int id)
    {
        Id = id
        Print(Id)
    }
    Probe(int a, int b)
    {
        Id = a * 10 + b
        Print(Id)
    }
    ~Probe() { Print(-Id) }
}
Base
{
    Base() { Print("base") }
    ~Base() { Print("~base") }
}
Holder : Base
{
    Probe Inner
    Probe Second = Probe(7)
    string Label = "h"
    Holder() { Print("holder") }
    ~Holder() { Print("~holder") }
}
N
{
    N(long a) { Print("long") }
    N(int a) { Print("int") }
}
Probe Make(int id)
{
    Probe p(id)
    return p
}
Probe Pick(bool early)
{
    Probe t(1)
    if early { return t }
    Probe u(2)
    return u
}
Peek(Probe& p) { Print(p.Id + 100) }
Main()
{
    Probe a(1)
    Probe b = Probe(2, 3)
    Peek(a)
    {
        Probe c
    }
    Probe m = Make(4)
    m = Make(5)
    Make(6)
    Print("holder")
    {
        Holder h()
    }
    Print("heap")
    {
        Probe* p(8)
        Probe* alias = p
    }
    Print("moves")
    Probe early = Pick(true)
    Probe late = Pick(false)
    Print("loop")
    for int i = 0; i < 3; i++
    {
        Probe step(10 + i)
        if i == 1 { break }
    }
    N n(3)
    Print("end")
}
]=] "1\n23\n101\n0\n0\n4\n5\n-4\n6\n-6\nholder\nbase\n0\n7\nholder\n~holder\n-7\n0\n~base\nheap\n8\n-8\nmoves\n1\n1\n2\n-1\nloop\n10\n-10\n11\n-11\nint\nend\n-2\n-1\n-5\n-23\n-1\n")
file(WRITE "${WORK}/ctor_library.dk" "Kit\n{\n    int V\n    Kit(int v)\n    {\n        V = v\n        Print(V)\n    }\n    ~Kit() { Print(-V) }\n}\n")
file(WRITE "${WORK}/ctor_client.dk" "Main()\n{\n    Kit k(4)\n    Kit* h(6)\n}\n")
execute_process(COMMAND "${COMPILER}" --library "${WORK}/ctor_library.dk" -o "${WORK}/ctor_library.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "ctor_library: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/ctor_library.dk" "${WORK}/ctor_client.dk" -o "${WORK}/ctor_client.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "ctor_client: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${CLANG}" "${WORK}/ctor_library.ll" "${WORK}/ctor_client.ll" -o "${WORK}/ctor_client.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
execute_process(COMMAND "${WORK}/ctor_client.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual)
string(REPLACE "\r\n" "\n" actual "${actual}")
if(NOT status EQUAL 0 OR NOT actual STREQUAL "4\n6\n-6\n-4\n")
  message(FATAL_ERROR "ctor_client: exit=${status}, actual=[${actual}]")
endif()
set(probe "Probe\n{\n    int Id\n    Probe() {}\n    Probe(int id) { Id = id }\n    ~Probe() { Print(Id) }\n}\n")
reject(ctor_copy_declaration "${probe}Main() { Probe a(1)\nProbe b = a }" "cannot copy 'Probe': it has a destructor")
reject(ctor_copy_assignment "${probe}Main() { Probe a(1)\nProbe b(2)\nb = a }" "cannot copy 'Probe'")
reject(ctor_copy_dereference "${probe}Main() { Probe* p(1)\nProbe c = *p }" "cannot copy 'Probe'")
reject(ctor_return_reference "${probe}Probe Get(Probe& p) { return p }\nMain() {}" "cannot copy 'Probe'")
reject(ctor_value_parameter "${probe}Use(Probe p) {}\nMain() {}" "parameter 'p' must take 'Probe' by reference")
run_program(ctor_static_field "${probe}S #{ Probe Keep }\nMain() {\n S.Keep.Id = 7\n Print(\"end\")\n}" "end\n7\n")
reject(ctor_named_initializer "${probe}Main() { Probe a = {Id: 1} }" "'Probe' has constructors; construct it with Probe")
reject(ctor_no_match "${probe}Main() { Probe a(\"x\") }" "no constructor of 'Probe' accepts \\(string\\); candidates: Probe\\(\\), Probe\\(int\\)")
reject(ctor_ambiguous "N\n{\n    N(long a) {}\n    N(double a) {}\n}\nMain() { N n(3) }" "constructor call N\\(int\\) is ambiguous between N\\(double\\) and N\\(long\\)")
reject(ctor_no_default "G { G(int a) {} }\nMain() { G g }" "'g' may be incomplete when its scope ends: G\\(...\\) may still be missing")
reject(ctor_field_no_default "G { G(int a) {} }\nW { G Inner }\nMain() {}" "field 'Inner' needs a default")
reject(ctor_parent_no_default "G { G(int a) {} }\nW : G { int x }\nMain() { W w = W() }" "this construction of 'W' leaves G\\(...\\) missing")
reject(ctor_destructor_name "G { ~H() {} }\nMain() {}" "a destructor is written ~G\\(\\)")
reject(ctor_destructor_parameters "G { ~G(int a) {} }\nMain() {}" "a destructor takes no parameters")
reject(ctor_duplicate_destructor "G { ~G() {}\n ~G() {} }\nMain() {}" "already declares a destructor")
reject(ctor_duplicate_constructor "G { G() {}\n G() {} }\nMain() {}" "already declares a constructor with these parameter types")
reject(ctor_result_type "G { int G() {} }\nMain() {}" "a constructor has no result type")
# Partial constructors (-Name(...)) are a container's partial part; any one
# overload completes it and a zero-argument one runs automatically. Composite
# construction splits flat arguments across parents' parts, then the
# container's partial part, then its regular part. A declared local may be
# left incomplete and completed later with local(...); until then it cannot
# be used as a whole, and it must be complete on every path out of its scope.
run_program(partial_constructors [=[
World { int Size = 9 }
Example
{
    -Example() { Print("Hello") }
    Example() { Print("World") }
}
Entity
{
    int Size
    -Entity(World& w)
    {
        Size = w.Size
        Print("entity")
    }
    ~Entity() { Print("~entity") }
}
Gun : Entity
{
    int Ammo
    Gun(int ammo)
    {
        Ammo = ammo
        Print("gun")
    }
    Fire() { Print(Ammo + Size) }
}
G { G(int a) { Print(a) } }
W : G { int X = 4 }
Arm(bool ok, World& w)
{
    Gun g(1)
    if ok { g(w) }
    else { g(w) }
    g.Fire()
}
Main()
{
    Example e()
    World w()
    Gun a(w, 5)
    a.Fire()
    Gun b(6)
    b.Ammo = 7
    b(w)
    b.Fire()
    Gun c
    c(w, 3)
    c.Fire()
    W x(2)
    Print(x.X)
    Arm(true, w)
    Print("end")
}
]=] "Hello\nWorld\nentity\ngun\n14\ngun\nentity\n16\nentity\ngun\n12\n2\n4\ngun\nentity\n10\n~entity\nend\n~entity\n~entity\n~entity\n")
set(gun "World { int Size = 9 }\nEntity\n{\n    -Entity(World& w) {}\n}\nGun : Entity\n{\n    int Ammo\n    Gun(int ammo) {}\n    Fire() {}\n}\n")
reject(partial_method_call "${gun}Main() { Gun g(5)\ng.Fire() }" "'g' may be incomplete: -Entity\\(...\\) may still be missing")
reject(partial_scope_end "${gun}Main() { Gun g(5) }" "'g' may be incomplete when its scope ends")
reject(partial_one_branch "${gun}Run(bool ok) { World w()\nGun g(5)\nif ok { g(w) }\ng.Fire() }\nMain() {}" "'g' may be incomplete")
reject(partial_twice "${gun}Run(bool ok) { World w()\nGun g(5)\nif ok { g(w) }\ng(w) }\nMain() {}" "'g' was completed on some paths but not others")
reject(partial_return "${gun}Run(bool ok) { World w()\nGun g(5)\nif ok { return }\ng(w) }\nMain() {}" "'g' may be incomplete when its scope ends")
reject(partial_loop "${gun}Main() { World w()\nGun g(5)\nwhile true\n{\ng(w)\nbreak\n}\n}" "complete 'g' outside the loop")
reject(partial_complete_again "${gun}Main() { World w()\nGun g(w, 5)\ng(w) }" "reinitializing 'g' leaves Gun\\(...\\) missing")
reject(partial_temporary "${gun}Main() { Gun g = Gun(5) }" "this construction of 'Gun' leaves -Entity\\(...\\) missing")
reject(partial_heap "${gun}Main() { Gun* p(5) }" "this construction of 'Gun' leaves -Entity\\(...\\) missing")
reject(partial_reference "${gun}Use(Gun& g) {}\nMain() { Gun g(5)\nUse(g) }" "'g' may be incomplete")
reject(partial_field "${gun}Box { Gun Inner }\nMain() {}" "field 'Inner' needs a default")
reject(partial_ambiguous "A\n{\n    -A(int x) {}\n    A(int y) {}\n}\nMain() { A a(1) }" "constructor call A\\(int\\) is ambiguous between -A\\(int\\) and A\\(int\\)")
reject(partial_duplicate "A\n{\n    -A() {}\n    -A() {}\n}\nMain() {}" "already declares a partial constructor with these parameter types")
# Calling a constructor on a complete object reinitializes it in place: the
# new state is built first (so arguments may read the old one), then the old
# object is destroyed and releases its fields, and the new state moves into
# the same storage, so references and heap aliases see the new object.
run_program(reinitialization [=[
Probe
{
    int Id
    Probe(int id)
    {
        Id = id
        Print(id)
    }
    Probe(Probe& other, int add)
    {
        Id = other.Id + add
        Print(Id)
    }
    ~Probe() { Print(-Id) }
    Show() { Print(Id) }
}
Box
{
    Probe Inner = Probe(10)
    string Label = "box"
}
Point
{
    int X = 3
    int Y
}
Named
{
    string Text
    Named(string text) { Text = text }
}
Bump(Probe& p) { p(p, 100) }
Main()
{
    Probe a(1)
    a(2)
    a.Show()
    a(a, 5)
    Bump(a)
    Probe* h(20)
    alias : h
    h(21)
    alias.Show()
    alias(22)
    h.Show()
    Box b()
    b.Inner(11)
    b.Inner.Show()
    Point pt()
    pt.Y = 9
    pt.X = 8
    pt()
    Print(pt.X)
    Print(pt.Y)
    Named n("first")
    n(n.Text + " second")
    Print(n.Text)
    int i = 0
    while i < 2
    {
        a(i)
        i = i + 1
    }
    Print("end")
}
]=] "1\n2\n-1\n2\n7\n-2\n107\n-7\n20\n21\n-20\n21\n22\n-21\n22\n10\n11\n-10\n11\n3\n0\nfirst second\n0\n-107\n1\n0\nend\n-11\n-22\n-1\n")
reject(reinit_constant "P { P(int a) {} }\nMain() { #P c = P(1)\nc(2) }" "cannot reinitialize constant 'c'")
reject(reinit_incomplete "${gun}Main() { World w()\nGun g(w, 5)\ng(6) }" "reinitializing 'g' leaves -Entity\\(...\\) missing")
reject(reinit_receiver "P\n{\n    P(int a) {}\n    Reset() { this(1) }\n}\nMain() {}" "cannot reinitialize the receiver inside its own method")
reject(reinit_constant_field "P { P(int a) {} }\nB { P Inner = P(1) }\nMain() { #B b = B()\nb.Inner(2) }" "cannot reinitialize field 'Inner' of a constant")
reject(reinit_temporary_field "P { P(int a) {} }\nB { P Inner = P(1) }\nB Make() { return B() }\nMain() { Make().Inner(2) }" "cannot reinitialize field 'Inner' of a temporary")
reject(reinit_protected_field "P { P(int a) {} }\nB { -P Inner = P(1) }\nMain() { B b()\nb.Inner(2) }" "'Inner' is a protected member of 'B'")
trap_program(reinit_moved_owner "P { int X }
Main() { P* h()
other :: h
h() }")
reject(reinit_no_match "P { P(int a) {} }\nMain() { P p(1)\np(true) }" "no constructor of 'P' accepts \\(bool\\)")
run_program(chain_constant_after_nested "Outer #{\n Inner #{}\n #int Max = 1\n}\nMain() { Print(Outer.Max) }" "1\n")
reject(container_unclosed "Calc #{ F() {}" "expected '}'")
reject(container_reference "Calc #{ F(int& n) {} }\nMain() { Calc.F(1) }" "must be a mutable variable")
run_program(protected_members [=[
Account
{
    -int Cash
    +int Limit
    -int Bonus()
    {
        return 5
    }
    Fill(int amount)
    {
        Cash = amount
        Limit = Bonus()
    }
    int Total()
    {
        return Cash + Bonus()
    }
}
Vault #{
    -int Secret()
    {
        return 41
    }
    +int Open()
    {
        return Secret() + 1
    }
    Inner #{
        int Peek()
        {
            return Secret()
        }
    }
}
Main()
{
    Account account()
    account.Fill(10)
    Print(account.Total())
    Print(account.Limit)
    Print(Vault.Open())
    Print(Vault.Inner.Peek())
}
]=] "15\n5\n42\n41\n")
reject(protected_field_read "Account { -int Cash }\nMain() { Account a()\nPrint(a.Cash) }" "'Cash' is a protected member of 'Account'")
reject(protected_field_write "Account { -int Cash }\nMain() { Account a()\na.Cash = 1 }" "'Cash' is a protected member of 'Account'")
reject(protected_field_initializer "Account { -int Cash }\nMain() { Account a = {Cash: 1} }" "'Cash' is a protected member of 'Account'")
reject(protected_method "Account { -int Bonus() { return 5 } }\nMain() { Account a()\nPrint(a.Bonus()) }" "'Bonus' is a protected member of 'Account'")
reject(protected_static "Vault #{ -int Secret() { return 1 } }\nMain() { Print(Vault.Secret()) }" "'Secret' is a protected member of 'Vault'")
reject(protected_static_sibling "A #{ -int S() { return 1 } }\nB #{ int T() { return A.S() } }\nMain() {}" "'S' is a protected member of 'A'")
reject(protected_callback "Vault #{ -int Secret() { return 1 } }\nMain() { void* p = &Vault.Secret }" "'Secret' is a protected member of 'Vault'")
reject(access_modifier_space "Account { - int Cash }\nMain() {}" "access modifier '-' must be written directly before the member")
reject(access_modifier_newline "Vault #{ +\nF() {} }\nMain() {}" "access modifier '\\+' must be written directly before the member")
reject(access_modifier_file_scope "-F() {}\nMain() {}" "access modifiers apply only to container members")
reject(access_modifier_nested_container "Vault #{ -Inner #{} }\nMain() {}" "access modifiers on nested containers")
run_program(inheritance [=[
Animal
{
    -int Legs
    Walk() { Print("animal") }
    SetLegs(int n) { Legs = n }
}
Human
{
    int Height
    Walk() { Print("human") }
    Eat() { Print("eat") }
}
Cat : Animal,
      Human
{
    int Lives
    Demonstrate()
    {
        Walk()
        Eat()
        this.Human.Walk()
        Legs = 4
        Lives = 9
        Print(Legs + Height + Lives)
    }
}
Kitten : Cat
{
    int ReadLegs() { return Legs }
}
Size : int #@{ Small }
Main()
{
    Cat cat = {Lives: 1, Height: 30}
    cat.Demonstrate()
    cat.Walk()
    Kitten kitten()
    kitten.SetLegs(3)
    kitten.Height = 7
    Print(kitten.ReadLegs())
    Print(kitten.Height)
    Print(Size.Small)
}
]=] "animal\neat\nhuman\n43\nanimal\n3\n7\nSmall\n")
reject(inheritance_cycle "A : B { int x }\nB : A { int y }\nMain() {}" "inheritance cycle through")
reject(inheritance_self "A : A { int x }\nMain() {}" "inheritance cycle through 'A'")
reject(inheritance_unknown_parent "A : Missing { int x }\nMain() {}" "unknown parent container 'Missing'")
reject(inheritance_enum_parent "E : int #@{ V }\nA : E { int x }\nMain() {}" "unknown parent container 'E'")
reject(inheritance_duplicate_parent "A { int x }\nB : A, A { int y }\nMain() {}" "duplicate parent 'A'")
reject(inheritance_field_redeclared "A { int x }\nB : A { int x }\nMain() {}" "'x' is already inherited from 'A' as a field; fields cannot be overridden")
# A method redeclaring an inherited one overrides it. Calls on this (implicit
# or this.M()) dispatch to the final overrider of the dynamic object, through
# a dispatch table passed with the receiver; this.Parent.M() is a direct base
# call; constructors and destructors run their own container's versions.
run_program(overrides [=[
Animal
{
    int Legs = 4
    string Speak() { return "..." }
    Describe()
    {
        Print(Speak())
        Print(Legs)
    }
    Twice() { Describe() }
}
Walker
{
    int Steps = 1
    Walk() { Print("walker walks") }
    Run()
    {
        Walk()
        Walk()
    }
}
Cat : Animal, Walker
{
    string Name = "cat"
    string Speak() { return "meow" }
    Walk() { Print("cat walks " + Name) }
    Loud()
    {
        Print(this.Animal.Speak())
        this.Walker.Walk()
        Print(this.Speak())
    }
}
Lion : Cat
{
    string Speak() { return "roar" }
}
Base
{
    Base() { Hello() }
    ~Base() { Hello() }
    Hello() { Print("base hello") }
}
Child : Base
{
    Hello() { Print("child hello") }
}
Main()
{
    Animal a()
    a.Describe()
    Cat c()
    c.Describe()
    c.Twice()
    c.Run()
    c.Loud()
    Lion l()
    l.Describe()
    l.Run()
    l.Loud()
    Print(l.Speak())
    Lion* h()
    h.Twice()
    Child k()
    k.Hello()
    Print("end")
}
]=] "...\n4\nmeow\n4\nmeow\n4\ncat walks cat\ncat walks cat\n...\nwalker walks\nmeow\nroar\n4\ncat walks cat\ncat walks cat\n...\nwalker walks\nroar\nroar\nroar\n4\nbase hello\nchild hello\nend\nbase hello\n")
reject(override_parameters "A { Go(int x) {} }\nB : A { Go(long x) {} }\nMain() {}" "'Go' overrides A.Go\\(int\\) but is declared as Go\\(long\\)")
reject(override_result "A { int Go() { return 1 } }\nB : A { Go() {} }\nMain() {}" "'Go' overrides A.Go\\(\\) -> int but is declared as Go\\(\\)")
reject(override_access "A { -Go() {} }\nB : A { Go() {} }\nMain() {}" "'Go' overrides -A.Go\\(\\) but is declared as Go\\(\\)")
reject(override_reference "A { Go(int& x) {} }\nB : A { Go(int x) {} }\nMain() {}" "'Go' overrides A.Go\\(int&\\) but is declared as Go\\(int\\)")
reject(override_every_parent "A { Go() {} }\nM { Go(int a) {} }\nB : A, M { Go() {} }\nMain() {}" "'Go' overrides M.Go\\(int\\) but is declared as Go\\(\\)")
reject(override_field_with_method "A { int X }\nB : A { X() {} }\nMain() {}" "'X' is already inherited from 'A' as a field")
reject(override_method_with_field "A { X() {} }\nB : A { int X }\nMain() {}" "'X' is already inherited from 'A' as a method; only a method can override it")
# A derived container passes for a parent reference parameter: the callee
# receives the parent's state and the object's dispatch table, so calls
# through the parameter reach the object's overrides.
run_program(interface_parameters [=[
Animal
{
    int Legs = 4
    string Speak() { return "..." }
    Describe() { Print(Speak() + " on " + "legs") }
}
Walker
{
    int Steps = 1
    Walk() { Print("walker walks") }
}
Cat : Animal, Walker
{
    string Name = "cat"
    string Speak() { return "meow " + Name }
    Walk() { Print("cat walks") }
}
Lion : Cat
{
    string Speak() { return "roar" }
}
Talk(Animal& a)
{
    Print(a.Speak())
    a.Describe()
    a.Legs = a.Legs + 1
    Again(a)
}
Again(Animal& a) { Print(a.Speak() + "!") }
Stroll(Walker& w) { w.Walk() }
Pet(Cat& c)
{
    Talk(c)
    Stroll(c)
}
Kennel
{
    Kennel(Animal& a) { Print(a.Speak()) }
}
Main()
{
    Animal a()
    Talk(a)
    Cat c()
    Talk(c)
    Print(c.Legs)
    Stroll(c)
    Lion l()
    Pet(l)
    Kennel k(l)
}
]=] "...\n... on legs\n...!\nmeow cat\nmeow cat on legs\nmeow cat!\n5\ncat walks\nroar\nroar on legs\nroar!\ncat walks\nroar\n")
set(sliced "P\n{\n    int X\n    P(int a) { X = a }\n}\nQ : P { int Y }\n")
run_program(interface_whole_object "${sliced}Reset(P& p) { p(1) }\nSet(P& p) { p = P(3) }\nMain() { P p(2)\nReset(p)\nPrint(p.X)\nSet(p)\nPrint(p.X) }" "1\n3\n")
trap_program(interface_reinitialize_part "${sliced}Reset(P& p) { p(1) }\nMain() { Q q(5)\nReset(q) }")
trap_program(interface_assign_part "${sliced}Set(P& p) { p = P(3) }\nMain() { Q q(5)\nSet(q) }")
reject(interface_ambiguous "B { int X }\nL : B { int Y }\nR : B { int Z }\nD : L, R { int W }\nUse(B& b) {}\nMain() { D d()\nUse(d) }" "'D' contains 'B' through more than one parent")
reject(interface_unrelated "B { int X }\nO { int X }\nUse(B& b) {}\nMain() { O o()\nUse(o) }" "type mismatch: expected B, got O")
reject(interface_by_value "B { int X }\nL : B { int Y }\nUse(B b) {}\nMain() { L l()\nUse(l) }" "type mismatch: expected B, got L")
# Getter blocks (@{ Name: expression }) and setter blocks (={ Name: statement },
# reading `value`) chained to a container declare properties. Untyped
# properties take their getter expression's type. Reads call the getter,
# assignments the setter, and compound assignments both on a receiver
# evaluated once; accessors override and dispatch like methods.
file(READ "${SOURCE}/Examples/Containers/04_Properties.dk" properties_example)
run_program(properties_example "${properties_example}" "20\n25\n")
run_program(properties [=[
Person
{
    -int Age = 20
    -string First = "Ada"
    -int Writes
    Birthday() { Age += 1 }
    Show() { Print(Label) }
}
@{
    Age: Age,
    Label: First + " " + "Lovelace"
    Twice: Age * 2
    long Big: Age
    -int Hidden: 7
}
={
    Age:
    {
        Writes += 1
        Age = value
    }
    Label: First = value
    Writes: Writes = value
}
@{
    Writes: Writes
}
Student : Person
{
    int School = 1
}
@{
    Label: "student"
}
Bump(Person& p) { p.Age += 10 }
Person Make() { return Person() }
Main()
{
    Person p()
    Print(p.Age)
    p.Age = 25
    Print(p.Age)
    p.Age += 5
    p.Age++
    Print(p.Age)
    Print(p.Writes)
    Print(p.Twice)
    Print(p.Big)
    p.Label = "Grace"
    Print(p.Label)
    p.Show()
    p.Birthday()
    Print(p.Age)
    Person* h()
    h.Age = 40
    Print(h.Age)
    Print(Make().Age)
    Student s()
    s.Show()
    Bump(s)
    Print(s.Age)
    Print(s.Writes)
}
]=] "20\n25\n31\n3\n62\n31\nGrace Lovelace\nGrace Lovelace\n32\n40\n20\nstudent\n30\n1\n")
set(property "P\n{\n    -int A = 1\n}\n@{\n    A: A\n    Two: A * 2\n}\n={\n    A: A = value\n}\n")
reject(property_read_only "${property}Main() { P p()\np.Two = 3 }" "property 'Two' of 'P' has no setter; it is read-only")
reject(property_write_only "P { int W }\n={ int Code: W = value }\nMain() { P p()\nPrint(p.Code) }" "property 'Code' of 'P' has no getter")
reject(property_untyped_setter "P { int W }\n={ Code: W = value }\nMain() {}" "setter of property 'Code' needs a type")
reject(property_types_disagree "P { int W }\n@{ W2: W }\n={ long W2: W = 1 }\nMain() {}" "the getter and setter of property 'W2' disagree on its type: int and long")

# [] declarations: `T [K key] { ... }` says what x[key] gives, one per key type.
set(indexer [=[
Table
{
    int Base = 10
    int [4] Cells

    int [name key]
    {
        if key == "gold"
            return Base + 5
        return 0
    }

    Table [int index]
    {
        Table t
        t.Base = Base * 100 + index
        return t
    }
}

Big : Table
{
}

Holder
{
    Table* Inner()
}

int Twice(Table& t)
{
    return t["gold"] * 2
}
]=])
run_program(indexer_reads "${indexer}
Main()
{
    Table t
    Print(t[\"gold\"])
    Print(t[\"silver\"])
    Print(t[3][\"gold\"])
    Print(t[1][2][\"gold\"])
    name k = \"gold\"
    Print(t[k] + t[k])
    p :: Table()
    Print(p[\"gold\"])
    Print(Twice(t))
    Big b
    Print(b[\"gold\"])
    t.Cells[1] = 7
    Print(t.Cells[1])
    Table [2] many
    Print(many[1][\"gold\"])
    Holder h()
    Print(?h.Inner[\"gold\"])
    h.Inner = null
    Print(?h.Inner[\"gold\"])
}
" "15\n0\n1008\n100107\n30\n15\n30\n15\n7\n15\n15\n0\n")
reject(indexer_write "${indexer}Main() {\nTable t\nt[1] = t\n}" "'Table' can only be read with \\[\\]")
reject(indexer_key_type "${indexer}Main() {\nTable t\nPrint(t[1.5])\n}" "'Table' has no \\[\\] taking float; its \\[\\] declarations take int, name")
reject(indexer_duplicate "T\n{\n    int [int i]\n    {\n        return i\n    }\n\n    int [int j]\n    {\n        return j\n    }\n}\nMain() {}" "'T' already has a \\[\\] taking int")
reject(indexer_reference_key "T\n{\n    int [int& i]\n    {\n        return i\n    }\n}\nMain() {}" "a \\[\\] key is passed by value")
reject(property_public_field "P { int W }\n@{ W: W }\nMain() {}" "property 'W' has the name of a public field of 'P'")
reject(property_method "P\n{\n    int W\n    X() {}\n}\n@{ X: W }\nMain() {}" "property 'X' has the name of a method of 'P'")
reject(property_reference "${property}Use(int& x) {}\nMain() { P p()\nUse(p.A) }" "'A' is a property, not storage")
reject(property_protected "P { int W }\n@{ -Secret: W }\nMain() { P p()\nPrint(p.Secret) }" "'Secret' is a protected member of 'P'")
reject(property_temporary "${property}P Make() { return P() }\nMain() { Make().A = 3 }" "cannot set property 'A' of a temporary")
reject(property_constant "${property}Main() { #P c = P()\nPrint(c.A) }" "cannot read property 'A' of a constant")
reject(property_cycle "P { int W }\n@{\n    X: Y\n    Y: X\n}\nMain() {}" "cannot infer the type of property")
reject(property_override_type "${property}Q : P { int Z }\n@{ long Two: 1 }\nMain() {}" "property 'Two' overrides P.Two \\(getter of int\\) but is declared as Two \\(getter of long\\)")
reject(property_block_untyped "P { int W }\n@{ X: { return W } }\nMain() {}" "a getter with a block body needs a type")
reject(property_duplicate "P { int W }\n@{\n    X: W\n    X: W\n}\nMain() {}" "property 'X' already has a getter")
reject(property_field_override "${property}Q : P { int Two }\nMain() {}" "'Two' is already inherited from 'P' as a property")
# Queues (first in, first out), stacks (last in, first out), and pairs
# (keyed, in insertion order). `+=` adds, `--` removes the queue's front,
# the stack's top, or the pair's last added entry; replacing a key's value
# keeps its place. Collections are move-only and start empty.
run_program(collections [=[
Inbox
{
    string queue Mail
    int Count = 0
}
Fill(int queue& q, int from, int to)
{
    int i = from
    while i <= to
    {
        q += i
        i = i + 1
    }
}
int stack Build()
{
    int stack s
    s += 7
    s += 8
    return s
}
Main()
{
    int queue q
    Print(q.Len)
    q += 2
    q += 3
    q += 4
    Print(q.Front)
    q--
    Print(q.Front)
    Print(q.Len)
    Fill(q, 5, 12)
    q--
    q--
    Print(q.Front)
    Print(q.Len)
    int stack s
    s += 2
    s += 3
    s += 4
    Print(s.Top)
    s--
    Print(s.Top)
    int stack built = Build()
    Print(built.Top)
    built--
    Print(built.Top)
    string, string pair p
    p += "name" : "Bob"
    p += "city" : "York"
    p += "name" : "Tom"
    Print(p["name"])
    Print(p.LastKey)
    Print(p.Last)
    Print(p.Len)
    p--
    Print(p.LastKey)
    Print(p.Len)
    string pair codes
    codes += "a" : "first"
    Print(codes["a"])
    int, big pair totals
    totals += 1 : 10
    totals += 1 : 20
    Print(totals[1])
    Inbox box()
    box.Mail += "hello"
    box.Mail += "world"
    Print(box.Mail.Front)
    box.Mail--
    Print(box.Mail.Front)
    char queue letters
    int k = 0
    while k < 100
    {
        letters += 'x'
        letters--
        k = k + 1
    }
    Print(letters.Len)
}
]=] "0\n2\n3\n2\n5\n8\n4\n3\n8\n7\nTom\ncity\nYork\n2\nname\n1\nfirst\n20\nhello\nworld\n0\n")
# A queue grows while its elements wrap past the end of the buffer: growing
# copies the run from the head and then the wrapped run, keeping the order.
run_program(collection_queue_wrap_grow [=[
Main()
{
    int queue q
    string queue words
    int next = 0
    int expect = 0
    int bad = 0
    int round = 0
    while round < 200
    {
        for int k = 0; k < 3; k++
        {
            q += next
            words += next % 2 == 0 ? "even" | "odd"
            next++
        }
        for int k = 0; k < 2; k++
        {
            if q.Front != expect
                bad++
            if words.Front != (expect % 2 == 0 ? "even" | "odd")
                bad++
            expect++
            q--
            words--
        }
        round++
    }
    while q.Len > 0
    {
        if q.Front != expect
            bad++
        expect++
        q--
    }
    Print(bad)
    Print(expect)
    Print(words.Len)
}
]=] "0\n600\n200\n")
file(READ "${WORK}/collection_queue_wrap_grow.ll" queue_ir)
if(queue_ir MATCHES "%duck.bucket = type")
  message(FATAL_ERROR "queue-only module unexpectedly contains the pair hash index")
endif()

# Every integer key has the same low bits. Growth must rehash, replacement
# must preserve positions, and arbitrary removals must repair collision chains.
run_program(collection_pair_index [=[
Main()
{
    int, int pair p
    int [-][-] cells
    int bad = 0
    for i : 0...1023
    {
        p += i * 8192 : i
        cells[-5][i] = i
    }
    for i : 0...1023
    {
        pos : (p += i * 8192 : -i)
        if pos != i || cells[-5][i] != i
            bad++
    }
    for k, v : p
    {
        if v % 3 == 0
            p -= k
    }
    int previous = 0
    for k, v : p
    {
        if k <= previous || k != -v * 8192
            bad++
        previous = k
    }
    for i : 0...1023
    {
        if IsValid(p[i * 8192]) != (i % 3 != 0)
            bad++
        if i % 3 != 0 && p[i * 8192] != -i
            bad++
    }
    Print(p.Len)
    Print(bad)
    while p.Len > 0
        p--
    Print(IsValid(p[8192]))
    p += 8192 : 5
    Print(p[8192])
}
]=] "682\n0\n0\n5\n")
# Probe with separately allocated equal keys. Removing a key releases its
# storage before the helper shifts entries and repairs the index.
run_program(collection_managed_keys [=[
Main()
{
    string, string pair words
    name, int pair labels
    big, int pair numbers
    int bad = 0
    for i : 0...127
    {
        s : "x" + (string)char(i + 128)
        words += s : s
        labels += (name)s : i
        numbers += (big)(i - 64) : i
    }
    for i : 0...127
    {
        s : "x" + (string)char(i + 128)
        if words[s] != s || labels[(name)s] != i || numbers[(big)i - 64] != i
            bad++
        words += s : "new" + s
    }
    for i : 127...0
    {
        s : "x" + (string)char(i + 128)
        if (words--) != "new" + s
            bad++
        labels -= [(name)s]
        numbers -= [(big)(i - 64)]
    }
    Print(bad)
    Print(words.Len + labels.Len + numbers.Len)
}
]=] "0\n0\n")

run_program(collection_key_padding [=[
Main()
{
    bool, int pair flags
    flags += true : 11
    flags += false : 20
    bool b = true
    flags += !b : 22
    Print(flags[b])
    Print(flags[false])
    datetime, int pair days
    for i : 1...28
        days += datetime(2024, 2, i, 12, 0, 0) : i
    Print(days[datetime(date(2024, 2, 20), time(12, 0, 0))])
    i9, int pair wide
    i9 n = 18446744073709551616
    wide += n : 10
    wide += n + 1 : 30
    Print(wide[n + 1])
}
]=] "11\n22\n20\n30\n")

run_program(collection_constant_data [=[
Main()
{
    int queue q = {1, 2, 3, 4, 5, 6, 7, 8, 9}
    for i : 1...8
        q--
    for i : 10...30
        q += i
    Print(q.Front)
    Print(q.Len)
    int [] xs = {8, 7, 6, 5, 4, 3, 2, 1}
    xs += 0
    xs -= [0]
    Print(xs[0])
    Print(xs[7])
    string, int pair p = {"zero": 0, "one": 1, "two": 2, "three": 3,
                          "four": 4, "five": 5, "six": 6, "one": 10}
    Print(p.Len)
    Print(p["o" + "ne"])
    Print(p.LastKey)
    int, int pair nums = {0:0, 1:1, 2:2, 3:3, 4:4, 5:5, 6:6, 7:7}
    nums += 8 : 8
    Print(nums[8])
}
]=] "9\n22\n7\n0\n7\n10\nsix\n8\n")
file(READ "${WORK}/collection_constant_data.ll" literal_ir)
if(NOT literal_ir MATCHES "call ptr @duck.seq[$]literal" OR NOT literal_ir MATCHES "call ptr @duck.pair[$]literal")
  message(FATAL_ERROR "constant collection data was expanded to per-entry instructions")
endif()

# Index positions and hashes, unlike addresses of local helper functions,
# have the same meaning on both sides of a module boundary.
file(WRITE "${WORK}/pair_library.dk" [=[
Fill(string, int pair& p)
{
    for i : 1...64
        p += "x" + (string)char(128+i) : i
}
int Read(string, int pair& p)
{
    return p["x" + (string)char(129)]
}
]=])
file(WRITE "${WORK}/pair_client.dk" [=[
Main()
{
    string, int pair p
    Fill(p)
    Print(p["x" + (string)char(160)])
    p -= ["x" + (string)char(130)]
    p += "x" + (string)char(129) : 90
    Print(Read(p))
}
]=])
execute_process(COMMAND "${COMPILER}" --library "${WORK}/pair_library.dk" -o "${WORK}/pair_library.ll" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/pair_library.dk" "${WORK}/pair_client.dk" -o "${WORK}/pair_client.ll" COMMAND_ERROR_IS_FATAL ANY)
foreach(optimization IN ITEMS -O0 -O2)
  execute_process(COMMAND "${CLANG}" ${optimization} "${WORK}/pair_library.ll" "${WORK}/pair_client.ll" -o "${WORK}/pair_client.exe" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND "${WORK}/pair_client.exe" OUTPUT_VARIABLE actual TIMEOUT 10 COMMAND_ERROR_IS_FATAL ANY)
  string(REPLACE "\r\n" "\n" actual "${actual}")
  if(NOT actual STREQUAL "32\n90\n")
    message(FATAL_ERROR "pair_client ${optimization}: actual=[${actual}]")
  endif()
endforeach()
trap_program(collection_empty_front "Main() { int queue q\nPrint(q.Front) }")
trap_program(collection_empty_drop "Main() { int stack s\ns-- }")
trap_program(collection_missing_key "Main() { string, int pair p\np += \"a\" : 1\nPrint(p[\"b\"]) }")
trap_program(collection_empty_last "Main() { int pair p\nPrint(p.Last) }")
reject(collection_copy "Main() { int queue a\nint queue b = a }" "cannot copy int queue 'a': collections are move-only")
reject(collection_by_value "Use(int queue q) {}\nMain() {}" "parameter 'q' must take int queue by reference")
run_program(collection_static "S #{ int queue Q }\nMain() {\n S.Q += 4\n Print(S.Q.Len)\n}" "1\n")
reject(collection_container_element "P { int X }\nMain() { P queue q }" "a collection cannot hold P")
reject(collection_float_key "Main() { double, int pair p }" "a pair cannot be keyed by double")
reject(collection_entry_in_queue "Main() { int queue q\nq += 1 : 2 }" "key : value entries belong in a pair, not in int queue")
reject(collection_pair_without_entry "Main() { string, int pair p\np += \"a\" }" "add to a pair as p \\+= key : value")
reject(collection_unsupported "Main() { int queue q\nq *= 2 }" "'\\*=' is not supported on int queue; collections support")
reject(collection_member "Main() { int queue q\nPrint(q.Top) }" "int queue has no member 'Top'; a queue has Front and Len")
reject(collection_read_only "Main() { int queue q\nq.Len = 3 }" "'Len' is a read-only member of int queue")
reject(collection_field_copy "B { int queue Q }\nMain() { B a()\nB b = a }" "cannot copy 'B': it holds a collection, so it is move-only")
reject(collection_index_queue "Main() { int queue q\nPrint(q[0]) }" "only arrays and pairs can be indexed; int queue cannot")
reject(collection_entry_elsewhere "Main() { int x = 1\nx += 1 : 2 }" "key : value entries can only be added to a pair")
# Fixed arrays (T [N]) store their elements inline and start at defaults;
# dynamic arrays (T []) grow on +=, moving elements bytewise, and clean up
# each element on --, on assignment, and when they leave scope. a[i] names an
# element and traps outside the array.
run_program(arrays [=[
Point
{
    int X
    int Y = 2
    Move(int d) { X += d }
}
Probe
{
    int Id
    string Tag = "probe"
    Probe(int id) { Id = id }
    ~Probe() { Print(-Id) }
}
Grid
{
    int [3] Cells
    string [] Names
}
int Sum(int [4]& values)
{
    int total = 0
    int i = 0
    while i < values.Len
    {
        total += values[i]
        i = i + 1
    }
    return total
}
int [] Range(int count)
{
    int [] result
    int i = 0
    while i < count
    {
        result += i * i
        i = i + 1
    }
    return result
}
Main()
{
    int [4] a
    Print(a[2])
    a[0] = 5
    a[1] = 6
    a[3] += 4
    a[3]++
    Print(Sum(a))
    Print(a.Len)
    int [4] copy = a
    copy[0] = 100
    Print(a[0])
    string [2] words
    Print(Length(words[1]))
    words[0] = "hello"
    Print(words[0])
    Point [2] points
    Print(points[1].Y)
    points[1].Move(3)
    Print(points[1].X)
    int [] squares = Range(6)
    Print(squares.Len)
    Print(squares[5])
    squares--
    Print(squares.Len)
    string [] names
    int k = 0
    while k < 10
    {
        names += "n"
        k = k + 1
    }
    names[9] = "last"
    Print(names[9])
    big [] bigs
    bigs += 12345678901234567890
    Print(bigs[0])
    Grid g()
    g.Cells[2] = 7
    g.Names += "grid"
    Print(g.Cells[2])
    Print(g.Names[0])
    Probe [] probes
    probes += Probe(1)
    probes += Probe(2)
    probes += Probe(3)
    probes += Probe(4)
    probes += Probe(5)
    Print(probes[4].Tag)
    probes--
    Print("end")
}
]=] "0\n16\n4\n5\n0\nhello\n2\n3\n6\n25\n5\nlast\n12345678901234567890\n7\ngrid\nprobe\n-5\nend\n-1\n-2\n-3\n-4\n")
trap_program(array_fixed_high "Main() { int [3] a\nPrint(a[3]) }")
trap_program(array_fixed_negative "Main() { int [3] a\nint i = -1\na[i] = 1 }")
trap_program(array_dynamic_high "Main() { int [] a\na += 1\nPrint(a[1]) }")
trap_program(array_dynamic_empty_remove "Main() { int [] a\na-- }")
reject(array_copy_dynamic "Main() { int [] a\nint [] b = a }" "cannot copy int \\[\\] 'a': dynamic arrays are move-only")
reject(array_copy_managed "Main() { string [2] a\nstring [2] b = a }" "cannot copy string \\[2\\] 'a': its elements cannot be copied implicitly")
reject(array_by_value "Use(int [] a) {}\nMain() {}" "parameter 'a' must take int \\[\\] by reference")
reject(array_fixed_append "Main() { int [3] a\na += 1 }" "int \\[3\\] has a fixed length")
reject(array_element_reference "Use(int& x) {}\nMain() { int [] a\na += 1\nUse(a[0]) }" "cannot pass an element of a dynamic array by reference")
reject(array_field_strings "G { string [2] Names }\nMain() {}" "field 'Names' cannot hold string \\[2\\] yet")
reject(array_runtime_elements "P\n{\n    int X\n    P() { X = 1 }\n}\nMain() { P [2] ps }" "'ps' cannot default its elements")
reject(array_index_scalar "Main() { int x = 1\nPrint(x[0]) }" "only arrays and pairs can be indexed")
reject(array_float_index "Main() { int [3] a\nPrint(a[1.5]) }" "an array index must be an integer, not float")
reject(array_zero_length "Main() { int [0] a }" "a fixed array needs at least one element")
reject(array_of_collections "Main() { int queue [3] a }" "arrays of collections are not supported yet")

# Multidimensional arrays list dimensions in index order: int [2][3] holds
# 2 arrays of 3. Fixed and dynamic dimensions mix, and each index is
# bounds-checked before the next. A guarded index skips the whole chain.
# int [-][-] is a sparse grid of int coordinates: an unwritten cell reads
# as the element default without being stored, and writing stores it.
run_program(multidimensional [=[
Noisy
{
    int Id
    ~Noisy() { Print(Id) }
}
Board
{
    int [2][2] Marks
}
Sheet
{
    string [-][-] Cells
}
Bump(int [3]& row)
{
    row[0] += 100
}
Main()
{
    int [2][3] f = {{1, 2, 3}, {4, 5, 6}}
    f[1][2] += 10
    Print(f[1][2])
    Print(f.Len)
    Print(f[0].Len)
    Print(IsValid(f[1][3]))
    Print(IsValid(f[2][0]))
    Print(?f[5][0])
    Bump(f[0])
    Print(f[0][0])
    int [3] copied = f[1]
    copied[0] = 0
    Print(f[1][0])
    string [2][2] names
    names[1][0] = "x"
    Print(names[0][1] + "|" + names[1][0])
    int [][] rows
    rows++
    rows[0] += 7
    rows += {1, 2, 3}
    rows[1] -= [0]
    Print(rows.Len)
    Print(rows[0][0] + rows[1][1])
    Print(rows[1].Len)
    Print(?rows[9][0])
    Print(IsValid(rows[1][1]))
    ?rows[4][0] = 9
    int [] taken = (rows--)
    Print(taken.Len)
    int [3][] mixed
    mixed[2] += 5
    Print(mixed[2][0] + mixed[0].Len)
    string [][2] labels
    labels++
    labels[0][1] = "b"
    Print(labels[0][0] + "|" + labels[0][1])
    nested : {{1}, {2, 3}}
    Print(nested[1][1])
    int [-][-] cells
    cells[-2][1] = 5
    cells[int.Min][int.Max] += 3
    Print(cells[-2][1])
    Print(cells[0][0])
    Print(cells.Len)
    Print(IsValid(cells[0][0]))
    Print(IsValid(cells[-2][1]))
    ?cells[7][7] = 1
    Print(cells.Len)
    Print((cells -= [-2][1]))
    Print(cells.Len)
    Print(cells[int.Min][int.Max])
    string [-] line
    line[-5] = "neg"
    Print(line[-5] + line[3] + "|")
    cells.Clear()
    Print(cells.Len)
    Board board
    board.Marks[1][1] = 4
    Print(board.Marks[1][1] + board.Marks[0][0])
    Sheet sheet
    sheet.Cells[3][-3] = "here"
    Print(sheet.Cells[3][-3])
    Print(sheet.Cells.Len)
    Noisy [][] crowd
    crowd++
    crowd[0] += {Id: 1}
    crowd[0] += {Id: 2}
    crowd++
    crowd[1] += {Id: 3}
    crowd -= [0]
    Print(100)
}
]=] "16\n2\n3\n0\n0\n0\n101\n4\n|x\n2\n10\n2\n0\n1\n2\n5\n|b\n3\n5\n0\n2\n0\n1\n2\n5\n1\n3\nneg|\n0\n4\nhere\n1\n1\n2\n100\n3\n")
trap_program(multidimensional_inner_bounds "Main() { int [2][3] a\nint i = 3\nPrint(a[1][i]) }")
trap_program(multidimensional_missing_row "Main() { int [][] rows\nrows++\nPrint(rows[1][0]) }")
trap_program(grid_remove_missing "Main() { int [-][-] g\ng[1][1] = 1\ng -= [1][2] }")
reject(multidimensional_copy_row "Main() { int [][] rows\nx : rows[0] }" "cannot copy int \\[\\] 'rows\\[...\\]': dynamic arrays are move-only")
reject(multidimensional_row_reference "Use(int []& r) {}\nMain() { int [][] rows\nrows++\nUse(rows[0]) }" "cannot pass an element of a dynamic array by reference")
reject(multidimensional_field_dynamic "G { int [][] Rows }\nMain() {}" "field 'Rows' cannot hold int \\[\\]\\[\\] yet")
reject(multidimensional_runtime_leaf "P\n{\n    int X\n    P() { X = 1 }\n}\nMain() { P [2][2] ps }" "'ps' cannot default its elements: 'P'")
reject(multidimensional_type_name "Main() { int [2][3] a\nstring s = a }" "int \\[2\\]\\[3\\]")
reject(multidimensional_row_remove "Main() { int [][] a\na -= [0][1] }" "-= \\[i\\]\\[j\\] removes a cell from a grid")
reject(grid_mixed "Main() { int [3][-] g }" "a signed \\[-\\] dimension cannot be mixed with \\[N\\] or \\[\\] dimensions")
reject(grid_partial "Main() { int [-][-] g\nPrint(g[1]) }" "int \\[-\\]\\[-\\] takes 2 coordinates, as g\\[x\\]\\[y\\]; got 1")
reject(grid_extra "Main() { int [-][-] g\nPrint(g[1][2][3]) }" "takes 2 coordinates, as g\\[x\\]\\[y\\]; got 3")
reject(grid_add "Main() { int [-] g\ng += 1 }" "'\\+=' does not apply to int \\[-\\]")
reject(grid_remove_rank "Main() { int [-][-] g\ng -= [1] }" "int \\[-\\]\\[-\\] removes a cell by its 2 coordinates; got 1")
reject(grid_member "Main() { int [-][-] g\nPrint(g.LastKey) }" "int \\[-\\]\\[-\\] has no member 'LastKey'")
reject(grid_literal "Main() { int [-][-] g = {1} }" "int \\[-\\]\\[-\\] starts empty and has no literal")
reject(grid_long_coordinate "Main() { int [-][-] g\nlong x = 1\ng[x][0] = 1 }" "type mismatch: expected int, got long")
reject(grid_float_coordinate "Main() { int [-] g\ng[1.5] = 1 }" "a grid coordinate must be an integer, not float")
reject(grid_containers "P { int X }\nMain() { P [-] g }" "a grid cannot hold P")
reject(grid_reference "Use(int& x) {}\nMain() { int [-] g\ng[0] = 1\nUse(g[0]) }" "nor a pair value")
reject(array_constant "Main() { #int [3] a = Make()\na[0] = 1 }\nint [3] Make() { int [3] r\nreturn r }" "cannot modify constant 'a'")

# Indexed writes, IsValid, and guarded indexing. p[key] names the value
# stored for a present key. IsValid(a[i]) and ?a[i] evaluate the collection
# and the index or key once; a guarded write skips its right side when the
# element is missing, and a guarded read gives the element type's default.
run_program(indexing [=[
Point
{
    int X = 7
    int Y
}
int Next(int& n)
{
    n += 1
    return n
}
Main()
{
    int [3] f = {1, 2, 3}
    int [] d = {4, 5}
    string, int pair ages = {"Ada" : 36}
    string, string pair towns = {"Bob" : "York"}
    string [] words = {"a"}
    Point [] points = {{X: 1}}
    Print(IsValid(f[2]))
    Print(IsValid(f[3]))
    Print(IsValid(f[-1]))
    Print(IsValid(d[1]))
    Print(IsValid(d[2]))
    Print(IsValid(ages["Ada"]))
    Print(IsValid(ages["Zed"]))
    Print(?f[1])
    Print(?f[9])
    Print(?d[5] + 100)
    Print(?ages["Zed"])
    Print(?words[0] + "|" + ?words[4] + "|")
    Point missing = ?points[3]
    Print(missing.X)
    ?f[9] = 50
    ?f[0] = 50
    ?d[1] += 10
    ?d[2] += 10
    ages["Ada"] = ages["Ada"] * 2
    ?ages["Ada"]++
    int calls = 0
    ?ages["Zed"] = Next(calls)
    towns["Bob"] = "Leeds"
    towns["Bob"] += "!"
    ?towns["Ann"] = "Hull"
    Print(f[0])
    Print(d[1])
    Print(ages["Ada"])
    Print(ages.Len)
    Print(calls)
    Print(towns["Bob"])
    Print(towns.Len)
    int k = 0
    Print(IsValid(d[Next(k)]))
    Print(?d[Next(k)])
    Print(k)
    int [] empty
    string, int pair none
    Print(IsValid(empty[0]))
    Print(?none["x"])
    if IsValid(f[6])
        f[6] = 5
    ?f[6] = 5
    Print(?f[6])
}
]=] "1\n0\n0\n1\n0\n1\n0\n2\n0\n100\n0\na||\n7\n50\n15\n73\n1\n0\nLeeds!\n1\n1\n0\n2\n0\n0\n0\n")
# Collection mutations. (s += x) and (s++) give the inserted index (a
# pair's entry position); (s--) and (s -= [i]) give the removed element,
# moved out rather than released. p++ adds the next integer key. Clear()
# frees every element and leaves the collection empty.
run_program(mutations [=[
Noisy
{
    int Id
    ~Noisy() { Print(Id) }
}
Point
{
    int X = 7
}
Main()
{
    int [] s = {1, 1}
    index : (s += 4)
    Print(index)
    Print((s++))
    Print(s[3])
    Print(s.Len)
    s -= [0]
    Print(s[0])
    Print((s -= [1]))
    Print((s--))
    Print(s.Len)
    s.Clear()
    Print(s.Len)
    Print((s += 9))
    int [] never
    never.Clear()
    Print((never++))
    string [] words = {"a", "b", "c"}
    words -= [1]
    Print(words[1])
    Print((words -= [0]) + "!")
    words.Clear()
    Print(words.Len)
    int queue q = {2, 3}
    Print((q += 4))
    Print((q--))
    q++
    Print(q.Len)
    q.Clear()
    Print((q += 8))
    string stack st = {"x", "y"}
    Print((st--))
    Print((st++))
    Print(st.Top + "|")
    string, int pair ages = {"Ada" : 36, "Bob" : 41, "Cy" : 9}
    Print((ages += "Bob" : 42))
    Print((ages += "Dee" : 1))
    Print((ages -= ["Bob"]))
    Print(ages.Len)
    Print((ages--))
    Print(ages.LastKey)
    ages -= ["Ada"]
    Print(ages.LastKey)
    ages.Clear()
    Print((ages += "Eve" : 5))
    int, string pair lines
    Print((lines++))
    lines++
    lines += 10 : "ten"
    Print((lines++))
    Print(lines.LastKey)
    Print(lines[11] + "|")
    byte, int pair small
    small += 254 : 0
    small++
    Print(small.LastKey)
    Point [] points
    points++
    Point taken = (points--)
    Print(taken.X + points.Len)
    Noisy [] all = {{Id: 1}, {Id: 2}, {Id: 3}, {Id: 4}}
    all -= [1]
    Print(100)
    Noisy kept = (all -= [0])
    all--
    Print(200)
    all.Clear()
    Print(300)
}
]=] "2\n3\n0\n4\n1\n4\n0\n1\n0\n0\n0\nc\na!\n0\n2\n2\n3\n0\ny\n1\n|\n1\n3\n42\n3\n1\nCy\nCy\n0\n0\n3\n11\n|\n255\n7\n2\n100\n4\n200\n3\n300\n1\n")
trap_program(mutation_key_overflow "Main() { byte, int pair p\np += 255 : 1\np++ }")
trap_program(mutation_key_present "Main() { int, int pair p\np += 1 : 1\np += 0 : 0\np++ }")
trap_program(mutation_remove_outside "Main() { int [] a\na += 1\na -= [1] }")
trap_program(mutation_remove_missing_key "Main() { string, int pair p\np += \"a\" : 1\np -= [\"b\"] }")
trap_program(mutation_take_empty "Main() { int stack s\nPrint((s--)) }")
reject(mutation_fixed_clear "Main() { int [3] a\na.Clear() }" "int \\[3\\] has a fixed length; Clear\\(\\) needs a dynamic array")
reject(mutation_fixed_remove "Main() { int [3] a\na -= [0] }" "int \\[3\\] has a fixed length")
reject(mutation_queue_remove_at "Main() { int queue q\nq -= [0] }" "int queue removes only at its end with --")
reject(mutation_remove_value "Main() { int [] a\na -= 1 }" "remove from int \\[\\] with a -= \\[i\\] or a--")
reject(mutation_pair_increment_text "Main() { string, int pair p\np++ }" "p\\+\\+ adds the next integer key, but string, int pair is keyed by string")
reject(mutation_scalar_result "Main() { int x = 1\nPrint((x += 1)) }" "only collection mutations give a result")
reject(mutation_unknown_method "Main() { int [] a\na.Sort() }" "int \\[\\] has no method 'Sort'; collections have Clear\\(\\)")
reject(mutation_clear_arguments "Main() { int [] a\na.Clear(1) }" "Clear takes no arguments")
reject(mutation_constant_clear "Main() { #int [] a = Make()\na.Clear() }\nint [] Make() { int [] r\nreturn r }" "cannot modify constant 'a'")
reject(mutation_index_narrowing "Main() { int [] a\nint i = (a += 1) }" "type mismatch: expected int, got long")
reject(mutation_stray_removal "Main() { int x = 1\nx -= [0] }" "-= \\[i\\] removes an element from an array or a pair")
trap_program(indexing_pair_missing_write "Main() { string, int pair p\np += \"a\" : 1\np[\"b\"] = 2 }")
trap_program(indexing_pair_empty_write "Main() { string, int pair p\np[\"a\"] += 1 }")
reject(indexing_guard_member "P { int X }\nMain() { P [] ps\nPrint(?ps[0].X) }" "'\\?' guards an index such as \\?a\\[i\\]")
reject(indexing_guard_name "Main() { int x = 1\nPrint(?x) }" "'\\?' guards an index such as \\?a\\[i\\]")
reject(indexing_is_valid_value "Main() { int x = 1\nPrint(IsValid(x)) }" "IsValid expects one indexed element, as in IsValid\\(a\\[i\\]\\)")
reject(indexing_guard_runtime_default "P\n{\n    int X\n    P() { X = 1 }\n}\nMain() { P [] ps\nP p = ?ps[0] }" "its default is built at run time")
reject(indexing_pair_reference "Use(int& x) {}\nMain() { string, int pair p\np += \"a\" : 1\nUse(p[\"a\"]) }" "nor a pair value")
reject(indexing_pair_address "Main() { string, int pair p\np += \"a\" : 1\nx : &p[\"a\"] }" "cannot take the address of a dynamic array or pair element")
reject(indexing_pair_key_type "Main() { string, int pair p\np[1] = 2 }" "type mismatch")
reject(indexing_guard_constant "Main() { #int [3] a = Make()\n?a[0] = 1 }\nint [3] Make() { int [3] r\nreturn r }" "cannot modify constant 'a'")
reject(array_member "Main() { int [3] a\nPrint(a.Size) }" "int \\[3\\] has no member 'Size'; an array has Len")
# { ... } literals: the expected type decides between a container's fields,
# a sequence's values, and a pair's key : value entries. Without one, values
# make a dynamic array and entries a pair of the entries' common types.
run_program(collection_literals [=[
Point
{
    int X
    int Y = 2
}
Probe
{
    int Id
    Probe(int id) { Id = id }
    ~Probe() { Print(-Id) }
}
int Sum(int [3] values) { return values[0] + values[1] + values[2] }
string [] Words() { return {"red", "green"} }
Main()
{
    int [] s1 = {5, 1, 2}
    Print(s1[0] + s1[2])
    int queue s2 = {2, 3, 4}
    Print(s2.Front)
    int stack s3 = {2, 3, 4}
    Print(s3.Top)
    string, string pair s4 = {"name" : "Bob", "address" : "Code square 5", "city" : "New York"}
    Print(s4["city"])
    Print(s4.LastKey)
    string pair s5 = {name: "Bob", address: "Code square 5"}
    Print(s5["name"])
    string who = "role"
    string, string pair s6 = {who: "admin"}
    Print(s6["role"])
    int [3] fixed = {7, 8, 9}
    Print(fixed[2])
    Print(Sum({1, 2, 3}))
    Point [] points = {{X: 1}, {X: 4, Y: 5}}
    Print(points[0].Y + points[1].X)
    Point p = {X: 3}
    Print(p.X + p.Y)
    t1 : {5, 1, 2}
    Print(t1.Len)
    t2 : {"name" : "Bob", "address" : "Code square 5"}
    Print(t2["address"])
    t3 : {1, 2.5}
    Print(t3[1])
    t4 : {name: 1, age: 2}
    Print(t4["age"])
    t5 : {1, 3000000000}
    Print(t5[1])
    s1 = {9}
    Print(s1.Len)
    string [] words = Words()
    Print(words[1])
    Probe [] probes = {Probe(1), Probe(2)}
    int [] empty = {}
    Print(empty.Len)
    Print("end")
}
]=] "7\n2\n4\nNew York\ncity\nBob\nadmin\n9\n6\n6\n5\n3\nCode square 5\n2.5\n2\n3000000000\n1\ngreen\n0\nend\n-1\n-2\n")
reject(literal_empty "Main() { x : {} }" "cannot infer the type of an empty literal")
reject(literal_heterogeneous "Main() { x : {1, \"a\"} }" "the elements of this literal have incompatible types, int and string")
reject(literal_heterogeneous_values "Main() { x : {\"a\" : 1, \"b\" : \"c\"} }" "the values of this literal have incompatible types")
reject(literal_mixed "Main() { x : {1, a: 2} }" "a literal cannot mix values and key : value entries")
reject(literal_fixed_count "Main() { int [3] a = {1, 2} }" "a literal of type int \\[3\\] needs exactly 3 elements, got 2")
reject(literal_keyed_array "Main() { int [] a = {\"k\" : 2} }" "lists values, not key : value entries")
reject(literal_values_pair "Main() { string, int pair p = {1, 2} }" "a literal of type string, int pair lists key : value entries")
reject(literal_scalar "Main() { int x = {1} }" "a \\{ ... \\} literal builds a container, array, queue, stack, or pair, not int")
reject(literal_record_values "P { int X }\nMain() { P p = {1, 2} }" "a 'P' literal names its fields")
reject(literal_print "Main() { Print({1}) }" "cannot print int \\[\\] directly")
file(WRITE "${WORK}/property_library.dk" "Person\n{\n    -int Years = 20\n    Show() { Print(Title) }\n}\n@{\n    Age: Years\n    Title: \"person\"\n}\n={\n    Age: Years = value\n}\n")
file(WRITE "${WORK}/property_client.dk" "Kid : Person { int Toys = 1 }\n@{ Title: \"kid\" }\nMain()\n{\n    Kid k()\n    k.Age += 2\n    Print(k.Age)\n    k.Show()\n}\n")
execute_process(COMMAND "${COMPILER}" --library "${WORK}/property_library.dk" -o "${WORK}/property_library.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "property_library: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/property_library.dk" "${WORK}/property_client.dk" -o "${WORK}/property_client.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "property_client: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${CLANG}" "${WORK}/property_library.ll" "${WORK}/property_client.ll" -o "${WORK}/property_client.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "property_client: link failed: ${errors}")
endif()
execute_process(COMMAND "${WORK}/property_client.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual)
if(NOT status EQUAL 0 OR NOT actual STREQUAL "22\nkid\n")
  message(FATAL_ERROR "property_client: exit=${status}, actual=[${actual}]")
endif()
file(WRITE "${WORK}/interface_library.dk" "Animal\n{\n    string Speak() { return \"...\" }\n}\nTalk(Animal& a) { Print(a.Speak()) }\n")
file(WRITE "${WORK}/interface_client.dk" "Cat : Animal\n{\n    string Speak() { return \"meow\" }\n}\nMain()\n{\n    Animal a()\n    Talk(a)\n    Cat c()\n    Talk(c)\n}\n")
execute_process(COMMAND "${COMPILER}" --library "${WORK}/interface_library.dk" -o "${WORK}/interface_library.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "interface_library: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/interface_library.dk" "${WORK}/interface_client.dk" -o "${WORK}/interface_client.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "interface_client: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${CLANG}" "${WORK}/interface_library.ll" "${WORK}/interface_client.ll" -o "${WORK}/interface_client.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "interface_client: link failed: ${errors}")
endif()
execute_process(COMMAND "${WORK}/interface_client.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual)
if(NOT status EQUAL 0 OR NOT actual STREQUAL "...\nmeow\n")
  message(FATAL_ERROR "interface_client: exit=${status}, actual=[${actual}]")
endif()
# An importing module derives from a library container and overrides a
# method the library's own code calls on this.
file(WRITE "${WORK}/override_library.dk" "Animal\n{\n    int Legs = 4\n    string Speak() { return \"...\" }\n    Describe()\n    {\n        Print(Speak())\n        Print(Legs)\n    }\n}\nShow()\n{\n    Animal a()\n    a.Describe()\n}\n")
file(WRITE "${WORK}/override_client.dk" "Cat : Animal\n{\n    string Speak() { return \"meow\" }\n}\nMain()\n{\n    Show()\n    Cat c()\n    c.Describe()\n}\n")
execute_process(COMMAND "${COMPILER}" --library "${WORK}/override_library.dk" -o "${WORK}/override_library.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "override_library: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/override_library.dk" "${WORK}/override_client.dk" -o "${WORK}/override_client.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "override_client: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${CLANG}" "${WORK}/override_library.ll" "${WORK}/override_client.ll" -o "${WORK}/override_client.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "override_client: link failed: ${errors}")
endif()
execute_process(COMMAND "${WORK}/override_client.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual)
if(NOT status EQUAL 0 OR NOT actual STREQUAL "...\n4\nmeow\n4\n")
  message(FATAL_ERROR "override_client: exit=${status}, actual=[${actual}]")
endif()
reject(inheritance_parent_name_member "A { int x }\nB : A { int A }\nMain() {}" "has the name of parent container 'A'")
reject(inheritance_protected_outside "A { -int x }\nB : A { int y }\nMain() { B b()\nPrint(b.x) }" "'x' is a protected member of 'A'")
reject(inheritance_parent_view_outside "A { F() {} }\nB : A { int y }\nMain() { B b()\nb.A.F() }" "'A' is a protected member of 'B'")
reject(inheritance_view_initializer "A { int x }\nB : A { int y\nF() { B b = {A: {x: 1}} } }\nMain() {}" "initialize inherited fields by name")
file(READ "${SOURCE}/Examples/Bootstrap/08_LongIntegers.dk" long_integers)
run_program(long_integers "${long_integers}" "5000000001\n10000000002\n-9223372036854775808\n")
run_program(long_arithmetic [=[
Main() {
 long n = 5000000000
 Print(n + 2)
 Print(2 + n)
 Print(n - 2)
 Print(n * 2)
 Print(n / 2)
 Print(n % 3)
 Print(-n)
 n += 3
 n -= 1
 n *= 2
 n /= 2
 n %= 7
 n++
 n--
 Print(n)
 Print(n == 4)
 Print(5000000000 > 2)
 Print(2 < 5000000000)
 Print(5000000000 != 2)
 Print(true ? 5000000000 | 1)
}
]=] "5000000002\n5000000002\n4999999998\n10000000000\n2500000000\n2\n-5000000000\n4\n1\n1\n1\n1\n5000000000\n")
run_program(long_boundaries [=[
long Identity(long n) { return n }
long Maximum() { return 9223372036854775807 }
Main() {
 Print(2147483648)
 Print(-2147483648)
 Print(-2147483649)
 Print(Maximum())
 long minimum = -9223372036854775808
 Print(minimum)
 Print(Identity(-9223372036854775808))
 long wrapped = Maximum()
 wrapped++
 Print(wrapped)
 wrapped--
 Print(wrapped)
 long widened = -2147483648
 Print(widened)
}
]=] "2147483648\n-2147483648\n-2147483649\n9223372036854775807\n-9223372036854775808\n-9223372036854775808\n-9223372036854775808\n9223372036854775807\n-2147483648\n")
run_program(long_conversions [=[
Increment(int64& n) { n++ }
Increment32(int32& n) { n++ }
Main() {
 int small = 5
 Increment32(small)
 long large = small
 Increment(large)
 Print(large)
 double precise = large
 Print(precise)
 float approximate = large
 Print(approximate)
 Print(large + 0.5)
 int64 deferred
 deferred = 5000000000
 Print(deferred)
 long index = 0
 while index < 2 { Print(index)
 index++ }
}
]=] "7\n7\n7\n7.5\n5000000000\n0\n1\n")
reject(long_overflow "Main() { long n = 9223372036854775808 }" "integer literal out of range")
reject(long_negative_overflow "Main() { long n = -9223372036854775809 }" "integer literal out of range")
reject(long_narrowing "Main() { long n = 1\nint small = n }" "type mismatch")
reject(long_reference_width "F(long& n) {}\nMain() { int n = 1\nF(n) }" "type mismatch")
reject(long_reference_reverse "F(int& n) {}\nMain() { long n = 1\nF(n) }" "type mismatch")
reject(long_float_narrowing "Main() { long n = 1.5 }" "type mismatch")
reject(long_bool "Main() { long n = true }" "type mismatch")
reject(long_compound_narrowing "Main() { int n = 1\nn += 5000000000 }" "type mismatch")
reject(long_constant "Main() { #long n = 1\nn++ }" "cannot modify constant")
file(READ "${SOURCE}/Examples/Bootstrap/09_TypeCasts.dk" casts)
run_program(casts "${casts}" "9\n-10\n0\n1\n3.5\n")
run_program(cast_precedence [=[
Main() {
 double value = -9.99
 Print((int)value)
 Print((int)-0.1)
 Print((int)-0.0)
 Print((int)1.9 * 2)
 Print((int)(1.9 * 2))
 Print((double)(long)7 / 2)
 Print((int)(3 + 4))
 Print((float)1.25)
 Print(true ? (int)2.5 | (int)-2.5)
 Print(false ? (int)2.5 | (int)-2.5)
 Print(false && (bool)(int)(0.0 / 0.0))
}
]=] "-10\n-1\n0\n2\n3\n3.5\n7\n1.25\n2\n-3\n0\n")
run_program(cast_integer_bounds [=[
Main() {
 Print((int)4294967295)
 Print((int)-4294967297)
 Print((long)-2147483648)
 double low = -2147483647.75
 double high = 2147483647.75
 Print((int)low)
 Print((int)high)
 double longLow = -9223372036854775808.0
 Print((long)longLow)
 long wide = 4294967296
 int narrowed = (int32)wide
 Print(narrowed)
 Print((int64)narrowed)
}
]=] "-1\n-1\n-2147483648\n-2147483648\n2147483647\n-9223372036854775808\n0\n0\n")
run_program(cast_bool [=[
Main() {
 Print((bool)0)
 Print((bool)-1)
 Print((bool)0.0)
 Print((bool)-0.1)
 Print((bool)(0.0 / 0.0))
 Print((int)true)
 Print((long)false)
 Print((float)true)
 Print((double)false)
}
]=] "0\n1\n0\n1\n1\n1\n0\n1\n0\n")
reject(cast_void "Main() { Print((void)1) }" "casts currently require")
reject(cast_text "Main() { Print((int)\"12\") }" "casts currently require")
reject(cast_void_result "F() {}\nMain() { Print((int)F()) }" "casts currently require")
reject(cast_reference "F(long& n) {}\nMain() { n : 1\nF((long)n) }" "must be a mutable variable")
reject(cast_no_operand "Main() { Print((int)) }" "expected identifier")
foreach(type IN ITEMS int8 short int long)
  if(type STREQUAL "int8")
    set(minimum "-128")
  elseif(type STREQUAL "short")
    set(minimum "-32768")
  elseif(type STREQUAL "int")
    set(minimum "-2147483648")
  else()
    set(minimum "-9223372036854775808")
  endif()
  foreach(op IN ITEMS / %)
    if(op STREQUAL "/")
      set(operation divide)
    else()
      set(operation remainder)
    endif()
    trap_program(${type}_${operation}_zero
      "${type} F(${type} a, ${type} b) { return a ${op} b }\nMain() { Print(F(7, 0)) }")
    trap_program(${type}_${operation}_overflow
      "${type} F(${type} a, ${type} b) { return a ${op} b }\nMain() { Print(F(${minimum}, -1)) }")
    trap_program(${type}_${operation}_assign_zero
      "F(${type}& a, ${type} b) { a ${op}= b }\nMain() { ${type} n = 7\nF(n, 0) }")
    trap_program(${type}_${operation}_assign_overflow
      "F(${type}& a, ${type} b) { a ${op}= b }\nMain() { ${type} n = ${minimum}\nF(n, -1) }")
  endforeach()
  run_program(${type}_division_boundaries
    "Main() { ${type} n = ${minimum}\nPrint(n / 1)\nPrint(n % 1)\nPrint(n / n)\nPrint(n % n)\n${type} a = -7\nPrint(a / 3)\nPrint(a % 3)\nPrint(a / -3)\nPrint(a % -3)\na /= -1\nPrint(a)\na %= 3\nPrint(a) }"
    "${minimum}\n0\n1\n0\n-2\n-1\n2\n-1\n7\n1\n")
endforeach()
run_program(division_control_flow [=[
int Next(int& n) { n++
return n }
int Divide(int a, int b) { return a / b }
Main() {
 n : 7
 Print(Next(n) / Next(n))
 Print(n)
 Print(false && Divide(1, 0) == 0)
 Print(true || Divide(-2147483648, -1) == 0)
 Print(true ? 42 | Divide(1, 0))
 Print(false ? Divide(1, 0) | 12 / 3)
 Print((12 / 3 == 4) && (10 % 3 == 1))
 Print(true ? 12 / 3 | 10 % 3)
 for int i = 6; i / 2 > 0; i /= 2 { Print(i % 4) }
 long wide = -2147483648
 Print(wide / -1)
 Print(-2147483648 / (long)-1)
 Print(1.0 / 0.0 > 0.0)
}
]=] "0\n9\n0\n1\n42\n4\n1\n4\n2\n3\n2147483648\n2147483648\n1\n")
file(READ "${SOURCE}/Examples/Bootstrap/10_SmallIntegers.dk" small_integers)
run_program(small_integers "${small_integers}" "-128\n302\n-32768\n127\n-1\n-10\n")
run_program(small_integer_operations [=[
int8 Identity(int8 n) { return n }
Change(int8& a, int8& b) { a = 12
b += a }
Forward(int8& n) { Change(n, n) }
Main() {
 int8 a = -128
 int8 b = 127
 Print(-a)
 Print(b + (int8)1)
 Print(a - (int8)1)
 Print((int8)64 * (int8)4)
 Print(a < b)
 Print(a == (short)-128)
 a--
 Print(a)
 a++
 Print(a)
 a = 10
 a *= 12
 a += 10
 Print(a)
 a -= 1
 Print(a)
 Forward(a)
 Print(a)
 short s = -32768
 Print(-s)
 s--
 Print(s)
 s++
 Print(s)
 Print((short)16384 * (short)4)
 Print(b + s)
 Print(b + 1)
 Print(Identity(-128))
 int8 n
 if true { n = 3 } else { n = -4 }
 inferred : n
 inferred++
 Print(inferred)
 Print(true ? n | s)
 Print(false ? n | 128)
 int32 i = n
 int64 l = s
 float f = n
 double d = s
 Print(i)
 Print(l)
 Print(f)
 Print(d)
}
]=] "-128\n-128\n127\n0\n1\n1\n127\n-128\n-126\n-127\n24\n-32768\n32767\n-32768\n0\n-32641\n128\n-128\n4\n3\n128\n3\n-32768\n3\n-32768\n")
run_program(small_integer_casts [=[
Main() {
 Print((int8)128)
 Print((short)65535)
 Print((int8)(long)511)
 Print((int8)(short)-129)
 Print((short)(int8)-128)
 Print((bool)(int8)-128)
 Print((bool)(short)0)
 Print((int8)true)
 Print((short)false)
 Print((float)(int8)-128)
 Print((double)(short)-32768)
 double hi8 = 127.99
 double lo8 = -128.0
 double hi16 = 32767.99
 double lo16 = -32768.0
 Print((int8)hi8)
 Print((int8)lo8)
 Print((short)hi16)
 Print((short)lo16)
}
]=] "-128\n-1\n-1\n127\n-128\n1\n0\n1\n0\n-128\n-32768\n127\n-128\n32767\n-32768\n")
foreach(type IN ITEMS int8 short)
  if(type STREQUAL "int8")
    set(above 128)
    set(below -129)
    set(fraction_below -128.01)
  else()
    set(above 32768)
    set(below -32769)
    set(fraction_below -32768.01)
  endif()
  reject(${type}_literal_high "Main() { ${type} n = ${above} }" "literal out of range")
  reject(${type}_literal_low "Main() { ${type} n = ${below} }" "literal out of range")
  reject(${type}_argument_range "F(${type} n) {}\nMain() { F(${above}) }" "literal out of range")
  reject(${type}_return_range "${type} F() { return ${below} }\nMain() {}" "literal out of range")
  reject(${type}_narrow "Main() { int n = 1\n${type} s = n }" "type mismatch")
  reject(${type}_arithmetic_narrow "Main() { ${type} s = 1\ns = s + 1 }" "type mismatch")
  reject(${type}_reference_mismatch "F(${type}& n) {}\nMain() { int n = 1\nF(n) }" "type mismatch")
  reject(${type}_constant_reference "F(${type}& n) {}\nMain() { #${type} n = 1\nF(n) }" "cannot pass a constant")
  reject(${type}_uninitialized "Main() { ${type} n\nPrint(n) }" "read before assignment")
  trap_program(${type}_cast_high "Main() { Print((${type})${above}.0) }")
  trap_program(${type}_cast_low "Main() { double d = ${fraction_below}\nPrint((${type})d) }")
  trap_program(${type}_cast_nan "Main() { Print((${type})(0.0 / 0.0)) }")
  trap_program(${type}_cast_inf "Main() { Print((${type})(1.0 / 0.0)) }")
endforeach()
reject(short_to_int8 "Main() { short s = 1\nint8 n = s }" "type mismatch")
file(READ "${SOURCE}/Examples/Bootstrap/11_UnsignedIntegers.dk" unsigned_integers)
run_program(unsigned_integers "${unsigned_integers}"
  "0\n4294967295\n6148914691236517205\n1\n4294967294\n-1\n1\n")
foreach(width IN ITEMS 8 16 32 64)
  set(type "uint${width}")
  if(width EQUAL 8)
    set(maximum 255)
    set(above 256)
    set(half 128)
    set(quotient 127)
  elseif(width EQUAL 16)
    set(maximum 65535)
    set(above 65536)
    set(half 32768)
    set(quotient 32767)
  elseif(width EQUAL 32)
    set(maximum 4294967295)
    set(above 4294967296)
    set(half 2147483648)
    set(quotient 2147483647)
  else()
    set(maximum 18446744073709551615)
    set(above 18446744073709551616)
    set(half 9223372036854775808)
    set(quotient 9223372036854775807)
  endif()
  run_program(${type}_operations
    "${type} Maximum() { return ${maximum} }\nChange(${type}& n) { n++\nn -= 1 }\nMain() { #${type} top = Maximum()\n${type} n = top\nPrint(n)\nn++\nPrint(n)\nn--\nPrint(n)\nn *= 2\nPrint(n / (${type})2)\nPrint(n % (${type})2)\nn = top\nPrint(n / (${type})2)\nPrint(n % (${type})2)\nPrint(n > (${type})${half})\nPrint(n >= top)\nPrint(n < (${type})1)\nPrint(n <= top)\nPrint(n == top)\nPrint(n != (${type})0)\nChange(n)\nPrint(n)\nn = ${half}\nPrint(-n)\nPrint(n / top)\nPrint(n % top)\nn /= ${half}\nPrint(n)\nn %= 1\nPrint(n)\nPrint((bool)n)\nPrint((${type})true)\nPrint((${type})false)\nPrint((${type})-1)\nPrint((${type})-0.0) }"
    "${maximum}\n0\n${maximum}\n${quotient}\n0\n${quotient}\n1\n1\n1\n0\n1\n1\n1\n${maximum}\n${half}\n0\n${half}\n1\n0\n0\n1\n0\n${maximum}\n0\n")
  reject(${type}_literal_overflow "Main() { ${type} n = ${above} }" "integer literal out of range")
  reject(${type}_negative_literal "Main() { ${type} n = -1 }" "integer literal out of range")
  reject(${type}_signed_assignment "Main() { int n = 1\n${type} u = n }" "type mismatch")
  reject(${type}_signed_reference "F(${type}& n) {}\nMain() { int${width} n = 1\nF(n) }" "type mismatch")
  reject(${type}_constant_reference "F(${type}& n) {}\nMain() { #${type} n = 1\nF(n) }" "cannot pass a constant")
  reject(${type}_uninitialized "Main() { ${type} n\nPrint(n) }" "read before assignment")
  reject(${type}_negative_return "${type} F() { return -1 }\nMain() {}" "integer literal out of range")
  reject(${type}_overflow_argument "F(${type} n) {}\nMain() { F(${above}) }" "integer literal out of range")
  foreach(op IN ITEMS / %)
    if(op STREQUAL "/")
      set(operation divide)
    else()
      set(operation remainder)
    endif()
    trap_program(${type}_${operation}_zero
      "${type} F(${type} a, ${type} b) { return a ${op} b }\nMain() { Print(F(7, 0)) }")
    trap_program(${type}_${operation}_assign_zero
      "F(${type}& a, ${type} b) { a ${op}= b }\nMain() { ${type} n = 7\nF(n, 0) }")
  endforeach()
  trap_program(${type}_cast_upper "Main() { double d = ${above}.0\nPrint((${type})d) }")
  trap_program(${type}_cast_negative "Main() { Print((${type})-0.01) }")
  trap_program(${type}_cast_nan "Main() { Print((${type})(0.0 / 0.0)) }")
  trap_program(${type}_cast_infinity "Main() { Print((${type})(1.0 / 0.0)) }")
endforeach()
run_program(unsigned_conversions [=[
Alias(byte& b, uint& u) { b++
u++ }
Forward(uint8& b, uint32& u) { Alias(b, u) }
uint64 Recurse(uint64 n) { if n == (uint64)0 { return 1 }
return Recurse(n - (uint64)1) * (uint64)2 }
Main() {
 byte b = 255
 uint u = 4294967295
 Forward(b, u)
 Print(b)
 Print(u)
 b = 255
 uint16 s = b
 uint32 i = s
 uint64 l = i
 Print(s)
 Print(i)
 Print(l)
 short ss = b
 int si = s
 long sl = i
 Print(ss)
 Print(si)
 Print(sl)
 Print((long)(uint32)4294967295)
 Print((uint64)(int8)-1)
 Print((int8)(uint8)255)
 Print((short)(uint16)65535)
 Print((int)(uint32)4294967295)
 Print((long)(uint64)18446744073709551615)
 Print((uint8)(uint64)18446744073709551615)
 Print((uint16)(long)-1)
 Print((int8)(uint16)256)
 Print(18446744073709551615)
 Print(-0009223372036854775808)
 Print(-0002147483648)
 Print(Recurse(4))
 Print((float)(uint32)4294967295 > 0.0)
 Print((double)(uint64)18446744073709551615 > 0.0)
 Print((uint8)255.99)
 Print((uint16)65535.99)
 double limit32 = 4294967295.99
 double limit64 = 18446744073709549568.0
 Print((uint32)limit32)
 Print((uint64)limit64)
 double power = 9223372036854775808.0
 Print((uint64)power)
}
]=] "0\n0\n255\n255\n255\n255\n255\n255\n4294967295\n18446744073709551615\n-1\n-1\n-1\n-1\n255\n65535\n0\n18446744073709551615\n-9223372036854775808\n-2147483648\n16\n1\n1\n255\n65535\n4294967295\n18446744073709549568\n9223372036854775808\n")
run_program(mixed_integers [=[
Main() {
 uint8 a = 255
 int8 b = -128
 Print(a + b)
 Print(b + a)
 Print(a > b)
 Print(b < a)
 Print(true ? a | b)
 Print(false ? a | b)
 uint16 c = 65535
 short d = -32768
 Print(c + d)
 Print(d + c)
 uint32 e = 4294967295
 int f = -2147483648
 Print(e + f)
 Print(f + e)
 Print(e > f)
 Print(f > e)
 Print(e == f)
 Print(e != f)
 Print(e + 1)
 Print(1 + e)
 Print(e / -1)
 Print(e % -2)
 uint64 huge = 18446744073709551615
 Print(false && huge / (uint64)0 == (uint64)0)
 Print(true ? huge / (uint64)3 | huge / (uint64)0)
 Print((huge / (uint64)3 > (uint64)0) && (huge % (uint64)2 == (uint64)1))
}
]=] "127\n127\n1\n1\n255\n-128\n32767\n32767\n2147483647\n2147483647\n1\n0\n0\n1\n4294967296\n4294967296\n-4294967295\n1\n0\n6148914691236517205\n1\n")
reject(uint64_mixed "Main() { uint64 n = 1\nPrint(n + 1) }" "explicit cast")
reject(uint64_mixed_reverse "Main() { uint64 n = 1\nPrint(-1 < n) }" "explicit cast")
reject(uint64_conditional "Main() { uint64 n = 1\nPrint(true ? n | -1) }" "explicit cast")
reject(uint64_to_long "Main() { uint64 n = 1\nlong s = n }" "type mismatch")
reject(uint32_to_int "Main() { uint32 n = 1\nint s = n }" "type mismatch")
reject(unsigned_narrow "Main() { uint64 n = 1\nuint32 s = n }" "type mismatch")
reject(uint64_literal_overflow_inferred "Main() { n : 18446744073709551616 }" "integer literal out of range")
reject(negative_literal_overflow_inferred "Main() { Print(-9223372036854775809) }" "integer literal out of range")
file(READ "${SOURCE}/Examples/Bootstrap/12_IntegerLiterals.dk" integer_literals)
run_program(integer_literals "${integer_literals}"
  "165\n16746496\n-128\n18446744073709551615\n57005\n10\n255\n")
run_program(radix_boundaries [=[
Small(int8& n) { n++ }
Large(uint64& n) { n-- }
Main() {
 int8 a = -0b10000000
 short b = -0x8000
 int c = -0x80000000
 long d = -0x8000000000000000
 Print(a)
 Print(b)
 Print(c)
 Print(d)
 uint8 e = 0xFF
 uint16 f = 0xFFFF
 uint32 g = 0xFFFFFFFF
 uint64 h = 0xFFFFFFFFFFFFFFFF
 Print(e)
 Print(f)
 Print(g)
 Print(h)
 Print(0x7FFFFFFF)
 Print(0x80000000)
 Print(0x7FFFFFFFFFFFFFFF)
 Print(0x8000000000000000)
 Print(0b1111111111111111111111111111111111111111111111111111111111111111)
 Print(-0b1000000000000000000000000000000000000000000000000000000000000000)
 Print(0x0000000000000000000000000000000000000000FF)
 Print(-0X00008000000000000000)
 int8 small = -0x80
 Small(small)
 Print(small)
 huge : 0xFFFFFFFFFFFFFFFF
 Large(huge)
 Print(huge)
 #byte constant = 0b11111111
 Print(constant)
 e = true ? 0xFE | 0b1
 Print(e)
 e += 0x1
 Print(e)
 double number = 0xFF
 Print(number)
 Print((int8)0xFF)
 Print((bool)0b0)
}
]=] "-128\n-32768\n-2147483648\n-9223372036854775808\n255\n65535\n4294967295\n18446744073709551615\n2147483647\n2147483648\n9223372036854775807\n9223372036854775808\n18446744073709551615\n-9223372036854775808\n255\n-9223372036854775808\n-127\n18446744073709551614\n255\n254\n255\n255\n-1\n0\n")
run_program(radix_lexing [=[
Main() {
 Print(0x1e+2)
 Print(0x1E-2)
 Print(0xBEEF)
 Print(0xdead)
 Print(0b101+0B11)
 Print(0x10*0b10)
 Print(012)
 Print(1e2)
 Print(1.25e-2)
 Print(0xA/* comment */+0xB)
 Print(true ? 0xE | 0xF)
}
]=] "32\n28\n48879\n57005\n8\n32\n12\n100\n0.0125\n21\n14\n")
foreach(literal IN ITEMS 0x 0X 0b 0B)
  reject(radix_empty_${literal} "Main() { Print(${literal}) }" "requires digits")
endforeach()
foreach(literal IN ITEMS 0xG 0x1G 0xFFu 0b2 0b102 0b1e3 0b10f 0x_1 0b1_0 0x1_0)
  reject(radix_invalid_${literal} "Main() { Print(${literal}) }" "invalid integer literal")
endforeach()
reject(radix_hex_overflow "Main() { Print(0x10000000000000000) }" "integer literal out of range")
reject(radix_binary_overflow "Main() { Print(0b10000000000000000000000000000000000000000000000000000000000000000) }" "integer literal out of range")
reject(radix_negative_overflow "Main() { Print(-0x8000000000000001) }" "integer literal out of range")
reject(radix_unsigned_negative "Main() { uint n = -0x1 }" "integer literal out of range")
reject(radix_byte_overflow "Main() { byte n = 0x100 }" "integer literal out of range")
reject(radix_signed_byte_overflow "Main() { int8 n = 0x80 }" "integer literal out of range")
reject(radix_signed_byte_underflow "Main() { int8 n = -0x81 }" "integer literal out of range")
reject(radix_signed_long_overflow "Main() { long n = 0x8000000000000000 }" "integer literal out of range")
reject(radix_int_overflow "Main() { int n = 0x80000000 }" "type mismatch")
file(READ "${SOURCE}/Examples/Bootstrap/13_Bitwise.dk" bitwise)
run_program(bitwise "${bitwise}" "5\n250\n2\n-4\n1\n3\n6\n")
run_program(bitwise_widths [=[
Main() {
 Print(~(int8)0)
 Print(~(short)0)
 Print(~0)
 Print(~(long)0)
 Print(~(byte)0)
 Print(~(uint16)0)
 Print(~(uint)0)
 Print(~(uint64)0)
 Print((int8)64 << 1)
 Print((byte)128 >> 7)
 Print((short)-32768 >> 15)
 Print((uint16)32768 >> 15)
 Print((long)1 << 63)
 Print((uint64)1 << 63)
 Print((uint64)0x8000000000000000 >> 63)
 Print((byte)1 << (uint64)7)
 Print(1 << (byte)3)
 Print((int8)-1 & (byte)255)
 Print((uint64)1 | (uint64)2)
 byte b = 255
 b &= 3
 b |= 4
 b ^= 2
 Print(b)
 long s = -8
 s >>= 1
 s <<= 2
 Print(s)
 b <<= (uint64)7
 Print(b)
 b >>= (long)7
 Print(b)
 int n = 0
 n++
 n--
 Print(n)
}
]=] "-1\n-1\n-1\n-1\n255\n65535\n4294967295\n18446744073709551615\n-128\n1\n-1\n1\n-9223372036854775808\n9223372036854775808\n1\n128\n8\n255\n3\n5\n-16\n128\n1\n0\n")
run_program(bitwise_precedence [=[
int Mark(int& n, int value) { n = n * 10 + value
return value }
Main() {
 Print(1 | 2 ^ 3 & 6)
 Print(1 << 2 + 1)
 Print(16 >> 1 >> 1)
 Print(~1 + 3)
 Print((byte)~(byte)0)
 Print(true ? false ? (1 | 2) | 8 | 16)
 Print(true ? (false ? 1 | 2 | 4) | 8)
 Print(false ? 1 | true ? 2 | 4)
 Print((true ? 1 | 2) | 4)
 int n = 0
 Print(Mark(n, 1) | Mark(n, 2))
 Print(n)
 Print(true ? 7 | (1 << -1))
 Print(false && ((1 << 32) == 0))
 int count = 0
 byte flags = 3
 flags <<= Mark(count, 1)
 Print(flags)
 Print(count)
 Print(true ? Mark(count, 2) | Mark(count, 3))
 Print(count)
 Print(true ? Mark(count, 1 | 2) | 0)
 Print(count)
}
]=] "1\n8\n4\n1\n255\n8\n6\n2\n5\n3\n12\n7\n0\n6\n1\n2\n12\n3\n123\n")
reject(bitwise_equality_precedence "Main() { Print(1 & 3 == 3) }" "require integer operands")
reject(bitwise_relational_precedence "Main() { Print(2 | 1 < 2) }" "require integer operands")
foreach(op IN ITEMS "&" "|" "^" "<<" ">>")
  string(MAKE_C_IDENTIFIER "${op}" operator_id)
  reject(bitwise_float_${operator_id} "Main() { Print(1.0 ${op} 1) }" "require integer operands")
  reject(bitwise_bool_${operator_id} "Main() { Print(1 ${op} true) }" "require integer operands")
endforeach()
reject(bitwise_not_bool "Main() { Print(~true) }" "require integer operands")
reject(bitwise_not_text "Main() { Print(~\"text\") }" "require integer operands")
reject(bitwise_mixed_range "Main() { Print((uint64)1 | 1) }" "no common integer type")
reject(bitwise_constant "Main() { #int n = 1\nn |= 2 }" "cannot modify constant")
reject(bitwise_uninitialized "Main() { int n\nn <<= 1 }" "read before assignment")
reject(bitwise_float_assign "Main() { float n = 1.0\nn &= 1 }" "require integer operands")
reject(bitwise_count_float "Main() { int n = 1\nn <<= 1.0 }" "require integer operands")
reject(bitwise_narrow_assign "Main() { byte n = 1\nn |= 256 }" "out of range")
foreach(op IN ITEMS "<<" ">>")
  string(MAKE_C_IDENTIFIER "${op}" operator_id)
  trap_program(shift_negative_${operator_id} "Main() { Print(1 ${op} -1) }")
  trap_program(shift_width_${operator_id} "Main() { Print(1 ${op} 32) }")
  trap_program(shift_small_${operator_id} "Main() { Print((byte)1 ${op} 8) }")
  trap_program(shift_large_${operator_id} "Main() { Print((byte)1 ${op} (uint64)256) }")
  trap_program(shift_long_${operator_id} "Main() { Print((long)1 ${op} 64) }")
  trap_program(shift_assign_${operator_id} "Main() { byte n = 1\nn ${op}= -1\nPrint(n) }")
endforeach()
file(READ "${SOURCE}/Examples/Bootstrap/19_Enums.dk" enums)
run_program(enum_example "${enums}"
  "Sunday\n1\n10\nMonday\n1\n3\n1\nTom\nBob and Thomas\nDaniel\n3\nPlay\nWednesday\n9\n0\nBob\nTom\nDan\n6\nSunday\nFriday\n")
# Runtime member indices decay through the value tables.
run_program(enum_runtime "Color : string #@{ Red, Green: \"verde\" }
Tag : name #@{ A: \"alpha\" }
Level : i3 #@{ Low: -5, Mid, High: 8388607 }
Holder { Level level }
Level Pick(int n) { return n == 0 ? Level.Low | Level.High }
Main() {
  Color c = Color.Green
  Print(c)
  string s = c
  Print(s)
  Print(c + \"!\")
  name n = Tag.A
  Print(n)
  Holder h
  h.level = Pick(1)
  Print(h.level)
  Print(h.level == 8388607)
  Print(Level.Mid)
  Print(Level.Mid + 0)
  long total = Pick(0)
  Print(total)
  int i = 0
  while i < 2 {
    Print(Pick(i))
    i++
  }
  Print((int)Pick(1) / 2)
}" "Green\nverde\nverde!\nalpha\nHigh\n1\nMid\n-4\n-5\nLow\nHigh\n4194303\n")
# Values may be constant expressions of literals and members, in any order.
run_program(enum_value_expressions "Flags : int #@{ None, Read: 1 << 0, Write: 1 << 1, All: Read | Write | Exec, Exec: 1 << 2 }
Wide : uint64 #@{ Top: 18446744073709551615, Half: Top / 2, Mask: ~0 & 255 }
Signed : int8 #@{ Low: -128, Quotient: -7 / 2, Rest: -7 % 2, Shifted: -8 >> 1 }
Steps : float #@{ A: 1.5, B, C: B * 2.0, D: -A, E: 3 }
Greeting : string #@{ Hi, There: Hi + \" there\", Again: Greeting.There + \"!\" }
Derived : int #@{ First: Flags.All * 10, Next }
Main() {
  Print(Flags.All + 0)
  Print(Wide.Half + (uint64)0)
  Print(Wide.Mask + (uint64)0)
  Print(Signed.Quotient + 0)
  Print(Signed.Rest + 0)
  Print(Signed.Shifted + 0)
  Print(Steps.C + 0.0)
  Print(Steps.D + 0.0)
  Print(Steps.E + 0.0)
  string s = Greeting.Again
  Print(s)
  Print(Derived.Next + 0)
}" "7
9223372036854775807
255
-3
-1
-4
4
-1.5
3
Hi there!
71
")
# (E)x finds the first member holding x; Name and Value read a member back.
run_program(enum_conversions "Day : byte #@{ Sunday, Monday, Tuesday, Again: 1 }
Color : string #@{ Red: \"#ff0000\", Green }
Half : double #@{ Zero, One, Two }
Day Parse(int n) { return (Day)n }
Main() {
  int n = 2
  d : (Day)n
  Print(d)
  Print(d.Name)
  Print(d.Value)
  Print(Day.Monday.Name + (name)\"!\")
  Print(Parse(1))
  long wide = 1
  Print((Day)wide)
  Print((Day)Day.Again)
  Print(IsValid((Day)n))
  Print(IsValid((Day)9))
  Print((Color)\"#ff0000\")
  name green = (name)\"Green\"
  Print((Color)green)
  Print(IsValid((Color)green))
  Print((Half)0.5)
  Print((Half)1)
  Print(IsValid((Half)0.25))
  Print(Color.Red.Value)
  Switch ((Day)n) {
    case (Day)2:
      Print(\"tuesday\")
      break
    default:
      break
  }
}" "Tuesday
Tuesday
2
Monday!
Monday
Monday
Again
1
0
Red
Green
1
One
Two
0
#ff0000
tuesday
")
# Enums in static containers are named by their containers, so distinct containers can reuse an enum name.
run_program(enum_static_container "Game #{
  Mode : int #@{ Menu, Play: 10, Pause, Quit }
  Mode Start() { return Mode.Play }
  Inner #{
    Speed : float #@{ Slow: 0.5, Fast: Slow * 4.0 }
  }
}
Mode : int #@{ Other }
Holder { Game.Mode Current = Game.Mode.Pause }
Main() {
  Print(Game.Start())
  Print(Game.Mode.Quit + 0)
  Game.Mode m = Game.Mode.Pause
  Print(m.Name)
  Print((Game.Mode)11)
  Print(Game.Inner.Speed.Fast + 0.0)
  Holder h
  Print(h.Current)
  Print(Mode.Other)
}" "Play
12
Pause
Pause
2
Pause
Other
")
# `for item : E` visits members in declaration order; `-item` reverses and
# `i, item` numbers them.
run_program(enum_loops "Items : string #@{ Sword, Shield: \"Round shield\", Potion }
Game #{
  Mode : int #@{ Menu, Play: 10, Pause }
  int Total() {
    int sum = 0
    for m : Mode
      sum += m
    return sum
  }
}
One : byte #@{ Only }
Main() {
  for item : Items
    Print(item)
  for -item : Items {
    string text = item
    Print(text)
  }
  for i, m : Game.Mode {
    if m == Game.Mode.Play
      continue
    Print(i)
    Print(m.Name)
  }
  for m : Game.Mode {
    if m.Value > 5
      break
    Print(m)
  }
  Print(Game.Total())
  int count = 0
  for a : One |
    b : Items {
    count++
  }
  Print(count)
  func int() last = null
  for m : Game.Mode
    last = @ int() { return m.Value }
  Print(last())
}" "Sword\nShield\nPotion\nPotion\nRound shield\nSword\n0\nMenu\n2\nPause\nMenu\n21\n3\n11\n")
# Count is the number of members; Min and Max are the members holding the
# smallest and largest values, the first declared on a tie.
run_program(enum_count_min_max "Day : byte #@{ Mon, Tue, Wed, Thu, Fri }
Signed : int #@{ A: 5, B: -20, C: 30, D: -20 }
Wide : uint64 #@{ Small: 3, Huge: 18446744073709551615 }
Steps : double #@{ X: 1.5, Y: -0.25, Z: 9.0 }
Words : string #@{ Hello, World }
Game #{ Mode : int #@{ Menu, Play } }
Odd : int #@{ Count: 99, Max: 1 }
Holder { int Days = Day.Count }
Main() {
  Print(Day.Count)
  Print(Day.Min)
  Print(Day.Max)
  Print(Signed.Min)
  Print(Signed.Max + 0)
  Print(Wide.Max)
  Print(Steps.Min)
  Print(Steps.Max)
  Print(Words.Count)
  Print(Game.Mode.Count)
  Print(Odd.Count + 0)
  Print(Odd.Max)
  long total = Day.Count * 10
  Print(total)
  Holder h
  Print(h.Days)
  int n = 5
  Switch (n) {
    case Day.Count:
      Print(\"five\")
      break
    default:
      break
  }
}" "5\nMon\nFri\nB\n30\nHuge\nY\nZ\n2\n2\n99\nMax\n50\n5\nfive\n")
reject(enum_text_max "W : string #@{ A }\nMain() { Print(W.Max) }" "have no order, so it has no Max")
reject(enum_empty_min "W : int #@{ }\nMain() { Print(W.Min) }" "has no members")
reject(enum_count_constant "W : int #@{ A }\nMain() { W.Count = 2 }" "is a constant")
reject(enum_loop_constant "E : int #@{ A }\nMain() {\nfor e : E\ne = E.A\n}" "cannot modify constant 'e'")
reject(enum_loop_shadowed "E : int #@{ A }\nMain() {\nint E = 1\nfor e : E\nPrint(e)\n}" "pair, grid, or enum")
# A native function takes and returns an enum as its underlying value.
run_program(enum_native_values "Level : int #@{ Low: -5, High: 5 }
extern \"C\" Level abs(Level value)
Main() {
  Print(abs(Level.Low))
  Print(abs(Level.High))
}" "High\nHigh\n")
# file: a move-only handle that closes itself when it dies.
file(REMOVE "${WORK}/file_round_trip.txt" "${WORK}/file_numbers.bin")
run_program(file_round_trip "Log { file Output }
bool Save(string path, string text) {
  file f
  if !f.Create(path) { return false }
  f.Write(text)
  return true
}
file OpenFor(string path) {
  file f
  f.Open(path)
  return f
}
long CountBytes(file& f) {
  uint8 [4] chunk
  long total = 0
  long n = f.Read(chunk)
  while n > 0 {
    total += n
    n = f.Read(chunk)
  }
  return total
}
Main() {
  string path = \"${WORK}/file_round_trip.txt\"
  Print(Save(path, \"héllo duck\"))
  file f
  Print(f.IsOpen)
  Print(f.Open(path))
  Print(f.ReadText() == \"héllo duck\")
  f.Close()
  Print(f.IsOpen)
  Print(f.Open(\"${WORK}/missing.txt\"))
  Print(f.ReadText() == \"\")
  Print(f.Append((name)path))
  f.Write((name)\"!\")
  f.Close()
  g : OpenFor(path)
  Print(CountBytes(g))
  Log log
  log.Output.Create(\"${WORK}/file_numbers.bin\")
  int [3] numbers = {1, 2, 300}
  Print(log.Output.Write(numbers))
  uint8 [2] raw
  raw[0] = 65
  raw[1] = 66
  Print(log.Output.Write(&raw[0], 2))
  log.Output.Close()
  file back
  back.Open(\"${WORK}/file_numbers.bin\")
  int [2] first
  Print(back.Read(first))
  Print(first[1])
  int third = 0
  Print(back.Read(third))
  Print(third)
  uint8 [8] rest
  Print(back.Read(&rest[0], 8))
  Print(back.Read(rest))
}" "1
0
1
1
0
0
1
1
12
3
2
2
2
1
300
2
0
")
reject(file_copy "Main() { file a\nfile b = a }" "a file is move-only")
reject(file_by_value "F(file f) {}\nMain() {}" "must take its file by reference")
reject(file_unknown_method "Main() { file f\nf.Seek(1) }" "file has no method 'Seek'")
reject(file_unknown_member "Main() { file f\nPrint(f.Size) }" "file has no member 'Size'")
reject(file_static "S #{ file F }\nMain() {}" "static fields of type file")
reject(file_open_number "Main() { file f\nf.Open(5) }" "Open requires a string or name")
reject(file_read_text "Main() { file f\nstring s = \"\"\nf.Read(s) }" "fixed array of numbers")
reject(file_raw_needs_pointer "Main() { file f\nfloat [2] a\nf.Read(a, 2) }" "requires a raw pointer")
reject(file_temporary "file Make() { file f\nreturn f }\nMain() { Make().Close() }" "store the file in a variable")
file(READ "${SOURCE}/Examples/Bootstrap/31_Files.dk" files_example)
run_program(file_example "${files_example}" "first
second

13
0
0
")
# `file` stays an ordinary name wherever a type cannot be.
run_program(file_as_name "Main() {
  void* file = null
  Print(file == null)
}" "1\n")
file(READ "${SOURCE}/Examples/Bootstrap/32_Folders.dk" folders_example)
run_program(folder_example "${folders_example}" "1
1
0
notes.txt
0
1
0
")
reject(file_static_unknown "Main() { file.Copy(\"a\") }" "file has no function 'Copy'")
reject(file_static_arguments "Main() { file.Remove(\"a\", \"b\") }" "wrong argument count for 'Remove'")
reject(file_static_number "Main() { file.List(5) }" "List requires a string or name")
# A local called file is not the type: file.Remove is then a call on it.
reject(file_static_local "Main() {
  void* file = null
  file.Remove(\"a\")
}" "file")
# An imported enum is usable, including as a parameter, but not extensible.
file(WRITE "${WORK}/enum_library.dk" "Shade : int #@{ Dark, Light }\nint Code(Shade s) { return s * 10 }\n")
file(WRITE "${WORK}/enum_client.dk" "Main() {\n  Print(Shade.Light)\n  Print(Code(Shade.Light))\n}\n")
execute_process(COMMAND "${COMPILER}" --library "${WORK}/enum_library.dk" -o "${WORK}/enum_library.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "enum_library: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/enum_library.dk" "${WORK}/enum_client.dk" -o "${WORK}/enum_client.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "enum_client: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${CLANG}" "${WORK}/enum_library.ll" "${WORK}/enum_client.ll" -o "${WORK}/enum_client.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
execute_process(COMMAND "${WORK}/enum_client.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual)
string(REPLACE "\r\n" "\n" actual "${actual}")
if(NOT status EQUAL 0 OR NOT actual STREQUAL "Light\n10\n")
  message(FATAL_ERROR "enum_client: exit=${status}, actual=[${actual}]")
endif()
file(WRITE "${WORK}/enum_import_extension.dk" "Shade #@{ Dim }\nMain() {}\n")
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/enum_library.dk" "${WORK}/enum_import_extension.dk" -o "${WORK}/enum_import_extension.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(status EQUAL 0 OR NOT errors MATCHES "cannot extend imported enum")
  message(FATAL_ERROR "enum_import_extension: expected rejection, got ${status}: ${errors}")
endif()
reject(enum_untyped "E #@{ A }\nMain() {}" "requires an underlying type")
reject(enum_void_extension "E : int #@{ A }\nE : void #@{ B }\nMain() {}" "enum underlying type cannot be void")
reject(enum_type_conflict "E : int #@{ A }\nE : byte #@{ B }\nMain() {}" "declared as int")
reject(enum_chained "E : int #@{ A }\nE #@{ B }\nMain() {}" "enum blocks cannot be chained")
reject(enum_duplicate "E : int #@{ A, A }\nMain() {}" "duplicate member 'A'")
reject(enum_unknown_member "E : int #@{ A }\nMain() { Print(E.B) }" "unknown member 'B'")
reject(enum_implicit_range "E : byte #@{ A: 255, B }\nMain() {}" "implicit value 256")
reject(enum_explicit_range "E : int8 #@{ A: -129 }\nMain() {}" "out of range")
reject(enum_assign_member "E : int #@{ A }\nMain() { E.A = 1 }" "is a constant")
reject(enum_from_integer "E : int #@{ A }\nMain() { E e = 0 }" "type mismatch")
reject(enum_compound "E : int #@{ A }\nMain() { E e = E.A\ne += 1 }" "type mismatch")
reject(enum_text_value "E : string #@{ A: 1 }\nMain() {}" "requires a string value")
reject(enum_integer_value "E : int #@{ A: \"x\" }\nMain() {}" "requires an integer value")
reject(enum_float_value "E : float #@{ A: \"x\" }\nMain() {}" "requires a decimal number value")
reject(enum_real_in_integer "E : int #@{ A: 1.5 }\nMain() {}" "requires an integer value, not a decimal number")
reject(enum_value_cycle "E : int #@{ A: B, B: A + 1 }\nMain() {}" "depends on its own value")
reject(enum_value_unknown "E : int #@{ A: Missing }\nMain() {}" "unknown name 'Missing'")
reject(enum_value_unknown_member "E : int #@{ A }\nF : int #@{ B: E.Z }\nMain() {}" "unknown member 'Z' in enum 'E'")
reject(enum_value_call "int Seven() { return 7 }\nE : int #@{ A: Seven() }\nMain() {}" "constant expression")
reject(enum_value_divide_zero "E : int #@{ A: 1 / 0 }\nMain() {}" "division by zero")
reject(enum_value_range "E : byte #@{ A: 200 + 100 }\nMain() {}" "out of range for uint8")
reject(enum_value_text_operator "E : string #@{ A: \"a\" - \"b\" }\nMain() {}" "joined with")
reject(enum_cast_literal "E : int #@{ A, B }\nMain() { E e = (E)5 }" "no member of enum 'E' has this value")
reject(enum_cast_text_literal "E : string #@{ A }\nMain() { E e = (E)\"B\" }" "no member of enum 'E' has this value")
reject(enum_cast_kind "E : int #@{ A }\nMain() { string s = \"A\"\nE e = (E)s }" "cannot convert string to enum 'E'")
reject(enum_cast_float_to_integer "E : int #@{ A }\nMain() { float f = 1.0\nE e = (E)f }" "cannot convert float")
reject(enum_cast_mixed_sign "E : uint64 #@{ A }\nMain() { long n = 0\nE e = (E)n }" "cannot compare long")
reject(enum_name_readonly "E : int #@{ A }\nMain() { E e = E.A\ne.Name = (name)\"B\" }" "read-only")
reject(enum_nested_instance "C { E : int #@{ A } }\nMain() {}" "instance body")
reject(enum_nested_outside "S #{ E : int #@{ A } }\nMain() { Print(E.A) }" "unknown variable .E.")
reject(enum_bool "E : bool #@{ A }\nMain() {}" "underlying type must be")
trap_program(enum_cast_trap "E : int #@{ A, B }\nMain() {\n  int n = 2\n  E e = (E)n\n  Print(e)\n}")
trap_program(enum_native_result_trap "E : int #@{ Low: -5 }\nextern \"C\" E abs(E value)\nMain() {\n  Print(abs(E.Low))\n}")
reject(enum_container_clash "E { int x }\nE : int #@{ A }\nMain() {}" "duplicate type name")
reject(enum_separator "E : int #@{ A B }\nMain() {}" "between enum members")
reject(enum_native "E : byte #@{ A }\nextern \"C\" F(E e)\nMain() {}" "native parameter")
reject(enum_native_text "E : string #@{ A }\nextern \"C\" E F()\nMain() {}" "native return")
file(READ "${SOURCE}/Examples/Bootstrap/20_TypeLimits.dk" limits)
run_program(type_limits_example "${limits}"
  "2147483647\n-2147483648\n255\n8388607\n340282366920938463463374607431768211455\n2147483647\n1\n")
# Collection examples, each checked against its EXPECT comment.
file(READ "${SOURCE}/Examples/Bootstrap/21_Arrays.dk" arrays_example)
run_program(arrays_example "${arrays_example}" "5\n18\n3.6\n4\n9\n64\n3\nAda|Grace|\n3\n")
file(READ "${SOURCE}/Examples/Bootstrap/22_QueuesStacksPairs.dk" queues_example)
run_program(queues_example "${queues_example}" "1\n0\n0\n3\n1\n2\n3\n10\n7\n2\nBob\n")
file(READ "${SOURCE}/Examples/Bootstrap/23_BoundsChecks.dk" bounds_example)
run_program(bounds_example "${bounds_example}" "1\n0\n40\n0\n12\n0\n0\n|\n0\n1\n")
file(READ "${SOURCE}/Examples/Bootstrap/24_CollectionMutations.dk" mutations_example)
run_program(mutations_example "${mutations_example}" "0\n1\n2\n3\nwrite\n2\n1\n15\n0\n0\n1\n2\n0\n")
file(READ "${SOURCE}/Examples/Bootstrap/25_GridsAndTables.dk" grids_example)
run_program(grids_example "${grids_example}" "12\n3\n4\n20\n1\n4\n6\n4\n1\n5\n3\n4\n...\n###\n...\n2\n")
file(READ "${SOURCE}/Examples/Collections/01_ArrayMutation.dk" array_mutation_design)
run_program(array_mutation_design "${array_mutation_design}" "3\n9\n2\n")
file(READ "${SOURCE}/Examples/Collections/02_BoundsChecks.dk" bounds_design)
run_program(bounds_design "${bounds_design}" "10\n")
file(READ "${SOURCE}/Examples/Collections/03_Maps.dk" maps_design)
run_program(maps_design "${maps_design}" "Bob\nTom\n")
run_program(type_limits "Main() {
  Print(int8.Min)
  Print(short.Max)
  Print(uint.Min)
  Print(uint64.Max)
  Print(long.Min)
  Print(i9.Min)
  Print(u9.Max)
  Print(u64.Max)
  Print((int.Max))
  x : uint16.Max
  Print(x)
  Print(double.Min == -double.Max)
}" "-128\n32767\n0\n18446744073709551615\n-9223372036854775808\n-2361183241434822606848\n4722366482869645213695\n13407807929942597099574024998205846127479365820592393377723561443721764030073546976801874298166903427690031858186486050853753882811946569946433649006084095\n2147483647\n65535\n1\n")
reject(type_limit_member "Main() { Print(int.Size) }" "has no member 'Size'")
reject(type_limit_bool "Main() { Print(bool.Max) }" "has no Min or Max")
reject(type_limit_big "Main() { Print(big.Max) }" "unbounded")
reject(type_limit_narrow "Main() { byte b = int.Max }" "type mismatch")
reject(type_limit_assign "Main() { int.Max = 1 }" "mutable variable")
# Forward and reverse iteration.
file(READ "${SOURCE}/Examples/Bootstrap/26_Iteration.dk" iteration_example)
run_program(iteration_example "${iteration_example}" "40\n30\n20\n10\n3\nAda\n37\nAlan\n42\n10\n30\n")
run_program(iteration_orders "Main() {
  int [3] fixed = {1, 2, 3}
  for x : fixed
    Print(x)
  for -x : fixed
    Print(x)
  int [] empty
  for x : empty
    Print(x)
  for -x : empty
    Print(x)
  int stack s = {7, 8}
  for x : s
    Print(x)
  for -x : s
    Print(x)
  int [-][-] g
  g[-1][5] = 3
  g[2][0] = 4
  for k, v : g
    Print(k[0] + k[1] + v)
}" "1\n2\n3\n3\n2\n1\n7\n8\n8\n7\n7\n6\n")
# A queue that has wrapped around its ring buffer is still visited front to back.
run_program(iteration_queue_ring "Main() {
  int queue q = {1, 2, 3, 4}
  q--
  q--
  q += 5
  q += 6
  for x : q
    Print(x)
  for -x : q
    Print(x)
}" "3\n4\n5\n6\n6\n5\n4\n3\n")
run_program(iteration_empty_after_all "Main() {
  int [] r = {1, 2, 3}
  for -x : r {
    Print(x)
    r -= x
  }
  Print(r.Len)
  int [] f = {1, 2, 3}
  for x : f {
    Print(x)
    f -= x
  }
  Print(f.Len)
}" "3\n2\n1\n0\n1\n2\n3\n0\n")
# Removing the current element: each neighbor is visited exactly once.
run_program(iteration_reverse_removal "Main() {
  int [] a = {1, 2, 3, 4, 5, 6}
  for -x : a {
    Print(x)
    if x % 2 == 0
      a -= x
  }
  for x : a
    Print(x)
}" "6\n5\n4\n3\n2\n1\n1\n3\n5\n")
run_program(iteration_reverse_removal_ends "Main() {
  int [] a = {1, 2, 3, 4}
  for -x : a {
    Print(x)
    if x == 4 || x == 1
      a -= x
  }
  Print(a.Len)
  Print(a[0])
  Print(a[1])
}" "4\n3\n2\n1\n2\n2\n3\n")
run_program(iteration_forward_removal "Main() {
  int [] a = {1, 2, 2, 3}
  for x : a {
    Print(x)
    if x == 2
      a -= x
  }
  Print(a.Len)
}" "1\n2\n2\n3\n2\n")
run_program(iteration_pair_removal "Main() {
  string, int pair p = {\"a\" : 1, \"b\" : 2, \"c\" : 3}
  for -k, v : p {
    Print(k)
    if v == 2
      p -= v
  }
  for name_, v : p {
    if name_ == \"a\"
      p -= name_
  }
  Print(p.Len)
  Print(p[\"c\"])
}" "c\nb\na\n1\n3\n")
run_program(iteration_grid_removal "Main() {
  int [-] g
  g[-1] = 1
  g[0] = 2
  g[9] = 3
  for -v : g {
    Print(v)
    if v == 2
      g -= v
  }
  Print(g.Len)
  Print(IsValid(g[0]))
}" "3\n2\n1\n2\n0\n")
run_program(iteration_removal_result "Main() {
  string [] a = {\"x\", \"y\"}
  for -s : a {
    t : (a -= s)
    Print(t)
  }
  Print(a.Len)
}" "y\nx\n0\n")
run_program(iteration_writes_elements "Item {
  int Id = 1
  Bump() { Id += 10 }
}
Main() {
  int [3] fixed = {1, 2, 3}
  for x : fixed
    x *= 2
  Print(fixed[2])
  string [] words = {\"a\", \"b\"}
  for w : words
    w = w + \"!\"
  Print(words[0])
  int queue q = {1}
  for x : q
    x = 9
  Print(q.Front)
  Item [] items
  items++
  for -item : items
    item.Bump()
  Print(items[0].Id)
}" "6\na!\n9\n11\n")
run_program(iteration_control_flow "int First(int [] & a) {
  for x : a
    if x > 1
      return x
  return 0
}
Main() {
  int [] a = {1, 2, 3, 4}
  for x : a {
    if x == 2
      continue
    if x == 4
      break
    Print(x)
  }
  for -x : a {
    if x == 3
      continue
    Print(x)
    if x == 2
      break
  }
  Print(First(a))
}" "1\n3\n4\n2\n2\n")
run_program(iteration_nested "Main() {
  int [][] rows = {{1, 2}, {3}}
  for row : rows {
    for -v : row
      Print(v)
    Print(row.Len)
  }
  int [2][2] t = {{1, 2}, {3, 4}}
  for row : t
    for v : row
      Print(v)
  for row : rows
    for v : row
      if v == 1
        row -= v
  Print(rows[0].Len)
}" "2\n1\n2\n3\n1\n1\n2\n3\n4\n1\n")
run_program(iteration_fields "Bag {
  int [] items
  Add(int x) { items += x }
  int Sum() {
    int total = 0
    for x : items
      total += x
    return total
  }
  Trim() {
    for -x : this.items
      if x > 1
        items -= x
  }
}
Main() {
  Bag b
  b.Add(1)
  b.Add(2)
  Print(b.Sum())
  b.Trim()
  Print(b.Sum())
  for x : b.items
    Print(x)
}" "3\n1\n1\n")
# A callee can change the collection: a loop tracks positions over its live
# length and the variable finds its element again at each use.
run_program(iteration_callee_changes "Grow(int []& v) {
  if v.Len < 3
    v += (int)v.Len + 1
}
Empty(int []& v) { v.Clear() }
Main() {
  int [] a = {1}
  for x : a {
    Grow(a)
    Print(x)
  }
  Print(a.Len)
  for -x : a {
    Print(x)
    Empty(a)
  }
  Print(a.Len)
  int [] b = {1, 2}
  for x : b {
    Print(x)
    Empty(b)
  }
  Print(b.Len)
}" "1\n2\n3\n3\n3\n0\n1\n0\n")
run_program(iteration_counted_forms_unchanged "Main() {
  for i : 0; i < 2; i++
    Print(i)
  for int j = 1; j > -1; j--
    Print(j)
}" "0\n1\n1\n0\n")
trap_program(iteration_use_after_removal "Main() {
  int [] a = {1, 2}
  for -x : a {
    a -= x
    Print(x)
  }
}")
trap_program(iteration_use_after_removal_forward "Main() {
  int [] a = {1, 2}
  for x : a {
    a -= x
    x = 5
  }
}")
trap_program(iteration_double_removal "Main() {
  string, int pair p = {\"a\" : 1, \"b\" : 2}
  for v : p {
    p -= v
    p -= v
  }
}")
trap_program(iteration_use_after_callee_empties "Empty(int []& v) { v.Clear() }
Main() {
  int [] a = {1}
  for x : a {
    Empty(a)
    Print(x)
  }
}")
set(iteration_body "int [] a = {1}\nint queue q\nint [-] g\nfor x : a")
reject(iteration_append "Main() { ${iteration_body} { a += 1 } }" "changes 'a' while a for loop iterates it")
reject(iteration_add_default "Main() { ${iteration_body} { a++ } }" "changes 'a' while a for loop iterates it")
reject(iteration_remove_last "Main() { ${iteration_body} { a-- } }" "changes 'a' while a for loop iterates it")
reject(iteration_remove_index "Main() { ${iteration_body} { a -= [0] } }" "changes 'a' while a for loop iterates it")
reject(iteration_clear "Main() { ${iteration_body} { a.Clear() } }" "changes 'a' while a for loop iterates it")
reject(iteration_replace "Main() { ${iteration_body} { a = {2} } }" "changes 'a' while a for loop iterates it")
reject(iteration_result_form "Main() { ${iteration_body} { t : (a += 1) } }" "changes 'a' while a for loop iterates it")
reject(iteration_grid_store "Main() {\nint [-] g\nfor v : g { g[1] = 2 } }" "changes 'g' while a for loop iterates it")
reject(iteration_remove_other_value "Main() {\nint [] a = {1}\nint y = 1\nfor x : a { a -= y } }" "changes 'a' while a for loop iterates it")
reject(iteration_remove_outer_variable "Main() {\nint [] a = {1}\nint [] b = {1}\nfor x : a { for y : b { a -= y } } }" "changes 'a' while a for loop iterates it")
reject(iteration_remove_shadowed "Main() {\nint [] a = {1}\nfor x : a {\n{ int x = 1\na -= x } } }" "changes 'a' while a for loop iterates it")
reject(iteration_nested_same "Main() {\nint [] a = {1}\nfor x : a { for y : a { a -= y } } }" "more than one for loop")
reject(iteration_queue_remove "Main() {\nint queue q\nfor x : q { q -= x } }" "removes only at its end")
reject(iteration_stack_pop "Main() {\nint stack s\nfor x : s { s-- } }" "changes 's' while a for loop iterates it")
reject(iteration_fixed_remove "Main() {\nint [2] a\nfor x : a { a -= x } }" "fixed length")
reject(iteration_remove_without_loop "Main() {\nint [] a\nint y = 1\na -= y }" "remove from")
reject(iteration_shadow_collection "Main() {\nint [] a = {1}\nfor x : a { int a = 1 } }" "names the collection a for loop is iterating")
reject(iteration_same_name "Main() {\nint [] a = {1}\nfor a : a { } }" "names the collection a for loop is iterating")
reject(iteration_temporary "int [] Make() { int [] a\nreturn a }\nMain() { for x : Make() { } }" "named collection or field")
reject(iteration_index_place "Main() {\nint [][] a\nfor x : a[0] { } }" "named collection or field")
reject(iteration_not_collection "Main() {\nint a = 1\nfor x : a { } }" "cannot iterate over int")
reject(iteration_key_on_array "Main() {\nint [] a\nfor k, v : a { } }" "has no keys")
reject(iteration_key_is_constant "Main() {\nint, int pair p\nfor k, v : p { k = 1 } }" "cannot modify constant 'k'")
reject(iteration_constant_collection "Main() {\n#int [2] a = {1, 2}\nfor x : a { x = 1 } }" "cannot modify constant 'x'")
reject(iteration_element_by_reference "F(int& v) {}\nMain() {\nint [] a = {1}\nfor x : a { F(x) } }" "cannot pass an element")
reject(iteration_element_address "Main() {\nint [] a = {1}\nfor x : a { p : &x } }" "cannot take the address")
reject(iteration_variable_after_loop "Main() {\nint [] a\nfor x : a { }\nPrint(x) }" "unknown variable 'x'")
reject(iteration_bad_header "Main() {\nint [] a\nfor x : a a { } }" "after the collection of a for loop")
run_program(iteration_removal_destroys_once "Probe {
  int Id = 1
  ~Probe() { Print(-Id) }
}
Main() {
  Probe [] a
  a++
  a++
  a[1].Id = 2
  for -p : a {
    if p.Id == 2
      a -= p
  }
  Print(a.Len)
}" "-2\n1\n-1\n")
# Inclusive ranges.
file(READ "${SOURCE}/Examples/Bootstrap/27_Ranges.dk" ranges_example)
run_program(ranges_example "${ranges_example}" "0\n1\n2\n2\n1\n0\n30\n3\n3\n0\n3\n")
file(READ "${SOURCE}/Examples/Collections/04_InclusiveRanges.dk" inclusive_ranges_design)
run_program(inclusive_ranges_design "${inclusive_ranges_design}" "0\n1\n2\n3\n4\n5\n2\n1\n0\n")
file(READ "${SOURCE}/Examples/FailureCases/08_InclusiveUpperBound.dk" inclusive_upper_bound)
trap_program(inclusive_upper_bound "${inclusive_upper_bound}")
file(READ "${SOURCE}/Examples/FailureCases/09_EmptyDescendingRange.dk" empty_descending)
run_program(empty_descending "${empty_descending}" "0\n-1\n")
run_program(range_directions "Main() {
  for i : 1...3
    Print(i)
  for i : 3...1
    Print(i)
  for i : 7...7
    Print(i)
  for i : -1...1
    Print(i)
}" "1\n2\n3\n3\n2\n1\n7\n-1\n0\n1\n")
# The endpoint is emitted and the loop stops before a step could overflow.
run_program(range_type_limits "Main() {
  for i : int.Max - 1...int.Max
    Print(i)
  for i : int.Min + 1...int.Min
    Print(i)
  byte top = 255
  for b : 254...top
    Print(b)
  uint two = 2
  for u : two...0
    Print(u)
  uint64 nearly = uint64.Max
  nearly--
  for w : nearly...uint64.Max
    Print(w)
  i9 low = -256
  for n : low + 1...low
    Print(n)
  long [] whole = long.Max - 1...long.Max
  Print(whole.Len)
  Print(whole[1])
}" "2147483646\n2147483647\n-2147483647\n-2147483648\n254\n255\n2\n1\n0\n18446744073709551614\n18446744073709551615\n-255\n-256\n2\n9223372036854775807\n")
run_program(range_endpoints_once "int Say(int v) {
  Print(v)
  return v
}
Main() {
  for i : Say(1)...Say(2)
    Print(i * 10)
  n : Say(4)...Say(3)
  Print(n.Len)
  int limit = 2
  for i : 0...limit {
    limit = 0
    Print(i)
  }
}" "1\n2\n10\n20\n4\n3\n2\n0\n1\n2\n")
run_program(range_precedence "Main() {
  int [] v = {1, 2}
  for i : 0...v.Len-1
    Print(i)
  for i : 1+1...2*2
    Print(i)
  for i : (0)...(1 | 2)
    Print(i)
}" "0\n1\n2\n3\n4\n0\n1\n2\n3\n")
run_program(range_counter_is_variable "Main() {
  for n : 0...3 {
    Print(n)
    n++
  }
  for n : 0...3 {
    n += 10
    Print(n)
  }
  for n : 3...0 {
    n -= 10
    Print(n)
  }
}" "0\n2\n10\n-7\n")
run_program(range_control_flow "int Find() {
  for i : 1...9
    if i * i > 10
      return i
  return 0
}
Main() {
  for i : 1...5 {
    if i == 2
      continue
    if i == 4
      break
    Print(i)
  }
  for i : 0...1
    for j : 1...0
      Print(i * 10 + j)
  Print(Find())
}" "1\n3\n1\n0\n11\n10\n4\n")
run_program(range_values "Main() {
  n : 0...3
  Print(n.Len)
  Print(n[3])
  down : 2...0
  Print(down[2])
  one : 6...6
  Print(one.Len)
  long [] wide = 1...2
  Print(wide[1])
  n = 5...6
  Print(n.Len)
  n += 9
  Print(n[2])
  int [][] rows
  rows += 0...1
  Print(rows[0][1])
  v : 0...v_end()
  Print(v.Len)
  for x : n
    Print(x)
  0...2
  picked : n.Len > 0 ? 0...1 | 5...9
  Print(picked.Len)
}
int v_end() { return 1 }" "4\n3\n0\n1\n2\n2\n9\n1\n2\n5\n6\n9\n2\n")
run_program(range_return "int [] Countdown(int from) { return from...0 }
Main() {
  c : Countdown(2)
  Print(c[0])
  Print(c.Len)
}" "2\n3\n")
reject(range_float "Main() { for i : 0...1.5 { } }" "integer endpoints")
reject(range_bool "Main() { for i : true...false { } }" "integer endpoints")
reject(range_text "Main() { n : \"a\"...\"b\" }" "integer endpoints")
reject(range_mixed_signs "Main() {\nuint64 u = 1\nlong l = 1\nfor i : u...l { } }" "explicit cast")
reject(range_reverse_prefix "Main() { for -i : 0...1 { } }" "already has a direction")
reject(range_key_variable "Main() { for k, v : 0...1 { } }" "a range has no keys")
reject(range_fixed_target "Main() { int [2] a = 0...1 }" "dynamic array of integers")
reject(range_element_type "Main() { string [] a = 0...1 }" "dynamic array of integers")
reject(range_scalar_target "Main() { int a = 0...1 }" "dynamic array of integers")
reject(range_narrow_elements "Main() {\nlong big_ = 1\nint [] a = 0...big_ }" "type mismatch")
reject(range_variable_after_loop "Main() {\nfor i : 0...1 { }\nPrint(i) }" "unknown variable 'i'")
reject(range_missing_endpoint "Main() { for i : 0... { } }" "")
# Loop chaining: each trace is the execution order the language documents.
file(READ "${SOURCE}/Examples/Bootstrap/28_LoopChaining.dk" chaining_example)
run_program(chaining_example "${chaining_example}" "0\n1\n10\n11\n0\n0\n2\n2\n1\n1\n3\n3\n6\n100\n1\n2\n200\n1\n2\n")
string(REPEAT "0\n" 6 six_zeros)
string(REPEAT "1\n" 6 six_ones)
string(REPEAT "2\n" 6 six_twos)
string(REPEAT "3\n" 6 six_threes)
run_program(chaining_documented_nested "Main() {
  for n : 0...3 |
      i : 0...5
  {
    Print(n)
  }
}" "${six_zeros}${six_ones}${six_twos}${six_threes}")
run_program(chaining_documented_body_after "Main() {
  for n : 0...3 |
  {
    n++
  }
      i : 0...5
  {
    Print(n)
  }
}" "${six_zeros}${six_twos}")
run_program(chaining_documented_body_before "Main() {
  for n : 0...3
  {
    n++
  }|
      i : 0...5
  {
    Print(n)
  }
}" "${six_ones}${six_threes}")
run_program(chaining_three_levels "Main() {
  for a : 1...2 {
    Print(100 * a)
  }|
  b : 1...2 |
  {
    Print(7)
  }
  c : 1...1 {
    Print(a * 10 + b)
  }
}" "100\n11\n7\n12\n7\n200\n21\n7\n22\n7\n")
run_program(chaining_clause_kinds "Main() {
  int [] v = {1, 2}
  string, int pair p = {\"a\" : 5}
  for -x : v | k, y : p
    Print(x * y)
  for int i = 0; i < 2; i += 1 | j : 0...0
    Print(i)
  for i : 0; i < 1; i++ | int j = 2; j > 0; j--
    Print(j)
  for a : 0...1 | b : 1...0 { Print(a + b) }
  int [][] rows = {{1, 2}, {3}}
  for row : rows |
    value : row
  {
    if value == 1
      row -= value
  }
  Print(rows[0].Len)
}" "10\n5\n0\n1\n2\n1\n1\n0\n2\n1\n1\n")
run_program(chaining_control_flow "int Find() {
  for a : 1...3 |
      b : 1...3
    if a * b == 6
      return a * 10 + b
  return 0
}
Main() {
  for a : 1...2 |
  {
    Print(a * 100)
  }
      b : 1...3
  {
    if b == 2
      break
    Print(b)
  }
  for a : 1...2
  {
    if a == 1
      continue
    Print(a)
  }|
      b : 1...1
    Print(b + 5)
  for a : 1...2
  {
    int doubled = a * 2
  }|
      b : 1...1
    Print(doubled)
  Print(Find())
}" "1\n100\n1\n200\n2\n6\n2\n4\n23\n")
run_program(chaining_bitwise_still_works "Main() {
  for int i = 1; i < 4; i = (i | 2) + 1
    Print(i)
  for i : (1 | 2)...(4 | 1)
    Print(i)
  x : 1 | 2
  Print(x)
}" "1\n3\n4\n5\n3\n")
reject(chaining_two_outer_bodies "Main() { for a : 0...1 { }|\n{ }\nb : 0...1 { } }" "one body, before or after")
reject(chaining_missing_clause "Main() { for a : 0...1 |\n}" "")
reject(chaining_missing_body "Main() { for a : 0...1 | b : 0...1 }" "")
reject(chaining_inner_name_in_after "Main() { for a : 0...1 |\n{ Print(b) }\nb : 0...1 { } }" "unknown variable 'b'")
reject(chaining_unreachable_inner "Main() { for a : 0...1 { break }|\nb : 0...1 { } }" "unreachable statement")
# do without a trailing while.
file(READ "${SOURCE}/Examples/Bootstrap/29_DoLoops.dk" do_loops_example)
run_program(do_loops_example "${do_loops_example}" "3\n8\n25\n3\n")
run_program(do_forever_flow "int Count() {
  int n = 0
  do {
    n++
    if n == 4
      return n
  }
}
Main() {
  int n = 0
  do {
    n++
    if n == 2
      continue
    Print(n)
    if n == 3
      break
  }
  do
    break
  int a
  do {
    if n > 0 {
      a = 5
      break
    }
    a = 6
    break
  }
  Print(a)
  do {
    do {
      break
    }
    Print(9)
    break
  }
  Print(Count())
  do {
    return
  }
}" "1\n3\n5\n9\n4\n")
run_program(do_while_on_later_line "Main() {
  int n = 0
  do {
    n++
  }
  while n < 3
  Print(n)
  do {
    n = 7
    break
  }

  while n < 9
  {
    n++
  }
  Print(n)
  do {
    n = 1
  } while false
  {
    Print(n)
  }
}" "3\n9\n1\n")
reject(do_forever_unreachable "Main() { do { }\nPrint(1) }" "unreachable statement")
reject(do_forever_break_unassigned "Main() { int n\ndo {\nif true\nbreak\nn = 1\nbreak }\nPrint(n) }" "read before assignment")
reject(do_forever_break_returns "int F() { do { break } }\nMain() {}" "not all paths return")
reject(do_forever_body_scope "Main() { do { int n = 1\nbreak }\nPrint(n) }" "unknown variable")
reject(do_forever_same_line "Main() { do { break } Print(1) }" "newline")
reject(do_same_line_block "Main() { do { break } while true { } }" "expected terminator")
# Main(string [] args): arguments exclude the executable's name.
function(run_arguments name expected)
  foreach(optimization IN ITEMS -O0 -O2)
    execute_process(COMMAND "${CLANG}" ${optimization} "${WORK}/${name}.ll" -o "${WORK}/${name}.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
    if(NOT status EQUAL 0)
      message(FATAL_ERROR "${name} ${optimization}: LLVM/link failure: ${errors}")
    endif()
    execute_process(COMMAND "${WORK}/${name}.exe" ${ARGN} RESULT_VARIABLE status OUTPUT_VARIABLE actual ERROR_VARIABLE errors TIMEOUT 10)
    string(REPLACE "\r\n" "\n" actual "${actual}")
    if(NOT status EQUAL 0 OR NOT actual STREQUAL expected)
      message(FATAL_ERROR "${name} ${optimization}: exit=${status}, expected=[${expected}], actual=[${actual}], stderr=${errors}")
    endif()
  endforeach()
endfunction()
file(READ "${SOURCE}/Examples/Bootstrap/30_ProgramArguments.dk" arguments_example)
run_program(arguments_example "${arguments_example}" "0\n0\n")
run_arguments(arguments_example "2\nred\ngreen tea\n1\n" red "green tea")
run_program(arguments_are_mutable [=[
Main(string [] args) {
    args += "added"
    args += "more"
    Print(args.Len)
    Print(args[1])
    args -= [0]
    Print(args[0])
}
]=] "2\nmore\nmore\n")
run_program(arguments_with_statics [=[
Config #{ int Value = Read() }
int Read() { Print("init")
return 7 }
Main(string [] args) { Print(Config.Value + args.Len) }
]=] "init\n7\n")
reject(entry_arguments_element "Main(int [] args) {}" "bootstrap entry point")
reject(entry_arguments_scalar "Main(string args) {}" "bootstrap entry point")
reject(entry_arguments_fixed "Main(string [2] args) {}" "bootstrap entry point")
reject(entry_arguments_count "Main(string [] a, string [] b) {}" "bootstrap entry point")
reject(entry_arguments_result "int Main(string [] args) { return 0 }" "bootstrap entry point")
reject(entry_native_wide "extern \"C\" Start() = \"wmain\"\nMain() {}" "invalid or reserved native symbol")

# Exec runs a file's statements; paths resolve against the calling file.
set(scripts "${SOURCE}/Examples/Bootstrap/Scripts")
run_files(exec_example "start\nsetup\n1\nbanner\n1\nbanner\n20\n4\n"
  "${scripts}/Main.dk" "${scripts}/Setup.dk" "${scripts}/Banner.dk" "${scripts}/Shapes.dk" "${scripts}/Levels/Intro.dk")
run_files(exec_example_reversed "start\nsetup\n1\nbanner\n1\nbanner\n20\n4\n"
  "${scripts}/Levels/Intro.dk" "${scripts}/Shapes.dk" "${scripts}/Banner.dk" "${scripts}/Setup.dk" "${scripts}/Main.dk")
# File-scope headers such as `if ready {` and `x : 1` must not read as types,
# or `ready` and `count` could no longer be used as values.
file(WRITE "${WORK}/exec_syntax_main.dk" "Main() { Exec(\"exec_syntax_body.dk\") }\nBox { int V = 3 }\n")
file(WRITE "${WORK}/exec_syntax_body.dk" [=[
ready : true
count : 2
#int limit = 4
if ready
{
    count += limit
}
else
{
    count = 0
}
while ready
{
    ready = false
}
for int i = 0; i < 2; i++ {
    count++
}
do count++
while count < 10
int [] items = {1, 2}
for item : items {
    count += item
}
Box box()
Print(box.V)
Print(count)
if count > 0 return
Print("not reached")]=])
run_files(exec_statement_forms "3\n13\n" "${WORK}/exec_syntax_main.dk" "${WORK}/exec_syntax_body.dk")
file(WRITE "${WORK}/exec_using_lib.dk" "Tools #{ int Six() { return 6 } }\n")
file(WRITE "${WORK}/exec_using_main.dk" "Main() { Exec(\"exec_using_body.dk\") }\n")
file(WRITE "${WORK}/exec_using_body.dk" "using Tools\nPrint(Six())\n")
run_files(exec_using "6\n" "${WORK}/exec_using_lib.dk" "${WORK}/exec_using_main.dk" "${WORK}/exec_using_body.dk")
# Worker tasks finish before Exec, so a script sees their results in order.
file(WRITE "${WORK}/exec_order_main.dk" "int Value(int n) { return n * 2 }\nMain() {\n a : Value(1)\n b : Value(2)\n Exec(\"exec_order_body.dk\")\n Print(a + b)\n}\n")
file(WRITE "${WORK}/exec_order_body.dk" "Print(\"script\")\n")
run_files(exec_is_a_barrier "script\n6\n" "${WORK}/exec_order_main.dk" "${WORK}/exec_order_body.dk")

function(reject_exec name main body diagnostic)
  file(WRITE "${WORK}/${name}_main.dk" "${main}")
  file(WRITE "${WORK}/${name}_body.dk" "${body}")
  file(REMOVE "${WORK}/${name}.ll")
  execute_process(COMMAND "${COMPILER}" "${WORK}/${name}_main.dk" "${WORK}/${name}_body.dk" -o "${WORK}/${name}.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
  if(NOT status EQUAL 1 OR NOT errors MATCHES "${diagnostic}" OR EXISTS "${WORK}/${name}.ll")
    message(FATAL_ERROR "${name}: expected rejection matching ${diagnostic}, got ${status}: ${errors}")
  endif()
endfunction()
reject_exec(exec_unused "Main() {}\n" "Print(1)\n" "_body.dk:1:1: error: file-scope statement never runs")
reject_exec(exec_body_error "Main() { Exec(\"exec_body_error_body.dk\") }\n" "Print(missing)\n" "_body.dk:1:7: error: unknown variable")
reject_exec(exec_body_scope "Main() { Exec(\"exec_body_scope_body.dk\")\nPrint(n) }\n" "n : 1\n" "unknown variable")
reject_exec(exec_same_line "Main() { Exec(\"exec_same_line_body.dk\") }\n" "if true { } Print(1)\n" "expected newline")
reject_exec(exec_after_using "Main() { Exec(\"exec_after_using_body.dk\") }\nN #{ int A = 1 }\n" "Print(1)\nusing N\n" "using directives must come before")
file(READ "${SOURCE}/Examples/FailureCases/16_ExecMissingFile.dk" exec_missing)
reject(exec_missing "${exec_missing}" "Exec cannot find 'Levels/Missing.dk'")
file(READ "${SOURCE}/Examples/FailureCases/17_ExecComputedPath.dk" exec_computed)
reject(exec_computed "${exec_computed}" "requires a string literal path")
file(READ "${SOURCE}/Examples/FailureCases/18_FileStatementNeverRuns.dk" exec_never)
reject(exec_never "${exec_never}" "file-scope statement never runs")
reject(exec_char "Main() { Exec('a') }" "requires a string literal path")
reject(exec_no_path "Main() { Exec() }" "Exec expects one source file path")
reject(exec_two_paths "Main() { Exec(\"a\", \"b\") }" "Exec expects one source file path")
reject(exec_is_void "Main() { Print(Exec(\"exec_is_void.dk\")) }" "cannot print void")
reject(exec_reserved "Exec() {}\nMain() {}" "duplicate or reserved function")
run_program(exec_itself_without_statements "Main() { Exec(\"exec_itself_without_statements.dk\")\nPrint(1) }" "1\n")
# Scripts are private to their module, and Exec cannot cross into another.
file(WRITE "${WORK}/exec_module_script.dk" "Print(\"library script\")\n")
file(WRITE "${WORK}/exec_module_library.dk" "RunLibrary() { Exec(\"exec_module_script.dk\") }\n")
file(WRITE "${WORK}/exec_module_own.dk" "Print(\"own script\")\n")
file(WRITE "${WORK}/exec_module_main.dk" "Main() {\n RunLibrary()\n Exec(\"exec_module_own.dk\")\n}\n")
execute_process(COMMAND "${COMPILER}" --library "${WORK}/exec_module_library.dk" "${WORK}/exec_module_script.dk" -o "${WORK}/exec_module_library.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "exec_module_library: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/exec_module_library.dk" --dependency "${WORK}/exec_module_script.dk" "${WORK}/exec_module_main.dk" "${WORK}/exec_module_own.dk" -o "${WORK}/exec_module_main.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "exec_module_main: compilation failed: ${errors}")
endif()
execute_process(COMMAND "${CLANG}" "${WORK}/exec_module_library.ll" "${WORK}/exec_module_main.ll" -o "${WORK}/exec_module.exe" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "exec_module: link failed: ${errors}")
endif()
execute_process(COMMAND "${WORK}/exec_module.exe" RESULT_VARIABLE status OUTPUT_VARIABLE actual)
string(REPLACE "\r\n" "\n" actual "${actual}")
if(NOT status EQUAL 0 OR NOT actual STREQUAL "library script\nown script\n")
  message(FATAL_ERROR "exec_module: exit=${status}, actual=[${actual}]")
endif()
file(WRITE "${WORK}/exec_cross_main.dk" "Main() { Exec(\"exec_module_script.dk\") }\n")
execute_process(COMMAND "${COMPILER}" --dependency "${WORK}/exec_module_script.dk" "${WORK}/exec_cross_main.dk" -o "${WORK}/exec_cross.ll" RESULT_VARIABLE status ERROR_VARIABLE errors)
if(NOT status EQUAL 1 OR NOT errors MATCHES "belongs to another module")
  message(FATAL_ERROR "exec_cross: expected module rejection, got ${status}: ${errors}")
endif()

message(STATUS "Duck integration tests passed")

# Reflection, duck calls, and lambdas.
function(run_example name path expected)
  file(READ "${SOURCE}/${path}" source)
  run_program(${name} "${source}" "${expected}")
endfunction()
function(reject_example name path diagnostic)
  file(READ "${SOURCE}/${path}" source)
  reject(${name} "${source}" "${diagnostic}")
endfunction()
function(trap_example name path)
  file(READ "${SOURCE}/${path}" source)
  trap_program(${name} "${source}")
endfunction()
run_example(reflection_names "Examples/Features/02_Reflection.dk" "Actor->Describe()\n")
run_example(reflection_tags "Examples/Features/06_ReflectionTags.dk"
  "Player\nMoney\nMoney is visible but read only\nVisibleNonEditable\n1\nEntity\n")
run_example(duck_optional "Examples/Containers/03_OptionalDuckCalls.dk" "duck tick\n")
run_example(duck_calls "Examples/Features/07_DuckCalls.dk"
  "duck tick\nrock skipped\n1\n0\n1\n0\n12\n0\n")
run_example(func_values "Examples/Features/08_FuncValues.dk" "5\n5\n7\n12\n30\n11\nno callback\n")
run_example(lambda_captures "Examples/Features/09_LambdaCaptures.dk" "1\n2\n3\n7\n6\nused\nexpired\n")
trap_example(duck_missing "Examples/FailureCases/04_UncheckedMissingMethod.dk")
trap_example(duck_signature "Examples/FailureCases/19_DuckSignatureMismatch.dk")
reject_example(func_mismatch "Examples/FailureCases/20_FuncSignatureMismatch.dk" "type mismatch: expected int, got string")
reject_example(lambda_escape_this "Examples/FailureCases/21_EscapingReceiverCapture.dk" "cannot outlive the call")
reject_example(attribute_unmarked "Examples/FailureCases/22_UnmarkedAttributeEnum.dk" "not marked \\[args\\]")

run_program(duck_runtime_type [=[
A { int X = 1 }
B {
 int Y = 2
 int GetY() { return Y }
 int Name() { return 10 }
}
C : A, B {
 int Name() { return 20 }
}
Probe(C& c) { Print(c..GetY()) }
View(B& b) {
 Print(b..GetY())
 Print(b..Name())
}
Main() {
 C c()
 Probe(c)
 View(c)
 B plain()
 View(plain)
}
]=] "2\n2\n20\n2\n10\n")
run_program(duck_pointer_receivers [=[
Item { int V = 3
 int Read() { return V }
}
Main() {
 Item* owner()
 Print(owner..Read())
 alias : owner
 owner = null
 Print(alias..?Read())
 Print(?alias..Read())
}
]=] "3\n0\n0\n")
run_program(duck_skips_arguments [=[
Quiet {}
Loud { Hear(int x) { Print(x) } }
int Noisy() {
 Print("evaluated")
 return 1
}
Main() {
 Quiet q()
 Loud l()
 ?q..Hear(Noisy())
 ?l..Hear(Noisy())
}
]=] "evaluated\n1\n")
run_program(duck_hides_protected [=[
Safe { -Secret() { Print("leak") } }
Main() {
 Safe s()
 Print(s..?Secret)
 ?s..Secret()
}
]=] "0\n")
run_program(lambda_managed_escape [=[
func string() Greeter(string who) {
 string prefix = "hi "
 return @ string() { return prefix + who }
}
Main() {
 g : Greeter("duck")
 h : g
 Print(g())
 Print(h())
}
]=] "hi duck\nhi duck\n")
run_program(lambda_destructor_timing [=[
Res {
 int V = 1
 ~Res() { Print("gone") }
}
func int() Hold() {
 Res r
 return @ int() { return r.V }
}
Main() {
 {
  f : Hold()
  Print(f())
  Print("still")
 }
 Print("after")
}
]=] "1\nstill\ngone\nafter\n")
run_program(lambda_nested_capture [=[
func int() Nested() {
 int n = 1
 outer : @ int() {
  inner : @ int() {
   n += 1
   return n
  }
  return inner()
 }
 return outer
}
Main() {
 f : Nested()
 Print(f())
 Print(f())
}
]=] "2\n3\n")
run_program(lambda_loop_and_rebinding [=[
Main() {
 int total = 0
 for i : 0...2 {
  int v = i * 10
  g : @ int() { return v }
  total += g()
 }
 Print(total)
 func int() f = null
 {
  int kept = 3
  f = @ int() { return kept }
 }
 Print(f())
}
]=] "30\n3\n")
run_program(lambda_reference_parameter [=[
Main() {
 func (int&) inc = @ (int& x) { x += 1 }
 int v = 1
 inc(v)
 Print(v)
}
]=] "2\n")
run_program(lambda_borrows_reference [=[
Twice(int& x) {
 add : @ () { x += x }
 add()
}
Main() {
 int v = 4
 Twice(v)
 Print(v)
}
]=] "8\n")
run_program(lambda_fields_and_copies [=[
Base {
 int Seed = 7
 func int() Read = @ int() { return Seed }
}
Child : Base {
 int Own = 1
}
Holder {
 func int() Callback
}
Main() {
 Child c()
 Print(c.Read())
 Child d = c
 d.Seed = 9
 Print(d.Read())
 Print(c.Read())
 Holder* h()
 int local = 5
 h.Callback = @ int() { return local }
 Print(h.Callback())
}
]=] "7\n9\n7\n5\n")
run_program(lambda_method_dispatch [=[
Animal {
 string Name() { return "animal" }
 Speak() {
  say : @ () { Print(Name()) }
  say()
 }
}
Dog : Animal {
 string Name() { return "dog" }
}
Main() {
 Dog d()
 d.Speak()
}
]=] "dog\n")
run_program(lambda_waits_for_tasks [=[
int Slow(int n) {
 int total = 0
 for int i = 0; i < n; i++ { total += i % 3 }
 return total
}
Main() {
 a : Slow(1000)
 b : Slow(2000)
 show : @ int() { return a + b }
 Print(show())
}
]=] "2998\n")
trap_program(func_null_call [=[
Main() {
 func int() f = null
 Print(f())
}
]=])
reject(func_needs_signature "Main() { func f\n}" "needs an initializer or a signature")
reject(func_parameter_signature "Use(func f) {}\nMain() {}" "func parameter needs a signature")
reject(func_field_signature "C { func F }\nMain() {}" "needs a signature or a lambda default")
reject(func_argument_count "Main() {\nf : @ int(int x) { return x }\nPrint(f())\n}" "wrong argument count")
reject(func_assign_mismatch "Main() {\nf : @ int() { return 1 }\nf = @ int(int x) { return x }\n}" "type mismatch")
reject(func_native_value "extern \"C\" int abs(int v)\nMain() {\nf : abs\n}" "cannot be a func value")
reject(func_field_read "C { func int() F = @ int() { return 1 } }\nMain() {\nC c()\ng : c.F\n}" "lambda field that runs against its object")
reject(lambda_return_all_paths "Main() {\nf : @ int() { }\n}" "not all paths of this lambda")
reject(lambda_capture_loop_variable "Main() {\nint [] a = {1}\nfor x : a {\nf : @ int() { return x }\n}\n}" "cannot capture the for loop variable")
reject(lambda_capture_unassigned "Main() {\nint x\nf : @ int() { return x }\n}" "may be read before assignment")
reject(lambda_scoped_read "Twice(int& x) {\nadd : @ () { x += x }\ng : add\n}\nMain() {}" "can only be called here")
reject(lambda_alias_rebinding "I {}\nMain() {\nI* o()\na : o\nf : @ () { a = null }\n}" "cannot modify constant")
reject(lambda_move_captured "R {\nint V = 0\n~R() {}\n}\nR Make() {\nR r\nf : @ int() { return r.V }\nreturn r\n}\nMain() {}" "a lambda captured it")
reject(reflection_container_tags "C { Go() { byte [] t = this.C.GetTags() } }\nMain() {}" "GetTags applies to a field or method")
reject(reflection_protected "C { -int X = 0 }\nMain() {\nC c()\nPrint(c.C.X.GetName())\n}" "protected member")
reject(attribute_unknown "C { [Nope] int X = 0 }\nMain() {}" "unknown attribute")
reject(attribute_ambiguous "[args]\nA : int #@{ X }\n[args]\nB : int #@{ X }\nC { [X] int V = 0 }\nMain() {}" "ambiguous")
reject(attribute_on_container "[args]\nC { }\nMain() {}" "marks an enum")
reject(attribute_on_constructor "[args]\nA : int #@{ X }\nC { [X] C() {} }\nMain() {}" "not constructors")
reject(duck_non_container "Main() {\nint x = 1\nx..Foo()\n}" "duck call needs a container receiver")
reject(duck_needs_arguments "C {}\nMain() {\nC c()\nc..Foo\n}" "needs an argument list")
reject(duck_constant_receiver "C { Go() {} }\nMain() {\n#C c = {}\nc..Go()\n}" "mutable method on a constant")

# Arrays of func values.
run_example(func_arrays "Examples/Features/10_FuncArrays.dk" "49\n20\n3\n1\n7\n")
run_example(ownership_stored_aliases "Examples/Ownership/07_AliasesInCollectionsAndFields.dk" "1\n1\n1\n")
run_example(moving_elements "Examples/Collections/08_MovingElements.dk" "2\n2\n0\n0\n3\n0\n5\n0\n1\n1\n")
run_example(static_cleanup "Examples/Lifecycle/09_StaticCleanup.dk" "3\n1\nend of Main\nspare gone\nsaves closed\nlibrary gone\n")
run_example(ownership_fields "Examples/Ownership/10_OwningFields.dk"
  "42\n1\n1\n1\n2\nwheel off\n1\ncar scrapped\nwheel off\n")
run_example(ownership_rejected_cycle "Examples/Ownership/11_RejectedCycle.dk" "0\n0\n1\n2\n1\n3\n")
run_example(ownership_tracked_storage "Examples/Ownership/12_TrackedStorage.dk" "7\n7\n7\n0\n2\n1\n1\n1\n1\n1\n")
run_example(ownership_deferred "Examples/Ownership/13_DeferredDestruction.dk"
  "start\n2\njob finished\ncleaned up\n1\n")
run_example(ownership_conditions "Examples/Ownership/14_PointerConditions.dk"
  "armed\nfiring\n1\nfiring\nfuse gone\nskipped\n")
run_example(ownership_bare_conditions "Examples/Ownership/15_BarePointerConditions.dk"
  "1\n2\n3\nlist ended\nempty\nboth\n0\n")
run_example(ownership_shorter_scope "Examples/Ownership/05_ShorterOwnerScope.dk" "1\n1\n")
run_example(ownership_guarded_calls "Examples/Ownership/08_GuardedCalls.dk" "used\nused\n")
run_example(ownership_deferred_cleanup "Examples/Ownership/09_DeferredCleanup.dk" "100\n")
run_example(ownership_guarded_chains "Examples/Ownership/16_GuardedChains.dk"
  "skipped: no arguments evaluated\ncost\nfired\n0\n7\n")
run_example(ownership_factory_paths "Examples/Ownership/06_FactoryReturn.dk" "3\n3\n4\n1\n")
run_example(ownership_lending_lookup "Examples/Ownership/17_LendingLookup.dk" "9\n0\n1\n1\n1\n")
run_example(ownership_return_alias_expires "Examples/FailureCases/03_ReturnWithoutOwnership.dk" "1\n")
reject_example(ownership_lending_rejected "Examples/FailureCases/26_OwnershipFromLendingFunction.dk" "only lends its result")
trap_example(ownership_borrowed_result_trap "Examples/FailureCases/27_OwnershipOfBorrowedResult.dk")
reject_example(ownership_cycle_rejected "Examples/FailureCases/23_OwnershipCycle.dk" "ownership cycle")
trap_example(ownership_cycle_trap "Examples/FailureCases/24_OwnershipCycleAtRuntime.dk")
trap_example(expired_field_alias "Examples/FailureCases/25_UseExpiredFieldAlias.dk")
run_program(func_array_release [=[
Res {
 int V = 1
 ~Res() { Print("gone") }
}
func int() Hold() {
 Res r
 return @ int() { return r.V }
}
Main() {
 func int() [] fs
 fs += Hold()
 Print(fs[0]())
 fs--
 Print("removed")
 fs += Hold()
 fs[0] = @ int() { return 2 }
 Print("replaced")
 Print(fs[0]())
 fs += Hold()
 fs.Clear()
 Print("cleared")
 {
  func int() [] scoped = {Hold()}
 }
 Print("scope ended")
 {
  func int() [2] fixed
  fixed[1] = Hold()
  Print(fixed[0] == null)
 }
 Print("fixed ended")
}
]=] "1\ngone\nremoved\ngone\nreplaced\n2\ngone\ncleared\ngone\nscope ended\n1\ngone\nfixed ended\n")
run_program(func_array_fields [=[
Res {
 int V = 1
 ~Res() { Print("gone") }
}
func int() Hold() {
 Res r
 return @ int() { return r.V }
}
Bag { func int() [2] Slots }
Pile {
 func int() [] Items
 int Run() {
  int total = 0
  for item : Items { total += item() }
  return total
 }
}
Main() {
 {
  Bag b
  b.Slots[0] = Hold()
  Print(b.Slots[1] == null)
  Print(b.Slots[0]())
 }
 Print("bag ended")
 Pile* p()
 p.Items += Hold()
 p.Items += @ int() { return 4 }
 Print(p.Run())
 p = null
 Print("pile ended")
}
]=] "1\n1\ngone\nbag ended\n5\ngone\npile ended\n")
run_program(func_array_moves_and_captures [=[
func int() [] Make() {
 func int() [] made
 made += @ int() { return 8 }
 return made
}
int Total(func int() [] & fs) {
 int sum = 0
 for f : fs { sum += f() }
 return sum
}
func int() Keep() {
 func int() [] kept = {@ int() { return 6 }}
 return @ int() { return kept[0]() }
}
Main() {
 made : Make()
 Print(made[0]())
 inferred : {@ int() { return 1 }, @ int() { return 2 }}
 Print(Total(inferred))
 func int() [2][2] grid
 grid[1][1] = @ int() { return 9 }
 Print(grid[1][1]())
 Print(Keep()())
}
]=] "8\n3\n9\n6\n")
trap_program(func_array_null_element "Main() {\nfunc int() [1] fs\nPrint(fs[0]())\n}")
reject(func_array_needs_signature "Main() {\nfunc [] fs\n}" "array of func needs a signature")
reject(func_array_element_mismatch "Main() {\nfunc int() [] fs\nfs += @ int(int x) { return x }\n}" "type mismatch")
reject(func_array_literal_mismatch "Main() {\nfs : {@ int() { return 1 }, @ (){}}\n}" "incompatible types")
reject(func_array_borrowing_lambda "T(int& x) {\nfunc () [] fs\nfs += @ () { x += 1 }\n}\nMain() {}" "cannot outlive the call")
reject(func_array_copy "Main() {\nfunc int() [] a\nb : a\n}" "cannot copy")
reject(func_in_queue "Main() {\nfunc int() queue q\n}" "a collection cannot hold")
trap_program(expired_heap_alias "Main() { int* value = 5\nalias : value\nvalue = null\nPrint(*alias) }")
