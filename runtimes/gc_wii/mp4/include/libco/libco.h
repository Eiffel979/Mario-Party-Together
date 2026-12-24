/* libco-compatible coroutine API for Party Board's process system (src/game/process.c), on the SDK's
 * own context switch (ADR 0008 section 1 and its amendment after P1-13: libco is not adopted).
 *
 * Differences from libco, so that every coroutine lives in game memory (save states, ADR 0008
 * section 1):
 * - co_create is not used. Patched process.c calls mpt_co_create_on() with a stack it allocated from
 *   the process heap, as the console code does.
 * - co_delete frees nothing: the stack belongs to the process heap, which process.c frees.
 * - A cothread_t points at an MptCoThread record at the low end of its stack.
 */
#ifndef MPT_MP4_LIBCO_H
#define MPT_MP4_LIBCO_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void* cothread_t;

/* The calling context (the game thread that runs HuPrcCall). */
cothread_t co_active(void);
/* A coroutine on [stack, stack + stack_size) that starts in entry(), which must never return. */
cothread_t mpt_co_create_on(void* stack, size_t stack_size, void (*entry)(void));
void co_switch(cothread_t thread);
void co_delete(cothread_t thread);

/* For the state hash (P1-16): if [p, p + size) holds a live coroutine made by mpt_co_create_on,
 * writes its record (entry, usable bytes, saved stack pointer as an offset from p; 0 while running)
 * and returns 1; otherwise returns 0. The hash takes the entry and the usable bytes only: the stack
 * pointer offset follows from how much stack the host code of the suspended frames uses, which
 * changes with any edit to that code (ADR 0002 rule 4, #111). The stack's contents are never
 * hashed: host frames on it carry per-process values (stack cookies, host heap pointers). */
int mpt_co_stack_record(const void* p, size_t size, unsigned long long out[3]);

/* For the state hash: where the calling context's saved stack pointer sits. It is part of the game
 * data range, so save states carry it (a step can end with a process current and the caller
 * suspended), but the hash leaves these bytes out: the address depends on the frame sizes of the
 * code that calls co_switch, not on game state (ADR 0002 rule 4, #111). */
void mpt_co_caller_sp_field(const void** addr, size_t* size);

/* For the save-state scrub (ADR 0014 rule 2). The saved stack pointer of the coroutine whose record is
 * at `p` (one mpt_co_stack_record accepts), or NULL while it is the running one: its record's pointer is
 * then stale, and its live context is the SDK thread's, which the SDK knows. */
void* mpt_co_saved_sp(const void* p);
/* The calling context's saved stack pointer while a coroutine runs, or NULL while the calling context
 * itself runs (its saved pointer is then stale). */
void* mpt_co_caller_saved_sp(void);
/* The first usable byte of the coroutine stack whose record is at `p`, right above its record and
 * canary; its usable bytes are the record's second field (mpt_co_stack_record). */
void* mpt_co_stack_lo(const void* p);

#ifdef __cplusplus
}
#endif

#endif /* MPT_MP4_LIBCO_H */
