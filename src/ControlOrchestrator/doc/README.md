# 命令编排配置示例

上位机调用 `UpsertSequence` 保存一条编排。下例展示请求的 Protobuf JSON 表示，仅供核对字段。保存前需先在 DataCenter 确认源端点与路由，并按实际设备替换连接名和点名。

```json
{
  "createOnly": true,
  "config": {
    "sequenceName": "逆变器遥调前置合闸",
    "steps": [
      {
        "stepName": "遥控合",
        "source": { "moduleName": "ModbusRTU", "connName": "逆变器1", "tag": "remote_close" },
        "value": { "boolValue": true },
        "timeoutMs": 3000,
        "delayAfterMs": 200
      },
      {
        "stepName": "有功遥调",
        "source": { "moduleName": "ModbusRTU", "connName": "逆变器1", "tag": "active_power" },
        "useTriggerValue": true,
        "timeoutMs": 5000
      }
    ]
  }
}
```

此例仅允许新建，避免覆盖同名编排。保存配置不会执行命令。实际执行时，第二步需要提供触发值。字段定义见 [ControlOrchestrator.proto](../../../protobuf/ControlOrchestrator.proto)。
