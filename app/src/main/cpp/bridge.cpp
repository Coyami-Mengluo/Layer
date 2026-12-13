#include "vm.h"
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
    std::unique_ptr<Disk> destination;
    Machine vm;

    explicit Session(const std::string& dir, int memory, bool fromHard, bool externalInitrd,
                     const std::string& cmd)
        : base(dir + "/base"), config(inspect(base)),
          disk(base, (config.kind == Boot::Hard || config.kind == Boot::Floppy || config.diskLinux())
                             ? dir + "/system.delta"
                             : ""),
          vm(memory) {
        auto fileExists = [&](const std::string& p) {
            FILE* f = std::fopen(p.c_str(), "rb");
            if (f)
                std::fclose(f);
            return f != nullptr;
        };
        if (fileExists(dir + "/target")) {
            blank = std::make_unique<Image>(dir + "/target");
            destination = std::make_unique<Disk>(*blank, dir + "/target.delta");
        }
        if (config.kind == Boot::Kernel && externalInitrd)
            rd = std::make_unique<Image>(dir + "/initrd");
        vm.cooperative = true;
        vm.boot(base, disk, config, destination.get(), fromHard, cmd, rd.get());
    }
};

Session& handle(jlong key) {
    return *reinterpret_cast<Session*>(key);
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
JNIEXPORT jstring JNICALL Java_dev_layer_vm_Core_inspect(JNIEnv* e, jclass, jstring filename) {
    try {
        Image img(utf(e, filename));
        auto b = inspect(img);
        return e->NewStringUTF(b.description().c_str());
    } catch (const std::exception& x) {
        fail(e, x.what());
        return nullptr;
    }
}

JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_open(JNIEnv* e, jclass, jstring dir, jint memory,
                                                    jboolean hard, jboolean externalInitrd, jstring cmd) {
    try {
        return reinterpret_cast<jlong>(
                new Session(utf(e, dir), memory, hard, externalInitrd, utf(e, cmd)));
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

JNIEXPORT jint JNICALL Java_dev_layer_vm_Core_run(JNIEnv* e, jclass, jlong key, jint count) {
    try {
        auto& v = handle(key).vm;
        v.idleTicks = 0;
        v.run(unsigned(std::clamp<int>(count, 0, 500000)));
        if (!v.error.empty())
            throw Error(v.error);
        return v.stopped ? (v.reboot ? 3 : 2) : v.waiting || v.halted ? 1 : 0;
    } catch (const std::exception& x) {
        fail(e, x.what());
        return 2;
    }
}

JNIEXPORT void JNICALL Java_dev_layer_vm_Core_key(JNIEnv* e, jclass, jlong key, jint scan, jint ch,
                                                  jboolean down) {
    try {
        handle(key).vm.key(scan, ch, down);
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

JNIEXPORT jlong JNICALL Java_dev_layer_vm_Core_count(JNIEnv*, jclass, jlong key) {
    return jlong(handle(key).vm.steps);
}
}
