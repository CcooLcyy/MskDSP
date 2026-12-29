set(PLATFORM_PROTO_ROOT "${CMAKE_SOURCE_DIR}/platform-proto")
set(PLATFORM_PROTO_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${PLATFORM_PROTO_GENERATED}")
set(PLATFORM_GRPC_PLUGIN "$<TARGET_FILE:gRPC::grpc_cpp_plugin>")
if(CMAKE_CROSSCOMPILING)
  set(PLATFORM_GRPC_PLUGIN "${VCPKG_INSTALLED_DIR}/${VCPKG_HOST_TRIPLET}/tools/grpc/grpc_cpp_plugin")
endif()
set(PLATFORM_PROTO_OUTPUTS
  "${PLATFORM_PROTO_GENERATED}/platform/v1/remote.pb.cc"
  "${PLATFORM_PROTO_GENERATED}/platform/v1/remote.pb.h"
  "${PLATFORM_PROTO_GENERATED}/platform/v1/remote.grpc.pb.cc"
  "${PLATFORM_PROTO_GENERATED}/platform/v1/remote.grpc.pb.h"
  "${PLATFORM_PROTO_GENERATED}/platform/v1/backup.pb.cc"
  "${PLATFORM_PROTO_GENERATED}/platform/v1/backup.pb.h"
  "${PLATFORM_PROTO_GENERATED}/platform/v1/backup.grpc.pb.cc"
  "${PLATFORM_PROTO_GENERATED}/platform/v1/backup.grpc.pb.h"
  "${PLATFORM_PROTO_GENERATED}/VerticalMaintenance.pb.cc"
  "${PLATFORM_PROTO_GENERATED}/VerticalMaintenance.pb.h"
  "${PLATFORM_PROTO_GENERATED}/VerticalMaintenance.grpc.pb.cc"
  "${PLATFORM_PROTO_GENERATED}/VerticalMaintenance.grpc.pb.h")
add_custom_command(OUTPUT ${PLATFORM_PROTO_OUTPUTS}
  COMMAND protobuf::protoc
    "--proto_path=${PLATFORM_PROTO_ROOT}"
    "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}"
    "--cpp_out=${PLATFORM_PROTO_GENERATED}"
    "--grpc_out=${PLATFORM_PROTO_GENERATED}"
    "--plugin=protoc-gen-grpc=${PLATFORM_GRPC_PLUGIN}"
    "${PLATFORM_PROTO_ROOT}/platform/v1/remote.proto"
    "${PLATFORM_PROTO_ROOT}/platform/v1/backup.proto"
    "${CMAKE_CURRENT_SOURCE_DIR}/VerticalMaintenance.proto"
  DEPENDS "${PLATFORM_PROTO_ROOT}/platform/v1/remote.proto"
    "${CMAKE_CURRENT_SOURCE_DIR}/VerticalMaintenance.proto"
    "${PLATFORM_PROTO_ROOT}/platform/v1/backup.proto" protobuf::protoc
  VERBATIM)
add_library(platformRemoteProto STATIC ${PLATFORM_PROTO_OUTPUTS})
set_target_properties(platformRemoteProto PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(platformRemoteProto PUBLIC "${PLATFORM_PROTO_GENERATED}")
target_link_libraries(platformRemoteProto PUBLIC gRPC::grpc++ protobuf::libprotobuf)

# 本机快照及回滚日志只供下位机解析，不加入平台的公开消息命名空间。
add_custom_command(OUTPUT "${PLATFORM_PROTO_GENERATED}/ConfigSnapshot.pb.cc"
                          "${PLATFORM_PROTO_GENERATED}/ConfigSnapshot.pb.h"
  COMMAND protobuf::protoc
    "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}"
    "--cpp_out=${PLATFORM_PROTO_GENERATED}"
    "${CMAKE_CURRENT_SOURCE_DIR}/ConfigSnapshot.proto"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ConfigSnapshot.proto" protobuf::protoc
  VERBATIM)
add_library(platformAgent STATIC
  PlatformAgent.cc PlatformAgentConfig.cc PlatformTunnel.cc PlatformAccessStore.cc VerticalMaintenance.cc
  PlatformAccessSupervisor.cc OrdinaryNetworkRuntime.cc
  BackupCipher.cc BackupRelay.cc BackupRestore.cc BackupSync.cc
  ConfigSnapshotStore.cc ConfigSnapshotData.cc ConfigSnapshotFiles.cc ConfigSnapshotStartup.cc
  ConfigSnapshotVertical.cc ConfigSnapshotReferences.cc
  "${PLATFORM_PROTO_GENERATED}/ConfigSnapshot.pb.cc"
  # 预演复用各模块的校验逻辑，不加载插件或启动现场任务。
  ../AGVC/AGC/AGCGroupValidation.cc ../AGVC/AGC/AGCDefaultPoints.cc ../AGVC/AGC/AGCControlProfileStore.cc
  ../AGVC/AVC/AVCGroupValidation.cc ../AGVC/AVC/AVCDefaultPoints.cc
  ../Calc/CalcValidation.cc ../Calc/CalcLogicExpression.cc
  ../ControlOrchestrator/ControlOrchestratorStore.cc
  ../IEC104/IEC104PointTable.cc ../DLT645/DLT645PointTable.cc ../ModbusRTU/ModbusRTUPointTable.cc)
target_include_directories(platformAgent PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(platformAgent PRIVATE
  ../AGVC/AGC/include ../AGVC/AVC/include ../Calc/include ../ControlOrchestrator/include
  ../IEC104/include ../DLT645/include ../ModbusRTU/include)
target_link_libraries(platformAgent PUBLIC platformRemoteProto moduleManager dspProto
  mskdspConfigStore Boost::json OpenSSL::Crypto)
target_sources(platformAgent PRIVATE FieldRelay.cc FieldRelayCipher.cc)
