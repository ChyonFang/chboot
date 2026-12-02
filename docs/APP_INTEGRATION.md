# 应用集成指南

## 链接地址和镜像文件

Slot 0 的前 `0x200` 字节保存镜像头。应用 Flash 链接起点为 `CHBOOT_FLASH_BASE + CHBOOT_SLOT0_OFFSET + 0x200`，末扇区用于槽尾状态。默认 CH585M 配置的应用起点为 `0x00008200`，裸应用上限为 200192 字节。

导出并打包应用时使用裸二进制。打包器添加镜像头，使入口默认指向应用链接起点。使用自定义入口时，`--load-addr` 必须是位于裸应用范围内的偶数地址。初次烧录使用 `merge` 合成的出厂镜像，升级传输使用 `pack` 生成的容器。

## CMake

示例的 CMake 配置使用与 Boot 相同的 TOML 运行完整的 `codegen`，生成 `generated/app_export/chboot_app_layout.h` 和 `generated/app_export/app_linker.ld`。配置 `encrypt_mode = "ecies_p256"` 时，完整配置生成需要 `encrypt_key_source` 指定的接收方私钥。示例启用 `CHBOOT_WCH_APP_ONLY`，链接 `chboot_app`、`chboot_port` 和所需的 WCH SDK。自定义应用目标也使用生成的链接脚本和芯片启动文件，链接完成后通过目标工具链的 `objcopy -O binary` 导出二进制。示例构建定义见 [ch585_blinky/CMakeLists.txt](../app_sdk/examples/ch585_blinky/CMakeLists.txt)。

```powershell
cmake -S app_sdk/examples/ch585_blinky -B build_ch585/app -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build_ch585/app
```

产品配置通过 `-DCHBOOT_CONFIG_FILE=<绝对路径>` 传入。构建示例时，产物为 `build_ch585/app/ch585_blinky.bin`。

## MounRiver Studio IDE

在仓库根目录运行 `export-app`，导出可独立集成的 App SDK 源码和头文件、布局头 `chboot_app_layout.h` 及链接脚本 `app_linker.ld`。

```powershell
python -m tools.chboot_tool export-app --config chboot_config.toml --out-dir build_ch585/app_export
```

1. 将导出目录中的 `chboot_app.c` 加入应用工程，并将同目录设为头文件搜索路径。导出的布局头和 `app_linker.ld` 必须来自同一配置。
2. 在 MRS 链接设置中选用导出的 `app_linker.ld`，保留与目标芯片匹配的 SDK 启动文件。`CH585` 使用 `-march=rv32imc_zba_zbb_zbc_zbs_xw` 和 `-mabi=ilp32`。检查入口 `_start`、启动段的 SRAM 拷贝及保留区。
3. 由应用侧 BSP 或 CHBoot 端口提供 `chboot_port_get_flash()`、`chboot_port_write_dfu_request()` 和 `chboot_port_system_reset()`。应用应在调用 SDK 的 Flash 接口之前完成 BSP 和所需 Flash 设备初始化。复用 WCH 端口源码时，使用完整 `codegen` 生成的配置及对应的 WCH SDK。
4. 开启二进制输出。编译链接后将裸应用 `.bin` 交给 `pack` 或 `merge`。

## 试运行确认

当 `swap` 以试运行模式安装新应用时，Slot 1 保存上一版，直到新应用确认。应用应在外设和关键功能检查通过后调用 `chboot_app_confirm()` 并检查返回值。该调用写入 Slot 0 确认标记，支持已确认时重复调用。`chboot_app_is_confirmed()` 读取确认状态。启用看门狗时，启动代码和应用需在允许时间内接手喂狗。试运行应用在确认前复位，将触发下一次引导回滚。

`ch585_blinky` 的 CMake 选项默认为 `CHBOOT_APP_AUTO_CONFIRM=ON`，初始化后最多尝试确认 3 次，持续失败时复位。设为 `OFF` 可通过控制台的 `confirm` 命令手动确认。

在 `swap` 模式下，试运行未确认期间，`chboot_app_erase_slot1()`、`chboot_app_write_slot1()` 和 `chboot_app_set_pending()` 返回 `CHBOOT_ERR_STATE`，保护 Slot 1 的回滚副本。若产品绕过 SDK 直接访问 Flash，须遵守同样的保护条件。

## Slot 1 后台下载

`overwrite` 和明文 Slot 1 的 `swap` 支持应用在运行中接收更新。应用负责传输状态、完整长度和失败重试。外置加密 `swap` 由 Boot 的 DFU 通道接收升级容器，应用确认后，以下三个 Slot 1 接口均返回 `CHBOOT_ERR_UNSUPPORTED`。

| 接口 | 约束 |
| --- | --- |
| `chboot_err_t chboot_app_erase_slot1(uint32_t len)` | 给出待存镜像长度。非零调用先清除待安装状态，再向上按扇区擦除数据区 |
| `chboot_err_t chboot_app_write_slot1(uint32_t offset, const void *data, size_t len)` | 从 Slot 1 相对偏移写入。数据上限为 Slot 1 容量减一个擦除扇区 |
| `chboot_err_t chboot_app_set_pending(bool permanent)` | 数据全部写入后提交待安装标记。`swap` 中 `false` 请求试运行，`true` 请求永久安装 |

`overwrite` 在 Slot 1 暂存 `.chb` 容器，Boot 在后续启动时校验并覆盖安装。标准 `swap` DFU 在接收过程中按容器配置解密、解压，将明文载荷流式写入 Slot 1。容器与明文载荷校验通过后，依次提交运行镜像头和待安装标记。

应用在 `swap` 模式下后台下载时，以 `pack --runtime` 生成带运行头的明文镜像，再按顺序擦除、写入和提交。后台接口负责 Flash 写入和标记提交，Boot 在安装前校验镜像。提交成功后，由应用复位进入正常引导，Boot 随后处理待安装请求。`single` 的 Slot 1 接口返回 `CHBOOT_ERR_UNSUPPORTED`。

```powershell
python -m tools.chboot_tool pack build_ch585/app/ch585_blinky.bin --config chboot_config.toml --runtime --version 1.0.1 --sec-cnt 2 -o build_ch585/app_blinky.img
```

## 请求进入 DFU

调用 `chboot_app_reboot_to_dfu(CHBOOT_CHANNEL_ANY)` 写入保留 SRAM 请求并复位。可用 `CHBOOT_CHANNEL_UART`、`CHBOOT_CHANNEL_USB`、`CHBOOT_CHANNEL_BLE` 或 `CHBOOT_CHANNEL_CUSTOM` 指定首选通道。应用应先落盘需保留的状态并结束外设事务。Boot 消费一次请求，并优先轮询相应通道。

`ch585_blinky` 的控制台使用 USBFS CDC-ACM（VID/PID 为 `1A86:5851`）和 UART1（115200 baud，8N1，PA9 TX、PA8 RX）。两个接口均支持 `help`、`info`、`confirm`、`boot [any|usb|uart|ble]`（别名 `dfu`）、`led`、`reset`、`hang`。省略通道参数时，Boot 优先轮询 USB。

用 `chboot_app_get_running_version(&version)` 读取当前 Slot 0 镜像头中的版本，供设备状态和升级记录使用。该接口仅检查魔数、头部长度、头部版本及容器标志。镜像的完整性与来源由 Boot 按配置校验。公开接口见 [chboot_app.h](../app_sdk/include/chboot_app.h)。
