# Komari 探针副屏（LILYGO T-Display-S3）

照 NodeSeek 帖子 post-798692 的 Sparkline TUI 布局做的 Komari 探针固件。

| Komari 面板 | 屏幕配网 |
|---|---|
| ![Komari 面板](docs/images/dashboard.jpg) | ![屏幕配网](docs/images/wifi-setup.jpg) |

```
┌──────────────────────────────────────────────┐
│ DMIT                           1/3  14:30:05 │
│ AMD EPYC 9654    ● online 25d   expire 130d  │
├──────────────┬──────────────┬────────────────┤
│ CPU ▮░░░ 1.3%│ RAM ▮▮░ 9.3% │ DISK ▮░░ 13.7% │
│ 0.21 0.09 0.03│ 380M / 4.1G │ 8.7G / 63.3G   │
├──────────────┴──────────────┴──┬─────────────┤
│ NET  ↓ 7.7K   ↑ 0.4K           │ PING  199ms │
│ ▁▂▁▃▅▂▁▁▂▆▃▂▁▁▂▃▂▁▁▂▃▅▂▁▂▁▃    │─────────────│
│ ↓ 16.8G  ↑ 8.8G                │ LOSS    71% │
└────────────────────────────────┴─────────────┘
```

## 下载固件

不想自己编译的话，直接到 [Releases](https://github.com/Dowsion-dev/komari-tdisplay/releases) 下载。每个版本有两个固件文件：

| 文件 | 包含内容 | 烧写地址 | 已保存的配置 | 什么时候用 |
|---|---|---|---|---|
| `komari-tdisplay-s3-<版本>-full.bin` | 启动程序 + 分区表 + OTA 引导数据 + 应用 | `0x0` | **会被清空** | 第一次烧录；之前刷过别的固件；设备启动异常需要完整重刷；想恢复出厂 |
| `komari-tdisplay-s3-<版本>-app.bin` | 只有应用 | `0x10000` | 保留 | 已经在用本固件，只想升级到新版本 |

> ⚠️ 两个文件的烧写地址不同，不要弄混：`full.bin` 烧到 `0x10000` 或 `app.bin` 烧到 `0x0`，设备都无法启动。重新按正确地址烧一次 `full.bin` 就能恢复。

**full.bin 为什么会清空配置**：`full.bin` 是把几个分区合并成的一个连续文件，从 `0x0` 一直覆盖到应用结尾。中间 `0x9000–0xDFFF` 是 NVS 存储区，合并时被填成了空白，所以烧写后，配网保存的 WiFi 和 Komari 设置、亮度、上次查看的机器都会被抹掉，开机重新进入配网。`app.bin` 只写应用分区，NVS 不受影响，升级后直接用原来的设置联网。

**其他文件**：`SHA256SUMS.txt` 是校验值，下载后可以运行 `shasum -a 256 -c SHA256SUMS.txt`（Linux 用 `sha256sum -c SHA256SUMS.txt`）确认文件完整。

Release 里的是通用固件，不含任何个人配置，开机后用[屏幕配网](#配网)设置 WiFi 和 Komari 面板。烧录方法见[烧录](#5-烧录)和[导出单文件固件](#7-导出单文件固件可选)两节。

## 功能

- 每秒拉一次 Komari 数据，时钟实时走；机器名和 CPU 型号放不下时自动横向滚动
- 文字使用抗锯齿圆体 Nunito（SIL OFL 开源授权），数字等宽不跳动；改字体或字号：编辑 `tools/make_vlw.py` 后运行 `python3 tools/make_vlw.py`（需要 Pillow）
- 在线状态用实心方块表示：绿色在线，红色离线
- 柱状图是最近约 65 秒的网速（亮色为下行，暗色为上行），所有机器都在后台记录，切换后马上有图
- **KEY 键（GPIO14）**：上一台；**BOOT 键（GPIO0）**：下一台；**按住 KEY 约 1 秒再松开**：切换 4 档亮度；**同时按两个键**：息屏；**长按 KEY 3 秒**：关机；**长按 BOOT 3 秒**：进入配网（默认充电口在右侧摆放）
- **双网络配网**：保存优先 WiFi（家庭网络）和热点（可留空），支持刷新扫描列表、手动输入网络名称和修改 Komari 地址 / API Key
- **自动切回家庭网络**：优先网络不可用时连接热点；亮屏时每 5 分钟后台检查，发现家庭网络后自动切回
- **当前网络图标**：顶部服务器序号旁用 WiFi / 双环热点图标区分实际连接的网络
- 记住上次看的机器和亮度，重启后恢复
- 节点按 Komari 后台的权重排序，显示的机器和主页一致：后台设为「隐藏」的机器、主题设置里隐藏的机器（如 horizon 主题的 `hiddenNodes`）都不显示
- CPU/RAM/DISK ≥75% 显示橙色，≥90% 显示红色；快到期（≤7 天）、丢包高时也会变色
- 连不上面板时屏幕底部会显示红条，写明原因（HTTP 401、WiFi 断开等）

## 当前网络图标

顶部服务器序号左侧显示当前连接的网络，图标无边框、无数字，颜色与底部累计流量一致：

- 三道圆弧与圆点：正在使用优先 WiFi（家庭网络）。
- 横向错位的双环：正在使用热点（第二组已保存网络）。
- 短横线：当前未连接，或连接的网络不匹配已保存的两组配置。

![家庭 WiFi 与热点图标对照预览](docs/images/wifi-hotspot-icons-preview.png)

上图是放大的布局示意，数据为示例，并非设备实拍；两种图标在固件中均为 10×8 像素。图标按实际连接的 SSID 显示，不代表正在尝试连接的目标。

图标和最新扫描修复目前位于 `main` 分支；v1.2.1 及更早的 Release 不包含这些最新修改，下载时请核对版本说明。

## 网络连接与自动切回

| 场景 | 设备行为 |
|---|---|
| 开机或当前网络断开 | 先尝试优先 WiFi，再尝试热点，每组约 20 秒 |
| 已连接优先 WiFi | 保持连接，不做定时扫描 |
| 已连接热点且屏幕亮着 | 每 5 分钟异步扫描家庭 WiFi；扫描过程中不主动断开热点 |
| 没发现家庭 WiFi，或扫描失败 | 继续使用热点，等待下一次检查 |
| 扫描发现家庭 WiFi | 尝试切回；20 秒内未连上则恢复热点，连接成功后重新计时 |
| 屏幕熄灭 | 暂停检查；唤醒后继续 |
| 两组网络均连接失败 | 进入配网模式 |
| 仅 Komari 面板请求失败 | 显示错误，不因此切换网络 |

扫描完成需要额外几秒，因此回家后可等待约 5 分钟并额外留出十几秒。真正从热点切换到家庭 WiFi 时需要重新关联网络，数据请求可能短暂停顿；定时检查本身不会为了试连而断开热点。

**实机验证**：2026-11-28，使用 LILYGO T-Display-S3 与 iPhone 热点，已验证离开家庭网络后连接热点、回到家庭网络范围后亮屏等待约 5 分钟自动切回。测试者通过顶部图标确认连接状态。此结果针对本次测试环境，不表示已覆盖所有路由器与安全模式。

## 配网

以下情况设备会进入配网模式：

- 第一次开机，还没有配置 WiFi
- 按顺序尝试所有已保存的 WiFi 后仍未连接成功（每个网络约 20 秒）
- 运行中**长按 BOOT 键 3 秒**，或开机连接 WiFi 时长按 BOOT 键 3 秒

配网步骤：

1. 屏幕左边会显示一个二维码，用手机相机扫码，连上设备热点 `Komari-Setup-XXXX`（开放热点，没有密码）。也可以在手机 WiFi 设置里手动连
2. 连上后手机一般会自动弹出配网页面；没弹出的话，用浏览器打开 `http://192.168.4.1`
3. 选择优先 WiFi（家庭网络）并输入密码，再选择「热点（可留空）」并输入密码。不需要第二组网络时选择「不使用热点」。隐藏网络或暂未开启的热点选「其他网络（手动输入）」。
4. 需要的话，展开「Komari 面板设置」修改面板地址和 API Key
5. 点「保存并重启」，设备会先尝试优先 WiFi，失败后再尝试热点

补充说明：

- 已保存的 WiFi 密码留空会沿用原密码，交换两组网络顺序也能保留密码；需要清除某个网络的密码时勾选该网络的「开放网络」。API Key 留空表示不修改
- 从旧版用 app.bin 升级后，原有 WiFi 自动作为优先网络保留，长按 BOOT 3 秒进入配网即可添加手机热点
- 配网页面只返回网络名称和是否保存过密码，不返回已保存的 WiFi 密码
- 配网页面保存的设置优先于 `config.h`，所以 `config.h` 里的 WiFi 和 Komari 配置可以留空，同一个固件可以给不同的人用
- 配网模式下按 **KEY** 键会退出配网，重新连接已保存的 WiFi；5 分钟没有手机连上热点，也会自动重启重试，防止路由器临时断电后一直卡在配网
- 只支持 2.4GHz WiFi

## 息屏与关机

| | 怎么进入 | 怎么恢复 | 恢复速度 | 省了什么 |
|---|---|---|---|---|
| **息屏** | 同时按 KEY 和 BOOT | 按任意键 | 立刻亮屏 | 关背光、屏幕睡眠、暂停拉取数据、CPU 降到 80MHz、WiFi 进入省电模式 |
| **关机** | 长按 KEY 3 秒，看到 `Power off` 后松手 | 按住 KEY 约 1 秒 | 重新启动并连接 WiFi | 切断屏幕供电，关闭 WiFi，芯片进入深度睡眠 |

- 息屏后 30 分钟没有操作会自动关机，可以用 `config.h` 里的 `SCREEN_OFF_POWER_DOWN_MIN` 修改，`0` 表示不自动关机
- 这块板子没有硬件电源开关，「关机」其实是深度睡眠，电池仍有很小的消耗；长期不用请拔掉电池
- 开机要按住 KEY 约 1 秒，短按会继续睡眠，防止放在包里被误触
- 关机时 USB 串口会消失，无法烧录。先按住 KEY 开机，或者手动进入下载模式再烧录
- 息屏期间不记录网速，柱状图会缺少这段时间的数据

## 数据来源

固件只调用 Komari 的 JSON-RPC 接口 `POST /api/rpc2`：

| 方法 | 用途 | 频率 |
|---|---|---|
| `common:getNodes` | 名称、CPU 型号、系统、到期时间、权重 | 5 分钟 |
| `common:getNodesLatestStatus` | CPU、负载、内存、硬盘、网速、流量、在线时长、延迟和丢包 | 每秒 |

延迟和丢包取自 Komari 的「延迟检测」任务（最近 1 小时统计）。没配任务，或者 Komari 版本较旧时，这两项显示 `--`。

## 编译与烧录

### 1. 准备

- **硬件**：LILYGO T-Display-S3（ESP32-S3R8，16MB Flash，8MB PSRAM），一根能传数据的 USB-C 线（有些线只能充电）
- **驱动**：ESP32-S3 用芯片自带的 USB，macOS、Linux、Windows 10/11 都不用另装驱动
- **网络**：开发板只能连 **2.4GHz** WiFi

### 2. 安装 PlatformIO

任选一种：

| 方式 | 命令 / 操作 |
|---|---|
| macOS（Homebrew） | `brew install platformio` |
| macOS / Linux / Windows（Python 3） | `pip3 install -U platformio`（macOS 自带的是 `pip3`，没有 `pip`） |
| 图形界面 | 安装 [VS Code](https://code.visualstudio.com/)，在扩展里搜索安装 **PlatformIO IDE** |

装好后运行 `pio --version` 能看到版本号就行。第一次编译时，PlatformIO 会自动下载 ESP32 工具链和依赖库（TFT_eSPI、ArduinoJson），下载与解压会占用存储；本次 macOS 工具链、框架及 Python 环境实测约 2.4 GB。

### 3. 获取代码并填写配置

```bash
git clone https://github.com/Dowsion-dev/komari-tdisplay.git
cd komari-tdisplay
cp include/config.example.h include/config.h
```

编辑 `include/config.h`：

| 配置项 | 说明 |
|---|---|
| `WIFI_SSID` / `WIFI_PASSWORD` | 优先 WiFi 名称和密码。可以留空，开机后用屏幕配网设置 |
| `WIFI_SSID_2` / `WIFI_PASSWORD_2` | 热点名称和密码（第二组网络），可以留空 |
| `KOMARI_URL` | Komari 面板地址，例如 `https://status.example.com`，结尾不要带 `/`。也可以在配网页面里填 |
| `KOMARI_API_KEY` | 在 Komari 后台设置里生成。公开站点可以留空；开了私有站点或想显示隐藏节点时必须填 |
| `PING_TASK_NAME` | 留空则显示每台机器的第一个延迟检测任务，也可以填任务名固定显示某一个 |
| `TIMEZONE` | POSIX 时区，中国大陆填 `CST-8` |
| `SCREEN_ROTATION` | `1` = 充电口在右，`3` = 充电口在左 |

`config.h` 已在 `.gitignore` 里，不会被提交。

### 4. 编译

```bash
pio run
```

最后看到 `[SUCCESS]` 就是编译成功。产物在 `.pio/build/tdisplay-s3/` 里。

### 5. 烧录

用 USB-C 连接开发板，然后运行：

```bash
pio run -t upload
```

PlatformIO 会自动找到串口。如果插着多个设备，可以手动指定端口：

```bash
pio run -t upload --upload-port /dev/cu.usbmodem21101
```

端口名可以用 `pio device list` 查看：macOS 上类似 `/dev/cu.usbmodemXXXX`，Linux 上类似 `/dev/ttyACM0`，Windows 上类似 `COM5`。

**找不到端口或烧录失败时**，手动进入下载模式：按住 **BOOT** 键，按一下 **RST** 键，松开 BOOT，再重新运行上面的烧录命令。烧完后按一下 RST 重启。

### 6. 查看运行日志

```bash
pio device monitor
```

按 `Ctrl+C` 退出。正常情况下屏幕会依次显示 WiFi 连接、Komari 加载，然后进入面板。

### 7. 导出单文件固件（可选）

想把固件发给别人，或者用网页工具烧录时，可以把启动程序、分区表和固件合成一个 bin，从地址 `0x0` 烧写：

```bash
pio run
mkdir -p release
pio pkg exec -p tool-esptoolpy -- esptool.py --chip esp32s3 merge_bin \
  -o release/komari-tdisplay-s3.bin \
  --flash_mode keep --flash_freq keep --flash_size keep \
  0x0 .pio/build/tdisplay-s3/bootloader.bin \
  0x8000 .pio/build/tdisplay-s3/partitions.bin \
  0xe000 ~/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin \
  0x10000 .pio/build/tdisplay-s3/firmware.bin
```

> ⚠️ 合并后的 bin 包含你在 `config.h` 里填的 WiFi 密码和 API Key，不要公开分享。`release/` 已在 `.gitignore` 里。想做一个能公开分享的通用固件，把 `config.h` 里的 WiFi、Komari 地址和 API Key 都留空再编译，拿到固件的人用屏幕配网填写自己的设置。

烧写这个 bin 有三种方式：

- **命令行**：
  ```bash
  pio pkg exec -p tool-esptoolpy -- esptool.py --chip esp32s3 write_flash 0x0 release/komari-tdisplay-s3.bin
  ```
- **网页**：用 Chrome 或 Edge 打开 [ESP Tool](https://espressif.github.io/esptool-js/)，点 Connect 选择开发板，地址填 `0x0`，选择 bin 文件后点 Program
- **Windows**：乐鑫的 Flash Download Tool，芯片选 ESP32-S3，地址填 `0x0`

### 8. 发布新版本（维护者）

仓库里的 GitHub Actions（`.github/workflows/build.yml`）会自动编译：

- 推送到 `main`（改了源码或配置）和提交 PR 时，只编译并上传产物，可以在 Actions 运行详情的 Artifacts 里下载
- 推送 `v` 开头的标签时，编译后自动创建 Release，附带 `-full.bin`、`-app.bin` 和 `SHA256SUMS.txt`

```bash
git tag v1.0.0
git push origin v1.0.0
```

CI 编译时用的是 `config.example.h`，所以发布出去的固件不会包含你本地 `config.h` 里的任何配置。

CI 在编译前运行 WiFi 状态机测试，覆盖连接顺序、五分钟计时、后台扫描参数、扫描超过旧版 2.4 秒时限、扫描失败 / 超时恢复、切回失败后恢复热点、息屏取消扫描和计时器溢出。开发时可在有 Python 3 和 g++ 的环境运行：

```bash
python3 tests/test_wifi_reconnect.py
```

这些模拟测试不能代替真实无线环境测试。

### 9. 修改字体（可选）

字库由 `tools/make_vlw.py` 从 `tools/fonts/` 里的 TTF 生成。改字号或字重时，编辑脚本开头的 `FONTS` 列表，然后运行：

```bash
pip3 install pillow
python3 tools/make_vlw.py
```

再重新编译烧录即可。

## 常见问题

- **画面上下颠倒**：把 `config.h` 里的 `SCREEN_ROTATION` 在 1 和 3 之间切换（1 = 充电口在右，3 = 充电口在左）
- **底部红条显示 `RPC ...` 或 `HTTP 401/403`**：面板开了私有站点，需要填 `KOMARI_API_KEY`
- **只能连 2.4GHz WiFi**：ESP32-S3 不支持 5GHz
- **一直停在 WiFi 连接界面**：检查 WiFi 名称和密码，确认是 2.4GHz 网络
- **烧录报 `Failed to connect`**：换一根能传数据的线，或者按上面的方法手动进入下载模式
- **HTTPS 证书**：固件不校验证书（`setInsecure`），只读监控数据，一般够用
