#include "mdns_airdrop.hpp"

#include <cstdio>
#include <cstring>
#include <esp_log.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>

namespace {
inline void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

inline void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

size_t write_dns_label(uint8_t *buf, size_t pos, size_t max_len, const char *label)
{
    size_t len = std::strlen(label);
    if (len > 63 || pos + 1 + len > max_len) {
        return pos;
    }
    buf[pos++] = static_cast<uint8_t>(len);
    std::memcpy(buf + pos, label, len);
    return pos + len;
}

size_t write_dns_name(uint8_t *buf, size_t pos, size_t max_len, const char *const *labels)
{
    for (size_t i = 0; labels[i] != nullptr; ++i) {
        pos = write_dns_label(buf, pos, max_len, labels[i]);
    }
    if (pos < max_len) {
        buf[pos++] = 0x00;
    }
    return pos;
}
} // namespace

mdns_airdrop *mdns_airdrop::instance()
{
    static mdns_airdrop inst;
    return &inst;
}

esp_err_t mdns_airdrop::init(esp_netif_t *awdl_netif, const uint8_t mac[6])
{
    netif = awdl_netif;
    std::snprintf(instance_id, sizeof(instance_id), "%02x%02x%02x%02x%02x%02x",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    if_index = esp_netif_get_netif_impl_index(netif);

    sock = lwip_socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket() failed");
        return ESP_FAIL;
    }

    int reuse = 1;
    lwip_setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in6 bind_addr = {};
    bind_addr.sin6_family = AF_INET6;
    bind_addr.sin6_port = htons(5353);
    bind_addr.sin6_addr = in6addr_any;
    if (lwip_bind(sock, reinterpret_cast<sockaddr *>(&bind_addr), sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "bind(:5353) failed");
        lwip_close(sock);
        sock = -1;
        return ESP_FAIL;
    }

    // Join IPv6 mDNS multicast group ff02::fb on AWDL interface
    ipv6_mreq mreq = {};
    inet6_aton("ff02::fb", &mreq.ipv6mr_multiaddr);
    mreq.ipv6mr_interface = static_cast<unsigned int>(if_index);
    if (lwip_setsockopt(sock, IPPROTO_IPV6, IPV6_JOIN_GROUP, &mreq, sizeof(mreq)) < 0) {
        ESP_LOGW(TAG, "IPV6_JOIN_GROUP ff02::fb failed (if_idx=%d)", if_index);
    }

    unsigned int out_if = static_cast<unsigned int>(if_index);
    lwip_setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_IF, &out_if, sizeof(out_if));
    int hops = 255;
    lwip_setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops));

    timeval tv = {};
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    lwip_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    BaseType_t ok = xTaskCreate(task_entry, "mdns_airdrop", 4096, this, 4, &task_handle);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "IPv6 mDNS AirDrop responder ready (%s._airdrop._tcp.local -> %s.local:%u)",
             instance_id, HOST_LABEL, AIRDROP_PORT);
    return ESP_OK;
}

void mdns_airdrop::task_entry(void *arg)
{
    static_cast<mdns_airdrop *>(arg)->run();
}

void mdns_airdrop::run()
{
    uint8_t rx[512];
    sockaddr_in6 src = {};
    socklen_t srclen = sizeof(src);

    // Send initial announcements shortly after startup
    vTaskDelay(pdMS_TO_TICKS(500));
    send_announcement();

    while (true) {
        int n = lwip_recvfrom(sock, rx, sizeof(rx), 0, reinterpret_cast<sockaddr *>(&src), &srclen);
        if (n >= 12) {
            // Check QR bit == 0 (query) and answer if it mentions airdrop or c5drop
            bool is_query = (rx[2] & 0x80) == 0;
            if (is_query) {
                // Quick substring scan for "airdrop" or "c5drop" in DNS wire labels
                bool match = false;
                for (int i = 12; i + 6 < n; ++i) {
                    if (std::memcmp(rx + i, "airdrop", 7) == 0 ||
                        std::memcmp(rx + i, HOST_LABEL, 6) == 0) {
                        match = true;
                        break;
                    }
                }
                if (match) {
                    ESP_LOGI(TAG, "Received mDNS query for AirDrop (%d bytes) -> replying", n);
                    send_announcement();
                    // Also send unicast reply directly to querier
                    esp_ip6_addr_t ip6 = {};
                    if (esp_netif_get_ip6_linklocal(netif, &ip6) == ESP_OK) {
                        uint8_t pkt[512];
                        size_t plen = build_response(pkt, sizeof(pkt), ip6);
                        if (plen > 0) {
                            src.sin6_scope_id = static_cast<uint32_t>(if_index);
                            lwip_sendto(sock, pkt, plen, 0, reinterpret_cast<const sockaddr *>(&src), sizeof(src));
                        }
                    }
                }
            }
        } else {
            // Periodic unsolicited announcement every 2s (recv timeout)
            send_announcement();
        }
    }
}

void mdns_airdrop::send_announcement()
{
    esp_ip6_addr_t ip6 = {};
    if (esp_netif_get_ip6_linklocal(netif, &ip6) != ESP_OK) {
        return;
    }

    uint8_t pkt[512];
    size_t len = build_response(pkt, sizeof(pkt), ip6);
    if (len == 0) {
        return;
    }

    sockaddr_in6 dst = {};
    dst.sin6_family = AF_INET6;
    dst.sin6_port = htons(5353);
    dst.sin6_scope_id = static_cast<uint32_t>(if_index);
    inet6_aton("ff02::fb", &dst.sin6_addr);

    lwip_sendto(sock, pkt, len, 0, reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
}

size_t mdns_airdrop::build_response(uint8_t *buf, size_t max_len, const esp_ip6_addr_t &ip6)
{
    if (max_len < 300) {
        return 0;
    }
    std::memset(buf, 0, 12);
    // DNS Header: QR=1, AA=1 (0x8400), ANCOUNT=4 (PTR, SRV, TXT, AAAA)
    put_be16(buf + 2, 0x8400);
    put_be16(buf + 6, 4);
    size_t pos = 12;

    const char *svc_name[] = {"_airdrop", "_tcp", "local", nullptr};
    const char *inst_name[] = {instance_id, "_airdrop", "_tcp", "local", nullptr};
    const char *host_name[] = {HOST_LABEL, "local", nullptr};

    // 1. PTR: _airdrop._tcp.local -> <instance>._airdrop._tcp.local
    pos = write_dns_name(buf, pos, max_len, svc_name);
    put_be16(buf + pos, 12);      // TYPE PTR
    put_be16(buf + pos + 2, 1);   // CLASS IN
    put_be32(buf + pos + 4, 120); // TTL
    size_t rdlen_pos = pos + 8;
    pos += 10;
    size_t rdata_start = pos;
    pos = write_dns_name(buf, pos, max_len, inst_name);
    put_be16(buf + rdlen_pos, static_cast<uint16_t>(pos - rdata_start));

    // 2. SRV: <instance>._airdrop._tcp.local -> c5drop.local:8770
    pos = write_dns_name(buf, pos, max_len, inst_name);
    put_be16(buf + pos, 33);          // TYPE SRV
    put_be16(buf + pos + 2, 0x8001);  // CLASS IN + cache-flush
    put_be32(buf + pos + 4, 120);
    rdlen_pos = pos + 8;
    pos += 10;
    rdata_start = pos;
    put_be16(buf + pos, 0);           // Priority
    put_be16(buf + pos + 2, 0);       // Weight
    put_be16(buf + pos + 4, AIRDROP_PORT);
    pos += 6;
    pos = write_dns_name(buf, pos, max_len, host_name);
    put_be16(buf + rdlen_pos, static_cast<uint16_t>(pos - rdata_start));

    // 3. TXT: <instance>._airdrop._tcp.local -> "flags=1019" (0x03fb, standard macOS/OpenDrop flags)
    static constexpr char TXT_FLAGS[] = "flags=1019";
    const size_t txt_len = sizeof(TXT_FLAGS) - 1;
    pos = write_dns_name(buf, pos, max_len, inst_name);
    put_be16(buf + pos, 16);          // TYPE TXT
    put_be16(buf + pos + 2, 0x8001);  // CLASS IN + cache-flush
    put_be32(buf + pos + 4, 120);
    put_be16(buf + pos + 8, static_cast<uint16_t>(1 + txt_len));
    pos += 10;
    buf[pos++] = static_cast<uint8_t>(txt_len);
    std::memcpy(buf + pos, TXT_FLAGS, txt_len);
    pos += txt_len;

    // 4. AAAA: c5drop.local -> fe80::...
    pos = write_dns_name(buf, pos, max_len, host_name);
    put_be16(buf + pos, 28);          // TYPE AAAA
    put_be16(buf + pos + 2, 0x8001);  // CLASS IN + cache-flush
    put_be32(buf + pos + 4, 120);
    put_be16(buf + pos + 8, 16);      // 16-byte IPv6 address
    pos += 10;
    std::memcpy(buf + pos, ip6.addr, 16);
    pos += 16;

    return pos;
}
