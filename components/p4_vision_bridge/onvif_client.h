#pragma once
#include <string>

namespace esphome {
namespace p4_vision_bridge {

class OnvifClient {
 public:
  void configure(const std::string &host, uint16_t port, const std::string &user,
                 const std::string &pass, int profile_index) {
    host_ = host;
    port_ = port;
    user_ = user;
    pass_ = pass;
    profile_index_ = profile_index;
  }

  bool is_configured() const { return !host_.empty(); }
  bool resolve_rtsp_url(std::string &out_rtsp_url);
  bool ptz_continuous_move(float pan, float tilt, float zoom);
  bool ptz_stop();

 private:
  std::string build_ws_security_header();
  bool send_soap_request(const std::string &path, const std::string &action,
                         const std::string &body, std::string &response);

  std::string host_;
  uint16_t port_{80};
  std::string user_;
  std::string pass_;
  int profile_index_{1};
  std::string active_profile_token_;
  std::string media_path_{"/onvif/media_service"};
  std::string ptz_path_{"/onvif/ptz_service"};
};

}  // namespace p4_vision_bridge
}  // namespace esphome
