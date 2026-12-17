#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/p4_video_renderer/p4_video_renderer.h"
#include "esphome/core/component.h"
#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "onvif_client.h"

namespace esphome {
namespace p4_vision_bridge {

struct RestreamClient {
  int sock{-1};
  bool playing{false};
  bool waiting_for_idr{true};
  uint16_t seq{1};
};

class P4VisionBridge : public Component {
 public:
  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  void set_renderer(p4_video_renderer::P4VideoRenderer *renderer) { renderer_ = renderer; }
  void set_url(const std::string &url) { url_ = url; }

  void set_onvif(const std::string &host, uint16_t port, const std::string &user,
                 const std::string &pass, int profile_idx) {
    onvif_.configure(host, port, user, pass, profile_idx);
  }

  void set_restream(bool enabled, uint16_t port, const std::string &path) {
    restream_enabled_ = enabled;
    restream_port_ = port;
    restream_path_ = path;
  }

  void set_detection_params(uint32_t interval_ms, float threshold) {
    detection_interval_ms_ = interval_ms;
    score_threshold_ = threshold;
  }

  void set_person_sensor(binary_sensor::BinarySensor *sens) { person_sensor_ = sens; }
  void set_face_sensor(binary_sensor::BinarySensor *sens) { face_sensor_ = sens; }

  // PTZ Steuerung für Home Assistant Lambdas
  bool ptz_move(float pan, float tilt, float zoom) {
    return onvif_.ptz_continuous_move(pan, tilt, zoom);
  }
  bool ptz_stop() { return onvif_.ptz_stop(); }

 protected:
  // Task 1: RTSP Ingest + ONVIF Auflösung (Core 0)
  static void rtsp_ingest_trampoline(void *arg);
  void rtsp_ingest_loop();
  bool parse_rtsp_url(const std::string &url, std::string &user, std::string &pass,
                      std::string &host, uint16_t &port, std::string &path);
  void handle_rtp_packet(const uint8_t *rtp, size_t rtp_len);
  void flush_access_unit(bool is_idr);

  // Task 2: Outbound Zero-Copy RTSP Server (Core 0)
  static void rtsp_server_trampoline(void *arg);
  void rtsp_server_loop();
  void broadcast_nal_to_clients(const uint8_t *nal, size_t len, uint32_t rtp_ts, bool is_idr,
                                bool is_last_nal);

  // Task 3: esp-dl Personen- & Gesichtserkennung (Core 1)
  static void ai_worker_trampoline(void *arg);
  void ai_worker_loop();

  p4_video_renderer::P4VideoRenderer *renderer_{nullptr};
  OnvifClient onvif_;
  std::string url_;

  // Re-Streaming State
  bool restream_enabled_{true};
  uint16_t restream_port_{8554};
  std::string restream_path_{"/live"};
  SemaphoreHandle_t clients_mutex_{nullptr};
  RestreamClient clients_[3];

  // H.264 Access Unit Buffer (PSRAM)
  uint8_t *au_buffer_{nullptr};
  size_t au_capacity_{512 * 1024};
  size_t au_offset_{0};
  uint32_t current_rtp_ts_{0};
  bool au_has_idr_{false};
  std::vector<uint8_t> sps_nal_;
  std::vector<uint8_t> pps_nal_;

  // AI / esp-dl State (PSRAM Keyframe Slot)
  uint32_t detection_interval_ms_{500};
  float score_threshold_{0.55f};
  uint32_t last_ai_submit_ms_{0};
  uint8_t *ai_idr_buffer_{nullptr};
  size_t ai_idr_len_{0};
  SemaphoreHandle_t ai_sem_{nullptr};

  binary_sensor::BinarySensor *person_sensor_{nullptr};
  binary_sensor::BinarySensor *face_sensor_{nullptr};
  std::atomic<bool> person_state_{false};
  std::atomic<bool> face_state_{false};
  bool last_published_person_{false};
  bool last_published_face_{false};
};

}  // namespace p4_vision_bridge
}  // namespace esphome
