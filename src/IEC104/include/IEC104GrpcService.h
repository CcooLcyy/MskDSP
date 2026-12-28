#pragma once

#include <mutex>
#include <unordered_set>

#include <grpcpp/server_context.h>
#include <grpcpp/support/status.h>

#include "IEC104.grpc.pb.h"
#include "IEC104.h"
#include "IEC104.pb.h"
#include "LinkChanges.hpp"

namespace IEC104 {
class IEC104GrpcServiceImpl : public IEC104Proto::IEC104Service::Service {
public:
  void getIEC104(IEC104 *iec104);
  void StopFrameSubscriptions();
  grpc::Status SubscribeFrames(grpc::ServerContext *context, const IEC104Proto::SubscribeFramesRequest *request,
                               grpc::ServerWriter<IEC104Proto::FrameEvent> *writer) override;
  grpc::Status SubscribeAllFrames(grpc::ServerContext *context, const IEC104Proto::SubscribeAllFramesRequest *request,
                                  grpc::ServerWriter<IEC104Proto::FrameEvent> *writer) override;
  grpc::Status UpsertLink(grpc::ServerContext *context, const IEC104Proto::UpsertLinkRequest *request, IEC104Proto::LinkInfo *response) override;
  grpc::Status SetCommunicationMode(grpc::ServerContext *context, const IEC104Proto::SetCommunicationModeRequest *request,
                                    IEC104Proto::LinkInfo *response) override;
  grpc::Status RenameLink(grpc::ServerContext *context, const IEC104Proto::RenameLinkRequest *request, IEC104Proto::LinkInfo *response) override;
  grpc::Status GetLink(grpc::ServerContext *context, const IEC104Proto::GetLinkRequest *request, IEC104Proto::LinkInfo *response) override;
  grpc::Status ListLinks(grpc::ServerContext *context, const IEC104Proto::Empty *, IEC104Proto::ListLinksResponse *response) override;
  grpc::Status ListLinkChanges(grpc::ServerContext *context, const IEC104Proto::ListLinkChangesRequest *request,
                               IEC104Proto::ListLinkChangesResponse *response) override;
  grpc::Status DeleteLink(grpc::ServerContext *context, const IEC104Proto::DeleteLinkRequest *request, IEC104Proto::Empty *) override;
  grpc::Status StartLink(grpc::ServerContext *context, const IEC104Proto::StartLinkRequest *request, IEC104Proto::Empty *) override;
  grpc::Status StopLink(grpc::ServerContext *context, const IEC104Proto::StopLinkRequest *request, IEC104Proto::Empty *) override;
  grpc::Status UpsertPointTable(grpc::ServerContext *context, const IEC104Proto::UpsertPointTableRequest *request, IEC104Proto::Empty *) override;
  grpc::Status GetPointTable(grpc::ServerContext *context, const IEC104Proto::GetPointTableRequest *request, IEC104Proto::PointTable *response) override;
  grpc::Status QuerySoe(grpc::ServerContext *context, const IEC104Proto::QuerySoeRequest *request, IEC104Proto::QuerySoeResponse *response) override;
  grpc::Status SendTimeSync(grpc::ServerContext *context, const IEC104Proto::SendTimeSyncRequest *request, IEC104Proto::Empty *) override;
  grpc::Status GenerateSimulationValues(grpc::ServerContext *context, const IEC104Proto::SimulationRequest *request, IEC104Proto::SimulationSnapshot *response) override;
  grpc::Status SetSimulationValues(grpc::ServerContext *context, const IEC104Proto::SetSimulationValuesRequest *request, IEC104Proto::SimulationSnapshot *response) override;
  grpc::Status GetSimulationSnapshot(grpc::ServerContext *context, const IEC104Proto::SimulationRequest *request, IEC104Proto::SimulationSnapshot *response) override;
  grpc::Status ApplySimulationValues(grpc::ServerContext *context, const IEC104Proto::SimulationRequest *request, IEC104Proto::Empty *) override;
  grpc::Status ClearSimulationValues(grpc::ServerContext *context, const IEC104Proto::SimulationRequest *request, IEC104Proto::Empty *) override;
  grpc::Status SetSimulationPeriodicReport(grpc::ServerContext *context, const IEC104Proto::SimulationPeriodicReportRequest *request, IEC104Proto::SimulationPeriodicStatus *response) override;
  grpc::Status GetSimulationPeriodicStatus(grpc::ServerContext *context, const IEC104Proto::SimulationRequest *request, IEC104Proto::SimulationPeriodicStatus *response) override;

private:
  grpc::Status streamFrames(grpc::ServerContext *context, grpc::ServerWriter<IEC104Proto::FrameEvent> *writer,
                            const std::shared_ptr<FrameCapture>& capture, const std::string& connName,
                            const IEC104Proto::SubscribeAllFramesRequest *all);
  grpc::Status readLinks(IEC104Proto::ListLinksResponse *response, bool countOnly = false);
  mskdsp::display::LinkSnapshots<IEC104Proto::LinkInfo> linkSnapshots_;
  IEC104 *iec104_{nullptr};
  std::mutex frameSubscriptionMutex_;
  std::unordered_set<grpc::ServerContext*> frameSubscriptions_;
  bool frameSubscriptionsStopped_ = false;
};
}  // namespace IEC104
