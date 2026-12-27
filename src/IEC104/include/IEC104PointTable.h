#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <grpcpp/support/status.h>

#include "IEC104.pb.h"
#include "PointTablePage.hpp"
#include "mskdsp/Decimal20.hpp"

namespace IEC104 {

class PointTable {
public:
  struct Point {
    std::string tag;
    uint32_t ioa = 0;
    IEC104Proto::PointType type = IEC104Proto::POINT_TYPE_UNSPECIFIED;
    IEC104Proto::PointBusinessType businessType = IEC104Proto::POINT_BUSINESS_TYPE_UNSPECIFIED;
    mskdsp::numeric::Decimal20 scale =
        mskdsp::numeric::Decimal20::FromInt64(1).value();
    mskdsp::numeric::Decimal20 offset;
    mskdsp::numeric::Decimal20 deadband;
    bool fixedValueEnabled = false;
    double fixedValue = 0;
    IEC104Proto::RemoteControlType remoteControlType =
        IEC104Proto::REMOTE_CONTROL_TYPE_SINGLE;
    IEC104Proto::CommandExecutionMode commandExecutionMode =
        IEC104Proto::COMMAND_EXECUTION_MODE_SELECT_EXECUTE;
    bool soeEnabled = false;
  };

  grpc::Status Upsert(const google::protobuf::RepeatedPtrField<IEC104Proto::Point>& points, bool replace);

  std::optional<Point> FindByTag(const std::string& tag) const;
  std::optional<Point> FindByIoa(uint32_t ioa) const;
  std::string TagByIoa(uint32_t ioa) const;

  static IEC104Proto::PointBusinessType InferBusinessType(uint32_t ioa,
                                                           IEC104Proto::PointType type);
  static bool IsSimulationBusinessType(IEC104Proto::PointBusinessType businessType);

  std::vector<std::string> Tags() const;
  void ToProto(const std::string& connName, IEC104Proto::PointTable* out) const;
  grpc::Status ReadPage(const IEC104Proto::PointPageQuery& query, IEC104Proto::PointTable* out) const;

private:
  grpc::Status validatePoint(const IEC104Proto::Point& point) const;
  grpc::Status insertOrUpdatePoint(const IEC104Proto::Point& point);

  std::unordered_map<std::string, Point> byTag_;
  std::unordered_map<uint32_t, std::string> tagByIoa_;
  mutable mskdsp::display::PointPageIndex<Point> pageIndex_;
};

}  // namespace IEC104
