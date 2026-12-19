#include "cpio_gzip.hpp"
#include "psram_store.hpp"

#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>

namespace {
uint32_t parse_octal(const uint8_t *p, size_t n)
{
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] >= '0' && p[i] <= '7') {
            v = (v << 3) | static_cast<uint32_t>(p[i] - '0');
        }
    }
    return v;
}

uint32_t parse_hex(const uint8_t *p, size_t n)
{
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = p[i];
        uint32_t d = 0;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = 10 + (c - 'a');
        } else if (c >= 'A' && c <= 'F') {
            d = 10 + (c - 'A');
        }
        v = (v << 4) | d;
    }
    return v;
}

const char *strip_leading_slash_dot(const char *path)
{
    while (path[0] == '.' && path[1] == '/') {
        path += 2;
    }
    while (path[0] == '/') {
        ++path;
    }
    return path;
}
} // namespace

cpio_gzip_extractor::cpio_gzip_extractor() = default;

cpio_gzip_extractor::~cpio_gzip_extractor()
{
    if (cur_slot >= 0) {
        psram_store::instance()->abort_file(cur_slot);
        cur_slot = -1;
    }
    if (dict_buf) {
        heap_caps_free(dict_buf);
        dict_buf = nullptr;
    }
    if (decomp) {
        heap_caps_free(decomp);
        decomp = nullptr;
    }
}

esp_err_t cpio_gzip_extractor::init()
{
    decomp = static_cast<tinfl_decompressor *>(
        heap_caps_calloc(1, sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    dict_buf = static_cast<uint8_t *>(
        heap_caps_malloc(TINFL_LZ_DICT_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!decomp || !dict_buf) {
        return ESP_ERR_NO_MEM;
    }
    tinfl_init(decomp);
    return ESP_OK;
}

esp_err_t cpio_gzip_extractor::feed(const uint8_t *data, size_t len)
{
    size_t i = 0;
    while (i < len && gstate != gz_state::DONE && gstate != gz_state::ERROR) {
        switch (gstate) {
        case gz_state::HEADER:
            gz_hdr[gz_hdr_pos++] = data[i++];
            if (gz_hdr_pos == 6) {
                if (std::memcmp(gz_hdr, "07070", 5) == 0) {
                    // Uncompressed POSIX cpio stream
                    gstate = gz_state::RAW_CPIO;
                    esp_err_t err = feed_cpio(gz_hdr, 6);
                    if (err != ESP_OK) {
                        gstate = gz_state::ERROR;
                        return err;
                    }
                    break;
                }
                // Check for Apple DVZip: [be32 block_len][zlib header 0x78 ...]
                if (gz_hdr[0] == 0x00 && gz_hdr[4] == 0x78 &&
                    (gz_hdr[5] == 0x01 || gz_hdr[5] == 0x5E || gz_hdr[5] == 0x9C || gz_hdr[5] == 0xDA)) {
                    uint32_t blen = (static_cast<uint32_t>(gz_hdr[0]) << 24) |
                                    (static_cast<uint32_t>(gz_hdr[1]) << 16) |
                                    (static_cast<uint32_t>(gz_hdr[2]) << 8) |
                                    static_cast<uint32_t>(gz_hdr[3]);
                    ESP_LOGI(TAG, "Detected Apple DVZip stream (first zlib block=%u bytes)",
                             static_cast<unsigned>(blen));
                    gstate = gz_state::DVZIP_BLOCK;
                    tinfl_init(decomp);
                    dict_pos = 0;
                    dv_block_raw = false;
                    dv_block_done = false;
                    dv_block_first_byte = false;
                    dv_block_idx = 0;
                    dv_block_total = blen;
                    dv_block_rem = blen >= 2 ? (blen - 2) : 0;
                    esp_err_t err = process_deflate(gz_hdr + 4, 2, true, dv_block_rem > 0);
                    if (err != ESP_OK) {
                        gstate = gz_state::ERROR;
                        return err;
                    }
                    if (dv_block_rem == 0) {
                        dv_len_pos = 0;
                        gstate = gz_state::DVZIP_LEN;
                    }
                    break;
                }
            }
            if (gz_hdr_pos == 10) {
                if (gz_hdr[0] != 0x1F || gz_hdr[1] != 0x8B || gz_hdr[2] != 0x08) {
                    ESP_LOGE(TAG, "Unknown upload container magic: %02x %02x %02x %02x %02x %02x",
                             gz_hdr[0], gz_hdr[1], gz_hdr[2], gz_hdr[3], gz_hdr[4], gz_hdr[5]);
                    gstate = gz_state::ERROR;
                    return ESP_ERR_INVALID_ARG;
                }
                gz_flg = gz_hdr[3];
                if (gz_flg & 0x04) {
                    gstate = gz_state::EXTRA_LEN;
                } else if (gz_flg & 0x08) {
                    gstate = gz_state::FNAME;
                } else if (gz_flg & 0x10) {
                    gstate = gz_state::FCOMMENT;
                } else if (gz_flg & 0x02) {
                    gz_xlen = 2;
                    gstate = gz_state::FHCRC;
                } else {
                    gstate = gz_state::DEFLATE;
                }
            }
            break;
        case gz_state::EXTRA_LEN:
            if (gz_xlen_bytes == 0) {
                gz_xlen = data[i++];
                gz_xlen_bytes = 1;
            } else {
                gz_xlen |= static_cast<uint16_t>(data[i++] << 8);
                gstate = gz_xlen > 0 ? gz_state::EXTRA_DATA
                                     : ((gz_flg & 0x08) ? gz_state::FNAME
                                        : (gz_flg & 0x10) ? gz_state::FCOMMENT
                                        : (gz_flg & 0x02) ? gz_state::FHCRC
                                                          : gz_state::DEFLATE);
            }
            break;
        case gz_state::EXTRA_DATA:
            ++i;
            if (--gz_xlen == 0) {
                if (gz_flg & 0x08) {
                    gstate = gz_state::FNAME;
                } else if (gz_flg & 0x10) {
                    gstate = gz_state::FCOMMENT;
                } else if (gz_flg & 0x02) {
                    gz_xlen = 2;
                    gstate = gz_state::FHCRC;
                } else {
                    gstate = gz_state::DEFLATE;
                }
            }
            break;
        case gz_state::FNAME:
            if (data[i++] == 0) {
                if (gz_flg & 0x10) {
                    gstate = gz_state::FCOMMENT;
                } else if (gz_flg & 0x02) {
                    gz_xlen = 2;
                    gstate = gz_state::FHCRC;
                } else {
                    gstate = gz_state::DEFLATE;
                }
            }
            break;
        case gz_state::FCOMMENT:
            if (data[i++] == 0) {
                if (gz_flg & 0x02) {
                    gz_xlen = 2;
                    gstate = gz_state::FHCRC;
                } else {
                    gstate = gz_state::DEFLATE;
                }
            }
            break;
        case gz_state::FHCRC:
            ++i;
            if (--gz_xlen == 0) {
                gstate = gz_state::DEFLATE;
            }
            break;
        case gz_state::DEFLATE:
            return process_deflate(data + i, len - i, false, true);
        case gz_state::RAW_CPIO:
            return feed_cpio(data + i, len - i);
        case gz_state::DVZIP_LEN:
            dv_len_buf[dv_len_pos++] = data[i++];
            if (dv_len_pos == 4) {
                uint32_t raw_hdr = (static_cast<uint32_t>(dv_len_buf[0]) << 24) |
                                   (static_cast<uint32_t>(dv_len_buf[1]) << 16) |
                                   (static_cast<uint32_t>(dv_len_buf[2]) << 8) |
                                   static_cast<uint32_t>(dv_len_buf[3]);
                dv_block_raw = (raw_hdr & 0x80000000u) != 0;
                dv_block_rem = raw_hdr & 0x7FFFFFFFu;
                dv_block_total = raw_hdr;
                ++dv_block_idx;
                if (dv_block_rem == 0) {
                    ESP_LOGI(TAG, "DVZip end-of-stream marker after %u blocks", static_cast<unsigned>(dv_block_idx));
                    gstate = gz_state::DONE;
                } else {
                    if (!dv_block_raw) {
                        tinfl_init(decomp);
                        dict_pos = 0;
                    }
                    dv_block_done = false;
                    dv_block_first_byte = true;
                    gstate = gz_state::DVZIP_BLOCK;
                }
            }
            break;
        case gz_state::DVZIP_BLOCK: {
            size_t avail = len - i;
            size_t take = avail < dv_block_rem ? avail : dv_block_rem;
            dv_block_rem -= static_cast<uint32_t>(take);
            if (dv_block_raw) {
                // Bit 31 was set: raw uncompressed block -> pass directly to CPIO parser
                esp_err_t err = feed_cpio(data + i, take);
                if (err != ESP_OK) {
                    gstate = gz_state::ERROR;
                    return err;
                }
            } else {
                if (dv_block_first_byte && take > 0) {
                    dv_block_first_byte = false;
                    if (data[i] != 0x78) {
                        ESP_LOGW(TAG, "DVZip block #%u (len=0x%08" PRIx32 ") non-zlib first bytes: %02x %02x %02x %02x",
                                 static_cast<unsigned>(dv_block_idx), dv_block_total,
                                 data[i], take > 1 ? data[i + 1] : 0,
                                 take > 2 ? data[i + 2] : 0, take > 3 ? data[i + 3] : 0);
                    }
                }
                if (!dv_block_done) {
                    esp_err_t err = process_deflate(data + i, take, true, dv_block_rem > 0);
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "DVZip block #%u failed (total=0x%08" PRIx32 ", rem=%u)",
                                 static_cast<unsigned>(dv_block_idx), dv_block_total,
                                 static_cast<unsigned>(dv_block_rem));
                        gstate = gz_state::ERROR;
                        return err;
                    }
                }
            }
            i += take;
            if (dv_block_rem == 0) {
                dv_len_pos = 0;
                gstate = gz_state::DVZIP_LEN;
            }
            break;
        }
        default:
            return ESP_FAIL;
        }
    }
    return gstate == gz_state::ERROR ? ESP_FAIL : ESP_OK;
}

esp_err_t cpio_gzip_extractor::process_deflate(const uint8_t *data, size_t len, bool is_zlib, bool has_more)
{
    size_t in_pos = 0;
    const mz_uint32 base_flags = (is_zlib ? TINFL_FLAG_PARSE_ZLIB_HEADER : 0);

    while (in_pos < len || !has_more) {
        size_t in_bytes = len - in_pos;
        size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_pos;
        const mz_uint32 flags = base_flags | (has_more ? TINFL_FLAG_HAS_MORE_INPUT : 0);

        tinfl_status st = tinfl_decompress(
            decomp,
            data + in_pos,
            &in_bytes,
            dict_buf,
            dict_buf + dict_pos,
            &out_bytes,
            flags);

        in_pos += in_bytes;

        if (out_bytes > 0) {
            esp_err_t err = feed_cpio(dict_buf + dict_pos, out_bytes);
            if (err != ESP_OK) {
                gstate = gz_state::ERROR;
                return err;
            }
            dict_pos = (dict_pos + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
        }

        if (st == TINFL_STATUS_DONE) {
            if (is_zlib) {
                dv_block_done = true;
            } else {
                gstate = gz_state::DONE;
            }
            break;
        }
        if (st < TINFL_STATUS_DONE) {
            ESP_LOGE(TAG, "tinfl_decompress error: %d", static_cast<int>(st));
            gstate = gz_state::ERROR;
            return ESP_FAIL;
        }
        if (st == TINFL_STATUS_NEEDS_MORE_INPUT && in_bytes == 0 && out_bytes == 0) {
            break;
        }
        if (!has_more && in_pos == len && out_bytes == 0) {
            break;
        }
    }
    return ESP_OK;
}

esp_err_t cpio_gzip_extractor::feed_cpio(const uint8_t *data, size_t len)
{
    size_t i = 0;
    while (i < len && cstate != cpio_state::TRAILER) {
        switch (cstate) {
        case cpio_state::MAGIC:
            hdr_buf[hdr_pos++] = data[i++];
            if (hdr_pos == 6) {
                if (std::memcmp(hdr_buf, "070707", 6) == 0) {
                    is_newc = false;
                    cstate = cpio_state::ODC_HEADER;
                } else if (std::memcmp(hdr_buf, "070701", 6) == 0 || std::memcmp(hdr_buf, "070702", 6) == 0) {
                    is_newc = true;
                    cstate = cpio_state::NEWC_HEADER;
                } else {
                    ESP_LOGE(TAG, "Unknown cpio magic: %.6s", reinterpret_cast<const char *>(hdr_buf));
                    return ESP_ERR_INVALID_ARG;
                }
            }
            break;

        case cpio_state::ODC_HEADER:
            hdr_buf[hdr_pos++] = data[i++];
            if (hdr_pos == 76) {
                uint32_t mode = parse_octal(hdr_buf + 18, 6);
                name_len = parse_octal(hdr_buf + 59, 6);
                file_size = parse_octal(hdr_buf + 65, 11);
                cur_is_reg = (mode & 0170000) == 0100000;
                name_pos = 0;
                cstate = cpio_state::FILENAME;
            }
            break;

        case cpio_state::NEWC_HEADER:
            hdr_buf[hdr_pos++] = data[i++];
            if (hdr_pos == 110) {
                uint32_t mode = parse_hex(hdr_buf + 14, 8);
                file_size = parse_hex(hdr_buf + 54, 8);
                name_len = parse_hex(hdr_buf + 94, 8);
                cur_is_reg = (mode & 0170000) == 0100000;
                name_pos = 0;
                cstate = cpio_state::FILENAME;
            }
            break;

        case cpio_state::FILENAME:
            if (name_pos < sizeof(cur_name) - 1) {
                cur_name[name_pos] = static_cast<char>(data[i]);
            }
            ++i;
            ++name_pos;
            if (name_pos == name_len) {
                cur_name[name_pos < sizeof(cur_name) ? name_pos : sizeof(cur_name) - 1] = '\0';
                if (std::strcmp(cur_name, "TRAILER!!!") == 0) {
                    ESP_LOGI(TAG, "CPIO TRAILER!!! reached (%u file(s) extracted)",
                             static_cast<unsigned>(extracted_count));
                    cstate = cpio_state::TRAILER;
                    break;
                }
                ESP_LOGI(TAG, "CPIO entry: '%s' (%u bytes, reg=%d)",
                         cur_name, static_cast<unsigned>(file_size), cur_is_reg ? 1 : 0);
                start_current_file();
                if (is_newc) {
                    size_t total_hdr = 110 + name_len;
                    pad_rem = (4 - (total_hdr & 3)) & 3;
                } else {
                    pad_rem = 0;
                }
                file_pos = 0;
                cstate = pad_rem > 0 ? cpio_state::SKIP_PAD
                                     : (file_size > 0 ? cpio_state::FILEDATA : cpio_state::MAGIC);
                if (cstate == cpio_state::MAGIC) {
                    finish_current_file();
                    hdr_pos = 0;
                }
            }
            break;

        case cpio_state::SKIP_PAD:
            ++i;
            if (--pad_rem == 0) {
                if (file_pos == 0 && file_size > 0) {
                    cstate = cpio_state::FILEDATA;
                } else {
                    hdr_pos = 0;
                    cstate = cpio_state::MAGIC;
                }
            }
            break;

        case cpio_state::FILEDATA: {
            size_t rem = file_size - file_pos;
            size_t chunk = (len - i) < rem ? (len - i) : rem;
            if (cur_slot >= 0 && chunk > 0) {
                esp_err_t err = psram_store::instance()->append_file(cur_slot, data + i, chunk);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "PSRAM append failed for '%s': %s", cur_name, esp_err_to_name(err));
                    psram_store::instance()->abort_file(cur_slot);
                    cur_slot = -1;
                }
            }
            i += chunk;
            file_pos += chunk;
            if (file_pos == file_size) {
                finish_current_file();
                if (is_newc) {
                    pad_rem = (4 - (file_size & 3)) & 3;
                    if (pad_rem > 0) {
                        cstate = cpio_state::SKIP_PAD;
                        break;
                    }
                }
                hdr_pos = 0;
                cstate = cpio_state::MAGIC;
            }
            break;
        }

        case cpio_state::TRAILER:
            return ESP_OK;
        }
    }
    return ESP_OK;
}

void cpio_gzip_extractor::start_current_file()
{
    const char *clean = strip_leading_slash_dot(cur_name);
    if (!cur_is_reg || clean[0] == '\0') {
        cur_slot = -1;
        return;
    }
    cur_slot = psram_store::instance()->begin_file(clean, file_size);
    if (cur_slot < 0) {
        ESP_LOGW(TAG, "Skipping '%s' (%u bytes) - PSRAM store full", clean, static_cast<unsigned>(file_size));
    }
}

void cpio_gzip_extractor::finish_current_file()
{
    if (cur_slot >= 0) {
        if (psram_store::instance()->finish_file(cur_slot) == ESP_OK) {
            ++extracted_count;
        }
        cur_slot = -1;
    }
}

esp_err_t cpio_gzip_extractor::finish(size_t *out_files)
{
    if (cur_slot >= 0) {
        psram_store::instance()->abort_file(cur_slot);
        cur_slot = -1;
    }
    if (out_files) {
        *out_files = extracted_count;
    }
    return (gstate == gz_state::ERROR) ? ESP_FAIL : ESP_OK;
}
