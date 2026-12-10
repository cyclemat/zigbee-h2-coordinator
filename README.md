# zigbee-h2-coordinator

**Deutsch** · [English](#english)

Zigbee-Koordinator-Firmware für das **ESP32-H2-Funkmodul** von Elecrow (Steckplatz der CrowPanel-Advanced-Displays).
Das Modul bildet ein eigenes Zigbee-Netz, lernt Geräte an, rechnet ihre Meldungen in lesbare Werte um (wie
Zigbee2MQTT) und spricht mit dem Panel über eine einfache serielle Verbindung: **eine JSON-Zeile je Nachricht**.

Genutzt von [Simple Open Camper](https://github.com/cyclemat/simply-open-camper) und
[open-simple-HA Display](https://github.com/cyclemat/open-simple-ha-display) – beide Panels laufen mit derselben
Firmware. Jedes andere Gerät mit UART kann sie ebenso ansteuern; das Protokoll steht unten vollständig.

> Stand 1.0.0: im Alltag mit Steckdosen, Lampe und Bewegungsmeldern in Betrieb, aber noch jung. Teile sind als *(Beta)*
> markiert (siehe [CHANGELOG.md](CHANGELOG.md)).

## Was die Firmware macht

- **Koordinator** eines Zigbee-3.0-Netzes (ZBOSS-Stack von Espressif, esp-zigbee-lib), bis zu 32 Geräte.
- **Geräteerkennung** über eine Treiberliste aus der Gerätedatenbank von Zigbee2MQTT
  (zigbee-herdsman-converters, MIT): Hersteller, Modell, welche Werte ein Gerät hat, Tuya-Datenpunkte.
  Die Liste liegt in einem eigenen Flash-Bereich und lässt sich ohne die Firmware tauschen.
- **Werte wie bei Zigbee2MQTT:** `state`, `brightness`, `temperature`, `humidity`, `occupancy`, `power`, `energy`,
  `battery` … – das Panel muss keine Zigbee-Cluster kennen.
- **Zuverlässiges Schalten:** Befehle je Gerät der Reihe nach, der letzte Wunsch gewinnt; nicht bestätigte
  Ein/Aus-Befehle werden wiederholt, bei Bedarf mit neu erfragter Netzadresse (wie zigbee-herdsman). *(Beta)*
- **Messwerte abfragen:** Steckdosen mit Strommessung, die Leistung/Zähler nicht selbst melden, werden regelmäßig
  gefragt (Vorgabe 60 s, je Gerät einstellbar). Netzgeräte, von denen 5 min nichts kam, werden angepingt.
  Batteriegeräte werden nie von sich aus angesprochen (sie schlafen).
- **Wächter:** Hört das Modul 5 min keinen Router mehr, obwohl Netzgeräte angelernt sind, startet es neu (höchstens
  3-mal in Folge, danach nur eine Fehlermeldung). Ist der Empfang dauerhaft sehr schwach (stärkstes Netzgerät
  unter −88 dBm), kommt eine Warnung „Antenne prüfen“. *(Beta)*
- **Funkdiagnose:** Kanalmessung aller Kanäle (`scan`), Nachbartabelle mit LQI/RSSI (`nb`), Kanalwechsel mit
  Geräten (`channel`, *Beta*), Sendeleistung (`txpower`).
- Netz, Geräteliste, Namen und Einstellungen bleiben im Modul gespeichert (NVS + zb_storage).
- LED (GPIO 25): an = Netz bereit, blinkt = Anlernen offen.

## Hardware

| | |
|---|---|
| Modul | Elecrow-Funkmodul mit ESP32-H2 (4 MB Flash), Steckplatz der CrowPanel-Advanced-Displays |
| UART zum Panel | Modul-TX = GPIO 24 (U1TXD), Modul-RX = GPIO 23 (U1RXD), 115200 Baud 8N1 |
| USB-C am Modul | eigene USB-Schnittstelle des H2: Hochladen, Testkonsole, Protokoll mitlesen |
| LED | GPIO 25 |
| Antenne | nur IPEX-Buchse, keine Chipantenne, **kein Widerstand umzulöten** |

Die Pins lassen sich beim Bauen über `ZB_H2_TX` / `ZB_H2_RX` / `ZB_H2_LED` ändern.

### Antenne – wichtig

Ohne richtig sitzende Antenne sendet das Modul zwar noch (20 dBm erreichen die Geräte), hört aber fast nichts. Typisch:
Befehle kommen an, Bestätigungen nicht → Schalten dauert 2–3 s, klappt „mal so, mal so“, Steckdosen fallen aus.

- IPEX-Stecker gerade aufsetzen und hörbar **einrasten** lassen.
- Stabantenne **senkrecht** stellen (Zigbee-Geräte strahlen meist senkrecht polarisiert).
- Kontrolle mit `nb`: Netzgeräte in wenigen Metern sollten besser als −70 dBm ankommen.
  Faustregel: besser als −70 dBm gut, −70 bis −85 dBm ausreichend, schlechter als −85 dBm schlecht.

## Bauen

PlatformIO (pioarduino-Plattform, Arduino-ESP32 mit Zigbee-Bibliothek):

```
pio run                 # bauen
pio run -t upload       # über die USB-C-Buchse des Moduls hochladen
```

Klemmt das Hochladen: BOOT halten, RST drücken, BOOT loslassen.

Die **Treiberliste** `zb_drivers.bin` baut der GitHub-Ablauf (Node.js, `tools/z2m_drivers.js`, Version in
`tools/z2m_version.txt`). Lokal von Hand:

```
npm install --prefix z2m zigbee-herdsman-converters@<version>
node tools/z2m_drivers.js z2m/node_modules zb_drivers.bin zb_drivers.md
```

Der GitHub-Ablauf (Actions → „Firmware bauen“) startet nur von Hand und liefert `firmware.bin`, `zb_drivers.bin` und
die Komplettdatei `zigbee-h2-full.bin`.

## Flashen

| Datei | Adresse | Wofür |
|---|---|---|
| `firmware.bin` | `0x10000` | Update – Netz, Geräte und Einstellungen bleiben |
| `zb_drivers.bin` | `0x1F0000` | neue Treiberliste – Netz und Geräte bleiben |
| `zigbee-h2-full.bin` | `0x0` | neues Modul – **löscht Netz und Geräte** |
| `h2-partitionen.bin` + `firmware-h2bt.bin` | `0x8000` / `0x130000` | Bluetooth-Programm dazu (Simple Open Camper, siehe unten) |

```
esptool --chip esp32h2 --port COMx --baud 921600 write-flash 0x10000 firmware.bin
esptool --chip esp32h2 --port COMx --baud 921600 write-flash 0x1F0000 zb_drivers.bin
esptool --chip esp32h2 --port COMx --baud 921600 write-flash 0x0 zigbee-h2-full.bin
```

Die Panels bringen das Update der H2-Firmware auch selbst mit (über ihre Weboberfläche / ihren Flasher).

Aufteilung (`partitions_h2.csv`, seit 1.1.0): nvs `0x9000`, otadata `0xE000`, zigbee (ota_0) `0x10000` (1,125 MB),
bt (ota_1) `0x130000` (768 KB), zbdrv `0x1F0000` (1,94 MB), zb_storage `0x3E0000`, zb_fct `0x3E4000`, coredump
`0x3F0000`. Bis 1.0.x lag an `0x10000` ein einziger Programmbereich (factory, 1,875 MB); nvs, zbdrv und die Netzdaten
liegen unverändert – der Umstieg mit neuer Partitionstabelle behält Netz und Geräte.

**Zigbee + Bluetooth in einer Datei (Simple Open Camper):** Im zweiten Programmbereich liegt der Bluetooth-Funkteil aus
dem Simple-Open-Camper-Projekt `h2-bt/` (reiner BLE-Controller, HCI über dieselbe Leitung mit 460800 Baud). Das Panel
schaltet um: `{"c":"mode","m":"bt"}` startet das Bluetooth-Programm, der HCI-Herstellerbefehl `0xFFF0` mit „SOCZ“
startet wieder die Zigbee-Firmware. Meldet sich das Bluetooth-Programm nach dem Umschalten nicht beim Panel, holt der
Bootloader beim nächsten Neustart die Zigbee-Firmware zurück. Die Komplettdatei dieses Repos enthält nur Zigbee
(`"info"` meldet dann `"bt":false`).

**USB mitlesen:** Die USB-Konsole des H2 setzt das Modul zurück, wenn DTR/RTS beim Schließen des Ports wechseln.
In eigenen Skripten zuerst RTS, dann DTR auf aus setzen, dann schließen (pyserial: `s.rts=False; s.dtr=False; s.close()`).
Über USB kommen dieselben Meldungen wie zum Panel, und es lassen sich dieselben Befehle senden.

## Protokoll

### Verbindung

- UART 115200 Baud, 8N1, UTF-8.
- **Eine Nachricht = eine Zeile JSON**, abgeschlossen mit `\n`. Längste Zeile 4096 Byte.
- Zeilen, die nicht mit `{` beginnen, werden ignoriert (z. B. die Startmeldung des ROM auf derselben Leitung).
- Panel → Modul: `{"c":"<befehl>", …}`. Modul → Panel: `{"t":"<art>", …}`.
- Geräte werden über ihre **IEEE-Adresse** angesprochen, als Text wie bei Zigbee2MQTT: `"0x00124b0012345678"`
  (höchstes Byte zuerst). `nwk` ist die aktuelle 16-bit-Netzadresse (Zahl), nur zur Information.
- `ep` = Endpunkt (fehlt er, gilt der erste Endpunkt des Geräts), `cl` = Cluster, `at` = Attribut – jeweils Zahlen.
- Befehle werden nicht einzeln quittiert; die Antwort sind die Meldungen, die sie auslösen. Fehler kommen als
  `{"t":"err","m":"…"}`.

### Ablauf

1. Modul startet → `hello`.
2. Panel fragt `info` (Netz bereit? Kanal, Treiberliste) und `devices` (Geräteliste, Ende mit `devs_end`).
3. Nach einem Neustart des Panels: `values` liefert die letzten Werte aller Geräte (`state` mit `"old":true`).
4. Danach laufen `state`-Meldungen von selbst, sobald Geräte etwas melden.
5. Anlernen: `permit` → `open` (Restsekunden) → `joined` → `dev` mit `"done":true`, sobald die Abfrage fertig ist.

### Befehle (Panel → Modul)

| Befehl | Felder | Wirkung / Antwort |
|---|---|---|
| `info` | – | Stand → `info` |
| `permit` | `s` Sekunden (Vorgabe 180, max. 254, 0 = schließen) | Anlernen öffnen/schließen → `open` |
| `devices` | – | alle Geräte → je `dev`, dann `devs_end` |
| `remove` | `ieee` | Gerät abmelden und vergessen → `left` |
| `refresh` | `ieee` (optional) | Ein/Aus, Helligkeit, Farbe neu lesen (alle bzw. ein Gerät) → `state` |
| `read` | `ieee`, `ep`, `cl`, `at` [Liste, max. 16], `mf` Herstellercode (optional) | Attribute lesen → `state` bzw. `attr` |
| `onoff` | `ieee`, `ep`, `v` 0 = aus, 1 = ein, 2 = umschalten | Schalten (Cluster 0x0006), geordnet mit Wiederholung |
| `level` | `ieee`, `ep`, `v` 0…254, `tt` Zehntelsekunden (Vorgabe 5) | Helligkeit (mit Ein/Aus) |
| `cmd` | `ieee`, `ep`, `cl`, `id`, `pl` Nutzdaten als Hex, `mf`, `dir` 0 = zum Gerät, 1 = zum Client | beliebiger ZCL-Befehl |
| `set` | `ieee`, `p` {Name: Wert, …} | Werte setzen wie bei Zigbee2MQTT (`state`, `brightness`, `color`, Tuya-Datenpunkte, Einstellungen …) → `set` |
| `config` | `ieee` | einstellbare Werte → je `cfg`, dann `cfg_end` |
| `values` | – | letzte Werte aller Geräte → je `state` mit `"old":true` |
| `rename` | `ieee`, `name` (max. 32 Zeichen, `""` = löschen) | eigener Name, im Modul gespeichert → `dev` |
| `driver` | `ieee` | Treiber des Geräts → `drv` |
| `drv_lookup` | `mf`, `model` | Treiberliste durchsuchen (Test ohne Gerät) → `drv` |
| `time` | `utc` Unixzeit, `tz` Sekunden Zeitzone | Uhrzeit für den Tuya-Zeitabgleich |
| `diag` | `on` true/false | jede eingehende Zigbee-Nachricht als `log` melden |
| `scan` | – | Funkpegel aller Kanäle messen → `log` |
| `nb` | – | Nachbartabelle und Funkwerte je Gerät → `log` |
| `setup` | `ieee` (optional) | Binden + Melden neu einrichten, Zustand lesen |
| `channel` | `ch` 11…26, 0 = automatisch | Kanal wechseln, Geräte ziehen mit *(Beta)* → `log` |
| `txpower` | `v` dBm (−24…20, 127 = Vorgabe des Stacks), ohne `v` nur anzeigen | Sendeleistung → `log`; gewünschter Wert steht als `txw` in `info` (ab 1.0.1) |
| `poll` | `s` Sekunden (0 = aus, 10…3600) | Vorgabe fürs Abfragen der Messwerte → `log` |
| `reboot` | – | Modul neu starten (Netz und Geräte bleiben) |
| `reset_net` | – | **Netz neu bilden – alle Geräte müssen neu angelernt werden** |

### Meldungen (Modul → Panel)

| Art | Felder | Bedeutung |
|---|---|---|
| `hello` | `fw`, `tx`, `rx`, `drv` („ok“ oder Fehlertext) | Modul gestartet |
| `info` | siehe unten | Stand |
| `joined` | `ieee`, `nwk`, `known` | Gerät (wieder) im Netz; bei neuen läuft die Abfrage der Endpunkte |
| `dev` | `ieee`, `nwk`, `mf`, `model`, `name`, `zv`, `zm`, `done`, `ot`, `pi`, `eps` | Gerät (siehe unten) |
| `devs_end` | `n` | Ende der Geräteliste |
| `left` | `ieee` | Gerät hat das Netz verlassen / wurde entfernt |
| `state` | `ieee`, `p` {Name: Wert, …}, `old` | umgerechnete Werte wie bei Zigbee2MQTT |
| `attr` | `ieee`, `nwk`, `ep`, `cl`, `at`, `type`, `v` | Meldung ohne Umrechnung, roh (`v`: Zahl, Text oder Hex) |
| `set` | `ieee`, `ok` {…}, `err` {Name: Fehlertext} | Ergebnis von `set` |
| `cfg` | `ieee`, `n`, `ty`, `g`, `u`, `mi`, `ma`, `st`, `v` […], `cur` | ein einstellbarer Wert |
| `cfg_end` | `ieee`, `n` | Ende der Liste, `n` = Anzahl |
| `open` | `s` | Anlernen offen (Restsekunden), 0 = zu |
| `drv` | `ieee`, `found`, `vendor`, `model`, `desc`, `flags`, `dps`, `fz` […], `exp` [[Name, Typ, Einheit, Zugriff, Gruppe, Endpunkt?], …] | Treiber |
| `log` | `m` | Klartext für die Fehlersuche |
| `err` | `m` | Fehler / Warnung (z. B. Wächter, schwacher Empfang) |

**`info`:** `fw` Version · `ready` Netz bereit · `pan` PAN-ID · `ch` Kanal · `ieee` des Moduls · `open` Restsekunden
Anlernen · `devs` Anzahl Geräte · `drv` {`ok`, `defs`, `size`, `src`} oder {`ok`:false, `err`} · `txp` Sendeleistung dBm
· `poll` Vorgabe Messwerte (s) · `chw` gewünschter Kanal (0 = automatisch) · `tx_fail` / `nwk_err` / `unav` Zähler seit
dem Start (Senden gescheitert / Netzfehler / Gerät nicht erreichbar) · `wd` Wächter-Neustarts in Folge · `rssi`
stärkstes Netzgerät der letzten 10 min (dBm, fehlt ohne Messung) · `up` Laufzeit s · `heap`, `heap_min`, `heap_blk`
RAM in Byte.

**`dev`:** `mf`/`model` wie vom Gerät gemeldet, `zv`/`zm` Hersteller/Modell laut Treiberliste (nur wenn gefunden),
`name` eigener Name, `done` Abfrage fertig, `ot` Nachlaufzeit Bewegung (s), `pi` eigener Abfragezeitraum (s),
`eps` [{`ep`, `prof`, `dev`, `in` [Cluster…], `out` [Cluster…]}].

**`cfg` / Treiberwerte:** `ty` 0 = sonstiges, 1 = binär, 2 = Zahl, 3 = Auswahl, 4 = Text · `g` Gruppe 0 = keine,
1 = Licht, 2 = Schalter, 3 = Klima, 4 = Rollo, 5 = Schloss, 6 = Lüfter, 7 = sonstiges · Zugriff (Bitmaske) 1 = wird
gemeldet, 2 = setzbar, 4 = lesbar · `mi`/`ma`/`st` Bereich und Schritt bei Zahlen · `v` Auswahlwerte · `cur` letzter
Wert. Das Panel kann jede `cfg`-Zeile allgemein als Eingabefeld darstellen; neue Einstellungen brauchen dort keine
Änderung.

Vom Modul selbst kommen zusätzlich diese Einstellungen je Gerät:

| Name | Geräte | Wirkung |
|---|---|---|
| `occupancy_timeout` | Bewegungsmelder | Nachlaufzeit in s, danach meldet das Modul `occupancy: false` |
| `measurement_poll_interval` | Netzgeräte mit Strommessung | Abfragezeitraum in s (0 = nie, 1…9 → 10), sonst Vorgabe aus `poll` |

### Beispiele

```
→ {"c":"permit","s":120}
← {"t":"open","s":120}
← {"t":"joined","ieee":"0x00124b0012345678","nwk":12345,"known":false}
← {"t":"dev","ieee":"0x00124b0012345678","nwk":12345,"mf":"_TZ3000_xxxx","model":"TS011F","zv":"Tuya","zm":"TS011F_plug_1","done":true,"eps":[…]}

→ {"c":"onoff","ieee":"0x00124b0012345678","v":1}
← {"t":"state","ieee":"0x00124b0012345678","p":{"state":"ON"}}

→ {"c":"set","ieee":"0x00124b0012345678","p":{"measurement_poll_interval":30}}
← {"t":"set","ieee":"0x00124b0012345678","ok":{"measurement_poll_interval":30},"err":{}}
```

## Lizenz

[PolyForm Noncommercial 1.0.0](LICENSE) – frei für nicht-kommerzielle Nutzung; kommerzielle Nutzung nur mit
gesonderter Lizenz. Fremder Code und Daten: [THIRD_PARTY.md](THIRD_PARTY.md) (zigbee-herdsman-converters, MIT).

---

<a id="english"></a>

# zigbee-h2-coordinator (English)

Zigbee coordinator firmware for Elecrow's **ESP32-H2 wireless module** (the module slot of the CrowPanel Advanced
displays). The module forms its own Zigbee network, pairs devices, converts their messages into readable values (like
Zigbee2MQTT) and talks to the panel over a plain serial link: **one JSON line per message**.

Used by [Simple Open Camper](https://github.com/cyclemat/simply-open-camper) and
[open-simple-HA Display](https://github.com/cyclemat/open-simple-ha-display) – both panels run the same firmware.
Any other device with a UART can drive it too; the full protocol is documented above (tables are in German, the
field names are the same – short summary below).

> Version 1.0.0 is in daily use with plugs, a lamp and motion sensors, but still young. Parts marked *(Beta)* – see
> [CHANGELOG.md](CHANGELOG.md).

## Features

- **Coordinator** of a Zigbee 3.0 network (Espressif ZBOSS stack), up to 32 devices.
- **Device recognition** from a driver list generated from the Zigbee2MQTT device database
  (zigbee-herdsman-converters, MIT), stored in its own flash partition, replaceable without the firmware.
- **Values like Zigbee2MQTT** (`state`, `brightness`, `temperature`, `occupancy`, `power`, `battery` …).
- **Reliable switching:** per-device ordered queue, last wish wins; unacknowledged on/off commands are retried,
  if needed after looking up the device's network address again (like zigbee-herdsman). *(Beta)*
- **Polling** of metering plugs (default 60 s, per device adjustable), ping of silent mains devices after 5 min;
  battery devices are never addressed.
- **Watchdog:** restart if no router has been heard for 5 min although mains devices are paired (max 3 in a row);
  warning "check antenna" if reception stays very weak (strongest mains device below −88 dBm). *(Beta)*
- **RF diagnostics:** energy scan (`scan`), neighbor table with LQI/RSSI (`nb`), channel change (`channel`, *Beta*),
  TX power (`txpower`).
- Network, devices, names and settings are kept in the module. LED (GPIO 25): on = network ready, blinking = pairing.

## Hardware

UART to the panel: module TX = GPIO 24, RX = GPIO 23, 115200 8N1. USB-C on the module = native USB of the H2 (upload,
test console). Antenna: IPEX connector only, **no resistor to move**. Make sure the plug clicks in and the antenna
stands **vertically** – with a badly seated antenna the module still transmits but hardly receives (slow, unreliable
switching). Check with `nb`: mains devices a few metres away should be better than −70 dBm.

## Build and flash

```
pio run                 # build
pio run -t upload       # upload via the module's USB-C port
```

| File | Address | Purpose |
|---|---|---|
| `firmware.bin` | `0x10000` | update – network, devices and settings are kept |
| `zb_drivers.bin` | `0x1F0000` | new driver list |
| `zigbee-h2-full.bin` | `0x0` | new module – **erases network and devices** |

Since 1.1.0 the flash has two program slots: zigbee (ota_0, `0x10000`) and bt (ota_1, `0x130000`) for the Bluetooth
radio of Simple Open Camper (project `h2-bt/`, BLE controller, HCI over the same line at 460800 baud). The panel switches
with `{"c":"mode","m":"bt"}` and back with the HCI vendor command `0xFFF0` + "SOCZ". nvs, zbdrv and the network data stay
where they were – updating with the new partition table keeps network and devices.

The driver list is built by the GitHub workflow (manual start only) or by hand with
`node tools/z2m_drivers.js <node_modules> zb_drivers.bin`. When reading the USB console from your own scripts, set RTS
then DTR to false before closing the port, otherwise the H2 resets.

## Protocol summary

- UART 115200 8N1, UTF-8, **one JSON object per line** (`\n`), max. 4096 bytes; lines not starting with `{` are ignored.
- Panel → module: `{"c":"<command>", …}`; module → panel: `{"t":"<type>", …}`. Errors: `{"t":"err","m":"…"}`.
- Devices are addressed by IEEE address as a string like Zigbee2MQTT (`"0x00124b0012345678"`, MSB first);
  `ep`, `cl`, `at` are numbers; a missing `ep` means the device's first endpoint.
- Startup: `hello` → panel sends `info` and `devices` (→ `dev` … `devs_end`), after a panel restart `values`
  (→ `state` with `"old":true`). Then `state` messages arrive on their own.
- Commands: `info`, `permit` {s}, `devices`, `remove` {ieee}, `refresh` {ieee?}, `read` {ieee, ep, cl, at[], mf?},
  `onoff` {ieee, ep, v 0/1/2}, `level` {ieee, ep, v, tt}, `cmd` {ieee, ep, cl, id, pl, mf, dir}, `set` {ieee, p},
  `config` {ieee}, `values`, `rename` {ieee, name}, `driver` {ieee}, `drv_lookup` {mf, model}, `time` {utc, tz},
  `diag` {on}, `scan`, `nb`, `setup` {ieee?}, `channel` {ch}, `txpower` {v}, `poll` {s}, `reboot`, `reset_net`.
- Messages: `hello`, `info`, `joined`, `dev`, `devs_end`, `left`, `state`, `attr`, `set`, `cfg`, `cfg_end`, `open`,
  `drv`, `log`, `err`. Field meanings: see the German tables above.
- `cfg` types `ty`: 0 other, 1 binary, 2 numeric, 3 enum, 4 text; groups `g`: 0 none, 1 light, 2 switch, 3 climate,
  4 cover, 5 lock, 6 fan, 7 other; access bits 1 reported, 2 settable, 4 readable. Module-side settings:
  `occupancy_timeout`, `measurement_poll_interval`.

## License

[PolyForm Noncommercial 1.0.0](LICENSE) – free for non-commercial use; commercial use requires a separate licence.
Third-party code and data: [THIRD_PARTY.md](THIRD_PARTY.md) (zigbee-herdsman-converters, MIT).
