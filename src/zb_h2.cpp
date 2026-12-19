// Zigbee-Funkmodul (ESP32-H2 im Steckplatz des CrowPanel-P4) – eine Firmware fuer Simple Open Camper und
// open-simple-HA Display (Repo zigbee-h2-coordinator, in den Panels als Submodul). Version: ZB_H2_FW in
// include/zb_link.h, Protokoll siehe README.md.
//
// Grundgeruest: Zigbee-Koordinator (Espressif-Zigbee-Stack), Anlernen auf Befehl, Abfrage neuer Geraete
// (Endpunkte, Cluster, Hersteller/Modell), Binden + Melden fuer Standard-Cluster, Weitergabe aller Attribut-
// Meldungen und Befehle an Geraete. Verbindung zum Panel: JSON-Zeilen ueber UART, Protokoll siehe src/zb_link.h.
// Dieselben Befehle gehen auch ueber die USB-Buchse des Moduls (zum Testen, z. B. {"c":"info"}).
//
// Spaeter (Plan 2026-11-17): Treiber im Modul (Umrechnung wie Zigbee2MQTT, Ausgabe im Zigbee2MQTT-Format).
#include <sdkconfig.h>   // CONFIG_IDF_TARGET_* – nur im H2-Build wird diese Datei uebersetzt (sonst leer)
#if defined(CONFIG_IDF_TARGET_ESP32H2) && defined(ZIGBEE_MODE_ZCZR)

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_zigbee_core.h"
extern "C" {
#include "zboss_api.h"   // Rohdaten-Rueckruf: ZCL-Kopf aus dem Puffer lesen (C-Bibliothek ohne eigenes extern "C")
}
#include "zb_drivers.h"
#include "zb_link.h"

#ifndef ZB_H2_TX
#define ZB_H2_TX 24   // Modul "U1TXD" -> P4 GPIO 28 (vermutet, siehe zb_link.h)
#endif
#ifndef ZB_H2_RX
#define ZB_H2_RX 23   // Modul "U1RXD" <- P4 GPIO 27
#endif
#ifndef ZB_H2_LED
#define ZB_H2_LED 25   // blaue LED "USER" auf dem Modul
#endif

namespace {

constexpr uint8_t COORD_EP = 1;
HardwareSerial &Link = Serial1;
SemaphoreHandle_t s_out_mx = nullptr;

volatile bool s_ready = false;
volatile uint8_t s_open = 0;     // Anlernen offen (Sekunden laut Stack)
uint32_t s_open_until = 0;       // millis()

// ---------------------------------------------------------------- Geraete
struct Ep {
  uint8_t ep = 0;
  uint16_t prof = 0, dev = 0;
  std::vector<uint16_t> in, out;
};
struct Dev {
  uint8_t ieee[8] = {0};
  uint16_t nwk = 0xFFFF;
  std::string mf, model;   // so meldet sich das Geraet (Basic 0x0004 / 0x0005)
  std::string zv, zm;      // Hersteller/Modell laut Treiberliste (leer = kein Treiber gefunden)
  std::string name;        // eigener Name ("Bewegung Flur"), leer = keiner
  std::vector<Ep> eps;
  bool done = false;
  uint32_t rec = 0;        // Definition in der Treiberliste (0 = keine)
  uint16_t occ_timeout = 0;   // Bewegung nach … s zuruecksetzen (0 = aus, wie occupancy_timeout bei Zigbee2MQTT)
  int16_t poll_s = -1;        // Messwerte abfragen alle … s (0 = aus, -1 = Vorgabe s_poll_s), wie
                              // measurement_poll_interval bei Zigbee2MQTT
  uint32_t occ_until = 0;
  std::string occ_prop;
  std::vector<std::pair<std::string, std::string>> last;   // letzte Werte (Name -> JSON), fuer "config"
  bool tuya_btn = false;   // Tuya-Taster: sendet nach 0xFD noch Ein/Aus hinterher – das wird ignoriert
  // Funk (nur im RAM): wann zuletzt gehoert, Guete der letzten Nachricht, Abfragen ohne Antwort
  uint32_t seen_ms = 0, meter_ms = 0, poll_ms = 0, ping_ms = 0;
  uint8_t lqi = 0, ping_miss = 0, poll_miss = 0;
  int8_t rssi = 0;
  uint32_t rssi_ms = 0;   // wann rssi zuletzt aus der Nachbartabelle kam (0 = nie)
  bool heard = false;
};

// ---------------------------------------------------------------- Treiberliste (Bereich "zbdrv", zb_drivers.h)
const uint8_t *s_drv = nullptr;   // in den Speicher eingeblendet
// Bluetooth-Programm im zweiten Programmbereich (ota_1, Projekt h2-bt) – Komplett-Datei "H2-Funkmodul" enthaelt beide.
// nullptr = keins da (alte Speicheraufteilung oder Bereich leer)
const esp_partition_t *bt_app() {
  static int8_t known = -1;
  static const esp_partition_t *p = nullptr;
  if (known < 0) {
    known = 0;
    const esp_partition_t *q =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
    esp_app_desc_t d;
    if (q && esp_ota_get_partition_description(q, &d) == ESP_OK && !strcmp(d.project_name, "soc-h2-bt")) {
      p = q;
      known = 1;
    }
  }
  return p;
}

ZbdHeader s_drvh = {};
bool s_drv_ok = false;
const char *s_drv_err = "noch nicht geprueft";

void drivers_open() {
  const esp_partition_t *p =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "zbdrv");
  if (!p) {
    s_drv_err = "Bereich zbdrv fehlt (alte Speicheraufteilung – Modul komplett neu aufspielen)";
    return;
  }
  if (esp_partition_read(p, 0, &s_drvh, sizeof(s_drvh)) != ESP_OK) {
    s_drv_err = "Bereich zbdrv nicht lesbar";
    return;
  }
  if (memcmp(s_drvh.magic, ZBD_MAGIC, 4)) {
    s_drv_err = "leer – Treiberliste noch nicht aufgespielt (zb_drivers.bin nach 0x1F0000)";
    return;
  }
  if (s_drvh.format != ZBD_FORMAT) {
    s_drv_err = "Treiberliste hat ein anderes Format – passende zb_drivers.bin aufspielen";
    return;
  }
  if (s_drvh.total > p->size || s_drvh.total < ZBD_HEADER_SIZE || s_drvh.str_off > s_drvh.total ||
      s_drvh.index_off + 12ULL * s_drvh.index_n > s_drvh.total) {
    s_drv_err = "Treiberliste beschaedigt";
    return;
  }
  const void *m;
  esp_partition_mmap_handle_t h;
  if (esp_partition_mmap(p, 0, s_drvh.total, ESP_PARTITION_MMAP_DATA, &m, &h) != ESP_OK) {
    s_drv_err = "Treiberliste laesst sich nicht einblenden";
    return;
  }
  const uint8_t *b = (const uint8_t *)m;
  if (esp_rom_crc32_le(0, b + ZBD_HEADER_SIZE, s_drvh.total - ZBD_HEADER_SIZE) != s_drvh.crc) {
    s_drv_err = "Pruefsumme der Treiberliste falsch";
    esp_partition_munmap(h);
    return;
  }
  s_drv = b;
  s_drv_ok = true;
  s_drv_err = "";
}

const char *drv_str(uint32_t off) {
  if (!s_drv || off == ZBD_NONE) return nullptr;
  uint32_t a = s_drvh.str_off + off;
  return a < s_drvh.total ? (const char *)s_drv + a : nullptr;
}

// Definition zu Hersteller/Modell suchen (Abstand ab Dateianfang, 0 = keine)
uint32_t drv_find(const char *mf, const char *model) {
  if (!s_drv_ok || !model || !*model) return 0;
  uint32_t hm = zbd_hash(model), hf = (mf && *mf) ? zbd_hash(mf) : 0;
  auto at = [](uint32_t i) {
    ZbdIndex x;
    memcpy(&x, s_drv + s_drvh.index_off + 12 * i, sizeof(x));
    return x;
  };
  uint32_t lo = 0, hi = s_drvh.index_n;
  while (lo < hi) {   // erster Eintrag mit h_model >= hm
    uint32_t mid = (lo + hi) / 2;
    if (at(mid).h_model < hm) lo = mid + 1;
    else hi = mid;
  }
  uint32_t any = 0;
  for (uint32_t i = lo; i < s_drvh.index_n; i++) {
    ZbdIndex x = at(i);
    if (x.h_model != hm) break;
    if (hf && x.h_mf == hf) return x.rec;   // Modell und Hersteller passen (Tuya: gleiches Modell, viele Hersteller)
    if (!x.h_mf && !any) any = x.rec;
  }
  return any;
}

void send_drv(const char *ieee, uint32_t rec);
std::vector<Dev> s_devs;   // nur im Stack-Task oder unter esp_zb_lock

std::string ieee_str(const uint8_t *ieee) {   // "0x00124b0012345678" (wie Zigbee2MQTT, hoechstes Byte zuerst)
  char b[19];
  snprintf(b, sizeof(b), "0x%02x%02x%02x%02x%02x%02x%02x%02x", ieee[7], ieee[6], ieee[5], ieee[4], ieee[3], ieee[2],
           ieee[1], ieee[0]);
  return b;
}
bool ieee_parse(const char *s, uint8_t *out) {
  if (!s) return false;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
  if (strlen(s) != 16) return false;
  for (int i = 0; i < 8; i++) {
    char t[3] = {s[i * 2], s[i * 2 + 1], 0};
    char *e;
    long v = strtol(t, &e, 16);
    if (*e) return false;
    out[7 - i] = (uint8_t)v;
  }
  return true;
}
Dev *find_ieee(const uint8_t *ieee) {
  for (auto &d : s_devs)
    if (!memcmp(d.ieee, ieee, 8)) return &d;
  return nullptr;
}
Dev *find_nwk(uint16_t nwk) {
  for (auto &d : s_devs)
    if (d.nwk == nwk) return &d;
  return nullptr;
}

// ---------------------------------------------------------------- Ausgabe (UART zum Panel + USB)
void send(JsonDocument &d) {
  String s;
  serializeJson(d, s);
  s += '\n';
  if (s_out_mx) xSemaphoreTake(s_out_mx, portMAX_DELAY);
  Link.print(s);   // UART zum Panel: grosser Sendepuffer, der Zigbee-Task wartet nicht
  // USB nur, wenn dort jemand liest – sonst wuerde jede Ausgabe bis zur Zeitgrenze warten und den Zigbee-Task bremsen
  if (Serial && Serial.availableForWrite() >= (int)s.length()) Serial.print(s);
  if (s_out_mx) xSemaphoreGive(s_out_mx);
}
void send_msg(const char *t, const char *fmt, ...) {
  char m[160];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(m, sizeof(m), fmt, ap);
  va_end(ap);
  JsonDocument d;
  d["t"] = t;
  d["m"] = m;
  send(d);
}
#define LOGZ(...) send_msg("log", __VA_ARGS__)

void dev_json(JsonObject o, const Dev &d) {
  o["ieee"] = ieee_str(d.ieee);
  o["nwk"] = d.nwk;
  o["mf"] = d.mf;
  o["model"] = d.model;
  if (!d.name.empty()) o["name"] = d.name;
  if (!d.zm.empty()) {
    o["zv"] = d.zv;   // Hersteller/Modell laut Treiberliste
    o["zm"] = d.zm;
  }
  o["done"] = d.done;
  if (d.occ_timeout) o["ot"] = d.occ_timeout;
  if (d.poll_s >= 0) o["pi"] = d.poll_s;
  JsonArray eps = o["eps"].to<JsonArray>();
  for (auto &e : d.eps) {
    JsonObject x = eps.add<JsonObject>();
    x["ep"] = e.ep;
    x["prof"] = e.prof;
    x["dev"] = e.dev;
    JsonArray in = x["in"].to<JsonArray>();
    for (uint16_t c : e.in) in.add(c);
    JsonArray out = x["out"].to<JsonArray>();
    for (uint16_t c : e.out) out.add(c);
  }
}
void send_dev(const Dev &d) {
  JsonDocument j;
  j["t"] = "dev";
  dev_json(j.to<JsonObject>(), d);
  j["t"] = "dev";
  send(j);
}

// Treiber einer Definition ans Panel: Hersteller, Modell, Beschreibung und die Liste der Werte
void send_drv(const char *ieee, uint32_t rec) {
  JsonDocument j;
  j["t"] = "drv";
  if (ieee) j["ieee"] = ieee;
  j["found"] = rec != 0;
  if (rec && rec + sizeof(ZbdRecord) <= s_drvh.total) {
    ZbdRecord r;
    memcpy(&r, s_drv + rec, sizeof(r));
    if (const char *t = drv_str(r.vendor)) j["vendor"] = t;
    if (const char *t = drv_str(r.model)) j["model"] = t;
    if (const char *t = drv_str(r.description)) j["desc"] = t;
    j["flags"] = r.flags;
    j["dps"] = r.n_dps;
    JsonArray fz = j["fz"].to<JsonArray>();
    uint32_t p = r.fz_off;
    for (int i = 0; r.fz_off != ZBD_NONE && i < r.n_fz && p + 4 <= s_drvh.total; i++, p += 4) {
      uint32_t o;
      memcpy(&o, s_drv + p, 4);
      if (const char *t = drv_str(o)) fz.add(t);
    }
    JsonArray ex = j["exp"].to<JsonArray>();
    p = r.exp_off;
    for (int i = 0; r.exp_off != ZBD_NONE && i < r.n_exposes && p + sizeof(ZbdExpose) <= s_drvh.total; i++) {
      ZbdExpose e;
      memcpy(&e, s_drv + p, sizeof(e));
      p += sizeof(e) + 4 * e.n_values;
      JsonArray x = ex.add<JsonArray>();
      x.add(drv_str(e.property) ? drv_str(e.property) : "");
      x.add(e.type);
      x.add(drv_str(e.unit) ? drv_str(e.unit) : "");
      x.add(e.access);
      x.add(e.group);
      if (const char *t = drv_str(e.endpoint)) x.add(t);
    }
  }
  send(j);
}

// ---------------------------------------------------------------- Speichern (NVS "zbh2")
// Flash-Schreiben haelt den Prozessor (und damit den Funkempfang) kurz an. Deshalb: nicht im Zigbee-Task, erst kurz
// nach der Aenderung (mehrere Aenderungen = ein Schreibvorgang) und nur die Eintraege, die sich geaendert haben.
volatile uint32_t s_save_due = 0;   // millis(), 0 = nichts zu speichern
void save_devs() {
  uint32_t t = millis() + 1500;
  s_save_due = t ? t : 1;
}
// Aufruf aus loop() (bzw. vor dem Zuruecksetzen); "lines" = Geraete als JSON, unter esp_zb_lock erzeugt
void store_devs(const std::vector<String> &lines) {
  Preferences p;
  if (!p.begin("zbh2", false)) return;
  uint8_t old_n = p.getUChar("n", 0);
  char k[6];
  for (size_t i = 0; i < lines.size(); i++) {
    snprintf(k, sizeof(k), "d%u", (unsigned)i);
    if (p.getString(k, "") != lines[i]) p.putString(k, lines[i]);
  }
  for (size_t i = lines.size(); i < old_n; i++) {
    snprintf(k, sizeof(k), "d%u", (unsigned)i);
    p.remove(k);
  }
  if (old_n != lines.size()) p.putUChar("n", (uint8_t)lines.size());
  p.end();
}
std::vector<String> devs_lines() {   // nur unter esp_zb_lock
  std::vector<String> v;
  for (auto &d : s_devs) {
    JsonDocument j;
    dev_json(j.to<JsonObject>(), d);
    String t;
    serializeJson(j, t);
    v.push_back(t);
  }
  return v;
}

// ---------------------------------------------------------------- Einstellungen des Moduls (NVS "zbh2c")
int8_t s_txp = 127;        // Sendeleistung in dBm, 127 = Vorgabe des Stacks
uint16_t s_poll_s = 60;    // Messwerte (Leistung, Zaehler) so oft abfragen, wenn das Geraet nicht selbst meldet; 0 = aus
uint8_t s_ch_want = 0;     // gewuenschter Kanal 11..26 (0 = der Stack sucht selbst); gilt beim Bilden eines neuen Netzes
void cfg_load() {
  Preferences p;
  if (!p.begin("zbh2c", true)) return;
  s_txp = p.getChar("txp", 127);
  s_poll_s = p.getUShort("poll", 60);
  s_ch_want = p.getUChar("chw", 0);
  if (s_ch_want && (s_ch_want < 11 || s_ch_want > 26)) s_ch_want = 0;
  p.end();
}
void cfg_save() {
  Preferences p;
  if (!p.begin("zbh2c", false)) return;
  p.putChar("txp", s_txp);
  p.putUShort("poll", s_poll_s);
  p.putUChar("chw", s_ch_want);
  p.end();
}
// Kanalwechsel: Mgmt_NWK_Update (0xFE). Der Koordinator uebernimmt den Kanal aus seiner eigenen Rundsendung nicht und
// vergisst ihn beim Neustart (esp-zigbee-sdk Issue 836) – deshalb zusaetzlich an sich selbst (0x0000) und nach jedem
// Start pruefen (chan_tick). Nur im Zigbee-Task bzw. unter esp_zb_lock.
void chan_req(uint8_t ch, uint16_t dst) {
  esp_zb_zdo_mgmt_nwk_update_req_param_t u = {};
  u.scan_channels = 1UL << ch;
  u.scan_duration = 0xFE;   // = Kanalwechsel
  u.dst_addr = dst;
  esp_zb_zdo_mgmt_nwk_update_req(&u, [](const esp_zb_zdo_mgmt_update_notify_t *, void *) {}, nullptr);
}
uint32_t s_chan_try_ms = 0;
uint8_t s_chan_tries = 0;
void chan_tick() {   // alle 5 s aus loop()
  if (!s_ch_want || esp_zb_get_current_channel() == s_ch_want) {
    s_chan_tries = 0;
    return;
  }
  if (s_chan_tries >= 5 || (s_chan_try_ms && millis() - s_chan_try_ms < 20000)) return;
  s_chan_try_ms = millis();
  s_chan_tries++;
  chan_req(s_ch_want, 0x0000);
}

// Vorgabe des Stacks beim ersten Aufruf merken (vorher setzt niemand die Leistung), damit "Automatisch" ohne
// Neustart zurueckgeht
int8_t s_txp_def = 127;
void txp_apply() {
  if (s_txp_def == 127) esp_zb_get_tx_power(&s_txp_def);
  if (s_txp != 127) esp_zb_set_tx_power(s_txp);
  else if (s_txp_def != 127) esp_zb_set_tx_power(s_txp_def);
}

// ---------------------------------------------------------------- Funk-Diagnose
uint32_t s_tx_fail = 0, s_nwk_err = 0, s_unavail = 0;   // Zaehler seit dem Start (Befehl "info")

// Taub-Waechter (siehe deaf_tick): zuletzt etwas empfangen, Neustarts in Folge ohne Erfolg (NVS "zbh2c"/"wdn")
uint32_t s_alive_ms = 0;
uint8_t s_wd_n = 0;
volatile bool s_wd_ok = false;   // nach einem Waechter-Neustart wieder etwas gehoert -> Zaehler in loop() loeschen
bool s_wd_said = false;
void wd_store(uint8_t n) {
  s_wd_n = n;
  Preferences p;
  if (!p.begin("zbh2c", false)) return;
  p.putUChar("wdn", n);
  p.end();
}

bool nb_find(uint16_t nwk, esp_zb_nwk_neighbor_info_t &out) {   // Eintrag der Nachbartabelle (nur direkte Nachbarn)
  esp_zb_nwk_info_iterator_t it = ESP_ZB_NWK_INFO_ITERATOR_INIT;
  while (esp_zb_nwk_get_next_neighbor(&it, &out) == ESP_OK)
    if (out.short_addr == nwk) return true;
  return false;
}
bool mains_dev(const Dev &d);
// Nachricht von einem Geraet empfangen: Zeitpunkt und Funkguete merken
void heard(uint16_t nwk, uint16_t cl) {
  uint32_t now = millis();
  Dev *d = find_nwk(nwk);
  if (!d) return;
  // Taub-Waechter: nur Netzgeraete zaehlen. Batteriegeraete (Bewegungsmelder) funken oft und kommen auch bei fast
  // taubem Empfaenger noch durch – gemessen 2026-12-07: Melder gehoert, keine Dose und keine Lampe mehr.
  if (mains_dev(*d)) {
    s_alive_ms = now;
    if (s_wd_n) s_wd_ok = true;
  }
  d->seen_ms = now;
  d->heard = true;
  if (d->ping_miss >= 3) send_msg("log", "%s antwortet wieder", ieee_str(d->ieee).c_str());
  d->ping_miss = 0;
  d->poll_miss = 0;
  if (cl == 0x0B04 || cl == 0x0702) d->meter_ms = now;
  esp_zb_nwk_neighbor_info_t nb;
  if (nb_find(nwk, nb)) {
    d->lqi = nb.lqi;
    d->rssi = nb.rssi;
    if (nb.rssi != 127) d->rssi_ms = now;   // 127 = der Stack hat noch keinen Wert
  }
}

// ---------------------------------------------------------------- Anfragen nacheinander (statt als Schwall)
// Binden, Melden einrichten, Zustaende lesen: eine Anfrage alle STEP_MS – einfache Geraete (Tuya) verschlucken sonst
// einen Teil, und der Puffer des Stacks laeuft nicht voll. Nur im Zigbee-Task bzw. unter esp_zb_lock benutzen.
constexpr uint32_t STEP_MS = 250;
std::deque<std::function<void()>> s_steps;
bool s_steps_run = false;
void step_alarm(uint8_t) {
  if (s_steps.empty()) {
    s_steps_run = false;
    return;
  }
  std::function<void()> f = std::move(s_steps.front());
  s_steps.pop_front();
  f();
  if (s_steps.empty()) s_steps_run = false;
  else esp_zb_scheduler_alarm(step_alarm, 0, STEP_MS);
}
void step_add(std::function<void()> f) {
  if (s_steps.size() >= 160) return;   // Schutz: nie unbegrenzt wachsen
  s_steps.push_back(std::move(f));
  if (!s_steps_run) {
    s_steps_run = true;
    esp_zb_scheduler_alarm(step_alarm, 0, STEP_MS);
  }
}

// ---------------------------------------------------------------- Schalten geordnet
// Hoert das Modul die Bestaetigung eines Geraets nicht, wiederholt der Stack den Befehl sekundenlang. Folgt in der Zeit
// ein zweiter Befehl, kommen beide verspaetet und in falscher Reihenfolge an (gemessen: EIN vom Anfang trifft nach dem
// spaeteren AUS ein). Deshalb je Geraet/Endpunkt: ein Befehl zur Zeit, waehrenddessen zaehlt nur der LETZTE Wunsch,
// bei Fehler bis zu drei Wiederholungen (nicht bei "Umschalten" – das waere doppelt). Wie Zigbee2MQTT (zigbee-herdsman):
// nach dem zweiten Fehlschlag die Netzadresse neu erfragen – nach langer Pause oder schlechtem Empfang hat sich ein
// Geraet oft neu angemeldet, und der Stack sucht dabei den Weg neu. Nur im Zigbee-Task bzw. unter esp_zb_lock benutzen.
bool s_diag = false;   // {"c":"diag","on":true} meldet jede eingehende Zigbee-Nachricht (Fehlersuche)
struct SwJob {
  uint8_t ieee[8] = {0};
  bool has_ieee = false;
  uint16_t nwk = 0;
  uint8_t ep = 0, cmd = 0, tsn = 0, tries = 0;
  int8_t next = -1;          // naechster Wunsch (-1 = keiner)
  bool busy = false, wait = false;
  uint32_t sent_ms = 0, due_ms = 0;
};
constexpr uint32_t SW_TIMEOUT_MS = 3000;   // keine Rueckmeldung vom Stack: als erledigt ansehen
std::vector<SwJob> s_sw;
void sw_alarm(uint8_t i);
void sw_lookup(uint8_t i);
void sw_send(uint8_t i) {
  SwJob &j = s_sw[i];
  esp_zb_zcl_on_off_cmd_t o = {};
  o.zcl_basic_cmd.dst_addr_u.addr_short = j.nwk;
  o.zcl_basic_cmd.dst_endpoint = j.ep;
  o.zcl_basic_cmd.src_endpoint = COORD_EP;
  o.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
  o.on_off_cmd_id = j.cmd;
  j.tsn = esp_zb_zcl_on_off_cmd_req(&o);
  j.busy = true;
  j.wait = false;
  j.sent_ms = millis();
  esp_zb_scheduler_alarm(sw_alarm, i, SW_TIMEOUT_MS);
}
void sw_finish(uint8_t i, bool ok) {
  SwJob &j = s_sw[i];
  if (s_diag) LOGZ("Schalten 0x%04x: Befehl %u %s nach %u ms%s", j.nwk, j.cmd, ok ? "gesendet" : "NICHT bestaetigt",
                   (unsigned)(millis() - j.sent_ms), j.next >= 0 ? ", neuer Wunsch wartet" : "");
  uint32_t delay_ms = 0;
  if (j.next >= 0) {   // inzwischen neu geschaltet: der neue Wunsch ersetzt den alten (auch nach einem Fehler)
    j.cmd = (uint8_t)j.next;
    j.next = -1;
    j.tries = 0;
    delay_ms = 80;
  } else if (!ok && j.cmd != 0x02 && j.tries < 3) {
    j.tries++;
    if (j.tries == 2 && j.has_ieee) {
      sw_lookup(i);
      return;
    }
    delay_ms = j.tries == 1 ? 400 : 1000;
  } else {
    j.busy = false;
    if (!ok) LOGZ("Schalten: 0x%04x hat den Befehl nicht bestaetigt (%u Versuche)", j.nwk, j.tries + 1);
    return;
  }
  j.wait = true;
  j.due_ms = millis() + delay_ms;
  esp_zb_scheduler_alarm(sw_alarm, i, delay_ms);
}
void sw_alarm(uint8_t i) {
  if (i >= s_sw.size() || !s_sw[i].busy) return;
  SwJob &j = s_sw[i];
  if (j.wait) {
    if ((int32_t)(millis() - j.due_ms) >= 0) {
      if (j.next >= 0) {   // waehrend der Wartezeit neu geschaltet: gleich den neuen Wunsch senden
        j.cmd = (uint8_t)j.next;
        j.next = -1;
        j.tries = 0;
      }
      sw_send(i);
    }
  } else if (millis() - j.sent_ms >= SW_TIMEOUT_MS - 50) {
    sw_finish(i, true);   // der Stack hat nichts gemeldet
  }
}
// Netzadresse neu erfragen (Rundruf an alle Geraete, die dauernd empfangen), danach sofort erneut senden;
// ohne Antwort nach 2 s trotzdem erneut versuchen
void sw_lookup(uint8_t i) {
  SwJob &j = s_sw[i];
  j.wait = true;
  j.due_ms = millis() + 2000;
  esp_zb_scheduler_alarm(sw_alarm, i, 2000);
  esp_zb_zdo_nwk_addr_req_param_t r = {};
  r.dst_nwk_addr = 0xFFFD;
  memcpy(r.ieee_addr_of_interest, j.ieee, 8);
  r.request_type = 0;
  r.start_index = 0;
  esp_zb_zdo_nwk_addr_req(
      &r,
      [](esp_zb_zdp_status_t st, esp_zb_zdo_nwk_addr_rsp_t *rsp, void *ctx) {
        uint8_t i = (uint8_t)(uintptr_t)ctx;
        if (st != ESP_ZB_ZDP_STATUS_SUCCESS || !rsp || i >= s_sw.size()) return;
        SwJob &j = s_sw[i];
        if (!j.busy || !j.wait || !j.has_ieee || memcmp(j.ieee, rsp->ieee_addr, 8)) return;
        if (rsp->nwk_addr != j.nwk) {
          LOGZ("Schalten: %s hat eine neue Netzadresse 0x%04x (vorher 0x%04x)", ieee_str(j.ieee).c_str(), rsp->nwk_addr,
               j.nwk);
          j.nwk = rsp->nwk_addr;
          if (Dev *d = find_ieee(j.ieee)) {
            d->nwk = rsp->nwk_addr;
            save_devs();
          }
        }
        j.due_ms = millis();
        sw_alarm(i);   // jetzt senden (der 2-s-Zeitgeber findet danach nichts mehr zu tun)
      },
      (void *)(uintptr_t)i);
}
// Rueckmeldung des Stacks zu einem gesendeten Befehl (send_status_cb)
void sw_status(uint16_t nwk, uint8_t tsn, bool ok) {
  for (size_t i = 0; i < s_sw.size(); i++)
    if (s_sw[i].busy && !s_sw[i].wait && s_sw[i].nwk == nwk && s_sw[i].tsn == tsn) {
      sw_finish((uint8_t)i, ok);
      return;
    }
}
// cmd: 0 = Aus, 1 = Ein, 2 = Umschalten
void switch_req(uint16_t nwk, uint8_t ep, uint8_t cmd) {
  int slot = -1;
  for (size_t i = 0; i < s_sw.size(); i++) {
    if (s_sw[i].nwk == nwk && s_sw[i].ep == ep) {
      if (s_sw[i].busy) {
        s_sw[i].next = (int8_t)cmd;   // laeuft noch: nur der letzte Wunsch zaehlt
        return;
      }
      slot = (int)i;
      break;
    }
    if (!s_sw[i].busy && slot < 0) slot = (int)i;
  }
  if (slot < 0 || (s_sw[slot].nwk != nwk || s_sw[slot].ep != ep)) {
    if (s_sw.size() < 32) {
      s_sw.emplace_back();
      slot = (int)s_sw.size() - 1;
    }
    if (slot < 0) return;   // 32 Geraete gleichzeitig am Schalten – kommt nicht vor
  }
  SwJob &j = s_sw[slot];
  Dev *d = find_nwk(nwk);
  j.has_ieee = d != nullptr;
  if (d) memcpy(j.ieee, d->ieee, 8);
  j.nwk = nwk;
  j.ep = ep;
  j.cmd = cmd;
  j.tries = 0;
  j.next = -1;
  sw_send((uint8_t)slot);
}

void load_devs() {
  Preferences p;
  if (!p.begin("zbh2", true)) return;
  uint8_t n = p.getUChar("n", 0);
  for (uint8_t i = 0; i < n && i < ZB_MAX_DEVICES; i++) {
    char k[6];
    snprintf(k, sizeof(k), "d%u", (unsigned)i);
    JsonDocument j;
    if (deserializeJson(j, p.getString(k, ""))) continue;
    Dev d;
    if (!ieee_parse(j["ieee"] | "", d.ieee)) continue;
    d.nwk = j["nwk"] | 0xFFFF;
    d.mf = (const char *)(j["mf"] | "");
    d.model = (const char *)(j["model"] | "");
    d.name = (const char *)(j["name"] | "");
    d.zv = (const char *)(j["zv"] | "");
    d.zm = (const char *)(j["zm"] | "");
    d.done = j["done"] | false;
    d.occ_timeout = j["ot"] | 0;
    d.poll_s = j["pi"] | -1;
    for (JsonObject x : j["eps"].as<JsonArray>()) {
      Ep e;
      e.ep = x["ep"] | 0;
      e.prof = x["prof"] | 0;
      e.dev = x["dev"] | 0;
      for (uint16_t c : x["in"].as<JsonArray>()) e.in.push_back(c);
      for (uint16_t c : x["out"].as<JsonArray>()) e.out.push_back(c);
      d.eps.push_back(e);
    }
    d.rec = drv_find(d.mf.c_str(), d.model.c_str());   // Treiberliste ist schon geladen (setup)
    d.seen_ms = d.ping_ms = millis();
    s_devs.push_back(d);
  }
  p.end();
}

#include "zb_conv.inc"   // Umrechnung wie Zigbee2MQTT (Standard-Cluster, Tuya, IAS, Einstellen)

// ---------------------------------------------------------------- Attributwerte -> JSON
void put_value(JsonObject o, const esp_zb_zcl_attribute_t &a) {
  uint8_t type = (uint8_t)a.data.type;
  o["type"] = type;
  const uint8_t *p = (const uint8_t *)a.data.value;
  if (!p) {
    o["v"] = nullptr;
    return;
  }
  auto le = [&](int n) {
    uint32_t v = 0;
    for (int i = n - 1; i >= 0; i--) v = (v << 8) | p[i];
    return v;
  };
  auto hex = [&](const uint8_t *q, int n) {
    std::string s;
    char b[3];
    for (int i = 0; i < n; i++) {
      snprintf(b, sizeof(b), "%02x", q[i]);
      s += b;
    }
    return s;
  };
  switch (type) {
    case 0x10: o["v"] = p[0] != 0; break;                                    // bool
    case 0x08: case 0x18: case 0x20: case 0x30: o["v"] = p[0]; break;        // 8 Bit, Bitmap, uint8, enum8
    case 0x09: case 0x19: case 0x21: case 0x31: o["v"] = le(2); break;       // 16 Bit, Bitmap, uint16, enum16
    case 0x22: o["v"] = le(3); break;                                         // uint24
    case 0x0b: case 0x1b: case 0x23: o["v"] = le(4); break;                   // 32 Bit, Bitmap, uint32
    case 0x28: o["v"] = (int8_t)p[0]; break;                                  // int8
    case 0x29: o["v"] = (int16_t)le(2); break;                                // int16
    case 0x2a: { int32_t v = le(3); if (v & 0x800000) v |= 0xFF000000; o["v"] = v; } break;   // int24
    case 0x2b: o["v"] = (int32_t)le(4); break;                                // int32
    case 0x39: { float f; memcpy(&f, p, 4); o["v"] = f; } break;              // float
    case 0x42: o["v"] = std::string((const char *)p + 1, p[0]); break;        // Text (Laenge vorn)
    case 0x41: o["v"] = hex(p + 1, p[0]); break;                              // Bytefolge
    default: o["v"] = hex(p, a.data.size); break;
  }
}
void send_attr(uint16_t nwk, uint8_t ep, uint16_t cl, const esp_zb_zcl_attribute_t &a) {
  Dev *d = find_nwk(nwk);
  {   // bekannte Werte als benannte Zustandsmeldung, sonst roh als "attr"
    JsonDocument st;
    st["t"] = "state";
    if (d) st["ieee"] = ieee_str(d->ieee);
    JsonObject p = st["p"].to<JsonObject>();
    if (d && conv_attr(d, ep, cl, a, p)) {
      if (p.size()) send_state(d, st);
      return;
    }
  }
  JsonDocument j;
  j["t"] = "attr";
  uint8_t ieee[8];
  if (d) j["ieee"] = ieee_str(d->ieee);
  else if (esp_zb_ieee_address_by_short(nwk, ieee) == ESP_OK) j["ieee"] = ieee_str(ieee);
  j["nwk"] = nwk;
  j["ep"] = ep;
  j["cl"] = cl;
  j["at"] = a.id;
  put_value(j.as<JsonObject>(), a);
  send(j);
  // Hersteller/Modell aus der Abfrage (Basic-Cluster) gleich merken
  if (d && cl == 0x0000 && (a.id == 0x0004 || a.id == 0x0005) && a.data.value && (uint8_t)a.data.type == 0x42) {
    const uint8_t *p = (const uint8_t *)a.data.value;
    (a.id == 0x0004 ? d->mf : d->model) = std::string((const char *)p + 1, p[0]);
  }
}

// ---------------------------------------------------------------- Abfrage neuer Geraete (Interview)
struct Job {
  uint8_t ieee[8];
  uint16_t nwk;
};
std::deque<Job> s_jobs;
bool s_busy = false;
uint8_t s_gen = 0;   // Zaehler, damit verspaetete Zeitgeber alte Abfragen nicht beenden
Job s_cur;
std::vector<uint8_t> s_cur_eps;
size_t s_cur_i = 0;

void start_next();
void finish_job(uint8_t gen);

struct Rep {
  uint16_t cl, at;
  uint8_t type;
  uint16_t min, max;
  uint32_t change;
};
void do_bind(const uint8_t *ieee, uint16_t nwk, uint8_t ep, uint16_t cl) {
  esp_zb_ieee_addr_t me;
  esp_zb_get_long_address(me);
  esp_zb_zdo_bind_req_param_t b = {};
  memcpy(b.src_address, ieee, 8);
  b.src_endp = ep;
  b.cluster_id = cl;
  b.dst_addr_mode = ESP_ZB_ZDO_BIND_DST_ADDR_MODE_64_BIT_EXTENDED;
  memcpy(b.dst_address_u.addr_long, me, 8);
  b.dst_endp = COORD_EP;
  b.req_dst_addr = nwk;
  esp_zb_zdo_device_bind_req(
      &b,
      [](esp_zb_zdp_status_t st, void *ctx) {   // ohne Bindung meldet das Geraet spaeter nichts von selbst
        uint32_t x = (uint32_t)(uintptr_t)ctx;
        if (st != ESP_ZB_ZDP_STATUS_SUCCESS)
          LOGZ("Binden fehlgeschlagen: 0x%04x Cluster 0x%04x (Status 0x%02x) – \"setup\" wiederholt es", (unsigned)(x >> 16),
               (unsigned)(x & 0xFFFF), (unsigned)st);
      },
      (void *)(uintptr_t)(((uint32_t)nwk << 16) | cl));
}
void do_report(uint16_t nwk, uint8_t ep, const Rep &r) {
  uint32_t change = r.change;
  esp_zb_zcl_config_report_record_t rec = {};
  rec.direction = ESP_ZB_ZCL_REPORT_DIRECTION_SEND;
  rec.attributeID = r.at;
  rec.attrType = r.type;
  rec.min_interval = r.min;
  rec.max_interval = r.max;
  rec.reportable_change = &change;
  esp_zb_zcl_config_report_cmd_t c = {};
  c.zcl_basic_cmd.dst_addr_u.addr_short = nwk;
  c.zcl_basic_cmd.dst_endpoint = ep;
  c.zcl_basic_cmd.src_endpoint = COORD_EP;
  c.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
  c.clusterID = r.cl;
  c.record_number = 1;
  c.record_field = &rec;
  esp_zb_zcl_config_report_cmd_req(&c);
}
void do_read(uint16_t nwk, uint8_t ep, uint16_t cl, uint16_t *at, uint8_t n) {   // "at" muss bestehen bleiben (static)
  esp_zb_zcl_read_attr_cmd_t r = {};
  r.zcl_basic_cmd.dst_addr_u.addr_short = nwk;
  r.zcl_basic_cmd.dst_endpoint = ep;
  r.zcl_basic_cmd.src_endpoint = COORD_EP;
  r.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
  r.clusterID = cl;
  r.attr_number = n;
  r.attr_field = at;
  esp_zb_zcl_read_attr_cmd_req(&r);
}

// Standard-Cluster an den Koordinator binden und Meldungen einrichten – als einzelne Schritte nacheinander
void bind_and_report(const Dev &d) {
  static const Rep REPS[] = {
      {0x0006, 0x0000, 0x10, 0, 600, 0},       // Ein/Aus
      {0x0008, 0x0000, 0x20, 1, 600, 1},       // Helligkeit
      {0x0402, 0x0000, 0x29, 10, 600, 10},     // Temperatur 0,01 °C
      {0x0405, 0x0000, 0x21, 10, 600, 50},     // Feuchte 0,01 %
      {0x0001, 0x0021, 0x20, 3600, 21600, 2},  // Batterie 0,5 %
      {0x0102, 0x0008, 0x20, 1, 600, 1},       // Rollo: Position %
      {0x0201, 0x0000, 0x29, 10, 600, 10},     // Thermostat: Ist-Temperatur 0,01 °C
      {0x0201, 0x0012, 0x29, 1, 600, 10},      // Thermostat: Sollwert
      {0x0201, 0x001C, 0x30, 1, 600, 0},       // Thermostat: Betriebsart
      {0x0201, 0x0029, 0x19, 1, 600, 0},       // Thermostat: heizt/kuehlt gerade
      {0x0101, 0x0000, 0x30, 0, 600, 0},       // Schloss: verriegelt/entriegelt
      {0x0202, 0x0000, 0x30, 1, 600, 0},       // Luefter: Stufe
  };
  std::array<uint8_t, 8> ie;
  memcpy(ie.data(), d.ieee, 8);
  uint16_t nwk = d.nwk;
  for (auto &e : d.eps)   // Fernbedienungen/Taster: Ausgangs-Cluster binden, damit Tastendruecke beim Koordinator ankommen
    for (uint16_t cl : {(uint16_t)0x0006, (uint16_t)0x0008, (uint16_t)0x0300, (uint16_t)0x0005}) {
      if (std::find(e.out.begin(), e.out.end(), cl) == e.out.end()) continue;
      uint8_t ep = e.ep;
      step_add([=] { do_bind(ie.data(), nwk, ep, cl); });
    }
  for (auto &e : d.eps) {
    uint16_t bound = 0;
    for (auto &r : REPS) {
      if (std::find(e.in.begin(), e.in.end(), r.cl) == e.in.end()) continue;
      uint8_t ep = e.ep;
      const Rep *rp = &r;
      if (bound != r.cl) step_add([=] { do_bind(ie.data(), nwk, ep, rp->cl); });   // je Cluster einmal binden
      bound = r.cl;
      step_add([=] { do_report(nwk, ep, *rp); });
    }
  }
}

// Schaltzustand, Helligkeit, Farbe, Rollo-Position, Thermostat, Schloss und Luefter abfragen (nach dem Anlernen und auf Befehl "refresh" – Meldungen kommen sonst
// erst bei der naechsten Aenderung bzw. nach bis zu 10 min)
void read_states(const Dev &d) {
  static uint16_t A_ONOFF[] = {0x0000}, A_LEVEL[] = {0x0000}, A_COLOR[] = {0x0007, 0x0000, 0x0001, 0x0008};
  static uint16_t A_COVER[] = {0x0008}, A_THERM[] = {0x0000, 0x0012, 0x001C, 0x0029}, A_LOCK[] = {0x0000},
                  A_FAN[] = {0x0000};
  struct Q {
    uint16_t cl;
    uint16_t *at;
    uint8_t n;
  };
  static const Q QS[] = {{0x0006, A_ONOFF, 1}, {0x0008, A_LEVEL, 1}, {0x0300, A_COLOR, 4}, {0x0102, A_COVER, 1},
                         {0x0201, A_THERM, 4},  {0x0101, A_LOCK, 1},  {0x0202, A_FAN, 1}};
  uint16_t nwk = d.nwk;
  for (auto &e : d.eps)
    for (auto &q : QS) {
      if (std::find(e.in.begin(), e.in.end(), q.cl) == e.in.end()) continue;
      uint8_t ep = e.ep;
      const Q *qp = &q;
      step_add([=] { do_read(nwk, ep, qp->cl, qp->at, qp->n); });
    }
}

// Regelmaessig (aus loop(), unter esp_zb_lock): Messwerte abfragen, die das Geraet nicht von selbst meldet, und
// Geraete am Netz ansprechen, von denen lange nichts kam (haelt den Funkweg frisch, zeigt "antwortet nicht")
void poll_tick() {
  if (!s_ready || s_busy) return;
  static uint16_t A_EL[] = {0x0505, 0x0508, 0x050B}, A_MET[] = {0x0000}, A_ONOFF[] = {0x0000}, A_BASIC[] = {0x0000};
  uint32_t now = millis();
  for (auto &d : s_devs) {
    if (!d.done) continue;
    bool battery = false, el = false, met = false, onoff = false;
    uint8_t ep_el = 0, ep_met = 0, ep_onoff = 0;
    for (auto &e : d.eps)
      for (uint16_t c : e.in) {
        if (c == 0x0001) battery = true;
        else if (c == 0x0B04 && !el) el = true, ep_el = e.ep;
        else if (c == 0x0702 && !met) met = true, ep_met = e.ep;
        else if (c == 0x0006 && !onoff) onoff = true, ep_onoff = e.ep;
      }
    if (battery || !(el || met || onoff)) continue;   // Batteriegeraete schlafen – nie von uns aus ansprechen
    uint16_t nwk = d.nwk;
    uint16_t ps = d.poll_s >= 0 ? (uint16_t)d.poll_s : s_poll_s;   // eigener Wert des Geraets oder Vorgabe
    uint32_t every = d.poll_miss >= 3 ? 300000UL : ps * 1000UL;   // antwortet nicht: nur noch alle 5 min
    if (ps && (el || met) && now - d.meter_ms > every && now - d.poll_ms > every) {
      d.poll_ms = now;
      if (d.poll_miss < 255) d.poll_miss++;
      if (el) step_add([=] { do_read(nwk, ep_el, 0x0B04, A_EL, 3); });
      if (met) step_add([=] { do_read(nwk, ep_met, 0x0702, A_MET, 1); });
    }
    if (now - d.seen_ms > 300000UL && now - d.ping_ms > 300000UL) {
      d.ping_ms = now;
      if (d.ping_miss < 255) d.ping_miss++;
      if (d.ping_miss == 3)
        LOGZ("%s antwortet nicht (seit %u min nichts gehoert)", ieee_str(d.ieee).c_str(), (unsigned)((now - d.seen_ms) / 60000));
      uint8_t ep = onoff ? ep_onoff : d.eps[0].ep;
      if (onoff) step_add([=] { do_read(nwk, ep, 0x0006, A_ONOFF, 1); });
      else step_add([=] { do_read(nwk, ep, 0x0000, A_BASIC, 1); });
    }
  }
}

// Nachbartabelle und Funkwerte der Geraete ins Protokoll (Befehl "nb")
void send_neighbors() {
  esp_zb_nwk_info_iterator_t it = ESP_ZB_NWK_INFO_ITERATOR_INIT;
  esp_zb_nwk_neighbor_info_t nb;
  int n = 0;
  while (esp_zb_nwk_get_next_neighbor(&it, &nb) == ESP_OK) {
    n++;
    static const char *REL[] = {"Elternteil", "Kind", "Nachbar", "unbekannt", "frueheres Kind", "Kind (nicht angemeldet)"};
    char rs[16] = "unbekannt";   // 127 = der Stack hat noch keinen Wert
    if (nb.rssi != 127) snprintf(rs, sizeof(rs), "%d dBm", nb.rssi);
    LOGZ("Nachbar 0x%04x %s: %s, %s, LQI %u, RSSI %s, Alter %u, Kosten %u", nb.short_addr, ieee_str(nb.ieee_addr).c_str(),
         nb.device_type == 1 ? "Router" : nb.device_type == 2 ? "Endgeraet" : "Koordinator",
         nb.relationship < 6 ? REL[nb.relationship] : "?", nb.lqi, rs, nb.age, nb.outgoing_cost);
  }
  if (!n) LOGZ("Nachbartabelle leer – das Modul hoert kein einziges Geraet");
  uint32_t now = millis();
  for (auto &d : s_devs) {
    if (!d.heard)
      LOGZ("Geraet 0x%04x %s: seit dem Start nichts gehoert (%u s)%s", d.nwk, ieee_str(d.ieee).c_str(), (unsigned)(now / 1000),
           d.ping_miss ? ", Abfragen ohne Antwort" : "");
    else
      LOGZ("Geraet 0x%04x %s: gehoert vor %u s, LQI %u, RSSI %d dBm, Abfragen ohne Antwort: %u", d.nwk,
           ieee_str(d.ieee).c_str(), (unsigned)((now - d.seen_ms) / 1000), d.lqi, d.rssi, d.ping_miss);
  }
  int8_t txp = 0;
  esp_zb_get_tx_power(&txp);
  LOGZ("Kanal %d, Sendeleistung %d dBm, Sendefehler %u, Netzfehler %u, nicht erreichbar %u, wartende Anfragen %u",
       esp_zb_get_current_channel(), txp, (unsigned)s_tx_fail, (unsigned)s_nwk_err, (unsigned)s_unavail,
       (unsigned)s_steps.size());
  LOGZ("Taub-Waechter: zuletzt etwas empfangen vor %u s, Neustarts in Folge %u/3", (unsigned)((now - s_alive_ms) / 1000),
       (unsigned)s_wd_n);
}

// ---------------------------------------------------------------- Schwacher Empfang
// Gemessen 2026-12-07: Antenne nicht richtig verbunden -> Dose auf 1 m nur mit -86..-103 dBm, Schalten dauerte 2-3 s
// oder scheiterte, nach Pausen fand das Modul keinen Weg mehr. Ist selbst das staerkste Netzgeraet ueber 10 min
// schwaecher als WEAK_DBM, einmal melden (danach hoechstens alle 6 h wieder).
constexpr int WEAK_DBM = -88;
uint32_t s_weak_since = 0, s_weak_said = 0;
int best_rssi() {   // staerkstes Netzgeraet der letzten 10 min, 127 = kein Wert
  uint32_t now = millis();
  int best = 127;
  for (auto &d : s_devs)
    if (mains_dev(d) && d.rssi_ms && now - d.rssi_ms < 600000UL && (best == 127 || d.rssi > best)) best = d.rssi;
  return best;
}
void weak_tick() {   // unter esp_zb_lock, alle 5 s
  int b = best_rssi();
  uint32_t now = millis();
  if (b == 127 || b >= WEAK_DBM) {
    if (s_weak_said && b != 127) {
      LOGZ("Zigbee-Empfang wieder gut (staerkstes Netzgeraet %d dBm)", b);
      s_weak_said = 0;
    }
    s_weak_since = 0;
    return;
  }
  if (!s_weak_since) s_weak_since = now | 1;
  if (now - s_weak_since < 600000UL) return;
  if (s_weak_said && now - s_weak_said < 6UL * 3600000UL) return;
  s_weak_said = now | 1;
  send_msg("err", "Zigbee-Empfang sehr schwach (staerkstes Netzgeraet %d dBm) – Antenne am Funkmodul pruefen", b);
}

// ---------------------------------------------------------------- Taub-Waechter
// Beobachtet (Nov. 2026): Nach Neustarts bei Unterspannung kam das Modul mit "taubem" Empfaenger hoch (Pegel ueberall
// -118 dBm, kein Geraet zu hoeren); ein sauberer Neustart behob es. Netzgeraete (Dosen, Unterputz-Schalter) senden
// laufend Link-Status und werden alle poll s abgefragt – hoert das Modul trotz solcher Geraete 5 min gar nichts, startet
// es neu. Batteriegeraete zaehlen nie (schlafen), ohne Netzgeraet ist der Waechter aus. Nach einem Waechter-Neustart
// muss es 30 min still sein; nach 3 Neustarts in Folge ohne Erfolg gibt er auf und meldet das (keine Schleife).
bool mains_dev(const Dev &d) {   // gleiche Einteilung wie poll_tick
  if (!d.done) return false;
  bool battery = false, any = false;
  for (auto &e : d.eps)
    for (uint16_t c : e.in) {
      if (c == 0x0001) battery = true;
      else if (c == 0x0B04 || c == 0x0702 || c == 0x0006) any = true;
    }
  return any && !battery;
}
// unter esp_zb_lock, alle 5 s; true = jetzt neu starten
bool deaf_tick() {
  if (!s_ready) return false;
  uint32_t now = millis();
  bool mains = false;
  for (auto &d : s_devs) mains |= mains_dev(d);
  if (!mains) {
    s_alive_ms = now;   // nichts angelernt, das laufend senden muesste
    return false;
  }
  esp_zb_nwk_info_iterator_t it = ESP_ZB_NWK_INFO_ITERATOR_INIT;
  esp_zb_nwk_neighbor_info_t nb;
  while (esp_zb_nwk_get_next_neighbor(&it, &nb) == ESP_OK)
    if (nb.device_type == 1 && nb.age <= 3) {   // Router mit frischem Link-Status
      s_alive_ms = now;
      if (s_wd_n) s_wd_ok = true;
      break;
    }
  uint32_t limit = s_wd_n ? 1800000UL : 300000UL;
  if (now - s_alive_ms < limit) return false;
  unsigned min = (unsigned)((now - s_alive_ms) / 60000);
  if (s_wd_n >= 3) {
    if (!s_wd_said) {
      s_wd_said = true;
      send_msg("err", "Modul hoert seit %u min nichts, 3 Neustarts halfen nicht – Stromversorgung und Antenne pruefen", min);
    }
    return false;
  }
  send_msg("err", "Taub-Waechter: seit %u min nichts empfangen, obwohl Netzgeraete angelernt sind – Modul startet neu (%u/3)",
           min, (unsigned)s_wd_n + 1);
  return true;
}

void finish_alarm(uint8_t gen) { finish_job(gen); }

void finish_job(uint8_t gen) {
  if (!s_busy || gen != s_gen) return;
  Dev *d = find_ieee(s_cur.ieee);
  if (d) {
    d->done = !d->eps.empty();
    uint32_t rec = drv_find(d->mf.c_str(), d->model.c_str());
    d->rec = rec;
    if (rec) {
      ZbdRecord r;
      memcpy(&r, s_drv + rec, sizeof(r));
      d->zv = drv_str(r.vendor) ? drv_str(r.vendor) : "";
      d->zm = drv_str(r.model) ? drv_str(r.model) : "";
    }
    if (d->done) {
      bind_and_report(*d);
      read_states(*d);   // gleich den Zustand holen, damit Kachel und Geraet uebereinstimmen
      std::array<uint8_t, 8> ie;
      memcpy(ie.data(), d->ieee, 8);
      for (auto &e : d->eps)   // Alarmmelder: Koordinator als Zentrale eintragen (IAS_CIE_Address)
        if (std::find(e.in.begin(), e.in.end(), 0x0500) != e.in.end()) {
          uint8_t ep = e.ep;
          step_add([=] {
            esp_zb_ieee_addr_t me;
            esp_zb_get_long_address(me);
            if (Dev *x = find_ieee(ie.data())) write_attr(x, ep, 0x0500, 0x0010, 0xF0, me, 8);
          });
        }
      ZbdRecord r;
      if (drv_record(rec, r) && (r.flags & ZBD_F_TUYA))   // alle Datenpunkte einmal abfragen
        step_add([=] {
          if (Dev *x = find_ieee(ie.data())) tuya_query(*x);
        });
    }
    save_devs();
    send_dev(*d);
    if (rec) send_drv(ieee_str(d->ieee).c_str(), rec);
    else if (d->done) LOGZ("Kein Treiber fuer \"%s\" / \"%s\" – nur Standardwerte", d->mf.c_str(), d->model.c_str());
    LOGZ("Abfrage %s fertig: %u Endpunkt(e), %s %s", ieee_str(d->ieee).c_str(), (unsigned)d->eps.size(), d->mf.c_str(),
         d->model.c_str());
  }
  s_busy = false;
  start_next();
}

void read_basic() {
  Dev *d = find_ieee(s_cur.ieee);
  if (!d || d->eps.empty()) return finish_job(s_gen);
  uint8_t ep = d->eps[0].ep;
  for (auto &e : d->eps)
    if (std::find(e.in.begin(), e.in.end(), 0x0000) != e.in.end()) {
      ep = e.ep;
      break;
    }
  // Hersteller, Modell + die Attribute, nach deren Abfrage Tuya-Geraete erst Daten liefern ("magic packet")
  static uint16_t ATTRS[] = {0x0004, 0x0005, 0x0000, 0x0001, 0x0007, 0xFFFE};
  esp_zb_zcl_read_attr_cmd_t r = {};
  r.zcl_basic_cmd.dst_addr_u.addr_short = s_cur.nwk;
  r.zcl_basic_cmd.dst_endpoint = ep;
  r.zcl_basic_cmd.src_endpoint = COORD_EP;
  r.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
  r.clusterID = 0x0000;
  r.attr_number = sizeof(ATTRS) / sizeof(ATTRS[0]);
  r.attr_field = ATTRS;
  esp_zb_zcl_read_attr_cmd_req(&r);
  esp_zb_scheduler_alarm(finish_alarm, s_gen, 6000);   // Antwort abwarten (oder ohne Antwort weiter)
}

void next_desc() {
  if (s_cur_i >= s_cur_eps.size()) return read_basic();
  esp_zb_zdo_simple_desc_req_param_t p = {};
  p.addr_of_interest = s_cur.nwk;
  p.endpoint = s_cur_eps[s_cur_i];
  uint8_t gen = s_gen;
  esp_zb_zdo_simple_desc_req(
      &p,
      [](esp_zb_zdp_status_t st, esp_zb_af_simple_desc_1_1_t *sd, void *ctx) {
        if ((uint8_t)(uintptr_t)ctx != s_gen || !s_busy) return;
        Dev *d = find_ieee(s_cur.ieee);
        if (st == ESP_ZB_ZDP_STATUS_SUCCESS && sd && d) {
          Ep e;
          e.ep = sd->endpoint;
          e.prof = sd->app_profile_id;
          e.dev = sd->app_device_id;
          for (int i = 0; i < sd->app_input_cluster_count; i++) e.in.push_back(sd->app_cluster_list[i]);
          for (int i = 0; i < sd->app_output_cluster_count; i++)
            e.out.push_back(sd->app_cluster_list[sd->app_input_cluster_count + i]);
          d->eps.erase(std::remove_if(d->eps.begin(), d->eps.end(), [&](const Ep &x) { return x.ep == e.ep; }),
                       d->eps.end());
          d->eps.push_back(e);
        } else {
          LOGZ("Endpunkt %u: keine Beschreibung (Status %d)", s_cur_eps[s_cur_i], (int)st);
        }
        s_cur_i++;
        next_desc();
      },
      (void *)(uintptr_t)gen);
}

void start_next() {
  if (s_busy || s_jobs.empty()) return;
  s_cur = s_jobs.front();
  s_jobs.pop_front();
  s_busy = true;
  s_gen++;
  s_cur_eps.clear();
  s_cur_i = 0;
  esp_zb_zdo_active_ep_req_param_t p = {};
  p.addr_of_interest = s_cur.nwk;
  esp_zb_zdo_active_ep_req(
      &p,
      [](esp_zb_zdp_status_t st, uint8_t n, uint8_t *list, void *ctx) {
        if ((uint8_t)(uintptr_t)ctx != s_gen || !s_busy) return;
        if (st != ESP_ZB_ZDP_STATUS_SUCCESS) {
          LOGZ("Endpunkte nicht abfragbar (Status %d) – Geraet schlaeft? Taste am Geraet druecken.", (int)st);
          return finish_job(s_gen);
        }
        s_cur_eps.assign(list, list + n);
        next_desc();
      },
      (void *)(uintptr_t)s_gen);
}

void enqueue(const uint8_t *ieee, uint16_t nwk) {
  for (auto &j : s_jobs)
    if (!memcmp(j.ieee, ieee, 8)) {
      j.nwk = nwk;
      return;
    }
  Job j;
  memcpy(j.ieee, ieee, 8);
  j.nwk = nwk;
  s_jobs.push_back(j);
  start_next();
}

// ---------------------------------------------------------------- Stack-Ereignisse
void commissioning_cb(uint8_t mode) { esp_zb_bdb_start_top_level_commissioning(mode); }

void on_announce(uint16_t nwk, const uint8_t *ieee) {
  Dev *d = find_ieee(ieee);
  if (!d) {
    if (s_devs.size() >= ZB_MAX_DEVICES) {
      send_msg("err", "Geraeteliste voll (%d)", ZB_MAX_DEVICES);
      return;
    }
    Dev n;
    memcpy(n.ieee, ieee, 8);
    s_devs.push_back(n);
    d = &s_devs.back();
  }
  bool moved = d->nwk != nwk;
  d->nwk = nwk;
  for (auto &j : s_sw)
    if (j.busy && j.has_ieee && !memcmp(j.ieee, ieee, 8)) j.nwk = nwk;
  JsonDocument j;
  j["t"] = "joined";
  j["ieee"] = ieee_str(ieee);
  j["nwk"] = nwk;
  j["known"] = d->done;
  send(j);
  if (!d->done) enqueue(ieee, nwk);
  else if (moved) save_devs();
}

// Jede eingehende ZCL-Nachricht, bevor der Stack sie verarbeitet. Fuer die Fehlersuche ("diag") und als zweiter Weg
// fuer Tastendruecke (Ein/Aus, Helligkeit, Farbe, Szenen), falls der Stack sie nicht als privilegierten Befehl liefert.
// Meldungen, die raw_cb selbst zerlegt (Aqara/Xiaomi, siehe dort)
bool lumi_raw(uint16_t cl, uint16_t at) { return cl == 0xFCC0 || cl == 0x0012 || (cl == 0x0000 && at == 0xFF01); }

bool raw_cb(uint8_t bufid) {
  zb_zcl_parsed_hdr_t *h = ZB_BUF_GET_PARAM(bufid, zb_zcl_parsed_hdr_t);
  if (!h) return false;
  uint16_t src = h->addr_data.common_data.source.u.short_addr;
  uint8_t sep = h->addr_data.common_data.src_endpoint, dep = h->addr_data.common_data.dst_endpoint;
  const uint8_t *pl = (const uint8_t *)zb_buf_begin(bufid);
  uint16_t n = (uint16_t)zb_buf_len(bufid);
  heard(src, h->cluster_id);
  if (s_diag) {
    char hex[3 * 12 + 1] = "";
    for (int i = 0; i < n && i < 12; i++) snprintf(hex + 3 * i, 4, "%02x ", pl[i]);
    esp_zb_nwk_neighbor_info_t nb;
    bool direct = nb_find(src, nb);
    LOGZ("Roh: 0x%04x ep%u -> ep%u, Cluster 0x%04x, Befehl 0x%02x %s%s, LQI %d, RSSI %d, %u Byte: %s", src, sep, dep,
         h->cluster_id, h->cmd_id, h->is_common_command ? "allgemein" : "Cluster", h->cmd_direction ? " (an Client)" : "",
         direct ? nb.lqi : -1, direct ? nb.rssi : 0, n, hex);
  }
  uint16_t cl = h->cluster_id;
  // Aqara/Xiaomi: Meldungen auf Clustern, die der Koordinator-Endpunkt nicht kennt (0xFCC0, Mehrfachzustand 0x0012)
  // bzw. der Herzschlag Basic 0xFF01 kommen beim Stack nicht sicher an -> hier selbst zerlegen. Der Stack-Weg
  // (ESP_ZB_CORE_REPORT_ATTR_CB_ID) ueberspringt dieselben Meldungen (lumi_raw), damit nichts doppelt kommt.
  if (h->is_common_command && h->cmd_id == 0x0A && (cl == 0xFCC0 || cl == 0x0012 || cl == 0x0000) &&
      !cmd_repeat(src, h->seq_number, sep, cl, 0xFF)) {
    for (int i = 0; i + 3 <= n;) {
      uint16_t at = pl[i] | (pl[i + 1] << 8);
      uint8_t ty = pl[i + 2];
      const uint8_t *v = pl + i + 3;
      int len;
      switch (ty) {
        case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: case 0x08: len = 1; break;
        case 0x09: case 0x19: case 0x21: case 0x29: case 0x31: len = 2; break;
        case 0x22: case 0x2a: len = 3; break;
        case 0x0b: case 0x1b: case 0x23: case 0x2b: case 0x39: len = 4; break;
        case 0x25: len = 6; break;
        case 0x41: case 0x42: len = i + 3 < n ? 1 + v[0] : 0; break;
        default: len = 0;
      }
      if (!len || i + 3 + len > n) break;
      if (lumi_raw(cl, at)) {
        esp_zb_zcl_attribute_t a = {};
        a.id = at;
        a.data.type = (esp_zb_zcl_attr_type_t)ty;
        a.data.size = (uint16_t)len;
        a.data.value = (void *)v;
        send_attr(src, sep, cl, a);
      }
      i += 3 + len;
    }
  }
  if (!h->is_common_command && (cl == 0x0006 || cl == 0x0008 || cl == 0x0300 || cl == 0x0005) &&
      !cmd_repeat(src, h->seq_number, sep, cl, h->cmd_id)) {
    Dev *d = find_nwk(src);
    JsonDocument j;
    j["t"] = "state";
    if (d) j["ieee"] = ieee_str(d->ieee);
    else j["nwk"] = src;
    JsonObject p = j["p"].to<JsonObject>();
    if (conv_command(d, sep, cl, h->cmd_id, pl, n, p)) send_state(d, j);
  }
  return false;   // normal weiterverarbeiten lassen
}

esp_err_t action_cb(esp_zb_core_action_callback_id_t id, const void *msg) {
  switch (id) {
    case ESP_ZB_CORE_REPORT_ATTR_CB_ID: {
      auto *m = (const esp_zb_zcl_report_attr_message_t *)msg;
      if (lumi_raw(m->cluster, m->attribute.id)) break;   // schon in raw_cb ausgewertet
      send_attr(m->src_address.u.short_addr, m->src_endpoint, m->cluster, m->attribute);
      break;
    }
    case ESP_ZB_CORE_CMD_READ_ATTR_RESP_CB_ID: {
      auto *m = (const esp_zb_zcl_cmd_read_attr_resp_message_t *)msg;
      bool basic = false;
      for (auto *v = m->variables; v; v = v->next) {
        if (v->status != ESP_ZB_ZCL_STATUS_SUCCESS) continue;
        send_attr(m->info.src_address.u.short_addr, m->info.src_endpoint, m->info.cluster, v->attribute);
        if (m->info.cluster == 0x0000 && (v->attribute.id == 0x0004 || v->attribute.id == 0x0005)) basic = true;
      }
      // Antwort auf die Hersteller/Modell-Abfrage: Interview gleich abschliessen
      if (basic && s_busy && m->info.src_address.u.short_addr == s_cur.nwk) finish_job(s_gen);
      break;
    }
    case ESP_ZB_CORE_CMD_IAS_ZONE_ZONE_STATUS_CHANGE_NOT_ID: {
      auto *m = (const esp_zb_zcl_ias_zone_status_change_notification_message_t *)msg;
      Dev *d = find_nwk(m->info.src_address.u.short_addr);
      if (!d) break;
      JsonDocument j;
      j["t"] = "state";
      j["ieee"] = ieee_str(d->ieee);
      conv_zone(d, m->info.src_endpoint, m->zone_status, j["p"].to<JsonObject>());
      send_state(d, j);
      break;
    }
    case ESP_ZB_CORE_CMD_IAS_ZONE_ZONE_ENROLL_REQUEST_ID: {   // Melder meldet sich an: immer annehmen
      auto *m = (const esp_zb_zcl_ias_zone_enroll_request_message_t *)msg;
      esp_zb_zcl_ias_zone_enroll_response_cmd_t r = {};
      r.zcl_basic_cmd.dst_addr_u.addr_short = m->info.src_address.u.short_addr;
      r.zcl_basic_cmd.dst_endpoint = m->info.src_endpoint;
      r.zcl_basic_cmd.src_endpoint = COORD_EP;
      r.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
      r.enroll_rsp_code = ESP_ZB_ZCL_IAS_ZONE_ENROLL_RESPONSE_CODE_SUCCESS;
      r.zone_id = 1;
      esp_zb_zcl_ias_zone_enroll_cmd_resp(&r);
      break;
    }
    case ESP_ZB_CORE_CMD_PRIVILEGE_COMMAND_REQ_CB_ID:
    case ESP_ZB_CORE_CMD_PRIVILEGE_COMMAND_RESP_CB_ID: {   // Tastendruck / Fernbedienung
      auto *m = (const esp_zb_zcl_privilege_command_message_t *)msg;
      uint16_t nwk = m->info.src_address.u.short_addr;
      if (cmd_repeat(nwk, m->info.header.tsn, m->info.src_endpoint, m->info.cluster, m->info.command.id)) break;
      Dev *d = find_nwk(nwk);
      JsonDocument j;
      j["t"] = "state";
      if (d) j["ieee"] = ieee_str(d->ieee);
      else j["nwk"] = nwk;
      JsonObject p = j["p"].to<JsonObject>();
      if (conv_command(d, m->info.src_endpoint, m->info.cluster, m->info.command.id, (const uint8_t *)m->data, m->size, p))
        send_state(d, j);
      else
        LOGZ("Befehl 0x%02x im Cluster 0x%04x von 0x%04x nicht ausgewertet", m->info.command.id, m->info.cluster, nwk);
      break;
    }
    case ESP_ZB_CORE_CMD_CUSTOM_CLUSTER_REQ_CB_ID: {   // Tuya (0xEF00) und andere Herstellerbefehle
      auto *m = (const esp_zb_zcl_custom_cluster_command_message_t *)msg;
      if (m->info.cluster != 0xEF00) break;
      Dev *d = find_nwk(m->info.src_address.u.short_addr);
      JsonDocument j;
      j["t"] = "state";
      if (d) j["ieee"] = ieee_str(d->ieee);
      JsonObject p = j["p"].to<JsonObject>();
      tuya_in(d, m->info.src_endpoint, m->info.command.id, (const uint8_t *)m->data.value, m->data.size, p);
      if (p.size()) send_state(d, j);
      break;
    }
    case ESP_ZB_CORE_CMD_REPORT_CONFIG_RESP_CB_ID: {   // Antwort auf "Melden einrichten"
      auto *m = (const esp_zb_zcl_cmd_config_report_resp_message_t *)msg;
      for (auto *v = m->variables; v; v = v->next)
        if (v->status != ESP_ZB_ZCL_STATUS_SUCCESS)
          LOGZ("Melden einrichten abgelehnt: 0x%04x Cluster 0x%04x Attribut 0x%04x (Status 0x%02x)",
               m->info.src_address.u.short_addr, m->info.cluster, v->attribute_id, (unsigned)v->status);
      break;
    }
    case ESP_ZB_CORE_CMD_DEFAULT_RESP_CB_ID: {   // Geraet lehnt einen Befehl ab (nur in der Diagnose)
      auto *m = (const esp_zb_zcl_cmd_default_resp_message_t *)msg;
      if (s_diag && m->status_code != ESP_ZB_ZCL_STATUS_SUCCESS)
        LOGZ("0x%04x lehnt Befehl 0x%02x im Cluster 0x%04x ab (Status 0x%02x)", m->info.src_address.u.short_addr,
             m->resp_to_cmd, m->info.cluster, (unsigned)m->status_code);
      break;
    }
    default:
      break;
  }
  return ESP_OK;
}

// Ergebnis jedes gesendeten Befehls: Fehler zaehlen (Befehl "info"/"nb"), Einzelheiten nur in der Diagnose
void send_status_cb(esp_zb_zcl_command_send_status_message_t m) {
  sw_status(m.dst_addr.u.short_addr, m.tsn, m.status == ESP_OK);
  if (m.status == ESP_OK) return;
  s_tx_fail++;
  if (s_diag) LOGZ("Senden an 0x%04x fehlgeschlagen (%s)", m.dst_addr.u.short_addr, esp_err_to_name(m.status));
}

void form_network() {
  esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_FORMATION);
}

}  // namespace

// Signale des Zigbee-Stacks (Name ist vom Stack vorgegeben)
extern "C" void esp_zb_app_signal_handler(esp_zb_app_signal_t *s) {
  uint32_t *p = s->p_app_signal;
  esp_err_t err = s->esp_err_status;
  esp_zb_app_signal_type_t type = (esp_zb_app_signal_type_t)*p;
  switch (type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
      esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
      break;
    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
      if (err != ESP_OK) {
        send_msg("err", "Zigbee-Start fehlgeschlagen (%s), neuer Versuch", esp_err_to_name(err));
        esp_zb_scheduler_alarm(commissioning_cb, ESP_ZB_BDB_MODE_INITIALIZATION, 1000);
      } else if (esp_zb_bdb_is_factory_new()) {
        LOGZ("Neues Zigbee-Netz wird gebildet ...");
        form_network();
      } else {
        s_ready = true;
        txp_apply();
        LOGZ("Zigbee-Netz bereit: PAN 0x%04x, Kanal %d", esp_zb_get_pan_id(), esp_zb_get_current_channel());
      }
      break;
    case ESP_ZB_BDB_SIGNAL_FORMATION:
      if (err == ESP_OK) {
        s_ready = true;
        txp_apply();
        LOGZ("Zigbee-Netz gebildet: PAN 0x%04x, Kanal %d", esp_zb_get_pan_id(), esp_zb_get_current_channel());
      } else {
        send_msg("err", "Netzbildung fehlgeschlagen (%s), neuer Versuch", esp_err_to_name(err));
        esp_zb_scheduler_alarm(commissioning_cb, ESP_ZB_BDB_MODE_NETWORK_FORMATION, 1000);
      }
      break;
    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
      auto *a = (esp_zb_zdo_signal_device_annce_params_t *)esp_zb_app_signal_get_params(p);
      on_announce(a->device_short_addr, a->ieee_addr);
      break;
    }
    case ESP_ZB_ZDO_SIGNAL_LEAVE_INDICATION: {
      auto *l = (esp_zb_zdo_signal_leave_indication_params_t *)esp_zb_app_signal_get_params(p);
      if (!l->rejoin) {
        JsonDocument j;
        j["t"] = "left";
        j["ieee"] = ieee_str(l->device_addr);
        send(j);
        s_devs.erase(std::remove_if(s_devs.begin(), s_devs.end(),
                                    [&](const Dev &d) { return !memcmp(d.ieee, l->device_addr, 8); }),
                     s_devs.end());
        save_devs();
      }
      break;
    }
    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS: {
      uint8_t sec = *(uint8_t *)esp_zb_app_signal_get_params(p);
      s_open = sec;
      s_open_until = millis() + sec * 1000UL;
      JsonDocument j;
      j["t"] = "open";
      j["s"] = sec;
      send(j);
      break;
    }
    case ESP_ZB_NWK_SIGNAL_DEVICE_ASSOCIATED: {   // Geraet hat sich per Funk angemeldet (vor dem Schluesseltausch)
      auto *a = (esp_zb_nwk_signal_device_associated_params_t *)esp_zb_app_signal_get_params(p);
      if (a) LOGZ("Anlernen: %s hat sich angemeldet, Schluessel wird uebertragen", ieee_str(a->device_addr).c_str());
      break;
    }
    case ESP_ZB_ZDO_SIGNAL_DEVICE_UPDATE: {
      auto *u = (esp_zb_zdo_signal_device_update_params_t *)esp_zb_app_signal_get_params(p);
      if (u) LOGZ("Anlernen: %s (0x%04x) Stand %u, Entscheidung %u", ieee_str(u->long_addr).c_str(), u->short_addr, u->status,
                  u->tc_action);
      break;
    }
    case ESP_ZB_ZDO_SIGNAL_DEVICE_AUTHORIZED: {
      auto *u = (esp_zb_zdo_signal_device_authorized_params_t *)esp_zb_app_signal_get_params(p);
      if (u) LOGZ("Anlernen: %s (0x%04x) %s (Art %u, Status %u)", ieee_str(u->long_addr).c_str(), u->short_addr,
                  u->authorization_status == 0 ? "angenommen" : "NICHT angenommen", u->authorization_type,
                  u->authorization_status);
      break;
    }
    case ESP_ZB_NLME_STATUS_INDICATION: {   // Netzfehler (kein Weg, Zustellung gescheitert …)
      auto *n = (esp_zb_zdo_signal_nwk_status_indication_params_t *)esp_zb_app_signal_get_params(p);
      s_nwk_err++;
      if (s_diag && n) LOGZ("Netzfehler 0x%02x bei 0x%04x", n->status, n->network_addr);
      break;
    }
    case ESP_ZB_ZDO_DEVICE_UNAVAILABLE: {   // Stack hat ein Geraet mehrfach nicht erreicht
      auto *u = (esp_zb_zdo_device_unavailable_params_t *)esp_zb_app_signal_get_params(p);
      s_unavail++;
      static uint32_t last = 0;
      if (u && (s_diag || !last || millis() - last > 60000)) {
        last = millis();
        LOGZ("Nicht erreichbar: 0x%04x %s", u->short_addr, ieee_str(u->long_addr).c_str());
      }
      break;
    }
    default:
      break;
  }
}

namespace {

// ---------------------------------------------------------------- Befehle vom Panel (bzw. USB)
bool target(JsonDocument &c, uint16_t &nwk, uint8_t &ep) {
  uint8_t ieee[8];
  if (!ieee_parse(c["ieee"] | "", ieee)) {
    send_msg("err", "ieee fehlt oder ungueltig");
    return false;
  }
  Dev *d = find_ieee(ieee);
  nwk = d ? d->nwk : esp_zb_address_short_by_ieee(ieee);
  if (nwk == 0xFFFF || nwk == 0xFFFE) {
    send_msg("err", "Geraet %s unbekannt", (const char *)(c["ieee"] | ""));
    return false;
  }
  ep = c["ep"] | (d && !d->eps.empty() ? d->eps[0].ep : 1);
  return true;
}

void send_info() {
  JsonDocument j;
  j["t"] = "info";
  j["fw"] = ZB_H2_FW;
  j["ready"] = (bool)s_ready;
  if (s_ready) {
    j["pan"] = esp_zb_get_pan_id();
    j["ch"] = esp_zb_get_current_channel();
    esp_zb_ieee_addr_t me;
    esp_zb_get_long_address(me);
    j["ieee"] = ieee_str(me);
  }
  j["open"] = (s_open && (int32_t)(s_open_until - millis()) > 0) ? (int)((s_open_until - millis()) / 1000) : 0;
  j["devs"] = s_devs.size();
  JsonObject dv = j["drv"].to<JsonObject>();
  dv["ok"] = s_drv_ok;
  if (s_drv_ok) {
    dv["defs"] = s_drvh.defs;
    dv["size"] = s_drvh.total;
    if (const char *t = drv_str(s_drvh.source)) dv["src"] = t;
  } else {
    dv["err"] = s_drv_err;
  }
  if (s_ready) {
    int8_t txp = 0;
    esp_zb_get_tx_power(&txp);
    j["txp"] = txp;   // Sendeleistung in dBm
  }
  j["poll"] = s_poll_s;
  j["chw"] = s_ch_want;   // gewuenschter Kanal (0 = automatisch)
  j["txw"] = s_txp;       // gewuenschte Sendeleistung in dBm (127 = Vorgabe des Stacks)
  j["tx_fail"] = s_tx_fail;   // Zaehler seit dem Start: Senden gescheitert, Netzfehler, Geraet nicht erreichbar
  j["nwk_err"] = s_nwk_err;
  j["unav"] = s_unavail;
  j["wd"] = s_wd_n;   // Taub-Waechter: Neustarts in Folge ohne Erfolg
  int best = best_rssi();
  if (best != 127) j["rssi"] = best;   // staerkstes Netzgeraet der letzten 10 min (dBm)
  j["bt"] = bt_app() != nullptr;   // Bluetooth-Programm im Modul (umschaltbar mit {"c":"mode","m":"bt"})
  if (const esp_partition_t *b = bt_app()) {   // Version des Bluetooth-Programms (ota_1), fuer das H2-Online-Update
    esp_app_desc_t bd;
    if (esp_ota_get_partition_description(b, &bd) == ESP_OK) j["btver"] = bd.version;
  }
  j["up"] = millis() / 1000;
  j["heap"] = ESP.getFreeHeap();         // freier RAM (Byte)
  j["heap_min"] = ESP.getMinFreeHeap();  // Tiefstwert seit dem Start
  j["heap_blk"] = ESP.getMaxAllocHeap(); // groesster zusammenhaengender Block
  send(j);
}

// ---------------------------------------------------------------- H2-Firmware-Update ueber die Leitung (Panel)
// Protokoll siehe src/zb_direct.cpp im Panel. Dieses (Zigbee-)Programm kann nur den NICHT laufenden Bereich (ota_1,
// Bluetooth) schreiben; fuer den eigenen (Zigbee-)Bereich bootet es ins Bluetooth-Programm, das dann ota_0 schreibt.
void fw_send(const char *t, const char *e) {
  JsonDocument j;
  j["t"] = t;
  if (e) j["e"] = e;
  send(j);
}

// Genau `size` Bytes von der Leitung in den OTA-Bereich schreiben. "" = ok, sonst Fehlertext.
std::string fw_recv(esp_ota_handle_t h, size_t size) {
  static uint8_t buf[1024];
  size_t got = 0;
  uint32_t last = millis();
  Link.setTimeout(200);
  while (got < size) {
    size_t want = size - got > sizeof buf ? sizeof buf : size - got;
    size_t n = Link.readBytes(buf, want);
    if (!n) {
      if (millis() - last > 20000) {
        esp_ota_abort(h);
        return "Zeitueberschreitung beim Empfang";
      }
      continue;
    }
    if (esp_ota_write(h, buf, n) != ESP_OK) {
      esp_ota_abort(h);
      return "Schreiben fehlgeschlagen";
    }
    got += n;
    last = millis();
  }
  return "";
}

// fwupd-Befehl (Lock wird hier freigegeben): slot "bt" = ota_1 direkt schreiben (Zigbee bleibt an); slot "zigbee" =
// eigener Bereich, geht nicht selbst -> Merker setzen und ins Bluetooth-Programm booten (das schreibt dann ota_0).
void fw_handle(const char *slot, size_t size) {
  if (!strcmp(slot, "zigbee")) {
    const esp_partition_t *bt = bt_app();
    if (!bt) {
      esp_zb_lock_release();
      fw_send("fwerr", "kein Bluetooth-Programm im Modul (erst Komplett-Datei aufspielen)");
      return;
    }
    Preferences p;   // Merker: das BT-Programm nimmt nach dem Neustart das Zigbee-Abbild an
    if (p.begin("h2upd", false)) {
      p.putUChar("pend", 1);
      p.end();
    }
    std::vector<String> lines = devs_lines();   // noch unter dem Zigbee-Lock sichern
    esp_zb_lock_release();
    if (s_save_due) store_devs(lines);
    Link.flush();
    delay(200);
    if (esp_ota_set_boot_partition(bt) == ESP_OK) esp_restart();
    fw_send("fwerr", "Wechsel ins Bluetooth-Programm fehlgeschlagen");
    return;
  }
  esp_zb_lock_release();   // slot "bt": braucht den Zigbee-Lock nicht
  const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);   // der nicht laufende Bereich = ota_1
  if (!part) {
    fw_send("fwerr", "kein Programmbereich frei");
    return;
  }
  if (size < 100 * 1024 || size > part->size) {
    fw_send("fwerr", "unerwartete Dateigroesse");
    return;
  }
  esp_ota_handle_t h;
  if (esp_ota_begin(part, size, &h) != ESP_OK) {
    fw_send("fwerr", "OTA-Start fehlgeschlagen");
    return;
  }
  fw_send("fwrdy", nullptr);
  std::string err = fw_recv(h, size);
  if (!err.empty()) {
    fw_send("fwerr", err.c_str());
    return;
  }
  if (esp_ota_end(h) != ESP_OK) {
    fw_send("fwerr", "Abbild ungueltig (Pruefung fehlgeschlagen)");
    return;
  }
  fw_send("fwok", nullptr);   // Zigbee laeuft weiter; ota_1 (BT) ist aktualisiert, Boot bleibt bei Zigbee
}

void handle(const char *line) {
  JsonDocument c;
  if (deserializeJson(c, line)) {
    send_msg("err", "kein JSON: %.60s", line);
    return;
  }
  const char *cmd = c["c"] | "";
  if (!esp_zb_lock_acquire(pdMS_TO_TICKS(2000))) {
    send_msg("err", "Zigbee-Stack beschaeftigt");
    return;
  }
  if (!strcmp(cmd, "info")) {
    send_info();
  } else if (!strcmp(cmd, "permit")) {
    int s = c["s"] | 180;
    if (!s_ready) send_msg("err", "Netz noch nicht bereit");
    else if (s <= 0) esp_zb_bdb_close_network();
    else esp_zb_bdb_open_network((uint8_t)min(s, 254));
  } else if (!strcmp(cmd, "devices")) {
    for (auto &d : s_devs) send_dev(d);
    JsonDocument j;
    j["t"] = "devs_end";
    j["n"] = s_devs.size();
    send(j);
  } else if (!strcmp(cmd, "remove")) {
    uint8_t ieee[8];
    if (ieee_parse(c["ieee"] | "", ieee)) {
      Dev *d = find_ieee(ieee);
      esp_zb_zdo_mgmt_leave_req_param_t l = {};
      memcpy(l.device_address, ieee, 8);
      l.dst_nwk_addr = d ? d->nwk : esp_zb_address_short_by_ieee(ieee);
      l.rejoin = 0;
      l.remove_children = 0;
      esp_zb_zdo_device_leave_req(&l, [](esp_zb_zdp_status_t, void *) {}, nullptr);
      s_devs.erase(std::remove_if(s_devs.begin(), s_devs.end(), [&](const Dev &x) { return !memcmp(x.ieee, ieee, 8); }),
                   s_devs.end());
      save_devs();
      JsonDocument j;
      j["t"] = "left";
      j["ieee"] = ieee_str(ieee);
      send(j);
    }
  } else if (!strcmp(cmd, "refresh")) {   // Zustand aller (bzw. eines) Geraete neu abfragen
    std::string one = c["ieee"] | "";
    for (auto &d : s_devs)
      if (d.done && (one.empty() || one == ieee_str(d.ieee))) read_states(d);
  } else if (!strcmp(cmd, "read")) {
    uint16_t nwk;
    uint8_t ep;
    if (target(c, nwk, ep)) {
      static uint16_t at[16];
      uint8_t n = 0;
      for (uint16_t a : c["at"].as<JsonArray>())
        if (n < 16) at[n++] = a;
      esp_zb_zcl_read_attr_cmd_t r = {};
      r.zcl_basic_cmd.dst_addr_u.addr_short = nwk;
      r.zcl_basic_cmd.dst_endpoint = ep;
      r.zcl_basic_cmd.src_endpoint = COORD_EP;
      r.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
      r.clusterID = c["cl"] | 0;
      uint16_t mf = c["mf"] | 0;
      if (mf) {
        r.manuf_specific = 1;
        r.manuf_code = mf;
      }
      r.attr_number = n;
      r.attr_field = at;
      if (n) esp_zb_zcl_read_attr_cmd_req(&r);
    }
  } else if (!strcmp(cmd, "onoff")) {
    uint16_t nwk;
    uint8_t ep;
    if (target(c, nwk, ep)) {
      int v = c["v"] | 2;
      switch_req(nwk, ep, v == 0 ? 0x00 : v == 1 ? 0x01 : 0x02);   // Aus / Ein / Umschalten
    }
  } else if (!strcmp(cmd, "level")) {
    uint16_t nwk;
    uint8_t ep;
    if (target(c, nwk, ep)) {
      esp_zb_zcl_move_to_level_cmd_t m = {};
      m.zcl_basic_cmd.dst_addr_u.addr_short = nwk;
      m.zcl_basic_cmd.dst_endpoint = ep;
      m.zcl_basic_cmd.src_endpoint = COORD_EP;
      m.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
      m.level = (uint8_t)constrain((int)(c["v"] | 254), 0, 254);
      m.transition_time = c["tt"] | 5;
      esp_zb_zcl_level_move_to_level_with_onoff_cmd_req(&m);
    }
  } else if (!strcmp(cmd, "cmd")) {
    uint16_t nwk;
    uint8_t ep;
    if (target(c, nwk, ep)) {
      static uint8_t pl[96];
      const char *hex = c["pl"] | "";
      size_t n = 0;
      for (; hex[0] && hex[1] && n < sizeof(pl); hex += 2) {
        char t[3] = {hex[0], hex[1], 0};
        pl[n++] = (uint8_t)strtol(t, nullptr, 16);
      }
      esp_zb_zcl_custom_cluster_cmd_t x = {};
      x.zcl_basic_cmd.dst_addr_u.addr_short = nwk;
      x.zcl_basic_cmd.dst_endpoint = ep;
      x.zcl_basic_cmd.src_endpoint = COORD_EP;
      x.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
      x.profile_id = ESP_ZB_AF_HA_PROFILE_ID;
      x.cluster_id = c["cl"] | 0;
      uint16_t mf = c["mf"] | 0;
      if (mf) {
        x.manuf_specific = 1;
        x.manuf_code = mf;
      }
      x.direction = (c["dir"] | 0) ? ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI : ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV;
      x.custom_cmd_id = c["id"] | 0;
      x.data.type = ESP_ZB_ZCL_ATTR_TYPE_SET;   // Rohdaten unveraendert senden
      x.data.size = n;
      x.data.value = n ? pl : nullptr;
      esp_zb_zcl_custom_cluster_cmd_req(&x);
    }
  } else if (!strcmp(cmd, "set")) {   // {"c":"set","ieee":…,"p":{"name":wert,…}} wie bei Zigbee2MQTT
    uint8_t ieee[8];
    Dev *d = ieee_parse(c["ieee"] | "", ieee) ? find_ieee(ieee) : nullptr;
    if (!d) {
      send_msg("err", "Geraet unbekannt");
    } else {
      JsonDocument r;
      r["t"] = "set";
      r["ieee"] = ieee_str(d->ieee);
      JsonObject ok = r["ok"].to<JsonObject>(), bad = r["err"].to<JsonObject>();
      for (JsonPairConst kv : c["p"].as<JsonObjectConst>()) {
        std::string e = set_one(d, kv.key().c_str(), kv.value());
        if (e.empty()) ok[kv.key().c_str()] = kv.value();
        else bad[kv.key().c_str()] = e;
      }
      send(r);
    }
  } else if (!strcmp(cmd, "config")) {   // {"c":"config","ieee":…} -> einstellbare Werte mit aktuellem Stand
    uint8_t ieee[8];
    Dev *d = ieee_parse(c["ieee"] | "", ieee) ? find_ieee(ieee) : nullptr;
    if (!d) send_msg("err", "Geraet unbekannt");
    else send_config(d);
  } else if (!strcmp(cmd, "values")) {   // letzte Werte aller Geraete (Panel nach seinem Neustart)
    for (auto &d : s_devs) {
      if (d.last.empty()) continue;
      JsonDocument j;
      j["t"] = "state";
      j["ieee"] = ieee_str(d.ieee);
      j["old"] = true;   // Wiederholung: loest beim Panel keine Regeln aus
      JsonObject p = j["p"].to<JsonObject>();
      for (auto &x : d.last) {
        JsonDocument v;
        if (!deserializeJson(v, x.second)) p[x.first] = v.as<JsonVariantConst>();
      }
      send(j);
    }
  } else if (!strcmp(cmd, "rename")) {   // {"c":"rename","ieee":…,"name":"Bewegung Flur"} ("" = Name loeschen)
    uint8_t ieee[8];
    Dev *d = ieee_parse(c["ieee"] | "", ieee) ? find_ieee(ieee) : nullptr;
    if (!d) {
      send_msg("err", "Geraet unbekannt");
    } else {
      d->name = std::string((const char *)(c["name"] | "")).substr(0, 32);
      save_devs();
      send_dev(*d);
    }
  } else if (!strcmp(cmd, "diag")) {   // {"c":"diag","on":true|false}: jede eingehende Zigbee-Nachricht melden
    s_diag = c["on"] | true;
    LOGZ("Diagnose %s", s_diag ? "an" : "aus");
  } else if (!strcmp(cmd, "time")) {   // {"c":"time","utc":Unixzeit,"tz":Sekunden} – fuer den Tuya-Zeitabgleich
    s_utc = c["utc"] | 0;
    s_utc_ms = millis();
    s_tz = c["tz"] | 0;
  } else if (!strcmp(cmd, "drv_lookup")) {   // Test ohne Geraet: {"c":"drv_lookup","mf":"…","model":"…"}
    if (!s_drv_ok) send_msg("err", "Treiberliste: %s", s_drv_err);
    else send_drv(nullptr, drv_find(c["mf"] | "", c["model"] | ""));
  } else if (!strcmp(cmd, "driver")) {
    uint8_t ieee[8];
    Dev *d = ieee_parse(c["ieee"] | "", ieee) ? find_ieee(ieee) : nullptr;
    if (!d) send_msg("err", "Geraet unbekannt");
    else send_drv(ieee_str(d->ieee).c_str(), drv_find(d->mf.c_str(), d->model.c_str()));
  } else if (!strcmp(cmd, "scan")) {   // Funkpegel aller Kanaele messen (zeigt WLAN/Stoerer und ob der Empfaenger arbeitet)
    LOGZ("Kanalmessung laeuft (einige Sekunden) ...");
    esp_zb_zdo_energy_detect_request(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK, 4,
                                     [](esp_zb_zdp_status_t st, uint16_t n, esp_zb_energy_detect_channel_info_t *ci) {
                                       if (st != ESP_ZB_ZDP_STATUS_SUCCESS || !ci) {
                                         LOGZ("Kanalmessung fehlgeschlagen (Status 0x%02x)", (unsigned)st);
                                         return;
                                       }
                                       char b[150] = "";
                                       size_t o = 0;
                                       for (uint16_t i = 0; i < n && o < sizeof(b) - 10; i++)
                                         o += snprintf(b + o, sizeof(b) - o, "%u:%d ", ci[i].channel_number,
                                                       ci[i].energy_detected);
                                       LOGZ("Pegel je Kanal (dBm, eigener Kanal %d): %s", esp_zb_get_current_channel(), b);
                                     });
  } else if (!strcmp(cmd, "nb")) {   // Nachbartabelle + Funkwerte je Geraet ins Protokoll
    send_neighbors();
  } else if (!strcmp(cmd, "setup")) {   // {"c":"setup"[,"ieee":…]}: Binden + Melden einrichten wiederholen, Zustand lesen
    std::string one = c["ieee"] | "";
    int n = 0;
    for (auto &d : s_devs)
      if (d.done && (one.empty() || one == ieee_str(d.ieee))) {
        bind_and_report(d);
        read_states(d);
        n++;
      }
    LOGZ("Einrichten wiederholt fuer %d Geraet(e), %u Anfragen warten", n, (unsigned)s_steps.size());
  } else if (!strcmp(cmd, "channel")) {   // {"c":"channel","ch":11..26}: Kanal wechseln, Geraete ziehen mit (Beta)
    int ch = c["ch"] | 0;
    if (!s_ready) {
      send_msg("err", "Netz noch nicht bereit");
    } else if (ch == 0 && !c["ch"].isNull()) {   // 0 = automatisch: nur die Vorgabe fuer ein neues Netz loeschen
      s_ch_want = 0;
      cfg_save();
      LOGZ("Kanalwahl automatisch (gilt, wenn das Netz neu gebildet wird); Kanal bleibt %d", esp_zb_get_current_channel());
    } else if (ch < 11 || ch > 26) {
      LOGZ("Kanal %d (11..26). Neben WLAN-Kanal 1/6/11 sind 15, 20 und 25 am ruhigsten", esp_zb_get_current_channel());
    } else if (ch == esp_zb_get_current_channel()) {
      s_ch_want = (uint8_t)ch;
      cfg_save();
      LOGZ("Kanal ist schon %d", ch);
    } else {
      s_ch_want = (uint8_t)ch;   // merken: ein neu gebildetes Netz nimmt denselben Kanal
      cfg_save();
      chan_req((uint8_t)ch, 0xFFFD);   // an alle Geraete, die dauernd empfangen
      s_chan_tries = 0;
      s_chan_try_ms = millis();        // chan_tick wartet so lange
      esp_zb_scheduler_alarm([](uint8_t want) { chan_req(want, 0x0000); }, (uint8_t)ch, 4000);   // dann das Modul selbst
      LOGZ("Kanalwechsel %d -> %d angefordert, Ergebnis in 15 s", esp_zb_get_current_channel(), ch);
      esp_zb_scheduler_alarm([](uint8_t want) {
        int now = esp_zb_get_current_channel();
        if (now == want) LOGZ("Kanal ist jetzt %d", now);
        else LOGZ("Kanal ist weiter %d (gewuenscht %d) – Wechsel hat nicht geklappt", now, (int)want);
      }, (uint8_t)ch, 15000);
    }
  } else if (!strcmp(cmd, "txpower")) {   // {"c":"txpower","v":dBm} (-24..20, 127 = Vorgabe), ohne "v": nur anzeigen
    if (!c["v"].isNull()) {
      int v = c["v"] | 127;
      s_txp = v == 127 ? 127 : (int8_t)constrain(v, -24, 20);
      cfg_save();
      if (s_ready) txp_apply();
    }
    int8_t txp = 0;
    esp_zb_get_tx_power(&txp);
    LOGZ("Sendeleistung %d dBm%s", txp, s_txp == 127 ? " (Vorgabe)" : "");
  } else if (!strcmp(cmd, "poll")) {   // {"c":"poll","s":Sekunden}: Messwerte abfragen, 0 = aus
    if (!c["s"].isNull()) {
      s_poll_s = (uint16_t)constrain((int)(c["s"] | 60), 0, 3600);
      if (s_poll_s && s_poll_s < 10) s_poll_s = 10;
      cfg_save();
    }
    LOGZ("Messwerte abfragen: %s (%u s)", s_poll_s ? "an" : "aus", (unsigned)s_poll_s);
  } else if (!strcmp(cmd, "reboot")) {   // Modul neu starten (Netz und Geraete bleiben)
    LOGZ("Zigbee-Modul startet neu");
    std::vector<String> lines = devs_lines();
    esp_zb_lock_release();
    if (s_save_due) store_devs(lines);
    Link.flush();
    delay(200);
    ESP.restart();
    return;
  } else if (!strcmp(cmd, "mode")) {   // {"c":"mode","m":"bt"}: zum Bluetooth-Programm im selben Modul wechseln
    const char *m = c["m"] | "";
    const esp_partition_t *bt = bt_app();
    if (strcmp(m, "bt")) {
      send_msg("err", "unbekannte Betriebsart \"%s\"", m);
    } else if (!bt) {
      send_msg("err", "kein Bluetooth-Programm im Modul – Komplett-Datei aufspielen");
    } else {
      LOGZ("Wechsel zum Bluetooth-Programm");
      std::vector<String> lines = devs_lines();
      esp_zb_lock_release();
      if (s_save_due) store_devs(lines);
      JsonDocument r;
      r["t"] = "mode";
      r["m"] = "bt";
      send(r);
      Link.flush();
      delay(200);
      if (esp_ota_set_boot_partition(bt) == ESP_OK) esp_restart();
      send_msg("err", "Wechsel zum Bluetooth-Programm fehlgeschlagen");
      return;
    }
  } else if (!strcmp(cmd, "reset_net")) {
    LOGZ("Zigbee-Netz wird zurueckgesetzt – alle Geraete muessen neu angelernt werden");
    s_devs.clear();
    s_steps.clear();
    s_save_due = 0;
    store_devs({});
    esp_zb_lock_release();
    delay(200);
    esp_zb_factory_reset();   // loescht das Netz und startet neu
    return;
  } else if (!strcmp(cmd, "fwupd")) {   // H2-Firmware-Update: {"c":"fwupd","slot":"bt"|"zigbee","size":N,"md5":...}
    fw_handle(c["slot"] | "", (size_t)(uint32_t)(c["size"] | 0));
    return;   // fw_handle gibt den Lock selbst frei (und bootet ggf. ins Bluetooth-Programm)
  } else {
    send_msg("err", "unbekannter Befehl \"%s\"", cmd);
  }
  esp_zb_lock_release();
}

// Zeilen von UART (Panel) und USB (Test) sammeln
struct LineBuf {
  char b[ZB_LINK_MAX_LINE];
  size_t n = 0;
  void feed(int ch) {
    if (ch == '\n' || ch == '\r') {
      if (n) {
        b[n] = 0;
        n = 0;
        if (b[0] == '{') handle(b);
      }
    } else if (n < sizeof(b) - 1) {
      b[n++] = (char)ch;
    }
  }
};
LineBuf s_link_in, s_usb_in;

void zb_task(void *) {
  esp_zb_platform_config_t pc = {};
  pc.radio_config.radio_mode = ZB_RADIO_MODE_NATIVE;
  pc.host_config.host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE;
  ESP_ERROR_CHECK(esp_zb_platform_config(&pc));

  esp_zb_cfg_t cfg = {};
  cfg.esp_zb_role = ESP_ZB_DEVICE_TYPE_COORDINATOR;
  cfg.install_code_policy = false;
  cfg.nwk_cfg.zczr_cfg.max_children = ZB_MAX_DEVICES;
  esp_zb_init(&cfg);
  // Aeltere Geraete (Aqara/Xiaomi, manche Tuya) tauschen nach dem Anlernen keinen eigenen Schluessel aus – ohne diese
  // Zeile wirft der Koordinator sie nach wenigen Sekunden wieder aus dem Netz
  esp_zb_secur_link_key_exchange_required_set(false);

  // Eigener Endpunkt: Basic als Server, die ueblichen Cluster als Client (dort kommen Meldungen an)
  esp_zb_basic_cluster_cfg_t bc = {};
  bc.zcl_version = 3;
  bc.power_source = 1;   // Netzbetrieb
  esp_zb_cluster_list_t *cl = esp_zb_zcl_cluster_list_create();
  esp_zb_cluster_list_add_basic_cluster(cl, esp_zb_basic_cluster_create(&bc), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
  const uint8_t CLI = ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE;
  esp_zb_cluster_list_add_identify_cluster(cl, esp_zb_zcl_attr_list_create(0x0003), CLI);
  esp_zb_cluster_list_add_power_config_cluster(cl, esp_zb_zcl_attr_list_create(0x0001), CLI);
  esp_zb_cluster_list_add_on_off_cluster(cl, esp_zb_zcl_attr_list_create(0x0006), CLI);
  esp_zb_cluster_list_add_level_cluster(cl, esp_zb_zcl_attr_list_create(0x0008), CLI);
  esp_zb_cluster_list_add_color_control_cluster(cl, esp_zb_zcl_attr_list_create(0x0300), CLI);
  // auch als Server: Fernbedienungen senden ihre Befehle an die Server-Seite (Tuya-Taster an die Client-Seite)
  const uint8_t SRV = ESP_ZB_ZCL_CLUSTER_SERVER_ROLE;
  esp_zb_cluster_list_add_on_off_cluster(cl, esp_zb_zcl_attr_list_create(0x0006), SRV);
  esp_zb_cluster_list_add_level_cluster(cl, esp_zb_zcl_attr_list_create(0x0008), SRV);
  esp_zb_cluster_list_add_color_control_cluster(cl, esp_zb_zcl_attr_list_create(0x0300), SRV);
  esp_zb_cluster_list_add_scenes_cluster(cl, esp_zb_zcl_attr_list_create(0x0005), SRV);
  esp_zb_cluster_list_add_temperature_meas_cluster(cl, esp_zb_zcl_attr_list_create(0x0402), CLI);
  esp_zb_cluster_list_add_pressure_meas_cluster(cl, esp_zb_zcl_attr_list_create(0x0403), CLI);
  esp_zb_cluster_list_add_humidity_meas_cluster(cl, esp_zb_zcl_attr_list_create(0x0405), CLI);
  esp_zb_cluster_list_add_illuminance_meas_cluster(cl, esp_zb_zcl_attr_list_create(0x0400), CLI);
  esp_zb_cluster_list_add_occupancy_sensing_cluster(cl, esp_zb_zcl_attr_list_create(0x0406), CLI);
  esp_zb_cluster_list_add_ias_zone_cluster(cl, esp_zb_zcl_attr_list_create(0x0500), CLI);
  esp_zb_cluster_list_add_metering_cluster(cl, esp_zb_zcl_attr_list_create(0x0702), CLI);
  esp_zb_cluster_list_add_electrical_meas_cluster(cl, esp_zb_zcl_attr_list_create(0x0B04), CLI);
  // Tuya: in beiden Rollen, dann kommt jeder Befehl beim Rueckruf ESP_ZB_CORE_CMD_CUSTOM_CLUSTER_REQ_CB_ID an
  esp_zb_cluster_list_add_custom_cluster(cl, esp_zb_zcl_attr_list_create(0xEF00), CLI);
  esp_zb_cluster_list_add_custom_cluster(cl, esp_zb_zcl_attr_list_create(0xEF00), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
  esp_zb_ep_list_t *eps = esp_zb_ep_list_create();
  esp_zb_endpoint_config_t ec = {};
  ec.endpoint = COORD_EP;
  ec.app_profile_id = ESP_ZB_AF_HA_PROFILE_ID;
  ec.app_device_id = ESP_ZB_HA_CONFIGURATION_TOOL_DEVICE_ID;
  ec.app_device_version = 0;
  esp_zb_ep_list_add_ep(eps, cl, ec);
  esp_zb_device_register(eps);
  // Tastendruecke und Fernbedienungsbefehle: am Stack vorbei an action_cb (ESP_ZB_CORE_CMD_PRIVILEGE_COMMAND_*)
  for (uint8_t c : {0x00, 0x01, 0x02, 0x40, 0x42, 0xFD}) esp_zb_zcl_add_privilege_command(COORD_EP, 0x0006, c);
  for (uint8_t c = 0x00; c <= 0x07; c++) esp_zb_zcl_add_privilege_command(COORD_EP, 0x0008, c);
  for (uint8_t c : {0x0A, 0x47, 0x4B, 0x4C}) esp_zb_zcl_add_privilege_command(COORD_EP, 0x0300, c);
  esp_zb_zcl_add_privilege_command(COORD_EP, 0x0005, 0x05);
  esp_zb_core_action_handler_register(action_cb);
  esp_zb_raw_command_handler_register(raw_cb);
  esp_zb_zcl_command_send_status_handler_register(send_status_cb);
  esp_zb_set_primary_network_channel_set(s_ch_want ? (1UL << s_ch_want) : ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK);
  ESP_ERROR_CHECK(esp_zb_start(false));
  esp_zb_stack_main_loop();   // kehrt nicht zurueck
}

}  // namespace

void setup() {
  Serial.setTxBufferSize(ZB_LINK_MAX_LINE);   // lange Zeilen (info, Geraete) sonst nicht darstellbar
  Serial.begin(115200);   // USB des Moduls (Test, Log)
  Serial.setTxTimeoutMs(0);   // USB-Ausgabe nie blockieren (niemand liest = verwerfen)
  Link.setRxBufferSize(ZB_LINK_MAX_LINE * 2);
  Link.setTxBufferSize(ZB_LINK_MAX_LINE * 2);   // Sendepuffer: Meldungen ablegen statt warten
  Link.begin(ZB_LINK_BAUD, SERIAL_8N1, ZB_H2_RX, ZB_H2_TX);
  s_out_mx = xSemaphoreCreateMutex();
  pinMode(ZB_H2_LED, OUTPUT);
  digitalWrite(ZB_H2_LED, LOW);
  drivers_open();   // zuerst: load_devs() sucht die Treiber der gespeicherten Geraete
  load_devs();
  cfg_load();
  {   // Taub-Waechter: Zaehler gilt nur ueber Neustarts, nach dem Einschalten von vorn
    Preferences p;
    if (p.begin("zbh2c", true)) {
      s_wd_n = p.getUChar("wdn", 0);
      p.end();
    }
    if (esp_reset_reason() == ESP_RST_POWERON && s_wd_n) wd_store(0);
  }
  JsonDocument j;
  j["t"] = "hello";
  j["fw"] = ZB_H2_FW;
  j["tx"] = ZB_H2_TX;
  j["rx"] = ZB_H2_RX;
  j["drv"] = s_drv_ok ? "ok" : s_drv_err;
  send(j);
  if (s_wd_n) LOGZ("Neustart durch den Taub-Waechter (%u/3)", (unsigned)s_wd_n);
  xTaskCreate(zb_task, "zigbee", 8192, nullptr, 5, nullptr);
}

void loop() {
  while (Link.available()) s_link_in.feed(Link.read());
  while (Serial.available()) s_usb_in.feed(Serial.read());
  // LED: blinkt, solange das Anlernen offen ist; leuchtet, wenn das Netz bereit ist
  bool open = s_open && (int32_t)(s_open_until - millis()) > 0;
  digitalWrite(ZB_H2_LED, open ? ((millis() / 250) & 1) : s_ready ? HIGH : LOW);
  static uint32_t occ_t = 0;   // Nachlaufzeit der Bewegungsmelder
  if (millis() - occ_t > 1000) {
    occ_t = millis();
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(50))) {
      occupancy_tick();
      esp_zb_lock_release();
    }
  }
  static uint32_t poll_t = 0;   // Messwerte abfragen, stille Geraete ansprechen
  if (millis() - poll_t > 5000) {
    poll_t = millis();
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(50))) {
      poll_tick();
      if (s_ready) chan_tick();
      weak_tick();
      bool deaf = deaf_tick();
      std::vector<String> lines;
      if (deaf) lines = devs_lines();
      esp_zb_lock_release();
      if (deaf) {   // wie Befehl "reboot": Geraeteliste sichern, Meldung absenden, neu starten
        wd_store(s_wd_n + 1);
        if (s_save_due) store_devs(lines);
        Link.flush();
        delay(200);
        ESP.restart();
      }
    }
  }
  if (s_wd_ok) {   // nach einem Waechter-Neustart wieder Empfang
    s_wd_ok = false;
    if (s_wd_n) {
      LOGZ("Taub-Waechter: Empfang wieder da (nach %u Neustart(s))", (unsigned)s_wd_n);
      wd_store(0);
      s_wd_said = false;
    }
  }
  // Geraeteliste speichern: Text unter der Sperre erzeugen, ins Flash erst danach schreiben
  if (s_save_due && (int32_t)(millis() - s_save_due) >= 0 && esp_zb_lock_acquire(pdMS_TO_TICKS(100))) {
    s_save_due = 0;
    std::vector<String> lines = devs_lines();
    esp_zb_lock_release();
    store_devs(lines);
  }
  // Lebenszeichen alle 30 s, damit das Panel ein neu gestartetes Modul bemerkt
  static uint32_t last = 0;
  if (millis() - last > 30000) {
    last = millis();
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(100))) {
      send_info();
      esp_zb_lock_release();
    }
  }
  delay(5);
}

#endif   // ESP32-H2 + ZIGBEE_MODE_ZCZR
