# IEC104 模块

## 简介
IEC104 协议模块，提供 IEC 60870-5-104 的 TCP Server/Client 能力，并通过 DataCenter 完成“点值转发/路由”的闭环。

当前实现聚焦：**短浮点遥测（M_ME_NC_1/M_ME_TF_1）**、**单点遥信（M_SP_NA_1/M_SP_TB_1）**、**单点/双点遥控（C_SC_NA_1/C_DC_NA_1，直接执行或选择执行）** 与 **短浮点设点（C_SE_NC_1）**。

## 能力清单
- 传输角色 `role`：Server / Client（决定 TCP 监听/连接）
- 站点角色 `station_role`：Master / Slave（决定业务语义）
- 启动帧：`STARTDT_ACT` 由主站发送，与 `role` 解耦；从站不主动发送
- 连接名：`conn_name` 由上位机指定（模块内唯一，用于人类识别/配置归属）
- `conn_id` 分配：IEC104 在配置连接时通过 DataCenter `GetOrCreateConnection` 取/建，并回传给上位机
- 点表下发：上位机通过 IEC104 gRPC 下发 `tag <-> IOA` 映射（支持短浮点与单点遥信；BOOL 忽略 scale/offset/deadband）
- 链路层：支持 `k/w` 窗口与 `t0/t1/t2/t3` 超时（通过 `LinkConfig.apci` 配置）
- 与 DataCenter 联动：
  - STATION_ROLE_MASTER 收到点值后 `Publish(conn_id, tag, value)` 到 DataCenter
  - STATION_ROLE_SLAVE 订阅 DataCenter `Subscribe(conn_id)`，将点值转为 IEC104 点值自发上送
  - STATION_ROLE_SLAVE 支持总召 `C_IC_NA_1`：通过 DataCenter `GetLatest(conn_id)` 拼装快照应答
  - STATION_ROLE_MASTER 在 STARTDT 成功后自动发起总召 `C_IC_NA_1(QOI=20)`
- 点值合包：自发点值支持窗口合包与 IOA 顺序打包，连续 IOA 使用 SQ=1 压缩；总召快照按帧大小批量打包
- 对时：STATION_ROLE_MASTER 可通过 `time_sync_tag` 订阅触发或 gRPC `SendTimeSync` 主动触发；STATION_ROLE_SLAVE 收到有效对时命令后直接设置系统时间，并返回 IEC104 协议确认
- 时标：发送默认使用不带时标类型（`M_SP_NA_1`/`M_ME_NC_1`），可通过 `point_with_time` 切换为带时标；接收兼容带/不带时标类型
- 遥控/设点：主站通过 DataCenter 订阅命令触发发送 `C_SC_NA_1`、`C_DC_NA_1` 与 `C_SE_NC_1`；遥控点可分别配置直接执行或选择执行，从站收到命令后同步转交 DataCenter

## 接口与协议
- Protobuf：`protobuf/IEC104.proto`
- gRPC Service：`IEC104Proto::IEC104Service`

## 运行与地址
- 对外 gRPC：随机选择 `0.0.0.0:<port>`（17001–17999）
- 内部 gRPC：`unix socket`：`./socket/IEC104.sock`
- 运行时可通过管理器 `GetRunningModuleInfo` 查询实际地址

### 服务端监听恢复

模块自动恢复服务端链路时，如果操作系统返回 `EADDRNOTAVAIL`，链路保留原监听端点并进入等待重试。模块每 5 秒重试等待中的链路，绑定成功后启动监听并正常接入主站。等待期间链路状态为已停止，`last_error` 显示监听地址不可用及正在重试。

每条链路最多有一项待重试状态。手动停止、删除、改名、更新链路配置或停止模块时取消待重试状态。本次模块运行期间，启动配置重载保留已取消重试的状态。手动启动仍立即执行一次绑定并返回实际结果。端口占用和配置错误按原错误返回。

验收时先启动模块并恢复一条监听 IP 尚不可用的服务端链路，再配置该 IP，确认原进程约 5 秒内开始监听且主站可以完成 STARTDT。另在等待期间手动停止链路，再配置 IP，确认链路保持已停止。

## 配置与数据
### 关键概念
- `module_name`：固定为 `"IEC104"`（来自 `src/IEC104/include/IEC104LibInfo.h`），用于 DataCenter 的连接主键
- `conn_name`：上位机指定的“代称”，可为任意字符串；要求在 IEC104 模块内唯一
- `conn_id`：DataCenter 分配的连接 ID（稳定且可持久化），上位机后续用它在 DataCenter 配路由/订阅
- `role`：传输角色（Server/Client），只影响 TCP 监听/连接行为
- `station_role`：站点角色（Master/Slave），决定业务语义；未设置时默认 `ROLE_CLIENT -> MASTER`、`ROLE_SERVER -> SLAVE`；可与 `role` 任意组合
- `remote.ip`：`ROLE_SERVER` 下作为唯一允许接入的主站 client IP；留空或填写 `0.0.0.0`/`::` 表示允许任意来源，`remote.port` 不参与校验

### DataCenter 交互与路由配置
- DataCenter 路由配置优先以 `module_name + conn_name + tag` 作为稳定端点；`conn_id + tag` 仍用于 IEC104 运行期 Publish/Subscribe 和旧路由请求兼容。上位机负责下发连接/连接标签注册表/路由配置，IEC104 仅负责 Publish/Subscribe 与协议互操作。
- IEC104 在 `UpsertPointTable` 成功后，会把点表 tags（包含 `time_sync_tag`）同步到 DataCenter 连接标签注册表，用于路由校验、展示与自愈；这不是协议地址映射点表。
- STATION_ROLE_MASTER：收到 IEC104 点值后 `Publish(conn_id, tag, value)` 到 DataCenter；是否能转发给其他模块由 DataCenter 路由配置决定。
- STATION_ROLE_SLAVE：通过 `Subscribe(conn_id)` 接收 DataCenter 更新并转为 IEC104 自发上送；总召通过 `GetLatest(conn_id)` 拉取快照。
- 从站自发上送和总召优先使用 DataCenter 的 `quality_flags`。遥信支持 IV、NT、SB、BL，短浮点遥测另支持 OV。字段缺席时使用原四级品质映射。总召省略没有快照样本的普通点，固定值和模拟点按各自配置生成。
- DataCenter 订阅与最新值缓存为 best-effort，可能丢消息。配置落盘失败时的处理见下文各接口说明。

### 链路层参数（APCI）
- `k/w`：I 帧发送/接收窗口
- `t0`：等待 STARTDT 建链超时（秒）
- `t1`：I 帧确认等待超时（秒）
- `t2`：延迟确认超时（秒，触发 S 帧）
- `t3`：空闲保活超时（秒，触发 TESTFR）
- 参数由上位机在 `LinkConfig.apci` 下发，默认值：`k=12, w=8, t0=30, t1=15, t2=10, t3=20`

### 通信模式与确认异常处理

每条链路独立保存人工选择的 `LinkConfig.communication_mode`，只有标准（0）和兼容（1）。新建和旧配置缺省为标准，更新时省略该字段保留已有值。标准模式下首次遇到可容错的越界 S 帧时，下位机先切入兼容模式，再按同一策略处理本次异常。所有链路默认启用这一行为，无需上位机在线。满窗和 T1 到期本身不会触发自动切换。

| 操作 | 当前 TCP 会话 | 下一次 TCP 连接 |
| --- | --- | --- |
| 人工选择标准或兼容 | 保存成功后立即使用指定模式，即使保存值与原配置相同 | 使用人工选择 |
| 命中自动兼容 | 保持兼容直到本次 TCP 结束或人工更改，不设退出定时器 | 重新按人工配置初始化 |
| 同一 TCP 上 STOPDT 后 STARTDT | 保留实际模式，沿用传输停止时的状态清理 | 不改变配置 |

切换不停止链路、不重建 TCP、不重新订阅数据，不重置序号、窗口、计时器、当前连续越界记录或 SOE 确认关系。停止中的链路只保存配置，不启动链路功能。监听或等待重连时更新下一会话的初始模式。服务端新接入替代旧连接、客户端重连时均开启新会话，旧会话的关闭不能清除新会话的状态。

上位机在同一设备通道检查 `ListLinksResponse.supports_online_mode_switch`，用 `SetCommunicationMode` 提交连接名称、编号、期望的人工配置及目标模式，再回读 `GetLink`。身份或旧值不符、待删除、非法模式均拒绝。配置重载或连接改名期间拒绝并发切换。只更新配置库里目标链路的模式，其他暂未恢复的链路保留原记录。落盘失败不应用切换。写入超时先核对状态，不自动重发或停启。旧的 `supports_communication_mode` 仅表示支持静态配置。整份 `UpsertLink` 仍要求停止链路。

`GetLink`、`ListLinks`、`ListLinkChanges` 通过 `LinkInfo.mode_status` 返回实际模式和来源，无 TCP 时不返回 `active_mode`。最近一次自动进入兼容的原因、时间和各类容错次数按链路在模块运行期间累计，跨 TCP 重连和链路功能停启保留。人工配置为兼容时命中策略也计次，但不覆盖最近自动切换记录。模块重启后通过日志追溯，备份只保存人工配置。

#### 连续越界 S 帧

1. 数据传输已激活、存在待确认 I 帧且收到完整的 `68 04 01 00 xx xx` S 帧（接收序号保留位为 0）时，按 32768 回绕计算 N(R) 与真实确认基线的距离。距离大于当前未确认帧数才算越界。每帧都按当时的窗口重新判断。
2. 首次越界沿用原有自动切换规则。在人工或自动兼容模式下，连续收到相同或不同的越界确认号都逐帧忽略，不设次数上限。每帧沿用 `mode_status.counts` 中的「S 帧确认号越界」计数，日志记录本轮忽略数。继续等待期间不重复记录自动切换。
3. 忽略越界帧不推进确认基线、不释放窗口、不确认 SOE、不重置 T1，也不改变探测、追加遥测或排空状态。持续没有有效确认时，由下述 T1 流程处理。越界本身不授予额外发送额度，不顺延任何 T1 截止时间。
4. 合法 S 帧或 I 帧携带的 N(R) 实际推进时，仅释放本次确认覆盖的帧，记录「兼容模式累计确认恢复」及本轮忽略数，结束本轮。重复确认、心跳、重复 STARTDT 和新发数据均不结束本轮。STOPDT 和会话结束清除本轮记录。
5. 在本轮未恢复时人工切回标准，下一次越界按标准规则关闭会话，不能再次触发自动切换。人工重新选择兼容则按当前兼容模式处理。无待确认帧、格式异常、携带错误确认的 I 帧及异常发送序号不适用本策略。

验收覆盖同一错误确认号反复出现，以及确认基线为 8471 时收到 8469、8470 两个回退值。两次都不释放窗口，若随后合法 N(R)=8475 则只确认 4 帧。核对 S/I 确认、SOE 回执、人工切换、会话隔离与累计计数。持续越界时核实原 T1 仍到期，探测和追加窗口不能被越界帧提前终止或延期。

#### 兼容模式下的 T1 探测与一次额外遥测窗口

目标是让短暂的确认停滞有机会在原 TCP 会话恢复。沿用现有 APCI 参数和通信模式接口，无需更改配置库、上位机或主站。以当前 TCP 会话实际模式为准，包括人工兼容和已因越界 S 帧进入兼容的会话。标准模式 T1 到期仍关闭会话。

| 条件 | 下位机行为 |
| --- | --- |
| 正常传输 | 使用全部 K 个位置。满窗暂停新 I 帧，保持 S/U 帧处理，不提前探测、不预留位置、不改变点值去重设置。 |
| 兼容模式首次 T1 到期且仍有未确认帧 | 暂停新 I 帧，发送一次 TESTFR_ACT。已在等待测试确认时复用原请求和原 T3 截止时间。等待 T1 的一半，最多 30 秒。有效累计确认可随时结束等待。 |
| 等待结束仍无确认推进 | 只有同一轮传输中发出、覆盖最后一帧的测试请求收到完整 TESTFR_CON，且首批正好满 K 帧、全部为普通遥测，才允许额外发送一次 K 帧。其余情况结束会话。TESTFR_CON、重复确认和对方的 TESTFR_ACT 均不确认数据。 |
| 额外窗口开放 | 从原 N(S) 继续使用真实待发遥测，最多累计 2K 帧在途。首帧可立即发，后续每帧写完后至少间隔 T1/K，防止积压的遥测瞬间填满第二个窗口，给主站留出回包时间。额外窗口从等待结束起最多持续一个 T1。新发报文和心跳均不顺延期限。第二个窗口填满且最后一帧写完仍无有效确认，或最终期限已到，关闭会话。TCP 错误、测试确认超时仍按原规则处理。 |
| 合法 S 帧或 I 帧的 N(R) 实际推进 | 只释放被确认的帧，立即撤销额外额度。剩余未确认数仍大于等于 K 时只等确认，不能反复扩窗，降到 K 以下后按正常优先级发送。 |

普通遥测限从站逐点自发上送的短浮点值（类型 13/36、传送原因 3）。激活和模拟快照、总召数据及结束帧、遥信、SOE、对时、遥控和遥调均不能获得额外额度。保持原队列顺序，控制队列或普通队首受阻时不越过它们发送。保留两批逐帧确认映射，不假定送达或重放控制。序号按 32768 回绕，若 2K 超过 32767，禁用额外窗口以避免累计确认歧义。

切回标准模式立即禁止继续扩窗，切回兼容不能恢复旧探测资格。STOPDT、会话停止和会话替换时清理本轮状态，旧的 T1 定时器不得影响新一轮传输。原有 T3 计时独立保留，尚未写完的测试请求或 STOPDT 前的测试请求不能作为新一轮扩窗的依据。沿用 `mode_status.counts` 分别统计 T1 探测和额外窗口开放，记录触发、测试应答、确认恢复及失败的原因和未确认数。

排查时按同一连接和会话查看日志。`T1 超时探测` 表示已进入等待，`T1 满窗追加遥测` 表示已开放额度，即使当时没有待发遥测也会计一次。只有 `T1 累计确认恢复` 说明主站的确认号确实推进。结合本次确认数、剩余数和是否仍待排空判断恢复进度。若出现 `T1 恢复失败` 或 T3 测试确认超时，按日志中的原因定位关闭条件。

验收覆盖标准模式、未满窗和满窗、无测试应答、复用 T3、旧应答与重复确认、额外窗口业务限制、部分及完整累计确认、回绕、二次满窗和固定截止时间。例如 K=32，首批 29921～29952，第二批最多 29953～29984。若仅追加一帧后收到 N(R)=29925，释放 4 帧，剩余 29 帧，按普通窗口最多再发送 3 帧。有效确认推进与单纯接到心跳分别记录。

### 点表字段
- `scale/offset`：工程量换算 `value = raw * scale + offset`（`scale=0` 视为 1），仅对短浮点生效。
- `deadband`：工程量单位；数值、品质和时标均未变化到上报条件，且 `|value - last_reported| < deadband` 时不上报；品质或时标变化会绕过死区，<=0 表示不过滤，仅对短浮点生效。
- `deadband` 同时作用于 STATION_ROLE_MASTER 发布与 STATION_ROLE_SLAVE 自发上送，总召快照不受 deadband 影响。
- STATION_ROLE_MASTER 收到短浮点后按 `scale/offset` 转为工程量再发布；STATION_ROLE_SLAVE 上送短浮点时按 `scale/offset` 反向换算；单点遥信忽略这些字段。
- 遥控/设点复用同一张点表：`POINT_TYPE_SINGLE` 作为遥控布尔业务值，`POINT_TYPE_FLOAT` 作为短浮点设点；遥控通过 `remote_control_type` 区分 `C_SC_NA_1` 单点与 `C_DC_NA_1` 双点，通过 `command_execution_mode` 区分直接执行与选择执行。设点按 `scale/offset` 做工程量换算。
- 旧点表未填写遥控字段时兼容为 `REMOTE_CONTROL_TYPE_SINGLE` 与 `COMMAND_EXECUTION_MODE_SELECT_EXECUTE`；两个字段仅对 `POINT_BUSINESS_TYPE_REMOTE_CONTROL` 生效。

- `soe_enabled` 控制从站单点遥信产生 SOE。旧点表缺省时兼容开启。上位机新建遥信默认关闭，可逐点或对选中遥信批量设置。总召包含关闭了 SOE 的遥信。

上位机下发点表时可参考以下单点字段。省略换算和死区参数时使用 scale=1、offset=0、deadband=0。
```jsonc
{
  "tag": "1-A相电压",
  "ioa": 16385,
  "type": "POINT_TYPE_FLOAT",
  "scale": 1.0,
  "offset": 0.0,
  "deadband": 0.0
}
```

### 点值上送参数
- `point_batch_window_ms`：自发点值合包窗口（毫秒）；0 表示使用默认值（20ms）。
- `point_max_asdu_bytes`：ASDU 单帧最大字节数（<=249）；0 表示默认值（249）。
- `point_use_standard_limit`：true 时强制使用标准上限 249 字节，忽略 `point_max_asdu_bytes`。
- `point_dedupe`：自发点值合包去重（按 IOA 保留最新值），默认开启。
- `point_with_time`：点值上送是否带时标；false 默认不带（`M_SP_NA_1`/`M_ME_NC_1`），true 使用带时标（`M_SP_TB_1`/`M_ME_TF_1`）。
- `point_with_time` 影响实时遥测、激活快照与总召应答。遥信变位的普通报文和模拟快照固定不带时标，SOE 固定带时标。
- `soe_replay_enabled` 控制从站重连补传，默认关闭。仅补传本次开启期间产生且仍未确认的 SOE。
- 合包策略：按 IOA 顺序组织报文；连续 IOA 使用 SQ=1 压缩，不连续则 SQ=0 带 IOA。
- 总召和自发点值合包同时遵守 ASDU 字节上限和 VSQ 的 127 点上限，任一上限达到后分帧。使用 249 字节上限时，连续无时标单点遥信的 127、128、168 点分别按 127、127 + 1、127 + 41 点发送；后续帧从下一 IOA 开始，并按实际点数填写 VSQ。浮点遥测仍按 ASDU 字节上限拆帧。

### 遥控/设点（命令触发）
- 触发方式：上位机或其他模块通过 DataCenter 路由将命令写入 IEC104 的稳定端点；IEC104 主站按当前 `conn_id + tag` 订阅后发送命令。
- 单点遥控：`remote_control_type=REMOTE_CONTROL_TYPE_SINGLE`，DataCenter value 使用 `bool`（或 int/double 非 0 视为 true），IEC104 发送 `C_SC_NA_1`。
- 双点遥控：`remote_control_type=REMOTE_CONTROL_TYPE_DOUBLE`，DataCenter value 推荐使用 `int64`（`1=分`、`2=合`）；兼容 BOOL 时 `false/true` 分别映射为 `1/2`。IEC104 发送 `C_DC_NA_1`，DCO `0/3` 视为非法状态并拒绝。
- 执行方式：主站配置为 `COMMAND_EXECUTION_MODE_DIRECT` 时默认发送 `S/E=0`，但从站同时允许完整的 `S/E=1 -> S/E=0` 流程；配置为 `COMMAND_EXECUTION_MODE_SELECT_EXECUTE` 时必须先收到匹配的 `S/E=1` 预置，裸 `S/E=0` 直接返回否定确认且不调用业务。两种模式的选择缓存均校验类型、IOA 与命令值，超时为 10 秒。
- 短浮点设点：`POINT_TYPE_FLOAT`，DataCenter value 使用 `double`（或 int 转换为 double）；IEC104 发送 `C_SE_NC_1`（执行）。
- 设点工程量：DataCenter 侧提供工程量；IEC104 发送前按 `scale/offset` 反向换算为原始值；从站收到命令后按 `scale/offset` 正向换算再发布到 DataCenter。
- 从站收到遥控/设点后，通过 DataCenter 同步等待目标模块执行结果，默认等待 `8000ms`，用于覆盖 ModbusRTU MQTT UART 默认 `3000ms` 请求、同总线在途轮询及内部转发开销；目标模块超时或拒绝时返回 IEC104 负确认。
- 命令确认：IEC104 仅在 IEC104 协议内发送 ACT_CON/ACT_TERM，不向 DataCenter 发布确认结果点。

### 对时触发
- `time_sync_tag`：STATION_ROLE_MASTER 订阅该 tag 的 DataCenter 更新并发送对时命令 `C_CS_NA_1`；为空时默认 `__time_sync__`。
- STATION_ROLE_SLAVE 收到有效 `C_CS_NA_1` 后直接设置本机系统时间；设置成功返回 `ACT_CON` 与 `ACT_TERM`，设置失败返回否定 `ACT_CON`。设备容器需具备 `CAP_SYS_TIME`（当前发布脚本使用 `--privileged`）。
- 发布包镜像将容器日历时区固定为 `Asia/Shanghai`（北京时间，UTC+8）；容器默认与宿主机共享时间命名空间，因此设时成功会直接改变宿主机系统时间。若现场额外启用了独立 time namespace，则不会自动同步到宿主机。
- 触发来源：DataCenter 推送更新时优先使用 `update.ts_ms` 作为对时毫秒时间戳；若 <=0 且 value 为 int/double，则取该数值；仍无效时使用本地当前时间。
- gRPC 主动对时：上位机调用 `SendTimeSync(conn_name, ts_ms)`，`ts_ms<=0` 时使用本地当前时间。
- 从站收到对时后不向 DataCenter 发布对时事件；`time_sync_tag` 仅用于主站侧的对时发送触发。

### 配置示例
IEC104 链路配置示例（上位机下发的 LinkConfig 内容）：
```jsonc
{
  "conn_name": "line-1",
  "role": "ROLE_CLIENT",
  "station_role": "STATION_ROLE_MASTER",
  "local": { "ip": "0.0.0.0", "port": 0 },
  "remote": { "ip": "192.168.1.10", "port": 2404 },
  "ca": 1,
  "oa": 0,
  "apci": { "k": 12, "w": 8, "t0": 30, "t1": 15, "t2": 10, "t3": 20 },
  "point_batch_window_ms": 20,
  "point_max_asdu_bytes": 240,
  "point_use_standard_limit": false,
  "point_dedupe": true,
  "point_with_time": false,
  "time_sync_tag": "__time_sync__"
}
```

DataCenter 路由配置示例（触发主站向下级设备对时）：
```jsonc
{
  "routes": [
    {
      "src": { "conn_id": 2001, "tag": "clock_sync" },
      "dst": { "conn_id": 1001, "tag": "__time_sync__" }
    }
  ],
  "replace": false
}
```

### 集成说明
跨模块的上位机页面结构、配置顺序与操作流程，统一见 `doc/上位机设计指导.md`。IEC104 模块内的字段语义、点表约束、删除语义与对时语义仍以本文档和 `protobuf/IEC104.proto` 为准。

### 本地配置持久化
IEC104 会将本地链路配置与点表配置落盘到工作目录下的 `./conf/config.db`，用于进程重启后的自动恢复。

文件与策略：
- SQLite 配置项：`IEC104/links`、`IEC104/point_tables`
- 模块不再读取旧 `.pb/.tmp/.bak` 配置文件。SQLite 中没有对应配置项时返回空配置，等待上位机下发。
- 正常保存：只写 `./conf/config.db`，不再新建或覆盖旧 `.pb` 文件。

保存时机与语义：
- 每次 `UpsertLink` 和人工 `SetCommunicationMode` 变更配置成功后自动落盘链路配置。自动进入兼容模式不写配置。
- 每次 `UpsertPointTable` 成功且已同步 DataCenter 连接标签注册表后自动落盘点表配置。
- 每次 `DeleteLink` 成功后会同步删除本地链路/点表配置并落盘。
- 若 `DeleteLink` 因 DataCenter 删除失败而进入 `PENDING_DELETE`，会将待删除状态一并落盘，便于上位机重启后继续重试删除。
- 落盘失败会返回错误。人工切换通信模式失败时保留原有配置和运行模式，其他操作按各自接口的回滚约定处理。
- `UpsertLink`、`UpsertPointTable` 成功后仅表示配置已生效并完成必要落盘或 tags 同步，不会自动启动模块内的链路连接功能；如需进入运行态，需由上位机显式调用 `StartLink`。

配置导入与监听校验边界：
- `UpsertLink`、配置导入和持久化恢复只校验链路配置格式、必填字段、端口范围以及点表内容，不要求 `ROLE_SERVER.local.ip` 当前属于本机，也不要求端口当前未被其他进程占用。
- 多条停止状态的服务端链路可以暂时使用相同的监听端点，便于跨设备导入配置后保留点表并逐条修改现场地址；导入和恢复不得因该冲突丢弃链路或点表。
- 当前机器 IP 是否存在、端口是否被占用以及多个服务端链路是否能够同时监听，统一在显式 `StartLink` 或自动启动时检查。检查失败只影响该链路，链路保持停止并记录 `last_error`。
- `0.0.0.0` 仍表示监听所有本机 IPv4 地址，不作为导入时对固定本地 IP 的自动替换。

启动恢复：
- 模块启动时先恢复链路配置，再恢复点表配置。
- 恢复每条链路时会重新向 DataCenter 调用 `GetOrCreateConnection(conn_name)` 对齐当前 `conn_id`；若发现 `conn_id` 变化，会记录 warning，并按需回写本地链路持久化配置。
- 恢复点表后会调用 `UpsertConnTags(conn_id, tags, true)` 重新同步 tags；单条链路恢复失败只记录日志，不影响其他链路继续恢复。
- IEC104 当前采用的“可运行最小条件”为：链路对象处于可启动状态、链路不在 `PENDING_DELETE`，并且该链路对应的点表对象已经成功恢复或下发并通过现有点表校验。
- 模块启动完成后，若恢复出的链路满足上述最小条件，会自动启动模块内的链路连接功能；`PENDING_DELETE` 链路不会自动启动。
- 若恢复阶段发现点表非法、链路与点表不匹配、DataCenter 连接恢复失败或自动启动失败，IEC104 仅记录中文日志并保持模块服务在线，等待上位机后续重新下发修正配置。
- `transport`、订阅线程、`last_error`、运行中的会话帧序号不会持久化；SOE 历史与确认进度独立持久化。`StartLink` 是显式启动模块内链路连接功能的唯一入口，对于已运行链路按幂等成功处理。

### 链路回收

- 配置恢复后即使还没有主站接入，管理器也允许立即退出，无需调用方逐条调用 `StopLink`。退出和配置重载时，在管理器锁内移出旧链路表，在锁外回收旧链路，允许在途回调安全查表。
- 停止点值、对时和命令订阅，等待线程退出后再释放传输对象和 DataCenter 客户端。已收到停止请求的线程跳过新订阅。停止 TCP 时只跨线程唤醒并停止 IO 循环，待 IO 线程退出后释放监听器和重连定时器。
- 验收时覆盖双链路恢复后立即退出、订阅正在读取时直接销毁管理器、监听启动后立即停止并复用端口。订阅结束时客户端仍须有效，销毁完成后不得残留订阅。本流程不改变在线切换通信模式的行为或持久化内容。

## 日志
- 日志前缀包含模块名 `[IEC104]`，便于与其他模块混合排查。
- 模块内部线程统一使用 `ModuleManager::StartModuleThread(模块LibInfo.LIB_NAME, ...)` 创建，自动绑定日志模块名上下文。
- 报文日志为 INFO 级别，逐帧输出完整 APDU（包含 `conn_name/角色/长度/数据`）。
- 报文日志输出量大，生产环境需关注日志大小与磁盘占用。

## 测试
相关单元测试位于 `test/`：

- `iec104PointTable_test`：覆盖点表更新、双向查询、冲突校验与序列化输出稳定性。
- `iec104LinkManager_test`：覆盖 LinkManager 与 DataCenter 的交互语义（使用 gMock stub），以及配置校验、点表下发合并、删除语义等边界。
- `iec104Persistence_test`：覆盖 IEC104 链路配置/点表的本地落盘与重启恢复语义。
- `iec104SoeStore_test`：覆盖每连接 8000 条 SOE 容量、覆盖、确认状态、重启恢复、改名与删除语义。
- `iec104TcpSession_test`：覆盖链路层 STARTDT 握手、自动总召、t2 延迟确认，以及 SOE 回放与 I/S 帧累计确认行为。

运行方式：
```bash
ctest --test-dir build -R iec104PointTable_test --output-on-failure
ctest --test-dir build -R iec104LinkManager_test --output-on-failure
ctest --test-dir build -R iec104Persistence_test --output-on-failure
ctest --test-dir build -R iec104SoeStore_test --output-on-failure
ctest --test-dir build -R iec104TcpSession_test --output-on-failure
```

## SOE 本地缓存与补传

- “每个通道”按每条 IEC104 连接（`conn_name`）计算，每条连接独立保留最近 8000 条单点遥信事件。
- 从站单点遥信在真实采集和模拟发送之间共用分合基线。首次取值不产生变位事件。后续每次分合变位都发送普通遥信（类型 1），开启该点 SOE 时再发送带时标遥信（类型 30），两者均为自发上送（COT=3），不受连接时标开关影响。
- 手动和周期模拟保留完整普通快照，变位时复用快照中的类型 1。重复发送同值、仅品质或时标变化均不产生新 SOE。
- 遥信事件先写入 SQLite，再通过带 CP56Time2a 时标的 `M_SP_TB_1` 自发上送；SOE 不进入普通点值合包和 IOA 去重队列。
- I 帧和 S 帧携带的 `N(R)` 作为累计确认依据。已确认事件保留在历史中。关闭补传时产生的历史不参与后续补传。新会话激活后，当前补传批次内的未确认事件按本地事件序号升序补传。
- 缓存满后覆盖本连接最旧记录；覆盖未确认事件时输出告警。事件内容、连接内序号和确认状态在设备重启后保留。
- IEC104 无法在连接中断时判断最后的未确认 I 帧是否已被主站业务处理，因此未确认事件可能重复到达，交付语义为至少一次。

详细设计与边界见 [SOE缓存与断线补传设计](./SOE缓存与断线补传设计.md)。

## 未实现/后续计划
- 协议类型：目前支持单点遥信 `M_SP_NA_1/M_SP_TB_1`、短浮点遥测 `M_ME_NC_1/M_ME_TF_1`、总召 `C_IC_NA_1`、单点/双点遥控 `C_SC_NA_1/C_DC_NA_1` 与短浮点设点 `C_SE_NC_1`；双点遥信、归一化设点等未实现
- 链路层完善：已支持 `k/w` 与 `t0–t3`；未实现 I 帧重传策略与更细粒度链路统计
- 报文打包：当前仅覆盖短浮点与单点遥信类型，其他类型未实现
- 多主站/多会话：Server 模式当前同一 `conn_name` 只保留一个活动连接；多主站并发、会话级隔离策略未实现
- 点表扩展：当前仅支持短浮点与单点遥信；后续可扩展更多类型与双向映射校验
- 配置持久化增强：当前已持久化连接配置、点表配置、`PENDING_DELETE` 控制面状态以及 SOE 历史/确认进度；运行态统计与会话帧状态未持久化
- 观测性：已补充逐帧日志，但仍缺少链路状态统计（收发计数、最近一次总召、重连次数等）与可配置采样/汇总
- 安全：gRPC 与 IEC104 TCP 目前均为明文/无鉴权；IEC104 服务端可通过 `remote.ip` 限制允许接入的主站 client IP，留空表示不启用来源 IP 限制；TLS、鉴权等未实现
- 测试：当前以单元测试覆盖点表与 LinkManager 语义；缺少端到端“主站↔从站”协议互操作测试

## grpc接口
### 删除语义（最佳实践）
删除一条连接时，调用 `DeleteLink(conn_name)`：
- IEC104 会先停止该连接，再调用 DataCenter `DeleteConnection(module_name="IEC104", conn_name)` 清理 `conn_id` 相关配置/缓存
- 若 DataCenter 删除失败（例如 `UNAVAILABLE/INTERNAL`），IEC104 会保留本地配置并标记为 `PENDING_DELETE`
- DataCenter 返回 `NOT_FOUND` 时视为“已删除”，`DeleteLink` 幂等返回 OK

### 对时
主动对时时，调用 `SendTimeSync(conn_name, ts_ms)`：
- 仅 STATION_ROLE_MASTER 允许主动对时；非主站会返回 `FAILED_PRECONDITION`
- `ts_ms<=0` 时使用当前本地时间
- IEC104 会发送 `C_CS_NA_1` 并记录日志；主站发送对时时不会修改本机系统时间
- 从站收到有效对时后会直接设置系统时间；设置失败返回负确认。

### SOE 历史查询

上位机可调用只读 `QuerySoe` 查询指定连接已落盘的 SOE。请求必须提供 `conn_name`，可选按北京时间对应的 Unix 毫秒时标、IOA 和确认状态筛选；`page_size` 取 1～8000，0 使用默认值。首次查询返回最新一页，设置 `before_event_sequence` 后返回序号更小的更早记录，结果按序号从新到旧排列。`total_count` 和 `unacknowledged_count` 统计整个筛选条件，不受当前页游标影响；查询不会改变确认状态或触发补传。

### 请求示例
IEC104 `UpsertLink`（ROLE_CLIENT + STATION_ROLE_MASTER）：
```jsonc
{
  "config": {
    "conn_name": "line-1",
    "role": "ROLE_CLIENT",
    "station_role": "STATION_ROLE_MASTER",
    "remote": { "ip": "192.168.1.10", "port": 2404 },
    "apci": { "k": 12, "w": 8, "t0": 30, "t1": 15, "t2": 10, "t3": 20 },
    "ca": 1,
    "oa": 0,
    "time_sync_tag": "__time_sync__"
  },
  "create_only": true
}
```

IEC104 `UpsertPointTable`（点表下发）：
```jsonc
{
  "conn_name": "line-1",
  "replace": true,
  "points": [
    { "tag": "A相电压", "ioa": 16385, "type": "POINT_TYPE_FLOAT", "business_type": "POINT_BUSINESS_TYPE_TELEMETRY", "scale": 1.0, "offset": 0.0, "deadband": 0.0 },
    { "tag": "断路器合位", "ioa": 100, "type": "POINT_TYPE_SINGLE", "business_type": "POINT_BUSINESS_TYPE_TELEINDICATION" }
  ]
}
```

`business_type` 用于区分遥信、遥测、遥调、遥控和参数，独立于 `type` 的 `FLOAT`/`SINGLE` 协议数据类型。默认 IOA 地址规划（十六进制，首尾均包含）为：遥信 `0x0001–0x4000`、遥测 `0x4001–0x5000`、遥控 `0x6001–0x6100`、遥调 `0x6201–0x6400`、参数 `0xA000–0xBFFF`；其他地址未分类。未填写 `business_type` 时兼容旧点表，IEC104 会根据上述 IOA 区间推导；显式业务类型优先，不受 IOA 区间限制。建议新配置显式填写。模拟数据仅生成 `TELEINDICATION` 与 `TELEMETRY`，不会生成或发送遥调、遥控、参数和未分类点。

IEC104 `SendTimeSync`（主动对时）：
```jsonc
{
  "conn_name": "line-1",
  "ts_ms": 1710000000000
}
```

DataCenter `Publish`（触发主站发送对时，需先配置路由）：
```jsonc
{
  "conn_id": 2001,
  "tag": "clock_sync",
  "value": { "int_value": 1710000000000 },
  "ts_ms": 1710000000000,
  "quality": "QUALITY_GOOD"
}
```

## 构建产物
- 共享库：`package/module/libIEC104.so.<version>`（版本见 `src/IEC104/include/IEC104LibInfo.h`）
