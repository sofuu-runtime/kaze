/* kaze_rt_abi.h — the frozen C ABI of the shared Kaze runtime (Plan 35 U0).
 *
 * Plan 35 gives Kaze one runtime ABI shared by every backend: the QBE native
 * encoder (kir_to_qbe), the C99 encoder (kir_to_c99) and the KazeBC v6 VM
 * (kir_to_bc) all link against dist/kaze_rt.c. This header names that ABI
 * (kaze_rt_abi_v1) and pins the layout of every runtime struct that crosses
 * the compiler/runtime boundary, so a field reorder, a type width change or a
 * different pointer/float shape fails the build instead of corrupting memory
 * at run time.
 *
 * Three shapes are supported and checked:
 *   - 64-bit:                  8-byte pointers, 8-byte kaze_float_t.
 *   - 32-bit, default float:  4-byte pointers, 4-byte kaze_float_t.
 *   - 32-bit, KAZE_USE_DOUBLE: 4-byte pointers, 8-byte kaze_float_t
 *     (the wasm32 and Cortex-M builds).
 *
 * C99 has no _Static_assert; KAZE_STATIC_ASSERT from kaze_rt.h is the
 * negative-array-length form every compiler accepts. Every assert name is
 * distinct from kaze_rt.h's own, so including both in one translation unit is
 * always safe.
 */
#ifndef KAZE_RT_ABI_H
#define KAZE_RT_ABI_H

#include <stddef.h>
#include "kaze_rt.h"

#define KAZE_RT_ABI_V1 1
#define KAZE_RT_ABI_NAME "kaze_rt_abi_v1"

/* ---- widths the whole ABI assumes ------------------------------------- */

KAZE_STATIC_ASSERT(sizeof(size_t) == sizeof(void *), abi_size_t_matches_pointer);
KAZE_STATIC_ASSERT(sizeof(kaze_float_t) == 4 || sizeof(kaze_float_t) == 8, abi_float_width);

/* ---- linear bump arena ------------------------------------------------- */

KAZE_STATIC_ASSERT(offsetof(kaze_arena_block_t, next) == 0, abi_arena_block_next);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_block_t, raw) == sizeof(void *), abi_arena_block_raw);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_block_t, data) == 2 * sizeof(void *), abi_arena_block_data);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_block_t, cap) == 3 * sizeof(void *), abi_arena_block_cap);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_block_t, used) == 4 * sizeof(void *), abi_arena_block_used);
KAZE_STATIC_ASSERT(sizeof(kaze_arena_block_t) == 5 * sizeof(void *), abi_arena_block_size);

KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, base) == 0, abi_arena_base);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, cap) == sizeof(size_t), abi_arena_cap);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, offset) == 2 * sizeof(size_t), abi_arena_offset);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, used_total) == 3 * sizeof(size_t), abi_arena_used_total);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, failed) == 4 * sizeof(size_t), abi_arena_failed);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, owned) == 4 * sizeof(size_t) + 1, abi_arena_owned);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, raw) == 5 * sizeof(size_t), abi_arena_raw);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, first) == 6 * sizeof(size_t), abi_arena_first);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_t, cur) == 7 * sizeof(size_t), abi_arena_cur);
KAZE_STATIC_ASSERT(sizeof(kaze_arena_t) == 8 * sizeof(size_t), abi_arena_size);

KAZE_STATIC_ASSERT(offsetof(kaze_arena_mark_t, cur) == 0, abi_mark_cur);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_mark_t, offset) == sizeof(size_t), abi_mark_offset);
KAZE_STATIC_ASSERT(offsetof(kaze_arena_mark_t, used_total) == 2 * sizeof(size_t), abi_mark_used_total);
KAZE_STATIC_ASSERT(sizeof(kaze_arena_mark_t) == 3 * sizeof(size_t), abi_mark_size);

/* ---- values, containers and the watchdog ------------------------------- */

KAZE_STATIC_ASSERT(offsetof(kaze_str_t, ptr) == 0, abi_str_ptr);
KAZE_STATIC_ASSERT(offsetof(kaze_str_t, len) == sizeof(size_t), abi_str_len);
KAZE_STATIC_ASSERT(sizeof(kaze_str_t) == 2 * sizeof(size_t), abi_str_size);

KAZE_STATIC_ASSERT(offsetof(kaze_vec_t, data) == 0, abi_vec_data);
KAZE_STATIC_ASSERT(offsetof(kaze_vec_t, len) == sizeof(size_t), abi_vec_len);
KAZE_STATIC_ASSERT(offsetof(kaze_vec_t, cap) == 2 * sizeof(size_t), abi_vec_cap);
KAZE_STATIC_ASSERT(offsetof(kaze_vec_t, elem_size) == 3 * sizeof(size_t), abi_vec_elem_size);
KAZE_STATIC_ASSERT(sizeof(kaze_vec_t) == 4 * sizeof(size_t), abi_vec_size);

KAZE_STATIC_ASSERT(offsetof(kaze_map_t, entries) == 0, abi_map_entries);
KAZE_STATIC_ASSERT(offsetof(kaze_map_t, cap) == sizeof(size_t), abi_map_cap);
KAZE_STATIC_ASSERT(offsetof(kaze_map_t, len) == 2 * sizeof(size_t), abi_map_len);
KAZE_STATIC_ASSERT(offsetof(kaze_map_t, tombs) == 3 * sizeof(size_t), abi_map_tombs);
KAZE_STATIC_ASSERT(sizeof(kaze_map_t) == 4 * sizeof(size_t), abi_map_size);

KAZE_STATIC_ASSERT(offsetof(kaze_point_t, x) == 0, abi_point_x);
KAZE_STATIC_ASSERT(offsetof(kaze_point_t, y) == sizeof(kaze_float_t), abi_point_y);
KAZE_STATIC_ASSERT(offsetof(kaze_point_t, z) == 2 * sizeof(kaze_float_t), abi_point_z);
KAZE_STATIC_ASSERT(sizeof(kaze_point_t) == 3 * sizeof(kaze_float_t), abi_point_size);

KAZE_STATIC_ASSERT(offsetof(kaze_watchdog_t, last_packet_ms) == 0, abi_watchdog_last_packet_ms);
KAZE_STATIC_ASSERT(offsetof(kaze_watchdog_t, timeout_ms) == 8, abi_watchdog_timeout_ms);
KAZE_STATIC_ASSERT(sizeof(kaze_watchdog_t) == 16, abi_watchdog_size);

/* ---- shapes that depend on pointer width and kaze_float_t width -------- */

/* A char before a double measures the ABI's double alignment: 4 on i386 and
 * armv4t style ABIs, 8 on LP64, wasm32 and ARM EABI. */
typedef struct kaze_abi_double_align_probe_t { char c; double d; } kaze_abi_double_align_probe_t;
#define KAZE_ABI_DOUBLE_ALIGN ((size_t)offsetof(kaze_abi_double_align_probe_t, d))
#define KAZE_ABI_FLOAT_ALIGN (sizeof(kaze_float_t) == 8 ? KAZE_ABI_DOUBLE_ALIGN : sizeof(kaze_float_t))

/* kaze_val_t: tag first, payload at kaze_float_t's alignment, size is the
 * payload plus that alignment. kaze_map_entry_t: key, val, 4-byte hash, slot. */
KAZE_STATIC_ASSERT(offsetof(kaze_val_t, kind) == 0, abi_val_kind);
KAZE_STATIC_ASSERT(offsetof(kaze_val_t, as) == KAZE_ABI_FLOAT_ALIGN, abi_val_payload);
KAZE_STATIC_ASSERT(sizeof(kaze_val_payload_t) == 3 * sizeof(kaze_float_t), abi_payload_size);
KAZE_STATIC_ASSERT(sizeof(kaze_val_t) == KAZE_ABI_FLOAT_ALIGN + sizeof(kaze_val_payload_t), abi_val_size);
KAZE_STATIC_ASSERT(offsetof(kaze_map_entry_t, key) == 0, abi_map_entry_key);
KAZE_STATIC_ASSERT(offsetof(kaze_map_entry_t, val) == sizeof(kaze_str_t), abi_map_entry_val);
KAZE_STATIC_ASSERT(offsetof(kaze_map_entry_t, hash) == sizeof(kaze_str_t) + sizeof(kaze_val_t), abi_map_entry_hash);
KAZE_STATIC_ASSERT(offsetof(kaze_map_entry_t, slot) == sizeof(kaze_str_t) + sizeof(kaze_val_t) + 4, abi_map_entry_slot);
KAZE_STATIC_ASSERT(sizeof(kaze_map_entry_t) == sizeof(kaze_str_t) + sizeof(kaze_val_t) + 8, abi_map_entry_size);

#if !defined(KAZE_PTR32)
/* 64-bit: 8-byte pointers, 8-byte kaze_float_t. */
KAZE_STATIC_ASSERT(KAZE_ABI_FLOAT_ALIGN == 8, abi_float_align_64);
KAZE_STATIC_ASSERT(sizeof(kaze_val_payload_t) == 24, abi_payload_size_64);
KAZE_STATIC_ASSERT(sizeof(kaze_val_t) == 32, abi_val_size_64);
KAZE_STATIC_ASSERT(sizeof(kaze_map_entry_t) == 56, abi_map_entry_size_64);
#elif defined(KAZE_USE_DOUBLE)
/* 32-bit pointers, 8-byte kaze_float_t: wasm32 and ARM EABI align double to 8,
 * i386 and armv4t align it to 4. */
KAZE_STATIC_ASSERT((KAZE_ABI_DOUBLE_ALIGN == 4) || (KAZE_ABI_DOUBLE_ALIGN == 8), abi_double_align_32d);
KAZE_STATIC_ASSERT(sizeof(kaze_val_payload_t) == 24, abi_payload_size_32d);
KAZE_STATIC_ASSERT((KAZE_ABI_FLOAT_ALIGN == 4 && sizeof(kaze_val_t) == 28) ||
                    (KAZE_ABI_FLOAT_ALIGN == 8 && sizeof(kaze_val_t) == 32), abi_val_size_32d);
KAZE_STATIC_ASSERT((KAZE_ABI_FLOAT_ALIGN == 4 && sizeof(kaze_map_entry_t) == 44) ||
                    (KAZE_ABI_FLOAT_ALIGN == 8 && sizeof(kaze_map_entry_t) == 48), abi_map_entry_size_32d);
#else
/* 32-bit pointers, 4-byte kaze_float_t: the compact embedded shape. */
KAZE_STATIC_ASSERT(KAZE_ABI_FLOAT_ALIGN == 4, abi_float_align_32f);
KAZE_STATIC_ASSERT(sizeof(kaze_val_payload_t) == 12, abi_payload_size_32f);
KAZE_STATIC_ASSERT(sizeof(kaze_val_t) == 16, abi_val_size_32f);
KAZE_STATIC_ASSERT(sizeof(kaze_map_entry_t) == 32, abi_map_entry_size_32f);
#endif

#endif /* KAZE_RT_ABI_H */
