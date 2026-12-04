# API 与集成指南

本文是 API 参考与集成指南：函数签名、参数与错误码，以及构建、平台适配、ISR 传输
机制、初始化契约和容易被忽略的当前限制。最终权威是 `include/iolinki/` 下的头文件；
当代码与文字描述冲突时，以
`docs/IOL-Interface-Spec_10002_V1.1.5_Oct2025/` 中的 IO-Link V1.1.5 PDF 为准。

普通设备应用只需要 `include/iolinki/device.h`、`application.h`、`events.h`、`isdu.h`、
`data_storage.h`、`workspace.h`、`capability.h`、`od.h` 和 `diag.h`。`dll.h` 是高级/底层
接口（帧泵、定时器表、统计）；只写设备逻辑时不要包含它。上下文布局头在
`include/iolinki/internal/`，随库安装但只供公共头编译使用。

本栈使用 C99，基于上下文，无动态内存分配，且与硬件无关。
应用负责所有存储：上下文、配置、PHY 状态、缓冲区以及持久化；库不拥有 NVM，
参数与标志的落盘通过钩子交给应用。

## 1. 架构与执行模型

```
Application
  app callbacks, PD update/read, events, application OD
        |
iolink_device_*                  include/iolinki/device.h
        |
iolink_dll_* / iolink_isdu_*     include/iolinki/dll.h, isdu.h
        |
iolink_phy_api_t                 include/iolinki/phy.h
        |
transceiver / MCU driver
```

本栈基于上下文（没有单例）：应用分配一个 `iolink_device_ctx_t` 并把它传给每次调用，
因此只要每个实例使用自己的上下文，多个设备实例就能共存。两个执行上下文协作使用
同一个 `iolink_device_ctx_t`：

- **主上下文**调用 `iolink_device_process()`，负责协议逻辑、ISDU/服务、参数、
  事件、Data Storage 以及应用回调；它返回下一次必须再调用的时间（见 4.1 节），
  主循环由该返回值驱动而不是由固定节拍驱动。
- **数据 ISR** 调用 `iolink_device_process_isr()`，负责对收到的 M-sequence 进行
  组帧、把请求发布到邮箱，并发送已经暂存的应答。它不运行任何应用/协议逻辑；返回值
  只表示本次进入是否产生了主上下文工作，供端口唤醒主泵任务。

有效请求必须在 t_A（10 个位时间）内得到应答。请保持 ISR 泵足够短，并在真实硬件上
接好 `phy->request_service()`，使主上下文产生的应答由 ISR 发送，而不是由主循环发送。

## 2. 最小集成

### 2.1 CMake

已安装的包（`cmake --install` 到某个前缀后）：

```cmake
find_package(iolinki CONFIG REQUIRED)
target_link_libraries(your_firmware PRIVATE iolinki::iolinki)
```

作为子目录：

```cmake
add_subdirectory(path/to/iolinki)
target_link_libraries(your_firmware PRIVATE iolinki::iolinki)
```

两种方式都通过目标导出 include 目录，不需要再手写 `include/`。安装到
`lib64`（RPM 系约定）时 CMake 的默认搜索路径可能不包含它，用
`-Diolinki_DIR=<prefix>/lib64/cmake/iolinki` 显式指定。作为子项目使用时，
优先使用 `add_subdirectory(path/to/iolinki EXCLUDE_FROM_ALL)`，避免把自带的示例/测试
加入默认构建；`-DBUILD_TESTING=OFF` 还可以额外关闭测试。默认的
`IOLINK_PLATFORM=LINUX` 构建会引入 `phy_virtual.c`；不要在 MCU 固件中使用
该配置。自定义目标可只编译需要的源文件：

```text
src/device.c src/dll.c src/dll_frame.c src/dll_sm.c src/dll_reply.c src/dll_api.c
src/dll_isr.c src/dll_isr_rx.c src/isdu.c src/isdu_cmd.c src/isdu_ds.c
src/isdu_builtin.c src/od_table.c
src/events.c src/diag.c src/od.c src/data_storage.c src/device_info.c
src/capability.c src/profile.c src/crc.c
src/platform.c                    # 或你自己的临界区实现
src/phy_<your_transceiver>.c
```

MCU 构建中应排除 `src/phy_virtual.c` 和 Linux 平台源文件。

构建并测试主机配置：

```bash
cmake -B build && cmake --build build
(cd build && ctest --output-on-failure)
```

### 2.2 平台符号与时间源

临界区是 **token 形式**：`enter` 返回本次进入需要保存的状态，`exit` 取回它。

```c
typedef uintptr_t iolink_critical_state_t;

iolink_critical_state_t iolink_critical_enter(void);
void iolink_critical_exit(iolink_critical_state_t state);

#define IOLINK_CRITICAL_ENTER() iolink_critical_enter()
#define IOLINK_CRITICAL_EXIT(state) iolink_critical_exit(state)
```

token 必须是**值**（Cortex-M 的 PRIMASK/BASEPRI 快照、FreeRTOS
`portSET_INTERRUPT_MASK_FROM_ISR()` 的返回值、SMP 档的锁句柄），随这一次进入走，
不能放在全局嵌套深度变量里；类型是 `uintptr_t` 以容纳指针宽度的句柄，仍是单寄存器
宽度，可单拷贝原子。

端口也可以直接用宏接管：定义 `IOLINK_CRITICAL_ENTER()`（返回 token 的表达式）与
`IOLINK_CRITICAL_EXIT(state)`（释放语句）后，`IOLINK_PLATFORM_CRITICAL_READY` 为 1，
`iolink_device_init()` 跳过弱默认探针。未接管时回落到 `src/platform.c` 的弱符号，
需要临界区的档位（`IOLINK_NEED_CRITICAL` 非零，即 `IOLINK_CONCURRENCY` 不低于 `ISR`）
下 `iolink_device_init()` 调用 `iolink_platform_critical_sections_ready()`，仍在用 weak
空实现时返回 `IOLINK_DEVICE_INIT_ERR_CRITICAL`。`SINGLE` 档的两个宏展开为空，库也
不引用该符号。

可选头 `include/iolinki/port_freertos.h`（默认构建不包含它）是宏接管路径的完整实现：
它不包含 FreeRTOS 头（`FreeRTOS.h` / `task.h` 必须先由应用包含），通过构建级开关
`-DIOLINK_PORT_FREERTOS=1` 启用（`port.h` 会条件包含它），把 `enter/exit` 映射到
`portSET_INTERRUPT_MASK_FROM_ISR()` / `portCLEAR_INTERRUPT_MASK_FROM_ISR()`，并顺带
提供获取/释放语义的发布字宏。它要求数据中断位于
`configMAX_SYSCALL_INTERRUPT_PRIORITY` 这一级或更低，否则屏蔽不到数据中断。

宏接管是按翻译单元生效的，而库有自己的翻译单元：开关必须通过构建系统（`PUBLIC`
传播的编译定义）覆盖**库和应用**，否则同一个镜像里会出现两套互斥
（库走弱符号空实现、应用走真实屏蔽位），库的临界区挡不住数据中断。端口配置头把
`IOLINK_PORT_CRITICAL_IS_MACRO` 定义为 1 来声明接管；声明了却没拿到宏的翻译单元会
编译失败，而不是静默回落。

毫秒→tick 的换算不在这个头里：它是调用方的调度策略，参考实现见
[PORTING](PORTING.md) 的 RTOS 集成一节。

实现必须可嵌套（`exit` 恢复对应 `enter` 保存的屏蔽状态），并能在 ISR 双泵下保护库
实际取锁的短操作：诊断条件表的 `isr_pulse` 消费与整表复位、
`IOLINK_STATS_MODE=SPLIT` 或 `IOLINK_CONCURRENCY=SMP` 下的计数器清零、应答暂存的
发布/取走、SIO 切换的应答槽清理、读复位旗标与 ISR 相位复位
（见 `docs/CODE_FLOW.md` 6.2 节的临界区审计）。PD-in 发布不取锁：主上下文
用一次原子存储发布 `m_pd_pub`，数据 ISR 只加载一次。

`iolink_device_app_t::time_us` 是必需的。`iolink_device_init()` 在 `config.app`
为 NULL 时返回 `IOLINK_DEVICE_INIT_ERR_APP`，在 `app->time_us` 为 NULL 时返回
`IOLINK_DEVICE_INIT_ERR_TIME`，不会进入运行阶段。设置后，DLL、ISR 双泵和事件
引擎的所有时间戳都从该回调获取。

核心只通过应用提供的时间源取时，不调用平台时间函数；直接使用 `iolink_dll_*` 时必须把
完整时钟描述符（`iolink_clock_t`：`time_us` 回调 + 指向实例单元的 `self_ref`）作为
第四个参数传给 `iolink_dll_init()`，由它一次写入 `ctx->shared.c_clock`。没有
"初始化后再绑定"的步骤：清空上下文之后立即安装该时钟，其后所有采样都使用它。
`clock` 描述符本身缺失（为 NULL）时初始化返回 `IOLINK_DLL_INIT_ERR_NULL`；
描述符存在但 `time_us` 为 NULL 或 `self_ref` 为 NULL 时返回
`IOLINK_DLL_INIT_ERR_CLOCK`，不产生部分初始化状态。

`time_us` 会在主循环和数据 ISR 中调用，因此必须单调、非阻塞、可重入，并在
上下文生命周期内保持有效。毫秒时间用于事件/状态逻辑，微秒时间用于帧计时以及
t_A/t_ren 计时。若从毫秒计数器推导微秒，精度不足以支持硬件时序；在 MCU 上应
提供真实的微秒定时器。

ISR 双泵传输要求临界区可嵌套（例如 Cortex-M 上的 PRIMASK/BASEPRI 保存恢复）。
库不提供也不使用线程锁：API 只允许一个主上下文调用者，因此临界区只需挡数据 ISR。
RTOS 端口即使把临界区实现为调度锁，也不能据此从多个任务并发调用库。

### 2.3 最小配置

```c
#include "iolinki/device.h"

static iolink_device_ctx_t g_device;

static int  board_phy_init(iolink_app_t* self);
static void board_phy_set_mode(iolink_app_t* self, iolink_phy_mode_t mode);
static int  board_phy_rx_octet(iolink_app_t* self, uint8_t* data, uint8_t* status);
static int  board_phy_tx_octet(iolink_app_t* self, uint8_t data);
static void board_phy_tx_done(iolink_app_t* self);
static uint8_t board_phy_int_active(iolink_app_t* self);
static void board_phy_request_service(iolink_app_t* self);
static uint64_t board_time_us(iolink_app_t* self);

/* 应用自己的状态；库只看到 &g_app_state 这一个指针 */
struct iolink_app { uint8_t pd_in[2]; };
static struct iolink_app g_app_state;

static const iolink_phy_api_t g_phy = {
    .init = board_phy_init,               /* 最终 UART 速率 = IOLINK_COM_HZ（可在此或 set_mode(SDCI) 配置） */
    .set_mode = board_phy_set_mode,
    .rx_octet = board_phy_rx_octet,       /* RX BYTE mode */
    .tx_octet = board_phy_tx_octet,       /* TX BYTE mode */
    .tx_done = board_phy_tx_done,         /* TX BYTE mode only */
    .int_active = board_phy_int_active,
    .request_service = board_phy_request_service,
};

/* DS_UPLOAD_FLAG 落盘钩子；不提供则标志只保存在 RAM（见 7.1/7.3） */
static void app_ds_flag_persist(iolink_app_t* self, bool flag);

static const iolink_device_app_t g_app = {
    .self = (iolink_app_t*) &g_app_state,
    .time_us = board_time_us,              /* 必需；NULL 拒绝初始化 */
};

static const iolink_stack_config_t g_stack = {
    .m_seq_type = IOLINK_M_SEQ_TYPE_2_V,
    .pd_in_len = 2U,
    .pd_out_len = 2U,
    .od_width = 2U,
    .min_cycle_time = 20U,                /* 2.0 ms，0.1 ms 单位 */
};

static const iolink_device_info_t g_identity = {
    .vendor_name = "Acme Sensors",
    .vendor_text = "Acme Sensors GmbH",
    .product_name = "Acme IO-Link device",
    .product_id = "ACME-001",
    .serial_number = "0000000001",
    .hardware_revision = "1",
    .firmware_revision = "1.0.0",
    .vendor_id = 1234U,
    .device_id = 5678U,
    .min_cycle_time = 20U,
    .revision_id = IOLINK_REVISION_ID_1_1,
};

static const iolink_device_config_t g_config = {
    .phy = &g_phy,
    .stack = &g_stack,
    .app = &g_app,                        /* trait：实例指针 + 回调 */
    .device_info = &g_identity,           /* 必需；库没有默认身份 */
#if IOLINK_FEATURE_DATA_STORAGE
    .ds_flag_persist = app_ds_flag_persist,
#endif
};

int app_init(void)
{
    return iolink_device_init(&g_device, &g_config);
}

void app_main_loop(void)
{
    uint32_t delay_ms;
    /* NOW 表示还有活：立刻再来一轮；其余值决定等待上限。 */
    while ((delay_ms = iolink_device_process(&g_device)) == IOLINK_PUMP_NOW) {
    }
    port_wait_ms(delay_ms);                /* IOLINK_PUMP_FOREVER 可阻塞到中断唤醒 */
}

void data_irq_handler(void)
{
    if (iolink_device_process_isr(&g_device)) {
        port_wake_main_task();             /* 本次进入产生了主上下文工作 */
    }
}
```

`g_config`、`g_app` 必须在 `g_device` 的整个生命周期内保持有效。PHY 驱动状态
以及它们引用的所有缓冲区同样如此。

`port_wait_ms()` 与 `port_wake_main_task()` 是应用自己的等待/唤醒原语（RTOS 下分别是
带 tick 上限的阻塞等待与 `vTaskNotifyGiveFromISR()`），不是库符号。`IOLINK_PUMP_FOREVER`
时不要换算成有限的 tick 去睡，除非端口无法提供中断唤醒——那属于该端口自己的显式选择。
`iolink_device_process_isr()` 的返回值只决定是否唤醒任务，主泵是否还有活由
`iolink_device_process()` 回答。

### 2.4 PHY 移植

vtable 的每个成员在类型上都是可选的（`IOLINK_NULLABLE`）：`iolink_caps_resolve()`
按"钩子是否存在"推导能力位，库只在对应能力位成立时调用。vtable 本身不携带上下文：
每个回调的第一个参数都是应用实例（`iolink_app_t*`），值就是权威的
`iolink_device_app_t::self`，不使用该参数的回调可以忽略它。下表的
"必需"指功能可用性，不是类型约束；钩子存在但实现错误仍然是 bug，"缺失"只表示这个
PHY 不提供该能力。

| 函数 | 是否必需 | 说明 |
| --- | --- | --- |
| `init` | 实际使用中必需 | 由 `iolink_device_init()` 调用一次；负返回值会中止初始化。允许为 NULL，但链路无法工作。 |
| `set_mode` | 实际使用中必需 | 切换 SDCI/SIO/INACTIVE。 |
| `rx_octet` | RX BYTE 模式 | 读到 octet 返回 1，无数据返回 0，出错返回负值。 |
| `rx_frame` | RX FRAME 模式 | 返回 PHY 持有的完整帧，在下一次调用前有效；不得返回两字节帧头或其他截断片段。帧完整性由 PHY 负责，校验和与类型由协议栈在收帧后校验，不能用截断帧代替校验。 |
| `tx_octet` | TX BYTE 模式 | 送入一个应答 octet。 |
| `tx_frame` | TX FRAME 模式 | 发送完整应答，通常使用 DMA。 |
| `tx_done` | TX BYTE 模式 | 发完最后一字节后释放线路；RX BYTE 的 gap 也会用它释放接收引擎。TX FRAME 下该成员不存在，由 PHY 自己在传输完成中断里收尾。 |
| `tx_busy` | TX FRAME 可选 | 线路仍被占用时返回非 0；库据此推迟 ISR 应答，并由数据 ISR 在入口、主泵在回收 PD-in 租约时发现线路空闲后释放缓冲租约。必须只读、非阻塞、可从数据 ISR 与主上下文临界区内调用；不得阻塞、取锁或回调。为 NULL 时缓冲租约持续到下一次 capture 复用。 |
| `int_active` | ISR 泵需要 | 数据中断电平；`dll_isr_process()` 在它或 RX 能力缺失时直接返回，不泵送。 |
| `request_service` | ISR/SMP 档必需 | 主上下文暂存应答后唤醒数据 ISR。`ISR`/`SMP` 档下具备 TX 能力的 PHY 缺少它会被初始化拒绝；`SINGLE` 档没有数据 ISR，主上下文直接驱动 TX 钩子，此时它只在设置 `IOLINK_STACK_FLAG_REQUIRE_ISR_TX` 时必需。 |
| `response_timer_start/stop` | 可选 | 硬件 t_A 定时器。为 NULL 时使用软件时间戳。 |
| `stack_timer_start` | 可选 | 周期性的主上下文服务窗口（Timer B 到期时调用 `iolink_dll_on_stack_tick()`）。 |
| `detect_wakeup` | 可选 | 存在时 DLL 从 SIO 开始，并负责唤醒/SDCI 转换。 |
| `set_cq_line` | 可选 | SIO 推挽输出。 |
| `get_faults` | 可选 | 物理故障 API（`IOLINK_PHY_FAULT_*`）：DLL 按边沿上报映射事件；NULL 时诊断静默。 |

回调收到的实例只有一个来源。设备早期初始化（`init`）还没有 DLL 时钟绑定，因此直接传
`config->app->self`；`iolink_dll_init()` 安装时钟之后，主泵与数据 ISR 都从已验证的
`shared.c_clock.self_ref` 解引用同一个单元，不缓存副本，也没有第二个可漂移的指针。
驱动不得把这个参数当作自己的状态类型强转回去。

需要驱动状态时，板级适配器自己定义 `iolink_phy_api_t` 的成员，把应用实例映射回应用
组合对象，再通过驱动的类型化操作访问其中的驱动成员。驱动成员在组合对象里的偏移由
适配器决定，**不要求为 0**：`IOLINK_STATIC_ASSERT(offsetof(...) == 0U)` 只是
`examples/stm32g0_tiol112/` 这个特定组合的选择，不是所有应用的布局约束。

`*self_ref == NULL` 是声明允许的"无实例"值，此时回调收到 NULL，适配器必须按自己的
契约处理它，不能退回某个默认对象。

TX FRAME 的 PHY 若提供 `tx_busy()`，构建时设置 `IOLINK_PHY_FEATURE_TX_BUSY=1`；
该开关打开后初始化会拒绝缺少这个钩子的 PHY。

传输速率是编译期 `IOLINK_COM`，PHY 的 `init()`（或切到 SDCI 的 `set_mode()`）必须
据此配置 UART；没有运行期改速回调。
`IOLINK_BAUDRATE_COM1`、`COM2`、`COM3` 的枚举值分别是 0、1、2，对应 4.8、38.4 和
230.4 kbit/s；设备只支持一个，由 `IOLINK_COM`（1/2/3）在编译期选定。它们不是
波特率编号本身。

当 `detect_wakeup == NULL` 时，DLL 认为 PHY 自己管理线路状态，并直接从 SDCI 开始。
这对自行执行唤醒握手的收发器很重要。该行为完全由运行时根据 `detect_wakeup`
进行的推断决定，没有额外的编译期开关。

“所有应答只能由 ISR 发送”由 `iolink_stack_config_t::flags` 的
`IOLINK_STACK_FLAG_REQUIRE_ISR_TX` 打开运行期能力位 `IOLINK_CAP_REQUIRE_ISR_TX`；
缺少 `request_service()` 时初始化返回 `IOLINK_DEVICE_INIT_ERR_PHY`（见上表）。
构建期 `IOLINK_PHY_FEATURE_ISR_TX_ONLY` 只是该位的默认值。

## 3. 设备配置参考

### 3.1 `iolink_device_config_t`

| 字段 | 生命周期 / 契约 |
| --- | --- |
| `phy` | 指针，必须比上下文存活更久（内置虚拟/通用 PHY 用 `iolink_phy_virtual_get()` / `iolink_phy_generic_get()`，收发器由其板级适配器定义）。vtable 不携带上下文，回调首参是应用实例。为 NULL 时初始化返回 `IOLINK_DEVICE_INIT_ERR_NULL`。 |
| `stack` | 指针，必须比上下文存活更久；配置在初始化时读入上下文。为 NULL 时初始化返回 `IOLINK_DEVICE_INIT_ERR_NULL`。 |
| `app` | 应用 trait（`iolink_device_app_t`）：实例指针 + 时钟/日志/生命周期回调的唯一来源。保留指针，必须比上下文存活更久。为 NULL 时初始化返回 `IOLINK_DEVICE_INIT_ERR_APP`。 |
| `device_info` | 必填的身份来源，保留指针；为 NULL 时初始化返回 `IOLINK_DEVICE_INIT_ERR_DEVICE_INFO`（库不提供默认身份）。其中的 `application_tag` 只是身份字段，标签索引由 OD 表提供。参见 8.1 节的身份限制。 |
| `ds_flag_persist` | 仅在 `IOLINK_FEATURE_DATA_STORAGE=1` 时声明；`DS_UPLOAD_FLAG` 变化时调用，`self` 为 `app->self`。为 NULL 时标志只保存在 RAM。 |
| `log_level` | 初始化时的日志阈值；`IOLINK_LOG_LEVEL_SILENT` 表示静默。日志回调在 `app->log_write`；编译进 ISR 日志（`IOLINK_LOG_ENABLE_ISR=1`）时，初始化返回后汇点固定，再调用 `iolink_device_set_log()` 是空操作（数据 ISR 会读这些字段）；默认构建没有 ISR 读者，允许主上下文运行期改绑。 |
| `od` | 可选的设备专用参数入口（`include/iolinki/od.h`）：const 表 + get/set 后端，ISDU 与 Data Storage 共用。 |
| `workspace` | 可选的传输 scratch 工作区（`include/iolinki/workspace.h`）。NULL 表示使用上下文内嵌 fallback；`IOLINK_WORKSPACE_EMBEDDED=0` 时必须提供，否则初始化返回 `IOLINK_DEVICE_INIT_ERR_WORKSPACE`。 |

### 3.2 `iolink_stack_config_t`

| 字段 | 含义 |
| --- | --- |
| `m_seq_type` | 固定 M-sequence 类型，或用于可变 PD 的 `IOLINK_M_SEQ_TYPE_2_V`。 |
| `min_cycle_time` | 最小循环时间，单位 0.1 ms；在 DPP1 中按表 B.3 编码。 |
| `pd_in_len`, `pd_out_len` | 初始/声明的 PD 长度。 |
| `t_pd_us` | 上电后接受帧之前的延迟。 |
| `od_width` | OD octet 数（1/2/8/32），必须显式给出；0 返回 `IOLINK_DEVICE_INIT_ERR_OD_WIDTH`（库不按类型推导；需要 Table A.10 的默认值时用 `iolink_mseq_default_od_width()` 自己算）。 |
| `master_lost_cycles` | 判定 `master_lost` 前的丢失周期数；0 表示关闭该提示。 |
| `compat_flags` | `IOLINK_STACK_COMPAT_*` 兼容位，与构建期默认值按位或。 |
| `flags` | `IOLINK_STACK_FLAG_*`：`REQUIRE_ISR_TX`、`NO_SYSTEM_COMMAND`。 |
| `timing_enforce` | `IOLINK_STACK_TIMING_*`；`DEFAULT` 表示沿用构建档位默认值。 |
| `reserved` | 必须为 0。 |
| `event_min_appear_ms`, `event_min_repeat_ms` | 覆盖 A.6.4 的出现/重复窗口；0 表示沿用构建默认值。 |
| `idle_timeout_ms` | 静默链路诊断窗口（ms）；0（默认）关闭。关闭后 `IOLINK_TIMER_IDLE` 不装载，主泵在没有其它截止时间时才能真正返回 `IOLINK_PUMP_FOREVER`；开启后该 timer 每次同步都会重装，等于常驻周期唤醒，`idle_timeouts` 统计也只有开启时才有值。 |
| `fault_poll_ms` | PHY 故障位轮询上限间隔（ms）；0（默认）只在主泵已因其它原因运行时采样。`get_faults()` 是拉取接口，空闲期不采样会漏报瞬时边沿；显式设值等于用周期唤醒换取空闲期边沿统计。 |

`min_cycle_time` 按 0.1 ms 单位原样保存，只在构建 Direct Parameter Page 1 时按表 B.3
编码。`compat_flags` / `flags` / `timing_enforce` 是能力表的运行时部分：
`iolink_device_init()` 执行 `iolink_caps_resolve()` 时把它们与构建期默认值合并；
`event_min_appear_ms` / `event_min_repeat_ms` 同理覆盖 A.6.4 的构建期窗口，`0` 保持
构建默认值。

传输速率（COM1/2/3）不在这个结构里：它是编译期 `IOLINK_COM`（`config.h`），
与 `IOLINK_COM_HZ`、位时间和 PHY 的 UART 配置一起折叠。设备只支持一个 COM
（V1.1.5 §5.3.3）。

**M-Sequence 类型**（`m_seq_type`）：

- `IOLINK_M_SEQ_TYPE_0`：1 个 OD 八位组，无 PD。
- `IOLINK_M_SEQ_TYPE_1_1`：旧版交叠类型；V1.1.5 设备拒绝该类型（表 A.10 注 3），
  返回 `IOLINK_DEVICE_INIT_ERR_MSEQ_TYPE`。
- `IOLINK_M_SEQ_TYPE_1_2`：2 个 OD 八位组，无 PD。
- `IOLINK_M_SEQ_TYPE_1_V`：8 或 32 个 OD 八位组，无 PD。
- `IOLINK_M_SEQ_TYPE_2_1` / `2_2`：1 / 2 字节 PD-in + 1 个 OD。
- `IOLINK_M_SEQ_TYPE_2_3` / `2_4`：1 / 2 字节 PD-out + 1 个 OD。
- `IOLINK_M_SEQ_TYPE_2_5`：1 字节 PD-in + 1 字节 PD-out + 1 个 OD。
- `IOLINK_M_SEQ_TYPE_2_V`：可变 PD（0..32）+ 1/2/8/32 个 OD。

固定 PD/OD 布局在 `iolink_device_init()` 中强制检查；不匹配返回
`IOLINK_DEVICE_INIT_ERR_MSEQ_LAYOUT`。

初始化会用 `IOLINK_DEVICE_INIT_ERR_*` 拒绝非法组合（参见 `device.h`），包括
`phy`/`stack` 为 NULL（`IOLINK_DEVICE_INIT_ERR_NULL`）、`device_info` 为 NULL
（`IOLINK_DEVICE_INIT_ERR_DEVICE_INFO`）、`time_us` 为 NULL、平台临界区仍是 weak
默认实现、PD/OD 大小超过编译期缓冲区、固定布局不匹配、
`IOLINK_WORKSPACE_EMBEDDED=0` 但未提供工作区
（`IOLINK_DEVICE_INIT_ERR_WORKSPACE`）、应用对象字典表自检失败
（`IOLINK_DEVICE_INIT_ERR_OD`，见 4.6 节），以及能力位要求了 PHY 未提供的钩子
（`IOLINK_DEVICE_INIT_ERR_PHY`：`REQUIRE_ISR_TX` 缺少 `request_service()`；
`ISR`/`SMP` 档下具备 TX 能力却没有 `request_service()`；或 TX FRAME 构建设置
`IOLINK_PHY_FEATURE_TX_BUSY=1` 但 PHY 没有 `tx_busy()`）。
PHY `init` 失败也归到 `IOLINK_DEVICE_INIT_ERR_PHY`；驱动自己的错误码不会混进
这个枚举，需要用 `iolink_device_get_phy_error()` 读取（默认日志是静默的）。
该 getter 同时区分两种 `INIT_ERR_PHY`：非 0 表示驱动 `init` 真的失败了（重试
可能有意义），0 表示钩子/能力位这类永久配置错误（重试不会改变结果）。

`IOLINK_M_SEQ_TYPE_2_V` 是唯一允许 0…32 任意固定 PD 宽度的类型；宽度和所有
M-sequence 类型一样在初始化时确定，运行期不可改变。

### 3.3 初始化错误码

`iolink_device_init()` 的返回值枚举，以及 `iolink_device_pd_input_update()` 的运行期
结果码。块内由 `include/iolinki/device.h` 生成（`tools/gen_docs.py`），不手改；
数字与枚举取值的唯一出处是该头文件。

<!-- BEGIN GENERATED: device_error_codes (tools/gen_docs.py) -->
```c
typedef enum
{
    IOLINK_DEVICE_INIT_OK = 0,               /**< 初始化成功 */
    IOLINK_DEVICE_INIT_ERR_NULL = -1,        /**< ctx、config、phy 或 stack 为 NULL */
    IOLINK_DEVICE_INIT_ERR_MSEQ_TYPE = -2,   /**< m_seq_type 不是有效类型 */
    IOLINK_DEVICE_INIT_ERR_PD_IN_LEN = -3,   /**< pd_in_len 超出缓冲区 */
    IOLINK_DEVICE_INIT_ERR_PD_OUT_LEN = -4,  /**< pd_out_len 超出缓冲区 */
    IOLINK_DEVICE_INIT_ERR_OD_WIDTH = -5,    /**< od_width 不是 1/2/8/32 */
    IOLINK_DEVICE_INIT_ERR_OD_CAPACITY = -6, /**< od_width 超出 IOLINK_OD_MAX_SIZE */
    IOLINK_DEVICE_INIT_ERR_MSEQ_LAYOUT = -7, /**< PD/OD 长度与 M-sequence 类型不兼容 */
    IOLINK_DEVICE_INIT_ERR_TIME = -8,        /**< time_us 回调为 NULL */
    IOLINK_DEVICE_INIT_ERR_CRITICAL = -9,    /**< 平台临界区为弱默认实现 */
    IOLINK_DEVICE_INIT_ERR_PHY =
        -11, /**< PHY 能力组合不可满足（例如要求 ISR 发送却没有 `request_service`，
                  ISR/SMP 档有 TX 能力却没有 `request_service`，或构建承诺
                  `tx_busy` 却缺少该钩子），或 PHY `init` 失败
                  （原始驱动码见 iolink_device_get_phy_error()） */
    IOLINK_DEVICE_INIT_ERR_WORKSPACE = -12, /**< `IOLINK_WORKSPACE_EMBEDDED=0` 但没有提供工作区 */
    IOLINK_DEVICE_INIT_ERR_OD = -13,        /**< 应用对象字典表存在未定义/自相矛盾的配置 */
    IOLINK_DEVICE_INIT_ERR_APP = -14,       /**< 未提供应用 trait（`config->app == NULL`） */
    IOLINK_DEVICE_INIT_ERR_DEVICE_INFO =
        -15, /**< 未提供设备身份（`config->device_info == NULL`） */
    IOLINK_DEVICE_INIT_ERR_DEVICE_INFO_UNSUPPORTED =
        -16, /**< 设备身份含本构建不支持的字段：`IOLINK_FEATURE_ACCESS_LOCKS=0` 且
                  `device_info->access_locks != 0`（仅 `IOLINK_FEATURE_VALIDATE` 打开时检查，
                  因为该构建没有索引 0x000C，锁位无从修改） */
    IOLINK_DEVICE_INIT_ERR_PLAN =
        -17 /**< `IOLINK_REPLY_PLAN_SLOTS` 装不下该 M-sequence 配置的应答计划：
                 表被截断，部分状态没有应答计划（设备会停在 PREOPERATE） */
} iolink_device_init_result_t;

typedef enum
{
    IOLINK_DEVICE_PD_OK = 0,        /**< PD 输入已发布 */
    IOLINK_DEVICE_PD_ERR_MODE = -1, /**< 回调路径已生效（`IOLINK_CAP_PD_IN_CALLBACK`） */
    IOLINK_DEVICE_PD_ERR_LEN = -2,  /**< `len` 与配置的 PD-in 长度不一致 */
    IOLINK_DEVICE_PD_ERR_BUSY = -3, /**< 没有空闲 PD-in 缓冲区（已计入 `pd_in_skips`） */
    IOLINK_DEVICE_PD_ERR_ARG = -4,  /**< 防御性兜底：ctx 或 data 为 NULL（调用方违约，不属于契约）；
                                     也用于上下文未初始化或配置已被撤销 */
} iolink_device_pd_result_t;
```
<!-- END GENERATED -->

负值表示初始化被拒绝。`iolink_device_init()` 不返回任何运行期结果码：
PD 发布的失败由 `iolink_device_pd_input_update()` 返回的 `iolink_device_pd_result_t`
（`IOLINK_DEVICE_PD_ERR_*`）表达，见 4.2 节。
PHY `init` 回调的失败统一映射为 `IOLINK_DEVICE_INIT_ERR_PHY`，驱动自己的错误码用
`iolink_device_get_phy_error()` 读取，不会混进本枚举。

ISDU 附加错误码（`IOLINK_ISDU_ERROR_*`，例如 `IDX_NOTAVAIL` `0x11`、
`SUBINDEX_NOT_AVAIL` `0x12`、`WRITE_PROTECTED`/访问拒绝 `0x23`、
`FUNCTION_NOT_AVAIL` `0x35`）定义在 `include/iolinki/protocol.h`。

### 3.4 DLL 统计（裸 DLL 集成）

不经过设备层的裸 DLL 集成用 `iolink_dll_get_stats()` 取统计快照；设备层通过
`iolink_device_get_dll_stats()` 转发同一个结构。计数器的写入点散布在主泵与数据 ISR，
`IOLINK_STATS_MODE=SPLIT` 时两侧各保留一份并在读取时求和，`SHARED`（默认）时共用字段、
可能丢失一次并发更新（权威说明见 `include/iolinki/dll.h`）。

```c
void iolink_dll_get_stats(const iolink_dll_main_t* ctx, iolink_dll_stats_t* out_stats);
void iolink_device_get_dll_stats(const iolink_device_ctx_t* ctx, iolink_dll_stats_t* out_stats);
iolink_baudrate_t iolink_dll_get_baudrate(void);
```

`iolink_dll_get_baudrate()` 按编译期 `IOLINK_COM` 返回 `IOLINK_COM_BAUDRATE`，没有运行期
COM 切换，因此不接收上下文参数。

<!-- BEGIN GENERATED: dll_stats (tools/gen_docs.py) -->
| 字段 | 类型 | 含义 |
| :--- | :--- | :--- |
| `crc_errors` | `uint32_t` | 累计 CRC 错误数 |
| `timeout_errors` | `uint32_t` | 累计超时数 |
| `framing_errors` | `uint32_t` | 累计成帧错误数 |
| `timing_errors` | `uint32_t` | 累计定时违规次数 |
| `t_ren_violations` | `uint32_t` | T_REN 看门狗超时次数（Table 10 的唤醒接收使能，不是 t_A） |
| `t_cycle_violations` | `uint32_t` | t_cycle 违规次数 |
| `t_byte_violations` | `uint32_t` | 字节间定时违规次数 |
| `t_pd_violations` | `uint32_t` | t_pd 违规次数 |
| `invalid_frames` | `uint32_t` | 判为无效的已收帧：CRC 校验失败（与 `crc_errors` 同步自增）与 0x97 DeviceStartup 各计一次；校验和有效但类型非法转 STARTUP 的帧不计入。不是重传次数——库内没有重发路径 |
| `voltage_faults` | `uint32_t` | 累计电压故障数（走 get_faults() 时按故障边沿计数，走旧路径时按轮询周期计数） |
| `overtemp_faults` | `uint32_t` | 累计过温故障数（走 get_faults() 时按故障边沿计数，走旧路径时为 0） |
| `short_circuits` | `uint32_t` | 累计短路次数（走 get_faults() 时按故障边沿计数，走旧路径时按轮询周期计数） |
| `isr_tx_dropped` | `uint32_t` | 传输层无法发送的应答（主上下文与 ISR） |
| `idle_timeouts` | `uint32_t` | 1 s 空闲链路诊断（不是 t_A 超时） |
| `isr_od_overruns` | `uint32_t` | 已收齐的写请求被新 START 覆盖的次数（ISDU 引擎的 `req_overruns`） |
| `isr_plan_misses` | `uint32_t` | 未命中应答计划而被丢弃的合法帧 |
| `isr_eager_rejects` | `uint32_t` | ISR 早期拒绝的帧：校验失败的 ISDU 写，以及带 TX 能力的 PHY 上非 Type-0 形状的校验失败帧 |
| `isr_mailbox_drops` | `uint32_t` | 因帧邮箱满而丢弃的帧 |
| `isr_frames_consumed` | `uint32_t` | 由 ISR 完全处理、不再进入邮箱的帧 |
| `isr_frames_handoff` | `uint32_t` | 成功投递邮箱交给主泵的帧 |
| `t_pd_discards` | `uint32_t` | 在 t_PD 保护窗口内丢弃的邮箱帧 |
| `reply_plan_overflows` | `uint32_t` | 当前计划表中因槽位耗尽而未发布的条目数 |
| `pd_in_skips` | `uint32_t` | 全部 PD-in 缓冲区都被数据 ISR 租用时跳过的发布次数（回调与轮询路径共用该计数，下一周期重试） |
| `len_gate_rejects` | `uint32_t` | 因请求长度与当前配置不符被整帧丢弃的次数（RX FRAME 的请求长度门与 RX BYTE 的截断帧）。整帧丢弃发生在 ISDU 暂存之前，见下面两个样本字段 |
| `last_rx_len` | `uint32_t` | 最近一次被长度门拒绝的帧长度；没有拒绝时为 0 |
| `last_rx_expected_len` | `uint32_t` | 该帧按当前配置推导的期望长度 |
| `isdu_flowctrl_aborts` | `uint32_t` | ISDU 写因 FlowCTRL 缺口被中止的次数（Table 54 `ISDUError`/T15） |
| `pump_spins` | `uint32_t` | 抗自旋保险触发次数：主泵连续返回"有活"但待办指纹未变，被降级为 1 ms 的次数。非零说明存在"判据为真却推不动"的缺陷，与会话无关 |
<!-- END GENERATED -->

`invalid_frames` 不是重传计数：CRC 校验失败时它与 `crc_errors` 同步自增
（`src/dll_sm.c`），0x97 DeviceStartup 时也自增（`src/dll_frame.c` 的
`dll_protocol_error_to_startup()`）；校验和有效但类型非法转 STARTUP 的帧不计入。
库内没有重发路径。
`isr_eager_rejects` 与 `pd_in_skips` 原先只能从内部结构读取，现在随同一快照上报：
前者是 ISR 在组帧阶段就拒绝的帧，后者是 PD-in 缓冲区全被租用时跳过的发布次数。

`idle_timeouts` 只在 `stack.idle_timeout_ms != 0` 时增长：默认关闭时
`IOLINK_TIMER_IDLE` 不装载，没有 1 Hz 唤醒，也就没有空闲窗口可计。
`pump_spins` 是主泵调度的自检计数器：连续返回 `IOLINK_PUMP_NOW` 而待办指纹未变时，
`device_pump_spin_guard()` 把这一轮降级为 1 ms 并计数。它与会话（session）无关，
非零说明存在"判据为真却推不动"的真实缺陷，`iolink_device_process()` 的返回值语义见
4.1 节；不要把它当作正常的限速统计。

## 4. 设备公开 API

### 4.1 生命周期与泵

```c
int iolink_device_init(iolink_device_ctx_t* ctx, const iolink_device_config_t* config);
iolink_workspace_t* iolink_device_get_workspace(const iolink_device_ctx_t* ctx);
uint32_t iolink_device_process(iolink_device_ctx_t* ctx);
bool iolink_device_process_isr(iolink_device_ctx_t* ctx);
uint32_t iolink_device_service_lag(const iolink_device_ctx_t* ctx);
```

应由且仅由一个主上下文调用 `iolink_device_process()`。只能从 PHY 数据中断调用
`iolink_device_process_isr()`。同一上下文上并发运行这两个函数是不安全的。

#### `iolink_device_process()` 的返回值

返回值是**下一次必须调用本函数的相对毫秒数上限**，端口据此排空或睡眠，不要再自己
判断"这一轮有没有活"：

| 值 | 含义 | 端口该做什么 |
| --- | --- | --- |
| `IOLINK_PUMP_NOW`（`0`） | 还有可立即推进的工作（帧邮箱非空、ISDU 写请求已收齐未接管、一次性交接未消费、PD-out 新快照、复位请求、DS 待推进、事件/PULSE 已到期等） | 立刻再调一次，不睡眠 |
| `IOLINK_PUMP_FOREVER`（`0xFFFFFFFF`） | 没有工作，也没有软件截止时间 | 阻塞到外部唤醒（数据中断、PHY 唤醒/故障中断、Timer B 节拍）；端口也可以自行压到本地轮询上限 |
| 其他（`>= 1`） | 向上取整的相对毫秒，至少 1 | 最迟这个时间之后再调一次 |

返回值是**上限建议**而不是下限：提前唤醒并再次调用总是安全的，只是这一轮很可能又
返回同一个值。端口自行把 timeout 压到 `min(delay, poll)` 是允许的，不需要库配置项。

`IOLINK_PUMP_NOW` 与相对毫秒的判据同源（`src/pump_schedule.c`）：同一次聚合先
看"现在有没有活"，再由参与调度的截止时间求最小等待，避免出现"返回非零但实际有活"
的睡死缺陷。

**门控语义**：被 `t_PD` / `T_WU`（唤醒窗口）或 SIO 挡住时返回**该窗口的剩余时间**，
既不是 `IOLINK_PUMP_NOW`（会自旋）也不是 `IOLINK_PUMP_FOREVER`（会睡过窗口）；窗口
已经到期时报 `IOLINK_PUMP_NOW`。例外只有三处，它们确实没有可等的窗口：Timer B 未授权
（`phy->stack_timer_start` 存在但端口没有转发节拍）、上下文未初始化、SIO 档没有装载
`T_DSIO`；此时返回 `IOLINK_PUMP_FOREVER`，与"无工作且无截止时间"的稳态相同。

**截止时间聚合的纳入规则**：DLL 定时器中，`DEADLINE` 类（有到期动作：
`MASTER_LOST`/`IDLE`/`T_DSIO`/`T_FBD`/`T_BYTE`）参与；`t_PD`/`T_WU` 虽然属于
`WINDOW` 类也参与，因为它们会拦住邮箱推进。`t_REN`/`t_CYCLE`/`t_A` **不参与**（每帧
装载、无到期动作、不拦邮箱；纳入会让每个 MasterCycle 白醒一次）。事件/PULSE 截止
时间只在 ISDU 空闲时参与；`fault_poll_ms != 0` 时其上限也参与聚合。

抗自旋保险：主泵连续报 `IOLINK_PUMP_NOW` 而待办指纹未变时降级为 1 ms 并计入
`pump_spins`（见 3.4 节）。该计数非零说明存在"判据为真却推不动"的缺陷，与会话无关。

#### `iolink_device_process_isr()` 的返回值

`true` 表示本次进入产生了主上下文工作（帧完成、帧级长度拒绝、`rx_octet()` 错误、
Timer A 到期），端口应据此唤醒主泵任务（例如 `vTaskNotifyGiveFromISR()`）。纯 TX
八位组推进、空泵、只发送主泵暂存的应答、未初始化与初始化窗口内返回 `false`。它是
**唤醒提示**而不是"有积压"的判据：主泵是否还有活由 `iolink_device_process()` 回答。

#### 节奏契约与主泵饥饿

`iolink_device_process()` 按需调用，真正决定节奏的是它的返回值。ISDU 写段和计划命中
但执行失败（例如线路忙）的帧只由它搬运。合法帧的即时应答完全由数据 ISR 负责：
**计划未命中即丢弃并计 `isr_plan_misses`**，主泵不再接手合法帧。因此应用可以长时间阻塞
（EEPROM 写入、固件升级等），M-sequence 应答不受影响：

- 主站收到的是 ISR 按计划表给出的应答，不依赖主泵节奏；
- 计划未命中的合法帧被丢弃（主站按自己的重试机制重发），不会产生迟到应答；
- ISDU 写请求在数据 ISR 内按 FlowCTRL 位置去重累计：重发段只回 ACK、不消耗新位置，
  因此主站重发风暴不会耗尽缓冲。写入口有**两个请求槽**：主泵解析一条已发布的请求时，
  ISR 可以继续把下一条累计进另一个槽。只有两个槽都不可用（一条已发布未被接管、另一条
  正在被解析）时，新 START 才覆盖那条已发布的请求并计入 `isr_od_overruns`——被覆盖的
  请求不会被执行。

`iolink_device_service_lag()` 直接回答"主泵被饿住了多久"：ISR 累计服务的 MasterCycle
数（`i_isr_cycles_total`，自由计数）减去主泵已记账的周期数。稳态为 0；持续增长说明主泵
没拿到 CPU（被更高优先级任务或过长临界区挤掉）。此时线上应答仍然正确（由 ISR 负责），
但事件窗口、`master_lost` 判定与应用回调都会滞后。

排查主泵饥饿时读 `iolink_dll_get_stats()`：`isr_plan_misses`（合法帧计划未命中而被丢弃）、
`isr_mailbox_drops`（邮箱满）、`isr_od_overruns`（已收齐但未被接管的请求被新 START 覆盖）、
`t_pd_discards`（t_PD 窗口内丢弃的邮箱帧）、`reply_plan_overflows`（计划槽位耗尽）、
`pump_spins`（抗自旋保险）。`isr_plan_misses` 持续增长说明计划表缺少某种合法帧形状；
`isr_od_overruns` 持续增长说明主泵长时间未接管已收齐的请求（双槽只能吸收一条在途请求）。
`isr_frames_consumed`（由 ISR 完全处理、不再进入邮箱的帧，含按规范有意不应答的转换/复位帧）
与 `isr_frames_handoff`（成功交给主泵的帧）给出两类终局的数量，可用来核对"ISR 接管 / 交给主泵"
的比例；被丢弃的帧见上列的丢弃计数（坏 ISDU 写计入 `isr_eager_rejects`）。

`iolink_device_init()` 使用 `config.workspace`（可为 NULL，表示使用上下文内嵌的
ISDU/DS scratch）；把 scratch 放进 DTCM 或外部 RAM 时在配置里指向工作区即可，工作区
必须比上下文存活更久。`iolink_workspace_t` 只保存 ISDU 请求/载荷/应答/成帧 scratch，
编译进 Data Storage 时还包含 DS 序列化暂存区；它不保存长生命周期状态，因此不需要跨
事务存活。`IOLINK_WORKSPACE_DECLARE(name)` 声明一个静态实例。
`iolink_device_get_workspace()` 返回当前绑定的工作区，使用
内嵌 fallback 时返回 NULL。`IOLINK_WORKSPACE_EMBEDDED=0` 时没有
fallback，必须提供工作区，否则初始化返回 `IOLINK_DEVICE_INIT_ERR_WORKSPACE`。

### 4.2 过程数据

```c
iolink_device_pd_result_t iolink_device_pd_input_update(iolink_device_ctx_t* ctx,
                                                        const uint8_t* data, size_t len,
                                                        bool valid);
int iolink_device_pd_output_read(const iolink_device_ctx_t* ctx,
                                 uint8_t* data, size_t len);
```

`pd_input_update()` 发布设备到主站的数据。`valid` 决定 CKS 中的 PD-invalid 位。
PD 长度是初始化属性（`iolink_stack_config_t::pd_in_len`），运行期不可改变：
`len` 必须等于配置的 PD-in 长度，否则返回 `IOLINK_DEVICE_PD_ERR_LEN`（`TYPE_0` 没有
PD，长度为 0）。
返回值是 `iolink_device_pd_result_t`：`IOLINK_DEVICE_PD_OK`、`_ERR_ARG`（ctx/data 为
NULL）、`_ERR_MODE`（回调路径已生效）、`_ERR_LEN`、`_ERR_BUSY`（所有 PD-in 缓冲区
都被 ISR 占用，并计入 `pd_in_skips`）。检查顺序固定为
`_ERR_ARG` → `_ERR_MODE` → `_ERR_LEN` → `_ERR_BUSY`；`_ERR_ARG` 只是调用方违约时的
防御性兜底，不属于契约。

> **规范的宽度约束（V1.1.5 Table B.1 / A.14）**：DPP1 0x05/0x06 是只读字段，
> `TYPE_2_V` 的 n/k 也是设备配置属性，由 DPP1 在启动阶段通告。因此 PD 宽度在
> 初始化时确定，库不提供运行期改宽接口；需要不同宽度时在 `iolink_stack_config_t`
> 里给出并重新初始化。

两条 PD-in 路径在同一构建内共存，按 `on_pd_input` 是否为 NULL 在初始化时选择：非 NULL
时置位 `IOLINK_CAP_PD_IN_CALLBACK`，主泵每次运行时调用回调填充空闲缓冲区；为 NULL 时由
`iolink_device_pd_input_update()` 轮询发布。`iolink_device_init()` 不检查两条路径是否同时
提供，也不因混用而失败；回调路径生效后，轮询调用在运行期返回
`IOLINK_DEVICE_PD_ERR_MODE`，避免线上 PD 在回调输出与调用方数据之间跳变。
路径只由 `on_pd_input` 是否存在决定。

`pd_output_read()` 最多复制 `len` 字节，并返回实际复制的字节数；参数非法时返回负值。
PD-out 走 latest-wins：数据 ISR 对每个携带 PD-out 的 CRC/类型合法帧发布一份快照，
`iolink_device_process()` 每次运行时取走最新一代写入主上下文的 `pd_out`，因此应用看到的是
最新值，中间帧可被跳过；`on_pd_output` 与 `pd_output_read()` 读同一份快照。

### 4.3 应用回调

通过 `config.app` 指向的 `iolink_device_app_t` 注册；没有单独注册函数。所有回调都在
主上下文运行，绝不在 ISR 中运行。`iolink_app_t` 是应用在自己的翻译单元里定义的不完整
类型（`types.h` 只做前置声明），把别的指针赋给 `self` 需要显式强转，`void*` 时代的
静默传错因此变成编译期诊断。

| 回调 | 调用时机 |
| --- | --- |
| `on_startup(self)` | 进入 STARTUP。 |
| `on_preoperate(self)`, `on_operate(self)` | 进入对应状态。 |
| `on_reset(self, type)` | SystemCommand 0x80–0x83 请求复位；`type` 为 `IOLINK_RESET_DEVICE`、`IOLINK_RESET_APPLICATION`、`IOLINK_RESET_FACTORY` 或 `IOLINK_RESET_BACK_TO_BOX`。NULL = 不处理。 |
| `on_pd_input(self, data)` | 提供时（非 NULL），主泵每次在 OPERATE 运行时调用；填写一个 ISR 未占用的 PD-in 缓冲区（长度 = 配置的 `pd_in_len`），返回值作为 PD-valid 标志。未提供时改用 `iolink_device_pd_input_update()`。 |
| `on_pd_output(self, data)` | 主泵每次在 OPERATE 运行时调用，携带最新的主站输出数据（长度 = 配置的 `pd_out_len`）；`pd_out_len == 0` 时仍会调用，应用必须以配置长度判定有效字节数。 |
| `on_state_change(self, state)` | 当前 DLL 状态（电平式）：主上下文迁移立即投递，ISR 迁移在下一次 flush 投递；ISR 进入 STARTUP 的一次性指示会先交付，再交付当前状态；其余中间状态合并，稳态最终一致。 |
| `on_master_lost(self)`, `on_master_online(self)` | 主站静默提示的边沿。 |

所有回调的 `self` 参数就是 `iolink_device_app_t::self`。

`on_pd_output` 收到的是指向上下文内部的指针，不能保留。

### 4.4 复位与状态查询

```c
iolink_dll_state_t iolink_device_get_state(const iolink_device_ctx_t* ctx);
bool iolink_device_master_lost(const iolink_device_ctx_t* ctx);
uint32_t iolink_device_service_lag(const iolink_device_ctx_t* ctx);
iolink_phy_mode_t iolink_device_get_phy_mode(const iolink_device_ctx_t* ctx);
iolink_baudrate_t iolink_device_get_baudrate(const iolink_device_ctx_t* ctx);
iolink_m_seq_type_t iolink_device_get_m_seq_type(const iolink_device_ctx_t* ctx);
uint8_t iolink_device_get_pd_in_len(const iolink_device_ctx_t* ctx);
uint8_t iolink_device_get_pd_out_len(const iolink_device_ctx_t* ctx);
void iolink_device_get_dll_stats(const iolink_device_ctx_t* ctx,
                                 iolink_dll_stats_t* out_stats);
```

复位通过 `iolink_device_app_t::on_reset(self, type)` 投递，回调收到
`IOLINK_RESET_DEVICE`（System Command 0x80）、`IOLINK_RESET_APPLICATION`（0x81）、
`IOLINK_RESET_FACTORY`（0x82）或 `IOLINK_RESET_BACK_TO_BOX`（0x83）。0x82/0x83 与
0x80/0x81 一样由 `iolink_device_process()` 在 ISDU 应答生成之后投递一次，应用据此把
参数与 tag 恢复到出厂/交付默认值；库自身只处理 Data Storage 标志与诊断，不保存应用
参数。本栈不会自行复位 MCU。`master_lost` 只是给应用的提示，不会改变 DLL 状态。

`iolink_device_get_dll_stats()` 复制一份 `iolink_dll_stats_t` 快照。字段清单、类型与
含义见 3.4 节，本文件不重复；§4.1 中的计数只说明它们与 ISR 节流策略的对应关系。
`iolink_device_service_lag()` 与统计快照互补：前者是实时差值（主泵跟不跟得上），后者
是累计计数（哪些路径生效过），排查主泵饥饿时两者一起看。

### 4.5 能力位

```c
iolink_caps_t iolink_device_capabilities(const iolink_device_ctx_t* ctx);

const iolink_build_caps_t* iolink_caps_build(void);
iolink_caps_t iolink_caps_resolve(const iolink_phy_api_t* phy, const iolink_stack_config_t* stack,
                                  const iolink_device_app_t* app,
                                  const iolink_build_caps_t* build);
bool iolink_caps_has(iolink_caps_t caps, iolink_caps_t bit);
bool iolink_caps_built(const iolink_build_caps_t* caps, uint32_t mask);
```

能力表分两层：`iolink_build_caps_t`（`iolink_caps_build()`，`const` 位于 `.rodata`）
描述本镜像的编译结果——ISR RX/TX 粒度（`IOLINK_CAP_ISR_RX_*` / `_TX_*`）、并发/统计
档位、PD-in 缓冲数以及 `IOLINK_CAPB_*` 构建特性位；`iolink_caps_t` 是绑定 PHY 后解析
出的实例掩码（`IOLINK_CAP_*`）。应用通常只需要读：`iolink_device_capabilities()` 返回
本实例的能力位，`iolink_caps_build()` 返回构建档位。实例能力在 `iolink_device_init()`
内由 `iolink_caps_resolve()` 一次性解析，因此运行期不需要再逐项判断
`phy->xxx != NULL`。能力位**只在初始化时定义**：没有运行期覆盖接口，需要不同开关时在
`iolink_stack_config_t` 的 `compat_flags` / `flags` 里给出并重新初始化——应答计划表
以能力位为输入，初始化后不再重编译。四个 DeviceAccessLocks 位没有实例级裁剪入口
（本库实现了全部四个）；整组锁由编译期开关整体裁剪，见
[feature-trimming.md](feature-trimming.md#compile-time-switches-retained)。

实例位：`IOLINK_CAP_RX`、`_TX`、`_WAKEUP`、`_SIO_CQ`、`_TX_BUSY`、`_REQUEST_SERVICE`、
`_PHY_FAULTS`（由 PHY vtable 探测）、`_PD_IN_CALLBACK`、`_SYSTEM_COMMAND`、`_EVENTS`、
`_COMPAT_V10_OP`、`_COMPAT_T0_READ`、`_DS_LEGACY_SUB0`、`_REQUIRE_ISR_TX`，以及四个
DeviceAccessLocks 位 `_LOCK_PARAM`、`_LOCK_DS`、`_LOCK_LOCAL_PARAM`、`_LOCK_LOCAL_UI`
（合称 `IOLINK_CAP_LOCKS_ALL`；`IOLINK_FEATURE_ACCESS_LOCKS=0` 时一位也不置位，
见 [feature-trimming.md](feature-trimming.md#compile-time-switches-retained)）。`iolink_device_init()` 用 `IOLINK_DEVICE_INIT_ERR_PHY`
拒绝三种不一致组合：`IOLINK_CAP_REQUIRE_ISR_TX` 但 PHY 没有 `request_service()`；
`ISR`/`SMP` 档下 PHY 具备 TX 能力却没有 `request_service()`（主泵无法唤醒发送方）；
TX FRAME 构建在 `IOLINK_PHY_FEATURE_TX_BUSY=1` 下没有 `tx_busy()`。

应用需要做什么：按端口实际能力设置 `stack.flags` / `stack.compat_flags`，而不是
依赖已降级为兼容宏的编译期开关；如果端口要求“所有应答由 ISR 发送”，确保 PHY 提供
`request_service()`，否则初始化返回 `IOLINK_DEVICE_INIT_ERR_PHY`。

### 4.6 对象字典

```c
typedef struct {
    const iolink_od_entry_t* entries;
    size_t count;
} iolink_od_app_t;

typedef struct {
    const iolink_od_app_t* app;
    /* 指向设备唯一实例单元的引用；NULL = 缺失绑定，目标 NULL = 声明无实例 */
    iolink_app_t* const* self_ref;
} iolink_od_ctx_t;
```

参数只在对象字典里描述一次（索引/子索引、datatype codec、访问权限、写语义、
storage 标志、默认值与可选钩子），ISDU 分发、Data Storage 成员判定和 IODD 导出都从
这张表派生。标准对象（`0x0000-0x003F` 中除三个标签外的对象，以及厂商错误统计
`0x0040`）由内建 const 表提供；应用通过 `config.od` 绑定自己的 const 表。

应用需要做的是：用 `IOLINK_OD_STORAGE_SCALAR` / `IOLINK_OD_STORAGE_BOOL` /
`IOLINK_OD_STORAGE_BYTES` 绑定应用变量，或用 `IOLINK_OD_HANDLER_SCALAR` /
`IOLINK_OD_HANDLER_BYTES`
提供逐表项 `read`/`write` 函数（计算型对象）。表项只保存静态知识，运行期取值由
表项自己的后端完成，`iolink_od_ctx_t::self_ref` 解引用出的实例只传给钩子与 HANDLER 函数。索引归属按域
决定，分发顺序、标签例外与保留索引见 [6.1 节](#61-协议栈支持的标准对象)；
`iolink_od_find()` 实现同一规则，因此应用拥有的标签索引在应用表命中时优先于标准表。

表项是纯值语义，因此整张表可以保持 `const` 放在 ROM；每个应用表项只有一种值后端：
`STORAGE`（指向应用变量，零 shadow）或 `HANDLER`（逐表项 `read`/`write` 函数指针，
用于计算值）。STORAGE 标量按所指对象的宽度推导 U8/U16/U32，仅支持
`uint8_t`、`uint16_t`、`uint32_t`；BOOL 使用独立构造器，不由一字节宽度猜测。
HANDLER 标量显式传 datatype。五个构造器都显式传 `validate`/`on_change`，无钩子传
`NULL`。相关参数必须满足 C99 常量表达式约束，表可以静态初始化。

STORAGE 显式声明 RO/RW/WO 及合法的锁位组合；HANDLER 的 `access_policy` 只接受
`0U` 或 `IOLINK_OD_ACCESS_LOCK_PARAM`，读方向来自 `read`，STORE/VOLATILE 写方向来自
`write`，TRIGGER 写方向来自 `on_change`。TRIGGER 不绑定 write 后端，动作仅执行一次；
它的占位默认值不要求落在动作输入范围内。

`storage` 只有两个取值：`IOLINK_OD_STORAGE_VOLATILE`（不进 DS 集合）和
`IOLINK_OD_STORAGE_DS`（进入 DS 备份集）。库没有 NVM，写入成功后的落盘由表项的
`on_change` 钩子通知应用，格式与时机由应用决定（见 7.1 节）。

共享值核心检查请求子索引（不存在时返回 `IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL`，
`0x12`）；显式非零子索引表项匹配自身子索引，sub0 表项可声明 `max_subindex`。
标量线长不足回 `0x34`、超长回 `0x33`，OctetString 超过协议上限或真实容量回 `0x33`。
写入顺序固定为：线长/范围/
`validate` 钩子 → 语义动作 → `on_change` 钩子；`TRIGGER` 语义只执行 `on_change`，
值本身不保存。`on_change` 是提交后的通知，不能否决写入或回滚；`validate` 是唯一的
拒绝点。跳过 `validate`/`on_change` 的恢复入口是库内部接口，不能作为应用写入口；
DS 下载提交、DS 上传序列化与 DS 出厂复位走同一个共享值核心，但使用内部 DS 访问
模式：跳过主站方向判定，保留子索引、线长/范围/`validate`、后端写入与 `on_change`。
主站 ISDU 访问仍按有效方向判定。
字节串显式声明真实 `capacity`、协议最大长度 `block_len` 和 `uint8_t` 当前长度变量；
库只按长度复制原始字节，不添加 NUL。当前长度超界时显式失败，不截断、不更新长度。

**设备级本地访问**：使用 `iolink_device_od_read(&ctx, index, subindex, out, cap)` 和
`iolink_device_od_write(&ctx, index, subindex, data, len)`，返回 `iolink_result_t`。
读取与 `iolink_od_find()` 共用同一个解析点（`od_find_view()`），写入只查应用表。
两者的覆盖面有意不同：

- **读**覆盖应用值**与**标准内建对象（标识字符串、`0x000C`、`0x0020`、`0x0024`、
  `0x0025`、过程数据、`0x0040`、Direct Parameter 页）。内建对象由 ISDU 引擎同一个
  producer 投影，因此字节与对象级错误码（`0x11`/`0x12`/`0x23`/`0x30`/`0x33`）与
  主站读取一致；主站事务门控（DS 块上传/下载进行中的 `0x22`）只作用于主站请求，
  本地读取不受其影响。完整值放不下 `cap` 时返回 `IOLINK_RESULT_INVALID`，绝不
  返回截断值（DS 记录与索引表都按逻辑长度判定）。没有应用 OD 时标准内建对象
  仍可读。
- **写**只覆盖应用值。标准可写对象（`0x0002` SystemCommand、`0x0003` DataStorage、
  `0x000C` DeviceAccessLocks、`0x0001` DirectParameters_2）是**服务**而不是值，
  经各自的服务入口调用，因此写内建索引返回 `NOT_HANDLED`。

两张表都未命中返回 `IOLINK_RESULT_NOT_HANDLED`，初始化未成功或失败重初始化后返回
`IOLINK_RESULT_INVALID`。读成功时 `len` 为输出字节数，写成功时为 0。数据采用
IO-Link 线上格式，标量为大端。
本地写绕过主站 Parameter AccessLock 和块下载暂存，直接更新当前值，但仍执行方向、
范围、validate 和写副作用；它不自动触发协议上传请求或 NVM 保存。
调用方须在主上下文与主泵、DS 和其他本地操作串行化，不从 ISR 或 OD 回调重入。

**从设备取得 OD 视图**：`iolink_device_get_od_ctx(&ctx, &out)` 返回设备当前的应用表与
实例单元引用，调用方不必自行拼装 `app` 与 `self_ref`。它返回的不是副本：`out.app`
指向 `config.od`，`out.self_ref` 指向 `&config.app->self`。失败时 `*out` 被清零，
不会给出看似有效的半绑定对象：参数为 NULL 或初始化未成功（含失败的重初始化）返回
`IOLINK_RESULT_INVALID`，设备没有应用 OD（`config.od == NULL`）返回
`IOLINK_RESULT_NOT_HANDLED`；成功返回 0。

**必需绑定**：`iolink_isdu_init()` / `iolink_ds_init()` 接收指向实例单元的引用
（设备层传 `&config.app->self`），并在清空上下文后立即安装。`self_ref` 为 NULL 是
缺失：入口返回 `IOLINK_RESULT_INVALID` 且不改动已有状态；`*self_ref == NULL` 是声明
允许的无实例值，回调按各自契约收到 NULL。内部共享值入口在 `ctx->self_ref` 缺失或
`ctx` 为 NULL 时于任何写入、钩子调用之前返回 `IOLINK_RESULT_INVALID`；应用不自行构造
第二份设备 OD 状态，应使用设备级入口。

实例单元在初始化完成、数据 ISR 启动之前写入一次，此后应用与库都不再改写它；引用本身
必须覆盖整个使用期。`iolink_isdu_bind_od()` / `iolink_ds_bind_sources()` 只换表，
不重绑实例单元，因此两张来源不会各自漂移出不同的应用实例。

**初始化自检**：`IOLINK_FEATURE_VALIDATE`（默认 1）打开时，`iolink_device_init()`
在绑定子系统之前走一遍应用表，拒绝应用表项复用内建 handler、datatype/access/
semantics/backend 非法、storage 含未知位、`TRIGGER` 带 storage、`TRIGGER` 缺
`on_change`（STORAGE 与 HANDLER 后端都算）、可写字节串无
`block_len`、只读项带写钩子、范围/默认值矛盾（含范围上限超过 datatype 的 codec
上限）、STORAGE/HANDLER 后端缺指针、重复
index/subindex，以及应用表占用规范索引（标签除外）。命中返回
`IOLINK_DEVICE_INIT_ERR_OD`（-13）。检查在绑定任何子系统之前完成，因此错误在初始化
时暴露，而不是拖到第一次 ISDU 访问。检查按编译期优先、init 次之的层次执行：宏拒绝
可静态确认的枚举、权限、范围、默认值及容量矛盾；init 补充指针、callback 组合、
初始长度、重复表项及 DS 多子索引等冻结配置检查。表稳定后可以关闭本开关省下扫描和
对应 `.text`。请求方向、输入值、动态后端结果和字节串可变长度边界仍在运行期检查。

完整示例见 `examples/switching_sensor/switching_sensor_od.c`。

**出厂复位（0x82 / 0x83）**的结果分三段，各自由知道默认值的那一层完成：

| 表项 | 谁复位 | 用什么默认值 |
| --- | --- | --- |
| `STORAGE` + `IOLINK_OD_STORAGE_DS` | `iolink_ds_factory_reset()`（`data_storage.c`） | 标量 `scalar_default`，字节串 `block_default` |
| `STORAGE` + `IOLINK_OD_STORAGE_VOLATILE` | `iolink_od_reset_app()`（`od.c`） | 标量 `scalar_default`；字节串只把长度置 0 |
| `HANDLER` 后端 | `iolink_od_app_t::reset`（应用） | 只存在于应用实现里 |
| 内建处理器表项（`< 0x0040`） | ISDU 命令路径的复位步骤 | 见下：应用表无权占用这些索引，钩子碰不到 |

前两段都走统一写路径，因此每条被复位表项的 `on_change` 会触发一次（应用靠它落盘）。
但要注意两处的默认值处理并不相同：

- DS 集合（第一行）是主站可备份/恢复的参数集，字节串的默认内容由 `block_default` 给出，
  长度就是 `block_len`；复位前会先中止在途块传输（上传与下载都算），结束后重建
  `Data_Storage_Size` 与 `Parameter_Checksum`。
- `VOLATILE` 表项（第二行）的字节串只把长度置 0；这条路径不使用 `block_default`。
  非 NULL 的 `block_default` 仍须提供至少 `block_len` 个可读字节，供使用默认内容的
  其他路径读取。需要在此段恢复默认字节的应用在 `reset` 钩子里写。

两段在 `validate` 上**并不相同**，写应用钩子时必须分清：

- DS 集合走普通写路径（与主站写共用同一值访问核心），因此**会执行**应用自己的 `validate` 与
  `on_change`。把"默认值不合法"的判据只写在 `validate` 里，会让 0x82/0x83 意外
  回 `0x36`。
- `VOLATILE` 段走 `od_storage_write()`，**跳过** `validate`（默认值是构造期常量，
  不是主站送来的待审输入），只触发 `on_change`。

两段都仍然经过 datatype codec 的长度与范围检查，因此默认值越界的表项会让复位失败；
`IOLINK_FEATURE_VALIDATE` 开启时这种表在初始化自检阶段就会被
`OD_VALIDATE_ERR_DEFAULT_RANGE` 拒绝。

```c
static iolink_result_t app_od_reset(iolink_app_t* self, const iolink_od_app_t* app)
{
    /* 只剩 HANDLER 后端：库不知道它们的默认值。
     * VOLATILE 标量/字节串已由 iolink_od_reset_app() 处理；内建处理器表项由
     * ISDU 命令路径的复位步骤处理，应用表无权占用那些索引，钩子碰不到。 */
    ...
    return iolink_result_ok(0U);
}

static const iolink_od_app_t g_app_od = {
    .entries = g_entries, .count = ..., .reset = app_od_reset,
};
```

`reset` 钩子是**唯一能报告"库不知道默认值的那部分"失败**的位置：返回非零使 0x82/0x83
回否定应答 `0x36`（FUNCTION_TEMP_UNAVAIL；具体错误码只进设备侧日志，主站看到的恒为
`0x36`），并且后续的 `DS_UPLOAD_FLAG` 清除、诊断复位与 `on_reset` 通知都不执行。库侧
某条表项失败同样使命令失败。`on_reset` 则是提交后的通知，不能否决也不能报错。
`reset` 为 NULL 表示应用没有需要额外复位的表项。

跳过两类表项：`IOLINK_OD_WRITE_TRIGGER`（该语义是"值不保存、动作由 `on_change`
实现"，复位时写默认值会让工厂复位凭空执行一次动作）与不可写（`IOLINK_OD_ACCESS_RO`）
表项。`iolink_od_reset_app()` 这一趟**跳过**应用自己的 `validate` 钩子（与上面 DS 段的
口径不同），但 datatype codec 的长度与范围检查仍然生效，因此默认值越界的表项会让复位
失败——`IOLINK_FEATURE_VALIDATE` 开启时这种表在初始化自检阶段就会被
`OD_VALIDATE_ERR_DEFAULT_RANGE` 拒绝。

调用方（ISDU 命令分发与设备层复位接口）只负责按顺序编排：先
`iolink_ds_factory_reset()`，再 `iolink_od_reset_app()`。`IOLINK_FEATURE_DATA_STORAGE=0`
时省掉第一步，OD 一侧没有任何条件编译。

### 4.7 应用侧复位

主站路径（0x82/0x83）之外，应用也可以主动请求复位。`iolink_device_request_defaults()`
只**登记**动作，真正执行要等累计 `IOLINK_DEFERRED_CYCLES`（3）个被服务的
MasterCycle——这与 Back-to-box 同一套节拍，因为请求可能来自 `on_change`，那时 ISDU
应答还在传输途中，立刻改写会让主站读到半旧半新的参数集。

```c
/* 本地示教按钮：参数回到默认值，并请主站把当前参数集备份起来。 */
(void) iolink_device_request_defaults(&ctx, IOLINK_APP_RESET_AND_REQUEST_UPLOAD);
```

因为计数只在服务过的 MasterCycle 上推进，**链路没有主站时动作会一直待执行**。
"上电就该回到默认值"属于初始化逻辑，必须在 `iolink_device_init()` 前后直接写参数
（或用 `iolink_ds_factory_reset()`），不要走本接口。

动作范围见 `iolink_app_reset_action_t`：只复位值 / 复位并请求上传 / 复位并清标志与
诊断（后两者需要 Data Storage 引擎，`IOLINK_FEATURE_DATA_STORAGE=0` 时登记返回 `-1`
而不是静默成功）。重复请求覆盖前一个（同时只能有一组默认值）并重新计时。执行结果无处上报
（调用方已返回），失败会记日志并让设备停在"部分复位"状态；需要严格报告失败时走主站
路径或用 `iolink_ds_factory_reset()`。本接口不写参数 NVM；但
`DS_UPLOAD_FLAG` 变化时会调用 `ds_flag_persist` 钩子（若配置了），由应用决定是否把它
写进自己的 NVM。它也不停止通信，且 `IOLINK_APP_RESET_FULL` **不**复位
`DeviceAccessLocks`（Table 101 的 "Access locks = Default" 只属于 0x82/0x83）。

登记要求 `iolink_device_init()` 已经成功：未初始化的上下文返回 `-1`，因为没有任何东西
会执行登记的动作。

待执行动作**不额外唤醒主泵**（`pump_has_work()` 不为它报 `IOLINK_PUMP_NOW`）。
计数只在"服务了一个 MasterCycle"时推进，而那一定伴随一次主泵运行（ISR 交接
`i_isr_cycle_served`，或主上下文自己处理的帧），执行点就在同一次运行的末尾。
反过来在本接口里报"有活"会让没有主站时每个调度周期空转一次，而计数永远不前进。

## 5. 事件

### 5.1 事件引擎

```c
iolink_events_ctx_t* iolink_device_get_events_ctx(iolink_device_ctx_t* ctx);

void iolink_event_trigger(iolink_events_ctx_t* ctx, uint16_t code,
                          iolink_event_type_t type);
void iolink_event_clear(iolink_events_ctx_t* ctx, uint16_t code);
void iolink_events_process(iolink_events_ctx_t* ctx);
void iolink_events_reset(iolink_events_ctx_t* ctx);
bool iolink_events_pending(const iolink_events_ctx_t* ctx);
bool iolink_events_flag(const iolink_events_ctx_t* ctx);
bool iolink_events_pop(iolink_events_ctx_t* ctx, iolink_event_t* event);
bool iolink_events_peek(const iolink_events_ctx_t* ctx, iolink_event_t* event);
uint8_t iolink_events_get_all(iolink_events_ctx_t* ctx, iolink_event_t* out_events,
                              uint8_t max_count);
uint8_t iolink_events_memory_read(iolink_events_ctx_t* ctx, uint8_t addr);
void iolink_events_memory_write(iolink_events_ctx_t* ctx, uint8_t addr, uint8_t value);
```

写入口（`iolink_event_trigger`、`iolink_event_clear`、`iolink_events_process`、
`iolink_events_reset`、`iolink_events_memory_write`、`iolink_events_pop`、
`iolink_events_clear_diagnosis`）是主上下文专属：事件引擎只有一个写者，主上下文在
`i_in_isr` 置位时会被拒绝。只读入口分两类：`iolink_events_flag`、`iolink_events_pending`、
`iolink_events_memory_read`、`iolink_events_get_dropped_count` 可从任一侧读取（ISR 看到的是
双映像 + 发布索引保证的完整一代）；`iolink_events_peek` 与 `iolink_events_get_all` 读主
上下文独占的队列，只能在主上下文调用。ISR 侧的写只有两处：`iolink_events_reset_request()`
（登记复位，由 `iolink_dll_process()` 应用）与 `iolink_diag_pulse_isr()` 的单字节 one-shot。

`iolink_device_process()` 在主泵运行时且 ISDU 传输空闲时按需调用 `iolink_events_process()`，
因此正常集成无需自行调用。使用 `iolink_event_trigger()` 触发错误/警告，
使用 `iolink_event_clear()` 撤销；通知事件仅发送一次。事件引擎实现
出现/消失配对，在 `IOLINK_EVENT_MIN_APPEAR_MS`（默认 50 ms）内抑制
消失事件，并把同一事件代码的重复上报限制为 `IOLINK_EVENT_MIN_REPEAT_MS`
（默认 1000 ms）。这两个值只是构建默认值，可用
`iolink_stack_config_t::event_min_appear_ms` / `event_min_repeat_ms` 按实例覆盖
（0 表示沿用默认值）。

队列深度为 `IOLINK_EVENT_QUEUE_SIZE`（默认 4）；同时处于活动状态的错误/警告
代码由 `IOLINK_EVENT_PENDING_MAX`（默认 8）跟踪。诊断通道事件内存（表 58）由协议栈
自动处理；事件标志通过 CKS bit 7 暴露，并由主站写入 StatusCode 时清除。

标准化 EventCode 优先使用 `events.h` 中的 `IOLINK_EVENTCODE_*` 常量。
`IOLINK_EVENT_COMM_*` 以及 `0x1800-0x18FF` 属于厂商特定的设备事件，
不是编号相似的主站/端口事件。

### 5.2 诊断注册表

```c
bool iolink_diag_set_level(iolink_events_ctx_t* events, iolink_diag_src_t src, bool level);
void iolink_diag_pulse(iolink_events_ctx_t* events, iolink_diag_src_t src);
void iolink_diag_pulse_isr(iolink_events_ctx_t* events, iolink_diag_src_t src);
void iolink_diag_service(iolink_events_ctx_t* events, uint32_t now_ms);
void iolink_diag_raise_code(iolink_events_ctx_t* events, uint16_t code);
void iolink_diag_clear_code(iolink_events_ctx_t* events, uint16_t code);
uint8_t iolink_diag_device_status(iolink_events_ctx_t* events);
uint8_t iolink_diag_dds_snapshot(iolink_events_ctx_t* events,
                                 iolink_diag_dds_entry_t* out, uint8_t max);
```

EventCode、`0x0024` DeviceStatus 与 `0x0025` DetailedDeviceStatus 都从同一张 const
注册表派生，应用不需要也不应该另外维护一份状态：注册表提供规范 EventType 与表 D.1
首选 DeviceStatus，RAM 里只缓存来源事实（ISR one-shot、PULSE 最后发生时间、边沿
计数），条件生命周期仍由事件内存决定。`IOLINK_DIAG_SRC_PHY_*` 是电平源，用
`iolink_diag_set_level()` 在主泵运行时采样；`IOLINK_DIAG_SRC_COMM_*` 是脉冲源，用
`iolink_diag_pulse()` 报告，ISR 中只能用 `iolink_diag_pulse_isr()`（单字节写入），
再由 `iolink_diag_service()` 在主上下文消费（`iolink_dll_process()` 已经代劳，
应用无需自行调用）。应用自定义事件用
`iolink_diag_raise_code()` / `iolink_diag_clear_code()`，它们分别包装
`iolink_event_trigger()` / `iolink_event_clear()`。

应用需要做的是：接好 PHY 的 `get_faults()`（DLL 会按边沿送入电平源）或在应用层
直接调用上述函数；不要自己计算 DeviceStatus 或拼 DDS，直接读
`iolink_diag_device_status()` / `iolink_diag_dds_snapshot()`，它们与线上应答
`0x0024`/`0x0025` 完全一致。DeviceStatus 和 DDS 都不缓存：每次读取都从条件表重新
计算，因此 `iolink_device_process()` 不需要维护并行的状态镜像。
`IOLINK_FEATURE_EVENTS=0` 时整个模块消失：`0x0025` 回答索引不可用，`0x0024` 返回 0。
`0x1800-0x18FF` 的通信事件同样只是这批条件的投影，不是另一份状态。

## 6. ISDU、标准索引与应用 OD 参数

### 6.1 协议栈支持的标准对象

| 索引 | 对象 | 访问 |
| --- | --- | --- |
| `0x0000` | 直接参数页 1 | 读；第 1 页只读 |
| `0x0001` | 直接参数页 2 | 读/写，受参数锁约束 |
| `0x0002` | SystemCommand | 只写 |
| `0x0003` | Data Storage | 读/写；取决于特性开关 |
| `0x000C` | DeviceAccessLocks | 读/写 |
| `0x000D` | ProfileCharacteristic | 读；取决于 Profile 支持情况 |
| `0x0010-0x0017` | 厂商/产品/版本字符串 | 读；写请求会被拒绝 |
| `0x0018-0x001A` | 应用/功能/位置标签 | 由应用 OD 表以字节串表项提供；未声明时索引不可用 |
| `0x001B` | ProductURI | 读；未配置时为空 |
| `0x0020` | ErrorCount | 读 |
| `0x0024` | DeviceStatus | 读 |
| `0x0025` | DetailedDeviceStatus | 读；取决于事件特性 |
| `0x0028`, `0x0029` | ProcessDataInput/Output | 读 |
| `0x0040-0x00FE`, `0x0100+` | 设备/厂商特定 | 应用 OD 表优先，未声明时回落到内建标准表项 |

分发顺序（`src/isdu.c` 的 `handle_standard_commands()`）：先做 DS 访问权限检查，然后按索引域分流。

- 规范索引（`< 0x0040`）：内建标准表优先，应用表只在内建表未命中时才生效，因此
  应用表无法遮蔽 `0x0002`/`0x0024` 等对象。标签 `0x0018-0x001A` 是唯一例外：
  应用表命中时优先，标准表中没有这三个对象。
- 设备专用索引（`0x0040-0x00FE`、`0x0100+`）：应用 OD 表 `iolink_od_find_app()` 优先；
  未声明时回落到内建标准表（`0x0040` 错误统计），最后返回 `0x80 0x11`。因此
  `0x0040` 内置错误统计对象只有在应用表未接管时才可达。

`0x0004-0x000B` 和 `0x001C-0x001F` 为保留区间，`0x00FF` 也是保留值。标准表没有这些
对象；开启 `IOLINK_FEATURE_VALIDATE` 时应用表也不能声明 `< 0x0040` 的索引（标签
除外），因此它们返回 `0x80 0x11`。VendorID/DeviceID **不是** ISDU 对象；
它们位于 DPP1 的 `0x07-0x0B` 字节。

字符串应答按对象限制长度（通常为 64 字节，SerialNumber 为 16，ProductURI 为 100）。
未知索引返回 `0x80 0x11`（索引不可用）；对已知只读对象的写请求返回
`0x80 0x23`。

当 `IOLINK_FEATURE_DATA_STORAGE=0` 时，索引 `0x0003` 返回 `0x80 0x11`。
当 `IOLINK_FEATURE_EVENTS=0` 时，索引 `0x0025` 返回 `0x80 0x11`。

### 6.2 底层 ISDU 传输

以下接口用于测试和自定义传输；正常应用应使用设备层：

```c
int  iolink_isdu_init(iolink_isdu_ctx_t* ctx, iolink_app_t* const* od_self_ref);
void iolink_isdu_bind_workspace(iolink_isdu_ctx_t* ctx, iolink_workspace_t* ws);
void iolink_isdu_bind_od(iolink_isdu_ctx_t* ctx, const iolink_od_app_t* app);
void iolink_isdu_bind_caps(iolink_isdu_ctx_t* ctx, const iolink_caps_t* caps);
void iolink_isdu_process(iolink_isdu_ctx_t* ctx);
void iolink_isdu_od_write(iolink_isdu_ctx_t* ctx, uint8_t flowctrl,
                          const uint8_t* od, uint8_t od_len);
void iolink_isdu_od_read(iolink_isdu_ctx_t* ctx, uint8_t flowctrl,
                         uint8_t* od_out, uint8_t od_len);
uint8_t iolink_isdu_snapshot_response(const iolink_isdu_ctx_t* ctx, bool* busy,
                                      uint8_t* dst, size_t dst_size);
bool iolink_isdu_is_idle(const iolink_isdu_ctx_t* ctx); /* NULL -> false */
int iolink_isdu_get_response_byte(iolink_isdu_ctx_t* ctx, uint8_t* byte);
uint8_t iolink_isdu_direct_param_page1_octet(iolink_isdu_ctx_t* ctx, uint8_t addr);
void iolink_isdu_execute_system_command(iolink_isdu_ctx_t* ctx, uint8_t cmd);
```

直接使用引擎时需自行绑定工作区、应用 OD 表与能力位（设备层已在初始化时完成），
**实例单元只在 `iolink_isdu_init()` 安装一次**：`od_self_ref` 为 NULL 是缺失绑定，
初始化返回 `IOLINK_RESULT_INVALID` 且不改动上下文；`*od_self_ref == NULL` 是声明允许的
无实例值。`iolink_isdu_bind_od()` 只换表，不参与实例绑定。
未绑定能力位时按“全部能力可用”处理，未绑定工作区时使用内嵌 fallback
（`IOLINK_WORKSPACE_EMBEDDED=0` 时为未绑定状态）。
只要调用者保证复制过程相对数据中断是原子的，`iolink_isdu_snapshot_response()`
就是 ISR 安全的。`iolink_isdu_od_write()` 是数据 ISR 的写入口：只按 FlowCTRL 位置
去重累计，不校验 CHKPDU、不解析、不执行；收齐后把 `{len, sel, gen}` 发布到上下文内
的发布字，主泵 `iolink_isdu_process()` 在**锁外**认领该槽并完成 CHKPDU 校验、解析与
执行（两个请求槽因此允许下一条请求在主泵执行期间继续累计）。直接使用引擎的测试可以
在同一上下文依次调用两者，其余函数均在主上下文调用。

## 7. 参数、Data Storage 与持久化

### 7.1 应用持久化契约

库不拥有 NVM：没有存储后端接口、没有区域布局、没有 magic/version，也没有保存/加载
函数。参数只在对象字典里描述一次，写入成功后由表项钩子通知应用；编码格式、存储介质
和写入时机都由应用决定。完整约定与示例见 [STORAGE.md](STORAGE.md)。

写路径固定为：线长/范围/`validate` → 语义动作 →
`on_change` 通知。写路径的返回值使用 `iolink_result_t`
（`include/iolinki/result.h`）：

- `code == 0`：成功，`len` 为读取的字节数（写操作为 0）；
- `code < 0`：内部错误，不进入线上协议（`IOLINK_RESULT_NOT_HANDLED` /
  `INVALID` / `IO`）；
- `code > 0`：ISDU ErrorCode（如 0x33 值长度超长、0x34 值长度不足），由 ISDU 应答边界原样上送。

应用需要做的是：

1. 给需要落盘的参数加 `on_change`。`IOLINK_OD_WRITE_STORE` 的写入只改应用变量
   （`STORAGE` 后端零 shadow）或调用 `HANDLER` 的 `write`；钩子在值提交后收到通知，
   不能否决写入，需要拒绝时用 `validate`。
2. 在钩子里把已接受的 `data`/`len` 编码到自己的 NVM，或在钩子里排队延迟写入。
   `on_change` 只看到表项，不接收请求的子索引；需要区分数组元素时按
   `entry->subindex`/`max_subindex` 判断。保存失败只能由应用重试或标记，不会再改变
   已经发出的应答。
3. 在启动时用自己的持久化内容初始化参数变量（`iolink_device_init()` 之前或之后均可），
   再调用 `iolink_ds_refresh()` 让 `Data_Storage_Size`/`Parameter_Checksum` 反映恢复后
   的参数集。库不会读取 NVM，也不会在启动时恢复任何参数。
4. Data Storage 下载会逐条通过对象字典写回，因此每条记录都会触发对应表项的
   `on_change`。库不提供跨记录事务；需要原子性的应用应在钩子内合并或延迟落盘。
5. 出厂复位：`iolink_ds_factory_reset()` 只把 DS 集合中 `STORAGE` 后端表项恢复为
   表项默认值（统一写路径，会执行 `validate`/`on_change`），不写 NVM，也不处理
   非 DS 参数；`HANDLER` 表项保持当前值，应用在 `on_reset` 通知中恢复它们，
   并自行决定默认值是否落盘。

### 7.2 标签由应用提供

`0x0018`-`0x001A` 不是内建标准对象，而是由应用 OD 表提供的普通字节串参数；
`device_info.application_tag` 只是身份字段，未声明表项时该索引返回 `0x80 0x11`。
表项写法、`block_len`/`fixedLength`、`str_len` 语义与 DS 成员关系见
[STORAGE.md 第 3 节](STORAGE.md#3-三个可写标签-0x0018-0x001a)。

### 7.3 Data Storage

```c
iolink_ds_ctx_t* iolink_device_get_ds_ctx(iolink_device_ctx_t* ctx);

int  iolink_ds_init(iolink_ds_ctx_t* ctx, iolink_app_t* const* self_ref);
void iolink_ds_bind_workspace(iolink_ds_ctx_t* ctx, iolink_workspace_t* ws);
void iolink_ds_bind_sources(iolink_ds_ctx_t* ctx, const iolink_od_app_t* app);
void iolink_ds_process(iolink_ds_ctx_t* ctx);
void iolink_ds_check(iolink_ds_ctx_t* ctx, uint32_t master_checksum);
int  iolink_ds_abort(iolink_ds_ctx_t* ctx);
int  iolink_ds_handle_param_command(iolink_ds_ctx_t* ctx, uint8_t cmd,
                                    uint16_t access_locks);
int  iolink_ds_handle_ds_command(iolink_ds_ctx_t* ctx, uint8_t command,
                                 uint16_t access_locks);
int  iolink_ds_serialize(iolink_ds_ctx_t* ctx, uint8_t* out, size_t cap);
void iolink_ds_refresh(iolink_ds_ctx_t* ctx);
int  iolink_ds_build_image(iolink_ds_ctx_t* ctx);
int  iolink_ds_apply_image(iolink_ds_ctx_t* ctx, const uint8_t* data, size_t len);
iolink_result_t iolink_ds_stage_param(iolink_ds_ctx_t* ctx, uint16_t index,
                                      uint8_t subindex, const uint8_t* data, size_t len);
const uint8_t* iolink_ds_get_image(iolink_ds_ctx_t* ctx, size_t* out_len);
uint32_t iolink_ds_calc_checksum(const uint8_t* data, size_t len);
int  iolink_ds_factory_reset(iolink_ds_ctx_t* ctx);
bool iolink_ds_downloading(const iolink_ds_ctx_t* ctx);
uint8_t iolink_ds_state_property(const iolink_ds_ctx_t* ctx);
uint32_t iolink_ds_size(const iolink_ds_ctx_t* ctx);
uint32_t iolink_ds_checksum(const iolink_ds_ctx_t* ctx);
size_t iolink_ds_param_count(const iolink_ds_ctx_t* ctx);
const iolink_od_entry_t* iolink_ds_param_entry(const iolink_ds_ctx_t* ctx, size_t i);
void iolink_ds_request_upload(iolink_ds_ctx_t* ctx);
void iolink_ds_clear_upload(iolink_ds_ctx_t* ctx);
```

当 `IOLINK_FEATURE_DATA_STORAGE=1` 时，`iolink_device_init()` 初始化 DS 上下文、绑定
`config.workspace`、绑定 `config.od` 并把 `config.ds_flag_persist` 接到 DS 标志钩子，
然后按当前参数集刷新 `Data_Storage_Size`/`Parameter_Checksum`。DS 上下文是纯 RAM
状态：`iolink_ds_init()` 接收实例单元引用（设备层传 `&config.app->self`）并在清空
上下文后立即安装，直接使用 `iolink_dll_*` 时也不需要提供任何存储后端。

DS 是对象字典的投影：参数集合就是标准表与应用表中 `storage` 含
`IOLINK_OD_STORAGE_DS` 的表项，顺序固定为标准表在前、应用表按表序（设备层自动调用
`iolink_ds_bind_sources(ctx, config.od)`；实例单元已由 `iolink_ds_init()` 安装）。
值全部来自表项后端，DS 上下文不保存参数副本，也不写 NVM。

- **上传**：`iolink_ds_serialize()` 按记录流式序列化当前参数集，可直接写入 ISDU
  应答缓冲；上传内容与 `Parameter_Checksum` 都从当前值实时生成，不存在独立保存的
  DS 镜像。
- **下载**：块下载期间写请求由 `iolink_ds_stage_param()` 暂存；`ParamDownloadEnd`
  先对整份镜像做无副作用预校验（记录结构、线长、范围、表项 `validate`），全部通过
  后才逐条写回后端，每条记录触发该表项的 `on_change`。
  预校验失败时不会写入任何参数；逐条写回阶段仍可能因后端写入失败而中断，此时前缀
  记录已经生效，库不提供跨参数事务；`on_change` 只是提交后通知，不参与失败判定。
  未知索引会被跳过，以便替换设备缺少已备份参数时仍能恢复。
- **`DS_UPLOAD_FLAG`**：只保存在 RAM，置位/清除时机与启动恢复的完整契约见
  [STORAGE.md 第 5 节](STORAGE.md#5-ds_upload_flag-持久化钩子)。
- **访问锁**：`IOLINK_LOCK_DS`（DeviceAccessLocks 位 1）下的 `State_Property`、
  `DS_Command` 与 `DS_UPLOAD_REQ` 行为见
  [STORAGE.md §4.4](STORAGE.md#44-访问锁下的-ds-行为)。
- **出厂复位**：`iolink_ds_factory_reset()` 只恢复 DS 集合中的 `STORAGE` 表项。
  它先中止在途块传输（上传与下载都算），再经统一写路径写入默认值，因此每条表项的
  `validate` 与 `on_change` 都会执行；结束后按与上报/上传同源的序列化重建
  `Data_Storage_Size` 与 `Parameter_Checksum`，参数集放不进镜像时返回负值而不发布
  校验和。`HANDLER` 表项由应用 `on_reset` 恢复。

DS 映像不是常驻状态：上下文只持有指向暂存缓冲的指针（
`iolink_workspace_t::ds_stage`，或内嵌 fallback）。上传和 `Parameter_Checksum` 读取
走流式路径 `iolink_ds_serialize()`（`out == NULL` 时只统计长度与校验和）；
`iolink_ds_refresh()` 只刷新 `Data_Storage_Size`/`Parameter_Checksum` 而不物化镜像。
完整暂存缓冲只用于下载和 `iolink_ds_build_image()`。

序列化记录格式为：

```
[Index:2 大端][Subindex:1][Length:1][Data:Length]
```

`IOLINK_DS_IMAGE_MAX`（默认 256）限制一次序列化的大小；长度上限取表项的 `block_len`。
`iolink_device_process()` 在主泵运行时且 ISDU 空闲时按需调用 `iolink_ds_process()`；
`iolink_ds_downloading()` 暴露下载暂存状态。`DS_UPLOAD_FLAG`/`State_Property` 以及
`DS_UPLOAD_REQ` 通知用于告知主站：本地参数已变化，应进行备份。
`iolink_ds_check()` 需要主站提供的校验和，协议栈无法自行获取，因此必须由应用在主站
比较之后调用（或由主站侧集成驱动提供），库不会替它决定何时检查。

## 8. 当前限制与注意事项

### 8.1 设备身份按上下文绑定

每个上下文的 API 为：

```c
int iolink_device_info_ctx_init(iolink_device_info_ctx_t* ctx,
                                const iolink_device_info_t* configured);
const iolink_device_info_t* iolink_device_info_ctx_get(
    const iolink_device_info_ctx_t* ctx);
int iolink_device_info_ctx_set_application_tag(iolink_device_info_ctx_t* ctx,
                                               const char* tag, uint8_t len);
uint16_t iolink_device_info_ctx_get_access_locks(
    const iolink_device_info_ctx_t* ctx);
void iolink_device_info_ctx_set_access_locks(iolink_device_info_ctx_t* ctx,
                                             uint16_t locks);
```

身份与参数全部按上下文绑定，没有进程级全局状态：

- `config.device_info` 提供静态身份，`iolink_device_init()` 把它绑定到
  `ctx->device_info`；`0x0010+` 与 DPP1 从该上下文读取。**没有默认身份**：
  `config.device_info` 为 NULL 时初始化返回 `IOLINK_DEVICE_INIT_ERR_DEVICE_INFO`，
  `iolink_device_info_ctx_init()` 也拒绝 NULL 并返回负值。
- 运行时访问锁用 `iolink_device_info_ctx_set_access_locks()` / `_get_access_locks()`
  操作 `ctx->device_info`；ISDU 的参数锁检查读取同一个上下文。
- 可写参数（含三个标签）通过 `config.od` 的应用对象字典访问，ISDU 在初始化时绑定
  该表；库没有独立的参数上下文。
- 同一进程中的多个设备上下文各自独立，互不共享身份、访问锁或参数。

`iolink_device_info_ctx_set_application_tag()` 只更新身份上下文中的
`application_tag` 字段；`0x0018` 的读写由 OD 表项决定，两者互不联动。

### 8.2 `time_us` 与平台时间源

`iolink_device_app_t::time_us` 在 `iolink_device_init()` 中绑定到 DLL 和事件
上下文。该回调为必需项：`config.app` 为 NULL 返回 `IOLINK_DEVICE_INIT_ERR_APP`，
`app->time_us` 为 NULL 返回 `IOLINK_DEVICE_INIT_ERR_TIME`。绑定后，主循环、
数据 ISR 和事件引擎都使用该回调，核心不再调用平台时间函数。直接使用
`iolink_dll_*` 时，完整时钟描述符由 `iolink_dll_init()` 的第四个参数一次安装到
`ctx->shared.c_clock`，没有事后绑定步骤；事件引擎的 `ctx->clock` 指向同一个实例
（设备层就是这么做的），也可以指向独立时钟（`NULL` 读作时间 0，此时事件计时不
推进）。时间源必须在上下文生命周期内保持单调。

### 8.3 上下文绑定

`iolink_device_init()` 会把 `config.device_info` 和 `config.od` 绑定到 ISDU；
直接使用底层 `iolink_isdu_*` API 时，调用方需要自行设置 `isdu.device_info`、
`isdu.od`、`isdu.ds_ctx` 和 `isdu.direct_param_page2`。未绑定时的行为：身份索引
（`0x000D` 与 `0x0010-0x001B`）返回 `IDX_NOT_AVAIL`；DPP1 与 DPP2 返回
`IDX_NOT_AVAIL`（不会退回臆造的页内容）；应用参数与标签按空表处理（索引返回
`0x80 0x11`）；访问锁按空上下文处理（读为 0，写被忽略）；`0x0020`/`0x0024`/`0x0028`/
`0x0029` 不依赖身份，仍然可用。

### 8.4 回调与缓冲区生命周期

除非契约明确说明，回调不得保留指向协议栈内部缓冲区的指针（`rx_frame` 的有效期到下一次
调用；OD 表数组和 `config` 必须保持存活）。应用回调和 OD 后端在主上下文
运行；不要阻塞，也不要递归回调同一上下文。

### 8.5 线程安全与重配置

每个上下文只有一个主上下文调用者：数据 ISR（`iolink_device_process_isr`）可以抢占
该调用者，但其他线程或任务不得进入 API。库不获取应用线程锁；它唯一使用的互斥是
CPU 级的 `iolink_critical_*`（IRQ 屏蔽）。也不要用自己的锁包裹入口：临界区粒度由
库自己掌握。多个设备实例通过为每个实例使用独立的 `iolink_device_ctx_t` 来实现，
各自拥有自己的主上下文调用者和数据 ISR。

初始化与重配置入口改写数据 ISR 正在读的指针或表，因此都要求主上下文调用、数据
泵静止：`iolink_dll_init()`、`iolink_dll_publish_reply_plans()` 与
`iolink_isdu_bind_workspace()` 只能在使能数据中断之前，或端口已经停止数据泵之后
调用。运行期能判定的误调会显式失败：
`iolink_dll_publish_reply_plans()` 在数据 ISR 内调用时返回
`IOLINK_DLL_PUBLISH_ERR_ISR`（`iolink_dll_publish_result_t`），
`iolink_isdu_bind_workspace()` 在数据 ISR 内直接拒绝并记录，两者都不改动已有状态。
`iolink_dll_init()` 没有这个判定：`shared.i_in_isr` 就在它清零的上下文里，误从数据
ISR 调用会直接破坏正在运行的泵。

### 8.6 关闭的特性

特性裁剪会同时移除公开声明和实现。调用已关闭的 API 会在编译/链接阶段失败。
无法移除的线上可见对象则返回否定应答（特性关闭时 `0x0003` 和 `0x0025` 返回
`0x80 0x11`）。

## 9. 构建期裁剪

编译期开关、默认值、CMake 选项、容量宏和运行期能力的解析来源只在
[feature-trimming.md](feature-trimming.md) 维护。传输粒度由 `IOLINK_ISR_RX_MODE` /
`IOLINK_ISR_TX_MODE` 选择（默认 `BYTE`，DMA/整帧 PHY 用 `FRAME`）；PHY 源文件可以用
`_Static_assert` 检查所需的模式组合。协议兼容开关 `IOLINK_COMPAT_V10_STARTUP_OPERATE`、
`IOLINK_COMPAT_TYPE0_PAGE_READ_OPERATE` 和 `IOLINK_DS_LEGACY_IMAGE_SUB0` 只是
`iolink_stack_config_t::compat_flags` 对应运行期位的构建期默认值。

## 10. 集成检查清单

1. 在 `config.app->time_us` 中提供单调、ISR 安全的微秒时钟，并实现可嵌套的
   token 形式临界区 `iolink_critical_enter/exit()`（或用宏接管）；初始化会拒绝 weak
   默认临界区。
2. 为选定的 BYTE/FRAME 模式实现 PHY 回调，包括 `int_active` 和
   `request_service`。
3. 保证 `config`、PHY 状态和所有回调数据在上下文生命周期内有效。
4. 在 `config.device_info` 中提供静态身份；它是必填项，缺失时初始化失败（库不提供默认身份）。
5. 调用 `iolink_device_init()`，然后按 `iolink_device_process()` 的返回值驱动主循环
   （`IOLINK_PUMP_NOW` 立刻再调，其余值决定等待上限），并从数据中断调用
   `iolink_device_process_isr()`；它的返回值决定是否唤醒主泵任务。
6. 选择一种 PD-in 来源：提供 `on_pd_input` 回调，或调用
   `iolink_device_pd_input_update()`。`iolink_device_init()` 不检查是否混用；回调路径
   一旦生效，轮询调用在运行期返回 `IOLINK_DEVICE_PD_ERR_MODE`。
7. 为需要跨复位保留的参数加 `on_change`，由应用编码并写入自己的 NVM；启动时把
   保存的值恢复进应用变量并调用 `iolink_ds_refresh()`。`IOLINK_WORKSPACE_EMBEDDED=0`
   时还要提供 `iolink_workspace_t`。
8. 在 `IOLINK_FEATURE_DATA_STORAGE=1` 时按需提供 `config.ds_flag_persist`，并自己
   保存/恢复 `DS_UPLOAD_FLAG`（为 NULL 表示仅 RAM）。
9. 通过 `config.od`（一行表项 + 后端）添加设备专用参数；需要标签时用
   `IOLINK_OD_STORAGE_BYTES` 声明 `0x0018-0x001A`。
10. 使用真实主站验证时序、唤醒/SIO 行为和故障映射。

## 11. 其他公开头文件与适配器

正常应用使用 `device.h` 及上文列出的特性头文件。下表是 `include/iolinki/` 公开头文件的
函数清单，由 `tools/gen_docs.py` 从各头文件生成，不手改；签名与参数语义以头文件注释为准，
应用层 API 的函数签名与错误码在本文 §4 与 §3.3/3.4 给出；§11 只保留集成所需的接线说明。

<!-- BEGIN GENERATED: public_api (tools/gen_docs.py) -->
| 头文件 | 公开函数 | 说明 |
| :--- | :--- | :--- |
| `include/iolinki/capability.h` | `iolink_caps_build()` | 取本镜像的构建档位（单例，只读）。 |
| `include/iolinki/capability.h` | `iolink_caps_resolve()` | 解析一个设备实例的能力位。 |
| `include/iolinki/capability.h` | `iolink_caps_has()` | 测试能力位是否置位。 |
| `include/iolinki/capability.h` | `iolink_caps_built()` | 测试构建特性位是否置位。 |
| `include/iolinki/crc.h` | `iolink_checksum6()` | 计算 IO-Link 报文校验和（A.1.6）。 |
| `include/iolinki/crc.h` | `iolink_checksum6_from_acc()` | 将已 XOR 累积的 A.1.6 种子压缩为 6 位校验和。 |
| `include/iolinki/data_storage.h` | `iolink_ds_apply_access_locks()` | 记录当前 DeviceAccessLocks，并收敛待发布的上传请求事件。 |
| `include/iolinki/data_storage.h` | `iolink_ds_init()` | 初始化数据存储引擎，并安装必需的实例单元引用。 |
| `include/iolinki/data_storage.h` | `iolink_ds_bind_workspace()` | 绑定外部工作区。 |
| `include/iolinki/data_storage.h` | `iolink_ds_serialize()` | 流式序列化当前 DS 参数集。 |
| `include/iolinki/data_storage.h` | `iolink_ds_refresh()` | 重新计算当前参数集的长度与校验和（不保存镜像）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_bind_sources()` | 绑定 DS 的参数来源表。 |
| `include/iolinki/data_storage.h` | `iolink_ds_calc_checksum()` | 计算参数块的标准 32 位校验和（Fletcher-32） |
| `include/iolinki/data_storage.h` | `iolink_ds_process()` | 处理数据存储引擎逻辑 |
| `include/iolinki/data_storage.h` | `iolink_ds_check()` | 触发与主站的 DS 一致性检查 |
| `include/iolinki/data_storage.h` | `iolink_ds_abort()` | 中止任何进行中的 DS 上传/下载并返回空闲状态。 |
| `include/iolinki/data_storage.h` | `iolink_ds_handle_param_command()` | 处理 Table B.9 SystemCommand 的 Param* 编码。 |
| `include/iolinki/data_storage.h` | `iolink_ds_handle_ds_command()` | 处理 DataStorageIndex DS_Command（Table B.10 subindex 01）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_downloading()` | 当前是否有块参数下载正在缓冲写入。 |
| `include/iolinki/data_storage.h` | `iolink_ds_stage_param()` | 将参数写入暂存到下载缓冲区（10.3.2）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_build_image()` | 将设备中由 DS 支持的参数序列化到映像缓冲区。 |
| `include/iolinki/data_storage.h` | `iolink_ds_apply_image()` | 应用从主站接收的参数映像（恢复）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_get_image()` | 获取当前序列化的参数映像（按需构建）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_factory_reset()` | 把 DS 集合中由库管理默认值的表项恢复为表项默认值（仅 RAM）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_state_property()` | 读取 State_Property 八位组（Table B.10 subindex 02）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_size()` | 读取 Data_Storage_Size 值（Table B.10 subindex 03）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_checksum()` | 读取 Parameter_Checksum 值（Table B.10 subindex 04）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_param_count()` | DS 集合中的表项数量。 |
| `include/iolinki/data_storage.h` | `iolink_ds_param_entry()` | 取 DS 集合中第 i 个表项，物化到 out。 |
| `include/iolinki/data_storage.h` | `iolink_ds_request_upload()` | 发起数据存储上传请求（置位 DS_UPLOAD_FLAG，10.4.2）。 |
| `include/iolinki/data_storage.h` | `iolink_ds_clear_upload()` | 清除待处理的数据存储上传请求（DS_UPLOAD_FLAG = false）。 |
| `include/iolinki/device.h` | `iolink_device_init()` | 根据配置初始化设备上下文。 |
| `include/iolinki/device.h` | `iolink_device_get_workspace()` | 返回设备当前绑定的工作区。 |
| `include/iolinki/device.h` | `iolink_device_get_phy_error()` | 返回最近一次 `iolink_device_init()` 中 PHY `init` 回调的原始错误码。 |
| `include/iolinki/device.h` | `iolink_device_process()` | 运行设备状态机的一次迭代。 |
| `include/iolinki/device.h` | `iolink_device_process_isr()` | 数据 ISR 的一次进入。 |
| `include/iolinki/device.h` | `iolink_device_process_isr_timeout()` | Timer A（t_A 应答超时）中断的 ISR 侧入口。 |
| `include/iolinki/device.h` | `iolink_device_pd_input_update()` | 更新输入过程数据（设备 -> 主站）。 |
| `include/iolinki/device.h` | `iolink_device_capabilities()` | 取本实例的能力位。 |
| `include/iolinki/device.h` | `iolink_device_pd_output_read()` | 读取最新的输出过程数据（主站 -> 设备）。 |
| `include/iolinki/device.h` | `iolink_device_get_events_ctx()` | 获取事件处理上下文。 |
| `include/iolinki/device.h` | `iolink_device_get_ds_ctx()` | 获取数据存储上下文。 |
| `include/iolinki/device.h` | `iolink_device_get_od_ctx()` | 取得完整的对象字典值访问视图。 |
| `include/iolinki/device.h` | `iolink_device_od_read()` | 读取一个 OD 对象的值（设备级入口）。 |
| `include/iolinki/device.h` | `iolink_device_od_write()` | 写入一个应用 OD 参数的值（设备级入口）。 |
| `include/iolinki/device.h` | `iolink_device_get_state()` | 获取当前 DLL 状态。 |
| `include/iolinki/device.h` | `iolink_device_master_lost()` | 主站是否已静默达到配置的周期数。 |
| `include/iolinki/device.h` | `iolink_device_service_lag()` | 主泵被饿住了多少个 MasterCycle。 |
| `include/iolinki/device.h` | `iolink_device_request_defaults()` | 由应用主动请求把设备恢复到默认值（延迟执行）。 |
| `include/iolinki/device.h` | `iolink_device_get_phy_mode()` | 获取当前 PHY 通信模式。 |
| `include/iolinki/device.h` | `iolink_device_get_baudrate()` | 获取当前通信波特率。 |
| `include/iolinki/device.h` | `iolink_device_get_dll_stats()` | 复制 DLL 统计计数器。 |
| `include/iolinki/device.h` | `iolink_device_get_m_seq_type()` | 获取协商后的 M-sequence 类型。 |
| `include/iolinki/device.h` | `iolink_device_get_pd_in_len()` | 获取输入过程数据长度。 |
| `include/iolinki/device.h` | `iolink_device_get_pd_out_len()` | 获取输出过程数据长度。 |
| `include/iolinki/device_info.h` | `iolink_device_info_ctx_init()` | 初始化设备信息上下文。 |
| `include/iolinki/device_info.h` | `iolink_device_info_ctx_get()` | 从上下文获取有效的设备身份。 |
| `include/iolinki/device_info.h` | `iolink_device_info_ctx_set_application_tag()` | 在上下文上设置运行时应用标签（Index 0x0018）。 |
| `include/iolinki/device_info.h` | `iolink_device_info_ctx_get_access_locks()` | 从上下文获取设备访问锁（Index 0x000C）。 |
| `include/iolinki/device_info.h` | `iolink_device_info_ctx_set_access_locks()` | 在上下文上设置设备访问锁（Index 0x000C）。 |
| `include/iolinki/diag.h` | `iolink_diag_registry_size()` | 注册表条目数（Table D.1 覆盖范围）。 |
| `include/iolinki/diag.h` | `iolink_diag_registry_at()` | 按序号读取注册表条目（测试与 IODD 导出用）。 |
| `include/iolinki/diag.h` | `iolink_diag_desc()` | 按 EventCode 查找注册表条目（忽略来源条目的 code 重复）。 |
| `include/iolinki/diag.h` | `iolink_diag_src_desc()` | 按来源取得其注册表条目。 |
| `include/iolinki/diag.h` | `iolink_diag_src_code()` | 来源对应的 EventCode。 |
| `include/iolinki/diag.h` | `iolink_diag_type_for()` | 规范化 EventType：注册表命中时返回规范值，否则返回 fallback。 |
| `include/iolinki/diag.h` | `iolink_diag_status_for()` | Table D.1 首选 DeviceStatus：未登记时按类型回落到 0/2/4。 |
| `include/iolinki/diag.h` | `iolink_diag_init()` | 初始化诊断条件缓存（由 iolink_events_init() 调用）。 |
| `include/iolinki/diag.h` | `iolink_diag_reset()` | 清空条件缓存，保留事件生命周期以外的所有时钟/窗口配置。 |
| `include/iolinki/diag.h` | `iolink_diag_set_level()` | 采样一个电平源。 |
| `include/iolinki/diag.h` | `iolink_diag_pulse()` | 在主上下文报告一个脉冲源事件。 |
| `include/iolinki/diag.h` | `iolink_diag_pulse_isr()` | ISR 侧脉冲发布：只写一个 one-shot 字节。 |
| `include/iolinki/diag.h` | `iolink_diag_service()` | 主上下文诊断服务：消费 ISR 脉冲并关闭 PULSE 保持窗口。 |
| `include/iolinki/diag.h` | `iolink_diag_rearm()` | 重新武装指定的电平来源。 |
| `include/iolinki/diag.h` | `iolink_diag_device_status()` | Table B.13 DeviceStatus，由条件表派生。 |
| `include/iolinki/diag.h` | `iolink_diag_dds_snapshot()` | Table B.14 DDS 记录快照，由条件表派生。 |
| `include/iolinki/diag.h` | `iolink_diag_raise_code()` | 应用级条件置位（iolink_event_trigger 的薄封装）。 |
| `include/iolinki/diag.h` | `iolink_diag_clear_code()` | 应用级条件释放（iolink_event_clear 的薄封装）。 |
| `include/iolinki/diag.h` | `iolink_diag_edge_count()` | 某来源累计的边沿/脉冲次数（统计投影）。 |
| `include/iolinki/dll.h` | `iolink_dll_timer_contract()` | 取时序契约表（只读，进程生命周期内稳定）；count 可传 NULL。 |
| `include/iolinki/dll.h` | `iolink_dll_init()` | 初始化 DLL 上下文，并安装必需的时钟绑定 |
| `include/iolinki/dll.h` | `iolink_dll_process()` | 处理 DLL 逻辑 |
| `include/iolinki/dll.h` | `iolink_dll_publish_reply_plans()` | 编译并发布应答计划表（主上下文调用，数据 ISR 静止）。 |
| `include/iolinki/dll.h` | `iolink_dll_process_isr()` | 面向原始字节（单字节收发器）PHY 的 ISR 侧泵。 |
| `include/iolinki/dll.h` | `iolink_dll_flush_state_callbacks()` | 把当前 DLL 状态交付给状态变更钩子。 |
| `include/iolinki/dll.h` | `iolink_dll_on_rx_timeout()` | Timer A（t_A 应答超时）在无应答时到期。 |
| `include/iolinki/dll.h` | `iolink_dll_on_stack_tick()` | Timer B 节拍：授权一个主上下文服务窗口。 |
| `include/iolinki/dll.h` | `iolink_dll_take_service_window()` | 消费 Timer B 的授权（1 = 用户代码可以运行）。 |
| `include/iolinki/dll.h` | `iolink_dll_get_pd_length()` | 获取当前 PD 长度（初始化时由 `shared.c_pd_in_len` / `shared.c_pd_out_len_current` 固定） |
| `include/iolinki/dll.h` | `iolink_dll_get_phy_mode()` | 获取当前工作模式 |
| `include/iolinki/dll.h` | `iolink_dll_get_baudrate()` | 获取当前协商后的波特率（编译期 `IOLINK_COM`） |
| `include/iolinki/dll.h` | `iolink_dll_compute_min_cycle_time()` | 根据 M 序列定时计算设备的 MinCycleTime（单位 0.1 ms）。 |
| `include/iolinki/dll.h` | `iolink_dll_get_stats()` | 获取 DLL 统计 |
| `include/iolinki/events.h` | `iolink_events_init()` | 初始化事件引擎 |
| `include/iolinki/events.h` | `iolink_event_trigger()` | 触发一个新的诊断事件 |
| `include/iolinki/events.h` | `iolink_event_clear()` | 报告此前触发的 Error/Warning 事件已消失。 |
| `include/iolinki/events.h` | `iolink_events_process()` | 处理延迟的 A.6.4 生命周期状态转换。 |
| `include/iolinki/events.h` | `iolink_events_clear_diagnosis()` | 撤销所有活动的 Error/Warning（Table 101 的 “Clear”）。 |
| `include/iolinki/events.h` | `iolink_events_get_dropped_count()` | 因队列或 pending[] 已满而丢失的事件数量。 |
| `include/iolinki/events.h` | `iolink_events_reset()` | 丢弃所有已入队事件并重置生命周期跟踪。 |
| `include/iolinki/events.h` | `iolink_events_pending()` | 检查是否有待主站读取的事件 |
| `include/iolinki/events.h` | `iolink_events_flag()` | 读取 CKS 第 7 位中发送的 Event 标志（7.3.8.2）。 |
| `include/iolinki/events.h` | `iolink_events_memory_read()` | 读取 Table 58 事件存储器（诊断通道）的一个字节。 |
| `include/iolinki/events.h` | `iolink_events_memory_write()` | 写入 Table 58 事件存储器（诊断通道）的一个字节。 |
| `include/iolinki/events.h` | `iolink_events_pop()` | 从队列中弹出最旧的事件 |
| `include/iolinki/events.h` | `iolink_events_peek()` | 查看最旧的事件而不将其从队列中移除 |
| `include/iolinki/events.h` | `iolink_event_qualifier()` | 由 EventType 和 MODE 生成 EventQualifier（A.6.4 / Figure A.24）。 |
| `include/iolinki/events.h` | `iolink_events_get_all()` | 将所有待处理事件复制到缓冲区而不弹出它们 |
| `include/iolinki/iolink.h` | `iolink_cycle_time_to_us()` | 将 Table B.3 的周期时间八位组解码为微秒。 |
| `include/iolinki/iolink.h` | `iolink_cycle_time_encode()` | 将以 0.1 ms 为单位的周期时间编码为 Table B.3 八位组。 |
| `include/iolinki/iolink.h` | `iolink_mseq_default_od_width()` | M 序列类型的默认 OD 八位组数量 m（Table A.10）。 |
| `include/iolinki/iolink.h` | `iolink_mseq_operate_code()` | 给定类型与 OD 宽度时，返回 OPERATE M 序列代码（Table A.10）。 |
| `include/iolinki/isdu.h` | `iolink_isdu_init()` | 初始化 ISDU 引擎，并安装必需的实例单元引用。 |
| `include/iolinki/isdu.h` | `iolink_isdu_bind_workspace()` | 绑定外部工作区。 |
| `include/iolinki/isdu.h` | `iolink_isdu_bind_od()` | 绑定应用对象字典（表）。 |
| `include/iolinki/isdu.h` | `iolink_isdu_bind_caps()` | 绑定实例能力位。 |
| `include/iolinki/isdu.h` | `iolink_isdu_process()` | 处理 ISDU 引擎逻辑（主上下文）。 |
| `include/iolinki/isdu.h` | `iolink_isdu_execute_system_command()` | 执行通过 Direct Parameter page 1（0x0F）提供的 SystemCommand。 |
| `include/iolinki/isdu.h` | `iolink_isdu_od_write()` | 数据 ISR 的 ISDU 写入口：累计请求字节并发布收齐的请求。 |
| `include/iolinki/isdu.h` | `iolink_isdu_od_read()` | 在 ISDU 通道（C3）上生成设备应答的 OD 八位组。 |
| `include/iolinki/isdu.h` | `iolink_isdu_snapshot_response()` | 为双泵 ISR 传输快照当前读应答。 |
| `include/iolinki/isdu.h` | `iolink_isdu_is_idle()` | ISDU 传输是否空闲。 |
| `include/iolinki/isdu.h` | `iolink_isdu_get_response_byte()` | 取应用层 ISDU 应答载荷的下一个八位组。 |
| `include/iolinki/isdu.h` | `iolink_isdu_direct_param_page1_octet()` | 读取单个 Direct Parameter page 1 八位组。 |
| `include/iolinki/isdu.h` | `iolink_isdu_dp_page1_read_range()` | 读取 Direct Parameter page 1 的一段字节（单次 seqlock 窗口）。 |
| `include/iolinki/log.h` | `iolink_log_sink_init()` | 初始化一个日志汇点。 |
| `include/iolinki/od.h` | `iolink_od_codec()` | 取 datatype 的 codec 描述；越界返回 NULL。 |
| `include/iolinki/od.h` | `iolink_od_check_value()` | 校验一个待写入值：线长、OctetString 长度上限、标量范围与表项 validate 钩子。 |
| `include/iolinki/od.h` | `iolink_od_decode()` | 把标量线上字节解码为原生值。 |
| `include/iolinki/od.h` | `iolink_od_encode()` | 把标量原生值编码为线上字节（大端）。 |
| `include/iolinki/od.h` | `iolink_od_default()` | 读取表项默认值的线上字节。 |
| `include/iolinki/od.h` | `iolink_od_count()` | 合并命名空间（标准表 + 应用表）中实际生效的入口数。 |
| `include/iolinki/od.h` | `iolink_od_at()` | 合并命名空间中第 i 个实际生效的入口。 |
| `include/iolinki/od.h` | `iolink_od_find()` | 按索引查表项：先标准表，再应用表，命中的表项复制到 out。 |
| `include/iolinki/od.h` | `iolink_od_find_app()` | 只在应用表中查找表项。 |
| `include/iolinki/od.h` | `iolink_od_ds_count()` | 标准表中 storage 为 DS 的表项数量。 |
| `include/iolinki/od.h` | `iolink_od_ds_at()` | 取第 i 个标准 DS 表项，物化到 out。 |
| `include/iolinki/od.h` | `iolink_od_ds_count_app()` | 应用表中 storage 为 DS 的表项数量；app 为 NULL 时返回 0。 |
| `include/iolinki/od.h` | `iolink_od_ds_at_app()` | 取第 i 个应用 DS 表项；越界返回 NULL。 |
| `include/iolinki/od.h` | `iolink_od_is_ds()` | index/subindex 是否属于 DS 参数集（标准表优先，其次应用表）。 |
| `include/iolinki/od.h` | `iolink_od_reset_app()` | 把应用表能自己复位的表项写回默认值，再调用应用钩子。 |
| `include/iolinki/od.h` | `iolink_od_apply_defaults()` | 应用默认值的唯一入口。 |
| `include/iolinki/phy_generic.h` | `iolink_phy_generic_get()` | 获取通用 PHY API（模板）。 |
| `include/iolinki/phy_l6362a.h` | `iolink_phy_l6362a_init()` | 初始化：只为类型化操作准备状态，不写任何 vtable。 |
| `include/iolinki/phy_l6362a.h` | `iolink_phy_l6362a_initialize()` | 类型化驱动操作。板级适配器的 PHY 回调按需调用其中之一：- initialize / set_mode / set_cq_line / detect_wakeup 与 vtable 钩子一一对应；- 传输钩子（rx/tx/int_active/...）由适配器自己实现，驱动不参与。 |
| `include/iolinki/phy_l6362a.h` | `iolink_phy_l6362a_set_mode()` |  |
| `include/iolinki/phy_l6362a.h` | `iolink_phy_l6362a_set_cq_line()` |  |
| `include/iolinki/phy_l6362a.h` | `iolink_phy_l6362a_detect_wakeup()` |  |
| `include/iolinki/phy_l6362a.h` | `iolink_phy_l6362a_overload()` | 1=过载有效；0=无故障；-1=不可用。不推断短路/热故障原因。 |
| `include/iolinki/phy_l6362a.h` | `iolink_phy_l6362a_fault()` | DIAG 故障仅在 EN 请求为高时才有意义；否则为 -1。有效时聚合截止/UVLO/过温；无法识别具体原因。 |
| `include/iolinki/phy_tiol112.h` | `iolink_phy_tiol112_init()` | 复制 IO 回调；driver 与 io.board 的生命周期必须长于设备。 |
| `include/iolinki/phy_tiol112.h` | `iolink_phy_tiol112_initialize()` | 类型化驱动操作。板级适配器的 PHY 回调按需调用其中之一：- initialize / set_mode / set_cq_line / detect_wakeup 与 vtable 钩子一一对应；- 传输钩子（rx/tx/int_active/...）由适配器自己实现，驱动不参与。 |
| `include/iolinki/phy_tiol112.h` | `iolink_phy_tiol112_set_mode()` |  |
| `include/iolinki/phy_tiol112.h` | `iolink_phy_tiol112_set_cq_line()` |  |
| `include/iolinki/phy_tiol112.h` | `iolink_phy_tiol112_detect_wakeup()` |  |
| `include/iolinki/phy_tiol112.h` | `iolink_phy_tiol112_fault()` | 聚合 NFAULT：欠压、温度或短路。不推断原因。有效时返回 1，无故障返回 0，未初始化或引脚不可用时返回 -1。 |
| `include/iolinki/phy_virtual.h` | `iolink_phy_virtual_get()` | 获取虚拟 PHY 提供者 |
| `include/iolinki/phy_virtual.h` | `iolink_phy_virtual_set_port()` | 设置虚拟 PHY 的串口 |
| `include/iolinki/port.h` | `iolink_critical_enter()` |  |
| `include/iolinki/port.h` | `iolink_critical_exit()` |  |
| `include/iolinki/port.h` | `iolink_platform_critical_sections_ready()` | 探测平台是否提供了真正的临界区钩子。 |
| `include/iolinki/port.h` | `iolink_atomic_load()` | 以获取语义读取发布字。 |
| `include/iolinki/port.h` | `iolink_atomic_store()` | 以释放语义写入发布字。 |
| `include/iolinki/result.h` | `iolink_result_ok()` | 构造成功结果。 |
| `include/iolinki/result.h` | `iolink_result_error()` | 构造错误结果（负值内部错误或正值 ISDU ErrorCode）。 |
| `include/iolinki/result.h` | `iolink_result_succeeded()` | 结果是否成功。 |
| `include/iolinki/utils.h` | `iolink_buf_is_valid()` | 校验（指针，长度）缓冲区对。 |
| `include/iolinki/utils.h` | `iolink_ctx_zero()` | 将上下文对象清零初始化。 |
<!-- END GENERATED -->

### 11.1 裸 DLL 集成

直接使用 `dll.h` 时，用 `iolink_dll_init(&ctx.main, &ctx.isr, phy, &clock)` 初始化，
其中 `clock` 是完整的 `iolink_clock_t`（`time_us` + 指向实例单元的 `self_ref`），
初始化一次写入 `shared.c_clock`，返回 `IOLINK_DLL_INIT_OK`（0）；参数为 NULL 返回
`IOLINK_DLL_INIT_ERR_NULL`，时钟描述符不完整返回 `IOLINK_DLL_INIT_ERR_CLOCK`，
上下文无法清零/ISR 复位失败返回 `IOLINK_DLL_INIT_ERR_CONTEXT`。随后在数据 ISR 静止时设置 `shared.c_m_seq_type`、
`shared.c_od_width`、`shared.c_pd_in_len`、`shared.c_pd_out_len_current` 与能力位，
并调用一次 `iolink_dll_publish_reply_plans()`。
这些字段和应答计划都只在初始化时定义，之后 `iolink_dll_process()` 不会重发布。
该发布入口返回 `IOLINK_DLL_PUBLISH_OK`（0）表示表已发布；`ctx` 为 NULL、上下文未经
`iolink_dll_init()` 初始化或在数据 ISR 内调用时返回负的 `iolink_dll_publish_result_t`，
且不改动已有的表。状态布局拆在 `dll_main.h`（主上下文 + 共享区）、`dll_shared.h`
（双上下文共享）、`dll_isr.h`（ISR 独占）和 `dll_ctx.h`（单次分配容器）中；直接使用
DLL 时还要自行负责事件/ISDU/DS 集成。统计字段与 `iolink_dll_get_baudrate()` 的当前
签名见 3.4 节。

`dll.h` 的公共入口按头文件的非空契约接收上下文：传 NULL 是调用方错误，不会被当作
"取默认值"或静默忽略（只有显式声明为 `IOLINK_NULLABLE` 的参数按其自身语义处理）。
数据 ISR 的三个入口 —— `iolink_dll_process_isr()`、`iolink_dll_on_rx_timeout()`、
`iolink_dll_on_stack_tick()` —— 参数是 `iolink_dll_shared_t*`：设备层由
`iolink_device_process_isr()` 转发 `&ctx->dll.main.shared`，裸 DLL 集成传
`&ctx->shared`，因此 ISR 翻译单元在编译期看不到主上下文字段。
只供库内与测试观测的入口 —— `iolink_dll_expected_req_len()` 与
`iolink_dll_request_back_to_box()` —— 声明在
`include/iolinki/internal/wiring.h`，不属于公开面。定时表查询只有内部实现
`dll_timer_deadline()` / `dll_timer_armed()`（`dll_main.h`），没有第二套
`iolink_dll_*` 别名。

### 11.2 收发器、PHY 模板与常量头

- `include/iolinki/phy_tiol112.h` / `phy_l6362a.h`：收发器驱动。驱动不实现
  `iolink_phy_api_t`，也不在 ctx 里嵌 vtable：板级适配器先调用 `iolink_phy_*_init()`
  准备驱动的 IO 回调与静态状态，再在自己的 vtable 回调里通过类型化操作访问它——
  `iolink_phy_tiol112_initialize()` / `_set_mode()` / `_set_cq_line()` /
  `_detect_wakeup()` 与同名 vtable 钩子一一对应，L6362A 同样提供这四个入口。
  没有 `iolink_phy_*_get()`：vtable 由适配器自己定义并交给设备配置。传输钩子
  （`rx`/`tx`/`int_active` 等）不经过驱动，由适配器实现。
  TIOL112 的 `io.board` 与 L6362A 的 `io.board` 必须在设备上下文存活期间保持有效。
  `iolink_phy_tiol112_fault()` 与 `iolink_phy_l6362a_fault()` / `_overload()` 只报告
  聚合状态，不推断具体原因。
- `include/iolinki/phy_virtual.h`：主机/PTY 虚拟 PHY。只实现 BYTE 模式，不适用于
  MCU 固件。`include/iolinki/phy_generic.h` 是新 PHY 移植的参考模板。
- `include/iolinki/crc.h`：V1.1.5 A.1.6 校验和；`include/iolinki/protocol.h` 提供标准
  索引、ISDU 错误码、SystemCommand 与 M-sequence 常量，应使用这些常量而不是数字字面量。
- `include/iolinki/capability.h`、`od.h`、`workspace.h`、`diag.h`：分别见 §4.5、§4.6、
  §4.1 与 §5.2。
- `include/iolinki/port.h`：临界区与屏障原语。时间源通过
  `iolink_device_app_t::time_us` 提供；持久化由应用通过 OD 钩子完成。

## 12. 参考资料

- `docs/PORTING.md` — 平台和收发器移植说明。
- `docs/STORAGE.md` — 应用持久化契约与 Data Storage 细节。
- `docs/feature-trimming.md` — 特性裁剪契约。
- `docs/CODE_FLOW.md` — 上下文拓扑、ISR 双泵模型、缓冲区所有权与临界区审计（中文）。
- `examples/reference_device/` — 带 PHY 模拟器的最小应用。
- `examples/stm32g0_tiol112/` — TIOL112 MCU 适配器。
- `examples/stm32g0_l6362a_raw/` — raw octet L6362A 适配器及 ISR 接线。
- `examples/host_demo/` — 基于伪终端虚拟 PHY 的主机示例。
