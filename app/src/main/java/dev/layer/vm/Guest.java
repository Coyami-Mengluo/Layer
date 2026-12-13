package dev.layer.vm;

import android.util.AtomicFile;
import java.io.*;
import java.util.*;
import org.json.*;

final class Guest {
    static final int FLOPPY = 1, HARD = 2, CD = 3, LINUX = 4;
    final File dir;
    final String id;
    String name, format, kindText, params;
    long size, added;
    static final int MAX_MEMORY = 3072, MAX_DISK = 65536, MAX_MIPS = 1000;
    int kind, ram, blank, bits, maxMips;
    int idleScale = 1;
    boolean fromDisk, fullScreen, externalInitrd, alpine, debianInstaller;
    boolean lab64, androidX86, arm64;
    // These values are shared with Boot::Target in media.h.
    static final int I386 = 1, AMD64 = 2, ARM64 = 4;
    int architectures, debianTargets, androidTargets;
    static final int SERIAL = 0, BOTH = 1, SCREEN = 2;
    int output, screenWidth = 800, screenHeight = 600;
    int columns = Terminal.DEFAULT_COLS;
    static final String SHELL = "rdinit=/bin/sh";
    int rootPartition = -1;
    static final String ALPINE_BOOT = "modules=loop,squashfs,virtio_blk,isofs usbdelay=1";
    static final String ARM_ALPINE_BOOT =
            "modules=loop,squashfs,virtio_mmio,virtio_blk,virtio_input,isofs usbdelay=1";
    static final String DEBIAN_BOOT = "DEBIAN_FRONTEND=text TERM=vt102 fb=false";
    static final String ANDROID_BOOT = "root=/dev/ram0 SRC= DATA= nomodeset";

    Guest(File folder) {
        dir = folder;
        id = folder.getName();
    }

    boolean lab() {
        return id.equals("lab");
    }

    boolean linux() {
        return kind == LINUX;
    }

    boolean canTarget() {
        return kind == FLOPPY || kind == CD || kind == LINUX;
    }

    File targetFile() {
        File raw = new File(dir, "target.raw");
        return raw.isFile() ? raw : new File(dir, "target");
    }

    boolean installedDisk() {
        return targetFile().isFile();
    }

    boolean hasInitrd() {
        return new File(dir, "initrd").isFile();
    }

    boolean bootable() {
        return kind >= FLOPPY && kind <= LINUX;
    }

    boolean direct() {
        return lab64 || (linux() && !fromDisk);
    }

    File bootFolder() {
        return lab64 ? new File(dir, arm64 ? "serialArm" : "serial64") : dir;
    }

    File stateFile() {
        return new File(dir, "sleep.lyr");
    }

    boolean sleeping() {
        return stateFile().isFile();
    }

    String mediumSize() {
        return lab64 ? bytes(new File(bootFolder(), "base").length()) : bytes(size);
    }

    int target() {
        return !linux() || lab() ? 0 : arm64 ? ARM64 : bits == 64 ? AMD64 : I386;
    }

    boolean multiple() {
        return linux() && !lab() && Integer.bitCount(architectures) > 1;
    }

    void select(int target) {
        if (!multiple())
            return;
        if (Integer.bitCount(target) != 1 || (architectures & target) == 0)
            throw new IllegalArgumentException("镜像中没有对应的内核");
        arm64 = target == ARM64;
        bits = target == I386 ? 32 : 64;
        androidX86 = (androidTargets & target) != 0;
        debianInstaller = (debianTargets & target) != 0;
    }

    String normalBoot() {
        return normalBoot(target());
    }

    String normalBoot(int target) {
        if (rootPartition >= 0)
            return "root=/dev/vda" + (rootPartition == 0 ? "" : Integer.toString(rootPartition))
                    + " rw rootwait";
        boolean android = multiple() ? (androidTargets & target) != 0 : androidX86;
        boolean installer = multiple() ? (debianTargets & target) != 0 : debianInstaller;
        return android      ? ANDROID_BOOT + " DEBUG=1"
                : installer ? DEBIAN_BOOT
                : alpine    ? (target == ARM64 ? ARM_ALPINE_BOOT : ALPINE_BOOT)
                            : "";
    }

    String alternateBoot() {
        return androidX86 ? ANDROID_BOOT : SHELL;
    }

    boolean hasDisplay() {
        return linux() && !lab() && !fromDisk && output != SERIAL;
    }

    static boolean validDisplay(int width, int height) {
        return width >= 320 && width <= 1920 && height >= 200 && height <= 1920
                && width * height <= 1920 * 1200;
    }

    String systemLabel() {
        if (lab())
            return arm64 ? "内置演示 · ARM64" : lab64 ? "内置演示 · x86-64" : "内置演示 · 16 位";
        if (!linux())
            return kindText;
        String name = androidX86  ? "Android-x86"
                : debianInstaller ? "Debian 安装器"
                : alpine          ? "Alpine"
                                  : "Linux";
        return name + " · " + (arm64 ? "ARM64" : bits + " 位");
    }

    int bootMode() {
        return params.equals(normalBoot()) ? 0 : params.equals(alternateBoot()) ? 1 : 2;
    }

    String arch() {
        if (lab64)
            return arm64 ? "ARM64" : "x86-64";
        if (fromDisk)
            return "虚拟硬盘";
        if (arm64)
            return "ARM64";
        return direct() ? bits == 64 ? "x86-64" : "x86 · 32 位" : "x86 · BIOS";
    }

    int minRam() {
        return linux() || lab64 ? 64 : 4;
    }

    String summary() {
        return arch() + "   ·   " + ram + " MiB   ·   "
                + (lab()                   ? "演示"
                                : fromDisk ? blank + " MiB"
                                           : format);
    }

    static String clean(String s) {
        String v = s == null ? "" : s.replaceAll("[\\p{Cc}\\p{Cf}/\\\\]", "").trim();
        if (v.codePointCount(0, v.length()) > 44)
            v = v.substring(0, v.offsetByCodePoints(0, 44));
        return v.isEmpty() ? "新虚拟机" : v;
    }

    static Guest examine(File folder, String label) throws IOException {
        Guest vm = new Guest(folder);
        String[] data = Core.inspect(new File(folder, "base").getPath()).split("\n");
        if (data.length != 10)
            throw new IOException("无法识别镜像");
        vm.kind = Integer.parseInt(data[0]);
        vm.format = data[1];
        vm.kindText = data[2];
        vm.size = Long.parseLong(data[3]);
        vm.bits = Integer.parseInt(data[4]);
        vm.arm64 = Integer.parseInt(data[6]) == ARM64;
        vm.architectures = Integer.parseInt(data[7]);
        vm.debianTargets = Integer.parseInt(data[8]);
        vm.androidTargets = Integer.parseInt(data[9]);
        vm.name = clean(label.replaceFirst("(?i)\\.(img|ima|raw|bin|qcow2?|iso|vhd|disk|flp)$", ""));
        vm.added = System.currentTimeMillis();
        vm.alpine = "alpine".equals(data[5]);
        vm.debianInstaller = "debian-installer".equals(data[5]);
        vm.androidX86 = "android-x86".equals(data[5]);
        if (vm.androidX86) {
            vm.output = BOTH;
            vm.screenWidth = 640;
            vm.screenHeight = 480;
        }
        if (data[5].startsWith("root:"))
            vm.rootPartition = Integer.parseInt(data[5].substring(5));
        vm.ram = vm.androidX86       ? 1024
                : vm.debianInstaller ? 1024
                : vm.linux()         ? (vm.bits == 64 ? 384 : 256)
                : vm.kind == FLOPPY  ? 16
                                     : 64;
        vm.blank = 0;
        vm.params = vm.normalBoot();
        return vm;
    }

    private AtomicFile meta() {
        return new AtomicFile(new File(dir, "machine.json"));
    }

    void save() throws IOException {
        if (sleeping())
            throw new IOException("请先恢复或放弃休眠");
        if (!bootable())
            throw new IOException("启动格式不支持");
        if (ram < minRam() || ram > MAX_MEMORY)
            throw new IOException("内存范围为 " + minRam() + "–" + MAX_MEMORY + " MiB");
        if (blank < 0 || blank > MAX_DISK || (!canTarget() && blank != 0))
            throw new IOException("硬盘范围为 0–" + MAX_DISK + " MiB");
        if (idleScale != 1 && idleScale != 8 && idleScale != 32)
            throw new IOException("无效的空闲快进速度");
        if (maxMips < 0 || maxMips > MAX_MIPS)
            throw new IOException("限速范围为 0–" + MAX_MIPS + " MIPS");
        if (!Terminal.validColumns(columns))
            throw new IOException("串口列数无效");
        if (output < SERIAL || output > SCREEN || !validDisplay(screenWidth, screenHeight))
            throw new IOException("分辨率上限为 1920 × 1200，支持竖屏");
        if (params.getBytes(java.nio.charset.StandardCharsets.UTF_8).length > 1600
                || params.indexOf(0) >= 0)
            throw new IOException("启动参数过长");
        name = clean(name);
        if (canTarget() && blank != 0 && !installedDisk()) {
            try (RandomAccessFile f = new RandomAccessFile(new File(dir, "target.tmp"), "rw")) {
                f.setLength(0);
                f.setLength(((long) blank) << 20);
                f.getFD().sync();
            }
            if (!new File(dir, "target.tmp").renameTo(new File(dir, "target.raw")))
                throw new IOException("无法新建磁盘");
        }
        if (!installedDisk())
            fromDisk = false;
        else
            blank = (int) (targetFile().length() >> 20);
        AtomicFile file = meta();
        FileOutputStream out = file.startWrite();
        try {
            String text = new JSONObject()
                                  .put("title", name)
                                  .put("format", format)
                                  .put("type", kind)
                                  .put("detail", kindText)
                                  .put("bytes", size)
                                  .put("added", added)
                                  .put("memory", ram)
                                  .put("bits", bits)
                                  .put("architectures", architectures)
                                  .put("debianTargets", debianTargets)
                                  .put("androidTargets", androidTargets)
                                  .put("arm64", arm64)
                                  .put("lab64", lab64)
                                  .put("alpine", alpine)
                                  .put("debianInstaller", debianInstaller)
                                  .put("androidX86", androidX86)
                                  .put("output", output)
                                  .put("columns", columns)
                                  .put("screenWidth", screenWidth)
                                  .put("screenHeight", screenHeight)
                                  .put("maxMips", maxMips)
                                  .put("idleScale", idleScale)
                                  .put("fullScreen", fullScreen)
                                  .put("externalInitrd", externalInitrd)
                                  .put("rootPartition", rootPartition)
                                  .put("target", blank)
                                  .put("bootDisk", fromDisk)
                                  .put("params", params)
                                  .toString();
            out.write(text.getBytes("UTF-8"));
            file.finishWrite(out);
        } catch (Exception e) {
            file.failWrite(out);
            throw new IOException("未能保存配置", e);
        }
    }

    static Guest load(File folder) throws IOException {
        Guest vm = new Guest(folder);
        try {
            JSONObject j = new JSONObject(new String(vm.meta().readFully(), "UTF-8"));
            vm.name = clean(j.getString("title"));
            vm.format = j.getString("format");
            vm.kind = j.getInt("type");
            vm.kindText = j.getString("detail");
            vm.size = j.getLong("bytes");
            vm.added = j.getLong("added");
            vm.ram = j.getInt("memory");
            vm.blank = j.optInt("target");
            vm.bits = j.optInt("bits", vm.linux() ? 32 : 16);
            vm.architectures = j.optInt("architectures");
            vm.androidTargets = j.optInt("androidTargets");
            vm.debianTargets = j.optInt("debianTargets");
            vm.arm64 = j.optBoolean("arm64");
            vm.lab64 = vm.lab() && j.optBoolean("lab64");
            vm.alpine = j.optBoolean("alpine");
            vm.rootPartition = j.optInt("rootPartition", -1);
            vm.debianInstaller = j.optBoolean("debianInstaller");
            vm.androidX86 = j.optBoolean("androidX86");
            vm.output = j.optInt("output", SERIAL);
            vm.columns = j.optInt("columns", Terminal.DEFAULT_COLS);
            if (!Terminal.validColumns(vm.columns))
                throw new IOException("串口列数无效");
            vm.screenWidth = j.optInt("screenWidth", 800);
            vm.screenHeight = j.optInt("screenHeight", 600);
            if (!validDisplay(vm.screenWidth, vm.screenHeight) || vm.output < SERIAL || vm.output > SCREEN)
                throw new IOException("无效的显示设置");
            vm.params = j.optString("params", "");
            // 0.1 stored BIOS vs kernel but not the CPU mode or root partition.
            // Re-probe older disks without discarding custom settings.
            if ((!j.has("bits") && vm.kind != FLOPPY)
                    || (!j.has("architectures") && vm.linux() && vm.rootPartition < 0 && !vm.lab())) {
                Guest detected = examine(folder, vm.name);
                if (detected.linux()) {
                    if (!vm.linux()) {
                        vm.ram = Math.max(vm.ram, detected.ram);
                        if (vm.params.isEmpty())
                            vm.params = detected.normalBoot();
                    }
                    vm.kind = detected.kind;
                    vm.kindText = detected.kindText;
                    int previous = vm.target();
                    vm.architectures = detected.architectures;
                    vm.debianTargets = detected.debianTargets;
                    vm.androidTargets = detected.androidTargets;
                    vm.arm64 = detected.arm64;
                    vm.bits = detected.bits;
                    vm.alpine = detected.alpine;
                    vm.debianInstaller = detected.debianInstaller;
                    vm.androidX86 = detected.androidX86;
                    // Old metadata stores only the previously selected word size.
                    if (j.has("bits") && (previous & vm.architectures) != 0)
                        vm.select(previous);
                    if (vm.androidX86 && !j.has("androidX86") && vm.params.isEmpty()) {
                        vm.params = vm.normalBoot();
                        vm.output = BOTH;
                    }
                    vm.rootPartition = detected.rootPartition;
                }
            }
            vm.maxMips = j.optInt("maxMips", 0);
            int scale = j.optInt("idleScale", 1);
            vm.idleScale = scale == 8 || scale == 32 ? scale : 1;
            vm.fullScreen = j.optBoolean("fullScreen");
            vm.externalInitrd = j.optBoolean("externalInitrd", vm.hasInitrd());
            if (vm.installedDisk())
                vm.blank = (int) (vm.targetFile().length() >> 20);
            vm.fromDisk = j.optBoolean("bootDisk") && vm.installedDisk();
            if (!new File(folder, "base").isFile() || !vm.bootable())
                throw new IOException("镜像缺失");
            return vm;
        } catch (JSONException e) {
            throw new IOException("配置不完整", e);
        }
    }

    static String bytes(long bytes) {
        if (bytes >= 1073741824L)
            return String.format(Locale.ROOT, "%.2f GiB", bytes / 1073741824.0);
        if (bytes >= 1048576)
            return String.format(Locale.ROOT, "%.1f MiB", bytes / 1048576.0);
        return ((bytes + 1023) / 1024) + " KiB";
    }
}
