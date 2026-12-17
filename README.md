# ESPHome P4 Vision Bridge (`p4_vision_bridge`)

Eine leistungsfähige **ONVIF- & RTSP-Video-Bridge** für den **Waveshare ESP32-P4-Nano** unter **ESPHome (ESP-IDF)**.  
Das Projekt kombiniert vier Aufgaben in einer einzigen, speicheroptimierten Dual-Core-Pipeline ohne doppeltes Decoding:

1. **ONVIF-Client (SOAP / WS-Security):** Automatische Ermittlung der RTSP-Stream-URI (`GetProfiles` + `GetStreamUri`) sowie optionale **PTZ-Steuerung** (`ContinuousMove` / `Stop`) direkt aus Home Assistant.
2. **RTSP-Ingest (TCP-Interleaved RTP):** Empfängt H.264 Baseline Streams (Single NAL & RFC 6184 `FU-A`) stabil über Ethernet und injiziert `SPS`/`PPS` automatisch vor jedem Keyframe (`IDR`).
3. **Lokale LCD-Anzeige (`p4_video_renderer`):** Übergibt die zusammengesetzten Annex-B H.264 Access Units direkt an `n-IA-hane/esphome-video-renderer` für die Darstellung auf einem MIPI-DSI-Panel über LVGL.
4. **Zero-Copy RTSP-Re-Streaming (`Port 8554`):** Stellt den eingehenden H.264-Stream ohne Neucodierung unter `rtsp://<ESP-IP>:8554/live` für bis zu 3 externe Clients (Home Assistant, Frigate, `go2rtc`, VLC) bereit.
5. **On-Device KI-Erkennung (`esp-dl`):** Decodiert periodisch IDR-Keyframes per `esp_h264`, skaliert sie über den Hardware-Pixel-Accelerator (`PPA`) auf `320x320 RGB888` und meldet erkannte Personen (`person_detected`) und Gesichter (`face_detected`) als native Home Assistant `binary_sensor`-Entitäten.

---

## Systemarchitektur (Dual-Core ESP32-P4)

```text
                       ┌──────────────────────────────────────────┐
                       │         IP-Kamera (LAN / PoE)            │
                       │  ONVIF (Port 80)  +  RTSP H.264 (554)    │
                       └─────────┬──────────────────────┬─────────┘
                                 │                      │
                    SOAP / WS-Security            RTP over TCP
                    (Stream-URI & PTZ)           (H.264 Baseline)
                                 │                      │
                                 ▼                      ▼
┌─────────────────────────────────────────────────────────────────────────┐
│                    Waveshare ESP32-P4-Nano (400 MHz / 32 MB PSRAM)      │
│                                                                         │
│  [Core 0] OnvifClient ──► ermittelt RTSP-URI & sendet PTZ-Befehle       │
│  [Core 0] RTSP Ingest ──► baut Annex-B H.264 Access Units in PSRAM      │
│             ├──► (1) p4_video_renderer ──► MIPI-DSI LCD (LVGL)          │
│             ├──► (2) Outbound RTSP Server (Port 8554, Zero-Copy)        │
│             └──► (3) Keyframe-Kopie (IDR) alle 500 ms                   │
│                         │                                               │
│  [Core 1] AI Worker ────┴─► esp_h264 ─► Hardware PPA (320x320 RGB888)   │
│                                           └─► esp-dl (Person / Face)    │
│                                                 └─► HA binary_sensor    │
└─────────────────────────────────────────────────────────────────────────┘
```

---

## Repository-Struktur

```text
p4_vision_bridge/
├── README.md
├── examples/
│   └── p4-nano-vision-bridge.yaml
└── components/
    └── p4_vision_bridge/
        ├── __init__.py
        ├── idf_component.yml
        ├── onvif_client.h
        ├── onvif_client.cpp
        ├── p4_vision_bridge.h
        └── p4_vision_bridge.cpp
```

---

## Voraussetzungen & Kamera-Einstellungen

* **Hardware:** Waveshare ESP32-P4-Nano (empfohlen: Nutzung des integrierten 100-MBit-Ethernet-Ports IP101 für stabilen gleichzeitigen RTSP-Ein- und Ausgang).
* **Software:** ESPHome `2026.12.0` oder neuer mit `esp-idf`-Framework (`ESP-IDF 6.1.1+`) und aktiviertem 200-MHz-Hex-PSRAM.
* **Kamera-Substream:**
  * **Codec:** **H.264 Baseline Profile** (kein H.265 / HEVC und kein H.264 High Profile mit B-Frames).
  * **Auflösung:** `640x360` oder `800x480` bei `15–20 FPS` (ideal für flüssige LCD-Wiedergabe und KI-Auswertung).
  * **ONVIF:** In der Kamera-Weboberfläche aktivieren und einen Benutzer anlegen.

---

## Schnellstart in ESPHome

### 1. Externe Komponenten einbinden

```yaml
external_components:
  - source: github://n-IA-hane/esphome-video-renderer@main
    components: [video_renderer, p4_video_renderer]
  - source: github://hubecker/p4_vision_bridge@main
    components: [p4_vision_bridge]
```

### 2. Vollständige Beispiel-Konfiguration (`p4-nano-vision-bridge.yaml`)

```yaml
esphome:
  name: p4-nano-vision-bridge
  platformio_options:
    board_build.flash_mode: dio

esp32:
  board: esp32-p4-evboard
  flash_size: 16MB
  cpu_frequency: 400MHz
  framework:
    type: esp-idf
    sdkconfig_options:
      CONFIG_ESP_H264_DUAL_TASK: "y"
      CONFIG_SPIRAM_SPEED_200M: "y"
      CONFIG_SPIRAM_RODATA: "y"

psram:
  mode: hex
  speed: 200MHz

# Stromversorgung fuer MIPI-DSI PHY auf dem Waveshare ESP32-P4-Nano
esp_ldo:
  - channel: 3
    voltage: 2.5V

# Onboard 100M Ethernet (IP101)
ethernet:
  type: IP101
  mdc_pin: GPIO31
  mdio_pin: GPIO52
  power_pin: GPIO51
  clk:
    mode: CLK_EXT_IN
    pin: GPIO50
  phy_addr: 1

# Wichtig fuer ONVIF WS-Security UTC-Zeitstempel
time:
  - platform: sntp
    id: sntp_time

logger:

api:
  encryption:
    key: "DEIN_API_ENCRYPTION_KEY_HIER"

ota:
  - platform: esphome
    password: "DEIN_OTA_PASSWORT_HIER"

external_components:
  - source: github://n-IA-hane/esphome-video-renderer@main
    components: [video_renderer, p4_video_renderer]
  - source: github://hubecker/p4_vision_bridge@main
    components: [p4_vision_bridge]

display:
  - platform: mipi_dsi
    id: dsi_display
    model: WAVESHARE-P4-NANO-10.1 # Bei 5", 7" oder 8" Panel entsprechend anpassen

lvgl:
  on_boot:
    - lambda: |-
        id(p4_renderer).attach_video_container(id(video_surface));
  pages:
    - id: main_page
      widgets:
        - obj:
            id: video_surface
            width: 800
            height: 480
            align: center
            pad_all: 0
            border_width: 0

p4_video_renderer:
  id: p4_renderer
  display_id: dsi_display
  width: 640
  height: 360
  framerate: 20

p4_vision_bridge:
  id: vision_bridge
  # ONVIF-Modus (ermittelt automatisch die RTSP-URI ueber Profile 1 = Sub-Stream):
  onvif_host: "192.168.1.50"
  onvif_port: 80
  onvif_user: "admin"
  onvif_password: "password"
  onvif_profile_index: 1

  # Alternativ direkte RTSP-URL (falls genutzt, onvif_host weglassen):
  # url: "rtsp://admin:password@192.168.1.50:554/h264Preview_01_sub"

  renderer_id: p4_renderer
  enable_restream: true
  restream_port: 8554
  restream_path: "/live"
  detection_interval_ms: 500
  score_threshold: 0.55
  person_detected:
    name: "P4 Person Detected"
  face_detected:
    name: "P4 Face Detected"

# Optionale PTZ-Steuerung via ONVIF in Home Assistant
button:
  - platform: template
    name: "PTZ Links"
    on_press:
      - lambda: 'id(vision_bridge).ptz_move(-0.5, 0.0, 0.0);'
      - delay: 400ms
      - lambda: 'id(vision_bridge).ptz_stop();'
  - platform: template
    name: "PTZ Rechts"
    on_press:
      - lambda: 'id(vision_bridge).ptz_move(0.5, 0.0, 0.0);'
      - delay: 400ms
      - lambda: 'id(vision_bridge).ptz_stop();'
  - platform: template
    name: "PTZ Hoch"
    on_press:
      - lambda: 'id(vision_bridge).ptz_move(0.0, 0.5, 0.0);'
      - delay: 400ms
      - lambda: 'id(vision_bridge).ptz_stop();'
  - platform: template
    name: "PTZ Runter"
    on_press:
      - lambda: 'id(vision_bridge).ptz_move(0.0, -0.5, 0.0);'
      - delay: 400ms
      - lambda: 'id(vision_bridge).ptz_stop();'
```

---

## Konfigurationsparameter (`p4_vision_bridge`)

| Option | Standard | Beschreibung |
| :--- | :--- | :--- |
| `onvif_host` | `""` | IP-Adresse oder Hostname der ONVIF-Kamera. Wenn gesetzt (und `url` leer ist), werden Stream-URI und PTZ-Profil automatisch abgefragt. |
| `onvif_port` | `80` | HTTP/SOAP-Port der Kamera (häufig `80`, `8000` oder `8080`). |
| `onvif_user` | `""` | ONVIF-Benutzername. |
| `onvif_password` | `""` | ONVIF-Passwort (wird per WS-Security SHA-1 Nonce-Digest authentifiziert). |
| `onvif_profile_index` | `1` | Gewähltes ONVIF-Medienprofil (`0` = meist Main-Stream, `1` = meist Sub-Stream). |
| `url` | `""` | Optionale direkte `rtsp://`-URL (falls die Kamera kein ONVIF unterstützt). |
| `renderer_id` | *(Pflicht)* | ID der `p4_video_renderer`-Instanz für die Display-Ausgabe. |
| `enable_restream` | `true` | Aktiviert den integrierten Zero-Copy RTSP-Server. |
| `restream_port` | `8554` | TCP-Port des ausgehenden RTSP-Servers. |
| `restream_path` | `"/live"` | Stream-Pfad für externe Clients. |
| `detection_interval_ms` | `500` | Mindestabstand in Millisekunden zwischen zwei KI-Keyframe-Analysen. |
| `score_threshold` | `0.55` | Erkennungsschwelle (`0.10` – `0.99`) für Personen- und Gesichtserkennung. |
| `person_detected` | *(optional)* | ESPHome `binary_sensor` Konfiguration für erkannte Personen. |
| `face_detected` | *(optional)* | ESPHome `binary_sensor` Konfiguration für erkannte Gesichter. |

---

## Ausgehenden RTSP-Stream testen

Da der integrierte RTSP-Server RTP-over-TCP (Interleaved) verwendet, beim Abruf TCP-Transport aktivieren:

* **VLC Media Player:**
  ```bash
  vlc --rtsp-tcp rtsp://<IP-DES-P4-NANO>:8554/live
  ```
* **FFplay / FFmpeg:**
  ```bash
  ffplay -rtsp_transport tcp rtsp://<IP-DES-P4-NANO>:8554/live
  ```
* **Home Assistant (`go2rtc` / Frigate / Generic Camera):**
  ```text
  rtsp://<IP-DES-P4-NANO>:8554/live#transport=tcp
  ```

---

## Fehlerbehebung

* **ONVIF schlägt fehl:** Prüfe, ob `time: - platform: sntp` aktiv ist (WS-Security benötigt die aktuelle UTC-Uhrzeit) und ob deine Kamera ONVIF unter Port `80` oder z. B. `8000` (Hikvision) bzw. `8080` bereitstellt.
* **Grünes Bild oder keine Anzeige:** Stelle sicher, dass der gewählte Kamera-Stream auf **H.264 Baseline** (nicht H.265) und maximal `800x480` eingestellt ist.
* **Compiler-Hinweis zu `p4_video_renderer`:** Falls eine neuere Version von `esphome-video-renderer` einen abweichenden Methodennamen für die H.264-Übergabe verwendet, passe den Aufruf `renderer_->submit_h264(...)` in `flush_access_unit()` in `p4_vision_bridge.cpp` entsprechend an.

