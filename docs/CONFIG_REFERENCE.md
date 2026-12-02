# 配置参考

`chboot_config.toml` 是 Boot、应用布局、打包器和出厂镜像的共同输入。CMake 从 `CHBOOT_CONFIG_FILE` 读取配置。命令行的 `codegen`、`export-app`、`pack` 和 `merge` 通过 `--config` 选择同一文件。

下表列出省略字段时的默认值。仓库中的 CH585M 示例可覆盖这些默认值。容量以字节或二进制单位填写，例如 `32768`、`"32K"`、`"2M"`。除表中单列范围的字段外，无符号整数上限为 `0xFFFFFFFF`。GPIO 使用 `P<端口字母><引脚号>`，配置生成器接受 A 至 Z 及编号 0 至 31，实际可用引脚由端口和封装决定。

## `[target]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `mcu` | 必填 | MCU 型号，按不区分大小写的名称查表。决定芯片标识、Flash 和 SRAM 几何、指令集及外设能力 |
| `product_id` | 必填 | 镜像产品标识，无符号 32 位整数。Boot 校验镜像是否面向本产品 |
| `clock_hz` | `60000000` | 系统时钟请求值，单位 Hz，大于零。CH585 的默认请求值在启用 921600 baud 的 UART DFU 时映射到 52 MHz，其余情况映射到 62.4 MHz |
| `stack_size` | `"8K"` | Boot 和 App 链接脚本的栈预留。以字节或容量字符串填写，须为 16 字节的正整数倍 |
| `sdk_override_path` | `""` | BLE 库或含 BLE 库的 SDK 目录。相对路径以 TOML 所在目录为基准。基础 SDK 仍由 CMake 的 `CHBOOT_WCH_SDK_DIR` 或 `CHBOOT_WCH_SDK_ARCHIVE` 指定 |
| `mrs_toolchain_path` | `""` | 示例中的保留字段。指定 MRS GCC 路径使用 CMake 的 `CHBOOT_MRS_TOOLCHAIN_DIR` |

CH585 端口支持的离散频点为 32 kHz，以及 1、2、4、6.4、8、13、16、19.5、24、26、32、39、52、62.4、78 MHz。频点定义见 [port_ch585_core.c](../ports/wch/ch585/port_ch585_core.c)。

## `[partition]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `mode` | `"single"` | 升级策略。可选 `single`、`overwrite`、`swap` |
| `boot_size` | 必填 | 内部 Flash 中 Boot 区的容量，按内部擦除扇区对齐，且大于零。增大此值会后移应用入口，可能需要缩小镜像槽 |
| `slot0_size` | 必填 | 内部 Flash 中运行槽的容量，按内部擦除扇区对齐，且须大于擦除扇区容量加 512 字节 |
| `slot1_size` | `0` | 暂存槽容量，按所选介质的擦除扇区对齐。双槽模式须大于末扇区加 512 字节。`single` 的有效值固定为 0 |
| `slot1_medium` | `"internal_flash"` | `internal_flash` 或 `external_spi_flash`。`single` 的有效介质固定为内部 Flash |
| `scratch_size` | `0` | 仅在 `swap` 中生效，按内部擦除扇区对齐，至少两个扇区，分别用于数据和恢复状态。其他模式忽略此字段 |

`overwrite` 在 Slot 0 校验通过并确认后擦除整个 Slot 1。若在 Slot 0 校验完成前掉电，重启后用 Slot 1 原容器重试安装。若在擦除 Slot 1 期间掉电，重启后校验已安装镜像，再继续清理。

## `[security]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `allow_dev_keys` | `false` | 是否允许公开开发密钥。为 `false` 时，拒绝 `keys/dev_*` 路径及已知开发密钥指纹。量产使用 `false` 和产品专用密钥 |
| `verify_mode` | `"sha256"` | 主机打包与 Boot 校验策略。可选 `none`、`crc32`、`sha256`、`ecdsa_p256`。头部 CRC32 始终检查 |
| `sign_private_key` | `""` | P-256 签名私钥文件。ECDSA 模式下打包需要此文件 |
| `sign_public_key` | `""` | P-256 验签公钥文件。Boot 可从私钥派生公钥。两者同时提供时须匹配 |
| `encrypt_mode` | `"none"` | 可选 `none`、`aes128_ctr_psk`、`ecies_p256`。两种加密模式均以 AES-128-CTR 编码载荷 |
| `encrypt_key_source` | `""` | 加密模式下必填，值为密钥文件路径。PSK 文件内容为 16 字节原始密钥或 32 个十六进制字符。ECIES 的 Boot 构建使用接收方私钥，打包可读取对应公钥或私钥 |
| `use_hw_crypto` | `false` | 在 MCU 支持时启用硬件 AES。ECDSA 和 ECDH 使用软件实现 |
| `anti_rollback` | `true` | 入站镜像的 `sec_cnt` 须不低于已确认镜像的安全计数基准。为持久化记录从内部 Flash 末尾预留一个扇区。版本号与安全计数分别由打包参数指定 |

密钥路径支持绝对路径、用户目录和相对路径。相对路径以 TOML 所在目录为基准。

配置组合 `mode = "swap"`、`slot1_medium = "external_spi_flash"` 和 `encrypt_mode != "none"` 自动启用外置交换加密。外置 Slot 1 仅以密文保存镜像头与载荷，暂存、交换和回滚均使用绑定至 8 字节设备 UID 的 AES-128-CTR，并按槽内扇区偏移定位计数器。可用 DFU 通道提交容器，应用的 `chboot_app_erase_slot1()`、`chboot_app_write_slot1()` 和 `chboot_app_set_pending()` 在此配置下禁用。存储及恢复流程见 [架构与镜像格式](ARCHITECTURE.md)。

## `[compression]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `enable` | `false` | 启用载荷压缩和对应的目标解码路径 |
| `algorithm` | `"lzma"` | `none`、`lz4` 或 `lzma`。`lz4` 使用 4096 字节块。`lzma` 打包字典为 16 KiB |

## `[reliability]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `boot_write_protect` | `true` | 启用内部 Flash 驱动的 Boot 区写保护。CH585 的 Boot 地址前缀过滤从驱动初始化起生效，跳转 App 前重新检查保护 |
| `watchdog_enable` | `true` | Boot 启动看门狗，由应用在跳转后接手喂狗 |
| `watchdog_timeout_ms` | `5000` | 请求超时时间，单位 ms，大于零。CH585 将超出范围的请求限制在硬件上限 `256 × 131072 / 实际时钟频率` 秒。52、62.4 和 78 MHz 下的上限分别约为 645、538 和 430 ms |
| `log_level` | `"info"` | `none`、`error`、`info` 或 `debug` |
| `log_uart_port` | `1` | 日志 UART 编号，配置范围为 0 至 255。CH585 端口支持 0 至 3 |
| `log_uart_baud` | `115200` | 日志波特率，大于零。日志与 DFU 共用 UART 时，DFU 会话占用该端口 |

CH585 的 `boot_write_protect` 作用域限于 CHBoot 内部 Flash 驱动。驱动拒绝擦除或写入 Boot 区。ISP585 按擦写命令开启 `R8_GLOB_ROM_CFG` 中的全局写使能，并在命令结束后关闭。跳转 App 前驱动确认全局写使能已关闭。

## `[dfu_trigger]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `gpio_enable` | `false` | 启用 GPIO 触发的 DFU 入口 |
| `gpio_pin` | `"PB16"`（CH585 系列）、`"PB22"`（其他系列） | 触发脚 |
| `gpio_active_low` | `true` | 低电平触发，CH585 端口启用内部上拉。设为 `false` 时使用高电平和内部下拉 |
| `gpio_hold_ms` | `50` | Boot 采样时需要维持有效电平的最短时间，单位 ms |
| `wait_window_ms` | `0` | DFU 管理器的空闲超时，单位 ms。非零值还会打开常规启动的等待窗口。0 禁用管理器的空闲退出计时，此时由主动触发或恢复条件进入 DFU |
| `auto_enter_on_invalid_app` | `true` | 镜像校验或准备失败时自动进入恢复 DFU，恢复路径的空闲等待无限制 |

CHBoot DFU 线协议按会话独立计时，尚未完成的会话在连续 30 秒未收到数据后中止。

CH585 示例板将 PB22 专用于 WCH ROM ISP 的 Download 按键。CH585、CH58x 或 CH59x 启用 PB22 触发时，配置生成器向标准错误输出提示并继续生成。PB22 是 WCH 默认的上电复位 ISP 引脚，可通过用户选项字节禁用该 ISP 入口。

## `[transport.uart]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `enable` | `false` | 注册内置 UART 升级通道 |
| `protocol` | `"chboot_dfu"` | `chboot_dfu`、`ymodem` 或 `both`。双协议模式根据 UART 输入选择协议 |
| `port` | `1` | DFU UART 编号，配置范围为 0 至 255。CH585 端口支持 0 至 3 |
| `tx_pin` | `"PA9"` | UART 发送脚 |
| `rx_pin` | `"PA8"` | UART 接收脚，与发送脚共同匹配所选 UART 的一组硬件映射 |
| `baudrate` | `921600` | DFU 波特率，大于零。改动时须核对目标端分频误差和主机设置 |

CH585 的 USBHS 占用 PB12/PB13，与 UART1 的重映射引脚 PB13（TX）、PB12（RX）冲突。USBHS 与 UART1 同时启用时，UART1 使用 PA9（TX）和 PA8（RX）。

## `[transport.usb]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `enable` | `false` | 启用 USB 升级通道 |
| `controller` | `"usbfs"` | `usbfs` 或 `usbhs`。启用 USBHS 时目标 MCU 须具备相应控制器 |
| `class` | `"hid"` | `hid`、`uf2_msc` 或 `both`，分别为 HID、MSC 和复合设备 |
| `vid` | `0x1A86` | USB 厂商 ID，16 位无符号整数 |
| `pid` | `0x5850` | USB 产品 ID，16 位无符号整数 |
| `product_name` | `"CHBoot DFU Device"` | USB 产品描述符字符串 |
| `allow_readback` | `false` | 设为 `true` 时生成 `CHBOOT_UF2_ALLOW_READBACK=1`，允许 UF2 MSC 提供镜像回读 |

生成 `CURRENT.UF2` 还要求 `encrypt_mode = "none"`，且 Slot 0 中的镜像可读、可映射到 MSC 数据区。

## `[transport.ble]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `enable` | `false` | 启用 BLE GATT 通道。要求对应 MCU 能力和 WCH BLE SDK |
| `device_name` | `"CHBoot-OTA"` | 设备名，用于扫描和连接。CH585 端口将扫描响应中的名称截为最多 21 字节 |
| `adv_interval_ms` | `100` | 广播间隔请求值，单位 ms，大于零。CH585 端口将其限制到 20 至 10240 ms，再转换为 BLE 广播单位 |
| `tx_power_dbm` | `0` | 请求发射功率，配置范围为 -128 至 127 dBm。实际可用功率档由端口和射频库决定 |

设置 CMake 的 `CHBOOT_WCH_BLE_LIB_DIR` 时，只在指定目录查找 BLE 库。目录须同时包含 `CH58xBLE_LIB.h`、`libCH58xBLE.a` 和 `ble_task_scheduler.S`，缺件时报配置错误。未设置时，依次查找 `[target].sdk_override_path` 指定的目录及其 SDK 布局、内置的 `third_party/wch/ch585/ble_lib/` 和 `CHBOOT_WCH_SDK_DIR` 的 SDK 布局。

## `[external_flash]`

| 字段 | 默认值 | 作用 |
| --- | --- | --- |
| `spi_bus` | `0` | 外置 Flash 的 SPI 总线号。CH585 默认驱动固定使用 SPI0，SCK 为 PA13，MOSI 为 PA14，MISO 为 PA15 |
| `cs_pin` | `"PA12"` | 外置 Flash 片选脚。CH585 的片选脚须避开 SPI0 的固定引脚 |
| `clk_hz` | `24000000` | SPI 时钟请求值，单位 Hz，大于零 |
| `flash_size` | `"2M"` | 外置 Flash 配置容量。Slot 1 采用外置介质时从偏移 0 开始，按 4096 字节扇区划分。CH585 默认驱动探测到的器件容量小于该值时，初始化返回 `CHBOOT_ERR_SIZE` |

## `[user]`

键名匹配 `[A-Za-z_][A-Za-z_0-9]*`，转为大写并加 `CHBOOT_USER_` 前缀。大小写转换后重名的键报错。布尔值转为 `0` 或 `1`。整数范围为 `-0x80000000` 至 `0xFFFFFFFF`，非负值加 `U` 后缀。普通字符串转义为 C 字符串字面量。GPIO 格式的字符串以及以 `_pin` 结尾的键对应的字符串按 `(端口索引 << 8) | 引脚号` 编码，端口 A 的索引为 0。

| 示例字段 | 定义 |
| --- | --- |
| `status_led_pin = "PA0"` | `CHBOOT_USER_STATUS_LED_PIN = 0x0000U`，默认状态灯 |
| `error_led_pin = "PA1"` | `CHBOOT_USER_ERROR_LED_PIN = 0x0001U`，默认故障灯 |
| `status_led_active_low = true` | `CHBOOT_USER_STATUS_LED_ACTIVE_LOW = 1`，两灯共用极性设置 |
| `framed_uart = true` | `CHBOOT_USER_FRAMED_UART = 1`，由帧协议示例使用 |

## Flash 与 SRAM 预算

设 Boot、Slot 0、Slot 1、Scratch 的配置容量分别为 `B`、`S0`、`S1`、`T`，两个槽的擦除粒度分别为 `E0`、`E1`。Slot 1 位于内部 Flash 时 `S1_internal = S1`，其他情况下取 0。启用防回退时 `R = E0`，否则 `R = 0`。

| 项目 | 约束 |
| --- | --- |
| 内部 Flash | `B + S0 + S1_internal + T + R <= MCU 可用 CodeFlash` |
| Boot 裸二进制 | 字节数不超过 `B`。需计入 SRAM 执行段和初始化数据在 Flash 中的载入副本 |
| 外置 Flash | `S1 <= flash_size`，实际芯片容量须满足板级配置 |
| 运行应用 | `raw_size <= S0 - E0 - 512`，入口位于 `Flash 基址 + B + 512` 起的应用范围内 |
| `overwrite` 暂存 | `512 + payload_size + tlv_tot_size <= S1 - E1` |
| `swap` 暂存 | `512 + raw_size <= S1 - E1`。要求 `E1 = E0`、`S1 >= S0`、`T >= 2 * E0` |

CH585M 的示例布局为 Boot 预留 32 KiB（默认 UART + USBFS HID 或 USBHS HID）、36 KiB（独立 MSC 或外置 Flash `swap`）、40 KiB（HID+MSC 复合）或 176 KiB（BLE OTA）。按启用功能和链接结果核定容量。切换分区布局后用同一份 TOML 重新构建 Boot、App 和镜像。

CH585M 示例的 CodeFlash 为 448 KiB，擦除扇区为 4096 字节。默认配置的 Boot、Slot 0、Slot 1、Scratch 和防回退扇区合计 444 KiB。应用裸二进制上限为 `200 * 1024 - 4096 - 512 = 200192` 字节。

配置生成器检查 `静态估算 + stack_size + 32 <= MCU SRAM`。静态估算以 8 KiB 为基数，按启用的功能叠加下列开销。

| 功能 | 估算增量 |
| --- | ---: |
| 至少一个内置 CHBoot DFU 通道（UART `chboot_dfu` 或 `both`、USB `hid` 或 `both`、BLE） | 13 KiB |
| UART YModem | 2 KiB |
| USB HID | 3 KiB |
| UF2 MSC | 7 KiB |
| BLE | 20 KiB |
| LZ4 | 5 KiB |
| LZMA | 32 KiB |

Boot 和 App 分别核算链接后的 SRAM。预算关系为 `.highcode_init + .highcode + .data + .bss + 栈 + 对齐开销 <= MCU SRAM - 32`。若应用另用堆、DMA 或 RTOS 任务栈，也应纳入预算。构建后核对链接映射、启动段的运行地址及最大栈深。
