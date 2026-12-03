#pragma once

#include <filesystem>
#include <mutex>

#include <grpcpp/support/status.h>

#include "Alarm.pb.h"
#include "AlarmService.h"

struct sqlite3;

namespace mskdsp::alarm {

class AlarmStore {
public:
  explicit AlarmStore(std::filesystem::path path);
  ~AlarmStore();

  grpc::Status Raise(std::string_view module, std::string_view connection, Kind kind,
                     std::string_view detail, std::int64_t time, std::uint64_t occurrences);
  grpc::Status Close(std::string_view module, std::string_view connection, Kind kind,
                     EndReason reason, std::int64_t time);
  grpc::Status RenameSource(std::string_view module, std::string_view oldName, std::string_view newName);
  grpc::Status DeleteSource(std::string_view module, std::string_view connection, std::int64_t time);
  grpc::Status List(const AlarmProto::ListAlarmsRequest& request, AlarmProto::ListAlarmsResponse* response);
  grpc::Status Acknowledge(std::uint64_t id, std::string_view operatorName, std::int64_t time,
                           AlarmProto::AlarmRecord* response);

private:
  void Open();

  template <typename Action>
  grpc::Status WithDatabase(Action action);

  const std::filesystem::path path_;
  std::mutex mutex_;
  sqlite3* db_{nullptr};
};

}  // namespace mskdsp::alarm
