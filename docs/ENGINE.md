# 引擎与适配范围

## 从文件到第一条指令

`LibraryActivity` 负责镜像库和参数编辑。`LayerApp` 在后台把系统文件选择器返回的内容复制到应用私有目录，`Core.inspect` 检查磁盘内容，用户确认后才保存新虚拟机。USB 导入也会复制文件，入口在设置中。支持的设备可将文件放入 `Android/data/dev.layer.vm/files/Images/` 再刷新。

`ConsoleActivity` 的独立工作线程通过 [JNI](../app/src/main/cpp/bridge.cpp) 创建和销毁会话。Java 只持有这个会话的不透明句柄。键盘事件由队列送往来宾，界面接收屏幕数据或串口字节。切到后台或打开控制菜单时暂停解释执行，退出时释放内存。选择 **休眠并退出** 才会保存运行状态。

| 路径 | 主要实现 |
| --- | --- |
| [介质识别](../engine/media.cpp) | RAW、QCOW2 v2/v3、ISO 9660、El Torito、PC 启动扇区、Linux bzImage 与 ARM64 Image |
| [压缩簇](../engine/inflate.cpp) | 有界 DEFLATE 解码，支持存储块、定长和动态 Huffman 表 |
| [分区与文件](../engine/partition.cpp) | 512 字节逻辑扇区、MBR 主分区、GPT 表与校验、裸 ext 文件系统，查找内核和 initramfs |
| [引导与固件](../engine/firmware.cpp) | 实模式 BIOS 服务、内存表、Linux 启动参数、内核及初始内存盘装载 |
| [x86 16/32 位](../engine/cpu.cpp) 与 [x86-64](../engine/long.cpp) | 通用寄存器、算术标志、地址变换、分页、异常及部分特权指令 |
| [ARM64](../engine/arm64.cpp)、[访存](../engine/arm_ldst.cpp)、[向量](../engine/arm_vector.cpp) | 小端 AArch64，通用整数、条件分支、独占访问及部分浮点与 NEON 指令 |
| [ARM32 用户态](../engine/arm32.cpp) | ARM64 来宾内核下的 ARM、Thumb 和 Thumb-2 解释执行，部分 VFP、NEON 和用户态系统寄存器。[范围与验证](ARM32.md) |
| [ARM64 页表](../engine/arm_mmu.cpp)、[系统寄存器](../engine/arm_system.cpp) | EL0 和 EL1、4 KiB 页、异常返回、权限和地址转换 |
| [ARM64 动态翻译](../engine/arm_jit.cpp)、[多核调度](../engine/arm_smp.cpp) | ARM64 宿主上的热点块、跨页跳转、PSCI 与核间中断 |
| [虚拟开发板](../engine/arm_boot.cpp)、[外设](../engine/arm_devices.cpp) | FDT、PL011、[PL031 实时时钟](https://documentation-service.arm.com/static/5fa13c81b1a7c5445f29021e#page=23)、GICv2、通用定时器、PSCI 电源管理和 virtio-mmio |
| [长模式系统指令](../engine/long_system.cpp)、[浮点](../engine/fpu.cpp)、[向量](../engine/vector.cpp) | 受限的 x86-64、x87、MMX、SSE 至 SSE4.1 指令子集，另有 CRC32C 和 POPCNT |
| [解码缓存](../engine/cached.cpp) | 存储部分长模式整数指令的操作和寻址形式，执行时重新计算操作数 |
| [动态翻译](../engine/translate.cpp)、[AArch64](../engine/emit_arm.cpp)、[x86-64](../engine/emit_x64.cpp) | 为常用 x86-64 指令块生成宿主代码，未覆盖的指令交回解释器 |
| [多核](../engine/smp.cpp)、[本地 APIC](../engine/apic.cpp)、[并发控制](../engine/parallel.cpp) | 处理器上线、核间中断、并行执行和共享总线同步 |
| [显卡](../engine/gpu.cpp)、[PCI](../engine/gpu_pci.cpp)、[渲染](../engine/scene_draw.cpp) | VirtIO 资源、显示区域、光标、部分 3D 命令及 OpenGL ES 绘制 |
| [OpenHarmony](../engine/openharmony.cpp) | 解析社区 x86_64_virt 设备包，为内核配套启动盘和数据盘 |
| [休眠](../engine/checkpoint.cpp) | CPU、设备、串口、显存、物理内存和终端解析状态 |
| [端口](../engine/ports.cpp) 和 [块设备](../engine/block.cpp) | PIC、PIT、CMOS、COM1、键盘、部分 ATA 和传统 PCI virtio-blk |
| [物理内存](../engine/memory.cpp)、[虚拟显示](../engine/display.h)、[指针](../engine/pointer.cpp) | 零初始化的匿名内存，独立的 XRGB8888 显存和 PS/2 辅助端口 |
| [输入设备](../engine/virt_input.cpp) | PCI 与 MMIO 的 virtio-input 传输、直接触摸、键盘和队列 |
| [裸机示例](../guest/) | `lab.S` 使用 BIOS、VGA 和键盘，`lab64.S` 使用直接启动协议、E820、COM1 和 IRQ4，`labarm.S` 使用 FDT、PL011 和 PSCI |

Android 上，x86-64 内核直启默认使用动态翻译，可以切换为解释执行。其他架构使用解释器。Windows 测试工具可选用 Windows Hypervisor Platform 验证兼容性，APK 不依赖此功能。

每个会话各自持有内存和设备。串口分别使用 x86 的 COM1 和 ARM 的 PL011，由 `Terminal` 和 `ConsoleView` 处理。每台 Linux 虚拟机可独立选择 40、60 或 80 列的串口显示。屏幕分辨率和串口列数分别设置。BIOS 应用可使用 80×25 文本模式和 320×200 的 VGA 13h 模式。当前输入以英文键盘为主。

ARM64 解释器复用同一权限和页表代次下的取指页偏移。取指或访存失败时按来宾规则投递异常，地址翻译探测指令（AT）只写 PAR_EL1。跨页成对访存先检查两页，失败时不回写基址寄存器。

ARM64 宿主可以把来宾的热点指令翻译成本机代码。每个块限制在一页内，进入时比对整个块的源字节。块间直跳要求目标已通过取指权限检查、跳转仍有效且剩余预算足够。写入受保护的物理代码页、设备 DMA、取指映射被替换或机器码被回收时，旧跳转失效。访存检查失败时恢复条件码，从尚未完成的指令继续解释执行。

每个 ARM64 翻译器有 65,536 个块表槽和 16,384 个跳转槽。新块先写入不可执行的页，首遍顺序执行时继续使用解释器。写满一个分配单元或再次命中待执行的块时，将同批代码页改为只读可执行并刷新指令缓存。只有通过源字节复验的块才会进入跳转表。NEON 快路径使用固定的宿主临时向量寄存器，先加载输入和需要保留的目标，再写回全部 128 位，以覆盖源和目标重叠、窄操作高位清零的情况。

各核按物理地址及访问长度登记独占操作。其他核心通过别名写入重叠字节会撤销独占，即便数据随后被写回原值。设备 DMA 会保守地撤销所有独占。所有在线核心等待中断时，虚拟时钟按最近的定时器或闹钟推进，最多推进 10 毫秒。

定时器设定、设备访问和新的执行批次会触发中断重检，其余时间按下个计时事件唤醒。PL031 在冷启动时从宿主读取 UTC，之后跟随虚拟时钟。来宾写入时钟不会更改宿主时间。

x86 启用虚拟屏幕后，引导器按 Linux [screen_info](https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/screen_info.h) 提供 VESA 显存，起点为 `0xe0000000`。在虚拟机线程上记录脏行并复用像素数组，界面绘制期间暂停下一次像素复制。串口继续接收输出。虚拟屏幕键盘使用独立的 PS/2 扫描码，坐标根据实际画面和缩放偏移换算。辅助端口实现与 [Linux TouchKit 驱动](https://github.com/torvalds/linux/blob/v4.19/drivers/input/mouse/touchkit_ps2.c) 兼容的单点协议和基础鼠标回退。具体手势行为还取决于来宾的[输入设备分类](https://source.android.com/docs/core/interaction/input/touch-devices)。

启用虚拟显示时，另提供 [virtio-input](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html) 单点触屏。x86 的 PCI 设备 `1af4:1052` 通过独立的 MMIO 窗口接收驱动配置。驱动准备就绪后，单指事件优先走此设备。一个触点由 `BTN_TOUCH`、`ABS_X`、`ABS_Y` 和 `SYN_REPORT` 四个事件组成。处理前先检查描述符、缓冲区地址和可用数量。此路径不需要宿主系统输入权限。

ARM64 的物理内存从 `0x40000000` 开始。启用屏幕后，设备树在 `/chosen` 下描述位于 `0x20000000` 的 XRGB8888 [simple-framebuffer](https://github.com/torvalds/linux/blob/master/Documentation/devicetree/bindings/display/simple-framebuffer.yaml)。[virtio-mmio](https://github.com/torvalds/linux/blob/master/Documentation/devicetree/bindings/virtio/mmio.yaml) 可连接最多六路磁盘、键盘、触屏和虚拟显卡。内存和队列地址在访问前检查。键盘扫描码转换为 Linux 输入事件。屏幕使用 `tty1`，串口使用 `ttyAMA0`，各自接收输入。

### 显示与 3D

VirtIO 2D 接收来宾提交的资源和更新矩形。切换到无输出状态会清除上一张画面。Android 可用 OpenGL ES 呈现 2D 内容，也能切回兼容显示。来宾中使用 3D 需要另选 **3D 实验**，并安装与命令集匹配的来宾驱动。

Layer 按[公开的资源格式编号](https://android.googlesource.com/platform/external/virglrenderer/+/refs/heads/aml_con_341810060/src/virgl_hw.h)识别部分纹理和顶点格式，自行解析命令并[翻译着色器](../engine/shader.cpp)。实现只覆盖部分操作，未链接外部渲染器。绘制前校验属性跨度、索引最小值与最大值、附件冲突和资源预算。能直接绘制的缓冲区最多常驻 48 MiB。写入或复制资源会使对应缓存失效，随后按需[更新缓冲区](https://docs.gl/es3/glBufferSubData)并[绘制索引](https://docs.gl/es3/glDrawElements)。布局不适合直接提交时由 CPU 整理顶点。

已分配的纹理按来宾提交的矩形更新。GPU 持有较新内容时，局部上传会保留矩形外的像素。来宾要求读取时，只回读对应层级和区域。完整传输和分段 DMA 用同一组跨度与越界检查。仅改变绘图状态的批次可省去一次刷新。

Android 的 3D 直连使用 SurfaceTexture。显示线程仍在消费上一帧时，虚拟显卡保留待更新区域。单独移动光标会复用桌面纹理，光标形状改变才会更新它的像素。显示菜单中的 FPS 只统计新桌面画面。

从 0.8.6 起，一次通知只包含一条无栅栏命令时，非空 3D 提交和部分 0 级纹理或缓冲区上传可进入深度为 8 的异步队列。每项最多持有 512 KiB 数据。虚拟显卡复制输入并保存回包位置，EGL 线程只处理副本。总线线程在设备轮询时按提交顺序写响应、完成环和中断。栅栏、资源操作、读回和批量通知沿用同步处理，先前的异步任务先完成。设备复位时等待 EGL 线程清空队列，放弃旧环尚未发布的回包。

Android 12 及以上的不限速 3D 会话可向 [PerformanceHintManager](https://developer.android.com/reference/android/os/PerformanceHintManager) 报告虚拟机、工作线程和 EGL 线程的帧工作时间。系统自行选择运行核心。暂停后关闭会话，恢复后重建。设备不支持时仍可运行虚拟机。

**设置 → 3D 演示** 加载自带的 [x86-64 来宾](../guest/graphics.S)。它通过 PCI 队列提交绘制指令，使用 8254 定时器约每秒唤醒 60 次。帧间执行 `HLT`，不需要持续空转。刷新次数受宿主调度和实际绘制耗时影响。

### 多核、翻译与时钟

x86-64 内核直启支持 1–8 个虚拟处理器。启动时可[自动分配](../app/src/main/java/dev/layer/vm/CpuPlan.java)，运行中保留核数。ARM64 宿主在运行时检查 [HWCAP_ATOMICS](https://docs.kernel.org/arch/arm64/elf_hwcaps.html)，对齐的 32、64 位交换、锁定加法和比较交换可使用 SWPAL、LDADDAL 和 CASAL。保留访存检查和屏障，旧设备继续使用 LDAXR/STLXR。跨字访问、设备访问和 DMA 仍经总线同步。动态翻译的指令块最多包含 24 条指令或 96 字节，遇到不满足访存条件的操作会退出当前块。

并发动态翻译在计时器和调用方预算允许时，最多给每个活跃核心 131072 条指令。延长的批次遇到核间中断、设备中断请求或本地计时器重编程时，在总线同步点返回调度器。每核不超过 1024 条的短批次仍顺序执行。

x86 长模式及其 32 位兼容模式中的常用整数指令可以复用解析结果。短指令缓存核对前 8 字节，较长的常用编码再核对 4 字节。动态翻译分开缓存独占和并发执行的代码。即使配置了多核，只要本次调度只有一个核心执行，就能直接读写已验证 RAM 页内的非对齐数据。真正并发时仍保留内存序；ARM64 宿主可将非对齐读取拆成对齐的获取载入，不能安全处理的写入仍交给解释器。要求对齐的 MOVAPS、MOVAPD、MOVDQA 不采用非对齐快路径。

进入翻译块时核对完整来宾指令。独占执行时，同一次加速调用可复用同页已核对的入口；换页、发布新代码或退出加速即失效。写入当前代码物理页（含别名）必须先退出。并发自环每次回跳都检查总线请求并重新核对全部源代码。该机制不修改可执行页，也不依赖全局写代次。单核纯计算批次上限为 32768 条，还受调用方预算、输入轮询和下一次 PIT 截止时间约束。

ARM64 对只回到块首的独占自环，在本机寄存器里扣减指令预算。独占的短前向 JMP 和近跳可以合并，最多跳过 32 字节。仍会核对从首条到末条指令的全部字节。对于无法合并的同页块，先在 C++ 中观察并校验目标，随后可以在机器码尾部检查完整目标 IP、入口和预算，直接用 BR 跳到下一块。算术标志保留在 W13，块边界仍会写回来宾通用寄存器和向量寄存器。失败时按实际执行数量返回。跨页跳转重新检查可执行映射，真正并发时仍然逐块核对代码。按宿主页粒度封存生成的代码，仍按 16 KiB 整组退休，写与执行权限互斥。代码不在执行中打补丁。

读写各有 4096 个数据快表项，共 128 KiB/核心。编译热度阈值保留 96；一次启动会经过大量短时热点，过早编译会挤占固定大小的代码缓存。[移动端合成负载](../tests/mobile_cpu.cpp)分别校验短循环、同页三块循环、4 MiB 间隔的访存和副核未启动时的非对齐读写。[ARM64 来宾微基准](../tests/mobile_arm.cpp)分开测量普通加载和强制缺页投递，不包含完整缺页处理程序。

ARM64 后端在块内复用整数寄存器和向量寄存器。在有可能提前退出的位置记录需要恢复的寄存器，在实际提前退出或正常返回时才将对应的修改写回来宾寄存器区。翻译器跟踪后续指令需要哪些算术标志，保留移位量为零、部分标志写入和中途退出时需要的旧值。相邻读写只有在地址来源、权限、宽度和对齐一致时才能合并检查，整个区间必须落在同一页内。

[指令对照测试](../tests/translation.h)让同一批指令分别走 x86 解释器、宿主动态翻译和 Layer 自己的 ARM64 解释器，对照程序位置、整数与向量寄存器、标志和内存。ARM64 解释器可以在电脑上验证生成代码的行为，无法测出某款安卓设备的真实执行时间。

MIPS 选项按所有核心合计的来宾指令计数限速。设为 0 可取消限速。Android 端根据上一次执行用时调节下一批指令数，定期处理输入和显示。**空闲快进** 将空闲时的虚拟时间预算乘以 8 或 32，遇到已启用的定时器中断时仍然唤醒 CPU 处理。它可以缩短等待 DHCP 之类的超时，但不会加速持续执行的计算，实际耗时比例也受负载影响。

长模式的 `REP MOVS` 和 `REP STOS` 可以按块复制或填充。每批最多 256 个元素，仅在向前访问、源和目标不重叠、每个区间都在单个 RAM 页内时合并。设备内存、跨页和重叠区间保留逐个元素的行为。测试会比较内存、计数器、标志、下一指令位置以及批次边界。

## 启动方式

[介质扫描器](../engine/media.cpp) 返回一组可选入口，包括适用的内核、匹配的 initrd、架构、根分区及 BIOS 入口。自动模式用第一项，手动模式保存入口 ID。ID 由卷和 inode、ISO 内的位置或引导目录项生成，不把用户显示名当作路径。启动时重读介质，原条目不存在时给出错误。休眠记录还会检查已选 ID 和根分区。

- **传统 BIOS** 会装载第一个启动扇区或 El Torito 的默认 x86 项。带有启动签名并不保证后续需要的硬件或指令已经实现。
- **x86 Linux** 读取 `HdrS` 和 `xloadflags`，根据内核选择 32 位入口或长模式入口。64 位初始页表按 GiB 覆盖已配置内存，初始内存盘的放置受 `initrd_addr_max` 约束。处理器、时钟和 PCI 选项见 [bootLinux](../engine/firmware.cpp)。
- **ARM64 Linux** 支持原始 Image、[gzip](https://www.rfc-editor.org/rfc/rfc1952) 格式的 Image.gz 和部分 EFI zboot 封装的 gzip 内核。直接压缩的内核用前 1 KiB 输入试解出 64 字节的头部，启动时校验完整流的长度和 CRC32。解压上限为 128 MiB。引擎按 [ARM64 启动协议](https://www.kernel.org/doc/html/latest/arch/arm64/booting.html) 放置内核、[设备树](https://devicetree-specification.readthedocs.io/en/stable/flattened-format.html) 和初始内存盘，从 EL1 直接跳入内核。此路径不会执行 EFI 引导程序。
- **Android-x86** 检查 ISO 根目录的 `kernel`、`initrd.img`、`ramdisk.img` 和 `system.sfs` 或 `system.img`。长模式支持平坦的 32 位兼容代码段，在中断、系统调用和返回时切换解码模式。为缓解软件解释时来宾服务超时，64 位 Android-x86 在首次进入用户态后每 64 条指令推进一个虚拟时钟计数。空闲跳时独立于这个比例，来宾时间与宿主时间不一定同步。
- **ISO** 会检查根目录和常见启动目录中的内核及配套文件。Alpine virt/standard 可使用 Live 预设。匹配 Debian 安装器内核和 `initrd.gz` 时采用文本前端。Linux 驱动就绪后，ISO 通常作为只读 `/dev/vda`，可选目标盘为 `/dev/vdb`。
- **多架构** 在已知目录中最多检查 32 个目录和 128 个候选文件，保留最多 24 个内核。按内核头区分 x86、x86-64 与 ARM64。ISO 默认优先选 x86-64、ARM64、x86，同架构优先选择有配套 initrd 的内核。引导脚本、菜单和卷标不会作为命令执行。
- **Ubuntu Desktop** 需要 Casper 内核、初始内存盘、带 SquashFS 标识的文件系统和包清单中的 Ubuntu 桌面包与 GNOME Shell。仅有 Casper 结构时使用通用 Live 预设。x86-64 在 Casper 和独立启动分区场景每 16 条指令推进一次虚拟时钟计数，给初始化和设备枚举留出执行时间。
- **兼容性提示** 使用 [PE 机器类型](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format) 和 [UEFI 启动路径](https://uefi.org/specs/UEFI/2.10/03_Boot_Manager.html) 识别部分 EFI 介质。ISO 9660 介质检查 Windows 启动管理器和 `sources/boot.wim`。对 UDF 桥接盘只核验卷识别序列、El Torito 引导目录和 Windows 装载程序特征，没有完整 UDF 文件系统驱动。对手机 OTA 只检查有限头部、首个未压缩的元数据条目及 CRC，不会解包或刷写。
- **已安装系统** 会从普通 ext2/3/4 布局的根目录或 `/boot` 查找内核及配套 initrd。支持传统间接块和部分 extent 布局，不跟随符号链接。优先使用较新的版本。如果另一个卷的 `/etc/fstab` 能明确匹配自身和独立的启动卷，默认将其用作根分区。无法唯一匹配时保留内核所在卷，可在手动模式下改选。
- **目标盘重启** 优先检查合并了磁盘改动的目标盘。找到兼容内核就作为 `/dev/vda` 直接启动，否则尝试 BIOS 路径。创建空白盘只提供空间，安装和分区需要由来宾完成。
- **独立 bzImage 或 Image** 可在创建后通过高级参数挂载外部 initrd。自定义模式替换发行版附加参数，保留引擎设置的基础参数。导入器不会从镜像里的引导配置执行宿主命令。

目前不解析加密卷、LVM、分离的 QCOW2 backing 文件、扩展 L2 表和 Zstandard 压缩簇。没有完整的 UEFI 或 PC 芯片组实现。尚未实现的指令、设备或驱动组合可能导致启动停止或卡在等待设备的阶段。请勿用实验性解释器处理不可信输入。

## 数据生命周期

应用私有的 `noBackupFilesDir/machines/<id>/` 下，每台虚拟机拥有独立目录。导入时使用随机 ID，文件提供方给出的名称只用作显示名。

| 文件 | 含义 |
| --- | --- |
| `machine.json` | 通过 AtomicFile 保存的配置 |
| `sleep.lyr`、`sleep.tmp` | 单次恢复记录及写入中的临时文件 |
| `base`、`system.delta` | 只读镜像副本和可写介质的改动 |
| `target.raw` | 0.6 起创建的空白硬盘，最大 64 GiB，直接读写独立的稀疏文件 |
| `target`、`target.delta` | 0.5 及更早版本创建的空白硬盘和差分文件，继续按原格式读写 |
| `initrd` | 可选的外部初始内存盘 |
| `lab/serial64/base`（相对于 machines） | 随 APK 更新的内置 x86-64 演示 |
| `lab/serialArm/base`（相对于 machines） | 随 APK 更新的 ARM64 演示 |
| `lab/graphics/base`（相对于 machines） | 启动 3D 演示时从 APK 准备的测试来宾 |

差分盘有 16 字节文件头，记录 `LYRD`、版本和基础盘长度。每条记录保存 4 KiB 的数据及 8 字节页号和校验字段。首次写入时从基础盘复制整页，后续读取优先查差分盘。每个差分盘最多包含 1,048,576 个不同页。文件头与页索引会在打开时检查，数据页没有完整的崩溃恢复日志。避免在来宾写盘时强制退出。

只有应用新建的 `target.raw` 使用直接写入。来宾写到第一扇区的内容不会当作 QCOW2 头重新解析。磁盘容量用 64 位偏移，写入前按整笔请求检查范围。休眠会同步新盘并记录其长度和修改时间。

应用会为导入预留 128 MiB 可用空间。稀疏盘的逻辑容量可以大于设备当前剩余空间。写盘时仍需要足够的实际空间。磁盘配置和内核参数属于本地数据，不会自动同步。

### 休眠记录

ARM64 使用 v6 休眠格式，每颗虚拟 CPU 分别保存寄存器、定时器、GIC、待处理的核间中断、在线与等待状态、独占访问记录。恢复时校验核心数、显卡和磁盘配置。应用额外核对附加卷的路径、大小、修改时间以及写入层的元数据。单核仍能读取兼容的 v3、v4 记录。旧实验版的多核记录缺少副核状态，恢复时会拒绝加载，原记录保留。

普通单核 x86 保留 v2，兼容 v1 的 PS/2 输入。x86 多核、组合磁盘或 VirtIO 2D 使用 v5。3D 模式暂不支持休眠。

运行菜单触发休眠时，虚拟机线程处理待发按键、同步差分盘，按实际写入量为存储保留 128 MiB 空间。文件先写到临时路径，同步成功后才在原目录重命名。保存失败时虚拟机仍可继续运行。应用启动时忽略并清理未发布的临时文件。

文件头包含版本、配置和本机磁盘信息的 SHA-256 摘要。摘要使用虚拟机 ID、启动配置、应用私有磁盘的长度和修改时间，不是整盘内容的密码学认证。CPU、时钟和设备逐字段保存，文件末尾有 CRC32C。每 64 个内存页用一个位图，仅保存非全零页。不会写入宿主指针、文件句柄、地址转换或解码缓存。

恢复时在新建且未运行的实例中重新打开磁盘。配置、设备、记录长度或校验失败都会中止恢复，原记录仍在。校验成功并即将继续执行时删除记录，防止后续把旧内存与已修改的硬盘组合。文件仅供本机应用内部使用，没有导入或跨设备迁移入口。记录可能包含来宾内存中的敏感信息，不应分享。

## 参考规范

实现依据 [Intel 架构手册](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html)、[Arm 架构手册](https://developer.arm.com/documentation/ddi0487/latest/)、[Linux x86 启动协议](https://docs.kernel.org/arch/x86/boot.html)、[VIRTIO](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)、[QCOW2 磁盘格式](https://www.qemu.org/docs/master/interop/qcow2.html)、[RFC 1951](https://www.rfc-editor.org/rfc/rfc1951)、[GPT](https://uefi.org/specs/UEFI/2.10/05_GUID_Partition_Table_Format.html) 和 [ext4 磁盘布局](https://docs.kernel.org/filesystems/ext4/)。Debian 的文本安装选项见 [amd64 手册](https://www.debian.org/releases/stable/amd64/ch05s03.en.html) 和 [arm64 手册](https://www.debian.org/releases/stable/arm64/ch05s03.en.html)。
