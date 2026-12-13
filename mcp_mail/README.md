# 小智邮件服务部署

这套 Python 服务运行在能访问开发板的局域网电脑上。从小智官方 MCP 接入点接收工具调用，通过本机通讯录和 QQ 邮箱 SMTP 生成、核对和发送邮件。照片附件来自固件按请求临时抓拍的 JPEG。草稿和待发附件保存在本机运行目录。

## 准备与配置

1. 先在板上运行固件 `2.13.1-mail-photo.1`，确认设备与电脑可以在局域网互访。
2. 把 `config.local.json.example` 和 `contacts.json.example` 分别复制为 `config.local.json` 与 `contacts.json`。填写真实发件账号、SMTP 授权码、联系人和小智后台该设备使用的完整 MCP 接入点地址。
3. 让 `board_key` 与构建固件时本机的 `firmware/main/mail_bridge_key.h` 一致。将开发板网页状态中的 MAC/设备 ID 填入 `board_device_id`。可保留 `board_url` 为 `auto` 开启局域网发现，也可填写开发板的 HTTP 地址。
4. 在本目录用 PowerShell 安装依赖、核对配置、启动服务。

```powershell
.\Install.ps1
.\Start.ps1 -Check
.\Start.ps1
```

也可双击 `Start.cmd` 启动。配置检查只验证本地字段。运行中更改配置或源码后重启服务和设备对话，让工具列表重新加载。

## 实际操作

说出收件人、主题和内容，让小智生成草稿。通过 TFT 或网页查看草稿，必要时修改，另起一轮明确说「确认发送」。明确要求拍照作为附件时，需要安装 UVC 摄像头。服务绑定草稿版本与附件摘要，重拍后重新确认。状态由小智官方对话、局域网设备和电脑邮件服务共同提供。

本机联系人、邮箱授权码、设备配对密钥和 MCP 接入点均由部署时配置；仓库只保存示例文件与程序。
