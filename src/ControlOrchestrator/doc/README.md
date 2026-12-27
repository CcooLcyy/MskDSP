# 命令编排配置示例

列表通过 `QuerySequences` 按编排名排序后读取窗口，每条编排包含最多八步。偏移从零开始，长度为零只计数，每次最多 512 条。切换设备、查询条件或版本后废弃旧窗口。仅旧设备明确不支持分页时改用 `ListSequences`。新建或编辑打开后再加载连接目录，点名由各连接选择器按搜索词分页查询。保存、删除、重试的路由同步必须取得完整编排清单，防止清掉离屏编排使用的标签。验收覆盖计数、越界、更新后版本变化、保存前重新核对和离屏编排保留。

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
