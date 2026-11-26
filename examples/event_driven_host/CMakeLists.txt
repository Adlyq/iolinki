cmake_minimum_required(VERSION 3.20)

project(event_driven_host C)

# 事件驱动主泵调度的宿主示例：演示 `iolink_device_process()` 返回值的
# 两种用法（事件驱动 + 兜底轮询），不依赖任何 RTOS。见 docs/PORTING.md
# 的 RTOS 集成一节。
add_executable(event_driven_host src/main.c)
target_link_libraries(event_driven_host iolinki)
