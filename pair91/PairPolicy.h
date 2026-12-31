#pragma once
#include <stdint.h>
// The original file data is immutable. Writers can allocate in the former free
// space and APFS deferred frees, update checkpoints and use the new capacity.
// Only the paired overlay receives writes. The base device remains immutable.
inline bool pairCanWrite(uint64_t k,uint64_t oldPages,const uint8_t *bits,uint64_t n) {
    if (k>=oldPages) return true;
    return bits && k/8<n && (bits[k/8] & (1U<<(k%8)));
}
