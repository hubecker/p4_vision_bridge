#include "p4_vision_bridge.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"

#include "esp_h264_dec.h"
#include "esp_h264_dec_sw.h"
#include "human_face_detect.hpp"
#include "pedestrian_detect.hpp"

namespace esphome {
namespace p4_vision_bridge {

static const char *const TAG = "p4_vision_bridge";
static const std::array<uint8_t, 4> ANNEXB_START_CODE = {0x00, 0x00, 0x00, 0x01};

void P4VisionBridge::setup() {
  au_buffer_ = static_cast<uint8_t *>(
      heap_caps_aligned_alloc(64, au_capacity_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  ai_idr_buffer_ = static_cast<uint8_t *>(
      heap_caps_aligned_alloc(64, au_capacity_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

  if (!au_buffer_ || !ai_idr_buffer_) {
    ESP_LOGE(TAG, "PSRAM buffer allocation failed!");
    this->mark_failed();
    return;
  }

  clients_mutex_ = xSemaphoreCreateMutex();
  ai_sem_ = xSemaphoreCreateBinary();

  xTaskCreatePinnedToCore(rtsp_ingest_trampoline, "p4_rtsp_in", 8192, this, 5, nullptr, 0);
  if (restream_enabled_) {
    xTaskCreatePinnedToCore(rtsp_server_trampoline, "p4_rtsp_out", 6144, this, 4, nullptr, 0);
  }
  if (person_sensor_ != nullptr || face_sensor_ != nullptr) {
    xTaskCreatePinnedToCore(ai_worker_trampoline, "p4_ai_dl", 12288, this, 3, nullptr, 1);
  }
}

void P4VisionBridge::loop() {
  if (person_sensor_ != nullptr) {
    bool cur = person_state_.load();
    if (cur != last_published_person_) {
      last_published_person_ = cur;
      person_sensor_->publish_state(cur);
    }
  }
  if (face_sensor_ != nullptr) {
    bool cur = face_state_.load();
    if (cur != last_published_face_) {
      last_published_face_ = cur;
      face_sensor_->publish_state(cur);
    }
  }
}

void P4VisionBridge::rtsp_ingest_trampoline(void *arg) {
  static_cast<P4VisionBridge *>(arg)->rtsp_ingest_loop();
}

bool P4VisionBridge::parse_rtsp_url(const std::string &url, std::string &user, std::string &pass,
                                    std::string &host, uint16_t &port, std::string &path) {
  const std::string prefix = "rtsp://";
  if (url.rfind(prefix, 0) != 0) return false;

  std::string rest = url.substr(prefix.size());
  size_t slash_pos = rest.find('/');
  std::string authority = (slash_pos == std::string::npos) ? rest : rest.substr(0, slash_pos);
  path = (slash_pos == std::string::npos) ? "/" : rest.substr(slash_pos);

  size_t at_pos = authority.find('@');
  if (at_pos != std::string::npos) {
    std::string creds = authority.substr(0, at_pos);
    authority = authority.substr(at_pos + 1);
    size_t colon = creds.find(':');
    if (colon != std::string::npos) {
      user = creds.substr(0, colon);
      pass = creds.substr(colon + 1);
    } else {
      user = creds;
    }
  }

  size_t port_pos = authority.find(':');
  if (port_pos != std::string::npos) {
    host = authority.substr(0, port_pos);
    port = static_cast<uint16_t>(std::stoi(authority.substr(port_pos + 1)));
  } else {
    host = authority;
    port = 554;
  }
  return !host.empty();
}

static bool send_rtsp_req(int sock, const std::string &req, std::string &resp) {
  if (send(sock, req.c_str(), req.size(), 0) < 0) return false;
  resp.clear();
  std::array<char, 1024> buf{};
  while (resp.find("\r\n\r\n") == std::string::npos) {
    int n = recv(sock, buf.data(), buf.size() - 1, 0);
    if (n <= 0) return false;
    resp.append(buf.data(), n);
  }
  size_t cl_pos = resp.find("Content-Length:");
  if (cl_pos == std::string::npos) cl_pos = resp.find("content-length:");
  if (cl_pos != std::string::npos) {
    int content_len = std::stoi(resp.substr(cl_pos + 15));
    size_t header_end = resp.find("\r\n\r\n") + 4;
    while (static_cast<int>(resp.size() - header_end) < content_len) {
      int n = recv(sock, buf.data(), buf.size() - 1, 0);
      if (n <= 0) return false;
      resp.append(buf.data(), n);
    }
  }
  return resp.find("200 OK") != std::string::npos;
}

void P4VisionBridge::rtsp_ingest_loop() {
  if (url_.empty() && onvif_.is_configured()) {
    while (!onvif_.resolve_rtsp_url(url_)) {
      ESP_LOGW(TAG, "Warte auf ONVIF-Kamera Stream-URI...");
      vTaskDelay(pdMS_TO_TICKS(3000));
    }
  }

  std::string user, pass, host, path;
  uint16_t port = 554;
  if (!parse_rtsp_url(url_, user, pass, host, port, path)) {
    ESP_LOGE(TAG, "Ungueltige RTSP-URL: %s", url_.c_str());
    vTaskDelete(nullptr);
    return;
  }

  std::string auth_header;
  if (!user.empty()) {
    std::string raw = user + ":" + pass;
    std::array<unsigned char, 256> b64{};
    size_t olen = 0;
    mbedtls_base64_encode(b64.data(), b64.size(), &olen,
                          reinterpret_cast<const unsigned char *>(raw.c_str()), raw.size());
    auth_header =
        "Authorization: Basic " + std::string(reinterpret_cast<char *>(b64.data()), olen) + "\r\n";
  }

  uint8_t *rtp_buf = static_cast<uint8_t *>(heap_caps_malloc(65536, MALLOC_CAP_SPIRAM));

  while (true) {
    struct hostent *he = gethostbyname(host.c_str());
    if (!he) {
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    std::memcpy(&addr.sin_addr, he->h_addr, he->h_length);

    if (connect(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
      close(sock);
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }

    std::string resp;
    std::string base_url = "rtsp://" + host + ":" + std::to_string(port) + path;

    std::string req = "DESCRIBE " + base_url + " RTSP/1.0\r\nCSeq: 1\r\n" + auth_header +
                      "Accept: application/sdp\r\n\r\n";
    if (!send_rtsp_req(sock, req, resp)) {
      close(sock);
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }

    std::string track_url = base_url;
    size_t vid_pos = resp.find("m=video");
    if (vid_pos != std::string::npos) {
      size_t ctrl_pos = resp.find("a=control:", vid_pos);
      if (ctrl_pos != std::string::npos) {
        size_t eol = resp.find("\r\n", ctrl_pos);
        std::string ctrl = resp.substr(ctrl_pos + 10, eol - (ctrl_pos + 10));
        if (ctrl.rfind("rtsp://", 0) == 0) {
          track_url = ctrl;
        } else if (ctrl != "*") {
          if (track_url.back() != '/' && ctrl.front() != '/') track_url += "/";
          track_url += ctrl;
        }
      }
    }

    req = "SETUP " + track_url + " RTSP/1.0\r\nCSeq: 2\r\n" + auth_header +
          "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n";
    if (!send_rtsp_req(sock, req, resp)) {
      close(sock);
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }

    std::string session_id;
    size_t sess_pos = resp.find("Session:");
    if (sess_pos != std::string::npos) {
      size_t start = resp.find_first_not_of(" \t", sess_pos + 8);
      size_t end = resp.find_first_of(";\r\n", start);
      session_id = resp.substr(start, end - start);
    }

    req = "PLAY " + base_url + " RTSP/1.0\r\nCSeq: 3\r\n" + auth_header +
          "Session: " + session_id + "\r\nRange: npt=0.000-\r\n\r\n";
    if (!send_rtsp_req(sock, req, resp)) {
      close(sock);
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }

    ESP_LOGI(TAG, "RTSP-Stream aktiv: %s", base_url.c_str());
    au_offset_ = 0;

    while (true) {
      std::array<uint8_t, 4> hdr{};
      if (recv(sock, hdr.data(), 4, MSG_WAITALL) != 4) break;
      if (hdr.at(0) != '$') continue;

      uint8_t channel = hdr.at(1);
      uint16_t pkt_len = (static_cast<uint16_t>(hdr.at(2)) << 8) | hdr.at(3);
      if (recv(sock, rtp_buf, pkt_len, MSG_WAITALL) != pkt_len) break;

      if (channel == 0 && pkt_len > 12) {
        handle_rtp_packet(rtp_buf, pkt_len);
      }
    }

    ESP_LOGW(TAG, "RTSP-Verbindung unterbrochen, verbinde neu...");
    close(sock);
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
}

void P4VisionBridge::handle_rtp_packet(const uint8_t *rtp, size_t rtp_len) {
  const uint8_t b0 = *(rtp + 0);
  const uint8_t b1 = *(rtp + 1);
  bool marker = (b1 & 0x80) != 0;
  uint32_t rtp_ts = (static_cast<uint32_t>(*(rtp + 4)) << 24) |
                    (static_cast<uint32_t>(*(rtp + 5)) << 16) |
                    (static_cast<uint32_t>(*(rtp + 6)) << 8) |
                    static_cast<uint32_t>(*(rtp + 7));

  size_t header_len = 12 + (b0 & 0x0F) * 4;
  if (b0 & 0x10) {
    if (rtp_len < header_len + 4) return;
    uint16_t ext_len = (static_cast<uint16_t>(*(rtp + header_len + 2)) << 8) |
                       static_cast<uint16_t>(*(rtp + header_len + 3));
    header_len += 4 + ext_len * 4;
  }
  if (rtp_len <= header_len) return;

  const uint8_t *payload = rtp + header_len;
  size_t payload_len = rtp_len - header_len;

  if (au_offset_ > 0 && rtp_ts != current_rtp_ts_) {
    flush_access_unit(au_has_idr_);
  }
  current_rtp_ts_ = rtp_ts;

  uint8_t nal_type = (*payload) & 0x1F;
  auto prepend_sps_pps = [&]() {
    if (!sps_nal_.empty() && au_offset_ + 4 + sps_nal_.size() < au_capacity_) {
      std::memcpy(au_buffer_ + au_offset_, ANNEXB_START_CODE.data(), 4);
      au_offset_ += 4;
      std::memcpy(au_buffer_ + au_offset_, sps_nal_.data(), sps_nal_.size());
      au_offset_ += sps_nal_.size();
    }
    if (!pps_nal_.empty() && au_offset_ + 4 + pps_nal_.size() < au_capacity_) {
      std::memcpy(au_buffer_ + au_offset_, ANNEXB_START_CODE.data(), 4);
      au_offset_ += 4;
      std::memcpy(au_buffer_ + au_offset_, pps_nal_.data(), pps_nal_.size());
      au_offset_ += pps_nal_.size();
    }
  };

  if (nal_type >= 1 && nal_type <= 23) {
    if (nal_type == 7) {
      sps_nal_.assign(payload, payload + payload_len);
    } else if (nal_type == 8) {
      pps_nal_.assign(payload, payload + payload_len);
    } else if (nal_type == 5) {
      au_has_idr_ = true;
      prepend_sps_pps();
    }

    if (au_offset_ + 4 + payload_len <= au_capacity_) {
      std::memcpy(au_buffer_ + au_offset_, ANNEXB_START_CODE.data(), 4);
      au_offset_ += 4;
      std::memcpy(au_buffer_ + au_offset_, payload, payload_len);
      au_offset_ += payload_len;
    }
  } else if (nal_type == 28 && payload_len > 2) {
    uint8_t fu_indicator = *(payload + 0);
    uint8_t fu_header = *(payload + 1);
    bool start_bit = (fu_header & 0x80) != 0;
    uint8_t orig_nal_type = fu_header & 0x1F;
    const uint8_t *frag = payload + 2;
    size_t frag_len = payload_len - 2;

    if (start_bit) {
      if (orig_nal_type == 5) {
        au_has_idr_ = true;
        prepend_sps_pps();
      }
      if (au_offset_ + 5 + frag_len <= au_capacity_) {
        std::memcpy(au_buffer_ + au_offset_, ANNEXB_START_CODE.data(), 4);
        au_offset_ += 4;
        *(au_buffer_ + au_offset_) = (fu_indicator & 0xE0) | orig_nal_type;
        au_offset_ += 1;
        std::memcpy(au_buffer_ + au_offset_, frag, frag_len);
        au_offset_ += frag_len;
      }
    } else if (au_offset_ + frag_len <= au_capacity_) {
      std::memcpy(au_buffer_ + au_offset_, frag, frag_len);
      au_offset_ += frag_len;
    }
  }

  if (marker && au_offset_ > 0) {
    flush_access_unit(au_has_idr_);
  }
}

void P4VisionBridge::flush_access_unit(bool is_idr) {
  if (renderer_ != nullptr) {
    renderer_->submit_h264(au_buffer_, au_offset_, is_idr);
  }

  if (restream_enabled_) {
    size_t pos = 0;
    while (pos + 4 < au_offset_) {
      size_t next = pos + 4;
      while (next + 4 <= au_offset_ &&
             !(*(au_buffer_ + next + 0) == 0 && *(au_buffer_ + next + 1) == 0 &&
               *(au_buffer_ + next + 2) == 0 && *(au_buffer_ + next + 3) == 1)) {
        ++next;
      }
      const uint8_t *nal = au_buffer_ + pos + 4;
      size_t nal_len = next - (pos + 4);
      bool is_last = (next >= au_offset_);
      if (nal_len > 0) {
        broadcast_nal_to_clients(nal, nal_len, current_rtp_ts_, is_idr, is_last);
      }
      pos = next;
    }
  }

  if (is_idr && (person_sensor_ != nullptr || face_sensor_ != nullptr)) {
    uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    if (now_ms - last_ai_submit_ms_ >= detection_interval_ms_) {
      last_ai_submit_ms_ = now_ms;
      std::memcpy(ai_idr_buffer_, au_buffer_, au_offset_);
      ai_idr_len_ = au_offset_;
      xSemaphoreGive(ai_sem_);
    }
  }

  au_offset_ = 0;
  au_has_idr_ = false;
}

void P4VisionBridge::rtsp_server_trampoline(void *arg) {
  static_cast<P4VisionBridge *>(arg)->rtsp_server_loop();
}

void P4VisionBridge::rtsp_server_loop() {
  int srv_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  int opt = 1;
  setsockopt(srv_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  struct sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = INADDR_ANY;
  addr.sin_port = htons(restream_port_);

  if (bind(srv_sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 ||
      listen(srv_sock, 3) != 0) {
    ESP_LOGE(TAG, "RTSP Re-Stream Server Bind auf Port %u fehlgeschlagen", restream_port_);
    close(srv_sock);
    vTaskDelete(nullptr);
    return;
  }

  ESP_LOGI(TAG, "RTSP Re-Stream bereit auf Port %u (%s)", restream_port_, restream_path_.c_str());

  while (true) {
    int cli_sock = accept(srv_sock, nullptr, nullptr);
    if (cli_sock < 0) continue;

    std::array<char, 1024> req_buf{};
    bool handshaked = false;
    while (true) {
      int n = recv(cli_sock, req_buf.data(), req_buf.size() - 1, 0);
      if (n <= 0) break;
      std::string req(req_buf.data(), n);

      std::string cseq = "1";
      size_t cs_pos = req.find("CSeq:");
      if (cs_pos != std::string::npos) {
        size_t s = req.find_first_not_of(" \t", cs_pos + 5);
        size_t e = req.find_first_of("\r\n", s);
        cseq = req.substr(s, e - s);
      }

      std::string resp;
      if (req.rfind("OPTIONS", 0) == 0) {
        resp = "RTSP/1.0 200 OK\r\nCSeq: " + cseq +
               "\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n\r\n";
      } else if (req.rfind("DESCRIBE", 0) == 0) {
        std::string sdp =
            "v=0\r\no=- 0 0 IN IP4 0.0.0.0\r\ns=P4VisionBridge\r\nt=0 0\r\n"
            "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:trackID=0\r\n";
        resp = "RTSP/1.0 200 OK\r\nCSeq: " + cseq +
               "\r\nContent-Type: application/sdp\r\nContent-Length: " +
               std::to_string(sdp.size()) + "\r\n\r\n" + sdp;
      } else if (req.rfind("SETUP", 0) == 0) {
        resp = "RTSP/1.0 200 OK\r\nCSeq: " + cseq +
               "\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\nSession: 12345678\r\n\r\n";
      } else if (req.rfind("PLAY", 0) == 0) {
        resp = "RTSP/1.0 200 OK\r\nCSeq: " + cseq +
               "\r\nSession: 12345678\r\nRange: npt=0.000-\r\n\r\n";
        send(cli_sock, resp.c_str(), resp.size(), 0);
        handshaked = true;
        break;
      } else {
        break;
      }
      send(cli_sock, resp.c_str(), resp.size(), 0);
    }

    if (handshaked) {
      xSemaphoreTake(clients_mutex_, portMAX_DELAY);
      bool added = false;
      for (auto &c : clients_) {
        if (c.sock < 0) {
          c.sock = cli_sock;
          c.playing = true;
          c.waiting_for_idr = true;
          c.seq = 1;
          added = true;
          break;
        }
      }
      xSemaphoreGive(clients_mutex_);
      if (!added) close(cli_sock);
    } else {
      close(cli_sock);
    }
  }
}

void P4VisionBridge::broadcast_nal_to_clients(const uint8_t *nal, size_t len, uint32_t rtp_ts,
                                              bool is_idr, bool is_last_nal) {
  xSemaphoreTake(clients_mutex_, portMAX_DELAY);
  for (auto &c : clients_) {
    if (c.sock < 0 || !c.playing) continue;
    if (c.waiting_for_idr) {
      if (!is_idr) continue;
      c.waiting_for_idr = false;
    }

    auto send_rtp_chunk = [&](const uint8_t *pkt_data, size_t pkt_len, bool marker) {
      std::array<uint8_t, 16> hdr{};
      uint16_t total = static_cast<uint16_t>(12 + pkt_len);
      hdr.at(0) = '$';
      hdr.at(1) = 0;
      hdr.at(2) = (total >> 8) & 0xFF;
      hdr.at(3) = total & 0xFF;
      hdr.at(4) = 0x80;
      hdr.at(5) = (marker ? 0x80 : 0x00) | 96;
      hdr.at(6) = (c.seq >> 8) & 0xFF;
      hdr.at(7) = c.seq & 0xFF;
      c.seq++;
      hdr.at(8) = (rtp_ts >> 24) & 0xFF;
      hdr.at(9) = (rtp_ts >> 16) & 0xFF;
      hdr.at(10) = (rtp_ts >> 8) & 0xFF;
      hdr.at(11) = rtp_ts & 0xFF;
      hdr.at(12) = 0x12;
      hdr.at(13) = 0x34;
      hdr.at(14) = 0x56;
      hdr.at(15) = 0x78;

      if (send(c.sock, hdr.data(), 16, MSG_NOSIGNAL) < 0 ||
          send(c.sock, pkt_data, pkt_len, MSG_NOSIGNAL) < 0) {
        close(c.sock);
        c.sock = -1;
        c.playing = false;
      }
    };

    const size_t max_mtu = 1400;
    if (len <= max_mtu) {
      send_rtp_chunk(nal, len, is_last_nal);
    } else {
      uint8_t nal_hdr = *nal;
      uint8_t fu_ind = (nal_hdr & 0xE0) | 28;
      uint8_t nal_type = nal_hdr & 0x1F;
      size_t offset = 1;
      std::array<uint8_t, 1402> fu_pkt{};
      while (offset < len && c.sock >= 0) {
        size_t chunk = std::min(max_mtu - 2, len - offset);
        bool first = (offset == 1);
        bool last = (offset + chunk == len);
        fu_pkt.at(0) = fu_ind;
        fu_pkt.at(1) = (first ? 0x80 : 0x00) | (last ? 0x40 : 0x00) | nal_type;
        std::memcpy(fu_pkt.data() + 2, nal + offset, chunk);
        send_rtp_chunk(fu_pkt.data(), chunk + 2, last && is_last_nal);
        offset += chunk;
      }
    }
  }
  xSemaphoreGive(clients_mutex_);
}

void P4VisionBridge::ai_worker_trampoline(void *arg) {
  static_cast<P4VisionBridge *>(arg)->ai_worker_loop();
}

void P4VisionBridge::ai_worker_loop() {
  esp_h264_dec_cfg_sw_t dec_cfg = {
      .pic_type = ESP_H264_RAW_FMT_I420,
  };
  esp_h264_dec_handle_t h264_dec = nullptr;
  if (esp_h264_dec_sw_new(&dec_cfg, &h264_dec) != ESP_H264_ERR_OK ||
      esp_h264_dec_open(h264_dec) != ESP_H264_ERR_OK) {
    ESP_LOGE(TAG, "esp_h264_dec Initialisierung fehlgeschlagen");
    vTaskDelete(nullptr);
    return;
  }

  ppa_client_handle_t ppa_srm = nullptr;
  ppa_client_config_t ppa_cfg = {
      .oper_type = PPA_OPERATION_SRM,
      .max_pending_trans_num = 1,
  };
  ppa_register_client(&ppa_cfg, &ppa_srm);

  const int ai_w = 320;
  const int ai_h = 320;
  uint8_t *rgb888_buf = static_cast<uint8_t *>(
      heap_caps_aligned_alloc(64, ai_w * ai_h * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA));
  uint8_t *yuv_dec_buf = static_cast<uint8_t *>(
      heap_caps_aligned_alloc(64, 1280 * 720 * 3 / 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA));

  PedestrianDetect *ped_detector = (person_sensor_ != nullptr) ? new PedestrianDetect() : nullptr;
  HumanFaceDetect *face_detector = (face_sensor_ != nullptr) ? new HumanFaceDetect() : nullptr;

  ESP_LOGI(TAG, "esp-dl AI Worker bereit (320x320 RGB888)");

  while (true) {
    if (xSemaphoreTake(ai_sem_, portMAX_DELAY) != pdTRUE) continue;

    esp_h264_dec_in_frame_t in_frame = {
        .raw_data = {.buffer = ai_idr_buffer_, .len = static_cast<uint32_t>(ai_idr_len_)},
    };
    esp_h264_dec_out_frame_t out_frame = {
        .out_data = {.buffer = yuv_dec_buf, .len = 1280 * 720 * 3 / 2},
    };

    if (esp_h264_dec_process(h264_dec, &in_frame, &out_frame) != ESP_H264_ERR_OK) {
      continue;
    }

    uint32_t src_w = out_frame.out_info.width;
    uint32_t src_h = out_frame.out_info.height;
    if (src_w == 0 || src_h == 0 || ppa_srm == nullptr) continue;

    ppa_srm_oper_config_t srm_cfg{};
    srm_cfg.in.buffer = yuv_dec_buf;
    srm_cfg.in.pic_w = src_w;
    srm_cfg.in.pic_h = src_h;
    srm_cfg.in.block_w = src_w;
    srm_cfg.in.block_h = src_h;
    srm_cfg.in.srm_cm = PPA_SRM_COLOR_MODE_YUV420;

    srm_cfg.out.buffer = rgb888_buf;
    srm_cfg.out.buffer_size = ai_w * ai_h * 3;
    srm_cfg.out.pic_w = ai_w;
    srm_cfg.out.pic_h = ai_h;
    srm_cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB888;

    srm_cfg.scale_x = (1.0f * ai_w) / (1.0f * src_w);
    srm_cfg.scale_y = (1.0f * ai_h) / (1.0f * src_h);
    srm_cfg.mode = PPA_TRANS_MODE_BLOCKING;

    if (ppa_do_scale_rotate_mirror(ppa_srm, &srm_cfg) != ESP_OK) {
      continue;
    }

    dl::image::img_t img = {
        .data = rgb888_buf,
        .width = ai_w,
        .height = ai_h,
        .pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB888,
    };

    if (ped_detector != nullptr) {
      auto &results = ped_detector->run(img);
      bool found = false;
      for (const auto &res : results) {
        if (res.score >= score_threshold_) {
          found = true;
          break;
        }
      }
      person_state_.store(found);
    }

    if (face_detector != nullptr) {
      auto &results = face_detector->run(img);
      bool found = false;
      for (const auto &res : results) {
        if (res.score >= score_threshold_) {
          found = true;
          break;
        }
      }
      face_state_.store(found);
    }
  }
}

}  // namespace p4_vision_bridge
}  // namespace esphome
