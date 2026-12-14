#include "ModbusRTUPanelHardware.h"

#include <cerrno>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <string_view>
#include <sys/ioctl.h>
#include <unistd.h>

#include "Logger.h"

namespace ModbusRTU {
namespace {
constexpr auto kRetryInterval = std::chrono::seconds(1);
constexpr auto kDirection = "/sys/class/gpio/gpio197/direction";
constexpr auto kValue = "/sys/class/gpio/gpio197/value";

bool WriteNode(const char *path, std::string_view value) {
  const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  ssize_t count;
  do {
    count = ::write(fd, value.data(), value.size());
  } while (count < 0 && errno == EINTR);
  const int error = count < 0 ? errno : EIO;
  ::close(fd);
  if (count != static_cast<ssize_t>(value.size())) {
    errno = error;
    return false;
  }
  return true;
}

bool InitializeRun(bool on) {
  if (::access(kDirection, F_OK) < 0 && errno == ENOENT &&
      !WriteNode("/sys/class/gpio/export", "197") && errno != EBUSY) {
    return false;
  }
  // 设置输出方向时一并写入初值，退出后保留系统已导出的节点。
  return WriteNode(kDirection, on ? "high" : "low");
}
}  // 匿名命名空间

PanelHardware::~PanelHardware() {
  CloseBus();
}

void PanelHardware::CloseBus() {
  if (bus_ >= 0) {
    ::close(bus_);
    bus_ = -1;
  }
}

bool PanelHardware::Read(uint8_t reg, uint8_t &value) {
  i2c_smbus_data data{};
  i2c_smbus_ioctl_data request{I2C_SMBUS_READ, reg, I2C_SMBUS_BYTE_DATA, &data};
  if (::ioctl(bus_, I2C_SMBUS, &request) < 0) {
    return false;
  }
  value = data.byte;
  return true;
}

bool PanelHardware::Write(uint8_t reg, uint8_t value) {
  i2c_smbus_data data{};
  data.byte = value;
  i2c_smbus_ioctl_data request{I2C_SMBUS_WRITE, reg, I2C_SMBUS_BYTE_DATA, &data};
  return ::ioctl(bus_, I2C_SMBUS, &request) == 0;
}

bool PanelHardware::UpdateSerial(const PanelFrame &frame) {
  // 轮询时只访问有变化的灯位所在的寄存器组。重连时则重新同步所有灯位。
  uint16_t changed = (frame.controlled ^ controlled_) | (frame.lit ^ lit_);
  uint16_t initialize = frame.controlled & ~controlled_;
  if (bus_ < 0) {
    bus_ = ::open("/dev/i2c-4", O_RDWR | O_CLOEXEC);
    if (bus_ < 0 || ::ioctl(bus_, I2C_SLAVE, 0x27) < 0) {
      return false;
    }
    changed = frame.controlled | controlled_;
    initialize = frame.controlled;
  }
  // 两个端口可能只有一个写入成功。直到完整更新前，保留所有可能需要熄灭的位。
  controlled_ |= frame.controlled;
  return Update(changed, frame.lit, initialize);
}

void PanelHardware::Apply(const PanelFrame &frame) {
  // 末路关闭后不再有定时唤醒，即使在重试间隔内也尽力清灯。
  const bool closing = frame.controlled == 0;
  const bool serialChanged = bus_ < 0 || controlled_ != frame.controlled || lit_ != frame.lit;
  if (closing ? controlled_ != 0 : serialChanged && Clock::now() >= serialRetry_) {
    if (UpdateSerial(frame)) {
      controlled_ = frame.controlled;
      lit_ = frame.lit;
      serialRetry_ = {};
    } else {
      const int error = errno;
      CloseBus();
      serialRetry_ = Clock::now() + kRetryInterval;
      LOG_WARNING("ModbusRTU 面板收发灯更新失败，设备=/dev/i2c-4，地址=0x27，系统错误码={}", error);
    }
  }
  const bool runNeedsClear = run_.value_or(runRetry_ != Clock::time_point{});
  if (closing ? runNeedsClear : run_ != frame.run && Clock::now() >= runRetry_) {
    if (run_ ? WriteNode(kValue, frame.run ? "1" : "0") : InitializeRun(frame.run)) {
      run_ = frame.run;
      runRetry_ = {};
    } else {
      const int error = errno;
      run_.reset();
      runRetry_ = Clock::now() + kRetryInterval;
      LOG_WARNING("ModbusRTU 面板 RUN 灯更新失败，GPIO197，系统错误码={}", error);
    }
  }
  if (closing) {
    CloseBus();
    controlled_ = lit_ = 0;
    run_.reset();
    serialRetry_ = runRetry_ = {};
  }
}

}  // 命名空间 ModbusRTU
