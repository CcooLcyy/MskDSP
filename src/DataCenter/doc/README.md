# DataCenter 模块

## 定位与边界
DataCenter 是进程内的“数据总线/转发枢纽”，用于在不同协议连接之间转发数据（例如 ModbusRTU 抄表 → IEC104 上报），以实现跨协议的数据互通。

## 能力清单
- 连接级隔离：通过 `connId` 区分不同连接/通信链路
- connId 分配器：按 `(module_name, conn_name)` 分配/查询 `connId`（全局唯一、可持久化）
- 点位对齐：通过 `tag`（逻辑点名，可中文）对齐跨协议的同一业务量
- 有向路由：按点位维度配置 `src -> dst` 的转发规则，支持一对一、一对多与多对一
- 同步命令执行：按唯一路由把协议控制命令转交目标模块，用于 IEC104 等协议形成正/负确认
- 最新值缓存：支持 `GetLatest` / `Subscribe(snapshot=true)` 获取目的连接内的最新值（best-effort）
- 源端实时监视：支持 `GetSourceLatest` 获取协议模块已发布的源端最新值，不依赖业务路由
- 组合品质位：通过可选 `quality_flags` 保留 IV、NT、SB、BL、OV 及扩展位，兼容现有四级 `quality`
- 完整状态持久化：将连接注册表、连接标签注册表、路由配置合并落盘到 `./conf/config.db`，重启后按同一份快照恢复

## 暂未实现功能
- 历史数据存储/查询
- 聚合/判据/计算点（例如“多个遥信判断一个遥信状态”建议由独立规则/计算模块实现，订阅原始点后发布派生点）
- 聚合/仲裁规则（多对一不做求和、平均、主备优选或质量择优；同步命令按目标连接顺序串行执行）

## 关键概念
- `connId`：连接的运行时全局唯一 ID（建议使用无符号整型），建议通过 DataCenter 的 connId 分配器按 `(module_name, conn_name)` 分配/查询；运行发布、订阅、最新值查询继续使用当前 `connId`。
- `tag`：逻辑点名（UTF-8，可使用中文），用于跨协议对齐同一业务量；协议地址（IOA/寄存器等）应由各协议模块自身点表维护。
- `Endpoint`：路由配置端点优先使用 `(module_name, conn_name, tag)` 作为稳定身份；`conn_id` 仅作为当前运行时展示、过滤或兼容调用字段。
- `ConnTags`：连接标签注册表以 `(module_name, conn_name)` 作为稳定身份保存，`conn_id` 仅作为当前运行态查询/展示字段。
- `Route`：有向路由绑定，表示数据从 `src Endpoint` 转发到一个或多个 `dst Endpoint`。

## 数据方向与路由

### AGC 成员有功设点与实测

`Publish` 和 `BatchPublish` 可随点值携带 `agc_dispatch` 或 `agc_feedback`。AGC 只需给出本次成员设点的唯一标识、组内实测标签和是否绝对值。DataCenter 对照当前路由，要求设点只有一个目的，量测只有一个来源，两者指向同一 ModbusRTU 连接的不同标签。无法配对时按普通点值转发。

向 IEC104 上送成员命令时，使用 [AGC 单机命令回显](../../AGVC/AGC/doc/单机命令回显.md) 作为单独来源。验收时应核对新增回显路由前后的原配对版本保持一致，原写入仍携带控制标识，设备反馈仍能按原标识返回，回显只向独立的遥测目标转发普通点值。

写后回读只有在原采样时间有效、品质为 GOOD，且来源、目标、路由版本和设点标识仍匹配时才把反馈标识传给该组。其他目的端照常接收量测值。投递前再次检查配对，路由失效后清除相应设点快照，量测快照不携带反馈标识。上位机继续管理原有双向路由，无需为此新增协议点或填写标识。

ModbusRTU 的整数寄存器绝对设点写成功后，可在关联实测的 `agc_feedback.write_grid` 中附带写点步长 `step_decimal`、实际写入的设点工程值 `setpoint_decimal` 及向上、向下可调步数 `increase_steps` 和 `decrease_steps`。DataCenter 仅向匹配的 AGC 组原样转发这四项参数，其他目的端和量测快照均不携带。量测值始终取自实际读点。

### 通用路由

- 路由按点位维度配置，且为有向：`src -> dst`；双向传输需要配置两条路由。
- 支持关系：
  - 一对一：`(1, srcTag) -> (2, dstTag)`（允许 `srcTag != dstTag`，转发时会按目的端点重写为 `dstTag`）
  - 一对多：`(1, srcTag) -> (2, dstTag1)` + `(1, srcTag) -> (3, dstTag2)` + ...
  - 多对一：`(1, srcTag1) -> (2, dstTag)` + `(3, srcTag2) -> (2, dstTag)` + ...；普通点值每条更新均逐条转发，按 DataCenter 服务端处理顺序进入目标订阅队列，目标最新值为最后处理的一条更新。同步命令则按目标连接的服务端受理顺序串行调用，避免多个源命令并发进入同一目标连接。

## 接口与协议
- Protobuf：`protobuf/DataCenter.proto`
- gRPC Service：`DataCenterProto::DataCenterService`

### 品质位与兼容摘要

完整契约和验收标准见 [品质位扩展设计](品质位扩展设计.md)。发布请求、路由更新、源端最新值及同步命令均增加可选 `quality_flags`：

| 标志 | 掩码 | 含义 |
| --- | --- | --- |
| `QUALITY_FLAG_INVALID` | `0x80` | 无效 |
| `QUALITY_FLAG_NOT_TOPICAL` | `0x40` | 非当前值 |
| `QUALITY_FLAG_SUBSTITUTED` | `0x20` | 被取代 |
| `QUALITY_FLAG_BLOCKED` | `0x10` | 被封锁 |
| `QUALITY_FLAG_OVERFLOW` | `0x01` | 溢出 |

多个标志通过按位或组合。字段未提供时完全沿用旧 `quality`；显式提供零时保留其存在性，表示所有明细位清零。字段存在时，DataCenter 为旧消费者生成四级摘要：含 `INVALID` 为 `BAD`，其余非零为 `UNCERTAIN`，零为 `GOOD`。生产者可省略旧 `quality`；若填写了明确且矛盾的摘要，则返回 `INVALID_ARGUMENT`，不写入缓存、不发送更新或调用命令执行器。批量发布仍保持整批校验后写入。

例如 `quality_flags=0x60` 表示同时“非当前值、被取代”，省略 `quality` 后，查询/订阅中会得到 `quality=UNCERTAIN` 和完整的 `quality_flags=0x60`。后续发布不带 `quality_flags` 时会完整替换旧品质，返回字段重新变为缺席，避免继承过期标志。

上位机对接应使用可空整数保留“未提供”与“零”的区别，并按位展示标志；旧四级品质可以继续展示。未知位不截断，必须由消费方按支持的协议映射，不能把任意 uint32 直接写入 IEC104 品质字节。本次仅增加 DataCenter 承载能力，不改变协议采集、计算、104 发送或上位机页面，也不自动设置通信断线或数据过期品质。

## gRPC 接口说明（当前实现）
DataCenter 对外提供一组面向“连接/连接标签注册表/路由/转发”的 gRPC 接口，用于支撑跨协议数据转发闭环。

### 术语
- `Endpoint`：路由配置端点优先使用 `(module_name, conn_name, tag)`；请求只传 `(conn_id, tag)` 时会按当前连接注册表转换为稳定端点。
- `Route`：有向绑定 `src Endpoint -> dst Endpoint`；允许 `srcTag != dstTag`，转发时会按目的端点重写为 `dstTag`。
- `PointUpdate`：路由后的更新，包含 `src/dst` 端点信息与 `value/ts_ms/quality` 以及可选 `quality_flags`。

### 连接/连接标签注册表（用于展示与校验，可选）
#### 上位机目录和运行监视分页

控制编排使用 `MODULES` 查询已注册连接所属的模块名。每个模块只返回编号最小的可见连接，按该编号排列，仅按模块名搜索。再用模块名和 `conn_names` 精确核对当前草稿涉及的连接名称，避免下载全部连接及点名。

点名查询的 `endpoint_tags` 用于导入时查重，双方去掉首尾空白后精确比较。返回值保留设备原始标签，不能用去掉空白后的文本作为路由主键。

上位机浏览大站时使用只读单响应 `QueryPage`。请求指定一种列表、从零起算的偏移和最多 512 行的长度。长度为 0 只取数量，偏移超出末尾返回空页。先过滤再截取，`total` 是命中数，`available` 是不含搜索和临时筛选条件的总数。按需隐藏控制编排内部连接及关联路由，隐藏项不计入两种数量。搜索匹配 UTF-8 子串，ASCII 字母不区分大小写。

| 列表 | 排序及查询约定 |
| --- | --- |
| 连接 | 按运行编号升序，可按模块、编号集合限定，搜索模块名、连接名或编号。返回当前注册标签数量。 |
| 标签 | 按连接编号升序，同一连接的标签按自然顺序。单连接搜索标签，跨连接选择器可同时搜索所属连接，返回稳定连接主键与运行编号。无标签时为空页。 |
| 路由 | 与 `ListRoutes` 顺序及四个精确条件一致，支持搜索两端名称、编号及标签。可传连接编号集合，只列出源或目的在集合内的路由，供编辑器核对全部关联和反向冲突。系统总览请求全部路由数量时包含内部路由。 |
| 运行监视 | 对目的端最新值按目的编号、目的标签排序，保留多源共用目的点时的最后来源。连接筛选命中源或目的任一端即可。返回当前窗口的值、时间、品质和两端连接身份。 |

同一连接的点名按数字段自然排序，相同数值先列前导零更少的标签，其余字符按 UTF-8 字节顺序。单页在核心锁内读取，复用排序索引，仅复制窗口命中的行。路由和运行监视各缓存最近一组筛选条件匹配的行号，偏移和长度变化不重新扫描全部记录。复用时仍从当前行读取最新值，来源切换、增删目的点或拓扑变更后重新匹配。连接、标签、路由或监视行身份变化会使相应版本失效。相同点单纯更新值和时间不改变监视版本。上位机不能跨设备、查询或版本拼接页面，连续滚动不足半屏复用缓冲，跳转时丢弃旧响应。监视自动刷新只更新当前及上下各一屏。旧设备明确返回 `UNIMPLEMENTED` 时才使用原只读接口，按设备会话记录兼容状态。其他错误显示读取失败，保留可辨识的旧快照并禁止依赖它编辑。

路由查询可传入 `endpoint_tags` 精确过滤输入和输出标签。若同时传入连接集合，连接和标签必须在同一端命中。计算页据此一次批量读取窗口内全部计算项的关联。路由预览与冲突核对、全选和全部删除必须单独取得完整且一致的目标集合。普通浏览不得触发这些操作。写入沿用增量添加或指定路由删除，不能把窗口作为完整配置覆盖持久化数据。页间版本变化、响应残缺或目标切换时中止操作。验收应包含跨页搜索、越界和超限、同名标签、内部路由、按来源监视、多源覆盖、旧设备降级、迟到响应及批量操作失败。

`ListConnections`、`GetConnTags`、`ListRoutes` 复用界面只读响应的 gzip 协商。客户端支持 gzip 并带上元数据 `x-msk-accept-gzip: 1` 时，服务端对 4096 字节至 4 MiB 的响应请求压缩。未协商时沿用原传输方式。摘要使用压缩前的查询结果，解压后的消息应与普通查询一致。

- `GetOrCreateConnection(GetOrCreateConnectionRequest) -> ConnectionInfo`
  - connId 分配器：按 `(module_name, conn_name)` 分配/查询 `conn_id`（若已存在则返回既有 `conn_id`；否则分配新 ID 并落盘持久化）。
- `RenameConnection(RenameConnectionRequest) -> ConnectionInfo`
  - 重命名连接主键：将 `old_key` 改为 `new_key`，并保持 `conn_id` 不变；若 `new_key` 已存在则返回 `ALREADY_EXISTS`。
- `DeleteConnection(DeleteConnectionRequest) -> Empty`
  - 删除连接（按 `(module_name, conn_name)`）；会同步删除该 `conn_id` 关联的连接标签注册表/路由/源端与目的端最新值缓存，并关闭该 `conn_id` 的订阅者连接（best-effort），随后落盘持久化。
- `UpsertConnection(UpsertConnectionRequest) -> Empty`
  - 兼容接口：更新已分配 `conn_id` 的连接信息（不负责分配 `conn_id`；若 `conn_id` 未在注册表中会返回 `NOT_FOUND`）。
- `ListConnections(Empty) -> ListConnectionsResponse`
  - 列出已注册连接信息（用于 UI/配置工具展示）。
  - 每个连接的可选字段 `tag_count` 返回当前注册表内去重后的标签数。未注册标签或注册表为空时显式返回 0。上位机可直接展示数量，选中连接时再调 `GetConnTags`。旧下位机缺少该字段时，仍可通过 `GetConnTags` 获取数量。
  - 计数只用于本次查询，连接更新和配置恢复忽略传入的计数，连接配置落盘时不包含该字段。
- `UpsertConnTags(UpsertConnTagsRequest) -> Empty`
  - 注册/更新某连接的连接标签注册表（`replace=true` 全量覆盖；否则增量追加）。
  - 说明：请求仍使用当前 `conn_id`，DataCenter 会先通过连接注册表解析成 `(module_name, conn_name)`，再按稳定连接主键保存 tags。
  - 说明：`replace=true` 覆盖后，会同步删除引用已移除 tag 的路由，保证连接、tag、路由始终对齐。
  - 首次注册（包括空表）、标签集合变化或路由被裁剪时保存完整状态。标签顺序和重复项不影响集合。存储失败返回 `INTERNAL`，内存中的注册表不会回滚，后续重复注册也要重试保存。
- `GetConnTags(GetConnTagsRequest) -> ConnTags`
  - 获取某连接的连接标签注册表；若未注册返回 `NOT_FOUND`。
  - 说明：连接标签注册表并非硬依赖；但当其存在时，`UpsertRoutes` 会校验 `tag` 必须在注册表中，避免配置错误。

### 路由管理（有向绑定）
- `UpsertRoutes(UpsertRoutesRequest) -> Empty`
  - 配置路由；`replace=true` 会用请求中的路由整体替换全部路由，`replace=false` 增量追加。
  - 新配置应填写端点的 `module_name/conn_name/tag`；只填 `conn_id/tag` 时，该 `conn_id` 必须能从当前连接注册表解析为稳定连接主键。
  - 原子性：DataCenter 会先构造并校验新路由集合，全部通过后才替换内存状态；校验失败时旧路由保持不变。
  - 支持一对一、一对多与多对一；普通点值不做聚合或仲裁，按服务端处理顺序逐条转发；同步命令按目标连接顺序串行执行。
  - 说明：该 RPC 成功后会触发完整状态落盘；若落盘失败会返回 `INTERNAL`（内存中的路由不会回滚）。
- `DeleteRoutes(DeleteRoutesRequest) -> Empty`
  - 删除指定路由绑定。
  - 支持按稳定端点删除；`conn_id/tag` 会先按当前连接注册表转换为稳定端点。
  - 说明：该 RPC 成功后会触发完整状态落盘；若落盘失败会返回 `INTERNAL`（内存中的路由不会回滚）。
- `ListRoutes(ListRoutesRequest) -> ListRoutesResponse`
  - 查询路由；支持按 `src/dst` 的 `conn_id/tag` 进行可选过滤，响应会同时返回稳定字段与当前 `conn_id`。
  - 上位机保存路由后，可在 `known_routes_sha256` 中携带预期查询结果的 SHA-256 摘要（32 字节原始值）。下位机在锁内取得正常查询快照，释放锁后比较摘要。只有匹配时才返回 `not_modified=true` 并省略路由，供上位机复用计算摘要时的完整列表。查询不改配置、不触发落盘。
  - 摘要输入为只含 `routes` 的 `ListRoutesResponse` 的 Protobuf 二进制编码，包括过滤后的全部端点字段和当前连接编号。按源模块名、源连接名、源标签、目标模块名、目标连接名、目标标签依次比较 UTF-8 字节升序排列。空表的编码为空字节串。
  - 未提供摘要或长度错误时跳过计算。摘要不匹配、计算失败或下位机不支持时，按原接口返回本次查询的全部结果。上位机仅当 `not_modified=true` 时可复用列表，否则应采用实际结果，包括空表。验收时应覆盖同条数但端点有变化、过滤结果、空表和旧客户端查询。

### 数据转发（核心）
- `Publish(PublishRequest) -> Empty`
  - 源连接发布单点数据：`(conn_id, tag, value[, ts_ms][, quality])`。
  - DataCenter 按路由生成 `PointUpdate`，推送给目的连接的订阅者，并更新目的端点的“最新值缓存”。
  - `ts_ms<=0` 时由 DataCenter 填充当前毫秒时间戳。
- `BatchPublish(BatchPublishRequest) -> Empty`
  - 批量发布（减少 RPC 次数）；原子语义：会先校验全部点，若任一参数错误则整批失败且不产生任何更新（不更新最新值缓存/不推送订阅更新）。
- `ExecuteCommand(ExecuteCommandRequest) -> ExecuteCommandResponse`
  - 同步执行命令：DataCenter 按源端点路由解析出唯一目的端点，并调用目标模块实现的 `CommandExecutor.ExecuteCommand`。
  - 该接口仅用于需要协议级正/负确认的控制命令，不替代 `Publish/Subscribe` 数据转发；没有路由、多路由、目标模块不可达、目标拒绝或超时时，会通过 `status/reject_code/reason` 返回失败原因。
  - 目标模块返回 `COMMAND_ACCEPTED` 时，DataCenter 更新目的命令点最新值缓存；返回 `COMMAND_REJECTED` 时不更新该命令点缓存。
  - DataCenter 会将上游 gRPC 调用的截止时间与请求 `timeout_ms` 取较早者设置到目标 `CommandExecutor`；上游调用取消或截止时间到达时，会调用目标 RPC 的取消接口并等待其退出，避免目标协议模块继续执行已取消的控制命令。
  - 上游调用已取消/超过截止时间时，DataCenter 直接返回对应的 gRPC `CANCELLED`/`DEADLINE_EXCEEDED` 状态，不把该次调用误记为已确认成功。
  - 路由解析期间或路由返回无目标/多目标结果后若上游已取消或超时，也直接返回对应的 gRPC 状态，不返回过期的路由业务结果。
- `ExecuteAgvcSetpoint(AgvcSetpointRequest) -> ExecuteCommandResponse`
  - 在线上位机提交单次远方调节。AGC 接收总有功，AVC 依控制组配置接收总无功或绝对目标电压。调用方提供模块、组名、连接编号、命令标签、确认时的参数、工程量和请求标识。
  - DataCenter 在入队、出队和写缓存时核对目标。指令与 IEC104 共用目标控制组的同步队列，目标执行超时为 8 秒，上游截止时间更早时以其为准。下发不依赖 IEC104 路由，也不创建连接或修改配置。
  - 上位机调节只调用控制模块的 `CommandExecutor.ExecuteBoundAgvcSetpoint`。旧模块返回 `UNIMPLEMENTED` 时，DataCenter 明确拒绝并提示升级对应模块，不回退或重发。IEC104 仍使用 `CommandExecutor.ExecuteCommand`。
  - 按命令点倍率和偏移反算输入，增量忽略偏移。无法精确回算时拒绝。接受后，`GetLatest` 返回反算后的命令输入，来源为 `src_conn_id=0`、`src_tag=上位机调节`。普通 `ExecuteCommand` 禁止携带 `agvc_setpoint_spec`。
  - `COMMAND_ACCEPTED` 仅表明控制组已接受指令，周期分配可能仍在等待下发。超时、回执不符或缓存写入失败时，应核对控制组目标和实测值，禁止自动重发。
- `GetLatest(GetLatestRequest) -> GetLatestResponse`
  - 拉取目的连接内的最新值（best-effort，仅最新值，不含历史）；`tags` 为空表示拉取该连接全部已缓存点。
- `GetSourceLatest(GetSourceLatestRequest) -> GetSourceLatestResponse`
  - 拉取源连接已发布点的最新值（best-effort，仅最新值，不含历史）；`tags` 为空表示拉取该连接全部源端缓存点。
  - 此接口用于上位机协议页实时监视，不要求配置业务 Route，也不读取或修改连接标签注册表、路由和持久化配置。
  - 返回的 `SourcePointUpdate` 包含 `conn_id/tag/value/ts_ms/quality/sequence`；`sequence` 在 DataCenter 当前进程内单调递增，可用于消费方拒绝乱序响应。
  - 连接不存在时返回 `NOT_FOUND`；连接存在但尚未收到指定点的发布时返回空 updates。
- `GetThroughputSnapshot(Empty) -> ThroughputSnapshot`
  - 返回当前 DataCenter 进程内最近 60 秒的路由转发吞吐量窗口，按秒统计 Publish/BatchPublish 生成的目的端点更新数。
  - 不统计源端入站数、订阅投递数或发布失败数；窗口只保存在内存，进程重启后清空。
- `Subscribe(SubscribeRequest) -> stream PointUpdate`
  - 目的连接订阅数据更新（服务端流）；`tags` 为空表示订阅该连接全部点。
  - `snapshot=true` 时，会先 best-effort 推送一次 `GetLatest` 的结果，再推送实时更新。
  - 说明：订阅端消费过慢时，服务端会丢弃过旧消息以避免无限堆积（best-effort，不保证每条更新都可达）。

## 集成约束与关键语义
涉及上位机页面结构、配置流程与操作顺序的统一说明，见 `doc/上位机设计指导.md`。本节仅保留 DataCenter 本身的连接主键、路由校验与订阅语义。

### 1) 连接主键与命名
- `ConnectionKey = (module_name, conn_name)` 是 `connId` 分配的唯一主键：两者都应当稳定且可预测，避免运行期随机字符串。
- `module_name` 建议与模块标识保持一致（例如 `IEC104`、`ModbusRTU`），用于区分不同协议模块空间。
- `conn_name` 建议由集成侧统一规划并保证同一 `module_name` 内唯一（例如 `104-主站A`、`ModbusRTU-1#RTU`）。

### 2) connId 分配与删除语义
- 集成侧或协议模块在“配置阶段”先调用 `GetOrCreateConnection` 获取 `connId`，并将返回的 `connId` 固化到该连接配置中（后续运行期 `Publish/Subscribe` 使用同一 `connId`）。
- `RenameConnection` 用于仅修改主键（`connId` 不变）：DataCenter 会同步改写稳定路由中的连接主键引用。
- `DeleteConnection` 为破坏性操作：会清理该 `connId` 的连接标签注册表/路由/源端与目的端最新值缓存，并关闭该 `connId` 的订阅者连接（best-effort）。

### 3) 标签注册表与路由校验
- 当连接标签注册表存在时，路由会校验 `tag` 必须在注册表中；因此连接标签注册表/路由的 UI 编辑可通过 `GetConnTags` / `ListRoutes` 做回读校验与展示。
- 配置端应保存和下发 `module_name/conn_name/tag`；`conn_id` 可展示给用户并用于运行期查询，但不应作为连接标签注册表或路由的长期持久化身份。

### 4) 实时值与订阅语义
- 接收方启动后若希望“先拿到当前值再跟随实时更新”，建议使用 `Subscribe(snapshot=true)`；若只关心一次性拉取，则使用 `GetLatest`。
- 订阅为 best-effort：消费过慢时服务端会丢弃过旧消息以限制队列增长；如需强一致或历史回放，需要引入独立的历史存储或 ACK/重传机制（不在 DataCenter 当前范围内）。
- `GetLatest` 的对象是路由后的目的端点；协议采集原始值监视应使用 `GetSourceLatest`，不能通过额外业务 Route 或持久化影子 Route 取得。
- 源端最新值仅存在于内存，DataCenter 重启或删除对应连接后会清空；这符合实时监视语义，不提供历史回放。

## 完整状态持久化（当前实现）
DataCenter 会将连接注册表、连接标签注册表与路由配置作为同一份完整状态落盘到工作目录下的 `./conf/config.db`。这样重启恢复时三类配置来自同一代快照，避免 `connections/conn_tags/routes` 分文件落盘导致连接、tag、路由对不齐。

### 文件与策略
- SQLite 配置项：`DataCenter/state`
- 模块不再读取旧状态文件。SQLite 中没有 `DataCenter/state` 时返回空状态，等待上位机下发。
- 正常保存：只写 `./conf/config.db`。
- 状态版本：`DataCenterState.schema_version=1`，保存时自动写入，用于校验 SQLite payload 格式。

### 保存时机与语义
- `GetOrCreateConnection` 新建连接时保存完整状态；已有连接且无待落盘状态时直接返回，不重复访问数据库。此前完整状态保存失败时，获取已有连接也会重试保存，成功后才恢复免落盘路径。
- `RenameConnection` / `DeleteConnection` / `UpsertConnection` / `UpsertRoutes` / `DeleteRoutes` 成功后自动落盘完整状态。
- `DeleteConnection` 会先在内存中同步删除该连接关联的连接标签注册表/路由/源端与目的端最新值缓存，再将完整状态一次落盘。
- `UpsertConnTags` 只有在标签注册表及路由均未改变且没有待落盘状态时跳过保存。覆盖时先在内存中同步删除引用已移除 tag 的路由，再将变更一次落盘。
- 加载和保存日志保留路由摘要、数据库路径、存在性、大小、修改时间和错误信息，避免为日志扫描整个数据库。
- 落盘失败会返回 `INTERNAL`，但内存中的状态不会回滚（配置端可重试）。

### 启动恢复
- 若 SQLite 中存在 `DataCenter/state` 且 payload 可解析、可校验：加载其中的完整状态。
- 若 SQLite 中没有 `DataCenter/state`：以空状态启动，等待重新下发。
- 若完整状态可解析但内部校验失败：记录日志并不应用该状态。

## 线程与日志
- 模块内部线程统一使用 `ModuleManager::StartModuleThread(模块LibInfo.LIB_NAME, ...)` 创建，自动绑定日志模块名上下文。
- 无需在入口手动创建 `ModuleManager::LogModuleScope`，统一规则见 `src/core/ModuleManager/doc/README.md`。

## 测试
相关单元测试位于 `test/`：

- `dataCenterCore_test`：覆盖连接分配/重命名/删除、连接标签注册表/路由校验、转发与最新值缓存等核心语义。
- `dataCenterStateStore_test`：覆盖完整状态配置落盘/读取、稳定连接主键校验与损坏回退策略。

运行方式：
```bash
ctest --test-dir build -R dataCenterCore_test --output-on-failure
ctest --test-dir build -R dataCenterStateStore_test --output-on-failure
```

## 其他内容
运行时工作目录、socket 目录、端口策略与构建产物路径遵循项目通用约定，详见 [README.md](../../../README.md) 与 [src/core/ModuleManager/doc/README.md](../../core/ModuleManager/doc/README.md)。
