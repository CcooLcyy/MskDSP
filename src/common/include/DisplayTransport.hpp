#pragma once

#include <google/protobuf/message_lite.h>
#include <grpcpp/server_context.h>

#include <cstddef>
#include <string_view>

#include "Logger.h"

namespace mskdsp::display {
// 确保原本超出上位机帧限制的响应不会因为压缩而绕过大小限制。
inline constexpr std::size_t kDefaultLimit = 4 * 1024 * 1024;
inline constexpr std::size_t kPointTableLimit = 64 * 1024 * 1024;
inline constexpr std::size_t kModbusTableLimit = kPointTableLimit;

// Empty 请求的轻量读取选项只接受显式的 1，旧调用及增量快照继续获取完整内容。
inline bool HasDisplayFlag(const grpc::ServerContext* context, const char* key) {
  if (!context) return false;
  const auto& metadata = context->client_metadata();
  const auto it = metadata.find(key);
  return it != metadata.end() && it->second.size() == 1 && it->second.data()[0] == '1';
}

inline bool ShouldCompress(std::string_view accepted, std::size_t bytes, std::size_t limit = kDefaultLimit) {
  return accepted == "1" && bytes >= 4096 && bytes <= limit;
}

// 仅在支持本约定的只读客户端上启用。gRPC 仍负责标准压缩协商和消息封装。
inline void PrepareResponse(grpc::ServerContext* context, const google::protobuf::MessageLite& response,
                            std::string_view operation, std::size_t limit = kDefaultLimit) {
  if (!context) return;
  const auto& metadata = context->client_metadata();
  const auto it = metadata.find("x-msk-accept-gzip");
  if (it == metadata.end()) return;

  const auto bytes = response.ByteSizeLong();
  const bool compress = ShouldCompress({it->second.data(), it->second.size()}, bytes, limit);
  if (compress) context->set_compression_algorithm(GRPC_COMPRESS_GZIP);
  LOG_DEBUG("界面读取响应: 接口={}, 原始字节数={}, 选择压缩={}", operation, bytes, compress);
}

template <typename Table>
void PreparePointTableResponse(grpc::ServerContext* context, const Table& table, std::string_view operation) {
  const auto& page = table.page();
  LOG_DEBUG("点表读取响应: 接口={}, 偏移={}, 原始行数={}, 匹配行数={}", operation,
            page.offset(), page.unfiltered_total(), page.total());
  PrepareResponse(context, table, operation, kPointTableLimit);
}
}  // namespace mskdsp::display
