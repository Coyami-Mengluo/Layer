package dev.layer.vm;

import android.graphics.Color;
import android.os.*;
import android.view.*;
import android.widget.*;
import java.io.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;

public final class ConsoleActivity extends Ui implements ConsoleView.Send {
    private Guest guest;
    private ConsoleView display;
    private GpuScreen gpu;
    private volatile int online=1;
    private volatile long translated;
    private volatile long draws,graphicsErrors,readbacks;
    private final GuestInput input = new GuestInput();
    private volatile Pacer.Desktop strategy = Pacer.Desktop.DEFAULT;
    private boolean tune, chooseSchedule;
    private final AtomicBoolean posted = new AtomicBoolean();
    private final Pacer.Meter meter = new Pacer.Meter();
    private final Pacer.Gate gate = new Pacer.Gate();
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Runnable refreshRate = new Runnable() {
        @Override public void run() {
            if (!foreground || quit || ended)
                return;
            if (!immersive && !paused && screenShown)
                status();
            ui.postDelayed(this, 500);
        }
    };
    private volatile boolean foreground, paused, quit, ended;
    private volatile boolean saving;
    private boolean restoring;
    private volatile boolean serialInput;
    private volatile boolean screenRequested;
    private boolean screenShown, displaySelected;
    private int pointer;
    private volatile String problem;
    private TextView state;
    private FrameLayout buttons;
    private volatile boolean ready;
    private boolean extra, ctrl, immersive;
    private String title;
    private boolean wasPaused;
    private FrameLayout panel;
    private LinearLayout loading;
    private TextView loadingTitle, loadingInfo;
    private int verifying = -1;
    private static final ExecutorService cpu = Executors.newSingleThreadExecutor();

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        try {
            String id = getIntent().getStringExtra("guest");
            guest = Guest.load(((LayerApp) getApplication()).directory(id));
        } catch (Exception e) {
            toast("无法加载虚拟机");
            finish();
            return;
        }
        tune = guest.gpuMode() == 2 && guest.runningCores() == 2 && guest.maxMips == 0
                && guest.current != null && guest.current.desktop() && Core.profiling();
        if (tune)
            strategy = Pacer.Desktop.restore(getSharedPreferences("desktop-tests", MODE_PRIVATE)
                    .getString(guest.id, ""));
        chooseSchedule = !tune && Pacer.Desktop.canChoose(guest.gpuMode() == 2
                        && guest.current != null && guest.current.installedDesktop(),
                guest.runningCores(), guest.maxMips, guest.canTranslate() && guest.translate,
                Build.SUPPORTED_64_BIT_ABIS.length == 0 ? "" : Build.SUPPORTED_64_BIT_ABIS[0]);
        if (chooseSchedule)
            strategy = Pacer.Desktop.schedule(getSharedPreferences("desktop-schedule", MODE_PRIVATE)
                    .getString(guest.id, ""));
        root();
        sky.setVisibility(View.GONE);
        canvas.setBackgroundColor(0xff03060d);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        display = new ConsoleView(this, this, guest.lab64);
        if(guest.gl && guest.hasDisplay())
            gpu=new GpuScreen(this,guest.screenWidth,guest.screenHeight,guest.gpuMode()==2);
        serialInput = guest.direct();
        restoring = guest.sleeping();
        screenRequested = guest.hasDisplay()
                && (guest.output == Guest.SCREEN || (guest.androidX86 && guest.bootMode() == 1));
        title = guest.name;
        if (guest.fullScreen)
            canvas.post(() -> {
                if (!isFinishing() && !isDestroyed())
                    setFull(true);
            });
        cpu.execute(this::execute);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if(gpu!=null)gpu.onResume();
        foreground = true;
        if (gpu != null && guest.gpuMode() == 2) {
            gpu.resetRates();
            ui.post(refreshRate);
        }
        gate.signal();
    }

    @Override
    protected void onPause() {
        if (display != null)
            display.cancelContact();
        foreground = false;
        ui.removeCallbacks(refreshRate);
        if(gpu!=null)gpu.onPause();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        quit = true;
        gate.signal();
        super.onDestroy();
    }

    @Override
    public void onBackPressed() {
        if (saving)
            return;
        if (panel != null)
            closePanel();
        else if (immersive)
            setFull(false);
        else
            menu();
    }

    @Override
    protected void resized() {
        if (guest == null || display == null)
            return;
        layoutPanel();
        if (display.getParent() != null)
            ((ViewGroup) display.getParent()).removeView(display);
        if(gpu!=null && gpu.getParent()!=null)
            ((ViewGroup)gpu.getParent()).removeView(gpu);
        content.removeAllViews();
        LinearLayout main = col();
        content.addView(main, at(MATCH, MATCH, Gravity.CENTER));
        if (!immersive) {
            LinearLayout bar = row();
            pad(bar, 12, 0, 10, 0);
            add(main, bar, MATCH, height() < 420 ? 49 : 62);
            add(bar, small("back", "退出", this::menu), 44, 44);
            gap(bar, 4);
            LinearLayout labels = col();
            stretch(bar, labels, 0, WRAP);
            add(labels, label(guest.name, 16, 650, PAPER), MATCH, WRAP);
            state = label("", 11, 500, MIST);
            state.setSingleLine(true);
            state.setEllipsize(android.text.TextUtils.TruncateAt.END);
            add(labels, state, MATCH, WRAP);
            status();
            if (tune) {
                TextView mode = center(strategy.label + " ›", 13, 600, PAPER);
                mode.setBackground(fill(0xff182338, 12));
                click(mode, "切换桌面测试策略", () -> {
                    if (!ready || ended || display.touchActive()) return;
                    strategy = strategy.next();
                    mode.setText(strategy.label + " ›");
                    getSharedPreferences("desktop-tests", MODE_PRIVATE)
                            .edit().putString(guest.id, strategy.name()).apply();
                });
                add(bar, mode, 67, 37);
                gap(bar, 4);
            }
            add(bar, small("keyboard", "键盘", display::keyboard), 43, 44);
            add(bar, small("screen", "全屏", () -> setFull(true)), 43, 44);
            add(bar, small("more", "控制", this::menu), 43, 44);
        }
        FrameLayout screen = new FrameLayout(this);
        stretch(main, screen, MATCH, 0);
        if(gpu!=null)screen.addView(gpu,at(MATCH,MATCH,Gravity.CENTER));
        screen.addView(display, at(MATCH, MATCH, Gravity.CENTER));
        if (!ready && !ended) {
            loading = box(LinearLayout.VERTICAL, Gravity.CENTER);
            add(loading, new Prism(this, guest.kind, true), 76, 70);
            gap(loading, 12);
            loadingTitle = center(loadingText(), 16, 600, PAPER);
            add(loading, loadingTitle, MATCH, WRAP);
            gap(loading, 8);
            loadingInfo = center(bootInfo(), 13, 450, MIST);
            add(loading, loadingInfo, MATCH, WRAP);
            gap(loading, 21);
            ProgressBar bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
            bar.setIndeterminate(true);
            bar.setIndeterminateTintList(android.content.res.ColorStateList.valueOf(BLUE));
            add(loading, bar, 136, 5);
            screen.addView(loading, at(MATCH, MATCH, Gravity.CENTER));
        }
        if (!immersive) {
            buttons = new FrameLayout(this);
            add(main, buttons, MATCH, 53);
            shortcuts();
        } else {
            FrameLayout.LayoutParams p = at(44, 44, Gravity.TOP | Gravity.END);
            p.setMargins(0, dp(5), dp(5), 0);
            View toggle = circle("more", "退出全屏", () -> setFull(false));
            toggle.setAlpha(.67f);
            content.addView(toggle, p);
        }
        display.requestFocus();
    }

    private View small(String glyph, String name, Runnable click) {
        FrameLayout v = new FrameLayout(this);
        v.addView(icon(glyph, PAPER), at(22, 22, Gravity.CENTER));
        click(v, name, click);
        return v;
    }

    private void setFull(boolean full) {
        immersive = full;
        if (Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController c = getWindow().getInsetsController();
            if (c != null) {
                c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                if (full)
                    c.hide(WindowInsets.Type.systemBars());
                else
                    c.show(WindowInsets.Type.systemBars());
            }
        } else {
            int flags = View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION;
            if (full)
                flags |= View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY;
            getWindow().getDecorView().setSystemUiVisibility(flags);
        }
        resized();
    }

    private void shortcuts() {
        if (buttons == null)
            return;
        buttons.removeAllViews();
        HorizontalScrollView scroll = new HorizontalScrollView(this);
        scroll.setHorizontalScrollBarEnabled(false);
        scroll.setFillViewport(true);
        buttons.addView(scroll, at(MATCH, MATCH, Gravity.BOTTOM));
        LinearLayout row = box(LinearLayout.HORIZONTAL, Gravity.CENTER);
        scroll.addView(row);
        pad(row, 6, 4, 6, 5);
        if (extra) {
            shortcut(row, "ABC", () -> {
                extra = false;
                shortcuts();
            });
            shortcut(row, "粘贴", this::paste);
            shortcut(row, "Del", () -> special(KeyEvent.KEYCODE_FORWARD_DEL));
            for (int f = 0; f < 12; f++) {
                final int num = f;
                shortcut(row, "F" + (f + 1), () -> special(KeyEvent.KEYCODE_F1 + num));
            }
        } else {
            shortcut(row, "Esc", () -> type("\u001b"));
            shortcut(row, "Tab", () -> type("\t"));
            shortcut(row, ctrl ? "Ctrl •" : "Ctrl", () -> {
                ctrl = !ctrl;
                shortcuts();
            });
            shortcut(row, "←", () -> special(KeyEvent.KEYCODE_DPAD_LEFT));
            shortcut(row, "↑", () -> special(KeyEvent.KEYCODE_DPAD_UP));
            shortcut(row, "↓", () -> special(KeyEvent.KEYCODE_DPAD_DOWN));
            shortcut(row, "→", () -> special(KeyEvent.KEYCODE_DPAD_RIGHT));
            shortcut(row, "↵", () -> type("\r"));
            shortcut(row, "Fn", () -> {
                extra = true;
                shortcuts();
            });
            if (width() >= 510)
                shortcut(row, "Del", () -> special(KeyEvent.KEYCODE_FORWARD_DEL));
        }
    }

    private void shortcut(LinearLayout row, String label, Runnable action) {
        int cells = width() >= 510 ? 10 : 9;
        int keyWidth = extra ? 44 : Math.min(62, Math.max(31, (width() - 12) / cells - 4));
        TextView v = center(label, Math.min(14, keyWidth * .35f), 600, PAPER);
        v.setBackground(fill(0xff182338, 12));
        click(v, label, action);
        add(row, v, keyWidth, 41);
        gap(row, 4);
    }

    private void status() {
        if (state != null) {
            String text = ended ? "已停止"
                    : saving    ? "正在休眠…"
                    : paused    ? "已暂停"
                    : ready     ? "正在运行"
                    : restoring ? "正在恢复…"
                                : "正在启动…";
            boolean showRate = screenShown && ready && !ended && !paused && !saving
                    && gpu != null && gpu.direct();
            if (showRate) {
                int frames = gpu.drawn(SystemClock.uptimeMillis());
                text = frames == 0 ? "1 秒无新帧" : frames + " 帧/秒";
            }
            if (guest.hasDisplay() && ready && !ended)
                text += screenShown ? "  ·  " + guest.screenWidth + "×" + guest.screenHeight : "  ·  串口";
            if (screenShown && pointer != Touch.NONE && !ended)
                text += pointer == Touch.DIRECT   ? "  ·  直接触摸"
                        : pointer == Touch.TABLET ? "  ·  触摸"
                                                  : "  ·  触控板";
            if (!text.contentEquals(state.getText()))
                state.setText(text);
        }
    }

    private void closePanel() {
        if (panel == null || saving)
            return;
        canvas.removeView(panel);
        panel = null;
        if (gpu != null)
            gpu.resetRates();
        paused = wasPaused;
        gate.signal();
        status();
        if (display != null)
            display.requestFocus();
    }

    private void layoutPanel() {
        if (panel != null)
            panel.setPadding(left + dp(14), top + dp(12), right + dp(14), bottom + dp(12));
    }

    private void menu() {
        if (ended) {
            if (problem == null)
                finish();
            return;
        }
        if (panel != null)
            return;
        display.cancelContact();
        wasPaused = paused;
        paused = true;
        long sampleTime = SystemClock.uptimeMillis();
        status();
        getSystemService(android.view.inputmethod.InputMethodManager.class)
                .hideSoftInputFromWindow(canvas.getWindowToken(), 0);
        panel = new FrameLayout(this);
        panel.setBackgroundColor(0x9a02050c);
        layoutPanel();
        panel.setOnClickListener(v -> closePanel());
        LinearLayout inner = col();
        pad(inner, 19, 17, 19, 19);
        LinearLayout header = row();
        add(inner, header, MATCH, 47);
        stretch(header, label(title, 20, 650, PAPER), 0, WRAP);
        add(header, circle("close", "返回", this::closePanel), 40, 40);
        gap(inner, 4);
        add(inner,
                label(guest.arch() + (guest.runningCores()>1?"   ·   "+online+"/"+guest.runningCores()+" 核":"") + "   ·   " + guest.ram + " MiB"
                                + (guest.maxMips > 0 ? "   ·   ≤ " + guest.maxMips + " MIPS" : ""),
                        13, 500, MIST),
                MATCH, WRAP);
        if(guest.hasDisplay()){
            gap(inner,5);
            String draw=gpu!=null && gpu.available()?(gpu.device()==null?"OpenGL ES 初始化中":"OpenGL ES"):"兼容显示";
            String card=guest.gpuMode()==2?"VirtIO 3D":guest.useVirtioGpu()?"VirtIO 2D":"帧缓冲";
            boolean stream = gpu!=null && gpu.direct();
            if(stream)draw="GPU 直连";
            add(inner,label(card+"   ·   "+draw,13,500,MIST),MATCH,WRAP);
            if (stream && screenShown && !wasPaused) {
                gap(inner, 5);
                add(inner, label("暂停前 1 秒   ·   提交 " + gpu.submitted(sampleTime)
                        + " 帧   ·   绘制 " + gpu.drawn(sampleTime) + " 帧", 13, 500, MIST), MATCH, WRAP);
            }
            if(guest.gpuMode()==2 && ready) {
                gap(inner,5);
                String faults=graphicsErrors>0?"   ·   "+graphicsErrors+" 次请求失败":"";
                add(inner,label("绘制 "+draws+"   ·   回读 "+readbacks+faults,13,500,MIST),MATCH,WRAP);
            }
        }
        if (meter.mips() >= 0) {
            long t = meter.seconds();
            gap(inner, 5);
            String duration =
                    String.format(java.util.Locale.ROOT, "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
            String backend=!guest.canTranslate()?"":!guest.translate || translated<0?"   ·   解释执行":translated>0?"   ·   动态翻译":"";
            add(inner, label("本次运行 " + duration + "   ·   " + meter.mips() + " MIPS"+backend, 13, 500, MIST),
                    MATCH, WRAP);
        }
        gap(inner, 20);
        add(inner, button(wasPaused ? "play" : "pause", wasPaused ? "继续运行" : "暂停运行", true, () -> {
            wasPaused = !wasPaused;
            closePanel();
        }), MATCH, 48);
        if (chooseSchedule && ready) {
            gap(inner, 9);
            add(inner, button(null, strategy.turns ? "切换到双核并行" : "切换到双核轮转", false, () -> {
                strategy = strategy.otherSchedule();
                getSharedPreferences("desktop-schedule", MODE_PRIVATE)
                        .edit().putString(guest.id, strategy.name()).apply();
                closePanel();
            }), MATCH, 48);
        }
        if (guest.hasDisplay()) {
            gap(inner, 9);
            String action = screenRequested ? "切换到串口" : "切换到虚拟屏幕";
            add(inner, button(null, action, false, () -> {
                displaySelected = true;
                screenRequested = !screenRequested;
                ctrl = false;
                shortcuts();
                closePanel();
            }), MATCH, 48);
        }
        if (ready && guest.gpuMode()!=2) {
            gap(inner, 9);
            add(inner, button(null, "休眠并退出", false, this::hibernate), MATCH, 48);
        }
        gap(inner, 9);
        add(inner, button(null, "重新启动", false, () -> stop(true)), MATCH, 48);
        gap(inner, 7);
        LinearLayout off = box(LinearLayout.HORIZONTAL, Gravity.CENTER);
        int red = 0xffffb1ad;
        add(off, icon("power", red), 20, 20);
        gap(off, 6);
        add(off, label("关闭虚拟机", 16, 550, red), WRAP, WRAP);
        click(off, "关闭虚拟机", () -> stop(false));
        add(inner, off, MATCH, 45);
        ScrollView card = scroll(inner);
        glass(card, 28, 2);
        card.setClickable(true);
        panel.addView(card, at(Math.min(410, Math.max(200, width() - 32)), WRAP, Gravity.CENTER));
        canvas.addView(panel, at(MATCH, MATCH, Gravity.CENTER));
        card.setAlpha(.25f);
        card.setTranslationY(dp(12));
        card.animate().translationY(0).alpha(1).setDuration(165).start();
    }

    private void hibernate() {
        if (!ready || saving || ended || panel == null)
            return;
        panel.removeAllViews();
        LinearLayout info = box(LinearLayout.VERTICAL, Gravity.CENTER);
        glass(info, 28, 2);
        info.setClickable(true);
        add(info, center("正在休眠…", 17, 600, PAPER), MATCH, WRAP);
        gap(info, 18);
        ProgressBar bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setIndeterminate(true);
        bar.setIndeterminateTintList(android.content.res.ColorStateList.valueOf(BLUE));
        add(info, bar, 150, 5);
        panel.addView(info, at(Math.min(280, width() - 32), 126, Gravity.CENTER));
        saving = true;
        gate.signal();
        status();
    }

    private void stop(boolean restart) {
        quit = true;
        gate.signal();
        ended = true;
        if (restart) {
            android.content.Intent again = getIntent();
            finish();
            startActivity(again);
        } else
            finish();
    }

    // Report activity even if the queue drains or a tap release must wait.
    private boolean sendPending(long handle, int limit, int moveMs) throws IOException {
        if (!input.pending())
            return false;
        boolean pace = !saving && guest.gpuMode() == 2 && guest.current != null && guest.current.desktop();
        long ticks = pace ? Core.ticks(handle) : -1;
        int index = pace ? Core.touchIndex(handle) : -1;
        long ms = pace ? SystemClock.uptimeMillis() : 0;
        for (int i = 0; i < limit; ++i) {
            int code = input.poll(ticks, ms, index, moveMs);
            if (code == GuestInput.EMPTY)
                break;
            if (code < 0) {
                Core.contact(handle, code);
            } else {
                Core.key(handle, code >> 8, code & 255, true);
                Core.key(handle, code >> 8, code & 255, false);
            }
        }
        return true;
    }

    private String loadingText() {
        return verifying >= 0 ? "正在校验原盘  " + verifying + "%"
                              : (restoring ? "正在恢复 " : "正在启动 ") + guest.name;
    }

    private String bootInfo() {
        if (meter.mips() < 0)
            return guest.arch() + "   ·   " + guest.ram + " MiB";
        long seconds = meter.seconds();
        return String.format(java.util.Locale.ROOT, "%s   ·   %d:%02d   ·   %d MIPS",
                guest.arch(), seconds / 60, seconds % 60, meter.mips());
    }

    private boolean progress(int percent) {
        if (quit)
            return false;
        ui.post(() -> {
            verifying = percent;
            if (!quit && loadingTitle != null)
                loadingTitle.setText(loadingText());
        });
        return true;
    }

    private void execute() {
        long handle = 0;
        FrameHints hints = Build.VERSION.SDK_INT >= 31 && guest.gpuMode() == 2
                && guest.maxMips == 0 ? new FrameHints() : null;
        try {
            android.app.ActivityManager info = getSystemService(android.app.ActivityManager.class);
            android.app.ActivityManager.MemoryInfo mem = new android.app.ActivityManager.MemoryInfo();
            info.getMemoryInfo(mem);
            int w = guest.hasDisplay() ? guest.screenWidth : 0;
            int h = guest.hasDisplay() ? guest.screenHeight : 0;
            if (mem.availMem - mem.threshold < ((long) guest.ram << 20) + 12L * w * h)
                throw new IOException("可用内存不足，请调低虚拟机内存");
            // The installation medium can have unrelated custom arguments or an
            // external initrd. The target disk supplies its own kernel and root.
            String args = guest.fromDisk ? "" : guest.params;
            if (!guest.fromDisk && !guest.externalInitrd && !guest.customParams && !guest.sleeping()
                    && guest.current != null && guest.current.liveDesktop()) {
                args = VerifiedMedia.trial(new File(guest.dir, "base"), args, this::progress);
                if (!progress(-1))
                    return;
            }
            handle = Core.open(guest.bootFolder().getPath(), guest.ram, guest.fromDisk,
                    !guest.fromDisk && guest.externalInitrd, args, w, h, guest.output == Guest.SCREEN,
                    guest.target(), guest.entry,guest.runningCores(),guest.gpuMode(),guest.canTranslate() && guest.translate);
            int[] video = null;
            boolean lastGl=false;
            boolean seenScreen = false;
            // Direct boot keeps display source 1 for the whole session,
            // even when the user switches between serial and the framebuffer.
            final boolean directBoot = Core.display(handle) == 1;
            serialInput = directBoot;
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DISPLAY);
            Pacer pacer = new Pacer(guest.maxMips, guest.arm64 && !guest.fromDisk);
            Terminal serial = new Terminal(guest.columns);
            boolean restored = guest.sleeping();
            if (restored) {
                int bits = Hibernation.load(guest, handle, serial);
                seenScreen = w > 0 && (bits & Terminal.SCREEN_SEEN) != 0;
                screenRequested = w > 0 && (bits & Terminal.SCREEN_REQUESTED) != 0;
            }
            // Keep the serial boot log visible until the ARM guest submits a
            // real VirtIO frame. A user selection or restored view always wins.
            boolean awaitPanel = !restored && "harmony4".equals(guest.id) && guest.output == Guest.BOTH
                    && guest.useVirtioGpu();
            int batch = pacer.batch(serialInput && !screenRequested);
            int lastMode = restored ? -2 : -1, lastPointer = -1;
            boolean queueSeen = false;
            final boolean paceDesktop = guest.gpuMode() == 2 && guest.current != null
                    && guest.current.desktop() && guest.maxMips == 0;
            long inputUntil = 0;
            while (!quit || saving) {
                if (saving) {
                    try {
                        sendPending(handle, 1024, 108);
                        Hibernation.save(guest, handle, serial.freeze(screenRequested, seenScreen));
                        break;
                    } catch (IOException e) {
                        saving = false;
                        ui.post(() -> {
                            if (!quit) {
                                closePanel();
                                toast(LayerApp.message(e));
                            }
                        });
                        continue;
                    }
                }
                if (!foreground || paused) {
                    if (hints != null) hints.close();
                    pacer.reset();
                    inputUntil = 0;
                    meter.pause();
                    gate.await(() -> !quit && !saving && (!foreground || paused));
                    batch = Math.min(batch, pacer.batch(directBoot && !screenRequested));
                    continue;
                }
                if (restored) {
                    Hibernation.consume(guest);
                    restored = false;
                }
                Pacer.Desktop policy = paceDesktop && draws > 0 ? strategy : Pacer.Desktop.BASE;
                boolean activity = sendPending(handle, guest.direct() || serialInput ? 128 : 8, policy.moveMs)
                        || display.touchActive();
                long start = System.nanoTime();
                int budget = pacer.budget(batch, start, activity);
                long count = guest.maxMips > 0 ? Core.count(handle) : 0;
                if (paceDesktop && activity && draws > 0)
                    inputUntil = start + 160_000_000L;
                int boost = inputUntil != 0 && start < inputUntil ? policy.boost : 0;
                int runState = Core.run(handle, budget, guest.idleScale, boost, policy.turns,
                        policy.moveMs, policy != Pacer.Desktop.CONTROL);
                int result = runState & Core.RUN_STATUS;
                if (awaitPanel && (runState & Core.ARM_SCANOUT) != 0) {
                    awaitPanel = false;
                    ui.post(() -> {
                        if (!quit && !displaySelected) screenRequested = true;
                    });
                }
                long finished = System.nanoTime();
                int source = directBoot ? 1 : Core.display(handle);
                boolean showVideo = source == 1 && w>0 && screenRequested;
                boolean animated = source == 2 || showVideo;
                if (result == 0) {
                    pacer.running();
                    batch = pacer.adapt(batch, budget, finished - start, animated);
                }
                long now = SystemClock.uptimeMillis();
                if (meter.due(now)){
                    meter.sample(now, Core.count(handle));
                    online=Core.online(handle);
                    translated=Core.translated(handle);
                    if (!ready && meter.mips() >= 0)
                        ui.post(() -> {
                            if (!quit && !ready && loadingInfo != null)
                                loadingInfo.setText(bootInfo());
                        });
                    if(guest.gpuMode()==2) {
                        if (hints != null) hints.update(this, handle);
                        if (!queueSeen && Core.queued(handle) > 0) {
                            android.util.Log.i("LayerHints", "Deferred GPU queue active");
                            queueSeen = true;
                        }
                        draws=Core.draws(handle);
                        readbacks=Core.readbacks(handle);
                        graphicsErrors=Core.graphicsErrors(handle);
                    }
                }
                boolean damage = showVideo && (runState & Core.DISPLAY_DIRTY) != 0;
                boolean presented = false;
                if (!posted.get() && pacer.frame(finished, animated, result == 1, result >= 2, damage)) {
                    byte[] data = Core.frame(handle);
                    if (source == 1 && data != null) {
                        serial.receive(data);
                        if (serial.requestedCursor)
                            for (char ch : serial.queryReply().toCharArray())
                                Core.key(handle, 0, ch, true);
                    }
                    // Keep the terminal alive even while showing graphics. A kernel
                    // without an LFB driver still has its original serial console.
                    boolean refresh=seenScreen && lastMode!=3;
                    boolean gl=showVideo && gpu!=null && gpu.available();
                    int changed=gl?gpu.stage(handle,refresh,result>=2):0;
                    if(showVideo && (!gl || changed<0)){
                        gl=false;
                        if(video==null)video=new int[w*h];
                        changed=Core.video(handle,video,refresh||lastGl);
                    }
                    final int rows=changed;
                    final int[] bitmap=video;
                    final GpuScreen surface=gl?gpu:null;
                    if (rows != 0) {
                        presented = showVideo;
                        pacer.presented(finished);
                        seenScreen = true;
                    }
                    int mode = showVideo && seenScreen ? 3 : source;
                    int pointerMode = mode == 3 ? Core.pointer(handle) : Touch.NONE;
                    if (mode == 3 ? (rows != 0 && (!gl || lastMode!=3 || lastGl!=gl)) || lastPointer != pointerMode
                                  : data != null || (mode == 1 && (lastMode == 3 || lastMode == -2))) {
                        lastMode = mode;
                        lastGl=gl;
                        lastPointer = pointerMode;
                        byte[] frame = mode == 1 ? serial.copy() : data;
                        posted.set(true);
                        ui.post(() -> {
                            if (!quit) {
                                if (mode == 3 && rows != 0)
                                    display.video(bitmap, w, h, rows, surface);
                                else if (mode != 3)
                                    display.render(mode, frame);
                                if (screenShown != (mode == 3) || pointerMode != pointer) {
                                    screenShown = mode == 3;
                                    serialInput = mode == 1;
                                    pointer = pointerMode;
                                    display.pointer(pointer);
                                    status();
                                }
                                if (!ready) {
                                    ready = true;
                                    restoring = false;
                                    status();
                                    if (loading != null) {
                                        loading.setVisibility(View.GONE);
                                        loading = null;
                                        loadingInfo = loadingTitle = null;
                                    }
                                }
                            }
                            posted.set(false);
                        });
                    }
                }
                if (hints != null) hints.sample(System.nanoTime() - start, presented, result != 0);
                if (result >= 2) {
                    if (result == 3)
                        title = "来宾请求重启";
                    break;
                }
                if (result == 1) {
                    long ticks = guest.canTranslate() ? Core.idleTicks(handle) : 0;
                    long sleep = pacer.idle(start, System.nanoTime(), ticks, guest.idleScale);
                    input.idle(sleep);
                } else if (guest.maxMips > 0) {
                    long remaining = pacer.remaining(start, System.nanoTime(), Core.count(handle) - count);
                    if (remaining > 100000)
                        java.util.concurrent.locks.LockSupport.parkNanos(remaining);
                }
            }
        } catch (Exception e) {
            problem = e.getMessage() == null ? "无法启动镜像" : e.getMessage();
        } finally {
            if (hints != null) hints.close();
            if (handle != 0)
                Core.close(handle);
            ended = true;
            ui.post(() -> {
                if (quit || isFinishing() || isDestroyed())
                    return;
                status();
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                if (problem == null)
                    finish();
                else
                    new android.app.AlertDialog.Builder(this)
                            .setTitle("运行中断")
                            .setMessage(problem)
                            .setPositiveButton("返回", (d, i) -> finish())
                            .setOnCancelListener(d -> finish())
                            .show();
            });
        }
    }

    private void send(int scan, int ch) {
        if (screenShown)
            scan |= 0x1000;
        if (!paused && !ended && input.remainingCapacity() > 2)
            input.offer((scan << 8) | (ch & 255));
    }

    @Override
    public void contact(int event) {
        if (!ended && ((event & Touch.CONTACT) == 0 || (!paused && input.remainingCapacity() > 2)))
            input.offer(event);
    }

    @Override
    public void paste() {
        try {
            pasteText(clipboardText());
        } catch (IllegalArgumentException e) {
            toast(e.getMessage());
        }
    }

    @Override
    public void pasteText(String text) {
        try {
            String line = PasteText.console(text);
            if (!guest.direct() && !serialInput && line.length() > 120) {
                toast("BIOS 键盘每次最多粘贴 120 个字符");
                return;
            }
            if (!ready || paused || ended || input.remainingCapacity() < line.length() + 2) {
                toast("当前无法粘贴，请稍后再试");
                return;
            }
            ctrl = false;
            shortcuts();
            type(line);
        } catch (IllegalArgumentException e) {
            toast(e.getMessage());
        }
    }

    @Override
    public void type(String value) {
        final String plain = "  1234567890-=\b\tqwertyuiop[]\r asdfghjkl;'\u0060 \\zxcvbnm,./";
        final String shift = "  !@#$%^&*()_+\b\tQWERTYUIOP{}\r ASDFGHJKL:\"~ |ZXCVBNM<>?";
        for (int i = 0; i < value.length() && i < 1000; i++) {
            int ch = value.charAt(i);
            if (ch == '\n')
                ch = '\r';
            if (ch > 127) {
                toast("当前来宾使用英文键盘");
                break;
            }
            int scan = ch == 27 ? 1 : ch == 32 ? 57 : plain.indexOf(ch);
            if (scan < 0) {
                scan = shift.indexOf(ch);
                if (screenShown && scan >= 0)
                    scan |= 0x200;
            }
            if (ctrl) {
                if (screenShown && scan >= 0)
                    scan |= 0x400;
                ch &= 31;
                ctrl = false;
                shortcuts();
            }
            send(Math.max(0, scan), ch);
        }
    }

    private void nav(int scan, String sequence) {
        if (serialInput)
            type("\033[" + sequence);
        else
            send(screenShown && scan >= 71 && scan <= 83 ? 0x100 | scan : scan, 0);
    }

    @Override
    public void special(int k) {
        switch (k) {
            case KeyEvent.KEYCODE_ENTER:
            case KeyEvent.KEYCODE_NUMPAD_ENTER:
                type("\r");
                break;
            case KeyEvent.KEYCODE_DEL:
                type("\b");
                break;
            case KeyEvent.KEYCODE_TAB:
                type("\t");
                break;
            case KeyEvent.KEYCODE_ESCAPE:
                type("\033");
                break;
            case KeyEvent.KEYCODE_DPAD_LEFT:
                nav(75, "D");
                break;
            case KeyEvent.KEYCODE_DPAD_RIGHT:
                nav(77, "C");
                break;
            case KeyEvent.KEYCODE_DPAD_UP:
                nav(72, "A");
                break;
            case KeyEvent.KEYCODE_DPAD_DOWN:
                nav(80, "B");
                break;
            case KeyEvent.KEYCODE_FORWARD_DEL:
                nav(83, "3~");
                break;
            case KeyEvent.KEYCODE_MOVE_HOME:
                nav(71, "H");
                break;
            case KeyEvent.KEYCODE_MOVE_END:
                nav(79, "F");
                break;
            case KeyEvent.KEYCODE_PAGE_UP:
                nav(73, "5~");
                break;
            case KeyEvent.KEYCODE_PAGE_DOWN:
                nav(81, "6~");
                break;
            default:
                if (k >= KeyEvent.KEYCODE_F1 && k <= KeyEvent.KEYCODE_F12) {
                    int i = k - KeyEvent.KEYCODE_F1;
                    int[] keys = {11, 12, 13, 14, 15, 17, 18, 19, 20, 21, 23, 24};
                    nav(i < 10 ? 59 + i : 87 + i - 10, keys[i] + "~");
                }
        }
    }
}
