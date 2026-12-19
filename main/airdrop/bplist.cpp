#include "bplist.hpp"

#include <cstring>

namespace bplist {

namespace {
inline void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

inline void put_be64(uint8_t *p, uint64_t v)
{
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<uint8_t>(v & 0xFF);
        v >>= 8;
    }
}

size_t write_obj_header(uint8_t *out, size_t pos, size_t max_len, uint8_t type_nibble, size_t len)
{
    if (len < 15) {
        if (pos + 1 > max_len) {
            return 0;
        }
        out[pos++] = static_cast<uint8_t>((type_nibble << 4) | (len & 0x0F));
        return pos;
    }
    if (len <= 0xFF) {
        if (pos + 3 > max_len) {
            return 0;
        }
        out[pos++] = static_cast<uint8_t>((type_nibble << 4) | 0x0F);
        out[pos++] = 0x10; // 1-byte int
        out[pos++] = static_cast<uint8_t>(len);
        return pos;
    }
    if (len <= 0xFFFF) {
        if (pos + 4 > max_len) {
            return 0;
        }
        out[pos++] = static_cast<uint8_t>((type_nibble << 4) | 0x0F);
        out[pos++] = 0x11; // 2-byte big-endian int
        put_be16(out + pos, static_cast<uint16_t>(len));
        return pos + 2;
    }
    return 0;
}
} // namespace

size_t write_dict(uint8_t *out, size_t max_len, const kv_entry *entries, size_t count)
{
    if (!out || !entries || count == 0 || count > 14) {
        return 0;
    }

    // Object 0 = root dict, objects 1..count = keys, objects (count+1)..(2*count) = values
    const size_t num_objects = 1 + 2 * count;
    uint16_t offsets[32] = {};

    if (max_len < 8 + 32) {
        return 0;
    }

    // Magic header "bplist00"
    std::memcpy(out, "bplist00", 8);
    size_t pos = 8;

    // Object 0: Dictionary (type 0xD, count < 15, 1-byte object refs)
    offsets[0] = static_cast<uint16_t>(pos);
    pos = write_obj_header(out, pos, max_len, 0xD, count);
    if (pos == 0 || pos + 2 * count > max_len) {
        return 0;
    }
    // Key refs: 1..count
    for (size_t i = 0; i < count; ++i) {
        out[pos++] = static_cast<uint8_t>(1 + i);
    }
    // Value refs: (count+1)..(2*count)
    for (size_t i = 0; i < count; ++i) {
        out[pos++] = static_cast<uint8_t>(1 + count + i);
    }

    // Keys (ASCII strings, type 0x5)
    for (size_t i = 0; i < count; ++i) {
        offsets[1 + i] = static_cast<uint16_t>(pos);
        size_t klen = std::strlen(entries[i].key);
        pos = write_obj_header(out, pos, max_len, 0x5, klen);
        if (pos == 0 || pos + klen > max_len) {
            return 0;
        }
        std::memcpy(out + pos, entries[i].key, klen);
        pos += klen;
    }

    // Values (ASCII string 0x5 or Data 0x4)
    for (size_t i = 0; i < count; ++i) {
        offsets[1 + count + i] = static_cast<uint16_t>(pos);
        uint8_t nibble = entries[i].is_data ? 0x4 : 0x5;
        pos = write_obj_header(out, pos, max_len, nibble, entries[i].val_len);
        if (pos == 0 || pos + entries[i].val_len > max_len) {
            return 0;
        }
        std::memcpy(out + pos, entries[i].val, entries[i].val_len);
        pos += entries[i].val_len;
    }

    // Offset table (2-byte big-endian offsets)
    const uint64_t offset_table_offset = pos;
    if (pos + num_objects * 2 + 32 > max_len) {
        return 0;
    }
    for (size_t i = 0; i < num_objects; ++i) {
        put_be16(out + pos, offsets[i]);
        pos += 2;
    }

    // 32-byte trailer
    uint8_t *tr = out + pos;
    std::memset(tr, 0, 32);
    tr[6] = 2; // offset_int_size = 2 bytes
    tr[7] = 1; // object_ref_size = 1 byte
    put_be64(tr + 8, num_objects);
    put_be64(tr + 16, 0); // top_object = 0
    put_be64(tr + 24, offset_table_offset);
    pos += 32;

    return pos;
}

bool extract_ascii_after_key(const uint8_t *buf, size_t len, const char *key, char *out, size_t out_max)
{
    if (!buf || !key || !out || out_max < 2 || len < 16) {
        return false;
    }
    size_t klen = std::strlen(key);
    if (klen == 0 || klen >= len) {
        return false;
    }

    // Simple heuristic: locate ASCII key in bplist body for debug logging
    for (size_t i = 8; i + klen < len; ++i) {
        if (std::memcmp(buf + i, key, klen) == 0) {
            // Copy up to out_max-1 printable ASCII chars if immediately followed by a 0x5x string
            size_t p = i + klen;
            if (p + 2 < len && (buf[p] & 0xF0) == 0x50) {
                size_t slen = buf[p] & 0x0F;
                ++p;
                if (slen == 0x0F && p + 2 <= len && buf[p] == 0x10) {
                    slen = buf[p + 1];
                    p += 2;
                }
                if (p + slen <= len) {
                    size_t n = slen < (out_max - 1) ? slen : (out_max - 1);
                    std::memcpy(out, buf + p, n);
                    out[n] = '\0';
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace bplist
