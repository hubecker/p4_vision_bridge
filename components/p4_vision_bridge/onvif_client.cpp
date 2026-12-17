#include "onvif_client.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include "esphome/core/log.h"
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha1.h"

namespace esphome {
namespace p4_vision_bridge {

static const char *const TAG = "onvif_client";

std::string OnvifClient::build_ws_security_header() {
  if (user_.empty()) return "";

  std::array<uint8_t, 16> nonce{};
  for (int i = 0; i < 4; ++i) {
    uint32_t r = esp_random();
    std::memcpy(nonce.data() + i * 4, &r, 4);
  }

  std::array<char, 32> created{};
  time_t now = time(nullptr);
  struct tm tm_utc{};
  gmtime_r(&now, &tm_utc);
  strftime(created.data(), created.size(), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);

  // PasswordDigest = Base64(SHA1(nonce + created + password))
  mbedtls_sha1_context ctx;
  mbedtls_sha1_init(&ctx);
  mbedtls_sha1_starts(&ctx);
  mbedtls_sha1_update(&ctx, nonce.data(), nonce.size());
  mbedtls_sha1_update(&ctx, reinterpret_cast<const uint8_t *>(created.data()),
                      std::strlen(created.data()));
  mbedtls_sha1_update(&ctx, reinterpret_cast<const uint8_t *>(pass_.c_str()), pass_.size());
  std::array<uint8_t, 20> sha1_out{};
  mbedtls_sha1_finish(&ctx, sha1_out.data());
  mbedtls_sha1_free(&ctx);

  std::array<unsigned char, 64> digest_b64{};
  std::array<unsigned char, 64> nonce_b64{};
  size_t d_len = 0;
  size_t n_len = 0;
  mbedtls_base64_encode(digest_b64.data(), digest_b64.size(), &d_len, sha1_out.data(),
                        sha1_out.size());
  mbedtls_base64_encode(nonce_b64.data(), nonce_b64.size(), &n_len, nonce.data(), nonce.size());

  return "<s:Header><Security s:mustUnderstand=\"1\" "
         "xmlns=\"http://oasis-open.org\">"
         "<UsernameToken><Username>" +
         user_ +
         "</Username>"
         "<Password Type=\"http://oasis-open.org\">" +
         std::string(reinterpret_cast<char *>(digest_b64.data()), d_len) +
         "</Password>"
         "<Nonce EncodingType=\"http://oasis-open.org\">" +
         std::string(reinterpret_cast<char *>(nonce_b64.data()), n_len) +
         "</Nonce>"
         "<Created xmlns=\"http://oasis-open.org\">" +
         std::string(created.data()) +
         "</Created></UsernameToken></Security></s:Header>";
}

bool OnvifClient::send_soap_request(const std::string &path, const std::string &action,
                                    const std::string &body, std::string &response) {
  struct hostent *he = gethostbyname(host_.c_str());
  if (!he) return false;

  int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock < 0) return false;

  struct timeval tv{.tv_sec = 4, .tv_usec = 0};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  struct sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port_);
  std::memcpy(&addr.sin_addr, he->h_addr, he->h_length);

  if (connect(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
    close(sock);
    return false;
  }

  std::string envelope =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
      "<s:Envelope xmlns:s=\"http://w3.org\" "
      "xmlns:trt=\"http://onvif.org\" "
      "xmlns:tt=\"http://onvif.org\" "
      "xmlns:tptz=\"http://onvif.org\">" +
      build_ws_security_header() + "<s:Body>" + body + "</s:Body></s:Envelope>";

  std::string http_req =
      "POST " + path + " HTTP/1.1\r\n"
      "Host: " + host_ + ":" + std::to_string(port_) + "\r\n"
      "Content-Type: application/soap+xml; charset=utf-8; action=\"" + action + "\"\r\n"
      "Content-Length: " + std::to_string(envelope.size()) + "\r\n"
      "Connection: close\r\n\r\n" + envelope;

  send(sock, http_req.c_str(), http_req.size(), 0);

  response.clear();
  std::array<char, 1024> buf{};
  int n = 0;
  while ((n = recv(sock, buf.data(), buf.size() - 1, 0)) > 0) {
    response.append(buf.data(), n);
  }
  close(sock);
  return response.find("200 OK") != std::string::npos;
}

bool OnvifClient::resolve_rtsp_url(std::string &out_rtsp_url) {
  std::string resp;
  std::string get_profiles = "<trt:GetProfiles/>";
  if (!send_soap_request(media_path_, "http://onvif.org",
                         get_profiles, resp)) {
    media_path_ = "/onvif/device_service";
    if (!send_soap_request(media_path_, "http://onvif.org",
                           get_profiles, resp)) {
      ESP_LOGW(TAG, "ONVIF GetProfiles failed on %s:%u", host_.c_str(), port_);
      return false;
    }
  }

  size_t pos = 0;
  std::string token;
  for (int idx = 0; idx <= profile_index_; ++idx) {
    size_t p = resp.find("Profiles token=\"", pos);
    if (p == std::string::npos) break;
    p += 16;
    size_t end = resp.find('"', p);
    token = resp.substr(p, end - p);
    pos = end;
  }
  if (token.empty()) return false;
  active_profile_token_ = token;

  std::string get_uri =
      "<trt:GetStreamUri>"
      "<trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream>"
      "<tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup>"
      "<trt:ProfileToken>" +
      active_profile_token_ +
      "</trt:ProfileToken>"
      "</trt:GetStreamUri>";

  if (!send_soap_request(media_path_, "http://onvif.org",
                         get_uri, resp)) {
    return false;
  }

  size_t uri_start = resp.find("<tt:Uri>");
  if (uri_start == std::string::npos) uri_start = resp.find("<Uri>");
  if (uri_start == std::string::npos) return false;
  uri_start = resp.find('>', uri_start) + 1;
  size_t uri_end = resp.find('<', uri_start);
  std::string raw_uri = resp.substr(uri_start, uri_end - uri_start);

  if (!user_.empty() && raw_uri.rfind("rtsp://", 0) == 0 && raw_uri.find('@') == std::string::npos) {
    out_rtsp_url = "rtsp://" + user_ + ":" + pass_ + "@" + raw_uri.substr(7);
  } else {
    out_rtsp_url = raw_uri;
  }

  ESP_LOGI(TAG, "ONVIF resolved profile '%s' -> %s", active_profile_token_.c_str(),
           raw_uri.c_str());
  return true;
}

bool OnvifClient::ptz_continuous_move(float pan, float tilt, float zoom) {
  if (active_profile_token_.empty()) return false;
  std::array<char, 512> body{};
  snprintf(body.data(), body.size(),
           "<tptz:ContinuousMove><tptz:ProfileToken>%s</tptz:ProfileToken>"
           "<tptz:Velocity><tt:PanTilt x=\"%.2f\" y=\"%.2f\"/>"
           "<tt:Zoom x=\"%.2f\"/></tptz:Velocity></tptz:ContinuousMove>",
           active_profile_token_.c_str(), pan, tilt, zoom);
  std::string resp;
  return send_soap_request(ptz_path_, "http://onvif.org",
                           body.data(), resp);
}

bool OnvifClient::ptz_stop() {
  if (active_profile_token_.empty()) return false;
  std::string body = "<tptz:Stop><tptz:ProfileToken>" + active_profile_token_ +
                     "</tptz:ProfileToken><tptz:PanTilt>true</tptz:PanTilt>"
                     "<tptz:Zoom>true</tptz:Zoom></tptz:Stop>";
  std::string resp;
  return send_soap_request(ptz_path_, "http://onvif.org", body, resp);
}

}  // namespace p4_vision_bridge
}  // namespace esphome
