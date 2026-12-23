# ModbusRTU 模块

## DataCenter 通信状态

每个连接自动注册只读系统点 `__communication_state`，使用现有 DataCenter 点发布和路由接口；值为 UINT16：0 未知、1 通信正常、2 通信异常、3 已停止。创建或恢复发布已停止，开始轮询发布未知，每轮完成后持续发布通信状态心跳，停止旧轮询后发布已停止。此点独立于遥测死区，普通协议点表禁止占用同名标签。

通信正常沿用本轮至少一个点成功解析的判据，不保证所有点或控制写入成功。消费者应同时检查质量与心跳超时；AGC 成员可选择该点关联参与控制。其他协议模块可复用公共 `mskdsp/CommunicationState.hpp` 的名称和值语义。详见 [设计与验收](../../../doc/AGC通信状态参与控制设计.md)。

## 简介

点值的采集品质、异常时旧值保留及 IEC104 上送规则见 [采集品质与104上送](采集品质与104上送.md)。
ModbusRTU 模块负责管理 ModbusRTU 链路与点表，当前同时支持两种传输方式：
- `TRANSPORT_SERIAL`：本地串口直连，保留原有直接操作串口能力。
- `TRANSPORT_MQTT_UART`：通过 `MQTTManager + uartManager` 透传原始 RTU 报文。

控制面支持由上位机直连或 ConfigPusher 通过 gRPC 下发；数据面通过 DataCenter 发布、读取与命令路由完成闭环。实际部署中，ConfigPusher 更适合作为初始化导入方式，运行期也可由上位机直连调整。

## 能力清单
- 主站读取线圈（0x01）与保持寄存器（0x03）。
- 主站读取输入寄存器（0x04）。
- 主站写单线圈（0x05）、写单寄存器（0x06）与写多寄存器（0x10），通过 DataCenter 路由触发。
- 本地串口直连与 MQTT UART 透传两种主站链路可并存。
- 支持显式区间抄读 `read_plan`。
- 支持点表 `scale/offset/deadband` 工程量换算。
- 支持通过 MQTT UART 透传原始 RTU 帧，并输出完整收发报文日志。

## 接口与运行
- Protobuf：`protobuf/ModbusRTU.proto`
- gRPC Service：`ModbusRTUProto::ModbusRTUService`
- 对外 gRPC：随机 `0.0.0.0:<port>`（17001-17999）
- 内部 gRPC：`./socket/ModbusRTU.sock`
- 模块静态依赖：`DataCenter`、`MQTTManager`；通过 ModuleManager 启动时会按依赖拓扑一并拉起。
- 顶层全局配置提供 `UpdateConfig` 写接口与幂等的 `GetConfig` 回读接口，供上位机做界面回显、配置对账与一致性校验；未配置时返回 `configured=false`。

## 配置来源
- 运行时配置既可由上位机直连下发，也可由 ConfigPusher 批量下发；后者更适合作为初始化导入方式。
- 示例文件：`package/conf/configPusher/modbus_rtu.jsonc`
- 当存在 `TRANSPORT_MQTT_UART` 链路时，ConfigPusher 会先调用 `UpdateConfig` 下发顶层 `modbus_rtu.mqtt`，再继续下发链路/点表；配置类 RPC 成功后链路仍保持 `STOPPED`，需由上位机显式调用 `StartLink` 启动模块内的链路连接功能。

## 配置持久化（当前实现）
- 当前实现会将已下发的 MQTT/链路/点表配置本地持久化到 `./conf/config.db`，用于模块重启后的自动恢复。
- SQLite 配置项：`ModbusRTU/mqtt`、`ModbusRTU/links`、`ModbusRTU/point_tables`。
- 兼容策略：不再读取旧 `.pb/.tmp/.bak` 配置文件；SQLite 中没有对应配置项时返回空配置，等待上位机或 ConfigPusher 重新下发。
- 恢复时会重新向 DataCenter 获取/确认 `conn_id`，并同步该链路的 tags 到 DataCenter 连接标签注册表。
- 恢复期间 `ListLinks` 和 `ListLinkChanges` 返回可选的 `restore_progress`，上位机据此显示处理进度。连接列表整批发布后才开始自动轮询。进度不代表通信状态，详见[协议配置页增量同步](../../../doc/协议配置页增量同步.md)。
- ModbusRTU 当前采用的“可运行最小条件”为：链路对象状态不是 `PENDING_DELETE`、已经恢复出有效 `conn_id`、点表已成功恢复或下发，且 `TRANSPORT_MQTT_UART` 链路的 MQTT 全局配置也已经恢复或下发成功；若 `address_base=ONE`，点表中还不能存在 `address=0` 的记录。
- 配置类 RPC 成功后，仅表示配置已更新到内存并完成必要落盘或 tags 同步，不会自动启动模块内的链路连接功能；链路会保持 `STOPPED`，等待上位机显式调用 `StartLink`。
- 模块启动后，恢复出的链路若满足上述最小条件，仍会自动进入运行态。
- 若 SQLite 配置解析失败、点表非法、链路与点表不匹配、MQTT 配置不完整或自动启动失败，ModbusRTU 仅记录中文日志并保持模块服务在线，等待上位机后续修正配置。
- `StartLink` RPC 是显式启动模块内链路连接功能的唯一入口，并保持幂等语义：链路已在运行时直接返回成功。
- `last_error`、总线实例、轮询线程、订阅线程与运行中的收发状态不落盘。

### 运行错误提示恢复规则

- `last_error` 表示当前仍需关注的最近一次运行错误，不是永久历史记录；历史详情以模块日志为准。
- 轮询过程中只要一个完整轮询周期内所有实际读取操作及 DataCenter 点值上报均成功，ModbusRTU 会立即清除由轮询产生的 `last_error`。死区过滤不视为失败。
- 轮询成功不会清除写点命令错误；写命令错误仅在后续写命令成功后清除，避免正常轮询掩盖写入故障。
- 链路启动、配置校验、总线打开和删除失败等生命周期错误不会被轮询成功清除，仍需通过对应控制操作处理。

### 连接状态显示

- `state` 表示链路生命周期：`STOPPED`、`RUNNING` 或 `PENDING_DELETE`，用于控制启停操作。
- 停止轮询时，`StopLink` 会唤醒正在等待下一轮的轮询线程，停止耗时不再包含剩余轮询间隔。已经发出的串口或 MQTT 读写仍按各自的超时处理。
- 轮询线程、命令处理和链路总线清理完成后，链路才进入 `STOPPED`。若已处于 `PENDING_DELETE`，停止后保留该状态，供后续重试删除。上位机在停止请求完成后即可继续删除或重启链路。
- `communication_state` 表示最近一轮实际抄读的现场通信健康状态，独立于 `state`。
- 链路启动、停止或重启后先为 `UNSPECIFIED`（等待首轮抄读）。
- 一轮抄读中只要至少一个点收到合法 RTU 帧并完成解析，就置为 `HEALTHY`；整轮没有任何有效点则置为 `UNHEALTHY`。
- DataCenter 上报失败和死区过滤不影响现场通信健康统计；停止链路不会伪装成运行中的通信异常。

### 直连与 MQTT 共享串口时的调度、启停和删除

- 多条连接共用一个远端串口时，串口参数及超时等总线参数必须相同。第一条连接成功打开总线后，后续连接直接增加引用并启动连接轮询。首次打开失败应释放该引用，最后一条连接清理完毕才关闭总线。同一本地串口的直连连接也复用单口调度。检查已经打开的直连串口不等待其他连接的应答，连续超时重置后仍按原配置重开。
- 同一总线上读、写仍按完整事务串行执行。停止或删除连接时，等待总线的轮询读（线圈、寄存器、显式读块）立即退出，不再补发，也不计入采集失败、失效品质或通信异常。已提交给本地串口或 MQTT 的请求仍等实际结果或原超时，不能提前释放串口或重试写入。手动停止连接仍按原规则标记历史采样不再实时。
- 每个物理串口独立调度，目标是在 60 秒内尽量让每台逆变器都有一笔新实测。按 AGC 重试写、首次写、写已确认首读、写未确认首读、仍缺实测的重读、已有实测的补读、普通读写依次选取，同级先进先出。新请求不能抢占已获准或在途的事务，其他串口无需等待本口结束。
- 连接的写线程取出就绪设点后调用 `beginAgcWrite()` 登记该口任务。只要有任务仍在写阶段，就允许同口其他就绪写继续执行，暂缓所有读和普通写。写返回至判断重试的间隙也保持此约束。重试入队时由 `BusTarget.retryWrite` 标记，仅对 AGC 写生效。每笔优先读前调用 `AgcTask::beginFeedback(stage)`，并在 `BusTarget.readStage` 传递同一阶段。总线按阶段记录活动任务，处理上一笔结果和下一笔入队之间也不放行更低优先级事务。
- 同口写阶段结束后先安排所有首读，再安排缺测重读和已有实测的补读。新到的 AGC 写可在下一次授权时优先执行。最后一个任务退出后，普通读写按原顺序自动恢复，停止的轮询可撤销，已接受的普通写须排空。持续有 AGC 任务时，普通采集间隔可能延长，等待的反馈可能到期。总线关闭须等任务、排队和在途事务全部结束。无需上位机新增配置。
- AGC 有功写仅对同一 Modbus RTU 连接的数值寄存器设点和实际有功读点生效。只有已提交的绝对设点发生超时或通信不可用时才立即排队重试本机一次，沿用原标识。设备明确拒绝、增量和普通写均不重试。已经提交的 AGC 写未获成功应答时仍优先读取实际有功，包括设备拒绝和增量写失败。首笔新实测成功上送后即停止，保留写错误，不附带 AGC 反馈标识，不计作写入确认。未提交、已撤销和已过期的写不安排回读。
- 优先读复用写线程，显式抄读选取完整覆盖该点的最小已配置区间。正常每台每轮最多三次优先读，尚未成功上送新实测的设备优先于已有实测的设备补读。新命令、停链、同点后续写入或过期会阻止未提交的追加事务。读失败不重写。
- 单个读点连续两轮用尽优先读机会且均未获得有效实测，后续每轮仅尝试一次优先读，保留该台写和写重试机会。该点普通读或优先读恢复有效实测后解除限次，重新启动连接时也重置。其他设备的优先读次数不受影响。
- 关联实测上送成功后，按 `AgcPowerDispatch.read_target` 中的成员倍率和偏移换算到 kW。首次精确等于本次绝对写的编码设点或增量对应的绝对目标时立即停补读。未到位或缺少有效换算参数时，仍按连续两笔成功上送的关联实测相同停止补读。普通轮询也可提供本次写后的新实测，停止补读不关闭关联窗口。
- 从收到该成员命令起，首写、重试、优先读和关联窗口共用 60 秒，过期不再提交。窗口内正常轮询的有效变化值保留当前标识，最多额外上送 3 次原本会被死区过滤的轮询样本。优先读不占该名额，不单独更新轮询心跳或整轮告警计数。
- 整数寄存器绝对设点的关联实测可附带 `AgcPowerFeedback.write_grid`。步长取写点倍率的绝对值，设点按实际写入的整数、倍率和偏移换算。可上调、下调步数按工程值方向计算，负倍率时方向互换。实测值始终来自读点。增量或无法换算的写点不附带该信息。上位机沿用原点表和配对路由，无需增加配置或查询。
- 同源同点的新绝对设点可以替换尚未发出的旧设点。已经收到的不同增量逐笔执行，重连时跳过已接收的同一标识。断流时 DataCenter 每个目标点只保留最新值，不能据此补齐断流期间的每一笔增量。手动写入同一设点后，后续实测不再携带旧 AGC 标识。
- 停止或删除先关闭该连接的命令入口，取消订阅并丢弃队列中尚未取出的命令。等待轮询、订阅线程和已接受的同步命令结束期间，允许增删、修改和启动其他连接。该连接的名称保留到操作结束，针对它的启停、删除、配置、点表保存及涉及该名称的重命名返回 `FAILED_PRECONDITION`。上位机应等当前操作返回后刷新状态，再按需重试。
- 清理时核对连接身份和运行代次，回收总线后再完成停止。删除仍需等待 DataCenter 清理并按最新状态持久化，不能覆盖等待期间其他连接已保存的修改。DataCenter 删除失败仍保留 `PENDING_DELETE` 供重试。并发保护仅在内存中生效，不新增持久化状态或修改 RPC 格式。
- 模块退出先通知所有连接停止轮询和命令处理，再逐一等待已提交的收发结束并回收资源。单独停止一条连接不打断其他连接。

验收时分别用伪串口和可控的 MQTT 应答阻塞一笔事务。在放行前，同口另一条连接应可启动连接轮询，排队读可随停止或删除退出。停止在途连接时，其他连接配置应能保存和删除，同名修改应被拒绝，原操作必须等到放行后才能成功。模块退出时，排队读应在放行前全部撤销，放行后没有补发。恢复配置后核对连接、点表和待删除记录。

核对普通队列顺序时，在同一笔在途请求后依次排入多笔普通读写，分别取消队首和中间的读，再加入新读。取消应在放行前返回，剩余普通读写必须按原顺序各发送一次。AGC 任务持有期间核对普通请求在空闲口也不能提前发帧，任务释放后自动恢复。详见 [AGC 有功控制与直连、MQTT 串口反馈调度](../../../doc/AGC有功控制与MQTT串口反馈调度.md)。

核对控制顺序时，直连与 MQTT 分别在一笔在途事务后排入超过 8 笔首次写、重试写、四类优先读以及普通读写。重试先于排队的首次写，全部控制写结束才允许回读。补读已在途时再加入首读，应等待该笔结束，随后先于其余补读执行。模拟同口任务从写阶段切换到已确认首读、再切换到缺测重读，阶段之间的间隙不允许低优先级事务插队。撤销或到期的请求不发帧、不生成提交序号。写失败后尚未排入重试时不能插入读，任务取消后总线可继续排空并关闭。

## 传输模式

### 1. 本地串口直连
- `transport_type = TRANSPORT_SERIAL`
- 使用 `serial.device` 打开本地串口。
- 链路按主站方式执行轮询与写点。
- 同一串口总线上的读写串行执行。每次发送前确认线路至少静默 `t3.5`。波特率不高于 19200 时，按起始位、数据位、校验位和停止位计算 3.5 个字符的时长并向上取整；更高波特率使用 1.75 ms。
- 普通事务分段接收沿用 `serial.read_timeout_ms`，有功控制及优先反馈按单笔事务限制应答时间，详见下方超时配置。超时、接收错误或帧校验失败会让本次事务失败，并让串口至少再隔离一个 `read_timeout_ms`。恢复期间丢弃收到的字节，最后一个字节到达后重新计算静默时间。隔离结束且线路静默后才发送下一笔。线路持续有数据时报告恢复超时。因连续超时自动重开串口时继续执行原有隔离。
- `0x03`、`0x04` 的回包不携带起始寄存器地址。配置读超时时应覆盖现场最慢从站的响应时间，并保证迟到帧的最后一个字节落在隔离窗口内。恢复过程不重发写请求。

验收覆盖同站号、同功能码、同长度但不同寄存器的连续请求。前一笔超时后注入有效的迟到回包，确认下一笔在隔离结束后才发送，采集结果只接收下一笔的实际回包。帧间静默用同一端口的连续读写验证，上板后从物理总线测量实际帧间隔。

#### 直连 485 面板指示灯

适用于设备树型号为 `sun55iw6`、面板按下表接线的下位机。使用前应停止同机的 `app@uartManager.service`，确保重启后也不会争用串口和面板。MskDSP 不修改系统服务。容器需能读设备树、访问 `/dev/i2c-4` 并写入 GPIO197 的 sysfs 节点。沿用原有 `serial.device`，无需上位机增加配置。MQTT 透传、伪串口、其他节点及其他型号均不操作面板。

| 面板端口 | serial.device | TX | RX |
| --- | --- | --- | --- |
| 485-1 | `/dev/ttyAS6` | P1.1 | P1.0 |
| 485-2 | `/dev/ttyAS3` | P1.3 | P1.2 |
| 485-3 | `/dev/ttyAS4` | P1.5 | P1.4 |
| 485-4 | `/dev/ttyAS7` | P1.7 | P1.6 |
| 485-5 | `/dev/ttyAS14` | P0.6 | P0.7 |
| 485-6 | `/dev/ttyAS5` | P0.4 | P0.5 |

- 首路对应串口成功打开后，RUN 灯（GPIO197）亮、灭各 500 ms。共用串口按总线计，连续超时引起的内部重开保留原有指示。关闭总线时熄灭对应收发灯，最后一路关闭时同时熄灭 RUN。
- 请求完整写入后闪 TX，实际读到字节即闪 RX，包括校验失败、部分回包和恢复期间丢弃的迟到数据。无字节超时不闪 RX。指示灯只反映串口活动，不能用来判定事务成功。
- 同一盏灯从最近一次活动起保持约 20 ms，多路可同时点亮。串口线程只报告事件，模块内单一后台线程负责定时和硬件访问。TPT29555A 使用地址 `0x27`，输出寄存器 `0x02/0x03` 低电平点亮，方向寄存器 `0x06/0x07` 清零设为输出。读改写仅涉及接管的灯位，保留 232 和其他未使用的位。
- I²C 或 GPIO 不可用时分别记录告警并限频重试，不改变串口收发结果、超时和迟到帧隔离规则。

验收时逐路核对面板编号和方向，检查无回包时只有 TX、错帧和迟到回包仍闪 RX、多路并发互不覆盖。关闭其中一路后其余灯继续工作，关闭最后一路后面板受控灯熄灭。硬件不可用时检查通信和错误恢复仍按原规则执行。

### 2. MQTT 串口透传
- `transport_type = TRANSPORT_MQTT_UART`
- `serial_port` 表示远端 `uartManager` 的串口标识，例如 `RS485-1`。
- `serial` 中只保留远端串口参数：`baud_rate/data_bits/parity/stop_bits`。
- `serial.device` 在该模式下忽略。
- 链路按主站方式执行轮询与写点。

## 顶层 MQTT 配置
仅当存在 `TRANSPORT_MQTT_UART` 链路时需要配置：

```jsonc
{
  "modbus_rtu": {
    "mqtt": {
      "host": "127.0.0.1",
      "port": 1883,
      "client_id": "dlt645",
      "username": "",
      "password": "",
      "keepalive_sec": 30,
      "clean_session": true,
      "connect_timeout_ms": 3000
    }
  }
}
```

字段说明：
- `host/port`：MQTT broker 地址。
- `client_id/username/password`：连接身份参数。
- `keepalive_sec/clean_session/connect_timeout_ms`：连接行为参数。

## LinkConfig 关键字段
- `conn_name`：链路名，模块内唯一。
- `transport_type`：`TRANSPORT_SERIAL` 或 `TRANSPORT_MQTT_UART`。
- `serial`：串口参数；MQTT UART 场景下表示远端串口参数。
- `device_id`：目标设备地址，范围 `1..247`。
- `poll_interval_ms`：主站轮询周期。
- `address_base`：地址基准，支持 `ZERO/ONE`。
- `read_plan`：主站显式区间抄读配置。
- `serial_port`：MQTT UART 场景必填。
- `request_timeout_ms` 仅用于 MQTT UART 单次请求。未配置或填 `0` 时使用 `2000ms`，已配置的非零值（包括原有的 `3000ms`）保持不变。新增连接复用远端串口时应填写与已有连接相同的值，参数不一致时拒绝保存。
- AGC 有功控制写、失败重试及优先反馈读按单笔事务限制应答等待时间，上限为 `1000ms`。更短的现场配置继续生效。MQTT UART 的 `taskTimeout` 和 MQTT 请求等待超时取同一个值。直连串口以 `serial.read_timeout_ms` 为基础，AGC 应答头、正文及异常帧尾共用一次等待时间。发送前静默及失败后迟到帧隔离仍按原规则执行，另计耗时。
- 验收时在同一接口交替执行控制写、优先反馈读、普通读写。配置 `3000ms` 时，前两类应答等待上限为 `1000ms`，普通读写仍用 `3000ms`。配置 `500ms` 时均用 `500ms`。直连分段返回帧头后仍须在原截止时间内收到完整 AGC 应答。事务切换不修改共享串口及保存的配置。
- `serial_byte_timeout_ms`：对应 `uartManager.byteTimeout`，默认 `100ms`。
- `serial_frame_timeout_ms`：对应 `uartManager.frameTimeout`，默认 `100ms`。
- `serial_est_size`：对应 `uartManager.estSize`，默认 `256`。

## 点表说明
- `FUNCTION_READ_COILS` 仅支持 `DATA_TYPE_BOOL`。
- `FUNCTION_READ_HOLDING_REGISTERS` 支持 `DATA_TYPE_UINT16/DATA_TYPE_UINT32/DATA_TYPE_INT16/DATA_TYPE_INT32`。
- `FUNCTION_READ_INPUT_REGISTERS` 支持 `DATA_TYPE_UINT16/DATA_TYPE_UINT32/DATA_TYPE_INT16/DATA_TYPE_INT32`。
- `FUNCTION_WRITE_SINGLE_COIL`（0x05）仅允许 `DATA_TYPE_BOOL`、`reg_count=1`；写入 `true` 使用标准值 `0xFF00`，写入 `false` 使用 `0x0000`。
- `FUNCTION_WRITE_SINGLE_REGISTER`（0x06）允许 `DATA_TYPE_BOOL/DATA_TYPE_UINT16/DATA_TYPE_INT16`、`reg_count=1`；BOOL 按工程约定写入寄存器值 `1/0`。
- `FUNCTION_WRITE_MULTIPLE_REGISTERS` 支持 `DATA_TYPE_UINT16/DATA_TYPE_UINT32/DATA_TYPE_INT16/DATA_TYPE_INT32`。
- `0x0F` 写多线圈当前未实现；如需批量线圈控制，需另行设计点表映射。
- BOOL 写点忽略 `scale/offset/deadband/word_order/byte_order`；数值写点按配置执行工程量换算。
- 读寄存器点位按 `value = raw * scale + offset` 做工程量换算；写寄存器点位按 `raw = (value - offset) / scale` 反向换算。
- `deadband` 仅对读寄存器上报生效；写寄存器点位忽略。
- `scale=0` 视为 `1`，计算公式为 `value = raw * scale + offset`。
- `deadband <= 0` 表示不过滤；当 `>0` 时，`|delta| < deadband` 过滤，`|delta| >= deadband` 上报。

## 主站写点闭环
- 同步命令：IEC104 等需要协议级确认的模块调用 `DataCenter.ExecuteCommand` 后，DataCenter 按 `Route` 将命令同步转交给 ModbusRTU 的 `CommandExecutor.ExecuteCommand`。ModbusRTU 按目的端点的 `conn_id/conn_name + tag` 定位运行中的链路和写点，发送 `0x05/0x06/0x10` RTU 报文并等待从站响应。
- 同步命令仅在收到并校验通过 Modbus 写响应后返回 `COMMAND_ACCEPTED`；链路未运行时返回目标不可用，目的点不存在或不是写点时返回业务拒绝，通信超时或总线异常时返回对应失败状态，供 IEC104 形成肯定或否定确认。
- 异步命令：上位机或其他不需要同步确认的模块仍可将命令发布到 DataCenter 源端点，再通过 `Route` 路由到 ModbusRTU。ModbusRTU 主站链路进入运行态后，会按当前 `conn_id + tag` 订阅本连接内所有写点，收到更新后自动编码并发送 `0x05/0x06/0x10` RTU 报文。
- `0x05` 是标准写单线圈：BOOL 为 `true` 时数据域为 `FF 00`，为 `false` 时数据域为 `00 00`。
- `0x06 + BOOL` 是工程约定的写单寄存器遥控：BOOL 为 `true` 时寄存器值为 `1`，为 `false` 时寄存器值为 `0`。
- `FUNCTION_WRITE_SINGLE_REGISTER` 适合单个 16 位设定值。
- `FUNCTION_WRITE_MULTIPLE_REGISTERS` 适合 32 位设定值，或明确要求用 `0x10` 下发的 16 位设定值。
- 命令值支持 DataCenter `double/int/bool`；`bool` 会按 `0/1` 处理。
- 当前不额外发布“写成功确认点”；如需确认，建议由设备侧回传读点或由上位机结合现场协议响应判断。

## MQTT UART 对接约束
该部分按 UART 设计文档实现，不自定义协议。

请求 Topic：
`AGVC/uartManager/JSON/transparant/notification/{port}/data`

响应 Topic：
`uartManager/AGVC/JSON/transparant/notification/{port}/data`

请求 JSON 字段：
- `token`
- `timestamp`
- `port`
- `prio`
- `prm`
- `byteTimeout`
- `frameTimeout`
- `taskTimeout`
- `param`
- `estSize`
- `data`（Base64 编码后的 RTU 原始帧）

响应 JSON 字段：
- `token`
- `timestamp`
- `prm`
- `port`
- `status`
- `data`（Base64 编码后的 RTU 原始帧）

说明：
- 设计文档中的 Topic 关键字拼写固定为 `transparant`，实现保持一致。
- MQTT UART 路径对 ModbusRTU 只做原始 RTU 报文透传，不做 645 式档案管理。

## 示例
完整示例见 `package/conf/configPusher/modbus_rtu.jsonc`，其中包含：
- 一个 `TRANSPORT_SERIAL` 本地串口主站示例。
- 一个 `TRANSPORT_MQTT_UART` 远端串口主站示例。

## 集成说明
涉及上位机页面结构、控件布局、参数校验与操作流程的统一说明，见 `doc/上位机设计指导.md`。本模块集成时需额外注意以下事实约束：

- `TRANSPORT_MQTT_UART` 模式下，顶层 `mqtt` 与链路级 `serial_port`/`serial.*` 必须成组提供。
- 链路固定按主站方式运行，无需额外引入独立 `mode` 选项。
- `FUNCTION_WRITE_SINGLE_COIL` 仅允许 BOOL 单线圈写入；`FUNCTION_WRITE_SINGLE_REGISTER` 允许 BOOL、UINT16 或 INT16 单寄存器写入；`FUNCTION_WRITE_MULTIPLE_REGISTERS` 允许 16/32 位寄存器写入。
- 控制命令通过 DataCenter 路由到 ModbusRTU 的控制点 `tag`；需要协议级同步确认时调用 DataCenter 的通用 `ExecuteCommand`，不需要上位机额外调用 ModbusRTU 私有的“写寄存器 gRPC”。

## 报文日志
- 串口直连与 MQTT UART 两条路径都输出收发报文日志。
- MQTT UART 会同时记录：
  - 请求/响应 Topic
  - JSON payload
  - Base64 解码后的 RTU 十六进制报文
- MQTT UART 收发和请求失败日志使用本次读写的 `conn_name`、远端 `serial_port` 和请求 `device_id`。超时或回包异常时，仍以请求中的连接和站号归属日志。
- 共用串口时，例如先启动 NB7 轮询、再启动 NB5 轮询，NB5 的请求、响应及超时记录都应显示 `conn_name=NB5, serial_port=RS485-1, device_id=5`。总线打开和关闭日志里的连接名取自创建总线时的配置。
- 生产环境需关注日志量与磁盘占用。
