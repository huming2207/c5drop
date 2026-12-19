#include "psram_store.hpp"

#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>

psram_store *psram_store::instance()
{
    static psram_store inst;
    return &inst;
}

esp_err_t psram_store::init()
{
    if (!mtx) {
        mtx = xSemaphoreCreateMutex();
        if (!mtx) {
            return ESP_ERR_NO_MEM;
        }
    }

    const size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "PSRAM store ready (free PSRAM: %u bytes, budget: %u bytes)",
             static_cast<unsigned>(free_psram), static_cast<unsigned>(MAX_TOTAL_BYTES));
    return ESP_OK;
}

int psram_store::begin_file(const char *name, size_t expected_size)
{
    if (!name || name[0] == '\0') {
        return -1;
    }

    xSemaphoreTake(mtx, portMAX_DELAY);

    int slot = -1;
    for (size_t i = 0; i < MAX_FILES; ++i) {
        if (!slots[i].info.used && !slots[i].writing) {
            slot = static_cast<int>(i);
            break;
        }
    }
    if (slot < 0) {
        ESP_LOGW(TAG, "No free file slots (max %u)", static_cast<unsigned>(MAX_FILES));
        xSemaphoreGive(mtx);
        return -1;
    }

    size_t init_cap = expected_size > 0 ? expected_size : 4096;
    if (total_used + init_cap > MAX_TOTAL_BYTES) {
        ESP_LOGW(TAG, "PSRAM budget exceeded (used=%u, req=%u, max=%u)",
                 static_cast<unsigned>(total_used), static_cast<unsigned>(init_cap),
                 static_cast<unsigned>(MAX_TOTAL_BYTES));
        xSemaphoreGive(mtx);
        return -1;
    }

    auto *buf = static_cast<uint8_t *>(heap_caps_malloc(init_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        ESP_LOGE(TAG, "PSRAM alloc failed for %u bytes", static_cast<unsigned>(init_cap));
        xSemaphoreGive(mtx);
        return -1;
    }

    auto &e = slots[slot];
    e.data = buf;
    e.writing = true;
    e.info = {};
    e.info.used = false;
    e.info.capacity = init_cap;
    e.info.timestamp_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    std::strncpy(e.info.name, name, MAX_NAME_LEN - 1);
    e.info.name[MAX_NAME_LEN - 1] = '\0';

    total_used += init_cap;
    xSemaphoreGive(mtx);
    return slot;
}

esp_err_t psram_store::append_file(int slot, const uint8_t *data, size_t len)
{
    if (slot < 0 || static_cast<size_t>(slot) >= MAX_FILES || (!data && len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len == 0) {
        return ESP_OK;
    }

    xSemaphoreTake(mtx, portMAX_DELAY);
    auto &e = slots[slot];
    if (!e.writing || !e.data) {
        xSemaphoreGive(mtx);
        return ESP_ERR_INVALID_STATE;
    }

    if (e.info.size + len > e.info.capacity) {
        size_t new_cap = e.info.capacity * 2;
        while (new_cap < e.info.size + len) {
            new_cap *= 2;
        }
        const size_t delta = new_cap - e.info.capacity;
        if (total_used + delta > MAX_TOTAL_BYTES) {
            xSemaphoreGive(mtx);
            return ESP_ERR_NO_MEM;
        }
        auto *new_buf = static_cast<uint8_t *>(heap_caps_realloc(e.data, new_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!new_buf) {
            xSemaphoreGive(mtx);
            return ESP_ERR_NO_MEM;
        }
        e.data = new_buf;
        e.info.capacity = new_cap;
        total_used += delta;
    }

    std::memcpy(e.data + e.info.size, data, len);
    e.info.size += len;
    xSemaphoreGive(mtx);
    return ESP_OK;
}

esp_err_t psram_store::finish_file(int slot)
{
    if (slot < 0 || static_cast<size_t>(slot) >= MAX_FILES) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(mtx, portMAX_DELAY);
    auto &e = slots[slot];
    if (!e.writing) {
        xSemaphoreGive(mtx);
        return ESP_ERR_INVALID_STATE;
    }

    // Shrink over-allocated buffer to exact size if significant slack
    if (e.info.size > 0 && e.info.capacity > e.info.size + 4096) {
        auto *shrunk = static_cast<uint8_t *>(heap_caps_realloc(e.data, e.info.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (shrunk) {
            total_used -= (e.info.capacity - e.info.size);
            e.data = shrunk;
            e.info.capacity = e.info.size;
        }
    }

    e.info.crc32 = esp_rom_crc32_le(0, e.data, static_cast<uint32_t>(e.info.size));
    e.info.used = true;
    e.writing = false;

    ESP_LOGI(TAG, "Cached [%d] '%s' (%u bytes, crc32=0x%08" PRIx32 ")",
             slot, e.info.name, static_cast<unsigned>(e.info.size), e.info.crc32);
    xSemaphoreGive(mtx);
    return ESP_OK;
}

void psram_store::abort_file(int slot)
{
    if (slot < 0 || static_cast<size_t>(slot) >= MAX_FILES) {
        return;
    }
    xSemaphoreTake(mtx, portMAX_DELAY);
    auto &e = slots[slot];
    if (e.writing && e.data) {
        total_used -= e.info.capacity;
        heap_caps_free(e.data);
        e.data = nullptr;
        e.info = {};
        e.writing = false;
    }
    xSemaphoreGive(mtx);
}

size_t psram_store::file_count() const
{
    xSemaphoreTake(mtx, portMAX_DELAY);
    size_t n = 0;
    for (size_t i = 0; i < MAX_FILES; ++i) {
        if (slots[i].info.used) {
            ++n;
        }
    }
    xSemaphoreGive(mtx);
    return n;
}

size_t psram_store::used_bytes() const
{
    xSemaphoreTake(mtx, portMAX_DELAY);
    size_t u = total_used;
    xSemaphoreGive(mtx);
    return u;
}

bool psram_store::get_info(size_t slot, file_info *out) const
{
    if (slot >= MAX_FILES || !out) {
        return false;
    }
    xSemaphoreTake(mtx, portMAX_DELAY);
    bool ok = slots[slot].info.used;
    if (ok) {
        *out = slots[slot].info;
    }
    xSemaphoreGive(mtx);
    return ok;
}

size_t psram_store::read_chunk(size_t slot, size_t offset, uint8_t *dst, size_t len) const
{
    if (slot >= MAX_FILES || !dst || len == 0) {
        return 0;
    }
    xSemaphoreTake(mtx, portMAX_DELAY);
    const auto &e = slots[slot];
    if (!e.info.used || !e.data || offset >= e.info.size) {
        xSemaphoreGive(mtx);
        return 0;
    }
    size_t avail = e.info.size - offset;
    size_t to_copy = len < avail ? len : avail;
    std::memcpy(dst, e.data + offset, to_copy);
    xSemaphoreGive(mtx);
    return to_copy;
}

esp_err_t psram_store::remove_file(size_t slot)
{
    if (slot >= MAX_FILES) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(mtx, portMAX_DELAY);
    auto &e = slots[slot];
    if (!e.info.used || e.writing) {
        xSemaphoreGive(mtx);
        return ESP_ERR_NOT_FOUND;
    }
    total_used -= e.info.capacity;
    heap_caps_free(e.data);
    e.data = nullptr;
    e.info = {};
    xSemaphoreGive(mtx);
    return ESP_OK;
}

void psram_store::clear_all()
{
    xSemaphoreTake(mtx, portMAX_DELAY);
    for (size_t i = 0; i < MAX_FILES; ++i) {
        auto &e = slots[i];
        if (e.data && !e.writing) {
            total_used -= e.info.capacity;
            heap_caps_free(e.data);
            e.data = nullptr;
            e.info = {};
        }
    }
    xSemaphoreGive(mtx);
}
