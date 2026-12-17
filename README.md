# ESPHome P4 Vision Bridge (`p4_vision_bridge`)

ONVIF-Client, TCP-interleaved RTSP-Ingest, Zero-Copy RTSP-Re-Streaming (`Port 8554`) und On-Device KI-Personen-/Gesichtserkennung (`esp-dl`) für den **Waveshare ESP32-P4-Nano** in Kombination mit `p4_video_renderer` (LVGL / MIPI-DSI).

## Einbindung in ESPHome

```yaml
external_components:
  - source: github://n-IA-hane/esphome-video-renderer@main
    components: [video_renderer, p4_video_renderer]
  - source: github://hubecker/p4_vision_bridge@main
    components: [p4_vision_bridge]
```

## Funktionen
- **ONVIF-Client:** Automatische Ermittlung der RTSP-Stream-URI (`GetProfiles` + `GetStreamUri` inkl. WS-Security Digest) sowie PTZ-Steuerung (`ptz_move` / `ptz_stop`).
- **RTSP-Ingest & Re-Stream:** Empfängt H.264 Baseline Streams (Single NAL & FU-A) über TCP-interleaved RTP und stellt sie unter `rtsp://<ip>:8554/live` ohne Neucodierung für bis zu 3 Clients bereit.
- **MIPI-DSI Display:** Übergibt fertige Annex-B Frames direkt an `p4_video_renderer`.
- **On-Device KI (`esp-dl`):** Decodiert Keyframes (`esp_h264`), skaliert per Hardware-`PPA` auf `320x320 RGB888` und aktualisiert die Home Assistant `binary_sensor`-Entitäten `person_detected` und `face_detected`.
