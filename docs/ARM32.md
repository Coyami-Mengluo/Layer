# ARM64 来宾中的 32 位进程

Layer 0.8.11 是兼容性测试版。它能让部分 Android 来宾在 ARM64 内核下执行 32 位 ARM 和 Thumb 程序。**尚未验证 HarmonyOS 4.0 进入桌面**，也没有在手机上验证本次更新。普通手机刷机包仍不能直接使用。

## 这次解决了什么

开机时的“运行中断”包含程序计数器和指令编码。截图中的 `4f30fc21` 是 ARM64 的 `FCVTZS V1.4S,V1.4S,#16`。Layer 现在执行这条定点转换指令，并测试原地写回、溢出和 NaN。串口里的服务重启、权限审计与指令解码失败是不同的问题。

继续启动时，部分系统服务需要执行 32 位 ELF。之前的内核只看到 64 位执行能力，`zygote_secondary` 等进程无法加载。现在带系统卷的 `androidboot.hardware=ranchu` 配置会声明 AArch32 用户态能力，其他配置默认保持原状。来宾仍需提供支持 32 位兼容模式的 ARM64 内核和对应运行库。可参考 [Linux ARM64 内核说明](https://www.kernel.org/doc/html/latest/arch/arm64/asymmetric-32bit.html)。

[ARM32 解释器](../engine/arm32.cpp) 处理小端 ARM、Thumb、Thumb-2 和部分 VFP、NEON 指令，复用 ARM64 的内存管理、向量寄存器和中断机制。兼容范围限于 EL0，暂不支持 32 位来宾内核。遇到未实现的指令仍会停止并报告现场。

## 本次验证使用的介质

应用的实验预设读取应用专属外部目录 `getExternalFilesDir("Images")` 下的 `HarmonyOS-4.0/`。文件必须来自有权使用且相互匹配的虚拟设备环境。仓库、源码包和 APK 均不附带这些介质。

| 文件 | 作用 |
| --- | --- |
| `base`、`initrd` | ARM64 内核和初始内存盘，首次创建虚拟机时复制到私有目录 |
| `vol0`、`vol1` | 只读系统卷与厂商卷 |
| `vol2`、`vol3` | 用户数据盘与元数据盘，写入保存在私有目录的增量文件中 |
| `vol4` | 厂商启动脚本需要的完整图形组件 TAR。缺少此文件时才尝试 `vol4_gfx.tar`，单独的 Vulkan 驱动不能替代整套组件 |

预设使用 1 核、2048 MiB 内存、720 × 1280 屏幕和 VirtIO 2D。实验用启动参数包含来宾的 `androidboot.selinux=permissive`，建议只使用隔离的测试数据。它不修改手机的系统设置。

### 混合 ABI 的只读适配

这套 Android 31 虚拟设备的厂商卷要求 `zygote64_32`，但厂商自身只提供 64 位服务。系统卷同时提供 32 位和 64 位程序。两边的 ABI 列表会影响 [Android 初始化时的属性计算](https://android.googlesource.com/platform/system/core/+/refs/heads/android12-release/init/property_service.cpp#962)。

[兼容处理](../engine/arm_android.cpp) 只在系统卷明确列出两种 ABI、两个卷均为只读且厂商卷三个配置文件的 CRC 与已知版本一致时生效。CRC 仅用于识别版本。Layer 在来宾读取时提供以下内容，原盘保持不变。

- 向应用报告系统支持的 `arm64-v8a`、`armeabi-v7a`、`armeabi`，保留 vendor 和 ODM 原有的 ABI 列表。
- 将厂商卷 `boringssl_self_test.rc` 的两条触发条件限定为厂商自身的 ABI 列表。保留自检命令、失败处理以及系统和 APEX 的自检。这个厂商卷只有 64 位自检程序。

## 验证范围

在 Windows 上使用本项目的 CPU 引擎、Android 31 ARM64 内核和内存盘、本地系统及厂商卷、临时数据盘进行启动验证。初次验证使用只读兼容内容的副本，随后对比应用的来宾读取结果并用原厂商卷恢复运行。原始厂商卷的 SHA-256 未变。系统 32/64 位、厂商 64 位、APEX 32/64 位共五项 BoringSSL 自检均返回 0。`init` 已启动 `zygote_secondary`、`media` 和 `bootanim`。早期图形服务出现重启，传感器 HAL 反复收到信号 6，仍需排查。

冷启动排查期间还触发了 Thumb-2 的 `ffb0a2c6`（`VPADDL.U8 q5,q3`）。补齐成对加长求和与累加后，从该指令恢复，分两段从 37,156,121,704 步运行到 61,758,121,704 步，两段均按测试时间结束，未再次触发指令中断。最后采集的屏幕仍为黑色，未观察到桌面。这个结果来自分段运行，最终版本尚未完成一次从冷启动到桌面的验证。

常规回归与 ASan、UBSan 检查均通过。复测命令如下，构建环境见[构建说明](BUILD.md)。

```sh
python -B tests/check.py
python -B tests/check.py --sanitize
```

[指令回归](../tests/translation.h) 包括原始 ARM64 中断指令、ARM 与 Thumb 切换、系统调用、中断返回、IT 状态、跨页取指异常、TLS、独占读写、向量运算和状态恢复。另在本地对照 Unicorn 检查了 4,632 组单指令输入，并验证 1,024 组 Android 32 位链接器 GNU 哈希输入，未发现差异。参考工具仅用于开发验证，未链接或打包进 Layer。

额外的随机解码测试初次运行时，Windows 测试程序在连续捕获异常时耗尽栈空间。将每次测试放入独立函数后，在开启 ASan 和 UBSan 的情况下跑完了相同的 60 万组输入。输入包含无效编码和预期会退出的未实现指令，不能据此推断整套指令均已支持。
