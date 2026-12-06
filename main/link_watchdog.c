/*
 * Verbindungs-Wächter, Steuer-Port und Firmware-Bestätigung (multiroom).
 *
 * 1) Server-Wächter: Ein gesunder Client bekommt mindestens ~1x/s eine Nachricht
 *    vom Snapserver (Antwort auf den Zeitabgleich). Schweigt der Server, obwohl
 *    das WLAN eine IP hat, ist die Verbindung tot -> in Stufen erholen:
 *      SILENCE_RECONNECT_S  Server-Verbindung neu aufbauen
 *      SILENCE_REASSOC_S    WLAN neu verbinden (voller Scan -> stärkster AP)
 *      SILENCE_REBOOT_S     Neustart
 *    Die Stufen werden nur bei anhaltender Stille erreicht; jede empfangene
 *    Nachricht setzt alles zurück. Ein Neustart ist so nur möglich, wenn der
 *    Server minutenlang nicht erreichbar ist. Damit ein länger ausgefallener
 *    Server (Wartung) keine Neustart-Serie auslöst, verdoppelt sich die
 *    Neustart-Frist mit jedem solchen Neustart (Zähler im RTC-Speicher, bis
 *    max. 16x); sobald der Server antwortet, wird er zurückgesetzt.
 *
 * 2) Schwache Verbindung: Signal lange unter WEAK_RSSI_DBM oder viele harte
 *    Resyncs (Audio kommt zu spät) -> WLAN neu verbinden, um evtl. einen
 *    besseren AP zu finden. Höchstens alle WEAK_REASSOC_BACKOFF_S, NIE Neustart
 *    (Lehre vom 24.08.: Neustarts nur bei eindeutigem Befund).
 *
 * 3) Firmware-Bestätigung: Nach einem OTA ist die neue Firmware "pending
 *    verify". Bisher wurde sie sofort beim Start bestätigt (ota_server.c) – der
 *    Rückfall-Schutz griff dadurch nie. Jetzt erst, wenn der Server antwortet.
 *    Klappt das nicht binnen VALIDATE_DEADLINE_S: Neustart -> der Bootloader
 *    startet automatisch die vorige Firmware.
 *
 * 4) Steuer-Port UDP CONTROL_PORT: "info", "wlan" (Verlauf), "reboot", "reassoc".
 */
#include "link_watchdog.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "ota_server.h"  // g_ota_in_progress
#include "wifi_interface.h"

static const char *TAG = "LINK_WD";

#define WD_GRACE_S 60               // nach dem Start erst einmal Ruhe
#define WD_TICK_MS 2000
#define SILENCE_RECONNECT_S 20
#define SILENCE_REASSOC_S 75
#define SILENCE_REBOOT_S 180

#define WEAK_RSSI_DBM (-80)
#define WEAK_RSSI_HOLD_S 120        // so lange dauerhaft schwach
#define WEAK_RESYNC_WINDOW_S 60
#define WEAK_RESYNC_LIMIT 10        // harte Resyncs pro Fenster
#define WEAK_REASSOC_BACKOFF_S 900  // höchstens alle 15 min

#define SILENCE_REBOOT_MAX_SHIFT 4  // 180 s * 2^4 = 48 min
#define RTC_MAGIC 0x4C574431u        // "LWD1"

#define VALIDATE_DEADLINE_S 300

// Startprüfung: Nach einem abrupten Neustart weist der gewohnte AP eine neue
// Anmeldung derselben MAC oft kurz ab (PMF/802.11w: er prüft erst die alte
// Verbindung) -> das Board landet beim nächstbesten, schwachen AP. Ist das
// Signal kurz nach dem Start schwach, einmal neu verbinden.
#define BOOT_CHECK_AFTER_S 30
#define BOOT_CHECK_UNTIL_S 120
#define CONTROL_PORT 9997

extern volatile uint32_t g_hard_resync_count;  // player.c
const char *panic_record_text(void);           // panic_record.c

static volatile int64_t s_last_rx_us = 0;
static volatile int64_t s_session_start_us = 0;
static volatile bool s_reconnect_req = false;
static volatile int s_level = 0;       // 0 ok, 1 reconnect, 2 reassoc
static volatile bool s_pending_verify = false;
static volatile uint32_t s_reassoc_count = 0;

// überlebt einen Software-Neustart (nicht aber Stromausfall)
RTC_NOINIT_ATTR static uint32_t s_rtc_magic;
RTC_NOINIT_ATTR static uint32_t s_rtc_silence_reboots;

static const char *reset_reason_str(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "Strom an";
    case ESP_RST_EXT: return "externer Reset";
    case ESP_RST_SW: return "Software (esp_restart)";
    case ESP_RST_PANIC: return "ABSTURZ (Panic)";
    case ESP_RST_INT_WDT: return "Interrupt-Watchdog";
    case ESP_RST_TASK_WDT: return "Task-Watchdog";
    case ESP_RST_WDT: return "anderer Watchdog";
    case ESP_RST_DEEPSLEEP: return "Deep Sleep";
    case ESP_RST_BROWNOUT: return "BROWNOUT (Spannung eingebrochen)";
    case ESP_RST_SDIO: return "SDIO";
    default: return "unbekannt";
  }
}

static uint32_t silence_reboot_limit_s(void) {
  uint32_t shift = s_rtc_silence_reboots < SILENCE_REBOOT_MAX_SHIFT
                       ? s_rtc_silence_reboots
                       : SILENCE_REBOOT_MAX_SHIFT;
  return (uint32_t)SILENCE_REBOOT_S << shift;
}

static int64_t now_us(void) { return esp_timer_get_time(); }

// Vor jedem eigenen Neustart sauber vom AP abmelden (Deauth). Sonst hält der
// AP die alte Verbindung fest und weist die Neuanmeldung zunächst ab.
static void clean_restart(void) {
  esp_wifi_disconnect();
  vTaskDelay(pdMS_TO_TICKS(300));
  esp_restart();
}

void link_wd_note_rx(void) {
  s_last_rx_us = now_us();
  if (s_rtc_silence_reboots) s_rtc_silence_reboots = 0;  // Server lebt
  if (s_pending_verify) {
    // erste Server-Nachricht nach einem Update: Firmware funktioniert
    s_pending_verify = false;
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGW(TAG, "Firmware bestätigt (Server antwortet): %s",
             esp_err_to_name(err));
  }
}

void link_wd_session_start(void) {
  s_session_start_us = now_us();
  s_reconnect_req = false;  // alte Bitte gilt nicht für die neue Sitzung
}

bool link_wd_reconnect_requested(void) {
  if (s_reconnect_req) {
    s_reconnect_req = false;
    return true;
  }
  return false;
}

static void reassociate(const char *why) {
  s_reassoc_count++;
  ESP_LOGW(TAG, "WLAN neu verbinden (%s)", why);
  wifi_reassociate();
}

static int current_rssi(uint8_t bssid[6], uint8_t *channel) {
  wifi_ap_record_t ap;
  if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
  if (bssid) memcpy(bssid, ap.bssid, 6);
  if (channel) *channel = ap.primary;
  return ap.rssi;
}

static void watchdog_task(void *pv) {
  (void)pv;

  // --- Startprüfung (einmal pro Start) ---
  vTaskDelay(pdMS_TO_TICKS(BOOT_CHECK_AFTER_S * 1000));
  while (now_us() < (int64_t)BOOT_CHECK_UNTIL_S * 1000000) {
    if (g_ota_in_progress) break;
    if (wifi_get_ip(NULL)) {
      int rssi = current_rssi(NULL, NULL);
      if (rssi != 0 && rssi < WEAK_RSSI_DBM) {
        char why[56];
        snprintf(why, sizeof(why), "Startprüfung: RSSI %d nach dem Start", rssi);
        reassociate(why);
      }
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
  int64_t rest = (int64_t)WD_GRACE_S * 1000000 - now_us();
  if (rest > 0) vTaskDelay(pdMS_TO_TICKS(rest / 1000));
  ESP_LOGI(TAG, "aktiv: Stille %d/%d/%lu s, schwach < %d dBm",
           SILENCE_RECONNECT_S, SILENCE_REASSOC_S,
           (unsigned long)silence_reboot_limit_s(), WEAK_RSSI_DBM);

  int64_t weak_since = 0;
  int64_t last_weak_reassoc = -((int64_t)WEAK_REASSOC_BACKOFF_S * 1000000);
  int64_t window_start = now_us();
  uint32_t window_resyncs = g_hard_resync_count;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(WD_TICK_MS));
    int64_t t = now_us();

    // Während eines Updates ist die Snapcast-Verbindung absichtlich beendet
    // (ota_server.c) – nicht eingreifen, sonst reißt das Update ab.
    if (g_ota_in_progress) {
      s_level = 0;
      weak_since = 0;
      continue;
    }

    // --- Firmware-Bestätigung: Frist für eine frisch geladene Firmware ---
    if (s_pending_verify && t > (int64_t)VALIDATE_DEADLINE_S * 1000000) {
      ESP_LOGE(TAG, "Neue Firmware nach %d s nicht bestätigt -> Neustart "
                    "(Bootloader nimmt die vorige Firmware)",
               VALIDATE_DEADLINE_S);
      clean_restart();
    }

    if (!wifi_get_ip(NULL)) {
      // ohne IP kümmert sich der Offline-Wächter in wifi_interface.c. Die
      // Stufe bleibt erhalten: beim Neuverbinden fehlt die IP kurz, sonst
      // finge jede Runde wieder bei Stufe 0 an (Neuverbinden alle 4 s).
      weak_since = 0;
      continue;
    }

    // --- 1) Server-Wächter ---
    int64_t ref = s_last_rx_us > s_session_start_us ? s_last_rx_us
                                                     : s_session_start_us;
    if (ref == 0) ref = (int64_t)WD_GRACE_S * 1000000;
    int silence_s = (int)((t - ref) / 1000000);

    if (silence_s < SILENCE_RECONNECT_S) {
      if (s_level > 0) {
        ESP_LOGW(TAG, "Server antwortet wieder (Stufe %d aufgehoben)", s_level);
      }
      s_level = 0;
    } else if (silence_s >= (int)silence_reboot_limit_s()) {
      s_rtc_silence_reboots++;
      ESP_LOGE(TAG, "Server seit %d s stumm trotz WLAN -> Neustart (%lu. in Folge)",
               silence_s, (unsigned long)s_rtc_silence_reboots);
      clean_restart();
    } else if (silence_s >= SILENCE_REASSOC_S && s_level < 2) {
      s_level = 2;
      char why[48];
      snprintf(why, sizeof(why), "Server seit %d s stumm", silence_s);
      reassociate(why);
      s_reconnect_req = true;
    } else if (s_level < 1) {
      s_level = 1;
      ESP_LOGW(TAG, "Server seit %d s stumm -> Verbindung neu aufbauen",
               silence_s);
      s_reconnect_req = true;
    }

    // --- 2) Schwache Verbindung ---
    int rssi = current_rssi(NULL, NULL);
    if (rssi != 0 && rssi < WEAK_RSSI_DBM) {
      if (weak_since == 0) weak_since = t;
    } else {
      weak_since = 0;
    }
    bool weak_rssi = weak_since && (t - weak_since) >=
                                       (int64_t)WEAK_RSSI_HOLD_S * 1000000;

    bool many_resyncs = false;
    if (t - window_start >= (int64_t)WEAK_RESYNC_WINDOW_S * 1000000) {
      uint32_t n = g_hard_resync_count - window_resyncs;
      many_resyncs = n >= WEAK_RESYNC_LIMIT;
      if (many_resyncs) {
        ESP_LOGW(TAG, "%lu harte Resyncs in %d s (RSSI %d)", (unsigned long)n,
                 WEAK_RESYNC_WINDOW_S, rssi);
      }
      window_start = t;
      window_resyncs = g_hard_resync_count;
    }

    if ((weak_rssi || many_resyncs) && s_level == 0 &&
        (t - last_weak_reassoc) >= (int64_t)WEAK_REASSOC_BACKOFF_S * 1000000) {
      last_weak_reassoc = t;
      weak_since = 0;
      char why[64];
      snprintf(why, sizeof(why), "schwache Verbindung: RSSI %d%s", rssi,
               many_resyncs ? ", viele Resyncs" : "");
      reassociate(why);
    }
  }
}

static void control_task(void *pv) {
  (void)pv;
  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    ESP_LOGE(TAG, "Steuer-Port: socket() fehlgeschlagen");
    vTaskDelete(NULL);
    return;
  }
  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(CONTROL_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    ESP_LOGE(TAG, "Steuer-Port: bind(%d) fehlgeschlagen", CONTROL_PORT);
    close(sock);
    vTaskDelete(NULL);
    return;
  }
  ESP_LOGI(TAG, "Steuer-Port UDP %d: info | wlan | reboot | reassoc", CONTROL_PORT);

  char buf[64];
  static char reply[640];  // static: nicht auf dem Task-Stack
  for (;;) {
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    int n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from,
                     &flen);
    if (n <= 0) continue;
    buf[n] = 0;
    char *end = buf + strlen(buf);
    while (end > buf && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' '))
      *--end = 0;

    if (!strcmp(buf, "info")) {
      uint8_t bssid[6] = {0};
      uint8_t ch = 0;
      int rssi = current_rssi(bssid, &ch);
      int64_t t = now_us();
      int rx_age = s_last_rx_us ? (int)((t - s_last_rx_us) / 1000000) : -1;
      const esp_app_desc_t *app = esp_app_get_description();
      snprintf(reply, sizeof(reply),
               "fw=%s uptime=%llds ap=%02x:%02x:%02x:%02x:%02x:%02x ch=%u "
               "rssi=%d server_rx_vor=%ds stufe=%d resyncs=%lu reassoc=%lu "
               "firmware=%s heap=%lu letzter_neustart=\"%s\" stumm_neustarts=%lu\n",
               app->version, (long long)(t / 1000000), bssid[0], bssid[1],
               bssid[2], bssid[3], bssid[4], bssid[5], ch, rssi, rx_age,
               s_level, (unsigned long)g_hard_resync_count,
               (unsigned long)s_reassoc_count,
               s_pending_verify ? "unbestaetigt" : "bestaetigt",
               (unsigned long)esp_get_free_heap_size(),
               reset_reason_str(esp_reset_reason()),
               (unsigned long)s_rtc_silence_reboots);
      const char *pt = panic_record_text();
      if (pt) {
        size_t l = strlen(reply);
        if (l && reply[l - 1] == '\n') reply[--l] = 0;
        snprintf(reply + l, sizeof(reply) - l, " letzter_absturz=\"%s\"\n", pt);
      }
    } else if (!strcmp(buf, "reboot")) {
      snprintf(reply, sizeof(reply), "OK reboot\n");
      sendto(sock, reply, strlen(reply), 0, (struct sockaddr *)&from, flen);
      ESP_LOGW(TAG, "Neustart über den Steuer-Port");
      vTaskDelay(pdMS_TO_TICKS(100));
      clean_restart();
    } else if (!strcmp(buf, "wlan")) {
      wifi_history_text(reply, sizeof(reply));
    } else if (!strcmp(buf, "reassoc")) {
      snprintf(reply, sizeof(reply), "OK reassoc\n");
      sendto(sock, reply, strlen(reply), 0, (struct sockaddr *)&from, flen);
      reassociate("über den Steuer-Port");
      continue;
    } else {
      snprintf(reply, sizeof(reply), "ERR Befehle: info | wlan | reboot | reassoc\n");
    }
    sendto(sock, reply, strlen(reply), 0, (struct sockaddr *)&from, flen);
  }
}

void link_watchdog_start(void) {
  if (s_rtc_magic != RTC_MAGIC || esp_reset_reason() == ESP_RST_POWERON ||
      esp_reset_reason() == ESP_RST_BROWNOUT) {
    s_rtc_magic = RTC_MAGIC;
    s_rtc_silence_reboots = 0;
  }
  ESP_LOGW(TAG, "Start, letzter Neustart: %s", reset_reason_str(esp_reset_reason()));
  esp_ota_img_states_t state;
  const esp_partition_t *running = esp_ota_get_running_partition();
  if (running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
      state == ESP_OTA_IMG_PENDING_VERIFY) {
    s_pending_verify = true;
    ESP_LOGW(TAG, "Neue Firmware, noch unbestätigt: Bestätigung, sobald der "
                  "Server antwortet (Frist %d s)",
             VALIDATE_DEADLINE_S);
  }
  xTaskCreate(watchdog_task, "link_wd", 4096, NULL, tskIDLE_PRIORITY + 2,
              NULL);
  xTaskCreate(control_task, "link_ctl", 4096, NULL, tskIDLE_PRIORITY + 2,
              NULL);
}
