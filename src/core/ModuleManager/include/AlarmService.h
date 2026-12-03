#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

namespace grpc {
class Service;
}

namespace mskdsp::alarm {

enum class Kind { RtuAcquisition = 1, Iec104Interrupted = 2, Iec104ConnectTimeout = 3 };
enum class EndReason { Recovered = 1, Stopped = 2 };

void Raise(std::string_view module, std::string_view connection, Kind kind,
           std::string_view detail, std::uint64_t occurrences = 1);
void Close(std::string_view module, std::string_view connection, Kind kind, EndReason reason);
void RenameSource(std::string_view module, std::string_view oldName, std::string_view newName);
void DeleteSource(std::string_view module, std::string_view connection);

std::shared_ptr<grpc::Service> MakeService();

}  // namespace mskdsp::alarm
