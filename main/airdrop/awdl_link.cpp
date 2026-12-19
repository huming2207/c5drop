#include "awdl_link.hpp"

#include <cstdio>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif_net_stack.h>
#include <esp_timer.h>

namespace {
constexpr uint8_t APPLE_OUI[3] = {0x00, 0x17, 0xF2};
constexpr uint8_t AWDL_LLC_SNAP[8] = {0xAA, 0xAA, 0x03, 0x00, 0x17, 0xF2, 0x08, 0x00};
constexpr uint8_t SOCIAL_CHANNELS[2] = {149, 44};

inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

inline uint16_t get_le16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t get_le32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void write_opclass_chan(uint8_t *p, uint8_t ch)
{
    p[0] = ch;
    p[1] = (ch >= 149) ? 124 : 115; // 5 GHz 20 MHz: UNII-3 (124) or UNII-1 (115)
}
} // namespace

awdl_link *awdl_link::instance()
{
    static awdl_link inst;
    return &inst;
}

esp_err_t awdl_link::init(uint8_t initial_ch)
{
    channel.store(initial_ch);

    rx_queue = xQueueCreate(48, sizeof(rx_pkt *));
    if (!rx_queue) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = init_wifi();
    if (err != ESP_OK) {
        return err;
    }

    err = init_netif();
    if (err != ESP_OK) {
        return err;
    }

    BaseType_t ok = xTaskCreate(worker_entry, "awdl_worker", 4096, this, 6, &worker_task);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "AWDL 5GHz link active, scanning [149, 44] (MAC %02x:%02x:%02x:%02x:%02x:%02x)",
             self_mac[0], self_mac[1], self_mac[2], self_mac[3], self_mac[4], self_mac[5]);
    return ESP_OK;
}

esp_err_t awdl_link::init_wifi()
{
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) {
        return err;
    }

    // Allow 5 GHz UNII-1 (ch 44) and UNII-3 (ch 149)
    esp_wifi_set_country_code("CN", false);

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        return err;
    }

    wifi_bandwidths_t bw = {
        .ghz_2g = WIFI_BW20,
        .ghz_5g = WIFI_BW20,
    };
    esp_wifi_set_bandwidths(WIFI_IF_STA, &bw);

    esp_wifi_register_80211_tx_cb(&awdl_link::wifi_80211_tx_done_cb);

    err = esp_wifi_start();
    if (err != ESP_OK) {
        return err;
    }

    esp_wifi_set_band_mode(WIFI_BAND_MODE_5G_ONLY);
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_get_mac(WIFI_IF_STA, self_mac);
    std::memcpy(master_mac, self_mac, 6);
    std::memcpy(sync_mac, self_mac, 6);

    err = set_channel_now(channel.load());
    if (err != ESP_OK) {
        return err;
    }

    wifi_promiscuous_filter_t filter = {};
    filter.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA;
    esp_wifi_set_promiscuous_filter(&filter);
    esp_wifi_set_promiscuous_rx_cb(&awdl_link::wifi_promiscuous_cb);
    return esp_wifi_set_promiscuous(true);
}

void awdl_link::wifi_80211_tx_done_cb(const esp_80211_tx_info_t *tx_info)
{
    auto *self = instance();
    if (!tx_info) {
        return;
    }
    if (!self->tx_cb_logged) {
        self->tx_cb_logged = true;
        ESP_LOGI(TAG, "802.11 TX done cb: status=%d rate=%d len=%u",
                 static_cast<int>(tx_info->tx_status),
                 static_cast<int>(tx_info->rate),
                 static_cast<unsigned>(tx_info->data_len));
    }
    // Log unicast data TX status (first 10) to verify whether Mac hardware-ACKs our frames
    static uint32_t uc_cb_cnt = 0;
    if (tx_info->data && (tx_info->data[0] & 0x0C) == 0x08 && (tx_info->data[4] & 0x01) == 0 && uc_cb_cnt < 10) {
        ++uc_cb_cnt;
        ESP_LOGI(TAG, "Unicast TX #%u to %02x:%02x:%02x:%02x:%02x:%02x: status=%d rate=%d len=%u",
                 static_cast<unsigned>(uc_cb_cnt),
                 tx_info->data[4], tx_info->data[5], tx_info->data[6],
                 tx_info->data[7], tx_info->data[8], tx_info->data[9],
                 static_cast<int>(tx_info->tx_status),
                 static_cast<int>(tx_info->rate),
                 static_cast<unsigned>(tx_info->data_len));
    }
}

esp_err_t awdl_link::set_channel_now(uint8_t ch)
{
    esp_err_t err = esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_channel(%u) failed: %s", ch, esp_err_to_name(err));
        return err;
    }
    channel.store(ch);
    return ESP_OK;
}

esp_err_t awdl_link::init_netif()
{
    esp_netif_inherent_config_t base_cfg = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base_cfg.if_key = "AWDL0";
    base_cfg.if_desc = "awdl0";
    base_cfg.route_prio = 100;
    base_cfg.flags = static_cast<esp_netif_flags_t>(ESP_NETIF_FLAG_AUTOUP);

    esp_netif_driver_ifconfig_t drv_cfg = {};
    drv_cfg.handle = this;
    drv_cfg.transmit = &awdl_link::netif_transmit;
    drv_cfg.driver_free_rx_buffer = &awdl_link::netif_free_rx;

    esp_netif_config_t cfg = {};
    cfg.base = &base_cfg;
    cfg.driver = &drv_cfg;
    cfg.stack = ESP_NETIF_NETSTACK_DEFAULT_ETH;

    netif = esp_netif_new(&cfg);
    if (!netif) {
        return ESP_ERR_NO_MEM;
    }

    esp_netif_set_mac(netif, self_mac);
    esp_netif_action_start(netif, nullptr, 0, nullptr);
    esp_netif_action_connected(netif, nullptr, 0, nullptr);

    esp_err_t err = esp_netif_create_ip6_linklocal(netif);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "create_ip6_linklocal failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

bool awdl_link::get_ip6_linklocal(esp_ip6_addr_t *out) const
{
    if (!netif || !out) {
        return false;
    }
    return esp_netif_get_ip6_linklocal(netif, out) == ESP_OK;
}

void awdl_link::wifi_promiscuous_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (!buf) {
        return;
    }
    const auto *pkt = static_cast<const wifi_promiscuous_pkt_t *>(buf);
    instance()->handle_promiscuous(pkt->payload, pkt->rx_ctrl.sig_len, pkt->rx_ctrl.rssi, type);
}

void awdl_link::handle_promiscuous(const uint8_t *frame, size_t len, int rssi, wifi_promiscuous_pkt_type_t type)
{
    if (len < 28) {
        return;
    }
    if (std::memcmp(frame + 16, BSSID, 6) != 0) {
        return;
    }
    if (std::memcmp(frame + 10, self_mac, 6) == 0) {
        return;
    }

    if (type == WIFI_PKT_MGMT) {
        handle_action_frame(frame, len, rssi);
    } else if (type == WIFI_PKT_DATA) {
        handle_data_frame(frame, len);
    }
}

void awdl_link::handle_action_frame(const uint8_t *frame, size_t len, int rssi)
{
    if ((frame[0] & 0xFC) != 0xD0 || len < 24 + 16) {
        return;
    }
    const uint8_t *body = frame + 24;
    if (body[0] != 0x7F || std::memcmp(body + 1, APPLE_OUI, 3) != 0 || body[4] != 0x08) {
        return;
    }

    int64_t now_us = esp_timer_get_time();
    rx_action_count.fetch_add(1, std::memory_order_relaxed);
    last_peer_us.store(now_us, std::memory_order_relaxed);

    const uint8_t subtype = body[6];
    const uint8_t *sa = frame + 10;

    // Capture peer's AWDL clock so our immediate PSF reply matches their AW timing
    peer_rx_local_us = now_us;
    peer_phy_tx = get_le32(body + 8);
    peer_target_tx = get_le32(body + 12);

    size_t pos = 16;
    size_t body_len = len - 24 - 4;
    char tlv_summary[128] = {};
    size_t sum_pos = 0;
    while (pos + 3 <= body_len) {
        uint8_t tlv_type = body[pos];
        uint16_t tlv_len = get_le16(body + pos + 1);
        pos += 3;
        if (pos + tlv_len > body_len) {
            break;
        }
        const uint8_t *val = body + pos;

        if (!peer_tlvs_logged && sum_pos + 12 < sizeof(tlv_summary)) {
            sum_pos += static_cast<size_t>(std::snprintf(
                tlv_summary + sum_pos, sizeof(tlv_summary) - sum_pos,
                "%02x(%u) ", tlv_type, static_cast<unsigned>(tlv_len)));
        }

        if (tlv_type == 0x04 && tlv_len >= 31) {
            peer_tx_down_counter = get_le16(val + 1);
            aw_seq = get_le16(val + 29);
            if (tlv_len <= sizeof(peer_sync_tlv)) {
                std::memcpy(peer_sync_tlv, val, tlv_len);
                peer_sync_tlv_len = tlv_len;
            }
        } else if (tlv_type == 0x12 && tlv_len >= 38 && !peer_tlvs_logged) {
            ESP_LOGI(TAG, "Peer ChanSeq (enc=%u, step=%u): %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u",
                     val[1], val[3],
                     val[6], val[8], val[10], val[12], val[14], val[16], val[18], val[20],
                     val[22], val[24], val[26], val[28], val[30], val[32], val[34], val[36]);
        } else if (tlv_type == 0x07 && tlv_len >= 8 && !peer_tlvs_logged) {
            ESP_LOGI(TAG, "Peer HT(07, len=%u): %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                     static_cast<unsigned>(tlv_len),
                     val[0], val[1], val[2], val[3], val[4], val[5], val[6], val[7],
                     tlv_len > 8 ? val[8] : 0);
        } else if (tlv_type == 0x0C && tlv_len >= 14 && !peer_tlvs_logged) {
            ESP_LOGI(TAG, "Peer DataPath(0c, len=%u): flags=0x%04x cc=%.2s social=0x%04x",
                     static_cast<unsigned>(tlv_len),
                     get_le16(val + 0), reinterpret_cast<const char *>(val + 2), get_le16(val + 5));
        } else if (tlv_type == 0x15 && tlv_len >= 2 && !peer_tlvs_logged) {
            ESP_LOGI(TAG, "Peer Version(15): ver=0x%02x devclass=0x%02x", val[0], val[1]);
        } else if (tlv_type == 0x05 && tlv_len >= 19) {
            uint32_t peer_top_metric = get_le32(val + 11);
            bool master_stale = (now_us - last_master_us) > 2000000;
            if (peer_top_metric >= master_metric || !peer_locked.load() || master_stale) {
                std::memcpy(master_mac, val + 5, 6);
                std::memcpy(sync_mac, sa, 6);
                master_metric = peer_top_metric;
                master_distance = static_cast<uint8_t>(val[3] + 1);
                last_master_us = now_us;
            }
        } else if ((tlv_type == 0x17 || tlv_type == 0x18) && tlv_len >= 32) {
            // Election Parameters v2 (0x18 on modern macOS/iOS, 0x17 legacy)
            uint32_t peer_top_metric = get_le32(val + 20);
            bool master_stale = (now_us - last_master_us) > 2000000;
            if (peer_top_metric >= master_metric || !peer_locked.load() || master_stale) {
                std::memcpy(master_mac, val + 0, 6);
                std::memcpy(sync_mac, sa, 6);
                master_counter = get_le32(val + 12);
                master_distance = static_cast<uint8_t>(get_le32(val + 16) + 1);
                master_metric = peer_top_metric;
                last_master_us = now_us;
            }
            if (tlv_type == 0x18 && tlv_len <= sizeof(peer_elec2_tlv)) {
                std::memcpy(peer_elec2_tlv, val, tlv_len);
                peer_elec2_tlv_len = tlv_len;
            }
        }
        pos += tlv_len;
    }

    // Trigger immediate PSF reply while the Apple peer is awake in this AW!
    reply_psf_pending.store(true, std::memory_order_release);

    if (!peer_tlvs_logged) {
        peer_tlvs_logged = true;
        ESP_LOGI(TAG, "Peer %02x:%02x:%02x:%02x:%02x:%02x TLVs: %s",
                 sa[0], sa[1], sa[2], sa[3], sa[4], sa[5], tlv_summary);
    }

    // Log each distinct peer MAC seen (up to 4)
    bool known_peer = false;
    for (size_t i = 0; i < seen_peer_cnt; ++i) {
        if (std::memcmp(seen_peers[i], sa, 6) == 0) {
            known_peer = true;
            break;
        }
    }
    if (!known_peer && seen_peer_cnt < 4) {
        std::memcpy(seen_peers[seen_peer_cnt++], sa, 6);
        ESP_LOGI(TAG, "Saw AWDL peer #%u: %02x:%02x:%02x:%02x:%02x:%02x (subtype=%u, rssi=%d, master=%02x:%02x:%02x:%02x:%02x:%02x, aw_seq=%u)",
                 static_cast<unsigned>(seen_peer_cnt),
                 sa[0], sa[1], sa[2], sa[3], sa[4], sa[5],
                 subtype, rssi,
                 master_mac[0], master_mac[1], master_mac[2],
                 master_mac[3], master_mac[4], master_mac[5],
                 static_cast<unsigned>(aw_seq));
    }

    if (!peer_locked.exchange(true)) {
        ESP_LOGI(TAG, "LOCKED AWDL ch %u! Peer %02x:%02x:%02x:%02x:%02x:%02x (subtype=%u, rssi=%d, master=%02x:%02x:%02x:%02x:%02x:%02x)",
                 channel.load(),
                 sa[0], sa[1], sa[2], sa[3], sa[4], sa[5],
                 subtype, rssi,
                 master_mac[0], master_mac[1], master_mac[2],
                 master_mac[3], master_mac[4], master_mac[5]);
    }
}

void awdl_link::handle_data_frame(const uint8_t *frame, size_t len)
{
    uint8_t fc0 = frame[0];
    uint8_t fc1 = frame[1];
    if ((fc1 & 0x03) != 0) {
        return;
    }
    size_t hdr_len = 24;
    if ((fc0 & 0xFC) == 0x88) {
        hdr_len = 26;
        if ((fc1 & 0x80) != 0) {
            hdr_len += 4; // +HTC / Order bit present on 802.11n/ac/ax QoS Data
        }
    } else if ((fc0 & 0xFC) != 0x08) {
        return;
    }

    const uint8_t *da = frame + 4;
    const uint8_t *sa = frame + 10;
    const bool is_multicast = (da[0] & 0x01) != 0;
    if (!is_multicast && std::memcmp(da, self_mac, 6) != 0) {
        return;
    }

    if (len < hdr_len + 8 + 8 + 4) {
        return;
    }
    const uint8_t *llc = frame + hdr_len;
    if (std::memcmp(llc, AWDL_LLC_SNAP, sizeof(AWDL_LLC_SNAP)) != 0) {
        if (drop_log_cnt < 8) {
            ++drop_log_cnt;
            ESP_LOGW(TAG, "Drop AWDL Data (bad LLC): from=%02x:%02x:%02x:%02x:%02x:%02x fc=%02x:%02x hdr=%u len=%u bytes=%02x %02x %02x %02x %02x %02x %02x %02x",
                     sa[0], sa[1], sa[2], sa[3], sa[4], sa[5],
                     fc0, fc1, static_cast<unsigned>(hdr_len), static_cast<unsigned>(len),
                     llc[0], llc[1], llc[2], llc[3], llc[4], llc[5], llc[6], llc[7]);
        }
        return;
    }

    const uint8_t *awdl_hdr = llc + 8;
    const uint8_t *payload = awdl_hdr + 8;
    size_t payload_len = len - (hdr_len + 16) - 4;
    if (payload_len == 0 || payload_len > 1500) {
        return;
    }

    auto *pkt = static_cast<rx_pkt *>(heap_caps_malloc(sizeof(rx_pkt), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!pkt) {
        return;
    }

    std::memcpy(pkt->data, da, 6);
    std::memcpy(pkt->data + 6, sa, 6);
    pkt->data[12] = awdl_hdr[6];
    pkt->data[13] = awdl_hdr[7];
    std::memcpy(pkt->data + 14, payload, payload_len);
    pkt->len = static_cast<uint16_t>(14 + payload_len);

    if (xQueueSend(rx_queue, &pkt, 0) != pdTRUE) {
        heap_caps_free(pkt);
    } else {
        uint32_t cnt = rx_data_count.fetch_add(1, std::memory_order_relaxed) + 1;
        uint8_t next_hdr = (payload_len >= 40 && awdl_hdr[6] == 0x86 && awdl_hdr[7] == 0xDD) ? payload[6] : 0;
        bool log_uc = (!is_multicast && (uc_rx_log_cnt < 15 || next_hdr == 58));
        if (log_uc) {
            ++uc_rx_log_cnt;
        }
        if (cnt <= 5 || (cnt % 50) == 0 || log_uc) {
            ESP_LOGI(TAG, "RX AWDL Data #%u (from=%02x:%02x:%02x:%02x:%02x:%02x, %s, nh=%u, len=%u, hdr=%02x %02x %02x %02x %02x %02x)",
                     static_cast<unsigned>(cnt),
                     sa[0], sa[1], sa[2], sa[3], sa[4], sa[5],
                     is_multicast ? "mc" : "uc",
                     static_cast<unsigned>(next_hdr), static_cast<unsigned>(payload_len),
                     awdl_hdr[0], awdl_hdr[1], awdl_hdr[2], awdl_hdr[3], awdl_hdr[4], awdl_hdr[5]);
        }
    }
}

esp_err_t awdl_link::netif_transmit(void *h, void *buffer, size_t len)
{
    auto *self = static_cast<awdl_link *>(h);
    if (!buffer || len < 14 || len > 1440) {
        return ESP_ERR_INVALID_ARG;
    }

    const auto *eth = static_cast<const uint8_t *>(buffer);
    const size_t payload_len = len - 14;
    const size_t frame_len = 24 + 8 + 8 + payload_len;
    if (frame_len > 1500) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t frame[1500];
    std::memset(frame, 0, 24);
    frame[0] = 0x08;
    frame[1] = 0x00;
    std::memcpy(frame + 4, eth, 6);
    std::memcpy(frame + 10, self->self_mac, 6);
    std::memcpy(frame + 16, BSSID, 6);

    std::memcpy(frame + 24, AWDL_LLC_SNAP, sizeof(AWDL_LLC_SNAP));

    uint8_t *awdl_hdr = frame + 32;
    awdl_hdr[0] = 0x03;
    awdl_hdr[1] = 0x04;
    put_le16(awdl_hdr + 2, self->data_seq++);
    awdl_hdr[4] = 0x00;
    awdl_hdr[5] = 0x00;
    awdl_hdr[6] = eth[12];
    awdl_hdr[7] = eth[13];

    std::memcpy(frame + 40, eth + 14, payload_len);

    esp_err_t err = esp_wifi_80211_tx(WIFI_IF_STA, frame, static_cast<int>(frame_len), true);
    if (err == ESP_OK) {
        uint32_t cnt = self->tx_data_count.fetch_add(1, std::memory_order_relaxed) + 1;
        bool is_uc = (eth[0] & 0x01) == 0;
        uint8_t next_hdr = (payload_len >= 40 && eth[12] == 0x86 && eth[13] == 0xDD) ? eth[14 + 6] : 0;
        bool log_uc = (is_uc && (self->uc_tx_log_cnt < 15 || next_hdr == 58));
        if (log_uc) {
            ++self->uc_tx_log_cnt;
        }
        if (cnt <= 5 || (cnt % 50) == 0 || log_uc) {
            ESP_LOGI(TAG, "TX AWDL Data #%u (dst=%02x:%02x:%02x:%02x:%02x:%02x, nh=%u, len=%u)",
                     static_cast<unsigned>(cnt),
                     eth[0], eth[1], eth[2], eth[3], eth[4], eth[5],
                     static_cast<unsigned>(next_hdr),
                     static_cast<unsigned>(payload_len));
        }
    } else {
        ESP_LOGW(TAG, "AWDL data TX failed: %s", esp_err_to_name(err));
    }
    return err;
}

void awdl_link::netif_free_rx(void *h, void *buffer)
{
    (void)h;
    if (buffer) {
        heap_caps_free(buffer);
    }
}

void awdl_link::worker_entry(void *arg)
{
    static_cast<awdl_link *>(arg)->worker_loop();
}

void awdl_link::worker_loop()
{
    int64_t last_psf_us = 0;
    int64_t last_hop_us = esp_timer_get_time();
    size_t scan_idx = 0;
    bool ip6_logged = false;

    while (true) {
        rx_pkt *pkt = nullptr;
        if (xQueueReceive(rx_queue, &pkt, pdMS_TO_TICKS(5)) == pdTRUE && pkt) {
            esp_netif_receive(netif, pkt->data, pkt->len, pkt);
            // Drain any burst packets immediately so rx_queue never backs up
            while (xQueueReceive(rx_queue, &pkt, 0) == pdTRUE && pkt) {
                esp_netif_receive(netif, pkt->data, pkt->len, pkt);
            }
        }

        int64_t now_us = esp_timer_get_time();

        if (!ip6_logged) {
            esp_ip6_addr_t ip6 = {};
            if (esp_netif_get_ip6_linklocal(netif, &ip6) == ESP_OK) {
                ESP_LOGI(TAG, "AWDL IPv6 link-local preferred: " IPV6STR, IPV62STR(ip6));
                ip6_logged = true;
            }
        }

        if (peer_locked.load() && (now_us - last_peer_us.load()) > 8000000) {
            peer_locked.store(false);
            std::memcpy(master_mac, self_mac, 6);
            std::memcpy(sync_mac, self_mac, 6);
            master_metric = 60;
            master_distance = 0;
            ESP_LOGI(TAG, "AWDL peer idle, resuming social channel scan");
        }

        if (!peer_locked.load() && (now_us - last_hop_us) >= 1200000) {
            scan_idx = (scan_idx + 1) % 2;
            set_channel_now(SOCIAL_CHANNELS[scan_idx]);
            last_hop_us = now_us;
        }

        // Send PSF immediately when we hear a peer's Action frame (inside their AW),
        // or periodically every 100ms
        bool do_reply = reply_psf_pending.exchange(false, std::memory_order_acq_rel);
        if (do_reply || (now_us - last_psf_us >= 100000)) {
            if (!do_reply || (now_us - last_psf_us >= 25000)) {
                send_psf_action();
                last_psf_us = now_us;
            }
        }
    }
}

void awdl_link::send_psf_action()
{
    const uint8_t ch = channel.load();
    uint8_t frame[384];
    std::memset(frame, 0, sizeof(frame));
    size_t pos = 0;

    // 802.11 Mgmt Action header (24 bytes)
    frame[0] = 0xD0;
    frame[1] = 0x00;
    std::memset(frame + 4, 0xFF, 6);
    std::memcpy(frame + 10, self_mac, 6);
    std::memcpy(frame + 16, BSSID, 6);
    pos = 24;

    // Vendor Specific Action + Apple OUI
    frame[pos++] = 0x7F;
    std::memcpy(frame + pos, APPLE_OUI, 3);
    pos += 3;

    // AWDL Action Header (12 bytes) — sync phy_tx/target_tx to peer's clock when locked
    int64_t now_us = esp_timer_get_time();
    uint32_t phy_tx = static_cast<uint32_t>(now_us);
    uint32_t target_tx = phy_tx;
    if (peer_locked.load() && peer_rx_local_us > 0) {
        uint32_t delta = static_cast<uint32_t>(now_us - peer_rx_local_us);
        phy_tx = peer_phy_tx + delta;
        target_tx = peer_target_tx;
    }

    frame[pos++] = 0x08; // Type: AWDL
    frame[pos++] = 0x10; // Version 1.0
    frame[pos++] = 0x00; // Subtype: PSF
    frame[pos++] = 0x00;
    put_le32(frame + pos, phy_tx);
    pos += 4;
    put_le32(frame + pos, target_tx);
    pos += 4;

    // TLV 0x04: Synchronization Parameters (mirror peer's exact 73-byte TLV layout when available)
    if (peer_sync_tlv_len >= 31 && peer_sync_tlv_len <= sizeof(peer_sync_tlv)) {
        frame[pos++] = 0x04;
        put_le16(frame + pos, peer_sync_tlv_len);
        pos += 2;
        std::memcpy(frame + pos, peer_sync_tlv, peer_sync_tlv_len);
        frame[pos + 0] = ch;
        frame[pos + 3] = ch;
        std::memcpy(frame + pos + 21, master_mac, 6);
        // If embedded channel sequence is present (len == 73, starts at offset 33),
        // advertise our social channel in all 16 slots so peer knows we stay on ch
        if (peer_sync_tlv_len >= 71) {
            uint8_t *cs = frame + pos + 33;
            cs[0] = 15;   // 16 slots
            cs[1] = 0x03; // OPCLASS
            cs[2] = 0x00;
            cs[3] = 0x03;
            put_le16(cs + 4, 0xFFFF);
            for (int i = 0; i < 16; ++i) {
                write_opclass_chan(cs + 6 + i * 2, ch);
            }
        }
        pos += peer_sync_tlv_len;
    } else {
        frame[pos++] = 0x04;
        put_le16(frame + pos, 34);
        pos += 2;
        uint8_t *t = frame + pos;
        t[0] = ch;
        put_le16(t + 1, peer_tx_down_counter);
        t[3] = ch;
        t[4] = 0x00;
        put_le16(t + 5, 16);
        put_le16(t + 7, 110);
        put_le16(t + 9, 0x1800);
        put_le16(t + 11, 16);
        put_le16(t + 13, 16);
        put_le16(t + 15, 0);
        t[17] = 3;
        t[18] = 3;
        t[19] = 3;
        t[20] = 3;
        std::memcpy(t + 21, master_mac, 6);
        t[27] = 4;
        t[28] = 0;
        put_le16(t + 29, aw_seq);
        put_le16(t + 31, 0);
        t[33] = 0;
        pos += 34;
    }

    // TLV 0x05: Election Parameters v1 (len 21)
    {
        frame[pos++] = 0x05;
        put_le16(frame + pos, 21);
        pos += 2;
        uint8_t *t = frame + pos;
        t[0] = 0;
        put_le16(t + 1, 0);
        t[3] = master_distance;
        t[4] = 0;
        std::memcpy(t + 5, master_mac, 6);
        put_le32(t + 11, master_metric);
        put_le32(t + 15, 60);
        put_le16(t + 19, 0);
        pos += 21;
    }

    // TLV 0x18: Election Parameters v2 (len 40, matching modern macOS/iOS)
    {
        uint16_t e2_len = (peer_elec2_tlv_len >= 36 && peer_elec2_tlv_len <= sizeof(peer_elec2_tlv))
                              ? peer_elec2_tlv_len
                              : 40;
        frame[pos++] = 0x18;
        put_le16(frame + pos, e2_len);
        pos += 2;
        uint8_t *t = frame + pos;
        if (peer_elec2_tlv_len == e2_len) {
            std::memcpy(t, peer_elec2_tlv, e2_len);
        } else {
            std::memset(t, 0, e2_len);
        }
        std::memcpy(t + 0, master_mac, 6);
        std::memcpy(t + 6, sync_mac, 6);
        put_le32(t + 12, master_counter);
        put_le32(t + 16, master_distance);
        put_le32(t + 20, master_metric);
        put_le32(t + 24, 60); // self_metric
        put_le32(t + 28, 0);
        put_le32(t + 32, 0);
        pos += e2_len;
    }

    // TLV 0x12: Channel Sequence (len 41: 6-byte hdr + 16 * 2-byte OPCLASS slots + 3-byte pad)
    {
        frame[pos++] = 0x12;
        put_le16(frame + pos, 41);
        pos += 2;
        uint8_t *t = frame + pos;
        t[0] = 15;
        t[1] = 0x03; // OPCLASS
        t[2] = 0x00;
        t[3] = 0x03;
        put_le16(t + 4, 0xFFFF);
        for (int i = 0; i < 16; ++i) {
            write_opclass_chan(t + 6 + i * 2, ch);
        }
        t[38] = 0x00;
        t[39] = 0x00;
        t[40] = 0x00;
        pos += 41;
    }

    // TLV 0x07: HT Capabilities (len 9: 20 MHz, 1x1 SISO MCS 0..7)
    {
        frame[pos++] = 0x07;
        put_le16(frame + pos, 9);
        pos += 2;
        uint8_t *t = frame + pos;
        put_le16(t + 0, 0x0000); // unknown
        put_le16(t + 2, 0x010C); // HT cap: 20MHz only, RX STBC 1 stream (no 40MHz)
        t[4] = 0x03;             // A-MPDU params
        t[5] = 0xFF;             // RX MCS bitmask stream 1 (MCS 0..7)
        t[6] = 0x00;
        t[7] = 0x00;
        t[8] = 0x00;
        pos += 9;
    }

    // TLV 0x0C: Data Path State (len 15: flags[2] + country[3] + social_channels[2] + awdl_addr[6] + ext_flags[2])
    {
        frame[pos++] = 0x0C;
        put_le16(frame + pos, 15);
        pos += 2;
        uint8_t *t = frame + pos;
        // 0x8F24: awdl_addr(bit2) | dualband(bit5) | country(bit8) | social(bit9) | airplay_solo(bit10) | umi(bit11) | ext_flags(bit15)
        put_le16(t + 0, 0x8F24);
        t[2] = 'C';
        t[3] = 'N';
        t[4] = 0x00;
        // social_channels bitmask: bit0=ch6 (0x0001), bit1=ch44 (0x0002), bit2=ch149 (0x0004)
        uint16_t social_mask = (ch >= 149) ? 0x0004 : 0x0002;
        put_le16(t + 5, social_mask);
        std::memcpy(t + 7, self_mac, 6);
        put_le16(t + 13, 0x0000); // ext_flags
        pos += 15;
    }

    // TLV 0x14: Synchronization Tree (len 12: master_mac + self_mac)
    {
        frame[pos++] = 0x14;
        put_le16(frame + pos, 12);
        pos += 2;
        std::memcpy(frame + pos, master_mac, 6);
        std::memcpy(frame + pos + 6, self_mac, 6);
        pos += 12;
    }

    // TLV 0x10: ARPA (hostname "c5drop")
    {
        static constexpr char ARPA_HOST[] = "c5drop";
        constexpr size_t hlen = sizeof(ARPA_HOST) - 1;
        frame[pos++] = 0x10;
        put_le16(frame + pos, static_cast<uint16_t>(2 + hlen + 2));
        pos += 2;
        frame[pos++] = 0x03; // flags
        frame[pos++] = static_cast<uint8_t>(hlen);
        std::memcpy(frame + pos, ARPA_HOST, hlen);
        pos += hlen;
        frame[pos++] = 0xC0; // DNS compression ptr to .local
        frame[pos++] = 0x00;
    }

    // TLV 0x15: Version (len 2)
    {
        frame[pos++] = 0x15;
        put_le16(frame + pos, 2);
        pos += 2;
        frame[pos++] = 0x34; // AWDL v3.4
        frame[pos++] = 0x01; // devclass: macOS
    }

    esp_err_t err = esp_wifi_80211_tx(WIFI_IF_STA, frame, static_cast<int>(pos), true);
    if (!tx_ok_logged) {
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "First AWDL PSF 802.11 TX succeeded on ch %u (%u bytes)", ch, static_cast<unsigned>(pos));
            tx_ok_logged = true;
        } else {
            ESP_LOGW(TAG, "AWDL PSF 802.11 TX failed on ch %u: %s", ch, esp_err_to_name(err));
        }
    }
}
