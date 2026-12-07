//===- WAT.cpp - WebAssembly Text (WAT) printer ---------------------------===//

#include "kraftwerk/Wasm/WAT.h"

#include "llvm/Support/Format.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/raw_ostream.h"

#include <cmath>
#include <cstring>

using namespace kraftwerk::wasm;
using llvm::formatv;

llvm::StringRef kraftwerk::wasm::opcodeName(uint32_t opcode) {
  switch (opcode) {
  case 0x00: return "unreachable";
  case 0x01: return "nop";
  case 0x02: return "block";
  case 0x03: return "loop";
  case 0x04: return "if";
  case 0x05: return "else";
  case 0x06: return "try";
  case 0x07: return "catch";
  case 0x08: return "throw";
  case 0x09: return "rethrow";
  case 0x0A: return "throw_ref";
  case 0x0B: return "end";
  case 0x0C: return "br";
  case 0x0D: return "br_if";
  case 0x0E: return "br_table";
  case 0x0F: return "return";
  case 0x10: return "call";
  case 0x11: return "call_indirect";
  case 0x12: return "return_call";
  case 0x13: return "return_call_indirect";
  case 0x14: return "call_ref";
  case 0x15: return "return_call_ref";
  case 0x18: return "delegate";
  case 0x19: return "catch_all";
  case 0x1A: return "drop";
  case 0x1B: return "select";
  case 0x1C: return "select";
  case 0x1F: return "try_table";
  case 0x20: return "local.get";
  case 0x21: return "local.set";
  case 0x22: return "local.tee";
  case 0x23: return "global.get";
  case 0x24: return "global.set";
  case 0x25: return "table.get";
  case 0x26: return "table.set";
  case 0x28: return "i32.load";
  case 0x29: return "i64.load";
  case 0x2A: return "f32.load";
  case 0x2B: return "f64.load";
  case 0x2C: return "i32.load8_s";
  case 0x2D: return "i32.load8_u";
  case 0x2E: return "i32.load16_s";
  case 0x2F: return "i32.load16_u";
  case 0x30: return "i64.load8_s";
  case 0x31: return "i64.load8_u";
  case 0x32: return "i64.load16_s";
  case 0x33: return "i64.load16_u";
  case 0x34: return "i64.load32_s";
  case 0x35: return "i64.load32_u";
  case 0x36: return "i32.store";
  case 0x37: return "i64.store";
  case 0x38: return "f32.store";
  case 0x39: return "f64.store";
  case 0x3A: return "i32.store8";
  case 0x3B: return "i32.store16";
  case 0x3C: return "i64.store8";
  case 0x3D: return "i64.store16";
  case 0x3E: return "i64.store32";
  case 0x3F: return "memory.size";
  case 0x40: return "memory.grow";
  case 0x41: return "i32.const";
  case 0x42: return "i64.const";
  case 0x43: return "f32.const";
  case 0x44: return "f64.const";
  case 0x45: return "i32.eqz";
  case 0x46: return "i32.eq";
  case 0x47: return "i32.ne";
  case 0x48: return "i32.lt_s";
  case 0x49: return "i32.lt_u";
  case 0x4A: return "i32.gt_s";
  case 0x4B: return "i32.gt_u";
  case 0x4C: return "i32.le_s";
  case 0x4D: return "i32.le_u";
  case 0x4E: return "i32.ge_s";
  case 0x4F: return "i32.ge_u";
  case 0x50: return "i64.eqz";
  case 0x51: return "i64.eq";
  case 0x52: return "i64.ne";
  case 0x53: return "i64.lt_s";
  case 0x54: return "i64.lt_u";
  case 0x55: return "i64.gt_s";
  case 0x56: return "i64.gt_u";
  case 0x57: return "i64.le_s";
  case 0x58: return "i64.le_u";
  case 0x59: return "i64.ge_s";
  case 0x5A: return "i64.ge_u";
  case 0x5B: return "f32.eq";
  case 0x5C: return "f32.ne";
  case 0x5D: return "f32.lt";
  case 0x5E: return "f32.gt";
  case 0x5F: return "f32.le";
  case 0x60: return "f32.ge";
  case 0x61: return "f64.eq";
  case 0x62: return "f64.ne";
  case 0x63: return "f64.lt";
  case 0x64: return "f64.gt";
  case 0x65: return "f64.le";
  case 0x66: return "f64.ge";
  case 0x67: return "i32.clz";
  case 0x68: return "i32.ctz";
  case 0x69: return "i32.popcnt";
  case 0x6A: return "i32.add";
  case 0x6B: return "i32.sub";
  case 0x6C: return "i32.mul";
  case 0x6D: return "i32.div_s";
  case 0x6E: return "i32.div_u";
  case 0x6F: return "i32.rem_s";
  case 0x70: return "i32.rem_u";
  case 0x71: return "i32.and";
  case 0x72: return "i32.or";
  case 0x73: return "i32.xor";
  case 0x74: return "i32.shl";
  case 0x75: return "i32.shr_s";
  case 0x76: return "i32.shr_u";
  case 0x77: return "i32.rotl";
  case 0x78: return "i32.rotr";
  case 0x79: return "i64.clz";
  case 0x7A: return "i64.ctz";
  case 0x7B: return "i64.popcnt";
  case 0x7C: return "i64.add";
  case 0x7D: return "i64.sub";
  case 0x7E: return "i64.mul";
  case 0x7F: return "i64.div_s";
  case 0x80: return "i64.div_u";
  case 0x81: return "i64.rem_s";
  case 0x82: return "i64.rem_u";
  case 0x83: return "i64.and";
  case 0x84: return "i64.or";
  case 0x85: return "i64.xor";
  case 0x86: return "i64.shl";
  case 0x87: return "i64.shr_s";
  case 0x88: return "i64.shr_u";
  case 0x89: return "i64.rotl";
  case 0x8A: return "i64.rotr";
  case 0x8B: return "f32.abs";
  case 0x8C: return "f32.neg";
  case 0x8D: return "f32.ceil";
  case 0x8E: return "f32.floor";
  case 0x8F: return "f32.trunc";
  case 0x90: return "f32.nearest";
  case 0x91: return "f32.sqrt";
  case 0x92: return "f32.add";
  case 0x93: return "f32.sub";
  case 0x94: return "f32.mul";
  case 0x95: return "f32.div";
  case 0x96: return "f32.min";
  case 0x97: return "f32.max";
  case 0x98: return "f32.copysign";
  case 0x99: return "f64.abs";
  case 0x9A: return "f64.neg";
  case 0x9B: return "f64.ceil";
  case 0x9C: return "f64.floor";
  case 0x9D: return "f64.trunc";
  case 0x9E: return "f64.nearest";
  case 0x9F: return "f64.sqrt";
  case 0xA0: return "f64.add";
  case 0xA1: return "f64.sub";
  case 0xA2: return "f64.mul";
  case 0xA3: return "f64.div";
  case 0xA4: return "f64.min";
  case 0xA5: return "f64.max";
  case 0xA6: return "f64.copysign";
  case 0xA7: return "i32.wrap_i64";
  case 0xA8: return "i32.trunc_f32_s";
  case 0xA9: return "i32.trunc_f32_u";
  case 0xAA: return "i32.trunc_f64_s";
  case 0xAB: return "i32.trunc_f64_u";
  case 0xAC: return "i64.extend_i32_s";
  case 0xAD: return "i64.extend_i32_u";
  case 0xAE: return "i64.trunc_f32_s";
  case 0xAF: return "i64.trunc_f32_u";
  case 0xB0: return "i64.trunc_f64_s";
  case 0xB1: return "i64.trunc_f64_u";
  case 0xB2: return "f32.convert_i32_s";
  case 0xB3: return "f32.convert_i32_u";
  case 0xB4: return "f32.convert_i64_s";
  case 0xB5: return "f32.convert_i64_u";
  case 0xB6: return "f32.demote_f64";
  case 0xB7: return "f64.convert_i32_s";
  case 0xB8: return "f64.convert_i32_u";
  case 0xB9: return "f64.convert_i64_s";
  case 0xBA: return "f64.convert_i64_u";
  case 0xBB: return "f64.promote_f32";
  case 0xBC: return "i32.reinterpret_f32";
  case 0xBD: return "i64.reinterpret_f64";
  case 0xBE: return "f32.reinterpret_i32";
  case 0xBF: return "f64.reinterpret_i64";
  case 0xC0: return "i32.extend8_s";
  case 0xC1: return "i32.extend16_s";
  case 0xC2: return "i64.extend8_s";
  case 0xC3: return "i64.extend16_s";
  case 0xC4: return "i64.extend32_s";
  case 0xD0: return "ref.null";
  case 0xD1: return "ref.is_null";
  case 0xD2: return "ref.func";
  case 0xD3: return "ref.eq";
  case 0xD4: return "ref.as_non_null";
  case 0xD5: return "br_on_null";
  case 0xD6: return "br_on_non_null";
  // 0xFB WasmGC
  case 0xFB00: return "struct.new";
  case 0xFB01: return "struct.new_default";
  case 0xFB02: return "struct.get";
  case 0xFB03: return "struct.get_s";
  case 0xFB04: return "struct.get_u";
  case 0xFB05: return "struct.set";
  case 0xFB06: return "array.new";
  case 0xFB07: return "array.new_default";
  case 0xFB08: return "array.new_fixed";
  case 0xFB09: return "array.new_data";
  case 0xFB0A: return "array.new_elem";
  case 0xFB0B: return "array.get";
  case 0xFB0C: return "array.get_s";
  case 0xFB0D: return "array.get_u";
  case 0xFB0E: return "array.set";
  case 0xFB0F: return "array.len";
  case 0xFB10: return "array.fill";
  case 0xFB11: return "array.copy";
  case 0xFB12: return "array.init_data";
  case 0xFB13: return "array.init_elem";
  case 0xFB14: return "ref.test";
  case 0xFB15: return "ref.test";
  case 0xFB16: return "ref.cast";
  case 0xFB17: return "ref.cast";
  case 0xFB18: return "br_on_cast";
  case 0xFB19: return "br_on_cast_fail";
  case 0xFB1A: return "any.convert_extern";
  case 0xFB1B: return "extern.convert_any";
  case 0xFB1C: return "ref.i31";
  case 0xFB1D: return "i31.get_s";
  case 0xFB1E: return "i31.get_u";
  // 0xFC saturating truncs, bulk memory & table ops
  case 0xFC00: return "i32.trunc_sat_f32_s";
  case 0xFC01: return "i32.trunc_sat_f32_u";
  case 0xFC02: return "i32.trunc_sat_f64_s";
  case 0xFC03: return "i32.trunc_sat_f64_u";
  case 0xFC04: return "i64.trunc_sat_f32_s";
  case 0xFC05: return "i64.trunc_sat_f32_u";
  case 0xFC06: return "i64.trunc_sat_f64_s";
  case 0xFC07: return "i64.trunc_sat_f64_u";
  case 0xFC08: return "memory.init";
  case 0xFC09: return "data.drop";
  case 0xFC0A: return "memory.copy";
  case 0xFC0B: return "memory.fill";
  case 0xFC0C: return "table.init";
  case 0xFC0D: return "elem.drop";
  case 0xFC0E: return "table.copy";
  case 0xFC0F: return "table.grow";
  case 0xFC10: return "table.size";
  case 0xFC11: return "table.fill";
  // 0xFD Fixed-Width SIMD (complete W3C WebAssembly 2.0 spec)
  case 0xFD00: return "v128.load";
  case 0xFD01: return "v128.load8x8_s";
  case 0xFD02: return "v128.load8x8_u";
  case 0xFD03: return "v128.load16x4_s";
  case 0xFD04: return "v128.load16x4_u";
  case 0xFD05: return "v128.load32x2_s";
  case 0xFD06: return "v128.load32x2_u";
  case 0xFD07: return "v128.load8_splat";
  case 0xFD08: return "v128.load16_splat";
  case 0xFD09: return "v128.load32_splat";
  case 0xFD0A: return "v128.load64_splat";
  case 0xFD0B: return "v128.store";
  case 0xFD0C: return "v128.const";
  case 0xFD0D: return "i8x16.shuffle";
  case 0xFD0E: return "i8x16.swizzle";
  case 0xFD0F: return "i8x16.splat";
  case 0xFD10: return "i16x8.splat";
  case 0xFD11: return "i32x4.splat";
  case 0xFD12: return "i64x2.splat";
  case 0xFD13: return "f32x4.splat";
  case 0xFD14: return "f64x2.splat";
  case 0xFD15: return "i8x16.extract_lane_s";
  case 0xFD16: return "i8x16.extract_lane_u";
  case 0xFD17: return "i8x16.replace_lane";
  case 0xFD18: return "i16x8.extract_lane_s";
  case 0xFD19: return "i16x8.extract_lane_u";
  case 0xFD1A: return "i16x8.replace_lane";
  case 0xFD1B: return "i32x4.extract_lane";
  case 0xFD1C: return "i32x4.replace_lane";
  case 0xFD1D: return "i64x2.extract_lane";
  case 0xFD1E: return "i64x2.replace_lane";
  case 0xFD1F: return "f32x4.extract_lane";
  case 0xFD20: return "f32x4.replace_lane";
  case 0xFD21: return "f64x2.extract_lane";
  case 0xFD22: return "f64x2.replace_lane";
  case 0xFD23: return "i8x16.eq";
  case 0xFD24: return "i8x16.ne";
  case 0xFD25: return "i8x16.lt_s";
  case 0xFD26: return "i8x16.lt_u";
  case 0xFD27: return "i8x16.gt_s";
  case 0xFD28: return "i8x16.gt_u";
  case 0xFD29: return "i8x16.le_s";
  case 0xFD2A: return "i8x16.le_u";
  case 0xFD2B: return "i8x16.ge_s";
  case 0xFD2C: return "i8x16.ge_u";
  case 0xFD2D: return "i16x8.eq";
  case 0xFD2E: return "i16x8.ne";
  case 0xFD2F: return "i16x8.lt_s";
  case 0xFD30: return "i16x8.lt_u";
  case 0xFD31: return "i16x8.gt_s";
  case 0xFD32: return "i16x8.gt_u";
  case 0xFD33: return "i16x8.le_s";
  case 0xFD34: return "i16x8.le_u";
  case 0xFD35: return "i16x8.ge_s";
  case 0xFD36: return "i16x8.ge_u";
  case 0xFD37: return "i32x4.eq";
  case 0xFD38: return "i32x4.ne";
  case 0xFD39: return "i32x4.lt_s";
  case 0xFD3A: return "i32x4.lt_u";
  case 0xFD3B: return "i32x4.gt_s";
  case 0xFD3C: return "i32x4.gt_u";
  case 0xFD3D: return "i32x4.le_s";
  case 0xFD3E: return "i32x4.le_u";
  case 0xFD3F: return "i32x4.ge_s";
  case 0xFD40: return "i32x4.ge_u";
  case 0xFD41: return "f32x4.eq";
  case 0xFD42: return "f32x4.ne";
  case 0xFD43: return "f32x4.lt";
  case 0xFD44: return "f32x4.gt";
  case 0xFD45: return "f32x4.le";
  case 0xFD46: return "f32x4.ge";
  case 0xFD47: return "f64x2.eq";
  case 0xFD48: return "f64x2.ne";
  case 0xFD49: return "f64x2.lt";
  case 0xFD4A: return "f64x2.gt";
  case 0xFD4B: return "f64x2.le";
  case 0xFD4C: return "f64x2.ge";
  case 0xFD4D: return "v128.not";
  case 0xFD4E: return "v128.and";
  case 0xFD4F: return "v128.andnot";
  case 0xFD50: return "v128.or";
  case 0xFD51: return "v128.xor";
  case 0xFD52: return "v128.bitselect";
  case 0xFD53: return "v128.any_true";
  case 0xFD54: return "v128.load8_lane";
  case 0xFD55: return "v128.load16_lane";
  case 0xFD56: return "v128.load32_lane";
  case 0xFD57: return "v128.load64_lane";
  case 0xFD58: return "v128.store8_lane";
  case 0xFD59: return "v128.store16_lane";
  case 0xFD5A: return "v128.store32_lane";
  case 0xFD5B: return "v128.store64_lane";
  case 0xFD5C: return "v128.load32_zero";
  case 0xFD5D: return "v128.load64_zero";
  case 0xFD5E: return "f32x4.demote_f64x2_zero";
  case 0xFD5F: return "f64x2.promote_low_f32x4";
  case 0xFD60: return "i8x16.abs";
  case 0xFD61: return "i8x16.neg";
  case 0xFD62: return "i8x16.popcnt";
  case 0xFD63: return "i8x16.all_true";
  case 0xFD64: return "i8x16.bitmask";
  case 0xFD65: return "i8x16.narrow_i16x8_s";
  case 0xFD66: return "i8x16.narrow_i16x8_u";
  case 0xFD67: return "f32x4.ceil";
  case 0xFD68: return "f32x4.floor";
  case 0xFD69: return "f32x4.trunc";
  case 0xFD6A: return "f32x4.nearest";
  case 0xFD6B: return "i8x16.shl";
  case 0xFD6C: return "i8x16.shr_s";
  case 0xFD6D: return "i8x16.shr_u";
  case 0xFD6E: return "i8x16.add";
  case 0xFD6F: return "i8x16.add_sat_s";
  case 0xFD70: return "i8x16.add_sat_u";
  case 0xFD71: return "i8x16.sub";
  case 0xFD72: return "i8x16.sub_sat_s";
  case 0xFD73: return "i8x16.sub_sat_u";
  case 0xFD74: return "f64x2.ceil";
  case 0xFD75: return "f64x2.floor";
  case 0xFD76: return "i8x16.min_s";
  case 0xFD77: return "i8x16.min_u";
  case 0xFD78: return "i8x16.max_s";
  case 0xFD79: return "i8x16.max_u";
  case 0xFD7A: return "f64x2.trunc";
  case 0xFD7B: return "i8x16.avgr_u";
  case 0xFD7C: return "i16x8.extadd_pairwise_i8x16_s";
  case 0xFD7D: return "i16x8.extadd_pairwise_i8x16_u";
  case 0xFD7E: return "i32x4.extadd_pairwise_i16x8_s";
  case 0xFD7F: return "i32x4.extadd_pairwise_i16x8_u";
  case 0xFD80: return "i16x8.abs";
  case 0xFD81: return "i16x8.neg";
  case 0xFD82: return "i16x8.q15mulr_sat_s";
  case 0xFD83: return "i16x8.all_true";
  case 0xFD84: return "i16x8.bitmask";
  case 0xFD85: return "i16x8.narrow_i32x4_s";
  case 0xFD86: return "i16x8.narrow_i32x4_u";
  case 0xFD87: return "i16x8.extend_low_i8x16_s";
  case 0xFD88: return "i16x8.extend_high_i8x16_s";
  case 0xFD89: return "i16x8.extend_low_i8x16_u";
  case 0xFD8A: return "i16x8.extend_high_i8x16_u";
  case 0xFD8B: return "i16x8.shl";
  case 0xFD8C: return "i16x8.shr_s";
  case 0xFD8D: return "i16x8.shr_u";
  case 0xFD8E: return "i16x8.add";
  case 0xFD8F: return "i16x8.add_sat_s";
  case 0xFD90: return "i16x8.add_sat_u";
  case 0xFD91: return "i16x8.sub";
  case 0xFD92: return "i16x8.sub_sat_s";
  case 0xFD93: return "i16x8.sub_sat_u";
  case 0xFD94: return "f64x2.nearest";
  case 0xFD95: return "i16x8.mul";
  case 0xFD96: return "i16x8.min_s";
  case 0xFD97: return "i16x8.min_u";
  case 0xFD98: return "i16x8.max_s";
  case 0xFD99: return "i16x8.max_u";
  case 0xFD9B: return "i16x8.avgr_u";
  case 0xFD9C: return "i16x8.extmul_low_i8x16_s";
  case 0xFD9D: return "i16x8.extmul_high_i8x16_s";
  case 0xFD9E: return "i16x8.extmul_low_i8x16_u";
  case 0xFD9F: return "i16x8.extmul_high_i8x16_u";
  case 0xFDA0: return "i32x4.abs";
  case 0xFDA1: return "i32x4.neg";
  case 0xFDA3: return "i32x4.all_true";
  case 0xFDA4: return "i32x4.bitmask";
  case 0xFDA7: return "i32x4.extend_low_i16x8_s";
  case 0xFDA8: return "i32x4.extend_high_i16x8_s";
  case 0xFDA9: return "i32x4.extend_low_i16x8_u";
  case 0xFDAA: return "i32x4.extend_high_i16x8_u";
  case 0xFDAB: return "i32x4.shl";
  case 0xFDAC: return "i32x4.shr_s";
  case 0xFDAD: return "i32x4.shr_u";
  case 0xFDAE: return "i32x4.add";
  case 0xFDB1: return "i32x4.sub";
  case 0xFDB5: return "i32x4.mul";
  case 0xFDB6: return "i32x4.min_s";
  case 0xFDB7: return "i32x4.min_u";
  case 0xFDB8: return "i32x4.max_s";
  case 0xFDB9: return "i32x4.max_u";
  case 0xFDBA: return "i32x4.dot_i16x8_s";
  case 0xFDBC: return "i32x4.extmul_low_i16x8_s";
  case 0xFDBD: return "i32x4.extmul_high_i16x8_s";
  case 0xFDBE: return "i32x4.extmul_low_i16x8_u";
  case 0xFDBF: return "i32x4.extmul_high_i16x8_u";
  case 0xFDC0: return "i64x2.abs";
  case 0xFDC1: return "i64x2.neg";
  case 0xFDC3: return "i64x2.all_true";
  case 0xFDC4: return "i64x2.bitmask";
  case 0xFDC7: return "i64x2.extend_low_i32x4_s";
  case 0xFDC8: return "i64x2.extend_high_i32x4_s";
  case 0xFDC9: return "i64x2.extend_low_i32x4_u";
  case 0xFDCA: return "i64x2.extend_high_i32x4_u";
  case 0xFDCB: return "i64x2.shl";
  case 0xFDCC: return "i64x2.shr_s";
  case 0xFDCD: return "i64x2.shr_u";
  case 0xFDCE: return "i64x2.add";
  case 0xFDD1: return "i64x2.sub";
  case 0xFDD5: return "i64x2.mul";
  case 0xFDD6: return "i64x2.eq";
  case 0xFDD7: return "i64x2.ne";
  case 0xFDD8: return "i64x2.lt_s";
  case 0xFDD9: return "i64x2.gt_s";
  case 0xFDDA: return "i64x2.le_s";
  case 0xFDDB: return "i64x2.ge_s";
  case 0xFDDC: return "i64x2.extmul_low_i32x4_s";
  case 0xFDDD: return "i64x2.extmul_high_i32x4_s";
  case 0xFDDE: return "i64x2.extmul_low_i32x4_u";
  case 0xFDDF: return "i64x2.extmul_high_i32x4_u";
  case 0xFDE0: return "f32x4.abs";
  case 0xFDE1: return "f32x4.neg";
  case 0xFDE3: return "f32x4.sqrt";
  case 0xFDE4: return "f32x4.add";
  case 0xFDE5: return "f32x4.sub";
  case 0xFDE6: return "f32x4.mul";
  case 0xFDE7: return "f32x4.div";
  case 0xFDE8: return "f32x4.min";
  case 0xFDE9: return "f32x4.max";
  case 0xFDEA: return "f32x4.pmin";
  case 0xFDEB: return "f32x4.pmax";
  case 0xFDEC: return "f64x2.abs";
  case 0xFDED: return "f64x2.neg";
  case 0xFDEF: return "f64x2.sqrt";
  case 0xFDF0: return "f64x2.add";
  case 0xFDF1: return "f64x2.sub";
  case 0xFDF2: return "f64x2.mul";
  case 0xFDF3: return "f64x2.div";
  case 0xFDF4: return "f64x2.min";
  case 0xFDF5: return "f64x2.max";
  case 0xFDF6: return "f64x2.pmin";
  case 0xFDF7: return "f64x2.pmax";
  case 0xFDF8: return "i32x4.trunc_sat_f32x4_s";
  case 0xFDF9: return "i32x4.trunc_sat_f32x4_u";
  case 0xFDFA: return "f32x4.convert_i32x4_s";
  case 0xFDFB: return "f32x4.convert_i32x4_u";
  case 0xFDFC: return "i32x4.trunc_sat_f64x2_s_zero";
  case 0xFDFD: return "i32x4.trunc_sat_f64x2_u_zero";
  case 0xFDFE: return "f64x2.convert_low_i32x4_s";
  case 0xFDFF: return "f64x2.convert_low_i32x4_u";
  // 0xFD Relaxed SIMD (0x100..0x113 -> 0x1FD00..0x1FD13)
  case 0x1FD00: return "i8x16.relaxed_swizzle";
  case 0x1FD01: return "i32x4.relaxed_trunc_f32x4_s";
  case 0x1FD02: return "i32x4.relaxed_trunc_f32x4_u";
  case 0x1FD03: return "i32x4.relaxed_trunc_f64x2_s_zero";
  case 0x1FD04: return "i32x4.relaxed_trunc_f64x2_u_zero";
  case 0x1FD05: return "f32x4.relaxed_madd";
  case 0x1FD06: return "f32x4.relaxed_nmadd";
  case 0x1FD07: return "f64x2.relaxed_madd";
  case 0x1FD08: return "f64x2.relaxed_nmadd";
  case 0x1FD09: return "i8x16.relaxed_laneselect";
  case 0x1FD0A: return "i16x8.relaxed_laneselect";
  case 0x1FD0B: return "i32x4.relaxed_laneselect";
  case 0x1FD0C: return "i64x2.relaxed_laneselect";
  case 0x1FD0D: return "f32x4.relaxed_min";
  case 0x1FD0E: return "f32x4.relaxed_max";
  case 0x1FD0F: return "f64x2.relaxed_min";
  case 0x1FD10: return "f64x2.relaxed_max";
  case 0x1FD11: return "i16x8.relaxed_q15mulr_s";
  case 0x1FD12: return "i16x8.relaxed_dot_i8x16_i7x16_s";
  case 0x1FD13: return "i32x4.relaxed_dot_i8x16_i7x16_add_s";
  // 0xFE Threads / Atomics
  case 0xFE00: return "memory.atomic.notify";
  case 0xFE01: return "memory.atomic.wait32";
  case 0xFE02: return "memory.atomic.wait64";
  case 0xFE03: return "atomic.fence";
  case 0xFE10: return "i32.atomic.load";
  case 0xFE11: return "i64.atomic.load";
  case 0xFE12: return "i32.atomic.load8_u";
  case 0xFE13: return "i32.atomic.load16_u";
  case 0xFE14: return "i64.atomic.load8_u";
  case 0xFE15: return "i64.atomic.load16_u";
  case 0xFE16: return "i64.atomic.load32_u";
  case 0xFE17: return "i32.atomic.store";
  case 0xFE18: return "i64.atomic.store";
  case 0xFE19: return "i32.atomic.store8";
  case 0xFE1A: return "i32.atomic.store16";
  case 0xFE1B: return "i64.atomic.store8";
  case 0xFE1C: return "i64.atomic.store16";
  case 0xFE1D: return "i64.atomic.store32";
  case 0xFE1E: return "i32.atomic.rmw.add";
  case 0xFE1F: return "i64.atomic.rmw.add";
  case 0xFE20: return "i32.atomic.rmw8.add_u";
  case 0xFE21: return "i32.atomic.rmw16.add_u";
  case 0xFE22: return "i64.atomic.rmw8.add_u";
  case 0xFE23: return "i64.atomic.rmw16.add_u";
  case 0xFE24: return "i64.atomic.rmw32.add_u";
  case 0xFE25: return "i32.atomic.rmw.sub";
  case 0xFE26: return "i64.atomic.rmw.sub";
  case 0xFE27: return "i32.atomic.rmw8.sub_u";
  case 0xFE28: return "i32.atomic.rmw16.sub_u";
  case 0xFE29: return "i64.atomic.rmw8.sub_u";
  case 0xFE2A: return "i64.atomic.rmw16.sub_u";
  case 0xFE2B: return "i64.atomic.rmw32.sub_u";
  case 0xFE2C: return "i32.atomic.rmw.and";
  case 0xFE2D: return "i64.atomic.rmw.and";
  case 0xFE2E: return "i32.atomic.rmw8.and_u";
  case 0xFE2F: return "i32.atomic.rmw16.and_u";
  case 0xFE30: return "i64.atomic.rmw8.and_u";
  case 0xFE31: return "i64.atomic.rmw16.and_u";
  case 0xFE32: return "i64.atomic.rmw32.and_u";
  case 0xFE33: return "i32.atomic.rmw.or";
  case 0xFE34: return "i64.atomic.rmw.or";
  case 0xFE35: return "i32.atomic.rmw8.or_u";
  case 0xFE36: return "i32.atomic.rmw16.or_u";
  case 0xFE37: return "i64.atomic.rmw8.or_u";
  case 0xFE38: return "i64.atomic.rmw16.or_u";
  case 0xFE39: return "i64.atomic.rmw32.or_u";
  case 0xFE3A: return "i32.atomic.rmw.xor";
  case 0xFE3B: return "i64.atomic.rmw.xor";
  case 0xFE3C: return "i32.atomic.rmw8.xor_u";
  case 0xFE3D: return "i32.atomic.rmw16.xor_u";
  case 0xFE3E: return "i64.atomic.rmw8.xor_u";
  case 0xFE3F: return "i64.atomic.rmw16.xor_u";
  case 0xFE40: return "i64.atomic.rmw32.xor_u";
  case 0xFE41: return "i32.atomic.rmw.xchg";
  case 0xFE42: return "i64.atomic.rmw.xchg";
  case 0xFE43: return "i32.atomic.rmw8.xchg_u";
  case 0xFE44: return "i32.atomic.rmw16.xchg_u";
  case 0xFE45: return "i64.atomic.rmw8.xchg_u";
  case 0xFE46: return "i64.atomic.rmw16.xchg_u";
  case 0xFE47: return "i64.atomic.rmw32.xchg_u";
  case 0xFE48: return "i32.atomic.rmw.cmpxchg";
  case 0xFE49: return "i64.atomic.rmw.cmpxchg";
  case 0xFE4A: return "i32.atomic.rmw8.cmpxchg_u";
  case 0xFE4B: return "i32.atomic.rmw16.cmpxchg_u";
  case 0xFE4C: return "i64.atomic.rmw8.cmpxchg_u";
  case 0xFE4D: return "i64.atomic.rmw16.cmpxchg_u";
  case 0xFE4E: return "i64.atomic.rmw32.cmpxchg_u";
  default:
    return "";
  }
}

namespace {

std::string resolveFuncName(const Module &mod, uint32_t idx,
                            const WATPrintOptions &opts) {
  if (opts.funcNames) {
    auto it = opts.funcNames->find(idx);
    if (it != opts.funcNames->end() && !it->second.empty())
      return it->second;
  }
  return mod.funcDisplayName(idx);
}

std::string resolveGlobalName(const Module &mod, uint32_t idx,
                              const WATPrintOptions &opts) {
  if (opts.globalNames) {
    auto it = opts.globalNames->find(idx);
    if (it != opts.globalNames->end() && !it->second.empty())
      return it->second;
  }
  return mod.globalDisplayName(idx);
}

void printBlockType(llvm::raw_ostream &os, const Module &mod, int64_t bt) {
  if (bt == -64)
    return;
  if (bt < 0) {
    ValType vt = static_cast<ValType>(bt & 0x7F);
    os << " (result " << valTypeName(vt) << ")";
    return;
  }
  uint32_t tidx = static_cast<uint32_t>(bt);
  os << " (type " << tidx << ")";
  if (tidx < mod.types.size()) {
    const FuncType &ft = mod.types[tidx];
    for (ValType p : ft.params) os << " (param " << valTypeName(p) << ")";
    for (ValType r : ft.results) os << " (result " << valTypeName(r) << ")";
  }
}

void printMemArg(llvm::raw_ostream &os, const Insn &ins, uint32_t naturalAlign) {
  if (ins.memIdx() != 0)
    os << " " << ins.memIdx();
  if (ins.imm != 0)
    os << " offset=" << static_cast<uint64_t>(ins.imm);
  uint32_t align = ins.memAlign();
  if (align != naturalAlign && align < 30)
    os << " align=" << (1u << align);
}

uint32_t naturalLog2Align(uint32_t opcode) {
  switch (opcode) {
  case op::I32Load8S: case op::I32Load8U: case op::I64Load8S: case op::I64Load8U:
  case op::I32Store8: case op::I64Store8:
  case op::I32AtomicLoad8U: case op::I64AtomicLoad8U:
  case op::I32AtomicStore8: case op::I64AtomicStore8:
    return 0;
  case op::I32Load16S: case op::I32Load16U: case op::I64Load16S: case op::I64Load16U:
  case op::I32Store16: case op::I64Store16:
  case op::I32AtomicLoad16U: case op::I64AtomicLoad16U:
  case op::I32AtomicStore16: case op::I64AtomicStore16:
    return 1;
  case op::I32Load: case op::F32Load: case op::I64Load32S: case op::I64Load32U:
  case op::I32Store: case op::F32Store: case op::I64Store32:
  case op::MemoryAtomicNotify: case op::MemoryAtomicWait32:
  case op::I32AtomicLoad: case op::I64AtomicLoad32U:
  case op::I32AtomicStore: case op::I64AtomicStore32:
    return 2;
  case op::I64Load: case op::F64Load: case op::I64Store: case op::F64Store:
  case op::MemoryAtomicWait64: case op::I64AtomicLoad: case op::I64AtomicStore:
    return 3;
  default:
    if ((opcode & 0xFF00u) == op::PrefixFE) {
      uint32_t sub = opcode & 0xFFu;
      if (sub >= 0x1E && sub <= 0x4E) {
        uint32_t lane = (sub - 0x1E) % 7;
        // 0: i32 (4B), 1: i64 (8B), 2: i32.8 (1B), 3: i32.16 (2B),
        // 4: i64.8 (1B), 5: i64.16 (2B), 6: i64.32 (4B)
        static const uint32_t kAlign[7] = {2, 3, 0, 1, 0, 1, 2};
        return kAlign[lane];
      }
    }
    return 4; // v128
  }
}

void printInsn(llvm::raw_ostream &os, const Module &mod, const FuncBody *fn,
               const Insn &ins, const WATPrintOptions &opts) {
  llvm::StringRef mn = opcodeName(ins.opcode);
  if (!mn.empty())
    os << mn;
  else
    os << formatv("op_0x{0:x}", ins.opcode);

  switch (ins.opcode) {
  case op::Block:
  case op::Loop:
  case op::If:
  case op::Try:
    printBlockType(os, mod, ins.imm);
    break;
  case op::TryTable:
    printBlockType(os, mod, ins.imm);
    if (fn && ins.imm2 < fn->tryTables.size()) {
      for (const TryTableClause &cl : fn->tryTables[ins.imm2].clauses) {
        if (cl.kind == 0)
          os << " (catch " << cl.tagIdx << " " << cl.labelIdx << ")";
        else if (cl.kind == 1)
          os << " (catch_ref " << cl.tagIdx << " " << cl.labelIdx << ")";
        else if (cl.kind == 2)
          os << " (catch_all " << cl.labelIdx << ")";
        else
          os << " (catch_all_ref " << cl.labelIdx << ")";
      }
    }
    break;
  case op::Br:
  case op::BrIf:
  case op::BrOnNull:
  case op::BrOnNonNull:
  case op::Catch:
  case op::Throw:
  case op::Rethrow:
  case op::Delegate:
  case op::CallRef:
  case op::ReturnCallRef:
  case op::MemorySize:
  case op::MemoryGrow:
  case op::TableGet:
  case op::TableSet:
  case op::DataDrop:
  case op::ElemDrop:
  case op::TableGrow:
  case op::TableSize:
  case op::TableFill:
    if (ins.opcode == op::MemorySize || ins.opcode == op::MemoryGrow) {
      if (ins.imm != 0) os << " " << ins.imm;
    } else {
      os << " " << ins.imm;
    }
    break;
  case op::BrTable:
    if (fn && static_cast<size_t>(ins.imm) < fn->brTables.size()) {
      const auto &bt = fn->brTables[ins.imm];
      for (uint32_t t : bt.targets)
        os << " " << t;
      os << " " << bt.defaultTarget;
    }
    break;
  case op::Call:
  case op::ReturnCall:
  case op::RefFunc:
    os << " $" << resolveFuncName(mod, static_cast<uint32_t>(ins.imm), opts)
       << " (; " << ins.imm << " ;)";
    break;
  case op::CallIndirect:
  case op::ReturnCallIndirect:
    if (ins.imm2 != 0)
      os << " " << ins.imm2;
    os << " (type " << ins.imm << ")";
    if (static_cast<size_t>(ins.imm) < mod.types.size())
      os << " (; " << mod.types[ins.imm].format() << " ;)";
    break;
  case op::LocalGet:
  case op::LocalSet:
  case op::LocalTee:
    os << " " << ins.imm;
    if (fn) {
      std::string ln = mod.localDisplayName(fn->funcIdx, static_cast<uint32_t>(ins.imm));
      if (!ln.empty() && ln[0] != 'p' && ln[0] != 'l')
        os << " (; $" << ln << " ;)";
    }
    break;
  case op::GlobalGet:
  case op::GlobalSet:
    os << " $" << resolveGlobalName(mod, static_cast<uint32_t>(ins.imm), opts)
       << " (; " << ins.imm << " ;)";
    break;
  case op::I32Const:
    os << " " << static_cast<int32_t>(ins.imm);
    break;
  case op::I64Const:
    os << " " << ins.imm;
    break;
  case op::F32Const: {
    float f = 0;
    uint32_t bits = static_cast<uint32_t>(ins.imm);
    std::memcpy(&f, &bits, 4);
    if (std::isnan(f))
      os << formatv(" nan:0x{0:x}", bits & 0x7FFFFFu);
    else
      os << " " << llvm::format("%g", static_cast<double>(f));
    break;
  }
  case op::F64Const: {
    double d = 0;
    uint64_t bits = static_cast<uint64_t>(ins.imm);
    std::memcpy(&d, &bits, 8);
    if (std::isnan(d))
      os << formatv(" nan:0x{0:x}", bits & 0x000FFFFFFFFFFFFFull);
    else
      os << " " << llvm::format("%g", d);
    break;
  }
  case op::RefNull:
    os << " " << (static_cast<ValType>(ins.imm) == ValType::ExternRef ? "extern" : "func");
    break;
  case op::SelectT:
    os << " (result " << valTypeName(static_cast<ValType>(ins.imm)) << ")";
    break;
  case op::MemoryInit:
  case op::TableInit:
  case op::MemoryCopy:
  case op::TableCopy:
    os << " " << ins.imm << " " << ins.imm2;
    break;
  case op::I32Load: case op::I64Load: case op::F32Load: case op::F64Load:
  case op::I32Load8S: case op::I32Load8U: case op::I32Load16S: case op::I32Load16U:
  case op::I64Load8S: case op::I64Load8U: case op::I64Load16S: case op::I64Load16U:
  case op::I64Load32S: case op::I64Load32U:
  case op::I32Store: case op::I64Store: case op::F32Store: case op::F64Store:
  case op::I32Store8: case op::I32Store16:
  case op::I64Store8: case op::I64Store16: case op::I64Store32:
    printMemArg(os, ins, naturalLog2Align(ins.opcode));
    break;
  default:
    if ((ins.opcode & 0xFF00u) == op::PrefixFD && (ins.opcode >> 16) == 0) {
      uint8_t sub = static_cast<uint8_t>(ins.opcode & 0xFF);
      if (sub <= 0x0B || sub == 0x5C || sub == 0x5D)
        printMemArg(os, ins, 4);
      else if (sub >= 0x54 && sub <= 0x5B) {
        printMemArg(os, ins, 0);
        os << " " << static_cast<unsigned>(ins.laneIdx());
      } else if ((sub == 0x0C || sub == 0x0D) && fn &&
                 static_cast<size_t>(ins.imm) < fn->v128Imms.size()) {
        if (sub == 0x0C) os << " i8x16";
        for (uint8_t b : fn->v128Imms[ins.imm])
          os << " " << static_cast<unsigned>(b);
      } else if (sub >= 0x15 && sub <= 0x22) {
        os << " " << ins.imm;
      }
    } else if ((ins.opcode & 0xFF00u) == op::PrefixFE) {
      uint8_t sub = static_cast<uint8_t>(ins.opcode & 0xFF);
      if (sub != 0x03)
        printMemArg(os, ins, naturalLog2Align(ins.opcode));
    } else if ((ins.opcode & 0xFF00u) == op::PrefixFB) {
      uint8_t sub = static_cast<uint8_t>(ins.opcode & 0xFF);
      if ((sub >= 0x02 && sub <= 0x05) || (sub >= 0x08 && sub <= 0x0A) ||
          (sub >= 0x11 && sub <= 0x13))
        os << " " << ins.imm << " " << ins.imm2;
      else if (sub == 0x00 || sub == 0x01 || sub == 0x06 || sub == 0x07 ||
               (sub >= 0x0B && sub <= 0x0E) || sub == 0x10 ||
               (sub >= 0x14 && sub <= 0x19))
        os << " " << ins.imm;
    }
    break;
  }
}

void printExprInline(llvm::raw_ostream &os, const Module &mod,
                     llvm::ArrayRef<Insn> expr, const WATPrintOptions &opts) {
  bool first = true;
  for (const Insn &ins : expr) {
    if (ins.opcode == op::End)
      continue;
    if (!first) os << " ";
    first = false;
    os << "(";
    printInsn(os, mod, nullptr, ins, opts);
    os << ")";
  }
}

} // namespace

WATOutput kraftwerk::wasm::printFunctionWAT(const Module &mod, uint32_t funcIdx,
                                            const WATPrintOptions &opts) {
  WATOutput out;
  llvm::raw_string_ostream os(out.text);
  auto emitLine = [&](uint32_t off, llvm::StringRef line) {
    if (opts.showOffsets && off)
      os << formatv("{0:x-6}  ", off);
    os << line;
    if (opts.comments && off) {
      auto cit = opts.comments->find(off);
      if (cit != opts.comments->end() && !cit->second.empty())
        os << "  ;; " << cit->second;
    }
    os << "\n";
    out.lineOffsets.push_back(off);
  };

  const FuncBody *fn = mod.funcBody(funcIdx);
  const FuncType *ft = mod.funcType(funcIdx);
  if (!fn || !ft) {
    emitLine(0, "(; imported or invalid function ;)");
    return out;
  }

  std::string hdr;
  llvm::raw_string_ostream hos(hdr);
  hos << "(func $" << resolveFuncName(mod, funcIdx, opts) << " (type " << fn->typeIdx << ")";
  for (size_t i = 0; i < ft->params.size(); ++i)
    hos << " (param $" << mod.localDisplayName(funcIdx, i) << " " << valTypeName(ft->params[i]) << ")";
  for (ValType r : ft->results)
    hos << " (result " << valTypeName(r) << ")";
  emitLine(fn->fileOffset, hos.str());

  if (!fn->locals.empty()) {
    std::string locLine = "  (local";
    for (ValType lt : fn->locals) {
      locLine += " ";
      locLine += valTypeName(lt);
    }
    locLine += ")";
    emitLine(fn->fileOffset, locLine);
  }

  unsigned indent = 1;
  for (size_t i = 0; i < fn->insns.size(); ++i) {
    const Insn &ins = fn->insns[i];
    // Final function-closing `end` prints as `)`.
    if (i + 1 == fn->insns.size() && ins.opcode == op::End && indent == 1) {
      emitLine(ins.offset, ")");
      break;
    }
    if ((ins.opcode == op::End || ins.opcode == op::Else ||
         ins.opcode == op::Catch || ins.opcode == op::CatchAll ||
         ins.opcode == op::Delegate) &&
        indent > 1)
      --indent;
    std::string line(indent * 2, ' ');
    llvm::raw_string_ostream los(line);
    printInsn(los, mod, fn, ins, opts);
    emitLine(ins.offset, los.str());
    if (ins.opcode == op::Block || ins.opcode == op::Loop ||
        ins.opcode == op::If || ins.opcode == op::Else ||
        ins.opcode == op::Try || ins.opcode == op::TryTable ||
        ins.opcode == op::Catch || ins.opcode == op::CatchAll)
      ++indent;
  }
  return out;
}

std::string kraftwerk::wasm::printModuleWAT(const Module &mod,
                                            const WATPrintOptions &opts) {
  std::string out;
  llvm::raw_string_ostream os(out);
  os << "(module";
  if (!mod.names.moduleName.empty())
    os << " $" << mod.names.moduleName;
  os << "\n";

  for (size_t i = 0; i < mod.types.size(); ++i) {
    os << "  (type (;" << i << ";) (func";
    for (ValType p : mod.types[i].params) os << " (param " << valTypeName(p) << ")";
    for (ValType r : mod.types[i].results) os << " (result " << valTypeName(r) << ")";
    os << "))\n";
  }
  for (const Import &imp : mod.imports) {
    os << "  (import \"" << imp.module << "\" \"" << imp.name << "\" ";
    switch (imp.kind) {
    case ExternKind::Func:
      os << "(func (type " << imp.typeIdx << "))";
      break;
    case ExternKind::Table:
      os << "(table " << imp.limits.min;
      if (imp.limits.hasMax) os << " " << imp.limits.max;
      os << " " << valTypeName(imp.elemType) << ")";
      break;
    case ExternKind::Memory:
      os << "(memory " << imp.limits.min;
      if (imp.limits.hasMax) os << " " << imp.limits.max;
      os << ")";
      break;
    case ExternKind::Global:
      os << "(global ";
      if (imp.globalMutable) os << "(mut " << valTypeName(imp.globalType) << ")";
      else os << valTypeName(imp.globalType);
      os << ")";
      break;
    case ExternKind::Tag:
      os << "(tag (type " << imp.typeIdx << "))";
      break;
    }
    os << ")\n";
  }
  for (size_t i = 0; i < mod.tables.size(); ++i) {
    os << "  (table (;" << (mod.importedTableCount + i) << ";) "
       << mod.tables[i].limits.min;
    if (mod.tables[i].limits.hasMax) os << " " << mod.tables[i].limits.max;
    os << " " << valTypeName(mod.tables[i].elemType) << ")\n";
  }
  for (size_t i = 0; i < mod.memories.size(); ++i) {
    os << "  (memory (;" << (mod.importedMemoryCount + i) << ";) "
       << mod.memories[i].limits.min;
    if (mod.memories[i].limits.hasMax) os << " " << mod.memories[i].limits.max;
    os << ")\n";
  }
  for (size_t i = 0; i < mod.globals.size(); ++i) {
    uint32_t gidx = mod.importedGlobalCount + static_cast<uint32_t>(i);
    const Global &g = mod.globals[i];
    os << "  (global $" << resolveGlobalName(mod, gidx, opts) << " (;" << gidx << ";) ";
    if (g.isMutable) os << "(mut " << valTypeName(g.type) << ") ";
    else os << valTypeName(g.type) << " ";
    printExprInline(os, mod, g.init, opts);
    os << ")\n";
  }
  for (const Export &ex : mod.exports) {
    const char *k = ex.kind == ExternKind::Func ? "func"
                    : ex.kind == ExternKind::Table ? "table"
                    : ex.kind == ExternKind::Memory ? "memory"
                    : ex.kind == ExternKind::Tag ? "tag"
                                                 : "global";
    os << "  (export \"" << ex.name << "\" (" << k << " " << ex.index << "))\n";
  }
  if (mod.startFunc)
    os << "  (start " << *mod.startFunc << ")\n";

  for (const FuncBody &fn : mod.functions) {
    WATOutput fwat = printFunctionWAT(mod, fn.funcIdx, opts);
    llvm::StringRef rem(fwat.text);
    while (!rem.empty()) {
      auto [line, rest] = rem.split('\n');
      os << "  " << line << "\n";
      rem = rest;
    }
  }

  for (size_t i = 0; i < mod.dataSegments.size(); ++i) {
    const DataSegment &ds = mod.dataSegments[i];
    os << "  (data (;" << i << ";) ";
    if (!ds.passive) {
      printExprInline(os, mod, ds.offset, opts);
      os << " ";
    }
    os << "\"" << ds.bytes.size() << " bytes\")\n";
  }
  os << ")\n";
  return out;
}

std::string kraftwerk::wasm::printSectionsSummary(const Module &mod) {
  std::string out;
  llvm::raw_string_ostream os(out);
  os << "WebAssembly module (version " << mod.version << ", " << mod.fileSize << " bytes)\n";
  os << "  types:     " << mod.types.size() << "\n";
  os << "  imports:   " << mod.imports.size()
     << " (funcs=" << mod.importedFuncCount
     << ", tables=" << mod.importedTableCount
     << ", memories=" << mod.importedMemoryCount
     << ", globals=" << mod.importedGlobalCount << ")\n";
  os << "  functions: " << mod.functions.size() << " defined ("
     << mod.totalFuncCount() << " total)\n";
  os << "  tables:    " << mod.tables.size() << "\n";
  os << "  memories:  " << mod.memories.size() << "\n";
  os << "  globals:   " << mod.globals.size() << "\n";
  os << "  exports:   " << mod.exports.size() << "\n";
  if (mod.startFunc)
    os << "  start:     func " << *mod.startFunc << " (" << mod.funcDisplayName(*mod.startFunc) << ")\n";
  os << "  elements:  " << mod.elements.size() << "\n";
  uint64_t totalData = 0;
  for (const auto &d : mod.dataSegments) totalData += d.bytes.size();
  os << "  data:      " << mod.dataSegments.size() << " segments (" << totalData << " bytes)\n";
  if (!mod.customSections.empty()) {
    os << "  custom:    ";
    for (size_t i = 0; i < mod.customSections.size(); ++i) {
      if (i) os << ", ";
      os << mod.customSections[i].name << " (" << mod.customSections[i].bytes.size() << "B)";
    }
    os << "\n";
  }
  if (auto sp = mod.findStackPointerGlobal())
    os << "  stack ptr: global " << *sp << " (" << mod.globalDisplayName(*sp) << ")\n";
  return out;
}
