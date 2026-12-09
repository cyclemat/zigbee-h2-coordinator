# Changelog

Deutsch zuerst, English below each entry. *(Beta)* = eingebaut, aber noch nicht ausreichend an echter Hardware
getestet / built in, not yet sufficiently tested on real hardware.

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
