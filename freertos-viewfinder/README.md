# FreeRTOS 相机与 Windows 取景器

本版本包含 RP2040 FreeRTOS 相机固件和 Windows C++ 取景程序。开发板通过 USB UVC 发送视频，电脑端可选择摄像头、实时显示画面，并将当前帧保存为 BMP。

## 文件

- `rp2040_ov7670_camera_freertos.uf2`：RP2040 固件，内容与原 FreeRTOS 版相同。
- `firmware/`：固件源码、FreeRTOS 内核子集与接线、构建说明。
- `viewfinder/rp2040_viewfinder.exe`：Windows 64 位取景程序。
- `viewfinder/source/`：取景程序 C++ 源码及构建说明。

## 使用方法

1. 按 [固件说明](firmware/README.md) 核对模块供电和引脚，向 RP2040 烧录 UF2，连接摄像头和 USB 数据线。
2. 在 Windows 上启动 `viewfinder/rp2040_viewfinder.exe`，按 **Refresh** 刷新设备列表，手动选择相机；设备名可能为 `TinyUSB Device`。
3. 点击 **Start** 打开取景画面。点击 **Save photo** 选择位置保存一张 BMP 照片；点击 **Stop** 停止预览。

取景程序要求视频设备提供 160×120 YUY2，画面由 Windows Media Foundation 转为 RGB32 后显示。程序不会自动选择或开启内置摄像头。Windows 摄像头隐私权限、Media Foundation 和 UCRT 必须可用；部分 Windows N 版本可能需要安装 Media Feature Pack。

固件与取景程序均已编译，并已连接 RP2040 和 OV7670 完成 UVC、分辨率和图像传输验证。当前后台读取约 10 fps，内容更新约 4.6 fps，读取中包含重复帧。USB 描述符中的 10 fps 是配置值，不能作为实际内容更新率。

本版本只把画面传到电脑取景和保存；是否认可依赖电脑的取景方式，请向课程教师确认。
