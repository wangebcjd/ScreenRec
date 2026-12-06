# 轻量录屏 · ScreenRec

一个 1 MB 出头的单文件 Windows 录屏工具：录屏幕 + 麦克风 + 系统正在播放的声音，输出**一个** MP4。
不依赖 ffmpeg、不装运行库，双击即用。
![ScreenRec 界面](docs/ui.png)


亮点是**断电安全**：录到一半蓝屏、死机、强杀进程，已经写入的部分照样能播，最多丢最后 1 秒。

## 功能

- 屏幕录制（GDI，可选鼠标指针、可选全部显示器）
- 声音：系统输出（WASAPI Loopback）+ 麦克风（默认录音设备），自动重采样到 48 kHz 立体声
- 音轨可**录制中实时开关**：系统声音 / 麦克风 / 鼠标指针点点就生效，关闭时写等长静音，音画不错位
- 五种封装格式，和直播软件的选项对齐：

  | 格式 | 断电/中断后 | 说明 |
  |---|---|---|
  | mp4（分片） | ✅ 可播，最多丢最后 1 秒 | 默认，自写 fMP4，每秒落盘并自带索引 |
  | mkv | ✅ 可播 | 结构本身抗断电 |
  | mp4 | ⚠️ 可能整段打不开 | 索引在停止时统一写入 |
  | mov | ⚠️ 同上 | |
  | flv | ⚠️ 同上 | |

- 帧率 10/15/20/25/30，画质 流畅/标准/高清（码率随分辨率和帧率自动计算，1.2–25 Mbps）
- 快捷键 F6–F12 可换，默认 F9
- 设置自动保存到 `%APPDATA%\ScreenRec\settings.ini`
- 停止录制不卡界面：收尾在后台线程完成，按钮显示"正在保存…"

## 断电安全是怎么做的

容器完全自写（`src/fmp4.h`），Media Foundation 只负责 H.264 / AAC 编码。

- 录第一帧时就写好 `ftyp + moov`（索引前置），文件立刻可被识别
- 之后**每 1 秒**一个 `moof + mdat` 分片，每个分片**两阶段提交**：
  1. 先写媒体数据并 `FlushFileBuffers` 落盘；
  2. 再把这一片的索引 `moof` 补上并落盘。
- 断电时最坏情况是"最后 1 秒的数据写了、索引没写"，播放器把这段未提交区域当填充跳过，
  之前的分片完全不受影响。
- 启动时会扫描保存目录里带 `mvex` 的 fMP4，把写到一半的尾部截掉（也可手动 `--repair`）。

## 使用

下载 Release 里的 `ScreenRec.exe`，双击运行即可，无需安装。

- 选保存位置 → 选格式/帧率/画质 → 勾选音轨 → 点"开始录制"或按 F9
- 再次按 F9（或点"停止录制"）结束
- 文件名形如 `ScreenRec_20261206_120147.mp4`

### 命令行

```bat
ScreenRec.exe --selftest                          :: 自检，写 %TEMP%\ScreenRec_selftest.log
ScreenRec.exe --autorecord 10 D:\rec              :: 无界面录 10 秒，格式用第 3 个参数 0-4
ScreenRec.exe --repair D:\rec\xxx.mp4             :: 修复被截断的 fMP4（0=修好 1=本来就完好 2=失败）
```

## 编译

在 Linux 上用 mingw-w64 交叉编译，产物是静态链接的单文件 EXE：

```bash
sudo apt-get install -y g++-mingw-w64-x86-64-posix binutils-mingw-w64-x86-64
./build.sh
```

Windows 上也可以用 MSYS2 的 mingw64 工具链编译，链接库见 `build.sh`。

推送到 GitHub 后，`.github/workflows/build.yml` 会自动交叉编译并上传 EXE 产物，打 tag 时自动发 Release。

## 目录结构

```
src/main.cpp      Win32 界面 + 抓屏 + WASAPI 混音 + H.264/AAC 编码 + 录制主循环
src/fmp4.h        自写 fMP4 封装（两阶段提交、分片 fsync、时长回填）
src/muxer.h       统一封装接口：MP4 / MOV / MKV / FLV / fMP4 五种写入器
test/muxtest.cpp  Linux 下的封装器测试程序（不做编码，只测容器）
build.sh          mingw 交叉编译脚本
```

`test/muxtest.cpp` 可以在没有 Windows 的机器上验证五种封装的正确性：

```bash
g++ -O2 -std=c++17 -o muxtest test/muxtest.cpp
./muxtest v.h264 a.aac out.mp4 20 20      # 按扩展名选格式，参数为 fps 和分片帧数
```

## 常见问题

**录出来没有声音？**
检查是否勾了"系统声音"，以及系统默认播放设备是否有声音输出。系统声音走 WASAPI Loopback，静音的系统不会产生音频。

**视频比实际时间短/长？**
录制时如果编码跟不上会跳帧，时间戳按真实时间写入，不会变速。若长期跟不上，降低帧率或画质。

**杀毒软件报警？**
单文件静态链接的 EXE 偶尔会被误报，可自行用源码编译对比。

## 授权

MIT License，见 [LICENSE](LICENSE)。
