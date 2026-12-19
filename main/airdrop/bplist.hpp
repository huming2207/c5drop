#pragma once

#include <cstddef>
#include <cstdint>

namespace bplist {

struct kv_entry
{
    const char *key;
    const uint8_t *val;
    size_t val_len;
    bool is_data; // false = ASCII string (0x5x), true = raw bytes data (0x4x)
};

/**
 * Build a minimal binary plist ("bplist00") containing a single root dictionary
 * of string/data key-value entries.
 * Returns total byte length written to @p out, or 0 on overflow/error.
 */
size_t write_dict(uint8_t *out, size_t max_len, const kv_entry *entries, size_t count);

/**
 * Best-effort scan of an incoming bplist00 body to find an ASCII string value
 * following a known key (for debug logging of SenderComputerName / FileName).
 */
bool extract_ascii_after_key(const uint8_t *buf, size_t len, const char *key, char *out, size_t out_max);

} // namespace bplist
