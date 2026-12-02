# CH585EVT 快速开始

## 准备环境

安装 CMake 3.24 或更新版本、Ninja、Python 3.11 或更新版本和 MounRiver Studio（MRS）。准备 CH585EVT、USB 数据线和 WCH-LinkE 或板载 ISP 所需连线。以下命令在仓库根目录的 PowerShell 中执行。

CMake 从配置路径、MRS 默认安装路径和 PATH 查找 RISC-V GCC。可在 Boot 和 App 的配置命令中加入 `-DCHBOOT_MRS_TOOLCHAIN_DIR="C:/path/to/gcc/bin"`。若 SDK 不在默认位置，可在两条 CMake 配置命令中设置 `-DCHBOOT_WCH_SDK_ARCHIVE="C:/path/to/CH585M.zip"` 或 `-DCHBOOT_WCH_SDK_DIR="C:/path/to/CH585M"`。也可用以下命令先解包，随后将输出目录传给 `CHBOOT_WCH_SDK_DIR`。

```powershell
python -m tools.chboot_tool sdk --archive C:/path/to/CH585M.zip
```

`sdk --archive` 和 CMake 都会复用已包含所需文件的 SDK 缓存目录，即使指定了其他压缩包。切换压缩包时，将已解包的目录传给 `CHBOOT_WCH_SDK_DIR`，或用 `sdk --archive <压缩包> --cache-dir <新目录>` 解包后，将该目录传给 Boot 和 App 的 CMake 配置。

## 选择板级配置和密钥

仓库的 `chboot_config.toml` 面向 CH585M，使用 `swap`、内部 Flash 双槽、UART1（TX PA9、RX PA8、921600 baud）和 USBFS HID。CHBoot 的 DFU 触发脚 PB16 使用内部上拉，低有效，默认保持时间为 50 ms。PB22 接板载 Download 按键，保留为 WCH ROM ISP 上电入口。PA0 为状态灯，PA1 为故障灯，均为低电平点亮。USB HID 默认 VID/PID 为 `0x1A86:0x5850`。台架验证可使用仓库配置中的公开开发密钥。

量产时使用以下命令在独占目录生成签名和加密密钥。将现有 `[security]` 表中的对应字段更新为下列值，保留该表中其余所需设置。相对密钥路径以 TOML 所在目录为基准。

```powershell
python -m tools.chboot_tool keygen --out-dir C:/secure/ch585-keys
```

```toml
[security]
allow_dev_keys = false
verify_mode = "ecdsa_p256"
sign_private_key = "C:/secure/ch585-keys/sign_ecdsa.priv.pem"
sign_public_key = "C:/secure/ch585-keys/sign_ecdsa.pub.pem"
encrypt_mode = "ecies_p256"
encrypt_key_source = "C:/secure/ch585-keys/enc_ecies.priv.pem"
```

Boot 的验签代码只需签名公钥，打包和合成出厂镜像需要签名私钥。ECIES 的 Boot 构建需要接收方私钥，打包端可使用对应公钥。私钥应保存在受控目录。

## 构建并合成出厂镜像

```powershell
cmake -S . -B build_ch585 -G Ninja -DCMAKE_BUILD_TYPE=Release --toolchain cmake/toolchain-wch-mrs.cmake
cmake --build build_ch585
cmake -S app_sdk/examples/ch585_blinky -B build_ch585/app -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build_ch585/app

python -m tools.chboot_tool merge --boot build_ch585/chboot.bin --app build_ch585/app/ch585_blinky.bin --version 1.0.0 --sec-cnt 1 -o build_ch585/factory.hex
python -m tools.chboot_tool pack build_ch585/app/ch585_blinky.bin --version 1.0.1 --sec-cnt 2 -o build_ch585/app_blinky.chb
```

Boot 产物为 `chboot.elf`、`chboot.bin` 和 `chboot.hex`，应用的裸二进制为 `build_ch585/app/ch585_blinky.bin`。`factory.hex` 包含 Boot、初始运行镜像和 Slot 0 确认标记。示例用同一份应用二进制打包两个版本，可通过串口输出检查版本变化。启用防回退时，发布流程应给更新分配递增的 `--sec-cnt`。

使用其他 TOML 时，为 Boot 和 App 的 CMake 配置命令指定同一份 `-DCHBOOT_CONFIG_FILE=<绝对路径>`，并为 `pack` 和 `merge` 指定对应的 `--config <路径>`。

## 首次烧录

1. 使用 ROM ISP 时，按住板载 Download 按键，使 PB22 在上电时保持低电平。在 WCHISPTool 中选取对应的 CH585 型号和连接接口。
2. 使用 WCH-LinkE 时，须先通过 WCHISPTool 启用芯片的两线调试接口。将探针设为 RISC-V 模式，按评估板引脚定义接入调试接口及公共地，通过 MRS 下载工具或 WCH-LinkUtility 选择目标。
3. 导入 `build_ch585/factory.hex`，执行下载和校验。新装板或重置分区布局时，应先擦除包含原有镜像和升级状态的用户 Flash 区域。
4. 烧录完成后复位。使用 ROM ISP 时，先释放 Download 按键再复位。

`ch585_blinky` 运行后，通过 USBFS CDC-ACM（VID/PID 为 `1A86:5851`）和 UART1（115200 baud，8N1，PA9 TX、PA8 RX）提供控制台。两个接口均支持 `help`、`info`、`confirm`、`boot`（别名 `dfu`）、`led`、`reset`、`hang`。默认自动确认运行镜像，最多尝试 3 次。每次失败点亮 PA1，3 次均失败后复位。应用正常运行时，PA0 默认每隔约 500 ms 翻转。

## 设备升级

将 PB16 接 GND 后复位或上电，USB 枚举后释放触发脚。示例应用运行时也可将 PB16 接 GND，经过 20 ms 消抖后应用请求复位进入 DFU。进入等待、连接、接收或升级状态时，PA0 点亮，PA1 熄灭。PA0 随传输和交换进度翻转，PA1 在错误发生时点亮。跳转应用前两灯熄灭。

USB HID 升级使用下列命令。UART 升级时，串口模块需与评估板电平兼容、共地并交叉连接 TX/RX。将 `COM5` 替换为本机串口。

```powershell
python -m tools.chboot_tool flash build_ch585/app_blinky.chb --transport usb
python -m tools.chboot_tool flash build_ch585/app_blinky.chb --transport uart --device COM5
```

任选一种通道执行一次。完成传输后，默认 `swap` 配置安装并试运行应用。示例应用初始化后确认镜像，串口应报告 `1.0.1+0`。

在仓库根目录运行以下命令，通过本机回环地址打开 Web Updater。 [Web Updater](../tools/web_updater/index.html)

```powershell
python -m tools.chboot_tool web
```

在支持 WebHID 的 Chromium 浏览器中选择 **USB HID**，单击 **Connect** 并授权 CHBoot 设备。导入 `app_blinky.chb` 后，核对镜像中的目标、产品和版本，单击 **Start upgrade**。使用 **Serial** 通道时，选择 921600 baud 和 **CHBoot DFU**。

### 其他通道

按所选通道修改 TOML 后重建 Boot。若 `boot_size` 或其他分区布局变更，须用同一份 TOML 重建 App，再生成 `factory.hex` 和 `.chb` 并烧录新的 `factory.hex`。各通道示例的 Boot 分区容量见 [配置参考](CONFIG_REFERENCE.md)。

UF2 MSC 枚举为 `CHBOOT` 磁盘后，可复制 `.uf2`。直接复制 `.chb` 要求容器占用连续的数据扇区。`flash --transport uf2` 将 `.chb` 转换为带块号的 UF2 后写入磁盘。将 `E:/` 替换为设备盘符。UART 配置为 `ymodem` 或 `both` 时可选择 YModem。BLE 命令行依赖 `bleak`，并按设备名或地址连接。

```powershell
python -m tools.chboot_tool flash build_ch585/app_blinky.chb --transport uf2 --mount E:/
python -m tools.chboot_tool flash build_ch585/app_blinky.chb --transport uart --device COM5 --protocol ymodem
python -m tools.chboot_tool flash build_ch585/app_blinky.chb --transport ble --device CHBoot-OTA
```
