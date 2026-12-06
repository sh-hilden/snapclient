/*
    Wifi related functionality
    Connect to pre defined wifi

    Must be taken over/merge with wifi provision
*/
#include "wifi_interface.h"

#include <string.h>  // for memcpy

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_types.h"
#include "esp_system.h"  // esp_restart() for the offline watchdog
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "freertos/task.h"  // xTaskCreate/vTaskDelay for the offline watchdog
#include "network_interface.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#if ENABLE_WIFI_PROVISIONING
#include "wifi_provisioning.h"
#include "freertos/task.h"
#endif

/* Configurable delay (ms) before deinitializing improv provisioning after
  startup. Default is 3 minutes. Can be overridden by defining
  IMPROV_DEINIT_DELAY_MS or via a sdkconfig CONFIG_IMPROV_DEINIT_DELAY_MS. */
#ifndef IMPROV_DEINIT_DELAY_MS
#ifdef CONFIG_IMPROV_DEINIT_DELAY_MS
#define IMPROV_DEINIT_DELAY_MS CONFIG_IMPROV_DEINIT_DELAY_MS
#else
#define IMPROV_DEINIT_DELAY_MS 3*60000
#endif
#endif

#if defined(CONFIG_WIFI_AUTH_WEP)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WEP
#elif defined(CONFIG_WIFI_AUTH_WPA_PSK)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WPA_PSK
#elif defined(CONFIG_WIFI_AUTH_WPA2_PSK)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WPA2_PSK
#elif defined(CONFIG_WIFI_AUTH_WPA_WPA2_PSK)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WPA_WPA2_PSK
#elif defined(CONFIG_WIFI_AUTH_ENTERPRISE)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_ENTERPRISE
#elif defined(CONFIG_WIFI_AUTH_WPA2_ENTERPRISE)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WPA2_ENTERPRISE
#elif defined(CONFIG_WIFI_AUTH_WPA3_PSK)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WPA3_PSK
#elif defined(CONFIG_WIFI_AUTH_WPA2_WPA3_PSK)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WPA2_WPA3_PSK
#elif defined(CONFIG_WIFI_AUTH_WAPI_PSK)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WAPI_PSK
#elif defined(CONFIG_WIFI_AUTH_OWE)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_OWE
#elif defined(CONFIG_WIFI_AUTH_WPA3_ENT_192)
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WPA3_ENT_192
#else
  #define WIFI_MIN_AUTHTYPE WIFI_AUTH_WPA_WPA2_PSK
#endif

static const char *TAG = "WIFI_IF";

static char mac_address[18];

static int s_retry_num = 0;

/* multiroom: WLAN-Verlauf im RAM. Verbindungs-Ereignisse beim Start passieren,
   bevor der UDP-Logger läuft – sie wären sonst nie sichtbar. Abruf über den
   Steuer-Port ("wlan", main/link_watchdog.c). */
#define WIFI_HIST_N 8
typedef struct {
  int64_t t_ms;
  bool connected;      // true: verbunden, false: getrennt
  uint8_t bssid[6];
  uint8_t channel;
  int8_t rssi;
  uint8_t reason;      // Trennungsgrund (wifi_err_reason_t, gekürzt)
} wifi_hist_t;
static wifi_hist_t s_hist[WIFI_HIST_N];
static int s_hist_next = 0;
static int s_hist_count = 0;
static uint32_t s_disconnects = 0;

static void hist_add(bool connected, const uint8_t *bssid, uint8_t channel,
                     int rssi, int reason) {
  wifi_hist_t *h = &s_hist[s_hist_next];
  h->t_ms = esp_timer_get_time() / 1000;
  h->connected = connected;
  if (bssid) memcpy(h->bssid, bssid, 6); else memset(h->bssid, 0, 6);
  h->channel = channel;
  h->rssi = (int8_t)rssi;
  h->reason = (uint8_t)(reason > 255 ? 255 : reason);
  s_hist_next = (s_hist_next + 1) % WIFI_HIST_N;
  if (s_hist_count < WIFI_HIST_N) s_hist_count++;
}

int wifi_history_text(char *buf, size_t len) {
  int pos = snprintf(buf, len, "trennungen=%lu\n", (unsigned long)s_disconnects);
  for (int i = 0; i < s_hist_count && pos < (int)len; i++) {
    int idx = (s_hist_next - s_hist_count + i + WIFI_HIST_N) % WIFI_HIST_N;
    wifi_hist_t *h = &s_hist[idx];
    if (h->connected) {
      pos += snprintf(buf + pos, len - pos,
                      "%lld.%03llds verbunden %02x:%02x:%02x:%02x:%02x:%02x "
                      "ch%u rssi%d\n",
                      h->t_ms / 1000, h->t_ms % 1000, h->bssid[0], h->bssid[1],
                      h->bssid[2], h->bssid[3], h->bssid[4], h->bssid[5],
                      h->channel, h->rssi);
    } else {
      pos += snprintf(buf + pos, len - pos,
                      "%lld.%03llds getrennt %02x:%02x:%02x:%02x:%02x:%02x "
                      "grund%u rssi%d\n",
                      h->t_ms / 1000, h->t_ms % 1000, h->bssid[0], h->bssid[1],
                      h->bssid[2], h->bssid[3], h->bssid[4], h->bssid[5],
                      h->reason, h->rssi);
    }
  }
  return pos;
}

static esp_netif_t *esp_wifi_netif = NULL;

static esp_netif_ip_info_t ip_info = {{0}, {0}, {0}};
static bool connected = false;
static SemaphoreHandle_t connIpSemaphoreHandle = NULL;

/* The event group allows multiple bits for each event,
   but we only care about one event - are we connected
   to the AP with an IP? */

// Event handler for catching system events
static void event_handler(void *arg, esp_event_base_t event_base, int event_id,
                          void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_CONNECTED) {
    // multiroom: sichtbar machen, an welchem AP das Board hängt (die "wifi"-
    // Logs stehen auf WARN, UniFi/HA haben für die Boards keinen Tracker)
    wifi_event_sta_connected_t *ev = (wifi_event_sta_connected_t *)event_data;
    wifi_ap_record_t ap;
    int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
    hist_add(true, ev->bssid, ev->channel, rssi, 0);
    ESP_LOGI(TAG,
             "WLAN verbunden: AP %02x:%02x:%02x:%02x:%02x:%02x, Kanal %d, "
             "RSSI %d dBm",
             ev->bssid[0], ev->bssid[1], ev->bssid[2], ev->bssid[3],
             ev->bssid[4], ev->bssid[5], ev->channel, rssi);
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    wifi_event_sta_disconnected_t *ev =
        (wifi_event_sta_disconnected_t *)event_data;
    s_disconnects++;
    hist_add(false, ev->bssid, 0, ev->rssi, ev->reason);
    ESP_LOGW(TAG, "WLAN getrennt: Grund %d, RSSI %d dBm", ev->reason, ev->rssi);
    if ((s_retry_num < WIFI_MAXIMUM_RETRY) || (WIFI_MAXIMUM_RETRY == 0)) {
      xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);
      connected = false;
      xSemaphoreGive(connIpSemaphoreHandle);

      esp_wifi_connect();
      s_retry_num++;
      ESP_LOGV(TAG, "retry to connect to the AP");
    }

    ESP_LOGV(TAG, "connect to the AP fail");
  }
}

#if ENABLE_WIFI_PROVISIONING
/*
 * Short-lived task to deinitialize Improv provisioning after a delay.
 * Defined at file scope because C does not support nested functions.
 */
static void improv_deinit_task(void *pv) {
  (void)pv;
  vTaskDelay(pdMS_TO_TICKS(IMPROV_DEINIT_DELAY_MS));
  ESP_LOGI(TAG, "Deinitiating improv provisioning (after %u ms)",
           (unsigned)IMPROV_DEINIT_DELAY_MS);
  improv_deinit();
  vTaskDelete(NULL);
}
#endif

/** Event handler for IP_EVENT_ETH_GOT_IP */
static void got_ip_event_handler(void *arg, esp_event_base_t event_base,
                                 int32_t event_id, void *event_data) {
  ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
  if (!network_is_our_netif(NETWORK_INTERFACE_DESC_STA, event->esp_netif)) {
    return;
  }

  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  memcpy((void *)&ip_info, (const void *)&event->ip_info,
         sizeof(esp_netif_ip_info_t));
  connected = true;

  xSemaphoreGive(connIpSemaphoreHandle);

  ESP_LOGI(TAG, "Wifi Got IP Address");
  ESP_LOGI(TAG, "~~~~~~~~~~~");
  ESP_LOGI(TAG, "WIFIIP:" IPSTR, IP2STR(&ip_info.ip));
  ESP_LOGI(TAG, "WIFIMASK:" IPSTR, IP2STR(&ip_info.netmask));
  ESP_LOGI(TAG, "WIFIGW:" IPSTR, IP2STR(&ip_info.gw));
  ESP_LOGI(TAG, "~~~~~~~~~~~");

  s_retry_num = 0;
}

static void lost_ip_event_handler(void *arg, esp_event_base_t event_base,
                                  int32_t event_id, void *event_data) {
  ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
  if (!network_is_our_netif(NETWORK_INTERFACE_DESC_STA, event->esp_netif)) {
    return;
  }

  // const esp_netif_ip_info_t *ip_info = &event->ip_info;

  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  memcpy((void *)&ip_info, (const void *)&event->ip_info,
         sizeof(esp_netif_ip_info_t));
  connected = false;

  xSemaphoreGive(connIpSemaphoreHandle);

  ESP_LOGI(TAG, "Wifi Lost IP Address");
}

/**
 */
bool wifi_get_ip(esp_netif_ip_info_t *ip) {
  xSemaphoreTake(connIpSemaphoreHandle, portMAX_DELAY);

  if (ip) {
    memcpy((void *)ip, (const void *)&ip_info, sizeof(esp_netif_ip_info_t));
  }
  bool _connected = connected;

  xSemaphoreGive(connIpSemaphoreHandle);

  return _connected;
}

/*
 * Offline watchdog: last-resort recovery if the station never regains an IP.
 * With WIFI_MAXIMUM_RETRY=0 the event handler already retries forever, but if
 * the WiFi stack ever wedges the board would sit offline until manually power-
 * cycled. This reboots after a long, continuous offline period. It is armed
 * only after an initial grace period and requires a SUSTAINED offline state, so
 * it never fights a normal (re)connect and cannot cause a reboot loop while the
 * link is working. A reboot while the AP is genuinely down can only help.
 */
#define WIFI_OFFLINE_GRACE_MS 45000
#define WIFI_OFFLINE_CHECK_MS 5000
#define WIFI_OFFLINE_REBOOT_S 120

static void wifi_offline_watchdog_task(void *pv) {
  (void)pv;
  vTaskDelay(pdMS_TO_TICKS(WIFI_OFFLINE_GRACE_MS));
  int offline_s = 0;
  for (;;) {
    if (wifi_get_ip(NULL)) {
      offline_s = 0;
    } else {
      offline_s += WIFI_OFFLINE_CHECK_MS / 1000;
      ESP_LOGW(TAG, "WiFi offline watchdog: no IP for %ds", offline_s);
      if (offline_s >= WIFI_OFFLINE_REBOOT_S) {
        ESP_LOGE(TAG, "WiFi offline >= %ds -> reboot to recover",
                 WIFI_OFFLINE_REBOOT_S);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
      }
    }
    vTaskDelay(pdMS_TO_TICKS(WIFI_OFFLINE_CHECK_MS));
  }
}

/**
 * multiroom: WLAN trennen; der Event-Handler verbindet sofort neu. Weil
 * scan_method = WIFI_ALL_CHANNEL_SCAN gesetzt ist, wird dabei der AP mit dem
 * stärksten Signal gewählt (nicht der erste gefundene).
 */
void wifi_reassociate(void) {
  ESP_LOGW(TAG, "WLAN wird neu verbunden (voller Scan)");
  esp_wifi_disconnect();
}

/**
 */
void wifi_start(void) {
  if (!connIpSemaphoreHandle) {
    connIpSemaphoreHandle = xSemaphoreCreateMutex();
  }

  static bool offline_wd_started = false;
  if (!offline_wd_started) {
    offline_wd_started = true;
    xTaskCreate(wifi_offline_watchdog_task, "wifi_offline_wd", 4096, NULL,
                tskIDLE_PRIORITY + 1, NULL);
  }

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  esp_netif_inherent_config_t esp_netif_config =
      ESP_NETIF_INHERENT_DEFAULT_WIFI_STA();
  // Warning: the interface desc is used in tests to capture actual connection
  // details (IP, gw, mask)
  esp_netif_config.if_desc = NETWORK_INTERFACE_DESC_STA;
  esp_netif_config.route_prio = 128;
  esp_wifi_netif = esp_netif_create_wifi(WIFI_IF_STA, &esp_netif_config);
  esp_wifi_set_default_wifi_sta_handlers();

  // esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  esp_wifi_set_ps(WIFI_PS_NONE);  // multiroom: WLAN-Power-Save AUS gegen Audio-Aussetzer

#if ENABLE_WIFI_PROVISIONING
  /* Start Wi-Fi station */
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

  ESP_ERROR_CHECK(esp_wifi_set_protocol(
      WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N));

  ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT40));

  wifi_config_t wifi_config;
  ESP_ERROR_CHECK(esp_wifi_get_config(WIFI_IF_STA, &wifi_config));
  // multiroom: sort_method wirkt NUR mit vollem Kanal-Scan. Ohne ihn nimmt
  // die Station den ersten AP mit passender SSID, nicht den stärksten.
  wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

  ESP_ERROR_CHECK(esp_event_handler_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, (esp_event_handler_t)&event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                             &got_ip_event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                             &lost_ip_event_handler, NULL));

  ESP_ERROR_CHECK(esp_wifi_start());

  ESP_LOGI(TAG, "Starting provisioning");

  improv_init();
#if ENABLE_WIFI_PROVISIONING
  /* Start a short-lived task that will deinit improv after a configurable
     delay from startup. This ensures we deinit even if we never connect. */
  static bool improv_deinit_task_created = false;
  if (!improv_deinit_task_created) {
    BaseType_t r = xTaskCreate(improv_deinit_task, "improv_deinit", 4096,
                               NULL, tskIDLE_PRIORITY + 1, NULL);
    if (r != pdPASS) {
      ESP_LOGW(TAG, "failed to create improv_deinit task");
    } else {
      improv_deinit_task_created = true;
    }
  }
#endif
#else
  wifi_config_t wifi_config = {
      .sta =
          {
              .ssid = WIFI_SSID,
              .password = WIFI_PASSWORD,
              // multiroom: sort_method wirkt NUR mit vollem Kanal-Scan. Ohne
              // ihn nimmt die Station den ersten AP mit passender SSID.
              .scan_method = WIFI_ALL_CHANNEL_SCAN,
              .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
              .threshold.authmode = WIFI_MIN_AUTHTYPE,
              .pmf_cfg = {.capable = true, .required = false},
          },
  };

  /* Start Wi-Fi station */
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

  // multiroom: Ohne eingebaute Zugangsdaten (sdkconfig leer, z. B. Build ohne
  // das lokale WLAN-Passwort) die im NVS gespeicherten des Boards nehmen. Die
  // legt esp_wifi_set_config() bei jedem Start dort ab (WIFI_STORAGE_FLASH).
  if (strlen(WIFI_SSID) == 0) {
    wifi_config_t stored = {0};
    if (esp_wifi_get_config(WIFI_IF_STA, &stored) == ESP_OK &&
        stored.sta.ssid[0] != 0) {
      memcpy(wifi_config.sta.ssid, stored.sta.ssid, sizeof(stored.sta.ssid));
      memcpy(wifi_config.sta.password, stored.sta.password,
             sizeof(stored.sta.password));
      ESP_LOGW(TAG, "keine WLAN-Daten im Build: nutze gespeicherte (SSID %s)",
               (const char *)wifi_config.sta.ssid);
    } else {
      ESP_LOGE(TAG, "keine WLAN-Daten im Build und keine gespeicherten!");
    }
  }
  ESP_ERROR_CHECK(esp_wifi_set_config(ESP_IF_WIFI_STA, &wifi_config));

  ESP_ERROR_CHECK(esp_event_handler_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, (esp_event_handler_t)&event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                             &got_ip_event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                             &lost_ip_event_handler, NULL));

  ESP_ERROR_CHECK(esp_wifi_start());

  ESP_LOGI(TAG, "wifi_init_sta finished. Trying to connect to %s",
           wifi_config.sta.ssid);
#endif
}
