/* Game-state reads behind the C ABI (src/game_reads.c). */
#ifndef MPT_MP4_READS_H
#define MPT_MP4_READS_H

#include <stddef.h>
#include <stdint.h>

#include "mpt/mp4/game_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*MptMp4HashFn)(void* user, const void* data, size_t size);

void mpt_mp4_read_party(MptMp4Party* out);
void mpt_mp4_hash_game(MptMp4HashFn update, void* user);
/* If `base` is one of the game's HuMem heaps (HuMemHeapPtrGet), hashes that heap's allocated blocks
 * and returns 1: each block's position-independent header fields through `fields`, its data
 * through `memory`. Free HuMem blocks are skipped. Returns 0, hashing nothing, for any other
 * address. Returns -1 for a heap whose block chain is broken (a block outside the heap, a bad size
 * or a loop); the caller then hashes the whole OSAlloc block as memory and counts it in the hash, so
 * corruption still changes the hash and never stops it. */
int mpt_mp4_hash_humem_heap(const void* base, MptMp4HashFn fields, MptMp4HashFn memory, void* user);
/* For the perturbation test (mpt_mp4_debug_perturb): the data of the first allocated or the first
 * free HuMem block (heaps in HeapID order) with at least `min_size` data bytes, or NULL. */
void* mpt_mp4_humem_find_block(int allocated, size_t min_size);
/* For the perturbation test: a byte inside the first coroutine stack, whose contents the hash
 * leaves out (mpt_co_stack_record), or NULL. */
void* mpt_mp4_humem_find_stack(void);
/* For the save-state scrub (ADR 0014 rule 2): calls `fn` for every live coroutine stack in the HuMem
 * heaps (process heaps included) with its usable bytes [lo, lo + size), above the record and canary,
 * and its saved stack pointer (mpt_co_saved_sp: NULL for the running one). Reads only. */
typedef void (*MptMp4StackFn)(void* user, void* lo, size_t size, void* sp);
void mpt_mp4_coroutine_stacks(MptMp4StackFn fn, void* user);
/* An independent count for the scrub's report: the HuPrc processes (process heaps whose Process has a
 * coroutine, process.c's `thread`), and how many of their coroutine records mpt_co_stack_record accepts.
 * A stack the walk above misses makes the two counts differ from what it found. Reads only. */
void mpt_mp4_process_count(size_t* processes, size_t* with_record);
/* For the perturbation test: GWSystem, a registered global the manifest hashes by name. */
void* mpt_mp4_registered_global(size_t* size);
#if defined(MPT_HUMEM_ASAN)
/* AddressSanitizer builds only (issue #111): HuMem's redzones as a function of the heaps' block chains.
 * Calls `range` in order with poison = 1 for every heap as a whole, then poison = 0 for each allocated
 * block's data (its rounded size, as HuMemMemorySizeGet reports it), recursing into process heaps.
 * Applied in that order, the ranges give what patch 0058's hooks maintain while the game runs: headers
 * and free blocks poisoned, allocated data not. Reads headers only; call it with the heaps unpoisoned.
 * Returns the number of broken block chains (each is skipped, so its heap stays poisoned). */
typedef void (*MptMp4AsanRangeFn)(void* user, void* lo, size_t size, int poison);
int mpt_mp4_humem_asan_layout(MptMp4AsanRangeFn range, void* user);
/* HuMem heap `heap`'s range (HuMemHeapPtrGet, HuMemHeapSizeGet; NULL and 0 before HuMemInitAll), read
 * without walking its blocks. Returns 0 for a heap index out of range. */
int mpt_mp4_heap_extent(int heap, void** base, size_t* size);
#endif
/* For memory_use (ABI v1.4): HuMem heap `heap`'s size and its allocated bytes, headers included (0 and
 * 0 before HuMemInitAll). Returns 0 for a heap index out of range. Reads only. */
int mpt_mp4_heap_use(int heap, size_t* size, size_t* used);
int mpt_mp4_heap_count(void);
/* Party Board patch 0030 (armem.c): HuARMalloc's in-use ARAM blocks in address order. Writes at most
 * `max` and returns how many are in use, or -1 for a block list that does not end. Reads only. */
int32_t mpt_mp4_armem_in_use(uint32_t* addr, uint32_t* size, int32_t max);
/* The lowest ARAM address HuARMalloc may hand out: msm's aramEnd, HU_AMEM_BASE. */
uint32_t mpt_mp4_armem_floor(void);

#ifdef __cplusplus
}
#endif

#endif /* MPT_MP4_READS_H */
