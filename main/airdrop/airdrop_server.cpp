#include "airdrop_server.hpp"
#include "bplist.hpp"
#include "cpio_gzip.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <esp_log.h>
#include <esp_tls.h>
#include <lwip/sockets.h>

extern const uint8_t server_cert_pem_start[] asm("_binary_server_cert_pem_start");
extern const uint8_t server_cert_pem_end[] asm("_binary_server_cert_pem_end");
extern const uint8_t server_key_pem_start[] asm("_binary_server_key_pem_start");
extern const uint8_t server_key_pem_end[] asm("_binary_server_key_pem_end");

namespace {
bool tls_write_all(esp_tls_t *tls, const void *buf, size_t len)
{
    const auto *p = static_cast<const uint8_t *>(buf);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = esp_tls_conn_write(tls, p + sent, len - sent);
        if (n < 0) {
            if (n == ESP_TLS_ERR_SSL_WANT_WRITE || n == ESP_TLS_ERR_SSL_WANT_READ) {
                continue;
            }
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool send_http_response(esp_tls_t *tls, const char *status, const char *content_type,
                        const uint8_t *body, size_t body_len, bool close_conn = false)
{
    char hdr[256];
    int hlen = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %u\r\n"
        "Connection: %s\r\n"
        "\r\n",
        status, content_type, static_cast<unsigned>(body_len),
        close_conn ? "close" : "keep-alive");
    if (hlen <= 0 || !tls_write_all(tls, hdr, static_cast<size_t>(hlen))) {
        return false;
    }
    if (body && body_len > 0) {
        return tls_write_all(tls, body, body_len);
    }
    return true;
}

bool contains_icase(const char *haystack, const char *needle)
{
    size_t nlen = std::strlen(needle);
    for (const char *p = haystack; *p != '\0'; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               std::tolower(static_cast<unsigned char>(p[i])) ==
                   std::tolower(static_cast<unsigned char>(needle[i]))) {
            ++i;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

struct tls_reader
{
    esp_tls_t *tls = nullptr;
    uint8_t buf[2048] = {};
    size_t pos = 0;
    size_t end = 0;

    int read_byte()
    {
        if (pos >= end) {
            if (!refill()) {
                return -1;
            }
        }
        return buf[pos++];
    }

    bool refill()
    {
        pos = 0;
        end = 0;
        while (true) {
            ssize_t n = esp_tls_conn_read(tls, buf, sizeof(buf));
            if (n > 0) {
                end = static_cast<size_t>(n);
                return true;
            }
            if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
                continue;
            }
            return false;
        }
    }

    bool read_line(char *out, size_t max_len)
    {
        size_t n = 0;
        while (n + 1 < max_len) {
            int c = read_byte();
            if (c < 0) {
                return false;
            }
            if (c == '\n') {
                if (n > 0 && out[n - 1] == '\r') {
                    --n;
                }
                out[n] = '\0';
                return true;
            }
            out[n++] = static_cast<char>(c);
        }
        out[n] = '\0';
        return true;
    }

    size_t read_bytes(uint8_t *dst, size_t want)
    {
        size_t got = 0;
        while (got < want) {
            if (pos < end) {
                size_t avail = end - pos;
                size_t take = (want - got) < avail ? (want - got) : avail;
                std::memcpy(dst + got, buf + pos, take);
                pos += take;
                got += take;
            } else if (!refill()) {
                break;
            }
        }
        return got;
    }
};
} // namespace

airdrop_server *airdrop_server::instance()
{
    static airdrop_server inst;
    return &inst;
}

esp_err_t airdrop_server::init()
{
    listen_sock = lwip_socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock < 0) {
        ESP_LOGE(TAG, "socket() failed");
        return ESP_FAIL;
    }

    int reuse = 1;
    lwip_setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in6 addr = {};
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(PORT);
    addr.sin6_addr = in6addr_any;

    if (lwip_bind(listen_sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind(:%u) failed", PORT);
        lwip_close(listen_sock);
        listen_sock = -1;
        return ESP_FAIL;
    }

    if (lwip_listen(listen_sock, 4) < 0) {
        ESP_LOGE(TAG, "listen() failed");
        lwip_close(listen_sock);
        listen_sock = -1;
        return ESP_FAIL;
    }

    BaseType_t ok = xTaskCreate(task_entry, "airdrop_srv", 12288, this, 5, &task_handle);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "AirDrop HTTPS server listening on [::]:%u", PORT);
    return ESP_OK;
}

void airdrop_server::task_entry(void *arg)
{
    static_cast<airdrop_server *>(arg)->run();
}

void airdrop_server::run()
{
    while (true) {
        sockaddr_in6 client_addr = {};
        socklen_t addr_len = sizeof(client_addr);
        int fd = lwip_accept(listen_sock, reinterpret_cast<sockaddr *>(&client_addr), &addr_len);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        timeval tv = {};
        tv.tv_sec = 15;
        lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        ESP_LOGI(TAG, "Incoming AirDrop TLS connection (fd=%d)", fd);
        handle_client(fd);
        lwip_close(fd);
    }
}

void airdrop_server::handle_client(int client_fd)
{
    esp_tls_cfg_server_t tls_cfg = {};
    tls_cfg.servercert_buf = server_cert_pem_start;
    tls_cfg.servercert_bytes = static_cast<unsigned int>(server_cert_pem_end - server_cert_pem_start);
    tls_cfg.serverkey_buf = server_key_pem_start;
    tls_cfg.serverkey_bytes = static_cast<unsigned int>(server_key_pem_end - server_key_pem_start);

    esp_tls_t *tls = esp_tls_init();
    if (!tls) {
        return;
    }
    if (esp_tls_server_session_create(&tls_cfg, client_fd, tls) != 0) {
        ESP_LOGW(TAG, "TLS handshake failed");
        esp_tls_server_session_delete(tls);
        return;
    }

    tls_reader r = {};
    r.tls = tls;

    // Handle multiple keep-alive HTTP/1.1 requests on this TLS session (/Discover -> /Ask -> /Upload)
    char line[256];
    while (r.read_line(line, sizeof(line))) {
        if (line[0] == '\0') {
            continue;
        }

        char method[16] = {};
        char path[64] = {};
        if (std::sscanf(line, "%15s %63s", method, path) != 2) {
            break;
        }

        size_t content_len = 0;
        bool is_chunked = false;
        bool expect_continue = false;
        bool close_conn = false;
        char content_type[64] = {};
        char content_encoding[32] = {};

        // Parse headers
        while (r.read_line(line, sizeof(line)) && line[0] != '\0') {
            if (contains_icase(line, "content-length:")) {
                const char *colon = std::strchr(line, ':');
                if (colon) {
                    content_len = static_cast<size_t>(std::strtoul(colon + 1, nullptr, 10));
                }
            } else if (contains_icase(line, "transfer-encoding:") && contains_icase(line, "chunked")) {
                is_chunked = true;
            } else if (contains_icase(line, "expect:") && contains_icase(line, "100-continue")) {
                expect_continue = true;
            } else if (contains_icase(line, "connection:") && contains_icase(line, "close")) {
                close_conn = true;
            } else if (contains_icase(line, "content-type:")) {
                const char *colon = std::strchr(line, ':');
                if (colon) {
                    while (*++colon == ' ') {}
                    std::strncpy(content_type, colon, sizeof(content_type) - 1);
                }
            } else if (contains_icase(line, "content-encoding:")) {
                const char *colon = std::strchr(line, ':');
                if (colon) {
                    while (*++colon == ' ') {}
                    std::strncpy(content_encoding, colon, sizeof(content_encoding) - 1);
                }
            }
        }

        ESP_LOGI(TAG, "HTTP %s %s (len=%u, chunked=%d, ct='%s', ce='%s')",
                 method, path, static_cast<unsigned>(content_len), is_chunked ? 1 : 0,
                 content_type, content_encoding);

        if (expect_continue) {
            static constexpr char CONT[] = "HTTP/1.1 100 Continue\r\n\r\n";
            if (!tls_write_all(tls, CONT, sizeof(CONT) - 1)) {
                break;
            }
        }

        // Helper to read/drain a request body (supports both Content-Length and Transfer-Encoding: chunked)
        auto read_small_body = [&](uint8_t *dst, size_t max_dst) -> size_t {
            size_t total = 0;
            uint8_t discard[256];
            if (is_chunked) {
                char cline[64];
                while (r.read_line(cline, sizeof(cline))) {
                    size_t chunk_sz = static_cast<size_t>(std::strtoul(cline, nullptr, 16));
                    if (chunk_sz == 0) {
                        r.read_line(cline, sizeof(cline)); // trailing CRLF
                        break;
                    }
                    size_t rem = chunk_sz;
                    while (rem > 0) {
                        if (total < max_dst) {
                            size_t want = (max_dst - total) < rem ? (max_dst - total) : rem;
                            size_t got = r.read_bytes(dst + total, want);
                            if (got == 0) {
                                return total;
                            }
                            total += got;
                            rem -= got;
                        } else {
                            size_t want = rem < sizeof(discard) ? rem : sizeof(discard);
                            size_t got = r.read_bytes(discard, want);
                            if (got == 0) {
                                return total;
                            }
                            rem -= got;
                        }
                    }
                    r.read_line(cline, sizeof(cline)); // chunk trailing CRLF
                }
            } else {
                size_t rem = content_len;
                while (rem > 0) {
                    if (total < max_dst) {
                        size_t want = (max_dst - total) < rem ? (max_dst - total) : rem;
                        size_t got = r.read_bytes(dst + total, want);
                        if (got == 0) {
                            return total;
                        }
                        total += got;
                        rem -= got;
                    } else {
                        size_t want = rem < sizeof(discard) ? rem : sizeof(discard);
                        size_t got = r.read_bytes(discard, want);
                        if (got == 0) {
                            return total;
                        }
                        rem -= got;
                    }
                }
            }
            return total;
        };

        if (std::strcmp(path, "/Discover") == 0) {
            uint8_t req_body[2048];
            read_small_body(req_body, sizeof(req_body));

            static constexpr char MEDIA_CAPS[] = "{\"Version\":1}";
            const bplist::kv_entry kvs[] = {
                {"ReceiverComputerName", reinterpret_cast<const uint8_t *>(COMPUTER_NAME), std::strlen(COMPUTER_NAME), false},
                {"ReceiverModelName", reinterpret_cast<const uint8_t *>(MODEL_NAME), std::strlen(MODEL_NAME), false},
                {"ReceiverMediaCapabilities", reinterpret_cast<const uint8_t *>(MEDIA_CAPS), sizeof(MEDIA_CAPS) - 1, true},
            };
            uint8_t resp[512];
            size_t resp_len = bplist::write_dict(resp, sizeof(resp), kvs, 3);
            if (!send_http_response(tls, "200 OK", "application/octet-stream", resp, resp_len)) {
                break;
            }
        } else if (std::strcmp(path, "/Ask") == 0) {
            uint8_t req_body[2048];
            size_t got = read_small_body(req_body, sizeof(req_body));

            char sender[64] = {};
            if (got > 0 && bplist::extract_ascii_after_key(req_body, got, "SenderComputerName", sender, sizeof(sender))) {
                ESP_LOGI(TAG, "AirDrop /Ask from '%s' -> auto-accepting", sender);
            }

            const bplist::kv_entry kvs[] = {
                {"ReceiverComputerName", reinterpret_cast<const uint8_t *>(COMPUTER_NAME), std::strlen(COMPUTER_NAME), false},
                {"ReceiverModelName", reinterpret_cast<const uint8_t *>(MODEL_NAME), std::strlen(MODEL_NAME), false},
            };
            uint8_t resp[512];
            size_t resp_len = bplist::write_dict(resp, sizeof(resp), kvs, 2);
            if (!send_http_response(tls, "200 OK", "application/octet-stream", resp, resp_len)) {
                break;
            }
        } else if (std::strcmp(path, "/Upload") == 0) {
            cpio_gzip_extractor extractor;
            esp_err_t err = extractor.init();
            uint8_t chunk_buf[1024];
            bool dumped_first = false;

            auto feed_upload = [&](const uint8_t *data, size_t len) {
                if (!dumped_first && len > 0) {
                    dumped_first = true;
                    size_t n = len < 24 ? len : 24;
                    ESP_LOG_BUFFER_HEX_LEVEL(TAG, data, n, ESP_LOG_INFO);
                }
                if (err == ESP_OK) {
                    err = extractor.feed(data, len);
                }
            };

            size_t total_rx = 0;
            size_t chunk_cnt = 0;
            bool got_zero_chunk = false;

            if (err == ESP_OK) {
                if (is_chunked) {
                    while (r.read_line(line, sizeof(line))) {
                        size_t chunk_sz = static_cast<size_t>(std::strtoul(line, nullptr, 16));
                        if (chunk_sz == 0) {
                            got_zero_chunk = true;
                            r.read_line(line, sizeof(line));
                            break;
                        }
                        ++chunk_cnt;
                        size_t rem = chunk_sz;
                        while (rem > 0) {
                            size_t want = rem < sizeof(chunk_buf) ? rem : sizeof(chunk_buf);
                            size_t got = r.read_bytes(chunk_buf, want);
                            if (got == 0) {
                                ESP_LOGW(TAG, "Upload EOF/timeout mid-chunk #%u (rem=%u, total=%u)",
                                         static_cast<unsigned>(chunk_cnt), static_cast<unsigned>(rem),
                                         static_cast<unsigned>(total_rx));
                                err = ESP_FAIL;
                                break;
                            }
                            total_rx += got;
                            feed_upload(chunk_buf, got);
                            rem -= got;
                        }
                        if (rem > 0) {
                            break;
                        }
                        r.read_line(line, sizeof(line));
                        if (extractor.is_complete()) {
                            // CPIO TRAILER!!! received; respond 200 OK immediately (don't stall waiting for EOF)
                            ESP_LOGI(TAG, "Archive complete at %u bytes (%u chunks)",
                                     static_cast<unsigned>(total_rx), static_cast<unsigned>(chunk_cnt));
                            close_conn = true;
                            break;
                        }
                    }
                    if (!got_zero_chunk && !extractor.is_complete()) {
                        ESP_LOGW(TAG, "Upload loop ended without 0-chunk (total=%u, chunks=%u, err=%s)",
                                 static_cast<unsigned>(total_rx), static_cast<unsigned>(chunk_cnt),
                                 esp_err_to_name(err));
                    }
                } else {
                    size_t rem = content_len;
                    while (rem > 0) {
                        size_t want = rem < sizeof(chunk_buf) ? rem : sizeof(chunk_buf);
                        size_t got = r.read_bytes(chunk_buf, want);
                        if (got == 0) {
                            err = ESP_FAIL;
                            break;
                        }
                        total_rx += got;
                        feed_upload(chunk_buf, got);
                        rem -= got;
                    }
                }
            }

            size_t num_files = 0;
            esp_err_t fin_err = extractor.finish(&num_files);
            if ((err == ESP_OK || extractor.is_complete()) && fin_err == ESP_OK) {
                ESP_LOGI(TAG, "AirDrop /Upload complete: %u file(s), %u rx bytes -> sending 200 OK",
                         static_cast<unsigned>(num_files), static_cast<unsigned>(total_rx));
                send_http_response(tls, "200 OK", "application/octet-stream", nullptr, 0, close_conn);
            } else {
                ESP_LOGE(TAG, "AirDrop /Upload failed (total=%u, chunks=%u, err=%s)",
                         static_cast<unsigned>(total_rx), static_cast<unsigned>(chunk_cnt),
                         esp_err_to_name(err));
                send_http_response(tls, "500 Internal Server Error", "text/plain", nullptr, 0, true);
                close_conn = true;
            }
        } else {
            send_http_response(tls, "404 Not Found", "text/plain", nullptr, 0);
        }

        if (close_conn) {
            break;
        }
    }

    esp_tls_server_session_delete(tls);
}
