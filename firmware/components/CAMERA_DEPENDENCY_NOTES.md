# 摄像头组件来源与本地调整

- `usb`：Espressif USB Host 1.5.0。
- `usb_host_uvc`：Espressif UVC Host 2.5.2；其 manifest 通过 `override_path: ../usb` 使用工程内的固定 USB 组件，避免编译时另外联网解析版本。
- `esp_jpeg`：Espressif JPEG 1.3.1，保留上游许可证；`jpeg_decoder.c` 的输入回调补充了跳过数据时的边界检查，截断的 JPEG 段不会把读取位置推进到输入缓冲之外。解码算法和缺省 Huffman 表未改动。

下载页面、压缩包地址及 SHA256 见 `camera_dependencies.json`。本地主机检查对 Win64 回调的 `size_t` 做了测试专用适配，未将这种平台适配写入固件源码。
