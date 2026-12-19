#include "serial_bridge.hpp"
#include "awdl_link.hpp"
#include "psram_store.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <mbedtls/base64.h>

serial_bridge *serial_bridge::instance()
{
    static serial_bridge inst;
    return &inst;
}

esp_err_t serial_bridge::init()
{
    if (task_handle) {
        return ESP_OK;
    }
    BaseType_t ok = xTaskCreate(task_entry, "serial_cli", 4096, this, 3, &task_handle);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void serial_bridge::task_entry(void *arg)
{
    static_cast<serial_bridge *>(arg)->run();
}

void serial_bridge::run()
{
    setvbuf(stdin, nullptr, _IONBF, 0);
    char line[160] = {};
    size_t pos = 0;

    ESP_LOGI(TAG, "USB Serial/JTAG CLI ready (commands: ls, get <idx>, rm <idx>, clear, info, help)");

    while (true) {
        int ch = std::fgetc(stdin);
        if (ch == EOF) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (pos > 0) {
                line[pos] = '\0';
                handle_line(line);
                pos = 0;
            }
        } else if (pos + 1 < sizeof(line)) {
            line[pos++] = static_cast<char>(ch);
        }
    }
}

void serial_bridge::handle_line(char *line)
{
    // Trim leading spaces
    while (*line == ' ' || *line == '\t') {
        ++line;
    }
    if (*line == '\0') {
        return;
    }

    if (std::strcmp(line, "ls") == 0) {
        cmd_ls();
    } else if (std::strncmp(line, "get ", 4) == 0) {
        int slot = std::atoi(line + 4);
        cmd_get(slot);
    } else if (std::strncmp(line, "rm ", 3) == 0) {
        int slot = std::atoi(line + 3);
        esp_err_t err = psram_store::instance()->remove_file(static_cast<size_t>(slot));
        std::printf("@@C5OK rm %d %s@@\n", slot, esp_err_to_name(err));
    } else if (std::strcmp(line, "clear") == 0) {
        psram_store::instance()->clear_all();
        std::printf("@@C5OK clear@@\n");
    } else if (std::strcmp(line, "info") == 0) {
        cmd_info();
    } else if (std::strcmp(line, "help") == 0) {
        std::printf("Commands: ls | get <idx> | rm <idx> | clear | info | help\n");
    } else {
        std::printf("@@C5ERR unknown_cmd %s@@\n", line);
    }
    std::fflush(stdout);
}

void serial_bridge::cmd_ls()
{
    auto *store = psram_store::instance();
    std::printf("@@C5LS_BEGIN@@\n");
    psram_store::file_info info = {};
    for (size_t i = 0; i < psram_store::MAX_FILES; ++i) {
        if (store->get_info(i, &info)) {
            std::printf("@@C5FILE %u %u %08" PRIx32 " %s@@\n",
                        static_cast<unsigned>(i),
                        static_cast<unsigned>(info.size),
                        info.crc32,
                        info.name);
        }
    }
    std::printf("@@C5LS_END@@\n");
}

void serial_bridge::cmd_get(int slot)
{
    if (slot < 0 || static_cast<size_t>(slot) >= psram_store::MAX_FILES) {
        std::printf("@@C5ERR invalid_slot@@\n");
        return;
    }

    auto *store = psram_store::instance();
    psram_store::file_info info = {};
    if (!store->get_info(static_cast<size_t>(slot), &info)) {
        std::printf("@@C5ERR not_found@@\n");
        return;
    }

    std::printf("@@C5GET_BEGIN %d %u %08" PRIx32 " %s@@\n",
                slot, static_cast<unsigned>(info.size), info.crc32, info.name);

    uint8_t raw[192];
    unsigned char b64[260];
    size_t offset = 0;
    while (offset < info.size) {
        size_t n = store->read_chunk(static_cast<size_t>(slot), offset, raw, sizeof(raw));
        if (n == 0) {
            break;
        }
        size_t olen = 0;
        if (mbedtls_base64_encode(b64, sizeof(b64), &olen, raw, n) == 0) {
            b64[olen] = '\0';
            std::printf("@@C5DATA %s@@\n", reinterpret_cast<const char *>(b64));
        }
        offset += n;
        // Yield briefly so USB Serial/JTAG TX FIFO drains cleanly
        if ((offset & 0xFFF) == 0) {
            vTaskDelay(1);
        }
    }
    std::printf("@@C5GET_END@@\n");
}

void serial_bridge::cmd_info()
{
    auto *store = psram_store::instance();
    auto *awdl = awdl_link::instance();
    std::printf("@@C5INFO files=%u used_psram=%u free_psram=%u free_internal=%u awdl_ch=%u locked=%d actions=%u rx=%u tx=%u@@\n",
                static_cast<unsigned>(store->file_count()),
                static_cast<unsigned>(store->used_bytes()),
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(awdl->get_channel()),
                awdl->is_locked() ? 1 : 0,
                static_cast<unsigned>(awdl->get_peer_actions()),
                static_cast<unsigned>(awdl->get_rx_frames()),
                static_cast<unsigned>(awdl->get_tx_frames()));
}
