package dev.layer.vm;

import android.content.*;
import android.graphics.*;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.*;
import android.text.InputFilter;
import android.text.InputType;
import android.view.*;
import android.widget.*;
import java.io.*;
import java.util.*;

public final class LibraryActivity extends Ui {
    private LayerApp app;
    private Guest active;
    private String remembered, initrdTarget;
    private FrameLayout overlay;
    private boolean editing;
    private String overlayKind = "";
    private int lastWidth, lastHeight;
    private TextView progressLabel;
    private ProgressBar progress;
    private int scrollY;
    private ScrollView libraryScroll;
    private boolean wasBusy;
    private boolean openingGraphics;

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        app = (LayerApp) getApplication();
        root();
        remembered = getSharedPreferences("display", 0).getString("last", "lab");
        if (state != null)
            initrdTarget = state.getString("initrdTarget");
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putString("initrdTarget", initrdTarget);
    }

    @Override
    protected void onResume() {
        super.onResume();
        app.listener = this::update;
        // The console may have created or consumed a resume record.
        if (width() > 0 && active != null && !app.busy)
            drawLibrary();
        if (width() > 0)
            update();
    }

    @Override
    protected void onPause() {
        app.listener = null;
        super.onPause();
    }

    @Override
    protected void resized() {
        if (lastWidth != width() || lastHeight != height()) {
            lastWidth = width();
            lastHeight = height();
            if (overlay != null)
                positionSheet();
            drawLibrary();
        }
        update();
    }

    private void update() {
        if (isFinishing() || width() <= 0)
            return;
        if (app.busy && !app.loading)
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else
            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (wasBusy != app.busy || active == null) {
            wasBusy = app.busy;
            drawLibrary();
        }
        if (app.busy && !app.loading) {
            if (!overlayKind.equals("progress"))
                importProgress();
            long done = app.done, total = app.total;
            progress.setIndeterminate(total == 0);
            if (total > 0)
                progress.setProgress((int) Math.min(1000, done * 1000.0 / total));
            progressLabel.setText(Guest.bytes(done) + (total > 0 ? "  /  " + Guest.bytes(total) : ""));
            return;
        }
        if (overlayKind.equals("progress"))
            closeSheet();
        if (app.problem != null) {
            String reason = app.problem;
            app.problem = null;
            LinearLayout c = sheet("未能导入", "problem");
            add(c, body(reason), MATCH, WRAP);
            gap(c, 20);
            add(c, button(null, "知道了", true, this::closeSheet), MATCH, 48);
        } else if (app.staged != null && !editing)
            configure(app.staged, true);
        else if (app.notice != null) {
            toast(app.notice);
            app.notice = null;
            drawLibrary();
        }
    }

    private void remember(Guest vm) {
        remembered = vm.id;
        active = vm;
        getSharedPreferences("display", 0).edit().putString("last", remembered).apply();
    }

    private void select(Guest vm) {
        if (app.busy)
            return;
        remember(vm);
        scrollY = 0;
        if (libraryScroll != null)
            libraryScroll.scrollTo(0, 0);
        drawLibrary();
    }

    private void launch(Guest vm) {
        if (app.busy)
            return;
        if (vm.gpuMode()==2 && !app.supports3d()) {
            toast("3D 需要 OpenGL ES 3.0，请改用 VirtIO 2D");
            return;
        }
        // Keep an exact CPU count alongside the policy. A suspended VM must
        // always resume with the same APIC IDs, even on a different cpuset.
        if (vm.autoCores && vm.canTranslate() && !vm.sleeping()) {
            int previous=vm.cores;
            vm.cores=app.cpuPlan().recommend(vm.current,vm.ram);
            if (vm.cores!=previous) {
                try {
                    vm.save();
                } catch (IOException e) {
                    vm.cores=previous;
                    toast(LayerApp.message(e));
                    return;
                }
            }
        }
        remember(vm);
        startActivity(new Intent(this, ConsoleActivity.class).putExtra("guest", vm.id));
    }

    private void drawLibrary() {
        if (libraryScroll != null)
            scrollY = libraryScroll.getScrollY();
        content.removeAllViews();
        Guest now = app.find(remembered);
        active = now != null ? now : app.machines.isEmpty() ? null : app.machines.get(0);
        int w = width(), h = height();
        boolean wide = w >= 710 && h > 330;
        int margin = w >= 810 ? 32 : w >= 480 ? 24 : w < 340 ? 14 : 20;
        LinearLayout page = col();
        pad(page, margin, 0, margin, 0);
        content.addView(page, at(w > 1140 ? 1140 : MATCH, MATCH, Gravity.CENTER_HORIZONTAL));
        LinearLayout bar = row();
        int barSize = h < 490 ? 56 : h < 645 ? 62 : 78;
        add(page, bar, MATCH, barSize);
        add(bar, new Prism(this, 1, true), 36, 36);
        gap(bar, 8);
        TextView brand = label("Layer", 30, 750, PAPER);
        brand.setLetterSpacing(-.048f);
        add(bar, brand, WRAP, WRAP);
        spring(bar);
        add(bar, circle("gear", "设置", this::preferences), 44, 44);
        if (active == null) {
            TextView title = center(app.loading ? "正在载入…" : "还没有虚拟机", 16, 500, MIST);
            stretch(page, title, MATCH, 0);
            if (!app.busy) {
                add(page, button("plus", "导入镜像", true, this::choose), MATCH, 52);
                gap(page, 20);
            }
            return;
        }
        if (wide) {
            LinearLayout both = row();
            stretch(page, both, MATCH, 0);
            int colSize = Math.min((int) (Math.min(w, 1140) * .365), 370);
            LinearLayout leftList = col();
            libraryScroll = scroll(leftList);
            pad(libraryScroll, 0, 4, 0, 20);
            add(both, libraryScroll, colSize, MATCH);
            gap(both, 24);
            list(leftList, true);
            LinearLayout rightDetail = col();
            int heroHeight = Math.min(480, Math.max(h - barSize - 48, 320));
            rightDetail.addView(hero(active, heroHeight), lp(MATCH, heroHeight));
            ScrollView rightScroll = scroll(rightDetail);
            pad(rightScroll, 0, 5, 0, 20);
            stretch(both, rightScroll, 0, MATCH);
        } else {
            LinearLayout inner = col();
            int heroHeight = Math.max(255, Math.min(408, (int) (h * .473)));
            if (getResources().getConfiguration().fontScale > 1.2f)
                heroHeight += 24;
            add(inner, hero(active, heroHeight), MATCH, heroHeight);
            gap(inner, h > 700 ? 25 : 18);
            list(inner, false);
            gap(inner, 20);
            libraryScroll = scroll(inner);
            stretch(page, libraryScroll, MATCH, 0);
        }
        int prev = scrollY;
        ScrollView sv = libraryScroll;
        sv.post(() -> {
            if (libraryScroll == sv)
                sv.scrollTo(0, prev);
        });
    }

    private View hero(Guest g, int height) {
        FrameLayout hero = new FrameLayout(this);
        glass(hero, 35, 4);
        LinearLayout main = box(LinearLayout.VERTICAL, Gravity.CENTER_HORIZONTAL);
        boolean shortCard = height < 305;
        pad(main, 19, shortCard ? 13 : 19, 19, shortCard ? 13 : 18);
        hero.addView(main, at(MATCH, MATCH, Gravity.CENTER));
        final Prism art = new Prism(this, Prism.familyOf(g), false);
        stretch(main, art, MATCH, 0);
        gap(main, 5);
        add(main, center(g.name, 26, 700, PAPER), MATCH, WRAP);
        gap(main, 5);
        add(main, center(g.summary(), 13, 500, 0xffd4def6), MATCH, WRAP);
        gap(main, shortCard ? 13 : 21);
        boolean sleeping = g.sleeping();
        add(main, button("play", sleeping ? "继续运行" : "启动", true, () -> launch(g)), MATCH, 52);
        LinearLayout state = row();
        View dot = new View(this);
        dot.setBackground(fill(sleeping ? 0xff9fc8ff : 0xff70f8d6, 4));
        add(state, dot, 7, 7);
        gap(state, 7);
        add(state, label(sleeping ? "已休眠" : "就绪", 13, 550, 0xffecfbff), WRAP, WRAP);
        FrameLayout.LayoutParams badge = at(WRAP, 36, Gravity.TOP | Gravity.START);
        badge.setMargins(dp(22), dp(13), 0, 0);
        hero.addView(state, badge);
        FrameLayout opts = new FrameLayout(this);
        opts.addView(icon("more", PAPER), at(23, 23, Gravity.CENTER));
        click(opts, "管理 " + g.name, () -> configure(g, false));
        FrameLayout.LayoutParams place = at(48, 48, Gravity.TOP | Gravity.END);
        place.setMargins(0, dp(8), dp(7), 0);
        hero.addView(opts, place);
        art.setAlpha(.92f);
        return hero;
    }

    private void list(LinearLayout box, boolean wide) {
        LinearLayout section = row();
        add(box, section, MATCH, 44);
        add(section, label("虚拟机", 21, 700, PAPER), WRAP, WRAP);
        gap(section, 7);
        TextView count = center("" + app.machines.size(), 12, 600, MIST);
        count.setBackground(fill(0x26e6f3ff, 11));
        add(section, count, Math.max(22, 12 + 6 * String.valueOf(app.machines.size()).length()), 22);
        spring(section);
        LinearLayout plus = row();
        pad(plus, 10, 0, 4, 0);
        add(plus, icon("plus", BLUE), 18, 18);
        gap(plus, 4);
        add(plus, label("新建", 15, 600, BLUE), WRAP, WRAP);
        click(plus, "新建虚拟机", this::choose);
        add(section, plus, WRAP, 44);
        gap(box, 10);
        LinearLayout card = col();
        glass(card, 26, 0);
        add(box, card, MATCH, WRAP);
        int i = 0;
        for (Guest g : app.machines) {
            if (i++ > 0)
                divider(card);
            LinearLayout row = row();
            pad(row, 15, 12, 18, 12);
            row.setMinimumHeight(dp(76));
            add(card, row, MATCH, WRAP);
            FrameLayout thumb = new FrameLayout(this);
            int[] pair = Prism.tint(g);
            GradientDrawable color = new GradientDrawable(GradientDrawable.Orientation.TL_BR, pair);
            color.setCornerRadius(dp(13));
            color.setStroke(Math.max(1, dp(.7f)), 0x66ffffff);
            thumb.setBackground(color);
            thumb.addView(icon(Prism.symbol(g), PAPER), at(25, 25, Gravity.CENTER));
            add(row, thumb, 45, 45);
            gap(row, 13);
            LinearLayout names = col();
            add(names, label(g.name, 16, 650, PAPER), MATCH, WRAP);
            gap(names, 4);
            String sub = g.systemLabel();
            add(names, label(sub + "  ·  " + (g.sleeping() ? "已休眠" : g.mediumSize()), 12, 450, MIST),
                    MATCH, WRAP);
            stretch(row, names, 0, WRAP);
            gap(row, 8);
            if (active == g) {
                FrameLayout tick = new FrameLayout(this);
                tick.setBackground(fill(0xff9be6ff, 14));
                tick.addView(icon("check", INK), at(15, 15, Gravity.CENTER));
                add(row, tick, 22, 22);
            } else
                add(row, icon("next", CLOUD), 18, 18);
            click(row, g.name + (active == g ? "，已选择" : ""), () -> {
                if (g == active)
                    configure(g, false);
                else
                    select(g);
            });
        }
        gap(box, 14);
        LinearLayout importRow = box(LinearLayout.HORIZONTAL, Gravity.CENTER_VERTICAL);
        glass(importRow, 23, 1);
        pad(importRow, 16, 14, 18, 14);
        FrameLayout square = new FrameLayout(this);
        square.setBackground(fill(0x2eb7d9ff, 13));
        square.addView(icon("folder", 0xffc5eaff), at(22, 22, Gravity.CENTER));
        add(importRow, square, 40, 40);
        gap(importRow, 12);
        LinearLayout text = col();
        add(text, label("导入镜像", 15, 600, PAPER), MATCH, WRAP);
        gap(text, 3);
        add(text, label("ISO   ·   IMG   ·   QCOW2", 12, 450, MIST), MATCH, WRAP);
        stretch(importRow, text, 0, WRAP);
        add(importRow, icon("next", MIST), 18, 18);
        click(importRow, "导入镜像", this::choose);
        add(box, importRow, MATCH, WRAP);
    }

    private void divider(LinearLayout card) {
        View line = new View(this);
        line.setBackgroundColor(0x25d3e3ff);
        LinearLayout.LayoutParams p = lp(MATCH, 1);
        p.height = 1;
        p.leftMargin = dp(70);
        p.rightMargin = dp(16);
        card.addView(line, p);
    }

    private void choose() {
        if (app.busy)
            return;
        closeSheet();
        initrdTarget = null;
        pick();
    }

    private void pick() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                           .addCategory(Intent.CATEGORY_OPENABLE)
                           .setType("*/*")
                           .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try {
            startActivityForResult(i, 11);
        } catch (ActivityNotFoundException e) {
            toast("未找到文件选择器");
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int result, Intent data) {
        super.onActivityResult(requestCode, result, data);
        if (requestCode != 11)
            return;
        String id = initrdTarget;
        initrdTarget = null;
        if (result != RESULT_OK || data == null)
            return;
        Uri uri = data.getData();
        if (uri == null || !"content".equals(uri.getScheme())) {
            toast("请选择本地文件");
            return;
        }
        Guest init = id != null ? app.find(id) : null;
        if (id != null && init == null) {
            toast("虚拟机不存在");
            return;
        }
        app.read(uri, init);
    }

    private LinearLayout sheet(String title, String kind) {
        closeSheet();
        overlayKind = kind;
        overlay = new FrameLayout(this);
        overlay.setBackgroundColor(0x82030717);
        overlay.setOnClickListener(v -> dismiss());
        canvas.addView(overlay, at(MATCH, MATCH, Gravity.CENTER));
        ScrollView s = new ScrollView(this);
        s.setVerticalScrollBarEnabled(false);
        s.setClickable(true);
        s.setClipToPadding(false);
        LinearLayout inner = col();
        pad(inner, 22, 18, 22, 24);
        s.addView(inner, new ScrollView.LayoutParams(MATCH, WRAP));
        glass(s, 30, 2);
        overlay.addView(s, at(MATCH, WRAP, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL));
        positionSheet();
        LinearLayout head = row();
        add(inner, head, MATCH, 45);
        stretch(head, label(title, 21, 700, PAPER), 0, WRAP);
        if (!kind.equals("progress"))
            add(head, circle("close", "关闭", this::dismiss), 40, 40);
        gap(inner, 16);
        s.setTranslationY(dp(24));
        s.setAlpha(.3f);
        s.animate().translationY(0).alpha(1).setDuration(190).start();
        return inner;
    }

    private void positionSheet() {
        if (overlay == null)
            return;
        overlay.setPadding(left + dp(10), top + dp(9), right + dp(10), bottom + dp(10));
        View inner = overlay.getChildAt(0);
        if (inner != null)
            inner.setLayoutParams(at(Math.min(470, Math.max(180, width() - 20)), WRAP,
                    (width() >= 570 ? Gravity.CENTER_VERTICAL : Gravity.BOTTOM)
                            | Gravity.CENTER_HORIZONTAL));
    }

    private void dismiss() {
        if (overlay == null)
            return;
        if (overlayKind.equals("progress"))
            return;
        if (editing && app.staged != null)
            app.discard();
        closeSheet();
    }

    private void closeSheet() {
        if (overlay != null) {
            android.view.inputmethod.InputMethodManager ime =
                    getSystemService(android.view.inputmethod.InputMethodManager.class);
            ime.hideSoftInputFromWindow(canvas.getWindowToken(), 0);
            canvas.removeView(overlay);
            overlay = null;
        }
        overlayKind = "";
        editing = false;
    }

    @Override
    public void onBackPressed() {
        if (overlay != null)
            dismiss();
        else
            super.onBackPressed();
    }

    private void importProgress() {
        LinearLayout inner = sheet("正在导入", "progress");
        progress = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progress.setMax(1000);
        add(inner, progress, MATCH, 12);
        gap(inner, 8);
        progressLabel = label("", 14, 500, MIST);
        add(inner, progressLabel, MATCH, WRAP);
        gap(inner, 20);
        add(inner, button(null, "取消导入", false, app::cancelImport), MATCH, 48);
    }

    private void caption(LinearLayout sheet, String title) {
        gap(sheet, 15);
        add(sheet, label(title, 13, 500, MIST), MATCH, WRAP);
        gap(sheet, 8);
    }

    private EditText field(LinearLayout sheet, String value, int limit) {
        EditText e = new EditText(this);
        e.setSingleLine(true);
        e.setTextSize(16);
        e.setTextColor(PAPER);
        e.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        e.setText(value);
        e.setSelectAllOnFocus(true);
        e.setFilters(new InputFilter[] {new InputFilter.LengthFilter(limit)});
        e.setBackground(fill(0x4d050a1c, 14));
        pad(e, 14, 0, 12, 0);
        add(sheet, e, MATCH, 49);
        return e;
    }

    private interface Choice {
        void select(int index);
    }

    private void options(LinearLayout parent, String[] texts, int selected, Choice action) {
        LinearLayout row = row();
        row.setBackground(fill(0x4d060d20, 17));
        pad(row, 4, 4, 4, 4);
        add(parent, row, MATCH, 48);
        TextView[] views = new TextView[texts.length];
        Choice update = which -> {
            for (int k = 0; k < views.length; k++) {
                views[k].setBackground(fill(which == k ? 0xffc9e4ff : 0x00000000, 14));
                views[k].setTextColor(which == k ? INK : MIST);
                views[k].setSelected(which == k);
            }
        };
        for (int k = 0; k < texts.length; k++) {
            final int n = k;
            views[k] = center(texts[k], 14, 600, MIST);
            stretch(row, views[k], 0, MATCH);
            click(views[k], texts[k], () -> {
                update.select(n);
                action.select(n);
            });
        }
        update.select(selected);
    }

    private void preferences() {
        LinearLayout inner = sheet("设置", "prefs");
        add(inner, label("外观", 14, 500, MIST), MATCH, WRAP);
        gap(inner, 9);
        options(inner, new String[] {"雾蓝", "石墨", "松绿"}, sky.palette, i -> {
            sky.palette = i;
            getSharedPreferences("display", 0).edit().putInt("sky", i).apply();
            sky.refresh();
        });
        gap(inner, 16);
        add(inner, button("download", "USB 导入", false, this::usb), MATCH, 46);
        if (app.supports3d()) {
            gap(inner, 9);
            add(inner, button("play", "3D 演示", false, () -> {
                if (openingGraphics)
                    return;
                openingGraphics = true;
                FrameLayout origin = overlay;
                app.prepareGraphics(error -> {
                    openingGraphics = false;
                    if (isDestroyed() || isFinishing() || overlay != origin || !hasWindowFocus())
                        return;
                    if (error != null) {
                        toast(error);
                        return;
                    }
                    closeSheet();
                    startActivity(new Intent(this, ConsoleActivity.class).putExtra("guest", "graphics"));
                });
            }), MATCH, 46);
        }
        caption(inner, "镜像支持");
        add(inner,
                body("支持部分 Linux、Android-x86、OpenHarmony 虚拟设备包和 BIOS 启动盘。"
                        + "通用 boot.img 仅加载内核与 ramdisk，不等于支持手机 ROM。暂不支持现代 Windows。"),
                MATCH, WRAP);
        caption(inner, "关于");
        add(inner, label("Layer 0.8.13   ·   MIT", 16, 600, PAPER), MATCH, 32);
        add(inner, body("本地运行，原镜像只读。"), MATCH, WRAP);
        gap(inner, 16);
        add(inner, button(null, "开源许可", false, this::licenses), MATCH, 48);
    }

    private void usb() {
        LinearLayout inner = sheet("USB 导入", "usb");
        File folder = app.inboxUsb();
        if (folder == null) {
            add(inner, body("设备存储不可用"), MATCH, WRAP);
            return;
        }
        File[] entries = folder.listFiles(f
                -> f.isFile() && !f.getName().startsWith(".")
                        && f.getName()
                                .toLowerCase(Locale.ROOT)
                                .matches("(.+\\.(img|iso|qcow2?|raw|ima|flp|bin|vhd|disk|zip|tar|tgz|gz)|image|"
                                         + "bzimage|vmlinuz.*)"));
        if (entries == null || entries.length == 0) {
            add(inner, body("将镜像放入以下目录，再点刷新。"), MATCH, WRAP);
            gap(inner, 10);
            TextView path = body("Android/data/" + getPackageName() + "/files/Images");
            path.setTextIsSelectable(true);
            path.setTextColor(BLUE);
            add(inner, path, MATCH, WRAP);
        } else {
            Arrays.sort(entries, (a, b) -> a.getName().compareToIgnoreCase(b.getName()));
            for (File entry : entries) {
                LinearLayout r = row();
                add(r, icon("disk", BLUE), 22, 22);
                gap(r, 12);
                stretch(r, label(entry.getName(), 15, 550, PAPER), 0, WRAP);
                add(r, label(Guest.bytes(entry.length()), 12, 450, MIST), WRAP, WRAP);
                click(r, entry.getName(), () -> {
                    closeSheet();
                    app.importUsb(entry);
                });
                add(inner, r, MATCH, 53);
            }
        }
        gap(inner, 15);
        add(inner, button(null, "刷新", false, this::usb), MATCH, 47);
    }

    private void licenses() {
        LinearLayout inner = sheet("开源许可", "license");
        try (BufferedReader r =
                        new BufferedReader(new InputStreamReader(getAssets().open("LICENSE"), "UTF-8"))) {
            StringBuilder s = new StringBuilder();
            String line;
            while ((line = r.readLine()) != null)
                s.append(line).append('\n');
            TextView t = body(s.toString());
            t.setMaxLines(Integer.MAX_VALUE);
            add(inner, t, MATCH, WRAP);
        } catch (IOException e) {
            add(inner, body("MIT · Layer contributors"), MATCH, WRAP);
        }
        add(inner, body("C++ 运行库声明见安装包 assets/LLVM-NOTICE。"), MATCH, WRAP);
    }

    // Each field is editable even when no preset matches the saved value.
    private EditText number(
            LinearLayout parent, String title, String hint, int value, String unit, int[] presets) {
        gap(parent, 12);
        LinearLayout top = row();
        add(parent, top, MATCH, 48);
        LinearLayout caption = col();
        stretch(top, caption, 0, WRAP);
        add(caption, label(title, 16, 600, PAPER), MATCH, WRAP);
        gap(caption, 3);
        add(caption, label(hint, 12, 450, MIST), MATCH, WRAP);
        gap(top, 8);
        LinearLayout numeric = row();
        numeric.setBackground(fill(0x58050919, 14));
        pad(numeric, 4, 0, 12, 0);
        add(top, numeric, 120, 46);
        EditText e = new EditText(this);
        e.setSingleLine(true);
        e.setTextSize(17);
        e.setTextColor(PAPER);
        e.setBackground(null);
        e.setInputType(InputType.TYPE_CLASS_NUMBER);
        e.setSelectAllOnFocus(true);
        e.setGravity(Gravity.CENTER_VERTICAL | Gravity.END);
        pad(e, 4, 0, 7, 0);
        e.setFilters(new InputFilter[] {new InputFilter.LengthFilter(6)});
        e.setContentDescription(title + "，" + unit);
        e.setText(String.valueOf(value));
        stretch(numeric, e, 0, MATCH);
        add(numeric, label(unit, 13, 500, MIST), WRAP, WRAP);
        if (presets != null) {
            gap(parent, 6);
            LinearLayout row = row();
            add(parent, row, MATCH, 41);
            for (int i = 0; i < presets.length; i++) {
                if (i != 0)
                    gap(row, 6);
                final int level = presets[i];
                String text = level == 0 ? "不添加" : Integer.toString(level);
                TextView v = center(text, 14, 550, MIST);
                stretch(row, v, 0, MATCH);
                Runnable refresh = () -> {
                    boolean selected = Integer.toString(level).contentEquals(e.getText());
                    v.setSelected(selected);
                    v.setBackground(fill(selected ? 0xffc9e4ff : 0x20d2e7ff, 14));
                    v.setTextColor(selected ? INK : MIST);
                };
                refresh.run();
                e.addTextChangedListener(new android.text.TextWatcher() {
                    public void beforeTextChanged(CharSequence s, int a, int b, int c) {}
                    public void onTextChanged(CharSequence s, int a, int b, int c) {}
                    public void afterTextChanged(android.text.Editable text) {
                        refresh.run();
                    }
                });
                click(v, title + " " + text, () -> {
                    e.setText(Integer.toString(level));
                    e.setSelection(e.length());
                });
            }
        }
        return e;
    }

    private static int valueOf(EditText e, String name, int lo, int hi) throws IOException {
        try {
            int value = Integer.parseInt(e.getText().toString());
            if (value >= lo && value <= hi)
                return value;
        } catch (NumberFormatException ignored) {
        }
        e.requestFocus();
        e.selectAll();
        throw new IOException(name + "请输入 " + lo + "–" + hi + " 之间的整数");
    }

    private void sleepOptions(Guest g) {
        LinearLayout inner = sheet("已休眠", "sleep");
        add(inner, label(g.name + "   ·   " + Guest.bytes(g.stateFile().length()), 14, 550, BLUE), MATCH,
                WRAP);
        gap(inner, 12);
        add(inner, body("恢复运行或放弃休眠后，可以更改配置。"), MATCH, WRAP);
        gap(inner, 20);
        add(inner, button("play", "继续运行", true, () -> {
            closeSheet();
            launch(g);
        }), MATCH, 50);
        gap(inner, 8);
        add(inner, button(null, "放弃休眠…", false, () -> {
            LinearLayout prompt = sheet("放弃休眠？", "discard");
            add(prompt, body("未写入磁盘的内容会丢失。镜像和虚拟硬盘会保留。"), MATCH, WRAP);
            gap(prompt, 20);
            LinearLayout actions = row();
            add(prompt, actions, MATCH, 48);
            stretch(actions, button(null, "取消", false, this::closeSheet), 0, MATCH);
            gap(actions, 12);
            TextView discard = center("放弃休眠", 16, 650, PAPER);
            discard.setBackground(fill(0xffc84255, 24));
            click(discard, "放弃休眠", () -> {
                try {
                    Hibernation.consume(g);
                    closeSheet();
                    drawLibrary();
                    configure(g, false);
                } catch (Exception e) {
                    toast(LayerApp.message(e));
                }
            });
            stretch(actions, discard, 0, MATCH);
        }), MATCH, 48);
    }

    private final class CoreSelector {
        final CpuPlan plan=app.cpuPlan();
        final BootEditor editor;
        final EditText memory;
        final TextView info=label("",12,450,MIST), value=center("",16,600,PAPER);
        final TextView minus=center("−",22,500,PAPER),plus=center("+",21,500,PAPER);
        final TextView auto=center("自动",14,600,MIST);
        boolean automatic;
        int count;

        CoreSelector(BootEditor editor, EditText memory, Guest vm) {
            this.editor=editor;
            this.memory=memory;
            count=vm.cores;
            automatic=vm.autoCores;
            LinearLayout box=editor.cpuOptions;
            gap(box,12);
            LinearLayout row=row();
            add(box,row,MATCH,54);
            LinearLayout summary=col();
            stretch(row,summary,0,WRAP);
            add(summary,label("处理器",16,600,PAPER),MATCH,WRAP);
            gap(summary,3);
            add(summary,info,MATCH,WRAP);
            add(row,auto,52,44);
            gap(row,6);
            LinearLayout step=row();
            step.setBackground(fill(0x58050919,14));
            add(row,step,136,44);
            add(step,minus,44,MATCH);
            stretch(step,value,0,MATCH);
            add(step,plus,44,MATCH);
            click(minus,"减少核心",()->change(-1));
            click(plus,"增加核心",()->change(1));
            click(auto,"自动分配核心",()->{
                automatic=!automatic;
                refresh();
            });
            editor.updateCores=this::refresh;
            memory.addTextChangedListener(new android.text.TextWatcher(){
                public void beforeTextChanged(CharSequence s,int a,int b,int c){}
                public void onTextChanged(CharSequence s,int a,int b,int c){}
                public void afterTextChanged(android.text.Editable e){refresh();}
            });
            refresh();
        }

        void change(int delta) {
            if (!CpuPlan.valid(count+delta))return;
            automatic=false;
            count+=delta;
            refresh();
        }

        void refresh() {
            int ram=0;
            try {ram=Integer.parseInt(memory.getText().toString());}
            catch (NumberFormatException ignored) {}
            if(automatic)count=plan.recommend(editor.draft.item,ram);
            auto.setSelected(automatic);
            auto.setTextColor(automatic?INK:MIST);
            auto.setBackground(fill(automatic?0xffc9e4ff:0x20d2e7ff,14));
            info.setText(count>plan.available?"超出可用核心":"可用 "+plan.available+" 核");
            value.setText(count+" 核");
            minus.setEnabled(count>1);
            plus.setEnabled(count<CpuPlan.MAX);
            minus.setAlpha(minus.isEnabled()?1f:.35f);
            plus.setAlpha(plus.isEnabled()?1f:.35f);
        }
    }

    private final class BootEditor {
        final BootOptions.Draft draft;
        final LinearLayout panel = col(), choices = col(), custom = col();
        final LinearLayout diskOptions = col(), linuxOptions = col();
        final LinearLayout cpuOptions=col(),gpuOptions=col();
        Runnable updateCores;
        final EditText params;
        boolean fromDisk;

        BootEditor(LinearLayout parent, Guest g) {
            draft = new BootOptions.Draft(
                    g.routes, g.current, !g.entry.isEmpty(), g.rootOverride, g.params);
            if (g.customParams && draft.item.linux())
                draft.setMode(2);
            fromDisk = g.fromDisk;
            if (g.installedDisk()) {
                caption(parent, "启动来源  ·  硬盘 " + g.blank + " MiB");
                options(parent, new String[] {"原镜像", "虚拟硬盘"}, fromDisk ? 1 : 0, i -> {
                    capture();
                    fromDisk = i == 1;
                    if (fromDisk && draft.item.kind == Guest.HARD)
                        draft.setManual(false);
                    render();
                });
            }
            add(parent, panel, MATCH, WRAP);
            LinearLayout edit = row();
            add(custom, edit, MATCH, WRAP);
            LinearLayout box = col();
            stretch(edit, box, 0, WRAP);
            params = field(box, draft.custom, 1600);
            params.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                    | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD);
            params.setImeOptions(android.view.inputmethod.EditorInfo.IME_FLAG_FORCE_ASCII
                    | android.view.inputmethod.EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING
                    | android.view.inputmethod.EditorInfo.IME_ACTION_DONE);
            params.setContentDescription("附加内核参数");
            params.setHint("附加内核参数");
            params.setHintTextColor(MIST);
            gap(edit, 6);
            TextView paste = center("粘贴", 14, 600, BLUE);
            paste.setBackground(fill(0x20d2e7ff, 14));
            add(edit, paste, 62, 48);
            click(paste, "粘贴启动参数", () -> {
                try {
                    String before = params.getText().toString();
                    int a = params.hasFocus() ? params.getSelectionStart() : 0;
                    int b = params.hasFocus() ? params.getSelectionEnd() : before.length();
                    String after = PasteText.parameters(before, a, b, clipboardText());
                    params.setText(after);
                    int tail = a >= 0 && b >= 0 ? before.length() - Math.max(a, b) : 0;
                    params.setSelection(after.length() - tail);
                } catch (IllegalArgumentException e) {
                    toast(e.getMessage());
                }
            });
            pad(custom, 0, 8, 0, 0);
            render();
        }

        void capture() {
            if (draft.mode == 2)
                draft.custom = params.getText().toString();
        }

        void select(BootOptions.Item item, int root) {
            capture();
            draft.choose(item, root);
            render();
        }

        void group(int depth, String title) {
            List<BootOptions.Item> group = draft.group(depth);
            if (group.size() < 2)
                return;
            String[] names = new String[group.size()];
            int active = 0;
            for (int i = 0; i < group.size(); i++) {
                BootOptions.Item option = group.get(i);
                names[i] = depth == 0 ? option.method() : depth == 1 ? option.architecture() : option.name;
                if (depth == 0 ? option.kind == draft.item.kind
                                : depth == 1 ? option.arch == draft.item.arch
                                             : option == draft.item)
                    active = i;
            }
            caption(choices, title);
            final int current = active;
            choose(names, current, depth == 2, i -> {
                if (i != current)
                    select(group.get(i), -1);
            });
        }

        void choose(String[] names, int active, boolean longNames, Choice action) {
            if (!longNames && names.length <= 3) {
                options(choices, names, active, action);
                return;
            }
            for (int i = 0; i < names.length; i++) {
                final int index = i;
                TextView line = body(names[i]);
                line.setTextColor(i == active ? INK : PAPER);
                line.setBackground(fill(i == active ? 0xffc9e4ff : 0x50060919, 14));
                line.setSelected(i == active);
                line.setMinHeight(dp(44));
                pad(line, 13, 9, 13, 9);
                add(choices, line, MATCH, WRAP);
                click(line, names[i], () -> action.select(index));
                gap(choices, 4);
            }
        }

        void render() {
            panel.removeAllViews();
            choices.removeAllViews();
            BootOptions.Item item = draft.item;
            diskOptions.setVisibility(item.kind != Guest.HARD && !item.harmony() ? View.VISIBLE : View.GONE);
            cpuOptions.setVisibility(!fromDisk && item.multiCore()?View.VISIBLE:View.GONE);
            if (updateCores!=null)updateCores.run();
            gpuOptions.setVisibility(!fromDisk && item.virtioGpu() && !item.harmony()?View.VISIBLE:View.GONE);
            linuxOptions.setVisibility(!fromDisk && item.linux() ? View.VISIBLE : View.GONE);
            if (fromDisk) {
                gap(panel, 10);
                add(panel, body("自动识别已安装的系统"), MATCH, WRAP);
                return;
            }
            caption(panel, "启动方式");
            options(panel, new String[] {"自动识别", "手动选择"}, draft.manual ? 1 : 0, i -> {
                if (draft.manual != (i == 1)) {
                    capture();
                    draft.setManual(i == 1);
                    render();
                }
            });
            gap(panel, 8);
            String summary = item.method() + "  ·  " + item.architecture();
            if (item.root >= 0 && draft.mode != 2)
                summary += "  ·  " + BootOptions.device(draft.root < 0 ? item.root : draft.root);
            add(panel, label(summary, 14, 550, BLUE), MATCH, WRAP);
            add(panel, choices, MATCH, WRAP);
            if (draft.manual) {
                group(0, "引导类型");
                if (item.linux())
                    group(1, "系统架构");
                group(2, item.linux() ? "内核" : "启动项");
                if (item.linux() && draft.group(2).size() == 1) {
                    gap(choices, 6);
                    add(choices, body(item.name + (item.initrd ? "  ·  initrd" : "")), MATCH, WRAP);
                }
                if (item.root >= 0 && draft.mode != 2 && draft.routes.roots.size() > 1) {
                    caption(choices, "根分区");
                    List<Integer> roots = draft.routes.roots;
                    String[] names = new String[roots.size() + 1];
                    names[0] = "自动";
                    for (int i = 0; i < roots.size(); i++)
                        names[i + 1] = BootOptions.device(roots.get(i));
                    choose(names, 1 + roots.indexOf(draft.root), false,
                            i -> select(item, i == 0 ? -1 : roots.get(i - 1)));
                }
            }
            if (!item.linux())
                return;
            caption(panel,
                    item.harmony()? "OpenHarmony · 实验"
                    : item.installedDesktop()  ? "Ubuntu Desktop · 硬盘"
                    : item.liveDesktop()       ? "Ubuntu Desktop · 实验"
                            : item.android() ? "Android-x86 启动参数"
                                             : "内核参数");
            String[] modes = item.harmony()?new String[]{"正常启动","启动日志","自定义"}
                    :item.android() ? new String[] {"调试终端", "实验启动", "自定义"}
                    : item.live()
                    ? new String[] {"试用系统", "快速终端", "自定义"}
                    : new String[] {"正常启动", item.maintenance() ? "维护终端" : "快速终端", "自定义"};
            options(panel, modes, draft.mode, i -> {
                if (i != draft.mode) {
                    capture();
                    draft.setMode(i);
                    render();
                }
            });
            if (draft.mode == 2) {
                params.setText(draft.custom);
                add(panel, custom, MATCH, WRAP);
            } else if (item.liveDesktop() && draft.mode == 0) {
                caption(panel, "Snap 应用");
                options(panel, new String[] {"正常加载", "暂不加载"}, draft.deferSnap ? 1 : 0, i -> {
                    draft.deferSnap = i == 1;
                    render();
                });
                if (draft.deferSnap) {
                    gap(panel, 6);
                    add(panel, body("启动更快，试用期间无法使用 Snap 应用。"), MATCH, WRAP);
                }
            } else if (item.android() || (draft.mode == 1 && item.maintenance())) {
                gap(panel, 6);
                add(panel,
                        body(item.android() ? "Android 9 可进首次设置，实验启动较慢。"
                                            : "只读挂载根分区，直接进入 Shell。"),
                        MATCH, WRAP);
            }
        }
    }

    private void configure(Guest g, boolean fresh) {
        if (app.busy)
            return;
        if (!fresh && g.sleeping()) {
            sleepOptions(g);
            return;
        }
        LinearLayout inner = sheet(fresh ? "新建虚拟机" : "虚拟机设置", "edit");
        editing = true;
        if (!g.lab())
            add(inner,
                    label(g.format + "   ·   " + Guest.bytes(g.size) + "   ·   "
                                    + (g.routes == null ? g.systemLabel()
                                                        : g.routes.items.size() + " 个启动项"),
                            14, 500, BLUE),
                    MATCH, WRAP);
        caption(inner, "名称");
        EditText name = field(inner, g.name, 44);
        name.setContentDescription("虚拟机名称");
        final boolean[] lab64 = {g.lab64}, arm64 = {g.arm64};
        BootEditor editor = g.routes == null ? null : new BootEditor(inner, g);
        boolean linuxAvailable = editor != null && g.routes.hasLinux();
        LinearLayout labMode = col();
        if (g.lab()) {
            caption(inner, "演示程序");
            add(inner, labMode, MATCH, WRAP);
        }
        int[] presets = g.lab()                                      ? new int[] {64, 128, 256, 512}
                : g.current != null&& (g.current.desktop()||g.harmony()) ? new int[] {1536, 2048, 2560, 3072}
                : g.current != null&& g.current.type.equals("split") ? new int[] {512, 768, 1024, 2048}
                : (g.debianInstaller || g.androidX86)                ? new int[] {768, 1024, 1536, 2048}
                : linuxAvailable && (g.architectures & (Guest.ARM64 | Guest.AMD64)) != 0
                ? new int[] {384, 512, 1024, 2048}
                : g.linux() ? new int[] {128, 256, 384, 512}
                            : new int[] {8, 16, 32, 64};
        EditText memory = number(inner, "内存",
                g.lab() ? "64 位至少 64 MiB"
                        : linuxAvailable ? "内核直启至少 64 MiB"
                                         : g.minRam() + "–" + Guest.MAX_MEMORY + " MiB",
                g.ram, "MiB", presets);
        if (g.lab()) {
            options(labMode, new String[] {"x86-64", "ARM64", "16 位图形"},
                    g.arm64 ? 1
                            : g.lab64 ? 0
                                      : 2,
                    i -> {
                        lab64[0] = i != 2;
                        arm64[0] = i == 1;
                        if (lab64[0]
                                && (memory.length() == 0
                                        || Integer.parseInt(memory.getText().toString()) < 64))
                            memory.setText("64");
                    });
        }
        final boolean[] fullscreen = {g.fullScreen}, external = {g.externalInitrd};
        final CoreSelector cores;
        final boolean[] gl={g.gl};
        final boolean can3d=app.supports3d();
        final int[] virtualGpu={g.gpu3d && can3d?2:g.virtioGpu?1:0};
        final boolean[] translate={g.translate};
        if(linuxAvailable){
            add(inner,editor.cpuOptions,MATCH,WRAP);
            cores=new CoreSelector(editor,memory,g);
            caption(editor.cpuOptions,"执行方式");
            options(editor.cpuOptions,new String[]{"动态翻译","解释执行"},translate[0]?0:1,i->translate[0]=i==0);
        } else cores=null;
        EditText disk;
        if (editor != null && (g.canTarget() || linuxAvailable) && !g.installedDisk()) {
            add(inner, editor.diskOptions, MATCH, WRAP);
            disk = number(editor.diskOptions, "空白硬盘", "最多 64 GiB，按需占用", g.blank, "MiB",
                    new int[] {0, 1024, 4096, 16384});
        } else
            disk = null;
        gap(inner, 11);
        LinearLayout toggle = row();
        add(inner, toggle, MATCH, 47);
        stretch(toggle, label("高级参数", 16, 550, PAPER), 0, WRAP);
        View arrow = icon("next", MIST);
        add(toggle, arrow, 18, 18);
        gap(toggle, 5);
        LinearLayout advanced = col();
        add(inner, advanced, MATCH, WRAP);
        advanced.setVisibility(View.GONE);
        arrow.setRotation(90);
        click(toggle, "高级参数", () -> {
            boolean open = advanced.getVisibility() != View.VISIBLE;
            advanced.setVisibility(open ? View.VISIBLE : View.GONE);
            arrow.animate().rotation(open ? -90 : 90).setDuration(170).start();
            toggle.setSelected(open);
            if (open)
                advanced.post(() -> {
                    Rect r = new Rect(0, 0, advanced.getWidth(), Math.min(advanced.getHeight(), dp(210)));
                    advanced.requestRectangleOnScreen(r);
                });
        });
        EditText speed = number(advanced, "CPU 限速", "总计，0 为不限速", g.maxMips, "MIPS", null);
        final int[] scale = {g.idleScale};
        caption(advanced, "启动显示");
        options(advanced, new String[] {"标准", "全屏"}, fullscreen[0] ? 1 : 0,
                i -> fullscreen[0] = i == 1);
        LinearLayout linuxPanel = linuxAvailable ? editor.linuxOptions : null;
        if (linuxAvailable) {
            add(advanced, linuxPanel, MATCH, WRAP);
            caption(linuxPanel, "空闲快进");
            options(linuxPanel, new String[] {"关闭", "8×", "32×"},
                    scale[0] == 32          ? 2
                            : scale[0] == 8 ? 1
                                            : 0,
                    i
                    -> scale[0] = i == 2 ? 32
                            : i == 1     ? 8
                                         : 1);
        }
        final int[] output = {g.output};
        final int[] columns = {g.columns};
        final EditText displayWidth, displayHeight;
        if (linuxAvailable) {
            caption(linuxPanel, "控制台");
            LinearLayout resolution = col();
            options(linuxPanel, new String[] {"仅串口", "串口优先", "屏幕优先"}, output[0], i -> {
                output[0] = i;
                resolution.setVisibility(i == Guest.SERIAL ? View.GONE : View.VISIBLE);
            });
            add(resolution,editor.gpuOptions,MATCH,WRAP);
            caption(editor.gpuOptions,"虚拟显卡");
            TextView warning=body(can3d?"仅支持部分 3D 指令，暂不支持休眠":"3D 需要 OpenGL ES 3.0");
            warning.setVisibility(!can3d||virtualGpu[0]==2?View.VISIBLE:View.GONE);
            String[] modes=can3d ? new String[]{"标准","VirtIO 2D","3D 实验"}:new String[]{"标准","VirtIO 2D"};
            options(editor.gpuOptions,modes,virtualGpu[0],i->{
                virtualGpu[0]=i;
                warning.setVisibility(!can3d||i==2?View.VISIBLE:View.GONE);
            });
            add(editor.gpuOptions,warning,MATCH,WRAP);
            caption(resolution,g.harmony()?"画面显示  ·  VirtIO 2D":"画面显示");
            options(resolution,new String[]{"OpenGL ES","兼容"},gl[0]?0:1,i->gl[0]=i==0);
            displayWidth = number(resolution, "屏幕宽度", "320–1920", g.screenWidth, "px", null);
            displayHeight = number(resolution, "屏幕高度", "200–1920", g.screenHeight, "px", null);
            gap(resolution, 8);
            LinearLayout sizes = row();
            add(resolution, sizes, MATCH, 37);
            int[][] presetsPx = g.harmony()? new int[][]{{540,960},{720,1280},{1280,720}}
                    : g.androidX86 ? new int[][] {{640, 480}, {800, 600}, {1024, 768}}
                                             : new int[][] {{800, 600}, {1024, 768}, {1280, 720}};
            for (int[] size : presetsPx) {
                if (sizes.getChildCount() > 0)
                    gap(sizes, 5);
                String text = size[0] + "×" + size[1];
                TextView choice = center(text, 13, 550, MIST);
                choice.setBackground(fill(0x20d2e7ff, 14));
                stretch(sizes, choice, 0, MATCH);
                click(choice, text, () -> {
                    displayWidth.setText(Integer.toString(size[0]));
                    displayHeight.setText(Integer.toString(size[1]));
                });
            }
            resolution.setVisibility(output[0] == Guest.SERIAL ? View.GONE : View.VISIBLE);
            add(linuxPanel, resolution, MATCH, WRAP);
            caption(linuxPanel, "串口宽度");
            options(linuxPanel, new String[] {"40 列", "60 列", "80 列"}, (columns[0] - 40) / 20,
                    i -> columns[0] = 40 + 20 * i);
        } else {
            displayWidth = displayHeight = null;
        }
        if (linuxAvailable && !fresh && g.hasInitrd()) {
            caption(linuxPanel, "初始内存盘");
            options(linuxPanel, new String[] {"镜像默认", "外部文件"}, external[0] ? 1 : 0,
                    i -> external[0] = i == 1);
        }
        gap(inner, 14);
        java.util.function.BooleanSupplier save = () -> {
            try {
                boolean linux = editor != null && editor.draft.item.linux();
                boolean settings = linux && !editor.fromDisk;
                int minimum = (g.lab() ? lab64[0] : linux) ? 64 : 4;
                int mb = valueOf(memory, "内存", minimum, Guest.MAX_MEMORY);
                int size = disk != null && editor.draft.item.kind != Guest.HARD && !editor.draft.item.harmony()
                        ? valueOf(disk, "硬盘", 0, Guest.MAX_DISK)
                        : g.blank;
                int mips = valueOf(speed, "CPU 限速", 0, Guest.MAX_MIPS);
                int newW = !settings || output[0] == Guest.SERIAL || displayWidth == null
                        ? g.screenWidth
                        : valueOf(displayWidth, "屏幕宽度", 320, 1920);
                int newH = !settings || output[0] == Guest.SERIAL || displayHeight == null
                        ? g.screenHeight
                        : valueOf(displayHeight, "屏幕高度", 200, 1920);
                if (!Guest.validDisplay(newW, newH))
                    throw new IOException("总像素不能超过 1920 × 1200");
                String original = g.name, previousParams = g.params;
                int oldOutput = g.output, oldW = g.screenWidth, oldH = g.screenHeight;
                int oldColumns = g.columns;
                int oldCores=g.cores;
                boolean oldAuto=g.autoCores;
                boolean oldGl=g.gl,oldGpu=g.virtioGpu,old3d=g.gpu3d;
                boolean oldTranslation=g.translate;
                int oldRam = g.ram, oldSize = g.blank, oldSpeed = g.maxMips;
                int oldScale = g.idleScale, oldBits = g.bits;
                boolean oldBoot = g.fromDisk, oldFull = g.fullScreen, oldExternal = g.externalInitrd;
                boolean oldLab64 = g.lab64, oldArm64 = g.arm64, oldCustom = g.customParams;
                String oldEntry = g.entry;
                int oldRoot = g.rootOverride;
                if (editor != null) {
                    editor.capture();
                    g.selectEntry(editor.draft.id(), editor.draft.root);
                    g.params = editor.draft.args();
                    g.customParams = editor.draft.mode == 2;
                    g.fromDisk = editor.fromDisk;
                } else if (g.lab()) {
                    g.lab64 = lab64[0];
                    g.arm64 = arm64[0];
                }
                g.ram = mb;
                g.blank = size;
                g.maxMips = mips;
                g.idleScale = scale[0];
                g.output = output[0];
                g.columns = columns[0];
                if (cores!=null) {
                    g.cores=cores.count;
                    g.autoCores=cores.automatic;
                }
                g.translate=translate[0];
                g.gl=gl[0];
                g.virtioGpu=virtualGpu[0]!=0||g.harmony();
                g.gpu3d=virtualGpu[0]==2&&!g.harmony();
                g.screenWidth = newW;
                g.screenHeight = newH;
                g.fullScreen = fullscreen[0];
                g.externalInitrd = external[0];
                g.name = Guest.clean(name.getText().toString());
                try {
                    if (fresh)
                        app.commit(g);
                    else
                        g.save();
                } catch (IOException e) {
                    g.lab64 = oldLab64;
                    g.customParams = oldCustom;
                    g.arm64 = oldArm64;
                    g.bits = oldBits;
                    if (editor != null)
                        g.selectEntry(oldEntry, oldRoot);
                    g.ram = oldRam;
                    g.blank = oldSize;
                    g.fromDisk = oldBoot;
                    g.name = original;
                    g.params = previousParams;
                    g.maxMips = oldSpeed;
                    g.idleScale = oldScale;
                    g.output = oldOutput;
                    g.columns = oldColumns;
                    g.cores=oldCores;
                    g.autoCores=oldAuto;
                    g.translate=oldTranslation;
                    g.gl=oldGl;
                    g.virtioGpu=oldGpu;
                    g.gpu3d=old3d;
                    g.screenWidth = oldW;
                    g.screenHeight = oldH;
                    g.fullScreen = oldFull;
                    g.externalInitrd = oldExternal;
                    throw e;
                }
                closeSheet();
                select(app.find(g.id));
                return true;
            } catch (Exception e) {
                toast(LayerApp.message(e));
                return false;
            }
        };
        if (linuxAvailable && !fresh && !g.harmony()) {
            gap(linuxPanel, 10);
            String action = g.hasInitrd() ? "保存并更换 initrd…" : "保存并添加 initrd…";
            add(linuxPanel, button(null, action, false, () -> {
                if (!save.getAsBoolean())
                    return;
                initrdTarget = g.id;
                pick();
            }), MATCH, 46);
        }
        add(inner, button(null, fresh ? "创建" : "保存", true, save::getAsBoolean), MATCH, 50);
        if (!fresh && !g.lab()) {
            gap(inner, 6);
            TextView remove = center("删除虚拟机", 15, 500, 0xffffb4b2);
            add(inner, remove, MATCH, 44);
            click(remove, "删除虚拟机", () -> confirmRemoval(g));
        }
    }

    private void confirmRemoval(Guest g) {
        LinearLayout inner = sheet("删除虚拟机？", "remove");
        add(inner, body("将移除「" + g.name + "」及其虚拟磁盘。外部原文件会保留。"), MATCH, WRAP);
        gap(inner, 20);
        LinearLayout row = row();
        add(inner, row, MATCH, 48);
        stretch(row, button(null, "取消", false, this::closeSheet), 0, MATCH);
        gap(row, 12);
        TextView remove = center("确认删除", 16, 650, PAPER);
        remove.setBackground(fill(0xffc84255, 24));
        click(remove, "确认删除", () -> {
            try {
                app.remove(g);
                closeSheet();
                select(app.machines.get(0));
            } catch (Exception e) {
                toast(LayerApp.message(e));
            }
        });
        stretch(row, remove, 0, MATCH);
    }
}
