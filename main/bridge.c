#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"

#include "relay.h"

#define USB_BRIDGE_IP "172.31.246.1"
#define USB_HOST_IP "172.31.246.2"
#define USB_NETMASK "255.255.255.252"
#define LISTEN_PORT 6607

static const char *TAG = "solar_bridge";
static esp_netif_t *inverter_wifi;

static esp_err_t usb_transmit(void *handle, void *buffer, size_t length)
{
    (void)handle;
    // esp-netif calls this from the lwIP thread. Bound the wait if USB stalls.
    return tinyusb_net_send_sync(buffer, (uint16_t)length, NULL,
                                 pdMS_TO_TICKS(100));
}

static void usb_free_rx(void *handle, void *buffer)
{
    (void)handle;
    free(buffer);
}

static esp_err_t usb_receive(void *buffer, uint16_t length, void *context)
{
    // TinyUSB owns the original frame. lwIP needs its own copy.
    void *frame = malloc(length);
    if (frame == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(frame, buffer, length);
    return esp_netif_receive(context, frame, length, NULL);
}

static void start_usb(void)
{
    esp_netif_ip_info_t ip = {0};
    ESP_ERROR_CHECK(inet_pton(AF_INET, USB_BRIDGE_IP, &ip.ip) == 1 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(inet_pton(AF_INET, USB_NETMASK, &ip.netmask) == 1 ? ESP_OK : ESP_FAIL);

    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.flags = ESP_NETIF_FLAG_AUTOUP;
    base.ip_info = &ip;
    base.if_key = "USB_NCM";
    base.if_desc = "usb";
    base.route_prio = 1;
    ESP_ERROR_CHECK(esp_read_mac(base.mac, ESP_MAC_WIFI_STA));
    base.mac[0] = (base.mac[0] | 0x02) & 0xfe;
    base.mac[5] ^= 0x01;

    const esp_netif_config_t config = {
        .base = &base,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };
    esp_netif_t *usb = esp_netif_new(&config);
    ESP_ERROR_CHECK(usb != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    const esp_netif_driver_ifconfig_t driver = {
        .handle = usb,
        .transmit = usb_transmit,
        .driver_free_rx_buffer = usb_free_rx,
    };
    ESP_ERROR_CHECK(esp_netif_set_driver_config(usb, &driver));
    esp_netif_action_start(usb, NULL, 0, NULL);

    const tinyusb_config_t tusb = TINYUSB_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb));

    tinyusb_net_config_t ncm = {
        .on_recv_callback = usb_receive,
        .user_context = usb,
    };
    // The USB host and the Feather each need a different Ethernet MAC.
    memcpy(ncm.mac_addr, base.mac, sizeof(ncm.mac_addr));
    ncm.mac_addr[5] ^= 0x02;
    ESP_ERROR_CHECK(tinyusb_net_init(&ncm));
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START ||
                               id == WIFI_EVENT_STA_DISCONNECTED)) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *event = data;
            ESP_LOGW(TAG, "Inverter Wi-Fi disconnected (reason %u)", event->reason);
        }
        esp_err_t status = esp_wifi_connect();
        if (status != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi connect request failed: %s", esp_err_to_name(status));
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        ESP_LOGI(TAG, "Inverter Wi-Fi address: " IPSTR, IP2STR(&event->ip_info.ip));
    }
}

static void start_wifi(void)
{
    inverter_wifi = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(inverter_wifi != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));

    wifi_config_t config = {0};
    size_t ssid_len = strlen(CONFIG_INVERTER_WIFI_SSID);
    size_t pass_len = strlen(CONFIG_INVERTER_WIFI_PASSWORD);
    ESP_ERROR_CHECK(ssid_len > 0 && ssid_len <= sizeof(config.sta.ssid) &&
                    pass_len <= sizeof(config.sta.password) ? ESP_OK : ESP_ERR_INVALID_ARG);
    memcpy(config.sta.ssid, CONFIG_INVERTER_WIFI_SSID, ssid_len);
    memcpy(config.sta.password, CONFIG_INVERTER_WIFI_PASSWORD, pass_len);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static int connect_inverter(const struct sockaddr_in *destination)
{
    esp_netif_ip_info_t wifi_ip;
    if (!esp_netif_is_netif_up(inverter_wifi) ||
        esp_netif_get_ip_info(inverter_wifi, &wifi_ip) != ESP_OK ||
        wifi_ip.ip.addr == 0) {
        return -1;
    }
    const struct sockaddr_in source = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = wifi_ip.ip.addr,
    };
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return -1;
    }

    // Bound reconnect attempts when the hotspot is in range but Modbus is down.
    if (bind(fd, (const struct sockaddr *)&source, sizeof(source)) == 0 &&
        fcntl(fd, F_SETFL, O_NONBLOCK) == 0) {
        int result = connect(fd, (const struct sockaddr *)destination, sizeof(*destination));
        if (result < 0 && errno == EINPROGRESS) {
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(fd, &ready);
            struct timeval timeout = {.tv_sec = 4};
            if (select(fd + 1, NULL, &ready, NULL, &timeout) > 0) {
                int error = 0;
                socklen_t length = sizeof(error);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0) {
                    result = 0;
                }
            }
        }
        if (result == 0 && fcntl(fd, F_SETFL, 0) == 0) {
            return fd;
        }
    }
    close(fd);
    return -1;
}

static bool set_write_timeout(int fd)
{
    const struct timeval timeout = {.tv_sec = 5};
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
}

static void run_proxy(void)
{
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(LISTEN_PORT)};
    struct sockaddr_in destination = {
        .sin_family = AF_INET,
        .sin_port = htons(CONFIG_INVERTER_PORT),
    };
    ESP_ERROR_CHECK(inet_pton(AF_INET, USB_BRIDGE_IP, &local.sin_addr) == 1 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(inet_pton(AF_INET, CONFIG_INVERTER_IP, &destination.sin_addr) == 1 ?
                    ESP_OK : ESP_ERR_INVALID_ARG);

    int server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ESP_ERROR_CHECK(server >= 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(bind(server, (const struct sockaddr *)&local, sizeof(local)) == 0 ?
                    ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(listen(server, 1) == 0 ? ESP_OK : ESP_FAIL);
    ESP_LOGI(TAG, "Listening on %s:%d. Configure Pi as %s/30.",
             USB_BRIDGE_IP, LISTEN_PORT, USB_HOST_IP);

    // A single active upstream connection avoids competing Modbus clients.
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_length = sizeof(peer);
        int client = accept(server, (struct sockaddr *)&peer, &peer_length);
        if (client < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (peer.sin_addr.s_addr == inet_addr(USB_HOST_IP) && set_write_timeout(client)) {
            int inverter = connect_inverter(&destination);
            if (inverter >= 0) {
                if (set_write_timeout(inverter)) {
                    relay_streams(client, inverter);
                }
                close(inverter);
            } else {
                ESP_LOGW(TAG, "Could not connect to inverter at %s:%d",
                         CONFIG_INVERTER_IP, CONFIG_INVERTER_PORT);
            }
        }
        close(client);
    }
}

void app_main(void)
{
    esp_err_t nvs_status = nvs_flash_init();
    if (nvs_status == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_status == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_status = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_status);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    start_usb();
    start_wifi();
    run_proxy();
}
