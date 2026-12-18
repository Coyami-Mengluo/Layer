# 构建与验证

## 本地环境

构建脚本只使用 Python 标准库、JDK 和 Android 命令行工具。安装依赖后可离线构建，无需 Gradle 或 Maven 仓库。

| 依赖 | 本项目使用的版本或路径 |
| --- | --- |
| Python | 3.12 |
| JDK | 17，`JAVA_HOME` 指向包含 `bin` 的根目录 |
| [Android SDK](https://developer.android.com/tools/sdkmanager) | `ANDROID_HOME` 下安装 `platforms;android-35`、`build-tools;35.0.0` |
| [Android NDK](https://developer.android.com/ndk/downloads) | r29，`ANDROID_NDK` 指向包含 `toolchains` 的目录 |
| 宿主 C++ 编译器 | 本地测试需要 Clang 或 GCC，要求 C++20 和 `__int128`。Windows 实测 LLVM-MinGW |

从仓库根目录运行。下例使用 PowerShell，按实际安装位置设置三个目录。

```powershell
$env:JAVA_HOME = 'C:\Program Files\Java\jdk-17'
$env:ANDROID_HOME = 'C:\Android\sdk'
$env:ANDROID_NDK = 'C:\Android\android-ndk-r29'
python -B tools/build.py
```

| 命令 | 生成物 |
| --- | --- |
| `python -B tools/build.py` | `dist/Layer.apk` 和 SHA-256 文件，含 arm64-v8a 与 x86_64 |
| `python -B tools/build.py --abi arm64-v8a` | `dist/Layer-arm64-v8a.apk` |
| `python -B tools/build.py --profile --abi arm64-v8a` | `dist/Layer-profile-arm64-v8a.apk`，含[每秒性能计数](PROFILING.md) |
| `python -B tools/build.py --abi x86_64` | `dist/Layer-x86_64.apk` |
| `python -B tools/build.py --guest-only` | `build/lab.img`、`build/lab64.img`、`build/labarm.img`、`build/graphics.img` 和来宾显示模块 `build/layer_composer.inc`，只需 NDK |
| `python -B tools/build.py --unsigned` | `build/Layer-unsigned.apk`，留作独立签名 |

APK 包名为 `dev.layer.vm`。脚本编译 Java 和四个裸机程序，把自写内核和 JNI 桥接层链接成 `liblayer.so`，逐个 ABI 放入 APK。构建时还会用 NDK 将 [合成器](../guest/composer.c) 和 [分配器适配层](../guest/gralloc.c) 编译为 ARM64 来宾模块，封装为只读虚拟磁盘片段。它们只在[指定的实验预设](ARM32.md)匹配时提供给来宾。运行库声明随包放在 `assets/LLVM-NOTICE`。签名构建还会运行 `apksigner verify` 和 `zipalign -c -P 16 4`。

首次签名构建会在 `.local/` 生成独立的签名密钥和口令。后续构建会复用它们。请保留私密备份，两者都不要提交。自己从另一份源码构建的 APK 默认具有不同签名，无法直接覆盖已安装的另一签名版本。卸载会删除私有虚拟机数据。

## 测试

让 `CXX` 指向宿主编译器的可执行文件，或将 `clang++`、`g++` 放到 PATH。测试会在 `build/` 下使用临时目录，合成测试盘并运行三个演示程序、x86 与 ARM64 测试内核、磁盘和终端测试。

```sh
python -B tests/check.py
python -B tests/check.py --sanitize
python -B tests/check.py --runner-only
```

第二条还需要编译器提供 AddressSanitizer 和 UndefinedBehaviorSanitizer。Windows 下需把相应运行库所在目录放到 PATH。第三条只生成 `build/layer-run`，Windows 上扩展名为 `.exe`。

### 显卡和多核

默认测试覆盖双核到八核的部分配置，包括应用处理器上线、核间中断和带 LOCK 前缀的并发读写。加上 `--gpu3d` 会检查演示来宾、纹理、深度、索引边界、缓冲区复用以及画面变化。需要 EGL 和 OpenGL ES 3。在 Windows 上，将 `LAYER_EGL_DIR` 设为包含 `libEGL.dll` 和 `libGLESv2.dll` 的可信驱动目录绝对路径。

```sh
python -B tests/check.py --sanitize --gpu3d
build/layer-run build/graphics.img --ram 64 --display 640x480 --gpu3d --steps 16000 --capture build/demo.ppm
```

要测 Android 实际呈现的连续帧，进入 Layer 的 **设置 → 3D 演示**，保持画面可见且设备亮屏。将下方的 `SERIAL` 换成目标测试设备的 ADB 序列号。工具只采集 Layer 的 SurfaceView 时间戳，部分设备在投屏或息屏时不给出可用数据。使用新的 CSV 文件名以避免覆盖已有样本。

```sh
python -B tests/android_frames.py --serial SERIAL --seconds 32 --csv build/frames.csv
```

CPU 时间、来宾绘制次数与屏幕呈现帧数分别统计。此演示的帧率不能预测 Ubuntu 或其他桌面的性能。

### 在授权 Android ARM64 手机上对比两个本地提交

这组测试和下方主机端的 `tests/check.py` 独立。仅在显式指定 `--serial` 后使用 ADB；电脑交叉编译并收集数据，**实际 CPU、存储与来宾执行都在手机上**。不需要安装 APK，也不会使用正式 Layer 的私有目录或用户虚拟机。测试需要 Android NDK r29、Python、Git 以及能通过 USB 调试执行 shell 程序的设备。部分设备策略禁止执行临时目录中的本机程序，此时停止，不改变系统设置。

```sh
python -B tests/android_bench.py --base bed9259 --candidate HEAD --serial SERIAL --order abba --x86_64 alpine-virt-3.24.4-x86_64.iso --aarch64 alpine-virt-3.24.4-aarch64.iso
```

- `--build-only` 仅编译，不连接设备。`--base`、`--candidate` 接受本地提交散列或 `HEAD`，不读取未提交的引擎改动。测试框架和校验负载相同。
- 默认不指定 ISO 时只测 1/2/4/8 个虚拟 CPU，检查每组校验值。提供上述原版镜像时先核对 SHA-256，再测到来宾 shell 的启动时间。默认是 `rdinit=/bin/sh` 快启，`--full` 另测 Live 登录。它们都不是 GNOME 桌面。
- 只想快速复测手机 CPU、ARM64 解释器、图形和磁盘时，执行 `python -B tests/android_bench.py --serial SERIAL --base bed9259 --candidate HEAD --order abba --probes`。无需镜像或应用安装；需要手机支持 EGL/GLES。CPU 分组包括从核休眠的合成负载，不代表所有核心同时运行。ARM 缺页只计异常交付，不包含内核处理。图形探针核对各轮 100 次热绘制后的像素摘要，排队成本只测空请求，不是帧率。磁盘只使用合成介质，每轮重新复制、核对 SHA-256 并创建独立差分。`--probes` 也可与两个 ISO 选项一起使用。
- 结果、测试程序摘要和各轮原始输出留在 `build/phone-时间戳/`。每次在手机新建独立随机目录，结束时只清理本次写入的文件。不绑定核心、不改调度策略；电池温度达到 40°C 时不再开始下一项。可用 `--adb`、`--port` 指定已有的 ADB 工具和服务器。
- 测试包 `dev.layer.vm.perfa` 与 `dev.layer.vm.perftuned` 可用 `tests/android_frames.py --variant phone-base` 和 `--variant phone-tuned` 分开采集，其他参数同上。`--ready` 仅报告缓冲就绪时间，**不是屏幕实际显示帧率**，不能弥补缺失的呈现时间戳。

### 使用真实镜像

自行从下表取得镜像并核对摘要，测试脚本不会下载系统、安装驱动或访问手机。以下选项可以单独使用。`--full` 对 Alpine 和 Ubuntu Minimal 执行完整启动，检查是否到达登录提示。省略时检查终端输出。

```sh
python -B tests/check.py --freedos x86BOOT.img
python -B tests/check.py --alpine32 alpine-virt-3.24.4-x86.iso --alpine64 alpine-virt-3.24.4-x86_64.iso --full
python -B tests/check.py --alpine-arm64 alpine-virt-3.24.4-aarch64.iso --full
python -B tests/check.py --cirros cirros-0.6.3-x86_64-disk.img
python -B tests/check.py --cirros-arm64 cirros-0.6.3-aarch64-disk.img
python -B tests/check.py --debian amd64/mini.iso
python -B tests/check.py --debian-arm64 arm64/mini.iso
python -B tests/check.py --android9 android-x86_64-9.0-r2.iso
python -B tests/check.py --ubuntu-amd64 ubuntu-24.04-minimal-cloudimg-amd64.img --ubuntu-arm64 ubuntu-24.04-minimal-cloudimg-arm64.img --full
python -B tests/check.py --ubuntu-desktop ubuntu-22.04.5-desktop-amd64.iso
python -B tests/check.py --ubuntu-desktop ubuntu-22.04.5-desktop-amd64.iso --gnome --gpu3d
python -B tests/check.py --ubuntu-desktop ubuntu-22.04.5-desktop-amd64.iso --interact --gpu3d
python -B tests/check.py --openharmony oh-x86_64.tar.gz
```

`--gnome` 会校验原版镜像摘要，再使用双核、2048 MiB、1024 × 768 和暂不加载 Snap 的试用配置启动。测试从串口检查 GNOME X11 会话，另行检查屏幕像素。默认测试 VirtIO 2D，加上 `--gpu3d` 还会核对来宾驱动、绘制次数与错误计数。Windows x64 的可选 `--whp` 模式使用单核硬件虚拟化，适合单独检查兼容性。

`--interact --gpu3d` 使用软件翻译、双核、2048 MiB 和 800 × 600。测试只接受原版 Ubuntu Desktop 22.04.5 amd64 光盘，校验后在临时 Live 会话里请求关闭动画和自动锁屏。它会确认 GNOME 已加载虚拟显卡驱动，再通过虚拟触屏打开、关闭日历，启动系统自带的麻将游戏并连续选择和取消选择同一张牌。测试使用固定的英文桌面布局。

日志里的 `ms` 是从发送按下事件到来宾画面满足判定条件的电脑耗时。`steps` 是这段时间内完成的来宾指令数，`frames` 是虚拟显卡的更新次数。漏点会输出 `MISS` 并让测试失败。测试不包含安卓手势识别、窗口合成和物理屏延迟。

`--openharmony` 仅面向 [社区提供的 x86_64_virt phone 包](https://github.com/harmony-contrib/ohos-qemu/releases/tag/v20261213)。测试接受 tar 或 tar.gz。压缩版会解到临时目录，需为约 5.2 GB 的归档和差分盘留出空间。测试检查启动日志、桌面颜色和原始归档摘要。

| 测试输入 | 本次样本的 SHA-256 |
| --- | --- |
| [Ubuntu Desktop 22.04.5 amd64](https://releases.ubuntu.com/22.04/) | `bfd1cee02bc4f35db939e69b934ba49a39a378797ce9aee20f6e3e3e728fefbf` |
| [Ubuntu Minimal 24.04.5 amd64](https://cloud-images.ubuntu.com/minimal/releases/noble/release/) | `998917f30f02a11770923b651ee0b8526b54096b375981b4b3d1fbf232e59b60` |
| [Ubuntu Minimal 24.04.5 arm64](https://cloud-images.ubuntu.com/minimal/releases/noble/release/) | `7796da5675bf13d2a9b7308b51b655433c4d405b5740994c75bab60ecb72b200` |
| [FreeDOS 1.4](https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/distributions/1.4/) 的 1.44 MB 启动软盘 `x86BOOT.img` | `552f7cbb0625960c050a3e682a4d2121cc2ffdfa9dc9d592ccd49edf179333dc` |
| [Alpine virt 3.24.4 x86](https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/x86/) | `cccf118b601128c81007b98260b9778be077c586c1fd12e04023cb975cc7f4a1` |
| [Alpine virt 3.24.4 x86_64](https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/x86_64/) | `157d353f8e54252cad2d9812a0d56bb7fa2231fc154a110e1d180d7480ef8b4f` |
| [Alpine virt 3.24.4 aarch64](https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/aarch64/) | `cf88d8ba67389d20d9ed307366b52e487c15d7d3ee3233b62b95f709daa1d430` |
| [CirrOS 0.6.3 x86_64](https://download.cirros-cloud.net/0.6.3/) | `7d6355852aeb6dbcd191bcda7cd74f1536cfe5cbf8a10495a7283a8396e4b75b` |
| [CirrOS 0.6.3 aarch64](https://download.cirros-cloud.net/0.6.3/) | `611879b8299363fe60ff0f84982e4da08e63f476e8481170223db982959783cb` |
| [Android-x86 9.0-r2 x86_64](https://www.android-x86.org/releases/releasenote-9-0-r2.html) | `f7eb8fc56f29ad5432335dc054183acf086c539f3990f0b6e9ff58bd6df4604e` |
| [Debian 13 amd64 mini.iso](https://deb.debian.org/debian/dists/stable/main/installer-amd64/current/images/netboot/)（6.12.117+deb13-amd64） | `d69ef04351f88be12f06a226a5b798d561ad4fa317e4ec74f4cce6a621ff9b1e` |
| [Debian 13 arm64 mini.iso](https://deb.debian.org/debian/dists/stable/main/installer-arm64/current/images/netboot/) | `d0da530b8ef7dd9217173bfcc2d771c7efb3f74193cffe28ea56bd41c0c6dba9` |

Debian 的 `current` 地址随版本更新，使用新版本时请核对官网的 [amd64 校验表](https://deb.debian.org/debian/dists/stable/main/installer-amd64/current/images/SHA256SUMS) 或 [arm64 校验表](https://deb.debian.org/debian/dists/stable/main/installer-arm64/current/images/SHA256SUMS)。测试会再次比较启动前后的原文件摘要。CirrOS 测试会对同一份新差分盘冷启动两次，检查第二次使用第一次写入的根文件系统。

CirrOS 0.6.3 的 ARM64 样本在运行初始化脚本时报告过一次 `Segmentation fault`，随后继续启动。来宾包含 uClibc 1.0.41，指令记录显示应用访问线程本地存储时出现无效地址。上游[后来修过 ARM64 的线程本地存储重定位](https://lists.busybox.net/pipermail/buildroot/2025-September/786843.html)。目前未独立证明两者有相同根因。保留原镜像，测试只验证启动和磁盘复用。

### 通用引导介质

按 [AOSP boot image header](https://source.android.com/docs/core/architecture/bootloader/boot-image-header) 读取无签名、自含内核与 ramdisk 的 v0、v1、v3、v4 `boot.img`。支持 Layer 已能直接启动的 x86 bzImage 和 ARM64 Image / Image.gz。引导器只用虚拟板参数，不执行包内命令行、二级引导器或设备树。拒绝 v2、带签名或附加分区数据、依赖设备树的布局；不能代替厂商的启动链。无需也不应改动真机。

ISO 9660 根目录没有普通 Linux 内核时，还可用以下**虚拟机测试布局**（不是 Android 标准 ISO 格式）：

- 仅有 `boot.img`（v4 仅内核）和 `init_boot.img`（v4 仅 ramdisk），按 [AOSP 通用启动分区](https://source.android.com/docs/core/architecture/partitions/generic-boot)的分拆方式加载。两份文件的来源、内核和 ramdisk 必须由制作者配套。
- `boot.img`（自含或上述两文件）另加 Android-x86 的 `ramdisk.img` 和 `system.sfs` 或 `system.img`，保持 ISO 在 `/dev/vda`。这不是手机固件导入器；`vendor_boot`、设备驱动和 Android 框架均不会自动补全。

先构建桌面验证程序。以下脚本只接受上表指定的原版 ISO 摘要；所有参数均可单独选用。测试保持原始内容不变，在临时目录按字节切片重新封装；Android 用例额外需要约 1 GiB。测试用 Alpine 验证各架构的快速终端，ARM64 还验证 v4 分拆路径。Android-x86 验证的是调试终端、版本、VESA 和分辨率，不是 Android 13 或厂商桌面。

```powershell
python -B tests/check.py --runner-only
python -B tests/boot_media.py --alpine32 alpine-virt-3.24.4-x86.iso --alpine64 alpine-virt-3.24.4-x86_64.iso --alpine-arm64 alpine-virt-3.24.4-aarch64.iso
python -B tests/boot_media.py --android9 android-x86_64-9.0-r2.iso --touch
python -B tests/efi_probe.py --alpine64 alpine-virt-3.24.4-x86_64.iso
```

`--touch` 需要宿主 C++ 编译器。仅在 Android-x86 调试终端加载来宾镜像自带的 `virtio_input`，查找直接触屏的实际 event 编号，再从 `getevent` 核对按下、两轴坐标、同步、松开、同步共六项。没有主机鼠标事件、ADB 或物理手机操作；这不是触摸延迟或手机端帧率测试。

可选：在上述 Alpine 用例中添加同架构的 [AOSP 模拟器内核](https://android.googlesource.com/platform/prebuilts/qemu-kernel/+/3ae16d4c8fd9be345caf1d88281578d10e721892/)。脚本仅接受固定 SHA-256，加载的用户空间仍是 Alpine 测试内存盘，用 `uname -a` 和回显检查内核与串口双向通信。这不等于启动了 Android 15 的框架、图形界面或厂商 ROM。

```powershell
python -B tests/boot_media.py --alpine64 alpine-virt-3.24.4-x86_64.iso --aosp-x64 x86_64/6.6/kernel-6.6
python -B tests/boot_media.py --alpine-arm64 alpine-virt-3.24.4-aarch64.iso --aosp-arm64 arm64/6.6/kernel-6.6-gz
```

[AOSP x86-64 GKI](https://android.googlesource.com/kernel/common/+/refs/heads/android15-6.6/arch/x86/configs/gki_defconfig) 的串口运行时数量默认为 0。Layer 在识别到 x86-64 内核版本中的 `-android<数字>` 标记时默认加 `8250.nr_uarts=1`，显式指定串口数量优先。否则可能看到早期启动日志，却无法与 shell 交互。

单独运行 `tests/efi_probe.py` 时，脚本用 NDK 从仓库源码构建 x64 [PE32+ EFI 应用](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format)，先核对应用和光盘在原生入口均被拒绝，再在专用测试来宾中加载同一份 PE。分别用解释器和 JIT 核对 x64 入口、[系统表](https://uefi.org/specs/UEFI/2.10/04_EFI_System_Table.html) CRC、OutputString 串口输出和返回值，并拒绝普通控制台 EXE。测试来宾不提供完整 UEFI、ACPI、磁盘或运行时服务，不参与 APK 构建，也不表示 Windows 已能启动。

**Linux UKI 直启** 与上述 EFI 探针是独立路径。Layer 可以从部分未签名的 [Unified Kernel Image](https://uapi-group.org/specifications/specs/unified_kernel_image/) 读取 `.linux` 和可选的 `.initrd`，只接受架构与内核一致的 x86-64 / ARM64 PE32+。不执行 PE 入口，不使用 `.cmdline`，需要时请在 Layer 手动填写参数。带证书、设备树、微码、测量签名或多启动配置的映像不支持此模式。上面的 `--alpine64` 会把原版 Alpine 内核和 initramfs 放入现场链接的 PE32+，验证 Linux 快速终端；不传则只执行基础 EFI 探针。

### 命令行调试

```sh
build/layer-run build/lab64.img --ram 128 --steps 50000
build/layer-run build/labarm.img --ram 177 --steps 50000 --arch arm64
build/layer-run ubuntu-24.04-minimal-cloudimg-amd64.img --list
build/layer-run ubuntu-22.04.5-desktop-amd64.iso --ram 2048 --display 1024x768 --steps 50000000000 --expect "Adding live session user"
build/layer-run alpine-virt-3.24.4-x86_64.iso --ram 384 --steps 11000000000 --expect "localhost login:"
build/layer-run cirros-0.6.3-x86_64-disk.img --ram 384 --delta build/cirros.delta --steps 30000000000 --expect "cirros login:"
```

- `--ram` 单位为 MiB。`--steps` 限制解释执行的指令数，默认 5000 万，启动发行版通常需要多得多。
- `--list` 只读列出启动项与分区。`--entry ID` 固定使用列表中的启动项。内核位置或文件系统变化后须重新列出。`--root 1` 选择 `vda1`，`--root 0` 表示没有分区表的整个卷。仅接受已识别的 Linux 根分区，不能和自定义命令行一起使用。
- `--maintenance` 适用于不带 initrd 的 Linux 系统盘。默认只读挂载并使用 `init=/bin/sh`。单独的 `--ubuntu-desktop` 检查屏幕、触摸设备、Casper 挂载、试用用户和原盘卷标。用 `--gnome` 追加桌面检查，交互需另行验证。
- `--cores 2` 指定 x86-64 内核直启的核心数，`--jit` 和 `--interpret` 选择动态翻译或解释执行。`--gpu` 启用 VirtIO 2D，`--gpu3d` 开启实验 3D，两者都需要 `--display`。
- `--bits 32` 和 `--bits 64` 按位数选内核。要指定架构，请单独使用 `--arch x86`、`--arch x86_64` 或 `--arch arm64`。镜像不含此架构时会报告错误。
- `--cmd` 自定义附加内核参数，`--initrd` 指定文件。`--keys` 发送按键，`--upon` 等到串口出现指定文字后再发送。支持多组 `--upon` 和 `--keys`，按顺序分别等待登录提示、shell 等新输出。`--expect` 在最后一次发送之后匹配串口输出并结束，匹配失败会返回非零值。运行器不读取交互式标准输入。
- `--delta` 指定单独的差分文件。`--blank` 指定已创建的空白 RAW 磁盘，附加的更改保存在同名 `.delta` 文件。`--disk` 从这个目标盘重启。请为每个基础盘使用自己的差分文件。
- `--sample` 定期打印寄存器，`--trace` 从指定指令序号开始输出跟踪。诊断信息写入标准错误，来宾终端写入标准输出。日志可能含来宾屏幕信息，请先检查再分享。
- `--display 960x600` 为 x86 提供 VESA，为 ARM64 提供 simple-framebuffer，宿主测试程序继续从串口发送和接收文字。使用 `--android9` 会测试镜像自动识别、调试终端、版本属性和来宾内的实际分辨率。

### 在 APK 里验证 Android-x86 输入

导入上表中的 ISO，保留 **调试终端**，在高级参数里选 **屏幕优先**，手填 960 × 600。启动后从顶部键盘按钮输入以下命令。它们在虚拟机内部执行。

```sh
uname -m
cat /sys/class/graphics/fb0/virtual_size
modprobe virtio_input
cat /proc/bus/input/devices
```

第一段调试终端可能还没有加载触屏驱动，正常启动时会自行探测。在 `Layer Touchscreen` 的 `Handlers` 行找到 `eventN`，检查 `PROP=2`。假如是 `event0`，输入 `getevent -c 6 /dev/input/event0`，点击一次屏幕中间。应有按下、抬起和两个接近 `00000400` 的坐标。事件编号随驱动加载顺序而变。可用 `modprobe psmouse` 单独验证兼容模式。

### ARM64 验证

在 APK 中导入 Alpine virt aarch64 ISO，选 **正常启动**、**384 MiB**、**屏幕优先**。使用 640 × 480，等待 `localhost login:` 出现。输入 `root` 登录，运行 `uname -m` 应显示 `aarch64`。运行 `cat /proc/fb` 和 `cat /proc/bus/input/devices` 可检查显示驱动、Layer Keyboard 与 Layer Touchscreen。切到串口可以独立登录。换成 Debian arm64 的 mini.iso，使用默认 1024 MiB 和串口，检查语言列表后关闭即可。

离线测试的 [AArch64 裸机程序](../tests/guestArm.S) 检查 SIMD、独占读写、屏幕跨页访问、用户态权限、定时中断、实时时钟、同步异常和系统调用。测试会在虚拟闹钟到期前休眠，恢复后再校验闹钟和 GIC 中断。另行验证驱动暂时没有空闲缓冲区时连续输入 1000 个带 Shift 的字符。另有三架构 ISO 测试检查内核与初始内存盘的配对。

### 休眠和长模式验证

离线测试覆盖 16 位 BIOS 键盘等待、32 位内核与 64 位串口命令的暂停和恢复。还会检查显存、输入队列、空闲时钟中断、保存空间不足、损坏或截断的记录和不同的机器标识。解码测试在同一地址反复更换指令，对通用解释和缓存路径做差分检查。

在 APK 里可以用下面的步骤验证进程重建。

1. 按上文进入 Android-x86 调试终端。执行 `cd /system/etc`、`pwd` 和 `cat /proc/sys/kernel/random/boot_id`，记下目录和启动标识。
2. 点运行菜单里的 **休眠并退出**，等首页出现 **已休眠**。可在 Android 应用信息里停止 Layer 进程。
3. 重新打开 Layer，选择 **继续运行**，再次执行 `pwd` 和 `cat /proc/sys/kernel/random/boot_id`。目录、标识应一致，新的键盘输入应可见。
4. 另用 CirrOS 的可写 QCOW2 进行启动中休眠。检查恢复后能继续走到登录提示。该镜像可能等待网络超时，可在启动前选 **高级参数 → 空闲快进 → 32×**。

适配进度请以 [README](../README.md) 中的验证范围为准。运行完整的 Android 首次设置比进入调试终端慢得多，选择 **实验启动** 后不需要人为从调试终端退出。
