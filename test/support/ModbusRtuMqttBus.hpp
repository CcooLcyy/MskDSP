#pragma once

#include <boost/json.hpp>
#include <gmock/gmock.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "MQTTManager_mock.grpc.pb.h"
#include "ModbusRTUMqttBus.h"
#include "ModbusRtuScheduledBus.hpp"

namespace ModbusRTU {

struct MqttBusTestAccess : ScheduledBusTestAccess {
  static bool Decode(const boost::json::object &fields, std::vector<uint8_t> &frame) {
    return MqttBus::base64Decode(fields.at("data").as_string().c_str(), &frame);
  }

  static void Reply(const boost::json::object &fields, std::vector<uint8_t> frame,
                    MQTTManagerProto::RequestAndWaitResponse *response, const std::vector<uint16_t> &registers = {}) {
    frame = RtuReply(std::move(frame), registers);
    response->set_ok(true);
    response->set_payload(boost::json::serialize(boost::json::object{
        {"token", fields.at("token")}, {"status", 0}, {"data", MqttBus::base64Encode(frame)}}));
  }
};

// 在请求真正提交给 MQTT 后阻塞。测试按需放行，兜底超时避免断言失败时卡住退出。
struct BlockingMqtt : BlockingRtu {
  std::shared_ptr<MQTTManagerProto::MockMQTTManagerServiceStub> stub =
      std::make_shared<MQTTManagerProto::MockMQTTManagerServiceStub>();
  // 同步测试可在发起请求前指定本次 RPC 与远端串口任务的预期超时。
  std::optional<uint32_t> expectedTimeoutMs;

  BlockingMqtt() {
    using ::testing::_;
    EXPECT_CALL(*stub, RequestAndWait(_, _, _))
        .WillRepeatedly([this](grpc::ClientContext *, const MQTTManagerProto::RequestAndWaitRequest &request,
                               MQTTManagerProto::RequestAndWaitResponse *response) -> grpc::Status {
          const auto payload = boost::json::parse(request.payload());
          if (expectedTimeoutMs) {
            EXPECT_EQ(request.timeout_ms(), *expectedTimeoutMs);
            EXPECT_EQ(payload.as_object().at("taskTimeout").to_number<uint32_t>(), *expectedTimeoutMs);
          }
          std::vector<uint8_t> frame;
          if (!MqttBusTestAccess::Decode(payload.as_object(), frame) || frame.size() < 8) {
            return {grpc::StatusCode::INVALID_ARGUMENT, "测试收到无效的 RTU 请求"};
          }
          const std::string port(payload.as_object().at("port").as_string().c_str());
          const auto index = Record(port, std::move(frame));
          auto reply = AwaitReply(index);
          if (!reply.released) return {grpc::StatusCode::DEADLINE_EXCEEDED, "测试等待 MQTT 应答放行超时"};
          if (reply.timeout) return {grpc::StatusCode::DEADLINE_EXCEEDED, "等待响应超时"};
          MqttBusTestAccess::Reply(payload.as_object(), std::move(reply.request), response, reply.registers);
          return grpc::Status::OK;
        });
  }
};

}  // ModbusRTU 命名空间结束
