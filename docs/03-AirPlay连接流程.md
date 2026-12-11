# 03 AirPlay 连接流程

## 用到的网络连接

| 连接 | 方向 | 用途 |
|---|---|---|
| TCP 7000（控制连接） | 电脑 → HomePod | RTSP 命令：配对、SETUP、RECORD、音量、保活、TEARDOWN。配对后全程加密 |
| TCP 事件通道 | 电脑 → HomePod | HomePod 推送的事件（端口由 HomePod 分配） |
| UDP 音频 | 电脑 → HomePod | 音频包 |
| UDP 控制 | 双向 | 电脑每秒发同步包；HomePod 请求补发丢包 |
| UDP 对时 | HomePod → 电脑 | HomePod 定期向电脑请求时间（NTP 格式），电脑回复 |

后两种需要 HomePod 能主动连到电脑。如果 Windows 防火墙拦截，会出现“能连上但过一会儿断开”。发布包里的 `allow-firewall.ps1` 可以添加放行规则。

## 一次连接的步骤

日志里能看到每一步（以 `Cast:` 开头）：

1. `RAOP connecting` → `RTSP connected`：建立 TCP 控制连接
2. 配对（临时配对，无需 PIN）→ `control channel now ENCRYPTED (post pair-verify)`
3. `GET /info ok`：读取设备信息
4. `session SETUP ok, eventPort=...`：建立会话，拿到事件通道端口
5. `event channel open`：连上事件通道
6. `RECORD reply (200)`
7. `stream SETUP ok, dataPort=... controlPort=...`：拿到音频和控制的 UDP 端口
8. `RAOP streaming to ...` / `streaming to ... (attempt N)`：开始推流

握手整体超时 10 秒。

## 推流期间

- **音频包**：每 8 ms 检查一次，按 44100 帧/秒的速度发，每包 352 帧。没有声音时也持续发静音包，否则 HomePod 会认为流断了。
- **预缓冲闸门**：缓冲先攒到 200 ms 才送真实音频；欠载后重新攒，避免碎片化的断续。
- **同步包**：每秒一个，告诉 HomePod“这个时间戳对应哪个时刻”。
- **补发**：最近 1024 个包（约 8 秒）留在内存里，HomePod 报告丢包时补发。
- **对时**：HomePod 大约每 2.5 秒问一次时间，电脑回复。
- **保活**：每 2 秒在控制连接上发 `POST /feedback`，并校验回复；若发出保活后 6 秒内无任何控制回复，判定 HomePod 无响应并主动重连。
- **事件通道**：握手时先等事件通道连上再发 `RECORD`，TCP 开启 `SO_KEEPALIVE`；事件通道出现套接字错误或解密失败会触发重连（正常 FIN 仍交由控制通道判断是否被接管）。
- **音量**：连接时发一次，1.5 秒后再发一次（有些设备会忽略第一次），拖动滑块时合并节流（每 80 ms 最多发一次）。

## 结束与失败

### 用户点“断开”

发送 TEARDOWN，正常关闭，不重连。

### 失败分类（`engine.cpp` 的 `classifyFailure`）

| 类别 | 判断依据 | 处理 |
|---|---|---|
| 网络故障 | socket 错误、超时、连接被拒、网络不可达 等 | 自动重连（若开启） |
| HomePod 主动结束 | HomePod 正常关闭了连接，且之前没有 socket 错误 | **不重连**。这通常是被手机或其它设备接管，不去抢 |
| 配对被拒 | PIN、403、470、auth 等 | 不重连，提示去“家庭”App 修改访问权限 |

### 自动重连

- 间隔依次为 2、3、5、10、20、30 秒，最多 6 次。
- 一次会话稳定运行超过 60 秒，重试计数清零。
- 重连前清空缓冲，避免播放断线前的旧声音。
- 状态显示“连接中断，N 秒后自动重连”，托盘图标变为警告图标。

## 被接管

另一台设备（手机、电脑）连接同一台 HomePod 时，HomePod 会正常关闭本程序的连接。本程序识别为“HomePod 主动结束”，停止并提示，不会抢回。
