# 在 Android 上定位桌面停顿

`python tools/build.py --profile --abi arm64-v8a` 生成单独命名的诊断 APK，沿用同一应用 ID 和签名。安装前先正常关闭来宾系统，覆盖安装会结束当前进程。常规构建不编译 `LAYER_PROFILE` 代码，也不输出每秒统计。诊断构建仅输出计数、尺寸和耗时，不记录按键内容、坐标、文件名或像素。

## 采集

1. 用 Android NDK 为手机编译 [android_stamp.c](../tests/android_stamp.c)，文件名为 `stamp`。例如 ARM64 使用 `clang --target=aarch64-linux-android29 -fPIE -pie -Wl,-z,max-page-size=16384 tests/android_stamp.c -o stamp`。
2. 把它和 [android_profile.sh](../tests/android_profile.sh) 放入手机上单独创建的 shell 测试目录。在该目录执行 `chmod 700 stamp`。手机解锁、屏幕实际亮起，Layer 处于前台。确认 `wm size`、触摸坐标和当前窗口位置，每次换屏都要重新检查。
3. 例如在设备 shell 中运行 `LAYER_SIZE=1672x2364 sh android_profile.sh idle4 8 rest` 观测静止窗口。将 `rest` 换成 `swipe X Y U V 8000` 可以拖动标题栏 8 秒，换成 `tap X Y` 可以测最大化。坐标均以当前方向的物理像素计。每次指定不同的文件名前缀。最大化建议采集至少 35 秒，以覆盖可能的停顿。
4. 取回同名前缀的 `.ns`、`.sf` 和 `.perf` 文件。在项目目录执行 `python tests/android_profile.py 目录/前缀 --csv 结果.csv`。拖动时加 `--drag`，只统计输入命令持续时间。输出含每秒计数和相对呈现时间。脚本要求系统支持对应的 SurfaceFlinger 层名及延迟查询。

## 如何读数据

- 计时统一用 Android 单调时钟。每秒在虚拟 CPU 停下的调度边界采样，跨度以 `spanNs` 为准。只统计完全落在操作内的秒段。长时间暂停、缺样或核心数变化应检查原始日志。额外计时本身也有开销，各档需使用同一构建。
- `surfaceFPS` 用有效呈现间隔数除以首末时间差。`windowFPS` 用窗口内呈现数除以整段观测时间，包含首尾空档。时间戳来自 SurfaceFlinger 第二列，并按时间戳去重。绘制相同像素也可能产生新缓冲区。没有足够的有效时间戳时不推算帧率。
- `guestMsSec` 基于每个虚拟秒 19090912 个 tick，包含因空闲跳过的时钟。对照 `touch`（传给虚拟指针设备的次数）、`flushes`（选中资源刷新）和 `displays`（直连显示调用）可检查输入和合成节奏。
- `rounds` 只统计有活跃核心的调度轮，`parallel` 表示实际并发轮，`long` 表示超过 32768 条指令的切片。`limited` 计多核均分剩余预算后不超过 32768 的轮次，`timerClip` 计时钟截止点进一步压缩预算的轮次。两者可能重叠。`serialize` 是实际总线保留请求，等待和让出总线的时间按线程相加，可能超过一秒。
- `nativeLinks` 只统计机器码块间直接跳转，`parallelLinks` 是实际并发时的子集。短切片可依次执行，配置了多核也可能在独占路径上直跳。
- 0.8.7 起用 `parallelLinks / parallelBlocks` 统计并发块入口中由 ARM64 直接跳转进入的比例。分母包含没有可链接出口的块，这个比例不等于分支预测命中率。`extraTicks` 只计交互时补入的 tick，已包含在 `ticks` 内。
- `reads3d` 计来宾发出的有效 0x206 读取，`readPixels3d` 为请求面积之和，`small3d` 计面积不超过 4096 像素的请求。`readW/H` 和 `sourceW/H` 记录最近一次小块和对应纹理层的尺寸。只在该秒 `small3d` 非零时使用。`sameImage` 计与前一次读取使用相同资源编号的请求，资源释放后编号可复用。`bgra/bgrx/rgba/rgbx` 分别对应格式 1、2、67、134。
- `readbacks` 只计实际 GLES 回读，其中 `scanReads` 来自扫描输出。`prefetch` 计小块读取触发整片受损区域回读的次数。比较 `readbackBytes` 和 `reads3d` 时要分清 GLES 与来宾请求两层。
- `glNs` 计 EGL 线程处理工作的墙钟时间，包含驱动调用、分组队列解析和显示。除以显示调用次数得到平均每次显示分摊的 EGL 工作。它不能测量 GPU 硬件忙碌时间。`handoffNs` 计调用方同步交接的墙钟耗时，`waitNs` 计等待异步命令完成的时间。单条栅栏和批量处理耗时是其中的细分，不能重复累加。
- `resizes` 计 scanout 宽高变化，`fboChanges` 计渲染或拷贝目标尺寸切换。窗口合成时可以频繁切换离屏纹理，单凭次数无法认定驱动出错。

## 在一个会话里切换

0.8.7 的策略对照包在顶栏加入了一个按钮。仅诊断构建、2 核 Ubuntu 桌面、VirtIO 3D、CPU 限速为 0 时显示。在窗口稳定且没有触摸时点按钮，按表格顺序循环切换。程序单独记住该虚拟机上次选择的策略。切换不改变虚拟核心数，不重置虚拟时钟，也不修改来宾系统盘。普通构建不显示该按钮。

|按钮|时钟推进上限|驱动回收后的移动最长等待|两个核心均可运行时|
|---|---|---|---|
|原速|不额外推进|108 ms|默认调度|
|时钟|4 倍|108 ms|默认调度|
|跟手|4 倍|55 ms|默认调度|
|加速|8 倍|55 ms|默认调度|
|交替|8 倍|55 ms|每核至多 4096 条，依次执行|
|轮转|不额外推进|108 ms|每核至多 4096 条，依次执行|
|对照|不额外推进|108 ms|与轮转相同，关闭跨页缓存和取指优化|

0.8.8 的「轮转」和「对照」共用译码器、除法实现与向量翻译。两者分别记录 `fastTurns=1` 和 `0`。和旧版本比较时需另列构建与负载。轮转对照只测自变量这一组，保留热代码、来宾进程与磁盘。在每档稳定后再开始采集，不能把切换中的样本拼在一起。

- `turnProbes` 和 `turnHits` 记录在已保护的物理页上访问和复用块描述的次数。直跳绕过这次查表。
- `crossRuns` 只在一次原生调用确实直跳，且最后执行的块和入口位于不同虚拟页时加一。跨页再返回原页不计入，不能将它视为全部跨页跳转。
- `nativeLinks / blocks` 是所有机器码直跳的比例。分母包括没有生成直跳的块。机器码内的单块重复另计在块入口中。

```sh
python tests/android_turns.py --drag trace/drag1a trace/drag1b --save trace/pair.json
python tests/android_turns.py trace/zoom1 trace/zoom2 --save trace/zoom.json
```

脚本按每段首末呈现时间的差加权计算连续帧率，整段帧率包含第一次呈现之前的等待。不会在相邻两次手势之间补帧。最大化统计列出至少 1 秒的间隔和完全落在其中的计数。判断停顿时还要看图形请求与画面是否已稳定。

首次 3D 绘制前不启用策略。默认调度在每核预算不超过 1024 条时也会依次执行。额外推进仅在交互期间生效，仍受实际耗时、每轮增量和下一次中断限制。`boost` 是采样时启用的倍数上限，空闲时为 0。`turns` 标识是否固定轮流执行两核，`moveMs` 是触控上限。窗口静止时可能没有呈现，分析时请分别统计拖动和调整大小。

普通版运行菜单提供两种调度方式，仅面向 ARM64 宿主、已安装的 Ubuntu 桌面、2 核、动态翻译、3D 不限速这一组配置。初始使用「轮转」，切换到「双核并行」对应表中的「时钟」。两档使用相同的 108 ms 移动等待上限。普通版和诊断版分别保存选择。并行调度允许多个宿主线程同时执行，短切片、总线独占和休眠仍可能使它们依次运行。

## 双核 CPU 画像

用 `python tools/build.py --cpu-profile --abi arm64-v8a` 生成专用 APK。这个构建会改变机器码冷出口的布局，运行时还有采样线程和计数开销。性能验收用普通的 `--profile` 包。选 2 核、动态翻译、3D、不限速，进入 GNOME 后在顶栏选择「轮转」或「对照」。请保持这个选项到采样结束。启动阶段和并发调度没有完整的 CPU 画像。

仅定位 CPU 耗时时，在投屏息屏但控制台仍解锁并保持前台的情况下，可在调用采集脚本时设置 `LAYER_CPU_ONLY=1`，并为 `android_cpu.py` 增加 `--cpu-only`。采集文件将被标记为不可用于显示帧率，分析仍校验前台状态、调度策略、采样连续性和指令总数。

按上面的手势采集流程，把同名的 `.cpu` 文件与 `.ns`、`.perf`、`.sf` 一并取回。命令可合并多个前缀，拖窗前缀以 `drag` 开头。完整最大化和密集读取期间分别统计。

```sh
python tests/android_cpu.py trace/drag1a trace/drag1b --save trace/drag
python tests/android_cpu.py trace/zoom1 --save trace/zoom
python tests/android_cpu.py trace/zoom1 --busy --save trace/reads
```

- `instructions` 把 VM 计步分为完整 JIT、保护检查未通过前已执行的前缀、短直接跳转的 C++ 路径、缓存解释器、慢速解释器。五项之和必须等于 `retired`。计步沿用引擎口径，包括尝试后产生异常的解释器步骤和分批处理的 REP。已完成的自循环和直跳前驱都算在完整 JIT。已执行的条件分支提前离开跟踪块仍是正常完成。
- `exit1..5` 分别计数据快表不匹配、对齐、写到当前取指物理页、跨页或组合范围、独占写入失败。它们是退出事件，首条指令便退出时没有已执行前缀。快表不匹配时还不知道物理页。真正的页表遍历和来宾缺页另计。`fetchMiss` 记录取指翻译缺失。翻译器不能处理的指令不会进入机器码，`rejects` 单列首条无法翻译导致的拒绝。`refused` 还包含太短或生成失败的块。两者都不计入上述退出事件。
- `LayerOps` 按实际解码的主操作码、0F、0F38、0F3A、VEX 和 66/F3/F2 前缀分桶。操作数宽度、寄存器、地址和 ModR/M 子组不区分。缺页导致未取到第一个操作码的步骤可能没有编号。脚本核对所有分片后才合并各秒的频次，按次数列前 20 项。排在前面的指令也可能已支持翻译，因冷块、取指或数据保护检查而进入解释器。
- `s_*` 为随机间隔采样，观察虚拟机线程在 `Machine::run` 内的互斥阶段。统计墙钟占比，包括该阶段的抢占和等待。调度包含计时器及外层控制，分派包含进入和退出翻译块的 C++ 路径，查找包含首八字节，重验统计额外源字节检查。机器码包括调用边界。代码区包含发布、回收、权限切换和缓存同步。快表命中成本归调用者。缺页展开同时记录从页表代码准备抛出异常到捕获的时间，不含随后的中断递送。`--busy` 限于每个完整样本至少 64 个读取的区间，此筛选不等同于完整的呈现间隔。

## 复测小块回读

用 NDK 交叉编译 [mobile_readback.cpp](../tests/mobile_readback.cpp)，在手机独立目录运行，不需要启动虚拟机。下面的命令以已在 PATH 中的 NDK 编译器为例。

```sh
clang++ --target=aarch64-linux-android29 -std=c++20 -O3 -flto=thin -fPIE -pie -static-libstdc++ \
  -Iengine -Wl,-z,max-page-size=16384 tests/mobile_readback.cpp engine/gles.cpp engine/shader.cpp \
  engine/scene.cpp engine/scene_draw.cpp engine/scene_memory.cpp engine/scene_commands.cpp \
  -ldl -landroid -o mobile_readback
```

测量段包含每块内容核对、CPU 修改、上传及末尾的 GL 完成等待。完整画面校验在计时之外。0.8.7 起 `prefetch=0` 使用实际自适应策略，`prefetch=32` 在第 32 块强制读回全层。该探针不需要来宾镜像，不能代替 GNOME 实测。
