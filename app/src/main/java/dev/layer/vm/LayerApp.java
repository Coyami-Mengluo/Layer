package dev.layer.vm;

import android.app.Application;
import android.app.ActivityManager;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.provider.OpenableColumns;
import java.io.*;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Files from the document picker are never opened for writes. Each machine is a
 * private directory, named by Layer rather than by the document provider.
 */
public final class LayerApp extends Application {
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    final Handler main = new Handler(Looper.getMainLooper());
    final ArrayList<Guest> machines = new ArrayList<>();
    final AtomicBoolean cancelled = new AtomicBoolean();
    volatile long done, total;
    boolean busy = true, loading = true;
    Guest staged;
    String problem, notice;
    private File root, inbox;
    Runnable listener;

    CpuPlan cpuPlan() {
        ActivityManager manager = getSystemService(ActivityManager.class);
        ActivityManager.MemoryInfo info = new ActivityManager.MemoryInfo();
        manager.getMemoryInfo(info);
        return new CpuPlan(Runtime.getRuntime().availableProcessors(), info.totalMem >> 20,
                manager.isLowRamDevice());
    }

    boolean supports3d() {
        return getSystemService(ActivityManager.class).getDeviceConfigurationInfo().reqGlEsVersion
                >= 0x30000;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        root = new File(getNoBackupFilesDir(), "machines");
        inbox = new File(getNoBackupFilesDir(), "inbox");
        worker.execute(() -> {
            ArrayList<Guest> list = new ArrayList<>();
            String error = null;
            try {
                ensure(root);
                ensure(inbox);
                inboxUsb();
                File[] old = inbox.listFiles();
                if (old != null)
                    for (File f : old)
                        erase(inbox, f);
                File lab = new File(root, "lab");
                // Only refresh a private demo file when it has no active checkpoint.
                for (String variant : new String[] {"serial64", "serialArm"}) {
                    String asset = variant.equals("serial64") ? "lab64.bin" : "labarm.bin";
                    File serial = new File(lab, variant);
                    ensure(serial);
                    if (!new File(lab, "sleep.lyr").isFile() || !new File(serial, "base").isFile()) {
                        File pending = new File(serial, "base.tmp");
                        try (InputStream stream = getAssets().open(asset);
                                FileOutputStream out = new FileOutputStream(pending)) {
                            byte[] data = new byte[4096];
                            int n;
                            while ((n = stream.read(data)) > 0)
                                out.write(data, 0, n);
                        }
                        if (!pending.renameTo(new File(serial, "base")))
                            throw new IOException("无法更新演示程序");
                    }
                }
                if (!new File(lab, "machine.json").isFile()) {
                    ensure(lab);
                    try (InputStream stream = getAssets().open("lab.bin");
                            RandomAccessFile out = new RandomAccessFile(new File(lab, "base"), "rw")) {
                        out.setLength(0);
                        byte[] data = new byte[4096];
                        int n;
                        while ((n = stream.read(data)) > 0)
                            out.write(data, 0, n);
                        out.setLength(1440 * 1024);
                    }
                    Guest d = Guest.examine(lab, "Layer Lab");
                    d.added = 0;
                    d.ram = 64;
                    d.lab64 = true;
                    d.save();
                }
                File usbImages = getExternalFilesDir("Images");
                File gsiSrc = usbImages != null ? new File(usbImages, "HarmonyOS-4.0") : null;
                File hDir = new File(root, "harmony4");
                final String harmonyParams = "loglevel=7 printk.devkmsg=on random.trust_bootloader=on"
                        + " androidboot.hardware=ranchu androidboot.selinux=permissive"
                        + " androidboot.hardwareegl=angle androidboot.hardware.egl=angle"
                        + " androidboot.hardware.vulkan=pastel androidboot.hardware.gralloc=default"
                        + " androidboot.opengles.version=196608"
                        + " androidboot.boot_devices=a000000.virtio_mmio,a001000.virtio_mmio,"
                        + "a005000.virtio_mmio,a006000.virtio_mmio";
                if (gsiSrc != null && new File(gsiSrc, "base").isFile()
                        && new File(gsiSrc, "initrd").isFile()
                        && new File(gsiSrc, "vol0").isFile()
                        && !new File(hDir, "machine.json").isFile()) {
                    ensure(hDir);
                    for (String fn : new String[] {"base", "initrd"}) {
                        try (InputStream in = new FileInputStream(new File(gsiSrc, fn));
                                FileOutputStream out = new FileOutputStream(new File(hDir, fn))) {
                            byte[] buf = new byte[65536];
                            int n;
                            while ((n = in.read(buf)) > 0)
                                out.write(buf, 0, n);
                        }
                    }
                    try (FileOutputStream out = new FileOutputStream(new File(hDir, "volpath"))) {
                        out.write(gsiSrc.getAbsolutePath().getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    }
                    Guest h = Guest.examine(hDir, "HarmonyOS 4.0");
                    h.name = "HarmonyOS 4.0";
                    h.externalInitrd = true;
                    h.ram = 2048;
                    h.autoCores = false;
                    h.cores = 1;
                    h.virtioGpu = true;
                    h.gpu3d = false;
                    h.translate = true;
                    h.output = Guest.BOTH;
                    h.screenWidth = 720;
                    h.screenHeight = 1280;
                    h.customParams = true;
                    h.params = harmonyParams;
                    h.save();
                } else if (new File(hDir, "machine.json").isFile()) {
                    try {
                        Guest h = Guest.load(hDir);
                        // Migrate only the previous generated preset. Arbitrary user
                        // options and parameters bound to a resume record must survive.
                        String oldPreset = "loglevel=7 printk.devkmsg=on androidboot.hardware=ranchu"
                                + " androidboot.selinux=permissive"
                                + " androidboot.boot_devices=a000000.virtio_mmio,a001000.virtio_mmio,"
                                + "a005000.virtio_mmio,a006000.virtio_mmio";
                        if (!h.sleeping() && oldPreset.equals(h.params)) {
                            h.params = harmonyParams;
                            h.customParams = true;
                            h.save();
                        }
                    } catch (IOException ignored) {
                    }
                }
                File[] dirs = root.listFiles();
                if (dirs != null)
                    for (File f : dirs) {
                        if (!f.isDirectory() || !idValid(f.getName()))
                            continue;
                        try {
                            // Only fully written, renamed records are resumable.
                            new File(f, "sleep.tmp").delete();
                            list.add(Guest.load(f));
                        } catch (IOException e) {
                            error = "有一台虚拟机无法读取，原文件已保留";
                        }
                    }
                list.sort((a, b) -> Long.compare(b.added, a.added));
            } catch (Exception e) {
                error = message(e);
            }
            final String result = error;
            main.post(() -> {
                machines.clear();
                machines.addAll(list);
                loading = busy = false;
                problem = result;
                changed();
            });
        });
    }

    static boolean idValid(String id) {
        return id != null
                && (id.equals("lab") || id.equals("harmony4")
                        || id.matches("[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"));
    }

    private static void ensure(File d) throws IOException {
        if (!d.isDirectory() && !d.mkdirs())
            throw new IOException("无法准备存储空间");
    }

    File directory(String id) throws IOException {
        if ("graphics".equals(id))
            return new File(root, "lab/graphics");
        if (!idValid(id))
            throw new IOException("虚拟机不存在");
        return new File(root, id);
    }

    // A tiny real x86-64 guest using the same image loader and PCI path
    // as imported systems. Keep it outside the user's machine list.
    void prepareGraphics(java.util.function.Consumer<String> result) {
        worker.execute(() -> {
            try {
                File dir = directory("graphics");
                ensure(dir);
                File pending = new File(dir, "base.tmp");
                try (InputStream in = getAssets().open("graphics.bin");
                        FileOutputStream out = new FileOutputStream(pending)) {
                    byte[] block = new byte[16384];
                    int n;
                    while ((n = in.read(block)) > 0)
                        out.write(block, 0, n);
                }
                if (!pending.renameTo(new File(dir, "base")))
                    throw new IOException("无法准备 3D 演示");
                Guest demo = Guest.examine(dir, "Layer 3D");
                demo.ram = 64;
                demo.autoCores = false;
                demo.cores = 1;
                demo.screenWidth = 640;
                demo.screenHeight = 480;
                demo.output = Guest.SCREEN;
                demo.virtioGpu = demo.gpu3d = true;
                demo.save();
                main.post(() -> result.accept(null));
            } catch (Exception e) {
                main.post(() -> result.accept(message(e)));
            }
        });
    }

    Guest find(String id) {
        for (Guest g : machines)
            if (g.id.equals(id))
                return g;
        return null;
    }

    static String message(Exception e) {
        if (e instanceof IOException && e.getMessage() != null && !e.getMessage().contains("/"))
            return e.getMessage();
        return "操作未完成，请检查文件和可用空间";
    }

    private void changed() {
        if (listener != null)
            listener.run();
    }

    private void signal() {
        main.post(this::changed);
    }

    private static boolean erase(File parent, File d) {
        try {
            if (!idValid(d.getName()) || d.getName().equals("lab")
                    || !d.getCanonicalFile().getParentFile().equals(parent.getCanonicalFile()))
                return false;
            String[] files = {"base", "system.delta", "target", "target.raw", "target.tmp", "target.delta",
                    "initrd", "volpath", "vol2.delta", "vol3.delta", "vol4.delta", "vol5.delta",
                    "sleep.lyr", "sleep.tmp", "initrd.tmp", "machine.json", "machine.json.new",
                    "machine.json.bak"};
            for (String name : files) {
                File f = new File(d, name);
                if (f.exists() && !f.delete())
                    return false;
            }
            return !d.exists() || d.delete();
        } catch (IOException e) {
            return false;
        }
    }

    void cancelImport() {
        cancelled.set(true);
    }

    void discard() {
        Guest old = staged;
        staged = null;
        if (old != null)
            worker.execute(() -> erase(inbox, old.dir));
    }

    void commit(Guest g) throws IOException {
        if (g != staged || busy)
            throw new IOException("导入已经结束");
        g.save();
        File dst = directory(g.id);
        if (dst.exists() || !g.dir.renameTo(dst))
            throw new IOException("无法保存，请检查存储空间");
        staged = null;
        machines.add(0, Guest.load(dst));
    }

    void remove(Guest g) throws IOException {
        if (busy || g.lab() || !machines.contains(g) || !erase(root, g.dir))
            throw new IOException("移除失败");
        machines.remove(g);
    }

    File inboxUsb() {
        File dir = getExternalFilesDir("Images");
        return dir != null && dir.isDirectory() ? dir : null;
    }

    void importUsb(File local) {
        File dir = inboxUsb();
        try {
            if (dir == null || !local.isFile()
                    || !dir.getCanonicalFile().equals(local.getCanonicalFile().getParentFile())) {
                problem = "文件不可用";
                changed();
                return;
            }
        } catch (IOException e) {
            problem = "设备存储不可用";
            changed();
            return;
        }
        transfer(null, null, local);
    }

    void read(Uri uri, Guest initrdFor) {
        if (uri != null && "content".equals(uri.getScheme()))
            transfer(uri, initrdFor, null);
    }

    private void transfer(Uri uri, Guest initrdFor, File local) {
        if (busy)
            return;
        if (initrdFor == null)
            discard();
        busy = true;
        done = total = 0;
        cancelled.set(false);
        problem = null;
        changed();
        worker.execute(() -> {
            File folder = initrdFor == null ? new File(inbox, UUID.randomUUID().toString()) : initrdFor.dir;
            File dest = new File(folder, initrdFor == null ? "base" : "initrd.tmp");
            boolean ok = false;
            try {
                String label = "新虚拟机";
                String[] columns = {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE};
                if (local != null) {
                    label = local.getName();
                    total = local.length();
                } else
                    try (Cursor c = getContentResolver().query(uri, columns, null, null, null)) {
                        if (c != null && c.moveToFirst()) {
                            int a = c.getColumnIndex(columns[0]), b = c.getColumnIndex(columns[1]);
                            if (a >= 0 && !c.isNull(a))
                                label = c.getString(a);
                            if (b >= 0 && !c.isNull(b))
                                total = Math.max(0, c.getLong(b));
                        }
                    } catch (RuntimeException ignored) {
                    }
                if (initrdFor == null
                        && label.toLowerCase(Locale.ROOT)
                                .matches(".*\\.(ipsw|apk|rar|7z|xz|ova|vmdk|vhdx|vdi)$"))
                    throw new IOException("请选择完整的 IMG、ISO 或 QCOW2 镜像");
                boolean archive=initrdFor==null && OpenHarmonyMedia.compressed(label);
                ensure(folder);
                long space = Math.min(
                        folder.getUsableSpace() - (128L << 20), initrdFor == null ? 1L << 38 : 256L << 20);
                if (total > space && initrdFor != null)
                    throw new IOException("初始内存盘过大");
                try (AssetFileDescriptor afd = local != null
                                ? null
                                : getContentResolver().openAssetFileDescriptor(uri, "r")) {
                    if (local == null && afd == null)
                        throw new IOException("无法打开镜像");
                    if (total == 0 && afd != null)
                        total = Math.max(0, afd.getLength());
                    if(archive){
                        total=0;
                        space=Math.min(space,OpenHarmonyMedia.LIMIT);
                    }
                    try (InputStream source =
                                    local != null ? new FileInputStream(local) : afd.createInputStream();
                            InputStream in=archive?OpenHarmonyMedia.open(source):source;
                            FileOutputStream out = new FileOutputStream(dest)) {
                        byte[] buf = new byte[512 * 1024];
                        int n;
                        long last = 0;
                        // The provider can return short reads. Probe a bounded prefix of
                        // the staged file, never an initrd or an untrusted URI path.
                        long probe = initrdFor == null ? 16384 : Long.MAX_VALUE;
                        while ((n = in.read(buf)) != -1) {
                            if (cancelled.get())
                                throw new CancellationException();
                            if (n == 0)
                                throw new IOException("镜像读取中断");
                            if(archive && n>OpenHarmonyMedia.LIMIT-done)
                                throw new IOException("OpenHarmony 包解压后超过 16 GiB");
                            if (n > space - done)
                                throw new IOException("可用空间不足");
                            out.write(buf, 0, n);
                            done += n;
                            if (done >= probe) {
                                Core.checkPrefix(dest.getPath());
                                probe = probe == 16384 ? 2L << 20 : Long.MAX_VALUE;
                                if (probe == Long.MAX_VALUE && total > space)
                                    throw new IOException("可用空间不足");
                            }
                            long now = android.os.SystemClock.uptimeMillis();
                            if (now - last > 130) {
                                signal();
                                last = now;
                            }
                        }
                        if (total > 0 && done != total)
                            throw new IOException("文件长度不匹配，请重新选择");
                        if (done < 512)
                            throw new IOException("文件过小");
                        out.getFD().sync();
                    }
                }
                if (cancelled.get())
                    throw new CancellationException();
                if (initrdFor != null) {
                    if (!dest.renameTo(new File(folder, "initrd")))
                        throw new IOException("无法保存初始内存盘");
                    ok = true;
                    main.post(() -> {
                        busy = false;
                        initrdFor.externalInitrd = true;
                        try {
                            initrdFor.save();
                            notice = "已挂载初始内存盘";
                        } catch (IOException e) {
                            problem = message(e);
                        }
                        changed();
                    });
                } else {
                    Guest g = Guest.examine(folder, label);
                    if (g.current != null && g.current.installedDesktop())
                        g.gpu3d = supports3d();
                    if (!g.bootable())
                        throw new IOException(g.kindText);
                    ok = true;
                    main.post(() -> {
                        busy = false;
                        staged = g;
                        changed();
                    });
                }
            } catch (Exception e) {
                String msg = cancelled.get() ? null : message(e);
                main.post(() -> {
                    busy = false;
                    problem = msg;
                    changed();
                });
            } finally {
                if (!ok) {
                    if (initrdFor == null)
                        erase(inbox, folder);
                    else
                        dest.delete();
                }
            }
        });
    }
}
