#pragma once

#include <cstddef>
#include <cstdint>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

class psram_store
{
public:
    static constexpr size_t MAX_FILES = 32;
    static constexpr size_t MAX_NAME_LEN = 128;
    static constexpr size_t MAX_TOTAL_BYTES = 6 * 1024 * 1024; // Reserve ~2MB of 8MB PSRAM for stack/TLS/buffers

    struct file_info
    {
        bool used = false;
        char name[MAX_NAME_LEN] = {};
        size_t size = 0;
        size_t capacity = 0;
        uint32_t crc32 = 0;
        uint64_t timestamp_ms = 0;
    };

    static psram_store *instance();

    esp_err_t init();

    /** Begin streaming a new file into PSRAM. Returns slot index >= 0, or -1 on failure. */
    int begin_file(const char *name, size_t expected_size);
    /** Append bytes to an open file slot. */
    esp_err_t append_file(int slot, const uint8_t *data, size_t len);
    /** Finalize an open file slot (computes CRC32 and marks ready). */
    esp_err_t finish_file(int slot);
    /** Abort and free an incomplete file slot. */
    void abort_file(int slot);

    /** Metadata & read helpers (thread-safe). */
    size_t file_count() const;
    size_t used_bytes() const;
    bool get_info(size_t slot, file_info *out) const;
    /** Copy up to @p len bytes from @p slot starting at @p offset. Returns bytes copied. */
    size_t read_chunk(size_t slot, size_t offset, uint8_t *dst, size_t len) const;

    esp_err_t remove_file(size_t slot);
    void clear_all();

private:
    struct slot_entry
    {
        file_info info = {};
        uint8_t *data = nullptr;
        bool writing = false;
    };

    slot_entry slots[MAX_FILES] = {};
    size_t total_used = 0;
    mutable SemaphoreHandle_t mtx = nullptr;

    static constexpr char TAG[] = "psram_store";
};
