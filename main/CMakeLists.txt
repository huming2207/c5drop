set(C5DROP_MAIN_SRCS
    "main.cpp"
    "storage/psram_store.cpp"
    "comm/serial_bridge.cpp"
    "airdrop/ble_beacon.cpp"
    "airdrop/awdl_link.cpp"
    "airdrop/mdns_airdrop.cpp"
    "airdrop/bplist.cpp"
    "airdrop/cpio_gzip.cpp"
    "airdrop/airdrop_server.cpp"
)

idf_component_register(
    SRCS
        ${C5DROP_MAIN_SRCS}

    INCLUDE_DIRS
        "."
        "storage"
        "comm"
        "airdrop"

    PRIV_REQUIRES
        "bt"
        "esp_wifi"
        "esp_netif"
        "esp_event"
        "esp_timer"
        "esp_psram"
        "esp-tls"
        "esp_rom"
        "nvs_flash"
        "mbedtls"
        "lwip"
        "driver"

    EMBED_TXTFILES
        "certs/server_cert.pem"
        "certs/server_key.pem"
)
