package dev.layer.vm;

import java.io.IOException;
import java.util.*;

/**
 * A bounded list from the native media reader. Only IDs, never display names,
 * are passed back to the engine. Its scan is authoritative at boot.
 */
final class BootOptions {
    static final int FLOPPY = 1, DISK = 2, OPTICAL = 3, KERNEL = 4;
    static final int X86 = 1, X64 = 2, ARM = 4;
    static final String ANDROID = "root=/dev/ram0 SRC= DATA= nomodeset";
    static final String SHELL = "rdinit=/bin/sh";
    static final String CASPER = "boot=casper live-media=/dev/vda noprompt";
    // Apply to this Live boot only. Keep the system AppArmor service active.
    static final String NO_SNAP = CASPER + " plymouth.enable=0 systemd.show_status=1"
            + " systemd.mask=snapd.service systemd.mask=snapd.socket"
            + " systemd.mask=snapd.seeded.service systemd.mask=snapd.apparmor.service";
    static final String INSTALLER = "DEBIAN_FRONTEND=text TERM=vt102 fb=false";
    static final String ALPINE = "modules=loop,squashfs,virtio_blk,isofs usbdelay=1";
    static final String ARM_ALPINE =
            "modules=loop,squashfs,virtio_mmio,virtio_blk,virtio_input,isofs usbdelay=1";

    static final class Item {
        final String id, name, type;
        final int kind, arch, root;
        final boolean initrd;

        Item(String line) throws IOException {
            String[] field = line.split("\\|", -1);
            if (field.length != 7 || !field[0].matches("[a-z0-9-]{1,64}") || field[6].length() > 140)
                throw new IOException("启动项格式错误");
            id = field[0];
            kind = Integer.parseInt(field[1]);
            arch = Integer.parseInt(field[2]);
            type = field[3];
            root = Integer.parseInt(field[4]);
            initrd = field[5].equals("1");
            name = field[6];
            if (kind < FLOPPY || kind > KERNEL || root < -1 || root > 1024
                    || (linux() ? arch != X86 && arch != X64 && arch != ARM : arch != 0 || root >= 0))
                throw new IOException("启动项不完整");
        }

        boolean linux() {
            return kind == KERNEL;
        }

        boolean android() {
            return type.equals("android");
        }

        boolean desktop() {
            return liveDesktop() || installedDesktop();
        }

        boolean installedDesktop() {
            return type.equals("ubuntu-installed");
        }

        boolean liveDesktop() {
            return type.equals("ubuntu-desktop");
        }

        boolean harmony() {
            return type.equals("openharmony") || type.equals("huawei-update");
        }

        boolean multiCore() {
            return linux() && (arch==X64 || arch==ARM);
        }

        boolean virtioGpu() {
            return linux();
        }

        boolean live() {
            return liveDesktop() || type.equals("casper");
        }

        boolean maintenance() {
            return root >= 0 && !initrd;
        }

        String architecture() {
            return arch == ARM ? "ARM64" : arch == X64 ? "x86-64" : arch == X86 ? "x86 · 32 位" : "x86";
        }

        String method() {
            return kind == FLOPPY     ? "BIOS 软盘"
                    : kind == OPTICAL ? "BIOS 光盘"
                    : kind == DISK    ? "BIOS 硬盘"
                                      : "内核直启";
        }

        String system() {
            if (!linux())
                return method();
            return (type.equals("huawei-update") ? "HarmonyOS UPDATE.APP"
                          : harmony() ? (arch == ARM ? "HarmonyOS" : "OpenHarmony")
                          : installedDesktop() ? "Ubuntu Desktop · 硬盘"
                          : liveDesktop() ? "Ubuntu Desktop"
                                   : live()                ? "Linux Live"
                                   : android()             ? "Android-x86"
                                   : type.equals("android-boot") ? "Android Boot（仅内核与 ramdisk）"
                                   : type.equals("uki")          ? "Linux UKI（内核直启）"
                                   : type.equals("debian") ? "Debian 安装器"
                                   : type.equals("alpine") ? "Alpine"
                                                           : "Linux")
                    + " · " + architecture();
        }

        String parameters(int selectedRoot, boolean alternate) {
            if (!linux())
                return "";
            if (android())
                return ANDROID + (alternate ? "" : " DEBUG=1");
            if (harmony())
                return alternate ? "loglevel=7" : "";
            if (alternate && !maintenance())
                return SHELL;
            if (live())
                return CASPER;
            if (root >= 0)
                return "root=/dev/" + device(selectedRoot >= 0 ? selectedRoot : root)
                        + (alternate ? " ro rootwait init=/bin/sh" : " rw rootwait");
            if (type.equals("debian"))
                return INSTALLER;
            if (type.equals("alpine"))
                return arch == ARM ? ARM_ALPINE : ALPINE;
            return "";
        }
    }

    final String encoded;
    final List<Item> items;
    final List<Integer> roots;

    BootOptions(String raw) throws IOException {
        encoded = raw;
        String[] rows = raw.split("\n");
        if (rows.length < 2 || rows.length > 33 || raw.length() > 16384)
            throw new IOException("启动项数量无效");
        List<Item> detected = new ArrayList<>();
        List<Integer> volumes = new ArrayList<>();
        try {
            String[] partitions = rows[0].split(",");
            if (!"roots".equals(partitions[0]) || partitions.length > 18)
                throw new IOException("无法读取分区列表");
            for (int i = 1; i < partitions.length; i++) {
                int n = Integer.parseInt(partitions[i]);
                if (n < 0 || n > 1024 || volumes.contains(n))
                    throw new IOException("分区编号无效");
                volumes.add(n);
            }
            Set<String> ids = new HashSet<>();
            for (int i = 1; i < rows.length; i++) {
                Item item = new Item(rows[i]);
                if (!ids.add(item.id) || (item.root >= 0 && !volumes.contains(item.root)))
                    throw new IOException("启动项与分区不匹配");
                detected.add(item);
            }
        } catch (NumberFormatException e) {
            throw new IOException("无法读取启动项", e);
        }
        items = Collections.unmodifiableList(detected);
        roots = Collections.unmodifiableList(volumes);
    }

    static String device(int n) {
        return n == 0 ? "vda" : "vda" + n;
    }

    Item selected(String id, int root) throws IOException {
        for (Item item : items) {
            if (!id.isEmpty() && !item.id.equals(id))
                continue;
            if (root == -1 || (!id.isEmpty() && item.root >= 0 && roots.contains(root)))
                return item;
            throw new IOException("请选择镜像中的根分区");
        }
        throw new IOException("启动项已变化，请切回自动识别");
    }

    // All changes stay in this draft until the user saves the machine.
    static final class Draft {
        final BootOptions routes;
        Item item;
        boolean manual;
        boolean deferSnap;
        int root, mode;
        String custom;
        private final Map<String, String> edits = new HashMap<>();

        Draft(BootOptions routes, Item selected, boolean manual, int root, String params) {
            this.routes = routes;
            this.item = selected;
            this.manual = manual;
            this.root = root;
            deferSnap = item.liveDesktop() && params.equals(NO_SNAP);
            mode = deferSnap || params.equals(item.parameters(root, false)) ? 0
                    : params.equals(item.parameters(root, true))            ? 1
                                                                            : 2;
            custom = params;
        }

        String id() {
            return manual ? item.id : "";
        }

        String args() {
            if (mode == 2)
                return custom.trim();
            if (mode == 0 && item.liveDesktop() && deferSnap)
                return NO_SNAP;
            return item.parameters(root, mode == 1);
        }

        void setMode(int next) {
            if (mode == 2)
                edits.put(item.id + "/" + root, custom);
            if (next == 2)
                custom = edits.getOrDefault(item.id + "/" + root, args());
            mode = next;
        }

        void setManual(boolean enabled) {
            manual = enabled;
            if (!manual)
                choose(routes.items.get(0), -1);
        }

        void choose(Item next, int partition) {
            if (item == next && root == partition)
                return;
            if (mode == 2)
                setMode(0);
            if (item.android() != next.android() || !next.linux()
                    || item.maintenance() != next.maintenance())
                mode = 0;
            item = next;
            root = partition;
            custom = args();
        }

        // First entry in each group is the same recommendation as the native scanner.
        List<Item> group(int depth) {
            List<Item> visible = new ArrayList<>();
            Set<Integer> seen = new HashSet<>();
            for (Item candidate : routes.items) {
                if (depth >= 1 && candidate.kind != item.kind)
                    continue;
                if (depth >= 2 && candidate.arch != item.arch)
                    continue;
                if (depth == 2 || seen.add(depth == 0 ? candidate.kind : candidate.arch))
                    visible.add(candidate);
            }
            return visible;
        }
    }

    boolean hasLinux() {
        for (Item item : items)
            if (item.linux())
                return true;
        return false;
    }
}
