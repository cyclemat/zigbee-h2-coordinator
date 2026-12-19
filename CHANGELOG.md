# Changelog

Deutsch zuerst, English below each entry. *(Beta)* = eingebaut, aber noch nicht ausreichend an echter Hardware
getestet / built in, not yet sufficiently tested on real hardware.

## 1.1.1 – 2026-12-19

### Neu / New
- Firmware-Update über die Leitung zum Panel (RX/TX, ohne Reset-Pin): Das Modul nimmt vom Panel neue Firmware für
  beide Programme (Zigbee und Bluetooth) entgegen – `fwupd`-Protokoll auf der JSON-Leitung, genau N Rohbytes mit
  MD5-Prüfung in die freie OTA-Partition, Rückfall auf das laufende Programm bei Fehler. Der Bluetooth-Bereich (ota_1)
  wird aus dem laufenden Zigbee-Programm geschrieben; für das Zigbee-Programm selbst startet das Modul ins
  Bluetooth-Programm und empfängt von dort. Das Modul meldet zusätzlich die Version des Bluetooth-Programms (`btver`)
  in `info`. *(Beta)*
  / Firmware update over the link to the panel (RX/TX, no reset pin): the module accepts new firmware for both
  programs (Zigbee and Bluetooth) from the panel – `fwupd` protocol on the JSON link, exactly N raw bytes with MD5
  check into the free OTA partition, falls back to the running program on error. The Bluetooth area (ota_1) is written
  from the running Zigbee program; for the Zigbee program itself the module boots into the Bluetooth program and
  receives from there. The module also reports the Bluetooth program version (`btver`) in `info`. *(Beta)*

## 1.1.0 – 2026-12-10

### Neu / New
- Rollos (Cluster 0x0102): `state` OPEN/CLOSE/STOP, Position wird gemeldet und abgefragt. *(Beta)*
  / Covers: `state` OPEN/CLOSE/STOP, position is reported and read. *(Beta)*
- Thermostate (0x0201): `system_mode` und `running_state` werden gemeldet, `system_mode` lässt sich setzen; Sollwert
  heißt je nach Treiber `occupied_heating_setpoint` oder `current_heating_setpoint`. *(Beta)*
  / Thermostats: `system_mode` and `running_state` reported, `system_mode` settable; setpoint name follows the driver. *(Beta)*
- Schlösser (0x0101): `lock_state` und `state` LOCK/UNLOCK, Verriegeln/Entriegeln. *(Beta)*
  / Door locks: `lock_state` and `state` LOCK/UNLOCK, lock/unlock commands. *(Beta)*
- Lüfter (0x0202): `fan_mode` und `fan_state` melden und setzen. *(Beta)*
  / Fans: report and set `fan_mode` and `fan_state`. *(Beta)*
- Aqara/Xiaomi (`lumi.*`): Herstellerdaten aus Basic 0xFF01 bzw. 0xFCC0/0x00F7 (Batterie in % und mV,
  Gerätetemperatur, Temperatur/Feuchte/Luftdruck, Kontakt, Wasser, Ein/Aus, Leistung/Spannung/Strom/Energie),
  Türkontakt über Ein/Aus (0 = geschlossen), Tasten-Klicks über Mehrfachzustand 0x0012 bzw. 0x8000 (`action`
  single/double/triple/hold/release, Doppeltaster `_left`/`_right`/`_both`). Zuordnung nach
  zigbee-herdsman-converters (MIT). *(Beta, ohne Aqara-Gerät getestet)*
  / Aqara/Xiaomi (`lumi.*`): manufacturer data from Basic 0xFF01 or 0xFCC0/0x00F7 (battery % and mV, device
  temperature, temperature/humidity/pressure, contact, water, on/off, power/voltage/current/energy), door contact via
  on/off (0 = closed), button clicks via multistate 0x0012 or 0x8000 (`action` single/double/triple/hold/release,
  double rocker `_left`/`_right`/`_both`). Mapping after zigbee-herdsman-converters (MIT). *(Beta, not tested with an
  Aqara device)*
- Diese Cluster werden beim Anlernen gebunden, ihre Meldungen eingerichtet und bei `refresh` abgefragt.
  / These clusters are bound, reporting is configured and they are read on `refresh`.
- Zwei Programmbereiche (neue `partitions_h2.csv`): Zigbee (ota_0) und Bluetooth-Funkteil von Simple Open Camper
  (ota_1). Befehl `mode` {"m":"bt"} wechselt zum Bluetooth-Programm, `info` meldet `"bt"`. nvs, Treiberliste und Netz
  bleiben an ihrer Stelle – Umstieg ohne Neu-Anlernen. *(Beta)*
  / Two program slots (new `partitions_h2.csv`): Zigbee (ota_0) and the Simple Open Camper Bluetooth radio (ota_1).
  Command `mode` {"m":"bt"} switches to the Bluetooth program, `info` reports `"bt"`. nvs, driver list and network stay
  in place – no re-pairing needed. *(Beta)*

### Verbessert / Improved
- Jeder Cluster wird je Endpunkt nur noch einmal gebunden (vorher je gemeldetem Wert).
  / Each cluster is bound once per endpoint (previously once per reported attribute).

## 1.0.1 – 2026-12-09

### Verbessert / Improved
- Sendeleistung: `info` meldet den eingestellten Wert als `txw` (127 = Vorgabe des Stacks); `txpower` mit `v: 127`
  stellt ohne Neustart auf die Vorgabe zurück. Die Panels zeigen damit ein Feld „Sendeleistung“. *(Beta)*
  / TX power: `info` reports the configured value as `txw` (127 = stack default); `txpower` with `v: 127` returns to
  the default without a restart, so the panels can offer a “TX power” setting. *(Beta)*

## 1.0.0 – 2026-12-07

Erste eigene Version. Bisher lag die Firmware als `src/zb_h2/` in Simple Open Camper und open-simple-HA Display
(dort Version 0.1.0 bzw. Panel-Version); ab jetzt eine Firmware für beide Panels.
/ First standalone release. The firmware used to live in `src/zb_h2/` of Simple Open Camper and open-simple-HA Display;
from now on there is one firmware for both panels.

### Neu / New
- Eigene Versionsnummer `ZB_H2_FW` (in `hello` und `info` als `fw`). / Own version number, reported as `fw`.
- Abfragezeitraum für Messwerte je Gerät einstellbar (`measurement_poll_interval`, 0–3600 s, im Einstellungsdialog des
  Geräts). / Per-device meter poll interval in the device settings dialog.
- Warnung bei sehr schwachem Empfang: ist das stärkste Netzgerät 10 min lang unter −88 dBm, kommt eine
  Fehlermeldung „Antenne prüfen“ (höchstens alle 6 h); `info` meldet `rssi`. *(Beta)*
  / Weak-signal warning (strongest mains device below −88 dBm for 10 min), `rssi` in `info`. *(Beta)*

### Verbessert / Improved
- Schalten erholt sich wie bei Zigbee2MQTT: nach einem nicht bestätigten Ein/Aus-Befehl bis zu drei Wiederholungen
  (400 ms warten, dann Netzadresse des Geräts neu erfragen, dann 1 s warten). Umschalten (Toggle) wird nie wiederholt.
  *(Beta)* / Switching recovers like Zigbee2MQTT: up to three retries incl. network address lookup; toggle is never
  repeated. *(Beta)*
- Neue Netzadresse eines Geräts (nach Neuanmeldung) wird auch für laufende Schaltbefehle übernommen.
  / A changed network address is applied to pending switch jobs.
- Taub-Wächter zählt nur Netzgeräte (dauernd empfangende Geräte), Batteriegeräte lösen ihn nicht mehr aus.
  / The deaf watchdog only counts mains-powered devices.
