/*
 * Verbindungs-Wächter, Steuer-Port und Firmware-Bestätigung (multiroom).
 *
 * Hintergrund (Lager-Ausfall 05.12.2026): Ein Board kann eine IP behalten,
 * obwohl die Verbindung zum Snapserver tot oder unbrauchbar ist. Der
 * Offline-Wächter (wifi_interface.c) greift nur OHNE IP, die Empfangsschleife
 * (connection_handler.c) wartet bei Zeitüberschreitung endlos. Das Board stand
 * so über 20 Minuten stumm herum, bis es von Hand neu gestartet wurde.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Startet Wächter-Task und Steuer-Port. Einmal in app_main aufrufen. */
void link_watchdog_start(void);

/** Jede vom Server empfangene Nachricht melden (main.c, process_data). */
void link_wd_note_rx(void);

/** Neue Server-Sitzung beginnt (vor dem Hello). */
void link_wd_session_start(void);

/** Fragt (und löscht) die Bitte des Wächters, die Server-Verbindung neu
 *  aufzubauen. Wird in der Empfangsschleife bei Zeitüberschreitung geprüft. */
bool link_wd_reconnect_requested(void);

#ifdef __cplusplus
}
#endif
