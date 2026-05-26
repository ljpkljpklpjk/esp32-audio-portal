# ESP32 Audio Portal

基于 **ESP32-S3-Box** 的 WiFi 音频播放器。设备开机后创建一个 WiFi 热点（AP），用户连接后可打开浏览器访问网页端控制面板，浏览设备上的 WAV 音频文件并播放/停止。

## 功能特性

- 📡 **WiFi 热点 + 强制门户** — 设备作为 AP 运行，连接后自动弹出控制页面
- 🎵 **WAV 音频播放** — 通过 I2S 接口 + MAX98357A 功放播放 WAV 文件
- 🌐 **Web 控制面板** — 响应式网页，可列出文件、播放、停止
- 💾 **LittleFS 文件系统** — 音频文件存储在板载 Flash 中
- ⚡ **双核 RTOS 架构** — Core 0 处理网络请求，Core 1 处理音频流，隔离不卡顿
- 🔌 **8/16-bit PCM 支持** — 单声道/立体声 WAV 兼容

## 硬件要求

| 组件 | 说明 |
|------|------|
| 开发板 | ESP32-S3-Box（或其他 ESP32-S3 开发板） |
| 音频功放 | **MAX98357A** I2S 功放模块（也可用兼容 I2S 输出接口的有源音箱） |
| 接线 | BCLK → GPIO 15, LRC → GPIO 16, DOUT → GPIO 17 |
| 电源 | 5V USB 供电 |

### 接线图

```
MAX98357A          ESP32-S3
   BCLK     →      GPIO 15
   LRC      →      GPIO 16
   DIN      →      GPIO 17
   VIN      →      3.3V / 5V（视模块而定）
   GND      →      GND
```

> 如果使用 ESP32-S3-Box 自带音频硬件，请参考官方原理图调整引脚定义。

## 快速开始

### 环境准备

1. 安装 [PlatformIO](https://platformio.org/)（VS Code 扩展 或 CLI）
2. 克隆本项目

### 部署流程

```bash
# 1. 准备音频文件（16-bit / 8-bit PCM WAV，44.1kHz 左右）
# 将 .wav 文件放入 data/ 目录

# 2. 构建并上传固件
pio run --target upload

# 3. 上传 LittleFS 文件系统（音频文件）
pio run --target uploadfs

# 4. 打开串口监视器（可选）
pio device monitor --baud 115200
```

### 使用

1. 设备启动后，用手机/电脑搜索 WiFi
2. 连接到热点 **`ESP32-Audio-Portal`**，密码 `12345678`
3. 连接后自动弹出控制面板，或浏览器访问 `http://192.168.4.1`
4. 在下拉列表中选择要播放的 WAV 文件，点击 **Play** 播放，**Stop** 停止

## 项目结构

```
├── src/
│   └── main.cpp            # 主程序入口 —— 全部核心逻辑
├── data/
│   └── feiche.wav           # 示例音频文件（放入更多 .wav 文件）
├── include/                 # 头文件目录（本项目未使用自定义头文件）
├── lib/                     # 私有库目录（当前为空）
├── test/                    # 单元测试目录（当前为空）
├── partitions_16m_littlefs.csv  # 16MB Flash 分区表
├── platformio.ini           # PlatformIO 构建配置
└── .gitignore
```

## API 接口

| 端点 | 方法 | 说明 |
|------|------|------|
| `/` | GET | Web 控制面板 HTML |
| `/api/list` | GET | 返回 LittleFS 中 `.wav` 文件 JSON 列表 |
| `/api/play?file=xxx.wav` | GET | 播放指定文件 |
| `/api/stop` | GET | 停止当前播放 |
| `/api/debugfs` | GET | 调试 —— 列出文件系统的全部文件 |

## 技术架构

```
┌─────────────────────────────────────────┐
│              ESP32-S3                    │
│  ┌──────────────┐   ┌────────────────┐  │
│  │  Core 0       │   │  Core 1        │  │
│  │  networkTask  │   │  audioTask     │  │
│  │  ┌──────┐     │   │  ┌──────────┐  │  │
│  │  │Web   │ ←──┼───┼──┤ AudioCmd │  │  │
│  │  │Server│     │   │  │ Queue    │  │  │
│  │  └──────┘     │   │  └────┬─────┘  │  │
│  │  ┌──────┐     │   │       │        │  │
│  │  │DNS   │     │   │  ┌────▼─────┐  │  │
│  │  │Server│     │   │  │ WAV Parser│  │  │
│  │  └──────┘     │   │  └────┬─────┘  │  │
│  └──────────────┘   │       │        │  │
│                     │  ┌────▼─────┐  │  │
│                     │  │ I2S Write│  │  │
│                     │  └────┬─────┘  │  │
│                     └───────┼────────┘  │
│                             │           │
│                     ┌───────▼────────┐  │
│                     │  MAX98357A     │  │
│                     │  (I2S Amp)     │  │
│                     └───────┬────────┘  │
│                             │           │
│                            Speakers     │
└─────────────────────────────────────────┘
```

## 分区说明

16MB Flash 分区布局（`partitions_16m_littlefs.csv`）：

| 分区 | 类型 | 偏移 | 大小 | 用途 |
|------|------|------|------|------|
| nvs | data | 0x9000 | 20KB | NVS 参数存储 |
| otadata | data | 0xE000 | 8KB | OTA 标志 |
| app0 | app | 0x10000 | 4MB | 固件 A |
| app1 | app | 0x410000 | 4MB | 固件 B (OTA) |
| spiffs (LittleFS) | data | 0x810000 | ~7.875MB | 音频文件存储 |
| coredump | data | 0xFF0000 | 64KB | 崩溃转储 |

## 构建配置 (`platformio.ini`)

- **Board**: `esp32s3box`
- **Platform**: `espressif32` (ESP32 Arduino)
- **Framework**: `arduino`
- **Filesystem**: LittleFS
- **串口波特率**: 115200

## 许可证

本项目采用 MIT 许可证。详见 [LICENSE](LICENSE) 文件。
