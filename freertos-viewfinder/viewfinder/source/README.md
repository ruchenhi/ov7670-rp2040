# RP2040 USB 相机取景程序（Windows）

这是使用 Windows Media Foundation 和 Win32 编写的 Windows 10/11 64 位 C++ 取景程序。程序列出电脑可用的摄像头，让使用者手动选择；它不会自动打开笔记本内置摄像头。视频由系统转换为 RGB32 后显示，可将最近一帧保存为 BMP 照片。

## 使用

1. 将配套的 RP2040 FreeRTOS 相机固件烧录到板卡，连接 OV7670 和 USB 数据线。硬件电压及引脚请查看固件说明。
2. 打开 `rp2040_viewfinder.exe`。点击 **Refresh** 刷新设备，在下拉框手动选择项目摄像头；名称可能是 `TinyUSB Device`，以电脑实际显示为准。
3. 点击 **Start** 启动取景。程序要求所选设备支持 160×120 YUY2，并检查设置后的原始格式；不支持或设置失败时会报告错误。状态行显示转换后画面的实际宽高，画面居中显示。
4. 点击 **Save photo**，选择位置保存当前最近一帧为 BMP；点击 **Stop** 停止取景。

如果设备未显示，请检查数据线、固件、供电和 Windows 摄像头权限后点击 Refresh。如果提示系统缺少 Media Foundation，可能需要安装对应 Windows 版本的 Media Feature Pack。停止时程序请求媒体源关闭并等待取帧线程退出；若设备驱动在断连或异常时无响应，窗口可能暂时卡住。电脑端取景不能证明摄像头已通过课程实测：颜色范围、方向、帧同步、帧率和实际成像效果都需使用真实硬件验证。

## 构建

需要 Windows、CMake、Ninja 和带 Windows SDK 头文件/导入库的 C++17 编译器（本次使用 MinGW-w64 GCC 16.1）。项目使用系统的 Media Foundation，不需要 OpenCV。

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

生成的 `build/rp2040_viewfinder.exe` 在 MinGW 构建时静态链接 GCC/C++ 运行库；仍依赖 Windows 系统提供的 Media Foundation 和 UCRT。源程序未实现人脸检测、自动对焦或打印。
