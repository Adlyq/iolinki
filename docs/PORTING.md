# 平台移植指南

## 一个端口包含什么

一个端口由两部分组成：一个 `iolink_phy_api_t`，以及拥有协议栈上下文的那个应用。
本仓库真正构建并验证的是宿主侧示例；STM32G0B1RE + TI TIOL112 的 IAR EWARM 工程
没有在这里验证。固件升级与安全启动留在设备侧。

## 总览

要接入当前基于上下文的 PHY API 并得到一个能工作的收发器控制实现，先读
[STM32G0B1RE + TIOL112 参考设备](../examples/stm32g0_tiol112/README.md) 与
[参考设备](../examples/reference_device/README.md)。这两个示例的时序原语是权威做法：
真实的微秒时钟、由返回值驱动的调度、真正接管临界区的平台钩子。

iolinki 面向跨平台移植，本指南说明把协议栈接到目标平台需要交付什么。

## 平台抽象层

### 基于上下文的 API（架构）

协议栈不使用全局状态：所有公开函数都接收上下文指针（DLL 层是
`iolink_dll_main_t*`，设备层是 `iolink_device_ctx_t*`）。移植时由应用负责这些
上下文的存储（栈或静态存储期），并且必须让它们比配置对象存活更久。

### PHY 层（必需）

PHY 层提供 UART 通信的硬件抽象。

**位置**：`include/iolinki/phy.h`

**接口**：实现 `iolink_phy_api_t`。每个成员都是可选的：`iolink_caps_resolve()`
根据实际存在的钩子推导能力位，库只调用能力位已置位的钩子。vtable 不携带上下文：
每个钩子的首参是应用实例（`iolink_app_t*`，即 `iolink_device_app_t::self`），设备早期
`init` 收到 `config->app->self`，绑定后主泵与数据 ISR 从 `shared.c_clock.self_ref`
读同一个单元。一个可用 PHY 需要提供
哪些钩子、`tx_busy` 与 `request_service` 的要求、`rx_frame` 的完整性规则，以及
`IOLINK_COM` 如何落到 UART，逐成员定义在
[API_INTEGRATION 2.4](API_INTEGRATION.md#24-phy-移植)；只实现你的传输与硬件需要
的钩子即可。

**实现步骤**：

1. 新建 `src/platform/<your_platform>/phy_<your_platform>.c`
2. 实现你的传输与硬件需要的钩子（见
   [API_INTEGRATION 2.4](API_INTEGRATION.md#24-phy-移植)）
3. 定义一个 `const iolink_phy_api_t` 并交给 `config.phy`（收发器驱动本身不提供
   vtable，见下面的组合对象说明）

**示例**（STM32 HAL，BYTE 模式）。每个回调的第一个参数都是应用实例
（`iolink_app_t*`），也就是 `iolink_device_app_t::self`；vtable 不携带任何上下文。
不要自行编造收发器寄存器地址。

```c
static int stm32_rx_octet(iolink_app_t* self, uint8_t* data, uint8_t* status)
{
    struct my_app* app = (struct my_app*) self;
    UART_HandleTypeDef* uart = app->uart;
    *status = 0U;
    if (HAL_UART_Receive(uart, data, 1, 0) != HAL_OK) {
        return 0;
    }
    return 1;
}

static int stm32_tx_octet(iolink_app_t* self, uint8_t data)
{
    struct my_app* app = (struct my_app*) self;
    UART_HandleTypeDef* uart = app->uart;
    if (HAL_UART_Transmit(uart, &data, 1, 10) != HAL_OK) {
        return -1;
    }
    return 0;
}
```

上面的强转只在应用实例就是 `struct my_app` 本身时成立。如果应用实例是一个组合对象、
收发器驱动状态是它的另一个成员，就把实例转成组合类型，再通过驱动的类型化操作访问驱动
成员（`iolink_phy_tiol112_initialize()` / `_set_mode()` 等）。驱动成员在组合对象里的
偏移由适配器决定，**不要求为 0**；`examples/stm32g0_tiol112/` 的
`IOLINK_STATIC_ASSERT(offsetof(...) == 0U)` 是那个板级组合自己的选择，不是通用约束。

### 时间源

通过 `iolink_device_app_t::time_us`（位于 `config.app` 这个 trait 里）提供单调的
微秒时钟。缺少 trait 时 `iolink_device_init()` 返回 `IOLINK_DEVICE_INIT_ERR_APP`，
缺少时钟时返回 `IOLINK_DEVICE_INIT_ERR_TIME`。DLL、ISR 泵和事件引擎都只用这个
回调；数据 ISR 也会调用它，因此它必须非阻塞、单调且 ISR 安全。

必须使用硬件定时器计数，不能从毫秒节拍派生微秒：

- t_REN 是 500 µs、t_A 在 COM3 下约 43 µs，1 ms 的节拍根本没有这个分辨率；
- 用整数除法把 tick 换算成微秒会截断，误差随节拍周期累积；
- `xTaskGetTickCount()` 不是 ISR 安全的，而这个回调在数据 ISR 里被调用
  （对应的 ISR 变体存在，但同样只有节拍分辨率）。

**示例**（Cortex-M，1 MHz 自由运行计数 + 回绕高位）：
`examples/stm32g0_tiol112/board.c` 的 `board_time_us` 就是这个形态——TIM2 预分频到
1 MHz，用更新中断累计高 32 位，读取时短暂屏蔽中断同时取高位与 `CNT`，并补偿尚未
执行的回绕中断。

```c
static uint64_t app_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    /* 1 MHz 自由运行计数；board_time_us() 负责 32 位回绕与读一致性。 */
    return board_time_us();
}
```

DWT 的 `CYCCNT` 同样可用，但要注意它按内核周期计数，`/ (SystemCoreClock / 1000000)`
在低主频下粒度很粗；能预分频到 1 MHz 的 TIMx 更稳。

### 并发原语（分级）

协议栈需要三类异步原语。每一类都是**分级**的，所选并发档位决定端口必须提供哪
一级。档位不使用的原语完全不会被引用，因此端口永远不会实现超过它实际使用的东西。
契约位于 `include/iolinki/port.h`。

| 原语 | 等级 | 协议栈的假设 |
| :--- | :--- | :--- |
| 原子宽度 `IOLINK_ATOMIC_UINT_T`（默认 `uint32_t`） | 8/16/32/64 位 | 自然对齐的读写在一次访问内完成（单拷贝原子）；**不假设读-改-写原子** |
| 屏障 `IOLINK_FENCE()` | `COMPILER` / `DEVICE` / `SMP` | 发布字存储之前的数据写入必须先于它可见；发布字加载必须排在被发布数据之前 |
| 互斥 `IOLINK_CRITICAL_ENTER/EXIT()` | 无 / IRQ 屏蔽 / 自旋锁 | 与数据中断互斥；**可嵌套**；**可从 ISR 调用**；时长有界 |

协议栈**只有一个主上下文调用者**：契约里没有线程锁。端口的临界区若顺便也序列化
任务（RTOS 调度锁），那些短窗口就额外获得了任务间互斥，但这并不表示支持并发调用 API。

#### 档位

用 `-DIOLINK_CONCURRENCY=...` 选择一个：

> 整个构建（库归档与应用程序）必须使用同一个档位，例如通过 `CMAKE_C_FLAGS` 或
> `target_compile_definitions(iolinki PUBLIC ...)`。只给应用定义档位会让它的头文件
> 与库内部对原语的使用不一致。

| 档位 | 适用场景 | 协议栈要求 |
| :--- | :--- | :--- |
| `IOLINK_CONCURRENCY_SINGLE` | 宿主仿真、协作式循环、单上下文 | 什么都不需要（屏障与临界区折叠为空操作）；应答由主上下文直接驱动 |
| `IOLINK_CONCURRENCY_ISR`（默认） | 一个数据 ISR 抢占一个主循环（双泵传输） | 原子宽度 ≥ 32 位 + `COMPILER` 屏障 + 临界区；具备 TX 能力的 PHY 需要 `request_service()` |
| `IOLINK_CONCURRENCY_SMP` | 泵与主循环可能运行在不同核上 | 原子宽度 + `SMP` 屏障 + 临界区；具备 TX 能力的 PHY 需要 `request_service()` |

`request_service()` 本身的要求定义在
[API_INTEGRATION 2.4](API_INTEGRATION.md#24-phy-移植)；`ISR`/`SMP` 档下缺少该钩子
会让初始化失败，而不是静默降级。

没有独立的 RTOS 档位：RTOS 构建使用 `ISR`（多核时用 `SMP`），并且仍然只能有一个
任务调用 API。协议栈根据档位推导 `IOLINK_NEED_FENCE` 与 `IOLINK_NEED_CRITICAL`。
档位与屏障等级不一致是编译错误，并给出可操作的说明，例如：

```
port.h:160:2: error: #error "IOLINK_CONCURRENCY=SMP requires IOLINK_FENCE_LEVEL=IOLINK_FENCE_SMP"
```

#### 屏障等级

`IOLINK_FENCE_LEVEL` 由端口声明（它描述硬件，无法推断）：

| 等级 | 何时使用 | 端口必须提供 |
| :--- | :--- | :--- |
| `IOLINK_FENCE_COMPILER`（默认） | 单核，且没有其他总线主站读取已发布的缓冲区 | 无 |
| `IOLINK_FENCE_DEVICE` | DMA/PHY 在 CPU 写入已发布缓冲区的同时读取它 | `IOLINK_FENCE_DEVICE_IMPL()`（例如 `__DMB`） |
| `IOLINK_FENCE_SMP` | 两个上下文是两个核或两个线程 | `IOLINK_FENCE_SMP_IMPL()`（例如 `__atomic_thread_fence(__ATOMIC_SEQ_CST)`） |

发布字辅助函数（`iolink_atomic_load()` / `iolink_atomic_store()`）是"一次 volatile
访问 + 该屏障"。需要真实获取/释放指令的端口可以选择 `SMP` 等级（或设备屏障），并
用 `IOLINK_ATOMIC_LOAD_IMPL` / `IOLINK_ATOMIC_STORE_IMPL` 接管加载/存储本身
（例如 `__atomic_load_n(word, __ATOMIC_ACQUIRE)`）。

#### PD-in 发布契约

过程输入通过每个更新一个发布字到达数据 ISR。主上下文填充一个既不是已发布缓冲区、
也不是 ISR 已捕获的缓冲区，然后以 `IOLINK_FENCE()` 加一次原子存储写入
`shared.m_pd_pub`（`{active, valid, gen}`）。数据 ISR 每次应答只加载该字一次，并用
同一代同时确定它捕获的缓冲区和 CKS 的 PD-valid 位，因此这次移交不需要临界区，
端口也不为它提供任何原语——原子宽度与屏障等级已经覆盖。两个推论：该字必须自然
对齐（`IOLINK_ATOMIC_UINT_T` 契约）；在 `DEVICE`/`SMP` 等级下屏障必须真的把缓冲区
写入排在存储之前，因为 PHY/DMA 会边发边读那块缓冲区，而主上下文正在准备下一块。

`0x98`/`0x99`（PROCESS_DATA_OPERATE / DEVICE_OPERATE）通过第二个单写者字
`shared.b_pd_valid_cmd` 从数据 ISR 覆盖有效位，并标注它适用的 `m_pd_pub` 代。
覆盖恰好存活一代：下一次应用更新恢复应用发布的值，ISR 在下次进入时丢弃过期的命令字。
端口不需要为它做任何事，它只是共享区里多出来的一个 32 位字。

#### 临界区契约（token 形式）

公开符号是一对 token 函数：

```c
typedef uintptr_t iolink_critical_state_t;

iolink_critical_state_t iolink_critical_enter(void);
void iolink_critical_exit(iolink_critical_state_t state);
```

`enter` 返回本次进入必须保存的东西，`exit` 原样交回并恢复它：

1. 必须**排除数据中断**（IRQ 屏蔽、RTOS 的 IRQ 锁或自旋锁）。RTOS 调度锁只排除
   处于或低于 RTOS 系统调用优先级的那些中断（FreeRTOS 的
   `configMAX_SYSCALL_INTERRUPT_PRIORITY`）：数据中断必须配置在这一级，或者端口
   直接屏蔽它，否则这段临界区挡不住泵；
2. **可嵌套**：`exit` 恢复匹配 `enter` 捕获的那个值，因此可以在中断已经被屏蔽时
   再进入。库自己的调用点都是平铺的，没有在临界区里再开一个；
3. **可从中断上下文调用**；
4. 保持短小（几条指令）：数据中断必须在 t_A 内开始应答，COM3 下约 43 µs。

token 形式本身就让嵌套安全：每个 `enter` 返回自己的快照，不需要全局嵌套深度变量，
也不需要按调用上下文分流。`void(void)` 形式在 FreeRTOS 上只能靠
`xPortIsInsideInterrupt()` 在运行期猜测上下文，既不可移植，也无法在多核上表达"哪把锁"。

端口还可以**用宏接管**，此时要同时把 `IOLINK_PORT_CRITICAL_IS_MACRO` 定义为 1：

```c
#define IOLINK_CRITICAL_ENTER() ...        /* 返回 token 的表达式 */
#define IOLINK_CRITICAL_EXIT(state) ...    /* 消费 token 的语句 */
#define IOLINK_PORT_CRITICAL_IS_MACRO 1    /* 声明"本构建用宏接管" */
```

`SMP` 档的自旋锁**必须**走这条路径：锁句柄塞不进弱符号函数的签名。

> **宏接管必须覆盖整个构建，包括库自己的翻译单元。**
>
> 宏是按翻译单元生效的，而库有它自己的 `.c` 文件。只在应用侧定义这些宏（例如
> 应用头文件里 include 了 `port_freertos.h`）而库编译时没有，同一个镜像里就会
> 存在**两套互斥**：库走 `src/platform.c` 的弱符号空实现，应用走真实屏蔽位。
> 库的临界区因此完全挡不住数据中断，`dll_state_commit()` 的序号协议与
> `dll_send()` 的应答发布会在运行期偶发撕裂——这类缺陷极难定位。
>
> 所以端口开关必须通过**构建系统**给出（`target_compile_definitions` /
> `CMAKE_C_FLAGS`，`PUBLIC` 传播），而不是写在某个应用源文件里。
> 用内置开关时，一条 `-DIOLINK_PORT_FREERTOS=1` 就够：`port.h` 自己条件包含
> `port_freertos.h`，库与应用的翻译单元因此必然拿到同一份实现。
> `port.h` 会用 `IOLINK_PORT_CRITICAL_IS_MACRO` 做一致性检查：声明了宏接管却
> 没拿到宏的翻译单元会**编译失败**，而不是静默回落到弱符号。
> `tools/check_port_critical_seam.sh`（`gates.sh quick` 的一部分）把这条契约钉住。

`src/platform.c` 里的弱空实现只是让库可链接。档位需要真实实现而端口没提供（或只
提供了弱默认）时，`iolink_device_init()` 返回 `IOLINK_DEVICE_INIT_ERR_CRITICAL`。
不需要临界区的档位（`SINGLE`）跳过探测，也完全不引用这些符号，因此端口可以省略它们。
工具链无法覆盖弱符号时，排除 `src/platform.c` 并提供
`iolink_platform_critical_sections_ready()` 返回 0（只在
`IOLINK_NEED_CRITICAL` 为 0 时成立）。

**示例（裸机 Cortex-M0+，PRIMASK 保存/恢复）**：见
`examples/stm32g0_l6362a_raw/phy_l6362a_raw.c`。

```c
iolink_critical_state_t iolink_critical_enter(void)
{
    const iolink_critical_state_t state = (iolink_critical_state_t) __get_PRIMASK();
    __disable_irq();
    return state;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    __set_PRIMASK((uint32_t) state);
}
```

**示例（FreeRTOS）**：直接用 `include/iolinki/port_freertos.h`，不要自己写按上下文
分流的版本。构建系统里给整个构建加一个开关即可（`port.h` 会条件包含它）：

```
-DIOLINK_PORT_FREERTOS=1
```

等价写法是 `-DIOLINK_PORT_CONFIG_FILE='"iolinki/port_freertos.h"'`；前者不必在
每个工具链里转义引号，也避免"应用侧写了、库侧漏了"的混用。

```c
/* FreeRTOS.h / task.h 必须先被应用包含；这个头文件自己不包含它们。 */
#include "FreeRTOS.h"
#include "task.h"
#include "iolinki/port_freertos.h"
```

它提供两样东西：

- token 临界区：`IOLINK_CRITICAL_ENTER()` 就是
  `portSET_INTERRUPT_MASK_FROM_ISR()`，退出时交回
  `portCLEAR_INTERRUPT_MASK_FROM_ISR()`。这对 API 在任务上下文同样可用，因此
  同一个实现同时服务任务与 ISR，不需要运行期判断（`xPortIsInsideInterrupt()` 在
  部分 port 上并不存在）；
- `IOLINK_ATOMIC_LOAD_IMPL` / `IOLINK_ATOMIC_STORE_IMPL`：`__atomic_load_n` 的
  获取语义与 `__atomic_store_n` 的释放语义。库只做单次加载/存储，因此这里不需要、
  也不该引入 `__atomic_fetch_*`。

同时它把 `IOLINK_PORT_CRITICAL_IS_MACRO` 定义为 1，这样 `port.h` 知道本构建用宏
接管；若某个翻译单元（例如库的某个 `.c`）没拿到宏，会直接编译失败。

毫秒→tick 的换算不在这个头文件里：它是调用方的调度策略，不是端口契约。RTOS
集成一节给出一份可直接抄用的实现。

使用前提是数据中断位于 `configMAX_SYSCALL_INTERRUPT_PRIORITY` 这一级，原因见下一节。

不要用只适用于任务的 `taskENTER_CRITICAL()` 替代 ISR 路径。在 RT-Thread 上，
`rt_enter_critical()`（调度锁）**不**排除中断，因此不是合法实现；应使用
`rt_hw_interrupt_disable()`。在 POSIX 上，信号处理器不能取互斥量，这正是"由信号
处理器驱动泵"的宿主端口应选择 `SINGLE` 档（无临界区）的原因之一。

#### 中断优先级与向量契约

这是端口最容易配错、后果也最重的一项。**数据中断必须位于
`configMAX_SYSCALL_INTERRUPT_PRIORITY` 这一级（或数值更大，即优先级更低），
不能放在 RTOS 屏蔽级别之上。** Cortex-M 上优先级数值越小越紧急，因此实际要检查
的是"经过优先级分组之后，`NVIC_SetPriority` 传进去的值 ≥ 该常量"。

原因分两半：

- 位于该级（或数值更大）的中断被 RTOS 的屏蔽覆盖：`taskENTER_CRITICAL()` 与
  `portSET_INTERRUPT_MASK_FROM_ISR()` 都能屏蔽到它们。库的
  `IOLINK_CRITICAL_ENTER/EXIT()` 依赖这一点，`dll_state_commit()` 的
  "比较 → 写入 → 序号自增"和 `dll_send()` 的"暂存 → 发布"才会作为一个整体生效。
  数据中断若在这个级别之上（数值更小），上述窗口随时会被它切断，序号协议与应答
  发布会撕裂：主泵看到的状态迁移与 ISR 看到的不再是同一个序，ISR 也可能在载荷
  只写了一半时开始发送。
- 但也不要为了保险把它放到很低的优先级：数值越大，同一级以下还有多少中断可以插在
  前面就越难估，应答会被推迟，直接吃掉 t_A 预算（COM3 下 t_A 约 43 µs），并且与
  `request_service()` 的即时性要求冲突。就放在这一级。

把数据中断放在这一级还带来一个直接好处：**数据 ISR 里可以合法调用
`vTaskNotifyGiveFromISR()`**，端口在同一个 handler 里完成"跑一次泵 + 唤醒主泵任务"，
不需要额外的软件中断或标志轮询。

代价在任务侧：任何 `taskENTER_CRITICAL()`（库的以及应用/RTOS 自己的）都会把数据
中断推后。因此**必须实测任务侧最坏的中断关闭时长，并证明它满足 t_A**。见下文
"测量中断关闭窗口"——这一项是强制验收项，不是建议。

Timer A 与 Timer B 的相位也归这条契约管。`iolink_dll_process_isr()`（数据中断）拥有
RX 组装状态（`isr_rx_buf`、`isr_rx_cnt`、`isr_rx_acc`、`isr_rx_expect`）；Timer A
（`iolink_dll_on_rx_timeout()`）与 Timer B（`iolink_dll_on_stack_tick()`）是进入同一个
DLL 上下文的独立入口。超时处理器在一段短临界区里复位 `isr_rx_cnt`/`isr_rx_expect`，
但这只保证它对"被它抢占的泵"是原子的：一个优先级高于数据中断的超时向量仍然可以在
两个接收八位组之间插进来，在半个帧上重新同步，而库无法察觉。

因此：**把数据中断与 Timer A/B 配置在同一优先级，或让它们走同一个向量**（一个
handler 按标志分发）。同一优先级意味着两者互不抢占，由 NVIC 排队，半帧撕裂不会
发生。MCU 做不到任何一条时，端口必须自己串行化入口：例如在泵运行期间屏蔽 Timer A，
在 `iolink_dll_process_isr()` 返回之后应用挂起的超时，或干脆把超时服务放进同一个
handler。绝不能让 Timer A 在 M-sequence 中间抢占数据泵。

#### 验证

- `tests/test_port_capabilities.c` 在矩阵的 `ISR`（`host_default`）与 `SMP`
  （`host_smp_split`）行运行。`SINGLE` 只作为库行（`target_minimal`）构建，
  那里没有测试二进制。
- `tests/test_port_freertos.c` 用一份最小 FreeRTOS 桩验证上面那个端口头文件：
  内置开关 `IOLINK_PORT_FREERTOS` 确实接管、token 的"原样交回"与嵌套，以及发布字
  宏在 `__atomic_*` 上的读写往返。
- `tools/check_port_critical_seam.sh` 钉住四条组合：两种启用方式都接管、默认构建
  回落到弱符号、"声明了宏接管却缺宏"的翻译单元**编译失败**、`SINGLE` 档不引用任何
  临界区符号。
- `tools/build_matrix.sh` 构建 `SINGLE` 与 `SMP` 档，并检查 `SINGLE` 的库归档里
  **没有未定义的 `iolink_critical_*` 符号**。
- `./tools/gates.sh build test` 与 `./tools/gates.sh matrix` 是任何触及这些开关的
  改动的交付门禁。

### 统计计数器

`IOLINK_STATS_MODE` 选择 DLL 计数器如何在两个上下文之间共享：

| 模式 | 行为 | 成本 |
| :--- | :--- | :--- |
| `SHARED`（默认） | 一组计数器，两个上下文共同自增；一次在加载与存储之间被抢占的自增可能丢失（仅诊断） | 无 |
| `SPLIT` | ISR 自己一组计数器（`shared.b_isr_stat`），`iolink_dll_get_stats()` 返回两者之和 | 一组计数器的 RAM |

两种模式都不为计数器取临界区。`SPLIT` 通过给每个上下文一组自己的计数器，消除了
同一计数器上的双写者自增，因此一次自增不会再因为被抢占的加载/存储对被丢掉。它
**不是**通用的并发修复：`iolink_dll_get_stats()` 仍然不加锁地读另一个上下文的那组
计数器，所以一次快照可能混合不同时刻的值，其余每个共享字段（状态、活动时间戳、
发布字、暂存槽）都仍然遵守上文描述的单写者与屏障规则。`SPLIT` 由
`tests/test_stats_split.c` 与 `host_smp_split` 矩阵配置验证，后者用分上下文计数器
和 SMP 屏障跑完整套件。

### 测量中断关闭窗口

临界区契约是一个上界，而且数据中断与任务侧的临界区共享同一条优先级通道：任何
`taskENTER_CRITICAL()` 都会推后数据泵。因此必须在目标板上实测，而不是读代码，
并且把结果当作**交付条件**：

- 在 `iolink_critical_enter()`/`iolink_critical_exit()` 里翻转一个空闲 GPIO，用示波器
  或逻辑分析仪抓最宽的脉冲；
- 或在进入时读 `DWT->CYCCNT`、把最大差值存在一个应用可打印的变量里；
- 板上有 trace 单元（ETM/ITM）时也可以用它。

预算：数据中断必须在 t_A 内开始应答，COM3 下约 43 µs（一个位约 4.3 µs）。最坏值
要明显低于它，并且在往临界区里增加任何调用之后重新测量。同一个测量也覆盖应用的
`taskENTER_CRITICAL()` 段——它们与库的临界区一样会推迟数据泵。

运行期指标是 `iolink_device_service_lag()`：它等于"ISR 已服务的 MasterCycle 数 −
主泵已记账的周期数"。稳态应当为 0；持续增长说明主泵没拿到 CPU（被更高优先级任务
或过长的中断关闭窗口挤掉），此时线上应答仍然正确（ISR 负责），但事件窗口、
master-lost 判定与应用回调都会滞后。

### 参数持久化（应用负责）

库不提供 NVM 后端，也不规定记录格式或区域布局：`iolink_device_config_t` 中没有
存储回调。参数通过 OD 表项直接绑定应用变量，库在每次写入生效后调用表项的
`on_change`，应用据此决定是否以及何时写自己的 NVM（立即、合并或延迟）。上电时
应用先把 NVM 中的值填回这些变量（包括标签缓冲），再调用 `iolink_device_init()`；
库不读取 NVM。

DS 是 `IOLINK_OD_STORAGE_DS` 表项的投影：上传内容由当前值实时序列化，不占用
NVM。`DS_UPLOAD_FLAG` 的掉电保存由 `iolink_device_config_t::ds_flag_persist`
交给应用，传 NULL 表示该标志只存 RAM。三个标签 0x0018-0x001A 也由应用以
`IOLINK_OD_STORAGE_BYTES` 表项提供。

`on_change` 是提交后通知，不能否决写入；需要拒绝时使用 `validate`。DS 下载的两阶段
语义和 flag 钩子的触发时机见 [STORAGE.md](STORAGE.md)。

## CMake 集成

### 方案一：把平台加进 iolinki 的 CMake

编辑 `CMakeLists.txt`：

```cmake
elseif(IOLINK_PLATFORM STREQUAL "STM32")
    target_sources(iolinki PRIVATE
        src/platform/stm32/phy_stm32.c
    )
    target_link_libraries(iolinki PRIVATE stm32_hal)
endif()
```

构建（需要先把上面的分支加进 `CMakeLists.txt`；仓库自带的 CMake 只处理 `LINUX`
与 `BAREMETAL`）：

```bash
cmake -B build -DIOLINK_PLATFORM=STM32
cmake --build build
```

### 方案二：把 iolinki 作为子模块

在你自己的 `CMakeLists.txt` 里：

```cmake
add_subdirectory(external/iolinki)

add_executable(my_app
    src/main.c
    src/phy_custom.c
)

target_link_libraries(my_app PRIVATE iolinki::iolinki)
```

`iolinki::iolinki` 会把影响布局的宏（`IOLINK_STATS_MODE`、`IOLINK_ISR_RX_MODE`、
`IOLINK_ISR_TX_MODE`、`IOLINK_PHY_FEATURE_TX_BUSY`）作为 PUBLIC 定义传给你，因此
应用与库分配的是同一个 `iolink_device_ctx_t` 布局。

### 方案三：原生 IDE（IAR、Keil、厂商 IDE）

协议栈是 C99，可以直接作为源文件加进原生 IDE 工程；本仓库没有验证过的 EWARM
板级工程。把 `include/` 作为包含路径，源文件列表取 `CMakeLists.txt` 里的核心列表，
把 Linux 的时间源与平台源替换成你自己的实现。物理目标要排除 `phy_virtual.c` 与
Linux 源；自己提供强符号平台钩子时也排除 `platform.c`，并提供
`iolink_platform_critical_sections_ready()` 返回 0。时间源通过
`config.app->time_us` 提供，临界区符号按 `include/iolinki/port.h` 声明（或用宏接管），
参数持久化钩子（OD 表项的 `on_change` 与 `iolink_device_config_t::ds_flag_persist`）
由应用提供。库与应用的每个编译单元必须使用同一组配置宏，启动文件与链接脚本要与
实际 MCU 匹配；GCC 构建成功不能证明 IAR 兼容。

## RTOS 集成

### FreeRTOS：由返回值驱动的事件循环

`iolink_device_process()` **返回**下一次必须调用它的相对时间，因此任务阻塞在
"任务通知或截止时间"上即可，不需要固定周期轮询：

```c
#include "FreeRTOS.h"
#include "task.h"
#include "iolinki/device.h"
/* 整个构建加 -DIOLINK_PORT_FREERTOS=1，由 port.h 条件包含端口头；
   这里显式 include 只是为了拿到它的宏名，并非必需 */

static iolink_device_ctx_t g_ctx;
static TaskHandle_t g_pump_task;

/* PHY vtable：由板级适配器定义（不携带上下文），配置只在生命周期内保存它的指针。 */
extern const iolink_phy_api_t* g_phy;

static const iolink_stack_config_t g_stack = {
    .m_seq_type = IOLINK_M_SEQ_TYPE_2_V,
    .min_cycle_time = 20U,
    .pd_in_len = 2U,
    .pd_out_len = 2U,
    .od_width = 2U, /* 必须显式给出 1/2/8/32；0 会被初始化拒绝 */
    .idle_timeout_ms = 0U, /* 0 = 关闭 1 s 静默诊断窗口，主泵才可能报 FOREVER */
    .fault_poll_ms = 0U,   /* 0 = 只在泵已运行时采样 PHY 故障位 */
};
static const iolink_device_info_t g_identity = {
    .vendor_id = 1234U,
    .device_id = 5678U,
    .revision_id = IOLINK_REVISION_ID_1_1, /* 必填，见 API_INTEGRATION */
};
static const iolink_device_app_t g_app = {.self = NULL, .time_us = app_time_us};
static const iolink_device_config_t g_cfg = {
    .phy = g_phy, .stack = &g_stack, .app = &g_app, .device_info = &g_identity};

/* 只有一个任务调用 API：协议栈只有一个主上下文调用者。 */
static void pump_task(void* arg)
{
    (void) arg;
    if (iolink_device_init(&g_ctx, &g_cfg) != 0) {
        /* 处理初始化错误，不要继续跑泵 */
    }

    for (;;) {
        /* 1. 排空：NOW 表示还有活，立刻再来一轮，不要睡。 */
        uint32_t delay_ms;
        while ((delay_ms = iolink_device_process(&g_ctx)) == IOLINK_PUMP_NOW) {
        }

        /* 2. 睡到"下一次必须调我"或外部中断唤醒。
         *    0 tick 的等待会让 ulTaskNotifyTake 立即返回，因此换算必须是向上取整。 */
        (void) ulTaskNotifyTake(pdTRUE, pump_ms_to_ticks_ceil(delay_ms));
    }
}

int main(void)
{
    xTaskCreate(pump_task, "IOLink", 512U, NULL, 2U, &g_pump_task);
    vTaskStartScheduler();
}
```

毫秒→tick 的换算是调用方的调度策略，库不提供 helper。可以照抄下面这份
（放在你自己的端口代码里）：

```c
static TickType_t pump_ms_to_ticks_ceil(uint32_t delay_ms)
{
    if (delay_ms == IOLINK_PUMP_FOREVER) {
        return portMAX_DELAY;
    }
    const uint64_t hz = (uint64_t) configTICK_RATE_HZ;
    /* 先拆整秒与余数，避免 delay_ms * hz 在乘法处溢出。 */
    uint64_t ticks = (uint64_t) (delay_ms / 1000U) * hz;
    const uint32_t rest_ms = delay_ms % 1000U;
    if (rest_ms != 0U) {
        ticks += ((uint64_t) rest_ms * hz + 999U) / 1000U;
    }
    if (ticks == 0U) {
        return (TickType_t) 1U;
    }
    return (ticks >= (uint64_t) portMAX_DELAY) ? portMAX_DELAY : (TickType_t) ticks;
}
```

数据中断负责组帧，并在本次进入产生主上下文工作时唤醒任务：

```c
void USART2_IRQHandler(void) /* PHY 数据中断，优先级见上一节 */
{
    BaseType_t woken = pdFALSE;
    if (iolink_device_process_isr(&g_ctx)) {
        vTaskNotifyGiveFromISR(g_pump_task, &woken);
    }
    portYIELD_FROM_ISR(woken);
}
```

只用 DLL 层（`include/iolinki/dll.h`）的端口不受这套调度影响：
`iolink_dll_process()` 仍然返回 `void`，`iolink_dll_process_isr()` 同样返回
`void`——返回值是**设备层**的调度契约，`iolink_dll_process()` 不替你聚合截止时间。
需要同样的行为时用设备层入口。

这里有几个不显然但必须遵守的点：

- **为什么不用 `pdMS_TO_TICKS()`**。它向下取整：`configTICK_RATE_HZ < 1000` 时
  `pdMS_TO_TICKS(1)` 为 0，`ulTaskNotifyTake(pdTRUE, 0)` 立即返回，把"按截止时间
  睡眠"退化成忙等；`pdMS_TO_TICKS(0xFFFFFFFF)` 还会在乘法处溢出。上面那份
  `pump_ms_to_ticks_ceil()` 先摘出 `IOLINK_PUMP_FOREVER`（映射为
  `portMAX_DELAY`），其余按 tick 向上取整且最少 1 个。它是调用方的策略，
  所以库不提供——复制到自己工程里即可。
- **返回值是上限建议，不是下限**。提前唤醒并再次调用永远安全，只是这一轮很可能
  又返回同一个值。因此不能用它做"必须恰好睡这么久"的假设。
- **通知不能省**。主泵在无事可做时报 `IOLINK_PUMP_FOREVER`，之后再产生的任何
  主上下文工作（邮箱帧、ISDU 写请求、Timer A 到期……）只能靠中断唤醒。凡是能在
  主泵入睡之后产生这类工作的中断，都必须在 handler 里 notify，否则主泵会一直睡下去：
  库只能给出时间上限，不能替你发通知。`iolink_device_process_isr()` 的返回值就是
  "本次进入产生了主上下文工作"，直接用它决定是否 notify。
- **`idle_timeout_ms` 与 `fault_poll_ms` 是功耗开关**。两者默认都是 0。打开
  `idle_timeout_ms` 等于给 1 s 静默诊断窗口常驻周期唤醒（该定时器每周期重装），
  打开 `fault_poll_ms` 等于给 PHY 故障位采样一个固定节拍；它们都会让主泵无法长时间
  阻塞，需要把这些唤醒计入功耗预算。
- **端口无法提供某个中断时**，把 timeout 上限压到本地轮询间隔：
  `min(delay, poll)`。这是端口的显式选择，不是库的默认行为——库没有相应配置项。
  `examples/stm32g0_tiol112/main.c` 与 `examples/host_demo` 就是这么做的。
- **Timer A/B 必须被转发到库**。PHY 提供 `response_timer_*` / `stack_timer_start`
  钩子时，对应的中断要分别转给 `iolink_dll_on_rx_timeout()` 与
  `iolink_dll_on_stack_tick()`（`include/iolinki/dll.h`）。特别是提供
  `stack_timer_start` 的 PHY：`iolink_device_process()` 只在
  `iolink_dll_take_service_window()` 授权后才推进，没有 Timer B 转发时它会一直返回
  `IOLINK_PUMP_FOREVER`，看起来就像主泵睡死。

### SIO 唤醒必须有自己的锁存边沿中断

`IOLINK_TIMER_T_WU`（唤醒后首帧窗口，默认 80 µs）与 `IOLINK_TIMER_T_PD` 是**窗口
门控**：它们只影响主泵何时被允许推进邮箱，到期本身不会唤醒任何任务——库不做
中断，也不轮询硬件定时器。主泵被门控挡住时返回该窗口的剩余时间，那只是"下次再来"
的上限。

因此 SIO 的唤醒事件必须来自硬件：PHY 的唤醒中断（C/Q 上的唤醒脉冲）或数据中断。
80 µs 的脉冲远短于任何任务调度周期，端口**必须**在 IRQ 里锁存它（标志位或
EXTI 边沿锁存），再让主泵通过 `phy->detect_wakeup()` 或自己端口的状态读取它。
`examples/stm32g0_l6362a_raw/phy_l6362a_raw.c` 里的 `s_wake_latched` 与
`l6362_detect_wakeup` 就是这个形状：IRQ 只置标志，握手细节留给 DLL。

如果端口既没有唤醒 IRQ 也没有数据 IRQ，主泵只能按 `min(delay, poll)` 轮询，唤醒
延迟就等于轮询间隔——那时必须确认这个延迟仍满足主站的唤醒时序要求。

### 裸机

```c
#include "iolinki/device.h"

static iolink_device_ctx_t g_ctx;

int main(void)
{
    board_init(); /* 1 MHz 自由运行计数 + 数据中断（含唤醒/故障中断） */

    if (iolink_device_init(&g_ctx, &g_cfg) != 0) {
        for (;;) {
        }
    }

    for (;;) {
        /* 有活就连续跑完，不睡也不推进时间。 */
        uint32_t delay_ms;
        while ((delay_ms = iolink_device_process(&g_ctx)) == IOLINK_PUMP_NOW) {
        }

        /* 裸机没有可阻塞的任务原语，因此把库给的上限压到本地轮询间隔；
         * 这是端口的显式选择，见 BOARD_PUMP_POLL_MS。 */
        if ((delay_ms == IOLINK_PUMP_FOREVER) || (delay_ms > BOARD_PUMP_POLL_MS)) {
            delay_ms = BOARD_PUMP_POLL_MS;
        }
        board_wait_ms(delay_ms); /* oneshot 定时器 + __WFI()，中断照常唤醒 */
    }
}

/* 数据中断里同样跑 ISR 泵；裸机没有任务可通知，醒来由中断完成。 */
void USART2_IRQHandler(void)
{
    (void) iolink_device_process_isr(&g_ctx);
}
```

`BOARD_PUMP_POLL_MS` 与 `board_wait_ms()` 是端口的实现，不是库接口；
`examples/stm32g0_tiol112/main.c` 的 `BOARD_PUMP_POLL_US` 与
`examples/bare_metal_app/src/main.c` 的 `BARE_METAL_POLL_TICK_MS` 是同一模式的
两个实例。

注意那个上限只决定"最迟多久看一次"，不是协议节拍：SysTick 的 1 ms 节拍可以作为
兜底，但 COM3 的 t_A 约 43 µs，协议时序完全由数据中断加 ISR 泵保证。

## 内存预算

<a id="memory-budget"></a>

没有动态分配：每个字节都住在应用分配的上下文里。下面的数字是 64 位宿主、默认缓冲
（`include/iolinki/config.h`）下的 `sizeof` 实测值。`tests/test_ctx_sizes.c` 在构建期
钉住这些值，包括每个工作区缓冲的容量和 `iolink_phy_api_t` 的尺寸，所以**测试是权威**：布局或缓冲默认值变化会
让 CI 失败，直到测试与本节一起移动。32 位目标更小（指针 4 字节）；用自己的构建
实测（本节末尾的探针），不要相信算术推导。

### 上下文（静态 RAM）

每个设备一个 `iolink_device_ctx_t`。它内嵌 `iolink_dll_ctx_t`，后者内嵌 ISDU、
事件与 Data Storage 上下文——这些行是嵌套关系，不要相加。

| 组成 | 字节 | 内容 |
| :--- | ---: | :--- |
| `iolink_device_ctx_t` | 5112 | 应用分配的那个对象（下面全部包含在内） |
| `iolink_dll_ctx_t` | 4928 | DLL 状态、定时器、应答计划表（40 × 24 B，四个状态切片）、帧邮箱 |
| `iolink_isdu_ctx_t` | 1616 | 传输状态、两个请求槽发布字、DPP1 映像、内嵌 ISDU scratch（1295 B） |
| `iolink_events_ctx_t` | 504 | 事件队列、生命周期记录、双事件内存映像、ISR 复位握手 |
| `iolink_ds_ctx_t` | 344 | DS 状态、缓冲指针、OD 集合、内嵌下载暂存 |
| `iolink_phy_api_t` | 104（`.rodata`） | 驱动 vtable；配置里只有它的指针占 RAM |

上表是默认档位（RX/TX BYTE、`IOLINK_STATS_SHARED`、两个 PD-in 缓冲）。八个宿主
组合全部实测如下（DLL / 设备上下文）：

| RX / TX | PD-in 缓冲 | SHARED dll / device | SPLIT dll / device |
| :--- | ---: | ---: | ---: |
| BYTE / BYTE | 2 | 4928 / 5112 | 4944 / 5128 |
| BYTE / FRAME | 3 | 4992 / 5176 | 5008 / 5192 |
| FRAME / BYTE | 2 | 4864 / 5048 | 4880 / 5064 |
| FRAME / FRAME | 3 | 4928 / 5112 | 4944 / 5128 |

`IOLINK_STATS_MODE=IOLINK_STATS_SPLIT` 在这些档位上增加 16 字节。
`IOLINK_PD_IN_BUFFERS` 只在"TX FRAME 且没有 `tx_busy()` 钩子"时是 3（第三个缓冲
吸收跨 DMA 传输持有的租约）；`-DIOLINK_PHY_FEATURE_TX_BUSY=1` 的 FRAME/FRAME 是
**4864 / 5048**。

BYTE/BYTE 与 FRAME/FRAME 恰好相同是巧合：FRAME 的 PD-in 缓冲多 65 字节，而
`iolink_dll_isr_t` 少 64 字节，结构对齐吸收余量。换任何一行都请重新实测，不要在这
张表上做算术。

DLL 状态由 `iolink_dll_ctx_t` 内的两个兄弟对象拥有（带共享区的
`iolink_dll_main_t`，以及 `iolink_dll_isr_t`）；两者在同一块分配里，并且共享区是
`iolink_dll_ctx_t` 的首成员、ISR 状态紧随其后——
`tools/check_ownership.sh` 在主上下文翻译单元引用 ISR 独占字段时会让构建失败。

### 工作区与单项成本

传输 scratch 不进入长期状态。可选的 `iolink_workspace_t`
（`include/iolinki/workspace.h`）容纳 ISDU 请求槽、载荷、应答与成帧缓冲以及
`ds_stage`，合计 **1551 B**；每个区域的精确布局由 `tests/test_ctx_sizes.c` 断言。
应用可以把它放在 DTCM 或外部 RAM：

```c
static iolink_workspace_t g_ws;                 /* 或 IOLINK_WORKSPACE_DECLARE */
iolink_device_config_t cfg = { ... };
cfg.workspace = &g_ws;                          /* 绑定 scratch */
iolink_device_init(&ctx, &cfg);
```

`NULL`（或零值字段）表示"使用上下文内嵌的 scratch"；每个上下文因此自带 fallback
缓冲，`iolink_device_get_workspace()` 返回 `NULL`。`IOLINK_WORKSPACE_EMBEDDED=0`
时没有 fallback：上下文只保留指针，缺少工作区时 `iolink_device_init()` 返回
`IOLINK_DEVICE_INIT_ERR_WORKSPACE`。这是小 MCU 路径——在同一台 64 位宿主上，默认
上下文从 5240 降到 **3688 B**（`iolink_isdu_ctx_t` 1616→320，`iolink_ds_ctx_t`
344→88），工作区作为独立的 1551 B 对象搬到 DTCM/CCM。在此基础上再缩小缓冲
（`IOLINK_ISDU_BUFFER_SIZE=64`、`IOLINK_DS_IMAGE_MAX=64`）得到内嵌 4088 B，
或外置工作区 3688 B 加 399 B 工作区；矩阵编译该配置，但 `test_ctx_sizes.c` 不钉它。

各项默认成本，宏值与 CMake 选项见 [feature-trimming](feature-trimming.md)：
`IOLINK_ISDU_BUFFER_SIZE` 1295 B（请求 2 × 262 + 载荷 256 + 应答 256 + 成帧 259）；
`IOLINK_PD_IN_MAX_SIZE` 130 B（2 个应答缓冲各 65 B；3 个时 195 B），
`IOLINK_PD_OUT_MAX_SIZE` 32 B，它同时决定 ISR 载荷/RX 缓冲与邮箱记录的大小；
`IOLINK_MBX_SLOTS` 280 B（4 × 70 B）；`IOLINK_REPLY_PLAN_SLOTS` 960 B
（40 × 24 B，64 位宿主；32 位目标为 640 B，即 40 × 16 B）；`IOLINK_DS_IMAGE_MAX` 256 B；`IOLINK_EVENT_QUEUE_SIZE` 随队列、
待决记录与两个 19 字节 Table 58 映像伸缩。

布局上还挂着两条规则：成帧的 ISDU 应答缓冲只有**一份**，以
`{len=0, busy=1}` 加代号的租约发布，因此应用代码不能跨调用保存它的指针；
`iolink_ds_ctx_t` 不带常驻映像——上传、`Data_Storage_Size` 与
`Parameter_Checksum` 都按需序列化，`ds_stage` 只是原子下载暂存。机制见
[CODE_FLOW](CODE_FLOW.md) 与 [STORAGE](STORAGE.md)。

### 栈深度

`tools/stack_report.py` 用 `arm-none-eabi-gcc -fstack-usage -fcallgraph-info=su`
编译每个 `src/*.c`，把结果提交到 `tools/stack_baseline.json`；`perf` 组用 `--check`
把关，JSON 是权威——主上下文最坏路径约 **832 B**，ISR 最坏路径约 **528 B**，
合计约 **1360 B**。数据 ISR 可以在主路径的任意一点抢占，因此任务栈按合计值规划，
再叠加启动与 RTOS 上下文切换的开销（间接调用按固定的 64 字节余量截断，并逐条列在
JSON 里）。

`iolink_device_process` 必须在恰好一个任务里运行，并且必须是唯一的主上下文调用者：
其他任务不得调用 API，需要通知协议栈的任务改为投递标志或队列项。临界区映射到快速的
IRQ 屏蔽例程，事件存储住在 `iolink_events_ctx_t` 里，绝不放在任务栈上。

### ROM

`tools/size_matrix.py` 用一个最小设备应用链接全部库源，把段尺寸
（`text` + `rodata` + `data`）记进 `tools/size_baseline.csv`（arm-none-eabi-gcc）
与 `tools/size_baseline.atfe.csv`（clang，参考固件使用的编译器）。`c1_full` 行是
探针应用能到达的整个协议栈，不含收发器驱动，构建时带
`-DIOLINK_LOG_COMPILE_LEVEL=0`：

| 工具链 | CSV 行 | text | rodata | data | ROM 合计 |
| :--- | :--- | ---: | ---: | ---: | ---: |
| arm-none-eabi-gcc 15.3.1 | `tools/size_baseline.csv` | 25736 | 3001 | 0 | **28737 B ≈ 28.1 KiB** |
| clang 23.1.0 (ATFE) | `tools/size_baseline.atfe.csv` | 28400 | 3117 | 0 | **31517 B ≈ 30.8 KiB** |

开 LTO 后同一行是 26892 B（gcc）与 30937 B（clang）。体积是信息性指标：
`--check` 把所有超出容差的测量汇总成**一行**输出并返回 0，**不是硬性门限**；只有基线过期
或畸形（矩阵与基线行不再对应、缺行或重复键）或 `.data` 非零（出现初始化全局
变量）才算失败，`--selftest` 证明比较逻辑仍能识别超预算、接受真实缩减并拒绝
重复键。`--table` 打印矩阵，
`IOLINKI_SIZE_TOOLCHAIN=gcc` 选择 GNU 的数字；两个工具链不可比较。两者都是
**ROM 预算而不是诊断预算**——保留日志的设备是为格式字符串付费的
（`IOLINK_LOG_COMPILE_LEVEL`、`iolink_log_sink_t`），那是它的选择。`src/crc.c` 的
校验和是实时计算的，没有需要计入的常量表。

### 裁剪

要适配小 MCU：降低 `IOLINK_ISDU_BUFFER_SIZE`（没有大传输时 64 或 32 字节）与
`IOLINK_DS_IMAGE_MAX`；把 PD 尺寸设成设备实际使用的值，事件队列压到 1-2 项；
没有备份时用 `-DIOLINK_FEATURE_DATA_STORAGE=OFF` 构建；用
`IOLINK_WORKSPACE_EMBEDDED=0` 加一个应用工作区；用 `-Os`（或 `-Oz`）编译，打开
`-flto`，并用 `-ffunction-sections -fdata-sections --gc-sections` 让链接器回收。
要实测而不是估算，从宿主探针打印 `sizeof(iolink_device_ctx_t)`、
`sizeof(iolink_dll_ctx_t)` 与 `sizeof(iolink_workspace_t)`；GCC 工具链上再跑
`size -A libiolinki.a`。

## 硬件要求

### 最低 MCU 规格

不存在单一的 RAM/Flash 最小值：数字取决于特性集与传输 scratch 放在哪里。请使用
实测表格，而不是一个头条数字。

- **CPU**：16 MHz+ ARM Cortex-M0 或同等级别
- **RAM**：一个 `iolink_device_ctx_t`（64 位宿主、默认缓冲下 5240 字节）加上应用
  自己的缓冲与任务栈；外置工作区构建把 1551 字节的 scratch 移出上下文（上下文降到
  3688 字节）。见[内存预算](#memory-budget)。
- **Flash**：完整协议栈与裁剪后的最小构建按配置实测在
  `tools/size_baseline.atfe.csv`（GNU 工具链见 `tools/size_baseline.csv`）；读你
  自己配置对应的行并留出余量。两个基线都带 `-DIOLINK_LOG_COMPILE_LEVEL=0`，所以
  日志字符串是额外开销。
- **外设**：1 路固定到构建期 `IOLINK_COM` 速率的 UART，以及使用 ISR 泵时的数据
  中断源；SIO 需要 C/Q 唤醒中断（见"SIO 唤醒必须有自己的锁存边沿中断"）

### 推荐的 MCU 系列

- **STM32**：F0、F1、F4、L4、G0 系列
- **NXP**：LPC、Kinetis、i.MX RT 系列
- **Nordic**：nRF52、nRF53 系列
- **Microchip**：SAM、PIC32 系列

## 调试

### 日志

协议栈内置打印点，汇点由运行期注入：初始化时设置
`iolink_device_app_t::log_write`（它的 `self` 参数是 `app->self`）与
`config.log_level`。全零的汇点是静默的。`IOLINK_LOG_ENABLE_ISR=1` 时，汇点在
`iolink_device_init()` 返回后固化（之后再调用 `iolink_device_set_log()` 是空操作，
因为数据 ISR 读的是同一组汇点字段）；默认构建没有 ISR 读者，主上下文可以随时重绑。
库不负责格式化：格式化和传输由回调负责，参数只在运行期阈值放行后才会求值。ISR
打印点使用单独的 `IOLINK_LOG_ISR_*` 家族，且必须指向非阻塞、ISR 安全的汇点。设备
只有一个汇点（`shared.c_log`）；ISDU、DS 与事件引擎只保存指向它的指针，因此直接
驱动这些模块的调用方要把自己的 `ctx->log` 指向一个汇点（NULL = 静默）。ISR 打印点
还额外要求 `IOLINK_LOG_ENABLE_ISR=1`。见 `include/iolinki/log.h` 与
[API_INTEGRATION 3](API_INTEGRATION.md#3-设备配置参考)。

宿主侧 `phy_virtual` 示例仍然直接用 `printf()`；真实端口把汇点接到自己的 UART 或
RTOS 日志器：

```c
#include <stdarg.h>
#include <stdio.h>

struct iolink_app { int unused; };
static struct iolink_app g_app_state;

static void port_log(iolink_app_t* self, iolink_log_level_t level, const char* format, ...)
{
    (void) self;
    (void) level;
    va_list args;
    va_start(args, format);
    (void) vprintf(format, args);
    va_end(args);
}

static const iolink_device_app_t app = {
    .self = (iolink_app_t*) &g_app_state,
    .time_us = app_time_us,
    .log_write = port_log,
};
config.app = &app;
config.log_level = IOLINK_LOG_LEVEL_INFO; /* SILENT 关闭输出 */
```

### 常见问题

1. **完全不通**：检查 UART 波特率（`IOLINK_COM_HZ`）与引脚配置
2. **CRC 错误**：确认字节序与时序；确认时间源真的是微秒而不是由毫秒派生
3. **偶尔撕裂的状态机或迟到应答**：数据中断的 NVIC 优先级高于
   `configMAX_SYSCALL_INTERRUPT_PRIORITY`（数值更小），临界区挡不住泵；也可能是
   Timer A 在 M-sequence 中间抢占。见"中断优先级与向量契约"。
4. **主泵跟不上**：读 `iolink_device_service_lag()`。持续增长说明任务被更高优先级
   任务或过长中断关闭窗口挤掉（请按"测量中断关闭窗口"实测）；此时线上应答仍然由
   ISR 给出。
5. **主泵睡死**：它报了 `IOLINK_PUMP_FOREVER` 之后产生的那些工作没有中断去 notify，
   或者端口把 `min(delay, poll)` 的轮询间隔设得过长。
6. **栈溢出**：加大任务栈（见[内存预算](#memory-budget)）
7. **唤醒检测不到**：SIO 唤醒依赖 IRQ 里的锁存，主泵读不到已经在 80 µs 内结束的
   脉冲。

## 在新平台上测试

1. **构建测试**：确认可以编译；端口引入了开关或 `#if` 时再跑
   `./tools/build_matrix.sh`
2. **PHY 测试**：先做 UART 环回
3. **CRC 测试**：跑 CRC 单元测试
4. **集成测试**：跑端到端设备套件（`ctest -R conformance_device`）
5. **硬件测试**：接真实 IO-Link 主站，并实测 t_A 与中断关闭窗口

改动需要过哪些门禁列在 [TESTING.md](TESTING.md)；任何新增的 `IOLINK_*` 开关或
`#if` 都必须过编译矩阵。

## 示例端口

参考实现见 `src/platform/`：

- `linux/` —— 基于 POSIX（开发用）
- `baremetal/` —— 无操作系统示例

更完整的设备侧集成见 `examples/stm32g0_tiol112/`（裸机、真实微秒时钟、由返回值
驱动的主循环）、`examples/stm32g0_l6362a_raw/`（裸 RX/TX 八位组 + 唤醒锁存）与
`examples/event_driven_host/`（事件循环的宿主版，无 RTOS 依赖）。

## 贡献端口

把 iolinki 移植到新平台后，欢迎贡献回来：

1. 新建 `src/platform/<platform>/`
2. 实现 PHY、时间源与平台原语
3. 加入 CMake 支持
4. 记录硬件要求
5. 提交 pull request

## 支持

需要移植协助时，在 GitHub 上开 issue，并附上：

- 目标平台与 MCU
- RTOS（如果用到）
- 编译器工具链
- 错误信息或构建日志
