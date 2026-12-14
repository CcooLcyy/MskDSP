#pragma once

#include <sys/random.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <string>

namespace mskdsp::display {
// Linux 设备上不等待熵池就绪。随机源暂不可用时返回空串，由调用方回退到下轮全量读取。
inline std::string NewCursor() {
  std::array<unsigned char, 16> bytes{};
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto size = ::getrandom(bytes.data() + offset, bytes.size() - offset, GRND_NONBLOCK);
    if (size < 0 && errno == EINTR) continue;
    if (size <= 0) return {};
    offset += static_cast<std::size_t>(size);
  }
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  result.reserve(bytes.size() * 2);
  for (const auto byte : bytes) {
    result.push_back(hex[byte >> 4]);
    result.push_back(hex[byte & 15]);
  }
  return result;
}
}  // namespace mskdsp::display
