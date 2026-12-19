#pragma once

#include <cstddef>
#include <cstdint>
#include <esp_err.h>
#include <miniz.h>

/**
 * Streaming gzip + POSIX cpio (odc 070707 / newc 070701) extractor.
 * Feeds decompressed regular files directly into psram_store without buffering
 * the entire archive in memory.
 */
class cpio_gzip_extractor
{
public:
    cpio_gzip_extractor();
    ~cpio_gzip_extractor();

    /** Allocate 32KB inflate ring buffer in PSRAM and reset parser state. */
    esp_err_t init();
    /** Feed compressed gzip bytes from HTTP /Upload body. */
    esp_err_t feed(const uint8_t *data, size_t len);
    /** Finalize stream; returns number of extracted files. */
    esp_err_t finish(size_t *out_files = nullptr);
    /** True once cpio TRAILER!!! has been received. */
    bool is_complete() const { return cstate == cpio_state::TRAILER; }

private:
    enum class gz_state : uint8_t
    {
        HEADER,
        EXTRA_LEN,
        EXTRA_DATA,
        FNAME,
        FCOMMENT,
        FHCRC,
        DEFLATE,
        RAW_CPIO,
        DVZIP_LEN,
        DVZIP_BLOCK,
        DONE,
        ERROR,
    };

    enum class cpio_state : uint8_t
    {
        MAGIC,
        ODC_HEADER,
        NEWC_HEADER,
        FILENAME,
        FILEDATA,
        SKIP_PAD,
        TRAILER,
    };

    // Gzip + ROM miniz state
    gz_state gstate = gz_state::HEADER;
    uint8_t gz_hdr[10] = {};
    size_t gz_hdr_pos = 0;
    uint8_t gz_flg = 0;
    uint16_t gz_xlen = 0;
    uint8_t gz_xlen_bytes = 0;
    tinfl_decompressor *decomp = nullptr;
    uint8_t *dict_buf = nullptr; // 32 KiB circular dictionary in PSRAM
    size_t dict_pos = 0;

    // DVZip (application/x-dvzip: repeated [be32 block_len][block]; bit31=1 => raw uncompressed)
    uint8_t dv_len_buf[4] = {};
    size_t dv_len_pos = 0;
    uint32_t dv_block_rem = 0;
    uint32_t dv_block_total = 0;
    uint32_t dv_block_idx = 0;
    bool dv_block_raw = false;
    bool dv_block_done = false;
    bool dv_block_first_byte = true;

    // CPIO state
    cpio_state cstate = cpio_state::MAGIC;
    uint8_t hdr_buf[110] = {};
    size_t hdr_pos = 0;
    char cur_name[256] = {};
    size_t name_len = 0;
    size_t name_pos = 0;
    size_t file_size = 0;
    size_t file_pos = 0;
    size_t pad_rem = 0;
    bool is_newc = false;
    bool cur_is_reg = false;
    int cur_slot = -1;
    size_t extracted_count = 0;

    esp_err_t process_deflate(const uint8_t *data, size_t len, bool is_zlib, bool has_more);
    esp_err_t feed_cpio(const uint8_t *data, size_t len);
    void start_current_file();
    void finish_current_file();

    static constexpr char TAG[] = "cpio_gzip";
};
