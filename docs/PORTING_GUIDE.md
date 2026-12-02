# WCH MCU 移植指南

## 芯片几何与 SDK

1. 在 `tools/chboot_tool/mcu_db.py` 的 `MCU_DB` 中添加型号和唯一 `mcu_id`。填写可分区的 CodeFlash 容量、执行基址、最小擦除扇区、最小编程粒度、SRAM 基址与容量、系列名、`march`、`mabi` 及外设能力。可用容量应扣除厂商专用存储区。
2. 在 `cmake/sdk_manifest.toml` 登记 `[sdk.<系列>]`。`series` 和 `version` 为清单元数据，SDK 管理器按表名选取条目并读取 `archive` 和 `cache`。在 `cmake/sdk_manager.cmake` 接入系列选择、SDK 文件校验及解包。核对启动汇编、链接示例、外设头和 Flash 操作库的版本。
3. 在 `ports/wch/` 下增加系列实现，并在 `ports/wch/CMakeLists.txt` 中接入对应 SDK、启动汇编和 `chboot_port` 对象目标。CH584 共用 CH585 的 SDK 和构建路径。目前发布的支持范围为 CH585 系列。
4. 使用目标 TOML 运行 `python -m tools.chboot_tool codegen --config chboot_config.toml --out-dir build_port/generated`，检查 Boot 和 App 分区、入口、SRAM 保留区以及 `CHBOOT_MCU_MARCH`、`CHBOOT_MCU_MABI`。

## 端口接口

端口接口定义见 [chboot_port.h](../ports/include/chboot_port.h)。

| 接口组 | 移植要求 |
| --- | --- |
| 初始化与时基 | `chboot_port_init()` 初始化时钟、单调毫秒时基及 Flash 设备。提供 `chboot_port_get_tick_ms()` 和 `chboot_port_delay_ms()`。计数回绕用无符号差值处理 |
| Flash | 实现 `chboot_port_get_flash()`、`chboot_register_flash_dev()` 和设备的读、写、擦除及所需的写保护。内部地址参数为设备偏移 |
| 看门狗 | 实现 `chboot_port_wdg_init()`、`chboot_port_wdg_feed()`，检查启动、验签、擦写和跳转期间的喂狗时序 |
| 前台服务 | 启用 BLE 的 Boot 端口须实现 `chboot_port_service()`。核心在可中断的密码运算和分片 Flash 操作之间调用此接口，端口在前台处理 BLE 协议栈任务并喂狗。关闭 BLE 时该接口映射到 `chboot_port_wdg_feed()` |
| GPIO 与日志 | `chboot_port_gpio_read_trigger()` 返回物理电平。日志使用 `chboot_port_log_write()`，共用 UART 时要遵守 DFU 通道占用 |
| 加速 | `chboot_port_hw_aes128_ecb()` 提供单块硬件 AES 接口。无此能力时返回错误，由密码层回退到软件 |
| 复位与交接 | 实现 `chboot_port_system_reset()`、`chboot_port_deinit_before_jump()`、`chboot_port_jump_to_app()` 和保留 SRAM 的 DFU 请求读、写、清除 |

将 `[transport.ble].enable` 设为 `true` 后，CH585 端口自动链接 `third_party/wch/ch585/ble_lib` 中的 WCH BLE 库和调度程序。可通过 CMake 的 `CHBOOT_WCH_BLE_LIB_DIR` 指定其他版本的库目录。启用 BLE 时需为协议栈预留 Flash 和 SRAM，并在目标板上核对 RTC、射频时钟和天线配置。

## Flash 擦写

以目标 SDK 的擦写约束为准。CH585 的 CodeFlash 使用 4 KiB 扇区和 4 字节最小写入粒度。调用 ISP585 写入时，将数据复制到对齐的 SRAM 缓冲区，并处理跨页分段。CH585 擦写入口放在 `.highcode`，以便 CodeFlash 忙时从 SRAM 执行。移植时也要核对该路径的被调用例程、常量访问和中断向量位置。Flash 忙时应屏蔽会从该存储区取指的中断，并在恢复中断前同步指令流。擦写后应校验结果。

检查驱动边界、写保护范围和擦除值。交换和确认记录按 16 字节写入，最小编程粒度应整除 16。使用外置 Slot 1 时，核对设备容量、扇区几何及 SPI 时序。采用 `swap` 时，两个槽的擦除扇区必须等大。

CH585 CodeFlash 擦除后读出重复的 `0xF3F9BDA9`。端口通过 `erased_word` 提供该值，供扇区擦除校验、交换日志和槽尾编程检查使用。普通 NOR 保持 `erased_word` 为零，使用 `erased_val` 作为重复字节。镜像读写保留原始字节。

## QingKe RISC-V 启动与跳转

使用目标核心实际支持的 ISA 和 ABI，保持 Boot、App、启动汇编和 SDK 静态库的 `-march`、`-mabi` 一致。CH585 的 MRS GCC 配置为 `-march=rv32imc_zba_zbb_zbc_zbs_xw` 和 `-mabi=ilp32`。更换系列时须检查所选 MRS GCC 对 WCH 扩展的支持。

CH585 Boot 的启动汇编将 `.highcode_init`、`.highcode` 和 `.data` 从 Flash 拷贝到 SRAM，清零 `.bss`，并将 `mtvec` 设置为 PFIC 绝对地址向量模式（模式 3）。该启动代码将 `mepc` 设为 `main`，以 `mret` 在 M-mode 进入 `main`。生成的链接脚本将 `.highcode_init` 按 1024 字节对齐。移植时须检查向量和处理程序地址，确保启用中断前相应段已复制到 SRAM。实现见 [startup_ch585_boot.S](../ports/wch/ch585/startup_ch585_boot.S)。

交接给 App 前，Boot 屏蔽中断，停止或清除 SysTick、外设中断、DMA 和 PFIC 挂起状态，处理向量快表状态。CH585 端口执行 `fence iorw, iorw` 和 `fence.i`，再用 `jr` 跳转至经验证的应用入口，保持 M-mode。App 启动段设置自己的 `mtvec`，初始化栈、全局指针、`.data`、`.bss` 和 SRAM 中的执行段。

用于软件复位握手的保留 SRAM 地址须在 Boot 和 App 中一致，并排除在启动清零范围和栈区之外。CH585 默认使用从 `0x2001FFE0` 开始的 32 字节。

## 模拟与实板验证

使用主机 C 编译器构建 `host_sim`。在 Windows 上可用 MinGW GCC 与 Ninja。

```powershell
cmake -S . -B build_sim -G Ninja -DCHBOOT_PLATFORM=host_sim -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build_sim
ctest --test-dir build_sim --output-on-failure
```

现有用例覆盖单槽、内外置 Flash 覆盖、双槽交换、试运行确认、回滚及擦写前后和部分写入的掉电。新增与现有模拟设备不同的擦写几何时，应在模拟用例中使用相同的扇区和编程约束。运行模拟之后，在目标板检查出厂镜像启动、各已启用通道的更新、看门狗接力、启动跳转和升级期间断电恢复。用交叉工具链的 `size`、`nm`、`objdump` 核对 Flash 载入地址、SRAM 执行地址、向量位置及容量。
