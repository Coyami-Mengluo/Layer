#include "vm.h"
#include <android/native_window_jni.h>
#include <climits>
#include <jni.h>
#include <memory>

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

// Every Session belongs to one worker. Pausing and input are messages to that
// worker; the UI never retains a pointer to RAM, disks, or the interpreter.
struct Session {
    Image base;
    Boot config;
    Disk disk;
    std::unique_ptr<Image> blank, rd;
    std::unique_ptr<File> raw;
    std::unique_ptr<Disk> destination;
    // The EGL surface in vm is destroyed before this native reference.
    std::unique_ptr<ANativeWindow,decltype(&ANativeWindow_release)> window{nullptr,ANativeWindow_release};
    Machine vm;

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

JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_run(JNIEnv* e, jclass, jlong key, jint count, jint speed) {
    try {
        auto& v = handle(key).vm;
        v.idleTicks = 0;
        v.setIdleScale(unsigned(speed));
        v.run(unsigned(std::clamp<int>(count, 0, 500000)));
        if (!v.error.empty())
            throw Error(v.error);
        int status = v.stopped ? (v.reboot ? 3 : 2) : v.waiting || v.halted ? 1 : 0;
        // Sample after the vCPUs have stopped. No extra JNI call per slice.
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
    auto& v = handle(key).vm;
    if (v.linuxBoot) {
        if (v.serial.empty())
            return nullptr;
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
