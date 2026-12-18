#include "vm.h"
#include <android/native_window_jni.h>
#include <climits>
#include <jni.h>
#include <memory>
#ifdef LAYER_PROFILE
#include <android/log.h>
#include <sstream>
#endif
#ifdef LAYER_CPU_PROFILE
#include <thread>
#endif

using namespace layer;

namespace {
std::string utf(JNIEnv* env, jstring s) {
    if (!s)
        return {};
    auto chars = env->GetStringUTFChars(s, nullptr);
    if (!chars)
        throw Error("读取路径失败");
    std::string text(chars);
    env->ReleaseStringUTFChars(s, chars);
    return text;
}

void fail(JNIEnv* env, const char* msg) {
    if (!env->ExceptionCheck())
        env->ThrowNew(env->FindClass("java/io/IOException"), msg);
}

#ifdef LAYER_PROFILE
// One monotonic interval per record. No guest addresses, paths, input
// contents or pixel data. Read lane counters only between calls to run().
#ifdef LAYER_CPU_PROFILE
// A randomized wall-time observer avoids two clocks around each 5-op
// block. A parked thread, GPU wait or scheduler preemption can contribute
// to the phase sampled; this is not hardware cycle accounting.
struct CpuObserver {
    profile::CpuMeter meter;
    std::array<std::atomic<u64>,profile::PhaseCount> samples{};
    std::atomic<bool> stop{false};
    std::thread observer;
    ~CpuObserver(){
        stop.store(true,std::memory_order_relaxed);
        if(observer.joinable())observer.join();
    }
    void begin(Machine& vm){
        vm.meter=nullptr;
        if(!vm.desktopTurns)return;
        if(!observer.joinable())observer=std::thread([this]{
            u32 s=0x472735d;
            while(!stop.load(std::memory_order_relaxed)){
                unsigned stage=meter.phase.load(std::memory_order_relaxed);
                if(stage!=profile::Idle)samples[stage].fetch_add(1,std::memory_order_relaxed);
                s^=s<<13;s^=s>>17;s^=s<<5;
                std::this_thread::sleep_for(std::chrono::microseconds(130+(s&255)));
            }
        });
        vm.meter=&meter;
    }
    void flush(u64 end){
        if(!observer.joinable())return;
        auto& c=meter.count;
        std::ostringstream line;
        line<<"endNs="<<end;
        const char* names[]={"idle","schedule","dispatch","lookup","verify","native","compile",
            "arena","cached","step","walk","flush","unwind","irq","io"};
        static_assert(std::size(names)==profile::PhaseCount);
        for(unsigned i=1;i<profile::PhaseCount;++i)
            line<<" s_"<<names[i]<<"="<<samples[i].exchange(0,std::memory_order_relaxed);
#define FIELD(f) line<<" " #f "="<<c.f
        FIELD(direct);FIELD(cached);FIELD(slow);FIELD(prefix);FIELD(calls);
        FIELD(attempts);FIELD(cold);FIELD(refused);FIELD(rejects);FIELD(expired);FIELD(seals);
        FIELD(verified);FIELD(changed);FIELD(pages);FIELD(fetchMiss);FIELD(walks);FIELD(flushes);
        FIELD(cr3);FIELD(faults);FIELD(throwNs);FIELD(irq);FIELD(io);FIELD(cacheDecode);
#undef FIELD
        for(unsigned i=0;i<8;++i)line<<" exit"<<i<<"="<<c.guards[i];
        unsigned chunks=0;
        for(unsigned i=0;i<c.ops.size();){
            std::ostringstream ops;
            unsigned used=0;
            ops<<"endNs="<<end<<" part="<<chunks;
            for(;i<c.ops.size() && used<120;++i)if(c.ops[i]){
                ops<<" o"<<i<<"="<<c.ops[i];++used;
            }
            if(used){++chunks;__android_log_write(ANDROID_LOG_INFO,"LayerOps",ops.str().c_str());}
        }
        line<<" parts="<<chunks;
        __android_log_write(ANDROID_LOG_INFO,"LayerCPU",line.str().c_str());
        c={};
    }
};
#endif
struct PerformanceLog {
#ifdef LAYER_CPU_PROFILE
    CpuObserver cpuObserver;
#endif
    u64 last=0, steps=0, ticks=0, errors=0, requests=0, damage=0;
    u64 calls=0, budget=0, largest=0, atCap=0, runNs=0, worst=0;
    u64 touches=0, idleTicks=0, sleeps=0;
    TranslationStats jit{};
    gfx::Statistics gfxStats{};
    profile::Control previous{};
    void record(Machine& v, unsigned issued, u64 start, bool idle, unsigned moveMs) {
        auto end=profile::now();
        if(!last)last=start;
        ++calls;
        budget+=issued;
        atCap+=issued==480000;
        largest=std::max<u64>(largest,issued);
        runNs+=end-start;
        worst=std::max(worst,end-start);
        idleTicks+=v.idleTicks;
        sleeps+=idle;
        if(end-last<1000000000)return;
        auto& gpu=v.gpu();
        auto cpu=v.collectLanes();
        auto& d=v.dispatchStats;
        auto t=v.translationStats();
        auto g=gpu.renderer()?gpu.renderer()->stats():gfx::Statistics{};
        auto& c=gpu.control;
        auto delta=[](u64 n,u64 prev){return n>=prev?n-prev:n;};
        std::ostringstream out;
        auto add=[&](const char* key,u64 n){out<<key<<'='<<n<<' ';};
        add("endNs",end);add("spanNs",end-last);add("online",v.online());
        add("retired",delta(v.steps,steps));add("ticks",delta(v.ticks,ticks));
        add("idleTicks",idleTicks);add("idle",sleeps);add("touch",touches);
        add("calls",calls);add("budget",budget);add("maxBudget",largest);add("cap",atCap);
        add("runNs",runNs);add("maxRunNs",worst);
        add("jit",delta(t.instructions,jit.instructions));add("blocks",delta(t.entries,jit.entries));
        add("nativeLinks",delta(t.nativeLinks,jit.nativeLinks));add("compiled",delta(t.compiled,jit.compiled));
        add("turnProbes",delta(t.turnProbes,jit.turnProbes));add("turnHits",delta(t.turnHits,jit.turnHits));
        add("crossRuns",delta(t.crossRuns,jit.crossRuns));
        add("parallelBlocks",cpu.parallelBlocks);add("parallelLinks",cpu.parallelLinks);
        add("rounds",d.rounds);add("lanes",d.lanes);add("offered",d.offered);
        add("parallel",d.parallel);add("parallelSteps",d.parallelSteps);add("parallelNs",d.parallelNs);
        add("small",d.small);add("long",d.extended);add("early",d.early);
        add("limited",d.limited);add("timerClip",d.clipped);
        add("serialize",cpu.serialize);add("reserveNs",cpu.waitNs);add("faults",cpu.faults);
        add("checkpoints",cpu.checkpoints);add("parkNs",cpu.parkNs);
        add("requests",delta(gpu.requests(),requests));add("damage",delta(gpu.frameCount(),damage));
        add("graphicsErrors",delta(gpu.errors(),errors));
        add("grouped",delta(c.grouped,previous.grouped));add("groupNs",delta(c.groupNs,previous.groupNs));
        add("fenced",delta(c.fenced,previous.fenced));add("fenceNs",delta(c.fenceNs,previous.fenceNs));
        add("waits",delta(c.waits,previous.waits));add("waitNs",delta(c.waitNs,previous.waitNs));
        add("submits",delta(c.submits,previous.submits));add("transfers",delta(c.transfers,previous.transfers));
        add("flushes",delta(c.flushes,previous.flushes));add("scanout",delta(c.selections,previous.selections));
        add("resizes",delta(c.resizes,previous.resizes));add("width",c.width);add("height",c.height);
        add("draws",delta(g.draws,gfxStats.draws));add("glErrors",delta(g.errors,gfxStats.errors));
        add("readbacks",delta(g.readbacks,gfxStats.readbacks));
        add("readbackBytes",delta(g.readbackBytes,gfxStats.readbackBytes));
        add("queued",delta(g.queued,gfxStats.queued));add("handoffs",delta(g.handoffs,gfxStats.handoffs));
        auto& r=g.render;auto& old=gfxStats.render;
        add("glNs",delta(r.jobNs,old.jobNs));add("asyncNs",delta(r.asyncNs,old.asyncNs));
        add("handoffNs",delta(r.handoffNs,old.handoffNs));
        add("displays",delta(r.displays,old.displays));add("displayNs",delta(r.displayNs,old.displayNs));
        add("fboChanges",delta(r.targetChanges,old.targetChanges));add("fboW",r.w);add("fboH",r.h);
        add("extraTicks",d.extraTicks);
        add("reads3d",delta(r.reads3d,old.reads3d));add("small3d",delta(r.small3d,old.small3d));
        add("readPixels3d",delta(r.readPixels3d,old.readPixels3d));
        add("scanReads",delta(r.scanReads,old.scanReads));add("prefetch",delta(r.prefetched,old.prefetched));
        add("bgra",delta(r.bgra,old.bgra));add("bgrx",delta(r.bgrx,old.bgrx));
        add("rgba",delta(r.rgba,old.rgba));add("rgbx",delta(r.rgbx,old.rgbx));
        add("sameImage",delta(r.sameImage,old.sameImage));
        add("readW",r.readW);add("readH",r.readH);add("sourceW",r.sourceW);add("sourceH",r.sourceH);
        add("boost",v.desktopBoost);add("turns",v.desktopTurns);add("moveMs",moveMs);
        add("fastTurns",v.fastTurns);
        __android_log_write(ANDROID_LOG_INFO,"LayerPerf",out.str().c_str());
#ifdef LAYER_CPU_PROFILE
        cpuObserver.flush(end);
#endif
        last=end;steps=v.steps;ticks=v.ticks;jit=t;gfxStats=g;previous=c;
        errors=gpu.errors();requests=gpu.requests();damage=gpu.frameCount();
        d={};
        calls=budget=largest=atCap=runNs=worst=touches=idleTicks=sleeps=0;
    }
};
#endif

// Every Session belongs to one worker. Pausing and input are messages to that
// worker; the UI never retains a pointer to RAM, disks, or the interpreter.
struct Session {
    Image base;
    Boot config;
    Disk disk;
    std::unique_ptr<Image> blank, rd;
    std::vector<std::unique_ptr<Image>> volImgs;
    std::array<std::unique_ptr<Disk>, 6> vols{};
    std::unique_ptr<File> raw;
    std::unique_ptr<Disk> destination;
    // The EGL surface in vm is destroyed before this native reference.
    std::unique_ptr<ANativeWindow,decltype(&ANativeWindow_release)> window{nullptr,ANativeWindow_release};
    FILE* serialLog = nullptr;
    Machine vm;
#ifdef LAYER_PROFILE
    PerformanceLog log;
#endif
    ~Session() {
        if (!serialLog) return;
        // A pending UI frame can suppress the last Core.frame on reboot.
        // Only bytes not yet drained by Core.frame remain in vm.serial.
        if (!vm.serial.empty())
            std::fwrite(vm.serial.data(), 1, vm.serial.size(), serialLog);
        if (!vm.error.empty())
            std::fprintf(serialLog, "\n[Layer] %s\n", vm.error.c_str());
        std::fclose(serialLog);
    }

    explicit Session(const std::string& dir, int memory, bool fromHard, bool externalInitrd,
                     const std::string& cmd, int width, int height, bool screenFirst, int target,
                     const std::string& entry, int cores, int gpu, bool translate)
        : base(dir + "/base"), config(inspect(base, target, entry)),
          disk(base, (config.kind == Boot::Hard || config.kind == Boot::Floppy || config.diskLinux() || config.openHarmony)
                             ? dir + "/system.delta"
                             : ""),
          vm(memory) {
        auto fileExists = [&](const std::string& p) {
            FILE* f = std::fopen(p.c_str(), "rb");
            if (f)
                std::fclose(f);
            return f != nullptr;
        };
        if (fileExists(dir + "/target.raw")) {
            if (fileExists(dir + "/target") || fileExists(dir + "/target.delta"))
                throw Error("检测到冲突的虚拟硬盘");
            raw = std::make_unique<File>(dir + "/target.raw", "r+b");
            destination = std::make_unique<Disk>(Disk::PrivateBlank{*raw});
        } else if (fileExists(dir + "/target")) {
            blank = std::make_unique<Image>(dir + "/target");
            destination = std::make_unique<Disk>(*blank, dir + "/target.delta");
        }
        if (config.kind == Boot::Kernel && externalInitrd)
            rd = std::make_unique<Image>(dir + "/initrd");
        std::string volDir = dir;
        if (FILE* vf = std::fopen((dir + "/volpath").c_str(), "rb")) {
            char buf[512]{};
            size_t got = std::fread(buf, 1, sizeof(buf) - 1, vf);
            std::fclose(vf);
            while (got && (buf[got - 1] == '\n' || buf[got - 1] == '\r' || buf[got - 1] == ' '))
                --got;
            std::string p(buf, got);
            if (!p.empty() && p.find("..") == std::string::npos)
                volDir = p;
        }
        bool hasVols = false;
        for (unsigned i = 0; i < 6; ++i) {
            std::string vp = volDir + "/vol" + std::to_string(i);
            // The external Android preset reads a complete graphics tar
            // from vde. Keep explicit numbered disks authoritative.
            if (i == 4 && volDir != dir && !fileExists(vp))
                vp = volDir + "/vol4_gfx.tar";
            if (!fileExists(vp)) continue;
            auto img = std::make_unique<Image>(vp);
            std::string delta = (i == 2 || i == 3) ? (dir + "/vol" + std::to_string(i) + ".delta") : "";
            vols[i] = std::make_unique<Disk>(*img, delta);
            volImgs.push_back(std::move(img));
            hasVols = true;
        }
        if (hasVols)
            vm.attachVolumes(vols);
        if (width || height) {
            vm.display.configure(width, height);
            vm.screenFirst = screenFirst;
        }
        vm.setCores(cores);
        if(gpu<0 || gpu>2)throw Error("虚拟显卡配置无效");
        vm.virtioGpu=gpu!=0;
        vm.graphics3D=gpu==2;
        vm.translateBlocks=translate;
        vm.cooperative = true;
        vm.boot(base, disk, config, destination.get(), fromHard, cmd, rd.get());
        if (volDir != dir && hasVols)
            serialLog = std::fopen((volDir + "/serial.log").c_str(), "wb");
    }
};

Session& handle(jlong key) {
    return *reinterpret_cast<Session*>(key);
}

Bytes fromArray(JNIEnv* env, jbyteArray a) {
    if (!a || env->GetArrayLength(a) > 65536)
        throw Error("无效的休眠信息");
    Bytes out(env->GetArrayLength(a));
    if (!out.empty())
        env->GetByteArrayRegion(a, 0, jsize(out.size()), reinterpret_cast<jbyte*>(out.data()));
    if (env->ExceptionCheck())
        throw Error("无法读取休眠信息");
    return out;
}

jbyteArray bytes(JNIEnv* env, const void* p, size_t length) {
    if (length > INT_MAX)
        return nullptr;
    auto buffer = env->NewByteArray(jsize(length));
    if (buffer && length)
        env->SetByteArrayRegion(buffer, 0, jsize(length), static_cast<const jbyte*>(p));
    return buffer;
}
} // namespace

extern "C" {
JNIEXPORT void JNICALL Java_dev_layer_vm_Core_checkPrefix(JNIEnv* e, jclass, jstring filename) {
    try {
        auto issue = packageIssue(utf(e, filename));
        if (!issue.empty())
            fail(e, issue.c_str());
    } catch (const std::exception& x) {
        fail(e, x.what());
    }
}

JNIEXPORT jstring JNICALL Java_dev_layer_vm_Core_inspect(JNIEnv* e, jclass, jstring filename) {
    try {
        Image img(utf(e, filename));
        return e->NewStringUTF(scan(img).description().c_str());
    } catch (const std::exception& x) {
        fail(e, x.what());
        return nullptr;
    }
}

JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_open(JNIEnv* e, jclass, jstring dir, jint memory,
                                                    jboolean hard, jboolean externalInitrd, jstring cmd,
                                                    jint width, jint height, jboolean screenFirst,
                                                    jint target, jstring entry, jint cores, jint gpu,jboolean translate) {
    try {
        return reinterpret_cast<jlong>(new Session(utf(e, dir), memory, hard, externalInitrd, utf(e, cmd),
                                                   width, height, screenFirst, target, utf(e, entry),cores,gpu,translate));
    } catch (const std::bad_alloc&) {
        fail(e, "内存不足，请选择较小的虚拟内存");
    } catch (const std::exception& x) {
        fail(e, x.what());
    }
    return 0;
}

JNIEXPORT void JNICALL Java_dev_layer_vm_Core_close(JNIEnv*, jclass, jlong key) {
    delete reinterpret_cast<Session*>(key);
}

JNIEXPORT void JNICALL Java_dev_layer_vm_Core_sync(JNIEnv* e, jclass, jlong key) {
    try {
        auto& s = handle(key);
        s.disk.sync();
        for (auto& volume : s.vols)
            if (volume) volume->sync();
        if (s.destination)
            s.destination->sync();
    } catch (const std::exception& x) {
        fail(e, x.what());
    }
}

JNIEXPORT void JNICALL Java_dev_layer_vm_Core_save(JNIEnv* e, jclass, jlong key, jstring path,
                                                   jbyteArray identity, jbyteArray console,
                                                   jlong allowance) {
    try {
        handle(key).vm.saveState(utf(e, path), fromArray(e, identity), fromArray(e, console),
                                 u64(std::max<jlong>(0, allowance)));
    } catch (const std::exception& x) {
        fail(e, x.what());
    }
}

JNIEXPORT jbyteArray JNICALL Java_dev_layer_vm_Core_restore(JNIEnv* e, jclass, jlong key, jstring path,
                                                            jbyteArray identity) {
    try {
        auto data = handle(key).vm.loadState(utf(e, path), fromArray(e, identity));
        return bytes(e, data.data(), data.size());
    } catch (const std::exception& x) {
        fail(e, x.what());
        return nullptr;
    }
}

JNIEXPORT jboolean JNICALL Java_dev_layer_vm_Core_profiling(JNIEnv*, jclass) {
#ifdef LAYER_PROFILE
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_run(JNIEnv* e, jclass, jlong key, jint count, jint speed,
                                                 jint boost, jboolean turns, [[maybe_unused]] jint moveMs,
                                                 jboolean fastTurns) {
    try {
        auto& v = handle(key).vm;
        v.idleTicks = 0;
        v.setIdleScale(unsigned(speed));
        v.desktopBoost=boost==4 || boost==8 ? unsigned(boost) : 0;
        v.desktopTurns=turns;
        v.fastTurns=fastTurns;
        const unsigned budget=unsigned(std::clamp<int>(count, 0, handle(key).config.arm64 ? 4000000 : 500000));
#ifdef LAYER_PROFILE
        const auto start=profile::now();
#endif
#ifdef LAYER_CPU_PROFILE
        handle(key).log.cpuObserver.begin(v);
        {
            LAYER_SCOPE(v.meter,Schedule);
            v.run(budget);
        }
#else
        v.run(budget);
#endif
        if (!v.error.empty())
            throw Error(v.error);
        int status = v.stopped ? (v.reboot ? 3 : 2) : v.waiting || v.halted ? 1 : 0;
#ifdef LAYER_PROFILE
        handle(key).log.record(v,budget,start,status==1,unsigned(moveMs));
#endif
        // Sample after the vCPUs have stopped. No extra JNI call per slice.
        if (v.virtioGpu && handle(key).config.arm64 && v.gpu().frameCount())
            status |= 8; // Core.ARM_SCANOUT
        return status | (v.graphics3D && v.display.dirty() && !v.gpu().cursorOnly() ? 4 : 0);
    } catch (const std::exception& x) {
        fail(e, x.what());
        return 2;
    }
}

JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_idleTicks(JNIEnv*, jclass, jlong key) {
    return jlong(std::min<u64>(handle(key).vm.idleTicks, 19090912));
}

JNIEXPORT void JNICALL Java_dev_layer_vm_Core_key(JNIEnv* e, jclass, jlong key, jint scan, jint ch,
                                                  jboolean down) {
    try {
        auto& v = handle(key).vm;
        if ((scan & 0x1000) && v.display.active()) {
            if (down && (scan & 0x200))
                v.keyboard(42, true);
            if (down && (scan & 0x400))
                v.keyboard(29, true);
            v.keyboard(scan & 0x1ff, down);
            if (!down && (scan & 0x400))
                v.keyboard(29, false);
            if (!down && (scan & 0x200))
                v.keyboard(42, false);
        } else
            v.key(scan, ch, down);
    } catch (const std::exception& x) {
        fail(e, x.what());
    }
}

JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_pointer(JNIEnv*, jclass, jlong key) {
    auto& vm = handle(key).vm;
    return vm.directTouch() ? 3 : int(vm.pointerMode());
}

JNIEXPORT void JNICALL Java_dev_layer_vm_Core_contact(JNIEnv* e, jclass, jlong key, jint event) {
    try {
        auto& vm = handle(key).vm;
        bool relative = event & (1 << 23);
        if (vm.pointerMode() != (relative ? Pointer::Relative : Pointer::Absolute))
            return;
        int bias = relative ? 1024 : 0;
#ifdef LAYER_PROFILE
        ++handle(key).log.touches;
#endif
        vm.contact((event & 2047) - bias, ((u32(event) >> 11) & 2047) - bias, event & (1 << 22));
    } catch (const std::exception& x) {
        fail(e, x.what());
    }
}

JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_display(JNIEnv*, jclass, jlong key) {
    auto& v = handle(key).vm;
    return v.linuxBoot ? 1 : v.videoMode == 0x13 ? 2 : 0;
}

JNIEXPORT jbyteArray JNICALL Java_dev_layer_vm_Core_frame(JNIEnv* e, jclass, jlong key) {
    auto& h = handle(key);
    auto& v = h.vm;
    if (v.linuxBoot) {
        if (v.serial.empty())
            return nullptr;
        if (h.serialLog) {
            std::fwrite(v.serial.data(), 1, v.serial.size(), h.serialLog);
            std::fflush(h.serialLog);
        }
        auto data = bytes(e, v.serial.data(), v.serial.size());
        v.serial.clear();
        return data;
    }
    if (v.videoMode == 0x13) {
        std::array<u8, 64000 + 1024> frame;
        std::memcpy(frame.data(), &v.ram[0xa0000], 64000);
        std::memcpy(&frame[64000], v.palette.data(), 1024);
        return bytes(e, frame.data(), frame.size());
    }
    std::array<u8, 4002> frame;
    std::memcpy(frame.data(), &v.ram[0xb8000], 4000);
    put16(&frame[4000], v.cursorShown ? u16(v.cursor) : 65535);
    return bytes(e, frame.data(), frame.size());
}

// The worker owns the reusable Java array until a draw is queued. Only
// copy changed scanlines. The high half of the return value is the first
// line, and the low half is the exclusive end.
JNIEXPORT jboolean JNICALL Java_dev_layer_vm_Core_window(JNIEnv* e,jclass,jlong key,jobject surface){
    try{
        auto& s=handle(key);
        decltype(s.window) next(surface ? ANativeWindow_fromSurface(e,surface):nullptr,ANativeWindow_release);
        bool active=s.vm.gpu().window(next.get());
        s.window=std::move(next);
        return active && s.window!=nullptr;
    }catch(const std::exception& x){fail(e,x.what());return false;}
}
JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_publish(JNIEnv* e,jclass,jlong key,jobject pointer,
                                                     jboolean refresh){
    try{
        auto* p=pointer?static_cast<u8*>(e->GetDirectBufferAddress(pointer)):nullptr;
        auto n=p?e->GetDirectBufferCapacity(pointer):-1;
        if(n<0)throw Error("无效的共享显示缓冲区");
        return handle(key).vm.gpu().publish(refresh,{p,size_t(n)});
    }catch(const std::exception& x){fail(e,x.what());return -1;}
}
JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_readbacks(JNIEnv*,jclass,jlong key){
    auto* driver=handle(key).vm.gpu().renderer();
    return driver?jlong(driver->stats().readbacks):0;
}
JNIEXPORT jintArray JNICALL Java_dev_layer_vm_Core_performanceThreads(JNIEnv* env,jclass,jlong key){
    jint tids[maxCores+2];
    auto n=handle(key).vm.performanceThreads(tids);
    auto out=env->NewIntArray(n);
    if(out)env->SetIntArrayRegion(out,0,n,tids);
    return out;
}
JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_queued(JNIEnv*,jclass,jlong key){
    auto* driver=handle(key).vm.gpu().renderer();
    return driver?jlong(driver->stats().queued):0;
}
JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_video(JNIEnv* e, jclass, jlong key, jintArray pixels,
                                                    jboolean refresh) {
    auto& session=handle(key);
    if(session.window){
        Java_dev_layer_vm_Core_window(e,nullptr,key,nullptr);
        if(e->ExceptionCheck())return 0;
        refresh=true;
    }
    auto& d = handle(key).vm.display;
    if (!d.active() || !pixels || (!refresh && !d.dirty()))
        return 0;
    if (u32(e->GetArrayLength(pixels)) != d.width() * d.height())
        return 0;
    const u32 top = refresh ? 0 : d.top(), end = refresh ? d.height() : d.bottom();
    auto out = static_cast<jint*>(e->GetPrimitiveArrayCritical(pixels, nullptr));
    if (!out)
        return 0;
    const u8* src = d.bytes();
    for (u32 i = top * d.width(); i < end * d.width(); ++i)
        out[i] = jint(le32(src + 4 * i) | 0xff000000U);
    e->ReleasePrimitiveArrayCritical(pixels, out, 0);
    d.clean();
    return jint((top << 16) | end);
}

// A direct buffer decouples Surface recreation and GL uploads from the guest.
// Keep BGRX intact. The presentation shader performs the channel swizzle.
JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_stage(JNIEnv* e, jclass, jlong key, jobject pixels,
                                                    jboolean refresh) {
    auto& d=handle(key).vm.display;
    if(!d.active() || (!refresh && !d.dirty()))return 0;
    if(!pixels)return -1;
    auto* out=static_cast<u8*>(e->GetDirectBufferAddress(pixels));
    return jlong(d.stage(out,size_t(e->GetDirectBufferCapacity(pixels)),refresh));
}

JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_online(JNIEnv*, jclass, jlong key){
    return jint(handle(key).vm.online());
}
JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_draws(JNIEnv*,jclass,jlong key){
    auto* driver=handle(key).vm.gpu().renderer();
    return driver?jlong(driver->stats().draws):0;
}
JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_graphicsErrors(JNIEnv*,jclass,jlong key){
    return jlong(handle(key).vm.gpu().errors());
}
JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_translated(JNIEnv*,jclass,jlong key){
    const auto stats=handle(key).vm.translationStats();
    return stats.unavailable?-1:jlong(stats.instructions);
}

JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_count(JNIEnv*, jclass, jlong key) {
    return jlong(handle(key).vm.steps);
}
JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_ticks(JNIEnv*, jclass, jlong key) {
    return jlong(handle(key).vm.ticks);
}
JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_touchIndex(JNIEnv*, jclass, jlong key) {
    return handle(key).vm.touchIndex();
}
}
