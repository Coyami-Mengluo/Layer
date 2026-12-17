package dev.layer.vm;

import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.io.*;
import java.util.Random;

public final class ConsoleTest {
    private static void require(boolean value, String message) {
        if (!value)
            throw new AssertionError(message);
    }

    private static void send(Terminal terminal, String s) {
        terminal.receive(s.getBytes(StandardCharsets.US_ASCII));
    }

    private static int cell(Terminal t, int x, int y) {
        return t.cells[(x + y * t.columns) * 2] & 255;
    }

    private static void bootOptions() throws java.io.IOException {
        String menu = "roots,1,16\n"
                + "disk-16-4|4|4|split|1|0|/vmlinuz-6.10\n"
                + "disk-16-3|4|4|split|1|0|/vmlinuz-6.9\n"
                + "disk-16-8|4|2|split|1|0|/vmlinuz-6.8\n"
                + "mbr|2|0|generic|-1|0|MBR";
        BootOptions routes = new BootOptions(menu);
        BootOptions.Item first = routes.selected("", -1);
        BootOptions.Draft draft =
                new BootOptions.Draft(routes, first, false, -1, "root=/dev/vda1 rw rootwait");
        require(routes.hasLinux() && draft.mode == 0 && draft.id().isEmpty()
                        && draft.item.name.endsWith("6.10") && first.arch == BootOptions.ARM,
                "automatic boot defaults");
        draft.setManual(true);
        require(draft.group(0).size() == 2 && draft.group(1).size() == 2 && draft.group(2).size() == 2,
                "filter by boot method, architecture and actual kernel");
        draft.choose(draft.group(2).get(1), 16);
        draft.setMode(1);
        require(draft.args().equals("root=/dev/vda16 ro rootwait init=/bin/sh")
                        && draft.id().equals("disk-16-3"),
                "pin nondefault kernel and root");
        draft.setMode(2);
        require(draft.custom.equals("root=/dev/vda16 ro rootwait init=/bin/sh"), "copy chosen preset");
        draft.custom = "root=/dev/vda1 quiet";
        draft.setMode(0);
        draft.setMode(2);
        require(draft.args().equals("root=/dev/vda1 quiet"), "keep edits on switching presets");
        BootOptions again = new BootOptions(routes.encoded);
        require(again.selected(draft.id(), draft.root).name.endsWith("6.9"), "exact saved selection");
        draft.choose(draft.group(0).get(1), -1);
        require(draft.id().equals("mbr") && draft.args().isEmpty(), "BIOS has no Linux arguments");
        draft.setManual(false);
        require(draft.item == first && draft.root == -1 && draft.id().isEmpty(), "restore automatic");
        BootOptions.Item boot = new BootOptions(
                "roots\nandroid-boot-v4|4|4|android-boot|-1|1|boot.img v4 / kernel + ramdisk").selected("",-1);
        require(boot.linux() && !boot.android() && boot.system().startsWith("Android Boot")
                        && boot.arch == BootOptions.ARM && boot.initrd && boot.parameters(-1, false).isEmpty()
                        && boot.parameters(-1, true).equals(BootOptions.SHELL),
                "boot.img is direct kernel boot, not Android-x86 installer mode");
        BootOptions.Item uki = new BootOptions("roots\nuki|4|2|uki|-1|1|.linux + .initrd").selected("", -1);
        require(uki.linux() && uki.initrd && !uki.android() && uki.system().startsWith("Linux UKI")
                        && uki.parameters(-1, false).isEmpty(),
                "UKI is a direct kernel boot, not UEFI");
        BootOptions live = new BootOptions("roots\niso-10-20|4|2|ubuntu-desktop|-1|1|/casper/vmlinuz");
        BootOptions.Item desktop = live.selected("", -1);
        CpuPlan large=new CpuPlan(8,8192,false);
        BootOptions installed = new BootOptions("roots,0\ndisk-0-7|4|2|ubuntu-installed|0|1|/boot/vmlinuz");
        BootOptions.Item system = installed.selected("", -1);
        require(system.desktop() && !system.live() && system.virtioGpu()
                        && system.parameters(-1,false).equals("root=/dev/vda rw rootwait")
                        && large.recommend(system,2048)==2, "installed GNOME starts from the disk");
        BootOptions.Draft regular = new BootOptions.Draft(installed,system,false,-1,system.parameters(-1,false));
        regular.deferSnap=true;
        require(regular.args().equals("root=/dev/vda rw rootwait"), "no Live arguments on an installed disk");
        require(large.recommend(desktop,2048)==4 && large.recommend(desktop,512)==2 &&
                large.recommend(desktop,128)==1,"automatic CPU guest RAM");
        require(new CpuPlan(6,6144,false).recommend(desktop,2048)==3 &&
                new CpuPlan(8,4096,false).recommend(desktop,2048)==2 &&
                new CpuPlan(8,2500,false).recommend(desktop,2048)==1 &&
                new CpuPlan(8,8192,true).recommend(desktop,2048)==1 &&
                new CpuPlan(2,8192,false).recommend(desktop,2048)==1,
                "host CPU and memory limits");
        BootOptions.Item x86 = new BootOptions.Item("linux|4|1|generic|-1|0|x86");
        require(first.multiCore() && first.virtioGpu() && large.recommend(first,2048)==2 &&
                !x86.multiCore() && large.recommend(x86,2048)==1 && large.recommend(null,2048)==1 &&
                !CpuPlan.valid(0) && CpuPlan.valid(3) && CpuPlan.valid(8) && !CpuPlan.valid(9),
                "CPU topology and architecture bounds");
        require(desktop.desktop() && desktop.live()
                        && desktop.parameters(-1, false).equals(BootOptions.CASPER)
                        && desktop.parameters(-1, true).equals(BootOptions.SHELL),
                "desktop preset");
        BootOptions.Draft trial = new BootOptions.Draft(live, desktop, false, -1, BootOptions.CASPER);
        require(!trial.deferSnap && trial.mode == 0 && trial.args().equals(BootOptions.CASPER),
                "standard Live boot unchanged");
        trial.deferSnap = true;
        require(trial.args().contains("systemd.mask=snapd.socket")
                        && !trial.args().contains("fsck.mode=skip")
                        && !trial.args().contains("systemd.mask=apparmor.service"),
                "optional Snap setting keeps normal media and system checks");
        trial = new BootOptions.Draft(live, desktop, false, -1, trial.args());
        require(trial.deferSnap && trial.mode == 0, "reopen the Live profile");
        trial.setMode(2);
        require(trial.args().equals(BootOptions.NO_SNAP), "copy Live profile into editor");
        trial.setMode(1);
        require(trial.args().equals(BootOptions.SHELL), "no Live switches in initrd terminal");
        trial.setMode(0);
        trial.deferSnap = false;
        require(trial.args().equals(BootOptions.CASPER), "restore full trial");
        for (String key : new String[] {"", "mbr", "disk-16-2", "disk-16-4"}) {
            try {
                routes.selected(key, key.equals("disk-16-4") ? 2 : 1);
                throw new AssertionError("forged boot request accepted " + key);
            } catch (java.io.IOException expected) {
            }
        }
        for (String invalid : new String[] {"roots", menu + "\n" + menu.split("\n")[1],
                     menu.replace("roots,1,16", "roots,16"), menu.replace("4|4|split", "4|3|split"),
                     menu.replace("disk-16-3", "../other"), menu.replace("mbr|2", "mbr|x")}) {
            try {
                new BootOptions(invalid);
                throw new AssertionError("bad boot metadata accepted");
            } catch (java.io.IOException expected) {
            }
        }
        System.out.println("Boot selection, root and argument tests passed");
    }

    private static void harmony(Path tmp) throws IOException {
        BootOptions list=new BootOptions("roots\nohos-x64|4|2|openharmony|-1|1|OpenHarmony /images/bzImage");
        BootOptions.Item item=list.selected("",-1);
        require(item.harmony() && item.multiCore() && item.virtioGpu() &&
                item.parameters(-1,false).isEmpty() && item.parameters(-1,true).equals("loglevel=7"),
                "OpenHarmony route");
        require(OpenHarmonyMedia.compressed("phone.TAR.GZ") && !OpenHarmonyMedia.compressed("ramdisk.gz"),
                "TAR recognition");
        byte[] compressed=Files.readAllBytes(tmp.resolve("oh.tar.gz"));
        try(InputStream in=OpenHarmonyMedia.open(new ByteArrayInputStream(compressed))){
            require(java.util.Arrays.equals(in.readAllBytes(),Files.readAllBytes(tmp.resolve("oh.tar"))),
                    "complete TAR including first block");
        }
        compressed[compressed.length-8]^=1;
        ByteArrayOutputStream bytes=new ByteArrayOutputStream();
        try(java.util.zip.GZIPOutputStream out=new java.util.zip.GZIPOutputStream(bytes)){
            out.write(new byte[1024]);
        }
        for(byte[] bad:new byte[][]{compressed,new byte[32],bytes.toByteArray()}){
            try(InputStream in=OpenHarmonyMedia.open(new ByteArrayInputStream(bad))){
                in.readAllBytes();
                throw new AssertionError("accepted broken or unrelated gzip");
            }catch(IOException expected){}
        }
    }

    private static byte[] volumes(Path dir) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        VerifiedMedia.volumeIdentity(dir.toFile(), new DataOutputStream(bytes));
        return bytes.toByteArray();
    }

    private static void volumeCheck(Path tmp) throws IOException {
        Path dir = Files.createTempDirectory(tmp, "resume");
        require(volumes(dir).length == 0, "legacy disk identity");
        Path shared = Files.createDirectory(dir.resolve("media"));
        Files.writeString(dir.resolve("volpath"), shared.toAbsolutePath().toString());
        Path disk = Files.write(shared.resolve("vol5"), new byte[512]);
        byte[] before = volumes(dir);
        require(java.util.Arrays.equals(before, volumes(dir)), "unchanged external disk");
        Files.write(disk, new byte[1024]);
        byte[] resized = volumes(dir);
        require(!java.util.Arrays.equals(before, resized), "changed external disk");
        Files.write(dir.resolve("vol5.delta"), new byte[512]);
        require(!java.util.Arrays.equals(resized, volumes(dir)), "changed private overlay");
        byte[] previous = volumes(dir);
        Path graphics = Files.write(shared.resolve("vol4_gfx.tar"), new byte[512]);
        require(!java.util.Arrays.equals(previous, volumes(dir)), "external graphics tar identity");
        Files.write(shared.resolve("vol4"), new byte[512]);
        byte[] numbered = volumes(dir);
        Files.write(graphics, new byte[1024]);
        require(java.util.Arrays.equals(numbered, volumes(dir)), "numbered volume takes priority");
    }

    private static void mediaCheck() throws java.io.IOException {
        var data = java.nio.file.Files.createTempFile("layer-iso-test", ".bin");
        String abc = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        try {
            java.nio.file.Files.writeString(data, "abc");
            require(VerifiedMedia.matches(data.toFile(), 3, abc, n -> true), "verified whole file");
            require(!VerifiedMedia.matches(data.toFile(), 3, abc, n -> false), "cancel check");
            require(!VerifiedMedia.matches(data.toFile(), 4, abc, n -> true), "truncated ISO");
            java.nio.file.Files.writeString(data, "abd");
            require(!VerifiedMedia.matches(data.toFile(), 3, abc, n -> true), "changed final byte");
            for (String args : new String[] {BootOptions.CASPER, BootOptions.NO_SNAP, "custom"})
                require(VerifiedMedia.trial(data.toFile(), args, n -> true).equals(args),
                        "unknown media keep guest check");
        } finally {
            java.nio.file.Files.delete(data);
        }
    }

    private static void wakeOnInput() throws InterruptedException {
        GuestInput queue = new GuestInput();
        var waiting = new java.util.concurrent.CountDownLatch(1);
        var woke = new java.util.concurrent.atomic.AtomicBoolean();
        Thread guest = new Thread(() -> {
            try {
                synchronized (queue) {
                    waiting.countDown();
                    queue.idle(10_000_000_000L);
                }
                if (queue.poll() != 17) return;
                queue.offer(18);
                queue.idle(10_000_000_000L); // input arrived before the wait
                woke.set(queue.poll() == 18);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        });
        guest.setDaemon(true);
        guest.start();
        require(waiting.await(3, java.util.concurrent.TimeUnit.SECONDS), "guest ready");
        require(queue.offer(17), "wake event");
        guest.join(3000);
        require(woke.get() && !guest.isAlive(), "pending events must interrupt idle");
    }

    private static void pauseGate() throws InterruptedException {
        Pacer.Gate gate = new Pacer.Gate();
        var foreground = new java.util.concurrent.atomic.AtomicBoolean();
        var paused = new java.util.concurrent.atomic.AtomicBoolean(true);
        var background = new java.util.concurrent.CountDownLatch(1);
        var menu = new java.util.concurrent.CountDownLatch(1);
        var ran = new java.util.concurrent.atomic.AtomicBoolean();
        Thread worker = new Thread(() -> {
            try {
                gate.await(() -> {
                    if (!foreground.get()) {
                        background.countDown();
                        return true;
                    }
                    if (paused.get())
                        menu.countDown();
                    return paused.get();
                });
                // A resume before entering the monitor must not need a second signal.
                gate.await(paused::get);
                ran.set(true);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        });
        worker.setDaemon(true);
        worker.start();
        require(background.await(3, java.util.concurrent.TimeUnit.SECONDS), "background pause");
        foreground.set(true);
        gate.signal();
        require(menu.await(3, java.util.concurrent.TimeUnit.SECONDS) && !ran.get(),
                "resume while menu open must stay paused");
        paused.set(false);
        gate.signal();
        worker.join(3000);
        require(ran.get() && !worker.isAlive(), "resume without polling or a lost wake-up");
    }

    // Synthetic 25 MIPS host, no wall-clock sleeps or device FPS assumptions.
    private static int videoCalls(boolean input) {
        Pacer pacer = new Pacer(0);
        int frames = 0, calls = 0, batch = 40000;
        long end = 10_000_000_000L, lastFrame = 0;
        for (long now = 0; now < end; ) {
            int issued = pacer.budget(batch, now, input);
            require(issued >= 40000 && issued <= (input ? 40000 : 100000), "graphics slice bounds");
            long elapsed = issued * 40L;
            now += elapsed;
            ++calls;
            batch = pacer.adapt(batch, issued, elapsed, true);
            require(batch == 40000, "longer runs must not distort the interactive estimate");
            if (now <= end && pacer.frame(now, true, false, false)) {
                if (!input && frames > 8)
                    require(Math.abs(now - lastFrame - 16_666_667L) < 50_000L,
                            "stable runs should not leave a short tail on every frame");
                lastFrame = now;
                ++frames;
            }
        }
        require(frames == 600, "batch size does not change the graphics clock");
        return calls;
    }

    private static void videoPacing() {
        int active = videoCalls(true), quiet = videoCalls(false);
        require(active == 6250 && quiet < active / 2, "fewer quiet runs without slowing input");
        System.out.println("Simulated 10 s at 25 MIPS, 600 frame checks due: " + active
                + " interactive runs, " + quiet + " quiet runs");

        Pacer p = new Pacer(0);
        long t = 1_000_000_000L;
        p.frame(t, true, false, false);
        require(p.adapt(40000, 40000, 1_600_000L, true) == 40000, "stable video rate");
        int extended = p.budget(40000, t, false);
        require(extended > 40000 && extended <= 100000, "extend a steady run to at most 4 ms");
        require(p.budget(40000, t + 14_000_000L, false) == 66667
                        && p.budget(40000, t + 16_000_000L, false) == 40000,
                "do not extend across the next frame deadline");
        t += 17_000_000L;
        p.frame(t, true, false, false);
        require(p.budget(40000, t, true) == 40000, "pending input cancels a long slice immediately");
        p.frame(t + 55_000_000L, true, false, false);
        require(p.budget(40000, t + 55_000_000L, false) == 40000, "cover deferred tap release");
        t += 100_000_000L;
        p.frame(t, true, false, false);
        require(p.budget(40000, t, false) == extended, "return to steady quiet work");
        int slow = p.adapt(40000, 100000, 40_000_000L, true);
        require(slow == 10000 && p.budget(slow, t, false) == slow, "back off on host stalls");
        p.adapt(40000, 40000, 1_600_000L, true);
        p.idle(t, t, 0, 1);
        require(p.budget(40000, t, false) == 40000, "short slices on wake");
        p.reset();
        require(p.budget(40000, t, false) == 40000 && p.frame(t, true, false, false),
                "foreground resume resets pacing and presents without catch-up");
        p.adapt(40000, 40000, 1_600_000L, true);
        require(p.budget(40000, t, false) == 40000, "no burst on resume");
        t += 100_000_000L;
        p.frame(t, true, false, false);
        p.adapt(45000, 45000, 1_800_000L, true);
        require(p.budget(45000, t, false) == extended, "use measured speed inside the stable band");
        p.adapt(240000, 240000, 1_600_000L, true);
        require(p.budget(240000, t + 666_667L, false) == 480000, "native budget ceiling");
        Pacer armBoot = new Pacer(0, true);
        require(armBoot.adapt(4_000_000, 4_000_000, 1, true) == 4_000_000 &&
                armBoot.adapt(480000, 480000, 1, true) > 480000, "ARM64 boot budget");
        p.adapt(1024, 1024, 1_600_000L, true);
        require(p.budget(1024, t, false) == 1024, "do not extend slow host floor");
        Pacer capped = new Pacer(16);
        capped.frame(t, true, false, false);
        capped.adapt(40000, 40000, 1_600_000L, true);
        require(capped.budget(40000, t, false) == 40000, "explicit MIPS cap is paced separately");
    }

    public static void main(String[] args) throws Exception {
        wakeOnInput();
        pauseGate();
        videoPacing();
        mediaCheck();
        bootOptions();
        harmony(Path.of(args[0]));
        volumeCheck(Path.of(args[0]));
        String line = "boot=casper live-media=/dev/vda noprompt";
        require(PasteText.parameters("bad", 0, 3, line).equals(line), "replace selected parameters");
        require(PasteText.parameters("abc", 2, 1, "x\r\ny").equals("ax yc"), "paste reversed selection");
        require(PasteText.console("uname -m\r\n").equals("uname -m"), "never send pasted Enter");
        for (String bad : new String[] {"a\nb", "\033[2J", "a\0b", "中文", "x".repeat(513)}) {
            try {
                PasteText.console(bad);
                throw new AssertionError("unsafe or partially supported paste");
            } catch (IllegalArgumentException expected) {
            }
        }
        for (String text : new String[] {"123\u202e", "a\0b", "é".repeat(801)}) {
            try {
                PasteText.parameters("", 0, 0, text);
                throw new AssertionError("invalid parameter paste");
            } catch (IllegalArgumentException expected) {
            }
        }
        for (int cols : new int[] {40, 60, 80}) {
            Terminal narrow = new Terminal(cols), copy = new Terminal(cols);
            send(narrow, "X".repeat(cols) + "Y");
            require(cell(narrow, cols - 1, 0) == 'X' && cell(narrow, 0, 1) == 'Y',
                    "wrap at configured width");
            send(narrow, "\033[999;999H\033[6n");
            require(narrow.queryReply().equals("\033[25;" + cols + "R"), "cursor respects grid");
            copy.restore(narrow.freeze(false, false));
            send(copy, "Z\n");
            require(cell(copy, cols - 1, 23) == 'Z', "scroll restored custom width");
            try {
                new Terminal(cols == 80 ? 40 : 80).restore(narrow.freeze(false, false));
                throw new AssertionError("incompatible terminal width");
            } catch (java.io.IOException expected) {
            }
        }
        Terminal before = new Terminal(), after = new Terminal();
        send(before, "Layer\0337\033[1;3");
        byte[] state = before.freeze(false, true);
        require(after.restore(state) == Terminal.SCREEN_SEEN, "saved console choice");
        send(before, "2mOK\0338A");
        send(after, "2mOK\0338A");
        require(java.util.Arrays.equals(after.copy(), before.copy()), "resume a partial escape command");
        state[state.length - 2] = (byte) 255;
        try {
            after.restore(state);
            throw new AssertionError("bad control sequence length");
        } catch (java.io.IOException expected) {
        }
        java.util.ArrayList<Integer> events = new java.util.ArrayList<>();
        Touch touch = new Touch(events::add);
        touch.bounds(100, 50, 960, 600);
        touch.setDevice(Touch.TABLET);
        require(!touch.begin(30, 90) && !touch.begin(1060, 140), "ignore letterbox taps");
        require(touch.begin(580, 350), "middle of display");
        touch.finish(580, 350);
        int center = Integer.MIN_VALUE | (1024 << 11) | 1024;
        require(events.equals(java.util.List.of(center | Touch.CONTACT, center)), "tap down and up");
        events.clear();
        require(touch.delay(false, false, 0) == 50, "tablet pinch threshold");
        touch.setDevice(Touch.DIRECT);
        require(touch.delay(false, false, 0) == 32 && touch.delay(false, false, 20) == 12
                        && touch.delay(false, false, 32) == 0
                        && touch.delay(false, false, 100) == 0 && touch.delay(true, true, 0) == 0
                        && touch.delay(false, true, 10) == 100, "tap delay and pinch grace period");
        require(touch.absolute() && touch.begin(580, 350), "direct touchscreen selection");
        touch.finish(580, 350);
        require(events.equals(java.util.List.of(center | Touch.CONTACT, center)), "direct touch at center");
        events.clear();
        touch.begin(155, 70);
        touch.move(156, 72, 10);
        touch.cancel();
        require(events.isEmpty(), "early pinch must not click");
        touch.bounds(-100, -200, 1200, 800);
        touch.begin(500, 200);
        touch.move(1100, 600, 4);
        touch.cancel();
        int corner = Integer.MIN_VALUE | (2047 << 11) | 2047;
        require(events.equals(java.util.List.of(center | Touch.CONTACT, corner | Touch.CONTACT, corner)),
                "zoomed drag and release on cancellation");
        events.clear();
        touch.setDevice(Touch.MOUSE);
        require(touch.delay(true, false, 0) == 400, "touchpad retains drag threshold");
        touch.begin(500, 200);
        touch.move(530, 204, 1);
        touch.finish(530, 204);
        require(events.equals(java.util.List.of(Integer.MIN_VALUE | Touch.RELATIVE | (1027 << 11) | 1044)),
                "touchpad relative motion");
        events.clear();
        touch.begin(20, 10);
        touch.hold();
        touch.setDevice(Touch.NONE);
        require(events.equals(java.util.List.of(
                        center | Touch.RELATIVE | Touch.CONTACT, center | Touch.RELATIVE)),
                "release while switching consoles");
        Terminal t = new Terminal();
        send(t, "abc\r\n12\033[31mR\033[0m\033[6n");
        require(t.requestedCursor && t.queryReply().equals("\033[2;4R"), "cursor report");
        require(cell(t, 2, 1) == 'R' && t.cells[165] == 4, "color sequence");
        send(t, "\0337\033[22;17Hx\0338z");
        require(cell(t, 3, 1) == 'z' && cell(t, 16, 21) == 'x', "restore cursor");
        send(t, "\033[2J\033[Habc\033[");
        send(t, "2D\033[P");
        require(cell(t, 1, 0) == 'c' && cell(t, 16, 21) == ' ', "split CSI and deletion");
        send(t, "\033[?25l");
        require(t.cells[4000] == -1 && t.cells[4001] == -1, "hidden cursor");
        send(t, "\033[?25h\033[25;1Hline\r\nnext");
        require(cell(t, 0, 23) == 'l' && cell(t, 0, 24) == 'n', "scroll");
        Random random = new Random(214);
        for (int i = 0; i < 3000; i++) {
            byte[] bytes = new byte[i % 243];
            random.nextBytes(bytes);
            t.receive(bytes);
            send(t, "\033[99999;99999H\033[429P\033[?25h");
            int pos = (t.cells[4000] & 255) | ((t.cells[4001] & 255) << 8);
            require(pos < t.screen || pos == 65535, "cursor outside terminal");
        }
        GuestInput stream = new GuestInput();
        int press = Integer.MIN_VALUE | Touch.CONTACT;
        int up = Integer.MIN_VALUE;
        require(Pacer.Desktop.restore("unknown") == Pacer.Desktop.DEFAULT, "desktop fallback");
        String arm = "arm64-v8a";
        require(Pacer.Desktop.canChoose(true, 2, 0, true, arm)
                && !Pacer.Desktop.canChoose(false, 2, 0, true, arm)
                && !Pacer.Desktop.canChoose(true, 4, 0, true, arm)
                && !Pacer.Desktop.canChoose(true, 2, 500, true, arm)
                && !Pacer.Desktop.canChoose(true, 2, 0, false, arm)
                && !Pacer.Desktop.canChoose(true, 2, 0, true, "x86_64"), "schedule eligibility");
        Pacer.Desktop initial = Pacer.Desktop.schedule("");
        require(initial == Pacer.Desktop.SERIAL && Pacer.Desktop.schedule("TURNS") == initial
                && Pacer.Desktop.schedule(initial.otherSchedule().name()) == Pacer.Desktop.CLOCK
                && initial.otherSchedule().otherSchedule() == initial, "saved dual-core schedule");
        for (var choice : Pacer.Desktop.values()) {
            require(Pacer.Desktop.restore(choice.name()) == choice && choice.next() != choice,
                    "desktop choice");
            GuestInput moves = new GuestInput();
            moves.offer(press);
            require(moves.poll(0, 0, 5, choice.moveMs) == press, "initial contact");
            moves.offer(press | 1);
            require(moves.poll(0, 0, 9, choice.moveMs) == (press | 1), "first motion");
            moves.offer(press | 2);
            require(moves.poll(100, choice.moveMs-1, 13, choice.moveMs) == GuestInput.EMPTY
                    && moves.poll(101, choice.moveMs, 13, choice.moveMs) == (press | 2), "motion cap");
        }
        stream.offer(press);
        require(stream.poll(0, 0, 65528) == press, "deliver origin");
        stream.offer(press | 1);
        require(stream.poll(0, 0, 65532) == (press | 1), "deliver initial movement immediately");
        for (int i = 2; i < 16; ++i) {
            stream.offer(press | i);
            require(stream.poll(i, i, 65535) == GuestInput.EMPTY, "wait for complete motion report");
        }
        require(stream.poll(16, 15, 0) == GuestInput.EMPTY && stream.poll(318181, 40, 0) == (press | 15)
                        && !stream.pending(),
                "only latest position after report wrap");
        require(stream.offer(press | 15) && !stream.pending(), "ignore identical absolute coordinates");
        stream.offer(press | 16);
        require(stream.poll(318201, 94, 4) == GuestInput.EMPTY && stream.poll(318202, 95, 4) == (press | 16),
                "bounded movement stall");
        stream.offer(press | 17);
        stream.offer(up | 17);
        require(stream.poll(318203, 150, 4) == (press | 17) && stream.poll(318203, 150, 4) == (up | 17),
                "release never waits on coalesced movement");
        stream.offer(press);
        stream.offer(press | 1);
        require(stream.poll(0, 0, 5) == press && stream.poll(1, 1, 9) == (press | 1), "start fresh drag");
        stream.offer(press | 2);
        require(stream.poll(318182, 14, 9) == GuestInput.EMPTY && stream.poll(318182, 17, 9) == (press | 2),
                "short host guard when the driver has not recycled");
        stream.offer(press | 3);
        stream.offer(30);
        stream.offer(up | 3);
        require(stream.poll(318183, 18, 9) == (press | 3) && stream.poll() == 30 && stream.poll() == (up | 3),
                "motion never delays a queued key");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(0, 0, 65534) == press && stream.poll(477271, 33, 2) == GuestInput.EMPTY
                        && stream.poll(477272, 34, 1) == GuestInput.EMPTY
                        && stream.poll(477272, 34, 2) == up, "fast release after a complete report wraps");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(0, 0, 1) == press && stream.poll(110000, 70, 5) == GuestInput.EMPTY
                        && stream.poll(225000, 145, 5) == GuestInput.EMPTY
                        && stream.poll(477272, 215, 5) == up, "a recycled press still reaches Xorg");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(0, 0, 7) == press && stream.poll(510000, 35, 6) == GuestInput.EMPTY
                        && stream.poll(620000, 44, -1) == GuestInput.EMPTY
                        && stream.poll() == up, "ignore unavailable or implausible queue indices");
        require(stream.offer(press) && stream.offer(up) && stream.offer(30), "batched quick tap");
        require(stream.poll(100, 50) == press && stream.poll(100, 50) == GuestInput.EMPTY
                        && stream.pending() && stream.poll(750000, 74) == GuestInput.EMPTY
                        && stream.poll(764000, 75) == up && stream.poll(764000, 75) == 30,
                "short tap separates reports without reordering keys");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(0, 100) == press && stream.poll(1, 154) == GuestInput.EMPTY
                        && stream.poll(1, 155) == up, "stalled guest release deadline");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(1000, 100) == press && stream.poll(220000, 155) == GuestInput.EMPTY
                        && stream.poll(478272, 198) == up, "slow desktop guest sees 25 ms");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(0, 200) == press && stream.poll(200000, 419) == GuestInput.EMPTY
                        && stream.poll(201000, 599) == GuestInput.EMPTY
                        && stream.poll(202000, 600) == up, "slow guest release bounded");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(0, 100) == press && stream.poll(90000, 155) == GuestInput.EMPTY
                        && stream.poll(90000, 209) == GuestInput.EMPTY
                        && stream.poll(90000, 210) == up, "stall after initial progress");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(0, 100) == press && stream.poll(70000, 155) == GuestInput.EMPTY,
                "deferred single tap");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(70000, 156) == up && stream.poll(70000, 156) == press
                        && stream.poll() == up, "second tap cancels the extension in order");
        stream.offer(press);
        stream.offer(up);
        stream.offer(30);
        require(stream.poll(0, 100) == press && stream.poll(200000, 155) == up
                        && stream.poll(200000, 155) == 30, "a queued key cancels the extension");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(0, 100) == press && stream.poll(200000, 155) == GuestInput.EMPTY
                        && stream.poll() == up, "save drains a deferred release");
        stream.offer(press);
        stream.offer(press | 15);
        stream.offer(up | 15);
        require(stream.poll(100, 200) == press && stream.poll(100, 200) == (press | 15)
                        && stream.poll(100, 200) == (up | 15), "no extra wait on drag");
        stream.offer(press);
        stream.offer(up);
        require(stream.poll(5, 0) == press && stream.poll() == up, "flush releases immediately");
        for (int round = 0; round < 400; ++round) {
            for (int i = 0; i < 240; ++i)
                require(stream.offer(press | i), "absolute input accepted");
            require(stream.offer(up | 239) && stream.poll() == press &&
                    stream.poll() == (press | 239) && stream.poll() == (up | 239) &&
                    stream.poll() == GuestInput.EMPTY, "drag origin, newest position and release");
        }
        int[] order = {press, press | 1, 28, press | 4, up | 4,
                press | Touch.RELATIVE, press | Touch.RELATIVE | 2,
                press | Touch.RELATIVE | 3, up | Touch.RELATIVE};
        for (int event : order) require(stream.offer(event), "mixed input");
        for (int event : order) require(stream.poll() == event, "input order");
        require(stream.offer(press), "press before keyboard input");
        while (stream.remainingCapacity() > 2) require(stream.offer(9), "fill keyboard buffer");
        require(!stream.offer(9) && stream.offer(up), "room for a release");
        Pacer cap = new Pacer(2);
        require(cap.batch(true) == 12000, "batch size");
        require(cap.remaining(100000000L, 100100000L, 12000) == 5900000L, "instruction pacing");
        cap.reset();
        require(cap.remaining(400000000L, 409000000L, 12000) == 0, "slow host");
        require(new Pacer(0).remaining(1, 2, 60000) == 0, "unlimited mode");
        Pacer video = new Pacer(0);
        int frames = 0;
        for (long ns = 0; ns < 10_000_000_000L; ns += 1_500_000L)
            if (video.frame(ns, true, false, false))
                frames++;
        require(frames == 600, "batch rounding must not lower the 60 Hz display rate");
        require(video.frame(20_000_000_000L, true, false, false)
                        && !video.frame(20_000_000_001L, true, false, false),
                "drop missed frames without a burst");
        require(video.frame(20_000_000_002L, true, false, true), "final frame is never skipped");
        Pacer damage = new Pacer(0);
        require(damage.frame(1, true, false, false) && damage.frame(1_000_000, true, false, false, true),
                "first damage bypasses an empty poll");
        require(!damage.frame(1_100_000, true, false, false, true)
                        && damage.frame(2_600_000, true, false, false, true), "bound a busy surface retry");
        damage.presented(2_600_000);
        require(!damage.frame(4_000_000, true, false, false, true)
                        && damage.frame(19_266_667, true, false, false, true), "pace successive GPU frames");
        damage.reset();
        require(damage.frame(4, true, false, false, true), "clear old deadline on resume");
        damage.reset();
        require(damage.frame(1, true, false, false)
                        && damage.frame(16_666_668, true, false, false)
                        && damage.frame(16_766_668, true, false, false, true),
                "cursor-only polls leave the next desktop update eligible");
        video.reset();
        require(video.frame(1, false, false, false) && !video.frame(16_700_000L, false, false, false)
                        && video.frame(16_700_001L, true, false, false),
                "reset and switch to graphics");
        require(video.frame(32_700_000L, true, true, false), "sleeping guest near a frame boundary");
        require(cap.adapt(12000, 12000, 1, false) == 12000 && video.adapt(480000, 480000, 1, true) == 480000,
                "maximum JNI batch");
        require(video.adapt(3000, 3000, 90_000_000L, true) == 1024
                        && video.adapt(24000, 24000, 12_000_000L, true) == 6000
                        && video.adapt(40000, 40000, 1_600_000L, true) == 40000,
                "input latency and minimum JNI batch");
        video.reset();
        long interval = 318176L * 1_000_000_000L / 19_090_912L;
        require(video.idle(0, 5_000_000L, 318176, 1) == interval - 5_000_000L,
                "frame upload already consumed part of timer period");
        require(video.idle(interval + 100000, interval + 300000, 318176, 1) == interval - 300000,
                "do not accumulate timer drift");
        video.running();
        require(video.idle(30, 30, 318176, 8) == interval / 8
                        && video.idle(40, 40, 0, 1) == 12_000_000L
                        && video.idle(60, 60, Long.MAX_VALUE, 1) == 18_000_000L,
                "bound idle times");
        Pacer.Frames history = new Pacer.Frames();
        require(history.count(0) == 0, "empty frame window");
        history.record(0);
        history.record(250);
        history.record(999);
        require(history.count(999) == 3 && history.count(1000) == 2
                        && history.count(1250) == 1 && history.count(1999) == 0,
                "drop stale frames even if no further frame arrives");
        for (int i = 0; i < 400; ++i)
            history.record(2000 + 20L * i);
        require(history.count(2000 + 20L * 399) == 50 && history.count(2000 + 20L * 398) == 50,
                "rolling window wraps and ignores a concurrent newer frame");
        history.reset();
        require(history.count(10000) == 0, "discard history across pause or context loss");
        Pacer.Meter meter = new Pacer.Meter();
        require(meter.due(500) && meter.mips() == -1, "no throughput estimate before first sample");
        meter.sample(500, 20_000_000_000L);
        require(!meter.due(1499) && meter.due(1500), "sample once a second");
        meter.sample(1500, 20_047_000_000L);
        require(meter.mips() == 47 && meter.seconds() == 1, "exclude checkpoint history");
        meter.pause();
        meter.sample(601500, 20_047_000_000L);
        meter.sample(603500, 20_087_000_000L);
        require(meter.mips() == 20 && meter.seconds() == 3, "exclude background and pause");
        System.out.println("Terminal and instruction pacing OK");
    }
}
