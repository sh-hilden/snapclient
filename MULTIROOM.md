# Multiroom-Anpassungen (Fork `sh-hilden/snapclient`, Branch `linein-passthrough`)

Eigene Änderungen gegenüber CarlosDerSeher/snapclient für die ESP32-A1S-Boards
(ES8388) im Haus. Snapserver: `10.0.13.213:1704` (IoT-VLAN).

## Bauen

ESP-IDF **v5.5.5**. WLAN-Zugangsdaten stehen bewusst **nicht** im Repo
(`CONFIG_WIFI_SSID/PASSWORD` leer). Ein Build ohne Zugangsdaten nutzt die im
Board gespeicherten (NVS) – für ein Update per OTA reicht das. Nur für ein
fabrikneues Board (USB-Erstflash) müssen sie lokal eingetragen werden.

Pro Board gibt es eine Override-Datei, z. B. `sdkconfig.defaults.lager`:

```bash
. ~/esp/esp-idf/export.sh
# Lager (PA-Endstufe, Codec-Ausgang +3 dB):
idf.py -B build-lager -D SDKCONFIG=build-lager/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.lager" build
# alle anderen Boards (Standard 0 dB):
idf.py -B build -D SDKCONFIG=build/sdkconfig build
```

## Update per OTA (über den MA-Server, der im IoT-VLAN hängt)

```bash
scp build-lager/snapclient.bin music@10.0.3.7:/tmp/
# am Server:
curl -X POST --data-binary @/tmp/snapclient.bin http://<esp-ip>:8032/
```

Antwort `200` = Image geschrieben, das Board startet neu. Bei Fehlern (Abbruch,
ungültiges Image) antwortet es `500` mit Grund und startet **mit der alten
Firmware** neu (früher: Absturz).

**Rückfall-Schutz:** Eine neue Firmware gilt erst als „gut“, wenn der Snapserver
antwortet. Schafft sie das nicht binnen 5 min (oder startet sie vorher neu),
nimmt der Bootloader automatisch die vorige Firmware. Getestet am 06.12.2026
mit einer absichtlich falschen Server-Adresse.

## Steuer-Port UDP 9997

```bash
exec 3<>/dev/udp/<esp-ip>/9997; printf info >&3; timeout 2 cat <&3
```

| Befehl | Wirkung |
|---|---|
| `info` | Firmware, Laufzeit, AP (BSSID), Kanal, RSSI, Server-Stille, Wächter-Stufe, harte Resyncs, Neuverbindungen, Firmware bestätigt?, letzter Neustart-Grund, ggf. letzter Absturz |
| `wlan` | WLAN-Verlauf: letzte Verbindungen/Trennungen mit AP, RSSI, Grund (auch die vom Start, bevor der UDP-Logger läuft) |
| `reassoc` | WLAN neu verbinden (voller Scan → stärkster AP) |
| `reboot` | sauberer Neustart |

Logs weiterhin über den UDP-Logger (9998/9999, `bind <ip> 9999`).

## Verbindungs-Wächter (`main/link_watchdog.c`)

Anlass: Lager-Board am 05.12.2026 – IP vorhanden, Verbindung zum Server aber
tot bzw. unbrauchbar; die Empfangsschleife wartete endlos, der alte
Offline-Wächter greift nur **ohne** IP. Über 20 min kein Ton.

- **Server-Stille** (ein gesunder Client bekommt ≥ 1 Nachricht/s):
  20 s → Server-Verbindung neu aufbauen, 75 s → WLAN neu verbinden (einmal),
  180 s → Neustart. Jede Server-Nachricht setzt zurück. Die Neustart-Frist
  verdoppelt sich mit jedem Stille-Neustart in Folge (RTC-Speicher, max. 48 min),
  damit ein länger ausgefallener Server keine Neustart-Serie auslöst.
- **Schwache Verbindung:** RSSI > 120 s unter −80 dBm oder ≥ 10 harte Resyncs
  pro Minute → WLAN neu verbinden, höchstens alle 15 min, **nie** Neustart.
- **Startprüfung:** 30 s nach dem Start bei RSSI < −80 einmal neu verbinden.
  Hintergrund: Nach einem abrupten Neustart ohne Abmelden (Absturz,
  Stromausfall) landet das Lager-Board beim entfernten AP (−86…−90 dBm) statt
  beim nahen (−59 dBm) und bleibt dort. So am 05.12.2026 nach einem kurzen
  Stromausfall. Im Test (Neustart nach Absturz): nach 2,5 s am entfernten AP,
  Startprüfung bei 30 s, nach 32,6 s am nahen.
- Während eines OTA-Updates hält der Wächter still.

## WLAN (`components/network_interface/wifi_interface.c`)

- `scan_method = WIFI_ALL_CHANNEL_SCAN`: `sort_method = …BY_SIGNAL` wirkt nur
  damit. Vorher nahm das Board den **ersten** AP mit passender SSID.
- Verbindungs-/Trennungsereignisse im Log (AP, Kanal, RSSI, Grund) und im
  Verlauf (`wlan`).
- Vor eigenen Neustarts sauber vom AP abmelden (Deauth).

## Stabilität

- WLAN-Ereignis-Task 4096 B statt 2304 B
  (`CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE`), eigene Tasks ebenfalls 4096 B:
  Der UDP-Logger formatiert jede Logzeile auf dem Stack des Aufrufers (~2 KB).
  Vorher stürzte das Board bei jedem WLAN-Neuverbinden ab (Stack-Trace nur
  seriell, Verdacht: Ereignis-Task bzw. Steuer-Task); danach nicht mehr.
- OTA-Routine ohne `ESP_ERROR_CHECK`-Abstürze, Empfangspuffer statisch.
- **Absturz-Aufzeichnung** (`main/panic_record.c`, Linker-Wrap
  `esp_panic_handler`): Grund, Adresse und Task des letzten Absturzes
  überstehen den Neustart, Abruf über `info`.

## Boards

| Board | MAC | Override | Stand |
|---|---|---|---|
| Lager | `70:4B:CA:87:1A:84` | `sdkconfig.defaults.lager` (+3 dB) | 06.12.2026 aktualisiert |
| Schwimmbad | `70:4B:CA:23:F2:70` | – (0 dB) | noch alte Firmware (offline) |
