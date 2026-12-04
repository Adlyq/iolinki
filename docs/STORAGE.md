# 持久化与数据存储（DS）

本文说明参数值如何由应用持久化，以及 Data Storage（DS）参数集如何从对象字典
（OD）生成、校验和恢复。库不拥有任何非易失性存储（NVM）：掉电保存的介质、
格式、校验和写入时机都由应用决定。

## 1. 职责边界

| 职责 | 归属 |
| --- | --- |
| 参数值的 RAM 副本与 OD 表 | 应用：表项直接绑定应用变量 |
| NVM 布局、记录格式、写入时机 | 应用：在表项 `on_change` 中处理 |
| DS 参数集成员判定 | 库：表项的 `IOLINK_OD_STORAGE_DS` 位 |
| DS 上传内容的序列化、下载的预校验与应用 | 库 |
| `DS_UPLOAD_FLAG` 的保存 | 应用：`iolink_device_config_t::ds_flag_persist` |

库没有存储后端接口，也没有固定的 NVM 区域布局；`iolink_device_config_t` 只包含
运行期配置。参数表项（`IOLINK_OD_STORAGE_SCALAR` / `IOLINK_OD_STORAGE_BOOL` /
`IOLINK_OD_STORAGE_BYTES`）把值直接落在应用变量上，因此应用本地修改同一个变量后，主站立刻能读到
新值。

### 1.1 写后通知 `on_change`

每次通过 ISDU、DS 或设备级本地 OD 接口写入成功后，库调用表项的 `on_change`：

```c
typedef void (*iolink_od_change_fn)(iolink_app_t* self, const iolink_od_entry_t* entry,
                                    const uint8_t* data, size_t len);
```

| 项目 | 约定 |
| --- | --- |
| 调用时机 | 值已写入后端之后（DS 下载推迟到应用阶段，见 4.2）；`IOLINK_OD_WRITE_TRIGGER` 表项不写后端，钩子就是动作本身 |
| 参数 | `self` 来自设备实例（`iolink_device_app_t::self`）；`data`/`len` 是线上字节（大端） |
| 返回值 | 无；钩子是提交后的通知，不参与应答结果 |
| 拒绝写入 | 钩子不能否决或回滚；需要在写入前拒绝时使用 `validate` 钩子 |
| 子索引 | 钩子看不到请求的子索引；多元素对象按 `entry->subindex`/`entry->max_subindex` 自行区分 |
| 执行上下文 | 主上下文的 ISDU/DS 服务或串行的设备级本地写入，不在数据 ISR 中，不支持回调重入 |

应用可在 `on_change` 中立即写 NVM，也可只置脏标志、在主循环合并写入；库不关心具体策略。
写入本身已经生效，保存失败只能由应用自行重试或标记，无法再通过应答告知主站。

上电时应用把 NVM 中的值填回自己的变量（包括标签缓冲）。在 `iolink_device_init()`
之前填回即可直接生效；初始化后需要执行普通写入校验和通知时，使用
`iolink_device_od_write()`。直接恢复变量后则要调用 `iolink_ds_refresh()`，让
`Data_Storage_Size`/`Parameter_Checksum` 反映恢复后的参数集。库不读取 NVM，也没有
“加载持久化镜像”的入口。

### 1.2 建议的保存策略

- 逐次写入：在 `on_change` 中直接写一条记录；失败只能由应用重试或标记，不会改变
  已经发出的应答。
- 合并写入：`on_change` 只更新脏标志，主循环统一提交；提交失败无法回滚已经生效
  的 RAM 值，只能由应用自行标记参数集不一致。
- DS 下载期间 `on_change` 只在整份镜像应用时逐条触发（见第 4 节），因此一次下载
  会产生多次通知；需要“一次下载一次写”的应用应自行合并。

## 2. storage 位与写语义

表项的 `storage` 字段只有两个取值：

| 值 | 含义 |
| --- | --- |
| `IOLINK_OD_STORAGE_VOLATILE`（0） | 不属于 DS 参数集 |
| `IOLINK_OD_STORAGE_DS` | 属于 DS 参数集（10.3） |

该位只决定 DS 成员资格，不决定是否落盘。带 DS 位的表项由主站备份和恢复；不带
DS 位的表项仍会在写入后调用 `on_change`，应用同样可以自行保存。

写语义与持久化相互独立：

| `write_semantics` | 库的行为 |
| --- | --- |
| `IOLINK_OD_WRITE_STORE` | 写入后端，然后调用 `on_change` |
| `IOLINK_OD_WRITE_VOLATILE` | 同上；两者在库内的执行路径相同，仅表示表项语义 |
| `IOLINK_OD_WRITE_TRIGGER` | 不写后端，`on_change` 即动作；编译期禁止带 storage 位 |

DS 成员判断复用普通 OD 查表的解析结果（`iolink_od_is_ds()`）。需要让多个元素参与
DS 时，为每个子索引各声明一个带 DS 位的独立表项；当前镜像不会自动枚举
`max_subindex`。因此带 DS 位且 `max_subindex > 0` 的描述在调试期 init 检查中被拒绝。

## 3. 三个可写标签 0x0018-0x001A

ApplicationTag、FunctionTag、LocationTag 由应用提供，标准表不包含这三个索引。
`iolink_od_find()` 对这三个索引先查应用表，因此应用表项拥有它们的数据和默认值。
未提供表项时，主站读写这三个索引会收到否定应答，DS 的 `Index_List` 中也不会出现
它们。`iolink_device_info_t::application_tag` 不参与 0x0018 的应答，索引的数据只来自
应用 OD 表项。

标签是普通的字节串 STORAGE 表项，声明 DS 位即可自动进入 DS 集合：

```c
#define APP_TAG_MAX 32U

static uint8_t g_application_tag[APP_TAG_MAX];
static uint8_t g_application_tag_len;
static uint16_t g_setpoint;

static iolink_result_t nvm_write_record(uint16_t index, const uint8_t* data, size_t len);

static void parameter_changed(iolink_app_t* self, const iolink_od_entry_t* entry,
                              const uint8_t* data, size_t len)
{
    (void) self;
    (void) nvm_write_record(entry->index, data, len);
}

static const iolink_od_entry_t k_app_entries[] = {
    IOLINK_OD_STORAGE_BYTES(0x0018U, g_application_tag, sizeof(g_application_tag),
                            &g_application_tag_len, IOLINK_OD_ACCESS_RW,
                            IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, APP_TAG_MAX,
                            "ApplicationTag", NULL, parameter_changed),
    IOLINK_OD_STORAGE_SCALAR(0x0050U, &g_setpoint, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U, 1000U, 500U,
                             "Setpoint", NULL, parameter_changed),
};
```

`block_len` 是该表项允许的协议最大字节数，同时作为 IODD 的 `fixedLength` 导出；
`capacity` 显式声明缓冲区真实容量，不能把指针的 `sizeof` 当作容量。
`str_len` 是读取时的权威长度；当前长度或输入长度超过协议上限或容量时显式失败，
不截断、不更新长度、不触发通知。库只复制原始字节，不添加 NUL。
`on_change` 在值已经生效后调用，不能回滚；需要拒绝的约束应放在 `validate`
钩子里，保存失败只能由应用自行重试或标记。

完整表（含校验与触发语义）见
`examples/switching_sensor/switching_sensor_od.c`。

## 4. DS 是 OD 的投影

DS 参数集完全由 OD 表派生：

- 标准表中 `storage` 含 `IOLINK_OD_STORAGE_DS` 的表项在前（当前标准表没有 DS
  成员）；
- 应用表中带 DS 位的表项按表序追加，包括三个标签；
- 顺序固定，不接受显式描述符列表。

`iolink_ds_param_count()` / `iolink_ds_param_entry()` 暴露该集合，DS 的
`Index_List` 也由它生成。

DS 内部读（上传序列化）与写（下载应用、出厂复位）不执行表项的外部方向判定：
DS 镜像覆盖整个 DS 集合，只读参数也会被备份和复位。这些路径仍复用同一个值访问
核心，子索引、codec/长度/容量、`validate`、后端与 `on_change` 全部保留。主站对
单个参数的 ISDU 访问仍按有效方向拒绝；没有读后端的 DS 表项（HANDLER 且
`read == NULL`）在内部读取时仍返回 `NOT_HANDLED`，不会因为跳过方向而伪造值。

### 4.1 序列化与上传

上传内容按记录实时生成：

```
[Index(2, big-endian)][Subindex(1)][Length(1)][Data(Length)]
```

`Parameter_Checksum` 是对整段序列化字节计算的 Fletcher-32，
`Data_Storage_Size` 是序列化后的字节数。两者都从当前参数值实时计算，不占用
NVM。`iolink_ds_serialize()` 把内容流式写入调用方缓冲（整包读取时是 ISDU 应答
缓冲），设备不保存常驻 DS 镜像。序列化受调用方缓冲容量限制，放不下时返回负值；
下载暂存另受 `ds_stage` 的 `IOLINK_DS_IMAGE_MAX` 限制。STORAGE 字节串的当前
长度超过自身 `block_len` 或 `capacity` 时序列化显式失败，不生成空记录。

工作区 `iolink_workspace_t::ds_stage`（大小 `IOLINK_DS_IMAGE_MAX`）是校验和刷新、
镜像重算和下载暂存的落点；没有外部工作区时使用 DS 上下文内嵌的 scratch
（`IOLINK_WORKSPACE_EMBEDDED=1`）。DS 上下文不保存常驻镜像，只保留状态、缓冲指针
（或内嵌 scratch），尺寸见 [PORTING 的 Memory budget](PORTING.md#memory-budget)。

`iolink_ds_ctx_t::image_len` 因此有双重身份：绑定了缓冲时它是暂存字节数，未绑定
工作区时它是 measure-only 序列化得到的 `Data_Storage_Size`。所以丢弃暂存的转换
（`iolink_ds_abort()`、UploadEnd、DownloadStart，以及 DownloadEnd 的失败路径）
只在绑定缓冲时把它清零——否则会把上报的参数集大小变成 0。

`iolink_ds_check()` 需要主站的校验和，由应用在主站比较后调用：主站没有备份
（校验和 0）时进入上传请求状态，不一致时进入下载请求状态，相等时保持空闲。

### 4.2 下载：预校验后再应用

块下载期间（DownloadStart 之后、DownloadEnd 之前），针对 DS 表项的 ISDU 写不会
立即改变应用值，而是作为记录追加到 `ds_stage`。暂存阶段只做长度和容量检查：记录
超过表项 `block_len` 时该次写以 `VAL_LEN_OVRRUN`（0x33）拒绝，暂存区放不下时以
内部错误拒绝；两种情况都把整份下载标记为无效。

1. 结构校验：`DownloadEnd`（或 `ParamDownloadStore`）先遍历整份镜像，截断或长度
   字段越界时以 `PAR_SETINVALID`（0x40）拒绝，不写入任何参数；此前被暂存拒绝过的
   下载以 `PAR_SETINCONSIST`（0x41）结束。没有暂存缓冲时（§4.1 的 `image_len`
   双重身份）同样以 0x41 结束。
2. 无副作用预校验：对每条已知记录调用 `iolink_od_check_value()`（线长、范围、
   `validate` 钩子；标量线长不足同样在这里以 0x34 被拒绝）。任一记录被拒绝时以
   `PAR_SETINCONSIST`（0x41）结束，仍不写入任何参数。
3. 应用：全部通过后按记录顺序写回后端，逐条写值并触发
   `on_change`。未知索引被跳过（替换设备可能没有备份中的全部参数）。
4. 收尾：从设备当前值重新序列化，刷新 `Data_Storage_Size` 与
   `Parameter_Checksum`。若结果与主站不同，下一次 `iolink_ds_check()` 会再次请求
   下载，直到两侧一致。

这不是跨参数事务：预校验覆盖值、长度和 `validate`，但第 3 阶段中某个后端写入失败时，
前面已经应用的记录仍然生效，主站收到的是 `PAR_SETINCONSIST`（0x41）。`on_change`
只是提交后通知，`validate` 是唯一的拒绝点。需要严格原子性的应用应在自己的保存层做
双缓冲或提交标记。

### 4.3 复位与 back-to-box

`Restore factory settings`（0x82）和 `Back-to-box`（0x83）把运行期参数集恢复成
**应用默认值**：库调用一次 `iolink_od_app_t::defaults`（经
`iolink_od_apply_defaults(app, self, true)`），内容与长度完全由应用决定——表项只
描述绑定与元数据，不再保存初始值，也没有"跳过 DS / TRIGGER / 只读 / HANDLER"的
逐项规则。DS 集合的成员同样由应用默认值覆盖；"主站备份恢复"是另一条路径
（`iolink_ds_apply_image()`）。

库不逐项写值，因此复位不会触发 `validate` 或 `on_change`；应用在
`notify == true` 时自行持久化并记录"复位已发生"。回调的返回值原样上抛：非 0 时
SystemCommand 回 `0x36`（`FUNCTION_TEMP_UNAVAIL`），`app->defaults == NULL` 是
配置自相矛盾（`IOLINK_RESULT_INVALID`）。恢复成功后库在 ISDU 应答生成后分别以
`IOLINK_RESET_FACTORY` / `IOLINK_RESET_BACK_TO_BOX` 调用一次
复位按表项顺序逐项进行：某个表项的编码或写入失败时记录第一个错误并继续
处理其余表项，因此失败前已生效的表项保持复位值，失败后的表项仍会尽力复位。
全部处理完后返回第一个错误码；非 0 时 SystemCommand 回 `0x36`
（`FUNCTION_TEMP_UNAVAIL`）。恢复成功后库在 ISDU 应答生成后分别以
`IOLINK_RESET_FACTORY` / `IOLINK_RESET_BACK_TO_BOX` 调用一次
`iolink_device_app_t::on_reset`，应用据此把自己的参数、HANDLER 表项与 tag
恢复到出厂/交付默认值；库只拥有 DS 集合内的 STORAGE 表项。主站在复位后会
重新下载它保存的参数集，届时应用通过 `on_change` 获得保存机会。两个命令都
清除 `DS_UPLOAD_FLAG`，并按 Table 101 先把 DeviceAccessLocks 恢复为交付值
（未显式配置时为 0）再同步 DS 锁缓存。

`Device reset`（0x80）和 `Application reset`（0x81）在应答前丢弃正在进行的块传输
（Table 101）；0x80 不改变 Access locks，0x81 把 Access locks 恢复为交付值，
并分别以 `IOLINK_RESET_DEVICE` / `IOLINK_RESET_APPLICATION` 通知应用；其中
0x81 还会置位 `DS_UPLOAD_FLAG` 并请求上传。`Restore factory settings`
（0x82）和 `Back-to-box`（0x83）同样在复位前丢弃任何活动的上传或下载块传输。

### 4.4 访问锁下的 DS 行为

DeviceAccessLocks（索引 0x000C）置位 `IOLINK_LOCK_DS`（位 1）时，DS 接口整体被锁定
（Table 100），本栈的行为是：

- `State_Property`（0x0003 子索引 02）返回 `0b11`（值 `0x06`，位 1-2 = Data Storage
  locked）；位 7 的 `DS_UPLOAD_FLAG` 仍如实上报。
- 所有 `DS_Command`（0x0003 子索引 01，0x01-0x06，含 Upload/Download/Store/Break）
  都以 `WRITE_PROTECTED`（`0x8023`）拒绝；锁状态同时同步给 DS 引擎。
  兼容位 `IOLINK_CAP_DS_LEGACY_SUB0` 下的旧式整镜像写（子索引 00）同样以
  `0x8023` 拒绝，不会绕过 DS 锁。
- `iolink_ds_request_upload()` 仍置位 `DS_UPLOAD_FLAG`，但不发布 `DS_UPLOAD_REQ`
  事件；解除锁定时，被扣住的事件转为待发布，由设备泵在 ISDU 空闲后发出。
  如果事件已经排队、随后才加上 DS 锁，`iolink_ds_apply_access_locks()` 会把它
  转回 `upload_held`，保证锁下不会发布 `DS_UPLOAD_REQ`。

锁只作用于 DS 对象本身；其他参数对象的 ISDU 访问仍受各自的访问锁位约束。

## 5. DS_UPLOAD_FLAG 持久化钩子

`DS_UPLOAD_FLAG` 表示设备本地参数集发生变化、等待主站上传（`State_Property` 的
位 7）。该标志的 RAM 副本由库维护，掉电保存由应用完成：

```c
typedef void (*iolink_ds_flag_persist_fn)(iolink_app_t* self, bool flag);
```

在 `iolink_device_config_t::ds_flag_persist` 中绑定，`self` 固定为
`iolink_device_app_t::self`；传 NULL 表示该标志只存 RAM。直接驱动 DS 上下文时用
`iolinki/internal/wiring.h` 的 `iolink_ds_set_flag_persist()` 绑定同一钩子。

| 事件 | 标志 | 钩子 |
| --- | --- | --- |
| `iolink_ds_request_upload()`（Application reset 0x81、SystemCommand ParamDownloadStore 0x05、应用本地改动） | 置位 | 总是以 `true` 调用 |
| UploadEnd（DS_Command 0x02）成功结束 | 清除 | 仅在标志确实变化时以 `false` 调用 |
| DownloadEnd（DS_Command 0x04 / SystemCommand ParamDownloadEnd 0x04）成功结束 | 清除 | 同上 |
| Restore factory settings（0x82）、Back-to-box（0x83） | 清除 | 同上 |
| 应用调用 `iolink_ds_clear_upload()` | 清除 | 同上 |

ParamDownloadStore 先完成 DownloadEnd（清除），再置位并请求上传，因此最终状态是
“待上传”。钩子返回 `void`，保存失败无法上报给主站；实现应保证幂等，并按应用的
可靠性要求决定是否在写入后回读校验。库触发的钩子调用发生在主上下文。

库从不读取 NVM。上电后如果应用保存的标志为 `true`，可调用
`iolink_ds_request_upload()` 把它恢复到 RAM 并登记待发送的 `DS_UPLOAD_REQ`；该调用
会再次以 `true` 触发钩子，因此钩子必须能承受重复写入。

```c
static void app_ds_flag_store(iolink_app_t* self, bool flag)
{
    app_t* app = (app_t*) self;
    (void) app_nvm_write(app, APP_NVM_DS_FLAG, &flag, sizeof(flag));
}

static const iolink_device_config_t g_cfg = {
    /* ... */
    .ds_flag_persist = app_ds_flag_store,
    .app = &g_trait, /* trait 的 self 指向 g_app */
};

/* iolink_device_init() 之后 */
bool pending = false;
if (app_nvm_read(&g_app, APP_NVM_DS_FLAG, &pending, sizeof(pending)) && pending) {
    iolink_ds_request_upload(iolink_device_get_ds_ctx(&g_ctx));
}
```

主站自己发起的 ISDU 写同样会调用 `on_change`；应用只在本地改动 DS 参数时调用
`iolink_ds_request_upload()`，不要在 `on_change` 里无条件请求上传，否则 DS 下载会
反复触发新一轮上传。

## 6. 初始化与配置校验

- `iolink_ds_init(ctx)` 只接收 DS 上下文；工作区、OD 来源和 flag 钩子由
  `iolink_device_init()` 按配置绑定。
- 启用 `IOLINK_FEATURE_VALIDATE` 时，`iolink_device_init()` 校验应用 OD 表：标准
  索引被占用、`index/subindex` 重复、后端指针缺失、TRIGGER 带 storage 位、STORAGE
  后端的可写字节串没有长度上限等问题会返回 `IOLINK_DEVICE_INIT_ERR_OD`。
- 关闭 `IOLINK_FEATURE_DATA_STORAGE` 时，DS 引擎、`ds_flag_persist` 字段和 0x0003
  服务都不存在；应用仍可把标签声明为普通 OD 表项。

```c
static iolink_workspace_t g_workspace;
static iolink_od_app_t g_app_od = {.entries = k_app_entries,
                                   .count = sizeof(k_app_entries) / sizeof(k_app_entries[0])};
```

`IOLINK_WORKSPACE_EMBEDDED=0` 的构建必须提供工作区，否则初始化返回
`IOLINK_DEVICE_INIT_ERR_WORKSPACE`；此时 DS 的下载暂存和校验和计算都依赖
`g_workspace.ds_stage`。
