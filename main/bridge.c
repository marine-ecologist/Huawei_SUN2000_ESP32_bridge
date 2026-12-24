#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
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
#define STATUS_PORT 80

#define WIFI_RETRY_MIN_S 1
#define WIFI_RETRY_MAX_S 30
#define WIFI_DHCP_TIMEOUT_S 30

static const char *TAG = "solar_bridge";
static esp_netif_t *inverter_wifi;
static esp_timer_handle_t wifi_timer;

// Written by the Wi-Fi, timer and proxy tasks. Read by the status page.
static atomic_bool wifi_associated;
static atomic_bool wifi_has_ip;
static atomic_uint wifi_retry_s = WIFI_RETRY_MIN_S;
static atomic_uint wifi_disconnects;
static atomic_uint wifi_last_reason;
static atomic_bool session_active;
static atomic_uint session_count;
static atomic_uint connect_failures;
static atomic_uint last_reply_s;
static atomic_int last_end = -1;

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

static void arm_wifi_timer(unsigned seconds)
{
    esp_timer_stop(wifi_timer); // Harmless if it is not running.
    esp_err_t status = esp_timer_start_once(wifi_timer, (uint64_t)seconds * 1000000);
    if (status != ESP_OK) {
        ESP_LOGE(TAG, "Could not schedule Wi-Fi retry: %s", esp_err_to_name(status));
    }
}

static void schedule_wifi_retry(void)
{
    unsigned delay = atomic_load(&wifi_retry_s);
    arm_wifi_timer(delay);
    atomic_store(&wifi_retry_s, delay * 2 > WIFI_RETRY_MAX_S ? WIFI_RETRY_MAX_S : delay * 2);
}

static void wifi_timer_expired(void *arg)
{
    (void)arg;
    if (atomic_load(&wifi_has_ip)) {
        return;
    }
    if (atomic_load(&wifi_associated)) {
        // Joined the hotspot but got no address. Start again from scratch.
        ESP_LOGW(TAG, "No address from inverter Wi-Fi, reconnecting");
        if (esp_wifi_disconnect() == ESP_OK) {
            arm_wifi_timer(WIFI_DHCP_TIMEOUT_S); // In case no event follows.
            return;
        }
    }
    esp_err_t status = esp_wifi_connect();
    if (status != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi connect request failed: %s", esp_err_to_name(status));
        schedule_wifi_retry();
    }
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        arm_wifi_timer(0);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        atomic_store(&wifi_associated, true);
        arm_wifi_timer(WIFI_DHCP_TIMEOUT_S);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        atomic_store(&wifi_associated, false);
        atomic_store(&wifi_has_ip, false);
        atomic_store(&wifi_last_reason, event->reason);
        atomic_fetch_add(&wifi_disconnects, 1);
        ESP_LOGW(TAG, "Inverter Wi-Fi disconnected (reason %u)", event->reason);
        schedule_wifi_retry();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        atomic_store(&wifi_has_ip, true);
        atomic_store(&wifi_retry_s, WIFI_RETRY_MIN_S);
        esp_timer_stop(wifi_timer);
        ESP_LOGI(TAG, "Inverter Wi-Fi address: " IPSTR, IP2STR(&event->ip_info.ip));
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        atomic_store(&wifi_has_ip, false);
        if (atomic_load(&wifi_associated)) {
            arm_wifi_timer(WIFI_DHCP_TIMEOUT_S);
        }
    }
}

static void start_wifi(void)
{
    inverter_wifi = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(inverter_wifi != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    const esp_timer_create_args_t timer = {
        .callback = wifi_timer_expired,
        .name = "wifi_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer, &wifi_timer));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, wifi_event, NULL));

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
    // The Pi powers the board, so trade modem sleep for a steadier link.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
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

static void send_status(int client)
{
    char body[512];
    char header[128];
    wifi_ap_record_t ap;
    int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
    unsigned now = relay_uptime_s();
    unsigned reply = atomic_load(&last_reply_s);
    int end = atomic_load(&last_end);

    int length = snprintf(body, sizeof(body),
        "{\"uptime_s\":%u,\"reset_reason\":%d,\"free_heap\":%u,"
        "\"wifi_connected\":%s,\"wifi_rssi\":%d,\"wifi_disconnects\":%u,"
        "\"wifi_last_reason\":%u,\"session_active\":%s,\"sessions\":%u,"
        "\"last_session_end\":\"%s\",\"inverter_connect_failures\":%u,"
        "\"last_reply_age_s\":%d}\n",
        now, (int)esp_reset_reason(), (unsigned)esp_get_free_heap_size(),
        atomic_load(&wifi_has_ip) ? "true" : "false", rssi,
        atomic_load(&wifi_disconnects), atomic_load(&wifi_last_reason),
        atomic_load(&session_active) ? "true" : "false", atomic_load(&session_count),
        end < 0 ? "none" : relay_end_name((relay_end_t)end),
        atomic_load(&connect_failures), reply == 0 ? -1 : (int)(now - reply));
    if (length < 0 || length >= (int)sizeof(body)) {
        return;
    }
    int header_length = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n", length);
    if (send(client, header, header_length, 0) == header_length) {
        send(client, body, length, 0);
    }
}

// Read-only status for Home Assistant: http://172.31.246.1/
// Bound to the USB address, so it is not offered on the inverter's Wi-Fi.
static void status_task(void *arg)
{
    (void)arg;
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(STATUS_PORT)};
    local.sin_addr.s_addr = inet_addr(USB_BRIDGE_IP);
    int server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server < 0 || bind(server, (const struct sockaddr *)&local, sizeof(local)) != 0 ||
        listen(server, 2) != 0) {
        ESP_LOGE(TAG, "Status page unavailable");
        if (server >= 0) {
            close(server);
        }
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        int client = accept(server, NULL, NULL);
        if (client < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        const struct timeval timeout = {.tv_sec = 2};
        char request[512];
        if (setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
            recv(client, request, sizeof(request), 0) > 0) {
            send_status(client);
            shutdown(client, SHUT_WR);
            while (recv(client, request, sizeof(request), 0) > 0) {
            }
        }
        close(client);
    }
}

// Home Assistant may have given up on connections that queued behind the last
// session. Skip to the newest one.
static int accept_newest(int server, struct sockaddr_in *peer)
{
    socklen_t length = sizeof(*peer);
    int client = accept(server, (struct sockaddr *)peer, &length);
    while (client >= 0) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(server, &ready);
        struct timeval now = {0};
        if (select(server + 1, &ready, NULL, NULL, &now) <= 0) {
            break;
        }
        struct sockaddr_in next_peer;
        length = sizeof(next_peer);
        int next = accept(server, (struct sockaddr *)&next_peer, &length);
        if (next < 0) {
            break;
        }
        close(client);
        client = next;
        *peer = next_peer;
    }
    return client;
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
        int client = accept_newest(server, &peer);
        if (client < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (peer.sin_addr.s_addr == inet_addr(USB_HOST_IP) && set_write_timeout(client)) {
            int inverter = connect_inverter(&destination);
            if (inverter >= 0) {
                if (set_write_timeout(inverter)) {
                    atomic_fetch_add(&session_count, 1);
                    atomic_store(&session_active, true);
                    relay_end_t end = relay_streams(client, inverter, &last_reply_s);
                    atomic_store(&session_active, false);
                    atomic_store(&last_end, (int)end);
                    ESP_LOGI(TAG, "Session ended: %s", relay_end_name(end));
                }
                close(inverter);
                // Let the inverter release its only Modbus slot.
                vTaskDelay(pdMS_TO_TICKS(500));
            } else {
                atomic_fetch_add(&connect_failures, 1);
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
    if (xTaskCreate(status_task, "status", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not start status page");
    }
    run_proxy();
}
