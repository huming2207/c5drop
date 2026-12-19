#pragma once

#include <atomic>
#include <cstdint>
#include <esp_err.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

class awdl_link
{
public:
    static constexpr uint8_t DEFAULT_CHANNEL = 149; // 5 GHz AWDL social channel (CN/US/TW/HK/SG/AU; auto-scans 149, 44, 6)
    static constexpr uint8_t BSSID[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};

    static awdl_link *instance();

    esp_err_t init(uint8_t initial_channel = DEFAULT_CHANNEL);

    esp_netif_t *get_netif() const { return netif; }
    const uint8_t *get_mac() const { return self_mac; }
    uint8_t get_channel() const { return channel.load(); }
    bool is_locked() const { return peer_locked.load(); }
    bool get_ip6_linklocal(esp_ip6_addr_t *out) const;
    uint32_t get_rx_frames() const { return rx_data_count.load(); }
    uint32_t get_tx_frames() const { return tx_data_count.load(); }
    uint32_t get_peer_actions() const { return rx_action_count.load(); }

private:
    struct rx_pkt
    {
        uint8_t data[1518]; // Must be at offset 0 so esp_netif's driver_free_rx_buffer(buffer) frees pkt
        uint16_t len;
    };

    esp_netif_t *netif = nullptr;
    QueueHandle_t rx_queue = nullptr;
    TaskHandle_t worker_task = nullptr;
    uint8_t self_mac[6] = {};
    uint8_t master_mac[6] = {};
    uint8_t sync_mac[6] = {};
    uint32_t master_metric = 60;
    uint32_t master_counter = 0;
    uint8_t master_distance = 0;
    std::atomic<uint8_t> channel{DEFAULT_CHANNEL};
    std::atomic<bool> peer_locked{false};
    std::atomic<bool> reply_psf_pending{false};
    std::atomic<int64_t> last_peer_us{0};
    int64_t last_master_us = 0;
    int64_t peer_rx_local_us = 0;
    uint32_t peer_phy_tx = 0;
    uint32_t peer_target_tx = 0;
    uint16_t peer_tx_down_counter = 16;
    uint8_t peer_sync_tlv[80] = {};
    uint16_t peer_sync_tlv_len = 0;
    uint8_t peer_elec2_tlv[48] = {};
    uint16_t peer_elec2_tlv_len = 0;
    uint8_t seen_peers[4][6] = {};
    size_t seen_peer_cnt = 0;
    uint32_t drop_log_cnt = 0;
    uint32_t uc_rx_log_cnt = 0;
    uint32_t uc_tx_log_cnt = 0;
    bool peer_tlvs_logged = false;
    uint16_t data_seq = 0;
    uint16_t aw_seq = 0;
    bool tx_ok_logged = false;
    bool tx_cb_logged = false;

    std::atomic<uint32_t> rx_data_count{0};
    std::atomic<uint32_t> tx_data_count{0};
    std::atomic<uint32_t> rx_action_count{0};

    esp_err_t init_wifi();
    esp_err_t init_netif();
    esp_err_t set_channel_now(uint8_t ch);

    static void wifi_promiscuous_cb(void *buf, wifi_promiscuous_pkt_type_t type);
    static void wifi_80211_tx_done_cb(const esp_80211_tx_info_t *tx_info);
    void handle_promiscuous(const uint8_t *frame, size_t len, int rssi, wifi_promiscuous_pkt_type_t type);
    void handle_action_frame(const uint8_t *frame, size_t len, int rssi);
    void handle_data_frame(const uint8_t *frame, size_t len);

    static void worker_entry(void *arg);
    void worker_loop();
    void send_psf_action();

    static esp_err_t netif_transmit(void *h, void *buffer, size_t len);
    static void netif_free_rx(void *h, void *buffer);

    static constexpr char TAG[] = "awdl_link";
};
