// jpdfium_hash.h - Internal SIMD-accelerated hashing helpers.
//
// Header-only wrapper around the vendored xxHash implementation. XXH_INLINE_ALL
// keeps every symbol file-local so the bridge exports no XXH* symbols.

#pragma once

#include <limits.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#ifndef XXH_INLINE_ALL
#define XXH_INLINE_ALL
#endif
#ifndef XXH_NAMESPACE
#define XXH_NAMESPACE jpdfium_xxh_
#endif
#include <xxhash.h>

namespace jpdfium_hash {

inline uint64_t hash64(const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) return XXH3_64bits(nullptr, 0);
    return XXH3_64bits(data, len);
}

inline uint64_t hashRows64(const uint8_t* data, int w, int h, int stride) {
    if (w <= 0 || h <= 0 || data == nullptr) return XXH3_64bits(nullptr, 0);
    if (stride == w) {
        return XXH3_64bits(data, static_cast<size_t>(w) * static_cast<size_t>(h));
    }
    XXH3_state_t state;
    XXH3_64bits_reset(&state);
    for (int y = 0; y < h; ++y) {
        XXH3_64bits_update(&state, data + static_cast<size_t>(y) * static_cast<size_t>(stride),
                           static_cast<size_t>(w));
    }
    return XXH3_64bits_digest(&state);
}

}  // namespace jpdfium_hash
