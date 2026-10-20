# 最果てのイマ COMPLETE — Android 双屏原生移植

把 2015 年 Windows 版《最果てのイマ COMPLETE》（XUSE）的 x86 程序**静态重编译**成原生 ARM64 代码，在 Android 上直接运行：不需要 Windows 模拟器或转译层，启动不到 1 秒。项目以 **AYN Thor 双屏掌机**为主要目标，下屏是专门做的伴侣界面，也支持手柄操作和中文汉化补丁。

*A static recompilation of the Windows visual novel Saihate no Ima COMPLETE (2015) into native Android/ARM64 code, with a second-screen companion for dual-screen handhelds (AYN Thor), controller support and support for the Chinese fan translation. Bring your own copy of the game; no game files are included.*

| 上屏：游戏画面（汉化版） | 下屏：伴侣界面 |
|---|---|
| ![上屏](docs/images/top_screen.png) | ![下屏](docs/images/lower_screen.png) |

## 特点

- **原生代码，而非模拟**：用静态重编译工具 WinRecomp（上游 [WindowsRecompTool](https://github.com/Zippingrocks/WindowsRecompTool)，本仓库 `WinRecomp/` 目录含这次移植新增的运行时）把游戏 exe 的约 29 万条 x86 指令转成 C++，再用 Android NDK 编译。Win32、GDI、DirectDraw、DirectSound、DirectShow 这些系统接口都由运行时重新实现：画面用软件渲染，音频走 AAudio，OP/ED 动画用 MPEG-1 解码，x87 浮点由软件实现。
- **双屏伴侣**（Thor 等带第二块屏幕的设备）。下屏有三个页面：
  - **文本记录**：实时显示刚读过的对白，人名单独显示。
  - **快捷操作**：存档、读档、历史、自动、快进、隐藏文字、章节历史、自动存档、各项音量开关、回标题等。
  - **操作说明**：按键说明，也可以调文字大小。
- **手柄**：
  - A：确定或前进
  - B / Start：打开菜单
  - 摇杆或十字键：移动虚拟光标
  - X：隐藏文字
  - Y：历史
  - L1：自动
  - R1：按住快进
  - Select：切换下屏页面
  - 触屏可以直接点，双指为右键。
- **中文汉化补丁**：兼容「最果てのイマ COMPLETE 汉化版（Farthest2015_CHS.v1）」，正文、人名、汉化图片、中文字幕的 OP/ED 都能正常显示。补丁原本靠注入 DLL 生效，这里把它的行为改由运行时选项实现（见 [技术说明](docs/technical.md)）。
- 同一套代码也能编出 Windows 版（见下文）。

## 先读这里

- 本仓库**不包含**游戏程序、游戏数据、汉化补丁数据，也**不提供编好的 APK**：APK 里含从游戏 exe 转译出的代码，属于游戏的衍生物。请用自己的正版游戏，按下面步骤自行生成。
- 汉化内容版权归原汉化组，请从汉化组的发布渠道获取补丁。
- 本项目与 XUSE 及汉化组无关，仅供学习研究和已购买游戏的玩家自用。

## 需要准备

- 正版《最果てのイマ COMPLETE》（2015）安装目录：`Farthest2015.exe`、`HD/`、`CD/`、`res/`。`Farthest2015.exe` 的 SHA-256 必须是 `efb7ec8e00338376d37822880e7fb73ae86eca03895bf55a6b6826b1dda6a37f`。
- 中文版（可选）：汉化补丁 `Farthest2015_CHS.v1.exe`。
- 构建环境（在 Windows 的 Git Bash 下测试过）：
  - CMake ≥ 3.20、Ninja、支持 C++20 的 GCC（Windows 上用 WinLibs / MinGW-w64）、Node.js
  - Android SDK，其中需要：NDK 28.2.13676358、build-tools 36.0.0、platform android-36、cmake 3.22.1
  - JDK 17

## 构建 Android 版

```bash
git clone --recursive https://github.com/chankamman-dev/farthest2015-android.git
cd farthest2015-android

# 1. 从自己的游戏生成重编译工程（只写入 git 忽略的 WinRecomp/local/）。中文版加 --chs
tools/prepare.sh "D:/Games/Farthest2015" --chs

# 2. 编 APK（arm64-v8a）
export ANDROID_SDK_ROOT=/path/to/android-sdk JAVA_HOME=/path/to/jdk-17
android/build_apk.sh              # 日文版 → android/out/farthest.apk
CHS=1 android/build_apk.sh        # 中文版 → android/out/farthest-chs.apk
# ABI=x86_64 可编模拟器用的包
```

中文版要先把汉化补丁解包，得到 `chs/` 文件夹：

```bash
uvx evbunpack Farthest2015_CHS.v1.exe chs_unpacked   # 得到 chs_unpacked/chs/（cd、pics、mv000x.bin 等）
```

## 安装到设备

用 USB 连接设备并打开 USB 调试。中文版和日文版是同一个应用，安装其中一个会替换另一个。

```bash
export ADB=$ANDROID_SDK_ROOT/platform-tools/adb GAME="D:/Games/Farthest2015"
# 日文版：安装、推送游戏数据（约 1.4 GB，首次）和 MS Gothic 字体，然后启动
android/deploy.sh --data --font --run
# 中文版：再推汉化数据（约 750 MB）和黑体
APK=out/farthest-chs.apk CHS_DATA=/path/to/chs_unpacked/chs android/deploy.sh --data --font --chs --run
```

数据放在 `/sdcard/Android/data/com.winrecomp.farthest/files/`。存档在其中的 `WinRecompUser/`，日志是 `winrecomp.log`。

- 字体：`--font` 会推 Windows 自带的 MS Gothic 作为日文字体，`--chs` 会推黑体。不推的话分别改用系统里的 Noto Sans CJK 日文、简体字形。
- 运行参数：可以在 `files/args.txt` 里加额外参数，每行一个。
- 环境变量：可以在 `files/env.txt` 里设，每行一个 `KEY=VALUE`，排查问题时用。

## Windows 版（次要）

```bat
windows\play.bat "D:\Games\Farthest2015"
windows\play.bat "D:\Games\Farthest2015" chs "D:\path\to\chs_unpacked\chs"
```

第一次运行会自动编译。游戏目录本身不会被写入，存档放在 `WinRecomp\local\farthest\root*\WinRecompUser`。

## 已知问题

- 游戏内的「设置」对话框还没实现，暂时跳过；音量可以在下屏的快捷操作里调。
- 右键菜单仍是日文（原汉化补丁也没翻译菜单）；汉化补丁的鼠标提示框和调试窗口没有移植。
- 目前只在 AYN Thor 和 Android 14 模拟器上测试过。

## 原理与开发记录

见 [docs/technical.md](docs/technical.md)。重编译工具和运行时在 `WinRecomp/` 目录（MIT 许可，见其中的 LICENSE 和 NOTICE.md）；反汇编库 Zydis 是子模块，所以克隆时要加 `--recursive`。

## 许可

本仓库的代码使用 MIT 许可（见 [LICENSE](LICENSE)）；`WinRecomp/` 及其第三方库各自保留原有许可。游戏及其衍生代码、汉化补丁内容不在此许可范围内。
