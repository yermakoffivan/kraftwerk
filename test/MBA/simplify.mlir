// REQUIRES: simba
// RUN: kraftwerk-opt %s -mba-simplify -canonicalize -split-input-file | FileCheck %s

// Nested linear MBAs, simplified bottom-up: the inner sum is abstracted as a
// variable under the bitwise operators of the outer one.
// CHECK-LABEL: @nested
// CHECK-NEXT: %[[S:.*]] = arith.addi %arg0, %arg1 : i64
// CHECK-NEXT: %[[T:.*]] = arith.addi %[[S]], %arg2 : i64
// CHECK-NEXT: return %[[T]]
func.func @nested(%x: i64, %y: i64, %z: i64) -> i64 {
  %c2 = arith.constant 2 : i64
  %a = arith.xori %x, %y : i64
  %b = arith.andi %x, %y : i64
  %c = arith.muli %b, %c2 : i64
  %d = arith.addi %a, %c : i64
  %e = arith.ori %d, %z : i64
  %f = arith.andi %d, %z : i64
  %g = arith.addi %e, %f : i64
  return %g : i64
}

// -----

// ~y is xor with all ones: (x & ~y) - (~x & y) == x - y.
// CHECK-LABEL: @sub
// CHECK-NEXT: %[[R:.*]] = arith.subi %arg0, %arg1 : i32
// CHECK-NEXT: return %[[R]]
func.func @sub(%x: i32, %y: i32) -> i32 {
  %m = arith.constant -1 : i32
  %ny = arith.xori %y, %m : i32
  %nx = arith.xori %x, %m : i32
  %a = arith.andi %x, %ny : i32
  %b = arith.andi %nx, %y : i32
  %r = arith.subi %a, %b : i32
  return %r : i32
}

// -----

// Plain arithmetic or plain bitwise code is left alone.
// CHECK-LABEL: @plain
// CHECK: arith.andi
// CHECK: arith.ori
func.func @plain(%x: i64, %y: i64) -> i64 {
  %a = arith.andi %x, %y : i64
  %b = arith.ori %a, %x : i64
  return %b : i64
}

// -----

// Nonlinear at 64 bits: (x & y) * (x | y) + (x & ~y) * (~x & y) == x * y.
// SiMBA's general route runs at 16 bits; the candidate is proven at 64 bits
// (exact algebra over conjunctions of the variables).
// CHECK-LABEL: @nonlinear64
// CHECK-NEXT: %[[R:.*]] = arith.muli %arg0, %arg1 : i64
// CHECK-NEXT: return %[[R]]
func.func @nonlinear64(%x: i64, %y: i64) -> i64 {
  %and = arith.andi %x, %y : i64
  %or = arith.ori %x, %y : i64
  %p = arith.muli %and, %or : i64
  %m1 = arith.constant -1 : i64
  %ny = arith.xori %y, %m1 : i64
  %nx = arith.xori %x, %m1 : i64
  %q1 = arith.andi %x, %ny : i64
  %q2 = arith.andi %nx, %y : i64
  %q = arith.muli %q1, %q2 : i64
  %r = arith.addi %p, %q : i64
  return %r : i64
}

// -----

// Many-variable hash mixing (CityHash-style sums of rotates): must be skipped
// immediately without hitting O(2^V) truth-table blowup.
// CHECK-LABEL: @hash_many_vars
// CHECK: arith.addi
func.func @hash_many_vars(%a0: i64, %a1: i64, %a2: i64, %a3: i64,
                          %a4: i64, %a5: i64, %a6: i64, %a7: i64,
                          %a8: i64, %a9: i64, %a10: i64, %a11: i64,
                          %a12: i64, %a13: i64) -> i64 {
  %o0 = arith.ori %a0, %a1 : i64
  %o1 = arith.ori %a2, %a3 : i64
  %o2 = arith.ori %a4, %a5 : i64
  %o3 = arith.ori %a6, %a7 : i64
  %o4 = arith.ori %a8, %a9 : i64
  %o5 = arith.ori %a10, %a11 : i64
  %o6 = arith.ori %a12, %a13 : i64
  %s0 = arith.addi %o0, %o1 : i64
  %s1 = arith.addi %s0, %o2 : i64
  %s2 = arith.addi %s1, %o3 : i64
  %s3 = arith.addi %s2, %o4 : i64
  %s4 = arith.addi %s3, %o5 : i64
  %s5 = arith.addi %s4, %o6 : i64
  %s6 = arith.addi %s5, %a0 : i64
  return %s6 : i64
}

// -----

// Shift-xor-mul hash mixer (x0 * (((x1 ^ x2) >> 47) ^ x1 ^ x2)): right shift
// is a leaf, making the slice read-once so the 16-bit general route is not
// invoked.
// CHECK-LABEL: @hash_shift_xor_mul
// CHECK: arith.shrui
// CHECK: arith.muli
func.func @hash_shift_xor_mul(%x0: i64, %x1: i64, %x2: i64) -> i64 {
  %c47 = arith.constant 47 : i64
  %x = arith.xori %x1, %x2 : i64
  %s = arith.shrui %x, %c47 : i64
  %y = arith.xori %s, %x : i64
  %r = arith.muli %x0, %y : i64
  return %r : i64
}
