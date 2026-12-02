# 板级定制指南

## 生命周期钩子

在 `user/chboot_user_hooks.c` 或产品板级目录中定义所需的强符号，覆盖核心中的弱定义。钩子声明位于 [chboot_hooks.h](../core/include/chboot_hooks.h)。

| 接口 | 调用时机 |
| --- | --- |
| `void chboot_user_early_init(void)` | 端口初始化后、检查 DFU 触发前，适合初始化板级状态和指示灯 |
| `bool chboot_user_should_enter_dfu(void)` | 检查额外的板级触发条件。返回 `true` 请求 DFU |
| `void chboot_user_on_dfu_state(chboot_dfu_state_t state)` | DFU 状态变化时，适合更新状态指示 |
| `void chboot_user_on_progress(chboot_stage_t stage, uint8_t pct)` | 下载、校验、安装或回滚的进度报告，`pct` 为 0 至 100 |
| `chboot_err_t chboot_user_verify_hook(const chboot_image_header_t *hdr)` | 运行镜像的常规校验通过后追加产品约束。允许镜像时返回 `CHBOOT_OK` |
| `void chboot_user_on_error(chboot_err_t err)` | 报告关键校验、传输或引导错误 |
| `void chboot_user_before_jump(uint32_t app_addr)` | 核心准备跳转、端口关闭外设之前，适合使板级外设进入安全状态 |
| `void chboot_user_register_channels(void)` | DFU 管理器添加内置通道之后、打开链路之前，注册板级通道 |

在 `[user]` 中定义 GPIO、使能和其他产品参数，在钩子中读取对应的 `CHBOOT_USER_*` 宏。执行时长受看门狗和链路轮询约束。校验钩子的镜像头由调用方持有，返回后不再引用其指针。

CH585 示例板使用内部上拉的 PB16 作为低有效 DFU 触发脚。PB22 接 Download 按键，专用于 WCH ROM ISP。默认钩子使用 `[user].status_led_pin` 指定的 PA0 和 `[user].error_led_pin` 指定的 PA1，两灯共用 `[user].status_led_active_low`。进入等待、连接、接收或升级状态时，状态灯亮、故障灯灭。状态灯随进度翻转，在报告 DFU 成功时熄灭。错误回调点亮故障灯，跳转应用前两灯熄灭。

## 自定义物理链路

实现 `chboot_link_ops_t` 的收发及打开、关闭逻辑，设置 `max_mtu`、`channel` 和 `ctx`。发送和接收返回实际字节数或负错误码。轮询接收在暂时没有数据时返回 0 或 `CHBOOT_ERR_TIMEOUT`，并遵守给定超时。描述符、总线上下文和协议对象需要在 DFU 会话期间保持有效。

`template_custom_link.c` 提供半双工 RS-485 适配。板级 `chboot_user_rs485_bus_t` 实现电源或时钟使能、收发方向、UART 读写和发送完成等待。发送时先置 DE，移位寄存器发完末尾停止位后再释放 DE。CAN 链路可在同一接口内实现帧分段与重组，向上交付有序字节流。

在 `chboot_user_register_channels()` 中调用 `chboot_user_rs485_link(&rs485_link, &rs485_bus, mtu)` 创建描述符，成功后调用 `chboot_channel_bind(&rs485_link, &g_chboot_proto_dfu)` 复用内置 DFU 协议。两个调用均应检查返回值。主机端的串口转接、收发切换和分段规则需与板级 Link 对应。

## 自定义升级协议

`template_custom_proto.c` 演示基于字节流的帧协议，帧头为 1 字节命令和 2 字节小端长度，单帧载荷上限为 256 字节。协议描述符 `g_chboot_user_framed_proto` 实现 `init`、`poll` 和 `reset`。使用 Modbus 或 UDS 承载镜像时，在协议层实现其地址、会话、分段和响应映射，再向 DFU Sink 提交有序镜像。

| 接口 | 用法 |
| --- | --- |
| `chboot_err_t chboot_dfu_begin(uint32_t expected_total_size)` | 开始会话。传入整个镜像长度，或传入 0 由镜像头确定长度 |
| `chboot_err_t chboot_dfu_write(const uint8_t *data, size_t len)` | 按顺序提交收到的镜像字节，可以分片 |
| `uint32_t chboot_dfu_get_written_offset(void)` | 获取当前会话的接收偏移，可用于协议应答 |
| `chboot_err_t chboot_dfu_finish(void)` | 全部数据到达后结束会话，成功时提交本次更新 |
| `void chboot_dfu_abort(void)` | 中止已经取得的会话，释放接收状态 |

`poll` 返回 0 表示空闲、1 表示活动、2 表示升级接收成功完成，负值表示错误。同一个 DFU Sink 同时只有一个会话。协议应记录本链路是否成功取得会话，只在本链路拥有会话时中止它。默认板级模板可通过 `[user].framed_uart = true` 将帧协议绑定到 `g_chboot_link_uart`。此时将 `[transport.uart].enable` 设为 `false` 以留出该 UART，仍使用该表配置端口、引脚和波特率。CH585 上使用 921600 baud 时可显式配置 `[target].clock_hz = 52000000`。

## 自定义 Flash 驱动

用 `chboot_flash_ops_t` 描述容量 `size`、擦除粒度 `sector_size`、写入对齐 `write_align`、擦除表示、设备上下文及操作。槽设备须声明 `erased_val = 0xFF`，且写入粒度须整除 16 字节状态单元。`erased_word` 描述原生小端擦除读回字，例如 CH585 CodeFlash 的 `0xF3F9BDA9`。该字段为 0 时，原生擦除模式取 `erased_val` 的重复字节。

读、写和擦除使用设备相对偏移。驱动需检查地址范围、对齐和写入结果。无需擦除即可变更的位必须仍处于原生擦除状态。要变更已编程位，须先擦除整个扇区。

在使用设备前调用 `chboot_register_flash_dev(dev, &ops)`，检查返回值，并使 `ops` 和 `ctx` 在设备使用期间保持有效。独立板级设备可使用 `CHBOOT_FLASH_DEV_CUSTOM0`。升级核心按分区介质选用 `CHBOOT_FLASH_DEV_INTERNAL` 或 `CHBOOT_FLASH_DEV_EXT_SPI`。启用 Boot 写保护时，内部设备还应实现 `write_protect`。

替换外置 Slot 1 的默认设备时，将 `slot1_medium` 设为 `external_spi_flash`，并在端口初始化期间、默认 SPI Flash 探测前注册 `CHBOOT_FLASH_DEV_EXT_SPI`。CH585 在端口初始化中执行该探测，随后才调用 `chboot_user_early_init()`。

## 多产品工程

在产品仓库中将 CHBoot 放入 Git 子模块，例如 `vendor/chboot/`。为每个产品建立一个板级目录，保存其 `chboot_config.toml` 和钩子源码。分别配置构建目录。

```powershell
cmake -S vendor/chboot -B build_alpha -G Ninja -DCHBOOT_BOARD_DIR="$PWD/boards/alpha" -DCMAKE_TOOLCHAIN_FILE="$PWD/vendor/chboot/cmake/toolchain-wch-mrs.cmake"
cmake --build build_alpha
```

如板级目录提供 `CMakeLists.txt`，由其创建 `chboot_user` 目标并链接 `chboot_headers`。复用 WCH 状态灯钩子时，为该目标添加 `CHBOOT_PLATFORM_WCH` 编译定义和 `ports/wch/common` 头文件路径，并链接 `chboot_ch585_sdk`。只有 C 源文件时，由 CHBoot 收集该目录下的 `*.c`。若板级目录没有 C 源文件和自定义 CMake 文件，则使用 CHBoot 的 `user/`。

指定 `CHBOOT_CONFIG_FILE` 时，其优先于板级目录内的 TOML。应用布局和打包命令也要显式指向同一产品配置。
