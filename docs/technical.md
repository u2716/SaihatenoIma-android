# 技术说明

## 整体结构

```
Farthest2015.exe ──WinRecomp project──▶ C++（code_page_*.cpp，约 29 万条指令）
                                          │
        WinRecomp 运行时（Win32/GDI/DirectDraw/DirectSound/DirectShow 的重新实现）
                                          │
             Android 宿主（android/src）：NativeActivity + AAudio + 输入 + 第二屏 JNI
```

- **静态重编译**：`tools/prepare.sh` 用 `game/pruned_seeds.txt` 里的函数入口地址做种子，让 WinRecomp 把整个游戏转成 C++。地址表来自对游戏的静态分析，以及运行时记录下来的间接跳转目标。客户机的寄存器、标志位和 32 位地址空间都保持原样，内存则由运行时管理的稀疏地址空间提供。
- **可移植 GUI**：窗口、消息队列、计时器、DC 和字体都在运行时里模拟。文字用 stb_truetype 渲染，并实现了 `GetGlyphOutlineA` 的 MAT2 缩放（游戏靠它做 2 倍超采样）。右键菜单是运行时自己画的覆盖层。
- **画面**：DirectDraw 用软件实现，主表面和视频帧合成后交给 `PlatformHost`。Android 上直接写 ANativeWindow，并按比例加黑边。
- **声音**：DirectSound 缓冲区由运行时混音。Android 端用 AAudio 回调模式：回调从队列取数据，不够时补静音。有些设备的流要等缓冲区写满才开始播放，如果用写入模式，混音器和系统会互相等待，结果完全没声音。
- **动画**：DirectShow 只实现到游戏用到的接口，配合 MPEG-1 视频（pl_mpeg）和 MP2 音频。
- **浮点**：ARM64 上没有 x87，`WR_SOFT_FP` 在 FXSAVE 镜像上用软件执行 x87 和常用 SSE 指令。游戏实际只用到 87 种 x87 指令和 2 种 SSE 指令。
- **文字编码**：Shift-JIS 路径会转成 UTF-8，并在文件不存在时按不区分大小写的方式匹配（游戏代码里写的是 `K%04d.bin`，磁盘上是 `k0000.bin`）。

## 下屏伴侣

- `game/hooks.txt` 中的 `0x420f10` 是游戏把一页文字写进历史记录的函数。WinRecomp 在这条指令前生成 `wr::guest_hook` 调用；运行时选项 `--text-hook 0x420f10:0x51dd48` 从 `0x51dd48` 读取 `[u32 长度][文本]` 记录，送到下屏。
- 下屏按钮通过动作队列交给游戏线程处理：
  - 菜单命令：先合成一次右键，打开游戏自己的弹出菜单，再让 `TrackPopupMenu` 直接返回目标命令 id（游戏用的是 `TPM_RETURNCMD`）。
  - 快进：模拟按住 Ctrl。
  - 合成的点击会按住 80 ms 再松开，因为游戏是轮询按键状态的。
- Java 部分（`android/java`）：
  - `MainActivity` 继承 NativeActivity，查找第二块显示器（`DISPLAY_CATEGORY_PRESENTATION`），在上面显示 `CompanionPresentation`。
  - 下屏窗口设为不可获得焦点，避免抢走游戏的输入。

## 汉化补丁的复刻

汉化补丁 `Farthest2015_CHS.v1.exe` 是一个 Enigma Virtual Box 壳，里面装着原版 exe、`DllProc.dll` 和 `chs/` 数据。DllProc 用 inline hook 修改游戏行为，这里把其中影响正文的部分改为运行时选项（Android 中文版会自动加上，Windows 的 `play.bat chs` 也会传）：

| 补丁行为 | 运行时选项 |
|---|---|
| IsDBCSLeadByte、CharNextA 改用 936；GetGlyphOutlineA 把 GBK 转成 Unicode；CreateFontA 改用 SimHei / GB2312 | `--text-cp 936` |
| CreateFile 优先读取 `.\chs\` 和 `.\chs\cd\` 下的同名文件 | `--file-overlay chs --file-overlay chs/cd` |
| 0x4A7BE0 的 CRC16 校验恒返回 0，让修改过的剧本通过检查 | `--crc-bypass 0x4a7be0` |
| 0x4AFAC0 读 PNG 时按整张图的 djb2 哈希，换成 `chs/pics/名字_<hash>.png` | `--png-overlay 0x4afac0:chs/pics` |
| exe 的 4 处字节补丁 | `tools/prepare.sh --chs` 生成 `Farthest2015_chs.exe` |

PNG 替换说明：游戏资源包里每个条目都按条目内偏移循环异或加密（密钥在读取流结构的 `+0x7c` 和 `+0x80`）。钩子在游戏请求读取 PNG 签名时预读并解密整张图，算出哈希；如果命中替换图，接下来对这个文件句柄的读取都改由替换数据提供。

## 调试

- 环境变量（Android 上写在 `files/env.txt`）：
  - `WINRECOMP_TRACE_TEXT`：伴侣抓到的文字
  - `WINRECOMP_TRACE_AUDIO`：DirectSound 调用
  - `WINRECOMP_AUDIO_DUMP=<文件>`：导出混音结果（44.1 kHz 立体声 s16le）
  - `WINRECOMP_TRACE_PNG`：图片哈希
  - `WINRECOMP_TRACE_MOVIE`：DirectShow 调用
  - `WINRECOMP_TRACE_GDI`：字体创建
  - `WINRECOMP_TRACE_INPUT`：输入事件
- 运行参数：`--trace-api-filter File,Read` 等，写在 `files/args.txt`。
