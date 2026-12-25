#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <stdexcept>
#include <string>
#include <thread>

// 直连与现场中继共用随机环回后端，只有收到对端发送方向的 EOF 才写响应尾部。
class HalfCloseBackend {
public:
  HalfCloseBackend() {
    listener_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener_ < 0 || bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
        listen(listener_, 1) != 0)
      throw std::runtime_error("创建测试环回服务失败");
    socklen_t size = sizeof(address);
    getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &size);
    port = ntohs(address.sin_port);
    worker_ = std::jthread([this] {
      const int client = accept(listener_, nullptr, nullptr);
      if (client < 0)
        return;
      // 即使被测半关闭逻辑故障，测试后端也必须有限时间退出。
      timeval timeout{5, 0};
      setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      std::array<char, 4096> buffer{};
      std::string request;
      ssize_t count;
      while ((count = recv(client, buffer.data(), buffer.size(), 0)) > 0)
        request.append(buffer.data(), count);
      const std::string response = request + "尾部";
      size_t offset = 0;
      while (offset < response.size()) {
        const auto written = send(client, response.data() + offset, response.size() - offset, MSG_NOSIGNAL);
        if (written <= 0)
          break;
        offset += written;
      }
      shutdown(client, SHUT_WR);
      close(client);
    });
  }
  ~HalfCloseBackend() {
    shutdown(listener_, SHUT_RDWR);
    close(listener_);
  }
  uint16_t port;

private:
  int listener_;
  std::jthread worker_;
};
