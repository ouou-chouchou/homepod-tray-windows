# HomePodTray v0.2.2

在 Windows 上把指定应用（例如 QQ 音乐）的声音通过 AirPlay 2 投射到 HomePod / HomePod mini。

这是基于 v0.1.0 重新构建的版本，重写了音频采集、时钟同步、会话管理和界面；AirPlay 2 协议部分基于内置的 `airplay2-sender-cpp` 并持续完善诊断与稳定性。改动记录见 [docs/v0.2.2-改动说明.md](docs/v0.2.2-改动说明.md) 与 [docs/v0.2.1-改动说明.md](docs/v0.2.1-改动说明.md)。

## 使用前准备

1. Windows 11（“只投勾选的应用”需要 Windows 10 build 20348 以上；更老的系统请用“虚拟声卡录音端”来源）。
2. HomePod 已用 iPhone 设置好，并与电脑在同一局域网。
   “家庭”App → 家庭设置 → 扬声器与电视 → 允许访问：选“所有人”或“同一网络上的任何人”（本程序不支持 PIN 配对）。
3. 推荐安装 [VB-Cable](https://vb-audio.com/Cable/)，然后在 Windows“设置 → 声音 → 音量合成器”中把要投射的应用（如 QQ 音乐）的输出设备改成 **CABLE Input**。
   这样电脑扬声器不会同时出声，其它程序照常使用扬声器。不装 VB-Cable 也能投射，只是电脑会同时出声。

## 使用

1. 运行 `HomePodTray.exe`，程序启动时会自动搜索局域网里的 HomePod。
2. 在“HomePod”下拉框选择设备（搜索不到时可直接填 IP）。
3. “音频来源”：
   - **只投勾选的应用（推荐）**：在列表中勾选应用。勾选变化会实时生效，不需要重连。
   - **虚拟声卡录音端**：投射所有输出到 CABLE Input 的声音，适合 Windows 10 或按应用采集不可用的情况。
4. 点“连接”。关闭窗口会缩到托盘继续运行，右键托盘图标可以断开或退出。

其它选项：

- **延迟调节**：提供「标准（约 1.8 秒）」「较低（约 0.6 秒）」「低（约 0.35 秒，推荐）」「很低（约 0.25 秒）」「最低（约 0.2 秒）」五档，可大幅缩短播放/暂停/切歌响应时间；连接中切换会自动重连生效。
- **断线自动重连**（默认开）：遇到网络中断会按 2/3/5/10/20/30 秒间隔最多重试 6 次。
  HomePod 主动结束投射（通常是被手机接管）时不会重连，不会和手机抢。
- **程序启动后自动连接**、**登录 Windows 后启动（托盘）**：按需勾选。
- **HomePod + 电脑默认输出**：同时在电脑上播放。HomePod 有约 2 秒固有延迟，两边不同步属于正常现象。

## 诊断

- “打开日志”：`%LOCALAPPDATA%\HomePodTray-v0.2\HomePodTray.log`，每 10 秒记录一次缓冲、时钟补偿、欠载、重传等统计。
- `HomePodTray.exe --selftest`：只读自检，不连接 HomePod。内容包括列出音频设备和会话、搜索 HomePod、两种采集方式各采 8 秒，
  以及向 CABLE 发送一段听不见的 1 kHz 测试音并采集回来核对电平和频率。结果写入 `selftest.txt` 并自动打开。
- `HomePodTray.exe --session-test 600 [--cable]`：无界面地连接 HomePod 跑指定秒数，状态写入日志（开发测试用）。

设置和日志保存在 `%LOCALAPPDATA%\HomePodTray-v0.2\`，与旧版本互不影响。首次运行会自动导入 v0.1.x 的设置。

## 编译

需要 Visual Studio 2022 或 Build Tools（“使用 C++ 的桌面开发”）。在本目录运行：

```
build.cmd
```

这会完成 Release 编译并运行全部测试，产物为 `build\HomePodTray.exe`（单文件，静态链接运行库）。
`third_party\mbedtls` 是 vendored 协议库固定使用的 Mbed TLS v3.6.0 源码，用于离线编译。

## 目录

```
app/        应用代码（界面、采集、引擎、发现、配置、DSP）
vendor/     airplay2-sender-cpp（AirPlay 2 发送端协议实现）
tests/      单元测试（重采样质量、时钟漂移仿真、配置、预缓冲门控）
third_party/mbedtls  加密库源码（离线构建用）
assets/     图标
```

## 开发文档

软件结构、连接流程、日志说明、构建步骤和版本历史见 `docs\` 目录。

许可：应用代码 Apache-2.0；第三方组件见 THIRD_PARTY.md 与 vendor 目录内的许可文件。
