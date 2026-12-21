#pragma once

#include <chrono>
#include <cstdint>
#include <stop_token>

#include "DialPolicy.hpp"

namespace CellularDialer {

// 由拨号线程驱动，先确认本次 PPP 的进程和地址，再推进一次非阻塞探测。
class PppMonitor {
public:
  enum class Result { Online, Confirming, Exited, AddressLost };

  template <typename Process>
  Result Check(Process& ppp, const CellularDialerProto::DialerConfig& config,
               CellularDialerProto::DialerStatus& status, std::stop_token stop,
               std::chrono::steady_clock::time_point now) {
    namespace Proto = CellularDialerProto;
    const auto ipv4 = ppp.Ipv4();
    if (!ipv4) {
      ppp.CancelProbe();
      if (!ppp.IsRunning()) {
        return Result::Exited;
      }
      if (missingAddress_) {
        return Result::AddressLost;
      }
      missingAddress_ = true;
      return Result::Confirming;
    }
    missingAddress_ = false;
    if (*ipv4 != status.ipv4()) {
      ppp.CancelProbe();
      status.set_ipv4(*ipv4);
      if (!config.probe_address().empty()) {
        status.set_peer_status(Proto::PEER_NOT_CHECKED);
      }
      peer_ = {};
      nextProbe_ = now;
    }
    if (!config.probe_address().empty() && now >= nextProbe_ && !stop.stop_requested()) {
      const auto result = ppp.ProbePeer(config.probe_address(), static_cast<uint16_t>(config.probe_port()), stop);
      if (result.has_value()) {
        status.set_peer_status(peer_.Observe(*result));
        nextProbe_ = now + std::chrono::seconds(10);
      }
    }
    return Result::Online;
  }

private:
  PeerMonitor peer_;
  std::chrono::steady_clock::time_point nextProbe_{};
  bool missingAddress_{false};
};

}  // namespace CellularDialer
