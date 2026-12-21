#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>

#include <grpcpp/support/status.h>

#include "CellularDialer.pb.h"
#include "DialPolicy.hpp"
#include "ModuleInterface.h"

namespace CellularDialer {

class AtRecoveryCooldown;
class CellularDialerGrpcServiceImpl;
class CellularIndicator;
class PppProcess;

class CellularDialer : public ModuleInterface::ModuleInterface {
public:
  CellularDialer();
  ~CellularDialer() override;

  void start(std::stop_token stopToken) override;
  CellularDialerProto::DialerConfig GetConfig();
  CellularDialerProto::DialerStatus GetStatus();
  grpc::Status SetConfig(const CellularDialerProto::SetConfigRequest& request,
                         CellularDialerProto::DialerConfig* response);

private:
  void LoadConfig();
  void RunSession(const CellularDialerProto::DialerConfig& config, AtRecoveryCooldown& recoveryCooldown,
                  std::stop_token stopToken);
  FailureKind DialOnce(const CellularDialerProto::DialerConfig& config,
                       CellularDialerProto::DialerStatus& status, CellularIndicator& indicator,
                       AtRecoveryCooldown& recoveryCooldown, std::stop_token stopToken);
  FailureKind WaitForPpp(const CellularDialerProto::DialerConfig& config,
                         CellularDialerProto::DialerStatus& status, CellularIndicator& indicator,
                         PppProcess& ppp, std::stop_token stopToken);
  FailureKind Monitor(const CellularDialerProto::DialerConfig& config,
                      CellularDialerProto::DialerStatus& status, PppProcess& ppp,
                      std::stop_token stopToken);
  void SetPhase(CellularDialerProto::DialerStatus& status, CellularDialerProto::DialPhase phase,
                std::string detail);
  FailureKind ReportFailure(CellularDialerProto::DialerStatus& status, FailureKind kind,
                            std::string error, std::string code = {});
  FailureKind ReportSimFailure(CellularDialerProto::DialerStatus& status, std::string_view error,
                               std::string_view code);
  void Publish(const CellularDialerProto::DialerStatus& status);
  void Wait(std::stop_token stopToken, std::chrono::milliseconds duration);

  std::mutex mutex_;
  std::condition_variable_any wake_;
  CellularDialerProto::DialerConfig config_;
  CellularDialerProto::DialerStatus status_;
  bool hasSavedConfig_{false};
  std::stop_source sessionStop_{std::nostopstate};
  std::chrono::steady_clock::time_point nextFailureLog_{};
  std::shared_ptr<CellularDialerGrpcServiceImpl> service_;
};

}  // namespace CellularDialer
