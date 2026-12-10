// Zigbee-Modul: Umrechnung wie Zigbee2MQTT – wird in zb_h2.cpp eingebunden (gleicher anonymer Namensraum).
//   Standard-Cluster  -> benannte Werte ("temperature", "state", …)
//   Tuya-Datenpunkte  -> Werte laut Treiberliste (Name, Faktor, Auswahl)
//   IAS-Meldungen     -> contact / occupancy / water_leak / smoke … (laut Treiber)
//   Einstellen ("set")-> Tuya-Datenpunkt, Befehl oder Attribut; occupancy_timeout als Zeitgeber im Modul
// Ausgabe ans Panel: {"t":"state","ieee":…,"p":{name:wert,…}} (wie die Zustandsmeldung von Zigbee2MQTT)

// Zustandsmeldung senden und die Werte beim Geraet merken (Einstellungsseite zeigt den aktuellen Stand)
void send_state(Dev *d, JsonDocument &j) {
  if (d) {
    for (JsonPairConst kv : j["p"].as<JsonObjectConst>()) {
      std::string v;
      serializeJson(kv.value(), v);
      bool hit = false;
      for (auto &x : d->last)
        if (x.first == kv.key().c_str()) {
          x.second = v;
          hit = true;
        }
      if (!hit && d->last.size() < 64) d->last.push_back({kv.key().c_str(), v});
    }
  }
  send(j);
}

uint32_t s_utc = 0, s_utc_ms = 0;   // Uhrzeit vom Panel ({"c":"time"}), fuer den Tuya-Zeitabgleich
int32_t s_tz = 0;                  // Abstand zur UTC in Sekunden

// ---------------------------------------------------------------- Treiber lesen
bool drv_record(uint32_t rec, ZbdRecord &r) {
  if (!s_drv_ok || !rec || rec + sizeof(r) > s_drvh.total) return false;
  memcpy(&r, s_drv + rec, sizeof(r));
  return true;
}
// alle Werte (Exposes) einer Definition: f(Expose, Abstand der Auswahltexte)
template <class F>
void drv_each_expose(uint32_t rec, F f) {
  ZbdRecord r;
  if (!drv_record(rec, r) || r.exp_off == ZBD_NONE) return;
  uint32_t p = r.exp_off;
  for (int i = 0; i < r.n_exposes && p + sizeof(ZbdExpose) <= s_drvh.total; i++) {
    ZbdExpose e;
    memcpy(&e, s_drv + p, sizeof(e));
    if (f(e, p + (uint32_t)sizeof(e))) return;
    p += sizeof(e) + 4 * e.n_values;
  }
}
// hat der Treiber einen Wert dieses Namens? (ohne Treiber: alles erlaubt)
bool drv_has(uint32_t rec, const char *prop) {
  if (!rec) return true;
  bool found = false, any = false;
  drv_each_expose(rec, [&](const ZbdExpose &e, uint32_t) {
    any = true;
    const char *n = drv_str(e.property);
    found = n && !strcmp(n, prop);
    return found;
  });
  // Treiber ohne einzige Eigenschaft (z. B. Zigbee2MQTT-"extend"-Definitionen, die der Generator nicht aufloest):
  // Standardwerte trotzdem melden – sonst fehlt z. B. der Ein/Aus-Zustand einer Steckdose
  return found || !any;
}
// Tuya-Datenpunkt suchen (nach Nummer oder Name)
bool drv_dp(uint32_t rec, int dp, const char *name, ZbdDp &out, uint32_t &map_off) {
  ZbdRecord r;
  if (!drv_record(rec, r) || r.dp_off == ZBD_NONE) return false;
  uint32_t p = r.dp_off;
  for (int i = 0; i < r.n_dps && p + sizeof(ZbdDp) <= s_drvh.total; i++) {
    ZbdDp d;
    memcpy(&d, s_drv + p, sizeof(d));
    const char *n = drv_str(d.name);
    if ((dp >= 0 && d.dp == dp) || (name && n && !strcmp(n, name))) {
      out = d;
      map_off = p + sizeof(d);
      return true;
    }
    p += sizeof(d) + 8 * d.n_map;
  }
  return false;
}
const char *dp_text(uint32_t map_off, int n, int32_t raw) {
  for (int i = 0; i < n; i++) {
    ZbdDpMap m;
    memcpy(&m, s_drv + map_off + 8 * i, sizeof(m));
    if (m.raw == raw) return drv_str(m.text);
  }
  return nullptr;
}
bool dp_raw(uint32_t map_off, int n, const char *text, int32_t &raw) {
  for (int i = 0; i < n; i++) {
    ZbdDpMap m;
    memcpy(&m, s_drv + map_off + 8 * i, sizeof(m));
    const char *t = drv_str(m.text);
    if (t && !strcasecmp(t, text)) {
      raw = m.raw;
      return true;
    }
  }
  return false;
}

// Ein/Aus-Texte eines Ein/Aus-Wertes laut Treiber (z. B. "ON"/"OFF"); false = kein solcher Wert
bool drv_binary(uint32_t rec, const char *prop, std::string &on, std::string &off) {
  bool found = false;
  drv_each_expose(rec, [&](const ZbdExpose &e, uint32_t vals) {
    const char *n = drv_str(e.property);
    if (!n || strcmp(n, prop) || e.type != ZBD_T_BINARY || e.n_values < 2) return false;
    uint32_t o1, o2;
    memcpy(&o1, s_drv + vals, 4);
    memcpy(&o2, s_drv + vals + 4, 4);
    on = drv_str(o1) ? drv_str(o1) : "";
    off = drv_str(o2) ? drv_str(o2) : "";
    found = true;
    return true;
  });
  return found;
}

// ---------------------------------------------------------------- Namen mit Endpunkt ("state_l2" bei Doppelschaltern)
std::string prop_name(const Dev *d, uint8_t ep, uint16_t cl, const char *base) {
  if (!d) return base;
  std::vector<uint8_t> eps;
  for (auto &e : d->eps)
    if (std::find(e.in.begin(), e.in.end(), cl) != e.in.end()) eps.push_back(e.ep);
  if (eps.size() <= 1) return base;
  std::sort(eps.begin(), eps.end());
  size_t idx = std::find(eps.begin(), eps.end(), ep) - eps.begin();
  // Endpunkt-Namen aus dem Treiber (in der Reihenfolge der Werte), sonst l1, l2 …
  std::vector<std::string> names;
  drv_each_expose(d->rec, [&](const ZbdExpose &e, uint32_t) {
    const char *n = drv_str(e.property), *en = drv_str(e.endpoint);
    if (n && en && !strcmp(n, base) && std::find(names.begin(), names.end(), en) == names.end()) names.push_back(en);
    return false;
  });
  std::string sfx = idx < names.size() ? names[idx] : "l" + std::to_string(idx + 1);
  return std::string(base) + "_" + sfx;
}
// "state_l2" -> Endpunkt des 2. Endpunkts mit diesem Cluster (sonst erster mit dem Cluster)
uint8_t ep_for(const Dev *d, uint16_t cl, const std::string &prop) {
  std::vector<uint8_t> eps;
  for (auto &e : d->eps)
    if (std::find(e.in.begin(), e.in.end(), cl) != e.in.end()) eps.push_back(e.ep);
  std::sort(eps.begin(), eps.end());
  if (eps.empty()) return d->eps.empty() ? 1 : d->eps[0].ep;
  size_t us = prop.rfind('_');
  if (us != std::string::npos && eps.size() > 1) {
    std::string sfx = prop.substr(us + 1);
    int n = -1;
    if (sfx.size() > 1 && sfx[0] == 'l' && isdigit((unsigned char)sfx[1])) n = atoi(sfx.c_str() + 1) - 1;
    if (n >= 0 && n < (int)eps.size()) return eps[n];
  }
  return eps[0];
}
std::string base_name(const std::string &prop) {
  size_t us = prop.rfind('_');
  if (us != std::string::npos && us + 2 <= prop.size() && prop[us + 1] == 'l' && isdigit((unsigned char)prop[us + 2]))
    return prop.substr(0, us);
  return prop;
}

// ---------------------------------------------------------------- Zahl aus einem Attribut
bool attr_num(const esp_zb_zcl_attribute_t &a, double &v) {
  const uint8_t *p = (const uint8_t *)a.data.value;
  if (!p) return false;
  auto le = [&](int n) {
    uint64_t x = 0;
    for (int i = n - 1; i >= 0; i--) x = (x << 8) | p[i];
    return x;
  };
  switch ((uint8_t)a.data.type) {
    case 0x10: case 0x08: case 0x18: case 0x20: case 0x30: v = p[0]; return true;
    case 0x09: case 0x19: case 0x21: case 0x31: v = (double)le(2); return true;
    case 0x22: v = (double)le(3); return true;
    case 0x0b: case 0x1b: case 0x23: v = (double)le(4); return true;
    case 0x25: v = (double)le(6); return true;   // uint48 (Energiezaehler)
    case 0x28: v = (int8_t)p[0]; return true;
    case 0x29: v = (int16_t)le(2); return true;
    case 0x2b: v = (int32_t)le(4); return true;
    case 0x39: { float f; memcpy(&f, p, 4); v = f; return true; }
    default: return false;
  }
}
double round_to(double v, int dec) {
  double f = pow(10, dec);
  return round(v * f) / f;
}

// Bewegung: Nachlaufzeit im Modul (wie occupancy_timeout bei Zigbee2MQTT)
void occupancy_seen(Dev *d, const std::string &name, bool on) {
  if (on && d && d->occ_timeout) {
    d->occ_until = millis() + d->occ_timeout * 1000UL;
    d->occ_prop = name;
  }
}

bool multi_ep(const Dev *d, uint16_t cl);

// Aqara/Xiaomi (lumi.*): Zustandsdaten als Liste [Kennung][ZCL-Typ][Wert] in Basic 0xFF01 bzw. 0xFCC0/0x00F7.
// Zuordnung nach zigbee-herdsman-converters (lumi numericAttributes2Payload, MIT) – die Bedeutung von 100/101 haengt
// vom Geraet ab, darum entscheidet der Treiber (welche Werte das Geraet laut Zigbee2MQTT hat).
bool lumi_tlv(Dev *d, uint8_t ep, uint16_t cl, const esp_zb_zcl_attribute_t &a, JsonObject p) {
  const uint8_t *b = (const uint8_t *)a.data.value;
  uint8_t ty0 = (uint8_t)a.data.type;
  if (!b || (ty0 != 0x41 && ty0 != 0x42)) return false;
  int n = b[0], i = 1;
  auto has = [&](const char *x) { return !d || drv_has(d->rec, x); };
  auto put = [&](const char *base, double x, int dec) {
    if (has(base)) p[prop_name(d, ep, cl, base)] = round_to(x, dec);
  };
  while (i + 2 <= n) {
    uint8_t tag = b[i], ty = b[i + 1];
    const uint8_t *v = b + i + 2;
    int len;
    switch (ty) {
      case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: len = 1; break;
      case 0x21: case 0x29: case 0x31: case 0x19: len = 2; break;
      case 0x22: case 0x2a: len = 3; break;
      case 0x23: case 0x2b: case 0x39: case 0x1b: len = 4; break;
      case 0x24: len = 5; break;
      case 0x25: len = 6; break;
      case 0x27: case 0x3a: len = 8; break;
      default: return p.size() > 0;   // unbekannter Typ: Rest nicht lesbar
    }
    if (i + 2 + len > n + 1) break;
    esp_zb_zcl_attribute_t t = {};
    t.data.type = (esp_zb_zcl_attr_type_t)ty;
    t.data.value = (void *)v;
    double x;
    bool num = false;
    if (ty == 0x3a) { double f; memcpy(&f, v, 8); x = f; num = true; }
    else if (ty == 0x24 || ty == 0x27) { uint64_t u = 0; for (int k = len - 1; k >= 0; k--) u = (u << 8) | v[k]; x = (double)u; num = true; }
    else num = attr_num(t, x);
    if (num) switch (tag) {
      case 1:   // Batteriespannung in mV
        put("voltage", x, 0);
        put("battery", x <= 2850 ? 0 : x >= 3000 ? 100 : (x - 2850) * 100.0 / 150.0, 0);
        break;
      case 3: put("device_temperature", x, 0); break;
      case 100:
        if (ty == 0x29 && has("temperature") && d && d->rec) put("temperature", x / 100.0, 2);
        else if (d && d->rec && drv_has(d->rec, "contact")) p[prop_name(d, ep, cl, "contact")] = x == 0;
        else if (d && d->rec && drv_has(d->rec, "water_leak")) p[prop_name(d, ep, cl, "water_leak")] = x == 1;
        else if (d && d->rec && drv_has(d->rec, "state")) p[prop_name(d, ep, cl, "state")] = x ? "ON" : "OFF";
        break;
      case 101: if (d && d->rec && drv_has(d->rec, "humidity")) put("humidity", x / 100.0, 2); break;
      case 102: if (d && d->rec && drv_has(d->rec, "pressure")) put("pressure", x / 100.0, 1); break;
      case 149: put("energy", x, 2); break;
      case 150: put("voltage", x / 10.0, 1); break;
      case 151: put("current", x / 1000.0, 3); break;
      case 152: put("power", x, 1); break;
      default: break;
    }
    i += 2 + len;
  }
  return true;   // auch ohne bekannte Werte: nicht roh weiterreichen (Herzschlag alle ~50 min)
}

// Standard-Cluster -> Werte; liefert false, wenn nichts bekannt war
bool conv_attr(Dev *d, uint8_t ep, uint16_t cl, const esp_zb_zcl_attribute_t &a, JsonObject p) {
  double v;
  bool num = attr_num(a, v);
  uint16_t at = a.id;
  auto put = [&](const char *base, double x, int dec) {
    if (d && !drv_has(d->rec, base)) return;
    p[prop_name(d, ep, cl, base)] = round_to(x, dec);
  };
  auto puts = [&](const char *base, const char *x) {   // Text (Betriebsart, Zustand)
    if (d && !drv_has(d->rec, base)) return;
    p[prop_name(d, ep, cl, base)] = x;
  };
  if ((cl == 0x0000 && at == 0xFF01) || (cl == 0xFCC0 && at == 0x00F7)) return lumi_tlv(d, ep, cl, a, p);
  if (!num) return false;
  switch (cl) {
    case 0x0006:
      if (at == 0x8000 && d && d->rec && drv_has(d->rec, "action")) {   // alte Aqara-Taster: Anzahl Klicks
        static const char *const C[] = {nullptr, "single", "double", "triple", "quadruple"};
        int c = (int)v;
        p["action"] = c >= 1 && c <= 4 ? C[c] : "many";
        return true;
      }
      if (at != 0x0000) return false;
      // Aqara-Tuerkontakt (lumi.sensor_magnet*): meldet ueber Ein/Aus, 0 = geschlossen
      if (d && d->rec && !drv_has(d->rec, "state") && drv_has(d->rec, "contact")) {
        p[prop_name(d, ep, cl, "contact")] = v == 0;
        return true;
      }
      if (!d || drv_has(d->rec, "state")) p[prop_name(d, ep, cl, "state")] = v ? "ON" : "OFF";
      return true;
    case 0x0008:
      if (at != 0x0000) return false;
      put("brightness", v, 0);
      return true;
    case 0x0300:
      if (at == 0x0007) put("color_temp", v, 0);
      else if (at == 0x0003) put("color_x", v / 65535.0, 4);
      else if (at == 0x0004) put("color_y", v / 65535.0, 4);
      else if (at == 0x0000) put("hue", v * 360.0 / 254.0, 0);
      else if (at == 0x0001) put("saturation", v * 100.0 / 254.0, 0);
      else if (at == 0x0001) put("saturation", v * 100.0 / 254.0, 0);
      else return false;
      return true;
    case 0x0402: if (at != 0) return false; put("temperature", v / 100.0, 2); return true;
    case 0x0405: if (at != 0) return false; put("humidity", v / 100.0, 2); return true;
    case 0x0403: if (at != 0) return false; put("pressure", v, 1); return true;
    case 0x0400:
      if (at != 0) return false;
      put("illuminance", v > 0 ? pow(10, (v - 1) / 10000.0) : 0, 0);
      return true;
    case 0x0406: {
      if (at != 0) return false;
      bool on = ((int)v) & 1;
      std::string n = prop_name(d, ep, cl, "occupancy");
      p[n] = on;
      occupancy_seen(d, n, on);
      return true;
    }
    case 0x0001:
      if (at == 0x0021) put("battery", v / 2.0, 0);
      else if (at == 0x0020) put("voltage", v * 100.0, 0);   // mV wie Zigbee2MQTT
      else return false;
      return true;
    case 0x0B04:
      if (at == 0x050B) put("power", v, 1);
      else if (at == 0x0505) put("voltage", v, 1);
      else if (at == 0x0508) put("current", v / 1000.0, 3);
      else return false;
      return true;
    case 0x0702:
      if (at != 0x0000) return false;
      put("energy", v / 1000.0, 3);   // ueblicher Teiler; geraeteeigene Teiler folgen mit den Treibern
      return true;
    case 0x0102:
      if (at != 0x0008) return false;
      put("position", 100 - v, 0);
      return true;
    case 0x0201:
      if (at == 0x0000) put("local_temperature", v / 100.0, 2);
      else if (at == 0x0012) {   // Zigbee2MQTT nennt ihn je nach Geraet so oder so – den nehmen, den der Treiber kennt
        bool occ = d && d->rec && drv_has(d->rec, "occupied_heating_setpoint");
        put(occ ? "occupied_heating_setpoint" : "current_heating_setpoint", v / 100.0, 2);
      } else if (at == 0x001C) {   // Betriebsart (wie Zigbee2MQTT system_mode)
        static const char *const M[] = {"off", "auto", nullptr, "cool", "heat", "emergency_heating", "precooling",
                                        "fan_only", "dry", "sleep"};
        int m = (int)v;
        if (m < 0 || m > 9 || !M[m]) return false;
        puts("system_mode", M[m]);
      } else if (at == 0x0029) {   // was es gerade tut (Bit 0 heizt, Bit 1 kuehlt, Bit 2 Geblaese)
        int b = (int)v;
        puts("running_state", (b & 0x0001) || (b & 0x0008) ? "heat" : (b & 0x0002) || (b & 0x0010) ? "cool" : (b & 0x0004) ? "fan_only" : "idle");
      } else return false;
      return true;
    case 0x0101:   // Tuerschloss: 0 nicht ganz verriegelt, 1 verriegelt, 2 entriegelt
      if (at != 0x0000) return false;
      puts("lock_state", (int)v == 1 ? "locked" : (int)v == 2 ? "unlocked" : "not_fully_locked");
      puts("state", (int)v == 1 ? "LOCK" : "UNLOCK");
      return true;
    case 0x0202: {   // Luefter: Betriebsart
      if (at != 0x0000) return false;
      static const char *const F[] = {"off", "low", "medium", "high", "on", "auto", "smart"};
      int m = (int)v;
      if (m < 0 || m > 6) return false;
      puts("fan_mode", F[m]);
      puts("fan_state", m == 0 ? "OFF" : "ON");
      return true;
    }
    case 0x0012: {   // Mehrfachzustand: Aqara-Taster/Wuerfel melden Klicks hier (wie Zigbee2MQTT lumi_action_multistate)
      if (at != 0x0055) return false;
      if (d && d->rec && !drv_has(d->rec, "action")) return false;
      int c = (int)v;
      const char *act = c == 0 ? "hold" : c == 1 ? "single" : c == 2 ? "double" : c == 3 ? "triple" : c == 16 ? "hold"
                      : c == 17 ? "release" : c == 18 ? "shake" : c == 255 ? "release" : nullptr;
      if (!act) return false;
      std::string val = act;   // Doppeltaster (WXKG02LM u. ae.): Endpunkt 1 links, 2 rechts, 3 beide
      if (multi_ep(d, cl) && ep >= 1 && ep <= 3) val += ep == 1 ? "_left" : ep == 2 ? "_right" : "_both";
      p["action"] = val;
      return true;
    }
    case 0x000C:
      if (at != 0x0055) return false;
      put("present_value", v, 2);
      return true;
    default:
      return false;
  }
}

// IAS-Zone (Kontakt, Bewegung, Wasser, Rauch …): Bit 0 = Alarm, Bit 2 = Sabotage, Bit 3 = Batterie schwach
void conv_zone(Dev *d, uint8_t ep, uint16_t st, JsonObject p) {
  bool alarm = st & 1;
  bool any = false;
  static const char *KINDS[] = {"contact", "occupancy", "water_leak", "smoke", "gas", "carbon_monoxide", "vibration",
                                "presence", "alarm"};
  for (const char *k : KINDS) {
    if (!d || !d->rec || !drv_has(d->rec, k)) continue;
    std::string n = prop_name(d, ep, 0x0500, k);
    bool val = !strcmp(k, "contact") ? !alarm : alarm;   // Kontakt: true = geschlossen (wie Zigbee2MQTT)
    p[n] = val;
    if (!strcmp(k, "occupancy")) occupancy_seen(d, n, val);
    any = true;
  }
  if (!any) p["alarm"] = alarm;
  if (!d || !d->rec || drv_has(d->rec, "tamper")) p["tamper"] = (bool)(st & 4);
  if (!d || !d->rec || drv_has(d->rec, "battery_low")) p["battery_low"] = (bool)(st & 8);
}

// ---------------------------------------------------------------- Tuya (Cluster 0xEF00)
uint16_t s_tuya_seq = 0;

void tuya_send(uint16_t nwk, uint8_t ep, uint8_t cmd, const uint8_t *pl, size_t n) {
  esp_zb_zcl_custom_cluster_cmd_t x = {};
  x.zcl_basic_cmd.dst_addr_u.addr_short = nwk;
  x.zcl_basic_cmd.dst_endpoint = ep;
  x.zcl_basic_cmd.src_endpoint = COORD_EP;
  x.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
  x.profile_id = ESP_ZB_AF_HA_PROFILE_ID;
  x.cluster_id = 0xEF00;
  x.direction = ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV;
  x.custom_cmd_id = cmd;
  x.data.type = ESP_ZB_ZCL_ATTR_TYPE_SET;
  x.data.size = n;
  x.data.value = n ? (void *)pl : nullptr;
  esp_zb_zcl_custom_cluster_cmd_req(&x);
}
// alle Datenpunkte abfragen (nach dem Anlernen)
void tuya_query(const Dev &d) {
  uint8_t ep = ep_for(&d, 0xEF00, "");
  tuya_send(d.nwk, ep, 0x03, nullptr, 0);
}
// Uhrzeit an das Geraet (Anfrage 0x24): Laenge (u16 LE) + UTC + Ortszeit (je u32 BE)
void tuya_time(const Dev *d, uint8_t ep) {
  if (!d || !s_utc) return;
  uint32_t now = s_utc + (millis() - s_utc_ms) / 1000;
  uint32_t loc = now + s_tz;
  uint8_t b[10] = {8, 0, (uint8_t)(now >> 24), (uint8_t)(now >> 16), (uint8_t)(now >> 8), (uint8_t)now,
                   (uint8_t)(loc >> 24), (uint8_t)(loc >> 16), (uint8_t)(loc >> 8), (uint8_t)loc};
  tuya_send(d->nwk, ep, 0x24, b, sizeof(b));
}

// Datenpunkte einer Tuya-Meldung umrechnen
void tuya_in(Dev *d, uint8_t ep, uint8_t cmd, const uint8_t *b, uint16_t n, JsonObject p) {
  if (cmd == 0x24) {
    tuya_time(d, ep);
    return;
  }
  if (!(cmd == 0x01 || cmd == 0x02 || cmd == 0x06)) return;
  size_t i = 2;   // Folgenummer ueberspringen
  while (i + 4 <= n) {
    uint8_t dp = b[i], type = b[i + 1];
    uint16_t len = (b[i + 2] << 8) | b[i + 3];
    i += 4;
    if (i + len > n) break;
    const uint8_t *v = b + i;
    i += len;
    bool isnum = type == 0x01 || type == 0x02 || type == 0x04 || type == 0x05;
    int32_t raw = 0;
    if (isnum)
      for (int k = 0; k < len && k < 4; k++) raw = (raw << 8) | v[k];
    auto hex = [&]() {
      std::string s;
      char h[3];
      for (int k = 0; k < len; k++) {
        snprintf(h, sizeof(h), "%02x", v[k]);
        s += h;
      }
      return s;
    };
    ZbdDp dpi;
    uint32_t mo;
    if (d && drv_dp(d->rec, dp, nullptr, dpi, mo) && drv_str(dpi.name)) {
      std::string name = drv_str(dpi.name);
      const char *t;
      switch (dpi.kind) {
        case ZBD_DP_NUMBER: p[name] = isnum ? round_to(raw * dpi.factor, 3) : 0; break;
        case ZBD_DP_BOOL:
          t = dp_text(mo, dpi.n_map, raw);
          p[name] = t ? !strcmp(t, "true") : raw != 0;
          break;
        case ZBD_DP_ENUM:
          t = dp_text(mo, dpi.n_map, raw);
          if (t) p[name] = t;
          else p[name] = raw;
          break;
        default: {
          std::string on, off;
          if (type == 0x01 && drv_binary(d->rec, name.c_str(), on, off)) {   // Ein/Aus laut Treiber ("ON"/"OFF", true/false)
            const std::string &txt = raw ? on : off;
            if (txt == "true" || txt == "false") p[name] = txt == "true";
            else p[name] = txt;
          } else if (isnum) p[name] = raw;
          else if (type == 0x03) p[name] = std::string((const char *)v, len);
          else p[name] = hex();
          break;
        }
      }
      if (name == "occupancy" || name == "presence") occupancy_seen(d, name, p[name].as<bool>());
    } else {
      std::string name = "dp_" + std::to_string(dp);
      if (isnum) p[name] = raw;
      else p[name] = hex();
    }
  }
}

// Tuya-Datenpunkt schreiben: Datentyp aus der Treiberliste (ZbdDp.reserved), sonst aus der Art abgeleitet
bool tuya_set(Dev *d, const char *name, JsonVariantConst val, std::string &err) {
  ZbdDp dpi;
  uint32_t mo;
  if (!drv_dp(d->rec, -1, name, dpi, mo)) return false;
  uint8_t type = dpi.reserved ? dpi.reserved
                              : dpi.kind == ZBD_DP_NUMBER ? 0x02 : dpi.kind == ZBD_DP_BOOL ? 0x01 : 0x04;
  int32_t raw = 0;
  if (dpi.kind == ZBD_DP_NUMBER) {
    if (!val.is<double>()) { err = "Zahl erwartet"; return true; }
    raw = (int32_t)lround(val.as<double>() / (dpi.factor ? dpi.factor : 1));
  } else if (dpi.kind == ZBD_DP_BOOL || dpi.kind == ZBD_DP_ENUM) {
    std::string t = val.is<bool>() ? (val.as<bool>() ? "true" : "false")
                    : val.is<const char *>() ? val.as<const char *>() : std::to_string(val.as<long>());
    if (t == "ON" || t == "on") t = dpi.kind == ZBD_DP_BOOL ? "true" : t;
    if (t == "OFF" || t == "off") t = dpi.kind == ZBD_DP_BOOL ? "false" : t;
    if (!dp_raw(mo, dpi.n_map, t.c_str(), raw)) { err = "unbekannter Wert \"" + t + "\""; return true; }
  } else {
    std::string on, off;
    if (drv_binary(d->rec, name, on, off)) {   // Ein/Aus-Wert ohne erkannte Umrechnung: als Tuya-bool schreiben
      std::string tv = val.is<bool>() ? (val.as<bool>() ? "true" : "false") : val.is<const char *>() ? val.as<const char *>() : "";
      if (tv == on || tv == "true") raw = 1;
      else if (tv == off || tv == "false") raw = 0;
      else { err = "\"" + on + "\" oder \"" + off + "\" erwartet"; return true; }
      type = 0x01;
    } else {
      if (!val.is<long>()) { err = "Datenpunkt unbekannter Art"; return true; }
      raw = val.as<long>();
    }
  }
  uint8_t b[12];
  size_t n = 0;
  s_tuya_seq++;
  b[n++] = s_tuya_seq & 0xFF;   // Folgenummer
  b[n++] = s_tuya_seq >> 8;
  b[n++] = dpi.dp;
  b[n++] = type;
  if (type == 0x02) {
    b[n++] = 0; b[n++] = 4;
    b[n++] = raw >> 24; b[n++] = raw >> 16; b[n++] = raw >> 8; b[n++] = raw;
  } else {
    b[n++] = 0; b[n++] = 1;
    b[n++] = (uint8_t)raw;
  }
  tuya_send(d->nwk, ep_for(d, 0xEF00, ""), 0x00, b, n);
  return true;
}

// ---------------------------------------------------------------- Einstellen (Standardgeraete)
void write_attr(const Dev *d, uint8_t ep, uint16_t cl, uint16_t at, uint8_t type, void *val, uint16_t size) {
  esp_zb_zcl_attribute_t a = {};
  a.id = at;
  a.data.type = (esp_zb_zcl_attr_type_t)type;
  a.data.size = size;
  a.data.value = val;
  esp_zb_zcl_write_attr_cmd_t w = {};
  w.zcl_basic_cmd.dst_addr_u.addr_short = d->nwk;
  w.zcl_basic_cmd.dst_endpoint = ep;
  w.zcl_basic_cmd.src_endpoint = COORD_EP;
  w.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
  w.clusterID = cl;
  w.attr_number = 1;
  w.attr_field = &a;
  esp_zb_zcl_write_attr_cmd_req(&w);
}

bool has_cluster(const Dev *d, uint16_t cl) {
  for (auto &e : d->eps)
    if (std::find(e.in.begin(), e.in.end(), cl) != e.in.end()) return true;
  return false;
}
// beliebiger ZCL-Befehl an den Server-Cluster eines Geraets (Rollo, Schloss)
void raw_cmd(const Dev *d, uint8_t ep, uint16_t cl, uint8_t id, const uint8_t *pl, size_t n) {
  static uint8_t buf[16];
  n = std::min(n, sizeof(buf));
  if (n) memcpy(buf, pl, n);
  esp_zb_zcl_custom_cluster_cmd_t x = {};
  x.zcl_basic_cmd.dst_addr_u.addr_short = d->nwk;
  x.zcl_basic_cmd.dst_endpoint = ep;
  x.zcl_basic_cmd.src_endpoint = COORD_EP;
  x.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
  x.profile_id = ESP_ZB_AF_HA_PROFILE_ID;
  x.cluster_id = cl;
  x.direction = ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV;
  x.custom_cmd_id = id;
  x.data.type = ESP_ZB_ZCL_ATTR_TYPE_SET;   // Rohdaten unveraendert senden
  x.data.size = n;
  x.data.value = n ? buf : nullptr;
  esp_zb_zcl_custom_cluster_cmd_req(&x);
}
int index_of(const char *const *list, int n, const std::string &v) {
  for (int i = 0; i < n; i++)
    if (list[i] && !strcasecmp(list[i], v.c_str())) return i;
  return -1;
}

// ein Wert setzen; leerer Fehlertext = erledigt
std::string set_one(Dev *d, const std::string &prop, JsonVariantConst val) {
  std::string err;
  if (d->rec && tuya_set(d, prop.c_str(), val, err)) return err;   // Tuya-Datenpunkt mit diesem Namen
  std::string base = base_name(prop);
  if (base == "measurement_poll_interval") {   // je Geraet, 0 = nie abfragen, 1..9 -> 10 s
    int v = constrain((int)(val | 60), 0, 3600);
    if (v && v < 10) v = 10;
    d->poll_s = (int16_t)v;
    save_devs();
    return "";
  }
  if (base == "occupancy_timeout") {
    d->occ_timeout = (uint16_t)constrain((int)(val | 0), 0, 3600);
    save_devs();
    return "";
  }
  // Rollo (Cluster 0x0102) und Schloss (0x0101) ueber "state" wie bei Zigbee2MQTT: OPEN/CLOSE/STOP bzw. LOCK/UNLOCK
  if (base == "state" && val.is<const char *>()) {
    std::string s = val.as<const char *>();
    for (auto &c : s) c = toupper((unsigned char)c);
    if ((s == "OPEN" || s == "CLOSE" || s == "STOP") && has_cluster(d, 0x0102)) {
      raw_cmd(d, ep_for(d, 0x0102, prop), 0x0102, s == "OPEN" ? 0x00 : s == "CLOSE" ? 0x01 : 0x02, nullptr, 0);
      return "";
    }
    if ((s == "LOCK" || s == "UNLOCK") && has_cluster(d, 0x0101)) {
      static const uint8_t pin0[] = {0x00};   // ohne PIN-Code (Octet-String der Laenge 0)
      raw_cmd(d, ep_for(d, 0x0101, prop), 0x0101, s == "LOCK" ? 0x00 : 0x01, pin0, 1);
      return "";
    }
  }
  if (base == "system_mode" && has_cluster(d, 0x0201)) {
    static const char *const M[] = {"off", "auto", nullptr, "cool", "heat", "emergency_heating", "precooling",
                                    "fan_only", "dry", "sleep"};
    int m = index_of(M, 10, val | "");
    if (m < 0) return "unbekannte Betriebsart";
    uint8_t b = (uint8_t)m;
    write_attr(d, ep_for(d, 0x0201, prop), 0x0201, 0x001C, 0x30, &b, 1);
    return "";
  }
  if ((base == "fan_mode" || base == "fan_state") && has_cluster(d, 0x0202)) {
    static const char *const F[] = {"off", "low", "medium", "high", "on", "auto", "smart"};
    std::string v = val.is<const char *>() ? val.as<const char *>() : (val.as<bool>() ? "ON" : "OFF");
    int m = base == "fan_state" ? (!strcasecmp(v.c_str(), "OFF") ? 0 : 4) : index_of(F, 7, v);
    if (m < 0) return "unbekannte Luefterstufe";
    uint8_t b = (uint8_t)m;
    write_attr(d, ep_for(d, 0x0202, prop), 0x0202, 0x0000, 0x30, &b, 1);
    return "";
  }
  if (base == "state") {
    std::string s = val.is<const char *>() ? val.as<const char *>() : (val.as<bool>() ? "ON" : "OFF");
    switch_req(d->nwk, ep_for(d, 0x0006, prop), (s == "ON" || s == "on") ? 0x01 : (s == "TOGGLE" || s == "toggle") ? 0x02 : 0x00);
    return "";
  }
  if (base == "brightness") {
    esp_zb_zcl_move_to_level_cmd_t m = {};
    m.zcl_basic_cmd.dst_addr_u.addr_short = d->nwk;
    m.zcl_basic_cmd.dst_endpoint = ep_for(d, 0x0008, prop);
    m.zcl_basic_cmd.src_endpoint = COORD_EP;
    m.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    m.level = (uint8_t)constrain((int)(val | 0), 0, 254);
    m.transition_time = 5;
    esp_zb_zcl_level_move_to_level_with_onoff_cmd_req(&m);
    return "";
  }
  if (base == "color_temp") {
    esp_zb_zcl_color_move_to_color_temperature_cmd_t c = {};
    c.zcl_basic_cmd.dst_addr_u.addr_short = d->nwk;
    c.zcl_basic_cmd.dst_endpoint = ep_for(d, 0x0300, prop);
    c.zcl_basic_cmd.src_endpoint = COORD_EP;
    c.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    c.color_temperature = (uint16_t)constrain((int)(val | 0), 50, 1000);
    c.transition_time = 5;
    esp_zb_zcl_color_move_to_color_temperature_cmd_req(&c);
    return "";
  }
  if (base == "color") {   // wie Zigbee2MQTT: {"hue":0..360,"saturation":0..100} (bzw. "h"/"s")
    esp_zb_color_move_to_hue_saturation_cmd_t c = {};
    c.zcl_basic_cmd.dst_addr_u.addr_short = d->nwk;
    c.zcl_basic_cmd.dst_endpoint = ep_for(d, 0x0300, prop);
    c.zcl_basic_cmd.src_endpoint = COORD_EP;
    c.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    float h = val["hue"] | (val["h"] | 0.0f), s = val["saturation"] | (val["s"] | 100.0f);
    c.hue = (uint8_t)constrain((int)lroundf(h * 254.0f / 360.0f), 0, 254);
    c.saturation = (uint8_t)constrain((int)lroundf(s * 254.0f / 100.0f), 0, 254);
    c.transition_time = 5;
    esp_zb_zcl_color_move_to_hue_and_saturation_cmd_req(&c);
    return "";
  }
  if (base == "position") {
    uint8_t pct = (uint8_t)(100 - constrain((int)(val | 0), 0, 100));
    esp_zb_zcl_window_covering_cluster_send_cmd_req_t w = {};
    w.zcl_basic_cmd.dst_addr_u.addr_short = d->nwk;
    w.zcl_basic_cmd.dst_endpoint = ep_for(d, 0x0102, prop);
    w.zcl_basic_cmd.src_endpoint = COORD_EP;
    w.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    w.cmd_id = ESP_ZB_ZCL_CMD_WINDOW_COVERING_GO_TO_LIFT_PERCENTAGE;
    w.value = &pct;
    esp_zb_zcl_window_covering_cluster_send_cmd_req(&w);
    return "";
  }
  if (base == "current_heating_setpoint" || base == "occupied_heating_setpoint") {
    int16_t t = (int16_t)lround((val | 0.0) * 100);
    write_attr(d, ep_for(d, 0x0201, prop), 0x0201, 0x0012, 0x29, &t, 2);
    return "";
  }
  return "\"" + prop + "\" laesst sich (noch) nicht einstellen";
}

// Nachlaufzeit abgelaufen: Bewegung zuruecksetzen (aus loop(), unter esp_zb_lock)
void occupancy_tick() {
  for (auto &d : s_devs) {
    if (!d.occ_until || (int32_t)(millis() - d.occ_until) < 0) continue;
    d.occ_until = 0;
    JsonDocument j;
    j["t"] = "state";
    j["ieee"] = ieee_str(d.ieee);
    j["p"][d.occ_prop.empty() ? "occupancy" : d.occ_prop] = false;
    send_state(&d, j);
  }
}

// ---------------------------------------------------------------- Einstellungsseite ("config")
// je einstellbarem Wert eine Zeile {"t":"cfg",…}, am Ende {"t":"cfg_end"} – das Panel haelt die Liste nur, solange
// die Seite offen ist (spart RAM im Panel)
void send_config(Dev *d) {
  std::string ieee = ieee_str(d->ieee);
  int n = 0;
  auto cur = [&](const char *name, JsonDocument &j) {
    for (auto &x : d->last)
      if (x.first == name) {
        JsonDocument v;
        if (!deserializeJson(v, x.second)) j["cur"] = v.as<JsonVariantConst>();
      }
  };
  bool occ = false;
  drv_each_expose(d->rec, [&](const ZbdExpose &e, uint32_t vals) {
    const char *name = drv_str(e.property);
    if (!name) return false;
    if (!strcmp(name, "occupancy")) occ = true;
    if (!(e.access & ZBD_A_SET)) return false;
    JsonDocument j;
    j["t"] = "cfg";
    j["ieee"] = ieee;
    j["n"] = name;
    j["ty"] = e.type;
    j["g"] = e.group;
    if (const char *u = drv_str(e.unit)) j["u"] = u;
    if (e.type == ZBD_T_NUMERIC) {
      j["mi"] = e.min;
      j["ma"] = e.max;
      if (e.step) j["st"] = e.step;
    }
    if (e.n_values) {
      JsonArray v = j["v"].to<JsonArray>();
      for (int i = 0; i < e.n_values; i++) {
        uint32_t o;
        memcpy(&o, s_drv + vals + 4 * i, 4);
        if (const char *t = drv_str(o)) v.add(t);
      }
    }
    cur(name, j);
    send(j);
    n++;
    return false;
  });
  if (occ || !d->rec) {   // Nachlaufzeit fuer Bewegungsmelder (im Modul, wie occupancy_timeout bei Zigbee2MQTT)
    bool has = false;
    for (auto &e : d->eps) has |= std::find(e.in.begin(), e.in.end(), 0x0406) != e.in.end() ||
                                  std::find(e.in.begin(), e.in.end(), 0x0500) != e.in.end();
    if (occ || has) {
      JsonDocument j;
      j["t"] = "cfg";
      j["ieee"] = ieee;
      j["n"] = "occupancy_timeout";
      j["ty"] = ZBD_T_NUMERIC;
      j["u"] = "s";
      j["mi"] = 0;
      j["ma"] = 3600;
      j["st"] = 1;
      j["cur"] = d->occ_timeout;
      send(j);
      n++;
    }
  }
  {   // Messwerte abfragen (Dosen mit Strommessung, die Leistung/Zaehler nicht selbst melden)
    bool battery = false, meter = false;
    for (auto &e : d->eps)
      for (uint16_t c : e.in) {
        if (c == 0x0001) battery = true;
        else if (c == 0x0B04 || c == 0x0702) meter = true;
      }
    if (meter && !battery) {
      JsonDocument j;
      j["t"] = "cfg";
      j["ieee"] = ieee;
      j["n"] = "measurement_poll_interval";
      j["ty"] = ZBD_T_NUMERIC;
      j["u"] = "s";
      j["mi"] = 0;
      j["ma"] = 3600;
      j["st"] = 1;
      j["cur"] = d->poll_s >= 0 ? (int)d->poll_s : (int)s_poll_s;
      send(j);
      n++;
    }
  }
  JsonDocument e;
  e["t"] = "cfg_end";
  e["ieee"] = ieee;
  e["n"] = n;
  send(e);
}

// ---------------------------------------------------------------- Befehle von Schaltern und Fernbedienungen
// Tasten senden keine Attribute, sondern Befehle an den Koordinator. Daraus wird "action" wie bei Zigbee2MQTT:
//   Tuya-Taster (TS004x): Befehl 0xFD im Ein/Aus-Cluster, 0 = kurz, 1 = doppelt, 2 = lang -> "1_single" …
//   Standard: on/off/toggle, brightness_move_up/down, brightness_step_up/down, brightness_stop,
//             color_temperature_move/step_up/down, recall_<szene>
// Mehrere Endpunkte (mehrere Tasten): Endpunktnummer vorn ("2_single") bzw. hinten ("on_2").
struct CmdSeen {
  uint16_t nwk;
  uint8_t tsn, ep;
  uint16_t cl;
  uint8_t cmd;
  uint32_t ms;
};
CmdSeen s_cmd_last[8];   // Wiederholungen derselben Meldung (gleiche Folgenummer) verwerfen
uint8_t s_cmd_pos = 0;

bool cmd_repeat(uint16_t nwk, uint8_t tsn, uint8_t ep, uint16_t cl, uint8_t cmd) {
  uint32_t now = millis();
  for (auto &x : s_cmd_last)
    if (x.ms && now - x.ms < 3000 && x.nwk == nwk && x.tsn == tsn && x.ep == ep && x.cl == cl && x.cmd == cmd) return true;
  s_cmd_last[s_cmd_pos++ % 8] = {nwk, tsn, ep, cl, cmd, now};
  return false;
}

bool multi_ep(const Dev *d, uint16_t cl) {
  if (!d) return false;
  int n = 0;
  for (auto &e : d->eps)
    if (std::find(e.in.begin(), e.in.end(), cl) != e.in.end() || std::find(e.out.begin(), e.out.end(), cl) != e.out.end())
      n++;
  return n > 1;
}

// liefert true, wenn eine Aktion erkannt wurde
bool conv_command(Dev *d, uint8_t ep, uint16_t cl, uint8_t cmd, const uint8_t *b, uint16_t n, JsonObject p) {
  std::string act;
  bool multi = multi_ep(d, cl);
  auto sfx = [&](const std::string &a) { return multi ? a + "_" + std::to_string(ep) : a; };
  if (cl == 0x0006) {
    if (cmd == 0xFD && n >= 1) {   // Tuya-Taster
      static const char *K[] = {"single", "double", "hold"};
      act = std::to_string(ep) + "_" + (b[0] < 3 ? K[b[0]] : std::to_string(b[0]));
      if (d) d->tuya_btn = true;
    } else if (d && d->tuya_btn && cmd <= 0x02) {
      return false;   // Tuya-Taster schicken nach dem Tastendruck noch Ein/Aus/Umschalten – wie Zigbee2MQTT ignorieren
    } else if (cmd == 0x00) act = sfx("off");
    else if (cmd == 0x01) act = sfx("on");
    else if (cmd == 0x02) act = sfx("toggle");
    else if (cmd == 0x40) act = sfx("off");   // Aus mit Effekt
    else if (cmd == 0x42) act = sfx("on");    // Ein mit Zeit
    else return false;
  } else if (cl == 0x0008) {
    uint8_t c = cmd & 0x07;   // 0x04..0x07 = dieselben Befehle "mit Ein/Aus"
    if (c == 0x00) {
      act = sfx("brightness_move_to_level");
      if (n >= 1) p["action_level"] = b[0];
    } else if (c == 0x01) act = sfx(n >= 1 && b[0] ? "brightness_move_down" : "brightness_move_up");
    else if (c == 0x02) {
      act = sfx(n >= 1 && b[0] ? "brightness_step_down" : "brightness_step_up");
      if (n >= 2) p["action_step_size"] = b[1];
    } else if (c == 0x03) act = sfx("brightness_stop");
    else return false;
  } else if (cl == 0x0300) {
    if (cmd == 0x0A) {
      act = sfx("color_temperature_move");
      if (n >= 2) p["action_color_temperature"] = b[0] | (b[1] << 8);
    } else if (cmd == 0x4B) act = sfx(n >= 1 && b[0] == 3 ? "color_temperature_move_down" : n >= 1 && b[0] == 1 ? "color_temperature_move_up" : "color_temperature_move_stop");
    else if (cmd == 0x4C) act = sfx(n >= 1 && b[0] == 3 ? "color_temperature_step_down" : "color_temperature_step_up");
    else if (cmd == 0x47) act = sfx("color_temperature_move_stop");
    else return false;
  } else if (cl == 0x0005) {
    if (cmd == 0x05 && n >= 3) act = "recall_" + std::to_string(b[2]);   // Szene aufrufen (Gruppe, Szene)
    else return false;
  } else {
    return false;
  }
  p["action"] = act;
  return true;
}
