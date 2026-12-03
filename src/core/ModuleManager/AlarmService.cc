#include "AlarmService.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "Alarm.grpc.pb.h"
#include "AlarmStore.h"
#include "Logger.h"

namespace mskdsp::alarm {
namespace {

using namespace std::chrono_literals;
using Write = std::function<grpc::Status(AlarmStore&)>;
constexpr std::size_t kMaxPendingEvents = 4096;

std::int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch()).count();
}

class AlarmRuntime {
public:
  AlarmRuntime() : worker_([this](std::stop_token token) { Process(token); }) {}

  void Enqueue(Write write) {
    std::lock_guard lock(mutex_);
    if (queue_.size() == kMaxPendingEvents) {
      if (!overflow_) {
        LOG_ERROR("告警持久化队列已满，后续告警变化可能丢失");
        overflow_ = true;
      }
      return;
    }
    queue_.push_back(std::move(write));
    ++submitted_;
    changed_.notify_all();
  }

  grpc::Status Flush(grpc::ServerContext* context) {
    auto deadline = std::chrono::system_clock::now() + 3s;
    if (context && context->deadline() < deadline) {
      deadline = context->deadline();
    }
    std::unique_lock lock(mutex_);
    const auto target = submitted_;
    if (!changed_.wait_until(lock, deadline, [&] { return completed_ >= target; })) {
      return {grpc::StatusCode::UNAVAILABLE, "告警记录正在写入，请稍后刷新"};
    }
    return grpc::Status::OK;
  }

  AlarmStore& Store() { return store_; }

private:
  void Process(std::stop_token token) {
    for (;;) {
      Write write;
      {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, token, [&] { return !queue_.empty(); });
        if (queue_.empty()) {
          return;
        }
        write = std::move(queue_.front());
        queue_.pop_front();
        if (queue_.size() < kMaxPendingEvents / 2) {
          overflow_ = false;
        }
      }

      auto status = write(store_);
      for (int retry = 0; !status.ok() && retry < 2 && !token.stop_requested(); ++retry) {
        std::this_thread::sleep_for(100ms);
        status = write(store_);
      }
      if (!status.ok()) {
        LOG_ERROR("保存告警变化失败: 原因={}", status.error_message());
        if (token.stop_requested()) {
          std::lock_guard lock(mutex_);
          LOG_ERROR("告警存储关闭时仍有未保存变化: 数量={}", queue_.size() + 1);
          return;
        }
      }
      {
        std::lock_guard lock(mutex_);
        ++completed_;
      }
      changed_.notify_all();
    }
  }

  AlarmStore store_{"./log/alarms.db"};
  std::mutex mutex_;
  std::condition_variable_any changed_;
  std::deque<Write> queue_;
  std::uint64_t submitted_{0};
  std::uint64_t completed_{0};
  bool overflow_{false};
  std::jthread worker_;
};

AlarmRuntime& Runtime() {
  static AlarmRuntime runtime;
  return runtime;
}

class GrpcService final : public AlarmProto::AlarmService::Service {
public:
  grpc::Status ListAlarms(grpc::ServerContext* context, const AlarmProto::ListAlarmsRequest* request,
                         AlarmProto::ListAlarmsResponse* response) override {
    auto& runtime = Runtime();
    const auto status = runtime.Flush(context);
    if (!status.ok()) {
      return status;
    }
    return runtime.Store().List(*request, response);
  }

  grpc::Status AcknowledgeAlarm(grpc::ServerContext* context, const AlarmProto::AcknowledgeAlarmRequest* request,
                               AlarmProto::AlarmRecord* response) override {
    auto& runtime = Runtime();
    const auto status = runtime.Flush(context);
    if (!status.ok()) {
      return status;
    }
    return runtime.Store().Acknowledge(request->id(), request->operator_name(), NowMs(), response);
  }
};

}  // namespace

void Raise(std::string_view module, std::string_view connection, Kind kind,
           std::string_view detail, std::uint64_t occurrences) {
  Runtime().Enqueue([module = std::string(module), connection = std::string(connection), kind,
                     detail = std::string(detail), time = NowMs(), occurrences](AlarmStore& store) {
    return store.Raise(module, connection, kind, detail, time, occurrences);
  });
}

void Close(std::string_view module, std::string_view connection, Kind kind, EndReason reason) {
  Runtime().Enqueue([module = std::string(module), connection = std::string(connection), kind,
                     reason, time = NowMs()](AlarmStore& store) {
    return store.Close(module, connection, kind, reason, time);
  });
}

void RenameSource(std::string_view module, std::string_view oldName, std::string_view newName) {
  Runtime().Enqueue([module = std::string(module), oldName = std::string(oldName),
                     newName = std::string(newName)](AlarmStore& store) {
    return store.RenameSource(module, oldName, newName);
  });
}

void DeleteSource(std::string_view module, std::string_view connection) {
  Runtime().Enqueue([module = std::string(module), connection = std::string(connection),
                     time = NowMs()](AlarmStore& store) {
    return store.DeleteSource(module, connection, time);
  });
}

std::shared_ptr<grpc::Service> MakeService() {
  return std::make_shared<GrpcService>();
}

}  // namespace mskdsp::alarm
