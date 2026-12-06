#pragma once

#define OTA_LISTEN_PORT 8032
#define OTA_BUFF_SIZE 1024

#include "freertos/event_groups.h"

extern const int OTA_CONNECTED_BIT;

void ota_server_task(void *param);
void ota_server_start_my(void);

// multiroom: true, sobald ein Update-Client verbunden ist (Waechter haelt still)
#include <stdbool.h>
extern volatile bool g_ota_in_progress;

extern EventGroupHandle_t ota_event_group;
