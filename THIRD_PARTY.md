# Fremder Code / Third-party code

## zigbee-herdsman-converters

Die Geräteliste `zb_drivers.bin` (Hersteller, Modelle, Werte, Tuya-Datenpunkte) wird beim Bauen mit
`tools/z2m_drivers.js` aus dem npm-Paket **zigbee-herdsman-converters** erzeugt (Version in `tools/z2m_version.txt`).
Die Umrechnung der Zigbee-Meldungen in `src/zb_conv.inc` ist eine eigene Umsetzung nach dem Vorbild dieses Pakets.

The device list `zb_drivers.bin` (vendors, models, exposed values, Tuya datapoints) is generated at build time by
`tools/z2m_drivers.js` from the npm package **zigbee-herdsman-converters** (version in `tools/z2m_version.txt`).
The message conversion in `src/zb_conv.inc` is an own implementation modelled on that package.

https://github.com/Koenkk/zigbee-herdsman-converters

```
MIT License

Copyright (c) 2018 Koen Kanters

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Espressif ESP Zigbee SDK / Arduino-ESP32

Die Firmware wird mit Arduino-ESP32 (pioarduino) und der Zigbee-Bibliothek von Espressif gebaut; beides wird beim
Bauen geladen und ist nicht Teil dieses Repos (Apache-2.0 bzw. Espressif-Lizenz der vorkompilierten Bibliotheken).

The firmware is built with Arduino-ESP32 (pioarduino) and Espressif's Zigbee library; both are downloaded at build time
and are not part of this repository (Apache-2.0 resp. Espressif's licence for the precompiled libraries).

## ArduinoJson

https://github.com/bblanchon/ArduinoJson – MIT-Lizenz / MIT licence, beim Bauen geladen / downloaded at build time.
