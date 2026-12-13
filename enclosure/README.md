# ESP32-S3 v9 打印外壳

| 文件 | 用途 |
| --- | --- |
| `ESP32S3_Case/` | Fusion 360 建模脚本、PCB 布局参考与 v9 尺寸参数 |
| `print-v9/01_Bottom_Tray.stl` | 底壳，沿用开发记录已试装的底壳版本 |
| `print-v9/02_Flat_Lid.stl` | 平面上盖，保留屏幕、麦克风、扬声器、按键和指示灯开口 |
| `print-v9/03_Fit_Gauge_optional.stl` | 底壳试装件 |
| `print-v9/04_Speaker_Fit_Gauge_optional.stl` | 扬声器孔位试装件 |
| `print-v9/TFT_Shim_*.stl` | TFT 垫片，按实际装配选择厚度 |

STL 单位为毫米，来自 `STL_checked_v9` 核对版。底壳和上盖分开切片。打印后清理上盖卡舌和底壳卡窗毛边，再从屏幕一端压合。v9 上盖封住核心板双 USB-C 正上方的孔，底板供电 Type-C 和摄像头 USB-A 仍可从侧面接入。

需要调整时，在 Fusion 的「实用工具 → 脚本和附加模块」中添加 `ESP32S3_Case`，编辑同目录的 `case_config.json` 后运行脚本。在重新导出前检查接口和扬声器的实物间隙。
