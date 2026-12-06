/*
 * multiroom: Absturz-Aufzeichnung.
 *
 * Die Absturzmeldung von ESP-IDF geht nur auf die serielle Schnittstelle – bei
 * fest verbauten Boards also ins Leere. Wir hängen uns per Linker-Wrap
 * (--wrap=esp_panic_handler, siehe CMakeLists.txt) davor und legen Grund,
 * Adresse und Task im RTC-Speicher ab; der übersteht den Neustart.
 * Abruf über den Steuer-Port ("info", main/link_watchdog.c).
 *
 * Im Panic-Kontext nur einfachste Operationen: kein malloc, kein Logging.
 */
#include <stdint.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_private/panic_internal.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define PANIC_MAGIC 0x50414E31u  // "PAN1"
RTC_NOINIT_ATTR static uint32_t s_panic_magic;
RTC_NOINIT_ATTR static char s_panic_text[120];

static size_t put(char *dst, size_t pos, size_t cap, const char *src) {
  while (src && *src && pos + 1 < cap) dst[pos++] = *src++;
  dst[pos] = 0;
  return pos;
}

static size_t put_hex(char *dst, size_t pos, size_t cap, uint32_t v) {
  static const char hex[] = "0123456789abcdef";
  pos = put(dst, pos, cap, "0x");
  for (int i = 7; i >= 0 && pos + 1 < cap; i--) dst[pos++] = hex[(v >> (i * 4)) & 0xF];
  dst[pos] = 0;
  return pos;
}

void __real_esp_panic_handler(panic_info_t *info);

void __wrap_esp_panic_handler(panic_info_t *info) {
  size_t cap = sizeof(s_panic_text);
  size_t p = 0;
  s_panic_text[0] = 0;
  if (info) {
    p = put(s_panic_text, p, cap, info->reason ? info->reason : "?");
    if (info->description) {
      p = put(s_panic_text, p, cap, " / ");
      p = put(s_panic_text, p, cap, info->description);
    }
    p = put(s_panic_text, p, cap, " @");
    p = put_hex(s_panic_text, p, cap, (uint32_t)(uintptr_t)info->addr);
  }
  TaskHandle_t t = xTaskGetCurrentTaskHandle();
  if (t) {
    p = put(s_panic_text, p, cap, " task=");
    p = put(s_panic_text, p, cap, pcTaskGetName(t));
  }
  s_panic_magic = PANIC_MAGIC;
  __real_esp_panic_handler(info);
}

/** Text des letzten aufgezeichneten Absturzes oder NULL. */
const char *panic_record_text(void) {
  if (s_panic_magic != PANIC_MAGIC) return NULL;
  s_panic_text[sizeof(s_panic_text) - 1] = 0;
  return s_panic_text;
}
