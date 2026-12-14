package dev.layer.vm;

import android.app.*;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.res.Configuration;
import android.graphics.*;
import android.graphics.drawable.*;
import android.os.*;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.*;
import android.widget.*;

abstract class Ui extends Activity {
    static final int PAPER = 0xfffafbff, MIST = 0xffc4cee5, CLOUD = 0xff9fb2d6, BLUE = 0xff95dfff,
                     INK = 0xff08132e;
    static final int MATCH = -1, WRAP = -2;
    FrameLayout canvas, content;
    Sky sky;
    int top, bottom, left, right;

    int dp(float n) {
        return Math.round(n * getResources().getDisplayMetrics().density);
    }

    float density() {
        return getResources().getDisplayMetrics().density;
    }

    int width() {
        return Math.round((canvas.getWidth() - left - right) / density());
    }

    int height() {
        return Math.round((canvas.getHeight() - top - bottom) / density());
    }

    void root() {
        Window w = getWindow();
        w.setNavigationBarContrastEnforced(false);
        if (Build.VERSION.SDK_INT >= 30)
            w.setDecorFitsSystemWindows(false);
        else
            w.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
        canvas = new FrameLayout(this);
        canvas.setBackgroundColor(0xff091126);
        content = new FrameLayout(this);
        sky = new Sky(this, getSharedPreferences("display", 0).getInt("sky", 0));
        canvas.addView(sky, new FrameLayout.LayoutParams(MATCH, MATCH));
        canvas.addView(content, new FrameLayout.LayoutParams(MATCH, MATCH));
        setContentView(canvas);
        canvas.setOnApplyWindowInsetsListener((view, insets) -> {
            int l, t, r, b;
            if (Build.VERSION.SDK_INT >= 30) {
                Insets edge = insets.getInsets(WindowInsets.Type.systemBars()
                        | WindowInsets.Type.displayCutout() | WindowInsets.Type.ime());
                l = edge.left;
                t = edge.top;
                r = edge.right;
                b = edge.bottom;
            } else {
                l = insets.getSystemWindowInsetLeft();
                r = insets.getSystemWindowInsetRight();
                t = insets.getSystemWindowInsetTop();
                b = insets.getSystemWindowInsetBottom();
            }
            if (l != left || t != top || r != right || b != bottom) {
                left = l;
                right = r;
                top = t;
                bottom = b;
                content.setPadding(l, t, r, b);
                remeasure();
            }
            return insets;
        });
        canvas.addOnLayoutChangeListener((v, l, t, r, b, oldL, oldT, oldR, oldB) -> {
            if (r - l != oldR - oldL || b - t != oldB - oldT)
                remeasure();
        });
        canvas.requestApplyInsets();
    }

    private final Runnable measure = () -> {
        if (!isFinishing() && width() > 0 && height() > 0)
            resized();
    };

    void remeasure() {
        canvas.removeCallbacks(measure);
        canvas.post(measure);
    }

    abstract void resized();

    @Override
    public void onConfigurationChanged(Configuration c) {
        super.onConfigurationChanged(c);
        canvas.requestApplyInsets();
        remeasure();
    }

    LinearLayout box(int orientation, int gravity) {
        LinearLayout b = new LinearLayout(this);
        b.setOrientation(orientation);
        b.setGravity(gravity);
        return b;
    }

    LinearLayout col() {
        return box(LinearLayout.VERTICAL, Gravity.START);
    }

    LinearLayout row() {
        return box(LinearLayout.HORIZONTAL, Gravity.CENTER_VERTICAL);
    }

    void pad(View v, int l, int t, int r, int b) {
        v.setPadding(dp(l), dp(t), dp(r), dp(b));
    }

    LinearLayout.LayoutParams lp(int w, int h) {
        return new LinearLayout.LayoutParams(w < 0 ? w : dp(w), h < 0 ? h : dp(h));
    }

    FrameLayout.LayoutParams at(int w, int h, int gravity) {
        return new FrameLayout.LayoutParams(w < 0 ? w : dp(w), h < 0 ? h : dp(h), gravity);
    }

    void add(LinearLayout b, View v, int w, int h) {
        b.addView(v, lp(w, h));
    }

    void stretch(LinearLayout b, View v, int w, int h) {
        LinearLayout.LayoutParams p = lp(w, h);
        p.weight = 1;
        b.addView(v, p);
    }

    void gap(LinearLayout b, int space) {
        add(b, new Space(this), space, space);
    }

    void spring(LinearLayout b) {
        stretch(b, new Space(this), 0, 0);
    }

    TextView label(String text, float size, int weight, int color) {
        TextView v = new TextView(this);
        v.setText(text);
        v.setTextColor(color);
        v.setTextSize(TypedValue.COMPLEX_UNIT_SP, size);
        v.setTypeface(Typeface.create(Typeface.SANS_SERIF, weight, false));
        v.setIncludeFontPadding(false);
        v.setGravity(Gravity.CENTER_VERTICAL);
        v.setSingleLine(true);
        v.setEllipsize(TextUtils.TruncateAt.END);
        if (weight >= 600)
            v.setLetterSpacing(-.026f);
        return v;
    }

    TextView body(String s) {
        TextView v = label(s, 14, 400, MIST);
        v.setSingleLine(false);
        v.setMaxLines(8);
        v.setLineSpacing(dp(3), 1);
        return v;
    }

    TextView center(String s, float size, int weight, int color) {
        TextView t = label(s, size, weight, color);
        t.setGravity(Gravity.CENTER);
        return t;
    }

    void click(View v, String desc, Runnable action) {
        v.setContentDescription(desc);
        v.setFocusable(true);
        v.setOnTouchListener((view, event) -> {
            int a = event.getActionMasked();
            if (a == MotionEvent.ACTION_DOWN)
                view.animate().scaleX(.973f).scaleY(.973f).alpha(.8f).setDuration(95).start();
            else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL)
                view.animate().scaleX(1).scaleY(1).alpha(1).setDuration(175).start();
            return false;
        });
        v.setOnClickListener(x -> {
            x.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            action.run();
        });
    }

    GradientDrawable fill(int color, float radius) {
        GradientDrawable d = new GradientDrawable();
        d.setCornerRadius(dp(radius));
        d.setColor(color);
        return d;
    }

    void glass(View owner, int radius, int kind) {
        owner.setBackground(new Glass(owner, dp(radius), kind));
    }

    ScrollView scroll(View child) {
        ScrollView v = new ScrollView(this);
        v.setVerticalScrollBarEnabled(false);
        v.setOverScrollMode(ScrollView.OVER_SCROLL_NEVER);
        v.addView(child, new ScrollView.LayoutParams(MATCH, WRAP));
        v.setClipToPadding(false);
        v.getViewTreeObserver().addOnScrollChangedListener(() -> invalidateGlass(child));
        return v;
    }

    void invalidateGlass(View v) {
        if (v.getBackground() instanceof Glass)
            v.invalidate();
        if (v instanceof ViewGroup)
            for (int i = 0; i < ((ViewGroup) v).getChildCount(); i++)
                invalidateGlass(((ViewGroup) v).getChildAt(i));
    }

    Glyph icon(String kind, int color) {
        return new Glyph(this, kind, color);
    }

    View circle(String kind, String title, Runnable onTap) {
        FrameLayout b = new FrameLayout(this);
        glass(b, 25, 1);
        b.addView(icon(kind, PAPER), at(23, 23, Gravity.CENTER));
        click(b, title, onTap);
        return b;
    }

    LinearLayout button(String glyph, String text, boolean primary, Runnable action) {
        LinearLayout b = box(LinearLayout.HORIZONTAL, Gravity.CENTER);
        int ink = primary ? INK : PAPER;
        glass(b, 28, primary ? 3 : 1);
        if (glyph != null) {
            add(b, icon(glyph, ink), 19, 19);
            gap(b, 7);
        }
        add(b, label(text, 16, 650, ink), WRAP, WRAP);
        click(b, text, action);
        return b;
    }

    void toast(String text) {
        Toast.makeText(this, text, Toast.LENGTH_SHORT).show();
    }

    // Called only for an explicit paste. Ignore file/URI clips and rich spans.
    String clipboardText() {
        ClipboardManager service = getSystemService(ClipboardManager.class);
        try {
            ClipData clip = service == null ? null : service.getPrimaryClip();
            if (clip != null && clip.getItemCount() == 1) {
                CharSequence text = clip.getItemAt(0).getText();
                if (text != null && text.length() > 0 && text.length() <= 4096)
                    return text.toString();
            }
        } catch (SecurityException ignored) {
        }
        throw new IllegalArgumentException("请先复制一段短文本");
    }

    final class Glass extends Drawable {
        final View owner;
        final float radius;
        final int style;
        final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        final Path mask = new Path();
        final RectF area = new RectF();
        Shader edge, tint;

        Glass(View view, float radius, int style) {
            owner = view;
            this.radius = radius;
            this.style = style;
        }

        @Override
        protected void onBoundsChange(Rect b) {
            area.set(b);
            float h = dp(1) * .5f;
            area.inset(h, h);
            mask.reset();
            mask.addRoundRect(area, radius, radius, Path.Direction.CW);
            int[] colors = style == 3 ? new int[] {0xffffffff, 0xffd5ecff, 0xfff4f3ff}
                    : style == 2      ? new int[] {0xed263656, 0xfa131e37, 0xff121932}
                    : style == 1      ? new int[] {0x44deebff, 0x1ca0c9ff, 0x1cadafff}
                    : style == 4      ? new int[] {0x3486aaca, 0x1982a9d3, 0x224b6391}
                                      : new int[] {0x354e6a9c, 0x4018284e, 0x3a323969};
            tint = new LinearGradient(
                    area.left, 0, area.right, area.bottom, colors, null, Shader.TileMode.CLAMP);
            edge = new LinearGradient(area.left, 0, area.right * .72f, area.bottom,
                    new int[] {0x94e7ffff, 0x18faffff, 0x14a7c5ec, 0x4beaeaff},
                    new float[] {0, .36f, .68f, 1}, Shader.TileMode.CLAMP);
        }

        @Override
        public void draw(Canvas c) {
            if (tint == null)
                return;
            p.setStyle(Paint.Style.FILL);
            p.setShader(null);
            p.setColor(0xffffffff);
            if (style != 3 && style != 1) {
                c.save();
                c.clipPath(mask);
                p.setAlpha(style == 4 ? 182 : 235);
                sky.under(c, owner, p);
                p.setColor(style == 4 ? 0x391d3245 : 0x64171f2b);
                c.drawPath(mask, p);
                c.restore();
            }
            p.setAlpha(255);
            p.setShader(tint);
            c.drawPath(mask, p);
            p.setStyle(Paint.Style.STROKE);
            p.setStrokeWidth(Math.max(1f, .84f * density()));
            p.setShader(edge);
            c.drawPath(mask, p);
            p.setShader(null);
        }

        @Override
        public void setColorFilter(ColorFilter filter) {}

        @Override
        public int getOpacity() {
            return PixelFormat.TRANSLUCENT;
        }

        @Override
        public void setAlpha(int alpha) {}
    }

    static final class Glyph extends View {
        final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        final String kind;
        final Path q = new Path();

        Glyph(Context c, String name, int color) {
            super(c);
            kind = name;
            p.setStrokeCap(Paint.Cap.ROUND);
            p.setStrokeJoin(Paint.Join.ROUND);
            p.setColor(color);
            p.setStrokeWidth(1.9f);
        }

        void line(Canvas c, float x, float y, float a, float b) {
            c.drawLine(x, y, a, b, p);
        }

        void path(Canvas c, float... v) {
            q.reset();
            q.moveTo(v[0], v[1]);
            for (int i = 2; i < v.length; i += 2)
                q.lineTo(v[i], v[i + 1]);
            c.drawPath(q, p);
        }

        @Override
        protected void onDraw(Canvas c) {
            c.save();
            c.scale(getWidth() / 24f, getHeight() / 24f);
            p.setStyle(Paint.Style.STROKE);
            switch (kind) {
                case "plus":
                    line(c, 4, 12, 20, 12);
                    line(c, 12, 4, 12, 20);
                    break;
                case "more":
                    p.setStyle(Paint.Style.FILL);
                    for (int x = 5; x < 21; x += 7)
                        c.drawCircle(x, 12, 1.94f, p);
                    break;
                case "close":
                    line(c, 6, 6, 18, 18);
                    line(c, 6, 18, 18, 6);
                    break;
                case "play":
                    p.setStyle(Paint.Style.FILL);
                    q.reset();
                    q.moveTo(5, 4);
                    q.quadTo(5, 1, 8, 2.7f);
                    q.lineTo(21, 10.4f);
                    q.quadTo(23.5f, 12, 21, 13.6f);
                    q.lineTo(8, 21.3f);
                    q.quadTo(5, 23, 5, 20);
                    q.close();
                    c.drawPath(q, p);
                    break;
                case "pause":
                    p.setStyle(Paint.Style.FILL);
                    c.drawRoundRect(5, 3, 10, 21, 1.5f, 1.5f, p);
                    c.drawRoundRect(14, 3, 19, 21, 1.5f, 1.5f, p);
                    break;
                case "next":
                    path(c, 9, 5, 16, 12, 9, 19);
                    break;
                case "back":
                    path(c, 15, 5, 8, 12, 15, 19);
                    break;
                case "check":
                    path(c, 4, 13, 9.5f, 18, 20, 6);
                    break;
                case "download":
                    path(c, 3, 14, 3, 20, 21, 20, 21, 14);
                    path(c, 7, 10, 12, 15, 17, 10);
                    line(c, 12, 15, 12, 3);
                    break;
                case "gear":
                    c.drawCircle(12, 12, 3.3f, p);
                    q.reset();
                    for (int i = 0; i < 8; i++) {
                        double theta = Math.PI * i / 4;
                        for (int j = 0; j < 4; j++) {
                            double t = theta + (j - 1.5) * .163;
                            float r = j == 1 || j == 2 ? 10 : 7.8f, x = 12 + r * (float) Math.cos(t),
                                  y = 12 + r * (float) Math.sin(t);
                            if (i + j == 0)
                                q.moveTo(x, y);
                            else
                                q.lineTo(x, y);
                        }
                    }
                    q.close();
                    c.drawPath(q, p);
                    break;
                case "power":
                    c.drawArc(3, 3, 21, 21, -55, 290, false, p);
                    line(c, 12, 2, 12, 11);
                    break;
                case "screen":
                    c.drawRoundRect(2.5f, 3.5f, 21.5f, 17, 3, 3, p);
                    line(c, 12, 17, 12, 21);
                    line(c, 8, 21, 16, 21);
                    break;
                case "keyboard":
                    p.setStrokeWidth(1.6f);
                    c.drawRoundRect(1, 5, 23, 19, 3, 3, p);
                    for (int i = 0; i < 5; i++)
                        for (int y = 9; y < 13; y += 3)
                            line(c, 5 + i * 3.5f, y, 5.2f + i * 3.5f, y);
                    line(c, 8, 15.4f, 16, 15.4f);
                    break;
                case "handset":
                    c.drawRoundRect(5.5f, 2, 18.5f, 22, 3, 3, p);
                    line(c, 10, 18.7f, 14, 18.7f);
                    break;
                case "mountain":
                    path(c, 2, 19, 9, 5, 16.5f, 19, 2, 19);
                    path(c, 12.6f, 11.7f, 16, 7.5f, 22, 19, 16, 19);
                    break;
                case "terminal":
                    path(c, 5, 6, 11, 12, 5, 18);
                    line(c, 12, 18, 20, 18);
                    break;
                case "disk":
                    c.drawCircle(12, 12, 9, p);
                    c.drawCircle(12, 12, 2.2f, p);
                    c.drawArc(6, 6, 18, 18, 190, 70, false, p);
                    break;
                case "stack":
                    path(c, 2, 8, 12, 2.7f, 22, 8, 12, 13.3f, 2, 8);
                    path(c, 2, 12.2f, 12, 17.4f, 22, 12.2f);
                    path(c, 2, 16.3f, 12, 21.5f, 22, 16.3f);
                    break;
                case "folder":
                    path(c, 2, 7, 2, 4, 9, 4, 11.5f, 7, 22, 7, 22, 19, 2, 19, 2, 7, 11.5f, 7);
                    break;
            }
            c.restore();
        }
    }
}
