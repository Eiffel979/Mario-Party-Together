/* The console's float-to-integer conversions for plain C casts in game code (issue #122, ADR 0008
 * section 5).
 *
 * C leaves a cast of an out-of-range or NaN float to an integer type undefined, and x86-64, ARM64 and
 * the console give different results. The games were compiled by CodeWarrior for the Gekko, which
 * defines them:
 *   - to int, short, char and their unsigned short and char forms: fctiwz (round toward zero, saturate
 *     to the signed 32-bit range, NaN gives 0x80000000), then the low 8 or 16 bits of that word;
 *   - to unsigned int: the runtime's __cvt_fp2unsigned (negative and NaN give 0, at least 2^32 gives
 *     0xFFFFFFFF, otherwise truncation toward zero).
 * Party Board patches put these in place of the plain casts that the dump lane's UBSan run found, so
 * the result is the console's on every host. The narrowing casts that follow (to s16, u8, ...) are
 * integer conversions: modular, and defined for every value on the hosts we target.
 *
 * Float arguments convert to double exactly, as they do on the console. */
#ifndef MPT_GC_CW_CAST_H
#define MPT_GC_CW_CAST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* fctiwz: the signed 32-bit result of a CodeWarrior float-to-int conversion. */
static inline int32_t mpt_cw_ftoi(double d) {
  if (!(d > -2147483649.0)) return INT32_MIN; /* NaN and below the range */
  if (d >= 2147483648.0) return INT32_MAX;
  return (int32_t)d;
}

/* __cvt_fp2unsigned: CodeWarrior's float-to-unsigned-int conversion. */
static inline uint32_t mpt_cw_ftou(double d) {
  if (!(d >= 0.0)) return 0u; /* NaN and negative */
  if (d >= 4294967296.0) return 0xFFFFFFFFu;
  return (uint32_t)d;
}

#ifdef __cplusplus
}
#endif

#endif /* MPT_GC_CW_CAST_H */
