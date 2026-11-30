# Transport the suite is built against (defined by the top-level CMakeLists).
# The mock PHY and the expected-frame assertions are transport neutral; only
# the targets that pin a BYTE transport contract (see iolink_test(BYTE_ONLY))
# are dropped for FRAME.
if(NOT IOLINK_TEST_TRANSPORT STREQUAL "BYTE" AND NOT IOLINK_TEST_TRANSPORT STREQUAL "FRAME")
    message(FATAL_ERROR "IOLINK_TEST_TRANSPORT must be BYTE or FRAME")
endif()

message(STATUS "Unit suite transport: ${IOLINK_TEST_TRANSPORT}")

# The transport label must match the ISR granularity the sources were actually
# compiled with; a mismatch would run BYTE tests under a "FRAME" row. The probe
# only has to compile.
add_executable(iolink_test_transport_probe transport_probe.c)
target_compile_definitions(iolink_test_transport_probe PRIVATE
    IOLINK_TEST_EXPECT_${IOLINK_TEST_TRANSPORT}=1)

# The suite is built from the same library sources, so the transport comes from
# the compile definitions (IOLINK_ISR_RX_MODE/IOLINK_ISR_TX_MODE) of the build.
# test_capability/test_profile_abi pin the compiled-in profile, so a mismatched
# -DIOLINK_TEST_TRANSPORT fails there instead of silently testing the wrong one.

# One test target: executable, link line and ctest registration in a single
# place. LIBS defaults to iolinki. CMOCKA links the cmocka runtime and, unless
# NO_HELPERS is given, also compiles test_helpers.c into the target.
# BYTE_ONLY marks a target whose assertions pin a BYTE transport contract; it
# is not built when the suite runs on the FRAME transport.
function(iolink_test)
    cmake_parse_arguments(T "CMOCKA;NO_HELPERS;NO_IOLINKI;BYTE_ONLY" "NAME;C_STANDARD;TIMEOUT"
        "SOURCES;DEFS;INCLUDES;LIBS" ${ARGN})
    if(T_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "iolink_test(${T_NAME}): unknown arguments: ${T_UNPARSED_ARGUMENTS}")
    endif()
    if(NOT T_NAME OR NOT T_SOURCES)
        message(FATAL_ERROR "iolink_test: NAME and SOURCES are required")
    endif()
    if(T_BYTE_ONLY AND NOT IOLINK_TEST_TRANSPORT STREQUAL "BYTE")
        set_property(GLOBAL APPEND PROPERTY IOLINK_TEST_BYTE_ONLY_SKIPPED ${T_NAME})
        return()
    endif()

    set(sources ${T_SOURCES})
    if(T_CMOCKA AND NOT T_NO_HELPERS)
        list(APPEND sources test_helpers.c)
    endif()
    add_executable(${T_NAME} ${sources})
    if(T_CMOCKA)
        target_include_directories(${T_NAME} PRIVATE ${CMAKE_SOURCE_DIR}/src)
    endif()

    if(T_DEFS)
        target_compile_definitions(${T_NAME} PRIVATE ${T_DEFS})
    endif()
    if(T_INCLUDES)
        target_include_directories(${T_NAME} PRIVATE ${T_INCLUDES})
    endif()
    # The board example uses C11 _Static_assert for its transport contract.
    if(T_C_STANDARD)
        set_target_properties(${T_NAME} PROPERTIES
            C_STANDARD ${T_C_STANDARD}
            C_STANDARD_REQUIRED ON)
    endif()

    if(T_LIBS)
        set(libs ${T_LIBS})
    elseif(T_NO_IOLINKI)
        set(libs)
    else()
        set(libs iolinki)
    endif()
    if(T_CMOCKA)
        list(APPEND libs ${CMOCKA_LIBRARIES})
    endif()
    target_link_libraries(${T_NAME} ${libs})

    add_test(NAME ${T_NAME} COMMAND ${T_NAME})
    if(T_TIMEOUT)
        # A test that drives a hardware wait with a stalled mock timebase must
        # fail the suite instead of blocking ctest.
        set_tests_properties(${T_NAME} PROPERTIES TIMEOUT ${T_TIMEOUT})
    endif()
endfunction()

# CMocka is required for the suite; detect it before the first target so every
# iolink_test(... CMOCKA) gets a non-empty CMOCKA_LIBRARIES.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(CMOCKA QUIET cmocka)
endif()

# Fallback for systems without pkg-config or where it fails
if(NOT CMOCKA_FOUND)
    find_path(CMOCKA_INCLUDE_DIRS cmocka.h)
    find_library(CMOCKA_LIBRARIES cmocka)
    if(CMOCKA_INCLUDE_DIRS AND CMOCKA_LIBRARIES)
        set(CMOCKA_FOUND TRUE)
    endif()
endif()

if(CMOCKA_FOUND)
    message(STATUS "CMocka found: ${CMOCKA_LIBRARIES}")
    include_directories(${CMOCKA_INCLUDE_DIRS})
    # cmocka >= 2.0 marks the legacy type-generic macros (check_expected,
    # expect_value, ...) deprecated. The suite still supports older cmocka, so
    # keep the portable macros. The option is directory-wide, so it also covers
    # the fixture libraries built below.
    add_compile_options(-Wno-deprecated-declarations)
else()
    message(FATAL_ERROR
        "CMocka is required for the unit suite. Install libcmocka-dev (Debian) "
        "or cmocka (Arch), or configure with -DBUILD_TESTING=OFF for a "
        "library-only build.")
endif()

# Source-level generator gate (state-machine table, Mermaid/CSV and the
# transition table in docs/CODE_FLOW.md). It only reads the source tree, so it
# runs for every configuration, including the trimmed ones below.
find_package(Python3 QUIET)
if(Python3_FOUND)
    add_test(NAME dll_statemachine_gen_check
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/gen_dll_statemachine.py --check)
    add_test(NAME od_constructor_constraints
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/test_od_constructors.py
                     --cc ${CMAKE_C_COMPILER})
endif()

# Fixture over the same sources with extra compile definitions. Feature-trimmed
# builds need their own library because the full suite (and its helpers) assert
# the presence of the objects the switch removes.
function(iolink_trim_fixture name)
    add_library(${name} STATIC ${IOLINK_SOURCES})
    target_include_directories(${name} PUBLIC ${CMAKE_SOURCE_DIR}/include)
    target_compile_definitions(${name} PUBLIC ${ARGN})
endfunction()

# Minimal profile: every structural feature switch off, SINGLE concurrency and
# the smallest capacities (tools/matrix_configs.sh host_minimal). The full suite
# cannot run here, so this row registers exactly one contract test, which pins
# what a master still sees: init, STARTUP -> OPERATE, app OD read/write, PD
# exchange, and a spec error for each object the build removed.
if(NOT IOLINK_FEATURE_DATA_STORAGE AND NOT IOLINK_FEATURE_EVENTS
   AND NOT IOLINK_FEATURE_VALIDATE AND NOT IOLINK_FEATURE_SYSTEM_COMMAND
   AND NOT IOLINK_FEATURE_SIO AND NOT IOLINK_FEATURE_ACCESS_LOCKS
   AND NOT IOLINK_FEATURE_ERROR_COUNT)
    message(STATUS "Minimal-profile build: registering the minimal-profile contract only")
    iolink_trim_fixture(iolink_minimal_profile_fixture
        IOLINK_FEATURE_DATA_STORAGE=0 IOLINK_FEATURE_EVENTS=0
        IOLINK_FEATURE_VALIDATE=0 IOLINK_FEATURE_SYSTEM_COMMAND=0
        IOLINK_FEATURE_SIO=0 IOLINK_FEATURE_ACCESS_LOCKS=0
        IOLINK_FEATURE_ERROR_COUNT=0)
    # Cancel the row's values before selecting this profile's own: a matrix row
    # passes the capacities through CMAKE_C_FLAGS, which lands before target
    # compile options, and a second -D with a different value would be a
    # -Werror macro-redefined.
    target_compile_options(iolink_minimal_profile_fixture PUBLIC
        -UIOLINK_CONCURRENCY -DIOLINK_CONCURRENCY=IOLINK_CONCURRENCY_SINGLE
        -UIOLINK_ISDU_BUFFER_SIZE -DIOLINK_ISDU_BUFFER_SIZE=64
        -UIOLINK_PD_IN_MAX_SIZE -DIOLINK_PD_IN_MAX_SIZE=8
        -UIOLINK_PD_OUT_MAX_SIZE -DIOLINK_PD_OUT_MAX_SIZE=8
        -UIOLINK_MBX_SLOTS -DIOLINK_MBX_SLOTS=2
        -UIOLINK_REPLY_PLAN_SLOTS -DIOLINK_REPLY_PLAN_SLOTS=40)
    iolink_test(NAME test_minimal_profile
        SOURCES test_minimal_profile.c
        LIBS iolink_minimal_profile_fixture
        CMOCKA NO_HELPERS)
    return()
endif()

# The full suite exercises the untrimmed stack, but the switches still change
# what a master observes. Keep one contract test so "compiles" is not mistaken
# for "behaves".
if(NOT IOLINK_FEATURE_DATA_STORAGE OR NOT IOLINK_FEATURE_EVENTS)
    message(STATUS "Feature-trimmed build: registering the trimmed-behaviour contract only")
    iolink_test(NAME test_trimmed_contract SOURCES test_trimmed_contract.c CMOCKA NO_HELPERS)
    return()
endif()

# External-workspace profile: a second build of the sources without the
# embedded scratch, so the IOLINK_DEVICE_INIT_ERR_WORKSPACE rejection and the
# explicit-workspace path are compiled and executed (not only syntax-probed).
add_library(iolink_workspace_fixture STATIC ${IOLINK_SOURCES})
target_include_directories(iolink_workspace_fixture PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(iolink_workspace_fixture PUBLIC IOLINK_WORKSPACE_EMBEDDED=0)

iolink_test(NAME test_workspace_external
    SOURCES test_workspace_external.c
    LIBS iolink_workspace_fixture
        CMOCKA NO_HELPERS)

# 参数事实源是 C 对象字典表；校验 IODD 导出使用表项而不是 JSON 变量。
if(Python3_FOUND)
    add_test(NAME od_iodd_export
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_od_iodd_export.py)
endif()

# OD 后端链接协议栈（表项编解码在 src/od.c）。
iolink_test(NAME test_switching_sensor
    SOURCES test_switching_sensor.c
        ../examples/switching_sensor/switching_sensor.c
        ../examples/switching_sensor/switching_sensor_od.c
    INCLUDES ../examples/switching_sensor
        CMOCKA NO_HELPERS)
iolink_test(NAME test_deadline_rollover SOURCES test_deadline_rollover.c
        CMOCKA NO_HELPERS)
# 微秒/毫秒换算的唯一实现：与 64 位参考运算逐值比对，含 32 位回绕边界
# （替掉 libgcc 的 64 位除乘 helper 后，换算结果必须逐位不变）。
iolink_test(NAME test_time_convert SOURCES test_time_convert.c
        INCLUDES ${CMAKE_SOURCE_DIR}/src
        CMOCKA NO_HELPERS)
iolink_test(NAME test_timer_table SOURCES test_timer_table.c
        CMOCKA NO_HELPERS)
# 可选 FreeRTOS 端口的毫秒→tick 换算与临界区 token 往返（用最小 FreeRTOS 桩，
# 不引入 FreeRTOS 依赖）。
iolink_test(NAME test_port_freertos SOURCES test_port_freertos.c
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/mocks/freertos
        CMOCKA NO_HELPERS NO_IOLINKI)
# ISR 返回值：每一次产生主上下文工作的进入都必须报 true，空泵/纯 TX 必须报
# false——端口用它决定是否唤醒主泵任务。
iolink_test(NAME test_pump_request SOURCES test_pump_request.c
        CMOCKA NO_HELPERS BYTE_ONLY)
# 主泵调度返回值：每个"有活"来源与每个门控分支都不自旋、不睡死。
iolink_test(NAME test_pump_schedule SOURCES test_pump_schedule.c
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/../src
        CMOCKA NO_HELPERS)
# 应用侧复位请求：只登记、攒够周期才执行（与 Back-to-box 同一节拍）。
iolink_test(NAME test_device_reset SOURCES test_device_reset.c
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/../src
        CMOCKA NO_HELPERS)
iolink_test(NAME test_dll_statemachine SOURCES test_dll_statemachine.c
        CMOCKA NO_HELPERS)
iolink_test(NAME test_dll_statemachine_gen SOURCES test_dll_statemachine_gen.c
        CMOCKA NO_HELPERS)
# Reply-plan table and ISR pump, with a local PHY mock (no test_helpers.c).
iolink_test(NAME test_reply_plan SOURCES test_reply_plan.c
        CMOCKA NO_HELPERS)

# Reply-plan overflow: the stock library has 10 slots, so the small-table
# behaviour needs its own build of the sources with the capacity overridden.
add_library(iolink_plan_slots_fixture STATIC ${IOLINK_SOURCES})
target_include_directories(iolink_plan_slots_fixture PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(iolink_plan_slots_fixture PUBLIC IOLINK_REPLY_PLAN_SLOTS=1)
iolink_test(NAME test_plan_slots_overflow
    SOURCES test_plan_slots_overflow.c
    LIBS iolink_plan_slots_fixture
    CMOCKA NO_HELPERS)
# Reply-plan structural minimum: 30 slots fit a Type-0 image, while Type-1/2
# need 40 and must fail initialisation instead of truncating the table.
add_library(iolink_plan_slots_min_fixture STATIC ${IOLINK_SOURCES})
target_include_directories(iolink_plan_slots_min_fixture PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(iolink_plan_slots_min_fixture PUBLIC IOLINK_REPLY_PLAN_SLOTS=30)
iolink_test(NAME test_plan_slots_minimum
    SOURCES test_plan_slots_minimum.c
    LIBS iolink_plan_slots_min_fixture
    CMOCKA)
# ISDU 双请求槽（发布字 / ack / 忙槽）的并发切点。
iolink_test(NAME test_isdu_slots
    SOURCES test_isdu_slots.c
    CMOCKA NO_HELPERS)
# 小 ISDU 缓冲：槽容量 70 字节下的双槽布局同样要完成请求。
add_library(iolink_isdu_slots_fixture STATIC ${IOLINK_SOURCES})
target_include_directories(iolink_isdu_slots_fixture PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(iolink_isdu_slots_fixture PUBLIC IOLINK_ISDU_BUFFER_SIZE=64)
iolink_test(NAME test_isdu_slots_small
    SOURCES test_isdu_slots_small.c
    LIBS iolink_isdu_slots_fixture
    CMOCKA NO_HELPERS)
# CONSUME 计划帧不进邮箱：ISR 交接帧时间戳，主泵补做 T_CYCLE/T_REN 记账。
iolink_test(NAME test_isr_consumed_timing SOURCES test_isr_consumed_timing.c
        CMOCKA NO_HELPERS)
iolink_test(NAME test_device_time_source SOURCES test_device_time_source.c
        CMOCKA NO_HELPERS)
iolink_test(NAME test_device_requires_critical SOURCES test_device_requires_critical.c
        CMOCKA NO_HELPERS TIMEOUT 30)
# SINGLE profile: the library must not reference the critical-section hooks at
# all, so device init succeeds without a port override. The fixture compiles
# the sources under that profile instead of only preprocessor-probing the #if.
# SINGLE is a BYTE/BYTE row (tools/matrix_configs.sh target_minimal): the FRAME
# transport rejects it, so the fixture exists only for the BYTE suite.
if(IOLINK_TEST_TRANSPORT STREQUAL "BYTE")
    add_library(iolink_single_fixture STATIC ${IOLINK_SOURCES})
    target_include_directories(iolink_single_fixture PUBLIC ${CMAKE_SOURCE_DIR}/include)
    # A matrix row may pass -DIOLINK_CONCURRENCY=IOLINK_CONCURRENCY_* inside
    # CMAKE_C_FLAGS, which lands after DEFINES but before target compile options.
    # Cancel it first, then select SINGLE, so there is no macro-redefined error.
    target_compile_options(iolink_single_fixture PUBLIC
        -UIOLINK_CONCURRENCY -DIOLINK_CONCURRENCY=IOLINK_CONCURRENCY_SINGLE)
    iolink_test(NAME test_device_single_profile
        SOURCES test_device_requires_critical.c
        LIBS iolink_single_fixture
        CMOCKA NO_HELPERS TIMEOUT 30)
endif()
iolink_test(NAME test_phy_l6362a SOURCES test_phy_l6362a.c
        CMOCKA NO_HELPERS)
# Board-level raw-octet PHY example (STM32G0 + L6362A) against a host mock of
# the CubeMX/HAL surface. Compiled in its real ISR-pump FRAME/FRAME mode.
iolink_test(NAME test_phy_l6362a_raw
    SOURCES test_phy_l6362a_raw.c
        ../examples/stm32g0_l6362a_raw/phy_l6362a_raw.c
        mocks/stm32g0_l6362a/mock_stm32g0.c
    INCLUDES mocks/stm32g0_l6362a
        ../examples/stm32g0_l6362a_raw
    DEFS IOLINK_PHY_FEATURE_ISR_TX_ONLY=1
        IOLINK_ISR_RX_MODE=IOLINK_ISR_RX_FRAME
        IOLINK_ISR_TX_MODE=IOLINK_ISR_TX_FRAME
    NO_IOLINKI
    C_STANDARD 11
        CMOCKA NO_HELPERS TIMEOUT 30)

# Graded concurrency-primitive contract (no cmocka dependency). The matrix
# builds this executable under every IOLINK_CONCURRENCY profile.
iolink_test(NAME test_port_capabilities SOURCES test_port_capabilities.c
        CMOCKA NO_HELPERS TIMEOUT 30)
# The default row is ISR; the SINGLE profile folds every primitive to a no-op
# and must still compile and run its contract. It references only static
# inline helpers, so it does not link the library.
iolink_test(NAME test_port_capabilities_single
    SOURCES test_port_capabilities.c
    NO_IOLINKI
    CMOCKA NO_HELPERS TIMEOUT 30)
# Same -U/-D pair as the fixture: the matrix may define a stronger profile in
# CMAKE_C_FLAGS, and a second -D alone would be a -Werror macro-redefined.
target_compile_options(test_port_capabilities_single PRIVATE
    -UIOLINK_CONCURRENCY -DIOLINK_CONCURRENCY=IOLINK_CONCURRENCY_SINGLE)

# SPSC slot ring used by the ISR handoffs (no cmocka dependency).
iolink_test(NAME test_ring SOURCES test_ring.c
        CMOCKA NO_HELPERS)

# Context size contract: a layout or buffer default change must update the
# assertions (and the memory budget in docs/PORTING.md) explicitly. The exact sizes are a BYTE
# transport contract: IOLINK_PD_IN_BUFFERS is 3 on FRAME/FRAME without tx_busy,
# so the pinned numbers do not describe that layout.
iolink_test(NAME test_ctx_sizes SOURCES test_ctx_sizes.c
        CMOCKA NO_HELPERS)

# Log sink contract: runtime level filter, forwarding, default silence, ISR switch.
iolink_test(NAME test_log SOURCES test_log.c test_log_isr_on.c
        CMOCKA NO_HELPERS)

# The compile-time level must remove the messages (and their arguments), not
# just silence them: the ROM budget in tools/size_matrix.py relies on it.
iolink_test(NAME test_log_compiled_out SOURCES test_log_compiled_out.c
        CMOCKA NO_HELPERS DEFS IOLINK_LOG_COMPILE_LEVEL=0)

# Statistics counter sets (SHARED vs SPLIT), built under both modes.
iolink_test(NAME test_stats_split SOURCES test_stats_split.c
        CMOCKA NO_HELPERS)

# Deterministic cut-point tests for the lock-free ISR handoffs (no cmocka).
iolink_test(NAME test_isr_cutpoints SOURCES test_isr_cutpoints.c
        CMOCKA NO_HELPERS)

# TX FRAME line-state hook (tx_busy): the stock library is built in the default
# BYTE/BYTE layout, so the FRAME behaviour gets its own build of the sources.
add_library(iolink_tx_busy_fixture STATIC ${IOLINK_SOURCES})
target_include_directories(iolink_tx_busy_fixture PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(iolink_tx_busy_fixture PUBLIC
    IOLINK_ISR_RX_MODE=IOLINK_ISR_RX_FRAME
    IOLINK_ISR_TX_MODE=IOLINK_ISR_TX_FRAME
    IOLINK_PHY_FEATURE_TX_BUSY=1)
iolink_test(NAME test_tx_busy SOURCES test_tx_busy.c LIBS iolink_tx_busy_fixture
    CMOCKA NO_HELPERS)

# 主站静默期：同一 FRAME+TX_BUSY 构建上，PD-in 租约只由 ISR 释放。
iolink_test(NAME test_pd_lease_frame SOURCES test_pd_lease_frame.c
    LIBS iolink_tx_busy_fixture CMOCKA)

# PD-input path: the callback and the polling API now coexist in one
# binary, so the test needs no fixture build of the sources.
iolink_test(NAME test_app_pd_callback SOURCES test_app_pd_callback.c
        CMOCKA NO_HELPERS)

# 应用 OD 表自检：非法配置在设备初始化前被拒绝（库内部 API）。
if(IOLINK_FEATURE_VALIDATE)
    iolink_test(NAME test_od_validate SOURCES test_od_validate.c
        INCLUDES ${CMAKE_SOURCE_DIR}/src
        CMOCKA NO_HELPERS)
endif()


# Initial tests
iolink_test(NAME test_init SOURCES test_init.c CMOCKA)
iolink_test(NAME test_reference_device
    SOURCES test_reference_device.c ../examples/reference_device/reference_device.c
    INCLUDES ../examples/reference_device
    CMOCKA)
if(IOLINK_PLATFORM STREQUAL "LINUX")
    # Host conformance example, shared by three test binaries: build it once
    # as a library instead of recompiling its sources per target.
    add_library(conformance_device_example STATIC
        ../examples/conformance_device/conformance_device.c
        ../examples/conformance_device/conformance_device_od.c
        ../examples/conformance_device/conformance_profiles.c)
    target_include_directories(conformance_device_example PUBLIC
        ../examples/conformance_device)
    target_link_libraries(conformance_device_example PUBLIC iolinki)
    iolink_test(NAME test_conformance_device
        SOURCES test_conformance_device.c
        LIBS conformance_device_example
        CMOCKA)
endif()
iolink_test(NAME test_dll SOURCES test_dll.c CMOCKA)
iolink_test(NAME test_isdu SOURCES test_isdu.c CMOCKA)
iolink_test(NAME test_isdu_wire SOURCES test_isdu_wire.c INCLUDES ${CMAKE_SOURCE_DIR}/src CMOCKA)
# 安全网：表驱动重构前钉死强制索引/Direct Parameter/标签的线上行为。
iolink_test(NAME test_od_characterization SOURCES test_od_characterization.c CMOCKA)
# 对象字典：一行表项新增参数 + switching_sensor 迁移 + DS 成员契约。
iolink_test(NAME test_od_app
    SOURCES test_od_app.c
        ../examples/switching_sensor/switching_sensor.c
        ../examples/switching_sensor/switching_sensor_od.c
    INCLUDES ../examples/switching_sensor
    CMOCKA)
# 应用 OD 表参与 DS 集合（设备层接线、暂存/序列化/恢复、整份预校验）。
iolink_test(NAME test_ds_app_od SOURCES test_ds_app_od.c CMOCKA)
iolink_test(NAME test_device_od SOURCES test_device_od.c CMOCKA)
iolink_test(NAME test_events SOURCES test_events.c INCLUDES ${CMAKE_SOURCE_DIR}/src CMOCKA)
# 诊断注册表：Table D.1 内容、电平/脉冲语义、视图一致性与复位。
iolink_test(NAME test_diag SOURCES test_diag.c CMOCKA)
iolink_test(NAME test_ds SOURCES test_ds.c CMOCKA)
iolink_test(NAME test_error_model SOURCES test_error_model.c CMOCKA)
iolink_test(NAME test_error_recovery SOURCES test_error_recovery.c CMOCKA)
iolink_test(NAME test_timing SOURCES test_timing.c CMOCKA)
iolink_test(NAME test_integration_full SOURCES test_integration_full.c CMOCKA)
iolink_test(NAME test_workspace SOURCES test_workspace.c CMOCKA)
iolink_test(NAME test_application SOURCES test_application.c CMOCKA)
# 能力表：构建档位、resolve() 与运行时覆盖规则。
iolink_test(NAME test_capability SOURCES test_capability.c CMOCKA)
# 链接期档位断言：正向（同档位可链接）；反向由
# tools/check_profile_abi.sh 在构建矩阵里验证。
iolink_test(NAME test_profile_abi SOURCES test_profile_abi.c CMOCKA)
iolink_test(NAME test_m_sequence_types SOURCES test_m_sequence_types.c CMOCKA)
iolink_test(NAME test_reentrant_device SOURCES test_reentrant_device.c CMOCKA)

# ISDU 裁剪开关（SystemCommand / DeviceAccessLocks / ErrorCount）：完整套件
# 断言这些对象存在，所以每个 0 档都要有自己的夹具构建和契约测试。
# （iolink_trim_fixture() 定义在文件上方，最小档夹具也用它。）
iolink_trim_fixture(iolink_no_system_command_fixture
    IOLINK_FEATURE_SYSTEM_COMMAND=0)
iolink_test(NAME test_trim_no_system_command
    SOURCES test_feature_trim_isdu.c
    LIBS iolink_no_system_command_fixture
    CMOCKA NO_HELPERS)
iolink_trim_fixture(iolink_no_access_locks_fixture
    IOLINK_FEATURE_ACCESS_LOCKS=0)
iolink_test(NAME test_trim_no_access_locks
    SOURCES test_feature_trim_isdu.c
    LIBS iolink_no_access_locks_fixture
    CMOCKA NO_HELPERS)
iolink_trim_fixture(iolink_no_error_count_fixture
    IOLINK_FEATURE_ERROR_COUNT=0)
iolink_test(NAME test_trim_no_error_count
    SOURCES test_feature_trim_isdu.c
    LIBS iolink_no_error_count_fixture
    CMOCKA NO_HELPERS)

# Portability Verification
iolink_test(NAME test_locking SOURCES test_locking.c CMOCKA NO_HELPERS)
iolink_test(NAME test_config SOURCES test_config_verification.c CMOCKA)
iolink_test(NAME test_pd_variable SOURCES test_pd_variable.c CMOCKA)
iolink_test(NAME test_baudrate SOURCES test_baudrate.c CMOCKA)
# PHY 回调收到的应用实例：库边界上的双实例交错（init / 主泵 / 数据 ISR）。
iolink_test(NAME test_phy_app_self SOURCES test_phy_app_self.c CMOCKA NO_HELPERS)
# 同一夹具的 FRAME + tx_busy 档位：PD-in 租约捕获/保持/回收与 tx_busy 归属。
iolink_test(NAME test_phy_app_self_txbusy SOURCES test_phy_app_self.c LIBS iolink_tx_busy_fixture CMOCKA NO_HELPERS)
iolink_test(NAME test_phy_diagnostics SOURCES test_phy_diagnostics.c CMOCKA)
iolink_test(NAME test_phy_tiol112 SOURCES test_phy_tiol112.c CMOCKA)
iolink_test(NAME test_app_pd SOURCES test_app_pd.c CMOCKA)
iolink_test(NAME test_pd_lease SOURCES test_pd_lease.c CMOCKA)
set_tests_properties(test_pd_lease PROPERTIES SKIP_RETURN_CODE 77)
iolink_test(NAME test_isdu_buffers SOURCES test_isdu_buffers.c CMOCKA NO_HELPERS)
# ISDU 传输层复位的作用域：读复位不释放写入口相位（isdu_internal.h）。
iolink_test(NAME test_isdu_stage SOURCES test_isdu_stage.c
    INCLUDES ${CMAKE_SOURCE_DIR}/src
    CMOCKA NO_HELPERS)
iolink_test(NAME test_sio_fallback SOURCES test_sio_fallback.c CMOCKA)
# 纯 SDCI 档（IOLINK_FEATURE_SIO=0）：SIO 进入路径、唤醒检测与
# T_WU/T_DSIO/T_FBD 被编译删除，FALLBACK 只保留 Type-0 的 CKS 应答。
# 合同由独立构建的 fixture 固定，而不是只做预处理探针。
add_library(iolink_no_sio_fixture STATIC ${IOLINK_SOURCES})
target_include_directories(iolink_no_sio_fixture PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(iolink_no_sio_fixture PUBLIC IOLINK_FEATURE_SIO=0)
iolink_test(NAME test_sio_trim
    SOURCES test_sio_trim.c
    LIBS iolink_no_sio_fixture
    CMOCKA)
iolink_test(NAME test_master_lost SOURCES test_master_lost.c CMOCKA)

# Specification-table and identification coverage (IO-Link V1.1.5)
iolink_test(NAME test_protocol_tables SOURCES test_protocol_tables.c CMOCKA)
iolink_test(NAME test_crc_vectors SOURCES test_crc_vectors.c CMOCKA)
iolink_test(NAME test_device SOURCES test_device.c CMOCKA)
iolink_test(NAME test_ident_indices SOURCES test_ident_indices.c CMOCKA)
iolink_test(NAME test_protocol_constants SOURCES test_protocol_constants.c CMOCKA)
# 规范常量表：CSV 与 C 表必须双向一致（路径由编译定义传入）。符号清单是
# tests/gen/spec_constants_table.h，由 tools/gen_spec_constants.py 从同一个
# CSV 生成并入库（只有符号、没有数值）；过期由 gates.sh docs 的 --check 发现，
# 因此配置测试套件不需要 python3。
iolink_test(NAME test_spec_constants SOURCES test_spec_constants.c NO_HELPERS
    DEFS "IOLINK_SPEC_CONSTANTS_CSV=\"${CMAKE_CURRENT_SOURCE_DIR}/spec_constants.csv\"")
iolink_test(NAME test_system_commands SOURCES test_system_commands.c CMOCKA)
iolink_test(NAME test_config_trim SOURCES test_config_trim.c CMOCKA)
# Spec-conformance assertions for the B.2 / Table B.x object rules.
iolink_test(NAME test_spec_conformance SOURCES test_spec_conformance.c CMOCKA)
if(IOLINK_PLATFORM STREQUAL "LINUX")
    # Test Spec cases annotated with SDCI_TC_xxxx IDs.
    # They link the host conformance-device example, so they are host-only.
    iolink_test(NAME test_conformance_gaps
        SOURCES test_conformance_gaps.c
        LIBS conformance_device_example
        CMOCKA)
    iolink_test(NAME test_conformance_untested
        SOURCES test_conformance_untested.c
        LIBS conformance_device_example
        CMOCKA)
endif()
# ISR-pump transport internals
iolink_test(NAME test_dll_isr SOURCES test_dll_isr.c CMOCKA)
iolink_test(NAME test_isr_atomicity SOURCES test_isr_atomicity.c CMOCKA NO_HELPERS)
iolink_test(NAME test_isr_stability SOURCES test_isr_stability.c
    CMOCKA NO_HELPERS)
iolink_test(NAME test_isr_isdu_snapshot SOURCES test_isr_isdu_snapshot.c
    CMOCKA NO_HELPERS)
# Device-level window gating uses the shared mock PHY from test_helpers.c
# (setup_mock_phy/iolink_test_device_init), so this target links the helpers.
iolink_test(NAME test_isr_observability SOURCES test_isr_observability.c
    CMOCKA)


get_property(skipped_targets GLOBAL PROPERTY IOLINK_TEST_BYTE_ONLY_SKIPPED)
if(skipped_targets)
    list(LENGTH skipped_targets skipped_count)
    message(STATUS
        "${IOLINK_TEST_TRANSPORT} transport: ${skipped_count} BYTE-only target(s) not built: "
        "${skipped_targets}")
endif()
