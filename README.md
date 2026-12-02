# CHBoot

CHBoot 是面向沁恒（WCH）RISC-V MCU 的 Bootloader 与固件升级 SDK。

## 项目特色

- **单文件配置**　`chboot_config.toml` 推导并校验分区，生成 C 配置头文件与 GCC 链接脚本。
- **固件安全**　ECDSA-P256 验签、ECIES-P256 / PSK 载荷加密、单调安全计数器防回退、UID 绑定外置 SPI Flash 交换加密。
- **掉电恢复**　`swap` 按日志恢复交换，未确认的试运行遇看门狗复位自动回滚。`overwrite` 安装后擦除 Slot 1 残留密文，`single` 支持恢复升级。
- **多通道升级**　共用 `.chb` 容器，支持免驱 USBFS / USBHS（HID、UF2 MSC 拖拽、HID+MSC）、UART（CHBoot DFU / YModem）和 BLE 5.4 GATT（关闭时额外占用 0 B Flash / SRAM）。
- **主机工具**　Python CLI 与 WebHID、WebSerial、Web Bluetooth 升级页。
- **流式解压**　LZ4 / LZMA 边收边解边写。

## 支持芯片（Supported MCUs）

下表列出当前支持的型号、可分区的 CodeFlash 容量和 SRAM 容量。通信外设按芯片规格列出。

| 系列 | 青稞 RISC-V 内核 | 支持型号与资源（CodeFlash / SRAM） | 通信外设 | 当前状态 |
| --- | --- | --- | --- | --- |
| CH585 | V3C | `CH585M`、`CH585F`（448 / 128 KiB） | UART、USBFS、USBHS、BLE 5.4 | 已支持 |

硬件规格见沁恒官方资料：[CH585 数据手册](https://www.wch.cn/downloads/CH585DS1_PDF.html)。

在 `[target].mcu` 选择目标型号。`ports/` 提供硬件移植接口，`tools/chboot_tool/mcu_db.py` 定义型号的存储几何、指令集和外设能力，构建系统按系列准备 WCH SDK。移植方法见 [MCU 移植指南](docs/PORTING_GUIDE.md)。

## 升级模式与通道

升级模式由 `[partition].mode` 选择，各升级通道独立启用。通道可用性取决于目标 MCU、板级外设和 SDK。

| 模式 | 写入与安装 |
| --- | --- |
| `single` | 直接写入 Slot 0 |
| `overwrite` | 先暂存至 Slot 1，校验后覆盖 Slot 0 |
| `swap` | 通过 Scratch 交换两槽，试运行期间在 Slot 1 保留旧镜像 |

CRC32 和 SHA-256 提供完整性校验。签名模式验证升级容器和运行镜像。板级扩展在 `user/` 定义生命周期钩子，按 Link、Protocol、DFU Sink 三层接入自定义通道。

## 目录

```text
chboot/
|-- chboot_config.toml     板级配置
|-- core/                  引导、镜像校验和升级状态机
|-- transport/             DFU、YModem 和 UF2
|-- ports/                 WCH 与 PC 模拟端口
|-- crypto/                签名校验和加解密
|-- compress/              流式解压
|-- drivers/               外置 Flash 驱动
|-- user/                  板级钩子与通道模板
|-- app_sdk/               应用接口与板级示例
|-- cmake/                 工具链、SDK 和配置生成
|-- third_party/           内置芯片厂商静态库（如 CH585 BLE 库）
|-- keys/                  公开开发密钥
|-- tools/chboot_tool/     命令行工具
|-- tools/web_updater/     浏览器升级器
|-- tests/host_sim/        PC 掉电与升级回归测试
|-- tests/test_crypto_compress/  密码与压缩互操作测试
|-- tests/test_tool/       主机工具单元测试
`-- docs/                  集成文档
```

## 构建与烧录

安装 Python 3.11 或更新版本、CMake 3.24 或更新版本、Ninja 和 MounRiver Studio（MRS）RISC-V GCC。以下命令在仓库根目录执行，使用启用 UART 和 USBFS HID 的 CH585M 示例配置。量产密钥及 MRS 路径设置见 [快速开始](docs/QUICKSTART.md)。

```powershell
cmake -S . -B build_ch585 -G Ninja -DCMAKE_BUILD_TYPE=Release --toolchain cmake/toolchain-wch-mrs.cmake
cmake --build build_ch585
cmake -S app_sdk/examples/ch585_blinky -B build_ch585/app -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build_ch585/app
python -m tools.chboot_tool merge --boot build_ch585/chboot.bin --app build_ch585/app/ch585_blinky.bin --version 1.0.0 --sec-cnt 1 -o build_ch585/factory.hex
python -m tools.chboot_tool pack build_ch585/app/ch585_blinky.bin --version 1.0.1 --sec-cnt 2 -o build_ch585/app_blinky.chb
```

在 CH585M-EVT 上，短接 `P2.4` 与 `P2.20` 将 `PA0` 接至状态灯 `LED0`，短接 `P2.5` 与 `P2.22` 将 `PA1` 接至故障灯 `LED1`。两灯均为低电平点亮。`P2.23` 为 `PB16`，板载 Download 按键连接 `PB22`，用于 WCH ROM ISP。

使用 WCHISPTool 或 WCH-LinkE 烧录 `build_ch585/factory.hex`。使用 WCH-LinkE 前，须先通过 WCHISPTool 启用芯片的两线调试接口。将内部上拉的 `PB16` 接 GND 并复位或上电，保持低电平至少 50 ms，或在示例应用运行时将 `PB16` 接 GND 触发复位。进入 CHBoot DFU 后执行下列命令。

```powershell
python -m tools.chboot_tool flash build_ch585/app_blinky.chb --transport usb
```

## 文档

- [快速开始](docs/QUICKSTART.md)
- [架构与镜像格式](docs/ARCHITECTURE.md)
- [配置参考](docs/CONFIG_REFERENCE.md)
- [板级定制指南](docs/CUSTOMIZATION_GUIDE.md)
- [应用集成指南](docs/APP_INTEGRATION.md)
- [MCU 移植指南](docs/PORTING_GUIDE.md)

## 许可证

项目采用 [Apache-2.0](LICENSE)。

内置 CH585 BLE 库的来源、版权和使用条款见 [WCH BLE NOTICE](third_party/wch/ch585/ble_lib/NOTICE)。
