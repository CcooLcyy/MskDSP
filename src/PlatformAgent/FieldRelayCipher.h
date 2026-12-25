#pragma once

#include <google/protobuf/message_lite.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace mskdsp::platformagent {
inline constexpr std::size_t kRelayPacketBytes = 128 * 1024;
inline constexpr std::size_t kRelayNonceBytes = 32;

// 一个对象仅服务一条流的一个方向。不可复制、重置或在认证失败后继续使用。
class FieldRelayCipher {
public:
  FieldRelayCipher() = default;
  ~FieldRelayCipher();
  FieldRelayCipher(const FieldRelayCipher &) = delete;
  FieldRelayCipher &operator=(const FieldRelayCipher &) = delete;
  bool Init(std::string_view verifier, std::string_view device, std::string_view direction,
            std::string_view tunnel, std::string_view dspNonce, std::string_view platformNonce);
  bool Seal(const google::protobuf::MessageLite &message, std::string *sealed);
  bool Open(std::string_view sealed, google::protobuf::MessageLite *message);

private:
  using Iv = std::array<unsigned char, 12>;
  bool Begin(Iv &iv);
  std::array<unsigned char, 32> key_{};
  uint64_t sequence_{};
  bool initialized_{false};
  bool failed_{false};
};
}  // namespace mskdsp::platformagent
