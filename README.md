# RP2040 + OV7670 简易相机

基于 RP2040 Pico 类开发板和不带外置 FIFO 的 OV7670 摄像头模块，通过 USB UVC 向电脑输出 160×120 的 YUY2 图像。项目包含裸机、FreeRTOS 和 FreeRTOS 加电脑取景程序三个版本。

**当前状态：**裸机和 FreeRTOS 固件均已交叉编译并检查 UF2 文件，但尚未在开发板和摄像头上烧录验证。图像、帧率、曝光和 USB 稳定性均需实测；不要将其作为已完成的人像拍摄结果。

## 项目目录

| 版本 | 源码与说明 | UF2 |
| --- | --- | --- |
| 裸机 | [bare-metal/source](bare-metal/source/README.md) | [裸机 UF2](bare-metal/rp2040_ov7670_camera.uf2) |
| FreeRTOS | [freertos/source](freertos/source/README.md) | [FreeRTOS UF2](freertos/rp2040_ov7670_camera_freertos.uf2) |
| FreeRTOS + Windows 取景器 | [freertos-viewfinder](freertos-viewfinder/README.md) | [取景器版 UF2](freertos-viewfinder/rp2040_ov7670_camera_freertos.uf2) |

两版均包含颜色修正接口、伽马、滤波、自动白平衡、数字变焦、数字黑电平校正及 OV7670 曝光控制代码。OV7670 内部完成感光、采样和 A/D 转换；黑电平算法作用于传感器数字输出，不能视为对模拟 ADC 的校准。颜色矩阵当前为单位阵，需实物和色卡数据标定。

FreeRTOS 版使用 RP2040 单核，将 USB、相机处理和按键分为三个任务，任务间以队列交接帧和命令。TinyUSB 采用 `OPT_OS_NONE`，由 USB 任务轮询。采集同步仍需实机验证；快速停流并重启时可能出现停帧。

## 硬件接线

这里是 GPIO 编号，不是 Pico 物理引脚号。详细说明见各版本目录。

| OV7670 | RP2040 |
| --- | --- |
| D0–D7 | GP6–GP13，依次对应 |
| PCLK / HREF / VSYNC | GP14 / GP15 / GP16 |
| XCLK / SDA / SCL / RST | GP3 / GP4 / GP21 / GP17 |
| GND | GND |
| VCC | 按实际模块供电要求接入；参考方案使用 3V3(OUT) |

可选按键：GP18 接 GND 触发遮光帧校准，GP19 接 GND 切换 1×/2×变焦。使用前须核对模块供电、信号电平、SCCB 上拉及 PWDN 引脚要求，以及开发板引脚是否齐全。

## 构建与烧录

依赖 Pico SDK 1.5.1（含 TinyUSB）、Arm GNU 工具链、CMake 和 Ninja。FreeRTOS 版附带所需的 FreeRTOS-Kernel 源码。配置 `PICO_SDK_PATH` 并将 `arm-none-eabi-gcc` 加入 PATH 后，在所需版本的 `source` 目录执行：

```powershell
# 将下面的路径改成实际的 Pico SDK 目录。
$env:PICO_SDK_PATH = 'C:\path\to\pico-sdk-1.5.1'
# 使用 CMake 4 时需要此兼容设置。
$env:CMAKE_POLICY_VERSION_MINIMUM = '3.5'
cmake -S . -B build -G Ninja -DBOARD=pico_sdk -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
```

一般可按住 Pico 的 BOOTSEL 按钮连接 USB 数据线，将相应 UF2 复制到 `RPI-RP2` 设备。实际兼容板的操作以其说明为准，首次使用前请核对接线和电源。

## 参考来源与许可

基础相机工程：<https://github.com/mxyxbb/rp2040_ov7670_usb_camera>，参考提交 `c1020302d3dfc00a8ebefed629d97360c3f12168`。各文件原有版权和许可声明予以保留；该上游仓库未发现明确覆盖全部文件的统一许可证，使用或再次分发前需核实相关文件授权。

FreeRTOS 版包含 [FreeRTOS-Kernel V10.5.1](https://github.com/FreeRTOS/FreeRTOS-Kernel) 的必要源码及其许可证，RP2040 移植文件保留其 BSD-3-Clause 声明。Pico SDK 和 TinyUSB 使用各自的许可。
