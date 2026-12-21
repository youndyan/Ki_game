# ki_game — T5AI-Core 游戏机固件 / Game Console Firmware

[中文](#中文) · [English](#english)

一个跑在 **Tuya T5AI-Core（BK7258）+ v0.3 扩展板**上的游戏机固件：6 个按键 + EC11 旋钮 + 320×240 ST7789 LCD + 7 颗 WS2812 RGB 灯，内置 9 个应用，支持本地游戏、局域网双人联机、涂鸦云语音对话，以及把识别文字无线桥接到电脑输入。

A game-console firmware for **Tuya T5AI-Core (BK7258) + v0.3 expansion board**: 6 buttons + EC11 rotary knob + 320×240 ST7789 LCD + 7 WS2812 RGB LEDs. It ships 9 apps covering local games, LAN two-player matches, Tuya cloud voice chat, and a wireless bridge that injects recognized speech into your PC.

> 本项目不包含 TuyaOpenSDK 与 BK7258 平台 SDK —— 需在本地准备官方 SDK 后构建。应用源码本身可独立阅读与移植。
> This repo does **not** bundle TuyaOpenSDK or the BK7258 platform SDK — you must prepare them locally to build. The application source can be read and ported independently.

---

<a name="中文"></a>
## 中文

### 功能一览

**主菜单（图标轮播）共 9 个应用：**

| # | 应用 | 说明 |
|---|------|------|
| 1 | 俄罗斯方块 | 标准下落方块，消行计分，软降/硬降，旋转；消行音效 |
| 2 | 贪吃蛇 | 经典贪吃蛇，方向键/旋钮控制，得分与死亡判定 |
| 3 | 打砖块 | 旋钮/左右键控制挡板接球，砖块清空进下一关，8 帧灰阶拖尾，局部刷新优化 |
| 4 | 2048 | 旋钮左右移动合并数字，得分统计、结束判定 |
| 5 | 台球 | 斯诺克（22 球）+ 中式八球；单人 / 局域网双人；射线瞄准、长按蓄力、物理碰撞与落袋 |
| 6 | 语音桥接 | 把板子识别的语音文字通过串口或 BLE 发到 PC，注入当前输入框；面板按键可当键盘遥控 |
| 7 | 设置 | 音量、灯光电源/亮度、屏幕亮度、字号(12/16px)、语音模式(对话/仅识别)、中英文语言、游戏音效开关 |
| 8 | 五子棋 | 15×15 棋盘；单人 AI（连五/活四/冲四/活三攻防评分）；局域网双人；增量走子同步 |
| 9 | 中国象棋 | 9×10 棋盘、32 子；单人 AI（1.5 层搜索）；局域网双人；完整规则（九宫、蹩马腿、塞象眼、炮隔子、飞将、将死/困毙） |

**全局能力：**
- **云语音对话**：任意界面长按旋钮说话 → 松开 → 云端 ASR → LLM → 喇叭 TTS 播报，屏幕同步显示对话气泡
- **中英文 UI**：设置页一键切换，所有页面文字即时更新
- **BLE + USB 双通道上行**：PC 桥接工具支持串口或 BLE，拔线自动切 BLE、插线自动切回
- **本地游戏音效**：落子/吃子/将军/胜负/得分/击球等，设置页可开关，播放时自动避让 TTS 对话
- **局域网联机**：UDP 广播发现房间，无需服务器；台球/五子棋/象棋均支持，房间按游戏类型隔离
- **返回确认弹窗**：游戏中按返回键弹出提示并暂停游戏，返回键取消继续、旋钮确认退出
- **KV 持久化**：音量/亮度/字号/语言/音效开关等设置掉电保存

**操作（通用）：** 旋钮短按 = 确认/下棋；旋钮旋转 = 移动光标（棋类对局中禁用）；K5/返回键 = 返回（游戏中需二次确认）；长按旋钮 = 语音对话（台球页为蓄力）。

### 目录结构

```
ki_game/
├── src/                    应用源码（游戏逻辑、渲染、网络、语音、音效）
├── include/                头文件 + 中文字体点阵数据
├── config/                 板级 Kconfig 配置
├── third_party/fonts/      字体许可与来源说明
├── tools/
│   ├── bridge/             PC 端桥接工具（Node.js + Python BLE）
│   ├── gen_cn_font.py      中文字体点阵生成脚本
│   ├── import_ref_font.py  字体导入脚本
│   └── patches/            SDK 补丁备份（供参考）
├── CMakeLists.txt
├── Kconfig
├── app_default.config
├── agent_license.h.example 云凭证模板
├── NOTICE                  第三方组件许可
└── LICENSE                 MIT
```

### 快速开始

1. 准备 TuyaOpenSDK（含 T5AI/BK7258 平台），把本目录放到 `apps/ki_game`。
2. 复制凭证模板并填入你自己的涂鸦云凭证：
   ```bash
   cp include/agent_license.h.example include/agent_license.h
   # 编辑 agent_license.h，填入 PID / UUID / AUTHKEY
   ```
   `agent_license.h` 已被 `.gitignore` 排除，绝不会误提交。没有凭证也能编译，离线游戏功能正常，仅云配网/语音不可用。
3. 构建与烧录：
   ```bash
   source /path/to/TuyaOpenSDK/export.sh
   cd apps/ki_game
   tos.py config choice -c TUYA_T5AI_CORE.config
   tos.py build
   tos.py flash
   ```
   产物为 `dist/ki_game_0.2.0/ki_game_QIO_0.2.0.bin`。
4. PC 桥接工具（可选）：`cd tools/bridge && yarn install && yarn start`。

### 隐私与许可

- 仓库不含任何真实涂鸦云凭证、设备蓝牙地址或固件产物；`agent_license.h` 只提供空白模板。
- 中文字体来自 GNU Unifont / Fusion Pixel 等开源字体，许可见 `third_party/fonts/` 与 `NOTICE`。
- 音效样本改编自 TuyaOpenSDK 示例资源，商业分发前请替换为自有素材或确认上游许可。
- 应用代码使用 MIT 许可；SDK/平台库不包含在本仓库，遵循各自许可。

---

<a name="english"></a>
## English

### Features

**Main menu (icon carousel) — 9 apps:**

| # | App | Description |
|---|-----|-------------|
| 1 | Tetris | Falling blocks, line clears, soft/hard drop, rotation, score sound |
| 2 | Snake | Classic snake, knob/arrow control, scoring and game-over |
| 3 | Breakout | Paddle control via knob / left-right keys, multi-level, 8-frame grayscale trail, partial-refresh optimized |
| 4 | 2048 | Knob-left/right to merge tiles, score tracking, end detection |
| 5 | Billiards | Snooker (22 balls) + Chinese 8-ball; single player / LAN two-player; ray aiming, hold-to-charge, physics and pocketing |
| 6 | Voice Bridge | Forward ASR text from the board to PC over USB serial or BLE and inject into the focused input; panel buttons act as keyboard remote |
| 7 | Settings | Volume, LED power/brightness, screen brightness, font size (12/16px), voice mode (chat/ASR-only), CN/EN language, game SFX toggle |
| 8 | Gomoku | 15×15 board; single-player AI (open-four/three attack & defense scoring); LAN two-player; incremental move sync |
| 9 | Xiangqi | 9×10 board, 32 pieces; single-player AI (1.5-ply search); LAN two-player; full rules (palace, horse leg, elephant eye, cannon screen, flying general, checkmate/stalemate) |

**Global capabilities:**
- **Cloud voice chat**: hold the knob on any screen to speak → release → cloud ASR → LLM → TTS played on the speaker, with an on-screen conversation bubble
- **CN/EN UI**: one toggle in Settings updates every screen instantly
- **BLE + USB uplink**: PC bridge switches automatically between serial and BLE as the cable is plugged/unplugged
- **Local game SFX**: move/capture/check/result/score/shot sounds, toggleable in Settings, automatically ducked during TTS
- **LAN multiplayer**: UDP broadcast room discovery, no server; billiards / gomoku / xiangqi, rooms isolated by game type
- **Back-confirm popup**: pressing Back in a game pauses it and shows a prompt; Back resumes, knob click exits
- **KV persistence**: volume, brightness, font, language, SFX switch survive reboot

**Controls (general):** knob short-press = confirm / move; knob rotate = move cursor (disabled during board games); K5/Back = go back (confirmation required in games); long-press knob = voice chat (shot charging on the billiards table).

### Layout

```
ki_game/
├── src/                    application source (games, rendering, network, voice, SFX)
├── include/                headers + Chinese font bitmap data
├── config/                 board Kconfig
├── third_party/fonts/      font licenses and attribution
├── tools/
│   ├── bridge/             PC bridge tool (Node.js + Python BLE)
│   ├── gen_cn_font.py      Chinese font bitmap generator
│   ├── import_ref_font.py  font import helper
│   └── patches/            SDK patch backups (reference)
├── CMakeLists.txt
├── Kconfig
├── app_default.config
├── agent_license.h.example credential template
├── NOTICE                  third-party licenses
└── LICENSE                 MIT
```

### Quick start

1. Prepare TuyaOpenSDK with the T5AI/BK7258 platform and place this folder at `apps/ki_game`.
2. Copy the credential template and fill in your own Tuya cloud credentials:
   ```bash
   cp include/agent_license.h.example include/agent_license.h
   # edit agent_license.h: PID / UUID / AUTHKEY
   ```
   `agent_license.h` is gitignored and will never be committed. Without credentials the firmware still builds and all offline games work; only cloud provisioning / voice chat fail.
3. Build and flash:
   ```bash
   source /path/to/TuyaOpenSDK/export.sh
   cd apps/ki_game
   tos.py config choice -c TUYA_T5AI_CORE.config
   tos.py build
   tos.py flash
   ```
   Output: `dist/ki_game_0.2.0/ki_game_QIO_0.2.0.bin`.
4. PC bridge (optional): `cd tools/bridge && yarn install && yarn start`.

### Privacy & licensing

- No real Tuya credentials, device Bluetooth addresses, or firmware binaries are included; `agent_license.h` is a blank template only.
- Chinese fonts come from GNU Unifont / Fusion Pixel and other open fonts; see `third_party/fonts/` and `NOTICE`.
- Sound samples were adapted from TuyaOpenSDK example assets — replace with your own or confirm the upstream license before commercial redistribution.
- Application code is MIT-licensed; the SDK/platform libraries are not included and follow their own licenses.
