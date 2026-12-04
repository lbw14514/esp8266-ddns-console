# ESP8266 DDNS 控制台 开发说明

面向要改代码的人。普通使用与配网看 [README.md](README.md)，运行原理、DDNS 调度与厂商接口细节看 [TECHNICAL.md](TECHNICAL.md)。

作者 雾雨卢本伟

## 构建环境

| 项 | 值 |
| --- | --- |
| 构建工具 | PlatformIO Core 6.2.0 |
| 平台 | `espressif8266@4.2.1` |
| 框架 | arduino |
| 开发板 | `nodemcuv2`（NodeMCU 1.0，4MB flash） |
| 编译告警 | `-Wall -Wextra` |
| 第三方库 | `ESP8266Ping` 1.0.0、`ArduinoJson` 6.21.5，版本在 `platformio.ini` 里写死 |

```bash
pio run              # 编译
pio run -t upload    # 烧写
pio run -t erase     # 擦除 flash
pio device monitor   # 串口日志 115200
```

ArduinoJson 不能升到 7.x：v7 改了 `StaticJsonDocument` / `DynamicJsonDocument` 接口，升级必须同步改代码。

## 目录结构

| 路径 | 内容 |
| --- | --- |
| `src/main.cpp` | 配置读写、页面分块发送、连接状态机、启动与 `loop` |
| `src/app_context.h` | 三个源文件共用的 `DeviceConfig`、常量与全局状态声明 |
| `src/net_wifi.cpp` | WiFi 连接、DHCP 地址与静态 IP 冲突顺延 |
| `src/net_ddns.cpp` | 公网 IP 探测、三家 DNS API、通用 Callback、DDNS 调度 |
| `src/web_ui.h` | 内嵌 CSS、JS 与两套页面正文，用 `__NAME__` 占位符替换 |
| `src/tls_roots.h` | 5 个公共根证书 PEM，按目标主机名选用 |
| `.github/workflows/build.yml` | CI，只做编译 |

## 改代码时要知道的约束

- 页面不能先拼成一个大 String 再发：整页约 24KB，ESP8266 没有这么多连续堆。发送走 `streamSection`，按 448 字节从 flash 读取、块内替换占位符，跨块占位符留到下一块。
- 配置结构体 `DeviceConfig` 直接写进 EEPROM 前 4KB，靠 `magic` + CRC32 + 范围三重校验。动结构体字段必须同时改 `CONFIG_MAGIC`，否则旧设备会读成损坏配置并恢复默认值。
- 配置里的 WiFi 密码与云厂商密钥是明文，没有加密，这是硬件限制，文档里已写明风险。
- 配网页与仪表盘共用同一套表单字段，`/save` 在两个页面上走的是不同处理函数，改字段要两边都看。
- 页面样式只用 4 8 12 16 24 32 的间距与 6 10 16 的圆角，不要加渐变、发光或彩色阴影。

## CI

`.github/workflows/build.yml` 在 ubuntu 上装 PlatformIO 6.2.0 后编译 `env:nodemcuv2`，push 与 PR 都跑。仓库目前只有这一个 env，新增 env 时在 workflow 的 matrix 里补一项。

## 测试现状

没有自动化测试，改动只能上板验证。可以考虑把 `parsePort`、`configRangeValid`、`percentEncode`、`base64Encode` 这几个纯函数抽出来，加一个 `env:native` 用 Unity 跑单测再接进同一条 workflow。

## 提交

一个提交一个主题，源码改动与文档同步分开提交。
